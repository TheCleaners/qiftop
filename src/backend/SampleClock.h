#pragma once

#include <QtGlobal>

#include <chrono>

// When a snapshot's counters were read. Monitors pass it along with every
// snapshot so rates are computed from sampling times, not from when a message
// happened to be delivered.
namespace qiftop::backend {

// No sampling time known (older agent): the arrival time has to do.
inline constexpr qint64 kUnstamped = -1;
// Counters of unknown age, e.g. an agent's cached Get*() reply. Fine to show,
// but a rate must not be computed against them.
inline constexpr qint64 kUnknownAge = -2;

// Monotonic milliseconds. Only differences between values from the same
// process are meaningful.
[[nodiscard]] inline qint64 monotonicMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Turns successive sample stamps into the time between them.
class SampleClock {
public:
    // Milliseconds since the previous sample, or 0 when there is nothing valid
    // to compare with: first sample, unknown age, or a restarted agent.
    [[nodiscard]] qint64 advance(qint64 sampleMs, qint64 arrivalMs)
    {
        if (sampleMs == kUnknownAge) {
            m_last = -1;
            return 0;
        }
        const bool   stamped = sampleMs >= 0;
        const qint64 now     = stamped ? sampleMs : arrivalMs;
        const qint64 delta   = (m_last >= 0 && stamped == m_stamped && now > m_last)
                             ? now - m_last : 0;
        m_last    = now;
        m_stamped = stamped;
        return delta;
    }

private:
    qint64 m_last    = -1;
    bool   m_stamped = false;
};

} // namespace qiftop::backend
