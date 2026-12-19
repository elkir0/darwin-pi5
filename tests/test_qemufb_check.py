"""The ``check`` command of tools.qemufb: the PNG decoder, the statistics and the verdict.

The pictures are synthetic and written here with zlib and struct.  The calibration captures stay
out of the repository (they hold Apple's wallpaper), so the decoder is checked against an encoder
of its own, written from the PNG specification (RFC 2083), and the verdict against pictures whose
content is known: a black frame, a uniform frame, white noise, a menu bar without a wallpaper or
without a Dock, and a synthetic desktop with text in its menu bar, a wallpaper on a slope and a
Dock with icons.
"""

import json
import random
import struct
import zlib
from collections.abc import Sequence
from dataclasses import fields
from pathlib import Path
from typing import Any

import pytest

from tools.qemufb import check
from tools.qemufb.__main__ import build_parser, main
from tools.qemufb.frame import Geometry
from tools.qemufb.frame import png as write_frame

# The origin and the step, in x and in y, of the seven passes of Adam7.
ADAM7 = (
    (0, 0, 8, 8),
    (4, 0, 8, 8),
    (0, 4, 4, 8),
    (2, 0, 4, 4),
    (0, 2, 2, 4),
    (1, 0, 2, 2),
    (0, 1, 1, 2),
)
DARKEN = bytes(value * 6 // 10 for value in range(256))
LIGHTEN = bytes(value + (255 - value) * 7 // 10 for value in range(256))
BORDER = bytes(value * 5 // 10 for value in range(256))
ADD = [bytes((value + shift) & 255 for value in range(256)) for shift in range(256)]
ICONS = [
    (214, 60, 45),
    (52, 120, 220),
    (250, 190, 40),
    (70, 170, 80),
    (150, 70, 190),
    (40, 190, 200),
    (235, 120, 160),
    (120, 110, 100),
]
REGION_KEYS = {
    "rows",
    "cols",
    "step",
    "pixels",
    "distinct_colors",
    "capped",
    "non_black",
    "variance",
    "transitions_mean",
    "transitions_max",
    "short_runs",
    "ink",
    "text_rows",
    "neighbor_corr",
    "dominant_color",
    "dominant_share",
    "mean_luma",
    "row_luma_edge",
}


# An encoder of its own ----------------------------------------------------------------------------


def chunk(kind: bytes, data: bytes) -> bytes:
    """A PNG chunk: its length, its type, its data and its CRC."""
    return (
        struct.pack(">I", len(data))
        + kind
        + data
        + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    )


def paeth(a: int, b: int, c: int) -> int:
    """The Paeth predictor as RFC 2083 gives it: the nearest of the left, upper and corner bytes."""
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def filtered(row: bytes, above: bytes, kind: int, bpp: int) -> bytes:
    """ROW under the filter KIND, with the plain row ABOVE it (all zero when there is none)."""
    out = bytearray(len(row))
    for i, value in enumerate(row):
        left = row[i - bpp] if i >= bpp else 0
        up = above[i]
        corner = above[i - bpp] if i >= bpp else 0
        predictor = (0, left, up, (left + up) // 2, paeth(left, up, corner))[kind]
        out[i] = (value - predictor) & 255
    return bytes(out)


def packed(samples: Sequence[int], depth: int) -> bytes:
    """SAMPLES as the bytes of a PNG row, most significant bits first."""
    if depth == 16:
        return b"".join(struct.pack(">H", sample) for sample in samples)
    if depth == 8:
        return bytes(samples)
    bits = "".join(f"{sample:0{depth}b}" for sample in samples)
    bits += "0" * (-len(bits) % 8)
    return bytes(int(bits[i : i + 8], 2) for i in range(0, len(bits), 8))


def encode(
    width: int,
    height: int,
    pixels: Sequence[Sequence[tuple[int, ...]]],
    depth: int = 8,
    colour: int = 2,
    palette: Sequence[tuple[int, int, int]] | None = None,
    interlaced: bool = False,
    filters: Sequence[int] = (0,),
) -> bytes:
    """A PNG file for PIXELS: HEIGHT rows of WIDTH pixels, each a tuple of DEPTH-bit samples.

    COLOUR is the colour type (0 grey, 2 RGB, 3 palette, 4 grey and alpha, 6 RGBA); FILTERS gives
    the filter of the rows in turn, and it cycles.
    """
    bpp = max(1, len(pixels[0][0]) * depth // 8)
    passes = [pixels]
    if interlaced:
        passes = [
            [[pixels[y][x] for x in range(x0, width, dx)] for y in range(y0, height, dy)]
            for x0, y0, dx, dy in ADAM7
            if width > x0 and height > y0
        ]
    raw = bytearray()
    index = 0
    for rows in passes:
        above = b""
        for row in rows:
            plain = packed([sample for pixel in row for sample in pixel], depth)
            above = above or bytes(len(plain))
            kind = filters[index % len(filters)]
            index += 1
            raw.append(kind)
            raw += filtered(plain, above, kind, bpp)
            above = plain
    out = b"\x89PNG\r\n\x1a\n" + chunk(
        b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, interlaced)
    )
    if palette is not None:
        out += chunk(b"PLTE", b"".join(bytes(entry) for entry in palette))
    return out + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")


def rgb_png(pixels: bytes, width: int, height: int) -> bytes:
    """A PNG file for 8-bit RGB PIXELS, as ``qemufb read`` writes them: no filter, one IDAT."""
    stride = width * 3
    rows = b"".join(b"\0" + pixels[y * stride : (y + 1) * stride] for y in range(height))
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 6))
        + chunk(b"IEND", b"")
    )


def ihdr(
    width: int,
    height: int,
    depth: int = 8,
    colour: int = 2,
    compression: int = 0,
    filter_method: int = 0,
    interlace: int = 0,
) -> bytes:
    return chunk(
        b"IHDR",
        struct.pack(
            ">IIBBBBB", width, height, depth, colour, compression, filter_method, interlace
        ),
    )


# A valid 5x4 RGB file: a red pixel, then black, on each row.
SMALL_RAW = b"".join(b"\0" + bytes((255, 0, 0)) + b"\0" * 12 for _ in range(4))
SIGNATURE = b"\x89PNG\r\n\x1a\n"


def small_png() -> bytes:
    return SIGNATURE + ihdr(5, 4) + chunk(b"IDAT", zlib.compress(SMALL_RAW)) + chunk(b"IEND", b"")


def file(*chunks: bytes) -> bytes:
    return SIGNATURE + b"".join(chunks)


def with_raw(raw: bytes, header: bytes = ihdr(5, 4)) -> bytes:
    return file(header, chunk(b"IDAT", zlib.compress(raw)), chunk(b"IEND", b""))


def broken_files() -> list[tuple[bytes, str]]:
    """A broken PNG, and a word of the error it must raise."""
    png = small_png()
    indexed = ihdr(1, 1, colour=3, depth=8)
    return [
        (b"GIF89a not a png at all", "signature"),
        (SIGNATURE, "truncated"),
        (png[: 8 + 25 + 6], "truncated"),  # cut in the header of the IDAT chunk
        (png[:-5], "truncated"),  # cut in the CRC of IEND
        (png[:-12], "truncated"),  # no IEND
        (png[:-13], "truncated"),  # cut in the CRC of IDAT
        (png[:20] + bytes([png[20] ^ 0x80]) + png[21:], "bad CRC"),  # in IHDR
        (png[:44] + bytes([png[44] ^ 0x80]) + png[45:], "bad CRC"),  # in IDAT
        (png[:-1] + bytes([png[-1] ^ 0x80]), "bad CRC"),  # in IEND
        (
            file(ihdr(5, 4), chunk(b"IDAT", b"not a zlib stream"), chunk(b"IEND", b"")),
            "zlib",
        ),
        (with_raw(b"\0" * 8), "truncated"),
        (with_raw(b"\x05" + b"\0" * 63), "filter 5"),
        (with_raw(SMALL_RAW, ihdr(0, 4)), "zero dimension"),
        (file(ihdr(100000, 100000)), "too large"),
        (with_raw(SMALL_RAW, ihdr(5, 4, depth=3)), "bit depth 3"),
        (with_raw(SMALL_RAW, ihdr(5, 4, depth=1)), "bit depth 1"),
        (with_raw(SMALL_RAW, ihdr(5, 4, colour=1)), "colour type 1"),
        (with_raw(SMALL_RAW, ihdr(5, 4, colour=3, depth=16)), "bit depth 16"),
        (with_raw(SMALL_RAW, ihdr(5, 4, compression=1)), "compression method 1"),
        (with_raw(SMALL_RAW, ihdr(5, 4, filter_method=1)), "filter method 1"),
        (with_raw(SMALL_RAW, ihdr(5, 4, interlace=2)), "interlace method 2"),
        (file(chunk(b"IHDR", b"\0" * 12)), "13 expected"),
        (file(chunk(b"gAMA", b"\0\0\0\0")), "first chunk"),
        (file(ihdr(5, 4), ihdr(5, 4)), "two IHDR"),
        (file(ihdr(5, 4), chunk(b"IEND", b"")), "no IDAT"),
        (with_raw(b"\0\0", indexed), "without a PLTE"),
        (
            file(ihdr(5, 4), chunk(b"IDAT", b""), chunk(b"PLTE", b"\0\0\0"), chunk(b"IEND", b"")),
            "after the image data",
        ),
        (file(indexed, chunk(b"PLTE", b"\0\0\0\0")), "PLTE chunk of 4"),
        (
            file(
                indexed,
                chunk(b"PLTE", b"\xff\0\0"),
                chunk(b"IDAT", zlib.compress(b"\0\x07")),
                chunk(b"IEND", b""),
            ),
            "outside the palette",
        ),
        (file(ihdr(5, 4), chunk(b"ABCD", b"unknown critical chunk")), "critical chunk"),
    ]


# Synthetic pictures -------------------------------------------------------------------------------


def picture(width: int, height: int, seed: int = 5) -> list[list[tuple[int, int, int]]]:
    """A pseudo-random picture of WIDTH x HEIGHT 8-bit RGB pixels."""
    rng = random.Random(seed)
    return [
        [(rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(width)]
        for _ in range(height)
    ]


def wallpaper(width: int, height: int) -> list[bytes]:
    """A wallpaper on a slope: red and blue run along x, green along y."""
    red = bytes(x * 255 // width for x in range(width))
    blue = bytes(x * 200 // width for x in range(width))
    rows = []
    for y in range(height):
        row = bytearray(3 * width)
        row[0::3] = red
        row[1::3] = bytes([40 + y * 150 // height]) * width
        row[2::3] = blue.translate(ADD[y * 55 // height])
        rows.append(bytes(row))
    return rows


def stems(width: int) -> list[int]:
    """The columns of the strokes of the text of a menu bar: two clusters, one pixel wide."""
    clusters = range(14, 14 + width // 5), range(width - 14 - width // 6, width - 14)
    return [x for cluster in clusters for x in cluster if (x * 0x9E3779B1 >> 7) % 5 == 0]


def desktop(
    width: int,
    height: int,
    *,
    bar: int = 24,
    dock: int = 63,
    gap: int = 5,
    menubar: bool = True,
    icons: bool = True,
    wallpapered: bool = True,
    window: tuple[int, int, int, int] | None = None,
) -> bytes:
    """A synthetic macOS desktop as RGB pixels.

    A menu bar of BAR rows with text, a wallpaper, a Dock of DOCK rows with icons above GAP rows
    of wallpaper.  Each part can be left out; WINDOW paints a light window from (x0, y0) to
    (x1, y1), a title bar on its first 24 rows.
    """
    if wallpapered:
        rows = [bytearray(row) for row in wallpaper(width, height)]
    else:
        rows = [bytearray(3 * width) for _ in range(height)]
    if menubar:
        strokes = stems(width)
        for y in range(bar):
            rows[y][:] = rows[y].translate(DARKEN if wallpapered else LIGHTEN)
        for y in range(bar // 4, bar // 4 + max(5, bar * 5 // 12)):
            for i, x in enumerate(strokes):
                rows[y][3 * x : 3 * x + 3] = bytes([250 if i % 3 else 200]) * 3
    if window is not None:
        x0, y0, x1, y1 = window
        for y in range(y0, y1):
            shade = 206 if y < y0 + 24 else 236
            rows[y][3 * x0 : 3 * x1] = bytes([shade]) * (3 * (x1 - x0))
    top = height - gap - dock
    for y in range(top, height - gap):
        rows[y][:] = rows[y].translate(BORDER if y == top else LIGHTEN)
    size, pitch = dock * 3 // 5, dock * 9 // 10
    for index, x in enumerate(range(width // 20, width - width // 20 - size, pitch or 1)):
        if not (icons and size):
            break
        for y in range(top + (dock - size) // 2, top + (dock - size) // 2 + size):
            rows[y][3 * x : 3 * (x + size)] = bytes(ICONS[index % len(ICONS)]) * size
    return b"".join(bytes(row) for row in rows)


def noise(width: int, height: int, seed: int = 1) -> bytes:
    """White noise: independent bytes."""
    return random.Random(seed).randbytes(width * height * 3)


def flat(width: int, height: int, colour: tuple[int, int, int]) -> bytes:
    return bytes(colour) * (width * height)


def downscale(pixels: bytes, width: int, factor: int) -> tuple[int, int, bytes]:
    """One pixel in FACTOR in both directions: the same picture captured at a smaller size."""
    take = 3 * factor
    rows = []
    for y in range(0, len(pixels) // (3 * width), factor):
        row = pixels[y * 3 * width : (y + 1) * 3 * width]
        out = bytearray(3 * (-(-width // factor)))
        out[0::3], out[1::3], out[2::3] = row[0::take], row[1::take], row[2::take]
        rows.append(bytes(out))
    return -(-width // factor), len(rows), b"".join(rows)


def verdict(
    pixels: bytes, width: int, height: int, thresholds: check.Thresholds | None = None
) -> dict[str, Any]:
    """The result of the check of an 8-bit RGB picture."""
    return check.check_image(check.Image(width, height, pixels), thresholds)


# The decoder --------------------------------------------------------------------------------------


@pytest.mark.parametrize("size", [(37, 29), (1, 1), (9, 1), (1, 9), (8, 8), (33, 17)])
@pytest.mark.parametrize(
    "filters", [(0,), (1,), (2,), (3,), (4,), (0, 1, 2, 3, 4), (4, 2, 0, 3, 1)]
)
def test_the_row_filters_change_no_pixel(size: tuple[int, int], filters: Sequence[int]) -> None:
    pixels = picture(*size)
    expected = bytes(channel for row in pixels for pixel in row for channel in pixel)
    assert check.decode_png(encode(*size, pixels, filters=filters)).pixels == expected


@pytest.mark.parametrize(
    "size", [(37, 29), (1, 1), (9, 1), (1, 9), (8, 8), (33, 17), (2, 3), (3, 5)]
)
def test_an_interlaced_file_holds_the_same_pixels(size: tuple[int, int]) -> None:
    pixels = picture(*size)
    plain = check.decode_png(encode(*size, pixels)).pixels
    interlaced = encode(*size, pixels, interlaced=True, filters=(4, 1, 3, 0, 2))
    assert check.decode_png(interlaced).pixels == plain


def grey(value: int, depth: int) -> int:
    """A grey sample of DEPTH bits as a byte: scaled up below 8 bits, cut to its high byte at 16."""
    if depth < 8:
        return value * 255 // ((1 << depth) - 1)
    return value >> 8 if depth == 16 else value


def test_every_colour_type_and_depth_gives_the_expected_rgb() -> None:
    rng = random.Random(11)
    size = (37, 29)
    kept = {2: (0, 1, 2), 4: (0, 0, 0), 6: (0, 1, 2)}

    def rows(count: int, limit: int) -> list[list[tuple[int, ...]]]:
        return [
            [tuple(rng.randrange(limit) for _ in range(count)) for _ in range(37)]
            for _ in range(29)
        ]

    for depth in (1, 2, 4, 8, 16):
        grey_rows = rows(1, 1 << depth)
        expected = bytes(
            byte for row in grey_rows for (value,) in row for byte in (grey(value, depth),) * 3
        )
        assert check.decode_png(encode(*size, grey_rows, depth, 0)).pixels == expected
    for depth in (1, 2, 4, 8):
        count = min(7, 1 << depth)
        palette = [
            (rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(count)
        ]
        indexed = rows(1, count)
        expected = bytes(
            channel for row in indexed for (index,) in row for channel in palette[index]
        )
        encoded = encode(*size, indexed, depth, 3, palette, interlaced=True)
        assert check.decode_png(encoded).pixels == expected
    for depth in (8, 16):
        for colour in (2, 4, 6):
            colour_rows = rows(check.CHANNELS[colour], 1 << depth)
            expected = bytes(
                grey(pixel[i], depth) for row in colour_rows for pixel in row for i in kept[colour]
            )
            encoded = encode(*size, colour_rows, depth, colour, filters=(2, 4, 1))
            assert check.decode_png(encoded).pixels == expected


def test_what_read_writes_decodes(tmp_path: Path) -> None:
    """The PNG of ``qemufb read`` (RGB, 8 bits, no filter, half size) decodes to its pixels."""
    geom = Geometry(base=0, address=0, width=8, height=6, stride=32)
    # The bytes of a pixel are blue, green, red, alpha.
    raw = b"".join(b"".join(bytes((x, 255 - y, y, 255)) for x in range(8)) for y in range(6))
    path = tmp_path / "frame.png"
    write_frame(str(path), raw, geom)
    image = check.load_png(str(path))
    assert (image.width, image.height) == (4, 3)
    assert image.pixels == b"".join(
        bytes((2 * j, 255 - 2 * j, 2 * i)) for j in range(3) for i in range(4)
    )


def test_ancillary_chunks_split_data_and_trailing_bytes_are_ignored() -> None:
    """The IDAT chunks are one zlib stream cut in pieces; the other chunks are skipped."""
    stream = zlib.compress(SMALL_RAW)
    decorated = file(
        ihdr(5, 4),
        chunk(b"gAMA", struct.pack(">I", 45455)),
        chunk(b"tEXt", b"Comment\x00made by the test"),
        chunk(b"prVt", b"an ancillary chunk nobody knows"),
        chunk(b"IDAT", stream[:9]),
        chunk(b"IDAT", stream[9:]),
        chunk(b"tRNS", b"\0\0"),
        chunk(b"IEND", b""),
    )
    expected = check.decode_png(small_png()).pixels
    assert check.decode_png(decorated).pixels == expected
    assert check.decode_png(decorated + b"whatever follows the end").pixels == expected


def test_bytes_beyond_the_image_data_are_ignored() -> None:
    """A zlib stream that holds more than the image needs still decodes: the extra is dropped."""
    padded = file(
        ihdr(5, 4), chunk(b"IDAT", zlib.compress(SMALL_RAW + b"\0" * 40)), chunk(b"IEND", b"")
    )
    assert check.decode_png(padded).pixels == check.decode_png(small_png()).pixels


@pytest.mark.parametrize(("broken", "message"), broken_files())
def test_a_broken_file_is_refused(broken: bytes, message: str) -> None:
    with pytest.raises(check.ImageError, match=message):
        check.decode_png(broken)


# The statistics -----------------------------------------------------------------------------------


def test_grid_rows_keep_one_pixel_in_step() -> None:
    pixels = b"".join(bytes((x, y, 0)) for y in range(4) for x in range(6))
    rows = check.grid_rows(pixels, 6, 4, 2, 0, 4)
    assert rows == [b"".join(bytes((x, y, 0)) for x in (0, 2, 4)) for y in (0, 2)]


def mean(values: Sequence[float]) -> float:
    return sum(values) / len(values)


def luma(pixel: Sequence[int]) -> float:
    """The Rec. 601 luminance, as the module computes it for the means of the rows."""
    return (306 * pixel[0] + 601 * pixel[1] + 117 * pixel[2]) / 1024


def test_region_statistics_of_a_small_region() -> None:
    black, red, white, grey_ = (0, 0, 0), (200, 0, 0), (255, 255, 255), (100, 100, 100)
    lines = ((black, red, red, white, grey_, grey_), (black, red, red, red, grey_, white))
    rows = [b"".join(bytes(pixel) for pixel in line) for line in lines]
    stats = check.region_stats(rows, check.Thresholds())
    assert stats["pixels"] == 12
    assert stats["distinct_colors"] == 4
    assert stats["capped"] is False
    assert stats["non_black"] == pytest.approx(10 / 12, abs=1e-4)  # all but the two black pixels
    assert stats["dominant_color"] == [200, 0, 0]
    assert stats["dominant_share"] == pytest.approx(5 / 12, abs=1e-4)
    assert (stats["transitions_mean"], stats["transitions_max"]) == (3, 3)
    reds = [pixel[0] for line in lines for pixel in line]
    assert stats["variance"]["red"] == pytest.approx(
        mean([v**2 for v in reds]) - mean(reds) ** 2, abs=0.06
    )
    assert stats["variance"]["green"] == stats["variance"]["blue"]
    # A row is its own block: its background is its median luminance, 100 then 59, so that the
    # black and the white pixels are the ink, as two runs of one pixel on each row.
    assert stats["short_runs"] == 4
    assert stats["ink"] == pytest.approx(4 / 12, abs=1e-4)
    assert (stats["quiet"], stats["text_rows"]) == (0.0, 0)
    assert stats["mean_luma"] == pytest.approx(
        mean([luma(pixel) for line in lines for pixel in line]), abs=0.01
    )
    edges = [mean([luma(pixel) for pixel in line]) for line in lines]
    assert stats["row_luma_edge"] == pytest.approx(abs(edges[1] - edges[0]), abs=0.01)


def test_short_runs_are_one_to_three_ink_pixels() -> None:
    background, light = bytes((20, 20, 20)), bytes((240, 240, 240))

    def row(*changes: tuple[int, int]) -> bytes:
        out = bytearray(background * 64)
        for start, length in changes:
            out[3 * start : 3 * (start + length)] = light * length
        return bytes(out)

    # The long runs cross the boundary of two blocks of 8 pixels, as a long stroke would.
    rows = [row((10, 1), (30, 3), (46, 4)), row((10, 1), (30, 3), (45, 5))]
    stats = check.region_stats(rows, check.Thresholds(min_runs=2))
    assert stats["short_runs"] == 4  # on each row the run of 1 and the run of 3, not the longer
    assert stats["ink"] == pytest.approx(17 / 128, abs=1e-4)
    assert stats["quiet"] == pytest.approx(6 / 16)  # three blocks of eight without ink on each row
    assert stats["text_rows"] == 2
    assert check.region_stats(rows, check.Thresholds())["text_rows"] == 0  # 2 runs are not 8
    speckled = [bytes(random.Random(9).randbytes(64 * 3))]
    busy = check.region_stats(speckled, check.Thresholds(min_runs=2))
    assert busy["short_runs"] >= 2 and busy["quiet"] < 0.25
    assert busy["text_rows"] == 0  # ink in almost every block: noise, not text


def test_the_colour_count_stops_at_the_cap() -> None:
    rows = [bytes(channel for x in range(200) for channel in (x, x * 7 % 256, x * 13 % 256))]
    assert check.region_stats(rows, check.Thresholds())["distinct_colors"] == 200
    capped = check.region_stats(rows, check.Thresholds(colors_cap=40))
    assert (capped["distinct_colors"], capped["capped"]) == (40, True)


def test_the_neighbour_correlation_separates_noise_from_a_picture() -> None:
    # Luminance 0, 10, 20, 30: variance 125, squared differences 10 a side.
    squares = [bytes((value,) * 3) for value in (0, 10, 20, 30)]
    rows = [squares[0] + squares[1], squares[2] + squares[3]]
    corr = check.region_stats(rows, check.Thresholds())["neighbor_corr"]
    assert corr == {"horizontal": pytest.approx(0.6), "vertical": pytest.approx(-0.6)}
    random_rows = [bytes(random.Random(row).randbytes(64 * 3)) for row in range(8)]
    noisy = check.region_stats(random_rows, check.Thresholds())["neighbor_corr"]
    assert abs(noisy["horizontal"]) < 0.1
    assert abs(noisy["vertical"]) < 0.1
    smooth = [bytes(c for x in range(64) for c in (x * 4, y * 20, 128)) for y in range(8)]
    clean = check.region_stats(smooth, check.Thresholds())["neighbor_corr"]
    assert clean["horizontal"] == pytest.approx(1.0, abs=0.01)
    assert clean["vertical"] > 0.5
    flat_stats = check.region_stats([bytes((90, 90, 90)) * 64] * 4, check.Thresholds())
    assert flat_stats["variance"]["luma"] == 0
    assert flat_stats["neighbor_corr"] == {"horizontal": 0.0, "vertical": 0.0}
    assert flat_stats["dominant_share"] == 1.0


# The verdict --------------------------------------------------------------------------------------


def test_a_black_frame_is_not_a_desktop() -> None:
    result = verdict(flat(1280, 800, (0, 0, 0)), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert result["reasons"][:7] == [
        "menu bar: uniform, one colour covers 100.0% of it, at most 98% expected",
        "menu bar: no text, 0 text rows of at least 8 short runs, at least 3 expected",
        "centre: uniform, 1 colours, at least 32 expected",
        "centre: black, 0.0% of the pixels are not black, at least 50% expected",
        "centre: flat, luminance variance 0, at least 64 expected",
        "centre: no structure, neighbour correlation 0.000, at least 0.3 expected",
        "dock: uniform, one colour covers 100.0% of it, at most 98% expected",
    ]
    assert len(result["reasons"]) == 8
    assert result["reasons"][7].startswith("dock: does not stand out")
    assert (result["step"], result["dock"]["rows"], result["menubar"]["step"]) == (4, [736, 800], 1)


def test_a_uniform_frame_is_not_a_desktop() -> None:
    # Every criterion fails but "centre: black", which a frame of another colour does not meet.
    for colour, failed in (
        ((0, 0, 0), 8),
        ((128, 128, 128), 7),
        ((96, 189, 237), 7),
        ((255, 255, 255), 7),
    ):
        result = verdict(flat(640, 400, colour), 640, 400)
        assert result["verdict"] == check.NOT_DESKTOP
        assert len(result["reasons"]) == failed
        assert all("empty" not in reason for reason in result["reasons"])


def test_white_noise_is_not_a_desktop() -> None:
    result = verdict(noise(1280, 800), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert any("menu bar: no text" in reason for reason in result["reasons"])
    assert any("centre: no structure" in reason for reason in result["reasons"])
    assert any("dock: does not stand out" in reason for reason in result["reasons"])
    assert result["center"]["neighbor_corr"]["horizontal"] == pytest.approx(0, abs=0.05)


def test_a_menu_bar_alone_on_black_is_not_a_desktop() -> None:
    result = verdict(desktop(1280, 800, dock=0, wallpapered=False), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert result["menubar"]["text_rows"] >= 3  # the text is seen...
    assert (
        "centre: black, 0.0% of the pixels are not black, at least 50% expected"
        in result["reasons"]
    )
    assert (
        "dock: uniform, one colour covers 100.0% of it, at most 98% expected" in result["reasons"]
    )


def test_a_wallpaper_alone_is_not_a_desktop() -> None:
    result = verdict(desktop(1280, 800, menubar=False, dock=0), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert (
        "menu bar: no text, 0 text rows of at least 8 short runs, at least 3 expected"
        in result["reasons"]
    )
    assert any(reason.startswith("dock: does not stand out") for reason in result["reasons"])


def test_a_menu_bar_and_a_wallpaper_without_a_dock_is_not_a_desktop() -> None:
    result = verdict(desktop(1280, 800, dock=0), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert [reason.split(":")[0] for reason in result["reasons"]] == ["dock"]
    assert result["reasons"][0].startswith("dock: does not stand out")
    # The wallpaper slopes the same way from band to band: no step stands out.
    assert result["dock_level_steps"][0] == pytest.approx(result["dock_level_steps"][1], abs=2)


def test_a_dock_and_a_wallpaper_without_a_menu_bar_is_not_a_desktop() -> None:
    result = verdict(desktop(1280, 800, menubar=False), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert {reason.split(":")[0] for reason in result["reasons"]} == {"menu bar"}


def test_a_window_ending_above_the_dock_band_is_not_a_dock() -> None:
    """Without its Dock, a window whose bottom edge sits just above the Dock band stays a window."""
    result = verdict(desktop(1280, 800, dock=0, window=(200, 300, 1100, 704)), 1280, 800)
    assert result["verdict"] == check.NOT_DESKTOP
    assert [reason.split(":")[0] for reason in result["reasons"]] == ["dock"]


def test_a_dock_without_icons_is_found_by_its_level() -> None:
    result = verdict(desktop(1280, 800, icons=False), 1280, 800)
    assert result["verdict"] == check.DESKTOP
    # Without its icons the Dock band holds no transition: nothing stands out but its level.
    assert result["dock"]["transitions_mean"] == 0
    assert result["dock_transitions_ratio"] is None
    assert result["dock_level_steps"][1] > 24


def test_a_synthetic_desktop_is_a_desktop() -> None:
    result = verdict(desktop(1280, 800), 1280, 800)
    assert result["verdict"] == check.DESKTOP
    assert result["reasons"] == []
    assert result["menubar"]["text_rows"] == 10
    assert result["dock"]["transitions_mean"] > 3 * result["trend"]["transitions_mean"]
    lower, higher = sorted(result["dock_level_steps"])
    assert lower < 12 < 24 <= higher


def test_the_same_desktop_has_the_same_verdict_at_two_sizes() -> None:
    """1280x800, then 640x400 where the bar and the Dock keep their size in pixels."""
    large = verdict(desktop(1280, 800), 1280, 800)
    small = verdict(desktop(640, 400), 640, 400)
    assert large["verdict"] == small["verdict"] == check.DESKTOP
    assert (large["step"], small["step"]) == (4, 2)
    assert small["menubar"]["text_rows"] == 10
    # At 640x400 the Dock starts at 82 % of the height: its step is between the first two bands.
    assert small["dock_level_steps"][0] > 24 > abs(small["dock_level_steps"][1])


def test_a_capture_scaled_down_by_two_is_still_a_desktop() -> None:
    width, height, pixels = downscale(desktop(1280, 800), 1280, 2)
    result = verdict(pixels, width, height)
    assert (width, height) == (640, 400)
    assert result["verdict"] == check.DESKTOP
    assert result["reasons"] == []
    assert result["menubar"]["text_rows"] >= 3


def test_an_image_too_small_for_the_regions_is_not_a_desktop() -> None:
    result = verdict(flat(10, 6, (0, 0, 0)), 10, 6)
    assert result["verdict"] == check.NOT_DESKTOP
    assert any("empty" in reason for reason in result["reasons"])


def test_a_threshold_decides_and_every_one_has_its_default() -> None:
    pixels = desktop(640, 400)
    assert verdict(pixels, 640, 400)["verdict"] == check.DESKTOP
    strict = verdict(pixels, 640, 400, check.Thresholds(min_text_rows=100))
    assert strict["verdict"] == check.NOT_DESKTOP
    assert [reason.split(":")[0] for reason in strict["reasons"]] == ["menu bar"]
    for member in fields(check.Thresholds):
        assert getattr(check.Thresholds(), member.name) == member.default


# The command line ---------------------------------------------------------------------------------


def write(tmp_path: Path, name: str, data: bytes) -> Path:
    path = tmp_path / name
    path.write_bytes(data)
    return path


def run_check(capsys: pytest.CaptureFixture[str], *arguments: str) -> tuple[int, Any, str, str]:
    status = main(["check", *arguments])
    captured = capsys.readouterr()
    return status, json.loads(captured.out), captured.err, captured.out


def test_check_prints_the_json_of_one_image_and_exits_0_for_a_desktop(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    path = write(tmp_path, "desktop.png", rgb_png(desktop(640, 400), 640, 400))
    status, document, errors, text = run_check(capsys, str(path))
    assert status == 0
    assert document["file"] == str(path)
    assert document["verdict"] == "desktop"
    assert document["reasons"] == []
    assert (document["width"], document["height"], document["step"]) == (640, 400, 2)
    for region in ("menubar", "center", "trend", "above_dock", "dock"):
        assert set(document[region]) >= REGION_KEYS
        assert document[region]["pixels"] > 0
    assert set(document["thresholds"]) == {member.name for member in fields(check.Thresholds)}
    assert errors.strip() == f"qemufb: {path}: desktop"
    # One member per line, a region on a single line.
    lines = text.splitlines()
    assert lines[0] == "{" and lines[-1] == "}"
    assert sum(line.startswith(' "center": ') for line in lines) == 1
    assert len([line for line in lines if line.startswith(' "menubar": ')]) == 1
    menubar_line = next(line for line in lines if line.startswith(' "menubar": '))
    assert json.loads(menubar_line.strip()[len('"menubar": ') :].rstrip(",")) == document["menubar"]


def test_check_exits_1_for_an_image_that_is_not_a_desktop(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    path = write(tmp_path, "black.png", rgb_png(bytes(3 * 640 * 400), 640, 400))
    status, document, errors, _ = run_check(capsys, str(path))
    assert status == 1
    assert document["verdict"] == "not-desktop"
    assert len(document["reasons"]) == 8
    assert errors.strip().startswith(f"qemufb: {path}: not-desktop: ")


def test_check_groups_several_images_and_writes_the_json_out(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    good = write(tmp_path, "desktop.png", rgb_png(desktop(640, 400), 640, 400))
    bad = write(tmp_path, "black.png", rgb_png(bytes(3 * 640 * 400), 640, 400))
    out = tmp_path / "verdicts.json"
    status, document, errors, _ = run_check(capsys, str(good), str(bad), "--json-out", str(out))
    assert status == 1
    assert document["verdict"] == "not-desktop"
    assert [image["verdict"] for image in document["images"]] == ["desktop", "not-desktop"]
    assert [image["file"] for image in document["images"]] == [str(good), str(bad)]
    assert json.loads(out.read_text()) == document
    assert errors.count("qemufb: ") == 2
    assert run_check(capsys, str(good), str(good))[0] == 0


def test_check_exits_2_when_an_image_cannot_be_read(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    good = write(tmp_path, "desktop.png", rgb_png(desktop(640, 400), 640, 400))
    broken = write(tmp_path, "broken.png", small_png()[:-14])
    missing = tmp_path / "missing.png"
    status, document, errors, _ = run_check(capsys, str(good), str(broken), str(missing))
    assert status == 2
    assert document["verdict"] == "not-desktop"
    assert [image["verdict"] for image in document["images"]] == ["desktop", None, None]
    assert document["images"][1]["error"].startswith("truncated")
    assert "cannot read" in document["images"][2]["error"]
    assert "error: " in errors
    only_broken = run_check(capsys, str(broken))
    assert only_broken[0] == 2
    assert only_broken[1] == {
        "file": str(broken),
        "verdict": None,
        "error": only_broken[1]["error"],
        "thresholds": only_broken[1]["thresholds"],
    }


def test_every_threshold_has_its_option(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as stopped:
        main(["check", "--help"])
    assert stopped.value.code == 0
    # The help is folded on the width of the terminal: compare it flattened.
    help_text = " ".join(capsys.readouterr().out.split())
    parser = build_parser()
    for member in fields(check.Thresholds):
        option = f"--{member.name.replace('_', '-')}"
        assert option in help_text
        assert f"(default: {member.default})" in help_text
        # The option parses its own default back to the value the verdict uses.
        args = parser.parse_args(["check", "frame.png", option, str(member.default)])
        assert getattr(args, member.name) == member.default


def test_an_option_changes_the_verdict(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = write(tmp_path, "desktop.png", rgb_png(desktop(640, 400), 640, 400))
    assert run_check(capsys, str(path), "--min-text-rows", "100")[0] == 1
    assert run_check(capsys, str(path), "--min-text-rows", "3")[0] == 0
    black = write(tmp_path, "black.png", rgb_png(bytes(3 * 640 * 400), 640, 400))
    # One lowered threshold does not make a black frame a desktop: the other criteria hold.
    assert run_check(capsys, str(black), "--min-non-black", "0")[0] == 1
