"""Read 64-bit little-endian ARM64 Mach-O images: segments, symbols and chained pointers.

A kernel collection is one file holding many Mach-O images.  The root image is an ``MH_FILESET``
whose load commands carry one ``LC_FILESET_ENTRY`` per embedded image, and every file offset an
embedded image declares is absolute in the file, so :class:`MachO` can be constructed at any
offset and still find its payload.

The tool reads three things here:

* the segments and sections, which give every address a file offset and a protection;
* ``LC_SYMTAB``, which names the kernel's addresses so a kext reference can be re-pointed at the
  same symbol in the native kernel;
* ``LC_DYLD_CHAINED_FIXUPS`` of the collection root, which is where a fileset keeps the pointer
  list of *every* entry: one chain table per coalesced segment, ``segment_offset`` relative to the
  collection's own base address (``DYLD_CHAINED_PTR_64_KERNEL_CACHE``, format 8, and
  ``PTR_ARM64E_KERNEL``, format 7).

Nothing here writes an image; :mod:`tools.prelink.emit` does, in a copy of the native kernel.
"""

from __future__ import annotations

import struct
from bisect import bisect_right
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import Final

from tools.prelink.errors import MachOError, SymbolError, UnsupportedFormat

MASK_64: Final = (1 << 64) - 1
MH_MAGIC_64: Final = 0xFEEDFACF
CPU_TYPE_ARM64: Final = 0x0100000C
MH_EXECUTE: Final = 2
MH_KEXT_BUNDLE: Final = 11
MH_FILESET: Final = 12
LC_SEGMENT_64: Final = 0x19
LC_SYMTAB: Final = 0x2
LC_DYSYMTAB: Final = 0xB
LC_DYLD_CHAINED_FIXUPS: Final = 0x80000034
LC_FILESET_ENTRY: Final = 0x80000035
LC_SEGMENT_SPLIT_INFO: Final = 0x2A
LC_UUID: Final = 0x1B
PTR_ARM64E_KERNEL: Final = 7
PTR_64_KERNEL_CACHE: Final = 8
N_STAB: Final = 0xE0
N_TYPE: Final = 0x0E
N_SECT: Final = 0x0E
N_EXT: Final = 0x01
MAX_CHAIN_STEPS: Final = 1 << 14
# section_64 flags that mark a section as holding instructions (``__text``, ``__stubs``,
# ``__auth_stubs`` and friends); a word scan of executable code restricts itself to them.
S_ATTR_PURE_INSTRUCTIONS: Final = 0x80000000
S_ATTR_SOME_INSTRUCTIONS: Final = 0x00000400
INSTRUCTION_SECTION_FLAGS: Final = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS


def align_up(value: int, alignment: int) -> int:
    """Round ``value`` up to the next multiple of ``alignment``."""
    if alignment <= 0 or alignment & (alignment - 1):
        raise ValueError(f"alignment must be a power of two, got {alignment}")
    return (value + alignment - 1) & ~(alignment - 1)


def align_down(value: int, alignment: int) -> int:
    """Round ``value`` down to a multiple of ``alignment``."""
    if alignment <= 0 or alignment & (alignment - 1):
        raise ValueError(f"alignment must be a power of two, got {alignment}")
    return value & ~(alignment - 1)


def sign_extend(value: int, bits: int) -> int:
    """Interpret ``bits`` of ``value`` as a two's complement signed number."""
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


@dataclass(frozen=True, slots=True)
class Section:
    """One ``section_64``, with the file offset of the structure that describes it."""

    name: str
    segment: str
    address: int
    size: int
    file_offset: int
    alignment: int
    flags: int
    command_offset: int

    @property
    def end(self) -> int:
        return self.address + self.size


@dataclass(frozen=True, slots=True)
class Segment:
    """One ``segment_command_64`` of an image, payload offsets absolute in the file."""

    name: str
    address: int
    size: int
    file_offset: int
    file_size: int
    max_protection: int
    initial_protection: int
    command_offset: int
    sections: tuple[Section, ...]

    @property
    def end(self) -> int:
        return self.address + self.size

    @property
    def mapped(self) -> bool:
        """True when the segment owns address space (``__LINKEDIT`` is the usual exception)."""
        return self.size > 0 and self.name != "__LINKEDIT"

    def contains(self, address: int, length: int = 1) -> bool:
        return self.address <= address and address + length <= self.end


@dataclass(frozen=True, slots=True)
class FilesetEntry:
    """One ``LC_FILESET_ENTRY``: the identifier and where its Mach-O header lives."""

    identifier: str
    address: int
    file_offset: int


@dataclass(frozen=True, slots=True)
class Symbol:
    """One defined ``nlist_64``: a name, an address and the section it belongs to."""

    name: str
    value: int
    section: int
    external: bool


@dataclass(frozen=True, slots=True)
class Fixup:
    """One chained-pointer site.

    ``target`` is ``None`` when the pointer names another collection of the same boot (the boot,
    system or auxiliary kernel collection).  Its base is not in this file, so the site is counted
    and left alone.
    """

    site: int
    target: int | None
    pointer_format: int
    authenticated: bool
    cache_level: int = 0


class MachO:
    """One Mach-O image inside a file, read-only.

    ``offset`` is the absolute file offset of the image's ``mach_header_64``.  Segment and section
    file offsets and entry offsets are reported as the load commands declare them: absolute in
    ``data`` for a thin image and for the member of a file set, but relative to its slice for a
    slice of a fat file (its ``__TEXT`` is at fileoff 0: add ``offset``, as ``tools.uuidtext``
    does). Raises :class:`MachOError` or :class:`UnsupportedFormat` for anything it does not
    understand.
    """

    def __init__(self, data: bytes, offset: int = 0) -> None:
        self.data = data
        self.offset = offset
        if offset < 0 or offset + 32 > len(data):
            raise MachOError(
                f"Mach-O header at {offset:#x} is outside the {len(data):#x}-byte file"
            )
        magic, cpu, subtype, filetype, ncmds, sizeofcmds = struct.unpack_from("<6I", data, offset)
        if magic != MH_MAGIC_64:
            raise MachOError(
                f"no 64-bit little-endian Mach-O header at {offset:#x}: magic {magic:#x}"
            )
        if cpu != CPU_TYPE_ARM64:
            raise UnsupportedFormat(f"CPU type {cpu:#x} at {offset:#x} is not arm64")
        self.cpu_subtype = subtype
        self.filetype = filetype
        self.command_count = ncmds
        self.command_size = sizeofcmds
        commands_end = offset + 32 + sizeofcmds
        if commands_end > len(data):
            raise MachOError(
                f"load commands at {offset:#x} end at {commands_end:#x}, past the "
                f"{len(data):#x}-byte file"
            )
        commands: list[tuple[int, int, int]] = []
        segments: list[Segment] = []
        entries: list[FilesetEntry] = []
        cursor = offset + 32
        for _ in range(ncmds):
            if cursor + 8 > commands_end:
                raise MachOError(f"truncated load command at {cursor:#x}")
            kind, length = struct.unpack_from("<II", data, cursor)
            if length < 8 or length % 8 or cursor + length > commands_end:
                raise MachOError(f"load command {kind:#x} at {cursor:#x} has extent {length:#x}")
            commands.append((kind, cursor, length))
            if kind == LC_SEGMENT_64:
                segments.append(self._read_segment(cursor, length))
            elif kind == LC_FILESET_ENTRY:
                entries.append(self._read_fileset_entry(cursor, length))
            cursor += length
        if cursor != commands_end:
            raise MachOError(
                f"load commands at {offset:#x} end at {cursor:#x}, not {commands_end:#x}"
            )
        self.commands: tuple[tuple[int, int, int], ...] = tuple(commands)
        self.segments: tuple[Segment, ...] = tuple(segments)
        self.sections: tuple[Section, ...] = tuple(
            section for segment in segments for section in segment.sections
        )
        self.entries: tuple[FilesetEntry, ...] = tuple(entries)

    def _read_segment(self, offset: int, length: int) -> Segment:
        name, address, size, file_offset, file_size = struct.unpack_from(
            "<16s4Q", self.data, offset + 8
        )
        max_prot, init_prot, count, _flags = struct.unpack_from("<4I", self.data, offset + 56)
        if length < 72 + 80 * count:
            raise MachOError(
                f"segment at {offset:#x} declares {count} sections but is {length:#x} bytes"
            )
        if file_size > size or address + size > 1 << 64:
            raise MachOError(f"segment at {offset:#x} has an inconsistent extent")
        sections = tuple(self._read_section(offset + 72 + 80 * index) for index in range(count))
        for section in sections:
            if section.size and not address <= section.address <= section.end <= address + size:
                raise MachOError(f"section {section.segment},{section.name} is outside its segment")
        return Segment(
            name=_text(name),
            address=address,
            size=size,
            file_offset=file_offset,
            file_size=file_size,
            max_protection=max_prot,
            initial_protection=init_prot,
            command_offset=offset,
            sections=sections,
        )

    def _read_section(self, offset: int) -> Section:
        name, segment, address, size, file_offset = struct.unpack_from(
            "<16s16sQQI", self.data, offset
        )
        alignment = struct.unpack_from("<I", self.data, offset + 52)[0]
        flags = struct.unpack_from("<I", self.data, offset + 64)[0]
        return Section(
            name=_text(name),
            segment=_text(segment),
            address=address,
            size=size,
            file_offset=file_offset,
            alignment=alignment,
            flags=flags,
            command_offset=offset,
        )

    def _read_fileset_entry(self, offset: int, length: int) -> FilesetEntry:
        address, file_offset, name_offset = struct.unpack_from("<QQI", self.data, offset + 8)
        if name_offset >= length:
            raise MachOError(f"fileset entry at {offset:#x} names a string past its command")
        start = offset + name_offset
        end = self.data.find(b"\0", start, offset + length)
        if end < 0:
            raise MachOError(f"fileset entry at {offset:#x} has an unterminated identifier")
        try:
            identifier = self.data[start:end].decode()
        except UnicodeDecodeError as exc:
            raise MachOError(f"fileset entry at {offset:#x} is not UTF-8") from exc
        if not identifier:
            raise MachOError(f"fileset entry at {offset:#x} has an empty identifier")
        return FilesetEntry(identifier=identifier, address=address, file_offset=file_offset)

    @classmethod
    def from_path(cls, path: Path, offset: int = 0) -> MachO:
        """Read ``path`` and parse the image at ``offset``."""
        return cls(path.read_bytes(), offset)

    @classmethod
    def from_bytes(cls, data: bytes | bytearray, offset: int = 0) -> MachO:
        """Parse the image at ``offset`` out of ``data`` held in memory."""
        return cls(bytes(data), offset)

    @property
    def base_address(self) -> int:
        """The image's own base: the lowest mapped address it declares.

        This is what a chained-pointer ``segment_offset`` and a kernel-cache pointer target are
        relative to.
        """
        mapped = [segment.address for segment in self.segments if segment.size]
        if not mapped:
            raise MachOError(f"image at {self.offset:#x} has no segment with a size")
        return min(mapped)

    def command(self, kind: int) -> tuple[int, int] | None:
        """Return ``(offset, length)`` of the first load command ``kind``, if any."""
        for command, offset, length in self.commands:
            if command == kind:
                return offset, length
        return None

    def command_count_of(self, kind: int) -> int:
        return sum(1 for command, _offset, _length in self.commands if command == kind)

    def segment(self, name: str) -> Segment:
        """Return the one segment named ``name``, refusing an absent or duplicated name."""
        found = [segment for segment in self.segments if segment.name == name]
        if len(found) != 1:
            raise MachOError(f"image at {self.offset:#x} has {len(found)} {name} segments, not one")
        return found[0]

    def has_segment(self, name: str) -> bool:
        return any(segment.name == name for segment in self.segments)

    def entry(self, identifier: str) -> FilesetEntry:
        """Return the fileset entry named ``identifier``."""
        found = [entry for entry in self.entries if entry.identifier == identifier]
        if len(found) != 1:
            raise MachOError(f"collection has {len(found)} fileset entries named {identifier!r}")
        return found[0]

    def offset_of(self, address: int, length: int = 1) -> int:
        """File offset of ``length`` bytes at ``address``; refuses ambiguity and holes."""
        matches = [
            segment.file_offset + address - segment.address
            for segment in self.segments
            if segment.address <= address
            and address + length <= segment.address + segment.file_size
        ]
        if len(matches) != 1:
            raise MachOError(f"address {address:#x}+{length:#x} has {len(matches)} backing extents")
        return matches[0]

    def read(self, address: int, length: int) -> bytes:
        """Bytes of the image at ``address``."""
        offset = self.offset_of(address, length)
        return self.data[offset : offset + length]

    def uuid(self) -> bytes | None:
        """The 16 bytes of ``LC_UUID``, or ``None`` when the image carries none."""
        found = self.command(LC_UUID)
        return None if found is None else bytes(self.data[found[0] + 8 : found[0] + 24])

    def symbols(self) -> tuple[Symbol, ...]:
        """Defined section symbols of ``LC_SYMTAB``; undefined and debug entries are skipped."""
        found = self.command(LC_SYMTAB)
        if found is None:
            return ()
        symoff, count, stroff, strsize = struct.unpack_from("<4I", self.data, found[0] + 8)
        if symoff + 16 * count > len(self.data) or stroff + strsize > len(self.data):
            raise MachOError(
                f"symbol table at {symoff:#x} is outside the {len(self.data):#x}-byte file"
            )
        strings = self.data[stroff : stroff + strsize]
        symbols: list[Symbol] = []
        for index in range(count):
            strx, kind, section, _desc, value = struct.unpack_from(
                "<IBBHQ", self.data, symoff + 16 * index
            )
            if kind & N_STAB or kind & N_TYPE != N_SECT:
                continue
            symbols.append(
                Symbol(
                    name=_cstring(strings, strx),
                    value=value,
                    section=section,
                    external=bool(kind & N_EXT),
                )
            )
        return tuple(symbols)

    def fixups(self) -> tuple[Fixup, ...]:
        """Every chained-pointer site of this image, decoded from ``LC_DYLD_CHAINED_FIXUPS``."""
        return tuple(self.iter_fixups())

    def iter_fixups(self) -> Iterator[Fixup]:
        """Stream the chained-pointer sites; a collection root has hundreds of thousands."""
        found = self.command(LC_DYLD_CHAINED_FIXUPS)
        if found is None:
            return
        dataoff, datasize = struct.unpack_from("<II", self.data, found[0] + 8)
        end = dataoff + datasize
        if end > len(self.data):
            raise MachOError(
                f"chained fixups at {dataoff:#x} run past the {len(self.data):#x}-byte file"
            )
        (
            _version,
            starts_offset,
            _imports_offset,
            _symbols_offset,
            imports,
            imports_format,
            _symbols_format,
        ) = struct.unpack_from("<7I", self.data, dataoff)
        if imports:
            raise UnsupportedFormat(
                f"chained fixups at {dataoff:#x} carry {imports} imports "
                f"(format {imports_format:#x}); this tool only rebases pointers that already "
                "name an address"
            )
        table = dataoff + starts_offset
        if table + 4 > end:
            raise MachOError(f"chained starts table at {table:#x} is outside the fixup blob")
        count = struct.unpack_from("<I", self.data, table)[0]
        if table + 4 + 4 * count > end:
            raise MachOError(
                f"chained starts table at {table:#x} lists {count} segments past its blob"
            )
        for index in range(count):
            relative = struct.unpack_from("<I", self.data, table + 4 + 4 * index)[0]
            if not relative:
                continue
            yield from self._read_chain(table + relative, end)

    def _read_chain(self, offset: int, end: int) -> Iterator[Fixup]:
        if offset + 22 > end:
            raise MachOError(f"chained starts entry at {offset:#x} is truncated")
        page_size, pointer_format, segment_offset = struct.unpack_from(
            "<HHQ", self.data, offset + 4
        )
        page_count = struct.unpack_from("<H", self.data, offset + 20)[0]
        if offset + 22 + 2 * page_count > end:
            raise MachOError(f"chained page list at {offset:#x} is truncated")
        if pointer_format not in (PTR_ARM64E_KERNEL, PTR_64_KERNEL_CACHE):
            raise UnsupportedFormat(
                f"chained pointer format {pointer_format} at {offset:#x} is neither "
                f"{PTR_ARM64E_KERNEL} (PTR_ARM64E_KERNEL) nor {PTR_64_KERNEL_CACHE} "
                "(DYLD_CHAINED_PTR_64_KERNEL_CACHE)"
            )
        base = self.base_address
        for page in range(page_count):
            start = struct.unpack_from("<H", self.data, offset + 22 + 2 * page)[0]
            if start == 0xFFFF:
                continue
            if start & 0x8000:
                raise UnsupportedFormat(
                    f"chained page {page} at {offset:#x} uses a multi-start list, which this tool "
                    "does not read"
                )
            site = base + segment_offset + page * page_size + start
            for _step in range(MAX_CHAIN_STEPS):
                value = struct.unpack_from("<Q", self.read(site, 8))[0]
                authenticated = bool(value >> 63)
                fixup, step = self._decode(site, value, pointer_format, authenticated, base)
                yield fixup
                if step == 0:
                    break
                site += 4 * step
            else:
                raise MachOError(f"chained pointer run at {site:#x} does not terminate")

    def _decode(
        self, site: int, value: int, pointer_format: int, authenticated: bool, base: int
    ) -> tuple[Fixup, int]:
        """One chained pointer word -> (fixup, how many words the chain steps to the next)."""
        if pointer_format == PTR_64_KERNEL_CACHE:
            # DYLD_CHAINED_PTR_64_KERNEL_CACHE: target 30 bits, cacheLevel 2 bits, next 12 bits.
            level = (value >> 30) & 3
            step = (value >> 51) & 0xFFF
            if level:
                return Fixup(
                    site=site,
                    target=None,
                    pointer_format=pointer_format,
                    authenticated=authenticated,
                    cache_level=level,
                ), step
            target = base + (value & 0x3FFFFFFF)
        else:
            # PTR_ARM64E_KERNEL: bind 1 bit at 62, next 11 bits at 51, target below.
            if (value >> 62) & 1:
                raise UnsupportedFormat(
                    f"chained pointer at {site:#x} is a bind (import) rather than a rebase; this "
                    "tool cannot resolve it without the target image"
                )
            offset = (
                value & 0xFFFFFFFF
                if authenticated
                else ((value & 0x7FFFFFFFFFF) | (((value >> 43) & 0xFF) << 56))
            )
            target = base + offset
            step = (value >> 51) & 0x7FF
        fixup = Fixup(
            site=site,
            target=target & MASK_64,
            pointer_format=pointer_format,
            authenticated=authenticated,
        )
        return fixup, step


class SymbolTable:
    """Address -> names and name -> address over one image's ``LC_SYMTAB``.

    A name defined both locally and externally resolves to the external definition, as the linker
    does; a name defined twice at the same level is ambiguous and refused.
    """

    def __init__(self, image: MachO) -> None:
        self.image = image
        symbols = image.symbols()
        self.symbols = symbols
        by_address: dict[int, list[Symbol]] = {}
        by_name: dict[str, list[Symbol]] = {}
        by_section: dict[int, list[Symbol]] = {}
        for symbol in symbols:
            by_address.setdefault(symbol.value, []).append(symbol)
            by_name.setdefault(symbol.name, []).append(symbol)
            by_section.setdefault(symbol.section, []).append(symbol)
        self._by_address = by_address
        self._by_name = by_name
        self._by_section = {
            key: sorted(value, key=lambda item: item.value) for key, value in by_section.items()
        }

    def __len__(self) -> int:
        return len(self.symbols)

    def names_at(self, address: int) -> tuple[str, ...]:
        """Names of the symbols that start exactly at ``address``, external names first."""
        found = self._by_address.get(address, ())
        ordered = sorted(found, key=lambda symbol: (not symbol.external, symbol.name))
        return tuple(dict.fromkeys(symbol.name for symbol in ordered))

    def address_of(self, name: str) -> int:
        """The unique address that defines ``name`` in this image."""
        found = self._by_name.get(name)
        if not found:
            raise SymbolError(f"symbol {name} is not defined by this image")
        external = {symbol.value for symbol in found if symbol.external}
        chosen = external or {symbol.value for symbol in found}
        if len(chosen) != 1:
            raise SymbolError(
                f"symbol {name} is defined at {len(chosen)} addresses: "
                + ", ".join(f"{address:#x}" for address in sorted(chosen))
            )
        return next(iter(chosen))

    def defines(self, name: str) -> bool:
        """True when this image's table defines ``name`` at all, at one address or several."""
        return bool(self._by_name.get(name))

    def enclosing(self, address: int) -> Symbol | None:
        """The symbol whose extent covers ``address`` without starting there, if any.

        A Mach-O symbol carries no size, so a symbol extends to the next symbol of its section, or
        to the end of that section.  An address that falls inside such an extent is a pointer into
        the middle of a symbol: the tool cannot name it and refuses instead of guessing.
        """
        extent = self.extent(address)
        return None if extent is None else extent[0]

    def extent(self, address: int) -> tuple[Symbol, int] | None:
        """The symbol whose extent covers ``address`` and that extent's size, or ``None``.

        The size is what the address has room for inside the symbol: the distance to the next
        symbol of the same section, or to the end of the section, whichever comes first.  A
        pointer to ``symbol.value + delta`` with ``0 < delta < size`` lands strictly inside it.
        """
        for ordinal, section in enumerate(self.image.sections, start=1):
            if not section.address <= address < section.end:
                continue
            starts = self._by_section.get(ordinal, ())
            values = [symbol.value for symbol in starts]
            index = bisect_right(values, address) - 1
            if index < 0:
                return None
            symbol = starts[index]
            following = values[index + 1] if index + 1 < len(values) else section.end
            return symbol, min(following, section.end) - symbol.value
        return None


def _text(raw: bytes) -> str:
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


def _cstring(table: bytes, index: int) -> str:
    if index >= len(table):
        raise MachOError(
            f"symbol name index {index:#x} is outside the {len(table):#x}-byte string table"
        )
    end = table.find(b"\0", index)
    if end < 0:
        raise MachOError(f"symbol name at {index:#x} is not terminated")
    return table[index:end].decode("utf-8", "replace")


__all__ = [
    "CPU_TYPE_ARM64",
    "INSTRUCTION_SECTION_FLAGS",
    "LC_DYLD_CHAINED_FIXUPS",
    "LC_FILESET_ENTRY",
    "LC_SEGMENT_64",
    "LC_SEGMENT_SPLIT_INFO",
    "LC_SYMTAB",
    "MASK_64",
    "MH_EXECUTE",
    "MH_FILESET",
    "MH_KEXT_BUNDLE",
    "MH_MAGIC_64",
    "PTR_64_KERNEL_CACHE",
    "PTR_ARM64E_KERNEL",
    "S_ATTR_PURE_INSTRUCTIONS",
    "S_ATTR_SOME_INSTRUCTIONS",
    "FilesetEntry",
    "Fixup",
    "MachO",
    "Section",
    "Segment",
    "Symbol",
    "SymbolTable",
    "align_down",
    "align_up",
    "sign_extend",
]
