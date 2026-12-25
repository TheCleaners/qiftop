#pragma once

#include <QDBusConnection>
#include <QObject>
#include <QString>

#include <memory>

namespace qiftop::backend::dbus_client {

// The bus connection the agent's data arrives on, shared by the monitors of a
// thread. It isn't QDBusConnection::systemBus(), which can't be replaced: when
// the program doesn't process messages for long enough (stopped, blocked
// terminal), the bus may close the connection, and Qt never reads from it again
// once libdbus' limit for unprocessed messages (63 MB) has been reached.
class AgentLink : public QObject {
    Q_OBJECT

public:
    [[nodiscard]] static std::shared_ptr<AgentLink> get(bool sessionBus);
    ~AgentLink() override;

    [[nodiscard]] QDBusConnection bus() const { return QDBusConnection(m_name); }

    // To be called when the agent doesn't answer. Asks the bus itself for a sign
    // of life, and connects anew if there is none, trying until it succeeds.
    void check();

signals:
    // Subscriptions, watchers and hints have to be set up again.
    void reconnected();

private:
    explicit AgentLink(bool sessionBus);
    void connectToBus();
    void reconnect();
    void retry();

    bool    m_sessionBus;
    bool    m_checking = false;
    QString m_name;
};

} // namespace qiftop::backend::dbus_client
