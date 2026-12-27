"""A kernel's arrays leave private memory when its loops have a small fixed count.

Private memory is the V3D's memory: a load or a store of it is an access like a buffer's.
VideoToolbox's pixel transfer made 900 of them for eight pixels, for want of unrolling two loops,
one of eight turns and one of two that a flag ends (``first``, true and then false).  At 95 ms a
frame VLC got ten images a second of a film of thirty, left out each one as too late, and stayed
on the first.  ``unroll_private_loops`` (``tools/gpu/air/air_to_nir.c``) unrolls such loops, and
keeps the result only where no private memory is left; ``AIR_KEEP_LOOPS=1`` leaves them.

What the V3D's compiler is given is read (``V3D_DEBUG=cs``); softpipe and this Mac's own GPU
compute the results.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_to_nir.c", "air_metal.c")
THREADS = 16
INPUT = [float((7 * i) % 64) for i in range(64)]

METAL = """
#include <metal_stdlib>
using namespace metal;
// as the compiler leaves a loop whose count hangs on a function constant
#define ROLLED _Pragma("clang loop unroll(disable) vectorize(disable)")
#define KERNEL(NAME)                                                                              \\
    kernel void NAME(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],       \\
                     uint t [[thread_position_in_grid]])

static void tell(thread const float2 *held, device float *out, uint t)
{
    ROLLED for (uint i = 0; i < 8; i++)
        out[t * 8 + i] = held[i].x * 64 + held[i].y;
}

KERNEL(eight_turns)
{
    float2 held[8];
    ROLLED for (uint i = 0; i < 8; i++)
        held[i] = float2(in[(t + i) % 64], i);
    tell(held, out, t);
}

KERNEL(two_turns_by_a_flag)
{
    float2 held[8];
    ROLLED for (uint i = 0; i < 8; i++)
        held[i] = float2(0, i);
    bool first = true;
    uint at = 0;
    ROLLED while (true) {
        ROLLED for (uint i = 0; i < 4; i++)
            held[at + i].x += in[(t + at + i) % 64];
        if (!first)
            break;
        first = false;
        at = 4;
    }
    tell(held, out, t);
}

// what must stay: a count, and a place, known only as the kernel runs
KERNEL(turns_from_a_buffer)
{
    float2 held[8];
    ROLLED for (uint i = 0; i < 8; i++)
        held[i] = float2(0, i);
    ROLLED for (uint i = 0; i < uint(in[t]) % 9; i++)
        held[i].x = in[(t + i) % 64];
    tell(held, out, t);
}

KERNEL(a_place_from_a_buffer)
{
    float2 held[8];
    ROLLED for (uint i = 0; i < 8; i++)
        held[i] = float2(0, i);
    held[uint(in[t]) % 8].x = 5;
    tell(held, out, t);
}
"""


def expected(kernel: str) -> list[float]:
    out = []
    for t in range(THREADS):
        value = [INPUT[(t + i) % 64] for i in range(8)]
        if kernel == "turns_from_a_buffer":
            value = [v if i < INPUT[t] % 9 else 0 for i, v in enumerate(value)]
        elif kernel == "a_place_from_a_buffer":
            value = [5 if i == INPUT[t] % 8 else 0 for i in range(8)]
        out += [v * 64 + i for i, v in enumerate(value)]
    return out


GONE = ("eight_turns", "two_turns_by_a_flag")
KEPT = ("turns_from_a_buffer", "a_place_from_a_buffer")


@pytest.fixture(scope="module")
def metallib(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_metal()
    return ak.compile_metal(METAL, tmp_path_factory.mktemp("private_loops"))


@pytest.fixture(scope="module")
def modules(metallib: Path) -> dict[str, Path]:
    return ak.cut_bitcode(metallib, metallib.parent)


@pytest.fixture(scope="module")
def harnesses(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    return {
        name: ak.build_harness(
            ak.patched_library(tmp_path_factory, *SOURCES, tree_name=tree),
            tmp_path_factory.mktemp(name),
        )
        for name, tree in (("softpipe", "mesa-host"), ("v3d", "mesa-host-v3d"))
    }


def private(harness: Path, module: Path, kernel: str, out: Path, **env: str) -> tuple[int, int]:
    """The accesses to private memory and the loops that the V3D's compiler is given."""
    (out / "in.bin").write_bytes(struct.pack("<64f", *INPUT))
    files = (out / "in.bin", out / "out.bin")
    done = ak.run_kernel(
        harness, module, kernel, 1, *files, software=False, extra_env={"V3D_DEBUG": "cs", **env}
    )
    assert done.returncode == 0, done.stderr[-2000:]
    given = done.stderr.split(" NIR:")[1]
    return len(re.findall(r"@(?:load|store)_scratch\b", given)), given.count("loop {")


@pytest.mark.parametrize("kernel", GONE)
def test_no_private_memory_and_no_loop(
    harnesses: dict[str, Path], modules: dict[str, Path], tmp_path: Path, kernel: str
) -> None:
    accesses, loops = private(
        harnesses["v3d"], modules[kernel], kernel, tmp_path, AIR_KEEP_LOOPS="1"
    )
    assert accesses and loops, "the kernel has no loop over private memory to begin with"
    assert private(harnesses["v3d"], modules[kernel], kernel, tmp_path) == (0, 0)


@pytest.mark.parametrize("kernel", KEPT)
def test_what_is_not_known_stays_as_it_was(
    harnesses: dict[str, Path], modules: dict[str, Path], tmp_path: Path, kernel: str
) -> None:
    as_it_was = private(harnesses["v3d"], modules[kernel], kernel, tmp_path, AIR_KEEP_LOOPS="1")
    assert as_it_was[0] and as_it_was[1]
    assert private(harnesses["v3d"], modules[kernel], kernel, tmp_path) == as_it_was


@pytest.mark.parametrize("kernel", GONE + KEPT)
def test_results(
    harnesses: dict[str, Path], modules: dict[str, Path], tmp_path: Path, kernel: str
) -> None:
    (tmp_path / "in.bin").write_bytes(struct.pack("<64f", *INPUT))
    files = (tmp_path / "in.bin", tmp_path / "out.bin")
    done = ak.run_kernel(
        harnesses["softpipe"], modules[kernel], kernel, THREADS, *files, software=True
    )
    assert done.returncode == 0, done.stderr[-2000:]
    got = struct.unpack_from(f"<{THREADS * 8}f", files[1].read_bytes())
    assert list(got) == expected(kernel)


def test_the_macs_own_answers(metallib: Path, tmp_path: Path) -> None:
    (tmp_path / "in.bin").write_bytes(struct.pack("<64f", *INPUT))
    answers = ak.mac_answers(metallib, list(GONE + KEPT), THREADS, tmp_path / "in.bin", tmp_path)
    for kernel, data in answers.items():
        assert list(struct.unpack_from(f"<{THREADS * 8}f", data)) == expected(kernel), kernel
