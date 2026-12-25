#pragma once

#include "backend/Connection.h"

namespace qiftop::backend::bsd {

// Flow keys shared by the capture worker and the socket index, so that a
// captured flow and its owning socket hash alike. Built for every packet:
// no text formatting here.
inline FlowKey flowKeyExact(L4Proto proto, const Endpoint &local, const Endpoint &remote)
{
    return FlowKey{local.address, remote.address, local.port, remote.port,
                   proto, Direction::Unknown};
}

// For listeners and unconnected UDP, which only have a local end.
inline FlowKey flowKeyLocal(L4Proto proto, const Endpoint &local)
{
    return FlowKey{local.address, {}, local.port, 0, proto, Direction::Unknown};
}

} // namespace qiftop::backend::bsd
