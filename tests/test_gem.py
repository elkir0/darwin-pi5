"""The GEM core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_gem.c`` and ``dtv_gem.h`` are the core of ``DtvEthernet``: RP1's
Cadence GEM and the BCM54213PE PHY behind it — the halt of a controller the firmware may
have left running, the PHY reset and auto-negotiation, the two descriptor rings walked as
the hardware walks them, the link poll and the MAC and transmit-clock reconfiguration, the
interrupt and the unmask race.  The core reaches the board only through
``struct dtv_gem_ops``; this test builds it unchanged with ``tests/gem_host.c`` under
AddressSanitizer and UndefinedBehaviorSanitizer, over a strict fake GEM and PHY.

The fake is strict: it fails the test on a register touched before the queues were stopped,
a descriptor written in the wrong order or handed over without its data cleaned, a receive
buffer read without being invalidated, a ring walked past its WRAP, an MDIO frame issued
while the management logic is busy, a wait that spins longer than a millisecond, a log line
without its prefix or repeated more often than by decade, and anything but
``dtv_gem_interrupt`` run from the hard handler's context.  The scenarios cover the
bring-up, a received frame across the ring's end, both rings full, a receive overrun, a
transmit error, a link that drops and comes back at another speed, a PHY that stops
answering, a PHY at the address of a Compute Module 5, the stop with packets in flight, the
cache rules, and the race of a frame that arrives between the last look at the ring and the
unmask.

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
CORE_C = KEXT / "dtv_gem.c"
CORE_H = KEXT / "dtv_gem.h"
HOST_SOURCE = ROOT / "tests" / "gem_host.c"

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

# The scenarios tests/gem_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "scenario_bring_up",
    "scenario_rx_wrap",
    "scenario_rings_full",
    "scenario_overrun",
    "scenario_tx_error",
    "scenario_link_change",
    "scenario_phy_fault",
    "scenario_phy_address",
    "scenario_stop_in_flight",
    "scenario_cache_rules",
    "scenario_unmask_race",
    "scenario_missed_tstart",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 482


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_gem_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_gem.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_gem.h"\nint dtv_gem_include_check(void) { return 0; }\n')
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


def test_gem_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them.

    ``long long`` is allowed: the core casts its counters to it for the log's printf.
    """
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long double"):
        assert not re.search(rf"\b{word}\b", code), word


def test_gem_host(tmp_path: Path) -> None:
    """The whole suite over the fake GEM and PHY, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "gem_host"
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


def test_gem_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_gem_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the board through the ops only: no register, clock or log of its own.

    ``volatile`` is allowed, unlike in the fan core: the descriptor words are the device's
    own memory, and the core reads and writes them as such.  ``printf`` is allowed only
    inside the ``format(printf, ...)`` attributes that check the log's formats; the core
    prints nothing itself.
    """
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    code = code.replace("format(printf, 2, 3)", "").replace("format(printf, 3, 4)", "")
    for forbidden in ("asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden
