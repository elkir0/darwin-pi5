"""Small draws narrowed to where they land (tools/gpu/air/air_bounds.c).

The V3D loads and stores every tile inside its draws' scissors.  ``rwa_render_draw`` works out on
the processor where the vertices of a small draw land, and gives it that rectangle for a scissor.
``tests/air_bounds_host.c`` draws on softpipe with the vertex stages of ``tests/air_bounds.metal``:

- the positions worked out beside the GPU's own, vertex by vertex, which may be no further apart
  than the program says;
- random draws with the switch and without, whose pictures have to be the same;
- a list of draws, and what becomes of each: its rectangle, or why it kept its scissor.

And over the fake kernel, with Mesa's v3d driver: the tiles a pass of small quads loads and stores.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

SHADERS = ak.ROOT / "tests" / "air_bounds.metal"
HARNESS = ak.ROOT / "tests" / "air_bounds_host.c"
# (softpipe has no 64-bit integers of its own)
ENV = {**ak.ALWAYS_ENV, "RWA_SOFTWARE": "1", "RWA_LOWER_INT64": "1"}

STAGES = (
    *("raw", "by_matrix", "offsets", "extra", "whole", "pull", "table", "instances", "each"),
    *("branch", "chosen", "turns", "curves", "steps", "bits", "halves", "wide", "divided"),
)
# the attribute of `extra`, in each kind of format: MTLVertexFormat
FORMATS = {31, 28, 30, 25, 27, 9, 7, 12, 21, 24}

QUAD = "narrowed 9 19 23 23"  # 10.25, 20.5 to 30.5, 40.75: floor and ceil, and one texel more
COVERED = "the pass draws as wide already"
SMALL = "its own rectangle is small"
LINES = "it draws points or lines"
NOWHERE = "a vertex cannot be placed"
WIDE = "its vertices are as wide as its own rectangle"
NOT_FOLLOWED = "its vertex stage is not followed"

ANSWERS = {
    "small": QUAD,
    "over the corner": "narrowed 0 0 32 42",
    "off the target": "narrowed 0 0 1 1",
    "scissor": "narrowed 15 19 17 23",
    "scissor elsewhere": "narrowed 100 101 1 1",
    "viewport": "narrowed 119 59 44 13",
    "viewport cuts": "narrowed 0 0 12 22",
    "written again": "narrowed 99 99 23 33",
    "everything": WIDE,
    "after everything": COVERED,
    "another target": QUAD,
    "back again": QUAD,
    "everything again": WIDE,
    "after a flush": QUAD,
    "clears": COVERED,
    "after a clear": COVERED,
    "small target": SMALL,
    "small scissor": SMALL,
    "no scissor at all": SMALL,
    "lines": LINES,
    "filled with lines": LINES,
    "sixty-four": QUAD,
    "too many": "it has too many vertices",
    "w of 0": NOWHERE,
    "w below 0": NOWHERE,
    "w not a number": NOWHERE,
    "x infinite": NOWHERE,
    "members": QUAD,
    "from_texture": f"{NOT_FOLLOWED}: it reads a texture",
    "writes": f"{NOT_FOLLOWED}: it does more than calculate: store_ssbo",
    "closely": "a rounding decides what it does",
    "outside": "it reads outside a buffer",
    "endless": "it loops for too long",
    "before a kernel": QUAD,
    "after a kernel": "the GPU wrote a buffer it reads",
    "after a wait": "narrowed 132 137 13 13",
    "counted": "each once",
    "switched off": "nothing",
}


@pytest.fixture(scope="module")
def host(tmp_path_factory) -> tuple[Path, Path]:
    """The program over a library with the worktree's sources, and the folder of its shaders."""
    ak.require_metal()
    dylib = ak.patched_library(tmp_path_factory, "air_metal.c")
    out = tmp_path_factory.mktemp("bounds")
    ak.cut_bitcode(ak.compile_metal(SHADERS.read_text(), out), out)
    return ak.build_harness(dylib, out, HARNESS), out


def run(host: tuple[Path, Path], mode: str, *args: object) -> subprocess.CompletedProcess[str]:
    program, shaders = host
    done = subprocess.run(
        [str(program), mode, str(shaders), *map(str, args)],
        capture_output=True,
        text=True,
        env={**os.environ, **ENV},
        timeout=600,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-3000:]
    return done


def test_positions_are_the_gpu_s(host):
    lines = re.findall(
        r"^positions (\w+) format (\d+): (\d+) compared, .* within ([\d.e+-]+), (\d+) too close$",
        run(host, "positions").stdout,
        re.M,
    )

    assert list(dict.fromkeys(name for name, *_ in lines)) == list(STAGES)
    assert {int(kind) for name, kind, *_ in lines if name == "extra"} == FORMATS
    for name, _, compared, within, too_close in lines:
        assert int(compared) >= 100, name
        assert int(too_close) <= 12, name
        assert float(within) < 0.01, f"{name}: a distance that wide says nothing"


@pytest.mark.parametrize("seed", [1, 2, 3])
def test_pictures_are_the_same(host, seed):
    count = 400
    out = run(host, "pictures", seed, count).stdout
    same, drew, strays = map(
        int, re.match(r"pictures: (\d+) the same, (\d+) .* drew, (\d+) but", out).groups()
    )
    by = {name: int(n) for n, name in re.findall(r"^(\d+) (.+)$", out, re.M)}

    assert same == count and sum(by.values()) == count
    assert drew > count // 2
    assert strays <= count // 100  # softpipe's own (only_strays)
    assert by["narrowed"] > count // 3
    assert min(by[SMALL], by[LINES], by[NOWHERE], by[WIDE], by["it has too many vertices"]) > 0


def test_what_becomes_of_a_draw(host):
    done = run(host, "answers")
    answers = dict(line.split(": ", 1) for line in done.stdout.splitlines())

    assert answers == ANSWERS
    # each reason is said once, with the draw that met it first
    said = re.findall(r"bounds: .*: (.+)$", done.stderr, re.M)
    assert len(said) == len(set(said))
    assert "bounds: from_texture is not followed: it reads a texture" in done.stderr
    assert "bounds: raw, 4 vertices over 0,0 512x512: narrowed" in done.stderr


def test_the_time_is_counted(host):
    """No limit: the figure depends on the machine.  ``-s`` shows it."""
    out = run(host, "time").stdout
    print(out)
    assert len(re.findall(r"^time \w+: [1-9]\d* ns a draw, 6 vertices$", out, re.M)) == 5


def test_the_v3d_is_given_fewer_tiles(tmp_path_factory):
    """Twelve small quads into 1920x1080, one job: the tiles the V3D is told to go through."""
    ak.require_metal()
    dylib = ak.patched_library(tmp_path_factory, "air_metal.c", tree_name="mesa-host-v3d")
    out = tmp_path_factory.mktemp("bounds-v3d")
    ak.cut_bitcode(ak.compile_metal(SHADERS.read_text(), out), out)
    program = ak.build_harness(dylib, out, HARNESS)
    clean = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}
    supertiles = {}
    for switch in ("on", "off"):
        done = subprocess.run(
            [str(program), "tiles", str(out), switch],
            capture_output=True,
            text=True,
            env={**clean, **ak.ALWAYS_ENV, "V3D_DEBUG": "cl"},
            timeout=300,
            check=False,
        )
        assert done.returncode == 0, done.stderr[-3000:]
        said = done.stdout + done.stderr
        assert f"narrowed {12 if switch == 'on' else 0} of" in said
        assert said.count("MULTICORE_RENDERING_SUPERTILE_CFG") == 1  # one job
        supertiles[switch] = len(re.findall(r"SUPERTILE_COORDS$", said, re.M))

    # 20 by 12 of three tiles by two, and the two of them that the quads are in
    assert supertiles == {"on": 2, "off": 240}


def test_both_copies_of_the_header_are_the_same():
    copies = [ak.ROOT / "tools" / "gpu" / folder / "air_metal.h" for folder in ("air", "metal")]
    assert copies[0].read_bytes() == copies[1].read_bytes()
