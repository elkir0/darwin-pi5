"""A pass of macOS's OpenGL: clip z from -w to w, against what Metal does on this Mac's own GPU.

OpenGL over Metal leaves ``gl_Position`` as the program computes it, sets the private
``openGLModeEnabled`` of its ``MTLRenderPassDescriptor`` and gives half of the depth range to its
viewport (0.5 to 1).  The driver did not read that flag: in a pass with a depth attachment all that
lies between the near plane and z = 0 was cut away.  VLC draws a film at z = -1 and its title at
z = 0, over a clear to black: the film was black with its title on it.

The steps (``tests/metal_steps_host.m``) run through ``DtvMetalDevice.m`` over softpipe and on this
Mac's GPU.  No GPU is there for Mesa's v3d driver: its command lists are read.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

R8, RG8, BGRA8, RGBA32F, DEPTH32 = 10, 30, 80, 125, 252
READ, TARGET, PRIVATE = 1, 4, 2
CLEAR_COLOUR, CLEAR_DEPTH = -9.0, 0.125

SHADERS = (
    ms.SHADERS
    + """
vertex Corner corner_at(uint n [[vertex_id]], constant float2 &at [[buffer(0)]])
{
    return {float4(float2(n & 1, n >> 1) * 2 - 1, at.x, 1) * at.y};
}

fragment float4 depth_seen(Corner in [[stage_in]]) { return in.position.zzzz; }

struct Seen {
    float4 position [[position]];
    float2 luma;
    float2 chroma;
};

vertex Seen placed(uint n [[vertex_id]], constant packed_float3 *position [[buffer(0)]],
                   constant float2 *luma [[buffer(1)]], constant float2 *chroma [[buffer(2)]])
{
    return {float4(position[n], 1), luma[n], chroma[n]};
}

// a film as a player's GLSL has it: each plane times its column, and the offset
fragment float4 film(Seen in [[stage_in]], texture2d<float> luma [[texture(0)]],
                     texture2d<float> chroma [[texture(1)]], sampler of_luma [[sampler(0)]],
                     sampler of_chroma [[sampler(1)]], constant float4 *column [[buffer(0)]])
{
    float y = luma.sample(of_luma, in.luma).r;
    float2 c = chroma.sample(of_chroma, in.chroma).rg;
    return y * column[0] + c.x * column[1] + c.y * column[2] + column[3];
}

fragment float4 title() { return float4(1, 0.4, 0.2, 1); }
"""
)


@pytest.fixture(scope="module")
def builds(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("metal_opengl")
    shaders = ms.build_shaders(out, SHADERS)
    return {"driver": ms.build_driver(out, shaders), "mac": ms.build_reference(out, shaders)}


@pytest.fixture(params=("softpipe", "mac"))
def runner(
    request: pytest.FixtureRequest,
    builds: dict[str, ms.Runner],
    tmp_path_factory: pytest.TempPathFactory,
) -> ms.Runner:
    if request.param == "mac":
        return builds["mac"]
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    return ms.with_library(builds["driver"], library, RWA_SOFTWARE="1")


def hexed(form: str, *values: float) -> str:
    return struct.pack(f"<{len(values)}{form}", *values).hex()


@pytest.mark.parametrize("near, far", [(0.5, 1.0), (0.5, 0.75)])
@pytest.mark.parametrize(
    "opengl, depth", [(True, True), (True, False), (False, True)], ids=["gl", "gl_flat", "metal"]
)
def test_what_is_kept_and_its_depth(
    runner: ms.Runner, tmp_path: Path, opengl: bool, depth: bool, near: float, far: float
) -> None:
    steps = [f"stages p {RGBA32F} {DEPTH32 if depth else 0} corner_at depth_seen"]
    want: dict[str, bytes] = {}
    for i, z in enumerate((-1.25, -1.0, -0.5, 0.0, 0.5, 1.0, 1.25)):
        w = 1 + i % 2
        steps += [f"tex c{i} {RGBA32F} 4 4 1 1 1", f"buf at{i} {hexed('f', z, w)}"]
        steps.append(f"make z{i} 2 {DEPTH32} 4 4 1 1 1 1 {READ | TARGET} {PRIVATE}")
        attached = f"z{i} -9 -9 -9 -9 {CLEAR_DEPTH}" if depth else "- -9 -9 -9 -9"
        steps += [f"glpass {int(opengl)} c{i} {attached}", f"viewport 0 0 4 4 {near} {far}"]
        steps += [f"vbuf at{i} 0", "strip p 4", "end"]
        kept = (-1 if opengl else 0) <= z <= 1
        window = near + z * (far - near)
        steps += [f"buf seen{i} {bytes(256).hex()}", f"buf left{i} {bytes(64).hex()}"]
        steps.append(f"t2b c{i} 0 0 0 0 4 4 seen{i} 0 64 -")
        want[f"seen{i}"] = struct.pack("<f", window if kept else CLEAR_COLOUR) * 64
        if depth:
            steps.append(f"t2b z{i} 0 0 0 0 4 4 left{i} 0 16 -")
            want[f"left{i}"] = struct.pack("<f", window if kept else CLEAR_DEPTH) * 16
    outcome = runner.run([*steps, "commit", *(f"dump {name}" for name in want)], tmp_path)
    assert outcome.commits == ["ok"], outcome.log
    got = {name: struct.unpack_from("<f", outcome.dumps[name])[0] for name in want}
    assert got == {name: struct.unpack_from("<f", data)[0] for name, data in want.items()}
    assert {name: outcome.dumps[name] for name in want} == want


WIDTH, HEIGHT = 32, 16
# BT.709 in video range, by column: Y, Cb, Cr, the offset; alpha comes out 0, as VLC's does
COLUMNS = (
    (1.164383, 1.164383, 1.164383, 0.0),
    (0.0, -0.213249, 2.112402, 0.0),
    (1.792741, -0.532909, 0.0, 0.0),
    (-0.972945, 0.301483, -1.133402, 0.0),
)
LUMA = bytes(16 + (7 * x + 5 * y) % 220 for y in range(HEIGHT) for x in range(WIDTH))
CHROMA = bytes(
    v for y in range(HEIGHT // 2) for x in range(WIDTH // 2) for v in (90 + 4 * x, 160 - 6 * y)
)


def film_steps() -> list[str]:
    """One frame of VLC: a clear, the film at z = -1 by indices, its title at z = 0 as a strip; the
    viewport upside down, as OpenGL's renderer gives it for a surface."""
    corners = [(-1, 1), (-1, -1), (1, 1), (1, -1)]
    texels = [(0, 0), (0, 1), (1, 0), (1, 1)]
    whole = [v for x, y in corners for v in (x, y, -1)]
    small = [v for x, y in corners for v in (x / 4, y / 4, 0)]
    any_texture = READ | TARGET
    steps = [
        f"planes video {WIDTH} {HEIGHT}",
        f"planeput video 0 {LUMA.hex()}",
        f"planeput video 1 {CHROMA.hex()}",
        f"onplane luma video 0 {R8} {READ}",
        f"onplane chroma video 1 {RG8} {READ}",
        f"stages film {BGRA8} {DEPTH32} placed film",
        f"stages title {BGRA8} {DEPTH32} placed title",
        f"surface shown {0x42475241} {WIDTH} {HEIGHT} 4",
        f"onsurf out shown {BGRA8} {any_texture}",
        f"make z 2 {DEPTH32} {WIDTH} {HEIGHT} 1 1 1 1 {any_texture} {PRIVATE}",
        f"buf whole {hexed('f', *whole)}",
        f"buf small {hexed('f', *small)}",
        f"buf of_luma {hexed('f', *(v for x, y in texels for v in (x * WIDTH, y * HEIGHT)))}",
        f"buf of_chroma "
        f"{hexed('f', *(v for x, y in texels for v in (x * WIDTH / 2, y * HEIGHT / 2)))}",
        f"buf columns {hexed('f', *(v for column in COLUMNS for v in column))}",
        f"buf order {hexed('H', 0, 1, 2, 2, 1, 3)}",
        "glpass 1 out z 0 0 0 1 1",
        f"viewport 0 {HEIGHT} {WIDTH} -{HEIGHT} 0.5 1",
        *("bindat luma 0", "bindat chroma 1", "fbuf columns 0"),
        *("vbuf whole 0", "vbuf of_luma 1", "vbuf of_chroma 2", "indexed film 6 order"),
        *("vbuf small 0", "strip title 4", "end", "commit"),
    ]
    return steps


def test_a_film_and_its_title(runner: ms.Runner, tmp_path: Path) -> None:
    size = WIDTH * HEIGHT * 4
    steps = [*film_steps(), f"buf seen {bytes(size).hex()}", "surfget shown seen", "dump seen"]
    outcome = runner.run(steps, tmp_path)
    assert outcome.commits == ["ok"] and not outcome.refusals, outcome.log
    seen = outcome.dumps["seen"]
    for row in range(HEIGHT):
        for x in range(WIDTH):
            blue, green, red, alpha = seen[4 * (row * WIDTH + x) :][:4]
            y = HEIGHT - 1 - row
            if 3 / 8 * WIDTH <= x < 5 / 8 * WIDTH and 3 / 8 * HEIGHT <= y < 5 / 8 * HEIGHT:
                want = (255.0, 102.0, 51.0, 255.0)
            else:
                at = 2 * (y // 2 * (WIDTH // 2) + x // 2)
                planes = [LUMA[y * WIDTH + x], CHROMA[at], CHROMA[at + 1], 255]
                sums = (
                    sum(p * c[i] for p, c in zip(planes, COLUMNS, strict=True)) for i in range(4)
                )
                want = tuple(min(max(value, 0.0), 255.0) for value in sums)
            near = [abs(a - b) <= 1 for a, b in zip((red, green, blue, alpha), want, strict=True)]
            assert all(near), f"{x},{y}: {(red, green, blue, alpha)} and not {want}"


def test_v3d_clips_as_the_pass_says(
    builds: dict[str, ms.Runner], tmp_path: Path, tmp_path_factory: pytest.TempPathFactory
) -> None:
    library = ak.patched_library(
        tmp_path_factory, "air_metal.c", "air_to_nir.c", tree_name="mesa-host-v3d"
    )
    for opengl, clips in ((1, "MIN_ONE_TO_ONE"), (0, "ZERO_TO_ONE")):
        log = tmp_path / f"lists{opengl}.txt"
        v3d = ms.with_library(builds["driver"], library, V3D_DEBUG="cl", MESA_LOG_FILE=str(log))
        steps = [step.replace("glpass 1", f"glpass {opengl}") for step in film_steps()]
        outcome = v3d.run(steps, tmp_path)
        assert outcome.commits == ["ok"], outcome.log[-2000:]
        lists = log.read_text()
        assert set(re.findall(r"Z Clipping mode: \d+ /\* (\w+)", lists)) == {clips}
        # the viewport's 0.5 to 1, for z = 0 to z = w in both
        assert set(re.findall(r"Viewport Z \w+ \(Zc to Zs\): (\S+)", lists)) == {"0.500000"}
