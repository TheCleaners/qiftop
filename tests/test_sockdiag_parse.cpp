// Sanity tests for the /proc/<pid>/fd/<n> readlink parser. This is the
// only piece of SockDiagResolver's logic that's testable without a live
// netlink dump + /proc walk. The kernel's link format hasn't changed in
// decades but pinning it down catches accidental refactor breakage.

#include <QTest>

#include "backend/linux/SockDiagParse.h"
#include "backend/linux/SockDiagDump.h"

#include <cerrno>
#include <cstring>

#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>

namespace {

// Append one netlink message with the given type and payload to buf,
// letting the caller lie about nlmsg_len (for truncation tests).
void appendNlMsg(QByteArray &buf, quint16 type,
                 const void *payload, quint32 payloadLen,
                 int lieAboutLen = -1)
{
    nlmsghdr nh{};
    nh.nlmsg_len  = (lieAboutLen >= 0) ? quint32(lieAboutLen)
                                       : quint32(NLMSG_LENGTH(payloadLen));
    nh.nlmsg_type = type;
    const int start = buf.size();
    buf.append(reinterpret_cast<const char*>(&nh), sizeof(nh));
    if (payload && payloadLen)
        buf.append(reinterpret_cast<const char*>(payload), payloadLen);
    // NLMSG_ALIGN padding so a following message parses correctly.
    while ((buf.size() - start) % NLMSG_ALIGNTO != 0) buf.append('\0');
}

QByteArray makeDiagMsg(quint32 inode,
                       quint32 srcBe, quint16 sportHost,
                       quint32 dstBe, quint16 dportHost)
{
    inet_diag_msg m{};
    m.idiag_family   = AF_INET;
    m.idiag_inode    = inode;
    m.id.idiag_src[0] = srcBe;
    m.id.idiag_dst[0] = dstBe;
    m.id.idiag_sport  = qToBigEndian(sportHost);
    m.id.idiag_dport  = qToBigEndian(dportHost);
    QByteArray buf;
    appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &m, sizeof(m));
    return buf;
}

} // namespace

class TestSockDiagParse : public QObject {
    Q_OBJECT
private slots:
    void parsesValidSocketLink()
    {
        QCOMPARE(qiftop::backend::sockdiag::parseSocketLink(u"socket:[123456]"),
                 std::optional<quint64>(123456));
        QCOMPARE(qiftop::backend::sockdiag::parseSocketLink(u"socket:[0]"),
                 std::optional<quint64>(0));
        QCOMPARE(qiftop::backend::sockdiag::parseSocketLink(u"socket:[18446744073709551610]"),
                 std::optional<quint64>(18446744073709551610ULL));
    }

    void rejectsNonSocketLinks()
    {
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"pipe:[42]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"anon_inode:[eventfd]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"/etc/passwd").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"").has_value());
    }

    void rejectsMalformed()
    {
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:[]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:[abc]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:[123").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:123]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:[-1]").has_value());
        QVERIFY(!qiftop::backend::sockdiag::parseSocketLink(u"socket:[12 34]").has_value());
    }

    // The allocation-free fd-walk parser must agree with the QString one on
    // every case above (and on overflow).
    void socketLinkBytesMatchesStringParser()
    {
        const char *cases[] = {
            "socket:[123456]", "socket:[0]", "socket:[18446744073709551610]",
            "socket:[18446744073709551616]", "pipe:[42]", "anon_inode:[eventfd]",
            "/etc/passwd", "", "socket:[]", "socket:[abc]", "socket:[123",
            "socket:123]", "socket:[-1]", "socket:[12 34]", "socket:[",
        };
        for (const char *c : cases) {
            const QByteArray raw(c);
            QCOMPARE(qiftop::backend::sockdiag::parseSocketLinkBytes(raw.constData(),
                                                                     raw.size()),
                     qiftop::backend::sockdiag::parseSocketLink(QString::fromLatin1(raw)));
        }
    }

    // /proc/<pid>/ns/<type> links — same shape but typed.
    void parsesValidNamespaceLink()
    {
        using qiftop::backend::sockdiag::parseNamespaceLink;
        QCOMPARE(parseNamespaceLink(u"net:[4026531840]", QLatin1StringView("net")),
                 std::optional<quint64>(4026531840ULL));
        QCOMPARE(parseNamespaceLink(u"mnt:[1]", QLatin1StringView("mnt")),
                 std::optional<quint64>(1));
        QCOMPARE(parseNamespaceLink(u"pid:[4026532256]", QLatin1StringView("pid")),
                 std::optional<quint64>(4026532256ULL));
    }

    void rejectsWrongNamespaceType()
    {
        using qiftop::backend::sockdiag::parseNamespaceLink;
        QVERIFY(!parseNamespaceLink(u"mnt:[1]",        QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"netfoo:[1]",     QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"net[1]",         QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"net:1",          QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"net:[abc]",      QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"net:[]",         QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"net:[123",       QLatin1StringView("net")).has_value());
        QVERIFY(!parseNamespaceLink(u"",               QLatin1StringView("net")).has_value());
    }

    // ------------------------------------------------------------------
    // parseDumpChunk — pure buffer-level netlink dump parsing (M10).
    // ------------------------------------------------------------------

    void dumpChunkParsesValidDiagMsg()
    {
        using namespace qiftop::backend::sockdiag;
        const quint32 src = qToBigEndian(quint32(0x0A000005)); // 10.0.0.5
        const quint32 dst = qToBigEndian(quint32(0xCB007107)); // 203.0.113.7
        const QByteArray buf = makeDiagMsg(4242, src, 8080, dst, 443);

        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        // One key per TCP socket: nothing looks TCP up by its local end.
        QCOMPARE(out.size(), 1);
        const QByteArray key = makeFlowKey(
            IPPROTO_TCP,
            QHostAddress(QStringLiteral("10.0.0.5")),    8080,
            QHostAddress(QStringLiteral("203.0.113.7")), 443);
        QCOMPARE(out.value(key, 0), quint64(4242));
        const QByteArray localKey = makeLocalKey(
            IPPROTO_TCP, QHostAddress(QStringLiteral("10.0.0.5")), 8080);
        QVERIFY(!out.contains(localKey));

        // Unconnected UDP sockets have to match by the local end, so UDP is
        // indexed twice.
        QHash<QByteArray, quint64> udp;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_UDP, udp),
                 DumpChunkResult::NeedMore);
        QCOMPARE(udp.size(), 2);
        QCOMPARE(udp.value(makeLocalKey(IPPROTO_UDP, QHostAddress(QStringLiteral("10.0.0.5")),
                                        8080)), quint64(4242));
    }

    void dumpChunkMarksDuplicateLocalKeyAmbiguous()
    {
        using namespace qiftop::backend::sockdiag;
        const quint32 local = qToBigEndian(quint32(0x0A000005)); // 10.0.0.5
        const quint32 peer1 = qToBigEndian(quint32(0xCB007107)); // 203.0.113.7
        const quint32 peer2 = qToBigEndian(quint32(0xCB007108)); // 203.0.113.8

        QByteArray buf;
        inet_diag_msg first{};
        first.idiag_family    = AF_INET;
        first.idiag_inode     = 1111;
        first.id.idiag_src[0] = local;
        first.id.idiag_dst[0] = peer1;
        first.id.idiag_sport  = qToBigEndian(quint16(5353));
        first.id.idiag_dport  = qToBigEndian(quint16(40000));
        appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &first, sizeof(first));

        inet_diag_msg second = first;
        second.idiag_inode     = 2222;
        second.id.idiag_dst[0] = peer2;
        second.id.idiag_dport  = qToBigEndian(quint16(40001));
        appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &second, sizeof(second));

        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_UDP, out),
                 DumpChunkResult::NeedMore);

        const auto localKey = makeLocalKey(
            IPPROTO_UDP, QHostAddress(QStringLiteral("10.0.0.5")), 5353);
        QVERIFY(out.contains(localKey));
        QCOMPARE(out.value(localKey), kAmbiguousLocalInode);

        const auto full1 = makeFlowKey(
            IPPROTO_UDP,
            QHostAddress(QStringLiteral("10.0.0.5")), 5353,
            QHostAddress(QStringLiteral("203.0.113.7")), 40000);
        const auto full2 = makeFlowKey(
            IPPROTO_UDP,
            QHostAddress(QStringLiteral("10.0.0.5")), 5353,
            QHostAddress(QStringLiteral("203.0.113.8")), 40001);
        QCOMPARE(out.value(full1, 0), quint64(1111));
        QCOMPARE(out.value(full2, 0), quint64(2222));
    }

    // A dual-stack AF_INET6 socket bound to a v4-mapped address
    // (::ffff:a.b.c.d) carries PURE IPv4 wire traffic that conntrack
    // reports as plain IPv4. The parser MUST additionally index it under
    // the IPv4 4-tuple + local keys, or every dual-stack daemon's v4
    // flows go unattributed (pid=0). Regression for the kdeconnectd /
    // sshd / JVM v4-on-v6-socket attribution gap.
    void dumpChunkNormalisesV4MappedIpv6()
    {
        using namespace qiftop::backend::sockdiag;
        inet_diag_msg m{};
        m.idiag_family = AF_INET6;
        m.idiag_inode  = 7777;
        const Q_IPV6ADDR s6 =
            QHostAddress(QStringLiteral("::ffff:10.0.0.5")).toIPv6Address();
        const Q_IPV6ADDR d6 =
            QHostAddress(QStringLiteral("::ffff:203.0.113.7")).toIPv6Address();
        std::memcpy(m.id.idiag_src, &s6, sizeof(s6));
        std::memcpy(m.id.idiag_dst, &d6, sizeof(d6));
        m.id.idiag_sport = qToBigEndian(quint16(43210));
        m.id.idiag_dport = qToBigEndian(quint16(443));

        QByteArray buf;
        appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &m, sizeof(m));

        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);

        // The pure-IPv4 4-tuple key (what a conntrack v4 flow produces)
        // must resolve to the socket inode.
        const QByteArray k4 = makeFlowKey(
            IPPROTO_TCP,
            QHostAddress(QStringLiteral("10.0.0.5")),     43210,
            QHostAddress(QStringLiteral("203.0.113.7")),  443);
        QCOMPARE(out.value(k4, 0), quint64(7777));
        QCOMPARE(out.size(), 1);
        // ...and for UDP the IPv4 local key (for the unconnected fallback).
        QHash<QByteArray, quint64> udp;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_UDP, udp),
                 DumpChunkResult::NeedMore);
        const QByteArray l4 = makeLocalKey(
            IPPROTO_UDP, QHostAddress(QStringLiteral("10.0.0.5")), 43210);
        QCOMPARE(udp.value(l4, 0), quint64(7777));
    }

    // Genuine (non-mapped) IPv6 sockets must NOT acquire spurious IPv4
    // keys — toIPv4Address reports ok=false for a global v6 / ::1, so the
    // normalisation path is skipped.
    void dumpChunkLeavesGenuineIpv6Alone()
    {
        using namespace qiftop::backend::sockdiag;
        inet_diag_msg m{};
        m.idiag_family = AF_INET6;
        m.idiag_inode  = 8888;
        const Q_IPV6ADDR s6 =
            QHostAddress(QStringLiteral("2001:db8::1")).toIPv6Address();
        const Q_IPV6ADDR d6 =
            QHostAddress(QStringLiteral("2001:db8::2")).toIPv6Address();
        std::memcpy(m.id.idiag_src, &s6, sizeof(s6));
        std::memcpy(m.id.idiag_dst, &d6, sizeof(d6));
        m.id.idiag_sport = qToBigEndian(quint16(50000));
        m.id.idiag_dport = qToBigEndian(quint16(443));

        QByteArray buf;
        appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &m, sizeof(m));

        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        // Exactly the v6 4-tuple — no v4 normalisation.
        QCOMPARE(out.size(), 1);
        const QByteArray v6key = makeFlowKey(
            IPPROTO_TCP,
            QHostAddress(QStringLiteral("2001:db8::1")), 50000,
            QHostAddress(QStringLiteral("2001:db8::2")), 443);
        QCOMPARE(out.value(v6key, 0), quint64(8888));
    }

    void dumpChunkDoneAndAck()
    {
        using namespace qiftop::backend::sockdiag;
        QHash<QByteArray, quint64> out;

        QByteArray done;
        appendNlMsg(done, NLMSG_DONE, nullptr, 0);
        QCOMPARE(parseDumpChunk(done.constData(), done.size(), IPPROTO_TCP, out),
                 DumpChunkResult::Done);

        nlmsgerr ack{};
        ack.error = 0;
        QByteArray ackBuf;
        appendNlMsg(ackBuf, NLMSG_ERROR, &ack, sizeof(ack));
        QCOMPARE(parseDumpChunk(ackBuf.constData(), ackBuf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::Done);
    }

    void dumpChunkReportsNlmsgError()
    {
        using namespace qiftop::backend::sockdiag;
        nlmsgerr err{};
        err.error = -EPERM;
        QByteArray buf;
        appendNlMsg(buf, NLMSG_ERROR, &err, sizeof(err));

        QHash<QByteArray, quint64> out;
        int nlErrno = 0;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP,
                                out, &nlErrno),
                 DumpChunkResult::Failed);
        QCOMPARE(nlErrno, int(EPERM));
        QVERIFY(out.isEmpty());
    }

    // M10: an NLMSG_ERROR whose nlmsg_len claims header-only (no
    // nlmsgerr payload behind it) must be rejected WITHOUT reading
    // past the message — previously this dereferenced 4 bytes beyond
    // a short datagram.
    void dumpChunkRejectsTruncatedNlmsgError()
    {
        using namespace qiftop::backend::sockdiag;
        QByteArray buf;
        // nlmsg_len = bare header (16) — valid for NLMSG_OK, but too
        // short to hold a struct nlmsgerr.
        appendNlMsg(buf, NLMSG_ERROR, nullptr, 0,
                    /*lieAboutLen=*/int(NLMSG_LENGTH(0)));

        QHash<QByteArray, quint64> out;
        int nlErrno = 42;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP,
                                out, &nlErrno),
                 DumpChunkResult::Failed);
        QCOMPARE(nlErrno, 0);   // malformed, not a kernel errno
        QVERIFY(out.isEmpty());
    }

    // A buffer shorter than one nlmsghdr must parse to "need more
    // data" with no entries — never an over-read.
    void dumpChunkToleratesShortBuffer()
    {
        using namespace qiftop::backend::sockdiag;
        const char junk[4] = { 1, 2, 3, 4 };
        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(junk, sizeof(junk), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        QVERIFY(out.isEmpty());

        QCOMPARE(parseDumpChunk(junk, 0, IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        QVERIFY(out.isEmpty());
    }

    // A SOCK_DIAG_BY_FAMILY message shorter than inet_diag_msg is
    // skipped, not dereferenced.
    void dumpChunkSkipsShortDiagMsg()
    {
        using namespace qiftop::backend::sockdiag;
        const char tiny[4] = { 0, 0, 0, 0 };
        QByteArray buf;
        appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, tiny, sizeof(tiny));
        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        QVERIFY(out.isEmpty());
    }

    // Several services binding the same wildcard port, each to its own
    // interface (one dnsmasq per libvirt network on 0.0.0.0:67%virbrN), plus
    // one unbound socket: the plain local key must stay ambiguous, while
    // each device-bound socket gets its own device-scoped key.
    void dumpChunkIndexesDeviceBoundSocketsPerInterface()
    {
        using namespace qiftop::backend::sockdiag;
        QByteArray buf;
        const auto add = [&](quint32 inode, quint32 ifIndex) {
            inet_diag_msg m{};
            m.idiag_family   = AF_INET;
            m.idiag_inode    = inode;
            m.id.idiag_if    = ifIndex;
            m.id.idiag_sport = qToBigEndian(quint16(67));
            appendNlMsg(buf, SOCK_DIAG_BY_FAMILY, &m, sizeof(m));
        };
        add(1010, 10);   // %virbr0
        add(1111, 11);   // %virbr9
        add(2000, 0);    // unbound 0.0.0.0:67
        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_UDP, out),
                 DumpChunkResult::NeedMore);

        const QHostAddress any(QHostAddress::AnyIPv4);
        QCOMPARE(out.value(makeLocalKey(IPPROTO_UDP, any, 67), 99), kAmbiguousLocalInode);
        QCOMPARE(out.value(makeLocalDevKey(IPPROTO_UDP, any, 67, 10)), quint64(1010));
        QCOMPARE(out.value(makeLocalDevKey(IPPROTO_UDP, any, 67, 11)), quint64(1111));
        QVERIFY(!out.contains(makeLocalDevKey(IPPROTO_UDP, any, 67, 0)));
        QVERIFY(isLocalKey(makeLocalDevKey(IPPROTO_UDP, any, 67, 10)));
        QVERIFY(isLocalDevKey(makeLocalDevKey(IPPROTO_UDP, any, 67, 10)));
        QVERIFY(!isLocalDevKey(makeLocalKey(IPPROTO_UDP, any, 67)));
        // Distinct namespaces: a device key never equals a plain/4-tuple key.
        QVERIFY(makeLocalDevKey(IPPROTO_UDP, any, 67, 0) != makeLocalKey(IPPROTO_UDP, any, 67));
    }

    void lookupLocalInode_data()
    {
        QTest::addColumn<QString>("flowLocal");
        QTest::addColumn<quint32>("flowIfIndex");
        QTest::addColumn<quint64>("expected");
        // Map (see lookupLocalInode()): dnsmasq-like 0.0.0.0:67 bound to if 10
        // and 11 + one unbound -> plain wildcard key ambiguous. Port 5353:
        // exact 10.0.0.5 (inode 7) vs a DIFFERENT wildcard (8). Port 123:
        // only a wildcard (9). Port 500: device-bound key itself ambiguous.
        QTest::newRow("device-bound socket on the flow's interface")
            << "192.168.122.1" << 10u << quint64(1010);
        QTest::newRow("other interface's socket")
            << "192.168.150.1" << 11u << quint64(1111);
        QTest::newRow("interface with no bound socket -> plain rules (ambiguous)")
            << "10.0.0.219" << 4u << quint64(0);
        QTest::newRow("no ifIndex -> plain rules (ambiguous)")
            << "192.168.122.1" << 0u << quint64(0);
        QTest::newRow("exact local vs different wildcard stays a guess")
            << "10.0.0.5:5353" << 0u << quint64(0);
        QTest::newRow("wildcard only")
            << "10.0.0.5:123" << 0u << quint64(9);
        QTest::newRow("ambiguous device key is not overridden")
            << "10.0.0.5:500" << 3u << quint64(0);
    }

    void lookupLocalInode()
    {
        using namespace qiftop::backend::sockdiag;
        QFETCH(QString, flowLocal);
        QFETCH(quint32, flowIfIndex);
        QFETCH(quint64, expected);

        const QHostAddress any(QHostAddress::AnyIPv4);
        QHash<QByteArray, quint64> map;
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 67), 1010);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 67), 1111);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 67), 2000);
        insertLocalKey(map, makeLocalDevKey(IPPROTO_UDP, any, 67, 10), 1010);
        insertLocalKey(map, makeLocalDevKey(IPPROTO_UDP, any, 67, 11), 1111);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, QHostAddress(QStringLiteral("10.0.0.5")), 5353), 7);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 5353), 8);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 123), 9);
        insertLocalKey(map, makeLocalDevKey(IPPROTO_UDP, any, 500, 3), 41);
        insertLocalKey(map, makeLocalDevKey(IPPROTO_UDP, any, 500, 3), 42);
        insertLocalKey(map, makeLocalKey(IPPROTO_UDP, any, 500), 43);

        const QStringList parts = flowLocal.split(QLatin1Char(':'));
        const quint16 port = parts.size() > 1 ? parts[1].toUShort() : 67;
        QCOMPARE(qiftop::backend::sockdiag::lookupLocalInode(map, IPPROTO_UDP, QHostAddress(parts[0]), port, flowIfIndex),
                 expected);
    }

    // M9: once the map holds kMaxSocketEntries, further sockets are
    // dropped (hard cap, bounded memory under a socket flood).
    void dumpChunkHonoursEntryCap()
    {
        using namespace qiftop::backend::sockdiag;
        QHash<QByteArray, quint64> out;
        out.reserve(kMaxSocketEntries);
        for (int i = 0; i < kMaxSocketEntries; ++i)
            out.insert(QByteArrayLiteral("pad") + QByteArray::number(i), 1);

        const quint32 src = qToBigEndian(quint32(0x0A000005));
        const quint32 dst = qToBigEndian(quint32(0xCB007107));
        const QByteArray buf = makeDiagMsg(4242, src, 8080, dst, 443);
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        QCOMPARE(out.size(), kMaxSocketEntries);   // nothing added past the cap
    }

    void pingSockets()
    {
        namespace sockdiag = qiftop::backend::sockdiag;
        // Real layout (little-endian host): 127.0.0.1 id 0x04D2, 0.0.0.0 id 7.
        const QByteArray v4 =
            "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n"
            "  210: 0100007F:04D2 00000000:0000 07 00000000:00000000 00:00000000 00000000  1000        0 5555 2 0000000000000000 0\n"
            "   11: 00000000:0007 00000000:0000 07 00000000:00000000 00:00000000 00000000     0        0 6666 2 0000000000000000 0\n"
            "garbage\n";
        const QByteArray v6 = "header\n"
            "  210: 000080FE000000000000000001000000:04D2 00000000000000000000000000000000:0000 07 "
            "00000000:00000000 00:00000000 00000000  1000        0 7777 2 0000000000000000 0\n";
        QHash<QByteArray, quint64> map;
        sockdiag::parsePingTable(v4, IPPROTO_ICMP, map);
        sockdiag::parsePingTable(v6, IPPROTO_ICMPV6, map);
        QCOMPARE(map.size(), 3);
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
        QCOMPARE(sockdiag::lookupLocalInode(map, IPPROTO_ICMP, QHostAddress(QStringLiteral("127.0.0.1")), 1234, 3), 5555u);
        QCOMPARE(sockdiag::lookupLocalInode(map, IPPROTO_ICMPV6, QHostAddress(QStringLiteral("fe80::1")), 1234, 0), 7777u);
#endif
        QCOMPARE(sockdiag::lookupLocalInode(map, IPPROTO_ICMP, QHostAddress(QStringLiteral("10.0.0.1")), 7, 0), 6666u);
        QCOMPARE(sockdiag::lookupLocalInode(map, IPPROTO_ICMP, QHostAddress(QStringLiteral("10.0.0.1")), 8, 0), 0u);
    }

    // What the one-walk TCP dump (TCPDIAG_GETSOCK) answers with.
    void legacyDumpReplies()
    {
        using namespace qiftop::backend::sockdiag;
        inet_diag_msg m{};
        m.idiag_family    = AF_INET;
        m.idiag_inode     = 99;
        m.id.idiag_src[0] = qToBigEndian(quint32(0x0A000005));
        m.id.idiag_dst[0] = qToBigEndian(quint32(0xCB007107));
        m.id.idiag_sport  = qToBigEndian(quint16(5000));
        m.id.idiag_dport  = qToBigEndian(quint16(443));
        QByteArray buf;
        appendNlMsg(buf, TCPDIAG_GETSOCK, &m, sizeof(m));
        QHash<QByteArray, quint64> out;
        QCOMPARE(parseDumpChunk(buf.constData(), buf.size(), IPPROTO_TCP, out),
                 DumpChunkResult::NeedMore);
        QCOMPARE(out.size(), 1);
        QCOMPARE(*out.cbegin(), quint64(99));
    }

    void sockstat()
    {
        using qiftop::backend::sockdiag::parseSockstat;
        const QByteArray v4 = "sockets: used 100\nTCP: inuse 0 orphan 0 tw 0 alloc 1 mem 0\n"
                              "UDP: inuse 3 mem 0\n";
        const QByteArray v6 = "TCP6: inuse 0\nUDP6: inuse 0\n";
        QVERIFY(!parseSockstat(v4, v6).tcp);
        QVERIFY(parseSockstat(v4, v6).udp);
        QVERIFY(!parseSockstat(v4, {}).tcp);                         // no IPv6
        QVERIFY(parseSockstat(v4, "TCP6: inuse 1\n").tcp);
        QVERIFY(parseSockstat({}, {}).tcp);                          // unreadable: look
        QVERIFY(parseSockstat("garbage", "garbage").udp);
    }

    // Sockets of several namespaces end up in one table, where "any address"
    // must not match the flows of all of them.
    void wildcardsBecomeAddresses()
    {
        using namespace qiftop::backend::sockdiag;
        const QHostAddress a4(QStringLiteral("172.17.0.2")), a6(QStringLiteral("fe80::2"));
        const auto any4 = makeLocalKey(IPPROTO_UDP, QHostAddress(QHostAddress::AnyIPv4), 53);
        const auto any6 = makeLocalKey(IPPROTO_UDP, QHostAddress(QHostAddress::AnyIPv6), 53);
        QVERIFY(isWildcardLocalKey(any4));
        QVERIFY(isWildcardLocalKey(any6));
        QVERIFY(!isWildcardLocalKey(makeLocalKey(IPPROTO_UDP, a4, 53)));
        QVERIFY(!isWildcardLocalKey(makeLocalDevKey(IPPROTO_UDP,
                                                    QHostAddress(QHostAddress::AnyIPv4), 53, 2)));
        QVERIFY(!isWildcardLocalKey({}));
        QCOMPARE(onAddresses(any4, {a4, a6}), QList{makeLocalKey(IPPROTO_UDP, a4, 53)});
        QCOMPARE(onAddresses(any6, {a4, a6}), QList{makeLocalKey(IPPROTO_UDP, a6, 53)});
    }
};

QTEST_GUILESS_MAIN(TestSockDiagParse)
#include "test_sockdiag_parse.moc"
