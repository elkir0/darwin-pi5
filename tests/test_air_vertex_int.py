"""A Metal vertex descriptor with an integer format, drawn on both host libraries.

The fault this guards (tools/gpu/mesa-patches/0020-v3d-say-that-integer-vertex-formats-are-
fetched.patch): v3d's is_format_supported() listed no UINT or SINT format for a vertex
buffer, though the driver packs them -- the attribute record carries a bit that makes the
fetch hand over integers ("Read as int/uint"), and the default of a missing fourth channel
is then the integer 1 -- so libdtv-air refused a descriptor with MTLVertexFormatUShort2 and
the like before it made a pipeline.

Each case is one vertex function whose [[attribute(1)]] member is an integer type, drawn by
tests/air_draw_host.c (built here against each library) as a triangle strip of 4 vertices
into an 8x8 target, the pixel (4, 4) read back as a float4:

- on softpipe (build/gpu/host, RWA_SOFTWARE=1, RGBA32Float = 125) the pixel is exactly the
  numbers of the vertex buffer, negative ones included and the largest and the smallest of
  each type included -- for 32-bit types, the largest and the smallest a float32 holds
  exactly, since the shader hands the value over as a float;
- on the V3D over the fake kernel (build/gpu/host-v3d, NIR_DEBUG=novalidate V3D_DEBUG=cl,
  RGBA16Float = 115, --no-clear) nothing is drawn, and what is checked is the second
  attribute record of the decoded shader record: the type, the size, signed or not, and
  "Read as int/uint: 1".

A member wider than its format (a uint4 fed by UShort2, an int4 by Short2) must get Metal's
default in the missing components, as integers: (x, y, 0, 1). A normalised format into a
float member (UShort2Normalized into float2) is the control that says "Read as int/uint: 0".

Skips when a library has not been built (bash scripts/build-mesa.sh --host / --host-v3d) or
when the Metal toolchain is absent, as tests/test_air_half.py and tests/test_v3d_dryrun.py
do.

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

RGBA16_FLOAT = 115
RGBA32_FLOAT = 125
STRIDE = 32
ATTRIBUTE_OFFSET = 16

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct Out {
    float4 position [[position]];
    float4 v [[flat]];
};

// One vertex function per member type: the position is attribute 0, the integer under test
// is attribute 1, and the missing components are written here as 0 in y and z and 1 in w.
#define VERTEX(NAME, TYPE, VALUE)                                  \
    struct In_##NAME {                                             \
        float4 p [[attribute(0)]];                                 \
        TYPE v [[attribute(1)]];                                   \
    };                                                             \
    vertex Out NAME(In_##NAME in [[stage_in]]) {                   \
        Out o;                                                     \
        o.position = in.p;                                         \
        o.v = VALUE;                                               \
        return o;                                                  \
    }

VERTEX(vs_uchar2, uchar2, float4(float(in.v.x), float(in.v.y), 0.0, 1.0))
VERTEX(vs_uchar4, uchar4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_char2, char2, float4(float(in.v.x), float(in.v.y), 0.0, 1.0))
VERTEX(vs_char4, char4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_ushort2, ushort2, float4(float(in.v.x), float(in.v.y), 0.0, 1.0))
VERTEX(vs_ushort3, ushort3, float4(float(in.v.x), float(in.v.y), float(in.v.z), 1.0))
VERTEX(vs_ushort4, ushort4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_short2, short2, float4(float(in.v.x), float(in.v.y), 0.0, 1.0))
VERTEX(vs_short4, short4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_int, int, float4(float(in.v), 0.0, 0.0, 1.0))
VERTEX(vs_int4, int4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_uint, uint, float4(float(in.v), 0.0, 0.0, 1.0))
VERTEX(vs_uint2, uint2, float4(float(in.v.x), float(in.v.y), 0.0, 1.0))
VERTEX(vs_uchar, uchar, float4(float(in.v), 0.0, 0.0, 1.0))
VERTEX(vs_char, char, float4(float(in.v), 0.0, 0.0, 1.0))
VERTEX(vs_ushort, ushort, float4(float(in.v), 0.0, 0.0, 1.0))
VERTEX(vs_short, short, float4(float(in.v), 0.0, 0.0, 1.0))

// A member wider than its format: the fetch fills the missing components.
VERTEX(vs_wide_uint4, uint4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))
VERTEX(vs_wide_int4, int4, float4(float(in.v.x), float(in.v.y), float(in.v.z), float(in.v.w)))

// A normalised format into a float member: the control that is not read as an integer.
VERTEX(vs_norm_float2, float2, float4(in.v.x, in.v.y, 0.0, 1.0))

fragment float4 fs(Out in [[stage_in]]) {
    return in.v;
}
"""

# (vertex function, MTLVertexFormat, components of the member, signed, bits, struct pack)
TYPES = [
    ("vs_uchar2", 1, 2, False, 8, "<2B"),
    ("vs_uchar4", 3, 4, False, 8, "<4B"),
    ("vs_char2", 4, 2, True, 8, "<2b"),
    ("vs_char4", 6, 4, True, 8, "<4b"),
    ("vs_ushort2", 13, 2, False, 16, "<2H"),
    ("vs_ushort3", 14, 3, False, 16, "<3H"),
    ("vs_ushort4", 15, 4, False, 16, "<4H"),
    ("vs_short2", 16, 2, True, 16, "<2h"),
    ("vs_short4", 18, 4, True, 16, "<4h"),
    ("vs_int", 32, 1, True, 32, "<i"),
    ("vs_int4", 35, 4, True, 32, "<4i"),
    ("vs_uint", 36, 1, False, 32, "<I"),
    ("vs_uint2", 37, 2, False, 32, "<2I"),
    ("vs_uchar", 45, 1, False, 8, "<B"),
    ("vs_char", 46, 1, True, 8, "<b"),
    ("vs_ushort", 49, 1, False, 16, "<H"),
    ("vs_short", 50, 1, True, 16, "<h"),
]

# A member wider than its format, fed by the narrower format: (function, format, pack, the
# attribute values drawn with -- the extremes of the FORMAT's type among them).
WIDE = [
    ("vs_wide_uint4", 13, "<2H", [(7, 65535), (0, 65535), (65535, 0)]),
    ("vs_wide_int4", 16, "<2h", [(-3, 32767), (-32768, 32767), (-32768, 0)]),
]

# The decoded attribute record's own numbers (src/broadcom/cle/v3d_packet.xml): Type 4 is
# "Attribute byte", 5 "Attribute short", 6 "Attribute int"; "Vec size" prints 4 for the
# raw 0 of a four-component format.
# (vertex function, format, vec size, type, signed, normalised, read as int/uint, values the
# vertex shader reads)
V3D_INTEGER = [
    ("vs_uchar2", 1, 2, 4, 0, 0, 1, 2),
    ("vs_uchar4", 3, 4, 4, 0, 0, 1, 4),
    ("vs_char2", 4, 2, 4, 1, 0, 1, 2),
    ("vs_char4", 6, 4, 4, 1, 0, 1, 4),
    ("vs_ushort2", 13, 2, 5, 0, 0, 1, 2),
    ("vs_ushort3", 14, 3, 5, 0, 0, 1, 3),
    ("vs_ushort4", 15, 4, 5, 0, 0, 1, 4),
    ("vs_short2", 16, 2, 5, 1, 0, 1, 2),
    ("vs_short4", 18, 4, 5, 1, 0, 1, 4),
    ("vs_int", 32, 1, 6, 1, 0, 1, 1),
    ("vs_int4", 35, 4, 6, 1, 0, 1, 4),
    ("vs_uint", 36, 1, 6, 0, 0, 1, 1),
    ("vs_uint2", 37, 2, 6, 0, 0, 1, 2),
    ("vs_uchar", 45, 1, 4, 0, 0, 1, 1),
    ("vs_char", 46, 1, 4, 1, 0, 1, 1),
    ("vs_ushort", 49, 1, 5, 0, 0, 1, 1),
    ("vs_short", 50, 1, 5, 1, 0, 1, 1),
    ("vs_wide_uint4", 13, 2, 5, 0, 0, 1, 4),
    ("vs_wide_int4", 16, 2, 5, 1, 0, 1, 4),
]

QUAD = [(-1.0, -1.0), (1.0, -1.0), (-1.0, 1.0), (1.0, 1.0)]


def _extremes(signed: bool, bits: int) -> tuple[int, int]:
    """The smallest and the largest of the type.

    For 32 bits, the smallest and the largest a float32 holds exactly, because the shader
    hands the value over as a float: -2^31 and 2^31 - 2^8 signed, 0 and 2^32 - 2^9 unsigned.
    """
    if bits == 32:
        if signed:
            return -(1 << 31), (1 << 31) - (1 << 8)
        return 0, (1 << 32) - (1 << 9)
    if signed:
        return -(1 << (bits - 1)), (1 << (bits - 1)) - 1
    return 0, (1 << bits) - 1


def _value_vectors(signed: bool, bits: int, components: int) -> list[tuple[int, ...]]:
    """The attribute values each case is drawn with: the type's extremes packed into the
    components, and a mixed vector that says which component lands in which lane."""
    lo, hi = _extremes(signed, bits)
    extremes = tuple(lo if i % 2 == 0 else hi for i in range(components))
    if signed:
        mixed = tuple((-1 if i % 2 == 0 else 1) * (i + 1) for i in range(components))
    else:
        mixed = tuple(i + 1 for i in range(components))
    if components == 1:
        return [(lo,), (hi,), (mixed[0],)]
    return [extremes, mixed]


def _expected_pixel(values: tuple[int, ...]) -> tuple[float, float, float, float]:
    """What the shader writes: the fetched components as floats, and the missing ones
    itself -- 0 in y and z, 1 in w."""
    pixel = [float(v) for v in values]
    while len(pixel) < 3:
        pixel.append(0.0)
    if len(pixel) < 4:
        pixel.append(1.0)
    return pixel[0], pixel[1], pixel[2], pixel[3]


def _write_vertices(path: Path, attribute: bytes) -> None:
    """Four vertices of STRIDE bytes: the clip-space quad covering the whole target at
    offset 0, the attribute at offset 16. All four carry the same attribute, so the flat
    varying is that value whichever vertex provokes it."""
    data = bytearray()
    for x, y in QUAD:
        vertex = bytearray(STRIDE)
        struct.pack_into("<4f", vertex, 0, x, y, 0.5, 1.0)
        vertex[ATTRIBUTE_OFFSET : ATTRIBUTE_OFFSET + len(attribute)] = attribute
        data += vertex
    path.write_bytes(bytes(data))


def _softpipe_env() -> dict[str, str]:
    return {**os.environ, "RWA_SOFTWARE": "1"}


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
    function: str,
    fmt: int,
    vertices: Path,
    pixel_format: int,
    out: Path,
    env: dict[str, str],
    no_clear: bool = False,
) -> subprocess.CompletedProcess[str]:
    args = [str(harness)]
    if no_clear:
        args.append("--no-clear")
    args += [
        str(modules[function]),
        function,
        str(modules["fs"]),
        "fs",
        str(fmt),
        str(vertices),
        str(STRIDE),
        str(pixel_format),
        str(out),
    ]
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=120, check=False)


def blocks(log: str, header: str) -> list[dict[str, str]]:
    """The fields of each block of the decoded command lists whose first line matches, as
    tests/test_v3d_dryrun.py reads them."""
    found: list[dict[str, str]] = []
    inside = False
    for line in log.splitlines():
        line = line.removeprefix("MESA: info: ")
        if re.fullmatch(header, line.rstrip()):
            found.append({})
            inside = True
        elif inside and line.startswith("    "):
            name, _, value = line.strip().partition(": ")
            found[-1][name] = value.split(" /*")[0]  # "1 /* true */"
        else:
            inside = False
    return found


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    """The shaders compiled here, and each function's module cut out of the .metallib."""
    ak.require_metal()
    out = tmp_path_factory.mktemp("vertex_int")
    return ak.cut_bitcode(ak.compile_metal(SHADERS, out, "shaders"), out)


@pytest.fixture(scope="module")
def host_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("draw_host"), HARNESS_SRC)


@pytest.fixture(scope="module")
def v3d_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_v3d()
    return ak.build_harness(ak.V3D_DYLIB, tmp_path_factory.mktemp("draw_v3d"), HARNESS_SRC)


SOFT_CASES = [
    pytest.param(function, fmt, pack, values, id=f"{function}-{values}")
    for function, fmt, components, signed, bits, pack in TYPES
    for values in _value_vectors(signed, bits, components)
]


@pytest.mark.parametrize(("function", "fmt", "pack", "values"), SOFT_CASES)
def test_the_pixel_is_the_numbers_of_the_buffer(
    modules: dict[str, Path],
    host_harness: Path,
    tmp_path: Path,
    function: str,
    fmt: int,
    pack: str,
    values: tuple[int, ...],
) -> None:
    """softpipe: the pixel is exactly the numbers of the buffer, the missing components
    written by the shader as 0 in y and z and 1 in w."""
    vertices = tmp_path / "vertices.bin"
    out = tmp_path / "out.bin"
    _write_vertices(vertices, struct.pack(pack, *values))
    done = _run(host_harness, modules, function, fmt, vertices, RGBA32_FLOAT, out, _softpipe_env())
    assert done.returncode == 0, done.stderr
    assert done.stdout.splitlines()[0] == "softpipe"
    assert struct.unpack("<4f", out.read_bytes()) == _expected_pixel(values)


WIDE_CASES = [
    pytest.param(function, fmt, pack, values, id=f"{function}-{values}")
    for function, fmt, pack, all_values in WIDE
    for values in all_values
]


@pytest.mark.parametrize(("function", "fmt", "pack", "values"), WIDE_CASES)
def test_a_wider_member_gets_the_default_as_integers(
    modules: dict[str, Path],
    host_harness: Path,
    tmp_path: Path,
    function: str,
    fmt: int,
    pack: str,
    values: tuple[int, ...],
) -> None:
    """A uint4 member fed by a UShort2 format and an int4 by a Short2: the fetch fills the
    missing components with Metal's default as integers, so the pixel is (x, y, 0, 1) --
    the integer 1 in w, not the bits of the float 1.0."""
    vertices = tmp_path / "vertices.bin"
    out = tmp_path / "out.bin"
    _write_vertices(vertices, struct.pack(pack, *values))
    done = _run(host_harness, modules, function, fmt, vertices, RGBA32_FLOAT, out, _softpipe_env())
    assert done.returncode == 0, done.stderr
    assert done.stdout.splitlines()[0] == "softpipe"
    want = (float(values[0]), float(values[1]), 0.0, 1.0)
    assert struct.unpack("<4f", out.read_bytes()) == want


@pytest.mark.parametrize(
    ("function", "fmt", "vec", "kind", "signed", "normalised", "read", "member"),
    [pytest.param(*case, id=case[0]) for case in V3D_INTEGER],
)
def test_the_second_attribute_record_reads_the_integer(
    modules: dict[str, Path],
    v3d_harness: Path,
    tmp_path: Path,
    function: str,
    fmt: int,
    vec: int,
    kind: int,
    signed: int,
    normalised: int,
    read: int,
    member: int,
) -> None:
    """host-v3d: the draw is made, and the second attribute record of the decoded shader
    record says the type, the size, signed or not, and "Read as int/uint: 1". The values
    the vertex shader reads are the member's width, which for a wider member is more than
    the format's."""
    vertices = tmp_path / "vertices.bin"
    out = tmp_path / "out.bin"
    _write_vertices(vertices, bytes(16))
    done = _run(
        v3d_harness,
        modules,
        function,
        fmt,
        vertices,
        RGBA16_FLOAT,
        out,
        _v3d_env(),
        no_clear=True,
    )
    assert done.returncode == 0, done.stderr[-4000:]
    assert done.stdout.splitlines()[0].startswith("V3D")
    records = blocks(done.stderr, r"@format shadrec_gl_attr /\* \d+ \*/")
    assert len(records) == 2, done.stderr[-4000:]
    record = records[1]
    assert int(record["Vec size"]) == vec
    assert int(record["Type"]) == kind
    assert int(record["Signed int type"]) == signed
    assert int(record["Normalized int type"]) == normalised
    assert int(record["Read as int/uint"]) == read
    assert int(record["Number of values read by Vertex shader"]) == member


def test_a_normalised_format_is_not_read_as_an_integer(
    modules: dict[str, Path], v3d_harness: Path, tmp_path: Path
) -> None:
    """The control: MTLVertexFormatUShort2Normalized (19) into a float2 member delivers
    floats, and the second attribute record says "Read as int/uint: 0" and normalised."""
    vertices = tmp_path / "vertices.bin"
    out = tmp_path / "out.bin"
    _write_vertices(vertices, bytes(16))
    done = _run(
        v3d_harness,
        modules,
        "vs_norm_float2",
        19,
        vertices,
        RGBA16_FLOAT,
        out,
        _v3d_env(),
        no_clear=True,
    )
    assert done.returncode == 0, done.stderr[-4000:]
    assert done.stdout.splitlines()[0].startswith("V3D")
    records = blocks(done.stderr, r"@format shadrec_gl_attr /\* \d+ \*/")
    assert len(records) == 2, done.stderr[-4000:]
    record = records[1]
    assert int(record["Vec size"]) == 2
    assert int(record["Type"]) == 5  # "Attribute short": 16-bit channels
    assert int(record["Signed int type"]) == 0
    assert int(record["Normalized int type"]) == 1
    assert int(record["Read as int/uint"]) == 0
