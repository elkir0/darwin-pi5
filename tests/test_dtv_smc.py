"""The SMC core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_smc.c`` and ``dtv_smc.h`` are the core of ``AppleSMC`` (``DtvSMC.cpp``):
the wire protocol this Mac's libSMC speaks (selector 2, 168-byte structures, commands 5/6/8/9),
the result byte ``0xb8`` that ``SMCGetKeyFromIndex`` turns into -4, the key table (``#KEY``, the
die temperature under Malum's names, the fan keys while ``DtvFan`` runs), the number formats
(``flt `` little-endian binary32, ``sp78`` big-endian signed raw/256, integers big-endian), the
once-a-second temperature cache, and writes refused.  The core reaches the board only through
``struct dtv_smc_ops``; this test builds it unchanged with ``tests/dtv_smc_host.c`` under
AddressSanitizer and UndefinedBehaviorSanitizer, over a fake firmware and a fake fan.

The fake is strict: it fails the test on a property call with another tag or size, on a second
firmware call inside the same second, on a call the scenario forbade, and on a log that grows
past what a boot may carry.  The scenarios cover the daemon's enumeration loop (bounded, ending
on the 0xb8 byte), every key's info and read, bad sizes, an unknown key, an unknown command,
writes refused, a failed sensor and its malformed replies, the cache (including across the wrap
of the millisecond clock), the number formats against the host's own binary32 over the whole
temperature window, the fan absent, and the fan's speed unknown.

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
CORE_C = KEXT / "dtv_smc.c"
CORE_H = KEXT / "dtv_smc.h"
HOST_SOURCE = ROOT / "tests" / "dtv_smc_host.c"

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

# The scenarios tests/dtv_smc_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_enumerate_like_the_daemon",
    "test_every_key_info_and_read",
    "test_bad_sizes",
    "test_unknown_key",
    "test_unknown_command",
    "test_write_refused",
    "test_failed_sensor",
    "test_temperature_cache",
    "test_number_formats",
    "test_fan_absent",
    "test_fan_speed_unknown",
]

# Checks the suite runs today: it may only grow.  Most of them are the number-format sweep
# over the whole temperature window; losing the sweep would drop far below this.
MIN_CHECKS = 1140000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_the_client_has_the_name_the_sandbox_allows() -> None:
    """Apple's Sandbox profiles allow ``(iokit-user-client-class "AppleSMCClient")``.  Under another
    name the open was refused, and PerfPowerServices, which stops counting keys only on the
    answer "no such key", counted to 2^32."""
    personalities = plistlib.loads((KEXT / "Info.plist").read_bytes())["IOKitPersonalities"]
    smc = [p for p in personalities.values() if p.get("IOClass") == "AppleSMC"]
    assert [p["IOUserClientClass"] for p in smc] == ["AppleSMCClient"]
    source = (KEXT / "DtvSMC.cpp").read_text()
    assert re.search(r"OSDefineMetaClassAndStructors\w*\(\s*AppleSMCClient\s*,", source)


def test_smc_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_smc.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_smc.h"\nint dtv_smc_include_check(void) { return 0; }\n')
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


def test_smc_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_smc_host(tmp_path: Path) -> None:
    """The whole suite over the fake firmware and the fake fan, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_smc_host"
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


def test_smc_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_smc_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the board through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden
