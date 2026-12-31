"""The upper bank of the Pi 5 (Q37): the packer's opt-in, ``pack --upper-bank``.

With it the ADT the packer builds carries ``/chosen/reserved-ranges``, empty:
the bootloader then widens the kernel's window to the top of the highest
``/memory`` bank of the firmware's tree and fills the property with the RAM it
withholds there, which the kernel never releases (``patches/0039``). Without the
opt-in the payload is what it was: the tests pin that.
``tests/test_loader_fdt.py`` runs the loader's side of it on the host.
"""

import re
import struct
from pathlib import Path

import pytest

from tools.adt.adt import (
    BOARDS,
    PI5,
    RESERVED_RANGES_MAX,
    RESERVED_RANGES_PAIR,
    build_adt,
    pi5_adt,
    read_prop,
    reserved_ranges,
    reserved_ranges_text,
    virt_adt,
)
from tools.payload.payload import align_up, build_payload, info_text, main, parse_payload

ROOT = Path(__file__).resolve().parents[1]

# The pairs the bootloader writes on the bench: the hole between the two banks
# of the Pi 5, and what the firmware keeps above the second (docs/facts.md).
NETWORK_BANK = (0x3F400000, 0xC00000)
CARD_BANK = (0x3F800000, 0x800000)

PROPERTY_HEADER = b"reserved-ranges".ljust(32, b"\0")


def make_macho() -> bytes:
    """A one-segment kernel, as tests/test_payload.py builds it."""
    vmaddr = 0xFFFFFFF007004000
    segment = struct.pack(
        "<II16s4QIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT".ljust(16, b"\0"),
        vmaddr,
        0x1000,
        0,
        0x1000,
        7,
        5,
        0,
        0,
    )
    unix_thread = bytearray(288)
    struct.pack_into("<II", unix_thread, 0, 0x5, 288)  # LC_UNIXTHREAD
    struct.pack_into("<II", unix_thread, 8, 6, 68)  # ARM_THREAD_STATE64
    struct.pack_into("<Q", unix_thread, 272, vmaddr + 0x100)
    commands = segment + bytes(unix_thread)
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(commands), 0, 0)
    image = bytearray(0x1000)
    image[:32] = header
    image[32 : 32 + len(commands)] = commands
    return bytes(image)


def adt_with_pairs(pairs: list[tuple[int, int]], size: int = 128) -> bytes:
    """The ADT of the Pi 5 with ``pairs`` in /chosen/reserved-ranges, the rest
    of the ``size`` bytes zero, as the bootloader leaves the property."""
    assert 16 * len(pairs) <= size
    adt = bytearray(build_adt(PI5, reserved_ranges=True))
    at = adt.index(PROPERTY_HEADER) + 32
    struct.pack_into("<I", adt, at, size)
    at += 4
    del adt[at : at + 128]
    adt[at:at] = bytes(size)
    for index, (start, length) in enumerate(pairs):
        struct.pack_into("<QQ", adt, at + 16 * index, start, length)
    return bytes(adt)


def test_the_tree_is_unchanged_without_the_opt_in() -> None:
    trees = (pi5_adt(), virt_adt(), build_adt(PI5, ramdisk=(0x4000000, 0x1000)))
    for adt in trees:
        assert b"reserved-ranges" not in adt
        assert read_prop(adt, "/chosen", "reserved-ranges") is None
        assert reserved_ranges(adt) is None
        assert reserved_ranges_text(adt) == "reserved-ranges: absent"


def test_the_opt_in_adds_the_empty_property_to_chosen_and_nothing_else() -> None:
    for board in BOARDS.values():
        plain = build_adt(board)
        upper = build_adt(board, reserved_ranges=True)
        value = read_prop(upper, "/chosen", "reserved-ranges")
        assert value == bytes(RESERVED_RANGES_MAX * RESERVED_RANGES_PAIR) == bytes(128)
        assert reserved_ranges(upper) == []
        assert (
            reserved_ranges_text(upper) == "reserved-ranges: 0 of 8 pairs, empty: nothing withheld"
        )
        # Take the property out: what is left is the tree without the opt-in,
        # but for /chosen, which counts one property more than without it.
        at = upper.index(PROPERTY_HEADER)
        stripped = upper[:at] + upper[at + 36 + 128 :]
        named = stripped.index(b"name".ljust(32, b"\0") + struct.pack("<I", 7) + b"chosen\0")
        node = named - 8
        assert stripped[node] == plain[node] + 1
        assert stripped[:node] + stripped[node + 1 :] == plain[:node] + plain[node + 1 :]
        assert len(upper) == len(plain) + 36 + 128


def test_eight_pairs_is_what_the_loader_and_the_kernel_expect() -> None:
    assert (RESERVED_RANGES_MAX, RESERVED_RANGES_PAIR) == (8, 16)
    fdt_h = (ROOT / "bootloader" / "include" / "fdt.h").read_text()
    assert re.search(r"^#define FDT_MAX_WITHHELD (\d+)$", fdt_h, re.M)[1] == "8"
    # The kernel's table, in the patch that adds it: one patch carries the reader.
    # (Read as bytes: a patch of the series is not valid UTF-8.)
    carrying = [
        path
        for path in (ROOT / "patches").glob("*.patch")
        if b"pmap_reserved_ranges_init" in path.read_bytes()
    ]
    assert len(carrying) == 1
    text = carrying[0].read_bytes().decode(errors="replace")
    found = re.search(r"^\+#define PMAP_RESERVED_RANGES_MAX (\d+)$", text, re.M)
    assert found[1] == "8"
    # The loader looks the property up under the names the packer writes.
    boot_c = (ROOT / "bootloader" / "src" / "boot.c").read_text()
    assert '"/chosen", "reserved-ranges"' in boot_c


def test_the_reader_walks_the_tree() -> None:
    adt = pi5_adt()
    assert read_prop(adt, "/", "compatible") == b"brcm,bcm2712\0"
    assert read_prop(adt, "/chosen", "dram-base") == struct.pack("<Q", 0x03000000)
    assert read_prop(adt, "/cpus/cpu0", "timebase-frequency") == struct.pack("<I", 54_000_000)
    assert read_prop(adt, "/arm-io/uart0", "reg") == struct.pack("<QQ", 0x001001000, 0x200)
    assert read_prop(adt, "/cpus", "reg") is None
    assert read_prop(adt, "/arm-io/uart1", "reg") is None


def test_pack_carries_the_property_only_when_asked() -> None:
    image = make_macho()
    plain, plain_header = build_payload(image)
    upper, upper_header = build_payload(image, upper_bank=True)
    assert reserved_ranges(parse_payload(plain)[2]) is None
    assert reserved_ranges(parse_payload(upper)[2]) == []
    # Only the ADT differs: it is longer by the property, and what follows it
    # has moved by as much and is what it was.
    moved = {"adt_size", "total_size", "cmdline_offset", "crc32"}
    for field in plain_header.__dataclass_fields__:
        if field not in moved:
            assert getattr(plain_header, field) == getattr(upper_header, field)
    assert upper_header.adt_size == plain_header.adt_size + 36 + 128
    shift = upper_header.cmdline_offset - plain_header.cmdline_offset
    assert shift == upper_header.total_size - plain_header.total_size
    behind = plain_header.adt_offset + plain_header.adt_size
    assert shift == align_up(behind + 36 + 128) - align_up(behind)
    plain_segments, _, plain_cmdline = parse_payload(plain)[1:]
    upper_segments, _, upper_cmdline = parse_payload(upper)[1:]
    assert plain_cmdline == upper_cmdline
    assert len(plain_segments) == len(upper_segments)
    for plain_seg, upper_seg in zip(plain_segments, upper_segments, strict=True):
        assert plain_seg.file_size == upper_seg.file_size
        assert plain_seg.vmaddr == upper_seg.vmaddr and plain_seg.vmsize == upper_seg.vmsize
        assert plain[plain_seg.file_offset :] == upper[upper_seg.file_offset :]


def test_pack_command_upper_bank(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    kernel = tmp_path / "kernel"
    kernel.write_bytes(make_macho())
    out = tmp_path / "payload.bin"
    common = ["pack", "--kernel", str(kernel), "--out"]

    assert main([*common, str(out)]) == 0
    assert "reserved-ranges: absent" in info_text(out.read_bytes())

    assert main([*common, str(out), "--upper-bank"]) == 0
    packed = out.read_bytes()
    assert "reserved-ranges: 0 of 8 pairs, empty: nothing withheld" in info_text(packed)
    assert main([*common, str(tmp_path / "again.bin"), "--upper-bank"]) == 0
    assert (tmp_path / "again.bin").read_bytes() == packed

    assert main(["info", str(out)]) == 0
    assert "reserved-ranges: 0 of 8 pairs, empty: nothing withheld" in capsys.readouterr().out


def test_upper_bank_needs_the_adt_built_here(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image = make_macho()
    with pytest.raises(ValueError, match="--upper-bank needs the ADT built here"):
        build_payload(image, adt=build_adt(PI5, reserved_ranges=True), upper_bank=True)

    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    adt = tmp_path / "tree.adt"
    adt.write_bytes(build_adt(PI5))
    out = tmp_path / "payload.bin"
    packed = main(
        ["pack", "--kernel", str(kernel), "--out", str(out), "--adt", str(adt), "--upper-bank"]
    )
    assert packed == 1
    assert not out.exists()
    assert "error: --upper-bank needs the ADT built here" in capsys.readouterr().err


def test_info_prints_what_the_loader_wrote() -> None:
    blob, _ = build_payload(make_macho(), adt=adt_with_pairs([NETWORK_BANK, CARD_BANK]))
    assert "reserved-ranges: absent" not in info_text(blob)
    assert "\n".join(
        [
            "reserved-ranges: 2 of 8 pairs, 1280 pages",
            f"  [0] 0x{NETWORK_BANK[0]:016x}+0x{NETWORK_BANK[1]:016x}  768 pages",
            f"  [1] 0x{CARD_BANK[0]:016x}+0x{CARD_BANK[1]:016x}  512 pages",
        ]
    ) in info_text(blob)


def test_the_pairs_are_read_as_the_kernel_reads_them() -> None:
    # Up to the first pair that is all zero: the pairs in use come first.
    adt = adt_with_pairs([NETWORK_BANK, (0, 0), CARD_BANK])
    assert reserved_ranges(adt) == [NETWORK_BANK]
    assert "reserved-ranges: 1 of 8 pairs, 768 pages" in reserved_ranges_text(adt)
    # At most eight, however many the property holds.
    nine = [(0x40000000 + 0x1000000 * i, 0x4000) for i in range(9)]
    assert reserved_ranges(adt_with_pairs(nine, size=144)) == nine[:8]
    # A pair with no length is kept as written: the kernel skips it; a reader
    # that stopped there would lose the ones behind it.
    assert reserved_ranges(adt_with_pairs([(0x50000000, 0), CARD_BANK])) == [
        (0x50000000, 0),
        CARD_BANK,
    ]
    # A property too short to hold a pair withholds nothing.
    assert reserved_ranges(adt_with_pairs([], size=8)) == []
    # 12 bytes, with or without a pair written in them: a pair is 16, so there is
    # nothing to withhold; and the properties that follow it in /chosen are read
    # as they were.
    short = adt_with_pairs([], size=12)
    assert reserved_ranges(short) == []
    assert read_prop(short, "/chosen", "embedded-panic-log-size") == bytes.fromhex("00001000")


def test_the_reader_ends_cleanly_on_a_tree_that_ends_inside_itself() -> None:
    adt = build_adt(PI5, reserved_ranges=True)
    # A property whose length is cut while all its bytes stay: the walker goes
    # on where it should not, and answers nothing rather than a pair.
    cut = bytearray(adt_with_pairs([NETWORK_BANK]))
    struct.pack_into("<I", cut, cut.index(PROPERTY_HEADER) + 32, 12)
    del cut[cut.index(PROPERTY_HEADER) + 36 + 12 :][:4]
    assert reserved_ranges(bytes(cut)) is None
    for cut in (0, 1, 8, 9, 40, len(adt) // 2, len(adt) - 1):
        assert read_prop(adt[:cut], "/chosen", "reserved-ranges") is None
    assert read_prop(b"\xff" * 64, "/chosen", "reserved-ranges") is None
    assert read_prop(b"", "/chosen", "reserved-ranges") is None
    assert reserved_ranges_text(b"\xff" * 64) == "reserved-ranges: absent"

    # A length that runs past the end of the tree.
    broken = bytearray(adt)
    at = broken.index(b"dram-base".ljust(32, b"\0")) + 32
    struct.pack_into("<I", broken, at, 0x7FFFFFF0)
    assert read_prop(bytes(broken), "/chosen", "dram-base") is None
    assert reserved_ranges_text(bytes(broken)) == "reserved-ranges: absent"

    # info never stops on such a tree.
    blob, _ = build_payload(make_macho(), adt=bytes(broken))
    assert "reserved-ranges: absent" in info_text(blob)
