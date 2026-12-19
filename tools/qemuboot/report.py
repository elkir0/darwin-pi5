"""Summarise one boot log of the multi-user macOS route.

    python -m tools.qemuboot.report LOG [--json]

``LOG`` is a ``NAME.log`` written by ``python -m tools.qemuboot``: a ``# ``-prefixed
provenance header first, then the guest UART decoded as latin-1. Guest lines can
be glued (one guest line can start in the middle of another), so every pattern
below is matched with ``re.search`` and none is anchored. The launchd stamps are
the guest's uptime clock: only the ``HH:MM:SS.ffffff`` part is kept and reported
as seconds since the first launchd stamp of the log.

The report holds the provenance header lines, the boot tasks in order, the boot
task that failed, the services that reached ``service state: running``, the ones
that exited abnormally, the respawn pushes, the ``dtv crash:`` records grouped by
process, the last three lines of the log and a one-line verdict.

Exit status: 0 always, 2 when the log cannot be read.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

# re.search only, never ^: a guest line can start in the middle of another line.
_RE_STAMP = re.compile(r"com\.apple\.xpc\.launchd\|\S+ (?P<clock>\d{2}:\d{2}:\d{2}(?:\.\d{1,6})?)")
_RE_TASK = re.compile(
    r"com\.apple\.xpc\.launchd\|.*?\((?P<name>[^()\s]+)\) <Notice>: "
    r"(?P<what>Doing boot task|optional boot task not present)"
)
_RE_FAILED = re.compile(r"com\.apple\.xpc\.launchd\|.*?<Emergency>: Boot task failed: (?P<what>.+)")
_RE_SERVICE = re.compile(r"\((?P<label>system/[^()\s]+)\s+\[\d+\]\)")
_RE_RUNNING = re.compile(
    r"\((?P<label>system/[^()\s]+)\s+\[\d+\]\) <Notice>: service state: running"
)
_RE_EXITED = re.compile(
    r"\((?P<label>system/[^()\s]+)\s+\[\d+\]\) <Error>: exited due to (?P<reason>[^\s|]+)"
)
_RESPAWN_MARK = "Pushing respawn out by"
_RE_CRASH_SIG = re.compile(
    r"dtv crash: (?P<proc>[^\s\[]+)(?:\[\d+\])? sig (?P<sig>\d+) code (?P<code>\S+) "
    r"sub (?P<sub>\S+) slide (?P<slide>\S+) mh (?P<mh>\S+)"
)
_RE_CRASH_REG = re.compile(
    r"dtv crash: (?P<proc>[^\s\[]+) pc (?P<pc>\S+) lr (?P<lr>\S+) sp (?P<sp>\S+) "
    r"fp (?P<fp>\S+) far (?P<far>\S+)"
)
_RE_CRASH_BT = re.compile(r"dtv crash: (?P<proc>[^\s\[]+) bt (?P<rest>.*)")
_RE_HEX = re.compile(r"0x[0-9a-fA-F]+")
_RE_PANIC = re.compile(r"panic\([^)]*\):\s*(?P<text>.+)")


def _clock_seconds(clock: str) -> float:
    """``HH:MM:SS.ffffff`` as seconds; the date part is launchd's epoch, not ours."""
    hours, minutes, seconds = clock.split(":")
    return int(hours) * 3600 + int(minutes) * 60 + float(seconds)


def _fmt_seconds(value: float) -> str:
    """Six decimals at most, no trailing zeros: ``39.722278``, ``0``."""
    text = f"{value:.6f}".rstrip("0").rstrip(".")
    return text or "0"


def _fmt_stamp(stamp: float | None) -> str:
    return "-" if stamp is None else _fmt_seconds(stamp)


def parse_log(text: str) -> dict[str, Any]:
    """Parse a whole boot log into the report dictionary.

    Stamps are seconds since the first launchd stamp of the log, rounded to the
    microsecond; lines without a launchd stamp carry ``None``.
    """
    lines = text.splitlines()
    base = 0.0
    for line in lines:
        stamp = _RE_STAMP.search(line)
        if stamp is not None:
            base = _clock_seconds(stamp.group("clock"))
            break

    provenance: list[str] = []
    boot_tasks: list[dict[str, Any]] = []
    failed: dict[str, Any] | None = None
    running: dict[str, float | None] = {}
    exits: dict[tuple[str, str], int] = {}
    exit_order: list[tuple[str, str]] = []
    respawns: dict[str, int] = {}
    crashes: dict[str, dict[str, Any]] = {}
    crash_order: list[str] = []
    panic_text: str | None = None
    last_stamp = 0.0

    for line in lines:
        if line.startswith("# "):
            provenance.append(line)
            continue
        stamp_match = _RE_STAMP.search(line)
        stamp = (
            round(_clock_seconds(stamp_match.group("clock")) - base, 6)
            if stamp_match is not None
            else None
        )
        if stamp is not None:
            last_stamp = max(last_stamp, stamp)

        task = _RE_TASK.search(line)
        if task is not None:
            what = task.group("what")
            boot_tasks.append(
                {
                    "name": task.group("name"),
                    "stamp": stamp,
                    "status": "done" if what == "Doing boot task" else "absent",
                }
            )
        failed_match = _RE_FAILED.search(line)
        if failed_match is not None and failed is None:
            name, _, reason = failed_match.group("what").strip().partition(" - ")
            failed = {"name": name, "reason": reason, "stamp": stamp}
        running_match = _RE_RUNNING.search(line)
        if running_match is not None:
            running.setdefault(running_match.group("label"), stamp)
        exited = _RE_EXITED.search(line)
        if exited is not None:
            key = (exited.group("label"), exited.group("reason"))
            if key not in exits:
                exit_order.append(key)
            exits[key] = exits.get(key, 0) + 1
        service = _RE_SERVICE.search(line)
        if service is not None and _RESPAWN_MARK in line:
            label = service.group("label")
            respawns[label] = respawns.get(label, 0) + 1
        for pattern in (_RE_CRASH_SIG, _RE_CRASH_REG, _RE_CRASH_BT):
            crash = pattern.search(line)
            if crash is None:
                continue
            proc = crash.group("proc")
            if proc not in crashes:
                crash_order.append(proc)
                crashes[proc] = {
                    "count": 0,
                    "signal": None,
                    "pc": None,
                    "lr": None,
                    "far": None,
                    "mh": None,
                    "slide": None,
                    "bt": [],
                }
            entry = crashes[proc]
            entry["count"] += 1
            if pattern is _RE_CRASH_SIG:
                entry["signal"] = int(crash.group("sig"))
                entry["slide"] = crash.group("slide")
                entry["mh"] = crash.group("mh")
            elif pattern is _RE_CRASH_REG:
                entry["pc"] = crash.group("pc")
                entry["lr"] = crash.group("lr")
                entry["far"] = crash.group("far")
            else:
                entry["bt"] = _RE_HEX.findall(crash.group("rest"))
        panic = _RE_PANIC.search(line)
        if panic is not None and panic_text is None:
            panic_text = panic.group("text").strip()

    body = lines[:]
    while body and not body[-1].strip():
        body.pop()
    if panic_text is not None:
        verdict = f"panic: {panic_text}"
    else:
        verdict = f"no panic in {_fmt_seconds(last_stamp)} s of guest time"
    return {
        "provenance": provenance,
        "boot_tasks": boot_tasks,
        "failed_boot_task": failed,
        "running_services": running,
        "abnormal_exits": [
            {"name": name, "reason": reason, "count": exits[(name, reason)]}
            for name, reason in exit_order
        ],
        "respawns": respawns,
        "crashes": [{"process": proc, **crashes[proc]} for proc in crash_order],
        "last_lines": body[-3:],
        "verdict": verdict,
    }


def render_text(report: dict[str, Any]) -> str:
    """The report as plain text: one section per key, the verdict last."""
    sections: list[tuple[str, list[str]]] = []
    sections.append(("provenance", list(report["provenance"])))
    sections.append(
        (
            "boot tasks",
            [
                f"{_fmt_stamp(task['stamp'])}  {task['name']}  {task['status']}"
                for task in report["boot_tasks"]
            ],
        )
    )
    failed = report["failed_boot_task"]
    failed_rows = []
    if failed is not None:
        row = f"{_fmt_stamp(failed['stamp'])}  {failed['name']}"
        if failed["reason"]:
            row += f"  {failed['reason']}"
        failed_rows.append(row)
    sections.append(("failed boot task", failed_rows))
    sections.append(
        (
            "services running",
            [f"{_fmt_stamp(stamp)}  {name}" for name, stamp in report["running_services"].items()],
        )
    )
    sections.append(
        (
            "services exited abnormally",
            [
                f"{item['name']}  {item['reason']}  x{item['count']}"
                for item in report["abnormal_exits"]
            ],
        )
    )
    sections.append(
        ("pushed to respawn", [f"{name}  x{count}" for name, count in report["respawns"].items()])
    )
    crash_rows = []
    for crash in report["crashes"]:
        parts = [crash["process"], f"x{crash['count']}"]
        for key in ("signal", "pc", "lr", "far", "mh", "slide"):
            if crash[key] is not None:
                parts.append(f"{key}={crash[key]}")
        if crash["bt"]:
            parts.append("bt=" + ",".join(crash["bt"]))
        crash_rows.append("  ".join(parts))
    sections.append(("dtv crash records", crash_rows))
    sections.append(("last 3 lines", list(report["last_lines"])))
    sections.append(("verdict", [report["verdict"]]))

    blocks = []
    for title, rows in sections:
        body = "\n".join(f"  {row}" for row in rows) if rows else "  (none)"
        blocks.append(f"{title}:\n{body}")
    return "\n\n".join(blocks)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="tools.qemuboot.report",
        description="Summarise a tools.qemuboot boot log of the multi-user macOS route.",
    )
    parser.add_argument("log", type=Path, help="the NAME.log to summarise (latin-1 guest UART)")
    parser.add_argument(
        "--json", action="store_true", help="emit the report as JSON instead of text"
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        text = args.log.read_text(encoding="latin-1")
    except OSError as exc:
        print(f"error: cannot read {args.log}: {exc.strerror or exc}", file=sys.stderr)
        return 2
    report = parse_log(text)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(render_text(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
