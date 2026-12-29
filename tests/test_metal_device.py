"""The Metal plug-in's device answers, render pipelines and surface holds, through the device.

``tests/metal_device_host.m`` includes ``tools/gpu/metal/DtvMetalDevice.m`` and drives its own
objects over libdtv-air.dylib (Mesa's v3d driver and the fake kernel), the way
``tests/test_metal_queue.py`` does. It asks the device three things that cannot be seen from
outside, one for each fault fixed here (and that nothing waits for a compute pipeline's making):

- the memory sizes it answers (they were a fixed 512 MiB; they must follow ``dtvgpu_mem=`` or
  an eighth of ``hw.memsize``, clamped to 512 MiB..4 GiB), with ``kern.bootargs`` and
  ``hw.memsize`` interposed;
- what a render pipeline's creation hands the compiler library (a pipeline with no fragment
  function but a colour attachment was refused outright; Metal accepts it and writes nothing
  to the colour), with ``rwa_render_create`` interposed to capture the shape;
- when an IOSurface's use count moves (only the surfaces a run wrote back were held, and only
  from the commit; every surface bound or drawn into must be held from the recording to the
  completion), with ``IOSurfaceIncrementUseCount``/``IOSurfaceDecrementUseCount`` interposed
  and counted.

The compiler library is the worktree's own host-v3d build first, then the main checkout's, the
way tests/test_glcoreir.py looks for v3d-dryrun. The plug-in under test is always the
worktree's: the harness compiles ``tools/gpu/metal/DtvMetalDevice.m`` itself.

No test here opens a window or reaches WindowServer, and none may
(``tests/test_gldrawable.py``): ``sandbox-exec`` refuses its services, and the program refuses
to run without that.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
from pathlib import Path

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
"""

DYLIB_CANDIDATES = (
    ak.ROOT / "build" / "gpu" / "host-v3d" / "libdtv-air.dylib",
    Path.home() / "dev" / "darwin-pi5" / "build" / "gpu" / "host-v3d" / "libdtv-air.dylib",
)

MIB = 1 << 20
GIB = 1 << 30

pytestmark = pytest.mark.skipif(
    platform.system() != "Darwin"
    or platform.machine() != "arm64"
    or shutil.which("sandbox-exec") is None,
    reason="Metal of an arm64 Mac, and sandbox-exec",
)


def compiler_library() -> Path:
    for candidate in DYLIB_CANDIDATES:
        if candidate.is_file():
            return candidate
    pytest.skip("no host-v3d libdtv-air.dylib; run: bash scripts/build-mesa.sh --host-v3d")


def command(*args: object) -> str:
    done = subprocess.run(
        [str(a) for a in args], capture_output=True, text=True, errors="replace", check=False
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return done.stdout.strip()


@pytest.fixture(scope="module")
def program(tmp_path_factory: pytest.TempPathFactory) -> list[str]:
    """The harness and the library of its shaders."""
    ak.require_metal()
    out = tmp_path_factory.mktemp("metal_device")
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
        ak.ROOT / "tests" / "metal_device_host.m",
        *(METAL_DIR / f"{name}.m" for name in ("drawable", "stitchable", "glcoreir", "gldrawable")),
        METAL_DIR / "ycbcr_target.m",
        METAL_DIR / "DtvMetalReflection.m",
        *("-o", out / "metal_device_host"),
    )
    return [str(out / "metal_device_host"), str(out / "shaders.metallib")]


def run(
    program: list[str],
    *what: str,
    boot: str = "",
    memsize: int | None = None,
    fake_queue: str | None = None,
    **env: str,
) -> subprocess.CompletedProcess[str]:
    environment = {
        **os.environ,
        **ak.ALWAYS_ENV,
        "MESA_LOG_FILE": "/dev/null",
        "TEST_AIR_LIBRARY": str(compiler_library()),
        "TEST_BOOT_ARGS": boot,
        **env,
    }
    if memsize is not None:
        environment["TEST_MEMSIZE"] = str(memsize)
    if fake_queue is not None:
        environment["DTV_FAKE_QUEUE"] = fake_queue
    return subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, *program, *what],
        env=environment,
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


def real_memsize() -> int:
    """hw.memsize of this Mac, for the runs that let the real sysctl answer."""
    return int(command("sysctl", "-n", "hw.memsize"))


def expected_memory(boot: str, memsize: int) -> int:
    """What gpu_memory.h answers: dtvgpu_mem= in MiB at a word boundary, else memsize/8,
    clamped to 512 MiB..4 GiB. Mirrors rw_gpu_memory_mib/rw_gpu_memory_bytes exactly,
    including that only the FIRST occurrence of the key is looked at."""
    at = boot.find("dtvgpu_mem=")
    mib = 0
    if at != -1 and (at == 0 or boot[at - 1] == " "):
        digits = re.match(r"\d+", boot[at + len("dtvgpu_mem=") :])
        mib = int(digits.group(0)) if digits else 0
    size = mib * MIB if mib else memsize // 8
    return min(max(size, 512 * MIB), 4 * GIB)


def memory_answers(done: subprocess.CompletedProcess[str]) -> tuple[int, int, int]:
    match = re.search(r"^memory (\d+) (\d+) (\d+)$", done.stdout, re.MULTILINE)
    assert match, done.stdout
    return tuple(int(group) for group in match.groups())


@pytest.mark.parametrize(
    ("boot", "memsize"),
    [
        ("dtvgpu_mem=2048", None),
        ("dtvgpu_mem=64", None),
        ("dtvgpu_mem=8192", None),
        ("dtvgpu_mem=4096", None),
        ("dtvgpu_mem=0", 8 * GIB),
        ("xdtvgpu_mem=2048", 8 * GIB),
        ("dtvgpu_mem=2048 dtvmetal_async=0", None),
        ("", 16 * GIB),
        ("", 8 * GIB),
        ("", 2 * GIB),
        ("", 64 * GIB),
    ],
)
def test_the_memory_answers_follow_the_memory_the_gpu_may_hold(
    program: list[str], boot: str, memsize: int | None
) -> None:
    done = run(program, "memory", boot=boot, memsize=memsize)
    passed(done, 2)
    recommended, shared, buffer = memory_answers(done)
    want = expected_memory(boot, memsize if memsize is not None else real_memsize())
    assert recommended == want, f"boot {boot!r} memsize {memsize}: {recommended} != {want}"
    assert shared == want
    assert buffer == 256 * MIB


def test_the_memory_answers_follow_the_real_machine(program: list[str]) -> None:
    """With no TEST_MEMSIZE the machine's own hw.memsize answers, an eighth of it clamped."""
    done = run(program, "memory", boot="")
    passed(done, 2)
    recommended, shared, _ = memory_answers(done)
    want = expected_memory("", real_memsize())
    assert recommended == want and shared == want


def test_a_pipeline_with_no_fragment_function_writes_no_colour(program: list[str]) -> None:
    """Accepted with the colour write masks off; depth-alone and normal pipelines unchanged."""
    passed(run(program, "pipeline"), 11)


def test_a_samplers_border_colour_reaches_the_library(program: list[str]) -> None:
    """The descriptor's was not read: opaque black and white were transparent black."""
    passed(run(program, "sampler"), 4)


def test_a_heap_gives_again_what_was_made_aliasable(program: list[str]) -> None:
    """``-makeAliasable`` did nothing: the next pictures of a heap were refused, and SwiftUI's
    drawing left them out (Spotlight's icons on the board)."""
    passed(run(program, "heap"), 13)


def test_a_picture_over_a_programs_memory_has_its_mipmaps(program: list[str]) -> None:
    """Said to stay where it was, a picture had its first level alone, and QuartzCore drew the
    others: noise, or nothing, for every picture at less than half its size (Q191)."""
    passed(run(program, "levels"), 6)


def test_an_encoder_keeps_what_it_is_given(program: list[str]) -> None:
    """A sampler that a program released between its setting and the draw ended the program."""
    passed(run(program, "keeps"), 7)


def test_nothing_waits_for_a_compute_pipeline_that_is_being_made(program: list[str]) -> None:
    """Its translation held the lock of the one context, and with it every draw of the process."""
    passed(run(program, "compute"), 5)


@pytest.mark.parametrize(
    "boot",
    [
        "dtvmetal_async=0",
        "dtvmetal_async=2",
        "dtvmetal_async=3",
        "dtvmetal_async=3 dtvmetal_fence=1",
    ],
)
def test_a_surface_is_held_from_its_recording_to_its_completion(
    program: list[str], boot: str
) -> None:
    """Sampled, drawn into and blitted surfaces are in use from the recording, each once,
    and given back before the completed handlers run -- also when the buffer is dropped or
    its job fails."""
    passed(run(program, "surfaces", boot=boot, fake_queue="2"), 15)
