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

Characteristics are any of `delay_function`, `drop_function`, `corruption_functions` (a list) and `backup`
(section 3.1). An element that has an entry of its own does not receive the characteristics of its type. A function
that is not given is absent: the element does not drop, delay or corrupt. A message crossing an element goes through
its drop function, then its delay function, then its corruption functions.

### 3.1. Backup path

A link of the model is a logical channel: when the equipment under it fails, the traffic may be rerouted. `backup`
gives an element (a link or a node) a second path with a model of its own, which carries the messages while the
first path, the primary, is out of service:

```json
{"from": "ARP_1", "to": "SCADA",
 "delay_function": {"type": "queue", "link_rate_bps": 570000, "message_size_bytes": 300, "propagation_delay": 0.0199},
 "drop_function": {"type": "outage_repair", "up_duration": {"type": "exponential", "mean": 2.6e6},
                   "down_duration": {"type": "lognormal", "mean": 900, "stddev": 600}},
 "backup": {"switchover": 5,
            "delay_function": {"type": "queue", "link_rate_bps": 128000, "message_size_bytes": 300, "propagation_delay": 0.28},
            "drop_function": {"type": "random", "value": 0.001}}}
```

| Key | Meaning |
|---|---|
| `switchover` | seconds, a finite number, 0 or more: time from the start of an outage of the primary to the moment the backup carries; mandatory |
| `delay_function` | optional, any delay function of section 4 |
| `drop_function` | optional, any drop function of section 5.1 |

A `backup` inside a `backup`, another key, or a `switchover` that is negative, not finite or not a number is refused
with what to write. A backup belongs to one direction of a link: a link with a backup in one direction only is
accepted, and the log of the start names such links in one warning.

```
primary    up ─────────┐ down                              ┌─ up
                       └───────────────────────────────────┘
messages   primary     │ lost (switchover) │ backup         │ primary
                    T_down           T_down + S           T_up
```

Behaviour:

- A message whose time at the element is in `[T_down + S, T_up)` crosses the backup: its drop function, then its
  delay function. The drop and delay functions of the primary are not called for it. Any other message crosses the
  primary as on an element without a backup: during the switchover the drop function of the primary decides, as it
  does outside a backup (a `failure` pattern loses every message; a `random` function or a `packet_loss` pattern of
  0.99 or more makes the primary down and still passes its share). An outage not longer than the switchover never reaches the
  backup.
- The outage is any outage of the primary: drawn by its drop function (`outage_repair`, `flapping` and the other
  functions that make it unavailable) or sent by a command (a `failure` pattern, section 7.2). No other command is
  needed: a failure on an element with a backup is a rerouted outage.
- The corruption functions of the element act on the messages of both paths.
- While the backup carries, the processes of the primary go on in time, and its queue receives nothing.
- The random streams of the backup's functions are their own: a backup changes nothing in the draws of the primary,
  and a configuration without a backup gives the messages it gives without this key.

Availability: the element is available when the primary is, or when the backup carries and its drop function makes
it available. A monitored path is therefore unavailable during the switchover only: its general interrogation
follows the end of the switchover, and the return to the primary is not an interruption. If the backup goes down
while it carries, the element is unavailable until the backup or the primary is back.

Limits:

- The model applies the whole path of a message when it is sent, so an element behind a delay `d` receives messages
  up to `d` ahead of the clock, while the outages of the primary are followed at the clock. The interval in which the
  backup carries is set one transition ahead: while the primary is up, from its next outage known to its drop
  function; while it is down, until its known repair. A message takes the path of its own time, unless two changes
  of the primary are closer to each other than the delay upstream of the element. Then a message sent before the
  clock reaches the first change follows what was known at that time: after an outage shorter than that delay, a
  message that reaches the element after the repair but was sent before the outage started crosses the backup; after
  a repair followed by another outage within that delay, a message that reaches the element in the second outage,
  after its switchover, but was sent before the repair crosses the primary and is lost.
- A failure sent by a command acts on the messages sent from the command on: a message sent before it crosses the
  element as it was when the message was sent, as on an element without a backup.
- The delay function of a backup does not hold messages: a `stall` on a backup gives each message, when it reaches
  the element, the end the stall has then, and a later `clear` or a change of the stall does not move it. What the
  primary holds when an outage starts stays held by the primary and leaves as it does on an element without a backup.
- A node that forwards its messages to a network simulator (a Cycosim node) applies no function of its own: a backup
  on it has no effect.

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
| `pause` | none | `{"start": t0, "end": t1}`, two simulation times: the servers serve nothing in between, what arrives waits in the buffer and is served from `t1` on |
| `fluid_step` | 0.01 | integration step of the background load |
| `history_window` | 60 | seconds of history kept |
| `offered_messages_per_second` | none | declared load: the delays are drawn from the steady state of the queue while no flood, reduced capacity or pause acts on it |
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
| `selective` | `topics`, `destinations`, `signals`, `kinds`, `share` below 1 (at least one of the five), `per` (`topic`, `destination` or `signal`, default `topic`), `rate` (default 1), `selection_seed` (default 0) | never |
| `combined` | `functions`: a list of drop functions | when one of them reports it |
| `pattern` | see section 7.2 | only in a command |

`"relative_times": true` is accepted by `random`, `gilbert_elliott` and `outage_repair` (section 6). An element that
becomes available again triggers the general interrogation of the paths through it.

`selective` loses only the messages that pass every selector given: those of some topics (`topics`), of some
destinations (`destinations`), of some signals (`signals`), of some kinds (`kinds`: `analogue`, `status`, `control`;
default all three), or of a `share` of them. `signals`, `topics` and `kinds` have the words, the meaning and the
checks of the selection of an integrity function (section 5.2): `*` stands for any text, and the general
interrogation is never selected.

The topic of a measurement is its source, so `topics` selects the measurements of some substations. The topic of a
command is its sender, and every command of the HMI or of a scenario has the topic `HMI`: the commands sent to some
substations are selected by `destinations`, the name of the element a message is sent to.

With `share`, a topic is in or out as a whole for the whole run, chosen from its name and `selection_seed`, not by a
draw per message; with `"per": "destination"` the choice is made per destination (a share of the substations for the
commands), with `"per": "signal"` per signal. The choice depends on nothing else: the same `share` chooses the same
names on every element and each time it is sent, and a larger share keeps the names of a smaller one. The two
elements of a path, or the two directions of a link, given the same share then lose the same sources. Another
`selection_seed` chooses other names; with `"per": "signal"`, an integrity function with the same `share` and
`selection_seed` chooses the same signals.

`rate` is the probability that a selected message is lost: 1 loses every one, below 1 each selected message is drawn
from the function's own random stream, and a message that is not selected takes no draw. The element stays in
service. A description that selects every message is refused (none of `topics`, `destinations`, `signals`, `kinds`
and no `share` below 1: it would be `random`), and so are `per` or `selection_seed` without `share`.

```json
{"type": "selective", "kinds": ["control"]}
{"type": "selective", "kinds": ["control"], "share": 0.3, "per": "destination"}
{"type": "selective", "topics": ["substation_*"], "share": 0.2, "rate": 0.5}
```

The first loses every command that crosses the element, the second the commands sent to three substations in ten,
the third half of the measurements of one substation in five. A message is tested on its kind first, then on its
destination, its topic and its identifier, and hashed only when a share needs it. A `combined` function may hold a
`selective` one with other drop functions.

Details: [ifm_stochastic_processes.md, section 2.4](ifm_stochastic_processes.md#24-drop-functions).

### 5.2. Corruption functions

`corruption_functions` is a list. A message goes through the functions of the list in order; a corruption function
never changes the time of a message. In a command, the functions of the list replace those of the element, and an
empty list removes them. An entry of type `pattern` is an integrity contingency: it is laid over the functions of the
element and replaces none of them (section 7.3). There are two families of functions that falsify values, a
function that judges them, `plausibility_check`, and a function that verifies the protection of the messages,
`integrity_check` (both at the end of this section).

**Functions of the core.** Each one draws for every message, with probability `likelihood` (default 1), whether it
acts on it: with a likelihood below 1 a signal alternates between true and falsified values.

| `type` | Acts on | Effect | Parameters |
|---|---|---|---|
| `NoCorruption` | | none | |
| `RandomNoiseMeasurementCorruption` | measurements | adds a uniform draw | `noise_min`, `noise_max` |
| `RandomNoiseControlCorruption` | controls | adds a uniform draw | `noise_min`, `noise_max` |
| `ZeroOutMeasurementCorruption` | measurements | replaces the value | `zero_value` (default 0) |
| `ShiftMeasurementCorruption` | measurements | adds a value | `shift_value` (default 0) |
| `InvertControlCorruption` | controls | multiplies the value | `invert_factor` (default -1) |

`zero_value`, `shift_value` and `invert_factor` are read as integers: the decimals of a real number are dropped
(7.9 is read as 7, -1.5 as -1).

**Integrity functions.** Each one falsifies every message of the signals it selects, during a time window:

```json
{"type": "bias", "value": 0.02, "signals": ["NETWORK_B1_*"], "start": 30, "duration": 120,
 "credibility": "credible", "plausibility": {"abs_tolerance": 0.05, "max_rate": 0.01}}
```

| `type` | Effect | Parameters | Default `kinds` |
|---|---|---|---|
| `bias` | value + `value` | `value`; `relative` (default false): the bias is `value` times the magnitude of the value | analogue |
| `gain` | value × `factor` | `factor` | analogue |
| `drift` | a bias that grows by `rate` per second from the start of the window | `rate`; `cap`: largest magnitude of the drift (default: none); `relative`: both are fractions of the magnitude of the value | analogue |
| `noise` | value + a Gaussian draw | `stddev`; `relative`: the deviation is `stddev` times the magnitude of the value | analogue |
| `spikes` | now and then, value plus or minus `magnitude` (each with the same chance) | `probability` per message, in ]0, 1]; `magnitude`; `relative` | analogue |
| `constant` | `value` | `value` | analogue, status |
| `out_of_range` | a value beyond the range declared in `plausibility` | `side`: `"high"` (default: above `max`) or `"low"` (below `min`); `margin`: distance to the bound as a fraction of the width of the range (default 0.1); for a range with one bound, a fraction of the magnitude of the bound, counted as at least 1. A margin too small to leave the range is refused | analogue |
| `frozen` | the first value the signal shows in the window, for the rest of the window | | analogue, status |
| `replay` | the values of the first `record` seconds of the window, played again in a loop for the rest of it. When the window opened before the function takes effect, the recording starts when it takes effect | `record`, shorter than `duration`; `max_samples`: values kept per signal, 1 to 4096 (default 32) | analogue, status |
| `wrong_state` | another valid state: the opposite boolean; for a position, the next one of the valid positions, the first one after the last. The valid positions have both bounds, or neither: they are then 0 and 1 | `positions` (below) | status |
| `invalid_state` | a position out of the valid positions (`min` and `max` are mandatory) | `value`: a whole number out of the valid positions (default: the first one after `max`); `positions` | status |
| `quality` | the validity carried with the message; the value is not changed | `validity`: `"questionable"` or `"invalid"` | analogue, status |

A stuck state is `frozen` on the signal of the state. A set-point that no longer follows is `frozen` with
`"kinds": ["control"]`, and an inverted control is `{"type": "gain", "factor": -1, "kinds": ["control"]}`.

Kind of a signal. A function acts on the kinds of signal listed in `kinds`. The kind of a message is decided as
follows:

| Message | Kind |
|---|---|
| a control | `control` |
| a measurement with TASE.2 data of type TM | `analogue` |
| a measurement with TASE.2 data of type TS | `status` |
| a measurement with another type or without TASE.2 data | `analogue` when its value is a real number, `status` when it is a boolean or an integer |
| the general interrogation (CG) | none: never selected |

Where the measurements carry no TASE.2 data and every value is a real number, every measurement is therefore
analogue, the states included. This is the case of the 4Bus example: the state of a breaker travels as 1.0 (open)
or 2.0 (closed). On such a platform:

- `"kinds": ["status"]` selects nothing, and `wrong_state` and `invalid_state`, whose default kind is status, do
  nothing unless `"analogue"` is written in their `kinds` (below);
- the other effects, whose default kinds include analogue, also act on the states, since nothing tells them from
  the measurements: name the signals with `signals`;
- `quality` changes nothing, since the messages carry no validity (they are counted as `not_applicable`);
- a state is judged by the plausibility check as a measurement (tolerance and rate apply), except by `wrong_state`
  and `invalid_state`.

The valid positions of `wrong_state` and `invalid_state` are the range declared in `plausibility`, or
`"positions": {"min": ..., "max": ...}`, which declares them without a plausibility check: the two are not given
together. `positions` is what a non-credible valid state needs (`credibility`, below): with `plausibility`, a
non-credible function must deliver values that fail the check, and a valid state passes it.

A state that travels as a real number is falsified by `wrong_state` and `invalid_state` when `"analogue"` is written
in their `kinds`. `signals` (the identifiers of these states) and both bounds of the valid positions are then
mandatory. The real number is taken as a position of the range and a real number is delivered; a real number that
is not a whole number is left as it is.

```json
{"type": "wrong_state", "kinds": ["analogue"], "signals": ["NETWORK_G1_breaker_state_value"],
 "positions": {"min": 1, "max": 2}}
```

A control whose value is an integer is an order, a state, for `wrong_state` and `invalid_state`; for every other
effect it is a set-point, a number like a real one (the result is rounded). A control whose value is a real number
is never a state.

Selection of the signals. Every key is optional, and a signal must pass each one that is given:

| Key | Default | Meaning |
|---|---|---|
| `kinds` | see the table | list of `analogue`, `status` and `control` (above). `bias`, `gain`, `drift`, `noise`, `spikes` and `out_of_range` accept analogue and control; the others accept all three, `wrong_state` and `invalid_state` accepting analogue under the conditions above. |
| `signals` | every signal | list of identifiers; `*` stands for any text |
| `topics` | every topic | list of topics; `*` stands for any text |
| `share` | 1 | share of the signals that pass the keys above, in ]0, 1]. The choice is made per signal from its identifier and a seed: a signal is in or out for the whole run, whatever the number of its messages. |
| `selection_seed` | the seed of the function on its element | seed of the choice made by `share`: two functions with the same `selection_seed` choose the same signals |

Time window:

| Key | Default | Meaning |
|---|---|---|
| `start` | the moment the function takes effect | simulation time at which the window opens; with `"relative_times": true`, seconds after the function takes effect |
| `duration` | no end | length of the window, in seconds |

The time of a message is the time at which it leaves the element, after the delay of the element. A message that
leaves the element after the end of the window is not falsified, even if it entered the element before.

A command sent during the simulation is checked when it is received: a function whose window is already over at
that moment, or a `replay` whose recording would end after its window, is refused with a message. `start` is a
simulation time unless `relative_times` is true. A command of the scenario file is not checked before its time: such
a function is then put in place and stays inactive, which the state of the element shows (`active`, `to`).

A message that an effect cannot act on is left as it is: a boolean for `bias`, `gain`, `drift`, `noise`, `spikes` and
`out_of_range`; for `wrong_state` and `invalid_state`, a control whose value is a real number and a real number that
is not a whole number; a boolean for `invalid_state`; a message without TASE.2 data for `quality`; a message whose
validity is already `invalid` for `quality` with `"questionable"`. An integer value stays an integer: the result is
rounded. `likelihood` is not a parameter of the integrity functions, and a parameter that is not listed here is
refused. The orchestrator checks more than the JSON schema says (a `min` above a `max`, a `value` of `invalid_state`
inside the range, a `margin` too small to leave the range, a `record` not shorter than `duration`, a seed written
as a real number) and answers a refused description with a message that says what to write.

**Plausibility and credibility.** `plausibility` declares a check that a receiver without knowledge of the grid could
apply to a value. Every criterion is optional; one that is not given is not tested:

| Key | A value passes when |
|---|---|
| `min`, `max` | it lies in the range, bounds included |
| `abs_tolerance`, `rel_tolerance` | its distance to the true value is at most `abs_tolerance` + `rel_tolerance` × the magnitude of the true value |
| `max_rate` | its distance to the last value delivered for the same signal is at most `max_rate` × the time between the two, or it lies between that last value and the true value (a step made by the true value is not held against it) |

A value that is not a finite number, or that comes with the validity `invalid`, fails the check. A state (a boolean,
a position) is judged on its range and its validity only: a wrong but valid state passes. The check is the function
`checkPlausibility` of `Orchestrator/ifm-models/Plausibility.h`.

`credibility` says how the values of the function stand to this check:

| `credibility` | Guarantee |
|---|---|
| absent | the effect as configured, whatever the check says. `plausibility` then only declares the range used by `out_of_range`, `wrong_state` and `invalid_state`. |
| `"credible"` | every value delivered passes the check: the value of the effect is brought back to the nearest one that passes. With `max_rate`, the last value delivered is the one this function delivered just before for the signal; at the first message of a signal in the window it is the true value, so the falsified value starts from the true value and moves away no faster than the rate. The rate is guaranteed in the order in which the messages leave the function, which is the order a receiver gets them from this element; it is not promised for the messages sorted by their times when some of them arrive late. A message whose true value fails the check (out of the range, validity `invalid`) is left as it is. |
| `"non_credible"` | every message the function changes (its value or its validity) is a non-credible message: its protection fails where it is verified, which an `integrity_check` detects (below). With `plausibility`, every value the function changes also fails the check, by its distance to the true value or by its range: a value of the effect that would pass is moved to twice the tolerance from the true value, on the side the effect went, or else out of the range (by the default margin of `out_of_range`; by one position for a state). `plausibility` must then give a tolerance or a range. A message for which no failing value exists (a boolean) is left as it is. Without `plausibility`, the values are those of the effect without `credibility`, for every effect: only the protection of the messages fails. |

With `plausibility`, `frozen`, `replay`, `wrong_state` and `quality` with `"questionable"` deliver values that were or
could be true: they accept `"credible"` only. Without `plausibility` they accept `"non_credible"` too: a replayed or
frozen message whose protection fails, or another valid state whose protection fails (`wrong_state` with its valid
positions in `positions`). `out_of_range`, `invalid_state` and `quality` with `"invalid"` fail the check by nature:
they accept `"non_credible"` only, and `out_of_range` and `invalid_state` still need their range (`out_of_range` in
`plausibility`, `invalid_state` in `plausibility` or `positions`); `"credible"` needs `plausibility`. Without `credibility`, a frozen value passes the check until the true value has moved away from it by
more than the tolerance; with `"credible"` it then follows the true value at the edge of the tolerance. A message
that the function leaves as it is (outside the window, not selected, or one the effect cannot act on) is never
non-credible.

**State and limits.** `frozen`, `replay` and a `"credible"` function with `max_rate` keep a state per selected signal
(the frozen value, the recorded values, the last value delivered), for at most `max_signals` signals (default 65536,
at most 2^30). The signals beyond that number are left as they are. A signal is known by a 64-bit hash of its
identifier. `replay` keeps the first `max_samples` values of each signal in the recorded window and ignores the
following ones; a signal that showed no value in the recorded window is left as it is. The random draws of `noise` and
`spikes` come from the stream of the function on its element (section 2); a message outside the window or of a signal
that is not selected takes nothing from it. Streams and states are part of a dump.

The state of an element lists, for each of its integrity functions, the effect, its `kinds`, the window (`from`,
`to`), whether it is `active`, the number of values `corrupted`, the number of `signals` it keeps a state for, and
under `left_unchanged` the number of messages of the window it did not change, by reason:

| Reason | Messages |
|---|---|
| `other_kind` | that pass `signals` and `topics` but are of a kind the function does not act on. A function that selects a state by its identifier where states travel as real numbers shows this count and nothing corrupted |
| `not_applicable` | that the effect cannot act on (the list above) |
| `over_max_signals` | of the signals beyond `max_signals` |
| `true_value_not_plausible` | whose true value fails the check, under `"credible"` |
| `no_non_credible_value` | for which no failing value exists, under `"non_credible"` |
| `nothing_recorded` | of a signal that showed no value while `replay` recorded |

A message outside the window costs the comparison of its time with the window. Identifiers and topics are compared
as text, also for a message of another kind, which is then counted; an identifier is hashed only for a `share`, for
a state per signal, or for a list of more than eight identifiers without `*`.

**Plausibility check of a receiver.** `plausibility_check` judges each value of the signals it selects as a
receiver that knows nothing of the grid would, counts, and acts on the values it rejects. It falsifies nothing. On the
node of a destination, the node of the SCADA for instance, which every measurement path ends with, it is the
bad-data check of that receiver:

```json
{"type": "plausibility_check", "plausibility": {"min": 0, "max": 420, "max_rate": 2.0},
 "signals": ["*_U_value"], "topics": ["substation_*"], "kinds": ["analogue"], "action": "flag"}
```

| Key | Default | Meaning |
|---|---|---|
| `plausibility` | mandatory | the criteria: `min`, `max`, `max_rate`, as above. At least a range or a rate. `abs_tolerance` and `rel_tolerance` are refused: they need the true value, which a receiver does not know |
| `action` | `"flag"` | what is done with a rejected value (below) |
| `kinds` | analogue, status | the kinds judged, as for the integrity functions; `control` judges the commands |
| `signals`, `topics`, `share`, `selection_seed` | every signal | as for the integrity functions; `share` judges a share of the signals, chosen as an integrity function with the same `selection_seed` chooses them |
| `max_signals` | 65536 | signals for which a reference is kept (below) |

The check has no time window: it judges from the moment it takes effect until it is replaced. The general
interrogation is never judged.

The verdict. A value is rejected when it is not a finite number, when its validity is `invalid`, when it is out of
the range, or when its distance to the reference of the signal is more than `max_rate` × the time between the two.
These times are those at which the messages leave the element, and the reference is the value of the signal that the
check accepted with the latest time. The model applies the whole path of a message when it is sent, so the check sees
the messages in the order they are sent, and a message can leave the element before the reference (a shorter delay
on the elements before): it is judged against the reference, the time between the two taken without its sign, and it
never replaces it. Two values with the same time: any change is rejected by a rate. A rejected value is never a
reference: the next values are judged against the reference, and the time since it grows. The first value of a signal
has no reference and passes the rate. Unlike the check of a
`"credible"` integrity function, the rate test has no exception for a step that the true value made, which the
receiver does not know: a genuine step faster than the rate is rejected too, until the time since the last accepted
value allows it. A state (a status signal, a boolean) is judged on finite, validity and range only. A value that
fails several criteria is counted under the first one, in the order finite, validity (`quality`), range, rate.

The actions, on a rejected value:

| `action` | The message delivered |
|---|---|
| `"count"` | as it came; the value is only counted |
| `"flag"` | its value as it came, its validity set to `invalid`. A message without quality information (without TASE.2 data) cannot be flagged: it is delivered as it came and counted under `not_flagged` |
| `"hold_last"` | the reference of the signal (the last value that the check accepted), with its validity set to `invalid` as with `"flag"`; before any accepted value, and for a message that leaves the element before the reference, as `"flag"`. A message without quality information gets the value and is counted under `not_flagged` |
| `"drop"` | none: the message is lost at the element, as a message lost by its drop function. No later function of the list sees it, and it goes no further on its path |

A command has no last value to repeat: `"hold_last"` with the kind `control` is refused. A command is
judged and flagged like a measurement (a boolean order as a state); what the destination does with a command flagged
invalid is outside the model. A `"flag"` on a value already invalid changes nothing. Several checks on one element
act in the order of the list: a value flagged by the first one is rejected by the next ones for its validity.

What a receiver check detects. A check placed on an element after the one that falsifies, judging the falsified
values as a receiver would. The cases below are those the tests establish (`test_plausibility_check.cpp`); the
"credible" and "non-credible" falsifications are those of the integrity functions above, with the plausibility P of
the falsifying function, and the check is given the range and the rate of P.

| Falsification | Check | What is rejected | Criterion |
|---|---|---|---|
| `"credible"` `bias`, `gain`, `drift`, `constant`, `frozen`, `noise`, `spikes`, `replay`, the true value itself in the range | the range of P | nothing | |
| `"credible"`, the true value leaving the range | the range of P | values rejected, as the true values are without falsification | range |
| `"credible"` `bias`, `gain`, `drift`, `constant`, `frozen`; the true value moving no faster than the rate, and no faster than the rate divided by the factor for a `gain` above 1 or by 1 + the bias for a relative `bias` above 0; the values seen in the order and at the times they left the falsifier | the range and the rate of P | nothing | |
| the same with `bias`, `gain`, `drift`, `frozen`, all the values seen after the same constant delay | the range and the rate of P | nothing | |
| the same with `constant`, all the values seen after the same constant delay | the range and the rate of P | a `constant` far from the true value moves towards it at the rate exactly: after a delay whose sum with the times is rounded, the time between two values can be a rounding below the one the falsifier saw, and values can be rejected (after 1 ms, 50 ms or 0.3 s in the tests; not after 0.25 s, 0.5 s or 2 s) | rate |
| `"credible"` `gain` above 1 or relative `bias` above 0, the true value moving no faster than the rate but faster than the rate divided by the factor | the rate of P | the falsified step is the factor times the true step: values can be rejected where it exceeds the rate | rate |
| `"credible"` `noise`, `spikes`, `replay`, the true value moving no faster than the rate, the values seen at the times they left the falsifier | the range and the rate of P | the values that the falsifier let jump back towards the true value by more than the rate allows (its check forgives a step towards the true value, the receiver's does not), then values that follow them, since the check judges them against an older value than the falsifier did | rate |
| `"credible"`, the true value moving faster than the rate | the rate of P | values rejected, as the true values are without falsification | rate |
| `"credible"`, a delay between the two elements that varies from message to message | the rate of P | values can be rejected: the falsifier kept the rate on the times at which the values left it, the check sees them closer together | rate |
| the end of a falsification whose last accepted value is away from the true value | a rate | the return to the true value is one step: rejected until the time since the last accepted value allows it | rate |
| `"non_credible"` with a range and no tolerance in P | the range of P | every value changed | range |
| `"non_credible"` with a range and a tolerance in P | the range of P | the value is moved by twice the tolerance: only the values that this takes out of the range | range |
| `"non_credible"` by its distance to the true value only (P has a tolerance and no range), the values staying in the range | a range | nothing | |
| the same, a `bias` (a constant distance) | a rate | the jump at the first falsified value when it is more than the rate × the time since the last accepted value; then, with `"flag"` as with `"hold_last"`, the values until the time since that last accepted value allows the distance to it; from then on the falsified values are accepted, and the return to the true value at the end is rejected in the same way | rate |
| the same, a distance that changes from value to value (`noise`) | a rate | the jump, then values all along the falsification: those whose step from the reference exceeds the rate | rate |
| `out_of_range`, `invalid_state` | the range of P | always | range |
| `quality` with `"invalid"` | any | always | quality |
| a value that is not a finite number | any | always | finite |
| `wrong_state`, a `frozen` state | the range of the valid positions | nothing: a wrong but valid state passes | |
| no falsification | a rate | the genuine steps faster than the rate, and the values that follow them as above | rate |
| two values of a signal with the same time | a rate | the second one when it differs from the reference at all | rate |

Example of the jump: the true value is 100, sent every 0.5 s; from t = 10 a `"non_credible"` falsification with a
tolerance of 2 delivers 104; a check with a rate of 1 per second rejects the values from t = 10 to t = 13 (with
`"hold_last"` it delivers 100 in their place), accepts 104 from t = 13.5, and when the falsification ends at t = 20
rejects the true value 100 until t = 23 (with `"hold_last"` it delivers 104 in its place). A `max_rate` is therefore
to be set above the fastest genuine change of the signal at the interval of its messages, and a check with a rate
judges a falsification less sharply than its range does.

Where the check runs. On an element, the configured functions act first, in the order of the list, then the
integrity contingencies laid over them (section 7.3): a check does not see a contingency laid over its own element,
only those of the elements before it on the path. A list of functions sent by `change_network_characteristics`
replaces the configured functions: a check sent again starts with its counters at zero and no last value; a list of
contingencies only leaves the check as it is, with its counters and its last values.

State. The state of the element lists the check among its `corruption_functions`: `type` (`plausibility_check`), the
`description` as given, `judged`, `accepted`, `rejected`, `rejected_by` (`finite`, `quality`, `range`, `rate`),
`not_flagged`, `over_max_signals` and, when the rate is tested or the action is `"hold_last"`, `signals` (how many
references are kept). A reference (the last accepted value and its time) is kept per signal only where the check uses
it: for a value that is not a state when the rate is tested, for every signal judged with `"hold_last"`. A command and
a measurement with the same identifier have a reference each. At most `max_signals` references are kept; a message of
a signal beyond is judged on finite, validity and range, without a reference (no rate; `"hold_last"` acts as
`"flag"`), and counted under `over_max_signals`. The check draws no random number; its counters and references are
part of a dump.

Cost. A message that is not selected costs the test of its kind, then of its topic and its identifier, in that order;
a check with `kinds` that do not include the message costs nothing more than the call. A check with a range only
hashes the identifier of a message only when it has a `share` or a list of more than eight identifiers without `*`
(looked up by hash); with a rate (on a value that is not a state) or `"hold_last"` each judged message looks up its
signal by a hash of its identifier.

On the 4Bus example, where the messages carry no TASE.2 data, a check can count only (`"flag"` and `"hold_last"`
cannot flag; `"hold_last"` still replaces the value), and its `kinds` must be `analogue` with the identifiers of the
signals, the states included. The integrity scenario of the example (`scenarios_integrity.json`) starts with a check
of the voltages of the four buses on the node `SCADA`, with the range 200 to 235 kV and `"count"`: the
`"non_credible"` gain of bus 2, which leaves the range (6 % above about 225 kV), is rejected on every message of its
30 s, and the `"credible"` drift of bus 1, held within 3 %, is not.

**Non-credible messages and the integrity check.** A message changed by an integrity function with
`"credibility": "non_credible"` is a non-credible message: whatever its value, its protection (a frame check sequence,
an authentication code, a signature) fails where it is verified. The model keeps a mark for the message while it
applies its path, and while an element holds it; the message itself carries nothing more: delivered, logged or
forwarded, it is written as without the mark. A message that no such function changed is credible. `integrity_check` stands for the place where the protection is verified:

```json
{"type": "integrity_check", "action": "drop", "kinds": ["control"], "session_reset": 5}
```

| Key | Default | Meaning |
|---|---|---|
| `action` | `"drop"` | what is done with a non-credible message that the check covers (below) |
| `kinds`, `signals`, `topics`, `share`, `selection_seed` | every signal | the messages the check covers, as for the integrity functions; the general interrogation is never covered |
| `session_reset` | 0 | seconds, with `"drop"` only (below) |

| `action` | A non-credible message that the check covers |
|---|---|
| `"drop"` | is lost at the element: no later function of the list, no later element |
| `"flag"` | is delivered with its validity set to `invalid`, its value as it came. A message without quality information is delivered as it came and counted under `not_flagged` |
| `"count"` | is delivered as it came, and counted |
| `"trust"` | goes on as a credible message: the element does not verify the protection, and the checks after it no longer see the message as non-credible |

A credible message passes every check as it came. The check has no time window: it acts from the moment it takes
effect until it is replaced. It acts on a message after the delay of its element, at the time the message leaves the
element, and in the order of the list of the element: put it after a `plausibility_check` to judge the values of the
messages it lets go, before to judge the values of every message.

A node that forwards its messages to a network simulator (a Cycosim node) does not carry the mark: a non-credible
message that enters such a node comes out of the simulator as a credible one: the checks after it do not see it as
non-credible, and the record (section 7.4) counts it neither as rejected nor as delivered.

`session_reset`. A protocol whose session ends at the first message that fails its verification loses the messages
that follow until the session is set up again. After a rejection, every message that the check covers and that comes
from the same neighbour (the element before the check on the path of the message: for a link, the node it starts
from; for a node, the node the message comes from) and leaves the element less than `session_reset` seconds after the
rejected one is lost too, credible or not. The rule is the time a message leaves the element, not the time it was
sent: a message sent before the rejected one but held on its way (a stalled queue on another branch) and leaving the
element within the reset is lost in it, and one sent after the rejected one but leaving the element before it is not.
The model applies the whole path of a message when it is sent, and a held message the rest of its path when it is let
go, so the check sees the messages in the order they are sent or let go, not always in the order they leave it. A
non-credible message lost by a reset does not start another one: under a falsification that lasts, the first non-credible message after the end of a reset is rejected and starts
the next one. A rejection at the end of a reset, or within a reset that rejections out of order left open, joins it.

What a check stands for. One check on the element where a protection ends:

| Protection | Element where it is verified | Check |
|---|---|---|
| frame check sequence of each hop | every node of the path | `integrity_check` on each node, `"drop"` |
| transport session, ended by a gateway | the next protocol endpoint (a front-end, a gateway) | `"drop"` with `session_reset`, on the node where the protocol ends |
| application authentication | the end node (the SCADA, the RTU of a command) | `"drop"` or `"flag"` on the node of the destination |
| authentication of the commands only | the end node | `"kinds": ["control"]` |

`"trust"` stands for an element where a protection ends without being verified: a gateway that takes the messages
out of one protocol without checking its authentication and sends them on in another one. The messages it lets go
are credible for every element after it. Two protections are two checks with different selections (`kinds`,
`topics`, `signals`).

By protocol. A protection holds for one protocol association or one segment: none follows a message through a
gateway that converts one protocol into another (TASE.2 to MMS at a front-end, MMS to GOOSE in a substation), which
sends the data on under its own protection. Each segment therefore has its own check, on the element where its
protocol ends:

| Protocol and its protection | Verified by | On a failure | Check |
|---|---|---|---|
| TASE.2, MMS, IEC 60870-5-104, DNP3 or Modbus over TLS (IEC 62351-3) | the next TLS endpoint: the peer control centre, the front-end, the gateway | the connection is closed and set up again | `"drop"` with `session_reset`, on the node where the connection ends |
| DNP3 Secure Authentication (IEEE 1815) | the master or the outstation | the message is not executed, the session goes on; it covers the messages declared critical, typically the commands | `"drop"` with `"kinds": ["control"]`, on the end node |
| GOOSE and Sampled Values with IEC 62351-6 | every subscriber | the frame is not used, the frames after it are | `"drop"` on the node of the destination |
| MACsec (IEEE 802.1AE), IPsec ESP | the other end of the link, the end of the tunnel | the frame or the packet is discarded | `"drop"` on the node where the link or the tunnel ends |
| Ethernet frame check sequence, TCP and UDP checksums, frame check of IEC 60870-5-101, check word of IEEE C37.118.2 | each receiver | the frame is discarded | `"drop"` on each node, for transmission errors only (below) |
| the same protocols without these protections | nobody | the message is accepted | no check, or `"trust"` on the gateway |

A checksum detects a transmission error, not a deliberate change: whoever changes the message computes the checksum
again. A falsification on a segment that only checksums protect is a `"credible"` one; `"non_credible"` is for a
message whose authentication fails, or for a transmission error. `session_reset` is the time the two ends take to set
the session up again; it depends on the products and their settings.

Limits. The check does not know which protection a falsification broke: a non-credible message fails every check that
covers it. `session_reset` loses the messages of one neighbour for a fixed time and simulates no handshake. An element
with a stochastic delay and no queue shows no effect of load: the messages lost at a check are missing only for the
elements after it, and a queue before the check served them.

State. The state of the element lists the check among its `corruption_functions`: `type` (`integrity_check`), the
`description` as given, `verified` (every message that reached it), `rejected`, `flagged`, `not_flagged`, `counted`,
`trusted`, `lost_in_reset`, `not_covered` (non-credible messages of a kind or a signal it does not cover, which pass)
and `resets`, the resets in progress: `neighbour` (a node name), `from`, `to` and `time_left`. Everything is part of a
dump; the check draws no random number. What became of the non-credible messages per source and per second is read
with `get_integrity_record` (section 7.4).

Cost. A credible message costs the test of its mark and a counter; while a reset is in progress, also the selection
and the neighbour of the message. A non-credible message is matched against the selection.

The example `scenarios_integrity_check.json` of the 4Bus network puts a check with a reset of 5 s on the front-end
node `ARP_1`, then from t = 30 for 30 s a non-credible `bias` of the voltage of bus 1 on the link of substation 1 and a
credible `drift` of the voltage of bus 2 on the link of substation 2. The voltage of bus 2 reaches the SCADA, drifted.
The voltage of bus 1 is rejected at its first message after t = 30, and again at its first message after the end of
each reset; the resets lose every message of substation 1 in between. Sent every second, it is rejected at t = 30,
35, ..., 55, and the messages of substation 1 reach the SCADA again once the last reset has ended, after t = 60
(`test_integrity_check.cpp`).

Corruption functions are looked up by their `type` in the same registry as delay and drop functions
(`IFM_REGISTER_CORRUPTION_FUNCTION` in `Orchestrator/InformationFlowModel/FunctionRegistry.h`); the integrity
functions are in `Orchestrator/ifm-models/IntegrityFunctions.h`, the integrity contingencies in
`Orchestrator/ifm-models/IntegrityPatterns.h`, the plausibility check in `Orchestrator/ifm-models/PlausibilityCheck.h`
and `PlausibilityCheck.cpp`, and the integrity check in `Orchestrator/ifm-models/IntegrityCheck.h` and
`IntegrityCheck.cpp`.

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
are given at the top level of the command. `stagger` spreads the change over the elements, one after the other
(section 7.2).

```json
{"t_start": 30, "command": "change_network_characteristics",
 "links": [{"from": "ARP_1", "to": "SCADA"}], "nodes": [],
 "drop_function": {"type": "random", "value": 0.2}}
```

A function with an unknown `type` is refused with the list of the available types, and an invalid parameter with the
reason. A `queue` given to an element that already has one keeps its backlog (`update`, `reset`: section 4.1). The getters
`get_link_characteristics`, `get_node_characteristics` and `get_path_characteristics` return the characteristics of an
element or of a path; `get_node_state`, `get_link_state` and `get_network_state` return what the elements are doing
(section 7.4).
See [README.md, sections 4.3.5 and 4.3.6](README.md#435-communication-network-property-change).

The command acts at its `t_start`. Sent live with a `t_start` that is past, or with none, it acts when it is received;
so does `clear_network_contingencies`. This holds in a session restarted from a dump as well, whatever the time of
the dump: what a dump holds is what the scenario file did before it, and a live command is new to the session. (The
commands that do not change the network keep another rule there: sent live with a `t_start` before the start time of
the session, they are not applied, and their reply says so.)

A DSL statement sends the same command: `change network characteristics` takes a function of this document as
`<type>(<parameter>: <value>, ...)` after `delay`, `drop` or `corruption`, a pattern as `pattern <name>(...)`, the
`backup` object as `backup(...)` and `stagger` as a time, and `clear network contingencies` sends
`clear_network_contingencies`. The statement carries no `t_start`: it is applied when it comes due. The syntax is in
`docs/dsl_engine/DSL_Description.tex`, section Network Actions and the three that follow it.

### 7.2. Patterns

A pattern is a short named contingency sent in place of a full function. `delay` (default 0) and `duration` (default:
until cleared) are in seconds from the moment the command takes effect.

| Sent as | `pattern` | Parameters | Effect |
|---|---|---|---|
| `drop_function` | `failure` (aliases `router_failure`, `major_router_failure`, `node_failure`, `link_failure`, `outage`) | | every message lost, element unavailable |
| `drop_function` | `flapping` | `mean_up` (default 20), `mean_down` (default 5) | alternating outages |
| `drop_function` | `periodic_outage` | `down`, `period` (mandatory), `cycles` | out of service for `down` seconds at the start of every `period`, element unavailable meanwhile |
| `drop_function` | `packet_loss` | `rate` (mandatory, in ]0, 1]), `mean_burst` | random or bursty loss |
| `drop_function` | `selective_loss` | `topics`, `destinations`, `signals`, `kinds`, `share` below 1 (at least one of the five), `per`, `rate` (default 1), `selection_seed`: those of the drop function `selective` (section 5.1) | only the selected messages are lost; the element stays in service |
| `delay_function` | `ddos` (alias `flood`) | `intensity` (default 1.5), `ramp` (default 5), `recovery` | background load of the queue, as a multiple of its capacity; single server |
| `delay_function` | `pulsed_flood` (alias `pulsed_ddos`) | `period` (mandatory), `duty` (default 0.5), `intensity` (default 3), `ramp` (default 0) | background load of the queue in bursts: `intensity` times its capacity for a share `duty` of every `period`, its own load in between; single server |
| `delay_function` | `stall` | `duration` (mandatory) | the servers of the queue pause: it forwards nothing, keeps what its buffer holds and delivers it from the end on |
| `delay_function` | `degraded_capacity` | `factor` (mandatory), `extra_delay`, `recovery` | link rate multiplied by `factor`, or service rate for a queue described by `service_time` |
| `delay_function` | `latency` | `extra_delay` (mandatory), `recovery` | added propagation delay |
| either | `clear` | | removes the patterns of the element |

```json
{"command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
 "drop_function": {"type": "pattern", "pattern": "major_router_failure", "duration": 120}}
```

A drop pattern is laid over the drop function of the element and gives it back when it ends. A delay pattern acts on
the queue of the element and is refused on an element without a queue. It changes some parameters of the queue and
gives them back when it ends or is cleared: the link rate or the service rate, the propagation delay, the background
load of the queue itself, or its pause. These must then be constants in the description of the queue, with two
exceptions. A background load of the queue that varies in time is accepted by `ddos` and `pulsed_flood` once it no
longer changes at the command: the flood starts from its final value, comes back to it, and `clear` gives it back as a
constant; a load that still changes at the command, or a periodic one, is refused with the time until which it
changes, whatever the `delay` of the flood, which replaces the load of the queue at the command. A pause of the queue
itself must be over when a `stall` comes.

Each delay pattern sets its own parameter of the queue: `ddos` and `pulsed_flood` the background load, `stall` the
pause of the servers, `degraded_capacity` the rate (and the propagation delay with `extra_delay`), `latency` the
propagation delay. Patterns that set different parameters are in force together, each with its own window: a `stall`
during a `ddos` holds the messages while the flood keeps filling the buffer. A pattern takes the place of an earlier
one that sets the same parameter. The state of a queue names the patterns in force with their windows, in simulation
time, from the command that sends them until they are over:

```json
"patterns": [{"pattern": "ddos", "from": 100, "to": 160}, {"pattern": "stall", "from": 120, "to": 130}]
```

While a drop pattern is on an element, `get_node_characteristics` and `get_link_characteristics` return the pattern as
its `drop_function`, with the description of the function it is laid over under `over`. After `clear`, they return
that description again.

`clear` acts on the elements listed in the command. To end the patterns of the whole network, send
`clear_network_contingencies`: every node and every link gets its own functions back, and an element without a pattern
is left as it is. It also stops the staggered changes in progress (below).

```json
{"command": "clear_network_contingencies"}
```

`periodic_outage` is an outage that returns on a schedule, where `flapping` draws its times in and out of service at
random. It ends after `cycles` outages, or after `duration` (the outage in progress is cut; giving both is refused), or
at `clear`. The element is reported unavailable during each outage, so a general interrogation follows each return.

`selective_loss` is the drop function `selective` for the window of the pattern: a compromised router that drops the
commands, a gateway that loses the messages of some substations. It is laid over the drop function of the element,
which keeps its own losses, and a wrong selection is refused with the name of the pattern.

```json
{"command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
 "drop_function": {"type": "pattern", "pattern": "selective_loss", "kinds": ["control"], "duration": 300}}
```

`ddos` rises to its `intensity` over `ramp` seconds, at most half of its `duration`, stays there, and ends at once: a
slow ramp with a plateau is a `ddos` with a long `ramp`.

`pulsed_flood` starts a burst every `period` seconds. A burst lasts `duty` times the period, in ]0, 1[, and rises over
`ramp` seconds, at most the length of a burst. The queue fills during a burst and drains during a gap, so messages are
delayed or lost in waves. With a `duration` the last burst is cut at the end, and at most 1000 bursts fit. Without a
`duration` the bursts repeat until `clear`, and a `delay` is refused. A burst and a gap last at least the `fluid_step`
of the queue. Between the bursts and after them the load is the own load of the queue, if it has one, as for `ddos`. `ddos` and `pulsed_flood` both set the background load of the queue: the one sent last takes the place
of the other.

`recovery` (seconds, default 0) is the time that `ddos`, `degraded_capacity` and `latency` take to come back to normal
after their `duration`: the load of the flood, the rate of the queue and the added delay go back linearly over that
time instead of at once, as with a router that reconverges or a link that renegotiates. It needs a `duration`. `clear`
still restores the element at once. On a queue in steady state the element stays simulated until the load or the rate
is back.

`stall` is an interruption with buffering: the servers of the queue pause for `duration` seconds. No message leaves
the element, the messages that arrive wait in its queue, and a message in service when the stall starts is finished
after its end. From the end they are served in their order, at the rate of the queue, ahead of the messages that
arrive then. `failure` loses every message instead, and `latency` delays each message by the same time. What the
buffer of the queue cannot hold is lost. The buffer counts what the element holds, not the wait for the end of the
stall:

- with `max_queue_messages`, the messages beyond that number are lost;
- with `max_backlog_seconds` or `max_queue_bytes`, a message is lost when the work held ahead of it plus its own
  service exceeds the buffer. A link of 570 kbit/s with messages of 300 bytes and a buffer of 0.71 s holds 168
  messages: at 54 messages per second it is full 3.1 s into the stall, loses what arrives then, and delivers the 168
  within 0.71 s of the end;
- without a buffer limit, nothing is lost.

A stall works on a queue with any number of servers, which all pause, and with any `duration`. A flood in force
during the stall (`ddos`, `pulsed_flood`) keeps arriving: its backlog grows faster, fills the buffer, and is served
from the end before the messages behind it. A `stall` sent during a stall takes its place: the first one ends at the
command and the new one starts there, so what the element holds leaves at the new end. A `pause` written in the
description of the queue is given back by `clear`; a stall is refused while that pause is to come or in progress, even
one with a `delay` that starts after it: the stall replaces the pause of the queue at the command.

The element holds every message whose delivery time depends on a stall that is not over: one that waits for the
stall, and one that reaches the element after the end the stall has then but waits behind work the stall delayed.
Their delivery time is set when the stall is over, not when they arrive. At the end of the stall they leave at the
times they would have had without holding, provided the description of the queue (its rate, `latency`,
`degraded_capacity`) does not change during the stall: the propagation delay of a held message is the one in force
when it leaves. `clear` ends a stall at once and the servers work again from that instant; a shorter, a longer or a
later stall sent during the stall, or a `clear` of the whole network, moves the end in the same way. The queue then
schedules again, in the same order, every message and every command it received since the command that brought the
stall (for a stall that starts later, before it begins), with the stall as the command leaves it: the held messages
leave at the times that a queue with that stall from the start gives them, and the messages that reach the queue
after the command are scheduled as in that queue. A server serves one message at a time, held or not, and none
leaves before it reaches the element, nor before its own service is done. A loss is decided once, when the message
reaches the element: a message lost while the buffer was full under the longer stall stays lost after a `clear`, and
the messages after it then find more room than in a queue that had the short stall from the start. A held message
that the stall, made longer, puts beyond the buffer is lost then. The queue keeps what it needs for this in a log of
131 072 entries at most (4 MB), whatever the length of the stall. When, at a fold of that log, more than 65 536 of
its entries are behind a message that has not reached the element yet (sent but not arrived), the queue gives up;
as a rule of thumb, the entries behind are the messages the element receives per second times the longest delay
upstream of it (1000 messages per second with 60 s upstream stay under it). Set `history_window` above that
longest delay: a message that arrives further behind the latest arrival meets the queue after it dropped the stall,
and may leave inside it; the log is then not folded either, and the queue gives up at 131 072 entries. On a give-up, the messages held then
keep the delivery times that the end of the stall as it was then gives them: a later `clear` or command does not
move them, and the state of the queue counts it as `held_given_for_good`. A message held after the give-up moves
again. On a queue in steady state
with messages on their way, what is scheduled again is simulated, where a queue with that stall from the start goes
back to its steady state at its end: the times then differ by a few milliseconds (by a fraction of a second with
`coupling_step`). A message that the element did not hold, or has already let go, keeps its delivery time, even
when the stall, moved earlier, now covers its arrival. When a held message leaves, the integrity functions of the
element act on it as they are at that time, and it goes on along its path. If the `delay_function` of the element is
replaced (a function of another type, or a queue with `"reset": true`), what it held leaves at the command, or when it reaches
the element if that is later. A new description that keeps the stall keeps what is held. A message that the element
processed before it received the stall keeps its delivery time. During a stall the state of the queue gives its end
as `paused_until`, and the state of the element gives the number of messages it holds as `held_messages`; the held
messages are part of the dump of the model.

On a queue in steady state the element is simulated from the command until what the stall held has left. With
`coupling_step` the messages that a step sends at its end are held when that step lies in the stall
([ifm_queueing.md, section 1.8](ifm_queueing.md#18-pause-of-the-servers)).

Details: [ifm_network_generator.md](ifm_network_generator.md#game-master-contingency-patterns).

A link of the model is the path of the information between two nodes, not one line: several routers and lines may
carry it. The loss of one of them is therefore a contingency of the link, and its effect depends on what remains under
the link. With no other path, every message is lost (`failure`). With another path, the messages are lost during the
switchover, then arrive later. On an element that has a backup path (section 3.1), a `failure` is enough: the backup
carries after its switchover. On an element without one, the same effect is written in the command: a `failure`
limited to the switchover, sent together with a `latency` for the whole contingency. When the other path has less
capacity, `degraded_capacity` replaces `latency`: the rate of the queue is multiplied by `factor`, so the delay grows
with the traffic and messages are lost once the buffer is full.

```json
{"command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_2", "to": "SCADA"}],
 "drop_function": {"type": "pattern", "pattern": "router_failure", "duration": 5},
 "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.3, "duration": 120}}
```

A link has one direction: the command above is repeated for the link from `SCADA` to `ARP_2` to act on both.

The backup path of an element is given or changed by the same command, with `backup` and the keys of section 3.1:

```json
{"command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_2", "to": "SCADA"}],
 "backup": {"switchover": 5, "delay_function": {"type": "queue", "link_rate_bps": 128000, "propagation_delay": 0.28}}}
```

- `delay_function` and `drop_function` at the top level of the command act on the primary, `backup` on the backup.
  Both may be in one command.
- On an element without a backup, a block with `switchover` creates one; a block without it is refused. On an element
  that has one, the block changes what it lists: `switchover` alone changes the switchover, `delay_function` or
  `drop_function` replaces that function of the backup, and an empty object (`{}`) removes it.
- Inside `backup`, `drop_function` and `delay_function` take the patterns of this section, as on the primary: a drop
  pattern is laid over the drop function of the backup (or over nothing, when it has none), a delay pattern needs a
  queue on the backup, and `clear` removes the patterns of the backup. A `clear` is accepted whether the backup has a
  pattern or not; on a backup that had no drop function, no `drop_function` is left after it.
- `"backup": null` removes the backup: from then on the traffic crosses the primary, and is lost while the primary is
  down.
- `clear` of the primary during the switchover, or while the backup carries, brings the traffic back to the primary at
  once. `clear_network_contingencies` also removes the patterns of the backups.
- `t_start`, `stagger` and the times of the patterns act as for the other functions.

A failure of the primary and of the backup in one command is an outage with no backup path: the element is
unavailable for the whole outage.

```json
{"command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_2", "to": "SCADA"}],
 "drop_function": {"type": "pattern", "pattern": "router_failure", "duration": 120},
 "backup": {"drop_function": {"type": "pattern", "pattern": "router_failure", "duration": 120}}}
```

`get_link_characteristics` and `get_node_characteristics` show a key `backup` on an element that has one, with its
`switchover` and, when set, its `delay_function` and `drop_function` described as those of the primary are (a pattern
shows the function it is laid over under `over`, absent when it is laid over nothing):

```json
"backup": {"switchover": 5,
           "delay_function": {"type": "queue", "link_rate_bps": 128000, "propagation_delay": 0.28},
           "drop_function": {"type": "pattern", "pattern": "router_failure", "duration": 120,
                             "over": {"type": "random", "value": 0.001}}}
```

A command applies its functions to all its elements at the same instant, unless it has a `stagger`: a time in seconds
between two elements. The first element gets the functions at the time of the command, each following one `stagger`
later, the nodes in the order written and then the links. It is how a contingency moves from one element to the next
(a failure that spreads, a maintenance along a corridor). The times of a pattern (`delay`, `duration`) and those of a
function with `"relative_times": true` count from the instant at which its element gets it.

```json
{"t_start": 30, "command": "change_network_characteristics", "stagger": 20,
 "nodes": ["ARP_1", "ARP_2"], "links": [{"from": "substation_1", "to": "ARP_1"}],
 "drop_function": {"type": "pattern", "pattern": "failure", "duration": 60}}
```

Here `ARP_1` is out of service from 30 s to 90 s, `ARP_2` from 50 s to 110 s and the link from 70 s to 130 s. The element
of rank k gets the functions at `t_start` + k × `stagger`. A `stagger` of 0 is the command without it; a negative one
is refused. A command sent live after its `t_start` gives the functions at once to the elements whose time has
come, and to the others at their times.

The command is checked on all its elements when it is received. An element can have changed by the time its turn
comes: it has lost the queue that a delay pattern needs, for example. The model then refuses the
functions for it, and the element is passed over: it gets none of the functions of the command, the orchestrator logs
the element and the refusal, the elements before it keep the functions, the elements after it still get them, and the
simulation goes on. Argus shows the element and the refusal in the DSL timeline, under **Applied, except**: on the
event of the DSL statement that sent the command, or on an event added for a JSON command (section 7.5).

`clear_network_contingencies` stops a staggered change in progress: the elements it has not reached will not get the
functions, whatever these are. A change is in progress once its first element got the functions; a staggered change
that has not started is left to start. Commands of the same instant act in the order in which they were written in
the scenario file or received.

A session restarted from a dump reads the scenario file again (the commands are not part of a dump). The dump of an
instant holds what the commands of that instant did, so the session applies the commands of the file whose time is
after the dump, and not those of the instant of the dump or before. A staggered change of the file that started before
the dump goes on: its elements of before the restart, and the one of the instant of the dump, keep what the dump
holds, the others get the functions at their times, unless a `clear_network_contingencies` of the file stopped the
change before the restart or at its instant. What was sent live is not in the file: a staggered change sent live does not go on after a restart, and
a change of the file that a live `clear_network_contingencies` stopped before the dump goes on.

The elements that a staggered change has not reached are not shown by the state commands (section 7.4).

In Argus, the Game Master applies these patterns from the IFL viewer: select a node or a link, choose an entry of the
**Contingency** list, fill in its parameters and press **Apply**. On a link, the list offers the router outage with
traffic rerouted (with a capacity factor for the backup path: 1 keeps the capacity) and with no backup path, applied
to both directions unless **Both directions** is unticked; on a node, the outage of the node with and without a
backup. On an element with a backup path (section 3.1), **Router outage (traffic rerouted)** asks only for the start
and the duration, and sends the failure pattern to the primary, which the backup then relieves; **Router outage (no
backup path)** sends it to the primary and to the backup. The two outage entries of a node act in the same way.
**Clear contingencies** on an element with a backup path also clears the patterns of the backup's drop function,
whatever the card showed when it opened. When **Apply** is pressed, the card reads the characteristics of each
direction it acts on again and builds the command of each from what that direction has then (queue, backup path); a
direction that cannot be read is sent nothing, and the card says so. The
other entries are the patterns of the table above, one by one, then the integrity contingencies
(section 7.3); those that take a `recovery` have a **Recovery** field. Every field of **Selective loss** is optional;
a request without a source, a signal, a kind or a share is refused, and the refusal says what to give. **Clear all**, in the bar of the viewer, sends `clear_network_contingencies` after a second press. The entries
of that list (label, patterns, parameters and their bounds) are described in
`argus/src/features/ifl-diagram/types/contingencyPatterns.json`.

### 7.3. Integrity contingencies

An integrity contingency is a pattern sent in the `corruption_functions` list of a command. It falsifies what the
element delivers for a time, over the corruption functions the element is configured with, which it leaves in place.
`delay` (default 0) and `duration` (default: until cleared) are in seconds from the moment the command takes effect.

```json
{"command": "change_network_characteristics", "nodes": [], "links": [{"from": "substation_1", "to": "ARP_1"}],
 "corruption_functions": [{"type": "pattern", "pattern": "frozen_values", "signals": ["NETWORK_B1_U_value"],
                           "delay": 10, "duration": 120}]}
```

| `pattern` | Parameters | Effect | Integrity function it applies |
|---|---|---|---|
| `falsified_values` | one of `bias` (with `relative`), `gain`, `value` | a value added, a factor, or one value for every signal | `bias`, `gain`, `constant` |
| `frozen_values` | | each signal keeps the first value it shows in the window | `frozen` |
| `replayed_values` | `record` (mandatory, seconds), `max_samples` | the values of the first `record` seconds, played again in a loop | `replay` |
| `sensor_drift` | `rate` (mandatory, per second), `cap`, `relative` | a bias that grows from the start of the window | `drift` |
| `noisy_values` | `stddev` (mandatory), `relative` | Gaussian noise | `noise` |
| `wrong_states` | `positions`; with `"credibility": "non_credible"` and `plausibility`: `value` | another valid state; non-credible with the valid positions in `plausibility`, a position that does not exist | `wrong_state`, `invalid_state` |
| `bad_quality` (alias `invalid_quality`) | `validity`: `"invalid"` (default) or `"questionable"` | the validity carried with the message; the value is not changed | `quality` |
| `forged_messages` | `destination` and `rate` (mandatory), `credibility`, `messages` | messages that nobody sent, injected at a node (below) | none: the node sends them |
| `clear` | none | ends every integrity contingency of the element, at the moment the command takes effect | |

Every pattern except `clear` takes `delay`, `duration` and `credibility`. Every pattern except `clear` and
`forged_messages` also takes the keys that select the signals (`signals`, `topics`, `kinds`, `share`,
`selection_seed`, `max_signals`) and, except `bad_quality`, `plausibility`. They
have the meaning, the defaults and the limits of the integrity function the pattern applies (section 5.2). With
`"credibility": "non_credible"` and no `plausibility`, every pattern accepts it: the values are those of the pattern
without credibility, and every message it changes is a non-credible message, which an `integrity_check` detects
(`wrong_states` then delivers another valid state, among the valid positions given in `positions` for the states
that travel as real numbers). With a `plausibility`, `frozen_values` and `replayed_values`
accept `"credible"` only, and the non-credible `wrong_states` needs both bounds of the valid positions. `bad_quality`
with `"invalid"` is non-credible by nature: it refuses `"credible"`. A key that the pattern does not take is refused with the list of those it
takes. `relative_times` is refused as well: the window of a pattern is always counted from the command. `clear` takes
no key: it has no window and ends the contingencies of every signal. To end a contingency at a known time, give it a
`duration`, or send the `clear` in a command of that time. A delay or drop pattern sent in this list is refused with
the key to send it under.

**Over the functions of the element.** A message goes through the functions the element is configured with, in their
order, then through its contingencies, in the order they were sent. The configured functions run as they would
without a contingency: they keep their state and their random streams, and deliver the same values again once the
contingency has ended. Several contingencies can be in force on an element, and the same one sent twice is there
twice: two biases add up.

| `corruption_functions` of a command | Functions of the element | Contingencies of the element |
|---|---|---|
| patterns only | kept, with their state | those of the list are added |
| functions, with or without patterns | replaced by those of the list | those of the list are added |
| empty list | removed | kept |
| a list with `clear` | as the rest of the list says | all ended; a pattern written after `clear` in the list is then added |

**End.** The element removes a contingency at the end of its window. `clear`, in the list, ends those of the elements
of the command; `clear` sent as a delay or drop function ends the patterns of that function only.
`clear_network_contingencies` ends them on every element, with the delay and drop patterns. In all cases the
functions of the element are left as they are.

The end of a failure is followed at once by a general interrogation, and the states sent again cross the elements as
they are at that moment. `clear_network_contingencies` therefore ends the integrity contingencies of every element
before any failure, and each element of a command gets the `corruption_functions` list of the command before its
delay and drop functions: the states sent again are delivered as they are when the same clear ends both, and
through the list of the command when it carries one.

**State and configuration.** The state of an element lists its contingencies under `integrity_contingencies`, oldest
first: the `pattern`, then what the state shows for an integrity function (effect, `kinds`, `from`, `to`, `active`,
`corrupted`, `signals`, `left_unchanged`). A contingency that has ended or was cleared is no longer listed. The
getters `get_link_characteristics`, `get_node_characteristics` and `get_path_characteristics` return the functions
the element is configured with, not its contingencies: their reply can be sent back as it is without applying a
contingency a second time.

**Randomness and dumps.** Each contingency has its own random stream, derived from the seed of the element (section 2)
and from its rank among the contingencies the element was given since the start: the same commands at the same times
draw the same noise, whatever functions the element is configured with. Contingencies, their states and their
streams are part of a dump; a run resumed from a dump taken during a contingency delivers the same values and ends
the contingency at the same time.

**Cost.** An element without a contingency does nothing more per message. An element with one pays the cost of its
function for every message, which `ifm_bench_functions` measures per pattern, and nothing once it has ended.

**Cyber configuration file.** A pattern is also accepted in the `corruption_functions` of the cyber configuration
file: its `delay` and `duration` are then counted from the start of the simulation.

**Forged messages.** `forged_messages` is sent to a node, the one the messages leave from; on a link it is refused.
From that node, messages that nobody sent go to the node `destination`, on the route of the network (section 3).

```json
{"command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
 "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 2000,
                           "delay": 10, "duration": 30}]}
```

| Key | Meaning |
|---|---|
| `destination` | mandatory: another node, with a route from the node that crosses no node of the co-simulated network |
| `rate` | mandatory: messages per second, more than 0 and at most 20 000; the bound holds for all the forged messages of the model together (below) |
| `credibility` | `"non_credible"` (default) or `"credible"` |
| `messages` | the messages sent, in turn: 1 to 1000 entries `{"id", "topic", "value"}`, with `"kind"` (`"measurement"`, the default, or `"control"`) and `"validity"` (`"good"`, `"invalid"` or `"questionable"`); absent: filler messages |
| `delay`, `duration` | the window, as for the other patterns |

The message k (k = 0, 1, ...) is sent at the time of the command + `delay` + k / `rate`, while that time is before the
end of the window: `rate` x `duration` messages to one message, the first at the start of the window. Each one is sent
at its own time. Above 20 000 messages per second, a volume of messages is the load of a queue, which the delay
pattern `ddos` gives (section 7.2).

**Bound of the model.** The rates of the `forged_messages` of the whole model that are not over, in force or to come,
add up to 20 000 messages per second at most; the nodes of one command count together. Each rate counts as its
nearest millionth of a message per second, and these are added exactly: a command that reaches exactly the bound is
accepted, whatever came and went before, and a rate below half a millionth counts for nothing. A command whose
contingencies would go beyond is refused, with the sum, the bound, and that a larger
volume is a flood (`ddos`); a refused command changes nothing. The end of a window, a `clear` (one written before it in
the same list included) and `clear_network_contingencies` give the room back; a window that ends at the time of a
command does not count for it. A command for a later time is checked when it is received, with the contingencies of
the model then that are not over at its time; at its time it is checked again, and a node whose contingencies would
go beyond the bound is left as it is, and the log says why (the other nodes of the command get theirs, and the run
goes on). A scenario file is checked at load the same way, at the
time of each command, with the contingencies in force then and those of the file before it. A cyber configuration
file whose contingencies go beyond the bound is refused at load, with the same message.

From its node on, a forged message is a message of the model: it crosses the drop, delay and corruption functions of
the node and of every element after it, as a message sent there would. A queue makes it wait and its buffer can
lose it; it delays the messages behind it, and a buffer that it fills loses them. A failed element loses it, a
backup path carries it, a stalled queue holds it. Only the elements it reaches see it: those after the element that
loses it (a check, a failure, a full buffer) do not, and those after an element that holds it see it when it leaves.

- **Credibility.** A non-credible forged message is a non-credible message for an `integrity_check`: a check with
  `"drop"` loses it, and the elements after the check do not see it; with a `session_reset`, its rejection ends the
  session of the element the check receives it from, the one before it on the path, and the genuine messages that
  reach the check from that element in the reset are lost as well: after a gateway, the whole traffic of the gateway.
  A credible forged message passes the checks: it has the protection of the messages.
- **Filler messages.** Without `messages`, each message is a filler message: the identifier and topic
  `forged_filler`, a measurement without TASE.2 data that no receiver knows. It loads the elements on its
  path; it is never delivered, never published by a node that publishes the messages crossing it, and never in the
  integrity record (section 7.4). Where its path ends, it is discarded.
- **Listed messages.** With `messages`, the messages of the list are sent in turn, the first one first. Each one is
  delivered to `destination` as a message of its topic, with its identifier, its value, its time of emission and, when
  `validity` is given, TASE.2 data with that validity (type `TM` for a measurement, `TC` for a control). The integrity
  record counts them under `forged_rejected` and `forged_delivered` (section 7.4).
- **Queues in their steady state.** A queue given its load (`offered_messages_per_second`, section 4.1) that a forged
  message enters is simulated message by message from the instant the message is sent until one second after its
  arrival at the queue, each forged message that enters it extending this time, then until what they left has
  drained, as during a flood; then it is in its steady state again. A message that an element holds counts from the
  instant it leaves that element. Only a queue that the message enters leaves its steady state: not the queue of an
  element that loses it before (a failed link), nor, on a link with a backup path, the queue of the one of the two
  that does not carry it.

**State of forged messages.** The state of the node lists the contingency under `integrity_contingencies` (section
7.4) with `type` (`forged_messages`), `destination`, `rate`, `credibility`, `from`, `to` (absent without an end),
`messages` (the number of listed messages, 0 for filler messages) and four counters: `sent`, then, among its messages
whose path ended, `reached_destination`, `rejected` (by a function of an element, an integrity check) and `lost` (by a
drop function, a full buffer, an element out of service, or in the reset of a session that a check ended). The model
applies the whole path of a message when it is sent: a message is counted then, and a message that an element holds
when its path ends after it leaves, for the contingency that sent it: `sent` is the sum of the three others plus the
messages held on the way. A message whose contingency is over when its path ends goes on and is counted nowhere.

Several `forged_messages` on one node each send their own messages; two messages due at the same time are sent in
the order the contingencies were sent. The end of the window, a `clear` in the list of the node and
`clear_network_contingencies` stop the messages at once; those already on their way go on. A run resumed from a dump
taken during the window sends the same messages at the same times, with the same counters.

Limits:

- A queue that leaves its steady state starts empty: the first genuine messages that reach it then meet no backlog of
  the load its steady state stood for.
- A queue that a forged message reaches long after it is sent (behind a long delay or a full queue) is simulated from
  the sending: the genuine messages that reach it before the forged message are simulated one by one as well, which
  costs time.
- Below about one forged message per second, a queue goes back to its steady state between two of them: each forged
  message meets an empty queue.
- A route through a node that forwards its messages to the co-simulated network is refused: the model does not
  follow a message there.
- A forged message has no TASE.2 type `TS`: an RTU on its path does not keep it to send it again after a general
  interrogation.

**States that travel as real numbers.** Where a network sends its states as real numbers without TASE.2 data, as the
4-bus example does (2.0 for a closed breaker), `wrong_states` acts on them only with `"kinds": ["analogue"]`, the
`signals` concerned and both bounds of the valid positions:

```json
{"type": "pattern", "pattern": "wrong_states", "kinds": ["analogue"], "signals": ["NETWORK_G1_breaker_state_value"],
 "plausibility": {"min": 1, "max": 2}, "duration": 60}
```

With `plausibility`, `"credibility": "non_credible"` makes it a position that does not exist (3 here). Another valid
position whose protection fails is written with the valid positions in `positions`:

```json
{"type": "pattern", "pattern": "wrong_states", "kinds": ["analogue"], "signals": ["NETWORK_G1_breaker_state_value"],
 "positions": {"min": 1, "max": 2}, "credibility": "non_credible", "duration": 60}
```

In Argus, the **Contingency** list of a node or a link offers these contingencies after the delay and drop patterns:
falsified values (bias, gain or fixed value), frozen values, replayed values, sensor drift, noisy values, wrong
states, invalid states and bad quality, each with its parameters, the signals, kinds and share it acts on, the
credibility and the plausibility check. **Apply** adds the contingency to the element: pressed twice, it adds two.
**Clear contingencies** ends them with the delay and drop patterns of the element, and **Clear all** on every element.
The card shows the functions the element is configured with, and under **State** the contingencies in force
(section 7.4).

### 7.4. State of the elements

`get_node_characteristics` and `get_link_characteristics` return what an element is configured with. `get_node_state`
and `get_link_state` return what it is doing when the command arrives: whether it is available, and the state of its
delay function, of its drop function and of its corruption functions.

```json
{"command": "get_link_state", "link": {"from": "ARP_2", "to": "SCADA"}}
```

```json
{"status": "OK",
 "reply": {"time": 20.0,
           "state": {"available": true,
                     "delay_function": {"servers": 1, "served": 31, "dropped": 9, "busy_until": null,
                                        "utilisation": 0.003, "background_backlog_seconds": 1.93, "live_changes": 1},
                     "drop_function": {"state": "good", "next_transition": 54.24,
                                       "stationary_loss_probability": 0.016},
                     "corruption_functions": [{"effect": "drift", "kinds": ["analogue"], "from": 10.0, "to": 70.0,
                                               "active": true, "corrupted": 0}]}}}
```

`time` is the simulation time at which the reply was built. The times inside a state (`busy_until`,
`next_transition`, `from`, `to`) are simulation times too. `available` is false while the element is out of service.
`delay_function` and `drop_function` are present when the element has that function, and empty for a function
without memory; `corruption_functions` is present when one function of the list has a state, with one entry per
function.

An element with a backup path (section 3.1) has a key `backup` in its state:

```json
"backup": {"carrying": true, "available": true, "switchover": 5.0, "carries_from": 6.0, "carries_until": 121.0,
           "delay_function": {"servers": 1, "served": 412, "dropped": 0, "busy_until": 7.21, "utilisation": 0.18},
           "drop_function": {}}
```

| Key | Meaning |
|---|---|
| `carrying` | the backup carries the messages at the time of the reply |
| `available` | the drop function of the backup makes it available at that time |
| `switchover` | as configured |
| `carries_from`, `carries_until` | the interval in which the backup carries, as known at that time (section 3.1): `carries_from` while the primary is up and its next outage is known, or during an outage; `carries_until` during an outage whose end is known. Absent otherwise |
| `delay_function`, `drop_function` | the states of the backup's functions, as in the table below; present when the backup has that function |

| Function | Its state |
|---|---|
| `queue` | `servers`; `served` and `dropped`, the messages it delivered and those its buffer lost; `busy_until`, the time at which its last scheduled message leaves (null when none is scheduled); `utilisation`, the share of the time its servers were busy. With a background load, `background_backlog_seconds`; once changed in place by a command, `live_changes`; with `offered_messages_per_second` or `coupling_step`, `mode` (`steady_state` or `simulated`) |
| `fixed`, `gauss` and the distributions | `mean_delay` for a distribution; `last_departure` with `"fifo": true`; else empty |
| `random` | `drop_rate` when it varies with time; else empty |
| `gilbert_elliott` | `state` (`good` or `bad`), `next_transition`, `stationary_loss_probability` |
| `outage_repair` | `state` (`up` or `down`), `next_transition`, `availability` |
| `selective` | the selectors as given, `selected` (the messages it selected) and `lost` (those of them it lost; a message that another drop function of the element loses as well is counted) |
| a drop pattern | `pattern`, `from`, `to` (absent for a pattern without an end) and, under `base`, the state of the function it is laid over; for `selective_loss`, under `overlay`, the state of its `selective` function |
| `combined` | `functions`: the state of each of its functions |
| an integrity function | section 5.2 |
| `plausibility_check` | section 5.2 |
| `integrity_check` | section 5.2 |

`get_network_state` returns the states of several elements in one reply, so that a client that shows a network asks
once per refresh. `nodes` and `links` are written as in `change_network_characteristics`; one of the two is enough.
The reply lists the elements in the order of the command, an element listed twice being returned twice.

```json
{"command": "get_network_state", "nodes": ["ARP_1", "SCADA"], "links": [{"from": "substation_1", "to": "ARP_1"}]}
```

```json
{"status": "OK",
 "reply": {"time": 20.0,
           "nodes": [{"node": "ARP_1", "state": {"available": false,
                                                  "drop_function": {"pattern": "failure", "from": 10.0, "to": 30.0}}},
                     {"node": "SCADA", "state": {"available": true}}],
           "links": [{"link": {"from": "substation_1", "to": "ARP_1"},
                      "state": {"available": true,
                                "delay_function": {"servers": 1, "served": 40, "dropped": 0, "busy_until": 20.0075,
                                                   "utilisation": 0.015}}}]}}
```

Rules of the three commands:

- An element that does not exist is refused with its name, and in `get_network_state` with its place in the list
  (`nodes[1]: nowhere does not exist`); no state is returned then.
- A key that the command does not have is refused with the list of its keys. The commands take no `t_start`: a state
  is read when the command arrives.
- `get_network_state` needs at least one element and returns at most 500, nodes and links together. A longer list is
  refused: it is sent as several commands. A client that shows a large network asks for the elements on screen. A
  network of 6000 substations has about 12 000 nodes and links towards the SCADA: about 25 commands read it in full.
- The states of one reply are read one after the other while the simulation runs, the simulation being held for one
  element at a time: they are not all of the same instant, and `time` is that of the first. With the simulation
  paused they are.
- Reading a state changes nothing in the model.

`get_integrity_record` says what became of the non-credible messages (section 5.2), per pair of a source (the topic of
the messages, a substation) and a destination, and per second of emission:

```json
{"command": "get_integrity_record", "sources": ["substation_1", "substation_2"], "from": 100, "to": 160}
```

```json
{"status": "OK",
 "reply": {"time": 161.2, "from": 100, "to": 160, "overflow": 0, "omitted": 0,
           "sources": [{"source": "substation_1", "destination": "SCADA",
                        "seconds": [[112, 3, 0, 0, 0, 0, 0]], "rejected_at": {"ARP_1": 3}}]}}
```

Each row of `seconds` is `[second, rejected, flagged, delivered, lost_in_reset, forged_rejected, forged_delivered]`:

| Column | Messages of the source sent in that second |
|---|---|
| `rejected` | non-credible messages lost at an element (an `integrity_check` with `"drop"`, or another function that loses them) |
| `flagged` | non-credible messages delivered with their validity set to `invalid` by an `integrity_check` |
| `delivered` | non-credible messages delivered to their destination as non-credible, the flagged ones included (a message that a check with `"trust"` let go is credible from there on and not counted) |
| `lost_in_reset` | messages lost in the reset of a session that a check ended (`session_reset`), credible or not |
| `forged_rejected`, `forged_delivered` | the listed messages of `forged_messages` sent under the topic of the source (section 7.3), credible or not: lost at an element (a check, a reset, another function), delivered. A forged message is not a message of the source: it is counted in these two columns only. Filler messages are not recorded |

Only the seconds with a count other than zero are listed, in increasing order. `rejected_at` gives, for the seconds
returned, the messages of the source rejected or lost in a reset, per element where they were: a node by its name, a
link as `"<from> -> <to>"`; beyond three elements in one second, the others are counted under `"(other elements)"`.
Its counts add up to `rejected` and `lost_in_reset` of the seconds returned.

Rules of `get_integrity_record`:

- The model keeps the last 120 seconds of emission seen (the latest one and the 119 before it). `from` and `to` are
  whole seconds (`3` or `3.0`), both included, `from` not after `to`; by default, the seconds kept. `from` and `to`
  of the reply say which seconds it covers: those asked within those kept, null when there are none (before any
  record, or a range outside the seconds kept). A message older than the seconds kept is not recorded.
- `sources` lists at most 500 sources; empty or absent, every pair is returned. A source asked twice is returned once.
  A pair with no second to return is left out, as is a source that has none.
- At most 500 pairs are returned, taking at most 512 KiB written without spaces (half of the largest message of a
  NATS server configured by default): from the first pair that does not fit, `omitted` counts the pairs left out. To
  read them, narrow the command: fewer `sources`, or a shorter range from `from` to `to`.
- A pair is kept from its first recorded message, up to 10 000 pairs: `overflow` counts the messages of the pairs
  beyond, which are not recorded.
- Only a message with a mark is recorded: a run without non-credible messages has no record and its dump is the one of
  a model without this command. The record is part of a dump.
- A key that the command does not have is refused with the list of its keys; the command takes no `t_start`.

The commands are answered the same way on the Game Master topic and on the HMI topic. A reply is written indented
when it fits the largest message that the NATS server accepts (1 MiB unless the server is configured otherwise), and
without spaces when it does not. A reply that does not fit either way would be lost: a refusal that says so is sent
in its place. The log of the orchestrator does not hold the states: at the `info` level a reply that carries data
is named by its status and its size, and written in full at the `trace` level only.

In Argus, in Game Master mode, the card of a node or a link has a **State** section read with these commands every
second while the card is open: whether the element is in service, each contingency in force with the time left
before it ends (an integrity contingency with its effect and the number of values it changed), those scheduled
with the time before they start, the mode and the counters of a queue, a pause and the work in progress, the
state of each loss process with the time to its next change, and for each plausibility check of the element which
check it is (what it selects, its range and rate, its action when not `"flag"`), then the values it judged and
rejected, with the criteria that rejected them (`*_U_value analogue; 200 to 250, rate 2/s: 1,200 judged, 14 rejected
(range 2, rate 12)`), and the messages it could not flag or judged without a reference when there are any. On an
element with a backup path, a line **Backup path** reads its `backup` state: "carrying, ends in 20 s" or "carrying,
end not known" while the backup carries; "idle", or "idle, carries in 3 s" during a switchover; as an alert, "backup
down, primary back in 20 s" or "backup down, end not known" when the backup should carry and its own loss stops the
messages, and "idle, carries in 3 s, backup unavailable" during a switchover with the backup down; "idle, backup
unavailable", without the alert, while the primary works. On the diagram, an element under a contingency in
force is drawn with a thicker coloured line, dashed while it is out of service; an element whose backup path
carries is marked "carried by the backup path", with a line of round dots far apart, and the legend names this mark
only when one of the elements whose state is read has a backup path; a line shows the stronger mark of the two
directions of its link (out of service, then carried by the backup path, then under a contingency). The diagram is read with `get_network_state` every two seconds for the elements on
screen, in at most four commands (2000 elements): beyond that the viewer says for how many elements the state was
read. The Game Master back end serves these readings on `/get-node-state`, `/get-link-state` and
`/get-network-state`; the SCADA back end does not, since a state names the contingencies in force.

A state says what an element is doing; the **Nodes** panel of the diagram, in Game Master mode, says what the
destinations got. Closed until it is opened, it lists the nodes on screen, the ends of the network first, then the
others, each group by name. For a node that sends measurements, and for each of its destinations, it shows one bar
per second of emission over the last 60 simulated seconds: the share of the messages of that second received so
far, a pale bar when none arrived, another colour when a message took one second or more, and in violet, at the
top of the bar and set apart from the rest of it by a gap, the share of the messages whose value or validity
arrived different from what was sent: three pixels at least, so that one changed value among many shows, and the
whole bar when every value received arrived changed (the colour of a late second then gives way; the line still
tells the delay). The line beside it sums the window up without its last two seconds, whose messages may still be
on their way: share received, in red when messages are missing, largest delay, and in violet the share of the
values received that arrived changed. A
message held by a stalled queue therefore counts as not received until it is delivered, then as late. A node that
sent nothing in the window says so. Clicking a line opens the card of the node.

The panel also reads what the model says became of the non-credible messages (`get_integrity_record`, section 5.2) and
splits two parts of each bar and of its line. What the database did not show received is split into **rejected**, in
blue, and **missing**. Rejected counts the non-credible messages that the model lost at an element, whether an
integrity check with `"drop"` or another function of that element lost them (a drop function, an element out of
service), and the messages lost in the reset of a session that a check ended, credible or not. Missing is the rest:
not received when the panel read the database and not known to the model as rejected, that is lost on the way or still
held (a message held by a stalled queue counts as missing until it is delivered); it is the empty room above the bar,
the pale bar when nothing arrived, and red in the line. What arrived changed is split into **changed non-credible**,
in magenta (delivered as non-credible), and **changed credible**, in violet (the rest). From its foot, a bar shows the
messages received as sent, changed credible, changed non-credible, rejected, then missing. A part of 0 is not drawn.
The rejected part sits on the part received, one pixel apart, and reaches the top of the bar when nothing else is
missing; otherwise it leaves at least one empty pixel above it, and the part received gives up the pixels this needs.
The two changed parts follow the rules of the changed part above: a changed part of two pixels holds the two changed
parts, one pixel each, touching; from three pixels the two are one pixel apart. When both changed parts and messages
received as sent are there, a part received of three or four pixels gives two pixels to the changed parts (one pixel
apart from the rest on four pixels, touching it on three), so that each part shows; a part received of two pixels has
room for two parts only, the non-credible part and the messages received as sent, and the credible part is not drawn.
The line names the parts in the order of the bar, with their shares: received, rejected and missing of the messages
sent, the two changed parts of the messages received, each rounded on its own (`80 % received, delay up to 0.05 s, 15
% rejected at ARP_1, 5.0 % missing`); a part of 0 is not named. In the line each part has the hue of its part of the
bar, a shade darker on the light themes and lighter on the dark ones, so that it reads at 4.5:1 or more on the panel and on a row under the pointer (the One Dark theme
excepted there: its hover colour is a light grey). The line also
says how many non-credible values a check flagged invalid, the element where the rejected messages were lost when
they were all lost at one element (`rejected at ARP_1`: rejected there, or lost in the reset of a session that a check
there ended; no element is named when they were lost at several), and the forged messages, apart, when there are any
(`forged: 3 delivered, 2 rejected`). The sent, received and changed counts come from the database; the rejected,
non-credible, flagged and forged counts from the model. A forged message is not a message of the source: the model
counts it under the forged counts only, and the panel takes the forged messages delivered out of what the database
counts as received from the source, second by second. The two are counted independently and at slightly different
instants, so the model's counts of rejected, non-credible and flagged messages are held to the database's, second by
second: no more rejected than missing in that second, no more non-credible than changed, no more flagged than
non-credible. The line sums what the bars draw: a second that received more than it sent counts what it sent, and
received, rejected and missing add up to the messages sent. What the model counts beyond is not shown, and the
element is then not named, since the record does not say in which seconds each element lost its messages; nor is it
when the counts per element do not add up to the rejected messages of the line. The forged counts are shown as the
model gives them, over the seconds the line sums up. For forged messages the State section of the node that sends them
says `rejected` (stopped by a check) and `lost` (lost elsewhere: in a reset, at an element out of service, in a full
buffer), while the row of the panel counts both as `forged: N rejected`.

The record is asked for the seconds the line sums up: from the first second of the window to the last one before the
two seconds left out, both included; the bars of those two seconds are not split. The split is shown only when the
record answers for every one of those seconds: the record covers them from the first one to at most the last one
(above its last second the model recorded nothing, and those seconds count as 0), or it covers none of them while the
latest whole second of the model is at most 119 s after the last second of the window. A record that does not cover
the first seconds of the window (the model keeps 120 s of emission and is that far ahead of the database) is not used.
A pair that the record does not give holds nothing, unless the record left pairs out (`overflow` or `omitted` above
0): such a pair is shown without the split, its changed values in violet and named "changed" as without a record,
which the legend says too ("value changed"). Without a record (an orchestrator that does not know the command, a
refusal, an answer that is not a record, no answer within 2 s) the panel shows the database alone, with the share
received in red when messages are missing and the changed values in violet; after such a failure the record is not
asked for 30 s, and the readings are shown at once, without the split. The record is read through the Game Master: the
split exists in Game Master mode only, like the panel.

The panel is read every five seconds while it is open, from the database of the session, on the `/ifl-received` route
of the Game Master back end (`{"sources": [...], "span": 60}`, at most 20 names, a span between 10 and 120 s). The
back end compares the measurements sent with the measurements received, a message being known by its source, its
destination, its identifier and its time of emission, in one query bounded to the sources and the window asked for.
When one request does not hold the nodes on screen, the list scrolls through all of them and the viewer asks for those
in view, again as the list moves. A second the database did not record shows as empty. Commands are not in this
comparison. The record of the model is then read on the `/ifl-integrity-record` route (`{"sources": [...], "from":
734, "to": 746}`, 1 to 20 names), which sends `get_integrity_record` to the orchestrator on the Game Master topic
and answers with its reply, or with its refusal.

The diagram is laid out by the back end and drawn by the viewer so that a network of several thousand nodes stays
usable. A node keeps its geographical position when the configuration of the back end gives one. Up to 500 nodes,
the others are placed by a force layout over all the nodes. Above, the nodes with several links are placed by a
force layout among themselves, each one held near its neighbours that have a position and given the room of the
group it carries, and the nodes with one link are set on a disc around their neighbour. The layout of the whole
network is computed once for a loaded configuration; a selection of nodes is laid out at each request, since its
paths are asked to the Orchestrator. In the viewer, nodes, labels and lines keep a constant size on screen. With
more than 1200 nodes on screen, the nodes with one link are drawn as small dots, their links as light lines, and
only the nodes with several links are named; with more than 250, a limited number of the others are named too;
below, all can be. A label is shown only where it covers no other, the nodes with the most links first: zooming in
names more of them.

The geographical positions come from the optional file `geo_data` of `[input_files]` in `config.toml`, the one that
also places the substations on the map of the grid. Without it, or for a network none of its entries names, the
diagram is laid out from the links alone. Each entry of `features` gives a position, `geo_point_poste`
(`[latitude, longitude]`), to a substation (`code_poste`), to a node of the diagram (`ifl_node`), or to both, the
code being then for the map of the grid only:

```json
{
  "ifl_node_names": ["{code}", "GW_{code}", "RTU_{code}*"],
  "features": [
    {"properties": {"code_poste": "S1", "geo_point_poste": [48.52, 2.25]}},
    {"properties": {"ifl_node": "ARP_1", "geo_point_poste": [47.90, 1.91]}}
  ]
}
```

A node named by `ifl_node` takes the position of its entry: this is how a node that is not a substation (a
concentrator, a control centre) is placed, and how any node is placed whatever its name. An entry with a
`code_poste` alone goes to the node of that substation, looked for under the names of `ifl_node_names` in their
order: `{code}` stands for the code, and a `*` at the end for any ending, in which case the longest codes are
served first and the first node in the order of the character codes of the names is taken (a digit before a
letter, a capital before `_`). An earlier name is tried for all the entries before the next one. A position goes to
one node and a node takes one position; when a node is named by several entries, or a code given by several entries
that name no node, the last one counts. A network whose nodes carry the codes of its substations gives
`["{code}"]`. A list that is empty, or a name without `{code}`, is refused when the back end starts, with a
message that says so.

`ifl_node_names` is optional. Without it the node of a code is looked for as it was before this key existed: the
node named `RTU_ICCP_` and the code, otherwise a node whose name starts so, each entry on its own in the order of
the file; a node named by `ifl_node` takes the position of its entry there too. The diagram of a file that was
already in use therefore does not change. An entry without a name or
without a position is left out; the back end logs how many were and, at the first request of the diagram, how many
nodes the file placed, with a warning when it placed none. The positions are stretched to the frame of the diagram,
longitude from left to right and latitude from bottom to top.

### 7.5. When a command is checked

A command sent live is checked when it is received: a wrong one is refused in its reply and changes nothing, at once
or at its `t_start`. A function that the command removes (`{}`) is removed at the time of the command.

A command that was accepted is applied after its reply: at its `t_start`, or as the next step of the simulation when it
arrives while the simulation runs. An element can have changed in between: another command has taken away the queue
that a delay pattern needs, for example. The model then refuses the functions, and the simulation goes on without
them. A command without a `stagger` is not applied, on any of its elements, and the orchestrator logs it with the
element and the refusal:

```
The change of the network received at 3 s was not applied at 20 s: the link from substation_2 to ARP_1 refuses it:
Pattern 'latency' needs an element with a "queue" delay function
```

A command with a `stagger` passes the element over (section 7.2).

The DSL timeline of Argus shows such a JSON command as an event of its own, at the time at which it was to be applied (for
a `stagger`, at which it started): select it to read the command and the reason, under
**Not applied**, or the elements passed over with theirs, under **Applied, except**. The list of the events of the DSL
engine (`GET /queue/list`) holds the event, of kind `json_command`, with the reason in `refusal` or `passed_over`. It
appears at the next step of the DSL engine and is kept when the session is restarted from a dump. A command that is
applied on all its elements, or refused in its reply, adds no event. Without the DSL engine (`WITH_LEGACY_DSL`), the
refusal is in the log only.

A corruption function whose window is over by the time the command is applied is not a refusal: it is put in place and
stays inactive.

A scenario file is checked in full when the session starts, before its first command is applied. The check refuses
only what the session would fail on: a file that would run is never refused, and where the check cannot tell, it
leaves the command to its time and says so in a warning of the log of the start. A wrong command stops the start,
with its place in the file and the message of the check:

```
Scenario file /sessions/4Bus/scenarios.json: command 3 of 4 ("change_network_characteristics", t_start 60) is refused
for link 'ARP_2' to 'SCADA': Pattern 'ddos': unknown parameter 'intensty' (delay, duration, intensity, ramp, recovery)
```

The check covers:

- the name of the command, and for `change_network_characteristics` the form of `nodes` and `links` and the
  existence of each element;
- each function, built as it will be at the time of its command, with the checks of sections 4 and 5 (type,
  parameters, patterns);
- what a delay function needs on its element: a pattern or an `"update": true` needs a queue, and an update is
  checked against the parameters that the queue has then. The check follows the delay function that each element
  will have, from the one it starts the session with through the commands of the file in the order of their times:
  the changes, and each `clear_network_contingencies`, which takes away what the patterns wrote in the queue and
  stops the staggered changes in progress (the elements that such a change no longer reaches are not checked). A
  file that gives an element a queue and later a pattern loads; a pattern on an element that has no queue at that
  time is refused;
- for `forged_messages` (section 7.3): the bound of 20 000 messages per second on the forged messages of the model,
  with the contingencies in force and those of the file before it at the time of the command; a node, not a link,
  and a route from it to `destination` that crosses no node of the co-simulated network;
- the `backup` of a command (section 3.1): the block, its functions as above, and what a block needs on its element.
  The check follows whether each element has a backup, and the delay function of that backup: a block without
  `switchover` on an element that has no backup at that time is refused, and so is a delay pattern on a backup
  without a queue. `"backup": null` and `clear_network_contingencies` are followed too;
- the other commands, by the check they run when they are sent live.

It leaves to the time of the command:

- a key that `change_network_characteristics` does not read: it is ignored, and the log of the start names it in a
  warning. Functions written under another key than `delay_function`, `drop_function` and `corruption_functions`
  are therefore not applied;
- a time window that is over when its command is applied: the function is put in place and stays inactive
  (section 5.2);
- what depends on the session: a queue whose `servers` are reduced below the number that hold a message, and an
  element that a live command changed in the meantime. A command that is wrong for one of these reasons fails at its
  time, which stops the session;
- a pattern or an update given to an element whose delay function the check cannot follow (a function of a plugin
  that cannot be built a second time from its description): the log of the start names the command and the element
  in a warning.

The check reads the file alone, as a session in which no live command changes the network. A command of the file that
would be right only after a live command (a pattern on an element that a live command is meant to give a queue first)
is refused: such a command is to be sent live too.

A command of the file that the session does not apply is not checked: in a session restarted from a dump, one whose
time is the instant of the dump or before (section 7.2). A command whose time is after the end of the simulation is
checked like the others, and a wrong one stops the start: the end time belongs to the job of the power system
simulator and the check does not know it. Such a command is to be corrected or taken out of the file.

## 8. Generated networks

`ifm_generate_network <input.json> -o cyber_config.json [--report report.json] [--seed N]` writes an ordinary cyber
configuration file from a graph and hints. `ifm_generate_network --profiles` lists the built-in profiles.

| Field of the input | Meaning |
|---|---|
| `links` | as in section 3, with an optional `link_type` (name of a profile) per link, and optional `backup_type` and `backup_switchover` (a backup path, below) |
| `generator.seed` | mandatory (or `--seed`): same input and same seed give the same file |
| `generator.link_profiles`, `generator.node_profiles` | rules that assign a profile by name or node type; a link rule may also give `backup_type` and `backup_switchover` |
| `generator.default_link_profile`, `generator.default_node_profile` | profile of the elements no rule matches |
| `generator.profiles` | user-defined profiles |
| `generator.traffic` | declared traffic, to size the queues, and with `coupling_step` their buffers, and report their load; with `steady_state` the queues are written with their load and the coupling step (section 4.1) |
| `links_characteristics`, `nodes_characteristics` | explicit characteristics, as in section 3 |

A link rule or a link hint with `backup_type` (a link profile) and `backup_switchover` (seconds) gives the link a
backup path (section 3.1), drawn from that profile, sized for the traffic of the link as the link is, and written on
both directions. The report gives its utilisation when it carries that traffic.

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
`corruption_function.json`, `cyber_characteristics.json`, `backup.json`, `link.json`,
`command_change_network_characteristics.json`, `command_clear_network_contingencies.json`, `command_get_node_state.json`,
`command_get_link_state.json`, `command_get_network_state.json`, `command_get_integrity_record.json` and their replies (`*-reply.json`, `element_state.json`),
`cyber_config_generator.json`. The parameters that can vary in time follow `time_function.json`, the random durations
`random_distribution.json` and `duration.json`. The `examples` of a schema give a valid description where parameters
depend on each other; the ThreadSanitizer run (`tests/native/tsan.py`) sends its first one.

Examples, in `docs/orchestrator/examples/4Bus/`:

| Files | Shows |
|---|---|
| `cyber_config.json`, `scenarios.json` | constant delays, a random drop and a corruption set by a scenario |
| `cyber_config_stochastic.json`, `scenarios_stochastic.json` | random delays with FIFO, bursty loss, outages and ramps as scenario commands |
| `cyber_config_queueing.json`, `scenarios_queueing.json` | link queues and a flood |
| `cyber_config_generator.json`, `scenarios_patterns.json` | a generated network and patterns |
| `cyber_config.json`, `scenarios_integrity.json` | integrity functions on named signals: a credible drift of a voltage, a stuck breaker state, a wrong breaker state, a non-credible gain, then their removal; an integrity contingency laid over the noise of a link, then its `clear`; a `plausibility_check` of the voltages on the node `SCADA` that counts the values of the non-credible gain and not those of the credible drift |
| `cyber_config.json`, `scenarios_integrity_check.json` | an `integrity_check` on the front-end node `ARP_1` with a reset of 5 s; a non-credible bias of the voltage of bus 1 on the link of substation 1, without `plausibility`; a credible drift of the voltage of bus 2 on the link of substation 2; from t = 70 s for 10 s, a forged non-credible voltage of bus 2 sent from substation 2 every two seconds: the check rejects the forged messages of 70 and 76 s, and each rejection resets the session of substation 2, whose genuine messages are lost from 70 to 74 s and from 76 to 80 s |
