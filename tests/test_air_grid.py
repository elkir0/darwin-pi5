"""The pieces a grid that its groups do not divide is cut into for a kernel with a barrier.

Metal's ``-dispatchThreads:threadsPerThreadgroup:`` is run by tools/gpu/air/air_metal.c
(rwa_dispatch_buffers) as whole groups guarded on the thread count -- which V3D's barrier does not
come back from, the threads past the edge never reaching it -- or, for a kernel whose workgroups
meet at a barrier, as pieces of whole groups, each with the group size its threads really have
(grid_pieces). softpipe does not hang without the pieces, so the output alone does not show them:
``tests/air_grid_host.c`` keeps a pipeline across its dispatches with ``RWA_PRINT_CS=1`` on, the
library's own trace of the compute states it compiles (a line each: the group size, and whether it
is guarded or a piece), so the variants made are counted beside the words the kernels wrote.

* a kernel with a barrier never has a guarded variant: its pieces are made, as many as the grid has
  kinds of groups, and none again when the same grid is dispatched once more;
* a kernel without one is one guarded variant, whatever the count, as before: one compile for all
  sizes;
* in both every thread of the grid runs once, and each group counts its own threads: the pieces
  tile the grid, nothing run twice and nothing left out.

Over the build for V3D the same jobs compile the shaders of the pieces (the fake kernel runs none).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path

import pytest

from tests import air_kernels as ak

HOST_SRC = ak.ROOT / "tests" / "air_grid_host.c"
SOURCES = ("air_metal.c", "air_to_nir.c", "air_intrinsics.c")

Size = tuple[int, int, int]
# a kernel, its grid in threads, the group size in threads, and P (a count the groups do not
# divide: Metal's -dispatchThreads:) or W (whole groups: -dispatchThreadgroups:)
Job = tuple[str, Size, Size, str]

SHADERS = """
#include <metal_stdlib>
using namespace metal;

/* The workgroup meets at a barrier. Its first thread zeroes the group's word of threadgroup
   memory, every thread counts itself there once, and after another barrier the first thread adds
   the word to the group's word of the output; every thread also counts itself once in the word of
   its own place in the grid. */
kernel void meets(device atomic_uint *out [[buffer(0)]],
                  threadgroup atomic_uint *mine [[threadgroup(0)]],
                  uint3 at [[thread_position_in_grid]],
                  uint3 grid [[threads_per_grid]],
                  uint3 group [[threadgroup_position_in_grid]],
                  uint3 groups [[threadgroups_per_grid]],
                  uint index [[thread_index_in_threadgroup]])
{
    uint n = at.x + grid.x * (at.y + grid.y * at.z);
    uint g = group.x + groups.x * (group.y + groups.y * group.z);

    if (index == 0)
        atomic_store_explicit(&mine[0], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    atomic_fetch_add_explicit(&mine[0], 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (index == 0)
        atomic_fetch_add_explicit(&out[grid.x * grid.y * grid.z + g],
                                  atomic_load_explicit(&mine[0], memory_order_relaxed),
                                  memory_order_relaxed);
    atomic_fetch_add_explicit(&out[n], 1u, memory_order_relaxed);
}

/* No barrier: a thread counts itself in the word of its place in the grid. */
kernel void lone(device atomic_uint *out [[buffer(0)]],
                 uint3 at [[thread_position_in_grid]],
                 uint3 grid [[threads_per_grid]])
{
    uint n = at.x + grid.x * (at.y + grid.y * at.z);

    atomic_fetch_add_explicit(&out[n], 1u, memory_order_relaxed);
}
"""

TRACE = re.compile(
    r"rwa: compute (\S+) for a group of (\d+)x(\d+)x(\d+) \(RWA_PRINT_CS\): \d+ resources"
    r"(?:, (guarded|a piece))?"
)

MEETS: Job = (
    "meets",
    (100, 50, 1),
    (16, 8, 1),
    "P",
)  # six whole groups of x and one of 4: the same of y and one of 2
LONE: Job = ("lone", (100, 50, 1), (16, 8, 1), "P")
WHOLE: Job = ("meets", (64, 8, 4), (8, 4, 2), "W")


def ceil(a: int, b: int) -> int:
    return -(-a // b)


def spans(threads: int, size: int) -> list[tuple[int, int]]:
    """The runs of groups along an axis, (how many, how wide): the whole ones, then the last."""
    whole, rest = divmod(threads, size)
    return ([(whole, size)] if whole else []) + ([(1, rest)] if rest else [])


def pieces(grid: Size, group: Size) -> list[Size]:
    """The group sizes of the pieces of a grid (grid_pieces), as the library makes them."""
    return [
        (x, y, z)
        for _, z in spans(grid[2], group[2])
        for _, y in spans(grid[1], group[1])
        for _, x in spans(grid[0], group[0])
    ]


def counts(grid: Size, group: Size) -> list[int]:
    """The threads of each group of the grid, x first, as the kernels number groups."""
    return [
        min(group[0], grid[0] - x * group[0])
        * min(group[1], grid[1] - y * group[1])
        * min(group[2], grid[2] - z * group[2])
        for z in range(ceil(grid[2], group[2]))
        for y in range(ceil(grid[1], group[1]))
        for x in range(ceil(grid[0], group[0]))
    ]


def expected(job: Job) -> list[int]:
    """The output buffer of a job: a word a thread, 1 where it counted itself, then a word a group,
    its threads -- which only meets writes."""
    kernel, grid, group, _ = job
    groups = ceil(grid[0], group[0]) * ceil(grid[1], group[1]) * ceil(grid[2], group[2])
    return [1] * (grid[0] * grid[1] * grid[2]) + (
        counts(grid, group) if kernel == "meets" else [0] * groups
    )


def variants_kept() -> int:
    """RWA_COMPUTE_VARIANTS in tools/gpu/air/air_metal.c, read: a pipeline's places for variants."""
    found = re.search(
        r"^#define RWA_COMPUTE_VARIANTS (\d+)$",
        (ak.AIR_INCLUDE / "air_metal.c").read_text(encoding="utf-8"),
        re.M,
    )
    assert found, "RWA_COMPUTE_VARIANTS is not where it was"
    return int(found[1])


@dataclass(frozen=True)
class Variant:
    kernel: str
    block: Size
    kind: str | None  # "guarded", "a piece", or None for whole groups


@dataclass(frozen=True)
class Done:
    words: list[list[int]]  # a job's output buffer, in order
    variants: list[Variant]
    log: str


def dispatch(
    host: Path,
    modules: dict[str, Path],
    jobs: list[Job],
    where: Path,
    clean: dict[str, str] | None = None,
    **env: str,
) -> Done:
    """The jobs run by the harness in `where`; `clean` is the environment to start from when the
    caller's own has switches of the library in it (the default is this one's)."""
    script = "".join(
        f"{k} {t[0]} {t[1]} {t[2]} {g[0]} {g[1]} {g[2]} {how}\n" for k, t, g, how in jobs
    )
    done = subprocess.run(
        [str(host), *(str(modules[k]) for k in sorted({job[0] for job in jobs}))],
        input=script,
        cwd=where,
        env={**(os.environ if clean is None else clean), **ak.ALWAYS_ENV, **env},
        capture_output=True,
        text=True,
        timeout=600,
        check=False,
    )
    assert done.returncode == 0 and done.stdout.splitlines()[-1:] == [
        f"grid: {len(jobs)} jobs, 0 failed"
    ], done.stdout[-3000:] + done.stderr[-4000:]
    lines = done.stdout.splitlines()[1:-1]
    assert len(lines) == len(jobs), done.stdout[-3000:]
    words = [[int(w) for w in line.split(":", 1)[1].split()] for line in lines]
    variants = [
        Variant(m[1], (int(m[2]), int(m[3]), int(m[4])), m[5]) for m in TRACE.finditer(done.stderr)
    ]
    return Done(words, variants, done.stderr)


@pytest.fixture(scope="module")
def home(
    tmp_path_factory: pytest.TempPathFactory,
) -> tuple[Path, dict[str, Path], Path]:
    """The harness over a library with this worktree's translator, the kernels cut out of a
    .metallib one module each (as Metal hands a driver a function's bytes), and their directory."""
    ak.require_metal()
    library = ak.patched_library(tmp_path_factory, *SOURCES)
    where = tmp_path_factory.mktemp("air_grid")
    harness = ak.build_harness(library, where, HOST_SRC)
    return harness, ak.cut_bitcode(ak.compile_metal(SHADERS, where), where), where


TRACE_ENV = {"RWA_PRINT_CS": "1", "MESA_LOG_FILE": "/dev/null"}
FOUR = [(16, 8, 1), (4, 8, 1), (16, 2, 1), (4, 2, 1)]
EIGHT = [
    (4, 4, 4), (1, 4, 4), (4, 3, 4), (1, 3, 4),
    (4, 4, 3), (1, 4, 3), (4, 3, 3), (1, 3, 3),
]  # fmt: skip


def test_a_kernel_with_a_barrier_is_never_guarded_and_its_pieces_tile_the_grid(
    home: tuple[Path, dict[str, Path], Path],
) -> None:
    host, modules, where = home
    jobs = [
        MEETS,  # four kinds of groups
        MEETS,  # once more: nothing is compiled again
        ("meets", (13, 11, 7), (4, 4, 4), "P"),  # eight kinds
        ("meets", (5, 3, 2), (8, 4, 2), "P"),  # a grid smaller than one group: one piece
        (
            "meets",
            (13, 8, 4),
            (4, 4, 4),
            "P",
        ),  # its two kinds of groups are the eight's: nothing new
        WHOLE,
        ("meets", (8, 8, 8), (4, 4, 4), "W"),  # whole groups of a piece's size: not that piece
    ]
    done = dispatch(host, modules, jobs, where, RWA_SOFTWARE="1", **TRACE_ENV)

    # every piece is a variant of its own, and no guarded one: whole groups of the size asked for
    # (the first piece of each grid) are pieces too, their ids offset by the piece's first group --
    # and a whole grid of that size is another variant, the kind being half of what makes one
    assert done.variants == [Variant("meets", b, "a piece") for b in FOUR + EIGHT + [(5, 3, 2)]] + [
        Variant("meets", (8, 4, 2), None),
        Variant("meets", (4, 4, 4), None),
    ]
    assert done.words == [expected(job) for job in jobs]


def test_a_kernel_without_a_barrier_is_one_guarded_variant(
    home: tuple[Path, dict[str, Path], Path],
) -> None:
    host, modules, where = home
    jobs = [
        LONE,
        ("lone", (101, 51, 1), (16, 8, 1), "P"),
        ("lone", (99, 3, 1), (16, 8, 1), "P"),
        ("lone", (160, 80, 1), (16, 8, 1), "W"),
    ]
    done = dispatch(host, modules, jobs, where, RWA_SOFTWARE="1", **TRACE_ENV)

    # the count is read where it runs: the three partial grids share the one compile, of the size
    # asked for; whole groups of that size are the other variant, as they always were
    assert done.variants == [
        Variant("lone", (16, 8, 1), "guarded"),
        Variant("lone", (16, 8, 1), None),
    ]
    assert done.words == [expected(job) for job in jobs]


def test_the_pieces_are_made_again_once_the_pipeline_has_dropped_them(
    home: tuple[Path, dict[str, Path], Path],
) -> None:
    """A pipeline keeps a limited number of variants and drops the least recently used. More kinds
    of groups than it keeps places make the pieces again, and no word is wrong -- not when a grid
    comes back after its pieces were dropped for another's, which were dropped in turn."""
    host, modules, where = home
    shapes: list[Job] = [
        (
            "meets",
            (3 * (4 + i % 3) + 1 + i % 2, 5 * (3 + i % 2) + 1, 3),
            (4 + i % 3, 3 + i % 2, 2),
            "P",
        )
        for i in range(14)
    ]
    kinds = {b for _, grid, group, _ in shapes for b in pieces(grid, group)}
    jobs = shapes + shapes[::-1] + shapes[::3]
    done = dispatch(host, modules, jobs, where, RWA_SOFTWARE="1", **TRACE_ENV)

    assert {v.kind for v in done.variants} == {"a piece"}
    # every shape partial in each direction, and more kinds of groups among them than places
    assert all(len(pieces(grid, group)) == 8 for _, grid, group, _ in shapes)
    assert len(kinds) > variants_kept()
    # so some were dropped, and made again for the grids that came back
    assert len(done.variants) > variants_kept() and len(done.variants) >= len(kinds)
    assert done.words == [expected(job) for job in jobs]


def test_over_the_build_for_v3d_the_shaders_of_the_pieces_compile(
    home: tuple[Path, dict[str, Path], Path], tmp_path_factory: pytest.TempPathFactory
) -> None:
    """The V3D over the fake kernel runs no shader: what is checked is in its compiler's listing
    (V3D_DEBUG=cs) -- a QPU program for every piece, each with the kernel's two barriers -- and that
    each dispatch came back."""
    _, modules, where = home
    library = ak.patched_library(tmp_path_factory, *SOURCES, tree_name="mesa-host-v3d")
    host = ak.build_harness(library, tmp_path_factory.mktemp("air_grid_v3d"), HOST_SRC)
    jobs = [
        MEETS,
        ("meets", (13, 11, 7), (4, 4, 4), "P"),
        ("meets", (5, 3, 2), (8, 4, 2), "P"),
        LONE,
        WHOLE,
    ]
    clean = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}
    done = dispatch(host, modules, jobs, where, clean=clean, RWA_PRINT_CS="1", V3D_DEBUG="cs")

    assert [v.kind for v in done.variants] == ["a piece"] * 13 + ["guarded", None]
    assert [v.block for v in done.variants[:4]] == FOUR
    # a listing for each variant the library said it compiled: the compiler prints a program from
    # its NIR to its QPU code under one first header
    programs = [
        p
        for p in re.split(r"(?=MESA_SHADER_COMPUTE prog \d+ NIR:)", done.log)
        if p.startswith("MESA_SHADER_COMPUTE prog")
    ]
    assert len(programs) == len(done.variants)
    assert all("QPU:" in p for p in programs)
    # meets' TSY barrier is in every piece of it and in its whole-grid variant; lone, which is
    # guarded, has none
    assert ["barrierid syncb" in p for p in programs] == [True] * 13 + [False, True]
    for wrong in ("ailed to compile", "did not finish", "is refused", "refused"):
        assert wrong not in done.log, done.log[-3000:]
