"""What the V3D's compiler makes of a kernel, where only the board shows that it is wrong.

Two faults that softpipe cannot have and that the fake kernel cannot see, as it runs no shader:
all the values were right on the Mac and some were wrong on the Pi 5 (``m27-hw-59``).  Both are
plain in the code the compiler prints (``V3D_DEBUG=cs``):

* a 32-bit multiply is ``multop``, which leaves half of its work in the register RTOP, then
  ``umul24``, which adds it and clears it.  Mesa put a condition on the second alone, so RTOP kept
  its value in the threads that were masked out and the next multiply added it (Mesa patch 0021);
* a threadgroup buffer has the size the dispatch gives it.  The compiler was not told that there
  would be one, so the kernel had no base for that memory: it used address 0.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from tests import air_kernels as ak

SHADERS = """
#include <metal_stdlib>
using namespace metal;

kernel void multiply_in_a_branch(device const uint *in [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint t [[thread_position_in_grid]])
{
    uint v = in[t], r = v;
    if (v & 2)
        r = v * 2654435761u;
    else
        out[t + 1024] = v;
    out[t] = r ^ ((v & 0xffff) * 3);
}

kernel void threadgroup_buffer(device const uint *in [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               threadgroup uint *shared [[threadgroup(0)]],
                               uint t [[thread_position_in_grid]])
{
    shared[in[t] & 3] = t;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[t] = shared[in[t] & 3];
}
"""


@pytest.fixture(scope="module")
def code(tmp_path_factory: pytest.TempPathFactory) -> dict[str, str]:
    """The compiler's own listing of each kernel: NIR, its instructions and the QPU's."""
    ak.require_v3d()
    ak.require_metal()
    out = tmp_path_factory.mktemp("v3d_code")
    harness = ak.build_harness(ak.V3D_DYLIB, out)
    (out / "in.bin").write_bytes(bytes(range(64)))
    listing = {}
    for name, module in ak.cut_bitcode(ak.compile_metal(SHADERS, out), out).items():
        done = run(harness, module, name, out)
        assert done.returncode == 0, done.stderr[-4000:]
        listing[name] = done.stderr
    return listing


def run(harness: Path, module: Path, name: str, out: Path):
    debug = {"V3D_DEBUG": "cs"}
    files = (out / "in.bin", out / "out.bin")
    return ak.run_kernel(harness, module, name, 4, *files, software=False, extra_env=debug)


def test_no_multiply_that_reads_rtop_is_conditional(code: dict[str, str]) -> None:
    listing = code["multiply_in_a_branch"]
    assert re.search(r"\bmultop\b", listing), "no 32-bit multiply in this kernel any more"
    assert re.search(r"\bmov\.ifn?[ab]\b", listing), "no branch in this kernel any more"
    assert not re.findall(r"\bumul24\.if\w+", listing)


def test_threadgroup_memory_has_a_base(code: dict[str, str]) -> None:
    listing = code["threadgroup_buffer"]
    assert "@store_shared" in listing
    assert "ldunif (shared_offset)" in listing
