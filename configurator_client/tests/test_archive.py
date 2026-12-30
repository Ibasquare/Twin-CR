"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

When a simulation is archived, and when the configurator confirms that it is over and archived (the session manager then
stops its session, if set to).
"""

import os

import pytest
from fastapi import HTTPException

os.environ["STORAGE_TYPE"] = "FILE_SYSTEM"  # The S3 client connects when imported
from src import main
from src.ServerState import ServerState


class Storage:
    def __init__(self):
        self.archives = []
        self.down = False

    def archive(self, clickhouse_client, context_id, simulation_id):
        if self.down:
            raise ConnectionError("no storage")
        self.archives.append(simulation_id)


@pytest.fixture
def storage(monkeypatch):
    storage = Storage()
    state = ServerState()
    state.context_id = "4Bus"
    state.current_simulation_id = "sim_1"
    monkeypatch.setattr(main, "context_client", storage)
    monkeypatch.setattr(main.clickhouse_connect, "get_client", lambda **_: None)
    monkeypatch.setattr(main.app.state, "state", state, raising=False)
    return storage


def archive(**kwargs):
    return main.get_archive(**{"context_id": None, "simulation_id": None, "ended": False, **kwargs})["archived"]


def finished():
    return main.get_status()["finished"]


def test_an_archive_during_the_simulation_does_not_finish_it(storage):
    assert archive()
    assert not archive()
    assert not finished()


def test_the_archive_of_the_end_replaces_one_made_during_the_simulation(storage):
    archive()
    assert archive(ended=True)
    assert finished()
    assert not archive(ended=True)
    assert storage.archives == ["sim_1", "sim_1"]


def test_a_failed_archive_does_not_finish_the_simulation(storage):
    storage.down = True
    with pytest.raises(HTTPException):
        archive(ended=True)
    assert not finished()
    storage.down = False
    assert archive(ended=True)
    assert finished()


def test_archiving_another_simulation_does_not_finish_this_one(storage):
    assert archive(context_id="4Bus", simulation_id="sim_0", ended=True)
    assert not finished()
