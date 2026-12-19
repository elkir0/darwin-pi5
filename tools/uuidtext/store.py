"""The on-disk format of the unified log's format-string store (``uuidtext``).

macOS keeps the format strings of the unified log outside the log itself, in
``/private/var/db/uuidtext``: one file per image, named after the image's ``LC_UUID``, and one
file per dyld shared cache under ``dsc/``.  ``log show`` needs them to compose a firehose record
into a message; without them every line reads ``<compose failure [UUID]>``.

Two little-endian layouts live here (verified against macOS 27's own store and the public
reverse engineering of the format, e.g. Mandiant's macos-UnifiedLogs and libyal's dtformats):

Per-image file ``XX/YYYY...`` (32 upper-case hex digits of the UUID without dashes; the first
two digits are the directory name, the other 30 the file name)::

    u32 signature   0x66778899
    u32 major       2
    u32 minor       1
    u32 n_entries
    n_entries x { u32 range_start_offset; u32 entry_size }
    the entries' bytes, concatenated in entry order
    the image's path (a guest absolute path), UTF-8, NUL-terminated

``range_start_offset`` is the address of the data minus the vmaddr of the image's ``__TEXT``
segment (the Mach-O header); a firehose record stores a format string as that offset.

Shared-cache file ``dsc/<cache UUID>``::

    u32 signature   0x64736368
    u16 major       2
    u16 minor       0
    u32 n_ranges
    u32 n_uuids
    n_ranges x { u64 range_offset; u32 data_offset; u32 range_size; u64 uuid_index }  (24 bytes)
    n_uuids  x { u64 text_offset; u32 text_size; u8 uuid[16]; u32 path_offset }      (32 bytes)
    then the data: the ranges' bytes, then the images' paths (NUL-terminated)

``range_offset`` and ``text_offset`` are virtual addresses minus the cache's base address (the
address of the first mapping of the main cache file); ``data_offset`` and ``path_offset`` are
byte offsets in the dsc file; ``uuid_index`` indexes the UUID table.

Nothing of Apple's enters the repository: this module is pure code over bytes the caller reads.
"""

from __future__ import annotations

import struct
from collections.abc import Sequence
from dataclasses import dataclass

IMAGE_SIGNATURE = 0x66778899
IMAGE_MAJOR = 2
IMAGE_MINOR = 1
DSC_SIGNATURE = 0x64736368
DSC_MAJOR = 2
DSC_MINOR = 0

IMAGE_HEADER = struct.Struct("<IIII")  # signature, major, minor, n_entries: 16 bytes
IMAGE_ENTRY = struct.Struct("<II")  # range_start_offset, entry_size: 8 bytes
DSC_HEADER = struct.Struct("<IHHII")  # signature, major, minor, n_ranges, n_uuids: 16 bytes
DSC_RANGE = struct.Struct("<QIIQ")  # range_offset, data_offset, range_size, uuid_index: 24 bytes
DSC_UUID = struct.Struct("<QI16sI")  # text_offset, text_size, uuid, path_offset: 32 bytes


@dataclass(frozen=True)
class Lookup:
    """What :func:`resolve` finds at an offset: the string and the image that owns it."""

    text: str
    path: str
    uuid: bytes | None = None


@dataclass(frozen=True)
class ImageEntry:
    """One entry of a per-image file: where its bytes are and how long they are."""

    offset: int  # range_start_offset, relative to the image's __TEXT vmaddr
    size: int
    data_offset: int  # byte offset of the entry's bytes in the file


@dataclass(frozen=True)
class ImageFile:
    """A parsed per-image file."""

    major: int
    minor: int
    entries: tuple[ImageEntry, ...]
    path: str
    data: bytes


@dataclass(frozen=True)
class DscRange:
    """One string range of a cache image, at its absolute virtual address."""

    address: int
    data: bytes


@dataclass(frozen=True)
class DscImage:
    """One image of the shared cache, as :func:`build_dsc` takes it."""

    uuid: bytes  # the image's LC_UUID, 16 bytes
    text_address: int  # __TEXT vmaddr
    text_size: int  # __TEXT vmsize
    path: str
    ranges: tuple[DscRange, ...]


@dataclass(frozen=True)
class DscRangeEntry:
    """One range record of a parsed dsc file."""

    range_offset: int
    data_offset: int
    size: int
    uuid_index: int


@dataclass(frozen=True)
class DscUuidEntry:
    """One UUID descriptor of a parsed dsc file."""

    text_offset: int
    text_size: int
    uuid: bytes
    path_offset: int


@dataclass(frozen=True)
class DscFile:
    """A parsed shared-cache file."""

    major: int
    minor: int
    ranges: tuple[DscRangeEntry, ...]
    uuids: tuple[DscUuidEntry, ...]
    data: bytes


def uuid_hex(uuid: bytes) -> str:
    """The 32 upper-case hex digits of a UUID, as the store's file names use them."""
    if len(uuid) != 16:
        raise ValueError(f"a UUID is 16 bytes, got {len(uuid)}")
    return uuid.hex().upper()


def image_file_parts(hex_id: str) -> tuple[str, str]:
    """Split 32 UUID hex digits into the directory (2 digits) and the file name (30 digits)."""
    if len(hex_id) != 32 or any(char not in "0123456789ABCDEF" for char in hex_id):
        raise ValueError(f"expected 32 upper-case hex digits, got {hex_id!r}")
    return hex_id[:2], hex_id[2:]


def build_image_file(ranges: Sequence[tuple[int, bytes]], image_path: str) -> bytes:
    """Build one per-image file: the header, the entries, their bytes, then the path.

    ``ranges`` are ``(offset, bytes)`` pairs with the offset relative to the image's ``__TEXT``
    vmaddr; they are written sorted by offset.
    """
    ordered = sorted(ranges, key=lambda item: item[0])
    out = bytearray(IMAGE_HEADER.pack(IMAGE_SIGNATURE, IMAGE_MAJOR, IMAGE_MINOR, len(ordered)))
    payload = bytearray()
    for offset, blob in ordered:
        if not 0 <= offset <= 0xFFFFFFFF:
            raise ValueError(f"entry offset {offset:#x} does not fit a u32")
        if len(blob) > 0xFFFFFFFF:
            raise ValueError(f"entry of {len(blob):#x} bytes does not fit a u32")
        out += IMAGE_ENTRY.pack(offset, len(blob))
        payload += blob
    out += payload
    out += image_path.encode("utf-8") + b"\0"
    return bytes(out)


def parse_image_file(data: bytes) -> ImageFile:
    """Parse a per-image file, refusing any other signature."""
    if len(data) < IMAGE_HEADER.size:
        raise ValueError(f"per-image file of {len(data)} bytes is shorter than its header")
    signature, major, minor, n_entries = IMAGE_HEADER.unpack_from(data, 0)
    if signature != IMAGE_SIGNATURE:
        raise ValueError(f"per-image signature {signature:#x} is not {IMAGE_SIGNATURE:#x}")
    table_end = IMAGE_HEADER.size + n_entries * IMAGE_ENTRY.size
    if table_end > len(data):
        raise ValueError(f"per-image file declares {n_entries} entries past its {len(data)} bytes")
    entries: list[ImageEntry] = []
    cursor = IMAGE_HEADER.size
    data_cursor = table_end
    for _ in range(n_entries):
        offset, size = IMAGE_ENTRY.unpack_from(data, cursor)
        cursor += IMAGE_ENTRY.size
        if data_cursor + size > len(data):
            raise ValueError(f"per-image entry at {offset:#x} runs past the file")
        entries.append(ImageEntry(offset, size, data_cursor))
        data_cursor += size
    tail = data[data_cursor:]
    if b"\0" not in tail:
        raise ValueError("per-image file has no NUL-terminated path")
    return ImageFile(major, minor, tuple(entries), _cstring(tail, 0), data)


def resolve_image_file(store: ImageFile, offset: int) -> Lookup | None:
    """The NUL-terminated string at ``offset`` (relative to ``__TEXT``) and the image path."""
    for entry in store.entries:
        if entry.offset <= offset < entry.offset + entry.size:
            start = entry.data_offset + (offset - entry.offset)
            limit = entry.data_offset + entry.size
            return Lookup(_cstring(store.data, start, limit), store.path)
    return None


def build_dsc(cache_uuid: bytes, base_address: int, images: Sequence[DscImage]) -> bytes:
    """Build the shared-cache file of ``cache_uuid`` over ``images``.

    Ranges are written sorted by ``range_offset`` (address minus ``base_address``); the data
    area starts right after the two tables and holds the ranges' bytes, then the paths.
    """
    if len(cache_uuid) != 16:
        raise ValueError(f"the cache UUID is 16 bytes, got {len(cache_uuid)}")
    ranged: list[tuple[int, int, bytes]] = []
    for index, image in enumerate(images):
        if len(image.uuid) != 16:
            raise ValueError(f"image {image.path} has a {len(image.uuid)}-byte UUID")
        for item in image.ranges:
            ranged.append((item.address - base_address, index, item.data))
    ranged.sort(key=lambda item: (item[0], item[1]))
    n_ranges = len(ranged)
    n_uuids = len(images)
    data_start = DSC_HEADER.size + n_ranges * DSC_RANGE.size + n_uuids * DSC_UUID.size
    out = bytearray(DSC_HEADER.pack(DSC_SIGNATURE, DSC_MAJOR, DSC_MINOR, n_ranges, n_uuids))
    payload = bytearray()
    for range_offset, uuid_index, blob in ranged:
        out += DSC_RANGE.pack(range_offset, data_start + len(payload), len(blob), uuid_index)
        payload += blob
    for image in images:
        path_offset = data_start + len(payload)
        payload += image.path.encode("utf-8") + b"\0"
        out += DSC_UUID.pack(
            image.text_address - base_address, image.text_size, image.uuid, path_offset
        )
    out += payload
    return bytes(out)


def parse_dsc(data: bytes) -> DscFile:
    """Parse a shared-cache file, refusing any other signature."""
    if len(data) < DSC_HEADER.size:
        raise ValueError(f"dsc file of {len(data)} bytes is shorter than its header")
    signature, major, minor, n_ranges, n_uuids = DSC_HEADER.unpack_from(data, 0)
    if signature != DSC_SIGNATURE:
        raise ValueError(f"dsc signature {signature:#x} is not {DSC_SIGNATURE:#x}")
    ranges_end = DSC_HEADER.size + n_ranges * DSC_RANGE.size
    uuids_end = ranges_end + n_uuids * DSC_UUID.size
    if uuids_end > len(data):
        raise ValueError(f"dsc file declares {n_ranges} ranges and {n_uuids} uuids past its end")
    ranges: list[DscRangeEntry] = []
    for index in range(n_ranges):
        range_offset, data_offset, size, uuid_index = DSC_RANGE.unpack_from(
            data, DSC_HEADER.size + index * DSC_RANGE.size
        )
        if data_offset + size > len(data):
            raise ValueError(f"dsc range at {range_offset:#x} runs past the file")
        if uuid_index >= n_uuids:
            raise ValueError(f"dsc range at {range_offset:#x} names uuid {uuid_index} of {n_uuids}")
        ranges.append(DscRangeEntry(range_offset, data_offset, size, uuid_index))
    uuids: list[DscUuidEntry] = []
    for index in range(n_uuids):
        text_offset, text_size, uuid, path_offset = DSC_UUID.unpack_from(
            data, ranges_end + index * DSC_UUID.size
        )
        if path_offset >= len(data) or b"\0" not in data[path_offset:]:
            raise ValueError(f"dsc uuid {index} has no NUL-terminated path")
        uuids.append(DscUuidEntry(text_offset, text_size, bytes(uuid), path_offset))
    return DscFile(major, minor, tuple(ranges), tuple(uuids), data)


def resolve_dsc(store: DscFile, offset: int) -> Lookup | None:
    """The string at ``offset`` (relative to the cache base) and the owning image's path."""
    for entry in store.ranges:
        if entry.range_offset <= offset < entry.range_offset + entry.size:
            start = entry.data_offset + (offset - entry.range_offset)
            limit = entry.data_offset + entry.size
            image = store.uuids[entry.uuid_index]
            return Lookup(
                _cstring(store.data, start, limit),
                _cstring(store.data, image.path_offset),
                image.uuid,
            )
    return None


def resolve(store: ImageFile | DscFile, offset: int) -> Lookup | None:
    """Resolve an offset in either kind of store."""
    if isinstance(store, ImageFile):
        return resolve_image_file(store, offset)
    return resolve_dsc(store, offset)


def _cstring(data: bytes, offset: int, limit: int | None = None) -> str:
    """The NUL-terminated UTF-8 string at ``offset``, capped at ``limit`` when given."""
    end = data.find(b"\0", offset) if limit is None else data.find(b"\0", offset, limit)
    if end < 0:
        end = len(data) if limit is None else limit
    return data[offset:end].decode("utf-8", "replace")


__all__ = [
    "DSC_HEADER",
    "DSC_MAJOR",
    "DSC_MINOR",
    "DSC_RANGE",
    "DSC_SIGNATURE",
    "DSC_UUID",
    "IMAGE_ENTRY",
    "IMAGE_HEADER",
    "IMAGE_MAJOR",
    "IMAGE_MINOR",
    "IMAGE_SIGNATURE",
    "DscFile",
    "DscImage",
    "DscRange",
    "DscRangeEntry",
    "DscUuidEntry",
    "ImageEntry",
    "ImageFile",
    "Lookup",
    "build_dsc",
    "build_image_file",
    "image_file_parts",
    "parse_dsc",
    "parse_image_file",
    "resolve",
    "resolve_dsc",
    "resolve_image_file",
    "uuid_hex",
]
