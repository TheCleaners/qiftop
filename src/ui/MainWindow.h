#pragma once

#include <QMainWindow>
#include <QPointer>

#include "backend/SampleClock.h"
#include "backend/ConnectionMonitor.h"
#include "backend/NetworkMonitor.h"

class ConnectionModel;
class ConnectionFilterProxy;
class ConnectionFlowDelegate;
class DnsResolver;
class InterfaceFilterProxy;
class NetworkModel;
class Settings;
class TrayManager;
class QFrame;
class QTimer;
class QLabel;
class QTableView;
class QTreeView;
class QAbstractItemView;
class QTabWidget;
class QToolBar;
class QMenu;

namespace util {
class HandoffClient;
class HandoffServer;
}

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow(Settings           *settings,
               NetworkMonitor     *netMonitor,
               ConnectionMonitor  *connMonitor,
               DnsResolver        *dnsResolver,
               QWidget            *parent = nullptr);
    ~MainWindow() override;

    // Called by main.cpp on the privileged child: every emitted statsUpdated
    // is mirrored to the parent over the IPC channel, and tray-style commands
    // (Show / Pause / Quit) coming from the parent are applied locally.
    void attachHandoffClient(util::HandoffClient *client);

    // Called on the unprivileged parent right before relaunching as admin.
    // Once the child sends READY we drop our own data collection and start
    // forwarding the tray's user actions through the IPC channel instead.
    void prepareProxyMode(util::HandoffServer *server);

    // Called by main.cpp once the data source is chosen so the status bar can
    // show whether we're consuming the privileged DBus agent (and which
    // version of its contract) or running the in-process fallback. `version`
    // is empty for the in-process path and for pre-property agents. `caps` is
    // the TRANSPORT-NEUTRAL union of the active backend's capabilities (agent
    // proxy OR in-process backend) — it gates attribution-only UI regardless
    // of transport; `usingAgent` only drives the cosmetic status-bar label.
    void setBackendInfo(bool usingAgent,
                        const QString     &version,
                        const QStringList &caps);

    // The agent runs but refused this user, so the permission notice says how
    // to get access instead of what the in-process fallback lacks.
    void setAgentDenied(bool denied) { m_agentDenied = denied; }

    // Returns the backend metadata captured by setBackendInfo(). Used by the
    // Help → About dialog. `usingAgent`/`agentVersion` are agent-transport
    // labels (empty/false in-process); `backendCapabilities` is the active
    // backend's transport-neutral token set.
    [[nodiscard]] bool        usingAgent()          const { return m_usingAgent; }
    [[nodiscard]] QString     agentVersion()        const { return m_agentVersion; }
    [[nodiscard]] QStringList backendCapabilities() const { return m_backendCaps; }

    // Called by main.cpp when the data source is the DBus agent and has
    // notified us of a change in its effective polling cadence (sped up,
    // slowed down, or paused with ms==0). We tint the backend status-bar
    // label so the user can see at a glance that the agent has gone idle
    // without scrolling the journal.
    void notifyAgentCadence(int intervalMs);

signals:
    // m_procDetails has a new entry for `pid`.
    void processDetailsCached(qint32 pid);

private slots:
    void onStatsUpdated(const QList<InterfaceStats> &stats,
                        qint64 sampleMs = qiftop::backend::kUnstamped);
    void onConnectionsUpdated(const QList<Connection> &conns,
                              qint64 sampleMs = qiftop::backend::kUnstamped);
    void onConnectionsAttributionRefined(const QList<Connection> &patch);
    void onSettingsChanged();
    void togglePaused(bool paused);
    void openSettingsDialog();
    void showInterfaceContextMenu(const QPoint &pos);
    void showConnectionContextMenu(const QPoint &pos);
    void showNetHeaderMenu(const QPoint &pos);
    void showConnHeaderMenu(const QPoint &pos);
    void quitFromTray();
    void onConnectionsPermissionDenied(const QString &detail);
    void onConnectionsAccountingUnavailable(const QString &detail);
    void onBackendAvailableChanged(bool available);
    void relaunchAsAdmin();
    void onConnFilterTextChanged(const QString &text);
    void applyConnFilterExpr();
    void showFilterHelp();
    void showAboutDialog();
    void showShortcutsDialog();

private:
    enum class ExportFormat { Json, Csv };
    enum class ExportSink   { File, Clipboard };

    void setupUi();
    void setupMenuAndToolbar();
    void updateStatusBar(const QList<InterfaceStats> &stats);
    void applySettingsToUi();
    // (Re)assert or suspend the agent cadence heartbeat based on whether the
    // window is hidden to tray (PERF-L2). Safe to call repeatedly.
    void refreshAgentHeartbeat();
    void refreshSmoothingTick();
    // The rows `proxy` shows of `src`.
    void runExport(class Exportable *src, const class QAbstractProxyModel *proxy,
                   ExportFormat fmt, ExportSink sink, const QString &baseName);

    void rebuildConnIfaceFilterMenu(const QList<InterfaceStats> &stats);
    void applyConnIfaceFilterToProxy();
    void updateConnIfaceFilterVisibility();

    // Appends a "View" section to a context menu: toggles for menu bar /
    // toolbar visibility and a Preferences shortcut. Shared between the
    // Interfaces and Connections tab context menus.
    void appendViewToggleSection(QMenu *menu);

    // Recomputes the window title from current settings. When
    // Settings::showStatusInTitle() is true, suffixes the base title
    // with a compact status string (poll interval, iface filter,
    // protocol/family/direction state). No-op otherwise (resets to base).
    void updateWindowTitle();

public:
    // Switch focus to the Connections tab. Used by the -i command-line
    // option and could be useful from a future tray/IPC action.
    void selectConnectionsTab();

    // QObject override — kept public to match the base class visibility.
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void readUiState();
    void writeUiState();
    void installShortcuts();
    // Copies the currently-selected rows of `view` to the clipboard,
    // formatted via the matching Exportable model's CSV emitter for
    // selected rows, or via copyTextForFlow() for connections.
    void copyTableSelectionToClipboard(QAbstractItemView *view);
    // Sets the Connections filter expression to one isolating (or
    // excluding) flows of `peer`.
    void filterByPeer(const QString &peer, bool exclude);
    // ConnectionModel row behind an index of m_connView; -1 for groups.
    [[nodiscard]] int connSourceRow(const QModelIndex &viewIdx) const;
    void showConnectionDetails(int row);

    enum class BannerKind { None, Accounting, Permission };
    void showBanner(BannerKind kind, const QString &text);
    void updateEmptyHint();

protected:
    void closeEvent(QCloseEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void showEvent(QShowEvent *event) override;

    Settings          *m_settings    = nullptr;
    NetworkMonitor    *m_netMonitor  = nullptr;
    ConnectionMonitor *m_connMonitor = nullptr;
    QTimer            *m_agentHeartbeat = nullptr;
    QTimer            *m_smoothingTick  = nullptr;
    DnsResolver       *m_dnsResolver = nullptr;
    TrayManager       *m_tray        = nullptr;

    bool m_explicitQuit = false; // set by tray's Quit action so closeEvent exits
    bool m_proxyMode    = false; // parent is proxying for a privileged child

    // Backend metadata captured by setBackendInfo(). m_usingAgent/m_agentVersion
    // are agent-transport labels for the status bar + About dialog; m_backendCaps
    // is the transport-neutral union of the active backend's capability tokens
    // (agent proxy OR in-process backend) and is what the attribution-column
    // gate keys off — see applySettingsToUi().
    bool        m_usingAgent = false;
    bool        m_agentDenied = false;
    QString     m_agentVersion;
    QStringList m_backendCaps;

    // Last GUI colour theme applied via applySettingsToUi(); guards against
    // re-forcing the style (and its flicker) on unrelated settings changes.
    QString     m_appliedThemeName;
    int         m_appliedPollMs = 0; // last interval given to the monitors

    // Interfaces tab
    NetworkModel         *m_netModel       = nullptr;
    InterfaceFilterProxy *m_netProxy       = nullptr;
    QTableView           *m_netView        = nullptr;

    // Connections tab
    ConnectionModel       *m_connModel     = nullptr;
    ConnectionFilterProxy *m_connProxy     = nullptr;
    class ConnectionGroupProxy *m_connGroupProxy = nullptr;
    // On-demand process details (exe/cmdline/cwd) keyed by pid, populated
    // lazily from the agent's GetProcessDetails RPC; the group proxy
    // reads it for ByProcess group tooltips.
    QHash<qint32, qiftop::backend::ProcessDetails> m_procDetails;
    // Interfaces selection, kept across a model reset.
    QStringList         m_selectedIfaces;
    QPair<QString, int> m_currentIface;
    QTreeView             *m_connView      = nullptr;
    ConnectionFlowDelegate *m_connFlowDelegate = nullptr;
    QFrame                *m_connBanner    = nullptr; // shown on EPERM
    QLabel                *m_connBannerLbl = nullptr;
    class QPushButton     *m_connBannerRelaunchBtn = nullptr;
    BannerKind             m_bannerKind = BannerKind::None;
    // Shared "filter connections by interface" menu. Owned by the window;
    // installed both as a popup on a toolbar QToolButton (visible only on
    // the Connections tab) and as a submenu under View → "Show
    // connections on" (disabled when the Connections tab is not active).
    class QMenu           *m_connIfaceFilterMenu       = nullptr;
    class QToolButton     *m_connIfaceFilterBtn        = nullptr; // toolbar trigger
    QAction               *m_connIfaceFilterToolbarAct = nullptr; // QAction wrapping the button
    QAction               *m_connIfaceFilterMenuAct    = nullptr; // QAction wrapping the submenu
    class QComboBox       *m_connViewModeCombo         = nullptr;
    QAction               *m_connViewModeToolbarAct    = nullptr;
    class QComboBox       *m_attrEagernessCombo        = nullptr;
    QAction               *m_attrEagernessToolbarAct   = nullptr;
    // Mirror of the toolbar view-mode dropdown under View → "Group
    // Connections" (radio submenu). Enabled only on the Connections tab,
    // kept in sync with Settings::connectionViewMode in applySettingsToUi().
    class QMenu           *m_connViewModeMenu          = nullptr;
    QAction               *m_connViewModeMenuAct       = nullptr; // QAction wrapping the submenu
    class QActionGroup    *m_connViewModeGroup         = nullptr;
    class QLineEdit       *m_connFilterEdit            = nullptr;
    QString                m_savedFilterExpr;          // as in Settings
    bool                   m_filterErrorShown = false; // in the status bar
    // What the interface menu was last built from: names, checked names.
    QStringList m_ifaceMenuNames;
    bool m_relaunching = false; // a privilege helper is running
    QPointer<util::HandoffServer> m_pendingHandoff;
    class QFrame          *m_filterHelpPopup           = nullptr;
    QTimer                *m_connFilterDebounce        = nullptr;
    QWidget               *m_connTab                   = nullptr; // for tab-change detection

    QTabWidget *m_tabs = nullptr;

    QAction *m_pauseAction    = nullptr;
    QAction *m_settingsAction = nullptr;
    QAction *m_quitAction     = nullptr;
    QAction *m_closeAction    = nullptr;   // Hide-to-tray; visible only when closeToTray is enabled.
    QAction *m_menuBarToggleAction = nullptr;
    QToolBar *m_toolbar       = nullptr;

    // Export actions, shared between the toolbar dropdown and File→Export.
    QAction *m_exportIfacesJsonAct = nullptr;
    QAction *m_exportIfacesCsvAct  = nullptr;
    QAction *m_exportConnsJsonAct  = nullptr;
    QAction *m_exportConnsCsvAct   = nullptr;
    QAction *m_copyIfacesJsonAct   = nullptr;
    QAction *m_copyIfacesCsvAct    = nullptr;
    QAction *m_copyConnsJsonAct    = nullptr;
    QAction *m_copyConnsCsvAct     = nullptr;

    QLabel *m_statusInterfaces = nullptr;
    QLabel *m_statusConnections = nullptr;
    QLabel *m_statusThroughput  = nullptr;
    QLabel *m_statusBackend     = nullptr;

    // Centered "no flows" placeholder shown over the Connections view
    // when the model is empty. Parented to the view's viewport so it
    // tracks size + alternating-row background naturally.
    QLabel *m_connEmptyOverlay  = nullptr;

    bool m_paused = false;
};
