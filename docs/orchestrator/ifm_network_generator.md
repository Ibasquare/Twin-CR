# Generated information-flow networks

`ifm_generate_network` turns a cyber graph into a reproducible queueing network before a simulation starts. The
orchestrator continues to consume an ordinary `cyber_config.json`; generation adds no work to its message hot path.

## Generate a network

Build and install the orchestrator, or build only the standalone test project while developing:

```bash
cmake -S Orchestrator -B build-orchestrator -G Ninja
cmake --build build-orchestrator --target ifm_generate_network

build-orchestrator/ifm-models/ifm_generate_network \
  docs/orchestrator/examples/4Bus/cyber_config_generator.json \
  -o cyber_config.json --report network-report.json
```

The input contains the usual `links` and a `generator` object. `generator.seed` is mandatory unless `--seed` is
provided. Every random draw is derived from the seed, element name and parameter path, so rerunning with the same
input is byte-for-byte reproducible and adding one element does not change existing elements.

The generated file removes `generator` and link hints. It contains explicit `links_characteristics` and
`nodes_characteristics`, plus `_generated` provenance. Commit or archive that generated file with experiment results.

The standalone tests instantiate every generated delay and drop description through the same registries used by
`NetworkGraph`, and CI builds the complete orchestrator plus bundled and plugin model routes. Loading a generated file
through a running `NetworkGraph` is an integration check rather than a standalone one: it also needs the orchestrator
singleton configuration and the simulation services (NATS, ClickHouse and a simulator). Run the generated 4Bus file
in that stack before using changed local profiles for an experiment; the checked-in stochastic and queueing 4Bus
examples provide the existing end-to-end reference.

## Link and node hints

A link can carry a `link_type` that names a built-in or user-defined profile:

```json
{"from": "A", "fromtype": "ARP", "to": "SCADA", "totype": "SCADA", "link_type": "wan_iccp"}
```

`profile` remains accepted as a compatibility alias. Supplying different values in `link_type` and `profile` is an
error. More general rules belong in `generator.link_profiles` and `generator.node_profiles`; an explicit link hint
wins, followed by a name rule, a node-type rule, and then the default profile.

List built-in profiles with:

```bash
ifm_generate_network --profiles
```

Current link profiles cover station/process buses, IEC 104 and ICCP WANs, legacy serial telecontrol, LTE, satellite,
and narrowband radio. Node profiles cover switches, routers, RTU gateways and SCADA front ends. Their ranges are
engineering starting points, not calibrated truth: replace or extend them with measured values for a specific grid.

With `generator.traffic`, the tool sizes generated queues to stay below `max_utilisation` and reports element load,
utilisation, M/G/1 or M/M/c mean delay, and coupling-step burst time. A non-queue or time-varying function is reported
as unanalysable; path summaries are withheld rather than silently treating it as zero delay.
Traffic sizing requires the undirected cyber graph to be a tree (a star is a valid tree): every source must have one
unambiguous route to the selected sink.

## Game Master contingency patterns

The generated network uses the same live `change_network_characteristics` command as a hand-written network. A
trainer can send a short named pattern instead of restating a full model:

```json
{"drop_function": {"type": "pattern", "pattern": "major_router_failure", "duration": 120}}
```

```json
{"delay_function": {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "ramp": 5, "duration": 60}}
```

Drop patterns are `failure` (including `major_router_failure`, `router_failure`, `node_failure`, `link_failure` and
`outage` aliases), `flapping`, `packet_loss`, and `clear`. Queue patterns are `ddos`/`flood`,
`degraded_capacity`, `latency`, and `clear`. `delay` and `duration` are relative to command activation.

Drop patterns layer over the existing loss/outage process and restore it when they end. Queue patterns preserve queue
contents and restore nominal capacity or latency. Applying two queue patterns that change the same parameter uses the
most recently applied schedule; use `clear` before replacing a long-running pattern when that ordering is not wanted.
A DDoS pattern controls `background_load`; do not combine it with a separately configured background-load trajectory
unless replacing that trajectory is intended.

## Real-time gate

Run the French-scale benchmark before and after hot-path changes:

```bash
./build-ifm-tests/bench_national tree-queue 10
./build-ifm-tests/bench_national star-queue-live-flood 10
./build-ifm-tests/bench_national star-queue-scada-messages 10
```

It models 6,000 RTUs and 500,000 messages per simulated second. Each scenario must remain below 1 CPU second per
simulated second on one core; CI runs a short smoke of the tree and live-DDoS cases. Buffers measured in seconds or
bytes are preferred on heavily shared elements. Message-count buffers are exact but require ranked arrival/departure
state and are the costliest case.

Measured on 2026-12-04 on an AMD Ryzen 9 9900X (release build, 10 simulated seconds):

| Scenario | Before final integration | After | Memory after |
|---|---:|---:|---:|
| one generated-style queue per RTU (`star-queue`) | 0.007 CPU s/s | 0.007 CPU s/s | 0.6 MB |
| shared tree queues (`tree-queue`) | 0.058 CPU s/s | 0.056 CPU s/s | 1.7 MB |
| named live DDoS on 600 links | 0.008 CPU s/s | 0.008 CPU s/s | 3.2 MB |
| shared SCADA message-count buffer (worst measured case) | 0.229 CPU s/s | 0.226 CPU s/s | 10.5 MB |

`tree-queue-messages` measured 0.148 CPU s/s and 25.0 MB. The `combined` Gilbert-Elliott plus outage/repair drop
function used by generated WAN profiles measured 77.1 million element applications/s (13.0 ns/message), versus roughly
2.5 million element applications/s for 500,000 messages crossing five elements. These microbenchmarks exclude
orchestrator routing, logging and publication, so `< 1` is a necessary model gate rather than a complete end-to-end
capacity guarantee.

The profile ranges are based on the protocol limits and measurement classes summarized by IEC 61850-5/8-1/9-2,
IEC 60870-5-101/104, IEC 60870-6 (TASE.2/ICCP), and the utility-network measurements referenced in the corresponding
profile's `basis` field. Calibration against the target network remains necessary.
