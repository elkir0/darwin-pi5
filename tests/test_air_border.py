"""The border colour of a sampler a shader declares itself, on softpipe.

Apple's compiler writes ``constexpr sampler(address::clamp_to_border, border_color::opaque_black)``
-- and opaque_white -- as the address mode of clamp_to_zero with the colour in bits 56-57 of the
sampler's word, and never writes clamp_to_border's own code: clamp_to_border with transparent black
is clamp_to_zero's word (read here off Metal toolchain 27.2's output; the same words Project Malum
851e1f4 read on an M1, MIT). sampler_state_from_air looked at the address mode alone and refused
the shader. rwa_sampler_state carries the colour now, and clamp_to_zero with a colour is
clamp_to_border.

The kernels read a 4 x 4 RGBA8Unorm texture inside and outside its edges, with clamp_to_zero,
clamp_to_edge and the two opaque border colours, each in nearest and in linear filtering. The values
are what an Apple M4 (macOS 27.2) answered, as (r, g, b, a) over 255: in nearest filtering a texel
or the border itself, in linear filtering an exact blend of the four texels around the point, border
texels included. Ours may be 1/255 away in linear filtering, the step of a filter's fixed-point
weights, and is the same texel or border in nearest.

Skips when the Metal toolchain, ninja or the read-only host build tree is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_metal.c",)

METAL = r"""#include <metal_stdlib>
using namespace metal;

#define BORDER_KERNEL(name, ADDRESS, COLOR, FILTER)                                          \
  kernel void name(device const float2 *uv [[buffer(0)]], device float4 *out [[buffer(1)]], \
                   texture2d<float> tex [[texture(0)]],                                     \
                   uint t [[thread_position_in_grid]]) {                                     \
    constexpr sampler s(address::ADDRESS, border_color::COLOR, filter::FILTER);             \
    out[t] = tex.sample(s, uv[t]);                                                          \
  }
BORDER_KERNEL(zero_nearest, clamp_to_zero, transparent_black, nearest)
BORDER_KERNEL(zero_linear, clamp_to_zero, transparent_black, linear)
BORDER_KERNEL(edge_nearest, clamp_to_edge, transparent_black, nearest)
BORDER_KERNEL(edge_linear, clamp_to_edge, transparent_black, linear)
BORDER_KERNEL(black_nearest, clamp_to_border, opaque_black, nearest)
BORDER_KERNEL(black_linear, clamp_to_border, opaque_black, linear)
BORDER_KERNEL(white_nearest, clamp_to_border, opaque_white, nearest)
BORDER_KERNEL(white_linear, clamp_to_border, opaque_white, linear)
"""

UVS = [  # normalised, as sample() takes them: the first texel's centre is at 0.125
    (0.125, 0.125),
    (0.625, 0.375),
    (0.875, 0.875),
    (-0.25, 0.125),
    (1.25, 0.375),
    (0.625, -0.75),
    (0.625, 1.5),
    (-1.0, -1.0),
    (2.0, 2.0),
    (0.0, 0.0),
    (-0.0625, 0.125),
    (1.0, 1.0),
    (1.03125, 0.5),
    (0.03125, 0.125),
    (0.9375, 0.0625),
    (0.5, -0.03125),
    (-0.5, 0.5),
    (0.5, 1.5),
]

M4 = {  # kernel: (r, g, b, a) over 255, for each of UVS
    "zero_nearest": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (20, 60, 100, 255),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (20, 60, 100, 255),
        (140, 60, 160, 255),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
    ],
    "zero_linear": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
        (5, 15, 25, 63.75),
        (5, 15, 25, 63.75),
        (35, 45, 62.5, 63.75),
        (52.5, 45, 76.875, 95.625),
        (12.5, 37.5, 62.5, 159.375),
        (78.75, 33.75, 90, 143.438),
        (30, 22.5, 48.75, 95.625),
        (0, 0, 0, 0),
        (0, 0, 0, 0),
    ],
    "edge_nearest": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (20, 60, 100, 255),
        (140, 100, 190, 255),
        (100, 60, 140, 255),
        (100, 180, 230, 255),
        (20, 60, 100, 255),
        (140, 180, 250, 255),
        (20, 60, 100, 255),
        (20, 60, 100, 255),
        (140, 180, 250, 255),
        (140, 140, 220, 255),
        (20, 60, 100, 255),
        (140, 60, 160, 255),
        (100, 60, 140, 255),
        (20, 140, 160, 255),
        (100, 180, 230, 255),
    ],
    "edge_linear": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (20, 60, 100, 255),
        (140, 100, 190, 255),
        (100, 60, 140, 255),
        (100, 180, 230, 255),
        (20, 60, 100, 255),
        (140, 180, 250, 255),
        (20, 60, 100, 255),
        (20, 60, 100, 255),
        (140, 180, 250, 255),
        (140, 120, 205, 255),
        (20, 60, 100, 255),
        (140, 60, 160, 255),
        (80, 60, 130, 255),
        (20, 120, 145, 255),
        (80, 180, 220, 255),
    ],
    "black_nearest": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (20, 60, 100, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (20, 60, 100, 255),
        (140, 60, 160, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
    ],
    "black_linear": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
        (5, 15, 25, 255),
        (5, 15, 25, 255),
        (35, 45, 62.5, 255),
        (52.5, 45, 76.875, 255),
        (12.5, 37.5, 62.5, 255),
        (78.75, 33.75, 90, 255),
        (30, 22.5, 48.75, 255),
        (0, 0, 0, 255),
        (0, 0, 0, 255),
    ],
    "white_nearest": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (20, 60, 100, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (20, 60, 100, 255),
        (140, 60, 160, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
    ],
    "white_linear": [
        (20, 60, 100, 255),
        (100, 100, 170, 255),
        (140, 180, 250, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
        (196.25, 206.25, 216.25, 255),
        (196.25, 206.25, 216.25, 255),
        (226.25, 236.25, 253.75, 255),
        (211.875, 204.375, 236.25, 255),
        (108.125, 133.125, 158.125, 255),
        (190.312, 145.313, 201.562, 255),
        (189.375, 181.875, 208.125, 255),
        (255, 255, 255, 255),
        (255, 255, 255, 255),
    ],
}

WIDTH = HEIGHT = 4
RGBA8_UNORM = 70  # MTLPixelFormatRGBA8Unorm


def texels() -> bytes:
    """(x, y) is (20 + 40x, 60 + 40y, 100 + 20x + 30y, 255): every channel distinct, the inside
    opaque."""
    return bytes(
        c
        for y in range(HEIGHT)
        for x in range(WIDTH)
        for c in (40 * x + 20, 40 * y + 60, 20 * x + 30 * y + 100, 255)
    )


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    return ak.build_harness(dylib, tmp_path_factory.mktemp("border_harness"))


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    metallib = ak.compile_metal(METAL, tmp_path_factory.mktemp("border"), "border")
    return ak.cut_bitcode(metallib, tmp_path_factory.mktemp("border_bc"))


@pytest.mark.parametrize("kernel", sorted(M4))
def test_border(harness: Path, modules: dict[str, Path], tmp_path: Path, kernel: str) -> None:
    inp, out, tex = tmp_path / "uv.bin", tmp_path / "out.bin", tmp_path / "tex.bin"
    inp.write_bytes(struct.pack(f"<{2 * len(UVS)}f", *[c for uv in UVS for c in uv]))
    tex.write_bytes(texels())
    done = ak.run_kernel(
        harness,
        modules[kernel],
        kernel,
        len(UVS),
        inp,
        out,
        software=True,
        texture=(tex, RGBA8_UNORM, WIDTH, HEIGHT, "rgba"),
    )
    assert done.returncode == 0, done.stderr[-400:]
    raw = out.read_bytes()
    slack = 1.0 if kernel.endswith("linear") else 0.01
    wrong = []
    for i, (uv, want) in enumerate(zip(UVS, M4[kernel], strict=True)):
        got = [c * 255 for c in struct.unpack_from("<4f", raw, 16 * i)]
        if any(abs(g - w) > slack for g, w in zip(got, want, strict=True)):
            wrong.append((uv, got, want))
    assert not wrong, f"{kernel}: (uv, got over 255, Apple M4) {wrong}"
