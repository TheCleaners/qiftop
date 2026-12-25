#include "ConnectionModel.h"
#include "Contrast.h"
#include "GaugeRoles.h"
#include "util/Printable.h"
#include "util/Units.h"

#include <QApplication>
#include <QFont>
#include <QPalette>
#include <QScopedValueRollback>

using qiftop::aggregate::ConnectionAggregator;

// How many samples a connection must accumulate before its adaptive
// reference (and therefore the gauge fraction / Max columns) is considered
// meaningful. The first 1–2 samples don't have enough history for the CMA
// to differ from the instantaneous reading, which would otherwise paint the
// gauge at ~100% on every new connection.
static constexpr quint64 kGaugeWarmupSamples = 4;

namespace {
// Without a process there is nothing to look a container up for, so "(host)"
// would be a guess (and wrong for a VM's traffic routed through this machine).
bool containerUnknown(const Connection &c)
{
    return c.process.pid <= 0 && c.reason != AttributionReason::Resolved;
}

// Names come from other users; nothing they put in one may rearrange the text
// around it. Done once here, so that filters and menus agree with the table.
QList<Connection> printableNames(QList<Connection> conns)
{
    const auto clean = [](qiftop::backend::ContainerInfo &ci) {
        ci.id   = util::printable(std::move(ci.id));
        ci.name = util::printable(std::move(ci.name));
    };
    for (Connection &c : conns) {
        c.process.comm = util::printable(std::move(c.process.comm));
        clean(c.container);
        for (auto &ci : c.containerChain)
            clean(ci);
    }
    return conns;
}
} // namespace

ConnectionModel::ConnectionModel(QObject *parent)
    : QAbstractTableModel(parent)
{
    // Translate the aggregator's granular change signals 1:1 onto the
    // QAbstractItemModel protocol. The connections are direct (same thread),
    // so an *AboutTo* signal -> begin*, the aggregator mutates m_rows, then
    // the completion signal -> end*, bracketing the mutation exactly.
    const int lastCol = static_cast<int>(Column::ColumnCount) - 1;
    connect(&m_agg, &ConnectionAggregator::rowsAboutToBeInserted, this,
            [this](int first, int last) { beginInsertRows({}, first, last); });
    connect(&m_agg, &ConnectionAggregator::rowsInserted, this,
            [this] { endInsertRows(); });
    connect(&m_agg, &ConnectionAggregator::rowsAboutToBeRemoved, this,
            [this](int first, int last) { beginRemoveRows({}, first, last); });
    connect(&m_agg, &ConnectionAggregator::rowsRemoved, this,
            [this] { endRemoveRows(); });
    connect(&m_agg, &ConnectionAggregator::rowsUpdated, this,
            [this, lastCol](int first, int last) {
                // A smoothing step only moves the displayed rates; a poll
                // update can change anything (incl. attribution → group key)
                // but the flow's own text.
                // Anything else (a resolved hostname) may change that too.
                emit dataChanged(index(first, 0), index(last, lastCol),
                                 m_advancingSmoothing ? rateRoles()
                                 : m_polling          ? updateRoles()
                                                      : QList<int>{});
            });
    connect(&m_agg, &ConnectionAggregator::viewDataChanged, this,
            [this, lastCol] {
                if (m_agg.rowCount() > 0)
                    emit dataChanged(index(0, 0), index(m_agg.rowCount() - 1, lastCol));
            });
}

QList<int> ConnectionModel::rateRoles()
{
    return {Qt::DisplayRole, SortRole, RxRateRole, TxRateRole,
            qiftop::ui::GaugeFractionRole};
}

QList<int> ConnectionModel::updateRoles()
{
    return rateRoles() << ConnectionRole << Qt::ToolTipRole << Qt::FontRole
                       << Qt::ForegroundRole << Qt::BackgroundRole
                       << qiftop::ui::GaugeDarkColorRole;
}

void ConnectionModel::updateConnections(QList<Connection> connections, qint64 sampleMs)
{
    const QScopedValueRollback guard(m_polling, true);
    m_agg.updateConnections(printableNames(std::move(connections)), sampleMs);
}

void ConnectionModel::applyAttributionPatch(const QList<Connection> &patch)
{
    const QScopedValueRollback guard(m_polling, true); // same roles as a poll
    m_agg.applyAttributionPatch(printableNames(patch));
}

void ConnectionModel::advanceSmoothing()
{
    const QScopedValueRollback guard(m_advancingSmoothing, true);
    m_agg.advanceSmoothing();
}

int ConnectionModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_agg.rowCount();
}

int ConnectionModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(Column::ColumnCount);
}

void ConnectionModel::setTintRowByDirection(bool v)
{
    if (v == m_tintRowByDirection) return;
    m_tintRowByDirection = v;
    if (m_agg.rowCount() > 0) {
        const int lastCol = static_cast<int>(Column::ColumnCount) - 1;
        emit dataChanged(index(0, 0),
                         index(m_agg.rowCount() - 1, lastCol),
                         {Qt::BackgroundRole});
    }
}

void ConnectionModel::setThroughputGaugeEnabled(bool v)
{
    if (v == m_gaugeEnabled) return;
    m_gaugeEnabled = v;
    if (m_agg.rowCount() > 0) {
        const int lastCol = static_cast<int>(Column::ColumnCount) - 1;
        emit dataChanged(index(0, 0), index(m_agg.rowCount() - 1, lastCol));
    }
}

QVariant ConnectionModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_agg.rowCount())
        return {};

    const Row        &row = m_agg.rowAt(index.row());
    const auto        col = static_cast<Column>(index.column());
    const Connection &c   = row.current;

    switch (role) {
    case Qt::DisplayRole:
        switch (col) {
        case Column::Iface:   return c.iface.isEmpty() ? QStringLiteral("—") : c.iface;
        case Column::Flow:
            return QStringLiteral("%1  %2 → %3")
                .arg(m_agg.protoLabel(c), m_agg.endpointText(c.local, c.proto), m_agg.endpointText(c.remote, c.proto));
        case Column::RxRate:  return util::formatByteRate(row.rxRate);
        case Column::TxRate:  return util::formatByteRate(row.txRate);
        case Column::RxTotal: return util::formatBytes(c.rxBytes);
        case Column::TxTotal: return util::formatBytes(c.txBytes);
        case Column::RxMax: {
            if (row.samples < kGaugeWarmupSamples)
                return QStringLiteral("—");
            const double v = m_agg.rxReference(row);
            return v > 0.0 ? util::formatByteRate(v) : QStringLiteral("—");
        }
        case Column::TxMax: {
            if (row.samples < kGaugeWarmupSamples)
                return QStringLiteral("—");
            const double v = m_agg.txReference(row);
            return v > 0.0 ? util::formatByteRate(v) : QStringLiteral("—");
        }
        case Column::Process:
            if (c.process.pid > 0) {
                const QString name = c.process.comm.isEmpty()
                                         ? QStringLiteral("pid %1").arg(c.process.pid)
                                         : c.process.comm;
                return QStringLiteral("%1  [%2]").arg(name, QString::number(c.process.pid));
            }
            // No local process: explain why rather than a bare dash, so a
            // router/NAT host's forwarded flows aren't mistaken for a bug.
            switch (c.reason) {
            case AttributionReason::Forwarded:     return QStringLiteral("— forwarded —");
            case AttributionReason::Orphaned:      return QStringLiteral("— orphaned —");
            case AttributionReason::NoLocalSocket: return QStringLiteral("— no socket —");
            case AttributionReason::Resolved:      break;   // pid==0 + Resolved: backend didn't set reason
            }
            return QStringLiteral("—");
        case Column::Container: {
            const auto &ci = c.container;
            if (ci.runtime.isEmpty() && ci.name.isEmpty() && ci.id.isEmpty())
                return containerUnknown(c) ? QStringLiteral("—") : QStringLiteral("(host)");
            const QString display = !ci.name.isEmpty() ? ci.name : ci.id;
            const QString primary = ci.runtime.isEmpty()
                                        ? display
                                        : QStringLiteral("%1:%2").arg(ci.runtime, display);
            if (c.containerChain.size() >= 2)
                return QStringLiteral("%1  ▸").arg(primary);
            return primary;
        }
        case Column::ColumnCount: break;
        }
        return {};

    case SortRole:
        switch (col) {
        case Column::Iface:   return c.iface;
        case Column::Flow:    return c.remote.address.toString();
        case Column::RxRate:  return row.rxRate;
        case Column::TxRate:  return row.txRate;
        case Column::RxTotal: return static_cast<qulonglong>(c.rxBytes);
        case Column::TxTotal: return static_cast<qulonglong>(c.txBytes);
        case Column::RxMax:   return m_agg.rxReference(row);
        case Column::TxMax:   return m_agg.txReference(row);
        case Column::Process:
            // By name, then pid; flows without a process sort after all names.
            return c.process.pid > 0
                       ? QStringLiteral("%1\u0001%2").arg(
                             c.process.comm.toLower(),
                             QStringLiteral("%1").arg(c.process.pid, 10, 10, QLatin1Char('0')))
                       : QStringLiteral("\uffff%1").arg(static_cast<int>(c.reason));
        case Column::Container: {
            const auto &ci = c.container;
            if (!ci.name.isEmpty()) return ci.name;
            if (!ci.id.isEmpty())   return ci.id;
            return QStringLiteral("\u0001(host)"); // sort to one end
        }
        case Column::ColumnCount: break;
        }
        return {};

    case IsIPv6Role:
        return c.local.isIPv6() || c.remote.isIPv6();
    case ProtoTextRole:
        return m_agg.protoLabel(c);
    case ProtoRole:
        return static_cast<int>(c.proto);
    case LocalTextRole:
        return m_agg.endpointText(c.local, c.proto);
    case RemoteTextRole:
        return m_agg.endpointText(c.remote, c.proto);
    case IsStaleRole:
        return row.stale;
    case IfaceNameRole:
        return c.iface;
    case DirectionRole:
        return static_cast<int>(c.direction);
    case ConnectionRole:
        return QVariant::fromValue(c);
    case RxRateRole:
        return row.rxRate;
    case TxRateRole:
        return row.txRate;
    case HostnameLocalRole:
        return m_agg.cachedHostname(c.local.address);
    case HostnameRemoteRole:
        return m_agg.cachedHostname(c.remote.address);
    case ProcessPidRole:
        return c.process.pid;
    case ProcessCommRole:
        return c.process.comm;
    case ContainerRuntimeRole:
        return c.container.runtime;
    case ContainerIdRole:
        return c.container.id;
    case ContainerNameRole:
        return c.container.name;
    case ContainerChainRole: {
        QStringList out;
        out.reserve(c.containerChain.size());
        for (const auto &ci : c.containerChain) {
            const QString display = !ci.name.isEmpty() ? ci.name : ci.id;
            out << (ci.runtime.isEmpty()
                        ? display
                        : QStringLiteral("%1:%2").arg(ci.runtime, display));
        }
        return out;
    }

    case Qt::ToolTipRole: {
        // Tooltip injection hardening (M2): Qt auto-detects rich text in
        // tooltips, and comm / container runtime/id/name are attacker-
        // controlled. Escape every dynamic field and render as DELIBERATE
        // rich text (<qt> + <br>).
        const auto esc = [](const QString &s) { return s.toHtmlEscaped(); };
        switch (col) {
        case Column::Process:
            if (c.process.pid <= 0) {
                switch (c.reason) {
                case AttributionReason::Forwarded:
                    return QStringLiteral("Forwarded flow — routed/NAT through this "
                                          "host; neither endpoint is local, so there "
                                          "is no local process to attribute.");
                case AttributionReason::Orphaned:
                    return QStringLiteral("Orphaned flow — the TCP connection is "
                                          "tearing down and its socket is already "
                                          "gone, so it has no owning process.");
                case AttributionReason::NoLocalSocket:
                    return QStringLiteral("No local socket — the owning socket wasn't "
                                          "found (a closed UDP flow still in conntrack, "
                                          "a kernel socket, or a process in a namespace "
                                          "the resolver can't reach).");
                case AttributionReason::Resolved:
                    break;
                }
                return QStringLiteral("Unattributed flow");
            }
            return QStringLiteral("<qt>pid: %1<br>comm: %2<br>uid: %3<br><br>Right-click → Details for cmdline / exe / cwd</qt>")
                .arg(QString::number(c.process.pid),
                     c.process.comm.isEmpty() ? QStringLiteral("?") : esc(c.process.comm),
                     QString::number(c.process.uid));
        case Column::Container: {
            if (c.container.runtime.isEmpty() && c.container.id.isEmpty()
                && c.container.name.isEmpty()) {
                return containerUnknown(c)
                    ? QStringLiteral("Unknown: the flow has no local process to look up")
                    : QStringLiteral("Host process (no container)");
            }
            QString s = QStringLiteral("runtime: %1<br>id: %2<br>name: %3")
                .arg(c.container.runtime.isEmpty() ? QStringLiteral("?") : esc(c.container.runtime),
                     c.container.id.isEmpty()      ? QStringLiteral("?") : esc(c.container.id),
                     c.container.name.isEmpty()    ? QStringLiteral("?") : esc(c.container.name));
            if (c.containerChain.size() >= 2 && m_showContainerChainInTooltip) {
                s += QStringLiteral("<br><br>Nesting (outer → inner):");
                for (const auto &ci : c.containerChain) {
                    const QString disp = !ci.name.isEmpty() ? ci.name
                                                            : ci.id;
                    s += QStringLiteral("<br>&nbsp;&nbsp;• %1:%2")
                             .arg(ci.runtime.isEmpty() ? QStringLiteral("?") : esc(ci.runtime),
                                  esc(disp));
                }
            }
            return QStringLiteral("<qt>%1</qt>").arg(s);
        }
        default: return {};
        }
    }

    case qiftop::ui::GaugeFractionRole: {
        if (!m_gaugeEnabled)
            return {};
        if (row.samples < kGaugeWarmupSamples)
            return 0.0;
        const double refRx = m_agg.rxReference(row);
        const double refTx = m_agg.txReference(row);
        const double ref   = refRx + refTx;
        if (ref <= 0.0)
            return 0.0;
        const double cur = row.rxRate + row.txRate;
        return qBound(0.0, cur / ref, 1.0);
    }
    case qiftop::ui::GaugeDarkColorRole: {
        if (!m_gaugeEnabled)
            return {};
        const QPalette pal  = QApplication::palette();
        const QColor   base = pal.color(QPalette::Base);
        const bool     dark = base.lightness() < 128;
        QColor hue = dark ? QColor(90, 90, 90) : QColor(190, 190, 190);
        if (m_tintRowByDirection) {
            if (c.reason == AttributionReason::Forwarded)
                hue = dark ? QColor(130, 110, 40) : QColor(235, 215, 130);
            else if (c.direction == Direction::Outbound)
                hue = dark ? QColor(60, 130, 60) : QColor(170, 220, 170);
            else if (c.direction == Direction::Inbound)
                hue = dark ? QColor(140, 60, 60) : QColor(240, 180, 180);
        }
        return qiftop::ui::gaugeFill(hue, base, pal.color(QPalette::Text));
    }

    case Qt::FontRole: {
        QFont f;
        if (row.stale) f.setItalic(true);
        return f;
    }
    case Qt::ForegroundRole:
        if (row.stale)
            return QVariant::fromValue(QApplication::palette().color(QPalette::Disabled, QPalette::Text));
        // Colour-code the synthetic reason label on unattributed flows so a
        // forwarded/orphaned flow reads as "no owner by design" at a glance,
        // distinct from a real process name.
        if (col == Column::Process && c.process.pid <= 0) {
            const bool dark =
                QApplication::palette().color(QPalette::Base).lightness() < 128;
            switch (c.reason) {
            case AttributionReason::Forwarded:      // informational — routed/NAT
                return QVariant::fromValue(dark ? QColor(120, 170, 235)
                                                : QColor(40, 100, 190));
            case AttributionReason::Orphaned:       // transient — socket gone
                return QVariant::fromValue(dark ? QColor(215, 170, 90)
                                                : QColor(160, 110, 20));
            case AttributionReason::NoLocalSocket:  // muted — unknown owner
                return QVariant::fromValue(dark ? QColor(150, 150, 150)
                                                : QColor(120, 120, 120));
            case AttributionReason::Resolved:
                break;
            }
        }
        return {};

    case Qt::BackgroundRole:
        if (m_tintRowByDirection) {
            const QColor baseCol = QApplication::palette().color(QPalette::Base);
            const bool   dark    = baseCol.lightness() < 128;
            if (c.reason == AttributionReason::Forwarded) {
                if (m_gaugeEnabled)
                    return dark ? QColor(45, 40, 22) : QColor(252, 248, 230);
                return dark ? QColor(60, 52, 28) : QColor(248, 240, 200);
            }
            if (c.direction == Direction::Outbound) {
                if (m_gaugeEnabled)
                    return dark ? QColor(28, 50, 28) : QColor(235, 250, 235);
                return dark ? QColor(36, 70, 36) : QColor(220, 245, 220);
            }
            if (c.direction == Direction::Inbound) {
                if (m_gaugeEnabled)
                    return dark ? QColor(50, 28, 28) : QColor(252, 235, 235);
                return dark ? QColor(70, 36, 36) : QColor(250, 220, 220);
            }
        }
        return {};

    case Qt::TextAlignmentRole:
        if (col == Column::Flow || col == Column::Iface
            || col == Column::Process || col == Column::Container)
            return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
        return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
    default:
        break;
    }
    return {};
}

QVariant ConnectionModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};

    switch (static_cast<Column>(section)) {
    case Column::Iface:   return tr("Iface");
    case Column::Flow:    return tr("Flow");
    case Column::RxRate:  return tr("RX rate");
    case Column::TxRate:  return tr("TX rate");
    case Column::RxTotal: return tr("RX total");
    case Column::TxTotal: return tr("TX total");
    case Column::RxMax:   return tr("Max RX");
    case Column::TxMax:   return tr("Max TX");
    case Column::Process: return tr("Process");
    case Column::Container: return tr("Container");
    case Column::ColumnCount: break;
    }
    return {};
}

QStringList ConnectionModel::exportHeaders() const
{
    return {
        QStringLiteral("iface"),
        QStringLiteral("proto"),
        QStringLiteral("localAddress"),
        QStringLiteral("localPort"),
        QStringLiteral("remoteAddress"),
        QStringLiteral("remotePort"),
        QStringLiteral("remoteHostname"),
        QStringLiteral("rxBytes"),
        QStringLiteral("txBytes"),
        QStringLiteral("rxPackets"),
        QStringLiteral("txPackets"),
        QStringLiteral("rxBytesPerSec"),
        QStringLiteral("txBytesPerSec"),
        QStringLiteral("rxBytesPerSecRef"),
        QStringLiteral("txBytesPerSecRef"),
        QStringLiteral("pid"),
        QStringLiteral("uid"),
        QStringLiteral("comm"),
        QStringLiteral("containerRuntime"),
        QStringLiteral("containerId"),
        QStringLiteral("containerName"),
    };
}

int ConnectionModel::exportRowCount() const
{
    return m_agg.rowCount();
}

QVariantList ConnectionModel::exportRow(int row) const
{
    if (row < 0 || row >= m_agg.rowCount())
        return {};
    const Row        &r = m_agg.rowAt(row);
    const Connection &c = r.current;
    const QString remoteName = m_agg.cachedHostname(c.remote.address);
    return {
        c.iface,
        l4ProtoToString(c.proto),
        c.local.address.toString(),
        c.local.port,
        c.remote.address.toString(),
        c.remote.port,
        remoteName,
        static_cast<qulonglong>(c.rxBytes),
        static_cast<qulonglong>(c.txBytes),
        static_cast<qulonglong>(c.rxPackets),
        static_cast<qulonglong>(c.txPackets),
        r.rxRate,
        r.txRate,
        m_agg.rxReference(r),
        m_agg.txReference(r),
        c.process.valid() ? QVariant(c.process.pid) : QVariant(),
        c.process.valid() ? QVariant(c.process.uid) : QVariant(),
        c.process.comm,
        c.container.runtime,
        c.container.id,
        c.container.name,
    };
}
