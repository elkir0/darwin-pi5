"""pow, the narrow conversions, the sRGB pack and unpack, and Metal's safe math arithmetic.

Each of these the translator got wrong. pow was nir_fpow, which the Pi's V3D lowers to
exp2(log2(x) * y): NaN wherever x < 0 and for pow(0, 0). A float made a char, uchar, short or
ushort kept the low bits of the 32-bit conversion, so char(128.0) was -128 and char(300.0) was
44. air.pack.unorm4x8.srgb.* and air.unpack.unorm4x8.srgb.* were taken for the linear functions.
And in safe math, where Metal's compiler puts no fast-math flag on anything, every air.* call was
lowered as if it had them, so mix(x, y, 0) was x and lost the NaN an infinite x gives.

The kernels are compiled by Apple's metal in its default mode (fast math) and in safe mode
(-fno-fast-math), and run by the translator of this tree on softpipe, as in test_air_round.py.
Every input comes from a buffer: Mesa's algebraic rules would fold a constant one and hide the
fault.

The expected values are what an Apple M4 (macOS 27.2) answered, read with a program outside this
tree. Each is written with the fewest digits that keep it the same float32 (or half) and is read
back through that rounding. What Apple's fast math mode made of them is said where it differs.

How far ours may be from Apple's, and why:

* pow: NaN against NaN, a zero or an infinity sign for sign, the rest within 2^-19 (float) or 2^-9
  (half) of Apple's value. pow is exp2(log2(x) * y) of two rounded logarithms on every GPU:
  Apple's own fast pow was 11 float ulp from its precise one at pow(7, 7), and its half pow 2 half
  ulp from the true value at pow(0.5h, 2.2h). powr is compared on x >= 0 and y != 0 only: on
  softpipe Mesa computes pow with C's powf, which answers pow's values outside that domain where
  the Pi's V3D and Apple answer NaN.
* the conversions: bit for bit.
* pack_float_to_srgb_unorm4x8: alpha's byte exactly, red, green and blue within one step. Apple's
  hardware rounds the linear value to 12 bits before the curve: of 1553 inputs swept, 11 come out
  one step below or above the curve's own nearest byte (0.002 is 6 where the curve says 7).
* unpack_unorm4x8_srgb_to_float: alpha as byte / 255, red, green and blue within half a 12-bit
  step: Apple answers the curve's value rounded to n / 4095 for each of the 256 bytes, and the
  numerators are in SRGB_LINEAR_12.
* safe math: bit for bit, except min, max and clamp of two zeros, whose sign IEEE 754 leaves open
  (Apple answers the second operand's, softpipe the first's), and mix, which on Apple is one fused
  multiply-add: neither softpipe nor the V3D has one and every ffma is split, so ours is x + (y -
  x) * a with its three roundings, within a few float ulp of the larger operand (mix(1e8, 0.1, 1)
  is 0.1 on the M4 and 0 here).

After Project Malum 430923f9, 69c31eeb, 8011f6c6 and 54ae145d (MIT), who found the same faults
on an M1.

Skips when the Metal toolchain, ninja or the read-only host build tree is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import math
import re
import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

# air_metal.c for the split of every ffma, which keeps the fused one's floating-point restrictions
SOURCES = ("air_to_nir.c", "air_intrinsics.c", "air_metal.c")

# "fast" is metal's default mode, "safe" is -fno-fast-math
MODES = ("fast", "safe")
inf, nan = math.inf, math.nan  # noqa: E741  -- names of the tables' keys, as Apple's values read

METAL = r"""#include <metal_stdlib>
using namespace metal;

// ---- pow: base and exponent from the buffer
kernel void pow_f32(device const float2 *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                    uint t [[thread_position_in_grid]]) {
  float2 v = in[t];
  out[t] = float4(precise::pow(v.x, v.y), fast::pow(v.x, v.y), powr(v.x, v.y), pow(v.x, v.y));
}
kernel void pow_f16(device const half2 *in [[buffer(0)]], device half4 *out [[buffer(1)]],
                    uint t [[thread_position_in_grid]]) {
  half2 v = in[t];
  out[t] = half4(precise::pow(v.x, v.y), fast::pow(v.x, v.y), powr(v.x, v.y), pow(v.x, v.y));
}
// ---- pow: constant exponents
kernel void pow_k32(device const float *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                    uint t [[thread_position_in_grid]]) {
  float x = in[t];
  out[t] = float4(pow(x, 2.0f), pow(x, 2.2f), pow(x, 3.0f), pow(x, 0.0f));
}
kernel void pow_k16(device const half *in [[buffer(0)]], device half4 *out [[buffer(1)]],
                    uint t [[thread_position_in_grid]]) {
  half x = in[t];
  out[t] = half4(pow(x, 2.0h), pow(x, 0.0h), pow(x, 3.0h), pow(x, -1.0h));
}
// ---- pow with a constant exponent that is not whole, beside powr's: the same power
kernel void pow_gamma(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                      uint t [[thread_position_in_grid]]) {
  out[t] = pow(in[t], 2.2f);
}
kernel void powr_gamma(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                       uint t [[thread_position_in_grid]]) {
  out[t] = powr(in[t], 2.2f);
}
// ---- float and half to char, uchar, short, ushort
kernel void conv_f32(device const float *in [[buffer(0)]], device int4 *out [[buffer(1)]],
                     uint t [[thread_position_in_grid]]) {
  float x = in[t];
  out[t] = int4(char(x), uchar(x), short(x), ushort(x));
}
kernel void conv_f16(device const half *in [[buffer(0)]], device int4 *out [[buffer(1)]],
                     uint t [[thread_position_in_grid]]) {
  half x = in[t];
  out[t] = int4(char(x), uchar(x), short(x), ushort(x));
}
// ---- sRGB pack and unpack
kernel void srgb_pack(device const float4 *in [[buffer(0)]], device uint *out [[buffer(1)]],
                      uint t [[thread_position_in_grid]]) {
  out[t] = pack_float_to_srgb_unorm4x8(in[t]);
}
kernel void srgb_pack_h(device const half4 *in [[buffer(0)]], device uint *out [[buffer(1)]],
                        uint t [[thread_position_in_grid]]) {
  out[t] = pack_half_to_srgb_unorm4x8(in[t]);
}
kernel void srgb_unpack(device const uint *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                        uint t [[thread_position_in_grid]]) {
  out[t] = unpack_unorm4x8_srgb_to_float(in[t]);
}
kernel void srgb_unpack_h(device const uint *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                          uint t [[thread_position_in_grid]]) {
  out[t] = float4(unpack_unorm4x8_srgb_to_half(in[t]));
}
// ---- the arithmetic of safe math mode: x, y and the weight a from the buffer
kernel void safe_math(device const float *in [[buffer(0)]], device float4 *out [[buffer(1)]],
                      uint t [[thread_position_in_grid]]) {
  float x = in[3 * t], y = in[3 * t + 1], a = in[3 * t + 2];
  out[2 * t] = float4(x * 0.0f, x - x, min(x, y), max(x, y));
  out[2 * t + 1] = float4(mix(x, y, a), clamp(x, y, 1.0f), mix(x, y, 0.0f), clamp(x, 0.0f, 1.0f));
}"""

# pow on the M4, the base and the exponent read from a buffer (safe mode): precise::pow, and powr,
# which is pow with x >= 0 promised and is checked on that domain only. pow(x, 0) is 1 for every x,
# and pow(1, NaN) is 1. On softpipe Mesa computes pow with C's powf, so pow's own answers were
# right there before too; the Pi's V3D lowers pow to exp2(log2(x) * y), which is NaN for x < 0.
# Apple's fast math mode answered the same for fast::pow and pow(), except that pow(-1.5, 2) and
# pow(-1.5, 3) gave 2.25 and -3.375 in one run and NaN in another: Metal does not define fast pow
# for a negative base, and this tree gives pow's answer there.
POW_F32 = [  # ((x, y), (precise::pow, powr))
    ((-2.0, -2.0), (0.25, nan)),
    ((-2.0, -1.0), (-0.5, nan)),
    ((-2.0, 0.0), (1, nan)),
    ((-2.0, 0.5), (nan, nan)),
    ((-2.0, 1.0), (-2, nan)),
    ((-2.0, 2.0), (4, nan)),
    ((-2.0, 3.0), (-8, nan)),
    ((-2.0, 2.2), (nan, nan)),
    ((-1.5, -2.0), (0.44444448, nan)),
    ((-1.5, -1.0), (-0.6666667, nan)),
    ((-1.5, 0.0), (1, nan)),
    ((-1.5, 0.5), (nan, nan)),
    ((-1.5, 1.0), (-1.5, nan)),
    ((-1.5, 2.0), (2.25, nan)),
    ((-1.5, 3.0), (-3.375, nan)),
    ((-1.5, 2.2), (nan, nan)),
    ((-0.0, -2.0), (inf, inf)),
    ((-0.0, -1.0), (-inf, inf)),
    ((-0.0, 0.0), (1, nan)),
    ((-0.0, 0.5), (0.0, 0.0)),
    ((-0.0, 1.0), (-0.0, 0.0)),
    ((-0.0, 2.0), (0.0, 0.0)),
    ((-0.0, 3.0), (-0.0, 0.0)),
    ((-0.0, 2.2), (0.0, 0.0)),
    ((0.0, -2.0), (inf, inf)),
    ((0.0, -1.0), (inf, inf)),
    ((0.0, 0.0), (1, nan)),
    ((0.0, 0.5), (0.0, 0.0)),
    ((0.0, 1.0), (0.0, 0.0)),
    ((0.0, 2.0), (0.0, 0.0)),
    ((0.0, 3.0), (0.0, 0.0)),
    ((0.0, 2.2), (0.0, 0.0)),
    ((0.5, -2.0), (4, 4)),
    ((0.5, -1.0), (2, 2)),
    ((0.5, 0.0), (1, 1)),
    ((0.5, 0.5), (0.7071068, 0.7071068)),
    ((0.5, 1.0), (0.5, 0.5)),
    ((0.5, 2.0), (0.25, 0.25)),
    ((0.5, 3.0), (0.125, 0.125)),
    ((0.5, 2.2), (0.21763764, 0.21763764)),
    ((2.0, -2.0), (0.25, 0.25)),
    ((2.0, -1.0), (0.5, 0.5)),
    ((2.0, 0.0), (1, 1)),
    ((2.0, 0.5), (1.4142137, 1.4142137)),
    ((2.0, 1.0), (2, 2)),
    ((2.0, 2.0), (4, 4)),
    ((2.0, 3.0), (8, 8)),
    ((2.0, 2.2), (4.594794, 4.594794)),
    ((inf, -2.0), (0.0, 0.0)),
    ((inf, -1.0), (0.0, 0.0)),
    ((inf, 0.0), (1, nan)),
    ((inf, 0.5), (inf, inf)),
    ((inf, 1.0), (inf, inf)),
    ((inf, 2.0), (inf, inf)),
    ((inf, 3.0), (inf, inf)),
    ((inf, 2.2), (inf, inf)),
    ((nan, -2.0), (nan, nan)),
    ((nan, -1.0), (nan, nan)),
    ((nan, 0.0), (1, nan)),
    ((nan, 0.5), (nan, nan)),
    ((nan, 1.0), (nan, nan)),
    ((nan, 2.0), (nan, nan)),
    ((nan, 3.0), (nan, nan)),
    ((nan, 2.2), (nan, nan)),
    ((3.0, 0.75), (2.2795072, 2.2795072)),
    ((-65536.0, 1.0), (-65536, nan)),
    ((-inf, 3.0), (-inf, nan)),
    ((-0.0, -3.0), (-inf, inf)),
]

# the same in half
POW_F16 = [  # ((x, y) as halves, (precise::pow, powr))
    ((-2.0, -2.0), (0.25, nan)),
    ((-2.0, -1.0), (-0.5, nan)),
    ((-2.0, 0.0), (1, nan)),
    ((-2.0, 0.5), (nan, nan)),
    ((-2.0, 1.0), (-2, nan)),
    ((-2.0, 2.0), (4, nan)),
    ((-2.0, 3.0), (-8, nan)),
    ((-2.0, 2.2), (nan, nan)),
    ((-1.5, -2.0), (0.4443, nan)),
    ((-1.5, -1.0), (-0.6665, nan)),
    ((-1.5, 0.0), (1, nan)),
    ((-1.5, 0.5), (nan, nan)),
    ((-1.5, 1.0), (-1.5, nan)),
    ((-1.5, 2.0), (2.25, nan)),
    ((-1.5, 3.0), (-3.375, nan)),
    ((-1.5, 2.2), (nan, nan)),
    ((-0.0, -2.0), (inf, inf)),
    ((-0.0, -1.0), (-inf, inf)),
    ((-0.0, 0.0), (1, nan)),
    ((-0.0, 0.5), (0.0, 0.0)),
    ((-0.0, 1.0), (-0.0, 0.0)),
    ((-0.0, 2.0), (0.0, 0.0)),
    ((-0.0, 3.0), (-0.0, 0.0)),
    ((-0.0, 2.2), (0.0, 0.0)),
    ((0.0, -2.0), (inf, inf)),
    ((0.0, -1.0), (inf, inf)),
    ((0.0, 0.0), (1, nan)),
    ((0.0, 0.5), (0.0, 0.0)),
    ((0.0, 1.0), (0.0, 0.0)),
    ((0.0, 2.0), (0.0, 0.0)),
    ((0.0, 3.0), (0.0, 0.0)),
    ((0.0, 2.2), (0.0, 0.0)),
    ((0.5, -2.0), (4, 4)),
    ((0.5, -1.0), (2, 2)),
    ((0.5, 0.0), (1, 1)),
    ((0.5, 0.5), (0.707, 0.707)),
    ((0.5, 1.0), (0.5, 0.5)),
    ((0.5, 2.0), (0.25, 0.25)),
    ((0.5, 3.0), (0.125, 0.125)),
    ((0.5, 2.2), (0.2178, 0.2178)),
    ((2.0, -2.0), (0.25, 0.25)),
    ((2.0, -1.0), (0.5, 0.5)),
    ((2.0, 0.0), (1, 1)),
    ((2.0, 0.5), (1.414, 1.414)),
    ((2.0, 1.0), (2, 2)),
    ((2.0, 2.0), (4, 4)),
    ((2.0, 3.0), (8, 8)),
    ((2.0, 2.2), (4.594, 4.594)),
    ((inf, -2.0), (0.0, 0.0)),
    ((inf, -1.0), (0.0, 0.0)),
    ((inf, 0.0), (1, nan)),
    ((inf, 0.5), (inf, inf)),
    ((inf, 1.0), (inf, inf)),
    ((inf, 2.0), (inf, inf)),
    ((inf, 3.0), (inf, inf)),
    ((inf, 2.2), (inf, inf)),
    ((nan, -2.0), (nan, nan)),
    ((nan, -1.0), (nan, nan)),
    ((nan, 0.0), (1, nan)),
    ((nan, 0.5), (nan, nan)),
    ((nan, 1.0), (nan, nan)),
    ((nan, 2.0), (nan, nan)),
    ((nan, 3.0), (nan, nan)),
    ((nan, 2.2), (nan, nan)),
    ((3.0, 0.75), (2.28, 2.28)),
    ((-inf, 3.0), (-inf, nan)),
    ((-0.0, -3.0), (-inf, inf)),
]

# pow with a constant exponent on the M4 (safe mode). In fast math mode Apple's compiler
# specialises these: pow(x, 2.0f) was x * x for every x, pow(x, 2.2f) was pow(|x|, 2.2f) and
# pow(-0.0, 0.5f) was -0.0. A constant exponent that is not whole stays exp2(log2(x) * y) here,
# which is NaN for x < 0.
POW_K32 = [  # (x, (pow(x, 2.0f), pow(x, 2.2f), pow(x, 3.0f), pow(x, 0.0f)))
    (-2.0, (4, nan, -8, 1)),
    (-1.5, (2.25, nan, -3.375, 1)),
    (-0.0, (0.0, 0.0, -0.0, 1)),
    (0.0, (0.0, 0.0, 0.0, 1)),
    (0.5, (0.25, 0.21763764, 0.125, 1)),
    (2.0, (4, 4.594794, 8, 1)),
    (inf, (inf, inf, inf, 1)),
    (nan, (nan, nan, nan, 1)),
]

POW_K16 = [  # (x, (pow(x, 2.0h), pow(x, 0.0h), pow(x, 3.0h), pow(x, -1.0h)))
    (-2.0, (4, 1, -8, -0.5)),
    (-1.5, (2.25, 1, -3.375, -0.6665)),
    (-0.0, (0.0, 1, -0.0, -inf)),
    (0.0, (0.0, 1, 0.0, inf)),
    (0.5, (0.25, 1, 0.125, 2)),
    (2.0, (4, 1, 8, 0.5)),
    (inf, (inf, 1, inf, 0.0)),
    (nan, (nan, 1, nan, nan)),
]

# char(x), uchar(x), short(x), ushort(x) on the M4: towards zero, held to the type's ends, 0 for a
# NaN. The same for a half x, where 65536 and 1e10 are +inf.
CONVERSIONS = {  # x: char(x), uchar(x), short(x), ushort(x)
    0.5: (0, 0, 0, 0),
    -0.5: (0, 0, 0, 0),
    127.5: (127, 127, 127, 127),
    128.0: (127, 128, 128, 128),
    255.5: (127, 255, 255, 255),
    256.0: (127, 255, 256, 256),
    -129.0: (-128, 0, -129, 0),
    32768.0: (127, 255, 32767, 32768),
    65536.0: (127, 255, 32767, 65535),
    10000000000.0: (127, 255, 32767, 65535),
    inf: (127, 255, 32767, 65535),
    -inf: (-128, 0, -32768, 0),
    nan: (0, 0, 0, 0),
}

# pack_float_to_srgb_unorm4x8 on the M4: (r, g, b, a) in, the uint out, its bytes from the low
# end. The half form answered the same bytes for the same values rounded to a half.
SRGB_PACK = {  # (r, g, b, a) in: the uint out, its bytes low first
    (0.0, 0.002, 0.0031308, 0.04): 0x0A0A0600,
    (0.5, 1.0, 1.5, -1.0): 0x00FFFFBC,
    (-1.0, 0.5, 0.0, 0.002): 0x0100BC00,
    (0.04, 1.5, 1.0, 0.0031308): 0x01FFFF38,
    (0.002, 0.04, 0.5, 1.5): 0xFFBC3806,
    (1.5, 0.002, -1.0, 0.04): 0x0A0006FF,
    (0.0031308, 1.0, -1.0, 0.5): 0x8000FF0A,
    (0.0, -0.0, 2.0, 0.999): 0xFFFF0000,
    (2.0, 0.999, -0.0, 1.0): 0xFF00FFFF,
}

# unpack_unorm4x8_srgb_to_float on the M4, byte by byte: the numerator of the linear value, over
# 4095
_SRGB_LINEAR_12_TEXT = (
    "        0 1 2 4 5 6 7 9 10 11 12 14 15 16 18 20 21 23 25 27 29 31 33 35 37 40 42 45 48 50 "
    "        53 56 59 62 66 69 72 76 79 83 87 91 95 99 103 107 112 116 121 126 131 136 141 146 "
    "        151 156 162 168 173 179 185 191 197 204 210 216 223 230 237 244 251 258 265 273 280 "
    "        288 296 304 312 320 329 337 346 354 363 372 381 390 400 409 419 428 438 448 458 469 "
    "        479 490 500 511 522 533 544 555 567 578 590 602 614 626 639 651 664 676 689 702 715 "
    "        728 742 755 769 783 797 811 825 840 854 869 884 899 914 929 945 960 976 992 1008 "
    "        1024 1041 1057 1074 1091 1108 1125 1142 1159 1177 1195 1213 1231 1249 1267 1286 "
    "        1304 1323 1342 1361 1381 1400 1420 1440 1459 1480 1500 1520 1541 1562 1582 1603 "
    "        1625 1646 1668 1689 1711 1733 1755 1778 1800 1823 1846 1869 1892 1916 1939 1963 "
    "        1987 2011 2035 2059 2084 2109 2133 2159 2184 2209 2235 2260 2286 2312 2339 2365 "
    "        2392 2419 2446 2473 2500 2527 2555 2583 2611 2639 2668 2696 2725 2754 2783 2812 "
    "        2841 2871 2901 2931 2961 2991 3022 3052 3083 3114 3146 3177 3209 3240 3272 3304 "
    "        3337 3369 3402 3435 3468 3501 3535 3568 3602 3636 3670 3705 3739 3774 3809 3844 "
    "        3879 3915 3950 3986 4022 4059 4095 "
)
SRGB_LINEAR_12 = tuple(  # byte: the numerator of the linear value, over 4095
    int(w) for w in _SRGB_LINEAR_12_TEXT.split()
)

# the arithmetic of safe math mode on the M4: (x, y, a) in, and the eight results in the order of
# the kernel. mix is x + (y - x) * a with the difference exact and one rounding, so mix(1e8, 0.1,
# 1) is 0.1 and mix(inf, 1, 0) is NaN; min and max answer the other operand for a NaN, and the
# second one when both are zeros.
SAFE_MATH = [  # ((x, y, a), the kernel's eight results in its order)
    ((nan, 1.0, 0.0), (nan, nan, 1, 1, nan, 1, nan, 0.0)),
    ((1.0, nan, 0.0), (0.0, 0.0, 1, 1, nan, 1, nan, 1)),
    ((nan, nan, 0.0), (nan, nan, nan, nan, nan, 1, nan, 0.0)),
    ((inf, 1.0, 0.0), (nan, nan, 1, inf, nan, 1, nan, 1)),
    ((-inf, 1.0, 0.0), (nan, nan, -inf, 1, nan, 1, nan, 0.0)),
    ((inf, inf, 0.0), (nan, nan, inf, inf, nan, 1, nan, 1)),
    ((inf, -inf, 0.0), (nan, nan, -inf, inf, nan, 1, nan, 1)),
    ((-inf, inf, 0.0), (nan, nan, -inf, inf, nan, 1, nan, 0.0)),
    ((-0.0, 0.0, 0.0), (-0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0)),
    ((0.0, -0.0, 0.0), (0.0, 0.0, -0.0, -0.0, 0.0, -0.0, 0.0, 0.0)),
    ((-0.0, -0.0, 0.0), (-0.0, 0.0, -0.0, -0.0, 0.0, -0.0, 0.0, 0.0)),
    ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0)),
    ((-2.0, 3.0, 0.5), (-0.0, 0.0, -2, 3, 0.5, 1, -2, 0.0)),
    ((0.1, 100000000.0, 0.0), (0.0, 0.0, 0.1, 1e08, 0.1, 1, 0.1, 0.1)),
    ((100000000.0, 0.1, 1.0), (0.0, 0.0, 0.1, 1e08, 0.1, 1, 1e08, 1)),
    ((3.0, -2.0, 0.25), (0.0, 0.0, -2, 3, 1.75, 1, 3, 1)),
    ((1.0, inf, 1.0), (0.0, 0.0, 1, inf, inf, 1, nan, 1)),
    ((1.0, -inf, 1.0), (0.0, 0.0, -inf, 1, -inf, 1, nan, 1)),
    ((5.0, -5.0, 1.0), (0.0, 0.0, -5, 5, -5, 1, 5, 1)),
    ((-5.0, 5.0, 0.5), (-0.0, 0.0, -5, 5, 0.0, 1, -5, 0.0)),
    ((1e-30, 1.0, 0.0), (0.0, 0.0, 1e-30, 1, 1e-30, 1, 1e-30, 1e-30)),
    ((nan, inf, 0.0), (nan, nan, inf, inf, nan, 1, nan, 0.0)),
    ((-inf, nan, 0.0), (nan, nan, -inf, -inf, nan, -inf, nan, 0.0)),
    ((0.5, 0.5, 0.5), (0.0, 0.0, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5)),
    ((inf, 1.0, 1.0), (nan, nan, 1, inf, nan, 1, nan, 1)),
    ((1.0, inf, 0.5), (0.0, 0.0, 1, inf, inf, 1, nan, 1)),
    ((-inf, 1.0, 0.5), (nan, nan, -inf, 1, nan, 1, nan, 0.0)),
    ((inf, inf, 1.0), (nan, nan, inf, inf, nan, 1, nan, 1)),
    ((2.0, 3.0, nan), (0.0, 0.0, 2, 3, nan, 1, 2, 1)),
]


def f32(v: float) -> float:
    """v as the float32 Apple computed in."""
    return struct.unpack("<f", struct.pack("<f", v))[0]


def h16(v: float) -> float:
    """v rounded to a half, as a float again."""
    return struct.unpack("<e", struct.pack("<e", v))[0]


def half_of(v: float) -> float:
    try:
        return h16(v)
    except OverflowError:  # 65536 and above are +inf in a half
        return math.copysign(math.inf, v)


def bits(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def close(got: float, want: float, rel: float) -> bool:
    """Ours against Apple's: NaN against NaN, a zero or an infinity sign for sign, the rest within
    `rel`."""
    if math.isnan(want) or math.isnan(got):
        return math.isnan(want) and math.isnan(got)
    if want == 0 or math.isinf(want):
        return bits(got) == bits(want)
    return abs(got - want) <= rel * abs(want)


def compile_modes(source: str, out: Path) -> dict[str, Path]:
    """Apple's metal on `source` in its default mode and in safe mode, each to a .metallib."""
    libs = {}
    for mode, flags in (("fast", []), ("safe", ["-fno-fast-math"])):
        (out / f"{mode}.metal").write_text(source)
        for command in (
            ["metal", "-c", f"{mode}.metal", *flags, "-o", f"{mode}.air"],
            ["metallib", f"{mode}.air", "-o", f"{mode}.metallib"],
        ):
            done = subprocess.run(
                ["xcrun", "--sdk", "macosx", *command],
                cwd=out,
                capture_output=True,
                text=True,
                check=False,
            )
            assert done.returncode == 0, done.stderr
        libs[mode] = out / f"{mode}.metallib"
    return libs


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    return ak.build_harness(dylib, tmp_path_factory.mktemp("values_harness"))


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, dict[str, Path]]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("values")
    return {
        mode: ak.cut_bitcode(lib, tmp_path_factory.mktemp(f"values_{mode}"))
        for mode, lib in compile_modes(METAL, out).items()
    }


def run(
    harness: Path, module: Path, kernel: str, threads: int, data: bytes, tmp_path: Path
) -> bytes:
    """One dispatch of `threads` threads of `kernel` on `data`: the whole output buffer back."""
    inp, out = tmp_path / "in.bin", tmp_path / "out.bin"
    inp.write_bytes(data)
    done = ak.run_kernel(harness, module, kernel, threads, inp, out, software=True)
    assert done.returncode == 0, done.stderr[-400:]
    return out.read_bytes()


@pytest.fixture(scope="module")
def v3d_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The dry-run harness -- the Pi's compiler over a fake kernel, which runs nothing -- linked
    with this tree's translator."""
    dylib = ak.patched_library(tmp_path_factory, *SOURCES, tree_name="mesa-host-v3d")
    return ak.build_harness(dylib, tmp_path_factory.mktemp("values_v3d_harness"))


def v3d_instructions(harness: Path, module: Path, kernel: str, tmp_path: Path) -> int:
    """What the V3D's compiler makes of `kernel`, in instructions (V3D_DEBUG=shaderdb)."""
    inp, out = tmp_path / "in.bin", tmp_path / "out.bin"
    inp.write_bytes(struct.pack("<8f", *([-2.0, 2.0] * 4)))
    done = ak.run_kernel(
        harness, module, kernel, 4, inp, out, software=False, extra_env={"V3D_DEBUG": "shaderdb"}
    )
    assert done.returncode == 0, done.stderr[-400:]
    found = re.search(r"MESA_SHADER_COMPUTE shader: (\d+) inst", done.stderr)
    assert found, done.stderr[-400:]
    return int(found.group(1))


def test_pow_is_not_one_bare_pow_on_the_v3d(
    v3d_harness: Path, modules: dict, tmp_path: Path
) -> None:
    """Softpipe computes pow with C's powf and answers pow's definition whatever the translator
    emits, so on it the fault cannot be told from the fix: the V3D lowers a bare pow to
    exp2(log2(x) * y), which is NaN for pow(-2, 2). pow_f32 is two pows and a powr, and as three
    bare pows it is 17 instructions -- what the tree gave before, and what a test of the constant
    exponent written the wrong way round gave too. With the sign of x, the NaN of a negative x and
    the two cases of 1 it is 34."""
    instructions = v3d_instructions(v3d_harness, modules["safe"]["pow_f32"], "pow_f32", tmp_path)
    assert instructions >= 24, (
        f"pow_f32 is {instructions} instructions: pow(-2, 2) is exp2(log2(-2) * 2), NaN, again"
    )


def test_a_gamma_curve_costs_what_powr_does(
    v3d_harness: Path, modules: dict, tmp_path: Path
) -> None:
    """A constant exponent that is not whole stays the bare power it was, 14 instructions on this
    V3D: powr, which did not change, is the measure."""
    for mode in MODES:
        pow_cost = v3d_instructions(v3d_harness, modules[mode]["pow_gamma"], "pow_gamma", tmp_path)
        powr_cost = v3d_instructions(
            v3d_harness, modules[mode]["powr_gamma"], "powr_gamma", tmp_path
        )
        assert pow_cost == powr_cost, (
            f"{mode}: pow(x, 2.2f) is {pow_cost} instructions, powr(x, 2.2f) {powr_cost}"
        )


@pytest.mark.parametrize("mode", MODES)
def test_pow_float(harness: Path, modules: dict, tmp_path: Path, mode: str) -> None:
    data = struct.pack(f"<{2 * len(POW_F32)}f", *[c for (x, y), _ in POW_F32 for c in (x, y)])
    raw = run(harness, modules[mode]["pow_f32"], "pow_f32", len(POW_F32), data, tmp_path)
    wrong = []
    for i, ((x, y), (precise, powr)) in enumerate(POW_F32):
        precise, powr = f32(precise), f32(powr)
        got = struct.unpack_from("<4f", raw, 16 * i)
        for name, g, want in (
            ("precise::pow", got[0], precise),
            ("fast::pow", got[1], precise),
            ("pow", got[3], precise),
            ("powr", got[2], powr),
        ):
            # powr promises x >= 0, and it is exp2(log2(x) * y): NaN for a negative x, and for
            # x ** 0 when x is 0, an infinity or a NaN. Mesa leaves pow to C's powf on softpipe,
            # which answers |x| ** y and 1 there, where the Pi's V3D and Apple answer NaN: those
            # are not compared.
            if name == "powr" and (math.copysign(1.0, x) < 0 or y == 0):
                continue
            if not close(g, want, 2**-19):
                wrong.append(((x, y), name, g, want))
    assert not wrong, f"{mode}: ((x, y), call, got, Apple M4) {wrong}"


@pytest.mark.parametrize("mode", MODES)
def test_pow_half(harness: Path, modules: dict, tmp_path: Path, mode: str) -> None:
    data = struct.pack(f"<{2 * len(POW_F16)}e", *[c for (x, y), _ in POW_F16 for c in (x, y)])
    raw = run(harness, modules[mode]["pow_f16"], "pow_f16", len(POW_F16), data, tmp_path)
    wrong = []
    for i, ((x, y), (precise, powr)) in enumerate(POW_F16):
        precise, powr = h16(precise), h16(powr)
        got = struct.unpack_from("<4e", raw, 8 * i)
        for name, g, want in (
            ("precise::pow", got[0], precise),
            ("fast::pow", got[1], precise),
            ("pow", got[3], precise),
            ("powr", got[2], powr),
        ):
            if name == "powr" and (math.copysign(1.0, x) < 0 or y == 0):
                continue
            if not close(g, want, 2**-9):
                wrong.append(((x, y), name, g, want))
    assert not wrong, f"{mode}: ((x, y), call, got, Apple M4) {wrong}"


@pytest.mark.parametrize("mode", MODES)
def test_pow_constant_exponent(harness: Path, modules: dict, tmp_path: Path, mode: str) -> None:
    for kernel, table, exponents, rel in (
        ("pow_k32", POW_K32, ("2.0f", "2.2f", "3.0f", "0.0f"), 2**-19),
        ("pow_k16", POW_K16, ("2.0h", "0.0h", "3.0h", "-1.0h"), 2**-9),
    ):
        half = kernel == "pow_k16"
        data = struct.pack(f"<{len(table)}{'e' if half else 'f'}", *[x for x, _ in table])
        raw = run(harness, modules[mode][kernel], kernel, len(table), data, tmp_path)
        wrong = []
        for i, (x, wants) in enumerate(table):
            got = struct.unpack_from("<4e" if half else "<4f", raw, (8 if half else 16) * i)
            for exponent, g, want in zip(exponents, got, wants, strict=True):
                if not close(g, want, rel):
                    wrong.append((x, f"pow(x, {exponent})", g, want))
        assert not wrong, f"{mode}: (x, call, got, Apple M4) {wrong}"


@pytest.mark.parametrize("mode", MODES)
@pytest.mark.parametrize("kernel", ["conv_f32", "conv_f16"])
def test_narrow_conversions(
    harness: Path, modules: dict, tmp_path: Path, mode: str, kernel: str
) -> None:
    values = list(CONVERSIONS)
    fmt = "e" if kernel == "conv_f16" else "f"
    data = struct.pack(f"<{len(values)}{fmt}", *[half_of(v) if fmt == "e" else v for v in values])
    raw = run(harness, modules[mode][kernel], kernel, len(values), data, tmp_path)
    wrong = []
    for i, x in enumerate(values):
        got = struct.unpack_from("<4i", raw, 16 * i)
        if got != CONVERSIONS[x]:
            wrong.append((x, got, CONVERSIONS[x]))
    assert not wrong, f"{mode} {kernel}: (x, (char, uchar, short, ushort), Apple M4) {wrong}"


@pytest.mark.parametrize("mode", MODES)
@pytest.mark.parametrize("kernel", ["srgb_pack", "srgb_pack_h"])
def test_srgb_pack(harness: Path, modules: dict, tmp_path: Path, mode: str, kernel: str) -> None:
    vectors = list(SRGB_PACK)
    fmt = "e" if kernel == "srgb_pack_h" else "f"
    data = struct.pack(
        f"<{4 * len(vectors)}{fmt}",
        *[half_of(c) if fmt == "e" else c for v in vectors for c in v],
    )
    raw = run(harness, modules[mode][kernel], kernel, len(vectors), data, tmp_path)
    got = struct.unpack(f"<{len(vectors)}I", raw[: 4 * len(vectors)])

    def channels(word: int) -> tuple[int, int, int, int]:
        return word & 255, (word >> 8) & 255, (word >> 16) & 255, word >> 24

    wrong = []
    for (v, m4), g in zip(SRGB_PACK.items(), got, strict=True):
        if channels(g)[3] != channels(m4)[3] or any(
            abs(a - b) > 1 for a, b in zip(channels(g)[:3], channels(m4)[:3], strict=True)
        ):
            wrong.append((v, channels(g), channels(m4)))
    assert not wrong, (
        f"{mode} {kernel}: ((r, g, b, a), got, Apple M4), alpha exact, the rest within 1: {wrong}"
    )


@pytest.mark.parametrize("mode", MODES)
@pytest.mark.parametrize("kernel", ["srgb_unpack", "srgb_unpack_h"])
def test_srgb_unpack(harness: Path, modules: dict, tmp_path: Path, mode: str, kernel: str) -> None:
    # every byte value in the four channels at once, then three words that tell the channels apart
    words = [b * 0x01010101 for b in range(256)] + [0x80402010, 0xFFEEDDCC, 0x01234567]
    data = struct.pack(f"<{len(words)}I", *words)
    raw = run(harness, modules[mode][kernel], kernel, len(words), data, tmp_path)
    wrong = []
    for i, word in enumerate(words):
        got = struct.unpack_from("<4f", raw, 16 * i)
        for channel in range(3):
            want = SRGB_LINEAR_12[(word >> (8 * channel)) & 255] / 4095
            # the M4's half form is the same value rounded to a half (all 1036 of them)
            slack = 2**-10 * want if kernel == "srgb_unpack_h" else 0.0
            if abs(got[channel] - want) > 0.5 / 4095 + slack + 1e-7:
                wrong.append((hex(word), channel, got[channel], want))
        alpha = (word >> 24) & 255
        want_alpha = h16(alpha / 255) if kernel == "srgb_unpack_h" else alpha / 255
        # in fast math NIR folds the half round trip the half form ends with, so the fast library
        # answers with the float's precision where Apple rounds to a half in both modes
        alpha_slack = 2**-10 * want_alpha if kernel == "srgb_unpack_h" and mode == "fast" else 0.0
        if abs(got[3] - want_alpha) > 1e-7 + alpha_slack:
            wrong.append((hex(word), "alpha", got[3], want_alpha))
    assert not wrong, f"{mode} {kernel}: (word, channel, got, Apple M4) {wrong}"


def test_safe_math(harness: Path, modules: dict, tmp_path: Path) -> None:
    data = struct.pack(f"<{3 * len(SAFE_MATH)}f", *[c for xyz, _ in SAFE_MATH for c in xyz])
    raw = run(harness, modules["safe"]["safe_math"], "safe_math", len(SAFE_MATH), data, tmp_path)
    names = (
        "x * 0",
        "x - x",
        "min",
        "max",
        "mix(x, y, a)",
        "clamp(x, y, 1)",
        "mix(x, y, 0)",
        "clamp(x, 0, 1)",
    )
    wrong = []
    for i, (xyz, wants) in enumerate(SAFE_MATH):
        got = struct.unpack_from("<8f", raw, 32 * i)
        for column, (name, g, want) in enumerate(
            zip(names, got, (f32(v) for v in wants), strict=True)
        ):
            if math.isnan(want) or math.isnan(g):
                same = math.isnan(want) and math.isnan(g)
            elif column in (4, 6):
                # Apple's mix is one fused multiply-add and this tree has none: x + (y - x) * a with
                # its three roundings, within a few float ulp of the larger operand
                same = g == want or abs(g - want) <= 2**-21 * max(abs(v) for v in (*xyz[:2], want))
            elif column in (2, 3, 5, 7) and g == 0 and want == 0:
                # min and max of two zeros have either sign on every GPU: Apple's is the second
                # operand's, softpipe's the first's
                same = True
            else:
                same = bits(g) == bits(want)
            if not same:
                wrong.append((xyz, name, g, want))
    assert not wrong, f"safe: ((x, y, a), operation, got, Apple M4) {wrong}"
