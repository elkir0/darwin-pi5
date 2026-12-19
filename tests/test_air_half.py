"""A half that is moved stays a half, and an integer an integer (w16_kinds, air_metal.c).

Neither softpipe nor the Pi 5's V3D takes 16-bit values from us, so ``widen_16bit`` turns each half
into the float32 of the same number, and each short into the 32-bit integer.  NIR does not say
which of the two a 16-bit value is.  The pass took the type NIR gives to a copy, a vector or a
select (uint) at its word, so a half loaded from a buffer and put in a vector reached its reader as
its raw bits: CoreAnimation's generic vertex stage handed over a colour of 0.

Each shader here is drawn by softpipe into an RGBA32Float target, and its pixel is compared with
the same arithmetic in Python.  Skips when the host build (``bash scripts/build-mesa.sh --host``)
or the Metal toolchain is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
AIR_TEST = ROOT / "build" / "gpu" / "host" / "air_metal_test"
RGBA32_FLOAT = "125"

pytestmark = pytest.mark.skipif(
    not AIR_TEST.is_file(),
    reason="host air_metal_test not built; run: bash scripts/build-mesa.sh --host",
)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar4 kind;
    half4 colour;  /* at 8 */
    half2 pair;    /* at 16 */
    ushort bits;   /* at 20 */
};

fragment float4 through_a_vector(constant Config &c [[buffer(0)]])
{
    return float4(half4(c.colour.xy, 0.25h, 1.0h));
}

fragment float4 through_a_branch(constant Config &c [[buffer(0)]])
{
    half4 v = half4(0.5h);
    if (c.kind.x != 0)
        v = c.colour;
    return float4(v);
}

fragment float4 through_a_select(constant Config &c [[buffer(0)]])
{
    return float4(select(half4(0.5h), half4(c.pair, c.pair.yx), c.kind.x != 0));
}

/* the kind changes on the way: the same 16 bits, read as the other */
fragment float4 bits_as_a_half(constant Config &c [[buffer(0)]])
{
    ushort u = c.bits ^ 0x0100;
    return float4(float(as_type<half>(u)), float(u), 0.0, 1.0);
}

fragment float4 a_half_as_bits(constant Config &c [[buffer(0)]])
{
    half2 p = c.pair * 2.0h;
    return float4(float(as_type<ushort>(p.x)), float(as_type<ushort>(p.y) >> 4), 0.0, 1.0);
}
"""

# What air_metal_test fills a buffer with.
BUFFER = bytes((i * 7 + 13) & 0xFF for i in range(24))
COLOUR = struct.unpack_from("<4e", BUFFER, 8)
PAIR = struct.unpack_from("<2e", BUFFER, 16)
(BITS,) = struct.unpack_from("<H", BUFFER, 20)


def bits_of(half: float) -> int:
    return int.from_bytes(struct.pack("<e", half), "little")


def half_of(bits: int) -> float:
    return float(struct.unpack("<e", bits.to_bytes(2, "little"))[0])


EXPECTED = {
    "through_a_vector": (*COLOUR[:2], 0.25, 1.0),
    "through_a_branch": COLOUR,
    "through_a_select": (*PAIR, *reversed(PAIR)),
    "bits_as_a_half": (half_of(BITS ^ 0x0100), float(BITS ^ 0x0100), 0.0, 1.0),
    "a_half_as_bits": (float(bits_of(PAIR[0] * 2)), float(bits_of(PAIR[1] * 2) >> 4), 0.0, 1.0),
}


@pytest.fixture(scope="module")
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    metal = ["xcrun", "--sdk", "macosx", "metal"]
    if (
        shutil.which("xcrun") is None
        or subprocess.run([*metal, "--version"], capture_output=True, check=False).returncode != 0
    ):
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    out = tmp_path_factory.mktemp("half")
    (out / "half.metal").write_text(SHADERS)
    done = subprocess.run(
        [*metal, "half.metal", "-o", "half.metallib"],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stderr
    return out / "half.metallib"


@pytest.mark.parametrize("function", EXPECTED)
def test_the_pixel_is_the_number(library: Path, function: str) -> None:
    done = subprocess.run(
        [str(AIR_TEST), "--draw", str(library), function, RGBA32_FLOAT],
        env={**os.environ, "RWA_SOFTWARE": "1"},
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    pixel = re.search(r"pixel at \(0, 0\) .*\n((?: +\S+\n){4})", done.stdout)
    assert pixel is not None, done.stdout
    # (the program prints nine digits, a float32's worth)
    assert [float(x) for x in pixel[1].split()] == pytest.approx(EXPECTED[function], rel=1e-7)
