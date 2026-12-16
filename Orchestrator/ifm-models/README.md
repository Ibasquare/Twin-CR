# ifm-models

Delay, drop and corruption models of the information flow model, kept outside the core.

- `StochasticProcesses.h`: building blocks (time functions, non-negative distributions, FIFO guard, two-state trajectories).
- `StochasticDelayFunctions.h`, `StochasticDropFunctions.h`: the functions, implementing the core interface of
  `../InformationFlowModel/DelayFunctions.h` and `DropFunctions.h`.
- `QueueingProcesses.h`, `QueueDelayFunction.h`: the `queue` delay function (`docs/orchestrator/ifm_queueing.md`).
- `NetworkGenerator.h`, `NetworkProfiles.h`: seeded graph-to-queue-network generator and built-in link/node profiles
  (`docs/orchestrator/ifm_network_generator.md`).
- `ContingencyPatterns.h`: short Game Master patterns such as major router failure and DDoS.
- `RelativeTimes.h`: `"relative_times": true`, instants counted from the activation of a function.
- `IntegrityFunctions.h`: corruption functions that falsify chosen signals during a time window (bias, drift, frozen
  value, replay, wrong state...), credible or not (`docs/orchestrator/ifm_configuration.md`, section 5.2).
- `Plausibility.h`: the plausibility check of a value, which defines credible and non-credible.
- `Register.cpp`: registration under the JSON `type` names (`IFM_REGISTER_DELAY_FUNCTION`, `IFM_REGISTER_DROP_FUNCTION`,
  `IFM_REGISTER_CORRUPTION_FUNCTION`).
- `tests/`: GoogleTest executables built with `ORCHESTRATOR_BUILD_TESTS` and run with `make ifm-tests`; benchmarks
  `ifm_bench_functions` (cost per function) and `ifm_bench_national` (6000 substations, 500 000 messages per simulated
  second). Run `ifm_bench_national` before and after any change to a model: real time at national scale is a requirement.

Built as an object library linked into `orchestrator_exec` (CMake option `IFM_BUNDLE_MODELS`) and as the plugin
`libifm_models.so` (`IFM_BUILD_PLUGIN`, Linux and macOS) loadable with
`[information_flow_model] plugins = ["libifm_models.so"]`. An installed executable also searches its sibling install
library directory. The offline `ifm_generate_network` tool is built and installed with `IFM_BUILD_TOOLS`.

## Adding a model

1. Write a class deriving from `DelayFunction`, `DropFunction` or `CorruptionFunction`: `apply` (or `applyWithLoss`
   for a delay function that can lose messages), `state`, `serialize` (whole state, RNG
   included, with `SER20_REGISTER_TYPE`); a drop function with an internal availability process also implements
   `makesUnavailable`, `nextAvailabilityTransition(now)` and `availableAt(t)`.
2. Register a factory in `Register.cpp` taking the JSON object and an `ifm::FunctionContext` (seed of the function's
   random stream, simulation time at creation). Use `context.seed` for every engine: never a fixed or wall-clock seed.
3. Add unit tests in `tests/` (composition along a path, causality, reproducibility, dump/restore) and document the
   JSON syntax in `docs/orchestrator/ifm_configuration.md` (reference of every option) and in the page of the model.

Nothing in `../InformationFlowModel` needs to change.
