"""The memory the GPU may really hold (``dtvgpu_mem=`` or an eighth of ``hw.memsize``).

``tools/gpu/metal/gpu_memory.h`` is pure C: the boot argument in MiB (the unit the kernel's own
quota reads it in, patch 0201), else an eighth of the machine's memory, never under 512 MiB and
never over 4 GiB. ``tools/gpu/metal/tests/gpu_memory_host.c`` checks the table under
AddressSanitizer and UndefinedBehaviorSanitizer; the wiring of the device's two answers to it is
checked here against the source, and through the device itself in
``tests/test_metal_device.py``.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

METAL = Path(__file__).resolve().parents[1] / "tools" / "gpu" / "metal"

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


def test_size_table(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no C compiler on this host")
    out = tmp_path / "gpu_memory_host"
    source = METAL / "tests" / "gpu_memory_host.c"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, "-I", str(METAL), str(source), "-o", str(out)],
        capture_output=True,
        text=True,
    )
    assert built.returncode == 0, built.stderr
    run = subprocess.run([str(out)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]
    assert re.search(r"^[1-9]\d* checks, 0 failed$", run.stdout, re.MULTILINE), run.stdout[-500:]


def test_the_device_answers_from_it() -> None:
    """Both answers come from the header, read once; maxBufferLength keeps its placeholder."""
    source = (METAL / "DtvMetalDevice.m").read_text()
    assert '#include "gpu_memory.h"' in source
    assert "- (uint64_t)recommendedMaxWorkingSetSize { return rw_gpu_memory_size(); }" in source
    assert "- (uint64_t)sharedMemorySize             { return rw_gpu_memory_size(); }" in source
    assert "recommendedMaxWorkingSetSize { return 512" not in source
    assert "sharedMemorySize             { return 512" not in source
    assert "return 256ULL << 20;" in source  # maxBufferLength, unchanged
