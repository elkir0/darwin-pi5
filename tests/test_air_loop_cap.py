"""The iteration cap of ``air_cap_loops`` (tools/gpu/air/air_to_nir.c) spares bounded loops.

Every loop of a render stage gets an iteration cap, because a loop whose trip count comes
out of a buffer never ends when that count is wrong and stops the whole GPU. The cap also
landed on loops whose trip count is a constant, and there it cost the unrolling: the cap's
break is a second exit beside the loop's own test, Mesa's loop analysis cannot compute the
trip count of one exit made of two conditions, and ``nir_opt_loop_unroll`` leaves the loop
rolled. The default now leaves uncapped a loop whose ``max_trip_count`` the analysis proves
non-zero and at most the limit; an explicit ``AIR_LOOP_CAP=N`` keeps the old behaviour and
caps every loop at N, which is what these tests compare against.

The shaders are the ``caploop_*.ll`` fixtures of tools/gpu/air/tests/, assembled here and
packed into a .metallib, drawn by ``build/gpu/host-v3d/v3d-dryrun`` with
``V3D_DEBUG=shaderdb``: one line per shader, instructions and loops among them. Skips when
the program has not been built (``bash scripts/build-mesa.sh --host-v3d``) or when llvm-as
is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

ROOT = Path(__file__).resolve().parents[1]
DRYRUN = ROOT / "build" / "gpu" / "host-v3d" / "v3d-dryrun"
CHESS = Path("/System/Applications/Chess.app/Contents/Resources/default.metallib")

BUILD_HINT = "v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d"

pytestmark = pytest.mark.skipif(not DRYRUN.is_file(), reason=BUILD_HINT)

# "SHADER-DB-fsChess - MESA_SHADER_FRAGMENT shader: 267 inst, 4 threads, 3 loops, ..."
SHADER_DB = re.compile(
    r"SHADER-DB-(?P<name>\S+) - (?P<stage>\S+) shader: "
    r"(?P<inst>\d+) inst, \d+ threads, (?P<loops>\d+) loops,"
)


def dryrun(
    library: Path, vertex: str, fragment: str, *args: str, cap: str | None = None
) -> dict[str, tuple[int, int]]:
    """One draw; {fragment function: (instructions, loops)} from the shader-db lines.

    `cap` sets AIR_LOOP_CAP; None leaves it unset, which is the default the skip applies
    to. Every other AIR_/MESA_/V3D_ variable is stripped, so the run depends on nothing
    outside this file.
    """
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("AIR_", "RWA_", "MESA_", "V3D_"))
    }
    # novalidate: Mesa's NIR validation stops at widen_16bit (tools/gpu/dryrun/README.md)
    env.update(NIR_DEBUG="novalidate", V3D_DEBUG="shaderdb")
    if cap is not None:
        env["AIR_LOOP_CAP"] = cap
    done = subprocess.run(
        [str(DRYRUN), str(library), vertex, fragment, *args],
        env=env,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=120,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-4000:]
    found = {}
    for m in SHADER_DB.finditer(done.stdout + done.stderr):
        if m["stage"] == "MESA_SHADER_FRAGMENT":
            found[m["name"]] = (int(m["inst"]), int(m["loops"]))
    assert fragment in found, done.stderr[-4000:]
    return found


@pytest.fixture(scope="module")
def loop_libraries(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    """caploop_vs.ll packed with each fragment fixture into one .metallib."""
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("llvm-as not found in PATH or /opt/homebrew/opt/llvm*")
    out = tmp_path_factory.mktemp("loop_cap")
    vs = ak.assemble_fixture(llvm_as, "caploop_vs", out).read_bytes()
    libraries = {}
    for fragment in ("caploop3x3", "caploopbuf"):
        bc = ak.assemble_fixture(llvm_as, fragment, out).read_bytes()
        library = out / f"{fragment}.metallib"
        library.write_bytes(ak.pack_metallib([("caploop_vs", 0, vs), (fragment, 1, bc)]))
        libraries[fragment] = library
    return libraries


def test_constant_trip_count_loops_unroll(loop_libraries: dict[str, Path]) -> None:
    """caploop3x3.ll: a constant 3x3 nested loop of texture samples, like the shadow
    filter of Chess's fsChess. With the cap on every loop (AIR_LOOP_CAP=16384, the old
    behaviour) the shader-db line counts the loops; with the default, which spares the
    loops the analysis proves bounded, they unroll and the line counts none."""
    library = loop_libraries["caploop3x3"]
    capped = dryrun(library, "caploop_vs", "caploop3x3", cap="16384")["caploop3x3"]
    default = dryrun(library, "caploop_vs", "caploop3x3")["caploop3x3"]
    assert capped[1] > 0, f"the fixture has no loop for the cap to catch: {capped}"
    assert default[1] == 0, f"the constant loops did not unroll: {default}"


def test_buffer_count_loop_keeps_its_cap(loop_libraries: dict[str, Path]) -> None:
    """caploopbuf.ll: the trip count is read from a buffer, the case the cap exists
    for. The loop stays (1 loops) and keeps its cap: without any cap (AIR_LOOP_CAP=0)
    the same shader compiles to fewer instructions, the cap's counter and compare."""
    library = loop_libraries["caploopbuf"]
    default = dryrun(library, "caploop_vs", "caploopbuf")["caploopbuf"]
    uncapped = dryrun(library, "caploop_vs", "caploopbuf", cap="0")["caploopbuf"]
    capped = dryrun(library, "caploop_vs", "caploopbuf", cap="16384")["caploopbuf"]
    assert default[1] == 1, f"the buffer-count loop did not survive: {default}"
    assert uncapped[0] < default[0], f"no cap in the default run: {uncapped} vs {default}"
    assert capped == default, f"the explicit cap changed the buffer loop: {capped}"


@pytest.mark.skipif(not CHESS.is_file(), reason="Chess.app is absent")
def test_fs_chess_shadow_filter_unrolls() -> None:
    """Apple's Chess fsChess, with the constants the reproduction uses: at most 1 loop
    (the 3x3 shadow filter unrolled, the light-count loop left) and fewer instructions
    than with the cap on every loop (AIR_LOOP_CAP=16384)."""
    constants = ("--constants-fragment", "1=1 0=0 2=1 3=1")
    default = dryrun(CHESS, "vsChessGround", "fsChess", *constants)["fsChess"]
    capped = dryrun(CHESS, "vsChessGround", "fsChess", *constants, cap="16384")["fsChess"]
    assert default[1] <= 1, f"fsChess kept its constant loops rolled: {default}"
    assert default[0] < capped[0], f"fsChess gained instructions: {default} vs {capped}"
