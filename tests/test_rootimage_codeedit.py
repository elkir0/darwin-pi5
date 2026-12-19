"""``tools.rootimage.codeedit``: code edits of ours in a Mach-O, written only where every word is as
the edit file says.

No Apple byte: the Mach-O files are built here, a header, one ``__TEXT`` segment with a ``__text``
section that holds the words and a ``__cstring`` section that holds none.  The edit file is read as
it is written, or refused; the words are written in the slice exec loads (the arm64e one of a
universal file, by its CPU subtype and not by its place), compared before any is written, and an
offset outside the code is refused.
"""

from __future__ import annotations

import re
import struct
from pathlib import Path

import pytest

from tools.pacstrip.rewrite import (
    FAT_MAGIC,
    LC_SEGMENT_64,
    MH_MAGIC_64,
    S_ATTR_PURE_INSTRUCTIONS,
    S_ATTR_SOME_INSTRUCTIONS,
)
from tools.rootimage.codeedit import (
    CodeEditError,
    WordEdit,
    apply_edits,
    arm64e_slice,
    parse_edits,
)

GUEST = "/System/Library/OpenDirectory/Modules/PlistFile.bundle/Contents/MacOS/PlistFile"
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C
ARM64E = 0x80000002  # the subtype the kernel asks for (masked: CPU_SUBTYPE_ARM64E)
ARM64E_OTHER = 0x8000000C  # another arm64e subtype of a universal file: exec does not load it
TEXT_ADDR = 0x1000  # the __text section, from the base of the image
WORDS = (0xD50323FF, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, 0x17FFE60C, 0xAA1303E0)
EDITED = (0xD50323FF, 0xB4000060, 0x17FFE60E, 0xD4388E20, 0xD65F03C0, 0xAA1303E0)


def thin(words: tuple[int, ...], cputype: int = CPU_TYPE_ARM64, cpusubtype: int = ARM64E) -> bytes:
    """A thin 64-bit Mach-O holding ``words`` in __text (at TEXT_ADDR) and a string in __cstring."""
    nsects = 2
    sizeofcmds = 72 + 80 * nsects
    header = struct.pack("<8I", MH_MAGIC_64, cputype, cpusubtype, 6, 1, sizeofcmds, 0, 0)
    segment = struct.pack(
        "<II16sQQQQiiII",
        LC_SEGMENT_64,
        72 + 80 * nsects,
        b"__TEXT",
        0,
        0x3000,
        0,
        0x3000,
        7,
        5,
        nsects,
        0,
    )
    text = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text",
        b"__TEXT",
        TEXT_ADDR,
        4 * len(words),
        TEXT_ADDR,
        2,
        0,
        0,
        S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        0,
        0,
        0,
    )
    cstring = struct.pack(
        "<16s16sQQIIIIIIII", b"__cstring", b"__TEXT", 0x2000, 0x10, 0x2000, 0, 0, 0, 0, 0, 0, 0
    )
    code = struct.pack(f"<{len(words)}I", *words)
    return (
        header
        + segment
        + text
        + cstring
        + bytes(TEXT_ADDR - 32 - sizeofcmds)
        + code
        + bytes(0x2000 + 0x10 - TEXT_ADDR - len(code))
    )


def fat(*slices: tuple[int, int, bytes]) -> bytes:
    """A universal file of ``slices`` (cputype, cpusubtype, a thin file), in the order given."""
    offset = 8 + 20 * len(slices)
    entries, body = b"", bytearray()
    for cputype, cpusubtype, member in slices:
        entries += struct.pack(">IIIIi", cputype, cpusubtype, offset, len(member), 0)
        body += member
        offset += len(member)
    return struct.pack(">II", FAT_MAGIC, len(slices)) + entries + bytes(body)


def edits_file(tmp_path: Path, *lines: str) -> Path:
    path = tmp_path / "lab.edits"
    path.write_text("\n".join(lines) + "\n")
    return path


EDITS = (
    f"{GUEST}  0x1004  0xca1e07d0  0xb4000060",
    f"{GUEST}  0x1010  0x17ffe60c  0xd65f03c0",
    f"{GUEST}  0x1008  0xb6f00050  0x17ffe60e",
)


def test_the_edits_of_a_file_are_read_by_guest_path_and_by_offset(tmp_path: Path) -> None:
    edits = parse_edits(
        edits_file(
            tmp_path,
            "# a lab workaround, not a fix",
            "",
            *EDITS,
        )
    )
    assert list(edits) == [GUEST]
    assert [(hex(e.offset), hex(e.expected), hex(e.new)) for e in edits[GUEST]] == [
        ("0x1004", "0xca1e07d0", "0xb4000060"),
        ("0x1008", "0xb6f00050", "0x17ffe60e"),
        ("0x1010", "0x17ffe60c", "0xd65f03c0"),
    ]
    assert all(isinstance(e, WordEdit) and e.guest == GUEST for e in edits[GUEST])


@pytest.mark.parametrize(
    ("line", "said"),
    [
        ("/a/b 0x4 0x1", "3 field(s)"),
        ("/a/b 0x4 0x1 0x2 0x3", "5 field(s)"),
        ("/a/b four 0x1 0x2", "not a hexadecimal number"),
        ("/a/b 0x1_0000_0000 0x1 0x2", "more than a word"),
        ("a/b 0x4 0x1 0x2", "not a guest path"),
        ("/a/b 0x6 0x1 0x2", "not an instruction"),
        ("/a/b 0x4 0x1 0x1", "replaced by itself"),
    ],
)
def test_a_line_that_is_not_an_edit_is_refused(tmp_path: Path, line: str, said: str) -> None:
    with pytest.raises(CodeEditError, match=re.escape(said)):
        parse_edits(edits_file(tmp_path, line))


def test_the_same_word_is_not_edited_twice(tmp_path: Path) -> None:
    with pytest.raises(CodeEditError, match="twice"):
        parse_edits(edits_file(tmp_path, "/a/b 0x4 0x1 0x2", "/a/b 0x4 0x2 0x3"))


def test_the_words_are_written_in_the_arm64e_slice_of_a_universal_file(tmp_path: Path) -> None:
    other = thin(WORDS, cpusubtype=ARM64E_OTHER)
    path = tmp_path / "Module"
    x86 = thin(WORDS, cputype=CPU_TYPE_X86_64)
    path.write_bytes(
        fat(
            (CPU_TYPE_X86_64, 3, x86),
            (CPU_TYPE_ARM64, ARM64E_OTHER, other),
            (CPU_TYPE_ARM64, ARM64E, thin(WORDS)),
        )
    )
    path.chmod(0o755)
    edits = parse_edits(edits_file(tmp_path, *EDITS))

    assert apply_edits(GUEST, path, edits[GUEST]) == 3

    assert path.read_bytes() == fat(
        (CPU_TYPE_X86_64, 3, x86),
        (CPU_TYPE_ARM64, ARM64E_OTHER, other),
        (CPU_TYPE_ARM64, ARM64E, thin(EDITED)),
    )
    assert path.stat().st_mode & 0o777 == 0o755


def test_the_slice_is_chosen_by_its_subtype_wherever_it_lies(tmp_path: Path) -> None:
    first, second = thin(WORDS), thin(WORDS)
    path = tmp_path / "Module"
    path.write_bytes(fat((CPU_TYPE_ARM64, ARM64E, first), (CPU_TYPE_ARM64, ARM64E_OTHER, second)))
    path.chmod(0o755)

    apply_edits(GUEST, path, parse_edits(edits_file(tmp_path, *EDITS))[GUEST])

    assert path.read_bytes() == fat(
        (CPU_TYPE_ARM64, ARM64E, thin(EDITED)), (CPU_TYPE_ARM64, ARM64E_OTHER, second)
    )


def test_a_thin_arm64e_file_is_edited_and_a_file_without_words_is_left(tmp_path: Path) -> None:
    path = tmp_path / "Module"
    path.write_bytes(thin(WORDS))
    path.chmod(0o755)

    assert apply_edits(GUEST, path, ()) == 0
    assert apply_edits(GUEST, path, parse_edits(edits_file(tmp_path, *EDITS))[GUEST]) == 3
    assert path.read_bytes() == thin(EDITED)


def test_a_file_whose_words_differ_is_left_as_it_is(tmp_path: Path) -> None:
    # one word of three is not what the edit file says: none is written
    path = tmp_path / "Module"
    path.write_bytes(thin((WORDS[0], WORDS[1], WORDS[2], WORDS[3], 0x14000000, WORDS[5])))
    path.chmod(0o755)
    before = path.read_bytes()

    with pytest.raises(CodeEditError, match=r"0x1010 is 0x14000000, not 0x17ffe60c") as refused:
        apply_edits(GUEST, path, parse_edits(edits_file(tmp_path, *EDITS))[GUEST])

    assert "0x1004" not in str(refused.value)  # the two words that are right are not named
    assert path.read_bytes() == before


@pytest.mark.parametrize(
    ("line", "said"),
    [
        (f"{GUEST}  0x2000  0x0  0x1", "not in a section that holds instructions"),
        (f"{GUEST}  0x3000  0x0  0x1", "not in a section that holds instructions"),
    ],
)
def test_an_offset_outside_the_code_is_refused(tmp_path: Path, line: str, said: str) -> None:
    path = tmp_path / "Module"
    path.write_bytes(thin(WORDS))
    path.chmod(0o755)

    with pytest.raises(CodeEditError, match=re.escape(said)):
        apply_edits(GUEST, path, parse_edits(edits_file(tmp_path, line))[GUEST])


def test_a_file_with_no_arm64e_slice_is_not_edited(tmp_path: Path) -> None:
    path = tmp_path / "Module"
    path.write_bytes(
        fat(
            (CPU_TYPE_X86_64, 3, thin(WORDS, cputype=CPU_TYPE_X86_64)),
            (CPU_TYPE_ARM64, ARM64E_OTHER, thin(WORDS, cpusubtype=ARM64E_OTHER)),
        )
    )
    path.chmod(0o755)

    assert arm64e_slice(path.read_bytes()) is None
    with pytest.raises(CodeEditError, match="no arm64e slice to edit"):
        apply_edits(GUEST, path, parse_edits(edits_file(tmp_path, *EDITS))[GUEST])
