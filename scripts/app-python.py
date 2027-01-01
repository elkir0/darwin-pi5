#!/usr/bin/env python3
"""The Python that the installer's application carries, so that nobody has to install one.

    scripts/app-python.py [--system mac|windows] ARCHIVE OUT

ARCHIVE is the file named below for the system, of the project python-build-standalone (Astral),
which builds CPython so that it runs from any folder. It is taken by hand, and used only if its
SHA-256 is the one below. OUT gets the interpreter and the part of the standard library that the
kit may import: no Tk, no pip, no tests, no headers. The licences go with it.

The default system is the Mac: ``bin/python3`` and ``lib/python3.13``. On Windows:
``python.exe``, ``python313.dll``, the runtime of Visual C++, ``DLLs/`` and ``Lib/``. The Windows
one is not run (it runs on Windows alone): what its modules need is checked by the names of the
files.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import shutil
import subprocess
import sys
import tarfile
from dataclasses import dataclass
from pathlib import Path

FOLDER = Path(__file__).resolve().parents[1] / "tools" / "window" / "licences"
LICENCES = FOLDER / "PYTHON.txt"
LICENCES_WINDOWS = FOLDER / "PYTHON-WINDOWS.txt"
VERSION = "3.13"
RELEASE = "https://github.com/astral-sh/python-build-standalone/releases/tag/20261215"

# of the library, what an engine without a window, a shell or a build has no use for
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
# of the compiled modules, by the start of the name: the same, and what would bring one more
# licence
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
# of DLLs/ on Windows: what the modules left out above need (Tk, SQLite)
DLLS_LEFT_OUT = frozenset({"sqlite3.dll", "tcl86t.dll", "tk86t.dll"})


@dataclass(frozen=True)
class System:
    """One archive, and what is taken from it."""

    name: str
    sha256: str
    licences: Path
    # the interpreter, and whether it is run to be sure it finds its library where it is
    program: tuple[str, ...]
    run: bool


MAC = System(
    name=f"cpython-{VERSION}.18+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
    sha256="d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8",
    licences=LICENCES,
    program=("bin", "python3"),
    run=True,
)
WINDOWS = System(
    name=f"cpython-{VERSION}.18+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
    sha256="8eeb270d51cc9cd544cb6c314719f170b251859b61016ec7915494d016ef5932",
    licences=LICENCES_WINDOWS,
    program=("python.exe",),
    run=False,
)
SYSTEMS = {"mac": MAC, "windows": WINDOWS}
# the names of the interpreter on Windows: it is not ``bin/python3`` but ``python.exe``, and
# ``pythonw.exe`` stays out (a window of its own would be made for the engine)
WINDOWS_TOP = ("python.exe", "python3.dll", f"python{VERSION.replace('.', '')}.dll")

# What the modules the kit imports need, by their files: on Windows the modules of the system
# (``winreg``, ``zlib``, the hashing of the heart) are in ``python313.dll``, and the others are
# compiled modules with the library they call beside them. The names prove the files are there;
# only Windows can prove they work.
WINDOWS_NEEDS = {
    "winreg": (f"python{VERSION.replace('.', '')}.dll",),
    "zlib": (f"python{VERSION.replace('.', '')}.dll", "DLLs/zlib1.dll"),
    "hashlib": ("Lib/hashlib.py", "DLLs/_hashlib.pyd", "DLLs/libcrypto-3-x64.dll"),
    "ssl": ("Lib/ssl.py", "DLLs/_ssl.pyd", "DLLs/libssl-3-x64.dll", "DLLs/libcrypto-3-x64.dll"),
    "ctypes": ("Lib/ctypes/__init__.py", "DLLs/_ctypes.pyd", "DLLs/libffi-8.dll"),
    "lzma": ("Lib/lzma.py", "DLLs/_lzma.pyd"),
    "bz2": ("Lib/bz2.py", "DLLs/_bz2.pyd"),
}
WINDOWS_RUNTIME = (
    "vcruntime140"  # of Visual C++, the interpreter and its modules are linked with it
)


def wanted(name: str, system: System = MAC) -> bool:
    """Whether a file of the archive goes in the application."""
    parts = Path(name).parts
    if system is WINDOWS:
        if parts[:2] == ("python", "DLLs") and len(parts) == 3:
            return parts[2] not in DLLS_LEFT_OUT and not parts[2].startswith(MODULES_LEFT_OUT)
        if parts[:2] == ("python", "Lib"):
            # the library is directly under Lib/, not under lib/python3.13/ as on the Mac
            return len(parts) >= 3 and parts[2] not in LEFT_OUT and "__pycache__" not in parts
        if len(parts) != 2:
            return False
        # the interpreter and its heart; the runtime of Visual C++ they are linked with
        return parts[1] in WINDOWS_TOP or fnmatch.fnmatch(parts[1], f"{WINDOWS_RUNTIME}*.dll")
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


def unpack(archive: Path, out: Path, system: System = MAC) -> int:
    count = 0
    with tarfile.open(archive) as source:
        for member in source:
            if not (member.isfile() or member.issym()) or not wanted(member.name, system):
                continue
            member.name = str(Path(*Path(member.name).parts[1:]))
            source.extract(member, out, filter="data")
            count += 1
    return count


def missing_on_windows(out: Path) -> list[str]:
    """The files the modules of the kit need and that are not in the application."""
    absent = []
    for module, files in WINDOWS_NEEDS.items():
        for name in files:
            if not (out / name).is_file():
                absent.append(f"{module}: {name}")
    if not any((out / name).is_file() for name in ("vcruntime140.dll", "vcruntime140_1.dll")):
        absent.append(f"the runtime of Visual C++: {WINDOWS_RUNTIME}*.dll")
    return absent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--system", choices=sorted(SYSTEMS), default="mac")
    parser.add_argument("archive", type=Path)
    parser.add_argument("out", type=Path)
    options = parser.parse_args()
    system = SYSTEMS[options.system]
    found = hashlib.sha256(options.archive.read_bytes()).hexdigest()
    if found != system.sha256:
        sys.exit(f"{options.archive}: not {system.name} of {RELEASE}: its SHA-256 is {found}")
    if options.out.exists():
        sys.exit(f"{options.out} exists already")
    count = unpack(options.archive, options.out, system)
    shutil.copyfile(system.licences, options.out / "LICENCES.txt")
    python = options.out.joinpath(*system.program)
    if system.run:
        # it has to start from where it is, and find its own library there
        line = "import sys, os; print(os.path.realpath(sys.prefix))"
        said = subprocess.run(
            [python, "-I", "-B", "-c", line], capture_output=True, text=True, check=True
        ).stdout.strip()
        if said != str(options.out.resolve()):
            shutil.rmtree(options.out)
            sys.exit(f"this Python looks for its library in {said}")
    else:
        # it would not run here: what its modules need is looked for by name
        absent = missing_on_windows(options.out)
        if absent or not python.is_file():
            shutil.rmtree(options.out)
            sys.exit(
                "this Python lacks what the kit imports:\n  " + "\n  ".join(absent or [str(python)])
            )
    files = [path for path in options.out.rglob("*") if path.is_file() and not path.is_symlink()]
    size = sum(path.stat().st_size for path in files)
    print(
        f"{options.out}: Python {VERSION} for {options.system}, {count} files, {size / 1e6:.1f} MB"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
