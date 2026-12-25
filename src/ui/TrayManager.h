#pragma once

#include <QObject>
#include <QStringList>

#include "aggregate/InterfaceAggregator.h"
#include "backend/NetworkMonitor.h"

class QAction;
class QMenu;
class QSystemTrayIcon;
class Settings;

// Manages the system tray icon: tooltip with live aggregate + per-interface
// rates (limited to those the user opted in via Settings::trayInterfaces),
// and a context menu (Show, Pause, Quit).
//
// Availability is not guaranteed on all sessions — check isAvailable() before
// relying on tray-only behaviours such as close-to-tray.
class TrayManager : public QObject {
    Q_OBJECT

public:
    TrayManager(Settings *settings, QObject *parent = nullptr);
    ~TrayManager() override;

    [[nodiscard]] bool isAvailable() const;
    void setVisible(bool visible);

    // Reflects the current Pause state to the tray context menu.
    void setPaused(bool paused);

    // Shown in place of the rates until the next snapshot, when there is no
    // current data.
    void setNotice(const QString &notice);
    [[nodiscard]] QString toolTip() const;

    // Whole-host rates of the last snapshot; also shown in the status bar.
    [[nodiscard]] const qiftop::aggregate::InterfaceAggregator &rates() const { return m_rates; }

public slots:
    // Consume the same stat snapshots the model receives; computes per-tick
    // rates and refreshes the tooltip.
    void onStatsUpdated(const QList<InterfaceStats> &stats,
                        qint64 sampleMs = qiftop::backend::kUnstamped);

signals:
    // Triggered by left-click / DoubleClick / "Show window" menu entry.
    void showWindowRequested();
    // From "Pause"/"Resume" checkable menu entry.
    void pauseToggled(bool paused);
    // From "Quit" menu entry — caller is expected to actually quit the app.
    void quitRequested();

private slots:
    void onActivated(int reason); // QSystemTrayIcon::ActivationReason

private:
    void rebuildTooltip();

    QString          m_notice;
    Settings        *m_settings = nullptr;
    QSystemTrayIcon *m_icon     = nullptr;
    QMenu           *m_menu     = nullptr;
    QAction         *m_showAction  = nullptr;
    QAction         *m_pauseAction = nullptr;
    QAction         *m_quitAction  = nullptr;

    qiftop::aggregate::InterfaceAggregator m_rates;
};
