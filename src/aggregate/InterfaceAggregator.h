#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>

#include "backend/SampleClock.h"
#include "backend/NetworkMonitor.h"

namespace qiftop::aggregate {

// Plain-QObject aggregator for per-interface stats. Owns the rate
// computation (delta bytes / delta time) and the sorted row set so that
// EVERY frontend (the Qt GUI's NetworkModel, the ncurses nqiftop, a future
// exporter) shares one implementation instead of re-deriving it. It has NO
// QAbstractItemModel / Widgets dependency — it lives in libqiftop and emits
// coarse change signals that a model adapter translates into begin/endReset
// + dataChanged.
class InterfaceAggregator : public QObject {
    Q_OBJECT

public:
    struct Row {
        InterfaceStats current{};
        double rxRate = 0.0; // bytes/sec
        double txRate = 0.0; // bytes/sec
    };

    explicit InterfaceAggregator(QObject *parent = nullptr);

    [[nodiscard]] int               rowCount() const { return static_cast<int>(m_rows.size()); }
    [[nodiscard]] const QList<Row> &rows() const { return m_rows; }
    [[nodiscard]] const Row        &rowAt(int i) const { return m_rows[i]; }

    // Current rates of the whole host. Traffic of a container, VM or VPN passes
    // its veth/bridge/tunnel AND the network card, so summing everything counts
    // it several times: only network cards count, unless there are none in use
    // (e.g. inside a container).
    struct Totals { double rxRate = 0.0; double txRate = 0.0; };
    [[nodiscard]] Totals totals() const;

    // False until two snapshots could be compared: rates are then just 0.
    [[nodiscard]] bool hasRates() const { return m_hasRates; }

public slots:
    // `sampleMs`: when the counters were read, see backend/SampleClock.h.
    void updateStats(QList<InterfaceStats> stats,
                qint64 sampleMs = qiftop::backend::kUnstamped);

signals:
    // Emitted around an add/remove of interfaces (row set identity changed).
    // A model adapter maps these to beginResetModel()/endResetModel().
    void aboutToReset();
    void didReset();
    // Emitted when existing rows' values changed in place (rate/total refresh)
    // without the row set changing. Maps to dataChanged() over [first,last].
    void rowsChanged(int first, int last);

private:
    QList<Row>                     m_rows; // sorted by name
    QHash<QString, InterfaceStats> m_prev;
    QElapsedTimer                  m_elapsed;
    qiftop::backend::SampleClock   m_clock;
    bool                           m_hasRates = false;
};

} // namespace qiftop::aggregate
