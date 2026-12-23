"""Views of a part of a texture, against what Metal does on this Mac's own GPU.

``-newTextureViewWithPixelFormat:textureType:levels:slices:[swizzle:]`` viewed the whole texture
whatever it was asked: a bloom chain read level 0 for each of its levels, a cube's face was drawn
into face 0, and none of it was said.

``Script`` writes a list of steps (``tests/metal_steps_host.m``) and keeps, in Python, the texels
of the textures they work on: a view shares its parent's. The list runs through
``DtvMetalDevice.m`` over softpipe and on this Mac's GPU, and each must leave the bytes ``Script``
says; what the processor alone does also runs over Mesa's v3d driver, out of tiled memory.

softpipe took the first layer of a view of an array wrongly, so its library has patch 0029 in
(``tests/mesa_patched.py``).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import mesa_patched
from tests import metal_steps as ms

pytestmark = ms.needs_mac

RGBA8, RGBA8_SRGB, BGRA8, DEPTH32 = 70, 71, 80, 252
D1, D1_ARRAY, D2, D2_ARRAY, D2_MS, CUBE, CUBE_ARRAY, D3, D2_MS_ARRAY = range(9)
READ, WRITE, TARGET, VIEWED = 1, 2, 4, 16
ANY = READ | WRITE | TARGET | VIEWED
SHARED, PRIVATE = 0, 2
IDENTITY = (2, 3, 4, 5)

SHADERS = (
    ms.SHADERS
    + """
// every texel comes back as its four bytes; `i` is the width and height of what is read, the level
// of the view and its slice (or face, or face of a cube of an array)
constexpr sampler exact(coord::normalized, address::clamp_to_edge, filter::nearest,
                        mip_filter::nearest);

static uint4 bytes_of(float4 colour) { return uint4(round(colour * 255)); }

static float2 middle(uint2 p, uint4 i) { return (float2(p) + 0.5) / float2(i.xy); }

static float3 towards(uint2 p, uint4 i, uint face)
{
    float2 at = middle(p, i) * 2 - 1;
    float3 to[6] = {float3(1, -at.y, -at.x), float3(-1, -at.y, at.x), float3(at.x, 1, at.y),
                    float3(at.x, -1, -at.y), float3(at.x, -at.y, 1), float3(-at.x, -at.y, -1)};
    return to[face];
}

#define READ_KERNEL(name, type, value)                                                           \\
    kernel void name(type t [[texture(0)]], device uint4 *out [[buffer(0)]],                     \\
                     constant uint4 &i [[buffer(1)]], uint2 p [[thread_position_in_grid]])       \\
    {                                                                                            \\
        out[p.y * i.x + p.x] = value;                                                            \\
    }

READ_KERNEL(sample_2d, texture2d<float>, bytes_of(t.sample(exact, middle(p, i), level(i.z))))
READ_KERNEL(read_2d, texture2d<float>, bytes_of(t.read(p, i.z)))
READ_KERNEL(sample_2d_array, texture2d_array<float>,
            bytes_of(t.sample(exact, middle(p, i), i.w, level(i.z))))
READ_KERNEL(read_2d_array, texture2d_array<float>, bytes_of(t.read(p, i.w, i.z)))
READ_KERNEL(sample_cube, texturecube<float>,
            bytes_of(t.sample(exact, towards(p, i, i.w), level(i.z))))
READ_KERNEL(sample_cube_array, texturecube_array<float>,
            bytes_of(t.sample(exact, towards(p, i, i.w % 6), i.w / 6, level(i.z))))
READ_KERNEL(read_1d, texture1d<float>, bytes_of(t.read(p.x)))
READ_KERNEL(read_1d_array, texture1d_array<float>, bytes_of(t.read(p.x, i.w)))
READ_KERNEL(read_3d, texture3d<float>, bytes_of(t.read(uint3(p, i.w), i.z)))
READ_KERNEL(read_2d_ms, texture2d_ms<float>, bytes_of(t.read(p, 0)))
READ_KERNEL(read_2d_ms_array, texture2d_ms_array<float>, bytes_of(t.read(p, i.w, 0)))

// the size of the view at its level, and its levels, or its slices
READ_KERNEL(size_2d, texture2d<float>,
            uint4(t.get_width(i.z), t.get_height(i.z), t.get_num_mip_levels(), 1))
READ_KERNEL(size_2d_array, texture2d_array<float>,
            uint4(t.get_width(i.z), t.get_height(i.z), t.get_num_mip_levels(), t.get_array_size()))
READ_KERNEL(size_cube, texturecube<float>,
            uint4(t.get_width(i.z), t.get_height(i.z), t.get_num_mip_levels(), 1))
READ_KERNEL(size_cube_array, texturecube_array<float>,
            uint4(t.get_width(i.z), t.get_height(i.z), t.get_num_mip_levels(), t.get_array_size()))

struct One {
    texture2d<float> t [[id(0)]];
};

kernel void read_argument(constant One &one [[buffer(0)]], device uint4 *out [[buffer(1)]],
                          constant uint4 &i [[buffer(2)]], uint2 p [[thread_position_in_grid]])
{
    out[p.y * i.x + p.x] = bytes_of(one.t.read(p, i.z));
}

// `i` is what the texel at 0,0 gets, with the texel's place added
static float4 mark(uint2 p, uint4 i) { return float4(i.x + p.x, i.y + p.y, i.z, i.w) / 255; }

kernel void write_2d(texture2d<float, access::write> t [[texture(0)]],
                     constant uint4 &i [[buffer(0)]], uint2 p [[thread_position_in_grid]])
{
    t.write(mark(p, i), p);
}

kernel void write_2d_array(texture2d_array<float, access::write> t [[texture(0)]],
                           constant uint4 &i [[buffer(0)]], uint3 p [[thread_position_in_grid]])
{
    t.write(mark(p.xy, i + uint4(0, 0, 0, p.z)), p.xy, p.z);
}

kernel void write_cube(texturecube<float, access::write> t [[texture(0)]],
                       constant uint4 &i [[buffer(0)]], uint3 p [[thread_position_in_grid]])
{
    t.write(mark(p.xy, i + uint4(0, 0, 0, p.z)), p.xy, p.z);
}

kernel void write_3d(texture3d<float, access::write> t [[texture(0)]],
                     constant uint4 &i [[buffer(0)]], uint3 p [[thread_position_in_grid]])
{
    t.write(mark(p.xy, i + uint4(0, 0, 0, p.z)), p);
}

kernel void size_written(texture2d_array<float, access::write> t [[texture(0)]],
                         device uint4 *out [[buffer(0)]])
{
    out[0] = uint4(t.get_width(), t.get_height(), t.get_array_size(), 0);
}
"""
)
READERS = {
    D2: ("sample_2d", "read_2d"),
    D2_ARRAY: ("sample_2d_array", "read_2d_array"),
    CUBE: ("sample_cube",),
    CUBE_ARRAY: ("sample_cube_array",),
    D1: ("read_1d",),
    D1_ARRAY: ("read_1d_array",),
    D3: ("read_3d",),
    D2_MS: ("read_2d_ms",),
    D2_MS_ARRAY: ("read_2d_ms_array",),
}
SIZES = {
    D2: "size_2d",
    D2_ARRAY: "size_2d_array",
    CUBE: "size_cube",
    CUBE_ARRAY: "size_cube_array",
}


def faces(texture_type: int) -> int:
    return 6 if texture_type in (CUBE, CUBE_ARRAY) else 1


@dataclass
class Texture:
    """A texture, or a view of some of its levels and slices: the texels are shared."""

    name: str
    type: int
    base: tuple[int, int]  # the size of the first texture's level 0
    levels: int
    slices: int  # the faces of cubes counted
    texels: dict[tuple[int, int], bytearray] = field(repr=False)
    level: int = 0
    slice: int = 0

    def size(self, level: int = 0) -> tuple[int, int]:
        shift = self.level + level
        return max(self.base[0] >> shift, 1), max(self.base[1] >> shift, 1)

    def at(self, level: int, piece: int = 0) -> bytearray:
        assert level < self.levels and piece < self.slices
        return self.texels[self.level + level, self.slice + piece]


def pattern(width: int, height: int, level: int, piece: int, salt: int = 0) -> bytearray:
    """Texels no two of which are the same, in a level, across levels or across slices."""
    return bytearray(
        value & 0xFF
        for y in range(height)
        for x in range(width)
        for value in (x * 7 + 3, y * 11 + 5, level * 32 + piece + salt, 255 - x - y * 2)
    )


class Script:
    """Steps for tests/metal_steps_host.m, and what they must leave."""

    def __init__(self) -> None:
        self.lines: list[str] = []
        self.expected: dict[str, bytes] = {}
        self.count = 0
        self.commits = 0
        self.kernels: set[str] = set()
        self.said: list[str] = []

    def name(self, kind: str) -> str:
        self.count += 1
        return f"{kind}{self.count}"

    def buffer(self, content: bytes) -> str:
        name = self.name("b")
        self.lines.append(f"buf {name} {content.hex()}")
        return name

    def result(self, size: int, expected: bytes) -> str:
        assert len(expected) == size
        name = self.buffer(b"\xee" * size)
        self.expected[name] = bytes(expected)
        return name

    def commit(self) -> None:
        self.lines.append("commit")
        self.commits += 1

    def texture(
        self,
        texture_type: int,
        width: int,
        height: int,
        levels: int = 1,
        length: int = 1,
        *,
        fill: bool = True,
        depth: int = 1,
        samples: int = 1,
        usage: int = ANY,
        storage: int = SHARED,
        pixel_format: int = RGBA8,
    ) -> Texture:
        """A new texture whose every level and slice holds its pattern."""
        slices = length * faces(texture_type)
        made = Texture(self.name("t"), texture_type, (width, height), levels, slices, {})
        self.lines.append(
            f"make {made.name} {texture_type} {pixel_format} {width} {height} {depth} {levels} "
            f"{length} {samples} {usage} {storage}"
        )
        for level in range(levels):
            for piece in range(slices):
                made.texels[level, piece] = pattern(*made.size(level), level, piece)
                if fill:
                    self.replace(made, level, piece, made.at(level, piece))
        return made

    def view(
        self,
        of: Texture,
        texture_type: int,
        levels: tuple[int, int],
        slices: tuple[int, int] = (0, 1),
        *,
        swizzle: tuple[int, ...] = (),
        pixel_format: int = RGBA8,
    ) -> Texture:
        """`levels` and `slices` are Metal's ranges: the first, and how many."""
        made = Texture(
            self.name("v"),
            texture_type,
            of.base,
            levels[1],
            slices[1],
            of.texels,
            of.level + levels[0],
            of.slice + slices[0],
        )
        words = (made.name, of.name, pixel_format, texture_type, *levels, *slices, *swizzle)
        self.lines.append("view " + " ".join(map(str, words)))
        return made

    def replace(
        self,
        texture: Texture,
        level: int,
        piece: int,
        content: bytes | bytearray,
        box: tuple[int, int, int, int] | None = None,
    ) -> None:
        """-replaceRegion: with packed rows; the model changes too."""
        x, y, w, h = box or (0, 0, *texture.size(level))
        source = self.buffer(bytes(content))
        self.lines.append(
            f"replace {texture.name} {level} {piece} {x} {y} {w} {h} {w * 4} {source} 0"
        )
        self.put(texture, level, piece, content, (x, y, w, h))

    @staticmethod
    def put(
        texture: Texture,
        level: int,
        piece: int,
        content: bytes | bytearray,
        box: tuple[int, int, int, int],
    ) -> None:
        x, y, w, h = box
        into, width = texture.at(level, piece), texture.size(level)[0]
        for row in range(h):
            start = ((y + row) * width + x) * 4
            into[start : start + w * 4] = content[row * w * 4 : (row + 1) * w * 4]

    @staticmethod
    def cut(texture: Texture, level: int, piece: int, box: tuple[int, int, int, int]) -> bytes:
        x, y, w, h = box
        texels, width = texture.at(level, piece), texture.size(level)[0]
        rows = [((y + row) * width + x) * 4 for row in range(h)]
        return b"".join(texels[start : start + w * 4] for start in rows)

    def get(
        self,
        texture: Texture,
        level: int = 0,
        piece: int = 0,
        box: tuple[int, int, int, int] | None = None,
    ) -> None:
        """-getBytes: of a level and slice, or of a part of it."""
        x, y, w, h = box = box or (0, 0, *texture.size(level))
        into = self.result(w * h * 4, self.cut(texture, level, piece, box))
        self.lines.append(f"get {texture.name} {level} {piece} {x} {y} {w} {h} {w * 4} {into} 0")

    def get_all(self, texture: Texture) -> None:
        for level in range(texture.levels):
            for piece in range(texture.slices):
                self.get(texture, level, piece)

    def kernel(self, function: str) -> str:
        if function not in self.kernels:
            self.kernels.add(function)
            self.lines.append(f"kernel k_{function} {function}")
        return f"k_{function}"

    def read(
        self,
        texture: Texture,
        level: int = 0,
        piece: int = 0,
        swizzle: tuple[int, ...] = IDENTITY,
    ) -> None:
        """What a kernel samples and reads of a level and slice, the level counted by the view."""
        w, h = texture.size(level)
        texels = texture.at(level, piece)
        channels = [
            {0: 0, 1: 255}.get(c, texels[at + c - 2])
            for at in range(0, len(texels), 4)
            for c in swizzle
        ]
        info = self.buffer(struct.pack("<4I", w, h, level, piece))
        for function in READERS[texture.type]:
            out = self.result(w * h * 16, struct.pack(f"<{len(channels)}I", *channels))
            self.lines.append(
                f"run {self.kernel(function)} {w} {h} 1 t:{texture.name} b:{out} b:{info}"
            )

    def size(self, texture: Texture, level: int = 0) -> None:
        """What a kernel is told of the texture's size, levels and length."""
        w, h = texture.size(level)
        length = texture.slices // faces(texture.type)
        out = self.result(16, struct.pack("<4I", w, h, texture.levels, length))
        info = self.buffer(struct.pack("<4I", 1, 1, level, 0))
        self.lines.append(
            f"run {self.kernel(SIZES[texture.type])} 1 1 1 t:{texture.name} b:{out} b:{info}"
        )

    def look(self, texture: Texture) -> None:
        """Every level and slice of it through a kernel, and its sizes."""
        for level in range(texture.levels):
            self.size(texture, level)
            for piece in range(texture.slices):
                self.read(texture, level, piece)

    def write(self, texture: Texture, value: tuple[int, int, int, int]) -> None:
        """A kernel that writes all of the texture's first level."""
        function = {D2: "write_2d", D2_ARRAY: "write_2d_array", CUBE: "write_cube"}[texture.type]
        w, h = texture.size()
        info = self.buffer(struct.pack("<4I", *value))
        self.lines.append(
            f"run {self.kernel(function)} {w} {h} {texture.slices} t:{texture.name} b:{info}"
        )
        for piece in range(texture.slices):
            texture.at(0, piece)[:] = bytes(
                b
                for y in range(h)
                for x in range(w)
                for b in (value[0] + x, value[1] + y, value[2], value[3] + piece)
            )

    def draw(self, texture: Texture, colour: tuple[int, int, int, int]) -> None:
        """A pass that loads what is there and draws one colour over all of it."""
        if "pipe p" not in " ".join(self.lines):
            self.lines.append(f"pipe p {RGBA8} 1 0 0 1 0 0")
        words = " ".join(repr(c / 255) for c in colour)
        self.lines += [f"pass {texture.name}", f"draw p {words}", "end"]
        self.fill(texture, colour)

    @staticmethod
    def fill(texture: Texture, colour: tuple[int, ...], level: int = 0, piece: int = 0) -> None:
        w, h = texture.size(level)
        texture.at(level, piece)[:] = bytes(colour) * (w * h)

    def says(self, line: str) -> None:
        self.said.append(line)

    def check(self, runner: ms.Runner, tmp_path: Path) -> ms.Outcome:
        self.commit()
        outcome = runner.run([*self.lines, *(f"dump {b}" for b in self.expected)], tmp_path)
        assert outcome.commits == ["ok"] * self.commits, outcome.log
        assert outcome.said == self.said, outcome.log
        assert not outcome.refusals, outcome.log
        for name, want in self.expected.items():
            got = outcome.dumps[name]
            step = next(x for x in self.lines if f" {name} " in f"{x} " or f":{name} " in f"{x} ")
            if step.startswith("buf"):
                step = next(x for x in self.lines if x != step and name in x.replace(":", " "))
            wrong = [i for i, value in enumerate(want) if got[i] != value]
            assert not wrong, (
                f"{step}: byte {wrong[0]} of {len(want)} is {got[wrong[0]]} and not "
                f"{want[wrong[0]]}; {len(wrong)} are wrong\n{outcome.log[-2000:]}"
            )
        return outcome


@pytest.fixture(scope="module")
def builds(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("metal_views")
    shaders = ms.build_shaders(out, SHADERS)
    return {"driver": ms.build_driver(out, shaders), "mac": ms.build_reference(out, shaders)}


@pytest.fixture(scope="module")
def softpipe(builds: dict[str, ms.Runner], tmp_path_factory: pytest.TempPathFactory) -> ms.Runner:
    library = ak.patched_library(tmp_path_factory, "air_metal.c", "air_to_nir.c")
    library = mesa_patched.with_mesa_patch(library, "0029")
    return ms.with_library(builds["driver"], library, RWA_SOFTWARE="1")


@pytest.fixture(scope="module")
def v3d(builds: dict[str, ms.Runner], tmp_path_factory: pytest.TempPathFactory) -> ms.Runner:
    """Mesa's v3d driver over the fake kernel: jobs draw nothing there, the processor copies."""
    library = ak.patched_library(tmp_path_factory, "air_metal.c", tree_name="mesa-host-v3d")
    library = mesa_patched.with_mesa_patch(library, "0028", "mesa-host-v3d")
    return ms.with_library(builds["driver"], library)


@pytest.fixture(params=("softpipe", "mac"))
def runner(request: pytest.FixtureRequest, builds: dict[str, ms.Runner]) -> ms.Runner:
    return builds["mac"] if request.param == "mac" else request.getfixturevalue("softpipe")


@pytest.fixture(params=("softpipe", "v3d", "mac"))
def copier(request: pytest.FixtureRequest, builds: dict[str, ms.Runner]) -> ms.Runner:
    return builds["mac"] if request.param == "mac" else request.getfixturevalue(request.param)


BASES = {(16, 8): 5, (13, 7): 4}
base = pytest.mark.parametrize("width, height", BASES)


@base
def test_levels_of_a_mipmapped_texture(
    runner: ms.Runner, tmp_path: Path, width: int, height: int
) -> None:
    """From each level to the last, and each level alone: `lod` 0 is the view's first."""
    script, levels = Script(), BASES[width, height]
    whole = script.texture(D2, width, height, levels)
    for level in range(1, levels):
        script.look(script.view(whole, D2, (level, levels - level)))
        script.look(script.view(whole, D2, (level, 1)))
    script.check(runner, tmp_path)


@base
def test_slices_of_an_array(runner: ms.Runner, tmp_path: Path, width: int, height: int) -> None:
    """One slice as a 2D texture, and four of twelve as an array of four."""
    script = Script()
    whole = script.texture(D2_ARRAY, width, height, 3, 12)
    script.look(script.view(whole, D2, (0, 3), (0, 1)))
    script.look(script.view(whole, D2, (1, 2), (11, 1)))
    script.look(script.view(whole, D2_ARRAY, (0, 1), (2, 4)))
    script.look(script.view(whole, D2_ARRAY, (1, 2), (5, 4)))
    script.look(script.view(whole, D2_ARRAY, (2, 1), (7, 1)))
    script.check(runner, tmp_path)


def test_a_texture_as_an_array_of_one(runner: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    script.look(script.view(script.texture(D2, 13, 7, 2), D2_ARRAY, (1, 1)))
    script.check(runner, tmp_path)


def test_a_level_past_the_view_is_its_last(softpipe: ms.Runner, tmp_path: Path) -> None:
    """A sampler clamps the level to the view's: not to the texture's."""
    script = Script()
    whole = script.texture(D2, 16, 8, 5)
    view = script.view(whole, D2, (1, 2))
    w, h = view.size(1)
    texels = struct.pack(f"<{w * h * 4}I", *view.at(1))
    out = script.result(len(texels), texels)
    info = script.buffer(struct.pack("<4I", w, h, 3, 0))
    script.lines.append(
        f"run {script.kernel('sample_2d')} {w} {h} 1 t:{view.name} b:{out} b:{info}"
    )
    script.check(softpipe, tmp_path)


def test_faces_and_cubes(runner: ms.Runner, tmp_path: Path) -> None:
    """A face as a 2D texture, faces as an array, six slices as a cube, twelve as two."""
    script = Script()
    cube = script.texture(CUBE, 8, 8, 4)
    script.look(script.view(cube, D2, (1, 1), (4, 1)))
    script.look(script.view(cube, D2_ARRAY, (0, 2), (1, 5)))
    script.look(script.view(cube, CUBE, (2, 2), (0, 6)))
    script.look(script.view(cube, CUBE_ARRAY, (1, 1), (0, 6)))
    array = script.texture(D2_ARRAY, 8, 8, 2, 14)
    script.look(script.view(array, CUBE, (0, 2), (0, 6)))
    script.look(script.view(array, CUBE, (1, 1), (7, 6)))
    script.look(script.view(array, CUBE_ARRAY, (0, 1), (2, 12)))
    cubes = script.texture(CUBE_ARRAY, 8, 8, 2, 2)
    script.look(script.view(cubes, CUBE, (0, 2), (6, 6)))
    script.look(script.view(cubes, D2, (1, 1), (9, 1)))
    script.look(script.view(cubes, D2_ARRAY, (0, 1), (4, 5)))
    script.look(script.view(cubes, CUBE_ARRAY, (1, 1), (6, 6)))
    script.check(runner, tmp_path)


def test_1d_textures_and_arrays_of_them(runner: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    array = script.texture(D1_ARRAY, 16, 1, 1, 5, usage=READ | VIEWED)
    script.read(script.view(array, D1, (0, 1), (3, 1)))
    part = script.view(array, D1_ARRAY, (0, 1), (1, 3))
    for piece in range(3):
        script.read(part, 0, piece)
    alone = script.texture(D1, 13, 1, usage=READ | VIEWED)
    script.read(script.view(alone, D1_ARRAY, (0, 1)))
    script.check(runner, tmp_path)


def test_a_level_of_a_3d_texture(runner: ms.Runner, tmp_path: Path) -> None:
    """Written by a kernel through a view of its level 1, and read there and through the parent."""
    script = Script()
    whole = script.texture(D3, 8, 6, 3, fill=False, depth=4)
    view = script.view(whole, D3, (1, 2))
    for texture, value in ((whole, (9, 8, 7, 6)), (view, (20, 30, 40, 50))):
        w, h = texture.size()
        info = script.buffer(struct.pack("<4I", *value))
        depth = 4 >> texture.level
        script.lines.append(
            f"run {script.kernel('write_3d')} {w} {h} {depth} t:{texture.name} b:{info}"
        )
    for texture, level, value in ((whole, 0, (9, 8, 7, 6)), (view, 0, (20, 30, 40, 50))):
        for z in range(4 >> texture.level):
            w, h = texture.size()
            texture.at(level)[:] = bytes(
                b
                for y in range(h)
                for x in range(w)
                for b in (value[0] + x, value[1] + y, value[2], value[3] + z)
            )
            for through, at in ((whole, texture.level), (texture, 0)):
                info = script.buffer(struct.pack("<4I", w, h, at, z))
                out = script.result(w * h * 16, struct.pack(f"<{w * h * 4}I", *texture.at(0)))
                script.lines.append(
                    f"run {script.kernel('read_3d')} {w} {h} 1 t:{through.name} b:{out} b:{info}"
                )
    script.check(runner, tmp_path)


def test_a_view_of_a_view(runner: ms.Runner, tmp_path: Path) -> None:
    """The second counts from where the first starts."""
    script = Script()
    whole = script.texture(D2_ARRAY, 13, 8, 4, 12)
    part = script.view(whole, D2_ARRAY, (1, 3), (2, 8))
    script.look(script.view(part, D2, (1, 1), (3, 1)))
    script.look(script.view(part, D2_ARRAY, (1, 2), (4, 3)))
    deeper = script.view(script.view(part, D2_ARRAY, (1, 2), (4, 4)), D2, (1, 1), (2, 1))
    script.look(deeper)
    script.draw(deeper, (51, 102, 153, 204))
    script.commit()
    script.get_all(whole)
    script.check(runner, tmp_path)


def test_a_swizzled_view_of_a_level(runner: ms.Runner, tmp_path: Path) -> None:
    """A view with no swizzle keeps its parent's; one that is given replaces it."""
    script = Script()
    whole = script.texture(D2, 13, 7, 3)
    blue_first, one_channel = (4, 3, 2, 5), (3, 3, 3, 1)
    swizzled = script.view(whole, D2, (1, 2), swizzle=blue_first)
    script.read(swizzled, 1, swizzle=blue_first)
    script.read(script.view(swizzled, D2, (1, 1)), swizzle=blue_first)
    script.read(script.view(swizzled, D2, (0, 1), swizzle=blue_first), swizzle=blue_first)
    script.read(script.view(swizzled, D2, (0, 1), swizzle=one_channel), swizzle=one_channel)
    script.read(script.view(swizzled, D2, (0, 1), swizzle=IDENTITY))
    script.check(runner, tmp_path)


def test_drawing_into_a_level_and_a_slice(runner: ms.Runner, tmp_path: Path) -> None:
    """Through a view, by a clear and by a draw that loads: nothing else of the parent changes."""
    script = Script()
    levels = script.texture(D2, 13, 7, 4)
    script.draw(script.view(levels, D2, (2, 1)), (51, 102, 153, 204))
    array = script.texture(D2_ARRAY, 16, 8, 2, 5)
    script.draw(script.view(array, D2, (0, 1), (3, 1)), (204, 153, 102, 51))
    cube = script.texture(CUBE, 8, 8, 2)
    script.draw(script.view(cube, D2, (1, 1), (5, 1)), (255, 0, 51, 255))
    cleared = script.view(array, D2, (1, 1), (1, 1))
    script.lines += [f"pass {cleared.name} 0.2 0.4 0.6 0.8", "end"]
    script.fill(cleared, (51, 102, 153, 204))
    script.commit()
    for texture in (levels, array, cube):
        script.get_all(texture)
    script.check(runner, tmp_path)


def test_an_attachment_s_level_and_slice_count_from_the_view(
    runner: ms.Runner, tmp_path: Path
) -> None:
    """A pass names a level and a slice of its attachment, which can itself be such a view, or an
    array, or a cube."""
    script = Script()
    array = script.texture(D2_ARRAY, 16, 8, 4, 8)
    cube = script.texture(CUBE, 8, 8, 2)
    part = script.view(array, D2_ARRAY, (1, 3), (2, 5))
    for texture, level, piece in ((array, 1, 7), (part, 2, 3), (part, 0, 4), (cube, 1, 2)):
        script.draw(texture, (0, 0, 0, 0))  # the pipeline, and a pass at 0, 0
        script.lines += [f"passat {texture.name} {level} {piece}", "draw p 0.2 0.4 0.6 0.8", "end"]
        script.fill(texture, (51, 102, 153, 204), level, piece)
    script.commit()
    for texture in (array, cube):
        script.get_all(texture)
    script.check(runner, tmp_path)


def test_resolving_into_a_slice(runner: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    array = script.texture(D2_ARRAY, 16, 8, 3, 4)
    samples = script.texture(
        D2_MS, 8, 4, samples=4, fill=False, storage=PRIVATE, usage=READ | TARGET | VIEWED
    )
    part = script.view(array, D2_ARRAY, (1, 2), (2, 2))
    script.lines.append(f"resolve {samples.name} {part.name} 0 1 0.2 0.4 0.6 0.8")
    script.fill(part, (51, 102, 153, 204), 0, 1)
    script.commit()
    script.get_all(array)
    script.check(runner, tmp_path)


def test_multisample_slices(runner: ms.Runner, tmp_path: Path) -> None:
    """Each slice of an array drawn through a view of one, and read back alone and in the array."""
    script = Script()
    array = script.texture(
        *(D2_MS_ARRAY, 8, 4, 1, 3),
        samples=4,
        fill=False,
        storage=PRIVATE,
        usage=READ | TARGET | VIEWED,
    )
    slices = [script.view(array, D2_MS, (0, 1), (i, 1)) for i in range(3)]
    for i, one in enumerate(slices):
        script.lines += [f"pass {one.name} {i / 5} 0.4 0.6 1", "end"]
        script.fill(one, (51 * i, 102, 153, 255))
    last = script.view(array, D2_MS_ARRAY, (0, 1), (1, 2))
    for i, one in enumerate(slices):
        script.read(one)
        script.read(array, 0, i)
    script.read(last, 0, 1)
    script.check(runner, tmp_path)


def test_depth_of_a_level_and_a_slice(runner: ms.Runner, tmp_path: Path) -> None:
    """A depth attachment through a view, and at a level and slice the pass names: a cascade of
    shadow maps is the slices of one array."""
    script = Script()
    usage = READ | TARGET | VIEWED
    script.lines.append(f"make z {D2_ARRAY} {DEPTH32} 8 8 1 2 4 1 {usage} {PRIVATE}")
    depths = {(level, piece): 0.125 for level in range(2) for piece in range(4)}
    script.lines += [f"zpass z {level} {piece} 0.125" for level, piece in depths]
    script.lines += [f"view zv z {DEPTH32} {D2} 1 1 2 1", "zpass zv 0 0 0.5", "zpass z 0 3 0.75"]
    script.lines += [f"view zw z {DEPTH32} {D2_ARRAY} 0 2 1 3", "zpass zw 1 0 0.25"]
    depths |= {(1, 2): 0.5, (0, 3): 0.75, (1, 1): 0.25}
    for (level, piece), depth in depths.items():
        side = 8 >> level
        out = script.result(side * side * 4, struct.pack("<f", depth) * side * side)
        script.lines.append(f"t2b z {piece} {level} 0 0 {side} {side} {out} 0 {side * 4} -")
    script.check(runner, tmp_path)


@base
def test_a_kernel_writes_a_view(runner: ms.Runner, tmp_path: Path, width: int, height: int) -> None:
    """One level, some slices, the faces of a cube, and nothing else of the parent."""
    script = Script()
    levels = script.texture(D2, width, height, 4)
    script.write(script.view(levels, D2, (2, 1)), (10, 20, 30, 40))
    array = script.texture(D2_ARRAY, width, height, 3, 6)
    script.write(script.view(array, D2, (1, 1), (3, 1)), (11, 21, 31, 41))
    script.write(script.view(array, D2_ARRAY, (0, 2), (1, 2)), (12, 22, 32, 42))
    cube = script.texture(CUBE, 8, 8, 2)
    script.write(script.view(cube, D2, (1, 1), (2, 1)), (13, 23, 33, 43))
    script.write(script.view(cube, D2_ARRAY, (0, 1), (3, 3)), (14, 24, 34, 44))
    slices = script.texture(D2_ARRAY, 8, 8, 2, 8)
    script.write(script.view(slices, CUBE, (1, 1), (1, 6)), (15, 25, 35, 45))
    alone = script.texture(D2, 8, 8, 2)
    script.write(script.view(alone, D2_ARRAY, (1, 1)), (16, 26, 36, 46))
    script.commit()
    for texture in (levels, array, cube, slices, alone):
        script.get_all(texture)
    script.check(runner, tmp_path)


def test_a_kernel_writes_no_slice_past_the_view(softpipe: ms.Runner, tmp_path: Path) -> None:
    """What a kernel writes outside of a texture is dropped, and the parent goes on after a view.
    (Not asked of the Mac, where it is undefined.)"""
    script = Script()
    array = script.texture(D2_ARRAY, 8, 4, 1, 5)
    view = script.view(array, D2_ARRAY, (0, 1), (1, 2))
    script.write(view, (10, 20, 30, 40))
    script.lines[-1] = script.lines[-1].replace(" 8 4 2 ", " 8 4 4 ")
    assert " 8 4 4 " in script.lines[-1]
    script.commit()
    script.get_all(array)
    script.check(softpipe, tmp_path)


def test_the_size_of_a_view_a_kernel_writes(runner: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    array = script.texture(D2_ARRAY, 13, 7, 3, 9)
    view = script.view(array, D2_ARRAY, (1, 1), (2, 4))
    out = script.result(16, struct.pack("<4I", 6, 3, 4, 0))
    script.lines.append(f"run {script.kernel('size_written')} 1 1 1 t:{view.name} b:{out}")
    script.check(runner, tmp_path)


def test_a_view_in_an_argument_buffer(runner: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    array = script.texture(D2_ARRAY, 13, 7, 3, 4)
    view = script.view(array, D2, (1, 2), (2, 1))
    arguments = script.buffer(bytes(64))
    script.lines.append(f"argtex {arguments} read_argument 0 0 {view.name}")
    w, h = view.size(1)
    out = script.result(w * h * 16, struct.pack(f"<{w * h * 4}I", *view.at(1)))
    info = script.buffer(struct.pack("<4I", w, h, 1, 0))
    script.lines.append(
        f"run {script.kernel('read_argument')} {w} {h} 1 a:{arguments} b:{out} b:{info}"
    )
    script.check(runner, tmp_path)


@base
def test_the_processor_reads_and_writes_a_view(
    copier: ms.Runner, tmp_path: Path, width: int, height: int
) -> None:
    """-getBytes: and -replaceRegion:, whole and in part, of levels, slices, faces and views."""
    script = Script()
    array = script.texture(D2_ARRAY, width, height, 3, 6)
    view = script.view(array, D2_ARRAY, (1, 2), (2, 3))
    script.get_all(view)
    w, h = view.size()
    script.replace(view, 0, 1, pattern(w, h, 0, 0, 90))
    box = (1, 1, w - 2, h - 1)
    script.replace(view, 0, 2, pattern(box[2], box[3], 1, 1, 90), box)
    script.get(view, 0, 2, box)
    deeper = script.view(view, D2, (1, 1), (2, 1))
    script.replace(deeper, 0, 0, pattern(*deeper.size(), 2, 2, 90))
    script.get_all(array)
    cube = script.texture(CUBE, 8, 8, 2)
    face = script.view(cube, D2, (1, 1), (3, 1))
    script.replace(face, 0, 0, pattern(4, 4, 3, 3, 90))
    script.get_all(cube)
    script.check(copier, tmp_path)


def test_the_processor_and_1d_slices(copier: ms.Runner, tmp_path: Path) -> None:
    """The library gives the slice of a 1D array as a row, and a blit gives it as a layer."""
    script = Script()
    array = script.texture(D1_ARRAY, 13, 1, 1, 5, usage=READ | VIEWED)
    script.get_all(array)
    one = script.view(array, D1, (0, 1), (3, 1))
    script.replace(one, 0, 0, pattern(13, 1, 1, 1, 90))
    script.get_all(array)
    for piece in range(5):  # and by a blit, which has its own way to the slice
        out = script.result(52, array.at(0, piece))
        script.lines.append(f"t2b {array.name} {piece} 0 0 0 13 1 {out} 0 52 -")
    script.check(copier, tmp_path)


@base
def test_blits_from_and_to_a_view(
    copier: ms.Runner, tmp_path: Path, width: int, height: int
) -> None:
    script = Script()
    a = script.texture(D2_ARRAY, width, height, 3, 6)
    b = script.texture(D2_ARRAY, width, height, 4, 5)
    script.replace(b, 2, 3, pattern(*b.size(2), 5, 5, 60))
    source = script.view(a, D2_ARRAY, (1, 2), (2, 3))
    into = script.view(b, D2, (1, 2), (4, 1))
    w, h = source.size()
    # texture to texture, whole and in part, at a level and slice counted from each view
    script.lines.append(f"t2t {source.name} 2 0 0 0 {w} {h} {into.name} 0 0 0 0 -")
    script.put(into, 0, 0, source.at(0, 2), (0, 0, w, h))
    small = (1, 0, source.size(1)[0] - 1, 1)
    script.lines.append(f"t2t {source.name} 1 1 {' '.join(map(str, small))} {into.name} 0 1 0 0 -")
    script.put(into, 1, 0, script.cut(source, 1, 1, small), (0, 0, small[2], 1))
    # a buffer to a view, and a view to a buffer
    content = pattern(w, h, 6, 6, 70)
    script.lines.append(
        f"b2t {script.buffer(bytes(content))} 0 {w * 4} {source.name} 0 0 0 0 {w} {h} -"
    )
    script.put(source, 0, 0, content, (0, 0, w, h))
    out = script.result(len(into.at(0)), into.at(0))
    script.lines.append(f"t2b {into.name} 0 0 0 0 {w} {h} {out} 0 {w * 4} -")
    script.commit()
    script.get_all(a)
    script.get_all(b)
    script.check(copier, tmp_path)


@pytest.mark.parametrize("which", ("softpipe", "v3d"))
def test_a_copy_past_the_view_is_refused(
    request: pytest.FixtureRequest, tmp_path: Path, which: str
) -> None:
    """The parent has that level and that slice, and the view does not: nothing moves, and the
    next copy runs. (Metal's own checks end the program there.)"""
    script = Script()
    a = script.texture(D2_ARRAY, 16, 8, 4, 6)
    b = script.texture(D2_ARRAY, 16, 8, 4, 6)
    view = script.view(a, D2_ARRAY, (1, 2), (1, 2))
    row = script.buffer(bytes(16))
    script.lines += [
        f"t2t {view.name} 0 2 0 0 2 1 {b.name} 0 3 0 0 -",
        f"t2t {b.name} 0 2 0 0 2 1 {view.name} 2 1 0 0 -",
        f"b2t {row} 0 16 {view.name} 2 0 0 0 4 1 -",
        f"t2t {b.name} 5 1 0 0 8 4 {view.name} 1 0 0 0 -",
    ]
    script.put(view, 0, 1, b.at(1, 5), (0, 0, 8, 4))
    script.commit()
    script.get_all(a)
    script.get_all(b)
    log = script.check(request.getfixturevalue(which), tmp_path).log
    for words in ("level 2, slice 0", "level 1, slice 2", "level 0, slice 2"):
        assert f"{words} of a texture of 2 levels and 2 slices" in log, log


def test_all_of_a_view_to_all_of_another(copier: ms.Runner, tmp_path: Path) -> None:
    """-copyFromTexture:toTexture: of cubes, whose slices are their faces: it copied one."""
    script = Script()
    a, b = script.texture(CUBE, 8, 8, 3), script.texture(D2_ARRAY, 8, 8, 3, 8)
    for texture, piece in ((b, piece) for piece in range(8)):
        script.replace(texture, 1, piece, pattern(4, 4, 6, piece, 100))
    source = script.view(a, CUBE, (1, 2), (0, 6))
    into = script.view(b, CUBE, (1, 2), (2, 6))
    script.lines.append(f"whole {source.name} {into.name}")
    for level in range(2):
        for piece in range(6):
            into.at(level, piece)[:] = source.at(level, piece)
    script.commit()
    script.get_all(b)
    script.check(copier, tmp_path)


def halved(texels: bytes, width: int, height: int) -> bytes:
    """The next level of texels whose blocks of 2x2 are of one colour."""
    return b"".join(
        bytes(texels[(y * width + x) * 4 : (y * width + x) * 4 + 4])
        for y in range(0, height, 2)
        for x in range(0, width, 2)
    )


def blocks(width: int, height: int, side: int, salt: int) -> bytes:
    """Texels of one colour in every block of `side`, so that no filter rounds them."""
    return bytes(
        value
        for y in range(height)
        for x in range(width)
        for value in (x // side * 40 + salt, y // side * 60 + salt, salt * 3, 255 - salt)
    )


def test_mipmaps_made_through_a_view(runner: ms.Runner, tmp_path: Path) -> None:
    """From the view's first level to its last, for its slices alone."""
    script = Script()
    whole = script.texture(D2_ARRAY, 32, 16, 5, 5)
    view = script.view(whole, D2_ARRAY, (1, 3), (1, 3))
    for piece in range(3):
        texels = blocks(16, 8, 4, 10 + piece)
        script.replace(view, 0, piece, texels)
        script.replace(view, 1, piece, bytes(8 * 4 * 4))
        view.at(1, piece)[:] = halved(texels, 16, 8)
        view.at(2, piece)[:] = halved(view.at(1, piece), 8, 4)
    one = script.view(whole, D2, (0, 1), (4, 1))
    script.lines += [f"mips {view.name}", f"mips {one.name}"]  # (one level: nothing to make)
    script.commit()
    script.get_all(whole)
    script.check(runner, tmp_path)


def test_mipmaps_of_an_srgb_view_are_filtered_as_srgb(runner: ms.Runner, tmp_path: Path) -> None:
    """Black and white make 188 in sRGB, and 128 (or 127) in the parent's own format."""
    script = Script()
    whole = script.texture(D2, 8, 8, 3)
    checks = bytes(v for y in range(4) for x in range(4) for v in [255 * ((x + y) % 2)] * 3 + [255])
    script.replace(whole, 1, 0, checks)
    view = script.view(whole, D2, (1, 2), pixel_format=RGBA8_SRGB)
    script.lines.append(f"mips {view.name}")
    script.commit()
    script.fill(view, (188, 188, 188, 255), 1)
    script.get_all(whole)
    script.check(runner, tmp_path)


ROW = 256


def on_buffer(script: Script, usage: int) -> tuple[Texture, str]:
    """A 13x7 texture on a buffer, at an offset, over rows longer than its own."""
    texels = pattern(13, 7, 0, 0)
    content = bytearray(b"\x77" * (512 + ROW * 7))
    for y in range(7):
        content[512 + y * ROW : 512 + y * ROW + 52] = texels[y * 52 : (y + 1) * 52]
    script.lines.append(f"buf under {content.hex()}")
    script.lines.append(f"onbuf on under {RGBA8} 13 7 512 {ROW} {usage}")
    return Texture("on", D2, (13, 7), 1, 1, {(0, 0): texels}), content.hex()


def test_a_view_of_a_texture_on_a_buffer(runner: ms.Runner, tmp_path: Path) -> None:
    """The view reads what the buffer holds now, and what is drawn into it is in the buffer."""
    script = Script()
    texture, before = on_buffer(script, READ | TARGET | VIEWED)
    view = script.view(texture, D2, (0, 1))
    script.read(view)
    script.commit()
    after = pattern(13, 7, 3, 3, 50)
    content = bytearray.fromhex(before)
    for y in range(7):
        content[512 + y * ROW : 512 + y * ROW + 52] = after[y * 52 : (y + 1) * 52]
    script.lines.append(f"poke under {content.hex()}")
    texture.at(0)[:] = after
    script.read(view)
    script.commit()
    again = script.view(view, D2, (0, 1))
    script.draw(again, (51, 102, 153, 204))
    script.read(texture)
    for y in range(7):
        content[512 + y * ROW : 512 + y * ROW + 52] = bytes((51, 102, 153, 204)) * 13
    script.expected["under"] = bytes(content)
    script.check(runner, tmp_path)


def test_a_view_of_a_texture_on_a_surface(runner: ms.Runner, tmp_path: Path) -> None:
    """The same of an IOSurface: a view takes in what was written there since."""
    script = Script()
    script.lines += [f"surface s {0x42475241} 13 7 4", f"onsurf on s {BGRA8} {READ | TARGET}"]
    texels = pattern(13, 7, 0, 0)
    texture = Texture("on", D2, (13, 7), 1, 1, {(0, 0): texels})
    view = script.view(texture, D2, (0, 1), pixel_format=BGRA8)
    for salt in (20, 60):
        texels[:] = pattern(13, 7, 1, 1, salt)
        script.lines.append(f"surfput s {texels.hex()}")
        script.read(view, swizzle=(4, 3, 2, 5))
        script.commit()
    script.lines += [f"pass {view.name} 0.2 0.4 0.6 0.8", "end"]
    script.fill(texture, (153, 102, 51, 204))
    script.commit()
    out = script.result(13 * 7 * 4, texels)
    script.lines.append(f"surfget s {out}")
    script.check(runner, tmp_path)


def test_what_a_texture_says_it_was_made_from(runner: ms.Runner, tmp_path: Path) -> None:
    """An M4's answers with macOS 27.0.1: the parent is the texture a view was asked of, a view
    or not, and the root is that parent, or the buffer."""
    script = Script()
    script.lines += [
        f"make a {D2} {RGBA8} 13 7 1 4 1 1 {ANY} 0",
        f"make arr {D2_ARRAY} {RGBA8} 16 8 1 3 12 1 {ANY} 0",
        f"make ca {CUBE_ARRAY} {RGBA8} 8 8 1 4 2 1 {ANY} 0",
        f"make vol {D3} {RGBA8} 8 6 4 3 1 1 {ANY} 0",
        "buf b " + "00" * 4096,
        f"onbuf on b {RGBA8} 16 8 1024 256 {READ | VIEWED}",
        f"view v1 a {RGBA8} {D2} 1 3 0 1",
        f"view v2 v1 {RGBA8_SRGB} {D2} 1 1 0 1",
        f"view v3 arr {RGBA8} {D2_ARRAY} 1 2 2 4",
        f"view v4 v3 {RGBA8} {D2} 1 1 3 1 4 3 2 5",
        f"view v5 ca {RGBA8} {CUBE} 1 1 6 6",
        f"view v6 ca {RGBA8} {D2_ARRAY} 0 4 1 7",
        f"view v7 ca {RGBA8_SRGB}",
        f"view v8 on {RGBA8_SRGB}",
        f"view v9 v8 {RGBA8} {D2_ARRAY} 0 1 0 1",
        f"view v10 vol {RGBA8} {D3} 1 2 0 1",
        f"view v11 v4 {RGBA8}",
    ]
    alone, nothing = "parent=nil@0,0 root=nil", "buffer=nil@0,0"
    rgba, bgra = "swizzle=2,3,4,5", "swizzle=4,3,2,5"
    answers = {
        "a": f"type=2 format=70 size=13x7x1 levels=4 slices=1 faces=1 {alone} {nothing} {rgba}",
        "ca": f"type=6 format=70 size=8x8x1 levels=4 slices=2 faces=6 {alone} {nothing} {rgba}",
        "on": "type=2 format=70 size=16x8x1 levels=1 slices=1 faces=1 parent=nil@0,0 root=b "
        f"buffer=b@1024,256 {rgba}",
        "v1": "type=2 format=70 size=6x3x1 levels=3 slices=1 faces=1 parent=a@1,0 root=a "
        f"{nothing} {rgba}",
        "v2": "type=2 format=71 size=3x1x1 levels=1 slices=1 faces=1 parent=v1@1,0 root=v1 "
        f"{nothing} {rgba}",
        "v3": "type=3 format=70 size=8x4x1 levels=2 slices=4 faces=1 parent=arr@1,2 root=arr "
        f"{nothing} {rgba}",
        "v4": "type=2 format=70 size=4x2x1 levels=1 slices=1 faces=1 parent=v3@1,3 root=v3 "
        f"{nothing} {bgra}",
        "v5": "type=5 format=70 size=4x4x1 levels=1 slices=1 faces=6 parent=ca@1,6 root=ca "
        f"{nothing} {rgba}",
        "v6": "type=3 format=70 size=8x8x1 levels=4 slices=7 faces=1 parent=ca@0,1 root=ca "
        f"{nothing} {rgba}",
        "v7": "type=6 format=71 size=8x8x1 levels=4 slices=2 faces=6 parent=ca@0,0 root=ca "
        f"{nothing} {rgba}",
        "v8": "type=2 format=71 size=16x8x1 levels=1 slices=1 faces=1 parent=on@0,0 root=on "
        f"buffer=b@1024,256 {rgba}",
        "v9": "type=3 format=70 size=16x8x1 levels=1 slices=1 faces=1 parent=v8@0,0 root=v8 "
        f"buffer=b@1024,256 {rgba}",
        "v10": "type=7 format=70 size=4x3x2 levels=2 slices=1 faces=1 parent=vol@1,0 root=vol "
        f"{nothing} {rgba}",
        "v11": "type=2 format=70 size=4x2x1 levels=1 slices=1 faces=1 parent=v4@0,0 root=v4 "
        f"{nothing} {bgra}",
    }
    for name, answer in answers.items():
        script.lines.append(f"props {name}")
        script.says(f"props {name} " + answer.replace(" faces=", " samples=1 faces="))
    script.check(runner, tmp_path)


def test_the_device_is_not_a_wrapper(runner: ms.Runner, tmp_path: Path) -> None:
    """SpriteKit unwraps a device for as long as it answers -originalObject: this driver's went
    round for ever in Project Malum (29d352e), whose device answered itself."""
    script = Script()
    script.lines.append("answers originalObject")
    script.says("answers originalObject 0")
    script.check(runner, tmp_path)
    assert "originalObject" not in (ms.METAL_DIR / "DtvMetalDevice.m").read_text()


PARENTS = {
    "flat": f"{D2} {RGBA8} 13 7 1 4 1 1",
    "array": f"{D2_ARRAY} {RGBA8} 8 8 1 4 12 1",
    "oblong": f"{D2_ARRAY} {RGBA8} 8 4 1 1 6 1",
    "cube": f"{CUBE} {RGBA8} 8 8 1 4 1 1",
    "cubes": f"{CUBE_ARRAY} {RGBA8} 8 8 1 1 2 1",
    "volume": f"{D3} {RGBA8} 8 8 4 3 1 1",
    "line": f"{D1} {RGBA8} 8 1 1 1 1 1",
    "square": f"{D2} {RGBA8} 8 8 1 1 1 1",
}
# a view, and the driver's words; Metal's own checks end the program at each of them on an M4, but
# for "oblong", a cube of which nothing says what its faces would hold
KIND = "a view of a MTLTextureType{} as a {}: Metal has no such view"
ILLEGAL = {
    f"flat {RGBA8} {D2} 4 1 0 1": "a view of 1 levels from level 4 of a texture with 4",
    f"flat {RGBA8} {D2} 2 3 0 1": "a view of 3 levels from level 2 of a texture with 4",
    f"flat {RGBA8} {D2} 0 0 0 1": "a view of 0 levels from level 0 of a texture with 4",
    f"flat {RGBA8} {D2} 1 -1 0 1": "a view of 4294967295 levels from level 1 of a texture with 4",
    f"flat {RGBA8} {D2} 0 1 0 0": "a view of 0 slices from slice 0 of a texture with 1",
    f"flat {RGBA8} {D2} 0 1 1 1": "a view of 1 slices from slice 1 of a texture with 1",
    f"array {RGBA8} {D2_ARRAY} 0 1 11 2": "a view of 2 slices from slice 11 of a texture with 12",
    f"cube {RGBA8} {D2} 0 1 6 1": "a view of 1 slices from slice 6 of a texture with 6",
    f"array {RGBA8} {D2} 0 1 0 2": "a view of 2 slices as a MTLTextureType2D, which has one",
    f"array {RGBA8} {CUBE} 0 1 0 5": "a view of 5 slices as a MTLTextureTypeCube, "
    "which has six for each cube",
    f"array {RGBA8} {CUBE_ARRAY} 0 1 0 8": "a view of 8 slices as a MTLTextureTypeCubeArray, "
    "which has six for each cube",
    f"cubes {RGBA8} {CUBE_ARRAY} 0 1 0 2": "a view of 2 slices as a MTLTextureTypeCubeArray, "
    "which has six for each cube",
    f"oblong {RGBA8} {CUBE} 0 1 0 6": "a view of slices of 8x4 as a MTLTextureTypeCube: "
    "a cube's faces are square",
    f"flat {RGBA8} {D3} 0 1 0 1": KIND.format("2D", "MTLTextureType3D"),
    f"volume {RGBA8} {D2} 0 1 0 1": KIND.format("3D", "MTLTextureType2D"),
    f"volume {RGBA8} {D2_ARRAY} 0 1 0 4": KIND.format("3D", "MTLTextureType2DArray"),
    f"line {RGBA8} {D2} 0 1 0 1": KIND.format("1D", "MTLTextureType2D"),
    f"square {RGBA8} {D1} 0 1 0 1": KIND.format("2D", "MTLTextureType1D"),
    f"square {RGBA8} {D2_MS} 0 1 0 1": KIND.format("2D", "MTLTextureType2DMultisample"),
    f"flat {RGBA8} 99 0 1 0 1": KIND.format("2D", "type it does not know"),
    f"flat 115 {D2} 0 1 0 1": "a view in MTLPixelFormatRGBA16Float of a texture whose texels are "
    "another size",
    f"flat 9999 {D2} 0 1 0 1": "a view in MTLPixelFormat 9999, which this library does not know",
    f"flat {RGBA8} {D2} 0 1 0 1 2 3 4 6": "a view's channel 3 is swizzled with 6, which is not one "
    "of MTLTextureSwizzle's six values",
}


def test_a_view_there_cannot_be_is_nil_and_said_once(softpipe: ms.Runner, tmp_path: Path) -> None:
    script = Script()
    script.lines += [f"make {name} {shape} {READ} 0" for name, shape in PARENTS.items()]
    for number, words in enumerate(ILLEGAL):
        script.lines += [f"view n{number} {words}"] * 2
        script.says(f"view n{number} nil")
        script.says(f"view n{number} nil")
    log = script.check(softpipe, tmp_path).log
    said = [x.split("no texture view: ")[1] for x in log.splitlines() if "no texture view: " in x]
    assert said == list(ILLEGAL.values())


def test_twelve_slices_as_one_cube_are_its_first_six(runner: ms.Runner, tmp_path: Path) -> None:
    """Metal's checks let it through, with an arrayLength of 2."""
    script = Script()
    array = script.texture(D2_ARRAY, 8, 8, 1, 14)
    view = script.view(array, CUBE, (0, 1), (1, 12))
    for face in range(6):
        script.read(view, 0, face)
    script.check(runner, tmp_path)


def test_v3d_tells_a_shader_the_length_of_the_view(tmp_path: Path) -> None:
    """Patch 0028: textureSize() and imageSize() said the length of the whole texture. (The jobs of
    the host's v3d draw nothing, so no shader can be asked.)"""
    program = mesa_patched.program_over(
        tmp_path,
        ak.ROOT / "tests" / "v3d_view_size_host.c",
        "0028",
        "src/gallium/drivers/v3d/v3d_uniforms.c",
        "mesa-host-v3d",
    )
    done = subprocess.run([program], capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stdout + done.stderr


# What a texture's usage leaves out is a hint to Metal and no refusal: VideoToolbox's kernel stores
# into textures made to be read (m27-hw-194), and SpriteKit draws an effect node into one
# (m27-hw-196).


@pytest.mark.parametrize("usage", (READ, TARGET), ids=("read", "target"))
@pytest.mark.parametrize("pixel_format", (RGBA8, BGRA8), ids=("rgba8", "bgra8"))
def test_a_kernel_writes_a_texture_not_made_for_it(
    runner: ms.Runner, tmp_path: Path, pixel_format: int, usage: int
) -> None:
    script = Script()
    texture = script.texture(D2, 13, 7, usage=usage, pixel_format=pixel_format)
    script.write(texture, (10, 40, 90, 200))
    if pixel_format == BGRA8:
        texels = texture.at(0)
        texels[0::4], texels[2::4] = texels[2::4], texels[0::4]
    script.commit()
    script.get(texture)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("usage", (READ, WRITE), ids=("read", "write"))
def test_a_pass_draws_into_a_texture_not_made_for_it(
    runner: ms.Runner, tmp_path: Path, usage: int
) -> None:
    script = Script()
    texture = script.texture(D2, 13, 7, usage=usage)
    script.draw(texture, (30, 60, 120, 255))
    script.read(texture)
    script.commit()
    script.get(texture)
    script.check(runner, tmp_path)


@pytest.mark.parametrize("usage", (WRITE, TARGET), ids=("write", "target"))
def test_a_kernel_reads_a_texture_not_made_for_it(
    runner: ms.Runner, tmp_path: Path, usage: int
) -> None:
    script = Script()
    script.read(script.texture(D2, 13, 7, usage=usage))
    script.check(runner, tmp_path)
