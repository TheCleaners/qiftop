#pragma once

#include <chrono>
#include <functional>
#include <mutex>

#include "backend/BirthCache.h"
#include "backend/ProcessResolver.h"

// Birth-event process resolver (v0.4 eBPF birth+conntrack hybrid).
//
// Sits FIRST in the resolver chain. For a conntrack flow it has a cached birth
// record for, it returns the authoritative pid captured at connect()/accept()
// time — recovering short-lived processes that sock_diag misses because they've
// already exited by the 1 s dump. Flows with no birth record fall through to
// the next resolver (sock_diag), which still wins for long-lived / listening
// sockets the birth probes never saw (e.g. sockets that predate the agent).
//
// This class is the TRANSPORT-NEUTRAL core: it owns the BirthCache and the
// resolve logic, but NOT the eBPF program. The Linux loader (backend/linux)
// feeds births via onBirth() from its ring-buffer reader thread; tests inject
// births the same way with no kernel. PID-reuse validation re-checks the live
// starttime via an injectable probe (the real one reads /proc/<pid>/stat;
// tests supply a fake), so this header stays free of platform code.

namespace qiftop::backend {

class BpfBirthResolver : public ProcessResolver {
public:
    // Default monotonic-ms clock (CLOCK_MONOTONIC-equivalent), used unless a
    // test injects a fake clock for deterministic TTL aging.
    static std::function<qint64()> makeDefaultClock()
    {
        return [] {
            return static_cast<qint64>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };
    }

    // startTimeProbe(pid) returns the pid's CURRENT /proc/<pid>/stat field-22
    // starttime, or 0 if the pid is gone/unreadable. Used to reject a recycled
    // PID before serving a cached birth. When null, validation is skipped
    // (cache trusted as-is) — acceptable only in tests; the production wiring
    // always supplies it.
    explicit BpfBirthResolver(std::function<quint64(qint32)> startTimeProbe = {},
                              std::function<qint64()> clockMs = {})
        : m_startTimeProbe(std::move(startTimeProbe))
        , m_clockMs(clockMs ? std::move(clockMs) : makeDefaultClock())
    {
    }

    // Our own network namespace, and which addresses are ours (loopback
    // included). Flows of this host then only match births from this
    // namespace, and flows of others only births from elsewhere; without it a
    // packet we merely forward could be credited to a local process that sent
    // from the same port. Call before the first birth. Unset: no distinction.
    void setHostScope(quint32 netns, std::function<bool(const QHostAddress &)> isOurs)
    {
        m_ownNetns = isOurs ? netns : 0;
        m_isOurs   = std::move(isOurs);
    }

    // Reads a live process's current name and user (/proc/<pid>/status); false
    // if that fails. Without it the values from birth are used throughout.
    void setStatusProbe(std::function<bool(qint32 pid, QString &comm, quint32 &uid)> probe)
    {
        m_statusProbe = std::move(probe);
    }

    // Feed a captured birth (called by the ring-buffer reader thread, or a
    // test). Thread-safe: serialised with resolvePid via the same mutex.
    void onBirth(BirthKey key, const BirthRecord &rec)
    {
        key.foreign = m_ownNetns != 0 && rec.netns != 0 && rec.netns != m_ownNetns;
        std::scoped_lock lock(m_mu);
        const qint64 now = m_clockMs();
        m_cache.insert(key, rec, now);
        // Remember comm/uid per pid so enrichPid can answer without a /proc
        // read (we captured them at birth). Bounded alongside the cache.
        if (rec.valid()) {
            EnrichEntry en;
            en.info.pid  = rec.pid;
            en.info.comm = rec.comm;
            en.info.uid  = rec.uid;
            en.startTime = rec.startTime;
            en.containerChain = rec.containerChain;
            m_enrichByPid.insert(rec.pid, en);
        }
        // Periodically reap TTL-expired births. find() only TTL-FILTERS (it
        // can't mutate a const cache), so without this, unmatched births would
        // pile up to the hard cap and the clear-on-overflow would then drop
        // FRESH births too. Pruning every kPruneInterval inserts keeps the live
        // set far below the cap on churny hosts, so the overflow path is a
        // last-ditch safety net rather than a routine event.
        if (++m_sincePrune >= kPruneInterval) {
            m_sincePrune = 0;
            pruneLocked(now);
        }
    }

    // Mark the resolver active (the eBPF program loaded + probes attached).
    // Until set, capabilities() is empty and it contributes nothing, so an
    // unsupported kernel / absent libbpf yields a clean conntrack-only chain.
    void setLoaded(bool loaded) { m_loaded = loaded; }
    [[nodiscard]] bool loaded() const { return m_loaded; }

    // --- ProcessResolver -------------------------------------------------
    bool initialize() override { return m_loaded; }

    [[nodiscard]] QStringList capabilities() const override
    {
        if (!m_loaded)
            return {};
        return {QStringLiteral("process-attribution"),
                QStringLiteral("birth-attribution")};
    }

    // The socket table matches a TCP flow exactly and knows who holds the
    // socket NOW. We know who opened it: for sshd and the like that is the
    // listener, not the child serving the connection. UDP is matched there by
    // port alone, so our exact tuple is the better answer.
    [[nodiscard]] bool isFallbackFor(const Connection &flow) const override
    {
        return flow.proto == L4Proto::Tcp;
    }

    [[nodiscard]] qint32 resolvePid(const Connection &flow) override
    {
        if (!m_loaded)
            return 0;
        BirthKey key;
        std::optional<BirthRecord> rec;
        {
            std::scoped_lock lock(m_mu);
            rec = findAndTouch(flow, key);
        }
        if (!rec || !rec->valid())
            return 0;

        // PID-reuse guard (AGENTS.md §8a rule 2): the kernel may have recycled
        // the pid since birth. Re-check the live starttime; only reject when a
        // DIFFERENT live process now holds the pid (live != 0 && live != ours).
        //
        // A GONE pid (live == 0) must STILL be served: short-lived processes —
        // the whole reason birth attribution exists — have usually exited by
        // the time the conntrack flow is resolved, so /proc/<pid> is gone. The
        // captured (pid, comm) is the historically-correct owner of that flow,
        // and no live process is masquerading as that pid, so serving it is
        // both correct and the entire point. (If the pid were reused, a new
        // flow from the reusing process emits its own birth keyed by its tuple,
        // overwriting this entry — it never silently steals this attribution.)
        if (m_startTimeProbe) {
            const quint64 live = m_startTimeProbe(rec->pid);
            if (live != 0 && live != rec->startTime) {
                std::scoped_lock lock(m_mu);
                m_cache.forgetPid(key);
                return 0;
            }
            // Gone, but another process had the pid since: names are kept per
            // pid, so this flow would get the later one's.
            if (live == 0) {
                std::scoped_lock lock(m_mu);
                const auto it = m_enrichByPid.constFind(rec->pid);
                if (it != m_enrichByPid.constEnd() && it->startTime != rec->startTime) {
                    m_cache.forgetPid(key);
                    return 0;
                }
            }
        }
        return rec->pid;
    }

    // comm + uid. A process may change both after connecting (exec, dropping
    // privileges), so while it lives they are read afresh, and remembered for
    // when it is gone; the values from birth serve processes that exited before
    // anyone asked. exe / cmdline / cwd stay lazy (GetProcessDetails).
    //
    // Same PID-reuse guard as resolvePid (AGENTS.md §8a rule 2): this resolver
    // is FIRST in the composite, so a stale entry here would override every
    // later resolver's correct answer. Drop it once a DIFFERENT live process
    // holds the pid.
    [[nodiscard]] std::optional<ProcessInfo> enrichPid(qint32 pid) override
    {
        if (!m_loaded || pid <= 0)
            return std::nullopt;
        EnrichEntry en;
        {
            std::scoped_lock lock(m_mu);
            const auto it = m_enrichByPid.constFind(pid);
            if (it == m_enrichByPid.constEnd())
                return std::nullopt;
            en = it.value();
        }
        if (m_startTimeProbe) {
            const quint64 live = m_startTimeProbe(pid);
            if (live != 0 && live != en.startTime) {
                std::scoped_lock lock(m_mu);
                // Only evict the entry we judged (a newer birth may have
                // replaced it meanwhile).
                if (auto it = m_enrichByPid.find(pid);
                    it != m_enrichByPid.end() && it->startTime == en.startTime)
                    m_enrichByPid.erase(it);
                return std::nullopt;
            }
            QString comm;
            quint32 uid = en.info.uid;
            if (live != 0 && m_statusProbe && m_statusProbe(pid, comm, uid)
                && !comm.isEmpty()) {
                en.info.comm = comm;
                en.info.uid  = uid;
                std::scoped_lock lock(m_mu);
                if (auto it = m_enrichByPid.find(pid);
                    it != m_enrichByPid.end() && it->startTime == en.startTime)
                    it->info = en.info;
            }
        }
        return en.info;
    }

    // connect() vs accept() settles the direction of a TCP flow; ports only
    // hint at it. UDP births can't tell a client from a replying server.
    [[nodiscard]] Direction resolveDirection(const Connection &flow) override
    {
        if (!m_loaded || flow.proto != L4Proto::Tcp)
            return Direction::Unknown;
        std::scoped_lock lock(m_mu);
        BirthKey key;
        const auto rec = findAndTouch(flow, key);
        return rec ? rec->direction : Direction::Unknown;
    }

    // Container scope captured at birth, served ONLY once the process is gone.
    // While it lives, the chain's CgroupClassifier reads the current cgroup.
    [[nodiscard]] QList<ContainerInfo>
        resolveContainerChainForPid(qint32 pid) override
    {
        if (!m_loaded || pid <= 0 || !m_startTimeProbe || m_startTimeProbe(pid) != 0)
            return {};
        std::scoped_lock lock(m_mu);
        const auto it = m_enrichByPid.constFind(pid);
        return it == m_enrichByPid.constEnd() ? QList<ContainerInfo>{}
                                              : it->containerChain;
    }

    [[nodiscard]] std::optional<ContainerInfo>
        resolveContainerForPid(qint32 pid) override
    {
        const auto chain = resolveContainerChainForPid(pid);
        if (chain.isEmpty())
            return std::nullopt;
        return chain.last();
    }

    // Prune expired births (called periodically by the reader thread).
    void prune()
    {
        std::scoped_lock lock(m_mu);
        pruneLocked(m_clockMs());
    }

    void setActive(bool active) override
    {
        std::scoped_lock lock(m_mu);
        m_cache.setPaused(!active, m_clockMs());
    }

    [[nodiscard]] int cacheSize()
    {
        std::scoped_lock lock(m_mu);
        return m_cache.size();
    }

private:
    // The names go with the births they came from: at most kPruneInterval
    // pids more than the (capped) cache holds.
    void pruneLocked(qint64 now)
    {
        m_cache.prune(now);
        const QSet<qint32> pids = m_cache.pids();
        m_enrichByPid.removeIf([&](const auto &it) { return !pids.contains(it.key()); });
    }

    // Exact 5-tuple first; then, for UDP, a birth whose source address the
    // kernel hadn't chosen yet. Caller holds m_mu. `key` is set on a hit.
    std::optional<BirthRecord> findAndTouch(const Connection &flow, BirthKey &key)
    {
        const qint64 now = m_clockMs();
        const bool foreign = m_ownNetns != 0 && !m_isOurs(flow.socketLocal().address);
        std::optional<BirthRecord> rec;
        const auto lookUp = [&](BirthKey k, bool isForeign) {
            if (rec) return;
            k.foreign = isForeign;
            key = k;
            rec = m_cache.find(k, now);
        };
        lookUp(birthKeyOf(flow), foreign);
        // A socket of ours that was bound to an address we have lost since.
        if (foreign)
            lookUp(birthKeyOf(flow), false);
        if (flow.proto == L4Proto::Udp)
            lookUp(wildcardBirthKeyOf(flow), foreign);
        if (rec && !rec->ambiguous)
            m_cache.touch(key, now);
        return rec;
    }

    static constexpr int kPruneInterval = 4096; // inserts between TTL reaps

    mutable std::mutex                 m_mu;
    BirthCache                         m_cache;
    struct EnrichEntry {
        ProcessInfo info;          // comm/uid, last known
        quint64     startTime = 0; // the process's starttime at birth (reuse guard)
        QList<ContainerInfo> containerChain; // scope at birth, outer → inner
    };
    QHash<qint32, EnrichEntry>         m_enrichByPid; // pid → comm/uid
    std::function<quint64(qint32)>     m_startTimeProbe;
    std::function<bool(qint32, QString &, quint32 &)> m_statusProbe;
    std::function<qint64()>            m_clockMs;
    quint32                            m_ownNetns = 0;
    std::function<bool(const QHostAddress &)> m_isOurs;
    bool                               m_loaded = false;
    int                                m_sincePrune = 0;
};

} // namespace qiftop::backend
