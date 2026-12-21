"""Texture views with a swizzle, honoured where the view is sampled.

``newTextureViewWithPixelFormat:...swizzle:`` reorders the channels a shader reads through a
view (a BGRA layer shown as RGBA, a one-channel texture read as ``rrr1``). The swizzle travels
through the library's contract (``rwa_texture_view_swizzled``, tools/gpu/air/air_metal.h) into
the Gallium sampler view made when the view is bound to a shader (``bind_stage``,
tools/gpu/air/air_metal.c), composed with the swizzle the format already needs rather than
substituted for it.

Each case makes a one-texel texture with distinct channel values, binds a view of it with a
swizzle, and reads the texel back through a kernel's ``read()`` (a txf, so no sampler
argument); the four floats the kernel writes are compared with the values the swizzle names.
The identity goes through ``rwa_texture_view`` -- the call every caller before swizzles had --
and must read exactly as it always did. On host-v3d the fake kernel computes nothing, so the
test there is that the pipeline and its swizzled sampler view compile and the process does not
abort. Skips when a build or the Metal toolchain is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak

# One texel read through texture index 0, its four channels written as float bits to buffer 1.
KERNEL = """
#include <metal_stdlib>
using namespace metal;

kernel void swz(texture2d<float, access::read> tex [[texture(0)]],
                device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]])
{
    float4 c = tex.read(uint2(0, 0));
    out[0] = as_type<uint>(c.x);
    out[1] = as_type<uint>(c.y);
    out[2] = as_type<uint>(c.z);
    out[3] = as_type<uint>(c.w);
}
"""

RGBA8UNORM = 70
BGRA8UNORM = 80
R8UNORM = 10

# (name, pixel format, the texel's bytes in memory, swizzle, the four channels the view must
# read, each as the byte that names it -- 255 is the constant One, 0 the constant Zero). The
# colour is the same in every four-channel case: R 64, G 128, B 192, A 255.
CASES = [
    ("identity", RGBA8UNORM, bytes([64, 128, 192, 255]), "rgba", (64, 128, 192, 255)),
    ("bgra", RGBA8UNORM, bytes([64, 128, 192, 255]), "bgra", (192, 128, 64, 255)),
    ("rrr1", RGBA8UNORM, bytes([64, 128, 192, 255]), "rrr1", (64, 64, 64, 255)),
    ("0g1a", RGBA8UNORM, bytes([64, 128, 192, 255]), "0g1a", (0, 128, 255, 255)),
    # the same colour held in a BGRA8 texture: the format's own reorder must still happen
    ("bgra_format_identity", BGRA8UNORM, bytes([192, 128, 64, 255]), "rgba", (64, 128, 192, 255)),
    ("bgra_format_bgra", BGRA8UNORM, bytes([192, 128, 64, 255]), "bgra", (192, 128, 64, 255)),
    # a format with one channel keeps reading its missing ones as 0 and 1 under a swizzle
    # that names them: the view's swizzle composes with the format's, it does not replace it
    ("r8_rrr1", R8UNORM, bytes([128]), "rrr1", (128, 128, 128, 255)),
    ("r8_0g1a", R8UNORM, bytes([128]), "0g1a", (0, 0, 255, 255)),
]


@pytest.fixture(scope="module")
def module(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_metal()
    out = tmp_path_factory.mktemp("swizzle")
    modules = ak.cut_bitcode(
        ak.compile_metal(KERNEL, out, "swizzle"), tmp_path_factory.mktemp("swizzle_bc")
    )
    return modules["swz"]


@pytest.fixture(scope="module")
def host_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("swizzle_host"))


@pytest.fixture(scope="module")
def v3d_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_v3d()
    return ak.build_harness(ak.V3D_DYLIB, tmp_path_factory.mktemp("swizzle_v3d"))


def run_case(harness: Path, module: Path, case: tuple, out_dir: Path, software: bool):
    name, pixel_format, texel, swizzle, _ = case
    tex = out_dir / f"{name}.tex"
    tex.write_bytes(texel)
    inp = out_dir / "in.bin"
    inp.write_bytes(b"\0" * 4)
    out = out_dir / f"{name}.out"
    done = ak.run_kernel(
        harness,
        module,
        "swz",
        1,
        inp,
        out,
        software=software,
        texture=(tex, pixel_format, 1, 1, swizzle),
    )
    return done, out


@pytest.mark.parametrize("case", CASES, ids=[c[0] for c in CASES])
def test_view_swizzle_on_softpipe(
    case: tuple, module: Path, host_harness: Path, tmp_path: Path
) -> None:
    """The four channels read through the view are the ones the swizzle names."""
    done, out = run_case(host_harness, module, case, tmp_path, software=True)
    assert done.returncode == 0, done.stderr
    got = struct.unpack_from("<4f", out.read_bytes(), 0)
    want = tuple(v / 255 for v in case[4])
    for g, w in zip(got, want, strict=True):
        assert abs(g - w) <= 1e-6, f"{case[0]}: read {got}, the swizzle names {want}"


@pytest.mark.parametrize("case", CASES, ids=[c[0] for c in CASES])
def test_view_swizzle_compiles_on_v3d(
    case: tuple, module: Path, v3d_harness: Path, tmp_path: Path
) -> None:
    """The pipeline and its swizzled sampler view compile; the fake kernel computes nothing."""
    done, _ = run_case(v3d_harness, module, case, tmp_path, software=False)
    assert done.returncode == 0, f"{case[0]}: rc={done.returncode} stderr={done.stderr[-400:]}"
