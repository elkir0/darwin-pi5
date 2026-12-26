"""tools/guest-update/network-time.sh: which time server macOS asks, with a file of its own.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "guest-update" / "network-time.sh"


def run(conf: Path, tmp_path: Path, **more: str) -> subprocess.CompletedProcess[str]:
    """The script, with a ``killall`` that writes down what it was asked and touches nothing."""
    script = tmp_path / "network-time.sh"
    text = SCRIPT.read_text().replace(
        "PATH=/usr/bin:/bin:/usr/sbin:/sbin", f"PATH={tmp_path}/bin:/usr/bin:/bin"
    )
    script.write_text(text)
    (tmp_path / "bin").mkdir(exist_ok=True)
    killall = tmp_path / "bin" / "killall"
    killall.write_text(f'#!/bin/sh\necho "$@" >> {tmp_path}/killed\n')
    killall.chmod(0o755)
    env = {**os.environ, "NTP_CONF": str(conf), **more}
    return subprocess.run(["sh", str(script)], env=env, capture_output=True, text=True, check=False)


@pytest.mark.parametrize(
    "before", [None, "", "server time.apple.com\n", "server time.euro.apple.com\n"]
)
def test_apples_server_or_none_is_replaced(tmp_path: Path, before: str | None) -> None:
    conf = tmp_path / "ntp.conf"
    if before is not None:
        conf.write_text(before)
    done = run(conf, tmp_path)
    assert done.returncode == 0, done.stderr
    assert conf.read_text() == "server pool.ntp.org\n"
    assert (conf.stat().st_mode & 0o777) == 0o644
    assert (tmp_path / "killed").read_text() == "timed\n"
    again = run(conf, tmp_path)
    assert "kept" in again.stdout
    assert (tmp_path / "killed").read_text() == "timed\n", "nothing is started again for nothing"


@pytest.mark.parametrize("name", ["ntp.example.org", "192.0.2.1", "notapple.com"])
def test_a_server_somebody_chose_is_kept(tmp_path: Path, name: str) -> None:
    conf = tmp_path / "ntp.conf"
    conf.write_text(f"# mine\nserver {name} iburst\n")
    assert run(conf, tmp_path).returncode == 0
    assert conf.read_text() == f"# mine\nserver {name} iburst\n"
    assert not (tmp_path / "killed").exists()
    assert run(conf, tmp_path, NTP_SERVER="ntp.other.org").returncode == 0
    assert conf.read_text() == "server ntp.other.org\n"


def test_a_file_that_cannot_be_written_is_said(tmp_path: Path) -> None:
    done = run(tmp_path / "nowhere" / "ntp.conf", tmp_path)
    assert done.returncode == 1 and "cannot be written" in done.stderr


def test_shellcheck() -> None:
    tool = shutil.which("shellcheck")
    if tool is None:
        pytest.skip("no shellcheck")
    done = subprocess.run([tool, str(SCRIPT)], capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stdout
