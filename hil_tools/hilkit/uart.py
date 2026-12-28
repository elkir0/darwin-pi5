"""hil-uart: timestamped capture of the DUT debug UART, read on the PiKVM.

The serial port is opened by a small pyserial script on the PiKVM (pyserial is
preinstalled there). Lines travel back over the multiplexed SSH session and are
stamped here with the Mac wall clock, so they share a time base with the power
events written by hil-power (logs/events.jsonl).

Run it in the background and start it before acting on the plug: the capture is
live once it prints ``@ready``.

``--send TEXT --at SEC`` makes that same script type TEXT on the console SEC
seconds after the start of its capture: it holds the port exclusively, so it is
the only one that can write. Each text typed comes back as a ``SENT`` line,
kept apart from the UART lines (never a marker, never a stop).
"""

from __future__ import annotations

import argparse
import json
import math
import queue
import re
import shlex
import signal
import subprocess
import threading
import time
from collections.abc import Callable, Iterator, Sequence
from pathlib import Path
from typing import IO

from . import ssh
from .config import (
    LIVE_POINTER,
    LOG_DIR,
    HilError,
    clock,
    load_config,
    log_event,
    power_on_before,
)

BAUD = 115200
POWER_DOWN = re.compile(r"reboot: Power down")
# The two-character escapes --send translates; any other backslash is typed as is.
ESCAPES = {"r": "\r", "n": "\n", "\\": "\\"}

# Runs on the PiKVM: python3 -u - <dev> <timeout> [--send SEC HEX]... Refuses to
# share the port. The source travels on stdin, so a schedule goes through argv:
# SEC is the delay since t0, HEX the text to type. Kept to Python 3.8.
REMOTE_CAPTURE = r"""
import os
import sys
import time

dev, timeout = sys.argv[1], float(sys.argv[2])

# Texts to type, as (seconds since t0, bytes), the shortest delay first.
sends = []
rest = sys.argv[3:]
while rest:
    if len(rest) < 3 or rest[0] != "--send":
        sys.exit("usage: python3 - <dev> <timeout> [--send SEC HEX]...")
    sends.append((float(rest[1]), bytes.fromhex(rest[2])))
    rest = rest[3:]
sends.sort(key=lambda send: send[0])


def holders():
    found = set()
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or pid == str(os.getpid()):
            continue
        try:
            fds = os.listdir("/proc/%s/fd" % pid)
        except OSError:
            continue
        for fd in fds:
            try:
                if os.readlink("/proc/%s/fd/%s" % (pid, fd)) == dev:
                    found.add(pid)
            except OSError:
                pass
    return sorted(found)


import serial  # noqa: E402  (preinstalled on the PiKVM)

for attempt in range(20):
    busy = holders()
    if not busy:
        break
    if attempt == 19:
        print("BUSY " + ",".join(busy), flush=True)
        sys.exit(3)
    time.sleep(0.5)

try:
    port = serial.Serial(dev, 115200, timeout=0.2, exclusive=True)
except serial.SerialException as exc:
    print("BUSY " + str(exc), flush=True)
    sys.exit(3)
port.reset_input_buffer()
t0 = time.monotonic()
print("READY", flush=True)
buf = b""
last = t0
try:
    while True:
        now = time.monotonic()
        # Typed from this loop, which wakes at least every 0.2 s (the read timeout).
        while sends and now - t0 >= sends[0][0]:
            data = sends.pop(0)[1]
            written = port.write(data)
            print("SENT\t%.3f\t%d" % (time.monotonic() - t0, written), flush=True)
        left = timeout - (now - t0)
        if left <= 0:
            break
        buf += port.read(512)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            text = line.decode("utf-8", "replace").rstrip("\r")
            print("%.3f\t%s" % (time.monotonic() - t0, text), flush=True)
            last = time.monotonic()
        if time.monotonic() - last > 2.0:
            # Heartbeat: a closed SSH session breaks this pipe within 2 s.
            print("PING %.3f" % (time.monotonic() - t0), flush=True)
            last = time.monotonic()
    if buf:
        tail = buf.decode("utf-8", "replace").rstrip("\r")
        print("%.3f\t%s" % (time.monotonic() - t0, tail), flush=True)
except BrokenPipeError:
    pass
finally:
    port.close()
"""

# Name -> regex. The first match of each is reported with its timing.
DEFAULT_MARKERS: list[tuple[str, str]] = [
    ("bootrom", r"RPi: BOOTSYS"),
    ("bootloader", r"RPi: BOOTLOADER"),
    ("boot-mode", r"Boot mode:"),
    ("config", r"Read config"),
    ("kernel-load", r"Loading '"),
    ("linux", r"Booting Linux"),
    ("loader", r"DarwinTV loader"),
    ("load-error", r"load error:"),
    ("stub", r"DarwinTV test payload"),
    # What the test stub concludes about the layout XNU expects (boot.c).
    ("handoff", r"xnu layout: (ok|WRONG)"),
    ("xnu", r"Darwin Kernel Version"),
    ("fault", r"\bFAULT\b"),
    ("panic", r"\bpanic\b"),
    ("power-down", r"reboot: Power down"),
    ("login", r"login:"),
]
# Capture ends early on these unless --stop-on replaces the list.
DEFAULT_STOP = [r"\bpanic\b", r"login:", r"reboot: Power down", r"\bFAULT\b", r"payload done"]

# How a control character of a --send text is shown in the log and the summary.
_SHOWN = {"\r": r"\r", "\n": r"\n", "\t": r"\t"}

# A line of the log that records a text --send typed: the DUT did not say it.
_TYPED = re.compile(r"^\[[0-9:.]+\] >> sent \+[\d. ]+ +\d+ bytes")


# The kernels before 27/12/2026 say what the 1st, 10th, 100th... report of a USB keyboard
# holds: it is what is being typed, a password maybe. The bench never keeps it.
_KEYS = re.compile(r"(\breport \d+, \d+ bytes:).*")


def without_keys(text: str) -> str:
    """The line without the bytes of a keyboard's report."""
    return _KEYS.sub(r"\1 (not kept)", text)


def is_uart_line(line: str) -> bool:
    """False for the line of a text the bench typed: a wait reads what the DUT said."""
    return _TYPED.match(line) is None


def translate(text: str) -> str:
    """The escapes ``--send`` understands: ``\\r``, ``\\n`` and ``\\\\``; nothing else is one."""
    return re.sub(r"\\(.)", lambda m: ESCAPES.get(m.group(1), m.group(0)), text)


def sent_line(raw: str) -> tuple[float, int] | None:
    """(seconds since t0, bytes) of a ``SENT<TAB><rel><TAB><nbytes>`` line, else None.

    A UART line always starts with its timestamp, so it can never read as one.
    """
    word, tab, rest = raw.partition("\t")
    if word != "SENT" or not tab:
        return None
    fields = rest.split("\t")
    if len(fields) != 2:
        return None
    try:
        return float(fields[0]), int(fields[1])
    except ValueError:
        return None


def _visible(text: str) -> str:
    """The text on one log line: control characters appear as escapes."""
    out = []
    for ch in text:
        if ch in _SHOWN:
            out.append(_SHOWN[ch])
        elif ch.isprintable():
            out.append(ch)
        else:
            out.append(f"\\x{ord(ch):02x}" if ord(ch) < 256 else f"\\u{ord(ch):04x}")
    return "".join(out)


class Tap:
    """A live serial capture running on the PiKVM."""

    def __init__(
        self, cfg: dict[str, str], timeout: float, sends: Sequence[tuple[float, str]] = ()
    ) -> None:
        self.cfg = cfg
        self.timeout = timeout
        # (seconds since the start of the capture, text), in order of time: the n-th
        # SENT line of the PiKVM is the n-th of these.
        self.sends = sorted(sends, key=lambda send: send[0])
        self.proc: subprocess.Popen[bytes] | None = None
        self._lines: queue.Queue[tuple[float, str] | None] = queue.Queue()
        self._reader: threading.Thread | None = None

    def start(self) -> None:
        dev = self.cfg.get("PIKVM_SERIAL_DEV", "/dev/ttyUSB0")
        cmd = f"python3 -u - {shlex.quote(dev)} {self.timeout + 5:.0f}"
        for at, text in self.sends:
            cmd += f" --send {shlex.quote(str(at))} {shlex.quote(translate(text).encode().hex())}"
        self.proc = subprocess.Popen(
            ssh.pikvm_args(self.cfg) + [cmd],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self.proc.stdin.write(REMOTE_CAPTURE.encode())
        self.proc.stdin.close()
        self._reader = threading.Thread(target=self._pump, args=(self.proc.stdout,), daemon=True)
        self._reader.start()

    def _pump(self, stream: IO[bytes]) -> None:
        for raw in stream:
            self._lines.put((time.time(), raw.decode("utf-8", "replace").rstrip("\n")))
        self._lines.put(None)

    def lines(self, abort: Callable[[], bool] | None = None) -> Iterator[tuple[float, float, str]]:
        """Yield (wall clock, seconds since capture start, text) until EOF or abort()."""
        while True:
            try:
                item = self._lines.get(timeout=0.5)
            except queue.Empty:
                if abort is not None and abort():
                    return
                continue
            if item is None:
                return
            recv_t, raw = item
            head, _sep, text = raw.partition("\t")
            try:
                rel = float(head)
            except ValueError:
                rel, text = -1.0, raw  # ssh diagnostics
            yield recv_t, rel, without_keys(text)

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def _parse_regexes(patterns: list[str] | None, fallback: list[str]) -> list[re.Pattern[str]]:
    return [re.compile(rx) for rx in (patterns if patterns else fallback)]


def summarize(
    log_path: Path,
    start: float,
    n_lines: int,
    found: dict[str, dict[str, object]],
    stop_hit: tuple[str, float] | None,
    abort: bool,
    sent: Sequence[dict[str, float | int | str]] = (),
    schedule: Sequence[tuple[float, str]] = (),
) -> str:
    out = ["\n== hil-uart summary ==\n", f"log:    {log_path}\n", f"lines:  {n_lines}\n"]
    if found:
        out.append("markers (capture +s / boot +s since the last power-on):\n")
        for name, _rx in DEFAULT_MARKERS:
            if name not in found:
                continue
            m = found[name]
            t = float(m["t"])
            on = power_on_before(t, start)
            boot = f"boot +{t - on:7.3f}" if on is not None else "           "
            text = str(m["text"]).strip()[:72]
            out.append(f"  +{float(m['rel']):9.3f}  {boot}  {name:<11} {text}\n")
    # The SENT lines come back in the order of the schedule: the first len(sent) are typed.
    for i, (at, text) in enumerate(schedule):
        if i < len(sent):
            head = f"  sent: +{float(sent[i]['rel']):9.3f}  {int(sent[i]['bytes'])} bytes  "
        else:
            head = f"  sent: +{at:9.3f}  not typed: the capture ended first  "
        out.append(head + _visible(text) + "\n")
    if stop_hit:
        out.append(f"stopped: /{stop_hit[0]}/ at +{stop_hit[1]:.3f}s\n")
    elif abort:
        out.append("stopped: signal\n")
    else:
        out.append("stopped: timeout\n")
    return "".join(out)


def cmd_uart(args: argparse.Namespace) -> int:
    cfg = load_config()
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    start = time.time()
    log_path = LOG_DIR / f"uart_{time.strftime('%Y%m%d-%H%M%S', time.localtime(start))}.log"
    markers = [(name, re.compile(rx)) for name, rx in DEFAULT_MARKERS]
    stops = [] if args.no_stop else _parse_regexes(args.stop_on, DEFAULT_STOP)
    found: dict[str, dict[str, object]] = {}
    stop_hit: tuple[str, float] | None = None
    abort = False
    published = False
    n_lines = 0
    # (seconds since the start of the capture, text) in order of time: the SENT lines
    # come back in that order too.
    schedule = sorted(
        ((at, text) for text, at in zip(args.send, args.at, strict=True)),
        key=lambda send: send[0],
    )
    # One {rel, bytes, text} per SENT line of the PiKVM, in order.
    sent: list[dict[str, float | int | str]] = []

    def on_signal(signum: int, frame: object) -> None:  # noqa: ANN001, ARG001
        nonlocal abort
        abort = True

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    log_path.write_text(
        f"# hil-uart {time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(start))} "
        f"dev={cfg.get('PIKVM_SERIAL_DEV', '/dev/ttyUSB0')} baud={BAUD} timeout={args.timeout}s\n",
        encoding="utf-8",
    )
    tap = Tap(cfg, args.timeout, schedule)
    try:
        tap.start()
        for recv_t, rel, text in tap.lines(lambda: abort):
            if rel < 0:
                if text.startswith("PING "):
                    continue
                typed = sent_line(text)
                if typed is not None and len(sent) < len(schedule):
                    # Typed by the PiKVM, not said by the DUT: no marker, no stop.
                    done = {"rel": typed[0], "bytes": typed[1], "text": schedule[len(sent)][1]}
                    sent.append(done)
                    line = (
                        f"[{clock(recv_t)}] >> sent +{typed[0]:9.3f}  {typed[1]} bytes"
                        f"  {_visible(str(done['text']))}"
                    )
                    with log_path.open("a", encoding="utf-8") as log:
                        log.write(line + "\n")
                    print(line, flush=True)
                    continue
                if text == "READY":
                    # Published only once the port is really open and flushed.
                    LIVE_POINTER.write_text(str(log_path), encoding="utf-8")
                    published = True
                    log_event("uart_ready", log=str(log_path))
                    print(f"@ready {log_path}", flush=True)
                else:
                    print(f"[hil-uart] ssh: {text}", flush=True)
                    if text.startswith("BUSY"):
                        raise HilError(
                            f"{cfg.get('PIKVM_SERIAL_DEV')} is busy on the PiKVM "
                            f"({text[5:].strip()}); another capture is running"
                        )
                continue
            if not text.strip():
                continue
            n_lines += 1
            line = f"[{clock(recv_t)}] +{rel:9.3f}  {text}"
            with log_path.open("a", encoding="utf-8") as log:
                log.write(line + "\n")
            print(line, flush=True)
            for name, rx in markers:
                if name not in found and rx.search(text):
                    found[name] = {"t": recv_t, "rel": rel, "text": text}
            if stop_hit is None:
                for rx in stops:
                    if rx.search(text):
                        stop_hit = (rx.pattern, rel)
            if stop_hit or abort:
                break
    finally:
        tap.stop()
        if published and LIVE_POINTER.read_text(encoding="utf-8") == str(log_path):
            LIVE_POINTER.unlink(missing_ok=True)

    summary = summarize(log_path, start, n_lines, found, stop_hit, abort, sent, schedule)
    with log_path.open("a", encoding="utf-8") as log:
        log.write(summary)
    print(summary, end="", flush=True)
    log_path.with_suffix(".json").write_text(
        json.dumps(
            {
                "log": str(log_path),
                "start": start,
                "lines": n_lines,
                "markers": found,
                "sent": sent,
                "stop": stop_hit,
                "aborted": abort,
            },
            indent=1,
        )
        + "\n",
        encoding="utf-8",
    )
    return 0


def _text(value: str) -> str:
    if not value:
        raise argparse.ArgumentTypeError("nothing to type")
    return value


def _seconds(value: str) -> float:
    try:
        sec = float(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a number of seconds: {value!r}") from None
    if not math.isfinite(sec) or sec < 0:
        raise argparse.ArgumentTypeError("seconds after the start of the capture, so not negative")
    return sec


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("uart", help="capture the DUT UART (run in the background)")
    p.add_argument("--timeout", type=float, default=60.0, help="seconds to capture (default 60)")
    p.add_argument(
        "--stop-on",
        action="append",
        metavar="REGEX",
        help="stop when a line matches (repeatable; replaces the default list)",
    )
    p.add_argument("--no-stop", action="store_true", help="never stop before the timeout")
    p.add_argument(
        "--send",
        action="append",
        type=_text,
        default=[],
        metavar="TEXT",
        help="type TEXT on the DUT console --at seconds after the capture starts; "
        "the escape \\r is Enter (the n-th --send goes with the n-th --at)",
    )
    p.add_argument(
        "--at",
        action="append",
        type=_seconds,
        default=[],
        metavar="SEC",
        help="seconds after the start of the capture for the matching --send",
    )

    def paired(args: argparse.Namespace) -> int:
        if len(args.send) != len(args.at):
            p.error("--send and --at come as a pair")
        return cmd_uart(args)

    p.set_defaults(func=paired)
