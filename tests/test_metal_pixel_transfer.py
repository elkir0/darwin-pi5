"""What VideoToolbox's pixel transfer asks of the translator, with kernels of our own.

- Arguments whose index is worked out from function constants: ``[[texture(first + 1)]]``.  AIR
  then has a global in the place of the number, which a constructor computes.  Apple's compiler
  folds it when a function is specialised; with ``dtvmetal_fc=1`` the driver keeps the function and
  the constants, and our translator took every such index for 0.  The transfer wrote over the first
  plane of its source, the target's two stayed empty, and VLC showed HEVC in plain green.
- Halves that go from a private array to a texture and are never calculated with: nothing said
  that they were numbers, and their bits were stored as one, about 0.  A transfer between two
  formats left a target of zeros.

The steps (``tests/metal_steps_host.m``) run through ``DtvMetalDevice.m`` over softpipe,
specialised by Apple's compiler and by ours, and on this Mac's GPU.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

R8UINT, RG8UINT, RGBA8, RGBA16UINT, RGBA16F, READ, WRITE = 13, 33, 70, 113, 115, 1, 2
SOURCES = ("air_metal.c", "air_to_nir.c", "air_intrinsics.c")
WIDTH, HEIGHT = 32, 16
SOURCE = (
    bytes((7 * x + 13 * y) % 251 for y in range(HEIGHT) for x in range(WIDTH)),
    bytes((5 * x + 11 * y + 90) % 251 for y in range(HEIGHT // 2) for x in range(WIDTH)),
)
BEFORE = (bytes([1]) * (WIDTH * HEIGHT), bytes([2]) * (WIDTH * HEIGHT // 2))

SHADERS = """
#include <metal_stdlib>
using namespace metal;

constant uint first [[function_constant(0)]];
constant uint given [[function_constant(1)]];
constant uint added_at = is_function_constant_defined(given) ? given : 1;
constant bool adds = added_at != 7;

// both planes of a surface to those of another; `added` is on every byte, where there is one
kernel void carry(texture2d<uint, access::read> luma [[texture(first)]],
                  texture2d<uint, access::read> chroma [[texture(first + 1)]],
                  texture2d<uint, access::write> to_luma [[texture(first + 2)]],
                  texture2d<uint, access::write> to_chroma [[texture(3 + first)]],
                  constant uint &unread [[buffer(0)]],
                  constant uint &added [[buffer(added_at), function_constant(adds)]],
                  uint2 at [[thread_position_in_grid]])
{
    const uint more = adds ? added : 0;
    to_luma.write(luma.read(at) + more, at);
    if (all(at % 2 == 0))
        to_chroma.write(chroma.read(at / 2) + more, at / 2);
}

#define HELD(NAME, TYPE)                                                                          \\
    kernel void NAME(texture2d<TYPE, access::read> from [[texture(0)]],                           \\
                     texture2d<TYPE, access::write> to [[texture(1)]],                            \\
                     constant uint &turn [[buffer(0)]], uint2 at [[thread_position_in_grid]])     \\
    {                                                                                             \\
        vec<TYPE, 4> held[4];                                                                     \\
        for (uint i = 0; i < 4; i++)                                                              \\
            held[i] = from.read(uint2(i, at.y));                                                  \\
        to.write(held[(at.x + turn) % 4], at);                                                    \\
    }
HELD(held_half, half)
HELD(held_ushort, ushort)
"""


@pytest.fixture(scope="module")
def builds(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("argument_index")
    shaders = ms.build_shaders(out, SHADERS)
    return {"driver": ms.build_driver(out, shaders), "mac": ms.build_reference(out, shaders)}


@pytest.fixture(params=("ours", "apples", "mac"))
def runner(
    request: pytest.FixtureRequest,
    builds: dict[str, ms.Runner],
    tmp_path_factory: pytest.TempPathFactory,
) -> ms.Runner:
    if request.param == "mac":
        return builds["mac"]
    library = ak.patched_library(tmp_path_factory, *SOURCES)
    ours = "1" if request.param == "ours" else "0"
    return ms.with_library(
        builds["driver"], library, RWA_SOFTWARE="1", TEST_BOOT_ARGS=f"dtvmetal_fc={ours}"
    )


@pytest.mark.parametrize("first", [0, 2])
@pytest.mark.parametrize("added_at", [None, 1, 3, 7], ids=["default", "1", "3", "none"])
def test_a_transfer_between_two_surfaces(
    runner: ms.Runner, tmp_path: Path, first: int, added_at: int | None
) -> None:
    constants = f"0={first}" + (f" 1={added_at}" if added_at is not None else "")
    steps = [f"kernel k carry {constants}", "buf zero 00000000", "buf three 03000000"]
    textures = []
    for name, planes, usage in (("from", SOURCE, READ), ("to", BEFORE, WRITE)):
        steps.append(f"planes {name} {WIDTH} {HEIGHT}")
        for plane, pixel_format in enumerate((R8UINT, RG8UINT)):
            steps.append(f"planeput {name} {plane} {planes[plane].hex()}")
            steps.append(f"onplane {name}{plane} {name} {plane} {pixel_format} {usage}")
            textures.append(f"t:{name}{plane}")
    at = 1 if added_at is None else added_at
    buffers = ["b:three" if i == at else "b:zero" for i in range(4)]
    steps.append(f"run k {WIDTH} {HEIGHT} 1 {' '.join(['t:from0'] * first + textures + buffers)}")
    steps.append("commit")
    more = 0 if at == 7 else 3
    want = {}
    for name, planes in (
        ("from", SOURCE),
        ("to", tuple(bytes(byte + more for byte in plane) for plane in SOURCE)),
    ):
        for plane, data in enumerate(planes):
            want[f"{name}{plane}s"] = data
            steps.append(f"buf {name}{plane}s {bytes(len(data)).hex()}")
            steps.append(f"planeget {name} {plane} {name}{plane}s")
    outcome = runner.run([*steps, *(f"dump {name}" for name in want)], tmp_path)
    assert outcome.commits == ["ok"] and not outcome.refusals, outcome.log
    wrong = [name for name, data in want.items() if outcome.dumps[name] != data]
    assert not wrong, {name: outcome.dumps[name][:8].hex() for name in wrong}


@pytest.mark.parametrize(
    "kernel, pixel_format, texel",
    [("held_half", RGBA8, 4), ("held_half", RGBA16F, 8), ("held_ushort", RGBA16UINT, 8)],
    ids=["unorm", "half", "ushort"],
)
def test_what_is_held_in_an_array_and_written(
    runner: ms.Runner, tmp_path: Path, kernel: str, pixel_format: int, texel: int
) -> None:
    halves = [struct.pack("<e", value / 16) for value in range(64)]
    source = {
        RGBA8: bytes(4 * i for i in range(64)),
        RGBA16F: b"".join(halves),
        RGBA16UINT: struct.pack("<64H", *(1009 * i for i in range(64))),
    }[pixel_format]
    row = 4 * texel
    steps = [
        f"make {name} 2 {pixel_format} 4 4 1 1 1 1 {READ | WRITE} 0" for name in ("from", "to")
    ]
    steps += [f"buf source {source.hex()}", f"replace from 0 0 0 0 4 4 {row} source 0"]
    steps += [f"kernel k {kernel}", "buf turn 01000000", "run k 4 4 1 t:from t:to b:turn", "commit"]
    steps += [f"buf seen {bytes(4 * row).hex()}", f"get to 0 0 0 0 4 4 {row} seen 0", "dump seen"]
    outcome = runner.run(steps, tmp_path)
    assert outcome.commits == ["ok"] and not outcome.refusals, outcome.log
    lines = [source[at : at + row] for at in range(0, len(source), row)]
    assert outcome.dumps["seen"] == b"".join(line[texel:] + line[:texel] for line in lines)


def test_an_index_that_cannot_be_known_is_refused(
    tmp_path: Path, tmp_path_factory: pytest.TempPathFactory
) -> None:
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("no llvm-as")
    known = '!"air.location_index", i32 1, i32 1'
    text = (ak.FIXTURE_DIR / "buffer_alignment.ll").read_text()
    assert text.count(known) == 1
    text = text.replace(known, '!"air.location_index", ptr addrspace(2) @elsewhere, i32 1')
    text = text.replace("\ndefine", "\n@elsewhere = external addrspace(2) global i32\n\ndefine", 1)
    text = text.replace("!{!0, !1, !2, !3, !4, !5}", "!{!0}")
    module = tmp_path / "unknown.bc"
    done = subprocess.run(
        [llvm_as, "-o", str(module), "-"], input=text, capture_output=True, text=True, check=False
    )
    assert done.returncode == 0, done.stderr
    library = ak.patched_library(tmp_path_factory, *SOURCES)
    harness = ak.build_harness(library, tmp_path)
    (tmp_path / "in.bin").write_bytes(bytes(2048))
    files = (tmp_path / "in.bin", tmp_path / "out.bin")
    done = ak.run_kernel(harness, module, "device_apart_20", 1, *files, software=True)
    assert done.returncode == 1
    assert "the index of an argument (out) is not known" in done.stderr, done.stderr
