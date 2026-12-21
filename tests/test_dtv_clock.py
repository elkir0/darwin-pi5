"""The clock core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_clock.c`` and ``dtv_clock.h`` are the core of ``DtvClock``: the sample
of the ARM, V3D and CORE clocks with the temperature, the core voltage and the throttle word,
the one-line format, the raise of the ARM clock to the firmware's announced maximum (every rate
asked clamped into the clock's own [min, max], the answered rate recorded, V3D re-requested when
the ARM change moved it), and the thermal guard that drops the ARM clock to its minimum at 80 C
and latches.  The core reaches the board only through ``struct dtv_clock_ops``; this test builds
it unchanged with ``tests/dtv_clock_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, over a strict fake firmware.

The fake is strict: it fails the test on a SET_CLOCK_RATE to a clock other than ARM or V3D, on a
rate outside the clock's announced [min, max], on a skip_setting_turbo other than 0, on a wrong
byte count, and on an unknown tag; it records every SET whether or not it honours it, so "no SET
at all" is checkable.  It also models a firmware that caps the rate it actually sets and answers
that, and an ARM change that moves V3D.  The scenarios cover the sample and the exact format
line, the failed tags counted, the raise setting exactly the max, the answered (clamped) rate
recorded, every refusal writing nothing, the V3D re-request when moved and not when unmoved
(clamped into V3D's own bounds), the guard at 79999 and at 80000 with its latch, the latch
surviving a failed write, and no SET ever out of range.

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
CORE_C = KEXT / "dtv_clock.c"
CORE_H = KEXT / "dtv_clock.h"
HOST_SOURCE = ROOT / "tests" / "dtv_clock_host.c"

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

# The scenarios tests/dtv_clock_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_sample_and_format",
    "test_sample_counts_failures",
    "test_raise_sets_exactly_max",
    "test_raise_records_the_answered_rate",
    "test_raise_refused_writes_nothing",
    "test_v3d_reasked_only_when_moved",
    "test_guard_drops_to_min_and_latches",
    "test_guard_latches_even_when_the_write_fails",
    "test_never_a_set_out_of_range",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 153


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_clock_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_clock.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_clock.h"\nint dtv_clock_include_check(void) { return 0; }\n')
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


def test_clock_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_clock_host(tmp_path: Path) -> None:
    """The whole suite over the fake firmware, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_clock_host"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{KEXT}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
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


def test_clock_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_clock_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the board through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        code = re.sub(r"//.*", "", code)
        assert forbidden not in code, forbidden
