"""One list of Metal steps, run by our driver and by this Mac's own GPU.

``tests/metal_steps_host.m`` reads the steps, one a line, and prints the bytes they leave in
buffers. It is built twice: over the Metal plug-in's own objects (``tools/gpu/metal/
DtvMetalDevice.m``, on a libdtv-air.dylib relinked with the worktree's ``air_metal.c``), and as a
plain Metal program on ``MTLCreateSystemDefaultDevice``, offscreen, whose bytes are Apple's answer.

No program here opens a window or reaches WindowServer, and none may (``tests/test_gldrawable.py``):
``sandbox-exec`` refuses its services, and the program refuses to run without that.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import shutil
import subprocess
from dataclasses import dataclass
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

struct Corner {
    float4 position [[position]];
};

vertex Corner corner(uint n [[vertex_id]])
{
    return {float4(float2(n & 1, n >> 1) * 2 - 1, 0, 1)};
}

// No step binds the last three: what a function declares and does not read is not required, and
// SceneKit binds only what a pipeline's reflection calls used.
fragment float4 flat_color(constant float4 &color [[buffer(0)]],
                           constant float4x4 &unread [[buffer(1)]],
                           device float4 *unread_and_writable [[buffer(3)]],
                           texture2d<float> unread_texture [[texture(0)]])
{
    return color;
}
"""

needs_mac = pytest.mark.skipif(
    platform.system() != "Darwin"
    or platform.machine() != "arm64"
    or shutil.which("sandbox-exec") is None,
    reason="Metal of an arm64 Mac, and sandbox-exec",
)


@dataclass(frozen=True)
class Outcome:
    """What a list of steps printed: the last dump of each buffer, each commit, what `view`,
    `props` and `answers` said, and the rest."""

    dumps: dict[str, bytes]
    commits: list[str]
    refusals: list[str]
    log: str
    said: list[str]


@dataclass(frozen=True)
class Runner:
    """One build of the harness, and the environment that chooses its GPU."""

    program: Path
    shaders: Path
    env: dict[str, str]
    reference: bool = False

    def run(self, steps: list[str], tmp_path: Path) -> Outcome:
        if self.reference and ak.virtual_mac():
            pytest.skip("the GPU of a virtual Mac is not a reference")
        script = tmp_path / "steps.txt"
        script.write_text("\n".join(steps) + "\n")
        done = subprocess.run(
            ["sandbox-exec", "-p", SANDBOX, str(self.program), str(self.shaders), str(script)],
            env={**os.environ, **ak.ALWAYS_ENV, "MESA_LOG_FILE": "/dev/null", **self.env},
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
            timeout=300,
        )
        if self.reference and done.returncode == 3:
            pytest.skip("no Metal device")
        lines = done.stdout.splitlines()
        assert done.returncode == 0 and lines[-1:] == ["end"], (
            done.stdout[-2000:] + done.stderr[-4000:]
        )
        dumps, commits, refusals, said = {}, [], [], []
        for line in lines[:-1]:
            word, _, rest = line.partition(" ")
            if word == "commit":
                commits.append(rest)
            elif word == "pipe":
                refusals.append(rest)
            elif word in ("view", "props", "answers"):
                said.append(line)
            else:
                dumps[word] = bytes.fromhex(rest)
        return Outcome(dumps, commits, refusals, done.stderr, said)


def command(*args: object) -> None:
    done = subprocess.run(
        [str(a) for a in args], capture_output=True, text=True, errors="replace", check=False
    )
    assert done.returncode == 0, done.stderr[-4000:]


def build_shaders(out: Path, source: str = SHADERS) -> Path:
    ak.require_metal()
    (out / "shaders.metal").write_text(source)
    command(
        *("xcrun", "--sdk", "macosx", "metal"),
        *(out / "shaders.metal", "-o", out / "shaders.metallib"),
    )
    return out / "shaders.metallib"


def build_reference(out: Path, shaders: Path) -> Runner:
    """The steps on this Mac's own GPU."""
    program = out / "metal_steps_reference"
    command(
        *("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc", "-O1", "-g", "-Wall", "-Wextra"),
        *("-Werror", "-DTEST_SYSTEM_DEVICE", ak.ROOT / "tests" / "metal_steps_host.m"),
        *(
            word
            for name in ("CoreGraphics", "Foundation", "IOSurface", "Metal")
            for word in ("-framework", name)
        ),
        *("-o", program),
    )
    return Runner(program, shaders, {}, reference=True)


def build_program(out: Path, source: Path, *more_frameworks: str) -> Path:
    """`source`, which includes DtvMetalDevice.m, and the plug-in's other files, as
    tests/test_metal_device.py builds them; TEST_AIR_LIBRARY names the compiler library."""
    metal = ["xcrun", "--sdk", "macosx", "metal"]
    for name in ak.PLUGIN_SHADERS:
        air = out / f"{name}.air"
        command(*metal, "-std=metal3.0", "-c", METAL_DIR / f"{name}.metal", "-o", air)
        data = air.read_bytes()
        (out / f"{name}_air.h").write_text(
            f"static const unsigned char {name}_air[] = {{{', '.join(map(str, data))}}};\n"
            f"static const unsigned int {name}_air_len = {len(data)}u;\n"
        )
    frameworks = ("CoreFoundation", "Foundation", "IOKit", "IOSurface", "Metal", *more_frameworks)
    sources = ("drawable", "stitchable", "glcoreir", "gldrawable", "DtvMetalReflection")
    command(
        *("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc", "-O1", "-g"),
        '-DDTV_AIR_LIBRARY=getenv("TEST_AIR_LIBRARY")',
        *("-Wall", "-Wextra", "-Werror", "-I", METAL_DIR, "-I", out, "-I", ak.ROOT / "tests"),
        *("-I", ak.ROOT / "tools" / "gpu" / "dryrun", "-lobjc"),
        *(word for name in frameworks for word in ("-framework", name)),
        source,
        *(METAL_DIR / f"{name}.m" for name in (*sources, "ycbcr_target")),
        *("-o", out / source.stem),
    )
    return out / source.stem


def build_driver(out: Path, shaders: Path) -> Runner:
    """The steps through DtvMetalDevice.m; with_library names the compiler library."""
    return Runner(build_program(out, ak.ROOT / "tests" / "metal_steps_host.m"), shaders, {})


def with_library(driver: Runner, library: Path, **env: str) -> Runner:
    return Runner(driver.program, driver.shaders, {"TEST_AIR_LIBRARY": str(library), **env})
