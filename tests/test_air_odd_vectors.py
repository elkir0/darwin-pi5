"""Vectors of a length NIR does not have, run on softpipe and by this Mac's own GPU.

NIR has vectors of 1 to 5, 8 and 16 components.  LLVM's InstCombine makes others: ``ushort(p.z)``
of a uint3 is lane 4 of a <6 x i16>.  The translator refused those by name (CMImaging's
<10 x float>); it holds them in the next size NIR has now, and what depends on the number of lanes
-- memory, shuffles, bitcasts, constants -- counts LLVM's.  The fault and the first kernels of
odd_vectors.ll are Project Malum's (commit 4c33a2c).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
import subprocess
from collections.abc import Callable
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_to_nir.c", "air_intrinsics.c", "air_metal.c")
THREADS = 12

METAL = """
#include <metal_stdlib>
using namespace metal;
#define VECTOR(type, n) typedef type type##_##n __attribute__((ext_vector_type(n)))
VECTOR(uint, 6);
VECTOR(uint, 7);
VECTOR(int, 9);
VECTOR(float, 9);
VECTOR(float, 10);
VECTOR(half, 7);
VECTOR(float, 7);
VECTOR(uchar, 9);
VECTOR(ushort, 10);
#define KERNEL(name) kernel void name(device const uint *in [[buffer(0)]], \
    device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]])
#define EACH(n) for (uint i = 0; i < n; i++)

// the compiler's own: a <6 x i16> out of a uint3
KERNEL(lane_of_a_local)
{
    uint3 p = *(device const packed_uint3 *)(in + t) + t;
    thread const ushort *h = (thread const ushort *)&p;
    out[t] = h[4] + h[1];
}

KERNEL(lanes_of_a_union)
{
    union { uint3 p; ushort h[6]; } u;
    u.p = *(device const packed_uint3 *)(in + t) + t;
    ((device ushort4 *)out)[t] = ushort4(u.h[0], u.h[2], u.h[4], u.h[5]);
}

// asked for
KERNEL(in_memory)
{
    device const uint_6 *a = (device const uint_6 *)in;
    ((device uint_6 *)out)[t] = a[t] * 3 + (a[t + 1] ^ 5);
}

KERNEL(ten_sums)
{
    float_10 sum = 0;
    for (uint k = 0; k < 3 + (in[t] & 3); k++) {
        float_10 v;
        EACH(10) v[i] = float(in[(t + k * 10 + i) & 127] & 1023);
        sum += v * (float(k) + 0.5f);
    }
    EACH(10) out[t * 16 + i] = as_type<uint>(sum[i]);
}

static __attribute__((noinline)) uint_7 mixed(uint_7 a, uint_7 b, uint k)
{
    return k & 1 ? (a ^ b) + k : a - b * k;
}

KERNEL(through_a_function)
{
    uint_7 a, b;
    EACH(7) { a[i] = in[t + i]; b[i] = in[t + 9 - i]; }
    a = mixed(a, b, t);
    EACH(7) out[t * 16 + i] = a[i];
}

KERNEL(greater_of)
{
    int_9 a, b;
    EACH(9) { a[i] = int(in[t + i]); b[i] = int(in[t + 20 - i]); }
    int_9 more = __builtin_convertvector(a > b, int_9);
    a = a * more + b * (1 - more);
    EACH(9) out[t * 16 + i] = uint(a[i]);
}

KERNEL(to_half_and_back)
{
    float_7 a;
    EACH(7) a[i] = float(in[t + i] & 2047) * 0.25f;
    half_7 h = __builtin_convertvector(a, half_7) + 1.0h;
    a = __builtin_convertvector(h, float_7);
    EACH(7) out[t * 16 + i] = as_type<uint>(a[i]);
}

KERNEL(nine_bytes)
{
    uchar_9 b;
    EACH(9) b[i] = uchar(in[t + i] >> i);
    b = b * 3 + uchar(t);
    EACH(9) out[t * 16 + i] = b[i];
}

KERNEL(ten_halves_of_words)
{
    union { uint word[5]; ushort_10 half_words; } u;
    EACH(5) u.word[i] = in[t + i];
    u.half_words = u.half_words * 3 + ushort(t);
    EACH(5) out[t * 8 + i] = u.word[i];
}

kernel void in_threadgroup_memory(device const uint *in [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  threadgroup uint_6 *kept [[threadgroup(0)]],
                                  uint t [[thread_position_in_grid]])
{
    uint_6 a;
    EACH(6) a[i] = in[t + i];
    kept[1] = a;
    kept[0] = a + 1;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    a = kept[in[t] & 1] * 3 ^ kept[1];
    EACH(6) out[t * 8 + i] = a[i];
}
"""

# 64 bytes a thread, no two of them alike and with every bit used somewhere
WORDS = [(0x01234567 * (i + 3) * 2654435761) & 0xFFFFFFFF for i in range(16 * (THREADS + 4))]
INPUT = struct.pack(f"<{len(WORDS)}I", *WORDS)


def halves(words: list[int]) -> list[int]:
    return list(struct.unpack(f"<{2 * len(words)}H", struct.pack(f"<{len(words)}I", *words)))


def words_of(fmt: str, *values: int) -> bytes:
    return struct.pack("<" + fmt, *values)


def local(w: list[int]) -> bytes:
    h = halves(w[:3])
    return words_of("6HI", h[5], h[4], h[3], 0, h[1], h[0], 2**32 - 4)


def join(w: list[int]) -> bytes:
    return words_of("4I", w[5], w[5], w[0], w[1])


def phi(w: list[int], t: int) -> bytes:
    h = halves(w[:3])
    return words_of("6H", *(h if t & 1 else [11, h[1], 13, h[3], 15, h[5]]))


def index(w: list[int], t: int) -> bytes:
    h = halves(w[:3])
    h[5 - t % 6] = h[t % 6]
    return words_of("6H", *h)


def choice(w: list[int], t: int) -> bytes:
    second = words_of("7I", *range(21, 28))
    return (words_of("7I", *w[:7]) if t % 2 == 0 else bytes(28)) + bytes(4) + second


# what each kernel of odd_vectors.ll writes at the start of its thread's 64 bytes; the rest is zero
FIXTURE: dict[str, Callable[[list[int], int], bytes]] = {
    "odd_halves": lambda w, t: words_of("3H", *(x & 0xFFFF for x in w[:3])),
    "odd_last": lambda w, t: words_of("H", w[2] & 0xFFFF),
    "odd_build": lambda w, t: words_of("6H", 1, w[0] & 0xFFFF, 3, w[1] & 0xFFFF, w[2] & 0xFFFF, 6),
    "odd_constant": lambda w, t: words_of("7I", *((w[i] + i + 1) & 0xFFFFFFFF for i in range(7))),
    "odd_zero": lambda w, t: words_of("6H4i", 0, w[0] & 0xFFFF, 0, 0, 0, 0, -1, -2, -3, -4),
    "odd_local": lambda w, t: local(w),
    "odd_join": lambda w, t: join(w),
    "odd_long": lambda w, t: words_of("6I", *w[1:12:2]),
    "odd_bytes": lambda w, t: words_of("3I", *w[:3])[:9],
    "odd_repack": lambda w, t: words_of("3I", *w[:3])[::-1],
    "odd_phi": phi,
    "odd_index": index,
    "odd_choice": choice,
}

REFUSED = {
    "wide_17": "a vector of 17 elements, which NIR has no register for",
    "dot_6": "air.dot of a vector of 6 elements",
}

# Apple's compiler puts the threads of these two 32 or 48 bytes apart, where the code says 64 (macOS
# 27.0.1, M4; Metal's own compiler never writes such a place): one thread is compared
ONE_THREAD = ["odd_constant", "odd_long"]


@pytest.fixture(scope="module")
def folder(tmp_path_factory: pytest.TempPathFactory) -> Path:
    out = tmp_path_factory.mktemp("odd_vectors")
    (out / "in.bin").write_bytes(INPUT)
    return out


@pytest.fixture(scope="module")
def softpipe(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    return ak.build_harness(dylib, tmp_path_factory.mktemp("odd_vectors_softpipe"))


@pytest.fixture(scope="module")
def fixture_modules(folder: Path) -> dict[str, Path]:
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("no llvm-as")
    return ak.assemble_kernels(llvm_as, "odd_vectors", folder)


@pytest.fixture(scope="module")
def metallib(folder: Path) -> Path:
    ak.require_metal()
    return ak.compile_metal(METAL, folder, "odd_kernels")


@pytest.fixture(scope="module")
def metal_modules(folder: Path, metallib: Path) -> dict[str, Path]:
    return ak.cut_bitcode(metallib, folder)


def run(harness: Path, module: Path, kernel: str, folder: Path, **how) -> bytes:
    files = (folder / "in.bin", folder / "out.bin")
    done = ak.run_kernel(harness, module, kernel, THREADS, *files, software=True, **how)
    assert done.returncode == 0, done.stderr[-2000:]
    return files[1].read_bytes()


def expected(kernel: str, threads: int = THREADS) -> bytes:
    answer = b"".join(
        FIXTURE[kernel](WORDS[16 * t : 16 * t + 16], t).ljust(64, b"\0") for t in range(threads)
    )
    return answer.ljust(1 << 18, b"\0")


@pytest.mark.parametrize("kernel", FIXTURE)
def test_fixture(softpipe: Path, fixture_modules, folder: Path, kernel: str) -> None:
    got = run(softpipe, fixture_modules[kernel], kernel, folder)
    assert got[: 64 * THREADS].hex(" ", 4) == expected(kernel)[: 64 * THREADS].hex(" ", 4)
    assert got == expected(kernel)


@pytest.mark.parametrize("kernel", FIXTURE)
def test_fixture_with_the_pis_64_bit_code(
    softpipe: Path, fixture_modules, folder: Path, kernel: str
) -> None:
    how = {"extra_env": {"RWA_LOWER_INT64": "1"}}
    assert run(softpipe, fixture_modules[kernel], kernel, folder, **how) == expected(kernel)


def test_fixture_is_what_the_mac_answers(folder: Path) -> None:
    ak.require_metal()
    library = ak.link_fixture("odd_vectors", folder)
    rest = [kernel for kernel in FIXTURE if kernel not in ONE_THREAD]
    for threads, kernels in ((THREADS, rest), (1, ONE_THREAD)):
        answers = ak.mac_answers(library, kernels, threads, folder / "in.bin", folder)
        for kernel, answer in answers.items():
            assert answer == expected(kernel, threads), kernel


def test_metal_kernels(softpipe: Path, metallib: Path, metal_modules, folder: Path) -> None:
    kernels = list(metal_modules)
    answers = ak.mac_answers(metallib, kernels, THREADS, folder / "in.bin", folder)
    for kernel in kernels:
        assert any(answers[kernel]), f"{kernel} writes nothing"
        got = run(softpipe, metal_modules[kernel], kernel, folder)
        assert got.hex(" ", 4)[:4000] == answers[kernel].hex(" ", 4)[:4000], kernel
        assert got == answers[kernel], kernel


def test_metal_kernels_have_odd_vectors(folder: Path, metallib: Path) -> None:
    """Of every kernel, or the comparison above says nothing about them."""
    command = [
        "xcrun",
        "--sdk",
        "macosx",
        "metal",
        "-S",
        "-emit-llvm",
        "odd_kernels.metal",
        "-o",
        "-",
    ]
    done = subprocess.run(command, cwd=folder, capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stderr
    bodies = re.findall(r"^define [^@]*@(\w+)\(.*?^}", done.stdout, re.M | re.S)
    texts = re.split(r"^define ", done.stdout, flags=re.M)[1:]
    plain = [
        name
        for name, text in zip(bodies, texts, strict=True)
        if not re.search(r"<(?:6|7|9|1[0-5]) x ", text)
    ]
    assert len(bodies) >= 10 and not plain


@pytest.mark.parametrize("kernel", REFUSED)
def test_refused_by_name(softpipe: Path, fixture_modules, folder: Path, kernel: str) -> None:
    files = (folder / "in.bin", folder / "out.bin")
    done = ak.run_kernel(softpipe, fixture_modules[kernel], kernel, 1, *files, software=True)
    assert done.returncode == 1
    assert REFUSED[kernel] in done.stderr


def test_the_v3d_compiler_takes_them(
    tmp_path_factory: pytest.TempPathFactory, fixture_modules, metal_modules, folder: Path
) -> None:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES, tree_name="mesa-host-v3d")
    harness = ak.build_harness(dylib, tmp_path_factory.mktemp("odd_vectors_v3d"))
    files = (folder / "in.bin", folder / "out.bin")
    for kernel, module in (fixture_modules | metal_modules).items():
        if kernel in REFUSED:
            continue
        done = ak.run_kernel(harness, module, kernel, 1, *files, software=False)
        assert done.returncode == 0, f"{kernel}: {done.stderr[-2000:]}"
