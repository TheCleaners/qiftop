// check_qiftop against an agent made up here.

#include <QDBusConnection>
#include <QDBusMessage>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTest>
#include <QTimer>

#include "dbus/Types.h"

using qiftop::dbus::ConnectionDto;
using qiftop::dbus::ConnectionDtoList;

class Connections : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.qiftop.NetworkAgent1.Connections")
    Q_PROPERTY(bool AccountingEnabled READ accounting)
public:
    bool m_accounting = true;
    [[nodiscard]] bool accounting() const { return m_accounting; }
public slots:
    void SetDesiredIntervalMs(uint) {}
    qiftop::dbus::ConnectionDtoList GetConnections() { return {}; }
};

class TestCheckQiftop : public QObject {
    Q_OBJECT

    static constexpr auto kPath = "/org/qiftop/NetworkAgent1/Connections";
    static constexpr auto kName = "org.qiftop.NetworkAgent1";

    Connections m_service;
    QTimer      m_ticks;
    quint64     m_n = 0;

    static ConnectionDto udp(quint16 port, quint32 pid, const char *comm, quint64 rx)
    {
        ConnectionDto c;
        c.proto = 17;
        c.localFamily = c.remoteFamily = 4;
        c.localAddress  = QStringLiteral("192.0.2.1");
        c.localPort     = port;
        c.remoteAddress = QStringLiteral("192.0.2.53");
        c.remotePort    = 53;
        c.rxBytes   = rx;
        c.direction = 1;
        c.pid  = pid;
        c.comm = QString::fromLatin1(comm);
        return c;
    }

    // Exit status, and the first line in `out`.
    int check(const QStringList &args, QString *out)
    {
        QProcess p;
        p.start(QStringLiteral(CHECK_QIFTOP_BINARY),
                QStringList{QStringLiteral("--session"), QStringLiteral("--interval-ms"),
                            QStringLiteral("100")} + args);
        if (!QTest::qWaitFor([&] { return p.state() == QProcess::NotRunning; }, 15'000))
            return -1;
        *out = QString::fromUtf8(p.readAllStandardOutput());
        return p.exitCode();
    }

private slots:
    void initTestCase()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("dbus-daemon")).isEmpty()
            || !QDBusConnection::sessionBus().isConnected())
            QSKIP("needs a session bus");
        qiftop::dbus::registerTypes();
        auto bus = QDBusConnection::sessionBus();
        QVERIFY(bus.registerObject(QString::fromLatin1(kPath), &m_service,
                                   QDBusConnection::ExportAllContents));
        QVERIFY(bus.registerService(QString::fromLatin1(kName)));
        connect(&m_ticks, &QTimer::timeout, this, [this] {
            ++m_n;
            auto msg = QDBusMessage::createSignal(
                QString::fromLatin1(kPath),
                QStringLiteral("org.qiftop.NetworkAgent1.Connections"),
                QStringLiteral("ConnectionsChanged"));
            // 4 MB/s and 2 MB/s, to the same peer; and 1 MB/s from a new port
            // each time, never listed twice.
            msg << qulonglong(m_n * 100)
                << QVariant::fromValue(ConnectionDtoList{
                       udp(40000, 10, "dig", m_n * 400'000),
                       udp(51820, 20, "other", m_n * 200'000),
                       udp(quint16(1024 + m_n), 30, "stub", 100'000)});
            QDBusConnection::sessionBus().send(msg);
        });
        m_ticks.start(100);
    }

    void udpFlowsOfOnePeerAreSeparate_data()
    {
        QTest::addColumn<QString>("filter");
        QTest::addColumn<double>("rate");
        QTest::newRow("process")       << "comm=other"  << 2e6;
        QTest::newRow("other process") << "comm=dig"    << 4e6;
        QTest::newRow("local port")    << "sport=51820" << 2e6;
        QTest::newRow("both")          << "dport=53"    << 7e6;
        QTest::newRow("short flows")   << "comm=stub"   << 1e6;
    }
    void udpFlowsOfOnePeerAreSeparate()
    {
        QFETCH(const QString, filter);
        QFETCH(const double, rate);
        QString out;
        QCOMPARE(check({QStringLiteral("--filter"), filter, QStringLiteral("--warning"),
                        QStringLiteral("1"), QStringLiteral("--critical"), QStringLiteral("2")}, &out), 2);
        const auto m = QRegularExpression(QStringLiteral("total_rate=([0-9.]+)B/s")).match(out);
        QVERIFY2(m.hasMatch(), qPrintable(out));
        QVERIFY2(qAbs(m.captured(1).toDouble() - rate) < rate * 0.05, qPrintable(out));
    }

    void unknownHasNoValue()
    {
        const QStringList limits{QStringLiteral("--warning"), QStringLiteral("1"),
                                 QStringLiteral("--critical"), QStringLiteral("2")};
        QString out;
        QCOMPARE(check(limits + QStringList{QStringLiteral("--filter"), QStringLiteral("nope=")}, &out), 3);
        QVERIFY2(!out.contains(QLatin1Char('|')), qPrintable(out));

        m_service.m_accounting = false;
        QCOMPARE(check(limits, &out), 3);
        QVERIFY2(out.contains(QStringLiteral("not counted")), qPrintable(out));
        QVERIFY2(!out.contains(QLatin1Char('|')), qPrintable(out));
        m_service.m_accounting = true;
    }
};

QTEST_GUILESS_MAIN(TestCheckQiftop)
#include "test_check_qiftop.moc"
