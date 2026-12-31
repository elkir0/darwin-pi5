"""Read an APFS container in a file: the newest checkpoint, its volumes, their records and blocks.

Ported from Project Malum's ``apfs_read.py`` and ``apfs_space.py``
(https://github.com/Cam396/ProjectMalum, commit ``add7cab``), MIT, Copyright (c) 2026 cam396.
Changed here: reads go through a file object, never through ``os.pread``; the checksum and the
block size are those of ``tools.installer.apfs``.

What is read covers the images of macOS 27.2.1: blocks of 4 KiB, one device, no encryption, no
snapshots, plain and sealed volumes. Anything else raises :class:`ReadError`.

Written from Apple's *Apple File System Reference* (2020-06-22).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import bisect
import struct
import unicodedata
from collections.abc import Iterator
from typing import BinaryIO

from tools.installer.apfs import BLOCK, ApfsError, checksum

OBJECT = 32  # obj_phys_t in front of every metadata block
PHYSICAL, EPHEMERAL = 0x40000000, 0x80000000  # object type flags; a virtual object has neither
VIRTUAL = 0  # the nodes of a file-system tree, found through an object map
NX_SUPERBLOCK, BTREE, BTREE_NODE, SPACEMAN, CAB, CIB, OMAP, CHECKPOINT_MAP, VOLUME = (
    1,
    2,
    3,
    5,
    6,
    7,
    11,
    12,
    13,
)
REAPER = 17
FSTREE, EXTENTREF, SNAPMETA, FREE_QUEUE = 14, 15, 16, 9  # object subtypes
NODE_ROOT, NODE_LEAF, NODE_FIXED = 1, 2, 4
ROOT_DIR, PRIVATE_DIR, FIRST_ID = 2, 3, 16
ID_MASK, LENGTH_MASK, COUNT_MASK = (1 << 60) - 1, (1 << 56) - 1, (1 << 60) - 1
INODE, XATTR, SIBLING, STREAM_ID, FILE_EXTENT, DIR_ENTRY, SIBLING_MAP, FILE_INFO = (
    3,
    4,
    5,
    6,
    8,
    9,
    12,
    13,
)
NO_HEADER = (
    0x8  # omap value flag of a sealed volume's nodes: no object header, so no checksum either
)
CASE_INSENSITIVE, NORMALIZATION_INSENSITIVE, SEALED = 0x1, 0x8, 0x20  # apfs_incompatible_features
FUSION = 0x100  # nx_incompatible_features
CI_COUNT = 0x000FFFFF  # ci_count's mask in a chunk-info record

# Fields behind the object header, in order.
CONTAINER_SB = [
    ("magic", "4s"),
    ("block_size", "I"),
    ("block_count", "Q"),
    ("features", "Q"),
    ("ro_compatible", "Q"),
    ("incompatible", "Q"),
    ("uuid", "16s"),
    ("next_oid", "Q"),
    ("next_xid", "Q"),
    ("desc_blocks", "I"),
    ("data_blocks", "I"),
    ("desc_base", "Q"),
    ("data_base", "Q"),
    ("desc_next", "I"),
    ("data_next", "I"),
    ("desc_index", "I"),
    ("desc_len", "I"),
    ("data_index", "I"),
    ("data_len", "I"),
    ("spaceman_oid", "Q"),
    ("omap_oid", "Q"),
    ("reaper_oid", "Q"),
    ("test_type", "I"),
    ("max_file_systems", "I"),
    ("fs_oid", "800s"),
    ("counters", "256s"),
    ("blocked_out", "16s"),
    ("evict_mapping_oid", "Q"),
    ("flags", "Q"),
    ("efi_jumpstart", "Q"),
    ("fusion_uuid", "16s"),
    ("keylocker", "16s"),
    ("ephemeral_info", "32s"),
]
VOLUME_SB = [
    ("magic", "4s"),
    ("fs_index", "I"),
    ("features", "Q"),
    ("ro_compatible", "Q"),
    ("incompatible", "Q"),
    ("unmount_time", "Q"),
    ("reserve_blocks", "Q"),
    ("quota_blocks", "Q"),
    ("alloc_count", "Q"),
    ("meta_crypto", "20s"),
    ("root_tree_type", "I"),
    ("extentref_tree_type", "I"),
    ("snap_meta_tree_type", "I"),
    ("omap_oid", "Q"),
    ("root_tree_oid", "Q"),
    ("extentref_tree_oid", "Q"),
    ("snap_meta_tree_oid", "Q"),
    ("revert_to_xid", "Q"),
    ("revert_to_sblock", "Q"),
    ("next_obj_id", "Q"),
    ("num_files", "Q"),
    ("num_directories", "Q"),
    ("num_symlinks", "Q"),
    ("num_other", "Q"),
    ("num_snapshots", "Q"),
    ("total_alloced", "Q"),
    ("total_freed", "Q"),
    ("uuid", "16s"),
    ("last_mod_time", "Q"),
    ("fs_flags", "Q"),
    ("formatted_by", "48s"),
    ("modified_by", "384s"),
    ("name", "256s"),
    ("next_doc_id", "I"),
    ("role", "H"),
    ("reserved", "H"),
    ("root_to_xid", "Q"),
    ("er_state_oid", "Q"),
    ("cloneinfo_id_epoch", "Q"),
    ("cloneinfo_xid", "Q"),
    ("snap_meta_ext_oid", "Q"),
    ("volume_group", "16s"),
    ("integrity_oid", "Q"),
    ("fext_tree_oid", "Q"),
    ("fext_tree_type", "I"),
    ("reserved_type", "I"),
    ("reserved_oid", "Q"),
]
SPACE_MANAGER = [
    ("block_size", "I"),
    ("blocks_per_chunk", "I"),
    ("chunks_per_cib", "I"),
    ("cibs_per_cab", "I"),
    ("block_count", "Q"),
    ("chunk_count", "Q"),
    ("cib_count", "I"),
    ("cab_count", "I"),
    ("free_count", "Q"),
    ("addr_offset", "I"),
    ("reserved", "I"),
    ("reserved2", "Q"),
    ("tier2_block_count", "Q"),
    ("tier2_chunk_count", "Q"),
    ("tier2_cib_count", "I"),
    ("tier2_cab_count", "I"),
    ("tier2_free_count", "Q"),
    ("tier2_addr_offset", "I"),
    ("tier2_reserved", "I"),
    ("tier2_reserved2", "Q"),
    ("flags", "I"),
    ("ip_bm_tx_multiplier", "I"),
    ("ip_block_count", "Q"),
    ("ip_bm_size", "I"),
    ("ip_bm_block_count", "I"),
    ("ip_bm_base", "Q"),
    ("ip_base", "Q"),
    ("fs_reserve_block_count", "Q"),
    ("fs_reserve_alloc_count", "Q"),
    ("free_queues", "120s"),
    ("ip_bm_free_head", "H"),
    ("ip_bm_free_tail", "H"),
    ("ip_bm_xid_offset", "I"),
    ("ip_bitmap_offset", "I"),
    ("ip_bm_free_next_offset", "I"),
    ("version", "I"),
    ("struct_size", "I"),
]


class ReadError(ApfsError):
    """The container is not one that this package can read."""


def layout(fields: list) -> struct.Struct:
    return struct.Struct("<" + "".join(kind for _, kind in fields))


def unpack(fields: list, block: bytes) -> dict:
    return dict(
        zip((name for name, _ in fields), layout(fields).unpack_from(block, OBJECT), strict=True)
    )


def pack(fields: list, values: dict) -> bytes:
    unknown = set(values) - {name for name, _ in fields}
    if unknown:
        raise ReadError(f"no such fields: {sorted(unknown)}")
    return layout(fields).pack(
        *(values.get(n, b"" if kind.endswith("s") else 0) for n, kind in fields)
    )


def offset_of(fields: list, wanted: str) -> int:
    return OBJECT + layout(fields[: [name for name, _ in fields].index(wanted)]).size


def intact(block: bytes) -> bool:
    """Whether a block carries the checksum that its content gives."""
    return len(block) == BLOCK and checksum(block) == struct.unpack_from("<Q", block)[0]


def _crc32c_table() -> list[int]:
    table = []
    for value in range(256):
        for _ in range(8):
            value = value >> 1 ^ (0x82F63B78 if value & 1 else 0)
        table.append(value)
    return table


_CRC32C = _crc32c_table()


def name_field(name: bytes, fold: bool = True) -> int:
    """``name_len_and_hash`` of a directory entry's key; ``name`` ends with its NUL.

    The hash is a CRC32C (Castagnoli) over the name in its decomposed form (NFD), folded to lower
    case when the volume does not tell cases apart, read as UTF-32 little-endian. ``newfs_apfs``
    gives ``root\\0`` the hash ``0x2D9C79`` and ``private-dir\\0`` ``0x2B29A3``: the same here.
    """
    text = unicodedata.normalize("NFD", name[:-1].decode())
    crc = 0xFFFFFFFF
    for byte in (text.casefold() if fold else text).encode("utf-32-le"):
        crc = _CRC32C[(crc ^ byte) & 0xFF] ^ crc >> 8
    return (crc & 0x3FFFFF) << 10 | len(name)


def record_order(key: bytes) -> tuple:
    """Sorts the keys of a file-system tree the way APFS does."""
    head = struct.unpack_from("<Q", key)[0]
    kind, sub = head >> 60, 0
    if kind == DIR_ENTRY:
        sub = struct.unpack_from("<I", key, 8)[0] & ~0x3FF, bytes(key[12:])
    elif kind == XATTR:
        sub = bytes(key[10:])
    elif len(key) >= 16:
        sub = struct.unpack_from("<Q", key, 8)[0]
    return head & ID_MASK, kind, sub


def read_xfields(data: bytes) -> list:
    """``[(type, flags, value)]`` of the extended fields behind an inode or a directory entry."""
    if len(data) < 4:
        return []
    count, at, found = struct.unpack_from("<H", data)[0], 4, []
    position = 4 + 4 * count
    for _ in range(count):
        kind, flags, size = struct.unpack_from("<BBH", data, at)
        if position + size > len(data):
            raise ReadError("an extended field is cut off")
        found.append((kind, flags, bytes(data[position : position + size])))
        at += 4
        position += (size + 7) & ~7
    return found


class Node:
    """One B-tree node; ``items`` is its ``[(key, value)]``, a value is None for a ghost."""

    def __init__(self, block: bytes, sizes: tuple = (0, 0)) -> None:
        self.oid, self.xid = struct.unpack_from("<QQ", block, 8)
        flags, self.level, count, toc, toc_len = struct.unpack_from("<HHIHH", block, OBJECT)
        self.root, self.leaf, fixed = (
            bool(flags & NODE_ROOT),
            bool(flags & NODE_LEAF),
            bool(flags & NODE_FIXED),
        )
        toc += 56
        keys, end = toc + toc_len, BLOCK - (40 if self.root else 0)
        self.info = struct.unpack_from("<IIIIIIQQ", block, BLOCK - 40) if self.root else None
        self.sizes = self.info[2:4] if self.root else sizes
        if self.leaf != (self.level == 0) or toc + count * (4 if fixed else 8) > keys or keys > end:
            raise ReadError("a B-tree node is damaged")
        self.items: list[tuple[bytes, bytes | None]] = []
        for i in range(count):
            if fixed:
                key, value = struct.unpack_from("<HH", block, toc + 4 * i)
                key_len, value_len = self.sizes[0], self.sizes[1] if self.leaf else 8
            else:
                key, key_len, value, value_len = struct.unpack_from("<HHHH", block, toc + 8 * i)
            if (
                keys + key + key_len > end
                or value != 0xFFFF
                and not value_len <= value <= end - keys
            ):
                raise ReadError("a B-tree entry is outside its node")
            self.items.append(
                (
                    block[keys + key : keys + key + key_len],
                    None if value == 0xFFFF else block[end - value : end - value + value_len],
                )
            )


class Container:
    """The newest checkpoint of the container that begins at byte ``offset`` of an open file."""

    def __init__(self, handle: BinaryIO, offset: int = 0) -> None:
        self.handle, self.offset = handle, offset
        first = unpack(CONTAINER_SB, self.object(0, NX_SUPERBLOCK))
        if first["magic"] != b"NXSB" or first["block_size"] != BLOCK or first["incompatible"] != 2:
            raise ReadError("not an APFS container with 4 KiB blocks on one device")
        newest = None
        for number in range(first["desc_base"], first["desc_base"] + first["desc_blocks"]):
            block = self.read(number)
            if block[32:36] == b"NXSB" and intact(block):
                xid = struct.unpack_from("<Q", block, 16)[0]
                if newest is None or xid > newest[0]:
                    newest = (xid, block)
        if newest is None:
            raise ReadError("no intact checkpoint")
        self.xid, self.sb = newest[0], unpack(CONTAINER_SB, newest[1])
        self.omap: ObjectMap | None = None
        self.omap = ObjectMap(self, self.sb["omap_oid"])
        self.volumes = [
            Volume(self, oid) for oid in struct.unpack("<100Q", self.sb["fs_oid"]) if oid
        ]

    def read(self, number: int, count: int = 1) -> bytes:
        self.handle.seek(self.offset + number * BLOCK)
        data = self.handle.read(count * BLOCK)
        if len(data) != count * BLOCK:
            raise ReadError(f"short read at block {number}")
        return data

    def volume(self, *, name: str | None = None, role: int | None = None) -> Volume:
        """The one volume with that name or role; the same call as ``apfs.Container.volume``."""
        found = [
            volume
            for volume in self.volumes
            if (name is None or volume.name == name) and (role is None or volume.sb["role"] == role)
        ]
        if len(found) != 1:
            raise ReadError(f"{len(found)} volumes {name!r} in the container, 1 expected")
        return found[0]

    def object(self, number: int, *kinds: int) -> bytes:
        block = self.read(number)
        kind = struct.unpack_from("<I", block, 24)[0] & 0xFFFF
        if kind not in kinds or not intact(block):
            raise ReadError(f"block {number} is damaged or isn't what it should be")
        return block

    def tree(
        self,
        root: int,
        address: object = None,
        visit: object = None,
        headers: bool = True,
        _sizes: tuple = (0, 0),
    ) -> Iterator[tuple[bytes, bytes | None]]:
        """``(key, value)`` of a B-tree in order. ``address`` maps a child's object id to its block;
        ``visit`` sees each node's block number; ``headers`` is False for the file-system tree of a
        sealed volume, whose nodes have no object header."""

        def walk(number: int, sizes: tuple) -> Iterator[tuple[bytes, bytes | None]]:
            node = Node(
                self.object(number, BTREE, BTREE_NODE) if headers else self.read(number), sizes
            )
            if visit:
                visit(number)
            if node.leaf:
                yield from node.items
                return
            for _, value in node.items:
                child = struct.unpack_from("<Q", value)[0]
                yield from walk(address(child) if address else child, node.sizes)

        yield from walk(root, _sizes)


class ObjectMap:
    """``{object id: (transaction, block)}``; read when first needed.

    An object map is an object like any other, and macOS writes a new block for it at each change
    of the volume it describes: so it is found through the container's own object map, which alone
    knows which block is the live one. The container's object map itself is physical: it is at the
    block its number says. (Reading the block of the number directly works for a container this
    package wrote, and for none that macOS changed afterwards: the files added after ``newfs_apfs``
    are then not seen.)
    """

    def __init__(self, container: Container, number: int) -> None:
        self.container = container
        self.number = self._block(container, number)
        self.root = struct.unpack_from("<Q", container.object(self.number, OMAP), 48)[0]
        self._entries: dict | None = None

    @staticmethod
    def _block(container: Container, oid: int) -> int:
        """The block of the object map ``oid``: the container's own, at its number; a volume's,
        through the container's object map, with the number as the last resort."""
        if container.omap is None or oid == container.sb["omap_oid"]:
            return oid
        try:
            return container.omap[oid]
        except ReadError:
            return oid

    def entries(self) -> dict:
        if self._entries is None:
            found: dict = {}
            for key, value in self.container.tree(self.root):
                (oid, xid), (flags, size, block) = (
                    struct.unpack("<QQ", key),
                    struct.unpack("<IIQ", value),
                )
                if flags & ~NO_HEADER or size != BLOCK:
                    raise ReadError(f"object {oid} is deleted, encrypted or larger than a block")
                if oid not in found or xid > found[oid][0]:
                    found[oid] = (xid, block)
            self._entries = found
        return self._entries

    def __getitem__(self, oid: int) -> int:
        try:
            return self.entries()[oid][1]
        except KeyError:
            raise ReadError(f"object {oid} isn't in the object map") from None


class Volume:
    """One volume, by its live superblock; its records are read through its object map."""

    CACHED_NODES = 2048

    def __init__(self, container: Container, oid: int) -> None:
        self.container, self.oid = container, oid
        self.block = container.object(container.omap[oid], VOLUME)
        self.sb = unpack(VOLUME_SB, self.block)
        if self.sb["magic"] != b"APSB":
            raise ReadError("not a volume")
        self.name = self.sb["name"].split(b"\0")[0].decode()
        self.omap = ObjectMap(container, self.sb["omap_oid"])
        self.sealed = bool(self.sb["incompatible"] & SEALED)
        self.fold = bool(self.sb["incompatible"] & CASE_INSENSITIVE)
        if not self.sb["incompatible"] & (CASE_INSENSITIVE | NORMALIZATION_INSENSITIVE):
            raise ReadError(f"{self.name}: directory entries without a hash")
        # The index nodes of a sealed tree hold object ids relative to the root's.
        self._base = self.sb["root_tree_oid"] if self.sealed else 0
        self._nodes: dict = {}

    def child(self, oid: int) -> int:
        return self.omap[self._base + oid]

    def root(self) -> int:
        return self.omap[self.sb["root_tree_oid"]]

    def records(self, visit: object = None) -> Iterator[tuple[bytes, bytes | None]]:
        return self.container.tree(self.root(), self.child, visit, not self.sealed)

    def records_of(self, oid: int) -> Iterator[tuple[bytes, bytes | None]]:
        """The records of one object id, without reading the whole tree."""
        yield from self._descend(self.root(), oid)

    def _descend(self, number: int, oid: int) -> Iterator[tuple[bytes, bytes | None]]:
        cached = self._nodes.get(number)
        if cached is None:
            if len(self._nodes) >= self.CACHED_NODES:
                self._nodes.clear()
            node = Node(
                self.container.read(number)
                if self.sealed
                else self.container.object(number, BTREE, BTREE_NODE)
            )
            ids = [struct.unpack_from("<Q", key)[0] & ID_MASK for key, _ in node.items]
            cached = self._nodes[number] = (node.leaf, ids, node.items)
        leaf, ids, items = cached
        # Records of oid can start in the child before the first one whose key already has it.
        i = max(0, bisect.bisect_left(ids, oid) - (0 if leaf else 1))
        while i < len(ids) and ids[i] <= oid:
            if leaf:
                yield items[i]
            else:
                yield from self._descend(self.child(struct.unpack_from("<Q", items[i][1])[0]), oid)
            i += 1

    def lookup(self, path: str) -> int:
        """Object id of a path, whose spelling has to be exact."""
        oid = ROOT_DIR
        for part in filter(None, path.split("/")):
            wanted = part.encode() + b"\0"
            oid = next(
                (
                    struct.unpack_from("<Q", value)[0]
                    for key, value in self.records_of(oid)
                    if key[7] >> 4 == DIR_ENTRY and key[12:] == wanted
                ),
                None,
            )
            if oid is None:
                raise FileNotFoundError(path)
        return oid

    def data_blocks(self, visit: object = None) -> Iterator[tuple[int, int]]:
        """``(first block, count)`` of all file contents of a plain volume."""
        for key, value in self.container.tree(self.sb["extentref_tree_oid"], visit=visit):
            yield (
                struct.unpack_from("<Q", key)[0] & ID_MASK,
                struct.unpack_from("<Q", value)[0] & COUNT_MASK,
            )

    def sealed_extents(self) -> dict:
        """``{stream id: [(offset, length, block)]}`` of a sealed volume."""
        found: dict = {}
        for key, value in self.container.tree(self.sb["fext_tree_oid"]):
            (stream, offset), (length, block) = (
                struct.unpack("<QQ", key),
                struct.unpack("<QQ", value),
            )
            found.setdefault(stream, []).append((offset, length & LENGTH_MASK, block))
        return found


def allocated(handle: BinaryIO, size: int, offset: int = 0) -> list[tuple[int, int]]:
    """``(start, end)`` byte ranges in use, relative to the container at ``offset``.

    The way to the bitmaps: the newest container superblock in the checkpoint descriptor area, the
    mapping blocks of that checkpoint, the space manager in the checkpoint data area, its chunk-info
    blocks (through chunk-info address blocks in a large container), and one bitmap block per chunk.
    A chunk without a bitmap is entirely free. Anything that is not as expected raises
    :class:`ReadError`: a range left out would be taken for free, so the caller then has to treat
    every block as used.

    Ported from Project Malum's ``apfs_space.py`` (commit ``add7cab``), MIT, Copyright (c)
    2026 cam396.
    """

    def block(number: int, count: int = 1) -> bytes:
        if number < 0 or (number + count) * BLOCK > size:
            raise ReadError(f"block {number} is outside the partition")
        handle.seek(offset + number * BLOCK)
        data = handle.read(count * BLOCK)
        if len(data) != count * BLOCK:
            raise ReadError(f"short read at block {number}")
        return data

    def checked(data: bytes, kind: int, what: str) -> bytes:
        if (
            len(data) < BLOCK
            or not intact(data)
            or struct.unpack_from("<I", data, 24)[0] & 0xFFFF != kind
        ):
            raise ReadError(f"{what} is damaged or isn't one")
        return data

    first = block(0)
    if first[32:36] != b"NXSB" or struct.unpack_from("<I", first, 36)[0] != BLOCK:
        raise ReadError("no container with 4 KiB blocks")
    desc_blocks, data_blocks, desc_base, data_base = struct.unpack_from("<IIQQ", first, 104)
    if not 0 < desc_blocks <= 0x10000 or not 0 < data_blocks <= 0x100000:
        raise ReadError("the checkpoint areas aren't contiguous")

    newest, xid = None, 0
    for number in range(desc_base, desc_base + desc_blocks):
        data = block(number)
        if data[32:36] == b"NXSB" and intact(data) and struct.unpack_from("<Q", data, 16)[0] > xid:
            newest, xid = data, struct.unpack_from("<Q", data, 16)[0]
    if newest is None:
        raise ReadError("no valid checkpoint")
    checked(newest, NX_SUPERBLOCK, "the container superblock")
    total = struct.unpack_from("<Q", newest, 40)[0]
    if struct.unpack_from("<Q", newest, 64)[0] & FUSION or not 0 < total <= size // BLOCK:
        raise ReadError("a Fusion container, or one larger than its partition")
    index, length = struct.unpack_from("<II", newest, 136)
    wanted = struct.unpack_from("<Q", newest, 152)[0]  # nx_spaceman_oid

    spaceman = None
    for i in range(min(length, desc_blocks) - 1):  # the checkpoint's last block is its superblock
        data = checked(
            block(desc_base + (index + i) % desc_blocks), CHECKPOINT_MAP, "a checkpoint map"
        )
        count = struct.unpack_from("<I", data, 36)[0]
        if struct.unpack_from("<Q", data, 16)[0] != xid or 40 + 40 * count > BLOCK:
            raise ReadError("a checkpoint map belongs to another checkpoint")
        for at in range(40, 40 + 40 * count, 40):
            kind, _, length_, _, _, oid, address = struct.unpack_from("<IIIIQQQ", data, at)
            if oid == wanted and kind & 0xFFFF == SPACEMAN:
                if not length_ or length_ % BLOCK or length_ // BLOCK > data_blocks:
                    raise ReadError("the space manager has an impossible size")
                spaceman = b"".join(
                    block(data_base + (address - data_base + n) % data_blocks)
                    for n in range(length_ // BLOCK)
                )
    if spaceman is None:
        raise ReadError("the checkpoint has no space manager")
    checked(spaceman, SPACEMAN, "the space manager")
    block_size, per_chunk = struct.unpack_from("<II", spaceman, 32)
    blocks, chunks, cib_count, cab_count = struct.unpack_from("<QQII", spaceman, 48)
    addr_offset = struct.unpack_from("<I", spaceman, 80)[0]  # sm_dev[SD_MAIN].sm_addr_offset
    if (
        block_size != BLOCK
        or not 0 < per_chunk <= 8 * BLOCK
        or blocks != total
        or chunks != -(-blocks // per_chunk)
        or struct.unpack_from("<Q", spaceman, 96)[0]
        or not 0 < cib_count <= chunks
        or cab_count > cib_count
    ):
        raise ReadError("the space manager describes something else than one plain device")

    def addresses(data: bytes, at: int, count: int) -> tuple:
        if at + 8 * count > len(data):
            raise ReadError("a list of addresses runs past its object")
        return struct.unpack_from(f"<{count}Q", data, at)

    if cab_count:
        cibs = []
        for i, address in enumerate(addresses(spaceman, addr_offset, cab_count)):
            data = checked(block(address), CAB, "a chunk-info address block")
            number, count = struct.unpack_from("<II", data, 32)
            if number != i:
                raise ReadError("chunk-info address blocks out of order")
            cibs += addresses(data, 40, count)
    else:
        cibs = addresses(spaceman, addr_offset, cib_count)
    if len(cibs) != cib_count:
        raise ReadError("chunk-info blocks are missing")

    found: list[tuple[int, int]] = []
    chunk = 0
    for i, address in enumerate(cibs):
        data = checked(block(address), CIB, "a chunk-info block")
        number, count = struct.unpack_from("<II", data, 32)
        if number != i or 40 + 32 * count > BLOCK:
            raise ReadError("chunk-info blocks out of order")
        for at in range(40, 40 + 32 * count, 32):
            _, start, used_of, free, bitmap = struct.unpack_from("<QQIIQ", data, at)
            here = min(per_chunk, blocks - start)
            if start != chunk * per_chunk or used_of & CI_COUNT != here:
                raise ReadError(f"chunk {chunk} isn't where it should be")
            bits = int.from_bytes(block(bitmap), "little") & ((1 << here) - 1) if bitmap else 0
            if bin(bits).count("1") != here - (free & CI_COUNT):
                raise ReadError(f"chunk {chunk}: its bitmap and its free count disagree")
            _runs(found, bits, start)
            chunk += 1
    if chunk != chunks:
        raise ReadError("chunks are missing")
    if not found or found[0][0] != 0:
        raise ReadError("the container superblock isn't marked as used")
    return [(a * BLOCK, b * BLOCK) for a, b in found]


def _runs(found: list, bits: int, base: int) -> None:
    """Append the runs of set bits to ``found`` as ``[first, end)`` block numbers, across chunks."""
    at = base
    while bits:
        skip = (bits & -bits).bit_length() - 1
        bits >>= skip
        length = (~bits & (bits + 1)).bit_length() - 1
        bits >>= length
        at += skip
        if found and found[-1][1] == at:
            found[-1] = (found[-1][0], at + length)
        else:
            found.append((at, at + length))
        at += length


__all__ = [
    "BLOCK",
    "CAB",
    "CHECKPOINT_MAP",
    "CIB",
    "CONTAINER_SB",
    "CASE_INSENSITIVE",
    "CI_COUNT",
    "DIR_ENTRY",
    "EPHEMERAL",
    "EXTENTREF",
    "FILE_EXTENT",
    "FIRST_ID",
    "FSTREE",
    "FUSION",
    "FILE_INFO",
    "ID_MASK",
    "INODE",
    "LENGTH_MASK",
    "NODE_FIXED",
    "NODE_LEAF",
    "NODE_ROOT",
    "NO_HEADER",
    "NORMALIZATION_INSENSITIVE",
    "NX_SUPERBLOCK",
    "OBJECT",
    "OMAP",
    "PHYSICAL",
    "PRIVATE_DIR",
    "REAPER",
    "ROOT_DIR",
    "SEALED",
    "SIBLING",
    "SIBLING_MAP",
    "SNAPMETA",
    "SPACEMAN",
    "SPACE_MANAGER",
    "STREAM_ID",
    "VIRTUAL",
    "VOLUME",
    "VOLUME_SB",
    "XATTR",
    "Container",
    "Node",
    "ObjectMap",
    "ReadError",
    "Volume",
    "allocated",
    "intact",
    "layout",
    "name_field",
    "offset_of",
    "pack",
    "read_xfields",
    "record_order",
    "unpack",
]
