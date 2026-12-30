"""The server must exit when it cannot listen on its port.

It used to log the failed bind and carry on: polling the database and ticking
the fail-safe with no listener, so no aircraft could connect while systemd or
docker reported it healthy and never restarted it.
"""
from __future__ import annotations

import os
import subprocess

import pytest

from conftest import REPO_ROOT, SERVER_BIN

EXIT_TIMEOUT_S = 15


@pytest.mark.requires_docker
def test_second_server_on_the_same_port_exits(server_proc, tmp_path):
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(REPO_ROOT / "src" / ".libs")
    log_path = tmp_path / "second-server.log"

    with log_path.open("wb") as log_fp:
        # sourcery skip: dangerous-subprocess-use-audit
        second = subprocess.Popen(
            [str(SERVER_BIN), str(server_proc["config"])],
            cwd=str(REPO_ROOT),
            env=env,
            stdout=log_fp,
            stderr=subprocess.STDOUT,
        )
        try:
            rc = second.wait(timeout=EXIT_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            second.kill()
            second.wait(timeout=5)
            pytest.fail(
                f"second server still running after {EXIT_TIMEOUT_S}s without a listener:\n"
                f"{log_path.read_text()}"
            )

    log = log_path.read_text()
    assert rc == 1, f"expected exit status 1, got {rc}:\n{log}"
    assert f"Failed to listen on port {server_proc['port']}" in log, log
    assert server_proc["proc"].poll() is None, "the first server must be unaffected"
