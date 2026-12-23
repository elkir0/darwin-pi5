"""What Mesa's v3d driver says that a job writes in an IOSurface (``mesa-patches``, "the kernel is
told what a job writes in a surface"), and the part of a texture that libdtv-air copies to one.

``tests/v3d_damage_host.c`` draws with ``build/gpu/host-v3d/libdtv-air.dylib`` over the fake kernel
of ``tools/gpu/dryrun``: small draws, whole ones, clears, a kernel that writes, copies out, in a set
order and at random, and compares what the kernel is told with what was drawn. That kernel asks
with ``DTV_FAKE_DAMAGE=1`` (``dtvfbdamage`` on the board); without it a job that says anything is
refused, as by a kernel that has never heard of it.

Skipped when the library is not built (``bash scripts/build-mesa.sh --host-v3d``), when it is older
than the patch, or when the Metal toolchain is absent.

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

kernel void paint(texture2d<float, access::write> t [[texture(0)]],
                  uint2 at [[thread_position_in_grid]])
{
    t.write(float4(1), at);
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

fragment float4 flat_(Corner in [[stage_in]])
{
    return float4(in.uv, 0, 1);
}

fragment float4 sampled(Corner in [[stage_in]], texture2d<float> t [[texture(0)]],
                        sampler s [[sampler(0)]])
{
    return t.sample(s, in.uv);
}
"""


@pytest.fixture(scope="module")
def program(tmp_path_factory: pytest.TempPathFactory) -> list[str]:
    ak.require_v3d()
    ak.require_metal()
    if b"rwa_dryrun_surface_written" not in ak.V3D_DYLIB.read_bytes():
        pytest.skip("host-v3d libdtv-air.dylib is older than the claims of a job")
    out = tmp_path_factory.mktemp("v3d_damage")
    modules = ak.cut_bitcode(ak.compile_metal(SHADERS, out), out)
    shutil.copy(ak.ROOT / "tools/gpu/dryrun/fake_kernel.h", out)
    source = Path(shutil.copy(ak.ROOT / "tests/v3d_damage_host.c", out))
    binary = ak.build_harness(ak.V3D_DYLIB, out, source)
    names = ("paint", "corner", "flat_", "sampled")
    return [str(binary), *(str(modules[name]) for name in names)]


def run(program: list[str], *args: str, damage: int, queue: int) -> str:
    env = {"DTV_FAKE_DAMAGE": str(damage), "DTV_FAKE_QUEUE": str(queue), "DTV_FAKE_READS": "1"}
    done = subprocess.run(
        [*program, *args],
        env={**os.environ, **ak.ALWAYS_ENV, **env},
        capture_output=True,
        text=True,
        check=False,
        timeout=300,
    )
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    return done.stdout


@pytest.mark.parametrize("queue", [0, 1, 2])
@pytest.mark.parametrize("damage", [0, 1])
def test_what_a_job_writes(program: list[str], damage: int, queue: int) -> None:
    said = run(program, damage=damage, queue=queue)
    match = re.search(r"^(\d+) checks, 0 failed$", said, re.MULTILINE)
    # (a job fails after its submission only with a queue)
    assert match and int(match.group(1)) == (23 + 3 * (queue > 0) if damage else 7), said


@pytest.mark.parametrize("seed", range(1, 7))
def test_any_order_of_draws_and_copies(program: list[str], seed: int) -> None:
    run(program, str(seed), "1500", damage=1, queue=seed % 3)


def test_any_order_with_a_kernel_that_does_not_ask(program: list[str]) -> None:
    run(program, "1", "500", damage=0, queue=1)
