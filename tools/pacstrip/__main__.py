"""Command-line interface: ``python3 -m tools.pacstrip INPUT [-o OUTPUT]``.

Reads a Mach-O (thin arm64e or a fat file), rewrites the PAC instructions of
the arm64e slice four bytes for four bytes inside its instruction sections,
and writes the result with its size unchanged.  Prints the counts; with
``--check`` only audits an already-rewritten file and fails if any PAC encoding
remains in the instruction sections.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from tools.pacstrip.rewrite import Category, MachOError, rewrite_file, rewrite_macho


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.pacstrip",
        description="Rewrite arm64e PAC instructions to arm64 equivalents (mission M0).",
    )
    parser.add_argument("input", type=Path, help="Mach-O file, thin or fat")
    parser.add_argument(
        "-o", "--output", type=Path, default=None, help="output file (default: in place)"
    )
    parser.add_argument("--arch", default="arm64e", help="slice to rewrite (default: arm64e)")
    parser.add_argument(
        "--check", action="store_true", help="audit only: fail if any PAC encoding remains"
    )
    parser.add_argument("--json", action="store_true", help="print the counts as JSON")
    parser.add_argument(
        "--mark-arm64",
        action="store_true",
        help="relabel the rewritten slice as plain arm64 (subtype ALL)",
    )
    args = parser.parse_args(argv)

    try:
        if args.check:
            data = bytearray(args.input.read_bytes())
            results = rewrite_macho(data, arch=args.arch, rewrite=False)
            bad = [r for r in results if r.pac_total - r.counts.get(Category.LDRAA_NO_EQUIV, 0) > 0]
            if bad:
                for r in bad:
                    print(f"{args.input}: {r.pac_total} PAC encodings remain", file=sys.stderr)
                return 1
            for r in results:
                print(f"{args.input}: clean ({r.instructions} instructions, arch {r.arch})")
            return 0
        results = rewrite_file(args.input, args.output, arch=args.arch, mark_arm64=args.mark_arm64)
    except (MachOError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    for r in results:
        out = args.output if args.output is not None else args.input
        line = f"{out}: arch={r.arch} " + json.dumps(r.as_dict(), sort_keys=True)
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
