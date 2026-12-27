"""CoreImage's own kernels and System Settings' icons, through our driver and by this Mac's GPU.

An icon of System Settings is a symbol on a rounded square, composed by IconFoundation, CoreUI
and RenderBox in ``iconservicesagent``.  Under about 53 pixels a side, CoreUI draws the symbol twice
as large and has CoreImage scale it down (``CIAppleSmithGossettScale``).  Our driver refused the two
compute pipelines that do it, CoreImage answered with an empty picture and no error, and the icons
of the sidebar had their colour and no symbol; the large gear of "General", which skips that step,
was right.  The refusal is ``tests/test_air_returned_pointers.py``'s subject; here the frameworks
themselves run, offscreen, by ``tests/metal_coreimage_host.m``.

The icons are compared by how much white they have, not texel by texel: softpipe's glass highlights
are not an Apple GPU's, and RenderBox samples texels of new textures that nothing wrote, which are
blank on a Mac and are not on softpipe.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

SOURCES = ("air_metal.c", "air_to_nir.c", "air_intrinsics.c")
FILTERS = [
    f"scale:{name}:36:{scale}"
    for name in ("CIAppleSmithGossettScale", "CILanczosScaleTransform")
    for scale in (0.5, 0.4)
]
ICONS = [f"icon:{name}" for name in ("gear:20:1", "wifi:20:1", "gear:24:1", "gear:20:2")]
SANDBOX = (
    ms.SANDBOX + '(deny mach-lookup (global-name-regex #"iconservices"))'
    '(deny file-write* (regex #"com[.]apple[.]iconservices"))'
)
Picture = tuple[int, int, bytes]


def run(program: Path, env: dict[str, str]) -> dict[str, Picture | str]:
    """Each task's picture, or the word said in its place. `env` is set by env(1), inside the
    sandbox: macOS takes the DYLD_ variables away from sandbox-exec's own environment."""
    settings = [f"{key}={value}" for key, value in {**ak.ALWAYS_ENV, **env}.items()]
    done = subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, "/usr/bin/env", *settings, program, *FILTERS, *ICONS],
        env={**os.environ, "MESA_LOG_FILE": "/dev/null"},
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=300,
    )
    if done.returncode == 3 and "TEST_AIR_LIBRARY" not in env:
        pytest.skip("no Metal device")
    lines = done.stdout.splitlines()
    assert done.returncode == 0 and lines[-1:] == ["end"], done.stdout[-500:] + done.stderr[-3000:]
    said: dict[str, Picture | str] = {}
    for line in lines[:-1]:
        task, *rest = line.split(" ")
        if len(rest) == 1:
            said[task] = rest[0]
        else:
            said[task] = (int(rest[0]), int(rest[1]), bytes.fromhex(rest[2]))
    return said


@pytest.fixture(scope="module")
def mac(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Picture | str]:
    if ak.virtual_mac():
        pytest.skip("the GPU of a virtual Mac is not a reference")
    program = tmp_path_factory.mktemp("coreimage_mac") / "metal_coreimage_reference"
    frameworks = ("CoreGraphics", "CoreImage", "Foundation", "Metal")
    ms.command(
        *("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc", "-O1", "-Wall", "-Wextra"),
        *("-Werror", "-DTEST_SYSTEM_DEVICE", ak.ROOT / "tests" / "metal_coreimage_host.m"),
        *(word for name in frameworks for word in ("-framework", name)),
        *("-o", program),
    )
    return run(program, {})


@pytest.fixture(scope="module")
def driver(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Picture | str]:
    ak.require_metal()
    library = ak.patched_library(tmp_path_factory, *SOURCES)
    out = tmp_path_factory.mktemp("coreimage_driver")
    source = ak.ROOT / "tests" / "metal_coreimage_host.m"
    program = ms.build_program(out, source, "CoreGraphics", "CoreImage")
    front = out / "metal_default_device.dylib"
    ms.command(
        *("xcrun", "--sdk", "macosx", "clang", "-dynamiclib", "-fno-objc-arc", "-Wall", "-Wextra"),
        *("-Werror", "-framework", "Foundation", "-framework", "Metal"),
        *(ak.ROOT / "tests" / "metal_default_device.m", "-o", front),
    )
    settings = {
        "DYLD_INSERT_LIBRARIES": str(front),
        "TEST_AIR_LIBRARY": str(library),
        "TEST_BOOT_ARGS": "dtvmetal_generic=1 dtvmetal_fc=1 dtvmetal_xrclamp=1",
        "RWA_SOFTWARE": "1",
    }
    return run(program, settings)


@pytest.mark.parametrize("task", FILTERS)
def test_a_picture_scaled_down(
    mac: dict[str, Picture | str], driver: dict[str, Picture | str], task: str
) -> None:
    want, got = mac[task], driver[task]
    assert isinstance(want, tuple) and isinstance(got, tuple), (want, got)
    assert got[:2] == want[:2]
    assert max(want[2]) > 200, "the reference is blank"
    assert max(abs(a - b) for a, b in zip(got[2], want[2], strict=True)) <= 3


def white(picture: Picture) -> int:
    """The texels of the symbol: opaque, and near white where the enclosure has no red."""
    texels = zip(*(iter(picture[2]),) * 4, strict=True)
    return sum(r > 128 and g > 200 and b > 200 for r, g, b, _ in texels)


@pytest.mark.parametrize("task", ICONS)
def test_a_small_icon_has_its_symbol(
    mac: dict[str, Picture | str], driver: dict[str, Picture | str], task: str
) -> None:
    want, got = mac[task], driver[task]
    if want in ("unknown", "nothing"):
        pytest.skip("this macOS composes its icons with other classes")
    assert isinstance(want, tuple) and isinstance(got, tuple), (want, got)
    assert got[:2] == want[:2]
    assert white(want) > 20, "the reference has no symbol"
    assert white(got) > white(want) / 2
