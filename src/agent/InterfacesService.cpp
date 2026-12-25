#include "InterfacesService.h"

#include "FreshReply.h"
#include <QDBusConnection>
#include <QDBusMessage>

#include "IdleManager.h"
#include "backend/MonitorCapabilities.h"
#include "backend/NetworkMonitor.h"
#include "backend/ProcessResolver.h"

namespace qiftop::agent {

namespace {
// Bump alongside CMake `project(... VERSION ...)`. Read by clients via
// the standard Properties.Get to display "Connected to qiftop-agent vX"
// and gate optional feature use. Breaking wire changes still require a
// NetworkAgent2 interface (AGENTS.md §8); this is the *additive* contract
// version.
constexpr auto kAgentVersion = "0.8";
} // namespace

InterfacesService::InterfacesService(NetworkMonitor *monitor, QObject *parent)
    : QObject(parent)
    , m_monitor(monitor)
{
    m_reply = new FreshReply([this] { return QVariant::fromValue(m_last); }, this);
    connect(m_monitor, &NetworkMonitor::statsUpdated,
            this,      &InterfacesService::onStatsUpdated);
}

void InterfacesService::setIdleManager(IdleManager *idle)
{
    m_idle = idle;
    if (m_idle) {
        connect(m_idle, &IdleManager::cadenceChanged,
                this,   &InterfacesService::onCadenceChanged);
    }
}

void InterfacesService::setProcessResolver(backend::ProcessResolver *resolver)
{
    m_resolver = resolver;
}

QString InterfacesService::version() const
{
    return QString::fromLatin1(kAgentVersion);
}

QStringList InterfacesService::capabilities() const
{
    // Token grammar: lowercase, dash-separated. Add tokens here when a new
    // optional behaviour lands; never remove or rename. Clients gate
    // behaviour on token presence (defaulting to "off" when absent so
    // older agents still work).
    QStringList base = {
        QStringLiteral("cadence-hints"),     // SetDesiredIntervalMs supported
        QStringLiteral("cadence-signal"),    // CadenceChanged signal emitted
        QStringLiteral("name-owner-cleanup"),// hints dropped on peer disconnect
        QStringLiteral("monotonic-clock"),   // hint expiry uses CLOCK_MONOTONIC
        QStringLiteral("snapshot-cap"),      // ConnectionsChanged capped (top-N)
        QStringLiteral("iana-proto"),        // ConnectionDto.proto is IANA RFC 5237, not L4Proto enum
        QStringLiteral("direction-on-wire"), // ConnectionDto carries server-computed direction
        QStringLiteral("snapshot-timestamp"),// {Stats,Connections}Changed prefix payload with CLOCK_MONOTONIC ms
        QStringLiteral("ifindex"),           // InterfaceStatsDto/ConnectionDto carry kernel ifindex
        QStringLiteral("oper-state"),        // InterfaceStatsDto carries IF_OPER_* per RFC 2863
        QStringLiteral("link-errors"),       // InterfaceStatsDto carries rx/tx errors + drops
        QStringLiteral("tcp-state"),         // ConnectionDto carries conntrack TCP state (TcpState enum)
        QStringLiteral("attribution-reason"),// ConnectionDto.reason explains why a flow is/ isn't attributed
        QStringLiteral("on-demand-process-details"), // Connections.GetProcessDetails(pid) RPC available
        QStringLiteral("extended-protocols"),// SCTP, GRE, ESP, ... listed too; ICMP rows carry the echo id
        QStringLiteral("attribution-eagerness-hints"), // Connections.SetDesiredAttributionEagerness(s)->s honoured
    };
    if (m_asyncRefinement)
        base.append(QStringLiteral("attribution-async-refinement")); // Connections.AttributionChanged(t,a(...)) patches
    if (m_resolver) {
        // Merge resolver tokens (process-attribution, container-attribution,
        // netns-scan, ...) — append-only, never reordered, dedup against the
        // base list as a safety net.
        const auto resolverCaps = m_resolver->capabilities();
        for (const auto &tok : resolverCaps) {
            if (!base.contains(tok)) base.append(tok);
        }
        // v0.4 wire-level mirror of the resolver attribution capabilities:
        // clients gate the new ConnectionDto fields (pid/uid/comm + container
        // bulk + chain) on these tokens rather than poking at fields blindly.
        // Only advertise when the underlying resolver token is present, so
        // we never lie about data we don't actually populate. The mapping is
        // shared with the in-process ConntrackMonitor via attributionWireTokens
        // (AGENTS.md §4): chain-wire is a strict superset of leaf container
        // info, so it requires BOTH resolver tokens. Keep this in sync with
        // Application::start()'s wantChain computation.
        for (const auto &tok : backend::attributionWireTokens(resolverCaps)) {
            if (!base.contains(tok)) base.append(tok);
        }
    }
    return base;
}

dbus::InterfaceStatsDtoList InterfacesService::GetInterfaces()
{
    if (m_idle) m_idle->noteActivity();
    if (m_reply->defer(*this)) return {};
    return m_last;
}

void InterfacesService::SetDesiredIntervalMs(uint intervalMs)
{
    if (!m_idle) return;
    const QString sender = calledFromDBus() ? message().service() : QString();
    // See ConnectionsService::SetDesiredIntervalMs — only count accepted
    // hints as activity, so a peer rejected from the hint table can't
    // pin the agent at the active cadence indefinitely.
    if (m_idle->setClientHint(sender, static_cast<int>(intervalMs)))
        m_idle->noteActivity();
}

void InterfacesService::onStatsUpdated(const QList<InterfaceStats> &stats, qint64 sampleMs)
{
    if (sampleMs < 0) sampleMs = backend::monotonicMs();
    m_last = dbus::toDtos(stats);
    // From a poll that was running when polling paused: clients have just been
    // told that no data is coming.
    if (m_reply->isPaused()) return;
    emit StatsChanged(static_cast<qulonglong>(sampleMs), m_last);
    m_reply->setFresh();
}

void InterfacesService::onCadenceChanged(int ms)
{
    m_reply->setPaused(ms <= 0);
    emit CadenceChanged(static_cast<uint>(qMax(0, ms)));
}

} // namespace qiftop::agent
