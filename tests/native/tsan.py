"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Run the orchestrator built with ThreadSanitizer on the 4Bus example, with mock_dynawo, while commands are continuously sent on
all the interfaces that other threads listen to: Game Master and HMI (NATS), DSL (HTTP). Fails if a data race is reported.
"""

import argparse
import asyncio
import json
import random
import re
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.request
from collections import Counter
from pathlib import Path

import nats

from native_stack import ORCHESTRATOR_DIR, REPO_ROOT, NativeStack, edit_config, write_mock_launcher

EXAMPLE = REPO_ROOT / "docs" / "orchestrator" / "examples" / "4Bus"
SUPPRESSIONS = Path(__file__).parent / "tsan.supp"

# The commands are generated from the schemas: all those of command.json, with every variant of their parameters. Only the
# values that depend on the example are given here, by name of the property (or title of the schema)
SCHEMAS = REPO_ROOT / "schemas" / "Orchestrator" / "Requests"
SCENARIO_HANDLER = ORCHESTRATOR_DIR / "ScenarioHandler" / "ScenarioHandler.cpp"
STRINGS = {
    "id": "NETWORK_PL1_breaker1_state_value", "command_id": "NETWORK_PL1_breaker1_state_value", "tase2_id": "PL1_breaker1",
    "iidm_id": "PL1_breaker1", "dynamic_model": "PL1", "attribute": "state", "topic": "substation_1",
    "Node": "substation_1", "source": "SCADA", "destination": "substation_1", "from": "ARP_2", "to": "SCADA",
    "fromtype": "ARP", "totype": "SCADA", "link_type": "wan_iccp", "profile": "wan_iccp", "backup_type": "wan_iec104",
    "signals": "NETWORK_PL1_breaker1_state_value", "topics": "substation_1",
}
# The example has no purely dynamic model: an input with these properties is added to it
DYNAMIC_MODEL = {"model": "PL1", "model_lib": "DynamicModel", "kind": "state", "id": "NETWORK_PL1_breaker1_state_value",
                 "factor": 1, "simulator": "dynawo"}
# Used by many parameters: all their alternatives are only tried for the first one
TRIED_ONCE = {"time_function.json", "random_distribution.json", "duration.json"}
# The delay functions of type "pattern", and the updates of a "queue", are only valid on an element that has a queue: this
# link is given one before the other commands, and the generated ones do not replace it
QUEUE_LINK = {"from": "substation_1", "to": "ARP_1"}
# The same for the backup path of an element: this link is given a backup with a "queue"
BACKUP_QUEUE_LINK = {"from": "substation_2", "to": "ARP_1"}
# Forged messages leave from a node: the command that carries them names no link
FORGED_MESSAGES = "forged_messages"
# Their order matters: sent by command_rounds()
CLOCK_COMMANDS = {"pause", "resume", "fast_forward", "stop"}


def vary_one_at_a_time(options: list[list[dict]]) -> list[dict]:
    """Merge the first option of each list, then replace them one by one by the other options of their list"""
    def merge(parts) -> dict:
        return {key: value for part in parts for key, value in part.items()}

    first = [choices[0] for choices in options]
    return [merge(first)] + [merge(first[:i] + [other] + first[i + 1:])
                             for i, choices in enumerate(options) for other in choices[1:]]


def resolve(reference: str, document: dict) -> tuple[dict, dict]:
    """Returns the schema that a $ref designates ("file.json", "#/definitions/name" or both), and the document it belongs to"""
    if reference == "#":
        raise SystemExit('A schema that contains itself ("$ref": "#") needs "examples" where it does')
    file, _, pointer = reference.partition("#")
    if file:
        document = json.loads((SCHEMAS / file).read_text())
    schema = document
    for key in pointer.strip("/").split("/") if pointer else []:
        schema = schema[key]
    return schema, document


def instances(schema: dict, document: dict, already_tried: set[str], name: str = "") -> list:
    """Valid instances of a schema, such that each "oneOf" alternative is used at least once"""
    if reference := schema.get("$ref"):
        found = instances(*resolve(reference, document), already_tried, name)
        if reference in already_tried:
            return found[:1]
        already_tried |= {reference} & TRIED_ONCE
        return found
    if "const" in schema:
        return [schema["const"]]
    if "enum" in schema:
        return schema["enum"][:1]
    schema_type = schema.get("type")
    if isinstance(schema_type, list):
        schema_type = next(t for t in schema_type if t != "null")
    if schema_type != "string" and "examples" in schema:
        return schema["examples"][:1]
    if "oneOf" in schema:
        return [instance for alternative in schema["oneOf"] for instance in instances(alternative, document, already_tried, name)]
    if "allOf" in schema:
        return vary_one_at_a_time([instances(part, document, already_tried) for part in schema["allOf"]])
    match schema_type:
        case "object":
            properties = schema.get("properties", {})
            if undescribed := set(schema.get("required", [])) - set(properties):
                raise SystemExit(f"The schema of '{name}' requires {undescribed} without describing it: add it to its "
                                 '"properties", or give "examples"')
            return vary_one_at_a_time([[{key: value} for value in instances(property_schema, document, already_tried, key)]
                                       for key, property_schema in properties.items()])
        case "array":
            return [[item] for item in instances(schema["items"], document, already_tried, name)]
        case "boolean":
            return [False, True]
        case "integer":
            return [1]
        case "number":
            return [0.1]
        case "null":
            return [None]
    for key in (name, schema.get("title")):
        if key in STRINGS:
            return [STRINGS[key]]
    raise SystemExit(f"No example value for the new property '{name}': add it to STRINGS in {__file__}")


def delay_type(command: dict) -> str | None:
    return command.get("delay_function", {}).get("type")


def needs_queue(command: dict) -> bool:
    return delay_type(command) == "pattern" or command.get("delay_function", {}).get("update", False)


def forges_messages(command: dict) -> bool:
    return any(function.get("pattern") == FORGED_MESSAGES for function in command.get("corruption_functions", []))


def generate_commands(schema: str) -> list[dict]:
    commands = instances({"$ref": schema}, {}, set())
    handled = set(re.findall(r'\{"(\w+)", Command::\w+\}', SCENARIO_HANDLER.read_text()))
    if not handled:
        raise SystemExit(f"No table of commands found in {SCENARIO_HANDLER}")
    if missing := handled - {command.get("command") for command in commands}:
        raise SystemExit(f"Commands of {SCENARIO_HANDLER} without a schema in {SCHEMAS}/command.json: {missing}")
    for command in commands:
        if needs_queue(command):
            command["links"] = [QUEUE_LINK]
            command["nodes"] = []
        elif needs_queue(command.get("backup") or {}):
            command["links"] = [BACKUP_QUEUE_LINK]
            command["nodes"] = []
        elif forges_messages(command):
            command["links"] = []
    return [command for command in commands if command.get("command") not in CLOCK_COMMANDS]


def command_rounds(commands: list[dict], seed: int):
    """Endless sequence: at each round, all the commands in a random order, a quarter of them while paused"""
    order = random.Random(seed)
    while True:
        order.shuffle(commands)
        quarter = len(commands) // 4
        yield from [{"command": "pause"}, *commands[:quarter], {"command": "resume"}, *commands[quarter:],
                    {"command": "fast_forward"}, {"command": "resume"}]


async def send_nats_commands(stack: NativeStack, subject: str, schema: str, seed: int, replies: Counter) -> None:
    """Send the commands of the schema until cancelled"""
    async with await nats.connect(stack.nats_url) as connection:
        for command in command_rounds(generate_commands(schema), seed):
            reply = json.loads((await connection.request(subject, json.dumps(command).encode(), timeout=10)).data)
            name = command.get("command", "control")
            replies[f"{subject} {name}: {reply['status']}"] += 1
            await asyncio.sleep(0.02)


def http(stack: NativeStack, method: str, path: str, body: dict | None = None) -> bytes:
    request = urllib.request.Request(stack.dsl_url + path, method=method, data=json.dumps(body).encode() if body else None)
    with urllib.request.urlopen(request, timeout=10) as response:
        return response.read()


def dsl_round(stack: NativeStack, replies: Counter) -> None:
    """One call to each endpoint of the DSL web interface"""
    def command(text: str) -> dict:
        return {"dsl_command": text, "source": "tsan"}

    def call(method: str, path: str, body: dict | None = None) -> bytes:
        answer = http(stack, method, path, body)
        replies[f"DSL {method} {re.sub(r'[0-9]+', '<id>', path)}: OK"] += 1
        return answer

    call("POST", "/trainer/dsl_command", command('after 1 seconds, open switch "PL2_breaker2";'))
    call("POST", "/trainer/dsl_command", command('after 1000 seconds, open switch "PL3_breaker2";'))
    call("POST", "/completion", command('after 10 seconds, open switch "PL'))
    call("GET", "/status")
    call("GET", "/trainer/dsl")
    call("GET", "/trainer/dsl/initial")
    ready = [event["id"] for event in json.loads(call("GET", "/queue/list")) if event["status"] == "ready"]
    new_id = json.loads(call("PUT", f"/queue/{max(ready)}", command('at 2000 seconds, open switch "PL3_breaker2";')))["id"]
    call("DELETE", f"/queue/{new_id}")


async def send_dsl_commands(stack: NativeStack, replies: Counter) -> None:
    while True:
        await asyncio.to_thread(dsl_round, stack, replies)
        await asyncio.sleep(0.05)


async def run(stack: NativeStack, config: Path, duration: float) -> Counter:
    stack.start_orchestrator("--from-nats", env={"TSAN_OPTIONS": ":".join([
        f"suppressions={SUPPRESSIONS}", f"log_path={stack.output_dir / 'tsan'}", "exitcode=0", "history_size=7",
        "second_deadlock_stack=1"])})
    replies = Counter()
    async with await nats.connect(stack.nats_url) as connection:
        async def start(message: dict, expected: str) -> None:
            end = time.monotonic() + 60
            while True:
                try:
                    reply = json.loads((await connection.request("Start", json.dumps(message).encode(), timeout=60)).data)
                    break
                except nats.errors.NoRespondersError:  # Not subscribed yet
                    if time.monotonic() > end:
                        raise
                    await asyncio.sleep(0.1)
            if reply["status"] != expected:
                raise RuntimeError(f"Start failed: {reply['status']}")

        await start({"config_path": str(config)}, "READY")
        await start({"command": "start"}, "STARTED")

        async def game_master_command(**command) -> dict:
            reply = await connection.request("GameMasterControl.tsan", json.dumps(command).encode(), timeout=10)
            return json.loads(reply.data)

        queue = next((command["delay_function"] for command in generate_commands("game_master_control.json")
                      if delay_type(command) == "queue" and not needs_queue(command)), None)
        if queue:
            for link, change in ((QUEUE_LINK, {"delay_function": queue}),
                                 (BACKUP_QUEUE_LINK, {"backup": {"switchover": 1, "delay_function": queue}})):
                reply = await game_master_command(command="change_network_characteristics", links=[link], **change)
                if reply["status"] != "OK":
                    raise RuntimeError(f"Queue refused: {reply['status']}")
                end = time.monotonic() + 60
                while '"queue"' not in json.dumps(await game_master_command(command="get_link_characteristics", link=link)):
                    if time.monotonic() > end:  # Only applied at the next time step
                        raise RuntimeError("Queue not applied")
                    await asyncio.sleep(0.1)

        senders = [asyncio.create_task(sender) for sender in (
            send_nats_commands(stack, "GameMasterControl.tsan", "game_master_control.json", 1, replies),
            send_nats_commands(stack, "GameMasterControl.tsan2", "game_master_control.json", 2, replies),
            send_nats_commands(stack, "HMIControl.tsan", "hmi_control.json", 3, replies),
            send_dsl_commands(stack, replies),
        )]
        done, _ = await asyncio.wait(senders, timeout=duration, return_when=asyncio.FIRST_EXCEPTION)
        for sender in senders:
            sender.cancel()
        await asyncio.gather(*senders, return_exceptions=True)
        for sender in done:
            sender.result()  # Raise its exception

        stopped = await connection.subscribe("stop")
        await connection.request("GameMasterControl.tsan", b'{"command": "stop"}', timeout=10)
        await stopped.next_msg(timeout=60)  # Sent at the very end
    return replies


def main() -> int:
    parser = argparse.ArgumentParser(description="Look for data races in the orchestrator",
                                     formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    parser.add_argument("--duration", type=float, default=60, help="real time during which commands are sent (s)")
    parser.add_argument("--build-dir", type=Path, default=ORCHESTRATOR_DIR / "build-tsan",
                        help="where the orchestrator is built")
    parser.add_argument("--output-dir", type=Path, default=Path(__file__).parent / "results" / "tsan",
                        help="where to write the logs and results")
    args = parser.parse_args()
    output_dir = args.output_dir.resolve()
    if not (EXAMPLE / "game_master_outputs.json").exists():
        raise SystemExit(f"The mapping of the example is missing, generate it with {EXAMPLE}/cfg.sh")
    for old_report in output_dir.glob("tsan.*"):
        old_report.unlink()

    errors = []
    replies = Counter()
    with tempfile.TemporaryDirectory() as case_dir, NativeStack(args.build_dir, output_dir) as stack:
        case_dir = Path(case_dir) / "4Bus"
        shutil.copytree(EXAMPLE, case_dir, ignore=shutil.ignore_patterns("outputs"))
        # Short periods and state dumps: more interactions between the threads
        edit_config(case_dir / "config.toml", speedup=1, period=0.1, dump_period=1,
                    myEnvDynawo_path=write_mock_launcher(case_dir, stack.mock_dynawo_path, change_rate=0.1))
        # Stochastic functions have a state, also read by the get_*_characteristics commands
        for file in ("cyber_config", "scenarios"):
            shutil.copy(case_dir / f"{file}_stochastic.json", case_dir / f"{file}.json")
        inputs = case_dir / "game_master_inputs.json"
        inputs.write_text(json.dumps(json.loads(inputs.read_text()) + [DYNAMIC_MODEL]))
        jobs = case_dir / "4Bus.jobs"
        jobs.write_text(re.sub('couplingTimeStep="[^"]*"', 'couplingTimeStep="0.1"',
                               re.sub('stopTime="[^"]*"', 'stopTime="1000000"', jobs.read_text())))
        try:
            replies = asyncio.run(run(stack, case_dir / "config.toml", args.duration))
        except Exception as e:
            errors.append(f"{type(e).__name__}: {e}")
        else:
            return_code = stack.wait_for_orchestrator()
            if return_code != 0:
                errors.append("the orchestrator is stuck" if return_code is None else f"exit code {return_code}")

    print("Replies to the commands:")
    for reply, count in sorted(replies.items()):
        print(f"{count:6} {reply}")
        if not reply.endswith(": OK"):
            errors.append(f"unexpected reply: {reply}")

    reports = "".join(report.read_text() for report in sorted(output_dir.glob("tsan.*")))
    summaries = Counter(re.findall(r"^SUMMARY: ThreadSanitizer: (.*)$", reports, re.MULTILINE))
    for summary, count in summaries.most_common():
        errors.append(f"{count} x {summary}")
    if errors:
        print(f"\nFAILED, see the logs and reports in {output_dir}\n  " + "\n  ".join(errors))
        return 1
    print("\nNo data race found")
    return 0


if __name__ == "__main__":
    sys.exit(main())
