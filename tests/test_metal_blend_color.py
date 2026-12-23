"""The blend colour (-setBlendColorRed:green:blue:alpha:) and the four factors that read it.

The driver dropped the colour and its compiler library refused MTLBlendFactorBlendColor,
OneMinusBlendColor, BlendAlpha and OneMinusBlendAlpha. The colour is the encoder's: 0 when it
starts, recorded with each draw, so several values in one pass each reach their own draws.

Each test writes a list of steps (tests/metal_steps_host.m) and works out, in Python, what Metal's
equation leaves in the target. The list runs through ``DtvMetalDevice.m`` over softpipe and on this
Mac's own GPU, and both must give those texels: exactly in a float target, whose values here are
sums of powers of two, and within one step in an 8-bit one, where the rounding is the GPU's.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import itertools
import random
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

RGBA8, BGRA8, RGBA16F, RGBA32F = 70, 80, 115, 125
UNORM = (RGBA8, BGRA8)
TEXEL = {RGBA8: 4, BGRA8: 4, RGBA16F: 8, RGBA32F: 16}
ZERO, ONE, SOURCE_COLOR, SOURCE_ALPHA = 0, 1, 2, 4
BLEND_COLOR, INV_BLEND_COLOR, BLEND_ALPHA, INV_BLEND_ALPHA = 11, 12, 13, 14
BLEND_FACTORS = (BLEND_COLOR, INV_BLEND_COLOR, BLEND_ALPHA, INV_BLEND_ALPHA)
ADD, REVERSE_SUBTRACT = 0, 2
SIZE = 4

Color = tuple[float, float, float, float]
# source RGB, destination RGB, operation, source alpha, destination alpha, operation
Equation = tuple[int, int, int, int, int, int]

SOURCE: Color = (0.75, 0.25, 0.5, 0.5)
DESTINATION: Color = (0.25, 0.5, 1.0, 0.75)
BLEND: Color = (0.5, 0.25, 0.125, 0.75)
BLACK: Color = (0.0, 0.0, 0.0, 0.0)


def factor(which: int, channel: int, source: Color, blend: Color) -> float:
    return {
        ZERO: 0.0,
        ONE: 1.0,
        SOURCE_COLOR: source[channel],
        SOURCE_ALPHA: source[3],
        BLEND_COLOR: blend[channel],
        INV_BLEND_COLOR: 1.0 - blend[channel],
        BLEND_ALPHA: blend[3],
        INV_BLEND_ALPHA: 1.0 - blend[3],
    }[which]


def clamped(color: Color, pixel_format: int) -> Color:
    if pixel_format not in UNORM:
        return color
    red, green, blue, alpha = (min(max(value, 0.0), 1.0) for value in color)
    return (red, green, blue, alpha)


def blended(
    pixel_format: int, equation: Equation, source: Color, destination: Color, blend: Color
) -> Color:
    """Metal's equation; a normalised target clamps what enters it and what leaves."""
    source, blend = clamped(source, pixel_format), clamped(blend, pixel_format)
    out = []
    for channel in range(4):
        by_source, by_destination, operation = equation[3:] if channel == 3 else equation[:3]
        a = source[channel] * factor(by_source, channel, source, blend)
        b = destination[channel] * factor(by_destination, channel, source, blend)
        out.append(a + b if operation == ADD else b - a)
    return clamped((out[0], out[1], out[2], out[3]), pixel_format)


def texel(pixel_format: int, data: bytes) -> list[float]:
    if pixel_format == RGBA32F:
        return list(struct.unpack("<4f", data))
    if pixel_format == RGBA16F:
        return list(struct.unpack("<4e", data))
    red, green, blue, alpha = data if pixel_format == RGBA8 else (*data[2::-1], data[3])
    return [red / 255, green / 255, blue / 255, alpha / 255]


class Drawing:
    """Steps that draw into targets, and the colour each must end with."""

    def __init__(self, pixel_format: int):
        self.pixel_format = pixel_format
        self.lines: list[str] = []
        self.targets: dict[str, Color] = {}
        self.equations: dict[Equation, str] = {}
        self.now = ""
        self.blend = BLACK

    def target(self) -> str:
        name = f"t{len(self.targets)}"
        self.targets[name] = BLACK
        self.lines.append(f"tex {name} {self.pixel_format} {SIZE} {SIZE} 1 1 1")
        return name

    def begin(self, target: str, clear: Color | None = None) -> None:
        self.now, self.blend = target, BLACK
        self.lines.append(f"pass {target}" + "".join(f" {value}" for value in clear or ()))
        if clear is not None:
            self.targets[target] = clear

    def set_blend(self, color: Color) -> None:
        self.blend = color
        self.lines.append("color " + " ".join(map(str, color)))

    def draw(self, equation: Equation, source: Color = SOURCE) -> None:
        if equation not in self.equations:
            name = self.equations[equation] = f"p{len(self.equations)}"
            self.lines.insert(0, f"pipe {name} {self.pixel_format} " + " ".join(map(str, equation)))
        self.lines.append(f"draw {self.equations[equation]} " + " ".join(map(str, source)))
        self.targets[self.now] = blended(
            self.pixel_format, equation, source, self.targets[self.now], self.blend
        )

    def end(self) -> None:
        self.lines.append("end")

    def check(self, runner: ms.Runner, tmp_path: Path) -> None:
        size = TEXEL[self.pixel_format]
        steps = [*self.lines, "commit"]
        for name in self.targets:
            steps.append(f"buf b{name} {bytes(SIZE * SIZE * size).hex()}")
            steps.append(f"get {name} 0 0 0 0 {SIZE} {SIZE} {SIZE * size} b{name} 0")
            steps.append(f"dump b{name}")
        outcome = runner.run(steps, tmp_path)
        assert not outcome.refusals, outcome.refusals
        # one draw a target in the 8-bit cases, so one rounding
        near = 1 / 255 + 1e-6 if self.pixel_format in UNORM else 0.0
        for name, want in self.targets.items():
            data = outcome.dumps[f"b{name}"]
            for at in range(0, len(data), size):
                got = texel(self.pixel_format, data[at : at + size])
                assert all(abs(a - b) <= near for a, b in zip(got, want, strict=True)), (
                    f"{name}, texel {at // size}: {got}, not {list(want)}"
                )


@pytest.fixture(scope="module")
def runners(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("metal_blend_color")
    shaders = ms.build_shaders(out)
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    driver = ms.build_driver(out, shaders)
    return {
        "driver": driver,
        "softpipe": ms.with_library(driver, library, RWA_SOFTWARE="1"),
        "mac": ms.build_reference(out, shaders),
    }


@pytest.fixture(params=("softpipe", "mac"))
def runner(request: pytest.FixtureRequest, runners: dict[str, ms.Runner]) -> ms.Runner:
    return runners[request.param]


@pytest.mark.parametrize("pixel_format", TEXEL)
def test_each_factor_on_each_side(runner: ms.Runner, tmp_path: Path, pixel_format: int) -> None:
    """The four factors for the source and the destination, of the colour and of the alpha: a target
    and a pass for each, all in one command buffer."""
    drawing = Drawing(pixel_format)
    for which in BLEND_FACTORS:
        for equation in (
            (which, ZERO, ADD, ONE, ZERO, ADD),
            (ZERO, which, ADD, ONE, ZERO, ADD),
            (ONE, ZERO, ADD, which, ZERO, ADD),
            (ONE, ZERO, ADD, ZERO, which, ADD),
        ):
            drawing.begin(drawing.target(), DESTINATION)
            drawing.set_blend(BLEND)
            drawing.draw(equation)
            drawing.end()
    drawing.check(runner, tmp_path)


@pytest.mark.parametrize("pixel_format", (BGRA8, RGBA16F))
def test_both_sides_at_once(runner: ms.Runner, tmp_path: Path, pixel_format: int) -> None:
    """Every pair of the four, with another operation for the alpha."""
    drawing = Drawing(pixel_format)
    for a, b in itertools.product(BLEND_FACTORS, repeat=2):
        drawing.begin(drawing.target(), DESTINATION)
        drawing.set_blend(BLEND)
        drawing.draw((a, b, ADD, b, a, REVERSE_SUBTRACT))
        drawing.end()
    drawing.check(runner, tmp_path)


@pytest.mark.parametrize("pixel_format", (BGRA8, RGBA16F))
def test_a_colour_beyond_one(runner: ms.Runner, tmp_path: Path, pixel_format: int) -> None:
    """A float target takes it as it is and a normalised one clamps it."""
    drawing = Drawing(pixel_format)
    for which in BLEND_FACTORS:
        drawing.begin(drawing.target(), DESTINATION)
        drawing.set_blend((2.0, -1.0, 0.5, 1.5))
        drawing.draw((which, ONE, ADD, which, ONE, ADD), (0.25, 0.25, 0.5, 0.125))
        drawing.end()
    drawing.check(runner, tmp_path)


def test_the_colour_goes_with_the_draw_and_the_encoder(runner: ms.Runner, tmp_path: Path) -> None:
    """Colours changed between the draws of a pass, a draw that keeps the last one, and an encoder
    that sets none after one that did, in the same command buffer and in the next."""
    take: Equation = (BLEND_COLOR, ONE, ADD, BLEND_ALPHA, ONE, ADD)
    drawing = Drawing(RGBA16F)
    first, second, third = drawing.target(), drawing.target(), drawing.target()
    drawing.begin(first, BLACK)
    drawing.draw(take)
    drawing.set_blend((1.0, 0.0, 0.0, 0.25))
    drawing.draw(take)
    drawing.set_blend((0.0, 0.5, 0.0, 0.5))
    drawing.draw(take)
    drawing.draw(take)
    drawing.set_blend((0.0, 0.0, 0.25, 1.0))
    drawing.end()
    drawing.begin(second, DESTINATION)
    drawing.draw(take)
    drawing.draw((ZERO, INV_BLEND_ALPHA, ADD, ZERO, INV_BLEND_COLOR, ADD))
    drawing.end()
    drawing.lines.append("commit")
    drawing.begin(third, DESTINATION)
    drawing.draw(take)
    drawing.end()
    drawing.begin(first)
    drawing.set_blend(BLEND)
    drawing.draw(take)
    drawing.end()
    assert drawing.targets[second] == drawing.targets[third] == DESTINATION
    drawing.check(runner, tmp_path)


@pytest.mark.parametrize("seed", range(3))
def test_any_order_of_colours_and_draws(runner: ms.Runner, tmp_path: Path, seed: int) -> None:
    """Values in eighths and two draws at most from each clear, so a half float holds the sums."""
    choose = random.Random(seed)
    factors = (ZERO, ONE, SOURCE_COLOR, SOURCE_ALPHA, *BLEND_FACTORS)

    def color() -> Color:
        red, green, blue, alpha = (choose.randint(0, 8) / 8 for _ in range(4))
        return (red, green, blue, alpha)

    drawing = Drawing(RGBA32F)
    for _ in range(12):
        drawing.begin(drawing.target(), color())
        for _ in range(2):
            if choose.random() < 0.7:
                drawing.set_blend(color())
            pick = [choose.choice(factors) for _ in range(4)]
            operations = [choose.choice((ADD, REVERSE_SUBTRACT)) for _ in range(2)]
            drawing.draw(
                (pick[0], pick[1], operations[0], pick[2], pick[3], operations[1]), color()
            )
        drawing.end()
        if choose.random() < 0.3:
            drawing.lines.append("commit")
    drawing.check(runner, tmp_path)


def test_the_v3d_driver_takes_the_factors(
    runners: dict[str, ms.Runner], tmp_path_factory: pytest.TempPathFactory, tmp_path: Path
) -> None:
    """The fake kernel runs no shader, so this says only that Mesa's v3d driver makes the pipelines
    and submits the draws."""
    library = ak.patched_library(tmp_path_factory, "air_metal.c", tree_name="mesa-host-v3d")
    drawing = Drawing(BGRA8)
    drawing.begin(drawing.target(), DESTINATION)
    drawing.set_blend(BLEND)
    for a, b in itertools.product(BLEND_FACTORS, repeat=2):
        drawing.draw((a, b, ADD, b, a, ADD))
    drawing.end()
    outcome = ms.with_library(runners["driver"], library).run([*drawing.lines, "commit"], tmp_path)
    assert outcome.commits == ["ok"] and not outcome.refusals, outcome.log
    assert "fail" not in outcome.log and "refuse" not in outcome.log, outcome.log
