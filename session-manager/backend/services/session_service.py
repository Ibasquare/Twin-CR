"""
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
"""

import functools
import logging
import re
import secrets
import threading
import tomllib
import time
import warnings
from datetime import datetime, timedelta, UTC
from pathlib import Path
from urllib.parse import urlsplit

import requests
from urllib3.exceptions import InsecureRequestWarning
from fastapi import HTTPException
from sqlmodel import func, select, update, Session

from backend.config import CONFIGURATOR_CLIENT_ENDPOINT, UPDATE_SESSION_STATE_TIMEOUT, NOMAD_ADDR, NOMAD_TOKEN, \
    NOMAD_CACERT, NOMAD_NAMESPACE, SESSION_JOB_HCL, SESSION_JOB_VARIABLES, SESSION_INIT_TIMEOUT, \
    SESSION_PUBLIC_URL, SESSION_ROUTER_URL, SESSION_AUTO_STOP_DELAY
from backend.db.models import AccessKey, GameSession, GameSessionCreate, AccessKeyTyped, SessionState, Template, \
    GameSessionPrivate
from backend.services.storage_service import template_data_prefix
from backend.services.nomad_service import NomadSessionLauncher
from backend.services.session_launcher import SessionLauncher, SessionSpec, session_job_id, WAITING, INITIALIZED, \
    FAILED, GONE

# Starts the services of each session, so that several run at once: as Nomad jobs in the Nomad infrastructure. None with
# compose: a single session, on the services already running. The only place that depends on the platform.
launcher: SessionLauncher | None = (
    NomadSessionLauncher(NOMAD_ADDR, NOMAD_TOKEN, SESSION_JOB_HCL, SESSION_JOB_VARIABLES, NOMAD_NAMESPACE,
                         NOMAD_CACERT)
    if NOMAD_ADDR else None
)


# Path of each service under the URL of a session: those of the Traefik routes of the session job
SESSION_SERVICE_PATHS = {
    "scada_backend_url": "argus-scada",
    "gm_backend_url": "argus-gm",
    "dsl_backend_url": "twincr-core",
    "lobby_backend_url": "configurator-client",
}


# Resources of the session services a context can set in its config.toml ([resources.<task>] tables), passed to the
# session job (variable resources): tasks of the job, and their settings
SESSION_RESOURCE_TASKS = ("nats", "clickhouse", "twincr-core", "configurator-client", "argus-scada", "argus-gm", "automata")
SESSION_RESOURCE_SETTINGS = ("cpu", "memory", "memory_max")
SESSION_JAVA_TASKS = ("argus-scada", "argus-gm")  # Also java_opts


def session_resources(config_toml: bytes) -> dict[str, dict[str, str]]:
    """The [resources.<task>] tables of the config.toml of a context, for the session job. Unknown tasks or settings
    are ignored with a warning."""
    tables = tomllib.loads(config_toml.decode()).get("resources", {})
    resources: dict[str, dict[str, str]] = {}
    for task, settings in tables.items():
        if task not in SESSION_RESOURCE_TASKS or not isinstance(settings, dict):
            logger.warning(f"Ignored [resources.{task}] of the context: not a service of the session job")
            continue
        allowed = SESSION_RESOURCE_SETTINGS + (("java_opts",) if task in SESSION_JAVA_TASKS else ())
        for name, value in settings.items():
            if name not in allowed:
                logger.warning(f"Ignored resources.{task}.{name} of the context (allowed: {', '.join(allowed)})")
                continue
            resources.setdefault(task, {})[name] = str(value)
    return resources


# Default of a resource in the session job: lookup(lookup(var.resources, "<task>", {}), "<setting>", "<default>"), the
# memory_max default being max(<default>, <memory>)
_RESOURCE_DEFAULT_RE = re.compile(
    r'lookup\(lookup\(var\.resources, "([\w-]+)", \{\}\), "(\w+)", (?:"([^"]*)"|max\((\d+),)'
)


@functools.cache
def session_resource_defaults() -> dict[str, dict[str, str]]:
    """The default resources of the services of a session, read from the session job (SESSION_JOB_HCL): empty if it is
    not readable. An empty java_opts means the default of the image."""
    try:
        text = Path(SESSION_JOB_HCL).read_text()
    except OSError as exc:
        logger.warning(f"Could not read the session resource defaults from {SESSION_JOB_HCL}: {exc}")
        return {}
    defaults: dict[str, dict[str, str]] = {}
    for task, name, value, max_value in _RESOURCE_DEFAULT_RE.findall(text):
        # In memory_max, the nested lookup of memory matches too, with the same default as memory itself
        defaults.setdefault(task, {})[name] = max_value or value
    return defaults


def validate_session_resources(resources: dict) -> dict[str, dict[str, int | str]]:
    """Resources set for a context (task -> setting -> value), checked before being written to its config.toml: known
    tasks and settings, positive integers (MHz, MB), memory_max not below memory. Empty values are left out (default)."""
    valid: dict[str, dict[str, int | str]] = {}
    for task, settings in resources.items():
        if task not in SESSION_RESOURCE_TASKS or not isinstance(settings, dict):
            raise ValueError(f"Unknown service {task!r} (services: {', '.join(SESSION_RESOURCE_TASKS)})")
        allowed = SESSION_RESOURCE_SETTINGS + (("java_opts",) if task in SESSION_JAVA_TASKS else ())
        for name, value in settings.items():
            if name not in allowed:
                raise ValueError(f"Unknown setting {name!r} of {task} (settings: {', '.join(allowed)})")
            if value is None or str(value).strip() == "":
                continue
            if name == "java_opts":
                valid.setdefault(task, {})[name] = str(value).strip()
                continue
            try:
                number = int(str(value).strip())
            except ValueError:
                raise ValueError(f"{task} {name} must be an integer, not {value!r}")
            if number <= 0:
                raise ValueError(f"{task} {name} must be positive, not {number}")
            valid.setdefault(task, {})[name] = number
        task_settings = valid.get(task, {})
        if "memory" in task_settings and "memory_max" in task_settings \
                and task_settings["memory_max"] < task_settings["memory"]:
            raise ValueError(f"{task} memory_max ({task_settings['memory_max']}) is below memory ({task_settings['memory']})")
    return valid


# Endpoint answering once each service is ready
SESSION_SERVICE_READY_PATHS = {
    "scada_backend_url": "/health",
    "gm_backend_url": "/health",
    "dsl_backend_url": "/status",
    "lobby_backend_url": "/status",
}

logger = logging.getLogger("uvicorn.error")


def session_routes_live(session_id: int) -> bool:
    """Whether the public URLs of the services of a session answer through Traefik (it routes a service once its health
    check passes, then picks it up from Consul): the URLs given to Argus then work when it joins."""
    public = urlsplit(SESSION_PUBLIC_URL)
    base_path = f"{public.path.rstrip('/')}/{session_job_id(session_id)}"
    for field, service_path in SESSION_SERVICE_PATHS.items():
        url = f"{SESSION_ROUTER_URL.rstrip('/')}{base_path}/{service_path}{SESSION_SERVICE_READY_PATHS[field]}"
        try:
            # Reached by address: the Host header selects the route, the certificate is that of the public name
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", InsecureRequestWarning)
                if not requests.get(url, headers={"Host": public.netloc}, verify=False, timeout=5).ok:
                    return False
        except requests.RequestException:
            return False
    return True


# Sessions in cleanup whose stop (archive, then job stop) runs in a worker thread (see _stop_session_job)
_stopping: set[int] = set()
_stopping_lock = threading.Lock()
# Sessions whose launch is submitting their job: not followed by the monitor meanwhile
_submitting: set[int] = set()
_submitting_lock = threading.Lock()

# Time before which a failed stop is not retried (e.g. archive failing: not every monitor tick)
_stop_retry_at: dict[int, float] = {}
STOP_RETRY_DELAY = 30


# Placement time of the jobs of the sessions in warmup: their start timeout (SESSION_INIT_TIMEOUT) counts from there, a
# session waiting for cluster resources waits as long as needed
_placed_since: dict[str, float] = {}

# When the simulation of a session was first seen over and archived (SESSION_AUTO_STOP_DELAY counts from there)
_finished_since: dict[int, float] = {}


def _stop_session_job(engine, session_id: int) -> None:
    """Worker of a stop (session in cleanup): archives the simulation (skipped by the configurator if already done),
    stops the job (its logs are kept if the platform can), then ends the session. On failure, the session stays in cleanup and
    the monitor retries."""
    job_id = session_job_id(session_id)

    def update(**fields):
        with Session(engine) as db:
            game_session = db.get(GameSession, session_id)
            if game_session is not None:
                for name, value in fields.items():
                    setattr(game_session, name, value)
                db.commit()

    try:
        update(status_detail="Archiving the simulation")
        launcher.archive(job_id)
        update(status_detail="Stopping the services")
        launcher.stop(job_id)
        _placed_since.pop(job_id, None)
        update(state=SessionState.ENDED, ended_at=datetime.now(UTC), status_detail=None)
        _stop_retry_at.pop(session_id, None)
        logger.info(f"Session {session_id} stopped")
    except Exception as exc:
        detail = getattr(exc, "detail", str(exc))
        logger.error(f"Stop of session {session_id} failed, retried in {STOP_RETRY_DELAY} s: {detail}")
        update(status_detail=f"Stop failed, retrying: {detail}")
        _stop_retry_at[session_id] = time.monotonic() + STOP_RETRY_DELAY
    finally:
        with _stopping_lock:
            _stopping.discard(session_id)


def session_private_view(game_session: GameSession) -> GameSessionPrivate:
    """The session with the URLs of its services, when they are per session."""
    urls = {}
    if SESSION_PUBLIC_URL and game_session.id is not None:
        base = f"{SESSION_PUBLIC_URL.rstrip('/')}/{session_job_id(game_session.id)}"
        urls = {field: f"{base}/{path}" for field, path in SESSION_SERVICE_PATHS.items()}
    return GameSessionPrivate.model_validate(game_session, update=urls)


class SessionService:
    def __init__(self, db_session: Session):
        self.session = db_session

    def get_or_404(self, session_id: int) -> GameSession:
        game_session = self.session.get(GameSession, session_id)
        if game_session is None:
            raise HTTPException(status_code=404, detail=f"Session {session_id} not found")
        return game_session

    def create_session(self, user_name:str, game_session_create: GameSessionCreate):
        name = game_session_create.name.strip()
        duplicate = self.session.exec(
            select(GameSession).where(
                func.lower(func.trim(GameSession.name)) == name.lower(),
                GameSession.state != SessionState.ENDED,
            )
        ).first()
        if duplicate is not None:
            raise HTTPException(
                status_code=409,
                detail=f"A session named \"{duplicate.name}\" already exists (#{duplicate.id}, {duplicate.state.value}): "
                       f"choose another name, or end that session first",
            )
        gm_key_id = self.generate_access_key("GM")
        op_key_id = self.generate_access_key("OP")
        gk_key_id = self.generate_access_key("GK")

        template = self.session.get(Template, game_session_create.templateId)
        if template is None:
            raise HTTPException(
                status_code=404,
                detail=f"Template {game_session_create.templateId} not found",
            )

        new_game_session = GameSession.model_validate(
            game_session_create,
            update={"state": SessionState.READY,
                    "template_name": template.name, "template_uuid": template.uuid, "session_config_toml_name": game_session_create.config_toml_name,
                    "session_dsl_name": game_session_create.dsl_name,
                    "gm_key_id": gm_key_id, "operator_key_id": op_key_id, "golden_key_id": gk_key_id},
        )
        new_game_session.author = user_name

        self.session.add(new_game_session)
        self.session.commit()
        self.session.refresh(new_game_session)
        return new_game_session

    def set_access_keys(self, access_key_typed: AccessKeyTyped, access_key: AccessKey):
        data = access_key_typed.model_dump(exclude={"type"})

        for key, value in data.items():
            setattr(access_key, key, value)

        self.session.add(access_key)
        self.session.commit()
        self.session.refresh(access_key)

    def get_access_keys(self, game_session: GameSession):
        gm_key = self.session.exec(select(AccessKey).where(AccessKey.id == game_session.gm_key_id)).first()
        op_key = self.session.exec(select(AccessKey).where(AccessKey.id == game_session.operator_key_id)).first()
        gk_key = self.session.exec(select(AccessKey).where(AccessKey.id == game_session.golden_key_id)).first()
        keys = [
            self.to_access_key_typed(gm_key, "GM"),
            self.to_access_key_typed(op_key, "OP"),
            self.to_access_key_typed(gk_key, "GK"),
        ]
        return keys

    def to_access_key_typed(self, key: AccessKey, key_type: str) -> AccessKeyTyped:
        return AccessKeyTyped(
            id=key.id,
            password=key.password,
            validity_limit=key.validity_limit,
            usage=key.usage,
            revoked=key.revoked,
            type=key_type,
        )

    def generate_access_key(self, prefix: str) -> int | None:
        key = AccessKey(
            password=self.generate_password(prefix),
            validity_limit=datetime.now(UTC) + timedelta(hours=24),
            usage="multi",
        )
        self.session.add(key)
        self.session.commit()
        self.session.refresh(key)
        return key.id

    def generate_password(self, prefix: str) -> str:
        chars = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"

        def part():
            return "".join(secrets.choice(chars) for _ in range(4))

        return f"{prefix}-{part()}-{part()}"

    def launch_session(self, session_id: int, storage=None):
        game_session = self.get_or_404(session_id)
        if game_session.state != SessionState.READY:
            raise HTTPException(status_code=409, detail=f"Session {session_id} is {game_session.state.value}, not ready")

        context_id = game_session.template_uuid
        scenario_id = game_session.session_dsl_name
        config_path = game_session.session_config_toml_name

        if launcher is not None:
            # Claimed (ready -> warmup) before contacting the launcher: of two simultaneous launches, only one gets the session.
            # Not waited: the session stays in warmup, followed by the session monitor (monitor_launched_sessions), until
            # ready (ongoing) or failed (back to ready, with the reason in status_detail).
            with _submitting_lock:
                _submitting.add(session_id)  # Not followed by the monitor until submitted (its job does not exist yet)
            try:
                if not self._update_if_state(session_id, SessionState.READY, {
                    "state": SessionState.WARMUP, "started_at": datetime.now(UTC),
                    "status_detail": "Submitting the session job",
                }):
                    raise HTTPException(status_code=409, detail=f"Session {session_id} is already being launched")
                try:
                    self.launch_session_job(session_id, context_id, scenario_id, config_path, storage)
                except Exception:
                    self._update_if_state(session_id, SessionState.WARMUP,
                                          {"state": SessionState.READY, "started_at": None, "status_detail": None})
                    raise
            finally:
                with _submitting_lock:
                    _submitting.discard(session_id)
            self.session.refresh(game_session)
            return game_session

        game_session.started_at = datetime.now(UTC)
        game_session.state = SessionState.ONGOING

        response = requests.get(
            f"{CONFIGURATOR_CLIENT_ENDPOINT}/init/{context_id}",
            params={
                # Omitted when the template has no DSL, so the configurator
                # generates its minimal script instead of matching every object.
                "scenario_id": scenario_id or None,
                "config_path": config_path,
            },
            timeout=300,
        )

        if not response.ok:
            # The configurator relays the orchestrator's reason in its body, and
            # raise_for_status would drop it, leaving the client a bare 500.
            try:
                detail = response.json().get("detail", response.text)
            except ValueError:
                detail = response.text
            raise HTTPException(
                status_code=response.status_code,
                detail=f"Configurator could not start the session: {detail}",
            )

        self.session.add(game_session)
        self.session.commit()
        self.session.refresh(game_session)
        return game_session

    def launch_session_job(self, session_id: int, context_id: str, scenario_id: str | None, config_path: str,
                           storage=None):
        """Submits the job of the session to the launcher (initialized by the job itself)."""
        job_id = session_job_id(session_id)
        spec = SessionSpec(context_id=context_id, config_path=config_path, scenario_id=scenario_id or "")
        if SESSION_PUBLIC_URL:
            # Host of the public routes of the session, matching the URLs given to Argus
            spec.public_host = urlsplit(SESSION_PUBLIC_URL).hostname or ""
        if storage is not None:
            # Resources of the services set by the context (else the defaults of the job)
            config_key = f"{template_data_prefix(context_id)}/{config_path}"
            try:
                spec.resources = session_resources(storage.download_file(config_key))
            except Exception as exc:
                raise HTTPException(status_code=400, detail=f"Could not read the resources of {config_key}: {exc}")
        launcher.stop(job_id, purge=True)  # Stop any previous failed launch of the session
        launcher.submit(job_id, spec)

    def monitor_launched_sessions(self):
        """Follows the jobs of the sessions in warmup and ongoing (called periodically when there is a launcher):
        warmup → ongoing once ready, or back to ready if the launch fails; ongoing → ended if the job failed or
        disappeared (e.g. lost with its node). The progress is shown in status_detail."""
        sessions = self.session.exec(select(GameSession).where(
            GameSession.state.in_([SessionState.WARMUP, SessionState.ONGOING, SessionState.CLEANUP])
        )).all()
        # The checks below take time (platform, services): a session may change meanwhile (e.g. stopped by its owner).
        # The loaded objects are not modified, the writes only apply if the state is still the one read.
        followed = [(game_session.id, game_session.state) for game_session in sessions]
        for session_id, state in followed:
            job_id = session_job_id(session_id)
            with _submitting_lock:
                if session_id in _submitting:
                    continue
            if state == SessionState.CLEANUP:
                # Stop requested: archive and stop in a worker (also resumes a stop interrupted by a restart)
                with _stopping_lock:
                    if session_id in _stopping or time.monotonic() < _stop_retry_at.get(session_id, 0):
                        continue
                    _stopping.add(session_id)
                threading.Thread(target=_stop_session_job, args=(self.session.get_bind(), session_id),
                                 daemon=True).start()
                continue
            try:
                progress = launcher.progress(job_id)
                if state == SessionState.WARMUP:
                    values = self._follow_launch(session_id, job_id, progress)
                elif progress.phase in (FAILED, GONE):
                    logger.warning(f"Session {session_id} ended unexpectedly: {progress.detail}")
                    values = {"state": SessionState.ENDED, "ended_at": datetime.now(UTC),
                              "status_detail": f"Ended unexpectedly: {progress.detail}"}
                else:
                    values = self._follow_end(session_id, job_id)
            except HTTPException as exc:
                logger.warning(f"Could not follow session {session_id}: {exc.detail}")
                continue
            if values and not self._update_if_state(session_id, state, values):
                logger.info(f"Session {session_id} changed while followed (no longer {state.value}): not updated")
        self.session.commit()

    def _update_if_state(self, session_id: int, state: SessionState, values: dict) -> bool:
        """Writes the values only if the session is still in that state; whether it did."""
        result = self.session.execute(
            update(GameSession).where(GameSession.id == session_id, GameSession.state == state).values(**values)
        )
        self.session.commit()
        return result.rowcount == 1

    def _follow_launch(self, session_id: int, job_id: str, progress) -> dict:
        """The values of a session in warmup, from the progress of its job."""
        if progress.phase in (FAILED, GONE):
            return self._fail_launch(session_id, job_id, progress.detail, stop=progress.phase == FAILED)
        if progress.phase != WAITING:
            _placed_since.setdefault(job_id, time.monotonic())
        if job_id in _placed_since and time.monotonic() - _placed_since[job_id] > SESSION_INIT_TIMEOUT:
            return self._fail_launch(session_id, job_id, f"Not ready after {SESSION_INIT_TIMEOUT:.0f} s", stop=True)
        if (progress.phase == INITIALIZED and launcher.backends_ready(job_id)
                and (not (SESSION_PUBLIC_URL and SESSION_ROUTER_URL) or session_routes_live(session_id))):
            logger.info(f"Session {session_id} ready")
            _placed_since.pop(job_id, None)
            return {"state": SessionState.ONGOING, "status_detail": None}
        return {"status_detail": progress.detail}

    def _follow_end(self, session_id: int, job_id: str) -> dict | None:
        """The values of an ongoing session once its simulation is over and archived, if such sessions are stopped
        automatically (SESSION_AUTO_STOP_DELAY). An archive that failed keeps the session: its data is only there."""
        if SESSION_AUTO_STOP_DELAY is None:
            return None
        if not launcher.finished(job_id):  # Checked until the stop: a simulation may have been started again
            return {"status_detail": None} if _finished_since.pop(session_id, None) is not None else None
        if session_id not in _finished_since:
            _finished_since[session_id] = time.monotonic()
            if SESSION_AUTO_STOP_DELAY > 0:
                stop_at = datetime.now(UTC) + timedelta(seconds=SESSION_AUTO_STOP_DELAY)
                return {"status_detail": f"Simulation over and archived, stops at {stop_at:%H:%M} UTC"}
        if time.monotonic() - _finished_since[session_id] < SESSION_AUTO_STOP_DELAY:
            return None
        _finished_since.pop(session_id)
        logger.info(f"Session {session_id} stopped automatically: its simulation is over and archived")
        return {"state": SessionState.CLEANUP, "status_detail": "Simulation over and archived, stopping"}

    def _fail_launch(self, session_id: int, job_id: str, reason: str, stop: bool) -> dict:
        logger.warning(f"Launch of session {session_id} failed: {reason}")
        if stop:
            # Stopped but not purged: its logs stay available to understand the failure
            launcher.stop(job_id)
        _placed_since.pop(job_id, None)
        return {"state": SessionState.READY, "started_at": None, "status_detail": f"Launch failed: {reason}"}

    def update_sessions_state(self, session_ids: list[int], session_state: SessionState):
        for session_id in session_ids:
            game_session = self.session.get(GameSession, session_id)
            if game_session is not None:
                game_session.state = session_state
        self.session.commit()

    def stop_session(self, session_id: int):
        game_session = self.get_or_404(session_id)
        if launcher is not None:
            if game_session.state in (SessionState.ENDED, SessionState.CLEANUP):
                return game_session
            # Not waited (archiving a long simulation takes minutes): the session is in cleanup until the session
            # monitor has archived it and stopped its job (_stop_session_job), then ended
            game_session.state = SessionState.CLEANUP
            game_session.status_detail = "Stopping requested"
            self.session.commit()
            self.session.refresh(game_session)
            return game_session
        game_session.status_detail = None
        game_session.ended_at = datetime.now(UTC)
        game_session.state = SessionState.ENDED
        self.session.commit()
        self.session.refresh(game_session)
        return game_session

    def delete_session(self, session_id: int):
        game_session = self.get_or_404(session_id)
        if launcher is not None:
            launcher.stop(session_job_id(session_id), purge=True)
        # The foreign keys point from the session at its keys, so nothing
        # cascades the other way; participations do, via the relationship.
        keys = [self.session.get(AccessKey, key_id) for key_id in (
            game_session.gm_key_id,
            game_session.operator_key_id,
            game_session.golden_key_id,
        )]
        self.session.delete(game_session)
        for key in keys:
            if key is not None:
                self.session.delete(key)
        self.session.commit()
