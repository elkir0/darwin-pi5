"""Host tests for the WPA2-PSK supplicant core of kexts/DtvGraphics (``dtv_wpa2.c``).

``tests/wpa2_host.c`` includes ``dtv_wpa2.c`` itself and runs it on the host under ASan and
UBSan: the primitives against the published vectors (RFC 3174 for SHA-1, RFC 2202 for
HMAC-SHA1, FIPS-197 for AES-128, RFC 3394 for the key unwrap, and the PRF/PMK of IEEE 802.11
with the passphrase "password" and the SSID "IEEE", the PMK computed in the test with its own
HMAC), then a full four-way and group handshake against an authenticator written for the test
-- its own AES-128 encrypt, its own HMAC-SHA1, its own key wrap, none of them the core's
functions -- and each refusal: a replay counter that goes backward, an M3 whose ANonce differs
from M1's, a bad MIC, a retransmitted M3 (the KRACK: answered, not installed again), a
retransmitted G1 (dropped), the random source that fails, hostile frames (short, long, wrong
lengths), and a fuzz loop of 200,000 frames from a fixed seed over the parser.

The core must also compile alone, strictly, as C11, and its header alone in C and in C++.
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
CORE_C = KEXT / "dtv_wpa2.c"
CORE_H = KEXT / "dtv_wpa2.h"
HOST_SOURCE = ROOT / "tests" / "wpa2_host.c"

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
    "== SHA-1 (RFC 3174)",
    "== HMAC-SHA1 (RFC 2202)",
    "== AES-128 decryption (FIPS-197)",
    "== AES key unwrap (RFC 3394)",
    '== PRF-384 and PMK (IEEE 802.11, "password"/"IEEE")',
    "== the full handshake: M1, M2, M3, M4, G1, G2",
    "== a retransmitted M3: answered, not installed again (KRACK)",
    "== a replay counter that goes backward: refused",
    "== an M3 whose ANonce differs from M1's: refused",
    "== a bad MIC: MIC_FAILURE",
    "== a retransmitted G1: dropped",
    "== the random source fails: the supplicant stays unarmed",
    "== a forged M1, then the old handshake again: no key is set twice",
    "== an M3 whose RSN element is not the beacon's: refused",
    "== the element of the request as the firmware sent it: M2 repeats it, until the first M2 only",
    "== a new handshake with the same GTK: a new pairwise key, the GTK left alone",
    "== a GTK of another length, or with the pairwise key's id: not taken",
    '== 600 group keys: the index never says "set nothing"',
    "== a bad MIC once the keys are set, and no entropy for a new handshake",
    "== key delay: 150 ms wait, exact deadline, and M3 repeated 1, 3 and 10 times",
    "== key delay: disconnect or new join during the wait forgets the keys",
    "== hostile frames: short, long, wrong lengths",
    "== fuzz: 200000 frames over the parser",
]

RUN_TIMEOUT_S = 120


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_core_compiles_standalone_with_strict_warnings(tmp_path: Path) -> None:
    """The core alone, C11, with no kernel header."""
    cc = compiler()
    tu = tmp_path / "core_alone.c"
    tu.write_text('#include "dtv_wpa2.c"\nint dtv_wpa2_core_alone(void) { return 0; }\n')
    obj = tmp_path / "core_alone.o"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", "-c", str(tu), "-o", str(obj)],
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
            '#include "dtv_wpa2.h"\n'
            "int dtv_wpa2_header_alone(void) { return DTV_WPA2_PMK_BYTES; }\n"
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


def test_wpa2_over_the_authenticator(tmp_path: Path) -> None:
    cc = compiler()
    binary = tmp_path / "wpa2_host"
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
    assert checks >= 200000, checks

    seen = [ln for ln in lines if ln.startswith("== ")]
    assert seen == EXPECTED_CASES, seen
    assert not any(ln.startswith("FAIL") for ln in lines), "\n".join(
        ln for ln in lines if ln.startswith("FAIL")
    )
