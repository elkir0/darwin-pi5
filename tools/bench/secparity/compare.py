#!/usr/bin/env python3
"""compare.py REF NEW [--allow FILE] — compare two secparity.sh outputs.

Reads the "SEC <name> <result>" lines of both files and prints a table of the
checks that differ and of those missing on one side, then a summary line
"<N> equal, <D> different, <M> missing".  A SEC record may sit anywhere in a
line (log prefix, carriage returns, other text around it), so the files may be
plain outputs or extracts from larger logs.  The exit status is 0 only when
every differing or missing check is named in the --allow file (one name per
line, '#' starts a comment, blank lines are ignored).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

SEC_RE = re.compile(r"SEC[ \t]+(\S+)(?:[ \t]+(.*))?$")


def parse_sec_lines(text: str) -> dict[str, str]:
    """Map check name to result, from the SEC lines of a log.

    The first "SEC " on a line starts the record and the rest of the line is
    the result.  If a name appears more than once, the last record wins.
    """
    results: dict[str, str] = {}
    for line in text.splitlines():
        match = SEC_RE.search(line.rstrip())
        if match is not None:
            results[match.group(1)] = (match.group(2) or "").strip()
    return results


def read_sec_file(path: Path) -> dict[str, str]:
    """Read a file and return its SEC records."""
    return parse_sec_lines(path.read_text(encoding="utf-8", errors="replace"))


def load_allow(path: Path) -> set[str]:
    """Read an allow file: one check name per line, '#' comments, blank lines."""
    names: set[str] = set()
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        name = line.split("#", 1)[0].strip()
        if name:
            names.add(name)
    return names


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Compare the SEC lines of two secparity.sh outputs."
    )
    parser.add_argument("ref", type=Path, help="reference output (the real Mac)")
    parser.add_argument("new", type=Path, help="new output (the guest)")
    parser.add_argument(
        "--allow",
        type=Path,
        default=None,
        metavar="FILE",
        help="file of check names that are allowed to differ or be missing",
    )
    args = parser.parse_args(argv)

    try:
        ref = read_sec_file(args.ref)
        new = read_sec_file(args.new)
        allow = load_allow(args.allow) if args.allow is not None else set()
    except OSError as exc:
        print(f"compare.py: {exc}", file=sys.stderr)
        return 2

    names = sorted(set(ref) | set(new))
    equal = [n for n in names if n in ref and n in new and ref[n] == new[n]]
    different = [n for n in names if n in ref and n in new and ref[n] != new[n]]
    missing = [n for n in names if n not in ref or n not in new]

    sections = (
        ("different", [(n, ref[n], new[n]) for n in different]),
        ("missing", [(n, ref.get(n, "-"), new.get(n, "-")) for n in missing]),
    )
    for title, rows in sections:
        if not rows:
            continue
        name_w = max([len(n) for n, _, _ in rows] + [len("CHECK")])
        ref_w = max([len(r) for _, r, _ in rows] + [len("REF")])
        print(f"{title}:")
        print(f"  {'CHECK':<{name_w}}  {'REF':<{ref_w}}  NEW")
        for name, ref_result, new_result in rows:
            note = "  (allowed)" if name in allow else ""
            print(f"  {name:<{name_w}}  {ref_result:<{ref_w}}  {new_result}{note}")
    print(f"{len(equal)} equal, {len(different)} different, {len(missing)} missing")

    unexcused = [n for n in different + missing if n not in allow]
    return 0 if not unexcused else 1


if __name__ == "__main__":
    sys.exit(main())
