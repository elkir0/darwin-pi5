"""The kernel's FRINTTS (osfmk/arm64/dtv_frintts.h) against the instructions of the Mac it runs on.

WebKit's JavaScript JIT emits frint32z with no feature check and the Pi 5's Cortex-A76 does not
have FEAT_FRINTTS, so the kernel computes the four scalar forms in integers (the hook in
osfmk/arm64/sleh.c, next to the FJCVTZS one). Every exponent with the fractions where a rounding
or a limit can go wrong, the bounds of a signed 32- and 64-bit integer and their neighbours, and
two million random bit patterns per width, each against the four forms under the four rounding
modes with FPCR.FZ off and on: the result bits and the cumulative exception bits are those of the
hardware. Skipped on a host without FEAT_FRINTTS.
"""

from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "third_party" / "xnu" / "osfmk" / "arm64" / "dtv_frintts.h"


def test_frintts_is_the_hardwares(tmp_path: Path) -> None:
    cc = shutil.which("clang")
    if cc is None or platform.machine() != "arm64":
        pytest.skip("needs clang and an arm64 machine that has FEAT_FRINTTS")
    if not HEADER.exists():
        pytest.skip("third_party/xnu is not there, or without the FRINTTS emulation")
    if platform.system() == "Darwin":
        has = subprocess.run(
            ["sysctl", "-n", "hw.optional.arm.FEAT_FRINTTS"],
            capture_output=True,
            text=True,
            check=False,
        )
        if has.stdout.strip() != "1":
            pytest.skip("this Mac says it has no FEAT_FRINTTS")
    binary = tmp_path / "frintts"
    built = subprocess.run(
        [
            cc,
            "-std=gnu11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-march=armv8.5-a",
            f"-I{HEADER.parent}",
            str(ROOT / "tests" / "frintts_host.c"),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=180)
    assert ran.returncode == 0, ran.stdout
    match = re.fullmatch(r"(\d+) checks, 0 failed", ran.stdout.strip().splitlines()[-1])
    # the edges alone are 36.7M checks; the two million random patterns per width add 128M
    assert match is not None and int(match.group(1)) > 160_000_000, ran.stdout
