# Information flow model: configuration reference

Every option of the information flow model in one place: where it is set, its syntax, and the page that explains the
model behind it. The other pages go into the models themselves:

- [README.md, section 4.4](README.md#44-cyber-configuration): the cyber graph, node types, the general interrogation (CG);
- [ifm_stochastic_processes.md](ifm_stochastic_processes.md): time functions, random delays, bursty loss, outages;
- [ifm_queueing.md](ifm_queueing.md): the `queue` delay function;
- [ifm_network_generator.md](ifm_network_generator.md): generated networks and contingency patterns.

## 1. Where the configuration lives

| What | Where | Section |
|---|---|---|
| Seed, plugins | `[information_flow_model]` of `config.toml` | 2 |
| Graph and baseline characteristics | cyber configuration file (`[input_files] cyber_config_file`) | 3 |
| Contingencies and live changes | `change_network_characteristics`, in the scenario file or from the Game Master | 7 |
| Generated network | input file of `ifm_generate_network` | 8 |
| Models bundled or loaded as a plugin, tools | CMake options | 9 |

The cyber configuration file holds the baseline of the network (constant characteristics). A contingency is an event
of the scenario, pushed with `change_network_characteristics`, so that it appears on the event timeline. This is a
recommendation, not a rule checked by the orchestrator.

## 2. `config.toml`

```toml
[information_flow_model]
seed = 20261115                  # optional, default 0
plugins = ["libifm_models.so"]   # optional

[input_files]
cyber_config_file = "cyber_config.json"
scenario_file = "scenarios.json" # optional
```

| Key | Default | Meaning |
|---|---|---|
| `seed` | 0 | Every element derives its random streams from this seed, its name and a stream number. Same configuration and same seed give the same results with the same standard library. |
| `plugins` | none | Shared libraries of models loaded before the cyber configuration is read (Linux, macOS). Not needed for the models bundled in the executable (section 9). |

## 3. Cyber configuration file

A JSON object with five fields; only `links` is mandatory. See [README.md, section 4.4](README.md#44-cyber-configuration).

| Field | Content |
|---|---|
| `links` | `{"from", "fromtype", "to", "totype"}`: directed links; the nodes are deduced from them |
| `links_characteristics` | characteristics of one link (`from`, `to`) |
| `links_characteristics_by_link_type` | characteristics of every link between two node types (`fromtype`, `totype`) |
| `nodes_characteristics` | characteristics of one node (`node`) |
| `nodes_characteristics_by_node_type` | characteristics of every node of a type (`type`) |

Characteristics are any of `delay_function`, `drop_function` and `corruption_functions` (a list). An element that has
an entry of its own does not receive the characteristics of its type. A function that is not given is absent: the
element does not drop, delay or corrupt. A message crossing an element goes through its drop function, then its delay
function, then its corruption functions.

## 4. Delay functions

Parameters are in seconds. Every number accepts a time function (section 6), except where noted.

| `type` | Parameters | Notes |
|---|---|---|
| `fixed` | `delay` | constant or time-varying delay |
| `gauss` | `mean`, `stddev`, `min` (default 0) | clamped at `min`; constants only |
| `normal`, `lognormal`, `gamma` | `mean`, `stddev`, `shift` | mean and deviation of the delay itself |
| `exponential` | `mean`, `shift` | |
| `uniform` | `min`, `max` | |
| `pareto` | `scale`, `alpha`, `shift` | |
| `weibull` | `scale`, `shape`, `shift` | |
| `distribution` | `distribution`: one of the distribution objects above | same as giving the type directly |
| `queue` | see below | state shared by all messages of the element; can lose messages |
| `pattern` | see section 7.2 | only in a command, on an element that has a queue |

Options common to the delay functions:

- `"fifo": true` (all but `queue` and `pattern`): a message never leaves the element before the previous one.
- `"relative_times": true`: section 6.

Details: [ifm_stochastic_processes.md, section 2.3](ifm_stochastic_processes.md#23-delay-functions).

### 4.1. `queue`

Give either `link_rate_bps` or `service_time`.

| Parameter | Default | Meaning |
|---|---|---|
| `link_rate_bps` | | rate of the link; the service time of a message is its size times 8 divided by the rate |
| `message_size_bytes` | 64 | size of a message, with `link_rate_bps` |
| `message_sizes_bytes` | none | size per class of message: `TS`, `TC`, `TVC`, `TM`, `CG`, `measurement`, `control` |
| `service_time` | | a distribution of section 4 (processing in a node), instead of a link rate |
| `service_rate_factor` | 1 | with `service_time`: the service time is divided by it (below 1 for a reduced capacity); may vary in time |
| `servers` | 1 | number of identical servers |
| `propagation_delay` | 0 | added after the service |
| `max_backlog_seconds` | unlimited | buffer in seconds of work; a message that does not fit is lost |
| `max_queue_bytes` | unlimited | the same buffer in bytes (constant link rate) |
| `max_queue_messages` | unlimited | buffer in number of messages, waiting or in service |
| `background_load` | none | load not made of simulated messages (cross traffic, flood), as a fraction of the capacity; single server |
| `fluid_step` | 0.01 | integration step of the background load |
| `history_window` | 60 | seconds of history kept |
| `offered_messages_per_second` | none | declared load: the delays are drawn from the steady state of the queue while no flood or reduced capacity acts on it |
| `coupling_step` | none | period of the orchestrator in seconds: when the queue is simulated, the arrivals of a step are spread over it |
| `update` | false | in a command: change only the listed parameters of the existing queue (`null` removes one) |
| `reset` | false | in a command: start again from an empty queue |

A full `queue` description sent by a command replaces every parameter, `offered_messages_per_second` and
`coupling_step` included; `"update": true` keeps the ones that are not listed.

Details: [ifm_queueing.md](ifm_queueing.md); steady state and spread arrivals in its section 1.7.

## 5. Drop and corruption functions

### 5.1. Drop functions

| `type` | Parameters | Element reported unavailable |
|---|---|---|
| `fixed` | `value` (true: every message is lost) | when `value` is true |
| `random` | `value`: loss probability, constant or time function | when the rate is constant and at least 0.99 |
| `gilbert_elliott` | `mean_good_duration`, `mean_bad_duration`, `p_loss_good` (default 0), `p_loss_bad` (default 1), `start_bad` (default false) | never |
| `outage_repair` | `up_duration`, `down_duration` (distributions of section 4), `first_transition_at`, `start_up` (default true) | while down |
| `combined` | `functions`: a list of drop functions | when one of them reports it |
| `pattern` | see section 7.2 | only in a command |

`"relative_times": true` is accepted by `random`, `gilbert_elliott` and `outage_repair` (section 6). An element that
becomes available again triggers the general interrogation of the paths through it.

Details: [ifm_stochastic_processes.md, section 2.4](ifm_stochastic_processes.md#24-drop-functions).

### 5.2. Corruption functions

`corruption_functions` is a list; every entry has a `type` and a `likelihood` (default 1).

| `type` | Parameters |
|---|---|
| `NoCorruption` | |
| `RandomNoiseMeasurementCorruption`, `RandomNoiseControlCorruption` | `noise_min`, `noise_max` |
| `ZeroOutMeasurementCorruption` | `zero_value` |
| `ShiftMeasurementCorruption` | `shift_value` |
| `InvertControlCorruption` | `invert_factor` |

## 6. Time functions and relative times

Where a delay or drop function takes a number, it also takes a function of the simulation time:

```json
{"type": "step",     "time": 300, "before": 0.0, "after": 0.3}
{"type": "ramp",     "start": 100, "end": 160, "from": 0.1, "to": 2.0}
{"type": "linear",   "times": [0, 60, 120], "values": [0.1, 1.0, 0.1]}
{"type": "hold",     "times": [60, 120], "values": [0.0, 0.5, 0.0]}
{"type": "periodic", "period": 3600, "phase": 0, "interpolation": "hold", "times": [1800], "values": [0.0, 0.2]}
```

With `"relative_times": true` at the top of a delay or drop function, every instant (`time`, `start`, `end`, `times`,
`phase`, `first_transition_at`) is counted from the moment the function takes effect; durations are not shifted.

Details: [ifm_stochastic_processes.md, section 2.2](ifm_stochastic_processes.md#22-time-varying-parameters).

## 7. Commands

### 7.1. `change_network_characteristics`

In the scenario file (with `t_start`) or sent by the Game Master. `links` and `nodes` select the elements;
`delay_function`, `drop_function` and `corruption_functions` take the same objects as the cyber configuration file and
are given at the top level of the command.

```json
{"t_start": 30, "command": "change_network_characteristics",
 "links": [{"from": "ARP_1", "to": "SCADA"}], "nodes": [],
 "drop_function": {"type": "random", "value": 0.2}}
```

A function with an unknown `type` is refused with the list of the available types, and an invalid parameter with the
reason. A `queue` given to an element that already has one keeps its backlog (`update`, `reset`: section 4.1). The getters
`get_link_characteristics`, `get_node_characteristics` and `get_path_characteristics` return the characteristics of an
element or of a path.
See [README.md, sections 4.3.5 and 4.3.6](README.md#435-communication-network-property-change).

The DSL sets the constant `fixed` and `gauss` delays and the `fixed` and `random` drops; the other functions are set
with this command.

### 7.2. Patterns

A pattern is a short named contingency sent in place of a full function. `delay` (default 0) and `duration` (default:
until cleared) are in seconds from the moment the command takes effect.

| Sent as | `pattern` | Parameters | Effect |
|---|---|---|---|
| `drop_function` | `failure` (aliases `router_failure`, `major_router_failure`, `node_failure`, `link_failure`, `outage`) | | every message lost, element unavailable |
| `drop_function` | `flapping` | `mean_up` (default 20), `mean_down` (default 5) | alternating outages |
| `drop_function` | `periodic_outage` | `down`, `period` (mandatory), `cycles` | out of service for `down` seconds at the start of every `period`, element unavailable meanwhile |
| `drop_function` | `packet_loss` | `rate` (mandatory, in ]0, 1]), `mean_burst` | random or bursty loss |
| `delay_function` | `ddos` (alias `flood`) | `intensity` (default 1.5), `ramp` (default 5), `recovery` | background load of the queue, as a multiple of its capacity; single server |
| `delay_function` | `pulsed_flood` (alias `pulsed_ddos`) | `period` (mandatory), `duty` (default 0.5), `intensity` (default 3), `ramp` (default 0) | background load of the queue in bursts: `intensity` times its capacity for a share `duty` of every `period`; single server |
| `delay_function` | `stall` | `duration` (mandatory) | the queue forwards nothing, keeps what it receives and delivers it from the end on |
| `delay_function` | `degraded_capacity` | `factor` (mandatory), `extra_delay`, `recovery` | link rate multiplied by `factor`, or service rate for a queue described by `service_time` |
| `delay_function` | `latency` | `extra_delay` (mandatory), `recovery` | added propagation delay |
| either | `clear` | | removes the patterns of the element |

```json
{"command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
 "drop_function": {"type": "pattern", "pattern": "major_router_failure", "duration": 120}}
```

A drop pattern is laid over the drop function of the element and gives it back when it ends. A delay pattern acts on
the queue of the element and is refused on an element without a queue. It changes some parameters of the queue and
gives them back when it ends or is cleared: the link rate, the propagation delay, or the background load of the queue
itself. These must then be constants in the description of the queue.

While a drop pattern is on an element, `get_node_characteristics` and `get_link_characteristics` return the pattern as
its `drop_function`, with the description of the function it is laid over under `over`. After `clear`, they return
that description again.

`clear` acts on the elements listed in the command. To end the patterns of the whole network, send
`clear_network_contingencies`: every node and every link gets its own functions back, and an element without a pattern
is left as it is.

```json
{"command": "clear_network_contingencies"}
```

`periodic_outage` is an outage that returns on a schedule, where `flapping` draws its times in and out of service at
random. It ends after `cycles` outages, or after `duration` (the outage in progress is cut; giving both is refused), or
at `clear`. The element is reported unavailable during each outage, so a general interrogation follows each return.

`ddos` rises to its `intensity` over `ramp` seconds, at most half of its `duration`, stays there, and ends at once: a
slow ramp with a plateau is a `ddos` with a long `ramp`.

`pulsed_flood` starts a burst every `period` seconds. A burst lasts `duty` times the period, in ]0, 1[, and rises over
`ramp` seconds, at most the length of a burst. The queue fills during a burst and drains during a gap, so messages are
delayed or lost in waves. With a `duration` the last burst is cut at the end, and at most 1000 bursts fit. Without a
`duration` the bursts repeat until `clear`, and a `delay` is refused. A burst and a gap last at least the `fluid_step`
of the queue. `ddos` and `pulsed_flood` both set the background load of the queue: the one sent last replaces the
other.

`recovery` (seconds, default 0) is the time that `ddos`, `degraded_capacity` and `latency` take to come back to normal
after their `duration`: the load of the flood, the rate of the queue and the added delay go back linearly over that
time instead of at once, as with a router that reconverges or a link that renegotiates. It needs a `duration`. `clear`
still restores the element at once. On a queue in steady state the element stays simulated until the load or the rate
is back.

`stall` is an interruption with buffering. For `duration` seconds no message leaves the element, and the messages
that arrive wait in its queue. From the end of the stall they are served in their order, at the rate of the queue,
ahead of the messages that arrive then. `failure` loses every message instead, and `latency` delays each message by
the same time. What the buffer of the queue cannot keep is lost:

- with `max_queue_messages`, the messages beyond that number;
- with `max_backlog_seconds` or `max_queue_bytes`, a message for which the wait until the end of the stall, added to
  the work queued ahead of it, exceeds the buffer. A stall longer than such a buffer loses what arrives more than the
  buffer before its end;
- without a buffer limit, nothing.

A message that is still being served when the stall starts, or that arrives in its first two `fluid_step`s, comes out
at its end without being served again. A message that the element processed before it received the command keeps its
delivery time. A stall cannot be shortened: `clear` removes the pattern, but the messages held keep their delivery time
and the next ones wait behind them. `stall` needs a queue with one server and a `duration` of at least two
`fluid_step`s. It sets the background load and the propagation delay of the queue, so it replaces a `ddos`, a
`pulsed_flood` or a `latency` on the same element.

Details: [ifm_network_generator.md](ifm_network_generator.md#game-master-contingency-patterns).

A link of the model is the path of the information between two nodes, not one line: several routers and lines may
carry it. The loss of one of them is therefore a contingency of the link, and its effect depends on what remains under
the link. With no other path, every message is lost (`failure`). With another path, the messages are lost during the
switchover, then arrive later: a `failure` limited to the switchover, sent together with a `latency` for the whole
contingency. When the other path has less capacity, `degraded_capacity` replaces `latency`: the rate of the queue is
multiplied by `factor`, so the delay grows with the traffic and messages are lost once the buffer is full.

```json
{"command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_2", "to": "SCADA"}],
 "drop_function": {"type": "pattern", "pattern": "router_failure", "duration": 5},
 "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.3, "duration": 120}}
```

A link has one direction: the command above is repeated for the link from `SCADA` to `ARP_2` to act on both.

A command applies its functions to all its elements at the same instant. A contingency that moves from one element to
the next (a failure that spreads, a maintenance along a corridor) is sent as one command per element, each with a later
start: its `t_start`, or the `delay` of the pattern.

```json
{"command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
 "drop_function": {"type": "pattern", "pattern": "failure", "duration": 60}}
{"command": "change_network_characteristics", "nodes": ["ARP_2"], "links": [],
 "drop_function": {"type": "pattern", "pattern": "failure", "delay": 20, "duration": 60}}
```

In Argus, the Game Master applies these patterns from the IFL viewer: select a node or a link, choose an entry of the
**Contingency** list, fill in its parameters and press **Apply**. On a link, the list offers the router outage with
traffic rerouted (with a capacity factor for the backup path: 1 keeps the capacity) and with no backup path, applied
to both directions unless **Both directions** is unticked; on a node, the outage of the node with and without a
backup. The other entries are the patterns of the table above, one by one; those that take a `recovery` have a
**Recovery** field. **Clear all**, in the bar of the viewer, sends `clear_network_contingencies` after a second press. The entries
of that list (label, patterns, parameters and their bounds) are described in
`argus/src/features/ifl-diagram/types/contingencyPatterns.json`.

## 8. Generated networks

`ifm_generate_network <input.json> -o cyber_config.json [--report report.json] [--seed N]` writes an ordinary cyber
configuration file from a graph and hints. `ifm_generate_network --profiles` lists the built-in profiles.

| Field of the input | Meaning |
|---|---|
| `links` | as in section 3, with an optional `link_type` (name of a profile) per link |
| `generator.seed` | mandatory (or `--seed`): same input and same seed give the same file |
| `generator.link_profiles`, `generator.node_profiles` | rules that assign a profile by name or node type |
| `generator.default_link_profile`, `generator.default_node_profile` | profile of the elements no rule matches |
| `generator.profiles` | user-defined profiles |
| `generator.traffic` | declared traffic, to size the queues, and with `coupling_step` their buffers, and report their load; with `steady_state` the queues are written with their load and the coupling step (section 4.1) |
| `links_characteristics`, `nodes_characteristics` | explicit characteristics, as in section 3 |

Details: [ifm_network_generator.md](ifm_network_generator.md).

## 9. Build options

| CMake option | Default | Meaning |
|---|---|---|
| `IFM_BUNDLE_MODELS` | ON | the models of `Orchestrator/ifm-models` are linked into `orchestrator_exec`; OFF leaves the core functions (`fixed`, `gauss`, `fixed` drop, `random`) |
| `IFM_BUILD_PLUGIN` | ON | builds `libifm_models.so`, to load with `plugins` (Linux, macOS) |
| `IFM_BUILD_TOOLS` | ON | builds and installs `ifm_generate_network` |
| `ORCHESTRATOR_BUILD_TESTS` | OFF | builds the tests; `make ifm-tests` runs those of the information flow model |

## 10. Schemas and examples

JSON schemas, in `schemas/Orchestrator/Requests/`: `delay_function.json`, `drop_function.json`,
`corruption_function.json`, `cyber_characteristics.json`, `link.json`, `command_change_network_characteristics.json`,
`command_clear_network_contingencies.json`, `cyber_config_generator.json`. The parameters that can vary in time follow
`time_function.json`, the random durations `random_distribution.json` and `duration.json`. The `examples` of a schema
give a valid description where parameters depend on each other; the ThreadSanitizer run (`tests/native/tsan.py`) sends
its first one.

Examples, in `docs/orchestrator/examples/4Bus/`:

| Files | Shows |
|---|---|
| `cyber_config.json`, `scenarios.json` | constant delays, a random drop and a corruption set by a scenario |
| `cyber_config_stochastic.json`, `scenarios_stochastic.json` | random delays with FIFO, bursty loss, outages and ramps as scenario commands |
| `cyber_config_queueing.json`, `scenarios_queueing.json` | link queues and a flood |
| `cyber_config_generator.json`, `scenarios_patterns.json` | a generated network and patterns |
