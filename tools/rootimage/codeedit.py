"""Code edits of ours in a Mach-O of Apple's: a few instruction words, each checked before it is
written.

Nothing of Apple's is in the repository. An edit file is a text file of ours; a line names a
guest path, an instruction of the arm64e slice by its offset from the image's base, the word Apple
ships there and the word that replaces it, separated by blanks::

    /path/of/a/module  0x30a84  0xca1e07d0  0xb4000060

Blank lines and ``#`` lines are ignored. ``scripts/mkroot-macos.sh --code-edits FILE`` hands such a
file to ``tools.rootimage.overlay``, which writes the edits of a file after the pointer-
authentication rewrite and before the ad hoc signature, so that the signature covers the edited
code. Every word of a file is read and compared before the first is written: a file of another
build is left as it is and the image is not kept. The slice is the one the kernel's exec loads,
never another arm64 slice of a universal file: ``bsd/kern/mach_fat.c`` keeps the slices whose
masked CPU subtype equals the kernel's, ``CPU_SUBTYPE_ARM64E`` (``osfmk/arm64/cpu.c``), and an
arm64e slice of another subtype fails that match. An offset must lie in a section that holds
instructions.
"""

from __future__ import annotations

import struct
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

from tools.pacstrip.rewrite import (
    CPU_TYPE_ARM64,
    FAT_MAGIC,
    FAT_MAGIC_64,
    LC_SEGMENT_64,
    MH_MAGIC_64,
    S_ATTR_PURE_INSTRUCTIONS,
    S_ATTR_SOME_INSTRUCTIONS,
)

CPU_SUBTYPE_ARM64E = 0x02
CPU_SUBTYPE_SUBTYPE = 0x00FFFFFF  # what is left of a CPU subtype without its capability bits
FIELDS = 4  # a line of an edit file: a guest path, an offset, the word shipped and the word written
_WORD = struct.Struct("<I")


class CodeEditError(ValueError):
    """An edit file is not read as this module reads one, or a file is not as its edits say: in
    a file, nothing is written."""


@dataclass(frozen=True)
class WordEdit:
    """One instruction word: at ``offset`` from the base of the image at ``guest``, ``expected``
    becomes ``new``."""

    guest: str
    offset: int
    expected: int
    new: int


@dataclass(frozen=True)
class _Code:
    """A section that holds instructions: its address and its file offset in the slice."""

    addr: int
    size: int
    offset: int


def _number(text: str, path: Path, number: int) -> int:
    """A hexadecimal number of a line of ``path`` (``0x`` or none), in the range of a word."""
    try:
        value = int(text, 16)
    except ValueError:
        raise CodeEditError(f"{path}:{number}: {text!r} is not a hexadecimal number") from None
    if not 0 <= value <= 0xFFFFFFFF:
        raise CodeEditError(f"{path}:{number}: {text!r} is more than a word")
    return value


def parse_edits(path: Path) -> dict[str, tuple[WordEdit, ...]]:
    """The edits of the file ``path``, by guest path, each path's by offset."""
    edits: dict[str, dict[int, WordEdit]] = {}
    for number, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        if len(fields) != FIELDS:
            raise CodeEditError(
                f"{path}:{number}: {len(fields)} field(s), a guest path, an offset and two "
                "words expected"
            )
        guest, offset = fields[0], _number(fields[1], path, number)
        expected, new = (_number(field, path, number) for field in fields[2:])
        if not guest.startswith("/"):
            raise CodeEditError(f"{path}:{number}: {guest!r} is not a guest path")
        if offset % 4:
            raise CodeEditError(f"{path}:{number}: {offset:#x} is not an instruction")
        if expected == new:
            raise CodeEditError(f"{path}:{number}: {expected:#010x} replaced by itself")
        if offset in edits.get(guest, {}):
            raise CodeEditError(f"{path}:{number}: {guest} at {offset:#x} twice")
        edits.setdefault(guest, {})[offset] = WordEdit(guest, offset, expected, new)
    return {guest: tuple(words[o] for o in sorted(words)) for guest, words in edits.items()}


def arm64e_slice(data: bytes) -> tuple[int, int] | None:
    """(offset, size) in ``data`` of the slice exec loads: of a universal file the first whose
    masked CPU subtype is ``CPU_SUBTYPE_ARM64E``, of a thin arm64e file the whole; None when
    there is none."""
    if len(data) < 8:
        return None
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic in (FAT_MAGIC, FAT_MAGIC_64):
        wide = magic == FAT_MAGIC_64
        count = struct.unpack_from(">I", data, 4)[0]
        for index in range(count):
            base = 8 + index * (32 if wide else 20)
            if base + 20 > len(data):
                break
            cputype, cpusubtype, offset, size = struct.unpack_from(">IIII", data, base)
            if wide:
                offset, size = struct.unpack_from(">QQ", data, base + 8)
            if cputype == CPU_TYPE_ARM64 and cpusubtype & CPU_SUBTYPE_SUBTYPE == CPU_SUBTYPE_ARM64E:
                return offset, size
        return None
    if struct.unpack_from("<I", data, 0)[0] == MH_MAGIC_64 and len(data) >= 12:
        cputype, cpusubtype = struct.unpack_from("<II", data, 4)
        if cputype == CPU_TYPE_ARM64 and cpusubtype & CPU_SUBTYPE_SUBTYPE == CPU_SUBTYPE_ARM64E:
            return 0, len(data)
    return None


def _code_sections(data: bytes, start: int, size: int, guest: str) -> tuple[int, list[_Code]]:
    """(the base address of the image, its sections that hold instructions) of the thin Mach-O in
    ``data[start:start + size]``: the base is the address of its ``__TEXT``, of its first segment
    else."""
    if size < 32:
        raise CodeEditError(f"{guest}: the arm64e slice is shorter than a header")
    magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", data, start)
    if magic != MH_MAGIC_64:
        raise CodeEditError(f"{guest}: the slice is not a 64-bit Mach-O")
    base: int | None = None
    sections: list[_Code] = []
    off, end = start + 32, start + 32 + sizeofcmds
    if end > start + size:
        raise CodeEditError(f"{guest}: the load commands exceed the slice")
    for _ in range(ncmds):
        if off + 8 > end:
            raise CodeEditError(f"{guest}: a truncated load command")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise CodeEditError(f"{guest}: a malformed load command")
        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise CodeEditError(f"{guest}: a malformed segment command")
            name = data[off + 8 : off + 24].rstrip(b"\0")
            vmaddr = struct.unpack_from("<Q", data, off + 24)[0]
            if base is None or name == b"__TEXT":
                base = vmaddr
            for index in range(struct.unpack_from("<I", data, off + 64)[0]):
                at = off + 72 + 80 * index
                addr, length = struct.unpack_from("<QQ", data, at + 32)
                offset = struct.unpack_from("<I", data, at + 48)[0]
                flags = struct.unpack_from("<I", data, at + 64)[0]
                if flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS):
                    sections.append(_Code(addr, length, offset))
        off += cmdsize
    assert base is not None
    return base, sections


def _file_offset(sections: Sequence[_Code], base: int, offset: int) -> int | None:
    """The offset in the slice of the word at ``offset`` from the image's base, None outside
    its code."""
    for code in sections:
        if code.addr - base <= offset and offset + 4 <= code.addr - base + code.size:
            return code.offset + offset - (code.addr - base)
    return None


def apply_edits(guest: str, path: Path, edits: Sequence[WordEdit]) -> int:
    """Write the edits of one file in place: the number of words written (0 when ``edits`` is
    empty).

    Every word is read and compared before the first is written; one that is not what its edit
    says, or an offset outside the code, is a :class:`CodeEditError`, and the file is left as it
    was.
    """
    if not edits:
        return 0
    data = path.read_bytes()
    where = arm64e_slice(data)
    if where is None:
        raise CodeEditError(f"{guest}: no arm64e slice to edit")
    start, size = where
    if start + size > len(data):
        raise CodeEditError(f"{guest}: the arm64e slice exceeds the file")
    base, sections = _code_sections(data, start, size, guest)
    places: list[tuple[int, WordEdit]] = []
    for edit in edits:
        found = _file_offset(sections, base, edit.offset)
        if found is None:
            raise CodeEditError(
                f"{guest}: {edit.offset:#x} is not in a section that holds instructions"
            )
        places.append((start + found, edit))
    wrong = [
        f"{edit.offset:#x} is {word:#010x}, not {edit.expected:#010x}"
        for at, edit in places
        if (word := _WORD.unpack_from(data, at)[0]) != edit.expected
    ]
    if wrong:
        raise CodeEditError(
            f"{guest}: not the file its edits were written for: " + "; ".join(wrong)
        )
    with open(path, "r+b") as handle:
        for at, edit in places:
            handle.seek(at)
            handle.write(_WORD.pack(edit.new))
    return len(places)
