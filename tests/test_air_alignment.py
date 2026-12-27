"""A float4 that does not start at a multiple of 16 bytes, on softpipe and in the V3D's code.

Metal lets a float4 read or written through a cast float pointer start at any float, and AIR calls
it 16-byte aligned all the same (MetalPerformanceShaders' convolutions).  By Mesa's account the
V3D's memory unit wraps a vector at a multiple of 16 bytes, its last floats coming from in front of
its first: such a vector has to be four accesses, and one that is aligned has to stay a single one,
or every shader pays for it.  softpipe does not wrap, so the results alone do not say: what the
V3D's compiler ends with (``V3D_DEBUG=cs``) is read too.  The fault and the first kernels of
buffer_alignment.ll are Project Malum's (commit 78ab025).

A float whose offset is known and is no multiple of 4 is read and written in bytes and halves
(``tools/gpu/mesa-patches/0032``), and what is read in front of a constant buffer is 0: a GLSL
program that calls texture2D() reads its LOD bias at byte -1 of its uniforms, once Apple has made
AIR of it, and VLC died there each time it started a film.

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
from tests import mesa_patched

SOURCES = ("air_to_nir.c", "air_metal.c")
THREADS = 64

# what each kernel of buffer_alignment.ll copies: floats in a vector, floats from one to the next
FIXTURE = {
    "device_apart_20": (4, 5),
    "constant_apart_20": (4, 5),
    "device_apart_16": (4, 4),
    "constant_apart_16": (4, 4),
    "pairs_apart_12": (2, 3),
}

METAL = """
#include <metal_stdlib>
using namespace metal;
#define ARGUMENTS device float *out [[buffer(1)]], uint t [[thread_position_in_grid]]

kernel void cast_device(device const float *in [[buffer(0)]], ARGUMENTS)
{
    *(device float4 *)(out + t * 5) = *(device const float4 *)(in + (t ^ 1) * 5);
}

kernel void cast_constant(constant float *in [[buffer(0)]], ARGUMENTS)
{
    *(device float4 *)(out + t * 5) = *(constant float4 *)(in + (t ^ 1) * 5);
}

kernel void array_of_float4(device const float4 *in [[buffer(0)]], ARGUMENTS)
{
    ((device float4 *)out)[t] = in[t ^ 1];
}

kernel void member_of_a_struct(device const float4x4 *in [[buffer(0)]], ARGUMENTS)
{
    ((device float4 *)out)[t] = in[t >> 2][(t & 3) ^ 1];
}

#define LOAD(NAME, SPACE, TYPE, BYTE)                                                           \
    kernel void NAME(SPACE const char *in [[buffer(0)]], device TYPE *out [[buffer(1)]])        \
    {                                                                                           \
        *out = *(SPACE const TYPE *)(in + BYTE);                                                \
    }
#define STORE(NAME, TYPE, BYTE)                                                                 \
    kernel void NAME(device const TYPE *in [[buffer(0)]], device char *out [[buffer(1)]])       \
    {                                                                                           \
        *(device TYPE *)(out + BYTE) = *in;                                                     \
    }

LOAD(load_ubo_1, constant, float, 1)
LOAD(load_ubo_2, constant, float, 2)
LOAD(load_ubo_3, constant, float, 3)
LOAD(load_ubo_vector_1, constant, float4, 1)
LOAD(load_ssbo_3, device, float, 3)
LOAD(load_ssbo_vector_2, device, float4, 2)
STORE(store_ssbo_1, float, 1)
STORE(store_ssbo_2, float, 2)
STORE(store_ssbo_3, float, 3)
STORE(store_ssbo_vector_1, float4, 1)
LOAD(before_1, constant, float, -1)
LOAD(before_4, constant, float, -4)
LOAD(before_vector_16, constant, float4, -16)

vertex float4 corner(uint v [[vertex_id]])
{
    return float4(float(v & 1) * 2 - 1, float(v >> 1) * 2 - 1, 0, 1);
}

// what is made of texture2D(picture, float2(0.5)) * color
fragment float4 texture2D_times(texture2d<float> picture [[texture(0)]], sampler s [[sampler(0)]],
                                constant char *uniforms [[buffer(0)]])
{
    float lod_bias = *(constant float *)(uniforms - 1);
    return picture.sample(s, float2(0.5), bias(lod_bias)) * *(constant float4 *)uniforms;
}
"""
COMPILED = {
    "cast_device": (4, 5),
    "cast_constant": (4, 5),
    "array_of_float4": (4, 4),
    "member_of_a_struct": (4, 4),
}
COPIES = FIXTURE | COMPILED

# a vector or a number at a byte that is no multiple of 4: (the first byte, how many)
OFF_A_WORD = {
    "load_ubo_1": (1, 4),
    "load_ubo_2": (2, 4),
    "load_ubo_3": (3, 4),
    "load_ubo_vector_1": (1, 16),
    "load_ssbo_3": (3, 4),
    "load_ssbo_vector_2": (2, 16),
    "store_ssbo_1": (1, 4),
    "store_ssbo_2": (2, 4),
    "store_ssbo_3": (3, 4),
    "store_ssbo_vector_1": (1, 16),
}

INPUT = struct.pack("<512f", *(k + 0.5 for k in range(512)))


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("no llvm-as")
    ak.require_metal()
    out = tmp_path_factory.mktemp("alignment")
    metallib = ak.compile_metal(METAL, out, "alignment")
    return ak.assemble_kernels(llvm_as, "buffer_alignment", out) | ak.cut_bitcode(metallib, out)


@pytest.fixture(scope="module")
def softpipe(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    return ak.build_harness(dylib, tmp_path_factory.mktemp("alignment_softpipe"))


def v3d_library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES, tree_name="mesa-host-v3d")
    return mesa_patched.with_mesa_patch(dylib, "0032", "mesa-host-v3d")


@pytest.fixture(scope="module")
def v3d(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.build_harness(v3d_library(tmp_path_factory), tmp_path_factory.mktemp("alignment_v3d"))


def result(harness: Path, module: Path, kernel: str, out: Path) -> list[float]:
    (out / "in.bin").write_bytes(INPUT)
    files = (out / "in.bin", out / "out.bin")
    done = ak.run_kernel(harness, module, kernel, THREADS, *files, software=True)
    assert done.returncode == 0, done.stderr[-2000:]
    return list(struct.unpack("<512f", files[1].read_bytes()[:2048]))


def listing(harness: Path, module: Path, kernel: str, out: Path) -> list[str]:
    """The NIR of one program as the V3D's compiler prints it: as it is given, then as it is when
    memory accesses have been split and joined, before the compiler's own instructions."""
    (out / "in.bin").write_bytes(INPUT)
    files = (out / "in.bin", out / "out.bin")
    done = ak.run_kernel(
        harness, module, kernel, 1, *files, software=False, extra_env={"V3D_DEBUG": "cs"}
    )
    assert done.returncode == 0, done.stderr[-2000:]
    given, last = done.stderr.split("pre-opt VIR:")[0].split(" NIR:")[1:]
    return [given, last]


def accesses(nir: str) -> list[tuple[str, int]]:
    """The loads, then the stores, as (memory, words)."""
    found = [
        (f"load {memory}", int(words or 1))
        for words, memory in re.findall(r"\b32(?:x(\d))? +%\d+ = @load_(ssbo|ubo|shared)\b", nir)
    ]
    for memory, mask in re.findall(r"@store_(ssbo|shared)\b.*?wrmask=([xyzw]+)", nir):
        found.append((f"store {memory}", len(mask)))
    assert found, "no access to memory in the listing"
    return found


@pytest.mark.parametrize("kernel", COPIES)
def test_results(softpipe: Path, modules: dict[str, Path], tmp_path: Path, kernel: str) -> None:
    words, step = COPIES[kernel]
    expected = [0.0] * 512
    for t in range(THREADS):
        for i in range(words):
            expected[t * step + i] = (t ^ 1) * step + i + 0.5
    assert result(softpipe, modules[kernel], kernel, tmp_path) == expected


@pytest.mark.parametrize("kernel", COPIES)
def test_v3d_vector_only_where_aligned(
    v3d: Path, modules: dict[str, Path], tmp_path: Path, kernel: str
) -> None:
    words, step = COPIES[kernel]
    source = "load ubo" if "constant" in kernel else "load ssbo"
    whole = [(source, words), ("store ssbo", words)]
    each = [(source, 1)] * words + [("store ssbo", 1)] * words
    aligned = step * 4 % 16 == 0
    given, last = listing(v3d, modules[kernel], kernel, tmp_path)
    assert accesses(last) == (whole if aligned else each)
    # what the offset proves is said before the compiler starts: it joins again most of what it
    # splits, but unrolls a loop or not by the size it sees (SceneKit's bloom: 54 or 110)
    claims = re.findall(r"@(?:load|store)_(?:ssbo|ubo)\b.*?align_mul=(\d+)", given)
    assert [int(claim) >= 16 for claim in claims] == [aligned] * 2, claims


def test_threadgroup_memory(
    softpipe: Path, v3d: Path, modules: dict[str, Path], tmp_path: Path
) -> None:
    kernel = "threadgroup_unaligned"
    expected = []
    for t in range(THREADS):
        vector = [t * 4 + i + 0.5 for i in range(4)]
        at = t % 3 + 1
        expected += ([0.0] * at + vector)[:4] + vector
    assert result(softpipe, modules[kernel], kernel, tmp_path) == expected
    found = accesses(listing(v3d, modules[kernel], kernel, tmp_path)[1])
    # the vector at floats 1 to 3 in fours, the ones at 0 and 4 whole
    assert sorted(w for memory, w in found if memory == "store shared") == [1, 1, 1, 1, 4, 4]
    assert sorted(w for memory, w in found if memory == "load shared") == [1, 1, 1, 1, 4]


def bytes_of(nir: str, access: str) -> list[int]:
    """Every byte of the buffer that each @load_ or @store_ named `access` touches, in order."""
    found: list[int] = []
    for line in nir.splitlines():
        if f"@{access} " not in line:
            continue
        at = int(re.findall(r"%\d+ \(0x([0-9a-f]+)", line)[-1], 16)
        if access.startswith("load"):
            bits, many = re.search(r"\b(8|16|32)(?:x(\d+))? +%\d+ = ", line).groups()
        else:
            value = re.search(r"\((%\d+)", line)[1]
            bits = re.search(rf"\b(8|16|32)(?:x\d+)? +{value} = ", nir)[1]
            many = len(re.search(r"wrmask=([xyzw]+)", line)[1])
        size = int(bits) // 8
        # the memory unit takes a half on a multiple of 2 only, and a word on one of 4
        assert at % size == 0, line
        found += range(at, at + size * int(many or 1))
    return sorted(found)


@pytest.mark.parametrize("kernel", OFF_A_WORD)
def test_v3d_off_a_word(v3d: Path, modules: dict[str, Path], tmp_path: Path, kernel: str) -> None:
    at, size = OFF_A_WORD[kernel]
    access = re.match(r"(load|store)_(ubo|ssbo)", kernel)[0]
    last = listing(v3d, modules[kernel], kernel, tmp_path)[1]
    assert bytes_of(last, access) == list(range(at, at + size))


@pytest.mark.parametrize("kernel", ["before_1", "before_4", "before_vector_16"])
def test_in_front_of_a_constant_buffer(
    softpipe: Path, v3d: Path, modules: dict[str, Path], tmp_path: Path, kernel: str
) -> None:
    assert result(softpipe, modules[kernel], kernel, tmp_path) == [0.0] * 512
    assert "@load_ubo" not in listing(v3d, modules[kernel], kernel, tmp_path)[0]


@pytest.mark.parametrize("software", [False, True], ids=["v3d", "softpipe"])
def test_texture2d_of_a_glsl_program(
    tmp_path_factory: pytest.TempPathFactory,
    modules: dict[str, Path],
    tmp_path: Path,
    software: bool,
) -> None:
    """The V3D compiles the draw; softpipe draws it, and the bias it reads is 0."""
    if software:
        dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    else:
        dylib = v3d_library(tmp_path_factory)
    harness = ak.build_harness(dylib, tmp_path, ak.ROOT / "tests" / "air_draw_host.c")
    env = {**os.environ, **ak.ALWAYS_ENV, **({"RWA_SOFTWARE": "1"} if software else {})}
    uniforms, picture, out = (tmp_path / f"{name}.bin" for name in ("uniforms", "picture", "out"))
    uniforms.write_bytes(struct.pack("<4f", 1.0, 0.5, 0.25, 1.0))
    picture.write_bytes(struct.pack("<4f", 0.5, 0.5, 1.0, 1.0))
    draw = [str(harness), "--no-attrs", *([] if software else ["--no-clear"])]
    draw += ["--fs-buf", f"0:{uniforms}", "--fs-tex", f"{picture}:125:1:1"]
    draw += [str(modules["corner"]), "corner", str(modules["texture2D_times"]), "texture2D_times"]
    draw += ["0", "-", "0", "125" if software else "115", str(out)]
    done = subprocess.run(draw, env=env, capture_output=True, text=True, timeout=120, check=False)
    assert done.returncode == 0, done.stderr[-2000:]
    if software:
        assert struct.unpack("<4f", out.read_bytes()) == (0.5, 0.25, 0.25, 1.0)
