"""Tests for the Mach-O side of :mod:`tools.prelink` on synthetic images."""

from __future__ import annotations

import struct

import pytest
from prelink_fixtures import (
    COLLECTION_BASE,
    KERNEL_CODE,
    KERNEL_DATA,
    KERNEL_SYMBOLS,
    MH_FILESET,
    NATIVE_BASE,
    PAGE,
    ROOT_SEGMENTS,
    Site,
    collection,
    mach_header,
    module_address,
    nat_kernel,
    segment_command,
    symbol_table,
    symtab_command,
)

from tools.prelink.errors import MachOError, SymbolError, UnsupportedFormat
from tools.prelink.macho import (
    LC_DYLD_CHAINED_FIXUPS,
    LC_FILESET_ENTRY,
    LC_SEGMENT_64,
    MASK_64,
    MH_EXECUTE,
    MH_KEXT_BUNDLE,
    PTR_ARM64E_KERNEL,
    Fixup,
    MachO,
    SymbolTable,
    align_up,
    sign_extend,
)


def test_native_kernel_reports_its_segments_and_symbols() -> None:
    kernel = MachO(nat_kernel())

    assert kernel.filetype == MH_EXECUTE
    assert [segment.name for segment in kernel.segments] == [
        "__TEXT",
        "__DATA_CONST",
        "__TEXT_EXEC",
        "__DATA",
        "__LINKEDIT",
        "__PRELINK_TEXT",
        "__PLK_TEXT_EXEC",
        "__PLK_DATA_CONST",
        "__PRELINK_DATA",
        "__PLK_LINKEDIT",
        "__PRELINK_INFO",
    ]
    assert kernel.segment("__PRELINK_TEXT").address == 0xFFFFFFF004004000
    assert kernel.segment("__PRELINK_TEXT").size == 0
    assert kernel.base_address == NATIVE_BASE
    table = SymbolTable(kernel)
    assert table.address_of("_kernel_alpha") == NATIVE_BASE + 0x8000 + 0x10
    assert table.names_at(NATIVE_BASE + 0xC000) == ("_kernel_gamma",)


def test_collection_entries_are_named_and_point_at_their_headers() -> None:
    raw, _addresses = collection()
    root = MachO(raw)

    assert root.filetype == MH_FILESET
    assert [entry.identifier for entry in root.entries] == [
        "com.apple.kernel",
        "com.example.alpha",
        "com.example.beta",
    ]
    assert root.command_count_of(LC_FILESET_ENTRY) == 3
    kernel_entry = MachO(raw, root.entry("com.apple.kernel").file_offset)
    assert kernel_entry.filetype == MH_EXECUTE
    assert SymbolTable(kernel_entry).address_of("_kernel_beta") == KERNEL_CODE + 0x40
    module = MachO(raw, root.entry("com.example.alpha").file_offset)
    assert module.filetype == MH_KEXT_BUNDLE
    assert module.base_address == root.entry("com.example.alpha").address


def test_chained_fixups_decode_targets_and_chain_steps() -> None:
    sites = (
        Site(
            "com.example.alpha",
            "__DATA_CONST",
            0x08,
            COLLECTION_BASE + ROOT_SEGMENTS["__TEXT"] + 0x10,
        ),
        Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x40),
    )
    raw, _addresses = collection(sites=sites)

    fixups = MachO(raw).fixups()

    assert [fixup.site for fixup in fixups] == sorted(fixup.site for fixup in fixups)
    assert [fixup.target for fixup in fixups] == [site.target for site in sites]
    assert all(fixup.pointer_format == 8 and fixup.target is not None for fixup in fixups)


def test_chained_fixups_refuse_a_pointer_format_they_do_not_read() -> None:
    raw, _addresses = collection(
        sites=(Site("com.example.alpha", "__DATA_CONST", 0x08, COLLECTION_BASE + 0x10),),
        pointer_format=2,
    )

    with pytest.raises(UnsupportedFormat, match="pointer format 2"):
        MachO(raw).fixups()


def test_chained_fixups_refuse_imports_instead_of_guessing_a_binding() -> None:
    raw, _addresses = collection(
        sites=(Site("com.example.alpha", "__DATA_CONST", 0x08, COLLECTION_BASE + 0x10),)
    )
    root = MachO(raw)
    command = root.command(LC_DYLD_CHAINED_FIXUPS)
    assert command is not None
    dataoff = struct.unpack_from("<I", raw, command[0] + 8)[0]
    mutated = bytearray(raw)
    struct.pack_into("<I", mutated, dataoff + 16, 3)  # imports_count

    with pytest.raises(UnsupportedFormat, match="imports"):
        MachO(bytes(mutated)).fixups()


def test_a_fileset_entry_that_uses_format_seven_kernel_pointers_decodes() -> None:
    # PTR_ARM64E_KERNEL: target 43 bits plus high8, next 11 bits, bind and auth bits.
    table = bytearray(struct.pack("<7I", 0, 28, 0, 0, 0, 1, 0))
    entry = struct.pack("<IHHQIH", 24, PAGE, PTR_ARM64E_KERNEL, ROOT_SEGMENTS["__TEXT_EXEC"], 0, 1)
    entry += struct.pack("<H", 0x10)
    table += struct.pack("<I", 1) + struct.pack("<I", 4 + 4) + entry
    raw, _addresses = collection()
    root = MachO(raw)
    command = root.command(LC_DYLD_CHAINED_FIXUPS)
    assert command is not None
    mutated = bytearray(raw)
    offset = struct.unpack_from("<I", raw, command[0] + 8)[0]
    mutated[offset : offset + len(table)] = table
    struct.pack_into("<I", mutated, command[0] + 12, len(table))
    site = COLLECTION_BASE + ROOT_SEGMENTS["__TEXT_EXEC"] + 0x10
    word = 0x1234  # target 43 bits, high8 clear, next 0, no bind, no auth
    mutated[site - COLLECTION_BASE : site - COLLECTION_BASE + 8] = struct.pack("<Q", word)

    fixups = MachO(bytes(mutated)).fixups()

    assert [fixup.pointer_format for fixup in fixups] == [PTR_ARM64E_KERNEL]
    assert fixups[0].target == COLLECTION_BASE + 0x1234


def test_a_kernel_cache_pointer_into_another_collection_is_counted_not_resolved() -> None:
    raw, _addresses = collection(
        sites=(Site("com.example.alpha", "__DATA_CONST", 0x08, COLLECTION_BASE + 0x10),)
    )
    site = module_address("com.example.alpha", "__DATA_CONST", 0x08)
    mutated = bytearray(raw)
    mutated[site - COLLECTION_BASE : site - COLLECTION_BASE + 8] = struct.pack("<Q", 1 << 30)

    fixups = MachO(bytes(mutated)).fixups()

    assert [fixup.cache_level for fixup in fixups] == [1]
    assert fixups[0].target is None


def test_a_truncated_load_command_is_refused_by_extent() -> None:
    broken = mach_header(MH_EXECUTE, 1, 8) + struct.pack("<II", LC_SEGMENT_64, 4)

    with pytest.raises(MachOError, match="extent"):
        MachO(broken)


def test_an_image_that_is_not_arm64_is_refused() -> None:
    image = bytearray(nat_kernel())
    struct.pack_into("<I", image, 4, 0x01000007)

    with pytest.raises(UnsupportedFormat, match="not arm64"):
        MachO(bytes(image))


def test_unbacked_addresses_and_absent_segments_are_named_errors() -> None:
    kernel = MachO(nat_kernel())

    with pytest.raises(MachOError, match="backing extents"):
        kernel.read(NATIVE_BASE + 0x100000, 4)
    with pytest.raises(MachOError, match="0 __KLDDATA segments"):
        kernel.segment("__KLDDATA")


def test_symbol_table_prefers_external_definitions_and_refuses_ambiguity() -> None:
    nlist, strings = symbol_table(
        [
            ("_twice", 0x1000, 1, False),
            ("_twice", 0x2000, 1, True),
            ("_ambiguous", 0x3000, 1, True),
            ("_ambiguous", 0x4000, 1, True),
            ("_local", 0x5000, 1, False),
        ]
    )
    commands = segment_command("__TEXT", NATIVE_BASE, 0x4000, 0x1000, 0x4000)
    commands += symtab_command(0x1000, 5, 0x1000 + len(nlist), len(strings))
    image = (
        mach_header(MH_EXECUTE, 2, len(commands)) + commands + bytes(0x1000 - 32 - len(commands))
    )
    image += nlist + strings

    table = SymbolTable(MachO(image))

    assert table.address_of("_twice") == 0x2000
    assert table.address_of("_local") == 0x5000
    with pytest.raises(SymbolError, match="2 addresses"):
        table.address_of("_ambiguous")
    with pytest.raises(SymbolError, match="not defined"):
        table.address_of("_absent")


def test_enclosing_finds_the_middle_of_a_symbol() -> None:
    kernel = MachO(nat_kernel())
    table = SymbolTable(kernel)
    inside = NATIVE_BASE + 0x8000 + 0x20

    enclosing = table.enclosing(inside)

    assert enclosing is not None
    assert enclosing.name == "_kernel_alpha"
    assert table.names_at(inside) == ()
    # The native kernel's __DATA starts with _kernel_gamma, so an address past it is inside that
    # symbol; the collection kernel's __DATA section carries no symbol at all.
    assert table.enclosing(NATIVE_BASE + 0xC000 + 0x100) is not None
    root = MachO(collection()[0])
    kernel_entry = MachO(root.data, root.entry("com.apple.kernel").file_offset)
    assert SymbolTable(kernel_entry).enclosing(KERNEL_DATA + 0x100) is None


def test_address_helpers_round_and_sign_extend() -> None:
    assert align_up(0x4001, 0x4000) == 0x8000
    assert align_up(0x4000, 0x4000) == 0x4000
    assert sign_extend(0xFFFFFF, 24) == -1
    with pytest.raises(ValueError, match="power of two"):
        align_up(1, 3)
    assert MASK_64 == (1 << 64) - 1
    assert KERNEL_SYMBOLS[0][0] == "_kernel_alpha"
    assert Fixup(site=0, target=1, pointer_format=8, authenticated=False).cache_level == 0
