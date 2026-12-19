import os
import struct
import zlib
from pathlib import Path

import pytest

from tools.qemufb.__main__ import Watch, main
from tools.qemufb.frame import (
    FB_ADDRESS,
    HEIGHT,
    RAM_BASE,
    STRIDE,
    WIDTH,
    Geometry,
    fmt_time,
    guest_time,
    png,
    read_frame,
    statistics,
)

# The four bands painted before a boot, from the top: red, green, blue, white.
BANDS = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255)]


@pytest.fixture
def geom() -> Geometry:
    """A small framebuffer: 64x32, stride 256, at file offset 0x1000 of a small RAM file."""
    return Geometry(base=0, address=0x1000, width=64, height=32, stride=256)


def make_ram(tmp_path: Path, geom: Geometry) -> Path:
    """A sparse RAM file: only the frame region is written."""
    ram = tmp_path / "ram.bin"
    with open(ram, "wb") as f:
        f.seek(geom.offset + geom.size - 1)
        f.write(b"\0")
    return ram


def paint(ram: Path, geom: Geometry, colours: list[tuple[int, int, int]]) -> None:
    """Paint horizontal bands of the given (red, green, blue) colours, from the top."""
    with open(ram, "r+b") as f:
        f.seek(geom.offset)
        for y in range(geom.height):
            r, g, b = colours[min(y * len(colours) // geom.height, len(colours) - 1)]
            f.write((bytes((b, g, r, 255)) * geom.width).ljust(geom.stride, b"\0"))


def read_png(path: Path) -> tuple[int, int, bytes]:
    """Parse a PNG: (width, height, decompressed IDAT), checking the signature and the CRCs."""
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    width = height = 0
    idat = b""
    pos = 8
    while pos < len(data):
        (length,) = struct.unpack_from(">I", data, pos)
        kind = data[pos + 4 : pos + 8]
        payload = data[pos + 8 : pos + 8 + length]
        (crc,) = struct.unpack_from(">I", data, pos + 8 + length)
        assert crc == zlib.crc32(kind + payload) & 0xFFFFFFFF
        if kind == b"IHDR":
            width, height, depth, colour, *_ = struct.unpack(">IIBBBBB", payload)
            assert (depth, colour) == (8, 2)
        elif kind == b"IDAT":
            idat += payload
        pos += 12 + length
    return width, height, zlib.decompress(idat)


def pixel(raw: bytes, width: int, x: int, y: int) -> tuple[int, int, int]:
    """The (red, green, blue) of one pixel of a decompressed PNG: one filter byte per row."""
    base = y * (1 + width * 3) + 1 + x * 3
    return raw[base], raw[base + 1], raw[base + 2]


def test_default_geometry_is_the_documented_one() -> None:
    geom = Geometry()
    assert (geom.base, geom.address, geom.width, geom.height, geom.stride) == (
        RAM_BASE,
        FB_ADDRESS,
        WIDTH,
        HEIGHT,
        STRIDE,
    )
    assert (RAM_BASE, FB_ADDRESS, WIDTH, HEIGHT, STRIDE) == (
        0x40000000,
        0x80000000,
        1920,
        1080,
        7680,
    )
    assert geom.offset == 0x40000000
    assert geom.size == 7680 * 1080


def test_statistics_of_four_bands(tmp_path: Path, geom: Geometry) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    fd = os.open(ram, os.O_RDONLY)
    try:
        raw = read_frame(fd, geom)
    finally:
        os.close(fd)
    assert len(raw) == geom.size
    stats = statistics(raw, geom)
    assert stats.distinct == 4
    assert stats.means == (127.5, 127.5, 127.5)


def test_png_is_half_size_rgb_and_keeps_the_band_colours(tmp_path: Path, geom: Geometry) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    fd = os.open(ram, os.O_RDONLY)
    try:
        raw = read_frame(fd, geom)
    finally:
        os.close(fd)
    out = tmp_path / "out.png"
    png(str(out), raw, geom)

    width, height, idat = read_png(out)
    assert (width, height) == (32, 16)
    assert len(idat) == 16 * (1 + 32 * 3)
    # Half row y is full row 2y, whose band is min(2y * 4 // 32, 3) = min(y // 4, 3).
    assert pixel(idat, width, 0, 0) == (255, 0, 0)
    assert pixel(idat, width, 31, 3) == (255, 0, 0)
    assert pixel(idat, width, 0, 5) == (0, 255, 0)
    assert pixel(idat, width, 17, 9) == (0, 0, 255)
    assert pixel(idat, width, 5, 13) == (255, 255, 255)


def test_guest_time_reads_the_last_stamp_of_the_log(tmp_path: Path) -> None:
    log = tmp_path / "serial.log"
    log.write_bytes(b"boot\n1970-01-01 01:02:03.50 first\n1970-01-01 02:03:04.25 last\n")
    assert guest_time(str(log)) == 2 * 3600 + 3 * 60 + 4.25
    assert fmt_time(guest_time(str(log))) == "02:03:04.25"
    log.write_bytes(b"no clock yet\n")
    assert guest_time(str(log)) is None
    assert fmt_time(guest_time(str(log))) == "--:--"
    assert guest_time(str(tmp_path / "missing.log")) is None


def test_watch_step_prints_a_line_when_the_frame_changes(
    tmp_path: Path, geom: Geometry, capsys: pytest.CaptureFixture[str]
) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    log = tmp_path / "serial.log"
    log.write_bytes(b"1970-01-01 12:34:56.78 launchd: hello\n")
    prefix = str(tmp_path / "out")

    fd = os.open(ram, os.O_RDONLY)
    try:
        watch = Watch(fd, str(log), prefix, geom, seconds=10.0, interval=0.01)
        assert watch.step(0.0) is True
        paint(ram, geom, [(10, 20, 30)])
        assert watch.step(0.5) is True
        assert watch.step(1.0) is False
    finally:
        os.close(fd)

    lines = capsys.readouterr().out.splitlines()
    assert len(lines) == 2
    assert "0.0 s after the start, guest 12:34:56.78: 4 distinct" in lines[0]
    assert "mean red 127.50 green 127.50 blue 127.50" in lines[0]
    assert lines[0].endswith("out-123456.78.png")
    assert "0.5 s after the start, guest 12:34:56.78: 1 distinct" in lines[1]
    assert "mean red 10.00 green 20.00 blue 30.00" in lines[1]
    assert watch.changes == 2
    assert (tmp_path / "out-123456.78.png").exists()


def test_watch_run_reports_the_changes(
    tmp_path: Path, geom: Geometry, capsys: pytest.CaptureFixture[str]
) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    log = tmp_path / "serial.log"
    log.write_bytes(b"1970-01-01 00:00:01.00 boot\n")
    argv = [
        "watch",
        str(ram),
        str(log),
        str(tmp_path / "out"),
        "0.05",
        "--interval",
        "0.01",
        "--base",
        "0",
        "--address",
        "0x1000",
        "--width",
        "64",
        "--height",
        "32",
        "--stride",
        "256",
    ]
    assert main(argv) == 0
    out = capsys.readouterr().out
    assert "1 changes in" in out
    assert (tmp_path / "out-000001.00.png").exists()


def test_read_writes_the_png_and_the_stats(
    tmp_path: Path, geom: Geometry, capsys: pytest.CaptureFixture[str]
) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    out = tmp_path / "frame.png"
    argv = [
        "read",
        str(ram),
        str(out),
        "--stats",
        "--base",
        "0",
        "--address",
        "0x1000",
        "--width",
        "64",
        "--height",
        "32",
        "--stride",
        "256",
    ]
    assert main(argv) == 0
    lines = capsys.readouterr().out.splitlines()
    assert lines[0] == (
        "qemufb: 0x1000: 4 distinct of one pixel in 16, mean red 127.50 green 127.50 blue 127.50"
    )
    assert lines[1] == f"qemufb: wrote {out} (32x16)"
    width, height, _ = read_png(out)
    assert (width, height) == (32, 16)


def test_cli_exit_codes(tmp_path: Path, geom: Geometry, capsys: pytest.CaptureFixture[str]) -> None:
    ram = make_ram(tmp_path, geom)
    paint(ram, geom, BANDS)
    out = tmp_path / "frame.png"
    geometry = [
        "--base",
        "0",
        "--address",
        "0x1000",
        "--width",
        "64",
        "--height",
        "32",
        "--stride",
        "256",
    ]

    # A missing RAM file is an error message and exit 1.
    missing = tmp_path / "missing.bin"
    assert main(["read", str(missing), str(out), *geometry]) == 1
    assert str(missing) in capsys.readouterr().err
    assert main(["watch", str(missing), str(tmp_path / "log"), str(out), "1", *geometry]) == 1
    assert str(missing) in capsys.readouterr().err

    # A RAM file shorter than the framebuffer is an error and exit 1.
    short = tmp_path / "short.bin"
    short.write_bytes(b"\0" * 16)
    assert main(["read", str(short), str(out), *geometry]) == 1
    assert "shorter than the framebuffer" in capsys.readouterr().err

    # Usage errors exit 2.
    for argv in ([], ["read"], ["bogus"], ["watch", str(ram)]):
        with pytest.raises(SystemExit) as exc:
            main(argv)
        assert exc.value.code == 2
