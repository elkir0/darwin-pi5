"""The fan core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_fan.c`` and ``dtv_fan.h`` are the core of ``DtvFan``: the Raspberry
Pi OS curve, the quiet curve, the spin-up, the stall, and every doubt answered with full speed.
The core reaches the board only through ``struct dtv_fan_ops``; this test builds it unchanged
with ``tests/dtv_fan_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer, over a
fake RP1 (clock, PWM, IO bank, pads) and a fake firmware.

The fake is strict: it fails the test on a duty above the channel's range, on a change of the
period while the channel runs, on a write to another channel's register or another pin's word,
on a delay longer than a millisecond, and on a log that grows past what a boot may carry.  The
scenarios cover the start's sequence, mode ``off`` touching nothing, an absent RP1, the boot
argument, the curve both ways (the exact hysteresis, no oscillation at a threshold), the log's
rate, a property call that fails then recovers, readings that are doubt (a dead sensor, a
malformed reply, a temperature outside the window), a fan without a tachometer, a stall, quiet,
max, the spin-up, the stop and the shut-down, an unreadable register, the timers across the
wrap of the millisecond clock, and the sample the I/O Registry publishes.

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
CORE_C = KEXT / "dtv_fan.c"
CORE_H = KEXT / "dtv_fan.h"
HOST_SOURCE = ROOT / "tests" / "dtv_fan_host.c"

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

# The scenarios tests/dtv_fan_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_start_sequence",
    "test_off_touches_nothing",
    "test_absent_rp1",
    "test_parse_arg",
    "test_curve_both_ways",
    "test_log_rate",
    "test_temp_fail_then_recover",
    "test_implausible_temperature_is_doubt",
    "test_no_tachometer",
    "test_stall",
    "test_no_stall_at_low_duty",
    "test_quiet",
    "test_max",
    "test_spinup",
    "test_stop_and_shutdown",
    "test_unread_register",
    "test_timers_survive_the_wrap",
    "test_sample_is_the_registry_view",
    "test_ema_smoothing",
    "test_slew_rate",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 1170


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_fan_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_fan.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_fan.h"\nint dtv_fan_include_check(void) { return 0; }\n')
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


def test_fan_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_fan_host(tmp_path: Path) -> None:
    """The whole suite over the fake RP1 and the fake firmware, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_fan_host"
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


def test_fan_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_fan_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the board through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        code = re.sub(r"//.*", "", code)
        assert forbidden not in code, forbidden
