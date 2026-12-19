"""Read C++ vtables and registered class sizes out of a kernel collection and out of our kernel.

A kernel vtable ``__ZTV<len><Class>`` starts with two words -- offset-to-top and the RTTI pointer,
both 0 in the kernel, which is built without RTTI -- followed by one 8-byte slot per virtual
function.  **Slot numbers follow the C++ ABI: slot 0 is the word at the vtable symbol + 16.**
(Mission 2 counted the two header words, so its slot numbers are these plus 2.)

* In a collection (``MH_FILESET``, chained fixups) each slot is a chained-fixup site of the root
  whose target is the function; the slots end at the first word that is not a fixup site.  A slot
  whose target is ``___cxa_pure_virtual`` is a pure virtual.  Names come from the ``LC_SYMTAB`` of
  the kernel entry and of every fileset entry.
* In our kernel (a plain arm64 Mach-O without fixups) the slots are plain 64-bit addresses; they end
  at the first zero word or at the next symbol.

The size a class registers is the third argument of ``OSMetaClass::OSMetaClass(this, name, super,
size)``, written to ``w3`` by ``movz`` (and an optional ``movk ... lsl #16``) before the ``bl`` of
the class's ``MetaClass`` constructor.
"""

from __future__ import annotations

import struct
from bisect import bisect_right
from dataclasses import dataclass
from pathlib import Path
from typing import Final

from tools.kexthdr.errors import MetaClassError, VtableError
from tools.kexthdr.symbols import PURE_VIRTUAL, metaclass_constructor_symbols, vtable_symbol
from tools.prelink.errors import MachOError
from tools.prelink.macho import (
    LC_DYLD_CHAINED_FIXUPS,
    MH_FILESET,
    MachO,
    SymbolTable,
)

KERNEL_ENTRY: Final = "com.apple.kernel"
HEADER_WORDS: Final = 2
MAX_INSTRUCTIONS: Final = 64
REGISTER_SIZE: Final = 3  # w3: the size argument of OSMetaClass::OSMetaClass


@dataclass(frozen=True, slots=True)
class Slot:
    """One vtable slot: its C++ ABI index, the function it points at and that function's names.

    ``target`` is ``None`` for a chained pointer into another collection of the boot.
    """

    index: int
    target: int | None
    names: tuple[str, ...]

    @property
    def pure(self) -> bool:
        return PURE_VIRTUAL in self.names

    @property
    def symbol(self) -> str | None:
        return self.names[0] if self.names else None

    def label(self) -> str:
        """The slot as a dump prints it: its symbol, ``<pure>`` or an unnamed address."""
        if self.pure:
            return "<pure>"
        if self.names:
            return self.names[0]
        if self.target is None:
            return "<other collection>"
        return f"<unnamed {self.target:#x}>"


@dataclass(frozen=True, slots=True)
class Vtable:
    """A class's vtable: where it is and its slots, slot ``i`` at ``address + 16 + 8 * i``."""

    class_name: str
    address: int
    slots: tuple[Slot, ...]

    def __len__(self) -> int:
        return len(self.slots)

    def pure_slots(self) -> list[int]:
        return [slot.index for slot in self.slots if slot.pure]


def _check_header(read: bytes, address: int, symbol: str) -> None:
    offset_to_top, rtti = struct.unpack("<2Q", read)
    if offset_to_top or rtti:
        raise VtableError(
            f"{symbol} at {address:#x} starts with offset-to-top {offset_to_top:#x} and RTTI "
            f"{rtti:#x}, not the two zero words of a primary kernel vtable"
        )


class Collection:
    """A kernel collection opened for vtable reading: its fixup sites and every entry's symbols."""

    def __init__(self, image: MachO, path: Path | None = None) -> None:
        if image.filetype != MH_FILESET:
            raise VtableError(
                f"{path or 'collection'} is a Mach-O of file type {image.filetype}, not an "
                f"MH_FILESET kernel collection"
            )
        self.image = image
        self.path = path
        self.kernel = MachO(image.data, image.entry(KERNEL_ENTRY).file_offset)
        self._sites: dict[int, int | None] = {
            fixup.site: fixup.target for fixup in image.iter_fixups()
        }
        names: dict[int, list[tuple[bool, str]]] = {}
        definitions: dict[str, set[int]] = {}
        entries = sorted(image.entries, key=lambda entry: entry.identifier != KERNEL_ENTRY)
        for entry in entries:
            module = self.kernel if entry.identifier == KERNEL_ENTRY else None
            if module is None:
                module = MachO(image.data, entry.file_offset)
            for symbol in module.symbols():
                names.setdefault(symbol.value, []).append((symbol.external, symbol.name))
                definitions.setdefault(symbol.name, set()).add(symbol.value)
        self._names = {
            address: tuple(
                dict.fromkeys(name for _external, name in sorted(found, key=lambda x: not x[0]))
            )
            for address, found in names.items()
        }
        self._definitions = definitions

    @classmethod
    def from_path(cls, path: Path) -> Collection:
        return cls(MachO.from_path(path), path)

    def names_at(self, address: int) -> tuple[str, ...]:
        """Every symbol that starts at ``address``, external names first, kernel entry first."""
        return self._names.get(address, ())

    def defines(self, name: str) -> bool:
        return name in self._definitions

    def address_of(self, name: str) -> int:
        """The unique address that defines ``name`` in any entry of the collection."""
        found = self._definitions.get(name)
        if not found:
            raise VtableError(f"no entry of the collection defines {name}")
        if len(found) != 1:
            raise VtableError(
                f"{name} is defined at {len(found)} addresses of the collection: "
                + ", ".join(f"{address:#x}" for address in sorted(found))
            )
        return next(iter(found))

    def is_site(self, address: int) -> bool:
        return address in self._sites

    def vtable(self, class_name: str) -> Vtable:
        """Read ``class_name``'s vtable: one slot per chained-fixup site after the header words."""
        symbol = vtable_symbol(class_name)
        address = self.address_of(symbol)
        if address in self._sites or address + 8 in self._sites:
            raise VtableError(f"{symbol} at {address:#x} has a pointer in its two header words")
        _check_header(self.image.read(address, 16), address, symbol)
        slots: list[Slot] = []
        site = address + 8 * HEADER_WORDS
        while site in self._sites and (not slots or site not in self._names):
            target = self._sites[site]
            names = () if target is None else self.names_at(target)
            slots.append(Slot(index=len(slots), target=target, names=names))
            site += 8
        if not slots:
            raise VtableError(f"{symbol} at {address:#x}: no chained-fixup site at slot 0")
        return Vtable(class_name=class_name, address=address, slots=tuple(slots))

    def registered_size(self, class_name: str) -> tuple[int, str, int]:
        """``(size, constructor symbol, its address)`` of ``class_name``'s ``MetaClass``."""
        for symbol in metaclass_constructor_symbols(class_name):
            if self.defines(symbol):
                address = self.address_of(symbol)
                return registered_size(self.image, address, symbol), symbol, address
        wanted = " nor ".join(metaclass_constructor_symbols(class_name))
        raise MetaClassError(f"the collection defines neither {wanted}")


def kernel_vtable(image: MachO, class_name: str, path: Path | None = None) -> Vtable:
    """Read ``class_name``'s vtable in an unstripped kernel whose pointers are plain addresses."""
    where = path or "kernel"
    if image.filetype == MH_FILESET:
        raise VtableError(f"{where} is a kernel collection, not a plain kernel")
    if image.command(LC_DYLD_CHAINED_FIXUPS) is not None:
        raise VtableError(
            f"{where} carries chained fixups; this tool reads a kernel whose vtables hold plain "
            "addresses"
        )
    table = SymbolTable(image)
    symbol = vtable_symbol(class_name)
    if not table.defines(symbol):
        raise VtableError(f"{where} does not define {symbol} (an unstripped kernel is needed)")
    address = table.address_of(symbol)
    _check_header(image.read(address, 16), address, symbol)
    starts = sorted({entry.value for entry in table.symbols})
    following = bisect_right(starts, address)
    limit = starts[following] if following < len(starts) else None
    slots: list[Slot] = []
    site = address + 8 * HEADER_WORDS
    while limit is None or site < limit:
        try:
            word = struct.unpack("<Q", image.read(site, 8))[0]
        except MachOError as exc:  # the end of the backing extent ends the table
            if not slots:
                raise VtableError(f"{symbol} at {address:#x}: slot 0 is not readable") from exc
            break
        if word == 0:
            break
        slots.append(Slot(index=len(slots), target=word, names=table.names_at(word)))
        site += 8
    if not slots:
        raise VtableError(f"{symbol} at {address:#x} in {where} has no slot")
    return Vtable(class_name=class_name, address=address, slots=tuple(slots))


def _is_bl(word: int) -> bool:
    return word & 0xFC000000 == 0x94000000


def _ends_function(word: int) -> bool:
    """``b`` (a tail call) or ``ret``/``retaa``/``retab``."""
    return word & 0xFC000000 == 0x14000000 or word & 0xFFFFF000 == 0xD65F0000


def _move_wide_w(word: int, opcode: int) -> tuple[int, int] | None:
    """``(imm16, shift)`` of a 32-bit ``movz`` (0x52800000) or ``movk`` (0x72800000) to w3."""
    if word & 0xFF800000 != opcode or word & 0x1F != REGISTER_SIZE:
        return None
    hw = (word >> 21) & 3
    if hw > 1:
        return None
    return (word >> 5) & 0xFFFF, 16 * hw


def _writes_register(word: int, register: int) -> bool:
    """True when ``word`` may write ``register`` (data processing, integer loads; conservative)."""
    rd = word & 0x1F
    if (word >> 26) & 0x7 == 0b100:  # data processing, immediate
        return rd == register
    if (word >> 25) & 0x7 == 0b101:  # data processing, register
        return rd == register
    vector = (word >> 26) & 1
    if (word >> 27) & 0x7 == 0b111 and not vector:  # load/store register
        return (word >> 22) & 0x3 != 0 and rd == register
    if (word >> 27) & 0x7 == 0b101 and not vector:  # load/store pair
        return bool((word >> 22) & 1) and register in (rd, (word >> 10) & 0x1F)
    if (word >> 27) & 0x7 == 0b011 and not vector and (word >> 24) & 0x3 == 0:  # load literal
        return rd == register
    return False


def registered_size(image: MachO, address: int, symbol: str = "MetaClass constructor") -> int:
    """The value in ``w3`` at the first ``bl`` of the code at ``address``, from ``movz``/``movk``.

    Reads at most :data:`MAX_INSTRUCTIONS` instructions, stops at a ``ret`` or a tail-call ``b``,
    and forgets ``w3`` whenever another instruction may write it or a call clobbers it.  Refuses
    when no ``movz w3`` precedes a ``bl``.
    """
    backing = [
        segment
        for segment in image.segments
        if segment.address <= address < segment.address + segment.file_size
    ]
    if len(backing) != 1:
        raise MetaClassError(f"{symbol} at {address:#x} is not backed by one segment of the file")
    available = (backing[0].address + backing[0].file_size - address) // 4
    count = min(MAX_INSTRUCTIONS, available)
    words = struct.unpack(f"<{count}I", image.read(address, 4 * count))
    value: int | None = None
    for word in words:
        if _is_bl(word):
            if value is not None:
                return value
            continue
        movz = _move_wide_w(word, 0x52800000)
        movk = _move_wide_w(word, 0x72800000)
        if movz is not None:
            value = movz[0] << movz[1]
        elif movk is not None:
            value = (
                None
                if value is None
                else (value & ~(0xFFFF << movk[1]) & 0xFFFFFFFF) | movk[0] << movk[1]
            )
        elif _writes_register(word, REGISTER_SIZE):
            value = None
        if _ends_function(word):
            break
    raise MetaClassError(
        f"{symbol} at {address:#x}: no movz w3 precedes a bl in its first {count} instructions, "
        "so the size it registers with OSMetaClass::OSMetaClass cannot be read"
    )


__all__ = [
    "HEADER_WORDS",
    "KERNEL_ENTRY",
    "MAX_INSTRUCTIONS",
    "Collection",
    "Slot",
    "Vtable",
    "kernel_vtable",
    "registered_size",
]
