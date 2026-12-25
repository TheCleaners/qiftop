// BSD flow → owner logic (BsdFlowOwner.h). Pure, so it runs on every platform.

#include <QTest>

#include "backend/bsd/BsdFlowOwner.h"

using namespace qiftop::backend;
using namespace qiftop::backend::bsd;

namespace {
Endpoint ep(const char *addr, quint16 port)
{
    return {QHostAddress(QString::fromLatin1(addr)), port};
}
Attribution proc(qint32 pid)
{
    Attribution a;
    a.process.pid = pid;
    return a;
}
const Endpoint kPeer = ep("198.51.100.7", 53);
const Endpoint kNone = ep("0.0.0.0", 0);
} // namespace

class TestBsdFlowOwner : public QObject {
    Q_OBJECT

private slots:
    // An unbound sendto() socket is listed under 0.0.0.0, not the flow's address.
    void unconnectedUdpFoundViaWildcard()
    {
        SocketIndex idx;
        idx.add(L4Proto::Udp, ep("0.0.0.0", 50000), kNone, proc(10));
        const auto m = idx.lookup(L4Proto::Udp, ep("192.0.2.1", 50000), kPeer);
        QCOMPARE(m.who.process.pid, 10);
        QVERIFY(!m.exact);
        QVERIFY(!idx.lookup(L4Proto::Tcp, ep("192.0.2.1", 50000), kPeer).valid());
        QVERIFY(!idx.lookup(L4Proto::Udp, ep("2001:db8::1", 50000), kPeer).valid());

        idx.add(L4Proto::Udp, ep("::", 50001), ep("::", 0), proc(11));
        QCOMPARE(idx.lookup(L4Proto::Udp, ep("2001:db8::1", 50001),
                            ep("2001:db8::2", 53)).who.process.pid, 11);
    }

    // IPv4 connections of an IPv6 socket.
    void dualStackSocketsOwnIPv4Flows()
    {
        SocketIndex idx;
        const Endpoint local = ep("192.0.2.1", 443);
        idx.add(L4Proto::Tcp, ep("::", 443), ep("::", 0), proc(1));
        QCOMPARE(idx.lookup(L4Proto::Tcp, local, kPeer).who.process.pid, 1);
        idx.add(L4Proto::Tcp, ep("::ffff:192.0.2.1", 443), ep("::ffff:198.51.100.7", 53), proc(2));
        const auto m = idx.lookup(L4Proto::Tcp, local, kPeer);
        QCOMPARE(m.who.process.pid, 2);
        QVERIFY(m.exact);
        // A real IPv4 socket on the port goes before the "::" one.
        idx.add(L4Proto::Tcp, ep("0.0.0.0", 443), kNone, proc(3));
        QCOMPARE(idx.lookup(L4Proto::Tcp, local, ep("203.0.113.1", 9)).who.process.pid, 3);
    }

    void mostSpecificSocketWins()
    {
        SocketIndex idx;
        const Endpoint local = ep("192.0.2.1", 50000);
        idx.add(L4Proto::Udp, ep("0.0.0.0", 50000), kNone, proc(1));
        idx.add(L4Proto::Udp, local, kNone, proc(2));
        QCOMPARE(idx.lookup(L4Proto::Udp, local, kPeer).who.process.pid, 2);
        idx.add(L4Proto::Udp, local, kPeer, proc(3));
        const auto m = idx.lookup(L4Proto::Udp, local, kPeer);
        QCOMPARE(m.who.process.pid, 3);
        QVERIFY(m.exact);
    }

    // One client's session must not be credited with another's on the same port.
    void connectedSocketOwnsOnlyItsFlow()
    {
        SocketIndex idx;
        const Endpoint ssh = ep("192.0.2.1", 22);
        idx.add(L4Proto::Tcp, ssh, ep("198.51.100.7", 1000), proc(5));
        QVERIFY(!idx.lookup(L4Proto::Tcp, ssh, ep("198.51.100.8", 1000)).valid());
    }

    void sharedPortNamesNobody()
    {
        SocketIndex idx;
        const Endpoint any = ep("0.0.0.0", 5353);
        idx.add(L4Proto::Udp, any, kNone, proc(1));
        idx.add(L4Proto::Udp, any, kNone, proc(1));   // two sockets, one process
        QVERIFY(idx.lookup(L4Proto::Udp, ep("192.0.2.1", 5353), kPeer).valid());
        idx.add(L4Proto::Udp, any, kNone, proc(2));
        QVERIFY(!idx.lookup(L4Proto::Udp, ep("192.0.2.1", 5353), kPeer).valid());
        idx.add(L4Proto::Udp, any, kNone, proc(1));   // stays ambiguous
        QVERIFY(!idx.lookup(L4Proto::Udp, ep("192.0.2.1", 5353), kPeer).valid());
    }

    void ownerSurvivesTheProcess()
    {
        FlowOwner o;
        o.update({proc(7), true});
        o.update({});                    // socket gone
        QCOMPARE(o.get().process.pid, 7);
        o.update({proc(1), false});      // listener on the same port
        QCOMPARE(o.get().process.pid, 7);
        o.reset();                       // 5-tuple reused by a new connection
        QVERIFY(!o.get().process.valid());
    }

    void listenerIsReplacedByTheAcceptedSocket()
    {
        FlowOwner o;
        QVERIFY(!o.settled(L4Proto::Tcp));
        o.update({proc(1), false});
        QVERIFY(!o.settled(L4Proto::Tcp));   // worth another look
        QVERIFY(o.settled(L4Proto::Udp));
        o.update({proc(8), true});
        QCOMPARE(o.get().process.pid, 8);
        QVERIFY(o.settled(L4Proto::Tcp));
    }
};

QTEST_APPLESS_MAIN(TestBsdFlowOwner)
#include "test_bsd_flow_owner.moc"
