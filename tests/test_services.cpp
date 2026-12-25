#include <QSignalSpy>
#include <QTest>

#include <optional>

#include "agent/ConnectionsService.h"
#include "agent/FreshReply.h"
#include "agent/InterfacesService.h"
#include "agent/AttributionHintManager.h"
#include "backend/DeepAttributionWorker.h"
#include "backend/PlatformInfo.h"
#include "backend/ProcessResolver.h"
#include "dbus/Types.h"
#include "fakes/FakeMonitors.h"

using qiftop::backend::ContainerInfo;
using qiftop::backend::DeepAttributionRequest;
using qiftop::backend::DeepAttributionUpdate;
using qiftop::backend::ProcessInfo;
using qiftop::backend::ProcessResolver;

namespace {

class FakeResolver final : public ProcessResolver {
public:
    bool initialize() override { return true; }
    QStringList capabilities() const override { return {}; }

    void setTuning(const qiftop::backend::ResolverTuning &t) override
    {
        lastTuning = t;
        ++tuningApplied;
    }

    qint32 resolvePid(const Connection &flow) override
    {
        inspectedPorts << flow.local.port;
        return m_pidByLocalPort.value(flow.local.port, 0);
    }

    std::optional<ProcessInfo> enrichPid(qint32 pid) override
    {
        ++enrichCalls[pid];
        if (auto it = m_processByPid.constFind(pid); it != m_processByPid.constEnd())
            return it.value();
        return std::nullopt;
    }

    std::optional<ContainerInfo> resolveContainerForPid(qint32 pid) override
    {
        ++containerCalls[pid];
        if (auto it = m_containerByPid.constFind(pid); it != m_containerByPid.constEnd())
            return it.value();
        return std::nullopt;
    }

    QList<ContainerInfo> resolveContainerChainForPid(qint32 pid) override
    {
        ++chainCalls[pid];
        return m_chainByPid.value(pid);
    }

    void mapPortToProcess(quint16 port, ProcessInfo process)
    {
        m_pidByLocalPort.insert(port, process.pid);
        m_processByPid.insert(process.pid, std::move(process));
    }

    void mapContainer(qint32 pid, ContainerInfo container)
    {
        m_containerByPid.insert(pid, std::move(container));
    }

    void mapChain(qint32 pid, QList<ContainerInfo> chain)
    {
        m_chainByPid.insert(pid, std::move(chain));
    }

    QList<quint16> inspectedPorts;
    QHash<qint32, int> enrichCalls;
    QHash<qint32, int> containerCalls;
    QHash<qint32, int> chainCalls;
    qiftop::backend::ResolverTuning lastTuning;
    int tuningApplied = 0;
    bool active = true;
    void setActive(bool on) override { active = on; }

private:
    QHash<quint16, qint32> m_pidByLocalPort;
    QHash<qint32, ProcessInfo> m_processByPid;
    QHash<qint32, ContainerInfo> m_containerByPid;
    QHash<qint32, QList<ContainerInfo>> m_chainByPid;
};

Connection makeFlow(quint16 localPort, quint64 bytes)
{
    Connection c;
    c.proto = L4Proto::Tcp;
    c.iface = QStringLiteral("eth0");
    c.ifIndex = 7;
    c.local.address = QHostAddress(QStringLiteral("10.0.0.10"));
    c.local.port = localPort;
    c.remote.address = QHostAddress(QStringLiteral("198.51.100.20"));
    c.remote.port = 443;
    c.rxBytes = bytes;
    return c;
}

// A flow whose local end is loopback, so attributionReason classifies it as
// NoLocalSocket (a genuine weak miss) rather than Forwarded — which is what
// makes ConnectionsService enqueue it for the deep pass.
Connection makeWeakLocalFlow(quint16 localPort, quint64 bytes)
{
    Connection c = makeFlow(localPort, bytes);
    c.local.address  = QHostAddress(QStringLiteral("127.0.0.1"));
    c.remote.address = QHostAddress(QStringLiteral("203.0.113.7"));
    return c;
}

// Records what the service enqueues (with the real post-direction keys) and
// lets the test stream refinements back through the production signal path.
class FakeDeepWorker final : public qiftop::backend::DeepAttributionWorker {
public:
    void enqueue(const QList<DeepAttributionRequest> &reqs) override
    {
        if (!m_active)
            return;
        enqueued += reqs;
    }
    void setActive(bool active) override
    {
        m_active = active;
        if (!active)
            enqueued.clear();
    }
    void clear() override { enqueued.clear(); }

    void emitRefined(const QList<DeepAttributionUpdate> &u) { emit refined(u); }
    [[nodiscard]] bool active() const { return m_active; }

    QList<DeepAttributionRequest> enqueued;

private:
    bool m_active = true;
};

} // namespace

class TestServices : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        qRegisterMetaType<InterfaceStats>();
        qRegisterMetaType<QList<InterfaceStats>>();
        qRegisterMetaType<Connection>();
        qRegisterMetaType<QList<Connection>>();
        qRegisterMetaType<qiftop::dbus::InterfaceStatsDtoList>();
        qRegisterMetaType<qiftop::dbus::ConnectionDtoList>();
        qiftop::dbus::registerTypes();
    }

    void interfacesServiceCachesAndSignalsFakeSnapshot()
    {
        qiftop::tests::FakeNetworkMonitor monitor;
        qiftop::agent::InterfacesService service(&monitor);
        QSignalSpy changed(&service, &qiftop::agent::InterfacesService::StatsChanged);
        QVERIFY(changed.isValid());

        auto eth0 = qiftop::tests::mkIface("eth0", 2, 100, 200);
        eth0.addresses = {QStringLiteral("192.0.2.10/24")};
        eth0.mtu = 1500;
        eth0.rxPackets = 3;
        eth0.txPackets = 4;
        eth0.rxErrors = 5;
        eth0.txDropped = 6;

        auto lo = qiftop::tests::mkIface("lo", 1, 7, 8);
        lo.type = QStringLiteral("loopback");
        lo.isLoopback = true;

        monitor.emitSnapshot({eth0, lo});

        QCOMPARE(changed.size(), 1);
        const auto signalled = changed.takeFirst().at(1)
            .value<qiftop::dbus::InterfaceStatsDtoList>();
        QCOMPARE(signalled.size(), 2);
        QCOMPARE(signalled[0].name, QStringLiteral("eth0"));
        QCOMPARE(signalled[0].ifIndex, quint32(2));
        QCOMPARE(signalled[0].addresses, QStringList{QStringLiteral("192.0.2.10/24")});
        QCOMPARE(signalled[0].rxErrors, quint64(5));
        QCOMPARE(signalled[0].txDropped, quint64(6));
        QVERIFY(signalled[1].isLoopback);

        const auto cached = service.GetInterfaces();
        QCOMPARE(cached.size(), 2);
        QCOMPARE(cached[0].name, QStringLiteral("eth0"));
        QCOMPARE(cached[1].name, QStringLiteral("lo"));
    }

    // Clients clear their rates when told of a pause; a poll that was still
    // running must not bring them back.
    void snapshotArrivingAfterPauseIsNotSent()
    {
        qiftop::tests::FakeNetworkMonitor monitor;
        qiftop::agent::InterfacesService service(&monitor);
        QSignalSpy changed(&service, &qiftop::agent::InterfacesService::StatsChanged);
        qiftop::tests::FakeConnectionMonitor flows;
        qiftop::agent::IdleManager idle(&monitor, &flows, {});
        service.setIdleManager(&idle);
        emit idle.cadenceChanged(0);
        monitor.emitSnapshot({qiftop::tests::mkIface("eth0", 2, 100, 200)});
        QCOMPARE(changed.size(), 0);
        emit idle.cadenceChanged(1000);
        monitor.emitSnapshot({qiftop::tests::mkIface("eth0", 2, 100, 200)});
        QCOMPARE(changed.size(), 1);
    }

    void snapshotArrivingAfterPauseIsNotFresh()
    {
        qiftop::agent::FreshReply reply([] { return QVariant(); }, nullptr);
        QVERIFY(!reply.isFresh());
        reply.setPaused(false);
        reply.setFresh();
        QVERIFY(reply.isFresh());
        reply.setPaused(true);
        QVERIFY(!reply.isFresh());
        reply.setFresh();            // a poll that was still running
        QVERIFY(!reply.isFresh());
        reply.setPaused(false);
        QVERIFY(!reply.isFresh());   // until the next poll delivers
        reply.setFresh();
        QVERIFY(reply.isFresh());
    }

    void connectionsServiceCapsAndEnrichesFakeSnapshot()
    {
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        QSignalSpy changed(&service, &qiftop::agent::ConnectionsService::ConnectionsChanged);
        QVERIFY(changed.isValid());

        const auto [ephLow, ephHigh] = qiftop::platform::ephemeralPortRange();
        Q_UNUSED(ephHigh);

        QList<quint16> generatedPorts;
        generatedPorts.reserve(4098);
        for (int candidate = 10000; generatedPorts.size() < 4098; ++candidate) {
            const auto port = static_cast<quint16>(candidate);
            if (port == ephLow)
                continue;
            generatedPorts << port;
        }
        const quint16 attributedPort = generatedPorts.back();

        FakeResolver resolver;
        ProcessInfo proc;
        proc.pid = 4242;
        proc.uid = 1000;
        proc.comm = QStringLiteral("curl");
        resolver.mapPortToProcess(attributedPort, proc);
        resolver.mapContainer(proc.pid, ContainerInfo{QStringLiteral("docker"),
                                                      QStringLiteral("abcdef123456"),
                                                      QStringLiteral("web")});
        resolver.mapChain(proc.pid,
                          {ContainerInfo{QStringLiteral("systemd"), QStringLiteral("unit:qiftop.service"), {}},
                           ContainerInfo{QStringLiteral("docker"), QStringLiteral("abcdef123456"), QStringLiteral("web")}});
        service.setProcessResolver(&resolver, true);

        QList<Connection> flows;
        flows.reserve(4098);
        for (int i = 0; i < generatedPorts.size(); ++i)
            flows << makeFlow(generatedPorts[i], static_cast<quint64>(i));

        auto directional = makeFlow(ephLow, 10'000);
        directional.remote.port = 80;
        flows << directional;

        monitor.emitSnapshot(flows);

        QCOMPARE(changed.size(), 1);
        const auto signalled = changed.takeFirst().at(1)
            .value<qiftop::dbus::ConnectionDtoList>();
        QCOMPARE(signalled.size(), 4096);
        QCOMPARE(service.GetConnections().size(), 4096);

        QSet<quint16> keptPorts;
        keptPorts.reserve(signalled.size());
        const qiftop::dbus::ConnectionDto *attributed = nullptr;
        const qiftop::dbus::ConnectionDto *directionalDto = nullptr;
        for (const auto &dto : signalled) {
            keptPorts.insert(dto.localPort);
            if (dto.localPort == attributedPort)
                attributed = &dto;
            if (dto.localPort == ephLow)
                directionalDto = &dto;
        }

        QVERIFY(!keptPorts.contains(generatedPorts[0]));
        QVERIFY(!keptPorts.contains(generatedPorts[1]));
        QVERIFY(keptPorts.contains(attributedPort));
        QVERIFY(keptPorts.contains(ephLow));
        QVERIFY(!resolver.inspectedPorts.contains(generatedPorts[0]));
        QVERIFY(!resolver.inspectedPorts.contains(generatedPorts[1]));

        QVERIFY(attributed != nullptr);
        QCOMPARE(attributed->pid, quint32(4242));
        QCOMPARE(attributed->uid, quint32(1000));
        QCOMPARE(attributed->comm, QStringLiteral("curl"));
        QCOMPARE(attributed->containerRuntime, QStringLiteral("docker"));
        QCOMPARE(attributed->containerId, QStringLiteral("abcdef123456"));
        QCOMPARE(attributed->containerName, QStringLiteral("web"));
        QCOMPARE(attributed->containerChain.size(), 2);
        QCOMPARE(resolver.enrichCalls.value(proc.pid), 1);
        QCOMPARE(resolver.containerCalls.value(proc.pid), 1);
        QCOMPARE(resolver.chainCalls.value(proc.pid), 1);

        QVERIFY(directionalDto != nullptr);
        QCOMPARE(directionalDto->direction, quint8(Direction::Outbound));
    }

    void interfacesServiceAdvertisesVersion07AndEagernessToken()
    {
        qiftop::tests::FakeNetworkMonitor monitor;
        qiftop::agent::InterfacesService service(&monitor);
        QCOMPARE(service.version(), QStringLiteral("0.8"));
        const auto caps = service.capabilities();
        QVERIFY2(caps.contains(QStringLiteral("attribution-eagerness-hints")),
                 qPrintable(caps.join(QStringLiteral(", "))));
        // attribution-async-refinement is gated on a deep worker being wired:
        // absent by default, present once advertised.
        QVERIFY(!caps.contains(QStringLiteral("attribution-async-refinement")));
        service.setAsyncRefinement(true);
        QVERIFY(service.capabilities().contains(
            QStringLiteral("attribution-async-refinement")));
        // Pre-existing tokens must still be present (append-only contract).
        QVERIFY(caps.contains(QStringLiteral("cadence-hints")));
        QVERIFY(caps.contains(QStringLiteral("on-demand-process-details")));
    }

    // A client that starts after the denial must learn of it too.
    void permissionDeniedIsRepeatedUntilOver()
    {
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        QSignalSpy denied(&service, &qiftop::agent::ConnectionsService::PermissionDenied);
        emit monitor.permissionDenied(QStringLiteral("no"));
        QCOMPARE(denied.count(), 1);
        (void)service.GetConnections();
        QCOMPARE(denied.count(), 2);
        QCOMPARE(denied.last().at(0).toString(), QStringLiteral("no"));

        Connection c;
        c.proto = L4Proto::Tcp;
        emit monitor.connectionsUpdated({c}, 1);
        (void)service.GetConnections();
        QCOMPARE(denied.count(), 2);
    }

    void attributionEagernessSurfaceMirrorsHintManager()
    {
        using Eagerness = qiftop::backend::AttributionEagerness;

        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);

        FakeResolver resolver;
        service.setProcessResolver(&resolver, false);

        // Config default balanced. Property reflects it before any hint.
        qiftop::agent::AttributionHintManager mgr(Eagerness::Balanced, 10'000);
        service.setAttributionHintManager(&mgr);
        QCOMPARE(service.attributionEagerness(), QStringLiteral("balanced"));

        QSignalSpy spy(&service,
                       &qiftop::agent::ConnectionsService::AttributionEagernessChanged);
        QVERIFY(spy.isValid());

        // An accepted hint (simulating a DBus caller) flips the effective
        // mode: the service must mirror it on the property, fire the signal,
        // and re-tune the wired resolver to the matching preset.
        QVERIFY(mgr.setHint(QStringLiteral(":1.99"), Eagerness::Eager));
        QCOMPARE(service.attributionEagerness(), QStringLiteral("eager"));
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.takeFirst().at(0).toString(), QStringLiteral("eager"));
        QCOMPARE(resolver.tuningApplied, 1);
        QCOMPARE(resolver.lastTuning, qiftop::backend::eagerResolverTuning());

        // Off stops the resolver's background work and nobody asks it anything
        // any more; it is never torn down.
        resolver.mapPortToProcess(50000, {.pid = 5, .comm = QStringLiteral("x")});
        monitor.emitSnapshot({makeFlow(50000, 1)});
        QCOMPARE(service.GetConnections().front().pid, quint32(5));
        QVERIFY(mgr.setHint(QStringLiteral(":1.99"), Eagerness::Off));
        QCOMPARE(service.attributionEagerness(), QStringLiteral("off"));
        QVERIFY(!resolver.active);
        monitor.emitSnapshot({makeFlow(50000, 1)});
        QCOMPARE(service.GetConnections().front().pid, quint32(0));

        // The method itself always returns the current effective mode. An
        // in-process call has no bus sender, so it records nothing — but the
        // return value still reports the live effective mode, and an
        // unrecognised token is ignored (no extra signal, mode unchanged).
        const int before = resolver.tuningApplied;
        QCOMPARE(service.SetDesiredAttributionEagerness(QStringLiteral("garbage")),
                 QStringLiteral("off"));
        QCOMPARE(resolver.tuningApplied, before);
    }

    // The admin's explicit intervals outrank the preset a client switches to.
    void refreshOverridesSurviveEagernessChange()
    {
        using Eagerness = qiftop::backend::AttributionEagerness;
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        FakeResolver resolver;
        service.setProcessResolver(&resolver, false);
        service.setRefreshOverrides(3000, 60'000);
        qiftop::agent::AttributionHintManager mgr(Eagerness::Balanced, 10'000);
        service.setAttributionHintManager(&mgr);
        QVERIFY(mgr.setHint(QStringLiteral(":1.1"), Eagerness::Eager));
        QCOMPARE(resolver.lastTuning.cacheRefreshMs, 3000);
        QCOMPARE(resolver.lastTuning.netnsRefreshMs, 60'000);
    }

    // A flow nobody owns gets one round of retries, not one per snapshot.
    void weakFlowIsEnqueuedOnce()
    {
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        FakeDeepWorker worker;
        service.setDeepWorker(&worker);
        for (int i = 0; i < 3; ++i)
            monitor.emitSnapshot({makeWeakLocalFlow(40000, 500)});
        QCOMPARE(worker.enqueued.size(), 1);
        monitor.emitSnapshot({});                              // gone...
        monitor.emitSnapshot({makeWeakLocalFlow(40000, 500)}); // ...and new
        QCOMPARE(worker.enqueued.size(), 2);
    }

    void deepWorkerEnqueuesWeakFlowsAndPatchesOnRefine()
    {
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        FakeDeepWorker worker;
        service.setDeepWorker(&worker);

        QSignalSpy attrChanged(
            &service, &qiftop::agent::ConnectionsService::AttributionChanged);
        QVERIFY(attrChanged.isValid());

        // One weak (NoLocalSocket) flow + one ordinary outbound flow. No
        // resolver is wired, so both are unattributed on the cheap pass; the
        // weak loopback flow is the one that should be enqueued.
        monitor.emitSnapshot({makeWeakLocalFlow(40000, 500)});

        QCOMPARE(worker.enqueued.size(), 1);
        const DeepAttributionRequest req = worker.enqueued.front();
        QVERIFY(!req.flow.process.valid());

        // The deep worker resolves it later and streams a refinement using the
        // exact post-direction key the service handed it.
        ProcessInfo proc;
        proc.pid  = 999;
        proc.uid  = 1000;
        proc.comm = QStringLiteral("wget");
        DeepAttributionUpdate u;
        u.key     = req.key;
        u.process = proc;
        u.reason  = AttributionReason::Resolved;
        worker.emitRefined({u});

        // AttributionChanged fires with exactly the patched row, carrying the
        // newly-resolved pid; m_last (GetConnections) is patched too.
        QCOMPARE(attrChanged.size(), 1);
        const auto patched = attrChanged.takeFirst().at(1)
            .value<qiftop::dbus::ConnectionDtoList>();
        QCOMPARE(patched.size(), 1);
        QCOMPARE(patched.front().pid, quint32(999));
        QCOMPARE(patched.front().comm, QStringLiteral("wget"));

        const auto current = service.GetConnections();
        QCOMPARE(current.size(), 1);
        QCOMPARE(current.front().pid, quint32(999));
    }

    void deepRefineDropsStaleAndUnknownKeys()
    {
        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        FakeDeepWorker worker;
        service.setDeepWorker(&worker);

        QSignalSpy attrChanged(
            &service, &qiftop::agent::ConnectionsService::AttributionChanged);

        monitor.emitSnapshot({makeWeakLocalFlow(40001, 500)});
        QCOMPARE(worker.enqueued.size(), 1);

        // A refinement for a key not present in the current snapshot must be
        // dropped silently (no AttributionChanged).
        ProcessInfo proc;
        proc.pid = 777;
        DeepAttributionUpdate bogus;
        bogus.key = qiftop::backend::keyOf(makeWeakLocalFlow(59999, 1));
        bogus.process = proc;
        bogus.reason  = AttributionReason::Resolved;
        worker.emitRefined({bogus});
        QCOMPARE(attrChanged.size(), 0);

        // An update that carries no NEW information (invalid process, empty
        // container) must not emit either.
        DeepAttributionUpdate empty;
        empty.key = worker.enqueued.front().key;
        worker.emitRefined({empty});
        QCOMPARE(attrChanged.size(), 0);
    }

    void deepWorkerSuppressedWhenEagernessOff()
    {
        using Eagerness = qiftop::backend::AttributionEagerness;

        qiftop::tests::FakeConnectionMonitor monitor;
        qiftop::agent::ConnectionsService service(&monitor);
        FakeDeepWorker worker;
        service.setDeepWorker(&worker);

        qiftop::agent::AttributionHintManager mgr(Eagerness::Balanced, 10'000);
        service.setAttributionHintManager(&mgr);

        // A runtime 'off' hint quiesces the deep worker (active=false), so a
        // subsequent snapshot enqueues nothing.
        QVERIFY(mgr.setHint(QStringLiteral(":1.42"), Eagerness::Off));
        QVERIFY(!worker.active());

        monitor.emitSnapshot({makeWeakLocalFlow(40002, 500)});
        QCOMPARE(worker.enqueued.size(), 0);

        // Re-raising to balanced re-activates it; now weak flows enqueue again.
        QVERIFY(mgr.setHint(QStringLiteral(":1.42"), Eagerness::Balanced));
        QVERIFY(worker.active());
        monitor.emitSnapshot({makeWeakLocalFlow(40002, 500)});
        QCOMPARE(worker.enqueued.size(), 1);
    }
};

QTEST_GUILESS_MAIN(TestServices)
#include "test_services.moc"
