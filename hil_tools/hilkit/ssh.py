"""SSH transport to the bench.

The PiKVM is reached with a dedicated key, a bench-private known_hosts (pinned,
StrictHostKeyChecking=yes) and a persistent multiplexed connection: the WiFi
link makes every handshake expensive. The user's ~/.ssh/config, known_hosts
and agent are not used nor modified for the PiKVM.

The Pi 5 (DUT running its SD-card OS) is reached with the user's usual SSH
setup; only non-interactive options are added.
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

from .config import HilError

CONTROL_DIR = Path(os.environ.get("HIL_CONTROL_DIR", "/tmp/darwintv-hil"))


def pikvm_args(cfg: dict[str, str]) -> list[str]:
    known_hosts = Path(cfg["HIL_KNOWN_HOSTS"]).expanduser()
    key = Path(cfg["HIL_SSH_KEY"]).expanduser()
    if not known_hosts.is_file():
        raise HilError(
            f"{known_hosts} is missing: pin the PiKVM host key first "
            f"(ssh-keyscan -t ed25519 {cfg['PIKVM_HOST']} > {known_hosts})"
        )
    if not key.is_file():
        raise HilError(f"SSH key {key} is missing")
    CONTROL_DIR.mkdir(mode=0o700, exist_ok=True)
    return [
        "ssh",
        "-F",
        "none",
        "-o",
        "BatchMode=yes",
        "-o",
        "IdentitiesOnly=yes",
        "-i",
        str(key),
        "-o",
        "HostKeyAlgorithms=ssh-ed25519",
        "-o",
        f"UserKnownHostsFile={known_hosts}",
        "-o",
        "GlobalKnownHostsFile=/dev/null",
        "-o",
        "StrictHostKeyChecking=yes",
        "-o",
        "ControlMaster=auto",
        "-o",
        f"ControlPath={CONTROL_DIR / '%C'}",
        "-o",
        "ControlPersist=600",
        "-o",
        "ConnectTimeout=10",
        "-o",
        "ServerAliveInterval=15",
        "-o",
        "ServerAliveCountMax=3",
        "-o",
        "LogLevel=ERROR",
        f"{cfg.get('PIKVM_SSH_USER', 'root')}@{cfg['PIKVM_HOST']}",
    ]


def pikvm(
    cfg: dict[str, str],
    cmd: str,
    *,
    timeout: float = 60,
    check: bool = True,
    stdin: bytes | None = None,
    binary: bool = False,
) -> subprocess.CompletedProcess:
    """Run one command on the PiKVM; stdout/stderr are captured (text unless binary)."""
    kwargs: dict = {"capture_output": True}
    if not binary:
        kwargs.update(text=True, errors="replace")
    try:
        cp = subprocess.run(pikvm_args(cfg) + [cmd], input=stdin, timeout=timeout, **kwargs)
    except subprocess.TimeoutExpired as exc:
        raise HilError(f"pikvm: timed out after {timeout:.0f}s: {cmd[:80]}") from exc
    if check and cp.returncode != 0:
        out = (
            cp.stdout[-600:]
            if isinstance(cp.stdout, str)
            else cp.stdout[-600:].decode("utf-8", "replace")
        )
        err = (
            cp.stderr[-600:]
            if isinstance(cp.stderr, str)
            else cp.stderr[-600:].decode("utf-8", "replace")
        )
        raise HilError(f"pikvm: exit {cp.returncode}: {cmd[:120]}\n{out}{err}")
    return cp


def pi5(
    cfg: dict[str, str],
    cmd: str,
    *,
    timeout: float = 8,
    binary: bool = False,
) -> subprocess.CompletedProcess | None:
    """Run one command on the Pi 5 SD-card OS; None if unreachable."""
    args = [
        "ssh",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=4",
        f"{cfg.get('PI5_SSH_USER', 'pi')}@{cfg['PI5_HOST']}",
        cmd,
    ]
    kwargs: dict = {"capture_output": True}
    if not binary:
        kwargs.update(text=True, errors="replace")
    try:
        return subprocess.run(args, timeout=timeout, **kwargs)
    except subprocess.TimeoutExpired:
        return None
