"""4x MSAA and its resolve, on both host libraries (tests/air_draw_host.c built here).

The plug-in side of this feature is tools/gpu/metal/DtvMetalDevice.m: -supportsSampleCount:
answers yes to 4 only when boot-arg dtvmetal_msaa= names the program, because the resolve a
four-sample pass asks for now exists (endEncoding copies the attachment into the
resolveTexture through rwa_texture_copy). This file proves the library half of that path on
the host, and says precisely what each host library can and cannot prove.

WHAT EACH HOST LIBRARY PROVES -- and why the edge-pixel check is not here.

A triangle is drawn into a 4-sample RGBA8 colour attachment and rwa_texture_copy copies it
into a 1-sample texture, which is read back whole; the same run with a 1-sample attachment
is the identity control. On softpipe (build/gpu/host, RWA_SOFTWARE=1) the path EXECUTES:
a pixel well inside the triangle comes back as the triangle's colour and a pixel well
outside as the clear colour, through the copy, for both the 4-sample and the 1-sample run.
But no pixel on the edge can come back strictly between the two, and the reason is measured
and not argued: softpipe sets pipe_caps.fake_sw_msaa and refuses every sample count above
one (third_party/mesa/src/gallium/drivers/softpipe/sp_screen.c, "if (sample_count > 1)
return false"), so the library makes the "4-sample" attachment with ONE real sample
(msaa_pretended, tools/gpu/air/air_metal.c) and the resolve is then a plain copy -- the 4x
and 1x readbacks of this test are byte-identical. On the V3D dry-run (build/gpu/host-v3d)
the fake kernel (tools/gpu/dryrun/fake_kernel.c) checks each job instead of running it, so
no pixel exists there at all; what it shows is the command lists, and they do carry the
proof that the GPU is told to take four samples and resolve them: the 4x run submits two
jobs (the draw, then the resolve) whose tile list loads the attachment with
"Decimate mode: 3 /* all samples */" and stores the resolve target with
"Decimate mode: 1 /* 4x */", where the 1x run submits one job storing "sample 0" and its
copy is a plain memory copy that submits nothing.

The edge-pixel check -- at least one pixel strictly between the triangle's colour and the
clear colour, the proof that samples were taken and resolved -- therefore lives where real
samples exist: tools/gpu/metal/tests/msaa_probe.m, which passes on Apple's GPU (152 edge
pixels strictly between on an M4) and runs on the board against DtvMetalDevice.

The vertex data is a triangle strip of four vertices whose fourth repeats the third, so the
strip draws exactly one triangle (the second triangle is degenerate) with a hypotenuse that
crosses pixel interiors; attribute 1 is configured (the harness always configures it) with
a float4 of zeros the shader does not read. Skips when a library has not been built
(bash scripts/build-mesa.sh --host / --host-v3d) or when the Metal toolchain is absent, as
tests/test_air_vertex_int.py does.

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
SIZE = 64
STRIDE = 32

TRIANGLE = (255, 0, 0, 255)
CLEAR = (0, 0, 0, 255)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct In {
    float4 p [[attribute(0)]];
};

vertex float4 vs_triangle(In in [[stage_in]]) {
    return in.p;
}

fragment float4 fs_flat() {
    return float4(1.0, 0.0, 0.0, 1.0);
}
"""

# NDC vertices of the strip: the triangle (-0.9,-0.9), (0.7,-0.9), (-0.9,0.7), and the
# fourth vertex repeating the third so the strip's second triangle is degenerate. On a 64x64
# target the hypotenuse is the line row = column + 6.4 in pixel-corner coordinates, so it
# crosses the interiors of many pixels -- where real samples would show.
VERTICES = [(-0.9, -0.9), (0.7, -0.9), (-0.9, 0.7), (-0.9, 0.7)]


def _write_vertices(path: Path) -> None:
    data = bytearray()
    for x, y in VERTICES:
        vertex = bytearray(STRIDE)
        struct.pack_into("<4f", vertex, 0, x, y, 0.5, 1.0)
        data += vertex  # attribute 1 (offset 16) stays zero: the shader does not read it
    path.write_bytes(bytes(data))


def _softpipe_env() -> dict[str, str]:
    return {**os.environ, "RWA_SOFTWARE": "1", "NIR_DEBUG": "novalidate"}


def _v3d_env() -> dict[str, str]:
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    # novalidate: Mesa's NIR validation stops at widen_16bit (tools/gpu/dryrun/README.md)
    env.update(NIR_DEBUG="novalidate", V3D_DEBUG="cl")
    return env


def _run(
    harness: Path,
    modules: dict[str, Path],
    vertices: Path,
    samples: int,
    out: Path,
    env: dict[str, str],
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            str(harness),
            "--resolve",
            "--samples",
            str(samples),
            "--size",
            str(SIZE),
            "--clear",
            "0,0,0,1",
            str(modules["vs_triangle"]),
            "vs_triangle",
            str(modules["fs_flat"]),
            "fs_flat",
            str(VERTEX_FORMAT_FLOAT4),
            str(vertices),
            str(STRIDE),
            str(RGBA8_UNORM),
            str(out),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )


def _grid(path: Path) -> list[tuple[int, int, int, int]]:
    data = path.read_bytes()
    assert len(data) == SIZE * SIZE * 4, (
        f"{path}: {len(data)} bytes, not a {SIZE}x{SIZE} RGBA8 grid"
    )
    return [tuple(data[i : i + 4]) for i in range(0, len(data), 4)]  # type: ignore[misc]


def _surrounded(grid: list[tuple[int, int, int, int]], x: int, y: int) -> bool:
    """The pixel and all eight of its neighbours hold the same value: it is not within one
    pixel of an edge, which is what "well inside" / "well outside" means here."""
    value = grid[y * SIZE + x]
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            nx, ny = x + dx, y + dy
            if not (0 <= nx < SIZE and 0 <= ny < SIZE) or grid[ny * SIZE + nx] != value:
                return False
    return True


def _kinds(grid: list[tuple[int, int, int, int]]) -> tuple[list[int], list[int], list[int]]:
    """Indices of the pixels well inside (triangle colour), well outside (clear colour), and
    strictly between the two: every channel inside the two endpoints' range and at least one
    channel strictly inside it."""
    inside: list[int] = []
    outside: list[int] = []
    between: list[int] = []
    lo = tuple(min(a, b) for a, b in zip(CLEAR, TRIANGLE, strict=True))
    hi = tuple(max(a, b) for a, b in zip(CLEAR, TRIANGLE, strict=True))
    for i, value in enumerate(grid):
        if value == TRIANGLE and _surrounded(grid, i % SIZE, i // SIZE):
            inside.append(i)
        elif value == CLEAR and _surrounded(grid, i % SIZE, i // SIZE):
            outside.append(i)
        elif (
            value not in (CLEAR, TRIANGLE)
            and all(lo[c] <= value[c] <= hi[c] for c in range(4))
            and any(lo[c] < value[c] < hi[c] for c in range(4))
        ):
            between.append(i)
    return inside, outside, between


def _blocks(log: str, header: str) -> list[dict[str, str]]:
    """The fields of each decoded command-list block whose first line matches, as
    tests/test_air_vertex_int.py reads them."""
    found: list[dict[str, str]] = []
    inside = False
    for line in log.splitlines():
        line = line.removeprefix("MESA: info: ")
        if re.fullmatch(header, line.rstrip()):
            found.append({})
            inside = True
        elif inside and line.startswith("    "):
            name, _, value = line.strip().partition(": ")
            found[-1][name] = value.split(" /*")[0]
        else:
            inside = False
    return found


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("msaa")
    return ak.cut_bitcode(ak.compile_metal(SHADERS, out, "shaders"), out)


@pytest.fixture(scope="module")
def vertices(tmp_path_factory: pytest.TempPathFactory) -> Path:
    path = tmp_path_factory.mktemp("msaa_vertices") / "vertices.bin"
    _write_vertices(path)
    return path


@pytest.fixture(scope="module")
def host_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("msaa_host"), HARNESS_SRC)


@pytest.fixture(scope="module")
def v3d_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_v3d()
    return ak.build_harness(ak.V3D_DYLIB, tmp_path_factory.mktemp("msaa_v3d"), HARNESS_SRC)


def _check_picture(grid: list[tuple[int, int, int, int]]) -> None:
    inside, outside, _ = _kinds(grid)
    assert inside, "no pixel well inside the triangle holds its colour"
    assert outside, "no pixel well outside the triangle holds the clear colour"


@pytest.mark.parametrize("samples", [4, 1], ids=["4x", "1x-identity"])
def test_the_resolve_path_carries_the_picture(
    modules: dict[str, Path],
    vertices: Path,
    host_harness: Path,
    tmp_path: Path,
    samples: int,
) -> None:
    """softpipe: the draw into the attachment and the rwa_texture_copy resolve into the
    one-sample texture execute, and the picture comes back through the copy -- a pixel well
    inside is the triangle's colour, a pixel well outside is the clear colour. With
    samples=4 the attachment is a MTLTextureType2DMultisample and the pipeline is made for
    four samples; with samples=1 it is the identity control."""
    out = tmp_path / f"grid-{samples}x.bin"
    done = _run(host_harness, modules, vertices, samples, out, _softpipe_env())
    assert done.returncode == 0, done.stderr
    assert done.stdout.splitlines()[0] == "softpipe"
    _check_picture(_grid(out))


@pytest.mark.parametrize("samples", [4, 1], ids=["4x", "1x-identity"])
def test_no_pixel_is_strictly_between_on_softpipe(
    modules: dict[str, Path],
    vertices: Path,
    host_harness: Path,
    tmp_path: Path,
    samples: int,
) -> None:
    """softpipe takes ONE sample per pixel even in the 4x run: it sets fake_sw_msaa and
    refuses every count above one, so the library makes the attachment with one real sample
    (msaa_pretended) and the resolve is a plain copy. No edge pixel can be strictly between
    the two colours here -- that check lives in tools/gpu/metal/tests/msaa_probe.m, on a
    GPU that takes real samples."""
    out = tmp_path / f"grid-{samples}x.bin"
    done = _run(host_harness, modules, vertices, samples, out, _softpipe_env())
    assert done.returncode == 0, done.stderr
    _, _, between = _kinds(_grid(out))
    assert between == [], f"{len(between)} pixels strictly between, e.g. {between[:5]}"


def test_the_gpu_is_told_to_take_four_samples_and_resolve(
    modules: dict[str, Path],
    vertices: Path,
    v3d_harness: Path,
    tmp_path: Path,
) -> None:
    """host-v3d: the 4x run reaches the fake kernel as two jobs -- the draw, then the
    resolve -- and the resolve job's tile list loads the attachment with all samples and
    stores the one-sample target with 4x decimation, which is the resolve. No pixel is
    read back here: the fake kernel checks jobs instead of running them."""
    out = tmp_path / "grid-4x.bin"
    done = _run(v3d_harness, modules, vertices, 4, out, _v3d_env())
    assert done.returncode == 0, done.stderr[-4000:]
    assert done.stdout.splitlines()[0].startswith("V3D")
    log = done.stderr
    assert log.count("START_TILE_BINNING") == 2, "the draw and the resolve are two jobs"
    stores = _blocks(log, r"STORE")
    loads = _blocks(log, r"LOAD")
    assert any(b.get("Decimate mode") == "1" for b in stores), (
        "no tile store with 4x decimation (the resolve) in the command lists"
    )
    assert any(b.get("Decimate mode") == "3" for b in loads), (
        "no tile load of all samples in the command lists"
    )


def test_the_identity_path_tells_the_gpu_one_sample(
    modules: dict[str, Path],
    vertices: Path,
    v3d_harness: Path,
    tmp_path: Path,
) -> None:
    """host-v3d, the identity control: the draw, then the copy of a one-sample attachment
    into a one-sample texture, a job of its own (rwa_texture_copy). Sample 0 stored, no load
    of all samples, no 4x-decimate store."""
    out = tmp_path / "grid-1x.bin"
    done = _run(v3d_harness, modules, vertices, 1, out, _v3d_env())
    assert done.returncode == 0, done.stderr[-4000:]
    assert done.stdout.splitlines()[0].startswith("V3D")
    log = done.stderr
    assert log.count("START_TILE_BINNING") == 2, "the draw and the copy are two jobs"
    stores = _blocks(log, r"STORE")
    loads = _blocks(log, r"LOAD")
    assert any(b.get("Decimate mode") == "0" for b in stores)
    assert not any(b.get("Decimate mode") in ("1", "3") for b in stores + loads), (
        "a 4x decimate or an all-samples load in a one-sample run"
    )
