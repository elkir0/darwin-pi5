"""hil-hid: a keyboard and a mouse for the DUT, typed over its debug UART.

With the bench-only boot argument ``dtvhidserial=1`` the DUT's kernel turns small frames that
arrive on its serial line into the reports of a virtual USB keyboard and of a virtual absolute
pointer. This side turns actions into frames, times them, and a small script on the PiKVM writes
them to the port, the capture (``hil uart``) running beside as usual:

    hil hid click 960 540 key cmd+space type Terminal key return --shot after.jpg

Nothing typed is ever printed, logged or raised, not the text of ``type`` nor the keys of
``key``: only how many characters were typed. A character or a key that the layout has not is
refused before anything is sent, by its place and never by what it is.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import math
import queue
import shlex
import subprocess
import sys
import threading
import time
import unicodedata
from collections.abc import Callable, Iterable, Sequence
from contextlib import suppress
from functools import partial
from pathlib import Path
from typing import IO, NamedTuple

from . import screen, ssh
from .config import HilError, load_config, log_event
from .keylayouts import KEYS, LAYOUTS

# The modifier bits of a USB boot keyboard report, and the buttons of the pointer.
CTRL, SHIFT, ALT, CMD = 0x01, 0x02, 0x04, 0x08
LEFT, RIGHT = 0x01, 0x02
DEFAULT_SIZE = (1920, 1080)  # the picture hil screen gives
AXIS_MAX = 32767
# The kernel reads its line every 16 ms and lets go of a key, or a button, after 1000 ms without
# a frame of its kind: no two frames closer than this, and what is held is sent again meanwhile.
GAP_MS = 8
REPEAT_MS = 300
STROKE_MS, PAUSE_MS = 24, 16  # a key held, then the pause before the next stroke
SETTLE_MS, PRESS_MS = 60, 60  # a click: the move settles, the button is down
DOUBLE_GAP_MS = 40  # between the two clicks of a double click
DRAG_STEPS, DRAG_MS = 20, 400
NOTCH_MS = 40  # between two notches of the wheel
# Seconds beyond the schedule for the SSH session and the port.
GRACE_S = 30.0

HELP = """\
actions, in the order given (X and Y are pixels of the picture, --size for another one):
  move X Y                the pointer there
  click X Y               there, the left button: the move settles 60 ms, down 60 ms, up
  right-click X Y         the right button
  double-click X Y        two clicks 40 ms apart
  drag X1 Y1 X2 Y2        the button down, about 20 steps in 400 ms, up
  scroll N                N notches of the wheel, where the pointer is (the centre of the picture
                          until this command moved it); with macOS's natural scrolling, its
                          default, positive goes down the page
  scroll-at X Y N         there, then N notches
  key COMBO               modifiers ctrl shift alt cmd joined by +, then a key: a name (space,
                          return, esc, tab, up, f5...), a letter, a digit or a punctuation
                          sign, taken as the key that types it on the layout, without the
                          modifiers of its character
  type TEXT               TEXT on the layout, 40 ms a character; `-` reads it from stdin
  sleep SEC               nothing for SEC seconds

Whatever is held is released at the end. Passwords are typed by a person, never with this."""

# The frames of the contract: 0x02, K or M, the payload in lower-case hex, the sum of the ASCII
# codes from K or M to the last digit, modulo 256, then 0x03.


def frame(kind: bytes, payload: bytes) -> bytes:
    """The frame around a keyboard report (8 bytes) or a pointer report (6 bytes)."""
    body = kind + payload.hex().encode("ascii")
    return b"\x02" + body + f"{sum(body) % 256:02x}".encode("ascii") + b"\x03"


def key_report(mods: int = 0, *usages: int) -> bytes:
    """Modifiers, the reserved byte, then six key usages (HID page 7), the rest of them 0."""
    keys = list(usages[:6]) + [0] * (6 - min(len(usages), 6))
    return bytes([mods, 0, *keys])


def pointer_report(buttons: int, x: int, y: int, wheel: int = 0) -> bytes:
    """Buttons, X and Y from 0 to 32767 over the whole screen, the wheel (positive: up)."""
    return bytes([buttons, x & 0xFF, x >> 8, y & 0xFF, y >> 8, wheel & 0xFF])


def axis(pixel: int, pixels: int) -> int:
    """Where the centre of a pixel of a picture ``pixels`` wide falls on 0..32767.

    A pixel outside the picture is its nearest one.
    """
    pixel = min(max(pixel, 0), pixels - 1)
    return round((pixel + 0.5) * AXIS_MAX / pixels)


class Plan:
    """The frames of one command, each with its time in ms since the first."""

    def __init__(self, size: tuple[int, int] = DEFAULT_SIZE) -> None:
        self.size = size
        # Where the pointer is until it is moved: the centre of the picture.
        self.spot = (axis(size[0] // 2, size[0]), axis(size[1] // 2, size[1]))
        self.now = 0
        self.frames: list[tuple[int, bytes]] = []
        self.keys = bytes(8)  # the last keyboard report sent
        self.pointer = bytes(6)  # the last pointer report sent

    def at(self, x: int, y: int) -> tuple[int, int]:
        """A pixel of the picture as the pointer reads it."""
        return axis(x, self.size[0]), axis(y, self.size[1])

    def key(self, mods: int = 0, *usages: int, after: int = 0) -> None:
        self.send(key_report(mods, *usages), after)

    def point(
        self,
        *,
        buttons: int = 0,
        wheel: int = 0,
        spot: tuple[int, int] | None = None,
        after: int = 0,
    ) -> None:
        if spot is not None:
            self.spot = spot
        self.send(pointer_report(buttons, *self.spot, wheel), after)

    def send(self, report: bytes, after: int = 0) -> None:
        """``report`` once ``after`` ms passed, never closer than GAP_MS to the frame before."""
        self.wait(after)
        self.now = max(self.now, self.frames[-1][0] + GAP_MS if self.frames else 0)
        keyboard = len(report) == 8
        self.frames.append((self.now, frame(b"K" if keyboard else b"M", report)))
        if keyboard:
            self.keys = report
        else:
            self.pointer = report

    def wait(self, ms: float) -> None:
        """The time that passes with nothing new; what is held is sent again meanwhile.

        A burst every REPEAT_MS less the GAP_MS a second report of it needs: each kind is
        then never more than REPEAT_MS without a frame of its own. Only what is down is
        repeated: not a wheel that moved, not a pointer that only moved.
        """
        end = self.now + round(ms)
        tick = self.now
        while self.held() and tick + REPEAT_MS - GAP_MS < end:
            tick += REPEAT_MS - GAP_MS
            self.now = tick
            if self.pointer[0] & 7:
                self.point(buttons=self.pointer[0])  # the buttons first: a drag stays alive
            if any(self.keys):
                self.send(self.keys)
        self.now = max(self.now, end)

    def held(self) -> bool:
        """A key, a modifier or a button is down."""
        return any(self.keys) or bool(self.pointer[0] & 7)

    def let_go(self) -> None:
        """Everything up, unless nothing is down: the last report of each kind is neutral."""
        if self.pointer[0] & 7:
            self.point(buttons=0)
        if any(self.keys):
            self.key(0)


# The actions. Each one leaves nothing down.


def move(plan: Plan, *, x: int, y: int) -> None:
    plan.point(spot=plan.at(x, y))


def click(plan: Plan, *, x: int, y: int, button: int = LEFT) -> None:
    plan.point(spot=plan.at(x, y))
    plan.point(buttons=button, after=SETTLE_MS)
    plan.point(buttons=0, after=PRESS_MS)


def right_click(plan: Plan, *, x: int, y: int) -> None:
    click(plan, x=x, y=y, button=RIGHT)


def double_click(plan: Plan, *, x: int, y: int) -> None:
    click(plan, x=x, y=y)
    plan.point(buttons=LEFT, after=DOUBLE_GAP_MS)
    plan.point(buttons=0, after=PRESS_MS)


def drag(plan: Plan, *, x1: int, y1: int, x2: int, y2: int) -> None:
    start, end = plan.at(x1, y1), plan.at(x2, y2)
    plan.point(spot=start)
    plan.point(buttons=LEFT, after=SETTLE_MS)
    for step in range(1, DRAG_STEPS + 1):
        spot = (
            round(start[0] + (end[0] - start[0]) * step / DRAG_STEPS),
            round(start[1] + (end[1] - start[1]) * step / DRAG_STEPS),
        )
        plan.point(buttons=LEFT, spot=spot, after=DRAG_MS // DRAG_STEPS)
    plan.point(buttons=0, after=STROKE_MS)


def scroll(plan: Plan, *, n: int) -> None:
    wheel = 1 if n > 0 else -1
    for notch in range(abs(n)):
        plan.point(wheel=wheel, after=0 if notch == 0 else NOTCH_MS)


def scroll_at(plan: Plan, *, x: int, y: int, n: int) -> None:
    plan.point(spot=plan.at(x, y))
    plan.wait(SETTLE_MS)
    scroll(plan, n=n)


def combo(plan: Plan, *, mods: int, usage: int) -> None:
    """The modifiers one by one, the key STROKE_MS, then the modifiers up the other way round."""
    down = 0
    pressed: list[int] = []
    for bit in (CTRL, SHIFT, ALT, CMD):
        if mods & bit:
            plan.key(down | bit, after=PAUSE_MS if pressed else 0)
            down |= bit
            pressed.append(bit)
    plan.key(down, usage, after=PAUSE_MS if pressed else 0)
    plan.key(down, after=STROKE_MS)
    for bit in reversed(pressed):
        down &= ~bit
        plan.key(down, after=PAUSE_MS)
    plan.wait(PAUSE_MS - GAP_MS)


def type_text(plan: Plan, *, text: str, layout: str) -> None:
    """A stroke is the key down STROKE_MS with its modifiers, then up and PAUSE_MS. A dead key
    is one stroke and what completes it the next: two characters on one key never merge."""
    table = LAYOUTS[layout]
    for ch in text:
        for mods, usage in strokes(ch, table):
            plan.key(mods, usage)
            plan.key(0, after=STROKE_MS)
            plan.wait(PAUSE_MS)


def pause(plan: Plan, *, sec: float) -> None:
    plan.wait(sec * 1000)


Action = Callable[[Plan], None]


def schedule(actions: Iterable[Action], size: tuple[int, int]) -> list[tuple[int, bytes]]:
    """Every frame of the actions with its time in ms, and nothing left down."""
    plan = Plan(size)
    for action in actions:
        action(plan)
    plan.let_go()
    return plan.frames


def wire(frames: Sequence[tuple[int, bytes]]) -> list[str]:
    """What the PiKVM reads: ``DELAY_MS HEX_OF_THE_FRAME``, the delay since the frame before."""
    out, last = [], 0
    for at, data in frames:
        out.append(f"{at - last} {data.hex()}")
        last = at
    return out


# The actions of one command line, refused before anything is sent.

# Action -> its arguments after its name, as the help names them.
ARGUMENTS = {
    "move": "X Y",
    "click": "X Y",
    "right-click": "X Y",
    "double-click": "X Y",
    "drag": "X1 Y1 X2 Y2",
    "scroll": "N",
    "scroll-at": "X Y N",
    "key": "COMBO",
    "type": "TEXT",
    "sleep": "SEC",
}
OPTIONS = ("--shot", "--wait", "--layout", "--size")
MODIFIERS = {
    "ctrl": CTRL,
    "control": CTRL,
    "shift": SHIFT,
    "alt": ALT,
    "opt": ALT,
    "option": ALT,
    "cmd": CMD,
    "command": CMD,
}
# What types a new line and a tab on every layout.
CONTROL = {"\n": ((0, 0x28),), "\r": ((0, 0x28),), "\t": ((0, 0x2B),)}


class Settings(NamedTuple):
    """What the options of a command line say."""

    layout: str
    size: tuple[int, int]
    wait: float
    shot: str | None


def strokes(ch: str, table: dict[str, tuple[tuple[int, int], ...]]) -> tuple[tuple[int, int], ...]:
    """The strokes that type ``ch`` on a layout; nothing when the layout has not the character."""
    return CONTROL.get(ch) or table.get(ch, ())


def whole(token: str, here: str, what: str) -> int:
    try:
        return int(token)
    except ValueError:
        raise HilError(f"{here}: {what} is not a whole number") from None


def seconds(token: str, here: str, what: str) -> float:
    try:
        value = float(token)
        if not math.isfinite(value) or value < 0:
            raise ValueError
    except ValueError:
        raise HilError(f"{here}: {what} is not a number of seconds") from None
    return value


def usage(name: str, table: dict[str, tuple[tuple[int, int], ...]]) -> int | None:
    """A named key, or the key that types the character on this layout; None if it is none.

    A key is a key: the modifiers of its character are not added, so ``cmd+1`` is the key
    under 1 even where, as on fr, 1 is typed with shift.
    """
    if name.lower() in KEYS:
        return KEYS[name.lower()]
    if len(name) == 1:
        found = strokes(name.lower(), table) or strokes(name, table)
        if len(found) == 1:
            return found[0][1]
    return None


def parse(
    tokens: Sequence[str],
    read_stdin: Callable[[], str] = lambda: "",
    defaults: dict[str, str | None] | None = None,
) -> tuple[list[Action], int, Settings]:
    """The actions of a command line, the characters they type and the options.

    An option goes anywhere an action goes. A refusal names the action by its rank and the
    fault by its place: never the text, never the key.
    """
    options: dict[str, str] = {
        name: value for name, value in (defaults or {}).items() if value is not None
    }
    groups: list[tuple[int, str, list[str]]] = []
    todo = list(tokens)
    while todo:
        token = todo.pop(0)
        if token.startswith("--") and token != "--":  # an option between two actions
            name, equals, value = token.partition("=")
            if name not in OPTIONS:
                raise HilError(f"not an option of hil hid: {token}")
            if not equals:
                if not todo:
                    raise HilError(f"{name} needs a value")
                value = todo.pop(0)
            options[name] = value
            continue
        if token not in ARGUMENTS:
            raise HilError(f"action {len(groups) + 1}: not an action (see hil hid --help)")
        count = len(ARGUMENTS[token].split())
        if len(todo) < count:
            raise HilError(f"action {len(groups) + 1} ({token}): needs {ARGUMENTS[token]}")
        groups.append((len(groups) + 1, token, todo[:count]))
        del todo[:count]

    layout = options.get("--layout", "fr")
    if layout not in LAYOUTS:
        raise HilError(f"--layout {layout!r}: one of {', '.join(LAYOUTS)}")
    size_text = options.get("--size", f"{DEFAULT_SIZE[0]}x{DEFAULT_SIZE[1]}")
    try:
        width, height = (int(part) for part in size_text.split("x"))
        if width < 1 or height < 1:
            raise ValueError
    except ValueError:
        raise HilError(f"--size {size_text!r}: widthxheight, as 1920x1080") from None
    settings = Settings(
        layout,
        (width, height),
        seconds(options.get("--wait", "1"), "--wait", "its value"),
        options.get("--shot"),
    )

    table = LAYOUTS[layout]
    actions: list[Action] = []
    typed = 0
    for rank, name, args in groups:
        here = f"action {rank} ({name})"
        if name in ("move", "click", "right-click", "double-click"):
            x, y = (whole(token, here, what) for token, what in zip(args, ("X", "Y"), strict=True))
            do = {
                "move": move,
                "click": click,
                "right-click": right_click,
                "double-click": double_click,
            }[name]
            actions.append(partial(do, x=x, y=y))
        elif name == "drag":
            x1, y1, x2, y2 = (
                whole(token, here, what)
                for token, what in zip(args, ("X1", "Y1", "X2", "Y2"), strict=True)
            )
            actions.append(partial(drag, x1=x1, y1=y1, x2=x2, y2=y2))
        elif name == "scroll":
            actions.append(partial(scroll, n=whole(args[0], here, "N")))
        elif name == "scroll-at":
            x, y = (
                whole(token, here, what) for token, what in zip(args[:2], ("X", "Y"), strict=True)
            )
            actions.append(partial(scroll_at, x=x, y=y, n=whole(args[2], here, "N")))
        elif name == "sleep":
            actions.append(partial(pause, sec=seconds(args[0], here, "SEC")))
        elif name == "key":
            parts = args[0].split("+")
            mods = 0
            for part in parts[:-1]:
                if part.lower() not in MODIFIERS:
                    raise HilError(f"{here}: a name before the last is not a modifier")
                mods |= MODIFIERS[part.lower()]
            key = usage(parts[-1], table)
            if key is None:
                raise HilError(f"{here}: the last name of the combo is not a key of this layout")
            actions.append(partial(combo, mods=mods, usage=key))
        else:  # type
            text = unicodedata.normalize("NFC", read_stdin() if args[0] == "-" else args[0])
            for position, ch in enumerate(text, 1):
                if not strokes(ch, table):
                    raise HilError(f"{here}: character {position} is not on the {layout} layout")
            typed += len(text)
            actions.append(partial(type_text, text=text, layout=layout))
    return actions, typed, settings


# Runs on the PiKVM: python3 -u -c <source> <dev> [/proc]. The frames come on stdin, one per
# line: DELAY_MS HEX_OF_THE_FRAME. Kept to Python 3.8 and to what the PiKVM has.
REMOTE_SENDER = r'''
import os
import signal
import sys
import termios
import time

dev = sys.argv[1]
proc = sys.argv[2] if len(sys.argv) > 2 else "/proc"
# Never two frames closer than this: the kernel reads 1024 bytes every 16 ms.
MIN_GAP = 0.008


class Stop(Exception):
    """A signal arrived: let go and leave."""


def on_signal(signum, frame):
    raise Stop()


def holders():
    """The other processes that have the device open: a capture, whose settings are kept."""
    found = set()
    try:
        pids = os.listdir(proc)
    except OSError:
        return []  # no /proc here: nobody known to hold it
    for pid in pids:
        if not pid.isdigit() or pid == str(os.getpid()):
            continue
        try:
            fds = os.listdir("%s/%s/fd" % (proc, pid))
        except OSError:
            continue
        for fd in fds:
            try:
                if os.readlink("%s/%s/fd/%s" % (proc, pid, fd)) == dev:
                    found.add(pid)
            except OSError:
                pass
    return sorted(found)


def frame(kind, payload):
    body = kind + payload.hex().encode("ascii")
    return b"\x02" + body + ("%02x" % (sum(body) % 256)).encode("ascii") + b"\x03"


def raw(fd):
    """115200 8N1, nothing translated, no flow control, no carrier to wait for."""
    attrs = termios.tcgetattr(fd)
    attrs[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
                  | termios.INLCR | termios.IGNCR | termios.ICRNL | termios.IXON)
    attrs[1] &= ~termios.OPOST
    attrs[2] &= ~(termios.CSIZE | termios.PARENB | termios.CRTSCTS)
    attrs[2] |= termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def write(data):
    while data:
        data = data[os.write(fd, data):]


for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(sig, on_signal)

try:
    fd = os.open(dev, os.O_WRONLY | os.O_NOCTTY)
except OSError as exc:
    os.write(1, ("BUSY " + str(exc.strerror or exc) + "\n").encode("ascii", "replace"))
    sys.exit(3)
if not holders():
    raw(fd)

# The last report written of each kind, while it holds a key or a button.
held = {"K": None, "M": None}
count = 0
due = time.monotonic()
last = due
status = None

try:
    for number, line in enumerate(sys.stdin.buffer, 1):
        line = line.decode("ascii", "replace").strip()
        if not line:
            continue
        try:
            delay, data = line.split(" ")
            delay = int(delay)
            data = bytes.fromhex(data)
            kind, payload, end = data[:2], data[2:-3], data[-1:]
            size = 16 if kind == b"\x02K" else 12 if kind == b"\x02M" else 0
            if delay < 0 or not size or len(data) != size + 5 or end != b"\x03":
                raise ValueError
        except ValueError:
            status = "line %d is not DELAY_MS HEX_OF_A_FRAME" % number
            break
        # A monotonic schedule: never before its time, never less than MIN_GAP after the frame
        # before, whatever the clock did meanwhile.
        due = max(due + delay / 1000.0, last + MIN_GAP)
        time.sleep(max(0.0, due - time.monotonic()))
        write(data)
        last = time.monotonic()
        count += 1
        payload = bytes.fromhex(payload.decode("ascii"))
        if kind == b"\x02M":
            held["M"] = payload if payload[0] & 7 else None
        else:
            held["K"] = payload if any(payload) else None
except Stop:
    status = "signal"
finally:
    try:
        if held["M"]:
            write(frame(b"M", b"\x00" + held["M"][1:]))  # the buttons up, the pointer stays
        if held["K"]:
            write(frame(b"K", bytes(8)))
        os.close(fd)
    except OSError:
        pass

if status is None:
    os.write(1, ("DONE %d\n" % count).encode("ascii"))
else:
    os.write(1, ("ERR " + status + "\n").encode("ascii"))
    sys.exit(1)
'''


def pump(stream: IO[bytes], out: queue.Queue[bytes | None]) -> None:
    """What the PiKVM says, line by line, to a queue; None at the end."""
    for raw in stream:
        out.put(raw)
    out.put(None)


def send(cfg: dict[str, str], lines: Sequence[str], total_ms: int) -> int:
    """Give the frames to the sender on the PiKVM; how many it wrote, once it says DONE."""
    dev = cfg.get("PIKVM_SERIAL_DEV", "/dev/ttyUSB0")
    command = f"python3 -u -c {shlex.quote(REMOTE_SENDER)} {shlex.quote(dev)}"
    proc = subprocess.Popen(
        ssh.pikvm_args(cfg) + [command],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    assert proc.stdin is not None and proc.stdout is not None
    said: queue.Queue[bytes | None] = queue.Queue()
    threading.Thread(target=pump, args=(proc.stdout, said), daemon=True).start()
    # The PiKVM may be gone: ssh then no longer reads this pipe, and the reason is on stdout.
    with suppress(OSError):
        proc.stdin.write("".join(line + "\n" for line in lines).encode("ascii"))
        proc.stdin.flush()
    with suppress(OSError):
        proc.stdin.close()
    try:
        heard: list[str] = []
        deadline = time.monotonic() + total_ms / 1000 + GRACE_S
        while True:
            try:
                raw = said.get(timeout=0.2)
            except queue.Empty:
                if time.monotonic() > deadline:
                    waited = total_ms / 1000 + GRACE_S
                    raise HilError(
                        f"the sender on the PiKVM said nothing for {waited:.0f} s"
                    ) from None
                continue
            if raw is None:
                break
            text = raw.decode("utf-8", "replace").strip()
            heard.append(text)
            if text.partition(" ")[0] in ("DONE", "ERR", "BUSY"):
                break
    finally:
        if proc.poll() is None:
            proc.terminate()  # SIGHUP there: it lets go, and the kernel does after 1 s anyway
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    tail = " | ".join(heard[-3:]) or "nothing"
    if not heard or not heard[-1].startswith("DONE"):
        raise HilError(f"the sender on the PiKVM did not say DONE: {tail}")
    try:
        count = int(heard[-1].split()[1])
    except (IndexError, ValueError):
        raise HilError(f"the sender on the PiKVM said {heard[-1]!r}") from None
    if count != len(lines):
        raise HilError(f"the sender on the PiKVM wrote {count} frames of {len(lines)}: {tail}")
    return count


def cmd_hid(args: argparse.Namespace) -> int:
    defaults = {
        "--layout": args.layout,
        "--size": args.size,
        "--wait": args.wait,
        "--shot": args.shot,
    }
    actions, typed, settings = parse(args.actions, sys.stdin.read, defaults)
    frames = schedule(actions, settings.size)
    cfg = load_config()
    if frames:
        send(cfg, wire(frames), frames[-1][0])
        log_event("hid", frames=len(frames), typed=typed)
    print(f"[hil-hid] {len(frames)} frames" + (f", {typed} characters typed" if typed else ""))
    if settings.shot:
        time.sleep(settings.wait)
        screen.capture(cfg, Path(settings.shot))
    return 0


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser(
        "hid",
        help="a keyboard and a mouse for the DUT, typed over its serial line (dtvhidserial=1)",
        description="A keyboard and a mouse for the DUT, typed over its serial line.",
        epilog=HELP,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        usage="%(prog)s [--layout {fr,us}] [--size WxH] [--shot FILE.jpg] [--wait SEC] "
        "ACTION [ACTION ...]",
    )
    p.add_argument(
        "actions", nargs=argparse.REMAINDER, metavar="ACTION", help="an action, its arguments"
    )
    p.add_argument(
        "--layout",
        default="fr",
        metavar="{us,fr}",
        help="what the DUT's keyboard types: fr (macOS's own French) or us (default fr)",
    )
    p.add_argument(
        "--size", default=f"{DEFAULT_SIZE[0]}x{DEFAULT_SIZE[1]}", metavar="WxH", help="pixels"
    )
    p.add_argument(
        "--shot", default=None, metavar="FILE.jpg", help="a picture of the screen afterwards"
    )
    p.add_argument(
        "--wait",
        default="1",
        metavar="SEC",
        help="seconds after the last action before the picture (default 1)",
    )
    p.set_defaults(func=cmd_hid)
