"""Synthetic Mach-O images for the ``tools.prelink`` tests.

Every byte here is built by this module: no extract of Apple's IPSW, kernelcache or kext ever enters
the repository.  The fixtures model the two shapes the tool reads:

* a non-fileset kernel -- :func:`nat_kernel` -- with a symbol table, a sparse-prelink ABI marker and
  the five empty coalesced placeholders;
* a kernel collection -- :func:`collection` -- whose root is an ``MH_FILESET`` holding a
  ``com.apple.kernel`` entry with the kernel's symbols, two kext modules linked at collection
  addresses, a ``__PRELINK_INFO`` property list and one ``LC_DYLD_CHAINED_FIXUPS`` table that names
  every pointer site of the whole collection, as a real one does.

The primitives (:func:`mach_header`, :func:`segment_command`, :func:`chained_pointer`) are exported
too, so a test can rewrite one field without rebuilding a whole image.
"""

from __future__ import annotations

import plistlib
import struct
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, replace
from typing import Any

from tools.prelink.metadata import write_prelink_info

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 0x80000002
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400
TEXT_SECTION_FLAGS = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS
MH_EXECUTE = 2
MH_KEXT_BUNDLE = 11
MH_FILESET = 12
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035
N_SECT = 0x0E

NATIVE_BASE = 0xFFFFFFF007004000
NATIVE_PRELINK_TEXT = 0xFFFFFFF004004000
COLLECTION_BASE = 0xFFFFFE0007004000
MARKER_SYMBOL = "_kalloc_sparse_prelink_index_version"
PAGE = 0x4000
SLACK = 0x100

# The regions are two 16 KiB pages apart so that rounding a family up to 16 KiB, or growing
# __PRELINK_TEXT for the sparse index, can never make two families overlap in the fixture.
ROOT_SEGMENTS = {
    "__TEXT": 0x00000,
    "__PRELINK_TEXT": 0x08000,
    "__DATA_CONST": 0x10000,
    "__TEXT_EXEC": 0x20000,
    "__DATA": 0x30000,
    "__PRELINK_INFO": 0x40000,
    "__LINKEDIT": 0x50000,
}
# The root's __LINKEDIT is the collection-wide slice every kext points at; it is bigger than one
# page so a module's slice of it (DEFAULT_LINKEDIT_SLICE) fits inside.
ROOT_LINKEDIT_SIZE = 0x10000
ROOT_SIZE = ROOT_SEGMENTS["__LINKEDIT"] + ROOT_LINKEDIT_SIZE
# Every kext's __LINKEDIT, as in a real collection: the same slice of the root's __LINKEDIT, given
# as (offset into the root __LINKEDIT, size).  A module whose slice is empty (size 0, or None in
# ``linkedit_slices``) is the legacy shape the tool also accepts.
DEFAULT_LINKEDIT_SLICE = (0x800, 0x8000)
KERNEL_CODE = COLLECTION_BASE + ROOT_SEGMENTS["__TEXT_EXEC"]
KERNEL_DATA = COLLECTION_BASE + ROOT_SEGMENTS["__DATA"]
KERNEL_SYMBOLS = (("_kernel_alpha", KERNEL_CODE + 0x08, 2), ("_kernel_beta", KERNEL_CODE + 0x40, 2))
# Past the root's own load commands, inside the root's __TEXT payload.
KERNEL_HEADER_OFFSET = 0x1000

MODULE_LAYOUT = {
    "com.example.alpha": {
        "__TEXT": 0x8100,
        "__TEXT_EXEC": 0x21000,
        "__DATA_CONST": 0x10100,
        "__DATA": 0x31000,
    },
    "com.example.beta": {
        "__TEXT": 0x9000,
        "__TEXT_EXEC": 0x22000,
        "__DATA_CONST": 0x10600,
        "__DATA": 0x32000,
    },
    # A module a closure rooted at com.example.beta does not reach, so a branch into it lands
    # outside the closure but inside the collection.
    "com.example.gamma": {
        "__TEXT": 0xA000,
        "__TEXT_EXEC": 0x23000,
        "__DATA_CONST": 0x10B00,
        "__DATA": 0x33000,
    },
    # corecrypto: the one module of a real collection that carries __TEXT,__fips_hmacs, the seal
    # its kernel FIPS self-test reads; a test gives it extra sections through ``extra_sections``.
    # Its segments sit past gamma's inside the same 16 KiB regions.
    "com.apple.kec.corecrypto": {
        "__TEXT": 0xB000,
        "__TEXT_EXEC": 0x23800,
        "__DATA_CONST": 0x11000,
        "__DATA": 0x33800,
    },
}
CORECRYPTO_IDENTIFIER = "com.apple.kec.corecrypto"
MODULE_SIZE = {"__TEXT": 0x800, "__TEXT_EXEC": 0x800, "__DATA_CONST": 0x400, "__DATA": 0x400}
MODULE_SECTION = {
    "__TEXT": "__const",
    "__TEXT_EXEC": "__text",
    "__DATA_CONST": "__const",
    "__DATA": "__data",
}
MODULE_PROTECTION = {
    "__TEXT": (1, 1),
    "__TEXT_EXEC": (5, 5),
    "__DATA_CONST": (1, 1),
    "__DATA": (3, 3),
}
KMOD_INFO_SIZE = 200
KMOD_ADDRESS_OFFSET = 156
# The ordinal of each module segment in the module's own LC_SYMTAB, in the order it is written.
MODULE_ORDINAL = {"__TEXT": 1, "__TEXT_EXEC": 2, "__DATA_CONST": 3, "__DATA": 4, "__LINKEDIT": 5}
# Where the modules' own symbol tables go in the shared __LINKEDIT region: past the root's symtab
# (0x100) and past the chained-fixup payload (0x2000), so none of the three overwrites another.
MODULE_SYMTAB_OFFSET = 0x4000
# The native kernel's own symbols; the collection kernel exports the same names at other
# addresses (KERNEL_SYMBOLS), which is what a relocated branch needs.
NATIVE_SYMBOLS = (
    (MARKER_SYMBOL, NATIVE_BASE + 0x4000, 2, True),
    ("_kernel_alpha", NATIVE_BASE + 0x8000 + 0x10, 3, True),
    ("_kernel_beta", NATIVE_BASE + 0x8000 + 0x40, 3, True),
    ("_kernel_gamma", NATIVE_BASE + 0xC000, 4, True),
)
# AArch64 encodings the branch fixtures place in a module's __text.
NOP = 0xD503201F


def align(value: int, alignment: int = 8) -> int:
    """Round ``value`` up to ``alignment``."""
    return (value + alignment - 1) & ~(alignment - 1)


def mach_header(filetype: int, ncmds: int, sizeofcmds: int, *, subtype: int = 0) -> bytes:
    """A 64-bit little-endian ARM64 ``mach_header_64``."""
    return struct.pack(
        "<8I", MH_MAGIC_64, CPU_TYPE_ARM64, subtype, filetype, ncmds, sizeofcmds, 0, 0
    )


def section_record(
    name: str,
    segment: str,
    address: int,
    size: int,
    offset: int = 0,
    *,
    alignment: int = 0,
    flags: int = 0,
) -> bytes:
    """One 80-byte ``section_64``."""
    return struct.pack(
        "<16s16sQQIIIIIIII",
        name.encode(),
        segment.encode(),
        address,
        size,
        offset,
        alignment,
        0,
        0,
        flags,
        0,
        0,
        0,
    )


def segment_command(
    name: str,
    address: int,
    size: int,
    file_offset: int,
    file_size: int,
    *,
    max_protection: int = 1,
    initial_protection: int = 1,
    sections: Sequence[bytes] = (),
) -> bytes:
    """One ``segment_command_64`` followed by its sections."""
    header = struct.pack(
        "<II16s4Q4I",
        LC_SEGMENT_64,
        72 + 80 * len(sections),
        name.encode(),
        address,
        size,
        file_offset,
        file_size,
        max_protection,
        initial_protection,
        len(sections),
        0,
    )
    return header + b"".join(sections)


def symtab_command(symoff: int, count: int, stroff: int, strsize: int) -> bytes:
    """One ``symtab_command``."""
    return struct.pack("<II4I", LC_SYMTAB, 24, symoff, count, stroff, strsize)


def fileset_entry(identifier: str, address: int, file_offset: int) -> bytes:
    """One ``LC_FILESET_ENTRY`` naming ``identifier``."""
    name = identifier.encode() + b"\0"
    length = align(32 + len(name), 8)
    blob = bytearray(length)
    struct.pack_into("<IIQQII", blob, 0, LC_FILESET_ENTRY, length, address, file_offset, 32, 0)
    blob[32 : 32 + len(name)] = name
    return bytes(blob)


def symbol_table(symbols: Iterable[tuple[str, int, int, bool]]) -> tuple[bytes, bytes]:
    """``(nlist_64 array, string table)`` from ``(name, value, section, external)`` tuples."""
    strings = bytearray(b"\0")
    entries = bytearray()
    for name, value, section, external in symbols:
        index = len(strings)
        strings += name.encode() + b"\0"
        entries += struct.pack(
            "<IBBHQ", index, N_SECT | (0x01 if external else 0), section, 0, value
        )
    return bytes(entries), bytes(strings)


def chained_pointer(target: int, base: int, *, next_words: int = 0) -> int:
    """Encode one ``DYLD_CHAINED_PTR_64_KERNEL_CACHE`` (format 8) rebase word."""
    offset = target - base
    if not 0 <= offset < 1 << 30:
        raise ValueError(f"target {target:#x} is not within 1 GiB of the collection base {base:#x}")
    return (next_words & 0xFFF) << 51 | offset


def chained_starts(
    segments: Sequence[tuple[int, int, Mapping[int, int]]],
    *,
    pointer_format: int = 8,
    page_size: int = PAGE,
) -> bytes:
    """A ``LC_DYLD_CHAINED_FIXUPS`` payload from ``(segment_offset, max_valid, {page: start})``."""
    live = [entry for entry in segments if entry[2]]
    count = len(live)
    starts_table = 7 * 4
    entries = bytearray()
    offsets: list[int] = []
    for segment_offset, max_valid, pages in live:
        # dyld_chained_starts_in_image offsets are relative to the starts table itself.
        offsets.append(4 + 4 * count + len(entries))
        last_page = max(pages)
        entries += struct.pack(
            "<IHHQIH",
            22 + 2 * (last_page + 1),
            page_size,
            pointer_format,
            segment_offset,
            max_valid,
            last_page + 1,
        )
        for page in range(last_page + 1):
            entries += struct.pack("<H", pages.get(page, 0xFFFF))
    tail = starts_table + 4 + 4 * count + len(entries)
    header = struct.pack("<7I", 0, starts_table, tail, tail, 0, 1, 0)
    table = struct.pack("<I", count) + b"".join(struct.pack("<I", offset) for offset in offsets)
    return header + table + bytes(entries)


@dataclass(frozen=True)
class Site:
    """One pointer site of the collection: a module segment offset that names ``target``."""

    module: str
    segment: str
    offset: int
    target: int


@dataclass(frozen=True)
class Scene:
    """A built fixture: the kernel, the collection and the addresses a test wants to name."""

    kernel: bytes
    collection: bytes
    addresses: dict[str, Any]

    def with_collection(self, collection: bytes) -> Scene:
        return replace(self, collection=collection)


class Container:
    """A collection file under construction: write bytes at collection addresses.

    ``gap`` moves every region from ``__DATA_CONST`` up that many bytes higher in the address
    space, its file offset unchanged (see :func:`collection`).
    """

    def __init__(
        self,
        size: int = ROOT_SIZE,
        *,
        gap: int = 0,
        regions: Mapping[str, tuple[int, int, int]] | None = None,
    ) -> None:
        self.data = bytearray(size)
        if regions is not None:
            self.regions = dict(regions)
        else:
            self.regions = {
                name: (
                    COLLECTION_BASE + offset + _region_gap(name, gap),
                    offset,
                    ROOT_LINKEDIT_SIZE if name == "__LINKEDIT" else PAGE,
                )
                for name, offset in ROOT_SEGMENTS.items()
            }

    def offset(self, address: int) -> int:
        """File offset of the collection address ``address``."""
        for base, offset, size in self.regions.values():
            if base <= address < base + size:
                return offset + address - base
        raise ValueError(f"{address:#x} is outside the fixture's collection regions")

    def set(self, address: int, blob: bytes) -> None:
        """Write ``blob`` at the collection address ``address``."""
        start = self.offset(address)
        if start + len(blob) > len(self.data):
            raise ValueError(f"{address:#x} runs past the fixture file")
        self.data[start : start + len(blob)] = blob

    def set_word(self, address: int, value: int) -> None:
        self.set(address, struct.pack("<Q", value))


def nat_kernel(
    *,
    marker: int = 1,
    slack: int = SLACK,
    symbols: Sequence[tuple[str, int, int, bool]] | None = None,
) -> bytes:
    """A non-fileset kernel with empty placeholders, its own __LINKEDIT and the ABI marker.

    ``symbols`` replaces the native symbol table (default :data:`NATIVE_SYMBOLS`), so a test can
    move one export -- say, more than 128 MiB away -- without touching the layout.
    """
    if symbols is None:
        symbols = NATIVE_SYMBOLS
    plan = (
        ("__TEXT", NATIVE_BASE, 0x4000, 1, 1),
        ("__DATA_CONST", NATIVE_BASE + 0x4000, 0x4000, 1, 1),
        ("__TEXT_EXEC", NATIVE_BASE + 0x8000, 0x4000, 5, 5),
        ("__DATA", NATIVE_BASE + 0xC000, 0x4000, 3, 3),
        ("__LINKEDIT", NATIVE_BASE + 0x14000, 0x1000, 1, 1),
    )
    payloads = {
        "__TEXT": bytes(0x4000),
        "__DATA_CONST": struct.pack("<I", marker) + bytes(0x4000 - 4),
        "__TEXT_EXEC": bytes(0x4000),
        "__DATA": bytes(0x4000),
        "__LINKEDIT": bytes(range(0x100)) * 0x10,
    }
    symbols = tuple(symbols)
    empties = (
        ("__PRELINK_TEXT", NATIVE_PRELINK_TEXT, "__text"),
        ("__PLK_TEXT_EXEC", NATIVE_BASE + 0x10000, "__text"),
        ("__PLK_DATA_CONST", NATIVE_BASE + 0x10000, "__data"),
        ("__PRELINK_DATA", NATIVE_BASE + 0x10000, "__data"),
        ("__PLK_LINKEDIT", NATIVE_BASE + 0x10000, "__linkedit"),
        ("__PRELINK_INFO", NATIVE_BASE + 0x10000, "__info"),
    )
    return _standalone(MH_EXECUTE, plan, payloads, symbols, empties, slack=slack)


def _standalone(
    filetype: int,
    plan: Sequence[tuple[str, int, int, int, int]],
    payloads: Mapping[str, bytes],
    symbols: Sequence[tuple[str, int, int, bool]],
    empties: Sequence[tuple[str, int, str]],
    *,
    slack: int = SLACK,
) -> bytes:
    """Build a self-contained image whose payloads follow its load commands."""
    section_names = {
        "__TEXT": "__const",
        "__DATA_CONST": "__const",
        "__TEXT_EXEC": "__text",
        "__DATA": "__data",
        "__LINKEDIT": "__linkedit",
    }
    commands_size = sum(72 + 80 for _entry in plan) + sum(72 + 80 for _entry in empties) + 24
    cursor = align(32 + commands_size + slack, 8)
    offsets: dict[str, int] = {}
    for name, _address, _size, _max, _init in plan:
        offsets[name] = cursor
        cursor += len(payloads[name])
    nlist, strings = symbol_table(symbols)
    symtab_offset = cursor
    commands = bytearray()
    for name, address, size, max_prot, init_prot in plan:
        commands += segment_command(
            name,
            address,
            size,
            offsets[name],
            len(payloads[name]),
            max_protection=max_prot,
            initial_protection=init_prot,
            sections=[section_record(section_names[name], name, address, size, offsets[name])],
        )
    for name, address, section_name in empties:
        commands += segment_command(
            name,
            address,
            0,
            0,
            0,
            max_protection=3,
            initial_protection=3,
            sections=[section_record(section_name, name, address, 0)],
        )
    commands += symtab_command(
        symtab_offset, len(symbols), symtab_offset + len(nlist), len(strings)
    )
    image = bytearray(mach_header(filetype, len(plan) + len(empties) + 1, len(commands)))
    image += commands
    image += bytes(align(32 + len(commands) + slack, 8) - len(image))
    for name, _address, _size, _max, _init in plan:
        image += payloads[name]
    image += nlist + strings
    return bytes(image)


def _layout_regions(
    gap: int,
    region_sizes: Mapping[str, int] | None,
    region_gaps: Mapping[str, int] | None,
) -> tuple[dict[str, tuple[int, int, int]], int]:
    """Compute ``name -> (vmaddr, file_offset, size)`` and total file size for root regions."""
    if region_sizes is None and region_gaps is None:
        return (
            {
                name: (
                    COLLECTION_BASE + offset + _region_gap(name, gap),
                    offset,
                    ROOT_LINKEDIT_SIZE if name == "__LINKEDIT" else PAGE,
                )
                for name, offset in ROOT_SEGMENTS.items()
            },
            ROOT_SIZE,
        )
    regions: dict[str, tuple[int, int, int]] = {}
    file_cursor = 0
    vm_cursor = COLLECTION_BASE
    for name in ROOT_SEGMENTS:
        default_size = ROOT_LINKEDIT_SIZE if name == "__LINKEDIT" else PAGE
        size = (region_sizes or {}).get(name, default_size)
        if size <= 0 or size % PAGE:
            raise ValueError(f"region {name} size {size:#x} is not a positive 16 KiB multiple")
        after = (region_gaps or {}).get(name, 0)
        if after < 0 or after % PAGE:
            raise ValueError(f"region {name} gap {after:#x} is not a non-negative 16 KiB multiple")
        if name == "__PRELINK_TEXT":
            after += gap
        regions[name] = (vm_cursor, file_cursor, size)
        file_cursor += size
        vm_cursor += size + after
    return regions, file_cursor


def collection(
    *,
    sites: Sequence[Site] = (),
    pointer_format: int = 8,
    module_bases: Mapping[str, int] | None = None,
    kernel_symbols: Sequence[tuple[str, int, int]] = KERNEL_SYMBOLS,
    info_entries: Sequence[Mapping[str, Any]] | None = None,
    modules: Sequence[str] = ("com.example.alpha", "com.example.beta"),
    linkedit_slices: Mapping[str, tuple[int, int] | None] | None = None,
    linkinfo_slices: Mapping[str, tuple[int, int]] | None = None,
    text_words: Mapping[str, Sequence[int]] | None = None,
    data_words: Mapping[str, Sequence[int]] | None = None,
    personalities: Mapping[str, Mapping[str, Any]] | None = None,
    module_symbols: Mapping[str, Sequence[tuple[str, str, int]]] | None = None,
    gap: int = 0,
    extra_sections: Mapping[str, Mapping[str, Sequence[tuple[str, int, int]]]] | None = None,
    region_sizes: Mapping[str, int] | None = None,
    region_gaps: Mapping[str, int] | None = None,
    module_offsets: Mapping[str, Mapping[str, int]] | None = None,
    segment_bytes: Mapping[tuple[str, str], bytes] | None = None,
) -> tuple[bytes, dict[str, Any]]:
    """Build an ``MH_FILESET`` collection and the addresses a test wants to name.

    ``linkedit_slices`` maps a module to its ``__LINKEDIT`` slice of the root's ``__LINKEDIT`` as
    ``(offset, size)``; a module mapped to ``None`` gets the legacy empty ``__LINKEDIT``.  Without
    the parameter every module shares :data:`DEFAULT_LINKEDIT_SLICE`, as in a real collection.

    ``linkinfo_slices`` maps a module to a ``__LINKINFO`` segment slice ``(offset, size)`` inside
    the root's ``__LINKEDIT`` region, letting a test create an interior hole in ``__PLK_LINKEDIT``.

    ``text_words`` maps a module to the instruction words to place at the start of its
    ``__TEXT_EXEC,__text`` section.  A module named there is built as arm64e
    (``CPU_SUBTYPE_ARM64E``); when its word list is non-empty the ``__text`` section is also
    flagged as instructions, which is what makes a rewriter scan it.  Modules not named stay plain
    arm64 with no instruction section, the shape the tool also accepts.

    ``data_words`` maps a module to words placed at the start of its ``__DATA,__data`` section,
    which carries no instruction flag: a word there that looks like a ``bl`` must never be
    mistaken for one.  At most four words fit before the module's ``kmod_info``.

    ``module_symbols`` maps a module to ``(name, segment, offset)`` triples the module's own
    ``LC_SYMTAB`` defines, at that offset into that segment; a module given symbols also grows one
    load command, so a collection without them is byte for byte the one this fixture always built.

    ``extra_sections`` maps a module to a mapping of segment to extra ``(name, offset, size)``
    sections declared inside it, past its one built-in section -- ``__TEXT,__fips_hmacs`` of
    :data:`CORECRYPTO_IDENTIFIER` is the shape it exists for.  The extra sections' bytes are left
    zero; a test writes them itself.  They shift the section ordinals of the segments after the
    one they land in, so a module with extra sections takes no ``module_symbols``.

    ``gap`` (a 16 KiB multiple) moves every root region from ``__DATA_CONST`` up -- and every
    module segment, kernel segment and kernel symbol in them -- ``gap`` bytes higher in the address
    space, file offsets unchanged, so the closure's ``__PRELINK_TEXT`` family is followed by free
    address space, as in a real collection.  Addresses a caller gives in the gap-less layout (site
    targets, ``kernel_symbols``) move the same way; the branch fixtures assume no gap.  With
    ``gap=0`` the collection is byte for byte the one this fixture always built.

    ``region_sizes``, ``region_gaps``, ``module_offsets`` and ``segment_bytes`` override root
    region sizes, inter-region virtual-address gaps, per-module within-region segment offsets and
    initial module segment bytes; when all four are omitted the collection is byte for byte the
    one this fixture always built.
    """
    if gap % PAGE:
        raise ValueError(f"gap {gap:#x} is not a 16 KiB multiple")
    custom_layout = any(x is not None for x in (region_sizes, region_gaps, module_offsets))
    regions, total_size = _layout_regions(gap, region_sizes, region_gaps)
    container = Container(total_size, gap=gap, regions=regions)
    # Recognisable linkedit content keyed by the file offset, so a test can tell which
    # collection byte landed where in an emitted image.  The symtab and the chained-fixup payload
    # are written over it below, as in a real linkedit.
    linkedit_vmaddr, linkedit_start, linkedit_region_size = regions["__LINKEDIT"]
    container.data[linkedit_start : linkedit_start + linkedit_region_size] = bytes(
        offset & 0xFF for offset in range(linkedit_start, linkedit_start + linkedit_region_size)
    )
    bases = {
        identifier: COLLECTION_BASE + MODULE_LAYOUT[identifier]["__TEXT"] for identifier in modules
    }
    bases.update(module_bases or {})
    addresses: dict[str, Any] = {
        "bases": dict(bases),
        "kmod": {},
        "sites": [],
        "linkedit": {},
        "segments": {},
    }
    entries: list[tuple[str, int, int]] = []

    kernel_code_vmaddr, kernel_code_fileoff, _ = regions["__TEXT_EXEC"]
    kernel_data_vmaddr, kernel_data_fileoff, _ = regions["__DATA"]
    kernel_commands = bytearray()
    for name, address, size, file_offset, max_prot, init_prot, section in (
        # Every segment of the kernel entry carries one section, so a symbol's n_sect ordinal is
        # __TEXT = 1, __TEXT_EXEC = 2, __DATA = 3, as in the symbols above.
        ("__TEXT", COLLECTION_BASE, 0x4000, KERNEL_HEADER_OFFSET, 1, 1, "__const"),
        (
            "__TEXT_EXEC",
            kernel_code_vmaddr,
            0x800,
            kernel_code_fileoff,
            5,
            5,
            "__text",
        ),
        (
            "__DATA",
            kernel_data_vmaddr,
            0x800,
            kernel_data_fileoff,
            3,
            3,
            "__data",
        ),
        (
            "__LINKEDIT",
            linkedit_vmaddr,
            linkedit_region_size,
            linkedit_start,
            1,
            1,
            None,
        ),
    ):
        sections = (
            () if section is None else (section_record(section, name, address, size, file_offset),)
        )
        kernel_commands += segment_command(
            name,
            address,
            size,
            file_offset,
            0x4000 - KERNEL_HEADER_OFFSET if name == "__TEXT" else size,
            max_protection=max_prot,
            initial_protection=init_prot,
            sections=sections,
        )
    if custom_layout and kernel_symbols is KERNEL_SYMBOLS:
        placed_kernel_symbols = [
            ("_kernel_alpha", kernel_code_vmaddr + 0x08, 2),
            ("_kernel_beta", kernel_code_vmaddr + 0x40, 2),
        ]
    else:
        placed_kernel_symbols = [
            (name, _moved(value, gap), section) for name, value, section in kernel_symbols
        ]
    nlist, strings = symbol_table(
        [(name, value, section, True) for name, value, section in placed_kernel_symbols]
    )
    symtab_offset = linkedit_start + 0x100
    kernel_commands += symtab_command(
        symtab_offset, len(placed_kernel_symbols), symtab_offset + len(nlist), len(strings)
    )
    container.data[symtab_offset : symtab_offset + len(nlist)] = nlist
    container.data[symtab_offset + len(nlist) : symtab_offset + len(nlist) + len(strings)] = strings
    container.set(
        COLLECTION_BASE + KERNEL_HEADER_OFFSET,
        mach_header(MH_EXECUTE, 5, len(kernel_commands)) + kernel_commands,
    )
    entries.append(("com.apple.kernel", COLLECTION_BASE, KERNEL_HEADER_OFFSET))

    module_symtab_offset = linkedit_start + MODULE_SYMTAB_OFFSET
    seg_addresses: dict[str, dict[str, int]] = {}
    for identifier in modules:
        base = bases[identifier]
        layout = MODULE_LAYOUT[identifier]
        words = (text_words or {}).get(identifier, ())
        arm64e = text_words is not None and identifier in text_words
        commands = bytearray()
        seg_addresses[identifier] = {}
        seg_file_offsets: dict[str, int] = {}
        for name in ("__TEXT", "__TEXT_EXEC", "__DATA_CONST", "__DATA"):
            if custom_layout:
                region = _region_of(name)
                reg_vmaddr, reg_fileoff, _reg_size = regions[region]
                default_within = layout[name] - ROOT_SEGMENTS[region]
                within = (module_offsets or {}).get(identifier, {}).get(name, default_within)
                address = reg_vmaddr + within
                file_offset = reg_fileoff + within
                if name == "__TEXT":
                    base = address
            else:
                address = base + layout[name] - layout["__TEXT"] + _segment_gap(name, gap)
                file_offset = layout[name]
            seg_addresses[identifier][name] = address
            seg_file_offsets[name] = file_offset
            size = MODULE_SIZE[name]
            max_prot, init_prot = MODULE_PROTECTION[name]
            flags = TEXT_SECTION_FLAGS if name == "__TEXT_EXEC" and words else 0
            sections = [
                section_record(MODULE_SECTION[name], name, address, size, file_offset, flags=flags)
            ]
            extras = (extra_sections or {}).get(identifier, {}).get(name, ())
            for extra_name, extra_offset, extra_size in extras:
                if not (extra_offset >= 0 and extra_offset + extra_size <= size):
                    raise ValueError(
                        f"extra section {name},{extra_name} of {identifier} at {extra_offset:#x}"
                        f"+{extra_size:#x} is outside the {size:#x}-byte segment"
                    )
                sections.append(
                    section_record(
                        extra_name,
                        name,
                        address + extra_offset,
                        extra_size,
                        file_offset + extra_offset,
                    )
                )
            commands += segment_command(
                name,
                address,
                size,
                file_offset,
                size,
                max_protection=max_prot,
                initial_protection=init_prot,
                sections=sections,
            )
            custom_bytes = (segment_bytes or {}).get((identifier, name))
            if custom_bytes is not None:
                if len(custom_bytes) > size:
                    raise ValueError(
                        f"segment_bytes for {identifier} {name} is {len(custom_bytes):#x} bytes, "
                        f"larger than {size:#x}"
                    )
                container.data[file_offset : file_offset + len(custom_bytes)] = custom_bytes
        addresses["segments"][identifier] = dict(seg_addresses[identifier])
        ncmds = 5
        if linkinfo_slices and identifier in linkinfo_slices:
            li_offset, li_size = linkinfo_slices[identifier]
            commands += segment_command(
                "__LINKINFO",
                linkedit_vmaddr + li_offset,
                li_size,
                linkedit_start + li_offset,
                li_size,
            )
            ncmds += 1
        slice_offset, slice_size = _linkedit_slice(linkedit_slices, identifier)
        linkedit_address = linkedit_vmaddr + slice_offset
        linkedit_file_offset = linkedit_start + slice_offset
        commands += segment_command(
            "__LINKEDIT", linkedit_address, slice_size, linkedit_file_offset, slice_size
        )
        addresses["linkedit"][identifier] = {
            "address": linkedit_address,
            "file_offset": linkedit_file_offset,
            "size": slice_size,
        }
        declared = (module_symbols or {}).get(identifier, ())
        if declared:
            placed = [
                (
                    name,
                    seg_addresses[identifier][segment] + offset,
                    MODULE_ORDINAL[segment],
                )
                for name, segment, offset in declared
            ]
            module_nlist, module_strings = symbol_table(
                [(name, value, ordinal, True) for name, value, ordinal in placed]
            )
            strings_offset = module_symtab_offset + len(module_nlist)
            commands += symtab_command(
                module_symtab_offset, len(declared), strings_offset, len(module_strings)
            )
            container.data[module_symtab_offset:strings_offset] = module_nlist
            container.data[strings_offset : strings_offset + len(module_strings)] = module_strings
            module_symtab_offset += align(len(module_nlist) + len(module_strings), 8)
            addresses.setdefault("module_symbols", {})[identifier] = {
                name: value for name, value, _ordinal in placed
            }
            ncmds += 1
        container.set(
            base,
            mach_header(
                MH_KEXT_BUNDLE,
                ncmds,
                len(commands),
                subtype=CPU_SUBTYPE_ARM64E if arm64e else 0,
            )
            + commands,
        )
        if words:
            packed = b"".join(struct.pack("<I", word) for word in words)
            start = seg_file_offsets["__TEXT_EXEC"]
            container.data[start : start + len(packed)] = packed
        module_data_words = (data_words or {}).get(identifier, ())
        if module_data_words:
            packed = b"".join(struct.pack("<I", word) for word in module_data_words)
            if len(packed) > 0x10:
                raise ValueError(
                    f"{identifier} has more data words than fit before its kmod_info at +0x10"
                )
            start = seg_file_offsets["__DATA"]
            container.data[start : start + len(packed)] = packed
        kmod = seg_addresses[identifier]["__DATA"] + 0x10
        container.set(kmod, _kmod_info(identifier, base))
        addresses["kmod"][identifier] = kmod
        entries.append((identifier, base, seg_file_offsets["__TEXT"]))
        addresses["bases"][identifier] = base

    starts: dict[str, dict[int, int]] = {}
    for region, page, chunk in _chain_pages(
        sites, seg_addresses, regions, gap, custom_layout=custom_layout
    ):
        for index, item in enumerate(chunk):
            following = chunk[index + 1] if index + 1 < len(chunk) else None
            step = (following[0] - item[0]) // 4 if following else 0
            container.set_word(item[0], chained_pointer(item[1], COLLECTION_BASE, next_words=step))
            addresses["sites"].append({"module": item[2], "address": item[0], "target": item[1]})
        starts.setdefault(region, {})[page] = chunk[0][0] % PAGE
    chained = chained_starts(
        [
            (regions[region][0] - COLLECTION_BASE, 0, dict(pages))
            for region, pages in starts.items()
        ],
        pointer_format=pointer_format,
    )
    chained_offset = linkedit_start + 0x2000
    container.data[chained_offset : chained_offset + len(chained)] = chained

    entries_payload = (
        info_entries
        if info_entries is not None
        else default_entries(modules, addresses, personalities)
    )
    container.set(regions["__PRELINK_INFO"][0], _prelink_info(entries_payload))
    root_commands = bytearray()
    for name, (address, offset, size) in regions.items():
        sections = (
            ()
            if name == "__LINKEDIT"
            else (section_record(_root_section(name), name, address, size, offset),)
        )
        root_commands += segment_command(
            name,
            address,
            size,
            offset,
            size,
            max_protection=3,
            initial_protection=3,
            sections=sections,
        )
    root_commands += struct.pack("<IIII", LC_DYLD_CHAINED_FIXUPS, 16, chained_offset, len(chained))
    for identifier, address, file_offset in entries:
        root_commands += fileset_entry(identifier, address, file_offset)
    container.set(
        COLLECTION_BASE,
        mach_header(MH_FILESET, len(ROOT_SEGMENTS) + 1 + len(entries), len(root_commands))
        + root_commands,
    )
    addresses["kernel"] = {name: value for name, value, _section in placed_kernel_symbols}
    addresses["collection_base"] = COLLECTION_BASE
    addresses["regions"] = {name: address for name, (address, _offset, _size) in regions.items()}
    return bytes(container.data), addresses


def _chain_pages(
    sites: Sequence[Site],
    seg_addresses: Mapping[str, Mapping[str, int]],
    regions: Mapping[str, tuple[int, int, int]],
    gap: int = 0,
    *,
    custom_layout: bool = False,
) -> Iterable[tuple[str, int, list[tuple[int, int, str]]]]:
    """Group sites by the root region and page that back them, lowest address first."""
    grouped: dict[tuple[str, int], list[tuple[int, int, str]]] = {}
    for site in sites:
        address = seg_addresses[site.module][site.segment] + site.offset
        region = _region_of(site.segment)
        target = site.target if custom_layout else _moved(site.target, gap)
        grouped.setdefault((region, address // PAGE), []).append((address, target, site.module))
    ordered = sorted(grouped.items(), key=lambda item: (ROOT_SEGMENTS[item[0][0]], item[0][1]))
    for (region, page), chunk in ordered:
        base = regions[region][0]
        yield region, page - base // PAGE, sorted(chunk)


def _region_gap(name: str, gap: int) -> int:
    """How far ``gap`` moves the root region ``name``: the regions from __DATA_CONST up move."""
    return gap if ROOT_SEGMENTS[name] >= ROOT_SEGMENTS["__DATA_CONST"] else 0


def _segment_gap(segment: str, gap: int) -> int:
    """How far ``gap`` moves a module segment: every one but __TEXT (in __PRELINK_TEXT) moves."""
    return 0 if segment == "__TEXT" else gap


def _moved(address: int, gap: int) -> int:
    """An address of the gap-less layout, where ``gap`` puts it."""
    if gap and address >= COLLECTION_BASE + ROOT_SEGMENTS["__DATA_CONST"]:
        return address + gap
    return address


def _root_section(name: str) -> str:
    if name in ("__TEXT", "__PRELINK_TEXT", "__TEXT_EXEC"):
        return "__text"
    if name == "__PRELINK_INFO":
        return "__info"
    return "__data"


def _region_of(segment: str) -> str:
    return {
        "__TEXT": "__PRELINK_TEXT",
        "__TEXT_EXEC": "__TEXT_EXEC",
        "__DATA_CONST": "__DATA_CONST",
        "__DATA": "__DATA",
    }[segment]


def _linkedit_slice(
    slices: Mapping[str, tuple[int, int] | None] | None, identifier: str
) -> tuple[int, int]:
    """The ``__LINKEDIT`` slice of ``identifier``: shared by default, empty on ``None``."""
    if slices is None:
        return DEFAULT_LINKEDIT_SLICE
    value = slices.get(identifier, DEFAULT_LINKEDIT_SLICE)
    if value is None:
        return (DEFAULT_LINKEDIT_SLICE[0], 0)
    return value


def _kmod_info(identifier: str, address: int) -> bytes:
    blob = bytearray(KMOD_INFO_SIZE)
    struct.pack_into("<II", blob, 8, 1, 0xFFFFFFFF)
    name = identifier.replace(".", "-").encode()
    blob[16 : 16 + len(name)] = name
    blob[80] = ord("1")
    struct.pack_into("<i", blob, 144, -1)
    struct.pack_into("<Q", blob, KMOD_ADDRESS_OFFSET, address)
    return bytes(blob)


def default_entries(
    modules: Sequence[str],
    addresses: Mapping[str, Any],
    personalities: Mapping[str, Mapping[str, Any]] | None = None,
) -> list[dict[str, Any]]:
    """The ``__PRELINK_INFO`` entries of a fixture collection.

    ``personalities`` maps a module to the ``IOKitPersonalities`` dictionary its entry carries, the
    way a driver kext names the hardware it claims; a module not named declares none.
    """
    entries: list[dict[str, Any]] = []
    for identifier in modules:
        libraries = {"com.apple.kpi.libkern": "8.0.0"}
        if identifier not in ("com.example.alpha", CORECRYPTO_IDENTIFIER):
            libraries["com.example.alpha"] = "1.0.0"
        entry: dict[str, Any] = {
            "CFBundleIdentifier": identifier,
            "CFBundleExecutable": identifier.rsplit(".", 1)[-1],
            "OSBundleLibraries": libraries,
            "_PrelinkExecutableLoadAddr": addresses["bases"][identifier],
            "_PrelinkExecutableSize": MODULE_SIZE["__TEXT"],
            "_PrelinkKmodInfo": addresses["kmod"][identifier],
        }
        if personalities and identifier in personalities:
            entry["IOKitPersonalities"] = {
                name: dict(value) for name, value in personalities[identifier].items()
            }
        entries.append(entry)
    entries.append(
        {
            "CFBundleIdentifier": "com.apple.kpi.libkern",
            "OSKernelResource": True,
            "CFBundleVersion": "8.0.0",
        }
    )
    return entries


def _prelink_info(entries: Sequence[Mapping[str, Any]]) -> bytes:
    return write_prelink_info(
        {
            "_PrelinkInfoDictionary": [dict(entry) for entry in entries],
            "_PrelinkKCID": bytes(range(16)),
        }
    )


__all__ = [
    "COLLECTION_BASE",
    "CORECRYPTO_IDENTIFIER",
    "EXTERNAL_SEGMENTS",
    "KEXT_KERNEL_IMPORT",
    "KEXT_LOCAL_FUNCTION",
    "KEXT_MODULE_IMPORT",
    "KextReloc",
    "external_kext",
    "external_plist",
    "CPU_SUBTYPE_ARM64E",
    "DEFAULT_LINKEDIT_SLICE",
    "KERNEL_CODE",
    "KERNEL_DATA",
    "KERNEL_SYMBOLS",
    "KMOD_ADDRESS_OFFSET",
    "MODULE_LAYOUT",
    "MODULE_SIZE",
    "NATIVE_BASE",
    "NATIVE_PRELINK_TEXT",
    "NATIVE_SYMBOLS",
    "NOP",
    "PAGE",
    "ROOT_SEGMENTS",
    "ROOT_LINKEDIT_SIZE",
    "TEXT_SECTION_FLAGS",
    "Container",
    "Scene",
    "Site",
    "branch_scene",
    "branch_words",
    "chained_pointer",
    "chained_starts",
    "collection",
    "default_entries",
    "encode_adrp",
    "encode_b",
    "encode_bl",
    "fileset_entry",
    "mach_header",
    "module_address",
    "MARKER_SYMBOL",
    "MH_FILESET",
    "MODULE_ORDINAL",
    "nat_kernel",
    "metaclass_symbol",
    "scene",
    "section_record",
    "segment_command",
    "symbol_table",
    "symtab_command",
]


def module_address(module: str, segment: str, offset: int = 0, *, gap: int = 0) -> int:
    """Collection address of ``offset`` bytes into one module segment (of a ``gap`` collection)."""
    layout = MODULE_LAYOUT[module]
    return COLLECTION_BASE + layout[segment] + offset + _segment_gap(segment, gap)


def metaclass_symbol(class_name: str) -> str:
    """The Itanium mangling of ``class_name::gMetaClass``, which registers an IOKit class."""
    return f"__ZN{len(class_name)}{class_name}10gMetaClassE"


def scene(
    *,
    sites: Sequence[Site] | None = None,
    pointer_format: int = 8,
    module_bases: Mapping[str, int] | None = None,
    kernel_symbols: Sequence[tuple[str, int, int]] = KERNEL_SYMBOLS,
    info_entries: Sequence[Mapping[str, Any]] | None = None,
    modules: Sequence[str] = ("com.example.alpha", "com.example.beta"),
    linkedit_slices: Mapping[str, tuple[int, int] | None] | None = None,
    linkinfo_slices: Mapping[str, tuple[int, int]] | None = None,
    text_words: Mapping[str, Sequence[int]] | None = None,
    data_words: Mapping[str, Sequence[int]] | None = None,
    personalities: Mapping[str, Mapping[str, Any]] | None = None,
    module_symbols: Mapping[str, Sequence[tuple[str, str, int]]] | None = None,
    native_symbols: Sequence[tuple[str, int, int, bool]] | None = None,
    marker: int = 1,
    slack: int = SLACK,
    gap: int = 0,
    extra_sections: Mapping[str, Mapping[str, Sequence[tuple[str, int, int]]]] | None = None,
    region_sizes: Mapping[str, int] | None = None,
    region_gaps: Mapping[str, int] | None = None,
    module_offsets: Mapping[str, Mapping[str, int]] | None = None,
    segment_bytes: Mapping[tuple[str, str], bytes] | None = None,
) -> Scene:
    """A kernel plus a collection, with one pointer site of each interesting kind by default.

    ``module_symbols`` gives a module of the collection symbols of its own, and ``native_symbols``
    replaces the native kernel's table; both default to the fixture's own, so a scene that names
    neither is the same scene this fixture always built.  ``gap``, ``extra_sections``,
    ``region_sizes``, ``region_gaps``, ``module_offsets``, ``segment_bytes`` and
    ``linkinfo_slices`` go to :func:`collection`.
    """
    if sites is None:
        if any(x is not None for x in (region_sizes, region_gaps, module_offsets)):
            regions, _ = _layout_regions(gap, region_sizes, region_gaps)

            def seg_addr(module: str, seg: str, offset: int) -> int:
                region = _region_of(seg)
                default_within = MODULE_LAYOUT[module][seg] - ROOT_SEGMENTS[region]
                within = (module_offsets or {}).get(module, {}).get(seg, default_within)
                return regions[region][0] + within + offset

            kernel_code = regions["__TEXT_EXEC"][0]
            sites = (
                Site(
                    "com.example.alpha",
                    "__DATA_CONST",
                    0x08,
                    seg_addr("com.example.alpha", "__TEXT", 0x10),
                ),
                Site(
                    "com.example.alpha",
                    "__DATA",
                    0x100,
                    seg_addr("com.example.beta", "__TEXT_EXEC", 0x18),
                ),
                Site("com.example.beta", "__DATA_CONST", 0x08, kernel_code + 0x08),
                Site("com.example.beta", "__DATA", 0x100, kernel_code + 0x40),
            )
        else:
            sites = (
                Site(
                    "com.example.alpha",
                    "__DATA_CONST",
                    0x08,
                    module_address("com.example.alpha", "__TEXT", 0x10),
                ),
                Site(
                    "com.example.alpha",
                    "__DATA",
                    0x100,
                    module_address("com.example.beta", "__TEXT_EXEC", 0x18),
                ),
                Site("com.example.beta", "__DATA_CONST", 0x08, KERNEL_CODE + 0x08),
                Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x40),
            )
    collection_bytes, addresses = collection(
        sites=sites,
        pointer_format=pointer_format,
        module_bases=module_bases,
        kernel_symbols=kernel_symbols,
        info_entries=info_entries,
        modules=modules,
        linkedit_slices=linkedit_slices,
        linkinfo_slices=linkinfo_slices,
        text_words=text_words,
        data_words=data_words,
        personalities=personalities,
        module_symbols=module_symbols,
        gap=gap,
        extra_sections=extra_sections,
        region_sizes=region_sizes,
        region_gaps=region_gaps,
        module_offsets=module_offsets,
        segment_bytes=segment_bytes,
    )
    return Scene(
        kernel=nat_kernel(marker=marker, slack=slack, symbols=native_symbols),
        collection=collection_bytes,
        addresses=addresses,
    )


def encode_b(pc: int, target: int) -> int:
    """A ``B`` word at ``pc`` branching to ``target``."""
    return _encode_branch(0x14000000, pc, target)


def encode_bl(pc: int, target: int) -> int:
    """A ``BL`` word at ``pc`` calling ``target``."""
    return _encode_branch(0x94000000, pc, target)


def _encode_branch(opcode: int, pc: int, target: int) -> int:
    displacement = target - pc
    if displacement % 4 or not -(1 << 27) <= displacement < 1 << 27:
        raise ValueError(f"target {target:#x} is not a B/BL displacement from pc {pc:#x}")
    return opcode | ((displacement // 4) & 0x3FFFFFF)


def encode_adrp(pc: int, page: int) -> int:
    """An ``ADRP`` word at ``pc`` (Rd = x0) whose page target is ``page``."""
    delta = (page - (pc & ~0xFFF)) >> 12
    if not -(1 << 20) <= delta < 1 << 20:
        raise ValueError(f"page {page:#x} is not an ADRP displacement from pc {pc:#x}")
    imm = delta & 0x1FFFFF
    return 0x90000000 | ((imm & 0x3) << 29) | ((imm >> 2) << 5)


def branch_words(
    module: str = "com.example.alpha",
    *,
    kernel_branch: bool = True,
    closure_branch: bool = True,
    non_symbol: bool = True,
    other_kext: bool = True,
    adrp_outside: bool = True,
    adrp_inside: bool = True,
    mid_symbol: bool = False,
) -> tuple[dict[str, list[int]], dict[str, list[int]], dict[str, int]]:
    """The branch words of ``module``'s ``__text``, plus one bl-looking word in its ``__data``.

    Returns ``(text_words, data_words, offsets)`` for :func:`collection`: the instruction words
    sit at consecutive offsets of the module's ``__TEXT_EXEC,__text``, each encoded for its own
    pc, ``offsets`` maps each kind to its byte offset among them, and the data word sits at the
    start of its ``__DATA,__data``, a section without instruction flags.  The kinds, each
    switchable:

    * ``kernel_branch``: a ``bl`` to the collection kernel's ``_kernel_alpha`` at
      ``KERNEL_CODE + 0x08`` -- a symbol start the native kernel also exports, at another address;
    * ``closure_branch``: a ``bl`` to ``com.example.beta``'s ``__TEXT_EXEC``, another module of the
      closure;
    * ``non_symbol``: a ``b`` to ``KERNEL_CODE`` itself, where no kernel symbol starts;
    * ``other_kext``: a ``bl`` into ``com.example.gamma``, a module of the collection that a
      closure rooted at ``com.example.beta`` does not reach;
    * ``adrp_outside`` / ``adrp_inside``: an ``adrp`` to the kernel's page / to the module's own
      page;
    * ``mid_symbol``: a ``bl`` to ``KERNEL_CODE + 0x10``, the middle of the kernel symbol
      ``_kernel_alpha`` (which runs to ``_kernel_beta`` at ``+0x40``) -- the shape of a data word
      of a table inside ``__text`` that the branch scan would refuse unless its site is listed as
      a data word.
    """
    base = module_address(module, "__TEXT_EXEC", 0)
    planned: list[tuple[str, int]] = []
    if kernel_branch:
        planned.append(("kernel_bl", encode_bl(base + 4 * len(planned), KERNEL_CODE + 0x08)))
    if closure_branch:
        planned.append(
            (
                "closure_bl",
                encode_bl(
                    base + 4 * len(planned),
                    module_address("com.example.beta", "__TEXT_EXEC", 0x18),
                ),
            )
        )
    if non_symbol:
        planned.append(("non_symbol_b", encode_b(base + 4 * len(planned), KERNEL_CODE)))
    if other_kext:
        planned.append(
            (
                "other_kext_bl",
                encode_bl(
                    base + 4 * len(planned),
                    module_address("com.example.gamma", "__TEXT_EXEC", 0x20),
                ),
            )
        )
    if adrp_outside:
        planned.append(("adrp_outside", encode_adrp(base + 4 * len(planned), KERNEL_CODE)))
    if adrp_inside:
        planned.append(("adrp_inside", encode_adrp(base + 4 * len(planned), base & ~0xFFF)))
    if mid_symbol:
        planned.append(("mid_symbol", encode_bl(base + 4 * len(planned), KERNEL_CODE + 0x10)))
    words = [word for _kind, word in planned]
    words.append(NOP)
    offsets = {kind: 4 * index for index, (kind, _word) in enumerate(planned)}
    text_words = {module: words}
    data_words = {module: [encode_bl(module_address(module, "__DATA", 0), KERNEL_CODE + 0x08)]}
    return text_words, data_words, offsets


def branch_scene(
    *,
    kernel_branch: bool = True,
    closure_branch: bool = True,
    non_symbol: bool = True,
    other_kext: bool = True,
    adrp_outside: bool = True,
    adrp_inside: bool = True,
    mid_symbol: bool = False,
    modules: Sequence[str] = ("com.example.alpha", "com.example.beta", "com.example.gamma"),
    **scene_kwargs: Any,
) -> Scene:
    """A scene whose alpha module carries the branch words of :func:`branch_words`.

    The collection holds a third module, ``com.example.gamma``, which the closure rooted at
    ``com.example.beta`` does not reach.  The word offsets are in the scene's addresses under
    ``branch_offsets``.  Every other keyword goes to :func:`scene`.
    """
    text_words, data_words, offsets = branch_words(
        "com.example.alpha",
        kernel_branch=kernel_branch,
        closure_branch=closure_branch,
        non_symbol=non_symbol,
        other_kext=other_kext,
        adrp_outside=adrp_outside,
        adrp_inside=adrp_inside,
        mid_symbol=mid_symbol,
    )
    built = scene(modules=modules, text_words=text_words, data_words=data_words, **scene_kwargs)
    built.addresses["branch_offsets"] = offsets
    return built


# A kext of ours, as `ld -kext -segaddr` links it (ADR 0020): five segments, the header and load
# commands at the start of __TEXT, 64-bit pointer relocations in LC_DYSYMTAB.
EXTERNAL_SEGMENTS = ("__TEXT", "__TEXT_EXEC", "__DATA_CONST", "__DATA", "__LINKEDIT")
EXTERNAL_SECTIONS = {
    "__TEXT": "__const",
    "__TEXT_EXEC": "__text",
    "__DATA_CONST": "__const",
    "__DATA": "__data",
}
EXTERNAL_PROTECTION = {
    "__TEXT": (1, 1),
    "__TEXT_EXEC": (5, 5),
    "__DATA_CONST": (3, 3),
    "__DATA": (3, 3),
    "__LINKEDIT": (1, 1),
}
# Section ordinals of the kext's own table, in the order its sections are written.
EXTERNAL_ORDINAL = {"__TEXT": 1, "__TEXT_EXEC": 2, "__DATA_CONST": 3, "__DATA": 4}
# __TEXT's section starts past the header and load commands, as the linker lays it out.
EXTERNAL_TEXT_SECTION_OFFSET = 0x1000
KEXT_KERNEL_IMPORT = "_kernel_alpha"  # the fixture kernel exports it (NATIVE_SYMBOLS)
KEXT_MODULE_IMPORT = "_beta_export"  # a module of the closure defines it (module_symbols)
KEXT_LOCAL_FUNCTION = "_dtv_local_function"
LC_DYSYMTAB = 0xB
LC_FUNCTION_STARTS = 0x26
LC_UUID = 0x1B
N_EXT = 0x01


@dataclass(frozen=True)
class KextReloc:
    """One relocation of a synthetic kext: a slot at ``offset`` bytes into ``segment``.

    With ``symbol`` it is an external relocation of that name and ``value`` is the addend the slot
    holds; without one it is a local relocation of section ``section`` (an ordinal of the kext's
    own table) and ``value`` is the final address the slot holds.  ``r_type``, ``length``,
    ``pcrel``, ``scattered`` and ``extern`` let a test write what the placer must refuse.
    """

    segment: str
    offset: int
    value: int = 0
    symbol: str | None = None
    section: int = EXTERNAL_ORDINAL["__TEXT_EXEC"]
    r_type: int = 0
    length: int = 3
    pcrel: int = 0
    scattered: bool = False
    extern: bool | None = None


def external_kext(
    plan: Mapping[str, int],
    *,
    sizes: Mapping[str, int] | None = None,
    file_sizes: Mapping[str, int] | None = None,
    imports: Sequence[str] = (KEXT_KERNEL_IMPORT, KEXT_MODULE_IMPORT),
    relocations: Sequence[KextReloc] | None = None,
    kmod_info: bool = True,
    kmod_address: int = 0,
    subtype: int = 0,
    filetype: int = MH_KEXT_BUNDLE,
    segments: Sequence[str] = EXTERNAL_SEGMENTS,
) -> tuple[bytes, dict[str, Any]]:
    """An ``MH_KEXT_BUNDLE`` linked at ``plan`` (segment -> vmaddr), and the addresses it names.

    The kext defines a local function in ``__TEXT_EXEC`` and ``_kmod_info`` at the start of
    ``__DATA`` (its ``address`` field set to ``kmod_address``), imports ``imports`` as undefined
    external symbols, and carries by default four 64-bit pointer slots: a local one in
    ``__DATA_CONST`` that already holds the local function's address, and three external ones --
    the kernel's ``_kernel_alpha`` with no addend and with addend 8, and the closure's
    ``_beta_export`` with addend 0x20.  Every mapped segment is one 16 KiB page unless ``sizes``
    says otherwise; ``file_sizes`` makes a segment's tail zero-fill.  ``__LINKEDIT`` holds the
    relocations, an ``LC_FUNCTION_STARTS`` blob, the symbol table and its strings.
    """
    sizes = {name: PAGE for name in EXTERNAL_SEGMENTS if name != "__LINKEDIT"} | dict(sizes or {})
    local_function = plan["__TEXT_EXEC"] + 0x10
    kmod = plan["__DATA"]
    if relocations is None:
        relocations = (
            KextReloc("__DATA_CONST", 0x08, value=local_function),
            KextReloc("__DATA", 0x100, symbol=KEXT_KERNEL_IMPORT),
            KextReloc("__DATA", 0x108, value=0x20, symbol=KEXT_MODULE_IMPORT),
            KextReloc("__DATA_CONST", 0x10, value=8, symbol=KEXT_KERNEL_IMPORT),
        )
    symbols: list[tuple[str, int, int, int]] = [
        (KEXT_LOCAL_FUNCTION, N_SECT, EXTERNAL_ORDINAL["__TEXT_EXEC"], local_function)
    ]
    if kmod_info:
        symbols.append(("_kmod_info", N_SECT | N_EXT, EXTERNAL_ORDINAL["__DATA"], kmod))
    defined = len(symbols)
    symbols += [(name, N_EXT, 0, 0) for name in imports]
    index_of = {name: index for index, (name, _kind, _sect, _value) in enumerate(symbols)}

    mapped = [name for name in segments if name != "__LINKEDIT"]
    payloads: dict[str, bytearray] = {}
    for ordinal, name in enumerate(mapped):
        file_size = (file_sizes or {}).get(name, sizes[name])
        payloads[name] = bytearray(
            (offset * 7 + 0x31 * (ordinal + 1)) & 0xFF for offset in range(file_size)
        )
    if kmod_info:
        data = payloads["__DATA"]
        data[0:KMOD_INFO_SIZE] = _kmod_info("com.darwintv.example", kmod_address)
    for reloc in relocations:
        slot = payloads[reloc.segment]
        if reloc.offset + 8 <= len(slot):
            struct.pack_into("<Q", slot, reloc.offset, reloc.value)

    def relocation_entry(reloc: KextReloc) -> bytes:
        external = reloc.symbol is not None if reloc.extern is None else reloc.extern
        symbolnum = index_of[reloc.symbol] if reloc.symbol is not None else reloc.section
        address = plan[reloc.segment] + reloc.offset - plan["__TEXT"]
        if reloc.scattered:
            address |= 0x80000000
        info = (
            symbolnum
            | reloc.pcrel << 24
            | reloc.length << 25
            | int(external) << 27
            | reloc.r_type << 28
        )
        return struct.pack("<II", address, info)

    external_entries = b"".join(relocation_entry(r) for r in relocations if r.symbol is not None)
    local_entries = b"".join(relocation_entry(r) for r in relocations if r.symbol is None)
    function_starts = bytes([0x10, 0, 0, 0, 0, 0, 0, 0])
    nlist = bytearray()
    strings = bytearray(b"\0")
    for name, kind, section, value in symbols:
        nlist += struct.pack("<IBBHQ", len(strings), kind, section, 0, value)
        strings += name.encode() + b"\0"
    strings += bytes(align(len(strings), 8) - len(strings))

    # File layout: each mapped segment page-aligned after the previous one, then __LINKEDIT.
    file_offsets: dict[str, int] = {}
    cursor = 0
    for name in mapped:
        file_offsets[name] = cursor
        cursor = align(cursor + sizes[name], PAGE)
    linkedit_offset = cursor
    pieces = [external_entries, local_entries, function_starts, bytes(nlist), bytes(strings)]
    piece_offsets: list[int] = []
    linkedit = bytearray()
    for piece in pieces:
        piece_offsets.append(linkedit_offset + len(linkedit))
        linkedit += piece
        linkedit += bytes(align(len(linkedit), 8) - len(linkedit))
    extreloff, locreloff, starts_offset, symoff, stroff = piece_offsets
    linkedit_size = align(max(len(linkedit), 1), PAGE)

    commands = bytearray()
    for name in segments:
        max_prot, init_prot = EXTERNAL_PROTECTION[name]
        if name == "__LINKEDIT":
            commands += segment_command(
                name,
                plan[name],
                linkedit_size,
                linkedit_offset,
                len(linkedit),
                max_protection=max_prot,
                initial_protection=init_prot,
            )
            continue
        skip = EXTERNAL_TEXT_SECTION_OFFSET if name == "__TEXT" else 0
        file_size = len(payloads[name])
        commands += segment_command(
            name,
            plan[name],
            sizes[name],
            file_offsets[name],
            file_size,
            max_protection=max_prot,
            initial_protection=init_prot,
            sections=[
                section_record(
                    EXTERNAL_SECTIONS[name],
                    name,
                    plan[name] + skip,
                    sizes[name] - skip,
                    file_offsets[name] + skip,
                    flags=TEXT_SECTION_FLAGS if name == "__TEXT_EXEC" else 0,
                )
            ],
        )
    commands += symtab_command(symoff, len(symbols), stroff, len(strings))
    nexternal = sum(1 for r in relocations if r.symbol is not None)
    nlocal = len(relocations) - nexternal
    commands += struct.pack(
        "<20I",
        LC_DYSYMTAB,
        80,
        0,
        1,
        1,
        defined - 1,
        defined,
        len(symbols) - defined,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        extreloff,
        nexternal,
        locreloff,
        nlocal,
    )
    commands += struct.pack("<IIII", LC_FUNCTION_STARTS, 16, starts_offset, len(function_starts))
    commands += struct.pack("<II16s", LC_UUID, 24, bytes(range(0xA0, 0xB0)))
    ncmds = len(segments) + 4
    header = mach_header(filetype, ncmds, len(commands), subtype=subtype)
    if "__TEXT" in payloads:
        text = payloads["__TEXT"]
        if len(header) + len(commands) > EXTERNAL_TEXT_SECTION_OFFSET:
            raise ValueError("the kext's load commands run into its __TEXT section")
        text[0 : len(header) + len(commands)] = header + commands
    image = bytearray(linkedit_offset + len(linkedit))
    for name in mapped:
        image[file_offsets[name] : file_offsets[name] + len(payloads[name])] = payloads[name]
    image[linkedit_offset:] = linkedit
    addresses = {
        "segments": dict(plan),
        "kmod_info": kmod,
        "local_function": local_function,
        "header_end": plan["__TEXT"] + len(header) + len(commands),
        "relocations": [
            {
                "site": plan[r.segment] + r.offset,
                "symbol": r.symbol,
                "value": r.value,
            }
            for r in relocations
        ],
        "symoff": symoff,
        "linkedit_offset": linkedit_offset,
    }
    return bytes(image), addresses


def external_plist(
    *,
    identifier: str = "com.darwintv.example",
    executable: str = "DtvExample",
    libraries: Mapping[str, str] | None = None,
    personalities: Mapping[str, Mapping[str, Any]] | None = None,
) -> bytes:
    """The XML ``Info.plist`` of the synthetic kext of ours."""
    if libraries is None:
        libraries = {"com.example.beta": "1.0.0", "com.apple.kpi.libkern": "8.0.0"}
    info: dict[str, Any] = {
        "CFBundleIdentifier": identifier,
        "CFBundleExecutable": executable,
        "CFBundleVersion": "1.0.0",
        "OSBundleLibraries": dict(libraries),
    }
    if personalities is not None:
        info["IOKitPersonalities"] = {name: dict(value) for name, value in personalities.items()}
    return plistlib.dumps(info)
