#pragma once

#include <optional>

#include <QHash>
#include <QHostAddress>
#include <QSet>
#include <QString>
#include <QtGlobal>

#include "backend/Connection.h"

// Birth-event attribution cache (v0.4 eBPF birth+conntrack hybrid).
//
// An eBPF program records (pid, comm, uid, direction, starttime, first-seen) at
// flow BIRTH — the instant connect()/accept()/first UDP send fires, in the
// owning process's context, BEFORE a short-lived process can exit. A userspace
// reader inserts those into this cache; the BpfBirthResolver looks each
// conntrack flow up here FIRST, recovering the pid that sock_diag would miss
// because the process is already gone by the 1 s dump.
//
// Widgets-free, header-only, no platform headers, no Qt event loop — pure data
// structure, unit-tested without loading any BPF (events are injected). The
// real eBPF loader lives in backend/linux and feeds insert().

namespace qiftop::backend {

// Direction-AGNOSTIC 5-tuple key. Deliberately NOT AttributionFlowKey: the
// birth event and the conntrack flow may infer/observe direction differently
// (birth knows it definitionally from connect-vs-accept; conntrack's is a
// heuristic), and ifIndex may differ between the socket's bound device and the
// flow's egress device. Correlating on {proto, local, remote} alone is what
// reliably matches a birth to its conntrack flow.
struct BirthKey {
    L4Proto      proto = L4Proto::Unknown;
    QHostAddress localAddress;
    quint16      localPort = 0;
    QHostAddress remoteAddress;
    quint16      remotePort = 0;
    // From another network namespace than ours (a container). Its addresses
    // mean something else there: its 127.0.0.1 isn't ours.
    bool         foreign = false;

    friend bool operator==(const BirthKey &, const BirthKey &) = default;
};

[[nodiscard]] inline BirthKey birthKeyOf(const Connection &c)
{
    return BirthKey{
        .proto         = c.proto,
        .localAddress  = c.socketLocal().address,
        .localPort     = c.socketLocal().port,
        .remoteAddress = c.socketRemote().address,
        .remotePort    = c.socketRemote().port,
    };
}

// An unconnected UDP send from an unbound socket: the kernel hasn't chosen the
// source address yet, so the birth carries 0.0.0.0 / :: as its local end.
[[nodiscard]] inline bool isWildcardBirth(const BirthKey &k)
{
    return k.localAddress == QHostAddress(QHostAddress::AnyIPv4)
        || k.localAddress == QHostAddress(QHostAddress::AnyIPv6);
}

// The key such a birth would have for this flow.
[[nodiscard]] inline BirthKey wildcardBirthKeyOf(const Connection &c)
{
    BirthKey k = birthKeyOf(c);
    k.localAddress = QHostAddress(
        c.local.address.protocol() == QAbstractSocket::IPv6Protocol
            ? QHostAddress::AnyIPv6 : QHostAddress::AnyIPv4);
    return k;
}

inline size_t qHash(const BirthKey &k, size_t seed = 0) noexcept
{
    return qHashMulti(seed,
                      static_cast<quint8>(k.proto),
                      k.localAddress,
                      k.localPort,
                      k.remoteAddress,
                      k.remotePort,
                      k.foreign);
}

// One captured birth. starttime is the owning process's /proc/<pid>/stat field
// 22 (jiffies since boot), snapshotted at insert so a later lookup can reject a
// recycled PID (AGENTS.md §8a rule 2).
struct BirthRecord {
    qint32    pid = 0;
    quint32   uid = 0;
    QString   comm;        // kernel comm (≤15 bytes), captured at birth
    Direction direction = Direction::Unknown;
    quint64   startTime = 0;          // jiffies since boot
    qint64    firstSeenMonoMs = 0;    // CLOCK_MONOTONIC ms at birth
    qint64    insertedMonoMs = 0;     // when we cached it (for TTL aging)
    quint32   netns = 0;              // socket's netns inode (0 = unknown)
    quint64   cgroupId = 0;           // cgroup v2 id at birth (0 = unknown)
    // Container nesting at birth, outer → inner. Kept because the process's
    // /proc/<pid>/cgroup disappears with it.
    QList<ContainerInfo> containerChain;
    bool      matched   = false;      // a conntrack flow has used this birth
    bool      ambiguous = false;      // wildcard key claimed by several netns

    [[nodiscard]] bool valid() const { return pid > 0 && !ambiguous; }
};

// Bounded, TTL'd birth cache. Single-writer (the ring-buffer reader thread) /
// reader (the data thread) in production; callers serialise access with their
// own mutex (the cache itself is not internally locked — keep it a plain data
// structure so it stays trivially testable). All times are CLOCK_MONOTONIC ms.
class BirthCache {
public:
    static constexpr int   kDefaultMaxEntries = 65536; // hard cap (§8a rule 8)
    // Time since the birth was inserted or last matched a flow (see touch()).
    // Must outlast conntrack's own linger for a closed flow (120 s for both
    // TCP TIME_WAIT and UDP streams), or a still-listed flow whose process has
    // exited turns unattributed again.
    static constexpr qint64 kDefaultTtlMs     = 150'000;
    // At the cap, births this old that never matched a flow go first.
    static constexpr qint64 kPressureTtlMs    = 10'000;

    explicit BirthCache(int maxEntries = kDefaultMaxEntries,
                        qint64 ttlMs = kDefaultTtlMs)
        : m_maxEntries(maxEntries > 0 ? maxEntries : kDefaultMaxEntries)
        , m_ttlMs(ttlMs > 0 ? ttlMs : kDefaultTtlMs)
    {
    }

    // Insert/replace a birth. `nowMs` is the current CLOCK_MONOTONIC ms (passed
    // in so tests drive aging deterministically). On overflow, births no flow
    // ever matched are dropped first; if that doesn't free a quarter of the
    // cache (so the scan can't repeat per insert) everything is cleared, per
    // §8a rule 8. Returns true if such a full clear happened.
    //
    // A wildcard key says nothing about WHICH host sent the datagram, so when
    // two network namespaces claim the same one it is marked ambiguous and
    // attributes nobody — the next resolver answers instead of a guess.
    bool insert(const BirthKey &key, const BirthRecord &rec, qint64 nowMs)
    {
        bool cleared = false;
        if (!m_map.contains(key) && m_map.size() >= m_maxEntries) {
            evictUnmatched(nowMs);
            if (m_map.size() > qint64(m_maxEntries) * 3 / 4) {
                m_map.clear();
                cleared = true;
            }
        }
        BirthRecord r = rec;
        r.insertedMonoMs = nowMs;
        if (isWildcardBirth(key)) {
            const auto old = m_map.constFind(key);
            if (old != m_map.constEnd() && nowMs - old->insertedMonoMs <= m_ttlMs
                && (old->ambiguous || old->netns != r.netns))
                r.ambiguous = true;
        }
        m_map.insert(key, r);
        return cleared;
    }

    // Look up a birth for a flow. Returns the record only if present AND not
    // expired. PID-reuse validation (re-checking the live starttime) is the
    // CALLER's job — the cache has no /proc access; the resolver does it.
    [[nodiscard]] std::optional<BirthRecord> find(const BirthKey &key,
                                                  qint64 nowMs) const
    {
        auto it = m_map.constFind(key);
        if (it == m_map.constEnd())
            return std::nullopt;
        if (nowMs - it->insertedMonoMs > m_ttlMs)
            return std::nullopt; // stale; prune() will reap it
        return *it;
    }

    [[nodiscard]] std::optional<BirthRecord> find(const Connection &flow,
                                                  qint64 nowMs) const
    {
        return find(birthKeyOf(flow), nowMs);
    }

    // A live conntrack flow just used this birth: restart its TTL, so it lasts
    // as long as the flow stays listed.
    void touch(const BirthKey &key, qint64 nowMs)
    {
        if (auto it = m_map.find(key); it != m_map.end()) {
            it->insertedMonoMs = nowMs;
            it->matched        = true;
        }
    }

    // The pid now belongs to another process: stop attributing this flow, but
    // keep its direction, which stays true regardless.
    void forgetPid(const BirthKey &key)
    {
        if (auto it = m_map.find(key); it != m_map.end())
            it->pid = 0;
    }

    // Drop a consumed/stale birth (e.g. once a flow it matched has closed).
    void remove(const BirthKey &key) { m_map.remove(key); }

    // Nothing looks flows up while polling is paused, so births in use would
    // expire although their flows are still there. Their age stands still.
    void setPaused(bool paused, qint64 nowMs)
    {
        if (paused == (m_pausedAtMs >= 0))
            return;
        if (!paused) {
            for (BirthRecord &r : m_map)
                if (r.matched && r.insertedMonoMs <= m_pausedAtMs)
                    r.insertedMonoMs += nowMs - m_pausedAtMs;
        }
        m_pausedAtMs = paused ? nowMs : -1;
    }

    [[nodiscard]] QSet<qint32> pids() const
    {
        QSet<qint32> out;
        out.reserve(m_map.size());
        for (const BirthRecord &r : m_map)
            out.insert(r.pid);
        return out;
    }

    // Reap expired entries. Cheap to call periodically from the reader thread.
    // Returns the number pruned.
    int prune(qint64 nowMs)
    {
        int n = 0;
        for (auto it = m_map.begin(); it != m_map.end();) {
            if (ageMs(*it, nowMs) > m_ttlMs) {
                it = m_map.erase(it);
                ++n;
            } else {
                ++it;
            }
        }
        return n;
    }

    [[nodiscard]] int  size() const { return static_cast<int>(m_map.size()); }
    [[nodiscard]] bool isEmpty() const { return m_map.isEmpty(); }
    void clear() { m_map.clear(); }

    [[nodiscard]] int    maxEntries() const { return m_maxEntries; }
    [[nodiscard]] qint64 ttlMs() const { return m_ttlMs; }

private:
    [[nodiscard]] qint64 ageMs(const BirthRecord &r, qint64 nowMs) const
    {
        return (r.matched && m_pausedAtMs >= 0 ? m_pausedAtMs : nowMs) - r.insertedMonoMs;
    }

    void evictUnmatched(qint64 nowMs)
    {
        m_map.removeIf([&](const auto &it) {
            const qint64 age = ageMs(it.value(), nowMs);
            return age > m_ttlMs || (!it.value().matched && age > kPressureTtlMs);
        });
    }

    QHash<BirthKey, BirthRecord> m_map;
    int    m_maxEntries;
    qint64 m_ttlMs;
    qint64 m_pausedAtMs = -1; // -1: not paused
};

} // namespace qiftop::backend
