#include "DBusNetworkMonitor.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <algorithm>
#include <utility>

#include "AgentLink.h"
#include "dbus/Types.h"
#include "util/Logging.h"

namespace qiftop::backend::dbus_client {

namespace {
constexpr auto kService = "org.qiftop.NetworkAgent1";
constexpr auto kPath    = "/org/qiftop/NetworkAgent1/Interfaces";
constexpr auto kIface   = "org.qiftop.NetworkAgent1.Interfaces";
} // namespace

DBusNetworkMonitor::DBusNetworkMonitor(bool useSessionBus, QObject *parent)
    : NetworkMonitor(parent)
    , m_link(AgentLink::get(useSessionBus))
{
    connect(m_link.get(), &AgentLink::reconnected, this, [this] {
        if (!m_started) return;
        m_ownerGone = false; // the hint's reply tells
        subscribe();
        requestState();
    });
}

DBusNetworkMonitor::~DBusNetworkMonitor() { DBusNetworkMonitor::stop(); }

void DBusNetworkMonitor::start()
{
    if (m_started) return;
    m_started = true;
    subscribe();
    requestState();
}

void DBusNetworkMonitor::subscribe()
{
    auto conn = m_link->bus();
    const bool ok = conn.connect(QString::fromLatin1(kService),
                                 QString::fromLatin1(kPath),
                                 QString::fromLatin1(kIface),
                                 QStringLiteral("StatsChanged"),
                                 this,
                                 SLOT(onStatsChanged(QDBusMessage)));
    if (!ok) {
        qCWarning(lcVerbose) << "DBusNetworkMonitor: failed to subscribe to StatsChanged";
    }
    // Best-effort: pre-Capabilities agents don't emit CadenceChanged, but
    // subscribing is harmless — we just never get any signals.
    const bool okCad = conn.connect(QString::fromLatin1(kService),
                                    QString::fromLatin1(kPath),
                                    QString::fromLatin1(kIface),
                                    QStringLiteral("CadenceChanged"),
                                    this,
                                    SLOT(onAgentCadenceChanged(QDBusMessage)));
    if (!okCad) {
        qCWarning(lcVerbose) << "DBusNetworkMonitor: failed to subscribe to CadenceChanged";
    }
    delete m_watcher;
    m_watcher = new QDBusServiceWatcher(QString::fromLatin1(kService), conn,
                                        QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString &, const QString &, const QString &newOwner) {
                onAgentOwnerChanged(!newOwner.isEmpty());
            });
}

void DBusNetworkMonitor::requestState()
{
    m_gotSignal = false;
    requestInitialSnapshot();
    if (m_desiredMs > 0)
        sendDesiredIntervalAsync(m_desiredMs);
}

void DBusNetworkMonitor::stop()
{
    if (!m_started) return;
    m_started = false;
    delete std::exchange(m_watcher, nullptr);
    auto conn = m_link->bus();
    conn.disconnect(QString::fromLatin1(kService),
                    QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface),
                    QStringLiteral("StatsChanged"),
                    this, SLOT(onStatsChanged(QDBusMessage)));
    conn.disconnect(QString::fromLatin1(kService),
                    QString::fromLatin1(kPath),
                    QString::fromLatin1(kIface),
                    QStringLiteral("CadenceChanged"),
                    this, SLOT(onAgentCadenceChanged(QDBusMessage)));
}

void DBusNetworkMonitor::onAgentOwnerChanged(bool present)
{
    if (present) {
        // A new process: it knows nothing of our hint.
        requestState();
    }
    m_ownerGone = !present;
    if (!present && !m_available)
        return; // said so already
    m_available = present;
    emit availableChanged(present);
}

void DBusNetworkMonitor::requestInitialSnapshot()
{
    auto conn = m_link->bus();
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("GetInterfaces"));
    auto pending = conn.asyncCall(call);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage reply = w->reply();
                if (reply.type() == QDBusMessage::ErrorMessage) {
                    qCWarning(lcVerbose).noquote()
                        << "DBusNetworkMonitor: GetInterfaces failed:"
                        << reply.errorMessage();
                    return;
                }
                // Demarshal the raw reply (not QDBusPendingReply<T>) so an
                // older agent's shorter struct still decodes via the
                // append-only-tolerant operator>> rather than being rejected
                // on a signature mismatch. Mirrors DBusConnectionMonitor.
                const auto args = reply.arguments();
                if (args.isEmpty()) return;
                QDBusArgument arg = args.at(0).value<QDBusArgument>();
                qiftop::dbus::InterfaceStatsDtoList list;
                arg >> list;
                // Cached by the agent, possibly long ago; and once a signal has
                // come in there is nothing left to gain from it.
                if (!m_gotSignal)
                    emit statsUpdated(qiftop::dbus::fromDtos(list), kUnknownAge);
            });
}

void DBusNetworkMonitor::onStatsChanged(const QDBusMessage &msg)
{
    const auto args = msg.arguments();
    // v0.3 wire layout: (t monotonicMs, a(...) stats). Older agents only
    // emit the array; tolerate both during alpha rollover.
    QDBusArgument arg;
    qint64 sampleMs = kUnstamped;
    if (args.size() >= 2) {
        sampleMs = qint64(args.at(0).toULongLong());
        arg = args.at(1).value<QDBusArgument>();
    } else if (args.size() == 1)
        arg = args.at(0).value<QDBusArgument>();
    else
        return;
    qiftop::dbus::InterfaceStatsDtoList list;
    arg >> list;
    m_gotSignal = true;
    setAvailable(true);
    emit statsUpdated(qiftop::dbus::fromDtos(list), sampleMs);
}

void DBusNetworkMonitor::onAgentCadenceChanged(const QDBusMessage &msg)
{
    const auto args = msg.arguments();
    if (args.isEmpty()) return;
    // The DBus signature is 'u'; Qt unmarshals to quint32 in a QVariant.
    bool ok = false;
    const int ms = static_cast<int>(args.first().toUInt(&ok));
    if (!ok) return;
    emit agentCadenceChanged(ms);
}

void DBusNetworkMonitor::setDesiredIntervalMs(int ms)
{
    ms = std::max(ms, 0);
    m_desiredMs = ms;
    if (m_started)
        sendDesiredIntervalAsync(ms);
}

void DBusNetworkMonitor::sendDesiredIntervalAsync(int ms)
{
    auto conn = m_link->bus();
    if (!conn.isConnected()) { // a call would fail without the watcher noticing
        setAvailable(false);
        m_link->check();
        return;
    }
    auto call = QDBusMessage::createMethodCall(QString::fromLatin1(kService),
                                               QString::fromLatin1(kPath),
                                               QString::fromLatin1(kIface),
                                               QStringLiteral("SetDesiredIntervalMs"));
    call << QVariant::fromValue<quint32>(static_cast<quint32>(ms));
    // Frontends repeat the hint every few seconds, which makes its reply a
    // sign of life: an agent that hangs keeps its bus name.
    constexpr int kReplyTimeoutMs = 5000;
    auto *watcher = new QDBusPendingCallWatcher(conn.asyncCall(call, kReplyTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusError::ErrorType err = w->error().type();
                const bool answered = err != QDBusError::NoReply && err != QDBusError::Timeout
                                   && err != QDBusError::TimedOut
                                   && err != QDBusError::ServiceUnknown
                                   // The bus itself went away; no watcher tells us.
                                   && err != QDBusError::Disconnected;
                setAvailable(answered);
                if (!answered)
                    m_link->check();
            });
}

void DBusNetworkMonitor::setAvailable(bool available)
{
    // Without a bus name, only the name's return counts.
    if (m_ownerGone || m_available == available)
        return;
    m_available = available;
    emit availableChanged(available);
}

} // namespace qiftop::backend::dbus_client
