"""hil-hid offline: the frames, the plans, the layouts, the refusals, and what is kept nowhere.

The SSH transport is a fake. The sender runs for real, by this python3, on a pseudo-terminal
of the Mac (where /proc does not exist): nothing here reaches the bench.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import ast
import io
import json
import os
import pty
import re
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import termios
import time
import types
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import pytest

from hil_tools.hilkit import hid, keylayouts
from hil_tools.hilkit.config import HilError

SHIFT, ALT, CMD, CTRL = 0x02, 0x04, 0x08, 0x01


# The reports as the test writes them, apart from hid.py.


def K(mods: int = 0, *keys: int) -> bytes:
    return bytes([mods, 0, *keys, *([0] * (6 - len(keys)))])


def M(buttons: int = 0, x: int = 0, y: int = 0, wheel: int = 0) -> bytes:
    return bytes([buttons, x & 0xFF, x >> 8, y & 0xFF, y >> 8, wheel & 0xFF])


def decode(data: bytes) -> tuple[bytes, bytes]:
    """A frame read the way the kernel does: delimiters, checksum, kind and payload."""
    assert data[0] == 0x02 and data[-1] == 0x03
    body, check = data[1:-3], data[-3:-1]
    assert check == f"{sum(body) % 256:02x}".encode()
    return body[:1], bytes.fromhex(body[1:].decode())


Report = tuple[bytes, bytes]  # kind, payload
Port = tuple[int, int, str, Path]  # the master, the slave, its name, an empty folder
Port = tuple[int, int, str, Path]  # master, slave, the slave's name, a folder


def plan(*tokens: str) -> list[tuple[int, bytes]]:
    """The frames of a command line with their times in ms."""
    actions, _, settings = hid.parse(list(tokens))
    return hid.schedule(actions, settings.size)


def frames_of(*tokens: str) -> list[tuple[int, Report]]:
    return [(at, decode(data)) for at, data in plan(*tokens)]


def X(pixel: int) -> int:
    return hid.axis(pixel, 1920)


def Y(pixel: int) -> int:
    return hid.axis(pixel, 1080)


# The frames, byte for byte, as the contract writes them.


@pytest.mark.parametrize(
    ("kind", "payload", "wire"),
    [
        (b"K", K(), b"\x02K00000000000000004b\x03"),
        (b"K", K(0, 0x04), b"\x02K00000400000000004f\x03"),
        (b"K", K(0, 0x14), b"\x02K000014000000000050\x03"),
        (b"K", K(CMD, 0x2C), b"\x02K08002c000000000088\x03"),
        (b"K", K(CTRL | SHIFT | ALT | CMD, 0x1A, 0x04), b"\x02K0f001a0400000000b7\x03"),
        (b"M", M(), b"\x02M0000000000008d\x03"),
        (b"M", M(0, 0, 0, 1), b"\x02M0000000000018e\x03"),
        (b"M", M(1, 16392, 16399), b"\x02M0108400f4000d4\x03"),
        (b"M", M(0, 32758, 32752, -1), b"\x02M00f67ff07fffe5\x03"),
    ],
)
def test_a_frame_byte_for_byte(kind: bytes, payload: bytes, wire: bytes) -> None:
    """Written by hand: 0x02, the kind, the payload in lower-case hex, the sum of the ASCII
    codes from the kind to the last digit, 0x03."""
    assert hid.frame(kind, payload) == wire
    assert len(wire) == (21 if kind == b"K" else 17)


def test_the_reports_are_a_boot_keyboards() -> None:
    assert hid.key_report(CMD, 0x21) == bytes([CMD, 0, 0x21, 0, 0, 0, 0, 0])
    assert hid.key_report(0, *range(1, 9)) == bytes([0, 0, 1, 2, 3, 4, 5, 6])  # six at most
    assert hid.pointer_report(0, 0x1234, 0x5678, -128) == bytes([0, 0x34, 0x12, 0x78, 0x56, 0x80])


# The coordinates.


def test_a_pixel_is_the_centre_of_itself_on_the_axis() -> None:
    assert (hid.axis(0, 1920), hid.axis(1919, 1920)) == (9, 32758)  # the corners
    assert (hid.axis(0, 1080), hid.axis(1079, 1080)) == (15, 32752)
    assert (X(960), Y(540)) == (16392, 16399)  # the centre


def test_a_pixel_outside_the_picture_is_its_nearest_one() -> None:
    assert hid.axis(-5, 1920) == hid.axis(0, 1920)
    assert hid.axis(5000, 1080) == hid.axis(1079, 1080)
    assert frames_of("move", "-5", "5000") == [(0, (b"M", M(0, 9, 32752)))]


def test_another_picture_maps_its_own_pixels() -> None:
    assert hid.axis(0, 1280) == 13 and hid.axis(0, 720) == 23
    assert frames_of("move", "0", "0", "--size", "1280x720") == [(0, (b"M", M(0, 13, 23)))]


# Each action: its frames and their times.


def test_move_is_one_frame() -> None:
    assert frames_of("move", "0", "0") == [(0, (b"M", M(0, 9, 15)))]
    assert frames_of("move", "1919", "1079") == [(0, (b"M", M(0, 32758, 32752)))]


def test_click_moves_waits_60_presses_60_and_releases() -> None:
    spot = M(0, X(960), Y(540))
    assert frames_of("click", "960", "540") == [
        (0, (b"M", spot)),
        (60, (b"M", M(1, X(960), Y(540)))),
        (120, (b"M", spot)),
    ]


def test_right_click_is_the_other_button() -> None:
    assert [payload for _, (_, payload) in frames_of("right-click", "1", "1")][1][0] == 2


def test_double_click_is_two_clicks_40_ms_apart() -> None:
    down, up = M(1, X(1), Y(1)), M(0, X(1), Y(1))
    assert frames_of("double-click", "1", "1") == [
        (0, (b"M", up)),
        (60, (b"M", down)),
        (120, (b"M", up)),
        (160, (b"M", down)),
        (220, (b"M", up)),
    ]


def test_drag_holds_the_button_through_20_steps_in_400_ms() -> None:
    frames = frames_of("drag", "0", "0", "1919", "1079")
    assert [at for at, _ in frames] == [0, 60, *(80 + 20 * step for step in range(20)), 484]
    assert frames[:2] == [(0, (b"M", M(0, 9, 15))), (60, (b"M", M(1, 9, 15)))]
    steps = frames[2:-1]
    assert all(payload[0] == 1 for _, (_, payload) in steps)  # the button down all along
    assert steps[-1] == (460, (b"M", M(1, 32758, 32752)))  # arrived before it lets go
    xs = [payload[1] | (payload[2] << 8) for _, (_, payload) in steps]
    assert xs == sorted(xs) and len(set(xs)) == 20
    assert frames[-1] == (484, (b"M", M(0, 32758, 32752)))


def test_scroll_is_one_frame_a_notch_where_the_pointer_is() -> None:
    centre = (X(960), Y(540))
    assert frames_of("scroll", "3") == [
        (0, (b"M", M(0, *centre, 1))),
        (hid.NOTCH_MS, (b"M", M(0, *centre, 1))),
        (2 * hid.NOTCH_MS, (b"M", M(0, *centre, 1))),
    ]
    assert frames_of("scroll", "-2") == [
        (0, (b"M", M(0, *centre, -1))),
        (hid.NOTCH_MS, (b"M", M(0, *centre, -1))),
    ]
    # Where the command moved it before: 8 ms after the move at least.
    assert frames_of("move", "5", "6", "scroll", "1") == [
        (0, (b"M", M(0, X(5), Y(6)))),
        (8, (b"M", M(0, X(5), Y(6), 1))),
    ]


def test_scroll_at_moves_first() -> None:
    assert frames_of("scroll-at", "10", "20", "1") == [
        (0, (b"M", M(0, X(10), Y(20)))),
        (60, (b"M", M(0, X(10), Y(20), 1))),
    ]


def test_a_key_is_down_24_ms() -> None:
    assert frames_of("key", "return") == [(0, (b"K", K(0, 0x28))), (24, (b"K", K()))]


def test_a_combo_presses_the_modifiers_one_by_one_and_lets_them_go_the_other_way() -> None:
    assert frames_of("key", "cmd+space") == [
        (0, (b"K", K(CMD))),
        (16, (b"K", K(CMD, 0x2C))),
        (40, (b"K", K(CMD))),
        (56, (b"K", K())),
    ]
    assert frames_of("key", "ctrl+cmd+q") == [
        (0, (b"K", K(CTRL))),
        (16, (b"K", K(CTRL | CMD))),
        (32, (b"K", K(CTRL | CMD, 0x04))),
        (56, (b"K", K(CTRL | CMD))),
        (72, (b"K", K(CTRL))),
        (88, (b"K", K())),
    ]


def test_the_key_of_a_combo_is_the_key_that_types_the_character_on_the_layout() -> None:
    """On fr a is where q is on US, and 1 is the unshifted key: cmd+1 is not shifted."""

    def with_cmd(usage: int) -> list[tuple[int, Report]]:
        return [
            (0, (b"K", K(CMD))),
            (16, (b"K", K(CMD, usage))),
            (40, (b"K", K(CMD))),
            (56, (b"K", K())),
        ]

    assert frames_of("key", "cmd+a") == with_cmd(0x14)
    assert frames_of("key", "a", "--layout", "us") == [(0, (b"K", K(0, 0x04))), (24, (b"K", K()))]
    assert frames_of("key", "cmd+1") == with_cmd(0x1E)
    assert frames_of("key", "cmd+shift+4")[2] == (32, (b"K", K(SHIFT | CMD, 0x21)))
    for name, usage in (("f5", 0x3E), ("up", 0x52), ("esc", 0x29), ("tab", 0x2B), ("space", 0x2C)):
        assert frames_of("key", name) == [(0, (b"K", K(0, usage))), (24, (b"K", K()))]


def test_type_is_a_stroke_a_character() -> None:
    assert frames_of("type", "aA") == [
        (0, (b"K", K(0, 0x14))),
        (24, (b"K", K())),
        (40, (b"K", K(SHIFT, 0x14))),
        (64, (b"K", K())),
    ]


def test_a_dead_key_is_a_stroke_and_what_completes_it_another() -> None:
    assert frames_of("type", "^") == [
        (0, (b"K", K(0, 0x2F))),
        (24, (b"K", K())),
        (40, (b"K", K(0, 0x2C))),
        (64, (b"K", K())),
    ]


def test_two_characters_on_one_key_have_a_release_between_them() -> None:
    assert frames_of("type", "aa") == [
        (0, (b"K", K(0, 0x14))),
        (24, (b"K", K())),
        (40, (b"K", K(0, 0x14))),
        (64, (b"K", K())),
    ]
    assert frames_of("type", "é", "--layout", "us") == [  # option+e, then e: one key twice
        (0, (b"K", K(ALT, 0x08))),
        (24, (b"K", K())),
        (40, (b"K", K(0, 0x08))),
        (64, (b"K", K())),
    ]


def test_a_new_line_and_a_tab_are_typed_on_any_layout() -> None:
    assert frames_of("type", "a\n\t", "--layout", "us") == [
        (0, (b"K", K(0, 0x04))),
        (24, (b"K", K())),
        (40, (b"K", K(0, 0x28))),
        (64, (b"K", K())),
        (80, (b"K", K(0, 0x2B))),
        (104, (b"K", K())),
    ]


def test_a_decomposed_character_is_typed_like_its_composed_one() -> None:
    assert frames_of("type", "e\u0301", "--layout", "us") == frames_of(
        "type", "é", "--layout", "us"
    )


def test_sleep_passes() -> None:
    assert frames_of("sleep", "0.5") == []
    # It starts when the last frame was sent: half a second after the click let go.
    assert [at for at, _ in frames_of("click", "1", "1", "sleep", "0.5", "click", "2", "2")] == [
        0,
        60,
        120,
        620,
        680,
        740,
    ]


# Nothing held more than 300 ms without a repeat, everything up at the end.

COMMAND_LINES = [
    ["move", "960", "540"],
    ["click", "960", "540"],
    ["right-click", "960", "540"],
    ["double-click", "960", "540"],
    ["drag", "0", "0", "1919", "1079"],
    ["drag", "100", "900", "1700", "100"],
    ["scroll", "10"],
    ["scroll", "-10"],
    ["scroll-at", "3", "4", "2"],
    ["key", "cmd+space"],
    ["key", "ctrl+cmd+q"],
    ["key", "cmd+shift+4"],
    ["key", "up"],
    ["type", "Un été à Paris, coût : 12 € !"],
    ["type", "azerty^~#", "--layout", "us"],
    ["type", "ligne\nligne\t!"],
    ["click", "1", "1", "sleep", "2", "type", "suite", "drag", "0", "0", "5", "5"],
]


def held(kind: bytes, payload: bytes) -> bool:
    return any(payload) if kind == b"K" else bool(payload[0] & 7)


@pytest.mark.parametrize("tokens", COMMAND_LINES)
def test_nothing_is_held_long_without_a_repeat_and_all_is_up_at_the_end(tokens: list[str]) -> None:
    frames = [(at, decode(data)) for at, data in plan(*tokens)]
    assert frames[0][0] == 0
    for kind in (b"K", b"M"):
        of_kind = [(at, payload) for at, (k, payload) in frames if k == kind]
        for (at, payload), (later, _) in zip(of_kind, of_kind[1:], strict=False):
            assert later - at >= hid.GAP_MS
            if held(kind, payload):
                assert later - at <= hid.REPEAT_MS
        assert not of_kind or not held(kind, of_kind[-1][1])
    delays = [int(line.split()[0]) for line in hid.wire(plan(*tokens))]
    assert delays[0] == 0 and all(delay >= hid.GAP_MS for delay in delays[1:])


def test_what_is_held_through_a_long_wait_is_sent_again_every_300_ms() -> None:
    actions = hid.Plan()
    actions.key(0, 0x04)
    actions.point(buttons=1)
    actions.wait(1000)
    actions.let_go()
    button, key = (b"M", M(1, X(960), Y(540))), (b"K", K(0, 0x04))
    assert [(at, decode(data)) for at, data in actions.frames] == [
        (0, key),
        (8, button),
        (300, button),  # 300 after the pointer, 8 ms after it the keyboard
        (308, key),
        (592, button),
        (600, key),
        (884, button),
        (892, key),
        (1008, (b"M", M(0, X(960), Y(540)))),
        (1016, (b"K", K())),
    ]


def test_nothing_held_nothing_repeated() -> None:
    actions = hid.Plan()
    actions.key(0, 0x04)
    actions.key(0, after=hid.STROKE_MS)
    actions.wait(2000)
    assert len(actions.frames) == 2


# The layouts.


@pytest.mark.parametrize(
    ("ch", "strokes"),
    [
        ("a", ((0, 0x14),)),  # the key of q on US
        ("q", ((0, 0x04),)),
        ("z", ((0, 0x1A),)),
        ("w", ((0, 0x1D),)),
        ("m", ((0, 0x33),)),  # the semicolon key
        (",", ((0, 0x10),)),  # the M key
        (";", ((0, 0x36),)),
        (":", ((0, 0x37),)),
        ("!", ((0, 0x25),)),  # the 8 key, unshifted
        (".", ((SHIFT, 0x36),)),
        ("/", ((SHIFT, 0x37),)),
        ("@", ((ALT, 0x31),)),  # option and the ` key
        ("#", ((SHIFT | ALT, 0x31),)),
        ("-", ((0, 0x2E),)),
        ("_", ((SHIFT, 0x2E),)),
        ("(", ((0, 0x22),)),
        (")", ((0, 0x2D),)),
        ("0", ((SHIFT, 0x27),)),
        ("1", ((SHIFT, 0x1E),)),
        ("9", ((SHIFT, 0x26),)),
        ("A", ((SHIFT, 0x14),)),
        ("É", ((SHIFT | ALT, 0x1E), (SHIFT, 0x08))),  # the dead acute, then shift+e
    ],
)
def test_french_as_written_by_hand(ch: str, strokes: tuple[tuple[int, int], ...]) -> None:
    assert keylayouts.FRENCH[ch] == strokes


@pytest.mark.parametrize(
    ("ch", "strokes"),
    [
        ("^", ((0, 0x2F), (0, 0x2C))),  # the dead circumflex, then space
        ("`", ((0, 0x31), (0, 0x2C))),
        ("~", ((ALT, 0x11), (0, 0x2C))),
        ("é", ((0, 0x1F),)),
        ("è", ((0, 0x24),)),
        ("à", ((0, 0x27),)),
        ("ç", ((0, 0x26),)),
        ("ù", ((0, 0x34),)),
        ("°", ((SHIFT, 0x2D),)),
        ("§", ((0, 0x23),)),
        ("€", ((ALT, 0x30),)),  # option and the $ key
        ("ê", ((ALT, 0x08),)),
        ("û", ((0, 0x2F), (0, 0x18))),
    ],
)
def test_french_accents_and_signs(ch: str, strokes: tuple[tuple[int, int], ...]) -> None:
    assert keylayouts.FRENCH[ch] == strokes


@pytest.mark.parametrize(
    ("ch", "strokes"),
    [
        ("a", ((0, 0x04),)),
        ("A", ((SHIFT, 0x04),)),
        ("@", ((SHIFT, 0x1F),)),
        ("^", ((SHIFT, 0x23),)),
        ("~", ((SHIFT, 0x35),)),
        ("é", ((ALT, 0x08), (0, 0x08))),  # option+e, then e
        ("è", ((ALT, 0x35), (0, 0x08))),
        ("ç", ((ALT, 0x06),)),
        ("°", ((SHIFT | ALT, 0x25),)),
        ("§", ((ALT, 0x23),)),
        ("€", ((SHIFT | ALT, 0x1F),)),
    ],
)
def test_us_as_written_by_hand(ch: str, strokes: tuple[tuple[int, int], ...]) -> None:
    assert keylayouts.US[ch] == strokes


@pytest.mark.parametrize("name", ["fr", "us"])
def test_every_layout_types_every_printable_ascii_character(name: str) -> None:
    table = keylayouts.LAYOUTS[name]
    assert [ch for ch in map(chr, range(0x20, 0x7F)) if not hid.strokes(ch, table)] == []
    assert all(hid.strokes(ch, table) for ch in "éèàçù°§€")


@pytest.mark.parametrize("name", ["fr", "us"])
def test_a_stroke_is_shift_or_alt_and_a_key_of_the_main_block(name: str) -> None:
    for strokes in keylayouts.LAYOUTS[name].values():
        for mods, usage in strokes:
            assert mods in (0, SHIFT, ALT, SHIFT | ALT)
            assert 0x04 <= usage <= 0x38


@pytest.mark.parametrize("name", ["fr", "us"])
def test_the_uppercase_letter_is_the_lowercase_one_shifted(name: str) -> None:
    table = keylayouts.LAYOUTS[name]
    for ch in "abcdefghijklmnopqrstuvwxyz":
        assert table[ch] == ((0, table[ch.upper()][0][1]),)
        assert table[ch.upper()] == ((SHIFT, table[ch][0][1]),)


def test_the_keys_that_type_no_character() -> None:
    assert keylayouts.KEYS["f1"] == 0x3A
    assert keylayouts.KEYS["f12"] == 0x45
    assert keylayouts.KEYS["up"] == 0x52 and keylayouts.KEYS["left"] == 0x50


# The refusals, before anything is sent.


def refusal(tokens: list[str]) -> str:
    with pytest.raises(HilError) as refused:
        hid.parse(tokens)
    return str(refused.value)


@pytest.mark.parametrize(
    ("tokens", "words"),
    [
        (["clikc", "1", "2"], "action 1: not an action"),
        (["move", "1"], "action 1 (move): needs X Y"),
        (["drag", "0", "0"], "action 1 (drag): needs X1 Y1 X2 Y2"),
        (["move", "x", "2"], "action 1 (move): X is not a whole number"),
        (["scroll", "1.5"], "action 1 (scroll): N is not a whole number"),
        (["sleep", "-1"], "action 1 (sleep): SEC is not a number of seconds"),
        (["sleep", "soon"], "action 1 (sleep): SEC is not a number of seconds"),
        (["key", "cmd+unicorn"], "action 1 (key): the last name of the combo is not a key"),
        (["key", "cmd+"], "action 1 (key): the last name of the combo is not a key"),
        (["key", "meta+a"], "action 1 (key): a name before the last is not a modifier"),
        (["key", "+a"], "action 1 (key): a name before the last is not a modifier"),
        (["type", "a\u0007b"], "action 1 (type): character 2 is not on the fr layout"),
        (["type", "\u2603"], "action 1 (type): character 1 is not on the fr layout"),
        (["click", "1", "1", "key", "nope"], "action 2 (key): the last name of the combo"),
        (["click", "1", "1", "type", "ab\u2603"], "action 2 (type): character 3 is not on the fr"),
        (["--layout", "de"], "--layout 'de': one of fr, us"),
        (["--size", "1080"], "--size '1080': widthxheight"),
        (["--size", "0x100"], "--size '0x100': widthxheight"),
        (["--wait", "-1"], "--wait: its value is not a number of seconds"),
        (["--shot"], "--shot needs a value"),
        (["--noshot", "x"], "not an option of hil hid: --noshot"),
    ],
)
def test_what_is_refused_and_how_it_is_named(tokens: list[str], words: str) -> None:
    assert words in refusal(tokens)


def test_a_character_the_layout_has_not_is_refused_by_its_position_not_by_itself() -> None:
    assert (
        refusal(["type", "un\u2603mot"]) == "action 1 (type): character 3 is not on the fr layout"
    )
    _, typed, _ = hid.parse(["type", "é"], defaults={"--layout": "us"})  # us has it, in 2 strokes
    assert typed == 1


def test_an_option_goes_where_an_action_goes() -> None:
    actions, typed, settings = hid.parse(
        ["click", "1", "1", "--shot=a.jpg", "--layout=us", "type", "é"]
    )
    assert settings == hid.Settings("us", (1920, 1080), 1.0, "a.jpg")
    assert typed == 1 and len(actions) == 2
    _, _, settings = hid.parse(
        ["--layout", "us", "--size", "1280x720", "--wait", "2", "move", "0", "0"]
    )
    assert settings == hid.Settings("us", (1280, 720), 2.0, None)


# What this side keeps: end to end through cmd_hid on a scripted session.


class Stdin(io.BytesIO):
    """stdin of the session: send() closes it; the test still reads it afterwards."""

    def close(self) -> None:
        pass


class Session:
    """The ``ssh ... python3 -u -c ...`` that send() launches."""

    def __init__(self, argv: list[str], reply: bytes) -> None:
        self.argv = argv
        self.stdin = Stdin()
        self.stdout: io.BytesIO = io.BytesIO(reply)
        self.dead = False

    def poll(self) -> int | None:
        return 0 if self.dead else None

    def terminate(self) -> None:
        self.dead = True

    def wait(self, timeout: float | None = None) -> int:
        return 0

    def kill(self) -> None:
        self.dead = True


class Link:
    """Stands between this Mac and the PiKVM: pikvm_args() and Popen() are replaced."""

    def __init__(self) -> None:
        self.reply = b""
        self.session: Session | None = None

    def popen(self, argv: list[str], **kwargs: Any) -> Session:
        self.session = Session(argv, self.reply)
        return self.session


@pytest.fixture
def link(monkeypatch: pytest.MonkeyPatch) -> Link:
    link = Link()
    monkeypatch.setattr(hid.ssh, "pikvm_args", lambda cfg: ["ssh", "pikvm"])
    monkeypatch.setattr(subprocess, "Popen", link.popen)
    return link


@pytest.fixture
def bench(monkeypatch: pytest.MonkeyPatch) -> dict[str, Any]:
    """hil hid without the bench: no journal on disk, no sleep, a picture only asked for."""
    kept: dict[str, Any] = {"events": [], "shots": [], "slept": []}
    monkeypatch.setattr(hid, "load_config", lambda: {"PIKVM_SERIAL_DEV": "/dev/ttyUSB0"})
    monkeypatch.setattr(
        hid, "log_event", lambda event, **fields: kept["events"].append((event, fields))
    )
    monkeypatch.setattr(hid.screen, "capture", lambda cfg, out: kept["shots"].append(out))
    monkeypatch.setattr(
        hid, "time", types.SimpleNamespace(monotonic=time.monotonic, sleep=kept["slept"].append)
    )
    return kept


def run_hid(argv: list[str]) -> int:
    """``hil hid <argv>`` the way hil's main() runs it."""
    parser = argparse.ArgumentParser(prog="hil")
    sub = parser.add_subparsers(dest="tool", required=True)
    hid.add_parser(sub)
    args = parser.parse_args(["hid", *argv])
    return args.func(args)


def test_the_whole_command_in_one_session_then_the_picture(
    link: Link, bench: dict[str, Any], capsys: pytest.CaptureFixture[str]
) -> None:
    link.reply = b"DONE 5\n"
    assert run_hid(["click", "1", "1", "key", "return", "--shot", "a.jpg", "--wait", "2"]) == 0

    assert link.session is not None
    assert link.session.argv == [
        "ssh",
        "pikvm",
        f"python3 -u -c {shlex.quote(hid.REMOTE_SENDER)} /dev/ttyUSB0",
    ]
    assert link.session.stdin.getvalue().decode().splitlines() == hid.wire(
        plan("click", "1", "1", "key", "return")
    )
    assert bench["slept"] == [2.0] and bench["shots"] == [Path("a.jpg")]
    assert capsys.readouterr().out == "[hil-hid] 5 frames\n"
    assert bench["events"] == [("hid", {"frames": 5, "typed": 0})]


def test_nothing_to_send_opens_no_session(
    link: Link, bench: dict[str, Any], capsys: pytest.CaptureFixture[str]
) -> None:
    assert run_hid(["sleep", "1", "--shot", "b.jpg", "--wait", "0"]) == 0
    assert link.session is None
    assert capsys.readouterr().out == "[hil-hid] 0 frames\n"
    assert bench["shots"] == [Path("b.jpg")] and bench["slept"] == [0.0]


def test_type_dash_reads_the_text_from_stdin(
    link: Link, bench: dict[str, Any], monkeypatch: pytest.MonkeyPatch
) -> None:
    text = "depuis l'entrée"
    frames = plan("type", text)
    monkeypatch.setattr(hid.sys, "stdin", io.StringIO(text))
    link.reply = b"DONE %d\n" % len(frames)
    assert run_hid(["type", "-"]) == 0
    assert link.session is not None
    assert link.session.stdin.getvalue().decode().splitlines() == hid.wire(frames)
    assert bench["events"] == [("hid", {"frames": len(frames), "typed": len(text)})]


@pytest.mark.parametrize(
    "reply",
    [
        b"ERR line 2 is not DELAY_MS HEX_OF_A_FRAME\n",
        b"BUSY Device or resource busy\n",
        b"ssh: connect to host pikvm port 22: timed out\n",
        b"",
    ],
)
def test_without_done_it_fails_and_says_what_the_pikvm_said(
    link: Link, bench: dict[str, Any], reply: bytes
) -> None:
    link.reply = reply
    with pytest.raises(HilError, match="PiKVM") as failed:
        run_hid(["type", "quelque chose"])
    assert "quelque" not in str(failed.value)
    assert link.session is not None and link.session.dead
    assert bench["events"] == []


def test_done_with_another_count_is_refused(link: Link, bench: dict[str, Any]) -> None:
    link.reply = b"DONE 3\n"
    with pytest.raises(HilError, match="wrote 3 frames of"):
        run_hid(["type", "abc"])


def test_nothing_typed_is_ever_kept(
    link: Link, bench: dict[str, Any], capsys: pytest.CaptureFixture[str]
) -> None:
    """Not in the output, not in the journal, not on the command line of the session, not in
    an exception: only how many characters."""
    secret = "Un-mot-de-passe-voir"
    frames = plan("type", secret, "key", "cmd+q")
    link.reply = b"DONE %d\n" % len(frames)
    assert run_hid(["type", secret, "key", "cmd+q"]) == 0
    out = capsys.readouterr().out
    assert out == f"[hil-hid] {len(frames)} frames, {len(secret)} characters typed\n"
    kept = json.dumps(bench["events"]) + out + " ".join(link.session.argv)
    assert secret not in kept and "cmd+q" not in kept
    # What travels to the PiKVM is the schedule, as frames.
    wire = link.session.stdin.getvalue().decode()
    assert all(re.fullmatch(r"\d+ [0-9a-f]+", line) for line in wire.splitlines())
    assert secret.encode("utf-16-le").hex() not in wire


def test_a_refusal_sends_nothing_and_names_nothing(link: Link, bench: dict[str, Any]) -> None:
    secret = "Un-mot-de-passe-voir"
    with pytest.raises(HilError) as refused:
        run_hid(["click", "1", "1", "type", "ab\u2603" + secret])
    assert str(refused.value) == "action 2 (type): character 3 is not on the fr layout"
    assert link.session is None
    assert bench["events"] == []


# The sender, for real: this python3 runs it on a pseudo-terminal.


@pytest.fixture
def port() -> Iterator[tuple[int, int, str, Path]]:
    """A pseudo-terminal: its slave is the device, as the sender opens it.

    The test keeps a descriptor on the slave: on macOS the last close of a slave throws away what
    the master did not read yet. The sender is given an empty folder as its /proc, where nobody
    holds the port, so the test's own descriptor is not a holder on Linux either.
    """
    master, slave = pty.openpty()
    folder = Path(tempfile.mkdtemp())
    try:
        yield master, slave, os.ttyname(slave), folder
    finally:
        os.close(slave)
        os.close(master)
        shutil.rmtree(folder, ignore_errors=True)


REAL_POPEN = subprocess.Popen  # the link fixture replaces subprocess.Popen: this one stays


def sender(name: str, proc: Path | str = "/proc") -> subprocess.Popen[bytes]:
    return REAL_POPEN(
        [sys.executable, "-u", "-c", hid.REMOTE_SENDER, name, str(proc)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )


def read_port(master: int, count: int, quiet: float = 1.0) -> bytes:
    """``count`` bytes out of the port, or what came until it stayed quiet ``quiet`` seconds."""
    data = b""
    end = time.monotonic() + quiet
    while len(data) < count and time.monotonic() < end:
        if select.select([master], [], [], 0.02)[0]:
            try:
                more = os.read(master, 4096)
            except OSError:  # the slave is closed
                break
            if not more:
                break
            data += more
            end = time.monotonic() + quiet
    return data


def split(data: bytes) -> list[bytes]:
    """The stream back into whole frames."""
    out = []
    while data:
        assert data[0] == 0x02
        end = data.index(b"\x03")
        out.append(data[: end + 1])
        data = data[end + 1 :]
    return out


def fed(proc: subprocess.Popen[bytes], *lines: str) -> None:
    """The schedule to the sender's stdin, then EOF."""
    assert proc.stdin is not None
    proc.stdin.write("".join(line + "\n" for line in lines).encode())
    proc.stdin.close()


def test_the_sender_writes_every_frame_whole_and_says_done(port: Port) -> None:
    master, slave, name, folder = port
    frames = plan("click", "960", "540", "key", "a", "type", "b")
    proc = sender(name, folder / "nothing")
    out, err = proc.communicate(("\n".join(hid.wire(frames)) + "\n").encode(), timeout=10)
    assert proc.returncode == 0 and out == b"DONE %d\n" % len(frames), err
    assert split(read_port(master, sum(map(len, frames)))) == [data for _, data in frames]
    attrs = termios.tcgetattr(slave)
    assert not attrs[0] & (termios.ICRNL | termios.IXON)
    assert not attrs[1] & termios.OPOST
    assert not attrs[3] & (termios.ICANON | termios.ISIG)
    assert attrs[4] == attrs[5] == termios.B115200
    assert attrs[2] & termios.CS8 and attrs[2] & termios.CLOCAL and not attrs[2] & termios.PARENB


def test_the_sender_leaves_the_settings_alone_when_somebody_holds_the_port(port: Port) -> None:
    """A capture holds the port with pyserial: its 115200 8N1 raw are not touched."""
    master, slave, name, folder = port
    (folder / "123" / "fd").mkdir(parents=True)
    (folder / "123" / "fd" / "4").symlink_to(name)
    before = termios.tcgetattr(slave)
    press, release = hid.frame(b"K", hid.key_report(0, 0x04)), hid.frame(b"K", hid.key_report())
    proc = sender(name, folder)
    out, _ = proc.communicate(f"0 {press.hex()}\n40 {release.hex()}\n".encode(), timeout=10)
    assert proc.returncode == 0 and out == b"DONE 2\n"
    assert termios.tcgetattr(slave) == before


def test_the_sender_lets_go_on_a_sigterm(port: Port) -> None:
    master, _, name, folder = port
    press = hid.frame(b"K", hid.key_report(CMD, 0x04))
    release = hid.frame(b"K", hid.key_report())
    proc = sender(name, folder / "nothing")
    assert proc.stdin is not None
    proc.stdin.write(f"0 {press.hex()}\n60000 {release.hex()}\n".encode())
    proc.stdin.flush()
    assert read_port(master, len(press)) == press
    proc.send_signal(signal.SIGTERM)
    out, _ = proc.communicate(timeout=10)
    assert proc.returncode == 1 and out == b"ERR signal\n"
    assert split(press + read_port(master, len(release))) == [press, release]


def test_the_sender_lets_go_on_a_broken_line(port: Port) -> None:
    master, _, name, folder = port
    press = hid.frame(b"M", hid.pointer_report(1, 100, 200))
    release = hid.frame(b"M", hid.pointer_report(0, 100, 200))
    proc = sender(name, folder / "nothing")
    out, _ = proc.communicate(f"0 {press.hex()}\nceci n'est pas une trame\n".encode(), timeout=10)
    assert proc.returncode == 1
    assert out == b"ERR line 2 is not DELAY_MS HEX_OF_A_FRAME\n"
    assert split(read_port(master, len(press) + len(release))) == [press, release]


@pytest.mark.parametrize(
    "line",
    [
        "-1 024b00000400000000004f03",
        "12 024b0000040000000000",
        "12 0258000400000000004f03",  # a kind the kernel does not read
        "12 024b00000400000000004f",
        "x 024b00000400000000004f03",
        "12 024b00000400000000004f03 7",
        "12 z04b00000400000000004f03",
    ],
)
def test_a_line_that_is_not_a_frame_stops_the_sender(port: Port, line: str) -> None:
    master, _, name, folder = port
    press = hid.frame(b"K", hid.key_report(0, 0x04))
    release = hid.frame(b"K", hid.key_report())
    proc = sender(name, folder / "nothing")
    out, _ = proc.communicate(f"0 {press.hex()}\n{line}\n".encode(), timeout=10)
    assert proc.returncode == 1 and out.startswith(b"ERR line 2")
    assert split(read_port(master, len(press) + len(release))) == [press, release]


def test_the_sender_never_writes_two_frames_closer_than_8_ms(port: Port) -> None:
    master, _, name, folder = port
    notch = hid.frame(b"M", hid.pointer_report(0, 1, 2, 1))
    proc = sender(name, folder / "nothing")
    fed(proc, *(f"0 {notch.hex()}" for _ in range(5)))
    assert read_port(master, len(notch)) == notch
    began = time.monotonic()
    assert proc.wait(timeout=10) == 0  # four more frames, 8 ms apart at least
    assert time.monotonic() - began >= 0.024
    assert split(read_port(master, 4 * len(notch))) == [notch] * 4


def test_the_sender_keeps_a_monotonic_schedule(port: Port) -> None:
    master, _, name, folder = port
    notch = hid.frame(b"M", hid.pointer_report(0, 3, 4, -1))
    proc = sender(name, folder / "nothing")
    fed(proc, f"0 {notch.hex()}", f"20 {notch.hex()}", f"20 {notch.hex()}")
    assert read_port(master, len(notch)) == notch
    began = time.monotonic()
    assert proc.wait(timeout=10) == 0  # 20 ms, then 20 ms
    assert time.monotonic() - began >= 0.030
    assert split(read_port(master, 2 * len(notch))) == [notch] * 2


def test_the_sender_says_busy_when_the_port_cannot_be_opened(tmp_path: Path) -> None:
    proc = sender(str(tmp_path / "no-such-port"), tmp_path)
    out, _ = proc.communicate(b"", timeout=10)
    assert proc.returncode == 3 and out.startswith(b"BUSY ")


def test_the_remote_script_stays_python_38() -> None:
    ast.parse(hid.REMOTE_SENDER, feature_version=(3, 8))


def test_what_send_ships_is_what_the_pikvm_runs(port: Port, link: Link) -> None:
    """The two halves as one: the command line send() really built and the lines it really
    wrote are what runs here, the way the shell of the PiKVM splits them."""
    master, _, name, folder = port
    frames = plan("key", "a")
    link.reply = b"DONE %d\n" % len(frames)
    assert hid.send({"PIKVM_SERIAL_DEV": name}, hid.wire(frames), frames[-1][0]) == len(frames)
    assert link.session is not None
    remote = shlex.split(link.session.argv[-1])
    assert remote[:3] == ["python3", "-u", "-c"]
    proc = REAL_POPEN(
        [sys.executable, "-u", "-c", remote[3], remote[4], str(folder / "nothing")],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    out, _ = proc.communicate(link.session.stdin.getvalue(), timeout=10)
    assert out == b"DONE %d\n" % len(frames)
    assert split(read_port(master, sum(map(len, frames)))) == [data for _, data in frames]


@pytest.mark.parametrize("layout", keylayouts.LAYOUTS)
def test_no_two_characters_have_the_same_keys(layout: str) -> None:
    """On the board ``x`` came out as ``y``: the key of one was written for both."""
    seen: dict[object, str] = {}
    for ch, keys in keylayouts.LAYOUTS[layout].items():
        assert seen.setdefault(tuple(keys), ch) == ch


@pytest.mark.parametrize("layout", keylayouts.LAYOUTS)
def test_the_letters_that_no_layout_moves(layout: str) -> None:
    """HID usages 4 to 29 are a to z where a US keyboard has them; French moves a, q, w, z, m."""
    for ch in "bcdefghijklnoprstuvxy":
        assert keylayouts.LAYOUTS[layout][ch] == ((0, ord(ch) - ord("a") + 4),)
        assert keylayouts.LAYOUTS[layout][ch.upper()] == ((2, ord(ch) - ord("a") + 4),)
