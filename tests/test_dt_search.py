"""Host test of SecureDTFindEntry, pexpert/gen/device_tree.c: searches on several cores at once.

``tests/dt_search_host.c`` includes ``device_tree.c`` itself over empty kernel headers and
searches one tree from eight threads, under ThreadSanitizer. With the position of the search in
a global, as Apple's code has it, the searches walk out of the tree (the kernel panics there) or
miss their node.

The test skips when the checkout is without the dtv patches.
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
PEXPERT = ROOT / "third_party" / "xnu" / "pexpert"
SOURCE = PEXPERT / "gen" / "device_tree.c"
HOST_SOURCE = ROOT / "tests" / "dt_search_host.c"

# what device_tree.c includes and the host test defines itself; pexpert/device_tree.h is real
STUBS = [
    "pexpert/protos.h",
    "pexpert/boot.h",
    "mach/mach_types.h",
    "mach/vm_types.h",
    "mach/machine/vm_types.h",
    "kern/debug.h",
    "kern/kern_types.h",
    "kern/kalloc.h",
    "libkern/kernel_mach_header.h",
    "os/overflow.h",
    "sys/appleapiopts.h",
]

if not SOURCE.is_file():
    pytest.skip("third_party/xnu is not fetched", allow_module_level=True)
if "startingP" in SOURCE.read_text(errors="replace"):
    pytest.skip("third_party/xnu is without the dtv patches", allow_module_level=True)


def build_and_run(source: Path, tmp_path: Path) -> subprocess.CompletedProcess[str]:
    names = (os.environ.get("CC"), "clang", "cc")
    compiler = next((c for c in names if c and shutil.which(c)), None)
    if compiler is None:
        pytest.skip("no host C compiler: install clang")
    stubs = tmp_path / "stubs"
    for name in STUBS:
        (stubs / name).parent.mkdir(parents=True, exist_ok=True)
        (stubs / name).write_text("")
    binary = tmp_path / "dt_search_host"
    built = subprocess.run(
        [compiler, "-std=gnu11", "-Wall", "-Wno-sign-compare", "-Werror", "-g", "-O1"]
        + ["-fsanitize=thread", "-pthread"]
        + [f"-I{stubs}", f"-I{source.parent}", f"-I{PEXPERT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


def test_searches_on_several_cores_find_their_node(tmp_path: Path) -> None:
    ran = build_and_run(SOURCE, tmp_path)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert ran.stdout.splitlines()[-1].endswith("searches, 0 failed"), ran.stdout
