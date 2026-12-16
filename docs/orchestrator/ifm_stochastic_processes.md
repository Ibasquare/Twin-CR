# Information flow model: stochastic delay and drop functions

This page documents the delay and drop functions of the information flow model (IFM): their configuration syntax, the
properties they guarantee and how they are tested. The general IFM configuration (links, characteristics by element
or by type) is described in [README.md, section 4.4](README.md#44-cyber-configuration).

## 1. Overview

| Feature | Description |
|---|---|
| Delay functions | `fixed` (constant or time-varying), `gauss` clamped at `min` (default 0), and any non-negative distribution: `lognormal`, `gamma`, `exponential`, `uniform`, `pareto`, `weibull`. A delay is never negative |
| Ordering | `"fifo": true` on any delay function: a message is never delivered before the previous message that crossed the element |
| Drop functions | `fixed`, `random` (Bernoulli, constant or time-varying rate), `gilbert_elliott` (bursty loss, two-state Markov chain), `outage_repair` (alternating UP/DOWN periods driving the element availability and the CG mechanism) |
| Reproducibility | Every element derives independent random streams from `([information_flow_model] seed, element name, stream id)` with a stable hash: same configuration and same seed give the same results with the same standard library (the `std::` distributions differ between libstdc++ and libc++) |
| Dump and replay | Every function state, including RNG state and the two-state trajectories, round-trips through the dump/replay archives |
| Live state | `getElementState()` reports the live state of an element (availability, Markov state, next transition, last FIFO departure); the commands `get_node_state`, `get_link_state` and `get_network_state` return it |

The code is split between the core and a models library, so that a new model does not touch the core:

- `Orchestrator/InformationFlowModel/` (core): the model interface. `DelayFunctions.h` and `DropFunctions.h`
  hold the abstract classes (`apply`, `state`, `serialize`; for drop functions also `makesUnavailable`,
  `nextAvailabilityTransition(now)`, `availableAt(t)`) and the four core functions (`fixed`, `gauss`, `fixed` drop,
  `random`), `FunctionRegistry.h` the registries that build a function from its JSON `type`, the registration macros
  and the plugin loader, `Seeding.h` the seed derivation. `CommunicationElements.cpp` only asks the registries and
  schedules the availability transitions of stateful drop functions on the orchestrator queue.
- `Orchestrator/ifm-models/` (models): `StochasticProcesses.h` (`TimeFunction`, `ShiftedDistribution`, `FifoGuard`,
  `TwoStateTrajectory`, `GilbertElliottProcess`, `OutageRepairProcess`), `StochasticDelayFunctions.h`,
  `StochasticDropFunctions.h`, and `Register.cpp` which registers them under their JSON names. The models take over
  the core names `fixed`, `gauss` and `random` with a superset of their syntax (registrations carry a priority, so
  the static initialisation order does not matter).
- `Orchestrator/ifm-models/tests/`: unit, property, registry/plugin tests and a benchmark, built with
  `ORCHESTRATOR_BUILD_TESTS` (section 4).

The models reach the executable in one of two ways, from the same sources:

- **bundled** (CMake option `IFM_BUNDLE_MODELS`, default ON): the object library is linked into `orchestrator_exec`;
- **plugin** (`IFM_BUILD_PLUGIN`, default ON, builds `libifm_models.so`): listed in `config.toml`, the shared library
  is loaded with `dlopen` before the cyber configuration is parsed (and before a dump is restored). It is not linked
  against the core: its registry and ser20 symbols resolve against the executable, which exports exactly those
  (`Orchestrator/ifm-plugin-exports.list`). Only the same compiler and dependency versions as the executable are
  supported (C++ ABI), and the plugin must be built from the sources of that executable: the classes a model
  derives from change with them, and a plugin built from other sources is not detected when it is loaded.

```toml
[information_flow_model]
seed = 20261115
plugins = ["libifm_models.so"]   # absolute, or relative to the working directory, then to the executable's directory
```

Without the models (bundled off, no plugin) a configuration using them is refused at load with the list of available
types, e.g. `Unknown function type 'outage_repair'. Available types: fixed (core) random (core)`.

## 2. Configuration

The reference of every option, with the queue, the patterns and the generator, is [ifm_configuration.md](ifm_configuration.md).

### 2.1. Simulation seed

```toml
[information_flow_model]
seed = 20261115   # optional, default 0; same configuration + same seed => same results (same standard library)
```

### 2.2. Time-varying parameters

The cyber configuration file holds the baseline of the network: constant characteristics. A contingency is an event
of the scenario: it is pushed with the `change_network_characteristics` command (scenario file or Game Master), so
that it appears on the event timeline with the other events. A command that sets a constant characteristic at a
given time needs nothing more. *Time functions* are for what a sequence of such commands cannot express:

- a characteristic that varies continuously (a delay or a loss rate that ramps up);
- a change of parameter of a stateful process (Gilbert-Elliott, outage, FIFO) that keeps its state and its random
  stream, where a new command would rebuild the process.

Wherever a delay function or a drop function takes a number, it also accepts a time function of the simulation time
(seconds since the start of the simulation):

```json
3.0
{"type": "step",     "time": 300, "before": 0.0, "after": 0.3}
{"type": "ramp",     "start": 100, "end": 160, "from": 0.1, "to": 2.0}
{"type": "linear",   "times": [0, 60, 120], "values": [0.1, 1.0, 0.1]}
{"type": "hold",     "times": [60, 120], "values": [0.0, 0.5, 0.0]}
{"type": "periodic", "period": 3600, "phase": 0, "interpolation": "hold", "times": [1800], "values": [0.0, 0.2]}
```

`linear` interpolates between the points and is clamped outside them; `hold` is piecewise constant with the value
`values[i]` on `[times[i-1], times[i])` (so `values` has one element more than `times`); `periodic` repeats a
`linear` or `hold` pattern.

By default the times are simulation times, so a step at `"time": 300` fires at t = 300 s whatever the moment the
command was received. `"relative_times": true` at the top of a delay or drop function makes every instant an offset
from the moment the function takes effect: the command's `t_start`, or the current time for an immediate command.
Instants are the `time` of a step, the `start` and `end` of a ramp, the `times` of a linear or hold function, the
`phase` of a periodic function and `first_transition_at`; durations (means, sojourn times, delays) are never
shifted. "In 5 s, for 10 s" on a pair of links:

```json
{"command": "change_network_characteristics",
 "links": [{"from": "ARP_2", "to": "SCADA"}, {"from": "SCADA", "to": "ARP_2"}], "nodes": [],
 "drop_function": {"type": "outage_repair", "relative_times": true, "first_transition_at": 5,
                   "up_duration": {"type": "exponential", "mean": 1000000},
                   "down_duration": {"type": "fixed", "value": 10}}}
```

The getters (`get_link_characteristics`, ...) return the function as it was sent, with `relative_times`.

The DSL sets the constant `fixed` and `gauss` delays and the `fixed` and `random` drops, with its own relative
times; the other functions and the time functions are not reachable from it.

### 2.3. Delay functions

```json
{"type": "fixed", "delay": 0.1}
{"type": "fixed", "delay": {"type": "ramp", "start": 100, "end": 160, "from": 0.1, "to": 2.0}, "fifo": true}
{"type": "gauss", "mean": 0.1, "stddev": 0.02, "min": 0.0, "fifo": true}
{"type": "lognormal",   "mean": 0.12, "stddev": 0.04, "shift": 0.02, "fifo": true}
{"type": "gamma",       "mean": 0.12, "stddev": 0.04, "shift": 0.02}
{"type": "exponential", "mean": 0.05, "shift": 0.02}
{"type": "uniform",     "min": 0.05, "max": 0.15}
{"type": "pareto",      "scale": 0.05, "alpha": 2.5, "shift": 0.0}
{"type": "weibull",     "scale": 0.1,  "shape": 1.5, "shift": 0.0}
{"type": "distribution", "distribution": {"type": "lognormal", "mean": 0.12, "stddev": 0.04}, "fifo": true}
```

Parameters are in seconds and describe the delay itself (`mean` and `stddev` of a `lognormal` are the mean and
standard deviation of the delay, not of its logarithm), so they can be read off a measurement campaign directly.
`shift` is the deterministic part of the delay (propagation, minimum processing); the random part is added to it.
Every parameter accepts a time function. A zero `stddev` (or a `uniform` with `max` equal to `min`) gives the constant
delay; a negative `stddev`, or a constant `max` below `min`, is refused.

### 2.4. Drop functions

```json
{"type": "fixed",  "value": true}
{"type": "random", "value": 0.01}
{"type": "random", "value": {"type": "step", "time": 300, "before": 0.0, "after": 0.3}}
{"type": "gilbert_elliott", "mean_good_duration": 600, "mean_bad_duration": 2, "p_loss_good": 0.0, "p_loss_bad": 1.0}
{"type": "outage_repair",
 "up_duration":   {"type": "exponential", "mean": 36000},
 "down_duration": {"type": "lognormal", "mean": 600, "stddev": 300},
 "first_transition_at": 120}
```

- `gilbert_elliott`: the element alternates between a GOOD and a BAD state with exponential sojourn times (seconds);
  a message is lost with probability `p_loss_good` or `p_loss_bad` (defaults 0 and 1, the classical Gilbert model;
  both accept time functions). Stationary loss probability `(Tg·pg + Tb·pb) / (Tg + Tb)`; mean burst length for a
  message rate `r` and `p_loss_bad = 1`: about `r · Tb`. Fit `Tg`, `Tb` from a loss trace with the NTIA
  [gilbert-elliot-model](https://github.com/NTIA/gilbert-elliot-model) tools (loss rate and mean burst length map
  directly to the two durations). The element stays *available*: bursts do not trigger a CG.
- `outage_repair`: the element alternates between UP periods (`up_duration`, e.g. exponential with mean MTTF) and
  DOWN periods (`down_duration`, e.g. lognormal repair time with mean MTTR); any distribution of section 2.3 is
  accepted. While DOWN every message is dropped and the element is **unavailable**, which drives `MonitoredPath` and
  the CG resend on recovery exactly like a `fixed`/`true` drop pushed and removed by the Game Master. The transitions
  are scheduled on the orchestrator event queue, so a path comes back at the right simulation time even if no message
  crosses it. `first_transition_at` forces the first change of state (a planned outage at a known time; it cannot be earlier than
  the moment the function takes effect);
  `start_up: false` starts in the DOWN state. Long-run availability with exponential durations: MTTF / (MTTF + MTTR).

`makesUnavailable()` semantics: `fixed true`, `random` with a constant rate ≥ 0.99, and `outage_repair` while DOWN
make an element unavailable. A time-varying `random` rate never does (availability is an on/off notion; a rate
trajectory is a degradation).

## 3. Properties and how they are enforced

| Property | Rule implemented | Test |
|---|---|---|
| Composability | Delays add (each element shifts `time_received`); a drop anywhere drops the message, so the survival probability of a path of independent elements is the product of the element survival probabilities; availability of a path is the AND of its elements (unchanged `MonitoredPath`) | `Composition.*` in `test_stochastic_processes.cpp` |
| Causality | No delay function returns a negative delay (`gauss` clamped at `min`, distributions shifted and non-negative, time functions validated at load); `CommunicationElement` asserts it on every application | `DistributionDelayFunction.*`, `GaussianDelayFunction.*` |
| Ordering | `fifo: true` on an element raises a delivery time to the last departure of that element; applied on every element of a path it holds end to end | `FifoGuard.*`, `Composition.PathDelayIsTheSumOfElementDelaysAndFifoHoldsEndToEnd` |
| Time consistency of stateful processes | Messages reach an element at non-monotonic times (different path delays, look-ahead). `TwoStateTrajectory` keeps the drawn transitions of the last 60 s so that the state at any such time is the same whatever the order of the queries | `GilbertElliott.StateIsConsistentForNonMonotonicQueries` |
| Traffic independence of trajectories | Sojourn draws use a dedicated RNG; the Bernoulli draws use a second one. The GOOD/BAD and UP/DOWN trajectories are therefore the same whatever the traffic | by construction (two engines per process) |
| Reproducibility | Seeds derived with FNV-1a + SplitMix64 from `(seed, element name, stream id)`; one engine per function | `Seeding.*`, `GilbertElliott.ReproducibleAndSerialisable` |
| Serialisability / replay | Engines serialised through their stream operators; trajectories, FIFO guards and time functions are plain data; polymorphic functions registered with ser20 | `*Serialisation*` tests, `DelayFunctions.PolymorphicSerialisationContinuesTheSameTrajectory` |
| Observability | `CommunicationElement::getElementState()`, `InformationFlowModel::getNodeState/getLinkState` | `*.state()` assertions |
| Performance | Per message: one or two RNG draws and a binary search in a short vector | `bench_functions` (below) |
| Thread safety | One mutex guards the state of all elements: the simulation thread holds it while it propagates a message or updates an availability, the threads serving Game Master commands and getters while they read or change characteristics. A change received while the simulation runs is applied by the simulation thread, as an event at the current simulation time | live session with `live_gm_driver.py` on an assert-enabled build (section 5) |
| Compatibility of configurations | `fixed`, `gauss`, `random` and the `fixed` drop keep their syntax | the examples load unchanged |

Throughput on one core (AMD Ryzen 9 9900X VM, g++ 14, `-O2`), 5 million applications per function:

| Function | M msg/s | ns/msg |
|---|---|---|
| FixedDelay, constant | 57 | 18 |
| FixedDelay, ramp + fifo | 52 | 19 |
| GaussianDelay | 31 | 33 |
| DistributionDelay lognormal + fifo | 14 | 70 |
| DistributionDelay gamma | 16 | 64 |
| DistributionDelay pareto | 24 | 42 |
| DistributionDelay exponential with mean(t) | 27 | 37 |
| RandomDrop, constant | 263 | 4 |
| RandomDrop, step | 181 | 6 |
| GilbertElliottDrop (Tg 100 s, Tb 2 s) | 304 | 3 |
| GilbertElliottDrop (10 ms sojourns) | 48 | 21 |
| OutageRepairDrop | 424 | 2 |

A national-scale case (about 500 000 signals/s on paths of about five elements) needs a few million element
applications per second: the slowest function leaves a factor of five on one core.

## 4. Tests and benchmark

The tests are built with the other orchestrator tests and run with them (`make tests`); `make ifm-tests` builds and
runs them alone:

```bash
cd Orchestrator/build
cmake -DORCHESTRATOR_BUILD_TESTS=ON ..
make ifm-tests
make ifm_bench_functions && ./ifm-models/tests/ifm_bench_functions
```

They need neither NATS, ClickHouse nor Dynawo. Statistical tests use fixed seeds and tolerances of a few percent with
10⁵ to 10⁶ samples.

## 5. 4-bus example

`docs/orchestrator/examples/4Bus` holds a variant of the example that uses these functions: point
`input_files.cyber_config_file` at `cyber_config_stochastic.json` and `input_files.scenario_file` at
`scenarios_stochastic.json`, and set `[information_flow_model] seed`.

- `cyber_config_stochastic.json` is the baseline: lognormal delay with FIFO and Gilbert-Elliott loss on every RTU to
  ARP link, a constant delay with FIFO on the ARP to SCADA links.
- `scenarios_stochastic.json` holds the contingencies: at 30 s an outage of node `substation_2` with a random repair
  time, at 40 s a delay ramping from 0.1 s to 1.0 s over 20 s on the ARP to SCADA links, at 50 s an outage of both
  `ARP_2`–`SCADA` links "in 5 s for 10 s", from 60 s to 80 s a 20 % loss on `ARP_1` to `SCADA`, and at 70 s a loss
  rate ramping from 0 to 0.8 over 20 s on `substation_3` to `ARP_2`.

`Orchestrator/ifm-models/tests/live_gm_driver.py` plays a trainer on the stock example (`cyber_config.json`, empty
scenario file, `speedup = 1`): it sends `change_network_characteristics` and getter commands on
`GameMasterControl.Trainer` at chosen simulation times (a refused command, relative outages and ramps, a change while
paused, a delayed command) and prints every reply.

## 6. Known limits

- The two-state trajectories answer queries up to 60 s in the past of their latest query (`history_window_`);
  a path with more than 60 s of accumulated delay would see the committed state.
- `outage_repair` draws the next duration with the distribution parameters evaluated at the time of the transition,
  so time-varying MTTF/MTTR are supported but a change of parameters does not affect a sojourn already drawn.
- A dump containing plugin functions needs the same plugin listed in the configuration used for the replay.
- A plugin cannot be unloaded or reloaded in a running process; the Docker image installs `libifm_models.so` in `lib`
  but the compose files do not reference it (the models are bundled by default).
- The Game Master view does not show the state of an element; the commands `get_node_state`, `get_link_state` and
  `get_network_state` return it ([ifm_configuration.md, section 7.4](ifm_configuration.md#74-state-of-the-elements)).
- A Game Master command replaces a drop function; replacing an `outage_repair` restarts its trajectory (the previous
  one is invalidated through a generation counter, so no stale callback fires).
