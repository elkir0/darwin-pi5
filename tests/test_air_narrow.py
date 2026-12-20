"""8/16-bit values and constant tables, on softpipe and on the V3D's fake kernel.

Three faults in how the translator widens narrow values (``widen_16bit``,
tools/gpu/air/air_metal.c): it forgot a value was narrow once replaced, so a negative short
out of a buffer was never sign-extended (-1 read back as 65535); a half4 store wrote 16 bytes
instead of 8 on V3D; a shader with a constant table indexed at run time aborted on V3D (no
``load_constant`` there; the table now arrives as GL default-block uniforms).

Each table kernel reads one value of its type from buffer 0 and writes a ``uint`` to buffer 1,
so the Python arithmetic is the expected value. On softpipe every value is compared; on
host-v3d the fake kernel computes nothing and the test is that the pipeline compiles and the
process does not abort. ``s_half`` and ``h_fromuint`` are left out: Metal's fast math lets
Mesa turn ``float(half(int))`` into ``float(int)``. Skips when a build or Metal is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import random
import struct
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from tests import air_kernels as ak


def f32(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def h_of(b: int) -> float:
    return struct.unpack("<e", struct.pack("<H", b))[0]


def hr(v: float) -> float:
    return h_of(struct.unpack("<H", struct.pack("<e", v))[0])


def S(v: int) -> int:
    return (v & 0xFFFF) - (0x10000 if v & 0x8000 else 0)


def C(v: int) -> int:
    return (v & 0xFF) - (0x100 if v & 0x80 else 0)


def sx(v: int, n: int) -> int:
    return (v & (1 << n) - 1) - ((v >> (n - 1) & 1) << n)


def sat(v: int, lo: int, hi: int) -> int:
    return max(lo, min(hi, v))


def U(v: int) -> int:
    return v & 0xFFFFFFFF


def rev(v: int, n: int) -> int:
    return int(f"{v:0{n}b}"[::-1], 2)


TS = [-1, 2, -300, 400, -5000, 6000, -32768, 32767]
TC = [-1, 2, -3, 4, -5, 6, -128, 127]
TH = TF = [-1.0, 2.0, 0.25, -0.5, 1024.0, 3.0, 5.5, -7.25]

# name, Metal type, struct char, Metal expr over v, Python fn: the uint written for input v.
# The Metal source is generated from this table (the K macro), so a case is one line.
CASES: list[tuple[str, str, str, str, Callable[[int], int | None]]] = [
    ("s_float", "short", "h", "as_type<uint>(float(v))", lambda v: f32(float(v))),
    ("s_int", "short", "h", "int(v)", lambda v: v),
    ("s_shr", "short", "h", "int(short(v >> 3))", lambda v: v >> 3),
    ("s_lt", "short", "h", "v < short(-5)", lambda v: int(v < -5)),
    ("s_min", "short", "h", "int(min(v, short(7)))", lambda v: min(v, 7)),
    ("s_abs", "short", "h", "int(abs(v))", lambda v: sx(abs(v), 16) if abs(v) < 32768 else None),
    ("s_neg", "short", "h", "int(short(-v))", lambda v: sx(-v, 16)),
    ("s_mul", "short", "h", "int(short(v * short(3)))", lambda v: sx(v * 3, 16)),
    ("s_char", "short", "h", "int(char(v))", lambda v: sx(v, 8)),
    ("s_uint_lt", "ushort", "H", "v < ushort(5)", lambda v: int(v < 5)),
    ("c_float", "char", "b", "as_type<uint>(float(v))", lambda v: f32(float(v))),
    ("c_int", "char", "b", "int(v)", lambda v: v),
    ("c_shr", "char", "b", "int(char(v >> 2))", lambda v: v >> 2),
    ("c_lt", "char", "b", "v < char(-5)", lambda v: int(v < -5)),
    ("c_short", "char", "b", "int(short(v))", lambda v: v),
    ("u_float", "ushort", "H", "as_type<uint>(float(v))", lambda v: f32(float(v))),
    ("b_float", "uchar", "B", "as_type<uint>(float(v))", lambda v: f32(float(v))),
    (
        "s_madd",
        "short",
        "h",
        "as_type<uint>(float(short(v + short(1))))",
        lambda v: f32(float(sx(v + 1, 16))),
    ),
    (
        "s_conv",
        "short",
        "h",
        "as_type<uint>(float(short(char(v))))",
        lambda v: f32(float(sx(v, 8))),
    ),
    ("i_s_float", "int", "i", "as_type<uint>(float(short(v)))", lambda v: f32(float(S(v)))),
    ("i_c_float", "int", "i", "as_type<uint>(float(char(v)))", lambda v: f32(float(C(v)))),
    ("i_s_div", "int", "i", "int(short(v) / 7)", lambda v: int(S(v) / 7)),
    ("i_s_lt", "int", "i", "short(v) < short(v >> 16)", lambda v: int(S(v) < S(v >> 16))),
    (
        "i_s2",
        "int",
        "i",
        "as_type<uint>(as_type<short2>(v).yx)",
        lambda v: (v & 0xFFFF) << 16 | (v >> 16 & 0xFFFF),
    ),
    (
        "i_s2f",
        "int",
        "i",
        "as_type<uint>(float2(as_type<short2>(v)).x + float2(as_type<short2>(v)).y)",
        lambda v: f32(float(S(v) + S(v >> 16))),
    ),
    (
        "i_c4f",
        "int",
        "i",
        "as_type<uint>(dot(float4(as_type<char4>(v)), float4(1)))",
        lambda v: f32(float(sum(C(v >> k) for k in (0, 8, 16, 24)))),
    ),
    (
        "i_h2",
        "int",
        "i",
        "as_type<uint>(as_type<half2>(v & 0x7bff7bff).yx)",
        lambda v: (v & 0x7BFF) << 16 | (v >> 16 & 0x7BFF),
    ),
    ("s_sel", "short", "h", "int(v > 0 ? v : short(-v))", lambda v: v if v > 0 else sx(-v, 16)),
    (
        "s_adds",
        "short",
        "h",
        "int(addsat(v, short(20000)))",
        lambda v: sat(v + 20000, -32768, 32767),
    ),
    (
        "s_subs",
        "short",
        "h",
        "int(subsat(v, short(20000)))",
        lambda v: sat(v - 20000, -32768, 32767),
    ),
    ("u_adds", "ushort", "H", "uint(addsat(v, ushort(40000)))", lambda v: min(65535, v + 40000)),
    ("u_subs", "ushort", "H", "uint(subsat(v, ushort(40000)))", lambda v: max(0, v - 40000)),
    ("c_adds", "char", "b", "int(addsat(v, char(100)))", lambda v: sat(v + 100, -128, 127)),
    ("b_subs", "uchar", "B", "uint(subsat(v, uchar(100)))", lambda v: max(0, v - 100)),
    ("s_mulhi", "short", "h", "int(mulhi(v, short(12345)))", lambda v: v * 12345 >> 16),
    ("u_mulhi", "ushort", "H", "uint(mulhi(v, ushort(54321)))", lambda v: v * 54321 >> 16),
    ("u_pop", "ushort", "H", "uint(popcount(v))", lambda v: bin(v).count("1")),
    ("u_clz", "ushort", "H", "uint(clz(v))", lambda v: 16 - v.bit_length()),
    ("u_ctz", "ushort", "H", "uint(ctz(v))", lambda v: (v & -v).bit_length() - 1 if v else 16),
    ("s_clz", "short", "h", "uint(clz(v))", lambda v: 16 - (v & 0xFFFF).bit_length()),
    ("u_rot", "ushort", "H", "uint(rotate(v, ushort(5)))", lambda v: (v << 5 | v >> 11) & 0xFFFF),
    ("u_revb", "ushort", "H", "uint(reverse_bits(v))", lambda v: rev(v, 16)),
    ("s_hadd", "short", "h", "int(hadd(v, short(-7)))", lambda v: (v - 7) >> 1),
    ("s_absdiff", "short", "h", "uint(absdiff(v, short(-30000)))", lambda v: abs(v + 30000)),
    ("s_div", "short", "h", "int(v / short(-7))", lambda v: int(v / -7)),
    ("u_div", "ushort", "H", "int(v) / 7", lambda v: v // 7),
    ("b_div", "uchar", "B", "int(v) / 7", lambda v: v // 7),
    ("b_shift", "uchar", "B", "int(uint(v) << 24) >> 24", lambda v: sx(v, 8)),
    ("u_short_uchar", "uchar", "B", "int(short(ushort(v)))", lambda v: v),
    (
        "s_clamp",
        "short",
        "h",
        "int(clamp(v, short(-100), short(100)))",
        lambda v: sat(v, -100, 100),
    ),
    ("b_not", "uchar", "B", "uint(uchar(~v))", lambda v: ~v & 0xFF),
    (
        "h_sign",
        "half",
        "H",
        "as_type<uint>(float(as_type<half>(ushort(as_type<ushort>(v) & 0x7bff)) * -1.0h))",
        lambda v: f32(-h_of(v & 0x7BFF)),
    ),
    ("t_short", "uint", "I", "int(tab_s[v & 7])", lambda v: TS[v & 7]),
    ("t_char", "uint", "I", "int(tab_c[v & 7])", lambda v: TC[v & 7]),
    ("t_half", "uint", "I", "as_type<uint>(float(tab_h[v & 7]))", lambda v: f32(TH[v & 7])),
    (
        "i_adds",
        "int",
        "i",
        "addsat(v, 2000000000)",
        lambda v: sat(v + 2000000000, -(2**31), 2**31 - 1),
    ),
    (
        "i_subs",
        "int",
        "i",
        "subsat(v, 2000000000)",
        lambda v: sat(v - 2000000000, -(2**31), 2**31 - 1),
    ),
    ("w_adds", "uint", "I", "addsat(v, 3000000000u)", lambda v: min(2**32 - 1, v + 3000000000)),
    ("u_extract", "ushort", "H", "uint(extract_bits(v, 3u, 7u))", lambda v: v >> 3 & 127),
    ("s_extract", "short", "h", "int(extract_bits(v, 3u, 7u))", lambda v: sx(v >> 3, 7)),
    (
        "u_insert",
        "ushort",
        "H",
        "uint(insert_bits(v, ushort(0x2a5), 4u, 9u))",
        lambda v: v & ~(0x1FF << 4) | (0x2A5 & 0x1FF) << 4,
    ),
    ("b_rot", "uchar", "B", "uint(rotate(v, uchar(3)))", lambda v: (v << 3 | v >> 5) & 0xFF),
    ("b_revb", "uchar", "B", "uint(reverse_bits(v))", lambda v: rev(v, 8)),
    ("c_mulhi", "char", "b", "int(mulhi(v, char(77)))", lambda v: v * 77 >> 8),
    ("c_subs", "char", "b", "int(subsat(v, char(100)))", lambda v: sat(v - 100, -128, 127)),
    ("b_adds", "uchar", "B", "uint(addsat(v, uchar(100)))", lambda v: min(255, v + 100)),
    ("b_clz", "uchar", "B", "uint(clz(v))", lambda v: 8 - v.bit_length()),
    ("s_shl", "short", "h", "int(short(v << 3))", lambda v: sx(v << 3, 16)),
    (
        "s_gt4",
        "int",
        "i",
        "int(all(as_type<short2>(v) > short2(-100, -20000)))",
        lambda v: int(S(v) > -100 and S(v >> 16) > -20000),
    ),
    (
        "h_tochar",
        "ushort",
        "H",
        "int(char(clamp(as_type<half>(ushort(v & 0x7bff)), -100.0h, 100.0h)))",
        lambda v: int(min(h_of(v & 0x7BFF), 100.0)),
    ),
    ("c32", "uint", "I", "as_type<uint>(tab_f[v & 7])", lambda v: f32(TF[v & 7])),
]

CASE_BY_NAME = {n: (s, f) for n, _, s, _, f in CASES}

K_TEMPLATE = (
    "#define K(name, T, expr) kernel void name(device const T *in [[buffer(0)]], "
    "device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]]) { "
    "T v = in[t]; out[t] = uint(expr); }"
)

TABLES = """
constant short tab_s[8] = { -1, 2, -300, 400, -5000, 6000, -32768, 32767 };
constant char tab_c[8] = { -1, 2, -3, 4, -5, 6, -128, 127 };
constant half tab_h[8] = { -1.0h, 2.0h, 0.25h, -0.5h, 1024.0h, 3.0h, 5.5h, -7.25h };
constant float tab_f[8] = { -1.0, 2.0, 0.25, -0.5, 1024.0, 3.0, 5.5, -7.25 };
"""

# Kernels that do not fit the K macro: (name, in type, out type, body over in/out/t).
SPECIAL: list[tuple[str, str, str, str]] = [
    ("s4_store", "short4", "short4", "out[t] = in[t].wzyx;"),
    ("c4_store", "char4", "char4", "out[t] = in[t].wzyx;"),
    ("h4_store", "half4", "half4", "out[t] = in[t].wzyx;"),
    ("u2_store4", "uint2", "ushort4", "out[t] = as_type<ushort4>(in[t]).wzyx;"),
    (
        "u2_packh",
        "uint2",
        "uint",
        "half4 h = as_type<half4>(in[t] & 0x3bff3bffu); out[t] = as_type<uint>(h.zx);",
    ),
    (
        "u2_packs",
        "uint2",
        "uint",
        "ushort4 h = as_type<ushort4>(in[t]); out[t] = as_type<uint>(h.zx);",
    ),
    ("s1_store", "short", "short", "out[t] = short(in[t] + short(1));"),
    ("c1_store", "char", "char", "out[t] = char(in[t] - char(1));"),
    ("h1_store", "int", "half", "out[t] = half(in[t] & 1023) * 0.5h;"),
    ("h3_store", "int", "packed_half3", "out[t] = half3(half(in[t] & 1023), 1.5h, -2.0h);"),
]
LOOKUPS: list[tuple[str, str, bool]] = [
    ("p_half", "half", False),
    ("p_short", "short", False),
    ("p_char", "char", False),
    ("g_half", "half", True),
    ("g_short", "short", True),
    ("g_char", "char", True),
]
VECTOR_REVERSE_BYTES = {"s4_store": 2, "c4_store": 1, "h4_store": 2, "u2_store4": 2}
VECTOR_PACK = {"u2_packh", "u2_packs"}
TABLE_LOOKUP = {n for n, _, _ in LOOKUPS}
NARROW_STORE = {"s1_store": ("h", "h"), "c1_store": ("b", "b"), "h1_store": ("i", "e")}

# Private arrays too large for registers, so they are in the GPU's scratch memory: name, element,
# what goes in for v, what comes out of r, and the same in Python.
BIG_TEMPLATE = """kernel void {name}(device const uint *in [[buffer(0)]],
    device uint *out [[buffer(1)]], uint t [[thread_position_in_grid]])
{{
    {type} q[200];
    for (uint k = 0; k < 200; k++) {{ uint v = in[(t + k) & 255]; q[(k * 7) % 200] = {put}; }}
    {type} r = q[in[t] % 200];
    out[t] = uint({get});
}}"""
BIG: list[tuple[str, str, str, str, Callable[[int], int]]] = [
    ("big_short", "short", "short(v)", "int(r)", lambda v: S(v)),
    ("big_char", "char", "char(v)", "int(r)", lambda v: C(v)),
    (
        "big_half",
        "half",
        "half(int(v & 1023) - 500)",
        "as_type<uint>(float(r))",
        lambda v: f32(float((v & 1023) - 500)),
    ),
    (
        "big_uchar4",
        "uchar4",
        "as_type<uchar4>(v)",
        "as_type<uint>(r.wzyx)",
        lambda v: int.from_bytes(v.to_bytes(4, "little"), "big"),
    ),
]
BIG_BY_NAME = {n: fn for n, _, _, _, fn in BIG}
SPECIAL_NAMES = [n for n, *_ in SPECIAL] + [n for n, _, _ in LOOKUPS] + list(BIG_BY_NAME)
ALL_NAMES = [c[0] for c in CASES] + SPECIAL_NAMES


def _special_metal() -> str:
    lines = []
    for name, itype, otype, body in SPECIAL:
        lines.append(
            f"kernel void {name}(device const {itype} *in [[buffer(0)]], "
            f"device {otype} *out [[buffer(1)]], uint t [[thread_position_in_grid]]) "
            f"{{ {body} }}"
        )
    for name, elem, tg in LOOKUPS:
        sig = f"device const {elem} *in [[buffer(0)]], device uint *out [[buffer(1)]]"
        arr, idx = ("g", "(t & ~15u) + k") if tg else ("q", "i + k")
        if tg:
            sig += f", threadgroup {elem} *g [[threadgroup(0)]]"
        lines.append(f"kernel void {name}({sig}, uint t [[thread_position_in_grid]]) {{")
        if not tg:
            lines.append(f"    {elem} q[16]; uint i = t & ~15u;")
        if elem == "half":
            if tg:
                lines.append("    uint i = t & ~15u;")
            lines.append(
                f"    for (uint k = 0; k < 16; k++) {arr}[k] = "
                f"half(int(as_type<ushort>(in[{idx}]) & 1023) - 500);"
            )
            lines.append(
                f"    out[t] = as_type<uint>(float({arr}[(as_type<ushort>(in[t]) >> 10) & 15])); }}"
            )
        else:
            lines.append(f"    for (uint k = 0; k < 16; k++) {arr}[k] = in[{idx}];")
            lines.append(f"    out[t] = uint(int({arr}[(in[t] >> 3) & 15])); }}")
    return "\n".join(lines)


def metal_source() -> str:
    lines = ["#include <metal_stdlib>", "using namespace metal;", K_TEMPLATE, TABLES]
    lines += [f"K({n}, {t}, {e})" for n, t, _, e, _ in CASES]
    lines.append(_special_metal())
    lines += [BIG_TEMPLATE.format(name=n, type=t, put=p, get=g) for n, t, p, g, _ in BIG]
    return "\n".join(lines)


def threads_for(name: str) -> int:
    if name in TABLE_LOOKUP:
        return 512
    if name in CASE_BY_NAME and struct.calcsize(CASE_BY_NAME[name][0]) < 4:
        return 512
    return 256


def input_bytes() -> bytes:
    r = random.Random(2)
    head = bytes(
        [0xFF, 0xFF, 0xFB, 0xFF, 0, 0x80, 0xFF, 0x7F, 1, 0, 0x85, 0xFE, 0x80, 0, 0x7F, 0x81]
    )
    return head + bytes(r.getrandbits(8) for _ in range(2048 - 16))


def table_lookup_expected(name: str, raw: bytes, t: int) -> int:
    if name in ("p_half", "g_half"):
        vals = struct.unpack_from(f"<{len(raw) // 2}H", raw)
        i = t & ~15
        q = [(vals[i + k] & 1023) - 500 for k in range(16)]
        return f32(float(hr(float(q[(vals[t] >> 10) & 15]))))
    fmt = "h" if name in ("p_short", "g_short") else "b"
    vals = struct.unpack_from(f"<{len(raw) // struct.calcsize(fmt)}{fmt}", raw)
    return U(vals[(t & ~15) + ((vals[t] >> 3) & 15)])


def verify(name: str, raw: bytes, out: bytes, n: int) -> list[str]:
    wrong: list[str] = []
    if name in CASE_BY_NAME:
        schar, fn = CASE_BY_NAME[name]
        inputs = struct.unpack_from(f"<{n}{schar}", raw)
        got = struct.unpack_from(f"<{n}I", out)
        for a, g in zip(inputs, got, strict=False):
            want = fn(a)
            if want is not None and g != U(int(want)):
                wrong.append(f"in={a} got={g:#x} want={U(int(want)):#x}")
                break
    elif name in TABLE_LOOKUP:
        for t in range(n):
            got = struct.unpack_from("<I", out, 4 * t)[0]
            want = table_lookup_expected(name, raw, t)
            if got != want:
                wrong.append(f"t={t} got={got:#x} want={want:#x}")
                break
    elif name in BIG_BY_NAME:
        words = struct.unpack_from("<256I", raw)
        for t in range(n):
            slot = {(k * 7) % 200: words[(t + k) & 255] for k in range(200)}
            got = struct.unpack_from("<I", out, 4 * t)[0]
            want = U(BIG_BY_NAME[name](slot[words[t] % 200]))
            if got != want:
                wrong.append(f"t={t} got={got:#x} want={want:#x}")
                break
    elif name in NARROW_STORE:
        ci, co = NARROW_STORE[name]
        inputs = struct.unpack_from(f"<{n}{ci}", raw)
        w = struct.calcsize(co)
        got = struct.unpack_from(f"<{n}{co}", out)
        for a, g in zip(inputs, got, strict=False):
            want = {"s1_store": sx(a + 1, 16), "c1_store": sx(a - 1, 8)}.get(
                name, hr((a & 1023) * 0.5)
            )
            if g != want:
                wrong.append(f"in={a} got={g} want={want}")
                break
        if any(out[n * w :]):
            wrong.append("past the end not zero")
    elif name == "h3_store":
        for t, a in enumerate(struct.unpack_from(f"<{n}i", raw)):
            got = struct.unpack_from("<3e", out, 6 * t)
            if got != (hr(a & 1023), 1.5, -2.0):
                wrong.append(f"t={t} in={a} got={got}")
                break
    elif name in VECTOR_REVERSE_BYTES:
        w = VECTOR_REVERSE_BYTES[name]
        z = 4 * w
        for t in range(n):
            a, b = raw[t * z : t * z + z], out[t * z : t * z + z]
            q = b"".join(a[j : j + w] for j in range(len(a) - w, -1, -w))
            if b != q:
                wrong.append(f"t={t} in={a.hex()} got={b.hex()} want={q.hex()}")
                break
    elif name in VECTOR_PACK:
        for t in range(n):
            a, b = raw[t * 8 : t * 8 + 8], out[t * 4 : t * 4 + 4]
            v = struct.unpack("<4H", a)
            if name == "u2_packh":
                v = [y & 0x3BFF for y in v]
            q = struct.pack("<2H", v[2], v[0])
            if b != q:
                wrong.append(f"t={t} in={a.hex()} got={b.hex()} want={q.hex()}")
                break
    else:
        raise KeyError(name)
    return wrong


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("narrow")
    return ak.cut_bitcode(
        ak.compile_metal(metal_source(), out, "narrow"), tmp_path_factory.mktemp("narrow_bc")
    )


@pytest.fixture(scope="module")
def input_file(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, bytes]:
    raw = input_bytes()
    path = tmp_path_factory.mktemp("narrow_in") / "in.bin"
    path.write_bytes(raw)
    return path, raw


@pytest.fixture(scope="module")
def softpipe_results(modules: dict, input_file: tuple, tmp_path_factory) -> dict:
    ak.require_host()
    harness = ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("narrow_host"))
    path, _ = input_file
    out_dir = tmp_path_factory.mktemp("narrow_sw")

    def one(name: str) -> tuple:
        out = out_dir / f"{name}.out"
        done = ak.run_kernel(
            harness, modules[name], name, threads_for(name), path, out, software=True
        )
        return name, done, out

    with ThreadPoolExecutor(8) as pool:
        return {n: (d, o) for n, d, o in pool.map(one, ALL_NAMES)}


@pytest.fixture(scope="module")
def v3d_results(modules: dict, input_file: tuple, tmp_path_factory) -> dict:
    ak.require_v3d()
    harness = ak.build_harness(ak.V3D_DYLIB, tmp_path_factory.mktemp("narrow_v3d"))
    path, _ = input_file
    out_dir = tmp_path_factory.mktemp("narrow_v3d_out")

    def one(name: str) -> tuple:
        done = ak.run_kernel(
            harness,
            modules[name],
            name,
            threads_for(name),
            path,
            out_dir / f"{name}.out",
            software=False,
        )
        return name, done

    with ThreadPoolExecutor(8) as pool:
        return dict(pool.map(one, ALL_NAMES))


@pytest.mark.parametrize("name", ALL_NAMES)
def test_the_value_on_softpipe(name: str, softpipe_results: dict, input_file: tuple) -> None:
    """Every output value is the Python arithmetic."""
    done, out = softpipe_results[name]
    assert done.returncode == 0, done.stderr
    _, raw = input_file
    wrong = verify(name, raw, out.read_bytes(), threads_for(name))
    assert not wrong, f"{name}: {wrong[0]}"


@pytest.mark.parametrize("name", ALL_NAMES)
def test_it_compiles_on_v3d(name: str, v3d_results: dict) -> None:
    """The pipeline compiles and the process does not abort (the fake kernel computes nothing)."""
    done = v3d_results[name]
    assert done.returncode == 0, f"{name}: rc={done.returncode} stderr={done.stderr[-400:]}"
