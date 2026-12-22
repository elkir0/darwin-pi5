"""Which image hears yes to a GPU family (``dtvmetal_auto=N``), compiled and tested on the host.

``tools/gpu/metal/answers.h`` is pure C: the kind of the image that asks, by its path, and the
rule table.  ``tools/gpu/metal/tests/answers_host.c`` checks every image against every family and
every bit of the argument, under AddressSanitizer and UndefinedBehaviorSanitizer.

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


def test_rule_table(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no C compiler on this host")
    out = tmp_path / "answers_host"
    source = METAL / "tests" / "answers_host.c"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, "-I", str(METAL), str(source), "-o", str(out)],
        capture_output=True,
        text=True,
    )
    assert built.returncode == 0, built.stderr
    run = subprocess.run([str(out)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]
    assert re.search(r"^[1-9]\d{4} checks, 0 failed$", run.stdout, re.MULTILINE), run.stdout[-500:]


def test_a_list_on_the_boot_line_wins() -> None:
    """Each named list takes its own bit away from ``dtvmetal_auto=``."""
    source = (METAL / "DtvMetalDevice.m").read_text()
    for arg, bit in {
        "dtvmetal_apple5=": "RW_AUTO_OPENGL",
        "dtvmetal_mac2=": "RW_AUTO_MAC2",
        "dtvmetal_ci=": "RW_AUTO_CORE_IMAGE",
        "dtvmetal_apple2=": "RW_AUTO_APPLE2",
    }.items():
        assert f'(rw_named_here("{arg}") >= 0 ? {bit} : 0)' in source, arg
