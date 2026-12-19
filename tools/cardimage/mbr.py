"""The master boot record a card of this project carries, as ``bsd/dev/dtv_disk.c`` reads it.

The first sector ends with the bytes 0x55, 0xAA; four entries of sixteen bytes
begin at byte 446; in an entry, byte 4 is the type, bytes 8 to 11 the first
sector and bytes 12 to 15 the count of sectors, both little-endian of 32 bits.
An extended partition (0x05, 0x0F) is not written: the cards of this project
have primary entries only, and the driver does not follow a chain.

The cylinder/head/sector fields of an entry are the ones every tool since
fdisk writes and no loader reads: ``0xFE 0xFF 0xFF`` marks a slice that is
described by its LBA alone.
"""

from __future__ import annotations

import hashlib
import struct
from dataclasses import dataclass
from pathlib import Path

SECTOR_SIZE = 512
TABLE_OFFSET = 446
MAX_SLICES = 4
SIGNATURE = b"\x55\xaa"

# The types a card of this project uses, named as the driver names them.
TYPE_EMPTY = 0x00
TYPE_FAT32_LBA = 0x0C
TYPE_HFS = 0xAF

NAMES = {
    TYPE_EMPTY: "empty",
    TYPE_FAT32_LBA: "FAT32",
    TYPE_HFS: "HFS+",
}

# What fdisk has always written into the CHS fields: no geometry, use the LBA.
CHS_UNUSED = b"\xfe\xff\xff"


class MbrError(Exception):
    """The table cannot be built or read as asked."""


@dataclass(frozen=True)
class Slice:
    """One primary entry: its type, its first sector, its count of sectors."""

    type: int
    first_lba: int
    sectors: int
    bootable: bool = False

    @property
    def name(self) -> str:
        return NAMES.get(self.type, f"0x{self.type:02x}")

    @property
    def offset(self) -> int:
        return self.first_lba * SECTOR_SIZE

    @property
    def size(self) -> int:
        return self.sectors * SECTOR_SIZE

    @property
    def last_lba(self) -> int:
        return self.first_lba + self.sectors - 1


def table(slices: list[Slice]) -> bytes:
    """The 512-byte sector holding ``slices``, zero filled elsewhere.

    Refuses what a reader would misread: more than four slices, an empty one
    (the driver keeps a count of zero for "no entry"), one that starts before
    the table itself, a type no card of this project has, and two that overlap.
    """
    if len(slices) > MAX_SLICES:
        raise MbrError(f"{len(slices)} slices: a master boot record holds four")
    for index, entry in enumerate(slices):
        if entry.sectors <= 0:
            raise MbrError(f"slice {index + 1}: {entry.sectors} sectors")
        if entry.first_lba <= 0:
            raise MbrError(f"slice {index + 1}: starts at sector {entry.first_lba}")
        if entry.type == TYPE_EMPTY:
            raise MbrError(f"slice {index + 1}: an empty entry, in the middle of the table")
    ordered = sorted(slices, key=lambda entry: entry.first_lba)
    for left, right in zip(ordered, ordered[1:], strict=False):
        if left.last_lba >= right.first_lba:
            raise MbrError(f"slices at {left.first_lba} and {right.first_lba} overlap")

    sector = bytearray(SECTOR_SIZE)
    for index, entry in enumerate(ordered):
        at = TABLE_OFFSET + index * 16
        sector[at] = 0x80 if entry.bootable else 0x00
        sector[at + 1 : at + 4] = CHS_UNUSED
        sector[at + 4] = entry.type
        sector[at + 5 : at + 8] = CHS_UNUSED
        struct.pack_into("<II", sector, at + 8, entry.first_lba, entry.sectors)
    sector[510:512] = SIGNATURE
    return bytes(sector)


def parse(sector: bytes) -> list[Slice]:
    """The entries of a master boot record, in the order the driver reads them."""
    if len(sector) < SECTOR_SIZE:
        raise MbrError(f"{len(sector)} bytes: a sector is {SECTOR_SIZE}")
    if sector[510:512] != SIGNATURE:
        raise MbrError(f"no signature at byte 510: {sector[510:512].hex()}")
    found = []
    for index in range(MAX_SLICES):
        at = TABLE_OFFSET + index * 16
        type_ = sector[at + 4]
        first, count = struct.unpack_from("<II", sector, at + 8)
        if count:
            found.append(Slice(type_, first, count, bootable=sector[at] == 0x80))
    return found


def read_table(image: Path) -> list[Slice]:
    """The table of ``image``, read from its first sector."""
    with image.open("rb") as handle:
        sector = handle.read(SECTOR_SIZE)
    return parse(sector)


def plan(root_bytes: int, boot_bytes: int = 1 << 30, align: int = 2048) -> tuple[Slice, Slice]:
    """The two slices of a card: the boot volume, then the root, at ``align`` sectors.

    ``p1`` is the size the firmware wants (1 GiB unless told otherwise), the root
    takes the rest, and its size is what the caller gives: the image is as large
    as the root it carries, rounded up to a whole number of MiB.
    """
    if root_bytes <= 0:
        raise MbrError("a root of zero bytes")
    boot_sectors = boot_bytes // SECTOR_SIZE
    if boot_sectors % align:
        raise MbrError(f"a boot volume of {boot_sectors} sectors is not a multiple of {align}")
    first_root = align + boot_sectors
    root_sectors = -(-root_bytes // SECTOR_SIZE)
    root_sectors = -(-root_sectors // align) * align
    return (
        Slice(TYPE_FAT32_LBA, align, boot_sectors),
        Slice(TYPE_HFS, first_root, root_sectors),
    )


def digest(image: Path, entry: Slice, chunk: int = 32 * 1024 * 1024) -> str:
    """The SHA-256 of one slice, read out of the whole image."""
    state = hashlib.sha256()
    with image.open("rb") as handle:
        handle.seek(entry.offset)
        remaining = entry.size
        while remaining:
            block = handle.read(min(chunk, remaining))
            if not block:
                raise MbrError(f"{image}: ended {remaining} bytes into the slice")
            state.update(block)
            remaining -= len(block)
    return state.hexdigest()
