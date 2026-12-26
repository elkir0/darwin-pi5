"""Shader tests from Project Malum and Pectin (main of 2026-12-25, MIT) through our AIR translator.

Every function in ``tools/gpu/air/tests/nb_*.ll`` is tested on both
``build/gpu/host-v3d/libdtv-air.dylib`` (does V3D compile it?) and
``build/gpu/host/libdtv-air.dylib`` (does softpipe compute the expected values?).
Expected values are computed in Python from what each project's C test or shader
specification expects. Functions that should succeed and that our translator refuses,
crashes on, or miscomputes are marked ``xfail(strict=True)`` with our exact sentence or
wrong-vs-right values.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import math
import os
import re
import struct
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import pytest

from tests import air_kernels as ak

ROOT = Path(__file__).resolve().parents[1]
FIXTURE_DIR = ROOT / "tools" / "gpu" / "air" / "tests"
KERNEL_HARNESS_SRC = ROOT / "tests" / "air_kernel_host.c"
DRAW_HARNESS_SRC = ROOT / "tests" / "air_draw_host.c"

# Metal pixel formats
FMT_RGBA8_UNORM = 70
FMT_RG11B10_FLOAT = 92
FMT_RGBA16_FLOAT = 115
FMT_RGBA32_UINT = 123
FMT_RGBA32_SINT = 124
FMT_RGBA32_FLOAT = 125
FMT_DEPTH32_FLOAT = 252
FMT_DEPTH32_STENCIL8 = 260

# Metal vertex formats
VFMT_USHORT2 = 13
VFMT_FLOAT2 = 29
VFMT_FLOAT4 = 31

# Fullscreen quad vertices: (pos: float4, pad: float4), stride 32.
QUAD_POSITIONS = [
    (-1.0, -1.0, 0.5, 1.0),
    (1.0, -1.0, 0.5, 1.0),
    (-1.0, 1.0, 0.5, 1.0),
    (1.0, 1.0, 0.5, 1.0),
]
QUAD_VERTS = b"".join(struct.pack("<4f4f", *p, 0.0, 0.0, 0.0, 0.0) for p in QUAD_POSITIONS)


def _v3d_env() -> dict[str, str]:
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    env["NIR_DEBUG"] = "novalidate"
    return env


def _softpipe_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {**_v3d_env(), "RWA_SOFTWARE": "1"}
    if extra:
        env.update(extra)
    return env


def _last_line(proc: subprocess.CompletedProcess[str]) -> str:
    text = (proc.stderr or proc.stdout).strip()
    if not text:
        return f"returncode={proc.returncode}"
    return text.splitlines()[-1]


def _extract_func_body(text: str, name: str) -> str:
    m = re.search(rf"^define [^@]*@{re.escape(name)}\(.*?^\}}", text, re.M | re.S)
    assert m is not None, f"missing function @{name}"
    return m.group(0)


def _assemble_entry(llvm_as: str, fixture: str, stage: str, name: str, out_dir: Path) -> Path:
    """Assemble one entry point (stage, name) from ``tools/gpu/air/tests/FIXTURE.ll`` to .bc.

    Drops an unused module-level ``@__air_sampler_state`` when ``name`` does not reference it
    (as Metal's per-function module split does), while preserving every global initializer
    that ``name`` does use.
    """
    dst = out_dir / f"{fixture}__{stage}__{name}.bc"
    if dst.is_file():
        return dst
    text = (FIXTURE_DIR / f"{fixture}.ll").read_text()
    m = re.search(rf"^!(\d+) = !{{ptr @{re.escape(name)},", text, re.M)
    assert m is not None, f"no metadata node for @{name} in {fixture}.ll"
    node = m.group(1)
    body = _extract_func_body(text, name)
    only = re.sub(r"^!air\.(?:kernel|vertex|fragment) = .*$", "", text, flags=re.M)
    if "@__air_sampler_state" not in body and "@__air_sampler_state" in only:
        # Remove unused inline sampler and any other function that references it.
        other_defs = re.findall(r"^define [^@]*@(\w+)\(", only, re.M)
        for other in other_defs:
            if other == name:
                continue
            other_body = _extract_func_body(only, other)
            if "@__air_sampler_state" in other_body:
                only = only.replace(other_body, "")
                only = re.sub(rf"^!\d+ = !{{ptr @{re.escape(other)},.*$", "", only, flags=re.M)
        only = re.sub(r"^@__air_sampler_state = .*$", "", only, flags=re.M)
    only += f"\n!air.{stage} = !{{!{node}}}\n"
    res = subprocess.run(
        [llvm_as, "-o", str(dst), "-"], input=only, capture_output=True, text=True, check=False
    )
    assert res.returncode == 0, f"llvm-as failed on {fixture}.ll ({name}):\n{res.stderr}"
    return dst


def _pack_ufloat(val: float, exp_bits: int, mant_bits: int) -> int:
    """Encode a non-negative finite float into an unsigned mini-float (bias 15)."""
    if val <= 0.0:
        return 0
    m, e = math.frexp(val)
    # val = m * 2^e with 0.5 <= m < 1.0 -> (2*m) * 2^(e-1)
    exp = (e - 1) + 15
    assert 1 <= exp < (1 << exp_bits), f"value {val} out of normal range"
    mant = round((2.0 * m - 1.0) * (1 << mant_bits))
    if mant == (1 << mant_bits):
        mant = 0
        exp += 1
    return (exp << mant_bits) | mant


def _pack_rg11b10f(r: float, g: float, b: float) -> int:
    return _pack_ufloat(r, 5, 6) | (_pack_ufloat(g, 5, 6) << 11) | (_pack_ufloat(b, 5, 5) << 22)


def _round_away_from_zero_pos0_f32(bits: int) -> int:
    """Metal round(float): halves away from zero, zero result is always +0.0."""
    x = struct.unpack("<f", struct.pack("<I", bits))[0]
    if math.isinf(x) or math.isnan(x):
        return bits
    r = math.copysign(math.floor(abs(x) + 0.5), x)
    if r == 0.0:
        return 0x00000000
    return struct.unpack("<I", struct.pack("<f", r))[0]


def _round_away_from_zero_pos0_f16(bits: int) -> int:
    """Metal round(half): halves away from zero, zero result is always +0.0h."""
    x = struct.unpack("<e", struct.pack("<H", bits))[0]
    if math.isinf(x) or math.isnan(x):
        return bits
    r = math.copysign(math.floor(abs(x) + 0.5), x)
    if r == 0.0:
        return 0x0000
    return struct.unpack("<H", struct.pack("<e", r))[0]


def _f16(x: float) -> float:
    return struct.unpack("<e", struct.pack("<e", x))[0]


@pytest.fixture(scope="module")
def llvm_as_bin() -> str:
    tool = ak.find_llvm_as()
    if tool is None:
        pytest.skip("llvm-as not found in PATH or /opt/homebrew/opt/llvm*")
    return tool


@pytest.fixture(scope="module")
def bc_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return tmp_path_factory.mktemp("nb_bc")


@pytest.fixture(scope="module")
def harnesses(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    patch_root = Path(tempfile.gettempdir()) / "dtv-patched-air"
    sp_dylib = ak.build_patched_library(patch_root, "air_metal.c")
    if sp_dylib is None:
        ak.require_host()
        sp_dylib = ak.HOST_DYLIB
    v3d_dylib = ak.build_patched_library(patch_root, "air_metal.c", tree_name="mesa-host-v3d")
    if v3d_dylib is None:
        ak.require_v3d()
        v3d_dylib = ak.V3D_DYLIB
    return {
        "k_sp": ak.build_harness(sp_dylib, tmp_path_factory.mktemp("nb_k_sp"), KERNEL_HARNESS_SRC),
        "k_v3d": ak.build_harness(
            v3d_dylib, tmp_path_factory.mktemp("nb_k_v3d"), KERNEL_HARNESS_SRC
        ),
        "d_sp": ak.build_harness(sp_dylib, tmp_path_factory.mktemp("nb_d_sp"), DRAW_HARNESS_SRC),
        "d_v3d": ak.build_harness(v3d_dylib, tmp_path_factory.mktemp("nb_d_v3d"), DRAW_HARNESS_SRC),
    }


def _run(
    cmd: list[str], *, software: bool, extra_env: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    env = _softpipe_env(extra_env) if software else _v3d_env()
    return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60, check=False)


# ==============================================================================
# 1. varyings (nb_varyings.ll — Project Malum)
# ==============================================================================

VARYING_CASES: list[tuple[str, int, int, str]] = [
    ("bool1", 1, 1, "b"),
    ("bool3", 3, 1, "b"),
    ("char1", 1, 8, "s"),
    ("uchar1", 1, 8, "u"),
    ("uchar4", 4, 8, "u"),
    ("short2", 2, 16, "s"),
    ("ushort1", 1, 16, "u"),
    ("int1", 1, 32, "s"),
    ("uint3", 3, 32, "u"),
    ("half2", 2, 16, "f"),
    ("float4", 4, 32, "f"),
]

# All 14 test values from ref/malum/test_air_values.c, packed into 4-element tuples.
VARYING_INPUTS = [
    (0, 1, -1, 2),
    (127, 128, 200, 255),
    (256, -128, 32767, 1000),
    (-2000, 2048, -1, 0),
]


def _expected_varying(
    lanes: int, bits: int, kind: str, vals: tuple[int, int, int, int]
) -> tuple[int, ...]:
    out = []
    mask = (1 << bits) - 1
    sign_bit = 1 << (bits - 1)
    for i in range(4):
        x = vals[i] if i < lanes else 0
        if kind == "b":
            out.append(1 if x != 0 else 0)
        elif kind == "f":
            out.append(x)
        elif kind == "s":
            u = x & mask
            out.append(u - (1 << bits) if (u & sign_bit) else u)
        else:
            u = x & mask
            out.append(u - (1 << 32) if (u & (1 << 31)) else u)
    return tuple(out)


@pytest.mark.parametrize(
    ("name", "lanes", "bits", "kind"), VARYING_CASES, ids=[c[0] for c in VARYING_CASES]
)
def test_varyings_v3d(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    lanes: int,
    bits: int,
    kind: str,
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_varyings", "vertex", f"{name}_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_varyings", "fragment", f"{name}_fragment", bc_dir)
    vs_in = tmp_path / "in.bin"
    vs_in.write_bytes(struct.pack("<4i", 1, 2, 3, 4))
    out_bin = tmp_path / "out.bin"
    res = _run(
        [
            str(harnesses["d_v3d"]),
            "--no-clear",
            "--no-attrs",
            "--primitive",
            "0",
            "--vs-buf",
            f"0:{vs_in}",
            str(vs_bc),
            f"{name}_vertex",
            str(fs_bc),
            f"{name}_fragment",
            "0",
            "-",
            "0",
            str(FMT_RGBA32_SINT),
            str(out_bin),
        ],
        software=False,
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(
    ("name", "lanes", "bits", "kind"), VARYING_CASES, ids=[c[0] for c in VARYING_CASES]
)
def test_varyings_softpipe(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    lanes: int,
    bits: int,
    kind: str,
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_varyings", "vertex", f"{name}_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_varyings", "fragment", f"{name}_fragment", bc_dir)
    vs_in = tmp_path / "in.bin"
    out_bin = tmp_path / "out.bin"
    for raw in VARYING_INPUTS:
        vals = tuple(5 if (kind == "f" and x > 2048) else x for x in raw)
        vs_in.write_bytes(struct.pack("<4i", *vals))
        res = _run(
            [
                str(harnesses["d_sp"]),
                "--no-clear",
                "--no-attrs",
                "--primitive",
                "0",
                "--vs-buf",
                f"0:{vs_in}",
                str(vs_bc),
                f"{name}_vertex",
                str(fs_bc),
                f"{name}_fragment",
                "0",
                "-",
                "0",
                str(FMT_RGBA32_SINT),
                str(out_bin),
            ],
            software=True,
        )
        assert res.returncode == 0, _last_line(res)
        got = struct.unpack("<4i", out_bin.read_bytes())
        want = _expected_varying(lanes, bits, kind, vals)  # type: ignore[arg-type]
        assert got == want, f"{name}({vals}): got {got}, want {want}"


# ==============================================================================
# 2. values (nb_values.ll — Project Malum)
# ==============================================================================

BITS_CASES = [
    ("bits_i8", 8, 1),
    ("bits_i16", 16, 1),
    ("bits_i32", 32, 1),
    ("bits_i64", 64, 1),
    ("bits_v4i8", 8, 4),
    ("bits_v4i16", 16, 4),
    ("bits_v2i32", 32, 2),
    ("bits_v2i64", 64, 2),
]

ROUND_F32_INPUTS = [
    0x00000000,
    0x80000000,
    0x3E800000,
    0xBE800000,
    0x3EFFFFFF,
    0xBEFFFFFF,
    0x3F000000,
    0xBF000000,
    0x40200000,
    0xC0200000,
    0xC0100000,
    0x4AFFFFFF,
    0xCB000001,
    0x7F800000,
    0xFF800000,
]

ROUND_F16_INPUTS = [
    0x0000,
    0x8000,
    0x3400,
    0xB400,
    0x37FF,
    0xB7FF,
    0x3800,
    0xB800,
    0x4100,
    0xC100,
    0xC080,
    0xE401,
    0x7C00,
    0xFC00,
]

VALUES_ALL = [c[0] for c in BITS_CASES] + ["round_f32", "round_f16", "round_v4f16"]


@pytest.mark.parametrize("name", VALUES_ALL)
def test_values_v3d(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_values", "kernel", name, bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(bytes(64))
    out_bin = tmp_path / "out.bin"
    res = _run(
        [str(harnesses["k_v3d"]), str(bc), name, "1", str(in_bin), str(out_bin)], software=False
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(("name", "bits", "ncomp"), BITS_CASES, ids=[c[0] for c in BITS_CASES])
def test_values_bits_softpipe(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    bits: int,
    ncomp: int,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_values", "kernel", name, bc_dir)
    mask = (1 << bits) - 1
    values = [
        0,
        1,
        1 << (bits - 1),
        mask,
        6,
        0x5A5A5A5A5A5A5A5A & mask,
        (1 << (bits // 2)) & mask,
        0x0000000100000000 & mask,
    ]
    bpe = bits // 8
    fmt = {1: "B", 2: "H", 4: "I", 8: "Q"}[bpe]
    in_bin = tmp_path / "in.bin"
    out_bin = tmp_path / "out.bin"
    # V3D always lowers 64-bit ops; raw softpipe aborts on 64-bit find_lsb without lowering.
    extra_env = {"RWA_LOWER_INT64": "1"} if bits == 64 else None
    for k in range(0, len(values), ncomp):
        inp = [values[(k + c) % len(values)] for c in range(ncomp)]
        in_bin.write_bytes(struct.pack(f"<{ncomp}{fmt}", *inp).ljust(64, b"\0"))
        res = _run(
            [str(harnesses["k_sp"]), str(bc), name, "1", str(in_bin), str(out_bin)],
            software=True,
            extra_env=extra_env,
        )
        assert res.returncode == 0, _last_line(res)
        got = struct.unpack(f"<{3 * ncomp}{fmt}", out_bin.read_bytes()[: 3 * ncomp * bpe])
        for c, x in enumerate(inp):
            want_ctz = bits if x == 0 else (x & -x).bit_length() - 1
            want_clz = bits if x == 0 else bits - x.bit_length()
            want_pop = x.bit_count()
            assert got[0 * ncomp + c] == want_ctz, (
                f"{name} ctz({hex(x)}): got {got[c]}, want {want_ctz}"
            )
            assert got[1 * ncomp + c] == want_clz, (
                f"{name} clz({hex(x)}): got {got[ncomp + c]}, want {want_clz}"
            )
            assert got[2 * ncomp + c] == want_pop, (
                f"{name} pop({hex(x)}): got {got[2 * ncomp + c]}, want {want_pop}"
            )


@pytest.mark.parametrize(
    ("name", "bpe", "ncomp", "inputs", "expected_fn"),
    [
        ("round_f32", 4, 1, ROUND_F32_INPUTS, _round_away_from_zero_pos0_f32),
        ("round_f16", 2, 1, ROUND_F16_INPUTS, _round_away_from_zero_pos0_f16),
        ("round_v4f16", 2, 4, ROUND_F16_INPUTS, _round_away_from_zero_pos0_f16),
    ],
    ids=["round_f32", "round_f16", "round_v4f16"],
)
def test_values_round_softpipe(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    bpe: int,
    ncomp: int,
    inputs: list[int],
    expected_fn: Any,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_values", "kernel", name, bc_dir)
    fmt = "I" if bpe == 4 else "H"
    in_bin = tmp_path / "in.bin"
    out_bin = tmp_path / "out.bin"
    for k in range(0, len(inputs), ncomp):
        inp = [inputs[(k + c) % len(inputs)] for c in range(ncomp)]
        want = tuple(expected_fn(x) for x in inp)
        in_bin.write_bytes(struct.pack(f"<{ncomp}{fmt}", *inp).ljust(64, b"\0"))
        res = _run(
            [str(harnesses["k_sp"]), str(bc), name, "1", str(in_bin), str(out_bin)], software=True
        )
        assert res.returncode == 0, _last_line(res)
        got = struct.unpack(f"<{ncomp}{fmt}", out_bin.read_bytes()[: ncomp * bpe])
        assert got == want, (
            f"{name}({[hex(x) for x in inp]}): "
            f"got {[hex(x) for x in got]}, want {[hex(x) for x in want]}"
        )


# ==============================================================================
# 3. read (nb_read.ll — Pectin)
# ==============================================================================

READ_SPECS: dict[str, tuple[list[str], int, int, int, str]] = {
    "read_2d": (
        ["--tex-mips", "3", "--tex-write", "2,0,5,9,0,1,1,1"],
        FMT_RGBA32_FLOAT,
        64,
        64,
        "f32x4",
    ),
    "read_2d_i16": (
        ["--tex-mips", "3", "--tex-write", "2,0,5,9,0,1,1,1"],
        FMT_RGBA16_FLOAT,
        64,
        64,
        "f16x4",
    ),
    "read_2d_array": (
        [
            "--tex-type",
            "3",
            "--tex-layers",
            "4",
            "--tex-mips",
            "3",
            "--tex-write",
            "2,3,5,9,0,1,1,1",
        ],
        FMT_RGBA32_FLOAT,
        64,
        64,
        "f32x4",
    ),
    "read_3d": (
        [
            "--tex-type",
            "7",
            "--tex-depth",
            "16",
            "--tex-mips",
            "3",
            "--tex-write",
            "2,0,5,9,3,1,1,1",
        ],
        FMT_RGBA32_FLOAT,
        64,
        64,
        "f32x4",
    ),
    "read_cube": (
        [
            "--tex-type",
            "5",
            "--tex-layers",
            "1",
            "--tex-mips",
            "3",
            "--tex-write",
            "2,3,5,9,0,1,1,1",
        ],
        FMT_RGBA32_FLOAT,
        64,
        64,
        "f32x4",
    ),
    "read_2d_ms": (
        ["--tex-type", "4", "--tex-samples", "4"],
        FMT_RGBA32_FLOAT,
        16,
        16,
        "f32x4_ms",
    ),
    "read_depth": (
        ["--tex-mips", "3", "--tex-write", "2,0,5,9,0,1,1,1"],
        FMT_DEPTH32_FLOAT,
        64,
        64,
        "d32",
    ),
}

CUBE_V3D_XFAIL = pytest.mark.xfail(
    strict=True,
    reason=(
        "Assertion failed: (instr->sampler_dim != GLSL_SAMPLER_DIM_CUBE), "
        "function v3d_vir_emit_tex, file v3d_tex.c, line 372."
    ),
)
CUBE_SP_XFAIL = pytest.mark.xfail(
    strict=True,
    reason=(
        "txf on GLSL_SAMPLER_DIM_CUBE returns garbage on softpipe instead of (0.25, 0.5, 0.75, 1.0)"
    ),
)

READ_V3D_PARAMS = [
    pytest.param(f"{base}_{suf}", base, marks=CUBE_V3D_XFAIL if base == "read_cube" else ())
    for base in READ_SPECS
    for suf in ("sampler", "plain")
]
READ_SP_PARAMS = [
    pytest.param(f"{base}_{suf}", base, marks=CUBE_SP_XFAIL if base == "read_cube" else ())
    for base in READ_SPECS
    for suf in ("sampler", "plain")
]


def _read_cmd(
    harness: Path, bc: Path, name: str, base: str, tmp_path: Path, *, software: bool
) -> tuple[list[str], Path]:
    flags, pfmt, w, h, kind = READ_SPECS[base]
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(bytes(64))
    out_bin = tmp_path / "out.bin"
    tex_bin = tmp_path / "tex.bin"
    extra = list(flags)
    if kind == "f32x4":
        tex_bin.write_bytes(struct.pack("<4f", 0.25, 0.5, 0.75, 1.0))
    elif kind == "f16x4":
        tex_bin.write_bytes(struct.pack("<4e", 0.25, 0.5, 0.75, 1.0))
    elif kind == "d32":
        tex_bin.write_bytes(struct.pack("<f", 0.375))
    elif kind == "f32x4_ms":
        tex_bin.write_bytes(bytes(16))
        if software:
            extra += ["--tex-usage", "5", "--tex-clear", "0.25,0.5,0.75,1.0"]
        else:
            extra += ["--tex-usage", "1", "--no-tex-write"]
    cmd = [
        str(harness),
        "--out-buf",
        "0",
        *extra,
        str(bc),
        name,
        "1",
        str(in_bin),
        str(out_bin),
        str(tex_bin),
        str(pfmt),
        str(w),
        str(h),
        "rgba",
    ]
    return cmd, out_bin


@pytest.mark.parametrize(("name", "base"), READ_V3D_PARAMS)
def test_read_v3d(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str, base: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_read", "kernel", name, bc_dir)
    cmd, _ = _read_cmd(harnesses["k_v3d"], bc, name, base, tmp_path, software=False)
    res = _run(cmd, software=False)
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(("name", "base"), READ_SP_PARAMS)
def test_read_softpipe(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str, base: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_read", "kernel", name, bc_dir)
    cmd, out_bin = _read_cmd(harnesses["k_sp"], bc, name, base, tmp_path, software=True)
    res = _run(cmd, software=True)
    assert res.returncode == 0, _last_line(res)
    kind = READ_SPECS[base][4]
    raw = out_bin.read_bytes()
    if kind in ("f32x4", "f32x4_ms"):
        assert struct.unpack("<4f", raw[:16]) == (0.25, 0.5, 0.75, 1.0)
    elif kind == "f16x4":
        assert struct.unpack("<4e", raw[:8]) == (0.25, 0.5, 0.75, 1.0)
    else:
        assert struct.unpack("<f", raw[:4]) == (0.375,)


# ==============================================================================
# 4. argument_buffer (nb_argument_buffer.ll — Pectin)
# ==============================================================================

ARGBUF_NO_STRUCT_INFO = (
    "interface: an argument buffer (unnamed) with no air.struct_type_info, "
    "so nothing says what is in it"
)
ARGBUF_NO_MATERIAL = (
    "interface: an argument buffer (material) whose struct type Material the module does not "
    "declare, so its members' address spaces cannot be read"
)


@pytest.mark.parametrize(
    "name",
    [
        pytest.param(
            "pointer_kernel", marks=pytest.mark.xfail(strict=True, reason=ARGBUF_NO_STRUCT_INFO)
        ),
    ],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_argument_buffer_kernel(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    backend: str,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_argument_buffer", "kernel", name, bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(bytes(64))
    out_bin = tmp_path / "out.bin"
    h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
    res = _run(
        [str(h), str(bc), name, "1", str(in_bin), str(out_bin)], software=(backend == "softpipe")
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(
    ("vs_name", "fs_name"),
    [
        pytest.param(
            "pointer_vertex",
            "plain_fragment",
            marks=pytest.mark.xfail(strict=True, reason=ARGBUF_NO_STRUCT_INFO),
        ),
        ("plain_vertex", "plain_fragment"),
        pytest.param(
            "plain_vertex",
            "texture_fragment",
            marks=pytest.mark.xfail(strict=True, reason=ARGBUF_NO_MATERIAL),
        ),
    ],
    ids=["pointer_vertex", "plain_vertex_and_fragment", "texture_fragment"],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_argument_buffer_render(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    vs_name: str,
    fs_name: str,
    backend: str,
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_argument_buffer", "vertex", vs_name, bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_argument_buffer", "fragment", fs_name, bc_dir)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--no-attrs",
            "--primitive",
            "0",
            str(vs_bc),
            vs_name,
            str(fs_bc),
            fs_name,
            "0",
            "-",
            "0",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)


def test_argument_buffer_plain_fragment_value(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path
) -> None:
    """plain_fragment paired with a fullscreen quad writes (1, 0, 0, 1)."""
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_argument_buffer", "fragment", "plain_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    res = _run(
        [
            str(harnesses["d_sp"]),
            "--no-clear",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "plain_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=True,
    )
    assert res.returncode == 0, _last_line(res)
    assert struct.unpack("<4f", out_bin.read_bytes()) == (1.0, 0.0, 0.0, 1.0)


# ==============================================================================
# 5. targets (nb_pectin_targets.ll — Pectin; nb_malum_targets.ll — Project Malum)
# ==============================================================================

SAMPLER_COMPARE_10 = (
    "the shader's own sampler at index 0 carries compare function 10, "
    "and Metal's compare_func has nine values: 0 none to 8 never"
)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_pectin_amplified_vertex(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    """amplified_vertex outputs position=(id, count, 0, 1) = (0, 1, 0, 1) -> pixel (4, 0) on 8x8."""
    vs_bc = _assemble_entry(llvm_as_bin, "nb_pectin_targets", "vertex", "amplified_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", "float_fragment", bc_dir)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    pfmt = FMT_RG11B10_FLOAT if backend == "v3d" else FMT_RGBA8_UNORM
    clear_args = ["--no-clear"] if backend == "v3d" else ["--clear", "0,0,0,0"]
    res = _run(
        [
            str(h),
            *clear_args,
            "--no-attrs",
            "--primitive",
            "0",
            str(vs_bc),
            "amplified_vertex",
            str(fs_bc),
            "float_fragment",
            "0",
            "-",
            "0",
            str(pfmt),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        grid = out_bin.read_bytes()
        hits = [
            (x, y)
            for y in range(8)
            for x in range(8)
            if any(grid[(y * 8 + x) * 4 : (y * 8 + x) * 4 + 4])
        ]
        # NDC (0, 1) maps to x = (0 + 1)/2 * 8 = 4, y = (1 - 1)/2 * 8 = 0.
        assert hits == [(4, 0)], hits


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
@pytest.mark.xfail(strict=True, reason=SAMPLER_COMPARE_10)
def test_pectin_targets_texture_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_pectin_targets", "vertex", "amplified_vertex", bc_dir)
    fs_bc = _assemble_entry(
        llvm_as_bin, "nb_pectin_targets", "fragment", "texture_fragment", bc_dir
    )
    tex_bin = tmp_path / "t92.bin"
    tex_bin.write_bytes(struct.pack("<I", _pack_rg11b10f(0.5, 0.25, 2.0)))
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--no-attrs",
            "--primitive",
            "0",
            "--fs-tex",
            f"{tex_bin}:{FMT_RG11B10_FLOAT}:1:1",
            str(vs_bc),
            "amplified_vertex",
            str(fs_bc),
            "texture_fragment",
            "0",
            "-",
            "0",
            str(FMT_RG11B10_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_pectin_rg11b10f_blend_src_alpha_saturated(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    """test_targets.c uses src_rgb=8, dst_rgb=9, src_a=10 (SourceAlphaSaturated) on RG11B10Float."""
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", "float_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--blend",
            "8,9,10,0",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "float_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RG11B10_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(
    ("blend_spec", "expected"),
    [
        # src=(0.5, 0.25, 2.0, 0.5), dst=(0.125, 0.25, 0.5, 0.75):
        # RGB factor = min(As, 1 - Ad) = 0.25; alpha factor = 1.0.
        ("10,0,10,0", (0.125, 0.0625, 0.5, 0.5)),
        ("0,10,0,10", (0.03125, 0.0625, 0.125, 0.75)),
    ],
    ids=["source_factor", "destination_factor"],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_blend_src_alpha_saturated_rgba16f(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    blend_spec: str,
    expected: tuple[float, float, float, float],
    backend: str,
) -> None:
    """MTLBlendFactorSourceAlphaSaturated in RGBA16Float: alpha factor is 1.0 (ref/blend_m4.txt)."""
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", "float_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    clear_args = ["--no-clear"] if backend == "v3d" else ["--clear", "0.125,0.25,0.5,0.75"]
    res = _run(
        [
            str(h),
            *clear_args,
            "--blend",
            blend_spec,
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "float_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA16_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        got = struct.unpack("<4f", out_bin.read_bytes())
        assert got == expected, f"{blend_spec}: got {got}, want {expected}"


@pytest.mark.parametrize(
    ("fs_name", "pfmt", "expected"),
    [
        ("float_fragment", FMT_RGBA32_FLOAT, struct.pack("<4f", 0.5, 0.25, 2.0, 0.5)),
        ("float_fragment", FMT_RG11B10_FLOAT, struct.pack("<I", _pack_rg11b10f(0.5, 0.25, 2.0))),
        ("int_fragment", FMT_RGBA32_SINT, struct.pack("<4i", -3, 4, 5, 6)),
        ("uint_fragment", FMT_RGBA32_UINT, struct.pack("<4I", 3, 4, 5, 1)),
    ],
    ids=["float_rgba32f", "float_rg11b10f", "int_rgba32s", "uint_rgba32u"],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_malum_targets_color(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    fs_name: str,
    pfmt: int,
    expected: bytes,
    backend: str,
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", fs_name, bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            fs_name,
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(pfmt),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert out_bin.read_bytes() == expected


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_malum_targets_stencil_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", "stencil_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    depth_out = tmp_path / "depth.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--depth-format",
            str(FMT_DEPTH32_STENCIL8),
            "--depth-out",
            str(depth_out),
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "stencil_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        depth, stencil = struct.unpack("<fI", depth_out.read_bytes())
        assert depth == pytest.approx(0.25)
        assert stencil == 165


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_malum_targets_storing_vertex(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "storing_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "fragment", "float_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    vs_out = tmp_path / "vs_out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--vs-buf",
            "1:-",
            "--vs-out",
            f"1:{vs_out}",
            str(vs_bc),
            "storing_vertex",
            str(fs_bc),
            "float_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        got = struct.unpack("<16f", vs_out.read_bytes()[:64])
        want = tuple(v for p in QUAD_POSITIONS for v in p)
        assert got == want


# ==============================================================================
# 6. mix (nb_mix.ll — Project Malum)
# ==============================================================================

MIX_THREADS = 4
MIX_INPUTS = [
    # (a, b, t) per thread — exact binary fractions so float and half match tightly.
    ((1.0, 2.0, 3.0, 4.0), (5.0, 6.0, 7.0, 8.0), (0.25, 0.5, 0.75, 1.0)),
    ((-2.0, 0.5, 4.0, -8.0), (6.0, -3.5, 12.0, 0.0), (0.0, 0.25, 0.5, 0.75)),
    ((0.0, 1.0, -1.0, 2.5), (4.0, 9.0, 7.0, 6.5), (0.5, 0.125, 0.875, 0.25)),
    ((8.0, -4.0, 2.0, 0.25), (0.0, 4.0, -6.0, 4.25), (0.75, 0.5, 0.25, 0.5)),
]


@pytest.mark.parametrize("name", ["mix_float", "mix_half"])
def test_mix_v3d(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_mix", "kernel", name, bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(bytes(MIX_THREADS * 48))
    out_bin = tmp_path / "out.bin"
    res = _run(
        [
            str(harnesses["k_v3d"]),
            "--out-buf",
            "0",
            "--buf",
            f"1:{in_bin}",
            str(bc),
            name,
            "1",
            str(in_bin),
            str(out_bin),
        ],
        software=False,
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize("name", ["mix_float", "mix_half"])
def test_mix_softpipe(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_mix", "kernel", name, bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(b"".join(struct.pack("<12f", *a, *b, *t) for a, b, t in MIX_INPUTS))
    out_bin = tmp_path / "out.bin"
    res = _run(
        [
            str(harnesses["k_sp"]),
            "--out-buf",
            "0",
            "--buf",
            f"1:{in_bin}",
            str(bc),
            name,
            str(MIX_THREADS),
            str(in_bin),
            str(out_bin),
        ],
        software=True,
    )
    assert res.returncode == 0, _last_line(res)
    got = struct.unpack(f"<{MIX_THREADS * 16}f", out_bin.read_bytes()[: MIX_THREADS * 64])
    cast = _f16 if name == "mix_half" else float
    want: list[float] = []
    for a, b, t in MIX_INPUTS:
        av = [cast(x) for x in a]
        bv = [cast(x) for x in b]
        tv = [cast(x) for x in t]
        c = cast(0.3125)
        want += [cast(av[i] + (bv[i] - av[i]) * tv[i]) for i in range(4)]
        want += [cast(av[i] + (bv[i] - av[i]) * tv[0]) for i in range(4)]
        want += [cast(av[i] + (bv[i] - av[i]) * c) for i in range(4)]
        want += [cast(av[0] + (bv[0] - av[0]) * tv[1]), cast(av[1] + (bv[1] - av[1]) * c), 0.0, 0.0]
    assert got == pytest.approx(want, abs=1e-3 if name == "mix_half" else 1e-6)


# ==============================================================================
# 7. alloca_select (nb_alloca_select.ll — Project Malum)
# ==============================================================================

ALLOCA_PTRS_REFUSED = (
    "instruction: a pointer loaded from memory (argument buffers) "
    "(block 0, instruction 17, opcode 15)"
)


@pytest.mark.parametrize(
    "name",
    [
        "alloca_select",
        "alloca_phi",
        pytest.param(
            "alloca_select_ptrs", marks=pytest.mark.xfail(strict=True, reason=ALLOCA_PTRS_REFUSED)
        ),
        "alloca_ptrs_late",
    ],
)
def test_alloca_select_v3d(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_alloca_select", "kernel", name, bc_dir)
    in1 = tmp_path / "in1.bin"
    in1.write_bytes(bytes(64))
    in2 = tmp_path / "in2.bin"
    in2.write_bytes(bytes(64))
    out_bin = tmp_path / "out.bin"
    extra = ["--buf", f"2:{in2}"] if "ptrs" in name else []
    res = _run(
        [str(harnesses["k_v3d"]), *extra, str(bc), name, "1", str(in1), str(out_bin)],
        software=False,
    )
    assert res.returncode == 0, _last_line(res)


@pytest.mark.parametrize(
    "name",
    [
        "alloca_select",
        "alloca_phi",
        pytest.param(
            "alloca_select_ptrs", marks=pytest.mark.xfail(strict=True, reason=ALLOCA_PTRS_REFUSED)
        ),
        "alloca_ptrs_late",
    ],
)
def test_alloca_select_softpipe(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, name: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_alloca_select", "kernel", name, bc_dir)
    threads = 16
    in1 = tmp_path / "in1.bin"
    in2 = tmp_path / "in2.bin"
    out_bin = tmp_path / "out.bin"
    if name in ("alloca_select", "alloca_phi"):
        in1.write_bytes(struct.pack("<I", 0).ljust(64, b"\0"))
        extra: list[str] = []
    else:
        in1.write_bytes(struct.pack(f"<{threads}I", *(100 + i for i in range(threads))))
        in2.write_bytes(struct.pack(f"<{threads}I", *(1000 + i for i in range(threads))))
        extra = ["--buf", f"2:{in2}"]
    res = _run(
        [str(harnesses["k_sp"]), *extra, str(bc), name, str(threads), str(in1), str(out_bin)],
        software=True,
    )
    assert res.returncode == 0, _last_line(res)
    got = struct.unpack("<80I", out_bin.read_bytes()[:320])
    if name == "alloca_select":
        want = []
        for t in range(threads):
            k = t & 3
            a, b = k, 100 + k
            if t & 1:
                b += 1000
            else:
                a += 1000
            want.append(a + 10000 * b)
        assert list(got[:threads]) == want
    elif name == "alloca_phi":
        want_lo, want_hi = [], []
        for t in range(threads):
            i, k = t % 3, t & 3
            a, b = i, 100 + k
            if t & 1:
                b = 500 + 1
                want_hi.append(t)
            else:
                a = 700 + 1
                want_hi.append(0)
            want_lo.append(a + 10000 * b)
        assert list(got[:threads]) == want_lo
        assert list(got[64 : 64 + threads]) == want_hi
    elif name == "alloca_select_ptrs":
        want = [(1000 + t) if (bool(t & 2) ^ bool(t & 1)) else (100 + t) for t in range(threads)]
        assert list(got[:threads]) == want
    elif name == "alloca_ptrs_late":
        want = []
        for t in range(threads):
            ev = (100 + t) if (t & 1) else 100
            v = ((1000 + t) if (t & 1) else 1000) if (t & 2) else ev
            want.append(ev + v)
        assert list(got[:threads]) == want


# ==============================================================================
# 8. ptr_int (nb_ptr_int.ll — Project Malum)
# ==============================================================================

PTR_INT_TG_NULL_REFUSED = (
    "instruction: a chosen pointer where a number belongs (block 0, instruction 6, opcode 6)"
)
PTR_INT_TG_ALIGN_REFUSED = (
    "instruction: a pointer where a number belongs (block 0, instruction 10, opcode 4)"
)


@pytest.mark.parametrize(
    "name",
    [
        pytest.param(
            "ptr_int_tg_null", marks=pytest.mark.xfail(strict=True, reason=PTR_INT_TG_NULL_REFUSED)
        ),
        pytest.param(
            "ptr_int_tg_align",
            marks=pytest.mark.xfail(strict=True, reason=PTR_INT_TG_ALIGN_REFUSED),
        ),
    ],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_ptr_int(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    backend: str,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_ptr_int", "kernel", name, bc_dir)
    a_vals = [float(i + 1) for i in range(16)]
    b_vals = [float(100 + i) for i in range(16)]
    a_bin = tmp_path / "a.bin"
    b_bin = tmp_path / "b.bin"
    a_bin.write_bytes(struct.pack("<16f", *a_vals))
    b_bin.write_bytes(struct.pack("<16f", *b_vals))
    out_bin = tmp_path / "out.bin"
    h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
    res = _run(
        [
            str(h),
            "--out-buf",
            "2",
            "--buf",
            f"1:{b_bin}",
            str(bc),
            name,
            "16",
            str(a_bin),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        got = struct.unpack("<16f", out_bin.read_bytes()[:64])
        if name == "ptr_int_tg_null":
            want = tuple(a_vals[t] if (t & 1) == 0 else b_vals[t] for t in range(16))
        else:
            want = tuple(a_vals[t] + b_vals[t] for t in range(16))
        assert got == want


# ==============================================================================
# 9. address_space (nb_address_space.ll — Pectin)
# ==============================================================================


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_address_space_kernel(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_address_space", "kernel", "space_kernel", bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(struct.pack("<I", 0x12345678))
    out_bin = tmp_path / "out.bin"
    h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
    res = _run(
        [
            str(h),
            "--out-buf",
            "0",
            "--buf",
            f"1:{in_bin}",
            str(bc),
            "space_kernel",
            "1",
            str(in_bin),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<I", out_bin.read_bytes()[:4]) == (0x12345678,)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_address_space_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_address_space", "fragment", "space_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    fb0 = tmp_path / "fb0.bin"
    fb1 = tmp_path / "fb1.bin"
    a, b = (1.0, 2.0, 3.0, 4.0), (0.5, 1.5, 2.5, 3.5)
    fb0.write_bytes(struct.pack("<4f", *a))
    fb1.write_bytes(struct.pack("<4f", *b))
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--fs-buf",
            f"0:{fb0}",
            "--fs-buf",
            f"1:{fb1}",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "space_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<4f", out_bin.read_bytes()) == tuple(
            x + y for x, y in zip(a, b, strict=True)
        )


# ==============================================================================
# 10. shuffle (nb_shuffle.ll — Project Malum)
# ==============================================================================


@pytest.mark.parametrize("name", ["shuffle_6", "shuffle_8"])
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_shuffle(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    backend: str,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_shuffle", "kernel", name, bc_dir)
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(struct.pack("<4f", 1.25, 2.5, 3.75, 4.5).ljust(64, b"\0"))
    out_bin = tmp_path / "out.bin"
    h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
    res = _run(
        [str(h), str(bc), name, "1", str(in_bin), str(out_bin)], software=(backend == "softpipe")
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<f", out_bin.read_bytes()[:4]) == (1.25,)


# ==============================================================================
# 11. clip (nb_clip.ll — Project Malum)
# ==============================================================================


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_clip_vertex_and_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "vertex", "clip_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "fragment", "clip_fragment", bc_dir)
    # mask=(1, 0) -> extract_bits(1, 0, 1) = 1 -> clip[0..5] = (x, 1-x, y, 1-y, z, 1-z).
    # Only the top-right quadrant (x >= 0, y >= 0, i.e. x in 4..7, y in 0..3) survives clipping.
    verts = tmp_path / "verts.bin"
    verts.write_bytes(b"".join(struct.pack("<4f2H", *p, 1, 0) for p in QUAD_POSITIONS))
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    clear_args = ["--no-clear"] if backend == "v3d" else ["--clear", "0,0,0,0"]
    res = _run(
        [
            str(h),
            *clear_args,
            str(vs_bc),
            "clip_vertex",
            str(fs_bc),
            "clip_fragment",
            str(VFMT_USHORT2),
            str(verts),
            "20",
            str(FMT_RGBA8_UNORM),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        grid = out_bin.read_bytes()
        for y in range(8):
            for x in range(8):
                px = tuple(grid[(y * 8 + x) * 4 : (y * 8 + x) * 4 + 4])
                want = (255, 0, 0, 255) if (x >= 4 and y < 4) else (0, 0, 0, 0)
                assert px == want, f"pixel ({x},{y})={px}, want {want}"


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_clip_packed_vertex(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "vertex", "packed_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "fragment", "clip_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(b"".join(struct.pack("<2f2H", x, y, 0, 1) for x, y, _, _ in QUAD_POSITIONS))
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--attr0-format",
            str(VFMT_FLOAT2),
            "--attr1-offset",
            "8",
            str(vs_bc),
            "packed_vertex",
            str(fs_bc),
            "clip_fragment",
            str(VFMT_USHORT2),
            str(verts),
            "12",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<4f", out_bin.read_bytes()) == (1.0, 0.0, 0.0, 1.0)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_clip_depth_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "fragment", "depth_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    depth_out = tmp_path / "depth.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            "--depth-format",
            str(FMT_DEPTH32_FLOAT),
            "--depth-out",
            str(depth_out),
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "depth_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA16_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<4f", out_bin.read_bytes()) == (0.0, 0.0, 0.0, 0.0)
        depth, _ = struct.unpack("<fI", depth_out.read_bytes())
        assert depth == pytest.approx(0.25)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_clip_facing_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_clip", "fragment", "facing_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "facing_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        # Default winding is CW; QUAD_POSITIONS strip at (4,4) is CCW -> back-facing (-1, 0, 0, 1).
        assert struct.unpack("<4f", out_bin.read_bytes()) == (-1.0, 0.0, 0.0, 1.0)


# ==============================================================================
# 12. indirect (nb_indirect.ll — Project Malum)
# ==============================================================================

INDIRECT_NO_BLOCKS = (
    "interface: an argument buffer (b) whose struct type Blocks the module does not "
    "declare, so its members' address spaces cannot be read"
)
INDIRECT_NO_SET = (
    "interface: an argument buffer (s) whose struct type Set the module does not "
    "declare, so its members' address spaces cannot be read"
)


@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_indirect_samples_fragment(
    harnesses: dict[str, Path], llvm_as_bin: str, bc_dir: Path, tmp_path: Path, backend: str
) -> None:
    vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
    fs_bc = _assemble_entry(llvm_as_bin, "nb_indirect", "fragment", "samples_fragment", bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    res = _run(
        [
            str(h),
            "--no-clear",
            str(vs_bc),
            "plain_vertex",
            str(fs_bc),
            "samples_fragment",
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        assert struct.unpack("<4f", out_bin.read_bytes()) == (1.0, 0.0, 0.0, 0.0)


@pytest.mark.parametrize(
    ("stage", "name"),
    [
        pytest.param(
            "vertex",
            "indirect_vertex",
            marks=pytest.mark.xfail(strict=True, reason=INDIRECT_NO_BLOCKS),
        ),
        pytest.param(
            "fragment",
            "indirect_fragment",
            marks=pytest.mark.xfail(strict=True, reason=INDIRECT_NO_BLOCKS),
        ),
        pytest.param(
            "vertex", "texture_vertex", marks=pytest.mark.xfail(strict=True, reason=INDIRECT_NO_SET)
        ),
        pytest.param(
            "fragment",
            "texture_fragment",
            marks=pytest.mark.xfail(strict=True, reason=INDIRECT_NO_SET),
        ),
        pytest.param(
            "fragment",
            "sampler_fragment",
            marks=pytest.mark.xfail(strict=True, reason=INDIRECT_NO_SET),
        ),
    ],
    ids=[
        "indirect_vertex",
        "indirect_fragment",
        "texture_vertex",
        "texture_fragment",
        "sampler_fragment",
    ],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_indirect_argbuf_functions(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    stage: str,
    name: str,
    backend: str,
) -> None:
    target_bc = _assemble_entry(llvm_as_bin, "nb_indirect", stage, name, bc_dir)
    verts = tmp_path / "verts.bin"
    verts.write_bytes(QUAD_VERTS)
    out_bin = tmp_path / "out.bin"
    h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
    if stage == "vertex":
        vs_bc, vs_name = target_bc, name
        fs_bc = _assemble_entry(
            llvm_as_bin, "nb_malum_targets", "fragment", "float_fragment", bc_dir
        )
        fs_name = "float_fragment"
    else:
        vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
        vs_name = "plain_vertex"
        fs_bc, fs_name = target_bc, name
    res = _run(
        [
            str(h),
            "--no-clear",
            str(vs_bc),
            vs_name,
            str(fs_bc),
            fs_name,
            str(VFMT_FLOAT4),
            str(verts),
            "32",
            str(FMT_RGBA32_FLOAT),
            str(out_bin),
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)


# ==============================================================================
# 13. texture_fence (nb_texture_fence.ll — Project Malum)
# ==============================================================================


@pytest.mark.parametrize("name", ["fence_twice", "fence_loop"])
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_texture_fence(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    name: str,
    backend: str,
) -> None:
    bc = _assemble_entry(llvm_as_bin, "nb_texture_fence", "kernel", name, bc_dir)
    initial = [(i + 1, i + 2, i + 3, i + 4) for i in range(16)]
    tex_in = tmp_path / "tex_in.bin"
    tex_in.write_bytes(b"".join(struct.pack("<4I", *px) for px in initial))
    tex_out = tmp_path / "tex_out.bin"
    in_bin = tmp_path / "in.bin"
    in_bin.write_bytes(bytes(64))
    out_bin = tmp_path / "out.bin"
    extra = ["--grid", "4,4,1", "--out-buf", "2", "--tex-usage", "3", "--tex-out", f"{tex_out}:256"]
    if name == "fence_loop":
        w_bin = tmp_path / "w.bin"
        w_bin.write_bytes(struct.pack("<4I", 3, 5, 7, 9))
        extra += ["--buf", f"1:{w_bin}"]
    h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
    res = _run(
        [
            str(h),
            *extra,
            str(bc),
            name,
            "1",
            str(in_bin),
            str(out_bin),
            str(tex_in),
            str(FMT_RGBA32_UINT),
            "4",
            "4",
            "rgba",
        ],
        software=(backend == "softpipe"),
    )
    assert res.returncode == 0, _last_line(res)
    if backend == "softpipe":
        got = list(struct.iter_unpack("<4I", tex_out.read_bytes()))
        if name == "fence_twice":
            want = [tuple(3 * c + 1 for c in px) for px in initial]
        else:
            factor = 3 * 5 * 7 * 9
            want = [tuple(c * factor for c in px) for px in initial]
        assert got == want


# ==============================================================================
# Expected refusals across all fixtures (negative cases from Malum and Pectin)
# ==============================================================================

EXPECTED_REFUSALS = [
    ("nb_address_space", "kernel", "space_none", "interface: a buffer in address space 0"),
    (
        "nb_alloca_select",
        "kernel",
        "alloca_select_tg",
        "instruction: constant expression 6 (block 0, instruction 8, opcode 8)",
    ),
    ("nb_alloca_select", "kernel", "alloca_phi_tg", "instruction: constant expression 6"),
    (
        "nb_ptr_int",
        "kernel",
        "ptr_int_device",
        "instruction: a pointer where a number belongs (block 0, instruction 3, opcode 4)",
    ),
    (
        "nb_ptr_int",
        "kernel",
        "ptr_int_unrelated",
        "instruction: cast 10 (block 0, instruction 1, opcode 6)",
    ),
    (
        "nb_shuffle",
        "kernel",
        "shuffle_32",
        "instruction: a vector of 32 elements, which NIR has no register for "
        "(block 0, instruction 1, opcode 11)",
    ),
    ("nb_argument_buffer", "fragment", "indexed_fragment", ARGBUF_NO_MATERIAL),
    ("nb_indirect", "fragment", "indirect_dynamic", INDIRECT_NO_BLOCKS),
    ("nb_indirect", "fragment", "indirect_value", INDIRECT_NO_BLOCKS),
]


@pytest.mark.parametrize(
    ("fixture", "stage", "name", "sentence"),
    EXPECTED_REFUSALS,
    ids=[f"{c[0]}:{c[2]}" for c in EXPECTED_REFUSALS],
)
@pytest.mark.parametrize("backend", ["v3d", "softpipe"])
def test_expected_refusals(
    harnesses: dict[str, Path],
    llvm_as_bin: str,
    bc_dir: Path,
    tmp_path: Path,
    fixture: str,
    stage: str,
    name: str,
    sentence: str,
    backend: str,
) -> None:
    """Negative cases from Malum and Pectin that must be cleanly refused (rc=1, no crash)."""
    bc = _assemble_entry(llvm_as_bin, fixture, stage, name, bc_dir)
    out_bin = tmp_path / "out.bin"
    if stage == "kernel":
        in_bin = tmp_path / "in.bin"
        in_bin.write_bytes(bytes(64))
        h = harnesses["k_v3d"] if backend == "v3d" else harnesses["k_sp"]
        res = _run(
            [str(h), str(bc), name, "1", str(in_bin), str(out_bin)],
            software=(backend == "softpipe"),
        )
    else:
        vs_bc = _assemble_entry(llvm_as_bin, "nb_malum_targets", "vertex", "plain_vertex", bc_dir)
        verts = tmp_path / "verts.bin"
        verts.write_bytes(QUAD_VERTS)
        h = harnesses["d_v3d"] if backend == "v3d" else harnesses["d_sp"]
        res = _run(
            [
                str(h),
                "--no-clear",
                str(vs_bc),
                "plain_vertex",
                str(bc),
                name,
                str(VFMT_FLOAT4),
                str(verts),
                "32",
                str(FMT_RGBA32_FLOAT),
                str(out_bin),
            ],
            software=(backend == "softpipe"),
        )
    assert res.returncode == 1, (
        f"expected clean refusal (rc=1), got rc={res.returncode}: {res.stderr}"
    )
    assert sentence in res.stderr, res.stderr
