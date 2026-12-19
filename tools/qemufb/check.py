"""Prove, without looking at it, that a PNG capture of the frame shows a macOS desktop.

    python -m tools.qemufb check IMAGE.png [IMAGE.png ...] [--json-out FILE] [--option VALUE]

The model that drives a boot cannot see the frames, so numbers are all it has.  ``check`` decodes
each PNG with the standard library only, measures five regions of the picture and prints their
statistics as JSON on stdout: the object of the image when there is one, else an object that
holds the list of them.  It prints one short line per image on stderr.  The exit status is 0
when every image is ``desktop``, 1 when one is ``not-desktop`` and 2 when one cannot be read
(the JSON then carries its ``error``).  ``--json-out`` also writes the JSON to a file.

The verdict is honest by construction: ``desktop`` needs every criterion below, anything else is
``not-desktop`` with one reason per failed criterion.  A black frame, a uniform frame, white
noise, a menu bar without a wallpaper or without a Dock are all ``not-desktop``.

Regions
-------
The image is first brought to a working grid of at most ``--max-width`` pixels: one pixel in N
is kept in both directions, so that the cost does not follow the size of the capture.  The
regions are fractions of the height, except the centre's margins; every bound is an option.
The fractions were measured on the calibration capture (1280x800, macOS 13.5): the menu bar is
rows 0 to 23 with its text in rows 6 to 15, the Dock is rows 732 to 794 with 5 rows of wallpaper
under it.  At 640x400 with a 1x interface the bar and the Dock keep their size in pixels, so
they count for twice as much of the height: the bounds are chosen to hold at both sizes.

- ``menubar``: ``--menubar-top`` to ``--menubar-bottom``, 0 to 0.06: the bar is 3 % of the height
  at 1280x800 and 6 % at 640x400.  Measured at full resolution, because its text is one pixel
  thick.
- ``center``: ``--center-top`` to ``--center-bottom``, 0.15 to 0.85, keeping ``--center-margin``
  (0.10) of the width off each side.  The wallpaper.
- ``dock``: ``--dock-top`` to ``--dock-bottom``, 0.92 to 1.0: inside the Dock at both sizes (the
  Dock starts at 82 % of the height at 640x400).
- ``above_dock``: ``--above-dock-top`` to ``--above-dock-bottom``, 0.84 to 0.92: the band just
  above it.
- ``trend``: ``--trend-top`` to ``--trend-bottom``, 0.76 to 0.84: the wallpaper higher up, above
  the top edge of the Dock at both sizes.

The bottom of the picture is thus cut in three bands of equal height, whose means of luminance
are compared from band to band: a wallpaper on a slope gives two neighbouring steps (9 from
band to band on the calibration capture), a Dock one large step (31 after 9).

Criteria and thresholds
-----------------------
(a) The menu bar is not uniform and carries text.
    - Not uniform: no colour covers more than ``--uniform-share`` (0.98) of the region.
    - Text: at least ``--min-text-rows`` (3) rows are text rows.  A text row holds at least
      ``--min-runs`` (8) short runs, is at most ``--max-ink`` (0.25) ink, and has at least
      ``--min-quiet`` (0.25) of its blocks without ink.  The background of a pixel is the median
      luminance of its block of ``--text-block`` (8) pixels: text is a sparse thing, so the median
      of a block that holds some stays on the background.  Ink is a pixel that stands out of it
      by ``--text-contrast`` (48) of luminance, either way, light on dark or dark on light; a
      short run is 1 to 3 ink pixels in a row.  On the calibration captures a text row of the
      menu bar holds 13 to 64 short runs for 2 to 8 % ink, the rows of the descenders of the
      letters 7 and 8, the other rows at most 4; scaled down by two, the text rows still hold
      11 to 42.  A row of white noise holds more runs,
      but a third of it is ink and almost every block holds some: it makes no text row.
(b) The centre is neither uniform nor black: at least ``--min-colors`` (32) colours, a luminance
    variance of at least ``--min-variance`` (64), and at least ``--min-non-black`` (0.50) of its
    pixels above ``--black`` (16): a pixel is black when its brightest channel is at most that.
(c) The Dock band is not uniform (as in (a)) and stands out from the wallpaper above it, by at
    least one of: the larger step of mean luminance between the three bands is at least
    ``--dock-delta`` (24) and ``--dock-trend`` (2) times the smaller; the mean luminance steps
    by ``--dock-edge`` (24) between two consecutive grid rows of the band (an edge of the Dock);
    the band holds ``--dock-transitions`` (6) transitions per row, ``--dock-ratio`` (3) times as
    many as ``trend`` (the icons).  A transition is a horizontal step of ``--transition`` (40)
    in one channel between two neighbouring pixels.
(d) The centre is structured, not made of independent pixels: the correlation of a pixel's
    luminance with its neighbours, horizontal and vertical together, is at least ``--min-corr``
    (0.30).  White noise gives 0, a picture more than 0.8.

A region counts at most ``--colors-cap`` (100000) colours: beyond, the count stops and the JSON
says ``"capped": true``.

Limits, to read before trusting a verdict
-----------------------------------------
- ``not-desktop`` is no proof that no desktop is drawn: a dark wallpaper (half of the centre
  under ``--black``), a picture of little contrast (the thresholds are absolute: 48 of luminance
  for the text, 24 between the Dock and the wallpaper), a Dock the user hid, or a capture scaled
  down by four or more, until the text of the menu bar vanishes, all fail a criterion.  The
  reasons give the numbers: lower the one threshold in question only once the other criteria
  agree.
- ``desktop`` can be wrong: a wallpaper whose top rows hold a fine texture reads as text, and a
  window whose bottom edge lies in the bottom 8 % of the screen when the Dock is missing reads
  as a Dock.  White noise, a black or uniform frame, a menu bar without a wallpaper or without a
  Dock, and a wallpaper that only slopes are refused.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import zlib
from collections import Counter
from collections.abc import Sequence
from dataclasses import dataclass, field, fields
from functools import cache
from itertools import accumulate
from operator import mul, sub
from struct import unpack_from
from typing import Any

SIGNATURE = b"\x89PNG\r\n\x1a\n"
MAX_PIXELS = 1 << 24  # a larger IHDR is refused before a single byte is allocated
# The bit depths each colour type allows, and the number of samples (channels) of a pixel.
DEPTHS = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
# Adam7: the origin and the step of each pass, in x then in y.
ADAM7 = (
    (0, 0, 8, 8),
    (4, 0, 8, 8),
    (0, 4, 4, 8),
    (2, 0, 4, 4),
    (0, 2, 2, 4),
    (1, 0, 2, 2),
    (0, 1, 1, 2),
)
DESKTOP = "desktop"
NOT_DESKTOP = "not-desktop"


class ImageError(ValueError):
    """A PNG that cannot be decoded; the message says what is wrong with the file."""


@dataclass(frozen=True)
class Image:
    """An 8-bit RGB image: WIDTH * HEIGHT * 3 bytes, a row after the other, red, green, blue."""

    width: int
    height: int
    pixels: bytes


def _option(default: int | float, help: str) -> Any:
    """A dataclass field with its help: the option of the command line is built from it."""
    return field(default=default, metadata={"help": help})


@dataclass(frozen=True)
class Thresholds:
    """Every number the verdict depends on; each is an option of ``check`` spelled ``--name``."""

    max_width: int = _option(320, "width of the working grid: one pixel in N is kept")
    menubar_top: float = _option(0.0, "where the menu bar region starts, over the height")
    menubar_bottom: float = _option(0.06, "where the menu bar region ends, over the height")
    center_top: float = _option(0.15, "where the centre region starts, over the height")
    center_bottom: float = _option(0.85, "where the centre region ends, over the height")
    center_margin: float = _option(
        0.10, "share of the width kept off each side of the centre region"
    )
    dock_top: float = _option(0.92, "where the Dock band starts, over the height")
    dock_bottom: float = _option(1.0, "where the Dock band ends, over the height")
    above_dock_top: float = _option(
        0.84, "where the region just above the Dock band starts, over the height"
    )
    above_dock_bottom: float = _option(
        0.92, "where the region just above the Dock band ends, over the height"
    )
    trend_top: float = _option(
        0.76, "where the band of wallpaper that gives its trend starts, over the height"
    )
    trend_bottom: float = _option(
        0.84, "where the band of wallpaper that gives its trend ends, over the height"
    )
    black: int = _option(16, "a pixel is black when its brightest channel is at most this")
    min_non_black: float = _option(0.50, "least share of non-black pixels in the centre")
    min_colors: int = _option(32, "least number of colours in the centre")
    min_variance: float = _option(64.0, "least luminance variance of the centre")
    min_corr: float = _option(0.30, "least neighbour correlation of the centre")
    uniform_share: float = _option(
        0.98, "a region is uniform when one colour covers at least this share of it"
    )
    transition: int = _option(40, "least step in one channel that makes a transition")
    text_contrast: int = _option(48, "least contrast of an ink pixel with the background")
    text_block: int = _option(
        8, "width of the blocks whose median luminance is the background of the text"
    )
    min_runs: int = _option(8, "least number of short runs in a text row")
    max_ink: float = _option(0.25, "greatest share of ink in a text row")
    min_quiet: float = _option(0.25, "least share of the blocks of a text row that hold no ink")
    min_text_rows: int = _option(3, "least number of text rows in the menu bar")
    dock_delta: float = _option(
        24.0, "least of the two steps of mean luminance between the three bottom bands"
    )
    dock_trend: float = _option(
        2.0, "least ratio of the larger step over the smaller: a Dock breaks the wallpaper's trend"
    )
    dock_edge: float = _option(
        24.0, "least step of mean luminance between two rows of the Dock band"
    )
    dock_transitions: float = _option(6.0, "least transitions per row in the Dock band")
    dock_ratio: float = _option(
        3.0, "least ratio of the transitions per row: Dock band over the wallpaper higher up"
    )
    colors_cap: int = _option(100000, "greatest number of colours a region counts")


# ---- The decoder ---------------------------------------------------------------------------------


def _header(payload: bytes) -> tuple[int, int, int, int, int]:
    """The IHDR fields: width, height, bit depth, colour type, interlace; raises ImageError."""
    if len(payload) != 13:
        raise ImageError(f"the IHDR chunk holds {len(payload)} bytes, 13 expected")
    width, height, depth, colour, compression, filter_method, interlace = unpack_from(
        ">IIBBBBB", payload
    )
    if width == 0 or height == 0:
        raise ImageError("the image has a zero dimension")
    if width * height > MAX_PIXELS:
        raise ImageError(f"{width}x{height} is too large: at most {MAX_PIXELS} pixels")
    if depth not in DEPTHS.get(colour, ()):
        raise ImageError(f"bit depth {depth} is not valid for colour type {colour}")
    if compression or filter_method:
        raise ImageError(f"compression method {compression}, filter method {filter_method}")
    if interlace > 1:
        raise ImageError(f"interlace method {interlace} is not 0 or 1")
    return width, height, depth, colour, interlace


def _palette(payload: bytes) -> list[bytes]:
    if not payload or len(payload) % 3 or len(payload) > 768:
        raise ImageError(f"a PLTE chunk of {len(payload)} bytes: 3 to 768, a multiple of 3")
    return [payload[i : i + 3] for i in range(0, len(payload), 3)]


@cache
def _expand(depth: int) -> tuple[bytes, ...]:
    """For a depth below 8, the samples of each byte, most significant first."""
    mask = (1 << depth) - 1
    return tuple(
        bytes((byte >> shift) & mask for shift in range(8 - depth, -1, -depth))
        for byte in range(256)
    )


@cache
def _grey_scale(depth: int) -> bytes:
    """For a grey depth below 8, the table that scales a sample to 0..255.

    The sample of a pixel is masked first: the table holds 256 entries, for a byte.
    """
    top = (1 << depth) - 1
    return bytes((value & top) * 255 // top for value in range(256))


def _samples(row: bytes, depth: int, count: int) -> bytes:
    """The samples of a row, one byte each; a 16-bit sample keeps its high byte."""
    if depth == 8:
        return row
    if depth == 16:
        return row[0::2]
    return b"".join(map(_expand(depth).__getitem__, row))[:count]


def _rgb(samples: bytes, colour: int, depth: int, palette: list[bytes] | None) -> bytes:
    """A row of samples as RGB bytes."""
    if colour == 2:
        return samples
    out = bytearray(3 * (len(samples) // CHANNELS[colour]))
    if colour in (0, 4):
        grey = samples if colour == 0 else samples[0::2]
        if depth < 8:
            grey = grey.translate(_grey_scale(depth))
        out[0::3] = out[1::3] = out[2::3] = grey
    elif colour == 6:
        out[0::3], out[1::3], out[2::3] = samples[0::4], samples[1::4], samples[2::4]
    elif palette is not None:
        try:
            return b"".join(map(palette.__getitem__, samples))
        except IndexError:
            raise ImageError("a pixel refers to a colour outside the palette") from None
    return bytes(out)


def _sub(row: bytes, bpp: int) -> bytes:
    """Undo the Sub filter: every byte gets the byte BPP places before it back, modulo 256."""
    out = bytearray(len(row))
    for offset in range(bpp):
        out[offset::bpp] = bytes(value & 255 for value in accumulate(row[offset::bpp]))
    return bytes(out)


@cache
def _masks(size: int) -> tuple[int, int]:
    """0x80 and 0x7f in every byte of a SIZE-byte integer."""
    high = int.from_bytes(b"\x80" * size, "big")
    return high, high ^ ((1 << (8 * size)) - 1)


def _up(row: bytes, prev: bytes) -> bytes:
    """Undo the Up filter: every byte gets the byte above it back, modulo 256.

    The addition is done at once on two big integers, whose bytes cannot carry into each other:
    the low 7 bits are added without the high ones, which are then put back by exclusive or.
    """
    high, low = _masks(len(row))
    a = int.from_bytes(row, "big")
    b = int.from_bytes(prev, "big")
    return (((a & low) + (b & low)) ^ (a & high) ^ (b & high)).to_bytes(len(row), "big")


@cache
def _halves() -> list[bytes]:
    """HALVES[a][b] is (a + b) // 2."""
    return [bytes((a + b) >> 1 for b in range(256)) for a in range(256)]


def _average(row: bytes, prev: bytes, bpp: int) -> bytes:
    """Undo the Average filter: every byte gets the mean of its left and upper neighbours.

    The first bytes of a row have no left neighbour: they get half of the upper one.
    """
    halves = _halves()
    out = bytearray(row)
    for i in range(min(bpp, len(row))):
        out[i] = (out[i] + prev[i] // 2) & 255
    for i in range(bpp, len(row)):
        out[i] = (out[i] + halves[out[i - bpp]][prev[i]]) & 255
    return bytes(out)


@cache
def _paeth_offsets() -> list[bytes]:
    """OFFSETS[x + 255][y + 255] is what the Paeth predictor adds to the upper-left byte.

    With x = above - above_left and y = left - above_left, the predictor is the upper-left byte
    plus y, or plus x, or itself: which one only depends on x and y, not on the bytes.
    """
    table = []
    for x in range(-255, 256):
        line = bytearray(511)
        for y in range(-255, 256):
            pa, pb, pc = abs(x), abs(y), abs(x + y)
            added = y if pa <= pb and pa <= pc else (x if pb <= pc else 0)
            line[y + 255] = added & 255
        table.append(bytes(line))
    return table


def _paeth(row: bytes, prev: bytes, bpp: int) -> bytes:
    """Undo the Paeth filter.

    The first bytes of a row have no left nor upper-left neighbour: their predictor is the byte
    above.
    """
    offsets = _paeth_offsets()
    out = bytearray(row)
    for i in range(min(bpp, len(row))):
        out[i] = (out[i] + prev[i]) & 255
    for i in range(bpp, len(row)):
        corner = prev[i - bpp]
        out[i] = (
            out[i] + corner + offsets[prev[i] - corner + 255][out[i - bpp] - corner + 255]
        ) & 255
    return bytes(out)


def _unfilter(
    raw: bytes, offset: int, rowlen: int, height: int, bpp: int
) -> tuple[list[bytes], int]:
    """The HEIGHT reconstructed rows of one pass, and the offset after them in RAW."""
    rows = []
    prev = bytes(rowlen)
    for _ in range(height):
        kind = raw[offset]
        row = raw[offset + 1 : offset + 1 + rowlen]
        offset += rowlen + 1
        if kind == 0:
            recon = row
        elif kind == 1:
            recon = _sub(row, bpp)
        elif kind == 2:
            recon = _up(row, prev)
        elif kind == 3:
            recon = _average(row, prev, bpp)
        elif kind == 4:
            recon = _paeth(row, prev, bpp)
        else:
            raise ImageError(f"unknown row filter {kind}")
        rows.append(recon)
        prev = recon
    return rows, offset


def decode_png(data: bytes) -> Image:
    """Decode a PNG held in memory to 8-bit RGB; raises ImageError when it cannot be.

    Everything the format allows is read: bit depths 1 to 16, the six colour types, the five row
    filters and Adam7 interlacing.  The result is always 8-bit RGB: an alpha channel is dropped,
    a palette is expanded, a 16-bit sample keeps its high byte.  The CRC of every chunk is
    checked, and so is the length of the image data.
    """
    if not data.startswith(SIGNATURE):
        raise ImageError("not a PNG: the 8-byte signature is missing")
    end = len(data)
    pos = 8
    header: tuple[int, int, int, int, int] | None = None
    palette: list[bytes] | None = None
    idat: list[bytes] = []
    ended = False
    while not ended:
        if end - pos < 12:
            raise ImageError(f"truncated: the chunk at byte {pos} is cut")
        (length,) = unpack_from(">I", data, pos)
        kind = data[pos + 4 : pos + 8]
        stop = pos + length + 12
        if stop > end:
            raise ImageError(f"truncated: the {kind!r} chunk at byte {pos} is cut")
        payload = data[pos + 8 : pos + 8 + length]
        (crc,) = unpack_from(">I", data, pos + 8 + length)
        if crc != zlib.crc32(data[pos + 4 : stop - 4]) & 0xFFFFFFFF:
            raise ImageError(f"bad CRC in the {kind!r} chunk at byte {pos}")
        if header is None:
            if kind != b"IHDR":
                raise ImageError("the first chunk is not IHDR")
            header = _header(payload)
        elif kind == b"IHDR":
            raise ImageError("two IHDR chunks")
        elif kind == b"IDAT":
            idat.append(payload)
        elif kind == b"PLTE":
            if idat:
                raise ImageError("a PLTE chunk after the image data")
            palette = _palette(payload)
        elif kind == b"IEND":
            ended = True
        elif kind[:1].isupper():
            raise ImageError(f"unsupported critical chunk {kind!r}")
        pos = stop
    assert header is not None
    width, height, depth, colour, interlace = header
    channels = CHANNELS[colour]
    if not idat:
        raise ImageError("no IDAT chunk: the file holds no image data")
    if colour == 3 and palette is None:
        raise ImageError("a palette image without a PLTE chunk")
    bpp = max(1, channels * depth // 8)
    # x origin, y origin, x step, y step, width, height and row length of each non-empty pass
    passes = []
    for x0, y0, dx, dy in ADAM7 if interlace else ((0, 0, 1, 1),):
        if width > x0 and height > y0:
            pw = -(-(width - x0) // dx)
            ph = -(-(height - y0) // dy)
            passes.append((x0, y0, dx, dy, pw, ph, (pw * channels * depth + 7) // 8))
    expected = sum(ph * (rowlen + 1) for *_, ph, rowlen in passes)
    try:
        raw = zlib.decompressobj().decompress(b"".join(idat), expected + 1)
    except zlib.error as e:
        raise ImageError(f"the image data is not a valid zlib stream: {e}") from e
    if len(raw) < expected:
        raise ImageError(f"truncated: the image data holds {len(raw)} bytes, {expected} expected")
    rowlen = width * 3
    if (depth, colour, interlace) == (8, 2, 0) and not any(raw[0 :: rowlen + 1]):
        # The usual capture: RGB, 8 bits, no filter: the rows only lose their first byte.
        stride = rowlen + 1
        return Image(
            width,
            height,
            b"".join(raw[y * stride + 1 : (y + 1) * stride] for y in range(height)),
        )
    pixels = bytearray(width * height * 3)
    offset = 0
    for x0, y0, dx, dy, pw, ph, rowlen in passes:
        rows, offset = _unfilter(raw, offset, rowlen, ph, bpp)
        for k, row in enumerate(rows):
            rgb = _rgb(_samples(row, depth, pw), colour, depth, palette)
            base = (y0 + k * dy) * width * 3
            for channel in range(3):
                pixels[base + x0 * 3 + channel : base + width * 3 : dx * 3] = rgb[channel::3]
    return Image(width, height, bytes(pixels))


def load_png(path: str) -> Image:
    """Read and decode a PNG file; raises ImageError when it cannot be read or decoded."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError as e:
        raise ImageError(f"cannot read {path}: {e.strerror}") from e
    return decode_png(data)


# ---- The statistics ------------------------------------------------------------------------------


def _bounds(top: float, bottom: float, size: int) -> tuple[int, int]:
    """[round(TOP * SIZE), round(BOTTOM * SIZE)), kept inside the image."""
    return max(0, min(size, round(top * size))), max(0, min(size, round(bottom * size)))


def grid_rows(
    pixels: bytes, width: int, height: int, step: int, top: int, bottom: int
) -> list[bytes]:
    """Rows TOP to BOTTOM of the image, one pixel in STEP in both directions."""
    rowbytes = width * 3
    take = step * 3
    columns = -(-width // step)
    rows = []
    for y in range(top, bottom, step):
        row = pixels[y * rowbytes : (y + 1) * rowbytes]
        out = bytearray(3 * columns)
        out[0::3] = row[0::take]
        out[1::3] = row[1::take]
        out[2::3] = row[2::take]
        rows.append(bytes(out))
    return rows


_SHORT_RUN = re.compile(rb"(?<=\x00)\x01{1,3}(?=\x00)")


def _no_region() -> dict[str, Any]:
    """The statistics of a region that falls outside the image."""
    return {
        "pixels": 0,
        "distinct_colors": 0,
        "capped": False,
        "non_black": 0.0,
        "variance": {"red": 0.0, "green": 0.0, "blue": 0.0, "luma": 0.0},
        "transitions_mean": 0.0,
        "transitions_max": 0,
        "short_runs": 0,
        "short_runs_per_row": 0.0,
        "ink": 0.0,
        "quiet": 0.0,
        "text_rows": 0,
        "neighbor_corr": {"horizontal": 0.0, "vertical": 0.0},
        "dominant_color": [0, 0, 0],
        "dominant_share": 1.0,
        "mean_luma": 0.0,
        "row_luma_edge": 0.0,
    }


def region_stats(rows: Sequence[bytes], t: Thresholds) -> dict[str, Any]:
    """The statistics of a region: ROWS are its rows, 3 bytes per pixel.

    A transition is a horizontal step of at least ``--transition`` in one channel.  The background
    of a pixel is the median luminance of its block of ``--text-block`` pixels; ink is a pixel
    that stands out of it by ``--text-contrast`` of luminance, and a quiet block one without ink.
    A short run is 1 to 3 ink pixels in a row, a text row one that holds at least ``--min-runs``
    of them, is at most ``--max-ink`` ink and has ``--min-quiet`` of its blocks quiet.  The
    neighbour correlation is 1 minus half the mean squared difference over the variance: 0 for
    independent pixels, 1 for a flat picture.  ``row_luma_edge`` is the largest step of the mean
    luminance between two consecutive rows.
    """
    width = len(rows[0]) // 3 if rows else 0
    height = len(rows)
    count = width * height
    if not count:
        return _no_region()
    colours: Counter[int] = Counter()
    capped = False
    non_black = 0
    sums = [0] * 8  # red, green, blue, luma: the sum, then the sum of the squares
    transitions: list[int] = []
    runs: list[int] = []
    inks: list[int] = []
    quiets: list[float] = []
    row_lumas: list[float] = []
    horizontal = vertical = 0
    previous: list[int] | None = None
    for row in rows:
        red, green, blue = row[0::3], row[1::3], row[2::3]
        luma = [
            (306 * r + 601 * g + 117 * b) >> 10 for r, g, b in zip(red, green, blue, strict=True)
        ]
        if not capped:
            colours.update(
                (r << 16) | (g << 8) | b for r, g, b in zip(red, green, blue, strict=True)
            )
            capped = len(colours) > t.colors_cap
        non_black += sum(1 for m in map(max, red, green, blue) if m > t.black)
        for i, channel in enumerate((red, green, blue, luma)):
            sums[2 * i] += sum(channel)
            sums[2 * i + 1] += sum(map(mul, channel, channel))
        changes = map(
            max,
            map(abs, map(sub, red[1:], red)),
            map(abs, map(sub, green[1:], green)),
            map(abs, map(sub, blue[1:], blue)),
        )
        transitions.append(sum(1 for d in changes if d >= t.transition))
        # The background of a pixel is the median luminance of its block: text is a sparse thing,
        # so the median of a block that holds some stays on the background.
        parts = [luma[i : i + t.text_block] for i in range(0, width, t.text_block)]
        medians = [sorted(part)[len(part) // 2] for part in parts]
        background = [median for median, part in zip(medians, parts, strict=True) for _ in part]
        flags = bytes(
            1 if abs(value - back) > t.text_contrast else 0
            for value, back in zip(luma, background, strict=True)
        )
        runs.append(len(_SHORT_RUN.findall(b"\0" + flags + b"\0")))
        inks.append(sum(flags))
        # A quiet block holds no ink: in a row of text most of the width is background, in a row
        # of noise almost every block holds some.
        blocks = [flags[i : i + t.text_block] for i in range(0, width, t.text_block)]
        quiets.append(sum(1 for block in blocks if not any(block)) / len(blocks))
        row_lumas.append((306 * sum(red) + 601 * sum(green) + 117 * sum(blue)) / (1024 * width))
        differences = list(map(sub, luma[1:], luma))
        horizontal += sum(map(mul, differences, differences))
        if previous is not None:
            differences = list(map(sub, luma, previous))
            vertical += sum(map(mul, differences, differences))
        previous = luma

    means = [s / count for s in sums[0::2]]
    # The mean luminance is weighed on the sums of the channels, without the truncation of the
    # per-pixel luminance: the steps between the bands at the bottom are differences of these.
    means[3] = (306 * sums[0] + 601 * sums[2] + 117 * sums[4]) / (1024 * count)
    variances = [max(0.0, s / count - m * m) for s, m in zip(sums[1::2], means, strict=True)]
    variance = variances[3]

    def correlation(squared: float, pairs: int) -> float:
        if pairs == 0 or variance <= 0.0:
            return 0.0
        return round(1.0 - squared / (2.0 * pairs * variance), 4)

    code, size = colours.most_common(1)[0]
    return {
        "pixels": count,
        "distinct_colors": t.colors_cap if capped else len(colours),
        "capped": capped,
        "non_black": round(non_black / count, 4),
        "variance": dict(
            zip(("red", "green", "blue", "luma"), (round(v, 1) for v in variances), strict=True)
        ),
        "transitions_mean": round(sum(transitions) / height, 2),
        "transitions_max": max(transitions),
        "short_runs": sum(runs),
        "short_runs_per_row": round(sum(runs) / height, 2),
        "ink": round(sum(inks) / count, 4),
        "quiet": round(sum(quiets) / height, 4),
        "text_rows": sum(
            1
            for run, ink, quiet in zip(runs, inks, quiets, strict=True)
            if run >= t.min_runs and ink <= t.max_ink * width and quiet >= t.min_quiet
        ),
        "neighbor_corr": {
            "horizontal": correlation(horizontal, height * (width - 1)),
            "vertical": correlation(vertical, (height - 1) * width),
        },
        "dominant_color": [code >> 16, (code >> 8) & 255, code & 255],
        "dominant_share": round(size / count, 4),
        "mean_luma": round(means[3], 2),
        "row_luma_edge": round(
            max((abs(b - a) for a, b in zip(row_lumas, row_lumas[1:], strict=False)), default=0.0),
            2,
        ),
    }


def check_image(image: Image, t: Thresholds | None = None) -> dict[str, Any]:
    """Measure the regions of an image and give the verdict; the module says the rest."""
    t = t or Thresholds()
    width, height = image.width, image.height
    step = max(1, -(-width // t.max_width))

    def measure(top: float, bottom: float, sampling: int, margin: float = 0.0) -> dict[str, Any]:
        y0, y1 = _bounds(top, bottom, height)
        x0, x1 = _bounds(margin, 1.0 - margin, width)
        c0, c1 = -(-x0 // sampling), -(-x1 // sampling)
        rows = [
            row[3 * c0 : 3 * c1] for row in grid_rows(image.pixels, width, height, sampling, y0, y1)
        ]
        return {"rows": [y0, y1], "cols": [x0, x1], "step": sampling, **region_stats(rows, t)}

    menubar = measure(t.menubar_top, t.menubar_bottom, 1)
    center = measure(t.center_top, t.center_bottom, step, t.center_margin)
    trend = measure(t.trend_top, t.trend_bottom, step)
    above = measure(t.above_dock_top, t.above_dock_bottom, step)
    dock = measure(t.dock_top, t.dock_bottom, step)
    # The steps of the mean luminance from one band to the next, from the top: a wallpaper on a
    # slope gives two neighbouring steps, a Dock one large step.
    steps = above["mean_luma"] - trend["mean_luma"], dock["mean_luma"] - above["mean_luma"]
    smaller, larger = sorted(abs(step) for step in steps)
    ratio = (
        dock["transitions_mean"] / trend["transitions_mean"] if trend["transitions_mean"] else None
    )

    reasons: list[str] = []

    def require(condition: bool, reason: str) -> None:
        """Record REASON when CONDITION does not hold."""
        if not condition:
            reasons.append(reason)

    def usable(name: str, region: dict[str, Any]) -> bool:
        """False, with a reason, when the region falls outside the image."""
        if region["pixels"]:
            return True
        reasons.append(f"{name}: empty, the image is too small")
        return False

    def not_uniform(name: str, region: dict[str, Any]) -> None:
        require(
            region["dominant_share"] <= t.uniform_share,
            f"{name}: uniform, one colour covers {region['dominant_share']:.1%} of it,"
            f" at most {t.uniform_share:.0%} expected",
        )

    if usable("menu bar", menubar):
        not_uniform("menu bar", menubar)
        require(
            menubar["text_rows"] >= t.min_text_rows,
            f"menu bar: no text, {menubar['text_rows']} text rows of at least {t.min_runs}"
            f" short runs, at least {t.min_text_rows} expected",
        )
    if usable("centre", center):
        require(
            center["distinct_colors"] >= t.min_colors,
            f"centre: uniform, {center['distinct_colors']} colours,"
            f" at least {t.min_colors} expected",
        )
        require(
            center["non_black"] >= t.min_non_black,
            f"centre: black, {center['non_black']:.1%} of the pixels are not black,"
            f" at least {t.min_non_black:.0%} expected",
        )
        require(
            center["variance"]["luma"] >= t.min_variance,
            f"centre: flat, luminance variance {center['variance']['luma']:.0f},"
            f" at least {t.min_variance:g} expected",
        )
        correlation = (
            center["neighbor_corr"]["horizontal"] + center["neighbor_corr"]["vertical"]
        ) / 2
        require(
            correlation >= t.min_corr,
            f"centre: no structure, neighbour correlation {correlation:.3f},"
            f" at least {t.min_corr:g} expected",
        )
    bottom = (("wallpaper band", trend), ("region above the dock", above), ("dock", dock))
    if all(usable(name, region) for name, region in bottom):
        not_uniform("dock", dock)
        stands_out = (
            larger >= t.dock_delta
            and larger >= t.dock_trend * smaller
            or dock["row_luma_edge"] >= t.dock_edge
            or (
                dock["transitions_mean"] >= t.dock_transitions
                and dock["transitions_mean"] >= t.dock_ratio * trend["transitions_mean"]
            )
        )
        require(
            stands_out,
            f"dock: does not stand out from the wallpaper above it, steps of mean luminance"
            f" {steps[0]:+.1f} then {steps[1]:+.1f} (the larger at least {t.dock_delta:g} and"
            f" {t.dock_trend:g} times the other), largest row step {dock['row_luma_edge']:.1f}"
            f" (at least {t.dock_edge:g}), {dock['transitions_mean']:.1f} transitions per row"
            f" against {trend['transitions_mean']:.1f} higher up (at least {t.dock_transitions:g},"
            f" {t.dock_ratio:g} times)",
        )
    return {
        "width": width,
        "height": height,
        "step": step,
        "verdict": NOT_DESKTOP if reasons else DESKTOP,
        "reasons": reasons,
        "menubar": menubar,
        "center": center,
        "trend": trend,
        "above_dock": above,
        "dock": dock,
        "dock_level_steps": [round(step, 2) for step in steps],
        "dock_transitions_ratio": round(ratio, 2) if ratio is not None else None,
    }


# ---- The command line ----------------------------------------------------------------------------


def _object_text(members: dict[str, Any], indent: str) -> str:
    """A JSON object with one member per line; a list of strings gets one line per string."""
    pad = indent + " "
    lines = []
    for key, value in members.items():
        if isinstance(value, list) and any(isinstance(item, str) for item in value):
            body = (
                "[\n"
                + ",\n".join(pad + " " + json.dumps(item) for item in value)
                + "\n"
                + pad
                + "]"
            )
        else:
            body = json.dumps(value, separators=(", ", ": "))
        lines.append(pad + json.dumps(key) + ": " + body)
    return "{\n" + ",\n".join(lines) + "\n" + indent + "}"


def dumps(document: dict[str, Any]) -> str:
    """The JSON of a result: one member per line, a region (or an image) on a single line."""
    images = document.get("images")
    if not isinstance(images, list):
        return _object_text(document, "")
    return (
        '{\n "images": [\n'
        + ",\n".join(_object_text(image, " ") for image in images)
        + '\n ],\n "verdict": '
        + json.dumps(document["verdict"])
        + ',\n "thresholds": '
        + json.dumps(document["thresholds"], separators=(", ", ": "))
        + "\n}"
    )


def cmd_check(args: argparse.Namespace) -> int:
    """The ``check`` command: the JSON of every image on stdout; the status is 0, 1 or 2."""
    thresholds = Thresholds(**{f.name: getattr(args, f.name) for f in fields(Thresholds)})
    used = {f.name: getattr(thresholds, f.name) for f in fields(Thresholds)}
    results: list[dict[str, Any]] = []
    for path in args.images:
        try:
            result: dict[str, Any] = {"file": path, **check_image(load_png(path), thresholds)}
            verdict = str(result["verdict"])
            if result["reasons"]:
                verdict += ": " + "; ".join(result["reasons"])
        except Exception as e:  # anything that keeps an image from being read is a read error
            result = {"file": path, "verdict": None, "error": _message(e)}
            verdict = f"error: {result['error']}"
        results.append(result)
        print(f"qemufb: {path}: {verdict}", file=sys.stderr)
    document: dict[str, Any]
    if len(results) == 1:
        document = results[0] | {"thresholds": used}
    else:
        verdict = DESKTOP if all(r["verdict"] == DESKTOP for r in results) else NOT_DESKTOP
        document = {"images": results, "verdict": verdict, "thresholds": used}
    text = dumps(document)
    print(text)
    if args.json_out:
        try:
            with open(args.json_out, "w", encoding="utf-8") as f:
                f.write(text + "\n")
        except OSError as e:
            print(f"qemufb: cannot write {args.json_out}: {e.strerror}", file=sys.stderr)
            return 2
    if any(r["verdict"] is None for r in results):
        return 2
    return 0 if document["verdict"] == DESKTOP else 1


def _message(error: Exception) -> str:
    return str(error) if isinstance(error, ImageError) else f"{type(error).__name__}: {error}"


def add_check_parser(sub: argparse._SubParsersAction[argparse.ArgumentParser]) -> None:
    """Add the ``check`` subcommand to the parser of ``tools.qemufb``."""
    parser = sub.add_parser(
        "check",
        help="say whether PNG captures of the frame show a macOS desktop (JSON on stdout)",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("images", metavar="IMAGE.png", nargs="+", help="a PNG capture of the frame")
    parser.add_argument("--json-out", metavar="FILE", help="also write the JSON to FILE")
    group = parser.add_argument_group(
        "thresholds", "every number the verdict depends on; the docstring says what each does"
    )
    for member in fields(Thresholds):
        group.add_argument(
            f"--{member.name.replace('_', '-')}",
            dest=member.name,
            type=type(member.default),
            default=member.default,
            metavar="N",
            help=f"{member.metadata['help']} (default: %(default)s)",
        )
    parser.set_defaults(func=cmd_check)
