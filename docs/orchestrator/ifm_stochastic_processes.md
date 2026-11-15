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

The code lives in `Orchestrator/InformationFlowModel/`:

- `StochasticProcesses.h`: self-contained building blocks (`ifm::` namespace): seeding, `TimeFunction`,
  `ShiftedDistribution`, `FifoGuard`, `TwoStateTrajectory`, `GilbertElliottProcess`, `OutageRepairProcess`.
- `DelayFunctions.h`, `DropFunctions.h`: the IFM functions built on them.
- `CommunicationElements.cpp`: JSON parsing, seeding, scheduling of availability transitions on the orchestrator queue.
- `tests/`: standalone unit, property and benchmark targets (no orchestrator needed).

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
with the existing `change_network_characteristics` scenario command (the time function is evaluated against the
simulation clock, so a step at `"time": 300` fires at t = 300 s whatever the moment the command was received).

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

## 5. Known limits and next steps

- The two-state trajectories answer queries up to 60 s in the past of their latest query (`history_window_`);
  a path with more than 60 s of accumulated delay would see the committed state. Make it configurable if needed.
- `outage_repair` draws the next duration with the distribution parameters evaluated at the time of the transition,
  so time-varying MTTF/MTTR are supported but a change of parameters does not affect a sojourn already drawn.
- Dumps written before this change cannot be read (serialised layout of `FixedDelay`, `GaussianDelay`, `RandomDrop`
  and `CommunicationElement` changed). The dump is per simulation, so this only matters for replaying old runs.
- Event intensities (non-homogeneous Poisson, Hawkes) are not needed by the channel models above; they belong to the
  state-based track (track C of issue #88) where they drive element state changes.
- `getNodeState`/`getLinkState` are not yet exposed as scenario commands or on the Game Master view.
- A Game Master command currently replaces a drop function; replacing an `outage_repair` restarts its trajectory
  (the previous one is invalidated through a generation counter, so no stale callback fires).
- Calibration scripts (fit the parameters from packet-level simulation runs or IEC 104 traces) are the subject of
  track D of issue #88.
