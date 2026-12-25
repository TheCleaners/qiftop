# libqiftop — the qiftop data facility

`libqiftop` is the shared library (Qt Core, Network and DBus) that carries everything
qiftop knows about network traffic *except the GUI*. It exists so the same
data plane can feed many frontends and tools — not just the Qt app.

It ships as two packages:

| Package (deb / rpm)              | Contents                                            |
|----------------------------------|-----------------------------------------------------|
| `libqiftop0` / `qiftop-libs`     | the runtime `.so` (SONAME `libqiftop.so.0`)         |
| `libqiftop-dev` / `qiftop-devel` | headers, CMake config, pkg-config                   |

No Qt Widgets dependency, so it runs headless (over SSH, in a container, in
a daemon). `qiftop` (GUI) and `qiftop-agent` both link it.

## The data plane

```
                    ┌─────────────── libqiftop ───────────────┐
 qiftop-agent  ──DBus──▶  DBusNetworkMonitor    InterfaceAggregator ─┐
 (system bus)            DBusConnectionMonitor   ConnectionAggregator │
                              (source)              (batch + stream)  │
                                                        │             │
                          util/ConnectionFilter  ◀──────┤        consumer
                          util/Units (IEC fmt)          │        (your code)
                          util/Exporter (JSON/CSV) ◀────┘             │
                          dbus/Types (DTOs / wire) ───────────────────┘
```

* **Source** — `DBus{Network,Connection}Monitor` subscribe to the agent's
  `org.qiftop.NetworkAgent1` signals and re-emit `statsUpdated` /
  `connectionsUpdated`, with the time the counters were read, which the
  aggregators use for rates. Connect the signal straight to the aggregator slot
  (or forward both arguments), and check `hasRates()` before trusting a rate:
  it is false until two snapshots could be compared.
  Call `setDesiredIntervalMs()` again every few seconds (the examples use 4 s):
  the agent forgets the interval after 10 s and pauses after 60 s without calls.
  (The library binary also contains the in-process capture code the frontends
  fall back to, hence its libnl / libnetfilter_conntrack / libbpf dependencies;
  its headers aren't installed. Consumers stream from the agent.)
  `DBusConnectionMonitor` also re-emits the agent's deep-pass
  `AttributionChanged` patches on `connectionsAttributionRefined` (an
  attribution-only delta — feed it to the aggregator, never into rate math),
  and exposes `setDesiredAttributionEagerness()` /
  `attributionEagernessChanged()` so a consumer can dial the agent's runtime
  attribution effort (both gated on the `attribution-eagerness-hints` /
  `attribution-async-refinement` capability tokens; no-ops otherwise).
* **Aggregators** — `InterfaceAggregator` / `ConnectionAggregator` are plain
  `QObject`s that own the derived view: per-interface and per-flow rates,
  the 3-layer EMA rate-smoothing pipeline, UDP peer-aggregation, direction
  inference, the adaptive throughput reference, DNS hostnames, stale-flow
  retention. They are simultaneously:
    - **batch** — query `rows()` / `rowAt(i)` for the current snapshot;
    - **stream** — connect to their change signals (`rowsChanged`,
      `rowsUpdated`, `rowsInserted`/`Removed`, `didReset`) for deltas.
  `ConnectionAggregator::applyAttributionPatch()` applies a deep-pass
  refinement (wire it to the monitor's `connectionsAttributionRefined`) so
  process/container/chain/reason update in place without disturbing rates.
* **Filter** — `qiftop::filter` (the `proto:tcp and rate>1M`
  mini-language) evaluates against a `Context` built from a `Connection`,
  so any consumer can filter without re-implementing the grammar.
* **Format** — `util::Exporter` serialises any `Exportable` (the models, or
  your own) to JSON / CSV with the security hardening (CSV formula
  injection, quint64-as-string) baked in. `util::formatBytes` /
  `formatByteRate` give the IEC unit strings.
* **DTOs** — `dbus/Types.h` is the wire contract; consumers that talk to
  the agent directly (or replay captures) use the same structs.

## Wiring a consumer

The whole pattern is "source → aggregator → serialise", on a
`QCoreApplication` event loop. See `examples/ndjson-stream/` for a ~100-line
consumer that turns the agent's live stream into NDJSON on stdout:

```cpp
auto *mon = new DBusNetworkMonitor(/*session=*/false, &app);
auto *agg = new InterfaceAggregator(&app);
QObject::connect(mon, &NetworkMonitor::statsUpdated,
                 agg, &InterfaceAggregator::updateStats);
QObject::connect(agg, &InterfaceAggregator::rowsChanged, &app, [agg]{
    /* serialise agg->rows() to NDJSON / Prometheus / an alert rule */
});
mon->start();
```

Call `setDesiredIntervalMs()` every few seconds as the examples do, or the
agent stops polling after a minute. Connect `ConnectionMonitor::permissionDenied`
as well: an agent that may not read the connection table sends empty lists.
UDP flows are combined by peer (port 0) unless you call
`ConnectionAggregator::setUdpAggregateByPeer(false)`, and for ICMP `Endpoint::port`
is the echo id (`l4proto::hasPorts()` tells).

Build against it with either:

```cmake
find_package(qiftop REQUIRED)
target_link_libraries(my_tool PRIVATE qiftop::qiftop)
```

or `pkg-config --cflags --libs qiftop`. The headers need C++20: CMake sets it
through the target, with pkg-config add `-std=c++20` yourself.

## Target use cases

The facility is designed so each of these is a thin consumer, not a fork.
Shipped examples live under [`examples/`](../examples) (standalone
`find_package(qiftop)` projects):

1. **NDJSON / line-oriented CLI** — `examples/ndjson-stream` (interfaces) and
   `examples/ndjson-connections` (per-flow, with process/container
   attribution). Pipe live data into `jq`, a log shipper, `awk`, etc.;
   `--once` gives a batch snapshot for cron/scripts.
2. **Prometheus / OpenMetrics exporter** — `examples/prometheus-exporter`:
   serves `/metrics` (interface byte counters + per-container/process rate
   gauges) so alerting ("incessantly hogging" via a PromQL `for:` clause) is
   delegated to Prometheus/Alertmanager — no new ecosystem to learn.
3. **Snapshot export** — `examples/snapshot-export`: one-shot CSV/JSON dump of
   the current flow table via `util::exporter`.
4. **Top-talkers CLI** — `examples/top-talkers`: a headless `iftop -t`-style
   printer over the aggregator + IEC rate formatter.
5. **Alerting daemon** (planned) — evaluate the filter mini-language against
   the stream; fire on `rate>X`, a new container talking out, etc. See
   the v0.3 alerting design.
6. **Language bindings** — Python / Rust over a future stable C ABI
   (`extern "C"` shim) wrapping the DTOs + aggregators. Deferred, but the
   library is kept binding-friendly (plain value types, no Widgets).
7. **Embedding** — any Qt app that wants live traffic data without the
   qiftop UI links the aggregators directly.
8. **Alternative frontends** — the ncurses `nqiftop` is the first
   non-Qt-Widgets frontend; it reuses the aggregators wholesale.

## Stability

Pre-1.0 the ABI is **unstable** — the CMake `find_package` config requires
an *exact* version match (`find_package(qiftop 0.4.0)`, not `0.4`), and the SONAME is `libqiftop.so.0`. The durable
cross-process contract is the **DBus wire format** (`org.qiftop.NetworkAgent1`,
see `AGENTS.md §4`), not the C++ ABI. Treat the C++ API as "recompile your
consumer against each qiftop release" until 1.0.

## Future: `libqiftop-core`

The pure-logic subset (DTOs, the filter mini-language, unit formatters, the
aggregation/EMA helpers) has no Network/DBus dependency and is kept in a
self-contained seam so it can graduate to a separate `libqiftop-core`
package if a consumer wants the logic without the DBus client (e.g. a
`/proc`-reading exporter, or pure bindings). Not split today — the current
consumers all want the full source→aggregate→format stack.
