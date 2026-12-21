"""The clock governor of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_clockgov.c`` and ``dtv_clockgov.h`` are the pure logic of
``DtvClock``'s ``dtvclock=3``: a C11 port of Pectin's ``drivers/power/cpu_dvfs_governor.hpp``
(MIT, commit ``3c57ff2``) -- the level table from the firmware's min/max in 100 MHz steps, the
busiest CPU's load in permille from the kernel's idle ticks, and one evaluation: above the
50 % threshold the top level at once with a 50-sample hold, otherwise the level that would run
the work at 40 % (frequency-scaled, with the one-step hysteresis).  The same test builds
``dtv_clock.c``'s ``dtv_clock_set_arm``, the one-level write the governor makes, over a small
strict fake firmware (``tests/dtv_clockgov_host.c``): a SET to a clock other than ARM, a rate
outside the announced [min, max], a skip_setting_turbo other than 0, a wrong byte count or an
unknown tag fails the test, and every SET is recorded whether or not it is honoured.

The scenarios cover Pectin's cases: the table never holds a level above the firmware's max, a
steady load settles on one level and does not cycle, a burst boosts at once, the hold after a
boost, the levels clamped to the bounds (the cap in the evaluation and the clamp in the
write), the one-step hysteresis, the sampling arithmetic with the idle ticks wrapping at 32
bits, the summary line, and the write itself (clamped, refused without a call, the answered
rate recorded, never out of range, never another clock).

The governor core must also compile alone, strictly, as C11, and it is pure logic: no ops, no
firmware call of its own.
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
CORE_C = KEXT / "dtv_clockgov.c"
CORE_H = KEXT / "dtv_clockgov.h"
HOST_SOURCE = ROOT / "tests" / "dtv_clockgov_host.c"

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

# The scenarios tests/dtv_clockgov_host.c runs: a test fails when one is missing, so the
# suite cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_table_from_the_firmware_bounds",
    "test_cap_and_nearest",
    "test_ack_accepted",
    "test_load_permille_and_the_wrap",
    "test_steady_load_settles",
    "test_burst_boosts_at_once",
    "test_the_hold_after_a_boost",
    "test_levels_clamped_to_the_bounds",
    "test_hysteresis_one_step",
    "test_evaluate_edges",
    "test_format_tis",
    "test_set_arm_over_the_fake",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 604


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_governor_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_clockgov.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_clockgov.h"\nint dtv_clockgov_include_check(void) { return 0; }\n')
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


def test_governor_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_governor_core_is_pure_logic() -> None:
    """The core reaches nothing: no ops, no firmware call, no register, clock or log of its
    own -- the shell feeds it the load and applies the level through dtv_clock.c."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in (
        "volatile",
        "asm",
        "__asm",
        "mmio",
        "IOLog",
        "printf",
        "msleep",
        "delay(",
        "fw_property",
        "dtv_clock_ops",
    ):
        assert forbidden not in code, forbidden


def test_governor_host(tmp_path: Path) -> None:
    """The whole suite over the strict fake firmware, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_clockgov_host"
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


def test_governor_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name
