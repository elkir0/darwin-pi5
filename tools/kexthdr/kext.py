"""Read a class's vtable out of an ``ld -kext`` bundle and compare it with Apple's, slot by slot.

``ld -kext`` on arm64 leaves an ``MH_KEXT_BUNDLE`` whose pointers are classic relocations listed
by ``LC_DYSYMTAB``, all ``ARM64_RELOC_UNSIGNED`` of length 3 (64-bit), not PC-relative:

* an *external* relocation names a symbol through its index in ``LC_SYMTAB`` (usually undefined:
  a function of the kernel or of Apple's kexts); the slot holds an addend, normally 0;
* a *local* relocation carries a section ordinal; the slot already holds the target address (final
  when the kext was linked at its final addresses, relative to 0 otherwise).

``r_address`` is relative to the address of the image's first segment (measured with ``ld -kext``,
linked at 0 and with ``-segaddr``).  An image flagged ``MH_SPLIT_SEGS``, a scattered relocation or
any other relocation kind is refused rather than guessed.

The comparison: every slot of the kext's class must name Apple's symbol, except a pure slot of
Apple's, which the kext's class must implement, and a slot the kext's class overrides.  Slots past
Apple's length are the kext's own new virtuals.
"""

from __future__ import annotations

import struct
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Final

from tools.kexthdr.errors import KextError
from tools.kexthdr.symbols import owned_by, vtable_symbol
from tools.kexthdr.vtable import HEADER_WORDS, Slot, Vtable
from tools.prelink.macho import LC_DYSYMTAB, LC_SYMTAB, MH_KEXT_BUNDLE, MachO

MH_SPLIT_SEGS: Final = 0x20
ARM64_RELOC_UNSIGNED: Final = 0
N_STAB: Final = 0xE0
N_TYPE: Final = 0x0E
N_SECT: Final = 0x0E
N_UNDF: Final = 0x00
N_EXT: Final = 0x01


@dataclass(frozen=True, slots=True)
class Nlist:
    """One ``nlist_64`` entry of the kext, undefined ones included."""

    name: str
    kind: int
    section: int
    value: int

    @property
    def defined(self) -> bool:
        return not self.kind & N_STAB and self.kind & N_TYPE == N_SECT

    @property
    def external(self) -> bool:
        return bool(self.kind & N_EXT)


@dataclass(frozen=True, slots=True)
class Relocation:
    """One pointer relocation: where it is and what it names."""

    address: int
    external: bool
    symbol: str | None
    section: int
    value: int


class KextBundle:
    """An ``MH_KEXT_BUNDLE`` read for its symbols and its pointer relocations."""

    def __init__(self, image: MachO, path: Path | None = None) -> None:
        where = path or "kext"
        if image.filetype != MH_KEXT_BUNDLE:
            raise KextError(
                f"{where} is a Mach-O of file type {image.filetype}, not MH_KEXT_BUNDLE"
            )
        flags = struct.unpack_from("<I", image.data, image.offset + 24)[0]
        if flags & MH_SPLIT_SEGS:
            raise KextError(f"{where} is flagged MH_SPLIT_SEGS, which ld -kext does not produce")
        if not image.segments:
            raise KextError(f"{where} has no segment")
        self.image = image
        self.path = path
        self.base = image.segments[0].address
        self.symbols = self._read_symbols()
        defined: dict[int, list[Nlist]] = {}
        by_name: dict[str, set[int]] = {}
        for entry in self.symbols:
            if entry.defined:
                defined.setdefault(entry.value, []).append(entry)
                by_name.setdefault(entry.name, set()).add(entry.value)
        self._defined = {
            address: tuple(
                dict.fromkeys(entry.name for entry in sorted(found, key=lambda e: not e.external))
            )
            for address, found in defined.items()
        }
        self._by_name = by_name
        self.relocations = self._read_relocations()

    @classmethod
    def from_path(cls, path: Path) -> KextBundle:
        return cls(MachO.from_path(path), path)

    def _read_symbols(self) -> tuple[Nlist, ...]:
        found = self.image.command(LC_SYMTAB)
        if found is None:
            raise KextError(f"{self.path or 'kext'} has no LC_SYMTAB")
        data = self.image.data
        symoff, count, stroff, strsize = struct.unpack_from("<4I", data, found[0] + 8)
        if symoff + 16 * count > len(data) or stroff + strsize > len(data):
            raise KextError(f"the symbol table at {symoff:#x} is outside the file")
        strings = data[stroff : stroff + strsize]
        entries: list[Nlist] = []
        for index in range(count):
            strx, kind, section, _desc, value = struct.unpack_from(
                "<IBBHQ", data, symoff + 16 * index
            )
            end = strings.find(b"\0", strx)
            if strx >= len(strings) or end < 0:
                raise KextError(f"symbol {index} has a name outside the string table")
            entries.append(
                Nlist(
                    name=strings[strx:end].decode("utf-8", "replace"),
                    kind=kind,
                    section=section,
                    value=value,
                )
            )
        return tuple(entries)

    def _read_relocations(self) -> dict[int, Relocation]:
        found = self.image.command(LC_DYSYMTAB)
        if found is None:
            raise KextError(f"{self.path or 'kext'} has no LC_DYSYMTAB")
        fields = struct.unpack_from("<18I", self.image.data, found[0] + 8)
        extreloff, nextrel, locreloff, nlocrel = fields[14:18]
        relocations: dict[int, Relocation] = {}
        for offset, count, external in ((extreloff, nextrel, True), (locreloff, nlocrel, False)):
            if offset + 8 * count > len(self.image.data):
                raise KextError(f"relocations at {offset:#x} run past the file")
            for index in range(count):
                relocation = self._read_relocation(offset + 8 * index, external)
                if relocation.address in relocations:
                    raise KextError(f"two relocations at {relocation.address:#x}")
                relocations[relocation.address] = relocation
        return relocations

    def _read_relocation(self, offset: int, expected_external: bool) -> Relocation:
        r_address, info = struct.unpack_from("<iI", self.image.data, offset)
        if r_address < 0:
            raise KextError(f"scattered relocation at file offset {offset:#x} is not supported")
        number = info & 0xFFFFFF
        pcrel = (info >> 24) & 1
        length = (info >> 25) & 3
        external = bool((info >> 27) & 1)
        kind = (info >> 28) & 0xF
        if kind != ARM64_RELOC_UNSIGNED or length != 3 or pcrel:
            raise KextError(
                f"relocation at file offset {offset:#x} is type {kind}, length {length}, "
                f"pcrel {pcrel}: only 64-bit ARM64_RELOC_UNSIGNED pointers are read"
            )
        if external != expected_external:
            table = "external" if expected_external else "local"
            raise KextError(
                f"the {table} relocation at file offset {offset:#x} has r_extern {external:d}"
            )
        address = self.base + r_address
        value = struct.unpack("<Q", self.image.read(address, 8))[0]
        symbol: str | None = None
        if external:
            if number >= len(self.symbols):
                raise KextError(f"relocation at {address:#x} names symbol {number}, past the table")
            symbol = self.symbols[number].name
        return Relocation(
            address=address,
            external=external,
            symbol=symbol,
            section=0 if external else number,
            value=value,
        )

    def names_at(self, address: int) -> tuple[str, ...]:
        """The kext's own defined symbols at ``address``, external names first."""
        return self._defined.get(address, ())

    def address_of(self, name: str) -> int:
        found = self._by_name.get(name)
        if not found:
            raise KextError(f"{self.path or 'kext'} does not define {name}")
        if len(found) != 1:
            raise KextError(f"{name} is defined at {len(found)} addresses of the kext")
        return next(iter(found))

    def vtable(self, class_name: str) -> Vtable:
        """Read ``class_name``'s vtable: one slot per relocated word after the two header words.

        The slots end at the first word without a relocation (``-fapple-kext`` ends a vtable with a
        zero word), at the next symbol, or at the end of the vtable's section (``__got`` follows
        ``__const`` directly in ``ld -kext`` output).
        """
        symbol = vtable_symbol(class_name)
        address = self.address_of(symbol)
        for word in range(HEADER_WORDS):
            site = address + 8 * word
            if site in self.relocations or struct.unpack("<Q", self.image.read(site, 8))[0]:
                raise KextError(f"{symbol} at {address:#x}: header word {word} is not zero")
        sections = [section for section in self.image.sections if section.address <= address]
        sections = [section for section in sections if address < section.end]
        limit = min(section.end for section in sections) if sections else None
        following = [start for start in self._defined if start > address]
        if following:
            limit = min(following) if limit is None else min(limit, *following)
        slots: list[Slot] = []
        site = address + 8 * HEADER_WORDS
        while site in self.relocations and (limit is None or site + 8 <= limit):
            relocation = self.relocations[site]
            if relocation.external:
                assert relocation.symbol is not None
                name = (
                    relocation.symbol
                    if relocation.value == 0
                    else f"{relocation.symbol}+{relocation.value:#x}"
                )
                slots.append(Slot(index=len(slots), target=None, names=(name,)))
            else:
                slots.append(
                    Slot(
                        index=len(slots),
                        target=relocation.value,
                        names=self.names_at(relocation.value),
                    )
                )
            site += 8
        if not slots:
            raise KextError(f"{symbol} at {address:#x} has no relocated slot")
        return Vtable(class_name=class_name, address=address, slots=tuple(slots))


@dataclass(slots=True)
class Comparison:
    """The outcome of comparing a kext class's vtable with Apple's class's one."""

    apple: str
    kext: str
    compared: int = 0
    equal: int = 0
    overridden: int = 0
    pure_implemented: int = 0
    added: int = 0
    pure_left: list[int] = field(default_factory=list)
    mismatches: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return not self.mismatches and not self.pure_left

    def summary(self) -> str:
        return (
            f"{self.kext} against {self.apple}: {self.compared} slots compared, "
            f"{self.equal} equal, "
            f"{self.overridden} overridden, {self.pure_implemented} pure implemented, "
            f"{self.added} added by the kext; {len(self.mismatches)} mismatches "
            f"({len(self.pure_left)} of them pure slots left pure)"
        )


def _label(slot: Slot, demangled: Mapping[str, str]) -> str:
    label = slot.label()
    text = demangled.get(label)
    return f"{label} ({text})" if text and text != label else label


def compare(
    apple: Vtable,
    kext: Vtable,
    kext_class: str,
    demangled: Mapping[str, str] | None = None,
) -> Comparison:
    """Compare ``kext`` (the kext's class) with ``apple`` (its Apple parent), slot by slot."""
    names = demangled or {}
    result = Comparison(apple=apple.class_name, kext=kext_class)
    for theirs, ours in zip(apple.slots, kext.slots, strict=False):
        result.compared += 1
        index = theirs.index
        own = any(owned_by(name, kext_class) for name in ours.names)
        if theirs.pure:
            if own:
                result.pure_implemented += 1
            elif ours.pure:
                result.pure_left.append(index)
                result.mismatches.append(
                    f"slot {index}: pure in {apple.class_name} and still pure in the kext; "
                    f"{kext_class} must implement it"
                )
            else:
                result.mismatches.append(
                    f"slot {index}: pure in {apple.class_name}, but the kext names "
                    f"{_label(ours, names)}, not a method of {kext_class}"
                )
        elif set(ours.names) & set(theirs.names):
            result.equal += 1
        elif own:
            result.overridden += 1
        else:
            result.mismatches.append(
                f"slot {index}: the kext names {_label(ours, names)}, {apple.class_name}'s "
                f"vtable names {_label(theirs, names)}"
            )
    if len(kext) < len(apple):
        result.mismatches.append(
            f"the kext's {kext_class} vtable has {len(kext)} slots, {apple.class_name}'s has "
            f"{len(apple)}: slots {len(kext)} to {len(apple) - 1} are missing"
        )
    for ours in kext.slots[len(apple) :]:
        result.added += 1
        if ours.pure:
            result.pure_left.append(ours.index)
            result.mismatches.append(f"slot {ours.index}: added by the kext as a pure virtual")
        elif not any(owned_by(name, kext_class) for name in ours.names):
            result.mismatches.append(
                f"slot {ours.index}: added by the kext but names {_label(ours, names)}, "
                f"not a method of {kext_class}"
            )
    return result


__all__ = [
    "ARM64_RELOC_UNSIGNED",
    "MH_SPLIT_SEGS",
    "Comparison",
    "KextBundle",
    "Nlist",
    "Relocation",
    "compare",
]
