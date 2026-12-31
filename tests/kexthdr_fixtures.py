"""Synthetic collections, kernels and kexts for the ``tools.kexthdr`` tests.

Every byte here is built by this module from the primitives of :mod:`tests.prelink_fixtures`; no
extract of Apple's collection or kernel enters the repository.  Three shapes are built:

* :func:`collection`: an ``MH_FILESET`` whose ``com.apple.kernel`` entry and kext entries each
  carry code, vtables whose slots are chained-fixup sites of the root (format 8,
  ``DYLD_CHAINED_PTR_64_KERNEL_CACHE``) and an ``LC_SYMTAB`` of their own;
* :func:`plain_kernel`: an unstripped ``MH_EXECUTE`` kernel whose vtables hold plain addresses;
* :func:`kext_bundle`: an ``MH_KEXT_BUNDLE`` shaped like ``ld -kext`` output, its vtable slots named
  by external relocations (by symbol index) and local ones (an address in the slot).

:func:`scene` assembles the default world of the tests: an ``IOService``-like root, ``Mfb`` (parent
the root), ``Legacy`` (parent ``Mfb``) and ``Para`` (a subclass of ``Legacy`` that implements its
pure slots), with the names, sizes and slots listed below.
"""

from __future__ import annotations

import struct
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Final

from tests.prelink_fixtures import (
    chained_pointer,
    chained_starts,
    fileset_entry,
    mach_header,
    section_record,
    segment_command,
    symbol_table,
    symtab_command,
)

MH_EXECUTE: Final = 2
MH_KEXT_BUNDLE: Final = 11
MH_FILESET: Final = 12
LC_DYSYMTAB: Final = 0xB
LC_DYLD_CHAINED_FIXUPS: Final = 0x80000034
TEXT_FLAGS: Final = 0x80000400
PAGE: Final = 0x4000

COLLECTION_BASE: Final = 0xFFFFFE0007004000
KERNEL_BASE: Final = 0xFFFFFFF007004000
KEXT_BASE: Final = 0xFFFFFE0007100000

PURE: Final = "___cxa_pure_virtual"
# A function name starting with this marker is placed in the code but given no symbol, the way a
# collection's export-only kernel entry leaves a private function unnamed.
UNNAMED: Final = "?"

# AArch64 words.
RET: Final = 0xD65F03C0
BL: Final = 0x94000010
PACIBSP: Final = 0xD503237F
STP_FP_LR: Final = 0xA9BF7BFD
MOV_FP_SP: Final = 0x910003FD
LDP_FP_LR: Final = 0xA8C17BFD
MOV_W3_W8: Final = 0x2A0803E3


def movz_w3(immediate: int, shift: int = 0) -> int:
    """``movz w3, #immediate, lsl #shift``."""
    return 0x52800000 | (shift // 16) << 21 | (immediate & 0xFFFF) << 5 | 3


def movk_w3(immediate: int, shift: int = 16) -> int:
    """``movk w3, #immediate, lsl #shift``."""
    return 0x72800000 | (shift // 16) << 21 | (immediate & 0xFFFF) << 5 | 3


def metaclass_words(size: int) -> list[int]:
    """A ``MetaClass`` constructor passing ``size`` in ``w3`` to ``OSMetaClass::OSMetaClass``."""
    words = [PACIBSP, STP_FP_LR, MOV_FP_SP, movz_w3(size & 0xFFFF)]
    if size >> 16:
        words.append(movk_w3(size >> 16))
    return [*words, BL, LDP_FP_LR, RET]


def metaclass_symbol(class_name: str) -> str:
    return f"__ZN{len(class_name)}{class_name}9MetaClassC2Ev"


def vtable_symbol(class_name: str) -> str:
    return f"__ZTV{len(class_name)}{class_name}"


# The root: slot 0 D1, 1 D0, 2 getMetaClass, 3 start, 4 stop, 5 getWorkLoop (const), 6 a padding
# slot, 7 setPowerState.
ROOT_SLOTS: Final = (
    "__ZN9IOServiceD1Ev",
    "__ZN9IOServiceD0Ev",
    "__ZNK9IOService12getMetaClassEv",
    "__ZN9IOService5startEPS_",
    "__ZN9IOService4stopEPS_",
    "__ZNK9IOService11getWorkLoopEv",
    "__ZN9IOService19_RESERVEDIOService0Ev",
    "__ZN9IOService13setPowerStateEmPS_",
)
# The method the collection binds the padding slot 6 to in every kext vtable.
DISPATCH: Final = "__ZN9IOService8DispatchEv"
# Mfb: new slots 8 (defined), 9 (pure, implemented by Legacy), 10 (pure everywhere), 11 (defined).
MFB_SLOTS: Final = (
    "__ZN3MfbD1Ev",
    "__ZN3MfbD0Ev",
    "__ZNK3Mfb12getMetaClassEv",
    ROOT_SLOTS[3],
    ROOT_SLOTS[4],
    ROOT_SLOTS[5],
    DISPATCH,
    ROOT_SLOTS[7],
    "__ZN3Mfb7swap_inEj",
    PURE,
    PURE,
    "__ZN3Mfb9get_stateEv",
)
# Legacy: overrides root slots 3 (start) and 5 (getWorkLoop const) and Mfb slots 8 and 9 (Mfb's
# pure slot), keeps slot 10 pure, inherits 11, adds 12, 13 (pure) and 14.
LEGACY_SLOTS: Final = (
    "__ZN6LegacyD1Ev",
    "__ZN6LegacyD0Ev",
    "__ZNK6Legacy12getMetaClassEv",
    "__ZN6Legacy5startEP9IOService",
    ROOT_SLOTS[4],
    "__ZNK6Legacy11getWorkLoopEv",
    DISPATCH,
    ROOT_SLOTS[7],
    "__ZN6Legacy7swap_inEj",
    "__ZN6Legacy8pure_oneEv",
    PURE,
    "__ZN3Mfb9get_stateEv",
    "__ZN6Legacy9new_firstEv",
    PURE,
    "__ZN6Legacy10new_secondEi",
)
# Para: a subclass of Legacy that implements its two pure slots and adds slot 15.
PARA_SLOTS: Final = (
    "__ZN4ParaD1Ev",
    "__ZN4ParaD0Ev",
    "__ZNK4Para12getMetaClassEv",
    *LEGACY_SLOTS[3:10],
    "__ZN4Para11set_displayEPv",
    *LEGACY_SLOTS[11:13],
    "__ZN4Para13present_frameEjj",
    LEGACY_SLOTS[14],
    "__ZN4Para5extraEv",
)
SIZES: Final = {"IOService": 0x88, "Mfb": 0x90, "Legacy": 0x1650, "Para": 0x12340}
PURE_LEFT: Final = (10, 13)

# What ``c++filt`` prints for every name above, so the library tests need no demangler.
DEMANGLED: Final = {
    "__ZN9IOServiceD1Ev": "IOService::~IOService()",
    "__ZN9IOServiceD0Ev": "IOService::~IOService()",
    "__ZNK9IOService12getMetaClassEv": "IOService::getMetaClass() const",
    "__ZN9IOService5startEPS_": "IOService::start(IOService*)",
    "__ZN9IOService4stopEPS_": "IOService::stop(IOService*)",
    "__ZNK9IOService11getWorkLoopEv": "IOService::getWorkLoop() const",
    "__ZN9IOService19_RESERVEDIOService0Ev": "IOService::_RESERVEDIOService0()",
    "__ZN9IOService13setPowerStateEmPS_": "IOService::setPowerState(unsigned long, IOService*)",
    "__ZN9IOService8DispatchEv": "IOService::Dispatch()",
    "__ZN3MfbD1Ev": "Mfb::~Mfb()",
    "__ZN3MfbD0Ev": "Mfb::~Mfb()",
    "__ZNK3Mfb12getMetaClassEv": "Mfb::getMetaClass() const",
    "__ZN3Mfb7swap_inEj": "Mfb::swap_in(unsigned int)",
    "__ZN3Mfb9get_stateEv": "Mfb::get_state()",
    "__ZN6LegacyD1Ev": "Legacy::~Legacy()",
    "__ZN6LegacyD0Ev": "Legacy::~Legacy()",
    "__ZNK6Legacy12getMetaClassEv": "Legacy::getMetaClass() const",
    "__ZN6Legacy5startEP9IOService": "Legacy::start(IOService*)",
    "__ZNK6Legacy11getWorkLoopEv": "Legacy::getWorkLoop() const",
    "__ZN6Legacy7swap_inEj": "Legacy::swap_in(unsigned int)",
    "__ZN6Legacy8pure_oneEv": "Legacy::pure_one()",
    "__ZN6Legacy9new_firstEv": "Legacy::new_first()",
    "__ZN6Legacy10new_secondEi": "Legacy::new_second(int)",
    "__ZN6Legacy4killEP9IOService": "Legacy::kill(IOService*)",
    "__ZN9IOService4killEPS_": "IOService::kill(IOService*)",
    "__ZN4ParaD1Ev": "Para::~Para()",
    "__ZN4ParaD0Ev": "Para::~Para()",
    "__ZNK4Para12getMetaClassEv": "Para::getMetaClass() const",
    "__ZN4Para11set_displayEPv": "Para::set_display(void*)",
    "__ZN4Para13present_frameEjj": "Para::present_frame(unsigned int, unsigned int)",
    "__ZN4Para5extraEv": "Para::extra()",
}


@dataclass(frozen=True)
class EntrySpec:
    """One fileset entry: functions (name, words) and vtables (class, slot function names).

    Slot names are resolved across every entry of the collection when it is built; a function
    whose name starts with :data:`UNNAMED` is placed but gets no symbol.
    """

    identifier: str
    functions: Sequence[tuple[str, Sequence[int]]] = ()
    vtables: Sequence[tuple[str, Sequence[str]]] = ()
    kernel: bool = False


# Collection layout: file offset == address - COLLECTION_BASE.  Entry k owns a 0x800-byte header
# slot in __TEXT, 0x1000 bytes of code, 0x1000 bytes of data and a 0x800-byte symbol table.
ROOT_REGIONS: Final = {"__TEXT": 0x0000, "__TEXT_EXEC": 0x4000, "__DATA_CONST": 0x8000}
LINKEDIT: Final = 0xC000
CHAINED: Final = 0xF000
COLLECTION_SIZE: Final = 0x10000


def collection(entries: Sequence[EntrySpec]) -> bytes:
    """Build an ``MH_FILESET`` from ``entries`` (at most four, the kernel first)."""
    if len(entries) > 4:
        raise ValueError("the fixture collection holds at most four entries")
    data = bytearray(COLLECTION_SIZE)
    addresses: dict[str, int] = {}
    placed: list[tuple[int, list[tuple[str, int, int]]]] = []
    pending_slots: list[tuple[int, str]] = []
    for position, entry in enumerate(entries):
        code = ROOT_REGIONS["__TEXT_EXEC"] + 0x1000 * position
        cursor = code
        symbols: list[tuple[str, int, int]] = []
        for name, words in entry.functions:
            address = COLLECTION_BASE + cursor
            addresses[name] = address
            packed = b"".join(struct.pack("<I", word) for word in words)
            data[cursor : cursor + len(packed)] = packed
            cursor += max(8, (len(packed) + 7) & ~7)
            if not name.startswith(UNNAMED):
                symbols.append((name, address, 2))
        if cursor > code + 0x1000:
            raise ValueError(f"{entry.identifier}: code overflows its 0x1000 bytes")
        cursor = ROOT_REGIONS["__DATA_CONST"] + 0x1000 * position
        for class_name, slots in entry.vtables:
            address = COLLECTION_BASE + cursor
            symbols.append((vtable_symbol(class_name), address, 3))
            for index, slot in enumerate(slots):
                pending_slots.append((address + 16 + 8 * index, slot))
            cursor += 16 + 8 * len(slots) + 8  # a zero word ends every vtable
        placed.append((position, symbols))

    sites = sorted((site, addresses[name]) for site, name in pending_slots)
    for index, (site, target) in enumerate(sites):
        following = sites[index + 1][0] if index + 1 < len(sites) else None
        step = (following - site) // 4 if following is not None else 0
        word = chained_pointer(target, COLLECTION_BASE, next_words=step)
        offset = site - COLLECTION_BASE
        data[offset : offset + 8] = struct.pack("<Q", word)
    starts = {0: sites[0][0] - COLLECTION_BASE - ROOT_REGIONS["__DATA_CONST"]} if sites else {}
    chained = chained_starts([(ROOT_REGIONS["__DATA_CONST"], 0, starts)])
    data[CHAINED : CHAINED + len(chained)] = chained

    for position, symbols in placed:
        entry = entries[position]
        header = 0x1000 + 0x800 * position
        nlist, strings = symbol_table(
            [(name, value, section, True) for name, value, section in symbols]
        )
        symoff = LINKEDIT + 0x800 * position
        if len(nlist) + len(strings) > 0x800:
            raise ValueError(f"{entry.identifier}: symbol table overflows its 0x800 bytes")
        data[symoff : symoff + len(nlist)] = nlist
        data[symoff + len(nlist) : symoff + len(nlist) + len(strings)] = strings
        commands = bytearray()
        for name, offset, size, section, flags in (
            ("__TEXT", header, 0x800, "__const", 0),
            ("__TEXT_EXEC", ROOT_REGIONS["__TEXT_EXEC"] + 0x1000 * position, 0x1000, "__text", 0),
            (
                "__DATA_CONST",
                ROOT_REGIONS["__DATA_CONST"] + 0x1000 * position,
                0x1000,
                "__const",
                0,
            ),
        ):
            address = COLLECTION_BASE + offset
            commands += segment_command(
                name,
                address,
                size,
                offset,
                size,
                sections=[
                    section_record(
                        section,
                        name,
                        address,
                        size,
                        offset,
                        flags=TEXT_FLAGS if name == "__TEXT_EXEC" else flags,
                    )
                ],
            )
        commands += segment_command(
            "__LINKEDIT", COLLECTION_BASE + LINKEDIT, 0x4000, LINKEDIT, 0x4000
        )
        commands += symtab_command(symoff, len(symbols), symoff + len(nlist), len(strings))
        filetype = MH_EXECUTE if entry.kernel else MH_KEXT_BUNDLE
        blob = mach_header(filetype, 5, len(commands)) + commands
        if len(blob) > 0x800:
            raise ValueError(f"{entry.identifier}: load commands overflow the header slot")
        data[header : header + len(blob)] = blob

    root = bytearray()
    for name, offset in ROOT_REGIONS.items():
        address = COLLECTION_BASE + offset
        section = "__text" if name != "__DATA_CONST" else "__const"
        root += segment_command(
            name,
            address,
            PAGE,
            offset,
            PAGE,
            max_protection=3,
            initial_protection=3,
            sections=[section_record(section, name, address, PAGE, offset)],
        )
    root += segment_command("__LINKEDIT", COLLECTION_BASE + LINKEDIT, PAGE, LINKEDIT, PAGE)
    root += struct.pack("<IIII", LC_DYLD_CHAINED_FIXUPS, 16, CHAINED, len(chained))
    for position, entry in enumerate(entries):
        offset = 0x1000 + 0x800 * position
        root += fileset_entry(entry.identifier, COLLECTION_BASE + offset, offset)
    blob = mach_header(MH_FILESET, len(ROOT_REGIONS) + 2 + len(entries), len(root)) + root
    if len(blob) > 0x1000:
        raise ValueError("the root's load commands overflow their 0x1000 bytes")
    data[: len(blob)] = blob
    return bytes(data)


def plain_kernel(
    functions: Sequence[tuple[str, bool]],
    vtables: Sequence[tuple[str, Sequence[str]]],
    *,
    trailing_symbol: bool = True,
) -> bytes:
    """An unstripped ``MH_EXECUTE`` kernel: ``(name, external)`` functions and plain vtables.

    With ``trailing_symbol`` a data symbol starts right after each vtable's last slot, with no
    zero word in between, so the reader has to stop at the next symbol.
    """
    data = bytearray(0x10000)
    addresses: dict[str, int] = {}
    symbols: list[tuple[str, int, int, bool]] = []
    cursor = 0x4000
    for name, external in functions:
        addresses[name] = KERNEL_BASE + cursor
        data[cursor : cursor + 4] = struct.pack("<I", RET)
        symbols.append((name, KERNEL_BASE + cursor, 2, external))
        cursor += 8
    cursor = 0x8000
    for class_name, slots in vtables:
        symbols.append((vtable_symbol(class_name), KERNEL_BASE + cursor, 3, True))
        for index, slot in enumerate(slots):
            offset = cursor + 16 + 8 * index
            data[offset : offset + 8] = struct.pack("<Q", addresses[slot])
        cursor += 16 + 8 * len(slots)
        if trailing_symbol:
            symbols.append(
                (f"__ZN{len(class_name)}{class_name}9metaClassE", KERNEL_BASE + cursor, 3, True)
            )
            data[cursor : cursor + 8] = struct.pack("<Q", KERNEL_BASE + 0x8000)
            cursor += 8
        cursor += 8
    nlist, strings = symbol_table(symbols)
    data[0xC000 : 0xC000 + len(nlist)] = nlist
    data[0xC000 + len(nlist) : 0xC000 + len(nlist) + len(strings)] = strings
    commands = bytearray()
    for name, offset, section_name in (
        ("__TEXT", 0x0000, "__const"),
        ("__TEXT_EXEC", 0x4000, "__text"),
        ("__DATA_CONST", 0x8000, "__const"),
    ):
        address = KERNEL_BASE + offset
        commands += segment_command(
            name,
            address,
            PAGE,
            offset,
            PAGE,
            sections=[section_record(section_name, name, address, PAGE, offset)],
        )
    commands += segment_command("__LINKEDIT", KERNEL_BASE + 0xC000, PAGE, 0xC000, PAGE)
    commands += symtab_command(0xC000, len(symbols), 0xC000 + len(nlist), len(strings))
    blob = mach_header(MH_EXECUTE, 5, len(commands)) + commands
    data[: len(blob)] = blob
    return bytes(data)


@dataclass(frozen=True)
class KextSlot:
    """One slot of a fixture kext's vtable: an external symbol or one of the kext's functions."""

    name: str
    external: bool


def kext_bundle(
    class_name: str,
    slots: Sequence[KextSlot],
    *,
    base: int = 0,
    relocation_type: int = 0,
) -> bytes:
    """An ``ld -kext``-shaped ``MH_KEXT_BUNDLE`` linked with its first segment at ``base``.

    Local slots name functions the kext defines in its ``__TEXT_EXEC``; external slots name
    undefined symbols.  ``relocation_type`` replaces ``ARM64_RELOC_UNSIGNED`` in every relocation.
    """
    data = bytearray(0x10000)
    functions: dict[str, int] = {}
    cursor = 0x4000
    for slot in slots:
        if not slot.external and slot.name not in functions:
            functions[slot.name] = base + cursor
            data[cursor : cursor + 4] = struct.pack("<I", RET)
            cursor += 8
    defined = [(name, address, 2) for name, address in functions.items()]
    vtable = base + 0x8000
    defined.append((vtable_symbol(class_name), vtable, 3))
    undefined = list(dict.fromkeys(slot.name for slot in slots if slot.external))
    strings = bytearray(b"\0")
    nlist = bytearray()
    index_of: dict[str, int] = {}
    for name, value, section in defined:
        nlist += struct.pack("<IBBHQ", len(strings), 0x0F, section, 0, value)
        strings += name.encode() + b"\0"
    for name in undefined:
        index_of[name] = len(nlist) // 16
        nlist += struct.pack("<IBBHQ", len(strings), 0x01, 0, 0, 0)
        strings += name.encode() + b"\0"
    external = bytearray()
    local = bytearray()
    for index, slot in enumerate(slots):
        site = vtable + 16 + 8 * index
        offset = site - base
        if slot.external:
            info = index_of[slot.name] | 3 << 25 | 1 << 27 | relocation_type << 28
            external += struct.pack("<iI", offset, info)
        else:
            data[offset : offset + 8] = struct.pack("<Q", functions[slot.name])
            info = 2 | 3 << 25 | relocation_type << 28
            local += struct.pack("<iI", offset, info)
    symoff = 0xC000
    stroff = symoff + len(nlist)
    extreloff = (stroff + len(strings) + 7) & ~7
    locreloff = extreloff + len(external)
    data[symoff:stroff] = nlist
    data[stroff : stroff + len(strings)] = strings
    data[extreloff:locreloff] = external
    data[locreloff : locreloff + len(local)] = local
    commands = bytearray()
    for name, offset, section_name in (
        ("__TEXT", 0x0000, "__const"),
        ("__TEXT_EXEC", 0x4000, "__text"),
        ("__DATA_CONST", 0x8000, "__const"),
    ):
        address = base + offset
        commands += segment_command(
            name,
            address,
            PAGE,
            offset,
            PAGE,
            sections=[section_record(section_name, name, address, PAGE, offset)],
        )
    commands += segment_command("__LINKEDIT", base + 0xC000, PAGE, 0xC000, PAGE)
    commands += symtab_command(symoff, len(nlist) // 16, stroff, len(strings))
    commands += struct.pack(
        "<20I",
        LC_DYSYMTAB,
        80,
        0,
        0,
        0,
        len(defined),
        len(defined),
        len(undefined),
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        extreloff,
        len(external) // 8,
        locreloff,
        len(local) // 8,
    )
    blob = mach_header(MH_KEXT_BUNDLE, 6, len(commands)) + commands
    data[: len(blob)] = blob
    return bytes(data)


def functions_owned(slots: Sequence[str], prefixes: Sequence[str]) -> list[str]:
    """The distinct slot names that start with one of ``prefixes``, in slot order."""
    return list(dict.fromkeys(name for name in slots if any(name.startswith(p) for p in prefixes)))


@dataclass(frozen=True)
class Scene:
    """The default world of the tests: a collection, our kernel and the slot lists they hold."""

    collection: bytes
    kernel: bytes
    slots: Mapping[str, Sequence[str]] = field(default_factory=dict)


def scene(
    *,
    root_slots: Sequence[str] = ROOT_SLOTS,
    kernel_root_slots: Sequence[str] | None = None,
    mfb_slots: Sequence[str] = MFB_SLOTS,
    legacy_slots: Sequence[str] = LEGACY_SLOTS,
    para_slots: Sequence[str] = PARA_SLOTS,
    metaclass: Mapping[str, Sequence[int]] | None = None,
    private_kernel_symbols: Sequence[str] = ("__ZN9IOServiceD1Ev",),
    kernel_class: str | None = None,
    kernel_class_slots: Sequence[str] | None = None,
    kernel_class_unnamed: Sequence[int] = (),
) -> Scene:
    """Build the default collection and kernel, with any slot list or constructor replaced.

    A slot name of ``root_slots`` that starts with :data:`UNNAMED` is a kernel-entry function
    without a symbol.  ``metaclass`` replaces a class's ``MetaClass`` constructor words.  Our
    kernel defines every root function, those of ``private_kernel_symbols`` as non-external.

    ``kernel_class`` makes one chain class a class of the kernel, as ``IONVRAMController`` is
    and the classes of the kexts are not: its vtable is in the kernel entry of the collection,
    and in our kernel too.  ``kernel_class_slots`` are its slots as our kernel has them (the
    scene's list for the class when not given); the slots ``kernel_class_unnamed`` number are
    placed in the kernel entry without a symbol, which does not export them.
    """
    words: dict[str, Sequence[int]] = {name: metaclass_words(size) for name, size in SIZES.items()}
    words.update(metaclass or {})
    slots = {"Mfb": mfb_slots, "Legacy": legacy_slots, "Para": para_slots}
    if kernel_class is not None and kernel_class not in slots:
        raise ValueError(f"{kernel_class} is not a class of the scene")
    # What the kernel entry of the collection shows: the class as the scene has it, with the
    # slots it does not export marked UNNAMED.  What our kernel holds: kernel_class_slots.
    entry_slots = (
        {
            kernel_class: [
                UNNAMED + slot if index in kernel_class_unnamed else slot
                for index, slot in enumerate(slots[kernel_class])
            ]
        }
        if kernel_class is not None
        else {}
    )
    in_kernel = (
        {
            kernel_class: list(
                slots[kernel_class] if kernel_class_slots is None else kernel_class_slots
            )
        }
        if kernel_class is not None
        else {}
    )
    root_functions = list(dict.fromkeys([*ROOT_SLOTS, *root_slots, DISPATCH, PURE]))
    # The functions of the kernel class are placed in the kernel entry: those it does not
    # export under a name that carries no symbol (UNNAMED), as the root's are.
    class_functions = list(dict.fromkeys(name for names in entry_slots.values() for name in names))
    kernel_entry = EntrySpec(
        identifier="com.apple.kernel",
        kernel=True,
        functions=[
            *((name, [RET]) for name in root_functions),
            *((name, [RET]) for name in class_functions),
            (metaclass_symbol("IOService"), words["IOService"]),
        ],
        vtables=[("IOService", root_slots), *entry_slots.items()],
    )
    family = functions_owned(
        [*mfb_slots, *legacy_slots, *para_slots],
        ("__ZN3Mfb", "__ZNK3Mfb", "__ZN6Legacy", "__ZNK6Legacy"),
    )
    family_entry = EntrySpec(
        identifier="com.example.mfb",
        functions=[
            *((name, [RET]) for name in family),
            (metaclass_symbol("Mfb"), words["Mfb"]),
            (metaclass_symbol("Legacy"), words["Legacy"]),
        ],
        # The vtable of a class is in one entry only: the kernel's, when it is a kernel class.
        vtables=[
            (name, names)
            for name, names in (("Mfb", mfb_slots), ("Legacy", legacy_slots))
            if name not in in_kernel
        ],
    )
    para_entry = EntrySpec(
        identifier="com.example.para",
        functions=[
            *((name, [RET]) for name in functions_owned(para_slots, ("__ZN4Para", "__ZNK4Para"))),
            (metaclass_symbol("Para"), words["Para"]),
        ],
        vtables=[("Para", para_slots)],
    )
    kernel_slots = list(kernel_root_slots if kernel_root_slots is not None else ROOT_SLOTS)
    kernel_functions = list(
        dict.fromkeys(
            [*ROOT_SLOTS, *kernel_slots, DISPATCH, PURE, *in_kernel.get(kernel_class, ())]
        )
    )
    if any(name.startswith(UNNAMED) for names in in_kernel.values() for name in names):
        raise ValueError("our kernel names every function of its classes: no UNNAMED slot there")
    kernel = plain_kernel(
        [(name, name not in private_kernel_symbols) for name in kernel_functions],
        [("IOService", kernel_slots), *in_kernel.items()],
    )
    return Scene(
        collection=collection([kernel_entry, family_entry, para_entry]),
        kernel=kernel,
        slots={"IOService": tuple(root_slots), **{name: tuple(v) for name, v in slots.items()}},
    )


def matching_kext_slots(
    legacy_slots: Sequence[str] = LEGACY_SLOTS, kext_class: str = "Dtv"
) -> list[KextSlot]:
    """A ``Dtv`` subclass of ``Legacy`` that implements its pure slots and adds one virtual."""
    token = f"{len(kext_class)}{kext_class}"
    slots = [
        KextSlot(f"__ZN{token}D1Ev", False),
        KextSlot(f"__ZN{token}D0Ev", False),
        KextSlot(f"__ZNK{token}12getMetaClassEv", False),
    ]
    for index, name in enumerate(legacy_slots[3:], start=3):
        if name == PURE:
            method = f"pure_{index}"
            slots.append(KextSlot(f"__ZN{token}{len(method)}{method}Ev", False))
        else:
            slots.append(KextSlot(name, True))
    slots.append(KextSlot(f"__ZN{token}5extraEv", False))
    return slots


__all__ = [
    "COLLECTION_BASE",
    "DEMANGLED",
    "DISPATCH",
    "KERNEL_BASE",
    "KEXT_BASE",
    "LEGACY_SLOTS",
    "MFB_SLOTS",
    "MOV_W3_W8",
    "PARA_SLOTS",
    "PURE",
    "PURE_LEFT",
    "ROOT_SLOTS",
    "SIZES",
    "UNNAMED",
    "EntrySpec",
    "KextSlot",
    "Scene",
    "collection",
    "kext_bundle",
    "matching_kext_slots",
    "metaclass_words",
    "movk_w3",
    "movz_w3",
    "plain_kernel",
    "scene",
]
