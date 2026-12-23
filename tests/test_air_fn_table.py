"""The function table of a local array, read at an index the shader computes.

``fn_table_load`` (tools/gpu/air/air_to_nir.c) answers a load of a function pointer from a
local array at an index the shader computes: the choice among every function stored into a
local, by the byte offset the load reads at. It kept 64 entries and dropped the rest in
silence -- `if (n < ARRAY_SIZE(keys))` -- so a table past 64 entries called the wrong
function for any index whose entry was dropped, and nothing said so. It now allocates for
every entry.

Two checks, because the two halves of the fault need different proofs:

- ``test_the_chain_names_every_entry`` translates an 80-entry table and reads the choice
  chain off the NIR the library prints (RWA_PRINT_CS): every entry but the default must
  appear as a comparison against its own byte offset. The capped code cannot produce that --
  it emits at most 63 comparisons for 80 entries, whichever 64 the hash order kept. The
  dispatch itself takes the shallowest path (every index is 0), because the call through the
  choice nests one conditional per entry and softpipe's interpreter caps conditional nesting
  at 32 (TGSI_EXEC_MAX_NESTING in tgsi_exec.h) -- past that its condition stack overflows,
  which is a limit of the interpreter and not of the translator.
- ``test_each_index_calls_its_own_function`` executes a table whose indices stay within that
  nesting limit and asserts each index calls its own function, so the chain the translator
  builds actually dispatches and not merely prints.

The modules are generated here as LLVM IR in Apple's AIR shape (the way MercuryPoster's
shippou kernels store `[4 x ptr]` of material functions and call `table[i]`), assembled with
llvm-as, and dispatched through tests/air_kernel_host.c against a libdtv-air.dylib relinked
from the read-only Mesa host build with the worktree's translator (build_patched_library).
Before the fix the 80-entry chain named 63 comparisons and 17 entries had none.

Skips when llvm-as, ninja or the read-only host build tree is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

SOURCES = ("air_to_nir.c", "air_intrinsics.c")

DATALAYOUT = (
    "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-"
    "v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-"
    "v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
)


def fn_table_ir(n: int) -> str:
    """A kernel with a local table of `n` function pointers, loaded at a run-time index.

    Each function returns its own number as a float, so the dispatch proves which function
    ran. The index comes from buffer 0, the result goes to buffer 1 (the harness's contract).
    """
    lines = [
        f"; A local table of {n} function pointers, read at an index the shader computes.",
        'source_filename = "fntable"',
        f'target datalayout = "{DATALAYOUT}"',
        'target triple = "air64-apple-darwin16.5.0"',
        "",
    ]
    for k in range(n):
        lines += [f"define float @f{k}() {{", f"  ret float {k + 1}.0", "}", ""]
    lines.append("define void @fntable(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {")
    lines.append(f"  %tbl = alloca [{n} x ptr], align 8")
    for k in range(n):
        lines.append(f"  %s{k} = getelementptr inbounds [{n} x ptr], ptr %tbl, i64 0, i64 {k}")
        lines.append(f"  store ptr @f{k}, ptr %s{k}, align 8")
    lines += [
        "  %t = zext i32 %tid to i64",
        "  %ii = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %t",
        "  %iv = load i32, ptr addrspace(1) %ii, align 4",
        "  %i64 = zext i32 %iv to i64",
        f"  %li = getelementptr inbounds [{n} x ptr], ptr %tbl, i64 0, i64 %i64",
        "  %fp = load ptr, ptr %li, align 8",
        "  %r = call float %fp()",
        "  %o = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t",
        "  store float %r, ptr addrspace(1) %o, align 4",
        "  ret void",
        "}",
        "",
        "!air.kernel = !{!0}",
        "!air.version = !{!1}",
        "!air.language_version = !{!2}",
        "!0 = !{ptr @fntable, !3, !4}",
        "!1 = !{i32 2, i32 4, i32 0}",
        '!2 = !{!"Metal", i32 2, i32 4, i32 0}',
        "!3 = !{}",
        "!4 = !{!5, !6, !7}",
        '!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", '
        '!"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", '
        'i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"in"}',
        '!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", '
        '!"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", '
        'i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}',
        '!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", '
        '!"air.arg_name", !"tid"}',
    ]
    return "\n".join(lines) + "\n"


def assemble(llvm_as: str, n: int, out: Path) -> Path:
    src = out / f"fntable{n}.ll"
    src.write_text(fn_table_ir(n))
    bc = out / f"fntable{n}.bc"
    done = subprocess.run([llvm_as, "-o", str(bc), str(src)], capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    return bc


@pytest.fixture(scope="module")
def dylib(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.patched_library(tmp_path_factory, *SOURCES)


@pytest.fixture(scope="module")
def harness(dylib: Path, tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.build_harness(dylib, tmp_path_factory.mktemp("fntable_harness"))


@pytest.fixture(scope="module")
def llvm_as() -> str:
    found = ak.find_llvm_as()
    if found is None:
        pytest.skip("llvm-as not found")
    return found


def test_each_index_calls_its_own_function(harness: Path, llvm_as: str, tmp_path: Path) -> None:
    """Every index in a 32-entry window of an 80-entry table calls its own function.

    The indices stay within softpipe's conditional-nesting limit (32), so the dispatch is
    safe to execute; the table itself is past the old 64-entry cap.
    """
    n = 80
    bc = assemble(llvm_as, n, tmp_path)
    indices = list(range(32))
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<i", v) for v in indices))
    out = tmp_path / "out.bin"
    done = ak.run_kernel(harness, bc, "fntable", len(indices), inp, out, software=True)
    assert done.returncode == 0, f"{done.stdout[-400:]} {done.stderr[-400:]}"
    got = struct.unpack(f"<{len(indices)}f", out.read_bytes()[: 4 * len(indices)])
    wrong = [(i, g) for i, g in zip(indices, got, strict=True) if g != float(i + 1)]
    assert not wrong, f"{len(wrong)} of {len(indices)} wrong; first: {wrong[0]}"


def test_the_chain_names_every_entry(harness: Path, llvm_as: str, tmp_path: Path) -> None:
    """The choice chain compares the load's offset against every entry but the default.

    Entry i sits at byte offset 8*i, so the chain must compare against 8*i for i in 0..78,
    entry 79 being the default the chain falls to. The dispatch takes the shallowest path
    (every index is 0) so the interpreter never nests past its limit; the chain is printed
    before the draw runs.
    """
    n = 80
    bc = assemble(llvm_as, n, tmp_path)
    inp = tmp_path / "in.bin"
    inp.write_bytes(b"".join(struct.pack("<i", 0) for _ in range(8)))
    done = ak.run_kernel(
        harness,
        bc,
        "fntable",
        8,
        inp,
        tmp_path / "out.bin",
        software=True,
        extra_env={"RWA_PRINT_CS": "1"},
    )
    assert done.returncode == 0, f"{done.stdout[-400:]} {done.stderr[-400:]}"
    text = done.stdout + done.stderr
    compared = {int(m.group(1), 16) for m in re.finditer(r"ine %\d+, %\d+ \(0x([0-9a-f]+)\)", text)}
    want = {8 * i for i in range(n - 1)}
    assert compared == want, (
        f"the chain compares {len(compared)} offsets, want {len(want)}; "
        f"missing: {sorted(want - compared)[:8]}, extra: {sorted(compared - want)[:8]}"
    )
