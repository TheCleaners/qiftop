#include "AgentLink.h"

#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QTimer>

#include <array>
#include <atomic>

#include "util/Logging.h"

namespace qiftop::backend::dbus_client {

std::shared_ptr<AgentLink> AgentLink::get(bool sessionBus)
{
    thread_local std::array<std::weak_ptr<AgentLink>, 2> links;
    auto &slot = links[sessionBus ? 1 : 0];
    auto link = slot.lock();
    if (!link) {
        link = std::shared_ptr<AgentLink>(new AgentLink(sessionBus));
        slot = link;
    }
    return link;
}

AgentLink::AgentLink(bool sessionBus)
    : m_sessionBus(sessionBus)
{
    connectToBus();
    if (!bus().isConnected())
        retry();
}

AgentLink::~AgentLink() { QDBusConnection::disconnectFromBus(m_name); }

void AgentLink::connectToBus()
{
    static std::atomic_uint counter = 0;
    m_name = QStringLiteral("qiftop-agent-link-%1").arg(++counter);
    QDBusConnection::connectToBus(m_sessionBus ? QDBusConnection::SessionBus
                                               : QDBusConnection::SystemBus, m_name);
}

void AgentLink::reconnect()
{
    QDBusConnection::disconnectFromBus(m_name);
    connectToBus();
    if (!bus().isConnected()) {
        retry();
        return;
    }
    m_checking = false;
    emit reconnected();
}

void AgentLink::retry()
{
    m_checking = true;
    QTimer::singleShot(2000, this, &AgentLink::reconnect);
}

void AgentLink::check()
{
    if (m_checking) return;
    m_checking = true;
    if (!bus().isConnected()) { // calls would fail without the watcher noticing
        QTimer::singleShot(0, this, &AgentLink::reconnect);
        return;
    }
    const auto ping = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetId"));
    constexpr int kTimeoutMs = 2000;
    auto *watcher = new QDBusPendingCallWatcher(bus().asyncCall(ping, kTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (!w->isError()) { // it is the agent that hangs
            m_checking = false;
            return;
        }
        qCInfo(lcVerbose).noquote() << "bus connection lost, connecting anew:"
                                    << w->error().message();
        reconnect();
    });
}

} // namespace qiftop::backend::dbus_client
