"""The bench's keyboard and pointer over the serial line: the kernel's half, on the Mac.

``iokit/Kernel/arm/dtv_serial_hid.h`` (boot argument ``dtvhidserial=1``) takes frames out of what
the debug UART receives. The rest must reach the console as before, a damaged frame must do nothing
at all, and nothing may stay pressed when the frames stop. ``hil hid`` writes the frames
(``hil_tools/hilkit/hid.py``).

The tests skip when ``third_party/xnu`` is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import random
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HEADER_DIR = ROOT / "third_party" / "xnu" / "iokit" / "Kernel" / "arm"
FLAGS = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-O1"]
FLAGS += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
A_DOWN = bytes([0, 0, 0x04, 0, 0, 0, 0, 0])
NOTHING = bytes(8)
CLICK = bytes([1, 0xFF, 0x3F, 0x00, 0x40, 0])


@pytest.fixture(scope="module")
def program(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not (HEADER_DIR / "dtv_serial_hid.h").is_file():
        pytest.skip("no third_party/xnu with dtv_serial_hid.h")
    compiler = shutil.which("clang")
    if compiler is None:
        pytest.skip("no clang")
    out = tmp_path_factory.mktemp("serial_hid") / "serial_hid_host"
    source = ROOT / "tests" / "serial_hid_host.c"
    subprocess.run([compiler, *FLAGS, f"-I{HEADER_DIR}", "-o", out, source], check=True)
    return out


def frame(kind: str, payload: bytes) -> bytes:
    text = kind + payload.hex()
    return b"\x02" + f"{text}{sum(text.encode()) & 0xFF:02x}".encode() + b"\x03"


def run(program: Path, *lines: tuple[int, bytes]) -> list[str]:
    text = "".join(f"{ms} {data.hex()}\n" for ms, data in lines)
    done = subprocess.run([program], input=text, capture_output=True, text=True, check=True)
    return done.stdout.splitlines()


def test_a_known_frame_byte_for_byte() -> None:
    """The one that ``hil hid`` and the kernel must agree on."""
    assert frame("K", A_DOWN) == b"\x02K00000400000000004f\x03"


def test_whole_frames_become_reports(program: Path) -> None:
    said = run(program, (0, frame("K", A_DOWN) + frame("K", NOTHING) + frame("M", CLICK)))
    assert said == [
        "keyboard 0000040000000000",
        "keyboard 0000000000000000",
        "pointer 01ff3f004000",
        "3 good, 0 bad",
    ]


def test_the_console_keeps_its_characters(program: Path) -> None:
    said = run(program, (0, b"ls\r" + frame("K", NOTHING) + b"\x1b[A\x03"))
    letters = [f"console {c:02x}" for c in b"ls\r"], [f"console {c:02x}" for c in b"\x1b[A\x03"]
    assert said == [*letters[0], "keyboard 0000000000000000", *letters[1], "1 good, 0 bad"]


@pytest.mark.parametrize("lost", range(len(frame("K", A_DOWN))))
def test_a_frame_that_lost_a_character_does_nothing(program: Path, lost: int) -> None:
    broken = bytearray(frame("K", A_DOWN))
    del broken[lost]
    said = run(program, (0, bytes(broken) + frame("K", NOTHING)))
    # without its first character it is text for the console, and never a report
    assert "keyboard 0000040000000000" not in said
    assert "keyboard 0000000000000000" in said


@pytest.mark.parametrize("bit", range(8))
def test_a_bit_that_turned_is_seen(program: Path, bit: int) -> None:
    whole = frame("M", CLICK)
    for at in range(1, len(whole)):
        broken = bytearray(whole)
        broken[at] ^= 1 << bit
        said = run(program, (0, bytes(broken) + frame("K", NOTHING)))
        assert not [line for line in said if line.startswith("pointer")], (at, said)


def test_what_is_held_is_let_go_when_the_frames_stop(program: Path) -> None:
    said = run(program, (0, frame("K", A_DOWN) + frame("M", CLICK)), (5000, b""))
    assert said[2:] == [
        "1000 ms: let go keyboard 0000000000000000",
        "1000 ms: let go pointer 00ff3f004000",  # where it was, without the button
        "2 good, 0 bad",
    ]


def test_what_is_said_again_stays_held(program: Path) -> None:
    lines = [(ms, frame("K", A_DOWN)) for ms in range(0, 3000, 300)]
    said = run(program, *lines, (3000, frame("K", NOTHING)), (9000, b""))
    assert not [line for line in said if "let go" in line]


def test_noise_makes_no_report(program: Path) -> None:
    """No random line of 200,000 characters, frames' own characters preferred, is a report."""
    dice = random.Random(20261228)
    noise = bytes(dice.choice(b"\x02\x03KM0123456789abcdef\r\n~") for _ in range(200_000))
    said = run(program, (0, noise), (10, frame("K", NOTHING)))
    reports = [line for line in said if not line.startswith("console")]
    assert reports[-2] == "keyboard 0000000000000000" and len(reports) == 2


def collections(descriptor: bytes) -> tuple[int, int]:
    """(how deep it ends, the bits of its input report), by HID 1.11's short items."""
    depth = bits = size = count = at = 0
    while at < len(descriptor):
        head = descriptor[at]
        length = (0, 1, 2, 4)[head & 3]
        value = int.from_bytes(descriptor[at + 1 : at + 1 + length], "little")
        item = head & 0xFC
        depth += {0xA0: 1, 0xC0: -1}.get(item, 0)
        size = value if item == 0x74 else size
        count = value if item == 0x94 else count
        bits += size * count if item == 0x80 else 0
        at += 1 + length
    return depth, bits


def test_the_descriptors_describe_the_reports(program: Path) -> None:
    done = subprocess.run([program, "descriptors"], capture_output=True, text=True, check=True)
    found = dict(line.split() for line in done.stdout.splitlines())
    assert collections(bytes.fromhex(found["keyboard"])) == (0, 8 * 8)
    assert collections(bytes.fromhex(found["pointer"])) == (0, 6 * 8)
