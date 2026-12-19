"""Command-line interface for ``python -m tools.dyldcache``.

Two subcommands read a split dyld shared cache directory supplied on the command line:

    python -m tools.dyldcache place DYLD_DIR LOG [--names]
    python -m tools.dyldcache name DYLD_DIR IMAGE+0xOFF [IMAGE+0xOFF ...]

``place`` reads kernel crash reports (``docs/patches.md`` 0056) and thread samples
(``docs/patches.md`` 0060) from ``LOG`` (decoded as latin-1) and places each frame in its cache
image or main binary; ``--names`` appends ``(symbol+0xdelta)`` from each image's export trie.
``name`` resolves each ``IMAGE+0xOFF`` argument to its nearest exported symbol at or below the
offset.  Nothing of Apple's enters the repository: the tools only read the cache given on the
command line.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from tools.dyldcache.cache import DyldCache
from tools.dyldcache.exports import exports, nearest
from tools.dyldcache.samples import format_log, read_log


def parse_image_offset(spec: str) -> tuple[str, int]:
    """Parse ``IMAGE+0xOFF`` into ``(image_name, offset)``."""
    if "+" not in spec:
        raise ValueError(f"expected IMAGE+0xOFF, got {spec!r}")
    name, raw_offset = spec.rsplit("+", 1)
    if not name or not raw_offset:
        raise ValueError(f"expected IMAGE+0xOFF, got {spec!r}")
    try:
        offset = int(raw_offset, 16)
    except ValueError as exc:
        raise ValueError(f"invalid hex offset in {spec!r}") from exc
    if offset < 0:
        raise ValueError(f"negative offset in {spec!r}")
    return name, offset


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m tools.dyldcache",
        description="Place frames from kernel logs in Apple's split dyld shared cache.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_place = sub.add_parser(
        "place",
        help="Place sample and crash frames from a serial log in their cache images.",
    )
    p_place.add_argument("dyld_dir", type=Path, help="Directory holding the split dyld cache.")
    p_place.add_argument("log", type=Path, help="Serial log file (decoded as latin-1).")
    p_place.add_argument(
        "--names",
        action="store_true",
        help="Append (symbol+0xdelta) from each image's export trie.",
    )

    p_name = sub.add_parser(
        "name",
        help="Resolve IMAGE+0xOFF arguments to their nearest exported symbols.",
    )
    p_name.add_argument("dyld_dir", type=Path, help="Directory holding the split dyld cache.")
    p_name.add_argument("targets", nargs="+", metavar="IMAGE+0xOFF", help="Image offsets to name.")

    return parser


def cmd_place(dyld_dir: Path, log_path: Path, *, with_names: bool) -> int:
    with DyldCache(dyld_dir) as cache:
        for line in format_log(cache, read_log(log_path), with_names=with_names):
            print(line)
    return 0


def cmd_name(dyld_dir: Path, targets: list[str]) -> int:
    parsed: list[tuple[str, str, int]] = []
    for target in targets:
        try:
            name, offset = parse_image_offset(target)
        except ValueError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        parsed.append((target, name, offset))

    with DyldCache(dyld_dir) as cache:
        export_cache: dict[int, list[tuple[int, str]]] = {}
        for target, name, offset in parsed:
            image = cache.image_named(name)
            if image is None:
                print(f"{target}: not an image of the cache")
                continue
            syms = export_cache.get(image.address)
            if syms is None:
                syms = exports(cache, image)
                export_cache[image.address] = syms
            hit = nearest(syms, offset)
            if hit is None:
                print(f"{target}: before the first export")
            else:
                sym, delta = hit
                print(f"{target}: {sym}+{delta:#x}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    try:
        ns = parser.parse_args(sys.argv[1:] if argv is None else argv)
    except SystemExit as exc:
        return exc.code if isinstance(exc.code, int) else 2

    try:
        if ns.command == "place":
            return cmd_place(ns.dyld_dir, ns.log, with_names=ns.names)
        if ns.command == "name":
            return cmd_name(ns.dyld_dir, ns.targets)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
