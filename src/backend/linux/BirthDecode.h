#pragma once

// Pure decoder: one eBPF wire birth event → (BirthKey, BirthRecord). No kernel,
// no /proc, no libbpf — just struct reshaping + byte-order/units conversion, so
// it's unit-tested without loading any BPF. The ring-buffer reader
// (BpfBirthReader) calls this on every drained event; tests call it with
// hand-built events.
//
// NOT gated on QIFTOP_HAVE_BPF: it needs only the shared wire header, not the
// generated skeleton, so the decode logic is always built and tested even on
// images without the eBPF toolchain.

#include <cstring>

#include <linux/types.h>   // __u8/__u16/__u32/__u64 for the wire header
#include <sys/socket.h>    // AF_INET6

#include <QHostAddress>
#include <QString>
#include <QtEndian>

#include "backend/BirthCache.h"
#include "backend/Connection.h"
#include "backend/linux/bpf/birth_events.h"

namespace qiftop::backend::linuximpl {

struct DecodedBirth {
    BirthKey    key;
    BirthRecord rec;
};

// Decode one wire event.
//   clkTck    — sysconf(_SC_CLK_TCK): ticks/sec, to convert start_boottime_ns
//               into the /proc field-22 clock-tick units the PID-reuse guard
//               compares against (kernel: nsec_to_clock_t = ns * USER_HZ / 1e9).
//   nowMonoMs — CLOCK_MONOTONIC ms at insertion (cache TTL aging base).
namespace detail {
// A 16-byte network-order IPv6 address; ::ffff:a.b.c.d becomes plain IPv4.
// Only the exact v4-mapped prefix (80 zero bits + 0xffff) is converted —
// ::, ::1 and every other IPv6 address are kept as IPv6.
[[nodiscard]] inline QHostAddress birthAddrV6(const unsigned char *b16)
{
    static constexpr unsigned char kMapped[12] =
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (std::memcmp(b16, kMapped, sizeof(kMapped)) == 0)
        return QHostAddress(qFromBigEndian<quint32>(b16 + 12));
    Q_IPV6ADDR a6;
    std::memcpy(a6.c, b16, 16);
    return QHostAddress(a6);
}
} // namespace detail

[[nodiscard]] inline DecodedBirth
decodeBirth(const qiftop_birth_event &e, long clkTck, qint64 nowMonoMs)
{
    DecodedBirth d;

    d.key.proto      = fromIanaProto(e.proto);
    d.key.localPort  = e.local_port;   // already host order on the wire
    d.key.remotePort = e.remote_port;

    if (e.family == AF_INET6) {
        // Dual-stack AF_INET6 sockets carrying IPv4 traffic report v4-mapped
        // addresses (::ffff:a.b.c.d), but conntrack reports those flows as
        // plain IPv4 and BirthKey compares QHostAddress strictly — so
        // normalise mapped addresses to IPv4 or the birth never matches
        // (same reason SockDiagDump re-indexes v4-mapped sockets).
        d.key.localAddress  = detail::birthAddrV6(e.local_addr);
        d.key.remoteAddress = detail::birthAddrV6(e.remote_addr);
    } else {
        // local_addr[0..4) hold the __be32 in network order; QHostAddress(quint32)
        // wants host order, so read the bytes big-endian.
        d.key.localAddress  = QHostAddress(qFromBigEndian<quint32>(e.local_addr));
        d.key.remoteAddress = QHostAddress(qFromBigEndian<quint32>(e.remote_addr));
    }

    d.rec.pid = static_cast<qint32>(e.pid);
    d.rec.uid = e.uid;
    d.rec.netns    = e.netns;
    d.rec.cgroupId = e.cgroup_id;

    const auto *comm = reinterpret_cast<const char *>(e.comm);
    d.rec.comm = QString::fromUtf8(comm,
        static_cast<int>(::strnlen(comm, QIFTOP_BIRTH_COMM_LEN)));

    d.rec.direction = (e.direction == QIFTOP_BIRTH_DIR_OUTBOUND) ? Direction::Outbound
                    : (e.direction == QIFTOP_BIRTH_DIR_INBOUND)  ? Direction::Inbound
                                                                 : Direction::Unknown;

    d.rec.startTime = (clkTck > 0)
        // As the kernel does it; multiplying first overflows after 5.8 years.
        ? e.start_boottime_ns / (1'000'000'000ULL / static_cast<quint64>(clkTck))
        : 0;
    d.rec.firstSeenMonoMs = static_cast<qint64>(e.ts_ns / 1'000'000ULL);
    d.rec.insertedMonoMs  = nowMonoMs;
    return d;
}

} // namespace qiftop::backend::linuximpl
