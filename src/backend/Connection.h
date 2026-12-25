#pragma once

#include "ProcessResolver.h"   // ProcessInfo, ContainerInfo

#include <QHostAddress>
#include <QList>
#include <QMetaType>

#include <compare>

enum class L4Proto : quint8 {
    Unknown = 0,
    Tcp,
    Udp,
    Icmp,
    IcmpV6,
    // Appended in wire version 0.8; keep the order.
    Igmp,
    IpIp,       // IPv4 inside IP
    SixInFour,  // IPv6 inside IP
    Gre,
    Esp,
    Ah,
    Ospf,
    Sctp,
    Dccp,
    UdpLite,
};

// IANA protocol numbers (RFC 5237). Used on the DBus wire so non-Qt
// clients can decode `proto` without knowing our internal L4Proto enum.
namespace l4proto::iana {
inline constexpr quint8 kIcmp   = 1;
inline constexpr quint8 kTcp    = 6;
inline constexpr quint8 kUdp    = 17;
inline constexpr quint8 kIcmpV6 = 58;
}

namespace l4proto {
struct Info {
    L4Proto     proto;
    quint8      iana;
    const char *name;
};
inline constexpr Info kAll[] = {
    {L4Proto::Tcp,       iana::kTcp,    "TCP"},
    {L4Proto::Udp,       iana::kUdp,    "UDP"},
    {L4Proto::Icmp,      iana::kIcmp,   "ICMP"},
    {L4Proto::IcmpV6,    iana::kIcmpV6, "ICMPv6"},
    {L4Proto::Igmp,      2,             "IGMP"},
    {L4Proto::IpIp,      4,             "IPIP"},
    {L4Proto::SixInFour, 41,            "6in4"},
    {L4Proto::Gre,       47,            "GRE"},
    {L4Proto::Esp,       50,            "ESP"},
    {L4Proto::Ah,        51,            "AH"},
    {L4Proto::Ospf,      89,            "OSPF"},
    {L4Proto::Sctp,      132,           "SCTP"},
    {L4Proto::Dccp,      33,            "DCCP"},
    {L4Proto::UdpLite,   136,           "UDPLite"},
};

[[nodiscard]] constexpr bool hasPorts(L4Proto p)
{
    return p == L4Proto::Tcp || p == L4Proto::Udp || p == L4Proto::Sctp
        || p == L4Proto::Dccp || p == L4Proto::UdpLite;
}

// For these, Endpoint::port of the side that sent the ping holds the echo id
// (what ping(8) sockets call their port) and the other side's is 0.
[[nodiscard]] constexpr bool isIcmp(L4Proto p)
{
    return p == L4Proto::Icmp || p == L4Proto::IcmpV6;
}
} // namespace l4proto

[[nodiscard]] inline quint8 toIanaProto(L4Proto p)
{
    for (const auto &i : l4proto::kAll)
        if (i.proto == p) return i.iana;
    return 0;
}

[[nodiscard]] inline L4Proto fromIanaProto(quint8 n)
{
    for (const auto &i : l4proto::kAll)
        if (i.iana == n) return i.proto;
    return L4Proto::Unknown;
}

// Best-effort directionality of a flow relative to this host. Set by the
// client-side model (NOT by the agent wire format) using an ephemeral-port
// heuristic against /proc/sys/net/ipv4/ip_local_port_range so we can keep
// the DBus contract unchanged.
enum class Direction : quint8 {
    Unknown = 0,    // can't tell (e.g. forwarded, or both ports ephemeral)
    Outbound,       // local end picked the ephemeral port
    Inbound,        // remote end picked the ephemeral port (we're listening)
};

// Connection-tracking TCP state. Mirrors the values from
// <linux/netfilter/nf_conntrack_tcp.h> (TCP_CONNTRACK_*) so libqiftop
// consumers can decode without pulling in kernel headers. Non-TCP flows
// always report `None`.
enum class TcpState : quint8 {
    None        = 0,
    SynSent     = 1,
    SynRecv     = 2,
    Established = 3,
    FinWait     = 4,
    CloseWait   = 5,
    LastAck     = 6,
    TimeWait    = 7,
    Close       = 8,
    SynSent2    = 9,
};

[[nodiscard]] inline QString tcpStateToString(TcpState s)
{
    switch (s) {
    case TcpState::None:        return QStringLiteral("");
    case TcpState::SynSent:     return QStringLiteral("SYN_SENT");
    case TcpState::SynRecv:     return QStringLiteral("SYN_RECV");
    case TcpState::Established: return QStringLiteral("ESTABLISHED");
    case TcpState::FinWait:     return QStringLiteral("FIN_WAIT");
    case TcpState::CloseWait:   return QStringLiteral("CLOSE_WAIT");
    case TcpState::LastAck:     return QStringLiteral("LAST_ACK");
    case TcpState::TimeWait:    return QStringLiteral("TIME_WAIT");
    case TcpState::Close:       return QStringLiteral("CLOSE");
    case TcpState::SynSent2:    return QStringLiteral("SYN_SENT2");
    }
    return QStringLiteral("?");
}

// Why a flow is (or is not) attributed to a local process. Populated
// server-side after the resolver runs, so the UI can distinguish "we
// failed to attribute a flow that has a local owner" from "this flow has
// no local process by design" (routed/NAT, or a torn-down socket). When
// the agent doesn't advertise the `attribution-reason` capability,
// clients derive this locally via heuristics::attributionReason().
enum class AttributionReason : quint8 {
    Resolved      = 0,   // pid > 0 — attributed to a local process
    NoLocalSocket = 1,   // local endpoint is ours but no live socket found
                         //   (UDP conntrack husk, kernel socket, or a miss)
    Orphaned      = 2,   // TCP teardown state — the owning socket is gone
    Forwarded     = 3,   // routed/NAT/masquerade: neither end is a host
                         //   address, so there is no local process at all
};

[[nodiscard]] inline QString attributionReasonToString(AttributionReason r)
{
    switch (r) {
    case AttributionReason::Resolved:      return QStringLiteral("resolved");
    case AttributionReason::NoLocalSocket: return QStringLiteral("nosocket");
    case AttributionReason::Orphaned:      return QStringLiteral("orphaned");
    case AttributionReason::Forwarded:     return QStringLiteral("forwarded");
    }
    return QStringLiteral("?");
}

[[nodiscard]] inline QString l4ProtoToString(L4Proto p)
{
    for (const auto &i : l4proto::kAll)
        if (i.proto == p) return QString::fromLatin1(i.name);
    return QStringLiteral("?");
}

struct Endpoint {
    QHostAddress address;
    quint16      port = 0;

    [[nodiscard]] bool isIPv6() const { return address.protocol() == QAbstractSocket::IPv6Protocol; }

    friend bool operator==(const Endpoint &, const Endpoint &) = default;
};

// Hashable flow identity with exactly the same equivalence as
// Connection::key() (proto, direction, local addr:port, remote addr:port),
// but without formatting a string: key() costs two QHostAddress::toString()
// + four QString::arg() allocations per call, which made it ~75% of
// ConnectionAggregator::updateConnections. Use this for hash keys on hot
// paths; keep key() for display / persisted keys.
//
// QHostAddress::operator== differs from toString() equality in two corners,
// both fixed up here so the two identities stay interchangeable (pinned by
// test_connection_aggregator::flowKeyMatchesStringKey):
//   * it ignores the IPv6 scope id ("fe80::1%eth0" == "fe80::1") — so the
//     scope id is compared explicitly;
//   * QHostAddress::Any prints "0.0.0.0" but != QHostAddress("0.0.0.0") —
//     so Any is normalised to AnyIPv4 when the key is built.
struct FlowKey {
    QHostAddress localAddress;
    QHostAddress remoteAddress;
    quint16      localPort  = 0;
    quint16      remotePort = 0;
    L4Proto      proto      = L4Proto::Unknown;
    Direction    direction  = Direction::Unknown;

    [[nodiscard]] static QHostAddress normalised(const QHostAddress &a)
    {
        return a.protocol() == QAbstractSocket::AnyIPProtocol
            ? QHostAddress(QHostAddress::AnyIPv4) : a;
    }

    friend bool operator==(const FlowKey &a, const FlowKey &b)
    {
        return a.localPort == b.localPort && a.remotePort == b.remotePort
            && a.proto == b.proto && a.direction == b.direction
            && a.localAddress == b.localAddress
            && a.remoteAddress == b.remoteAddress
            && a.localAddress.scopeId() == b.localAddress.scopeId()
            && a.remoteAddress.scopeId() == b.remoteAddress.scopeId();
    }
};

// Scope ids are not hashed: equal keys still hash equal (QHostAddress's
// qHash ignores the scope, like its operator==), scoped twins just collide.
inline size_t qHash(const FlowKey &k, size_t seed = 0) noexcept
{
    return qHashMulti(seed, k.localAddress, k.remoteAddress, k.localPort,
                      k.remotePort, static_cast<quint8>(k.proto),
                      static_cast<quint8>(k.direction));
}

// A unidirectional flow descriptor. Local/remote disambiguation is the
// responsibility of the backend (typically by matching against local interface
// addresses or conntrack ORIGINAL/REPLY tuples).
struct Connection {
    Endpoint local;
    Endpoint remote;

    // Where the serving socket really is when the kernel rewrites the flow's
    // destination (a published container port); null otherwise. Used to find
    // the owner, never shown or sent.
    Endpoint natLocal;
    Endpoint natRemote;
    [[nodiscard]] bool hasNat() const { return !natLocal.address.isNull(); }
    [[nodiscard]] const Endpoint &socketLocal()  const { return hasNat() ? natLocal  : local; }
    [[nodiscard]] const Endpoint &socketRemote() const { return hasNat() ? natRemote : remote; }

    L4Proto  proto = L4Proto::Unknown;

    quint64 rxBytes   = 0; // remote -> local
    quint64 txBytes   = 0; // local  -> remote
    quint64 rxPackets = 0;
    quint64 txPackets = 0;

    // Best-effort egress interface (name, e.g. "wlp228s0"). Empty when the
    // backend couldn't attribute the flow (e.g. forwarded with no matching
    // route, or determination is platform-unsupported).
    QString iface;

    // Kernel ifindex matching `iface`. 0 = unattributed or unknown.
    // Populated server-side; libqiftop consumers prefer this over `iface`
    // for stable identity (iface names can be reused across netns).
    quint32 ifIndex = 0;

    // Best-effort direction relative to "this host". Populated by the
    // agent (server-side) using inferDirection() before serialising to
    // ConnectionDto, so non-Qt libqiftop consumers don't have to
    // reimplement the heuristic. The client may override with a more
    // local computation if its idea of local addresses / ephemeral range
    // differs from the agent's.
    Direction direction = Direction::Unknown;

    // Conntrack TCP state for TCP flows. `None` for UDP/ICMP/unknown.
    TcpState  tcpState  = TcpState::None;

    // Why this flow is / isn't attributed to a local process. Populated
    // server-side after attribution (see heuristics::attributionReason).
    // `Resolved` whenever process.pid > 0.
    AttributionReason reason = AttributionReason::Resolved;

    // Process + container attribution (v0.2). Populated server-side when a
    // ProcessResolver is wired and the matching attribution capability
    // tokens are advertised. Default-constructed (pid=0, runtime empty)
    // when there's no resolver or the flow couldn't be attributed.
    //
    // Bulk fields only — exe/cmdline/cwd are NOT here; they're fetched on
    // demand via GetProcessDetails(pid). See docs/ATTRIBUTION.md.
    qiftop::backend::ProcessInfo   process;
    qiftop::backend::ContainerInfo container;
    // Outer -> inner ancestry. Leaf entry equals `container` when both
    // populated. Empty when no nested chain was detected.
    QList<qiftop::backend::ContainerInfo> containerChain;

    // Canonical key used by models to identify a flow across updates.
    // Includes direction so aggregated inbound/outbound rows for the same
    // peer never collide.
    [[nodiscard]] QString key() const
    {
        return QStringLiteral("%1|%2|%3.%4|%5.%6")
            .arg(static_cast<int>(proto))
            .arg(static_cast<int>(direction))
            .arg(local.address.toString()).arg(local.port)
            .arg(remote.address.toString()).arg(remote.port);
    }

    // Allocation-light equivalent of key() for hash lookups (see FlowKey).
    [[nodiscard]] FlowKey flowKey() const
    {
        return FlowKey{FlowKey::normalised(local.address),
                       FlowKey::normalised(remote.address),
                       local.port, remote.port, proto, direction};
    }
};

Q_DECLARE_METATYPE(Connection)
Q_DECLARE_METATYPE(QList<Connection>)
