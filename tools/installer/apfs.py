"""Read the metadata of an APFS container in a file, and correct a few fields of it in place.

A Mac lets a user attach a disk image, add volumes to it and copy files into them, all without
root. Five things it does not let them do, and a disk of macOS needs each:

- the role ``xART`` of a volume (``diskutil`` has no such word for a user);
- one volume *group* for System and Data (``diskutil`` refuses it on the unsealed System volume of a
  restore image, error -69624);
- the owner of a file other than the user;
- the flags of the super-user: ``restricted``, ``sunlnk``;
- another UUID for a container and for a volume (``apfs.util -s`` wants an administrator): without
  it two copies of one image are one disk to macOS.

All five are fields of a fixed size, in blocks of 4,096 bytes that carry their own checksum. So
they are written here, in the file, once nothing has the image attached, and Apple's ``fsck_apfs``
is asked afterwards whether the container is sound. No block is allocated, moved or freed.

What is read: the newest valid container superblock (``NXSB``) of the checkpoint area, the
container's object map, each volume's superblock (``APSB``), its object map and its file system
tree. The offsets are those of Apple's *Apple File System Reference*; the ones of the role, of the
volume group and of the inode record were also compared with images that macOS's own calls had
changed. The way to the live volume superblock follows Project Malum's ``apfs_isc.py`` (MIT,
Copyright (c) 2026 cam396).

An encrypted or sealed volume is refused. The file must be a regular file, never a drive.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import os
import stat
import struct
import uuid
from collections.abc import Iterator, Mapping
from dataclasses import dataclass
from operator import mul
from pathlib import Path
from typing import BinaryIO

from tools.installer.common import EXIT_CHECK, InstallError

BLOCK = 4096
WORDS = (BLOCK - 8) // 4
_WORDS = struct.Struct(f"<{WORDS}I")
_WEIGHTS = tuple(range(WORDS, 0, -1))
_MODULUS = 0xFFFFFFFF

NX_MAGIC = b"NXSB"
VOLUME_MAGIC = b"APSB"

NODE_ROOT, NODE_FIXED = 0x1, 0x4
NODE_HEADER, NODE_FOOTER = 56, 40
OMAP_DELETED = 0x1

RECORD_INODE, RECORD_NAME = 3, 9
ROOT_FOLDER = 2
OBJECT_ID_MASK = (1 << 60) - 1

ROLE_NONE, ROLE_SYSTEM, ROLE_PREBOOT, ROLE_VM = 0x0, 0x1, 0x10, 0x8
ROLE_DATA, ROLE_XART, ROLE_HARDWARE = 0x40, 0x100, 0x140
ROLE_NAMES = {
    ROLE_NONE: "none",
    ROLE_SYSTEM: "System",
    ROLE_VM: "VM",
    ROLE_PREBOOT: "Preboot",
    ROLE_DATA: "Data",
    ROLE_XART: "xART",
    ROLE_HARDWARE: "Hardware",
}

UNENCRYPTED = 0x1  # apfs_fs_flags
SEALED = 0x20  # apfs_incompatible_features

# in a container superblock: its UUID, and the place of its keybag (first block, count)
_NX_UUID, _NX_KEYBAG = slice(0x48, 0x58), 0x510

# offsets in a volume superblock
_INCOMPATIBLE, _OMAP, _ROOT_TREE = 0x38, 0x80, 0x88
_UUID, _FS_FLAGS, _NAME, _ROLE, _GROUP = 0xF0, 0x108, 0x2C0, 0x3C4, 0x3F0

# offsets in an inode record's value (j_inode_val_t)
_FLAGS, _OWNER, _GROUP_ID, _MODE = 68, 72, 76, 80
_INODE_SIZE = 92

UF_COMPRESSED = 0x20
SF_RESTRICTED = 0x80000


class ApfsError(InstallError):
    """The image is not one that this module can read or change."""

    def __init__(self, message: str) -> None:
        super().__init__(message, code=EXIT_CHECK)


def checksum(block: bytes | bytearray) -> int:
    """APFS's Fletcher-64 of a block, its first 8 bytes left out."""
    words = _WORDS.unpack_from(block, 8)
    sum1 = sum(words) % _MODULUS
    sum2 = sum(map(mul, words, _WEIGHTS)) % _MODULUS
    low = _MODULUS - ((sum1 + sum2) % _MODULUS)
    high = _MODULUS - ((sum1 + low) % _MODULUS)
    return (high << 32) | low


@dataclass(frozen=True)
class Inode:
    """What an inode record says of who owns a file, and of its flags."""

    uid: int
    gid: int
    mode: int  # the type bits included, as in st_mode
    flags: int


@dataclass(frozen=True)
class InodeEdit:
    """The new owner, permission bits and flags of one inode. The file's type is kept."""

    uid: int
    gid: int
    mode: int
    flags: int


class Container:
    """An APFS container that begins at byte ``base`` of a file."""

    def __init__(self, handle: BinaryIO, base: int = 0) -> None:
        self.handle = handle
        self.base = base
        self._cache: dict[int, bytes] = {}
        first = self.read(0, check=False)
        if first[32:36] != NX_MAGIC:
            raise ApfsError("no APFS container there")
        self.read(0)
        size = struct.unpack_from("<I", first, 36)[0]
        if size != BLOCK:
            raise ApfsError(f"the container has blocks of {size} bytes, not {BLOCK}")
        self.superblock = self._newest_superblock(first)
        self.xid: int = struct.unpack_from("<Q", self.superblock, 16)[0]
        self.block_count: int = struct.unpack_from("<Q", self.superblock, 40)[0]
        self.uuid = str(uuid.UUID(bytes=self.superblock[_NX_UUID])).upper()

    def read(self, number: int, *, check: bool = True) -> bytes:
        self.handle.seek(self.base + number * BLOCK)
        block = self.handle.read(BLOCK)
        if len(block) != BLOCK:
            raise ApfsError(f"block {number} is past the end of the image")
        if check and struct.unpack_from("<Q", block)[0] != checksum(block):
            raise ApfsError(f"block {number} has a wrong checksum")
        return block

    def write(self, number: int, block: bytearray) -> None:
        if len(block) != BLOCK:
            raise ApfsError("a block to write has a wrong size")
        struct.pack_into("<Q", block, 0, checksum(block))
        self.handle.seek(self.base + number * BLOCK)
        self.handle.write(block)
        self._cache.pop(number, None)

    def _newest_superblock(self, first: bytes) -> bytes:
        count, _, start = struct.unpack_from("<IIQ", first, 0x68)
        if count & 0x80000000:
            raise ApfsError("the checkpoint area of the container is not in one piece")
        best = first
        for number in range(start, start + count):
            block = self.read(number, check=False)
            if block[32:36] != NX_MAGIC or struct.unpack_from("<Q", block)[0] != checksum(block):
                continue
            if struct.unpack_from("<Q", block, 16) > struct.unpack_from("<Q", best, 16):
                best = block
        return best

    def set_uuid(self, new: str) -> None:
        """Another UUID, in block 0 and in every superblock of the checkpoint area.

        Every copy is looked at before the first is written: macOS may take any of them. The keybag
        of a container is sealed with its UUID, so that one with a keybag is refused.
        """
        first = self.read(0)
        count, _, start = struct.unpack_from("<IIQ", first, 0x68)
        found = {0: first}
        for number in range(start, start + count):
            if self.read(number, check=False)[32:36] == NX_MAGIC:  # the others are checkpoint maps
                found[number] = self.read(number)
        if len(found) < 2:
            raise ApfsError("no superblock in the checkpoint area of the container")
        for number, block in found.items():
            if block[_NX_UUID] != first[_NX_UUID]:
                raise ApfsError(f"block {number} is the superblock of another container")
            if any(struct.unpack_from("<QQ", block, _NX_KEYBAG)):
                raise ApfsError("the container has a keybag, which is sealed with its UUID")
        for number, block in found.items():
            changed = bytearray(block)
            changed[_NX_UUID] = uuid.UUID(new).bytes
            self.write(number, changed)
        self.superblock = self._newest_superblock(self.read(0))
        self.uuid = str(uuid.UUID(bytes=self.superblock[_NX_UUID])).upper()

    # ---- trees ----

    def _cached(self, number: int) -> bytes:
        block = self._cache.get(number)
        if block is None:
            if len(self._cache) > 4096:
                self._cache.clear()
            block = self._cache[number] = self.read(number)
        return block

    def omap_lookup(self, omap: int, oid: int) -> int:
        """The block that holds the newest version of the virtual object ``oid``."""
        number = struct.unpack_from("<Q", self._cached(omap), 0x30)[0]
        while True:
            node = self._cached(number)
            entries = list(_fixed_entries(node))
            chosen = None
            for key, value in entries:
                if struct.unpack_from("<QQ", node, key) > (oid, self.xid):
                    break
                chosen = (key, value)
            if chosen is None:
                raise ApfsError(f"object {oid} is not in the object map")
            key, value = chosen
            if struct.unpack_from("<H", node, 34)[0]:
                number = struct.unpack_from("<Q", node, value)[0]
                continue
            found = struct.unpack_from("<Q", node, key)[0]
            flags, _size, address = struct.unpack_from("<IIQ", node, value)
            if found != oid or flags & OMAP_DELETED:
                raise ApfsError(f"object {oid} is not in the object map")
            return address

    def volumes(self) -> list[Volume]:
        omap = struct.unpack_from("<Q", self.superblock, 0xA0)[0]
        most = min(struct.unpack_from("<I", self.superblock, 0xB4)[0], 100)
        oids = struct.unpack_from(f"<{most}Q", self.superblock, 0xB8)
        return [Volume(self, self.omap_lookup(omap, oid)) for oid in oids if oid]

    def volume(self, *, name: str | None = None, role: int | None = None) -> Volume:
        found = [
            volume
            for volume in self.volumes()
            if (name is None or volume.name == name) and (role is None or volume.role == role)
        ]
        wanted = name if name is not None else ROLE_NAMES.get(role or 0, hex(role or 0))
        if len(found) != 1:
            raise ApfsError(f"{len(found)} volumes {wanted!r} in the container, 1 expected")
        return found[0]


def _fixed_entries(node: bytes) -> Iterator[tuple[int, int]]:
    flags, _level, count, toc, toc_size = struct.unpack_from("<HHIHH", node, 32)
    if not flags & NODE_FIXED:
        raise ApfsError("an object map node without fixed sizes")
    keys = NODE_HEADER + toc + toc_size
    values = BLOCK - (NODE_FOOTER if flags & NODE_ROOT else 0)
    for index in range(count):
        key, value = struct.unpack_from("<HH", node, NODE_HEADER + toc + index * 4)
        yield keys + key, values - value


def _entries(node: bytes) -> Iterator[tuple[int, int, int, int]]:
    """(key offset, key size, value offset, value size) of each record of a file system node."""
    flags, _level, count, toc, toc_size = struct.unpack_from("<HHIHH", node, 32)
    if flags & NODE_FIXED:
        raise ApfsError("a file system node with fixed sizes")
    keys = NODE_HEADER + toc + toc_size
    values = BLOCK - (NODE_FOOTER if flags & NODE_ROOT else 0)
    for index in range(count):
        key, key_size, value, value_size = struct.unpack_from(
            "<HHHH", node, NODE_HEADER + toc + index * 8
        )
        yield keys + key, key_size, values - value, value_size


class Volume:
    """One volume of a container, by its live superblock."""

    def __init__(self, container: Container, number: int) -> None:
        self.container = container
        self.number = number
        self._load()

    def _load(self) -> None:
        self.block = self.container.read(self.number)
        if self.block[32:36] != VOLUME_MAGIC:
            raise ApfsError(f"block {self.number} is not a volume superblock")
        self.name = self.block[_NAME : _NAME + 256].split(b"\0", 1)[0].decode("utf-8")
        self.role: int = struct.unpack_from("<H", self.block, _ROLE)[0]
        self.uuid = str(uuid.UUID(bytes=self.block[_UUID : _UUID + 16])).upper()
        group = self.block[_GROUP : _GROUP + 16]
        self.group = str(uuid.UUID(bytes=group)).upper() if any(group) else None
        self.omap: int = struct.unpack_from("<Q", self.block, _OMAP)[0]
        self.root_tree: int = struct.unpack_from("<Q", self.block, _ROOT_TREE)[0]
        self.sealed = bool(struct.unpack_from("<Q", self.block, _INCOMPATIBLE)[0] & SEALED)
        self.encrypted = not struct.unpack_from("<Q", self.block, _FS_FLAGS)[0] & UNENCRYPTED

    def _write_field(self, offset: int, data: bytes) -> None:
        block = bytearray(self.block)
        block[offset : offset + len(data)] = data
        self.container.write(self.number, block)
        self._load()

    def set_role(self, role: int) -> None:
        self._write_field(_ROLE, struct.pack("<H", role))

    def set_group(self, group: str) -> None:
        self._write_field(_GROUP, uuid.UUID(group).bytes)

    def set_uuid(self, new: str) -> None:
        """Another UUID; not for an encrypted volume, whose keys are bound to the one it has."""
        self._readable()
        self._write_field(_UUID, uuid.UUID(new).bytes)

    # ---- the file system tree ----

    def _readable(self) -> None:
        if self.encrypted:
            raise ApfsError(f"the volume {self.name!r} is encrypted")

    def _node(self, oid: int, sha256: bytes = b"") -> tuple[int, bytes]:
        """(block number, content) of a node of the tree.

        The nodes of a sealed volume have no checksum of their own: their parents have their hash.
        """
        number = self.container.omap_lookup(self.omap, oid)
        cache = self.container._cache
        node = cache.get(number)
        if node is None:
            node = self.container.read(number, check=not self.sealed)
            if sha256 and hashlib.sha256(node).digest() != sha256:
                raise ApfsError(f"block {number} does not have the hash that its parent says")
            cache[number] = node
        return number, node

    def _child(self, node: bytes, value: int) -> tuple[int, bytes]:
        """What an index record points at: an object, and its hash when the volume is sealed.

        A sealed volume counts its nodes from the root of the tree (seen in the cryptexes of
        macOS 27.2.1: each hash is right that way, and no other).
        """
        oid = struct.unpack_from("<Q", node, value)[0]
        if self.sealed:
            return self.root_tree + oid, node[value + 8 : value + 40]
        return oid, b""

    def inode(self, number: int) -> Inode:
        """The record of one inode, which must be there."""
        found = self.find_inode(number)
        if found is None:
            raise ApfsError(f"no inode {number} in {self.name!r}")
        return found

    def find_inode(self, number: int) -> Inode | None:
        """The record of one inode, looked up from the root of the tree."""
        self._readable()
        want = (number & OBJECT_ID_MASK, RECORD_INODE)
        where = (self.root_tree, b"")
        while True:
            _, node = self._node(*where)
            chosen = None
            for key, _, value, size in _entries(node):
                header = struct.unpack_from("<Q", node, key)[0]
                if (header & OBJECT_ID_MASK, header >> 60) > want:
                    break
                chosen = (header, value, size)
            if chosen is None:
                return None
            header, value, size = chosen
            if struct.unpack_from("<H", node, 34)[0]:
                where = self._child(node, value)
                continue
            if (header & OBJECT_ID_MASK, header >> 60) != want or size < _INODE_SIZE:
                return None
            return _inode(node, value)

    def leaves(self) -> Iterator[tuple[int, bytes]]:
        """(block number, content) of each leaf of the file system tree."""
        self._readable()
        waiting = [(self.root_tree, b"")]
        while waiting:
            number, node = self._node(*waiting.pop())
            level = struct.unpack_from("<H", node, 34)[0]
            if level == 0:
                yield number, node
                continue
            waiting.extend(self._child(node, value) for _, _, value, _ in _entries(node))

    def inodes(self) -> Iterator[tuple[int, Inode]]:
        for _, node in self.leaves():
            for number, value in _inode_records(node):
                yield number, _inode(node, value)

    def paths(self) -> dict[str, int]:
        """Each path of the volume and its inode: for a volume of some thousands of files."""
        children: dict[int, list[tuple[str, int]]] = {}
        for _, node in self.leaves():
            for key, size, value, _ in _entries(node):
                header = struct.unpack_from("<Q", node, key)[0]
                if header >> 60 != RECORD_NAME:
                    continue
                # a hashed key: the length and the hash in one word, then the name and its NUL
                name = node[key + 12 : key + size].split(b"\0", 1)[0].decode("utf-8")
                child = struct.unpack_from("<Q", node, value)[0] & OBJECT_ID_MASK
                children.setdefault(header & OBJECT_ID_MASK, []).append((name, child))
        found = {"/": ROOT_FOLDER}
        waiting = [("", ROOT_FOLDER)]
        while waiting:
            folder, number = waiting.pop()
            for name, child in children.get(number, ()):
                path = f"{folder}/{name}"
                found[path] = child
                if child in children:
                    waiting.append((path, child))
        return found

    def edit_inodes(self, edits: Mapping[int, InodeEdit]) -> int:
        """Write owner, group, bits and flags of the inodes named; how many blocks changed.

        Every inode of ``edits`` must be there: nothing is written when one is not. The bit
        ``compressed`` says how the content is stored, so it stays as it is.
        """
        if self.sealed:
            raise ApfsError(f"the volume {self.name!r} is sealed")
        changed: dict[int, bytearray] = {}
        seen: set[int] = set()
        for block, node in self.leaves():
            for number, value in _inode_records(node):
                edit = edits.get(number)
                if edit is None:
                    continue
                seen.add(number)
                old = _inode(node, value)
                new = Inode(
                    edit.uid,
                    edit.gid,
                    stat.S_IFMT(old.mode) | stat.S_IMODE(edit.mode),
                    (edit.flags & ~UF_COMPRESSED) | (old.flags & UF_COMPRESSED),
                )
                if new == old:
                    continue
                target = changed.setdefault(block, bytearray(node))
                struct.pack_into("<III", target, value + _FLAGS, new.flags, new.uid, new.gid)
                struct.pack_into("<H", target, value + _MODE, new.mode)
        if missing := sorted(set(edits) - seen):
            raise ApfsError(f"{len(missing)} inodes are not in {self.name!r}, {missing[0]} first")
        for block, content in changed.items():
            self.container.write(block, content)
        return len(changed)


def _inode(node: bytes, value: int) -> Inode:
    flags, uid, gid = struct.unpack_from("<III", node, value + _FLAGS)
    return Inode(uid, gid, struct.unpack_from("<H", node, value + _MODE)[0], flags)


def _inode_records(node: bytes) -> Iterator[tuple[int, int]]:
    for key, _, value, size in _entries(node):
        header = struct.unpack_from("<Q", node, key)[0]
        if header >> 60 == RECORD_INODE and size >= _INODE_SIZE:
            yield header & OBJECT_ID_MASK, value


class ImageFile:
    """``with ImageFile(path) as container``: the container of a file, or of a part of one."""

    def __init__(self, path: Path, *, base: int = 0, writable: bool = False) -> None:
        if not stat.S_ISREG(os.stat(path).st_mode):
            raise ApfsError(f"{path} is not a file: this is never done on a drive")
        self.path, self.base, self.writable = path, base, writable

    def __enter__(self) -> Container:
        self.handle = self.path.open("r+b" if self.writable else "rb")
        return Container(self.handle, self.base)

    def __exit__(self, *_error: object) -> None:
        if self.writable:
            self.handle.flush()
            os.fsync(self.handle.fileno())
        self.handle.close()
