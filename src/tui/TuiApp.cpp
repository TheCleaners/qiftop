#include "tui/TuiApp.h"

#include "aggregate/ConnectionAggregator.h"
#include "aggregate/InterfaceAggregator.h"
#include "backend/PlatformInfo.h"
#include "util/Exportable.h"
#include "util/Exporter.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QSysInfo>
#include <QTextBoundaryFinder>
#include <QtGlobal>
#include <QTimer>

#include <algorithm>
#include <limits>

// ncurses last (KEY_* constants); after Qt to avoid macro clashes.
#include "tui/Curses.h"
#include "tui/KeyDecoder.h"

namespace qiftop::tui {

namespace {
constexpr int kRedrawThrottleMs = 33; // ~30 fps cap
constexpr int kFlashMs          = 4000; // transient status visible duration
constexpr qint64 kDetailsTimeoutMs = 3000; // then ask again
constexpr auto kRepoUrl = "https://github.com/TheCleaners/qiftop";

QString endpointText(const Endpoint &e, L4Proto proto)
{
    QString host = e.address.toString();
    if (!l4proto::hasPorts(proto))
        return host;
    return e.isIPv6() ? QStringLiteral("[%1]:%2").arg(host, QString::number(e.port))
                      : QStringLiteral("%1:%2").arg(host, QString::number(e.port));
}

// Backspace: remove what the user sees as one character.
void chopCharacter(QString &s)
{
    QTextBoundaryFinder f(QTextBoundaryFinder::Grapheme, s);
    f.toEnd();
    s.truncate(std::max<qsizetype>(0, f.toPreviousBoundary()));
}

// Exportable adapter over a snapshot of connection aggregator rows. Numeric
// columns return real numbers so the CSV is analysable; util::exporter::toCsv
// guards against spreadsheet formula injection in text fields.
class ConnRowsExportable : public Exportable {
public:
    explicit ConnRowsExportable(QList<aggregate::ConnectionAggregator::Row> rows)
        : m_rows(std::move(rows)) {}
    QStringList exportHeaders() const override
    {
        return {QStringLiteral("proto"), QStringLiteral("local"),
                QStringLiteral("remote"), QStringLiteral("iface"),
                QStringLiteral("rx_rate"), QStringLiteral("tx_rate"),
                QStringLiteral("rx_bytes"), QStringLiteral("tx_bytes"),
                QStringLiteral("comm"), QStringLiteral("pid"),
                QStringLiteral("uid"), QStringLiteral("container_runtime"),
                QStringLiteral("container")};
    }
    int exportRowCount() const override { return int(m_rows.size()); }
    QVariantList exportRow(int row) const override
    {
        const auto &r = m_rows.at(row);
        const Connection &c = r.current;
        const QString container = c.container.valid()
            ? (c.container.name.isEmpty() ? c.container.id : c.container.name)
            : QString();
        return {l4ProtoToString(c.proto), endpointText(c.local, c.proto), endpointText(c.remote, c.proto),
                c.iface, r.rxRaw, r.txRaw,
                static_cast<qulonglong>(c.rxBytes), static_cast<qulonglong>(c.txBytes),
                c.process.valid() ? c.process.comm : QString(),
                c.process.valid() ? QVariant(c.process.pid) : QVariant(),
                c.process.valid() ? QVariant(static_cast<qint64>(c.process.uid)) : QVariant(),
                c.container.runtime, container};
    }
private:
    QList<aggregate::ConnectionAggregator::Row> m_rows;
};

// Exportable adapter over a snapshot of interface aggregator rows.
class IfaceRowsExportable : public Exportable {
public:
    explicit IfaceRowsExportable(QList<aggregate::InterfaceAggregator::Row> rows)
        : m_rows(std::move(rows)) {}
    QStringList exportHeaders() const override
    {
        return {QStringLiteral("iface"), QStringLiteral("up"),
                QStringLiteral("rx_rate"), QStringLiteral("tx_rate"),
                QStringLiteral("rx_bytes"), QStringLiteral("tx_bytes")};
    }
    int exportRowCount() const override { return int(m_rows.size()); }
    QVariantList exportRow(int row) const override
    {
        const auto &r = m_rows.at(row);
        return {r.current.name, r.current.isUp ? 1 : 0, r.rxRate, r.txRate,
                static_cast<qulonglong>(r.current.rxBytes),
                static_cast<qulonglong>(r.current.txBytes)};
    }
private:
    QList<aggregate::InterfaceAggregator::Row> m_rows;
};

QList<int> displayedConnectionIndices(const QList<aggregate::ConnectionAggregator::Row> &rows,
                                      const aggregate::ConnectionAggregator &agg,
                                      ColumnId sortField,
                                      bool sortDesc,
                                      const qiftop::filter::ExprPtr &filterExpr)
{
    const QList<int> order = sortedConnectionIndices(rows, sortField, sortDesc);
    QList<int> matched;
    matched.reserve(order.size());
    for (int i : order) {
        if (!filterExpr) {
            matched << i;
            continue;
        }
        const auto &row = rows[i];
        const Connection &c = row.current;
        const qiftop::filter::Context ctx{
            c, row.rxRate, row.txRate,
            agg.cachedHostname(c.local.address),
            agg.cachedHostname(c.remote.address),
        };
        if (qiftop::filter::matches(filterExpr, ctx))
            matched << i;
    }
    return matched;
}

QList<aggregate::ConnectionAggregator::Row>
rowsForIndices(const QList<aggregate::ConnectionAggregator::Row> &rows,
               const QList<int> &indices)
{
    QList<aggregate::ConnectionAggregator::Row> out;
    out.reserve(indices.size());
    for (int i : indices)
        if (!rows[i].stale)              // closed, only shown a little longer
            out << rows[i];
    return out;
}

// What the user typed as a file name: "~/", and ".csv" when there is no suffix.
QString expandedPath(QString path)
{
    if (path == QLatin1String("~") || path.startsWith(QLatin1String("~/")))
        path.replace(0, 1, QDir::homePath());
    if (!QFileInfo(path).fileName().contains(QLatin1Char('.')))
        path += QStringLiteral(".csv");
    return path;
}

QString uniqueExportPath(const QString &baseName, const QString &stamp)
{
    QDir dir = QDir::current();
    QString name = QStringLiteral("%1-%2.csv").arg(baseName, stamp);
    if (!dir.exists(name))
        return dir.absoluteFilePath(name);

    for (int n = 1; ; ++n) {
        name = QStringLiteral("%1-%2-%3.csv").arg(baseName, stamp).arg(n);
        if (!dir.exists(name))
            return dir.absoluteFilePath(name);
    }
}
}


TuiApp::TuiApp(Screen *screen,
               aggregate::InterfaceAggregator  *ifaceAgg,
               aggregate::ConnectionAggregator *connAgg,
               QString sourceLabel,
               const QString &themeName,
               int pollMs,
               const QString &viewName,
               const QString &groupName,
               QObject *parent)
    : QObject(parent)
    , m_screen(screen)
    , m_ifaceAgg(ifaceAgg)
    , m_connAgg(connAgg)
    , m_sourceLabel(std::move(sourceLabel))
{
    m_themes = builtinThemes();

    // Restore persisted state first, then let explicit command-line options
    // (--theme, -i/--interval, --view, --group) override the saved values.
    loadSettings();
    if (!themeName.isEmpty()) {
        for (int i = 0; i < m_themes.size(); ++i) {
            if (m_themes[i].name.compare(themeName, Qt::CaseInsensitive) == 0) {
                m_themeIdx = i;
                m_cliTheme = i;
                break;
            }
        }
    }
    if (pollMs > 0) {                        // explicit CLI interval wins
        m_pollMs = std::clamp(pollMs, 100, 10000);
        m_cliPollMs = m_pollMs;
    }
    if (!viewName.isEmpty()) {
        const QString v = viewName.trimmed().toLower();
        if (v.startsWith(QLatin1Char('i')))
            m_view = View::Interfaces;
        else if (v.startsWith(QLatin1Char('c')))
            m_view = View::Connections;
        m_cliView = m_view;
    }
    if (!groupName.isEmpty()) {
        const GroupBy g = groupByFromName(groupName);
        if (g != GroupBy::Count) {           // ignore an unrecognised token
            m_groupBy = g;
            m_cliGroup = g;
        }
    }
    if (m_screen)
        m_screen->setTheme(m_themes[m_themeIdx]);
    applyAggregatorSettings();   // push restored DNS/UDP/smoothing toggles
    buildSettingItems();         // declarative settings model (uses restored state)

    // Persist on any exit path (q, SIGINT, SIGTERM all route through quit()).
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
            this, [this] { saveSettings(); });

    m_redrawTimer = new QTimer(this);
    m_redrawTimer->setSingleShot(true);
    connect(m_redrawTimer, &QTimer::timeout, this, &TuiApp::doRedraw);

    // Transient footer status (export confirmations etc.), auto-cleared.
    m_flashTimer = new QTimer(this);
    m_flashTimer->setSingleShot(true);
    connect(m_flashTimer, &QTimer::timeout, this, [this] {
        m_flashMsg.clear();
        requestRedraw();
    });

    // Smoothing tick: advance the display tween toward the EMA target between
    // polls (mirrors the GUI). The aggregator emits rowsUpdated -> redraw.
    m_smoothTimer = new QTimer(this);
    m_smoothTimer->setInterval(std::max(100, m_pollMs / 4));
    connect(m_smoothTimer, &QTimer::timeout, this,
            [this] { if (m_connAgg) m_connAgg->advanceSmoothing(); });
    updateSmoothTimer();

    // Any data change -> coalesced repaint (suppressed while paused).
    connect(m_ifaceAgg, &aggregate::InterfaceAggregator::didReset,
            this, [this] { onDataChanged(View::Interfaces); });
    connect(m_ifaceAgg, &aggregate::InterfaceAggregator::rowsChanged,
            this, [this](int, int) { onDataChanged(View::Interfaces); });
    connect(m_connAgg, &aggregate::ConnectionAggregator::rowsInserted,
            this, [this] { onDataChanged(View::Connections); });
    connect(m_connAgg, &aggregate::ConnectionAggregator::rowsRemoved,
            this, [this] { onDataChanged(View::Connections); });
    connect(m_connAgg, &aggregate::ConnectionAggregator::rowsUpdated,
            this, [this](int, int) { onDataChanged(View::Connections); });
    connect(m_connAgg, &aggregate::ConnectionAggregator::viewDataChanged,
            this, [this] { onDataChanged(View::Connections); });

    requestRedraw();
}

void TuiApp::requestRedraw()
{
    if (m_redrawPending)
        return;
    m_redrawPending = true;
    m_redrawTimer->start(kRedrawThrottleMs);
}

void TuiApp::doRedraw()
{
    m_redrawPending = false;
    if (m_screen)
        m_screen->render(buildFrame());
}

void TuiApp::handleKey(int key)
{
    if (m_overlay == Overlay::Settings) {
        handleSettingsKey(key);
        return;
    }
    if (m_overlay == Overlay::Fields) {
        handleFieldsKey(key);
        return;
    }
    if (m_overlay == Overlay::Help || m_overlay == Overlay::About) {
        handleInfoKey(key);
        return;
    }
    if (m_overlay == Overlay::Detail) {
        handleDetailKey(key);
        return;
    }
    if (m_filterEditing) {
        handleFilterKey(key);
        return;
    }
    if (m_exportPrompt) {
        handleExportKey(key);
        return;
    }

    bool &sortDesc = (m_view == View::Interfaces) ? m_ifaceSortDesc : m_connSortDesc;
    const int bodyH = std::max(1, bodyHeight());

    switch (key) {
    case 'q':
    case 'Q':
        if (m_screen) m_screen->shutdown();
        QCoreApplication::quit();
        return;
    case 'S':
    case KEY_F(2):
        m_overlay = Overlay::Settings;
        break;
    case 'f':
    case 'F':
        // Start the Fields overlay on the current sort field's row.
        m_fieldsSel = std::max(0, visualIndexForColumn(overlayColumns(), currentSortField()));
        m_overlay = Overlay::Fields;
        break;
    case '?':
    case KEY_F(1):
        m_overlay = Overlay::Help;
        m_infoScroll = 0;
        break;
    case 'a':
    case 'A':
        m_overlay = Overlay::About;
        m_infoScroll = 0;
        break;
    case 'e':
    case 'E':
        cycleAttributionEagerness();
        break;
    case 'p':
    case 'P':
        m_paused = !m_paused;
        if (m_paused) {
            // Freeze the current view; the aggregators keep updating live so
            // unpausing shows fresh data.
            if (m_ifaceAgg) {
                m_frozenIfaceRows = m_ifaceAgg->rows();
                m_frozenTotals    = m_ifaceAgg->totals();
            }
            if (m_connAgg)  m_frozenConnRows  = m_connAgg->rows();
        } else {
            m_frozenIfaceRows.clear();
            m_frozenConnRows.clear();
        }
        updateSmoothTimer();
        break;
    case 'w':
        exportCurrentView();           // auto-named, timestamped file
        break;
    case 'W':
        promptExportFilename();         // prompt for a filename ("save as")
        break;
    case '/':
        setView(View::Connections);     // the filter applies to connections
        m_filterEditing = true;
        m_filterDraft = m_filterText;   // edit the current filter in place
        break;
    case 27: // Esc — clear an active filter
        if (m_view == View::Connections && !m_filterText.isEmpty()) {
            m_filterText.clear();
            m_filterExpr.reset();
            cursorToTop();
        } else {
            return; // nothing to do; no repaint
        }
        break;
    case '\t':
    case KEY_BTAB:
        setView(m_view == View::Interfaces ? View::Connections : View::Interfaces);
        break;
    case '1':
        setView(View::Interfaces);
        break;
    case '2':
        setView(View::Connections);
        break;
    case 's':
        cycleSortField();
        break;
    case 'r':
    case 'R':
        sortDesc = !sortDesc;
        break;
    case 'z':
    case 'Z':
        if (!m_themes.isEmpty()) {
            m_themeIdx = (m_themeIdx + 1) % m_themes.size();
            if (m_screen)
                m_screen->setTheme(m_themes[m_themeIdx]);
        }
        break;
    case 'g':
        if (m_view != View::Connections) {
            flashMessage(QStringLiteral("Grouping applies to connections (Tab switches)"));
            return;
        }
        setGroupBy(static_cast<GroupBy>((static_cast<int>(m_groupBy) + 1)
                                        % static_cast<int>(GroupBy::Count)));
        break;
    // --- current-line cursor: vim + arrow navigation ---
    case 'k':
    case KEY_UP:
        moveCursor(-1);
        break;
    case 'j':
    case KEY_DOWN:
        moveCursor(+1);
        break;
    case 'G':                       // vim: jump to bottom
    case KEY_END:
        moveCursor(std::numeric_limits<int>::max() / 2);
        break;
    case 4:                         // Ctrl-D: half page down
        moveCursor(bodyH / 2);
        break;
    case 21:                        // Ctrl-U: half page up
        moveCursor(-bodyH / 2);
        break;
    case KEY_PPAGE:
    case 2:                         // Ctrl-B: page up (vim/less pager)
        moveCursor(-bodyH);
        break;
    case KEY_NPAGE:
    case 6:                         // Ctrl-F: page down (vim/less pager)
        moveCursor(bodyH);
        break;
    case KEY_HOME:
        moveCursor(-(std::numeric_limits<int>::max() / 2));
        break;
    // --- open detail / expand-collapse a group ---
    case '\n':
    case '\r':
    case KEY_ENTER:
        // On a group header, open the group-info window; on a flow row, the
        // per-flow inspector. (Fold/unfold stays on h/l and Space.)
        openDetail();
        break;
    case ' ':
        // Space is the quick fold toggle on a header; the inspector on a flow.
        if (cursorOnHeader())
            toggleCollapseAtCursor();
        else
            openDetail();
        break;
    case 'l':
    case KEY_RIGHT:
        // Expand a collapsed group header; otherwise open the detail inspector.
        if (cursorOnHeader())
            expandAtCursor();
        else
            openDetail();
        break;
    case 'h':
    case KEY_LEFT:
        collapseAtCursor(); // fold the cursor's group (header or member)
        break;
    case KEY_RESIZE:
        break; // Screen reads the new size on the next render
    default:
        return; // ignore unknown keys without a repaint
    }
    requestRedraw();
}

Frame TuiApp::buildFrame()
{
    Frame f;
    f.tabs        = {QStringLiteral("Interfaces"), QStringLiteral("Connections")};
    f.activeTab   = (m_view == View::Interfaces) ? 0 : 1;
    f.columns     = activeColumns();
    // When grouped, advertise the grouping mode in the (always-present) first
    // column header instead of a bare "Flow" — the rows are bucketed by it.
    // The Column identity used for sorting is unchanged (this only re-labels
    // the displayed header text).
    if (m_view == View::Connections && m_groupBy != GroupBy::None && !f.columns.isEmpty())
        f.columns[0].title = QStringLiteral("Flow \u00b7 by %1").arg(groupByName(m_groupBy));

    QList<double> rates;       // combined rate per displayed row (for the gauge)
    double maxRate = 0.0;
    double aggRx = 0.0, aggTx = 0.0;

    m_rowRefs.clear();

    // Deferred cell formatting (PERF #12): build a lightweight PLAN of the
    // displayed rows and accumulate the cheap per-row data (rates, roles,
    // refs, gauge) for ALL of them — the gauge scale and the scrollbar need
    // the full list — but format the expensive cells for ONLY the visible
    // window once the scroll offset is known. cellsForConnection() /
    // cellsForInterface() (per-row rate/address/DNS formatting) are the hot
    // part; on a list far taller than the viewport this skips thousands of
    // format calls per redraw. Output is byte-identical to formatting every
    // row: Screen only ever reads f.rows[scrollOffset .. +bodyHeight).
    struct PlannedRow {
        int         src = -1;       // index into *iRows / *cRows; -1 = group header
        bool        indent = false; // grouped member row (leading "  ")
        int         group = -1;     // index into summaries (used when src < 0)
    };
    QList<PlannedRow> plan;
    QList<GroupSummary> summaries;
    QList<int> groupSizes;
    const int width = m_screen ? m_screen->cols() : 0;
    f.colWidths = layoutColumns(f.columns, width > 0 ? width : 200, currentSortField());
    const QList<aggregate::InterfaceAggregator::Row>*  iRows = nullptr;
    const QList<aggregate::ConnectionAggregator::Row>* cRows = nullptr;

    if (m_view == View::Interfaces) {
        f.sortCol  = visualIndexForColumn(f.columns, m_ifaceSortField);
        f.sortDesc = m_ifaceSortDesc;
        const auto &rows = m_paused ? m_frozenIfaceRows : m_ifaceAgg->rows();
        iRows = &rows;
        const QList<int> order =
            sortedInterfaceIndices(rows, m_ifaceSortField, m_ifaceSortDesc);
        for (int i : order) {
            const auto &row = rows[i];
            plan       << PlannedRow{i, false};
            f.rowRoles << rowRoleForInterface(row);
            const double cr = combinedRate(row);
            rates << cr;
            // As in the GUI, a busy loopback doesn't shrink everyone's gauge.
            if (!row.current.isLoopback)
                maxRate = std::max(maxRate, cr);
            m_rowRefs << RowRef{false, {}, row.current.name, {}};
        }
        // Not the sum of the rows: most traffic passes more than one of them.
        const auto totals = m_paused ? m_frozenTotals : m_ifaceAgg->totals();
        aggRx = totals.rxRate;
        aggTx = totals.txRate;
    } else {
        f.sortCol  = visualIndexForColumn(f.columns, m_connSortField);
        f.sortDesc = m_connSortDesc;
        const auto &rows = m_paused ? m_frozenConnRows : m_connAgg->rows();
        cRows = &rows;
        const QList<int> matched =
            displayedConnectionIndices(rows, *m_connAgg, m_connSortField,
                                       m_connSortDesc, m_filterExpr);

        // Direction colours can be disabled (a customization point): fall back
        // to Normal, but still mark stale rows so they read as dimmed.
        const auto connRole = [this](const aggregate::ConnectionAggregator::Row &r) {
            if (m_directionColors)
                return rowRoleForConnection(*m_connAgg, r);
            return r.stale ? Role::Stale : Role::Normal;
        };

        if (m_groupBy == GroupBy::None) {
            for (int i : matched) {
                const auto &row = rows[i];
                plan       << PlannedRow{i, false};
                f.rowRoles << connRole(row);
                const double cr = combinedRate(row);
                rates << cr;
                maxRate = std::max(maxRate, cr);
                aggRx += row.rxRate;
                aggTx += row.txRate;
                m_rowRefs << RowRef{false, row.current.flowKey(), {}, {}};
            }
        } else {
            // Bucket by group key. Members within a bucket inherit `matched`'s
            // order, so rows inside a group are always sorted by the active
            // column regardless of the group-ordering policy below.
            QList<QString> firstSeen;          // keys in matched (sorted) order
            QHash<QString, QList<int>> buckets;
            for (int i : matched) {
                const QString k = groupKeyFor(m_groupBy, rows[i].current);
                if (!buckets.contains(k))
                    firstSeen << k;
                buckets[k] << i;
            }

            // Per-group aggregates + the smallest source index (its stable
            // first-appearance position — the source list is key-sorted, so
            // this order is independent of the active row sort). Built in
            // firstSeen order; orderedGroupIndices() then picks the display
            // order per the sortWithinGroups policy.
            summaries.reserve(firstSeen.size());
            for (const QString &k : std::as_const(firstSeen)) {
                const QList<int> &members = buckets[k];
                GroupSummary gs;
                gs.minSrc = members.first();
                for (int i : members) {
                    gs.rxRate  += rows[i].rxRate;
                    gs.txRate  += rows[i].txRate;
                    gs.rxBytes += rows[i].current.rxBytes;
                    gs.txBytes += rows[i].current.txBytes;
                    gs.minSrc   = std::min(gs.minSrc, i);
                }
                gs.label = groupLabelFor(m_groupBy, rows[members.first()].current);
                summaries << gs;
                groupSizes << int(members.size());
            }

            const QList<int> gorder = orderedGroupIndices(
                summaries, m_connSortField, m_connSortDesc, m_sortWithinGroups);

            for (int oi : gorder) {
                const QString &k = firstSeen[oi];
                const QList<int> &members = buckets[k];
                const GroupSummary &gs = summaries[oi];
                const double grx = gs.rxRate, gtx = gs.txRate;
                // Group header row: aggregated, and a landable cursor target so
                // it can be folded/unfolded.
                const bool collapsed = m_collapsedGroups.contains(k);
                plan << PlannedRow{-1, false, oi};
                f.rowRoles << Role::GroupHeader;
                const double gcr = grx + gtx;
                rates << gcr;
                maxRate = std::max(maxRate, gcr);
                aggRx += grx;
                aggTx += gtx;
                m_rowRefs << RowRef{true, {}, {}, k};
                // Member rows (indented), unless the group is collapsed.
                if (collapsed)
                    continue;
                for (int i : members) {
                    const auto &row = rows[i];
                    plan       << PlannedRow{i, true};
                    f.rowRoles << connRole(row);
                    const double cr = combinedRate(row);
                    rates << cr;
                    maxRate = std::max(maxRate, cr);
                    m_rowRefs << RowRef{false, row.current.flowKey(), {}, k};
                }
            }
        }
    }

    // Row-spanning bandwidth gauge: a full-width row maps to a "nice" round
    // scale >= the loudest row (iftop's ruler). Each row gets a [0,1]
    // fraction that Screen paints as a background fill behind the text.
    const double scale = niceScale(maxRate);
    if (m_gaugeEnabled) {
        for (double cr : rates)
            f.rowGauge << gaugeFraction(cr, scale);
    }

    // Summary, longest first; Screen shows the first that fits. Rates have a
    // fixed width so that the text doesn't move as the digits change.
    constexpr int kSumW = 12; // fits "999.99 MiB/s" / "1023.9 KiB/s"
    const QString rates2 = QStringLiteral("\u03a3 %1\u2193 %2\u2191")
        .arg(util::formatByteRate(aggRx).rightJustified(kSumW),
             util::formatByteRate(aggTx).rightJustified(kSumW));
    const QString scaleText = QStringLiteral(" \u00b7 \u2264%1")
        .arg(util::formatByteRate(scale).leftJustified(kSumW));
    const QString paused = m_paused ? QStringLiteral("\u23f8 PAUSED") : QString();
    const QString sep = QStringLiteral(" \u00b7 ");
    const QString src = m_paused ? paused + sep + m_sourceLabel : m_sourceLabel;
    f.summary = {rates2 + scaleText + sep + src, rates2 + sep + src};
    if (m_paused)
        f.summary << rates2 + sep + paused << paused;
    f.summary << rates2 << m_sourceLabel;

    f.notice = currentNotice();
    if (m_view == View::Interfaces)
        f.emptyText = QStringLiteral("No interfaces to show.");
    else if (!m_permissionNotice.isEmpty())
        f.emptyText = QStringLiteral("No connections to show.");
    else if (m_filterExpr)
        f.emptyText = QStringLiteral("No connection matches the filter. Esc clears it.");
    else
        f.emptyText = QStringLiteral("No connections yet.");

    // Current-line cursor: clamp to the row count, then derive the viewport
    // scroll so the cursor stays visible (scroll follows selection).
    const int body  = bodyHeight();
    const int total = static_cast<int>(plan.size());
    int &cursor = (m_view == View::Interfaces) ? m_ifaceCursor : m_connCursor;
    int &scroll = (m_view == View::Interfaces) ? m_ifaceScroll : m_connScroll;
    auto &anchor = (m_view == View::Interfaces) ? m_ifaceAnchor : m_connAnchor;
    if (anchor) {
        const auto it = std::find_if(m_rowRefs.cbegin(), m_rowRefs.cend(),
                                     [&](const RowRef &r) { return r.sameAs(*anchor); });
        if (it != m_rowRefs.cend()) {
            const int now = static_cast<int>(it - m_rowRefs.cbegin());
            scroll += now - cursor;
            cursor = now;
        }
    }
    if (total <= 0) {
        cursor = 0;
        scroll = 0;
        f.cursor = -1;
    } else {
        cursor = std::clamp(cursor, 0, total - 1);
        // The selected row is gone: stay at this height, on what is there now.
        if (anchor && !m_rowRefs[cursor].sameAs(*anchor))
            anchor = m_rowRefs[cursor];
        if (body > 0) {
            if (cursor < scroll)
                scroll = cursor;
            else if (cursor >= scroll + body)
                scroll = cursor - body + 1;
            scroll = std::clamp(scroll, 0, std::max(0, total - body));
            // The last line says "more" while rows follow.
            if (body > 1 && scroll + body < total && cursor >= scroll + body - 1)
                scroll = std::clamp(cursor - body + 2, 0, std::max(0, total - body));
        }
        f.cursor = cursor;
    }
    f.scrollOffset = scroll;

    // PERF #12 phase B: now that the scroll window is known, format the cells
    // for ONLY the visible rows. Off-screen rows get an empty placeholder so
    // f.rows stays index-aligned with rowRoles / rowGauge / rowRefs and
    // f.rows.size() == total (Screen reads content only inside the window).
    // When there's no screen yet (body == 0) we format everything, preserving
    // the original behaviour for any non-interactive caller.
    {
        const int fmtBegin = (body > 0) ? std::max(0, scroll) : 0;
        const int fmtEnd   = (body > 0) ? std::min(total, scroll + body) : total;
        f.rows.reserve(total);
        for (int i = 0; i < total; ++i) {
            if (i < fmtBegin || i >= fmtEnd) {
                f.rows << QStringList();          // off-screen placeholder
                continue;
            }
            const PlannedRow &p = plan[i];
            if (p.src < 0) {
                const GroupSummary &gs = summaries[p.group];
                // ▸ folded / ▾ open. Plain concatenation: a name may contain "%1".
                const QString label =
                    (m_collapsedGroups.contains(m_rowRefs[i].groupKey)
                         ? QStringLiteral("\u25b8 ") : QStringLiteral("\u25be "))
                    + gs.label + QStringLiteral("  (") + QString::number(groupSizes[p.group])
                    + QLatin1Char(')');
                f.rows << groupHeaderCells(f.columns, label, gs.rxRate, gs.txRate,
                                           gs.rxBytes, gs.txBytes);
                continue;
            }
            QStringList cells = (m_view == View::Interfaces)
                ? cellsForInterface((*iRows)[p.src])
                : cellsForConnection(*m_connAgg, (*cRows)[p.src], f.columns);
            if (m_view == View::Connections && !cells.isEmpty()
                && cellWidth(cells[0]) + (p.indent ? 2 : 0) > f.colWidths[0])
                cells[0] = compactFlowText(*m_connAgg, (*cRows)[p.src].current);
            // Half a pid is worse than none.
            if (const int pc = visualIndexForColumn(f.columns, ColumnId::Process);
                m_view == View::Connections && pc >= 0
                && cellWidth(cells[pc]) > f.colWidths[pc]) {
                const auto &proc = (*cRows)[p.src].current.process;
                if (proc.valid() && !proc.comm.isEmpty())
                    cells[pc] = proc.comm;
            }
            if (p.indent && !cells.isEmpty())
                cells[0] = QStringLiteral("  ") + cells[0];
            f.rows << cells;
        }
    }

    if (m_filterEditing) {
        // The menu bar becomes the filter input line while editing; a parse
        // error goes to the notice line, so neither hides the other.
        f.inputPrompt = QStringLiteral("/");
        f.input       = m_filterDraft;
        f.inputHint   = QStringLiteral("(Enter apply · Esc cancel · ^U clear)");
    } else if (m_exportPrompt) {
        // The menu bar becomes the "save as" filename input line.
        f.inputPrompt = QStringLiteral("save as: ");
        f.input       = m_exportDraft;
        f.inputHint   = QStringLiteral("(Enter save · Esc cancel · ^U clear)");
    } else if (!m_flashMsg.isEmpty()) {
        // Transient status (e.g. export confirmation) takes the footer line.
        f.footer = QStringLiteral(" %1").arg(m_flashMsg);
    } else if (m_view == View::Connections && !m_filterText.isEmpty()) {
        // Active filter: "filter:" chip + the expression, then edit/clear keys.
        f.footerHints = {
            {QStringLiteral("filter:"), m_filterText},
            {QStringLiteral("/"),   QStringLiteral("edit")},
            {QStringLiteral("Esc"), QStringLiteral("clear")},
            {QStringLiteral("q"),   QStringLiteral("quit")},
            {QStringLiteral("?"),   QStringLiteral("help")},
        };
    } else {
        f.footerHints = {
            // Most needed first: a narrow terminal cuts off the end.
            {QStringLiteral("q"),     QStringLiteral("quit")},
            {QStringLiteral("?"),     QStringLiteral("help")},
            {QStringLiteral("Tab"),   QStringLiteral("view")},
            {QStringLiteral("\u21b5"), QStringLiteral("details")},
            {QStringLiteral("s"),     QStringLiteral("sort")},
            {QStringLiteral("f"),     QStringLiteral("fields")},
            {QStringLiteral("g"),     QStringLiteral("group")},
            {QStringLiteral("/"),     QStringLiteral("filter")},
            {QStringLiteral("p"),     QStringLiteral("pause")},
            {QStringLiteral("w"),     QStringLiteral("export")},
            {QStringLiteral("S"),     QStringLiteral("settings")},
        };
        // When grouped, advertise fold/unfold (h/l) right after the group key.
        if (m_view == View::Connections && m_groupBy != GroupBy::None)
            f.footerHints.insert(8, {QStringLiteral("h/l"), QStringLiteral("fold")});
        // Attribution-eagerness control, only when the agent honours it.
        if (m_backendCaps.contains(QStringLiteral("attribution-eagerness-hints")))
            f.footerHints.append({QStringLiteral("e"), QStringLiteral("attr")});
    }

    buildModal(f);
    return f;
}

void TuiApp::buildModal(Frame &f) const
{
    if (m_overlay == Overlay::Detail) {
        // Live per-row inspector: re-resolve the target by its stable key each
        // frame so rates stay fresh and a vanished flow is handled gracefully.
        f.modal.visible    = true;
        f.modal.selectable = false;
        f.modal.footer     = QStringLiteral("↑↓ next/prev · any other key closes");
        f.modal.scroll     = m_infoScroll;
        // Group-info window (Enter on a group header): aggregate the group's
        // live members and show the shared attribution + on-demand details.
        if (m_detailRow.header && m_connAgg) {
            double grx = 0.0, gtx = 0.0;
            quint64 grb = 0, gtb = 0;
            Connection rep;
            int flows = 0;
            bool found = false;
            // The members the list shows.
            const auto &all = m_paused ? m_frozenConnRows : m_connAgg->rows();
            for (int i : displayedConnectionIndices(all, *m_connAgg, m_connSortField,
                                                    m_connSortDesc, m_filterExpr)) {
                const auto &r = all[i];
                if (groupKeyFor(m_detailGroupBy, r.current) != m_detailRow.groupKey)
                    continue;
                if (!found) { rep = r.current; found = true; }
                grx += r.rxRate;
                gtx += r.txRate;
                grb += r.current.rxBytes;
                gtb += r.current.txBytes;
                ++flows;
            }
            if (found) {
                const auto *pd = m_detailGroupBy == GroupBy::Process
                                     ? detailsFor(rep) : nullptr;
                f.modal.title = QStringLiteral("Group — ")
                                + groupLabelFor(m_detailGroupBy, rep);
                f.modal.items = groupDetailRows(m_detailGroupBy, rep,
                                                grx, gtx, grb, gtb, flows, pd);
                return;
            }
            f.modal.title = QStringLiteral("Group");
            f.modal.items = { SettingRow{QStringLiteral("(no longer present)"), {}, {}} };
            return;
        }
        if (m_detailView == View::Interfaces) {
            for (const auto &r : (m_paused ? m_frozenIfaceRows : m_ifaceAgg->rows()))
                if (r.current.name == m_detailRow.iface) {
                    f.modal.title = QStringLiteral("Interface — %1").arg(r.current.name);
                    f.modal.items = interfaceDetailRows(r);
                    return;
                }
        } else {
            for (const auto &r : (m_paused ? m_frozenConnRows : m_connAgg->rows()))
                if (r.current.flowKey() == m_detailRow.flow) {
                    f.modal.title = QStringLiteral("Connection — %1").arg(m_connAgg->protoLabel(r.current));
                    f.modal.items = connectionDetailRows(*m_connAgg, r, detailsFor(r.current));
                    return;
                }
        }
        f.modal.title = QStringLiteral("Detail");
        f.modal.items = { SettingRow{QStringLiteral("(no longer present)"), {}, {}} };
        return;
    }
    if (m_overlay == Overlay::Settings) {
        f.modal.visible  = true;
        f.modal.title    = QStringLiteral("Settings");
        f.modal.items.clear();
        for (const SettingItem &it : m_settings)
            f.modal.items << SettingRow{it.label, it.value(), it.help};
        f.modal.selected = m_settingsSel;
        f.modal.footer   = QStringLiteral("↑↓ move · ←/→/Space change · S/Esc close");
    } else if (m_overlay == Overlay::Fields) {
        f.modal.visible  = true;
        f.modal.title    = QStringLiteral("Fields");
        f.modal.items    = fieldRows(overlayColumns(), currentSortField(),
                                     m_view == View::Interfaces ? m_ifaceSortDesc
                                                                : m_connSortDesc);
        f.modal.selected = m_fieldsSel;
        f.modal.footer   = QStringLiteral(
            "↑↓ move · Space show/hide · Enter sort · r reverse · f/Esc close");
    } else if (m_overlay == Overlay::Help) {
        // key → label (Accent column), description → value (wrapped column).
        const auto row = [](const QString &key, const QString &desc) {
            return SettingRow{key, desc, QString()};
        };
        f.modal.visible    = true;
        f.modal.selectable = false;
        f.modal.title      = QStringLiteral("Help — key bindings");
        f.modal.items = {
            row(QStringLiteral("Tab / 1 / 2"), QStringLiteral("Switch view (Interfaces / Connections)")),
            row(QStringLiteral("↑↓ / j k"),    QStringLiteral("Move the cursor. It stays on the selected row while the list re-sorts; on the first row it shows whatever comes first")),
            row(QStringLiteral("Enter"),        QStringLiteral("On a flow: open the detail inspector. On a group header: open the group-info window (process/container details, aggregate)")),
            row(QStringLiteral("Space"),        QStringLiteral("On a flow: detail inspector. On a group header: fold / unfold")),
            row(QStringLiteral("PgUp/PgDn ^F/^B ^U/^D"), QStringLiteral("Page up/down (^F/^B) · half page (^U/^D)")),
            row(QStringLiteral("Home/End  G"),  QStringLiteral("Jump to top / bottom")),
            row(QStringLiteral("s"),            QStringLiteral("Cycle the sort field")),
            row(QStringLiteral("f"),            QStringLiteral("Fields: sort and show/hide the Process / Container columns. Unattributed Process cells show the forwarded / orphaned / no-socket reason.")),
            row(QStringLiteral("r"),            QStringLiteral("Reverse the sort order")),
            row(QStringLiteral("/"),            QStringLiteral("Filter connections: a plain word, or an expression such as  proto:tcp and port=443  (Esc clears)")),
            row(QStringLiteral("g"),            QStringLiteral("Group connections by interface / process / container")),
            row(QStringLiteral("h/\u2190  l/\u2192"),  QStringLiteral("Collapse / expand the group under the cursor (when grouped)")),
            row(QStringLiteral("p"),            QStringLiteral("Pause / resume live updates")),
            row(QStringLiteral("w"),            QStringLiteral("Write/export the current view to an auto-named CSV file")),
            row(QStringLiteral("W"),            QStringLiteral("Export to a CSV file, prompting for the filename (~/ works)")),
            row(QStringLiteral("z"),            QStringLiteral("Cycle the colour theme")),
            row(QStringLiteral("e"),            QStringLiteral("Cycle the agent's attribution eagerness (default / off / balanced / eager) — needs an agent that advertises it")),
            row(QStringLiteral("S / F2"),       QStringLiteral("Settings (gauge, DNS, smoothing…)")),
            row(QStringLiteral("? / F1"),       QStringLiteral("This help")),
            row(QStringLiteral("a"),            QStringLiteral("About (app & system info)")),
            row(QStringLiteral("q"),            QStringLiteral("Quit")),
            SettingRow{QString(), QString(), QString()}, // spacer
            SettingRow{QStringLiteral("Online docs: ") + QString::fromLatin1(kRepoUrl),
                       QString(), QString()},
        };
        f.modal.footer = QStringLiteral("any other key closes");
        f.modal.scroll = m_infoScroll;
    } else if (m_overlay == Overlay::About) {
        const auto row = [](const QString &label, const QString &value) {
            return SettingRow{label.leftJustified(12), value, QString()};
        };
        const QString name = QCoreApplication::applicationName().isEmpty()
                                 ? QStringLiteral("nqiftop")
                                 : QCoreApplication::applicationName();
        const QString ver = QCoreApplication::applicationVersion();
        QString term = QStringLiteral("unknown");
        if (m_screen) {
            const QString mode = m_screen->color256() ? QStringLiteral("256-colour")
                                 : m_screen->hasColor() ? QStringLiteral("8-colour")
                                                        : QStringLiteral("monochrome");
            term = QStringLiteral("%1×%2, %3")
                       .arg(m_screen->cols()).arg(m_screen->rows()).arg(mode);
        }
        f.modal.visible    = true;
        f.modal.selectable = false;
        f.modal.title      = QStringLiteral("About %1").arg(name);
        f.modal.items = {
            row(QStringLiteral("Application"), QStringLiteral("%1 %2").arg(name, ver)),
            row(QStringLiteral("libqiftop"),   ver),
            row(QStringLiteral("Source"),      m_sourceLabel),
            row(QStringLiteral("Qt"),          QString::fromLatin1(qVersion())),
            row(QStringLiteral("OS"),          QSysInfo::prettyProductName()),
            row(QStringLiteral("Kernel"),      QStringLiteral("%1 %2")
                    .arg(QSysInfo::kernelType(), QSysInfo::kernelVersion())),
            row(QStringLiteral("Arch"),        QSysInfo::currentCpuArchitecture()),
            row(QStringLiteral("Host"),        QSysInfo::machineHostName()),
            row(QStringLiteral("Terminal"),    term),
            row(QStringLiteral("Project"),     QString::fromLatin1(kRepoUrl)),
        };
        f.modal.footer = QStringLiteral("any other key closes · iftop-style net monitor");
        f.modal.scroll = m_infoScroll;
    }
}

void TuiApp::onDataChanged(View view)
{
    if (m_paused || view != m_view)
        return;            // frozen: ignore live updates until unpaused
    requestRedraw();
}

const TuiApp::RowRef *TuiApp::cursorRef() const
{
    const int c = cursorRow();
    return c >= 0 && c < m_rowRefs.size() ? &m_rowRefs[c] : nullptr;
}

void TuiApp::moveCursor(int delta)
{
    if (m_rowRefs.isEmpty())
        return;
    const int last = static_cast<int>(m_rowRefs.size()) - 1;
    int &cursor = (m_view == View::Interfaces) ? m_ifaceCursor : m_connCursor;
    auto &anchor = (m_view == View::Interfaces) ? m_ifaceAnchor : m_connAnchor;
    cursor = std::clamp(std::clamp(cursor, 0, last) + delta, 0, last);
    if (cursor == 0)
        anchor.reset();
    else
        anchor = m_rowRefs[cursor];
    requestRedraw();
}

void TuiApp::cursorToTop()
{
    m_connCursor = 0;
    m_connScroll = 0;
    m_connAnchor.reset();
}

void TuiApp::openDetail()
{
    const RowRef *ref = cursorRef();
    if (!ref)
        return;
    m_detailRow     = *ref;
    m_detailView    = m_view;
    m_detailGroupBy = m_groupBy;
    m_overlay       = Overlay::Detail;
    m_infoScroll    = 0;
    // Ask for the process details; they appear when the answer arrives.
    if (m_view == View::Connections && m_connAgg
        && (!ref->header || m_groupBy == GroupBy::Process)) {
        for (const auto &r : (m_paused ? m_frozenConnRows : m_connAgg->rows())) {
            const Connection &c = r.current;
            if (ref->header ? groupKeyFor(m_groupBy, c) != ref->groupKey
                            : c.flowKey() != ref->flow)
                continue;
            if (c.process.valid())
                ensureProcessDetails(c.process.pid);
            break;
        }
    }
    requestRedraw();
}

void TuiApp::ensureProcessDetails(qint32 pid)
{
    if (pid <= 0 || !m_requestDetails)
        return;
    // An exited process gets no answer, hence the time limit. Known details
    // are shown meanwhile, but always asked for again: the process may have
    // changed directory, or the pid its owner.
    m_detailsRequested.removeIf([](const auto &it) {
        return it.value().hasExpired(kDetailsTimeoutMs);
    });
    if (m_detailsRequested.contains(pid))
        return;
    m_detailsRequested[pid].start();
    m_requestDetails(pid);
}

void TuiApp::onProcessDetails(const qiftop::backend::ProcessDetails &d)
{
    if (d.pid <= 0)
        return;
    if (m_procDetails.size() >= 256)
        m_procDetails.clear();
    m_procDetails.insert(d.pid, d);
    m_detailsRequested.remove(d.pid);
    // Repaint if an overlay that could show these details is open.
    if (m_overlay == Overlay::Detail)
        requestRedraw();
}

void TuiApp::setProcessDetailsRequester(std::function<void(qint32)> fn)
{
    m_requestDetails = std::move(fn);
}

void TuiApp::setAttributionEagernessRequester(std::function<void(QString)> fn)
{
    m_requestEagerness = std::move(fn);
}

bool TuiApp::cursorOnHeader() const
{
    const RowRef *ref = cursorRef();
    return ref && ref->header;
}

// Grouping only exists in the Connections view. The "(unattributed)" bucket has
// an EMPTY key, which is still a valid group: gate on the mode, not on the key.
void TuiApp::collapseAtCursor()
{
    const RowRef *ref = cursorRef();
    if (m_view != View::Connections || m_groupBy == GroupBy::None || !ref
        || m_collapsedGroups.contains(ref->groupKey))
        return;
    m_collapsedGroups.insert(ref->groupKey);
    m_connAnchor = RowRef{true, {}, {}, ref->groupKey};  // onto the folded header
    requestRedraw();
}

void TuiApp::expandAtCursor()
{
    if (cursorOnHeader() && m_collapsedGroups.remove(cursorRef()->groupKey))
        requestRedraw();
}

void TuiApp::toggleCollapseAtCursor()
{
    if (!cursorOnHeader())
        return;
    if (m_collapsedGroups.contains(cursorRef()->groupKey))
        expandAtCursor();
    else
        collapseAtCursor();
}

void TuiApp::flashMessage(const QString &msg)
{
    m_flashMsg = msg;
    m_flashTimer->start(kFlashMs);
    requestRedraw();
}

void TuiApp::exportCurrentView(const QString &explicitPath)
{
    // Snapshot the active view's rows (frozen copy when paused) and serialise
    // to CSV via the shared libqiftop exporter. With no explicit path ('w') the
    // file is auto-named and timestamped in the current working directory; with
    // an explicit path ('W' prompt) the user's filename is used verbatim. A
    // transient footer message reports the result.
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"));
    QString path, err;
    QByteArray data;
    int count = 0;
    const bool iface = (m_view == View::Interfaces);

    if (iface) {
        IfaceRowsExportable ex(m_paused ? m_frozenIfaceRows : m_ifaceAgg->rows());
        count = ex.exportRowCount();
        data  = util::exporter::toCsv(ex);
    } else {
        const auto &rows = m_paused ? m_frozenConnRows : m_connAgg->rows();
        // Grouped views render synthetic group headers; CSV exports the flat
        // filtered/sorted flow set underneath so downstream tools get records.
        ConnRowsExportable ex(rowsForIndices(
            rows, displayedConnectionIndices(rows, *m_connAgg, m_connSortField,
                                             m_connSortDesc, m_filterExpr)));
        count = ex.exportRowCount();
        data  = util::exporter::toCsv(ex);
    }

    if (explicitPath.isEmpty()) {
        path = uniqueExportPath(iface ? QStringLiteral("qiftop-interfaces")
                                      : QStringLiteral("qiftop-connections"), stamp);
    } else {
        path = expandedPath(explicitPath);
    }

    if (util::exporter::save(path, data, &err))
        flashMessage(QStringLiteral("Exported %1 rows to %2").arg(count).arg(path));
    else
        flashMessage(QStringLiteral("Export failed: %1").arg(err));
}

void TuiApp::promptExportFilename()
{
    // Pre-fill with the auto name so Enter alone yields the default; the user
    // can edit it. Mirrors the filter input line.
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    m_exportDraft = QStringLiteral("%1-%2.csv").arg(
        m_view == View::Interfaces ? QStringLiteral("qiftop-interfaces")
                                   : QStringLiteral("qiftop-connections"), stamp);
    m_exportPrompt = true;
    m_exportExisting.clear();
    requestRedraw();
}

void TuiApp::handleExportKey(int key)
{
    switch (key) {
    case 27: // Esc — cancel
        m_exportPrompt = false;
        m_exportDraft.clear();
        break;
    case '\n':
    case '\r':
    case KEY_ENTER:
        if (const QString typed = m_exportDraft.trimmed(); !typed.isEmpty()) {
            const QString path = expandedPath(typed);
            if (QFileInfo::exists(path) && path != m_exportExisting) {
                m_exportExisting = path;     // warn once, see currentNotice()
                break;
            }
            exportCurrentView(typed);
        }
        m_exportPrompt = false;
        m_exportDraft.clear();
        break;
    case 21: // Ctrl-U
        m_exportDraft.clear();
        m_exportExisting.clear();
        break;
    case KEY_BACKSPACE:
    case 127:
    case 8:
        chopCharacter(m_exportDraft);
        m_exportExisting.clear();
        break;
    case KEY_RESIZE:
        break;
    default:
        // Allow printable characters for a path/filename (incl. '/', '.', '-').
        if (const QString typed = tui::KeyDecoder::text(key); !typed.isEmpty()) {
            m_exportDraft.append(typed);
            m_exportExisting.clear();
        } else
            return; // ignore, no repaint
        break;
    }
    requestRedraw();
}

void TuiApp::handleDetailKey(int key)
{
    // The detail panel is a transient inspector. j/k re-target it to the
    // previous/next row (browse details without closing); anything else closes.
    switch (key) {
    case 'j':
    case KEY_DOWN:
    case 'k':
    case KEY_UP:
        moveCursor(key == 'j' || key == KEY_DOWN ? 1 : -1);
        openDetail();
        break;
    case KEY_RESIZE:
        break;
    default:
        if (scrollInfo(key))
            break;
        m_overlay = Overlay::None;        // Esc / Enter / q / l / any → close
        break;
    }
    requestRedraw();
}

void TuiApp::commitFilter()
{
    auto res = qiftop::filter::parse(m_filterDraft.trimmed());
    m_filterError = res.error;
    if (!m_filterError.isEmpty())
        return;            // keep editing so the user can fix the expression
    m_filterExpr  = res.expr;
    m_filterText  = m_filterDraft.trimmed();
    m_filterEditing = false;
    cursorToTop();         // result set changed
}

void TuiApp::handleFilterKey(int key)
{
    switch (key) {
    case 27: // Esc — cancel, revert to the committed filter
        m_filterEditing = false;
        m_filterError.clear();
        m_filterDraft = m_filterText;
        break;
    case '\n':
    case '\r':
    case KEY_ENTER:
        commitFilter();
        break;
    case KEY_BACKSPACE:
    case 127:
    case 8:
        chopCharacter(m_filterDraft);
        m_filterError.clear();
        break;
    case 21: // Ctrl-U
        m_filterDraft.clear();
        m_filterError.clear();
        break;
    case KEY_RESIZE:
        break;
    default:
        if (const QString typed = tui::KeyDecoder::text(key); !typed.isEmpty()) {
            m_filterDraft.append(typed);
            m_filterError.clear();
        } else {
            return; // ignore, no repaint
        }
        break;
    }
    requestRedraw();
}

void TuiApp::applyAggregatorSettings()
{
    if (!m_connAgg)
        return;
    m_connAgg->setUdpAggregateByPeer(m_udpAggregate);
    m_connAgg->setRateSmoothingMs(m_smoothing ? 300 : 0);
    m_connAgg->setHostnameResolutionEnabled(m_dnsEnabled);
    updateSmoothTimer();
}

void TuiApp::loadSettings()
{
    QSettings s;
    s.beginGroup(QStringLiteral("nqiftop"));
    m_view = (s.value(QStringLiteral("view"), int(m_view)).toInt() == int(View::Interfaces))
                 ? View::Interfaces : View::Connections;
    // Sort field: read the legacy positional integer keys (pre-0.3.1) for
    // back-compat, then let the new stable field tokens override (authoritative).
    {
        const int legacyIface = s.value(QStringLiteral("ifaceSortCol"), -1).toInt();
        if (legacyIface >= 0)
            m_ifaceSortField = columnIdForLegacyIndex(View::Interfaces, legacyIface);
        const int legacyConn = s.value(QStringLiteral("connSortCol"), -1).toInt();
        if (legacyConn >= 0)
            m_connSortField = columnIdForLegacyIndex(View::Connections, legacyConn);
        m_ifaceSortField = columnIdFromToken(
            s.value(QStringLiteral("ifaceSortField")).toString(), m_ifaceSortField);
        m_connSortField = columnIdFromToken(
            s.value(QStringLiteral("connSortField")).toString(), m_connSortField);
    }
    m_ifaceSortDesc = s.value(QStringLiteral("ifaceSortDesc"), m_ifaceSortDesc).toBool();
    m_connSortDesc  = s.value(QStringLiteral("connSortDesc"), m_connSortDesc).toBool();
    m_gaugeEnabled  = s.value(QStringLiteral("gauge"), m_gaugeEnabled).toBool();
    m_dnsEnabled    = s.value(QStringLiteral("dns"), m_dnsEnabled).toBool();
    m_udpAggregate  = s.value(QStringLiteral("udpAggregate"), m_udpAggregate).toBool();
    m_smoothing     = s.value(QStringLiteral("smoothing"), m_smoothing).toBool();
    m_directionColors = s.value(QStringLiteral("directionColors"), m_directionColors).toBool();
    m_sortWithinGroups = s.value(QStringLiteral("sortWithinGroups"), m_sortWithinGroups).toBool();
    m_showProcessColumn   = s.value(QStringLiteral("showProcessColumn"),   m_showProcessColumn).toBool();
    m_showContainerColumn = s.value(QStringLiteral("showContainerColumn"), m_showContainerColumn).toBool();
    m_pollMs        = std::clamp(s.value(QStringLiteral("pollMs"), m_pollMs).toInt(), 100, 10000);
    m_attributionEagerness = s.value(QStringLiteral("attributionEagerness"),
                                     m_attributionEagerness).toString();
    {
        const int g = s.value(QStringLiteral("groupBy"), int(m_groupBy)).toInt();
        m_groupBy = (g >= 0 && g < int(GroupBy::Count)) ? static_cast<GroupBy>(g)
                                                        : GroupBy::None;
    }
    const QString themeName = s.value(QStringLiteral("theme")).toString();
    s.endGroup();

    if (!themeName.isEmpty()) {
        for (int i = 0; i < m_themes.size(); ++i)
            if (m_themes[i].name.compare(themeName, Qt::CaseInsensitive) == 0) {
                m_themeIdx = i;
                break;
            }
    }
    // Guard the persisted sort field against a token that isn't valid for the
    // view (corrupt/cross-view config) — fall back to the per-view default.
    if (visualIndexForColumn(overlayColumnsFor(View::Interfaces), m_ifaceSortField) < 0)
        m_ifaceSortField = ColumnId::Interface;
    if (visualIndexForColumn(overlayColumnsFor(View::Connections), m_connSortField) < 0)
        m_connSortField = ColumnId::RxRate;
}

void TuiApp::saveSettings() const
{
    // Don't write into another user's ~/.config when run privileged
    // (e.g. `sudo -E nqiftop`): it would leave a root-owned nqiftop.conf
    // in the invoking user's home. Settings were still loaded at startup.
    if (qiftop::platform::settingsWriteWouldEscalate()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            qWarning("nqiftop: running privileged with a config directory "
                     "owned by another user; not writing settings (would "
                     "create root-owned files in their home directory).");
        }
        return;
    }
    QSettings s;
    s.beginGroup(QStringLiteral("nqiftop"));
    if (m_cliView != m_view)
        s.setValue(QStringLiteral("view"), int(m_view));
    s.setValue(QStringLiteral("ifaceSortField"), columnIdToken(m_ifaceSortField));
    s.setValue(QStringLiteral("ifaceSortDesc"), m_ifaceSortDesc);
    s.setValue(QStringLiteral("connSortField"), columnIdToken(m_connSortField));
    s.setValue(QStringLiteral("connSortDesc"), m_connSortDesc);
    s.setValue(QStringLiteral("gauge"), m_gaugeEnabled);
    s.setValue(QStringLiteral("dns"), m_dnsEnabled);
    s.setValue(QStringLiteral("udpAggregate"), m_udpAggregate);
    s.setValue(QStringLiteral("smoothing"), m_smoothing);
    s.setValue(QStringLiteral("directionColors"), m_directionColors);
    s.setValue(QStringLiteral("sortWithinGroups"), m_sortWithinGroups);
    s.setValue(QStringLiteral("showProcessColumn"), m_showProcessColumn);
    s.setValue(QStringLiteral("showContainerColumn"), m_showContainerColumn);
    if (m_cliPollMs != m_pollMs)
        s.setValue(QStringLiteral("pollMs"), m_pollMs);
    s.setValue(QStringLiteral("attributionEagerness"), m_attributionEagerness);
    if (m_cliGroup != m_groupBy)
        s.setValue(QStringLiteral("groupBy"), int(m_groupBy));
    if (!m_themes.isEmpty() && m_cliTheme != m_themeIdx)
        s.setValue(QStringLiteral("theme"), m_themes[m_themeIdx].name);
    s.endGroup();
}

void TuiApp::handleSettingsKey(int key)
{
    const int n = m_settings.size();
    if (n == 0) { m_overlay = Overlay::None; requestRedraw(); return; }
    const auto activate = [this](int dir) {
        if (m_settingsSel >= 0 && m_settingsSel < m_settings.size())
            m_settings[m_settingsSel].adjust(dir);
        applyAggregatorSettings();
    };

    switch (key) {
    case 'S':
    case 'q':
    case 'Q':
    case 27: // Esc
        m_overlay = Overlay::None;
        break;
    case KEY_UP:
    case 'k':
        m_settingsSel = (m_settingsSel - 1 + n) % n;
        break;
    case KEY_DOWN:
    case 'j':
        m_settingsSel = (m_settingsSel + 1) % n;
        break;
    case KEY_LEFT:
    case 'h':
        activate(-1);
        break;
    case KEY_RIGHT:
    case 'l':
    case ' ':
    case '\n':
    case '\r':
    case KEY_ENTER:
        activate(+1);
        break;
    case KEY_RESIZE:
        break;
    default:
        return; // ignore, no repaint
    }
    requestRedraw();
}

void TuiApp::buildSettingItems()
{
    m_settings.clear();

    // Theme — cycle through the built-in palettes (wraps both directions).
    m_settings.append({
        QStringLiteral("Theme"),
        QStringLiteral("Colour palette. ←/→ cycles dark / light / colourblind / mono."),
        [this] { return m_themes.isEmpty() ? QString() : m_themes[m_themeIdx].name; },
        [this](int dir) {
            if (m_themes.isEmpty()) return;
            const int n = m_themes.size();
            m_themeIdx = (m_themeIdx + (dir >= 0 ? 1 : n - 1)) % n;
            if (m_screen) m_screen->setTheme(m_themes[m_themeIdx]);
        }});

    // Group connections — off / interface / process / container.
    m_settings.append({
        QStringLiteral("Group connections"),
        QStringLiteral("Group flows by interface / process / container (or off). Also: g."),
        [this] { return groupByName(m_groupBy); },
        [this](int dir) {
            const int n = static_cast<int>(GroupBy::Count);
            setGroupBy(static_cast<GroupBy>(
                (static_cast<int>(m_groupBy) + (dir >= 0 ? 1 : n - 1)) % n));
        }});

    // Poll interval — refresh cadence in ms (250-step, clamped 100..10000).
    m_settings.append({
        QStringLiteral("Poll interval"),
        QStringLiteral("Refresh cadence. ←/→ adjusts by 250 ms (100 ms – 10 s)."),
        [this] { return QStringLiteral("%1 ms").arg(m_pollMs); },
        [this](int dir) {
            // Whole steps, so that 100 ms leads back to 250, 500, …
            const int next = dir > 0 ? (m_pollMs / 250 + 1) * 250
                                     : ((m_pollMs + 249) / 250 - 1) * 250;
            m_pollMs = std::clamp(next, 100, 10000);
            applyPollInterval();
        }});

    // Bandwidth gauge on/off.
    m_settings.append({
        QStringLiteral("Bandwidth gauge"),
        QStringLiteral("Row-spanning background bar scaled to the loudest flow (iftop-style)."),
        [this] { return onOff(m_gaugeEnabled); },
        [this](int) { m_gaugeEnabled = !m_gaugeEnabled; }});

    // Direction colours on/off.
    m_settings.append({
        QStringLiteral("Direction colours"),
        QStringLiteral("Tint rows by flow direction (outbound / inbound / forwarded)."),
        [this] { return onOff(m_directionColors); },
        [this](int) { m_directionColors = !m_directionColors; }});

    // Resolve hostnames on/off.
    m_settings.append({
        QStringLiteral("Resolve hostnames"),
        QStringLiteral("Reverse-DNS lookups for peer addresses (async, cached)."),
        [this] { return onOff(m_dnsEnabled); },
        [this](int) { m_dnsEnabled = !m_dnsEnabled; }});

    // Combine UDP and incoming pings by peer on/off.
    m_settings.append({
        QStringLiteral("Combine UDP/pings by peer"),
        QStringLiteral("Collapse a peer's UDP flows into one row instead of per-port."),
        [this] { return onOff(m_udpAggregate); },
        [this](int) { m_udpAggregate = !m_udpAggregate; }});

    // Rate smoothing on/off.
    m_settings.append({
        QStringLiteral("Rate smoothing"),
        QStringLiteral("EMA-smooth the displayed rates so they ease between polls."),
        [this] { return onOff(m_smoothing); },
        [this](int) { m_smoothing = !m_smoothing; }});

    // Sort within groups on/off.
    m_settings.append({
        QStringLiteral("Sort within groups"),
        QStringLiteral("When grouped, sort rows inside each group and keep the group "
                       "order fixed; off = order groups by their total."),
        [this] { return onOff(m_sortWithinGroups); },
        [this](int) { m_sortWithinGroups = !m_sortWithinGroups; requestRedraw(); }});

    // Process column — show comm[pid] / attribution reason. Effective only when
    // the agent advertises process-attribution-wire (else "unavailable"). Also
    // toggleable from the Fields overlay (f); both route through the same flag.
    m_settings.append({
        QStringLiteral("Process column"),
        QStringLiteral("Show the Process column (comm[pid], or the reason a flow has "
                       "no local process). Needs an attribution-capable agent. Also: f."),
        [this] { return m_procWire ? onOff(m_showProcessColumn)
                                   : QStringLiteral("unavailable"); },
        [this](int) { toggleOptionalColumn(ColumnId::Process); requestRedraw(); }});

    // Container column — runtime:name. Effective only with container-attribution-wire.
    m_settings.append({
        QStringLiteral("Container column"),
        QStringLiteral("Show the Container column (runtime:name). Needs a "
                       "container-attribution-capable agent. Also: f."),
        [this] { return m_contWire ? onOff(m_showContainerColumn)
                                   : QStringLiteral("unavailable"); },
        [this](int) { toggleOptionalColumn(ColumnId::Container); requestRedraw(); }});
}

void TuiApp::applyPollInterval()
{
    if (m_connAgg)
        m_connAgg->setPollIntervalMs(m_pollMs);
    if (m_smoothTimer)
        m_smoothTimer->setInterval(std::max(100, m_pollMs / 4));
    if (m_applyPollMs)
        m_applyPollMs(m_pollMs);
}

void TuiApp::setPollApplier(std::function<void(int)> fn)
{
    m_applyPollMs = std::move(fn);
    applyPollInterval();   // sync the source to the (possibly persisted) interval
}

void TuiApp::setBackendInfo(bool usingAgent, const QString &version,
                            const QStringList &caps)
{
    m_usingAgent = usingAgent;
    m_backendCaps = caps;
    // Optional columns are gated on the ACTIVE backend's wire tokens —
    // transport-neutral, NOT agent-only. The in-process Linux conntrack path
    // advertises none (no resolver) and they stay hidden; the in-process BSD
    // path DOES attribute, so they light up just like the agent. No
    // `usingAgent` precondition. Without the token the columns would render
    // "—"/"(host)" everywhere, which is misleading rather than helpful.
    m_procWire = caps.contains(QStringLiteral("process-attribution-wire"));
    m_contWire = caps.contains(QStringLiteral("container-attribution-wire"));
    Q_UNUSED(version);
    requestRedraw();
}

OptionalColumns TuiApp::effectiveOptionalColumns() const
{
    if (m_view != View::Connections)
        return {};
    return {
        m_procWire && m_showProcessColumn   && m_groupBy != GroupBy::Process,
        m_contWire && m_showContainerColumn && m_groupBy != GroupBy::Container,
    };
}

QList<Column> TuiApp::activeColumns() const
{
    return columnsFor(m_view, effectiveOptionalColumns(), m_groupBy);
}

QList<Column> TuiApp::overlayColumns() const
{
    QList<Column> cols = overlayColumnsFor(m_view);
    for (Column &c : cols) {
        if (c.id == ColumnId::Process) {
            c.available = m_procWire;
            c.visible   = m_showProcessColumn;   // user pref; group-redundancy is separate
        } else if (c.id == ColumnId::Container) {
            c.available = m_contWire;
            c.visible   = m_showContainerColumn;
        }
    }
    return cols;
}

void TuiApp::cycleSortField()
{
    const QList<Column> cols = activeColumns();
    if (cols.isEmpty())
        return;
    int idx = visualIndexForColumn(cols, currentSortField());
    idx = (idx + 1) % static_cast<int>(cols.size());   // -1 (hidden) wraps to 0
    idx = std::max(idx, 0);
    setCurrentSortField(cols[idx].id);
}

void TuiApp::cycleAttributionEagerness()
{
    if (!m_backendCaps.contains(QStringLiteral("attribution-eagerness-hints"))) {
        flashMessage(QStringLiteral(
            "Attribution eagerness needs an agent that advertises it"));
        return;
    }
    // Cycle "" (agent default / no hint) -> off -> balanced -> eager -> ""
    static const QStringList order = {
        QString(), QStringLiteral("off"),
        QStringLiteral("balanced"), QStringLiteral("eager")};
    int idx = order.indexOf(m_attributionEagerness);
    idx = std::max(idx, 0);
    idx = (idx + 1) % static_cast<int>(order.size());
    m_attributionEagerness = order[idx];

    const QString wire = m_attributionEagerness.isEmpty()
                             ? QStringLiteral("default") : m_attributionEagerness;
    if (m_requestEagerness)
        m_requestEagerness(wire);
    flashMessage(QStringLiteral("Attribution eagerness: %1").arg(wire));
    saveSettings();
    requestRedraw();
}

void TuiApp::toggleOptionalColumn(ColumnId id)
{
    if (id == ColumnId::Process)
        m_showProcessColumn = !m_showProcessColumn;
    else if (id == ColumnId::Container)
        m_showContainerColumn = !m_showContainerColumn;
}

void TuiApp::handleFieldsKey(int key)
{
    const QList<Column> cols = overlayColumns();
    const int n = static_cast<int>(cols.size());
    if (n == 0) { m_overlay = Overlay::None; requestRedraw(); return; }
    m_fieldsSel = std::clamp(m_fieldsSel, 0, n - 1);
    bool &sortDesc = (m_view == View::Interfaces) ? m_ifaceSortDesc : m_connSortDesc;
    const Column &sel = cols[m_fieldsSel];

    switch (key) {
    case 'f':
    case 'F':
    case 'q':
    case 'Q':
    case 27: // Esc
        m_overlay = Overlay::None;
        break;
    case KEY_UP:
    case 'k':
        m_fieldsSel = (m_fieldsSel - 1 + n) % n;
        break;
    case KEY_DOWN:
    case 'j':
        m_fieldsSel = (m_fieldsSel + 1) % n;
        break;
    case ' ':
        // Toggle visibility for an available optional field. Mandatory fields
        // are a no-op; an unavailable one flashes why it can't be shown.
        if (sel.hideable && sel.available)
            toggleOptionalColumn(sel.id);
        else if (sel.hideable && !sel.available)
            flashMessage(QStringLiteral("%1 needs the backend's %2 capability")
                             .arg(sel.title,
                                  sel.id == ColumnId::Container
                                      ? QStringLiteral("container-attribution-wire")
                                      : QStringLiteral("process-attribution-wire")));
        break;
    case '\n':
    case '\r':
    case KEY_ENTER:
        // Make the selected field the sort field; if it already is, flip the
        // direction (preserves the old "activate current sort flips it" feel).
        if (currentSortField() == sel.id)
            sortDesc = !sortDesc;
        else
            setCurrentSortField(sel.id);
        break;
    case 'r':
    case 'R':
    case KEY_LEFT:
    case KEY_RIGHT:
        sortDesc = !sortDesc;
        break;
    case KEY_RESIZE:
        break;
    default:
        return; // ignore, no repaint
    }
    requestRedraw();
}

void TuiApp::handleInfoKey(int key)
{
    // Read-only Help/About panels: any key (except a terminal resize) closes.
    if (key == KEY_RESIZE) {
        requestRedraw();
        return;
    }
    if (key == 'j' || key == KEY_DOWN || key == 'k' || key == KEY_UP) {
        const int d = key == 'j' || key == KEY_DOWN ? 1 : -1;
        m_infoScroll = std::clamp(m_infoScroll + d, 0,
                                  m_screen ? m_screen->modalMaxScroll() : 0);
    } else if (!scrollInfo(key)) {
        m_overlay = Overlay::None;
    }
    requestRedraw();
}

bool TuiApp::scrollInfo(int key)
{
    const int max  = m_screen ? m_screen->modalMaxScroll() : 0;
    const int page = m_screen ? m_screen->modalPage() : 1;
    switch (key) {
    case KEY_NPAGE: case ' ': case 6: m_infoScroll += page; break;
    case KEY_PPAGE: case 2:           m_infoScroll -= page; break;
    case KEY_HOME:                    m_infoScroll = 0;     break;
    case KEY_END: case 'G':           m_infoScroll = max;   break;
    default: return false;
    }
    m_infoScroll = std::clamp(m_infoScroll, 0, max);
    return max > 0 || key != ' ';     // nothing to page through: Space closes
}

void TuiApp::setView(View v)
{
    if (m_view == v)
        return;
    m_view = v;
    updateSmoothTimer();
}

void TuiApp::setGroupBy(GroupBy g)
{
    m_groupBy = g;
    m_collapsedGroups.clear();        // group keys differ per mode
    cursorToTop();
}

void TuiApp::updateSmoothTimer()
{
    if (!m_smoothTimer)
        return;
    const bool run = m_smoothing && !m_paused && m_view == View::Connections;
    if (run != m_smoothTimer->isActive())
        run ? m_smoothTimer->start() : m_smoothTimer->stop();
}

void TuiApp::setNotice(QString &slot, const QString &text)
{
    if (slot == text)
        return;
    slot = text;
    requestRedraw();
}

QString TuiApp::currentNotice() const
{
    if (m_filterEditing && !m_filterError.isEmpty())
        return m_filterError;
    if (m_exportPrompt && !m_exportExisting.isEmpty())
        return QStringLiteral("The file exists. Enter again overwrites it.");
    if (!m_sourceNotice.isEmpty())
        return m_sourceNotice;
    if (m_view != View::Connections)
        return {};
    return !m_permissionNotice.isEmpty() ? m_permissionNotice : m_accountingNotice;
}

int TuiApp::bodyHeight() const
{
    return m_screen ? m_screen->bodyHeight(!currentNotice().isEmpty()) : 0;
}

const qiftop::backend::ProcessDetails *TuiApp::detailsFor(const Connection &c) const
{
    if (!c.process.valid())
        return nullptr;
    const auto it = m_procDetails.constFind(c.process.pid);
    // Another name: the pid has been reused (or the process called exec).
    return it != m_procDetails.constEnd() && it->comm == c.process.comm ? &*it : nullptr;
}

} // namespace qiftop::tui
