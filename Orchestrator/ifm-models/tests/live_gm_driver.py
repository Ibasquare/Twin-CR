"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Live Game Master driver for the IFM check of issue #88 (manual tool, needs a running 4-bus session).

Sends change_network_characteristics and getter commands on GameMasterControl.Trainer at chosen simulation times,
as a trainer would during a session, and prints each reply as one JSON line. The simulation time comes from the
orchestrator's "time" NATS subject.

Usage: python3 live_gm_driver.py nats://localhost:4222 > driver.jsonl
Run it next to orchestrator_exec --from-toml on docs/orchestrator/examples/4Bus with cyber_config.json, an empty
scenario file, speedup = 1 and a seed; expected outcome in docs/orchestrator/ifm_stochastic_processes.md, section 6.
"""

import asyncio
import json
import sys

import nats

SUBJECT = "GameMasterControl.Trainer"
BOTH_ARP2_LINKS = [{"from": "ARP_2", "to": "SCADA"}, {"from": "SCADA", "to": "ARP_2"}]

PLAN = [
    (8, "C0 typo in the function type", {
        "command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
        "drop_function": {"type": "outage_repiar", "first_transition_at": 0},
    }),
    (12, "C1 immediate outage of ARP_2-SCADA in 5 s for 10 s (relative times)", {
        "command": "change_network_characteristics", "nodes": [], "links": BOTH_ARP2_LINKS,
        "drop_function": {"type": "outage_repair", "relative_times": True, "first_transition_at": 5,
                          "up_duration": {"type": "exponential", "mean": 1000000},
                          "down_duration": {"type": "fixed", "value": 10}},
    }),
    (35, "C2 read back the link function", {
        "command": "get_link_characteristics", "link": {"from": "ARP_2", "to": "SCADA"},
    }),
    (40, "C3 loss ramp on substation_1 from 0 to 0.9 over 20 s (relative times)", {
        "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "drop_function": {"type": "random", "relative_times": True,
                          "value": {"type": "ramp", "start": 0, "end": 20, "from": 0.0, "to": 0.9}},
    }),
    (50, "P0 pause", {"command": "pause", "t_start_from_now": 0}),
    (50, "P1 while paused: cut substation_2", {
        "command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
        "drop_function": {"type": "fixed", "value": True},
    }),
    (50, "P2 while paused: read substation_2", {"command": "get_node_characteristics", "node": "substation_2"}),
    (50, "P3 while paused: restore substation_2 (CG expected at resume)", {
        "command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
        "drop_function": {"type": "fixed", "value": False},
    }),
    (50, "P4 resume", {"command": "resume"}),
    (65, "C4 end the loss on substation_1", {
        "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "drop_function": {"type": "fixed", "value": False},
    }),
    (70, "C5 trainer cuts substation_4 (legacy fixed drop)", {
        "command": "change_network_characteristics", "nodes": ["substation_4"], "links": [],
        "drop_function": {"type": "fixed", "value": True},
    }),
    (80, "C6 trainer restores substation_4 (CG expected)", {
        "command": "change_network_characteristics", "nodes": ["substation_4"], "links": [],
        "drop_function": {"type": "fixed", "value": False},
    }),
    (85, "C7 scheduled in 5 s: outage of substation_3 2 s after activation for 5 s", {
        "command": "change_network_characteristics", "t_start_from_now": 5, "nodes": ["substation_3"], "links": [],
        "drop_function": {"type": "outage_repair", "relative_times": True, "first_transition_at": 2,
                          "up_duration": {"type": "exponential", "mean": 1000000},
                          "down_duration": {"type": "fixed", "value": 5}},
    }),
]


async def main(url: str) -> None:
    nc = await nats.connect(url)
    state = {"t": -1.0, "stopped": False}

    async def on_time(msg):
        state["t"] = json.loads(msg.data)["current_time"]

    async def on_stop(msg):
        state["stopped"] = True

    await nc.subscribe("time", cb=on_time)
    await nc.subscribe("stop", cb=on_stop)

    for t_target, label, command in PLAN:
        while state["t"] < t_target and not state["stopped"]:
            await asyncio.sleep(0.02)
        if state["stopped"]:
            print(json.dumps({"label": label, "skipped": "simulation stopped before"}), flush=True)
            continue
        sent_at = state["t"]
        try:
            response = await nc.request(SUBJECT, json.dumps(command).encode(), timeout=10)
            reply = json.loads(response.data)
        except Exception as e:  # timeout = orchestrator not answering (crashed or blocked)
            reply = {"error": repr(e)}
        print(json.dumps({"label": label, "sim_time_at_send": sent_at, "reply": reply}), flush=True)
        if label.startswith("P0"):
            await asyncio.sleep(2.0)  # let the pause take effect; the simulation time must stay at 50 meanwhile

    for _ in range(600):  # wait for the end of the simulation, up to 60 s
        if state["stopped"]:
            break
        await asyncio.sleep(0.1)
    print(json.dumps({"label": "end", "last_time": state["t"], "stopped": state["stopped"]}), flush=True)
    await nc.close()


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else "nats://localhost:4222"))
