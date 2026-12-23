"""The surfaces of a screen recording, as WindowServer draws into them.

A recording that keeps its colour as luma and chroma (``420v`` and the formats beside it) has two
planes. SkyLight draws into them in two ways: a texture on each plane and one pipeline with two
colour attachments, or, on a device that says YES to ``-supportsYCBCRFormats12``, one texture on
both planes, of a private pixel format, which takes RGB (boot-arg ``dtvmetal_ycbcr=1``,
``tools/gpu/metal/ycbcr_target.h``).

``tests/guest/ycbcr_guest.m`` does both and works out the samples it expects. It is made to be run
on the board; here it runs on this Mac's own GPU, which shows that it expects what Apple's GPUs do,
and through ``DtvMetalDevice.m`` over softpipe (``tests/metal_ycbcr_host.m``), in each of the ways
the driver runs its command buffers and takes a surface.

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

GUEST = ak.ROOT / "tests" / "guest" / "ycbcr_guest.m"
CLANG = ("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc")
ON = "dtvmetal_ycbcr=1"
# the ways of running a command buffer, and of taking a surface; the board has the fourth
MODES = {
    "waited": {},
    "async": {"TEST_BOOT_ARGS": "dtvmetal_async=1"},
    "gpuout": {"TEST_BOOT_ARGS": "dtvmetal_gpuout=1"},
    "fence": {
        "TEST_BOOT_ARGS": "dtvmetal_async=2 dtvmetal_fence=1 dtvmetal_gpuout=1 dtvgpu_import=1",
        "TEST_QUEUE": "1",
    },
    "import": {"TEST_BOOT_ARGS": "dtvgpu_import=2 dtvmetal_gpuout=1"},
}
PLANES, TARGETS, REFUSED = 88, 384, 5


def frameworks(*names: str) -> list[str]:
    return [word for name in names for word in ("-framework", name)]


@pytest.fixture(scope="module")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The guest program over the plug-in's sources."""
    ak.require_metal()
    out = tmp_path_factory.mktemp("metal_ycbcr")
    return ms.build_program(out, ak.ROOT / "tests" / "metal_ycbcr_host.m")


@pytest.fixture(scope="module")
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")


def run(program: Path, what: str, **env: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["sandbox-exec", "-p", ms.SANDBOX, str(program), what],
        env={**os.environ, **ak.ALWAYS_ENV, "MESA_LOG_FILE": "/dev/null", **env},
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=600,
    )


def passed(done: subprocess.CompletedProcess[str], count: int) -> None:
    lines = done.stdout.splitlines()
    wrong = [line for line in lines if not line.startswith("ok ")]
    assert done.returncode == 0, "\n".join(wrong[:20]) + done.stderr[-3000:]
    assert wrong == [f"ycbcr: {count} cases, 0 failed"]


def ours(
    driver: Path, library: Path, what: str, mode: str = "waited", extra: str = ON
) -> subprocess.CompletedProcess[str]:
    env = MODES[mode]
    boot = f"{env.get('TEST_BOOT_ARGS', '')} {extra}".strip()
    return run(
        driver,
        what,
        **{**env, "TEST_BOOT_ARGS": boot, "RWA_SOFTWARE": "1", "TEST_AIR_LIBRARY": str(library)},
    )


def test_what_is_expected_is_what_apples_gpu_does(tmp_path: Path) -> None:
    program = tmp_path / "ycbcr_guest"
    ms.command(
        *(*CLANG, "-O2", "-Wall", "-Wextra", "-Werror", GUEST, "-o", program),
        *frameworks("Foundation", "IOSurface", "Metal"),
    )
    planes = run(program, "planes")
    if planes.returncode == 3:
        pytest.skip("no Metal device")
    passed(planes, PLANES)
    targets = run(program, "targets")
    if "skipped" in targets.stdout:
        pytest.skip("this Mac's GPU has no targets of two planes")
    # (it is not asked for the odd sizes, for samples of any value or for surfaces to refuse)
    count = int(re.search(r"ycbcr: (\d+) cases", targets.stdout)[1])
    assert count >= 280
    passed(targets, count)


@pytest.mark.parametrize("mode", MODES)
def test_luma_and_chroma_drawn_at_once(driver: Path, library: Path, mode: str) -> None:
    done = ours(driver, library, "planes", mode, extra="")
    passed(done, PLANES)
    # two planes have no pixel in common: neither is written back for the other to be drawn into
    assert "goes on with another" not in done.stderr


@pytest.mark.parametrize("mode", MODES)
def test_both_planes_as_one_target(driver: Path, library: Path, mode: str) -> None:
    done = ours(driver, library, "targets", mode)
    passed(done, TARGETS)
    assert "goes on with another" not in done.stderr
    assert "misses a pass" not in done.stderr


def test_a_surface_that_cannot_be_a_target(driver: Path, library: Path) -> None:
    done = ours(driver, library, "refused")
    passed(done, REFUSED)
    said = [line for line in done.stderr.splitlines() if "nothing will be drawn into" in line]
    assert "a surface 'BGRA' of 0 planes is not one of format 500" in said[0]
    assert "misses a pass" in done.stderr


def test_what_a_target_loads_stores_and_keeps(driver: Path, library: Path) -> None:
    done = ours(driver, library, "driver")
    assert done.returncode == 0, done.stdout + done.stderr[-3000:]
    assert done.stdout.splitlines()[-1] == "ycbcr: 18 cases, 0 failed"


@pytest.mark.parametrize("extra", ["", "dtvmetal_ycbcr=0", "xdtvmetal_ycbcr=1"])
def test_off_there_is_nothing_new(driver: Path, library: Path, extra: str) -> None:
    done = ours(driver, library, "off", extra=extra)
    passed(done, 25)
    assert "dtvmetal_ycbcr" not in done.stderr and "recording" not in done.stderr
    skipped = ours(driver, library, "targets", extra=extra)
    assert skipped.stdout.startswith("skipped: ")


def test_v3d_takes_the_shaders(driver: Path) -> None:
    """Over the build for V3D, whose kernel here draws nothing: every draw is made all the same."""
    ak.require_v3d()
    done = run(driver, "targets", TEST_BOOT_ARGS=ON, TEST_AIR_LIBRARY=str(ak.V3D_DYLIB))
    assert f"ycbcr: {TARGETS} cases" in done.stdout, done.stderr[-3000:]
    for wrong in ("is refused", "misses a pass", "did not finish", "skipped", "failed: "):
        assert wrong not in done.stderr, done.stderr[-3000:]


def test_the_program_for_the_board(tmp_path: Path) -> None:
    """It builds as its header says, for the board's architecture and system."""
    text = GUEST.read_text(encoding="utf-8")
    line = re.search(r"\* +(xcrun .*?ycbcr_guest\.m)", text, re.S)[1]
    words = re.sub(r"\\\n \*", "", line).split()
    assert words[-1] == "ycbcr_guest.m"
    ms.command(*words[:-2], tmp_path / "ycbcr_guest", GUEST)
    done = subprocess.run(
        ["otool", "-hv", "-l", str(tmp_path / "ycbcr_guest")],
        capture_output=True,
        text=True,
        check=True,
    )
    assert re.search(r"ARM64 +E ", done.stdout)
    assert re.search(r"minos 13\.0", done.stdout)
