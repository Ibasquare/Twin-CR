"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Sessions as Nomad jobs, when the session manager runs in the Nomad infrastructure (NOMAD_ADDR set).

Each session is a job of the session job (docs/infra/twincr-session.nomad.hcl, shipped in the image), submitted through
the Nomad HTTP API: the HCL is parsed by Nomad with the variables of the session (/v1/jobs/parse), then registered
(/v1/jobs). The job initializes the session itself (its session-init task calls /init of its configurator), and stays
up after the simulation (end or crash) until it is stopped here (archive, then stop). The launch does not wait: the
session monitor (session_service) follows the jobs of the sessions with progress().
"""

import json
import logging
from pathlib import Path
from urllib.parse import quote

import requests
from fastapi import HTTPException

from backend.services.session_launcher import SessionLauncher, SessionProgress, SessionSpec, ARGUS_GM, ARGUS_SCADA, \
    CONFIGURATOR, FAILED, GONE, INITIALIZED, STARTING, WAITING

logger = logging.getLogger("uvicorn.error")

# Task of the session job that initializes the session (poststart, exits once /init succeeded)
INIT_TASK = "session-init"
# Port label of each service in the session job
PORT_LABELS = {CONFIGURATOR: "configurator", ARGUS_SCADA: "scada_http", ARGUS_GM: "gm_http"}


class NomadSessionLauncher(SessionLauncher):
    def __init__(self, address: str, token: str, job_hcl_path: str, extra_variables: str = "",
                 namespace: str = "default", ca_cert: str = ""):
        self.address = address.rstrip("/")
        self.token = token
        self.job_hcl_path = Path(job_hcl_path)
        # HCL variable assignments added to those of each session (e.g. registry = "...", one per line)
        self.extra_variables = extra_variables
        self.namespace = namespace
        # Certificate file of the authority of an HTTPS address, else the public ones. The certificate is always verified
        self.verify: str | bool = ca_cert or True

    def _request(self, method: str, path: str, **kwargs) -> requests.Response:
        headers = {"X-Nomad-Token": self.token} if self.token else {}
        params = {"namespace": self.namespace, **(kwargs.pop("params", None) or {})}
        try:
            response = requests.request(method, f"{self.address}{path}", headers=headers, params=params,
                                        timeout=30, verify=self.verify, **kwargs)
        except requests.RequestException as exc:
            raise HTTPException(status_code=502, detail=f"Nomad is not reachable at {self.address}: {exc}")
        return response

    def _check(self, response: requests.Response, action: str) -> requests.Response:
        if not response.ok:
            raise HTTPException(
                status_code=502,
                detail=f"Nomad could not {action}: HTTP {response.status_code} {response.text.strip()}",
            )
        return response

    def submit(self, job_id: str, spec: SessionSpec) -> None:
        """Parses the session job with the variables of the session and registers it."""
        assignments: dict = {
            "session_id": job_id,
            "namespace": self.namespace,
            # URL-encoded: the session-init task of the job puts them in the /init URL
            "context_id": quote(spec.context_id, safe=""),
            "config_path": quote(spec.config_path, safe=""),
            "scenario_id": quote(spec.scenario_id, safe=""),
        }
        if spec.public_host is not None:
            assignments["public_host"] = spec.public_host
        if spec.resources:
            assignments["resources"] = spec.resources
        # A JSON string is a valid HCL string literal, a JSON object a valid HCL object (e.g. resources). HCL reads ${
        # and %{ in strings as templates: escaped ($${, %%{) so that values of the context (e.g. java_opts) stay literal.
        def hcl_value(value) -> str:
            return json.dumps(value).replace("${", "$${").replace("%{", "%%{")

        hcl_variables = "\n".join(f"{name} = {hcl_value(value)}" for name, value in assignments.items())
        if self.extra_variables:
            hcl_variables += "\n" + self.extra_variables
        job = self._check(self._request("POST", "/v1/jobs/parse", json={
            "JobHCL": self.job_hcl_path.read_text(),
            "Variables": hcl_variables,
            "Canonicalize": True,
        }), "parse the session job").json()
        self._check(self._request("POST", "/v1/jobs", json={"Job": job}), f"register the job {job_id}")
        logger.info(f"Session job {job_id} submitted")

    def _latest_allocation(self, job_id: str) -> dict | None:
        response = self._request("GET", f"/v1/job/{job_id}/allocations")
        if response.status_code == 404:
            return None
        allocations: list[dict] = self._check(response, f"list the allocations of {job_id}").json()
        if not allocations:
            return None
        return max(allocations, key=lambda allocation: allocation["CreateIndex"])

    def progress(self, job_id: str) -> "SessionProgress":
        """Where the job of a session stands, without waiting (followed by the session monitor of session_service)."""
        response = self._request("GET", f"/v1/job/{job_id}")
        if response.status_code == 404:
            return SessionProgress(GONE, "Session job not found")
        job = self._check(response, f"read the job {job_id}").json()
        if job.get("Stop"):
            return SessionProgress(GONE, "Session job stopped")

        allocation = self._latest_allocation(job_id)
        if allocation is None:
            if job.get("Status") == "dead":
                return SessionProgress(FAILED, "Session job ended before starting")
            return SessionProgress(WAITING, self._placement_detail(job_id))

        task_states = allocation.get("TaskStates") or {}
        failed = [name for name, state in task_states.items() if state["Failed"]]
        if failed or allocation["ClientStatus"] in ("failed", "lost"):
            reasons = "; ".join(
                f"{name}: {(task_states[name].get('Events') or [{}])[-1].get('DisplayMessage', '')}" for name in failed
            )
            return SessionProgress(FAILED, f"Session job {allocation['ClientStatus']}: {reasons}"
                                           f" (nomad alloc status {allocation['ID'][:8]})")
        if allocation["ClientStatus"] == "complete" or job.get("Status") == "dead":
            return SessionProgress(FAILED, "Session job ended")

        init_state = task_states.get(INIT_TASK)
        if init_state and init_state["State"] == "dead":
            return SessionProgress(INITIALIZED, "Starting the Argus backends")
        return SessionProgress(STARTING, "Starting the services of the session")

    def _placement_detail(self, job_id: str) -> str:
        """Why the job has no allocation yet: the resources Nomad lacks to place it, if that is the reason."""
        evaluations: list[dict] = self._check(self._request("GET", f"/v1/job/{job_id}/evaluations"),
                                              f"list the evaluations of {job_id}").json()
        exhausted: set[str] = set()
        for evaluation in evaluations:
            for metrics in (evaluation.get("FailedTGAllocs") or {}).values():
                exhausted.update((metrics.get("DimensionExhausted") or {}).keys())
        if exhausted:
            return f"Waiting for cluster resources ({', '.join(sorted(exhausted))} exhausted: stop another session)"
        return "Waiting for the session to be scheduled"

    def service_url(self, job_id: str, service: str) -> str | None:
        label = PORT_LABELS[service]
        allocation = self._latest_allocation(job_id)
        if allocation is None:
            return None
        details = self._check(self._request("GET", f"/v1/allocation/{allocation['ID']}"),
                              f"read the allocation of {job_id}").json()
        ports = ((details.get("AllocatedResources") or {}).get("Shared") or {}).get("Ports") or []
        for port in ports:
            if port["Label"] == label:
                return f"http://{port['HostIP']}:{port['Value']}"
        return None

    def running_status(self, job_id: str) -> tuple[bool, str]:
        allocation = self._latest_allocation(job_id)
        status = allocation["ClientStatus"] if allocation else "no allocation"
        return status == "running", status

    def stop(self, job_id: str, purge: bool = False) -> None:
        """Stops the job (kept in Nomad with its logs until garbage collected), or removes it with purge."""
        # Nomad answers a DELETE of an unknown job as a success
        if self._request("GET", f"/v1/job/{job_id}").status_code == 404:
            return
        response = self._request("DELETE", f"/v1/job/{job_id}", params={"purge": "true"} if purge else None)
        if response.status_code == 404:
            return
        self._check(response, f"stop the job {job_id}")
        logger.info(f"Session job {job_id} {'purged' if purge else 'stopped'}")
