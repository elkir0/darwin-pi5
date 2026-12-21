"""The four small faults Project Malum's AIR unit-test shaders found in the translator
(build/ref-cases/RAPPORT.md, rows 5, 7, 8; Project Malum commit 94f0eb9, MIT).

1. ``[[front_facing]]`` taken as an 8-bit integer (facing_i8.ll): the system value is a
   1-bit boolean in NIR, and widening it must go through b2i8, not u2u8 -- u2u8 of a
   boolean asserts in the V3D compiler (nir_to_vir.c:1691). Checked by compiling the
   fragment on host-v3d, where the assertions are on; softpipe is lenient and only
   checks that the draw runs.

2. A local array of pointers mixing two memories (parr_mixed.ll): one alloca holding
   both a device and a threadgroup pointer, read back at a run-time index, cannot be
   told apart by the load and reads the wrong buffer. Refused with a sentence.
   parr_device.ll (one memory) and parr_two_kinds.ll (two arrays, one memory each)
   must keep compiling and running.

3. A draw with clear_color set cleared all eight colour targets (PIPE_CLEAR_COLOR),
   and the V3D's render-cache flush asserts !stores_pending on an unbound one
   (v3dx_rcl.c:323). Only the bound targets are cleared now; the draw harness's
   --no-clear workaround (tests/air_draw_host.c) is no longer needed for one target.

4. madsat on 64 bits is implemented (air_intrinsics.c, mad_saturated) and tested in
   tests/test_air_int64.py.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

ROOT = Path(__file__).resolve().parents[1]
FIXTURE_DIR = ROOT / "tools" / "gpu" / "air" / "tests"
HOST_TEST_BIN = ak.HOST_DIR / "air_metal_test"
DRAW_HARNESS_SRC = ROOT / "tests" / "air_draw_host.c"

RGBA32_FLOAT = 125
RGBA16_FLOAT = 115

BUILD_HINT = "host air_metal_test not built; run: bash scripts/build-mesa.sh --host"


def _find_llvm_as() -> str | None:
    found = shutil.which("llvm-as")
    if found:
        return found
    for candidate in (
        Path("/opt/homebrew/opt/llvm/bin/llvm-as"),
        Path("/opt/homebrew/opt/llvm@22/bin/llvm-as"),
        Path("/usr/local/opt/llvm/bin/llvm-as"),
    ):
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    opt_root = Path("/opt/homebrew/opt")
    if opt_root.is_dir():
        for p in sorted(opt_root.glob("llvm@*/bin/llvm-as"), reverse=True):
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
    return None


def _assemble(llvm_as: str, name: str, out_dir: Path) -> Path:
    src = FIXTURE_DIR / f"{name}.ll"
    assert src.is_file(), f"missing AIR test fixture: {src}"
    dst = out_dir / f"{name}.bc"
    res = subprocess.run(
        [llvm_as, "-o", str(dst), str(src)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    assert res.returncode == 0, f"llvm-as failed on {src.name}:\n{res.stderr}"
    return dst


def _run_host_test(args: list[str]) -> subprocess.CompletedProcess[str]:
    env = {**os.environ, "RWA_SOFTWARE": "1", "NIR_DEBUG": "novalidate"}
    return subprocess.run(
        [str(HOST_TEST_BIN), *args],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )


def _v3d_env() -> dict[str, str]:
    """The environment for a host-v3d run: no RWA_*/MESA_*/V3D_*/NIR_* inheritance."""
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    env["NIR_DEBUG"] = "novalidate"
    return env


@pytest.fixture(scope="module")
def llvm_as_bin() -> str:
    tool = _find_llvm_as()
    if tool is None:
        pytest.skip("llvm-as not found in PATH or /opt/homebrew/opt/llvm*")
    return tool


# -- fault 2: the pointer arrays ---------------------------------------------------


@pytest.mark.skipif(not HOST_TEST_BIN.is_file(), reason=BUILD_HINT)
def test_ptr_array_one_memory_compiles(llvm_as_bin: str, tmp_path: Path) -> None:
    """parr_device.ll: one array of device pointers, read at a run-time index. Runs."""
    bc = _assemble(llvm_as_bin, "parr_device", tmp_path)
    res = _run_host_test([str(bc), "parr_device"])
    assert res.returncode == 0, res.stdout + res.stderr
    assert "dispatched" in res.stdout, res.stdout + res.stderr


@pytest.mark.skipif(not HOST_TEST_BIN.is_file(), reason=BUILD_HINT)
def test_ptr_array_two_arrays_one_memory_each_compiles(llvm_as_bin: str, tmp_path: Path) -> None:
    """parr_two_kinds.ll: two arrays, one of device and one of threadgroup pointers.

    Each array holds one memory only, so each load can choose; must keep running.
    """
    bc = _assemble(llvm_as_bin, "parr_two_kinds", tmp_path)
    res = _run_host_test([str(bc), "parr_two_kinds"])
    assert res.returncode == 0, res.stdout + res.stderr
    assert "dispatched" in res.stdout, res.stdout + res.stderr


@pytest.mark.skipif(not HOST_TEST_BIN.is_file(), reason=BUILD_HINT)
def test_ptr_array_mixed_memories_refused(llvm_as_bin: str, tmp_path: Path) -> None:
    """parr_mixed.ll: ONE array holding both a device and a threadgroup pointer.

    A load back at a run-time index cannot tell which memory the index picks and
    reads the wrong buffer; the translator must refuse it with a sentence.
    """
    bc = _assemble(llvm_as_bin, "parr_mixed", tmp_path)
    res = _run_host_test([str(bc), "parr_mixed"])
    out = res.stdout + res.stderr
    assert res.returncode == 1, out
    assert "a local holding both threadgroup and other pointers" in out, out


# -- fault 1: front_facing as an 8-bit value ---------------------------------------


@pytest.mark.skipif(not HOST_TEST_BIN.is_file(), reason=BUILD_HINT)
def test_front_facing_i8_draws_on_softpipe(llvm_as_bin: str, tmp_path: Path) -> None:
    """facing_i8.ll on softpipe: the draw runs (softpipe is lenient about u2u8 of a
    boolean; the assertion is the V3D compiler's, checked on host-v3d below)."""
    bc = _assemble(llvm_as_bin, "facing_i8", tmp_path)
    res = _run_host_test(["--draw", str(bc), "facing_i8", str(RGBA32_FLOAT)])
    assert res.returncode == 0, res.stdout + res.stderr
    assert "drew a" in res.stdout, res.stdout + res.stderr


def test_front_facing_i8_compiles_on_v3d(llvm_as_bin: str, tmp_path: Path) -> None:
    """facing_i8.ll on host-v3d: the V3D compiler asserts on u2u8 of a 1-bit boolean
    (nir_to_vir.c:1691) in builds with assertions. With the b2i8 fix it compiles.

    Uses the kernel harness against the V3D dylib: the fragment stage is compiled as
    part of pipeline creation, which is where the assertion fired.
    """
    ak.require_v3d()
    bc = _assemble(llvm_as_bin, "facing_i8", tmp_path)
    harness_dir = tmp_path / "harness"
    harness_dir.mkdir(exist_ok=True)
    harness = ak.build_harness(ak.V3D_DYLIB, harness_dir, DRAW_HARNESS_SRC)
    # The draw harness needs a vertex stage too; use the same fragment as both is
    # not possible, so compile a trivial vertex stage from Metal source.
    ak.require_metal()
    vs_src = """
#include <metal_stdlib>
using namespace metal;
vertex float4 vs_trivial(uint vid [[vertex_id]]) {
    const float2 p[4] = {float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1)};
    return float4(p[vid & 3], 0.5, 1.0);
}
"""
    out = tmp_path / "vs"
    out.mkdir(exist_ok=True)
    metallib = ak.compile_metal(vs_src, out, "vs")
    modules = ak.cut_bitcode(metallib, out)
    vertices = tmp_path / "vertices.bin"
    vertices.write_bytes(bytes(128))
    pixel_out = tmp_path / "out.bin"
    env = _v3d_env()
    done = subprocess.run(
        [
            str(harness),
            "--no-clear",
            str(modules["vs_trivial"]),
            "vs_trivial",
            str(bc),
            "facing_i8",
            "31",
            str(vertices),
            "32",
            str(RGBA16_FLOAT),
            str(pixel_out),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-4000:]


# -- fault 3: clear only the bound colour targets -----------------------------------


def test_clear_with_one_bound_target_on_v3d(llvm_as_bin: str, tmp_path: Path) -> None:
    """A draw with clear_color set and ONE bound colour target on host-v3d.

    Before the fix the draw path built PIPE_CLEAR_COLOR (all eight targets) and the
    V3D's render-cache flush asserted !stores_pending (v3dx_rcl.c:323) on the seven
    unbound ones -- which is why tests/air_draw_host.c has a --no-clear workaround.
    With the fix only the bound target is cleared and the draw succeeds without
    --no-clear.
    """
    ak.require_v3d()
    ak.require_metal()
    harness_dir = tmp_path / "harness"
    harness_dir.mkdir(exist_ok=True)
    harness = ak.build_harness(ak.V3D_DYLIB, harness_dir, DRAW_HARNESS_SRC)
    src = """
#include <metal_stdlib>
using namespace metal;
vertex float4 vs_quad(uint vid [[vertex_id]]) {
    const float2 p[4] = {float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1)};
    return float4(p[vid & 3], 0.5, 1.0);
}
fragment float4 fs_red() { return float4(1.0, 0.0, 0.0, 1.0); }
"""
    out = tmp_path / "shaders"
    out.mkdir(exist_ok=True)
    modules = ak.cut_bitcode(ak.compile_metal(src, out, "clear_test"), out)
    vertices = tmp_path / "vertices.bin"
    vertices.write_bytes(bytes(128))
    pixel_out = tmp_path / "out.bin"
    env = _v3d_env()
    # NO --no-clear: the clear_color path is what this tests.
    done = subprocess.run(
        [
            str(harness),
            str(modules["vs_quad"]),
            "vs_quad",
            str(modules["fs_red"]),
            "fs_red",
            "31",
            str(vertices),
            "32",
            str(RGBA16_FLOAT),
            str(pixel_out),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-4000:]
