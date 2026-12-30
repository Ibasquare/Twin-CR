"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Several sessions at once on a launcher that is not Nomad, and the requests of the Nomad one.
"""

import json
import time

import pytest
from fastapi import HTTPException
from sqlmodel import Session, SQLModel, create_engine

from backend.db.models import GameSession, GameSessionCreate, SessionState, Template
from backend.services import nomad_service, session_launcher, session_service
from backend.services.nomad_service import NomadSessionLauncher
from backend.services.session_launcher import SessionLauncher, SessionProgress, SessionSpec, ARGUS_GM, ARGUS_SCADA, \
    CONFIGURATOR, FAILED, GONE, INITIALIZED, WAITING


class FakeLauncher(SessionLauncher):
    """A platform with room for a given number of sessions."""

    def __init__(self, capacity=2):
        self.capacity = capacity
        self.jobs: dict[str, SessionSpec] = {}
        self.failed: set[str] = set()
        self.archived: list[str] = []
        self.over: set[str] = set()  # Simulation over and archived

    def submit(self, job_id, spec):
        self.jobs[job_id] = spec

    def progress(self, job_id):
        if job_id not in self.jobs:
            return SessionProgress(GONE, "not found")
        if job_id in self.failed:
            return SessionProgress(FAILED, "crashed")
        if list(self.jobs).index(job_id) >= self.capacity:
            return SessionProgress(WAITING, "no room")
        return SessionProgress(INITIALIZED, "")

    def running_status(self, job_id):
        return job_id in self.jobs, "fake"

    def service_url(self, job_id, service):
        return f"http://{job_id}/{service}"

    def stop(self, job_id, purge=False):
        self.jobs.pop(job_id, None)

    def backends_ready(self, job_id):
        return True

    def archive(self, job_id):
        self.archived.append(job_id)

    def finished(self, job_id):
        return job_id in self.over


class Response:
    def __init__(self, status_code=200, body=None):
        self.status_code = status_code
        self.ok = status_code < 400
        self.body = body
        self.text = json.dumps(body)

    def json(self):
        return self.body


@pytest.fixture
def service(tmp_path):
    engine = create_engine(f"sqlite:///{tmp_path}/test.db")
    SQLModel.metadata.create_all(engine)
    with Session(engine) as db:
        db.add(Template(id=1, name="4Bus", uuid="uuid 1"))
        db.commit()
        yield session_service.SessionService(db)


@pytest.fixture
def launcher(monkeypatch):
    fake = FakeLauncher()
    monkeypatch.setattr(session_service, "launcher", fake)
    return fake


def new_session(service, name) -> int:
    return service.create_session("alice", GameSessionCreate(
        name=name, templateId=1, config_toml_name="config.toml", dsl_name="")).id


def state(service, session_id) -> SessionState:
    service.session.expire_all()
    return service.session.get(GameSession, session_id).state


def wait_for(service, session_id, expected):
    deadline = time.monotonic() + 5
    while state(service, session_id) != expected and time.monotonic() < deadline:
        time.sleep(0.02)
    assert state(service, session_id) == expected


def test_two_sessions_run_at_once_and_a_third_waits_for_room(service, launcher):
    ids = [new_session(service, name) for name in ("a", "b", "c")]
    for session_id in ids:
        service.launch_session(session_id)
    service.monitor_launched_sessions()
    assert [state(service, i) for i in ids] == [SessionState.ONGOING, SessionState.ONGOING, SessionState.WARMUP]

    # Stopping one archives it, leaves the other running, and lets the third one in
    service.stop_session(ids[0])
    service.monitor_launched_sessions()
    wait_for(service, ids[0], SessionState.ENDED)
    assert launcher.archived == [f"session-{ids[0]}"]
    service.monitor_launched_sessions()
    assert [state(service, i) for i in ids[1:]] == [SessionState.ONGOING, SessionState.ONGOING]


def test_the_failure_of_a_session_leaves_the_other_running(service, launcher):
    ids = [new_session(service, name) for name in ("a", "b")]
    for session_id in ids:
        service.launch_session(session_id)
    service.monitor_launched_sessions()
    launcher.failed.add(f"session-{ids[0]}")
    service.monitor_launched_sessions()
    assert [state(service, i) for i in ids] == [SessionState.ENDED, SessionState.ONGOING]


def test_a_session_is_launched_once(service, launcher):
    session_id = new_session(service, "a")
    service.launch_session(session_id)
    with pytest.raises(HTTPException) as refused:
        service.launch_session(session_id)
    assert refused.value.status_code == 409


def test_the_launcher_gets_the_raw_values_of_the_session(service, launcher, monkeypatch):
    monkeypatch.setattr(session_service, "SESSION_PUBLIC_URL", "https://twin.example.org/sessions")

    class Storage:
        def download_file(self, key):
            return b"[resources.nats]\nmemory = 64\n"

    session_id = new_session(service, "a")
    service.launch_session(session_id, Storage())
    assert launcher.jobs[f"session-{session_id}"] == SessionSpec(
        context_id="uuid 1", config_path="config.toml", scenario_id="", public_host="twin.example.org",
        resources={"nats": {"memory": "64"}})


# Automatic stop

@pytest.fixture
def clock(monkeypatch):
    now = [1000.0]
    monkeypatch.setattr(session_service.time, "monotonic", lambda: now[0])
    monkeypatch.setattr(session_service, "_finished_since", {})
    return now


def over_session(service, launcher) -> int:
    session_id = new_session(service, "a")
    service.launch_session(session_id)
    service.monitor_launched_sessions()
    launcher.over.add(f"session-{session_id}")
    service.monitor_launched_sessions()
    return session_id


def detail(service, session_id):
    service.session.expire_all()
    return service.session.get(GameSession, session_id).status_detail


def test_a_finished_session_stays_up_by_default(service, launcher, clock):
    session_id = over_session(service, launcher)
    clock[0] += 1e6
    service.monitor_launched_sessions()
    assert state(service, session_id) == SessionState.ONGOING


def test_a_finished_session_is_stopped_after_the_delay(service, launcher, clock, monkeypatch):
    monkeypatch.setattr(session_service, "SESSION_AUTO_STOP_DELAY", 60.0)
    session_id = over_session(service, launcher)
    clock[0] += 59
    service.monitor_launched_sessions()
    assert state(service, session_id) == SessionState.ONGOING
    assert "stops at" in detail(service, session_id)
    clock[0] += 1
    service.monitor_launched_sessions()
    assert state(service, session_id) in (SessionState.CLEANUP, SessionState.ENDED)


def test_a_session_not_confirmed_archived_is_never_stopped(service, launcher, clock, monkeypatch):
    monkeypatch.setattr(session_service, "SESSION_AUTO_STOP_DELAY", 0.0)
    session_id = new_session(service, "a")
    service.launch_session(session_id)
    for _ in range(3):
        service.monitor_launched_sessions()
        clock[0] += 1e6
    assert state(service, session_id) == SessionState.ONGOING


def test_a_simulation_started_again_cancels_the_stop(service, launcher, clock, monkeypatch):
    monkeypatch.setattr(session_service, "SESSION_AUTO_STOP_DELAY", 60.0)
    session_id = over_session(service, launcher)
    launcher.over.clear()
    clock[0] += 100
    service.monitor_launched_sessions()
    assert state(service, session_id) == SessionState.ONGOING
    assert detail(service, session_id) is None


# Requests shared by the launchers

class HttpLauncher(FakeLauncher):
    backends_ready = SessionLauncher.backends_ready
    archive = SessionLauncher.archive
    finished = SessionLauncher.finished


@pytest.mark.parametrize("answer, finished", [
    (Response(body={"status": "READY", "finished": True}), True),
    (Response(body={"status": "READY", "finished": False}), False),
    (Response(body={"status": "READY"}), False),  # Older configurator
    (session_launcher.requests.ConnectionError(), False),
])
def test_finished_needs_the_confirmation_of_the_configurator(monkeypatch, answer, finished):
    def get(url, **_):
        if isinstance(answer, Exception):
            raise answer
        return answer
    monkeypatch.setattr(session_launcher.requests, "get", get)
    assert HttpLauncher().finished("session-1") is finished


def test_archive_calls_the_configurator_of_the_session(monkeypatch):
    calls = []
    monkeypatch.setattr(session_launcher.requests, "get", lambda url, **_: calls.append(url) or Response())
    launcher = HttpLauncher()
    launcher.archive("session-1")  # Not running: nothing to archive
    assert calls == []
    launcher.submit("session-1", SessionSpec("c", "config.toml"))
    launcher.archive("session-1")
    assert calls == [f"http://session-1/{CONFIGURATOR}/archive"]


def test_a_failed_archive_is_reported(monkeypatch):
    monkeypatch.setattr(session_launcher.requests, "get", lambda url, **_: Response(500, "no"))
    launcher = HttpLauncher()
    launcher.submit("session-1", SessionSpec("c", "config.toml"))
    with pytest.raises(HTTPException):
        launcher.archive("session-1")


@pytest.mark.parametrize("down", [None, ARGUS_SCADA, ARGUS_GM])
def test_backends_ready_needs_both_backends(monkeypatch, down):
    monkeypatch.setattr(session_launcher.requests, "get",
                        lambda url, **_: Response(503 if down and down in url else 200))
    assert HttpLauncher().backends_ready("session-1") is (down is None)


# Nomad

@pytest.fixture
def nomad(monkeypatch, tmp_path):
    job = tmp_path / "job.hcl"
    job.write_text("job {}")
    posted = {}
    namespaces, verified = set(), set()
    allocation = {"ID": "alloc", "CreateIndex": 1, "ClientStatus": "running"}

    def request(method, url, headers=None, timeout=None, **kwargs):
        path = url.removeprefix("http://nomad")
        namespaces.add(kwargs["params"]["namespace"])
        verified.add(kwargs["verify"])
        if method == "POST":
            posted[path] = kwargs["json"]
            return Response(body={"ID": "parsed"})
        if path == "/v1/job/session-1/allocations":
            return Response(body=[allocation])
        if path == "/v1/allocation/alloc":
            return Response(body={"AllocatedResources": {"Shared": {"Ports": [
                {"Label": "configurator", "HostIP": "10.0.0.1", "Value": 20001},
                {"Label": "scada_http", "HostIP": "10.0.0.1", "Value": 20002},
                {"Label": "gm_http", "HostIP": "10.0.0.1", "Value": 20003}]}}})
        return Response(404)

    monkeypatch.setattr(nomad_service.requests, "request", request)
    client = NomadSessionLauncher("http://nomad/", "token", str(job), 'registry = "r"', "sim")
    client.posted = posted
    client.namespaces = namespaces
    client.verified = verified
    return client


def test_nomad_variables(nomad):
    nomad.submit("session-1", SessionSpec("uuid 1", "a/config.toml", "s 1.dsl", "twin.example.org",
                                          {"argus-gm": {"java_opts": "-Dx=${y}"}}))
    assert nomad.posted["/v1/jobs/parse"]["Variables"].splitlines() == [
        'session_id = "session-1"',
        'namespace = "sim"',
        'context_id = "uuid%201"',
        'config_path = "a%2Fconfig.toml"',
        'scenario_id = "s%201.dsl"',
        'public_host = "twin.example.org"',
        'resources = {"argus-gm": {"java_opts": "-Dx=$${y}"}}',
        'registry = "r"',
    ]
    assert nomad.posted["/v1/jobs"] == {"Job": {"ID": "parsed"}}
    assert nomad.namespaces == {"sim"}


def test_nomad_leaves_out_what_is_not_set(nomad):
    nomad.submit("session-1", SessionSpec("c", "config.toml"))
    variables = nomad.posted["/v1/jobs/parse"]["Variables"]
    assert "public_host" not in variables and "resources" not in variables


def test_nomad_certificate_is_verified(nomad):
    nomad.running_status("session-1")
    assert nomad.verified == {True}
    nomad.verified.clear()
    nomad.verify = NomadSessionLauncher("https://nomad", "", "job.hcl", ca_cert="/ca.pem").verify
    nomad.running_status("session-1")
    assert nomad.verified == {"/ca.pem"}


def test_nomad_addresses(nomad):
    assert nomad.service_url("session-1", CONFIGURATOR) == "http://10.0.0.1:20001"
    assert nomad.service_url("session-1", ARGUS_SCADA) == "http://10.0.0.1:20002"
    assert nomad.service_url("session-1", ARGUS_GM) == "http://10.0.0.1:20003"
    assert nomad.running_status("session-1") == (True, "running")
