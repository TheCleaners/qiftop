#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QQueue>
#include <QSet>

#include "DnsResolver.h"

// QHostInfo-backed DNS resolver. Uses Qt's built-in async lookup, so no
// threads are needed. Results are cached in-process with these bounds:
//
//   * A hard cap on cache size (kMaxEntries). On overflow the entries that
//     haven't been asked for in the longest time go first, so what is on
//     screen stays (ConnectionAggregator keeps asking for it).
//   * Names are looked up again after kPositiveTtlMs; the old one stays
//     visible meanwhile. Failures (hostname equals raw address) are tried
//     again after kNegativeTtlMs.
//   * Few lookups run at once and the rest wait in our own queue, not Qt's:
//     Qt works through its queue before the process may exit, which with a dead
//     DNS server takes seconds per address.
class QtDnsResolver : public DnsResolver {
    Q_OBJECT

public:
    explicit QtDnsResolver(QObject *parent = nullptr);
    ~QtDnsResolver() override;

    [[nodiscard]] QString cachedName(const QHostAddress &addr) const override;

    // Lookups that are running can't be stopped, and Qt waits for them when
    // the application is destroyed (up to ~10 s with a dead server). True if
    // there may be any.
    [[nodiscard]] static bool lookupsRunning();

public slots:
    void resolve(const QHostAddress &addr) override;
    void clearCache() override;
    void cancelPending() override;

public:
    // Test seam: bypass QHostInfo and seed the cache directly so unit
    // tests can exercise the LRU bound without depending on real DNS.
    // Not for production use — the resolve() path is what production
    // callers want.
    void primeCacheForTest(const QHostAddress &addr,
                           const QString      &name,
                           bool                negative = false);
    [[nodiscard]] int  cacheSizeForTest() const { return int(m_cache.size()); }
    [[nodiscard]] int  runningForTest() const { return int(m_pendingById.size()); }
    [[nodiscard]] int  queuedForTest() const { return int(m_queue.size()); }

protected:
    // Overridden in tests.
    virtual int  startLookup(const QHostAddress &addr);
    void         finishLookup(int id, const QString &name, bool failed);

private slots:
    void onLookupFinished(const class QHostInfo &info);

private:
    struct Entry {
        QString name;
        qint64  storedMs = 0;
        quint64 lastUse  = 0;   // m_useCounter when last asked for
        bool    negative = false;
    };

    void store(const QHostAddress &addr, const QString &name, bool negative);
    void startQueued();

    QHash<QHostAddress, Entry>   m_cache;
    quint64                      m_useCounter = 0;
    QHash<int, QHostAddress>     m_pendingById;  // running: lookupId -> addr
    QSet<int>                    m_unwanted;     // running, but cancelled
    QQueue<QHostAddress>         m_queue;        // waiting for a free slot
    QSet<QHostAddress>           m_pendingAddrs; // both of these
    QElapsedTimer                m_clock;
};
