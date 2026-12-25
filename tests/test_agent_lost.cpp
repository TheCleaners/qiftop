// The DBus client against a real agent that hangs, resumes, exits and returns.

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <memory>

#include <csignal>

#include "backend/dbus/DBusConnectionMonitor.h"
#include "backend/dbus/DBusNetworkMonitor.h"
#include "dbus/Types.h"

using qiftop::backend::dbus_client::DBusConnectionMonitor;
using qiftop::backend::dbus_client::DBusNetworkMonitor;

class Interfaces : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.qiftop.NetworkAgent1.Interfaces")
public slots:
    void SetDesiredIntervalMs(uint) {}
    qiftop::dbus::InterfaceStatsDtoList GetInterfaces() { return {}; }
};

class Connections : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.qiftop.NetworkAgent1.Connections")
public slots:
    void SetDesiredIntervalMs(uint) {}
    qiftop::dbus::ConnectionDtoList GetConnections() { return {}; }
};

// Has the agent's name, and sends small snapshots or megabytes a second.
class FloodingAgent : public QThread {
public:
    std::atomic_bool up = false, flood = false;

    ~FloodingAgent() override
    {
        requestInterruption();
        wait();
    }

protected:
    void run() override
    {
        const auto name = QStringLiteral("flooding-agent");
        {
            auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, name);
            Interfaces service;
            const auto path = QStringLiteral("/org/qiftop/NetworkAgent1/Interfaces");
            bus.registerObject(path, &service, QDBusConnection::ExportAllSlots);
            Connections connections;
            const auto connPath = QStringLiteral("/org/qiftop/NetworkAgent1/Connections");
            bus.registerObject(connPath, &connections, QDBusConnection::ExportAllSlots);
            up = bus.registerService(QStringLiteral("org.qiftop.NetworkAgent1"));
            qiftop::dbus::InterfaceStatsDto small, big;
            small.name = QStringLiteral("eth0");
            big.name   = QString(1'000'000, QLatin1Char('x'));
            while (!isInterruptionRequested()) {
                auto msg = QDBusMessage::createSignal(
                    path, QStringLiteral("org.qiftop.NetworkAgent1.Interfaces"),
                    QStringLiteral("StatsChanged"));
                msg << qulonglong(1)
                    << QVariant::fromValue(qiftop::dbus::InterfaceStatsDtoList{flood ? big : small});
                bus.send(msg);
                auto conns = QDBusMessage::createSignal(
                    connPath, QStringLiteral("org.qiftop.NetworkAgent1.Connections"),
                    QStringLiteral("ConnectionsChanged"));
                conns << qulonglong(1) << QVariant::fromValue(qiftop::dbus::ConnectionDtoList{});
                bus.send(conns);
                QEventLoop loop;
                QTimer::singleShot(flood ? 10 : 100, &loop, &QEventLoop::quit);
                loop.exec();
            }
            bus.unregisterService(QStringLiteral("org.qiftop.NetworkAgent1"));
        }
        QDBusConnection::disconnectFromBus(name);
    }
};

class TestAgentLost : public QObject {
    Q_OBJECT

    QProcess m_agent;

    void startAgent()
    {
        m_agent.setProcessChannelMode(QProcess::ForwardedChannels);
        m_agent.start(QStringLiteral(QIFTOP_AGENT_BINARY), {QStringLiteral("--session")});
        QVERIFY(m_agent.waitForStarted());
        QTRY_VERIFY(QDBusConnection::sessionBus().interface()->isServiceRegistered(
            QStringLiteral("org.qiftop.NetworkAgent1")));
    }

private slots:
    void hungAndRestartedAgentIsNoticed()
    {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus");
        qiftop::dbus::registerTypes();
        startAgent();

        DBusNetworkMonitor mon(/*useSessionBus=*/true);
        QSignalSpy available(&mon, &NetworkMonitor::availableChanged);
        QSignalSpy stats(&mon, &NetworkMonitor::statsUpdated);
        mon.setDesiredIntervalMs(500);
        mon.start();
        QTRY_VERIFY(stats.count() >= 2);
        QVERIFY(available.isEmpty());

        // What every frontend does.
        QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, &mon, [&mon] { mon.setDesiredIntervalMs(500); });
        heartbeat.start(1000);

        const auto pid = static_cast<pid_t>(m_agent.processId());
        ::kill(pid, SIGSTOP);
        const bool noticed = QTest::qWaitFor([&] { return !available.isEmpty(); }, 9000);
        ::kill(pid, SIGCONT);
        QVERIFY(noticed);
        QCOMPARE(available.takeFirst().at(0).toBool(), false);
        QTRY_VERIFY(!available.isEmpty());
        QCOMPARE(available.takeFirst().at(0).toBool(), true);

        m_agent.terminate();
        QVERIFY(m_agent.waitForFinished());
        QTRY_VERIFY(!available.isEmpty());
        QCOMPARE(available.takeFirst().at(0).toBool(), false);
        startAgent();
        QTRY_VERIFY(!available.isEmpty());
        QCOMPARE(available.takeFirst().at(0).toBool(), true);
        stats.clear();
        QTRY_VERIFY(!stats.isEmpty());
        QVERIFY(available.isEmpty());
    }

    // A client that doesn't process messages for a while (stopped, blocked
    // terminal) while a busy agent keeps sending.
    void clientRecoversFromAStall()
    {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus");
        qiftop::dbus::registerTypes();
        FloodingAgent agent;
        agent.start();
        QTRY_VERIFY(agent.up);

        DBusNetworkMonitor mon(/*useSessionBus=*/true);
        QSignalSpy stats(&mon, &NetworkMonitor::statsUpdated);
        QSignalSpy available(&mon, &NetworkMonitor::availableChanged);
        mon.setDesiredIntervalMs(500);
        mon.start();
        QTRY_VERIFY(stats.count() >= 1);
        QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, &mon, [&mon] { mon.setDesiredIntervalMs(500); });
        heartbeat.start(1000);

        agent.flood = true;
        QThread::sleep(3);
        agent.flood = false;
        QTest::qWait(1000); // work through what did arrive
        stats.clear();
        QTRY_VERIFY_WITH_TIMEOUT(stats.count() >= 3, 15000);
        QVERIFY(available.isEmpty() || available.last().at(0).toBool());
    }

    // The bus is down for longer than it takes to notice. On a bus of our own.
    void clientRecoversFromABusRestart_data()
    {
        QTest::addColumn<bool>("connectionsOnly");
        QTest::newRow("interfaces") << false;
        QTest::newRow("connections") << true;
    }
    void clientRecoversFromABusRestart()
    {
        QFETCH(const bool, connectionsOnly);
        const QString daemon = QStandardPaths::findExecutable(QStringLiteral("dbus-daemon"));
        if (daemon.isEmpty())
            QSKIP("no dbus-daemon");
        qiftop::dbus::registerTypes();
        QTemporaryDir dir;
        const QString address = QStringLiteral("unix:path=") + dir.filePath(QStringLiteral("bus"));
        const QByteArray before = qgetenv("DBUS_SESSION_BUS_ADDRESS");
        const auto restore = qScopeGuard([&] { qputenv("DBUS_SESSION_BUS_ADDRESS", before); });
        qputenv("DBUS_SESSION_BUS_ADDRESS", address.toLocal8Bit());
        QProcess busProcess;
        const auto startBus = [&] {
            QFile::remove(dir.filePath(QStringLiteral("bus")));
            busProcess.start(daemon, {QStringLiteral("--session"), QStringLiteral("--nofork"),
                                      QStringLiteral("--address=") + address});
            QVERIFY(busProcess.waitForStarted());
            QTRY_VERIFY(QFile::exists(dir.filePath(QStringLiteral("bus"))));
        };
        startBus();
        auto agent = std::make_unique<FloodingAgent>();
        agent->start();
        QTRY_VERIFY(agent->up);

        DBusNetworkMonitor    net(/*useSessionBus=*/true);
        DBusConnectionMonitor conn(/*useSessionBus=*/true);
        const auto stats = connectionsOnly
            ? std::make_unique<QSignalSpy>(&conn, &ConnectionMonitor::connectionsUpdated)
            : std::make_unique<QSignalSpy>(&net, &NetworkMonitor::statsUpdated);
        QSignalSpy available(&net, &NetworkMonitor::availableChanged);
        const auto hint = [&] {
            if (connectionsOnly) conn.setDesiredIntervalMs(500);
            else                 net.setDesiredIntervalMs(500);
        };
        hint();
        if (connectionsOnly) conn.start();
        else                 net.start();
        QTRY_VERIFY(stats->count() >= 2);
        QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, this, hint);
        heartbeat.start(500);

        agent.reset();
        busProcess.kill();
        QVERIFY(busProcess.waitForFinished());
        QTest::qWait(3000);
        if (!connectionsOnly) {
            QVERIFY(!available.isEmpty());
            QCOMPARE(available.last().at(0).toBool(), false);
        }

        startBus();
        agent = std::make_unique<FloodingAgent>();
        agent->start();
        QTRY_VERIFY(agent->up);
        stats->clear();
        QTRY_VERIFY_WITH_TIMEOUT(stats->count() >= 3, 8000);
        QVERIFY(connectionsOnly || available.last().at(0).toBool());
        agent.reset();
        busProcess.kill();
        busProcess.waitForFinished();
    }

    void cleanup()
    {
        if (m_agent.state() == QProcess::NotRunning)
            return;
        m_agent.terminate();
        if (!m_agent.waitForFinished(3000))
            m_agent.kill();
        m_agent.waitForFinished(1000);
    }
};

QTEST_GUILESS_MAIN(TestAgentLost)
#include "test_agent_lost.moc"
