"""Occlusion queries (rwa_query_* in libdtv-air and setVisibilityResultMode:offset: in the plug-in).

Checks two layers without a window or WindowServer connection:
1. ``libdtv-air.dylib`` (softpipe via ``tests/air_draw_host.c``): 16x16 full-screen triangle gives
   256 samples, half hidden by depth gives 128, nothing drawn gives 0, two draws in one query add
   up; plus a v3d dry-run smoke check.
2. ``DtvMetalDevice.m`` (via ``tests/metal_queue_host.m`` under ``sandbox-exec``): query sharing
   across neighbouring draws, splits on offset/mode/disabled, drawless places, accumulate,
   ordering before compute dispatches, refusals, buffer retain/release, older libraries, and
   WindowServer bypass.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

METAL_DIR = ak.ROOT / "tools" / "gpu" / "metal"
DRAW_HARNESS_SRC = ak.ROOT / "tests" / "air_draw_host.c"

FMT_RGBA8_UNORM = 70
FMT_DEPTH32_FLOAT = 252
VFMT_FLOAT4 = 31
PRIM_TRIANGLE = 3
COMPARE_LESS = 1

# Full-screen triangle covering all 16x16 = 256 pixels at z = 0.5 (pos: float4, pad: float4).
FULL_TRI = b"".join(
    struct.pack("<4f4f", *p, 0.0, 0.0, 0.0, 0.0)
    for p in ((-1.0, -1.0, 0.5, 1.0), (3.0, -1.0, 0.5, 1.0), (-1.0, 3.0, 0.5, 1.0))
)

# Left half of screen (8x16 = 128 pixels) at z = 0.25 as two triangles.
NEAR_HALF_QUAD = b"".join(
    struct.pack("<4f4f", *p, 0.0, 0.0, 0.0, 0.0)
    for p in (
        (-1.0, -1.0, 0.25, 1.0),
        (0.0, -1.0, 0.25, 1.0),
        (-1.0, 1.0, 0.25, 1.0),
        (0.0, -1.0, 0.25, 1.0),
        (0.0, 1.0, 0.25, 1.0),
        (-1.0, 1.0, 0.25, 1.0),
    )
)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float4 pos [[attribute(0)]];
    float4 pad [[attribute(1)]];
};

struct VertexOut {
    float4 pos [[position]];
};

vertex VertexOut vis_vs(VertexIn in [[stage_in]])
{
    return {in.pos};
}

fragment float4 vis_fs()
{
    return float4(1.0, 0.0, 0.0, 1.0);
}
"""

QUEUE_SHADERS = """
#include <metal_stdlib>
using namespace metal;

kernel void add(device uint *out [[buffer(0)]], const device uint *in [[buffer(1)]],
                constant uint4 &k [[buffer(2)]], uint i [[thread_position_in_grid]])
{
    out[i] = in[i] + k.x;
}

kernel void paint(texture2d<float, access::write> t [[texture(0)]],
                  uint2 at [[thread_position_in_grid]])
{
    t.write(float4(at.x, at.y, 0, 1), at);
}

kernel void look(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]],
                 uint2 at [[thread_position_in_grid]])
{
    out[at.x] = t.read(at);
}

struct Corner {
    float4 position [[position]];
    float2 uv;
};

vertex Corner corner(uint n [[vertex_id]])
{
    float2 uv = float2(n & 1, n >> 1);
    return {float4(uv * 2 - 1, 0, 1), uv};
}

fragment float4 shade(Corner in [[stage_in]], constant float4 &color [[buffer(0)]],
                      texture2d<float> t [[texture(0)]])
{
    return color * t.read(uint2(in.position.xy));
}

struct Holder {
    texture2d<float> t [[id(0)]];
};

kernel void look_held(constant Holder &holder [[buffer(0)]], device float4 *out [[buffer(1)]],
                      uint2 at [[thread_position_in_grid]])
{
    out[at.x] = holder.t.read(at);
}
"""

SANDBOX = (
    "(version 1)(allow default)"
    '(deny file-write* (literal "/dev/console"))'
    "(deny mach-lookup"
    ' (global-name-regex #"[Ww]indow[Ss]erver")'
    ' (global-name-regex #"CARenderServer")'
    ' (global-name-regex #"CoreDisplay"))'
)


def _clean_env(*, software: bool) -> dict[str, str]:
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    env.update(ak.ALWAYS_ENV)
    if software:
        env["RWA_SOFTWARE"] = "1"
    return env


@pytest.fixture(scope="module")
def air_draw_sp(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, dict[str, Path]]:
    ak.require_metal()
    dylib = ak.patched_library(tmp_path_factory, "air_metal.c")
    out = tmp_path_factory.mktemp("vis_sp")
    modules = ak.cut_bitcode(ak.compile_metal(SHADERS, out, name="vis"), out)
    harness = ak.build_harness(dylib, out, DRAW_HARNESS_SRC)
    return harness, modules


@pytest.fixture(scope="module")
def air_draw_v3d(tmp_path_factory: pytest.TempPathFactory) -> tuple[Path, dict[str, Path]]:
    ak.require_metal()
    dylib = ak.patched_library(tmp_path_factory, "air_metal.c", tree_name="mesa-host-v3d")
    out = tmp_path_factory.mktemp("vis_v3d")
    modules = ak.cut_bitcode(ak.compile_metal(SHADERS, out, name="vis"), out)
    harness = ak.build_harness(dylib, out, DRAW_HARNESS_SRC)
    return harness, modules


def _run_query_draw(
    harness: Path,
    modules: dict[str, Path],
    tmp_path: Path,
    extra: list[str],
    *,
    software: bool,
) -> int:
    verts = tmp_path / "full.bin"
    verts.write_bytes(FULL_TRI)
    out_bin = tmp_path / "out.bin"
    cmd = [
        str(harness),
        "--size",
        "16",
        "--primitive",
        str(PRIM_TRIANGLE),
        "--vertex-count",
        "3",
        "--query",
        *extra,
        str(modules["vis_vs"]),
        "vis_vs",
        str(modules["vis_fs"]),
        "vis_fs",
        str(VFMT_FLOAT4),
        str(verts),
        "32",
        str(FMT_RGBA8_UNORM),
        str(out_bin),
    ]
    res = subprocess.run(
        cmd,
        env=_clean_env(software=software),
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    m = re.search(r"^samples (\d+)$", res.stdout, re.MULTILINE)
    assert m is not None, res.stdout + res.stderr
    return int(m.group(1))


def test_softpipe_fullscreen_triangle_counts_256(
    air_draw_sp: tuple[Path, dict[str, Path]], tmp_path: Path
) -> None:
    harness, modules = air_draw_sp
    assert _run_query_draw(harness, modules, tmp_path, [], software=True) == 256


def test_softpipe_half_hidden_by_depth_counts_128(
    air_draw_sp: tuple[Path, dict[str, Path]], tmp_path: Path
) -> None:
    harness, modules = air_draw_sp
    pre = tmp_path / "near_half.bin"
    pre.write_bytes(NEAR_HALF_QUAD)
    got = _run_query_draw(
        harness,
        modules,
        tmp_path,
        [
            "--depth-format",
            str(FMT_DEPTH32_FLOAT),
            "--depth-compare",
            str(COMPARE_LESS),
            "--pre-draw",
            str(pre),
        ],
        software=True,
    )
    assert got == 128


def test_softpipe_nothing_drawn_counts_0(
    air_draw_sp: tuple[Path, dict[str, Path]], tmp_path: Path
) -> None:
    harness, modules = air_draw_sp
    assert _run_query_draw(harness, modules, tmp_path, ["--draws", "0"], software=True) == 0


def test_softpipe_two_draws_in_one_query_add_up(
    air_draw_sp: tuple[Path, dict[str, Path]], tmp_path: Path
) -> None:
    harness, modules = air_draw_sp
    assert _run_query_draw(harness, modules, tmp_path, ["--draws", "2"], software=True) == 512


def test_v3d_dryrun_occlusion_query(
    air_draw_v3d: tuple[Path, dict[str, Path]], tmp_path: Path
) -> None:
    """V3D fake-kernel dryrun accepts PIPE_QUERY_OCCLUSION_COUNTER across two draws."""
    harness, modules = air_draw_v3d
    got = _run_query_draw(
        harness, modules, tmp_path, ["--no-clear", "--draws", "2"], software=False
    )
    assert got == 0


def test_v3d_one_sample_is_not_the_four_sample_mode(
    air_draw_v3d: tuple[Path, dict[str, Path]], tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A pass of one sample a pixel has tiles of 64x64, not the 32x32 of four samples (the counter
    of a query gave four times the pixels on the board, m27-hw-275)."""
    harness, modules = air_draw_v3d
    real, said = subprocess.run, []

    def run(cmd: list[str], **options: object) -> subprocess.CompletedProcess[str]:
        options["env"] = {**options["env"], "V3D_DEBUG": "cl"}  # type: ignore[dict-item]
        done = real(cmd, **options)  # type: ignore[call-overload]
        said.append(done.stdout + done.stderr)
        return done

    monkeypatch.setattr(subprocess, "run", run)
    _run_query_draw(harness, modules, tmp_path, [], software=False)
    assert re.findall(r"Multisample Mode \(4x\): (\d)", said[0]) == ["0"]
    assert set(re.findall(r"Log2 Tile (?:Width|Height): (\d)", said[0])) == {"3"}


def _command(*args: object) -> str:
    done = subprocess.run(
        [str(a) for a in args], capture_output=True, text=True, errors="replace", check=False
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return done.stdout.strip()


@pytest.fixture(scope="module")
def driver_harness(tmp_path_factory: pytest.TempPathFactory) -> list[str]:
    if (
        platform.system() != "Darwin"
        or platform.machine() != "arm64"
        or shutil.which("sandbox-exec") is None
    ):
        pytest.skip("Metal of an arm64 Mac, and sandbox-exec")
    ak.require_v3d()
    ak.require_metal()
    out = tmp_path_factory.mktemp("vis_driver")
    metal = ["xcrun", "--sdk", "macosx", "metal"]
    (out / "shaders.metal").write_text(QUEUE_SHADERS)
    _command(*metal, out / "shaders.metal", "-o", out / "shaders.metallib")
    for name in ak.PLUGIN_SHADERS:
        air = out / f"{name}.air"
        _command(*metal, "-std=metal3.0", "-c", METAL_DIR / f"{name}.metal", "-o", air)
        data = air.read_bytes()
        (out / f"{name}_air.h").write_text(
            f"static const unsigned char {name}_air[] = {{{', '.join(map(str, data))}}};\n"
            f"static const unsigned int {name}_air_len = {len(data)}u;\n"
        )
    frameworks = ("CoreFoundation", "Foundation", "IOKit", "IOSurface", "Metal")
    _command(
        *("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc", "-O1", "-g"),
        '-DDTV_AIR_LIBRARY=getenv("TEST_AIR_LIBRARY")',
        *("-Wall", "-Wextra", "-Werror", "-I", METAL_DIR, "-I", out),
        *("-I", ak.ROOT / "tools" / "gpu" / "dryrun", "-lobjc"),
        *(word for name in frameworks for word in ("-framework", name)),
        ak.ROOT / "tests" / "metal_queue_host.m",
        *(METAL_DIR / f"{name}.m" for name in ("drawable", "stitchable", "glcoreir", "gldrawable")),
        METAL_DIR / "ycbcr_target.m",
        METAL_DIR / "DtvMetalReflection.m",
        *("-o", out / "metal_queue_host"),
    )
    return [str(out / "metal_queue_host"), str(out / "shaders.metallib")]


def _run_driver(
    driver_harness: list[str], mode: str, *, boot: str = "dtvmetal_async=0", **env: str
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, *driver_harness, mode],
        env={
            **os.environ,
            **ak.ALWAYS_ENV,
            "MESA_LOG_FILE": "/dev/null",
            "TEST_AIR_LIBRARY": str(ak.V3D_DYLIB),
            "TEST_BOOT_ARGS": boot,
            "DTV_FAKE_QUEUE": "1",
            "TEST_STUB_QUERY": "1",
            **env,
        },
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=120,
    )


def _assert_checks(done: subprocess.CompletedProcess[str], count: int) -> None:
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    match = re.search(r"^(\d+) checks, 0 failed$", done.stdout, re.MULTILINE)
    assert match and int(match.group(1)) == count, done.stdout


@pytest.mark.parametrize(
    "boot",
    ["dtvmetal_async=0", "dtvmetal_async=2", "dtvmetal_async=3 dtvmetal_fence=1"],
)
def test_driver_visibility_logic(driver_harness: list[str], boot: str) -> None:
    """Sharing, splits, drawless places, accumulate, ordering, refusals, release, failures."""
    done = _run_driver(driver_harness, "visible", boot=boot)
    _assert_checks(done, 13)
    assert "not a multiple of 8" in done.stderr, done.stderr
    assert "outside visibilityResultBuffer" in done.stderr, done.stderr
    assert "no visibilityResultBuffer" in done.stderr, done.stderr


def test_driver_visibility_older_library(driver_harness: list[str]) -> None:
    """When libdtv-air lacks rwa_query_*, setVisibilityResultMode:offset: is ignored."""
    done = _run_driver(
        driver_harness,
        "visible_old",
        TEST_WITHOUT="rwa_query_begin rwa_query_end rwa_query_result",
    )
    _assert_checks(done, 2)


def test_driver_visibility_windowserver_ignored(driver_harness: list[str]) -> None:
    """WindowServer never runs occlusion queries."""
    done = _run_driver(driver_harness, "visible_ws")
    _assert_checks(done, 2)
