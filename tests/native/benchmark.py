"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Throughput benchmark of the orchestrator on a synthetic case, see README.md
"""

import argparse
import gzip
import itertools
import json
import re
import statistics
import sys
import tempfile
import time
from datetime import datetime
from pathlib import Path

from native_stack import ORCHESTRATOR_DIR, NativeStack, write_mock_launcher
from synthetic_case import add_case_arguments, generate_case

PERIOD = 1  # period of the synthetic case
# The first step publishes all the discrete curves (no previous value to compare to), so it is reported separately.
# The simulation clock is reset at t=2, the steps are regular from there
FIRST_REGULAR_STEP = 2
PROFILES = {"samply": "profile.json.gz", "perf": "perf.data"}


def split_profile(profile: Path, start_of_run: float) -> list[Path]:
    """Split a samply recording (Firefox Profiler format) between the initialisation and the simulation"""
    with gzip.open(profile) as file:
        content = json.load(file)
    boundary = start_of_run * 1000 - content["meta"]["startTime"]  # ms
    # Else the busiest thread is the one selected, which is not always the simulation
    busy = [i for i, thread in enumerate(content["threads"]) if sum(thread["samples"]["threadCPUDelta"]) > 100_000]  # 0.1 s
    content["meta"]["initialVisibleThreads"] = busy
    content["meta"]["initialSelectedThreads"] = [i for i in busy if content["threads"][i]["isMainThread"]]
    all_samples = [thread["samples"] for thread in content["threads"]]
    outputs = []
    for phase, keep in ("init", lambda t: t < boundary), ("run", lambda t: t >= boundary):
        for thread, samples in zip(content["threads"], all_samples):
            times = samples["time"] if "time" in samples else list(itertools.accumulate(samples["timeDeltas"]))
            kept = [i for i, t in enumerate(times) if keep(t)]
            columns = {key: [column[i] for i in kept] for key, column in samples.items() if isinstance(column, list)}
            columns.pop("timeDeltas", None)
            thread["samples"] = samples | columns | {"time": [times[i] for i in kept], "length": len(kept)}
            thread["samples"].pop("timeDeltas", None)
        outputs.append(profile.with_name(f"profile-{phase}.json.gz"))
        with gzip.open(outputs[-1], "wt") as file:
            json.dump(content, file)
    return outputs


def open_profile_commands(profiler: str, output_dir: Path, start_of_run: float) -> list[str]:
    if profiler == "samply":
        return [f"mise exec -- samply load '{path}'" for path in split_profile(output_dir / PROFILES["samply"], start_of_run)]
    boundary = start_of_run - time.time() + time.monotonic()  # Wall clock to the clock of the recording
    report = f"perf report --no-children -i '{output_dir / PROFILES['perf']}' --time"
    return [f"{report} ,{boundary:.3f}", f"{report} {boundary:.3f},"]


def profiler_command(profiler: str | None, output_dir: Path) -> list:
    """Command to run the orchestrator with"""
    if profiler == "samply":
        return ["samply", "record", "--save-only", "-o", output_dir / PROFILES["samply"], "--"]
    if profiler == "perf":
        # -k: the timestamps are then those of time.monotonic()
        return ["perf", "record", "-k", "CLOCK_MONOTONIC", "-F", "999", "--call-graph", "fp",
                "-o", output_dir / PROFILES["perf"], "--"]
    return []


def parse_log(log: str) -> tuple[float | None, dict[float, float]]:
    """Returns the wall clock time of the end of the initialisation, and that at which each simulated time is reached"""
    start_of_run, updates = None, {}
    for timestamp, simulated in re.findall(
            r"^\[([\d\-: .]+)\].*(?:Time update: ([\d.]+)|Starting simulation )", log, re.MULTILINE):
        wall_clock = datetime.fromisoformat(timestamp).timestamp()
        if simulated:
            updates[float(simulated)] = wall_clock
        else:
            start_of_run = wall_clock
    return start_of_run, updates


def main() -> int:
    parser = argparse.ArgumentParser(description="Throughput benchmark of the orchestrator on a synthetic case",
                                     formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    add_case_arguments(parser)
    parser.add_argument("--change-rate", type=float, default=0.01,
                        help="share of the discrete curves that change at each step (1: everything is updated, 0: nothing is)")
    parser.add_argument("--real-time", action="store_true",
                        help="run at the speed of the simulated time, instead of as fast as possible")
    parser.add_argument("--clickhouse", metavar="HOST:PORT", help="use this ClickHouse (HTTP port) instead of the mock")
    parser.add_argument("--profiler", choices=["samply", "perf"], help="profile the orchestrator (perf: Linux only)")
    parser.add_argument("--build-dir", type=Path, default=ORCHESTRATOR_DIR / "build-profiling",
                        help="where the orchestrator is built")
    parser.add_argument("--output-dir", type=Path, default=Path(__file__).parent / "results" / "benchmark",
                        help="where to write the logs and results")
    args = parser.parse_args()
    if args.duration < FIRST_REGULAR_STEP + 3:
        parser.error("the duration is too short to measure anything")
    output_dir = args.output_dir.resolve()
    prefix = profiler_command(args.profiler, output_dir)

    with tempfile.TemporaryDirectory() as case_dir, NativeStack(args.build_dir, output_dir, args.clickhouse) as stack:
        case_dir = Path(case_dir)
        print(f"Generating the case: {args.continuous} continuous and {args.discrete} discrete curves")
        launcher = write_mock_launcher(case_dir, stack.mock_dynawo_path, args.change_rate)
        generate_case(case_dir, launcher, args.continuous, args.discrete, args.substations, args.duration,
                      speedup=1 if args.real_time else 999, ifm=args.ifm, dsl_lines=args.dsl_lines, dsl_rate=args.dsl_rate)

        print(f"Running {args.duration} s of simulation, log: {stack.orchestrator_log}")
        start = time.time()
        stack.start_orchestrator("--from-toml", case_dir / "config.toml", prefix=prefix)
        return_code = stack.wait_for_orchestrator()
        total_time = time.time() - start
        messages = stack.nats_message_count()
        inserted = sum(stack.clickhouse.inserted_bytes.values()) if stack.clickhouse else None
        start_of_run, updates = parse_log(stack.orchestrator_log.read_text())

    if return_code != 0 or len(updates) < args.duration - 1:
        print(f"FAILED: {'stuck' if return_code is None else f'exit code {return_code}'}, {len(updates)} steps done, see {stack.orchestrator_log}")
        return 1

    times = sorted(updates)
    steps = [updates[b] - updates[a] for a, b in zip(times, times[1:]) if a >= FIRST_REGULAR_STEP]
    percentile_95 = statistics.quantiles(steps, n=20)[-1]
    updates_per_step = args.continuous + round(args.change_rate * args.discrete)
    # All the curves at the first step, then the updates. No step at the stop time. Times 2: Game Master and SCADA
    expected_messages = 2 * (args.continuous + args.discrete + (args.duration - 2) * updates_per_step)
    if args.ifm != "fixed":  # Some messages to the SCADA are lost, as configured
        expected_messages = round(0.95 * expected_messages)
    print(f"""
Curves read from Dynawo      {(args.continuous + args.discrete) / PERIOD:>12,.0f} /simulated s
Values published             {2 * updates_per_step / PERIOD:>12,.0f} /simulated s (half Game Master, half SCADA)
NATS messages, whole run     {messages:>12,}
Initialisation               {start_of_run - start:>12.1f} s
Total time                   {total_time:>12.1f} s""")
    if inserted is not None:
        print(f"Sent to ClickHouse           {inserted / 1e6:>12,.0f} MB")

    if args.real_time:
        lags = [updates[t] - updates[FIRST_REGULAR_STEP] - (t - FIRST_REGULAR_STEP) for t in times
                if t >= FIRST_REGULAR_STEP]
        print(f"Lag on real time             {max(lags):>12.2f} s max, {lags[-1]:.2f} s at the end")
        success = max(lags) < PERIOD
    else:
        print(f"First step (all values)      {updates[times[1]] - updates[times[0]]:>12.2f} s")
        print(f"Time per simulated second    {statistics.median(steps):>12.3f} s median, {percentile_95:.3f} s p95, "
              f"{max(steps):.3f} s max")
        print(f"Speed (median)               {PERIOD / statistics.median(steps):>12.1f} x real time")
        success = percentile_95 < PERIOD
    print("Real time: " + ("OK" if success else "NOT REACHED"))
    if messages < expected_messages:  # There are a few more: time updates, alarms...
        print(f"FAILED: messages lost, at least {expected_messages:,} expected")
        success = False
    if args.profiler:
        init, run = open_profile_commands(args.profiler, output_dir, start_of_run)
        print(f"Profile of the initialisation: {init}\nProfile of the simulation:     {run}")
    return 0 if success else 1


if __name__ == "__main__":
    sys.exit(main())
