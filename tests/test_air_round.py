"""Metal's round(), rint(), trunc() and ceil() around zero, on softpipe.

round() takes a half away from zero and, on Apple's GPUs, answers +0.0 for -0.0 and for every
negative number that rounds to zero; the other three keep the sign (measured on an M1 and an M5 Max
by Pectin and Malum, December 2026). The kernels are compiled by Apple's metal and run by the
translator of this tree, as in ``test_air_frexp.py``.

Skips when the Metal toolchain, ninja or the read-only host build tree is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import math
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_to_nir.c", "air_intrinsics.c")
NAMES = ("round", "rint", "trunc", "ceil")

METAL = (
    "#include <metal_stdlib>\nusing namespace metal;\n"
    + "".join(
        f"kernel void {space}_{name}(device const float *in [[buffer(0)]], "
        "device float *out [[buffer(1)]], uint t [[thread_position_in_grid]])\n"
        f"{{ out[t] = {space}::{name}(in[t]); }}\n"
        for space in ("precise", "fast")
        for name in NAMES
    )
    + "kernel void half_round(device const half *in [[buffer(0)]], "
    "device float *out [[buffer(1)]], uint t [[thread_position_in_grid]])\n"
    "{ out[t] = (float)round(in[t]); }\n"
)

UNDER_HALF = struct.unpack("<f", struct.pack("<I", 0x3EFFFFFF))[0]
VALUES = [
    0.0,
    0.25,
    UNDER_HALF,
    0.5,
    0.75,
    1.0,
    1.5,
    2.5,
    3.499,
    1e6 + 0.5,
    2.0**24,
    1e30,
    math.inf,
]
VALUES += [-v for v in VALUES]


def bits(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def metal_round(v: float) -> float:
    if math.isinf(v) or abs(v) >= 2**23:
        return v
    r = math.floor(abs(v) + 0.5) if abs(v) != UNDER_HALF else 0
    return math.copysign(r, v) if r else 0.0


def expected(name: str, v: float) -> float:
    if name == "round":
        return metal_round(v)
    if math.isinf(v):
        return v
    return math.copysign(float({"rint": round, "trunc": math.trunc, "ceil": math.ceil}[name](v)), v)


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    dylib = ak.patched_library(tmp_path_factory, *SOURCES)
    return ak.build_harness(dylib, tmp_path_factory.mktemp("round_harness"))


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    metallib = ak.compile_metal(METAL, tmp_path_factory.mktemp("round"), "round")
    return ak.cut_bitcode(metallib, tmp_path_factory.mktemp("round_bc"))


@pytest.mark.parametrize("space", ["precise", "fast"])
@pytest.mark.parametrize("name", NAMES)
def test_float(harness: Path, modules: dict[str, Path], tmp_path: Path, space: str, name: str):
    kernel = f"{space}_{name}"
    inp, out = tmp_path / "in.bin", tmp_path / "out.bin"
    inp.write_bytes(struct.pack(f"<{len(VALUES)}f", *VALUES))
    done = ak.run_kernel(harness, modules[kernel], kernel, len(VALUES), inp, out, software=True)
    assert done.returncode == 0, done.stderr[-400:]
    got = struct.unpack(f"<{len(VALUES)}f", out.read_bytes()[: 4 * len(VALUES)])
    wrong = [
        (v, g, expected(name, v))
        for v, g in zip(VALUES, got, strict=True)
        if bits(g) != bits(expected(name, v))
    ]
    assert not wrong, f"{kernel}: (input, got, expected) {wrong}"


def test_round_keeps_a_nan(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    inp, out = tmp_path / "in.bin", tmp_path / "out.bin"
    inp.write_bytes(struct.pack("<4f", math.nan, -math.nan, math.nan, 1.0))
    done = ak.run_kernel(
        harness, modules["precise_round"], "precise_round", 4, inp, out, software=True
    )
    assert done.returncode == 0, done.stderr[-400:]
    got = struct.unpack("<4f", out.read_bytes()[:16])
    assert all(math.isnan(g) for g in got[:3]) and got[3] == 1.0


def test_half(harness: Path, modules: dict[str, Path], tmp_path: Path) -> None:
    values = [-0.0, -0.25, 0.25, -0.5, 0.5, 2.5, -2.5, 65504.0]
    inp, out = tmp_path / "in.bin", tmp_path / "out.bin"
    inp.write_bytes(struct.pack(f"<{len(values)}e", *values))
    done = ak.run_kernel(
        harness, modules["half_round"], "half_round", len(values), inp, out, software=True
    )
    assert done.returncode == 0, done.stderr[-400:]
    got = struct.unpack(f"<{len(values)}f", out.read_bytes()[: 4 * len(values)])
    assert [bits(g) for g in got] == [bits(metal_round(v)) for v in values], got
