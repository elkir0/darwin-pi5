"""The Metal plug-in over a kernel that queues the GPU's jobs, and over one that does not.

``tests/metal_queue_host.m`` includes ``tools/gpu/metal/DtvMetalDevice.m`` and drives its own
objects (device, queue, command buffers, encoders, buffers and textures) over
``build/gpu/host-v3d/libdtv-air.dylib``: Mesa's v3d driver and the fake kernel, whose
``DTV_FAKE_QUEUE`` is described in ``tools/gpu/dryrun/README.md``. A byte the processor touches
before the job that uses it has ended stops the program.

No test here opens a window or reaches WindowServer, and none may (``tests/test_gldrawable.py``):
``sandbox-exec`` refuses its services, and the program refuses to run without that.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess

import pytest

from tests import air_kernels as ak

METAL_DIR = ak.ROOT / "tools" / "gpu" / "metal"
SANDBOX = (
    "(version 1)(allow default)"
    '(deny file-write* (literal "/dev/console"))'
    "(deny mach-lookup"
    ' (global-name-regex #"[Ww]indow[Ss]erver")'
    ' (global-name-regex #"CARenderServer")'
    ' (global-name-regex #"CoreDisplay"))'
)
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

pytestmark = pytest.mark.skipif(
    platform.system() != "Darwin"
    or platform.machine() != "arm64"
    or shutil.which("sandbox-exec") is None,
    reason="Metal of an arm64 Mac, and sandbox-exec",
)


def command(*args: object) -> str:
    done = subprocess.run(
        [str(a) for a in args], capture_output=True, text=True, errors="replace", check=False
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return done.stdout.strip()


@pytest.fixture(scope="module")
def program(tmp_path_factory: pytest.TempPathFactory) -> list[str]:
    """The harness and the library of its shaders."""
    ak.require_v3d()
    ak.require_metal()
    out = tmp_path_factory.mktemp("metal_queue")
    metal = ["xcrun", "--sdk", "macosx", "metal"]
    (out / "shaders.metal").write_text(SHADERS)
    command(*metal, out / "shaders.metal", "-o", out / "shaders.metallib")
    # the plug-in's embedded shaders, as scripts/build-metal-macos.sh makes them
    for name in ak.PLUGIN_SHADERS:
        air = out / f"{name}.air"
        command(*metal, "-std=metal3.0", "-c", METAL_DIR / f"{name}.metal", "-o", air)
        data = air.read_bytes()
        (out / f"{name}_air.h").write_text(
            f"static const unsigned char {name}_air[] = {{{', '.join(map(str, data))}}};\n"
            f"static const unsigned int {name}_air_len = {len(data)}u;\n"
        )
    frameworks = ("CoreFoundation", "Foundation", "IOKit", "IOSurface", "Metal")
    command(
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


def run(
    program: list[str], *what: str, queue: int, boot: str = "", **env: str
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, *program, *what],
        env={
            **os.environ,
            **ak.ALWAYS_ENV,
            "MESA_LOG_FILE": "/dev/null",
            "TEST_AIR_LIBRARY": str(ak.V3D_DYLIB),
            "TEST_BOOT_ARGS": boot,
            "DTV_FAKE_QUEUE": str(queue),
            **env,
        },
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=300,
    )


def passed(done: subprocess.CompletedProcess[str], count: int) -> None:
    assert done.returncode == 0, done.stdout + done.stderr[-4000:]
    match = re.search(r"^(\d+) checks, 0 failed$", done.stdout, re.MULTILINE)
    assert match and int(match.group(1)) == count, done.stdout


@pytest.mark.parametrize("queue", [0, 1, 2])
@pytest.mark.parametrize("mode", [0, 1, 2])
def test_no_byte_is_touched_before_its_job_has_ended(
    program: list[str], queue: int, mode: int
) -> None:
    passed(run(program, "bytes", queue=queue, boot=f"dtvmetal_async={mode}"), 10)


@pytest.mark.parametrize("mode", [0, 2])
def test_a_library_older_than_the_plug_in(program: list[str], mode: int) -> None:
    """Without the functions added for the queue: the library waits for each dispatch then."""
    without = "rwa_buffer_wait rwa_flush_fence rwa_fence_wait rwa_fence_destroy"
    env = {"TEST_WITHOUT": without, "RWA_SYNC_DISPATCH": "1"}
    passed(run(program, "bytes", queue=2, boot=f"dtvmetal_async={mode}", **env), 10)


# (3: 2 without the wait of -commit for a buffer that writes a surface, which would hide the rest)
FENCE = "dtvmetal_async=3 dtvmetal_fence=1"
GPU_OUT = " dtvgpu_import=1 dtvmetal_gpuout=1"


@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("mode", [1, 3])
def test_a_buffer_is_encoded_while_the_gpu_draws_the_one_before(
    program: list[str], queue: int, mode: int
) -> None:
    """dtvmetal_fence=1: what is submitted, said, written back and waited for, with the GPU's end
    held back; two texture objects over one surface; the bound; a job that fails."""
    boot = f"dtvmetal_async={mode} dtvmetal_fence=1"
    done = run(program, "fence", queue=queue, boot=boot, DTV_FAKE_READS="1")
    passed(done, 30)
    assert done.stderr.count("did not finish") == 1, done.stderr


@pytest.mark.parametrize("queue", [1, 2])
def test_a_commit_lasts_until_the_surface_is_written(program: list[str], queue: int) -> None:
    """dtvmetal_async=2's rule for a program that never asks when a buffer is scheduled."""
    boot = "dtvmetal_async=2 dtvmetal_fence=1"
    passed(run(program, "commit", queue=queue, boot=boot, DTV_FAKE_READS="1"), 9)


@pytest.mark.parametrize("queue", [1, 2])
def test_no_byte_is_touched_early_with_the_fence(program: list[str], queue: int) -> None:
    passed(run(program, "bytes", queue=queue, boot=FENCE), 10)


@pytest.mark.parametrize(
    "boot",
    [
        "dtvmetal_async=3",
        FENCE,
        "dtvmetal_async=2 dtvmetal_fence=1",
        "dtvmetal_async=3" + GPU_OUT,
        FENCE + GPU_OUT,
    ],
)
@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("seed", range(1, 7))
def test_any_order_of_command_buffers_over_shared_surfaces(
    program: list[str], seed: int, queue: int, boot: str
) -> None:
    env = {"DTV_FAKE_READS": "1", "DTV_FAKE_SEED": str(seed)}
    passed(run(program, "random", str(seed), "150", queue=queue, boot=boot, **env), 3)


@pytest.mark.parametrize(
    ("queue", "boot", "env", "why"),
    [
        (0, FENCE, {}, "the kernel has no queue of GPU jobs"),
        (2, "dtvmetal_fence=1", {}, "it needs dtvmetal_async"),
        (2, FENCE, {"TEST_WITHOUT": "rwa_flush_fence"}, "the compiler library is older"),
        (2, FENCE + " dtvmetal_sync=1", {}, "a trace reads"),
    ],
)
def test_the_fence_stays_off(
    program: list[str], queue: int, boot: str, env: dict[str, str], why: str
) -> None:
    done = run(program, "random", "1", "20", queue=queue, boot=boot, DTV_FAKE_READS="1", **env)
    passed(done, 3)
    assert f"dtvmetal_fence=1: off, {why}" in done.stderr


@pytest.mark.parametrize("queue", [0, 1, 2])
@pytest.mark.parametrize(
    "boot",
    ["dtvmetal_async=0", "dtvmetal_async=2", "dtvmetal_async=3", FENCE, FENCE.replace("3", "2", 1)],
)
def test_a_frame_is_in_its_surface_when_it_is_swapped(
    program: list[str], queue: int, boot: str
) -> None:
    """WindowServer waits with -commitAndWaitUntilSubmitted alone (SkyLight 27.2.1)."""
    passed(run(program, "swap", queue=queue, boot=boot), 2)


@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("early", ["", " dtvmetal_early=1"])
@pytest.mark.parametrize("damage", ["0", "1"])
def test_a_frame_of_the_screen_leaves_before_it_is_drawn(
    program: list[str], queue: int, early: str, damage: str
) -> None:
    """dtvmetal_early=1: WindowServer's call returns once the frame is submitted, for the surfaces
    the display says it was given and no other. The GPU's end is held back to see it."""
    boot = FENCE.replace("3", "2", 1) + GPU_OUT + early
    env = {"DTV_FAKE_READS": "1", "DTV_FAKE_DAMAGE": damage}
    passed(run(program, "early", queue=queue, boot=boot, **env), 15)


@pytest.mark.parametrize("queue", [0, 1, 2])
@pytest.mark.parametrize("boot", ["dtvmetal_async=0", "dtvmetal_async=2", FENCE])
@pytest.mark.parametrize("damage", ["0", "1"])
def test_the_gpu_writes_the_surfaces_back(
    program: list[str], queue: int, boot: str, damage: str
) -> None:
    """dtvmetal_gpuout=1: the job, the import kept and given back, the caches the kernel is told
    of, what the GPU cannot take, a copy that fails, and who else uses the surface meanwhile; with
    a kernel that asks what is written (dtvfbdamage), and without."""
    env = {"DTV_FAKE_READS": "1", "DTV_FAKE_DAMAGE": damage}
    done = run(program, "gpuout", queue=queue, boot=boot + GPU_OUT, **env)
    passed(done, 24 if queue == 0 else 34 if "fence" in boot else 30)


@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("mode", ["fence", "commit", "swap", "bytes"])
def test_the_rules_of_the_fence_hold_with_the_gpu_s_copies(
    program: list[str], mode: str, queue: int
) -> None:
    boot = (FENCE if mode != "commit" else FENCE.replace("3", "2", 1)) + GPU_OUT
    checks = {"fence": 30, "commit": 9, "swap": 2, "bytes": 10}[mode]
    env = {} if mode == "bytes" else {"DTV_FAKE_READS": "1"}
    passed(run(program, mode, queue=queue, boot=boot, **env), checks)


def test_an_older_library_leaves_the_surfaces_to_the_processor(program: list[str]) -> None:
    env = {"TEST_WITHOUT": "rwa_texture_copy_out", "DTV_FAKE_READS": "1"}
    done = run(program, "swap", queue=2, boot=FENCE + GPU_OUT, **env)
    passed(done, 2)
    assert "dtvmetal_gpuout=1: off, the compiler library is older" in done.stderr


@pytest.mark.parametrize("queue", [1, 2])
@pytest.mark.parametrize("mode", [("fence",), ("random", "3", "150"), ("random", "4", "150")])
def test_a_write_back_that_takes_the_context(
    program: list[str], mode: tuple[str, ...], queue: int
) -> None:
    """An image the library does not read by itself is read with the context's lock."""
    env = {"TEST_NO_READING": "1", "DTV_FAKE_READS": "1"}
    passed(run(program, *mode, queue=queue, boot=FENCE, **env), 30 if mode[0] == "fence" else 3)


@pytest.mark.parametrize(
    ("queue", "boot"),
    [
        (0, "dtvmetal_async=0"),
        (2, "dtvmetal_async=0"),
        (0, "dtvmetal_async=2"),
        (2, "dtvmetal_async=2"),
        (2, "dtvmetal_async=2 dtvmetal_fence=1"),
        (2, FENCE),
    ],
)
def test_command_buffers_run_in_the_order_of_enqueue(
    program: list[str], queue: int, boot: str
) -> None:
    """-enqueue order across commit permutations, threads, dropped buffers, mixes and waits."""
    passed(run(program, "order", queue=queue, boot=boot), 14)


@pytest.mark.parametrize(
    ("queue", "boot"),
    [
        (0, "dtvmetal_async=0"),
        (2, "dtvmetal_async=0"),
        (2, "dtvmetal_async=2"),
        (2, "dtvmetal_async=2 dtvmetal_fence=1"),
        (2, FENCE),
    ],
)
def test_swift_await_command_buffer(program: list[str], queue: int, boot: str) -> None:
    """-__waitUntilScheduledAsync: and -__waitUntilCompletedAsync: after handlers, off submit."""
    passed(run(program, "await", queue=queue, boot=boot), 10)
