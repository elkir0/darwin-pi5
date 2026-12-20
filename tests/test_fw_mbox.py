"""Host tests for the VideoCore property mailbox core, iokit/Kernel/arm/dtv_fw_mbox.c.

``tests/fw_mbox_host.c`` includes ``dtv_fw_mbox.c`` itself and runs it over a
fake mailbox (the four registers, a TX FIFO that can be full, an RX FIFO, and
a scripted firmware), strict on what the real firmware refuses: a malformed
packet, a write to the DMA buffer after the request was sent, an answer whose
channel or buffer address does not match the word sent.  The scenarios cover
a full TX FIFO, an empty RX FIFO, an answer on another channel, an answer on
another buffer address, an error status, a short answer, a late answer
drained at the start of the next call, bad arguments, and a bad DMA buffer.

The test skips when ``third_party/xnu/iokit/Kernel/arm/dtv_fw_mbox.c`` is
absent: the checkout may be without the dtv patches.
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
CORE_C = XNU_ARM / "dtv_fw_mbox.c"
CORE_H = XNU_ARM / "dtv_fw_mbox.h"
HOST_SOURCE = ROOT / "tests" / "fw_mbox_host.c"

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
    if "dtv_fw_mbox_property" not in text:
        return f"{CORE_C.relative_to(ROOT)} has no dtv_fw_mbox_property: without the dtv patches"
    return None


_SKIP = core_skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def test_fw_mbox_host(tmp_path: Path) -> None:
    cc = compiler()
    binary = tmp_path / "fw_mbox_host"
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

    # No FAIL line anywhere.
    failed = [ln for ln in lines if ln.startswith("FAIL")]
    assert not failed, failed
