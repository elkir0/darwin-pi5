"""Format a FAT32 partition inside a file, put files in its root folder, and read them back.

Nothing is mounted, so nothing needs root and macOS leaves no file of its own there.

The format, the names and the reading are Project Malum's ``malum-xlate/fat32.py``
(https://github.com/Cam396/ProjectMalum, 8bb9bed), MIT, Copyright (c) 2026 cam396; the licence is in
``THIRD_PARTY_LICENSES.md``. Changed here: types, the content of a file is written from a path
without being read whole, the date is given (the same disk twice has the same BOOT), and the checks
of the reading that ``verify`` needs. The layout is that of Microsoft's *FAT32 File System
Specification* 1.03: 32 reserved sectors, two tables, the root folder at cluster 2, a long name for
each file.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import struct
import time
from collections.abc import Iterator, Mapping
from pathlib import Path
from typing import BinaryIO

from tools.installer.common import CHUNK, EXIT_CHECK, InstallError

SECTOR = 512
RESERVED = 32
TABLES = 2
MIN_CLUSTERS = 65525  # below, it is FAT16 by definition
MAX_CLUSTERS = 0x0FFFFFF5
END_OF_CHAIN = 0x0FFFFFFF
ENTRY = 32
ATTR_ARCHIVE, ATTR_VOLUME, ATTR_FOLDER, ATTR_LONG_NAME = 0x20, 0x08, 0x10, 0x0F
SHORT_NAME = re.compile(r"[A-Z0-9$%'\-_@~`!(){}^#&]")


def _problem(text: str) -> InstallError:
    return InstallError(f"BOOT: {text}", code=EXIT_CHECK)


def geometry(sectors: int) -> dict[str, int]:
    """Where everything is in a partition of this size, with Microsoft's sizes of cluster."""
    limits = ((532480, 1), (16777216, 8), (33554432, 16), (67108864, 32))
    per_cluster = next((count for limit, count in limits if sectors <= limit), 64)
    table = -(-(sectors - RESERVED) // ((256 * per_cluster + TABLES) // 2))
    data = RESERVED + TABLES * table
    clusters = (sectors - data) // per_cluster
    if not MIN_CLUSTERS <= clusters <= MAX_CLUSTERS:
        raise _problem(f"{sectors * SECTOR} bytes cannot be FAT32 ({clusters} clusters)")
    return {"per_cluster": per_cluster, "table": table, "data": data, "clusters": clusters}


def _dos_time(when: float) -> tuple[int, int]:
    date = time.gmtime(max(when, 315532800))
    return (
        (date.tm_year - 1980) << 9 | date.tm_mon << 5 | date.tm_mday,
        date.tm_hour << 11 | date.tm_min << 5 | date.tm_sec // 2,
    )


def short_name(name: str, taken: set[bytes]) -> bytes:
    """A name in 8.3 form that is not in ``taken``."""

    def clean(text: str) -> str:
        return "".join(char for char in text.upper() if SHORT_NAME.fullmatch(char))

    base, dot, extension = name.rpartition(".")
    if not dot:
        base, extension = name, ""
    short, end = clean(base), clean(extension)[:3]
    if short == base.upper() and end == extension.upper() and 0 < len(short) <= 8:
        plain = (short.ljust(8) + end.ljust(3)).encode()
        if plain not in taken:
            return plain
    for number in range(1, 1000000):
        tail = f"~{number}"
        candidate = (((short or "FILE")[: 8 - len(tail)] + tail).ljust(8) + end.ljust(3)).encode()
        if candidate not in taken:
            return candidate
    raise _problem(f"no short name is left for {name}")


def _checksum(short: bytes) -> int:
    total = 0
    for byte in short:
        total = (((total & 1) << 7) + (total >> 1) + byte) & 0xFF
    return total


def _long_name(name: str, checksum: int) -> list[bytes]:
    units = name.encode("utf-16-le")
    if len(units) // 2 > 255:
        raise _problem(f"the name is too long: {name}")
    chars = [units[place : place + 2] for place in range(0, len(units), 2)] + [b"\0\0"]
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    count = len(chars) // 13
    entries = []
    for index in range(count):
        part = chars[index * 13 : (index + 1) * 13]
        entry = bytearray(ENTRY)
        entry[0] = (index + 1) | (0x40 if index == count - 1 else 0)
        entry[1:11] = b"".join(part[0:5])
        entry[11] = ATTR_LONG_NAME
        entry[13] = checksum
        entry[14:26] = b"".join(part[5:11])
        entry[28:32] = b"".join(part[11:13])
        entries.append(bytes(entry))
    return entries[::-1]


def _entry(short: bytes, attributes: int, cluster: int, size: int, when: float) -> bytes:
    date, clock = _dos_time(when)
    return struct.pack(
        "<11sBBBHHHHHHHI",
        short,
        attributes,
        0,
        0,
        clock,
        date,
        date,
        cluster >> 16,
        clock,
        date,
        cluster & 0xFFFF,
        size,
    )


def write(
    handle: BinaryIO,
    offset: int,
    size: int,
    files: Mapping[str, bytes | Path],
    *,
    label: str = "BOOT",
    volume_id: int = 0,
    when: float = 0,
) -> None:
    """Format ``size`` bytes at ``offset`` and put ``files`` in the root folder."""
    if offset % SECTOR or size % SECTOR:
        raise _problem("a partition begins and ends on a sector")
    sectors = size // SECTOR
    shape = geometry(sectors)
    cluster_size = shape["per_cluster"] * SECTOR
    names = list(files)
    if len({name.lower() for name in names}) != len(names):
        raise _problem("two names differ by their case only")
    volume_label = label.upper().encode("ascii")[:11].ljust(11)
    entries = [_entry(volume_label, ATTR_VOLUME, 0, 0, when)]
    taken: set[bytes] = set()
    shorts = []
    for name in names:
        if not name or name in (".", "..") or "/" in name or "\\" in name:
            raise _problem(f"{name!r} is not a name")
        short = short_name(name, taken)
        taken.add(short)
        shorts.append(short)
    slots = 2 + sum(len(_long_name(name, 0)) + 1 for name in names)
    table = [0x0FFFFF00 | 0xF8, END_OF_CHAIN]

    def chain(count: int) -> int:
        """Take ``count`` clusters that follow each other."""
        if count == 0:
            return 0
        first = len(table)
        if first + count > shape["clusters"] + 2:
            raise _problem("the files do not fit")
        table.extend(range(first + 1, first + count))
        table.append(END_OF_CHAIN)
        return first

    root = chain(max(1, -(-slots * ENTRY // cluster_size)))
    root_size = (len(table) - root) * cluster_size
    placed: list[tuple[int, bytes | Path]] = []
    for name, short in zip(names, shorts):  # noqa: B905 -- Python 3.9
        content = files[name]
        length = content.stat().st_size if isinstance(content, Path) else len(content)
        first = chain(-(-length // cluster_size))
        entries += _long_name(name, _checksum(short))
        entries.append(_entry(short, ATTR_ARCHIVE, first, length, when))
        placed.append((first, content))

    boot = bytearray(SECTOR)
    boot[0:3] = b"\xeb\x58\x90"
    boot[3:11] = b"MSWIN4.1"
    struct.pack_into(
        "<HBHBHHBHHHII",
        boot,
        11,
        *(SECTOR, shape["per_cluster"], RESERVED, TABLES, 0, 0, 0xF8, 0, 63, 255),
        *(offset // SECTOR, sectors),
    )
    struct.pack_into("<IHHIHH", boot, 36, shape["table"], 0, 0, root, 1, 6)
    struct.pack_into(
        "<BBBI11s8s", boot, 64, 0x80, 0, 0x29, volume_id & 0xFFFFFFFF, volume_label, b"FAT32   "
    )
    boot[510:512] = b"\x55\xaa"
    info = bytearray(SECTOR)
    struct.pack_into("<I", info, 0, 0x41615252)
    free = shape["clusters"] + 2 - len(table)
    struct.pack_into("<III", info, 484, 0x61417272, free, len(table))
    struct.pack_into("<I", info, 508, 0xAA550000)

    def put(sector: int, data: bytes | bytearray) -> None:
        handle.seek(offset + sector * SECTOR)
        handle.write(data)

    put(0, bytes(RESERVED * SECTOR))
    for sector, data in ((0, boot), (1, info), (6, boot), (7, info)):
        put(sector, data)
    packed = struct.pack(f"<{len(table)}I", *table).ljust(shape["table"] * SECTOR, b"\0")
    for number in range(TABLES):
        put(RESERVED + number * shape["table"], packed)

    def place(cluster: int) -> int:
        return shape["data"] + (cluster - 2) * shape["per_cluster"]

    put(place(root), b"".join(entries).ljust(root_size, b"\0"))
    for first, content in placed:
        if not first:
            continue
        handle.seek(offset + place(first) * SECTOR)
        if isinstance(content, Path):
            with content.open("rb") as source:
                while chunk := source.read(CHUNK):
                    handle.write(chunk)
        else:
            handle.write(content)


# ---- reading ----


def read_shape(handle: BinaryIO, offset: int) -> dict[str, int | str]:
    handle.seek(offset)
    boot = handle.read(SECTOR)
    if len(boot) != SECTOR or boot[510:512] != b"\x55\xaa":
        raise _problem("no FAT boot sector")
    fields = struct.unpack_from("<HBHBHHBHHHII", boot, 11)
    table, _, _, root, _, _ = struct.unpack_from("<IHHIHH", boot, 36)
    kind = boot[82:90]
    if fields[0] != SECTOR or fields[4] or fields[5] or fields[7] or kind != b"FAT32   ":
        raise _problem("not FAT32 with sectors of 512 bytes")
    if not fields[1] or not fields[3]:
        raise _problem("a broken FAT boot sector")
    return {
        "per_cluster": fields[1],
        "reserved": fields[2],
        "tables": fields[3],
        "table": table,
        "root": root,
        "sectors": fields[11],
        "data": fields[2] + fields[3] * table,
        "label": boot[71:82].decode("ascii", "replace").strip(),
    }


def read_files(handle: BinaryIO, offset: int) -> dict[str, bytes]:
    """The files of the root folder, by their long names."""
    shape = read_shape(handle, offset)
    per_cluster, data = int(shape["per_cluster"]), int(shape["data"])
    handle.seek(offset + int(shape["reserved"]) * SECTOR)
    table = handle.read(int(shape["table"]) * SECTOR)
    for number in range(1, int(shape["tables"])):
        handle.seek(offset + (int(shape["reserved"]) + number * int(shape["table"])) * SECTOR)
        if handle.read(len(table)) != table:
            raise _problem("the two tables differ")
    limit = len(table) // 4

    def clusters(first: int) -> Iterator[int]:
        cluster, seen = first, 0
        while 2 <= cluster < 0x0FFFFFF8:
            seen += 1
            if cluster >= limit or seen > limit:
                raise _problem("a broken chain")
            yield cluster
            cluster = struct.unpack_from("<I", table, cluster * 4)[0] & 0x0FFFFFFF

    def read(first: int, size: int | None = None) -> bytes:
        content = bytearray()
        for cluster in clusters(first):
            handle.seek(offset + (data + (cluster - 2) * per_cluster) * SECTOR)
            content += handle.read(per_cluster * SECTOR)
        if size is not None and len(content) < size:
            raise _problem(f"a file is cut short: {len(content)} bytes of {size}")
        return bytes(content if size is None else content[:size])

    found: dict[str, bytes] = {}
    long_name: list[bytes] = []
    folder = read(int(shape["root"]))
    for place in range(0, len(folder), ENTRY):
        entry = folder[place : place + ENTRY]
        if entry[0] == 0:
            break
        if entry[11] == ATTR_LONG_NAME and entry[0] != 0xE5:
            if entry[0] & 0x40:
                long_name = []
            long_name.insert(0, entry[1:11] + entry[14:26] + entry[28:32])
            continue
        if entry[0] != 0xE5 and not entry[11] & (ATTR_VOLUME | ATTR_FOLDER):
            if long_name:
                name = b"".join(long_name).decode("utf-16-le").split("\0")[0]
            else:
                end = entry[8:11].decode("ascii", "replace").rstrip()
                name = entry[:8].decode("ascii", "replace").rstrip() + ("." + end if end else "")
            high, low = struct.unpack_from("<H", entry, 20)[0], struct.unpack_from("<H", entry, 26)
            found[name] = read(high << 16 | low[0], struct.unpack_from("<I", entry, 28)[0])
        long_name = []
    return found
