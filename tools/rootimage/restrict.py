"""Set the SF_RESTRICTED flag (``chflags restricted``, SIP's own flag) in a root image, offline.

``chflags restricted`` needs root, and the recipe runs as a normal user on the Mac that writes
the image, so the flag cannot be set on a mounted volume.  The image is a raw case-sensitive
journaled HFS+ volume ("HFSX", signature ``HX``, version 5) with no partition map: its
volume header is at byte offset 1024 of the file.  The flag is therefore set by editing the
catalog file's records directly in the image file, while the image is detached.

Every file and folder record of the catalog carries an ``HFSPlusBSDInfo`` whose ``adminFlags``
byte is the high half of the BSD flags word (``(adminFlags << 16) | ownerFlags``); SF_RESTRICTED
(0x00080000) is bit 0x08 of ``adminFlags``.  Setting that one bit in place is all the flag is:
no date is touched and no checksum is recomputed (HFS+ has none on the catalog, and the journal
is required to be empty, so nothing replays over the edit).

    python -m tools.rootimage.restrict IMAGE --include /System --include /usr \
        --exclude /usr/local [--dry-run] [--list]

``--list`` is read-only and prints the paths that already carry the flag.  An entry is selected
when its guest path equals an include path or lies under one, and neither equals nor lies under
an exclude path (the exclude wins); the root folder itself is never touched.  Catalog names are
UTF-16BE, NFD-decomposed, and HFS+ stores a POSIX "/" in a name as ":" and a ":" as "/", so names
are swapped back and both sides are compared NFD-normalised (exact for HFSX, which is
case-sensitive).  Not supported: a catalog whose 8 header extents do not cover its size (the
extents-overflow B-tree), and a journaled volume whose journal is not empty.
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
import unicodedata
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field
from pathlib import Path

VOLUME_HEADER_OFFSET = 1024
SIGNATURE_HPLUS = 0x482B  # "H+"
SIGNATURE_HFSX = 0x4858  # "HX"
ATTRIBUTE_UNMOUNTED = 0x00000100  # cleanly unmounted
ATTRIBUTE_JOURNALED = 0x00002000
CATALOG_FORK_OFFSET = 272  # the catalog file's HFSPlusForkData, in the volume header
JOURNAL_IN_FS = 0x00008000  # JournalInfoBlock flag: the journal lives in this volume
JOURNAL_MAGIC = 0x4A4E4C78  # "JNLx", big-endian, at the start of the journal
SF_RESTRICTED = 0x00080000  # the BSD flag chflags calls "restricted"
ADMIN_FLAG_RESTRICTED = 0x08  # SF_RESTRICTED >> 16: the adminFlags bit
ROOT_PARENT_ID = 1  # kHFSRootParentID
ROOT_FOLDER_ID = 2  # kHFSRootFolderID
NODE_DESCRIPTOR_SIZE = 14
BT_HEADER_REC = NODE_DESCRIPTOR_SIZE  # the BTHeaderRec starts after the node descriptor
LEAF_NODE_KIND = -1
FOLDER_RECORD = 1
FILE_RECORD = 2
ID_OFFSET = 8  # the folderID/fileID, in the record data
ADMIN_FLAGS_OFFSET = 40  # adminFlags, in the record data (HFSPlusBSDInfo at data+32)


class RestrictError(Exception):
    """The image was not touched: it is not an HFS+ volume, or it cannot be edited safely."""


@dataclass
class RestrictReport:
    """What :func:`restrict_image` did (with ``dry_run``: what it would do)."""

    files: int  # file records newly flagged
    folders: int  # folder records newly flagged
    already: int  # records that already carried the flag
    skipped: int  # records not selected, and files whose parent chain cannot be resolved
    missing: list[str] = field(default_factory=list)  # include paths that matched nothing


@dataclass
class _Segment:
    """One catalog extent: catalog-relative [logical, logical + length) at file_offset."""

    logical: int
    file_offset: int
    length: int

    def file_offset_of(self, catalog_offset: int) -> int | None:
        if self.logical <= catalog_offset < self.logical + self.length:
            return self.file_offset + (catalog_offset - self.logical)
        return None


@dataclass
class _Volume:
    block_size: int
    attributes: int
    journal_info_block: int
    catalog_logical_size: int
    catalog_segments: list[_Segment]


@dataclass
class _Entry:
    """A catalog file or folder record with its guest path and its adminFlags byte."""

    path: str | None  # None when the parent chain cannot be resolved
    is_folder: bool
    admin_flags: int
    admin_flags_offset: int  # catalog-relative byte offset of the adminFlags byte


def _u16(data: bytes, offset: int) -> int:
    return struct.unpack_from(">H", data, offset)[0]


def _u32(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def _u64(data: bytes, offset: int) -> int:
    return struct.unpack_from(">Q", data, offset)[0]


def _i8(data: bytes, offset: int) -> int:
    return struct.unpack_from(">b", data, offset)[0]


def _read_exactly(handle, offset: int, size: int, what: str) -> bytes:
    handle.seek(offset)
    data = handle.read(size)
    if len(data) != size:
        raise RestrictError(f"{what}: truncated at byte {offset} (wanted {size} bytes)")
    return data


def _parse_volume(handle, image: Path) -> _Volume:
    """Read the volume header at byte 1024 and the catalog file's extents."""
    file_size = os.fstat(handle.fileno()).st_size
    header = _read_exactly(handle, VOLUME_HEADER_OFFSET, 512, f"{image}: volume header")
    signature = _u16(header, 0)
    if signature not in (SIGNATURE_HPLUS, SIGNATURE_HFSX):
        raise RestrictError(
            f"{image}: signature {signature:#06x} at byte {VOLUME_HEADER_OFFSET} "
            "is not HFS+ ('H+'/'HX')"
        )
    version = _u16(header, 2)
    if version not in (4, 5):
        raise RestrictError(f"{image}: HFS+ version {version} is not 4 or 5")
    block_size = _u32(header, 40)
    if block_size < 512 or block_size & (block_size - 1):
        raise RestrictError(f"{image}: block size {block_size} is not a power of two >= 512")
    fork = header[CATALOG_FORK_OFFSET : CATALOG_FORK_OFFSET + 80]
    logical_size = _u64(fork, 0)
    total_blocks = _u32(fork, 12)
    extents = [struct.unpack_from(">II", fork, 16 + 8 * index) for index in range(8)]
    covered = sum(count for _start, count in extents)
    if total_blocks and covered < total_blocks:
        raise RestrictError(
            f"extents overflow not supported: the catalog's 8 header extents cover "
            f"{covered} of its {total_blocks} blocks"
        )
    segments: list[_Segment] = []
    logical = 0
    for start, count in extents:
        if count == 0:
            continue
        file_offset = start * block_size
        if file_offset + count * block_size > file_size:
            raise RestrictError(
                f"{image}: catalog extent (block {start}, {count} blocks) lies outside the file"
            )
        segments.append(_Segment(logical, file_offset, count * block_size))
        logical += count * block_size
    if logical_size == 0 or not segments:
        raise RestrictError(f"{image}: the catalog file is empty")
    if logical_size > logical:
        raise RestrictError(
            f"{image}: catalog logical size {logical_size} exceeds its extents ({logical} bytes)"
        )
    return _Volume(block_size, _u32(header, 4), _u32(header, 12), logical_size, segments)


def _check_journal(handle, volume: _Volume, image: Path) -> None:
    """Refuse a journaled volume whose journal is not empty: it would replay over our edit."""
    if not volume.attributes & ATTRIBUTE_JOURNALED or volume.journal_info_block == 0:
        return
    info = _read_exactly(
        handle,
        volume.journal_info_block * volume.block_size,
        28,
        f"{image}: journal info block",
    )
    if not _u32(info, 0) & JOURNAL_IN_FS:
        return  # need-init, or the journal is on another device: nothing in this file
    offset = _u64(info, 12)
    if offset == 0:
        return
    header = _read_exactly(handle, offset, 44, f"{image}: journal header")
    magic = _u32(header, 0)
    if magic != JOURNAL_MAGIC:
        raise RestrictError(
            f"{image}: journal header at byte {offset} has magic {magic:#010x}, not 'JNLx'"
        )
    start, end = _u64(header, 8), _u64(header, 16)
    if start != end:
        raise RestrictError(
            f"{image}: the journal is not empty (start {start}, end {end}); "
            "unmount the volume cleanly before restricting it"
        )


def _read_catalog(handle, volume: _Volume, image: Path) -> bytes:
    """Read the whole catalog file, extent by extent, into memory."""
    catalog = bytearray(volume.catalog_logical_size)
    for segment in volume.catalog_segments:
        wanted = min(segment.length, len(catalog) - segment.logical)
        if wanted <= 0:
            continue
        handle.seek(segment.file_offset)
        data = handle.read(wanted)
        if len(data) != wanted:
            raise RestrictError(
                f"{image}: catalog extent at byte {segment.file_offset} is truncated"
            )
        catalog[segment.logical : segment.logical + wanted] = data
    return bytes(catalog)


def _parse_record(record: bytes, where: str) -> tuple[int, int, str, int, int, int]:
    """Parse one catalog record into (type, parentID, name, id, adminFlags, adminFlags offset)."""
    if len(record) < 8:
        raise RestrictError(f"{where}: record is truncated")
    key_length = _u16(record, 0)
    if key_length < 6 or 2 + key_length > len(record):
        raise RestrictError(f"{where}: key length {key_length} does not fit the record")
    parent_id = _u32(record, 2)
    name_length = _u16(record, 6)
    if 8 + 2 * name_length > 2 + key_length:
        raise RestrictError(f"{where}: name of {name_length} code units does not fit the key")
    try:
        name = record[8 : 8 + 2 * name_length].decode("utf-16-be")
    except UnicodeDecodeError as error:
        raise RestrictError(f"{where}: catalog name is not valid UTF-16BE: {error}") from error
    data_offset = (key_length + 2 + 1) & ~1  # the key is padded to an even offset
    if data_offset + 2 > len(record):
        raise RestrictError(f"{where}: record data is truncated")
    record_type = _u16(record, data_offset)
    if record_type in (FOLDER_RECORD, FILE_RECORD):
        # only file and folder records carry an HFSPlusBSDInfo; thread records (3, 4) do not
        if data_offset + ADMIN_FLAGS_OFFSET >= len(record):
            raise RestrictError(f"{where}: record data is truncated")
        record_id = _u32(record, data_offset + ID_OFFSET)
        admin_flags = record[data_offset + ADMIN_FLAGS_OFFSET]
        admin_offset = data_offset + ADMIN_FLAGS_OFFSET
    else:
        record_id = _u32(record, data_offset + ID_OFFSET) if data_offset + 12 <= len(record) else 0
        admin_flags, admin_offset = 0, 0
    return record_type, parent_id, name, record_id, admin_flags, admin_offset


def _walk_catalog(catalog: bytes, image: Path) -> list[tuple[int, int, str, int, int, int]]:
    """Walk the catalog B-tree's leaf chain and return every record, parsed."""
    if len(catalog) < BT_HEADER_REC + 34:
        raise RestrictError(f"{image}: catalog is too small for a header node")
    node_size = _u16(catalog, BT_HEADER_REC + 18)
    total_nodes = _u32(catalog, BT_HEADER_REC + 22)
    first_leaf = _u32(catalog, BT_HEADER_REC + 10)
    if node_size < 512 or node_size & (node_size - 1) or node_size > len(catalog):
        raise RestrictError(
            f"{image}: catalog node size {node_size} is not a power of two in the file"
        )
    if total_nodes == 0 or total_nodes * node_size > len(catalog):
        raise RestrictError(f"{image}: catalog claims {total_nodes} nodes of {node_size} bytes")
    records: list[tuple[int, int, str, int, int, int]] = []
    node = first_leaf
    seen: set[int] = set()
    while node:
        if node in seen or node >= total_nodes:
            raise RestrictError(f"{image}: broken leaf chain at node {node}")
        seen.add(node)
        base = node * node_size
        descriptor = catalog[base : base + NODE_DESCRIPTOR_SIZE]
        f_link = _u32(descriptor, 0)
        kind = _i8(descriptor, 8)
        num_records = _u16(descriptor, 10)
        if kind != LEAF_NODE_KIND:
            raise RestrictError(f"{image}: node {node} in the leaf chain has kind {kind}")
        if NODE_DESCRIPTOR_SIZE + 2 * num_records > node_size:
            raise RestrictError(f"{image}: node {node} claims {num_records} records")
        offsets = [
            _u16(catalog, base + node_size - 2 * (index + 1)) for index in range(num_records)
        ]
        for index, offset in enumerate(offsets):
            end = offsets[index + 1] if index + 1 < len(offsets) else node_size - 2 * num_records
            if not NODE_DESCRIPTOR_SIZE <= offset < end:
                raise RestrictError(f"{image}: node {node} record {index} has offset {offset}")
            where = f"{image}: node {node} record {index}"
            record_type, parent_id, name, record_id, admin, admin_offset = _parse_record(
                catalog[base + offset : base + end], where
            )
            records.append(
                (record_type, parent_id, name, record_id, admin, base + offset + admin_offset)
            )
        node = f_link
    return records


def _posix_name(name: str) -> str:
    """The guest (POSIX) name of a decoded catalog name.

    HFS+ stores a POSIX "/" in a file name as ":" and a POSIX ":" as "/", so the two characters
    are swapped back.  A well-formed name has no "/" left after the swap (a POSIX name is a
    single component); that case is not special-cased.
    """
    return name.replace(":", "\x00").replace("/", ":").replace("\x00", "/")


def _nfd(text: str) -> str:
    return unicodedata.normalize("NFD", text)


def _build_entries(catalog: bytes, image: Path) -> list[_Entry]:
    """Resolve every catalog record to its guest path (files and folders, root excluded)."""
    raw = _walk_catalog(catalog, image)
    folders: dict[int, tuple[int, str]] = {}
    for record_type, parent_id, name, record_id, _admin, _offset in raw:
        if record_type == FOLDER_RECORD and record_id != ROOT_FOLDER_ID:
            folders[record_id] = (parent_id, name)

    def folder_path(folder_id: int) -> str | None:
        parts: list[str] = []
        seen: set[int] = set()
        current = folder_id
        while current not in (ROOT_FOLDER_ID, ROOT_PARENT_ID):
            if current in seen or current not in folders:
                return None
            seen.add(current)
            parent_id, name = folders[current]
            parts.append(_posix_name(name))
            current = parent_id
        return "/" + "/".join(reversed(parts)) if parts else ""

    entries: list[_Entry] = []
    for record_type, parent_id, name, record_id, admin, admin_offset in raw:
        if record_type not in (FOLDER_RECORD, FILE_RECORD):
            continue  # thread records (3, 4) carry no path of their own
        if record_type == FOLDER_RECORD and record_id == ROOT_FOLDER_ID:
            continue  # the root folder itself is never touched
        base = folder_path(parent_id)
        path = None if base is None else _nfd(base + "/" + _posix_name(name))
        entries.append(_Entry(path, record_type == FOLDER_RECORD, admin, admin_offset))
    return entries


def _scan(image: Path) -> tuple[list[_Entry], list[_Segment]]:
    """Read a detached HFS+ image's catalog and resolve every record's guest path."""
    if not image.is_file():
        raise RestrictError(f"{image}: not a file")
    with image.open("rb") as handle:
        volume = _parse_volume(handle, image)
        _check_journal(handle, volume, image)
        catalog = _read_catalog(handle, volume, image)
    return _build_entries(catalog, image), volume.catalog_segments


def _catalog_to_file(segments: Sequence[_Segment], catalog_offset: int, image: Path) -> int:
    for segment in segments:
        file_offset = segment.file_offset_of(catalog_offset)
        if file_offset is not None:
            return file_offset
    raise RestrictError(f"{image}: catalog offset {catalog_offset} lies outside the extents")


def _normalise(path: str) -> str:
    """NFD-normalise an absolute guest path and drop a trailing "/" ("/" itself stays "/")."""
    if not path.startswith("/"):
        raise RestrictError(f"guest path {path!r} is not absolute")
    normalised = _nfd(path)
    if len(normalised) > 1:
        normalised = normalised.rstrip("/") or "/"
    return normalised


def _unique(paths: Iterable[str]) -> list[str]:
    unique: list[str] = []
    for path in paths:
        if path not in unique:
            unique.append(path)
    return unique


def _covers(prefix: str, path: str) -> bool:
    """True when ``path`` equals ``prefix`` or lies under it (both normalised; "/" covers all)."""
    if prefix == "/":
        return path.startswith("/")
    return path == prefix or path.startswith(prefix + "/")


def _selected(path: str, includes: Sequence[str], excludes: Sequence[str]) -> bool:
    if any(_covers(exclude, path) for exclude in excludes):
        return False  # the exclude wins
    return any(_covers(include, path) for include in includes)


def restrict_image(
    image: Path,
    include: Sequence[str],
    exclude: Sequence[str] = (),
    *,
    dry_run: bool = False,
) -> RestrictReport:
    """Set SF_RESTRICTED on every catalog record selected by ``include``/``exclude`` in ``image``.

    Both files and folders are flagged, like ``chflags -R restricted``.  All patches are computed
    first and applied in one pass afterwards, so a failure leaves the image untouched; running
    again reports every entry as ``already``.  With ``dry_run`` nothing is written.
    """
    includes = _unique(_normalise(path) for path in include)
    excludes = _unique(_normalise(path) for path in exclude)
    entries, segments = _scan(image)
    report = RestrictReport(files=0, folders=0, already=0, skipped=0)
    patches: list[tuple[int, int]] = []  # (file offset, new adminFlags byte)
    matched: set[str] = set()
    for entry in entries:
        if entry.path is None or not _selected(entry.path, includes, excludes):
            report.skipped += 1
            continue
        for include_path in includes:
            if _covers(include_path, entry.path):
                matched.add(include_path)
        if entry.admin_flags & ADMIN_FLAG_RESTRICTED:
            report.already += 1
            continue
        file_offset = _catalog_to_file(segments, entry.admin_flags_offset, image)
        patches.append((file_offset, entry.admin_flags | ADMIN_FLAG_RESTRICTED))
        if entry.is_folder:
            report.folders += 1
        else:
            report.files += 1
    report.missing = [include_path for include_path in includes if include_path not in matched]
    if patches and not dry_run:
        with image.open("r+b") as handle:
            for offset, byte in patches:
                handle.seek(offset)
                handle.write(bytes([byte]))
            handle.flush()
            os.fsync(handle.fileno())
    return report


def list_restricted(image: Path) -> set[str]:
    """The guest paths of ``image``'s records that already carry SF_RESTRICTED (read-only)."""
    entries, _segments = _scan(image)
    return {
        entry.path
        for entry in entries
        if entry.path is not None and entry.admin_flags & ADMIN_FLAG_RESTRICTED
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.restrict",
        description="Set the SF_RESTRICTED flag ('chflags restricted') in a detached HFS+ image.",
    )
    parser.add_argument("image", type=Path, help="the raw HFS+ volume image, not attached")
    parser.add_argument(
        "--include",
        action="append",
        default=[],
        metavar="PATH",
        help="absolute guest path to flag, with everything under it (repeatable)",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        metavar="PATH",
        help="absolute guest path to leave alone; wins over --include (repeatable)",
    )
    parser.add_argument("--dry-run", action="store_true", help="report only; write nothing")
    parser.add_argument(
        "--list", action="store_true", help="list the paths that already carry the flag and exit"
    )
    args = parser.parse_args(argv)
    try:
        if args.list:
            for path in sorted(list_restricted(args.image)):
                print(path)
            return 0
        if not args.include:
            parser.error("--include is required unless --list is given")
        report = restrict_image(args.image, args.include, args.exclude, dry_run=args.dry_run)
    except (RestrictError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"files:   {report.files} newly flagged restricted")
    print(f"folders: {report.folders} newly flagged restricted")
    print(f"already restricted: {report.already}")
    print(f"skipped (not selected): {report.skipped}")
    if report.missing:
        print("missing includes: " + ", ".join(report.missing))
    if args.dry_run:
        print("dry run: nothing was written")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
