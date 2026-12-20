"""The power button core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_pwrbtn.c`` and ``dtv_pwrbtn.h`` are the core of ``DtvPowerButton``: the
line of the on-board button (BCM2712's ``gio``, line 20, active low) read and never written,
debounced over 30 ms, reported by its edges.  The core reaches the board only through ``struct
dtv_pwrbtn_ops``; this test builds it unchanged with ``tests/dtv_pwrbtn_host.c`` under
AddressSanitizer and UndefinedBehaviorSanitizer, over a fake ``gio`` block whose line follows a
script.

The fake is strict: it fails the test on a read of any register but bank 0's ``DATA`` and
``IODIR``, on an address out of the block or unaligned, on two polls closer than the 20 ms
period, and on a log that grows past what a boot may carry; the ops have no write at all, so the
driver cannot reconfigure the line.  The scenarios cover the start on an input, a line the
firmware left as an output (said once, nothing changed, no event), a block that is absent or
goes away, a clean press, contact bounce on closing and on opening, a glitch shorter than the
window, a long hold (one pair: holding is macOS's business), a press that began before the
driver started (no false event), a stuck line (never armed), a double press, every phase of a
press against the poll grid, the stop, and a clock that steps backwards.

The core must also compile alone, strictly, as C11.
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
CORE_C = KEXT / "dtv_pwrbtn.c"
CORE_H = KEXT / "dtv_pwrbtn.h"
HOST_SOURCE = ROOT / "tests" / "dtv_pwrbtn_host.c"

# The flags the brief gives the host build, plus debug info and no sanitize recovery.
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

# The scenarios tests/dtv_pwrbtn_host.c runs: a test fails when one is missing.
EXPECTED_SCENARIOS = [
    "test_start_on_an_input",
    "test_line_left_an_output",
    "test_block_gone",
    "test_clean_press",
    "test_bounce_is_filtered",
    "test_a_glitch_shorter_than_the_debounce",
    "test_long_press_one_pair",
    "test_press_before_the_start_gives_no_event",
    "test_stuck_low_never_arms",
    "test_double_press",
    "test_the_poll_grid",
    "test_stop",
    "test_a_clock_that_steps_back",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 450


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_pwrbtn_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_pwrbtn.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_pwrbtn.h"\nint dtv_pwrbtn_include_check(void) { return 0; }\n')
    inc = tmp_path / "include_only.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{KEXT}",
            "-c",
            str(tu),
            "-o",
            str(inc),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_pwrbtn_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_pwrbtn_host(tmp_path: Path) -> None:
    """The whole suite over the fake gio block, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_pwrbtn_host"
    built = subprocess.run(
        [*([cc] + BUILD_FLAGS), f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_pwrbtn_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_pwrbtn_core_only_reads_through_the_ops() -> None:
    """The core reaches the board through the ops only, and never writes: the line is read."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in ("volatile", "asm", "__asm", "wr32", "IOLog", "printf", "IODIR |=", "IODIR ="):
        assert forbidden not in code, forbidden
    header = CORE_H.read_text()
    match = re.search(r"struct dtv_pwrbtn_ops \{(.*?)\};", header, flags=re.S)
    assert match is not None
    assert "wr" not in match.group(1), "the ops of a reader carry no write"
