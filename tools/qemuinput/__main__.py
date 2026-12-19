"""``python -m tools.qemuinput``: click, move, type and press keys in a QEMU guest over QMP.

    python -m tools.qemuinput --sock PATH click X Y [--button left|right] [--fb 1280x800]
    python -m tools.qemuinput --sock PATH move X Y [--fb 1280x800]
    python -m tools.qemuinput --sock PATH key COMBO [COMBO ...]
    python -m tools.qemuinput --sock PATH type TEXT [--delay-ms 120]

The socket is the QMP monitor that ``python -m tools.qemuboot ... --qmp`` opens
(``<work>/<NAME>.qmp.sock`` by default, and always with ``--input``, the option that
attaches the ``usb-kbd`` and ``usb-tablet`` these commands drive). The conversation
is the one QMP defines: read the greeting, ``qmp_capabilities``, then one
``input-send-event`` per step, every reply checked for ``return`` or ``error``.

``click`` moves the absolute pointer to framebuffer pixel (X, Y), presses the button,
pauses (``--hold-ms``, 80 ms) and releases it; ``move`` does the absolute move alone.
The pointer is QEMU's ``usb-tablet``, whose axes run 0..32767 across the frame named by
``--fb`` (default 1280x800, the guest's frame): pixel 0 maps to 0 and pixel
``WIDTH - 1`` to 32767, so a coordinate is scaled by ``WIDTH - 1`` (not ``WIDTH``) and
rounded to the nearest integer, halves to even (Python's ``round``); a coordinate
outside the frame is clamped to its edge.

``key`` presses and releases one combination per argument, such as ``meta_l-spc``,
``ret`` or ``esc``, the keys of a combination separated by ``-``: every name but the
last must be a modifier (``shift``, ``ctrl``, ``alt``, ``meta_l``, ...), which is held
while the last key is pressed and released in the reverse order. The human-monitor
spellings ``cmd`` (``meta_l``), ``space`` (``spc``) and ``enter`` (``ret``) are
accepted too.

``type`` types ASCII text, one key press per character, pausing ``--delay-ms`` (120 ms:
one vCPU under TCG is slow) between characters: ``a``-``z``, ``A``-``Z`` as shift plus
the letter, ``0``-``9``, space, and ``. - / _``. Any other character is refused rather
than guessed at.

``--dry-run`` prints the QMP JSON of the steps (one object per line, the handshake
aside) and opens no socket.

Exit status: 0 when the guest took every event, 1 when the socket is absent, the
greeting is not QMP, or QEMU answers an error (the message says which), 2 on a usage
error.
"""

from __future__ import annotations

import argparse
import json
import socket
import sys
import time
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

# The absolute pointer axes of QEMU run 0..32767 across the whole device.
ABS_MAX = 32767
# The geometry of the guest's simple-framebuffer unless --fb says otherwise.
DEFAULT_FB = (1280, 800)
# How long the button stays down, and how long the guest gets between characters.
DEFAULT_HOLD_MS = 80
DEFAULT_DELAY_MS = 120
# QEMU answers a QMP command at once; a boot that is wedged gives up after this.
SOCKET_TIMEOUT = 10.0

LETTERS = "abcdefghijklmnopqrstuvwxyz"
DIGITS = "0123456789"
# The QKeyCode names of qapi/ui.json this tool may send, without the rarely used
# national-layout keys. The letters and the digits of the number row are their own names.
NAMED_QCODES = (
    "shift",
    "shift_r",
    "alt",
    "alt_r",
    "ctrl",
    "ctrl_r",
    "menu",
    "esc",
    "minus",
    "equal",
    "backspace",
    "tab",
    "bracket_left",
    "bracket_right",
    "ret",
    "semicolon",
    "apostrophe",
    "grave_accent",
    "backslash",
    "comma",
    "dot",
    "slash",
    "asterisk",
    "spc",
    "caps_lock",
    "num_lock",
    "scroll_lock",
    "sysrq",
    "meta_l",
    "meta_r",
    "compose",
    "power",
    "print",
    "kp_divide",
    "kp_multiply",
    "kp_subtract",
    "kp_add",
    "kp_enter",
    "kp_decimal",
    *(f"f{n}" for n in range(1, 13)),
    *(f"kp_{n}" for n in range(10)),
)
QCODES = frozenset((*LETTERS, *DIGITS, *NAMED_QCODES))
# The human-monitor spellings of the three keys a script is most likely to name.
ALIASES = {"cmd": "meta_l", "space": "spc", "enter": "ret"}
# The characters of a typed text that are not a letter or a digit, as key names.
TYPED_KEYS = {
    " ": ("spc",),
    ".": ("dot",),
    "-": ("minus",),
    "/": ("slash",),
    "_": ("shift", "minus"),
}


class InputError(RuntimeError):
    """A command the tool cannot send, or a QMP conversation that failed."""


@dataclass(frozen=True)
class Step:
    """One QMP command and the pause the guest gets after it."""

    message: dict[str, Any]
    pause: float = 0.0


def absolute_value(pixel: int, extent: int, maximum: int = ABS_MAX) -> int:
    """The absolute axis value of ``pixel`` along a framebuffer axis of ``extent`` pixels.

    Pixel 0 is the low end and pixel ``extent - 1`` the high end, so the value is
    ``round(pixel * maximum / (extent - 1))``; a pixel outside the frame is clamped to
    its nearest edge. Python's ``round`` breaks a half to the even integer, which is as
    good as the other rule here: one pixel is about 26 units of 32767.
    """
    if extent < 2:
        raise InputError(f"a frame {extent} pixels across has no pixel to point at")
    return round(min(max(pixel, 0), extent - 1) * maximum / (extent - 1))


def move_message(x: int, y: int, fb: tuple[int, int]) -> dict[str, Any]:
    """The ``input-send-event`` of an absolute pointer move to pixel (``x``, ``y``)."""
    width, height = fb
    return _send(
        [
            {"type": "abs", "data": {"axis": "x", "value": absolute_value(x, width)}},
            {"type": "abs", "data": {"axis": "y", "value": absolute_value(y, height)}},
        ]
    )


def button_message(button: str, *, down: bool) -> dict[str, Any]:
    """The ``input-send-event`` of a button press (``down``) or release."""
    return _send([{"type": "btn", "data": {"button": button, "down": down}}])


def key_message(combo: Sequence[str]) -> dict[str, Any]:
    """The ``input-send-event`` of one key combination, pressed and released.

    The keys go down in the order given and up in the reverse one, so a modifier is
    held while the last key of the combination is pressed and released after it.
    """
    codes = [qcode(name) for name in combo]
    if not codes:
        raise InputError("empty key combination")
    events = [_key_event(code, down=True) for code in codes]
    events += [_key_event(code, down=False) for code in reversed(codes)]
    return _send(events)


def qcode(name: str) -> str:
    """The QKeyCode of a key name, through the human-monitor aliases."""
    code = ALIASES.get(name, name)
    if code not in QCODES:
        raise InputError(f"unknown key {name!r}: not a QKeyCode this tool sends (see --help)")
    return code


def _key_event(code: str, *, down: bool) -> dict[str, Any]:
    """One ``key`` event of ``input-send-event``, by qcode."""
    return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}


def _send(events: list[dict[str, Any]]) -> dict[str, Any]:
    """An ``input-send-event`` QMP command carrying ``events``, in order."""
    return {"execute": "input-send-event", "arguments": {"events": events}}


def keys_for_character(char: str) -> tuple[str, ...]:
    """The keys that type one ASCII character: the key, and shift when it needs it."""
    if char in TYPED_KEYS:
        return TYPED_KEYS[char]
    if char.isascii() and char.islower():
        return (char,)
    if char.isascii() and char.isupper():
        return ("shift", char.lower())
    if char.isascii() and char.isdigit():
        return (char,)
    raise InputError(
        f"cannot type {char!r}: this tool types ASCII letters, digits, space and . - / _"
    )


def click_steps(x: int, y: int, *, fb: tuple[int, int], button: str, hold: float) -> list[Step]:
    """Move to (``x``, ``y``), press ``button``, wait ``hold`` seconds, release it."""
    return [
        Step(move_message(x, y, fb)),
        Step(button_message(button, down=True), hold),
        Step(button_message(button, down=False)),
    ]


def move_steps(x: int, y: int, *, fb: tuple[int, int]) -> list[Step]:
    """The absolute move alone."""
    return [Step(move_message(x, y, fb))]


def key_steps(combos: Sequence[Sequence[str]]) -> list[Step]:
    """One press-and-release step per combination."""
    return [Step(key_message(combo)) for combo in combos]


def type_steps(text: str, *, delay: float) -> list[Step]:
    """One key press per character, each followed by ``delay`` seconds but the last."""
    messages = [key_message(keys_for_character(char)) for char in text]
    return [
        Step(message, delay if index < len(messages) - 1 else 0.0)
        for index, message in enumerate(messages)
    ]


class Qmp:
    """A QMP conversation over a connected unix socket.

    Every reply is a JSON object on its own line. An object with ``event`` is an
    asynchronous event (``RESET``, ``SHUTDOWN``, ...) and is skipped; a reply carries
    ``return`` or ``error``, and an ``error`` raises :class:`InputError`.
    """

    def __init__(self, sock: socket.socket) -> None:
        self._sock = sock
        self._pending = b""

    def _object(self) -> dict[str, Any]:
        while b"\n" not in self._pending:
            try:
                chunk = self._sock.recv(65536)
            except OSError as exc:
                raise InputError(f"reading the QMP socket failed: {exc}") from None
            if not chunk:
                raise InputError("QEMU closed the QMP socket")
            self._pending += chunk
        line, _, self._pending = self._pending.partition(b"\n")
        return json.loads(line)

    def _reply(self) -> dict[str, Any]:
        while True:
            report = self._object()
            if "event" not in report:
                return report

    def handshake(self) -> None:
        """Read the greeting and enable the commands of QMP."""
        greeting = self._reply()
        if "QMP" not in greeting:
            raise InputError(f"not a QMP greeting: {json.dumps(greeting)}")
        self.command({"execute": "qmp_capabilities"})

    def command(self, message: dict[str, Any]) -> None:
        """Send one command and check the reply."""
        name = message.get("execute", "?")
        self._sock.sendall(json.dumps(message).encode() + b"\n")
        reply = self._reply()
        if "error" in reply:
            error = reply["error"]
            raise InputError(
                f"QEMU refused {name}: {error.get('class', 'error')}: "
                f"{error.get('desc', 'no description')}"
            )
        if "return" not in reply:
            raise InputError(f"QEMU answered {name} with neither return nor error")

    def close(self) -> None:
        self._sock.close()


def connect(path: Path) -> Qmp:
    """A QMP conversation on the unix socket ``path``, its greeting still unread."""
    if not path.exists():
        raise InputError(
            f"no QMP socket at {path}: boot with tools.qemuboot --input (or --qmp PATH)"
        )
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(SOCKET_TIMEOUT)
    try:
        sock.connect(str(path))
    except OSError as exc:
        sock.close()
        raise InputError(f"cannot connect to the QMP socket {path}: {exc}") from None
    return Qmp(sock)


def _fb(text: str) -> tuple[int, int]:
    """``--fb WIDTHxHEIGHT``: the geometry of the guest's framebuffer."""
    head, sep, tail = text.partition("x")
    if not sep:
        raise argparse.ArgumentTypeError(f"bad --fb {text!r}: expected WIDTHxHEIGHT")
    try:
        width, height = int(head), int(tail)
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"bad --fb {text!r}: {head!r} or {tail!r} is not a number"
        ) from None
    if width < 2 or height < 2:
        raise argparse.ArgumentTypeError(f"bad --fb {text!r}: both sides must be at least 2")
    return width, height


def _fb_options() -> argparse.ArgumentParser:
    """The ``--fb`` option shared by the commands that place the pointer."""
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "--fb",
        type=_fb,
        default=DEFAULT_FB,
        metavar="WIDTHxHEIGHT",
        help="geometry of the guest's framebuffer, which the pointer is scaled to"
        " (default: %(default)s)",
    )
    return parser


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="tools.qemuinput",
        description="Click, move, type and press keys in a QEMU guest over its QMP monitor.",
        epilog="The socket is <work>/<NAME>.qmp.sock of a `tools.qemuboot --input` boot.",
    )
    parser.add_argument(
        "--sock",
        type=Path,
        metavar="PATH",
        help="unix socket of the guest's QMP monitor; required unless --dry-run",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="print the QMP JSON of the steps (one object per line) and open no socket",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    click = sub.add_parser(
        "click", parents=[_fb_options()], help="move the absolute pointer to (X, Y) and click"
    )
    click.add_argument("x", type=int, help="framebuffer column, 0 at the left edge")
    click.add_argument("y", type=int, help="framebuffer row, 0 at the top edge")
    click.add_argument(
        "--button",
        choices=("left", "right"),
        default="left",
        help="button to press (default: %(default)s)",
    )
    click.add_argument(
        "--hold-ms",
        type=int,
        default=DEFAULT_HOLD_MS,
        metavar="MS",
        help="how long the button stays down (default: %(default)s)",
    )

    move = sub.add_parser("move", parents=[_fb_options()], help="move the absolute pointer")
    move.add_argument("x", type=int, help="framebuffer column, 0 at the left edge")
    move.add_argument("y", type=int, help="framebuffer row, 0 at the top edge")

    key = sub.add_parser("key", help="press and release key combinations")
    key.add_argument(
        "combos",
        nargs="+",
        metavar="COMBO",
        help="keys of one combination joined by '-', modifiers first: meta_l-spc, ret,"
        " shift-tab; cmd, space and enter are aliases of meta_l, spc and ret",
    )

    typed = sub.add_parser("type", help="type ASCII text, one key press per character")
    typed.add_argument("text", help="the text to type")
    typed.add_argument(
        "--delay-ms",
        type=int,
        default=DEFAULT_DELAY_MS,
        metavar="MS",
        help="pause between characters (default: %(default)s; one vCPU under TCG is slow)",
    )
    return parser


def run(args: argparse.Namespace) -> int:
    """Build the steps of ``args.command`` and either print or send them."""
    if args.command == "click":
        steps = click_steps(
            args.x, args.y, fb=args.fb, button=args.button, hold=args.hold_ms / 1000
        )
    elif args.command == "move":
        steps = move_steps(args.x, args.y, fb=args.fb)
    elif args.command == "key":
        steps = key_steps([combo.split("-") for combo in args.combos])
    else:
        steps = type_steps(args.text, delay=args.delay_ms / 1000)
    if args.dry_run:
        for step in steps:
            print(json.dumps(step.message), flush=True)
        return 0
    assert args.sock is not None
    qmp = connect(args.sock)
    try:
        qmp.handshake()
        for step in steps:
            qmp.command(step.message)
            if step.pause:
                time.sleep(step.pause)
    finally:
        qmp.close()
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.sock is None and not args.dry_run:
        parser.error("--sock PATH is required unless --dry-run is given")
    try:
        return run(args)
    except InputError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
