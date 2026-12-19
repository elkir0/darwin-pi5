"""hil eeprom: the one EEPROM change of the mission, BOOT_ORDER and nothing else.

On a Pi 5 the bootloader configuration is a file inside the EEPROM image, so
no tool changes a line on its own: rpi-eeprom-config merges the new boot.conf
into a full EEPROM image and gives it to rpi-eeprom-update, which rewrites the
EEPROM from that image (at once with rpi-eeprom-ab, or through recovery.bin at
the next reboot). The image used becomes the firmware on the board.

So nothing is written unless the image that would be used is the release
already installed, and unless the only difference between the current
configuration and the new one is the BOOT_ORDER line:

    ./hil_tools/hil eeprom check           # read-only, needs the Pi 5 OS running
    ./hil_tools/hil eeprom apply --yes     # BOOT_ORDER=0xf12, same release only

The build timestamp is the one the bootloader printed on the bench UART
(docs/facts.md, "The bench unit").
"""

from __future__ import annotations

import argparse
import difflib
import re
import shlex
from collections.abc import Callable

from . import ssh
from .config import HilError, load_config, log_event

TARGET_ORDER = "0xf12"
# Build timestamp of bootloader 086b83e3 (2026-05-26), read on the bench UART.
INSTALLED_BUILD = "1779807685"
BOOT_CONF = "/tmp/darwintv-boot.conf"
Say = Callable[[str], None]

ORDER_LINE = re.compile(r"^\s*BOOT_ORDER\s*=\s*(\S+)\s*$")
STATUS_LINE = re.compile(r"^BOOTLOADER:\s*(.+?)\s*$", re.MULTILINE)
# rpi-eeprom-update indents CURRENT like LATEST; an unindented pattern never matches.
CURRENT_LINE = re.compile(r"^\s*CURRENT:.*\((\d+)\)\s*$", re.MULTILINE)
LATEST_LINE = re.compile(r"^\s*LATEST:.*\((\d+)\)", re.MULTILINE)


def parse_versions(text: str) -> dict[str, str | None]:
    """The three facts ``rpi-eeprom-update`` prints when run as a check."""

    def first(pattern: re.Pattern[str]) -> str | None:
        match = pattern.search(text)
        return match.group(1) if match else None

    return {
        "status": first(STATUS_LINE),
        "current": first(CURRENT_LINE),
        "latest": first(LATEST_LINE),
    }


def plan_config(current: str, order: str = TARGET_ORDER) -> tuple[str, list[str]]:
    """The configuration with BOOT_ORDER set to ``order``, and the diff as a list."""
    lines = current.replace("\r\n", "\n").splitlines()
    hits = [i for i, line in enumerate(lines) if ORDER_LINE.match(line)]
    if len(hits) > 1:
        raise HilError("the current configuration has more than one BOOT_ORDER line")
    new = list(lines)
    if hits:
        new[hits[0]] = f"BOOT_ORDER={order}"
    else:
        new.append(f"BOOT_ORDER={order}")
    text = "\n".join(new) + "\n"
    diff = list(difflib.unified_diff(lines, new, "current", "new", n=1, lineterm=""))
    return text, diff


def problems(versions: dict[str, str | None], pending: bool, expected: str) -> list[str]:
    """Why the EEPROM must not be written; empty when it may be."""
    out: list[str] = []
    if pending:
        out.append("an EEPROM update is already pending on the boot partition")
    if versions["status"] != "up to date":
        out.append(
            f"rpi-eeprom-update says {versions['status']!r}: "
            "the package would flash another bootloader release"
        )
    for key in ("current", "latest"):
        if versions[key] != expected:
            out.append(
                f"{key} build timestamp is {versions[key]}, not {expected} "
                "(the bootloader measured on the UART)"
            )
    return out


def _pi5(cfg: dict[str, str], cmd: str, timeout: float = 20) -> str:
    cp = ssh.pi5(cfg, cmd, timeout=timeout)
    if cp is None:
        raise HilError(f"the Pi 5 did not answer ({cfg['PI5_HOST']}): is its OS running?")
    if cp.returncode != 0:
        raise HilError(f"the Pi 5 refused {cmd!r}: {(cp.stderr or cp.stdout).strip()[:300]}")
    return cp.stdout


def check(cfg: dict[str, str], say: Say) -> dict[str, object]:
    """Read everything the decision needs on the Pi 5; write nothing there."""
    # The check exits non-zero when an update is available: keep its output.
    cp = ssh.pi5(cfg, "sudo -n rpi-eeprom-update", timeout=90)
    if cp is None or cp.returncode == 255:
        raise HilError(
            f"the Pi 5 did not answer ({cfg['PI5_HOST']}): is its OS running? "
            f"{(cp.stderr if cp else '') or ''}".strip()
        )
    versions = parse_versions(cp.stdout)
    if versions["status"] is None:
        raise HilError(
            f"rpi-eeprom-update gave no status: {(cp.stderr or cp.stdout).strip()[:300]}"
        )
    current = _pi5(cfg, "sudo -n rpi-eeprom-config", timeout=30)
    latest_image = _pi5(cfg, "rpi-eeprom-update -l", timeout=30).strip()
    bootfs = _pi5(cfg, "sudo -n rpi-eeprom-update -b", timeout=30).strip()
    pending = (
        _pi5(
            cfg,
            f"test -e {shlex.quote(bootfs + '/pieeprom.upd')} && echo yes || echo no",
            timeout=15,
        ).strip()
        == "yes"
    )
    ab_tool = _pi5(cfg, "command -v rpi-eeprom-ab || true", timeout=15).strip() or "not installed"
    package = _pi5(cfg, "dpkg-query -W -f='${Version}' rpi-eeprom", timeout=15).strip()

    say(f"rpi-eeprom package: {package}")
    say(
        f"bootloader: {versions['status']} (current build {versions['current']}, "
        f"latest in the package {versions['latest']})"
    )
    say(f"latest image: {latest_image}")
    say(
        f"rpi-eeprom-ab: {ab_tool} (installed: the write is immediate; else recovery.bin at reboot)"
    )
    say(f"update pending on {bootfs}: {'yes' if pending else 'no'}")
    say("--- current configuration ---")
    say(current.rstrip())
    _, diff = plan_config(current)
    say("--- planned change ---")
    for line in diff:
        say(line)
    found = problems(versions, pending, INSTALLED_BUILD)
    for line in found:
        say(f"REFUSED: {line}")
    if not found:
        say("gate passed: only BOOT_ORDER changes and the bootloader release stays the same")
    return {
        "versions": versions,
        "pending": pending,
        "current": current,
        "diff": diff,
        "problems": found,
    }


def apply(cfg: dict[str, str], say: Say) -> int:
    state = check(cfg, say)
    if state["problems"]:
        raise HilError("EEPROM not touched")
    text, diff = plan_config(str(state["current"]))
    changed = [line for line in diff if line[:1] in "+-" and line[:3] not in ("+++", "---")]
    if len(changed) > 2 or not all("BOOT_ORDER=" in line for line in changed):
        raise HilError(f"the planned change is not just BOOT_ORDER: {changed}")
    quoted = " ".join(shlex.quote(line) for line in text.splitlines())
    _pi5(cfg, f"printf '%s\\n' {quoted} > {BOOT_CONF}", timeout=15)
    say("writing the EEPROM: sudo rpi-eeprom-config --apply (do not cut the power)")
    out = _pi5(cfg, f"sudo -n rpi-eeprom-config --apply {BOOT_CONF}", timeout=300)
    for line in out.splitlines():
        say(line)
    log_event("eeprom_apply", boot_order=TARGET_ORDER, build=INSTALLED_BUILD)
    if "pending" in out.lower():
        say("the bootloader applies it at the next reboot: keep the power on during it")
    say("--- configuration now ---")
    say(_pi5(cfg, "sudo -n rpi-eeprom-config", timeout=30).rstrip())
    return 0


def cmd_eeprom(args: argparse.Namespace) -> int:
    cfg = load_config()

    def say(msg: str) -> None:
        print(f"[hil-eeprom] {msg}", flush=True)

    if args.action == "check":
        check(cfg, say)
        return 0
    if not args.yes:
        raise HilError("apply needs --yes: it is the one EEPROM write of the mission")
    return apply(cfg, say)


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("eeprom", help="the BOOT_ORDER change, same bootloader release only")
    p.add_argument("action", choices=["check", "apply"])
    p.add_argument("--yes", action="store_true", help="required by apply")
    p.set_defaults(func=cmd_eeprom)
