// nqiftop — ncurses frontend for qiftop, built entirely on libqiftop.
//
// Data source mirrors the GUI: probe the privileged DBus agent, else fall
// back to the in-process capture backend (needs root). The aggregators,
// formatting, and DBus client all come from libqiftop — no Qt Widgets, so
// this runs over SSH on a headless box.

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QHostAddress>
#include <QScopeGuard>
#include <QMutex>
#include <QSet>
#include <QSocketNotifier>
#include <QTimer>
#include <QtGlobal>

#include <csignal>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <memory>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "aggregate/ConnectionAggregator.h"
#include "aggregate/InterfaceAggregator.h"
#include "backend/ConnectionMonitor.h"
#include "backend/MonitorCapabilities.h"
#include "backend/NetworkMonitor.h"
#include "backend/PlatformInfo.h"
#include "backend/dbus/DBusConnectionMonitor.h"
#include "backend/dbus/DBusNetworkMonitor.h"
#include "dbus/Types.h"
#include "dns/QtDnsResolver.h"
#include "tui/Screen.h"
#include "tui/TuiApp.h"
#include "util/ConnectionHeuristics.h"
#include "util/Logging.h"

#ifdef BACKEND_LINUX
#include "backend/linux/ConntrackMonitor.h"
#include "backend/linux/NetlinkMonitor.h"
#endif

#ifdef BACKEND_BSD
#include "backend/bsd/BsdConnectionMonitor.h"
#include "backend/bsd/BsdNetworkMonitor.h"
#endif

// ncurses last (ERR, resizeterm) — after Qt to avoid macro clashes.
#include "tui/Curses.h"
#include "tui/KeyDecoder.h"

#ifndef QIFTOP_VERSION
#define QIFTOP_VERSION "0.0-dev"
#endif

using qiftop::aggregate::ConnectionAggregator;
using qiftop::aggregate::InterfaceAggregator;
using qiftop::backend::dbus_client::DBusConnectionMonitor;
using qiftop::backend::dbus_client::DBusNetworkMonitor;

namespace {

constexpr auto kAgentBusName    = "org.qiftop.NetworkAgent1";
constexpr auto kAgentIfacesPath = "/org/qiftop/NetworkAgent1/Interfaces";
constexpr auto kAgentIfacesIface = "org.qiftop.NetworkAgent1.Interfaces";

// Mirrors the GUI's AgentProbe (src/main.cpp): reachability plus the
// opportunistically-read Version / Capabilities so the TUI can gate the
// optional Process/Container columns on the agent's wire tokens.
struct AgentProbe {
    bool        reachable = false;
    bool        denied    = false;   // running, but the bus policy refused us
    QString     version;
    QStringList capabilities;
};

// Fetch a property via the freedesktop Properties interface; a default QVariant
// when the call fails (pre-property agents) — caller falls back to a sane default.
QVariant propGet(QDBusConnection &bus, const QString &path,
                 const QString &iface, const QString &name)
{
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kAgentBusName),
                                               path,
                                               QStringLiteral("org.freedesktop.DBus.Properties"),
                                               QStringLiteral("Get"));
    call << iface << name;
    auto reply = bus.call(call, QDBus::Block, 1000);
    if (reply.type() == QDBusMessage::ErrorMessage) return {};
    const auto args = reply.arguments();
    if (args.isEmpty()) return {};
    return args.first().value<QDBusVariant>().variant();
}

// Minimal liveness probe: name-activate the agent and do a real method call
// (the bus policy is group-gated, so registration alone isn't enough). Then
// opportunistically read Version / Capabilities like the GUI.
AgentProbe probeAgent(bool sessionBus)
{
    AgentProbe info;
    auto bus = sessionBus ? QDBusConnection::sessionBus() : QDBusConnection::systemBus();
    if (!bus.isConnected()) return info;
    auto *iface = bus.interface();
    if (!iface) return info;
    if (!iface->isServiceRegistered(QString::fromLatin1(kAgentBusName))) {
        if (!iface->startService(QString::fromLatin1(kAgentBusName)).isValid())
            return info;
    }
    QDBusMessage probe = QDBusMessage::createMethodCall(
        QString::fromLatin1(kAgentBusName),
        QString::fromLatin1(kAgentIfacesPath),
        QString::fromLatin1(kAgentIfacesIface),
        QStringLiteral("GetInterfaces"));
    if (const auto reply = bus.call(probe, QDBus::Block, 1000);
        reply.type() == QDBusMessage::ErrorMessage) {
        info.denied = reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.AccessDenied");
        return info;
    }
    info.reachable = true;

    const QVariant v = propGet(bus, QString::fromLatin1(kAgentIfacesPath),
                               QString::fromLatin1(kAgentIfacesIface),
                               QStringLiteral("Version"));
    if (v.isValid()) info.version = v.toString();
    const QVariant c = propGet(bus, QString::fromLatin1(kAgentIfacesPath),
                               QString::fromLatin1(kAgentIfacesIface),
                               QStringLiteral("Capabilities"));
    if (c.isValid()) info.capabilities = c.toStringList();
    return info;
}

// Self-pipe for async-signal-safe handling: the handler only write()s the
// signal number; a QSocketNotifier processes it on the event loop.
int g_sigPipe[2] = {-1, -1};
// The terminal may have stopped taking output (Ctrl-S, a dead connection), and
// then the event loop is stuck in a write.
constexpr unsigned kExitSeconds = 3;
void signalHandler(int sig)
{
    if (sig != SIGWINCH)
        ::alarm(kExitSeconds);
    const unsigned char b = static_cast<unsigned char>(sig);
    ::ssize_t n = ::write(g_sigPipe[1], &b, 1);
    (void)n;
}

// A crash must not leave the user's shell without echo or a cursor. Only
// async-signal-safe calls here, so no endwin().
termios g_savedTermios{};
bool    g_haveTermios = false;
void crashHandler(int sig)
{
    if (g_haveTermios)
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_savedTermios);
    if (sig == SIGALRM) {            // see kExitSeconds
        ::tcflow(STDOUT_FILENO, TCOON);
        ::fcntl(STDOUT_FILENO, F_SETFL, ::fcntl(STDOUT_FILENO, F_GETFL) | O_NONBLOCK);
    }
    constexpr char kRestore[] = "\033[0m\033[?25h\033[?1049l\r\n";
    ::ssize_t n = ::write(STDOUT_FILENO, kRestore, sizeof(kRestore) - 1);
    (void)n;
    std::signal(sig, SIG_DFL);
    ::raise(sig);
}

// Messages would be drawn across the screen when stderr is the same terminal:
// keep them until it is ours no longer. The backends log from their threads.
struct HeldLog {
    QMutex      mutex;
    QStringList lines;
};
HeldLog &heldLog()
{
    static HeldLog log;
    return log;
}
void holdMessage(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    HeldLog &log = heldLog();
    const QMutexLocker lock(&log.mutex);
    if (log.lines.size() >= 200)
        log.lines.removeFirst();
    log.lines << qFormatLogMessage(type, ctx, msg);
}
void releaseMessages()
{
    qInstallMessageHandler(nullptr);
    HeldLog &log = heldLog();
    const QMutexLocker lock(&log.mutex);
    for (const QString &line : std::as_const(log.lines))
        std::fprintf(stderr, "%s\n", qPrintable(line));
    log.lines.clear();
}

int usageError(const QString &msg)
{
    std::fprintf(stderr, "nqiftop: %s\n", qPrintable(msg));
    return 2;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("qiftop"));
    QCoreApplication::setApplicationName(QStringLiteral("nqiftop"));
    QCoreApplication::setApplicationVersion(QStringLiteral(QIFTOP_VERSION));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("nqiftop — ncurses network monitor (qiftop)"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption sessionOpt(QStringLiteral("session"),
        QStringLiteral("Talk to the agent on the SESSION bus (development)."));
    QCommandLineOption noAgentOpt(QStringLiteral("no-agent"),
        QStringLiteral("Skip the agent and capture in-process (needs root)."));
    QCommandLineOption verboseOpt(QStringLiteral("verbose"),
        QStringLiteral("Diagnostics to stderr."));
    QCommandLineOption intervalOpt(QStringList{QStringLiteral("i"), QStringLiteral("interval")},
        QStringLiteral("Poll interval in milliseconds, 100 to 10000 (default 1000)."),
        QStringLiteral("ms"), QStringLiteral("1000"));
    QCommandLineOption themeOpt(QStringLiteral("theme"),
        QStringLiteral("Colour theme: %1 (default dark; 'z' cycles live).")
            .arg(qiftop::tui::themeNames().join(QStringLiteral(", "))),
        QStringLiteral("name"), QStringLiteral("dark"));
    QCommandLineOption viewOpt(QStringLiteral("view"),
        QStringLiteral("Initial tab: interfaces | connections (default: last used)."),
        QStringLiteral("tab"));
    QCommandLineOption groupOpt(QStringLiteral("group"),
        QStringLiteral("Group connections: off | interface | process | container "
                       "(default: last used)."),
        QStringLiteral("mode"));
    parser.addOption(sessionOpt);
    parser.addOption(noAgentOpt);
    parser.addOption(verboseOpt);
    parser.addOption(intervalOpt);
    parser.addOption(themeOpt);
    parser.addOption(viewOpt);
    parser.addOption(groupOpt);
    if (!parser.parse(app.arguments()))
        return usageError(parser.errorText());
    parser.process(app);

    // Declared before everything but the application, so it goes second to last.
    // Host name lookups can't be stopped, and Qt waits for them when the
    // application is destroyed: many seconds if the DNS server is down.
    struct ExitGuard {
        int rc = 0;
        ~ExitGuard()
        {
            if (QtDnsResolver::lookupsRunning()) {
                std::fflush(nullptr);
                std::_Exit(rc);
            }
        }
    } exitGuard;

    util::logging::setVerbose(parser.isSet(verboseOpt));
    bool ok = false;
    int pollMs = parser.value(intervalOpt).toInt(&ok);
    if (!ok || pollMs < 100 || pollMs > 10000)
        return usageError(QStringLiteral("the interval must be 100 to 10000 ms, not \"%1\"")
                              .arg(parser.value(intervalOpt)));
    if (!parser.positionalArguments().isEmpty())
        return usageError(QStringLiteral("unexpected argument \"%1\"")
                              .arg(parser.positionalArguments().first()));
    if (parser.isSet(themeOpt)
        && !qiftop::tui::themeNames().contains(parser.value(themeOpt), Qt::CaseInsensitive))
        return usageError(QStringLiteral("unknown theme \"%1\" (%2)")
                              .arg(parser.value(themeOpt),
                                   qiftop::tui::themeNames().join(QStringLiteral(", "))));
    const QString view = parser.value(viewOpt).trimmed().toLower();
    if (parser.isSet(viewOpt)
        && (view.isEmpty() || (!QStringLiteral("interfaces").startsWith(view)
                               && !QStringLiteral("connections").startsWith(view))))
        return usageError(QStringLiteral("unknown view \"%1\" (interfaces, connections)")
                              .arg(parser.value(viewOpt)));
    if (parser.isSet(groupOpt)
        && qiftop::tui::groupByFromName(parser.value(groupOpt)) == qiftop::tui::GroupBy::Count)
        return usageError(QStringLiteral("unknown grouping \"%1\" "
                                         "(off, interface, process, container)")
                              .arg(parser.value(groupOpt)));
    if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))
        return usageError(QStringLiteral("needs a terminal"));
    if (qgetenv("TERM") == "dumb") { // no way to place the cursor
        std::fputs("nqiftop: not a full-screen terminal (TERM=dumb)\n", stderr);
        return 1;
    }

    const bool sessionBus = parser.isSet(sessionOpt);

    qRegisterMetaType<InterfaceStats>();
    qRegisterMetaType<QList<InterfaceStats>>();
    qRegisterMetaType<Connection>();
    qRegisterMetaType<QList<Connection>>();
    qiftop::dbus::registerTypes();

    // --- source selection ---
    std::unique_ptr<NetworkMonitor>    netMon;
    std::unique_ptr<ConnectionMonitor> connMon;
    QString sourceLabel;
    const AgentProbe agent = parser.isSet(noAgentOpt) ? AgentProbe{} : probeAgent(sessionBus);
    const bool useAgent = agent.reachable;
    if (useAgent) {
        auto net = std::make_unique<DBusNetworkMonitor>(sessionBus);
        // Agent publishes one merged Capabilities list; let it ride on the
        // network proxy (probeAgent already fetched it). The connection proxy
        // reports empty; the union below recombines them.
        net->setAgentCapabilities(agent.capabilities);
        netMon  = std::move(net);
        connMon = std::make_unique<DBusConnectionMonitor>(sessionBus);
        sourceLabel = sessionBus ? QStringLiteral("agent (session)")
                                 : QStringLiteral("agent");
    } else {
#ifdef BACKEND_LINUX
        netMon  = std::make_unique<NetlinkMonitor>();
        connMon = std::make_unique<ConntrackMonitor>();
        sourceLabel = QStringLiteral("in-process");
#elif defined(BACKEND_BSD)
        netMon  = std::make_unique<qiftop::backend::bsd::BsdNetworkMonitor>();
        connMon = std::make_unique<qiftop::backend::bsd::BsdConnectionMonitor>();
        sourceLabel = QStringLiteral("in-process");
#else
        std::fprintf(stderr, "nqiftop: no capture backend on this platform\n");
        return 1;
#endif
    }

    // --- data pipeline (libqiftop aggregators) ---
    InterfaceAggregator  ifaceAgg;
    ConnectionAggregator connAgg;
    connAgg.setRateSmoothingMs(300);
    connAgg.setPollIntervalMs(pollMs);

    // Reverse-DNS resolver (client-side, async, cached). Wired but disabled
    // until the user enables "Resolve hostnames" in the settings modal.
    QtDnsResolver dnsResolver;
    connAgg.setDnsResolver(&dnsResolver);

    QObject::connect(netMon.get(),  &NetworkMonitor::statsUpdated,
                     &ifaceAgg, &InterfaceAggregator::updateStats);
    QObject::connect(connMon.get(), &ConnectionMonitor::connectionsUpdated,
                     &connAgg, &ConnectionAggregator::updateConnections);
    // Deep-pass attribution refinements (v0.4 §5): patch attribution columns
    // in place without disturbing the rate series.
    QObject::connect(connMon.get(), &ConnectionMonitor::connectionsAttributionRefined,
                     &connAgg, &ConnectionAggregator::applyAttributionPatch);

    // Keep the connection aggregator's notion of "our own addresses" current,
    // so direction inference + forwarded-flow detection (and therefore the
    // colour coding) work. Seed immediately from the platform, then refresh
    // from the live interface stats (CIDRs) as they change — like the GUI.
    auto hostAddrs = qiftop::platform::hostAddresses();
    connAgg.setLocalAddresses(std::move(hostAddrs.local));
    connAgg.setBroadcastAddresses(std::move(hostAddrs.broadcast));
    const auto refreshLocalAddrs = [&ifaceAgg, &connAgg] {
        qiftop::heuristics::LinkAddresses ours;
        for (const auto &r : ifaceAgg.rows())
            for (const QString &cidr : r.current.addresses)
                ours.add(cidr);
        if (ours.local.isEmpty())        // the source is gone, not our addresses
            return;
        connAgg.setLocalAddresses(std::move(ours.local));
        connAgg.setBroadcastAddresses(std::move(ours.broadcast));
    };
    QObject::connect(&ifaceAgg, &InterfaceAggregator::didReset, &app, refreshLocalAddrs);
    QObject::connect(&ifaceAgg, &InterfaceAggregator::rowsChanged, &app,
                     [refreshLocalAddrs](int, int) { refreshLocalAddrs(); });

    // --- ncurses + controller ---
    qiftop::tui::Screen screen;
    g_haveTermios = ::tcgetattr(STDIN_FILENO, &g_savedTermios) == 0;
    if (::isatty(STDERR_FILENO))
        qInstallMessageHandler(holdMessage);
    const auto releaseOnExit = qScopeGuard([&screen] {
        screen.shutdown();
        releaseMessages();
    });
    screen.init();
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&screen] { screen.shutdown(); });

    qiftop::tui::TuiApp tui(&screen, &ifaceAgg, &connAgg, sourceLabel,
                            parser.isSet(themeOpt) ? parser.value(themeOpt) : QString(),
                            parser.isSet(intervalOpt) ? pollMs : 0,
                            parser.isSet(viewOpt) ? parser.value(viewOpt) : QString(),
                            parser.isSet(groupOpt) ? parser.value(groupOpt) : QString());

    // Gate the optional Process/Container columns on the ACTIVE backend's wire
    // tokens — transport-neutral. The in-process Linux conntrack path
    // advertises none (no resolver) → columns stay hidden; in-process BSD
    // attributes → they light up just like the agent.
    const QStringList backendCaps =
        qiftop::backend::mergeCapabilities(netMon.get(), connMon.get());
    tui.setBackendInfo(useAgent, agent.version, backendCaps);

    if (!useAgent && agent.denied)
        tui.setSourceNotice(QStringLiteral(
            "The agent refused access: join the \"netdev\" group and log in again."));
    QObject::connect(netMon.get(), &NetworkMonitor::availableChanged, &tui, [&](bool available) {
        if (!available) {
            // Frozen numbers would look like live ones.
            tui.setSourceNotice(QStringLiteral(
                "The agent is not responding. Waiting for it to return\u2026"));
            ifaceAgg.updateStats({});
            connAgg.updateConnections({});
            return;
        }
        tui.setSourceNotice({});
        // A restarted agent may be another version with other features.
        const AgentProbe p = probeAgent(sessionBus);
        if (!p.reachable)
            return;
        if (auto *net = qobject_cast<DBusNetworkMonitor *>(netMon.get()))
            net->setAgentCapabilities(p.capabilities);
        tui.setBackendInfo(true, p.version,
                           qiftop::backend::mergeCapabilities(netMon.get(), connMon.get()));
    });
    QObject::connect(connMon.get(), &ConnectionMonitor::permissionDenied, &tui,
                     [&tui, useAgent](const QString &detail) {
        tui.setPermissionNotice(useAgent
            ? QStringLiteral("The agent may not read connections: %1").arg(detail)
            : QStringLiteral("Connections need root, or a running qiftop-agent."));
    });
    QObject::connect(connMon.get(), &ConnectionMonitor::accountingUnavailable, &tui,
                     [&tui](const QString &) {
        tui.setAccountingNotice(QStringLiteral(
            "The kernel is not counting bytes per connection "
            "(sysctl net.netfilter.nf_conntrack_acct=1)."));
    });
    QObject::connect(connMon.get(), &ConnectionMonitor::accountingRestored, &tui,
                     [&tui] { tui.setAccountingNotice({}); });
    QObject::connect(connMon.get(), &ConnectionMonitor::connectionsUpdated, &tui,
                     [&tui](const QList<Connection> &c) {
        if (!c.isEmpty()) tui.setPermissionNotice({});
    });

    // The monitors live here, so give the controller a way to push a new poll
    // interval (chosen at runtime in Settings) down to the data source. This
    // also syncs the source to the effective (persisted/CLI) interval now.
    tui.setPollApplier([&netMon, &connMon](int ms) {
        netMon->setPollIntervalMs(ms);
        connMon->setPollIntervalMs(ms);
        netMon->setDesiredIntervalMs(ms);
        connMon->setDesiredIntervalMs(ms);
    });

    // On-demand process details (exe/cmdline/cwd) for the Detail / group-info
    // window: bridge TuiApp → the monitor's GetProcessDetails RPC, and feed
    // async replies back into the controller's cache.
    tui.setProcessDetailsRequester([&connMon](qint32 pid) {
        connMon->requestProcessDetails(pid);
    });
    QObject::connect(connMon.get(), &ConnectionMonitor::processDetailsReady,
                     &tui, &qiftop::tui::TuiApp::onProcessDetails);

    // Runtime attribution-eagerness hint: the 'e' key cycles it; bridge the
    // request to the monitor (no-op on backends that don't honour it).
    tui.setAttributionEagernessRequester([&connMon](const QString &mode) {
        connMon->setDesiredAttributionEagerness(mode);
    });

    // Input: read raw bytes from stdin ourselves and let Screen decode keys,
    // rather than draining ncurses wgetch() from the notifier. wgetch() under
    // an external event loop is fragile — it returns ERR for both "no input"
    // and EOF (so a closed/redirected stdin spins the level-triggered notifier
    // at 100% CPU), and on FreeBSD ncursesw it fails to consume bytes at all.
    // A direct read() is portable and gives an unambiguous EOF (n == 0): an
    // interactive TUI whose input has closed should exit (top/htop behaviour).
    const auto drainKeys = [&screen, &tui](bool flush) {
        int ch;
        while ((ch = screen.keys().next(flush)) != ERR)
            tui.handleKey(ch);
    };
    // A lone ESC is the Escape key, unless the rest of a sequence follows; over
    // a slow link that can take a moment.
    QTimer escTimer;
    escTimer.setSingleShot(true);
    escTimer.setInterval(50);
    QObject::connect(&escTimer, &QTimer::timeout, &app, [&] { drainKeys(true); });
    QSocketNotifier stdinNotifier(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(
        &stdinNotifier, &QSocketNotifier::activated, &app,
        [&] {
            char buf[256];
            const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                screen.keys().feed(buf, static_cast<int>(n));
                drainKeys(false);
                if (screen.keys().pending())
                    escTimer.start();
                else
                    escTimer.stop();
                return;
            }
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                return;            // transient; wait for the next wakeup
            // n == 0 (EOF) or a hard error: stdin is gone — stop the notifier
            // so it can't re-fire on the dead fd, and exit.
            stdinNotifier.setEnabled(false);
            QCoreApplication::quit();
        });

    // --- signal-safe terminal restore + resize ---
    if (::pipe(g_sigPipe) == 0) {
        // Both ends non-blocking: the handler must never block in write(), and
        // the notifier's drain loop relies on read() returning EAGAIN once the
        // pipe is empty — a blocking read end would freeze the event loop
        // inside the callback after the first byte (resize hang + Ctrl-C hang).
        for (int fd : g_sigPipe) {
            int fl = ::fcntl(fd, F_GETFL, 0);
            if (fl != -1)
                ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            int fdfl = ::fcntl(fd, F_GETFD, 0);
            if (fdfl != -1)
                ::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
        }
        auto *sigNotifier = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [&] {
            unsigned char b;
            while (::read(g_sigPipe[0], &b, 1) > 0) {
                if (b == SIGWINCH) {
                    struct winsize ws{};
                    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col)
                        resizeterm(ws.ws_row, ws.ws_col);
                    tui.requestRedraw();
                } else {
                    screen.shutdown();
                    QCoreApplication::quit();
                }
            }
        });
        std::signal(SIGINT,   signalHandler);
        std::signal(SIGTERM,  signalHandler);
        std::signal(SIGHUP,   signalHandler);
        std::signal(SIGQUIT,  signalHandler);
        std::signal(SIGWINCH, signalHandler);
    }

    for (const int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGALRM})
        std::signal(sig, crashHandler);

    // Keep the agent warm (its idle manager needs periodic hints). Use the
    // controller's current interval so a runtime change is re-asserted.
    const auto warm = [&] {
        netMon->setDesiredIntervalMs(tui.pollIntervalMs());
        connMon->setDesiredIntervalMs(tui.pollIntervalMs());
        // Re-assert the persisted attribution-eagerness hint (same TTL as
        // cadence) so a non-default choice doesn't lapse to the agent default.
        const QString eager = tui.attributionEagerness();
        if (!eager.isEmpty())
            connMon->setDesiredAttributionEagerness(eager);
    };
    warm();
    auto *heartbeat = new QTimer(&app);
    heartbeat->setInterval(4000);
    QObject::connect(heartbeat, &QTimer::timeout, &app, warm);
    heartbeat->start();

    // Poll interval already applied to the monitors via setPollApplier above.
    netMon->start();
    connMon->start();

    exitGuard.rc = app.exec();
    ::alarm(0);
    return exitGuard.rc;
}
