"""A float4 that does not start at a multiple of 16 bytes, on softpipe and in the V3D's code.

Metal lets a float4 read or written through a cast float pointer start at any float, and AIR calls
it 16-byte aligned all the same (MetalPerformanceShaders' convolutions).  By Mesa's account the
V3D's memory unit wraps a vector at a multiple of 16 bytes, its last floats coming from in front of
its first: such a vector has to be four accesses, and one that is aligned has to stay a single one,
or every shader pays for it.  softpipe does not wrap, so the results alone do not say: what the
V3D's compiler ends with (``V3D_DEBUG=cs``) is read too.  The fault and the first kernels of
buffer_alignment.ll are Project Malum's (commit 78ab025).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak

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
"""
COMPILED = {
    "cast_device": (4, 5),
    "cast_constant": (4, 5),
    "array_of_float4": (4, 4),
    "member_of_a_struct": (4, 4),
}
COPIES = FIXTURE | COMPILED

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


@pytest.fixture(scope="module")
def v3d(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES, tree_name="mesa-host-v3d")
    return ak.build_harness(dylib, tmp_path_factory.mktemp("alignment_v3d"))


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
