"""Host tests for the PMIC RTC core, iokit/Kernel/arm/dtv_rtc.c.

``tests/rtc_host.c`` includes ``dtv_rtc.c`` itself and runs it over a fake
firmware (the GET/SET_RTC_REG property tags of Linux's rtc-rpi.c), strict on
what the brief forbids: the core must never write any register but RTC_TIME
(the charge voltage of a battery is a safety matter, and the alarm can switch
the board on), never a time before the floor, and never more often than the
write policy allows.  The scenarios cover the reads, the write limiter (first
write, debounce within the minute, a real step, after the window), the floor
and ten-year validity bounds, a firmware error, and bad arguments.

The test skips when ``third_party/xnu/iokit/Kernel/arm/dtv_rtc.c`` is absent:
the checkout may be without the dtv patches.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "third_party" / "xnu"
XNU_ARM = XNU / "iokit" / "Kernel" / "arm"
CORE_C = XNU_ARM / "dtv_rtc.c"
CORE_H = XNU_ARM / "dtv_rtc.h"
HOST_SOURCE = ROOT / "tests" / "rtc_host.c"

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-DDARWIN_TV_KEXT_ABI_MACOSX=1",
]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def core_skip_reason() -> str | None:
    if not CORE_C.is_file() or not CORE_H.is_file():
        return f"{CORE_C.relative_to(ROOT)} is absent: third_party/xnu is not fetched"
    text = CORE_C.read_text(errors="replace")
    if "dtv_rtc_write_time" not in text:
        return f"{CORE_C.relative_to(ROOT)} has no dtv_rtc_write_time: without the dtv patches"
    return None


_SKIP = core_skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def test_rtc_host(tmp_path: Path) -> None:
    cc = compiler()
    binary = tmp_path / "rtc_host"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{XNU_ARM}",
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

    lines = stdout.splitlines()
    assert lines, "host harness printed nothing"
    match = re.fullmatch(r"(\d+) checks, (\d+) failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(2)) == 0, stdout
    checks = int(match.group(1))
    assert checks >= 40, checks

    failed = [ln for ln in lines if ln.startswith("FAIL")]
    assert not failed, failed
