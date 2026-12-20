"""The kernel's FJCVTZS (kernel patch 0187) against the instruction of the Mac that runs the tests.

JavaScriptCore runs fjcvtzs with no feature check and the Pi 5's Cortex-A76 does not have it, so the
kernel computes it (osfmk/arm64/dtv_jscvt.h, integers only). Every exponent with the fractions
where a rounding can go wrong, the limits of a 32-bit integer and four million random doubles: the
result, the Z flag and the cumulative exception bits are those of the hardware.
"""

from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "third_party" / "xnu" / "osfmk" / "arm64" / "dtv_jscvt.h"


def test_fjcvtzs_is_the_hardwares(tmp_path: Path) -> None:
    cc = shutil.which("clang")
    if cc is None or platform.machine() != "arm64":
        pytest.skip("needs clang and an arm64 machine that has FJCVTZS")
    if not HEADER.exists():
        pytest.skip("third_party/xnu is not there, or without patch 0187")
    if platform.system() == "Darwin":
        has = subprocess.run(
            ["sysctl", "-n", "hw.optional.arm.FEAT_JSCVT"],
            capture_output=True,
            text=True,
            check=False,
        )
        if has.stdout.strip() != "1":
            pytest.skip("this Mac says it has no FEAT_JSCVT")
    binary = tmp_path / "jscvt"
    built = subprocess.run(
        [
            cc,
            "-std=gnu11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{HEADER.parent}",
            str(ROOT / "tests" / "jscvt_host.c"),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=120)
    assert ran.returncode == 0, ran.stdout
    match = re.fullmatch(r"(\d+) checks, 0 failed", ran.stdout.strip().splitlines()[-1])
    assert match is not None and int(match.group(1)) > 9_000_000, ran.stdout
