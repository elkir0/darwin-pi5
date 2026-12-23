"""Where a thread of a compute job is, in its grid and in its group (tests/guest/grid_guest.m).

The program is made for the board, where long grids are cut in parts by the kernel. Here it runs on
the Mac's own GPU, which says that the words it expects are Apple's, and over DtvMetalDevice.m on
softpipe: the last groups of a grid that its groups do not divide are smaller, and a thread there is
told the size of its group as it is and its index in that size. A kernel whose workgroups meet at a
barrier is not run as whole groups guarded on the thread count, which V3D's barrier does not come
back from (tests/test_air_grid.py says what is run instead): the cases here say that such a kernel
is told the same as on the Mac.

Skips without a Mac's GPU, the Metal toolchain, ninja or the read-only host build tree.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

GUEST = ak.ROOT / "tests" / "guest" / "grid_guest.m"
CASES = 25


def board_command() -> list[str]:
    """The command in the program's header, without its two last words."""
    line = re.search(r"\* +(xcrun .*?grid_guest\.m)", GUEST.read_text(encoding="utf-8"), re.S)[1]
    words = re.sub(r"\\\n \*", "", line).split()
    assert words[-2:] == ["grid_guest", "grid_guest.m"]
    return words[:-2]


def run(program: Path, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["sandbox-exec", "-p", ms.SANDBOX, str(program), *args],
        env={**os.environ, **ak.ALWAYS_ENV, "MESA_LOG_FILE": "/dev/null", **env},
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=600,
    )


def passed(done: subprocess.CompletedProcess[str]) -> None:
    lines = done.stdout.splitlines()
    wrong = [line for line in lines if not line.startswith("ok ")]
    assert wrong == [f"grid: {CASES} cases, 0 failed"], done.stderr[-3000:]
    assert done.returncode == 0


@pytest.fixture(scope="module")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_metal()
    out = tmp_path_factory.mktemp("metal_grid")
    return ms.build_program(out, ak.ROOT / "tests" / "metal_grid_host.m")


def test_what_is_expected_is_what_apples_gpu_does(tmp_path: Path) -> None:
    program = tmp_path / "grid_guest"
    words = [word if word != "arm64e" else "arm64" for word in board_command()]
    ms.command(*words, program, GUEST)
    done = run(program)
    if done.returncode == 3:
        pytest.skip("no Metal device")
    passed(done)


def test_the_driver_tells_the_same(driver: Path, tmp_path_factory: pytest.TempPathFactory) -> None:
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    passed(run(driver, "all", "8", RWA_SOFTWARE="1", TEST_AIR_LIBRARY=str(library)))


def test_the_program_for_the_board(tmp_path: Path) -> None:
    """It builds as its header says, for the board's architecture and system."""
    ms.command(*board_command(), tmp_path / "grid_guest", GUEST)
    done = subprocess.run(
        ["otool", "-hv", "-l", str(tmp_path / "grid_guest")],
        capture_output=True,
        text=True,
        check=True,
    )
    assert re.search(r"ARM64 +E ", done.stdout)
    assert re.search(r"minos 13\.0", done.stdout)
