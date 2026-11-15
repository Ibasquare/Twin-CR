# Information flow model: stochastic processes in time (track A of issue #88)

This page documents the stochastic building blocks added to the information flow model (IFM) on branch
`88_ifm_stochastic_processes`, the configuration syntax, the properties they guarantee and how they are tested.
The general IFM configuration (links, characteristics by element or by type) is described in
[README.md, section 4.4](README.md#44-cyber-configuration).

## 1. What changes

| Before (develop) | Now |
|---|---|
| Delay: `fixed`, `gauss` (unbounded, can be negative) | `fixed` with a time-varying delay, `gauss` clamped at `min` (default 0), and any non-negative distribution: `lognormal`, `gamma`, `exponential`, `uniform`, `pareto`, `weibull`, all with time-varying parameters |
| No ordering guarantee on a channel | `"fifo": true` on any delay function: a message is never delivered before the previous message that crossed the element |
| Drop: `fixed`, `random` (memoryless Bernoulli, constant rate) | `random` with a time-varying rate, `gilbert_elliott` (bursty loss, two-state Markov chain), `outage_repair` (alternating UP/DOWN periods driving the element availability and the CG mechanism) |
| Per-element seeds from `std::hash(name)` (implementation-defined), no global seed | Optional `[information_flow_model] seed` in `config.toml`; every element derives independent streams from `(seed, element name, stream id)` with a stable hash. Without the option, the legacy seeds are kept |
| Random states partially serialised (`RandomDrop` lost its rate) | Every function state, including RNG state and the two-state trajectories, round-trips through the dump/replay archives |
| Configuration only | `getElementState()` reports the live state of an element (availability, Markov state, next transition, last FIFO departure) |

The code is split between the core and a models library, so that new models never touch the core again:

- `Orchestrator/InformationFlowModel/` (core): the frozen model interface. `DelayFunctions.h` and `DropFunctions.h`
  hold the abstract classes (`apply`, `state`, `serialize`; for drop functions also `makesUnavailable`,
  `nextAvailabilityTransition(now)`, `availableAt(t)`) and the four legacy functions (`fixed`, `gauss`, `fixed` drop,
  `random`), `FunctionRegistry.h` the registries that build a function from its JSON `type`, the registration macros
  and the plugin loader, `Seeding.h` the seed derivation. `CommunicationElements.cpp` only asks the registries and
  schedules the availability transitions of stateful drop functions on the orchestrator queue.
- `Orchestrator/ifm-models/` (models): `StochasticProcesses.h` (`TimeFunction`, `ShiftedDistribution`, `FifoGuard`,
  `TwoStateTrajectory`, `GilbertElliottProcess`, `OutageRepairProcess`), `StochasticDelayFunctions.h`,
  `StochasticDropFunctions.h`, and `Register.cpp` which registers them under their JSON names. The models take over
  the legacy names `fixed`, `gauss` and `random` with a superset of their syntax (registrations carry a priority, so
  the static initialisation order does not matter).
- `Orchestrator/ifm-models/tests/`: standalone unit, property, registry/plugin and benchmark targets (no orchestrator needed).

The models reach the executable in one of two ways, from the same sources:

- **bundled** (CMake option `IFM_BUNDLE_MODELS`, default ON): the object library is linked into `orchestrator_exec`;
- **plugin** (`IFM_BUILD_PLUGIN`, default ON, builds `libifm_models.so`): listed in `config.toml`, the shared library
  is loaded with `dlopen` before the cyber configuration is parsed (and before a dump is restored). It is not linked
  against the core: its registry and ser20 symbols resolve against the executable, which exports exactly those
  (`Orchestrator/ifm-plugin-exports.list`). Only the same compiler and dependency versions as the executable are
  supported (C++ ABI).

```toml
[information_flow_model]
seed = 20261115
plugins = ["libifm_models.so"]   # absolute, or relative to the working directory, then to the executable's directory
```

Without the models (bundled off, no plugin) a configuration using them is refused at load with the list of available
types, e.g. `Unknown function type 'outage_repair'. Available types: fixed (core) random (core)`.

## 2. Configuration

### 2.1. Simulation seed

```toml
[information_flow_model]
seed = 20261115   # optional; same configuration + same seed => same results on any machine
```

### 2.2. Time-varying parameters

Wherever a delay function or a drop function takes a number, it also accepts a *time function* of the simulation
time (seconds since the start of the simulation):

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

A contingency is therefore described as a trajectory in the cyber configuration file itself, or pushed at run time
with the existing `change_network_characteristics` scenario command. By default the times are simulation times, so a
step at `"time": 300` fires at t = 300 s whatever the moment the command was received.

For live commands sent by a trainer, `"relative_times": true` at the top of a delay or drop function makes every
instant an offset from the moment the function takes effect: the command's `t_start`, the current time for an
immediate command, or 0 in the cyber configuration file. Instants are the `time` of a step, the `start` and `end` of a
ramp, the `times` of a linear or hold function, the `phase` of a periodic function and `first_transition_at`;
durations (means, sojourn times, delays) are never shifted. "In 5 s, for 10 s" on a pair of links:

```json
{"command": "change_network_characteristics",
 "links": [{"from": "ARP_2", "to": "SCADA"}, {"from": "SCADA", "to": "ARP_2"}], "nodes": [],
 "drop_function": {"type": "outage_repair", "relative_times": true, "first_transition_at": 5,
                   "up_duration": {"type": "exponential", "mean": 1000000},
                   "down_duration": {"type": "fixed", "value": 10}}}
```

The getters (`get_link_characteristics`, ...) return the function as it was sent, with `relative_times`.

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
Every parameter accepts a time function.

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
  crosses it. `first_transition_at` forces the first change of state (a planned outage at a known time);
  `start_up: false` starts in the DOWN state. Long-run availability with exponential durations: MTTF / (MTTF + MTTR).

`makesUnavailable()` semantics: `fixed true`, `random` with a constant rate ≥ 0.99, and `outage_repair` while DOWN
make an element unavailable. A time-varying `random` rate never does (availability is an on/off notion; a rate
trajectory is a degradation).

## 3. Properties and how they are enforced

| Property | Rule implemented | Test |
|---|---|---|
| Composability | Delays add (each element shifts `time_received`); a drop anywhere drops the message, so the survival probability of a path of independent elements is the product of the element survival probabilities; availability of a path is the AND of its elements (unchanged `MonitoredPath`) | `Composition.*` in `test_stochastic_processes.cpp` |
| Causality | No delay function returns a negative delay (`gauss` clamped at `min`, distributions shifted and non-negative, time functions validated at load) | `DistributionDelayFunction.*`, `GaussianDelayFunction.*` |
| Ordering | `fifo: true` on an element raises a delivery time to the last departure of that element; applied on every element of a path it holds end to end | `FifoGuard.*`, `Composition.PathDelayIsTheSumOfElementDelaysAndFifoHoldsEndToEnd` |
| Time consistency of stateful processes | Messages reach an element at non-monotonic times (different path delays, look-ahead). `TwoStateTrajectory` keeps the drawn transitions of the last 60 s so that the state at any such time is the same whatever the order of the queries | `GilbertElliott.StateIsConsistentForNonMonotonicQueries` |
| Traffic independence of trajectories | Sojourn draws use a dedicated RNG; the Bernoulli draws use a second one. The GOOD/BAD and UP/DOWN trajectories are therefore the same whatever the traffic | by construction (two engines per process) |
| Reproducibility | Seeds derived with FNV-1a + SplitMix64 from `(seed, element name, stream id)`; one engine per function; no `std::hash` | `Seeding.*`, `GilbertElliott.ReproducibleAndSerialisable` |
| Serialisability / replay | Engines serialised through their stream operators; trajectories, FIFO guards and time functions are plain data; polymorphic functions registered with ser20 | `*Serialisation*` tests, `DelayFunctions.PolymorphicSerialisationContinuesTheSameTrajectory` |
| Observability | `CommunicationElement::getElementState()`, `InformationFlowModel::getNodeState/getLinkState` | `*.state()` assertions |
| Performance | Per message: one or two RNG draws and a binary search in a short vector | `bench_functions` (below) |
| Backward compatibility | `fixed`, `gauss`, `random`, `fixed` drop keep their syntax; without a seed the legacy per-element seeds are kept | existing examples load unchanged (`gauss` is now clamped at 0: a draw below 0 was a bug) |

Throughput on one core (AMD Ryzen 9 9900X VM, g++ 14, `-O2`), 5 million applications per function:

| Function | M msg/s | ns/msg |
|---|---|---|
| FixedDelay, constant | 57 | 18 |
| FixedDelay, ramp + fifo | 52 | 19 |
| GaussianDelay (legacy) | 31 | 33 |
| DistributionDelay lognormal + fifo | 14 | 70 |
| DistributionDelay gamma | 16 | 64 |
| DistributionDelay pareto | 24 | 42 |
| DistributionDelay exponential with mean(t) | 27 | 37 |
| RandomDrop, constant | 263 | 4 |
| RandomDrop, step | 181 | 6 |
| GilbertElliottDrop (Tg 100 s, Tb 2 s) | 304 | 3 |
| GilbertElliottDrop (10 ms sojourns) | 48 | 21 |
| OutageRepairDrop | 424 | 2 |

The PSCC 2026 national case (about 500 000 signals/s on paths of about five elements) needs a few million element
applications per second: the slowest function leaves a factor of five on one core.

## 4. Tests and benchmark

```bash
cmake -S Orchestrator/InformationFlowModel/tests -B build-ifm-tests -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-ifm-tests
ctest --test-dir build-ifm-tests --output-on-failure
./build-ifm-tests/bench_functions
```

The test project fetches only header-only dependencies and GoogleTest; it does not need NATS, ZMQ, ClickHouse or
Dynawo. Statistical tests use fixed seeds and tolerances of a few percent with 10⁵ to 10⁶ samples.

## 5. End-to-end check on the 4-bus example (2026-11-15)

Run with the natively built `orchestrator_exec --from-toml` on `docs/orchestrator/examples/4Bus` (Dynawo 1.8, horizon
100 s, coupling step 1 s, `speedup = 5`, `log_all_events = true`), `cyber_config_stochastic.json`,
`scenarios_stochastic.json` and `[information_flow_model] seed = 20261115`. Configured processes: lognormal + FIFO
delay and Gilbert-Elliott loss on every RTU to ARP link; on the ARP to SCADA links a delay ramp 0.1 s to 1.0 s
between t = 40 and 60 s, FIFO, and a 20 % Bernoulli loss on [60, 80); an `outage_repair` on node `substation_2`
with a first outage at t = 30 s (lognormal repair, mean 60 s); pushed by the scenario file at t = 50 s, an
`outage_repair` on both `ARP_2`–`SCADA` links down on [55, 65), and at t = 70 s a ramped drop rate 0 to 0.8 on
`substation_3` to `ARP_2` between 70 and 90 s. Each run: 100 simulated seconds in 22 s wall, no error.

| Check | Result (ClickHouse tables of the run) |
|---|---|
| Outage drives availability and CG | `substation_2` delivers nothing on [30, 59.88); one CG to `substation_2` at t = 59.881 s (end of the drawn repair). Both `ARP_2` links are down on [55, 65): `substation_3` and `substation_4` deliver 0 of 95 and 0 of 105 messages per 5 s window there, and one CG to `ARP_2` at exactly t = 65.000 s |
| Time-varying rate | Deliveries of `substation_3` per 5 s window from t = 70: 88, 68, 54, 29, 17 of 95, then 18 of 95 at the 0.8 plateau (combined with the 20 % loss until 80 s) |
| Time-varying delay | Mean end-to-end delay of `substation_1`: 0.258 s before 40 s, 0.685 s on the ramp, 1.158 s after 60 s; minimum 0.156 s; no negative delay among 8336 deliveries |
| FIFO end to end | 0 batch inversions over 343 emission batches (a batch is the set of measurements of a substation emitted at one coupling instant); a later batch is never delivered before an earlier one has fully arrived |
| Reproducibility | Two runs with the same seed give identical `_MeasurementReceived` tables (8336 rows, same hash of id, topic, time_sent, time_received, value) and identical CGs; a run with seed 20261116 differs (8579 rows in the earlier configuration) |
| Loss window | All substations deliver 275 to 276 of 350 (or 153 of 190) messages on [60, 80), the configured 20 % |

The same case was then run with the models restructured as a library (section 1): once bundled in the executable and
once loaded as `libifm_models.so` through `plugins`. The two runs give bit-identical `_MeasurementReceived` tables
(8342 rows, same hash) and the same CGs at 59.881 s and 65.000 s; the executable built without models and without the
plugin refuses the configuration with the list of the two available drop types. The row count differs from the first
check (8336) because the `random` drop now draws from a 64-bit engine.

Two findings for the other tracks:

- **FIFO on batched emissions inflates the delay.** The 4-bus RTUs emit 35 measurements at the same instant; with a
  jittered FIFO channel every message of the batch waits for the slowest earlier draw, so the batch arrives between
  0.19 s (the nominal 0.01 + 0.08 + 0.1) and 0.28 s. This is the correct FIFO semantics, but the right model of a
  batch on a channel is serialisation at the link rate (queueing track B), not independent jitter draws.
- **Scenario file format.** `change_network_characteristics` reads `delay_function`, `drop_function` and
  `corruption_functions` at the top level of the command (README 4.3.5). The stock `4Bus/scenarios.json` nested them
  under a `characteristics` object, which the handler silently ignored; it is fixed on this branch.

Host-run notes: the orchestrator spawns Dynawo without inheriting the environment, so a wrapper script that exports
the library path (ICU 70 for the Ubuntu 22.04 Dynawo build) is needed when running outside the container; NATS and
ClickHouse come from `docker-compose-dependencies.yaml`.

## 6. Live Game Master check (2026-11-15)

The training use case: a trainer changes cyber contingencies live through the Game Master interface (NATS subject
`GameMasterControl.<source>`) while the operator works. Run on the 4-bus example in real time (`speedup = 1`), stock
`cyber_config.json`, empty scenario file, seed 20261115, bundled models; the commands were sent at the listed
simulation times by `Orchestrator/ifm-models/tests/live_gm_driver.py`, which records every reply.

| t (s) | Live command | Observed (ClickHouse of the run) |
|---|---|---|
| 8 | drop function with a typo in its type | reply `Unknown function type 'outage_repiar'. Available types: ...`; nothing changed, the simulation went on |
| 12 | outage of both `ARP_2`–`SCADA` links "in 5 s for 10 s" (`relative_times`) | substations 3 and 4 deliver nothing for messages sent in [17, 27); CG to `ARP_2` at 27 |
| 35 | `get_link_characteristics` | the function as sent, with `relative_times` |
| 40 | loss on `substation_1` ramping 0 to 0.9 over 20 s (`relative_times`) | delivered share per second falls from 9/10 to 0 or 1/10 between 40 and 60 |
| 50 | pause, cut `substation_2`, read it back, restore it, resume | change visible at once while paused; CG to `substation_2` at 50, after resume |
| 65 | `fixed` false on `substation_1` | full delivery again from 65 |
| 70, 80 | cut then restore `substation_4` (legacy `fixed` drop) | no delivery in [70, 80); CG to `substation_4` at 80 |
| 85 | `t_start_from_now` 5: outage of `substation_3` 2 s after activation for 5 s | no delivery in [92, 97); CG to `substation_3` at 97 |

The run was repeated on a build with asserts enabled (`-O2` without `NDEBUG`) to detect thread misuse. Before the fix
below it aborted at t = 80: restoring `substation_4` emitted the CG from the NATS thread
(`emit() must only be called from the main simulation thread`). The release build, which is what the Docker image
uses (`CMAKE_BUILD_TYPE` ends up as Release), hides the assert, so the CG and everything subscribed to it ran on the
NATS thread concurrently with the simulation. The path exists on develop through the legacy `fixed` drop.

Fix (core, three places): a live change of characteristics is applied on the main thread at the current simulation
time when the simulation runs (`InformationFlowModel::addCharacteristicsToNode/Link`), and at once while it is paused,
as before; a CG triggered off the main thread is emitted with `emitLater` (`MonitoredPath::updateAvailability`);
`Orchestrator::isPaused()` was added. After the fix the assert-enabled run completes without error, gives the
observations of the table, and its `_MeasurementReceived` table is identical to the release run's (8692 rows, same
hash); the scheduled 4-bus check of section 5 reproduces its earlier hash.

Not covered: the Argus Game Master user interface (commands were sent directly on NATS).

## 7. Known limits and next steps

- The two-state trajectories answer queries up to 60 s in the past of their latest query (`history_window_`);
  a path with more than 60 s of accumulated delay would see the committed state. Make it configurable if needed.
- `outage_repair` draws the next duration with the distribution parameters evaluated at the time of the transition,
  so time-varying MTTF/MTTR are supported but a change of parameters does not affect a sojourn already drawn.
- Dumps written before this change cannot be read (serialised layout of `CommunicationElement` changed, and the
  legacy names now map to new classes). The dump is per simulation, so this only matters for replaying old runs. A
  dump containing plugin functions needs the same plugin listed in the configuration used for the replay.
- A plugin cannot be unloaded or reloaded in a running process; the Docker image installs `libifm_models.so` in `lib`
  but the compose files do not reference it yet (the models are bundled by default).
- Event intensities (non-homogeneous Poisson, Hawkes) are not needed by the channel models above; they belong to the
  state-based track (track C of issue #88) where they drive element state changes.
- `getNodeState`/`getLinkState` are not yet exposed as scenario commands or on the Game Master view.
- A Game Master command currently replaces a drop function; replacing an `outage_repair` restarts its trajectory
  (the previous one is invalidated through a generation counter, so no stale callback fires).
- Calibration scripts (fit the parameters from packet-level simulation runs or IEC 104 traces) are the subject of
  track D of issue #88.
