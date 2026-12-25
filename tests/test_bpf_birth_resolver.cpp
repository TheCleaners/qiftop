// Unit tests for BpfBirthResolver — the birth-cache process resolver that sits
// first in the chain. No kernel / BPF: births are injected via onBirth(), and
// PID-reuse validation uses an injected starttime probe + clock.

#include <QTest>

#include "backend/BpfBirthResolver.h"
#include "backend/CompositeResolver.h"

using namespace qiftop::backend;

namespace {

Connection mkFlow(quint16 localPort, const char *remote = "1.1.1.1",
                  quint16 remotePort = 443, L4Proto p = L4Proto::Tcp)
{
    Connection c;
    c.proto          = p;
    c.local.address  = QHostAddress(QStringLiteral("10.0.0.1"));
    c.local.port     = localPort;
    c.remote.address = QHostAddress(QString::fromLatin1(remote));
    c.remote.port    = remotePort;
    return c;
}

BirthRecord mkRec(qint32 pid, const char *comm, quint64 startTime)
{
    BirthRecord r;
    r.pid = pid; r.uid = 1000; r.comm = QString::fromLatin1(comm);
    r.direction = Direction::Outbound; r.startTime = startTime;
    return r;
}

// A fall-through resolver that attributes a fixed pid by local port, so we can
// verify BpfBirthResolver yields to it on a cache miss.
class StubResolver final : public ProcessResolver {
public:
    QHash<quint16, qint32> pidByLocalPort;
    int resolvePidCalls = 0;
    bool initialize() override { return true; }
    QStringList capabilities() const override { return {QStringLiteral("process-attribution")}; }
    qint32 resolvePid(const Connection &f) override
    { ++resolvePidCalls; return pidByLocalPort.value(f.local.port, 0); }
    std::optional<ProcessInfo> enrichPid(qint32 pid) override
    { ProcessInfo p; p.pid = pid; p.comm = QStringLiteral("stub"); return p; }
    std::optional<ContainerInfo> resolveContainerForPid(qint32) override { return std::nullopt; }
};

} // namespace

class TestBpfBirthResolver : public QObject {
    Q_OBJECT

private slots:
    void inertUntilLoaded()
    {
        BpfBirthResolver r;
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        // Not loaded → contributes nothing.
        QVERIFY(!r.initialize());
        QVERIFY(r.capabilities().isEmpty());
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));

        r.setLoaded(true);
        QVERIFY(r.initialize());
        QVERIFY(r.capabilities().contains(QStringLiteral("birth-attribution")));
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
    }

    void resolvesCachedBirthAndEnrichesFromBirth()
    {
        // startTime probe agrees → pid served; comm/uid come from birth, no /proc.
        BpfBirthResolver r([](qint32){ return quint64(99); });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));

        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
        const auto pi = r.enrichPid(4242);
        QVERIFY(pi.has_value());
        QCOMPARE(pi->comm, QStringLiteral("curl"));
        QCOMPARE(pi->uid, quint32(1000));
    }

    void rejectsRecycledPidViaStarttime()
    {
        // Cached birth says starttime=99; the live pid now reports 12345 → the
        // kernel recycled the pid. Must NOT serve the stale attribution.
        BpfBirthResolver r([](qint32){ return quint64(12345); });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));

        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));
        // The pid is forgotten for good, but who opened the flow is still true.
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));
        QCOMPARE(r.resolveDirection(mkFlow(5000)), Direction::Outbound);
    }

    // enrichPid sits FIRST in the composite, so it needs the same PID-reuse
    // guard as resolvePid: once a DIFFERENT live process holds the pid, the
    // captured comm/uid must not be served (or the composite would show the
    // dead process's name on the new owner's flows, overriding sock_diag).
    void enrichRejectsRecycledPid()
    {
        quint64 live = 99;
        BpfBirthResolver r([&live](qint32){ return live; });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));

        QVERIFY(r.enrichPid(4242).has_value());           // same process alive
        live = 0;                                          // exited
        QCOMPARE(r.enrichPid(4242)->comm, QStringLiteral("curl"));
        live = 12345;                                      // pid recycled
        QVERIFY(!r.enrichPid(4242).has_value());
        live = 0;                                          // evicted for good
        QVERIFY(!r.enrichPid(4242).has_value());

        // In the production chain the next resolver then answers for the
        // new owner.
        auto birth = std::make_unique<BpfBirthResolver>([](qint32){ return quint64(12345); });
        birth->setLoaded(true);
        birth->onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        CompositeResolver chain;
        chain.add(std::move(birth));
        chain.add(std::make_unique<StubResolver>());
        QCOMPARE(chain.enrichPid(4242)->comm, QStringLiteral("stub"));
    }

    // exec() and dropping privileges change a process after it connected.
    void enrichFollowsALiveProcess()
    {
        quint64 live = 99;
        bool readable = true;
        BpfBirthResolver r([&live](qint32){ return live; });
        r.setStatusProbe([&](qint32, QString &comm, quint32 &uid) {
            if (!readable) return false;
            comm = QStringLiteral("sleep"); uid = 65534;
            return true;
        });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "bash", 99));

        readable = false;                                 // exits as we look
        QCOMPARE(r.enrichPid(4242)->comm, QStringLiteral("bash"));
        readable = true;
        QCOMPARE(r.enrichPid(4242)->comm, QStringLiteral("sleep"));
        QCOMPARE(r.enrichPid(4242)->uid, quint32(65534));
        live = 0; readable = false;                       // gone: last known
        QCOMPARE(r.enrichPid(4242)->comm, QStringLiteral("sleep"));
        QCOMPARE(r.enrichPid(4242)->uid, quint32(65534));
    }

    void goneShortLivedPidIsServed()
    {
        // Probe returns 0 (pid gone / unreadable). This is the PRIMARY hybrid
        // case: the short-lived process has exited by the time the conntrack
        // flow resolves, so /proc/<pid> is gone — but the captured (pid, comm)
        // is the historically-correct owner. Serve it (no live process holds
        // the pid, so there is nothing to be confused with).
        BpfBirthResolver r([](qint32){ return quint64(0); });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
    }

    void cacheMissReturnsZero()
    {
        BpfBirthResolver r([](qint32){ return quint64(99); });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        // Different flow → no birth → 0 (composite will fall through).
        QCOMPARE(r.resolvePid(mkFlow(6000)), qint32(0));
    }

    void ttlExpiryViaInjectedClock()
    {
        qint64 now = 1000;
        BpfBirthResolver r([](qint32){ return quint64(99); }, [&now]{ return now; });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));

        now = 1000 + BirthCache::kDefaultTtlMs - 1;
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242)); // within TTL
        now += BirthCache::kDefaultTtlMs + 1; // the hit above restarted the TTL
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));     // expired
    }

    void compositeAsksSocketTableFirstForTcp()
    {
        // The production chain shape: BpfBirthResolver first, a sock_diag-like
        // stub second. For TCP the socket table knows who holds the connection
        // now; the birth answers when it is no longer there.
        auto birth = std::make_unique<BpfBirthResolver>([](qint32){ return quint64(99); });
        birth->setLoaded(true);
        birth->onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "shortlived", 99));
        auto *birthRaw = birth.get();

        auto stub = std::make_unique<StubResolver>();
        stub->pidByLocalPort.insert(6000, 777);

        CompositeResolver chain;
        chain.add(std::move(birth));
        chain.add(std::move(stub));

        QCOMPARE(chain.resolvePid(mkFlow(5000)), qint32(4242)); // socket gone
        QCOMPARE(chain.resolvePid(mkFlow(6000)), qint32(777));  // no birth

        // Accepted by a listener (4242), handed to a child (777).
        birthRaw->onBirth(birthKeyOf(mkFlow(6000)), mkRec(4242, "sshd", 99));
        QCOMPARE(chain.resolvePid(mkFlow(6000)), qint32(777));

        // UDP: the birth has the exact peer, the socket table only a port.
        const auto udp = mkFlow(6000, "9.9.9.9", 53, L4Proto::Udp);
        birthRaw->onBirth(birthKeyOf(udp), mkRec(4242, "dig", 99));
        QCOMPARE(chain.resolvePid(udp), qint32(4242));

        // Capabilities are the union, including birth-attribution.
        QVERIFY(chain.capabilities().contains(QStringLiteral("birth-attribution")));
        QVERIFY(chain.capabilities().contains(QStringLiteral("process-attribution")));
    }

    // A flow that stays listed keeps its attribution past the TTL.
    void listedFlowOutlivesTtl()
    {
        qint64 now = 0;
        BpfBirthResolver r([](qint32){ return quint64(0); }, [&now]{ return now; });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        for (int i = 0; i < 10; ++i) {
            now += BirthCache::kDefaultTtlMs - 1;
            QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
        }
    }

    // Host 10.0.0.1 in namespace 1; a container in namespace 2.
    void birthsOnlyMatchFlowsOfTheirOwnNamespace()
    {
        BpfBirthResolver r([](qint32){ return quint64(0); });
        r.setHostScope(1, [](const QHostAddress &a) {
            return a.isLoopback() || a == QHostAddress(QStringLiteral("10.0.0.1"));
        });
        r.setLoaded(true);
        const auto born = [&](const BirthKey &key, qint32 pid, quint32 netns) {
            auto rec = mkRec(pid, "x", quint64(pid));
            rec.netns = netns;
            r.onBirth(key, rec);
        };
        const auto from = [](const char *local, quint16 port, L4Proto p = L4Proto::Udp) {
            auto f = mkFlow(port, "203.0.113.7", 3478, p);
            f.local.address = QHostAddress(QString::fromLatin1(local));
            return f;
        };

        // The host's own sendto(): not the owner of a LAN client's packets
        // that we forward from the same port to the same server.
        born(wildcardBirthKeyOf(from("10.0.0.1", 41641)), 100, 1);
        QCOMPARE(r.resolvePid(from("10.0.0.1", 41641)), qint32(100));
        QCOMPARE(r.resolvePid(from("192.168.1.50", 41641)), qint32(0));

        // A container's sendto(): not the owner of the host's flow. Both may
        // use the same port without making each other ambiguous.
        born(wildcardBirthKeyOf(from("172.17.0.2", 5000)), 200, 2);
        QCOMPARE(r.resolvePid(from("172.17.0.2", 5000)), qint32(200));
        QCOMPARE(r.resolvePid(from("10.0.0.1", 5000)), qint32(0));
        born(wildcardBirthKeyOf(from("172.17.0.2", 41641)), 201, 2);
        QCOMPARE(r.resolvePid(from("172.17.0.2", 41641)), qint32(201));
        QCOMPARE(r.resolvePid(from("10.0.0.1", 41641)), qint32(100));

        // Its loopback isn't ours, for the process or for the direction.
        for (const auto p : {L4Proto::Udp, L4Proto::Tcp}) {
            const auto lo = from("127.0.0.1", 6000, p);
            born(birthKeyOf(lo), 300, 2);
            QCOMPARE(r.resolvePid(lo), qint32(0));
            QCOMPARE(r.resolveDirection(lo), Direction::Unknown);
            born(birthKeyOf(lo), 301, 1);
            born(birthKeyOf(lo), 300, 2); // can't displace ours either
            QCOMPARE(r.resolvePid(lo), qint32(301));
        }

        // Bound to an address this host has lost since.
        born(birthKeyOf(from("10.9.9.9", 7000)), 400, 1);
        QCOMPARE(r.resolvePid(from("10.9.9.9", 7000)), qint32(400));
    }

    void unconnectedUdpMatchesByWildcard()
    {
        BpfBirthResolver r([](qint32){ return quint64(0); });
        r.setLoaded(true);
        const auto flow = mkFlow(40000, "203.0.113.7", 53, L4Proto::Udp);
        auto rec = mkRec(888, "dig", 99);
        rec.netns = 1;
        r.onBirth(wildcardBirthKeyOf(flow), rec);
        QCOMPARE(r.resolvePid(flow), qint32(888));
        QCOMPARE(r.resolvePid(mkFlow(40001, "203.0.113.7", 53, L4Proto::Udp)), qint32(0));

        // Same port reused in the same netns: the newer process owns it.
        auto newer = mkRec(889, "dig", 100);
        newer.netns = 1;
        r.onBirth(wildcardBirthKeyOf(flow), newer);
        QCOMPARE(r.resolvePid(flow), qint32(889));

        // Another netns claims the same key: can't tell them apart → nobody,
        // and it stays that way when either sends again.
        auto other = mkRec(900, "dig", 101);
        other.netns = 2;
        r.onBirth(wildcardBirthKeyOf(flow), other);
        QCOMPARE(r.resolvePid(flow), qint32(0));
        r.onBirth(wildcardBirthKeyOf(flow), other);
        QCOMPARE(r.resolvePid(flow), qint32(0));

        // An exact birth still wins.
        r.onBirth(birthKeyOf(flow), newer);
        QCOMPARE(r.resolvePid(flow), qint32(889));
    }

    void directionOnlyFromTcpBirths()
    {
        BpfBirthResolver r;
        auto in = mkRec(1, "sshd", 9);
        in.direction = Direction::Inbound;
        r.onBirth(birthKeyOf(mkFlow(5000)), in);
        QCOMPARE(r.resolveDirection(mkFlow(5000)), Direction::Unknown); // not loaded
        r.setLoaded(true);
        QCOMPARE(r.resolveDirection(mkFlow(5000)), Direction::Inbound);
        QCOMPARE(r.resolveDirection(mkFlow(5001)), Direction::Unknown);
        const auto udp = mkFlow(5000, "1.1.1.1", 443, L4Proto::Udp);
        r.onBirth(birthKeyOf(udp), mkRec(2, "quic", 9));
        QCOMPARE(r.resolveDirection(udp), Direction::Unknown);
    }

    void containerServedOnlyOnceProcessIsGone()
    {
        quint64 live = 99;
        BpfBirthResolver r([&live](qint32){ return live; });
        r.setLoaded(true);
        auto rec = mkRec(4242, "curl", 99);
        rec.containerChain = {{QStringLiteral("kubernetes"), QStringLiteral("pod"), {}},
                              {QStringLiteral("containerd"), QStringLiteral("cid"), {}}};
        r.onBirth(birthKeyOf(mkFlow(5000)), rec);
        QVERIFY(!r.resolveContainerForPid(4242));   // alive: CgroupClassifier's job
        live = 0;
        QCOMPARE(r.resolveContainerForPid(4242)->runtime, QStringLiteral("containerd"));
        QCOMPARE(r.resolveContainerChainForPid(4242).size(), 2);
        live = 12345;                                // recycled
        QVERIFY(!r.resolveContainerForPid(4242));
    }

    void udpBirthResolves()
    {
        BpfBirthResolver r([](qint32){ return quint64(99); });
        r.setLoaded(true);
        const auto udp = mkFlow(40000, "203.0.113.7", 53, L4Proto::Udp);
        r.onBirth(birthKeyOf(udp), mkRec(888, "resolver", 99));
        QCOMPARE(r.resolvePid(udp), qint32(888));
        // A TCP flow on the same tuple must NOT match the UDP birth.
        const auto tcp = mkFlow(40000, "203.0.113.7", 53, L4Proto::Tcp);
        QCOMPARE(r.resolvePid(tcp), qint32(0));
    }

    // Names are kept per pid. When the pid went to a second short-lived
    // process, a flow of the first must not get the second one's name.
    void goneThenReusedPidNamesNobody()
    {
        BpfBirthResolver r([](qint32) { return quint64(0); });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "first", 99));
        r.onBirth(birthKeyOf(mkFlow(5001)), mkRec(4242, "second", 100));
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));
        QCOMPARE(r.resolvePid(mkFlow(5001)), qint32(4242));
        QCOMPARE(r.enrichPid(4242)->comm, QStringLiteral("second"));
    }

    // Nothing asks for the listed flows' births while the agent is paused, so
    // they mustn't expire. One that no flow ever matched still does.
    void birthsSurviveAPause()
    {
        qint64 now = 1000;
        BpfBirthResolver r([](qint32) { return quint64(0); }, [&now] { return now; });
        r.setLoaded(true);
        r.onBirth(birthKeyOf(mkFlow(5000)), mkRec(4242, "curl", 99));
        r.onBirth(birthKeyOf(mkFlow(5001)), mkRec(4243, "wget", 99));
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
        r.setActive(false);
        now += 10 * BirthCache::kDefaultTtlMs;
        r.setActive(true);
        QCOMPARE(r.resolvePid(mkFlow(5001)), qint32(0));
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(4242));
        now += BirthCache::kDefaultTtlMs + 1;
        QCOMPARE(r.resolvePid(mkFlow(5000)), qint32(0));
    }
};

QTEST_APPLESS_MAIN(TestBpfBirthResolver)
#include "test_bpf_birth_resolver.moc"
