#pragma once

// Pure, header-only helpers extracted from ConnectionModel so they can
// be unit-tested without instantiating a Qt model / proxy / DNS stack.
// Anything here MUST stay free of QObject / signal-slot / event-loop
// dependencies — Qt value types (QHostAddress, QSet) are fine.
//
// Lives in util/ (not ui/) so the agent and any future libqiftop
// consumer can use it without violating layering rule §2 #2.

#include <QHostAddress>
#include <QSet>

#include "backend/Connection.h"

namespace qiftop::heuristics {

// This host's addresses and the broadcast addresses of its networks, from
// interface addresses written as "address/prefix length".
struct LinkAddresses {
    QSet<QHostAddress> local, broadcast;

    void add(const QString &cidr)
    {
        const qsizetype slash = cidr.indexOf(QLatin1Char('/'));
        const QHostAddress a(cidr.left(slash));
        if (a.isNull()) return;
        local.insert(a);
        bool ok = false;
        const int bits = slash < 0 ? -1 : cidr.mid(slash + 1).toInt(&ok);
        if (ok && a.protocol() == QAbstractSocket::IPv4Protocol && bits > 0 && bits < 31)
            broadcast.insert(QHostAddress(a.toIPv4Address() | (0xffffffffU >> bits)));
    }
};

// Returns true iff neither end of the flow is one of "this host"'s own
// addresses (loopback or any local interface address). Such flows are
// being routed *through* this host (NAT/masquerade, IP forwarding) and
// the inbound/outbound concept relative to "us" is meaningless.
[[nodiscard]] inline bool isForwardedFlow(const Connection &c,
                                          const QSet<QHostAddress> &localAddrs,
                                          const QSet<QHostAddress> &loopbackAddrs,
                                          const QSet<QHostAddress> &broadcastAddrs = {})
{
    const auto isOurs = [&](const QHostAddress &a) {
        return loopbackAddrs.contains(a) || localAddrs.contains(a);
    };
    // We are among the receivers of these, or they never cross a router. (IPv4
    // link-local does: containers reach a cloud's 169.254.169.254 through us.)
    const auto staysOnLink = [&](const QHostAddress &a) {
        return a.isMulticast() || a.isBroadcast() || broadcastAddrs.contains(a)
            || (a.isLinkLocal() && a.protocol() == QAbstractSocket::IPv6Protocol);
    };
    if (staysOnLink(c.local.address) || staysOnLink(c.remote.address))
        return false;
    return !isOurs(c.local.address) && !isOurs(c.remote.address);
}

// Explain why a flow is / isn't attributed to a local process. Mirrors
// the server-side computation so clients can derive the reason when the
// agent doesn't advertise the `attribution-reason` capability (older
// agents, or the in-process backend). Order matters: a flow with a PID is
// always Resolved; otherwise forwarded beats teardown beats generic.
[[nodiscard]] inline AttributionReason attributionReason(
    const Connection &c,
    const QSet<QHostAddress> &localAddrs,
    const QSet<QHostAddress> &loopbackAddrs,
    const QSet<QHostAddress> &broadcastAddrs = {})
{
    if (c.process.pid > 0)
        return AttributionReason::Resolved;
    if (isForwardedFlow(c, localAddrs, loopbackAddrs, broadcastAddrs))
        return AttributionReason::Forwarded;
    if (c.proto == L4Proto::Tcp) {
        switch (c.tcpState) {
        case TcpState::FinWait:
        case TcpState::CloseWait:
        case TcpState::LastAck:
        case TcpState::TimeWait:
        case TcpState::Close:
            return AttributionReason::Orphaned;
        default:
            break;
        }
    }
    return AttributionReason::NoLocalSocket;
}

// Client-side direction inference. Two-stage:
//   1. Ephemeral-port heuristic (/proc/sys/net/ipv4/ip_local_port_range):
//      whichever side's port is in the ephemeral range initiated.
//   2. Well-known-on-both-sides fallback (e.g. mDNS 5353↔5353, DHCP
//      68↔67): if exactly one endpoint is local, that side initiated.
// Both-local stays Unknown; neither-local is a forwarded flow.
[[nodiscard]] inline Direction inferDirection(const Connection &c,
                                              const QSet<QHostAddress> &localAddrs,
                                              const QSet<QHostAddress> &loopbackAddrs,
                                              quint16 ephemeralLow,
                                              quint16 ephemeralHigh)
{
    if (l4proto::isIcmp(c.proto)) {      // the echo id sits on the pinging side
        if (c.local.port != 0 && c.remote.port == 0) return Direction::Outbound;
        if (c.remote.port != 0 && c.local.port == 0) return Direction::Inbound;
        return Direction::Unknown;
    }
    if (!l4proto::hasPorts(c.proto))
        return Direction::Unknown;
    const bool lEph = c.local.port  >= ephemeralLow && c.local.port  <= ephemeralHigh;
    const bool rEph = c.remote.port >= ephemeralLow && c.remote.port <= ephemeralHigh;
    if (lEph && !rEph) return Direction::Outbound;
    if (rEph && !lEph) return Direction::Inbound;
    const bool lLocal = localAddrs.contains(c.local.address)
                        || loopbackAddrs.contains(c.local.address);
    const bool rLocal = localAddrs.contains(c.remote.address)
                        || loopbackAddrs.contains(c.remote.address);
    if (lLocal && !rLocal) return Direction::Outbound;
    if (rLocal && !lLocal) return Direction::Inbound;
    return Direction::Unknown;
}

// dt-aware exponential moving average. tauMs is the smoothing time
// constant in milliseconds; 0 means "no smoothing" (returns raw).
// dtMs ≤ 0 is treated as "no time elapsed" and also returns raw, so
// the very first sample of a series doesn't blend into stale zeros.
[[nodiscard]] inline double emaUpdate(double prev, double raw, double dtMs, double tauMs)
{
    if (tauMs <= 0.0 || dtMs <= 0.0)
        return raw;
    const double alpha = dtMs / (tauMs + dtMs);
    return alpha * raw + (1.0 - alpha) * prev;
}

// Cubic ease-out: f(0)=0, f(1)=1, fast start, smooth landing.
// Used to tween the display rate from its prior value to the new EMA
// target over a poll interval so changes animate rather than step.
// t is clamped to [0,1] by the caller.
[[nodiscard]] inline double easeOutCubic(double t)
{
    const double u = 1.0 - t;
    return 1.0 - u * u * u;
}

} // namespace qiftop::heuristics
