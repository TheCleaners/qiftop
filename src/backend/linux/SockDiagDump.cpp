#include "SockDiagDump.h"

#include <QAtomicInt>
#include <QtEndian>

#include <array>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>

#include "util/Logging.h"

namespace qiftop::backend::sockdiag {

namespace {

// L3: these helpers run inside per-netns loops (up to 256 namespaces ×
// 4 dumps per tick, every 5 s). A steady-state failure (kernel without
// sock_diag, sandbox blocking netlink) would otherwise log per call
// and drown the journal. Warn ONCE per process lifetime per failure
// site — the conditions are steady-state, not per-tick races.
bool warnOnce(QAtomicInt &flag)
{
    return flag.testAndSetRelaxed(0, 1);
}

QAtomicInt g_warnedSocket  = 0;
QAtomicInt g_warnedBind    = 0;
QAtomicInt g_warnedSend    = 0;
QAtomicInt g_warnedRecv    = 0;
QAtomicInt g_warnedNlError = 0;
QAtomicInt g_warnedCap     = 0;

} // namespace

int openSockDiagSocket()
{
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC,
                            NETLINK_SOCK_DIAG);
    if (fd < 0) {
        if (warnOnce(g_warnedSocket)) {
            qCWarning(lcVerbose) << "sockdiag::openSockDiagSocket: socket:"
                                 << std::strerror(errno)
                                 << "(warning once; suppressing repeats)";
        }
        return -1;
    }
    sockaddr_nl sa{};
    sa.nl_family = AF_NETLINK;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        if (warnOnce(g_warnedBind)) {
            qCWarning(lcVerbose) << "sockdiag::openSockDiagSocket: bind:"
                                 << std::strerror(errno)
                                 << "(warning once; suppressing repeats)";
        }
        ::close(fd);
        return -1;
    }
    return fd;
}

namespace {

// Sends one dump request and parses the answer into outMap.
bool runDump(int nlFd, const void *request, size_t length, quint8 proto,
             QHash<QByteArray, quint64> &outMap);

// TCP states a listed flow can't be matched in: TIME_WAIT and NEW_SYN_RECV
// have no socket inode, and listeners are never matched by port alone.
constexpr quint32 kTcpStates = ~((1u << 3) | (1u << 6) | (1u << 10) | (1u << 12));

QByteArray readProcFile(const char *path, qsizetype maxBytes)
{
    QByteArray text;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return text;
    std::array<char, 8192> buf{};
    while (text.size() < maxBytes) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        text.append(buf.data(), n);
    }
    ::close(fd);
    return text;
}

// Each TCP dump walks the kernel's whole hash table, which all namespaces
// share, whatever it is asked for. The old request type covers both address
// families in one go; the current one needs a dump for each.
void dumpTcpSockets(int nlFd, QHash<QByteArray, quint64> &outMap)
{
    static QAtomicInt unsupported = 0;
    if (unsupported.loadRelaxed() == 0) {
        struct {
            nlmsghdr      nlh;
            inet_diag_req req;
        } msg{};
        msg.nlh.nlmsg_len    = sizeof(msg);
        msg.nlh.nlmsg_type   = TCPDIAG_GETSOCK;
        msg.nlh.nlmsg_flags  = NLM_F_REQUEST | NLM_F_DUMP;
        msg.nlh.nlmsg_seq    = 1;
        msg.req.idiag_states = kTcpStates;
        if (runDump(nlFd, &msg, sizeof(msg), IPPROTO_TCP, outMap))
            return;
        unsupported.storeRelaxed(1);
    }
    (void)dumpSocketsViaFd(nlFd, AF_INET,  IPPROTO_TCP, outMap, 1);
    (void)dumpSocketsViaFd(nlFd, AF_INET6, IPPROTO_TCP, outMap, 2);
}

} // namespace

void dumpAllSockets(int nlFd, QHash<QByteArray, quint64> &outMap)
{
    const SocketsInUse used = parseSockstat(
        readProcFile("/proc/thread-self/net/sockstat", 4096),
        readProcFile("/proc/thread-self/net/sockstat6", 4096));
    // UDP first: a table full of TCP connections must not push it out.
    if (used.udp) {
        (void)dumpSocketsViaFd(nlFd, AF_INET,  IPPROTO_UDP, outMap, 3);
        (void)dumpSocketsViaFd(nlFd, AF_INET6, IPPROTO_UDP, outMap, 4);
    }
    readPingSockets(outMap);
    if (used.tcp)
        dumpTcpSockets(nlFd, outMap);
}

bool dumpSocketsViaFd(int nlFd, quint8 family, quint8 proto,
                      QHash<QByteArray, quint64> &outMap, quint32 seqHint)
{
    struct {
        nlmsghdr           nlh;
        inet_diag_req_v2   req;
    } msg{};
    msg.nlh.nlmsg_len   = sizeof(msg);
    msg.nlh.nlmsg_type  = SOCK_DIAG_BY_FAMILY;
    msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    msg.nlh.nlmsg_seq   = seqHint;
    msg.req.sdiag_family   = family;
    msg.req.sdiag_protocol = proto;
    // UDP has only one "state" but the kernel requires the mask to be
    // non-zero. ~0 is the ss(8) idiom.
    msg.req.idiag_states   = proto == IPPROTO_TCP ? kTcpStates : ~0u;
    msg.req.idiag_ext      = 0;
    msg.req.id             = {};

    return runDump(nlFd, &msg, sizeof(msg), proto, outMap);
}

namespace {

bool runDump(int nlFd, const void *request, size_t length, quint8 proto,
             QHash<QByteArray, quint64> &outMap)
{
    if (::send(nlFd, request, length, 0) < 0) {
        if (warnOnce(g_warnedSend)) {
            qCWarning(lcVerbose) << "sockdiag::dumpSocketsViaFd: send:"
                                 << std::strerror(errno)
                                 << "(warning once; suppressing repeats)";
        }
        return false;
    }

    std::array<char, 16384> buf{};
    for (;;) {
        ssize_t n = ::recv(nlFd, buf.data(), buf.size(), MSG_TRUNC);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (warnOnce(g_warnedRecv)) {
                qCWarning(lcVerbose) << "sockdiag::dumpSocketsViaFd: recv:"
                                     << std::strerror(errno)
                                     << "(warning once; suppressing repeats)";
            }
            return false;
        }
        // MSG_TRUNC makes recv() report the REAL datagram length even
        // when it exceeded our buffer — in that case the tail was
        // discarded by the kernel and parsing the partial buffer would
        // read decapitated messages. Bail on the whole dump.
        if (n > static_cast<ssize_t>(buf.size())) {
            static QAtomicInt warnedOnce = 0;
            if (warnedOnce.testAndSetRelaxed(0, 1)) {
                qWarning() << "sockdiag::dumpSocketsViaFd: oversized netlink message"
                           << n << "bytes exceeds buffer" << buf.size()
                           << "bytes; skipping dump";
            }
            return false;
        }
        if (n == 0) return true;

        int nlErrno = 0;
        switch (parseDumpChunk(buf.data(), n, proto, outMap, &nlErrno)) {
        case DumpChunkResult::Done:
            if (outMap.size() >= kMaxSocketEntries
                && warnOnce(g_warnedCap)) {
                qWarning("sockdiag: socket table hit the %d-entry cap; "
                         "flows beyond it stay unattributed this tick "
                         "(warning once; suppressing repeats)",
                         kMaxSocketEntries);
            }
            return true;
        case DumpChunkResult::Failed:
            if (warnOnce(g_warnedNlError)) {
                qCWarning(lcVerbose)
                    << "sockdiag::dumpSocketsViaFd: NLMSG_ERROR/malformed:"
                    << (nlErrno ? std::strerror(nlErrno) : "short message")
                    << "(warning once; suppressing repeats)";
            }
            return false;
        case DumpChunkResult::NeedMore:
            break;
        }
    }
}

} // namespace

void readPingSockets(QHash<QByteArray, quint64> &outMap)
{
    // thread-self, not /proc/net: that one follows the main thread, and
    // NetnsScanner calls this from a worker that has entered another namespace.
    constexpr struct { const char *path; quint8 proto; } kTables[] = {
        {"/proc/thread-self/net/icmp",  IPPROTO_ICMP},
        {"/proc/thread-self/net/icmp6", IPPROTO_ICMPV6},
    };
    constexpr qsizetype kMaxBytes = qsizetype{4} * 1024 * 1024;
    for (const auto &t : kTables) {
        // Empty: no IPv6, or no ping sockets at all.
        parsePingTable(readProcFile(t.path, kMaxBytes), t.proto, outMap);
    }
}

} // namespace qiftop::backend::sockdiag

