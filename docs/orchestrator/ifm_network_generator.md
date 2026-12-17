# Generated information-flow networks

`ifm_generate_network` turns a cyber graph into a reproducible queueing network before a simulation starts. The
orchestrator continues to consume an ordinary `cyber_config.json`; generation adds no work to its message hot path.
The reference of every option is [ifm_configuration.md](ifm_configuration.md).

## Generate a network

Build and install the orchestrator, or build only the tool while developing:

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

The tests (`make ifm-tests`) instantiate every generated delay and drop description through the same registries used by
`NetworkGraph`, and CI builds the complete orchestrator plus bundled and plugin model routes. The generated 4Bus
example was also run in the orchestrator, see [4Bus example](#4bus-example).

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
`message_size_bytes` in `generator.traffic` (default 64, the default of a queue) is the size of a message on the links
whose profile gives none. It is written in the queue of such a link when the link carries declared traffic, so that
the queue serves the messages the tool sized it for.
The orchestrator emits the messages of a coupling step at one instant. With `coupling_step`, the tool therefore also
raises the buffers (`max_backlog_seconds`, `max_queue_messages`, `max_queue_bytes`) that could not hold the messages of
one step arriving at once: an element loaded to 70 % of its capacity receives 0.7 s of work every second, and a
shorter buffer would lose the end of every batch. The report lists each change under `adjusted_for_load`, with the
value that was drawn. Without `coupling_step` the sources are taken as steady streams and the buffers stay as drawn.
Traffic sizing requires the undirected cyber graph to be a tree (a star is a valid tree): every source must have one
unambiguous route to the selected sink.

### Backup path

A link rule or a link hint may give the link a backup path
([configuration reference, section 3.1](ifm_configuration.md#31-backup-path)) with `backup_type`, a link profile, and
`backup_switchover`, in seconds:

```json
{"generator": {"link_profiles": [{"fromtype": "RTU", "totype": "ARP", "profile": "wan_iec104",
                                  "backup_type": "radio_narrowband", "backup_switchover": 5}]}}
```

```json
{"from": "S1", "fromtype": "RTU", "to": "A1", "totype": "ARP", "link_type": "wan_iec104",
 "backup_type": "satellite_vsat", "backup_switchover": 2}
```

The hint of a link that names a `backup_type` gives its backup; otherwise the rule that gives the link its profile
does, and a link whose profile comes from its own hint or from the default profile has no backup from a rule. Both
keys are needed: one without the other, a `backup_switchover` that is negative or not finite, or an unknown profile is
refused. A backup hint on a link that gets no profile (no `link_type`, no rule, no `default_link_profile`) is refused
too, with these three ways to give it one. The backup is drawn from its profile with draws of its own, so it changes nothing in the draws of the link and
of the other elements. With `generator.traffic` it is sized for the traffic of the link by the same rules as the link
(capacity, buffers, steady state), and the changes are listed under `adjusted_for_load` with ` (backup)` after the
name of the element. The block is written on both directions of the link, under `backup`, and the backup profile is
counted under `profiles` in the report. For each loaded direction, the report row of the link has a `backup` entry
with its `profile`, `switchover`, and, when the backup's queue can be analysed, its `service_seconds`, `utilisation`
and `mean_seconds` when it carries the traffic of the link; the summary gives the highest of these utilisations as
`highest_backup_utilisation`. A direction described in `links_characteristics` is left as given. The other direction
of that link has a generated backup only if the direction given by hand has a `backup` of its own: a link has a
backup both ways or not at all.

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
`outage` aliases), `flapping`, `periodic_outage`, `packet_loss`, and `clear`. Queue patterns are `ddos`/`flood`,
`pulsed_flood`, `stall`, `degraded_capacity`, `latency`, and `clear`. `delay` and `duration` are relative to command
activation. Section 7.2 of [the configuration reference](ifm_configuration.md) gives their parameters.

Drop patterns layer over the existing loss/outage process and restore it when they end. Queue patterns preserve queue
contents and restore nominal capacity or latency. Queue patterns that change different parameters act together (a
`stall` during a `ddos`, a `latency` with either). Applying two queue patterns that change the same parameter uses the
most recently applied schedule; use `clear` before replacing a long-running pattern when that ordering is not wanted.
A DDoS pattern controls `background_load`; do not combine it with a separately configured background-load trajectory
unless replacing that trajectory is intended.

## Steady state

A network generated as above is simulated message by message. Since the orchestrator emits the messages of a coupling
step at one instant, its delays with no contingency are those of the batches (the `one_step_of_batches_seconds` of the
report), not the mean times of the report.

With `"steady_state": true` in `generator.traffic` (which then needs `coupling_step`), every loaded generated queue is
written with `coupling_step`, and with its load as `offered_messages_per_second` when its wait has a closed form: an
exponential service without shift, or a constant link rate with one message size on one server. The generator asks
the queue itself, so the elements it counts in steady state are those the queue runs in steady state. Such an element draws
its delays from the steady state, so a run with no contingency reproduces the mean times of the report, and it is
simulated, with arrivals spread over the step, only while a flood or a reduced capacity acts on it
([ifm_queueing.md](ifm_queueing.md), section 1.7). The other loaded generated queues are simulated with spread
arrivals. Every pattern can still be sent to every element.

The report gives `steady_state_elements` and `simulated_elements` in its summary, and lists under `left_as_given` the
loaded elements described in the input, which the generator does not touch; the tool prints the three counts. The two
counts are of queues: the queue of a backup counts as one more, next to the queue of its link. Without
the option, the generated file and the report are unchanged.

## Real-time gate

Run the French-scale benchmark before and after hot-path changes:

```bash
cmake --build build-orchestrator --target ifm_bench_national   # configured with -DORCHESTRATOR_BUILD_TESTS=ON
./build-orchestrator/ifm-models/tests/ifm_bench_national tree-queue 10
./build-orchestrator/ifm-models/tests/ifm_bench_national tree-queue-steady-flood 10
./build-orchestrator/ifm-models/tests/ifm_bench_national star-queue-live-flood 10
./build-orchestrator/ifm-models/tests/ifm_bench_national star-queue-scada-messages 10
```

It models 6,000 RTUs and 500,000 messages per simulated second. Each scenario must remain below 1 CPU second per
simulated second on one core; CI runs a short smoke of the tree and live-DDoS cases. Buffers measured in seconds or
bytes are preferred on heavily shared elements. Message-count buffers are exact but require ranked arrival/departure
state and are the costliest case.

Measured on an AMD Ryzen 9 9900X (release build, 10 simulated seconds):

| Scenario | CPU time | Memory |
|---|---:|---:|
| one generated-style queue per RTU (`star-queue`) | 0.007 CPU s/s | 1.0 MB |
| shared tree queues (`tree-queue`) | 0.030 CPU s/s | 2.1 MB |
| the same tree in steady state (`tree-queue-steady`) | 0.015 CPU s/s | 0.1 MB |
| steady state, 600 links flooded by live command (`tree-queue-steady-flood`) | 0.017 CPU s/s | 5.9 MB |
| named live DDoS on 600 links | 0.008 CPU s/s | 3.6 MB |
| shared SCADA message-count buffer (worst measured case) | 0.125 CPU s/s | 11.7 MB |

`tree-queue-messages` measured 0.087 CPU s/s and 25.2 MB. The `combined` Gilbert-Elliott plus outage/repair drop
function used by generated WAN profiles measured 77.1 million element applications/s (13.0 ns/message), versus roughly
2.5 million element applications/s for 500,000 messages crossing five elements. These microbenchmarks exclude
orchestrator routing, logging and publication, so `< 1` is a necessary model gate rather than a complete end-to-end
capacity guarantee.

## 4Bus example

The 4Bus example (100 simulated seconds, `[information_flow_model] seed = 20261115`), with the
network generated from [cyber_config_generator.json](examples/4Bus/cyber_config_generator.json) (generator seed
20261204) and the scheduled patterns of [scenarios_patterns.json](examples/4Bus/scenarios_patterns.json):

```bash
ifm_generate_network docs/orchestrator/examples/4Bus/cyber_config_generator.json -o cyber_config_generated.json
# config.toml: cyber_config_file = "cyber_config_generated.json", scenario_file = "scenarios_patterns.json"
```

- **The generated file loads as it is**, and two runs give identical delivery times for every message.
- **Router failure** (`major_router_failure` on `ARP_1` at t = 30 s for 20 s): no message sent by substations 1 and 2
  between t = 30 and 50 s arrives, substations 3 and 4 are not affected, and a general interrogation is sent for the
  paths through `ARP_1` when it comes back at t = 50 s.
- **DDoS** (`ddos` on `ARP_2` to `SCADA` at t = 60 s, 150 % of the capacity within 5 s, for 20 s): the largest delay
  of substations 3 and 4 goes from 0.18 s to 0.25 s during the ramp and to 0.63 s for the messages sent at t = 65 s;
  the buffer of the link (0.71 s of work) is then full and their messages are lost until the flood ends at t = 80 s.
  About half of the messages sent at t = 80 s arrive, 0.81 s later, and the delays are back to 0.18 s for the messages
  sent from t = 81 s. A buffer kept full by a flood above the capacity loses every message that arrives: this is the
  behaviour of the `queue` function described in [ifm_queueing.md](ifm_queueing.md).
- **Unstable equipment** (`flapping` on `substation_1` at t = 75 s, then `clear` at t = 92 s): four outages, a general
  interrogation at each of the four recoveries, and the complete flow from the `clear` on.

The same patterns sent live on the Game Master interface during a session at real-time pace
(`Orchestrator/ifm-models/tests/live_gm_driver.py`, plan `patterns`, empty scenario file) are accepted and give the
same behaviour. Until the first command the two runs are identical message for message. A live command takes effect
at the simulated instant at which it arrives, so its window starts at that instant, and the outages of `flapping` are drawn again at each application. A pattern sent in the wrong place is
refused with the reason: `Pattern 'ddos' acts on the queue of an element: send it as "delay_function", not
"drop_function"`, and `Pattern 'ddos' needs an element with a "queue" delay function`.

## Where the profile ranges come from

Each profile states its basis (`ifm_generate_network --profiles`, field `basis`), separating what was read in a
source from rules of thumb. The sources read are vendor application notes, field reports and requirement surveys;
no IEC or IEEE standard text was consulted, so figures attributed to a standard are as reported by these sources.

| Profile | Read in a source | Rule of thumb |
|---|---|---|
| `station_bus`, `ethernet_switch` | 100 Mbit/s or 1 Gbit/s; switching of 4 to 10 µs plus store and forward (11 µs for 64 bytes to 127 µs for 1518 bytes at 100 Mbit/s); network share of the 3 ms trip transfer time well under 1 ms [1][2][3] | frame sizes, loss rate |
| `process_bus` | 4000 or 4800 frames/s per merging unit, 984-bit frames, queuing of 15 to 123 µs with 12 merging units [2][3] | loss rate |
| `wan_iec104` | 9.6 to 100 kbit/s per site, SCADA latency within 100 to 250 ms, availability of 99 to 99.999 % [4][5]; loss of 1e-6 harmless and 1e-4 unusable on MPLS [6]; APDU of at most 253 bytes [7] | channel rates, bytes on the wire, burst and repair times |
| `serial_iec101` | 100 to 9600 bit/s on V.24, up to 64 kbit/s on X.24/X.27 [8]; power-line carrier often below 20 kbit/s, scan cycles of 2 to 4 s [4] | frame sizes, error bursts, repair times |
| `wan_iccp` | MMS messages of at most 8000 bytes [9] | rates, report sizes, latency, availability |
| `cellular_lte` | 0.2 to 0.3 % of datagrams lost on a private network [10]; 99.4 % of messages within 10 s on public LTE [11] | rates, latency, burst and outage lengths |
| `satellite_vsat` | about 500 ms round trip, availability of about 99 %, weather outages of seconds to minutes [12] | rates, loss in fades |
| `radio_narrowband` | none opened: 9.6 to 60 kbit/s in 12.5 kHz and up to 120 kbit/s in 25 kHz are vendor figures seen in search results | loss, burst and outage lengths |
| `rtu_gateway` | processing cycle of 2 to 2.5 ms on protection devices [3] | 0.5 to 5 ms per message, repair times |
| `router`, `scada_front_end`, `control_centre_lan` | none | all values |

[1] [SEL technical paper 104201](https://selinc.com/api/download/104201) ·
[2] [Siemens RUGGEDCOM note on latency in switched networks](https://support.industry.siemens.com/cs/attachments/94772587/94772587_RUGGEDCOM_Latency_switched_Network_en.pdf) ·
[3] [SEL technical paper 136423](https://selinc.com/api/download/136423) ·
[4] [US DOE, Communications requirements of smart grid technologies](https://www.energy.gov/gc/downloads/communications-requirements-smart-grid-technologies) (requirements stated by utilities) ·
[5] [ITU-R Report M.2533](https://www.itu.int/dms_pub/itu-r/opb/rep/R-REP-M.2533-2023-PDF-E.pdf) ·
[6] [University of Strathclyde repository, item 85798](https://strathprints.strath.ac.uk/85798/) ·
[7] [IEC 60870-5-104 interoperability guide of a driver vendor](https://support.ptc.com/help/kepware/drivers/en/kepware/drivers/IEC608705104/IEC_60870-5-104_Interoperability_Guide.html) ·
[8] [IEC 60870-5-101 compatibility list of a SCADA vendor](https://www.winccoa.com/documentation/WinCCOA/latest/en_US/Treiber_IEC/iec_101_compatibility.html) ·
[9] [EPRI report TR-113652](https://restservice.epri.com/publicdownload/TR-113652/0/Product) ·
[10] [arXiv:2205.08502](https://ar5iv.labs.arxiv.org/html/2205.08502) ·
[11] [University of Stuttgart, field-test-based comparison of LTE and PLC](https://www.ieh.uni-stuttgart.de/dokumente/publikationen/2020_09_Frueh_Field-Test-based-comparison-of-LTE-and-PLC.pdf) ·
[12] [SEL technical paper 3407](https://selinc.com/api/download/3407)

The ranges are starting points: calibration against the target network remains necessary.
