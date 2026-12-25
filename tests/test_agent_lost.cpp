// The DBus client against a real agent that hangs, resumes, exits and returns.

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QProcess>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>

#include <csignal>

#include "backend/dbus/DBusNetworkMonitor.h"
#include "dbus/Types.h"

using qiftop::backend::dbus_client::DBusNetworkMonitor;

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
