"""The layer that keeps what is written to the disk of DarwinTV, compiled for the host.

``bsd/dev/dtv_cow.c`` is added to XNU by its patch (0063), with its header; the header of the
disk is that of 0049, as 0063 changes it.  The clone of XNU is not in the repository
(``scripts/fetch-xnu.sh``).  The test takes the three files out of the patches, as the series
leaves them: for each, the part of every patch that touches it, applied in order to a directory
made for the test.  They are built unchanged with ``tests/dtv_cow_host.c``, which gives the
layer the memory, the lock and the read of a host of its own.  The file of the layer takes
nothing else from the kernel.

What the driver checks is said at its head: the index, the chunks completed from the host, the
end of the medium, a host that fails, the limit, the memory that is not at once there, a model
of the medium against 40000 transfers at random, and the medium of the card of the board.  It
prints one line by check, and last "N checks, F failed".

With ``DTV_COW_XNU`` naming a clone of XNU, the three files are taken there instead: that is
for the one who writes the layer, before its patch exists.

``DTV_COW_PATCHES`` names other directories of patches, separated by ``os.pathsep``.
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "dtv_cow_host.c"
PATCHES = [
    Path(part)
    for part in os.environ.get("DTV_COW_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
XNU = Path(os.environ["DTV_COW_XNU"]) if os.environ.get("DTV_COW_XNU") else None
# The files of the layer in XNU, in the order the driver includes them.
SOURCES = ("bsd/dev/dtv_disk.h", "bsd/dev/dtv_cow.h", "bsd/dev/dtv_cow.c")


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
    """The three files, from the clone of XNU when one is named, else from the patches."""
    if XNU is not None:
        return [XNU / path for path in SOURCES]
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


def sanitizer_flags(cc: str, directory: Path) -> list[str]:
    """The sanitizer flags, when the compiler has a runtime that runs them."""
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    source = directory / "probe.c"
    source.write_text("int main(void)\n{\n\treturn 0;\n}\n")
    binary = directory / "probe"
    built = subprocess.run([cc, *flags, str(source), "-o", str(binary)], check=False)
    if built.returncode != 0:
        return []
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    return flags if ran.returncode == 0 else []


def test_the_layer_keeps_what_is_written(tmp_path: Path) -> None:
    files = sources(tmp_path)
    cc = compiler()
    binary = tmp_path / "dtv_cow_host"
    subprocess.run(
        [
            cc,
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
            *sanitizer_flags(cc, tmp_path),
            f"-I{files[0].parent}",
            str(DRIVER_SOURCE),
            "-o",
            str(binary),
        ],
        check=True,
    )
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    lines = ran.stdout.decode().splitlines()
    assert ran.returncode == 0, ran.stdout.decode() + ran.stderr.decode()
    assert lines and lines[-1].endswith(", 0 failed"), lines[-10:]
    checks = int(lines[-1].split()[0])
    assert checks > 1_000_000, checks
    # Nothing failed, so nothing was printed but the last line.
    assert len(lines) == 1, lines[:20]
