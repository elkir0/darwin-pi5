"""Place one kext of ours, linked by Apple's linker at the addresses this module plans (ADR 0020).

The closure moves as one rigid body (:mod:`tools.prelink.layout`); a kext of ours cannot join it,
because it is not part of the collection.  It is linked instead with ``ld -kext`` and one
``-segaddr`` per segment, at addresses this module gives it:

1. :func:`plan_external` gives each segment of the kext either the 16 KiB-aligned end of its
   family in the image -- ``__TEXT`` -> ``__PRELINK_TEXT``, ``__TEXT_EXEC`` -> ``__PLK_TEXT_EXEC``,
   ``__DATA_CONST`` -> ``__PLK_DATA_CONST``, ``__DATA`` -> ``__PRELINK_DATA``, ``__LINKEDIT`` ->
   ``__PLK_LINKEDIT`` -- or, when the room at the end is less than 1 MiB and narrower than the
   family's largest 16 KiB-aligned hole between two closure modules, the start of that hole
   (``__TEXT`` and ``__LINKEDIT`` always stay at the end), together with the ``ld`` flags that
   link it there.  The plan depends on the kernel, the collection, the roots (the kext's
   ``OSBundleLibraries`` among them) and the placement options, never on the kext;
2. the linker does every instruction-level relocation: local pointers and every PC-relative pair
   between the kext's own segments come out final, and only 64-bit pointer relocations
   (``ARM64_RELOC_UNSIGNED``, length 3) are left in ``LC_DYSYMTAB``;
3. :class:`ExternalKext` reads the linked kext and refuses what it does not understand, and
   :func:`tools.prelink.emit.emit` copies its segments to their planned addresses, extends each
   family over end-placed segments and checks hole-placed ones against their hole and every module
   segment of the family (:func:`grow_placement`), resolves every external pointer by name -- the
   kernel's exports first, then the closure's symbols at their placed addresses -- and lists every
   pointer slot in ``_PrelinkLinkKASLROffsets`` (:func:`place_external`).

A relocation's ``r_address`` is relative to the vmaddr of the kext's first segment, ``__TEXT``
(``OSKext::slidePrelinkedExecutable`` takes the same base), and the kext's header is the first
bytes of its ``__TEXT``.  Nothing here guesses: a relocation that is not a 64-bit unsigned pointer,
a name nothing defines, a segment not at its planned address, a library outside the collection or a
segment that does not fit before the next segment of the image is refused by name.
"""

from __future__ import annotations

import copy
import hashlib
import plistlib
import struct
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, replace
from typing import Any, Final
from xml.parsers.expat import ExpatError

from tools.prelink.closure import Closure
from tools.prelink.errors import (
    ClosureError,
    CollectionError,
    EmissionError,
    MachOError,
    PlacementError,
    SymbolError,
    UnsupportedFormat,
)
from tools.prelink.layout import ALIGNMENT, LINKEDIT, PRELINK_TEXT, Family, Placement
from tools.prelink.macho import (
    LC_DYLD_CHAINED_FIXUPS,
    LC_SEGMENT_64,
    LC_SYMTAB,
    MASK_64,
    MH_KEXT_BUNDLE,
    MachO,
    Segment,
    SymbolTable,
    align_up,
)
from tools.prelink.metadata import (
    BUNDLE_IDENTIFIER_KEY,
    BUNDLE_LIBRARIES_KEY,
    IOKIT_PERSONALITIES_KEY,
    KERNEL_RESOURCE_KEY,
    PRELINK_EXECUTABLE_LOAD_KEY,
    PRELINK_EXECUTABLE_SIZE_KEY,
    PRELINK_EXECUTABLE_SOURCE_KEY,
    PRELINK_KMOD_INFO_KEY,
    write_prelink_info,
)

# Each segment ld -kext emits, and the family of the image it joins, in plan order.
EXTERNAL_TARGETS: Final = (
    ("__TEXT", PRELINK_TEXT),
    ("__TEXT_EXEC", "__PLK_TEXT_EXEC"),
    ("__DATA_CONST", "__PLK_DATA_CONST"),
    ("__DATA", "__PRELINK_DATA"),
    ("__LINKEDIT", LINKEDIT),
)
EXTERNAL_FAMILY: Final = dict(EXTERNAL_TARGETS)
# A segment stays at the end of its family when at least this much room follows it there.
END_ROOM_THRESHOLD: Final = 0x100000
PLACE_END: Final = "end"
PLACE_HOLE: Final = "hole"
# __PRELINK_TEXT's sparse header index lists headers in address order and __PLK_LINKEDIT is one
# gapless union, so neither family ever places an external kext segment in an interior hole.
END_ONLY_FAMILIES: Final = frozenset({PRELINK_TEXT, LINKEDIT})
KERNEL_INTERFACE_PREFIX: Final = "com.apple.kpi."
BUNDLE_EXECUTABLE_KEY: Final = "CFBundleExecutable"
PRELINK_BUNDLE_PATH_KEY: Final = "_PrelinkBundlePath"
PRELINK_RELATIVE_PATH_KEY: Final = "_PrelinkExecutableRelativePath"
# What the collection's own entries name (/System/Library/Extensions/X.kext, Contents/MacOS/X).
BUNDLE_DIRECTORY: Final = "/System/Library/Extensions"
EXECUTABLE_DIRECTORY: Final = "Contents/MacOS"
KMOD_INFO_SYMBOL: Final = "_kmod_info"
# osfmk/mach/kmod.h with `#pragma pack(push, 4)`, the layout tools.prelink.emit rebases too.
KMOD_INFO_NAME_OFFSET: Final = 16
KMOD_INFO_NAME_SIZE: Final = 64
KMOD_INFO_ADDRESS_OFFSET: Final = 156
KMOD_INFO_MINIMUM_SIZE: Final = 196
CPU_SUBTYPE_MASK: Final = 0xFF000000
CPU_SUBTYPE_ARM64_ALL: Final = 0
CPU_SUBTYPE_ARM64E: Final = 2
LC_DYSYMTAB: Final = 0xB
LC_DYLD_INFO: Final = 0x22
LC_DYLD_INFO_ONLY: Final = 0x80000022
# The load commands that are a linkedit_data_command (mach-o/loader.h): a dataoff/datasize pair
# into the image's file, which the in-image header has to name where the bytes went.
LINKEDIT_DATA_COMMANDS: Final = {
    0x1D: "LC_CODE_SIGNATURE",
    0x1E: "LC_SEGMENT_SPLIT_INFO",
    0x26: "LC_FUNCTION_STARTS",
    0x29: "LC_DATA_IN_CODE",
    0x2B: "LC_DYLIB_CODE_SIGN_DRS",
    0x2E: "LC_LINKER_OPTIMIZATION_HINT",
    0x80000033: "LC_DYLD_EXPORTS_TRIE",
    0x36: "LC_ATOM_INFO",
    0x37: "LC_FUNCTION_VARIANTS",
    0x38: "LC_FUNCTION_VARIANT_FIXUPS",
    0x3A: "LC_LAZY_LOAD_DYLIB_INFO",
}
# Commands whose pointers the placer could not see: dyld rebase/bind opcodes and chained fixups.
REFUSED_COMMANDS: Final = {
    LC_DYLD_INFO: "LC_DYLD_INFO",
    LC_DYLD_INFO_ONLY: "LC_DYLD_INFO_ONLY",
    LC_DYLD_CHAINED_FIXUPS: "LC_DYLD_CHAINED_FIXUPS",
}
# mach-o/reloc.h and mach-o/arm64/reloc.h.
R_SCATTERED: Final = 0x80000000
ARM64_RELOC_UNSIGNED: Final = 0
POINTER_LENGTH: Final = 3
ARM64_RELOC_NAMES: Final = (
    "ARM64_RELOC_UNSIGNED",
    "ARM64_RELOC_SUBTRACTOR",
    "ARM64_RELOC_BRANCH26",
    "ARM64_RELOC_PAGE21",
    "ARM64_RELOC_PAGEOFF12",
    "ARM64_RELOC_GOT_LOAD_PAGE21",
    "ARM64_RELOC_GOT_LOAD_PAGEOFF12",
    "ARM64_RELOC_POINTER_TO_GOT",
    "ARM64_RELOC_TLVP_LOAD_PAGE21",
    "ARM64_RELOC_TLVP_LOAD_PAGEOFF12",
    "ARM64_RELOC_ADDEND",
    "ARM64_RELOC_AUTHENTICATED_POINTER",
)
N_STAB: Final = 0xE0
N_TYPE: Final = 0x0E
N_UNDF: Final = 0x00
N_SECT: Final = 0x0E
N_EXT: Final = 0x01
S_ZEROFILL_TYPES: Final = frozenset(
    {0x1, 0xC, 0x12}
)  # S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL
UNRESOLVED_LISTED: Final = 10


@dataclass(frozen=True, slots=True)
class ExternalInfo:
    """The kext's ``Info.plist``: what its ``__PRELINK_INFO`` entry starts from."""

    identifier: str
    executable: str
    dictionary: Mapping[str, Any]
    libraries: tuple[str, ...]


@dataclass(frozen=True, slots=True)
class ExternalLibraries:
    """The kext's ``OSBundleLibraries``, sorted into closure roots and kernel interfaces."""

    modules: tuple[str, ...]
    interfaces: tuple[str, ...]
    missing_interfaces: tuple[str, ...]


@dataclass(frozen=True, slots=True)
class PlannedSegment:
    """Where one kext segment is to be linked, and how much address space it has there."""

    segment: str
    family: str
    address: int
    room: int | None
    place: str = PLACE_END
    between: tuple[str, str] | None = None

    def summary(self) -> dict[str, Any]:
        """The JSON placement of this segment: ``"end"`` or ``"hole"`` with its neighbours."""
        entry: dict[str, Any] = {"place": self.place}
        if self.between is not None:
            entry["between"] = list(self.between)
        return entry


@dataclass(frozen=True, slots=True)
class _Hole:
    """One 16 KiB-aligned interior hole between two module segments of a family."""

    address: int
    room: int
    below: str
    above: str


@dataclass(frozen=True, slots=True)
class ExternalPlan:
    """One address per kext segment: the aligned end of its family or its largest hole."""

    segments: tuple[PlannedSegment, ...]

    def planned(self, segment: str) -> PlannedSegment:
        for item in self.segments:
            if item.segment == segment:
                return item
        raise PlacementError(f"the plan has no address for {segment}")

    def address(self, segment: str) -> int:
        return self.planned(segment).address

    @property
    def ld_flags(self) -> list[str]:
        """``-segaddr <segment> <address>`` for each segment, the flags ``ld -kext`` takes."""
        flags: list[str] = []
        for planned in self.segments:
            flags += ["-segaddr", planned.segment, _hex(planned.address)]
        return flags

    def summary(self) -> dict[str, Any]:
        """The plan without its inputs: segment addresses, linker flags, room and placement."""
        return {
            "segments": {planned.segment: _hex(planned.address) for planned in self.segments},
            "families": {planned.segment: planned.family for planned in self.segments},
            "ld_flags": self.ld_flags,
            "room": {planned.segment: planned.room for planned in self.segments},
            "placement": {planned.segment: planned.summary() for planned in self.segments},
        }


@dataclass(frozen=True, slots=True)
class ExternalReloc:
    """One 64-bit pointer relocation of the kext, decoded and checked.

    ``site`` is the slot's address (final, the kext is linked at its planned addresses).  An
    external relocation names ``symbol``, an undefined name; a local one names the 1-based
    ``section`` ordinal its target was in.
    """

    site: int
    external: bool
    symbol: str | None
    section: int
    table: str
    index: int


@dataclass(frozen=True, slots=True)
class ExternalPlaced:
    """What :func:`place_external` wrote: every slot, its value, and how the names resolved."""

    offsets: tuple[int, ...]
    slots: tuple[tuple[int, int, bool], ...]
    kernel_names: tuple[str, ...]
    closure_names: Mapping[str, tuple[str, ...]]


@dataclass(frozen=True, slots=True)
class _Nlist:
    name: str
    kind: int
    section: int
    value: int

    @property
    def undefined(self) -> bool:
        return not self.kind & N_STAB and self.kind & N_TYPE == N_UNDF

    @property
    def defined(self) -> bool:
        return not self.kind & N_STAB and self.kind & N_TYPE == N_SECT


def read_external_info(data: bytes, source: str = "the external Info.plist") -> ExternalInfo:
    """Read the kext's ``Info.plist`` and check what its ``__PRELINK_INFO`` entry needs."""
    try:
        parsed = plistlib.loads(data)
    except (plistlib.InvalidFileException, ExpatError, ValueError, TypeError) as exc:
        raise ClosureError(f"{source} is not a property list: {exc}") from exc
    if not isinstance(parsed, dict):
        raise ClosureError(f"{source} is not a dictionary")
    identifier = parsed.get(BUNDLE_IDENTIFIER_KEY)
    if not isinstance(identifier, str) or not identifier:
        raise ClosureError(f"{source} has no {BUNDLE_IDENTIFIER_KEY}")
    executable = parsed.get(BUNDLE_EXECUTABLE_KEY)
    if not isinstance(executable, str) or not executable or "/" in executable:
        raise ClosureError(
            f"{source} ({identifier}) has no {BUNDLE_EXECUTABLE_KEY} file name, which the "
            f"{PRELINK_BUNDLE_PATH_KEY} and {PRELINK_RELATIVE_PATH_KEY} of its entry are built from"
        )
    libraries = parsed.get(BUNDLE_LIBRARIES_KEY) or {}
    if not isinstance(libraries, dict):
        raise ClosureError(
            f"{source} ({identifier}) declares {BUNDLE_LIBRARIES_KEY} that is not a dictionary"
        )
    personalities = parsed.get(IOKIT_PERSONALITIES_KEY)
    if personalities is not None and not isinstance(personalities, dict):
        raise ClosureError(
            f"{source} ({identifier}) declares {IOKIT_PERSONALITIES_KEY} that is not a dictionary"
        )
    try:
        write_prelink_info({"entry": parsed})
    except CollectionError as exc:
        raise ClosureError(f"{source} ({identifier}) cannot go into __PRELINK_INFO: {exc}") from exc
    return ExternalInfo(
        identifier=identifier,
        executable=executable,
        dictionary=parsed,
        libraries=tuple(str(name) for name in libraries),
    )


def external_libraries(
    info: ExternalInfo, entries: Mapping[str, Mapping[str, Any]]
) -> ExternalLibraries:
    """Sort the kext's libraries: modules of the collection, kernel interfaces, or a refusal.

    A library the collection holds as a kext becomes a root of the closure; one it holds as a
    kernel interface (``OSKernelResource``), or a ``com.apple.kpi.*`` name, is accepted as it is.
    Anything else would leave the kext with a dependency nothing in the image provides.
    """
    modules: list[str] = []
    interfaces: list[str] = []
    missing: list[str] = []
    for identifier in info.libraries:
        entry = entries.get(identifier)
        if entry is not None and entry.get(KERNEL_RESOURCE_KEY) is True:
            interfaces.append(identifier)
        elif entry is not None:
            modules.append(identifier)
        elif identifier.startswith(KERNEL_INTERFACE_PREFIX):
            interfaces.append(identifier)
            missing.append(identifier)
        else:
            raise ClosureError(
                f"{info.identifier} lists {identifier} in {BUNDLE_LIBRARIES_KEY}, which is neither "
                "a module of the collection nor a kernel interface: nothing in the image would "
                "provide it"
            )
    return ExternalLibraries(
        modules=tuple(modules), interfaces=tuple(interfaces), missing_interfaces=tuple(missing)
    )


def external_roots(
    info: ExternalInfo, entries: Mapping[str, Mapping[str, Any]], roots: Sequence[str]
) -> tuple[str, ...]:
    """``roots`` plus every library of the kext that is a module of the collection, sorted."""
    added = sorted(set(external_libraries(info, entries).modules) - set(roots))
    return (*roots, *added)


def add_external_interfaces(
    closure: Closure, entries: Mapping[str, Mapping[str, Any]], info: ExternalInfo
) -> Closure:
    """The closure, with the kernel interfaces the kext names that it does not already carry.

    OSKext resolves a kext's ``OSBundleLibraries`` among the entries of ``__PRELINK_INFO``, so an
    interface only the kext needs has to be emitted too; the collection's entry is copied verbatim,
    as for the interfaces of the closure.
    """
    libraries = external_libraries(info, entries)
    if info.identifier in closure.identifiers or info.identifier in closure.interface_identifiers:
        raise ClosureError(
            f"{info.identifier} is also a bundle of the closure: two __PRELINK_INFO entries would "
            "carry the same identifier"
        )
    present = set(closure.interface_identifiers)
    extra = [
        entries[identifier]
        for identifier in libraries.interfaces
        if identifier not in present and identifier in entries
    ]
    if not extra:
        return closure
    merged = {str(entry[BUNDLE_IDENTIFIER_KEY]): entry for entry in (*closure.interfaces, *extra)}
    return replace(closure, interfaces=tuple(merged[name] for name in sorted(merged)))


def _largest_hole(family: Family, placement: Placement) -> _Hole | None:
    """The largest 16 KiB-aligned hole between two module segments of ``family``, first of equals.

    Each hole runs from ``align_up(end of every module segment below, 0x4000)`` to the start of
    the next module segment, in image addresses; its room is the difference.
    """
    ordered = sorted(family.segments, key=lambda item: (item.address, item.end))
    if len(ordered) < 2:
        return None
    best: _Hole | None = None
    high_end = placement.translate(ordered[0].end)
    high_module = ordered[0].module
    for placed in ordered[1:]:
        next_start = placement.translate(placed.address)
        hole_start = align_up(high_end, ALIGNMENT)
        if next_start > hole_start:
            room = next_start - hole_start
            if best is None or room > best.room:
                best = _Hole(address=hole_start, room=room, below=high_module, above=placed.module)
        seg_end = placement.translate(placed.end)
        if seg_end > high_end:
            high_end = seg_end
            high_module = placed.module
    return best


def plan_external(kernel: MachO, closure: Closure, placement: Placement) -> ExternalPlan:
    """Give each kext segment its planned address in its family.

    A segment stays at the 16 KiB-aligned end of its family when the room there is unlimited
    (``None``), at least :data:`END_ROOM_THRESHOLD` (1 MiB), or at least as large as the family's
    largest 16 KiB-aligned hole; otherwise it goes to the start of that largest hole (the first of
    equals).  ``__TEXT`` (``__PRELINK_TEXT``) and ``__LINKEDIT`` (``__PLK_LINKEDIT``) always stay
    at the end: the sparse header index lists headers in address order, and the linkedit is one
    gapless union.

    ``room`` is how many bytes of address space the segment may take at its chosen address: to the
    next segment of the image -- another family or a segment of the kernel -- or ``None`` when
    nothing follows the family (``__PRELINK_INFO``, which the tool writes itself, moves after the
    families), leaving out the page the sparse header index needs at the tail of ``__PRELINK_TEXT``
    for ``__TEXT``; or, in a hole, to the start of the next module segment.
    """
    _ = closure
    return _plan_external(kernel, placement)


def _plan_external(kernel: MachO, placement: Placement) -> ExternalPlan:
    families = {family.target: family for family in placement.families}
    spans = _image_spans(kernel, placement)
    planned: list[PlannedSegment] = []
    for segment, target in EXTERNAL_TARGETS:
        family = families.get(target)
        if family is None:
            raise PlacementError(
                f"the closure has no {target} family, so the external kext's {segment} has no "
                "family to place it in"
            )
        start = placement.translate(family.address)
        end_address = align_up(start + family.size, ALIGNMENT)
        following = [
            begin for name, begin, _end in spans if name != target and begin >= end_address
        ]
        end_room = min(following) - end_address if following else None
        if end_room is not None and target == PRELINK_TEXT:
            end_room = max(0, end_room - _index_reserve(len(placement.headers) + 1))
        hole = None if target in END_ONLY_FAMILIES else _largest_hole(family, placement)
        if (
            hole is not None
            and end_room is not None
            and end_room < END_ROOM_THRESHOLD
            and hole.room > end_room
        ):
            planned.append(
                PlannedSegment(
                    segment=segment,
                    family=target,
                    address=hole.address,
                    room=hole.room,
                    place=PLACE_HOLE,
                    between=(hole.below, hole.above),
                )
            )
        else:
            planned.append(
                PlannedSegment(
                    segment=segment,
                    family=target,
                    address=end_address,
                    room=end_room,
                    place=PLACE_END,
                )
            )
    return ExternalPlan(segments=tuple(planned))


def plan_document(
    plan: ExternalPlan,
    *,
    roots: Sequence[str],
    placement: Placement,
    inputs: Mapping[str, tuple[str, bytes]],
) -> dict[str, Any]:
    """The JSON plan ``--external-plan`` writes: addresses, ``ld`` flags, roots and inputs."""
    document = plan.summary()
    document["roots"] = list(roots)
    document["anchor"] = _hex(placement.anchor)
    document["anchor_reason"] = placement.reason
    document["inputs"] = {
        key: {"name": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        for key, (name, data) in inputs.items()
    }
    return document


class ExternalKext:
    """A kext of ours as ``ld -kext`` linked it, checked before anything is placed.

    Refuses another file type, another CPU than plain arm64, a segment the families cannot carry,
    dyld rebase or bind information, any relocation that is not a 64-bit ``ARM64_RELOC_UNSIGNED``
    pointer, an external relocation that does not name an undefined symbol, and a ``_kmod_info``
    that is absent or whose ``address`` is neither 0 nor the kext's own ``__TEXT``.
    """

    def __init__(self, data: bytes, info: ExternalInfo, *, name: str = "the external kext") -> None:
        self.data = data
        self.info = info
        self.name = name
        image = MachO(data)
        self.image = image
        label = f"{name} ({info.identifier})"
        self.label = label
        if image.filetype != MH_KEXT_BUNDLE:
            raise MachOError(
                f"{label} is Mach-O filetype {image.filetype}, not an MH_KEXT_BUNDLE "
                f"({MH_KEXT_BUNDLE})"
            )
        subtype = image.cpu_subtype & ~CPU_SUBTYPE_MASK
        if subtype != CPU_SUBTYPE_ARM64_ALL:
            flavour = "arm64e" if subtype == CPU_SUBTYPE_ARM64E else f"subtype {subtype}"
            raise UnsupportedFormat(
                f"{label} is {flavour} (cpusubtype {image.cpu_subtype:#x}), not plain arm64: the "
                "board's core has no pointer authentication and the kernel is arm64 (ADR 0020)"
            )
        for kind, _offset, _length in image.commands:
            if kind in REFUSED_COMMANDS:
                raise UnsupportedFormat(
                    f"{label} carries {REFUSED_COMMANDS[kind]}: the placer applies the relocations "
                    "of LC_DYSYMTAB only, so pointers described there would be left unrelocated"
                )
        self.segments = self._check_segments(image, label)
        self.text = self.segments["__TEXT"]
        self.symbols = self._read_symbols(image, label)
        self.relocations = self._read_relocations(image, label)
        self.kmod_info, self.kmod_address, self.kmod_name = self._check_kmod(label)

    @property
    def identifier(self) -> str:
        return self.info.identifier

    @staticmethod
    def _check_segments(image: MachO, label: str) -> dict[str, Segment]:
        segments: dict[str, Segment] = {}
        for segment in image.segments:
            if segment.name not in EXTERNAL_FAMILY:
                raise UnsupportedFormat(
                    f"{label} has a {segment.name} segment; the families of the image carry "
                    + ", ".join(name for name, _target in EXTERNAL_TARGETS)
                    + " only"
                )
            if segment.name in segments:
                raise MachOError(f"{label} has two {segment.name} segments")
            if segment.file_offset + segment.file_size > len(image.data):
                raise MachOError(
                    f"{label} declares {segment.name} file bytes {segment.file_offset:#x}+"
                    f"{segment.file_size:#x}, past the end of its {len(image.data):#x}-byte file"
                )
            segments[segment.name] = segment
        for required in ("__TEXT", "__LINKEDIT"):
            if required not in segments:
                raise MachOError(f"{label} has no {required} segment")
        if image.segments[0].name != "__TEXT":
            raise UnsupportedFormat(
                f"{label} lists {image.segments[0].name} first, not __TEXT: its relocations' "
                "r_address are relative to the first segment, which the placer reads as __TEXT"
            )
        text = segments["__TEXT"]
        if text.file_offset != 0 or text.file_size < 32 + image.command_size:
            raise MachOError(
                f"{label} does not start its __TEXT with its own header and load commands "
                f"(fileoff {text.file_offset:#x}, filesize {text.file_size:#x})"
            )
        return segments

    @staticmethod
    def _read_symbols(image: MachO, label: str) -> tuple[_Nlist, ...]:
        found = image.command(LC_SYMTAB)
        if found is None:
            raise MachOError(
                f"{label} has no LC_SYMTAB, so it names neither _kmod_info nor imports"
            )
        symoff, count, stroff, strsize = struct.unpack_from("<4I", image.data, found[0] + 8)
        if symoff + 16 * count > len(image.data) or stroff + strsize > len(image.data):
            raise MachOError(f"{label} has a symbol table outside its file")
        strings = image.data[stroff : stroff + strsize]
        symbols: list[_Nlist] = []
        for index in range(count):
            strx, kind, section, _desc, value = struct.unpack_from(
                "<IBBHQ", image.data, symoff + 16 * index
            )
            if strx >= len(strings):
                raise MachOError(
                    f"{label} symbol {index} names string {strx:#x}, outside its table"
                )
            end = strings.find(b"\0", strx)
            if end < 0:
                raise MachOError(f"{label} symbol {index} has an unterminated name")
            name = strings[strx:end].decode("utf-8", "replace")
            symbols.append(_Nlist(name=name, kind=kind, section=section, value=value))
        return tuple(symbols)

    def _read_relocations(self, image: MachO, label: str) -> tuple[ExternalReloc, ...]:
        found = image.command(LC_DYSYMTAB)
        if image.command_count_of(LC_DYSYMTAB) > 1:
            raise MachOError(f"{label} has more than one LC_DYSYMTAB")
        if found is None:
            return ()
        fields = struct.unpack_from("<18I", image.data, found[0] + 8)
        extreloff, nextrel, locreloff, nlocrel = fields[14], fields[15], fields[16], fields[17]
        relocations: list[ExternalReloc] = []
        for table, offset, count, external in (
            ("external", extreloff, nextrel, True),
            ("local", locreloff, nlocrel, False),
        ):
            if count and offset + 8 * count > len(image.data):
                raise MachOError(f"{label} has its {table} relocations outside its file")
            for index in range(count):
                raw, info = struct.unpack_from("<II", image.data, offset + 8 * index)
                relocations.append(self._decode(raw, info, table, index, external, label))
        seen: dict[int, ExternalReloc] = {}
        for reloc in relocations:
            other = seen.get(reloc.site)
            if other is not None:
                raise UnsupportedFormat(
                    f"{label} relocates {reloc.site:#x} twice ({other.table} {other.index} and "
                    f"{reloc.table} {reloc.index}): the slot would slide twice"
                )
            seen[reloc.site] = reloc
        return tuple(relocations)

    def _decode(
        self, raw: int, info: int, table: str, index: int, external: bool, label: str
    ) -> ExternalReloc:
        where = f"{label} {table} relocation {index} (r_address {raw:#x})"
        if raw & R_SCATTERED:
            raise UnsupportedFormat(f"{where} is scattered: arm64 has no scattered relocation")
        symbolnum = info & 0xFFFFFF
        pcrel = (info >> 24) & 1
        length = (info >> 25) & 3
        is_extern = bool((info >> 27) & 1)
        kind = (info >> 28) & 0xF
        if kind != ARM64_RELOC_UNSIGNED or length != POINTER_LENGTH or pcrel:
            name = ARM64_RELOC_NAMES[kind] if kind < len(ARM64_RELOC_NAMES) else f"type {kind}"
            raise UnsupportedFormat(
                f"{where} is {name}, r_length {length}, r_pcrel {pcrel}: the placer applies only "
                "64-bit ARM64_RELOC_UNSIGNED pointers (r_length 3, r_pcrel 0); the linker does "
                "every other relocation when the kext is linked at its planned addresses"
            )
        if is_extern != external:
            raise UnsupportedFormat(
                f"{where} has r_extern {int(is_extern)} in the {table} table, where the linker "
                f"writes r_extern {int(external)}"
            )
        site = self.text.address + raw
        segment = self._segment_of(site, 8)
        if segment is None or segment.name == "__LINKEDIT":
            raise UnsupportedFormat(
                f"{where} relocates {site:#x}, which is not 8 bytes inside a mapped segment of the "
                "kext"
            )
        if external:
            if symbolnum >= len(self.symbols):
                raise MachOError(f"{where} names symbol {symbolnum}, past its symbol table")
            symbol = self.symbols[symbolnum]
            if not symbol.undefined or not symbol.kind & N_EXT or symbol.value:
                raise UnsupportedFormat(
                    f"{where} names {symbol.name} (n_type {symbol.kind:#x}, n_value "
                    f"{symbol.value:#x}), which is not an undefined external symbol: the placer "
                    "binds external relocations to the kernel's and the closure's names only"
                )
            return ExternalReloc(
                site=site, external=True, symbol=symbol.name, section=0, table=table, index=index
            )
        if not 1 <= symbolnum <= len(self.image.sections):
            raise UnsupportedFormat(
                f"{where} names section {symbolnum}, but the kext has "
                f"{len(self.image.sections)} sections"
            )
        return ExternalReloc(
            site=site, external=False, symbol=None, section=symbolnum, table=table, index=index
        )

    def _check_kmod(self, label: str) -> tuple[int, int, str]:
        values = {
            symbol.value
            for symbol in self.symbols
            if symbol.defined and symbol.name == KMOD_INFO_SYMBOL
        }
        if not values:
            raise EmissionError(
                f"{label} defines no {KMOD_INFO_SYMBOL}: OSKext finds a prelinked kext's kmod_info "
                "through _PrelinkKmodInfo, which names it"
            )
        if len(values) != 1:
            raise EmissionError(
                f"{label} defines {KMOD_INFO_SYMBOL} at {len(values)} addresses: "
                + ", ".join(_hex(value) for value in sorted(values))
            )
        address = next(iter(values))
        data = self.segments.get("__DATA")
        if data is None or not data.contains(address, KMOD_INFO_MINIMUM_SIZE):
            raise EmissionError(
                f"{label} has its {KMOD_INFO_SYMBOL} at {address:#x}, not {KMOD_INFO_MINIMUM_SIZE} "
                "bytes inside its __DATA: OSKext writes kmod_info.address and size at boot"
            )
        stored = struct.unpack("<Q", self.read(address + KMOD_INFO_ADDRESS_OFFSET, 8))[0]
        if stored not in (0, self.text.address):
            raise EmissionError(
                f"{label} kmod_info.address is {stored:#x}, neither 0 (OSKext fills it, "
                f"OSKext.cpp:2033) nor its __TEXT at {self.text.address:#x}"
            )
        field = address + KMOD_INFO_ADDRESS_OFFSET
        for reloc in self.relocations:
            if reloc.site < field + 8 and field < reloc.site + 8:
                raise EmissionError(
                    f"{label} relocates its kmod_info.address at {reloc.site:#x}: OSKext slides a "
                    "non-zero kmod_info.address itself, so the slot would slide twice"
                )
        raw = self.read(address + KMOD_INFO_NAME_OFFSET, KMOD_INFO_NAME_SIZE)
        name = raw.split(b"\0", 1)[0].decode("utf-8", "replace")
        return address, stored, name

    def _segment_of(self, address: int, length: int = 1) -> Segment | None:
        for segment in self.segments.values():
            if segment.contains(address, length):
                return segment
        return None

    def read(self, address: int, length: int) -> bytes:
        """Bytes of the kext at ``address``, zero past a segment's file bytes."""
        segment = self._segment_of(address, length)
        if segment is None:  # pragma: no cover - callers check containment first
            raise MachOError(f"{self.label} maps nothing at {address:#x}+{length:#x}")
        start = address - segment.address
        stop = start + length
        backed = self.data[
            segment.file_offset + min(start, segment.file_size) : segment.file_offset
            + min(stop, segment.file_size)
        ]
        return backed + bytes(length - len(backed))

    def mapped(self, address: int) -> bool:
        """True when ``address`` lies inside one of the kext's mapped segments."""
        segment = self._segment_of(address)
        return segment is not None and segment.mapped

    def check_plan(self, plan: ExternalPlan) -> None:
        """Refuse a kext not linked at the addresses the plan of this run gives it."""
        wrong = [
            f"{segment.name} expected {_hex(plan.address(segment.name))}, linked at "
            f"{_hex(segment.address)}"
            for segment in self.segments.values()
            if segment.address != plan.address(segment.name)
        ]
        if wrong:
            raise PlacementError(
                f"{self.label} is not linked at the addresses planned for this kernel, collection "
                "and roots: " + "; ".join(wrong) + ". Relink it with " + " ".join(plan.ld_flags)
            )


def grow_placement(
    placement: Placement,
    kernel: MachO,
    kext: ExternalKext,
    plan: ExternalPlan | None = None,
) -> Placement:
    """Extend families over end-placed kext segments and verify hole-placed ones.

    A segment placed at the end extends its family to a 16 KiB multiple; ``__PRELINK_TEXT`` keeps
    room at its tail for the sparse header index, now one header longer, which is laid out as
    :mod:`tools.prelink.layout` lays it out.  A family that would reach the next segment of the
    image -- another family or a segment of the kernel -- is refused.

    A segment placed in a hole does not grow its family.  It must lie wholly inside the hole that
    was planned and overlap no module segment of the family (not only its two neighbours);
    otherwise it is refused.  The kext's header joins ``headers``, so the index lists it.
    """
    resolved_plan = _plan_external(kernel, placement) if plan is None else plan
    families = {family.target: family for family in placement.families}
    headers = (*placement.headers, (kext.identifier, kext.text.address))
    sizes: dict[str, int] = {}
    causes: dict[str, Segment] = {}
    for segment in kext.segments.values():
        target = EXTERNAL_FAMILY[segment.name]
        family = families[target]
        planned = resolved_plan.planned(segment.name)
        start = placement.translate(family.address)
        if planned.place == PLACE_HOLE:
            if target in END_ONLY_FAMILIES:
                raise PlacementError(
                    f"{kext.label} does not fit: its {segment.name} at {segment.address:#x}.."
                    f"{segment.end:#x} cannot be placed in a hole of {target}"
                )
            hole_end = planned.address + (planned.room or 0)
            if planned.room is None or segment.address < planned.address or segment.end > hole_end:
                between = (
                    f" between {planned.between[0]} and {planned.between[1]}"
                    if planned.between is not None
                    else ""
                )
                raise PlacementError(
                    f"{kext.label} does not fit: its {segment.name} at {segment.address:#x}.."
                    f"{segment.end:#x} does not lie inside the planned {target} hole at "
                    f"{planned.address:#x}..{hole_end:#x}{between}"
                )
            for placed in family.segments:
                begin = placement.translate(placed.address)
                stop = placement.translate(placed.end)
                if segment.address < stop and begin < segment.end:
                    raise PlacementError(
                        f"{kext.label} does not fit: its {segment.name} at "
                        f"{segment.address:#x}..{segment.end:#x} overlaps {placed.module}'s "
                        f"{placed.segment.name} at {begin:#x}..{stop:#x} in {target}"
                    )
            continue
        end = align_up(max(segment.end, start + family.size), ALIGNMENT)
        if target == PRELINK_TEXT:
            end += _index_reserve(len(headers))
        sizes[target] = end - start
        causes[target] = segment
    spans = [
        (family.target, start, start + sizes.get(family.target, family.size))
        for family in placement.families
        for start in (placement.translate(family.address),)
    ]
    occupied = [
        (f"the kernel's {segment.name}", segment.address, segment.end)
        for segment in kernel.segments
        if segment.size and segment.name not in families
    ]
    for target, start, end in spans:
        if target not in sizes:
            continue
        cause = causes[target]
        for other, begin, stop in [*spans, *occupied]:
            if other == target or not (start < stop and begin < end):
                continue
            raise PlacementError(
                f"{kext.label} does not fit: its {cause.name} at {cause.address:#x}.."
                f"{cause.end:#x} grows {target} to {end:#x}, past the start of {other} at "
                f"{begin:#x}"
            )
    prelink = placement.translate(families[PRELINK_TEXT].address)
    for target, _start, end in spans:
        if end - prelink > 0xFFFFFFFF:
            raise PlacementError(
                f"{target} would reach {end - prelink:#x} bytes past {PRELINK_TEXT}, which does "
                "not fit the 32-bit offsets of _PrelinkLinkKASLROffsets"
            )
    return replace(
        placement,
        families=tuple(
            replace(family, size=sizes.get(family.target, family.size))
            for family in placement.families
        ),
        headers=tuple(sorted(headers, key=lambda item: item[1])),
    )


def place_external(
    kext: ExternalKext,
    placement: Placement,
    blobs: Mapping[str, bytearray],
    kernel_symbols: SymbolTable,
    closure: Closure,
) -> ExternalPlaced:
    """Copy the kext's segments into the family blobs and apply its pointer relocations.

    External slots become the address of their symbol plus the addend the slot holds: the native
    kernel's export first, then a defined external symbol of a module of the closure at its placed
    address; a name two modules define at different addresses, and a name nothing defines, are
    refused.  Local slots already hold their final address (the kext is linked at its planned
    addresses) and are checked, not changed.  Every slot is a KASLR offset from ``__PRELINK_TEXT``.
    """
    families = {family.target: family for family in placement.families}
    prelink_address = placement.translate(families[PRELINK_TEXT].address)
    starts: dict[str, int] = {}
    for segment in kext.segments.values():
        target = EXTERNAL_FAMILY[segment.name]
        family = families[target]
        start = segment.address - placement.translate(family.address)
        blob = blobs[target]
        if start < 0 or start + segment.size > len(blob):  # pragma: no cover - grow_placement
            raise EmissionError(f"{kext.label} {segment.name} lies outside {target}")
        payload = kext.data[segment.file_offset : segment.file_offset + segment.file_size]
        blob[start : start + len(payload)] = payload
        starts[segment.name] = placement.translate(family.address)
    exports = _closure_exports(closure, placement)
    offsets: list[int] = []
    slots: list[tuple[int, int, bool]] = []
    kernel_names: set[str] = set()
    closure_names: dict[str, set[str]] = {}
    unresolved: list[str] = []
    for reloc in kext.relocations:
        segment = kext._segment_of(reloc.site, 8)
        if segment is None:  # pragma: no cover - checked when the kext was read
            raise EmissionError(f"{kext.label} relocates {reloc.site:#x} outside its segments")
        blob = blobs[EXTERNAL_FAMILY[segment.name]]
        offset = reloc.site - starts[segment.name]
        stored = struct.unpack_from("<Q", blob, offset)[0]
        where = f"{kext.label} {reloc.table} relocation {reloc.index} at {reloc.site:#x}"
        if reloc.external:
            name = str(reloc.symbol)
            target = _resolve(name, kernel_symbols, exports, where, kernel_names, closure_names)
            if target is None:
                if name not in unresolved:
                    unresolved.append(name)
                continue
            value = (target + stored) & MASK_64
            struct.pack_into("<Q", blob, offset, value)
        else:
            if not kext.mapped(stored):
                raise EmissionError(
                    f"{where} holds {stored:#x}, which is not inside one of the kext's segments: "
                    "a local pointer of a kext linked at its planned addresses is already final"
                )
            value = stored
        offsets.append(reloc.site - prelink_address)
        slots.append((reloc.site, value, reloc.external))
    if unresolved:
        listed = ", ".join(unresolved[:UNRESOLVED_LISTED])
        if len(unresolved) > UNRESOLVED_LISTED:
            listed += f" and {len(unresolved) - UNRESOLVED_LISTED} more"
        raise SymbolError(
            f"{len(unresolved)} external name(s) of {kext.label} resolve neither in the kernel's "
            f"symbol table nor among the closure's defined external symbols: {listed}"
        )
    return ExternalPlaced(
        offsets=tuple(offsets),
        slots=tuple(slots),
        kernel_names=tuple(sorted(kernel_names)),
        closure_names={
            module: tuple(sorted(names)) for module, names in sorted(closure_names.items())
        },
    )


def _resolve(
    name: str,
    kernel_symbols: SymbolTable,
    exports: Mapping[str, Mapping[int, Sequence[str]]],
    where: str,
    kernel_names: set[str],
    closure_names: dict[str, set[str]],
) -> int | None:
    """The address ``name`` binds to: the kernel's first, then the closure's placed symbol."""
    if kernel_symbols.defines(name):
        try:
            address = kernel_symbols.address_of(name)
        except SymbolError as exc:
            raise SymbolError(
                f"{where} names {name}, which the kernel defines ambiguously: {exc}"
            ) from exc
        kernel_names.add(name)
        return address
    found = exports.get(name)
    if not found:
        return None
    if len(found) > 1:
        listed = "; ".join(
            f"{', '.join(sorted(modules))} at {_hex(address)}"
            for address, modules in sorted(found.items())
        )
        raise SymbolError(
            f"{where} names {name}, which modules of the closure define at different addresses "
            f"({listed}): the tool will not choose one"
        )
    address, modules = next(iter(found.items()))
    closure_names.setdefault(sorted(modules)[0], set()).add(name)
    return address


def _closure_exports(closure: Closure, placement: Placement) -> dict[str, dict[int, list[str]]]:
    """Every defined external symbol of the closure's modules, at its placed address."""
    exports: dict[str, dict[int, list[str]]] = {}
    for component in closure.components:
        spans = [
            (segment.address, segment.end) for segment in component.image.segments if segment.mapped
        ]
        for symbol in component.image.symbols():
            if not symbol.external or not any(low <= symbol.value < high for low, high in spans):
                continue
            modules = exports.setdefault(symbol.name, {}).setdefault(
                placement.translate(symbol.value), []
            )
            if component.identifier not in modules:
                modules.append(component.identifier)
    return exports


def rebase_external_header(
    output: bytearray, kext: ExternalKext, extents: Mapping[str, tuple[int, int]]
) -> dict[str, int]:
    """Point the in-image header's file offsets at where the kext's bytes are in ``output``.

    ``extents`` maps each family to ``(address, file offset)`` in the emitted file.  The header is
    the first bytes of the kext's ``__TEXT``; every segment ``fileoff``, section ``offset`` and
    ``reloff``, the ``LC_SYMTAB`` and ``LC_DYSYMTAB`` offsets and the ``linkedit_data_command``
    offsets are moved by the distance between the kext's file and the image's, segment by segment,
    which keeps ``vmaddr - fileoff`` -- what ``OSKext`` derives the linkedit base from -- what the
    linker wrote.  The vmaddrs are already final.  Returns each segment's new file offset.
    """
    new_offsets: dict[str, int] = {}
    for segment in kext.segments.values():
        address, file_offset = extents[EXTERNAL_FAMILY[segment.name]]
        new_offsets[segment.name] = file_offset + segment.address - address
    header = new_offsets["__TEXT"]

    def moved(offset: int, length: int, what: str, owner: Segment | None = None) -> int:
        """``offset`` in the kext's file, where its bytes are in ``output``.

        The segment whose file bytes hold the extent carries it; an empty extent that sits right
        at the end of one segment and the start of the next belongs to the next one.
        """
        if offset == 0 and length == 0:
            return 0
        candidates = [owner] if owner is not None else list(kext.segments.values())
        holders = [
            segment
            for segment in candidates
            if segment.file_offset <= offset
            and offset + length <= segment.file_offset + segment.file_size
        ]
        strict = [
            segment
            for segment in holders
            if offset + max(length, 1) <= segment.file_offset + segment.file_size
        ]
        chosen = (strict or holders)[:1]
        if not chosen:
            if length == 0 and owner is None:
                return offset  # names no byte; left as the linker wrote it
            raise MachOError(
                f"{kext.label} {what} names file bytes {offset:#x}+{length:#x} outside "
                + (f"its {owner.name} segment" if owner is not None else "every segment")
            )
        value = offset - chosen[0].file_offset + new_offsets[chosen[0].name]
        if value > 0xFFFFFFFF:
            raise EmissionError(
                f"{kext.label} {what} would move to file offset {value:#x}, past the 32 bits its "
                "load command holds"
            )
        return value

    for kind, offset, _length in kext.image.commands:
        at = header + offset
        if kind == LC_SEGMENT_64:
            segment = next(item for item in kext.segments.values() if item.command_offset == offset)
            struct.pack_into("<Q", output, at + 40, new_offsets[segment.name])
            for section in segment.sections:
                cursor = header + section.command_offset
                kind_bits = section.flags & 0xFF
                if section.file_offset and kind_bits not in S_ZEROFILL_TYPES:
                    struct.pack_into(
                        "<I",
                        output,
                        cursor + 48,
                        moved(
                            section.file_offset,
                            0,
                            f"section {section.segment},{section.name}",
                            segment,
                        ),
                    )
                reloff, nreloc = struct.unpack_from("<II", kext.data, section.command_offset + 56)
                if reloff or nreloc:
                    struct.pack_into(
                        "<I",
                        output,
                        cursor + 56,
                        moved(reloff, 8 * nreloc, f"{section.name} relocations"),
                    )
        elif kind == LC_SYMTAB:
            symoff, count, stroff, strsize = struct.unpack_from("<4I", kext.data, offset + 8)
            struct.pack_into("<I", output, at + 8, moved(symoff, 16 * count, "LC_SYMTAB symoff"))
            struct.pack_into("<I", output, at + 16, moved(stroff, strsize, "LC_SYMTAB stroff"))
        elif kind == LC_DYSYMTAB:
            fields = struct.unpack_from("<18I", kext.data, offset + 8)
            for field, entry, what in (
                (6, 8, "tocoff"),
                (8, 56, "modtaboff"),
                (10, 4, "extrefsymoff"),
                (12, 4, "indirectsymoff"),
                (14, 8, "extreloff"),
                (16, 8, "locreloff"),
            ):
                value = moved(fields[field], entry * fields[field + 1], f"LC_DYSYMTAB {what}")
                struct.pack_into("<I", output, at + 8 + 4 * field, value)
        elif kind in LINKEDIT_DATA_COMMANDS:
            dataoff, datasize = struct.unpack_from("<II", kext.data, offset + 8)
            struct.pack_into(
                "<I", output, at + 8, moved(dataoff, datasize, LINKEDIT_DATA_COMMANDS[kind])
            )
    return new_offsets


def external_prelink_entry(kext: ExternalKext) -> dict[str, Any]:
    """The kext's ``__PRELINK_INFO`` entry: its ``Info.plist`` plus a closure module's keys."""
    entry = copy.deepcopy(dict(kext.info.dictionary))
    executable = kext.info.executable
    entry[PRELINK_BUNDLE_PATH_KEY] = f"{BUNDLE_DIRECTORY}/{executable}.kext"
    entry[PRELINK_RELATIVE_PATH_KEY] = f"{EXECUTABLE_DIRECTORY}/{executable}"
    entry[PRELINK_EXECUTABLE_LOAD_KEY] = kext.text.address
    entry[PRELINK_EXECUTABLE_SOURCE_KEY] = kext.text.address
    entry[PRELINK_EXECUTABLE_SIZE_KEY] = kext.text.size
    entry[PRELINK_KMOD_INFO_KEY] = kext.kmod_info
    return entry


def verify_external(
    image: MachO, kext: ExternalKext, placed: ExternalPlaced, file_offsets: Mapping[str, int]
) -> None:
    """Read the emitted image back: the kext's header, its bytes and every relocated slot."""
    header_offset = file_offsets["__TEXT"]
    if image.offset_of(kext.text.address, 32) != header_offset:
        raise EmissionError(
            f"the emitted image does not map {kext.label}'s header at {kext.text.address:#x} to "
            f"file offset {header_offset:#x}"
        )
    module = MachO(image.data, header_offset)
    if module.filetype != MH_KEXT_BUNDLE or len(module.segments) != len(kext.segments):
        raise EmissionError(f"the emitted header of {kext.label} is not the kext's header")
    for segment in module.segments:
        original = kext.segments[segment.name]
        if (segment.address, segment.size, segment.file_size) != (
            original.address,
            original.size,
            original.file_size,
        ) or segment.file_offset != file_offsets[segment.name]:
            raise EmissionError(
                f"the emitted {kext.label} {segment.name} declares {segment.address:#x}+"
                f"{segment.size:#x} at file offset {segment.file_offset:#x}, not where it was "
                "written"
            )
        for section in segment.sections:
            if (
                section.size
                and section.file_offset
                and section.flags & 0xFF not in S_ZEROFILL_TYPES
                and section.address < segment.address + segment.file_size
                and image.offset_of(section.address, 1) != section.file_offset
            ):
                raise EmissionError(
                    f"the emitted {kext.label} section {section.segment},{section.name} declares "
                    f"file offset {section.file_offset:#x}, not where its bytes are"
                )
    if not any(
        symbol.name == KMOD_INFO_SYMBOL and symbol.value == kext.kmod_info
        for symbol in module.symbols()
    ):
        raise EmissionError(
            f"the emitted header of {kext.label} does not lead to its symbol table: "
            f"{KMOD_INFO_SYMBOL} is not at {kext.kmod_info:#x}"
        )
    values = {site: value for site, value, _external in placed.slots}
    header_end = kext.text.address + 32 + kext.image.command_size
    for segment in kext.segments.values():
        expected = bytearray(kext.read(segment.address, segment.size))
        for site, value in values.items():
            if segment.contains(site, 8):
                struct.pack_into("<Q", expected, site - segment.address, value)
        skip = header_end - segment.address if segment.name == "__TEXT" else 0
        emitted = image.read(segment.address + skip, segment.size - skip)
        if emitted != bytes(expected[skip:]):
            raise EmissionError(
                f"the emitted {kext.label} {segment.name} at {segment.address:#x} does not hold "
                "the kext's bytes with its relocated slots"
            )


def external_report(
    kext: ExternalKext,
    plan: ExternalPlan,
    placed: ExternalPlaced,
    file_offsets: Mapping[str, int],
    libraries: ExternalLibraries,
) -> dict[str, Any]:
    """The ``external_kext`` key of the report."""
    external = sum(1 for _site, _value, is_external in placed.slots if is_external)
    warnings = [
        f"{kext.identifier} lists kernel interface {identifier} in {BUNDLE_LIBRARIES_KEY}, which "
        "the collection does not carry: OSKext will not find it among the prelinked entries"
        for identifier in libraries.missing_interfaces
    ]
    return {
        "identifier": kext.identifier,
        "name": kext.name,
        "bytes": len(kext.data),
        "sha256": hashlib.sha256(kext.data).hexdigest(),
        "segments": [
            {
                "name": segment.name,
                "address": _hex(segment.address),
                "vmsize": segment.size,
                "file_size": segment.file_size,
                "family": EXTERNAL_FAMILY[segment.name],
                "file_offset": file_offsets[segment.name],
                **plan.planned(segment.name).summary(),
            }
            for segment in kext.segments.values()
        ],
        "relocations": {
            "external": external,
            "local": len(placed.slots) - external,
            "kaslr_offsets": len(placed.offsets),
        },
        "resolved": {
            "kernel": len(placed.kernel_names),
            "closure": sum(len(names) for names in placed.closure_names.values()),
            "kernel_names": list(placed.kernel_names),
            "by_module": {module: list(names) for module, names in placed.closure_names.items()},
        },
        "kmod_info": {
            "address": _hex(kext.kmod_info),
            "kmod_address": _hex(kext.kmod_address),
            "name": kext.kmod_name,
        },
        "libraries": {
            "modules": list(libraries.modules),
            "interfaces": list(libraries.interfaces),
            "missing_interfaces": list(libraries.missing_interfaces),
        },
        "plan": plan.summary(),
        "warnings": warnings,
    }


def _image_spans(kernel: MachO, placement: Placement) -> list[tuple[str, int, int]]:
    """Every occupied span of the image before the kext: the families and the kernel's segments."""
    names = {family.target for family in placement.families}
    spans = [
        (
            family.target,
            placement.translate(family.address),
            placement.translate(family.address) + family.size,
        )
        for family in placement.families
    ]
    spans += [
        (f"the kernel's {segment.name}", segment.address, segment.end)
        for segment in kernel.segments
        if segment.size and segment.name not in names
    ]
    return spans


def _index_reserve(headers: int) -> int:
    """The tail ``__PRELINK_TEXT`` keeps for the sparse header index, as layout reserves it."""
    return align_up(8 * headers + 8, ALIGNMENT)


def _hex(value: int) -> str:
    return f"0x{value:x}"


__all__ = [
    "END_ONLY_FAMILIES",
    "END_ROOM_THRESHOLD",
    "EXTERNAL_TARGETS",
    "PLACE_END",
    "PLACE_HOLE",
    "ExternalInfo",
    "ExternalKext",
    "ExternalLibraries",
    "ExternalPlaced",
    "ExternalPlan",
    "ExternalReloc",
    "PlannedSegment",
    "add_external_interfaces",
    "external_libraries",
    "external_prelink_entry",
    "external_report",
    "external_roots",
    "grow_placement",
    "place_external",
    "plan_document",
    "plan_external",
    "read_external_info",
    "rebase_external_header",
    "verify_external",
]
