"""Host tests for tools/gpu/metal/import.h: the plug-in's IOSurface-import decisions
(``dtvgpu_import=1``).

``import.h`` is pure C -- no Objective-C, nothing Darwin -- so the host tests it
(``tests/import_host.c``) rather than inferring it from a guest's log: the usage
gate (a render target and nothing that samples is imported; a surface that is
both sampled and drawn keeps today's copy) and the order of the pixels and the
seed at the end of a run (the pixels complete first, and only then may the
surface's seed move, or the kext's dtvPresent() skips the frame).
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
METAL_INC = ROOT / "tools" / "gpu" / "metal"
HOST_SOURCE = ROOT / "tests" / "import_host.c"

SUMMARY = re.compile(r"^(\d+) checks, 0 failed$", re.MULTILINE)


def compiler() -> str:
    for name in ("clang", "cc"):
        if shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_import_header_compiles_standalone_c11(tmp_path: Path) -> None:
    """import.h is self-contained pure C: one include and -Wall -Wextra -Werror."""
    cc = compiler()
    tu = tmp_path / "import_check.c"
    tu.write_text('#include "import.h"\nint rw_import_check(void) { return 0; }\n')
    obj = tmp_path / "import_check.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{METAL_INC}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def build(tmp_path: Path) -> Path:
    cc = compiler()
    binary = tmp_path / "import_host"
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
        f"-I{METAL_INC}",
        str(HOST_SOURCE),
        "-o",
        str(binary),
    ]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=120, check=False)
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    return binary


def test_import_host_checks(tmp_path: Path) -> None:
    binary = build(tmp_path)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120, check=False)
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    match = SUMMARY.search(ran.stdout)
    assert match is not None, out
    assert int(match.group(1)) >= 15, out


def test_import_decisions_were_checked(tmp_path: Path) -> None:
    """The gate and the order were exercised, not skipped."""
    binary = build(tmp_path)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    passed = {
        ln.removeprefix("PASS: ") for ln in ran.stdout.splitlines() if ln.startswith("PASS: ")
    }
    for check in (
        "usage: a render target alone is imported",
        "usage: a render target that is also shader-read is copied",
        "usage: unknown is copied",
        "order: no seed move before the pixels are complete",
        "order: the seed may move once the pixels are complete",
        "order: the seed does not move twice for one draw",
        "order: the next draw opens a new cycle",
    ):
        assert check in passed, check
