"""libdtv-air and Mesa's v3d with a queue of jobs in the kernel, and without: nothing of a job
is touched before it ends, nothing is waited for twice, a failure is told once.

``tests/v3d_queue_host.c`` drives ``build/gpu/host-v3d/libdtv-air.dylib`` as the Metal plug-in does
(draws, dispatches, copies, reads and writes, fences waited for on other threads), over the fake
kernel of ``tools/gpu/dryrun``. ``DTV_FAKE_QUEUE`` gives that kernel the board's queue
(``dtvgpu_queue=1``): 1 ends each job a little later on another thread, 2 only when somebody waits
for it. The memory a job uses is out of the processor's reach until then, so a wait forgotten stops
the program, which names the BO.

Skipped when the library is not built (``bash scripts/build-mesa.sh --host-v3d``) or when the Metal
toolchain is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

SHADERS = """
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
                      texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return color * t.sample(s, in.uv);
}

fragment float4 pull(Corner in [[stage_in]], const device float4 *color [[buffer(0)]],
                     texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return color[uint(in.uv.x)] * t.sample(s, in.uv);
}
"""


@pytest.fixture(scope="module")
def program(tmp_path_factory: pytest.TempPathFactory) -> list[str]:
    """The harness and the modules of its shaders."""
    ak.require_v3d()
    ak.require_metal()
    out = tmp_path_factory.mktemp("v3d_queue")
    modules = ak.cut_bitcode(ak.compile_metal(SHADERS, out), out)
    # (its second header is beside the fake kernel, whose functions the library exports)
    shutil.copy(ak.ROOT / "tools/gpu/dryrun/fake_kernel.h", out)
    source = Path(shutil.copy(ak.ROOT / "tests/v3d_queue_host.c", out))
    binary = ak.build_harness(ak.V3D_DYLIB, out, source)
    names = ("add", "paint", "corner", "shade", "pull")
    return [str(binary), *(str(modules[name]) for name in names)]


def run(program: list[str], *args: str, queue: int, **env: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [*program, *args],
        env={**os.environ, **ak.ALWAYS_ENV, "DTV_FAKE_QUEUE": str(queue), **env},
        capture_output=True,
        text=True,
        check=False,
        timeout=300,
    )


@pytest.mark.parametrize("queue", [0, 1, 2])
def test_each_wait_is_made_once_where_it_is_needed(program: list[str], queue: int) -> None:
    done = run(program, "order", queue=queue)
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    match = re.search(r"^(\d+) checks, 0 failed$", done.stdout, re.MULTILINE)
    assert match and int(match.group(1)) == (19 if queue else 15), done.stdout


@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("seed", range(1, 9))
def test_any_order_of_draws_dispatches_copies_and_fences(
    program: list[str], queue: int, seed: int
) -> None:
    done = run(program, "random", str(seed), "400", queue=queue, DTV_FAKE_SEED=str(seed))
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    assert "1 failures told of 1" in done.stdout


def test_any_order_without_a_queue(program: list[str]) -> None:
    done = run(program, "random", "1", "400", queue=0)
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    assert "0 failures told of 0" in done.stdout


def test_each_dispatch_is_waited_for_again_when_asked(program: list[str]) -> None:
    """RWA_SYNC_DISPATCH=1, dtvmetal_syncdisp=1 in the boot arguments."""
    done = run(program, "order", queue=2, RWA_SYNC_DISPATCH="1")
    assert "FAIL: and nobody waits for any of them" in done.stdout, done.stdout + done.stderr


def test_a_texture_is_copied_by_the_processor_when_asked(program: list[str]) -> None:
    """RWA_NO_GPU_COPY=1, dtvmetal_gpucopy=0 in the boot arguments."""
    done = run(program, "order", queue=2, RWA_NO_GPU_COPY="1")
    assert "FAIL: a texture is copied by the GPU" in done.stdout, done.stdout + done.stderr
    assert "PASS: and read after the copy" in done.stdout


def test_a_kernel_compiled_for_two_group_sizes_is_compiled_twice(program: list[str]) -> None:
    """RWA_COMPUTE_VARIANTS (tools/gpu/air/air_metal.c) keeps the states of a kernel: forty
    dispatches that go from one threadgroup size to the other compile two."""
    done = run(program, "variants", queue=0, V3D_DEBUG="shaderdb")
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    compiled = [line for line in done.stderr.splitlines() if "MESA_SHADER_COMPUTE" in line]
    assert len(compiled) == 2, done.stderr[-4000:]
