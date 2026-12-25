// qiftop-exporter — a Prometheus / OpenMetrics exporter built on libqiftop.
//
// A ~250-line example consumer that turns the qiftop-agent's live DBus stream
// into a scrapeable /metrics endpoint. It demonstrates that libqiftop is a
// self-contained, Widgets-free data facility: this binary links only
// qiftop::qiftop (+ transitively Qt6::Core/Network/DBus).
//
//   qiftop-exporter --port 9617 &
//   curl -s localhost:9617/metrics | grep qiftop_container
//
// With Prometheus scraping it, "is a container incessantly hogging bandwidth?"
// is a stock alert rule (the `for:` clause IS "incessantly"):
//
//   - alert: ContainerBandwidthHog
//     expr: max_over_time(qiftop_container_tx_rate_bytes{runtime="docker"}[5m]) > 50e6
//     for: 2m
//
// Flags:
//   --session            talk to the agent on the SESSION bus (dev), not system
//   --port <n>           listen port (default 9617)
//   --bind <addr>        bind address (default 0.0.0.0)
//   --interval-ms <n>    desired agent cadence + heartbeat base (default 1000)
//
// Design notes (why these metric types):
//   * Interface byte totals are TRUE monotonic kernel counters -> `_total`
//     counters, safe for PromQL rate().
//   * Per-flow / per-container BYTE totals are NOT exported as counters: flows
//     churn (ephemeral ports) and a sum over currently-open flows is not
//     monotonic (it drops when a flow closes), which would corrupt rate().
//     Instead we export the rates qiftop already computes as GAUGES and let
//     PromQL do avg_over_time()/max_over_time() windows — the correct idiom
//     for an externally-computed rate. This also keeps cardinality bounded to
//     the number of containers/processes, not the number of 5-tuples.

#include <qiftop/aggregate/ConnectionAggregator.h>
#include <qiftop/aggregate/InterfaceAggregator.h>
#include <qiftop/backend/Connection.h>
#include <qiftop/backend/dbus/DBusConnectionMonitor.h>
#include <qiftop/backend/dbus/DBusNetworkMonitor.h>
#include <qiftop/dbus/Types.h>

#include <QByteArray>
#include <QElapsedTimer>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QHash>
#include <QHostAddress>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTextStream>
#include <QTimer>

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <utility>

using qiftop::aggregate::ConnectionAggregator;
using qiftop::aggregate::InterfaceAggregator;
using qiftop::backend::dbus_client::DBusConnectionMonitor;
using qiftop::backend::dbus_client::DBusNetworkMonitor;

namespace {

constexpr int kMaxRequestBytes = 8 * 1024;
constexpr int kMaxClients      = 64;
constexpr int kClientTimeoutMs = 10'000;

// Escape a Prometheus label value: backslash, double-quote, newline.
QString escapeLabel(const QString &v)
{
    QString out;
    out.reserve(v.size() + 8);
    for (const QChar c : v) {
        if (c == QLatin1Char('\\'))      out += QStringLiteral("\\\\");
        else if (c == QLatin1Char('"'))  out += QStringLiteral("\\\"");
        else if (c == QLatin1Char('\n')) out += QStringLiteral("\\n");
        else                             out += c;
    }
    return out;
}

// A metric family: HELP/TYPE header emitted once, then sample lines.
void emitHeader(QString &out, const char *name, const char *type, const char *help)
{
    out += QStringLiteral("# HELP %1 %2\n").arg(QLatin1String(name), QLatin1String(help));
    out += QStringLiteral("# TYPE %1 %2\n").arg(QLatin1String(name), QLatin1String(type));
}

// One aggregated bucket (per container or per process).
struct Bucket {
    double  rxRate = 0.0;
    double  txRate = 0.0;
    quint64 flows  = 0;
    QString l1;          // primary label value (runtime / comm)
    QString l2;          // secondary label value (container / uid)
};

// One sample line. Plain concatenation: QString::arg() would look for %1-style
// markers inside label values, and any local user can name a process "%1".
void emitSample(QString &out, const char *name,
                std::initializer_list<std::pair<const char *, QString>> labels,
                const QString &value)
{
    out += QLatin1String(name);
    char sep = '{';
    for (const auto &[label, text] : labels) {
        out += QLatin1Char(sep) + QLatin1String(label) + QStringLiteral("=\"")
             + escapeLabel(text) + QLatin1Char('"');
        sep = ',';
    }
    if (labels.size() > 0) out += QLatin1Char('}');
    out += QLatin1Char(' ') + value + QLatin1Char('\n');
}

QString rate(double bytesPerSec) { return QString::number(bytesPerSec, 'f', 0); }

// `ageMs`: how old the data is, or -1 if there never was any. Past kStaleMs
// only qiftop_up=0 is exported, so Prometheus marks the other series stale
// instead of repeating the last rate forever.
constexpr qint64 kStaleMs = 15'000;

QString buildMetrics(const InterfaceAggregator *ifAgg, const ConnectionAggregator *connAgg,
                     qint64 ageMs)
{
    QString out;
    const bool up = ageMs >= 0 && ageMs <= kStaleMs;
    emitHeader(out, "qiftop_up", "gauge",
               "1 if qiftop-agent is delivering data, else 0.");
    emitSample(out, "qiftop_up", {}, QString::number(up ? 1 : 0));
    if (!up)
        return out;

    // ---- Interfaces: true monotonic counters + rate gauges -----------------
    const auto perIface = [&](const char *name, const char *type, const char *help,
                              auto &&value) {
        emitHeader(out, name, type, help);
        for (const auto &r : ifAgg->rows())
            emitSample(out, name, {{"iface", r.current.name}}, value(r));
    };
    using IfRow = InterfaceAggregator::Row;
    perIface("qiftop_interface_rx_bytes_total", "counter",
             "Total bytes received on the interface (kernel counter).",
             [](const IfRow &r) { return QString::number(r.current.rxBytes); });
    perIface("qiftop_interface_tx_bytes_total", "counter",
             "Total bytes transmitted on the interface (kernel counter).",
             [](const IfRow &r) { return QString::number(r.current.txBytes); });
    if (ifAgg->hasRates()) {       // unknown is not 0
        perIface("qiftop_interface_rx_rate_bytes", "gauge",
                 "Current receive rate on the interface (bytes/sec).",
                 [](const IfRow &r) { return rate(r.rxRate); });
        perIface("qiftop_interface_tx_rate_bytes", "gauge",
                 "Current transmit rate on the interface (bytes/sec).",
                 [](const IfRow &r) { return rate(r.txRate); });
    }
    perIface("qiftop_interface_up", "gauge",
             "1 if the interface is administratively up, else 0.",
             [](const IfRow &r) { return QString::number(r.current.isUp ? 1 : 0); });

    // ---- Aggregate connection rates by container and by process ------------
    // Use RAW rates (rxRaw/txRaw), not the smoothed display tween. Keyed by
    // the exported labels: two buckets with equal labels would be a duplicate
    // series, which makes Prometheus reject the whole scrape.
    QHash<std::pair<QString, QString>, Bucket> byContainer;   // runtime, name
    QHash<std::pair<QString, QString>, Bucket> byProcess;     // comm, uid
    const auto add = [](auto &buckets, const QString &l1, const QString &l2, const auto &r) {
        Bucket &b = buckets[{l1, l2}];
        b.rxRate += r.rxRaw; b.txRate += r.txRaw; ++b.flows;
        b.l1 = l1; b.l2 = l2;
    };
    for (const auto &r : connAgg->rows()) {
        if (r.stale)
            continue;            // closed, only kept for display
        const auto &c = r.current;
        if (c.container.valid())
            add(byContainer, c.container.runtime,
                c.container.name.isEmpty() ? c.container.id : c.container.name, r);
        if (c.process.valid())
            add(byProcess, c.process.comm, QString::number(c.process.uid), r);
    }

    const auto perBucket = [&](const auto &buckets, const char *label1, const char *label2,
                               const char *name, const char *help, auto &&value) {
        emitHeader(out, name, "gauge", help);
        for (const auto &b : buckets)
            emitSample(out, name, {{label1, b.l1}, {label2, b.l2}}, value(b));
    };
    const auto rx    = [](const Bucket &b) { return rate(b.rxRate); };
    const auto tx    = [](const Bucket &b) { return rate(b.txRate); };
    const auto flows = [](const Bucket &b) { return QString::number(b.flows); };
    if (connAgg->hasRates()) {
        perBucket(byContainer, "runtime", "container", "qiftop_container_rx_rate_bytes",
                  "Aggregated receive rate for the container (bytes/sec).", rx);
        perBucket(byContainer, "runtime", "container", "qiftop_container_tx_rate_bytes",
                  "Aggregated transmit rate for the container (bytes/sec).", tx);
    }
    perBucket(byContainer, "runtime", "container", "qiftop_container_active_flows",
              "Number of active flows attributed to the container.", flows);
    if (connAgg->hasRates()) {
        perBucket(byProcess, "comm", "uid", "qiftop_process_rx_rate_bytes",
                  "Aggregated receive rate for the process (bytes/sec).", rx);
        perBucket(byProcess, "comm", "uid", "qiftop_process_tx_rate_bytes",
                  "Aggregated transmit rate for the process (bytes/sec).", tx);
    }

    return out;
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

    qRegisterMetaType<InterfaceStats>();
    qRegisterMetaType<QList<InterfaceStats>>();
    qRegisterMetaType<Connection>();
    qRegisterMetaType<QList<Connection>>();

    // Register the DBus wire DTO metatypes with QtDBus, or the agent's
    // StatsChanged/ConnectionsChanged replies fail to unmarshal
    // ("type QList<qiftop::dbus::...Dto> is not registered with QtDBus").
    qiftop::dbus::registerTypes();

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Prometheus exporter for qiftop-agent"));
    parser.addHelpOption();
    const QCommandLineOption sessionOpt(QStringLiteral("session"), QStringLiteral("Use the agent on the session bus (development)."));
    const QCommandLineOption portOpt(QStringLiteral("port"), QStringLiteral("Port to listen on."),
        QStringLiteral("n"), QStringLiteral("9617"));
    const QCommandLineOption bindOpt(QStringLiteral("bind"), QStringLiteral("Address to listen on."),
        QStringLiteral("address"), QStringLiteral("0.0.0.0"));
    const QCommandLineOption intervalOpt(QStringLiteral("interval-ms"), QStringLiteral("Milliseconds between snapshots."),
        QStringLiteral("n"), QStringLiteral("1000"));
    parser.addOptions({sessionOpt, portOpt, bindOpt, intervalOpt});
    parser.process(app);
    const bool sessionBus  = parser.isSet(sessionOpt);
    const int     port     = number(parser, portOpt);
    const QString bindStr  = parser.value(bindOpt);
    const int intervalMs   = number(parser, intervalOpt);

    // Never fall back to "everywhere": a typo would expose process and
    // container names to the network.
    QHostAddress bindAddr;
    if (bindStr == QStringLiteral("localhost")) {
        bindAddr = QHostAddress(QHostAddress::LocalHost);
    } else if (!bindAddr.setAddress(bindStr)) {
        QTextStream(stderr) << "qiftop-exporter: --bind needs an IP address, not '"
                            << bindStr << "'\n";
        return 2;
    }
    if (port < 1 || port > 65535) {
        QTextStream(stderr) << "qiftop-exporter: invalid --port " << port << '\n';
        return 2;
    }

    auto *netMon  = new DBusNetworkMonitor(sessionBus, &app);
    auto *connMon = new DBusConnectionMonitor(sessionBus, &app);
    auto *ifAgg   = new InterfaceAggregator(&app);
    auto *connAgg = new ConnectionAggregator(&app);
    connAgg->setUdpAggregateByPeer(false);  // a combined row has one process

    QObject::connect(netMon,  &NetworkMonitor::statsUpdated,
                     ifAgg,   &InterfaceAggregator::updateStats);
    QObject::connect(connMon, &ConnectionMonitor::connectionsUpdated,
                     connAgg, &ConnectionAggregator::updateConnections);

    QElapsedTimer lastData;     // invalid until the first live snapshot
    QObject::connect(netMon, &NetworkMonitor::statsUpdated, &app,
                     [&lastData](const auto &, qint64 sampleMs) {
                         if (sampleMs != qiftop::backend::kUnknownAge) lastData.start();
                     });

    // Without the right to read connections the agent sends empty lists.
    QObject::connect(connMon, &ConnectionMonitor::permissionDenied, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-exporter: qiftop-agent can't read connections: %s\n", qPrintable(why));
    });
    QObject::connect(connMon, &ConnectionMonitor::accountingUnavailable, &app, [](const QString &why) {
        std::fprintf(stderr, "qiftop-exporter: all rates are 0: %s\n", qPrintable(why));
    });

    // Ask the agent for our cadence and re-assert on a heartbeat. The agent
    // winds down to idle unless it keeps receiving method calls (hint TTL is
    // ~10s by default); re-assert at ~half-TTL so it never pauses on us.
    netMon->setDesiredIntervalMs(intervalMs);
    connMon->setDesiredIntervalMs(intervalMs);
    netMon->start();
    connMon->start();

    auto *heartbeat = new QTimer(&app);
    heartbeat->setInterval(4000);
    QObject::connect(heartbeat, &QTimer::timeout, &app, [netMon, connMon, intervalMs] {
        netMon->setDesiredIntervalMs(intervalMs);
        connMon->setDesiredIntervalMs(intervalMs);
    });
    heartbeat->start();

    auto *server = new QTcpServer(&app);
    if (!server->listen(bindAddr, static_cast<quint16>(port))) {
        QTextStream(stderr) << "qiftop-exporter: failed to listen on "
                            << bindStr << ':' << port << " — "
                            << server->errorString() << '\n';
        return 1;
    }
    QTextStream(stderr) << "qiftop-exporter: serving /metrics on "
                        << bindStr << ':' << port << '\n';

    const auto respond = [&](QTcpSocket *sock, const QByteArray &request) {
        const QList<QByteArray> parts = request.left(request.indexOf('\r')).split(' ');
        const QByteArray method = parts.value(0);
        const QByteArray path   = parts.value(1).split('?').value(0);
        const qint64     ageMs  = lastData.isValid() ? lastData.elapsed() : -1;

        QByteArray status = "200 OK";
        QByteArray body;
        if (method != "GET" && method != "HEAD") {
            status = "405 Method Not Allowed";
            body   = "only GET and HEAD are supported\n";
        } else if (path == "/metrics") {
            body = buildMetrics(ifAgg, connAgg, ageMs).toUtf8();
        } else if (path == "/healthz" || path == "/") {
            const bool up = ageMs >= 0 && ageMs <= kStaleMs;
            if (!up) status = "503 Service Unavailable";
            body = up ? "ok\n" : "no data from qiftop-agent\n";
        } else {
            status = "404 Not Found";
            body   = "not found\n";
        }
        sock->write("HTTP/1.1 " + status + "\r\n"
                    "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
                    "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n");
        if (method != "HEAD")
            sock->write(body);
        sock->disconnectFromHost();     // after everything has been written
    };

    // When full, the longest-connected one makes room. A scrape is over in
    // milliseconds, so that is somebody who connected and says nothing.
    QList<QTcpSocket *> clients;
    QObject::connect(server, &QTcpServer::newConnection, &app, [&, server, respond] {
        while (QTcpSocket *sock = server->nextPendingConnection()) {
            if (clients.size() >= kMaxClients)
                clients.takeFirst()->abort();
            clients.append(sock);
            QObject::connect(sock, &QTcpSocket::disconnected, &app,
                             [&clients, sock] { clients.removeOne(sock); });
            QObject::connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            QTimer::singleShot(kClientTimeoutMs, sock, [sock] {
                sock->abort();
                sock->deleteLater();
            });
            QObject::connect(sock, &QTcpSocket::readyRead, sock, [sock, respond] {
                // A request may arrive in pieces; wait for the end of the header.
                const QByteArray seen = sock->peek(kMaxRequestBytes);
                if (seen.contains("\r\n\r\n")) {
                    QObject::disconnect(sock, &QTcpSocket::readyRead, nullptr, nullptr);
                    sock->readAll();
                    respond(sock, seen);
                } else if (seen.size() >= kMaxRequestBytes) {
                    sock->abort();
                }
            });
        }
    });

    return app.exec();
}
