"""Host checks for ``tools/gpu/metal/ctrace.h``, the arithmetic behind ``dtvmetal_ctrace=N``.

Compiles ``tests/ctrace_host.c`` with the host compiler under ASan and UBSan, runs it, and
checks exit status 0 and ``^\\d+ checks, 0 failed$`` with at least 20 checks. The header is
pure C on purpose, so that what a trace line says about a texture can be checked here rather
than inferred from a guest's log.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "ctrace_host.c"
CTRACE_INC = ROOT / "tools" / "gpu" / "metal"

SUMMARY = re.compile(r"^(\d+) checks, 0 failed$", re.MULTILINE)


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build(tmp_path: Path) -> Path:
    cc = compiler()
    binary = tmp_path / "ctrace_host"
    cmd = [
        cc,
        "-std=c11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        f"-I{CTRACE_INC}",
        str(HOST_SOURCE),
        "-o",
        str(binary),
    ]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=120, check=False)
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    return binary


def test_ctrace_host_checks(tmp_path: Path) -> None:
    binary = build(tmp_path)
    scratch = tmp_path / "dtvmetal-dtrace"
    scratch.mkdir()
    ran = subprocess.run(
        [str(binary), str(scratch)], capture_output=True, text=True, timeout=60, check=False
    )
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    match = SUMMARY.search(ran.stdout)
    assert match is not None, out
    assert int(match.group(1)) >= 20, out
