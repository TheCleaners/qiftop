#pragma once

#include "backend/Connection.h"

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QList>
#include <QSet>
#include <QtEndian>

#include <cstring>

#include <sys/socket.h>

#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>

namespace qiftop::backend::sockdiag {

// M9: hard cap on every socket→inode / inode→pid map built by the
// resolver layer (host dump, per-netns dumps, /proc fd walks). A
// hostile or pathological workload can hold millions of sockets; an
// unbounded map would stall the dump loop and OOM the root agent.
// Mirrors the CgroupClassifier::kCacheMaxItems bounded-cache rule
// (AGENTS.md §8a rule 8) — these maps are rebuilt from scratch every
// refresh tick, so the bounded analogue of clear-on-overflow is
// "stop enrolling at the cap": attribution stays intact for the
// first kMaxSocketEntries sockets and the tick completes in bounded
// time/memory. Generous: a busy host has a few thousand sockets.
inline constexpr int kMaxSocketEntries = 65536;
inline constexpr quint64 kAmbiguousLocalInode = 0;

// Compose the 4-tuple lookup key used across the resolver layer. proto
// is the IANA L4 number (TCP=6, UDP=17). The byte order and field
// order MUST stay stable — any change is a silent cache-miss event for
// every in-process resolver. Exposed here so NetnsScanner / future
// resolvers produce IDENTICAL keys to SockDiagResolver. Header-inline
// so the pure parser below (and its unit test) need no extra TU.
[[nodiscard]] inline QByteArray makeFlowKey(quint8 proto,
                                            const QHostAddress &localAddr,
                                            quint16            localPort,
                                            const QHostAddress &remoteAddr,
                                            quint16            remotePort)
{
    QByteArray k;
    k.reserve(48);
    k.append(static_cast<char>(proto));
    const auto append = [&](const QHostAddress &a, quint16 port) {
        if (a.protocol() == QAbstractSocket::IPv6Protocol) {
            Q_IPV6ADDR v6 = a.toIPv6Address();
            k.append(reinterpret_cast<const char*>(&v6), sizeof(v6));
        } else {
            quint32 v4 = qToBigEndian(a.toIPv4Address());
            k.append(reinterpret_cast<const char*>(&v4), sizeof(v4));
        }
        quint16 p = qToBigEndian(port);
        k.append(reinterpret_cast<const char*>(&p), sizeof(p));
    };
    append(localAddr,  localPort);
    append(remoteAddr, remotePort);
    return k;
}

// Local-only ("2-tuple") key for matching flows to sockets that carry no
// remote in sock_diag: unconnected UDP sockets (the common case — a UDP
// service binds a local addr/port and recvfrom()s from many peers) and
// listening TCP sockets. The full 4-tuple key above never matches those
// because their idiag_dst is 0.0.0.0:0 while a live conntrack flow has a real
// remote. A distinct 1-byte tag prevents any collision with a 4-tuple key.
[[nodiscard]] inline QByteArray makeLocalKey(quint8 proto,
                                             const QHostAddress &localAddr,
                                             quint16            localPort)
{
    QByteArray k;
    k.reserve(24);
    k.append('\x01');                       // tag: local-only key namespace
    k.append(static_cast<char>(proto));
    if (localAddr.protocol() == QAbstractSocket::IPv6Protocol) {
        Q_IPV6ADDR v6 = localAddr.toIPv6Address();
        k.append(reinterpret_cast<const char*>(&v6), sizeof(v6));
    } else {
        quint32 v4 = qToBigEndian(localAddr.toIPv4Address());
        k.append(reinterpret_cast<const char*>(&v4), sizeof(v4));
    }
    quint16 p = qToBigEndian(localPort);
    k.append(reinterpret_cast<const char*>(&p), sizeof(p));
    return k;
}

// Device-scoped local key: the local key above plus the interface a socket
// is bound to (SO_BINDTODEVICE, inet_diag_sockid.idiag_if), only for sockets that
// ARE device-bound. It tells apart services that all bind the same wildcard
// port, one per interface — e.g. a dnsmasq per libvirt network on
// 0.0.0.0:67%virbrN — which the plain local key can only mark ambiguous.
// ifindex is per network namespace: only meaningful against flows from the
// SAME netns as the dump (the host), so NetnsScanner drops these keys.
[[nodiscard]] inline QByteArray makeLocalDevKey(quint8 proto,
                                                const QHostAddress &localAddr,
                                                quint16            localPort,
                                                quint32            ifIndex)
{
    QByteArray k = makeLocalKey(proto, localAddr, localPort);
    k[0] = '\x02';                          // tag: device-scoped local key
    const quint32 i = qToBigEndian(ifIndex);
    k.append(reinterpret_cast<const char*>(&i), sizeof(i));
    return k;
}

// True for both local-key namespaces (plain and device-scoped): entries that
// are ambiguity-aware and inserted via insertLocalKey().
[[nodiscard]] inline bool isLocalKey(const QByteArray &key)
{
    return !key.isEmpty() && (key.at(0) == '\x01' || key.at(0) == '\x02');
}

[[nodiscard]] inline bool isLocalDevKey(const QByteArray &key)
{
    return !key.isEmpty() && key.at(0) == '\x02';
}

[[nodiscard]] inline bool isAmbiguousLocalInode(quint64 inode)
{
    return inode == kAmbiguousLocalInode;
}

inline void insertLocalKey(QHash<QByteArray, quint64> &outMap,
                           const QByteArray           &localKey,
                           quint64                     inode)
{
    auto it = outMap.find(localKey);
    if (it == outMap.end()) {
        if (outMap.size() < kMaxSocketEntries)
            outMap.insert(localKey, inode);
        return;
    }
    if (it.value() != inode) {
        it.value() = kAmbiguousLocalInode;
    }
}

// Whether this flow's owner could be in the tables read here. Only a ping sent
// from the local side has a socket; the kernel answers incoming ones itself.
[[nodiscard]] inline bool hasSocketTable(const Connection &flow)
{
    return flow.proto == L4Proto::Tcp || flow.proto == L4Proto::Udp
        || (l4proto::isIcmp(flow.proto) && flow.local.port != 0);
}

// Open + bind a NETLINK_SOCK_DIAG socket in the calling thread's
// CURRENT network namespace. Returns the fd on success, -1 on failure
// (with a single qCWarning). Caller closes via ::close. Must be opened
// AFTER any setns(2) call — netlink sockets are bound to the netns
// they were created in for life.
[[nodiscard]] int openSockDiagSocket();

// Everything flows can be matched to in the calling thread's network namespace:
// UDP, TCP and ping sockets. `nlFd` must have been opened in it.
void dumpAllSockets(int nlFd, QHash<QByteArray, quint64> &outMap);

// Sockets in use according to /proc/net/sockstat{,6}; true when unsure.
struct SocketsInUse { bool tcp = true, udp = true; };
[[nodiscard]] inline SocketsInUse parseSockstat(const QByteArray &v4, const QByteArray &v6)
{
    // Lines look like "TCP: inuse 12 orphan 0 ...". -1: not listed.
    const auto inUse = [](const QByteArray &text, const char *name) {
        for (const QByteArray &line : text.split('\n')) {
            const QList<QByteArray> f = line.simplified().split(' ');
            bool ok = false;
            if (f.size() >= 3 && f[0] == name && f[1] == "inuse")
                if (const int n = f[2].toInt(&ok); ok) return n;
        }
        return -1;
    };
    // Without IPv6 there is no v6 file.
    const auto any = [&](const char *n4, const char *n6) {
        return inUse(v4, n4) != 0 || (!v6.isEmpty() && inUse(v6, n6) != 0);
    };
    return {any("TCP:", "TCP6:"), any("UDP:", "UDP6:")};
}

// Issue one sock_diag dump on an already-opened netlink fd for the
// given (family, proto) pair, populating `outMap[4-tuple-key] = inode`.
// `seqHint` is used as nlmsg_seq for the dump request — any nonzero
// value works; we just take it so concurrent dumps on separate fds
// don't share a seq.
//
// Returns true on a successful dump (including the empty case),
// false on netlink error.
[[nodiscard]] bool dumpSocketsViaFd(int                                 nlFd,
                                    quint8                              family,
                                    quint8                              proto,
                                    QHash<QByteArray, quint64>         &outMap,
                                    quint32                             seqHint);

// Add the ping sockets (SOCK_DGRAM + IPPROTO_ICMP, what ping(8) uses) of the
// calling thread's network namespace. sock_diag doesn't list them, /proc does.
void readPingSockets(QHash<QByteArray, quint64> &outMap);

// One /proc/net/icmp or icmp6 table; `proto` is 1 or 58. A socket's "port" is
// the echo id it pings with.
inline void parsePingTable(const QByteArray &text, quint8 proto,
                           QHash<QByteArray, quint64> &outMap)
{
    const QList<QByteArray> lines = text.split('\n');
    for (qsizetype i = 1; i < lines.size(); ++i) {       // 0 is the header
        const QList<QByteArray> f = lines[i].simplified().split(' ');
        if (f.size() < 10)
            continue;
        const qsizetype colon = f[1].indexOf(':');
        if (colon != 8 && colon != 32)
            continue;
        // Each 32-bit word is printed as a host-order number.
        quint32 words[4] = {};
        bool ok = true;
        for (qsizetype w = 0; ok && w < colon / 8; ++w)
            words[w] = f[1].mid(w * 8, 8).toUInt(&ok, 16);
        bool portOk = false, inodeOk = false;
        const quint16 id    = f[1].mid(colon + 1).toUShort(&portOk, 16);
        const quint64 inode = f[9].toULongLong(&inodeOk);
        if (!ok || !portOk || !inodeOk || id == 0 || inode == 0)
            continue;
        QHostAddress addr;
        if (colon == 8) {
            addr = QHostAddress(qFromBigEndian(words[0]));
        } else {
            Q_IPV6ADDR v6;
            std::memcpy(&v6, words, sizeof(v6));
            addr = QHostAddress(v6);
        }
        insertLocalKey(outMap, makeLocalKey(proto, addr, id), inode);
    }
}

// ---------------------------------------------------------------------------
// Pure buffer-level parsing of one recv()'d chunk of a sock_diag dump.
// Header-inline so unit tests can drive it with synthetic netlink
// buffers — no socket, no kernel (tests/test_sockdiag_parse.cpp).
// ---------------------------------------------------------------------------

enum class DumpChunkResult {
    NeedMore,   // chunk fully consumed; the dump continues
    Done,       // NLMSG_DONE (or an ACK NLMSG_ERROR) seen — dump complete
    Failed,     // NLMSG_ERROR with a nonzero error, or malformed message
};

namespace detail {
inline QHostAddress addrFromDiag(quint8 family, const __be32 buf[4])
{
    if (family == AF_INET) {
        return QHostAddress(qFromBigEndian<quint32>(buf[0]));
    }
    Q_IPV6ADDR v6;
    std::memcpy(&v6, buf, sizeof(v6));
    return QHostAddress(v6);
}
} // namespace detail

// Walk the netlink messages in `buf[0..n)`, inserting flow-key → inode
// entries into outMap (capped at kMaxSocketEntries — see above). Local
// 2-tuple entries are ambiguity-aware: a key seen for multiple distinct
// socket inodes is stored as kAmbiguousLocalInode and must not attribute.
// On
// Failed, *nlErrno (when non-null) receives the positive errno carried
// by a well-formed NLMSG_ERROR, or 0 for a malformed/truncated message.
//
// M10: every header- and payload-length is validated BEFORE the
// payload is dereferenced. NLMSG_OK only guarantees the message fits
// the buffer and is >= sizeof(nlmsghdr) — an NLMSG_ERROR whose
// nlmsg_len is shorter than NLMSG_LENGTH(sizeof(nlmsgerr)) would
// otherwise be an over-read off the end of a short datagram.
inline DumpChunkResult parseDumpChunk(const char *buf, qsizetype n,
                                      quint8 proto,
                                      QHash<QByteArray, quint64> &outMap,
                                      int *nlErrno = nullptr)
{
    if (nlErrno) *nlErrno = 0;
    auto remaining = static_cast<int>(n);
    for (const auto *nh = reinterpret_cast<const nlmsghdr*>(buf);
         NLMSG_OK(nh, remaining);
         nh = NLMSG_NEXT(nh, remaining)) {
        if (nh->nlmsg_type == NLMSG_DONE) return DumpChunkResult::Done;
        if (nh->nlmsg_type == NLMSG_ERROR) {
            // Validate the payload really holds a struct nlmsgerr
            // before touching it (M10).
            if (nh->nlmsg_len < NLMSG_LENGTH(sizeof(nlmsgerr))) {
                return DumpChunkResult::Failed;
            }
            const auto *err = static_cast<const nlmsgerr*>(
                NLMSG_DATA(const_cast<nlmsghdr*>(nh)));
            if (err->error != 0) {
                if (nlErrno) *nlErrno = -err->error;
                return DumpChunkResult::Failed;
            }
            return DumpChunkResult::Done;   // ACK
        }
        if (nh->nlmsg_type != SOCK_DIAG_BY_FAMILY
            && nh->nlmsg_type != TCPDIAG_GETSOCK) continue; // see dumpTcpSockets()
        if (nh->nlmsg_len < NLMSG_LENGTH(sizeof(inet_diag_msg))) continue;
        const auto *m = static_cast<const inet_diag_msg*>(
            NLMSG_DATA(const_cast<nlmsghdr*>(nh)));
        if (m->idiag_inode == 0) continue;
        const auto local  = detail::addrFromDiag(m->idiag_family, m->id.idiag_src);
        const auto remote = detail::addrFromDiag(m->idiag_family, m->id.idiag_dst);
        const quint16 lport = qFromBigEndian(m->id.idiag_sport);
        const quint16 rport = qFromBigEndian(m->id.idiag_dport);
        const quint64 inode = m->idiag_inode;
        // Dual-stack (AF_INET6) sockets serving IPv4 peers appear in the v6
        // dump with v4-mapped (::ffff:a.b.c.d) or v6-wildcard (::) addresses,
        // but conntrack/pcap report those same flows as PURE IPv4. Without an
        // IPv4-normalised key the v4 flow can never join the v6 socket, so
        // EVERY dual-stack daemon's v4 traffic (kdeconnect, sshd, most JVM and
        // many server processes) reports pid=0. Genuine IPv6 addresses
        // (global, ::1) return toIPv4Address ok=false. This mirrors how the
        // kernel/ss(8) attribute v4 flows to v6-mapped sockets.
        bool lok = false, rok = false;
        QHostAddress l4, r4;
        if (m->idiag_family == AF_INET6) {
            l4 = QHostAddress(local.toIPv4Address(&lok));
            r4 = QHostAddress(remote.toIPv4Address(&rok));
        }
        const auto insertFlow = [&](const QHostAddress &l, const QHostAddress &r) {
            const auto k = makeFlowKey(proto, l, lport, r, rport);
            if (outMap.size() < kMaxSocketEntries || outMap.contains(k)) // M9 cap
                outMap.insert(k, inode);
        };
        // TCP is only ever matched by the full tuple, one entry per socket:
        // more would fill the table with keys nobody asks for.
        if (proto == IPPROTO_TCP) {
            lok && rok ? insertFlow(l4, r4) : insertFlow(local, remote);
            continue;
        }
        insertFlow(local, remote);
        // Also index by local-only key so unconnected UDP sockets / listeners
        // (whose remote is 0.0.0.0:0) can be matched to a live flow by its
        // local end. Multiple distinct inodes for the same local endpoint are
        // ambiguous (SO_REUSEPORT / wildcard+specific binds), so mark them and
        // let the resolver return pid=0 rather than a last-writer-wins pid.
        insertLocalKey(outMap, makeLocalKey(proto, local, lport), inode);
        if (m->id.idiag_if != 0)
            insertLocalKey(outMap, makeLocalDevKey(proto, local, lport, m->id.idiag_if), inode);

        // The same under IPv4 keys.
        if (lok) {
            if (rok) insertFlow(l4, r4);
            insertLocalKey(outMap, makeLocalKey(proto, l4, lport), inode);
            if (m->id.idiag_if != 0)
                insertLocalKey(outMap, makeLocalDevKey(proto, l4, lport, m->id.idiag_if), inode);
        }
    }
    return DumpChunkResult::NeedMore;
}

// For a wildcard local key (0.0.0.0 / ::, any port): the keys the same socket
// has on each of `addresses`. Empty for any other key. Maps of several
// namespaces are merged, and there "any address" must not come to mean
// "anyone's address".
[[nodiscard]] inline bool isWildcardLocalKey(const QByteArray &key)
{
    if (key.isEmpty() || key.at(0) != '\x01') return false;
    const qsizetype addrLen = key.size() - 4;   // tag, proto, addr, port
    for (qsizetype i = 0; i < addrLen; ++i)
        if (key.at(2 + i) != 0) return false;
    return true;
}

[[nodiscard]] inline QList<QByteArray> onAddresses(const QByteArray &wildcardKey,
                                                   const QSet<QHostAddress> &addresses,
                                                   qsizetype maxKeys = kMaxSocketEntries)
{
    QList<QByteArray> out;
    const bool v6 = wildcardKey.size() > 8;
    const auto port = qFromBigEndian<quint16>(wildcardKey.constData() + wildcardKey.size() - 2);
    for (const QHostAddress &a : addresses) {
        if (out.size() >= maxKeys) break;
        if ((a.protocol() == QAbstractSocket::IPv6Protocol) == v6)
            out.append(makeLocalKey(quint8(wildcardKey.at(1)), a, port));
    }
    return out;
}

// Resolve the socket inode for a UDP flow by its LOCAL end, for when the full
// 4-tuple missed (unconnected sockets carry no remote). Returns 0 for "no
// confident answer" — not found, or ambiguous (kAmbiguousLocalInode is 0).
//
// Order, mirroring the kernel's socket choice for an incoming datagram:
//   1. ifIndex != 0: a socket bound to the flow's interface — exact local
//      addr, then wildcard. A device-bound socket wins over unbound ones.
//   2. exact local addr+port — unless a DIFFERENT (or ambiguous) wildcard
//      socket also exists on the port, which makes the owner a guess;
//   3. wildcard (0.0.0.0 / ::) on the port.
// Pass ifIndex = 0 to skip step 1 (no interface, or a foreign-netns map).
[[nodiscard]] inline quint64 lookupLocalInode(const QHash<QByteArray, quint64> &map,
                                              quint8              proto,
                                              const QHostAddress &localAddr,
                                              quint16             localPort,
                                              quint32             ifIndex)
{
    const bool v6 = localAddr.protocol() == QAbstractSocket::IPv6Protocol;
    const QHostAddress anyAddr(v6 ? QHostAddress::AnyIPv6 : QHostAddress::AnyIPv4);

    if (ifIndex != 0) {
        for (const QHostAddress &a : {localAddr, anyAddr}) {
            const auto it = map.constFind(makeLocalDevKey(proto, a, localPort, ifIndex));
            if (it != map.constEnd())
                return *it;                 // kAmbiguousLocalInode stays 0
        }
    }

    const auto itLocal    = map.constFind(makeLocalKey(proto, localAddr, localPort));
    const auto itWildcard = map.constFind(makeLocalKey(proto, anyAddr, localPort));
    if (itLocal != map.constEnd()) {
        if (itWildcard != map.constEnd()
            && (isAmbiguousLocalInode(*itWildcard) || *itWildcard != *itLocal))
            return kAmbiguousLocalInode;
        return *itLocal;
    }
    return itWildcard != map.constEnd() ? *itWildcard : kAmbiguousLocalInode;
}

} // namespace qiftop::backend::sockdiag
