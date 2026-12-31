import os
import re
import shutil
import struct
import subprocess
import time
from pathlib import Path

import pytest

from tools.adt.adt import (
    BCM2712_BLUETOOTH,
    BLOB_LENGTH_MAX,
    BLUETOOTH_COMPATIBLE,
    BLUETOOTH_TRANSPORT_UART,
    BOARDS,
    MACHINE_CHIP_ID,
    MACHINE_UNIQUE_CHIP_ID,
    QEMU_VIRT,
    Node,
    asmb_sip,
    blob_name_valid,
    blob_names,
    blob_prop_name,
    blob_value,
    bluetooth_uart,
    boot_utc,
    boot_uuid,
    boot_uuid_bytes,
    build_adt,
    has_bluetooth,
    has_boot_manifest_hash,
    has_brcm_pcie,
    has_machine_identifier,
    has_pcie_ecam,
    has_sleep_disabled,
    has_virtio_mmio,
    max_vnodes,
    owner_preboot_uuid,
    read_prop,
    root_matching,
    trust_cache_range,
    u32,
    u64,
)
from tools.payload.lz4 import (
    CONTAINER_HEADER_SIZE,
    CONTAINER_MAGIC,
    CONTAINER_MAX_RAW_SIZE,
    PAYLOAD_CAP_DEFAULT,
    ContainerHeader,
    compute_container_crc,
    pack_container,
    unpack_container,
)
from tools.payload.payload import (
    BOOT_LINE_LENGTH,
    HEADER_SIZE,
    L2_BLOCK_32M,
    MAGIC,
    RAMDISK_ROOT,
    VERSION,
    build_payload,
    info_text,
    main,
    parse_macho,
    parse_payload,
)

ROOT = Path(__file__).resolve().parents[1]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def make_macho() -> tuple[bytes, int, int]:
    vmaddr = 0xFFFFFFF007004000
    entry = vmaddr + 0x100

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
    struct.pack_into("<Q", unix_thread, 272, entry)

    commands = segment + bytes(unix_thread)
    header = struct.pack(
        "<IiiIIIII",
        0xFEEDFACF,
        0x0100000C,
        0,
        2,
        2,
        len(commands),
        0,
        0,
    )
    image = bytearray(0x1000)
    image[:32] = header
    image[32 : 32 + len(commands)] = commands
    image[0x800:0x808] = b"DTVKRNL!"
    return bytes(image), vmaddr, entry


def test_parse_macho_finds_segment_and_entry() -> None:
    image, vmaddr, entry = make_macho()
    macho = parse_macho(image)
    assert macho.entry == entry
    assert len(macho.segments) == 1
    assert macho.segments[0].vmaddr == vmaddr
    assert macho.segments[0].source_offset == 0
    assert macho.segments[0].file_size == 0x1000


def test_pack_and_parse_roundtrip() -> None:
    image, vmaddr, entry = make_macho()
    # An explicit base the loader takes: the page below it sits where phys_base does in a
    # 32 MiB block (both at the start of one).
    blob, header = build_payload(
        image,
        virt_base=0xFFFFFFF006004000,
        phys_base=0x02000000,
        mem_size=0x0FE000000,
        cmdline="debug=0xc serial=1",
    )
    assert header.magic == MAGIC
    assert header.version == VERSION
    assert header.header_size == HEADER_SIZE
    assert header.nsegs == 1
    assert header.entry_va == entry
    assert header.phys_base == 0x02000000
    assert header.virt_base == 0xFFFFFFF006004000
    assert len(blob) == header.total_size

    parsed, segments, adt, cmdline = parse_payload(blob)
    assert parsed.crc32 == header.crc32
    assert len(segments) == 1
    assert segments[0].vmaddr == vmaddr
    assert blob[segments[0].file_offset + 0x800 : segments[0].file_offset + 0x808] == b"DTVKRNL!"
    assert b"brcm,bcm2712" in adt
    assert cmdline == b"debug=0xc serial=1"


def test_crc_detects_corruption() -> None:
    image, _, _ = make_macho()
    blob, _ = build_payload(image)
    corrupted = bytearray(blob)
    corrupted[-1] ^= 0xFF
    with pytest.raises(ValueError, match="CRC"):
        parse_payload(bytes(corrupted))


def test_bad_macho_magic_is_rejected() -> None:
    with pytest.raises(ValueError, match="Mach-O"):
        parse_macho(b"\0" * 64)


def test_ramdisk_property_reaches_the_adt() -> None:
    image, _, _ = make_macho()
    blob, _ = build_payload(image, ramdisk=(0x100000000, 0x100000))
    _, _, adt, _ = parse_payload(blob)
    assert ramdisk_of(adt) == (0x100000000, 0x100000)


def test_ramdisk_image_is_loaded_behind_the_kernel_and_named_in_the_adt() -> None:
    image, vmaddr, _ = make_macho()
    ramdisk = bytes(range(256)) * 3  # 768 bytes, zero-padded to one 16 KiB page
    cmdline = f"serial=1 {RAMDISK_ROOT}"
    blob, header = build_payload(image, board="virt", ramdisk_image=ramdisk, cmdline=cmdline)

    assert header.nsegs == 2
    _, segments, adt, packed_cmdline = parse_payload(blob)
    kernel, disk = segments
    assert kernel.vmaddr == vmaddr
    # The first 16 KiB page above the kernel's own segment, which ends at +0x1000.
    assert disk.vmaddr == vmaddr + 0x4000
    assert disk.vmsize == disk.file_size == 0x4000
    assert blob[disk.file_offset : disk.file_offset + 0x300] == ramdisk
    assert blob[disk.file_offset + 0x300 : disk.file_offset + 0x4000] == bytes(0x3D00)

    # Where the bootloader copies a segment at that address (boot.c).
    physical = header.phys_base + 0x4000 + (disk.vmaddr - header.virt_base)
    assert ramdisk_of(adt) == (physical, 0x4000)
    assert b"linux,dummy-virt" in adt
    assert packed_cmdline == cmdline.encode()


def test_ramdisk_image_needs_its_boot_arg_in_the_command_line() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match=RAMDISK_ROOT):
        build_payload(image, ramdisk_image=b"dtv-init")


def test_ramdisk_image_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="ADT"):
        build_payload(
            image,
            ramdisk_image=b"dtv-init",
            cmdline=RAMDISK_ROOT,
            adt=bytes(4096),
        )


def test_pack_command_places_the_ramdisk(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, vmaddr, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    ramdisk = tmp_path / "ramdisk"
    ramdisk.write_bytes(b"dtv-init" * 32)
    out = tmp_path / "payload.bin"
    common = [
        "pack",
        "--kernel",
        str(kernel),
        "--out",
        str(out),
        "--board",
        "virt",
        "--ramdisk",
        str(ramdisk),
    ]

    assert main([*common, "--cmdline", "serial=1"]) == 1
    assert RAMDISK_ROOT in capsys.readouterr().err
    assert not out.exists()

    assert main([*common, "--cmdline", f"serial=1 {RAMDISK_ROOT}"]) == 0
    _, segments, adt, _ = parse_payload(out.read_bytes())
    assert len(segments) == 2
    assert ramdisk_of(adt) == (0x03000000 + 0x4000 + (segments[1].vmaddr - vmaddr), 0x4000)


def ramdisk_of(adt: bytes) -> tuple[int, int]:
    """The ``<base, size>`` pair of ``/chosen/memory-map/RAMDisk``, as XNU reads
    it (``IOFindBSDRoot``: two native ``uintptr_t``).

    A property is its name padded to 32 bytes, a 32-bit length, then the value
    (``tools.adt.adt._serialize``)."""
    property_header = b"RAMDisk".ljust(32, b"\0") + struct.pack("<I", 16)
    index = adt.index(property_header) + len(property_header)
    return struct.unpack_from("<QQ", adt, index)


def test_info_text_mentions_segments() -> None:
    image, _, _ = make_macho()
    blob, _ = build_payload(image)
    text = info_text(blob)
    assert "segments:   1" in text
    # The header's own link address, and a base 16 MiB into a 32 MiB block like it.
    assert "virt_base:  0xfffffff007004000" in text
    assert "phys_base:  0x0000000003000000" in text
    assert "header:     0xfffffff007004000, in the lowest segment" in text


def make_prelinked_macho() -> tuple[bytes, int, int, int]:
    """A kernel whose kext segment lies below its Mach-O header, as a prelinker emits one
    with a negative slide: ``__TEXT`` (the header) at its link address, ``__PRELINK_TEXT``
    40 MiB under it, ``__PRELINK_INFO`` above.

    The bytes are built here: three one-page segments, each with a marker word.
    Returns the image, the header's address, the lowest segment's address and the entry.
    """
    header_va = 0xFFFFFFF007004000
    prelink_va = header_va - 0x2800000
    info_va = header_va + 0x10000
    entry = header_va + 0x100

    def segment(name: bytes, vmaddr: int, fileoff: int) -> bytes:
        return struct.pack(
            "<II16s4QIIII",
            0x19,  # LC_SEGMENT_64
            72,
            name.ljust(16, b"\0"),
            vmaddr,
            0x1000,
            fileoff,
            0x1000,
            7,
            5,
            0,
            0,
        )

    unix_thread = bytearray(288)
    struct.pack_into("<II", unix_thread, 0, 0x5, 288)  # LC_UNIXTHREAD
    struct.pack_into("<II", unix_thread, 8, 6, 68)  # ARM_THREAD_STATE64
    struct.pack_into("<Q", unix_thread, 272, entry)

    # The order a prelinker leaves: the placeholders stay where the kernel had them.
    commands = (
        segment(b"__TEXT", header_va, 0)
        + segment(b"__PRELINK_TEXT", prelink_va, 0x1000)
        + segment(b"__PRELINK_INFO", info_va, 0x2000)
        + bytes(unix_thread)
    )
    macho_header = struct.pack(
        "<IiiIIIII",
        0xFEEDFACF,
        0x0100000C,
        0,
        2,  # MH_EXECUTE
        4,
        len(commands),
        0,
        0,
    )
    image = bytearray(0x3000)
    image[:32] = macho_header
    image[32 : 32 + len(commands)] = commands
    image[0x800:0x808] = b"DTVKRNL!"
    image[0x1800:0x1808] = b"DTVKEXT!"
    image[0x2800:0x2808] = b"DTVINFO!"
    return bytes(image), header_va, prelink_va, entry


# A base the loader takes for that kernel: the page below its image is 0xfffffff004800000,
# 8 MiB into a 32 MiB block, as 0x42800000 is in physical memory.
PHYS_BASE_PRELINKED = 0x42800000


def test_parse_macho_names_the_segment_of_the_header_when_kexts_precede_it() -> None:
    image, header_va, prelink_va, entry = make_prelinked_macho()
    macho = parse_macho(image)
    assert macho.header_vmaddr == header_va
    assert macho.entry == entry
    assert [(seg.name, seg.vmaddr, seg.source_offset) for seg in macho.segments] == [
        ("__TEXT", header_va, 0),
        ("__PRELINK_TEXT", prelink_va, 0x1000),
        ("__PRELINK_INFO", header_va + 0x10000, 0x2000),
    ]


def test_pack_takes_the_lowest_segment_as_the_base_when_kexts_precede_the_header() -> None:
    image, header_va, prelink_va, entry = make_prelinked_macho()
    blob, header = build_payload(image, phys_base=PHYS_BASE_PRELINKED, board="virt")
    # The base is the lowest segment: the page the loader puts at phys_base + 16 KiB.
    assert header.virt_base == prelink_va
    assert header.entry_va == entry
    assert header.nsegs == 3
    _, segments, _, _ = parse_payload(blob)
    assert [seg.vmaddr for seg in segments] == [header_va, prelink_va, header_va + 0x10000]
    # The header is still the first byte of __TEXT's data, which the loader copies to
    # phys_base + 16 KiB + (vmaddr - virt_base) (bootloader/src/boot.c): 40 MiB above the base.
    assert blob[segments[0].file_offset : segments[0].file_offset + 4] == bytes.fromhex("cffaedfe")
    where_the_loader_puts_the_header = header.phys_base + 0x4000 + (header_va - header.virt_base)
    assert where_the_loader_puts_the_header == PHYS_BASE_PRELINKED + 0x4000 + 0x2800000
    assert blob[segments[1].file_offset + 0x800 : segments[1].file_offset + 0x808] == b"DTVKEXT!"
    assert blob[segments[2].file_offset + 0x800 : segments[2].file_offset + 0x808] == b"DTVINFO!"


def test_pack_refuses_a_base_the_loader_refuses() -> None:
    image, _, _, _ = make_prelinked_macho()
    # The base of the QEMU runs suits a kernel whose page below the image is 16 MiB into a
    # 32 MiB block. This kernel's is at the start of one: the loader would stop on it.
    with pytest.raises(ValueError, match="kernel base is not aligned like its link address"):
        build_payload(image, phys_base=0x43000000, board="virt")


def test_pack_refuses_the_header_as_the_base_when_kexts_precede_it() -> None:
    image, header_va, prelink_va, _ = make_prelinked_macho()
    with pytest.raises(ValueError, match=f"below virt_base 0x{header_va:x}") as excinfo:
        build_payload(image, virt_base=header_va, phys_base=0x43000000, board="virt")
    # No segment may sit below the base: the lowest address is the one to give.
    assert f"the address of the lowest segment, 0x{prelink_va:x} here" in str(excinfo.value)


def test_ramdisk_goes_behind_the_last_segment_of_a_prelinked_kernel() -> None:
    image, header_va, _, _ = make_prelinked_macho()
    blob, _ = build_payload(
        image,
        board="virt",
        phys_base=PHYS_BASE_PRELINKED,
        ramdisk_image=b"dtv-init",
        cmdline=RAMDISK_ROOT,
    )
    _, segments, _, _ = parse_payload(blob)
    # __PRELINK_INFO ends at header + 0x11000: the next 16 KiB page.
    assert segments[-1].vmaddr == header_va + 0x14000


def test_info_text_says_where_the_header_is() -> None:
    image, header_va, prelink_va, _ = make_prelinked_macho()
    blob, _ = build_payload(image, phys_base=PHYS_BASE_PRELINKED, board="virt")
    text = info_text(blob)
    assert "segments:   3" in text
    assert f"virt_base:  0x{prelink_va:016x}" in text
    assert f"header:     0x{header_va:016x}, 1 segment below it" in text


def test_pack_command_names_the_rule_the_loader_applies(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, header_va, _, _ = make_prelinked_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "payload.bin"
    common = ["pack", "--kernel", str(kernel), "--out", str(out), "--board", "virt", "--phys-base"]

    assert main([*common, "0x43000000"]) == 1
    assert "kernel base is not aligned like its link address" in capsys.readouterr().err
    assert not out.exists()

    assert main([*common, hex(PHYS_BASE_PRELINKED)]) == 0
    assert f"header:     0x{header_va:016x}, 1 segment below it" in info_text(out.read_bytes())


def test_no_effaceable_storage_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="no-effaceable-storage"):
        build_payload(image, adt=bytes(4096), no_effaceable_storage=True)


def test_pack_command_carries_no_effaceable_storage(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(asked), "--no-effaceable-storage"]) == 0
    )

    assert "no-effaceable-storage" not in info_text(plain.read_bytes())
    assert "no-effaceable-storage" in info_text(asked.read_bytes())


def test_machine_identifier_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="machine-identifier"):
        build_payload(image, adt=bytes(4096), machine_identifier=True)


def test_machine_identifier_reaches_the_adt_and_the_info_text() -> None:
    """/chosen/unique-chip-id and /chosen/chip-id of ours: only when asked."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(image, board="virt", machine_identifier=True)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert not has_machine_identifier(plain_adt)
    assert read_prop(plain_adt, "/chosen", "unique-chip-id") is None
    assert read_prop(plain_adt, "/chosen", "chip-id") is None

    assert has_machine_identifier(asked_adt)
    assert read_prop(asked_adt, "/chosen", "unique-chip-id") == MACHINE_UNIQUE_CHIP_ID
    assert read_prop(asked_adt, "/chosen", "chip-id") == u32(MACHINE_CHIP_ID)

    assert "machine identifier of ours" not in info_text(plain)
    assert "chosen:     machine identifier of ours (IOPlatformUUID)" in info_text(asked)


def test_pack_command_carries_a_machine_identifier_of_ours(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert main(["pack", "--kernel", str(kernel), "--out", str(asked), "--machine-identifier"]) == 0

    assert "machine identifier of ours" not in info_text(plain.read_bytes())
    assert "chosen:     machine identifier of ours (IOPlatformUUID)" in info_text(
        asked.read_bytes()
    )


def test_sleep_disabled_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="sleep-disabled"):
        build_payload(image, adt=bytes(4096), sleep_disabled=True)


def test_sleep_disabled_reaches_the_adt_and_the_info_text() -> None:
    """/defaults/sleep-disabled: only when asked."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(image, board="virt", sleep_disabled=True)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert not has_sleep_disabled(plain_adt)
    assert read_prop(plain_adt, "/defaults", "sleep-disabled") is None

    assert has_sleep_disabled(asked_adt)
    assert read_prop(asked_adt, "/defaults", "sleep-disabled") == u32(1)
    # The node /defaults still carries serial-device, and only one node is named defaults.
    assert read_prop(asked_adt, "/defaults", "serial-device") == u32(1)

    assert "sleep disabled" not in info_text(plain)
    assert "defaults:   sleep disabled (no IOCPU on this board)" in info_text(asked)


def test_pack_command_carries_sleep_disabled(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert main(["pack", "--kernel", str(kernel), "--out", str(asked), "--sleep-disabled"]) == 0

    assert "sleep disabled" not in info_text(plain.read_bytes())
    assert "defaults:   sleep disabled (no IOCPU on this board)" in info_text(asked.read_bytes())


def test_max_vnodes_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="max-vnodes"):
        build_payload(image, adt=bytes(4096), max_vnodes=132096)


@pytest.mark.parametrize("count", [0, -1, 2**32])
def test_max_vnodes_refuses_what_is_not_a_positive_32_bit_count(count: int) -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="kern.maxvnodes"):
        build_payload(image, max_vnodes=count)


def test_max_vnodes_reaches_the_adt_and_the_info_text() -> None:
    """/defaults/kern.maxvnodes: only when asked."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(image, board="virt", max_vnodes=132096)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert max_vnodes(plain_adt) is None
    assert read_prop(plain_adt, "/defaults", "kern.maxvnodes") is None

    assert max_vnodes(asked_adt) == 132096
    assert read_prop(asked_adt, "/defaults", "kern.maxvnodes") == u32(132096)
    # The node /defaults still carries serial-device, and only one node is named defaults.
    assert read_prop(asked_adt, "/defaults", "serial-device") == u32(1)

    assert "kern.maxvnodes" not in info_text(plain)
    assert "defaults:   kern.maxvnodes 132096 (the vnode jetsam cap)" in info_text(asked)


def test_pack_command_carries_max_vnodes(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(asked), "--max-vnodes", "132096"]) == 0
    )

    assert "kern.maxvnodes" not in info_text(plain.read_bytes())
    assert "defaults:   kern.maxvnodes 132096 (the vnode jetsam cap)" in info_text(
        asked.read_bytes()
    )


@pytest.mark.parametrize("value", ["0", "-5", "abc", "1.5", "4294967296"])
def test_pack_command_refuses_a_bad_max_vnodes(tmp_path: Path, value: str) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "out.bin"

    with pytest.raises(SystemExit):
        main(["pack", "--kernel", str(kernel), "--out", str(out), "--max-vnodes", value])
    assert not out.exists()


def test_utc_time_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="--utc-time needs the ADT built here"):
        build_payload(image, adt=bytes(4096), utc_time=1765600000)


def test_utc_time_reaches_the_adt_and_the_info_text() -> None:
    """/chosen/dtv-boot-utc: only when asked."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(image, board="virt", utc_time=1765600000)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert boot_utc(plain_adt) is None
    assert read_prop(plain_adt, "/chosen", "dtv-boot-utc") is None

    assert boot_utc(asked_adt) == 1765600000
    assert read_prop(asked_adt, "/chosen", "dtv-boot-utc") == u64(1765600000)

    assert "boot UTC time" not in info_text(plain)
    assert "chosen:     boot UTC time 1765600000 (2025-12-13T04:26:40Z)" in info_text(asked)


def test_pack_command_carries_a_utc_time_in_seconds(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(asked), "--utc-time", "1765600000"])
        == 0
    )

    assert boot_utc(parse_payload(plain.read_bytes())[2]) is None
    assert boot_utc(parse_payload(asked.read_bytes())[2]) == 1765600000
    assert "boot UTC time" not in info_text(plain.read_bytes())
    assert "chosen:     boot UTC time 1765600000 (2025-12-13T04:26:40Z)" in info_text(
        asked.read_bytes()
    )


def test_pack_command_utc_time_now_is_the_host_time_at_packing(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "now.bin"

    before = int(time.time())
    assert main(["pack", "--kernel", str(kernel), "--out", str(out), "--utc-time", "now"]) == 0
    after = int(time.time())

    seconds = boot_utc(parse_payload(out.read_bytes())[2])
    assert seconds is not None
    assert before <= seconds <= after


def test_pack_command_utc_time_now_reads_time_time(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """``now`` is ``int(time.time())`` at packing, the fraction dropped."""
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "now.bin"
    monkeypatch.setattr(time, "time", lambda: 1765600000.75)

    assert main(["pack", "--kernel", str(kernel), "--out", str(out), "--utc-time", "now"]) == 0

    assert boot_utc(parse_payload(out.read_bytes())[2]) == 1765600000


BOOT_UUID = "9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B"


def test_boot_uuid_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="--boot-uuid needs the ADT built here"):
        build_payload(image, adt=bytes(4096), boot_uuid=BOOT_UUID)


def test_boot_uuid_reaches_the_adt_and_the_info_text() -> None:
    """/chosen/boot-uuid: only when asked."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(image, board="virt", boot_uuid=BOOT_UUID)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert boot_uuid(plain_adt) is None
    assert read_prop(plain_adt, "/chosen", "boot-uuid") is None

    assert boot_uuid(asked_adt) == BOOT_UUID
    assert read_prop(asked_adt, "/chosen", "boot-uuid") == BOOT_UUID.encode() + b"\0"

    assert "boot UUID" not in info_text(plain)
    assert f"chosen:     boot UUID {BOOT_UUID} (kern.bootuuid)" in info_text(asked)


def test_pack_command_carries_the_boot_uuid_it_is_given(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(asked), "--boot-uuid", BOOT_UUID]) == 0
    )

    assert boot_uuid(parse_payload(plain.read_bytes())[2]) is None
    assert boot_uuid(parse_payload(asked.read_bytes())[2]) == BOOT_UUID
    assert "boot UUID" not in info_text(plain.read_bytes())
    assert f"chosen:     boot UUID {BOOT_UUID} (kern.bootuuid)" in info_text(asked.read_bytes())


def test_pack_command_makes_a_new_boot_uuid_for_each_payload_without_a_value(
    tmp_path: Path,
) -> None:
    """``--boot-uuid`` alone, or with ``new``: a UUID made at packing, as the boot loader of
    a Mac makes one at each boot; two packings never give the same."""
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    outputs = [tmp_path / f"{name}.bin" for name in ("first", "second", "third")]

    assert main(["pack", "--kernel", str(kernel), "--out", str(outputs[0]), "--boot-uuid"]) == 0
    assert main(["pack", "--kernel", str(kernel), "--out", str(outputs[1]), "--boot-uuid"]) == 0
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(outputs[2]), "--boot-uuid", "new"]) == 0
    )

    made = [boot_uuid(parse_payload(path.read_bytes())[2]) for path in outputs]
    assert all(
        value is not None and boot_uuid_bytes(value) == value.encode() + b"\0" for value in made
    )
    assert len(set(made)) == 3


@pytest.mark.parametrize(
    "bad", ["", "9f1c2b7a3d4e4f508a6b1c2d3e4f5a6b", "new-", "0-0-0-0-0", "uuid"]
)
def test_pack_command_refuses_a_boot_uuid_uuid_parse_would_not_read(
    tmp_path: Path, bad: str
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "out.bin"
    with pytest.raises(SystemExit) as raised:
        main(["pack", "--kernel", str(kernel), "--out", str(out), "--boot-uuid", bad])
    assert raised.value.code == 2


@pytest.mark.parametrize(
    "bad", ["", "-1", "+5", "1.5", "0x10", "NOW", "yesterday", "1e9", " 5", "18446744073709551616"]
)
def test_pack_command_rejects_a_bad_utc_time(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], bad: str
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "bad.bin"

    with pytest.raises(SystemExit) as exc:
        main(["pack", "--kernel", str(kernel), "--out", str(out), "--utc-time", bad])

    assert exc.value.code == 2
    assert "--utc-time" in capsys.readouterr().err
    assert not out.exists()


def test_pack_command_refuses_a_utc_time_with_an_adt_from_outside(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    adt = tmp_path / "outside.adt"
    adt.write_bytes(bytes(4096))
    out = tmp_path / "refused.bin"

    argv = ["pack", "--kernel", str(kernel), "--out", str(out), "--adt", str(adt)]
    assert main(argv + ["--utc-time", "now"]) == 1

    assert "--utc-time needs the ADT built here, which carries /chosen" in capsys.readouterr().err
    assert not out.exists()


def test_payload_without_new_options_is_byte_identical() -> None:
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="virt", phys_base=0x43000000, mem_size=0x7D000000)
    explicit, _ = build_payload(
        image,
        board="virt",
        phys_base=0x43000000,
        mem_size=0x7D000000,
        trust_cache=None,
        trust_cache_image=None,
        root_volume_uuid=None,
        owner_preboot_uuid=None,
        apfs_route=False,
        lp_sip0=None,
        lp_sip1=None,
        virtio_mmio=False,
    )
    assert explicit == plain
    text = info_text(plain)
    assert "trustcache:" not in text
    assert "root-matching" not in text
    assert "virtio-mmio" not in text


def test_trust_cache_image_is_placed_below_kernel_and_announced() -> None:
    image, vmaddr, _ = make_macho()
    tc = struct.pack("<II", 1, 8) + bytes(range(256)) * 20  # 5128 bytes -> 1 page of 16 KiB
    orig_phys = 0x43000000
    orig_mem = 0x7D000000
    blob, header = build_payload(
        image,
        board="virt",
        phys_base=orig_phys,
        mem_size=orig_mem,
        trust_cache_image=tc,
    )
    assert header.nsegs == 2
    # Shifted down by 16 KiB so the trust cache lands right below segLOWEST.
    assert header.virt_base == vmaddr - 0x4000
    assert header.phys_base == orig_phys - 0x4000
    assert header.phys_base + header.mem_size == orig_phys + orig_mem
    # 32 MiB block alignment rule of bootloader/src/boot.c still holds.
    assert ((header.phys_base ^ (header.virt_base - 0x4000)) & (L2_BLOCK_32M - 1)) == 0

    _, segments, adt, _ = parse_payload(blob)
    kseg, tcseg = segments
    assert kseg.vmaddr == vmaddr
    # Kernel lands at the exact same physical address as without the trust cache.
    assert header.phys_base + 0x4000 + (kseg.vmaddr - header.virt_base) == orig_phys + 0x4000
    assert tcseg.vmaddr == vmaddr - 0x4000
    assert tcseg.file_size == tcseg.vmsize == 0x4000
    assert blob[tcseg.file_offset : tcseg.file_offset + len(tc)] == tc
    assert blob[tcseg.file_offset + len(tc) : tcseg.file_offset + 0x4000] == bytes(0x4000 - len(tc))

    tc_pa = header.phys_base + 0x4000
    assert trust_cache_range(adt) == (tc_pa, len(tc))
    # What XNU's arm_vm_prot_init computes as phystokv(paddr): strictly below segLOWEST (vmaddr).
    g_virt_base = header.virt_base - 0x4000
    g_phys_base = header.phys_base
    tc_va = tc_pa - g_phys_base + g_virt_base
    assert tc_va == tcseg.vmaddr < vmaddr

    text = info_text(blob)
    assert f"trustcache: 0x{tc_pa:016x}+0x{len(tc):x} ({len(tc)} bytes)" in text


def test_trust_cache_and_ramdisk_coexist_on_prelinked_kernel() -> None:
    image, header_va, prelink_va, _ = make_prelinked_macho()
    tc = b"T" * 0x5000  # 20 KiB -> 2 pages (0x8000)
    rd = b"R" * 0x300
    blob, header = build_payload(
        image,
        board="virt",
        phys_base=PHYS_BASE_PRELINKED,
        trust_cache_image=tc,
        ramdisk_image=rd,
        cmdline=f"serial=1 {RAMDISK_ROOT}",
    )
    assert header.virt_base == prelink_va - 0x8000
    assert header.phys_base == PHYS_BASE_PRELINKED - 0x8000
    assert ((header.phys_base ^ (header.virt_base - 0x4000)) & (L2_BLOCK_32M - 1)) == 0
    _, segments, adt, _ = parse_payload(blob)
    assert len(segments) == 5
    assert trust_cache_range(adt) == (PHYS_BASE_PRELINKED - 0x8000 + 0x4000, len(tc))
    # RAMDisk physical address is unaffected by the trust-cache shift.
    rd_seg = segments[-1]
    assert rd_seg.vmaddr == header_va + 0x14000
    expected_rd_pa = PHYS_BASE_PRELINKED + 0x4000 + (rd_seg.vmaddr - prelink_va)
    assert ramdisk_of(adt) == (expected_rd_pa, 0x4000)


def test_pack_command_apfs_route_and_virtio_mmio(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    tc = tmp_path / "merged.tc"
    tc.write_bytes(struct.pack("<II", 1, 8) + b"\x02" * 24)
    out = tmp_path / "apfs.bin"
    root_u = "84581E99-85BE-4957-AC53-2947E887B3E4"
    vg_u = "8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6"
    preboot_u = "0BAB6062-B9B4-4F63-BA6D-B774C1509568"

    rc = main(
        [
            "pack",
            "--kernel",
            str(kernel),
            "--out",
            str(out),
            "--board",
            "virt",
            "--phys-base",
            "0x43000000",
            "--trust-cache",
            str(tc),
            "--root-volume-uuid",
            root_u,
            "--boot-uuid",
            vg_u,
            "--preboot-volume-uuid",
            preboot_u,
            "--apfs-route",
            "--lp-sip0",
            "2",
            "--lp-sip1",
            "1",
            "--virtio-mmio",
        ]
    )
    assert rc == 0
    blob = out.read_bytes()
    _, _, adt, _ = parse_payload(blob)
    assert read_prop(adt, "/chosen", "crypto-hash-method") == b"sha2-384\0"
    assert has_boot_manifest_hash(adt)
    assert boot_uuid(adt) == vg_u
    assert owner_preboot_uuid(adt) == preboot_u
    assert root_matching(adt) is not None and root_u in root_matching(adt)  # type: ignore[operator]
    assert asmb_sip(adt) == (2, 1)
    assert trust_cache_range(adt) == (0x43000000, 32)
    assert has_virtio_mmio(adt)

    text = info_text(blob)
    assert "trustcache:" in text
    assert "root-matching" in text
    assert preboot_u in text
    assert "boot-manifest-hash" in text
    assert "asmb lp-sip0=2 lp-sip1=1" in text
    assert "virtio-mmio" in text

    # Pi 5 refuses --virtio-mmio.
    bad = tmp_path / "pi5-bad.bin"
    assert main(["pack", "--kernel", str(kernel), "--out", str(bad), "--virtio-mmio"]) == 1
    assert "virtio-mmio" in capsys.readouterr().err
    assert not bad.exists()

    # Empty trust cache file is rejected.
    empty_tc = tmp_path / "empty.tc"
    empty_tc.write_bytes(b"")
    assert (
        main(
            [
                "pack",
                "--kernel",
                str(kernel),
                "--out",
                str(bad),
                "--trust-cache",
                str(empty_tc),
            ]
        )
        == 1
    )
    assert "empty" in capsys.readouterr().err


def test_pack_pcie_ecam_writes_the_qemu_pcie_host(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "usb.bin"

    rc = main(
        [
            "pack",
            "--kernel",
            str(kernel),
            "--out",
            str(out),
            "--board",
            "virt",
            "--phys-base",
            "0x43000000",
            "--virtio-mmio",
            "--pcie-ecam",
        ]
    )
    assert rc == 0
    blob = out.read_bytes()
    _, _, adt, _ = parse_payload(blob)
    assert has_virtio_mmio(adt)
    assert has_pcie_ecam(adt)
    assert read_prop(adt, "/arm-io/pcie", "ecam-base") == u64(0x4010000000)
    assert "PCIe host pci-host-ecam-generic" in info_text(blob)

    # The board's own PCIe is not this one: the Pi 5 refuses the flag.
    bad = tmp_path / "pi5-bad.bin"
    assert main(["pack", "--kernel", str(kernel), "--out", str(bad), "--pcie-ecam"]) == 1
    assert "pcie-ecam" in capsys.readouterr().err


def test_pack_pcie_brcm_writes_the_board_pcie_host(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """pack --pcie-brcm: the Pi 5's root complex to RP1, and only the Pi 5's."""
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    out = tmp_path / "desk.bin"

    rc = main(
        [
            "pack",
            "--kernel",
            str(kernel),
            "--out",
            str(out),
            "--pcie-brcm",
        ]
    )
    assert rc == 0
    blob = out.read_bytes()
    _, _, adt, _ = parse_payload(blob)
    assert has_brcm_pcie(adt)
    assert not has_pcie_ecam(adt)
    assert not has_virtio_mmio(adt)
    assert read_prop(adt, "/arm-io/pcie2", "reg-base") == u64(0x10_0012_0000)
    assert "BCM2712 PCIe2 root complex to RP1" in info_text(blob)

    # QEMU virt has no BCM2712 root complex: the flag is refused there.
    bad = tmp_path / "virt-bad.bin"
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(bad), "--board", "virt", "--pcie-brcm"])
        == 1
    )
    assert "pcie-brcm" in capsys.readouterr().err
    assert not bad.exists()


def test_bluetooth_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="--bluetooth"):
        build_payload(image, adt=bytes(4096), bluetooth=True)


def test_bluetooth_node_says_what_the_firmware_s_tree_says() -> None:
    """/arm-io/bluetooth: the UART of the CYW43455's Bluetooth half as bcm2712-rpi-5-b.dtb gives
    serial@7d50c000 and its child bluetooth, and the two properties macOS reads."""
    adt = build_adt(BOARDS["pi5"], bluetooth=True)
    path = "/arm-io/bluetooth"

    # the firmware's own name for the half: how a tool finds the node
    assert read_prop(adt, path, "compatible") == BLUETOOTH_COMPATIBLE.encode() + b"\0"
    # serial@7d50c000: reg = <0x7d50c000 0x20>, an offset into /arm-io as the console's is
    assert read_prop(adt, path, "reg") == u64(0x150C000) + u64(0x20)
    assert read_prop(adt, "/arm-io", "ranges")[8:16] == u64(0x107C000000)
    assert read_prop(adt, path, "interrupt-parent") == read_prop(
        adt, "/arm-io/uart0", "interrupt-parent"
    )
    # interrupts = <0 276 4>: a shared interrupt, active at the high level
    assert read_prop(adt, path, "interrupts") == u32(0) + u32(276) + u32(4)
    # clock-frequency = <96000000>, the clk_sw_baud of the firmware's tree
    assert read_prop(adt, path, "clock-frequency") == u32(96_000_000)
    # shutdown-gpios = <&gio 29 0>: BT_ON, active high
    assert read_prop(adt, path, "dtv-bt-on") == u32(29)
    # max-speed = <3000000>, and what bluetoothd takes first: a UART controller
    assert read_prop(adt, path, "transport-speed") == u32(3_000_000)
    assert read_prop(adt, path, "transport-encoding") == u32(BLUETOOTH_TRANSPORT_UART)
    assert bluetooth_uart(adt) == BCM2712_BLUETOOTH
    # the address is the board's, known at run time: the driver publishes it on the nub
    assert read_prop(adt, path, "local-mac-address") is None


def test_bluetooth_reaches_the_adt_and_the_info_text() -> None:
    """/arm-io/bluetooth: only when asked; and only the Pi 5 has the UART."""
    image, _, _ = make_macho()
    plain, _ = build_payload(image, board="pi5")
    asked, _ = build_payload(image, board="pi5", bluetooth=True)

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert not has_bluetooth(plain_adt)
    assert read_prop(plain_adt, "/arm-io/bluetooth", "compatible") is None

    assert has_bluetooth(asked_adt)
    assert bluetooth_uart(asked_adt) == BCM2712_BLUETOOTH

    assert "bluetooth" not in info_text(plain)
    assert (
        "arm-io:     bluetooth: the CYW43455's UART at 0x150c000+0x20, SPI 276, 96000000 Hz, "
        "BT_ON gpio29, transport UART at 3000000 baud" in info_text(asked)
    )

    with pytest.raises(ValueError, match="bluetooth"):
        build_payload(image, board="virt", bluetooth=True)


def test_pack_command_carries_bluetooth(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert main(["pack", "--kernel", str(kernel), "--out", str(asked), "--bluetooth"]) == 0

    assert "bluetooth" not in info_text(plain.read_bytes())
    assert "transport UART at 3000000 baud" in info_text(asked.read_bytes())
    assert (
        main(
            [
                "pack",
                "--kernel",
                str(kernel),
                "--out",
                str(tmp_path / "q.bin"),
                "--board",
                "virt",
                "--bluetooth",
            ]
        )
        == 1
    )

    # QEMU virt has no CYW43455: the flag is refused there, and nothing is written.
    bad = tmp_path / "virt-bad.bin"
    assert (
        main(["pack", "--kernel", str(kernel), "--out", str(bad), "--board", "virt", "--bluetooth"])
        == 1
    )
    assert "bluetooth" in capsys.readouterr().err
    assert not bad.exists()


def test_the_command_line_has_the_kernels_room() -> None:
    """One length in three places: the kernel's structure, the loader's and the packer's."""
    sources = [ROOT / "bootloader" / "include" / "boot_args.h"]
    kernel = ROOT / "third_party" / "xnu" / "pexpert" / "pexpert" / "arm64" / "boot.h"
    if kernel.is_file():
        sources.append(kernel)
    for source in sources:
        found = re.findall(r"^#define\s+BOOT_LINE_LENGTH\s+(\d+)", source.read_text(), re.M)
        assert found == [str(BOOT_LINE_LENGTH)], source
    image, _, _ = make_macho()
    build_payload(image, cmdline="x" * (BOOT_LINE_LENGTH - 1))
    with pytest.raises(ValueError, match="the kernel's boot_args has room for 1024"):
        build_payload(image, cmdline="x" * BOOT_LINE_LENGTH)


def test_blob_needs_the_adt_built_here() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="--blob needs the ADT built here"):
        build_payload(image, adt=bytes(4096), blobs=[("cyw43455-clm", b"\x01\x02")])


def test_blob_reaches_the_adt_and_the_info_text() -> None:
    """/chosen/dtv,blob-<name>: only when asked, the bytes as they are, several at a time."""
    image, _, _ = make_macho()
    firmware = bytes(range(256)) * 2744 + b"\x00" * 7  # 702 471 bytes: a Wi-Fi firmware's size
    nvram = b"manfid=0x2d0\nccode=DE\nmacaddr=00:00:00:00:00:00\n"
    clm = bytes((i * 13 + 5) & 0xFF for i in range(2676))
    plain, _ = build_payload(image, board="virt")
    asked, _ = build_payload(
        image,
        board="virt",
        blobs=[("cyw43455-fw", firmware), ("cyw43455-nvram", nvram), ("cyw43455-clm", clm)],
    )

    _, _, plain_adt, _ = parse_payload(plain)
    _, _, asked_adt, _ = parse_payload(asked)
    assert blob_names(plain_adt) == []
    assert read_prop(plain_adt, "/chosen", "dtv,blob-cyw43455-fw") is None
    assert "dtv,blob-" not in info_text(plain)

    assert blob_names(asked_adt) == ["cyw43455-fw", "cyw43455-nvram", "cyw43455-clm"]
    assert blob_value(asked_adt, "cyw43455-fw") == firmware
    assert blob_value(asked_adt, "cyw43455-nvram") == nvram
    assert blob_value(asked_adt, "cyw43455-clm") == clm
    assert read_prop(asked_adt, "/chosen", "dtv,blob-cyw43455-fw") == firmware
    assert blob_value(asked_adt, "cyw43455-clm.bogus") is None
    assert info_text(asked).count("chosen:     dtv,blob-cyw43455-") == 3
    assert "chosen:     dtv,blob-cyw43455-fw (702471 bytes)" in info_text(asked)
    assert "chosen:     dtv,blob-cyw43455-clm (2676 bytes)" in info_text(asked)

    # A 700 KB property is far under every cap: the payload grew by the blob and its padding
    # only, and stays under the default loader's 64 MiB (Q135) with the tree's own room.
    assert len(asked) - len(plain) >= len(firmware) + len(nvram) + len(clm)
    # ... plus each property's 36-byte header (a 32-byte name and the length), the padding of
    # each value to a word, and the tree's alignment in the payload: nothing else moved.
    assert len(asked) - len(plain) < len(firmware) + len(nvram) + len(clm) + 3 * 36 + 12 + 16
    assert len(asked) < 64 * 1024 * 1024
    header, _, _, _ = parse_payload(asked)
    assert header.adt_size < 2**31


@pytest.mark.parametrize(
    "name",
    [
        "",
        "a" * 23,  # the prefix and the NUL leave 22
        "cyw43455/fw",
        "cyw 43455",
        "cyw43455/fw\x00",
        "fw\n",
        "fwé",
    ],
)
def test_blob_refuses_a_name_the_tree_cannot_hold(name: str) -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="a blob's name is 1 to 22 characters"):
        build_payload(image, board="virt", blobs=[(name, b"\x01")])
    with pytest.raises(ValueError):
        blob_prop_name(name)
    assert not blob_name_valid(name)
    assert blob_name_valid("cyw43455-fw") and blob_name_valid("a" * 22)


def test_blob_refuses_what_does_not_fit_or_repeats() -> None:
    image, _, _ = make_macho()
    with pytest.raises(ValueError, match="dtv,blob-fw: the blob is empty"):
        build_payload(image, board="virt", blobs=[("fw", b"")])
    with pytest.raises(ValueError, match="two blobs of one name"):
        build_payload(image, board="virt", blobs=[("fw", b"\x01"), ("fw", b"\x02")])
    with pytest.raises(ValueError, match="over the 31 bits of a property"):
        build_adt(QEMU_VIRT, blobs=[("fw", bytes(BLOB_LENGTH_MAX + 1))])
    # the tree itself refuses a property over 31 bits, whatever wrote it (the length was
    # silently masked before: the high bit made a 4 GiB property read as 0 bytes)
    root = Node("device-tree")
    with pytest.raises(ValueError, match="has 31 bits"):
        root.prop("dtv,blob-fw", bytes(BLOB_LENGTH_MAX + 1)).build()


def test_pack_command_carries_the_blobs_it_is_given(tmp_path: Path) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    firmware_file = tmp_path / "brcmfmac43455-sdio.bin"
    firmware_file.write_bytes(b"\x00\x20\x00\x00" + bytes((i & 0xFF) for i in range(1, 700)))
    nvram_file = tmp_path / "brcmfmac43455-sdio.txt"
    nvram_file.write_bytes(b"manfid=0x2d0\n")
    plain = tmp_path / "plain.bin"
    asked = tmp_path / "asked.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain)]) == 0
    assert (
        main(
            [
                "pack",
                "--kernel",
                str(kernel),
                "--out",
                str(asked),
                "--blob",
                f"cyw43455-fw={firmware_file}",
                "--blob",
                f"cyw43455-nvram={nvram_file}",
            ]
        )
        == 0
    )

    assert blob_names(parse_payload(plain.read_bytes())[2]) == []
    asked_adt = parse_payload(asked.read_bytes())[2]
    assert blob_value(asked_adt, "cyw43455-fw") == firmware_file.read_bytes()
    assert blob_value(asked_adt, "cyw43455-nvram") == nvram_file.read_bytes()


def test_pack_command_refuses_a_bad_blob(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    blob = tmp_path / "blob.bin"
    blob.write_bytes(b"\x01\x02")
    empty = tmp_path / "empty.bin"
    empty.write_bytes(b"")
    out = tmp_path / "out.bin"
    base = ["pack", "--kernel", str(kernel), "--out", str(out)]

    # not NAME=FILE
    with pytest.raises(SystemExit) as raised:
        main([*base, "--blob", str(blob)])
    assert raised.value.code == 2
    assert "--blob takes NAME=FILE" in capsys.readouterr().err
    # a name the tree cannot hold
    with pytest.raises(SystemExit) as raised:
        main([*base, "--blob", f"a{'b' * 22}={blob}"])
    assert raised.value.code == 2
    assert "a blob's name is 1 to 22 characters" in capsys.readouterr().err
    # a file that is not there
    with pytest.raises(SystemExit) as raised:
        main([*base, "--blob", "fw=/no/such/file"])
    assert raised.value.code == 2
    assert "/no/such/file" in capsys.readouterr().err
    # an empty file
    with pytest.raises(SystemExit) as raised:
        main([*base, "--blob", f"fw={empty}"])
    assert raised.value.code == 2
    assert "is empty" in capsys.readouterr().err
    # two blobs of one name
    with pytest.raises(SystemExit) as raised:
        main([*base, "--blob", f"fw={blob}", "--blob", f"fw={blob}"])
    assert raised.value.code == 2
    assert "two blobs of one name: fw" in capsys.readouterr().err
    # an ADT from outside: the node is built here
    adt_file = tmp_path / "adt"
    adt_file.write_bytes(build_adt(QEMU_VIRT))
    assert main([*base, "--adt", str(adt_file), "--blob", f"fw={blob}"]) == 1
    assert "--blob needs the ADT built here" in capsys.readouterr().err


def test_a_packed_payload_carries_the_panic_log_the_loader_enables() -> None:
    """Every payload the packer builds carries where XNU will write its panic log and
    where the driver will find the copy, as tools.adt.adt writes them (PANIC_LOG_NODE):
    the node PRAM, which XNU never looks up, a "reg" of zero, the size of 1 MiB, and
    the record of the copy at zero."""
    for board, base in (("pi5", 0x03000000), ("virt", 0x43000000)):
        image, _, _ = make_macho()
        packed, header = build_payload(
            image, board=board, phys_base=base, upper_bank=True, apfs_route=True
        )
        adt = packed[header.adt_offset : header.adt_offset + header.adt_size]
        assert read_prop(adt, "/pram", "reg") is None
        assert read_prop(adt, "/PRAM", "reg") == bytes(16)
        assert read_prop(adt, "/chosen", "embedded-panic-log-size") == u32(0x100000)
        assert read_prop(adt, "/chosen", "dtv-panic-log") == bytes(16)


def test_the_loader_tells_a_packed_payload(tmp_path: Path) -> None:
    """The loader's own code (bootloader/src/paniclog.c with its walker) on the ADT a
    real payload carries: the tree can be told, the kernel is told where to write, the
    driver where the copy is. An older payload's tree, without the properties, is told
    nothing and stays as it is."""
    cc = compiler()
    program = tmp_path / "loader_paniclog_host"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{ROOT / 'bootloader' / 'include'}",
            str(ROOT / "tests" / "loader_paniclog_host.c"),
            str(ROOT / "bootloader" / "src" / "paniclog.c"),
            str(ROOT / "bootloader" / "src" / "fdt.c"),
            str(ROOT / "bootloader" / "src" / "adt.c"),
            "-o",
            str(program),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    image, _, _ = make_macho()
    packed, header = build_payload(
        image, board="pi5", phys_base=0x03000000, upper_bank=True, apfs_route=True
    )
    adt = packed[header.adt_offset : header.adt_offset + header.adt_size]
    tree = tmp_path / "payload.adt"

    def run(tree_bytes: bytes, *command: str) -> bytes:
        tree.write_bytes(tree_bytes)
        ran = subprocess.run([str(program), *command, str(tree)], capture_output=True, check=True)
        return ran.stdout

    def told(tree_bytes: bytes) -> tuple[str, bytes]:
        report, separator, left = run(tree_bytes, "record").partition(b"tree:\n")
        assert separator
        return report.decode(), left

    assert run(adt, "has") == b"has: 1\n"
    report, left = told(adt)
    assert report == "enable: 1\nnamed: 1\n"
    assert read_prop(left, "/pram", "reg") == struct.pack("<QQ", 0x7FE00000, 0x100000)
    assert read_prop(left, "/chosen", "dtv-panic-log") == struct.pack("<QQ", 0x7FF00000, 0x100000)
    assert read_prop(left, "/chosen", "embedded-panic-log-size") == u32(0x100000)
    assert read_prop(left, "/chosen", "reserved-ranges") == bytes(128)  # the loader's to fill
    # The tree of a payload packed before the panic log: nothing is told.
    older = adt.replace(b"dtv-panic-log\0", b"dtv-panic-loz\0")
    assert run(older, "has") == b"has: 0: the payload carries no /chosen/dtv-panic-log\n"
    report, left = told(older)
    assert report == "enable: 1\nnamed: 0\n"
    assert read_prop(left, "/pram", "reg") == struct.pack("<QQ", 0x7FE00000, 0x100000)
    assert read_prop(left, "/chosen", "dtv-panic-loz") == bytes(16)


def test_the_loader_walks_a_tree_with_a_blob(tmp_path: Path) -> None:
    """The bootloader's own walker (bootloader/src/adt.c, compiled unchanged) on the tree
    the packer built with a 700 KB blob: the blob is found whole and the properties around
    it are found and patched.  Nothing in the loader limits a property of that size."""
    cc = compiler()
    firmware = bytes(range(256)) * 2744 + b"\x00" * 7
    asked, header = build_payload(
        make_macho()[0],
        board="virt",
        blobs=[("cyw43455-fw", firmware), ("cyw43455-nvram", b"manfid=0x2d0\n")],
    )
    payload = tmp_path / "payload.bin"
    payload.write_bytes(asked)
    program = tmp_path / "loader_adt_blob"
    built = subprocess.run(
        [
            cc,
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{ROOT / 'bootloader' / 'include'}",
            str(ROOT / "tests" / "loader_adt_blob_host.c"),
            str(ROOT / "bootloader" / "src" / "adt.c"),
            "-o",
            str(program),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run(
        [str(program), str(header.adt_offset), str(header.adt_size), str(payload)],
        capture_output=True,
        check=False,
    )
    assert ran.returncode == 0, ran.stdout.decode(errors="replace") + ran.stderr.decode(
        errors="replace"
    )
    assert "ok: the loader's walker reads a 702471-byte property" in ran.stdout.decode()


def test_lz4_container_roundtrip_and_parse_payload() -> None:
    """DTVPLZ41 wraps DTVPLD01, round-trips via both lz4 HC and pure-Python fallback,
    and parse_payload() / info_text() decode it transparently."""
    image, _, _ = make_macho()
    # Pad kernel with compressible zeros plus incompressible random bytes across multiple blocks.
    raw_blob, raw_header = build_payload(
        image,
        board="virt",
        blobs=[("pad", b"\x00" * 65536 + bytes((i * 197 + 31) & 0xFF for i in range(4096)))],
    )

    for pure in (False, True):
        comp, cheader, blocks = pack_container(raw_blob, block_size=16384, pure_python=pure)
        assert cheader.magic == CONTAINER_MAGIC
        assert cheader.header_size == CONTAINER_HEADER_SIZE
        assert cheader.total_size == len(comp)
        assert cheader.raw_size == len(raw_blob)
        assert cheader.block_size == 16384
        assert cheader.nblocks == len(blocks)
        assert cheader.reserved == b"\0" * 24
        assert cheader.total_size < cheader.raw_size

        uheader, ublocks, unpacked = unpack_container(comp)
        assert uheader == cheader
        assert ublocks == blocks
        assert unpacked == raw_blob

        parsed_header, segments, adt, cmdline = parse_payload(comp)
        assert parsed_header == raw_header
        assert len(segments) == 1
        assert b"linux,dummy-virt" in adt
        assert cmdline == b"debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress"

        text = info_text(comp)
        assert "container:  DTVPLZ41" in text
        assert f"{cheader.total_size} bytes -> {cheader.raw_size} bytes" in text
        assert "%" in text
        assert "magic:      DTVPLD01 v1" in text
        assert "header:     0xfffffff007004000, in the lowest segment" in text


def test_lz4_container_stores_incompressible_blocks_verbatim() -> None:
    """A block that does not shrink is stored uncompressed (comp_size == raw_size)."""
    import random

    rng = random.Random(12345)
    image, _, _ = make_macho()
    raw_blob, _ = build_payload(image, board="virt", blobs=[("rnd", rng.randbytes(32768))])
    comp, _, blocks = pack_container(raw_blob, block_size=8192)
    assert any(b.comp_size == b.raw_size for b in blocks)
    _, _, unpacked = unpack_container(comp)
    assert unpacked == raw_blob
    assert "stored" in info_text(comp)


def test_lz4_container_rejects_truncated_wrong_crc_and_raw_size_over_limit() -> None:
    """A truncated container, a wrong CRC, and a raw_size over the limit are all refused."""
    image, _, _ = make_macho()
    raw_blob, _ = build_payload(image, board="virt")
    comp, cheader, _ = pack_container(raw_blob, block_size=4096)

    # Truncated header, truncated table, and truncated block data.
    with pytest.raises(ValueError, match="truncated"):
        parse_payload(comp[:32])
    with pytest.raises(ValueError, match="size mismatch"):
        parse_payload(comp[:-1])
    with pytest.raises(ValueError, match="size mismatch"):
        parse_payload(comp[: CONTAINER_HEADER_SIZE + 4])

    # Wrong CRC (flip 1 bit in header, table, and compressed data).
    for offset in (8, CONTAINER_HEADER_SIZE, len(comp) - 1):
        bad = bytearray(comp)
        bad[offset] ^= 0x01
        if offset == 8:
            # Flipping header_size triggers header_size check before CRC; flip reserved instead.
            bad[8] ^= 0x01
            bad[40] ^= 0x01
        with pytest.raises(ValueError, match="CRC"):
            parse_payload(bytes(bad))

    # raw_size over the default limit (with matching CRC so the size check itself fires).
    over_hdr = ContainerHeader(
        magic=CONTAINER_MAGIC,
        header_size=CONTAINER_HEADER_SIZE,
        nblocks=1,
        total_size=CONTAINER_HEADER_SIZE + 8 + 16,
        raw_size=CONTAINER_MAX_RAW_SIZE + 1,
        block_size=CONTAINER_MAX_RAW_SIZE + 1,
        crc32=0,
    )
    over = bytearray(over_hdr.pack() + struct.pack("<II", 16, 16) + b"\x00" * 16)
    struct.pack_into("<I", over, 36, compute_container_crc(bytes(over)))
    with pytest.raises(ValueError, match="exceeds limit"):
        parse_payload(bytes(over))

    # raw_size over an explicit caller cap (e.g. default 64 MiB bootloader cap).
    with pytest.raises(ValueError, match="exceeds limit"):
        parse_payload(comp, max_raw_size=cheader.raw_size - 1)
    assert PAYLOAD_CAP_DEFAULT == 0x04000000


def test_cli_pack_compress_and_compress_subcommand(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """CLI supports `pack --compress`, `compress IN OUT`, and `info` on both."""
    image, _, _ = make_macho()
    kernel = tmp_path / "kernel"
    kernel.write_bytes(image)
    plain = tmp_path / "plain.bin"
    packed_comp = tmp_path / "packed_comp.bin"
    recomp = tmp_path / "recomp.bin"

    assert main(["pack", "--kernel", str(kernel), "--out", str(plain), "--board", "virt"]) == 0
    assert (
        main(
            [
                "pack",
                "--kernel",
                str(kernel),
                "--out",
                str(packed_comp),
                "--board",
                "virt",
                "--compress",
            ]
        )
        == 0
    )
    assert main(["compress", str(plain), str(recomp)]) == 0

    plain_bytes = plain.read_bytes()
    packed_bytes = packed_comp.read_bytes()
    recomp_bytes = recomp.read_bytes()
    assert packed_bytes[:8] == CONTAINER_MAGIC
    assert recomp_bytes[:8] == CONTAINER_MAGIC
    assert unpack_container(packed_bytes)[2] == plain_bytes
    assert unpack_container(recomp_bytes)[2] == plain_bytes

    capsys.readouterr()
    assert main(["info", str(recomp)]) == 0
    info_out = capsys.readouterr().out
    assert "DTVPLZ41" in info_out
    assert "DTVPLD01" in info_out

    # Refuses compressing an already-compressed container.
    double = tmp_path / "double.bin"
    assert main(["compress", str(recomp), str(double)]) == 1
    assert "already a compressed" in capsys.readouterr().err
    assert not double.exists()
