// Unit tests for ConnectionAggregator — the plain-QObject flow-table
// aggregator (rate smoothing, UDP peer aggregation, direction, stale
// retention) extracted from ConnectionModel into libqiftop. No
// QAbstractItemModel, no Widgets.

#include <QSignalSpy>
#include <QTest>

#include "aggregate/ConnectionAggregator.h"
#include "backend/Connection.h"

using qiftop::aggregate::ConnectionAggregator;

namespace {

Connection makeFlow(L4Proto p, const char *l, quint16 lp,
                    const char *r, quint16 rp,
                    quint64 rx, quint64 tx,
                    Direction dir = Direction::Outbound)
{
    Connection c;
    c.proto          = p;
    c.local.address  = QHostAddress(QString::fromLatin1(l));
    c.local.port     = lp;
    c.remote.address = QHostAddress(QString::fromLatin1(r));
    c.remote.port    = rp;
    c.rxBytes        = rx;
    c.txBytes        = tx;
    c.direction      = dir;
    return c;
}

} // namespace

class TestConnectionAggregator : public QObject {
    Q_OBJECT

private slots:
    void firstSnapshotInsertsRowsZeroRate()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        QSignalSpy insSpy(&agg, &ConnectionAggregator::rowsInserted);

        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 1000, 500)});

        QCOMPARE(agg.rowCount(), 1);
        QCOMPARE(insSpy.count(), 1);
        QCOMPARE(agg.rowAt(0).rxRate, 0.0);   // no previous sample
        QCOMPARE(agg.rowAt(0).txRate, 0.0);
    }

    void secondSnapshotComputesRawRate()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        // smoothing off => display rate == raw rate immediately.
        agg.setRateSmoothingMs(0);
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 1000, 500)});

        QSignalSpy updSpy(&agg, &ConnectionAggregator::rowsUpdated);
        QTest::qWait(50);
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 9000, 4500)});

        QCOMPARE(agg.rowCount(), 1);
        QVERIFY(updSpy.count() >= 1);
        QVERIFY(agg.rowAt(0).rxRate > 0.0);
        // rx delta (8000) == 2 * tx delta (4000).
        QVERIFY(qFuzzyCompare(agg.rowAt(0).rxRate, 2.0 * agg.rowAt(0).txRate));
    }

    void attributionPatchUpdatesAttributionNotRates()
    {
        ConnectionAggregator agg;
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 1000, 500)});
        QTest::qWait(5);
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 9000, 4500)});

        const double rxBefore = agg.rowAt(0).rxRate;
        QVERIFY(rxBefore > 0.0);
        QCOMPARE(agg.rowAt(0).current.process.pid, qint32(0)); // unattributed

        // A deep-pass refinement for the same flow key, carrying a resolved
        // process. applyAttributionPatch updates attribution only.
        Connection patch = makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 0, 0);
        patch.process.pid  = 4242;
        patch.process.comm = QStringLiteral("curl");
        patch.reason       = AttributionReason::Resolved;

        QSignalSpy spy(&agg, &ConnectionAggregator::rowsUpdated);
        agg.applyAttributionPatch({patch, patch});

        QCOMPARE(agg.rowAt(0).current.process.pid, qint32(4242));
        QCOMPARE(agg.rowAt(0).current.process.comm, QStringLiteral("curl"));
        QCOMPARE(agg.rowAt(0).current.reason, AttributionReason::Resolved);
        // Rates/bytes are NOT disturbed by the patch.
        QCOMPARE(agg.rowAt(0).rxRate, rxBefore);
        QCOMPARE(spy.count(), 1);

        // A patch for a flow not in the table is a silent no-op (no repaint).
        Connection unknown = makeFlow(L4Proto::Tcp, "10.0.0.9", 6000, "2.2.2.2", 80, 0, 0);
        unknown.process.pid = 99;
        agg.applyAttributionPatch({unknown});
        QCOMPARE(spy.count(), 1);
    }

    // Backends that don't ship `reason` (in-process conntrack, older agents)
    // leave it at the wire default, Resolved, even with pid 0. The aggregator
    // derives it locally (same heuristic as the agent) so "(forwarded)"
    // grouping and the reason label work on every transport; a reason the
    // backend DID set, and a resolved pid, are left alone.
    void derivesReasonWhenBackendLeftItUnset()
    {
        auto mk = [](const char *l, quint16 lp, const char *r, quint16 rp) {
            Connection c = makeFlow(L4Proto::Tcp, l, lp, r, rp, 100, 100);
            c.reason = AttributionReason::Resolved; // backend didn't set it
            return c;
        };
        Connection fwd     = mk("10.42.0.51", 40000, "1.1.1.1", 443);   // routed
        Connection husk    = mk("192.168.1.5", 40001, "1.1.1.1", 443);  // ours, no pid
        Connection orphan  = mk("192.168.1.5", 40002, "1.1.1.1", 443);
        orphan.tcpState    = TcpState::TimeWait;
        Connection owned   = mk("192.168.1.5", 40003, "1.1.1.1", 443);
        owned.process.pid  = 42;
        Connection wireSet = mk("10.42.0.52", 40004, "1.1.1.1", 443);   // looks routed…
        wireSet.reason     = AttributionReason::NoLocalSocket;          // …but the agent said otherwise

        const auto reasonOf = [](const ConnectionAggregator &agg, quint16 lport) {
            for (int i = 0; i < agg.rowCount(); ++i)
                if (agg.rowAt(i).current.local.port == lport)
                    return agg.rowAt(i).current.reason;
            return AttributionReason::Resolved;
        };

        // Host addresses unknown yet: nothing is derived (everything would
        // otherwise look forwarded).
        {
            ConnectionAggregator agg;
            agg.setUdpAggregateByPeer(false);
            agg.updateConnections({fwd, husk});
            QCOMPARE(reasonOf(agg, 40000), AttributionReason::Resolved);
            QCOMPARE(reasonOf(agg, 40001), AttributionReason::Resolved);
        }

        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        agg.setLocalAddresses({QHostAddress(QStringLiteral("192.168.1.5"))});
        agg.updateConnections({fwd, husk, orphan, owned, wireSet});
        QCOMPARE(reasonOf(agg, 40000), AttributionReason::Forwarded);
        QCOMPARE(reasonOf(agg, 40001), AttributionReason::NoLocalSocket);
        QCOMPARE(reasonOf(agg, 40002), AttributionReason::Orphaned);
        QCOMPARE(reasonOf(agg, 40003), AttributionReason::Resolved);
        QCOMPARE(reasonOf(agg, 40004), AttributionReason::NoLocalSocket);
    }

    void disappearingFlowGoesStaleThenPruned()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        agg.setStaleRetentionMs(0);     // prune as soon as stale
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 1000, 500)});
        QCOMPARE(agg.rowCount(), 1);

        QSignalSpy remSpy(&agg, &ConnectionAggregator::rowsRemoved);
        // Let time elapse so lastSeenMs is in the past, then deliver an empty
        // snapshot: the row is marked stale AND (retention 0, now > lastSeen)
        // pruned on the same tick.
        QTest::qWait(5);
        agg.updateConnections({});
        QCOMPARE(agg.rowCount(), 0);
        QCOMPARE(remSpy.count(), 1);
    }

    void udpAggregationCollapsesEphemeralPorts()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(true);
        // Two outbound UDP flows to the same peer from different ephemeral
        // local ports collapse into ONE aggregated row (local port -> "*").
        agg.updateConnections({
            makeFlow(L4Proto::Udp, "10.0.0.1", 40001, "8.8.8.8", 53, 100, 50, Direction::Outbound),
            makeFlow(L4Proto::Udp, "10.0.0.1", 40002, "8.8.8.8", 53, 200, 75, Direction::Outbound),
        });
        QCOMPARE(agg.rowCount(), 1);
        const Connection &c = agg.rowAt(0).current;
        QCOMPARE(c.local.port, quint16(0));            // masked ("*")
        QCOMPARE(c.remote.port, quint16(53));
        // Aggregate counters are the sum of the members.
        QCOMPARE(c.rxBytes, quint64(300));
        QCOMPARE(c.txBytes, quint64(125));
    }

    void udpAggregationDisabledKeepsSeparateRows()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        agg.updateConnections({
            makeFlow(L4Proto::Udp, "10.0.0.1", 40001, "8.8.8.8", 53, 100, 50, Direction::Outbound),
            makeFlow(L4Proto::Udp, "10.0.0.1", 40002, "8.8.8.8", 53, 200, 75, Direction::Outbound),
        });
        QCOMPARE(agg.rowCount(), 2);
    }

    void copyHelpersRenderEndpoints()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        agg.updateConnections({makeFlow(L4Proto::Tcp, "10.0.0.1", 5000, "1.1.1.1", 443, 1, 1)});
        // No DNS => numeric. Source = local (outbound), dest = remote.
        QCOMPARE(agg.copyTextForEndpoint(0, ConnectionAggregator::FlowEnd::Source),
                 QStringLiteral("10.0.0.1:5000"));
        QCOMPARE(agg.copyTextForEndpoint(0, ConnectionAggregator::FlowEnd::Destination),
                 QStringLiteral("1.1.1.1:443"));
        QCOMPARE(agg.peerAddressText(0), QStringLiteral("1.1.1.1"));

        // Someone connected to us: the peer is still the other machine.
        auto in = makeFlow(L4Proto::Tcp, "10.0.0.1", 22, "10.0.0.7", 50000, 1, 1);
        in.direction = Direction::Inbound;
        ConnectionAggregator agg2;
        agg2.updateConnections({in});
        QCOMPARE(agg2.peerAddressText(0), QStringLiteral("10.0.0.7"));
    }

    // Two pings to one host are two rows, told apart by their echo id.
    void concurrentPings()
    {
        ConnectionAggregator agg;
        auto a = makeFlow(L4Proto::Icmp, "10.0.0.1", 7, "1.1.1.1", 0, 1, 1);
        auto b = makeFlow(L4Proto::Icmp, "10.0.0.1", 8, "1.1.1.1", 0, 1, 1);
        agg.updateConnections({a, b});
        QCOMPARE(agg.rowCount(), 2);
        QCOMPARE(agg.endpointText(a.local, a.proto), QStringLiteral("10.0.0.1 (id 7)"));
        QCOMPARE(agg.endpointText(a.remote, a.proto), QStringLiteral("1.1.1.1"));
        QCOMPARE(agg.endpointText(a.remote, L4Proto::Gre), QStringLiteral("1.1.1.1"));
        QCOMPARE(agg.endpointText(a.remote), QStringLiteral("1.1.1.1:*"));
    }

    // A peer that keeps starting new pings is one row whose bytes never drop
    // when an old ping leaves the table.
    void incomingPingsAreOneRowPerPeer()
    {
        ConnectionAggregator agg;
        const auto ping = [](quint16 id, quint64 rx) {
            auto c = makeFlow(L4Proto::Icmp, "10.0.0.1", 0, "10.0.0.9", id, rx, rx);
            c.direction = Direction::Inbound;
            return c;
        };
        agg.updateConnections({ping(1, 100), ping(2, 100)});
        QCOMPARE(agg.rowCount(), 1);
        QCOMPARE(agg.rowAt(0).current.rxBytes, 200u);
        agg.updateConnections({ping(2, 100), ping(3, 100)});
        QCOMPARE(agg.rowCount(), 1);
        QCOMPARE(agg.rowAt(0).current.rxBytes, 300u);
        QCOMPARE(agg.endpointText(agg.rowAt(0).current.remote, L4Proto::Icmp), QStringLiteral("10.0.0.9"));
    }

    // The aggregator keys rows by Connection::flowKey() (no string
    // formatting) instead of key(). The two MUST define the same identity,
    // including the corners where QHostAddress::operator== disagrees with
    // toString(): IPv6 scope ids and the special QHostAddress::Any.
    void flowKeyMatchesStringKey()
    {
        const QList<QHostAddress> addrs = {
            QHostAddress(), QHostAddress(QStringLiteral("1.2.3.4")),
            QHostAddress(QStringLiteral("::ffff:1.2.3.4")),
            QHostAddress(QStringLiteral("fe80::1")),
            QHostAddress(QStringLiteral("fe80::1%eth0")),
            QHostAddress(QStringLiteral("fe80::1%2")),
            QHostAddress(QStringLiteral("::")), QHostAddress(QStringLiteral("0.0.0.0")),
            QHostAddress(QHostAddress::Any), QHostAddress(QHostAddress::AnyIPv4),
            QHostAddress(QHostAddress::AnyIPv6), QHostAddress(QStringLiteral("garbage")),
        };
        QList<Connection> flows;
        for (const QHostAddress &l : addrs) {
            for (const QHostAddress &r : {addrs[1], addrs[4], addrs[8]}) {
                for (quint16 lp : {quint16(0), quint16(53)}) {
                    for (L4Proto p : {L4Proto::Tcp, L4Proto::Udp}) {
                        for (Direction d : {Direction::Outbound, Direction::Inbound}) {
                            Connection c;
                            c.proto = p; c.direction = d;
                            c.local  = {l, lp};
                            c.remote = {r, 443};
                            flows.append(c);
                            Connection swapped = c;      // ports/addrs crossed
                            swapped.local  = {r, lp};
                            swapped.remote = {l, 443};
                            flows.append(swapped);
                        }
                    }
                }
            }
        }
        int equalPairs = 0;
        for (const Connection &a : std::as_const(flows)) {
            for (const Connection &b : std::as_const(flows)) {
                const bool sameString = a.key() == b.key();
                const bool sameFlow   = a.flowKey() == b.flowKey();
                if (sameString != sameFlow)
                    QFAIL(qPrintable(QStringLiteral("identity mismatch: %1 vs %2 (string=%3 flowKey=%4)")
                                         .arg(a.key(), b.key()).arg(sameString).arg(sameFlow)));
                if (sameFlow) {
                    QCOMPARE(qHash(a.flowKey()), qHash(b.flowKey()));
                    ++equalPairs;
                }
            }
        }
        QVERIFY(equalPairs > flows.size()); // non-trivial equalities were exercised
    }

    // Rates come from the sampling times, not from when snapshots arrive, and
    // an agent's cached reply of unknown age is never a baseline.
    void ratesUseSampleTimes()
    {
        using qiftop::backend::kUnknownAge;
        const auto flow = [](quint64 rx) {
            return QList<Connection>{makeFlow(L4Proto::Tcp, "10.0.0.1", 40000,
                                              "1.1.1.1", 443, rx, 0)};
        };
        ConnectionAggregator agg;
        agg.updateConnections(flow(1'000), kUnknownAge);
        agg.updateConnections(flow(900'000'000), 5'000);   // hours of traffic
        QCOMPARE(agg.rowAt(0).rxRaw, 0.0);
        agg.updateConnections(flow(900'004'000), 7'000);   // 4000 B in 2 s
        QCOMPARE(agg.rowAt(0).rxRaw, 2000.0);
        agg.updateConnections(flow(900'008'000), 100);     // agent restarted
        QCOMPARE(agg.rowAt(0).rxRaw, 0.0);
        agg.updateConnections(flow(900'009'000), 1'100);
        QCOMPARE(agg.rowAt(0).rxRaw, 1000.0);
    }

    // DNS lookups and short downloads are over before a second snapshot lists
    // them; what they moved still counts.
    void newFlowsCountFromZero()
    {
        const auto tcp = [](quint16 port, quint64 rx, Direction d = Direction::Outbound) {
            Connection c = makeFlow(L4Proto::Tcp, "10.0.0.1", port, "1.1.1.1", 443, rx, 0);
            c.direction = d;
            return c;
        };
        const auto rateOf = [](const ConnectionAggregator &agg, quint16 port) {
            for (const auto &r : agg.rows())
                if (r.current.local.port == port && !r.stale) return r.rxRaw;
            return -1.0;
        };
        ConnectionAggregator agg;
        agg.updateConnections({tcp(1, 1'000)}, 1'000);
        QCOMPARE(rateOf(agg, 1), 0.0);                      // of unknown age
        agg.updateConnections({tcp(1, 1'000), tcp(2, 6'000)}, 3'000);
        QCOMPARE(rateOf(agg, 2), 3'000.0);
        QCOMPARE(agg.rowAt(1).rxRate, 3'000.0);

        // Missing from one snapshot and back: only what came on top.
        agg.updateConnections({tcp(1, 1'000)}, 4'000);
        agg.updateConnections({tcp(1, 1'000), tcp(2, 6'500)}, 5'000);
        QCOMPARE(rateOf(agg, 2), 500.0);
        // A new connection from the same port.
        agg.updateConnections({tcp(1, 1'000)}, 6'000);
        agg.updateConnections({tcp(1, 1'000), tcp(2, 700)}, 7'000);
        QCOMPARE(rateOf(agg, 2), 700.0);

        // The same flow, its direction now known.
        agg.updateConnections({tcp(1, 1'400, Direction::Inbound)}, 8'000);
        QCOMPARE(rateOf(agg, 1), 400.0);

        // Connections couldn't be read before: these may be old.
        agg.updateConnections({}, 9'000);
        agg.updateConnections({tcp(3, 9'000'000)}, 10'000);
        QCOMPARE(rateOf(agg, 3), 0.0);
        agg.updateConnections({tcp(3, 9'000'100)}, 11'000);
        QCOMPARE(rateOf(agg, 3), 100.0);
    }

    // Beyond the cap a "new" flow may only have become big enough to be listed.
    void flowEnteringAFullListHasNoRateYet()
    {
        QList<Connection> full;
        for (int i = 0; i < 4096; ++i)
            full << makeFlow(L4Proto::Tcp, "10.0.0.1", quint16(1000 + i), "1.1.1.1", 443, 10, 0);
        ConnectionAggregator agg;
        agg.updateConnections(full, 1'000);
        full[0] = makeFlow(L4Proto::Tcp, "10.0.0.1", 9, "1.1.1.1", 443, 5'000'000, 0);
        agg.updateConnections(full, 2'000);
        for (const auto &r : agg.rows())
            QCOMPARE(r.rxRaw, 0.0);
    }

    // A combined row that expired and returns doesn't bring its old total along.
    void returningPeerHasNoSpike()
    {
        const auto ping = [](quint16 id, quint64 rx) {
            Connection c = makeFlow(L4Proto::Icmp, "10.0.0.1", 0, "10.0.0.9", id, rx, rx);
            c.direction = Direction::Inbound;
            return c;
        };
        const Connection other = makeFlow(L4Proto::Tcp, "10.0.0.1", 1, "1.1.1.1", 443, 5, 5);
        ConnectionAggregator agg;
        agg.setStaleRetentionMs(0);
        qint64 t = 1'000;
        agg.updateConnections({other}, t);
        for (quint16 id = 1; id < 6; ++id) {
            agg.updateConnections({other, ping(id, 1'000)}, t += 1'000);
            QCOMPARE(agg.rowCount(), 2);
            QCOMPARE(agg.rowAt(1).rxRaw, 1'000.0);
            QTest::qWait(5);
            agg.updateConnections({other}, t += 1'000);
            QTest::qWait(5);
            agg.updateConnections({other}, t += 1'000);
            QCOMPARE(agg.rowCount(), 1);
        }
    }

    // After an address moved away, the kernel's flows are read the other way
    // round. None of it is traffic.
    void swappedEndsAreNoTraffic_data()
    {
        QTest::addColumn<L4Proto>("proto");
        QTest::addColumn<bool>("combine");
        QTest::newRow("tcp")          << L4Proto::Tcp << false;
        QTest::newRow("udp")          << L4Proto::Udp << false;
        QTest::newRow("udp combined") << L4Proto::Udp << true;
    }
    void swappedEndsAreNoTraffic()
    {
        QFETCH(const L4Proto, proto);
        QFETCH(const bool, combine);
        Connection a = makeFlow(proto, "10.0.0.1", 443, "10.0.0.9", 50000, 5'000'000, 7'000);
        a.direction = Direction::Inbound;
        Connection b = makeFlow(proto, "10.0.0.9", 50000, "10.0.0.1", 443, 7'100, 5'000'000);
        b.direction = Direction::Outbound;
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(combine);
        agg.updateConnections({a}, 1'000);
        agg.updateConnections({b}, 2'000);
        for (const auto &r : agg.rows()) {
            QCOMPARE(r.rxRaw, r.stale ? 0.0 : 100.0);
            QCOMPARE(r.txRaw, 0.0);
            QCOMPARE(r.current.txBytes, r.stale ? 7'000u : 5'000'000u);
        }
    }

    void oldFlowJoiningACombinedRowHasNoRateYet()
    {
        QList<Connection> full;
        for (int i = 0; i < 4095; ++i)
            full << makeFlow(L4Proto::Tcp, "10.0.0.1", quint16(1000 + i), "1.1.1.1", 443, 10, 0);
        const auto udp = [](quint16 port, quint64 rx) {
            Connection c = makeFlow(L4Proto::Udp, "10.0.0.1", port, "9.9.9.9", 53, rx, 0);
            c.direction = Direction::Outbound;
            return c;
        };
        full << udp(40000, 100);
        ConnectionAggregator agg;
        agg.updateConnections(full, 1'000);
        full.last() = udp(40000, 300);
        full.first() = udp(40001, 5'000'000);
        agg.updateConnections(full, 2'000);
        double sum = 0;
        for (const auto &r : agg.rows()) sum += r.rxRaw;
        QCOMPARE(sum, 200.0);
    }

    static Connection steadyUdp(int second, bool swapped = false)
    {
        const quint64 moved = 100'000u * quint64(second);
        Connection c = swapped
            ? makeFlow(L4Proto::Udp, "10.0.0.9", 51820, "10.0.0.1", 51820, 0, moved)
            : makeFlow(L4Proto::Udp, "10.0.0.1", 51820, "10.0.0.9", 51820, moved, 0);
        c.direction = swapped ? Direction::Inbound : Direction::Outbound;
        return c;
    }
    static double totalRate(const ConnectionAggregator &agg)
    {
        double sum = 0;
        for (const auto &r : agg.rows()) sum += r.rxRaw + r.txRaw;
        return sum;
    }

    // Listed again after being cut off: what it moved meanwhile isn't a spike.
    void memberReturningToAFullListHasNoSpike()
    {
        QList<Connection> full;
        for (int i = 0; i < 4095; ++i)
            full << makeFlow(L4Proto::Tcp, "10.0.0.1", quint16(1000 + i), "1.1.1.1", 443, 10, 0);
        Connection sibling = makeFlow(L4Proto::Udp, "10.0.0.1", 7, "10.0.0.9", 51820, 10, 0);
        sibling.direction = Direction::Outbound;
        full << sibling;
        auto with = full;
        ConnectionAggregator agg;
        with[0] = steadyUdp(1);
        agg.updateConnections(with, 1'000);
        for (int s = 2; s < 20; ++s)
            agg.updateConnections(full, s * 1'000);
        with[0] = steadyUdp(20);
        agg.updateConnections(with, 20'000);
        QCOMPARE(totalRate(agg), 0.0);          // unknown
        with[0] = steadyUdp(21);
        agg.updateConnections(with, 21'000);
        QCOMPARE(totalRate(agg), 100'000.0);
    }

    // Its ends are read one way, the other, and the first again.
    void steadyFlowStaysSteadyWhenReKeyed_data()
    {
        QTest::addColumn<bool>("combine");
        QTest::newRow("separate") << false;
        QTest::newRow("combined") << true;
    }
    void steadyFlowStaysSteadyWhenReKeyed()
    {
        QFETCH(const bool, combine);
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(combine);
        agg.updateConnections({steadyUdp(1)}, 1'000);
        for (int s = 2; s < 60; ++s) {
            const bool swapped = (s / 10) % 2 == 1;
            if (s % 20 == 0)    // the address change behind it is noticed, or not
                agg.setLocalAddresses({QHostAddress(quint32(s))});
            agg.updateConnections({steadyUdp(s, swapped)}, s * 1'000);
            QCOMPARE(totalRate(agg), 100'000.0);
        }
    }

    // Also when closed rows aren't kept.
    void leavingACombinedRowIsNoTraffic()
    {
        ConnectionAggregator agg;
        agg.setStaleRetentionMsUdp(0);
        agg.updateConnections({steadyUdp(1000)}, 1'000);
        QTest::qWait(5);
        Connection c = steadyUdp(1001);
        c.direction = Direction::Unknown;
        // Not a direction the aggregator would fill in by itself.
        c.local.port = c.remote.port = 51820;
        agg.updateConnections({c}, 2'000);
        QCOMPARE(totalRate(agg), 100'000.0);
    }

    void combiningAgainHidesNoTraffic()
    {
        const Connection other = makeFlow(L4Proto::Tcp, "10.0.0.1", 1, "1.1.1.1", 443, 0, 0);
        ConnectionAggregator agg;
        agg.updateConnections({other, steadyUdp(9)}, 1'000);
        agg.updateConnections({other}, 2'000);
        agg.setUdpAggregateByPeer(false);
        agg.updateConnections({other}, 3'000);
        agg.setUdpAggregateByPeer(true);
        agg.updateConnections({other}, 4'000);
        Connection fresh = steadyUdp(10);
        fresh.local.port = 5;
        agg.updateConnections({other, fresh}, 5'000);
        QCOMPARE(totalRate(agg), 1'000'000.0);
    }

    // Many members come and go; every byte counts exactly once.
    void combinedChurnMatchesTheTruth()
    {
        ConnectionAggregator agg;
        agg.setStaleRetentionMsUdp(0);
        const Connection other = makeFlow(L4Proto::Tcp, "10.0.0.1", 1, "1.1.1.1", 443, 0, 0);
        agg.updateConnections({other}, 1'000);
        quint32 x = 1;
        for (int tick = 1; tick < 1500; ++tick) {
            QList<Connection> flows{other};
            quint64 moved = 0;
            for (int n = 0; n < 40; ++n) {
                x = x * 1664525u + 1013904223u;
                Connection c = makeFlow(L4Proto::Udp, "10.0.0.1", quint16(tick * 40 + n),
                                        "9.9.9.9", 53, x >> 20, 0);
                c.direction = Direction::Outbound;
                moved += c.rxBytes;
                flows << c;
            }
            agg.updateConnections(flows, 1'000 + tick * 1'000);
            double sum = 0;
            for (const auto &r : agg.rows()) sum += r.rxRaw;
            QCOMPARE(sum, double(moved));
        }
    }

    // The same flows under other keys are not new traffic.
    void combiningUdpIsNoTraffic()
    {
        const QList<Connection> flows{
            makeFlow(L4Proto::Udp, "10.0.0.1", 40000, "9.9.9.9", 53, 50'000, 0)};
        ConnectionAggregator agg;
        agg.updateConnections(flows, 1'000);
        agg.setUdpAggregateByPeer(false);
        agg.updateConnections(flows, 2'000);
        for (const auto &r : agg.rows()) QCOMPARE(r.rxRaw, 0.0);
        agg.setUdpAggregateByPeer(true);
        agg.updateConnections(flows, 3'000);
        for (const auto &r : agg.rows()) QCOMPARE(r.rxRaw, 0.0);
    }

    // End-to-end consequence of the scope-id rule: two link-local flows that
    // differ only by interface scope stay two rows (as they did with key()).
    void scopedLinkLocalFlowsStayDistinct()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(false);
        agg.updateConnections({
            makeFlow(L4Proto::Tcp, "fe80::1%eth0", 5000, "fe80::2%eth0", 22, 1, 1),
            makeFlow(L4Proto::Tcp, "fe80::1%wlan0", 5000, "fe80::2%wlan0", 22, 1, 1),
        }, 0);
        QCOMPARE(agg.rowCount(), 2);
        agg.updateConnections({
            makeFlow(L4Proto::Tcp, "fe80::1%eth0", 5000, "fe80::2%eth0", 22, 101, 1),
            makeFlow(L4Proto::Tcp, "fe80::1%wlan0", 5000, "fe80::2%wlan0", 22, 1, 1),
        }, 1000);
        QCOMPARE(agg.rowCount(), 2);
        int moving = 0;
        for (int i = 0; i < agg.rowCount(); ++i)
            moving += agg.rowAt(i).rxRaw > 0.0 ? 1 : 0;
        QCOMPARE(moving, 1); // rates were not cross-wired between the twins
    }

    // Conntrack zones can list one tuple twice.
    void duplicateTuplesCountOnce()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(true);
        const auto quiet = makeFlow(L4Proto::Udp, "10.0.0.1", 40001, "8.8.8.8", 53, 10, 5, Direction::Outbound);
        const auto loud  = makeFlow(L4Proto::Udp, "10.0.0.1", 40001, "8.8.8.8", 53, 100, 50, Direction::Outbound);
        for (const auto &order : {QList{quiet, loud}, QList{loud, quiet}}) {
            agg.updateConnections(order);
            QCOMPARE(agg.rowCount(), 1);
            QCOMPARE(agg.rowAt(0).current.rxBytes, 100u);
        }
        ConnectionAggregator tcp;
        auto a = quiet, b = loud;
        a.proto = b.proto = L4Proto::Tcp;
        tcp.updateConnections({b, a});
        QCOMPARE(tcp.rowCount(), 1);
        QCOMPARE(tcp.rowAt(0).current.rxBytes, 100u);
    }

    // The process shown for a combined row doesn't change with the order in
    // which the kernel happens to list its flows.
    void combinedRowNamesAStableProcess()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(true);
        auto a = makeFlow(L4Proto::Udp, "10.0.0.1", 40001, "8.8.8.8", 53, 1, 1, Direction::Outbound);
        auto b = makeFlow(L4Proto::Udp, "10.0.0.1", 40002, "8.8.8.8", 53, 1, 1, Direction::Outbound);
        auto c = makeFlow(L4Proto::Udp, "10.0.0.1", 40003, "8.8.8.8", 53, 1, 1, Direction::Outbound);
        b.process.pid = 11; b.process.comm = QStringLiteral("b");
        c.process.pid = 12; c.process.comm = QStringLiteral("c");
        agg.updateConnections({a, b, c});
        const qint32 pid = agg.rowAt(0).current.process.pid;
        QVERIFY(pid != 0);
        agg.updateConnections({c, b, a});
        QCOMPARE(agg.rowAt(0).current.process.pid, pid);
    }

    void combinedTotalsSurviveChurn()
    {
        ConnectionAggregator agg;
        agg.setUdpAggregateByPeer(true);
        quint64 last = 0;
        for (int tick = 0; tick < 50; ++tick) {
            QList<Connection> flows;
            for (quint16 i = 0; i < 20; ++i)
                flows << makeFlow(L4Proto::Udp, "10.0.0.1", quint16(40000 + tick * 10 + i),
                                  "8.8.8.8", 53, 100, 50, Direction::Outbound);
            agg.updateConnections(flows, 1000 * (tick + 1));
            QCOMPARE(agg.rowCount(), 1);
            const quint64 now = agg.rowAt(0).current.rxBytes;
            QCOMPARE(now - last, tick == 0 ? 2000u : 1000u);  // ten new ones each
            last = now;
        }
    }
};

QTEST_MAIN(TestConnectionAggregator)
#include "test_connection_aggregator.moc"
