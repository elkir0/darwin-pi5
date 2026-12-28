#!/usr/bin/env python3
"""The notices that travel with the compiled Mesa of the installer's kit.

    python3 scripts/mesa-notices.py > configs/installer/licences/MESA.txt

Reads the build of the guest's Mesa (build/mesa-macos-guest-v3d) for the files that were compiled,
and gathers their copyright lines, without the e-mail addresses.  Run it again when Mesa's commit or
the set of files changes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MESA = ROOT / "third_party" / "mesa"
BUILD = ROOT / "build" / "mesa-macos-guest-v3d" / "mesa"
OBJECT = re.compile(r"build \S+\.o: \S+_COMPILER (\S+)")
COPYRIGHT = re.compile(r"(?:Copyright|©|\([cC]\))[^\n]*")
ADDRESS = re.compile(r"\s*<?[\w.+-]+(?:@| at )[\w-]+(?:\.[\w-]+)+>?")
HEAD = """\
Mesa, inside DtvMetal.bundle/Contents/Frameworks/libdtv-air.dylib
================================================================

Mesa (https://mesa3d.org), at the commit that scripts/fetch-mesa.sh names, with the changes of
tools/gpu/mesa-patches. Its core is under the MIT licence, below. The other texts are those of three
of its files. BLAKE3 (src/util/blake3) is given to the public domain by its authors (CC0 1.0).

"""


def comment(path: Path, first: str, last: str) -> str:
    """The licence that a source file has in its first comment."""
    text = path.read_text(encoding="utf-8", errors="replace")
    start = text.index(first)
    lines = text[start : text.index(last, start) + len(last)].splitlines()
    return "\n".join(re.sub(r"^\s*(?:\*|//)? ?", "", line).rstrip() for line in lines)


def licence(name: str) -> str:
    """The text of a licence, without the lines by which the kernel's rules present it."""
    text = (MESA / "licenses" / name).read_text(encoding="utf-8")
    return text.split("License-Text:", 1)[1].strip()


def compiled() -> list[Path]:
    rules = (BUILD / "build.ninja").read_text(encoding="utf-8", errors="replace")
    files = {(BUILD / name).resolve() for name in OBJECT.findall(rules)}
    return sorted(f for f in files if f.is_relative_to(MESA.resolve()) and "gtest" not in str(f))


def main() -> int:
    holders: set[str] = set()
    for path in compiled():
        for line in COPYRIGHT.findall(path.read_text(encoding="utf-8", errors="replace")[:6000]):
            line = ADDRESS.sub("", re.sub(r"\s*\*/?\s*$", "", line)).strip(" *.,")
            if re.search(r"(?:19|20)\d\d", line):
                holders.add(re.sub(r"\s+", " ", line))
    softfloat = MESA / "src" / "util" / "softfloat.c"
    threads = MESA / "src" / "c11" / "impl" / "threads_posix.c"
    print(HEAD + licence("MIT"))
    print("\nThe holders of the copyright, as the compiled files name them:\n")
    print("\n".join(sorted(holders, key=str.casefold)))
    print("\n\nsrc/util/softfloat.c\n--------------------\n")
    print(comment(softfloat, "Redistribution and use", "POSSIBILITY OF SUCH DAMAGE."))
    print("\n\nsrc/c11/impl/threads_posix.c: Boost Software License 1.0\n" + "-" * 57 + "\n")
    print(licence("BSL-1.0"))
    print("\n" + threads.name + ": " + "; ".join(COPYRIGHT.findall(threads.read_text()[:1500])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
