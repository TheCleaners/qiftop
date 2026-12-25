#pragma once

// Finds the sockets a process holds, by reading its /proc/<pid>/fd links.
// Shared by SockDiagResolver (host) and NetnsScanner (other namespaces).

#include <QHash>
#include <QtGlobal>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <optional>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "SockDiagParse.h"

namespace qiftop::backend::linuximpl {

// The inode behind one /proc/<pid>/fd entry, if it is a socket. `error` gets
// errno when the link can't be read.
[[nodiscard]] inline std::optional<quint64> socketInodeAt(int dirFd, const char *path,
                                                          int *error = nullptr)
{
    // Socket links are short ("socket:[123]"); one that fills this isn't one.
    char link[64];
    const ssize_t n = ::readlinkat(dirFd, path, link, sizeof(link));
    if (error) *error = n < 0 ? errno : 0;
    if (n <= 0 || size_t(n) == sizeof(link)) return std::nullopt;
    return sockdiag::parseSocketLinkBytes(link, qsizetype(n));
}

// One walk over many processes. Any local user can open (or dup) huge numbers
// of files, so it is bounded: per process, per user (or a few processes would
// use up everyone's share), and in total.
class ProcFdWalk {
public:
    static constexpr int    kMaxPerPid  = 65'536;
    static constexpr qint64 kMaxPerUser = 131'072;  // not root
    static constexpr qint64 kMaxTotal   = 524'288;

    // found(inode, fdNumber) for each socket. False if the process is gone or
    // out of bounds.
    template <typename Found>
    bool visit(long pid, Found &&found)
    {
        if (exhausted()) return false;
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/%ld/fd", pid);
        DIR *dir = ::opendir(path);
        if (!dir) return false;
        // Not the owner of the fd directory: a process can make that root by
        // turning off its core dumps.
        struct stat st{};
        std::snprintf(path, sizeof(path), "/proc/%ld", pid);
        const uid_t uid   = ::stat(path, &st) == 0 ? st.st_uid : 0;
        const int   dirFd = ::dirfd(dir);
        if (dirFd < 0) {
            ::closedir(dir);
            return false;
        }
        qint64     &ofUser = m_perUser[uid];
        int         ofPid  = 0;
        while (const dirent *de = ::readdir(dir)) {
            if (de->d_name[0] == '.') continue;
            if (ofPid >= kMaxPerPid || (uid != 0 && ofUser >= kMaxPerUser) || exhausted()) {
                m_capped = true;
                break;
            }
            ++ofPid;
            ++ofUser;
            ++m_total;
            int error = 0;
            if (const auto inode = socketInodeAt(dirFd, de->d_name, &error))
                found(*inode, int(::strtol(de->d_name, nullptr, 10)));
            if (error == EACCES) ++m_denied;
            else if (error == 0) ++m_read;
        }
        ::closedir(dir);
        return true;
    }

    [[nodiscard]] bool   exhausted() const { return m_total >= kMaxTotal; }
    [[nodiscard]] bool   capped() const { return m_capped; }
    [[nodiscard]] qint64 total() const { return m_total; }
    // Not one link could be read although some were there.
    [[nodiscard]] bool   allDenied() const { return m_read == 0 && m_denied > 0; }

private:
    QHash<uid_t, qint64> m_perUser;
    qint64               m_total  = 0;
    qint64               m_read   = 0;
    qint64               m_denied = 0;
    bool                 m_capped = false;
};

} // namespace qiftop::backend::linuximpl
