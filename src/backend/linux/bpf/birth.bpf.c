// SPDX-License-Identifier: GPL-2.0
/*
 * qiftop eBPF socket-BIRTH attribution program (v0.4 birth+conntrack hybrid).
 *
 * Phase-0 measurement found conntrack capture is fine, but short-lived
 * processes are ~100% unattributed: the owning process has EXITED by the time
 * the ~1 s snapshot + sock_diag walk runs. This program captures the owning
 * pid + direction + 5-tuple at flow BIRTH — the instant connect()/accept()/
 * first UDP send fires, synchronously in the owner's context, before
 * it can die — and pushes it to userspace over a ring buffer. The userspace
 * BpfBirthResolver looks each conntrack flow up here FIRST, recovering the pid
 * sock_diag would miss. The hybrid still gets BYTES from conntrack; birth has
 * none.
 *
 * This is the CO-RE production sibling of bench/integration/bpf-eval/birth.bt.
 * It mirrors that validated probe set, but uses BPF trampolines (fentry/fexit)
 * instead of k(ret)probes:
 *   - fexit  tcp_v{4,6}_connect → outbound TCP (port assigned by return)
 *   - fentry udp{,v6}_sendmsg   → UDP, connected and unconnected (sendto)
 *   - fexit  inet_csk_accept    → inbound  TCP (return is the child sock)
 *
 * Why fexit and not the kretprobe the bench used: fexit reads args AND the
 * return value directly from the trampoline (no pt_regs, no arch-specific
 * register macros, no entry→return sock-stash map) and is cheaper than a
 * kretprobe. Semantically identical: at tcp_v*_connect RETURN the ephemeral
 * source port is assigned and we're still in the caller's process context —
 * the same reason the bench used the kRETprobe, not the SYN_SENT tracepoint
 * (which fires before inet_hash_connect() assigns the port, reporting
 * local_port=0).
 *
 * Portability: CO-RE relocates every struct-field access against the target
 * kernel's BTF, so this one object loads unchanged across kernels (validated
 * target range 6.6–7.1). It needs a BTF kernel (CONFIG_DEBUG_INFO_BTF=y) with
 * BPF trampolines (CONFIG_FUNCTION_TRACER=y + CONFIG_DEBUG_INFO_BTF), and the
 * ring buffer (>= 5.8) — all standard on distro kernels. The userspace loader
 * is skip-safe: if attach fails (no BTF / no trampoline support) the agent
 * runs conntrack-only.
 */
#include "vmlinux_min.h"

#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#include "birth_events.h"

char LICENSE[] SEC("license") = "GPL";

#define AF_INET     2
#define AF_INET6   10
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17

/* The births themselves. 1 MiB ring: at the measured ~3 µs/connect the kernel
 * side never blocks, and the userspace reader drains continuously. */
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 1 << 20);
} births SEC(".maps");

/* Dedup UDP births: sendmsg fires per datagram, but a flow is born once per
 * (socket, peer). Keyed by the socket COOKIE — unique for the boot, never
 * reused — not the `struct sock *`, whose slab address the next socket often
 * inherits (a per-query DNS socket would then never emit). The peer is part of
 * the key because one unconnected socket talks to many peers in turn. LRU
 * bounds it; closed sockets simply age out. */
struct udp_flow {
    __u64  cookie;
    __u8   daddr[16];  /* network order, v4 in the first 4 bytes */
    __be16 dport;
    __u16  family;
    __u32  pad;
};

struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 32768);
    __type(key, struct udp_flow);
    __type(value, __u8);
} udp_seen SEC(".maps");

static __always_inline __u16 bswap16(__u16 v)
{
    return (__u16)((v >> 8) | (v << 8));
}

/* Fill pid/uid/comm/ts/start_time + the static proto+direction. */
static __always_inline void fill_meta(struct qiftop_birth_event *e,
                                      __u8 proto, __u8 dir)
{
    __u64 pid_tgid = bpf_get_current_pid_tgid();

    e->ts_ns     = bpf_ktime_get_ns();
    e->pid       = (__u32)(pid_tgid >> 32);
    e->uid       = (__u32)bpf_get_current_uid_gid();
    e->proto     = proto;
    e->direction = dir;
    /* Captured now because /proc/<pid>/cgroup is gone once the process is. */
    e->cgroup_id = bpf_get_current_cgroup_id();

    /* Identity of the PROCESS, not the calling thread: /proc/<tgid>/stat
     * field 22 and /proc/<tgid>/status Name are the thread-group leader's.
     * A worker thread's own start time would fail the userspace PID-reuse
     * guard for a live process, and its comm ("Socket Thread", "tokio-rt…")
     * isn't the process name. */
    struct task_struct *task   = (struct task_struct *)bpf_get_current_task();
    struct task_struct *leader = BPF_CORE_READ(task, group_leader);
    e->start_boottime_ns = BPF_CORE_READ(leader, start_boottime);
    if (BPF_CORE_READ_STR_INTO(&e->comm, leader, comm) < 0)
        bpf_get_current_comm(&e->comm, sizeof(e->comm));
}

static __always_inline __u32 sock_netns(struct sock *sk)
{
    if (!bpf_core_field_exists(sk->__sk_common.skc_net.net))
        return 0; /* CONFIG_NET_NS=n */
    return BPF_CORE_READ(sk, __sk_common.skc_net.net, ns.inum);
}

/* Fill family + the 5-tuple from a `struct sock`. local = our bound end. */
static __always_inline void fill_tuple(struct qiftop_birth_event *e,
                                       struct sock *sk)
{
    __u16 family = BPF_CORE_READ(sk, __sk_common.skc_family);

    e->family      = (__u8)family;
    e->local_port  = BPF_CORE_READ(sk, __sk_common.skc_num);            /* host */
    e->remote_port = bswap16(BPF_CORE_READ(sk, __sk_common.skc_dport)); /* be→host */

    if (family == AF_INET6) {
        BPF_CORE_READ_INTO(&e->local_addr, sk,
                           __sk_common.skc_v6_rcv_saddr.in6_u.u6_addr8);
        BPF_CORE_READ_INTO(&e->remote_addr, sk,
                           __sk_common.skc_v6_daddr.in6_u.u6_addr8);
    } else {
        __be32 la = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
        __be32 ra = BPF_CORE_READ(sk, __sk_common.skc_daddr);
        __builtin_memcpy(e->local_addr, &la, sizeof(la));
        __builtin_memcpy(e->remote_addr, &ra, sizeof(ra));
    }
}

static __always_inline int emit(struct sock *sk, __u8 proto, __u8 dir)
{
    if (!sk)
        return 0;
    struct qiftop_birth_event *e =
        bpf_ringbuf_reserve(&births, sizeof(*e), 0);
    if (!e)
        return 0; /* ring full — drop; conntrack still covers the flow */
    __builtin_memset(e, 0, sizeof(*e));
    fill_meta(e, proto, dir);
    fill_tuple(e, sk);
    e->netns = sock_netns(sk);
    bpf_ringbuf_submit(e, 0);
    return 0;
}

/* --- outbound TCP: fexit, after the ephemeral port is assigned --------- */

/* int tcp_v4_connect(struct sock *sk, struct sockaddr *uaddr, int addr_len) */
SEC("fexit/tcp_v4_connect")
int BPF_PROG(qiftop_tcp_v4_connect, struct sock *sk, void *uaddr, int addr_len,
             int ret)
{
    if (ret != 0)
        return 0; /* connect failed → no flow is born */
    return emit(sk, IPPROTO_TCP, QIFTOP_BIRTH_DIR_OUTBOUND);
}

/* int tcp_v6_connect(struct sock *sk, struct sockaddr *uaddr, int addr_len) */
SEC("fexit/tcp_v6_connect")
int BPF_PROG(qiftop_tcp_v6_connect, struct sock *sk, void *uaddr, int addr_len,
             int ret)
{
    if (ret != 0)
        return 0;
    return emit(sk, IPPROTO_TCP, QIFTOP_BIRTH_DIR_OUTBOUND);
}

/* --- UDP sends, connected and unconnected, deduped per (socket, peer) -- */

/* `f` holds the peer; the local end comes from the sock. Inet autobind has
 * already run, so skc_num is set even for a never-bound socket. */
static __always_inline int emit_udp(struct sock *sk, struct udp_flow *f,
                                    __u8 dir)
{
    __u16 lport = BPF_CORE_READ(sk, __sk_common.skc_num);
    if (f->dport == 0 || lport == 0)
        return 0;

    /* An unconnected socket on a privileged port is a server answering its
     * clients (DNS, NTP, QUIC…): potentially one new peer per packet, and
     * long-lived, so sock_diag already attributes it. Don't pay for those. */
    if (dir == QIFTOP_BIRTH_DIR_UNKNOWN && lport < 1024)
        return 0;

    f->cookie = bpf_get_socket_cookie(sk);
    if (bpf_map_lookup_elem(&udp_seen, f))
        return 0; /* already emitted this (socket, peer) birth */

    struct qiftop_birth_event *e =
        bpf_ringbuf_reserve(&births, sizeof(*e), 0);
    if (!e)
        return 0; /* ring full: not marked seen, so the next send retries */
    __builtin_memset(e, 0, sizeof(*e));
    fill_meta(e, IPPROTO_UDP, dir);
    e->netns       = sock_netns(sk);
    e->family      = (__u8)f->family;
    e->local_port  = lport;
    e->remote_port = bswap16(f->dport);
    __builtin_memcpy(e->remote_addr, f->daddr, sizeof(e->remote_addr));
    if (f->family == AF_INET6) {
        BPF_CORE_READ_INTO(&e->local_addr, sk,
                           __sk_common.skc_v6_rcv_saddr.in6_u.u6_addr8);
    } else {
        __be32 la = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
        __builtin_memcpy(e->local_addr, &la, sizeof(la));
    }
    bpf_ringbuf_submit(e, 0);

    __u8 one = 1;
    bpf_map_update_elem(&udp_seen, f, &one, BPF_ANY);
    return 0;
}

/* int udp_sendmsg(struct sock *sk, struct msghdr *msg, size_t len)
 *
 * All IPv4 traffic, including v4-mapped sends that udpv6_sendmsg hands over
 * from an AF_INET6 socket — whose skc_daddr/skc_rcv_saddr are valid too. An
 * unconnected send may be a client or a server's reply, so its direction is
 * left unknown. */
SEC("fentry/udp_sendmsg")
int BPF_PROG(qiftop_udp_sendmsg, struct sock *sk, struct msghdr *msg)
{
    struct udp_flow f = {};
    __u8 dir = QIFTOP_BIRTH_DIR_OUTBOUND;
    void *name = BPF_CORE_READ(msg, msg_name);

    f.family = AF_INET;
    if (name) {
        struct qiftop_sockaddr_in sin = {};
        if (bpf_probe_read_kernel(&sin, sizeof(sin), name) < 0)
            return 0;
        __builtin_memcpy(f.daddr, sin.addr, sizeof(sin.addr));
        f.dport = sin.port;
        dir = QIFTOP_BIRTH_DIR_UNKNOWN;
    } else {
        __be32 da = BPF_CORE_READ(sk, __sk_common.skc_daddr);
        __builtin_memcpy(f.daddr, &da, sizeof(da));
        f.dport = BPF_CORE_READ(sk, __sk_common.skc_dport);
    }
    return emit_udp(sk, &f, dir);
}

static __always_inline int is_v4_mapped(const __u8 *a)
{
    __u32 w[3];
    __builtin_memcpy(w, a, sizeof(w));
    return w[0] == 0 && w[1] == 0 && a[8] == 0 && a[9] == 0 &&
           a[10] == 0xff && a[11] == 0xff;
}

/* int udpv6_sendmsg(struct sock *sk, struct msghdr *msg, size_t len)
 *
 * Native IPv6 never reaches udp_sendmsg. IPv4 destinations do (this function
 * delegates to it), so skip them here rather than emit twice. */
SEC("fentry/udpv6_sendmsg")
int BPF_PROG(qiftop_udpv6_sendmsg, struct sock *sk, struct msghdr *msg)
{
    struct udp_flow f = {};
    __u8 dir = QIFTOP_BIRTH_DIR_OUTBOUND;
    void *name = BPF_CORE_READ(msg, msg_name);
    struct qiftop_sockaddr_in6 sin6 = {};

    if (name && bpf_probe_read_kernel(&sin6, sizeof(sin6), name) < 0)
        return 0;
    if (sin6.family == AF_INET)
        return 0;

    f.family = AF_INET6;
    if (sin6.family == AF_INET6) {
        __builtin_memcpy(f.daddr, sin6.addr, sizeof(sin6.addr));
        f.dport = sin6.port;
        dir = QIFTOP_BIRTH_DIR_UNKNOWN;
    } else { /* no address, or AF_UNSPEC: the connected peer */
        BPF_CORE_READ_INTO(&f.daddr, sk,
                           __sk_common.skc_v6_daddr.in6_u.u6_addr8);
        f.dport = BPF_CORE_READ(sk, __sk_common.skc_dport);
    }
    if (is_v4_mapped(f.daddr))
        return 0;
    return emit_udp(sk, &f, dir);
}

/* --- inbound TCP: the freshly-accepted child sock --------------------- */

/* The prototype CHANGED in 6.10: (sk, int flags, int *err, bool kern) became
 * (sk, struct proto_accept_arg *arg). A fexit prog that declares the old
 * 4 args reads its return from ctx[4], which the verifier rejects on 6.10+
 * ("doesn't have 4-th argument") — and since load is whole-object, that would
 * disable EVERY probe. bpf_get_func_ret() (5.17+) fetches the return value
 * whatever the arg count, so one program loads on both prototypes. */
SEC("fexit/inet_csk_accept")
int qiftop_inet_csk_accept(__u64 *ctx)
{
    __u64 ret = 0;
    if (bpf_get_func_ret(ctx, &ret) < 0)
        return 0;
    /* ret is the freshly-accepted child sock; NULL on EAGAIN/interrupt. */
    return emit((struct sock *)(unsigned long)ret, IPPROTO_TCP,
                QIFTOP_BIRTH_DIR_INBOUND);
}
