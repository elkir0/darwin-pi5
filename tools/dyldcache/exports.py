"""Parse Mach-O export tries from images of a split dyld shared cache.

Each image's Mach-O header sits at its load address inside the cache mappings.  Its
``__LINKEDIT`` segment and ``LC_DYLD_EXPORTS_TRIE`` (or ``LC_DYLD_INFO_ONLY``) load command locate
the export trie inside the cache, often in a separate ``.dyldlinkedit`` subcache file.  Only
exported symbols are in the trie: re-exports (flag bit ``0x8``) are skipped, and a frame inside a
non-exported function resolves to the exported symbol below it with its byte delta.

Used to name placed frames from kernel crash and sample logs (``docs/patches.md`` 0056 and 0060).
Nothing of Apple's enters the repository: the functions read only the cache supplied by the caller.
"""

from __future__ import annotations

import bisect
import struct
from collections.abc import Sequence

from tools.dyldcache.cache import DyldCache, Image

LC_SEGMENT_64 = 0x19
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
LC_DYLD_EXPORTS_TRIE = 0x80000033
EXPORT_SYMBOL_FLAGS_REEXPORT = 0x08


def read_uleb128(data: bytes, offset: int) -> tuple[int, int]:
    """Decode one unsigned LEB128 integer at ``offset``; return ``(value, next_offset)``."""
    value = 0
    shift = 0
    while True:
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, offset


def parse_trie(data: bytes) -> list[tuple[int, str]]:
    """Walk a Mach-O export trie and return sorted ``(offset, name)`` pairs.

    Re-exports (``flags & 0x8``) do not point into the image itself and are skipped.
    """
    symbols: list[tuple[int, str]] = []
    stack: list[tuple[int, bytes]] = [(0, b"")]
    seen: set[int] = set()
    length = len(data)

    while stack:
        node, prefix = stack.pop()
        if node in seen or node >= length:
            continue
        seen.add(node)

        terminal_size, cursor = read_uleb128(data, node)
        if terminal_size:
            flags, after_flags = read_uleb128(data, cursor)
            if not (flags & EXPORT_SYMBOL_FLAGS_REEXPORT):
                address, _ = read_uleb128(data, after_flags)
                symbols.append((address, prefix.decode("latin-1")))
        cursor += terminal_size
        if cursor >= length:
            continue

        child_count = data[cursor]
        cursor += 1
        for _ in range(child_count):
            edge_end = data.index(b"\0", cursor)
            edge = data[cursor:edge_end]
            child, cursor = read_uleb128(data, edge_end + 1)
            stack.append((child, prefix + edge))

    symbols.sort()
    return symbols


def exports(cache: DyldCache, image: Image | int) -> list[tuple[int, str]]:
    """Read and parse the export trie of ``image`` from ``cache``."""
    base = image.address if isinstance(image, Image) else image
    ncmds, sizeofcmds = struct.unpack("<II", cache.read(base + 16, 8))
    cmds = cache.read(base + 32, sizeofcmds)

    offset = 0
    linkedit: tuple[int, int] | None = None
    export_loc: tuple[int, int] | None = None

    for _ in range(ncmds):
        if offset + 8 > len(cmds):
            break
        cmd, cmdsize = struct.unpack_from("<II", cmds, offset)
        if cmdsize < 8 or offset + cmdsize > len(cmds):
            break
        if cmd == LC_SEGMENT_64 and cmds[offset + 8 : offset + 24].rstrip(b"\0") == b"__LINKEDIT":
            vmaddr, _vmsize, fileoff = struct.unpack_from("<QQQ", cmds, offset + 24)
            linkedit = (vmaddr, fileoff)
        elif cmd == LC_DYLD_EXPORTS_TRIE:
            dataoff, datasize = struct.unpack_from("<II", cmds, offset + 8)
            if datasize:
                export_loc = (dataoff, datasize)
        elif cmd in (LC_DYLD_INFO_ONLY, LC_DYLD_INFO) and export_loc is None:
            dataoff, datasize = struct.unpack_from("<II", cmds, offset + 40)
            if datasize:
                export_loc = (dataoff, datasize)
        offset += cmdsize

    if linkedit is None or export_loc is None:
        return []
    trie_address = linkedit[0] + export_loc[0] - linkedit[1]
    return parse_trie(cache.read(trie_address, export_loc[1]))


def nearest(symbols: Sequence[tuple[int, str]], offset: int) -> tuple[str, int] | None:
    """Return ``(symbol_name, delta)`` for the nearest export at or below ``offset``, or None."""
    idx = bisect.bisect_right(symbols, offset, key=lambda item: item[0]) - 1
    if idx < 0:
        return None
    sym_offset, name = symbols[idx]
    return name, offset - sym_offset
