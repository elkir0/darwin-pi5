"""The accounting behind the Metal plug-in's ``MTLHeap``, compiled and tested on the host.

``tools/gpu/metal/heap_account.h`` is pure C: the free ranges of a heap, first fit at an
alignment, the space given back when a resource made from the heap is released, and the sizes
``-heapBufferSizeAndAlignWithLength:`` and ``-heapTextureSizeAndAlignWithDescriptor:`` answer.
``tools/gpu/metal/tests/heap_account_host.c`` checks it under AddressSanitizer and
UndefinedBehaviorSanitizer and ends with ``N checks, F failed``.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
METAL = ROOT / "tools" / "gpu" / "metal"
HOST_SOURCE = METAL / "tests" / "heap_account_host.c"
MIN_CHECKS = 54  # the checks the suite runs today: it may only grow

BUILD_FLAGS = [
    "-std=c11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]


@pytest.fixture(scope="module")
def host_binary(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no C compiler on this host")
    out = tmp_path_factory.mktemp("heap") / "heap_account_host"
    subprocess.run(
        [cc, *BUILD_FLAGS, "-I", str(METAL), str(HOST_SOURCE), "-o", str(out)],
        check=True,
        capture_output=True,
        text=True,
    )
    return out


def test_heap_accounting_checks_pass(host_binary: Path) -> None:
    run = subprocess.run([str(host_binary)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]
    last = re.search(r"(\d+) checks, (\d+) failed", run.stdout)
    assert last, run.stdout[-500:]
    assert int(last.group(2)) == 0
    assert int(last.group(1)) >= MIN_CHECKS
