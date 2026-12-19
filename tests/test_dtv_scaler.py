"""The CPU copy and nearest-neighbour scaler of the kernel, compiled and tested on the host.

``iokit/Kernel/arm/dtv_scaler_copy.c`` and ``iokit/Kernel/arm/dtv_scaler_copy.h`` are added to XNU
by patch 0074 (``AppleM2ScalerCSCDriver``).  The clone of XNU is not in the repository
(``scripts/fetch-xnu.sh``).  The tests take the two files out of the patches, as the series leaves
them: for each, the part of every patch that touches it, applied in order to a temporary directory.
First, ``dtv_scaler_copy.c`` is compiled alone with XNU's warning flags and must succeed with no
output.  Second, it is built unchanged with ``tests/dtv_scaler_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, which exits 0 and prints ``scaler: N checks passed`` on its last line.

``DTV_SCALER_PATCHES`` names other directories of patches, separated by ``os.pathsep``.

SPDX-License-Identifier: MIT
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from tests.test_dtv_v3d import KERNEL_WFLAGS, compiler, is_clang, part_of_patch

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "dtv_scaler_host.c"
# The scaler copy routine in XNU, header first and implementation last.
SOURCES = (
    "iokit/Kernel/arm/dtv_scaler_copy.h",
    "iokit/Kernel/arm/dtv_scaler_copy.c",
)
# Number of checks currently executed by tests/dtv_scaler_host.c.
MIN_CHECKS = 70


def patch_dirs() -> list[Path]:
    raw = os.environ.get("DTV_SCALER_PATCHES", str(ROOT / "patches"))
    return [Path(part) for part in raw.split(os.pathsep) if part]


def file_of_patches(directory: Path, path: str) -> bytes | None:
    """The content of ``path`` as the patches leave it: None when none touches it."""
    dirs = patch_dirs()
    patches = sorted(patch for d in dirs for patch in d.glob("*.patch"))
    if not patches:
        return None
    if not shutil.which("git"):
        pytest.skip("no git: the parts of the patches are applied with git apply")
    touched = False
    for patch in patches:
        part = part_of_patch(patch, path)
        if part is None:
            continue
        # Outside a repository, git apply changes the files of the directory, as patch does.
        (directory / "part.patch").write_bytes(part)
        applied = subprocess.run(
            ["git", "apply", "--whitespace=nowarn", "part.patch"],
            cwd=directory,
            capture_output=True,
            check=False,
        )
        assert applied.returncode == 0, f"{patch.name}: {applied.stderr.decode(errors='replace')}"
        touched = True
    return (directory / path).read_bytes() if touched else None


def sources(directory: Path) -> list[Path]:
    """The two files of the scaler copy routine, from the patches, written flat in the directory."""
    dirs = patch_dirs()
    files: list[Path] = []
    for path in SOURCES:
        content = file_of_patches(directory, path)
        if content is None:
            pytest.skip(f"no patch of {[str(d) for d in dirs]} touches {path}")
        dest = directory / Path(path).name
        dest.write_bytes(content)
        files.append(dest)
    return files


def test_scaler_copy_compiles_with_kernel_warning_flags(tmp_path: Path) -> None:
    files = sources(tmp_path)
    cc = compiler()
    if not is_clang(cc):
        pytest.skip(f"{cc} is not clang: -Weverything requires clang")
    obj = tmp_path / "dtv_scaler_copy.o"
    built = subprocess.run(
        [
            cc,
            *KERNEL_WFLAGS,
            f"-I{files[0].parent}",
            "-c",
            str(files[-1]),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert built.stdout == b"", built.stdout.decode(errors="replace")
    assert built.stderr == b"", built.stderr.decode(errors="replace")


def test_scaler_copy_on_host(tmp_path: Path) -> None:
    files = sources(tmp_path)
    cc = compiler()
    binary = tmp_path / "dtv_scaler_host"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{files[0].parent}",
            str(HOST_SOURCE),
            str(files[-1]),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    lines = ran.stdout.decode().splitlines()
    assert ran.returncode == 0, ran.stdout.decode() + ran.stderr.decode()
    assert lines, "the harness printed nothing"
    match = re.fullmatch(r"scaler: (\d+) checks passed", lines[-1])
    assert match is not None, lines[-10:]
    checks = int(match.group(1))
    assert checks >= MIN_CHECKS, checks
