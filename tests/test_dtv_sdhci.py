"""The driver of the card, compiled for the host against a fake controller and a fake card.

``bsd/dev/dtv_sdhci.c`` is added to XNU by its patches (0050, 0061, 0067), with its header; it
does not include ``bsd/dev/dtv_disk.h``, only its comments name it.  The clone of XNU is not
in the repository (``scripts/fetch-xnu.sh``).  The test takes the two files out of the
patches, as the series leaves them: for each, the part of every patch that touches it,
applied in order to a directory made for the test.  The driver is built alone with the
warning flags of the kernel, with ``tests/dtv_sdhci_shim`` standing for
``<machine/atomic.h>``, and it must compile with no warning.  Then it is built unchanged
with ``tests/dtv_sdhci_host.c``, the fake SD Host Controller and the fake SD card, which
give the driver the registers, the interrupts and the card.  The fake prints one line by
check, and last "N checks, F failed".

``DTV_SDHCI_PATCHES`` names other directories of patches, separated by ``os.pathsep``.
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "dtv_sdhci_host.c"
SHIM = ROOT / "tests" / "dtv_sdhci_shim"
PATCHES = [
    Path(part)
    for part in os.environ.get("DTV_SDHCI_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
# The files of the driver in XNU, in the order the driver includes them.
SOURCES = ("bsd/dev/dtv_sdhci.h", "bsd/dev/dtv_sdhci.c")
# The warning flags the kernel builds its C with, as tests/test_dtv_cow.py builds its layer.
KERNEL_WFLAGS = [
    "-std=c11",
    "-O1",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wconversion",
    "-Wsign-conversion",
    "-Wshadow",
    "-Wstrict-prototypes",
    "-Wmissing-prototypes",
    "-Wpointer-arith",
]


def part_of_patch(patch: Path, path: str) -> bytes | None:
    """The part of ``patch`` that touches ``path``, from its line "diff --git" to the next one.
    None when the patch leaves the file alone."""
    part: list[bytes] = []
    # The lines are bytes: a patch of the series is not valid UTF-8.
    for line in patch.read_bytes().splitlines(keepends=True):
        if line.startswith(b"diff --git "):
            if part:
                break
            if line.rstrip(b"\r\n").endswith(f" b/{path}".encode()):
                part.append(line)
        elif part:
            part.append(line)
    return b"".join(part) if part else None


def file_of_patches(directory: Path, path: str) -> bytes | None:
    """The content of ``path`` as the patches leave it: None when none touches it."""
    patches = sorted(patch for patches in PATCHES for patch in patches.glob("*.patch"))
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
    """The two files of the driver, from the patches, written flat in the directory."""
    files = []
    for path in SOURCES:
        content = file_of_patches(directory, path)
        if content is None:
            pytest.skip(f"no patch of {[str(d) for d in PATCHES]} touches {path}")
        (directory / Path(path).name).write_bytes(content)
        files.append(directory / Path(path).name)
    return files


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_the_card_driver_on_the_fake_controller_and_card(tmp_path: Path) -> None:
    files = sources(tmp_path)
    cc = compiler()
    # The driver alone, with the warning flags of the kernel and the shim: no warning.
    driver = tmp_path / "dtv_sdhci.o"
    built = subprocess.run(
        [
            cc,
            *KERNEL_WFLAGS,
            f"-I{SHIM}",
            f"-I{files[0].parent}",
            "-c",
            str(files[-1]),
            "-o",
            str(driver),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    # The driver with the fake, under the sanitizers.
    binary = tmp_path / "dtv_sdhci_host"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{files[0].parent}",
            f"-I{SHIM}",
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
    assert lines, "the fake printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    checks = int(match.group(1))
    assert checks >= 400, checks
