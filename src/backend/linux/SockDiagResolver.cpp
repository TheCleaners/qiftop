#include "SockDiagResolver.h"
#include "ProcFdWalk.h"
#include "SockDiagDump.h"
#include "ProcSnapshot.h"

#include "backend/Connection.h"
#include "backend/PlatformInfo.h"

#include <QSet>

#include <algorithm>
#include <optional>

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <netinet/in.h>

#include "util/Logging.h"

namespace qiftop::backend::linuximpl {

namespace {

constexpr int kDefaultCacheTtlMs = 1000;
constexpr int kMinCacheTtlMs = 100;

// When a refresh that took `costMs` may run again. Counted from its END: this
// is called per flow, so a refresh slower than the TTL would otherwise be due
// again at once, for every single flow. The multiple caps the duty cycle.
constexpr qint64 nextRefreshAt(qint64 endMs, qint64 costMs, int ttlMs) noexcept
{
    return endMs + std::max<qint64>(ttlMs, 5 * costMs);
}

constexpr int safeCacheTtlMs(int raw) noexcept
{
    if (raw <= 0) return kDefaultCacheTtlMs;
    return raw >= kMinCacheTtlMs ? raw : kMinCacheTtlMs;
}

// Sockets nobody could be found for (the kernel's own, or processes we may not
// look into) are looked for again after this long, then ever more rarely.
constexpr int kFirstRetryMs = 2'000;
constexpr int kMaxRetryMs   = 60'000;
// Several processes can hold one socket. Now and then, look afresh at who does.
constexpr qint64 kMaxWalkAgeMs = 30'000;

} // namespace

struct SockDiagResolver::Impl {
    int           nlFd = -1;
    QElapsedTimer clock;
    qint64        nextDumpMs = 0;     // clock.elapsed() at which a refresh is due
    int           cacheTtlMs = kDefaultCacheTtlMs;

    std::mutex                  mu;
    QHash<QByteArray, quint64>  keyToInode;     // 4-tuple -> kernel inode
    QSet<QHostAddress>          hostAddrs, broadcastAddrs; // as of the last dump
    qint64                      dumpedAtMs = 0;
    quint32                     dumpCount = 0;

    // Who holds a socket. starttime is captured at enrollment so a later
    // lookup can detect PID reuse (kernel hands out the same pid to a
    // brand-new process) and skip reading /proc/<pid>/* for the unrelated
    // process; `fd` lets us check that the process still has the socket.
    struct Owner { qint32 pid; quint64 startTime; int fd; quint32 checkedInDump; };
    QHash<quint64, Owner>       inodeToPid;
    QHash<qint32, quint64>      pidToStartTime;
    QSet<qint32>                flowOwners;     // pids that listed flows belong to
    struct Miss { qint64 retryAtMs; int waitMs; };
    QHash<quint64, Miss>        ownerless;
    qint64                      nextQuickWalkMs = 0;
    qint64                      nextProcWalkMs = 0;
    qint64                      walkedAtMs = -1;  // start of the last full walk
    bool                        ready = false;
    bool                        warnedAboutEacces = false;
    bool                        warnedAboutCap = false;

    [[nodiscard]] bool isToMany(const QHostAddress &a) const
    {
        return a.isMulticast() || a.isBroadcast() || broadcastAddrs.contains(a);
    }

    // ----- netlink helpers (delegate to sockdiag:: free functions) ---------

    [[nodiscard]] bool openSocket()
    {
        nlFd = sockdiag::openSockDiagSocket();
        return nlFd >= 0;
    }

    bool dumpProto(quint8 family, quint8 proto)
    {
        const quint32 seq = static_cast<quint32>(clock.elapsed() & 0xffffffff);
        return sockdiag::dumpSocketsViaFd(nlFd, family, proto, keyToInode, seq);
    }

    void refreshSocketTable()
    {
        keyToInode.clear();
        dumpedAtMs = clock.elapsed();
        ++dumpCount;
        sockdiag::dumpAllSockets(nlFd, keyToInode);
        auto addrs = platform::hostAddresses();
        hostAddrs = std::move(addrs.local.unite(addrs.loopback));
        broadcastAddrs = std::move(addrs.broadcast);
        qCInfo(lcVerbose) << "SockDiagResolver: socket table refreshed,"
                          << keyToInode.size() << "entries";
    }

    // Reading the links of every process's open files is by far the most
    // expensive thing the agent does (~1 µs each, 10,000 on a plain desktop).
    // It only happens when a listed flow has a socket whose owner isn't known.

    void enrol(ProcFdWalk &walk, long pid)
    {
        // Read lazily on the pid's FIRST socket fd: most pids (kernel threads,
        // socket-less daemons) own none. 0 if the pid is already gone; the
        // guard in resolvePid then rejects it.
        std::optional<quint64> startTime;
        walk.visit(pid, [&](quint64 inode, int fd) {
            if (!startTime)
                startTime = procsnap::pidStartTime(qint32(pid)).value_or(0);
            if (inodeToPid.size() >= sockdiag::kMaxSocketEntries && !inodeToPid.contains(inode))
                return;
            inodeToPid.insert(inode, {qint32(pid), *startTime, fd, dumpCount});
            pidToStartTime.insert(qint32(pid), *startTime);
        });
    }

    // New flows mostly belong to processes that have others already.
    void walkFlowOwners()
    {
        ProcFdWalk walk;
        QList<qint32> pids(flowOwners.cbegin(), flowOwners.cend());
        std::sort(pids.begin(), pids.end()); // as /proc lists them
        for (const qint32 pid : std::as_const(pids))
            enrol(walk, pid);
    }

    void walkAllProcesses()
    {
        // From scratch, so nothing about processes that are gone stays behind.
        inodeToPid.clear();
        pidToStartTime.clear();
        flowOwners.clear();
        DIR *procDir = ::opendir("/proc");
        if (!procDir) return;
        ProcFdWalk walk;
        while (auto *de = ::readdir(procDir)) {
            const char *name = de->d_name;
            if (name[0] < '0' || name[0] > '9') continue;
            char *endp = nullptr;
            const long pid = ::strtol(name, &endp, 10);
            if (endp == name || *endp != '\0' || pid <= 0) continue;
            enrol(walk, pid);
        }
        ::closedir(procDir);
        const bool full = inodeToPid.size() >= sockdiag::kMaxSocketEntries;
        if ((walk.capped() || full) && !warnedAboutCap) {
            qWarning("SockDiagResolver: /proc fd walk hit a cap (%d sockets; %d fds "
                     "per process, %lld per user, %lld in total); flows owned by "
                     "unwalked fds will report pid=0 (warning once; "
                     "suppressing repeats).",
                     sockdiag::kMaxSocketEntries, ProcFdWalk::kMaxPerPid,
                     static_cast<long long>(ProcFdWalk::kMaxPerUser),
                     static_cast<long long>(ProcFdWalk::kMaxTotal));
            warnedAboutCap = true;
        }
        // Typical cause: uid 0 but no CAP_SYS_PTRACE, so ptrace_may_access()
        // rejects the read for every other user's process and every flow
        // reports pid=0 although process-attribution is advertised. Steady
        // state, hence once.
        if (!warnedAboutEacces && walk.allDenied()) {
            qWarning("SockDiagResolver: every /proc/<pid>/fd readlink failed "
                     "with EACCES. Process attribution will "
                     "report pid=0 for every flow. Most likely cause: the "
                     "agent has uid=0 but the systemd unit's "
                     "CapabilityBoundingSet excludes CAP_SYS_PTRACE — "
                     "ptrace_may_access() requires either matching uid "
                     "or CAP_SYS_PTRACE to follow /proc/<pid>/fd/N symlinks "
                     "for other users' processes.");
            warnedAboutEacces = true;
        }
        qCInfo(lcVerbose) << "SockDiagResolver: /proc walk refreshed,"
                          << inodeToPid.size() << "socket fds";
    }

    void maybeRefresh()
    {
        const qint64 now = clock.elapsed();
        if (now >= nextDumpMs) {
            refreshSocketTable();
            const qint64 end = clock.elapsed();
            nextDumpMs = nextRefreshAt(end, end - now, cacheTtlMs);
        }
    }

    // The known owner, unless it has closed or handed on the socket since.
    // Checked once per socket table.
    [[nodiscard]] const Owner *knownOwner(quint64 inode)
    {
        const auto it = inodeToPid.find(inode);
        if (it == inodeToPid.end()) return nullptr;
        if (it->checkedInDump != dumpCount) {
            char path[64];
            std::snprintf(path, sizeof(path), "/proc/%d/fd/%d", it->pid, it->fd);
            if (socketInodeAt(AT_FDCWD, path) != inode) {
                inodeToPid.erase(it);
                return nullptr;
            }
            it->checkedInDump = dumpCount;
        }
        return &*it;
    }

    // `inode` is in the socket table, so the socket exists.
    [[nodiscard]] const Owner *findOwner(quint64 inode)
    {
        const qint64 now   = clock.elapsed();
        const Owner *owner = knownOwner(inode);
        if (owner && now - walkedAtMs < kMaxWalkAgeMs) return owner;

        const auto miss = ownerless.constFind(inode);
        if (!owner && miss != ownerless.constEnd() && now < miss->retryAtMs) return nullptr;

        if (!owner && now >= nextQuickWalkMs && !flowOwners.isEmpty()) {
            walkFlowOwners();
            const qint64 end = clock.elapsed();
            nextQuickWalkMs  = nextRefreshAt(end, end - now, cacheTtlMs);
            owner = knownOwner(inode);
            if (owner) return owner;
        }
        if (const qint64 start = clock.elapsed(); start >= nextProcWalkMs) {
            walkedAtMs = start;
            walkAllProcesses();
            const qint64 end = clock.elapsed();
            nextProcWalkMs   = nextRefreshAt(end, end - start, cacheTtlMs);
            owner = knownOwner(inode); // walking invalidated the pointer
        }
        // The walk came after the socket was seen: nobody has it.
        if (!owner && walkedAtMs >= dumpedAtMs) {
            if (ownerless.size() >= sockdiag::kMaxSocketEntries) ownerless.clear();
            Miss &m   = ownerless[inode];
            m.waitMs    = std::clamp(m.waitMs * 2, kFirstRetryMs, kMaxRetryMs);
            m.retryAtMs = now + m.waitMs;
        }
        return owner;
    }
};

SockDiagResolver::SockDiagResolver(const ResolverTuning &tuning)
    : m_d(std::make_unique<Impl>())
{
    m_d->cacheTtlMs = safeCacheTtlMs(tuning.cacheRefreshMs);
    m_d->clock.start();
}

void SockDiagResolver::setTuning(const ResolverTuning &tuning)
{
    // cacheTtlMs is read inside maybeRefresh() under m_d->mu, so write it
    // under the same lock. safeCacheTtlMs keeps the floor so a runtime
    // hint can't turn this into a /proc blender either.
    std::scoped_lock lock(m_d->mu);
    m_d->cacheTtlMs = safeCacheTtlMs(tuning.cacheRefreshMs);
    // A shorter TTL takes effect now, not after the old one runs out.
    const qint64 soonest = m_d->clock.elapsed() + m_d->cacheTtlMs;
    m_d->nextDumpMs     = std::min(m_d->nextDumpMs, soonest);
    m_d->nextProcWalkMs = std::min(m_d->nextProcWalkMs, soonest);
    m_d->nextQuickWalkMs = std::min(m_d->nextQuickWalkMs, soonest);
}

SockDiagResolver::~SockDiagResolver()
{
    if (m_d->nlFd >= 0) ::close(m_d->nlFd);
}

bool SockDiagResolver::initialize()
{
    if (!m_d->openSocket()) return false;
    // Probe dump: if the kernel rejects sock_diag entirely (CONFIG_INET_DIAG
    // disabled — very rare) we should report failure NOW rather than first
    // call site, so the resolver advertises no capability and the UI hides
    // attribution cleanly.
    std::scoped_lock lock(m_d->mu);
    if (!m_d->dumpProto(AF_INET, IPPROTO_TCP)) {
        ::close(m_d->nlFd);
        m_d->nlFd = -1;
        return false;
    }
    m_d->ready      = true;
    // nextDumpMs is still 0, so the first resolvePid() call triggers a
    // fresh dump. The probe dump above only loaded TCPv4 and
    // is meant strictly for capability detection.
    m_d->keyToInode.clear();
    qCInfo(lcVerbose) << "SockDiagResolver: ready (probe ok)";
    return true;
}

QStringList SockDiagResolver::capabilities() const
{
    if (!m_d->ready) return {};
    return { QStringLiteral("process-attribution") };
}

bool SockDiagResolver::isFallbackFor(const Connection &flow) const
{
    if (flow.proto != L4Proto::Udp) return false;
    std::scoped_lock lock(m_d->mu);
    return m_d->isToMany(flow.socketRemote().address)
        && !m_d->hostAddrs.contains(flow.socketLocal().address);
}

qint32 SockDiagResolver::resolvePid(const Connection &flow)
{
    if (!m_d->ready) return 0;
    if (!sockdiag::hasSocketTable(flow)) return 0;
    const quint8 proto = toIanaProto(flow.proto);

    std::scoped_lock lock(m_d->mu);
    m_d->maybeRefresh();

    // Try the full 4-tuple first (connected sockets / established TCP). UDP
    // then gets a local-only fallback for unconnected sockets (see
    // sockdiag::lookupLocalInode: device-bound socket on the flow's
    // interface, exact local addr, wildcard). TCP listeners are deliberately
    // excluded from the local fallback: listener collisions are common and
    // live TCP flows should have a full tuple. The host dump and the flow's
    // ifIndex share the host netns, so device-scoped keys apply here.
    const Endpoint &local  = flow.socketLocal();
    const Endpoint &remote = flow.socketRemote();
    quint64 inode = sockdiag::kAmbiguousLocalInode;
    if (const auto it = m_d->keyToInode.constFind(
            sockdiag::makeFlowKey(proto, local.address, local.port, remote.address, remote.port));
        it != m_d->keyToInode.constEnd()) {
        inode = *it;
    } else if (proto != IPPROTO_TCP) {
        // A socket bound to "any address" means any of THIS host's. A flow
        // merely passing through from the same port isn't its business, but a
        // multicast or broadcast one that we receive is.
        const Endpoint *here = &local;
        if (!m_d->hostAddrs.contains(local.address))
            here = m_d->isToMany(remote.address) ? &remote : nullptr;
        if (here)
            inode = sockdiag::lookupLocalInode(m_d->keyToInode, proto, here->address,
                                               here->port, flow.ifIndex);
    }
    if (sockdiag::isAmbiguousLocalInode(inode)) return 0;
    const auto *owner = m_d->findOwner(inode);
    if (!owner) return 0;

    // Defend against PID reuse: if the pid's starttime has changed
    // since we enrolled it, a different process now holds that pid
    // and any later /proc/<pid>/* we'd read would be wrong.
    const auto stNow = procsnap::pidStartTime(owner->pid);
    if (!stNow.has_value() || *stNow != owner->startTime) {
        return 0;
    }

    m_d->flowOwners.insert(owner->pid);
    return owner->pid;
}

std::optional<ProcessInfo> SockDiagResolver::enrichPid(qint32 pid)
{
    if (!m_d->ready || pid <= 0) return std::nullopt;

    {
        std::scoped_lock lock(m_d->mu);
        auto it = m_d->pidToStartTime.constFind(pid);
        if (it == m_d->pidToStartTime.constEnd()) return std::nullopt;

        // Re-check PID identity immediately before /proc metadata reads.
        // This keeps the resolvePid/enrichPid split safe against PID reuse
        // while still allowing the caller to memoise enrichment per PID.
        const auto stNow = procsnap::pidStartTime(pid);
        if (!stNow.has_value() || *stNow != it.value()) {
            return std::nullopt;
        }
    }

    ProcessInfo info;
    info.pid = pid;
    procsnap::readProcStatus(info.pid, info.comm, info.uid);
    // cmdline / exe are deliberately NOT read here. This runs per pid on
    // every tick, while those fields never ride the wire (toDto drops them)
    // and no consumer reads ProcessInfo::cmdline/exe — UIs fetch them on
    // demand via GetProcessDetails / readProcessDetails ("default-cheap
    // pipeline", AGENTS.md §4). Reading them was an 8 KiB cmdline read +
    // exe readlink per pid per tick for nothing.
    return info;
}

} // namespace qiftop::backend::linuximpl
