"""Tests for ``tools.pacstrip`` with synthetic fixtures only.

Every instruction word below was produced by the host clang's assembler on an
arm64e target (2026-12-09); no Apple binary enters this test.
"""

from __future__ import annotations

import struct

import pytest

from tools.pacstrip import Category, MachOError, classify_word, rewrite_macho, rewrite_word
from tools.pacstrip.__main__ import main as cli_main

# Encodings verified with clang -target arm64e-apple-macos (llvm-objdump -d).
RETAA = 0xD65F0BFF
RETAB = 0xD65F0FFF
BREA = 0xD71F0800  # braa x0, x0
BREA_X5 = 0xD71F08A0  # braa x5, x5
BREB_Z = 0xD61F0CFF  # brabz x7
BLRAA = 0xD73F0821  # blraa x1, x1
BLRAB_Z = 0xD63F0D3F  # blrabz x9
PACGA = 0x9AC630A4  # pacga x4, x5, x6
PACDA = 0xDAC109AC  # pacda x12, x13
AUTDA = 0xDAC1196A  # autda x10, x11
XPACD = 0xDAC147E3  # xpacd x3
LDRAA_OK = 0xF8200420  # ldraa x0, [x1]        -> ldur x0, [x1]
LDRAA_FAR = 0xF823F420  # ldraa x0, [x1, #504]  -> no one-for-one equivalent
LDRAB_NEG = 0xF8FE0462  # ldrab x2, [x3, #-256] -> ldur x2, [x3, #-256]
# The four encodings of the ARM ARM's LDRAA/LDRAB, produced by the host clang
# (-target arm64e-apple-darwin, otool -s __TEXT __text, 2026-12-10).  Bit 23 is
# the key, bit 22 the sign of the offset; both forms load eight bytes.
LDRAA_POS = 0xF8200420  # ldraa x0, [x1]
LDRAA_NEG = 0xF87FF420  # ldraa x0, [x1, #-8]
LDRAB_POS = 0xF8A01420  # ldrab x0, [x1, #8]
LDRAB_NEG8 = 0xF8FFF420  # ldrab x0, [x1, #-8]
LDRAA_MAX = 0xF82FF420  # ldraa x0, [x1, #2040]  (imm9 = 255, no LDUR)
LDRAA_MIN = 0xF8700420  # ldraa x0, [x1, #-2048] (imm9 = -256, no LDUR)
MSR_DIT = 0xD51B42A2  # msr DIT, x2
MRS_DIT = 0xD53B42A3  # mrs x3, DIT
PACIBSP = 0xD50323DF  # hint: NOP on the A76, left alone
FJCVTZS = 0x1E7E0020  # fjcvtzs w0, d1: counted, not rewritten
ADD = 0x8B010020  # add x0, x1, x2: untouched
RET = 0xD65F03C0


def make_thin_macho(text_words: list[int]) -> bytearray:
    """Build a minimal synthetic thin arm64e Mach-O with one __TEXT,__text section."""
    text = b"".join(struct.pack("<I", w) for w in text_words)
    header_size = 32
    seg_cmd_size = 72 + 80  # one section
    text_offset = header_size + seg_cmd_size
    seg = struct.pack(
        "<16sQQQQIIII",  # segname vmaddr vmsize fileoff filesize maxprot initprot nsects flags
        b"__TEXT\0",
        0x100000000,
        len(text),
        text_offset,
        len(text),
        5,
        5,
        1,  # nsects
        0,  # flags
    )
    sect = struct.pack(
        "<16s16sQQIIIIIIII",  # sectname segname addr size offset align reloff nreloc flags r1 r2 r3
        b"__text\0",
        b"__TEXT\0",
        0x100000000,
        len(text),
        text_offset,
        2,
        0,
        0,
        0x80000400,  # S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS
        0,
        0,
        0,
    )
    segment_cmd = struct.pack("<II", 0x19, seg_cmd_size) + seg + sect
    header = struct.pack(
        "<8I",
        0xFEEDFACF,  # MH_MAGIC_64
        0x0100000C,  # CPU_TYPE_ARM64
        0x80000002,  # CPU_SUBTYPE_ARM64E (ptrauth bit)
        6,  # MH_DYLINKER
        1,
        seg_cmd_size,
        0,
        0,
    )
    return bytearray(header + segment_cmd + text)


def make_fat_macho(slice_bytes: bytes, cpusubtype: int = 0x80000002) -> bytearray:
    """Wrap a thin slice in a synthetic big-endian fat header."""
    offset = 8 + 20
    fat = struct.pack(">2I", 0xCAFEBABE, 1)
    fat += struct.pack(">5I", 0x0100000C, cpusubtype, offset, len(slice_bytes), 0)
    fat += b"\0" * (offset - len(fat))
    return bytearray(fat + slice_bytes)


class TestClassify:
    @pytest.mark.parametrize(
        "word,expected",
        [
            (RETAA, Category.RET),
            (RETAB, Category.RET),
            (BREA, Category.BR),
            (BREA_X5, Category.BR),
            (BREB_Z, Category.BR),
            (BLRAA, Category.BLR),
            (BLRAB_Z, Category.BLR),
            (PACGA, Category.PACGA),
            (PACDA, Category.PAC_REG),
            (AUTDA, Category.PAC_REG),
            (XPACD, Category.PAC_REG),
            (LDRAA_OK, Category.LDRAA),
            (LDRAA_FAR, Category.LDRAA_NO_EQUIV),
            (LDRAB_NEG, Category.LDRAA),
            (MSR_DIT, Category.PSTATE),
            (MRS_DIT, Category.PSTATE),
            (PACIBSP, Category.HINT_PAC),
            (FJCVTZS, Category.V83_FJCVTZS),
            (ADD, Category.OTHER),
            (RET, Category.OTHER),
        ],
    )
    def test_classify(self, word: int, expected: Category) -> None:
        assert classify_word(word) is expected


class TestRewriteWord:
    def test_retab_becomes_ret(self) -> None:
        assert rewrite_word(RETAB) == (RET, Category.RET)
        assert rewrite_word(RETAA) == (RET, Category.RET)

    def test_braa_becomes_br_xn(self) -> None:
        assert rewrite_word(BREA) == (0xD61F0000, Category.BR)
        assert rewrite_word(BREA_X5) == (0xD61F00A0, Category.BR)

    def test_blraa_becomes_blr_xn(self) -> None:
        assert rewrite_word(BLRAA) == (0xD63F0020, Category.BLR)

    def test_pacga_becomes_zero(self) -> None:
        # mov x4, xzr: Apple's own fallback value (constant 0)
        assert rewrite_word(PACGA) == (0xAA1F03E4, Category.PACGA)

    def test_pac_reg_becomes_nop(self) -> None:
        assert rewrite_word(PACDA) == (0xD503201F, Category.PAC_REG)
        assert rewrite_word(XPACD) == (0xD503201F, Category.PAC_REG)

    def test_ldraa_in_range_becomes_ldur(self) -> None:
        assert rewrite_word(LDRAA_OK) == (0xF8400020, Category.LDRAA)  # ldur x0, [x1]
        assert rewrite_word(LDRAB_NEG) == (0xF8500062, Category.LDRAA)  # ldur x2, [x3, #-256]

    def test_ldraa_out_of_range_is_left_for_the_trap(self) -> None:
        word, category = rewrite_word(LDRAA_FAR)
        assert word == LDRAA_FAR
        assert category is Category.LDRAA_NO_EQUIV

    @pytest.mark.parametrize(
        ("word", "expected"),
        [
            (LDRAA_POS, 0xF8400020),  # ldur x0, [x1]
            (LDRAA_NEG, 0xF85F8020),  # ldur x0, [x1, #-8]
            (LDRAB_POS, 0xF8408020),  # ldur x0, [x1, #8]: ldrab is a 64-bit load
            (LDRAB_NEG8, 0xF85F8020),  # ldur x0, [x1, #-8]
            # The word that exposed the first version of this tool, found in a rewritten
            # tzinit: ldraa x8, [x8, #-0x18] (the vtable's offset-to-top) was made
            # ldur x8, [x8, #-3], the scaled immediate copied as bytes.
            (0xF87FD508, 0xF85E8108),  # ldur x8, [x8, #-24]
            (0xF821F420, 0xF84F8020),  # ldraa x0, [x1, #248] -> ldur x0, [x1, #248]
            # The pre-indexed forms (W = bit 11), which the first mask did not match: one of
            # them, ldraa x9, [x8, #32]! in the C++ runtime, was the SIGILL of tzinit.
            (0xF8200D09, 0xF8400D09),  # ldraa x9, [x8, #0]!  -> ldr x9, [x8, #0]!
            (0xF8FFEC41, 0xF85F0C41),  # ldrab x1, [x2, #-16]! -> ldr x1, [x2, #-16]!
            (0xF821FC83, 0xF84F8C83),  # ldraa x3, [x4, #248]! -> ldr x3, [x4, #248]!
            (0xF8FE0CC5, 0xF8500CC5),  # ldrab x5, [x6, #-256]! -> ldr x5, [x6, #-256]!
            (0xF8204D09, 0xF8420D09),  # ldraa x9, [x8, #32]! -> ldr x9, [x8, #32]!
        ],
    )
    def test_every_ldraa_ldrab_form_in_range_becomes_ldur(self, word: int, expected: int) -> None:
        assert classify_word(word) is Category.LDRAA
        assert rewrite_word(word) == (expected, Category.LDRAA)

    @pytest.mark.parametrize("word", [LDRAA_MAX, LDRAA_MIN, 0xF87DF420])  # last: #-264
    def test_ldraa_beyond_the_ldur_range_keeps_the_family(self, word: int) -> None:
        assert classify_word(word) is Category.LDRAA_NO_EQUIV

    def test_the_ldraa_family_mask_ignores_the_key_and_the_sign(self) -> None:
        # 0xFF200400: bits 31-24, bit 21 and bit 10; bit 23 (key), bit 22 (sign) and bit 11 (W)
        # have to be clear in the mask or a quarter of the forms each are lost.
        from tools.pacstrip.rewrite import _LDRAA_MASK, _LDRAA_VALUE

        for word in (LDRAA_POS, LDRAA_NEG, LDRAB_POS, LDRAB_NEG8, 0xF8200D09, 0xF8204D09):
            assert word & _LDRAA_MASK == _LDRAA_VALUE
        # An LDUR (bit 10 clear, bit 21 clear) and a pre-indexed LDR (bit 21 clear) are not.
        assert 0xF8400D09 & _LDRAA_MASK != _LDRAA_VALUE
        assert 0xF8400020 & _LDRAA_MASK != _LDRAA_VALUE

    def test_msr_becomes_nop_mrs_becomes_zero(self) -> None:
        assert rewrite_word(MSR_DIT) == (0xD503201F, Category.PSTATE)
        assert rewrite_word(MRS_DIT) == (0xAA1F03E3, Category.PSTATE)

    def test_hint_and_v83_are_unchanged(self) -> None:
        assert rewrite_word(PACIBSP) == (PACIBSP, Category.HINT_PAC)
        assert rewrite_word(FJCVTZS) == (FJCVTZS, Category.V83_FJCVTZS)
        assert rewrite_word(ADD) == (ADD, Category.OTHER)


class TestMachO:
    def test_thin_rewrite_counts_and_audit(self) -> None:
        words = [RETAA, BREA, BLRAA, PACGA, PACDA, LDRAA_OK, LDRAA_FAR, PACIBSP, ADD]
        data = make_thin_macho(words)
        results = rewrite_macho(data, arch="arm64e", rewrite=True)
        assert len(results) == 1
        result = results[0]
        assert result.instructions == len(words)
        assert result.counts[Category.RET] == 1
        assert result.counts[Category.BR] == 1
        assert result.counts[Category.BLR] == 1
        assert result.counts[Category.PACGA] == 1
        assert result.counts[Category.PAC_REG] == 1
        assert result.counts[Category.LDRAA] == 1
        assert result.counts[Category.LDRAA_NO_EQUIV] == 1
        assert result.counts[Category.HINT_PAC] == 1
        assert result.pac_total == 7
        # The audit pass inside rewrite_macho already asserted zero PAC left;
        # check the words directly too.
        body = bytes(data[32 + 72 + 80 :])
        got = [struct.unpack_from("<I", body, i)[0] for i in range(0, len(body), 4)]
        assert got[0] == RET
        assert got[1] == 0xD61F0000
        assert got[2] == 0xD63F0020
        assert got[3] == 0xAA1F03E4
        assert got[4] == 0xD503201F
        assert got[5] == 0xF8400020  # ldur x0, [x1]
        assert got[6] == LDRAA_FAR  # trap fallback keeps it
        assert got[7] == PACIBSP
        assert got[8] == ADD

    def test_fat_rewrites_only_the_arm64e_slice(self) -> None:
        words = [RETAB, ADD]
        thin = make_thin_macho(words)
        fat = make_fat_macho(bytes(thin))
        results = rewrite_macho(fat, arch="arm64e", rewrite=True)
        assert len(results) == 1
        assert results[0].counts[Category.RET] == 1
        slice_off = 8 + 20
        body_off = slice_off + 32 + 72 + 80
        assert struct.unpack_from("<I", fat, body_off)[0] == RET
        assert struct.unpack_from("<I", fat, body_off + 4)[0] == ADD
        assert len(fat) == len(make_fat_macho(bytes(make_thin_macho(words))))

    def test_size_and_header_preserved(self) -> None:
        data = make_thin_macho([RETAA, ADD])
        before = len(data)
        rewrite_macho(data, arch="arm64e", rewrite=True)
        assert len(data) == before
        assert struct.unpack_from("<I", data, 0)[0] == 0xFEEDFACF

    def test_mark_arm64_relabels_fat_slice(self) -> None:
        fat = make_fat_macho(bytes(make_thin_macho([RETAB])))
        rewrite_macho(fat, arch="arm64e", rewrite=True, mark_arm64=True)
        cputype, cpusubtype = struct.unpack_from(">2I", fat, 8)
        assert cputype == 0x0100000C and cpusubtype == 0x80000000  # LIB64|ALL
        slice_off = 8 + 20
        assert struct.unpack_from("<I", fat, slice_off + 8)[0] == 0x80000000

    def test_missing_slice_raises(self) -> None:
        data = make_thin_macho([ADD])
        with pytest.raises(MachOError):
            rewrite_macho(data, arch="arm64", rewrite=True)

    def test_truncated_file_raises(self) -> None:
        with pytest.raises(MachOError):
            rewrite_macho(bytearray(b"\xcf\xfa\xed\xfe\x00"), arch="arm64e")


class TestCli:
    def test_cli_roundtrip(self, tmp_path, capsys) -> None:
        src = tmp_path / "prog"
        src.write_bytes(bytes(make_fat_macho(bytes(make_thin_macho([RETAB, BREA, ADD])))))
        dst = tmp_path / "prog.out"
        assert cli_main([str(src), "-o", str(dst), "--json"]) == 0
        out = capsys.readouterr().out
        assert '"ret": 1' in out and '"br": 1' in out
        assert dst.read_bytes() != src.read_bytes()
        assert len(dst.read_bytes()) == len(src.read_bytes())
        # --check on the rewritten file passes
        assert cli_main([str(dst), "--check"]) == 0
        # --check on the original fails
        assert cli_main([str(src), "--check"]) == 1
