"""Write and read the partition table (GPT) of the disk, as a file of 512-byte sectors.

``tools.rootimage.gptdisk`` makes the lab's disk of two partitions, copying them in. Here the table
is written apart, for a disk of any size: the same image is laid on a larger drive with the second
copy of the table at the drive's own end, where the UEFI specification wants it.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
import uuid
import zlib
from collections.abc import Sequence
from dataclasses import dataclass
from typing import BinaryIO

from tools.installer.common import EXIT_CHECK, InstallError

SECTOR = 512
COUNT = 128
HEADER = struct.Struct("<8sIIIIQQQQ16sQIII")  # UEFI 2.10, table 5-5
ENTRY = struct.Struct("<16s16sQQQ72s")  # UEFI 2.10, table 5-6
TABLE_SECTORS = COUNT * ENTRY.size // SECTOR
FIRST_USABLE = 2 + TABLE_SECTORS
END_SECTORS = 1 + TABLE_SECTORS  # what the second copy takes at the end of the disk

EFI = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
APFS = "7C3457EF-0000-11AA-AA11-00306543ECAC"
APFS_ISC = "69646961-6700-11AA-AA11-00306543ECAC"


@dataclass(frozen=True)
class Partition:
    kind: str
    guid: str
    first: int  # in sectors
    last: int  # included
    name: str

    @property
    def offset(self) -> int:
        return self.first * SECTOR

    @property
    def size(self) -> int:
        return (self.last - self.first + 1) * SECTOR


@dataclass(frozen=True)
class Table:
    guid: str
    sectors: int  # of the whole disk
    partitions: tuple[Partition, ...]


def _problem(text: str) -> InstallError:
    return InstallError(f"the partition table: {text}", code=EXIT_CHECK)


def check_layout(table: Table) -> None:
    last_usable = table.sectors - END_SECTORS - 1
    if not 0 < len(table.partitions) <= COUNT:
        raise _problem("no partition, or too many")
    before = FIRST_USABLE - 1
    for entry in sorted(table.partitions, key=lambda entry: entry.first):
        if entry.first <= before or entry.last < entry.first or entry.last > last_usable:
            raise _problem(f"the partition {entry.name!r} is outside the disk, or over another")
        before = entry.last


def render(table: Table) -> tuple[bytes, bytes]:
    """(the first sectors of the disk, its last sectors)."""
    check_layout(table)
    entries = bytearray(COUNT * ENTRY.size)
    for index, entry in enumerate(table.partitions):
        ENTRY.pack_into(
            entries,
            index * ENTRY.size,
            uuid.UUID(entry.kind).bytes_le,
            uuid.UUID(entry.guid).bytes_le,
            entry.first,
            entry.last,
            0,
            entry.name.encode("utf-16-le")[:72],
        )
    crc = zlib.crc32(entries)
    end = table.sectors - 1

    def header(here: int, other: int, at: int) -> bytes:
        fields = [b"EFI PART", 0x10000, HEADER.size, 0, 0, here, other, FIRST_USABLE]
        fields += [end - END_SECTORS, uuid.UUID(table.guid).bytes_le, at, COUNT, ENTRY.size, crc]
        fields[3] = zlib.crc32(HEADER.pack(*fields))
        return HEADER.pack(*fields).ljust(SECTOR, b"\0")

    mbr = bytearray(SECTOR)
    size = min(end, 0xFFFFFFFF)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\0\x02\0", 0xEE, b"\xff\xff\xff", 1, size)
    mbr[510:512] = b"\x55\xaa"
    head = bytes(mbr) + header(1, end, 2) + bytes(entries)
    return head, bytes(entries) + header(end, 1, end - TABLE_SECTORS)


def write(handle: BinaryIO, table: Table) -> None:
    head, tail = render(table)
    handle.seek((table.sectors - END_SECTORS) * SECTOR)
    handle.write(tail)
    handle.seek(0)
    handle.write(head)


def _read_header(handle: BinaryIO, place: int) -> tuple:
    handle.seek(place * SECTOR)
    raw = handle.read(SECTOR)
    if len(raw) != SECTOR or raw[:8] != b"EFI PART":
        raise _problem(f"no header at sector {place}")
    fields = HEADER.unpack_from(raw)
    if zlib.crc32(raw[:16] + bytes(4) + raw[20 : HEADER.size]) != fields[3]:
        raise _problem(f"the header at sector {place} has a wrong checksum")
    if fields[2] != HEADER.size or fields[12] != ENTRY.size or fields[11] != COUNT:
        raise _problem("a header of another size")
    if fields[5] != place:
        raise _problem(f"the header at sector {place} says that it is at {fields[5]}")
    return fields


def read(handle: BinaryIO, sectors: int) -> Table:
    """Both copies, checked against each other and against the size of the disk."""
    handle.seek(0)
    mbr = handle.read(SECTOR)
    if mbr[510:512] != b"\x55\xaa" or mbr[450] != 0xEE:
        raise _problem("no protective boot record")
    first = _read_header(handle, 1)
    if first[6] != sectors - 1:
        raise _problem(f"its second copy is at sector {first[6]}, not at the end ({sectors - 1})")
    second = _read_header(handle, sectors - 1)
    tables = []
    for fields in (first, second):
        handle.seek(fields[10] * SECTOR)
        raw = handle.read(COUNT * ENTRY.size)
        if zlib.crc32(raw) != fields[13]:
            raise _problem("the list of partitions has a wrong checksum")
        tables.append(raw)
    if tables[0] != tables[1] or first[9] != second[9]:
        raise _problem("the two copies differ")
    partitions = []
    for index in range(COUNT):
        kind, guid, start, last, _, name = ENTRY.unpack_from(tables[0], index * ENTRY.size)
        if any(kind):
            partitions.append(
                Partition(
                    str(uuid.UUID(bytes_le=kind)).upper(),
                    str(uuid.UUID(bytes_le=guid)).upper(),
                    start,
                    last,
                    name.decode("utf-16-le").rstrip("\0"),
                )
            )
    table = Table(str(uuid.UUID(bytes_le=first[9])).upper(), sectors, tuple(partitions))
    check_layout(table)
    return table


def aligned(sectors_or_bytes: int, step: int) -> int:
    """The next multiple of ``step``."""
    return -(-sectors_or_bytes // step) * step


def sequence(
    sizes: Sequence[tuple[str, str, str, int]], *, align: int = 1 << 20
) -> tuple[Partition, ...]:
    """Partitions one after the other: (kind, GUID, name, size in bytes) each, from 1 MiB on."""
    partitions = []
    place = align
    for kind, guid, name, size in sizes:
        if size % SECTOR:
            raise _problem(f"{name} is not a whole number of sectors")
        first = place // SECTOR
        partitions.append(Partition(kind, guid, first, first + size // SECTOR - 1, name))
        place = aligned(place + size, align)
    return tuple(partitions)
