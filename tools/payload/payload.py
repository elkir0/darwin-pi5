"""DarwinTV payload format.

The bootloader loads ``payload.bin`` (from TFTP/FAT, usually at ``0x08000000``)
and validates it before copying anything. Layout, little-endian::

    header      128 bytes
    segments    nsegs * 40 bytes
    ADT         aligned 16
    cmdline     aligned 16, NUL-terminated
    segment data aligned 16

The segments are the kernel Mach-O's, then the RAM disk image when there is
one (``pack --ramdisk``): the bootloader copies it behind the kernel and the
ADT names that address as ``/chosen/memory-map/RAMDisk``, which XNU picks up
as ``/dev/md0`` (``IOFindBSDRoot``).

The base, ``virt_base``, is the address of the lowest segment: the bootloader
puts it at ``phys_base + 16 KiB``, and no segment may sit below it. In a kernel
without kexts that is the segment of the Mach-O header. A kernel with kexts
prelinked below its header (XnuPrelink, with a negative slide) has segments
below that one: the base is the lowest of them, and the header lands at
``phys_base + 16 KiB + (its vmaddr - virt_base)``.

The header's CRC32 covers the whole file with the CRC field zeroed. The
bootloader can compute it without allocating a second copy.
"""

from __future__ import annotations

import argparse
import struct
import sys
import time
import uuid
import zlib
from collections.abc import Sequence
from dataclasses import dataclass, replace
from datetime import UTC, datetime
from pathlib import Path

from tools.adt.adt import (
    BOARDS,
    BOOT_UTC_MAX,
    KERNEL_ARGS_PROP,
    asmb_sip,
    blob_names,
    blob_prop_name,
    bluetooth_uart,
    boot_utc,
    boot_uuid,
    boot_uuid_bytes,
    build_adt,
    has_boot_manifest_hash,
    has_brcm_pcie,
    has_machine_identifier,
    has_no_effaceable_storage,
    has_pcie_ecam,
    has_sleep_disabled,
    has_virtio_mmio,
    max_vnodes,
    owner_preboot_uuid,
    read_prop,
    reserved_ranges_text,
    root_matching,
    trust_cache_range,
)
from tools.payload.lz4 import (
    CONTAINER_MAX_RAW_SIZE,
    DEFAULT_BLOCK_SIZE,
    is_container,
    pack_container,
    unpack_container,
)

MAGIC = b"DTVPLD01"
# What ``pack --boot-uuid`` without a value asks for: a UUID made at packing.
NEW_BOOT_UUID = "new"
VERSION = 1
HEADER_SIZE = 128
SEGMENT_SIZE = 40
ALIGN = 16
HEADER_FORMAT = "<8sII9QII32s"
CRC_OFFSET = 92
PAGE_16K = 0x4000
# Where the bootloader puts the Mach-O header above the base it is given
# (bootloader/src/boot.c); the bytes of a segment at vmaddr V follow at
# phys_base + KERNEL_HEADER_OFFSET + (V - virt_base).
KERNEL_HEADER_OFFSET = PAGE_16K

# The room of boot_args.CommandLine, its NUL included: pexpert/pexpert/arm64/boot.h of
# xnu-12377.121.6, and bootloader/include/boot_args.h, which refuses a longer line on the board.
BOOT_LINE_LENGTH = 1024
# The loader maps the image with blocks of this size, whose index comes from the
# virtual address (bootloader/src/boot.c, L2_BLOCK_32M). The page below the image
# must sit at the same place in a block as its link address does, or the loader stops.
L2_BLOCK_32M = 0x2000000
# The boot-arg that makes the RAM disk of the ADT the root device.
RAMDISK_ROOT = "rd=md0"
# Default ceiling for header.mem_size: 16 GiB, so the bootloader's FDT cap
# selects the board's real RAM on 4 GB, 8 GB and 16 GB Raspberry Pi 5 boards
# (on a 4 GB board with phys_base=0x03000000 the FDT ends at 0x1_0000_0000,
# giving the exact same 0x0fd000000 window as before).
DEFAULT_MEM_SIZE = 0x400000000

LC_SEGMENT_64 = 0x19
LC_UNIXTHREAD = 0x5
LC_MAIN = 0x80000028
MH_MAGIC_64 = 0xFEEDFACF
# How the kernel begins: magic, CPU type arm64, CPU subtype 0, MH_EXECUTE. A prelinked
# kext begins with MH_KEXT_BUNDLE (11), which this does not match.
KERNEL_HEADER_PREFIX = struct.pack("<IIII", MH_MAGIC_64, 0x0100000C, 0, 2)


def align_up(value: int, alignment: int = ALIGN) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


@dataclass(frozen=True)
class Segment:
    """One Mach-O segment copied by the bootloader."""

    file_offset: int
    file_size: int
    vmaddr: int
    vmsize: int
    reserved: int = 0

    def pack(self) -> bytes:
        return struct.pack(
            "<5Q", self.file_offset, self.file_size, self.vmaddr, self.vmsize, self.reserved
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int) -> Segment:
        return cls(*struct.unpack_from("<5Q", data, offset))


@dataclass(frozen=True)
class PayloadHeader:
    magic: bytes
    version: int
    header_size: int
    total_size: int
    entry_va: int
    virt_base: int
    phys_base: int
    mem_size: int
    adt_offset: int
    adt_size: int
    cmdline_offset: int
    cmdline_size: int
    nsegs: int
    crc32: int = 0
    reserved: bytes = b"\0" * 32

    def pack(self) -> bytes:
        return struct.pack(
            HEADER_FORMAT,
            self.magic,
            self.version,
            self.header_size,
            self.total_size,
            self.entry_va,
            self.virt_base,
            self.phys_base,
            self.mem_size,
            self.adt_offset,
            self.adt_size,
            self.cmdline_offset,
            self.cmdline_size,
            self.nsegs,
            self.crc32,
            self.reserved,
        )

    @classmethod
    def unpack(cls, data: bytes) -> PayloadHeader:
        if len(data) < HEADER_SIZE:
            raise ValueError("payload header is truncated")
        fields = struct.unpack_from(HEADER_FORMAT, data, 0)
        return cls(*fields)


@dataclass(frozen=True)
class MachOSegment:
    """A segment in the source Mach-O file."""

    source_offset: int
    file_size: int
    vmaddr: int
    vmsize: int
    name: str = ""


@dataclass(frozen=True)
class MachO:
    entry: int
    segments: tuple[MachOSegment, ...]
    # The vmaddr of the segment that holds the Mach-O header, the first byte of the file.
    header_vmaddr: int


def compute_crc(data: bytes) -> int:
    """CRC32 of the whole payload with the header CRC field zeroed."""
    if len(data) < HEADER_SIZE:
        raise ValueError("payload is shorter than the header")
    raw = bytearray(data)
    raw[CRC_OFFSET : CRC_OFFSET + 4] = b"\0\0\0\0"
    return zlib.crc32(raw) & 0xFFFFFFFF


def parse_macho(data: bytes) -> MachO:
    """Extract loadable segments and the entry point from an arm64 Mach-O."""
    if len(data) < 32:
        raise ValueError("Mach-O header is truncated")
    magic, _cputype, _cpusubtype, _filetype, ncmds, sizeofcmds, _flags, _res = struct.unpack_from(
        "<IiiIIIII", data, 0
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"not a little-endian 64-bit Mach-O: 0x{magic:08x}")
    if 32 + sizeofcmds > len(data):
        raise ValueError("Mach-O load commands extend past the file")

    segments: list[MachOSegment] = []
    entry = 0
    text_vmaddr = 0
    header_vmaddr = 0
    offset = 32
    for _ in range(ncmds):
        if offset + 8 > len(data):
            raise ValueError("Mach-O load command is truncated")
        cmd, cmdsize = struct.unpack_from("<II", data, offset)
        if cmdsize < 8 or offset + cmdsize > len(data):
            raise ValueError(f"invalid load command size {cmdsize}")
        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError("LC_SEGMENT_64 is too small")
            name = data[offset + 8 : offset + 24].split(b"\0")[0].decode(errors="replace")
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", data, offset + 24)
            if name == "__TEXT":
                text_vmaddr = vmaddr
            if filesize:
                if fileoff + filesize > len(data):
                    raise ValueError(f"segment {name} extends past the file")
                segments.append(MachOSegment(fileoff, filesize, vmaddr, vmsize, name))
                # The header is the first byte of the file: it lies in the segment that has
                # bytes there, which is the lowest one only when no kext is prelinked below it.
                if fileoff == 0:
                    header_vmaddr = vmaddr
        elif cmd == LC_UNIXTHREAD:
            if cmdsize < 288:
                raise ValueError("LC_UNIXTHREAD is too small")
            entry = struct.unpack_from("<Q", data, offset + 272)[0]
        elif cmd == LC_MAIN:
            if cmdsize < 16:
                raise ValueError("LC_MAIN is too small")
            entryoff = struct.unpack_from("<Q", data, offset + 8)[0]
            entry = text_vmaddr + entryoff
        offset += cmdsize

    if not segments:
        raise ValueError("Mach-O has no loadable segments")
    if entry == 0:
        raise ValueError("Mach-O has no entry point (LC_UNIXTHREAD or LC_MAIN)")
    if not header_vmaddr:
        # No segment has its bytes at the first byte of the file: take the lowest one.
        header_vmaddr = min(seg.vmaddr for seg in segments)
    return MachO(entry=entry, segments=tuple(segments), header_vmaddr=header_vmaddr)


def build_payload(
    kernel: bytes,
    *,
    virt_base: int | None = None,
    phys_base: int = 0x03000000,
    mem_size: int = DEFAULT_MEM_SIZE,
    cmdline: str = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress",
    adt: bytes | None = None,
    ramdisk: tuple[int, int] | None = None,
    timebase: int | None = None,
    board: str | None = None,
    ramdisk_image: bytes | None = None,
    upper_bank: bool = False,
    no_effaceable_storage: bool = False,
    machine_identifier: bool = False,
    sleep_disabled: bool = False,
    kernel_args: str = "",
    max_vnodes: int | None = None,
    utc_time: int | None = None,
    boot_uuid: str | None = None,
    trust_cache: tuple[int, int] | None = None,
    trust_cache_image: bytes | None = None,
    root_volume_uuid: str | None = None,
    owner_preboot_uuid: str | None = None,
    apfs_route: bool = False,
    lp_sip0: int | None = None,
    lp_sip1: int | None = None,
    virtio_mmio: bool = False,
    pcie_ecam: bool = False,
    brcm_pcie: bool = False,
    bluetooth: bool = False,
    blobs: Sequence[tuple[str, bytes]] = (),
) -> tuple[bytes, PayloadHeader]:
    """Pack a kernel Mach-O, an ADT and a command line into payload.bin.

    ``virt_base`` is the address of the lowest segment: the bootloader places
    the bytes of a segment at vmaddr V at ``phys_base + 16 KiB + (V -
    virt_base)`` and reports ``virt_base - 16 KiB`` to XNU as
    ``boot_args.virtBase``. It defaults to the kernel's own value rather than
    to a constant, because XNU maps its image as ``VA = virtBase + (PA -
    physBase)``: a ``virt_base`` that is not the kernel's own would run the
    kernel shifted.

    The Mach-O header is the first byte of the file, so it is in the lowest
    segment of a kernel without kexts, and ``virt_base`` is its link address.
    A kernel with kexts prelinked below its header has segments below it: the
    base is the lowest of those, and the header lands at ``phys_base + 16 KiB +
    (its vmaddr - virt_base)``. The header's address cannot be the base then,
    since no segment may sit below the base.

    ``phys_base`` has to sit in its 32 MiB block as ``virt_base - 16 KiB`` sits
    in its own: the loader maps the image with 32 MiB blocks and stops on a
    base that does not ("kernel base is not aligned like its link address").
    A kernel whose lowest segment is not the one of its header needs a
    ``--phys-base`` chosen for it.

    ``board`` selects the ADT built here (the Raspberry Pi 5 by default);
    ``adt`` gives one built elsewhere instead.

    ``ramdisk_image`` is a RAM disk image. It becomes the last segment, behind
    the kernel, and the ADT names its address: this needs the ADT to be built
    here and ``rd=md0`` in ``cmdline``, the boot-arg under which XNU mounts it
    as root. ``ramdisk`` names an image placed by other means.

    ``upper_bank`` asks the ADT built here for ``/chosen/reserved-ranges``,
    empty: the bootloader then widens the kernel's window to the top of the
    highest ``/memory`` bank of the firmware's tree, capped by ``phys_base +
    mem_size``, and fills the property with the RAM it withholds there, which
    the kernel never releases (patches/0039). Without the property the window
    is the bank of ``phys_base``, as before.

    ``no_effaceable_storage`` asks the ADT built here for
    ``/defaults/no-effaceable-storage``, the property ios-sweet carries with a
    system keybag of ours on the root. Without it, the tree is as before.

    ``machine_identifier`` asks the ADT built here for ``/chosen/unique-chip-id`` and
    ``/chosen/chip-id`` of ours, the two properties the kernel derives IOPlatformUUID
    from. Without it, the tree is as before.

    ``sleep_disabled`` asks the ADT built here for ``/defaults/sleep-disabled``: XNU's
    ``IOPMrootDomain`` then refuses every system sleep, which on boards without an
    IOCPU object would panic. Without it, the tree is as before.

    ``max_vnodes``, when not ``None``, asks the ADT built here for
    ``/defaults/kern.maxvnodes``, that count of vnodes as 4 bytes little-endian: the
    cap XNU reads with ``PE_get_default("kern.maxvnodes", ...)`` when it sizes the
    vnode pool (bsd/dev/unix_startup.c). Without it the xsmall configuration caps the
    pool at CONFIG_VNODES=1024 and vnode jetsam kills daemons in a loop. Without it,
    the tree is as before.

    ``utc_time``, when not ``None``, asks the ADT built here for
    ``/chosen/dtv-boot-utc``, that count of seconds since the Unix epoch (UTC): the
    kernel never starts its calendar before it, these boards having no RTC. Without it,
    the tree is as before.

    ``boot_uuid``, when not ``None``, asks the ADT built here for
    ``/chosen/boot-uuid``, the identifier of the boot that the boot loader of a Mac
    writes and that XNU serves as ``sysctl kern.bootuuid``: without it the sysctl
    answers ENOENT, and AppSSODaemon of macOS 27, which asks it first thing, aborts.
    Without it, the tree is as before.

    ``virtio_mmio`` asks the ADT built here for ``/arm-io/virtio-mmio``, the transport bank of
    a ``tools.qemuboot`` disk; ``pcie_ecam`` for ``/arm-io/pcie``, the PCIe host with a generic
    ECAM that the xHCI controller of a ``--usb-disk`` hangs off. ``brcm_pcie`` for
    ``/arm-io/pcie2``, the BCM2712 root complex to RP1 of the Pi 5, without which DtvPCIe and
    DtvXHCI stay off on the board. All three need the ADT built here, which carries
    ``/arm-io``. Without them, the tree is as before.

    ``bluetooth`` asks the ADT built here for ``/arm-io/bluetooth``, the UART of the Bluetooth
    half of the Pi 5's CYW43455 named as Apple's trees name theirs, with ``transport-encoding``
    (3, a UART controller: what macOS's bluetoothd takes from a service named bluetooth before it
    looks at anything else) and ``transport-speed`` (the baud of the link, which BlueTool reads).
    The driver DtvBluetooth holds the same facts as constants (tests/test_bt.py keeps them
    equal); the firmware goes in as the blob ``cyw43455-bt`` (``--blob cyw43455-bt=BCM4345C0.hcd``,
    not ours to give) and the boot argument is ``dtvbt=1``. It needs the ADT built here. Without
    it, the tree is as before.

    ``blobs`` asks the ADT built here for ``/chosen/dtv,blob-<name>`` for each ``(name,
    bytes)``: a blob the payload carries for a driver (a Wi-Fi firmware, its NVRAM, a CLM),
    which the kernel gives it with ``dtv_platform_blob("name", ...)``. The bytes are the
    file's; the tree holds them, the loader copies the tree whole, and nothing else is
    placed: a 700 KB blob grows the ADT by as much, far under the payload's cap (64 MiB for
    the default loader, 128 MiB for the lab's) and under the 31 bits of a property's length.
    A name that is not 1 to 22 characters among letters, digits, ``.``, ``_`` and ``-`` or an
    empty blob raises ValueError, as does ``adt`` given from outside (the node is built
    here). Without them, the tree is as before.
    """
    macho = parse_macho(kernel)
    lowest_kernel = min(seg.vmaddr for seg in macho.segments)
    if virt_base is None:
        virt_base = lowest_kernel

    segments = list(macho.segments)
    trust_cache_segment: MachOSegment | None = None
    if trust_cache_image is not None:
        if not trust_cache_image:
            raise ValueError("the trust cache image is empty")
        if adt is not None:
            raise ValueError(
                "a trust cache image needs the ADT built here, which names its address"
            )
        if trust_cache is not None:
            raise ValueError("give the trust cache either as an image or by address, not both")
        # Place the static trust cache right below the lowest kernel segment so that
        # phystokv(paddr) < segLOWEST, which RELEASE XNU requires in arm_vm_prot_init()
        # (osfmk/arm64/arm_vm_init.c) and maps RNX as segEXTRADATA (never freed).
        tc_pages = align_up(len(trust_cache_image), PAGE_16K)
        tc_vmaddr = lowest_kernel - tc_pages
        if tc_vmaddr < KERNEL_HEADER_OFFSET:
            raise ValueError("trust cache does not fit below the lowest kernel segment")
        shift = max(0, virt_base - tc_vmaddr)
        if shift:
            if phys_base < shift:
                raise ValueError("phys_base is too low to place the trust cache below the kernel")
            virt_base -= shift
            phys_base -= shift
            mem_size += shift
        trust_cache_segment = MachOSegment(
            source_offset=0,
            file_size=tc_pages,
            vmaddr=tc_vmaddr,
            vmsize=tc_pages,
            name="__TRUSTCACHE",
        )
        segments.append(trust_cache_segment)
        tc_pa = phys_base + KERNEL_HEADER_OFFSET + (tc_vmaddr - virt_base)
        trust_cache = (tc_pa, len(trust_cache_image))

    ramdisk_segment: MachOSegment | None = None
    if ramdisk_image is not None:
        if not ramdisk_image:
            raise ValueError("the RAM disk image is empty")
        if adt is not None:
            raise ValueError("a RAM disk image needs the ADT built here, which names its address")
        if ramdisk is not None:
            raise ValueError("give the RAM disk either as an image or by address, not both")
        if RAMDISK_ROOT not in cmdline.split():
            raise ValueError(
                f"a RAM disk image is the root device under {RAMDISK_ROOT}, "
                "which the command line does not carry"
            )
        vmaddr = align_up(max(seg.vmaddr + seg.vmsize for seg in macho.segments), PAGE_16K)
        size = align_up(len(ramdisk_image), PAGE_16K)
        ramdisk_segment = MachOSegment(source_offset=0, file_size=size, vmaddr=vmaddr, vmsize=size)
        segments.append(ramdisk_segment)
        # Where the bootloader will have copied the image when the kernel runs.
        ramdisk = (phys_base + KERNEL_HEADER_OFFSET + (vmaddr - virt_base), size)

    if upper_bank and adt is not None:
        raise ValueError(
            "--upper-bank needs the ADT built here, which carries /chosen/reserved-ranges"
        )
    if no_effaceable_storage and adt is not None:
        raise ValueError(
            "--no-effaceable-storage needs the ADT built here, which carries /defaults"
        )
    if machine_identifier and adt is not None:
        raise ValueError(
            "--machine-identifier needs the ADT built here, which carries /chosen/unique-chip-id "
            "and /chosen/chip-id"
        )
    if kernel_args and adt is not None:
        raise ValueError("--kernel-args needs the ADT built here, which carries dtv-kernel-args")
    if sleep_disabled and adt is not None:
        raise ValueError("--sleep-disabled needs the ADT built here, which carries /defaults")
    if max_vnodes is not None and adt is not None:
        raise ValueError("--max-vnodes needs the ADT built here, which carries /defaults")
    if utc_time is not None and adt is not None:
        raise ValueError("--utc-time needs the ADT built here, which carries /chosen")
    if boot_uuid is not None and adt is not None:
        raise ValueError("--boot-uuid needs the ADT built here, which carries /chosen")
    if trust_cache is not None and adt is not None:
        raise ValueError("--trust-cache needs the ADT built here, which carries /chosen/memory-map")
    if root_volume_uuid is not None and adt is not None:
        raise ValueError("--root-volume-uuid needs the ADT built here, which carries /chosen")
    if owner_preboot_uuid is not None and adt is not None:
        raise ValueError("--preboot-volume-uuid needs the ADT built here, which carries /chosen")
    if apfs_route and adt is not None:
        raise ValueError("--apfs-route needs the ADT built here, which carries /chosen")
    if (lp_sip0 is not None or lp_sip1 is not None) and adt is not None:
        raise ValueError("--lp-sip0/--lp-sip1 need the ADT built here, which carries /chosen/asmb")
    if virtio_mmio and adt is not None:
        raise ValueError("--virtio-mmio needs the ADT built here, which carries /arm-io")
    if pcie_ecam and adt is not None:
        raise ValueError("--pcie-ecam needs the ADT built here, which carries /arm-io")
    if brcm_pcie and adt is not None:
        raise ValueError("--pcie-brcm needs the ADT built here, which carries /arm-io")
    if bluetooth and adt is not None:
        raise ValueError("--bluetooth needs the ADT built here, which carries /arm-io")
    if blobs and adt is not None:
        raise ValueError("--blob needs the ADT built here, which carries /chosen")

    if adt is None:
        adt = build_adt(
            BOARDS[board or "pi5"],
            dram_base=phys_base,
            dram_size=mem_size,
            cmdline=cmdline,
            timebase=timebase,
            ramdisk=ramdisk,
            reserved_ranges=upper_bank,
            no_effaceable_storage=no_effaceable_storage,
            machine_identifier=machine_identifier,
            sleep_disabled=sleep_disabled,
            kernel_args=kernel_args,
            max_vnodes=max_vnodes,
            utc_time=utc_time,
            boot_uuid=boot_uuid,
            trust_cache=trust_cache,
            root_volume_uuid=root_volume_uuid,
            owner_preboot_uuid=owner_preboot_uuid,
            apfs_route=apfs_route,
            lp_sip0=lp_sip0,
            lp_sip1=lp_sip1,
            virtio_mmio=virtio_mmio,
            pcie_ecam=pcie_ecam,
            brcm_pcie=brcm_pcie,
            bluetooth=bluetooth,
            blobs=blobs,
        )
    cmdline_bytes = cmdline.encode() + b"\0"
    if len(cmdline_bytes) > BOOT_LINE_LENGTH:
        raise ValueError(
            f"the command line is {len(cmdline_bytes)} bytes with its NUL: "
            f"the kernel's boot_args has room for {BOOT_LINE_LENGTH}"
        )

    if virt_base < KERNEL_HEADER_OFFSET:
        raise ValueError("virt_base is below the page the loader keeps under the image")
    lowest = min(seg.vmaddr for seg in segments)
    for seg in segments:
        if seg.vmaddr < virt_base:
            raise ValueError(
                f"segment 0x{seg.vmaddr:x} is below virt_base 0x{virt_base:x}: the base is the "
                f"address of the lowest segment, 0x{lowest:x} here; the Mach-O header is at "
                f"0x{macho.header_vmaddr:x}"
            )
        if seg.vmaddr - virt_base + seg.vmsize > mem_size:
            raise ValueError("segment does not fit in the kernel memory window")
    if macho.entry < virt_base:
        raise ValueError("entry point is below virt_base")
    # The rule the loader applies before it writes anything (bootloader/src/boot.c,
    # boot_handoff: "kernel base is not aligned like its link address").
    if (phys_base ^ (virt_base - KERNEL_HEADER_OFFSET)) & (L2_BLOCK_32M - 1):
        raise ValueError(
            f"phys_base 0x{phys_base:x} does not sit in its 32 MiB block as the image's link "
            f"address 0x{virt_base - KERNEL_HEADER_OFFSET:x} does in its own: the loader would "
            'stop with "kernel base is not aligned like its link address"'
        )

    nsegs = len(segments)
    table_end = HEADER_SIZE + nsegs * SEGMENT_SIZE
    adt_offset = align_up(table_end)
    adt_size = len(adt)
    cmdline_offset = align_up(adt_offset + adt_size)
    cmdline_size = len(cmdline_bytes)
    data_offset = align_up(cmdline_offset + cmdline_size)

    out = bytearray(data_offset)
    out[adt_offset : adt_offset + adt_size] = adt
    out[cmdline_offset : cmdline_offset + cmdline_size] = cmdline_bytes

    built: list[Segment] = []
    for seg in segments:
        out += b"\0" * (-len(out) & (ALIGN - 1))
        file_offset = len(out)
        if seg is trust_cache_segment:
            assert trust_cache_image is not None
            out += trust_cache_image.ljust(seg.file_size, b"\0")
        elif seg is ramdisk_segment:
            assert ramdisk_image is not None
            out += ramdisk_image.ljust(seg.file_size, b"\0")
        else:
            out += kernel[seg.source_offset : seg.source_offset + seg.file_size]
        built.append(
            Segment(
                file_offset=file_offset,
                file_size=seg.file_size,
                vmaddr=seg.vmaddr,
                vmsize=seg.vmsize,
            )
        )

    header = PayloadHeader(
        magic=MAGIC,
        version=VERSION,
        header_size=HEADER_SIZE,
        total_size=len(out),
        entry_va=macho.entry,
        virt_base=virt_base,
        phys_base=phys_base,
        mem_size=mem_size,
        adt_offset=adt_offset,
        adt_size=adt_size,
        cmdline_offset=cmdline_offset,
        cmdline_size=cmdline_size,
        nsegs=nsegs,
        crc32=0,
    )
    out[0:HEADER_SIZE] = header.pack()
    for index, seg in enumerate(built):
        struct.pack_into(
            "<5Q",
            out,
            HEADER_SIZE + index * SEGMENT_SIZE,
            seg.file_offset,
            seg.file_size,
            seg.vmaddr,
            seg.vmsize,
            seg.reserved,
        )
    header = replace(header, crc32=compute_crc(bytes(out)))
    out[0:HEADER_SIZE] = header.pack()
    return bytes(out), header


def parse_payload(
    data: bytes, *, max_raw_size: int = CONTAINER_MAX_RAW_SIZE
) -> tuple[PayloadHeader, tuple[Segment, ...], bytes, bytes]:
    """Validate and decode a payload (raw DTVPLD01 or DTVPLZ41 container).

    Raises ValueError on any inconsistency.
    """
    if is_container(data):
        _, _, data = unpack_container(data, max_raw_size=max_raw_size)
    header = PayloadHeader.unpack(data)
    if header.magic != MAGIC:
        raise ValueError(f"bad payload magic: {header.magic!r}")
    if header.version != VERSION:
        raise ValueError(f"unsupported payload version {header.version}")
    if header.header_size < HEADER_SIZE:
        raise ValueError("payload header size is too small")
    if header.total_size != len(data):
        raise ValueError(f"payload size mismatch: header {header.total_size}, file {len(data)}")
    if header.nsegs == 0 or header.nsegs > 64:
        raise ValueError(f"invalid segment count {header.nsegs}")
    table_end = header.header_size + header.nsegs * SEGMENT_SIZE
    if table_end > header.total_size:
        raise ValueError("segment table extends past the payload")
    if header.adt_offset + header.adt_size > header.total_size:
        raise ValueError("ADT extends past the payload")
    if header.cmdline_offset + header.cmdline_size > header.total_size:
        raise ValueError("command line extends past the payload")
    if compute_crc(data) != header.crc32:
        raise ValueError("payload CRC mismatch")

    segments = tuple(
        Segment.unpack_from(data, header.header_size + i * SEGMENT_SIZE)
        for i in range(header.nsegs)
    )
    for seg in segments:
        if seg.file_offset + seg.file_size > header.total_size:
            raise ValueError("segment data extends past the payload")
        if seg.vmaddr < header.virt_base:
            raise ValueError("segment is below virt_base")
        if seg.vmaddr - header.virt_base + seg.vmsize > header.mem_size:
            raise ValueError("segment does not fit in the kernel window")
    if header.entry_va < header.virt_base:
        raise ValueError("entry point is below virt_base")

    adt = data[header.adt_offset : header.adt_offset + header.adt_size]
    cmdline = data[header.cmdline_offset : header.cmdline_offset + header.cmdline_size].rstrip(
        b"\0"
    )
    return header, segments, adt, cmdline


def macho_header_vmaddr(data: bytes, segments: tuple[Segment, ...]) -> int | None:
    """The vmaddr of the segment whose bytes begin with the kernel's Mach-O header, if one does."""
    end = len(KERNEL_HEADER_PREFIX)
    for seg in segments:
        if data[seg.file_offset : seg.file_offset + end] == KERNEL_HEADER_PREFIX:
            return seg.vmaddr
    return None


def utc_text(seconds: int) -> str:
    """``seconds`` since the Unix epoch as an ISO-8601 time in UTC
    (``2025-12-13T04:26:40Z``), or a note when the calendar of Python cannot say it."""
    try:
        return datetime.fromtimestamp(seconds, UTC).strftime("%Y-%m-%dT%H:%M:%SZ")
    except (OverflowError, OSError, ValueError):
        return "past the year 9999"


def utc_time_arg(value: str) -> int:
    """The value of ``pack --utc-time``: a decimal count of seconds since the Unix
    epoch, or ``now``, the host's time at packing (``int(time.time())``)."""
    if value == "now":
        return int(time.time())
    if not (value.isascii() and value.isdigit()):
        raise argparse.ArgumentTypeError(
            f"{value!r} is neither a decimal count of seconds since the epoch nor 'now'"
        )
    seconds = int(value)
    if seconds > BOOT_UTC_MAX:
        raise argparse.ArgumentTypeError(f"{value} seconds do not fit in 64 bits")
    return seconds


def blob_arg(value: str) -> tuple[str, bytes]:
    """The value of ``pack --blob``: ``NAME=FILE``, a driver's blob the payload carries as
    ``/chosen/dtv,blob-<name>``. The name is 1 to 22 characters among letters, digits, ``.``,
    ``_`` and ``-``; the file is read here, at packing, and must not be empty."""
    name, separator, path = value.partition("=")
    if not separator or not name or not path:
        raise argparse.ArgumentTypeError(
            "--blob takes NAME=FILE: the name a driver asks dtv_platform_blob for, and the file"
        )
    try:
        blob_prop_name(name)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"--blob {value!r}: {error}") from None
    try:
        data = Path(path).read_bytes()
    except OSError as error:
        raise argparse.ArgumentTypeError(f"--blob {value!r}: {error}") from None
    if not data:
        raise argparse.ArgumentTypeError(f"--blob {value!r}: {path} is empty")
    return name, data


def boot_uuid_arg(value: str) -> str:
    """The value of ``pack --boot-uuid``: a UUID, or ``new``, one made here, a new one at
    each packing as the boot loader of a Mac makes one at each boot."""
    if value == NEW_BOOT_UUID:
        value = str(uuid.uuid4())
    try:
        boot_uuid_bytes(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"{error}") from None
    return value


def uuid_arg(value: str) -> str:
    """Validate an explicit UUID argument (as XNU's ``uuid_parse()`` reads it)."""
    try:
        boot_uuid_bytes(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"{error}") from None
    return value


def max_vnodes_arg(value: str) -> int:
    """The value of ``pack --max-vnodes``: a positive count of vnodes that fits in the
    32 bits of ``/defaults/kern.maxvnodes``, an int as ``PE_get_default`` reads it."""
    try:
        count = int(value, 10)
    except ValueError:
        raise argparse.ArgumentTypeError(f"{value!r} is not an integer") from None
    if not 0 < count < (1 << 32):
        raise argparse.ArgumentTypeError(
            f"{value!r} is not a positive count of vnodes that fits in 32 bits"
        )
    return count


def info_text(data: bytes) -> str:
    lines: list[str] = []
    raw = data
    if is_container(data):
        cheader, blocks, raw = unpack_container(data)
        ratio = 100.0 * cheader.total_size / cheader.raw_size
        stored = sum(1 for b in blocks if b.comp_size == b.raw_size)
        extra = f", {stored} stored" if stored else ""
        lines.extend(
            [
                f"container:  {cheader.magic.decode(errors='replace')} (LZ4)",
                f"compressed: {cheader.total_size} bytes -> {cheader.raw_size} bytes "
                f"({ratio:.1f}%, {cheader.nblocks} blocks of {cheader.block_size} bytes{extra})",
            ]
        )
    header, segments, adt, cmdline = parse_payload(raw)
    lines.extend(
        [
            f"magic:      {header.magic.decode(errors='replace')} v{header.version}",
            f"size:       {header.total_size} bytes",
            f"entry:      0x{header.entry_va:016x}",
            f"virt_base:  0x{header.virt_base:016x}",
            f"phys_base:  0x{header.phys_base:016x}",
            f"mem_size:   0x{header.mem_size:016x}",
            f"adt:        offset 0x{header.adt_offset:x}, {header.adt_size} bytes",
            f"cmdline:    {cmdline.decode(errors='replace')!r}",
            f"segments:   {header.nsegs}",
        ]
    )
    lines.append(reserved_ranges_text(adt))
    if has_no_effaceable_storage(adt):
        lines.append("defaults:   no-effaceable-storage (ios-sweet: a plain system keybag)")
    kernel_args = read_prop(adt, "/chosen", KERNEL_ARGS_PROP)
    if kernel_args is not None:
        text = kernel_args.rstrip(b"\0").decode("ascii", "replace")
        lines.append(f"kernel:     {text}")
    if has_sleep_disabled(adt):
        lines.append("defaults:   sleep disabled (no IOCPU on this board)")
    vnodes = max_vnodes(adt)
    if vnodes is not None:
        lines.append(f"defaults:   kern.maxvnodes {vnodes} (the vnode jetsam cap)")
    if has_machine_identifier(adt):
        lines.append("chosen:     machine identifier of ours (IOPlatformUUID)")
    seconds = boot_utc(adt)
    if seconds is not None:
        lines.append(f"chosen:     boot UTC time {seconds} ({utc_text(seconds)})")
    uuid_text = boot_uuid(adt)
    if uuid_text is not None:
        lines.append(f"chosen:     boot UUID {uuid_text} (kern.bootuuid)")
    for name in blob_names(adt):
        value = read_prop(adt, "/chosen", blob_prop_name(name))
        size = len(value) if value is not None else 0
        lines.append(f"chosen:     dtv,blob-{name} ({size} bytes)")
    rm = root_matching(adt)
    if rm is not None:
        lines.append(f"chosen:     root-matching {rm}")
    preboot = owner_preboot_uuid(adt)
    if preboot is not None:
        lines.append(f"chosen:     owner preboot UUID {preboot}")
    if has_boot_manifest_hash(adt):
        lines.append("chosen:     boot-manifest-hash (48 bytes, sha2-384)")
    sip = asmb_sip(adt)
    if sip is not None:
        sip0, sip1 = sip
        lines.append(f"chosen:     asmb lp-sip0={sip0} lp-sip1={sip1}")
    tc = trust_cache_range(adt)
    if tc is not None:
        tc_base, tc_size = tc
        lines.append(f"trustcache: 0x{tc_base:016x}+0x{tc_size:x} ({tc_size} bytes)")
    if has_virtio_mmio(adt):
        lines.append("arm-io:     virtio-mmio bank at 0x0a000000+0x4000 (32 slots, SPI 16+)")
    if has_pcie_ecam(adt):
        lines.append("arm-io:     PCIe host pci-host-ecam-generic, ECAM and mem32 windows")
    if has_brcm_pcie(adt):
        lines.append("arm-io:     BCM2712 PCIe2 root complex to RP1 (brcm,bcm2712-pcie) with mip0")
    bt_uart = bluetooth_uart(adt)
    if bt_uart is not None:
        lines.append(
            f"arm-io:     bluetooth: the CYW43455's UART at "
            f"0x{bt_uart.reg[0]:x}+0x{bt_uart.reg[1]:x}, SPI {bt_uart.spi}, "
            f"{bt_uart.clock_hz} Hz, BT_ON gpio{bt_uart.bt_on}, "
            f"transport UART at {bt_uart.speed} baud"
        )
    header_va = macho_header_vmaddr(raw, segments)
    if header_va is not None:
        below = sum(seg.vmaddr < header_va for seg in segments)
        if below:
            plural = "s" if below != 1 else ""
            place = f"{below} segment{plural} below it"
        else:
            place = "in the lowest segment"
        lines.append(f"header:     0x{header_va:016x}, {place}")
    for i, seg in enumerate(segments):
        lines.append(
            f"  [{i}] file 0x{seg.file_offset:08x}+0x{seg.file_size:x} "
            f"va 0x{seg.vmaddr:016x}+0x{seg.vmsize:x}"
        )
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="DarwinTV payload packer")
    sub = parser.add_subparsers(dest="command", required=True)

    pack = sub.add_parser("pack", help="pack a kernel Mach-O")
    pack.add_argument("--kernel", type=Path, required=True)
    pack.add_argument("--out", type=Path, required=True)
    source = pack.add_mutually_exclusive_group()
    source.add_argument(
        "--adt",
        type=Path,
        help="ADT built elsewhere (default: built here for --board)",
    )
    source.add_argument(
        "--ramdisk",
        type=Path,
        help="RAM disk image, loaded behind the kernel and named in the ADT as the root "
        f"device of a command line that carries {RAMDISK_ROOT}",
    )
    pack.add_argument(
        "--board", choices=sorted(BOARDS), help="machine the ADT describes (default: pi5)"
    )
    pack.add_argument("--cmdline", default="debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress")
    pack.add_argument(
        "--virt-base",
        type=lambda x: int(x, 0),
        help=(
            "address of the lowest segment, the one the loader puts at phys_base + 16 KiB "
            "(default: the kernel's own; the Mach-O header's when no segment lies below it)"
        ),
    )
    pack.add_argument(
        "--phys-base",
        type=lambda x: int(x, 0),
        default=0x03000000,
        help="page below the kernel image; must sit in a 32 MiB block like the link base",
    )
    pack.add_argument(
        "--mem-size",
        type=lambda x: int(x, 0),
        default=DEFAULT_MEM_SIZE,
        help="upper bound on kernel RAM window in bytes (default: 16 GiB, capped by firmware FDT)",
    )
    pack.add_argument("--ramdisk-base", type=lambda x: int(x, 0))
    pack.add_argument("--ramdisk-size", type=lambda x: int(x, 0))
    pack.add_argument(
        "--timebase",
        type=lambda x: int(x, 0),
        help="timer frequency of the ADT (default: the board's)",
    )
    pack.add_argument(
        "--upper-bank",
        action="store_true",
        help=(
            "carry /chosen/reserved-ranges in the ADT, empty: the bootloader widens the "
            "kernel's window to the top of the highest /memory bank, capped by --mem-size"
        ),
    )
    pack.add_argument(
        "--no-effaceable-storage",
        action="store_true",
        help=(
            "carry /defaults/no-effaceable-storage in the ADT, as ios-sweet does with a system "
            "keybag of ours on the root"
        ),
    )
    pack.add_argument(
        "--machine-identifier",
        action="store_true",
        help=(
            "carry /chosen/unique-chip-id and chip-id of ours in the ADT: the kernel derives "
            "IOPlatformUUID from them"
        ),
    )
    pack.add_argument(
        "--kernel-args",
        default="",
        metavar="LINE",
        help="carry a second line of boot arguments, /chosen/dtv-kernel-args, for the arguments "
        "only the kernel and its kexts read (tools.bootline render --split makes the two)",
    )
    pack.add_argument(
        "--sleep-disabled",
        action="store_true",
        help=(
            "carry /defaults/sleep-disabled in the ADT: XNU refuses system sleep, which "
            "panics on boards without IOCPU"
        ),
    )
    pack.add_argument(
        "--max-vnodes",
        type=max_vnodes_arg,
        metavar="N",
        help=(
            "carry /defaults/kern.maxvnodes = N in the ADT: the cap on the number of vnodes "
            'XNU reads with PE_get_default("kern.maxvnodes", ...) when it sizes the vnode '
            "pool (bsd/dev/unix_startup.c); without it the xsmall build caps the pool at "
            "CONFIG_VNODES=1024 and vnode jetsam kills daemons in a loop"
        ),
    )
    pack.add_argument(
        "--utc-time",
        type=utc_time_arg,
        metavar="SECONDS|now",
        help=(
            "carry /chosen/dtv-boot-utc in the ADT: a decimal count of seconds since the Unix "
            "epoch (UTC), or 'now', the host's time at packing; the kernel's calendar, with "
            "no RTC on these boards, never starts before it"
        ),
    )
    pack.add_argument(
        "--boot-uuid",
        type=boot_uuid_arg,
        nargs="?",
        const=NEW_BOOT_UUID,
        metavar="UUID|new",
        help=(
            "carry /chosen/boot-uuid in the ADT, the identifier of the boot the boot loader "
            "of a Mac writes: a UUID, or 'new' (the default without a value), made at packing; "
            "XNU serves it as sysctl kern.bootuuid and answers ENOENT without it"
        ),
    )
    pack.add_argument(
        "--blob",
        type=blob_arg,
        action="append",
        default=[],
        metavar="NAME=FILE",
        help=(
            "carry FILE in the ADT as /chosen/dtv,blob-NAME, a blob the payload carries for a "
            "driver (cyw43455-fw=..., cyw43455-nvram=..., cyw43455-clm=...), which the kernel "
            "gives it with dtv_platform_blob; repeatable; the name is 1 to 22 characters among "
            "letters, digits, '.', '_' and '-'"
        ),
    )
    pack.add_argument(
        "--trust-cache",
        type=Path,
        metavar="FILE",
        help=(
            "static trust cache container (tools.trustcache build), loaded right below the "
            "kernel and announced in /chosen/memory-map/TrustCache"
        ),
    )
    pack.add_argument("--trust-cache-base", type=lambda x: int(x, 0))
    pack.add_argument("--trust-cache-size", type=lambda x: int(x, 0))
    pack.add_argument(
        "--root-volume-uuid",
        type=uuid_arg,
        metavar="UUID",
        help="carry /chosen/root-matching IOMedia UUID match in the ADT",
    )
    pack.add_argument(
        "--preboot-volume-uuid",
        "--owner-preboot-uuid",
        dest="owner_preboot_uuid",
        type=uuid_arg,
        metavar="UUID",
        help="carry /chosen/owner-preboot-uuid in the ADT",
    )
    pack.add_argument(
        "--apfs-route",
        action="store_true",
        help=(
            "set /chosen/crypto-hash-method=sha2-384 and /chosen/boot-manifest-hash (48 zero bytes)"
        ),
    )
    pack.add_argument(
        "--lp-sip0",
        type=lambda x: int(x, 0),
        help="carry /chosen/asmb/lp-sip0 (u64) in the ADT",
    )
    pack.add_argument(
        "--lp-sip1",
        type=lambda x: int(x, 0),
        help="carry /chosen/asmb/lp-sip1 (u32) in the ADT",
    )
    pack.add_argument(
        "--virtio-mmio",
        action="store_true",
        help="widen QEMU /arm-io and add /arm-io/virtio-mmio bank node",
    )
    pack.add_argument(
        "--pcie-ecam",
        action="store_true",
        help="add /arm-io/pcie, the QEMU PCIe host with a generic ECAM (--usb-disk)",
    )
    pack.add_argument(
        "--pcie-brcm",
        action="store_true",
        help="add /arm-io/pcie2, the BCM2712 PCIe2 root complex to RP1 (the Pi 5's DtvPCIe)",
    )
    pack.add_argument(
        "--compress",
        action="store_true",
        help="wrap the packed payload in a DTVPLZ41 LZ4 container",
    )
    pack.add_argument(
        "--bluetooth",
        action="store_true",
        help="add /arm-io/bluetooth, the UART of the CYW43455's Bluetooth half, named and "
        "described as macOS's bluetoothd and BlueTool look it up (the Pi 5's DtvBluetooth, "
        "with dtvbt=1 and the blob cyw43455-bt)",
    )

    info = sub.add_parser("info", help="validate and print a payload")
    info.add_argument("payload", type=Path)

    compress = sub.add_parser(
        "compress",
        help="compress a DTVPLD01 payload into a DTVPLZ41 container",
    )
    compress.add_argument("input", type=Path, metavar="IN")
    compress.add_argument("output", type=Path, metavar="OUT")
    compress.add_argument(
        "--block-size",
        type=lambda x: int(x, 0),
        default=DEFAULT_BLOCK_SIZE,
        help="uncompressed block size in bytes (default: 1 MiB)",
    )

    args = parser.parse_args(argv)

    if args.command == "info":
        print(info_text(args.payload.read_bytes()))
        return 0

    if args.command == "compress":
        raw = args.input.read_bytes()
        if is_container(raw):
            print("error: input is already a compressed DTVPLZ41 container", file=sys.stderr)
            return 1
        try:
            parse_payload(raw)
            packed, cheader, _ = pack_container(raw, block_size=args.block_size)
        except ValueError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 1
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(packed)
        ratio = 100.0 * cheader.total_size / cheader.raw_size
        print(
            f"wrote {args.output} ({cheader.total_size} bytes compressed from "
            f"{cheader.raw_size} bytes, {ratio:.1f}%, {cheader.nblocks} blocks)"
        )
        return 0

    ramdisk = None
    if args.ramdisk_base is not None or args.ramdisk_size is not None:
        if args.ramdisk_base is None or args.ramdisk_size is None:
            parser.error("--ramdisk-base and --ramdisk-size must be given together")
        ramdisk = (args.ramdisk_base, args.ramdisk_size)
    if args.ramdisk is not None and ramdisk is not None:
        parser.error("--ramdisk places the image itself; give no --ramdisk-base or --ramdisk-size")

    trust_cache = None
    if args.trust_cache_base is not None or args.trust_cache_size is not None:
        if args.trust_cache_base is None or args.trust_cache_size is None:
            parser.error("--trust-cache-base and --trust-cache-size must be given together")
        trust_cache = (args.trust_cache_base, args.trust_cache_size)
    if args.trust_cache is not None and trust_cache is not None:
        parser.error(
            "--trust-cache places the image itself; "
            "give no --trust-cache-base or --trust-cache-size"
        )

    blob_names_given = [name for name, _ in args.blob]
    repeated = sorted({name for name in blob_names_given if blob_names_given.count(name) > 1})
    if repeated:
        parser.error("--blob: two blobs of one name: " + ", ".join(repeated))
    try:
        blob, header = build_payload(
            args.kernel.read_bytes(),
            virt_base=args.virt_base,
            phys_base=args.phys_base,
            mem_size=args.mem_size,
            cmdline=args.cmdline,
            adt=args.adt.read_bytes() if args.adt else None,
            ramdisk=ramdisk,
            timebase=args.timebase,
            board=args.board,
            ramdisk_image=args.ramdisk.read_bytes() if args.ramdisk else None,
            upper_bank=args.upper_bank,
            no_effaceable_storage=args.no_effaceable_storage,
            machine_identifier=args.machine_identifier,
            sleep_disabled=args.sleep_disabled,
            kernel_args=args.kernel_args,
            max_vnodes=args.max_vnodes,
            utc_time=args.utc_time,
            boot_uuid=args.boot_uuid,
            trust_cache=trust_cache,
            trust_cache_image=args.trust_cache.read_bytes() if args.trust_cache else None,
            root_volume_uuid=args.root_volume_uuid,
            owner_preboot_uuid=args.owner_preboot_uuid,
            apfs_route=args.apfs_route,
            lp_sip0=args.lp_sip0,
            lp_sip1=args.lp_sip1,
            virtio_mmio=args.virtio_mmio,
            pcie_ecam=args.pcie_ecam,
            brcm_pcie=args.pcie_brcm,
            bluetooth=args.bluetooth,
            blobs=tuple(args.blob),
        )
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    args.out.parent.mkdir(parents=True, exist_ok=True)
    if args.compress:
        packed, cheader, _ = pack_container(blob)
        args.out.write_bytes(packed)
        ratio = 100.0 * cheader.total_size / cheader.raw_size
        print(
            f"wrote {args.out} ({cheader.total_size} bytes compressed from "
            f"{cheader.raw_size} bytes, {ratio:.1f}%, {header.nsegs} segments)"
        )
    else:
        args.out.write_bytes(blob)
        print(f"wrote {args.out} ({header.total_size} bytes, {header.nsegs} segments)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
