#include "ConntrackMonitor.h"
#include "ConntrackOrient.h"
#include "FlowTopK.h"
#include "backend/Attribution.h"
#include "backend/MonitorCapabilities.h"
#include "backend/ProcessResolver.h"
#include "backend/ProcessResolverFactory.h"
#include "util/Logging.h"

#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QScopeGuard>
#include <QSet>
#include <QTimer>
#include <QtDebug>

#include <algorithm>
#include <memory>
#include <utility>

extern "C" {
#include <libnetfilter_conntrack/libnetfilter_conntrack.h>
}
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

namespace {

constexpr qsizetype kRouteCacheMaxEntries = 8192;
// Routes change (VPN up, DHCP renew), so answers are only kept this long.
constexpr qint64 kRouteCacheTtlMs = 5000;

// Bound the in-process snapshot to the top-N flows by total bytes, mirroring
// the agent's ConnectionsService::kMaxConnections (keep these two in sync).
// On a busy router the conntrack table can hold 100k+ flows; emitting all of
// them every tick — and pinning that into the aggregator/model — is wasteful.
// We keep only the loudest 4096, collected via a K-bounded min-heap (see
// FlowTopK.h::admitFlowTopK) so the transient memory is O(K), not O(table).
// Hosts with fewer than 4096 flows (the overwhelming majority) see no change.
constexpr int kMaxInProcessFlows = 4096;

using AddrToIface = QHash<QHostAddress, QString>;

struct IfaceMap {
    AddrToIface byAddr;     // any local IP → ifname
    QHash<QString, quint32> indexByName;
};

// Build the address → interface name map from QNetworkInterface (which wraps
// netlink). Cheap enough to rebuild every poll; interfaces change rarely but
// addresses (esp. DHCP / IPv6 SLAAC) do come and go.
IfaceMap buildIfaceMap()
{
    IfaceMap m;
    const auto ifaces = QNetworkInterface::allInterfaces();
    for (const auto &i : ifaces) {
        const QString name = i.name();
        m.indexByName.insert(name, quint32(i.index()));
        for (const auto &e : i.addressEntries())
            m.byAddr.insert(e.ip(), name);
    }
    return m;
}

// Route-trick: ask the kernel which source address would be used to reach
// `dst`, by opening a UDP socket and connect()ing without sending. Returns
// the chosen source address or a null QHostAddress on failure. The kernel
// runs the full routing table, including policy routes — exactly what we
// want for forwarded traffic where neither endpoint is local.
QHostAddress routeSourceForDest(const QHostAddress &dst)
{
    const bool v6 = dst.protocol() == QAbstractSocket::IPv6Protocol;
    const int family = v6 ? AF_INET6 : AF_INET;
    int s = ::socket(family, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (s < 0)
        return {};

    int rc;
    if (v6) {
        sockaddr_in6 sa{};
        sa.sin6_family = AF_INET6;
        sa.sin6_port   = htons(53);
        const Q_IPV6ADDR a = dst.toIPv6Address();
        std::memcpy(&sa.sin6_addr, &a, sizeof(a));
        rc = ::connect(s, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    } else {
        sockaddr_in sa{};
        sa.sin_family      = AF_INET;
        sa.sin_port        = htons(53);
        sa.sin_addr.s_addr = htonl(dst.toIPv4Address());
        rc = ::connect(s, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    }
    if (rc < 0) { ::close(s); return {}; }

    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    if (::getsockname(s, reinterpret_cast<sockaddr *>(&ss), &sl) != 0) {
        ::close(s);
        return {};
    }
    ::close(s);

    if (ss.ss_family == AF_INET) {
        const auto *sa = reinterpret_cast<sockaddr_in *>(&ss);
        return QHostAddress(ntohl(sa->sin_addr.s_addr));
    }
    if (ss.ss_family == AF_INET6) {
        const auto *sa = reinterpret_cast<sockaddr_in6 *>(&ss);
        Q_IPV6ADDR a;
        std::memcpy(&a, &sa->sin6_addr, sizeof(a));
        return QHostAddress(a);
    }
    return {};
}

struct PollCtx {
    QList<Connection>            *out;
    const QSet<QHostAddress>     *localAddrs;
    int                           cap  = 0;        // top-N keep limit (<=0 = unbounded)
    int                           seen = 0;        // total flows observed this dump
};

using RouteCache = QHash<QHostAddress, QString>; // dst → ifname

QString attributeIface(const IfaceMap &ifaces, RouteCache &routes,
                       const QHostAddress &local, const QHostAddress &remote)
{
    // Fast path: the local endpoint is one of our addresses.
    if (auto it = ifaces.byAddr.constFind(local); it != ifaces.byAddr.cend())
        return it.value();

    // Forwarded / NAT / virt flow: neither side is a host address. Ask the
    // kernel which interface would be used to reach the remote, caching the
    // answer per-destination to keep syscall pressure low.
    if (remote.isNull())
        return {};
    if (auto it = routes.constFind(remote); it != routes.cend())
        return it.value();
    const QHostAddress src = routeSourceForDest(remote);
    QString iface;
    if (!src.isNull()) {
        if (auto it = ifaces.byAddr.constFind(src); it != ifaces.byAddr.cend())
            iface = it.value();
    }
    if (routes.size() >= kRouteCacheMaxEntries)
        routes.clear();
    routes.insert(remote, iface);
    return iface;
}

QHostAddress replyAddress(const struct nf_conntrack *ct, uint8_t l3, bool source)
{
    if (l3 == AF_INET)
        return QHostAddress(ntohl(nfct_get_attr_u32(
            ct, source ? ATTR_REPL_IPV4_SRC : ATTR_REPL_IPV4_DST)));
    const auto *a = static_cast<const Q_IPV6ADDR *>(
        nfct_get_attr(ct, source ? ATTR_REPL_IPV6_SRC : ATTR_REPL_IPV6_DST));
    return a ? QHostAddress(*a) : QHostAddress();
}

int nfctCallback(enum nf_conntrack_msg_type, struct nf_conntrack *ct, void *data)
{
    auto *ctx = static_cast<PollCtx *>(data);

    const auto getU64 = [ct](enum nf_conntrack_attr a) -> quint64 {
        return nfct_attr_is_set(ct, a) ? nfct_get_attr_u64(ct, a) : 0;
    };
    const quint64 origBytes = getU64(ATTR_ORIG_COUNTER_BYTES);
    const quint64 replBytes = getU64(ATTR_REPL_COUNTER_BYTES);
    // On a big table most flows end here.
    if (!qiftop::backend::linux::wouldAdmit(*ctx->out, origBytes + replBytes, ctx->cap)) {
        ++ctx->seen;
        return NFCT_CB_CONTINUE;
    }
    const quint64 origPkts  = getU64(ATTR_ORIG_COUNTER_PACKETS);
    const quint64 replPkts  = getU64(ATTR_REPL_COUNTER_PACKETS);

    const uint8_t l3 = nfct_get_attr_u8(ct, ATTR_ORIG_L3PROTO);
    const uint8_t l4 = nfct_get_attr_u8(ct, ATTR_ORIG_L4PROTO);

    const L4Proto proto = fromIanaProto(l4);

    QHostAddress src, dst;
    if (l3 == AF_INET) {
        const uint32_t s = nfct_get_attr_u32(ct, ATTR_ORIG_IPV4_SRC);
        const uint32_t d = nfct_get_attr_u32(ct, ATTR_ORIG_IPV4_DST);
        src = QHostAddress(ntohl(s));
        dst = QHostAddress(ntohl(d));
    } else if (l3 == AF_INET6) {
        const auto *sb = static_cast<const Q_IPV6ADDR *>(nfct_get_attr(ct, ATTR_ORIG_IPV6_SRC));
        const auto *db = static_cast<const Q_IPV6ADDR *>(nfct_get_attr(ct, ATTR_ORIG_IPV6_DST));
        if (!sb || !db) return NFCT_CB_CONTINUE;
        src = QHostAddress(*sb);
        dst = QHostAddress(*db);
    } else {
        return NFCT_CB_CONTINUE;
    }

    quint16 sport = 0, dport = 0;
    if (l4proto::hasPorts(proto)) {
        sport = ntohs(nfct_get_attr_u16(ct, ATTR_ORIG_PORT_SRC));
        dport = ntohs(nfct_get_attr_u16(ct, ATTR_ORIG_PORT_DST));
    } else if (l4proto::isIcmp(proto) && nfct_attr_is_set(ct, ATTR_ICMP_ID)) {
        sport = ntohs(nfct_get_attr_u16(ct, ATTR_ICMP_ID));
    }

    Connection c = qiftop::backend::linux::orientConntrackFlow(src, dst,
                                                               sport, dport,
                                                               proto,
                                                               origBytes, replBytes,
                                                               origPkts, replPkts,
                                                               *ctx->localAddrs);
    // Interface lookup waits until the top-K is known: it can cost syscalls.
    if (c.local.address == dst && c.local.port == dport && c.remote.address == src) {
        // Inbound. If the reply comes from elsewhere the flow was DNATed (a
        // published container port): that's where the socket really is.
        const Endpoint server{replyAddress(ct, l3, /*source=*/true),
                              ntohs(nfct_get_attr_u16(ct, ATTR_REPL_PORT_SRC))};
        if (dport != 0 && !server.address.isNull() && server != c.local) {
            c.natLocal  = server;
            c.natRemote = {replyAddress(ct, l3, /*source=*/false),
                           ntohs(nfct_get_attr_u16(ct, ATTR_REPL_PORT_DST))};
        }
    }
    if (proto == L4Proto::Tcp && nfct_attr_is_set(ct, ATTR_TCP_STATE)) {
        const quint8 raw = nfct_get_attr_u8(ct, ATTR_TCP_STATE);
        // Clamp to known TcpState range; future kernel additions become None
        // rather than silently mis-decoded on the wire.
        c.tcpState = (raw <= quint8(TcpState::SynSent2))
                     ? static_cast<TcpState>(raw)
                     : TcpState::None;
    }
    ++ctx->seen;
    // Bounded top-K by bytes: fill to cap, then only admit a flow louder than
    // the current smallest, evicting that smallest. The emitted set is the cap
    // loudest flows (unordered — the aggregator/model sorts for display,
    // exactly as with the agent's capped snapshot). See FlowTopK.h.
    qiftop::backend::linux::admitFlowTopK(*ctx->out, c, ctx->cap);
    return NFCT_CB_CONTINUE;
}

} // namespace

using qiftop::backend::ProcessResolver;

// Worker runs in m_thread. Each tick performs a synchronous conntrack dump via
// libnetfilter_conntrack: NFCT_Q_DUMP makes the kernel stream every active
// flow through our callback. Per-flow byte/packet counters require the kernel
// accounting sysctl `net.netfilter.nf_conntrack_acct=1`; without it the
// counter attributes are absent and rates will read 0. Opening the conntrack
// handle requires CAP_NET_ADMIN (run as root or grant the capability).
class ConntrackMonitor::Worker : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Set on the main thread before the worker's QThread starts (the
    // resolver is constructed there too). ProcessResolver fds are not
    // thread-affine, so it's safe to then use from the worker thread —
    // mirrors how the agent builds the resolver in main() and uses it
    // from the service slot thread. wantChain mirrors the agent: only
    // walk the full nesting chain when the resolver advertises BOTH
    // container-attribution and container-chain.
    void setResolver(std::unique_ptr<ProcessResolver> resolver)
    {
        m_resolver = std::move(resolver);
        m_wantChain = m_resolver
            && m_resolver->capabilities().contains(QStringLiteral("container-attribution"))
            && m_resolver->capabilities().contains(QStringLiteral("container-chain"));
    }

    void setInitialIntervalMs(int ms) { m_intervalMs = ms; }

public slots:
    void start()
    {
        m_timer = new QTimer(this);
        connect(m_timer, &QTimer::timeout, this, &Worker::poll);
        if (m_intervalMs <= 0) return;
        m_timer->start(m_intervalMs);

        // Fire an immediate poll so the table populates without waiting a tick.
        pollSoon();
    }

    void stop()
    {
        if (m_timer) {
            m_timer->stop();
            m_timer->deleteLater();
            m_timer = nullptr;
        }
    }

    void setPollIntervalMs(int ms)
    {
        if (!m_timer) return;
        m_intervalMs = ms;
        if (m_resolver) m_resolver->setActive(ms > 0);
        if (ms <= 0) {
            m_timer->stop();
            return;
        }
        // Coming out of a pause or a slow cadence, whoever asked is waiting.
        const bool overdue = !m_timer->isActive() || !m_sincePoll.isValid()
                          || m_sincePoll.elapsed() >= ms;
        m_timer->start(ms);
        if (overdue) pollSoon();
    }

signals:
    void connectionsUpdated(QList<Connection> connections, qint64 sampleMs);
    void permissionDenied(QString detail);
    void accountingUnavailable(QString detail);
    void accountingRestored();

private:
    // Kernel flow accounting (nf_conntrack_acct) must be on for the
    // CTA_COUNTERS_{ORIG,REPLY} attributes to be present. If it's off, try
    // to flip it ourselves (needs CAP_NET_ADMIN, which we have if conntrack
    // dumps work). If we can't, tell the UI so it can hint at the user.
    // Re-checked now and then: the module may load after us, or someone may
    // reset the sysctl.
    void checkAccounting()
    {
        if (m_acctAge.isValid() && m_acctAge.elapsed() < (m_acctOk ? 30'000 : 5'000))
            return;
        m_acctAge.start();
        const QString problem = enableAccounting();
        const bool ok = problem.isEmpty();
        if (ok == m_acctOk) return;
        m_acctOk = ok;
        if (ok) emit accountingRestored();
        else    emit accountingUnavailable(problem);
    }

    // Returns what is wrong, or an empty string when accounting is on.
    QString enableAccounting()
    {
        QFile f(QStringLiteral("/proc/sys/net/netfilter/nf_conntrack_acct"));
        if (!f.open(QIODevice::ReadOnly))
            return tr("kernel sysctl unavailable: %1").arg(f.errorString());
        const QByteArray cur = f.readAll().trimmed();
        f.close();
        if (cur == "1") return {};

        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return tr("kernel flow accounting is off and we lack permission to "
                      "enable it (try: sudo sysctl -w "
                      "net.netfilter.nf_conntrack_acct=1)");
        if (f.write("1\n") != 2 || !f.flush())
            return tr("failed to enable kernel flow accounting: %1").arg(f.errorString());
        qCInfo(lcVerbose) << "ConntrackMonitor: enabled nf_conntrack_acct";
        // New flows from now on carry counters. Existing flows in the dump
        // will still show 0 until they're renewed.
        return {};
    }

    void pollSoon()
    {
        if (std::exchange(m_pollQueued, true)) return;
        QMetaObject::invokeMethod(this, &Worker::poll, Qt::QueuedConnection);
    }

private slots:
    void poll()
    {
        m_pollQueued = false;
        m_sincePoll.start();
        // A dump takes about 1.4 ms per 1000 flows. On a big router that is
        // longer than the shortest interval; keep to a fifth of the time.
        const auto pace = qScopeGuard([this] {
            if (!m_timer || !m_timer->isActive()) return;
            const auto cost = int(m_sincePoll.elapsed());
            const int  want = 5 * cost > m_intervalMs ? 4 * cost : m_intervalMs;
            if (want != m_intervalMs || m_timer->interval() != m_intervalMs)
                m_timer->start(want);
        });
        QList<Connection> flows;
        flows.reserve(kMaxInProcessFlows);
        const IfaceMap ifaceMap = buildIfaceMap();
        QSet<QHostAddress> localAddrs;
        localAddrs.reserve(ifaceMap.byAddr.size());
        for (auto it = ifaceMap.byAddr.cbegin(); it != ifaceMap.byAddr.cend(); ++it)
            localAddrs.insert(it.key());

        struct nfct_handle *h = nfct_open(CONNTRACK, 0);
        if (!h) {
            if (!m_warnedOpen) {
                const QString reason = QString::fromLocal8Bit(std::strerror(errno));
                qWarning("ConntrackMonitor: nfct_open failed (need CAP_NET_ADMIN); "
                         "the Connections tab will stay empty.");
                emit permissionDenied(reason);
                m_warnedOpen = true;
            }
            emit connectionsUpdated(applyAttribution(flows),
                                    qiftop::backend::monotonicMs());
            return;
        }

        const qint64 sampleMs = qiftop::backend::monotonicMs();
        PollCtx ctx{&flows, &localAddrs, kMaxInProcessFlows, 0};
        nfct_callback_register(h, NFCT_T_ALL, &nfctCallback, &ctx);

        // AF_UNSPEC lists all families in one pass over the table.
        const uint32_t family = AF_UNSPEC;
        if (nfct_query(h, NFCT_Q_DUMP, &family) < 0 && !m_warnedDump) {
            const int err = errno;   // logging may change it
            qWarning("ConntrackMonitor: nfct_query(NFCT_Q_DUMP) failed: %s",
                     std::strerror(err));
            if (err == EPERM || err == EACCES)
                emit permissionDenied(QString::fromLocal8Bit(std::strerror(err)));
            m_warnedDump = true;
        }
        nfct_close(h);
        // After the dump: opening conntrack may just have loaded the module.
        checkAccounting();

        if (!m_routeAge.isValid() || m_routeAge.elapsed() >= kRouteCacheTtlMs) {
            m_routeCache.clear();
            m_routeAge.start();
        }
        for (Connection &c : flows) {
            c.iface   = attributeIface(ifaceMap, m_routeCache,
                                       c.local.address, c.remote.address);
            c.ifIndex = ifaceMap.indexByName.value(c.iface, 0);
        }

        // One-time notice if the kernel table exceeded the cap — the user is
        // seeing only the loudest kMaxInProcessFlows flows (matches the agent).
        if (ctx.seen > kMaxInProcessFlows && !m_warnedCap) {
            qWarning("ConntrackMonitor: conntrack table has %d flows; capping the "
                     "in-process snapshot at the %d loudest by bytes (warning "
                     "once; suppressing repeats).",
                     ctx.seen, kMaxInProcessFlows);
            m_warnedCap = true;
        }

        emit connectionsUpdated(applyAttribution(flows), sampleMs);
    }

private:
    // Enrich the snapshot with process/container attribution from the wired
    // resolver, in place, then return it. No-op when no resolver is wired
    // (e.g. injected null) or the flow list is empty. Runs on the worker
    // thread; the resolver's own bounds + starttime guards + ENOENT
    // tolerance (AGENTS.md §8a) keep this within the per-tick budget — we
    // call it exactly once per snapshot, never per flow. Factored so BOTH
    // emit sites (the nfct_open-failure early return and the normal path)
    // attribute identically.
    QList<Connection> &applyAttribution(QList<Connection> &flows)
    {
        if (m_resolver) {
            qiftop::backend::attributeFlows(
                flows, m_resolver.get(),
                qiftop::backend::AttributionOptions{m_wantChain});
        }
        return flows;
    }

    QTimer *m_timer       = nullptr;
    bool    m_warnedOpen  = false;
    bool    m_warnedDump  = false;
    bool    m_warnedCap   = false;
    bool    m_acctOk      = true;
    QElapsedTimer m_acctAge;
    bool    m_pollQueued  = false;
    int     m_intervalMs  = 1000;
    QElapsedTimer m_sincePoll;

    // Process/container attribution resolver, constructed on the main thread
    // and used here on the worker thread (fds are not thread-affine).
    // Null when injected as such (tests) — applyAttribution() then no-ops.
    std::unique_ptr<ProcessResolver> m_resolver;
    bool                             m_wantChain = false;

    // Interface of forwarded flows by destination, see attributeIface().
    RouteCache    m_routeCache;
    QElapsedTimer m_routeAge;
};

ConntrackMonitor::ConntrackMonitor(QObject *parent)
    : ConntrackMonitor(qiftop::backend::createProcessResolver(), parent)
{
}

ConntrackMonitor::ConntrackMonitor(std::unique_ptr<qiftop::backend::ProcessResolver> resolver,
                                   QObject *parent)
    : ConnectionMonitor(parent)
    , m_worker(new Worker)
{
    init(std::move(resolver));
}

void ConntrackMonitor::init(std::unique_ptr<qiftop::backend::ProcessResolver> resolver)
{
    // Snapshot the resolver's probed capabilities on the main thread BEFORE
    // handing it to the worker, so capabilities() (called from the main
    // thread) reads an immutable copy and never races the worker.
    if (resolver) m_resolverCaps = resolver->capabilities();
    m_worker->setResolver(std::move(resolver));

    m_worker->moveToThread(&m_thread);

    connect(&m_thread, &QThread::started,  m_worker, &Worker::start);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);

    connect(m_worker, &Worker::connectionsUpdated,
            this,     &ConnectionMonitor::connectionsUpdated);
    connect(m_worker, &Worker::permissionDenied,
            this,     &ConnectionMonitor::permissionDenied);
    connect(m_worker, &Worker::accountingUnavailable,
            this,     &ConnectionMonitor::accountingUnavailable);
    connect(m_worker, &Worker::accountingRestored,
            this,     &ConnectionMonitor::accountingRestored);
}

ConntrackMonitor::~ConntrackMonitor()
{
    ConntrackMonitor::stop();
}

void ConntrackMonitor::start()
{
    m_worker->setInitialIntervalMs(m_intervalMs); // the thread isn't running yet
    m_thread.start();
}

void ConntrackMonitor::stop()
{
    if (!m_thread.isRunning())
        return;
    QMetaObject::invokeMethod(m_worker, &Worker::stop, Qt::QueuedConnection);
    m_thread.quit();
    m_thread.wait();
}

void ConntrackMonitor::setPollIntervalMs(int ms)
{
    m_intervalMs = ms;
    if (!m_thread.isRunning())
        return;
    QMetaObject::invokeMethod(m_worker, "setPollIntervalMs",
                              Qt::QueuedConnection, Q_ARG(int, ms));
}

QStringList ConntrackMonitor::capabilities() const
{
    // Structural tokens the conntrack dump actually delivers: proto (mapped
    // to IANA on the wire / kept as L4Proto in-process) and the TCP
    // conntrack state (ATTR_TCP_STATE). Direction and reason are inferred
    // client-side, not here, so we don't advertise those.
    QStringList caps{
        QStringLiteral("iana-proto"),
        QStringLiteral("tcp-state"),
    };
    // Mirror the *-attribution-wire tokens off the wired resolver's probed
    // capabilities — the same mapping the DBus agent uses in
    // InterfacesService — so the self-elevated / no-agent in-process path
    // lights the GUI/TUI Process & Container columns exactly like the agent
    // path does. Unprivileged runs probe a thinner resolver and advertise
    // correspondingly fewer tokens; that's honest.
    caps += qiftop::backend::attributionWireTokens(m_resolverCaps);
    return caps;
}

#include "ConntrackMonitor.moc"
