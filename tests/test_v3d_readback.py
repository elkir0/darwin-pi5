"""A tiled texture read back byte for byte, whole and in random boxes (mesa-patches/0023).

Runs ``tests/v3d_readback_host.c`` against ``build/gpu/host-v3d/libdtv-air.dylib``, Mesa's v3d
driver over a fake kernel.  Skips when that library has not been built
(``bash scripts/build-mesa.sh --host-v3d``).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
LIBRARY = ROOT / "build" / "gpu" / "host-v3d" / "libdtv-air.dylib"


@pytest.fixture(autouse=True, params=["0", "2"], ids=["no-queue", "queue"])
def kernel_queue(request: pytest.FixtureRequest, monkeypatch: pytest.MonkeyPatch) -> None:
    """Everything here is the same with the kernel's queue of jobs (tests/test_v3d_queue.py)."""
    monkeypatch.setenv("DTV_FAKE_QUEUE", request.param)


@pytest.mark.skipif(not LIBRARY.exists(), reason="build-mesa.sh --host-v3d has not run")
def test_a_texture_reads_back_byte_for_byte(tmp_path: Path) -> None:
    program = tmp_path / "readback"
    build = [
        "xcrun",
        "--sdk",
        "macosx",
        "clang",
        "-O1",
        "-g",
        "-Wall",
        "-Werror",
        f"-I{ROOT / 'tools/gpu/air'}",
        str(ROOT / "tests/v3d_readback_host.c"),
        str(LIBRARY),
        "-Wl,-headerpad_max_install_names",
        "-o",
        str(program),
    ]
    subprocess.run(build, check=True)
    names = subprocess.run(
        ["otool", "-D", str(LIBRARY)], check=True, capture_output=True, text=True
    ).stdout.split()
    subprocess.run(["install_name_tool", "-change", names[-1], str(LIBRARY), str(program)])
    subprocess.run(["codesign", "-f", "-s", "-", str(program)], check=True)
    out = subprocess.run([str(program)], capture_output=True, text=True, timeout=120)
    assert out.returncode == 0, out.stdout + out.stderr
    assert "35 textures, 0 wrong" in out.stdout
