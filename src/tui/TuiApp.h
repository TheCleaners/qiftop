#pragma once

#include <QObject>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>

#include <functional>
#include <optional>

#include "tui/Screen.h"
#include "tui/TuiFormat.h"
#include "util/ConnectionFilter.h"
#include "aggregate/InterfaceAggregator.h"
#include "aggregate/ConnectionAggregator.h"
#include "backend/ProcessDetails.h"

class QTimer;

namespace qiftop::aggregate {
class InterfaceAggregator;
class ConnectionAggregator;
} // namespace qiftop::aggregate

namespace qiftop::tui {

// Controller for the ncurses frontend: owns the view/sort/scroll state, drives
// a throttled redraw + the rate-smoothing tick, and translates key input into
// state changes. It reads the libqiftop aggregators and asks Screen to paint.
class TuiApp : public QObject {
    Q_OBJECT

public:
    TuiApp(Screen *screen,
           aggregate::InterfaceAggregator  *ifaceAgg,
           aggregate::ConnectionAggregator *connAgg,
           QString sourceLabel,
           const QString &themeName,
           int pollMs,
           const QString &viewName = {},   // CLI override: "interfaces"/"connections"
           const QString &groupName = {},  // CLI override: off/interface/process/container
           QObject *parent = nullptr);

    // Called by main's QSocketNotifier after draining curses input.
    void handleKey(int key);

    // Schedule a throttled repaint (coalesces bursts of change signals).
    void requestRedraw();

    // Install a callback that applies a new poll interval (ms) to the data
    // source (the monitors live in main). Applies the current interval once.
    void setPollApplier(std::function<void(int)> fn);
    [[nodiscard]] int pollIntervalMs() const { return m_pollMs; }

    // Install a callback that requests on-demand process details (exe / cmdline
    // / cwd) for a pid from the agent — the monitor lives in main, mirroring
    // setPollApplier. main feeds replies back via onProcessDetails().
    void setProcessDetailsRequester(std::function<void(qint32)> fn);
    // Runtime attribution-eagerness hint requester — main owns the monitor and
    // forwards the string to Connections.SetDesiredAttributionEagerness. The
    // 'e' key cycles the value; main re-asserts it on the heartbeat.
    void setAttributionEagernessRequester(std::function<void(QString)> fn);
    [[nodiscard]] QString attributionEagerness() const { return m_attributionEagerness; }
    // Async reply from the agent's GetProcessDetails(pid): cache + repaint so
    // an open Detail / group-info overlay fills in exe/cmdline/cwd live.
    void onProcessDetails(const qiftop::backend::ProcessDetails &d);

    // Tell the controller which backend it's reading and what the agent
    // advertises. Mirrors MainWindow::setBackendInfo: caps gate the optional
    // Process/Container columns (empty caps / in-process ⇒ columns hidden).
    void setBackendInfo(bool usingAgent, const QString &version,
                        const QStringList &caps);

    // Standing problems, shown on the last line until they are over (empty =
    // over). The source stopped answering / may not read connections / counts
    // no bytes per connection.
    void setSourceNotice(const QString &text)     { setNotice(m_sourceNotice, text); }
    void setPermissionNotice(const QString &text) { setNotice(m_permissionNotice, text); }
    void setAccountingNotice(const QString &text) { setNotice(m_accountingNotice, text); }

private:
    // A single declarative, runtime-adjustable preference. value() renders the
    // current value; adjust(dir) changes it (dir = -1 left, +1 right/activate).
    // This keeps the settings modal extensible — add a row, not a switch case.
    struct SettingItem {
        QString                  label;
        QString                  help;
        std::function<QString()> value;
        std::function<void(int)> adjust;
    };

    void  doRedraw();
    Frame buildFrame();
    void  buildModal(Frame &f) const;          // fill f.modal for the open overlay
    void  buildSettingItems();                 // (re)build the declarative list
    void  applyPollInterval();                 // push m_pollMs to agg/timer/source
    void  handleSettingsKey(int key);          // key routing while Settings open
    void  handleFieldsKey(int key);            // key routing while Fields open
    void  handleInfoKey(int key);              // key routing while Help/About open
    void  handleDetailKey(int key);            // key routing while a row Detail is open
    void  openDetail();                        // open the Detail overlay for the cursor row
    // Ask for fresh details of `pid`, unless a request is under way.
    void  ensureProcessDetails(qint32 pid);
    void  exportCurrentView(const QString &explicitPath = QString()); // write CSV
    void  promptExportFilename();              // start the "save as" prompt (W)
    void  flashMessage(const QString &msg);    // transient footer status (cleared on a timer)
    void  applyAggregatorSettings();           // push flags into the aggregator
    void  loadSettings();                      // restore view/sort/toggles/theme
    void  saveSettings() const;                // persist them (QSettings)
    void  onDataChanged(View view);            // data-driven redraw (paused-aware)
    void  setNotice(QString &slot, const QString &text);
    [[nodiscard]] QString currentNotice() const;
    void  setView(View v);
    void  setGroupBy(GroupBy g);
    void  updateSmoothTimer();                 // runs only while it changes the screen
    [[nodiscard]] const qiftop::backend::ProcessDetails *detailsFor(const Connection &c) const;
    void  handleFilterKey(int key);            // key routing while editing a filter
    void  handleExportKey(int key);            // key routing while typing a filename
    void  commitFilter();                      // parse m_filterDraft -> m_filterExpr

    Screen                           *m_screen   = nullptr;
    aggregate::InterfaceAggregator   *m_ifaceAgg = nullptr;
    aggregate::ConnectionAggregator  *m_connAgg  = nullptr;
    QString                           m_sourceLabel;

    QList<Theme> m_themes;
    int          m_themeIdx = 0;

    View m_view = View::Connections;
    ColumnId m_ifaceSortField = ColumnId::Interface; bool m_ifaceSortDesc = false; // name asc
    ColumnId m_connSortField  = ColumnId::RxRate;    bool m_connSortDesc  = true;  // RX rate desc
    int  m_ifaceScroll  = 0;
    int  m_connScroll   = 0;
    int  m_ifaceCursor  = 0;  // selected row (index into displayed rows)
    int  m_connCursor   = 0;

    // The active sort field for the current view (read/write helpers so the key
    // handlers don't repeat the view branch).
    [[nodiscard]] ColumnId currentSortField() const
    { return m_view == View::Interfaces ? m_ifaceSortField : m_connSortField; }
    void setCurrentSortField(ColumnId id)
    { (m_view == View::Interfaces ? m_ifaceSortField : m_connSortField) = id; }

    // Which optional Connections columns are EFFECTIVE right now: AND of the
    // agent's wire capability, the user preference, and the grouped-redundancy
    // rule (Process hidden when grouped By Process, etc.). Interfaces => none.
    [[nodiscard]] OptionalColumns effectiveOptionalColumns() const;
    // The columns Screen renders + cellsForConnection consumes this frame.
    [[nodiscard]] QList<Column> activeColumns() const;
    // The full Fields-overlay column list, annotated with hideable/available/
    // visible state from caps + preference (includes hidden optional columns).
    [[nodiscard]] QList<Column> overlayColumns() const;
    void cycleSortField();                  // s: advance sort to the next active column
    void cycleAttributionEagerness();       // e: cycle agent attribution eagerness hint
    void toggleOptionalColumn(ColumnId id); // Space in Fields: flip a show pref

    // Per displayed row of the active view, rebuilt each buildFrame: whether the
    // row is a cursor-landable target, whether it's a group header, its stable
    // identity key (flows) and the group key it belongs to. Drives cursor
    // navigation, the Detail overlay, and group collapse/expand.
    struct RowRef {
        bool    header = false;     // true for a group header row
        FlowKey flow;               // flow identity (connections)
        QString iface;              // interface name (interfaces)
        QString groupKey;           // owning group key (headers and members)
        [[nodiscard]] bool sameAs(const RowRef &o) const
        {
            return header == o.header && iface == o.iface && flow == o.flow
                && (!header || groupKey == o.groupKey);
        }
    };
    QList<RowRef> m_rowRefs;
    void moveCursor(int delta);
    // The row the user selected. The cursor stays on it, at the same height on
    // the screen, however the rows are re-sorted. Unset while the cursor rests
    // on the first row, which then simply shows whatever comes first.
    std::optional<RowRef> m_ifaceAnchor;
    std::optional<RowRef> m_connAnchor;
    [[nodiscard]] int cursorRow() const
    { return m_view == View::Interfaces ? m_ifaceCursor : m_connCursor; }
    [[nodiscard]] const RowRef *cursorRef() const;
    void cursorToTop();           // Connections: the row set changed
    [[nodiscard]] int bodyHeight() const;

    // Group keys the user has collapsed (Connections view, when grouped). Keyed
    // by the same group key buildFrame buckets on, so collapse survives the
    // per-tick frame rebuild. Cleared when the grouping mode changes.
    QSet<QString> m_collapsedGroups;
    void collapseAtCursor();      // h/Left: fold the cursor's group
    void expandAtCursor();        // l/Right on a collapsed header: unfold
    void toggleCollapseAtCursor();// Enter/Space on a header: fold/unfold
    [[nodiscard]] bool cursorOnHeader() const;

    // Detail overlay target: the stable key + view of the row whose details are
    // shown. Rebuilt live each frame from the current rows so rates stay fresh.
    RowRef  m_detailRow;
    View    m_detailView = View::Connections;
    // When the Detail overlay shows a GROUP header (Enter on a header) rather
    // than a flow (m_detailRow.header): the grouping mode it was opened in.
    GroupBy m_detailGroupBy = GroupBy::None;

    // Modal overlays (only one open at a time). Settings = runtime toggles,
    // Fields = top-style sort-column selector, Help/About = read-only info,
    // Detail = the per-row inspector (replaces inline expansion).
    enum class Overlay { None, Settings, Fields, Help, About, Detail };
    Overlay m_overlay = Overlay::None;
    int  m_settingsSel    = 0;
    int  m_fieldsSel      = 0;
    int  m_infoScroll     = 0;   // Help / About / Detail
    bool scrollInfo(int key);    // PgUp/PgDn/Home/End; false = not a scroll key

    // Runtime-toggleable settings (the modal). Defaults mirror main.cpp's
    // initial aggregator wiring (smoothing on @ 300ms, UDP-by-peer on).
    bool m_gaugeEnabled   = true;
    bool m_dnsEnabled     = false;
    bool m_udpAggregate   = true;
    bool m_smoothing      = true;
    GroupBy m_groupBy     = GroupBy::None;
    bool m_directionColors = true;   // colour rows by flow direction
    // When true (default), changing the sort sorts rows WITHIN each group and
    // keeps the group order fixed at first-appearance order; when false, groups
    // are ordered by the sort column's aggregate (loudest group first). Mirrors
    // the GUI's Settings::sortWithinGroups.
    bool m_sortWithinGroups = true;
    // Optional attribution columns (Connections). Default ON like the GUI, but
    // effective only when the ACTIVE backend advertises the matching wire
    // capability and the column isn't made redundant by the active grouping.
    bool m_showProcessColumn   = true;
    bool m_showContainerColumn = true;
    // Backend + capability state, set by main via setBackendInfo(). m_backendCaps
    // is the transport-neutral union of the active backend's tokens (agent proxy
    // OR in-process): the in-process Linux conntrack path reports none so the
    // optional columns stay hidden, while in-process BSD attributes and lights
    // them up — no agent-presence axis.
    bool        m_usingAgent = false;
    QStringList m_backendCaps;
    bool        m_procWire   = false; // backendCaps has process-attribution-wire
    bool        m_contWire   = false; // backendCaps has container-attribution-wire
    int  m_pollMs         = 1000;
    std::function<void(int)> m_applyPollMs;  // set by main (owns the monitors)
    // On-demand process details (exe/cmdline/cwd), fetched lazily from the
    // agent and cached by pid. Requester set by main (owns the monitor).
    std::function<void(qint32)> m_requestDetails;
    // Runtime attribution-eagerness ("" = no hint / agent default), persisted
    // and re-asserted by main's heartbeat. Requester set by main.
    QString                     m_attributionEagerness;
    std::function<void(QString)> m_requestEagerness;
    QHash<qint32, qiftop::backend::ProcessDetails> m_procDetails;
    QHash<qint32, QElapsedTimer> m_detailsRequested; // under way since
    QList<SettingItem> m_settings;           // declarative settings model

    // Pause: freeze live updates so the snapshot can be read.
    bool m_paused = false;
    // Snapshot captured at pause time. While paused we render from this frozen
    // copy, not the live aggregator, so the view does not shift/resort as data
    // keeps arriving in the background (a key-driven redraw would otherwise
    // re-read the mutated live rows and move the cursor row out from under us).
    QList<aggregate::InterfaceAggregator::Row>  m_frozenIfaceRows;
    aggregate::InterfaceAggregator::Totals      m_frozenTotals;
    QList<aggregate::ConnectionAggregator::Row> m_frozenConnRows;

    // Transient one-line status (e.g. "Exported 42 flows to ..."), shown in
    // the footer and cleared after a few seconds by m_flashTimer.
    QString  m_flashMsg;
    QTimer  *m_flashTimer = nullptr;

    // Filter (Connections view): a live ConnectionFilter mini-language query.
    bool                  m_filterEditing = false;
    QString               m_filterDraft;   // text being typed
    bool                  m_exportPrompt  = false; // "save as" filename prompt (W)
    QString               m_exportDraft;   // filename being typed
    QString               m_exportExisting; // file the user was warned about
    QString               m_filterText;    // committed text
    qiftop::filter::ExprPtr m_filterExpr;  // parsed (null = match-all)
    QString               m_filterError;   // last parse error (empty = ok)

    QString m_sourceNotice, m_permissionNotice, m_accountingNotice;

    // Command-line values hold for this run: they are saved only once the
    // user picks something else.
    std::optional<int>     m_cliTheme;
    std::optional<int>     m_cliPollMs;
    std::optional<View>    m_cliView;
    std::optional<GroupBy> m_cliGroup;

    QTimer *m_redrawTimer = nullptr; // single-shot throttle
    QTimer *m_smoothTimer = nullptr; // advanceSmoothing tick
    bool    m_redrawPending = false;
};

} // namespace qiftop::tui
