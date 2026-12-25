#pragma once

#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QList>
#include <QTimer>
#include <QVariant>

#include <functional>
#include <utility>

namespace qiftop::agent {

// Holds back Get*() replies while the cached snapshot is out of date (polling
// was paused, or the agent has only just started) until the poll that the call
// itself triggers has delivered. Answers with what there is after kMaxWaitMs,
// so a monitor that can't produce data never leaves a caller hanging.
class FreshReply : public QObject {
public:
    static constexpr int kMaxWaitMs = 500;   // clients probe with a 1 s timeout
    static constexpr int kMaxWaiting = 64;

    FreshReply(std::function<QVariant()> current, QObject *parent)
        : QObject(parent), m_current(std::move(current))
    {
        m_timeout.setSingleShot(true);
        QObject::connect(&m_timeout, &QTimer::timeout, this, [this] { flush(); });
    }

    // A poll that was still running when polling paused delivers afterwards;
    // that snapshot must not pass for a fresh one hours later.
    void setPaused(bool paused)
    {
        m_paused = paused;
        if (paused) m_fresh = false;
    }
    void setFresh()
    {
        if (m_paused) return;
        m_fresh = true;
        flush();
    }

    [[nodiscard]] bool isFresh() const { return m_fresh; }
    [[nodiscard]] bool isPaused() const { return m_paused; }

    // True when the reply was deferred; the slot's return value is then unused.
    [[nodiscard]] bool defer(const QDBusContext &ctx)
    {
        if (m_fresh || !ctx.calledFromDBus() || m_waiting.size() >= kMaxWaiting)
            return false;
        ctx.setDelayedReply(true);
        m_waiting.append({ctx.connection(), ctx.message()});
        if (!m_timeout.isActive())
            m_timeout.start(kMaxWaitMs);
        return true;
    }

private:
    void flush()
    {
        m_timeout.stop();
        const auto waiting = std::exchange(m_waiting, {});
        for (const auto &[bus, call] : waiting)
            bus.send(call.createReply(m_current()));
    }

    std::function<QVariant()> m_current;
    QList<std::pair<QDBusConnection, QDBusMessage>> m_waiting;
    QTimer m_timeout;
    bool   m_fresh = false;
    bool   m_paused = false;
};

} // namespace qiftop::agent
