"""The SGIs of the GICv2 that carry the IPIs of the kernel, compiled and tested on the host.

``pexpert/arm/pe_gicv2_sgi.h`` is the arithmetic of the software-generated interrupts of the
BCM2712 kernel (ARM IHI 0048B.b): the word written to GICD_SGIR to signal a CPU, what GICC_IAR
says of an SGI taken, and the CPU interface a CPU reads in its GICD_ITARGETSR0-7.
``pexpert/arm/pe_gicv2.c`` does the reads and the writes with it.

The header is taken out of the patches, as the series leaves it (the part of every patch that
touches it, applied in order); while no patch of the series touches it yet, out of the clone of
XNU (``third_party/xnu``, ``scripts/fetch-xnu.sh``), where the work on it lives until it is
exported.  First, it is compiled alone with XNU's warning flags and must give no output.
Second, it is built unchanged with ``tests/gicv2_sgi_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, which exits 0 and prints ``gicv2 sgi: N checks passed`` last.

``DTV_GICV2_PATCHES`` names other directories of patches, separated by ``os.pathsep``.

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
HOST_SOURCE = ROOT / "tests" / "gicv2_sgi_host.c"
XNU = ROOT / "third_party" / "xnu"
HEADER = "pexpert/arm/pe_gicv2_sgi.h"
# Number of checks currently executed by tests/gicv2_sgi_host.c.
MIN_CHECKS = 500


def patch_dirs() -> list[Path]:
    raw = os.environ.get("DTV_GICV2_PATCHES", str(ROOT / "patches"))
    return [Path(part) for part in raw.split(os.pathsep) if part]


def header_of_patches(directory: Path) -> bytes | None:
    """The header as the patches leave it: None when none touches it."""
    patches = sorted(
        (patch for d in patch_dirs() for patch in d.glob("*.patch")),
        key=lambda patch: (patch.name, str(patch)),
    )
    parts = [part for patch in patches if (part := part_of_patch(patch, HEADER)) is not None]
    if not parts:
        return None
    if not shutil.which("git"):
        pytest.skip("no git: the parts of the patches are applied with git apply")
    for index, part in enumerate(parts):
        # Outside a repository, git apply changes the files of the directory, as patch does.
        (directory / "part.patch").write_bytes(part)
        applied = subprocess.run(
            ["git", "apply", "--whitespace=nowarn", "part.patch"],
            cwd=directory,
            capture_output=True,
            check=False,
        )
        assert applied.returncode == 0, f"part {index}: {applied.stderr.decode(errors='replace')}"
    return (directory / HEADER).read_bytes()


def header(directory: Path) -> Path:
    """The header, from the patches or else from the clone, written flat in the directory."""
    content = header_of_patches(directory)
    if content is None:
        clone = XNU / HEADER
        if not clone.is_file():
            pytest.skip(f"no patch touches {HEADER} and the clone of XNU does not have it")
        content = clone.read_bytes()
    dest = directory / Path(HEADER).name
    dest.write_bytes(content)
    return dest


def test_sgi_header_compiles_with_kernel_warning_flags(tmp_path: Path) -> None:
    dest = header(tmp_path)
    cc = compiler()
    if not is_clang(cc):
        pytest.skip(f"{cc} is not clang: -Weverything requires clang")
    unit = tmp_path / "unit.c"
    unit.write_text(f'#include "{dest.name}"\n')
    built = subprocess.run(
        [cc, *KERNEL_WFLAGS, f"-I{tmp_path}", "-c", str(unit), "-o", str(tmp_path / "unit.o")],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert built.stdout == b"", built.stdout.decode(errors="replace")
    assert built.stderr == b"", built.stderr.decode(errors="replace")


def test_sgi_arithmetic_on_host(tmp_path: Path) -> None:
    dest = header(tmp_path)
    cc = compiler()
    binary = tmp_path / "gicv2_sgi_host"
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
            f"-I{dest.parent}",
            str(HOST_SOURCE),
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
    match = re.fullmatch(r"gicv2 sgi: (\d+) checks passed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_kernel_sends_its_ipis_through_the_header() -> None:
    """pe_gicv2.c takes the header and sends with it, where the clone of XNU is."""
    source = XNU / "pexpert" / "arm" / "pe_gicv2.c"
    if not source.is_file():
        pytest.skip("the clone of XNU is not there")
    text = source.read_text()
    if "pe_gicv2_send_ipi" not in text:
        pytest.skip("the clone of XNU predates the IPIs of the GICv2")
    assert '#include "pe_gicv2_sgi.h"' in text
    assert "gicv2_sgir_to(" in text
    assert "gicv2_targets_of_reader(" in text
    assert "GICD_SGIR       = 0xF00" in text
