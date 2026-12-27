"""Functions that return a struct with a pointer in it: a texture, a sampler, a place in a buffer.

CoreImage makes every kernel that samples its input out of such a function.  Its stitcher calls
``_ci_sampler_builder``, which returns a ``coreimage::Sampler_h`` by value -- the texture, the
sampler, a pointer to their transform and a position -- and hands it to the kernel's own function.
The translator returned a struct's numbers through out-parameters and left the rest undefined, so
the first use of the pointer was refused: "getelementptr on something that is not a pointer".
CoreUI scales a small symbol down with such a kernel, and System Settings had icons with a colour
and no symbol.

Such a call is now translated in its place (``call_in_place``, air_to_nir.c), where the members are
the values they are.  Metal's compiler leaves one ``ret`` in a function, so those with several are
in ``tools/gpu/air/tests/returned_pointers.ll``.

A kernel that samples texture 1 with sampler 0 also read nothing on softpipe, which finds a
sampler by its texture's number: ``texture_and_sampler`` is that too.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import metal_steps as ms

SOURCES = ("air_metal.c", "air_to_nir.c", "air_intrinsics.c")
THREADS = 16
WORDS = [(0x01234567 * (i + 3) * 2654435761) & 0xFFFFFFFF for i in range(64)]
MASK = 0xFFFFFFFF

SHADERS = """
#include <metal_stdlib>
using namespace metal;
#define CALLED [[clang::noinline]] static

// CoreImage's coreimage::Sampler_h, and the functions that make and use it
struct Source {
    texture2d<float> picture;
    sampler how;
    constant float4x4 *transform;
    float2 at;
};
CALLED Source source(texture2d<float> picture, sampler how, constant float4x4 *transform,
                     float2 at)
{
    return {picture, how, transform, at};
}
CALLED float4 taken(Source s, float2 by)
{
    const float3 at = float3(s.at + by, 1);
    return s.picture.sample(s.how, float2(dot(at, (*s.transform)[0].xyz),
                                          dot(at, (*s.transform)[1].xyz)));
}
constexpr sampler pixels(coord::pixel, address::clamp_to_edge, filter::nearest);
kernel void texture_and_sampler(texture2d<float, access::write> to [[texture(0)]],
                                texture2d<float> from [[texture(1)]],
                                constant float4x4 *transforms [[buffer(0)]],
                                uint2 at [[thread_position_in_grid]])
{
    to.write(taken(source(from, pixels, transforms + 1, float2(at) + 0.5), float2(1, 0)), at);
}

// a place that depends on the path, and one chosen between two buffers
struct Place { const device uint *words; uint more; };
CALLED Place place(const device uint *a, uint n)
{
    if (n & 1)
        return {a + n, n};
    if (n & 2)
        return {a + 2 * n, 7};
    return {a, n * 3};
}
CALLED Place chosen(const device uint *a, const device uint *b, uint n)
{
    return {n & 4 ? a + n : b + 2, n};
}
kernel void places(const device uint *a [[buffer(0)]], const device uint *b [[buffer(1)]],
                   device uint *out [[buffer(2)]], uint n [[thread_position_in_grid]])
{
    uint sum = 0;
    for (uint i = 0; i < 3; i++) {
        const Place p = place(a, n + i);
        if (p.more > 4)
            sum += *p.words * p.more;
        else
            sum ^= p.words[1];
    }
    const Place p = chosen(a, b, n);
    out[n] = sum * 3 + *p.words + p.more;
}
"""


def on_two_paths(n: int) -> tuple[int, int]:
    return (n, n) if n & 1 else (0, 1000)


def two_returns(t: int) -> int:
    at, number = on_two_paths(t if t < 8 else t - 5)
    return (WORDS[at] + number) & MASK if t < 8 else WORDS[at + 1] ^ number


def in_a_loop(t: int) -> int:
    total = 0
    for n in range(t, t + 5):
        at, number = on_two_paths(n)
        total = ((total + WORDS[at] * WORDS[3]) & MASK) ^ number
    return total


WANT = {
    "two_returns": two_returns,
    "equal_constants": lambda t: (WORDS[3] + (1 if t & 1 else 2)) & MASK,
    "undefined_members": lambda t: WORDS[t] if t & 1 else t,
    "in_a_loop": in_a_loop,
}
REFUSED = {
    "refused_places": "whose pointer names different places on different paths",
    "refused_recursion": "a call of itself inside itself",
}


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    llvm_as = ak.find_llvm_as()
    if llvm_as is None:
        pytest.skip("llvm-as not found")
    out = tmp_path_factory.mktemp("returned_pointers")
    (out / "in.bin").write_bytes(struct.pack("<64I", *WORDS))
    return ak.assemble_kernels(llvm_as, "returned_pointers", out)


def harness(factory: pytest.TempPathFactory, tree: str) -> Path:
    library = ak.patched_library(factory, *SOURCES, tree_name=tree)
    return ak.build_harness(library, factory.mktemp("harness"))


@pytest.fixture(scope="module")
def softpipe(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return harness(tmp_path_factory, "mesa-host")


@pytest.fixture(scope="module")
def v3d(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return harness(tmp_path_factory, "mesa-host-v3d")


@pytest.mark.parametrize("name", WANT)
def test_several_returns(modules: dict[str, Path], softpipe: Path, tmp_path: Path, name: str):
    module, out = modules[name], tmp_path / "out.bin"
    done = ak.run_kernel(
        softpipe, module, name, THREADS, module.parent / "in.bin", out, software=True
    )
    assert done.returncode == 0, done.stderr[-2000:]
    got = struct.unpack_from(f"<{THREADS}I", out.read_bytes())
    assert list(got) == [WANT[name](t) for t in range(THREADS)]


def test_the_expected_words_are_this_macs(modules: dict[str, Path], tmp_path: Path) -> None:
    if ak.virtual_mac():
        pytest.skip("the GPU of a virtual Mac is not a reference")
    ak.require_metal()
    metallib = ak.link_fixture("returned_pointers", tmp_path)
    source = modules["two_returns"].parent / "in.bin"
    answers = ak.mac_answers(metallib, list(WANT), THREADS, source, tmp_path)
    for name, want in WANT.items():
        got = struct.unpack_from(f"<{THREADS}I", answers[name])
        assert list(got) == [want(t) for t in range(THREADS)], name


@pytest.mark.parametrize("name", REFUSED)
def test_what_is_refused_is_refused_by_name(
    modules: dict[str, Path], softpipe: Path, tmp_path: Path, name: str
) -> None:
    module = modules[name]
    done = ak.run_kernel(
        softpipe, module, name, 1, module.parent / "in.bin", tmp_path / "out.bin", software=True
    )
    assert done.returncode == 1, done.stdout
    assert REFUSED[name] in done.stderr, done.stderr[-2000:]


@pytest.mark.parametrize("name", WANT)
def test_the_v3d_takes_them(modules: dict[str, Path], v3d: Path, tmp_path: Path, name: str) -> None:
    module = modules[name]
    files = (module.parent / "in.bin", tmp_path / "out.bin")
    done = ak.run_kernel(v3d, module, name, THREADS, *files, software=False)
    assert done.returncode == 0, done.stderr[-2000:]


@pytest.fixture(scope="module")
def builds(tmp_path_factory: pytest.TempPathFactory) -> dict[str, ms.Runner]:
    out = tmp_path_factory.mktemp("returned_pointers_steps")
    shaders = ms.build_shaders(out, SHADERS)
    return {"driver": ms.build_driver(out, shaders), "mac": ms.build_reference(out, shaders)}


@pytest.fixture(params=("softpipe", "mac"))
def runner(
    request: pytest.FixtureRequest,
    builds: dict[str, ms.Runner],
    tmp_path_factory: pytest.TempPathFactory,
) -> ms.Runner:
    if request.param == "mac":
        return builds["mac"]
    library = ak.patched_library(tmp_path_factory, *SOURCES)
    return ms.with_library(builds["driver"], library, RWA_SOFTWARE="1")


@ms.needs_mac
def test_a_texture_a_sampler_and_a_transform(runner: ms.Runner, tmp_path: Path) -> None:
    """The picture turned over its diagonal, a texel to the side: the second matrix's doing."""
    size, row = 4, 16
    picture = bytes((37 * i + 11) & 0xFF for i in range(row * size))
    wrong, turned = [1.0] * 16, [0, 1, 0, 0, 1, 0, 0, 0] + [0.0] * 8
    where = f"0 0 0 0 {size} {size} {row}"
    outcome = runner.run(
        [
            *(f"make {name} 2 70 {size} {size} 1 1 1 1 3 0" for name in ("from", "to")),
            f"buf picture {picture.hex()}",
            f"buf got {'00' * len(picture)}",
            f"buf transforms {struct.pack('<32f', *wrong, *turned).hex()}",
            f"replace from {where} picture 0",
            "kernel k texture_and_sampler",
            f"run k {size} {size} 1 t:to t:from b:transforms",
            "commit",
            f"get to {where} got 0",
            "dump got",
        ],
        tmp_path,
    )
    assert outcome.commits == ["ok"]
    texel = [picture[4 * i : 4 * i + 4] for i in range(size * size)]
    want = b"".join(
        texel[min(x + 1, size - 1) * size + y] for y in range(size) for x in range(size)
    )
    assert outcome.dumps["got"] == want


@ms.needs_mac
def test_places_in_buffers(runner: ms.Runner, tmp_path: Path) -> None:
    a, b = WORDS, [word ^ 0x5A5A5A5A for word in WORDS]

    def want(n: int) -> int:
        total = 0
        for i in range(n, n + 3):
            at, more = (i, i) if i & 1 else (2 * i, 7) if i & 2 else (0, 3 * i)
            total = (total + a[at] * more) & MASK if more > 4 else total ^ a[at + 1]
        return (total * 3 + (a[n] if n & 4 else b[2]) + n) & MASK

    outcome = runner.run(
        [
            f"buf a {struct.pack('<64I', *a).hex()}",
            f"buf b {struct.pack('<64I', *b).hex()}",
            f"buf out {'00' * 4 * THREADS}",
            "kernel k places",
            f"run k {THREADS} 1 1 b:a b:b b:out",
            "commit",
            "dump out",
        ],
        tmp_path,
    )
    assert outcome.commits == ["ok"]
    got = struct.unpack(f"<{THREADS}I", outcome.dumps["out"])
    assert list(got) == [want(n) for n in range(THREADS)]
