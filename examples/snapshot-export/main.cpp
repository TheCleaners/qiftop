// qiftop-snapshot-export — one-shot CSV/JSON dump of the current flow table.
//
// Demonstrates the libqiftop export facility (util::exporter + the Exportable
// interface): wire the agent stream through a ConnectionAggregator, wait for a
// couple of polls so rates are meaningful, then serialise the snapshot.
//
//   qiftop-snapshot-export --format csv  > flows.csv
//   qiftop-snapshot-export --format json --output flows.json
//
// Flags:
//   --session        SESSION bus (dev) instead of system
//   --format <fmt>   csv (default) | json
//   --output <path>  write to file (default: stdout)
//   --wait-ms <n>    settle time before snapshot (default 2500)
//
// Numeric columns are emitted as real numbers (not formatted strings) so the
// output is analysable; util::exporter::toCsv also defends against CSV/
// spreadsheet formula injection in attacker-influenced text (hostnames, etc.).

#include <qiftop/aggregate/ConnectionAggregator.h>
#include <qiftop/backend/Connection.h>
#include <qiftop/backend/dbus/DBusConnectionMonitor.h>
#include <qiftop/dbus/Types.h>
#include <qiftop/util/Exportable.h>
#include <qiftop/util/Exporter.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QTextStream>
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

// Adapts a captured snapshot of aggregator rows to the Exportable interface
// that util::exporter consumes.
class FlowSnapshot : public Exportable {
public:
    explicit FlowSnapshot(QList<ConnectionAggregator::Row> rows)
        : m_rows(std::move(rows)) {}

    QStringList exportHeaders() const override
    {
        return {QStringLiteral("proto"),  QStringLiteral("local"),
                QStringLiteral("remote"), QStringLiteral("iface"),
                QStringLiteral("rx_rate"), QStringLiteral("tx_rate"),
                QStringLiteral("rx_bytes"), QStringLiteral("tx_bytes"),
                QStringLiteral("comm"),   QStringLiteral("pid"),
                QStringLiteral("uid"),    QStringLiteral("container_runtime"),
                QStringLiteral("container")};
    }

    int exportRowCount() const override { return int(m_rows.size()); }

    QVariantList exportRow(int row) const override
    {
        const ConnectionAggregator::Row &r = m_rows.at(row);
        const Connection &c = r.current;
        const QString container = c.container.valid()
            ? (c.container.name.isEmpty() ? c.container.id : c.container.name)
            : QString();
        return {l4ProtoToString(c.proto), endpoint(c.local, c.proto), endpoint(c.remote, c.proto),
                c.iface, r.rxRaw, r.txRaw,
                static_cast<qulonglong>(c.rxBytes), static_cast<qulonglong>(c.txBytes),
                c.process.valid() ? c.process.comm : QString(),
                c.process.valid() ? QVariant(c.process.pid) : QVariant(),
                c.process.valid() ? QVariant(static_cast<qint64>(c.process.uid)) : QVariant(),
                c.container.runtime, container};
    }

private:
    QList<ConnectionAggregator::Row> m_rows;
};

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
    parser.setApplicationDescription(QStringLiteral("Connections from qiftop-agent as CSV or JSON"));
    parser.addHelpOption();
    const QCommandLineOption sessionOpt(QStringLiteral("session"), QStringLiteral("Use the agent on the session bus (development)."));
    const QCommandLineOption formatOpt(QStringLiteral("format"), QStringLiteral("csv or json."),
        QStringLiteral("format"), QStringLiteral("csv"));
    const QCommandLineOption outputOpt(QStringLiteral("output"), QStringLiteral("File to write to instead of stdout."),
        QStringLiteral("path"));
    const QCommandLineOption waitOpt(QStringLiteral("wait-ms"), QStringLiteral("Milliseconds to measure rates for."),
        QStringLiteral("n"), QStringLiteral("2500"));
    parser.addOptions({sessionOpt, formatOpt, outputOpt, waitOpt});
    parser.process(app);
    const bool sessionBus  = parser.isSet(sessionOpt);
    const QString format   = parser.value(formatOpt).toLower();
    const QString output   = parser.value(outputOpt);
    const int waitMs       = number(parser, waitOpt);

    auto *monitor = new DBusConnectionMonitor(sessionBus, &app);
    auto *agg     = new ConnectionAggregator(&app);
    agg->setUdpAggregateByPeer(false);  // one row per flow, not per peer
    QObject::connect(monitor, &ConnectionMonitor::connectionsUpdated,
                     agg,     &ConnectionAggregator::updateConnections);
    if (format != QStringLiteral("csv") && format != QStringLiteral("json")) {
        QTextStream(stderr) << "qiftop-snapshot-export: unknown format '" << format
                            << "' (csv or json)\n";
        return 2;
    }
    // Without the right to read connections the agent sends empty lists.
    QObject::connect(monitor, &ConnectionMonitor::permissionDenied, &app, [&app](const QString &why) {
        std::fprintf(stderr, "qiftop-snapshot-export: qiftop-agent can't read connections: %s\n", qPrintable(why));
        app.exit(1);
    });
    QObject::connect(monitor, &ConnectionMonitor::accountingUnavailable, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-snapshot-export: all rates are 0: %s\n", qPrintable(why));
    });

    monitor->setDesiredIntervalMs(1000);
    monitor->start();

    QTimer::singleShot(waitMs, &app, [&] {
        if (!agg->hasRates()) {
            QTextStream(stderr) << "qiftop-snapshot-export: no data from qiftop-agent within "
                                << waitMs << " ms\n";
            app.exit(1);
            return;
        }
        QList<ConnectionAggregator::Row> live = agg->rows();
        live.removeIf([](const auto &r) { return r.stale; }); // closed since the first poll
        FlowSnapshot snap(std::move(live));
        const QByteArray data = (format == QStringLiteral("json"))
            ? util::exporter::toJson(snap)
            : util::exporter::toCsv(snap);

        int rc = 0;
        if (output.isEmpty()) {
            const bool ok = std::fwrite(data.constData(), 1, size_t(data.size()), stdout)
                                == size_t(data.size())
                         && std::fflush(stdout) == 0;
            if (!ok) {
                QTextStream(stderr) << "qiftop-snapshot-export: cannot write to stdout\n";
                rc = 1;
            }
        } else {
            QString err;
            if (!util::exporter::save(output, data, &err)) {
                QTextStream(stderr) << "qiftop-snapshot-export: " << err << '\n';
                rc = 1;
            } else {
                QTextStream(stderr) << "wrote " << snap.exportRowCount()
                                    << " flows to " << output << '\n';
            }
        }
        app.exit(rc);
    });

    return app.exec();
}
