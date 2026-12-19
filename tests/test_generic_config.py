"""Per-configuration variant compilation of a fragment stage with a run-time config_buffer.

Tests the feature in tools/gpu/air/air_metal.c: a fragment stage whose `constant Config
&config_buffer [[buffer(0)]]` is read at run time is kept at pipeline creation and a
VARIANT of it -- the loads from config_buffer replaced by the bytes bound at the draw,
every branch and loop folded away -- is compiled at each draw, instead of compiling the
whole generic shader.  Off with RWA_INLINE_CONFIG=0.

Runs the two host builds, each skipped with a hint when its program is absent:

- build/gpu/host-v3d/v3d-dryrun (Mesa's v3d with no GPU; tools/gpu/dryrun/README.md):
  V3D_DEBUG=shaderdb shows the fragment shader far smaller than with RWA_INLINE_CONFIG=0.
- build/gpu/host/air_metal_test (softpipe, which really draws; --draw FILE.metallib
  FUNCTION prints pixels): the pixels are the same with RWA_INLINE_CONFIG=0 and with the
  default, for the bytes the program binds.

Test shaders are small Metal sources compiled in tmp_path with `xcrun --sdk macosx
metal`, as tests/test_v3d_dryrun.py does.  Never commit, copy or print an Apple shader.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
DRYRUN = ROOT / "build" / "gpu" / "host-v3d" / "v3d-dryrun"
HOST_TEST = ROOT / "build" / "gpu" / "host" / "air_metal_test"
DRYRUN_HINT = "v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d"
HOST_HINT = "air_metal_test not built; run: bash scripts/build-mesa.sh --host"

# ---------------------------------------------------------------------------
# The test shaders.  Each is a small Metal source of ours, compiled in tmp_path.
# ---------------------------------------------------------------------------

# A fragment function in the shape of CoreAnimation's generic shader: a
# `constant Config &config_buffer [[buffer(0)]]` with uchar fields, a loop over a
# count read from it, a switch over an opcode in the loop, textures chosen by it.
# The switch has 128 cases (the CASE macros), each doing enough work that the
# translated NIR passes 4,000 instructions (RWA_CONFIG_MIN_INSTRUCTIONS in
# air_metal.c).  All of that work is inside the config-driven loop and switch,
# so the variant -- which folds in the configuration's bytes -- is far smaller
# than the generic shader: on the dry run, which binds zeros, the loop runs zero
# times and the whole switch folds away.
#
# air_metal_test --draw binds every fragment buffer at 48 bytes of
# pattern_byte(k) = (k * 7 + 13) & 0xff, so config_buffer.image_count (byte 0)
# reads 13 and config_buffer.opcode (byte 1) reads 20.  v3d-dryrun binds zeros.
# The test compares what each program binds; it does not change the programs.

BIG_SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar image_count;
    uchar opcode;
    uchar gain;
    uchar flags[13];
};

#define CASE(n)                                                            \
    case n: {                                                              \
        float4 a = tex0.sample(samp, uv + float2((n) * 0.01, 0.0));        \
        float4 b = tex1.sample(samp, uv + float2(0.0, (n) * 0.01));        \
        float4 c = tex0.sample(samp, uv + float2(0.5, (n) * 0.02));        \
        float4 d = tex1.sample(samp, uv * (1.0 + (n) * 0.01));             \
        acc += a * (n + 1) + b * (n + 2);                                  \
        acc += c * (n + 3) + d * (n + 4);                                  \
        acc = acc * 1.01 + float4(0.001 * (n), 0.002 * (n), 0.003 * (n), 0.004 * (n)); \
        acc += tex0.sample(samp, uv + float2((n) * 0.03, 0.5)) * (n + 5);  \
        acc += tex1.sample(samp, uv + float2(0.5, (n) * 0.03)) * (n + 6);  \
        break;                                                             \
    }

#define CASE4(n)  CASE(n) CASE(n + 1) CASE(n + 2) CASE(n + 3)
#define CASE16(n) CASE4(n) CASE4(n + 4) CASE4(n + 8) CASE4(n + 12)
#define CASE64(n) CASE16(n) CASE16(n + 16) CASE16(n + 32) CASE16(n + 48)

fragment float4 generic_config(
    constant Config &config_buffer [[buffer(0)]],
    texture2d<float> tex0 [[texture(0)]],
    texture2d<float> tex1 [[texture(1)]],
    sampler samp [[sampler(0)]],
    float2 uv [[stage_in]])
{
    float4 acc = float4(0.0);
    // The configuration-driven part: a loop over a count read from config_buffer,
    // a switch over an opcode in the loop, textures chosen by it.  All of the
    // shader's work is in here, so the variant folds all of it away.
    for (uint i = 0; i < config_buffer.image_count; i++) {
        switch (config_buffer.opcode) {
        CASE64(0)
        CASE64(64)
        CASE64(128)
        default:
            acc += float4(config_buffer.flags[3] * 0.001);
            break;
        }
    }
    return acc;
}
"""

# A small shader with a config_buffer: few enough NIR instructions that no variant
# is made (RWA_CONFIG_MIN_INSTRUCTIONS), and it is compiled once, whole, as before.
SMALL_SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar gain;
    uchar flags[7];
};

fragment float4 small_config(
    constant Config &config_buffer [[buffer(0)]],
    texture2d<float> tex0 [[texture(0)]],
    sampler samp [[sampler(0)]],
    float2 uv [[stage_in]])
{
    float4 c = tex0.sample(samp, uv);
    return c * (1.0 + config_buffer.gain * 0.01);
}
"""

# A shader whose config_buffer load is at an offset that is NOT constant: the
# byte read depends on the loop variable.  No variant can be made (the offset
# cannot be folded to an immediate), and the draw still works, as today.  Kept
# small: a large switch of texture samples crashes softpipe's TGSI path whether
# or not the variant feature is on, and that is not what this tests.
NONCONST_SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar image_count;
    uchar values[15];
};

fragment float4 nonconst_config(
    constant Config &config_buffer [[buffer(0)]],
    texture2d<float> tex0 [[texture(0)]],
    sampler samp [[sampler(0)]],
    float2 uv [[stage_in]])
{
    float4 acc = float4(0.0);
    for (uint i = 0; i < config_buffer.image_count; i++) {
        // The offset of this load is i, which is not constant.
        acc += float4(config_buffer.values[i & 15] * 0.01);
        acc += tex0.sample(samp, uv + float2(i * 0.01, 0.0));
    }
    return acc;
}
"""

# A trivial vertex stage: the dryrun requires a named vertex function.
VERTEX_SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Corner {
    float4 position [[position]];
    float2 uv;
};

vertex Corner fullscreen(uint vid [[vertex_id]])
{
    float2 c = float2((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0);
    return {float4(c, 0.0, 1.0), c * 0.5 + 0.5};
}
"""


def _have_metal_toolchain() -> bool:
    if shutil.which("xcrun") is None:
        return False
    probe = subprocess.run(
        ["xcrun", "--sdk", "macosx", "metal", "--version"],
        capture_output=True,
        check=False,
    )
    return probe.returncode == 0


def _compile(source: str, out_dir: Path, name: str) -> Path:
    """Compile one Metal source (vertex + fragment) to a .metallib in out_dir."""
    src = out_dir / f"{name}.metal"
    src.write_text(source)
    for command in (
        ["metal", "-c", f"{name}.metal", "-o", f"{name}.air"],
        ["metallib", f"{name}.air", "-o", f"{name}.metallib"],
    ):
        done = subprocess.run(
            ["xcrun", "--sdk", "macosx", *command],
            cwd=out_dir,
            capture_output=True,
            text=True,
            check=False,
        )
        assert done.returncode == 0, done.stderr
    return out_dir / f"{name}.metallib"


@pytest.fixture(scope="module")
def big_library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not _have_metal_toolchain():
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    out = tmp_path_factory.mktemp("generic_config")
    return _compile(VERTEX_SHADER + BIG_SHADER, out, "big")


@pytest.fixture(scope="module")
def small_library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not _have_metal_toolchain():
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    out = tmp_path_factory.mktemp("small_config")
    return _compile(VERTEX_SHADER + SMALL_SHADER, out, "small")


@pytest.fixture(scope="module")
def nonconst_library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not _have_metal_toolchain():
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    out = tmp_path_factory.mktemp("nonconst_config")
    return _compile(VERTEX_SHADER + NONCONST_SHADER, out, "nonconst")


# ---------------------------------------------------------------------------
# The dry run (v3d with no GPU): V3D_DEBUG=shaderdb prints one line per shader.
# ---------------------------------------------------------------------------


def _dryrun(library: Path, *args: str, inline: bool = True) -> subprocess.CompletedProcess[str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}
    env.update(V3D_DEBUG="shaderdb", NIR_DEBUG="novalidate")
    if not inline:
        env["RWA_INLINE_CONFIG"] = "0"
    return subprocess.run(
        [str(DRYRUN), str(library), *args],
        env=env,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=300,
        check=False,
    )


def _shaderdb_inst(log: str, stage: str) -> int:
    """The instruction count of the `stage` shader from V3D_DEBUG=shaderdb's line.

    `stage` is Mesa's stage name as the line prints it: MESA_SHADER_FRAGMENT,
    MESA_SHADER_VERTEX, MESA_SHADER_VERTEX_BIN."""
    m = re.search(rf"{stage} shader: (\d+) inst,", log)
    assert m, log[-4000:]
    return int(m.group(1))


@pytest.mark.skipif(not DRYRUN.is_file(), reason=DRYRUN_HINT)
class TestDryrun:
    def test_variant_is_far_smaller_than_the_generic_shader(self, big_library: Path) -> None:
        """With the default (variants on), the fragment shader the V3D is given is far
        smaller than with RWA_INLINE_CONFIG=0 (the whole generic shader compiled)."""
        generic = _dryrun(big_library, "fullscreen", "generic_config", inline=False)
        assert generic.returncode == 0, generic.stderr[-4000:]
        variant = _dryrun(big_library, "fullscreen", "generic_config", inline=True)
        assert variant.returncode == 0, variant.stderr[-4000:]
        generic_inst = _shaderdb_inst(generic.stderr, "MESA_SHADER_FRAGMENT")
        variant_inst = _shaderdb_inst(variant.stderr, "MESA_SHADER_FRAGMENT")
        assert variant_inst < generic_inst // 4, (
            f"variant {variant_inst} inst, generic {generic_inst} inst: "
            "the variant is not far smaller"
        )

    def test_a_small_shader_is_compiled_whole_as_before(self, small_library: Path) -> None:
        """A shader under RWA_CONFIG_MIN_INSTRUCTIONS keeps no NIR and makes no
        variant: no variant line in Mesa's log, and the same shader either way."""
        done = _dryrun(small_library, "fullscreen", "small_config", inline=True)
        assert done.returncode == 0, done.stderr[-4000:]
        assert "config variant" not in done.stderr, done.stderr[-4000:]
        off = _dryrun(small_library, "fullscreen", "small_config", inline=False)
        assert off.returncode == 0, off.stderr[-4000:]
        assert _shaderdb_inst(done.stderr, "MESA_SHADER_FRAGMENT") == _shaderdb_inst(
            off.stderr, "MESA_SHADER_FRAGMENT"
        )

    def test_a_nonconstant_offset_makes_no_variant_and_still_draws(
        self, nonconst_library: Path
    ) -> None:
        """A load at an offset that is not constant: no variant, and the draw still
        reaches the kernel."""
        done = _dryrun(nonconst_library, "fullscreen", "nonconst_config", inline=True)
        assert done.returncode == 0, done.stderr[-4000:]
        assert "config variant" not in done.stderr, done.stderr[-4000:]


# ---------------------------------------------------------------------------
# The host softpipe build: air_metal_test --draw prints the pixels.
# ---------------------------------------------------------------------------


def _host_draw(
    library: Path, function: str, *, inline: bool = True
) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["RWA_SOFTWARE"] = "1"
    if not inline:
        env["RWA_INLINE_CONFIG"] = "0"
    else:
        env.pop("RWA_INLINE_CONFIG", None)
    return subprocess.run(
        [str(HOST_TEST), "--draw", str(library), function, "125"],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )


def _pixels(out: str) -> list[str]:
    """The pixel lines air_metal_test --draw prints, in order."""
    return [ln for ln in out.splitlines() if "came back as" in ln or re.match(r"^\s+[\d.eE+-]", ln)]


@pytest.mark.skipif(not HOST_TEST.is_file(), reason=HOST_HINT)
class TestSoftpipe:
    def test_pixels_are_the_same_with_and_without_variants(self, big_library: Path) -> None:
        """The pixels are the same with RWA_INLINE_CONFIG=0 and with the default, for
        the bytes air_metal_test --draw binds (48 bytes of (k*7+13)&0xff per buffer)."""
        generic = _host_draw(big_library, "generic_config", inline=False)
        assert generic.returncode == 0, (generic.stdout + generic.stderr)[-4000:]
        variant = _host_draw(big_library, "generic_config", inline=True)
        assert variant.returncode == 0, (variant.stdout + variant.stderr)[-4000:]
        assert _pixels(generic.stdout) == _pixels(variant.stdout), (
            f"generic:\n{generic.stdout[-2000:]}\nvariant:\n{variant.stdout[-2000:]}"
        )

    def test_a_small_shader_draws_the_same_either_way(self, small_library: Path) -> None:
        generic = _host_draw(small_library, "small_config", inline=False)
        assert generic.returncode == 0, (generic.stdout + generic.stderr)[-4000:]
        variant = _host_draw(small_library, "small_config", inline=True)
        assert variant.returncode == 0, (variant.stdout + variant.stderr)[-4000:]
        assert _pixels(generic.stdout) == _pixels(variant.stdout)

    def test_a_nonconstant_offset_still_draws(self, nonconst_library: Path) -> None:
        """No variant is made (the load's offset is not constant), and the draw works."""
        done = _host_draw(nonconst_library, "nonconst_config", inline=True)
        assert done.returncode == 0, (done.stdout + done.stderr)[-4000:]
        assert "came back as" in done.stdout, done.stdout[-2000:]
