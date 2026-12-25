#include "NetnsScanner.h"
#include "SockDiagDump.h"
#include "ProcFdWalk.h"
#include "ProcSnapshot.h"

#include <QByteArray>
#include <QElapsedTimer>

#include <chrono>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QScopeGuard>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sched.h>          // setns(2), CLONE_NEWNET
#include <sys/stat.h>
#include <sys/syscall.h>    // SYS_gettid
#include <unistd.h>

#include <netinet/in.h>

#include "backend/Connection.h"
#include "backend/PlatformInfo.h"
#include "util/Logging.h"

namespace qiftop::backend::linuximpl {

namespace {

constexpr int kRefreshIntervalMs = 5000;   // netns set changes are rare
constexpr int kMinRefreshIntervalMs = 250;
constexpr int kMaxNetnsesPerTick = 256;    // sanity cap

constexpr int safeRefreshIntervalMs(int raw) noexcept
{
    if (raw <= 0) return kRefreshIntervalMs;
    return raw >= kMinRefreshIntervalMs ? raw : kMinRefreshIntervalMs;
}

// Read /proc/<pid>/ns/net's namespace inode. Returns nullopt on any failure.
std::optional<quint64> readNetnsInode(long pid)
{
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%ld/ns/net", pid);
    struct stat st{};
    if (::stat(path, &st) != 0) return std::nullopt;
    return quint64(st.st_ino);
}

// Per namespace: sockets on "any address" times the addresses there.
constexpr int kMaxWildcardKeys = 4096;

struct NetnsPid
{
    long    pid = 0;
    quint64 startTime = 0;
};

struct NetnsBucket
{
    quint64                inode = 0;
    std::vector<NetnsPid>  pids;
};

void warnNetnsCapOnce(bool &warned)
{
    if (warned) return;
    qWarning("NetnsScanner: per-tick netns cap of %d hit "
             "(at least one more netns was skipped). "
             "Container-side flows in those namespaces "
             "will report as host until the cap is "
             "raised in NetnsScanner.cpp.",
             kMaxNetnsesPerTick);
    warned = true;
}

// RAII guard: restores the calling thread's netns to the captured
// anchor fd in its destructor. Restoration failure is catastrophic —
// any future syscall by this thread would target the wrong netns —
// so we qFatal rather than carry on.
class NetnsRestoreGuard
{
public:
    explicit NetnsRestoreGuard(int anchorFd) : m_anchorFd(anchorFd) {}
    NetnsRestoreGuard(const NetnsRestoreGuard &) = delete;
    NetnsRestoreGuard &operator=(const NetnsRestoreGuard &) = delete;
    ~NetnsRestoreGuard()
    {
        if (m_anchorFd < 0) return;
        if (::setns(m_anchorFd, CLONE_NEWNET) != 0) {
            // Stuck in a stranger's netns. Future host dumps would
            // attribute every host flow to whatever container we last
            // visited. Refuse to continue.
            qFatal("NetnsScanner: setns(anchor) failed (%s) — aborting "
                   "agent to avoid mis-attributing host flows.",
                   std::strerror(errno));
        }
    }
private:
    int m_anchorFd;
};

} // namespace

// ===========================================================================
// Worker (runs on the dedicated NetnsScanner QThread, never on data thread).
// ===========================================================================

class NetnsScannerWorker : public QObject
{
    Q_OBJECT
public:
    explicit NetnsScannerWorker(NetnsScanner *owner) : m_owner(owner) {}

    void setStop(std::atomic<bool> *stop) { m_stop = stop; }

public slots:
    void start()
    {
        m_anchorFd = ::open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
        if (m_anchorFd < 0) {
            qCWarning(lcVerbose) << "NetnsScannerWorker: cannot open anchor"
                                    " /proc/self/ns/net:" << std::strerror(errno);
            return;
        }
        struct stat st{};
        if (::fstat(m_anchorFd, &st) != 0) {
            qCWarning(lcVerbose) << "NetnsScannerWorker: fstat anchor:"
                                 << std::strerror(errno);
            ::close(m_anchorFd);
            m_anchorFd = -1;
            return;
        }
        m_anchorInode = st.st_ino;

        m_timer = new QTimer(this);
        m_timer->setInterval(m_owner->m_refreshIntervalMs.load());
        connect(m_timer, &QTimer::timeout, this, &NetnsScannerWorker::tick);
        QTimer::singleShot(0, this, &NetnsScannerWorker::tick);  // warm up
        m_timer->start();
    }

    void stop()
    {
        if (m_timer) { m_timer->stop(); m_timer = nullptr; }
        if (m_anchorFd >= 0) { ::close(m_anchorFd); m_anchorFd = -1; }
    }

private slots:
    void tick()
    {
        m_owner->m_tickQueued.store(false);
        if (stopping())     return;
        if (m_anchorFd < 0) return;
        if (!m_owner->m_active.load()) { // idle, or attribution switched off
            m_timer->stop();
            return;
        }
        // Requests come from clients, directly or not: however many there are,
        // they don't make scans follow each other closely.
        const int interval = m_owner->m_refreshIntervalMs.load();
        if (m_sinceScan.isValid()) {
            const qint64 gap  = std::max<qint64>({250, interval / 4, 5 * m_lastCostMs});
            const qint64 left = std::min<qint64>(gap, 60'000) - m_sinceScan.elapsed();
            if (left > 0) {
                m_timer->start(int(left));
                return;
            }
            // Every flow so far had its socket on the host.
            if (!m_owner->m_asked.exchange(false)) {
                m_timer->start(interval);
                return;
            }
        }
        QElapsedTimer cost;
        cost.start();
        const auto pace = qScopeGuard([&] {
            // Never spend more than ~1/5 of the time scanning.
            const int want = std::max<int>(m_owner->m_refreshIntervalMs.load(),
                                           int(std::min<qint64>(5 * cost.elapsed(), 60'000)));
            m_timer->start(want);
            m_lastCostMs = cost.elapsed();
            m_sinceScan.start();
        });
        ProcFdWalk walk;

        // 1) Walk /proc once, grouping pids by netns inode. The first pid
        //    in each bucket remains the representative used for setns().
        std::vector<NetnsBucket> netnses;
        netnses.reserve(8);
        QHash<quint64, qsizetype> bucketByInode;
        DIR *procDir = ::opendir("/proc");
        if (!procDir) return;
        while (auto *de = ::readdir(procDir)) {
            const char *nm = de->d_name;
            if (nm[0] < '0' || nm[0] > '9') continue;
            char *endp = nullptr;
            const long pid = ::strtol(nm, &endp, 10);
            if (endp == nm || *endp != '\0' || pid <= 0) continue;
            const auto ino = readNetnsInode(pid);
            if (!ino || *ino == m_anchorInode) continue;
            const NetnsPid entry{ pid, procsnap::pidStartTime(qint32(pid)).value_or(0) };
            if (auto it = bucketByInode.constFind(*ino); it != bucketByInode.constEnd()) {
                netnses[size_t(it.value())].pids.push_back(entry);
                continue;
            }
            if (int(netnses.size()) >= kMaxNetnsesPerTick) {
                // High-density Kubernetes worker nodes routinely run
                // 100-250 pods per host; the per-tick cap protects the
                // agent against pathological 1000+ container hosts but
                // ALSO silently drops attribution for everything past
                // the cap. Warn once per process lifetime so the
                // condition is visible in journalctl instead of
                // manifesting as "some container flows show up as
                // (host)" in the UI with no obvious cause.
                warnNetnsCapOnce(m_warnedNetnsCap);
                continue;
            }
            const qsizetype bucketIndex = qsizetype(netnses.size());
            bucketByInode.insert(*ino, bucketIndex);
            NetnsBucket bucket;
            bucket.inode = *ino;
            bucket.pids.push_back(entry);
            netnses.push_back(std::move(bucket));
            if (int(netnses.size()) >= kMaxNetnsesPerTick) {
                warnNetnsCapOnce(m_warnedNetnsCap);
            }
        }
        ::closedir(procDir);

        // 2) For each non-host netns, dump sock_diag + scan only its pids.
        QHash<QByteArray, quint64>                          mergedKey;
        QHash<quint64, NetnsScanner::PidStamp>              mergedInode;
        QHash<qint32, quint64>                              mergedPid;
        for (const auto &ns : netnses) {
            if (stopping()) return;
            scanOneNetns(ns, walk, mergedKey, mergedInode, mergedPid);
        }
        if (walk.capped()) warnMapCapOnce();

        // 3) Publish atomically.
        {
            std::scoped_lock lk(m_owner->m_mu);
            m_owner->m_keyToInode  = std::move(mergedKey);
            m_owner->m_inodeToPid  = std::move(mergedInode);
            m_owner->m_pidToStartTime = std::move(mergedPid);
        }
        qCInfo(lcVerbose) << "NetnsScanner: refreshed across" << netnses.size()
                          << "non-host netns(es)";
    }

private:
    [[nodiscard]] bool stopping() const { return m_stop && m_stop->load(); }

    void scanOneNetns(const NetnsBucket &ns, ProcFdWalk &walk,
                      QHash<QByteArray, quint64>             &outKey,
                      QHash<quint64, NetnsScanner::PidStamp> &outInode,
                      QHash<qint32, quint64>                 &outPid)
    {
        if (ns.pids.empty()) return;
        const quint64 nsIno = ns.inode;
        const long repPid = ns.pids.front().pid;
        char nsPath[96];
        std::snprintf(nsPath, sizeof(nsPath), "/proc/%ld/ns/net", repPid);
        const int targetFd = ::open(nsPath, O_RDONLY | O_CLOEXEC);
        if (targetFd < 0) {
            // pid vanished before we got here — silent skip.
            return;
        }
        // M8 / §8a rule 2+5: verify the fd we just opened still refers
        // to the netns we enumerated. If repPid died and the kernel
        // recycled it, /proc/<repPid>/ns/net now points at a DIFFERENT
        // namespace — setns'ing into it would attribute this nsIno's
        // flows to a stranger's sockets. fstat's st_ino is the netns
        // identity; mismatch → silent skip (the recycled pid's netns
        // gets its own entry on the next tick).
        struct stat tst{};
        if (::fstat(targetFd, &tst) != 0 || tst.st_ino != nsIno) {
            ::close(targetFd);
            return;
        }
        // setns into target. If this fails (e.g. EPERM on a host with
        // no CAP_SYS_ADMIN, or ENOENT racing a destroyed netns), we
        // skip — the guard is constructed AFTER a successful setns so
        // its destructor won't try to undo a no-op restore.
        if (::setns(targetFd, CLONE_NEWNET) != 0) {
            const int err = errno;
            ::close(targetFd);
            // Log only the unexpected errors — ENOENT/EPERM are routine.
            if (err != ENOENT && err != EPERM) {
                qCWarning(lcVerbose) << "NetnsScanner: setns(target) failed:"
                                     << std::strerror(err);
            }
            return;
        }
        // From here on, this thread is in the container netns. Anything
        // can fail; the guard MUST run.
        NetnsRestoreGuard guard(m_anchorFd);

        // 2a) Fresh netlink fd in this netns (cannot reuse a host fd).
        const int nlFd = sockdiag::openSockDiagSocket();
        if (nlFd >= 0) {
            QHash<QByteArray, quint64> nsKeyToInode;
            QList<std::pair<QByteArray, quint64>> wildcards;
            sockdiag::dumpAllSockets(nlFd, nsKeyToInode);
            ::close(nlFd);

            // "Any address" is any address of this namespace. The merged map
            // has to say which, or a container's socket would claim the flows
            // of every other one, and those that merely pass the host.
            QSet<QHostAddress> addrs;
            for (auto it = nsKeyToInode.cbegin(); it != nsKeyToInode.cend();) {
                if (!sockdiag::isWildcardLocalKey(it.key())) { ++it; continue; }
                wildcards.append({it.key(), it.value()});
                it = nsKeyToInode.erase(it);
            }
            if (!wildcards.isEmpty())
                addrs = platform::localAddresses();
            // Anyone can create a namespace with thousands of addresses, and
            // the merged map is shared by all.
            int budget = kMaxWildcardKeys;
            for (const auto &[key, inode] : std::as_const(wildcards)) {
                if (budget <= 0 || stopping()) break;
                for (const QByteArray &k : sockdiag::onAddresses(key, addrs, budget)) {
                    sockdiag::insertLocalKey(nsKeyToInode, k, inode);
                    --budget;
                }
            }
            if (budget <= 0) warnMapCapOnce();

            // 2b) Scan only the pids already grouped for this netns and
            //     build inode→pid pairs.
            QHash<quint64, NetnsScanner::PidStamp> nsInodeToPid;
            if (!nsKeyToInode.isEmpty())
                buildInodeToPidForNetns(ns, walk, nsInodeToPid);

            // 2c) Merge: only flow tuples whose socket inode resolves
            //     to a pid in this netns are useful (otherwise the
            //     inode is the kernel's, no owner). Local-only keys are
            //     merged ambiguity-aware across netns too: overlapping
            //     container address spaces can otherwise last-writer-win
            //     the same addr:port to an arbitrary container pid.
            for (auto it = nsKeyToInode.constBegin();
                 it != nsKeyToInode.constEnd(); ++it)
            {
                // M9: bound the merged map (256 netns × per-ns dumps
                // could otherwise multiply past any sane size).
                if (outKey.size() >= sockdiag::kMaxSocketEntries
                    && !outKey.contains(it.key())) {
                    warnMapCapOnce();
                    continue;
                }
                // Device-scoped keys carry a per-netns ifindex that would
                // alias host interfaces once merged — never merge them.
                if (sockdiag::isLocalDevKey(it.key()))
                    continue;
                if (sockdiag::isLocalKey(it.key())) {
                    if (sockdiag::isAmbiguousLocalInode(it.value())
                        || nsInodeToPid.contains(it.value())) {
                        sockdiag::insertLocalKey(outKey, it.key(), it.value());
                    }
                    continue;
                }
                if (nsInodeToPid.contains(it.value())) {
                    outKey.insert(it.key(), it.value());
                }
            }
            for (auto it = nsInodeToPid.constBegin();
                 it != nsInodeToPid.constEnd(); ++it)
            {
                if (outInode.size() >= sockdiag::kMaxSocketEntries) {
                    warnMapCapOnce();
                    break;
                }
                outInode.insert(it.key(), it.value());
                outPid.insert(it.value().pid, it.value().startTime);
            }
        }

        ::close(targetFd);
        // guard dtor restores anchor netns; qFatal on failure.
    }

    // For every pid already grouped under ns.inode, scan /proc/<pid>/fd and
    // record socket-inode → (pid, starttime).
    // NOTE: at this point THIS THREAD is INSIDE the container's netns,
    // but /proc is a mount-namespace concern, NOT a netns concern — we
    // still see the host's full /proc tree because we never changed
    // mount namespaces. That's exactly what we want.
    void buildInodeToPidForNetns(
        const NetnsBucket &ns, ProcFdWalk &walk,
        QHash<quint64, NetnsScanner::PidStamp> &out)
    {
        for (const NetnsPid &entry : ns.pids) {
            // M9: same hard cap as the merge step — a socket-fd flood
            // inside one container must not stall/OOM the root agent.
            if (out.size() >= sockdiag::kMaxSocketEntries) {
                warnMapCapOnce();
                break;
            }
            if (stopping()) return;
            if (entry.pid <= 0) continue;
            walk.visit(entry.pid, [&](quint64 inode, int) {
                out.insert(inode, { qint32(entry.pid), entry.startTime });
            });
        }
    }

    // M9: warn once per process lifetime when any cross-netns map hits
    // the kMaxSocketEntries cap — flows past the cap stay unattributed,
    // which would otherwise be an invisible failure mode.
    void warnMapCapOnce()
    {
        if (m_warnedMapCap) return;
        qWarning("NetnsScanner: too many sockets, open files or addresses in "
                 "other network namespaces; some of their flows will show no "
                 "process (warning once; suppressing repeats).");
        m_warnedMapCap = true;
    }

private:
    NetnsScanner       *m_owner       = nullptr;
    std::atomic<bool>  *m_stop        = nullptr;
    QTimer             *m_timer       = nullptr;
    QElapsedTimer       m_sinceScan;           // end of the last scan
    qint64              m_lastCostMs  = 0;
    int                 m_anchorFd    = -1;
    quint64             m_anchorInode = 0;
    bool                m_warnedNetnsCap = false;
    bool                m_warnedMapCap   = false;
};

// ===========================================================================
// NetnsScanner (public API; lives on the agent main thread).
// ===========================================================================

NetnsScanner::NetnsScanner(const ResolverTuning &tuning)
    : m_refreshIntervalMs(safeRefreshIntervalMs(tuning.netnsRefreshMs))
{
}

void NetnsScanner::setTuning(const ResolverTuning &tuning)
{
    // Just publish the new cadence; the worker re-reads it at the top of
    // its next tick and re-arms its own QTimer (we must not touch the
    // worker-thread QTimer from here). Clamped to the netns floor.
    m_refreshIntervalMs.store(safeRefreshIntervalMs(tuning.netnsRefreshMs));
}

void NetnsScanner::setActive(bool active)
{
    if (m_active.exchange(active) == active || !active)
        return; // the worker stops its own timer at the next tick
    m_asked.store(true);
    if (m_ready && m_worker)
        queueTick();
}

void NetnsScanner::queueTick()
{
    if (!m_tickQueued.exchange(true))
        QMetaObject::invokeMethod(m_worker, "tick", Qt::QueuedConnection);
}

void NetnsScanner::requestDeepScan()
{
    if (!m_ready || m_worker == nullptr || !m_active.load())
        return;

    // Rate-limit so a burst of unresolved top-talkers can't storm the scanner
    // with setns()/per-netns dumps. One demand scan per ~quarter of the
    // periodic cadence (floor 250 ms) is plenty to recover a fresh container
    // flow without thrashing.
    const auto nowMs = static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const qint64 last = m_lastDemandMs.load(std::memory_order_relaxed);
    const int cooldown = std::max(250, m_refreshIntervalMs.load() / 4);
    if (last != 0 && nowMs - last < cooldown)
        return;
    m_lastDemandMs.store(nowMs, std::memory_order_relaxed);

    // Queue an extra tick on the worker's own thread. Non-blocking; all the
    // setns() dancing stays where it belongs (AGENTS.md §8a rule 5).
    m_asked.store(true);
    queueTick();
}

NetnsScanner::~NetnsScanner()
{
    m_stop.store(true);
    if (m_thread) {
        if (m_worker) {
            QMetaObject::invokeMethod(m_worker, "stop", Qt::BlockingQueuedConnection);
        }
        m_thread->quit();
        // H3: never delete the worker/thread until the thread has
        // ACTUALLY stopped. A scan tick can legitimately overrun the
        // grace period (huge /proc walk, slow sock_diag dump); deleting
        // on a timed-out wait() would leave the still-running worker
        // dereferencing freed m_owner / m_stop. m_stop is already set,
        // so the tick bails at its next checkpoint — block until then.
        if (!m_thread->wait(2000)) {
            qCWarning(lcVerbose) << "NetnsScanner: worker still busy after"
                                    " 2s grace; waiting for it to finish";
            m_thread->wait();   // unbounded — correctness over latency
        }
        // QThread::finished -> deleteLater would enqueue after the worker
        // event loop stops; delete explicitly once the netns worker thread is
        // stopped (AGENTS.md §8a lifecycle guidance).
        delete m_worker;
        m_worker = nullptr;
        delete m_thread;
        m_thread = nullptr;
    }
}

bool NetnsScanner::initialize()
{
    // Capability probe: we need to be able to open /proc/self/ns/net.
    // setns() requires CAP_SYS_ADMIN; we test it lazily on the first
    // tick (a failure there silently disables a single netns rather
    // than the whole resolver). That keeps the resolver usable even
    // on hosts where /proc is readable but CAP_SYS_ADMIN is dropped —
    // it just won't actually discover any non-host sockets.
    QFile self(QStringLiteral("/proc/self/ns/net"));
    if (!self.exists()) {
        qCWarning(lcVerbose) << "NetnsScanner: /proc/self/ns/net missing;"
                                " netns scan disabled";
        return false;
    }

    m_thread = new QThread();
    m_thread->setObjectName(QStringLiteral("qiftop-netns"));
    m_worker = new NetnsScannerWorker(this);
    m_worker->moveToThread(m_thread);
    m_worker->setStop(&m_stop);
    QObject::connect(m_thread, &QThread::started,
                     m_worker, &NetnsScannerWorker::start);
    m_thread->start();

    m_ready = true;
    qCInfo(lcVerbose) << "NetnsScanner: worker thread started";
    return true;
}

QStringList NetnsScanner::capabilities() const
{
    if (!m_ready) return {};
    return { QStringLiteral("netns-scan") };
}

qint32 NetnsScanner::resolvePid(const Connection &flow)
{
    if (!m_ready) return 0;
    if (!sockdiag::hasSocketTable(flow)) return 0;
    const quint8 proto = toIanaProto(flow.proto);

    const Endpoint &local  = flow.socketLocal();
    const Endpoint &remote = flow.socketRemote();
    // Every namespace has its own loopback, and this flow is on the host's.
    if (local.address.isLoopback()) return 0;
    m_asked.store(true);
    const QByteArray key = sockdiag::makeFlowKey(
        proto, local.address, local.port, remote.address, remote.port);

    qint32  pid       = 0;
    quint64 startTime = 0;
    {
        std::scoped_lock lk(m_mu);
        quint64 inode = sockdiag::kAmbiguousLocalInode;
        if (const auto it = m_keyToInode.constFind(key); it != m_keyToInode.constEnd()) {
            inode = *it;
        } else if (proto != IPPROTO_TCP) {
            // ifIndex 0: the flow's ifindex is a HOST-netns index and means
            // nothing against these per-netns sockets (device keys dropped
            // at merge time, see refresh).
            inode = sockdiag::lookupLocalInode(m_keyToInode, proto, local.address,
                                               local.port, /*ifIndex=*/0);
        }
        if (sockdiag::isAmbiguousLocalInode(inode)) return 0;
        auto itPid = m_inodeToPid.constFind(inode);
        if (itPid == m_inodeToPid.constEnd()) return 0;
        pid       = itPid->pid;
        startTime = itPid->startTime;
    }

    // PID-reuse guard. See AGENTS.md §8a rule 2.
    const auto stNow = procsnap::pidStartTime(pid);
    if (!stNow.has_value() || *stNow != startTime) return 0;

    return pid;
}

std::optional<ProcessInfo> NetnsScanner::enrichPid(qint32 pid)
{
    if (!m_ready || pid <= 0) return std::nullopt;

    {
        std::scoped_lock lk(m_mu);
        auto it = m_pidToStartTime.constFind(pid);
        if (it == m_pidToStartTime.constEnd()) return std::nullopt;

        // PID-reuse guard. See AGENTS.md §8a rule 2.
        const auto stNow = procsnap::pidStartTime(pid);
        if (!stNow.has_value() || *stNow != it.value()) return std::nullopt;
    }

    ProcessInfo info;
    info.pid = pid;
    procsnap::readProcStatus(pid, info.comm, info.uid);
    return info;
}

} // namespace qiftop::backend::linuximpl

#include "NetnsScanner.moc"
