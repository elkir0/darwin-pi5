"""hil-run: one hardware test, start to finish.

    deploy (optional) -> hil-uart in the background -> hil-power cycle
    -> wait for the capture -> hil-screen -> timings

The UART capture reports ``@ready`` once the serial port is open on the
PiKVM; the plug is only touched after that (plus a short settle).
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

from . import deploy, power, screen, uart
from .config import HIL_DIR, LOG_DIR, HilError, clock, load_config, log_event

GOAL_BANNER = 15.0


def git_describe() -> str:
    try:
        cp = subprocess.run(
            ["git", "log", "-1", "--format=%h %s"], capture_output=True, text=True, timeout=5
        )
        dirty = subprocess.run(
            ["git", "status", "--porcelain"], capture_output=True, text=True, timeout=5
        )
        if cp.returncode == 0:
            head = cp.stdout.strip()
            if dirty.returncode == 0 and dirty.stdout.strip():
                head += " (dirty)"
            return head
    except (OSError, subprocess.TimeoutExpired):
        pass
    return "unknown"


def start_capture(args: argparse.Namespace) -> tuple[subprocess.Popen, Path]:
    cmd = [sys.executable, "-m", "hilkit", "uart", "--timeout", str(args.timeout)]
    for rx in args.stop_on or []:
        cmd += ["--stop-on", rx]
    if args.no_stop:
        cmd.append("--no-stop")
    for text in args.send:
        cmd += ["--send", text]
    for at in args.at:
        cmd += ["--at", str(at)]  # forwarded as given: hil-uart refuses a --send without --at
    env = {**os.environ, "PYTHONPATH": str(HIL_DIR)}
    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env
    )
    assert proc.stdout is not None
    shown: list[str] = []
    for line in proc.stdout:
        print(line, end="", flush=True)
        shown.append(line)
        if line.startswith("@ready"):
            return proc, Path(line.split()[1])
    raise HilError("hil-uart did not start:\n" + "".join(shown[-15:]))


def drain(proc: subprocess.Popen) -> int:
    assert proc.stdout is not None
    for line in proc.stdout:
        print(line, end="", flush=True)
    return proc.wait()


def report(log: Path, t_on: float, signal: bool, args: argparse.Namespace) -> bool:
    try:
        data = json.loads(log.with_suffix(".json").read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise HilError(f"no capture summary next to {log}: {exc}") from exc
    out = ["\n== hil-run ==\n", f"commit: {git_describe()}\n"]
    if args.note:
        out.append(f"note:   {args.note}\n")
    out.append(f"power-on: {clock(t_on)}\n")
    expect = args.expect
    for name, _rx in uart.DEFAULT_MARKERS:
        m = data["markers"].get(name)
        if not m:
            continue
        boot = float(m["t"]) - t_on
        flag = ""
        if name == "loader":
            flag = f"  (goal < {GOAL_BANNER:.0f} s: {'ok' if boot < GOAL_BANNER else 'too slow'})"
        out.append(f"  boot +{boot:7.3f}  {name:<11} {str(m['text']).strip()[:64]}{flag}\n")
    # What the DUT said: a text the bench typed is recorded in the same log.
    said = (
        line
        for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
        if uart.is_uart_line(line)
    )
    hit = bool(expect) and any(expect in line for line in said)
    out.append(f"hdmi: {'signal' if signal else 'pas de signal'}\n")
    out.append(f"log:  {log}\n")
    if expect:
        out.append(f"expected {expect!r}: {'SEEN' if hit else 'NOT SEEN'}\n")
    print("".join(out), end="", flush=True)
    with log.open("a", encoding="utf-8") as fh:
        fh.write("".join(out))
    return bool(expect) and hit


def cmd_run(args: argparse.Namespace) -> int:
    cfg = load_config()

    def say(msg: str) -> None:
        print(msg, flush=True)

    if args.deploy:
        deploy.deploy(cfg, Path(args.deploy).expanduser().resolve(), say)
    commit = git_describe()
    log_event("run_start", commit=commit, note=args.note or "")
    say(f"== hil-run: {commit}" + (f" — {args.note}" if args.note else ""))
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    proc, log = start_capture(args)
    try:
        time.sleep(args.settle)
        t_on = power.cycle(cfg, say, args.wait_sd, args.off_for)
        drain(proc)
        signal = screen.capture(
            cfg, log.with_name(log.name.replace("uart_", "screen_")).with_suffix(".jpg")
        )
    finally:
        if proc.poll() is None:
            proc.terminate()
    hit = report(log, t_on, signal, args)
    log_event("run_end", note=args.note or "", hit=hit)
    return 0 if hit else 1


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("run", help="deploy -> uart -> power cycle -> screen, in one command")
    p.add_argument(
        "--deploy",
        nargs="?",
        const=str(deploy.DEFAULT_SET),
        metavar="PATH",
        help="push this tree/file into the TFTP root first (default path: the make netboot tree)",
    )
    p.add_argument("--timeout", type=float, default=90.0, help="UART capture seconds (default 90)")
    p.add_argument("--stop-on", action="append", metavar="REGEX", help="extra hil-uart stop regex")
    p.add_argument("--no-stop", action="store_true", help="keep capturing until the timeout")
    p.add_argument(
        "--settle", type=float, default=2.0, help="seconds between @ready and the power cycle"
    )
    p.add_argument(
        "--wait-sd",
        type=float,
        default=power.DEFAULT_WAIT_SD,
        metavar="SEC",
        help="wait for a silent SD OS before cutting (0 = cut at once, for a hung darwintv boot)",
    )
    p.add_argument(
        "--off-for",
        type=float,
        default=power.OFF_SETTLE,
        metavar="SEC",
        help="plug off time in the cycle",
    )
    p.add_argument("--expect", default="DarwinTV loader", help="text that makes the run exit 0")
    p.add_argument("--note", default="", help="what this run tests (journal)")
    p.add_argument(
        "--send",
        action="append",
        default=[],
        metavar="TEXT",
        help="type TEXT on the DUT console at --at seconds; \\r is Enter (repeat both)",
    )
    p.add_argument(
        "--at",
        action="append",
        type=float,
        default=[],
        metavar="SEC",
        help="seconds after the start of the capture for the matching --send",
    )
    p.set_defaults(func=cmd_run)
