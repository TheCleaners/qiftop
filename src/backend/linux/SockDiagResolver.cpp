#include "SockDiagResolver.h"
#include "SockDiagParse.h"
#include "SockDiagDump.h"
#include "ProcSnapshot.h"

#include "backend/Connection.h"

#include <QFile>

#include <algorithm>
#include <array>
#include <optional>

#include <cerrno>
#include <cstring>
#include <vector>

#include <dirent.h>
#include <sys/socket.h>
#include <unistd.h>

#include <netinet/in.h>

#include "util/Logging.h"

namespace qiftop::backend::linuximpl {

namespace {

constexpr int kDefaultCacheTtlMs = 1000;
constexpr int kMinCacheTtlMs = 100;

// Any local user can open (or dup) huge numbers of fds. Bound what one walk
// visits, per process so a single hog can't use up everyone else's share.
constexpr int    kMaxFdsPerPid  = 65536;
constexpr qint64 kMaxFdsPerWalk = 512 * 1024;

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

using sockdiag::makeFlowKey;
// Local alias for the historical call site name.
inline auto &makeKey = makeFlowKey;

} // namespace

struct SockDiagResolver::Impl {
    int           nlFd = -1;
    QElapsedTimer clock;
    qint64        nextDumpMs = 0;     // clock.elapsed() at which a refresh is due
    int           cacheTtlMs = kDefaultCacheTtlMs;

    std::mutex                  mu;
    QHash<QByteArray, quint64>  keyToInode;     // 4-tuple -> kernel inode
    // socket inode -> (owning pid, pid starttime jiffies). starttime is
    // captured at enrollment so a later lookup can detect PID reuse
    // (kernel hands out the same pid to a brand-new process) and skip
    // reading /proc/<pid>/* for the unrelated process.
    struct PidStamp { qint32 pid; quint64 startTime; };
    QHash<quint64, PidStamp>    inodeToPid;
    QHash<qint32, quint64>      pidToStartTime;
    qint64                      nextProcWalkMs = 0;
    bool                        ready = false;
    bool                        warnedAboutEacces = false;
    bool                        warnedAboutCap = false;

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
        dumpProto(AF_INET,  IPPROTO_TCP);
        dumpProto(AF_INET6, IPPROTO_TCP);
        dumpProto(AF_INET,  IPPROTO_UDP);
        dumpProto(AF_INET6, IPPROTO_UDP);
        qCInfo(lcVerbose) << "SockDiagResolver: socket table refreshed,"
                          << keyToInode.size() << "entries";
    }

    void refreshProcWalk()
    {
        // Repopulate from scratch — PIDs reuse + socket churn make
        // partial diffs error-prone, and a full walk on a typical
        // desktop is < 5 ms. Uses raw POSIX readdir/readlink because
        // Qt's QDir filters skip /proc/<pid>/fd/* entries — they
        // symlink to magic targets like "socket:[N]" that don't
        // resolve to a real inode, so QDir::Files (S_ISREG of target)
        // excludes them.
        inodeToPid.clear();
        pidToStartTime.clear();
        DIR *procDir = ::opendir("/proc");
        if (!procDir) return;
        std::vector<char> linkBuf(256);
        // Track readlink EACCES so we can warn ONCE per process lifetime
        // if /proc/<pid>/fd is unreadable across the board (typical
        // cause: agent has uid=0 but no CAP_SYS_PTRACE, so
        // ptrace_may_access() rejects readlink on every non-root
        // process's fd symlinks → inodeToPid stays empty → every flow
        // reports pid=0 even though process-attribution capability is
        // advertised. Silent until now; one warning is enough — the
        // condition is steady-state, not a once-per-tick race).
        int readlinkOk = 0;
        int readlinkEacces = 0;
        bool capped = false;
        qint64 fdsSeen = 0;
        while (auto *de = ::readdir(procDir)) {
            // M9: hard cap — a malicious fd flood (millions of socket
            // fds) must not stall or OOM the root agent. Stop the walk
            // at the cap; the maps are rebuilt from scratch next TTL,
            // so this is the bounded-cache discipline of AGENTS.md §8a
            // rule 8 applied to a per-tick map.
            if (inodeToPid.size() >= sockdiag::kMaxSocketEntries
                || fdsSeen >= kMaxFdsPerWalk) {
                capped = true;
                break;
            }
            const char *name = de->d_name;
            if (name[0] < '0' || name[0] > '9') continue;
            char *endp = nullptr;
            const long pid = ::strtol(name, &endp, 10);
            if (endp == name || *endp != '\0' || pid <= 0) continue;

            char fdPath[64];
            std::snprintf(fdPath, sizeof(fdPath), "/proc/%ld/fd", pid);
            DIR *fdDir = ::opendir(fdPath);
            if (!fdDir) continue;
            // Snapshot once per pid per refresh, then reuse for every socket fd
            // owned by that pid. The resolve/enrich paths still re-check the
            // current starttime before serving cached attribution. Read
            // lazily on the pid's FIRST socket fd: most pids (kernel
            // threads, socket-less daemons) own none, and reading their
            // /proc/<pid>/stat was pure waste on every refresh.
            std::optional<quint64> startTime;
            int fdsOfPid = 0;
            while (auto *fde = ::readdir(fdDir)) {
                if (fde->d_name[0] == '.') continue;
                ++fdsSeen;
                if (++fdsOfPid > kMaxFdsPerPid) {
                    capped = true;
                    break;
                }
                char linkPath[96];
                std::snprintf(linkPath, sizeof(linkPath),
                              "/proc/%ld/fd/%s", pid, fde->d_name);
                for (;;) {
                    const ssize_t n = ::readlink(linkPath, linkBuf.data(),
                                                 linkBuf.size());
                    if (n < 0) {
                        if (errno == EACCES) ++readlinkEacces;
                        break;
                    }
                    ++readlinkOk;
                    if (static_cast<size_t>(n) < linkBuf.size()) {
                        if (auto inode = sockdiag::parseSocketLinkBytes(
                                linkBuf.data(), qsizetype(n))) {
                            // If the pid is already gone, store 0 — resolvePid
                            // will reject it when the guard cannot re-read the
                            // same starttime.
                            if (!startTime)
                                startTime = procsnap::pidStartTime(qint32(pid))
                                                .value_or(0);
                            inodeToPid.insert(*inode, { qint32(pid), *startTime });
                            pidToStartTime.insert(qint32(pid), *startTime);
                        }
                        break;
                    }
                    linkBuf.resize(linkBuf.size() * 2);
                }
            }
            ::closedir(fdDir);
        }
        ::closedir(procDir);
        if (capped && !warnedAboutCap) {
            qWarning("SockDiagResolver: /proc fd walk hit a cap (%d sockets, "
                     "%d fds per process, %lld fds in total); flows owned by "
                     "unwalked fds will report pid=0 (warning once; "
                     "suppressing repeats).",
                     sockdiag::kMaxSocketEntries, kMaxFdsPerPid,
                     static_cast<long long>(kMaxFdsPerWalk));
            warnedAboutCap = true;
        }
        if (!warnedAboutEacces && readlinkOk == 0 && readlinkEacces > 0) {
            qWarning("SockDiagResolver: every /proc/<pid>/fd readlink failed "
                     "with EACCES (%d attempts). Process attribution will "
                     "report pid=0 for every flow. Most likely cause: the "
                     "agent has uid=0 but the systemd unit's "
                     "CapabilityBoundingSet excludes CAP_SYS_PTRACE — "
                     "ptrace_may_access() requires either matching uid "
                     "or CAP_SYS_PTRACE to follow /proc/<pid>/fd/N symlinks "
                     "for other users' processes.",
                     readlinkEacces);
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
        if (now >= nextProcWalkMs) {
            const qint64 start = clock.elapsed();
            refreshProcWalk();
            const qint64 end = clock.elapsed();
            nextProcWalkMs = nextRefreshAt(end, end - start, cacheTtlMs);
        }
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

qint32 SockDiagResolver::resolvePid(const Connection &flow)
{
    if (!m_d->ready) return 0;
    const quint8 proto = (flow.proto == L4Proto::Tcp)
        ? quint8{IPPROTO_TCP}
        : (flow.proto == L4Proto::Udp ? quint8{IPPROTO_UDP} : quint8{0});
    if (proto == 0) return 0;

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
            makeKey(proto, local.address, local.port, remote.address, remote.port));
        it != m_d->keyToInode.constEnd()) {
        inode = *it;
    } else if (proto == IPPROTO_UDP) {
        inode = sockdiag::lookupLocalInode(m_d->keyToInode, proto, local.address,
                                           local.port, flow.ifIndex);
    }
    if (sockdiag::isAmbiguousLocalInode(inode)) return 0;
    auto itPid = m_d->inodeToPid.constFind(inode);
    if (itPid == m_d->inodeToPid.constEnd()) return 0;

    // Defend against PID reuse: if the pid's starttime has changed
    // since we enrolled it, a different process now holds that pid
    // and any later /proc/<pid>/* we'd read would be wrong.
    const auto stNow = procsnap::pidStartTime(itPid->pid);
    if (!stNow.has_value() || *stNow != itPid->startTime) {
        return 0;
    }

    return itPid->pid;
}

std::optional<ProcessInfo> SockDiagResolver::enrichPid(qint32 pid)
{
    if (!m_d->ready || pid <= 0) return std::nullopt;

    {
        std::scoped_lock lock(m_d->mu);
        m_d->maybeRefresh();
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
