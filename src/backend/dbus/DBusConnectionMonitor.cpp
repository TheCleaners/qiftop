#include "DBusConnectionMonitor.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>

#include <algorithm>
#include <limits>
#include <utility>

#include "backend/ProcessDetails.h"
#include "AgentLink.h"
#include "dbus/Types.h"
#include "util/Logging.h"

namespace qiftop::backend::dbus_client {

namespace {
constexpr auto kService = "org.qiftop.NetworkAgent1";
constexpr auto kPath    = "/org/qiftop/NetworkAgent1/Connections";
constexpr auto kIface   = "org.qiftop.NetworkAgent1.Connections";
} // namespace

DBusConnectionMonitor::DBusConnectionMonitor(bool useSessionBus, QObject *parent)
    : ConnectionMonitor(parent)
    , m_link(AgentLink::get(useSessionBus))
{
    connect(m_link.get(), &AgentLink::reconnected, this, [this] {
        if (!m_started) return;
        subscribe();
        requestState();
    });
}

DBusConnectionMonitor::~DBusConnectionMonitor() { DBusConnectionMonitor::stop(); }

void DBusConnectionMonitor::start()
{
    if (m_started) return;
    m_started = true;
    subscribe();
    requestState();
}

void DBusConnectionMonitor::subscribe()
{
    auto conn = m_link->bus();
    conn.connect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("ConnectionsChanged"),
                 this, SLOT(onConnectionsChanged(QDBusMessage)));
    conn.connect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("PermissionDenied"),
                 this, SLOT(onPermissionDenied(QString)));
    conn.connect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("AttributionEagernessChanged"),
                 this, SLOT(onAttributionEagernessChanged(QString)));
    conn.connect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("AttributionChanged"),
                 this, SLOT(onAttributionChanged(QDBusMessage)));
    conn.connect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("AccountingChanged"),
                 this, SLOT(onAccountingChanged(bool)));
    // A new agent only reports changes, and its state may differ from the old
    // one's. (GetConnections also makes it repeat PermissionDenied.)
    delete m_watcher;
    m_watcher = new QDBusServiceWatcher(QString::fromLatin1(kService), conn,
                                            QDBusServiceWatcher::WatchForRegistration, this);
    connect(m_watcher, &QDBusServiceWatcher::serviceRegistered, this,
            [this] { requestState(); });
}

void DBusConnectionMonitor::requestState()
{
    m_gotSignal = false;
    requestInitialSnapshot();
    requestAccountingState();
    if (m_desiredMs > 0)
        sendDesiredIntervalAsync(m_desiredMs);
    if (!m_desiredEagerness.isEmpty())
        setDesiredAttributionEagerness(m_desiredEagerness);
}

void DBusConnectionMonitor::setDesiredIntervalMs(int ms)
{
    ms = std::max(ms, 0);
    m_desiredMs = ms;
    if (m_started)
        sendDesiredIntervalAsync(ms);
}

void DBusConnectionMonitor::sendDesiredIntervalAsync(int ms)
{
    auto conn = m_link->bus();
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("SetDesiredIntervalMs"));
    call << QVariant::fromValue<quint32>(static_cast<quint32>(ms));
    // No answer may mean that our bus connection is dead.
    if (!conn.isConnected()) {
        m_link->check();
        return;
    }
    constexpr int kReplyTimeoutMs = 5000;
    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(call, kReplyTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusError::ErrorType err = w->error().type();
        if (err == QDBusError::NoReply || err == QDBusError::Timeout
            || err == QDBusError::TimedOut || err == QDBusError::Disconnected)
            m_link->check();
    });
}

void DBusConnectionMonitor::requestProcessDetails(qint32 pid)
{
    if (pid <= 0) return;
    auto conn = m_link->bus();
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("GetProcessDetails"));
    call << QVariant::fromValue<quint32>(static_cast<quint32>(pid));
    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                QDBusPendingReply<qiftop::dbus::ProcessDetailsDto> reply = *w;
                if (reply.isError()) {
                    qCInfo(lcVerbose) << "GetProcessDetails failed:"
                                      << reply.error().message();
                    return;
                }
                const auto d = reply.value();
                backend::ProcessDetails out;
                out.pid              = (d.pid <= quint32(std::numeric_limits<qint32>::max()))
                                           ? qint32(d.pid) : 0;
                out.uid              = d.uid;
                out.comm             = d.comm;
                out.exe              = d.exe;
                out.cmdline          = d.cmdline;
                out.cwd              = d.cwd;
                out.startTimeJiffies = d.startTimeJiffies;
                emit processDetailsReady(out);
            });
}

void DBusConnectionMonitor::setDesiredAttributionEagerness(const QString &mode)
{
    // Remember the request so a restart re-asserts it (mirrors m_desiredMs).
    m_desiredEagerness = mode;
    if (!m_started) return;
    auto conn = m_link->bus();
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("SetDesiredAttributionEagerness"));
    call << mode;
    // Fire-and-forget: the resulting effective mode arrives via the
    // AttributionEagernessChanged signal (or the property). We don't block
    // on the string return.
    conn.asyncCall(call);
}

void DBusConnectionMonitor::onAttributionEagernessChanged(const QString &mode)
{
    emit attributionEagernessChanged(mode);
}

void DBusConnectionMonitor::stop()
{
    if (!m_started) return;
    m_started = false;
    delete std::exchange(m_watcher, nullptr);
    auto conn = m_link->bus();
    conn.disconnect(QString::fromLatin1(kService), QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface), QStringLiteral("ConnectionsChanged"),
                    this, SLOT(onConnectionsChanged(QDBusMessage)));
    conn.disconnect(QString::fromLatin1(kService), QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface), QStringLiteral("PermissionDenied"),
                    this, SLOT(onPermissionDenied(QString)));
    conn.disconnect(QString::fromLatin1(kService), QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface),
                    QStringLiteral("AttributionEagernessChanged"),
                    this, SLOT(onAttributionEagernessChanged(QString)));
    conn.disconnect(QString::fromLatin1(kService), QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface),
                    QStringLiteral("AttributionChanged"),
                    this, SLOT(onAttributionChanged(QDBusMessage)));
    conn.disconnect(QString::fromLatin1(kService),
                 QString::fromLatin1(kPath),
                 QString::fromLatin1(kIface),
                 QStringLiteral("AccountingChanged"),
                 this, SLOT(onAccountingChanged(bool)));
}

void DBusConnectionMonitor::requestInitialSnapshot()
{
    auto conn = m_link->bus();
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("GetConnections"));
    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ErrorMessage) {
                    qCWarning(lcVerbose).noquote()
                        << "DBusConnectionMonitor: GetConnections failed:"
                        << reply.errorMessage();
                    return;
                }
                // Demarshal the RAW reply rather than QDBusPendingReply<T>:
                // an OLDER agent's shorter struct has a D-Bus signature that
                // won't match our registered ConnectionDtoList type, so Qt's
                // typed reply would reject it outright ("unexpected reply
                // signature"). Reading the raw QDBusArgument routes through the
                // append-only-tolerant operator>> instead (mirrors the
                // ConnectionsChanged signal path). Future-proofs new client +
                // old agent without an interface bump.
                const auto args = reply.arguments();
                if (args.isEmpty()) return;
                QDBusArgument arg = args.at(0).value<QDBusArgument>();
                qiftop::dbus::ConnectionDtoList list;
                arg >> list;
                // Cached by the agent, possibly long ago; and once a signal has
                // come in there is nothing left to gain from it.
                if (!m_gotSignal)
                    emit connectionsUpdated(qiftop::dbus::fromDtos(list), kUnknownAge);
            });
}

void DBusConnectionMonitor::onConnectionsChanged(const QDBusMessage &msg)
{
    const auto args = msg.arguments();
    // v0.3 wire layout: (t monotonicMs, a(...) conns). Pre-0.3 agents only
    // emit the array; index defensively so a pre-0.3 agent doesn't crash a
    // new client (the version probe is what gates the bus name anyway).
    QDBusArgument arg;
    qint64 sampleMs = kUnstamped;
    if (args.size() >= 2) {
        sampleMs = qint64(args.at(0).toULongLong());
        arg = args.at(1).value<QDBusArgument>();
    } else if (args.size() == 1)
        arg = args.at(0).value<QDBusArgument>();
    else
        return;
    qiftop::dbus::ConnectionDtoList list;
    arg >> list;
    m_gotSignal = true;
    emit connectionsUpdated(qiftop::dbus::fromDtos(list), sampleMs);
}

void DBusConnectionMonitor::onAttributionChanged(const QDBusMessage &msg)
{
    // Same (t monotonicMs, a(...) conns) layout as ConnectionsChanged, but the
    // rows are an attribution-only patch — emit on the refinement signal so the
    // aggregator updates attribution columns without touching the rate series.
    const auto args = msg.arguments();
    QDBusArgument arg;
    if (args.size() >= 2)
        arg = args.at(1).value<QDBusArgument>();
    else if (args.size() == 1)
        arg = args.at(0).value<QDBusArgument>();
    else
        return;
    qiftop::dbus::ConnectionDtoList list;
    arg >> list;
    if (!list.isEmpty())
        emit connectionsAttributionRefined(qiftop::dbus::fromDtos(list));
}

void DBusConnectionMonitor::requestAccountingState()
{
    auto call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kService), QString::fromLatin1(kPath),
        QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    call << QString::fromLatin1(kIface) << QStringLiteral("AccountingEnabled");
    auto *watcher = new QDBusPendingCallWatcher(m_link->bus().asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusPendingReply<QDBusVariant> reply = *w;
                if (!reply.isError())
                    onAccountingChanged(reply.value().variant().toBool());
            });
}

void DBusConnectionMonitor::onAccountingChanged(bool enabled)
{
    if (enabled == m_accountingOk) return;
    m_accountingOk = enabled;
    if (enabled)
        emit accountingRestored();
    else
        emit accountingUnavailable(tr("the agent could not enable kernel flow "
                                      "accounting (net.netfilter.nf_conntrack_acct)"));
}

void DBusConnectionMonitor::onPermissionDenied(const QString &detail)
{
    emit permissionDenied(detail);
}

} // namespace qiftop::backend::dbus_client
