"""A tiny APFS container, made block by block for the tests of ``tools.installer.apfs``.

One volume whose file system tree has a root and two leaves: enough for the way from the container
superblock to an inode. Written from Apple's *APFS Reference*; nothing here comes from an image.
"""

from __future__ import annotations

import struct
import uuid

from tools.installer.apfs import BLOCK, checksum

VOLUME_ID = uuid.UUID("11111111-2222-4333-8444-555555555555")
FOLDER, FILE, LAST = 2, 20, 30  # inode numbers; LAST is on the second leaf


def sealed(block: bytearray, oid: int = 0, xid: int = 5) -> bytes:
    struct.pack_into("<QQ", block, 8, oid, xid)
    struct.pack_into("<Q", block, 0, checksum(block))
    return bytes(block)


def node(entries: list[tuple[bytes, bytes]], *, root: bool, level: int = 0, fixed: bool = False):
    """A B-tree node: the table of contents, the keys going up, the values going down."""
    block = bytearray(BLOCK)
    size = 4 if fixed else 8
    toc = len(entries) * size
    flags = (1 if root else 0) | (2 if level == 0 else 0) | (4 if fixed else 0)
    struct.pack_into("<HHIHH", block, 32, flags, level, len(entries), 0, toc)
    keys, end = 56 + toc, BLOCK - (40 if root else 0)
    key_at = value_at = 0
    for index, (key, value) in enumerate(entries):
        value_at += len(value)
        block[keys + key_at : keys + key_at + len(key)] = key
        block[end - value_at : end - value_at + len(value)] = value
        if fixed:
            struct.pack_into("<HH", block, 56 + index * 4, key_at, value_at)
        else:
            place = (key_at, len(key), value_at, len(value))
            struct.pack_into("<HHHH", block, 56 + index * 8, *place)
        key_at += len(key)
    return block


def inode(parent: int, uid: int, gid: int, mode: int, flags: int) -> bytes:
    value = bytearray(92)
    struct.pack_into("<Q", value, 0, parent)
    struct.pack_into("<IIIH", value, 68, flags, uid, gid, mode)
    return bytes(value)


def record(number: int, kind: int, rest: bytes = b"") -> bytes:
    return struct.pack("<Q", number | kind << 60) + rest


def name(parent: int, text: str) -> bytes:
    raw = text.encode() + b"\0"
    return record(parent, 9, struct.pack("<I", len(raw)) + raw)


def container(*, encrypted: bool = False, volume_name: str = "Data") -> bytearray:
    """Blocks: 0 and 1-2 superblocks, 3 map, 4 its tree, 5 volume, 6 map, 7 its tree, 8-10 files."""
    blocks = [bytearray(BLOCK) for _ in range(16)]

    def superblock(xid: int) -> bytes:
        block = bytearray(BLOCK)
        block[32:36] = b"NXSB"
        struct.pack_into("<IQ", block, 36, BLOCK, len(blocks))
        block[72:88] = uuid.UUID(int=9).bytes
        struct.pack_into("<IIQ", block, 0x68, 2, 0, 1)
        struct.pack_into("<Q", block, 0xA0, 3)
        struct.pack_into("<IQ", block, 0xB4, 1, 1026)
        return sealed(block, 1, xid)

    blocks[0], blocks[1], blocks[2] = superblock(4), superblock(4), superblock(5)

    def omap(tree: int) -> bytes:
        block = bytearray(BLOCK)
        struct.pack_into("<Q", block, 0x30, tree)
        return sealed(block)

    def mapping(oid: int, xid: int, place: int, flags: int = 0) -> tuple[bytes, bytes]:
        return struct.pack("<QQ", oid, xid), struct.pack("<IIQ", flags, BLOCK, place)

    blocks[3], blocks[6] = omap(4), omap(7)
    # an older version of the volume (block 15, empty) must not be taken
    blocks[4] = sealed(node([mapping(1026, 3, 15), mapping(1026, 5, 5)], root=True, fixed=True))
    tree = [mapping(1028, 5, 8), mapping(1029, 5, 9), mapping(1030, 5, 10)]
    blocks[7] = sealed(node(tree, root=True, fixed=True))

    volume = bytearray(BLOCK)
    volume[32:36] = b"APSB"
    struct.pack_into("<QQ", volume, 0x80, 6, 1028)
    volume[0xF0:0x100] = VOLUME_ID.bytes
    struct.pack_into("<Q", volume, 0x108, 0 if encrypted else 1)
    text = volume_name.encode()
    volume[0x2C0 : 0x2C0 + len(text)] = text
    blocks[5] = sealed(volume, 1026)

    first = [
        (record(FOLDER, 3), inode(1, 501, 20, 0o40755, 0)),
        (name(FOLDER, "etc"), struct.pack("<QQH", FILE, 0, 4)),
        (record(FILE, 3), inode(FOLDER, 501, 20, 0o40700, 0x20)),
        (name(FILE, "passwd"), struct.pack("<QQH", LAST, 0, 8)),
    ]
    last = [(record(LAST, 3), inode(FILE, 501, 20, 0o100644, 0x20))]
    index = [
        (first[0][0], struct.pack("<Q", 1029)),
        (last[0][0], struct.pack("<Q", 1030)),
    ]
    blocks[8] = sealed(node(index, root=True, level=1), 1028)
    blocks[9] = sealed(node(first, root=False), 1029)
    blocks[10] = sealed(node(last, root=False), 1030)
    return bytearray(b"".join(blocks))
