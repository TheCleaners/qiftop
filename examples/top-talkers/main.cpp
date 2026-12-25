// qiftop-top — a headless "iftop -t"-style top-talkers printer.
//
// Every interval, prints the top-N flows by current total rate, sorted, using
// libqiftop's aggregator + IEC rate formatter. A tiny demonstration that the
// library is enough to build a text UI with no Widgets and no kernel access.
//
//   qiftop-top --top 15 --interval-ms 2000
//
// Flags:
//   --session       SESSION bus (dev) instead of system
//   --top <n>       rows to show (default 10)
//   --interval-ms   refresh cadence (default 2000)

#include <qiftop/aggregate/ConnectionAggregator.h>
#include <qiftop/backend/Connection.h>
#include <qiftop/backend/dbus/DBusConnectionMonitor.h>
#include <qiftop/dbus/Types.h>
#include <qiftop/util/Printable.h>
#include <qiftop/util/Units.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTextStream>
#include <QTimer>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

using qiftop::aggregate::ConnectionAggregator;
using qiftop::backend::dbus_client::DBusConnectionMonitor;

namespace {

QString endpoint(const Endpoint &e, L4Proto proto)
{
    const QString host = e.address.toString();
    if (!l4proto::hasPorts(proto))
        return host;        // for ICMP, `port` is the echo id
    return e.isIPv6() ? QStringLiteral("[%1]:%2").arg(host).arg(e.port)
                      : QStringLiteral("%1:%2").arg(host).arg(e.port);
}

QString ownerLabel(const Connection &c)
{
    if (c.container.valid())
        return (c.container.name.isEmpty() ? c.container.id : c.container.name)
               + QStringLiteral(" (") + c.container.runtime + QLatin1Char(')');
    if (c.process.valid())
        return c.process.comm;
    return QStringLiteral("-");
}

// Like QCommandLineParser, says what is wrong and exits.
int number(const QCommandLineParser &parser, const QCommandLineOption &opt)
{
    bool ok = false;
    const int v = parser.value(opt).toInt(&ok);
    if (!ok || v < 0) {
        std::fprintf(stderr, "--%s needs a number\n", qPrintable(opt.names().constFirst()));
        std::exit(2);
    }
    return v;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    qRegisterMetaType<Connection>();
    qRegisterMetaType<QList<Connection>>();
    qiftop::dbus::registerTypes();

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("The busiest connections, from qiftop-agent"));
    parser.addHelpOption();
    const QCommandLineOption sessionOpt(QStringLiteral("session"), QStringLiteral("Use the agent on the session bus (development)."));
    const QCommandLineOption topOpt(QStringLiteral("top"), QStringLiteral("Rows to show."),
        QStringLiteral("n"), QStringLiteral("10"));
    const QCommandLineOption intervalOpt(QStringLiteral("interval-ms"), QStringLiteral("Milliseconds between snapshots."),
        QStringLiteral("n"), QStringLiteral("2000"));
    parser.addOptions({sessionOpt, topOpt, intervalOpt});
    parser.process(app);
    const bool sessionBus  = parser.isSet(sessionOpt);
    const int topN         = std::max(1, number(parser, topOpt));
    const int intervalMs   = number(parser, intervalOpt);

    auto *monitor = new DBusConnectionMonitor(sessionBus, &app);
    auto *agg     = new ConnectionAggregator(&app);
    agg->setUdpAggregateByPeer(false);  // show the ports
    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated,
                     agg,     &ConnectionAggregator::updateConnections);
    // Connected after the aggregator's own slot, so it sees the new rows.
    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated, &app,
                     [agg, topN, intervalMs, last = QElapsedTimer()]() mutable {
        // Other clients, or its configuration, may have the agent send more often.
        if (last.isValid() && last.elapsed() < intervalMs * 9 / 10)
            return;
        last.start();
        QList<ConnectionAggregator::Row> rows = agg->rows();
        rows.removeIf([](const auto &r) { return r.stale; }); // closed, kept for display
        std::sort(rows.begin(), rows.end(),
                  [](const ConnectionAggregator::Row &a, const ConnectionAggregator::Row &b) {
                      return (a.rxRaw + a.txRaw) > (b.rxRaw + b.txRaw);
                  });

        QTextStream out(stdout);
        out << "\x1b[2J\x1b[H";   // clear + home
        out << QStringLiteral("%1  %2  %3  %4  %5\n")
                   .arg(QStringLiteral("PROTO"), -5)
                   .arg(QStringLiteral("LOCAL → REMOTE"), -46)
                   .arg(QStringLiteral("OWNER"), -22)
                   .arg(QStringLiteral("RX"), 12)
                   .arg(QStringLiteral("TX"), 12);
        const int n = std::min(topN, int(rows.size()));
        for (int i = 0; i < n; ++i) {
            const Connection &c = rows.at(i).current;
            const QString flow = endpoint(c.local, c.proto) + QStringLiteral(" → ") + endpoint(c.remote, c.proto);
            out << QStringLiteral("%1  %2  %3  %4  %5\n")
                       .arg(l4ProtoToString(c.proto).leftJustified(5),
                            flow.leftJustified(46),
                            // Names are chosen by others: no escape sequences,
                            // and a single arg(), which leaves a "%1" alone.
                            util::printable(ownerLabel(c)).left(22).leftJustified(22),
                            util::formatByteRate(rows.at(i).rxRaw).rightJustified(12),
                            util::formatByteRate(rows.at(i).txRaw).rightJustified(12));
        }
        out.flush();
    });
    // Without the right to read connections the agent sends empty lists.
    QObject::connect(monitor, &ConnectionMonitor::permissionDenied, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-top: qiftop-agent can't read connections: %s\n", qPrintable(why));
    });
    QObject::connect(monitor, &ConnectionMonitor::accountingUnavailable, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-top: all rates are 0: %s\n", qPrintable(why));
    });

    // Say so instead of showing nothing, or old numbers, when no data comes in.
    auto *silence = new QTimer(&app);
    silence->setSingleShot(true);
    QObject::connect(silence, &QTimer::timeout, &app, [] {
        std::fputs("\nqiftop-top: no data from qiftop-agent, waiting\n", stderr);
    });
    const int patienceMs = std::max(10'000, 3 * intervalMs);
    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated, silence,
                     [silence, patienceMs] { silence->start(patienceMs); });
    silence->start(patienceMs);

    monitor->setDesiredIntervalMs(intervalMs);
    monitor->start();

    // The agent stops polling when nobody asks for data for a while (60 s by
    // default) and forgets the interval after 10 s, so keep asking.
    auto *heartbeat = new QTimer(&app);
    QObject::connect(heartbeat, &QTimer::timeout, monitor,
                     [monitor, intervalMs] { monitor->setDesiredIntervalMs(intervalMs); });
    heartbeat->start(4000);

    return app.exec();
}
