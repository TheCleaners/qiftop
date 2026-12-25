#include "aggregate/ConnectionAggregator.h"

#include "backend/PlatformInfo.h"
#include "dns/DnsResolver.h"
#include "util/ConnectionHeuristics.h"

#include <algorithm>
#include <optional>
#include <tuple>
#include <utility>

namespace qiftop::aggregate {

namespace {

class RowUpdateRuns {
public:
    template <typename Send>
    void add(int row, Send send)
    {
        if (m_first < 0) {
            m_first = row;
            m_last = row;
            return;
        }
        if (row == m_last + 1) {
            m_last = row;
            return;
        }
        send(m_first, m_last);
        m_first = row;
        m_last = row;
    }

    template <typename Send>
    void flush(Send send)
    {
        if (m_first < 0)
            return;
        send(m_first, m_last);
        m_first = -1;
        m_last = -1;
    }

private:
    int m_first = -1;
    int m_last = -1;
};

void dropOldSamples(QList<ConnectionAggregator::RateSample> &samples, qint64 cutoffMs)
{
    qsizetype n = 0;
    while (n < samples.size() && samples[n].timeMs < cutoffMs)
        ++n;
    if (n > 0)
        samples.remove(0, n);
}

void addSample(QList<ConnectionAggregator::RateSample> &samples,
               ConnectionAggregator::RateSample s, qint64 cutoffMs)
{
    while (!samples.isEmpty() && samples.last().rate <= s.rate)
        samples.removeLast();
    samples.append(s);
    dropOldSamples(samples, cutoffMs);
}

} // namespace

ConnectionAggregator::ConnectionAggregator(QObject *parent)
    : QObject(parent)
{
    m_elapsed.start();
    std::tie(m_ephemeralLow, m_ephemeralHigh) = qiftop::platform::ephemeralPortRange();
    m_loopbackAddrs.insert(QHostAddress(QHostAddress::LocalHost));
    m_loopbackAddrs.insert(QHostAddress(QHostAddress::LocalHostIPv6));
}

void ConnectionAggregator::setDnsResolver(DnsResolver *resolver)
{
    if (m_resolver == resolver) return;
    if (m_resolver)
        disconnect(m_resolver, nullptr, this, nullptr);
    m_resolver = resolver;
    if (m_resolver) {
        connect(m_resolver, &DnsResolver::resolved,
                this,       &ConnectionAggregator::onResolved);
    }
}

void ConnectionAggregator::setHostnameResolutionEnabled(bool enabled)
{
    if (m_resolveEnabled == enabled) return;
    m_resolveEnabled = enabled;
    if (!m_rows.isEmpty())
        emit viewDataChanged();
    if (!enabled && m_resolver)
        m_resolver->cancelPending();
    if (enabled && m_resolver) {
        for (const Row &r : std::as_const(m_rows)) {
            requestResolution(r.current.local.address);
            requestResolution(r.current.remote.address);
        }
    }
}

void ConnectionAggregator::setLocalAddresses(QSet<QHostAddress> addrs)
{
    // Loopback addresses live in m_loopbackAddrs (set once in the ctor);
    // m_localAddrs only ever contains this host's non-loopback iface IPs.
    addrs.remove(QHostAddress(QHostAddress::LocalHost));
    addrs.remove(QHostAddress(QHostAddress::LocalHostIPv6));
    if (addrs == m_localAddrs) return;
    m_localAddrs = std::move(addrs);
    m_newRowsUnknown = 2; // directions, part of a row's key, may change with them
    if (!m_rows.isEmpty() && m_resolveEnabled && m_aliasIfaceAddrsAsLocalhost)
        emit viewDataChanged();
}

void ConnectionAggregator::setResolveIfaceAddrsAsLocalhost(bool v)
{
    if (v == m_aliasIfaceAddrsAsLocalhost) return;
    m_aliasIfaceAddrsAsLocalhost = v;
    if (!m_rows.isEmpty() && m_resolveEnabled)
        emit viewDataChanged();
}

void ConnectionAggregator::setThroughputMaxMode(ThroughputMaxMode m)
{
    if (m == m_maxMode) return;
    m_maxMode = m;
    if (!m_rows.isEmpty())
        emit viewDataChanged();
}

void ConnectionAggregator::setThroughputWindowMs(int ms)
{
    ms = ms < 1000 ? 1000 : ms;
    if (ms == m_windowMs) return;
    m_windowMs = ms;
    // Trim any now-out-of-window samples lazily on the next tick. Repaint
    // so the displayed Max columns reflect the new window immediately.
    if (!m_rows.isEmpty() && m_maxMode == ThroughputMaxMode::Windowed) {
        const qint64 cutoff = m_lastElapsedMs - m_windowMs;
        for (Row &r : m_rows) {
            dropOldSamples(r.rxSamples, cutoff);
            dropOldSamples(r.txSamples, cutoff);
        }
        emit viewDataChanged();
    }
}

double ConnectionAggregator::rxReference(const Row &r) const
{
    if (m_maxMode == ThroughputMaxMode::CumulativeAverage)
        return r.samples > 0 ? r.rxSum / double(r.samples) : 0.0;
    return r.rxSamples.isEmpty() ? 0.0 : r.rxSamples.first().rate;
}

double ConnectionAggregator::txReference(const Row &r) const
{
    if (m_maxMode == ThroughputMaxMode::CumulativeAverage)
        return r.samples > 0 ? r.txSum / double(r.samples) : 0.0;
    return r.txSamples.isEmpty() ? 0.0 : r.txSamples.first().rate;
}

bool ConnectionAggregator::isForwardedFlow(const Connection &c) const
{
    return qiftop::heuristics::isForwardedFlow(c, m_localAddrs, m_loopbackAddrs, m_broadcastAddrs);
}

QString ConnectionAggregator::displayHost(const QHostAddress &addr) const
{
    if (m_resolveEnabled) {
        if (m_loopbackAddrs.contains(addr))
            return QStringLiteral("localhost");
        if (m_aliasIfaceAddrsAsLocalhost && m_localAddrs.contains(addr))
            return QStringLiteral("localhost");
        if (m_resolver) {
            const QString cached = m_resolver->cachedName(addr);
            if (!cached.isEmpty())
                return cached;
        }
    }
    return addr.toString();
}

QString ConnectionAggregator::cachedHostname(const QHostAddress &addr) const
{
    return (m_resolveEnabled && m_resolver) ? m_resolver->cachedName(addr)
                                            : QString();
}

QString ConnectionAggregator::protoLabel(const Connection &c) const
{
    QString base = l4ProtoToString(c.proto);
    // With DNS resolution on the addresses are hostnames, so the family
    // is no longer visually obvious — tag TCP/UDP rows with v4/v6 so the
    // user can tell e.g. an A vs AAAA flow at a glance.
    if (m_resolveEnabled
        && (c.proto == L4Proto::Tcp || c.proto == L4Proto::Udp))
    {
        const bool v6 = c.local.isIPv6() || c.remote.isIPv6();
        base += v6 ? QStringLiteral("v6") : QStringLiteral("v4");
    }
    return base;
}

namespace {
// host:port, or just the host for protocols without ports. An ICMP echo id
// tells concurrent pings to the same host apart.
QString withPort(const QString &host, const Endpoint &ep, L4Proto proto)
{
    if (l4proto::isIcmp(proto) && ep.port != 0)
        return QStringLiteral("%1 (id %2)").arg(host, QString::number(ep.port));
    if (!l4proto::hasPorts(proto))
        return host;
    const QString portStr = ep.port == 0 ? QStringLiteral("*")
                                          : QString::number(ep.port);
    return ep.isIPv6() && host == ep.address.toString()
        ? QStringLiteral("[%1]:%2").arg(host, portStr)
        : QStringLiteral("%1:%2").arg(host, portStr);
}
} // namespace

QString ConnectionAggregator::endpointText(const Endpoint &ep, L4Proto proto) const
{
    return withPort(displayHost(ep.address), ep, proto);
}

QString ConnectionAggregator::endpointCopyText(const Endpoint &ep, L4Proto proto) const
{
    // Like endpointText, but non-loopback iface addresses are emitted as
    // their numeric IP (never "localhost").
    const bool numeric = m_resolveEnabled && m_localAddrs.contains(ep.address);
    return withPort(numeric ? ep.address.toString() : displayHost(ep.address), ep, proto);
}

QString ConnectionAggregator::copyTextForEndpoint(int row, FlowEnd which) const
{
    if (row < 0 || row >= m_rows.size()) return {};
    const Connection &c = m_rows[row].current;
    const bool srcIsLocal = (c.direction != Direction::Inbound);
    const Endpoint &ep = (which == FlowEnd::Source)
        ? (srcIsLocal ? c.local  : c.remote)
        : (srcIsLocal ? c.remote : c.local);
    return endpointCopyText(ep, c.proto);
}

QString ConnectionAggregator::copyTextForFlow(int row) const
{
    if (row < 0 || row >= m_rows.size()) return {};
    const Connection &c = m_rows[row].current;
    const QString src = copyTextForEndpoint(row, FlowEnd::Source);
    const QString dst = copyTextForEndpoint(row, FlowEnd::Destination);
    const QString iface = c.iface.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(c.iface);
    return QStringLiteral("%1  %2 → %3%4")
        .arg(protoLabel(c), src, dst, iface);
}

QString ConnectionAggregator::peerAddressText(int row) const
{
    if (row < 0 || row >= m_rows.size()) return {};
    const Connection &c = m_rows[row].current;
    const Endpoint &peer = c.remote; // `local` is this host, whoever connected
    if (peer.address.isNull()) return {};
    return peer.address.toString();
}

void ConnectionAggregator::requestResolution(const QHostAddress &addr)
{
    if (m_resolveEnabled && m_resolver && !addr.isNull())
        m_resolver->resolve(addr);
}

ConnectionAggregator::~ConnectionAggregator() = default;

std::optional<ConnectionAggregator::Counters>
ConnectionAggregator::countersUnderOtherKey(const FlowKey &k) const
{
    for (const bool swapped : {false, true}) {
        FlowKey other = k;
        if (swapped) {
            std::swap(other.localAddress, other.remoteAddress);
            std::swap(other.localPort, other.remotePort);
        }
        const auto seen = [&](quint64 rx, quint64 tx) {
            return swapped ? Counters{tx, rx, 0, 0} : Counters{rx, tx, 0, 0};
        };
        for (const Direction d : {Direction::Unknown, Direction::Outbound, Direction::Inbound}) {
            if (!swapped && d == k.direction)
                continue;
            other.direction = d;
            if (const auto p = m_prev.constFind(other); p != m_prev.constEnd())
                return seen(p->rxBytes, p->txBytes);
            if (const auto m = m_udpMembers.constFind(other); m != m_udpMembers.constEnd() && m->tick + 1 == m_tick)
                return seen(m->now.rxBytes, m->now.txBytes);
        }
    }
    return std::nullopt;
}

// One row per peer for UDP and incoming pings; everything else unchanged.
QList<Connection> ConnectionAggregator::combineByPeer(const QList<Connection> &connections,
                                                      qint64 nowMs)
{
    ++m_tick;
    QList<Connection>    out;
    QList<UdpAggState *> rows;
    out.reserve(connections.size());
    for (const Connection &c : connections) {
        // Incoming pings too: the kernel answers them, and a peer that
        // checks on us with one short ping after another is one row.
        const bool pinged = l4proto::isIcmp(c.proto) && c.direction == Direction::Inbound;
        if (!pinged && (c.proto != L4Proto::Udp || c.direction == Direction::Unknown)) {
            out.append(c);
            continue;
        }
        const FlowKey memberKey = c.flowKey();
        FlowKey       rowKey    = memberKey;
        quint16 &ownPort = c.direction == Direction::Outbound ? rowKey.localPort
                                                              : rowKey.remotePort;
        const quint16 port = std::exchange(ownPort, 0);

        UdpAggMember &mem = m_udpMembers[memberKey];
        if (!mem.row)
            mem.row = &m_udpAgg[rowKey];
        if (mem.tick + 1 < m_tick || mem.tick == 0) { // not in the previous snapshot
            const auto was = countersUnderOtherKey(memberKey);
            mem.isNew    = true;
            mem.oldKnown = was.has_value();
            mem.old      = was.value_or(mem.now);
        }
        UdpAggState &row = *mem.row;
        if (mem.tick != m_tick) {
            mem.tick   = m_tick;
            mem.before = std::exchange(mem.now, {});
        }
        // The same flow can be listed twice (conntrack zones): count it once.
        mem.now.rxBytes   = std::max(mem.now.rxBytes, c.rxBytes);
        mem.now.txBytes   = std::max(mem.now.txBytes, c.txBytes);
        mem.now.rxPackets = std::max(mem.now.rxPackets, c.rxPackets);
        mem.now.txPackets = std::max(mem.now.txPackets, c.txPackets);
        mem.lastSeenMs = row.lastSeenMs = nowMs;

        // The row shows one member's process. Any order may come in: prefer
        // one that has a process, then the one shown so far, then the busiest.
        const bool owned = c.process.pid > 0;
        const bool first = row.tick != m_tick;
        if (first) {
            row.tick = m_tick;
            row.old  = row.total;
            rows.append(&row);
        }
        const auto rank = [&](bool hasOwner, quint16 p, const Connection &f) {
            return std::tuple(hasOwner, p == row.leadPort, f.rxBytes + f.txBytes);
        };
        // leadPort is still the previous snapshot's until the row is finished.
        if (first || rank(owned, port, c) > rank(row.leadOwned, row.snapshotPort, row.snapshot)) {
            row.snapshot     = c;
            row.snapshotPort = port;
            row.leadOwned    = owned;
        }
    }

    // Add what each member moved, and forget the ones that are gone (what they
    // contributed stays in the total). Members go before their rows.
    // Not in one loop: erase() may move an entry that was already visited.
    for (UdpAggMember &m : m_udpMembers) {
        if (m.tick == m_tick) {
            const bool reset = m.now.rxBytes < m.before.rxBytes
                            || m.now.txBytes < m.before.txBytes;
            const Counters from = reset ? Counters{} : m.before;
            Counters &t = m.row->total;
            t.rxBytes   += m.now.rxBytes - from.rxBytes;
            t.txBytes   += m.now.txBytes - from.txBytes;
            t.rxPackets += m.now.rxPackets - std::min(from.rxPackets, m.now.rxPackets);
            t.txPackets += m.now.txPackets - std::min(from.txPackets, m.now.txPackets);
            if (std::exchange(m.isNew, false)) {
                // Fewer now than then: another flow with the same ports.
                const bool same = m.now.rxBytes >= m.old.rxBytes
                               && m.now.txBytes >= m.old.txBytes;
                const Counters old = same && m.oldKnown   ? m.old
                                   : m_newRowsUnknown > 0 ? m.now
                                   : same                 ? m.old : Counters{};
                // `total` has had `from` since before.
                Counters &o = m.row->old;
                o.rxBytes += old.rxBytes - std::min(from.rxBytes, old.rxBytes);
                o.txBytes += old.txBytes - std::min(from.txBytes, old.txBytes);
            }
        }
    }

    for (UdpAggState *row : std::as_const(rows)) {
        row->leadPort = row->snapshotPort;
        Connection &c = out.emplace_back(std::move(row->snapshot));
        (c.direction == Direction::Outbound ? c.local.port : c.remote.port) = 0;
        c.rxBytes   = row->total.rxBytes;   c.txBytes   = row->total.txBytes;
        c.rxPackets = row->total.rxPackets; c.txPackets = row->total.txPackets;
        m_combined.insert(c.flowKey(), row->old);
        row->snapshot = {};
    }
    return out;
}

void ConnectionAggregator::setUdpAggregateByPeer(bool v)
{
    if (v != m_udpAggregateByPeer) {
        m_udpMembers.clear();
        m_udpAgg.clear();
        m_newRowsUnknown = 1; // the same flows get new keys
    }
    m_udpAggregateByPeer = v;
}

void ConnectionAggregator::updateConnections(QList<Connection> connections, qint64 sampleMs)
{
    const qint64 nowMs     = m_elapsed.elapsed();
    const qint64 deltaMs   = m_clock.advance(sampleMs, nowMs); // 0: no baseline
    m_lastElapsedMs        = nowMs;
    const double deltaSecs = deltaMs / 1000.0;
    m_hasRates             = deltaMs > 0;
    const qsizetype listed = connections.size();

    // --- compute Direction (heuristic fallback when wire says Unknown) ---
    for (Connection &c : connections) {
        if (c.direction != Direction::Unknown) continue;
        c.direction = qiftop::heuristics::inferDirection(
            c, m_localAddrs, m_loopbackAddrs, m_ephemeralLow, m_ephemeralHigh);
    }

    // --- derive AttributionReason when the backend left it unset ---
    // The wire default is Resolved, so "Resolved with no pid" means the
    // backend never set it (in-process conntrack, older agents without
    // `attribution-reason`). Derive it with the same heuristic the agent
    // uses, so "(forwarded)" grouping, the reason label and the `reason=`
    // filter work on every transport. Skipped until this host's addresses
    // are known: with an empty set every non-loopback flow would look
    // forwarded.
    if (!m_localAddrs.isEmpty()) {
        for (Connection &c : connections) {
            if (c.process.pid > 0 || c.reason != AttributionReason::Resolved)
                continue;
            c.reason = qiftop::heuristics::attributionReason(
                c, m_localAddrs, m_loopbackAddrs, m_broadcastAddrs);
        }
    }

    m_combined.clear();
    if (m_udpAggregateByPeer)
        connections = combineByPeer(connections, nowMs);

    // Index the (post-aggregation) snapshot by key.
    QHash<FlowKey, Connection> incoming;
    incoming.reserve(connections.size());
    for (const Connection &c : std::as_const(connections)) {
        const FlowKey key = c.flowKey();
        const auto it = incoming.find(key);
        if (it == incoming.end())
            incoming.insert(key, c);
        // Listed twice: conntrack zones track the same packets once each.
        else if (c.rxBytes + c.txBytes > it->rxBytes + it->txBytes)
            *it = c;
    }

    // What a flow had moved when the previous snapshot was taken; nothing if
    // that can't be known. A flow that wasn't listed then has moved all its
    // bytes since: many are over before a second snapshot could show them.
    const auto baseline = [&](const FlowKey &k, const Connection &c,
                              const Row *stale) -> std::optional<Counters> {
        if (deltaMs <= 0)
            return std::nullopt;
        if (const auto combined = m_combined.constFind(k); combined != m_combined.constEnd())
            return *combined;
        const auto of = [](const Connection &p) { return Counters{p.rxBytes, p.txBytes, 0, 0}; };
        if (const auto p = m_prev.constFind(k); p != m_prev.constEnd())
            return of(*p);
        if (const auto was = countersUnderOtherKey(k);
            was && c.rxBytes >= was->rxBytes && c.txBytes >= was->txBytes)
            return was;
        if (m_newRowsUnknown > 0)
            return std::nullopt;
        // Back after missing from some snapshots, unless it is a new flow with
        // an old one's ports.
        if (stale && c.rxBytes >= stale->current.rxBytes && c.txBytes >= stale->current.txBytes)
            return of(stale->current);
        return Counters{};
    };

    // --- update existing rows / mark survivors as stale ---
    const qint64 windowCutoff = nowMs - m_windowMs;
    const auto applyRates = [&](Row &r, const Connection &c, const std::optional<Counters> &from) {
        const auto rate = [&](quint64 now, quint64 before) {
            return now >= before ? static_cast<double>(now - before) / deltaSecs : 0.0;
        };
        const double rawRx = from ? rate(c.rxBytes, from->rxBytes) : 0.0;
        const double rawTx = from ? rate(c.txBytes, from->txBytes) : 0.0;
        r.rxRaw = rawRx;
        r.txRaw = rawTx;
        if (m_rateSmoothingMs > 0) {
            if (deltaMs > 0) {
                r.rxTarget = qiftop::heuristics::emaUpdate(
                    r.rxTarget, rawRx, double(deltaMs), double(m_rateSmoothingMs));
                r.txTarget = qiftop::heuristics::emaUpdate(
                    r.txTarget, rawTx, double(deltaMs), double(m_rateSmoothingMs));
            } else {
                r.rxTarget = rawRx;
                r.txTarget = rawTx;
            }
            const int durRise = m_pollIntervalMs > 0 ? m_pollIntervalMs : 1000;
            const int durFall = std::max(100, durRise / 3);
            r.rxAnimFrom    = r.rxRate;
            r.rxAnimStartMs = nowMs;
            r.rxAnimDurMs   = (r.rxTarget < r.rxRate) ? durFall : durRise;
            r.txAnimFrom    = r.txRate;
            r.txAnimStartMs = nowMs;
            r.txAnimDurMs   = (r.txTarget < r.txRate) ? durFall : durRise;
        } else {
            r.rxRate    = rawRx;
            r.txRate    = rawTx;
            r.rxTarget  = rawRx;
            r.txTarget  = rawTx;
            r.rxAnimDurMs = 0;
            r.txAnimDurMs = 0;
        }
        addSample(r.rxSamples, {nowMs, rawRx}, windowCutoff);
        addSample(r.txSamples, {nowMs, rawTx}, windowCutoff);
        r.rxSum += rawRx;
        r.txSum += rawTx;
        ++r.samples;
    };
    RowUpdateRuns updatedRows;
    for (qsizetype i = 0; i < m_rows.size(); ++i) {
        Row &r = m_rows[i];
        const FlowKey k = r.current.flowKey();
        auto it = incoming.constFind(k);
        if (it != incoming.constEnd()) {
            const Connection &c = it.value();
            applyRates(r, c, baseline(k, c, r.stale ? &r : nullptr));

            r.current    = c;
            r.lastSeenMs = nowMs;
            r.stale      = false;
            updatedRows.add(int(i), [this](int first, int last) {
                emit rowsUpdated(first, last);
            });
        } else if (!r.stale) {
            r.stale  = true;
            r.rxRate = 0.0;
            r.txRate = 0.0;
            r.rxRaw  = 0.0;
            r.txRaw  = 0.0;
            r.rxTarget = 0.0;
            r.txTarget = 0.0;
            r.rxAnimDurMs = 0;
            r.txAnimDurMs = 0;
            updatedRows.add(int(i), [this](int first, int last) {
                emit rowsUpdated(first, last);
            });
        }
    }
    updatedRows.flush([this](int first, int last) {
        emit rowsUpdated(first, last);
    });

    // --- prune rows that have been stale longer than the retention window ---
    // Back to front, as maximal contiguous runs: one remove() + ONE
    // rowsAboutToBeRemoved/rowsRemoved pair per run instead of per row. Each
    // per-row removeAt() shifted every later row and cost the model, both
    // proxies and the view a full remove round-trip; a burst of short flows
    // (appended together, expiring together) now goes in one step.
    const auto expired = [&](const Row &r) {
        return r.stale && nowMs - r.lastSeenMs > staleRetentionMs(r.current.proto);
    };
    for (qsizetype hi = m_rows.size() - 1; hi >= 0;) {
        if (!expired(m_rows[hi])) {
            --hi;
            continue;
        }
        qsizetype lo = hi;
        while (lo > 0 && expired(m_rows[lo - 1]))
            --lo;
        emit rowsAboutToBeRemoved(int(lo), int(hi));
        m_rows.remove(lo, hi - lo + 1);
        emit rowsRemoved();
        hi = lo - 1;
    }
    m_keyToIdx.clear();
    for (qsizetype i = 0; i < m_rows.size(); ++i)
        m_keyToIdx.insert(m_rows[i].current.flowKey(), i);

    // --- append rows for previously-unseen flows ---
    QList<Connection> additions;
    for (auto it = incoming.constBegin(); it != incoming.constEnd(); ++it) {
        if (!m_keyToIdx.contains(it.key()))
            additions.append(it.value());
    }
    if (!additions.isEmpty()) {
        const int firstNew = int(m_rows.size());
        emit rowsAboutToBeInserted(firstNew, firstNew + int(additions.size()) - 1);
        for (const Connection &c : std::as_const(additions)) {
            Row r;
            if (const auto from = baseline(c.flowKey(), c, nullptr))
                applyRates(r, c, from);
            r.current    = c;
            r.lastSeenMs = nowMs;
            m_rows.append(std::move(r));
            m_keyToIdx.insert(c.flowKey(), m_rows.size() - 1);
            if (m_resolveEnabled && m_resolver) {
                requestResolution(c.local.address);
                requestResolution(c.remote.address);
            }
        }
        emit rowsInserted();
    }

    // Ask again for names that failed or that the cache has dropped, a few
    // rows at a time. Known ones cost a lookup.
    if (m_resolveEnabled && m_resolver && !m_rows.isEmpty()) {
        constexpr qsizetype kRowsPerTick = 128;
        for (qsizetype n = std::min(kRowsPerTick, m_rows.size()); n > 0; --n) {
            m_nextNameCheck = (m_nextNameCheck + 1) % m_rows.size();
            const Connection &c = m_rows[m_nextNameCheck].current;
            requestResolution(c.local.address);
            requestResolution(c.remote.address);
        }
    }

    // Kept as long as the rows themselves, or a row would return with an old
    // total. Not earlier in here: a flow listed under another key now needs them.
    m_udpMembers.removeIf([&](const auto &e) {
        return nowMs - e.value().lastSeenMs > staleRetentionMs(e.key().proto);
    });
    std::erase_if(m_udpAgg, [&](const auto &e) {
        return nowMs - e.second.lastSeenMs > staleRetentionMs(e.first.proto);
    });

    m_prev = std::move(incoming);
    // The next snapshot's new rows may be old flows if this one was cut off, or
    // empty because connections couldn't be read.
    if (m_newRowsUnknown > 0) --m_newRowsUnknown;
    if (listed == 0 || listed >= kSnapshotCap)
        m_newRowsUnknown = std::max(m_newRowsUnknown, 1);
}

void ConnectionAggregator::applyAttributionPatch(const QList<Connection> &patch)
{
    QList<int> changed;
    for (const Connection &p : patch) {
        bool any = false;
        auto it = m_keyToIdx.constFind(p.flowKey());
        if (it == m_keyToIdx.constEnd())
            continue; // flow gone, or a UDP-aggregated row with a synthetic key
        Connection &cur = m_rows[it.value()].current;

        // Patch toward MORE information only; never overwrite a good value
        // with an empty one (a later full snapshot owns the freshest cheap
        // result). Bytes/rates/timestamps are deliberately untouched.
        if (p.process.valid() && cur.process != p.process) {
            cur.process = p.process;
            cur.reason  = p.reason;
            any = true;
        }
        if (p.container.valid() && cur.container != p.container) {
            cur.container = p.container;
            any = true;
        }
        if (!p.containerChain.isEmpty() && cur.containerChain != p.containerChain) {
            cur.containerChain = p.containerChain;
            any = true;
        }
        if (any)
            changed.append(it.value());
    }
    std::ranges::sort(changed);
    changed.erase(std::ranges::unique(changed).begin(), changed.end());
    RowUpdateRuns updatedRows;
    const auto send = [this](int first, int last) { emit rowsUpdated(first, last); };
    for (const int row : std::as_const(changed))
        updatedRows.add(row, send);
    updatedRows.flush(send);
}

void ConnectionAggregator::advanceSmoothing()
{
    if (m_rateSmoothingMs <= 0 || m_rows.isEmpty())
        return;
    const qint64 nowMs = m_elapsed.elapsed();
    RowUpdateRuns updatedRows;
    for (qsizetype i = 0; i < m_rows.size(); ++i) {
        Row &r = m_rows[i];
        if (r.stale) continue;
        bool moved = false;
        auto step = [&](double &disp, double &animFrom, qint64 &startMs,
                        int &durMs, double target) {
            if (durMs <= 0) return;
            const double t = double(nowMs - startMs) / double(durMs);
            if (t >= 1.0) {
                if (qAbs(disp - target) > 1.0) moved = true;
                disp   = target;
                durMs  = 0;
                return;
            }
            if (t <= 0.0) return;
            const double eased = qiftop::heuristics::easeOutCubic(t);
            const double v = animFrom + (target - animFrom) * eased;
            if (qAbs(v - disp) > 1.0) moved = true;
            disp = v;
        };
        step(r.rxRate, r.rxAnimFrom, r.rxAnimStartMs, r.rxAnimDurMs, r.rxTarget);
        step(r.txRate, r.txAnimFrom, r.txAnimStartMs, r.txAnimDurMs, r.txTarget);
        if (moved)
            updatedRows.add(int(i), [this](int first, int last) {
                emit rowsUpdated(first, last);
            });
    }
    updatedRows.flush([this](int first, int last) {
        emit rowsUpdated(first, last);
    });
}

void ConnectionAggregator::onResolved(const QHostAddress &addr, const QString & /*hostname*/)
{
    if (!m_resolveEnabled || m_rows.isEmpty())
        return;

    RowUpdateRuns updatedRows;
    for (qsizetype i = 0; i < m_rows.size(); ++i) {
        const Connection &c = m_rows[i].current;
        if (c.local.address == addr || c.remote.address == addr)
            updatedRows.add(int(i), [this](int first, int last) {
                emit rowsUpdated(first, last);
            });
    }
    updatedRows.flush([this](int first, int last) {
        emit rowsUpdated(first, last);
    });
}

} // namespace qiftop::aggregate
