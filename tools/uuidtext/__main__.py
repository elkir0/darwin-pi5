"""Command-line interface for ``python -m tools.uuidtext``.

    python -m tools.uuidtext build --root DIR [--root DIR ...] [--cache DYLD_DIR] --out DIR
                                  [--only-arch arm64e] [--jobs N]
    python -m tools.uuidtext lookup UUIDTEXT_DIR (--uuid UUID | --dsc UUID) --offset 0xN

``build`` walks the given roots of a mounted macOS volume (symlinks are not followed), takes
the Mach-O files -- thin, or the slices of ``--only-arch`` of a fat file -- and writes one
per-image uuidtext file per slice ``LC_UUID`` under ``--out``, plus, with ``--cache``, the
dsc file of that dyld shared cache under ``--out/dsc``.  ``lookup`` reads one format string
back out of a store: the NUL-terminated string at the offset (relative to the image's
``__TEXT`` for ``--uuid``, to the cache base for ``--dsc``) and the image that owns it.

Nothing of Apple's enters the repository: every command reads only the directories given on the
command line.
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

from tools.uuidtext.build import ARCHES, build_store
from tools.uuidtext.store import (
    image_file_parts,
    parse_dsc,
    parse_image_file,
    resolve_dsc,
    resolve_image_file,
)

_HEX_DIGITS = frozenset("0123456789abcdefABCDEF")


def parse_int(text: str) -> int:
    """Parse a CLI number: ``0x``-prefixed hex, decimal, or bare hex such as ``1a2b``."""
    try:
        return int(text, 0)
    except ValueError:
        return int(text, 16)


def normalize_uuid(text: str) -> str:
    """Normalize a UUID, dashed or not, to the store's 32 upper-case hex digits."""
    compact = text.replace("-", "")
    if len(compact) != 32 or any(char not in _HEX_DIGITS for char in compact):
        raise ValueError(f"expected a 32-hex-digit UUID, got {text!r}")
    return compact.upper()


def cmd_build(ns: argparse.Namespace) -> int:
    try:
        stats = build_store(
            ns.root,
            ns.out,
            cache_dir=ns.cache,
            only_arch=ns.only_arch,
            jobs=ns.jobs,
        )
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    for line in stats.lines():
        print(line)
    return 0


def cmd_lookup(ns: argparse.Namespace) -> int:
    try:
        offset = parse_int(ns.offset)
        ident = normalize_uuid(ns.uuid if ns.uuid is not None else ns.dsc)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    try:
        if ns.uuid is not None:
            directory, name = image_file_parts(ident)
            path = ns.store / directory / name
            if not path.is_file():
                raise FileNotFoundError(f"no per-image file for UUID {ident} in {ns.store}")
            hit = resolve_image_file(parse_image_file(path.read_bytes()), offset)
        else:
            path = ns.store / "dsc" / ident
            if not path.is_file():
                raise FileNotFoundError(f"no dsc file for UUID {ident} in {ns.store}")
            hit = resolve_dsc(parse_dsc(path.read_bytes()), offset)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if hit is None:
        print(f"error: offset {offset:#x} is in no entry of {path}", file=sys.stderr)
        return 1
    print(f"image: {hit.path}")
    print(f"format: {hit.text}")
    return 0


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m tools.uuidtext",
        description="Build and read the unified log's uuidtext store of format strings.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_build = sub.add_parser(
        "build",
        help="Build a uuidtext store from the Mach-O files of mounted macOS roots.",
    )
    p_build.add_argument(
        "--root",
        action="append",
        required=True,
        type=Path,
        metavar="DIR",
        help="A root of the guest filesystem to walk (repeatable).",
    )
    p_build.add_argument(
        "--cache",
        type=Path,
        default=None,
        metavar="DYLD_DIR",
        help="Directory of a split dyld shared cache; adds the dsc file under OUT/dsc.",
    )
    p_build.add_argument(
        "--out",
        required=True,
        type=Path,
        metavar="UUIDTEXT_DIR",
        help="Where to write the store; must not exist or be empty.",
    )
    p_build.add_argument(
        "--only-arch",
        choices=ARCHES,
        default="arm64e",
        help="Which slices of a fat file to take (default: arm64e).",
    )
    p_build.add_argument(
        "--jobs",
        type=int,
        default=max(1, os.cpu_count() or 4),
        help="How many files to process in parallel (default: the CPU count).",
    )
    p_build.set_defaults(handler=cmd_build)

    p_lookup = sub.add_parser("lookup", help="Read one format string back out of a store.")
    p_lookup.add_argument("store", type=Path, metavar="UUIDTEXT_DIR", help="The store to read.")
    group = p_lookup.add_mutually_exclusive_group(required=True)
    group.add_argument("--uuid", metavar="UUID", help="A per-image UUID (32 hex digits).")
    group.add_argument("--dsc", metavar="UUID", help="The shared cache's UUID (32 hex digits).")
    p_lookup.add_argument(
        "--offset",
        required=True,
        metavar="0xN",
        help="Offset relative to __TEXT (--uuid) or to the cache base (--dsc).",
    )
    p_lookup.set_defaults(handler=cmd_lookup)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    try:
        ns = parser.parse_args(sys.argv[1:] if argv is None else argv)
    except SystemExit as exc:
        return exc.code if isinstance(exc.code, int) else 2
    return ns.handler(ns)


if __name__ == "__main__":
    raise SystemExit(main())
