#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QSet>

#include <optional>
#include <unordered_map>

#include "backend/SampleClock.h"
#include "backend/Connection.h"

class DnsResolver;

namespace qiftop::aggregate {

// Plain-QObject aggregator for the per-connection flow table: the 3-layer
// raw -> target(EMA) -> display(tween) rate-smoothing pipeline, UDP
// peer aggregation, DNS hostname resolution, direction inference, the
// adaptive throughput reference (windowed-max / cumulative-average), and
// stale-flow retention. Extracted from ConnectionModel so EVERY frontend
// (the Qt GUI's ConnectionModel, the ncurses nqiftop, a future exporter)
// shares one implementation with NO QAbstractItemModel / Widgets / QtGui
// dependency. It lives in libqiftop and emits GRANULAR change signals that
// a model adapter maps 1:1 onto begin/endInsertRows / begin/endRemoveRows /
// dataChanged, preserving exact view semantics.
//
// The Qt-Gui-specific rendering (colours, fonts, gauge painting) stays in
// the model/delegates and reads this aggregator's data + helpers.
class ConnectionAggregator : public QObject {
    Q_OBJECT

public:
    enum class ThroughputMaxMode : int { Windowed = 0, CumulativeAverage = 1 };
    enum class FlowEnd { Source, Destination };

    struct RateSample {
        qint64 timeMs;
        double rate;
    };

    struct Row {
        Connection current{};
        double  rxRate     = 0.0;   // smoothed (display, tweened)
        double  txRate     = 0.0;
        double  rxRaw      = 0.0;   // last raw rate from a real poll
        double  txRaw      = 0.0;
        double  rxTarget   = 0.0;   // EMA-smoothed target (animation endpoint)
        double  txTarget   = 0.0;
        double  rxAnimFrom = 0.0;   // tween start values, captured at each poll
        double  txAnimFrom = 0.0;
        qint64  rxAnimStartMs = 0;
        qint64  txAnimStartMs = 0;
        int     rxAnimDurMs   = 0;  // 0 = no animation in progress
        int     txAnimDurMs   = 0;
        qint64  lastSeenMs = 0;
        bool    stale      = false;
        // Window maximum: only samples no later one has reached, so the rates
        // fall from front (the maximum) to back.
        QList<RateSample> rxSamples;
        QList<RateSample> txSamples;
        double  rxSum   = 0.0;
        double  txSum   = 0.0;
        quint64 samples = 0;
    };

    explicit ConnectionAggregator(QObject *parent = nullptr);
    // Out of line so the private hash types stay inside libqiftop: an
    // implicit (inline) destructor would be emitted into every consumer.
    ~ConnectionAggregator() override;

    // False until two snapshots could be compared: rates are then just 0.
    [[nodiscard]] bool hasRates() const { return m_hasRates; }

    // --- computation / DNS settings (forwarded from the model setters) ---
    void setDnsResolver(DnsResolver *resolver);
    void setHostnameResolutionEnabled(bool enabled);
    void setLocalAddresses(QSet<QHostAddress> addrs);
    // Of the attached networks: traffic to them isn't forwarded.
    void setBroadcastAddresses(QSet<QHostAddress> addrs) { m_broadcastAddrs = std::move(addrs); }
    void setStaleRetentionMs(int ms)    { m_staleRetentionMs    = ms < 0 ? 0 : ms; }
    void setStaleRetentionMsUdp(int ms) { m_staleRetentionMsUdp = ms < 0 ? 0 : ms; }
    void setUdpAggregateByPeer(bool v);   // out of line: touches m_udpAgg
    void setResolveIfaceAddrsAsLocalhost(bool v);
    void setThroughputMaxMode(ThroughputMaxMode m);
    void setThroughputWindowMs(int ms);
    void setRateSmoothingMs(int ms) { m_rateSmoothingMs = ms < 0 ? 0 : ms; }
    void setPollIntervalMs(int ms)  { m_pollIntervalMs  = ms < 0 ? 0 : ms; }

    // --- query ---
    [[nodiscard]] int               rowCount() const { return static_cast<int>(m_rows.size()); }
    [[nodiscard]] const QList<Row> &rows() const { return m_rows; }
    [[nodiscard]] const Row        &rowAt(int i) const { return m_rows[i]; }
    [[nodiscard]] bool              resolveEnabled() const { return m_resolveEnabled; }

    // --- pure-ish derivation helpers (used by the model's data() and the TUI) ---
    [[nodiscard]] double  rxReference(const Row &r) const;
    [[nodiscard]] double  txReference(const Row &r) const;
    [[nodiscard]] bool    isForwardedFlow(const Connection &c) const;
    [[nodiscard]] QString displayHost(const QHostAddress &addr) const;
    [[nodiscard]] QString endpointText(const Endpoint &ep, L4Proto proto = L4Proto::Tcp) const;
    [[nodiscard]] QString protoLabel(const Connection &c) const;
    // Resolver cache lookup gated on resolution-enabled (empty otherwise).
    [[nodiscard]] QString cachedHostname(const QHostAddress &addr) const;
    // Context-menu copy helpers (row is an aggregator row index).
    [[nodiscard]] QString copyTextForEndpoint(int row, FlowEnd which) const;
    [[nodiscard]] QString copyTextForFlow(int row) const;
    [[nodiscard]] QString peerAddressText(int row) const;

public slots:
    // `sampleMs`: when the counters were read, see backend/SampleClock.h.
    void updateConnections(QList<Connection> connections,
                qint64 sampleMs = qiftop::backend::kUnstamped);
    void advanceSmoothing();

    // Apply an attribution-only patch (v0.4 §5 deep pass). For each entry,
    // find the live row by Connection::key and update ONLY its process /
    // container / chain / reason fields — never bytes, rates, or timestamps,
    // so a refinement arriving between polls can't perturb the rate series.
    // Non-matching keys (flow gone, or a UDP-aggregated row) are skipped.
    void applyAttributionPatch(const QList<Connection> &patch);

signals:
    // Granular signals a model adapter maps 1:1 onto the QAbstractItemModel
    // protocol. The aggregator emits *AboutTo* BEFORE mutating m_rows and the
    // completion signal AFTER, so a synchronous adapter brackets the mutation
    // exactly like begin/endInsertRows + begin/endRemoveRows expect.
    void rowsAboutToBeInserted(int first, int last);
    void rowsInserted();
    void rowsAboutToBeRemoved(int first, int last);
    void rowsRemoved();
    void rowsUpdated(int first, int last);
    // Coarse "repaint everything" for a settings change or a DNS resolution
    // (the rendered text depends on resolver state, not on row identity).
    void viewDataChanged();

private slots:
    void onResolved(const QHostAddress &addr, const QString &hostname);

private:
    [[nodiscard]] QString endpointCopyText(const Endpoint &ep, L4Proto proto) const;
    void requestResolution(const QHostAddress &addr);

    // Keyed by Connection::flowKey() (same identity as key(), no string
    // formatting — key() dominated the per-tick cost).
    QList<Row>                 m_rows;       // insertion order, not sorted
    QHash<FlowKey, qsizetype>  m_keyToIdx;
    QHash<FlowKey, Connection> m_prev;
    QElapsedTimer              m_elapsed;
    qint64                     m_lastElapsedMs = 0;
    qiftop::backend::SampleClock m_clock;
    bool                       m_hasRates = false;
    // The agent and the in-process backend list at most this many flows.
    static constexpr qsizetype kSnapshotCap = 4096;
    // Snapshots for which a new row isn't known to be a new flow.
    int                        m_newRowsUnknown = 0;

    struct Counters {
        quint64 rxBytes = 0, txBytes = 0, rxPackets = 0, txPackets = 0;
    };
    // A combined row: everything its members have added so far.
    struct UdpAggState {
        Counters   total;
        Counters   old;            // of `total`: moved before the previous snapshot
        qint64     lastSeenMs = 0;
        quint64    tick = 0;       // snapshot `snapshot` belongs to
        Connection snapshot;       // the row's, taken from its lead member
        quint16    snapshotPort = 0; // that member's own port
        quint16    leadPort = 0;     // the same in the previous snapshot
        bool       leadOwned = false;
    };
    struct UdpAggMember {
        Counters     now, before;  // `before`: in the previous snapshot
        // For a member that wasn't in the previous snapshot (isNew): what it had
        // moved by then, and whether that is certain.
        Counters     old;
        bool         isNew = true, oldKnown = false;
        quint64      tick = 0;
        qint64       lastSeenMs = 0;
        UdpAggState *row = nullptr;
    };
    struct FlowKeyHash {
        size_t operator()(const FlowKey &k) const noexcept { return qHash(k); }
    };
    // What this flow had moved when it was last listed under another key: its
    // direction, or which end is local, was judged differently then.
    [[nodiscard]] std::optional<Counters> countersUnderOtherKey(const FlowKey &k) const;
    [[nodiscard]] int staleRetentionMs(L4Proto proto) const
    {
        return proto == L4Proto::Udp ? m_staleRetentionMsUdp : m_staleRetentionMs;
    }
    QList<Connection> combineByPeer(const QList<Connection> &connections, qint64 nowMs);

    // Members are one flat table, not one per row: a server's row usually has
    // a single member, and there can be thousands of rows.
    std::unordered_map<FlowKey, UdpAggState, FlowKeyHash> m_udpAgg; // stable addresses
    QHash<FlowKey, UdpAggMember> m_udpMembers;
    QHash<FlowKey, Counters>     m_combined; // this snapshot's combined rows: `old`
    quint64    m_tick = 0;
    qsizetype  m_nextNameCheck = 0;

    DnsResolver *m_resolver       = nullptr;
    bool         m_resolveEnabled = false;
    int          m_staleRetentionMs    = 15'000;
    int          m_staleRetentionMsUdp = 60'000;
    bool         m_udpAggregateByPeer  = true;
    bool         m_aliasIfaceAddrsAsLocalhost = true;
    ThroughputMaxMode m_maxMode        = ThroughputMaxMode::Windowed;
    int          m_windowMs            = 30'000;
    int          m_rateSmoothingMs     = 0;
    int          m_pollIntervalMs      = 1000;
    quint16      m_ephemeralLow  = 32768;
    quint16      m_ephemeralHigh = 60999;
    QSet<QHostAddress> m_loopbackAddrs;
    QSet<QHostAddress> m_localAddrs;
    QSet<QHostAddress> m_broadcastAddrs;
};

} // namespace qiftop::aggregate
