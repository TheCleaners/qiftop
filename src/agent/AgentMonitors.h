#pragma once

// Concrete monitor construction for qiftop-agent, factored out of main.cpp
// so the "one resolver chain" invariant is unit-testable.
//
// The agent attributes flows exactly ONCE, in ConnectionsService, using the
// config-driven resolver chain built by createProcessResolver(attrCfg) and
// owned by agent::Application (which is also the chain runtime eagerness
// hints re-tune). The ConntrackMonitor therefore gets a NULL resolver: its
// default constructor would build a SECOND full chain (another /proc fd walk
// + sock_diag dumps per tick, another NetnsScanner thread doing setns sweeps,
// another eBPF birth program load) whose results ConnectionsService then
// recomputes anyway — double the attribution CPU, and a chain that ignores
// `[attribution] eagerness=off` and runtime hints. With a null resolver the
// monitor's applyAttribution() is a no-op. Pinned by
// test_backend_capabilities::agentConnectionMonitorHasNoResolverChain.

#include <memory>

#include "backend/ProcessResolver.h"

#ifdef BACKEND_LINUX
#include "backend/linux/ConntrackMonitor.h"

namespace qiftop::agent {

[[nodiscard]] inline std::unique_ptr<ConntrackMonitor> createAgentConnectionMonitor()
{
    return std::make_unique<ConntrackMonitor>(
        std::unique_ptr<qiftop::backend::ProcessResolver>{});
}

} // namespace qiftop::agent
#endif
