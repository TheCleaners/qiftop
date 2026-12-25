#pragma once

#include <QHash>
#include <algorithm>
#include <QString>

#include "backend/ProcessResolver.h"
#include "backend/bsd/BsdFlowKey.h"

// Pure logic behind BSD process attribution: which socket owns a flow, and what
// to remember about it. No BSD headers, so the tests run on any platform.

namespace qiftop::backend::bsd {

// Process + (optional) container attribution for one flow.
struct Attribution {
    ProcessInfo   process;
    ContainerInfo container;
};

// The result of one lookup. `exact` = the socket is connected to this very
// peer; otherwise it merely has the right local port.
struct OwnerMatch {
    Attribution who;
    bool        exact = false;
    [[nodiscard]] bool valid() const { return who.process.valid(); }
};

// The host's sockets at one moment, indexed for flow lookups.
class SocketIndex {
public:
    void clear()
    {
        m_exact.clear();
        m_local.clear();
    }

    void add(L4Proto proto, Endpoint local, Endpoint remote, const Attribution &who)
    {
        // An IPv6 socket carrying IPv4 names its ends ::ffff:a.b.c.d; the
        // packets are plain IPv4.
        local.address  = unmapped(local.address);
        remote.address = unmapped(remote.address);
        if (local.address.isNull() || local.port == 0)
            return;
        // A connected socket owns that one flow and says nothing about others
        // on its port (think of two sshd sessions), so it isn't indexed by port.
        if (!remote.address.isNull() && remote.port != 0) {
            m_exact.insert(flowKeyExact(proto, local, remote), who);
            return;
        }
        // Listeners and unconnected UDP. Several processes on one port
        // (SO_REUSEPORT) can't be told apart: name nobody rather than guess.
        const FlowKey key = flowKeyLocal(proto, local);
        if (auto it = m_local.find(key); it == m_local.end())
            m_local.insert(key, who);
        else if (it->process.pid != who.process.pid)
            *it = Attribution{};
    }

    // Connected socket, then one bound to this address, then one bound to any
    // address of the family. IPv4 can also arrive at a socket bound to "::".
    [[nodiscard]] OwnerMatch lookup(L4Proto proto, const Endpoint &local,
                                    const Endpoint &remote) const
    {
        if (auto it = m_exact.constFind(flowKeyExact(proto, local, remote));
            it != m_exact.constEnd())
            return {it.value(), true};
        if (auto it = m_local.constFind(flowKeyLocal(proto, local));
            it != m_local.constEnd())
            return {it.value(), false};
        if (!local.isIPv6()) {
            const Endpoint any4{QHostAddress(QHostAddress::AnyIPv4), local.port};
            if (auto it = m_local.constFind(flowKeyLocal(proto, any4));
                it != m_local.constEnd())
                return {it.value(), false};
        }
        const Endpoint any6{QHostAddress(QHostAddress::AnyIPv6), local.port};
        return {m_local.value(flowKeyLocal(proto, any6)), false};
    }

private:
    static QHostAddress unmapped(const QHostAddress &a)
    {
        // Not toIPv4Address() alone: it also converts "::" and "::1".
        if (a.protocol() != QAbstractSocket::IPv6Protocol)
            return a;
        static constexpr quint8 kPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        const Q_IPV6ADDR raw = a.toIPv6Address();
        return std::equal(std::begin(kPrefix), std::end(kPrefix), raw.c)
            ? QHostAddress(a.toIPv4Address()) : a;
    }

    QHash<FlowKey, Attribution> m_exact;
    QHash<FlowKey, Attribution> m_local; // invalid Attribution = ambiguous
};

// The owner a flow is shown with. Outlives the process: once it exits its
// socket is gone from the index, but it still owned the flow.
class FlowOwner {
public:
    void update(const OwnerMatch &m)
    {
        // A port-only match must not replace the connected socket we saw, e.g.
        // a listener taking over from the exited worker that served the flow.
        if (m.valid() && (m.exact || !m_owner.exact))
            m_owner = m;
    }
    // A new connection reuses the flow's 5-tuple: the old owner is void.
    void reset() { m_owner = {}; }

    // Whether looking again could still improve the answer. An accepted TCP
    // connection first matches only its listener; UDP may never be connected.
    [[nodiscard]] bool settled(L4Proto proto) const
    {
        return m_owner.valid() && (m_owner.exact || proto != L4Proto::Tcp);
    }
    [[nodiscard]] const Attribution &get() const { return m_owner.who; }

private:
    OwnerMatch m_owner;
};

} // namespace qiftop::backend::bsd
