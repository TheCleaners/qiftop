#pragma once

#include <QHash>
#include <QList>

#include "backend/ProcessResolver.h"

namespace qiftop::backend::linuximpl {

// Container nesting chain for a just-captured birth. Resolves the cgroup by
// the ID the eBPF program recorded, not through /proc/<pid>, because the
// process may already have exited. Cgroup ids are never reused, so answers are
// cached by id: one lookup per container, not per connection.
//
// Needs cgroup v2 mounted at /sys/fs/cgroup and CAP_DAC_READ_SEARCH; otherwise
// it falls back to /proc/<pid>/cgroup, which works while the process is alive.
//
// Not thread-safe: used only from the ring-buffer reader thread.
class BirthContainerLookup {
public:
    BirthContainerLookup();
    ~BirthContainerLookup();

    BirthContainerLookup(const BirthContainerLookup &)            = delete;
    BirthContainerLookup &operator=(const BirthContainerLookup &) = delete;

    [[nodiscard]] QList<ContainerInfo> chainFor(quint64 cgroupId, qint32 pid);

    // Path of a cgroup relative to the v2 root ("/system.slice/x.service"),
    // or empty when it can't be resolved.
    [[nodiscard]] QString pathForId(quint64 cgroupId) const;

private:
    static constexpr int kCacheMaxItems = 4096; // clear-on-overflow (§8a rule 8)

    int  m_rootFd = -1;
    bool m_crioPreferred = false;
    QHash<quint64, QList<ContainerInfo>> m_byId;
};

} // namespace qiftop::backend::linuximpl
