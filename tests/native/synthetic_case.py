"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Generate a synthetic case of any size (default: that of a full national SCADA mapping) for mock_dynawo. It contains no real
grid data, and the network is not a valid one: it only has what the orchestrator reads.

Each curve is published once to the Game Master, and once to the SCADA through the information flow model
(5 links between each substation and the SCADA, with a fixed delay of 0.1 s each):
 - continuous curves (TM: P and Q of loads) have a new value at each step
 - discrete curves (TS: switch states) are only published on change
"""

import argparse
import json
from pathlib import Path

# Communication nodes between the substations (RTU) and the SCADA: type, number of nodes of the previous level per node
UPPER_LEVELS = [("GATEWAY", 5), ("ARP", 10), ("SWGW", 5), ("HUB", 5)]
# Functions of all the links, for --ifm. All have about the same mean delay. "stochastic" uses the functions of
# docs/orchestrator/ifm_stochastic_processes.md, with about 2 % of the messages lost over the 5 links. "queue" is that of
# docs/orchestrator/ifm_queueing.md: the same rate on all the links, high enough for the last ones, which carry half of the
# values each (about 25 Mbit/s with the default options, and all the curves of the first step at once: 0.13 s of work)
IFM_FUNCTIONS = {
    "fixed": {"delay_function": {"type": "fixed", "delay": 0.1}},
    "stochastic": {
        "delay_function": {"type": "lognormal", "mean": 0.1, "stddev": 0.03, "fifo": True},
        "drop_function": {"type": "gilbert_elliott", "mean_good_duration": 600, "mean_bad_duration": 2,
                          "p_loss_good": 0.0, "p_loss_bad": 1.0},
    },
    "queue": {"delay_function": {"type": "queue", "link_rate_bps": 1e9, "message_size_bytes": 64, "propagation_delay": 0.1,
                                 "max_backlog_seconds": 1}},
}
SWITCHES_PER_ALARM = 4
NAMESPACE = "http://www.rte-france.com/dynawo"


def generate_case(case_dir: Path, dynawo: Path, continuous: int, discrete: int, substations: int, duration: int,
                  speedup: float, ifm: str = "fixed", dsl_lines: int = 0, dsl_rate: int = 30) -> None:
    case_dir.mkdir(parents=True, exist_ok=True)
    gm_outputs, scada_outputs, gm_inputs, scada_inputs, alarms = [], [], [], [], []
    curves, connectors, loads = [], [], []
    iidm = {s: [] for s in range(substations)}

    def add_output(substation: int, equipment: str, kind: str, variable: str, **extra):
        dynawo_id = f"NETWORK_{variable}"
        curves.append(f'  <curve model="NETWORK" variable="{variable}"/>')
        name = f"S{substation:04}"
        common = {"equipmentId": equipment, "kind": kind, "topic": name, "dynawo_id": dynawo_id, "id": dynawo_id,
                  "factor": 1.0, "simulator": "dynawo"}
        discrete_output = {"publish_on_change": True} if kind == "state" else {}
        gm_outputs.append(common | {"substation": name, "voltage_level": f"{name}_VL"} | discrete_output)
        scada_outputs.append(common | {"source": name, "destination": "SCADA", "tase2": f"{equipment}_{kind}"}
                             | (discrete_output or {"period": 1}))

    def add_input(substation: int, equipment: str, kind: str, variable: str, model: str):
        dynawo_id = f"NETWORK_{variable}"
        connectors.append(f'  <blackBoxModel id="{dynawo_id}" lib="{model}"/>')
        common = {"equipmentId": equipment, "kind": kind, "id": dynawo_id, "simulator": "dynawo"}
        gm_inputs.append(common | {"factor": 1.0})
        scada_inputs.append(common | {"destination": f"S{substation:04}"})

    for i in range(continuous):
        substation, load, kind = i // 2 % substations, i // 2, "PQ"[i % 2]
        equipment = f"S{substation:04}_LOAD{load:06}"
        add_output(substation, equipment, kind, f"{equipment}_{kind}_value")
        if kind == "P":
            iidm[substation].append(f'<iidm:load id="{equipment}" loadType="UNDEFINED" p0="100" q0="10"/>')
            add_input(substation, equipment, kind, f"{equipment}_PRefPu_value", "DYNModelUpdatableDiscrete")
            loads.append(equipment)
    for i in range(discrete):
        substation = i % substations
        equipment = f"S{substation:04}_SWITCH{i:06}"
        add_output(substation, equipment, "state", f"{equipment}_state_value")
        iidm[substation].append(f'<iidm:switch id="{equipment}" kind="BREAKER" retained="true" open="false"/>')
        if i < substations:
            add_input(substation, equipment, "state", f"{equipment}_state_value", "DYNModelUpdatableInteger")
        if i % SWITCHES_PER_ALARM == 0:
            alarms.append({"id": f"NETWORK_{equipment}_state_value", "type": "breaker", "label": equipment,
                           "equipment_id": equipment})

    def write_json(name: str, content) -> None:
        (case_dir / name).write_text(json.dumps(content))

    write_json("game_master_outputs.json", gm_outputs)
    write_json("scada_outputs.json", scada_outputs)
    write_json("game_master_inputs.json", gm_inputs)
    write_json("scada_inputs.json", scada_inputs)
    write_json("alarms.json", {
        "types": {"breaker": {"mode": "momentary", "retain": False, "states": {
            "1": {"label": "Open", "priority": 7}, "2": {"label": "Closed", "priority": 6}}}},
        "alarms": alarms,
    })

    # Chain of 5 links from each substation to the SCADA. The orchestrator adds the opposite links
    links = []
    level = [(f"S{s:04}", "RTU") for s in range(substations)]
    for node_type, children in UPPER_LEVELS:
        parents = [(f"{node_type}{i:03}", node_type) for i in range((len(level) - 1) // children + 1)]
        links += [(child, parents[i // children]) for i, child in enumerate(level)]
        level = parents
    links += [(child, ("SCADA", "SCADA")) for child in level]
    write_json("communications.json", {
        "links_characteristics_by_link_type": [
            {"fromtype": source, "totype": to} | IFM_FUNCTIONS[ifm]
            for a, b in sorted({(source[1], to[1]) for source, to in links}) for source, to in [(a, b), (b, a)]],
        "links_characteristics": [],
        "links": [{"from": source, "fromtype": source_type, "to": to, "totype": to_type}
                  for (source, source_type), (to, to_type) in links],
    })

    if dsl_lines:
        # Like the replay of a real situation: new injections every second. Each load has at most one action at a given time
        dsl_rate = min(dsl_rate, len(loads))
        (case_dir / "scenario.dsl").write_text("".join(
            f'at {1 + i // dsl_rate} seconds, set load "{loads[i % len(loads)]}" input "P" to {100 + i % 50}.5;\n'
            for i in range(dsl_lines)))

    def write_lines(name: str, *lines) -> None:
        (case_dir / name).write_text('<?xml version="1.0" encoding="UTF-8"?>\n' + "\n".join(lines) + "\n")

    write_lines("curves.xml", f'<curvesInput xmlns="{NAMESPACE}">', *curves, "</curvesInput>")
    write_lines("RTConnectors.dyd", f'<dynamicModelsArchitecture xmlns="{NAMESPACE}">', *connectors,
                "</dynamicModelsArchitecture>")
    write_lines("case.iidm", '<iidm:network xmlns:iidm="http://www.powsybl.org/schema/iidm/1_4" id="synthetic">', *(
        f'<iidm:substation id="S{s:04}"><iidm:voltageLevel id="S{s:04}_VL" nominalV="225">{"".join(equipments)}'
        "</iidm:voltageLevel></iidm:substation>" for s, equipments in iidm.items()), "</iidm:network>")
    write_lines("case.jobs", f"""<dyn:jobs xmlns:dyn="{NAMESPACE}">
  <dyn:job name="Synthetic">
    <dyn:modeler>
      <dyn:network iidmFile="case.iidm"/>
      <dyn:dynModels dydFile="RTConnectors.dyd"/>
    </dyn:modeler>
    <dyn:simulation startTime="0" stopTime="{duration}"/>
    <dyn:outputs directory="outputs">
      <dyn:constraints exportMode="TXT"/>
      <dyn:timeline exportMode="TXT"/>
      <dyn:curves inputFile="curves.xml" exportMode="CSV"/>
    </dyn:outputs>
    <dyn:interactiveSettings couplingTimeStep="1">
      <dyn:channels>
        <dyn:channel id="zmq_input" kind="INPUT" type="ZMQ" endpoint="tcp://127.0.0.1:5555"/>
        <dyn:channel id="zmq_output" kind="OUTPUT" type="ZMQ" endpoint="tcp://127.0.0.1:5556"/>
      </dyn:channels>
      <dyn:streams>
        <dyn:stream data="CURVES" channel="zmq_output" format="BYTES"/>
        <dyn:stream data="TIMELINE" channel="zmq_output" format="JSON"/>
        <dyn:stream data="CONSTRAINTS" channel="zmq_output" format="JSON"/>
      </dyn:streams>
      <dyn:clock type="EXTERNAL" triggerChannel="zmq_input"/>
    </dyn:interactiveSettings>
  </dyn:job>
</dyn:jobs>""")

    (case_dir / "config.toml").write_text(f"""log_level = "INFO"

[master]
period = 1
speedup = {speedup}
myEnvDynawo_path = "{dynawo}"

[input_files]
job_file = "case.jobs"
dyd_file = "RTConnectors.dyd"
iidm_file = "case.iidm"
game_master_inputs_file = "game_master_inputs.json"
game_master_outputs_file = "game_master_outputs.json"
scada_inputs_file = "scada_inputs.json"
scada_outputs_file = "scada_outputs.json"
alarms_file = "alarms.json"
cyber_config_file = "communications.json"
{'dsl_file = "scenario.dsl"' if dsl_lines else ""}

[hmi]
location = "SCADA"
""")


def add_case_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--continuous", type=int, default=100_000, help="curves with a new value at each step (TM)")
    parser.add_argument("--discrete", type=int, default=400_000, help="curves only published on change (TS)")
    parser.add_argument("--substations", type=int, default=2500, help="substations the curves are spread over")
    parser.add_argument("--duration", type=int, default=60, help="simulated duration (s)")
    parser.add_argument("--ifm", choices=list(IFM_FUNCTIONS), default="fixed",
                        help="delay and drop functions of the communication links")
    parser.add_argument("--dsl-lines", type=int, default=100_000,
                        help="size of the DSL scenario, whose actions can go past the end of the simulation (0: no scenario)")
    parser.add_argument("--dsl-rate", type=int, default=30, help="actions of the DSL scenario per simulated second")
