"""64-bit integer kernels, on softpipe with the lowering on and on the V3D's fake kernel.

V3D has no 64-bit ALU. Mesa's GL front end lowers 64-bit operations before the driver sees the
shader, and nothing on this path did: the first 64-bit value reached the v3d compiler, which has
no case for it and calls abort() -- the process that had asked for the pipeline died ("Unknown NIR
ALU inst: u2u64"). ``lower_int64`` (tools/gpu/air/air_metal.c) now runs the lowering with every
option bit, as Mesa's Vulkan driver for the same GPU has it, and the V3D path always runs it.

Each kernel here takes a ``ulong2`` from buffer 0 and writes a ``ulong`` to buffer 1, so the same
arithmetic in Python is the expected value. On softpipe the dispatch runs with
``RWA_LOWER_INT64=1``, which makes the library run the code ``lower_int64`` makes instead of its
own 64-bit instructions -- the arithmetic the Pi's GPU will do, checked on a machine without one.
On host-v3d the fake kernel computes nothing; the test is that the pipeline compiles and the
process does not abort. Skips when either build or the Metal toolchain is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import random
import struct
import subprocess
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from tests.air_kernels import (
    HOST_DYLIB,
    V3D_DYLIB,
    build_harness,
    compile_metal,
    cut_bitcode,
    require_host,
    require_metal,
    require_v3d,
    run_kernel,
)

M = 2**64 - 1


def S(v: int) -> int:
    return v - 2**64 if v >> 63 else v


def f32(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def rtz(a: int, b: int) -> int:
    q = abs(a) // abs(b)
    return -q if (a < 0) != (b < 0) else q


def bf(i: int) -> float:
    return struct.unpack("<f", struct.pack("<I", i))[0]


def half(h: int) -> float:
    return struct.unpack("<e", struct.pack("<H", h))[0]


def hb(v: float) -> int:
    try:
        return struct.unpack("<H", struct.pack("<e", float(v)))[0]
    except OverflowError:
        return 0x7C00 if v > 0 else 0xFC00


def sx(v: int, n: int) -> int:
    return (v & (1 << n) - 1) - ((v >> (n - 1) & 1) << n)


def sat(v: int, lo: int, hi: int) -> int:
    return max(lo, min(hi, v))


def U(v: int) -> int:
    return v & 0xFFFFFFFF


def rev(a: int) -> int:
    return int(f"{a:064b}"[::-1], 2)


# One line a case: name, the Metal expression over (a, b, x, y, s), the same arithmetic in
# Python. a and b are the ulong2's two ulongs, x and y their signed interpretations, s = b & 63.
# The Metal source is generated from this table (the UN macro below), so a case is one line.
CASES: list[tuple[str, str, Callable[[int, int, int, int, int], int]]] = [
    ("u_add", "a + b", lambda a, b, x, y, s: a + b),
    ("u_sub", "a - b", lambda a, b, x, y, s: a - b),
    ("u_mul", "a * b", lambda a, b, x, y, s: a * b),
    ("u_div", "a / (b | 1)", lambda a, b, x, y, s: a // (b | 1)),
    ("u_mod", "a % (b | 1)", lambda a, b, x, y, s: a % (b | 1)),
    ("s_div", "x / (y | 1)", lambda a, b, x, y, s: rtz(x, S(b | 1))),
    ("s_mod", "x % (y | 1)", lambda a, b, x, y, s: x - rtz(x, S(b | 1)) * S(b | 1)),
    ("u_and", "a & b", lambda a, b, x, y, s: a & b),
    ("u_or", "a | b", lambda a, b, x, y, s: a | b),
    ("u_xor", "a ^ b", lambda a, b, x, y, s: a ^ b),
    ("u_not", "~a", lambda a, b, x, y, s: ~a),
    ("u_shl", "a << s", lambda a, b, x, y, s: a << s),
    ("u_shr", "a >> s", lambda a, b, x, y, s: a >> s),
    ("s_shr", "x >> s", lambda a, b, x, y, s: x >> s),
    ("u_lt", "a < b", lambda a, b, x, y, s: a < b),
    ("s_lt", "x < y", lambda a, b, x, y, s: x < y),
    ("u_eq", "a == b", lambda a, b, x, y, s: a == b),
    ("u_sel", "(a & 1) ? a : b", lambda a, b, x, y, s: a if a & 1 else b),
    ("u_min", "min(a, b)", lambda a, b, x, y, s: min(a, b)),
    ("s_max", "max(x, y)", lambda a, b, x, y, s: max(x, y)),
    ("s_abs", "abs(x)", lambda a, b, x, y, s: abs(x)),
    (
        "s_clamp",
        "clamp(x, min(y, 0L), max(y, 0L))",
        lambda a, b, x, y, s: sat(x, min(y, 0), max(y, 0)),
    ),
    ("u_mulhi", "mulhi(a, b)", lambda a, b, x, y, s: a * b >> 64),
    ("s_mulhi", "mulhi(x, y)", lambda a, b, x, y, s: x * y >> 64),
    ("u_pop", "popcount(a)", lambda a, b, x, y, s: bin(a).count("1")),
    ("u_clz", "clz(a)", lambda a, b, x, y, s: 64 - a.bit_length()),
    ("u_ctz", "ctz(a)", lambda a, b, x, y, s: (a & -a).bit_length() - 1 if a else 64),
    ("u_rot", "rotate(a, b & 63)", lambda a, b, x, y, s: a << s | a >> (64 - s)),
    ("u_adds", "addsat(a, b)", lambda a, b, x, y, s: min(M, a + b)),
    ("s_adds", "addsat(x, y)", lambda a, b, x, y, s: sat(x + y, -(2**63), 2**63 - 1)),
    ("u_subs", "subsat(a, b)", lambda a, b, x, y, s: max(0, a - b)),
    ("s_subs", "subsat(x, y)", lambda a, b, x, y, s: sat(x - y, -(2**63), 2**63 - 1)),
    ("u_madsat", "madsat(a, b, a)", lambda a, b, x, y, s: min(M, a * b + a)),
    (
        "s_madsat",
        "madsat(x, y, x)",
        lambda a, b, x, y, s: sat(x * y + x, -(2**63), 2**63 - 1),
    ),
    ("u_toint", "int(a)", lambda a, b, x, y, s: sx(a, 32)),
    ("u_toushort", "ushort(a)", lambda a, b, x, y, s: a & 0xFFFF),
    ("u_toshort", "short(a)", lambda a, b, x, y, s: sx(a, 16)),
    ("u_touchar", "uchar(a)", lambda a, b, x, y, s: a & 0xFF),
    ("u_tofloat", "as_type<uint>(float(a))", lambda a, b, x, y, s: f32(a)),
    ("s_tofloat", "as_type<uint>(float(x))", lambda a, b, x, y, s: f32(x)),
    ("s_tohalf", "as_type<ushort>(half(x))", lambda a, b, x, y, s: hb(x)),
    (
        "u_fromfloat",
        "ulong(abs(as_type<float>(uint(a) & 0x5effffffu)))",
        lambda a, b, x, y, s: int(abs(bf(a & 0x5EFFFFFF))),
    ),
    ("s_fromint", "long(int(a))", lambda a, b, x, y, s: sx(a, 32)),
    ("s_fromshort", "long(short(a))", lambda a, b, x, y, s: sx(a, 16)),
    (
        "u_fromhalf",
        "ulong(abs(as_type<half>(ushort(a & 0x7bff))))",
        lambda a, b, x, y, s: int(half(a & 0x7BFF)),
    ),
    ("u_hadd", "hadd(a, b)", lambda a, b, x, y, s: (a + b) >> 1),
    ("s_hadd", "hadd(x, y)", lambda a, b, x, y, s: (x + y) >> 1),
    ("u_rhadd", "rhadd(a, b)", lambda a, b, x, y, s: (a + b + 1) >> 1),
    ("s_rhadd", "rhadd(x, y)", lambda a, b, x, y, s: (x + y + 1) >> 1),
    ("u_hadd32", "hadd(uint(a), uint(b))", lambda a, b, x, y, s: (U(a) + U(b)) >> 1),
    ("s_hadd32", "hadd(int(a), int(b))", lambda a, b, x, y, s: (sx(a, 32) + sx(b, 32)) >> 1),
    ("u_rhadd32", "rhadd(uint(a), uint(b))", lambda a, b, x, y, s: (U(a) + U(b) + 1) >> 1),
    ("s_rhadd32", "rhadd(int(a), int(b))", lambda a, b, x, y, s: (sx(a, 32) + sx(b, 32) + 1) >> 1),
    (
        "u_insert",
        "insert_bits(a, b, 7u, 40u)",
        lambda a, b, x, y, s: a & ~(((1 << 40) - 1) << 7) | ((b & (1 << 40) - 1) << 7),
    ),
    ("u_extract", "extract_bits(a, 5u, 37u)", lambda a, b, x, y, s: a >> 5 & (1 << 37) - 1),
    ("s_extract", "extract_bits(x, 5u, 37u)", lambda a, b, x, y, s: sx(a >> 5, 37)),
    ("u_revb", "reverse_bits(a)", lambda a, b, x, y, s: rev(a)),
    ("u_absdiff", "absdiff(a, b)", lambda a, b, x, y, s: abs(a - b)),
    ("s_absdiff", "absdiff(x, y)", lambda a, b, x, y, s: abs(x - y)),
    ("s_clz", "clz(x)", lambda a, b, x, y, s: 64 - a.bit_length()),
    ("s_mulsub", "x * y - x", lambda a, b, x, y, s: x * y - x),
    (
        "u_ushort4",
        "as_type<ulong>(as_type<ushort4>(a).wzyx)",
        lambda a, b, x, y, s: int.from_bytes(
            b"".join(a.to_bytes(8, "little")[i : i + 2] for i in (6, 4, 2, 0)), "little"
        ),
    ),
    ("u_uint2", "as_type<ulong>(as_type<uint2>(a).yx)", lambda a, b, x, y, s: a << 32 | a >> 32),
    ("s_sign", "x < 0 ? -1L : 1L", lambda a, b, x, y, s: -1 if x < 0 else 1),
    ("u_any", "(a != 0) + (b != 0)", lambda a, b, x, y, s: (a != 0) + (b != 0)),
    ("u_neg", "-x", lambda a, b, x, y, s: -x),
]

# Kernels that do not fit the one-expression table: a loop, a branch, a local array, and a
# vector store through threadgroup memory. Each is written out.
SPECIAL_METAL = """
kernel void loop64(device const ulong2 *in [[buffer(0)]], device ulong *out [[buffer(1)]],
                   uint t [[thread_position_in_grid]])
{
    ulong a = in[t].x, r = in[t].y;
    for (uint i = 0; i < uint(a & 15) + 1; i++)
        r = r * 6364136223846793005ul + a;
    out[t] = r;
}
kernel void if64(device const ulong2 *in [[buffer(0)]], device ulong *out [[buffer(1)]],
                 uint t [[thread_position_in_grid]])
{
    ulong a = in[t].x, r = in[t].y;
    if (a & 2) {
        out[t + 4096] = r; r = r - a;
    } else {
        out[t + 8192] = a; r = a * 3;
    }
    out[t] = r;
}
kernel void array64(device const ulong2 *in [[buffer(0)]], device ulong *out [[buffer(1)]],
                    uint t [[thread_position_in_grid]])
{
    ulong q[8];
    for (uint i = 0; i < 8; i++)
        q[i] = in[t].x * i + in[t].y;
    out[t] = q[in[t].x & 7] ^ q[in[t].y & 7];
}
kernel void vec64(constant ulong4 *in [[buffer(0)]], device ulong3 *out [[buffer(1)]],
                  threadgroup ulong2 *g [[threadgroup(0)]], uint t [[thread_position_in_grid]])
{
    g[t & 3] = in[t].yx;
    out[t] = ulong3(in[t].zw + g[t & 3], 5ul);
}
"""


def _loop64(a: int, b: int, x: int, y: int, s: int) -> int:
    r = b
    for _ in range((a & 15) + 1):
        r = (r * 6364136223846793005 + a) & M
    return r


def _if64(a: int, b: int, x: int, y: int, s: int) -> int:
    return b - a if a & 2 else a * 3


def _array64(a: int, b: int, x: int, y: int, s: int) -> int:
    return ((a * (a & 7) + b) & M) ^ ((a * (b & 7) + b) & M)


SPECIAL_CASES: dict[str, Callable[[int, int, int, int, int], int]] = {
    "loop64": _loop64,
    "if64": _if64,
    "array64": _array64,
}

ALL_NAMES = [c[0] for c in CASES] + ["loop64", "if64", "array64", "vec64"]
EXPECTED: dict[str, Callable[[int, int, int, int, int], int]] = {
    **{name: fn for name, _, fn in CASES},
    **SPECIAL_CASES,
}

UN_TEMPLATE = (
    "#define UN(name, expr) kernel void name(device const ulong2 *in [[buffer(0)]], "
    "device ulong *out [[buffer(1)]], uint t [[thread_position_in_grid]]) { "
    "ulong a = in[t].x, b = in[t].y; long x = a, y = b; uint s = uint(b & 63); "
    "(void)x; (void)y; (void)s; out[t] = ulong(expr); }"
)


def metal_source() -> str:
    lines = ["#include <metal_stdlib>", "using namespace metal;", UN_TEMPLATE]
    lines += [f"UN({name}, {expr})" for name, expr, _ in CASES]
    lines.append(SPECIAL_METAL)
    return "\n".join(lines)


def input_pairs() -> list[tuple[int, int]]:
    r = random.Random(1)
    e = [0, 1, 2**64 - 1, 2**63 - 1, 2**63, 2**32 - 1, 2**32, 2**32 + 1, 31, 33, 63]
    return [(a, b) for a in e for b in e] + [
        (r.getrandbits(r.choice([16, 40, 64])), r.getrandbits(r.choice([6, 33, 64])))
        for _ in range(135)
    ]


def expected(name: str, a: int, b: int) -> int:
    x, y, s = S(a), S(b), b & 63
    return EXPECTED[name](a, b, x, y, s) & M


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    require_metal()
    out = tmp_path_factory.mktemp("int64")
    metallib = compile_metal(metal_source(), out, "int64")
    return cut_bitcode(metallib, tmp_path_factory.mktemp("int64_bc"))


@pytest.fixture(scope="module")
def input_file(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, list[tuple[int, int]]]:
    out = tmp_path_factory.mktemp("int64_in")
    pairs = input_pairs()
    path = out / "in.bin"
    path.write_bytes(b"".join(struct.pack("<2Q", *p) for p in pairs))
    return path, pairs


@pytest.fixture(scope="module")
def softpipe_results(
    modules: dict[str, Path],
    input_file: tuple[Path, list[tuple[int, int]]],
    tmp_path_factory: pytest.TempPathFactory,
) -> dict[str, tuple[subprocess.CompletedProcess[str], Path]]:
    """Every kernel dispatched on softpipe with RWA_LOWER_INT64=1, in a thread pool."""
    require_host()
    harness = build_harness(HOST_DYLIB, tmp_path_factory.mktemp("int64_host"))
    path, pairs = input_file
    out_dir = tmp_path_factory.mktemp("int64_sw")

    def one(name: str) -> tuple[str, subprocess.CompletedProcess[str], Path]:
        threads = 60 if name == "vec64" else len(pairs)
        out = out_dir / f"{name}.out"
        done = run_kernel(
            harness,
            modules[name],
            name,
            threads,
            path,
            out,
            software=True,
            extra_env={"RWA_LOWER_INT64": "1"},
        )
        return name, done, out

    results = {}
    with ThreadPoolExecutor(8) as pool:
        for name, done, out in pool.map(one, ALL_NAMES):
            results[name] = (done, out)
    return results


@pytest.fixture(scope="module")
def v3d_results(
    modules: dict[str, Path],
    input_file: tuple[Path, list[tuple[int, int]]],
    tmp_path_factory: pytest.TempPathFactory,
) -> dict[str, subprocess.CompletedProcess[str]]:
    """Every kernel compiled on host-v3d; the fake kernel computes nothing, so only the exit."""
    require_v3d()
    harness = build_harness(V3D_DYLIB, tmp_path_factory.mktemp("int64_v3d"))
    path, pairs = input_file
    out_dir = tmp_path_factory.mktemp("int64_v3d_out")

    def one(name: str) -> tuple[str, subprocess.CompletedProcess[str]]:
        threads = 60 if name == "vec64" else len(pairs)
        done = run_kernel(
            harness, modules[name], name, threads, path, out_dir / f"{name}.out", software=False
        )
        return name, done

    results = {}
    with ThreadPoolExecutor(8) as pool:
        for name, done in pool.map(one, ALL_NAMES):
            results[name] = done
    return results


@pytest.mark.parametrize("name", ALL_NAMES)
def test_the_value_on_softpipe(
    name: str,
    softpipe_results: dict[str, tuple[subprocess.CompletedProcess[str], Path]],
    input_file: tuple[Path, list[tuple[int, int]]],
) -> None:
    """Every output ulong is the Python arithmetic, with the 64-bit lowering on."""
    done, out = softpipe_results[name]
    assert done.returncode == 0, done.stderr
    _, pairs = input_file
    data = out.read_bytes()
    if name == "vec64":
        # ulong3 is 32 bytes an element (16-byte alignment): three ulongs and a pad.
        flat = [v for p in pairs for v in p]
        got = struct.unpack_from(f"<{60 * 4}Q", data)
        for t in range(60):
            want = [(flat[4 * t + 2] + flat[4 * t + 1]) & M, (flat[4 * t + 3] + flat[4 * t]) & M, 5]
            assert list(got[4 * t : 4 * t + 3]) == want, f"vec64 thread {t}"
        return
    got = struct.unpack_from(f"<{len(pairs)}Q", data)
    wrong = [
        (i, pairs[i], g, expected(name, *pairs[i]))
        for i, g in enumerate(got)
        if g != expected(name, *pairs[i])
    ]
    assert not wrong, f"{name}: {len(wrong)} of {len(pairs)} wrong; first: {wrong[0]}"


@pytest.mark.parametrize("name", ALL_NAMES)
def test_it_compiles_on_v3d(
    name: str, v3d_results: dict[str, subprocess.CompletedProcess[str]]
) -> None:
    """The pipeline compiles and the process does not abort (the fake kernel computes nothing)."""
    done = v3d_results[name]
    assert done.returncode == 0, f"{name}: rc={done.returncode} stderr={done.stderr[-400:]}"
