"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
"""

import json
import sys
from pathlib import Path

import pypowsybl as pp
import pytest

sys.path.insert(0, str(Path(__file__).parents[1] / "src"))

from configurator.asset_simulator_config_generator import generate  # noqa: E402

RTU = "RTU_1"


def signal(libelle, **fields):
    return {"type": "TS", "libelle": libelle, "tase2": f"T_{libelle}", "ru": RTU, "bayiidm": "S1VL1",
            "typ": "DEF", "bayt": None, **fields}


SIGNALS = [
    signal("PROTECTION", bayt="ProtectionEquipment"),
    signal("LOCAL_CONTROL", bayt="Breaker", pointclass="LOCAL"),
    signal("BAY_FAULT", dv="DV1"),
    signal("ORDER", type="TC", dv="DV1"),
    signal("TRANSFORMER_ALARM", bayt="PowerTransformer"),
    signal("BAY_FAULT", tase2="T_DUPLICATE"),
    signal("POSITION", bayt="Breaker", pointclass="DJ.HT", iidmdj="S1VL1_BREAKER"),
    signal("VOLTAGE", typ="U"),
    signal("MEASUREMENT", type="TM"),
    signal("FROM_DYNAWO"),
    signal("UNKNOWN_RTU", ru="RTU_2"),
    signal("NO_RTU", ru=None),
    signal("UNKNOWN_SUBSTATION", bayiidm="NOWHERE"),
]


@pytest.fixture
def run(tmp_path):
    pp.network.create_four_substations_node_breaker_network().save(tmp_path / "network.xiidm", format="XIIDM")
    files = {
        "gm_inputs": [], "gm_outputs": [], "scada_inputs": [],
        "scada_outputs": [{"id": "NETWORK_x", "tase2": "T_FROM_DYNAWO", "simulator": "dynawo"}],
        "communications": {"links": [{"from": RTU, "to": "SCADA"}]},
        "timapped": SIGNALS,
    }
    for name, content in files.items():
        (tmp_path / f"{name}.json").write_text(json.dumps(content))

    def _run(**kwargs):
        path = {name: str(tmp_path / f"{name}.json") for name in [*files, "assets"]}
        generate(str(tmp_path / "network.xiidm"), path["gm_outputs"], path["communications"], path["timapped"],
                 path["scada_inputs"], path["assets"], path["gm_inputs"], path["gm_outputs"], path["scada_outputs"],
                 **kwargs)
        return json.loads(Path(path["assets"]).read_text()), json.loads(Path(path["scada_inputs"]).read_text())

    return _run


def test_default_only_covers_the_asset_bay_types(run):
    assets, scada_inputs = run()
    assert [a["key"] for a in assets] == ["PROTECTION"]
    assert scada_inputs == []


def test_all_signals_covers_what_no_simulator_produces(run):
    assets, scada_inputs = run(include_other_signals=True)
    assert [a["key"] for a in assets] == ["PROTECTION", "LOCAL_CONTROL", "BAY_FAULT", "TRANSFORMER_ALARM"]
    assert assets[2] == {
        "type": "ValueHolder", "key": "BAY_FAULT", "location": RTU, "destination": "SCADA", "topic": "S1",
        "tase2": {"signalisation_type": "TS", "tase2_id": "T_BAY_FAULT"},
    }
    assert [(i["id"], i["tase2"]) for i in scada_inputs] == [("BAY_FAULT", "T_ORDER")]


def test_all_signals_gives_the_same_result_when_run_again(run):
    assert run(include_other_signals=True) == run(include_other_signals=True)
