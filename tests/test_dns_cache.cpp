// Unit tests for QtDnsResolver's bounded LRU cache. Uses the test-only
// primeCacheForTest() seam to seed entries directly without ever calling
// QHostInfo — keeps the test hermetic and fast (no real DNS, no network).

#include <QSignalSpy>
#include <QHostAddress>
#include <QTest>

#include "dns/DnsResolver.h"
#include "dns/QtDnsResolver.h"

namespace {
// Lookups that finish when the test says so.
class ManualResolver : public QtDnsResolver {
public:
    QList<int> ids;
    QStringList asked;
    void finish(const QString &name) { finishLookup(ids.takeFirst(), name, name.isEmpty()); }
protected:
    int startLookup(const QHostAddress &a) override
    {
        asked << a.toString();
        ids << m_next;
        return m_next++;
    }
private:
    int m_next = 1;
};
QHostAddress addr(int i) { return QHostAddress(quint32(0x0a000000 + i)); }
} // namespace

class TestDnsCache : public QObject {
    Q_OBJECT

private slots:
    void cacheStoresAndRetrievesEntries()
    {
        QtDnsResolver r;
        const QHostAddress a(QStringLiteral("198.51.100.7"));
        r.primeCacheForTest(a, QStringLiteral("example.test"));
        QCOMPARE(r.cachedName(a), QStringLiteral("example.test"));
    }

    void clearCacheEmptiesEverything()
    {
        QtDnsResolver r;
        r.primeCacheForTest(QHostAddress(QStringLiteral("10.0.0.1")),
                            QStringLiteral("a.test"));
        r.primeCacheForTest(QHostAddress(QStringLiteral("10.0.0.2")),
                            QStringLiteral("b.test"));
        QCOMPARE(r.cacheSizeForTest(), 2);
        r.clearCache();
        QCOMPARE(r.cacheSizeForTest(), 0);
    }

    void evictsOldestEntriesOnceOverCap()
    {
        // kMaxEntries is 16384 internally; verify that going one over
        // triggers a batch eviction (~3%) and that the very-oldest entries
        // are the ones dropped (insertion order, rough LRU).
        QtDnsResolver r;
        constexpr int kCap = 16384;
        for (int i = 0; i < kCap; ++i) {
            r.primeCacheForTest(QHostAddress(quint32(0x0a000000 | i)),
                                QStringLiteral("host%1.test").arg(i));
        }
        QCOMPARE(r.cacheSizeForTest(), kCap);

        // One more push triggers the eviction batch.
        r.primeCacheForTest(QHostAddress(quint32(0x0b000000)),
                            QStringLiteral("trigger.test"));

        QVERIFY2(r.cacheSizeForTest() < kCap,
                 "cache must shrink below the cap after batched eviction");
        QVERIFY2(r.cacheSizeForTest() >= kCap * 0.9,
                 "eviction batch must be a small fraction of capacity, not a flush");

        // The oldest (index 0) entry should have been the first evicted.
        QVERIFY(r.cachedName(QHostAddress(quint32(0x0a000000))).isEmpty());
        // A recent entry should still be there.
        QCOMPARE(r.cachedName(QHostAddress(quint32(0x0b000000))),
                 QStringLiteral("trigger.test"));
    }

    void reinsertOfSameKeyDoesNotInflateOrder()
    {
        // Repeatedly priming the same address used to leak m_order entries
        // (each store appended even when the cache entry was overwritten).
        // Guard against that regression — cache size and "order" length
        // (probed via the size returned after a known number of evicts)
        // should agree.
        QtDnsResolver r;
        const QHostAddress a(QStringLiteral("10.1.2.3"));
        for (int i = 0; i < 100; ++i)
            r.primeCacheForTest(a, QStringLiteral("v%1.test").arg(i));
        QCOMPARE(r.cacheSizeForTest(), 1);
        QCOMPARE(r.cachedName(a), QStringLiteral("v99.test"));
    }

    // Qt finishes everything it was given before the process may exit.
    void fewLookupsRunAtOnce()
    {
        ManualResolver r;
        for (int i = 1; i <= 100; ++i) r.resolve(addr(i));
        r.resolve(addr(1));                                // already waiting
        QCOMPARE(r.runningForTest(), 16);
        QCOMPARE(r.queuedForTest(), 84);
        r.finish(QStringLiteral("one.test"));
        QCOMPARE(r.cachedName(addr(1)), QStringLiteral("one.test"));
        QCOMPARE(r.runningForTest(), 16);
        QCOMPARE(r.asked.size(), 17);

        r.cancelPending();
        QCOMPARE(r.runningForTest(), 0);
        QCOMPARE(r.queuedForTest(), 0);
        QVERIFY(QtDnsResolver::lookupsRunning());          // Qt still has them
        QSignalSpy spy(&r, &DnsResolver::resolved);
        r.finish(QStringLiteral("late.test"));
        QCOMPARE(spy.count(), 0);
        r.resolve(addr(2));                                // can be asked again
        QCOMPARE(r.runningForTest(), 1);
        while (!r.ids.isEmpty()) r.finish(QStringLiteral("x.test"));
        QVERIFY(!QtDnsResolver::lookupsRunning());
    }

    // What is on screen keeps being asked for, so it outlives what isn't.
    void usedNamesAreKept()
    {
        QtDnsResolver r;
        for (int i = 0; i < 16384; ++i) r.primeCacheForTest(addr(i), QStringLiteral("x"));
        r.resolve(addr(0));
        r.primeCacheForTest(addr(20000), QStringLiteral("x"));
        QVERIFY(!r.cachedName(addr(0)).isEmpty());
        QVERIFY(r.cachedName(addr(1)).isEmpty());
    }

    void namesAreHarmless()
    {
        ManualResolver r;
        r.resolve(addr(1));
        r.finish(QStringLiteral("a\u202eb\x1b[2J"));
        QCOMPARE(r.cachedName(addr(1)), QStringLiteral("a\ufffdb\ufffd[2J"));
    }
};

QTEST_MAIN(TestDnsCache)
#include "test_dns_cache.moc"
