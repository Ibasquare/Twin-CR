"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

What the session manager needs from the platform that runs the sessions, whatever it is.

With a launcher, each session gets its own copy of the session services, so several run at once. Its implementations only
start, follow, locate and stop these services: a new platform needs a subclass of SessionLauncher, and no change in
session_service, which keeps the states of the sessions. The services of a session initialize it themselves (one call to
/init of its configurator), then stay up after the simulation (end or crash) until the session is stopped.
"""

import logging
from abc import ABC, abstractmethod
from dataclasses import dataclass, field

import requests
from fastapi import HTTPException

logger = logging.getLogger("uvicorn.error")

# Progress of the services of a session (SessionLauncher.progress)
WAITING = "waiting"  # Not placed yet (e.g. not enough resources in the cluster)
STARTING = "starting"  # Placed, the session is not initialized yet
INITIALIZED = "initialized"  # Initialized, the Argus backends may still be starting
FAILED = "failed"
GONE = "gone"  # Stopped, or not found

# Services of a session that the session manager calls (SessionLauncher.service_url)
CONFIGURATOR = "configurator-client"
ARGUS_SCADA = "argus-scada"
ARGUS_GM = "argus-gm"


@dataclass
class SessionProgress:
    phase: str
    detail: str


@dataclass
class SessionSpec:
    """What differs from one session to another. The values are raw: a launcher encodes them as it needs."""
    context_id: str
    config_path: str
    scenario_id: str = ""  # Empty when the template has no DSL, so that the configurator generates its minimal script
    public_host: str | None = None  # Host of the URLs given to Argus (SESSION_PUBLIC_URL), None if not set
    # Resources set by the context (service -> setting -> value), else the defaults of the platform
    resources: dict[str, dict[str, str]] = field(default_factory=dict)


def session_job_id(session_id: int) -> str:
    return f"session-{session_id}"


class SessionLauncher(ABC):
    @abstractmethod
    def submit(self, job_id: str, spec: SessionSpec) -> None:
        """Requests the services of a session, without waiting for them: progress() follows them."""

    @abstractmethod
    def progress(self, job_id: str) -> SessionProgress:
        """Where the services of a session stand, without waiting."""

    @abstractmethod
    def running_status(self, job_id: str) -> tuple[bool, str]:
        """Whether the services of a session run, and their status in the words of the platform."""

    @abstractmethod
    def service_url(self, job_id: str, service: str) -> str | None:
        """URL of a service of a session, as reached by the session manager. None if it has none (yet)."""

    @abstractmethod
    def stop(self, job_id: str, purge: bool = False) -> None:
        """Stops the services of a session and frees their resources. Their logs are kept if the platform can, unless
        purge. Succeeds if there is nothing to stop."""

    def backends_ready(self, job_id: str) -> bool:
        """Whether the Argus backends of the session answer: they load the grid after the initialization, before
        answering their /health."""
        for service in (ARGUS_SCADA, ARGUS_GM):
            url = self.service_url(job_id, service)
            try:
                if url is None or not requests.get(f"{url}/health", timeout=5).ok:
                    return False
            except requests.RequestException:
                return False
        return True

    def finished(self, job_id: str) -> bool:
        """Whether the simulation of the session is over and archived, as confirmed by its configurator. False if that
        is not known."""
        url = self.service_url(job_id, CONFIGURATOR)
        try:
            return url is not None and requests.get(f"{url}/status", timeout=5).json().get("finished") is True
        except (requests.RequestException, ValueError):
            return False

    def archive(self, job_id: str) -> None:
        """Requests the archive of the simulation of the session (skipped by the configurator if already done).
        Raises if it fails while the services run (to be retried: the ClickHouse data is lost with the session).
        Skipped, with a warning, when they no longer run (nothing left to archive)."""
        running, status = self.running_status(job_id)
        if not running:
            logger.warning(f"Services of {job_id} not running ({status}): its simulation cannot be archived")
            return
        configurator_url = self.service_url(job_id, CONFIGURATOR)
        if configurator_url is None:
            logger.warning(f"No configurator found for {job_id}: its simulation cannot be archived")
            return
        try:
            # Archiving a long simulation (several GB) takes time: only the response may take long, not the connection
            response = requests.get(f"{configurator_url}/archive", timeout=(10, 3600))
        except requests.RequestException as exc:
            raise HTTPException(status_code=502, detail=f"Archive request failed: {exc}")
        if not response.ok:
            raise HTTPException(status_code=502,
                                detail=f"Archive failed: HTTP {response.status_code} {response.text.strip()}")
        logger.info(f"Archive of {job_id}: {response.text.strip()}")
