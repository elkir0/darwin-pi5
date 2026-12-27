"""Host tests for the macOS 27.2.1 IO80211Family / WCL wire layouts (``dtv_wcl.c``).

``tests/wcl_host.c`` includes ``dtv_wcl.c`` itself and runs it on the host under ASan and UBSan:
hand-computed golden wire bytes for every structure and event, boundary checks on every untrusted
input (sizes off by one, oversized counts, SSID and IE limits, capacity one short, candidate
limits, key lengths, chanspecs across 20/40/80 MHz in both bands, channel lists with duplicates
and wide entries, include/exclude flags and country matching), and a 200,000-buffer fixed-seed
fuzz loop over every reader and accessor in exact-sized heap buffers.

The core must also compile alone, strictly, as C11, and its header alone in C11 and C++17.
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
CORE_C = KEXT / "dtv_wcl.c"
CORE_H = KEXT / "dtv_wcl.h"
HOST_SOURCE = ROOT / "tests" / "wcl_host.c"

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
    "== card capabilities and driver availability",
    "== chanspecs (20/40/80 MHz in 2.4 and 5 GHz) and channel data",
    "== channel list parsing, per_chan_info flags, country, supported channels",
    "== scan request, channel selection, scan_wants, beacon_write, bss_info",
    "== the names that a scan asks for, a network that hides its own",
    "== a network of WPA3 and WPA2, shown as one of WPA2",
    "== WPA3 that does not work leaves WPA2 its place",
    "== join request, candidates, embedded PMK, setCIPHER_KEY",
    "== the secret of a join, once the card does WPA3",
    "== association, set_ssid, connect, link_status and deauth events",
    "== rate decode, rate/mcs/vht/rssi/lqm/traffic/extended_bss",
    "== fuzz: 200000 buffers over every reader and accessor",
]

RUN_TIMEOUT_S = 20


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_core_compiles_standalone_with_strict_warnings(tmp_path: Path) -> None:
    """The core alone, C11, with no kernel header."""
    cc = compiler()
    obj = tmp_path / "dtv_wcl.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{KEXT}",
            "-c",
            str(CORE_C),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_core_header_compiles_alone(tmp_path: Path) -> None:
    """The contract alone, in C11 and in C++17, with no kernel header."""
    cc = compiler()
    for std, name in (("c11", "h_c.c"), ("c++17", "h_cpp.cpp")):
        tu = tmp_path / name
        tu.write_text(
            '#include "dtv_wcl.h"\n'
            "int dtv_wcl_header_alone(void) { return (int)DTV_WCL_SCAN_BYTES; }\n"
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


def test_wcl_host_suite(tmp_path: Path) -> None:
    cc = compiler()
    binary = tmp_path / "wcl_host"
    linked = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert linked.returncode == 0, linked.stderr.decode(errors="replace")
    assert b"warning" not in linked.stderr, linked.stderr.decode(errors="replace")

    ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "runtime error" not in stderr, stderr
    assert "AddressSanitizer" not in stderr, stderr

    lines = stdout.splitlines()
    assert lines, "the test printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, "\n".join(lines[-20:])
    checks = int(match.group(1))
    assert checks >= 300, checks

    seen = [ln for ln in lines if ln.startswith("== ")]
    assert seen == EXPECTED_CASES, seen
    assert not any(ln.startswith("FAIL") for ln in lines), "\n".join(
        ln for ln in lines if ln.startswith("FAIL")
    )
