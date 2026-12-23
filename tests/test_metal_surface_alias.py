"""Two textures of one surface: what is drawn through the first is what the second shows.

The driver draws into a copy of an IOSurface and writes it back at the end of the command buffer.
A second texture of the surface is a copy of its own: when it was read later in the same command
buffer, it showed the surface as it was before the drawing. (Project Malum had the same fault with
other causes and mended it in 07dc61b.) The driver now writes the first back before it takes the
second in.

Each case runs through ``DtvMetalDevice.m`` over softpipe, in each of the ways the driver runs
command buffers (boot-args ``dtvmetal_async`` and ``dtvmetal_fence``), and on this Mac's GPU. The
steps are those of ``tests/metal_steps_host.m``.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import dataclasses
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

pytestmark = ms.needs_mac

BGRA8, RGBA8 = 80, 70
USAGE = 1 | 2 | 4 | 16  # read, write, render target, views
WIDTH, HEIGHT = 13, 7
SURFACE_FORMAT = 0x42475241  # 'BGRA'

SHADERS = (
    ms.SHADERS
    + """
kernel void look(texture2d<float> t [[texture(0)]], device uint4 *out [[buffer(0)]],
                 uint2 p [[thread_position_in_grid]])
{
    out[p.y * t.get_width() + p.x] = uint4(round(t.read(p) * 255));
}

kernel void paint(texture2d<float, access::write> t [[texture(0)]],
                  constant uint4 &color [[buffer(0)]], uint2 p [[thread_position_in_grid]])
{
    t.write(float4(color) / 255, p);
}

fragment float4 copy(Corner in [[stage_in]], texture2d<float> t [[texture(0)]])
{
    return t.read(uint2(in.position.xy));
}
"""
)
GREY, RED, BLUE = (102, 102, 102, 255), (255, 51, 0, 204), (0, 51, 255, 153)
SETUP = [
    f"surface s {SURFACE_FORMAT} {WIDTH} {HEIGHT} 4",
    f"surfput s {(bytes(GREY) * WIDTH * HEIGHT).hex()}",
    f"onsurf a s {BGRA8} {USAGE}",
    f"onsurf b s {BGRA8} {USAGE}",
    f"pipe flat {BGRA8} 1 0 0 1 0 0",
    f"shade copy {BGRA8} copy",
    f"shade copy_rgba {RGBA8} copy",
    "kernel look look",
    "kernel paint paint",
]
TEXELS = WIDTH * HEIGHT
ROW = 256


def floats(color: tuple[int, ...]) -> str:
    return " ".join(repr(value / 255) for value in color)


class Script:
    def __init__(self) -> None:
        self.lines = list(SETUP)
        self.expected: dict[str, bytes] = {}
        self.count = 0

    def buffer(self, content: bytes) -> str:
        self.count += 1
        self.lines.append(f"buf b{self.count} {content.hex()}")
        return f"b{self.count}"

    def result(self, expected: bytes) -> str:
        name = self.buffer(b"\xee" * len(expected))
        self.expected[name] = expected
        return name

    def write(self, how: str, texture: str, color: tuple[int, int, int, int]) -> None:
        """All of the texture in one colour."""
        if how == "a pass":
            self.lines += [f"pass {texture}", f"draw flat {floats(color)}", "end"]
        elif how == "a clear":
            self.lines += [f"pass {texture} {floats(color)}", "end"]
        elif how == "a kernel":
            info = self.buffer(struct.pack("<4I", *color))
            self.lines.append(f"run paint {WIDTH} {HEIGHT} 1 t:{texture} b:{info}")
        else:
            red, green, blue, alpha = color
            texels = bytes((blue, green, red, alpha)) * WIDTH
            rows = (texels + bytes(ROW - len(texels))) * HEIGHT
            self.lines.append(
                f"b2t {self.buffer(rows)} 0 {ROW} {texture} 0 0 0 0 {WIDTH} {HEIGHT} -"
            )

    def read(self, how: str, texture: str, color: tuple[int, int, int, int]) -> None:
        """All of the texture has to be of that colour."""
        if how == "a kernel":
            out = self.result(struct.pack("<4I", *color) * TEXELS)
            self.lines.append(f"run look {WIDTH} {HEIGHT} 1 t:{texture} b:{out}")
        elif how == "a pass":
            self.count += 1
            seen = f"seen{self.count}"
            self.lines += [
                f"tex {seen} {RGBA8} {WIDTH} {HEIGHT} 1 1 1",
                f"pass {seen}",
                f"bind {texture}",
                f"draw copy_rgba {floats(color)}",
                "end",
            ]
            self.look_at(seen, bytes(color))
        else:
            red, green, blue, alpha = color
            self.look_at(texture, bytes((blue, green, red, alpha)))

    def look_at(self, texture: str, texel: bytes) -> None:
        out = self.result(texel * TEXELS)
        self.lines.append(f"t2b {texture} 0 0 0 0 {WIDTH} {HEIGHT} {out} 0 {WIDTH * 4} -")

    def surface(self, color: tuple[int, int, int, int]) -> None:
        """What the surface itself holds, once the command buffers have ended."""
        red, green, blue, alpha = color
        out = self.result(bytes((blue, green, red, alpha)) * TEXELS)
        self.lines.append(f"surfget s {out}")

    def check(self, runner: ms.Runner, tmp_path: Path) -> ms.Outcome:
        outcome = runner.run([*self.lines, *(f"dump {b}" for b in self.expected)], tmp_path)
        assert set(outcome.commits) == {"ok"}, outcome.log
        for name, want in self.expected.items():
            got = outcome.dumps[name]
            step = [x for x in self.lines if name in x.replace(":", " ").split()][-1]
            assert got == want, f"{step}: {got[:16].hex()} and not {want[:16].hex()}\n{outcome.log}"
        return outcome


MODES = {
    "at-the-commit": {},
    "async": {"TEST_BOOT_ARGS": "dtvmetal_async=1"},
    "async2": {"TEST_BOOT_ARGS": "dtvmetal_async=2"},
    "fence": {"TEST_BOOT_ARGS": "dtvmetal_async=1 dtvmetal_fence=1", "TEST_QUEUE": "1"},
}


@pytest.fixture(scope="module")
def builds(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("metal_surface_alias")
    shaders = ms.build_shaders(out, SHADERS)
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    driver = ms.with_library(ms.build_driver(out, shaders), library, RWA_SOFTWARE="1")
    made = {
        mode: dataclasses.replace(driver, env={**driver.env, **env}) for mode, env in MODES.items()
    }
    return {**made, "mac": ms.build_reference(out, shaders)}


@pytest.fixture(params=[*MODES, "mac"])
def runner(request: pytest.FixtureRequest, builds: dict[str, ms.Runner]) -> ms.Runner:
    return builds[request.param]


WRITERS = ("a pass", "a clear", "a kernel", "a blit")
READERS = ("a kernel", "a pass", "a blit")
each_pair = pytest.mark.parametrize(
    "writer, reader",
    [(w, r) for w in WRITERS for r in READERS],
    ids=lambda how: how.removeprefix("a "),
)


@each_pair
def test_in_one_command_buffer(runner: ms.Runner, tmp_path: Path, writer: str, reader: str) -> None:
    """The second is read before too, so that its copy is one that was right."""
    script = Script()
    script.read(reader, "b", GREY)
    script.write(writer, "a", RED)
    script.read(reader, "b", RED)
    script.lines.append("commit")
    script.surface(RED)
    script.check(runner, tmp_path)


@each_pair
def test_in_two_command_buffers_of_a_queue(
    runner: ms.Runner, tmp_path: Path, writer: str, reader: str
) -> None:
    """Nobody waits for the first before the second is committed."""
    script = Script()
    script.read(reader, "b", GREY)
    script.write(writer, "a", RED)
    script.lines.append("send")
    script.read(reader, "b", RED)
    script.write(writer, "b", BLUE)
    script.lines.append("send")
    script.read(reader, "a", BLUE)
    script.lines.append("commit")
    script.surface(BLUE)
    script.check(runner, tmp_path)


def test_back_and_forth(runner: ms.Runner, tmp_path: Path) -> None:
    """Each texture shows the other's drawing, however often that changes in a command buffer."""
    script = Script()
    colors = [(255, 51 * n, 102, 255) for n in range(4)]
    for n, color in enumerate(colors):
        drawn, seen = ("a", "b") if n % 2 == 0 else ("b", "a")
        script.write(WRITERS[n], drawn, color)
        for how in READERS:
            script.read(how, seen, color)
        script.read("a kernel", drawn, color)
    script.lines.append("commit")
    script.surface(colors[-1])
    script.check(runner, tmp_path)


def test_the_second_draws_after_it_read(runner: ms.Runner, tmp_path: Path) -> None:
    """What the first drew does not come back over what the second drew since."""
    script = Script()
    script.write("a pass", "a", RED)
    script.read("a kernel", "b", RED)
    script.write("a pass", "b", BLUE)
    script.read("a kernel", "b", BLUE)
    script.read("a pass", "b", BLUE)
    script.lines.append("commit")
    script.surface(BLUE)
    script.check(runner, tmp_path)


def test_a_pass_that_loads_what_the_other_drew(runner: ms.Runner, tmp_path: Path) -> None:
    """A part of each: what the first drew stays beside what is copied into the second."""
    script = Script()
    script.write("a pass", "a", RED)
    row = bytes((BLUE[2], BLUE[1], BLUE[0], BLUE[3])) * 4
    source = script.buffer((row + bytes(ROW - len(row))) * 2)
    script.lines += [f"b2t {source} 0 {ROW} b 0 0 3 2 4 2 -", "commit"]
    red = bytes((RED[2], RED[1], RED[0], RED[3]))
    want = bytearray(red * TEXELS)
    for y in (2, 3):
        want[(y * WIDTH + 3) * 4 : (y * WIDTH + 7) * 4] = row
    out = script.result(bytes(want))
    script.lines.append(f"surfget s {out}")
    script.check(runner, tmp_path)


def test_through_views(runner: ms.Runner, tmp_path: Path) -> None:
    """A view of each texture instead of the texture."""
    script = Script()
    script.lines += [f"view va a {BGRA8} 2 0 1 0 1", f"view vb b {BGRA8} 2 0 1 0 1"]
    script.read("a kernel", "vb", GREY)
    script.write("a pass", "va", RED)
    script.read("a pass", "vb", RED)
    script.read("a kernel", "vb", RED)
    script.write("a kernel", "vb", BLUE)
    script.read("a kernel", "va", BLUE)
    script.lines.append("commit")
    script.surface(BLUE)
    script.check(runner, tmp_path)


def test_two_textures_on_a_buffer(runner: ms.Runner, tmp_path: Path) -> None:
    """The same of a buffer's bytes, which a texture on them is a copy of too."""
    script = Script()
    texel = bytes((GREY[2], GREY[1], GREY[0], GREY[3]))
    under = script.buffer((texel * WIDTH + bytes(ROW - WIDTH * 4)) * HEIGHT)
    for name in ("c", "d"):
        script.lines.append(f"onbuf {name} {under} {BGRA8} {WIDTH} {HEIGHT} 0 {ROW} {USAGE & ~2}")
    script.read("a kernel", "d", GREY)
    script.write("a pass", "c", RED)
    script.read("a kernel", "d", RED)
    script.read("a pass", "d", RED)
    script.lines.append("commit")
    script.check(runner, tmp_path)


SAID = "drew into a surface through one texture and goes on with another"


@pytest.mark.parametrize("mode", MODES)
def test_who_uses_one_texture_pays_nothing(
    builds: dict[str, ms.Runner], tmp_path: Path, mode: str
) -> None:
    """Nothing is written back before the end of the run for a surface with one texture, nor for
    two surfaces; the driver says when it does."""
    script = Script()
    script.lines += [f"surface s2 {SURFACE_FORMAT} {WIDTH} {HEIGHT} 4", f"onsurf z s2 {BGRA8} 7"]
    script.write("a pass", "a", RED)
    script.write("a pass", "z", BLUE)
    script.read("a kernel", "a", RED)
    script.read("a kernel", "z", BLUE)
    script.write("a kernel", "a", BLUE)
    script.read("a pass", "a", BLUE)
    script.lines.append("commit")
    script.surface(BLUE)
    log = script.check(builds[mode], tmp_path).log
    assert SAID not in log
    if mode == "fence":
        assert "dtvmetal_fence=1: the next command buffer is encoded" in log
    script.write("a pass", "a", RED)
    script.read("a kernel", "b", RED)
    script.lines.append("commit")
    assert SAID in script.check(builds[mode], tmp_path).log
