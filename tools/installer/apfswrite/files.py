"""A file of a volume on its way in or out, and a folder of a volume read into that form.

Ported from Project Malum's ``apfs_files.py``
(https://github.com/Cam396/ProjectMalum, commit ``add7cab``), MIT, Copyright (c) 2026 cam396.
Changed here: the date of a new file is given by the caller, never taken from the clock, so that
the same inputs give the same bytes; ``load`` reads through a file object; the path helper of the
original is not here (``tools.installer.offline`` has the methods the installer calls).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct
import zlib
from collections.abc import Iterator

from tools.installer import lzfse
from tools.installer.apfswrite import read
from tools.installer.apfswrite.read import (
    BLOCK,
    DIR_ENTRY,
    FILE_EXTENT,
    FILE_INFO,
    ID_MASK,
    INODE,
    LENGTH_MASK,
    ROOT_DIR,
    SIBLING,
    SIBLING_MAP,
    STREAM_ID,
    XATTR,
    ReadError,
    Volume,
    name_field,
    read_xfields,
)

IFMT, IFDIR, IFREG, IFLNK = 0o170000, 0o040000, 0o100000, 0o120000
# j_inode_flags
SPARSE, HAS_FORK, NO_FORK, HAS_SIZE = 0x200, 0x4000, 0x8000, 0x40000
UF_COMPRESSED = 0x20
UF_NODUMP = 0x1  # on root and private-dir, as newfs_apfs writes them
FINDER_INFO = 0x100  # j_inode_flags: the inode has a com.apple.FinderInfo attribute
XF_NAME, XF_STREAM, XF_SPARSE = 4, 8, 13  # INO_EXT_TYPE_*
FINDER_INFO_NAME = b"com.apple.FinderInfo\0"
COMPRESSION, FORK, SECURITY = (
    b"com.apple.decmpfs\0",
    b"com.apple.ResourceFork\0",
    b"com.apple.system.Security\0",
)
IN_STREAM, IN_RECORD = 1, 2  # j_xattr_flags
XATTR_INLINE_MAX = 3804  # above this, macOS keeps an attribute's value in a stream of its own
STREAM_FLAG = 0x10  # j_xattr_flags of a named attribute kept in a stream, as macOS writes it
Source = tuple["read.Container", int, int]  # (container, first block, length in bytes)


class Stream:
    """The contents of a file or of a large attribute.

    ``extents``: ``[(offset, length, block)]``, blocks of the new container, block 0 for a hole. Or
    None: ``chunks``, ``[(offset, bytes or (container, block, length))]``, still have to be copied
    into it. A large content is never held whole in memory: it is a reference to blocks of the
    source image, and the writer streams it.
    """

    __slots__ = ("size", "extents", "chunks")

    def __init__(self, size: int, extents: list | None = None, chunks: list | None = None) -> None:
        self.size, self.extents, self.chunks = size, extents, chunks

    def read(self) -> bytes:
        """The whole content; for small ones only."""
        if self.extents is not None:
            raise ReadError("contents that are already in the new container can't be read here")
        data = bytearray(self.size + BLOCK)
        for offset, source in self.chunks:
            piece = (
                source
                if isinstance(source, bytes)
                else source[0].read(source[1], source[2] // BLOCK)
            )
            data[offset : offset + len(piece)] = piece
        return bytes(data[: self.size])


class File:
    """An inode with its attributes. ``children`` is ``{name with NUL: (File, time added)}`` for a
    directory, else None."""

    __slots__ = (
        "mode",
        "uid",
        "gid",
        "bsd_flags",
        "times",
        "flags",
        "protection",
        "generation",
        "plain_size",
        "xattrs",
        "data",
        "children",
        "extra",
    )

    def __init__(self, mode: int, data: bytes | None = None, now: int = 0) -> None:
        self.mode, self.uid, self.gid, self.bsd_flags = mode, 0, 0, 0
        self.times = (now,) * 4  # created, contents changed, inode changed, accessed
        self.flags, self.protection, self.generation, self.plain_size = NO_FORK, 0, 1, 0
        self.xattrs: dict[bytes, tuple[int, bytes | Stream]] = {}  # {name with NUL: (flags, value)}
        self.data = Stream(len(data), chunks=[(0, data)]) if data else None
        self.children: dict[bytes, tuple[File, int]] | None = {} if mode & IFMT == IFDIR else None
        self.extra: list[tuple[int, int, bytes]] = []  # extended fields that are copied as they are

    def copy(self) -> File:
        """A copy of the file or of the whole tree; hard links become files of their own."""
        new = File(self.mode)
        for name in File.__slots__:
            setattr(new, name, getattr(self, name))
        new.xattrs = {name: (flags, _again(value)) for name, (flags, value) in self.xattrs.items()}
        new.data = _again(self.data)
        if self.children is not None:
            new.children = {
                name: (child.copy(), added) for name, (child, added) in self.children.items()
            }
        return new

    def contents(self) -> bytes:
        if self.bsd_flags & UF_COMPRESSED:
            return self._expanded()
        return self.data.read() if self.data else b""

    def _expanded(self) -> bytes:
        """The content of a file that macOS keeps compressed (``com.apple.decmpfs``): most of the
        System volume is. Read for what the installer needs of it; a copy keeps it as it is.

        The attribute says the kind and the size. An odd kind has its bytes behind these sixteen,
        an even one in the resource fork, in pieces of 64 KiB behind a table of their places.
        """
        header = _whole(self.xattrs[COMPRESSION][1])
        magic, kind, size = struct.unpack_from("<4sIQ", header)
        if magic != b"fpmc" or kind not in (3, 4, 7, 8, 9, 11, 12) or size > EXPANDED_MAX:
            raise ReadError(f"a compressed file of kind {kind}, {size} bytes, is not read here")
        if kind == 9:  # not compressed at all: a mark of one byte, then the content
            if len(header) != 17 + size:
                raise ReadError(f"a stored file has {len(header) - 17} bytes, not {size}")
            return header[17:]
        if kind % 2:
            pieces = [header[16:]]
        else:
            fork = _whole(self.xattrs[FORK][1])
            pieces = _zlib_pieces(fork) if kind == 4 else _pieces(fork, size)
        data, method = bytearray(), {3: "zlib", 4: "zlib", 7: "lzvn", 8: "lzvn"}.get(kind, "lzfse")
        for piece in pieces:
            data += _expand(piece, min(PIECE, size - len(data)), method)
        if len(data) != size:
            raise ReadError(f"a compressed file gives {len(data)} bytes, not the {size} it says")
        return bytes(data)

    def replace(self, data: bytes, now: int = 0) -> None:
        self.xattrs.pop(COMPRESSION, None)
        self.xattrs.pop(FORK, None)
        self.bsd_flags &= ~UF_COMPRESSED
        self.flags = self.flags & ~(SPARSE | HAS_FORK | HAS_SIZE) | NO_FORK
        self.plain_size = 0
        self.data = Stream(len(data), chunks=[(0, bytes(data))]) if data else None
        self.times = (self.times[0], now, now, now)


PIECE = 1 << 16
EXPANDED_MAX = 64 << 20  # what is held in memory at once


def _whole(value: bytes | Stream) -> bytes:
    return value if isinstance(value, bytes) else value.read()


def _pieces(fork: bytes, size: int) -> list[bytes]:
    """LZVN and LZFSE: the fork begins with the place of each piece, and of the end."""
    count = -(-size // PIECE)
    places = struct.unpack_from(f"<{count + 1}I", fork)
    if places[0] != 4 * (count + 1) or list(places) != sorted(places) or places[-1] > len(fork):
        raise ReadError("the pieces of a compressed file are not where it says")
    return [fork[start:end] for start, end in zip(places, places[1:], strict=False)]


def _zlib_pieces(fork: bytes) -> list[bytes]:
    """zlib: a resource fork of Apple's, whose data has the count, then place and length of each."""
    start = struct.unpack_from(">I", fork)[0] + 4
    count = struct.unpack_from("<I", fork, start)[0]
    table = [struct.unpack_from("<II", fork, start + 4 + 8 * index) for index in range(count)]
    return [fork[start + place : start + place + length] for place, length in table]


def _expand(piece: bytes, size: int, method: str) -> bytes:
    """One piece; the first byte marks one that is stored as it is."""
    if method == "zlib":
        return piece[1:] if piece[:1] == b"\xff" else zlib.decompress(piece)
    if method == "lzvn":
        return piece[1:] if piece[:1] == b"\x06" else lzfse.decode_lzvn(piece, size)
    return piece[1:] if piece[:1] == b"\xff" else lzfse.decode(piece, size)


def _again(value: bytes | Stream) -> bytes | Stream:
    if not isinstance(value, Stream):
        return value
    if value.chunks is None:
        raise ReadError("contents that are already in the new container can't be copied")
    return Stream(value.size, chunks=value.chunks)


def _below(volume: Volume, top: int) -> Iterator[tuple[bytes, bytes]]:
    """All records of a directory and of everything in it."""
    waiting, seen = [top], {top}
    while waiting:
        for key, value in volume.records_of(waiting.pop()):
            yield key, value
            kind = key[7] >> 4
            if kind == DIR_ENTRY:
                oid = struct.unpack_from("<Q", value)[0]
                if oid not in seen:
                    seen.add(oid)
                    waiting.append(oid)
            elif kind == XATTR and value[0] & IN_STREAM:
                yield from volume.records_of(struct.unpack_from("<Q", value, 4)[0])


INODE_VALUE = struct.Struct("<QQQQQQQiIIIIIHHQ")


def load(volume: Volume, top: int = ROOT_DIR, move: object = None) -> File:
    """The directory ``top`` of a volume as a :class:`File` tree.

    ``move(block)`` says where a block of the volume is in the new container, for a volume whose
    container was copied into it as a whole: the contents then are references, nothing is copied.
    Without it the contents are read from the volume when they are written.
    """
    files: dict[int, File] = {}
    streams: list = []
    names: list = []
    extents = volume.sealed_extents() if volume.sealed else {}
    for key, value in volume.records() if top == ROOT_DIR else _below(volume, top):
        head = struct.unpack_from("<Q", key)[0]
        oid, kind = head & ID_MASK, head >> 60
        if kind == INODE:
            (
                _,
                private_id,
                *times,
                flags,
                _,
                protection,
                generation,
                bsd_flags,
                uid,
                gid,
                mode,
                _,
                plain_size,
            ) = INODE_VALUE.unpack_from(value)
            file = files[oid] = File(mode)
            file.times, file.flags, file.protection, file.generation = (
                tuple(times),
                flags,
                protection,
                generation,
            )
            file.bsd_flags, file.uid, file.gid, file.plain_size = bsd_flags, uid, gid, plain_size
            for field, field_flags, data in read_xfields(value[92:]):
                if field == XF_STREAM:
                    streams.append((file, None, 0, private_id, struct.unpack_from("<Q", data)[0]))
                elif field not in (XF_NAME, XF_SPARSE):
                    file.extra.append((field, field_flags, data))
        elif kind == XATTR:
            flags, length = struct.unpack_from("<HH", value)
            name = bytes(key[10:])
            if flags & IN_STREAM:
                # the record: flags(2) length(2) then the stream's object id and its size
                streams.append((files[oid], name, flags, *struct.unpack_from("<QQ", value, 4)))
            else:
                files[oid].xattrs[name] = (flags, bytes(value[4 : 4 + length]))
        elif kind == FILE_EXTENT:
            length, block, crypto = struct.unpack_from("<QQQ", value)
            if crypto:
                raise ReadError("an encrypted file")
            extents.setdefault(oid, []).append(
                (struct.unpack_from("<Q", key, 8)[0], length & LENGTH_MASK, block)
            )
        elif kind == DIR_ENTRY:
            name = bytes(key[12:])
            if struct.unpack_from("<I", key, 8)[0] != name_field(name, volume.fold):
                raise ReadError(f"the hash of the name {name!r} isn't the one APFS uses")
            target, added = struct.unpack_from("<QQ", value)
            names.append((oid, name, target, added))
        elif kind not in (SIBLING, STREAM_ID, SIBLING_MAP, FILE_INFO):
            raise ReadError(f"unexpected record type {kind}")
    for file, name, flags, oid, size in streams:
        found = extents.get(oid, [])
        if sum(length for _, length, _ in found) < size:
            raise ReadError("a file is shorter than its size")
        if move:
            stream = Stream(
                size,
                [(offset, length, move(block) if block else 0) for offset, length, block in found],
            )
        else:
            stream = Stream(
                size,
                chunks=[
                    (offset, (volume.container, block, length))
                    for offset, length, block in found
                    if block
                ],
            )
        if name:
            file.xattrs[name] = (flags, stream)
        else:
            file.data = stream
    for parent, name, target, added in names:
        if parent >= ROOT_DIR:
            files[parent].children[name] = (files[target], added)  # type: ignore[index]
    return files[top]


__all__ = [
    "BLOCK",
    "COMPRESSION",
    "FORK",
    "File",
    "IFDIR",
    "IFLNK",
    "IFMT",
    "IFREG",
    "IN_STREAM",
    "IN_RECORD",
    "NO_FORK",
    "SECURITY",
    "SPARSE",
    "Stream",
    "STREAM_FLAG",
    "UF_COMPRESSED",
    "FINDER_INFO",
    "FINDER_INFO_NAME",
    "UF_NODUMP",
    "XATTR_INLINE_MAX",
    "XF_NAME",
    "XF_SPARSE",
    "XF_STREAM",
    "load",
]
