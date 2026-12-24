#include "backend/linux/BirthContainerLookup.h"

#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <QFile>

#include "backend/linux/CgroupParse.h"

namespace qiftop::backend::linuximpl {

namespace {
constexpr char kCgroupRoot[] = "/sys/fs/cgroup";
constexpr int  kFileIdKernfs = 0xfe; // FILEID_KERNFS, <linux/exportfs.h>
} // namespace

BirthContainerLookup::BirthContainerLookup()
    : m_crioPreferred(QFile::exists(QStringLiteral("/run/crio/crio.sock")))
{
    struct statfs st{};
    if (::statfs(kCgroupRoot, &st) == 0 && st.f_type == CGROUP2_SUPER_MAGIC)
        m_rootFd = ::open(kCgroupRoot, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

BirthContainerLookup::~BirthContainerLookup()
{
    if (m_rootFd >= 0)
        ::close(m_rootFd);
}

QString BirthContainerLookup::pathForId(quint64 cgroupId) const
{
    if (m_rootFd < 0 || cgroupId == 0)
        return {};

    // A cgroup v2 id IS the kernfs file handle of its directory.
    alignas(file_handle) char buf[sizeof(file_handle) + sizeof(cgroupId)] = {};
    auto *fh = reinterpret_cast<file_handle *>(buf);
    fh->handle_bytes = sizeof(cgroupId);
    fh->handle_type  = kFileIdKernfs;
    std::memcpy(fh->f_handle, &cgroupId, sizeof(cgroupId));

    const int fd = ::open_by_handle_at(m_rootFd, fh, O_PATH | O_CLOEXEC);
    if (fd < 0)
        return {}; // cgroup already removed, or no CAP_DAC_READ_SEARCH
    char link[4096];
    const QByteArray self = "/proc/self/fd/" + QByteArray::number(fd);
    const ssize_t n = ::readlink(self.constData(), link, sizeof(link));
    ::close(fd);

    constexpr qsizetype rootLen = sizeof(kCgroupRoot) - 1;
    if (n <= rootLen || std::memcmp(link, kCgroupRoot, rootLen) != 0
        || link[rootLen] != '/')
        return {};
    return QString::fromUtf8(link + rootLen, n - rootLen);
}

QList<ContainerInfo> BirthContainerLookup::chainFor(quint64 cgroupId, qint32 pid)
{
    if (auto it = m_byId.constFind(cgroupId); it != m_byId.constEnd())
        return it.value();

    const auto hint = m_crioPreferred ? cgroup::CgroupHint::PreferCrio
                                      : cgroup::CgroupHint::Auto;
    const QString path = pathForId(cgroupId);
    if (path.isEmpty()) {
        QFile f(QStringLiteral("/proc/%1/cgroup").arg(pid));
        if (!f.open(QIODevice::ReadOnly))
            return {};
        return cgroup::classifyProcCgroupChain(QString::fromUtf8(f.read(4096)), hint);
    }

    const auto chain = cgroup::classifyPathChain(path, hint);
    if (m_byId.size() >= kCacheMaxItems)
        m_byId.clear();
    m_byId.insert(cgroupId, chain);
    return chain;
}

} // namespace qiftop::backend::linuximpl
