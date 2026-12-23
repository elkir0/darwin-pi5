"""air.frexp.* with the exponent stored through a pointer, on softpipe.

Metal's ``frexp(x, thread int &exp)`` returns the mantissa and stores the exponent through
its second argument -- a pointer, which the math families of ``air_intrinsics.c`` resolve as
a number, so every frexp kernel was refused before ("a pointer where a number belongs").
``math_op`` now takes air.frexp.* and air.fast_frexp.* the way it takes sincos: the mantissa
from ``nir_frexp_sig``, the exponent stored through the pointer with ``air_store_ptr`` --
which answers a null pointer as a no-op, so ``frexp(x, *(thread int *)nullptr)`` translates
too -- computed at 32 bits and rounded back once. Both drivers behind the library lower the
two NIR opcodes themselves (``nir_to_tgsi.c`` and ``vir.c`` run ``nir_lower_frexp``), which
is why the translator emits them rather than a decomposition of its own. The exponent is a
32-bit integer whatever the mantissa's type: Apple's compiler emits ``air.frexp.f16`` over
an i32 alloca and ``air.frexp.v4f32`` over a <4 x i32> one (read off the AIR this test
compiles).

The kernels are compiled here with Apple's metal and dispatched through
``tests/air_kernel_host.c`` against a libdtv-air.dylib relinked from the read-only Mesa host
build with the worktree's translator (``build_patched_library``). Float32 denormals are not
tested: ``nir_lower_frexp``, which both drivers run, does not normalize a denormal input, so
the answer there is the lowering's and not the translator's. Half denormals are tested -- a
half is computed at 32 bits, where it is normal.

Skips when the Metal toolchain, llvm-as, ninja or the read-only host build tree is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import math
import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_to_nir.c", "air_intrinsics.c")

METAL = """
#include <metal_stdlib>
using namespace metal;

kernel void frexp_f32(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                      uint t [[thread_position_in_grid]])
{
    int e = 0;
    float m = frexp(in[t], e);
    out[2 * t] = m;
    out[2 * t + 1] = as_type<float>(e);
}

kernel void frexp_fast(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                       uint t [[thread_position_in_grid]])
{
    int e = 0;
    float m = fast::frexp(in[t], e);
    out[2 * t] = m;
    out[2 * t + 1] = as_type<float>(e);
}

kernel void frexp_f16(device const half *in [[buffer(0)]], device float *out [[buffer(1)]],
                      uint t [[thread_position_in_grid]])
{
    int e = 0;
    half m = frexp(in[t], e);
    out[2 * t] = (float)m;
    out[2 * t + 1] = as_type<float>(e);
}

kernel void frexp_v4(device const float4 *in [[buffer(0)]], device float *out [[buffer(1)]],
                     uint t [[thread_position_in_grid]])
{
    int4 e = int4(0);
    float4 m = frexp(in[t], e);
    out[8 * t + 0] = m.x;
    out[8 * t + 1] = m.y;
    out[8 * t + 2] = m.z;
    out[8 * t + 3] = m.w;
    out[8 * t + 4] = as_type<float>(e.x);
    out[8 * t + 5] = as_type<float>(e.y);
    out[8 * t + 6] = as_type<float>(e.z);
    out[8 * t + 7] = as_type<float>(e.w);
}

kernel void frexp_null(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                       uint t [[thread_position_in_grid]])
{
    out[t] = frexp(in[t], *(thread int *)nullptr);
}
"""

# The fast_ name directly, which this compiler does not emit (fast::frexp compiles to
# air.frexp.f32 with fast flags on the call): a hand-written module calling
# air.fast_frexp.f32, in the shape Apple's compiler emits for frexp_f32 above. Built from
# pieces so no source line is over the line length; each piece of a long IR line joins its
# neighbours into one line of the module.
DATALAYOUT = (
    "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-"
    "v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-"
    "v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
)
FAST_NAME_LL = (
    "\n".join(
        [
            "; air.fast_frexp.f32 by name, the spelling older AIR uses for fast::frexp.",
            'source_filename = "frexp_fastname"',
            f'target datalayout = "{DATALAYOUT}"',
            'target triple = "air64-apple-darwin16.5.0"',
            "",
            "define void @frexp_fastname(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {",
            "  %e = alloca i32, align 4",
            "  store i32 0, ptr %e, align 4",
            "  %t = zext i32 %tid to i64",
            "  %ii = getelementptr inbounds float, ptr addrspace(1) %in, i64 %t",
            "  %x = load float, ptr addrspace(1) %ii, align 4",
            "  %m = call float @air.fast_frexp.f32(float %x, ptr %e)",
            "  %s = shl i32 %tid, 1",
            "  %s64 = zext i32 %s to i64",
            "  %o = getelementptr inbounds float, ptr addrspace(1) %out, i64 %s64",
            "  store float %m, ptr addrspace(1) %o, align 4",
            "  %ef = load float, ptr %e, align 4",
            "  %s1 = or i32 %s, 1",
            "  %s164 = zext i32 %s1 to i64",
            "  %o2 = getelementptr inbounds float, ptr addrspace(1) %out, i64 %s164",
            "  store float %ef, ptr addrspace(1) %o2, align 4",
            "  ret void",
            "}",
            "",
            "declare float @air.fast_frexp.f32(float, ptr)",
            "",
            "!air.kernel = !{!0}",
            "!air.version = !{!1}",
            "!air.language_version = !{!2}",
            "!0 = !{ptr @frexp_fastname, !3, !4}",
            "!1 = !{i32 2, i32 4, i32 0}",
            '!2 = !{!"Metal", i32 2, i32 4, i32 0}',
            "!3 = !{}",
            "!4 = !{!5, !6, !7}",
            '!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", '
            '!"air.address_space", i32 1, !"air.arg_type_size", i32 4, '
            '!"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", '
            '!"air.arg_name", !"in"}',
            '!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", '
            '!"air.address_space", i32 1, !"air.arg_type_size", i32 4, '
            '!"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", '
            '!"air.arg_name", !"out"}',
            '!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", '
            '!"air.arg_name", !"tid"}',
        ]
    )
    + "\n"
)

F32_VALUES = [
    0.0,
    -0.0,
    1.0,
    -1.0,
    0.5,
    2.0,
    math.pi,
    -2.5e-3,
    1e30,
    -1e-30,
    6.022e23,
    0.1,
    123456.789,
    -0.75,
    2**127,
    -(2**127),
    1.9999999,
    0.99999994,
    2**-126,
    -(2**-126),
]
F16_VALUES = [
    0.0,
    -0.0,
    1.0,
    -2.0,
    0.1,
    65504.0,
    -65504.0,
    6e-5,
    2**-24,
    3.1415,
    1000.5,
    -0.333,
    2**-14,
    -(2**-14),
]
V4_ROWS = [
    (1.0, 2.0, 3.0, 4.0),
    (0.1, -0.1, 1e30, -1e-30),
    (0.0, -0.0, 0.5, -2.5),
    (math.pi, -math.pi, 2**127, 2**-126),
]


def f32(v: float) -> float:
    return struct.unpack("<f", struct.pack("<f", v))[0]


def f16(v: float) -> float:
    return struct.unpack("<e", struct.pack("<e", v))[0]


def bits(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def as_int(v: float) -> int:
    return struct.unpack("<i", struct.pack("<f", v))[0]


@pytest.fixture(scope="module")
def dylib(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.patched_library(tmp_path_factory, *SOURCES)


@pytest.fixture(scope="module")
def harness(dylib: Path, tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.build_harness(dylib, tmp_path_factory.mktemp("frexp_harness"))


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("frexp")
    metallib = ak.compile_metal(METAL, out, "frexp")
    return ak.cut_bitcode(metallib, tmp_path_factory.mktemp("frexp_bc"))


@pytest.fixture(scope="module")
def fastname_module(tmp_path_factory: pytest.TempPathFactory) -> Path:
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("llvm-as not found")
    out = tmp_path_factory.mktemp("frexp_fastname")
    src = out / "frexp_fastname.ll"
    src.write_text(FAST_NAME_LL)
    bc = out / "frexp_fastname.bc"
    done = subprocess.run(
        [llvm_as, "-o", str(bc), str(src)], capture_output=True, text=True, check=False
    )
    assert done.returncode == 0, done.stderr
    return bc


def run(harness: Path, bitcode: Path, name: str, input_path: Path, out: Path, threads: int):
    done = ak.run_kernel(harness, bitcode, name, threads, input_path, out, software=True)
    assert done.returncode == 0, f"{name}: {done.stdout[-400:]} {done.stderr[-400:]}"
    return out.read_bytes()


def check_pairs(data: bytes, values: list[float], round_to) -> None:
    """out[2t] the mantissa, out[2t+1] the exponent's bits, each exactly expected."""
    got = struct.unpack(f"<{2 * len(values)}f", data[: 8 * len(values)])
    wrong = []
    for i, v in enumerate(values):
        m, e = math.frexp(round_to(v))
        want_m = bits(round_to(m)) if round_to is f16 else bits(m)
        if bits(got[2 * i]) != want_m or as_int(got[2 * i + 1]) != e:
            wrong.append((v, (got[2 * i], as_int(got[2 * i + 1])), (m, e)))
    assert not wrong, f"{len(wrong)} of {len(values)} wrong; first: {wrong[0]}"


def test_frexp_f32(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<f", v) for v in F32_VALUES))
    data = run(
        harness, modules["frexp_f32"], "frexp_f32", inp, tmp_path / "out.bin", len(F32_VALUES)
    )
    check_pairs(data, F32_VALUES, f32)


def test_fast_frexp_f32(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    """fast::frexp compiles to the same air.frexp.f32 with fast flags on the call."""
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<f", v) for v in F32_VALUES))
    data = run(
        harness, modules["frexp_fast"], "frexp_fast", inp, tmp_path / "out.bin", len(F32_VALUES)
    )
    check_pairs(data, F32_VALUES, f32)


def test_frexp_f16(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    """A half is computed at 32 bits and rounded back once; the exponent is still an i32."""
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<e", v) for v in F16_VALUES))
    data = run(
        harness, modules["frexp_f16"], "frexp_f16", inp, tmp_path / "out.bin", len(F16_VALUES)
    )
    check_pairs(data, F16_VALUES, f16)


def test_frexp_v4(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    """A float4 takes a <4 x i32> exponent, stored through the same pointer."""
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<4f", *row) for row in V4_ROWS))
    data = run(harness, modules["frexp_v4"], "frexp_v4", inp, tmp_path / "out.bin", len(V4_ROWS))
    got = struct.unpack(f"<{8 * len(V4_ROWS)}f", data[: 32 * len(V4_ROWS)])
    wrong = []
    for i, row in enumerate(V4_ROWS):
        for c in range(4):
            m, e = math.frexp(f32(row[c]))
            if bits(got[8 * i + c]) != bits(m) or as_int(got[8 * i + 4 + c]) != e:
                wrong.append((row[c], (got[8 * i + c], as_int(got[8 * i + 4 + c])), (m, e)))
    assert not wrong, f"{len(wrong)} wrong; first: {wrong[0]}"


def test_frexp_null_pointer(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    """The exponent pointer may be null: the store is a no-op, the mantissa still returned."""
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<f", v) for v in F32_VALUES))
    data = run(
        harness, modules["frexp_null"], "frexp_null", inp, tmp_path / "out.bin", len(F32_VALUES)
    )
    got = struct.unpack(f"<{len(F32_VALUES)}f", data[: 4 * len(F32_VALUES)])
    wrong = [
        (v, g, math.frexp(f32(v))[0])
        for v, g in zip(F32_VALUES, got, strict=True)
        if bits(g) != bits(math.frexp(f32(v))[0])
    ]
    assert not wrong, f"{len(wrong)} wrong; first: {wrong[0]}"


def test_fast_frexp_by_name(harness: Path, fastname_module: Path, tmp_path: Path) -> None:
    """air.fast_frexp.f32 by name, the spelling this compiler does not emit."""
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<f", v) for v in F32_VALUES))
    data = run(
        harness, fastname_module, "frexp_fastname", inp, tmp_path / "out.bin", len(F32_VALUES)
    )
    got = struct.unpack(f"<{2 * len(F32_VALUES)}f", data[: 8 * len(F32_VALUES)])
    wrong = []
    for i, v in enumerate(F32_VALUES):
        m, e = math.frexp(f32(v))
        if bits(got[2 * i]) != bits(m) or as_int(got[2 * i + 1]) != e:
            wrong.append((v, (got[2 * i], as_int(got[2 * i + 1])), (m, e)))
    assert not wrong, f"{len(wrong)} wrong; first: {wrong[0]}"
