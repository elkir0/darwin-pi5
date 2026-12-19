"""Core of the arm64e -> arm64 static rewriter.

Instruction classes and encodings (all verified against clang's assembler on
an arm64e target, 2026-12-09; cross-checked against ``otool -tv`` counts on the
macOS 13.5 reference binaries):

- ``retab``/``retaa`` (0xD65F0FFF / 0xD65F0BFF) -> ``ret`` (0xD65F03C0);
  ``eretab``/``eretaa`` -> ``eret`` (kernel-side only).
- ``braa``/``brab``/``braaz``/``brabz`` -> ``br Xn``.
- ``blraa``/``blrab``/``blraaz``/``blrabz`` -> ``blr Xn``.
- ``pacga`` -> ``mov Xd, xzr`` (the constant 0, Apple's own fallback in
  ``ptrauth.h`` when ptrauth is off).
- ``pac*``/``aut*``/``xpac*`` register forms -> ``nop``, which reproduces the
  architectural "key disabled" state of QEMU's ``pauth_helper.c``.
- ``ldraa``/``ldrab`` -> ``ldur`` when the signed scaled offset fits in the
  LDUR simm9 range ([-256, 255]); otherwise there is no one-for-one equivalent
  and the word is left alone for the EL0 trap fallback (counted as
  ``ldraa_no_equiv``).  Both forms load eight bytes; ``ldrab`` is not a byte
  load.  The one field that separates them is bit 23 (the key: 0 = A,
  1 = B); bit 22 is the sign of the offset (0 = positive, 1 = negative) and
  bit 21 is 1 in both.  A family mask therefore has to clear both bits:
  ``0xFF200400`` against ``0xF8200400`` (verified against the four encodings
  the host assembler emits, see ``tests/test_pacstrip.py``).
- ``msr``/``mrs`` of DIT/SSBS/TCO -> ``nop`` / ``mov Xt, xzr``.
- HINT-space PAC (``pacibsp`` and friends) execute as NOP on the A76 and are
  left alone, counted separately.

Encodings beyond ARMv8.2 that the A76 may lack (FJCVTZS, LDAPUR/STLUR, FCMA's
FCMLA/FCADD, the SHA-3 and SHA-512 instructions) are counted by class and left
alone: each is architectural only when the core's ID register says so, and the
kernel publishes that answer to userland in the commpage
(``osfmk/arm/commpage/commpage.c``, ``kHasFeatJSCVT``, ``kHasFeatLRCPC``,
``kHasFeatFCMA``, ``kHasFeatSHA3``, ``kHasFeatSHA512``), so well-behaved code
does not reach one; anything that does reaches the EL0 trap fallback of patch
0084, which counts it by class.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field
from enum import Enum
from pathlib import Path

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
CPU_TYPE_ARM64 = 0x0100000C
LC_SEGMENT_64 = 0x19
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

NOP = 0xD503201F
RET = 0xD65F03C0
ERET = 0xD69F03E0

_BRAA_MASKS = {0xD71F0800, 0xD71F0C00, 0xD61F0800, 0xD61F0C00}
_BLRAA_MASKS = {0xD73F0800, 0xD73F0C00, 0xD63F0800, 0xD63F0C00}
_BRAA_MASK = 0xFFFFFC00
_PACGA_MASK = 0xFFE0FC00
_PACGA_VALUE = 0x9AC03000
_PAC_REG_MASK = 0xFFFFC000
_PAC_REG_VALUE = 0xDAC10000
_XPAC_MASK = 0xFFFFF800
_XPAC_VALUE = 0xDAC14000
# Bit 11 is W: 0 is the offset form (LDRAA Xt, [Xn, #simm]), 1 the pre-indexed one with writeback
# (LDRAA Xt, [Xn, #simm]!); bit 10 is 1 in both.  The first version of this tool matched W=0 alone.
_LDRAA_MASK = 0xFF200400
_LDRAA_VALUE = 0xF8200400
_LDRAA_KEY_BIT = 1 << 23
_HINT_MASK = 0xFFFFF01F
_HINT_VALUE = 0xD503201F
_MSR_PSTATE_MASK = 0xFFFFFFE0
_MSR_PSTATE_VALUES = {0xD51B42A0, 0xD51B42C0, 0xD51B42E0}
_MSR_IMM_MASK = 0xFFFFF0FF
_MSR_IMM_VALUES = {0xD503405F, 0xD503409F}
_MRS_PSTATE_VALUES = {0xD53B42A0, 0xD53B42C0, 0xD53B42E0}
_FJCVTZS_MASK = 0xFFFFFC00
_FJCVTZS_VALUE = 0x1E7E0000
# LDAPUR/STLUR and their byte, half-word and signed forms: bits [29:24] are
# 011001, bit 22 picks a load (1) from a store (0), bit 21 is 0 and bits [11:10]
# are 00.  The size is in bits [31:30], so the top byte is 0x19, 0x59, 0x99 or
# 0xD9.  Verified against the host assembler: ldapur x0,[x1] = 0xD9400020,
# ldapur w2,[x3,#4] = 0x99404062, ldapurh w4,[x5,#2] = 0x594020A4,
# ldapurb w6,[x7,#-1] = 0x195FF0E6, ldapursh w8,[x9] = 0x59C00128,
# ldapursb x10,[x11] = 0x1980016A, stlur x0,[x1] = 0xD9000020.
_LDAPUR_MASK = 0x3F600C00
_LDAPUR_VALUE = 0x19400000
_STLUR_VALUE = 0x19000000
# FCMLA/FCADD: bits [31:21] and bit 14 are 0110111010-1.  fcmla v0.4s, v1.4s,
# v2.4s, #0 is 0x6E82C420, fcadd v0.4s, v1.4s, v2.4s, #90 is 0x6E82E420, and
# the two neighbours of the same space are not: sqrdmlah is 0x6E828420 and
# sqrdmlsh 0x6E828C20 (bit 14 clear), fmla 0x4E22CC20 (a different space).
_FCMLA_MASK = 0xFFE04000
_FCMLA_VALUE = 0x6E804000
# The ARMv8.2 crypto space: SHA-3 (eor3 0xCE020C20, rax1 0xCE628C20), SHA-512
# (sha512h 0xCE628020, sha512su0 0xCEC08020), SM3 and SM4.  Counted by top
# byte; the report splits the count no further than the class it belongs to.
_CRYPTO_MASK = 0xFF000000
_CRYPTO_VALUE = 0xCE000000


class Category(Enum):
    RET = "ret"
    ERET = "eret"
    BR = "br"
    BLR = "blr"
    PACGA = "pacga"
    PAC_REG = "pac_reg"
    LDRAA = "ldraa"
    LDRAA_NO_EQUIV = "ldraa_no_equiv"
    PSTATE = "pstate"
    HINT_PAC = "hint_pac"
    V83_FJCVTZS = "v83_fjcvtzs"
    V83_LDAPUR = "v83_ldapur"
    V83_STLUR = "v83_stlur"
    V83_FCMLA = "v83_fcmla"
    V83_CRYPTO = "v83_crypto"
    OTHER = "other"


def _sign_extend(value: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (value & (sign - 1)) - (value & sign)


def _ldraa_offset(word: int) -> int:
    """The byte offset of an LDRAA/LDRAB word: sign_extend(S:imm9, 10) * 8 (ARM ARM, C6.2)."""
    raw = (((word >> 22) & 1) << 9) | ((word >> 12) & 0x1FF)
    return _sign_extend(raw, 10) * 8


def classify_word(word: int) -> Category:
    """Classify one 32-bit instruction word."""
    if word in (0xD65F0BFF, 0xD65F0FFF):
        return Category.RET
    if word in (0xD69F0BFF, 0xD69F0FFF):
        return Category.ERET
    if (word & _BRAA_MASK) in _BRAA_MASKS:
        return Category.BR
    if (word & _BRAA_MASK) in _BLRAA_MASKS:
        return Category.BLR
    if (word & _PACGA_MASK) == _PACGA_VALUE:
        return Category.PACGA
    if (word & _PAC_REG_MASK) == _PAC_REG_VALUE:
        return Category.PAC_REG
    if (word & _XPAC_MASK) == _XPAC_VALUE:
        return Category.PAC_REG
    if (word & _LDRAA_MASK) == _LDRAA_VALUE:
        # LDRAA/LDRAB: bit 23 is the key; the offset is the 10-bit signed S:imm9 (bit 22 is S, the
        # sign), scaled by 8.  Reading imm9 alone, as the first version of this tool did, loses
        # the sign and the scale.
        if -256 <= _ldraa_offset(word) <= 255:  # fits the LDUR simm9 range, in bytes
            return Category.LDRAA
        return Category.LDRAA_NO_EQUIV
    if (word & _MSR_PSTATE_MASK) in _MSR_PSTATE_VALUES:
        return Category.PSTATE
    if (word & _MSR_IMM_MASK) in _MSR_IMM_VALUES:
        return Category.PSTATE
    if (word & _MSR_PSTATE_MASK) in _MRS_PSTATE_VALUES:
        return Category.PSTATE
    if (word & _HINT_MASK) == _HINT_VALUE:
        # HINT space: executes as NOP on the A76; PAC hints live here.
        hint_op = (word >> 5) & 0x7F
        if 0x11 <= hint_op <= 0x1F:  # paciasp=0x19 .. autibsp=0x1f
            return Category.HINT_PAC
        return Category.OTHER
    if (word & _FJCVTZS_MASK) == _FJCVTZS_VALUE:
        return Category.V83_FJCVTZS
    if (word & _LDAPUR_MASK) == _LDAPUR_VALUE:
        return Category.V83_LDAPUR
    if (word & _LDAPUR_MASK) == _STLUR_VALUE:
        return Category.V83_STLUR
    if (word & _FCMLA_MASK) == _FCMLA_VALUE:
        return Category.V83_FCMLA
    if (word & _CRYPTO_MASK) == _CRYPTO_VALUE:
        return Category.V83_CRYPTO
    return Category.OTHER


def rewrite_word(word: int) -> tuple[int, Category]:
    """Return the replacement word and its category (OTHER means unchanged)."""
    category = classify_word(word)
    if category is Category.RET:
        return RET, category
    if category is Category.ERET:
        return ERET, category
    if category is Category.BR:
        rn = (word >> 5) & 0x1F
        return 0xD61F0000 | (rn << 5), category
    if category is Category.BLR:
        rn = (word >> 5) & 0x1F
        return 0xD63F0000 | (rn << 5), category
    if category is Category.PACGA:
        rd = word & 0x1F
        return 0xAA1F03E0 | rd, category  # mov Xd, xzr: the constant 0
    if category is Category.PAC_REG:
        return NOP, category
    if category is Category.LDRAA:
        offset = _ldraa_offset(word)  # bytes: LDUR's simm9 is unscaled, LDRAA's is a multiple of 8
        rn = (word >> 5) & 0x1F
        rt = word & 0x1F
        # W=0: ldur Xt, [Xn, #off]; W=1: ldr Xt, [Xn, #off]! (pre-index, bits 11-10 = 11).
        writeback = 0xC00 if word & 0x800 else 0
        return 0xF8400000 | writeback | ((offset & 0x1FF) << 12) | (rn << 5) | rt, category
    if category is Category.PSTATE:
        if word & 0x00200000:  # MRS (0xD53...) reads the pstate: result 0
            rd = word & 0x1F
            return 0xAA1F03E0 | rd, category  # mov Xt, xzr
        return NOP, category
    return word, category


class MachOError(ValueError):
    """Raised when the input is not a well-formed Mach-O we can rewrite."""


@dataclass(frozen=True)
class Section:
    """One section of a Mach-O segment, with its file range."""

    segname: str
    sectname: str
    flags: int
    size: int
    offset: int

    @property
    def is_instructions(self) -> bool:
        return bool(self.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))


@dataclass
class RewriteResult:
    """Counts of a rewrite pass over one slice."""

    arch: str
    instructions: int = 0
    counts: dict[Category, int] = field(default_factory=dict)
    sections: list[str] = field(default_factory=list)

    @property
    def pac_total(self) -> int:
        """PAC instructions the A76 does not have (HINT-space excluded)."""
        return sum(
            self.counts.get(c, 0)
            for c in (
                Category.RET,
                Category.ERET,
                Category.BR,
                Category.BLR,
                Category.PACGA,
                Category.PAC_REG,
                Category.LDRAA,
                Category.LDRAA_NO_EQUIV,
                Category.PSTATE,
            )
        )

    def as_dict(self) -> dict[str, int]:
        out = {"instructions": self.instructions, "pac_total": self.pac_total}
        out.update({c.value: n for c, n in sorted(self.counts.items(), key=lambda kv: kv[0].value)})
        return out


def _parse_sections(data: bytes, slice_offset: int, slice_size: int) -> list[Section]:
    if slice_size < 32:
        raise MachOError("slice too small for a mach_header_64")
    magic, _cputype, _subtype, _filetype, ncmds, _sizeofcmds, _flags, _reserved = (
        struct.unpack_from("<8I", data, slice_offset)
    )
    if magic != MH_MAGIC_64:
        raise MachOError(f"slice magic {magic:#x} is not MH_MAGIC_64")
    sections: list[Section] = []
    off = slice_offset + 32
    end = slice_offset + 32 + _sizeofcmds
    if end > slice_offset + slice_size:
        raise MachOError("load commands exceed the slice")
    for _ in range(ncmds):
        if off + 8 > end:
            raise MachOError("truncated load command")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise MachOError("malformed load command size")
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].rstrip(b"\0").decode("latin-1")
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            so = off + 72
            for _ in range(nsects):
                if so + 80 > off + cmdsize:
                    raise MachOError("truncated section table")
                sectname = data[so : so + 16].rstrip(b"\0").decode("latin-1")
                _addr, size = struct.unpack_from("<QQ", data, so + 32)
                offset = struct.unpack_from("<I", data, so + 48)[0]
                flags = struct.unpack_from("<I", data, so + 64)[0]
                sections.append(Section(segname, sectname, flags, size, offset))
                so += 80
        off += cmdsize
    return sections


def _fat_slices(data: bytes) -> list[tuple[str, int, int]]:
    """Return (arch_label, offset, size) of each slice of a fat file."""
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic not in (FAT_MAGIC, FAT_MAGIC_64):
        raise MachOError(f"not a fat file: magic {magic:#x}")
    nfat = struct.unpack_from(">I", data, 4)[0]
    slices = []
    is64 = magic == FAT_MAGIC_64
    entry = 32 if is64 else 20
    for i in range(nfat):
        base = 8 + i * entry
        cputype, cpusubtype, offset, size = struct.unpack_from(">4I", data, base)
        if is64:
            offset, size = struct.unpack_from(">2Q", data, base + 8)
        label = f"cputype={cputype:#x},subtype={cpusubtype:#x}"
        if cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFF000000) != 0:
            label = "arm64e"
        elif cputype == CPU_TYPE_ARM64:
            label = "arm64"
        slices.append((label, offset, size))
    return slices


def mark_slice_arm64(data: bytearray, arch: str = "arm64e") -> None:
    """Relabel the ``arch`` slice as plain arm64 (CPU_SUBTYPE_ARM64_ALL).

    A rewritten slice still carries the arm64e subtype; with
    ``ptrauth_disabled=1`` dyld demands arm64 slices, so the label has to
    follow the rewrite.  The fat arch entry and the slice's own header are
    both changed, four bytes each.
    """
    magic_le = struct.unpack_from("<I", data, 0)[0]
    if magic_le == MH_MAGIC_64:
        _m, cputype, cpusubtype = struct.unpack_from("<3I", data, 0)
        if cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFF000000) != 0:
            struct.pack_into("<I", data, 8, 0x80000000)  # CPU_SUBTYPE_LIB64 | ARM64_ALL
        return
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic not in (FAT_MAGIC, FAT_MAGIC_64):
        raise MachOError(f"not a fat file: magic {magic:#x}")
    nfat = struct.unpack_from(">I", data, 4)[0]
    is64 = magic == FAT_MAGIC_64
    entry = 32 if is64 else 20
    for i in range(nfat):
        base = 8 + i * entry
        cputype, cpusubtype = struct.unpack_from(">2I", data, base)
        if cputype != CPU_TYPE_ARM64 or (cpusubtype & 0xFF000000) == 0:
            continue
        if arch == "arm64e":
            struct.pack_into(">I", data, base + 4, 0x80000000)
            if is64:
                offset, size = struct.unpack_from(">2Q", data, base + 8)
            else:
                offset, size = struct.unpack_from(">2I", data, base + 8)
            _m, _ct, sub = struct.unpack_from("<3I", data, offset)
            struct.pack_into("<I", data, offset + 8, 0x80000000)


def rewrite_macho(
    data: bytearray,
    arch: str = "arm64e",
    rewrite: bool = True,
    mark_arm64: bool = False,
) -> list[RewriteResult]:
    """Rewrite (or, with ``rewrite=False``, only audit) the ``arch`` slice.

    ``data`` is modified in place when ``rewrite`` is true; the file size never
    changes.  Returns one ``RewriteResult`` per matching slice.  With
    ``mark_arm64`` the slice is relabelled plain arm64 after the rewrite.
    """
    if len(data) < 8:
        raise MachOError("file too small")
    magic_le = struct.unpack_from("<I", data, 0)[0]
    results: list[RewriteResult] = []
    if magic_le == MH_MAGIC_64:
        _magic, cputype, cpusubtype = struct.unpack_from("<3I", data, 0)
        if cputype != CPU_TYPE_ARM64:
            raise MachOError(f"not an arm64 Mach-O: cputype {cputype:#x}")
        label = "arm64e" if (cpusubtype & 0xFF000000) != 0 else "arm64"
        slices = [(label, 0, len(data))]
    else:
        slices = _fat_slices(bytes(data))
    for label, offset, size in slices:
        if label != arch:
            continue
        sections = _parse_sections(bytes(data), offset, size)
        result = RewriteResult(arch=label)
        for section in sections:
            if not section.is_instructions:
                continue
            if section.offset % 4 != 0 or section.size % 4 != 0:
                raise MachOError(
                    f"section {section.segname},{section.sectname} is not word-aligned"
                )
            result.sections.append(f"{section.segname},{section.sectname}")
            start = offset + section.offset
            end = start + section.size
            if end > len(data):
                raise MachOError(f"section {section.sectname} exceeds the file")
            for i in range(start, end, 4):
                word = struct.unpack_from("<I", data, i)[0]
                result.instructions += 1
                category = classify_word(word)
                result.counts[category] = result.counts.get(category, 0) + 1
                if rewrite and category is not Category.OTHER:
                    if category is Category.LDRAA_NO_EQUIV:
                        continue  # left for the EL0 trap fallback
                    new_word, _ = rewrite_word(word)
                    if new_word != word:
                        struct.pack_into("<I", data, i, new_word)
        results.append(result)
    if not results:
        raise MachOError(f"no {arch} slice found")
    if rewrite and mark_arm64:
        mark_slice_arm64(data, arch=arch)
    if rewrite:
        audit = rewrite_macho(bytearray(data), arch=arch, rewrite=False)
        for res in audit:
            remaining = sum(
                res.counts.get(c, 0)
                for c in (
                    Category.RET,
                    Category.ERET,
                    Category.BR,
                    Category.BLR,
                    Category.PACGA,
                    Category.PAC_REG,
                    Category.LDRAA,
                    Category.PSTATE,
                )
            )
            if remaining != 0:
                raise MachOError(f"audit failed: {remaining} PAC encodings remain after rewrite")
    return results


def rewrite_file(
    source: Path,
    destination: Path | None = None,
    arch: str = "arm64e",
    mark_arm64: bool = False,
) -> list[RewriteResult]:
    """Rewrite ``source`` into ``destination`` (or in place) and return the counts."""
    data = bytearray(source.read_bytes())
    size_before = len(data)
    results = rewrite_macho(data, arch=arch, rewrite=True, mark_arm64=mark_arm64)
    if len(data) != size_before:
        raise MachOError("rewrite changed the file size")
    out = destination if destination is not None else source
    out.write_bytes(bytes(data))
    return results
