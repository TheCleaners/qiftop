// qiftop-ndjson-connections — per-flow NDJSON from the qiftop-agent stream.
//
// Sibling of examples/ndjson-stream (which does interfaces): this one emits
// ONE JSON object PER FLOW PER LINE, including the v0.2 process/container
// attribution, so it pipes straight into jq or a log shipper:
//
//   qiftop-ndjson-connections | jq -c 'select(.tx_rate > 1e6)'
//   qiftop-ndjson-connections | jq -c 'select(.container=="db")'
//
// Flags:
//   --session       talk to the agent on the SESSION bus (dev), not system
//   --interval-ms   snapshot cadence (default 1000)
//   --once          emit one snapshot and exit
//
// Links only qiftop::qiftop — no Qt Widgets, no kernel access.

#include <qiftop/aggregate/ConnectionAggregator.h>
#include <qiftop/backend/Connection.h>
#include <qiftop/backend/dbus/DBusConnectionMonitor.h>
#include <qiftop/dbus/Types.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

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

const char *directionStr(Direction d)
{
    switch (d) {
    case Direction::Outbound: return "out";
    case Direction::Inbound:  return "in";
    default:                  return "unknown";
    }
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
    parser.setApplicationDescription(QStringLiteral("Connections from qiftop-agent as NDJSON"));
    parser.addHelpOption();
    const QCommandLineOption sessionOpt(QStringLiteral("session"), QStringLiteral("Use the agent on the session bus (development)."));
    const QCommandLineOption onceOpt(QStringLiteral("once"), QStringLiteral("Print one snapshot and exit."));
    const QCommandLineOption intervalOpt(QStringLiteral("interval-ms"), QStringLiteral("Milliseconds between snapshots."),
        QStringLiteral("n"), QStringLiteral("1000"));
    parser.addOptions({sessionOpt, onceOpt, intervalOpt});
    parser.process(app);
    const bool sessionBus  = parser.isSet(sessionOpt);
    const bool once        = parser.isSet(onceOpt);
    const int intervalMs   = number(parser, intervalOpt);

    auto *monitor = new DBusConnectionMonitor(sessionBus, &app);
    auto *agg     = new ConnectionAggregator(&app);
    agg->setUdpAggregateByPeer(false);  // one line per flow, not per peer

    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated,
                     agg,     &ConnectionAggregator::updateConnections);

    const auto emitSnapshot = [agg, once, intervalMs, &app, last = QElapsedTimer()]() mutable {
        if (once && !agg->hasRates())
            return;     // rates need two samples
        // Other clients, or its configuration, may have the agent send more often.
        if (last.isValid() && last.elapsed() < intervalMs * 9 / 10)
            return;
        last.start();
        const qint64 t = QDateTime::currentMSecsSinceEpoch();
        for (const ConnectionAggregator::Row &r : agg->rows()) {
            if (r.stale)
                continue;       // closed; the aggregator keeps it for display
            const Connection &c = r.current;
            QJsonObject o{
                {QStringLiteral("t"),        t},
                {QStringLiteral("proto"),    l4ProtoToString(c.proto)},
                {QStringLiteral("local"),    endpoint(c.local, c.proto)},
                {QStringLiteral("remote"),   endpoint(c.remote, c.proto)},
                {QStringLiteral("iface"),    c.iface},
                {QStringLiteral("direction"), QLatin1String(directionStr(c.direction))},
                {QStringLiteral("rx_rate"),  r.rxRaw},
                {QStringLiteral("tx_rate"),  r.txRaw},
                {QStringLiteral("rx_bytes"), static_cast<double>(c.rxBytes)},
                {QStringLiteral("tx_bytes"), static_cast<double>(c.txBytes)},
            };
            if (c.process.valid()) {
                o.insert(QStringLiteral("comm"), c.process.comm);
                o.insert(QStringLiteral("pid"),  c.process.pid);
                o.insert(QStringLiteral("uid"),  static_cast<qint64>(c.process.uid));
            }
            if (c.container.valid()) {
                o.insert(QStringLiteral("container_runtime"), c.container.runtime);
                o.insert(QStringLiteral("container"),
                         c.container.name.isEmpty() ? c.container.id : c.container.name);
            }
            const QByteArray line = QJsonDocument(o).toJson(QJsonDocument::Compact);
            std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
            std::fputc('\n', stdout);
        }
        std::fflush(stdout);
        if (once)
            app.quit();
    };

    // Connected after the aggregator's own slot, so it sees the new rows. One
    // batch per snapshot: when the agent stops, so does the output.
    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated, &app, emitSnapshot);

    // Without the right to read connections the agent sends empty lists.
    QObject::connect(monitor, &ConnectionMonitor::permissionDenied, &app, [once, &app](const QString &why) {
        std::fprintf(stderr, "qiftop-ndjson-connections: qiftop-agent can't read connections: %s\n", qPrintable(why));
        if (once) app.exit(1);
    });
    QObject::connect(monitor, &ConnectionMonitor::accountingUnavailable, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-ndjson-connections: all rates are 0: %s\n", qPrintable(why));
    });

    monitor->setDesiredIntervalMs(intervalMs);
    monitor->start();

    // The agent stops polling when nobody asks for data for a while (60 s by
    // default) and forgets the interval after 10 s, so keep asking.
    auto *heartbeat = new QTimer(&app);
    QObject::connect(heartbeat, &QTimer::timeout, monitor,
                     [monitor, intervalMs] { monitor->setDesiredIntervalMs(intervalMs); });
    heartbeat->start(4000);

    if (once) {
        QTimer::singleShot(10'000, &app, [&app] {
            std::fputs("qiftop-ndjson-connections: no data from qiftop-agent within 10 s\n", stderr);
            app.exit(1);
        });
    }

    return app.exec();
}
