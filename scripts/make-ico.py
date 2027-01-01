#!/usr/bin/env python3
"""Puts PNG files of the application's icon into one ``.ico``, for Windows.

    scripts/make-ico.py PNG SIZE[:PNG SIZE]... OUT.ico

A size alone (``24``) takes its picture from ``SIZE.png`` in the folders of the PNG given; a pair
(``24:path``) says the file itself. The picture is written again from its pixels (8 bits, alpha,
no other chunk), so that the file does not depend on what drew it: the ``.ico`` is kept in git and
has to come out the same each time.

The sizes Windows asks for are made on a Mac from the drawing of ``tools/window/icon``:

    OUT=$(mktemp -d)
    xcrun swift tools/window/icon/make-icon.swift "$OUT/AppIcon.icns"
    iconutil -c iconset "$OUT/AppIcon.icns" -o "$OUT/AppIcon.iconset"
    for pair in 24:512 48:512 64:64; do
        size=${pair%%:*}; from=${pair#*:}
        sips -z "$size" "$size" "$OUT/AppIcon.iconset/icon_${from}x${from}@2x.png" \\
            --out "$OUT/$size.png"
    done
    scripts/make-ico.py "$OUT" 16 24 32 48 64 128 256 tools/window/windows/installer.ico

Standard library only. The format is the one of Windows (ICO): a directory of entries, each the
size, the number of colours (0: it is a PNG), the bytes and where they start, then the files.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

# of the PNG: the signature, the kinds of chunk before the pixels and after them
SIGNATURE = b"\x89PNG\r\n\x1a\n"
HEADER, DATA, END = b"IHDR", b"IDAT", b"IEND"
COLOURS = 6  # RGBA, 8 bits a component


class PictureError(Exception):
    """A file that is not a picture this script writes."""


def chunk(kind: bytes, body: bytes) -> bytes:
    """A chunk of a PNG: its length, its kind, its body and the check of the two."""
    check = struct.pack(">I", zlib.crc32(kind + body))
    return struct.pack(">I", len(body)) + kind + body + check


def read(path: Path) -> tuple[int, bytes]:
    """The width (the picture is square) and its pixels: RGBA, a row after the other."""
    data = path.read_bytes()
    if data[:8] != SIGNATURE:
        raise PictureError(f"{path}: not a PNG")
    width = height = 0
    packed = b""
    at = 8
    while at < len(data):
        if at + 8 > len(data):
            raise PictureError(f"{path}: a chunk without its head")
        length, kind = struct.unpack(">I4s", data[at : at + 8])
        body = data[at + 8 : at + 8 + length]
        if len(body) != length or at + 12 + length > len(data):
            raise PictureError(f"{path}: a chunk cut short")
        if kind == HEADER:
            if length != 13:
                raise PictureError(f"{path}: a head of {length} bytes")
            width, height, depth, colours, _, _, lace = struct.unpack(">IIBBBBB", body)
            if (depth, colours, lace) != (8, COLOURS, 0):
                raise PictureError(
                    f"{path}: {depth} bits, colour type {colours}, interlaced {lace}: "
                    "wanted 8 bits, RGBA, not interlaced"
                )
        elif kind == DATA:
            packed += body
        elif kind == END:
            break
        at += 12 + length
    if not width or width != height:
        raise PictureError(f"{path}: {width} by {height}: wanted a square")
    try:
        raw = zlib.decompress(packed)
    except zlib.error as error:
        raise PictureError(f"{path}: its pixels cannot be read ({error})") from error
    stride = 4 * width
    if len(raw) != height * (1 + stride):
        raise PictureError(f"{path}: {len(raw)} bytes of pixels, wanted {height * (1 + stride)}")
    # A row of PNG has a byte that says how it was filtered (0: as it is, to the left, up,
    # the average of both, their difference), then the pixels, each a difference of what was
    # asked. The rows are given back as they are.
    rows: list[bytes] = []
    previous = bytearray(stride)
    for y in range(height):
        start = y * (1 + stride)
        kind, line = raw[start], bytearray(raw[start + 1 : start + 1 + stride])
        for x in range(stride):
            left = line[x - 4] if x >= 4 else 0
            up = previous[x]
            corner = previous[x - 4] if x >= 4 else 0
            if kind == 1:
                line[x] = (line[x] + left) & 255
            elif kind == 2:
                line[x] = (line[x] + up) & 255
            elif kind == 3:
                line[x] = (line[x] + (left + up) // 2) & 255
            elif kind == 4:
                # the nearest of the three neighbours, by the slope of the corner
                first, second = abs(up - corner), abs(left - corner)
                third = abs(left + up - 2 * corner)
                if first <= second and first <= third:
                    near = left
                elif second <= third:
                    near = up
                else:
                    near = corner
                line[x] = (line[x] + near) & 255
            elif kind != 0:
                raise PictureError(f"{path}: row {y} is filtered as {kind}")
        rows.append(bytes(line))
        previous = line
    return width, b"".join(rows)


def png(width: int, pixels: bytes) -> bytes:
    """The picture as a PNG again: its head, its rows unfiltered, the end."""
    stride = 4 * width
    rows = b"".join(b"\x00" + pixels[at : at + stride] for at in range(0, len(pixels), stride))
    head = struct.pack(">IIBBBBB", width, width, 8, COLOURS, 0, 0, 0)
    return SIGNATURE + chunk(HEADER, head) + chunk(DATA, zlib.compress(rows, 9)) + chunk(END, b"")


def icon(pictures: list[tuple[int, bytes]]) -> bytes:
    """The ``.ico``: its entries from the smallest to the largest, then the files."""
    pictures = sorted(pictures)
    sizes = [size for size, _ in pictures]
    if len(set(sizes)) != len(sizes):
        raise PictureError(f"a size is given twice: {sizes}")
    files: list[bytes] = []
    for size, pixels in pictures:
        if not 1 <= size <= 256:
            raise PictureError(f"{size} pixels: wanted from 1 to 256")
        files.append(png(size, pixels))
    at = 6 + 16 * len(files)
    directory, body = struct.pack("<HHH", 0, 1, len(files)), b""
    for (size, _), file in zip(pictures, files, strict=True):
        # the side (0 says 256), the colours (0: it is a PNG), the planes and the bits
        directory += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(file), at)
        body += file
        at += len(file)
    return directory + body


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("folder", type=Path, help="where SIZE.png is for a size alone")
    parser.add_argument("sizes", nargs="+", metavar="SIZE[:PNG]")
    parser.add_argument("out", type=Path)
    options = parser.parse_args()
    pictures = []
    for given in options.sizes:
        size, _, name = given.partition(":")
        if not size.isdigit():
            sys.exit(f"{given}: a size is a number of pixels")
        path = Path(name) if name else options.folder / f"{size}.png"
        try:
            found, pixels = read(path)
        except (OSError, PictureError) as error:
            sys.exit(f"make-ico: {error}")
        if found != int(size):
            sys.exit(f"make-ico: {path}: {found} pixels, wanted {size}")
        pictures.append((found, pixels))
    try:
        made = icon(pictures)
        options.out.write_bytes(made)
    except (OSError, PictureError) as error:
        sys.exit(f"make-ico: {error}")
    print(f"{options.out}: {len(pictures)} sizes, {len(made)} bytes")
    print(f"{options.out}: {len(pictures)} sizes, {options.out.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
