"""A config variant made once is found again by a later process (the disk cache).

Tests the variant disk cache in tools/gpu/air/air_metal.c: a fragment stage with a
run-time `config_buffer` keeps its NIR, and each draw's configuration makes a VARIANT
whose loads are folded to the bound bytes and whose passes run until nothing changes.
When the screen has a disk cache (RWA_SHADER_CACHE=1), the finished variant's NIR is
stored in it under a key of the kept stage's identity and the configuration's bytes, and
a later process DESERIALIZES it instead of re-running the fold and the passes
("restored from the disk cache" in Mesa's log); the v3d backend then hits its own disk
cache for the compiled result, as it does for a variant made fresh.

The workload is build/gpu/host-v3d/v3d-dryrun on a CoreAnimation-like shader compiled
here (a loop over a count and a switch over an opcode read from `config_buffer`, enough
cases to pass RWA_CONFIG_MIN_INSTRUCTIONS), drawn 8 times with --vary-config, which
writes a different configuration into the fragment stage's buffer 0 before each draw, so
each draw makes a different variant.  Two separate processes share one
RWA_SHADER_CACHE_DIR: the second must restore all 8 variants, make none, miss nothing,
and tell the GPU exactly what the first told it (V3D_DEBUG=cl compared line for line).
With the cache off, both processes make all 8, as before.

Skipped when v3d-dryrun is not built (bash scripts/build-mesa.sh --host-v3d) or the Metal
toolchain is absent.  Never commit, copy or print an Apple shader.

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
DRYRUN_HINT = "v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d"

DRAWS = 8

# A fragment function in the shape of CoreAnimation's generic shader: a
# `constant Config &config_buffer [[buffer(0)]]` with uchar fields, a loop over a
# count read from it, a switch over an opcode in the loop.  The switch has 192 cases,
# each doing enough work that the translated NIR passes 4,000 instructions
# (RWA_CONFIG_MIN_INSTRUCTIONS in air_metal.c), so the stage is kept and variants are
# made.  The count is masked (& 3) so the per-draw pattern --vary-config writes gives
# small variants; the opcode is read whole, so every case stays reachable in the
# generic NIR and each draw's configuration folds to a different variant.
#
# --vary-config writes byte k = (i*31 + k*7 + 13) & 0xff before draw i, so image_count
# (byte 0) reads (i*31+13)&0xff, opcode (byte 1) reads (i*31+20)&0xff, gain (byte 2)
# reads (i*31+27)&0xff: eight distinct configurations, eight distinct variants.

SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar image_count;
    uchar opcode;
    uchar gain;
    uchar flags[13];
};

#define CASE(n)                                                            \\
    case n: {                                                              \\
        float4 a = tex0.sample(samp, uv + float2((n) * 0.01, 0.0));        \\
        float4 b = tex1.sample(samp, uv + float2(0.0, (n) * 0.01));        \\
        float4 c = tex0.sample(samp, uv + float2(0.5, (n) * 0.02));        \\
        float4 d = tex1.sample(samp, uv * (1.0 + (n) * 0.01));             \\
        acc += a * (n + 1) + b * (n + 2);                                  \\
        acc += c * (n + 3) + d * (n + 4);                                  \\
        acc = acc * 1.01 + float4(0.001 * (n), 0.002 * (n), 0.003 * (n), 0.004 * (n)); \\
        acc += tex0.sample(samp, uv + float2((n) * 0.03, 0.5)) * (n + 5);  \\
        acc += tex1.sample(samp, uv + float2(0.5, (n) * 0.03)) * (n + 6);  \\
        break;                                                             \\
    }

#define CASE4(n)  CASE(n) CASE(n + 1) CASE(n + 2) CASE(n + 3)
#define CASE16(n) CASE4(n) CASE4(n + 4) CASE4(n + 8) CASE4(n + 12)
#define CASE64(n) CASE16(n) CASE16(n + 16) CASE16(n + 32) CASE16(n + 48)

struct Corner {
    float4 position [[position]];
    float2 uv;
};

vertex Corner fullscreen(uint vid [[vertex_id]])
{
    float2 c = float2((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0);
    return {float4(c, 0.0, 1.0), c * 0.5 + 0.5};
}

fragment float4 generic_config(
    constant Config &config_buffer [[buffer(0)]],
    texture2d<float> tex0 [[texture(0)]],
    texture2d<float> tex1 [[texture(1)]],
    sampler samp [[sampler(0)]],
    float2 uv [[stage_in]])
{
    float4 acc = float4(0.0);
    for (uint i = 0; i < (config_buffer.image_count & 3); i++) {
        switch (config_buffer.opcode) {
        CASE64(0)
        CASE64(64)
        CASE64(128)
        default:
            acc += float4(config_buffer.flags[3] * 0.001);
            break;
        }
    }
    return acc * (1.0 + (config_buffer.gain & 7) * 0.01);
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
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not _have_metal_toolchain():
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    out = tmp_path_factory.mktemp("variant_cache")
    return _compile(SHADER, out, "generic")


def _run(
    library: Path, cache_dir: Path | None, *args: str, debug: str | None = None
) -> subprocess.CompletedProcess[str]:
    """One v3d-dryrun process. cache_dir None leaves the disk cache off."""
    env = {
        k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_", "NIR_"))
    }
    env["NIR_DEBUG"] = "novalidate"
    if cache_dir is not None:
        env["RWA_SHADER_CACHE"] = "1"
        env["RWA_VARIANT_CACHE"] = "1"
        env["RWA_SHADER_CACHE_DIR"] = str(cache_dir)
    if debug:
        env["V3D_DEBUG"] = debug
    return subprocess.run(
        [
            str(DRYRUN),
            str(library),
            "fullscreen",
            "generic_config",
            "--draws",
            str(DRAWS),
            "--vary-config",
            *args,
        ],
        env=env,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=300,
        check=False,
    )


MADE = re.compile(r"config variant \d+: [\d.]+ ms, \d+ NIR instructions before, \d+ after")
RESTORED = re.compile(r"config variant \d+: restored from the disk cache in [\d.]+ ms")
CACHE = re.compile(r"cache (\d+) hits (\d+) misses")


def _counts(done: subprocess.CompletedProcess[str]) -> tuple[int, int, int, int]:
    """(variants made, variants restored, cache hits, cache misses) of one process."""
    made = len(MADE.findall(done.stderr))
    restored = len(RESTORED.findall(done.stderr))
    m = CACHE.search(done.stdout)
    assert m, done.stdout[-2000:] + done.stderr[-2000:]
    return made, restored, int(m.group(1)), int(m.group(2))


def _command_lists(done: subprocess.CompletedProcess[str]) -> list[str]:
    """What the GPU was told (V3D_DEBUG=cl), without the variant log lines, whose
    millisecond numbers differ from run to run."""
    return [ln for ln in done.stderr.splitlines() if "config variant" not in ln]


@pytest.mark.skipif(not DRYRUN.is_file(), reason=DRYRUN_HINT)
class TestVariantDiskCache:
    def test_a_later_process_restores_the_variants(self, library: Path, tmp_path: Path) -> None:
        cache = tmp_path / "cache"
        cache.mkdir()

        first = _run(library, cache, debug="cl")
        assert first.returncode == 0, first.stderr[-4000:]
        made1, restored1, hits1, misses1 = _counts(first)
        assert (made1, restored1) == (DRAWS, 0), first.stderr[-4000:]
        assert hits1 == 0 and misses1 > 0, first.stdout

        second = _run(library, cache, debug="cl")
        assert second.returncode == 0, second.stderr[-4000:]
        made2, restored2, hits2, misses2 = _counts(second)
        # Every variant comes from the disk cache, none is made again, and nothing
        # misses -- neither the variant NIRs nor the backend's own compiled shaders
        # (a deserialized NIR that hashed differently would miss there and recompile).
        assert (made2, restored2) == (0, DRAWS), second.stderr[-4000:]
        assert misses2 == 0, second.stdout + second.stderr[-4000:]
        assert hits2 >= DRAWS, second.stdout

        # The same draw reaches the GPU either way: the command lists are identical.
        assert _command_lists(first) == _command_lists(second)

    def test_no_cache_no_change(self, library: Path, tmp_path: Path) -> None:
        """With the disk cache off, two processes make all their variants, as before."""
        for _ in range(2):
            done = _run(library, None)
            assert done.returncode == 0, done.stderr[-4000:]
            made, restored, hits, misses = _counts(done)
            assert (made, restored) == (DRAWS, 0), done.stderr[-4000:]
            assert (hits, misses) == (0, 0), done.stdout
