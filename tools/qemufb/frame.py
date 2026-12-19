"""Read the framebuffer of the QEMU guest out of the file that backs its RAM.

The guest of ``tools.qemuboot`` runs on the ``virt`` machine with its RAM backed by a sparse
file (``-object memory-backend-file,...,share=on``): guest address ``0x40000000`` is offset 0 of
that file, so a guest address ``A`` sits at file offset ``A - 0x40000000``.  The default geometry
is a framebuffer at guest ``0x80000000``: 1920x1080, 32 bpp, stride 7680, a8r8g8b8, so the bytes
of a pixel in memory are blue, green, red, alpha (red is ``00 00 ff ff``).  ``tools.qemuboot
--fb`` puts its framebuffer in the top 16 MiB of the guest RAM instead and prints the
``tools.qemufb read`` command with that geometry.

    python -m tools.qemufb read RAM_FILE OUT.png [--stats]
    python -m tools.qemufb watch RAM_FILE SERIAL_LOG OUT_PREFIX SECONDS [--interval S]

``read`` writes the frame as a PNG at half size (960x540, RGB) and, with ``--stats``, prints the
distinct values of one pixel in 16 and the mean of each colour component.  ``watch`` reads the
frame every INTERVAL seconds (2 by default) for SECONDS, prints a line when the reading changes,
with the last time stamp of the serial log (the clock of the guest), and writes one PNG per
change.  Both take the geometry as options (--base, --address, --width, --height, --stride).
"""

from __future__ import annotations

import os
import re
import struct
import zlib
from dataclasses import dataclass
from typing import NamedTuple

RAM_BASE = 0x40000000
FB_ADDRESS = 0x80000000
WIDTH = 1920
HEIGHT = 1080
STRIDE = 7680
BYTES_PER_PIXEL = 4

# The clock of the guest as launchd prints it on the serial line.
TIMESTAMP = re.compile(rb"1970-01-01 (\d\d):(\d\d):(\d\d\.\d+)")
TAIL = 65536


@dataclass(frozen=True)
class Geometry:
    """Where the framebuffer is in the RAM file: guest addresses and pixel layout."""

    base: int = RAM_BASE
    address: int = FB_ADDRESS
    width: int = WIDTH
    height: int = HEIGHT
    stride: int = STRIDE

    @property
    def offset(self) -> int:
        """The file offset of the framebuffer: its guest address minus the base of the RAM."""
        return self.address - self.base

    @property
    def size(self) -> int:
        """The size of the framebuffer in the file: stride times height."""
        return self.stride * self.height


class Statistics(NamedTuple):
    """A reading of the frame: the distinct values of one pixel in 16 and the component means."""

    distinct: int
    mean_red: float
    mean_green: float
    mean_blue: float

    @property
    def means(self) -> tuple[float, float, float]:
        return (self.mean_red, self.mean_green, self.mean_blue)


def read_frame(fd: int, geom: Geometry) -> bytes:
    """Read the framebuffer from the RAM file; raises OSError when the file cannot be read."""
    return os.pread(fd, geom.size, geom.offset)


def statistics(raw: bytes, geom: Geometry) -> Statistics:
    """The distinct values of one pixel in 16, and the mean of each component over all pixels.

    The bytes of a pixel are blue, green, red, alpha; the means are returned as red, green, blue,
    rounded to two decimals.
    """
    words = memoryview(raw).cast("I")
    width, height, stride = geom.width, geom.height, geom.stride
    sampled: set[int] = set()
    sums = [0, 0, 0]
    for y in range(height):
        row = y * stride
        for x in range(0, width, 16):
            sampled.add(words[row // BYTES_PER_PIXEL + x])
        end = row + width * BYTES_PER_PIXEL
        sums[0] += sum(raw[row + 2 : end : 4])  # red
        sums[1] += sum(raw[row + 1 : end : 4])  # green
        sums[2] += sum(raw[row:end:4])  # blue
    n = width * height
    return Statistics(len(sampled), *(round(s / n, 2) for s in sums))


def png(path: str, raw: bytes, geom: Geometry) -> None:
    """Write the frame as a PNG at half size, RGB: every other pixel of every other row.

    Each output pixel takes the red, green and blue byte of the input pixel (whose bytes are
    blue, green, red, alpha).
    """
    width, height, stride = geom.width, geom.height, geom.stride
    rows = bytearray()
    for y in range(height // 2):
        base = (2 * y) * stride
        row = bytearray(width // 2 * 3)
        row[0::3] = raw[base + 2 : base + width * BYTES_PER_PIXEL : 8]
        row[1::3] = raw[base + 1 : base + width * BYTES_PER_PIXEL : 8]
        row[2::3] = raw[base : base + width * BYTES_PER_PIXEL : 8]
        rows += b"\0" + row

    def chunk(kind: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + kind
            + data
            + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
        )

    with open(path, "wb") as f:
        f.write(
            b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width // 2, height // 2, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows), 6))
            + chunk(b"IEND", b"")
        )


def guest_time(log: str) -> float | None:
    """The last time stamp of the serial log, as seconds since midnight of the guest."""
    try:
        with open(log, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - TAIL))
            tail = f.read()
    except OSError:
        return None
    stamps = TIMESTAMP.findall(tail)
    if not stamps:
        return None
    h, m, s = stamps[-1]
    return int(h) * 3600 + int(m) * 60 + float(s)


def fmt_time(t: float | None) -> str:
    """A guest time as HH:MM:SS.ss, or --:-- when the log holds no stamp yet."""
    if t is None:
        return "--:--"
    return f"{int(t // 3600):02d}:{int(t % 3600 // 60):02d}:{t % 60:05.2f}"
