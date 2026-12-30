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
    signal("BREAKER_FAULT", tase2="T1"),
    signal("BREAKER_FAULT", tase2="T2"),
    signal("BREAKER_FAULT", tase2="T2"),
    signal("PROTECTION", tase2="T3"),
    signal("TRANSFORMER_BAY", bayiidm="TWT"),
    signal("OTHER_SUBSTATION", bayiidm="S2VL1"),
    signal("LINE_FAULT", tase2="T4"),
    signal("LINE_FAULT", tase2="T5", bayiidm="S2VL1"),
    signal("POSITION", bayt="Breaker", pointclass="DJ.HT", iidmdj="S1VL1_BREAKER"),
    signal("VOLTAGE", typ="U"),
    signal("MEASUREMENT", type="TM"),
    signal("FROM_DYNAWO"),
    signal("UNKNOWN_RTU", ru="RTU_2"),
    signal("LOST_TRANSFORMER", ru="RTU_3", bayiidm="NOWHERE"),
    signal("KNOWN_BAY", ru="RTU_3", bayiidm="S3VL1"),
    signal("NO_RTU", ru=None),
    signal("UNKNOWN_SUBSTATION", bayiidm="NOWHERE"),
]


@pytest.fixture
def run(tmp_path):
    pp.network.create_four_substations_node_breaker_network().save(tmp_path / "network.xiidm", format="XIIDM")
    files = {
        "gm_inputs": [], "gm_outputs": [], "scada_inputs": [],
        "scada_outputs": [{"id": "NETWORK_x", "tase2": "T_FROM_DYNAWO", "simulator": "dynawo"}],
        "communications": {"links": [{"from": RTU, "to": "SCADA"}, {"from": "RTU_3", "to": "SCADA"}]},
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
    assert [a["key"] for a in assets] == [
        "PROTECTION", "LOCAL_CONTROL", "BAY_FAULT", "TRANSFORMER_ALARM", "BREAKER_FAULT_T1", "BREAKER_FAULT_T2",
        "PROTECTION_T3", "TRANSFORMER_BAY", "OTHER_SUBSTATION", "LINE_FAULT_T4", "LINE_FAULT_T5",
        "LOST_TRANSFORMER", "KNOWN_BAY"]
    assert assets[11]["topic"] == "S3"
    assert assets[7]["topic"] == "S1"
    assert assets[2] == {
        "type": "ValueHolder", "key": "BAY_FAULT", "location": RTU, "destination": "SCADA", "topic": "S1",
        "tase2": {"signalisation_type": "TS", "tase2_id": "T_BAY_FAULT"},
    }
    assert [(i["id"], i["tase2"]) for i in scada_inputs] == [("BAY_FAULT", "T_ORDER")]


def test_all_signals_gives_the_same_result_when_run_again(run):
    assert run(include_other_signals=True) == run(include_other_signals=True)


def test_assets_can_be_limited_to_some_substations(run):
    assets, scada_inputs = run(include_other_signals=True, substations=["S2"])
    assert scada_inputs == []  # The order is for a signal of S1
    assert [a["key"] for a in assets] == ["OTHER_SUBSTATION", "LINE_FAULT_T5"]


def test_unknown_substation_is_an_error(run):
    with pytest.raises(ValueError, match="NOWHERE"):
        run(include_other_signals=True, substations=["NOWHERE"])


def test_repeated_protection_equipment(run, tmp_path):
    same = [signal("PROTECTION", bayt="ProtectionEquipment", tase2=tase2) for tase2 in ("T1", "T2")]
    (tmp_path / "timapped.json").write_text(json.dumps(same))
    assert [a["key"] for a in run()[0]] == ["PROTECTION", "PROTECTION"]
    assert [a["key"] for a in run(include_other_signals=True)[0]] == ["PROTECTION", "PROTECTION_T2"]
