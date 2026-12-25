# Unit tests use Qt's own QTest framework — no external deps.
# Each TU is built as its own executable so CTest can report them
# individually and a single test's crash doesn't take the rest down.

find_package(Qt6 REQUIRED COMPONENTS Test Core Network DBus Widgets)

# Sanitizer support for tests only (production builds stay clean).
#
# Accepted values:
#   OFF              — no sanitizers (default)
#   address          — AddressSanitizer
#   undefined        — UndefinedBehaviorSanitizer
#   address+undefined — both (recommended for CI; ~2× slower, finds more bugs)
#   thread           — ThreadSanitizer (incompatible with address)
#   leak             — LeakSanitizer standalone (subset of address)
#
# Use:   cmake -B build -DQIFTOP_TESTS_SANITIZE=address+undefined
# Then:  ctest --test-dir build --output-on-failure
#
# Only GCC and Clang are supported. The sanitizers are applied per-test-target
# (compile + link flags) so that production binaries (`qiftop`, `qiftop-agent`)
# remain unaffected and any package built from the same tree is shippable.
set(QIFTOP_TESTS_SANITIZE "OFF" CACHE STRING
    "Sanitizers to enable for test targets (OFF, address, undefined, address+undefined, thread, leak)")
set_property(CACHE QIFTOP_TESTS_SANITIZE PROPERTY STRINGS
    OFF address undefined address+undefined thread leak)

set(_qiftop_san_compile "")
set(_qiftop_san_link "")
if(NOT QIFTOP_TESTS_SANITIZE STREQUAL "OFF")
    if(NOT (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
        message(FATAL_ERROR
            "QIFTOP_TESTS_SANITIZE requires GCC or Clang (got ${CMAKE_CXX_COMPILER_ID})")
    endif()
    set(_san_list "")
    if(QIFTOP_TESTS_SANITIZE STREQUAL "address")
        list(APPEND _san_list "address")
    elseif(QIFTOP_TESTS_SANITIZE STREQUAL "undefined")
        list(APPEND _san_list "undefined")
    elseif(QIFTOP_TESTS_SANITIZE STREQUAL "address+undefined")
        list(APPEND _san_list "address" "undefined")
    elseif(QIFTOP_TESTS_SANITIZE STREQUAL "thread")
        list(APPEND _san_list "thread")
    elseif(QIFTOP_TESTS_SANITIZE STREQUAL "leak")
        list(APPEND _san_list "leak")
    else()
        message(FATAL_ERROR
            "Unknown QIFTOP_TESTS_SANITIZE value '${QIFTOP_TESTS_SANITIZE}' "
            "(expected one of: OFF, address, undefined, address+undefined, thread, leak)")
    endif()
    string(REPLACE ";" "," _san_csv "${_san_list}")
    # -fno-omit-frame-pointer keeps stack traces readable;
    # -g ensures symbols even in Release builds.
    set(_qiftop_san_compile -fsanitize=${_san_csv} -fno-omit-frame-pointer -g)
    set(_qiftop_san_link    -fsanitize=${_san_csv})
    message(STATUS "qiftop: test targets built with -fsanitize=${_san_csv}")
endif()

function(qiftop_add_test name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(${name} PRIVATE Qt6::Core Qt6::Network Qt6::Test)
    if(_qiftop_san_compile)
        target_compile_options(${name} PRIVATE ${_qiftop_san_compile})
        target_link_options(${name}    PRIVATE ${_qiftop_san_link})
    endif()
    add_test(NAME ${name} COMMAND ${name})
    if(_qiftop_san_compile)
        # Make sanitizer diagnostics useful in CI: full backtraces, treat
        # leaks as errors, ASan needs detect_leaks=1 to actually run LSan.
        set_tests_properties(${name} PROPERTIES
            ENVIRONMENT
                "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:symbolize=1:strict_string_checks=1:detect_stack_use_after_return=1;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1;LSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/tests/lsan.supp:print_suppressions=0")
    endif()
endfunction()

qiftop_add_test(test_direction        test_direction.cpp)
qiftop_add_test(test_forwarded        test_forwarded.cpp)
qiftop_add_test(test_ema              test_ema.cpp)
qiftop_add_test(test_interface_aggregator
    test_interface_aggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/InterfaceAggregator.cpp)
qiftop_add_test(test_connection_aggregator
    test_connection_aggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/ConnectionAggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/DnsResolver.cpp)
qiftop_add_test(test_aggregator_signals
    test_aggregator_signals.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/ConnectionAggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/InterfaceAggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/DnsResolver.cpp)
qiftop_add_test(test_tui_format
    test_tui_format.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/ConnectionAggregator.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/DnsResolver.cpp)
qiftop_add_test(test_tui_theme test_tui_theme.cpp)
if(TARGET nqiftop)
    qiftop_add_test(test_tui_keys test_tui_keys.cpp)
    target_include_directories(test_tui_keys PRIVATE ${CURSES_INCLUDE_DIRS})
endif()
qiftop_add_test(test_gui_theme
    test_gui_theme.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/GuiTheme.cpp)
target_link_libraries(test_gui_theme PRIVATE Qt6::Widgets)
qiftop_add_test(test_settings_migration
    test_settings_migration.cpp
    ${CMAKE_SOURCE_DIR}/src/config/Settings.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Autostart.cpp)
qiftop_add_test(test_autostart
    test_autostart.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Autostart.cpp)
qiftop_add_test(test_filter
    test_filter.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ConnectionFilter.cpp)

qiftop_add_test(test_exporter
    test_exporter.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Exporter.cpp)

qiftop_add_test(test_idle
    test_idle.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/IdleManager.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/ConnectionMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/NetworkMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)
target_link_libraries(test_idle PRIVATE Qt6::DBus)

qiftop_add_test(test_attribution_hints
    test_attribution_hints.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/AttributionHintManager.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)
target_link_libraries(test_attribution_hints PRIVATE Qt6::DBus)

qiftop_add_test(test_agent_config
    test_agent_config.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/Config.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)
target_link_libraries(test_agent_config PRIVATE Qt6::DBus)

qiftop_add_test(test_dbus_types
    test_dbus_types.cpp
    ${CMAKE_SOURCE_DIR}/src/dbus/Types.cpp)
target_link_libraries(test_dbus_types PRIVATE Qt6::DBus)

qiftop_add_test(test_wire_compat
    test_wire_compat.cpp
    ${CMAKE_SOURCE_DIR}/src/dbus/Types.cpp)
target_link_libraries(test_wire_compat PRIVATE Qt6::DBus)

qiftop_add_test(test_dns_cache
    test_dns_cache.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/DnsResolver.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/QtDnsResolver.cpp)

qiftop_add_test(test_handoff_auth
    test_handoff_auth.cpp
    ${CMAKE_SOURCE_DIR}/src/util/HandoffServer.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)

qiftop_add_test(test_proxies
    test_proxies.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/ConnectionFilterProxy.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/InterfaceFilterProxy.cpp
    ${CMAKE_SOURCE_DIR}/src/util/ConnectionFilter.cpp)
target_link_libraries(test_proxies PRIVATE Qt6::Widgets)

qiftop_add_test(test_units test_units.cpp)

qiftop_add_test(test_deep_queue test_deep_queue.cpp)

qiftop_add_test(test_birth_cache test_birth_cache.cpp)

qiftop_add_test(test_bpf_birth_resolver test_bpf_birth_resolver.cpp)

# BSD flow-ownership logic; header-only without BSD headers, so tested everywhere.
qiftop_add_test(test_bsd_flow_owner test_bsd_flow_owner.cpp)
qiftop_add_test(test_packet_parser test_packet_parser.cpp)

qiftop_add_test(test_deep_worker
    test_deep_worker.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/ResolverDeepWorker.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/DeepAttributionWorker.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/Attribution.cpp)

qiftop_add_test(test_network_model
    test_network_model.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/NetworkModel.cpp
    ${CMAKE_SOURCE_DIR}/src/aggregate/InterfaceAggregator.cpp)
target_link_libraries(test_network_model PRIVATE Qt6::Widgets)

qiftop_add_test(test_priv_escalator
    test_priv_escalator.cpp
    ${CMAKE_SOURCE_DIR}/src/util/PrivilegeEscalator.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)

qiftop_add_test(test_process_resolver_null
    test_process_resolver_null.cpp)

qiftop_add_test(test_resolver_factory
    test_resolver_factory.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/InterfacesService.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/IdleManager.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/ConnectionMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/NetworkMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/ProcessResolverFactory.cpp
    ${CMAKE_SOURCE_DIR}/src/dbus/Types.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)
target_link_libraries(test_resolver_factory PRIVATE Qt6::DBus)

qiftop_add_test(test_attribution
    test_attribution.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/Attribution.cpp)

qiftop_add_test(test_composite_resolver
    test_composite_resolver.cpp)

# Widget-level smoke test. Links against the full qiftop_ui static
# library so MainWindow, all delegates, all proxies, and the real
# Settings code path are exercised end-to-end. Uses Fake monitors
# (tests/fakes/FakeMonitors.h) to feed canned snapshots through the
# same signal edges the production backends do. Runs offscreen
# under QT_QPA_PLATFORM=offscreen so CI doesn't need a display.
qiftop_add_test(test_mainwindow_smoke
    test_mainwindow_smoke.cpp
    fakes/FakeMonitors.h)
target_link_libraries(test_mainwindow_smoke PRIVATE qiftop_ui Qt6::Widgets)
target_include_directories(test_mainwindow_smoke PRIVATE
    ${CMAKE_SOURCE_DIR}/tests)

# Transport-neutral backend capabilities: each monitor reports the tokens its
# own data path delivers, the client gates UI on the union. Links qiftoplib,
# which transitively pulls in the DBus proxies + the platform backend
# (backend_linux / backend_bsd) and sets the BACKEND_<PLATFORM> define.
qiftop_add_test(test_backend_capabilities test_backend_capabilities.cpp)
target_link_libraries(test_backend_capabilities PRIVATE qiftoplib Qt6::DBus)

qiftop_add_test(test_group_proxy
    test_group_proxy.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/ConnectionGroupProxy.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp)
target_link_libraries(test_group_proxy PRIVATE Qt6::Widgets)

# In-process agent-service tests driven by the fakes (no real DBus bus):
# ConnectionsService snapshot cap + attribution + direction, InterfacesService
# caching, all fed via FakeNetwork/ConnectionMonitor.
qiftop_add_test(test_services
    test_services.cpp
    fakes/FakeMonitors.h
    ${CMAKE_SOURCE_DIR}/src/agent/ConnectionsService.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/InterfacesService.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/AttributionHintManager.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/Attribution.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/DeepAttributionWorker.cpp
    ${CMAKE_SOURCE_DIR}/src/agent/IdleManager.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/ConnectionMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/NetworkMonitor.cpp
    ${CMAKE_SOURCE_DIR}/src/backend/PlatformInfo.cpp
    ${CMAKE_SOURCE_DIR}/src/dbus/Types.cpp
    ${CMAKE_SOURCE_DIR}/src/dns/DnsResolver.cpp
    ${CMAKE_SOURCE_DIR}/src/util/Logging.cpp)
target_link_libraries(test_services PRIVATE Qt6::DBus)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    qiftop_add_test(test_sockdiag_parse
        test_sockdiag_parse.cpp)
    qiftop_add_test(test_cgroup_parse
        test_cgroup_parse.cpp)

    qiftop_add_test(test_conntrack_orient
        test_conntrack_orient.cpp)

    qiftop_add_test(test_flow_topk
        test_flow_topk.cpp)

    qiftop_add_test(test_cgroup_real_fixtures
        test_cgroup_real_fixtures.cpp)
    target_compile_definitions(test_cgroup_real_fixtures PRIVATE
        QIFTOP_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/cgroup_real")

    qiftop_add_test(test_proc_snapshot
        test_proc_snapshot.cpp)

    qiftop_add_test(test_proc_details
        test_proc_details.cpp
        ${CMAKE_SOURCE_DIR}/src/backend/linux/ProcDetails.cpp)

    # Pure decoder for the eBPF birth wire event (no kernel/libbpf). Always
    # built on Linux — it needs only the shared wire header, not the skeleton.
    qiftop_add_test(test_birth_decode
        test_birth_decode.cpp)
endif()

# Integration test: spawns the actual qiftop-agent binary against a session
# bus and drives the live DBus contract end-to-end. Slow (~6 s; baseline +
# fast windows + spawn/teardown per test method) so it's gated behind
# QIFTOP_BUILD_INTEGRATION_TESTS=ON. CI enables it explicitly.
option(QIFTOP_BUILD_INTEGRATION_TESTS
       "Build integration tests (require a running session DBus)" ON)
# The agent is Linux-only so far; elsewhere there is nothing to spawn.
if(QIFTOP_BUILD_INTEGRATION_TESTS AND TARGET qiftop-agent)
    qiftop_add_test(test_agent_integration test_agent_integration.cpp)
    target_link_libraries(test_agent_integration PRIVATE Qt6::DBus)
    target_compile_definitions(test_agent_integration PRIVATE
        "QIFTOP_AGENT_BINARY=\"$<TARGET_FILE:qiftop-agent>\"")
    add_dependencies(test_agent_integration qiftop-agent)

    qiftop_add_test(test_agent_lost test_agent_lost.cpp)
    target_link_libraries(test_agent_lost PRIVATE qiftoplib Qt6::DBus)
    target_compile_definitions(test_agent_lost PRIVATE
        "QIFTOP_AGENT_BINARY=\"$<TARGET_FILE:qiftop-agent>\"")
    add_dependencies(test_agent_lost qiftop-agent)

    qiftop_add_test(test_check_qiftop test_check_qiftop.cpp)
    target_link_libraries(test_check_qiftop PRIVATE qiftoplib Qt6::DBus)
    target_compile_definitions(test_check_qiftop PRIVATE
        "CHECK_QIFTOP_BINARY=\"$<TARGET_FILE:check_qiftop>\"")
    add_dependencies(test_check_qiftop check_qiftop)
    # These own the agent's name on the session bus.
    set_tests_properties(test_agent_integration test_agent_lost test_check_qiftop PROPERTIES
        RESOURCE_LOCK qiftop-agent-bus-name)
endif()

# Tier-2 attribution integration harness. OFF by default — requires root,
# CAP_NET_ADMIN+CAP_SYS_ADMIN, and a working container runtime. Enable
# explicitly via scripts/integration-test.sh or the integration.yml CI.
option(QIFTOP_BUILD_ATTRIBUTION_INTEGRATION
       "Build per-runtime attribution integration tests (requires docker/podman/k3d/crio at runtime)" OFF)
if(QIFTOP_BUILD_ATTRIBUTION_INTEGRATION)
    add_subdirectory(integration/attribution)
endif()

# Tools to measure how often the BSD backend names short-lived processes; see
# tests/integration/bsd/measure.py. Needs root and a second host, so not a test.
option(QIFTOP_BUILD_BSD_MEASURE "Build the BSD short-lived-process measuring tools" OFF)
if(QIFTOP_BUILD_BSD_MEASURE AND QIFTOP_PLATFORM STREQUAL "bsd")
    enable_language(C)
    add_executable(qiftop-short-client integration/bsd/short-client.c)
    add_executable(qiftop-flow-probe integration/bsd/flow-probe.cpp)
    target_include_directories(qiftop-flow-probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(qiftop-flow-probe PRIVATE qiftoplib)
endif()
