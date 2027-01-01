#!/usr/bin/env python3
"""Puts the application of the installer for Windows in one ZIP, always the same bytes.

    scripts/pack-installer-exe.py STAGE READ-ME OUT.zip

STAGE holds the folder of the application, "darwin-pi5 Installer/", ready to be given. READ-ME is
written at its top as "READ ME.txt": UTF-8 with its mark, and the ends of line of Windows, as
Notepad of Windows 10 wants them on a text that is not in English alone.

The same files give the same bytes: the files are sorted, have one date, plain modes and one
compression level. It is the maker of ZIPs of the factory (tools.installer.kit.write_zip) that
writes it, and the file .sha256 beside, as it does for a kit.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import calendar
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.installer.kit import KitFile, write_zip  # noqa: E402 -- after the path is set

TOP = "darwin-pi5 Installer"
README = "READ ME.txt"
PROGRAMS = frozenset({".exe"})
# the earliest date a ZIP can hold: the build says nothing of the day it was made
WHEN = calendar.timegm((1980, 1, 1, 0, 0, 0))


def read_me(source: Path) -> bytes:
    """The read-me for Windows: its mark at the start, a CR and a LF at each end of line."""
    text = source.read_text(encoding="utf-8")
    lines = text.splitlines()
    return ("\ufeff" + "\r\n".join(lines) + "\r\n").encode("utf-8")


def content(stage: Path, text: bytes) -> list[KitFile]:
    """The read-me, and every file of the folder of the application."""
    kept = [
        KitFile(
            path=README,
            content=text,
            kind="text",
            licence="MIT",
            origin="tools/window/windows/read-me.txt",
        )
    ]
    for path in stage.rglob("*"):
        if path.is_file():
            program = path.suffix.lower() in PROGRAMS
            kept.append(
                KitFile(
                    path=path.relative_to(stage).as_posix(),
                    content=path.read_bytes(),
                    kind="program" if program else "file",
                    licence="MIT",
                    origin="the build of the window for Windows",
                    executable=program,
                )
            )
    return kept


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument(
        "stage", type=Path, help="the folder that holds the folder of the application"
    )
    parser.add_argument("read_me", type=Path, help="the text to put at its top as READ ME.txt")
    parser.add_argument("out", type=Path, help="the ZIP to write, and its .sha256 beside")
    options = parser.parse_args()
    inside = options.stage / TOP
    if not inside.is_dir():
        sys.exit(f'{options.stage}: the folder "{TOP}" is not there')
    files = content(inside, read_me(options.read_me))
    write_zip(options.out, TOP, files, WHEN)
    digest = hashlib.sha256(options.out.read_bytes()).hexdigest()
    options.out.with_name(options.out.name + ".sha256").write_text(
        f"{digest}  {options.out.name}\n", encoding="ascii"
    )
    size = options.out.stat().st_size
    print(f"{options.out}: {size / 1e6:.1f} MB, {len(files)} files, SHA-256 {digest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
