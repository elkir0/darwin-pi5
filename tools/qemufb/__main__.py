"""The command line of tools.qemufb: watch, read or check the framebuffer of the QEMU guest.

    python -m tools.qemufb watch RAM_FILE SERIAL_LOG OUT_PREFIX SECONDS [--interval S]
    python -m tools.qemufb read RAM_FILE OUT.png [--stats]
    python -m tools.qemufb check IMAGE.png [IMAGE.png ...] [--json-out FILE]

``watch`` reads the framebuffer from RAM_FILE every INTERVAL seconds (2 by default) for SECONDS,
prints a line when the reading (the distinct values of one pixel in 16 and the mean of each
component) changes, with the last time stamp of SERIAL_LOG (the clock of the guest), and writes a
PNG as OUT_PREFIX-<guest time>.png per change.  ``read`` writes one PNG of the frame at half
size, and with --stats also prints the reading.  Both take the geometry of the framebuffer as
options (--base, --address, --width, --height, --stride); the defaults are those of
``frame.Geometry``, and ``tools.qemuboot --fb`` prints the command with the geometry of its own
guest.  ``check`` measures PNG captures and says, in JSON on stdout, whether each shows a macOS
desktop: ``check --help`` says how.  Exit status: 0 on success, 2 on a usage error, 1 when the RAM
file is missing or shorter than the framebuffer; for ``check``, 0 when every image shows a
desktop, 1 when one does not, 2 when one cannot be read.
"""

from __future__ import annotations

import argparse
import os
import sys
import time
from collections.abc import Callable, Sequence

from .check import add_check_parser
from .frame import (
    FB_ADDRESS,
    HEIGHT,
    RAM_BASE,
    STRIDE,
    WIDTH,
    Geometry,
    Statistics,
    fmt_time,
    guest_time,
    png,
    read_frame,
    statistics,
)


def _number(text: str) -> int:
    """An integer option: decimal, or hexadecimal with a 0x prefix."""
    return int(text, 0)


def _geometry_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--base",
        type=_number,
        default=RAM_BASE,
        metavar="ADDR",
        help="guest address of offset 0 of the RAM file (default: %(default)#x)",
    )
    parser.add_argument(
        "--address",
        type=_number,
        default=FB_ADDRESS,
        metavar="ADDR",
        help="guest address of the framebuffer (default: %(default)#x)",
    )
    parser.add_argument(
        "--width",
        type=int,
        default=WIDTH,
        metavar="N",
        help="width in pixels (default: %(default)s)",
    )
    parser.add_argument(
        "--height",
        type=int,
        default=HEIGHT,
        metavar="N",
        help="height in pixels (default: %(default)s)",
    )
    parser.add_argument(
        "--stride",
        type=int,
        default=STRIDE,
        metavar="N",
        help="bytes per row (default: %(default)s)",
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="qemufb",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = parser.add_subparsers(dest="command", required=True)

    watch = sub.add_parser(
        "watch", help="print a line every time the frame changes, and a PNG per change"
    )
    watch.add_argument("ram", metavar="RAM_FILE", help="the file that backs the RAM of the guest")
    watch.add_argument(
        "log", metavar="SERIAL_LOG", help="the serial log of the guest, for its clock"
    )
    watch.add_argument(
        "prefix", metavar="OUT_PREFIX", help="the PNGs are written as OUT_PREFIX-<guest time>.png"
    )
    watch.add_argument("seconds", type=float, metavar="SECONDS", help="how long to watch")
    watch.add_argument(
        "--interval",
        type=float,
        default=2.0,
        metavar="S",
        help="seconds between two reads (default: %(default)s)",
    )
    _geometry_options(watch)
    watch.set_defaults(func=cmd_watch)

    read = sub.add_parser("read", help="write the frame as a PNG at half size")
    read.add_argument("ram", metavar="RAM_FILE", help="the file that backs the RAM of the guest")
    read.add_argument("out", metavar="OUT.png", help="the PNG to write")
    read.add_argument(
        "--stats",
        action="store_true",
        help="also print the distinct values of one pixel in 16 and the mean of each component",
    )
    _geometry_options(read)
    read.set_defaults(func=cmd_read)

    add_check_parser(sub)
    return parser


def _geometry(args: argparse.Namespace) -> Geometry:
    return Geometry(
        base=args.base,
        address=args.address,
        width=args.width,
        height=args.height,
        stride=args.stride,
    )


def _open_ram(path: str) -> int | None:
    """Open the RAM file read-only, or print the error and return None."""
    try:
        return os.open(path, os.O_RDONLY)
    except OSError as e:
        print(f"qemufb: cannot open {path}: {e.strerror}", file=sys.stderr)
        return None


class Watch:
    """One watch of the framebuffer: step() reads one frame, run() loops until the time is up."""

    def __init__(
        self,
        fd: int,
        log: str,
        prefix: str,
        geom: Geometry,
        seconds: float,
        interval: float = 2.0,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self.fd = fd
        self.log = log
        self.prefix = prefix
        self.geom = geom
        self.seconds = seconds
        self.interval = interval
        self.clock = clock
        self.t0 = clock()
        self.last: Statistics | None = None
        self.last_print = -100.0
        self.changes = 0

    def step(self, now: float) -> bool:
        """Read one frame at NOW seconds after the start; True when the reading changed.

        A line is printed when the reading differs from the one before, or every 30 seconds; a
        PNG is written when the reading changes to something that is not black.
        """
        try:
            raw = read_frame(self.fd, self.geom)
        except OSError as e:
            print(f"qemufb: {e}", flush=True)
            return False
        if len(raw) < self.geom.size:
            print(
                f"qemufb: {len(raw)} bytes at {self.geom.address:#x},"
                " the file is shorter than the framebuffer",
                flush=True,
            )
            return False
        stats = statistics(raw, self.geom)
        t = guest_time(self.log)
        changed = stats != self.last
        if changed or now - self.last_print >= 30.0:
            if changed:
                self.changes += 1
                if stats.distinct > 1 or stats.means != (0.0, 0.0, 0.0) or self.last is None:
                    name = f"{self.prefix}-{fmt_time(t).replace(':', '')}.png"
                    png(name, raw, self.geom)
                else:
                    name = "(black: no picture)"
            else:
                name = ""
            print(
                f"qemufb: {now:6.1f} s after the start, guest {fmt_time(t)}:"
                f" {stats.distinct} distinct of one pixel in 16,"
                f" mean red {stats.mean_red:.2f} green {stats.mean_green:.2f}"
                f" blue {stats.mean_blue:.2f} {name}",
                flush=True,
            )
            self.last_print = now
        self.last = stats
        return changed

    def run(self) -> int:
        """Watch for self.seconds, one step every self.interval; the number of changes."""
        while (now := self.clock() - self.t0) < self.seconds:
            self.step(now)
            time.sleep(self.interval)
        print(f"qemufb: {self.changes} changes in {self.clock() - self.t0:.0f} s", flush=True)
        return 0


def cmd_watch(args: argparse.Namespace) -> int:
    fd = _open_ram(args.ram)
    if fd is None:
        return 1
    try:
        return Watch(fd, args.log, args.prefix, _geometry(args), args.seconds, args.interval).run()
    finally:
        os.close(fd)


def cmd_read(args: argparse.Namespace) -> int:
    geom = _geometry(args)
    fd = _open_ram(args.ram)
    if fd is None:
        return 1
    try:
        try:
            raw = read_frame(fd, geom)
        except OSError as e:
            print(f"qemufb: {e}", file=sys.stderr)
            return 1
    finally:
        os.close(fd)
    if len(raw) < geom.size:
        print(
            f"qemufb: {len(raw)} bytes at {geom.address:#x},"
            " the file is shorter than the framebuffer",
            file=sys.stderr,
        )
        return 1
    if args.stats:
        stats = statistics(raw, geom)
        print(
            f"qemufb: {geom.address:#x}: {stats.distinct} distinct of one pixel in 16,"
            f" mean red {stats.mean_red:.2f} green {stats.mean_green:.2f}"
            f" blue {stats.mean_blue:.2f}"
        )
    png(args.out, raw, geom)
    print(f"qemufb: wrote {args.out} ({geom.width // 2}x{geom.height // 2})")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
