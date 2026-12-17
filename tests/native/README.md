# Native runs of the orchestrator

Benchmark and ThreadSanitizer run of the orchestrator, without Docker nor Dynawo:

| External system | Replaced by |
|---|---|
| Dynawo | `mock_dynawo` (`Orchestrator/testing/MockDynawo.cpp`): same arguments, files and ZMQ protocol, but no physics |
| NATS | a real `nats-server`, installed by mise |
| ClickHouse | an HTTP server that accepts and discards everything (`native_stack.py`), or a real one with `benchmark.py --clickhouse HOST:PORT` |

Requirements: the [native build dependencies](../../docs/orchestrator/README.md#2-installation), java (ANTLR) and
`mise install`. Ports 5555 and 5556 (Dynawo) must be free, the others are picked at random.

## Benchmark

```bash
# From Twin-CR
mise run bench_orchestrator                    # build, then run as fast as possible
mise run bench_orchestrator --real-time        # check that the simulation follows real time
mise run bench_orchestrator --change-rate 1    # worst case: all values published at each step
mise run bench_orchestrator --ifm stochastic   # lognormal delays and bursty losses on all the communication links
mise run bench_orchestrator --ifm queue        # queues with a finite buffer on all the communication links
```

The synthetic case has:

- 500k curves, read from Dynawo every second, and each one is published both to the Game Master and to the SCADA: 100k
  continuous ones (TM) with a new value at each step, and 400k discrete ones (TS) published on change only (1 % of them change
  at each step by default);
- 5 communication links between each substation and the SCADA;
- a DSL scenario of 100k lines, like the replay of a real situation: 30 load changes per second. Most of it is after the end of
  the simulation: it is parsed and queued, but not applied (`--dsl-lines`, `--dsl-rate`).

See `mise run bench_orchestrator --help` for all the options.

The run fails if it is slower than real time, if messages are lost, or if the orchestrator is stuck. With the default
ClickHouse mock, the time ClickHouse needs to insert the data is not measured.

### Profiling

```bash
mise run bench_orchestrator --profiler samply  # Mac and Linux
mise run bench_orchestrator --profiler perf    # Linux only
```

On Ubuntu, install `perf` (not needed for samply) and allow the profiling by non-root users (needed for both):

```bash
sudo apt-get install -y linux-tools-common "linux-tools-$(uname -r)"
sudo sysctl kernel.perf_event_paranoid=1   # until the next reboot
# echo 'kernel.perf_event_paranoid = 1' | sudo tee /etc/sysctl.d/99-perf.conf   # optional: keep it after a reboot
```

The initialisation and the simulation are separated: how to open each of them is printed at the end. The `profiling`
build has the Release optimisations, plus symbols and frame pointers. Keep it unchanged until the profile is opened, as the
function names are read from it.

**samply**: `mise exec -- samply load tests/native/results/benchmark/profile-run.json.gz` (or `profile-init.json.gz`, or
`profile.json.gz` for the whole run) opens the [Firefox Profiler](https://profiler.firefox.com) in the browser. The page needs an
internet access, but reads the profile from a local server: nothing is uploaded, unless "Upload Local Profile" is used. Keep the
command running to have the function names. Then:

- click on a thread at the top, all the tabs only show the selected one: `orchestrator_exec` (selected at first) is the main
  thread, which runs the initialisation and the simulation. `NatsBroker` is the `PerformanceBroker`, that publishes to NATS. The
  idle threads are hidden, "tracks" button to show them;
- "Flame Graph" tab: width = share of the time, callers at the bottom. "Call Tree" with "Invert call stack": functions that
  take the most time by themselves;
- drag on the timeline to select a time range, and click on the magnifier to zoom in, e.g. on a slow step.

**perf**: drag and drop `profile-run.perf.gz` (or `profile-init.perf.gz`) from `tests/native/results/benchmark` on the
[Firefox Profiler](https://profiler.firefox.com), then as above. These files contain the function names, so they can be opened on
another machine. To share the results of a run, send the whole folder except `perf.data`, which is only usable where it was
recorded (`perf report -i perf.data`, or [Hotspot](https://github.com/KDAB/hotspot)).

## ThreadSanitizer

```bash
(cd docs/orchestrator/examples/4Bus && ./cfg.sh)  # once: generate the mapping (needs simulators/dynawo)
mise run tsan_orchestrator
```

Runs the 4Bus example while commands are sent continuously and concurrently on all the interfaces served by other threads
(Game Master and HMI over NATS, DSL over HTTP), with a state dump every second and stochastic communication links. The NATS
commands are generated from `schemas/Orchestrator/Requests`, so that new ones are covered; the DSL endpoints are listed in
`dsl_round()`. Fails on any data race, unexpected reply, or
abnormal exit. Reports are in `results/tsan/`. Known false positives go in `tsan.supp`.

The Cycosim interface is not covered: it only runs in the simulation thread.

The CI runs it every week, and on demand (`.github/workflows/tsan.yml`).
