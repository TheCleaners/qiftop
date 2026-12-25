#include "MainWindow.h"

#include <algorithm>

#include "ConnectionFilterProxy.h"
#include "ConnectionFlowDelegate.h"
#include "ConnectionTreeView.h"
#include "ConnectionModel.h"
#include "GuiTheme.h"
#include "InterfaceFilterProxy.h"
#include "InterfaceNameDelegate.h"
#include "NetworkModel.h"
#include "RowGaugeDelegate.h"
#include "SettingsDialog.h"
#include "TrayManager.h"
#include "backend/PlatformInfo.h"
#include "config/Settings.h"
#include "dns/DnsResolver.h"
#include "util/ConnectionHeuristics.h"
#include "util/Exportable.h"
#include "util/Exporter.h"
#include "util/ConnectionFilter.h"
#include "util/HandoffClient.h"
#include "util/HandoffServer.h"
#include "util/Logging.h"
#include "util/PrivilegeEscalator.h"
#include "util/Printable.h"
#include "util/Units.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QFileDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QScopeGuard>
#include <QShortcut>
#include <QItemSelectionModel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProcess>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTableView>
#include <QTreeView>
#include <QComboBox>

#include "ui/ConnectionGroupProxy.h"
#include "ui/ConnectionAttributionDelegate.h"
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QSizePolicy>
#include <QLineEdit>
#include <QToolTip>
#include <QVBoxLayout>

#include <functional>
#include <memory>
#include <utility>

MainWindow::MainWindow(Settings          *settings,
                       NetworkMonitor    *netMonitor,
                       ConnectionMonitor *connMonitor,
                       DnsResolver       *dnsResolver,
                       QWidget           *parent)
    : QMainWindow(parent)
    , m_settings(settings)
    , m_netMonitor(netMonitor)
    , m_connMonitor(connMonitor)
    , m_dnsResolver(dnsResolver)
{
    setupUi();
    setupMenuAndToolbar();
    applySettingsToUi();
    readUiState();
    installShortcuts();

    // Toolbar button + View submenu for the iface filter only apply on
    // the Connections tab; toggle their state whenever the tab changes,
    // and once at startup.
    connect(m_tabs, &QTabWidget::currentChanged,
            this,   [this](int) { updateConnIfaceFilterVisibility(); });
    updateConnIfaceFilterVisibility();

    // Right-click on interface rows -> "Add to/Remove from tray summary".
    m_netView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_netView, &QWidget::customContextMenuRequested,
            this,      &MainWindow::showInterfaceContextMenu);

    // Tray. On freshly-spawned privileged instances the StatusNotifier host
    // (panel / SNI watcher on the user's session bus) often isn't reachable
    // yet — root may need a moment to authenticate against the user's DBus,
    // or the panel hasn't noticed us yet. Retry availability for up to ~30s.
    m_tray = new TrayManager(m_settings, this);
    connect(m_tray, &TrayManager::showWindowRequested, this, [this] {
        setWindowState(windowState() & ~Qt::WindowMinimized); // stays maximized
        show();
        raise();
        activateWindow();
    });
    connect(m_tray, &TrayManager::pauseToggled, m_pauseAction, &QAction::setChecked);
    connect(m_tray, &TrayManager::quitRequested, this, &MainWindow::quitFromTray);

    auto tryShowTray = [this]() -> bool {
        if (!m_tray->isAvailable()) return false;
        m_tray->setVisible(true);
        qCInfo(lcVerbose) << "tray: visible";
        // Tray just became available: refresh anything keyed off it
        // (e.g. File → "Close to tray" visibility).
        applySettingsToUi();
        return true;
    };
    if (!tryShowTray()) {
        qCInfo(lcVerbose) << "tray: not available at startup; will retry";
        auto *retry = new QTimer(this);
        retry->setInterval(1000);
        auto attempt = std::make_shared<int>(0);
        connect(retry, &QTimer::timeout, this, [this, retry, tryShowTray, attempt] {
            if (tryShowTray() || ++(*attempt) >= 30) {
                if (*attempt >= 30) {
                    qCWarning(lcVerbose) << "tray: gave up after 30 retries "
                                            "(no StatusNotifier host on session bus?)";
                    // Started with --tray, but there is no tray to be found in.
                    if (!isVisible() && !m_proxyMode)
                        showMinimized();
                }
                retry->stop();
                retry->deleteLater();
            }
        });
        retry->start();
    }

    // Persist UI state on real application quit (covers hide-to-tray scenarios).
    connect(qApp, &QCoreApplication::aboutToQuit, this, &MainWindow::writeUiState);

    connect(m_settings,    &Settings::changed,
            this,          &MainWindow::onSettingsChanged);
    connect(m_netMonitor,  &NetworkMonitor::statsUpdated,
            this,          &MainWindow::onStatsUpdated);
    connect(m_connMonitor, &ConnectionMonitor::connectionsUpdated,
            this,          &MainWindow::onConnectionsUpdated);
    connect(m_connMonitor, &ConnectionMonitor::connectionsAttributionRefined,
            this,          &MainWindow::onConnectionsAttributionRefined);
    connect(m_connMonitor, &ConnectionMonitor::attributionEagernessChanged,
            this, [this](const QString &mode) {
                // Reflect the agent's effective mode in the combo tooltip so
                // the user can see when another client (or the config) is
                // driving a different level than they requested.
                if (m_attrEagernessCombo)
                    m_attrEagernessCombo->setToolTip(
                        tr("Runtime attribution eagerness. Agent effective: %1.")
                            .arg(mode));
            });
    connect(m_connMonitor, &ConnectionMonitor::permissionDenied,
            this,          &MainWindow::onConnectionsPermissionDenied);
    connect(m_connMonitor, &ConnectionMonitor::accountingUnavailable,
            this,          &MainWindow::onConnectionsAccountingUnavailable);
    connect(m_connMonitor, &ConnectionMonitor::accountingRestored, this, [this] {
        if (m_bannerKind == BannerKind::Accounting) showBanner(BannerKind::None, {});
    });
    connect(m_netMonitor, &NetworkMonitor::availableChanged,
            this,         &MainWindow::onBackendAvailableChanged);
    // On-demand process details (exe/cmdline/cwd) arriving from the
    // agent's GetProcessDetails RPC — cache by pid and refresh the
    // grouped-view tooltips so the next hover shows the enriched data.
    // The cache is bounded (clear-on-overflow, repopulated on demand)
    // so heavy pid churn can't grow it without bound.
    connect(m_connMonitor, &ConnectionMonitor::processDetailsReady, this,
            [this](const qiftop::backend::ProcessDetails &d) {
                if (d.pid <= 0) return;
                constexpr qsizetype kProcDetailsCacheMax = 1024;
                if (m_procDetails.size() >= kProcDetailsCacheMax
                    && !m_procDetails.contains(d.pid))
                    m_procDetails.clear();
                auto shown = d;
                for (QString *s : {&shown.comm, &shown.exe, &shown.cmdline, &shown.cwd})
                    *s = util::printable(std::move(*s));
                m_procDetails.insert(d.pid, shown);
                if (m_connGroupProxy) m_connGroupProxy->refreshGroupTooltips();
                emit processDetailsCached(d.pid);
            });
}

MainWindow::~MainWindow() = default;

void MainWindow::setupUi()
{
    setWindowTitle(tr("qiftop — Network Monitor"));
    resize(QSize(1180, 680).boundedTo(screen()->availableSize() - QSize(0, 40)));

    // --- Interfaces tab ---
    m_netModel = new NetworkModel(this);
    m_netProxy = new InterfaceFilterProxy(this);
    m_netProxy->setSourceModel(m_netModel);
    m_netProxy->setSortRole(NetworkModel::SortRole);

    m_netView = new QTableView;
    m_netView->setObjectName(QStringLiteral("netView"));
    m_netView->setModel(m_netProxy);
    m_netView->setSortingEnabled(true);
    m_netView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_netView->setAlternatingRowColors(true);
    m_netView->verticalHeader()->setVisible(false);
    m_netView->setShowGrid(false);
    m_netView->horizontalHeader()->setStretchLastSection(false);
    m_netView->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_netView->horizontalHeader()->setHighlightSections(false);
    m_netView->horizontalHeader()->setSectionResizeMode(
        static_cast<int>(NetworkModel::Column::Name), QHeaderView::Stretch);
    auto *ifaceDelegate = new InterfaceNameDelegate(m_netView, m_netView);
    ifaceDelegate->setSettings(m_settings);
    m_netView->setItemDelegateForColumn(
        static_cast<int>(NetworkModel::Column::Name), ifaceDelegate);
    // General delegate paints the row-spanning bandwidth gauge under the
    // numeric/status columns; the Name column's InterfaceNameDelegate paints
    // the same backdrop under its rich text (it inherits RowGaugeDelegate).
    m_netView->setItemDelegate(new RowGaugeDelegate(m_netView, m_netView));
    // Repaint when the tray-summary selection changes so the eye glyph updates.
    connect(m_settings, &Settings::changed, m_netView, [this] {
        m_netView->viewport()->update();
    });
    m_netView->sortByColumn(static_cast<int>(NetworkModel::Column::Name),
                            Qt::AscendingOrder);
    // The model resets whenever an interface comes or goes, which on a
    // container host is all the time. Keep the selection.
    connect(m_netModel, &QAbstractItemModel::modelAboutToBeReset, this, [this] {
        m_selectedIfaces.clear();
        for (const QModelIndex &idx : m_netView->selectionModel()->selectedRows())
            m_selectedIfaces << idx.data().toString();
        const QModelIndex cur = m_netView->currentIndex();
        m_currentIface = {cur.siblingAtColumn(0).data().toString(), cur.column()};
    });
    connect(m_netProxy, &QAbstractItemModel::modelReset, this, [this] {
        auto *sel = m_netView->selectionModel();
        // Setting the current row would scroll to it.
        const bool autoScroll = m_netView->hasAutoScroll();
        m_netView->setAutoScroll(false);
        const auto restore = qScopeGuard([&] { m_netView->setAutoScroll(autoScroll); });
        for (int row = 0; row < m_netProxy->rowCount(); ++row) {
            const QModelIndex idx  = m_netProxy->index(row, 0);
            const QString     name = idx.data().toString();
            if (name == m_currentIface.first)
                sel->setCurrentIndex(idx.siblingAtColumn(std::max(0, m_currentIface.second)),
                                     QItemSelectionModel::NoUpdate);
            if (m_selectedIfaces.contains(name))
                sel->select(idx, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
    });

    // Right-click on the interfaces table header → checkable per-column
    // visibility toggles. Visual order + width persistence already lives
    // in saveHeaderState(); this menu only manages hidden-ness on top.
    m_netView->horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_netView->horizontalHeader(), &QWidget::customContextMenuRequested,
            this, &MainWindow::showNetHeaderMenu);
    // Allow drag-reordering of columns (state captured by saveState()).
    m_netView->horizontalHeader()->setSectionsMovable(true);

    // --- Connections tab ---
    m_connModel = new ConnectionModel(this);
    m_connModel->setDnsResolver(m_dnsResolver);

    m_connProxy = new ConnectionFilterProxy(this);
    m_connProxy->setSourceModel(m_connModel);
    m_connProxy->setSortRole(ConnectionModel::SortRole);

    // Group proxy: pass-through in Flat mode (default), tree-of-groups
    // in the by-X modes. Sits BETWEEN the filter proxy and the view so
    // grouping always sees post-filter rows. Mode is applied in
    // applySettingsToUi() based on Settings::connectionViewMode().
    m_connGroupProxy = new ConnectionGroupProxy(this);
    m_connGroupProxy->setSourceModel(m_connProxy);

    m_connView = new ConnectionTreeView;
    m_connView->setObjectName(QStringLiteral("connView"));
    m_connView->setModel(m_connGroupProxy);
    m_connGroupProxy->setProcessDetailsCache(&m_procDetails);
    // Prefetch on-demand process details when the user expands a
    // ByProcess group (bounded, intuitive: you expand to inspect → the
    // exe/cmdline/cwd are fetched so they're ready on hover). No-op on
    // backends without the RPC (in-process / old agent).
    connect(m_connView, &QTreeView::expanded, this,
            [this](const QModelIndex &idx) {
                if (!m_connGroupProxy || !m_connMonitor) return;
                const qint32 pid = m_connGroupProxy->representativePid(idx);
                if (pid <= 0) return;
                const auto it = m_procDetails.constFind(pid);
                bool needFetch = (it == m_procDetails.constEnd());
                if (!needFetch) {
                    // PID-reuse guard: if the cached entry's comm no
                    // longer matches the group's live comm, the kernel
                    // recycled the pid for a different process — drop
                    // the stale entry and re-request.
                    const QString liveComm =
                        m_connGroupProxy->index(0, 0, idx)
                            .data(ConnectionModel::ProcessCommRole).toString();
                    if (!liveComm.isEmpty() && !it->comm.isEmpty()
                        && it->comm != liveComm) {
                        m_procDetails.remove(pid);
                        needFetch = true;
                    }
                }
                if (needFetch)
                    m_connMonitor->requestProcessDetails(pid);
            });
    m_connView->setSortingEnabled(true);
    m_connView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_connView->setAlternatingRowColors(true);
    // Variable row heights: the Flow column wraps long content (e.g.
    // big IPv6 endpoints in a narrow window) and the affected row grows
    // to fit. uniformRowHeights MUST be off for per-row heights — the
    // view then takes the per-row max of all columns' sizeHints, and
    // only the Flow column reports a multi-line height.
    m_connView->setUniformRowHeights(false);
    // Only Flow wraps, and does so itself; the others would break names at a
    // hyphen and then shorten them to "br-...".
    m_connView->setWordWrap(false);
    // Flat-mode defaults — match v0.1's QTableView geometry exactly so
    // the RowGaugeDelegate / ConnectionFlowDelegate keep painting at
    // the same coordinates. The mode-switch path in applySettingsToUi()
    // toggles these for the grouped modes.
    m_connView->setRootIsDecorated(false);
    m_connView->setItemsExpandable(false);
    m_connView->setIndentation(0);
    m_connView->setExpandsOnDoubleClick(false);
    m_connView->header()->setStretchLastSection(false);
    static_cast<ConnectionTreeView *>(m_connView)->setStretchColumn(
        static_cast<int>(ConnectionModel::Column::Flow), 260);
    // Starting widths; the user's own are restored in readUiState().
    for (const auto &[col, width] : {std::pair{ConnectionModel::Column::Iface, 120},
                                     {ConnectionModel::Column::RxRate, 90},
                                     {ConnectionModel::Column::TxRate, 90},
                                     {ConnectionModel::Column::RxTotal, 85},
                                     {ConnectionModel::Column::TxTotal, 85},
                                     {ConnectionModel::Column::Process, 170},
                                     {ConnectionModel::Column::Container, 140}})
        m_connView->header()->resizeSection(static_cast<int>(col), width);
    // When the Flow column width changes (window resize, user drag), the
    // wrapped-content row heights must be recomputed — QTreeView caches
    // per-row heights and won't re-measure on its own. Debounce via a
    // 0-timer so a burst of resize events coalesces into one relayout.
    {
        auto *relayout = new QTimer(this);
        relayout->setSingleShot(true);
        relayout->setInterval(0);
        connect(relayout, &QTimer::timeout, this, [this] {
            if (m_connView) m_connView->doItemsLayout();
        });
        connect(m_connView->header(), &QHeaderView::sectionResized, this,
                [relayout](int logical, int, int) {
                    if (logical == static_cast<int>(ConnectionModel::Column::Flow))
                        relayout->start();
                });
    }
    m_connFlowDelegate = new ConnectionFlowDelegate(m_connView);
    m_connView->setItemDelegateForColumn(
        static_cast<int>(ConnectionModel::Column::Flow),
        m_connFlowDelegate);
    // Default delegate for the other columns: paints the row-spanning
    // throughput gauge background before chaining to the standard styled
    // item rendering. Owned by the view (parent).
    m_connView->setItemDelegate(new RowGaugeDelegate(m_connView, m_connView));
    // Process + Container columns get a richer delegate that paints
    // a small grey pid badge / chain-depth chevron next to the
    // primary text. It inherits from RowGaugeDelegate so the
    // throughput gauge still works underneath.
    auto *attribDelegate = new ConnectionAttributionDelegate(m_connView, m_connView);
    m_connView->setItemDelegateForColumn(
        static_cast<int>(ConnectionModel::Column::Process), attribDelegate);
    m_connView->setItemDelegateForColumn(
        static_cast<int>(ConnectionModel::Column::Container), attribDelegate);
    // Max columns are only meaningful with the gauge enabled; hide by
    // default and (un)hide in applySettingsToUi() based on the setting.
    m_connView->setColumnHidden(
        static_cast<int>(ConnectionModel::Column::RxMax), true);
    m_connView->setColumnHidden(
        static_cast<int>(ConnectionModel::Column::TxMax), true);
    // Attribution columns start hidden here; applySettingsToUi() reveals
    // them when BOTH the user preference (shown by default) and the
    // agent's matching wire-attribution token are present. The Settings >
    // Display sub-section and the header right-click menu toggle the
    // preference.
    m_connView->setColumnHidden(
        static_cast<int>(ConnectionModel::Column::Process), true);
    m_connView->setColumnHidden(
        static_cast<int>(ConnectionModel::Column::Container), true);
    m_connView->sortByColumn(static_cast<int>(ConnectionModel::Column::RxRate),
                             Qt::DescendingOrder);
    m_connView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_connView, &QWidget::customContextMenuRequested,
            this,        &MainWindow::showConnectionContextMenu);
    // Enter / double-click on a flow.
    connect(m_connView, &QAbstractItemView::activated, this,
            [this](const QModelIndex &idx) { showConnectionDetails(connSourceRow(idx)); });
    // Groups appear one by one as traffic does: open like the ones that were
    // there when the view was switched. Not a user action, so no details are
    // fetched for them (`expanded` stays silent).
    connect(m_connGroupProxy, &QAbstractItemModel::rowsInserted, this,
            [this](const QModelIndex &parent, int first, int last) {
                if (parent.isValid()
                    || m_connGroupProxy->viewMode() == Settings::ConnectionViewMode::Flat)
                    return;
                const QSignalBlocker block(m_connView);
                for (int row = first; row <= last; ++row)
                    m_connView->expand(m_connGroupProxy->index(row, 0));
            });

    // Right-click on the connections table header → per-column visibility
    // toggles. Same model as the interfaces header (above).
    m_connView->header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_connView->header(), &QWidget::customContextMenuRequested,
            this, &MainWindow::showConnHeaderMenu);
    m_connView->header()->setSectionsMovable(true);

    // Empty-state placeholder: a centered hint shown when the model has
    // zero rows. Parented to the viewport so it scrolls with the (empty)
    // canvas and inherits the table's palette. Visibility is driven by
    // onConnectionsUpdated() and the proxy's rowsInserted/rowsRemoved.
    m_connEmptyOverlay = new QLabel(m_connView->viewport());
    m_connEmptyOverlay->setObjectName(QStringLiteral("connEmptyOverlay"));
    m_connEmptyOverlay->setAlignment(Qt::AlignCenter);
    m_connEmptyOverlay->setWordWrap(true);
    m_connEmptyOverlay->setTextFormat(Qt::RichText);
    updateEmptyHint();
    m_connEmptyOverlay->setForegroundRole(QPalette::PlaceholderText);
    m_connEmptyOverlay->setContextMenuPolicy(Qt::NoContextMenu);
    m_connEmptyOverlay->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_connEmptyOverlay->hide();
    // Keep the overlay sized to the viewport. We install a single
    // eventFilter on the viewport (Show/Resize) and re-layout in the
    // handler. installEventFilter is set later, after m_connView is
    // fully constructed.
    m_connView->viewport()->installEventFilter(this);
    m_connView->installEventFilter(this);
    m_netView->installEventFilter(this);
    // Toggle visibility whenever the proxy gains/loses rows. Using the
    // proxy (not the source model) is intentional: a filter that hides
    // every row should also show the empty-state, with copy adjusted
    // by the existing text (which already mentions "check the filter").
    auto refreshEmpty = [this] {
        if (!m_connEmptyOverlay || !m_connProxy) return;
        const bool empty = m_connProxy->rowCount() == 0;
        m_connEmptyOverlay->setVisible(empty);
        if (empty) {
            m_connEmptyOverlay->resize(m_connView->viewport()->size());
            m_connEmptyOverlay->move(0, 0);
        }
    };
    connect(m_connProxy, &QAbstractItemModel::rowsInserted,       this, refreshEmpty);
    connect(m_connProxy, &QAbstractItemModel::rowsRemoved,        this, refreshEmpty);
    connect(m_connProxy, &QAbstractItemModel::modelReset,         this, refreshEmpty);
    connect(m_connProxy, &QAbstractItemModel::layoutChanged,      this, refreshEmpty);
    refreshEmpty();

    m_tabs = new QTabWidget(this);
    m_tabs->setObjectName(QStringLiteral("mainTabs"));
    m_tabs->addTab(m_netView,  tr("Interfaces"));

    // Wrap the connections view in a vbox so we can stack a privilege banner
    // above it without restructuring the tab widget later.
    auto *connTab    = new QWidget;
    m_connTab        = connTab;
    auto *connLayout = new QVBoxLayout(connTab);
    connLayout->setContentsMargins(0, 0, 0, 0);
    connLayout->setSpacing(0);

    m_connBanner = new QFrame;
    m_connBanner->setObjectName(QStringLiteral("connBanner"));
    m_connBanner->setFrameShape(QFrame::StyledPanel);
    m_connBanner->setStyleSheet(QStringLiteral(
        "QFrame#connBanner {"
        "  background: palette(highlight);"
        "  border: none;"
        "  padding: 6px;"
        "}"
        "QFrame#connBanner QLabel { color: palette(highlighted-text); }"));
    auto *bannerLayout = new QHBoxLayout(m_connBanner);
    bannerLayout->setContentsMargins(8, 4, 8, 4);
    m_connBannerLbl = new QLabel(m_connBanner);
    m_connBannerLbl->setObjectName(QStringLiteral("connBannerLabel"));
    m_connBannerLbl->setWordWrap(true);
    m_connBannerRelaunchBtn = new QPushButton(
        QIcon::fromTheme(QStringLiteral("system-lock-screen")),
        tr("Relaunch as administrator"), m_connBanner);
    connect(m_connBannerRelaunchBtn, &QPushButton::clicked, this, &MainWindow::relaunchAsAdmin);
    bannerLayout->addWidget(m_connBannerLbl, /*stretch*/ 1);
    bannerLayout->addWidget(m_connBannerRelaunchBtn);
    m_connBanner->setVisible(false);

    connLayout->addWidget(m_connBanner);
    connLayout->addWidget(m_connView);

    m_tabs->addTab(connTab, tr("Connections"));
    setCentralWidget(m_tabs);

    // --- Status bar ---
    m_statusInterfaces  = new QLabel(tr("0 interfaces"));
    m_statusConnections = new QLabel(tr("0 connections"));
    m_statusConnections->setObjectName(QStringLiteral("statusConnections"));
    m_statusThroughput  = new QLabel(QStringLiteral("↓ 0 B/s   ↑ 0 B/s"));
    m_statusThroughput->setObjectName(QStringLiteral("statusThroughput"));
    m_statusThroughput->setToolTip(tr("Current traffic through this machine's network cards"));
    m_statusBackend     = new QLabel(tr("backend: unknown"));
    m_statusBackend->setObjectName(QStringLiteral("statusBackend"));
    m_statusBackend->setToolTip(tr("Active data source. Hover the value once "
                                   "set for the agent version and capabilities."));
    statusBar()->addPermanentWidget(m_statusBackend);
    statusBar()->addPermanentWidget(m_statusInterfaces);
    statusBar()->addPermanentWidget(m_statusConnections);
    statusBar()->addPermanentWidget(m_statusThroughput);
}

void MainWindow::setupMenuAndToolbar()
{
    // --- Build the shared export actions first; both menus reference them. ---
    m_exportIfacesJsonAct = new QAction(tr("Interfaces as &JSON…"), this);
    m_exportIfacesCsvAct  = new QAction(tr("Interfaces as &CSV…"),  this);
    m_exportConnsJsonAct  = new QAction(tr("Connections as J&SON…"), this);
    m_exportConnsCsvAct   = new QAction(tr("Connections as CS&V…"),  this);
    m_copyIfacesJsonAct   = new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")),
                                        tr("&Interfaces as JSON"), this);
    m_copyIfacesCsvAct    = new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")),
                                        tr("I&nterfaces as CSV"),  this);
    m_copyConnsJsonAct    = new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")),
                                        tr("&Connections as JSON"), this);
    m_copyConnsCsvAct     = new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")),
                                        tr("Co&nnections as CSV"),  this);
    m_copyConnsCsvAct->setObjectName(QStringLiteral("copyConnsCsv"));
    // Wire up export / copy actions via lambdas — each call site differs
    // only by (model, format, sink, basename), so a single helper keeps
    // the slot machinery footprint down.
    using EF = ExportFormat;
    using ES = ExportSink;
    connect(m_exportIfacesJsonAct, &QAction::triggered, this, [this] {
        runExport(m_netModel, m_netProxy,  EF::Json, ES::File,      QStringLiteral("interfaces"));  });
    connect(m_exportIfacesCsvAct,  &QAction::triggered, this, [this] {
        runExport(m_netModel, m_netProxy,  EF::Csv,  ES::File,      QStringLiteral("interfaces"));  });
    connect(m_exportConnsJsonAct,  &QAction::triggered, this, [this] {
        runExport(m_connModel, m_connProxy, EF::Json, ES::File,      QStringLiteral("connections")); });
    connect(m_exportConnsCsvAct,   &QAction::triggered, this, [this] {
        runExport(m_connModel, m_connProxy, EF::Csv,  ES::File,      QStringLiteral("connections")); });
    connect(m_copyIfacesJsonAct,   &QAction::triggered, this, [this] {
        runExport(m_netModel, m_netProxy,  EF::Json, ES::Clipboard, QStringLiteral("interfaces"));  });
    connect(m_copyIfacesCsvAct,    &QAction::triggered, this, [this] {
        runExport(m_netModel, m_netProxy,  EF::Csv,  ES::Clipboard, QStringLiteral("interfaces"));  });
    connect(m_copyConnsJsonAct,    &QAction::triggered, this, [this] {
        runExport(m_connModel, m_connProxy, EF::Json, ES::Clipboard, QStringLiteral("connections")); });
    connect(m_copyConnsCsvAct,     &QAction::triggered, this, [this] {
        runExport(m_connModel, m_connProxy, EF::Csv,  ES::Clipboard, QStringLiteral("connections")); });

    // --- Menus ---
    auto *fileMenu = menuBar()->addMenu(tr("&File"));

    auto *exportMenu = fileMenu->addMenu(
        QIcon::fromTheme(QStringLiteral("document-save-as")), tr("&Export"));
    exportMenu->addAction(m_exportIfacesJsonAct);
    exportMenu->addAction(m_exportIfacesCsvAct);
    exportMenu->addSeparator();
    exportMenu->addAction(m_exportConnsJsonAct);
    exportMenu->addAction(m_exportConnsCsvAct);

    auto *copyMenu = fileMenu->addMenu(
        QIcon::fromTheme(QStringLiteral("edit-copy")), tr("&Copy to clipboard"));
    copyMenu->addAction(m_copyIfacesJsonAct);
    copyMenu->addAction(m_copyIfacesCsvAct);
    copyMenu->addSeparator();
    copyMenu->addAction(m_copyConnsJsonAct);
    copyMenu->addAction(m_copyConnsCsvAct);

    fileMenu->addSeparator();
    // Hides the window to the tray, or closes it when that is off or there is
    // no tray. applySettingsToUi() words it accordingly.
    m_closeAction = fileMenu->addAction(
        QIcon::fromTheme(QStringLiteral("window-close")),
        tr("&Close"));
    m_closeAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+W")));
    connect(m_closeAction, &QAction::triggered, this, &QWidget::close);

    m_quitAction = fileMenu->addAction(QIcon::fromTheme(QStringLiteral("application-exit")),
                                       tr("&Quit"), this, &MainWindow::quitFromTray);
    // Use Ctrl+Q explicitly (which happens to match QKeySequence::Quit on
    // Linux/Win; macOS users still get Cmd+Q from system-wide menu key
    // equivalents).
    m_quitAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Q")));
    m_quitAction->setShortcutContext(Qt::ApplicationShortcut);

    auto *editMenu = menuBar()->addMenu(tr("&Edit"));
    m_settingsAction = editMenu->addAction(
        QIcon::fromTheme(QStringLiteral("preferences-system")),
        tr("&Preferences…"), this, &MainWindow::openSettingsDialog);
    m_settingsAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+,")));
    m_settingsAction->setShortcutContext(Qt::ApplicationShortcut);
    m_settingsAction->setToolTip(tr("Preferences"));

    // --- Toolbar ---
    auto *toolbar = addToolBar(tr("Main"));
    m_toolbar = toolbar;
    toolbar->setObjectName(QStringLiteral("MainToolbar"));
    toolbar->setMovable(false);
    toolbar->setToolButtonStyle(Qt::ToolButtonIconOnly);

    m_pauseAction = toolbar->addAction(
        QIcon::fromTheme(QStringLiteral("media-playback-pause")), tr("Pause"));
    m_pauseAction->setObjectName(QStringLiteral("pauseAction"));
    m_pauseAction->setCheckable(true);
    m_pauseAction->setToolTip(tr("Pause updates"));
    connect(m_pauseAction, &QAction::toggled, this, &MainWindow::togglePaused);

    toolbar->addSeparator();

    // Export tool button: icon with an instant-popup format menu, sharing the
    // same QActions as the File→Export submenu.
    auto *exportBtn = new QToolButton(toolbar);
    exportBtn->setIcon(QIcon::fromTheme(QStringLiteral("document-save-as")));
    exportBtn->setText(tr("Export"));
    exportBtn->setToolTip(tr("Export…"));
    exportBtn->setPopupMode(QToolButton::InstantPopup);
    auto *exportBtnMenu = new QMenu(exportBtn);
    exportBtnMenu->addAction(m_exportIfacesJsonAct);
    exportBtnMenu->addAction(m_exportIfacesCsvAct);
    exportBtnMenu->addSeparator();
    exportBtnMenu->addAction(m_exportConnsJsonAct);
    exportBtnMenu->addAction(m_exportConnsCsvAct);
    exportBtnMenu->addSeparator();
    auto *copyBtnSubmenu = exportBtnMenu->addMenu(
        QIcon::fromTheme(QStringLiteral("edit-copy")), tr("Copy to clipboard"));
    copyBtnSubmenu->addAction(m_copyIfacesJsonAct);
    copyBtnSubmenu->addAction(m_copyIfacesCsvAct);
    copyBtnSubmenu->addSeparator();
    copyBtnSubmenu->addAction(m_copyConnsJsonAct);
    copyBtnSubmenu->addAction(m_copyConnsCsvAct);
    exportBtn->setMenu(exportBtnMenu);
    toolbar->addWidget(exportBtn);

    toolbar->addSeparator();
    toolbar->addAction(m_settingsAction);

    // --- "Show connections on" filter -----------------------------------
    // Single QMenu, owned by the window, installed both as a popup on a
    // toolbar QToolButton (visible only when the Connections tab is
    // active) and as a submenu in the View menu (enabled only when the
    // Connections tab is active). Contents are rebuilt on every stats
    // tick by rebuildConnIfaceFilterMenu().
    m_connIfaceFilterMenu = new QMenu(tr("Show connections on"), this);
    connect(m_connIfaceFilterMenu, &QMenu::aboutToShow, this, [this] {
        const QStringList shown = m_settings->connectionVisibleIfaces();
        for (QAction *a : m_connIfaceFilterMenu->actions())
            a->setChecked(a->data().isValid() ? shown.contains(a->data().toString())
                                              : shown.isEmpty()); // "All interfaces"
    });

    toolbar->addSeparator();
    m_connIfaceFilterBtn = new QToolButton(toolbar);
    m_connIfaceFilterBtn->setObjectName(QStringLiteral("connIfaceFilterBtn"));
    m_connIfaceFilterBtn->setIcon(QIcon::fromTheme(QStringLiteral("view-filter")));
    m_connIfaceFilterBtn->setText(tr("All interfaces"));
    m_connIfaceFilterBtn->setToolTip(tr("Show connections on…"));
    m_connIfaceFilterBtn->setPopupMode(QToolButton::MenuButtonPopup);
    m_connIfaceFilterBtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_connIfaceFilterBtn->setAutoRaise(false); // render as a discrete button
    m_connIfaceFilterBtn->setMenu(m_connIfaceFilterMenu);
    // Clicking the main button face (not the arrow) just pops the menu too.
    connect(m_connIfaceFilterBtn, &QToolButton::clicked, m_connIfaceFilterBtn,
            &QToolButton::showMenu);
    m_connIfaceFilterToolbarAct = toolbar->addWidget(m_connIfaceFilterBtn);

    // "View as" dropdown (Flat / by Interface / by Container / by
    // Process). Same visibility rules as the iface filter button —
    // only the Connections tab cares — wired up via
    // updateConnIfaceFilterVisibility() below.
    auto *viewModeBox    = new QWidget(toolbar);
    viewModeBox->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    auto *viewModeLayout = new QHBoxLayout(viewModeBox);
    viewModeLayout->setContentsMargins(6, 0, 0, 0);
    viewModeLayout->setSpacing(6);
    auto *viewModeLabel  = new QLabel(tr("View:"), viewModeBox);
    viewModeLabel->setForegroundRole(QPalette::WindowText);
    m_connViewModeCombo  = new QComboBox(viewModeBox);
    m_connViewModeCombo->setObjectName(QStringLiteral("connViewModeCombo"));
    m_connViewModeCombo->addItem(tr("Flat"),
                                 static_cast<int>(Settings::ConnectionViewMode::Flat));
    m_connViewModeCombo->addItem(tr("by Interface"),
                                 static_cast<int>(Settings::ConnectionViewMode::ByInterface));
    m_connViewModeCombo->addItem(tr("by Container"),
                                 static_cast<int>(Settings::ConnectionViewMode::ByContainer));
    m_connViewModeCombo->addItem(tr("by Process"),
                                 static_cast<int>(Settings::ConnectionViewMode::ByProcess));
    m_connViewModeCombo->setToolTip(tr(
        "Group connections. \"Flat\" matches the classic iftop view."));
    m_connViewModeCombo->setCurrentIndex(
        static_cast<int>(m_settings->connectionViewMode()));
    connect(m_connViewModeCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [this](int i) {
                if (i < 0) return;
                m_settings->setConnectionViewMode(
                    static_cast<Settings::ConnectionViewMode>(i));
            });
    viewModeLayout->addWidget(viewModeLabel);
    viewModeLayout->addWidget(m_connViewModeCombo);
    m_connViewModeToolbarAct = toolbar->addWidget(viewModeBox);

    // "Attribution:" eagerness dropdown — drives the agent's runtime
    // SetDesiredAttributionEagerness hint. Visible only when the active
    // backend advertises `attribution-eagerness-hints` (set in
    // applySettingsToUi via m_attrEagernessToolbarAct). Persisted +
    // re-asserted by the heartbeat. "Default" clears the client's hint so
    // the agent falls back to its agent.conf default.
    auto *eagerBox    = new QWidget(toolbar);
    eagerBox->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    auto *eagerLayout = new QHBoxLayout(eagerBox);
    eagerLayout->setContentsMargins(6, 0, 0, 0);
    eagerLayout->setSpacing(6);
    auto *eagerLabel  = new QLabel(tr("Attribution:"), eagerBox);
    eagerLabel->setForegroundRole(QPalette::WindowText);
    m_attrEagernessCombo = new QComboBox(eagerBox);
    m_attrEagernessCombo->setObjectName(QStringLiteral("attrEagernessCombo"));
    m_attrEagernessCombo->addItem(tr("Default"), QString());
    m_attrEagernessCombo->addItem(tr("Off"),      QStringLiteral("off"));
    m_attrEagernessCombo->addItem(tr("Balanced"), QStringLiteral("balanced"));
    m_attrEagernessCombo->addItem(tr("Eager"),    QStringLiteral("eager"));
    m_attrEagernessCombo->setToolTip(tr(
        "Ask the agent to spend more or less effort attributing flows to "
        "processes/containers at runtime. \"Eager\" recovers container flows "
        "faster (more /proc + netns work); \"Off\" stops bulk attribution; "
        "\"Default\" uses the agent's configured setting."));
    connect(m_attrEagernessCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [this](int i) {
                if (i < 0 || !m_attrEagernessCombo) return;
                const QString mode = m_attrEagernessCombo->itemData(i).toString();
                m_settings->setAttributionEagerness(mode);
                if (m_connMonitor)
                    m_connMonitor->setDesiredAttributionEagerness(
                        mode.isEmpty() ? QStringLiteral("default") : mode);
            });
    eagerLayout->addWidget(eagerLabel);
    eagerLayout->addWidget(m_attrEagernessCombo);
    m_attrEagernessToolbarAct = toolbar->addWidget(eagerBox);
    m_attrEagernessToolbarAct->setVisible(false); // until caps say otherwise

    // Free-form filter expression bar, above the table it filters (in the
    // toolbar it ended up in the overflow menu on normal window sizes). The
    // trailing "?" action pops a persistent syntax cheat-sheet popup.
    auto *filterBox       = new QWidget(m_connTab);
    auto *filterLayout    = new QHBoxLayout(filterBox);
    filterLayout->setContentsMargins(6, 4, 6, 4);
    filterLayout->setSpacing(6);
    auto *filterLabel     = new QLabel(tr("Filter:"), filterBox);
    filterLabel->setForegroundRole(QPalette::WindowText);
    m_connFilterEdit      = new QLineEdit(filterBox);
    m_connFilterEdit->setObjectName(QStringLiteral("connFilterEdit"));
    m_connFilterEdit->setClearButtonEnabled(true);
    m_connFilterEdit->setPlaceholderText(
        tr("e.g.  firefox   or   proto:tcp and dport=443"));
    m_connFilterEdit->setToolTip(tr("Filter expression — click ? for syntax"));
    QAction *helpAct = m_connFilterEdit->addAction(
        QIcon::fromTheme(QStringLiteral("help-contextual"),
                         QIcon::fromTheme(QStringLiteral("help-about"),
                                          style()->standardIcon(QStyle::SP_MessageBoxQuestion))),
        QLineEdit::TrailingPosition);
    helpAct->setToolTip(tr("Filter syntax help"));
    connect(helpAct, &QAction::triggered, this, &MainWindow::showFilterHelp);
    filterLayout->addWidget(filterLabel);
    filterLayout->addWidget(m_connFilterEdit);
    connect(m_connFilterEdit, &QLineEdit::textChanged, this,
            &MainWindow::onConnFilterTextChanged);
    static_cast<QVBoxLayout *>(m_connTab->layout())->insertWidget(0, filterBox);

    // View menu: menu-bar + toolbar visibility toggles, pause mirror,
    // and the per-tab iface-filter submenu. The toolbar's built-in
    // toggleViewAction() defaults to the toolbar's title ("Main") which
    // is opaque to users — rename it to "Show Toolbar". Menu bar has no
    // built-in toggle action, so we wire one up by hand and resync its
    // checked state on aboutToShow (handles users hiding the bar via
    // any of the other paths — context menus, etc.).
    auto *viewMenu = menuBar()->addMenu(tr("&View"));
    m_menuBarToggleAction = viewMenu->addAction(tr("Show &Menu Bar"));
    m_menuBarToggleAction->setCheckable(true);
    m_menuBarToggleAction->setChecked(menuBar()->isVisible());
    connect(m_menuBarToggleAction, &QAction::toggled, this, [this](bool on) {
        if (QMenuBar *bar = menuBar())
            bar->setVisible(on);
    });
    QAction *tbToggle = toolbar->toggleViewAction();
    tbToggle->setText(tr("Show &Toolbar"));
    viewMenu->addAction(tbToggle);
    connect(viewMenu, &QMenu::aboutToShow, this, [this] {
        if (m_menuBarToggleAction)
            m_menuBarToggleAction->setChecked(menuBar()->isVisible());
    });
    viewMenu->addSeparator();
    viewMenu->addAction(m_pauseAction);
    viewMenu->addSeparator();

    // "Group Connections" radio submenu — mirrors the toolbar's view-mode
    // dropdown so the grouping modes are reachable from the menu bar too
    // (e.g. when the toolbar is hidden). Exclusive QActionGroup; each
    // action carries its ConnectionViewMode in data(). Enabled only on the
    // Connections tab (see updateConnIfaceFilterVisibility) and kept in
    // sync with the dropdown / Settings via applySettingsToUi().
    m_connViewModeMenu  = new QMenu(tr("&Group Connections"), this);
    m_connViewModeMenu->setObjectName(QStringLiteral("connViewModeMenu"));
    m_connViewModeGroup = new QActionGroup(this);
    m_connViewModeGroup->setExclusive(true);
    auto addViewModeAction = [this](const QString &text,
                                    Settings::ConnectionViewMode mode) {
        QAction *act = m_connViewModeMenu->addAction(text);
        act->setCheckable(true);
        act->setData(static_cast<int>(mode));
        act->setChecked(m_settings->connectionViewMode() == mode);
        m_connViewModeGroup->addAction(act);
    };
    addViewModeAction(tr("&Flat"),         Settings::ConnectionViewMode::Flat);
    addViewModeAction(tr("by &Interface"), Settings::ConnectionViewMode::ByInterface);
    addViewModeAction(tr("by &Container"), Settings::ConnectionViewMode::ByContainer);
    addViewModeAction(tr("by &Process"),   Settings::ConnectionViewMode::ByProcess);
    connect(m_connViewModeGroup, &QActionGroup::triggered, this,
            [this](QAction *act) {
                if (!act) return;
                m_settings->setConnectionViewMode(
                    static_cast<Settings::ConnectionViewMode>(act->data().toInt()));
            });
    m_connViewModeMenuAct = viewMenu->addMenu(m_connViewModeMenu);

    m_connIfaceFilterMenuAct = viewMenu->addMenu(m_connIfaceFilterMenu);

    // --- Help menu: About qiftop + About Qt -----------------------------
    // Kept minimal on purpose; "About qiftop" pops a dialog that shows
    // both client and (when reachable) agent metadata so users can
    // include exact version info in bug reports without grepping the
    // process tree.
    auto *helpMenu = menuBar()->addMenu(tr("&Help"));
    auto *shortcutsAct = helpMenu->addAction(
        tr("&Keyboard Shortcuts…"), this, &MainWindow::showShortcutsDialog);
    shortcutsAct->setShortcut(QKeySequence::HelpContents); // F1
    shortcutsAct->setShortcutContext(Qt::ApplicationShortcut);
    helpMenu->addSeparator();
    helpMenu->addAction(
        QIcon::fromTheme(QStringLiteral("help-about")),
        tr("&About qiftop…"), this, &MainWindow::showAboutDialog);
    helpMenu->addAction(tr("About &Qt…"), qApp, &QApplication::aboutQt);

    // Actions that are only in the menus lose their shortcuts while the menu
    // bar is hidden; belonging to the window as well keeps them working.
    addActions({m_closeAction, m_quitAction, m_settingsAction, shortcutsAct});
}

void MainWindow::applySettingsToUi()
{
    // Apply the active GUI colour theme first so every widget repolish below
    // happens against the themed palette. "System" (the default) restores the
    // captured native style/palette, so out-of-the-box appearance is
    // unchanged. We track the last-applied name to avoid re-forcing the style
    // (and the flicker that comes with it) on unrelated settings changes.
    const QList<qiftop::ui::GuiTheme> themes = qiftop::ui::builtinGuiThemes();
    int themeIdx = qiftop::ui::guiThemeIndexByName(themes, m_settings->guiThemeName());
    themeIdx = std::max(themeIdx, 0); // unknown name → System
    const qiftop::ui::GuiTheme &theme = themes.at(themeIdx);
    if (theme.name != m_appliedThemeName) {
        qiftop::ui::applyGuiTheme(theme);
        m_appliedThemeName = theme.name;
    }

    m_netProxy->setShowLoopback(m_settings->showLoopback());
    m_netProxy->setShowDown(m_settings->showDown());
    m_connProxy->setShowIPv6(m_settings->ipv6Enabled());
    m_connProxy->setShowTcp(m_settings->showTcp());
    m_connProxy->setShowUdp(m_settings->showUdp());
    m_connModel->setHostnameResolutionEnabled(m_settings->resolveHostnames());
    m_connModel->setResolveIfaceAddrsAsLocalhost(m_settings->resolveIfaceAddrsAsLocalhost());
    m_connModel->setStaleRetentionMs(m_settings->connectionStaleRetentionSecs() * 1000);
    m_connModel->setStaleRetentionMsUdp(m_settings->connectionStaleRetentionSecsUdp() * 1000);
    m_connModel->setUdpAggregateByPeer(m_settings->udpAggregateByPeer());
    // Row-tint requires color-coding to be on; otherwise force off so the
    // two settings don't drift out of sync with the dialog's grayed-out
    // semantics.
    const bool tint = m_settings->colorCodeConnectionFlow()
                   && m_settings->tintRowByDirection();
    m_connModel->setTintRowByDirection(tint);
    // Throughput gauge: feed model state + show/hide the Max columns.
    m_connModel->setThroughputGaugeEnabled(m_settings->throughputGaugeEnabled());
    // Interfaces-tab bandwidth gauge has its own (default-on) setting.
    if (m_netModel)
        m_netModel->setThroughputGaugeEnabled(m_settings->interfaceGaugeEnabled());
    m_connModel->setThroughputMaxMode(
        static_cast<ConnectionModel::ThroughputMaxMode>(
            static_cast<int>(m_settings->throughputMaxMode())));
    m_connModel->setThroughputWindowMs(m_settings->throughputWindowSecs() * 1000);
    m_connModel->setRateSmoothingMs(m_settings->rateSmoothingMs());
    m_connModel->setPollIntervalMs(m_settings->pollIntervalMs());
    // In-process monitors poll at exactly this interval; with the agent it is
    // a request, see refreshAgentHeartbeat().
    if (const int ms = m_settings->pollIntervalMs(); ms != m_appliedPollMs) {
        m_appliedPollMs = ms;
        if (m_netMonitor)  m_netMonitor->setPollIntervalMs(ms);
        if (m_connMonitor) m_connMonitor->setPollIntervalMs(ms);
    }
    if (m_closeAction) {
        const bool toTray = m_settings->closeToTray() && m_tray && m_tray->isAvailable();
        m_closeAction->setText(toTray ? tr("&Close to tray") : tr("&Close"));
    }
    if (m_connView) {
        const bool showMax = m_settings->throughputGaugeEnabled();
        m_connView->setColumnHidden(
            static_cast<int>(ConnectionModel::Column::RxMax), !showMax);
        m_connView->setColumnHidden(
            static_cast<int>(ConnectionModel::Column::TxMax), !showMax);
        // Attribution columns: visibility driven by Settings, but only when
        // the ACTIVE backend actually carries the matching wire tokens —
        // transport-neutral, so the in-process BSD backend (which attributes)
        // lights these up just like the agent does, and the in-process Linux
        // conntrack backend (no resolver) keeps them hidden. No `usingAgent`
        // precondition: the gate is wireToken && userPref && !groupedByThatKey.
        // Without the token the columns would just render "—" / "(host)"
        // everywhere, which is misleading rather than helpful. Also suppress
        // the column that the active grouping already makes redundant — when
        // grouped By Process the Process value lives in the group header,
        // likewise By Container for the Container column.
        const bool procWire = m_backendCaps.contains(
            QStringLiteral("process-attribution-wire"));
        const bool contWire = m_backendCaps.contains(
            QStringLiteral("container-attribution-wire"));
        const auto viewMode = m_settings->connectionViewMode();
        const bool groupedByProcess =
            (viewMode == Settings::ConnectionViewMode::ByProcess);
        const bool groupedByContainer =
            (viewMode == Settings::ConnectionViewMode::ByContainer);
        // Show a column only when the backend delivers it, the user wants it,
        // and the active grouping doesn't already make it redundant.
        const bool showProcessCol =
            procWire && m_settings->showProcessColumn() && !groupedByProcess;
        const bool showContainerCol =
            contWire && m_settings->showContainerColumn() && !groupedByContainer;
        m_connView->setColumnHidden(
            static_cast<int>(ConnectionModel::Column::Process), !showProcessCol);
        m_connView->setColumnHidden(
            static_cast<int>(ConnectionModel::Column::Container), !showContainerCol);
        m_connModel->setShowContainerChainInTooltip(
            m_settings->showContainerChainInTooltip());
    }
    if (m_connView && m_connGroupProxy) {
        // Apply the persisted view mode to the group proxy and adjust
        // the QTreeView decorations so Flat mode stays pixel-identical
        // to v0.1 (no indent, no branch markers) and grouped modes
        // expose the normal tree branches.
        const auto mode = m_settings->connectionViewMode();
        m_connGroupProxy->setShowGroupDetails(m_settings->showGroupHeaderDetails());
        m_connGroupProxy->setSortWithinGroups(m_settings->sortWithinGroups());
        const bool modeChanged = m_connGroupProxy->viewMode() != mode;
        m_connGroupProxy->setViewMode(mode);
        const bool flat = (mode == Settings::ConnectionViewMode::Flat);
        m_connView->setRootIsDecorated(!flat);
        m_connView->setItemsExpandable(!flat);
        m_connView->setIndentation(flat ? 0 : 14);
        m_connView->setExpandsOnDoubleClick(!flat);
        // Only then: any other setting must not reopen what the user closed.
        if (!flat && modeChanged) m_connView->expandAll();
        // Keep the view-mode dropdown in the toolbar in sync if a
        // change came in via the Settings dialog rather than the
        // dropdown itself.
        if (m_connViewModeCombo
            && m_connViewModeCombo->currentIndex() != static_cast<int>(mode)) {
            const QSignalBlocker block(m_connViewModeCombo);
            m_connViewModeCombo->setCurrentIndex(static_cast<int>(mode));
        }
        // Same for the View → Group Connections radio submenu. setChecked on
        // an exclusive-group action only emits toggled(), not the group's
        // triggered(), so this doesn't loop back into setConnectionViewMode.
        if (m_connViewModeGroup) {
            for (QAction *act : m_connViewModeGroup->actions()) {
                if (act->data().toInt() == static_cast<int>(mode)) {
                    if (!act->isChecked())
                        act->setChecked(true);
                    break;
                }
            }
        }
    }

    // Attribution-eagerness toolbar control: visible only when the active
    // backend honours runtime hints, and synced to the persisted choice.
    if (m_attrEagernessToolbarAct && m_attrEagernessCombo) {
        const bool eagernessHints =
            m_backendCaps.contains(QStringLiteral("attribution-eagerness-hints"));
        m_attrEagernessToolbarAct->setVisible(eagernessHints);
        const QString mode = m_settings->attributionEagerness();
        int idx = m_attrEagernessCombo->findData(mode);
        idx = std::max(idx, 0); // unknown / empty → "Default"
        if (m_attrEagernessCombo->currentIndex() != idx) {
            const QSignalBlocker block(m_attrEagernessCombo);
            m_attrEagernessCombo->setCurrentIndex(idx);
        }
    }
    if (m_connFlowDelegate) {
        const bool wasOn = m_connFlowDelegate->colorCodeEnabled();
        const bool nowOn = m_settings->colorCodeConnectionFlow();
        if (wasOn != nowOn) {
            m_connFlowDelegate->setColorCodeEnabled(nowOn);
            if (m_connView) m_connView->viewport()->update();
        }
        // Push the configurable group-header chip palette.
        m_connFlowDelegate->setChipPalette(ChipPalette{
            QColor(m_settings->chipColorPrimary()),
            QColor(m_settings->chipColorUser()),
            QColor(m_settings->chipColorId()),
            QColor(m_settings->chipColorDetail()),
        });
        // Push the active theme's flow-endpoint accents. For "System" we pass
        // two invalid colours so the delegate keeps its luminance-derived
        // dark/light defaults — i.e. nothing changes out of the box.
        if (theme.followSystem)
            m_connFlowDelegate->setFlowAccentColors(QColor(), QColor());
        else
            m_connFlowDelegate->setFlowAccentColors(theme.flowSource, theme.flowDest);
        if (m_connView) m_connView->viewport()->update();
    }
    applyConnIfaceFilterToProxy();
    updateWindowTitle();

    // (Re)assert our desired cadence to the backends, unless the window is
    // hidden to tray — see refreshAgentHeartbeat() for the rationale.
    refreshAgentHeartbeat();

    refreshSmoothingTick();

    // Push the persisted filter expression into the line edit (if it
    // doesn't already match) so external Settings changes show up live.
    if (m_connFilterEdit) {
        // Compared with what was saved last, not with the text: that may be
        // half typed.
        const QString persisted = m_settings->connectionFilterExpr();
        if (m_savedFilterExpr != persisted) {
            m_savedFilterExpr = persisted;
            // No signal blocker: the clear button appears on textChanged.
            m_connFilterEdit->setText(persisted);
            applyConnFilterExpr();
        }
    }
}

void MainWindow::selectConnectionsTab()
{
    if (m_tabs && m_connTab) m_tabs->setCurrentWidget(m_connTab);
}

void MainWindow::updateConnIfaceFilterVisibility()
{
    const bool onConn = (m_tabs && m_connTab &&
                         m_tabs->currentWidget() == m_connTab);
    if (m_connIfaceFilterToolbarAct)
        m_connIfaceFilterToolbarAct->setVisible(onConn);
    if (m_connViewModeToolbarAct)
        m_connViewModeToolbarAct->setVisible(onConn);
    if (m_connIfaceFilterMenuAct)
        m_connIfaceFilterMenuAct->setEnabled(onConn);
    if (m_connViewModeMenuAct)
        m_connViewModeMenuAct->setEnabled(onConn);
}

void MainWindow::onConnFilterTextChanged(const QString & /*text*/)
{
    // Debounce keystrokes so we don't reparse the expression on every
    // character — parse + reapply proxy filter is non-trivial on large
    // tables. 200ms is comfortable for typing speed without feeling laggy.
    if (!m_connFilterDebounce) {
        m_connFilterDebounce = new QTimer(this);
        m_connFilterDebounce->setSingleShot(true);
        connect(m_connFilterDebounce, &QTimer::timeout,
                this, &MainWindow::applyConnFilterExpr);
    }
    m_connFilterDebounce->start(200);
}

void MainWindow::applyConnFilterExpr()
{
    if (!m_connFilterEdit || !m_connProxy) return;
    const QString text = m_connFilterEdit->text();
    const QString err  = m_connProxy->setFilterExpression(text);
    updateWindowTitle();

    // Visual feedback: red tint + tooltip with the parser error when the
    // expression doesn't parse. Otherwise show the syntax help on hover.
    // Derive the tint from the live palette so it stays readable on dark
    // themes (a fixed light-pink Base would render light-text-on-light there);
    // dark base → deep red + light text, light base → soft pink + dark text.
    QPalette pal = m_connFilterEdit->palette();
    if (!err.isEmpty()) {
        const QColor base = QPalette{}.color(QPalette::Base);
        const bool   dark = base.lightness() < 128;
        const QColor errBase = dark ? QColor(0x5a, 0x1f, 0x1f)
                                    : QColor(0xff, 0xe5, 0xe5);
        const QColor errText = dark ? QColor(0xff, 0xd6, 0xd6)
                                    : QColor(0x60, 0x00, 0x00);
        pal.setColor(QPalette::Base, errBase);
        pal.setColor(QPalette::Text, errText);
        m_connFilterEdit->setPalette(pal);
        m_connFilterEdit->setToolTip(tr("Filter error: %1").arg(err));
        m_filterErrorShown = true;
        statusBar()->showMessage(tr("Filter not applied: %1").arg(err));
    } else {
        m_connFilterEdit->setPalette(QPalette{});
        if (std::exchange(m_filterErrorShown, false))
            statusBar()->clearMessage();
        m_connFilterEdit->setToolTip(tr("Filter expression — click ? for syntax"));
    }
    // Persist only valid expressions (or empty) — don't litter QSettings
    // with garbage that the user is mid-typing into.
    if (err.isEmpty() && m_settings) {
        m_savedFilterExpr = text;
        m_settings->setConnectionFilterExpr(text);
    }
}

namespace {

// Rich text of the given width that scrolls when there isn't room for it.
QScrollArea *textArea(const QString &html, int width, QWidget *parent)
{
    class Area final : public QScrollArea {
    public:
        using QScrollArea::QScrollArea;
        [[nodiscard]] QSize sizeHint() const override
        {
            const int w = widget()->maximumWidth();
            return {w + verticalScrollBar()->sizeHint().width(),
                    widget()->heightForWidth(w) + 2 * frameWidth()};
        }
    };
    auto *label = new QLabel(html);
    label->setTextFormat(Qt::RichText);
    label->setTextInteractionFlags(Qt::TextBrowserInteraction);
    label->setWordWrap(true);
    label->setMaximumWidth(width);
    label->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    auto *area = new Area(parent);
    area->setFrameShape(QFrame::NoFrame);
    area->setWidgetResizable(true);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    area->setWidget(label);
    return area;
}

} // namespace

void MainWindow::showFilterHelp()
{
    // Build a real popup (Qt::Popup window flag) once and reuse. Unlike
    // QToolTip, a Qt::Popup widget stays open until the user clicks
    // outside it (or presses Escape) — no auto-dismiss timer to fight,
    // and the user can mouse over the contents to read them.
    if (!m_filterHelpPopup) {
        auto *frame = new QFrame(this, Qt::Popup);
        frame->setFrameShape(QFrame::StyledPanel);
        frame->setFrameShadow(QFrame::Raised);
        frame->setAttribute(Qt::WA_DeleteOnClose, false);
        auto *lay = new QVBoxLayout(frame);
        lay->setContentsMargins(10, 8, 10, 8);
        auto *text = textArea(qiftop::filter::helpHtml(), 560, frame);
        lay->addWidget(text);
        // Without the focus, Esc would go to the filter bar and clear it.
        text->setFocus();
        auto *esc = new QShortcut(QKeySequence(Qt::Key_Escape), frame);
        connect(esc, &QShortcut::activated, frame, &QWidget::hide);
        m_filterHelpPopup = frame;
    }
    // Under the line edit's right edge, so that it doesn't cover what the user
    // is typing, but on the screen.
    const QRect room = screen()->availableGeometry();
    m_filterHelpPopup->resize(m_filterHelpPopup->sizeHint().boundedTo(room.size()));
    QPoint pos = m_connFilterEdit->mapToGlobal(
        QPoint(m_connFilterEdit->width() - m_filterHelpPopup->width(),
               m_connFilterEdit->height() + 4));
    pos.setX(std::max(room.left(), std::min(pos.x(), room.right() + 1 - m_filterHelpPopup->width())));
    pos.setY(std::max(room.top(), std::min(pos.y(), room.bottom() + 1 - m_filterHelpPopup->height())));
    m_filterHelpPopup->move(pos);
    m_filterHelpPopup->show();
    m_filterHelpPopup->raise();
}

void MainWindow::showAboutDialog()
{
    // QMessageBox::about() renders rich text and gives us a focusable
    // dialog with a Copy-to-clipboard affordance via right-click — much
    // friendlier for bug reports than a plain "About" popup. We hand-roll
    // the body so we can mention the agent contract version & active
    // capability tokens (this is the one place where that information is
    // actually useful to surface, beyond the status-bar tooltip).
    const QString appVer = QCoreApplication::applicationVersion();
    const QString qtVer  = QString::fromLatin1(qVersion());

    QString backendLine;
    if (m_usingAgent) {
        const QString agentShown = m_agentVersion.isEmpty()
                                       ? tr("(legacy, pre-Version)")
                                       : m_agentVersion;
        backendLine = tr("Backend: <b>qiftop-agent %1</b> over DBus")
                          .arg(agentShown.toHtmlEscaped());
    } else {
        backendLine = tr("Backend: <b>in-process</b> "
                         "(Netlink / conntrack, self-elevated)");
    }

    QString capsLine;
    if (!m_backendCaps.isEmpty()) {
        // Capability tokens are stable identifiers; render in monospace so
        // they're easy to copy/paste into bug reports. These are the ACTIVE
        // backend's tokens (agent or in-process), so the in-process BSD path
        // shows its attribution tokens here too — not just the agent.
        QStringList esc;
        esc.reserve(m_backendCaps.size());
        for (const QString &t : m_backendCaps)
            esc << t.toHtmlEscaped();
        capsLine = tr("<p>Backend capabilities:<br>"
                      "<code style=\"font-size:small\">%1</code></p>")
                       .arg(esc.join(QStringLiteral(", ")));
    }

    const QString body = tr(
        "<h3>qiftop %1</h3>"
        "<p>An iftop-style network monitor for Qt 6.</p>"
        "<p>%2<br>"
        "Qt runtime: %3</p>"
        "%4"
        "<p><a href=\"https://github.com/TheCleaners/qiftop\">"
        "github.com/TheCleaners/qiftop</a></p>"
        "<p style=\"color:gray;font-size:small\">"
        "Licensed under the GNU General Public License v2 or later."
        "</p>")
        .arg(appVer.toHtmlEscaped(),
             backendLine,
             qtVer.toHtmlEscaped(),
             capsLine);

    QMessageBox::about(this, tr("About qiftop"), body);
}

void MainWindow::showShortcutsDialog()
{
    // Static-content reference dialog. Anything bound via installShortcuts()
    // or via QAction::setShortcut() in createMenusAndToolbar() should be
    // listed here — there's no way to discover the global QShortcut-based
    // bindings (Ctrl+F, Esc, Ctrl+C in tables, Ctrl+N tab switch) through
    // the menu UI, so this dialog is their canonical home.
    const QString body = tr(
        "<h3>Keyboard Shortcuts</h3>"
        "<table cellpadding=4>"
        "<tr><th align=left colspan=2>Navigation</th></tr>"
        "<tr><td><b>Ctrl+1</b> … <b>Ctrl+9</b></td>"
        "<td>Switch to tab <i>N</i> (Interfaces / Connections)</td></tr>"
        "<tr><td><b>F1</b></td><td>Show this dialog</td></tr>"
        "<tr><td><b>Ctrl+,</b></td><td>Open Preferences</td></tr>"
        "<tr><td><b>Ctrl+W</b></td><td>Close window (stays in tray if enabled)</td></tr>"
        "<tr><td><b>Ctrl+Q</b></td><td>Quit the application</td></tr>"
        "<tr><th align=left colspan=2>Filtering (Connections tab)</th></tr>"
        "<tr><td><b>Ctrl+F</b></td>"
        "<td>Focus the filter expression bar (switches tab if needed)</td></tr>"
        "<tr><td><b>Esc</b></td>"
        "<td>Clear the filter expression (when filter bar has focus)</td></tr>"
        "<tr><th align=left colspan=2>Selection</th></tr>"
        "<tr><td><b>Enter</b> / double-click</td>"
        "<td>Details of a connection</td></tr>"
        "<tr><td><b>Ctrl+C</b></td>"
        "<td>Copy selected rows to clipboard "
        "(connections as flow lines, interfaces as TSV)</td></tr>"
        "<tr><th align=left colspan=2>Context menu (right-click a row)</th></tr>"
        "<tr><td>Connections</td>"
        "<td>Details · Copy source / destination / line · "
        "Show / hide flows to/from peer · Filter by process / container</td></tr>"
        "<tr><td>Interfaces</td>"
        "<td>Add to / remove from the tray summary</td></tr>"
        "<tr><th align=left colspan=2>Filter mini-language</th></tr>"
        "<tr><td colspan=2>The filter bar accepts a small expression "
        "language — click the <b>?</b> button next to it for the full "
        "syntax (fields like <tt>host</tt>, <tt>proto</tt>, "
        "<tt>rate</tt>; operators <tt>:</tt> <tt>=</tt> <tt>~</tt> "
        "<tt>&lt;</tt> <tt>&gt;</tt>; combinators <tt>and</tt> / "
        "<tt>or</tt> / <tt>not</tt>).</td></tr>"
        "</table>");

    QDialog dlg(this);
    dlg.setObjectName(QStringLiteral("shortcutsDialog"));
    dlg.setWindowTitle(tr("Keyboard Shortcuts"));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    auto *lay = new QVBoxLayout(&dlg);
    lay->addWidget(textArea(body, 600, &dlg), 1);
    lay->addWidget(buttons);
    dlg.resize(dlg.sizeHint().boundedTo(screen()->availableSize() - QSize(40, 80)));
    dlg.exec();
}

void MainWindow::applyConnIfaceFilterToProxy()
{
    const QStringList list = m_settings->connectionVisibleIfaces();
    QSet<QString> set(list.begin(), list.end());
    m_connProxy->setVisibleIfaces(set);

    if (m_connIfaceFilterBtn) {
        if (set.isEmpty())
            m_connIfaceFilterBtn->setText(tr("All interfaces"));
        else if (set.size() == 1)
            m_connIfaceFilterBtn->setText(*set.cbegin());
        else
            m_connIfaceFilterBtn->setText(tr("%1 interfaces").arg(set.size()));
    }

    // Iface filter is one of the things rendered into the title bar; keep
    // it in sync whenever the filter changes.
    updateWindowTitle();
}

void MainWindow::rebuildConnIfaceFilterMenu(const QList<InterfaceStats> &stats)
{
    if (!m_connIfaceFilterMenu) return;

    // Collect a stable, deduplicated list of names (ifname == empty is the
    // "unattributed" sentinel — represented as "—" in the menu).
    QStringList names;
    QSet<QString> seen;
    for (const auto &s : stats) {
        if (s.name.isEmpty() || seen.contains(s.name)) continue;
        seen.insert(s.name);
        names << s.name;
    }
    std::sort(names.begin(), names.end());

    // Same entries as last time, or the user is in it: leave it alone.
    if (names == m_ifaceMenuNames || m_connIfaceFilterMenu->isVisible())
        return;
    m_ifaceMenuNames = names;

    m_connIfaceFilterMenu->clear();

    auto *allAct = m_connIfaceFilterMenu->addAction(tr("All interfaces"));
    allAct->setCheckable(true);
    connect(allAct, &QAction::triggered, this, [this] {
        m_settings->setConnectionVisibleIfaces({});
    });
    m_connIfaceFilterMenu->addSeparator();

    auto addItem = [&](const QString &display, const QString &value) {
        auto *act = m_connIfaceFilterMenu->addAction(display);
        act->setCheckable(true);
        act->setData(value);
        connect(act, &QAction::triggered, this, [this, value](bool checked) {
            QStringList cur = m_settings->connectionVisibleIfaces();
            QSet<QString> set(cur.begin(), cur.end());
            if (checked) set.insert(value);
            else         set.remove(value);
            // If the user just unchecked the last item, drop back to "all".
            cur = QStringList(set.cbegin(), set.cend());
            std::sort(cur.begin(), cur.end());
            m_settings->setConnectionVisibleIfaces(cur);
        });
    };

    for (const auto &n : names)
        addItem(n, n);
    m_connIfaceFilterMenu->addSeparator();
    addItem(tr("Unattributed (—)"), QString());
}

void MainWindow::onSettingsChanged()
{
    applySettingsToUi();
}

void MainWindow::onStatsUpdated(const QList<InterfaceStats> &stats, qint64 sampleMs)
{
    if (!m_paused)
        m_netModel->updateStats(stats, sampleMs);
    if (m_tray)
        m_tray->onStatsUpdated(stats, sampleMs);
    updateStatusBar(stats);
    rebuildConnIfaceFilterMenu(stats);

    // Feed the connections model the latest set of our own addresses so it
    // can collapse them to "localhost" when DNS resolution is on.
    qiftop::heuristics::LinkAddresses ours;
    for (const auto &s : stats)
        for (const QString &cidr : s.addresses)
            ours.add(cidr);
    m_connModel->setBroadcastAddresses(std::move(ours.broadcast));
    m_connModel->setLocalAddresses(std::move(ours.local));
}

void MainWindow::onConnectionsUpdated(const QList<Connection> &conns, qint64 sampleMs)
{
    if (!m_paused)
        m_connModel->updateConnections(conns, sampleMs);
    if (!conns.isEmpty() && m_bannerKind == BannerKind::Permission)
        showBanner(BannerKind::None, {});
    m_statusConnections->setText(conns.size() == 1 ? tr("1 connection")
                                                   : tr("%1 connections").arg(conns.size()));
}

void MainWindow::onConnectionsAttributionRefined(const QList<Connection> &patch)
{
    // Deep-pass refinement: update attribution columns in place, no rate
    // resample. Honour pause like the snapshot path.
    if (!m_paused)
        m_connModel->applyAttributionPatch(patch);
}

void MainWindow::togglePaused(bool paused)
{
    m_paused = paused;
    m_pauseAction->setText(paused ? tr("Resume") : tr("Pause"));
    m_pauseAction->setToolTip(paused ? tr("Resume updates") : tr("Pause updates"));
    m_pauseAction->setIcon(QIcon::fromTheme(paused
        ? QStringLiteral("media-playback-start")
        : QStringLiteral("media-playback-pause")));
    if (m_tray)
        m_tray->setPaused(paused);
}

void MainWindow::openSettingsDialog()
{
    SettingsDialog dlg(m_settings, m_backendCaps, this);
    dlg.exec();
}

namespace {

// The rows a table shows, in its order, whatever its filters hide.
class DisplayedRows final : public Exportable {
public:
    DisplayedRows(const Exportable *src, const QAbstractProxyModel *proxy) : m_src(src)
    {
        for (int row = 0; row < proxy->rowCount(); ++row)
            m_rows << proxy->mapToSource(proxy->index(row, 0)).row();
    }
    [[nodiscard]] QStringList  exportHeaders() const override { return m_src->exportHeaders(); }
    [[nodiscard]] int          exportRowCount() const override { return int(m_rows.size()); }
    [[nodiscard]] QVariantList exportRow(int row) const override
    { return m_src->exportRow(m_rows.at(row)); }

private:
    const Exportable *m_src;
    QList<int>        m_rows;
};

} // namespace

void MainWindow::runExport(Exportable *src, const QAbstractProxyModel *proxy, ExportFormat fmt,
                           ExportSink sink, const QString &baseName)
{
    const QByteArray data = (fmt == ExportFormat::Json)
        ? util::exporter::toJson(DisplayedRows(src, proxy))
        : util::exporter::toCsv(DisplayedRows(src, proxy));

    if (sink == ExportSink::Clipboard) {
        QGuiApplication::clipboard()->setText(QString::fromUtf8(data));
        statusBar()->showMessage(tr("Copied %1 %2 to clipboard")
                                     .arg(baseName,
                                          fmt == ExportFormat::Json ? tr("(JSON)")
                                                                    : tr("(CSV)")),
                                 5000);
        return;
    }

    const QString suffix = (fmt == ExportFormat::Json) ? QStringLiteral("json")
                                                       : QStringLiteral("csv");
    const QString filter = (fmt == ExportFormat::Json)
        ? tr("JSON files (*.json);;All files (*)")
        : tr("CSV files (*.csv);;All files (*)");
    const QString suggested = QStringLiteral("%1.%2").arg(baseName, suffix);

    const QString path = QFileDialog::getSaveFileName(
        this, tr("Export"), suggested, filter);
    if (path.isEmpty())
        return;

    QString err;
    if (!util::exporter::save(path, data, &err)) {
        QMessageBox::warning(this, tr("Export failed"),
                             tr("Could not write %1:\n%2").arg(path, err));
        return;
    }
    statusBar()->showMessage(tr("Exported to %1").arg(path), 5000);
}

// --- UI state persistence ----------------------------------------------------
//
// Window geometry, dock layout, current tab and per-table sort state are
// stored under "ui/..." in QSettings so they are independent of the user
// preferences exposed by the Preferences dialog.

namespace {
constexpr auto kUiGeometry         = "ui/geometry";
constexpr auto kUiWindowState      = "ui/windowState";
constexpr auto kUiCurrentTab       = "ui/currentTab";
constexpr auto kUiChecksumSuffix   = QLatin1String("Sum");
constexpr auto kUiMenuBarVisible   = "ui/menuBarVisible";
constexpr auto kUiNetSortColumn    = "ui/interfaces/sortColumn";
constexpr auto kUiNetSortOrder     = "ui/interfaces/sortOrder";
constexpr auto kUiConnSortColumn   = "ui/connections/sortColumn";
constexpr auto kUiConnSortOrder    = "ui/connections/sortOrder";
constexpr auto kUiNetHeaderState   = "ui/interfaces/headerState";
constexpr auto kUiConnHeaderState  = "ui/connections/headerState";
} // namespace

void MainWindow::readUiState()
{
    QSettings s = qiftop::platform::openSettings();

    // Qt can crash or hang on a damaged header state.
    const auto stored = [&s](const char *key) {
        const QByteArray state = s.value(key).toByteArray();
        const QVariant   sum   = s.value(QLatin1String(key) + kUiChecksumSuffix);
        return !sum.isValid() || sum.toUInt() == qChecksum(state) ? state : QByteArray();
    };

    if (const QByteArray geom = s.value(kUiGeometry).toByteArray(); !geom.isEmpty())
        restoreGeometry(geom);
    if (const QByteArray st = s.value(kUiWindowState).toByteArray(); !st.isEmpty())
        restoreState(st);

    m_tabs->setCurrentIndex(s.value(kUiCurrentTab, 0).toInt());

    const int netCol = s.value(kUiNetSortColumn,
                               static_cast<int>(NetworkModel::Column::Name)).toInt();
    const auto netOrder = static_cast<Qt::SortOrder>(
        s.value(kUiNetSortOrder, Qt::AscendingOrder).toInt());
    m_netView->sortByColumn(netCol, netOrder);

    const int connCol = s.value(kUiConnSortColumn,
                                static_cast<int>(ConnectionModel::Column::RxRate)).toInt();
    const auto connOrder = static_cast<Qt::SortOrder>(
        s.value(kUiConnSortOrder, Qt::DescendingOrder).toInt());
    m_connView->sortByColumn(connCol, connOrder);

    // Per-header column widths / order / hidden state. Restoring here
    // (after sortByColumn so QHeaderView::saveState's serialised sort
    // section index is the one that wins on next save) — Qt's
    // restoreState also pulls in the sort indicator state.
    if (const QByteArray nh = stored(kUiNetHeaderState); !nh.isEmpty())
        m_netView->horizontalHeader()->restoreState(nh);
    if (const QByteArray ch = stored(kUiConnHeaderState); !ch.isEmpty())
        m_connView->header()->restoreState(ch);
    static_cast<ConnectionTreeView *>(m_connView)->updateStretch();
    menuBar()->setVisible(s.value(kUiMenuBarVisible, true).toBool());
}

void MainWindow::writeUiState()
{
    // As root in someone else's home it would leave files they can't change.
    if (qiftop::platform::settingsWriteWouldEscalate())
        return;
    QSettings s = qiftop::platform::openSettings();
    s.setValue(kUiGeometry,    saveGeometry());
    s.setValue(kUiWindowState, saveState());
    s.setValue(kUiCurrentTab,  m_tabs->currentIndex());
    s.setValue(kUiMenuBarVisible, !menuBar()->isHidden());

    s.setValue(kUiNetSortColumn, m_netView->horizontalHeader()->sortIndicatorSection());
    s.setValue(kUiNetSortOrder,
               static_cast<int>(m_netView->horizontalHeader()->sortIndicatorOrder()));
    s.setValue(kUiConnSortColumn, m_connView->header()->sortIndicatorSection());
    s.setValue(kUiConnSortOrder,
               static_cast<int>(m_connView->header()->sortIndicatorOrder()));

    for (const auto &[key, header] : {std::pair{kUiNetHeaderState, m_netView->horizontalHeader()},
                                      std::pair{kUiConnHeaderState, m_connView->header()}}) {
        const QByteArray state = header->saveState();
        s.setValue(key, state);
        s.setValue(QLatin1String(key) + kUiChecksumSuffix, qChecksum(state));
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // Hide to tray instead of exiting when the user has opted in AND a tray
    // is actually available. Real quit goes through quitFromTray() / qApp->quit.
    if (!m_explicitQuit && m_settings->closeToTray()
        && m_tray && m_tray->isAvailable())
    {
        // The tray may have appeared after we stopped waiting for it, and a
        // later crash or kill must not lose the layout.
        m_tray->setVisible(true);
        writeUiState();
        hide();
        event->ignore();
        return;
    }
    writeUiState();
    QMainWindow::closeEvent(event);
}

// PERF-L2: the agent heartbeat (SetDesiredIntervalMs every 4s) doubles as the
// liveness signal that resets the agent's idle-wind-down timer. While the
// window is hidden to tray there is no tree to refresh, so pinning the agent
// at full 1 Hz — which also re-runs the expensive conntrack dump + per-flow
// attribution + netns scans every second — is pure waste.
//
// The agent has a SINGLE shared IdleManager driving BOTH the Interfaces and
// Connections services at one cadence (any method call resets the global
// activity timer), so we cannot keep interface stats fast while letting
// connection polling idle. The clean win is therefore to STOP heartbeating
// while the window is not visible and let the agent wind itself down per its
// schedule (30 s → 2 s, 45 s → 5 s, 60 s → paused). The tray tooltip
// follows that cadence and then says it is paused (notifyAgentCadence) —
// acceptable for a minimized-to-tray app, and showEvent() re-asserts immediately so it wakes
// the instant the user restores the window. This also makes `--tray` startup
// (window never shown) leave the agent idle until the user summons the
// window. For the in-process backend setDesiredIntervalMs is a no-op and the
// local monitors keep their own timers, so the tray stays live there
// regardless; this only changes behaviour against the DBus agent.
//
// Gated on isVisible() (not a manual flag) so Qt's own visibility tracking
// drives it: minimized windows stay "visible" and keep the heartbeat, only a
// genuine hide()-to-tray suspends it.
void MainWindow::refreshAgentHeartbeat()
{
    if (!isVisible()) {
        if (m_agentHeartbeat) m_agentHeartbeat->stop();
        return;
    }

    // Visible: assert desired cadence now, then (re)arm the heartbeat at well
    // under the agent's hint TTL (10 s) so the hint never lapses between
    // assertions.
    const int desired = m_settings->pollIntervalMs();
    if (m_netMonitor)  m_netMonitor ->setDesiredIntervalMs(desired);
    if (m_connMonitor) m_connMonitor->setDesiredIntervalMs(desired);
    // Re-assert the attribution-eagerness hint too (same TTL as cadence), so a
    // non-default choice doesn't lapse back to the agent's config default.
    if (m_connMonitor) {
        const QString mode = m_settings->attributionEagerness();
        if (!mode.isEmpty())
            m_connMonitor->setDesiredAttributionEagerness(mode);
    }
    if (!m_agentHeartbeat) {
        m_agentHeartbeat = new QTimer(this);
        m_agentHeartbeat->setTimerType(Qt::CoarseTimer);
        connect(m_agentHeartbeat, &QTimer::timeout, this, [this] {
            const int d = m_settings->pollIntervalMs();
            if (m_netMonitor)  m_netMonitor ->setDesiredIntervalMs(d);
            if (m_connMonitor) m_connMonitor->setDesiredIntervalMs(d);
            if (m_connMonitor) {
                const QString mode = m_settings->attributionEagerness();
                if (!mode.isEmpty())
                    m_connMonitor->setDesiredAttributionEagerness(mode);
            }
        });
    }
    m_agentHeartbeat->start(4000);
}

// Sub-poll display animation: when smoothing is on, repaint at a tighter
// cadence than the data poll so smoothed rate changes ease in/out visually
// between polls instead of stepping. Cadence is max(100ms, pollMs/4).
// Stopped when smoothing is off AND while the window is hidden to tray —
// nobody can see the tween, so it would only burn CPU (4-10 wakeups/s, each
// touching every moving row). On show the next tick snaps rates to their
// targets (an expired tween lands on target), so nothing is lost. Gated on
// isVisible() like refreshAgentHeartbeat(): plain minimize keeps it running.
void MainWindow::refreshSmoothingTick()
{
    if (!m_smoothingTick) {
        m_smoothingTick = new QTimer(this);
        m_smoothingTick->setObjectName(QStringLiteral("smoothingTick")); // tests
        m_smoothingTick->setTimerType(Qt::CoarseTimer);
        connect(m_smoothingTick, &QTimer::timeout, this, [this] {
            if (m_connModel) m_connModel->advanceSmoothing();
        });
    }
    if (m_settings->rateSmoothingMs() > 0 && isVisible()) {
        const int sub = std::max(100, m_settings->pollIntervalMs() / 4);
        if (!m_smoothingTick->isActive() || m_smoothingTick->interval() != sub)
            m_smoothingTick->start(sub);
    } else {
        m_smoothingTick->stop();
    }
}

void MainWindow::hideEvent(QHideEvent *event)
{
    // Fires when the window is hidden to tray (hide()) — not on plain
    // minimize, which keeps the window "visible" in Qt's sense. isVisible()
    // is already false here, so refreshAgentHeartbeat() stops the heartbeat
    // and the agent winds down.
    QMainWindow::hideEvent(event);
    refreshAgentHeartbeat();
    refreshSmoothingTick();
}

void MainWindow::showEvent(QShowEvent *event)
{
    // isVisible() is already true here; re-assert cadence immediately so the
    // agent wakes the instant the window is summoned.
    QMainWindow::showEvent(event);
    refreshAgentHeartbeat();
    refreshSmoothingTick();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    // Resize the empty-state overlay together with the Connections viewport
    // so the placeholder stays centered and clipped to the visible area.
    if (m_connEmptyOverlay && m_connView
        && watched == m_connView->viewport()
        && (event->type() == QEvent::Resize || event->type() == QEvent::Show))
    {
        if (m_connEmptyOverlay->isVisible())
            m_connEmptyOverlay->resize(m_connView->viewport()->size());
    }
    // The Menu key: the menu is for the current row, wherever Qt thinks the
    // cursor is.
    auto *view = qobject_cast<QAbstractItemView *>(watched);
    if (view && event->type() == QEvent::ContextMenu
        && static_cast<QContextMenuEvent *>(event)->reason() == QContextMenuEvent::Keyboard) {
        const QModelIndex cur = view->currentIndex();
        QPoint pos(0, view->viewport()->height()); // below all rows
        if (cur.isValid()) {
            view->scrollTo(cur);
            const QRect cell = view->visualRect(cur);
            pos = {std::clamp(cell.left() + 8, 0, std::max(0, view->viewport()->width() - 1)),
                   cell.center().y()};
        }
        emit view->customContextMenuRequested(pos);
        return true;
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::installShortcuts()
{
    // Ctrl+F focuses the filter expression bar (and selects its contents so
    // the user can start typing immediately). Only meaningful on the
    // Connections tab; on the Interfaces tab we still focus it after
    // switching tabs — surprise-free for muscle memory.
    auto *focusFilter = new QShortcut(QKeySequence(QKeySequence::Find), this);
    focusFilter->setContext(Qt::ApplicationShortcut);
    connect(focusFilter, &QShortcut::activated, this, [this] {
        if (!m_connFilterEdit) return;
        if (m_tabs && m_tabs->currentWidget() != m_connTab && m_connTab)
            m_tabs->setCurrentWidget(m_connTab);
        m_connFilterEdit->setFocus(Qt::ShortcutFocusReason);
        m_connFilterEdit->selectAll();
    });

    // Esc: clears the filter when the filter bar has focus. Doesn't steal
    // global Esc (which closes dialogs, popups, etc.) — we install it on
    // the QLineEdit itself with WidgetShortcut context.
    if (m_connFilterEdit) {
        auto *clearFilter = new QShortcut(QKeySequence(Qt::Key_Escape), m_connFilterEdit);
        clearFilter->setContext(Qt::WidgetShortcut);
        connect(clearFilter, &QShortcut::activated, this, [this] {
            m_connFilterEdit->clear();
        });
    }

    // Ctrl+C in either table copies the selected rows. The view's default
    // Ctrl+C copies a single cell — we want the whole row(s), formatted via
    // the existing copyTextForFlow() / Exportable CSV emitter.
    auto installCopy = [this](QAbstractItemView *view) {
        auto *act = new QShortcut(QKeySequence(QKeySequence::Copy), view);
        act->setContext(Qt::WidgetShortcut);
        connect(act, &QShortcut::activated, this,
                [this, view] { copyTableSelectionToClipboard(view); });
    };
    if (m_connView) installCopy(m_connView);
    if (m_netView)  installCopy(m_netView);

    // Ctrl+1 / Ctrl+2: switch tabs. Common Qt-app convention; harmless on
    // single-tab platforms.
    if (m_tabs) {
        for (int i = 0; i < qMin(9, m_tabs->count()); ++i) {
            auto *sc = new QShortcut(
                QKeySequence(QStringLiteral("Ctrl+%1").arg(i + 1)), this);
            sc->setContext(Qt::ApplicationShortcut);
            connect(sc, &QShortcut::activated, this, [this, i] {
                if (m_tabs && i < m_tabs->count())
                    m_tabs->setCurrentIndex(i);
            });
        }
    }
}

void MainWindow::copyTableSelectionToClipboard(QAbstractItemView *view)
{
    if (!view) return;
    auto *sel = view->selectionModel();
    if (!sel) return;
    const QModelIndexList rows = sel->selectedRows();
    if (rows.isEmpty()) return;

    QStringList lines;
    lines.reserve(rows.size());
    for (const QModelIndex &viewIdx : rows) {
        QModelIndex src = viewIdx;
        // Map through the (possibly chained) proxies down to the source
        // row so the model can use its own row indices. For the
        // Connections view this is GroupProxy → FilterProxy →
        // ConnectionModel; for the Interfaces view it's a single filter
        // proxy.
        if (view == m_connView) {
            if (m_connGroupProxy && m_connGroupProxy->isGroupIndex(viewIdx))
                continue;  // skip group headers; no flow to copy
            if (m_connGroupProxy)
                src = m_connGroupProxy->mapToSource(viewIdx);
            if (src.isValid() && m_connProxy)
                src = m_connProxy->mapToSource(src);
        } else if (auto *proxy = qobject_cast<QSortFilterProxyModel *>(view->model())) {
            src = proxy->mapToSource(viewIdx);
        }
        if (!src.isValid()) continue;
        if (view == m_connView && m_connModel) {
            lines << m_connModel->copyTextForFlow(src.row());
        } else if (view == m_netView && m_netModel) {
            QStringList cells;
            const int cols = m_netModel->columnCount();
            for (int c = 0; c < cols; ++c) {
                const QModelIndex idx = m_netModel->index(src.row(), c);
                cells << idx.data(Qt::DisplayRole).toString();
            }
            lines << cells.join(QLatin1Char('\t'));
        }
    }
    if (!lines.isEmpty())
        QApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
}

void MainWindow::filterByPeer(const QString &peer, bool exclude)
{
    if (!m_connFilterEdit) return;
    // Quote the address so IPv6 colons can't be mis-tokenised by the
    // filter parser. `host` matches both endpoints' addresses and (when
    // resolution is enabled) hostnames; for excluding it's the same field
    // wrapped in `not`.
    const QString clause = exclude
        ? QStringLiteral("not host=\"%1\"").arg(peer)
        : QStringLiteral("host=\"%1\"").arg(peer);
    // Hiding adds to the filter, so that several peers can be hidden.
    const QString current = m_connFilterEdit->text().trimmed();
    const bool    extend  = exclude && !current.isEmpty()
                       && qiftop::filter::parse(current).error.isEmpty();
    m_connFilterEdit->setText(extend ? QStringLiteral("(%1) and %2").arg(current, clause)
                                     : clause);
    m_connFilterEdit->setFocus(Qt::OtherFocusReason);
}

void MainWindow::quitFromTray()
{
    m_explicitQuit = true;
    qApp->quit();
}

void MainWindow::updateEmptyHint()
{
    // The banner above says what is wrong; traffic wouldn't help.
    m_connEmptyOverlay->setText(m_bannerKind == BannerKind::Permission
        ? tr("<p style='font-size: large;'><b>Connections can't be read</b></p>"
             "<p>See the notice above.</p>")
        : tr("<p style='font-size: large;'>"
             "<b>No active flows</b></p>"
             "<p>Generate some traffic — for example "
             "<code>ping 1.1.1.1</code> or open a web page — and rows will "
             "appear here.</p>"
             "<p>If you expected flows but see none, check the filter expression "
             "(Ctrl+F) and the active protocol / interface filters.</p>"));
}

void MainWindow::showBanner(BannerKind kind, const QString &text)
{
    if (!m_connBanner) return;
    m_bannerKind = kind;
    m_connBannerLbl->setText(text);
    // The agent already has the privileges; another copy of the GUI as root
    // would not change what it reports.
    m_connBannerRelaunchBtn->setVisible(!m_usingAgent);
    m_connBanner->setVisible(kind != BannerKind::None);
    updateEmptyHint();
}

void MainWindow::onConnectionsPermissionDenied(const QString &detail)
{
    if (m_agentDenied && !m_usingAgent) {
        showBanner(BannerKind::Permission,
                   tr("qiftop-agent refused access. Its users must be in the \"netdev\" group; "
                      "if you were added just now, for example by installing the package, "
                      "log out and in again."));
        return;
    }
    showBanner(BannerKind::Permission,
#ifdef Q_OS_LINUX
               tr("Cannot enumerate connections — %1. "
                  "Per-flow data requires CAP_NET_ADMIN.").arg(detail));
#else
               tr("Cannot enumerate connections — %1.").arg(detail));
#endif
}

void MainWindow::onConnectionsAccountingUnavailable(const QString &detail)
{
    // Don't clobber a more serious EPERM banner that's already showing.
    if (m_bannerKind != BannerKind::None) return;
    showBanner(BannerKind::Accounting,
               tr("Per-flow byte/packet counters disabled — %1. "
                  "Flows will appear but rates and totals will read 0.").arg(detail));
}

void MainWindow::onBackendAvailableChanged(bool available)
{
    if (!available) {
        // Frozen numbers would look like live ones: no interfaces, and flows
        // turn stale and age out.
        onStatsUpdated({});
        onConnectionsUpdated({});
        m_tray->setNotice(tr("agent not responding"));
        m_statusBackend->setText(tr("agent not responding"));
        m_statusBackend->setStyleSheet(QStringLiteral("color: white; background: #b00020;"));
        return;
    }
    setBackendInfo(m_usingAgent, m_agentVersion, m_backendCaps);
    refreshAgentHeartbeat();
}

void MainWindow::relaunchAsAdmin()
{
    // Spin up the persistent IPC channel. On READY we'll stop our own data
    // collection and enter proxy mode (parent stays alive as the tray host).
    if (m_relaunching || m_proxyMode) return; // the prompt is open
    delete m_pendingHandoff; // of an earlier attempt that came to nothing
    auto *handoff = new util::HandoffServer(this);
    m_pendingHandoff = handoff;
    const QString sockPath = handoff->listen();
    if (sockPath.isEmpty()) {
        qCWarning(lcVerbose).noquote()
            << "handoff: failed to start server:" << handoff->errorString();
        handoff->deleteLater();
        handoff = nullptr;
    } else {
        qputenv("QIFTOP_HANDOFF_SOCKET", sockPath.toLocal8Bit());
        // Pass the nonce via a 0600 file path on the env, not argv: the
        // nonce-on-argv form was world-readable via /proc/<pid>/cmdline
        // for the lifetime of the pkexec auth prompt.
        qputenv("QIFTOP_HANDOFF_NONCE_FILE", handoff->nonceFilePath().toLocal8Bit());
        prepareProxyMode(handoff);
    }

    util::PrivilegeEscalator esc(this);
    esc.setOnHelperExit([self = QPointer<MainWindow>(this),
                         server = QPointer<util::HandoffServer>(sockPath.isEmpty() ? nullptr : handoff),
                         banner = m_connBannerLbl->text()](int code) {
        if (!self || self->m_proxyMode)
            return;
        self->m_relaunching = false;
        self->m_connBannerRelaunchBtn->setEnabled(true);
        self->m_connBannerLbl->setText(banner);
        if (code == 0) // a terminal, which may have gone to the background
            return;
        self->statusBar()->showMessage(
            tr("Not relaunched: the password prompt was cancelled or failed."), 8000);
        if (server) server->deleteLater();
    });
    esc.setVerbose(util::logging::isVerbose());
    connect(&esc, &util::PrivilegeEscalator::status, this, [this](const QString &s) {
        if (m_connBannerLbl)
            m_connBannerLbl->setText(s);
        statusBar()->showMessage(s, 5000);
    });

    if (util::logging::isVerbose()) {
        qCInfo(lcVerbose).noquote()
            << "privilege escalation plan:" << esc.plannedStrategies();
    }

    const QString self     = QCoreApplication::applicationFilePath();
    // Asked for from an open window, so the new one shouldn't start hidden.
    QStringList tail = QCoreApplication::arguments().mid(1);
    tail.removeAll(QStringLiteral("--tray"));

    QString used;
    const bool ok = esc.relaunch(self, tail, &used);
    qunsetenv("QIFTOP_HANDOFF_SOCKET");
    qunsetenv("QIFTOP_HANDOFF_NONCE_FILE");

    if (ok) {
        m_relaunching = true;
        m_connBannerRelaunchBtn->setEnabled(false);
        m_connBannerLbl->setText(tr("Privileged instance launching via %1. "
                                     "This window will minimise to the tray "
                                     "once it is ready.").arg(used));
    } else {
        if (handoff) handoff->deleteLater();
        QMessageBox::warning(this, tr("Relaunch failed"),
            tr("No graphical privilege helper succeeded "
               "(tried: %1).\n\nRestart qiftop manually as root%2")
               .arg(esc.plannedStrategies().join(QStringLiteral(", ")),
#ifdef Q_OS_LINUX
                    tr(", or grant the capability once with:\n\n"
                       "    sudo setcap cap_net_admin+eip %1").arg(self)));
#else
                    QStringLiteral(".")));
#endif
    }
}

void MainWindow::prepareProxyMode(util::HandoffServer *server)
{
    // On READY: cut our local data collection, hide the window, route the
    // tray's user actions through the IPC channel instead of locally.
    connect(server, &util::HandoffServer::childReady, this, [this, server] {
        qCInfo(lcVerbose) << "proxy: entering proxy mode";
        m_proxyMode = true;

        // Stop hammering netlink/conntrack now that the child is doing it.
        if (m_netMonitor)  m_netMonitor->stop();
        if (m_connMonitor) m_connMonitor->stop();

        hide();

        // Replace local stats source with the IPC-relayed one.
        disconnect(m_netMonitor, &NetworkMonitor::statsUpdated, this, nullptr);
        connect(server, &util::HandoffServer::childStats, this,
                [this](const QList<InterfaceStats> &s) {
                    if (m_tray) m_tray->onStatsUpdated(s);
                });

        // Route tray menu actions to the privileged child.
        if (m_tray) {
            disconnect(m_tray, &TrayManager::showWindowRequested, this, nullptr);
            disconnect(m_tray, &TrayManager::pauseToggled,        nullptr, nullptr);
            disconnect(m_tray, &TrayManager::quitRequested,       this, nullptr);

            connect(m_tray, &TrayManager::showWindowRequested,
                    server, &util::HandoffServer::sendShow);
            connect(m_tray, &TrayManager::pauseToggled,
                    server, &util::HandoffServer::sendPause);
            connect(m_tray, &TrayManager::quitRequested,
                    server, &util::HandoffServer::sendQuit);

            // Reflect the child's pause state back into the tray check item.
            connect(server, &util::HandoffServer::childPauseState,
                    m_tray, &TrayManager::setPaused);
        }
    });

    // If the child dies (clean BYE or crash), follow it down.
    connect(server, &util::HandoffServer::childDisconnected, this, [this] {
        if (m_proxyMode) {
            qCInfo(lcVerbose) << "proxy: child gone — quitting";
            m_explicitQuit = true;
            qApp->quit();
        }
    });
}

void MainWindow::setBackendInfo(bool usingAgent,
                                const QString     &version,
                                const QStringList &caps)
{
    m_usingAgent   = usingAgent;
    m_agentVersion = version;
    m_backendCaps  = caps;
    if (m_statusBackend) {
        if (usingAgent) {
            const QString shown = version.isEmpty() ? tr("(legacy)") : version;
            m_statusBackend->setText(tr("agent %1").arg(shown));
            const QString tip = caps.isEmpty()
                ? tr("Connected to qiftop-agent over DBus. No capability tokens reported.")
                : tr("Connected to qiftop-agent over DBus.\nCapabilities: %1")
                      .arg(caps.join(QStringLiteral(", ")));
            m_statusBackend->setToolTip(tip);
        } else {
            m_statusBackend->setText(tr("in-process"));
            // Surface the in-process backend's own capability tokens too —
            // they're transport-neutral now, so this isn't an agent-only field.
            const QString base = tr("qiftop-agent unavailable; using the "
                                    "in-process backend. Some flows may be "
                                    "hidden without elevated privileges.");
            m_statusBackend->setToolTip(
                caps.isEmpty()
                    ? base
                    : tr("%1\nCapabilities: %2").arg(base, caps.join(QStringLiteral(", "))));
        }
        // Reset any cadence-degradation tint left over from a previous state.
        m_statusBackend->setStyleSheet(QString());
    }
    applySettingsToUi();
}

void MainWindow::notifyAgentCadence(int intervalMs)
{
    if (intervalMs <= 0) m_tray->setNotice(tr("paused while its window is hidden"));
    if (!m_statusBackend) return;
    // Tint the backend label so the user immediately notices when the agent
    // has slowed itself down (idle-manager wind-down) or paused entirely.
    // We treat anything significantly above 1 s as "slowed", and ms==0 as
    // "paused". The exact thresholds match the agent's defaults but the UI
    // doesn't depend on them — we just colour-code three buckets.
    QString css;
    QString suffix;
    if (intervalMs <= 0) {
        css    = QStringLiteral("color: white; background: #b00020;");
        suffix = tr(" — paused");
    } else if (intervalMs > 1500) {
        css    = QStringLiteral("color: black; background: #c69026;");
        suffix = tr(" — slowed (%1 ms)").arg(intervalMs);
    } else {
        css    = QString(); // back to default appearance
        suffix.clear();
    }
    m_statusBackend->setStyleSheet(css);
    // Preserve the agent-version text we set in setBackendInfo by reading
    // it back and stripping any previous suffix, then re-appending.
    QString text = m_statusBackend->text();
    const int dash = text.indexOf(QStringLiteral(" — "));
    if (dash > 0) text.truncate(dash);
    m_statusBackend->setText(text + suffix);
}

void MainWindow::attachHandoffClient(util::HandoffClient *client)
{
    if (!client) return;

    // Mirror every stats tick to the parent so its tray stays live.
    connect(m_netMonitor, &NetworkMonitor::statsUpdated,
            client,       &util::HandoffClient::sendStats);

    // Echo our pause state up.
    connect(m_pauseAction, &QAction::toggled,
            client,        &util::HandoffClient::sendPauseState);

    // Commands flowing down from the parent's tray.
    connect(client, &util::HandoffClient::showRequested, this, [this] {
        setWindowState(windowState() & ~Qt::WindowMinimized); // stays maximized
        show();
        raise();
        activateWindow();
    });
    connect(client, &util::HandoffClient::pauseCommand,
            m_pauseAction, &QAction::setChecked);
    connect(client, &util::HandoffClient::quitCommand,
            this,         &MainWindow::quitFromTray);
}

void MainWindow::updateWindowTitle()
{
    const QString base = tr("qiftop — Network Monitor");
    if (!m_settings || !m_settings->showStatusInTitle()) {
        setWindowTitle(base);
        return;
    }

    QStringList parts;

    // Poll cadence — render compactly (e.g. "1s", "500ms", "1.5s").
    const int ms = m_settings->pollIntervalMs();
    if (ms < 1000)
        parts << tr("%1ms").arg(ms);
    else if (ms % 1000 == 0)
        parts << tr("%1s").arg(ms / 1000);
    else
        parts << tr("%1s").arg(ms / 1000.0, 0, 'f', 1);

    // Interface filter — only when non-empty (i.e. not "all interfaces").
    // The empty-string sentinel "" (unattributed) is rendered as "—" to
    // match how it appears in the filter menu.
    const QStringList ifaces = m_settings->connectionVisibleIfaces();
    if (!ifaces.isEmpty()) {
        QStringList shown = ifaces;
        for (QString &s : shown)
            if (s.isEmpty()) s = QStringLiteral("—");
        parts << shown.join(QLatin1Char(','));
    }

    if (const QString expr = m_connFilterEdit ? m_connFilterEdit->text().simplified() : QString();
        !expr.isEmpty())
        parts << (expr.size() > 40 ? expr.left(39) + QChar(0x2026) : expr);

    // Protocol-family toggles. Only mention when not the default (both on).
    // Other protocols are always listed.
    const bool tcp = m_settings->showTcp();
    const bool udp = m_settings->showUdp();
    if (!tcp && !udp)        parts << tr("no TCP/UDP");
    else if (tcp && !udp)    parts << QStringLiteral("TCP");
    else if (!tcp && udp)    parts << QStringLiteral("UDP");
    // both on = default → omit

    // IPv6 visibility — only call out when off (default is on).
    if (!m_settings->ipv6Enabled())
        parts << QStringLiteral("IPv4-only");

    // Stale-row retention off (both UDP and others) is worth surfacing
    // since rows then vanish immediately on close.
    if (m_settings->connectionStaleRetentionSecs() == 0
        && m_settings->connectionStaleRetentionSecsUdp() == 0)
    {
        parts << tr("no linger");
    }

    if (parts.isEmpty()) {
        setWindowTitle(base);
    } else {
        // Use middle-dot separators so the suffix reads as a single
        // grouped status field rather than competing with the em-dash
        // already in the base title.
        setWindowTitle(QStringLiteral("%1 — %2")
                           .arg(base, parts.join(QStringLiteral(" · "))));
    }
}

void MainWindow::appendViewToggleSection(QMenu *menu)
{
    if (!menu)
        return;
    if (!menu->isEmpty())
        menu->addSeparator();

    // Menu bar toggle. QMenuBar has no built-in toggleViewAction(), so we
    // wire one up by hand and keep its checked state in sync with the
    // actual visibility on each popup.
    QMenuBar *mb = menuBar();
    if (mb) {
        QAction *toggleMenuBar = menu->addAction(tr("Show Menu Bar"));
        toggleMenuBar->setCheckable(true);
        toggleMenuBar->setChecked(mb->isVisible());
        connect(toggleMenuBar, &QAction::toggled, this, [this](bool on) {
            if (QMenuBar *bar = menuBar())
                bar->setVisible(on);
        });
    }

    // Toolbar already provides a checkable toggleViewAction() that mirrors
    // its visibility; reuse it so state stays consistent with the View menu.
    if (m_toolbar) {
        QAction *tbAct = m_toolbar->toggleViewAction();
        tbAct->setText(tr("Show Toolbar"));
        menu->addAction(tbAct);
    }

    menu->addSeparator();
    if (m_settingsAction)
        menu->addAction(m_settingsAction);
    else
        menu->addAction(tr("Preferences…"), this, &MainWindow::openSettingsDialog);
}

void MainWindow::showInterfaceContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_netView->indexAt(pos);

    QMenu menu(this);

    if (idx.isValid()) {
        // Resolve the ifname from the Name column regardless of which column was clicked.
        const QModelIndex nameIdx = idx.sibling(idx.row(),
                                                static_cast<int>(NetworkModel::Column::Name));
        const QString ifname = nameIdx.data(Qt::DisplayRole).toString();
        if (!ifname.isEmpty()) {
            QStringList summary = m_settings->trayInterfaces();
            const bool inSummary = summary.contains(ifname);

            QAction *toggleAct = menu.addAction(inSummary
                ? tr("Remove “%1” from tray summary").arg(ifname)
                : tr("Add “%1” to tray summary").arg(ifname));
            if (!m_tray || !m_tray->isAvailable())
                toggleAct->setEnabled(false);

            connect(toggleAct, &QAction::triggered, this, [this, ifname, inSummary] {
                QStringList list = m_settings->trayInterfaces();
                if (inSummary) list.removeAll(ifname);
                else if (!list.contains(ifname)) list.append(ifname);
                m_settings->setTrayInterfaces(list);
            });
        }
    }

    appendViewToggleSection(&menu);
    menu.exec(m_netView->viewport()->mapToGlobal(pos));
}

void MainWindow::showConnectionContextMenu(const QPoint &pos)
{
    QMenu menu(this);

    const QModelIndex viewIdx = m_connView->indexAt(pos);
    if (viewIdx.isValid() && !(m_connGroupProxy && m_connGroupProxy->isGroupIndex(viewIdx))) {
        // Map view → group proxy → filter proxy → source. Proxy row indices
        // are unstable under sort/filter, so we map all the way down before
        // asking the model.
        const QModelIndex filterIdx = m_connGroupProxy
                                          ? m_connGroupProxy->mapToSource(viewIdx)
                                          : viewIdx;
        const QModelIndex srcIdx = filterIdx.isValid()
                                       ? m_connProxy->mapToSource(filterIdx)
                                       : QModelIndex{};
        if (srcIdx.isValid()) {
            const int row = srcIdx.row();

            const QString srcText  = m_connModel->copyTextForEndpoint(
                row, ConnectionModel::FlowEnd::Source);
            const QString dstText  = m_connModel->copyTextForEndpoint(
                row, ConnectionModel::FlowEnd::Destination);
            const QString lineText = m_connModel->copyTextForFlow(row);
            const QString peer     = m_connModel->peerAddressText(row);

            const QPersistentModelIndex rowIdx(srcIdx);
            connect(menu.addAction(tr("Details…")), &QAction::triggered, this,
                    [this, rowIdx] { showConnectionDetails(rowIdx.isValid() ? rowIdx.row() : -1); });
            menu.addSeparator();
            auto *copySrc  = menu.addAction(tr("Copy source: %1").arg(srcText));
            auto *copyDst  = menu.addAction(tr("Copy destination: %1").arg(dstText));
            menu.addSeparator();
            auto *copyLine = menu.addAction(tr("Copy entire connection line"));

            const auto copyToClip = [](const QString &s) {
                QApplication::clipboard()->setText(s);
            };
            connect(copySrc,  &QAction::triggered, this, [copyToClip, srcText]  { copyToClip(srcText);  });
            connect(copyDst,  &QAction::triggered, this, [copyToClip, dstText]  { copyToClip(dstText);  });
            connect(copyLine, &QAction::triggered, this, [copyToClip, lineText] { copyToClip(lineText); });

            if (!peer.isEmpty()) {
                menu.addSeparator();
                // The peer is taken now: rows move while the menu is open.
                auto *only    = menu.addAction(tr("Show only flows to/from %1").arg(peer));
                auto *exclude = menu.addAction(tr("Hide flows to/from %1").arg(peer));
                connect(only,    &QAction::triggered, this,
                        [this, peer] { filterByPeer(peer, /*exclude=*/false); });
                connect(exclude, &QAction::triggered, this,
                        [this, peer] { filterByPeer(peer, /*exclude=*/true);  });
            }

            // ---- Attribution section ------------------------------------
            // Pull the structured attribution fields directly off the
            // model's per-row roles so we don't depend on the (possibly
            // hidden) Process / Container columns being visible.
            const QModelIndex anchor = m_connModel->index(row, 0);
            const qint32 pid = m_connModel
                ->data(anchor, ConnectionModel::ProcessPidRole).toInt();
            const QString comm = m_connModel
                ->data(anchor, ConnectionModel::ProcessCommRole).toString();
            const QString cRuntime = m_connModel
                ->data(anchor, ConnectionModel::ContainerRuntimeRole).toString();
            const QString cId   = m_connModel
                ->data(anchor, ConnectionModel::ContainerIdRole).toString();
            const QString cName = m_connModel
                ->data(anchor, ConnectionModel::ContainerNameRole).toString();

            const bool hasProcess   = pid > 0 || !comm.isEmpty();
            const bool hasContainer = !cRuntime.isEmpty()
                                      || !cId.isEmpty() || !cName.isEmpty();

            // Quote a value for the filter mini-language. The parser
            // treats double-quoted strings as one token, so this is safe
            // for names with spaces / colons / parens. Backslash-escape
            // any embedded quotes.
            const auto quoteForFilter = [](const QString &raw) {
                QString s = raw;
                s.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
                s.replace(QLatin1Char('"'),  QStringLiteral("\\\""));
                return QStringLiteral("\"%1\"").arg(s);
            };
            const auto menuText = [](QString s) {   // "&" marks a shortcut
                return s.replace(QLatin1Char('&'), QStringLiteral("&&"));
            };
            const auto setFilter = [this](const QString &clause) {
                if (!m_connFilterEdit) return;
                m_connFilterEdit->setText(clause);
                m_connFilterEdit->setFocus(Qt::OtherFocusReason);
            };

            if (hasProcess || hasContainer) {
                menu.addSeparator();
            }

            if (hasProcess) {
                const QString commLabel = comm.isEmpty()
                    ? tr("[pid %1]").arg(pid) : comm;
                // Prefer comm match (`comm:<x>`) when available — pids
                // are recycled and short-lived. Fall back to exact pid
                // when we don't have a comm (rare but possible).
                auto *byProc = menu.addAction(
                    tr("Filter by process: %1").arg(menuText(commLabel)));
                if (!comm.isEmpty()) {
                    const QString q = quoteForFilter(comm);
                    connect(byProc, &QAction::triggered, this,
                            [setFilter, q] {
                                setFilter(QStringLiteral("comm=%1").arg(q));
                            });
                } else {
                    connect(byProc, &QAction::triggered, this,
                            [setFilter, pid] {
                                setFilter(QStringLiteral("pid=%1").arg(pid));
                            });
                }

                auto *copyProc = menu.addAction(
                    tr("Copy process info"));
                connect(copyProc, &QAction::triggered, this,
                        [copyToClip, comm, pid] {
                            copyToClip(QStringLiteral("%1 [pid %2]")
                                .arg(comm.isEmpty() ? QStringLiteral("?") : comm,
                                     QString::number(pid)));
                        });
            }

            if (hasContainer) {
                const QString containerLabel = !cName.isEmpty() ? cName
                                              : !cId.isEmpty()   ? cId
                                              : cRuntime;
                // Container filter: prefer name (stable, human-meaningful);
                // fall back to id; final fallback is runtime-only which
                // matches every flow in that runtime.
                auto *byCont = menu.addAction(
                    tr("Filter by container: %1").arg(menuText(containerLabel)));
                QString matchToken = !cName.isEmpty() ? cName
                                    : !cId.isEmpty()   ? cId
                                    : cRuntime;
                const QString q = quoteForFilter(matchToken);
                connect(byCont, &QAction::triggered, this,
                        [setFilter, q] {
                            setFilter(QStringLiteral("container:%1").arg(q));
                        });

                if (!cRuntime.isEmpty()) {
                    auto *byRt = menu.addAction(
                        tr("Filter by runtime: %1").arg(cRuntime));
                    const QString rq = quoteForFilter(cRuntime);
                    connect(byRt, &QAction::triggered, this,
                            [setFilter, rq] {
                                setFilter(QStringLiteral("runtime=%1").arg(rq));
                            });
                }

                auto *copyCont = menu.addAction(
                    tr("Copy container info"));
                connect(copyCont, &QAction::triggered, this,
                        [copyToClip, cRuntime, cId, cName] {
                            QStringList parts;
                            if (!cRuntime.isEmpty()) parts << cRuntime;
                            if (!cName.isEmpty())    parts << cName;
                            if (!cId.isEmpty())      parts << cId;
                            copyToClip(parts.join(QLatin1Char(' ')));
                        });
            }
        }
    }

    appendViewToggleSection(&menu);
    menu.exec(m_connView->viewport()->mapToGlobal(pos));
}

void MainWindow::updateStatusBar(const QList<InterfaceStats> &stats)
{
    const auto count = std::ranges::count(stats, false, &InterfaceStats::isLoopback);
    m_statusInterfaces->setText(count == 1 ? tr("1 interface") : tr("%1 interfaces").arg(count));
    if (!m_tray) return;
    const auto total = m_tray->rates().totals();
    m_statusThroughput->setText(QStringLiteral("↓ %1   ↑ %2")
                                    .arg(util::formatByteRate(total.rxRate),
                                         util::formatByteRate(total.txRate)));
}

int MainWindow::connSourceRow(const QModelIndex &viewIdx) const
{
    if (!viewIdx.isValid() || m_connGroupProxy->isGroupIndex(viewIdx))
        return -1;
    const QModelIndex filterIdx = m_connGroupProxy->mapToSource(viewIdx);
    const QModelIndex srcIdx =
        filterIdx.isValid() ? m_connProxy->mapToSource(filterIdx) : QModelIndex{};
    return srcIdx.isValid() ? srcIdx.row() : -1;
}

void MainWindow::showConnectionDetails(int row)
{
    if (row < 0) return;
    const auto c = m_connModel->index(row, 0)
                       .data(ConnectionModel::ConnectionRole).value<Connection>();
    const QString title = m_connModel->copyTextForFlow(row);
    const QString source =
        m_connModel->copyTextForEndpoint(row, ConnectionModel::FlowEnd::Source);
    const QString dest =
        m_connModel->copyTextForEndpoint(row, ConnectionModel::FlowEnd::Destination);
    const QString processText =
        m_connModel->index(row, static_cast<int>(ConnectionModel::Column::Process))
            .data(Qt::DisplayRole).toString();

    auto *dlg = new QDialog(this);
    dlg->setObjectName(QStringLiteral("connDetailsDialog"));
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(title);
    auto *label = new QLabel(dlg);
    label->setTextFormat(Qt::RichText);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    label->setAlignment(Qt::AlignTop | Qt::AlignLeft);

    const auto render = [this, label, c, source, dest, processText] {
        QString html = QStringLiteral("<table cellpadding=3>");
        const auto line = [&html](const QString &name, const QString &value) {
            if (!value.isEmpty())
                html += QStringLiteral("<tr><td><b>%1</b></td><td>%2</td></tr>")
                            .arg(name, value.toHtmlEscaped());
        };
        line(tr("Source"), source);
        line(tr("Destination"), dest);
        line(tr("Interface"), c.iface);
        line(tr("Received"), util::formatBytes(c.rxBytes));
        line(tr("Sent"), util::formatBytes(c.txBytes));
        line(tr("Process"), c.process.pid > 0
                 ? QStringLiteral("%1 [pid %2]").arg(c.process.comm, QString::number(c.process.pid))
                 : processText);
        const auto it = m_procDetails.constFind(c.process.pid);
        if (c.process.pid > 0 && it != m_procDetails.constEnd()
            && (it->comm.isEmpty() || c.process.comm.isEmpty() || it->comm == c.process.comm)) {
            line(tr("Executable"), it->exe);
            line(tr("Command line"), it->cmdline);
            line(tr("Directory"), it->cwd);
        }
        QStringList chain;
        for (const auto &ci : c.containerChain)
            chain << QStringLiteral("%1: %2").arg(ci.runtime, ci.name.isEmpty() ? ci.id : ci.name);
        if (chain.isEmpty() && !c.container.runtime.isEmpty())
            chain << QStringLiteral("%1: %2").arg(c.container.runtime,
                c.container.name.isEmpty() ? c.container.id : c.container.name);
        line(tr("Container"), chain.join(QStringLiteral(" → ")));
        label->setText(html + QStringLiteral("</table>"));
    };
    render();
    if (c.process.pid > 0) {
        connect(this, &MainWindow::processDetailsCached, dlg,
                [render, pid = c.process.pid](qint32 p) { if (p == pid) render(); });
        m_connMonitor->requestProcessDetails(c.process.pid);
    }

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::close);
    connect(new QShortcut(QKeySequence(QStringLiteral("Ctrl+W")), dlg), &QShortcut::activated,
            dlg, &QDialog::close);
    auto *lay = new QVBoxLayout(dlg);
    auto *scroll = new QScrollArea(dlg); // command lines can be pages long
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(label);
    lay->addWidget(scroll, 1);
    lay->addWidget(buttons);
    dlg->resize(560, 320);
    dlg->show();
}

namespace {

// Build a header context menu populated with one checkable action per
// logical column, plus a "Reset to defaults" item that re-shows every
// column. Used by both the interfaces- and connections-table headers
// (the per-view "default visible" calculation may differ — pass in
// alwaysHidden for columns whose visibility is governed by other
// settings, e.g. the RxMax/TxMax gauge columns).
using HeaderToggleInterceptor = std::function<bool(int col, bool checked)>;

void populateHeaderMenu(QMenu *menu, QHeaderView *header,
                        const QSet<int> &alwaysHidden = {},
                        const HeaderToggleInterceptor &toggleInterceptor = {})
{
    QAbstractItemModel *m = header->model();
    if (!m) return;
    const int cols = m->columnCount();

    // Count currently-visible sections so we can disable the toggle of
    // the last one — hiding every column would orphan the view with no
    // way to summon the menu back.
    int visibleCount = 0;
    for (int i = 0; i < cols; ++i)
        if (!header->isSectionHidden(i) && !alwaysHidden.contains(i)) ++visibleCount;

    for (int i = 0; i < cols; ++i) {
        if (alwaysHidden.contains(i)) continue; // follows a setting, not this menu
        const QString label = m->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QAction *act = menu->addAction(label.isEmpty()
            ? QStringLiteral("Column %1").arg(i + 1) : label);
        act->setCheckable(true);
        act->setData(i);
        act->setChecked(!header->isSectionHidden(i));
        if (act->isChecked() && visibleCount <= 1)
            act->setEnabled(false);  // refuse to hide the last visible column
        QObject::connect(act, &QAction::toggled, header,
            [header, i, toggleInterceptor](bool checked) {
                if (toggleInterceptor && toggleInterceptor(i, checked))
                    return;
                header->setSectionHidden(i, !checked);
            });
    }

    menu->addSeparator();
    QAction *resetAct = menu->addAction(QObject::tr("Reset columns to defaults"));
    QObject::connect(resetAct, &QAction::triggered, header,
        [header, cols, alwaysHidden, toggleInterceptor] {
            for (int i = 0; i < cols; ++i) {
                const bool checked = !alwaysHidden.contains(i);
                if (toggleInterceptor && toggleInterceptor(i, checked))
                    continue;
                header->setSectionHidden(i, !checked);
            }
            // Also restore the original logical order. Walk visual->
            // logical and move each into its logical slot.
            for (int logical = 0; logical < cols; ++logical) {
                const int visual = header->visualIndex(logical);
                if (visual != logical)
                    header->moveSection(visual, logical);
            }
        });
}

} // namespace

void MainWindow::showNetHeaderMenu(const QPoint &pos)
{
    QMenu menu(this);
    populateHeaderMenu(&menu, m_netView->horizontalHeader());
    menu.exec(m_netView->horizontalHeader()->viewport()->mapToGlobal(pos));
}

void MainWindow::showConnHeaderMenu(const QPoint &pos)
{
    const int processCol = static_cast<int>(ConnectionModel::Column::Process);
    const int containerCol = static_cast<int>(ConnectionModel::Column::Container);

    // RxMax/TxMax visibility follows the gauge setting (applySettingsToUi());
    // hidden is their default. Process and Container are shown by default.
    const QSet<int> alwaysHidden{
        static_cast<int>(ConnectionModel::Column::RxMax),
        static_cast<int>(ConnectionModel::Column::TxMax),
    };
    QMenu menu(this);
    populateHeaderMenu(&menu, m_connView->header(), alwaysHidden,
        [this, processCol, containerCol](int col, bool checked) {
            if (col == processCol) {
                m_settings->setShowProcessColumn(checked);
                return true;
            }
            if (col == containerCol) {
                m_settings->setShowContainerColumn(checked);
                return true;
            }
            return false;
        });
    menu.exec(m_connView->header()->viewport()->mapToGlobal(pos));
    applySettingsToUi(); // capability- and gauge-dependent columns
}
