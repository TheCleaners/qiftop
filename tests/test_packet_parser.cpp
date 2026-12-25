// Captured frame -> flow ends (backend/bsd/PacketParser.h). Pure, so it runs
// on every platform.

#include <QTest>

#include "backend/bsd/PacketParser.h"

using namespace qiftop::backend::bsd;

namespace {

QByteArray be16(int v) { return QByteArray(1, char(v >> 8)) + char(v); }

QByteArray ipv4(int proto, int id, int flagsAndOffset, const QByteArray &payload)
{
    return QByteArray("\x45\x00", 2) + be16(20 + int(payload.size())) + be16(id)
         + be16(flagsAndOffset) + char(64) + char(proto) + be16(0)
         + QByteArray("\xc0\x00\x02\x01\xc6\x33\x64\x07", 8) + payload; // 192.0.2.1 > 198.51.100.7
}
QByteArray ipv6(int next, const QByteArray &payload)
{
    QByteArray a(16, '\0'), b(16, '\0');
    a[0] = 0x20; a[1] = 0x01; a[15] = 1;
    b[0] = 0x20; b[1] = 0x01; b[15] = 2;
    return QByteArray("\x60\0\0\0", 4) + be16(int(payload.size())) + char(next) + char(64)
         + a + b + payload;
}
QByteArray tcp(int flags) { return be16(40000) + be16(443) + QByteArray(9, '\0') + char(flags) + QByteArray(6, '\0'); }
QByteArray udp() { return be16(40000) + be16(53) + be16(8) + be16(0); }
QByteArray ether(int type) { return QByteArray(12, '\1') + be16(type); }

auto parse(PacketParser &p, LinkType link, const QByteArray &b)
{
    return p.parse(link, reinterpret_cast<const quint8 *>(b.constData()), quint32(b.size()));
}

} // namespace

class TestPacketParser : public QObject {
    Q_OBJECT

private slots:
    void linkLayers()
    {
        PacketParser p;
        const QByteArray ip = ipv4(6, 1, 0x4000, tcp(0x02));
        const QByteArray tag = be16(10);
        for (const auto &[link, frame] : {
                 std::pair{LinkType::Raw, ip},
                 {LinkType::AddressFamily, QByteArray(4, '\2') + ip},
                 {LinkType::Ethernet, ether(0x0800) + ip},
                 {LinkType::Ethernet, ether(0x8100) + tag + be16(0x0800) + ip},
                 {LinkType::Ethernet, ether(0x88a8) + tag + be16(0x8100) + tag + be16(0x0800) + ip}}) {
            const auto r = parse(p, link, frame);
            QVERIFY(r);
            QCOMPARE(r->src.address, QHostAddress(QStringLiteral("192.0.2.1")));
            QCOMPARE(r->dst.port, 443);
            QCOMPARE(r->proto, L4Proto::Tcp);
            QVERIFY(r->pureSyn);
        }
        QVERIFY(!parse(p, LinkType::Ethernet, ether(0x0806) + QByteArray(28, '\0'))); // ARP
        QVERIFY(!parse(p, LinkType::Raw, ipv4(6, 1, 0, tcp(0x12)))->pureSyn);         // SYN+ACK
    }

    // Any cut-off frame is refused or parsed, never read past its end.
    void truncatedFrames()
    {
        PacketParser p;
        for (const QByteArray &full : {ether(0x0800) + ipv4(6, 1, 0, tcp(2)),
                                       ether(0x86DD) + ipv6(0, QByteArray("\x06\0\0\0\0\0\0\0", 8) + tcp(2))}) {
            for (int n = 0; n < full.size(); ++n) {
                // A heap copy of exactly n bytes, so that sanitizers notice.
                std::vector<quint8> cut(full.begin(), full.begin() + n);
                (void)p.parse(LinkType::Ethernet, cut.data(), quint32(n));
            }
            QVERIFY(parse(p, LinkType::Ethernet, full));
        }
    }

    // Later fragments hold data where the ports would be.
    void fragmentsBelongToTheirFlow()
    {
        PacketParser p;
        const QByteArray data(16, '\x55');
        QVERIFY(!parse(p, LinkType::Raw, ipv4(17, 7, 0x0001, data)));     // first part not seen
        QCOMPARE(parse(p, LinkType::Raw, ipv4(17, 7, 0x2000, udp()))->dst.port, 53);
        const auto later = parse(p, LinkType::Raw, ipv4(17, 7, 0x0001, data));
        QVERIFY(later);
        QCOMPARE(later->src.port, 40000);
        QCOMPARE(later->dst.port, 53);
        QVERIFY(!parse(p, LinkType::Raw, ipv4(17, 8, 0x0001, data)));     // another datagram
    }

    void ipv6ExtensionHeaders()
    {
        PacketParser p;
        const QByteArray opts = QByteArray("\x2c\0\0\0\0\0\0\0", 8);      // next: fragment
        const QByteArray frag1 = QByteArray("\x11\0", 2) + be16(1) + QByteArray("\0\0\0\x09", 4);
        const QByteArray frag2 = QByteArray("\x11\0", 2) + be16(8) + QByteArray("\0\0\0\x09", 4);
        const auto first = parse(p, LinkType::Raw, ipv6(0, opts + frag1 + udp()));
        QVERIFY(first);
        QCOMPARE(first->proto, L4Proto::Udp);
        QCOMPARE(first->dst.port, 53);
        const auto later = parse(p, LinkType::Raw, ipv6(44, frag2 + QByteArray(16, '\x55')));
        QVERIFY(later);
        QCOMPARE(later->dst.port, 53);
    }

    void linkLocalLosesTheEmbeddedIndex()
    {
        const quint8 raw[16] = {0xfe, 0x80, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        QCOMPARE(addressFromIn6(raw), QHostAddress(QStringLiteral("fe80::1")));
    }

    void aPacketCountsOnce()
    {
        CaptureChoice c;                       // em0 (1) carries vlan10 (2), which has the address
        QVERIFY(c.accept(1, false, 100));
        QVERIFY(!c.accept(2, true, 100));      // the same packet; vlan10 takes over
        QVERIFY(!c.accept(1, false, 200));
        QVERIFY(c.accept(2, true, 200));
        QCOMPARE(c.ifIndex(), 2u);
        // vlan10 falls silent: whoever still sees the flow counts it.
        QVERIFY(c.accept(1, false, 5000));
        QVERIFY(c.accept(1, false, 5001));
    }

    // Request and reply belong to one flow, with the id on the pinging side.
    void pingId()
    {
        PacketParser p;
        const QByteArray rest = be16(0) + be16(777) + be16(1) + QByteArray(8, '\0');
        const auto request = parse(p, LinkType::Raw, ipv4(1, 1, 0, char(8) + QByteArray(1, '\0') + rest));
        QVERIFY(request);
        QCOMPARE(request->src.port, 777);
        QCOMPARE(request->dst.port, 0);
        const auto reply = parse(p, LinkType::Raw, ipv6(58, char(-127) + QByteArray(1, '\0') + rest));
        QVERIFY(reply);
        QCOMPARE(reply->src.port, 0);
        QCOMPARE(reply->dst.port, 777);
        // The later fragments of a big ping.
        QVERIFY(parse(p, LinkType::Raw, ipv4(1, 9, 0x2000, char(8) + QByteArray(1, '\0') + rest)));
        QCOMPARE(parse(p, LinkType::Raw, ipv4(1, 9, 0x0001, QByteArray(16, '\x55')))->src.port, 777);
        // "Unreachable" quotes a packet; its bytes are no id.
        QCOMPARE(parse(p, LinkType::Raw, ipv4(1, 2, 0, char(3) + QByteArray(1, '\0') + rest))->src.port, 0);
    }

    void otherProtocols()
    {
        PacketParser p;
        const auto sctp = parse(p, LinkType::Raw, ipv4(132, 1, 0, udp()));
        QCOMPARE(sctp->proto, L4Proto::Sctp);
        QCOMPARE(sctp->dst.port, 53);
        const auto gre = parse(p, LinkType::Raw, ipv4(47, 1, 0, udp()));
        QCOMPARE(gre->proto, L4Proto::Gre);
        QCOMPARE(gre->dst.port, 0);
    }
};

QTEST_APPLESS_MAIN(TestPacketParser)
#include "test_packet_parser.moc"
