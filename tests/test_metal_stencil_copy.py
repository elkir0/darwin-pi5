"""Copies of depth and stencil textures, against what Metal does on this Mac's own GPU.

A texel of Depth32Float_Stencil8 holds a depth and a stencil, and Metal's rows hold one of them:
4 bytes a texel for the depth, 1 for the stencil, which MTLBlitOptionStencilFromDepthStencil asks
for. The driver ignored the option and moved Mesa's packed texels, 8 bytes each for
Depth32Float_Stencil8 and 4 for the Stencil8 of a V3D, which has to be S8_UINT_Z24
(``RWA_NO_STENCIL8=1`` makes softpipe do the same).

``Script`` writes a list of steps and keeps, in Python, the bytes they must leave. The list runs
through ``DtvMetalDevice.m`` over softpipe, over Mesa's v3d driver (the processor makes these
copies there too, out of tiled memory, so the fake kernel is enough), and on this Mac's GPU: each
must leave the bytes ``Script`` says.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import random
import struct
from dataclasses import dataclass
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

DEPTH16, DEPTH32, STENCIL8, DEPTH32_STENCIL8 = 250, 252, 253, 260
FORMATS = {
    DEPTH16: {"depth": 2},
    DEPTH32: {"depth": 4},
    STENCIL8: {"stencil": 1},
    DEPTH32_STENCIL8: {"depth": 4, "stencil": 1},
}
DEPTH_OPTION, STENCIL_OPTION = 1, 2
WIDTHS = (1, 3, 84, 131)


@dataclass(frozen=True)
class Region:
    x: int
    y: int
    width: int
    height: int

    def __str__(self) -> str:
        return f"{self.x} {self.y} {self.width} {self.height}"


class Texture:
    """The bytes of each aspect of each level and slice, rows packed."""

    def __init__(self, pixel_format: int, width: int, height: int, levels: int, slices: int):
        self.texel = FORMATS[pixel_format]
        self.size = [(max(width >> i, 1), max(height >> i, 1)) for i in range(levels)]
        self.slices = slices
        self.bytes = {
            (aspect, level, piece): bytearray(w * h * texel)
            for aspect, texel in self.texel.items()
            for level, (w, h) in enumerate(self.size)
            for piece in range(slices)
        }

    def copied(self, options: int) -> str:
        """The aspect a copy with these options moves, as an M4 has it."""
        if len(self.texel) == 1:
            return next(iter(self.texel))
        return "stencil" if options & STENCIL_OPTION else "depth"

    def whole(self, level: int = 0) -> Region:
        return Region(0, 0, *self.size[level])

    def rows(self, aspect: str, level: int, piece: int, region: Region) -> list[slice]:
        texel, width = self.texel[aspect], self.size[level][0]
        return [
            slice(
                (y * width + region.x) * texel,
                (y * width + region.x + region.width) * texel,
            )
            for y in range(region.y, region.y + region.height)
        ]


class Script:
    """Steps for tests/metal_steps_host.m, and the bytes they must leave."""

    def __init__(self, seed: object):
        self.random = random.Random(str(seed))
        self.lines: list[str] = []
        self.textures: dict[str, Texture] = {}
        self.buffers: dict[str, bytearray] = {}
        self.pending = False
        self.commits = 0

    def texture(
        self, pixel_format: int, width: int, height: int, levels: int = 1, slices: int = 1
    ) -> str:
        """A texture with every aspect of every level filled, so nothing undefined is compared."""
        name = f"t{len(self.textures)}"
        texture = self.textures[name] = Texture(pixel_format, width, height, levels, slices)
        self.lines.append(f"tex {name} {pixel_format} {width} {height} {levels} {slices} 1")
        for aspect, level, piece in texture.bytes:
            options = {"depth": DEPTH_OPTION, "stencil": STENCIL_OPTION}[aspect]
            self.fill(name, options, level=level, piece=piece)
        return name

    def texels(self, texel: int, count: int) -> bytes:
        if texel != 4:
            return self.random.randbytes(texel * count)
        special = (0.0, 1.0, -1.5, 1e9, 1e-40, float("inf"), float("nan"))
        return b"".join(
            struct.pack(
                "<f",
                self.random.choice(special) if self.random.random() < 0.1 else self.random.random(),
            )
            for _ in range(count)
        )

    def buffer(self, size: int, texel: int | None = None) -> str:
        """A buffer of texels, or of noise that a copy must leave where it writes nothing."""
        name = f"b{len(self.buffers)}"
        data = self.texels(texel, size // texel) if texel else self.random.randbytes(size)
        self.buffers[name] = bytearray(data)
        self.lines.append(f"buf {name} {data.hex()}")
        return name

    def _shape(
        self, name: str, aspect: str, region: Region, padding: int, texels_in: int
    ) -> tuple[int, int, int]:
        """Bytes a row, the offset and the length of a buffer for `region`; rows `padding` texels
        longer than the region, `texels_in` texels before the first. The buffer ends with the last
        texel, as Metal allows, or two after it."""
        texel = self.textures[name].texel[aspect]
        row = (region.width + padding) * texel
        last = texels_in * texel + row * (region.height - 1) + region.width * texel
        return row, texels_in * texel, last + self.random.choice((0, 2)) * texel

    def fill(
        self,
        name: str,
        options: int | None,
        region: Region | None = None,
        level: int = 0,
        piece: int = 0,
        padding: int = 0,
        texels_in: int = 0,
        processor: bool = False,
    ) -> None:
        """Texels from a new buffer into the texture, by a blit or by -replaceRegion:."""
        texture = self.textures[name]
        region = region or texture.whole(level)
        aspect = texture.copied(options or 0)
        texel = texture.texel[aspect]
        row, offset, size = self._shape(name, aspect, region, padding, texels_in)
        source = self.buffer(size, texel)
        if processor:
            self.finish()
            self.lines.append(f"replace {name} {level} {piece} {region} {row} {source} {offset}")
        else:
            option = "-" if options is None else options
            self.lines.append(
                f"b2t {source} {offset} {row} {name} {piece} {level} {region} {option}"
            )
            self.pending = True
        for y, at in enumerate(texture.rows(aspect, level, piece, region)):
            start = offset + y * row
            texture.bytes[aspect, level, piece][at] = self.buffers[source][
                start : start + region.width * texel
            ]

    def look(
        self,
        name: str,
        options: int | None,
        region: Region | None = None,
        level: int = 0,
        piece: int = 0,
        padding: int = 0,
        texels_in: int = 0,
        processor: bool = False,
    ) -> None:
        """Texels of the texture into a new buffer, by a blit or by -getBytes:."""
        texture = self.textures[name]
        region = region or texture.whole(level)
        aspect = texture.copied(options or 0)
        row, offset, size = self._shape(name, aspect, region, padding, texels_in)
        into = self.buffer(size)
        if processor:
            self.finish()
            self.lines.append(f"get {name} {level} {piece} {region} {row} {into} {offset}")
        else:
            option = "-" if options is None else options
            self.lines.append(f"t2b {name} {piece} {level} {region} {into} {offset} {row} {option}")
            self.pending = True
        for y, at in enumerate(texture.rows(aspect, level, piece, region)):
            values = texture.bytes[aspect, level, piece][at]
            start = offset + y * row
            self.buffers[into][start : start + len(values)] = values

    def look_at_all(self, name: str) -> None:
        for aspect, level, piece in self.textures[name].bytes:
            self.look(name, {"depth": 0, "stencil": STENCIL_OPTION}[aspect], None, level, piece)

    def copy(
        self,
        source: str,
        into: str,
        region: Region,
        at: tuple[int, int],
        options: int | None = None,
        source_at: tuple[int, int] = (0, 0),
        into_at: tuple[int, int] = (0, 0),
    ) -> None:
        """Texture to texture, (level, slice) of each: every aspect, whatever the options say."""
        level, piece = source_at
        to_level, to_piece = into_at
        option = "-" if options is None else options
        self.lines.append(
            f"t2t {source} {piece} {level} {region} {into} {to_piece} {to_level} "
            f"{at[0]} {at[1]} {option}"
        )
        self.pending = True
        there = Region(*at, region.width, region.height)
        a, b = self.textures[source], self.textures[into]
        for aspect in a.texel:
            before = [
                bytes(a.bytes[aspect, level, piece][row])
                for row in a.rows(aspect, level, piece, region)
            ]
            for values, row in zip(before, b.rows(aspect, to_level, to_piece, there), strict=True):
                b.bytes[aspect, to_level, to_piece][row] = values

    def finish(self) -> None:
        if self.pending:
            self.lines.append("commit")
            self.commits += 1
            self.pending = False

    def check(self, runner: ms.Runner, tmp_path: Path) -> None:
        self.finish()
        outcome = runner.run([*self.lines, *(f"dump {name}" for name in self.buffers)], tmp_path)
        assert outcome.commits == ["ok"] * self.commits, outcome.log
        for name, want in self.buffers.items():
            got = outcome.dumps[name]
            step = next(
                (line for line in self.lines if f" {name} " in line and not line.startswith("buf")),
                "",
            )
            wrong = [i for i, value in enumerate(want) if got[i] != value]
            assert not wrong, f"{step}: byte {wrong[0]} of {len(want)}, and {len(wrong)} in all"


@pytest.fixture(scope="module")
def runners(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("metal_stencil_copy")
    shaders = ms.build_shaders(out)
    return {"driver": ms.build_driver(out, shaders), "mac": ms.build_reference(out, shaders)}


def driver(
    which: str, runners: dict[str, ms.Runner], tmp_path_factory: pytest.TempPathFactory
) -> ms.Runner:
    if which == "v3d":
        library = ak.patched_library(tmp_path_factory, "air_metal.c", tree_name="mesa-host-v3d")
        return ms.with_library(runners["driver"], library)
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    stand_in = {"RWA_NO_STENCIL8": "1"} if which == "softpipe-as-v3d" else {}
    return ms.with_library(runners["driver"], library, RWA_SOFTWARE="1", **stand_in)


DRIVERS = ("softpipe", "softpipe-as-v3d", "v3d")


@pytest.fixture(params=(*DRIVERS, "mac"))
def runner(
    request: pytest.FixtureRequest,
    runners: dict[str, ms.Runner],
    tmp_path_factory: pytest.TempPathFactory,
) -> ms.Runner:
    if request.param == "mac":
        return runners["mac"]
    return driver(request.param, runners, tmp_path_factory)


@pytest.mark.parametrize("pixel_format", FORMATS)
@pytest.mark.parametrize("width", WIDTHS)
def test_rows_hold_one_aspect(
    runner: ms.Runner, tmp_path: Path, width: int, pixel_format: int
) -> None:
    """Each option in both directions, whole and part, packed and padded rows; after each write
    both aspects are read, so the one not written is known to be kept."""
    script = Script((width, pixel_format))
    name = script.texture(pixel_format, width, 7)
    part = Region(width // 3, 2, max(width // 2, 1), 4)
    script.look_at_all(name)
    for options in (None, 0, DEPTH_OPTION, STENCIL_OPTION, DEPTH_OPTION | STENCIL_OPTION):
        for region, padding, texels_in in ((None, 0, 0), (None, 5, 4), (part, 0, 8), (part, 9, 0)):
            script.fill(name, options, region, padding=padding, texels_in=texels_in)
            script.look_at_all(name)
            script.look(name, options, region, padding=padding, texels_in=texels_in)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("pixel_format", FORMATS)
@pytest.mark.parametrize("width", WIDTHS)
def test_the_processor_moves_the_depth_or_the_only_aspect(
    runner: ms.Runner, tmp_path: Path, width: int, pixel_format: int
) -> None:
    script = Script(("processor", width, pixel_format))
    name = script.texture(pixel_format, width, 7)
    part = Region(width // 3, 2, max(width // 2, 1), 4)
    for region, padding in ((None, 0), (None, 5), (part, 0), (part, 9)):
        script.fill(name, None, region, padding=padding, processor=True)
        script.look_at_all(name)
        script.look(name, None, region, padding=padding, processor=True)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("pixel_format", FORMATS)
def test_each_level_and_slice_is_its_own(
    runner: ms.Runner, tmp_path: Path, pixel_format: int
) -> None:
    script = Script(("levels", pixel_format))
    name = script.texture(pixel_format, 84, 20, levels=4, slices=3)
    for level, piece in ((0, 2), (1, 0), (2, 1), (3, 2)):
        width, height = script.textures[name].size[level]
        part = Region(1, 1, width - 2, height - 1)
        for options in (DEPTH_OPTION, STENCIL_OPTION):
            script.fill(name, options, part, level, piece, padding=3)
            script.look(name, options, part, level, piece, padding=1)
        script.look_at_all(name)
        script.fill(name, None, part, level, piece, padding=2, processor=True)
        script.look(name, None, None, level, piece, processor=True)
    script.look_at_all(name)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("pixel_format", FORMATS)
def test_texture_to_texture_moves_both_aspects(
    runner: ms.Runner, tmp_path: Path, pixel_format: int
) -> None:
    script = Script(("textures", pixel_format))
    a = script.texture(pixel_format, 131, 24, levels=2, slices=2)
    b = script.texture(pixel_format, 84, 40, levels=2, slices=3)
    for options in (None, 0, DEPTH_OPTION, STENCIL_OPTION, DEPTH_OPTION | STENCIL_OPTION):
        script.copy(a, b, Region(3, 5, 61, 11), (17, 2), options)
        script.copy(a, b, Region(0, 1, 40, 9), (1, 7), options, (1, 1), (1, 2))
        script.look_at_all(b)
        script.fill(a, DEPTH_OPTION)
        script.fill(a, STENCIL_OPTION, level=1, piece=1)
    script.look_at_all(a)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("seed", range(4))
def test_any_order_of_copies(runner: ms.Runner, tmp_path: Path, seed: int) -> None:
    script = Script(("order", seed))
    choose = script.random
    names = [
        script.texture(
            pixel_format, choose.choice(WIDTHS), choose.randint(4, 40), slices=choose.randint(1, 2)
        )
        for pixel_format in (*FORMATS, DEPTH32_STENCIL8)
    ]
    for _ in range(80):
        name = choose.choice(names)
        texture = script.textures[name]
        width, height = texture.size[0]
        x, y = choose.randrange(width), choose.randrange(height)
        region = Region(x, y, choose.randint(1, width - x), choose.randint(1, height - y))
        piece = choose.randrange(texture.slices)
        options = choose.choice((None, 0, 1, 2, 3))
        where = (0, piece, choose.randint(0, 7), choose.randint(0, 5))
        what = choose.randrange(5)
        if what < 2:
            script.fill(name, options, region, *where)
        elif what < 4:
            script.look(name, options, region, *where)
        else:
            script.fill(name, None, region, *where, processor=True)
            script.look(name, None, region, *where, processor=True)
    for name in names:
        script.look_at_all(name)
    script.check(runner, tmp_path)


# softpipe has no 4 samples: a texture that asks for them is made with one
SAMPLES = {
    "samples": ("t2b m 0 0 0 0 4 4 b 0 16 0", "of 4 samples per texel"),
    "samples to write": ("b2t b 0 16 m 0 0 0 0 4 4 2", "of 4 samples per texel"),
    "samples by the processor": ("get m 0 0 0 0 4 4 16 b 0", "4 samples"),
}
REFUSALS = {
    "a region outside the level": ("b2t b 0 84 t 0 0 1 0 84 4 2", "of a level that is 84x8"),
    "a level there is not": ("t2b t 0 1 0 0 4 4 b 0 16 0", "level 1 of a texture with 1"),
    "a slice there is not": ("t2b t 1 0 0 0 4 4 b 0 16 0", "slice 1 of a texture with 1"),
    "a stencil row shorter than the region": ("b2t b 0 83 t 0 0 0 0 84 4 2", "83 bytes"),
    "a depth row shorter than the region": ("t2b t 0 0 0 0 84 1 b 0 335 0", "335 bytes"),
    "one byte past the buffer": ("t2b t 0 0 0 0 84 8 b 1 84 2", "of a buffer of 672"),
    "an offset past the buffer": ("b2t b 673 84 t 0 0 0 0 1 1 2", "of a buffer of 672"),
    "a region the processor asks for outside": ("replace t 0 0 0 1 84 8 336 b 0", "84x8"),
}


@pytest.mark.parametrize("which", DRIVERS)
def test_a_copy_that_does_not_fit_is_refused_by_name(
    runners: dict[str, ms.Runner],
    tmp_path_factory: pytest.TempPathFactory,
    tmp_path: Path,
    which: str,
) -> None:
    """The driver says why on its log, nothing moves, and the next copy runs. The last row of a
    buffer is the last a copy may touch: 84 stencils of 8 rows fill it."""
    refusals = {**REFUSALS, **(SAMPLES if which == "v3d" else {})}
    noise = random.Random(which).randbytes(84 * 8)
    steps = [
        f"tex t {DEPTH32_STENCIL8} 84 8 1 1 1",
        f"tex m {DEPTH32_STENCIL8} 84 8 1 1 4",
        f"buf b {noise.hex()}",
        f"buf after {bytes(84 * 8).hex()}",
        "b2t b 0 84 t 0 0 0 0 84 8 2",
        "commit",
    ]
    for step, _ in refusals.values():
        steps += [step, "commit"]
    steps += ["t2b t 0 0 0 0 84 8 after 0 84 2", "commit", "dump b", "dump after"]
    outcome = driver(which, runners, tmp_path_factory).run(steps, tmp_path)
    said = [line for line in outcome.log.splitlines() if "failed: " in line or " texels: " in line]
    assert len(said) == len(refusals), outcome.log
    for (name, (_, words)), line in zip(refusals.items(), said, strict=True):
        assert words in line, f"{name}: {line}"
    assert outcome.dumps == {"b": noise, "after": noise}
