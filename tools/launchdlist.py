"""The list of the services that launchd lets be put to rest, made longer by ours.

With System Integrity Protection on, launchd ignores ``launchctl disable`` for a service of
Apple's that is not among the "RemovableServices" of
``/System/Library/Sandbox/com.apple.xpc.launchd.rootless.plist``. This makes, from Apple's own
file, the one that the payload carries (``--blob launchd-list=FILE``) and that our kernel puts in
its place in memory at the start (``bsd/kern/dtv_launchd_list.c``): every entry of Apple's, and
the services of ``tools/guest-update/services.tsv``. The file on the disk is not changed.

The two must have the same length, as ``fstat`` goes on answering Apple's: a binary property list
is shorter than the XML one, and is padded between its objects and its table of offsets, where
nothing points.

    python -m tools.launchdlist APPLES.plist OUT.plist [--services services.tsv]
"""

from __future__ import annotations

import argparse
import plistlib
import struct
import sys
from collections.abc import Iterable, Sequence
from pathlib import Path

PATH = "System/Library/Sandbox/com.apple.xpc.launchd.rootless.plist"
BLOB = "launchd-list"
SERVICES = Path(__file__).resolve().parent / "guest-update" / "services.tsv"
_KEY = "RemovableServices"
# The end of a binary property list: 5 unused bytes, the version, the sizes of an offset and of a
# reference, then how many objects, the first one, and where the offsets are.
_TRAILER = struct.Struct(">5xBBBQQQ")


def labels(text: str) -> list[str]:
    """The labels of services.tsv: the last of its four columns."""
    rows = [line.split("\t") for line in text.splitlines() if line and not line.startswith("#")]
    if not rows or any(len(row) != 4 for row in rows):
        raise ValueError("services.tsv: a line without its four columns")
    return [row[3] for row in rows]


def extend(apples: bytes, more: Iterable[str]) -> bytes:
    """Apple's list with ``more`` in it, in as many bytes."""
    listed = plistlib.loads(apples)
    removable = listed.get(_KEY) if isinstance(listed, dict) else None
    if not isinstance(removable, dict) or not all(value is True for value in removable.values()):
        raise ValueError(f"not launchd's list: no {_KEY}, or another form")
    removable.update(dict.fromkeys(more, True))
    made = plistlib.dumps(listed, fmt=plistlib.FMT_BINARY)
    room = len(apples) - len(made)
    if room < 0:
        raise ValueError(f"the longer list takes {len(made)} bytes, Apple's file has {len(apples)}")
    *sizes, table = _TRAILER.unpack(made[-_TRAILER.size :])
    body, offsets = made[:table], made[table : -_TRAILER.size]
    made = body + bytes(room) + offsets + _TRAILER.pack(*sizes, table + room)
    if plistlib.loads(made) != listed or len(made) != len(apples):
        raise AssertionError("the padded list does not read back")
    return made


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m tools.launchdlist", description=__doc__)
    parser.add_argument("apples", type=Path, help="Apple's file, of the macOS that will start")
    parser.add_argument("out", type=Path)
    parser.add_argument("--services", type=Path, default=SERVICES)
    args = parser.parse_args(argv)
    try:
        made = extend(args.apples.read_bytes(), labels(args.services.read_text(encoding="utf-8")))
    except (OSError, ValueError, plistlib.InvalidFileException) as error:
        print(f"launchdlist: {error}", file=sys.stderr)
        return 1
    args.out.write_bytes(made)
    print(f"{args.out}: {len(made)} bytes, {len(plistlib.loads(made)[_KEY])} services")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
