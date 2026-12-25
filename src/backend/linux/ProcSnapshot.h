#pragma once

// Pure helpers for reading a few /proc fields needed to defend against
// PID reuse races. Kept header-only so unit tests can exercise the
// parsing logic with synthetic fixtures (the I/O entry point reads a
// real /proc/<pid>/stat; the parsing entry point takes a QByteArray).
//
// Included from the transport-neutral backend/Attribution.cpp, so this
// header must still compile on any Qt 6 target: the raw POSIX read path is
// Linux-only, everything else falls back to QFile (where the read simply
// fails on a non-procfs OS).

#include <QByteArray>
#include <QFile>
#include <QHash>

#include <cstdio>
#include <optional>

#include <QFile>
#include <QString>

#if defined(Q_OS_LINUX)
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace qiftop::backend::linuximpl::procsnap {

// /proc/<pid>/stat is a single line:
//   pid (comm) state ppid ... starttime ...
// Field 22 (1-based) is starttime in clock ticks since boot.
// The (comm) field can contain spaces and parentheses, so we must
// scan from the LAST ')' rather than splitting naively.
//
// Returns nullopt on any parse failure. Returned value is the raw
// starttime jiffies; only equality matters for our reuse check.
// Allocation-free: scans the raw bytes in place.
inline std::optional<quint64> parseStartTime(const char *data, qsizetype size)
{
    if (!data || size <= 0) return std::nullopt;
    qsizetype rp = size - 1;
    while (rp >= 0 && data[rp] != ')') --rp;
    if (rp < 0 || rp + 2 >= size) return std::nullopt;
    // After ") " there are 19 space-separated fields (state is the first)
    // before starttime.
    qsizetype pos = rp + 2;
    for (int field = 0; field < 19; ++field) {
        while (pos < size && data[pos] != ' ') ++pos;
        if (pos >= size) return std::nullopt;
        ++pos;
    }
    quint64 v = 0;
    qsizetype digits = 0;
    for (; pos < size && data[pos] != ' ' && data[pos] != '\n'; ++pos, ++digits) {
        const char ch = data[pos];
        if (ch < '0' || ch > '9') return std::nullopt;
        const quint64 d = quint64(ch - '0');
        if (v > (~quint64(0) - d) / 10) return std::nullopt; // overflow
        v = v * 10 + d;
    }
    if (digits == 0) return std::nullopt;
    return v;
}

inline std::optional<quint64> parseStartTime(const QByteArray &stat)
{
    return parseStartTime(stat.constData(), stat.size());
}

// Uncached read of /proc/<pid>/stat field 22. Prefer pidStartTime().
inline std::optional<quint64> readPidStartTime(qint32 pid)
{
    if (pid <= 0) return std::nullopt;
#if defined(Q_OS_LINUX)
    // Raw open/read into a stack buffer: this runs per flow on the agent's
    // data path, and QFile + a QString path cost several allocations each.
    char path[32];
    std::snprintf(path, sizeof(path), "/proc/%d/stat", int(pid));
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;   // ENOENT/EACCES: pid gone (§8a rule 1)
    char buf[4096];
    qsizetype n = 0;
    for (;;) {
        // Resolvers call this under their cache mutex. procfs generates stat in
        // memory, so the read never waits on a disk or a peer.
        // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
        const ssize_t r = ::read(fd, buf + n, sizeof(buf) - size_t(n));
        if (r <= 0) break;
        n += r;
        if (n >= qsizetype(sizeof(buf))) break;
    }
    ::close(fd);
    return parseStartTime(buf, n);
#else
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    return parseStartTime(f.read(4096));
#endif
}

// ---------------------------------------------------------------------------
// Pass-scoped starttime memo.
//
// One attribution pass (backend::attributeFlows over a snapshot) used to read
// /proc/<pid>/stat several times PER FLOW: the sock_diag/netns resolvePid
// reuse guard, attributeFlows' memo key, then again in enrichPid and the
// cgroup lookups — thousands of open/read/close cycles per tick at the
// 4096-flow cap. While a StartTimeMemoScope is alive on a thread, every
// pidStartTime() call on THAT thread is answered from a per-pass memo (one
// real read per pid per pass, including "pid gone" results).
//
// Safety: this treats a pid's identity as fixed for the duration of one pass
// (milliseconds). That is the same assumption attributeFlows' (pid,
// starttime) memo already makes, and no weaker than the guard itself, which
// can always race a reuse between the check and the use. Reuse ACROSS passes
// is still caught: the memo dies with the scope. Scopes nest (inner scopes
// reuse the outermost memo) and are strictly thread-local, so resolver worker
// threads (NetnsScanner's scan, the eBPF reader) are never affected.
// ---------------------------------------------------------------------------

namespace detail {
using StartTimeMemo = QHash<qint32, std::optional<quint64>>;
inline thread_local StartTimeMemo *tlsStartTimeMemo = nullptr;
} // namespace detail

class StartTimeMemoScope {
public:
    StartTimeMemoScope()
    {
        if (!detail::tlsStartTimeMemo) {
            detail::tlsStartTimeMemo = &m_memo;
            m_owner = true;
        }
    }
    ~StartTimeMemoScope()
    {
        if (m_owner) detail::tlsStartTimeMemo = nullptr;
    }
    StartTimeMemoScope(const StartTimeMemoScope &) = delete;
    StartTimeMemoScope &operator=(const StartTimeMemoScope &) = delete;

private:
    detail::StartTimeMemo m_memo;
    bool                  m_owner = false;
};

// Returns the starttime field of /proc/<pid>/stat, or nullopt if the
// pid does not exist or the file cannot be parsed. Use the returned
// value as an identity token: if a later call returns a DIFFERENT
// value for the same pid, the kernel has reused that pid for a new
// process and any cached attribution is stale. Memoised while a
// StartTimeMemoScope is active on the calling thread.
inline std::optional<quint64> pidStartTime(qint32 pid)
{
    if (pid <= 0) return std::nullopt;
    if (auto *memo = detail::tlsStartTimeMemo) {
        if (auto it = memo->constFind(pid); it != memo->constEnd())
            return it.value();
        const auto v = readPidStartTime(pid);
        memo->insert(pid, v);
        return v;
    }
    return readPidStartTime(pid);
}

// Parse /proc/<pid>/status — extract Name (first token, comm) and Uid
// (real uid, first of 4 fields). Returns false on any I/O error.
inline bool readProcStatus(qint32 pid, QString &comm, quint32 &uid)
{
    QFile f(QStringLiteral("/proc/%1/status").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return false;
    // /proc/<pid>/status is typically <4 KiB.
    const QByteArray data = f.read(4096);
    for (const auto &line : data.split('\n')) {
        if (line.startsWith("Name:")) {
            comm = QString::fromUtf8(line.mid(5).trimmed());
        } else if (line.startsWith("Uid:")) {
            const auto parts = QByteArray(line.mid(4)).simplified().split(' ');
            if (!parts.isEmpty()) uid = parts.first().toUInt();
        }
    }
    return true;
}

} // namespace qiftop::backend::linuximpl::procsnap
