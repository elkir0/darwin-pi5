"""Host tests for the Bluetooth core of kexts/DtvGraphics (``dtv_bt.c``).

``tests/bt_host.c`` includes ``dtv_bt.c`` itself and runs it over a strict fake of what the board
gives it: a 16550A UART with its registers four bytes apart (the divisor latch, FIFOs of the depth
the scenario picks, the line status and its error bits, automatic flow control, the internal
loopback) whose interrupt is a level-triggered GIC SPI masked before the handler runs; a fake
CYW43455 that answers the commands of the bring-up as the chip does and refuses, stays silent,
drops the voice route or sends in pieces as the scenario asks; the pin controller and the GPIO
controller as plain words; a .hcd of bytes of its own.

The cases are the ones the driver was written against: the bring-up (the pins of both steppings,
BT_ON's power cycle, the firmware's records in order, the address, 3 Mbaud, the FIFO measured in
the loopback), no firmware, a blob that is not a .hcd, a chip that does not answer (bounded, said
once), a clock that does not move, CTS held low, an interrupt that never comes (the slow poll
rescues), an event in pieces, a lost byte, a storm of 200,000 bytes, the voice route behind a
reset of macOS's, BlueTool's probe of the chip, a port closed while it opens, the lock the Wi-Fi
driver shares (with it, and without), and 20,000 mutated H4 streams.

The fake is strict on purpose and stops the run on what the real device refuses or on a use that
would be a bug: a register access out of its window, the receive register read with an empty
FIFO, a log line under the UART's lock, a GPIO or pin-controller word written without the shared
lock, the interrupt line unmasked twice, a command that is not H4, two million register accesses
without a delay.  Every check prints one line on failure; the last line is "N checks, F failed".

Nothing proprietary enters the tests: the firmware the fake serves is bytes of its own.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_bt.c"
CORE_H = KEXT / "dtv_bt.h"
HOST_SOURCE = ROOT / "tests" / "bt_host.c"

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]

EXPECTED_CASES = [
    "== bring-up: the pins, the power cycle, the firmware, the address, the baud",
    "== the C0 stepping, the FIFO's depth, a UART without loopback, a ROM that keeps 115200",
    "== no firmware in the payload: the driver stops cleanly",
    "== a firmware blob that is not a .hcd",
    "== a chip that does not answer: bounded, said once",
    "== the clock does not move: the waits end by their counts",
    "== CTS held low: the transmitter waits, bounded",
    "== an interrupt that never comes: the slow poll rescues",
    "== an event in pieces: nothing before it is whole",
    "== a lost byte: the stream is followed again from the break",
    "== a storm of bytes: everything, in order, no line per packet",
    "== the voice route behind a reset of macOS's",
    "== BlueTool's probe of the chip: the chip number it takes",
    "== a refused command and a hardware error: counted, delivered",
    "== a port closed while it opens",
    "== the lock the Wi-Fi driver shares: with it, and without",
    "== the client's commands to the chip: whole, in order",
    "== the guard: BlueTool never reaches the chip, and no client loads code",
    "== 20,000 mutated H4 streams",
]

# A boot's worth of the core and 20,000 streams under ASan: about a second on the host.  A core
# with an unbounded wait never returns, and the fake's clock moves only on a delay: the bound
# turns that into a failure instead of a hang.
RUN_TIMEOUT_S = 300


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build(tmp_path: Path, cc: str) -> Path:
    binary = tmp_path / "bt_host"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", f"-I{ROOT / 'tests'}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    return binary


def test_core_compiles_standalone_with_strict_warnings(tmp_path: Path) -> None:
    """The core alone, C11, with no kernel header and with -Wshadow -Wconversion: a translation
    unit that includes it and defines nothing (every function is static; the API is in its
    header)."""
    cc = compiler()
    tu = tmp_path / "core_alone.c"
    tu.write_text('#include "dtv_bt.c"\nint dtv_bt_core_alone(void) { return 0; }\n')
    obj = tmp_path / "core_alone.o"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            "-Wshadow",
            "-Wconversion",
            f"-I{KEXT}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_core_header_compiles_alone(tmp_path: Path) -> None:
    """The contract alone, in C and in C++ (the shell is C++), with no kernel header."""
    cc = compiler()
    for std, name in (("c11", "h_c.c"), ("c++17", "h_cpp.cpp")):
        tu = tmp_path / name
        tu.write_text(
            '#include "dtv_bt.h"\nint dtv_bt_header_alone(void) { return DTV_BT_RX_RING; }\n'
        )
        obj = tmp_path / f"{name}.o"
        built = subprocess.run(
            [
                cc,
                f"-std={std}",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{KEXT}",
                "-c",
                str(tu),
                "-o",
                str(obj),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_core_constants_are_the_firmware_tree() -> None:
    """What the core holds of the board is what the firmware's tree says (bcm2712-rpi-5-b.dtb,
    read with dtc on 2026-12-23) and what the packer writes under --bluetooth: one source for
    both, checked here against each other."""
    pytest.importorskip("tools.adt.adt")
    import struct

    from tools.adt.adt import BOARDS, build_adt, read_prop

    adt = build_adt(BOARDS["pi5"], bluetooth=True)
    soc_base = BOARDS["pi5"].soc_base
    source = (ROOT / "kexts" / "DtvGraphics" / "dtv_bt.h").read_text()

    def constant(name: str) -> int:
        match = re.search(rf"^#define {name} (0x[0-9a-fA-F]+|\d+)u?", source, re.MULTILINE)
        assert match is not None, name
        return int(match.group(1), 0)

    reg = read_prop(adt, "/arm-io/bluetooth", "reg")
    assert reg is not None and len(reg) == 16
    address, size = struct.unpack("<QQ", reg)
    assert soc_base + address == constant("DTV_BT_UART_PA")
    assert size == constant("DTV_BT_UART_SIZE")
    interrupts = read_prop(adt, "/arm-io/bluetooth", "interrupts")
    assert interrupts is not None
    assert struct.unpack("<III", interrupts) == (0, constant("DTV_BT_SPI"), 4)
    assert struct.unpack("<I", read_prop(adt, "/arm-io/bluetooth", "clock-frequency")) == (
        constant("DTV_BT_CLOCK_HZ"),
    )
    assert read_prop(adt, "/arm-io/bluetooth", "dtv-bt-on") == struct.pack(
        "<I", constant("DTV_BT_ON")
    )
    assert struct.unpack("<I", read_prop(adt, "/arm-io/bluetooth", "transport-speed")) == (
        constant("DTV_BT_BAUD_HIGH"),
    )


def test_core_over_the_fake(tmp_path: Path) -> None:
    binary = build(tmp_path, compiler())
    ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "runtime error" not in stderr, stderr
    assert "AddressSanitizer" not in stderr, stderr

    lines = stdout.splitlines()
    assert lines, "the fake printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, "\n".join(lines[-20:])
    checks = int(match.group(1))
    assert checks >= 900, checks

    seen = [ln for ln in lines if ln.startswith("== ")]
    assert seen == EXPECTED_CASES, seen
    assert not any(ln.startswith("FAIL") for ln in lines), "\n".join(
        ln for ln in lines if ln.startswith("FAIL")
    )
