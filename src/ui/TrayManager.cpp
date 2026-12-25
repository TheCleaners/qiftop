#include "TrayManager.h"

#include "config/Settings.h"
#include "util/Units.h"

#include <QAction>
#include <QMenu>
#include <QSystemTrayIcon>

TrayManager::TrayManager(Settings *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
{

    m_icon = new QSystemTrayIcon(this);
    m_icon->setIcon(QIcon::fromTheme(QStringLiteral("network-transmit-receive"),
                                     QIcon::fromTheme(QStringLiteral("network-wired"))));
    m_icon->setToolTip(tr("qiftop — waiting for network statistics…"));

    m_menu = new QMenu;
    m_showAction  = m_menu->addAction(tr("&Show window"));
    m_pauseAction = m_menu->addAction(tr("&Pause"));
    m_pauseAction->setCheckable(true);
    m_menu->addSeparator();
    m_quitAction  = m_menu->addAction(tr("&Quit"));
    m_icon->setContextMenu(m_menu);

    connect(m_showAction,  &QAction::triggered, this, &TrayManager::showWindowRequested);
    connect(m_pauseAction, &QAction::toggled,   this, &TrayManager::pauseToggled);
    connect(m_quitAction,  &QAction::triggered, this, &TrayManager::quitRequested);
    connect(m_icon, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason r) { onActivated(int(r)); });

    // Refresh tooltip whenever the user changes which interfaces are summarised.
    connect(m_settings, &Settings::changed, this, &TrayManager::rebuildTooltip);
}

TrayManager::~TrayManager()
{
    delete m_menu;
}

bool TrayManager::isAvailable() const
{
    return QSystemTrayIcon::isSystemTrayAvailable();
}

void TrayManager::setVisible(bool visible)
{
    m_icon->setVisible(visible && isAvailable());
}

void TrayManager::setPaused(bool paused)
{
    QSignalBlocker block(m_pauseAction);
    m_pauseAction->setChecked(paused);
    m_pauseAction->setText(paused ? tr("&Resume") : tr("&Pause"));
}

void TrayManager::onActivated(int reason)
{
    switch (static_cast<QSystemTrayIcon::ActivationReason>(reason)) {
    case QSystemTrayIcon::Trigger:
    case QSystemTrayIcon::DoubleClick:
        emit showWindowRequested();
        break;
    default:
        break;
    }
}

void TrayManager::onStatsUpdated(const QList<InterfaceStats> &stats, qint64 sampleMs)
{
    m_rates.updateStats(stats, sampleMs);
    rebuildTooltip();
}

void TrayManager::rebuildTooltip()
{
    const auto total = m_rates.totals();
    QStringList lines{tr("Total: ↓ %1   ↑ %2")
                          .arg(util::formatByteRate(total.rxRate),
                               util::formatByteRate(total.txRate))};
    const QStringList selected = m_settings->trayInterfaces();
    for (const auto &row : m_rates.rows()) {
        if (!selected.contains(row.current.name))
            continue;
        if (lines.size() == 1)
            lines << QString(); // blank separator
        lines << QStringLiteral("%1: ↓ %2 ↑ %3")
                     .arg(row.current.name,
                          util::formatByteRate(row.rxRate),
                          util::formatByteRate(row.txRate));
    }
    m_icon->setToolTip(lines.join(QLatin1Char('\n')));
}
