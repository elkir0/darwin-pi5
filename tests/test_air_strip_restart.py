"""An index of all ones starts a new strip, drawn on both host libraries.

Metal cuts a line strip or a triangle strip where its index buffer holds 0xFFFF (16-bit
indices) or 0xFFFFFFFF (32-bit ones), always: no call turns that on or off, and
MTLRenderCommandEncoder.h does not speak of it. RenderBox counts on it: it draws the parts of
a path as one strip whose indices are 1 0 2 3 65535 5 4 6 7 65535 ... The library took 65535
for a vertex, so every part was tied to the next one and the icons that iconservicesagent
composes came out striped (m27-hw-157).

Here a strip draws two upright bands with a gap between them (tests/air_draw_host.c):

- on softpipe (build/gpu/host, RWA_SOFTWARE=1) the gap must keep the clear colour;
- on the V3D over the fake kernel (build/gpu/host-v3d) nothing is drawn, and what is checked
  is the draw's "Enable Primitive Restarts" in the decoded command list.

Skips when a library has not been built (bash scripts/build-mesa.sh --host / --host-v3d) or
when the Metal toolchain is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

HARNESS_SRC = ak.ROOT / "tests" / "air_draw_host.c"

RGBA8_UNORM = 70
VERTEX_FORMAT_FLOAT4 = 31
LINE_STRIP, TRIANGLES, TRIANGLE_STRIP = 2, 3, 4
STRIDE = 32
SIZE = 64
RED = (255, 0, 0, 255)
BLACK = (0, 0, 0, 255)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct In {
    float4 p [[attribute(0)]];
};

vertex float4 vs(In in [[stage_in]]) {
    return in.p;
}

fragment float4 fs() {
    return float4(1.0, 0.0, 0.0, 1.0);
}
"""

# Two bands from top to bottom, one over the left quarter and one over the right quarter.
VERTICES = [
    (x, y)
    for left in (-1.0, 0.5)
    for x, y in ((left, -1), (left + 0.5, -1), (left, 1), (left + 0.5, 1))
]


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("strip_restart")
    return ak.cut_bitcode(ak.compile_metal(SHADERS, out, "shaders"), out)


@pytest.fixture(scope="module")
def host_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("restart_host"), HARNESS_SRC)


@pytest.fixture(scope="module")
def v3d_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_v3d()
    return ak.build_harness(ak.V3D_DYLIB, tmp_path_factory.mktemp("restart_v3d"), HARNESS_SRC)


def draw(
    harness: Path,
    modules: dict[str, Path],
    out: Path,
    env: dict[str, str],
    indices: list[int],
    bits: int,
    primitive: int,
    *options: str,
) -> str:
    vertices = out.with_suffix(".vertices")
    vertices.write_bytes(
        b"".join(struct.pack("<4f", x, y, 0.5, 1.0).ljust(STRIDE, b"\0") for x, y in VERTICES)
    )
    done = subprocess.run(
        [
            str(harness),
            *options,
            *("--size", str(SIZE), "--primitive", str(primitive)),
            *("--indices", ",".join(map(str, indices)), "--index-bits", str(bits)),
            *(str(modules["vs"]), "vs", str(modules["fs"]), "fs"),
            *(str(VERTEX_FORMAT_FLOAT4), str(vertices), str(STRIDE), str(RGBA8_UNORM), str(out)),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert done.returncode == 0, done.stderr
    return done.stdout + done.stderr


@pytest.mark.parametrize("bits", [16, 32])
def test_the_gap_between_two_strips_is_not_drawn(
    modules: dict[str, Path], host_harness: Path, tmp_path: Path, bits: int
) -> None:
    out = tmp_path / "out.bin"
    draw(
        host_harness,
        modules,
        out,
        {**os.environ, "RWA_SOFTWARE": "1"},
        [1, 0, 3, 2, (1 << bits) - 1, 4, 5, 6, 7],
        bits,
        TRIANGLE_STRIP,
        *("--clear", "0,0,0,1"),
    )
    texels = list(struct.iter_unpack("<4B", out.read_bytes()))
    assert len(texels) == SIZE * SIZE
    quarter = SIZE // 4
    for at, texel in enumerate(texels):
        band = at % SIZE < quarter or at % SIZE >= SIZE - quarter
        assert texel == (RED if band else BLACK), divmod(at, SIZE)


@pytest.mark.parametrize(
    ("primitive", "indices", "bits", "restarts"),
    [
        pytest.param(TRIANGLE_STRIP, [0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7], 16, "1", id="strip"),
        pytest.param(TRIANGLE_STRIP, [0, 1, 2, 3, 0xFFFFFFFF, 4, 5, 6], 32, "1", id="strip-32"),
        pytest.param(LINE_STRIP, [0, 1, 0xFFFF, 4, 5], 16, "1", id="lines"),
        pytest.param(TRIANGLES, [0, 1, 2, 4, 5, 6], 16, "0", id="list"),
    ],
)
def test_the_gpu_is_told_to_cut_strips(
    modules: dict[str, Path],
    v3d_harness: Path,
    tmp_path: Path,
    primitive: int,
    indices: list[int],
    bits: int,
    restarts: str,
) -> None:
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    env.update(NIR_DEBUG="novalidate", V3D_DEBUG="cl")
    log = draw(
        v3d_harness, modules, tmp_path / "out.bin", env, indices, bits, primitive, "--no-clear"
    )
    said = re.findall(r"Enable Primitive Restarts: (\d)", log, re.IGNORECASE)
    assert said == [restarts], log[-2000:]
