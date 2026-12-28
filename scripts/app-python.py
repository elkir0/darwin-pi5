#!/usr/bin/env python3
"""The Python that the installer's application carries, so that nobody has to install one.

    scripts/app-python.py ARCHIVE OUT

ARCHIVE is the file named below, of the project python-build-standalone (Astral), which builds
CPython so that it runs from any folder. It is taken by hand, and used only if its SHA-256 is the
one below. OUT gets ``bin/python3`` and the part of the standard library that the kit may import:
no Tk, no pip, no tests, no headers. The licences go with it (``LICENCES.txt``).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

LICENCES = Path(__file__).resolve().parents[1] / "tools" / "window" / "licences" / "PYTHON.txt"
VERSION = "3.13"
NAME = "cpython-3.13.18+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"
SHA256 = "d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8"
RELEASE = "https://github.com/astral-sh/python-build-standalone/releases/tag/20261215"

# of lib/python3.13: what an engine without a window, a shell or a build has no use for
LEFT_OUT = {
    "ensurepip",
    "idlelib",
    "pydoc_data",
    "site-packages",
    "test",
    "tkinter",
    "turtledemo",
    "turtle.py",
    "venv",
}
# of lib-dynload, by the start of the name: the same, and what would bring one more licence
MODULES_LEFT_OUT = (
    "_ctypes_test",
    "_curses",
    "_dbm",
    "_gdbm",
    "_sqlite3",
    "_test",
    "_tkinter",
    "_xx",
    "readline",
    "xx",
)


def wanted(name: str) -> bool:
    """Whether a file of the archive goes in the application."""
    parts = Path(name).parts
    if parts[:2] == ("python", "bin"):
        return parts[2:] in {(f"python{VERSION}",), ("python3",)}
    if parts[:3] != ("python", "lib", f"python{VERSION}") or len(parts) < 4:
        return False
    if parts[3] == "lib-dynload" and parts[-1].startswith(MODULES_LEFT_OUT):
        return False
    return (
        parts[3] not in LEFT_OUT
        and not parts[3].startswith("config-")
        and "__pycache__" not in parts
    )


def unpack(archive: Path, out: Path) -> int:
    count = 0
    with tarfile.open(archive) as source:
        for member in source:
            if not (member.isfile() or member.issym()) or not wanted(member.name):
                continue
            member.name = str(Path(*Path(member.name).parts[1:]))
            source.extract(member, out, filter="data")
            count += 1
    return count


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("archive", type=Path)
    parser.add_argument("out", type=Path)
    options = parser.parse_args()
    found = hashlib.sha256(options.archive.read_bytes()).hexdigest()
    if found != SHA256:
        sys.exit(f"{options.archive}: not {NAME} of {RELEASE}: its SHA-256 is {found}")
    if options.out.exists():
        sys.exit(f"{options.out} exists already")
    count = unpack(options.archive, options.out)
    shutil.copyfile(LICENCES, options.out / "LICENCES.txt")
    python = options.out / "bin" / "python3"
    # it has to start from where it is, and find its own library there
    line = "import sys, os; print(os.path.realpath(sys.prefix))"
    said = subprocess.run(
        [python, "-I", "-B", "-c", line], capture_output=True, text=True, check=True
    ).stdout.strip()
    if said != str(options.out.resolve()):
        shutil.rmtree(options.out)
        sys.exit(f"this Python looks for its library in {said}")
    files = [path for path in options.out.rglob("*") if path.is_file() and not path.is_symlink()]
    size = sum(path.stat().st_size for path in files)
    print(f"{options.out}: Python {VERSION}, {count} files, {size / 1e6:.1f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
