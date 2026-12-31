"""Assemble and verify a raw GPT disk image holding two APFS containers.

macOS 27 on Raspberry Pi 5 expects a Mac-like GPT disk with two APFS
containers:

- partition 1: iBoot System Container (``iBootSystemContainer``, type
  ``69646961-6700-11AA-AA11-00306543ECAC``), starting at LBA 2048 (1 MiB);
- partition 2: main APFS container (``Container``, type
  ``7C3457EF-0000-11AA-AA11-00306543ECAC``), aligned to 1 MiB after partition 1.

Input containers are raw (unpartitioned) APFS container images whose ``NXSB``
magic sits at byte offset 32 of block 0, with sizes a non-zero multiple of
4 096 bytes.  Input files are only ever opened read-only, and copying preserves
holes using ``os.SEEK_DATA`` / ``os.SEEK_HOLE`` when available (falling back to
1 MiB zero-block skipping).

Command line::

    python -m tools.rootimage.gptdisk build --container SRC --isc ISC --out OUT \\
        [--json J] [--seed TEXT]
    python -m tools.rootimage.gptdisk check IMG [--json]
"""

from __future__ import annotations

import argparse
import contextlib
import errno
import json
import os
import stat
import struct
import sys
import uuid
import zlib
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

SECTOR_SIZE = 512
APFS_BLOCK_SIZE = 4096
APFS_MAGIC = b"NXSB"
APFS_MAGIC_OFFSET = 32

ALIGN_BYTES = 1024 * 1024
ALIGN_LBA = ALIGN_BYTES // SECTOR_SIZE  # 2048 sectors (1 MiB)
COPY_CHUNK_SIZE = 1024 * 1024

MBR_PARTITION_OFFSET = 446
MBR_SIGNATURE_OFFSET = 510
MBR_SIGNATURE = b"\x55\xaa"
MBR_PROTECTIVE_TYPE = 0xEE
MBR_MAX_LBA32 = 0xFFFFFFFF

GPT_SIGNATURE = b"EFI PART"
GPT_REVISION = 0x00010000
GPT_HEADER_SIZE = 92
GPT_NUM_ENTRIES = 128
GPT_ENTRY_SIZE = 128
GPT_ENTRIES_BYTES = GPT_NUM_ENTRIES * GPT_ENTRY_SIZE  # 16384 bytes
GPT_ENTRIES_SECTORS = GPT_ENTRIES_BYTES // SECTOR_SIZE  # 32 sectors
PRIMARY_HEADER_LBA = 1
PRIMARY_ENTRIES_LBA = 2
FIRST_USABLE_LBA = PRIMARY_ENTRIES_LBA + GPT_ENTRIES_SECTORS  # 34

ISC_TYPE_GUID = uuid.UUID("69646961-6700-11AA-AA11-00306543ECAC")
APFS_TYPE_GUID = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC")
ISC_PARTITION_NAME = "iBootSystemContainer"
CONTAINER_PARTITION_NAME = "Container"

SEED_PREFIX = "darwin-pi5-gptdisk"

_MBR_ENTRY_STRUCT = struct.Struct("<B3sB3sII")
_GPT_HEADER_STRUCT = struct.Struct("<8sIIIIQQQQ16sQIII")
_GPT_ENTRY_STRUCT = struct.Struct("<16s16sQQQ72s")
_ZERO_GUID_BYTES = b"\x00" * 16
_ZERO_CHUNK = bytes(COPY_CHUNK_SIZE)


class GptDiskError(Exception):
    """Raised when an input image is invalid or GPT verification fails."""


@dataclass(frozen=True)
class PartitionSpec:
    """One partition entry in the GPT."""

    index: int
    type_guid: uuid.UUID
    name: str
    guid: uuid.UUID
    first_lba: int
    last_lba: int
    attributes: int = 0
    source: Path | None = None

    @property
    def offset_bytes(self) -> int:
        return self.first_lba * SECTOR_SIZE

    @property
    def size_bytes(self) -> int:
        return (self.last_lba - self.first_lba + 1) * SECTOR_SIZE

    def to_dict(self, *, include_source: bool = False) -> dict[str, object]:
        data: dict[str, object] = {
            "index": self.index,
            "type": str(self.type_guid).upper(),
            "name": self.name,
            "guid": str(self.guid).upper(),
            "first_lba": self.first_lba,
            "last_lba": self.last_lba,
            "offset_bytes": self.offset_bytes,
            "size_bytes": self.size_bytes,
        }
        if include_source:
            data["source"] = str(self.source) if self.source is not None else None
        return data


@dataclass(frozen=True)
class DiskLayout:
    """Layout and metadata of a GPT disk image."""

    sector_size: int
    total_lba: int
    disk_guid: uuid.UUID
    partitions: tuple[PartitionSpec, ...]

    @property
    def total_bytes(self) -> int:
        return self.total_lba * self.sector_size

    def to_dict(self, *, include_source: bool = False) -> dict[str, object]:
        return {
            "sector_size": self.sector_size,
            "total_bytes": self.total_bytes,
            "disk_guid": str(self.disk_guid).upper(),
            "partitions": [p.to_dict(include_source=include_source) for p in self.partitions],
        }


@dataclass(frozen=True)
class GptHeader:
    """Parsed GPT header fields."""

    signature: bytes
    revision: int
    header_size: int
    header_crc32: int
    reserved: int
    current_lba: int
    backup_lba: int
    first_usable_lba: int
    last_usable_lba: int
    disk_guid: uuid.UUID
    entries_lba: int
    num_entries: int
    entry_size: int
    entries_crc32: int


def align_up(value: int, alignment: int) -> int:
    """Round ``value`` up to the nearest multiple of ``alignment``."""
    return ((value + alignment - 1) // alignment) * alignment


def generate_guids(seed: str | None) -> tuple[uuid.UUID, uuid.UUID, uuid.UUID]:
    """Return ``(disk_guid, p1_guid, p2_guid)``: random by default, deterministic with ``seed``."""
    if seed is None:
        return uuid.uuid4(), uuid.uuid4(), uuid.uuid4()
    return (
        uuid.uuid5(uuid.NAMESPACE_URL, f"{SEED_PREFIX}:{seed}:disk"),
        uuid.uuid5(uuid.NAMESPACE_URL, f"{SEED_PREFIX}:{seed}:p1"),
        uuid.uuid5(uuid.NAMESPACE_URL, f"{SEED_PREFIX}:{seed}:p2"),
    )


def encode_partition_name(name: str) -> bytes:
    """Encode a GPT partition name as 72-byte zero-padded UTF-16LE."""
    encoded = name.encode("utf-16-le")
    if len(encoded) > 72:
        raise GptDiskError(f"partition name {name!r} exceeds 36 UTF-16LE code units")
    return encoded.ljust(72, b"\x00")


def decode_partition_name(raw: bytes) -> str:
    """Decode a 72-byte UTF-16LE GPT partition name, stopping at the first NUL."""
    try:
        text = raw.decode("utf-16-le")
    except UnicodeDecodeError as exc:
        raise GptDiskError(f"invalid UTF-16LE partition name: {exc}") from exc
    return text.split("\x00", 1)[0]


def build_protective_mbr(total_lba: int) -> bytes:
    """Construct the 512-byte protective MBR for a GPT disk of ``total_lba`` sectors."""
    mbr = bytearray(SECTOR_SIZE)
    size_lba = min(total_lba - 1, MBR_MAX_LBA32)
    entry = _MBR_ENTRY_STRUCT.pack(
        0x00,
        b"\x00\x02\x00",  # CHS address of LBA 1 (UEFI spec Table 5-4)
        MBR_PROTECTIVE_TYPE,
        b"\xff\xff\xff",  # max CHS address
        1,
        size_lba,
    )
    mbr[MBR_PARTITION_OFFSET : MBR_PARTITION_OFFSET + _MBR_ENTRY_STRUCT.size] = entry
    mbr[MBR_SIGNATURE_OFFSET : MBR_SIGNATURE_OFFSET + 2] = MBR_SIGNATURE
    return bytes(mbr)


def build_entries_table(partitions: Sequence[PartitionSpec]) -> bytes:
    """Pack up to 128 GPT partition entries into a 16 384-byte table."""
    table = bytearray(GPT_ENTRIES_BYTES)
    for part in partitions:
        if not 1 <= part.index <= GPT_NUM_ENTRIES:
            raise GptDiskError(f"partition index out of range: {part.index}")
        slot_offset = (part.index - 1) * GPT_ENTRY_SIZE
        raw = _GPT_ENTRY_STRUCT.pack(
            part.type_guid.bytes_le,
            part.guid.bytes_le,
            part.first_lba,
            part.last_lba,
            part.attributes,
            encode_partition_name(part.name),
        )
        table[slot_offset : slot_offset + GPT_ENTRY_SIZE] = raw
    return bytes(table)


def build_gpt_header(
    *,
    current_lba: int,
    backup_lba: int,
    first_usable_lba: int,
    last_usable_lba: int,
    disk_guid: uuid.UUID,
    entries_lba: int,
    entries_crc32: int,
) -> bytes:
    """Construct a 512-byte GPT header sector with a valid header CRC32."""
    header_zero_crc = _GPT_HEADER_STRUCT.pack(
        GPT_SIGNATURE,
        GPT_REVISION,
        GPT_HEADER_SIZE,
        0,
        0,
        current_lba,
        backup_lba,
        first_usable_lba,
        last_usable_lba,
        disk_guid.bytes_le,
        entries_lba,
        GPT_NUM_ENTRIES,
        GPT_ENTRY_SIZE,
        entries_crc32,
    )
    header_crc = zlib.crc32(header_zero_crc) & 0xFFFFFFFF
    header = _GPT_HEADER_STRUCT.pack(
        GPT_SIGNATURE,
        GPT_REVISION,
        GPT_HEADER_SIZE,
        header_crc,
        0,
        current_lba,
        backup_lba,
        first_usable_lba,
        last_usable_lba,
        disk_guid.bytes_le,
        entries_lba,
        GPT_NUM_ENTRIES,
        GPT_ENTRY_SIZE,
        entries_crc32,
    )
    return header.ljust(SECTOR_SIZE, b"\x00")


def plan_layout(
    *,
    isc_path: Path,
    isc_size: int,
    container_path: Path,
    container_size: int,
    seed: str | None = None,
) -> DiskLayout:
    """Compute the 1 MiB-aligned GPT layout for the iSC and main APFS containers."""
    disk_guid, p1_guid, p2_guid = generate_guids(seed)

    p1_first_lba = ALIGN_LBA
    p1_sectors = isc_size // SECTOR_SIZE
    p1_last_lba = p1_first_lba + p1_sectors - 1

    p2_first_lba = align_up(p1_last_lba + 1, ALIGN_LBA)
    p2_sectors = container_size // SECTOR_SIZE
    p2_last_lba = p2_first_lba + p2_sectors - 1

    # Reserve at least 33 sectors after partition 2 for the backup table (32) + header (1).
    min_total_lba = (p2_last_lba + 1) + GPT_ENTRIES_SECTORS + 1
    total_lba = align_up(min_total_lba, ALIGN_LBA)

    p1 = PartitionSpec(
        index=1,
        type_guid=ISC_TYPE_GUID,
        name=ISC_PARTITION_NAME,
        guid=p1_guid,
        first_lba=p1_first_lba,
        last_lba=p1_last_lba,
        attributes=0,
        source=isc_path,
    )
    p2 = PartitionSpec(
        index=2,
        type_guid=APFS_TYPE_GUID,
        name=CONTAINER_PARTITION_NAME,
        guid=p2_guid,
        first_lba=p2_first_lba,
        last_lba=p2_last_lba,
        attributes=0,
        source=container_path,
    )
    return DiskLayout(
        sector_size=SECTOR_SIZE,
        total_lba=total_lba,
        disk_guid=disk_guid,
        partitions=(p1, p2),
    )


def _pread(fd: int, size: int, offset: int) -> bytes:
    """``os.pread``, which Windows has not: there the place of the descriptor is moved."""
    if hasattr(os, "pread"):
        return os.pread(fd, size, offset)
    os.lseek(fd, offset, os.SEEK_SET)
    return os.read(fd, size)


def _pwrite(fd: int, data: memoryview, offset: int) -> int:
    if hasattr(os, "pwrite"):
        return os.pwrite(fd, data, offset)
    os.lseek(fd, offset, os.SEEK_SET)
    return os.write(fd, data)


def _pread_exact(fd: int, size: int, offset: int) -> bytes:
    """Read exactly ``size`` bytes from ``fd`` at ``offset``, handling short reads."""
    chunks: list[bytes] = []
    remaining = size
    pos = offset
    while remaining > 0:
        data = _pread(fd, remaining, pos)
        if not data:
            raise GptDiskError(
                f"unexpected end of file reading {size} bytes at offset {offset} "
                f"(got {size - remaining})"
            )
        chunks.append(data)
        remaining -= len(data)
        pos += len(data)
    return chunks[0] if len(chunks) == 1 else b"".join(chunks)


def _pwrite_all(fd: int, data: bytes, offset: int) -> None:
    """Write all bytes of ``data`` to ``fd`` at ``offset``, handling short writes."""
    view = memoryview(data)
    written = 0
    total = len(data)
    while written < total:
        n = _pwrite(fd, view[written:], offset + written)
        if n <= 0:
            raise OSError(errno.EIO, f"short write at offset {offset + written}")
        written += n


def _is_all_zero(chunk: bytes) -> bool:
    """Return True if every byte in ``chunk`` is zero."""
    length = len(chunk)
    if length == COPY_CHUNK_SIZE:
        return chunk == _ZERO_CHUNK
    if length < COPY_CHUNK_SIZE:
        return chunk == memoryview(_ZERO_CHUNK)[:length]
    return chunk == bytes(length)


def _copy_range_skip_zeros(
    src_fd: int,
    dst_fd: int,
    start: int,
    end: int,
    dst_base: int,
    *,
    chunk_size: int = COPY_CHUNK_SIZE,
) -> None:
    """Copy ``[start, end)`` in ``chunk_size`` pieces, skipping all-zero chunks."""
    pos = start
    while pos < end:
        length = min(chunk_size, end - pos)
        chunk = _pread_exact(src_fd, length, pos)
        if not _is_all_zero(chunk):
            _pwrite_all(dst_fd, chunk, dst_base + pos)
        pos += length


def copy_sparse_fd(
    src_fd: int,
    dst_fd: int,
    src_size: int,
    dst_base: int,
    *,
    use_seek_hole: bool = True,
    chunk_size: int = COPY_CHUNK_SIZE,
) -> None:
    """Copy ``src_fd`` into ``dst_fd`` at ``dst_base`` while preserving sparse holes.

    Assumes ``dst_fd`` is freshly truncated to at least ``dst_base + src_size``
    so unwritten regions read back as zeros.
    """
    seek_data = getattr(os, "SEEK_DATA", None)
    seek_hole = getattr(os, "SEEK_HOLE", None)
    if not use_seek_hole or seek_data is None or seek_hole is None:
        _copy_range_skip_zeros(src_fd, dst_fd, 0, src_size, dst_base, chunk_size=chunk_size)
        return

    pos = 0
    while pos < src_size:
        try:
            data_start = os.lseek(src_fd, pos, seek_data)
        except OSError as exc:
            if exc.errno == errno.ENXIO:
                break
            _copy_range_skip_zeros(src_fd, dst_fd, pos, src_size, dst_base, chunk_size=chunk_size)
            return
        if data_start >= src_size:
            break
        try:
            data_end = os.lseek(src_fd, data_start, seek_hole)
        except OSError as exc:
            if exc.errno == errno.ENXIO:
                data_end = src_size
            else:
                _copy_range_skip_zeros(
                    src_fd, dst_fd, data_start, src_size, dst_base, chunk_size=chunk_size
                )
                return
        data_end = min(data_end, src_size)
        if data_end <= data_start:
            _copy_range_skip_zeros(
                src_fd, dst_fd, data_start, src_size, dst_base, chunk_size=chunk_size
            )
            return
        _copy_range_skip_zeros(
            src_fd, dst_fd, data_start, data_end, dst_base, chunk_size=chunk_size
        )
        pos = data_end


def _open_and_validate_container(path: Path, label: str) -> tuple[int, int]:
    """Open an input APFS container read-only and validate its size and NXSB magic."""
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError as exc:
        raise GptDiskError(f"{label}: cannot open {path}: {exc}") from exc

    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise GptDiskError(f"{label}: {path} is not a regular file")
        size = st.st_size
        if size == 0:
            raise GptDiskError(f"{label}: {path} is empty")
        if size % APFS_BLOCK_SIZE != 0:
            raise GptDiskError(
                f"{label}: {path} size ({size} bytes) is not a multiple of {APFS_BLOCK_SIZE}"
            )
        magic = _pread_exact(fd, len(APFS_MAGIC), APFS_MAGIC_OFFSET)
        if magic != APFS_MAGIC:
            raise GptDiskError(
                f"{label}: {path} does not have APFS magic {APFS_MAGIC!r} "
                f"at offset {APFS_MAGIC_OFFSET} (found {magic!r})"
            )
        return fd, size
    except BaseException:
        os.close(fd)
        raise


def build_disk(
    *,
    container: Path,
    isc: Path,
    out: Path,
    json_out: Path | None = None,
    seed: str | None = None,
    use_seek_hole: bool = True,
) -> DiskLayout:
    """Assemble ``isc`` (partition 1) and ``container`` (partition 2) into GPT image ``out``."""
    isc_fd: int | None = None
    src_fd: int | None = None
    out_fd: int | None = None
    created_out = False

    try:
        isc_fd, isc_size = _open_and_validate_container(isc, "isc")
        src_fd, src_size = _open_and_validate_container(container, "container")

        layout = plan_layout(
            isc_path=isc,
            isc_size=isc_size,
            container_path=container,
            container_size=src_size,
            seed=seed,
        )

        try:
            out_fd = os.open(out, os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
        except FileExistsError as exc:
            raise GptDiskError(f"output file already exists: {out}") from exc
        except OSError as exc:
            raise GptDiskError(f"cannot create output file {out}: {exc}") from exc
        created_out = True

        os.ftruncate(out_fd, layout.total_bytes)

        total_lba = layout.total_lba
        backup_header_lba = total_lba - 1
        backup_entries_lba = total_lba - 1 - GPT_ENTRIES_SECTORS
        last_usable_lba = backup_entries_lba - 1

        mbr = build_protective_mbr(total_lba)
        entries = build_entries_table(layout.partitions)
        entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

        primary_header = build_gpt_header(
            current_lba=PRIMARY_HEADER_LBA,
            backup_lba=backup_header_lba,
            first_usable_lba=FIRST_USABLE_LBA,
            last_usable_lba=last_usable_lba,
            disk_guid=layout.disk_guid,
            entries_lba=PRIMARY_ENTRIES_LBA,
            entries_crc32=entries_crc,
        )
        backup_header = build_gpt_header(
            current_lba=backup_header_lba,
            backup_lba=PRIMARY_HEADER_LBA,
            first_usable_lba=FIRST_USABLE_LBA,
            last_usable_lba=last_usable_lba,
            disk_guid=layout.disk_guid,
            entries_lba=backup_entries_lba,
            entries_crc32=entries_crc,
        )

        _pwrite_all(out_fd, mbr, 0)
        _pwrite_all(out_fd, primary_header, PRIMARY_HEADER_LBA * SECTOR_SIZE)
        _pwrite_all(out_fd, entries, PRIMARY_ENTRIES_LBA * SECTOR_SIZE)

        p1, p2 = layout.partitions
        copy_sparse_fd(isc_fd, out_fd, isc_size, p1.offset_bytes, use_seek_hole=use_seek_hole)
        copy_sparse_fd(src_fd, out_fd, src_size, p2.offset_bytes, use_seek_hole=use_seek_hole)

        _pwrite_all(out_fd, entries, backup_entries_lba * SECTOR_SIZE)
        _pwrite_all(out_fd, backup_header, backup_header_lba * SECTOR_SIZE)

        os.close(out_fd)
        out_fd = None

        if json_out is not None:
            payload = json.dumps(layout.to_dict(include_source=True), indent=2) + "\n"
            json_out.write_text(payload, encoding="utf-8")

        return layout
    except BaseException:
        if out_fd is not None:
            os.close(out_fd)
            out_fd = None
        if created_out:
            with contextlib.suppress(OSError):
                os.unlink(out)
        raise
    finally:
        if isc_fd is not None:
            os.close(isc_fd)
        if src_fd is not None:
            os.close(src_fd)


def _check_protective_mbr(mbr: bytes, total_lba: int) -> None:
    """Validate LBA 0 protective MBR."""
    if len(mbr) != SECTOR_SIZE:
        raise GptDiskError(f"protective MBR must be {SECTOR_SIZE} bytes, got {len(mbr)}")
    sig = mbr[MBR_SIGNATURE_OFFSET : MBR_SIGNATURE_OFFSET + 2]
    if sig != MBR_SIGNATURE:
        raise GptDiskError(f"invalid MBR signature: expected {MBR_SIGNATURE!r}, got {sig!r}")

    active: list[tuple[int, int, int, int]] = []
    for slot in range(4):
        start = MBR_PARTITION_OFFSET + slot * _MBR_ENTRY_STRUCT.size
        raw = mbr[start : start + _MBR_ENTRY_STRUCT.size]
        if raw == b"\x00" * _MBR_ENTRY_STRUCT.size:
            continue
        _boot, _s_chs, os_type, _e_chs, start_lba, size_lba = _MBR_ENTRY_STRUCT.unpack(raw)
        active.append((slot, os_type, start_lba, size_lba))

    if len(active) != 1:
        raise GptDiskError(
            f"protective MBR must have exactly 1 partition entry, found {len(active)}"
        )
    _slot, os_type, start_lba, size_lba = active[0]
    if os_type != MBR_PROTECTIVE_TYPE:
        raise GptDiskError(
            f"protective MBR entry type must be 0x{MBR_PROTECTIVE_TYPE:02X}, got 0x{os_type:02X}"
        )
    if start_lba != 1:
        raise GptDiskError(f"protective MBR starting LBA must be 1, got {start_lba}")
    expected_size = min(total_lba - 1, MBR_MAX_LBA32)
    if size_lba != expected_size:
        raise GptDiskError(
            f"protective MBR size mismatch: expected {expected_size}, got {size_lba}"
        )


def _parse_gpt_header(sector: bytes, label: str) -> GptHeader:
    """Parse and validate a single 512-byte GPT header sector."""
    if len(sector) != SECTOR_SIZE:
        raise GptDiskError(f"{label} GPT header must be {SECTOR_SIZE} bytes")
    (
        signature,
        revision,
        header_size,
        header_crc32,
        reserved,
        current_lba,
        backup_lba,
        first_usable_lba,
        last_usable_lba,
        disk_guid_bytes,
        entries_lba,
        num_entries,
        entry_size,
        entries_crc32,
    ) = _GPT_HEADER_STRUCT.unpack(sector[: _GPT_HEADER_STRUCT.size])

    if signature != GPT_SIGNATURE:
        raise GptDiskError(
            f"{label} GPT header signature mismatch: expected {GPT_SIGNATURE!r}, got {signature!r}"
        )
    if revision != GPT_REVISION:
        raise GptDiskError(
            f"{label} GPT header revision mismatch: expected 0x{GPT_REVISION:08X}, "
            f"got 0x{revision:08X}"
        )
    if not (GPT_HEADER_SIZE <= header_size <= SECTOR_SIZE):
        raise GptDiskError(f"{label} GPT header size out of range: {header_size}")
    if reserved != 0:
        raise GptDiskError(f"{label} GPT header reserved field is non-zero: {reserved}")

    header_for_crc = bytearray(sector[:header_size])
    header_for_crc[16:20] = b"\x00\x00\x00\x00"
    computed_crc = zlib.crc32(header_for_crc) & 0xFFFFFFFF
    if computed_crc != header_crc32:
        raise GptDiskError(
            f"{label} GPT header CRC32 mismatch: expected 0x{header_crc32:08X}, "
            f"computed 0x{computed_crc:08X}"
        )
    if any(sector[header_size:]):
        raise GptDiskError(f"{label} GPT header trailing sector padding is non-zero")

    return GptHeader(
        signature=signature,
        revision=revision,
        header_size=header_size,
        header_crc32=header_crc32,
        reserved=reserved,
        current_lba=current_lba,
        backup_lba=backup_lba,
        first_usable_lba=first_usable_lba,
        last_usable_lba=last_usable_lba,
        disk_guid=uuid.UUID(bytes_le=disk_guid_bytes),
        entries_lba=entries_lba,
        num_entries=num_entries,
        entry_size=entry_size,
        entries_crc32=entries_crc32,
    )


def _check_headers_consistent(primary: GptHeader, backup: GptHeader, total_lba: int) -> int:
    """Validate primary/backup header placement and consistency; return entries table size."""
    if primary.num_entries < 1:
        raise GptDiskError(f"invalid number of GPT entries: {primary.num_entries}")
    if primary.entry_size < GPT_ENTRY_SIZE or primary.entry_size % 8 != 0:
        raise GptDiskError(f"invalid GPT entry size: {primary.entry_size}")

    entries_bytes_len = primary.num_entries * primary.entry_size
    entries_sectors = (entries_bytes_len + SECTOR_SIZE - 1) // SECTOR_SIZE
    backup_lba = total_lba - 1
    expected_backup_entries_lba = backup_lba - entries_sectors

    if primary.current_lba != PRIMARY_HEADER_LBA:
        raise GptDiskError(
            f"primary GPT current_lba must be {PRIMARY_HEADER_LBA}, got {primary.current_lba}"
        )
    if primary.backup_lba != backup_lba:
        raise GptDiskError(f"primary GPT backup_lba must be {backup_lba}, got {primary.backup_lba}")
    if primary.entries_lba != PRIMARY_ENTRIES_LBA:
        raise GptDiskError(
            f"primary GPT entries_lba must be {PRIMARY_ENTRIES_LBA}, got {primary.entries_lba}"
        )
    if primary.first_usable_lba < PRIMARY_ENTRIES_LBA + entries_sectors:
        raise GptDiskError(
            f"primary GPT first_usable_lba ({primary.first_usable_lba}) overlaps entries"
        )
    if primary.last_usable_lba >= expected_backup_entries_lba:
        raise GptDiskError(
            f"primary GPT last_usable_lba ({primary.last_usable_lba}) overlaps backup entries"
        )
    if primary.first_usable_lba > primary.last_usable_lba:
        raise GptDiskError(
            f"primary GPT first_usable_lba ({primary.first_usable_lba}) > "
            f"last_usable_lba ({primary.last_usable_lba})"
        )

    if backup.current_lba != backup_lba:
        raise GptDiskError(f"backup GPT current_lba must be {backup_lba}, got {backup.current_lba}")
    if backup.backup_lba != PRIMARY_HEADER_LBA:
        raise GptDiskError(
            f"backup GPT backup_lba must be {PRIMARY_HEADER_LBA}, got {backup.backup_lba}"
        )
    if backup.entries_lba != expected_backup_entries_lba:
        raise GptDiskError(
            f"backup GPT entries_lba must be {expected_backup_entries_lba}, "
            f"got {backup.entries_lba}"
        )

    mismatches: list[str] = []
    for field_name in (
        "revision",
        "header_size",
        "first_usable_lba",
        "last_usable_lba",
        "disk_guid",
        "num_entries",
        "entry_size",
        "entries_crc32",
    ):
        if getattr(primary, field_name) != getattr(backup, field_name):
            mismatches.append(field_name)
    if mismatches:
        raise GptDiskError(
            f"primary/backup GPT header mismatch in field(s): {', '.join(mismatches)}"
        )

    return entries_bytes_len


def _parse_entries(
    table: bytes,
    *,
    num_entries: int,
    entry_size: int,
    first_usable_lba: int,
    last_usable_lba: int,
) -> list[PartitionSpec]:
    """Parse active partitions from a validated GPT entries table."""
    partitions: list[PartitionSpec] = []
    for idx in range(num_entries):
        start = idx * entry_size
        raw = table[start : start + entry_size]
        (
            type_guid_bytes,
            unique_guid_bytes,
            first_lba,
            last_lba,
            attributes,
            raw_name,
        ) = _GPT_ENTRY_STRUCT.unpack(raw[:GPT_ENTRY_SIZE])
        if type_guid_bytes == _ZERO_GUID_BYTES:
            if any(raw):
                raise GptDiskError(f"GPT entry {idx + 1} has zero type GUID but non-zero bytes")
            continue
        if unique_guid_bytes == _ZERO_GUID_BYTES:
            raise GptDiskError(f"GPT partition {idx + 1} has a zero unique GUID")
        if first_lba < first_usable_lba or last_lba > last_usable_lba or first_lba > last_lba:
            raise GptDiskError(
                f"GPT partition {idx + 1} LBA range {first_lba}..{last_lba} "
                f"is outside usable range {first_usable_lba}..{last_usable_lba}"
            )
        partitions.append(
            PartitionSpec(
                index=idx + 1,
                type_guid=uuid.UUID(bytes_le=type_guid_bytes),
                name=decode_partition_name(raw_name),
                guid=uuid.UUID(bytes_le=unique_guid_bytes),
                first_lba=first_lba,
                last_lba=last_lba,
                attributes=attributes,
            )
        )

    if not partitions:
        raise GptDiskError("GPT contains no active partitions")

    by_lba = sorted(partitions, key=lambda p: p.first_lba)
    for prev, curr in zip(by_lba, by_lba[1:], strict=False):
        if prev.last_lba >= curr.first_lba:
            raise GptDiskError(
                f"GPT partitions {prev.index} ({prev.first_lba}..{prev.last_lba}) and "
                f"{curr.index} ({curr.first_lba}..{curr.last_lba}) overlap"
            )
    return partitions


def check_disk(img: Path) -> DiskLayout:
    """Verify MBR, primary and backup GPT headers/tables, and APFS NXSB magics."""
    try:
        fd = os.open(img, os.O_RDONLY)
    except OSError as exc:
        raise GptDiskError(f"cannot open image {img}: {exc}") from exc

    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise GptDiskError(f"{img} is not a regular file")
        total_bytes = st.st_size
        if total_bytes == 0:
            raise GptDiskError(f"{img} is empty")
        if total_bytes % SECTOR_SIZE != 0:
            raise GptDiskError(
                f"{img} size ({total_bytes} bytes) is not a multiple of {SECTOR_SIZE}"
            )
        total_lba = total_bytes // SECTOR_SIZE
        min_lba = 1 + 1 + GPT_ENTRIES_SECTORS + GPT_ENTRIES_SECTORS + 1
        if total_lba < min_lba:
            raise GptDiskError(
                f"{img} is too small to hold a GPT ({total_lba} sectors < {min_lba})"
            )

        mbr = _pread_exact(fd, SECTOR_SIZE, 0)
        _check_protective_mbr(mbr, total_lba)

        primary_sector = _pread_exact(fd, SECTOR_SIZE, PRIMARY_HEADER_LBA * SECTOR_SIZE)
        backup_sector = _pread_exact(fd, SECTOR_SIZE, (total_lba - 1) * SECTOR_SIZE)
        primary = _parse_gpt_header(primary_sector, "primary")
        backup = _parse_gpt_header(backup_sector, "backup")

        entries_bytes_len = _check_headers_consistent(primary, backup, total_lba)

        primary_entries = _pread_exact(fd, entries_bytes_len, primary.entries_lba * SECTOR_SIZE)
        backup_entries = _pread_exact(fd, entries_bytes_len, backup.entries_lba * SECTOR_SIZE)

        primary_entries_crc = zlib.crc32(primary_entries) & 0xFFFFFFFF
        if primary_entries_crc != primary.entries_crc32:
            raise GptDiskError(
                f"primary GPT entries CRC32 mismatch: expected 0x{primary.entries_crc32:08X}, "
                f"computed 0x{primary_entries_crc:08X}"
            )
        backup_entries_crc = zlib.crc32(backup_entries) & 0xFFFFFFFF
        if backup_entries_crc != backup.entries_crc32:
            raise GptDiskError(
                f"backup GPT entries CRC32 mismatch: expected 0x{backup.entries_crc32:08X}, "
                f"computed 0x{backup_entries_crc:08X}"
            )
        if primary_entries != backup_entries:
            raise GptDiskError("primary and backup GPT partition entry tables differ")

        partitions = _parse_entries(
            primary_entries,
            num_entries=primary.num_entries,
            entry_size=primary.entry_size,
            first_usable_lba=primary.first_usable_lba,
            last_usable_lba=primary.last_usable_lba,
        )

        for part in partitions:
            if part.size_bytes < APFS_MAGIC_OFFSET + len(APFS_MAGIC):
                raise GptDiskError(
                    f"partition {part.index} ({part.name!r}) is too small for APFS header"
                )
            magic = _pread_exact(fd, len(APFS_MAGIC), part.offset_bytes + APFS_MAGIC_OFFSET)
            if magic != APFS_MAGIC:
                raise GptDiskError(
                    f"partition {part.index} ({part.name!r}) at LBA {part.first_lba} "
                    f"does not have APFS magic {APFS_MAGIC!r} at offset {APFS_MAGIC_OFFSET} "
                    f"(found {magic!r})"
                )

        return DiskLayout(
            sector_size=SECTOR_SIZE,
            total_lba=total_lba,
            disk_guid=primary.disk_guid,
            partitions=tuple(partitions),
        )
    finally:
        os.close(fd)


def format_partition_line(part: PartitionSpec) -> str:
    """Format one human-readable line for ``check`` output."""
    return (
        f"{part.index}\t{str(part.type_guid).upper()}\t{part.name}\t"
        f"{part.first_lba}\t{part.last_lba}\t{part.size_bytes}"
    )


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m tools.rootimage.gptdisk",
        description="Build or verify a raw GPT disk image holding two APFS containers "
        "(iBootSystemContainer + Container).",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    build_p = subparsers.add_parser(
        "build",
        help="assemble an iSC container and a main APFS container into a raw GPT disk image",
    )
    build_p.add_argument(
        "--container",
        type=Path,
        required=True,
        metavar="SRC",
        help="path to the raw main APFS container image (partition 2)",
    )
    build_p.add_argument(
        "--isc",
        type=Path,
        required=True,
        metavar="ISC",
        help="path to the raw iBoot System Container APFS image (partition 1)",
    )
    build_p.add_argument(
        "--out",
        type=Path,
        required=True,
        metavar="OUT",
        help="path to the output raw GPT disk image (must not exist)",
    )
    build_p.add_argument(
        "--json",
        type=Path,
        default=None,
        metavar="J",
        help="write JSON layout report to J",
    )
    build_p.add_argument(
        "--seed",
        type=str,
        default=None,
        metavar="TEXT",
        help="derive deterministic disk and partition GUIDs from TEXT",
    )

    check_p = subparsers.add_parser(
        "check",
        help="verify MBR, primary/backup GPT headers and tables, and APFS NXSB signatures",
    )
    check_p.add_argument(
        "img",
        type=Path,
        metavar="IMG",
        help="path to the raw GPT disk image to verify",
    )
    check_p.add_argument(
        "--json",
        action="store_true",
        help="print verification summary as JSON",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    try:
        if args.command == "build":
            layout = build_disk(
                container=args.container,
                isc=args.isc,
                out=args.out,
                json_out=args.json,
                seed=args.seed,
            )
            for part in layout.partitions:
                print(format_partition_line(part))
            return 0

        if args.command == "check":
            layout = check_disk(args.img)
            if args.json:
                print(json.dumps(layout.to_dict(include_source=False), indent=2))
            else:
                for part in layout.partitions:
                    print(format_partition_line(part))
            return 0
    except (GptDiskError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
