#include "BsdConnectionWorker.h"
#include "BsdFlowKey.h"
#include "BsdSocketResolver.h"
#include "backend/SampleClock.h"
#include "util/ConnectionHeuristics.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sysctl.h>

#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <ifaddrs.h>

#include <pcap.h>

#include <QSocketNotifier>
#include <QtEndian>

#include "util/Logging.h"

namespace qiftop::backend::bsd {

namespace {

constexpr int    kSnapLen        = 128;   // enough for L2 + IPv6 + TCP headers
constexpr qint64 kSyncMs         = 3000;  // look for new interfaces this often
constexpr int    kBufferBytes    = 4 * 1024 * 1024;
constexpr int    kCaptureTimeout = 100;   // pcap to_ms
constexpr qint64 kFlowTtlMs      = 30000; // prune flows unseen this long
constexpr int    kMaxFlows       = 16384; // hard cap on tracked flows
constexpr int    kSnapshotCap    = 4096;  // top-N by bytes per emitted snapshot

// A socket-table refresh costs a few sysctls over every open file. Under
// connection churn, space the extra ones so they use at most ~1/5 of a core.
constexpr qint64 kMinRefreshGapMs     = 1;
constexpr qint64 kRefreshGapPerCost   = 5;

// UDP has no SYN to mark a new connection. After this much silence, a send may
// come from another process that was given the same port.
constexpr qint64 kUdpReuseIdleMs      = 2000;

std::optional<LinkType> linkTypeOf(int datalink)
{
    switch (datalink) {
    case DLT_EN10MB: return LinkType::Ethernet;
    case DLT_NULL:
    case DLT_LOOP:   return LinkType::AddressFamily;
    case DLT_RAW:    return LinkType::Raw;
    default:         return {}; // e.g. pflog: copies of packets, in its own format
    }
}

// Stable ordering used to normalise both-local / forwarded flows so the two
// directions collapse to one entry. Higher port (the ephemeral client side)
// sorts as "local"; ties break on address string.
bool endpointGreater(const Endpoint &a, const Endpoint &b)
{
    if (a.port != b.port)
        return a.port > b.port;
    return a.address.toString() > b.address.toString();
}

} // namespace

BsdConnectionWorker::BsdConnectionWorker(QObject *parent)
    : QObject(parent)
{}

BsdConnectionWorker::~BsdConnectionWorker()
{
    stop();
}

void BsdConnectionWorker::refreshLocalState()
{
    m_localAddrs.clear();
    m_loopbackAddrs.clear();
    m_addrIfIndex.clear();

    ifaddrs *ifap = nullptr;
    if (getifaddrs(&ifap) == 0 && ifap) {
        for (ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr)
                continue;
            const bool loop = (ifa->ifa_flags & IFF_LOOPBACK) != 0;
            const int fam = ifa->ifa_addr->sa_family;
            if (fam == AF_INET) {
                const auto *sin = reinterpret_cast<sockaddr_in *>(ifa->ifa_addr);
                QHostAddress a(qFromBigEndian<quint32>(&sin->sin_addr.s_addr));
                (loop ? m_loopbackAddrs : m_localAddrs).insert(a);
                m_addrIfIndex.insert(a, if_nametoindex(ifa->ifa_name));
            } else if (fam == AF_INET6) {
                const auto *sin6 = reinterpret_cast<sockaddr_in6 *>(ifa->ifa_addr);
                const QHostAddress a = addressFromIn6(&sin6->sin6_addr);
                // lo0's fe80::1 is many a router's address as well.
                if (loop && a.isLinkLocal())
                    continue;
                (loop ? m_loopbackAddrs : m_localAddrs).insert(a);
                m_addrIfIndex.insert(a, if_nametoindex(ifa->ifa_name));
            }
        }
        freeifaddrs(ifap);
    }

    // Ephemeral port range (best effort; defaults already set).
    int v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname("net.inet.ip.portrange.first", &v, &len, nullptr, 0) == 0 && v > 0)
        m_ephLow = static_cast<quint16>(v);
    len = sizeof(v);
    if (sysctlbyname("net.inet.ip.portrange.last", &v, &len, nullptr, 0) == 0 && v > 0)
        m_ephHigh = static_cast<quint16>(v);
}

void BsdConnectionWorker::syncCaptures()
{
    m_sinceSync.start();
    ifaddrs *ifap = nullptr;
    if (getifaddrs(&ifap) != 0 || !ifap)
        return;

    QHash<QString, quint32> up;
    for (ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next)
        if (ifa->ifa_name && ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_LINK
            && (ifa->ifa_flags & IFF_UP))
            up.insert(QString::fromUtf8(ifa->ifa_name), if_nametoindex(ifa->ifa_name));
    freeifaddrs(ifap);

    // Gone, down, replaced by another of the same name, or closed after an error.
    for (auto h = m_handles.begin(); h != m_handles.end();) {
        const auto it = up.constFind(h->iface);
        if (h->pcap && it != up.constEnd() && *it == h->ifIndex) {
            up.remove(h->iface);
            ++h;
        } else {
            closeCapture(*h);
            h = m_handles.erase(h);
        }
    }

    for (auto it = up.constBegin(); it != up.constEnd(); ++it) {
        const QString &name = it.key();
        char errbuf[PCAP_ERRBUF_SIZE] = {};
        // Use pcap_create + pcap_activate (not pcap_open_live) so we can set
        // IMMEDIATE MODE: on the BSDs, BPF buffers captured packets and only
        // makes the selectable fd readable once the buffer fills or the read
        // timeout expires. Driving pcap from an event loop via
        // pcap_get_selectable_fd + QSocketNotifier therefore sees NO packets
        // on FreeBSD until a buffer fills (effectively never for light flows).
        // Immediate mode delivers each packet as it arrives, which is what
        // makes the notifier fire. (pcap_open_live cannot request it.)
        pcap_t *p = pcap_create(name.toUtf8().constData(), errbuf);
        if (!p) {
            qCInfo(lcVerbose).noquote()
                << "bsd-capture: create failed for" << name << ":" << errbuf;
            continue;
        }
        pcap_set_snaplen(p, kSnapLen);
        pcap_set_promisc(p, 0);
        pcap_set_timeout(p, kCaptureTimeout);
        pcap_set_immediate_mode(p, 1);
        // The kernel reduces this to its limit (net.bpf.maxbufsize).
        pcap_set_buffer_size(p, kBufferBytes);
        if (const int rc = pcap_activate(p); rc < 0) {
            qCInfo(lcVerbose).noquote()
                << "bsd-capture: skip" << name << ":" << pcap_geterr(p);
            pcap_close(p);
            continue;
        }
        pcap_setnonblock(p, 1, errbuf);
        const auto link = linkTypeOf(pcap_datalink(p));
        if (!link) {
            pcap_close(p);
            continue;
        }
        const int fd = pcap_get_selectable_fd(p);
        if (fd < 0) {
            qCInfo(lcVerbose).noquote()
                << "bsd-capture: no selectable fd on" << name;
            pcap_close(p);
            continue;
        }
        CaptureHandle h;
        h.pcap     = p;
        h.fd       = fd;
        h.link     = *link;
        h.iface    = name;
        h.ifIndex  = it.value();
        h.notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        connect(h.notifier, &QSocketNotifier::activated,
                this, &BsdConnectionWorker::onReadable);
        m_handles.append(h);
    }
}

void BsdConnectionWorker::closeCapture(CaptureHandle &h)
{
    if (h.notifier) {
        // Not deleted here: this may be running from its own signal.
        h.notifier->setEnabled(false);
        h.notifier->deleteLater();
        h.notifier = nullptr;
    }
    if (h.pcap) {
        pcap_close(h.pcap);
        h.pcap = nullptr;
    }
    h.fd = -1;
}

void BsdConnectionWorker::start()
{
    refreshLocalState();
    syncCaptures();

    if (m_handles.isEmpty() && !m_warned) {
        m_warned = true;
        emit permissionDenied(QStringLiteral("no read access to /dev/bpf*"));
        emit connectionsUpdated({}, qiftop::backend::monotonicMs());
        return;
    }

    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, &BsdConnectionWorker::emitSnapshot);
    m_newFlowTimer = new QTimer(this);
    m_newFlowTimer->setSingleShot(true);
    m_newFlowTimer->setTimerType(Qt::PreciseTimer);
    connect(m_newFlowTimer, &QTimer::timeout, this, &BsdConnectionWorker::resolveNewFlows);
    if (m_intervalMs <= 0) return;
    m_timer->start(m_intervalMs);
    emitSnapshot();
}

void BsdConnectionWorker::stop()
{
    if (m_timer) {
        m_timer->stop();
        m_timer = nullptr;
        m_newFlowTimer->stop();
        m_newFlowTimer = nullptr;
    }
    for (CaptureHandle &h : m_handles)
        closeCapture(h);
    m_handles.clear();
    m_flows.clear();
    m_newFlows.clear();
}

void BsdConnectionWorker::setPollIntervalMs(int ms)
{
    if (!m_timer) return;
    if (ms <= 0) {
        if (m_timer->isActive()) m_timer->stop();
    } else {
        m_timer->setInterval(ms);
        if (!m_timer->isActive()) m_timer->start();
    }
}

void BsdConnectionWorker::onReadable(int fd)
{
    CaptureHandle *target = nullptr;
    for (CaptureHandle &h : m_handles) {
        if (h.pcap && h.fd == fd) {
            target = &h;
            break;
        }
    }
    if (!target)
        return;

    struct Batch {
        BsdConnectionWorker *worker;
        const CaptureHandle *handle;
        qint64               nowMs;
    };
    struct Trampoline {
        static void cb(u_char *user, const struct pcap_pkthdr *hdr,
                       const u_char *bytes)
        {
            const auto *ctx = reinterpret_cast<const Batch *>(user);
            ctx->worker->handlePacket(*ctx->handle,
                                      reinterpret_cast<const quint8 *>(bytes),
                                      hdr->caplen, hdr->len, ctx->nowMs);
        }
    };
    Batch ctx{this, target, qiftop::backend::monotonicMs()};
    if (pcap_dispatch(target->pcap, -1, &Trampoline::cb,
                      reinterpret_cast<u_char *>(&ctx)) < 0) {
        // Interface gone or down. Left open, the fd stays readable and this
        // would run in a loop; syncCaptures() reopens what comes back.
        qCInfo(lcVerbose).noquote() << "bsd-capture: closing" << target->iface << ":"
                                    << pcap_geterr(target->pcap);
        closeCapture(*target);
    }
    resolveNewFlows();
}

// Rates are too low while the kernel discards packets we don't fetch in time.
void BsdConnectionWorker::checkDrops()
{
    quint32 lost = 0;
    for (CaptureHandle &h : m_handles) {
        pcap_stat st{};
        if (h.pcap && pcap_stats(h.pcap, &st) == 0)
            lost += st.ps_drop - std::exchange(h.dropped, st.ps_drop);
    }
    if (lost == 0 || (m_sinceDropWarning.isValid() && m_sinceDropWarning.elapsed() < 60'000))
        return;
    m_sinceDropWarning.start();
    qWarning("bsd-capture: too busy, %u packets were not counted; rates are too low. "
             "A larger capture buffer helps (sysctl net.bpf.maxbufsize).", lost);
}

void BsdConnectionWorker::refreshOwners()
{
    QElapsedTimer cost;
    cost.start();
    m_resolver.refresh();
    m_refreshCostUs = cost.nsecsElapsed() / 1000;
    m_sinceRefresh.start();
}

void BsdConnectionWorker::resolveNewFlows()
{
    if (m_newFlows.isEmpty())
        return;
    if (!m_timer || !m_timer->isActive()) { // paused: stay idle
        m_newFlows.clear();
        return;
    }
    const qint64 gapMs = std::max(kMinRefreshGapMs,
                                  kRefreshGapPerCost * m_refreshCostUs / 1000);
    if (m_sinceRefresh.isValid() && m_sinceRefresh.elapsed() < gapMs) {
        if (!m_newFlowTimer->isActive())
            m_newFlowTimer->start(static_cast<int>(gapMs - m_sinceRefresh.elapsed()));
        return;
    }
    refreshOwners();
    for (const FlowKey &key : std::as_const(m_newFlows)) {
        if (auto it = m_flows.find(key); it != m_flows.end()) {
            --it->eagerLookupsLeft;
            it->owner.update(m_resolver.lookup(it->proto, it->local, it->remote));
        }
    }
    m_newFlows.clear();
}

void BsdConnectionWorker::handlePacket(const CaptureHandle &h, const quint8 *data,
                                       quint32 caplen, quint32 wireLen, qint64 nowMs)
{
    const auto packet = m_parser.parse(h.link, data, caplen);
    if (!packet)
        return;
    const Endpoint &src = packet->src;
    const Endpoint &dst = packet->dst;
    const L4Proto proto = packet->proto;
    const bool pureSyn  = packet->pureSyn;

    // --- orient: which side is "this host", and is this tx or rx? ---
    const auto isLocal = [&](const QHostAddress &a) {
        return m_localAddrs.contains(a) || m_loopbackAddrs.contains(a);
    };
    const bool ls = isLocal(src.address);
    const bool ld = isLocal(dst.address);

    Endpoint local, remote;
    bool isTx;
    if (ls && !ld) {            // outbound
        local = src; remote = dst; isTx = true;
    } else if (ld && !ls) {     // inbound
        local = dst; remote = src; isTx = false;
    } else {                    // both-local or forwarded: deterministic order
        if (endpointGreater(src, dst)) { local = src; remote = dst; isTx = true; }
        else                           { local = dst; remote = src; isTx = false; }
    }

    const FlowKey key = flowKeyExact(proto, local, remote);
    auto it = m_flows.find(key);
    if (it == m_flows.end()) {
        // Bounded cache: at the cap, stop tracking NEW flows (existing ones
        // keep accumulating so their rates stay correct) rather than clearing
        // the table, which would glitch every active flow's rate. The TTL
        // prune drains the table back down as flows go idle.
        if (m_flows.size() >= kMaxFlows) {
            if (!m_flowCapWarned) {
                m_flowCapWarned = true;
                qCWarning(lcVerbose) << "bsd-capture: flow table hit cap"
                                     << kMaxFlows << "- dropping new flows";
            }
            return;
        }
        FlowAcc acc;
        acc.local = local; acc.remote = remote; acc.proto = proto;
        it = m_flows.insert(key, acc);
    }
    FlowAcc &acc = it.value();
    const bool owns = m_addrIfIndex.value(local.address) == h.ifIndex;
    CaptureChoice &capture = isTx ? acc.txCapture : acc.rxCapture;
    const bool counts = capture.accept(h.ifIndex, owns, nowMs);
    if (acc.ifIndex == 0 || (owns && acc.ifIndex != h.ifIndex)) {
        acc.iface   = h.iface;
        acc.ifIndex = h.ifIndex;
    }
    if (!counts)
        return;
    if (isTx) { acc.txBytes += wireLen; ++acc.txPackets; }
    else      { acc.rxBytes += wireLen; ++acc.rxPackets; }
    const bool resumed = proto == L4Proto::Udp && isTx && ls && acc.lastSeenMs != 0
                      && nowMs - acc.lastSeenMs > kUdpReuseIdleMs;
    acc.lastSeenMs = nowMs;

    if (pureSyn || resumed) {
        acc.owner.reset();
        acc.eagerLookupsLeft = FlowAcc::kEagerLookups;
    }
    // The first packets of a flow each get a chance: an accepted connection has
    // no socket yet when its SYN arrives. Forwarded flows have no owner here.
    if (acc.eagerLookupsLeft > 0 && (ls || ld) && !acc.owner.settled(proto))
        m_newFlows.insert(key);

    // A SYN-without-ACK identifies the initiator: if its source is this host
    // we opened the connection (outbound); otherwise the peer did (inbound).
    // Only meaningful when exactly one end is local.
    if (pureSyn && (ls != ld))
        acc.observedDir = ls ? Direction::Outbound : Direction::Inbound;
}

void BsdConnectionWorker::emitSnapshot()
{
    const qint64 sampleMs = qiftop::backend::monotonicMs();
    refreshLocalState();
    refreshOwners();
    m_newFlows.clear(); // this pass covers them

    if (m_sinceSync.elapsed() >= kSyncMs)
        syncCaptures();
    checkDrops();
    const qint64 now = sampleMs;
    QList<Connection> out;
    out.reserve(m_flows.size());

    for (auto it = m_flows.begin(); it != m_flows.end(); ) {
        FlowAcc &a = it.value();
        if (now - a.lastSeenMs > kFlowTtlMs) {
            it = m_flows.erase(it);
            continue;
        }
        Connection c;
        c.local     = a.local;
        c.remote    = a.remote;
        c.proto     = a.proto;
        c.rxBytes   = a.rxBytes;
        c.txBytes   = a.txBytes;
        c.rxPackets = a.rxPackets;
        c.txPackets = a.txPackets;
        c.iface     = a.iface;
        c.ifIndex   = a.ifIndex;
        // Prefer the handshake-observed direction; fall back to the
        // ephemeral-port heuristic for flows where we never saw a SYN.
        c.direction = (a.observedDir != Direction::Unknown)
            ? a.observedDir
            : qiftop::heuristics::inferDirection(
                  c, m_localAddrs, m_loopbackAddrs, m_ephLow, m_ephHigh);
        a.owner.update(m_resolver.lookup(c.proto, c.local, c.remote));
        c.process   = a.owner.get().process;
        c.container = a.owner.get().container;
        out.append(std::move(c));
        ++it;
    }

    // Reset the cap warning once the table has drained back below the limit,
    // so a future overflow episode warns again.
    if (m_flowCapWarned && m_flows.size() < kMaxFlows)
        m_flowCapWarned = false;

    // Cap the emitted snapshot at the top-N flows by total bytes (matches the
    // Linux agent's snapshot-cap behaviour) so a busy host doesn't ship a
    // huge list to the aggregator/UI every tick.
    if (out.size() > kSnapshotCap) {
        // By pointer: packets are waiting, and moving Connections is slow.
        std::vector<Connection *> order;
        order.reserve(size_t(out.size()));
        for (Connection &c : out)
            order.push_back(&c);
        std::nth_element(order.begin(), order.begin() + kSnapshotCap, order.end(),
                         [](const Connection *a, const Connection *b) {
                             return a->rxBytes + a->txBytes > b->rxBytes + b->txBytes;
                         });
        QList<Connection> top;
        top.reserve(kSnapshotCap);
        for (int i = 0; i < kSnapshotCap; ++i)
            top.append(std::move(*order[size_t(i)]));
        out = std::move(top);
    }

    emit connectionsUpdated(out, sampleMs);
}

} // namespace qiftop::backend::bsd
