"""
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.

Run the orchestrator natively (no Docker), with mock_dynawo, a local nats-server and a ClickHouse that discards everything.
Used by benchmark.py and tsan.py.
"""

import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import tomllib
import urllib.request
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

REPO_ROOT = Path(__file__).resolve().parents[2]
ORCHESTRATOR_DIR = REPO_ROOT / "Orchestrator"


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def edit_config(config_path: Path, **master) -> None:
    """Set [master] values of a config.toml (in place, so that the rest of the file is kept as is)"""
    text = config_path.read_text()
    for key, value in master.items():
        literal = f'"{value}"' if isinstance(value, (str, Path)) else value
        text = re.sub(rf"(?m)^{key}\s*=.*\n", "", text)
        text = text.replace("[master]\n", f"[master]\n{key} = {literal}\n", 1)
    config = tomllib.loads(text)
    assert all(key in config["master"] for key in master)
    config_path.write_text(text)


def write_mock_launcher(case_dir: Path, mock_dynawo: Path, change_rate: float) -> Path:
    """Script to set as myEnvDynawo_path (the orchestrator does not pass its environment on to Dynawo)"""
    launcher = case_dir / "mock_dynawo.sh"
    launcher.write_text(f'#!/bin/sh\nMOCK_DYNAWO_CHANGE_RATE={change_rate} exec "{mock_dynawo}" "$@"\n')
    launcher.chmod(0o755)
    return launcher


class _ClickHouseHandler(BaseHTTPRequestHandler):
    """Accept every query and insert of the ClickHouseLogger, only answer the list of tables"""
    protocol_version = "HTTP/1.1"

    def do_POST(self):
        size = int(self.headers.get("Content-Length", 0))
        query = parse_qs(urlsplit(self.path).query).get("query", [""])[0]
        answer = b""
        if query:  # Insert: the query is in the URL, the rows are in the body. Read and discarded by chunks
            table = re.search(r"INSERT INTO `[^`]*`\.`([^`]*)`", query).group(1)
            chunk = memoryview(bytearray(1 << 20))
            remaining = size
            while remaining:
                read = self.rfile.readinto(chunk[:min(remaining, len(chunk))])
                if not read:
                    break
                remaining -= read
            with self.server.lock:
                self.server.inserted_bytes[table] += size - remaining
        else:
            query = self.rfile.read(size).decode()
            if created := re.match(r"CREATE TABLE IF NOT EXISTS `[^`]*`\.`([^`]*)`", query):
                self.server.tables.append(created.group(1))
            elif "FROM system.tables" in query:
                answer = "".join(f"{table}\n" for table in self.server.tables).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(answer)))
        self.end_headers()
        self.wfile.write(answer)

    def log_message(self, *args):
        pass


class MockClickHouse(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128  # The default (5) resets connections when all the threads of the logger push at once

    def __init__(self):
        super().__init__(("127.0.0.1", 0), _ClickHouseHandler)
        self.lock = threading.Lock()
        self.tables = []
        self.inserted_bytes = Counter()
        threading.Thread(target=self.serve_forever, daemon=True).start()


class NativeStack:
    """
    nats-server + ClickHouse (mock, or an existing server given as host:port) + orchestrator.
    The ports are picked at random, except those of Dynawo (5555, 5556) which are fixed in the orchestrator.
    """

    def __init__(self, build_dir: Path, output_dir: Path, clickhouse: str | None = None):
        self.orchestrator_path = build_dir / "orchestrator_exec"
        self.mock_dynawo_path = build_dir / "mock_dynawo"
        for path in (self.orchestrator_path, self.mock_dynawo_path):
            if not path.exists():
                raise SystemExit(f"{path} not found, build it first (see tests/native/README.md)")
        if shutil.which("nats-server") is None:
            raise SystemExit("nats-server not found, install it with: mise install")
        self.output_dir = output_dir
        self.nats_port, self.nats_monitoring_port, self.dsl_port = free_port(), free_port(), free_port()
        self.nats_url = f"nats://127.0.0.1:{self.nats_port}"
        self.dsl_url = f"http://127.0.0.1:{self.dsl_port}"
        self.clickhouse = None if clickhouse else MockClickHouse()
        self.clickhouse_host, self.clickhouse_port = (
            clickhouse.split(":") if clickhouse else ("127.0.0.1", str(self.clickhouse.server_port)))
        self.orchestrator_log = output_dir / "orchestrator.log"
        self.orchestrator = None
        self.nats = None

    def __enter__(self):
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # Go through __exit__
        self.output_dir.mkdir(parents=True, exist_ok=True)
        with open(self.output_dir / "nats.log", "w") as log:
            self.nats = subprocess.Popen(
                ["nats-server", "-a", "127.0.0.1", "-p", str(self.nats_port), "-m", str(self.nats_monitoring_port)],
                stdout=log, stderr=subprocess.STDOUT)
        self.wait_for(lambda: self.nats_message_count() is not None, 10, "nats-server")
        return self

    def __exit__(self, *_):
        if self.orchestrator is not None and self.orchestrator.poll() is None:
            os.killpg(self.orchestrator.pid, signal.SIGKILL)  # Its own process group, which includes mock_dynawo
            self.orchestrator.wait()
        self.nats.terminate()
        self.nats.wait()
        if self.clickhouse:
            self.clickhouse.shutdown()

    def start_orchestrator(self, *args, prefix=(), env: dict[str, str] | None = None):
        """prefix: command the orchestrator is run by, e.g. a profiler"""
        with open(self.orchestrator_log, "w") as log:
            self.orchestrator = subprocess.Popen(
                [*map(str, prefix), str(self.orchestrator_path), *map(str, args)],
                stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
                env=os.environ | {
                    "NATS_URL": self.nats_url,
                    "CLICKHOUSE_HOST": self.clickhouse_host,
                    "CLICKHOUSE_PORT": self.clickhouse_port,
                    "DSL_SERVER_PORT": str(self.dsl_port),
                } | (env or {}))

    def wait_for_orchestrator(self, max_silence: float = 60) -> int | None:
        """Returns the exit code, or None if the orchestrator is stuck (nothing logged for max_silence seconds)"""
        log_size, last_change = -1, time.monotonic()
        while self.orchestrator.poll() is None:
            if (size := self.orchestrator_log.stat().st_size) != log_size:
                log_size, last_change = size, time.monotonic()
            elif time.monotonic() - last_change > max_silence:
                return None
            time.sleep(0.05)
        return self.orchestrator.returncode

    def nats_message_count(self) -> int | None:
        """Number of messages received by the nats-server"""
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{self.nats_monitoring_port}/varz", timeout=5) as response:
                return int(re.search(rb'"in_msgs": (\d+)', response.read()).group(1))
        except OSError:
            return None

    @staticmethod
    def wait_for(condition, timeout: float, what: str) -> None:
        end = time.monotonic() + timeout
        while not condition():
            if time.monotonic() > end:
                raise TimeoutError(f"{what} not ready after {timeout} s")
            time.sleep(0.1)
