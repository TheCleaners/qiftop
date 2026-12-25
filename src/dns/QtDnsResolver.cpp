#include "QtDnsResolver.h"
#include "util/Printable.h"

#include <QHostInfo>

#include <algorithm>
#include <vector>

namespace {
// Tunables. The cache must hold the names of everything on screen (4096 rows
// from the agent plus stale ones, two addresses each), or live rows would push
// each other out. A few MB at worst; a typical workstation never gets there.
constexpr int    kMaxEntries     = 16384;
constexpr qint64 kNegativeTtlMs  = qint64(5) * 60 * 1000;
constexpr qint64 kPositiveTtlMs  = qint64(60) * 60 * 1000;
constexpr int    kMaxRunning     = 16;
// What doesn't fit is asked for again by whoever needs it.
constexpr int    kMaxQueued      = 8192;

int g_running = 0; // over all instances; main thread only
} // namespace

QtDnsResolver::QtDnsResolver(QObject *parent)
    : DnsResolver(parent)
{
    m_clock.start();
}

QtDnsResolver::~QtDnsResolver()
{
    // Nobody will hear of these, so they stay in g_running.
    for (auto it = m_pendingById.cbegin(); it != m_pendingById.cend(); ++it)
        QHostInfo::abortHostLookup(it.key());
}

bool QtDnsResolver::lookupsRunning()
{
    return g_running > 0;
}

QString QtDnsResolver::cachedName(const QHostAddress &addr) const
{
    return m_cache.value(addr).name;
}

void QtDnsResolver::resolve(const QHostAddress &addr)
{
    if (addr.isNull())
        return;
    if (const auto it = m_cache.find(addr); it != m_cache.end()) {
        it->lastUse = ++m_useCounter;
        if (m_clock.elapsed() - it->storedMs < (it->negative ? kNegativeTtlMs : kPositiveTtlMs))
            return;
    }
    if (m_queue.size() >= kMaxQueued || m_pendingAddrs.contains(addr))
        return;
    m_pendingAddrs.insert(addr);
    m_queue.enqueue(addr);
    startQueued();
}

void QtDnsResolver::startQueued()
{
    while (!m_queue.isEmpty() && m_pendingById.size() + m_unwanted.size() < kMaxRunning) {
        const QHostAddress addr = m_queue.dequeue();
        m_pendingById.insert(startLookup(addr), addr);
        ++g_running;
    }
}

int QtDnsResolver::startLookup(const QHostAddress &addr)
{
    return QHostInfo::lookupHost(addr.toString(), this, &QtDnsResolver::onLookupFinished);
}

void QtDnsResolver::clearCache()
{
    m_cache.clear();
}

void QtDnsResolver::cancelPending()
{
    m_queue.clear();
    for (auto it = m_pendingById.cbegin(); it != m_pendingById.cend(); ++it)
        m_unwanted.insert(it.key());
    m_pendingById.clear();
    m_pendingAddrs.clear();
}

void QtDnsResolver::primeCacheForTest(const QHostAddress &addr,
                                      const QString      &name,
                                      bool                negative)
{
    store(addr, name, negative);
}

void QtDnsResolver::store(const QHostAddress &addr, const QString &name, bool negative)
{
    m_cache.insert(addr, Entry{name, m_clock.elapsed(), ++m_useCounter, negative});

    // Drop in batches (~3%) so we amortise the cost across many inserts.
    if (m_cache.size() > kMaxEntries) {
        std::vector<quint64> uses;
        uses.reserve(size_t(m_cache.size()));
        for (const Entry &e : std::as_const(m_cache))
            uses.push_back(e.lastUse);
        const auto cut = uses.begin() + kMaxEntries / 32;
        std::nth_element(uses.begin(), cut, uses.end());
        const quint64 oldestKept = *cut;
        m_cache.removeIf([&](const auto &it) { return it.value().lastUse < oldestKept; });
    }
}

void QtDnsResolver::onLookupFinished(const QHostInfo &info)
{
    finishLookup(info.lookupId(), info.hostName(), info.error() != QHostInfo::NoError);
}

void QtDnsResolver::finishLookup(int id, const QString &hostName, bool failed)
{
    if (m_unwanted.remove(id)) {
        --g_running;
        startQueued();
        return;
    }
    const auto it = m_pendingById.constFind(id);
    if (it == m_pendingById.constEnd())
        return;
    // Real copy, not a const ref: erase(it) on the next line invalidates *it,
    // and addr is read several times afterwards.
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    const QHostAddress addr = *it;
    m_pendingById.erase(it);
    m_pendingAddrs.remove(addr);
    --g_running;
    startQueued();

    QString name = util::printable(hostName);
    failed = failed || name.isEmpty() || name == addr.toString();
    if (failed) {
        // Keep a name that was good an hour ago; try again before long.
        const auto old = m_cache.constFind(addr);
        const bool hadName = old != m_cache.constEnd() && old->name != addr.toString();
        name = hadName ? old->name : addr.toString(); // else a negative entry
    }

    store(addr, name, failed);
    emit resolved(addr, name);
}
