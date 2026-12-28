"""A threadgroup buffer that the kernel no longer touches needs no length.

``-setThreadgroupMemoryLength:atIndex:`` sizes a kernel's threadgroup buffer. Metal's encoder takes
a dispatch without it, and VideoToolbox makes such ones: its transfer (``VTMTSComputeFunction1x1``)
uses the buffer only where two function constants ask for the scaling in one pass, and gives no
length where they do not. Refused, that dispatch left the picture behind macOS's login window green
(board, 2026-12-27). What is still used without a length stays refused, by name.

``tests/air_threadgroup_host.c`` dispatches one group of 4x4 threads and prints the words.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

HARNESS_SRC = ak.ROOT / "tests" / "air_threadgroup_host.c"
REFUSAL = "takes a threadgroup buffer at index 0 whose size only the dispatch can give"

SHADERS = """
#include <metal_stdlib>
using namespace metal;

constant bool in_one_pass [[function_constant(0)]];

/* The buffer behind a function constant, which the library takes as zero: false. */
kernel void gated(device uint *out [[buffer(0)]], threadgroup uint *line [[threadgroup(0)]],
                  uint tid [[thread_index_in_threadgroup]])
{
    uint v = tid + 1;
    if (in_one_pass) {
        line[tid] = v * 100;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        v = line[15 - tid];
    }
    out[tid] = v;
}

/* The same with nothing in the way. */
kernel void plain(device uint *out [[buffer(0)]], threadgroup uint *line [[threadgroup(0)]],
                  uint tid [[thread_index_in_threadgroup]])
{
    line[tid] = (tid + 1) * 100;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[tid] = line[15 - tid];
}
"""


@pytest.fixture(scope="module")
def kernels(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    ak.require_metal()
    out = tmp_path_factory.mktemp("threadgroup_unused")
    return ak.cut_bitcode(ak.compile_metal(SHADERS, out), out)


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(
        ak.HOST_DYLIB, tmp_path_factory.mktemp("threadgroup_unused_host"), HARNESS_SRC
    )


def dispatch(harness: Path, bitcode: Path, name: str, length: int) -> tuple[int, str]:
    ran = subprocess.run(
        [str(harness), str(bitcode), name, str(length)],
        cwd=ak.ROOT,
        env={**os.environ, "RWA_SOFTWARE": "1"},
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    return ran.returncode, ran.stdout + ran.stderr


@pytest.mark.parametrize("length", [0, 64])
def test_a_buffer_left_out_needs_no_length(
    harness: Path, kernels: dict[str, Path], length: int
) -> None:
    code, out = dispatch(harness, kernels["gated"], "gated", length)
    assert code == 0, out
    assert "first six words 00000001 00000002 00000003 00000004 00000005 00000006" in out, out


def test_a_buffer_in_use_is_refused_without_a_length(
    harness: Path, kernels: dict[str, Path]
) -> None:
    code, out = dispatch(harness, kernels["plain"], "plain", 0)
    assert code != 0, out
    assert REFUSAL in out, out


def test_a_buffer_in_use_works_with_its_length(harness: Path, kernels: dict[str, Path]) -> None:
    code, out = dispatch(harness, kernels["plain"], "plain", 64)
    assert code == 0, out
    # (16 - tid) * 100, in hexadecimal
    assert "first six words 00000640 000005dc 00000578 00000514 000004b0 0000044c" in out, out
