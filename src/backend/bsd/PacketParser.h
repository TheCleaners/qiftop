#pragma once

#include <QHash>
#include <QHostAddress>
#include <QtEndian>

#include <cstring>
#include <optional>

#include "backend/Connection.h"

// Pure logic: a captured frame -> addresses, ports and protocol. No BSD or
// pcap headers, so the tests run on any platform.

namespace qiftop::backend::bsd {

struct ParsedPacket {
    Endpoint src;
    Endpoint dst;
    L4Proto  proto   = L4Proto::Unknown;
    bool     pureSyn = false; // TCP SYN without ACK: the sender is the initiator
};

enum class LinkType { Ethernet, AddressFamily /* 4-byte header */, Raw };

// KAME kernels keep the interface index inside link-local addresses they hand
// out (fe80:<index>::…). On the wire those two bytes are zero.
inline QHostAddress addressFromIn6(const void *raw)
{
    Q_IPV6ADDR a;
    std::memcpy(&a, raw, 16);
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80)
        a[2] = a[3] = 0;
    return QHostAddress(a);
}

class PacketParser {
public:
    // nullopt: not IP, cut off, or a fragment whose first part wasn't seen.
    std::optional<ParsedPacket> parse(LinkType link, const quint8 *data, quint32 caplen)
    {
        quint32 off = 0;
        if (link == LinkType::Ethernet) {
            if (caplen < 14) return {};
            quint16 type = be16(data + 12);
            off = 14;
            while (type == 0x8100 || type == 0x88a8) { // VLAN tags, may be nested
                if (caplen < off + 4) return {};
                type = be16(data + off + 2);
                off += 4;
            }
            if (type != 0x0800 && type != 0x86DD) return {};
        } else if (link == LinkType::AddressFamily) {
            off = 4;
        }
        if (caplen <= off) return {};
        const quint8 *ip = data + off;
        const quint32 avail = caplen - off;

        ParsedPacket p;
        quint8     ipproto = 0;
        quint32    l4 = 0;             // offset of the transport header in `ip`
        bool       fragmented = false;
        bool       first = true;       // carries the transport header
        quint32    fragId = 0;
        if (ip[0] >> 4 == 4) {
            if (avail < 20) return {};
            l4 = (ip[0] & 0x0F) * 4u;
            if (l4 < 20 || avail < l4) return {};
            ipproto = ip[9];
            p.src.address = QHostAddress(qFromBigEndian<quint32>(ip + 12));
            p.dst.address = QHostAddress(qFromBigEndian<quint32>(ip + 16));
            const quint16 flags = be16(ip + 6);
            fragmented = (flags & 0x3fff) != 0; // more fragments, or an offset
            first      = (flags & 0x1fff) == 0;
            fragId     = be16(ip + 4);
        } else if (ip[0] >> 4 == 6) {
            if (avail < 40) return {};
            p.src.address = addressFromIn6(ip + 8);
            p.dst.address = addressFromIn6(ip + 24);
            ipproto = ip[6];
            l4 = 40;
            // Hop-by-hop, routing, destination options and fragment headers
            // come before the transport header.
            while (first && (ipproto == 0 || ipproto == 43 || ipproto == 60 || ipproto == 44)) {
                if (avail < l4 + 8) return {};
                const quint8 *h = ip + l4;
                if (ipproto == 44) {
                    fragmented = (be16(h + 2) & 0xfff9) != 0;
                    first      = (be16(h + 2) & 0xfff8) == 0;
                    fragId     = qFromBigEndian<quint32>(h + 4);
                    l4 += 8;
                } else {
                    l4 += (h[1] + 1) * 8u;
                }
                ipproto = h[0];
            }
        } else {
            return {};
        }

        p.proto = fromIanaProto(ipproto);
        const bool icmp = l4proto::isIcmp(p.proto);
        if (!icmp && !l4proto::hasPorts(p.proto))
            return p;
        // Built on demand: nearly all packets are whole.
        const auto fragment = [&] {
            return FragmentId{p.src.address, p.dst.address, fragId, ipproto};
        };
        if (!first) {                  // the ports are in the first fragment only
            const auto it = m_fragments.constFind(fragment());
            if (it == m_fragments.constEnd()) return {};
            p.src.port = it->first;
            p.dst.port = it->second;
            return p;
        }
        if (icmp) {
            // The echo id goes to the pinging side, see l4proto::isIcmp().
            const quint8 request = p.proto == L4Proto::Icmp ? 8 : 128;
            const quint8 reply   = p.proto == L4Proto::Icmp ? 0 : 129;
            if (avail >= l4 + 6) {
                if (ip[l4] == request)    p.src.port = be16(ip + l4 + 4);
                else if (ip[l4] == reply) p.dst.port = be16(ip + l4 + 4);
            }
        } else {
            if (avail < l4 + 4) return {};
            p.src.port = be16(ip + l4);
            p.dst.port = be16(ip + l4 + 2);
        }
        if (fragmented) {
            if (m_fragments.size() >= kMaxFragments)
                m_fragments.clear();
            m_fragments.insert(fragment(), {p.src.port, p.dst.port});
        }
        if (p.proto == L4Proto::Tcp && avail >= l4 + 14)
            p.pureSyn = (ip[l4 + 13] & 0x12) == 0x02; // SYN, no ACK
        return p;
    }

private:
    static constexpr int kMaxFragments = 1024;
    struct FragmentId {
        QHostAddress src, dst;
        quint32      id    = 0;
        quint8       proto = 0;
        friend bool operator==(const FragmentId &, const FragmentId &) = default;
        friend size_t qHash(const FragmentId &f, size_t seed = 0) noexcept
        {
            return qHashMulti(seed, f.src, f.dst, f.id, f.proto);
        }
    };
    static quint16 be16(const quint8 *p) { return qFromBigEndian<quint16>(p); }

    QHash<FragmentId, std::pair<quint16, quint16>> m_fragments;
};

// Which capture counts a flow's packets. One packet can be seen on several
// interfaces (a VLAN and its parent, a bridge and its members, both sides of
// a router); it must count once. Kept per direction, since the two may take
// different routes.
class CaptureChoice {
public:
    // Whether the packet counts. `ownsAddress`: the interface has our end's
    // address, which makes it the one to name (the VLAN, not its parent).
    bool accept(quint32 ifIndex, bool ownsAddress, qint64 nowMs)
    {
        if (m_ifIndex == 0) {
            m_ifIndex = ifIndex;
            m_owns    = ownsAddress;
        } else if (ifIndex != m_ifIndex) {
            const bool better = ownsAddress && !m_owns;
            const bool silent = nowMs - m_lastMs > kSilentMs; // route changed
            if (!better && !silent)
                return false;
            m_ifIndex = ifIndex;
            m_owns    = ownsAddress;
            if (!silent)
                return false;          // the other capture counted this packet
        }
        m_lastMs = nowMs;
        return true;
    }
    [[nodiscard]] quint32 ifIndex() const { return m_ifIndex; }
    [[nodiscard]] bool    ownsAddress() const { return m_owns; }

private:
    static constexpr qint64 kSilentMs = 1000;
    quint32 m_ifIndex = 0;
    bool    m_owns    = false;
    qint64  m_lastMs  = 0;
};

} // namespace qiftop::backend::bsd
