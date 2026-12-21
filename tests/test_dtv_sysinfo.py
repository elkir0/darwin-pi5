"""The sysinfo core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_sysinfo.c`` and ``dtv_sysinfo.h`` are the core of ``DtvSysInfo``: the
gencmd request and its reply, ``parse_readmr``, the JEDEC vendor table, and the first lines of
a response made one line -- the pure parts of what System Information reads about the machine,
ported from Project Malum's ``sysinfo_pi5.cpp`` / ``sysinfo_pi5.hpp`` (MIT, ``b576465``), itself
ported from Pectin with permission.  The core reaches the firmware only through
``struct dtv_sysinfo_ops``; this test builds it unchanged with ``tests/dtv_sysinfo_host.c``
under AddressSanitizer and UndefinedBehaviorSanitizer, over a fake firmware.

The fake is strict: it fails the test on a tag that is not the gencmd tag, on a value buffer
that is not the 1024 bytes ``DtvPlatform.h`` allows at most, on a request whose status word is
not 0, on a command not NUL-terminated inside the value, on garbage in the value after the
command's NUL, and on a reply that does not fit.  The scenarios cover the gencmd request bytes,
``parse_readmr`` (decimal, hex, the last ``data:``, the 16-bit bound), the JEDEC vendor names
(Samsung 0x01, SK hynix 0x06, Micron 0xff -- verified against Malum's table -- and unlisted ids
such as 0x13, which get no guessed name), ``read_mr`` over the fake (a good reply, 0x13, a
value above 0xff, an ``error=`` reply, an empty reply, a nonzero status word, a refused call,
an answer never written), ``gencmd_line`` (the first N lines, the ``Copyright`` line dropped,
whitespace collapsed, every refusal), and ``one_line`` directly.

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
CORE_C = KEXT / "dtv_sysinfo.c"
CORE_H = KEXT / "dtv_sysinfo.h"
HOST_SOURCE = ROOT / "tests" / "dtv_sysinfo_host.c"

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

# The scenarios tests/dtv_sysinfo_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_gencmd_request_bytes",
    "test_parse_readmr",
    "test_jedec_vendor_names",
    "test_read_mr",
    "test_gencmd_line",
    "test_one_line",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 114


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_sysinfo_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_sysinfo.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_sysinfo.h"\nint dtv_sysinfo_include_check(void) { return 0; }\n')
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


def test_sysinfo_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_sysinfo_host(tmp_path: Path) -> None:
    """The whole suite over the fake firmware, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_sysinfo_host"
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


def test_sysinfo_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_sysinfo_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the firmware through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        code = re.sub(r"//.*", "", code)
        assert forbidden not in code, forbidden
