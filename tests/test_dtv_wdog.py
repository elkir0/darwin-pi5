"""The hardware watchdog core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_wdog.c`` and ``dtv_wdog.h`` are the core of ``DtvHardwareReset``:
BCM2712's power-manager watchdog at physical ``0x107d200000`` (after Pectin, commit
``b831063``, MIT).  The core reaches the board only through ``struct dtv_wdog_ops``; this
test builds it unchanged with ``tests/dtv_wdog_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, over a strict fake PM counter that runs with simulated time.

The fake fails the test if any write lacks the ``0x5a000000`` password in its top byte,
writes outside ``RSTC``/``WDOG``, writes bits outside 19:0 of ``WDOG``, or arms ``RSTC``
before loading ``WDOG``.  The scenarios cover argument parsing, off/zero touching nothing,
absent hardware giving up quietly, arm order and password, timely and late feeding, expiry
when feeding stops, disarm on shutdown/stop, refusal when already armed by another owner,
and millisecond clock wrap.

The core must also compile alone, strictly, as C11.
"""

from __future__ import annotations

import os
import plistlib
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_wdog.c"
CORE_H = KEXT / "dtv_wdog.h"
SHELL_CPP = KEXT / "DtvHardwareReset.cpp"
HOST_SOURCE = ROOT / "tests" / "dtv_wdog_host.c"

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

EXPECTED_SCENARIOS = [
    "test_parse_arg",
    "test_off_touches_nothing",
    "test_absent_hardware",
    "test_arm_order_and_password",
    "test_fed_in_time_and_late",
    "test_expires_without_feeds",
    "test_disarm_on_shutdown",
    "test_refuse_already_armed",
    "test_clock_wrap",
    "test_beat_with_busy_threads",
    "test_beat_without_threads",
    "test_beat_ends",
]

MIN_CHECKS = 185


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_wdog_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_wdog.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_wdog.h"\nint dtv_wdog_include_check(void) { return 0; }\n')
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


def test_wdog_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_wdog_host(tmp_path: Path) -> None:
    """The whole suite over the fake PM counter, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_wdog_host"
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


def test_wdog_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_wdog_ops_are_all_used() -> None:
    """The core reaches the board through the ops only: no register, asm or log of its own."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden


def test_wdog_wired_in_kext() -> None:
    """DtvHardwareReset is wired in Info.plist, build-kext.sh and README, using dtv_platform_map."""
    plist = plistlib.loads((KEXT / "Info.plist").read_bytes())
    personalities = plist["IOKitPersonalities"]
    assert "DtvHardwareReset" in personalities
    p = personalities["DtvHardwareReset"]
    assert p["IOClass"] == "DtvHardwareReset"
    assert p["IOProviderClass"] == "IOResources"
    assert p["IOResourceMatch"] == "IOKit"
    assert p["IOMatchCategory"] == "DtvHardwareReset"

    build = (ROOT / "scripts" / "build-kext.sh").read_text()
    assert "DtvHardwareReset:IOService" in build

    shell = SHELL_CPP.read_text()
    assert "dtv_platform_map(" in shell
    assert "systemWillShutdown" in shell
    assert "dtv_wdog_disarm" in shell
    assert "panic_hooks" not in shell
    assert "register_panic" not in shell
    # fed from the interrupt, which ends before the counter is disarmed: the firmware uses it too
    assert "dtv_wdog_feed(" not in shell
    disarm = shell[shell.index("void DtvHardwareReset::disarmLocked()") :]
    assert disarm.index("dtv_platform_heartbeat_stop();") < disarm.index("dtv_wdog_disarm(")

    readme = (ROOT / "kexts" / "README.md").read_text()
    assert "DtvHardwareReset" in readme
    assert "dtvwatchdog" in readme
