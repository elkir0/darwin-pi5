"""The kernel's FEAT_LSE2 (osfmk/arm64/dtv_lse2.h, dtv_lse2_ops.h) against this Mac's own.

Every Apple core does LDAR, STLR, LDAPR and the atomics of LSE at any address inside 16 aligned
bytes; the Pi 5's Cortex-A76 takes an alignment fault, and a native program dies of SIGBUS. With
the boot argument dtvisa=2 the kernel (osfmk/arm64/sleh.c) does the access as one access to the 8
or 16 aligned bytes around it: a read for a load, a compare-and-swap for the rest.

The decoder: 196,608 words, every value of bits 31-10 in the groups that hold the instructions,
against llvm-objdump, and a list of instructions written out and assembled, those that must be
left alone among them. The result: 197 forms at every offset inside and across 16 bytes, memory and
registers against the machine's own instruction, a refusal where the machine raises SIGBUS. The
atomicity: eight threads on fields of one 16-byte block, beside and on top of one another, half of
them with the machine's instructions, and nothing lost or torn; the 16-byte read also with an LDAXP
made of two loads, as this machine never tears one. A load of a page that may only be read.

XNU_TREE names another kernel tree than third_party/xnu, as for scripts/build-xnu.sh.
"""

from __future__ import annotations

import os
import platform
import random
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU = Path(os.environ.get("XNU_TREE", ROOT / "third_party" / "xnu"))
HEADER = XNU / "osfmk" / "arm64" / "dtv_lse2.h"
SOURCES = (ROOT / "tests" / "lse2_host.c", ROOT / "tests" / "lse2_ops_host.S")
GROUPS = (0x08, 0x48, 0x88, 0xC8, 0x38, 0x78, 0xB8, 0xF8, 0x19, 0x59, 0x99, 0xD9)
FORMS = 197

ATOMIC = re.compile(r"(ld|st)(add|clr|eor|set|smax|smin|umax|umin)(?:al|a|l)?(b|h)?")
SWAP = re.compile(r"(swp|cas)(?:al|a|l)?(b|h)?")
PAIR = re.compile(r"casp(?:al|a|l)?")
ORDERED = re.compile(r"(ldar|ldlar|ldapr|ldapur|stlr|stllr|stlur)(b|h)?")
EXTENDED = re.compile(r"ldapurs(b|h|w)")
BYTES = {"b": 1, "h": 2, "w": 4}
OPERANDS = re.compile(r"(\w+) ([^\[]+)\[(\w+)(?:, #(-?\d+))?\]")
DUMPED = re.compile(r"^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+(.*)$")


def _clang() -> str:
    cc = shutil.which("clang")
    if cc is None or platform.system() != "Darwin" or platform.machine() != "arm64":
        pytest.skip("needs clang and a Mac with FEAT_LSE2")
    if not HEADER.exists():
        pytest.skip(f"{HEADER} is not there: a kernel tree without the LSE2 emulation")
    for feature in ("FEAT_LSE2", "FEAT_LRCPC2"):
        has = subprocess.run(
            ["sysctl", "-n", f"hw.optional.arm.{feature}"],
            capture_output=True,
            text=True,
            check=False,
        )
        if has.stdout.strip() != "1":
            pytest.skip(f"this Mac says it has no {feature}")
    return cc


def _build(tmp_path: Path, cc: str, sanitized: bool = False) -> Path:
    binary = tmp_path / ("lse2-san" if sanitized else "lse2")
    cmd = [cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-mcpu=apple-m1"]
    if sanitized:
        cmd += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    cmd += [f"-I{HEADER.parent}", *map(str, SOURCES), "-o", str(binary)]
    built = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert built.returncode == 0, built.stderr
    return binary


def _assemble(tmp_path: Path, cc: str, lines: list[str]) -> Path:
    source, obj = tmp_path / "words.s", tmp_path / "words.o"
    source.write_text(".text\n" + "\n".join(lines) + "\n")
    cmd = [cc, "-arch", "arm64", "-march=armv8.7-a", "-c", str(source), "-o", str(obj)]
    built = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert built.returncode == 0, built.stderr
    return obj


def _disassemble(obj: Path) -> list[tuple[int, str]]:
    dump = subprocess.run(
        [
            "xcrun",
            "llvm-objdump",
            "-d",
            "--no-print-imm-hex",
            "--mattr=+lse,+rcpc,+rcpc-immo,+lor",
            str(obj),
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    matches = (DUMPED.match(line) for line in dump.stdout.splitlines())
    return [(int(m.group(1), 16), " ".join(m.group(2).split())) for m in matches if m]


def _decode(tmp_path: Path, binary: Path, words: list[int]) -> list[str]:
    path = tmp_path / "words.bin"
    path.write_bytes(struct.pack(f"<{len(words)}I", *words))
    ran = subprocess.run(
        [str(binary), "decode", str(path)], capture_output=True, text=True, check=True
    )
    out = ran.stdout.splitlines()
    assert len(out) == len(words)
    return out


def _number(register: str) -> int:
    return 31 if register in ("wzr", "xzr", "sp") else int(register[1:])


def _expected(word: int, text: str) -> str:
    """An instruction as llvm-objdump writes it, in the notation of the host program."""
    parsed = OPERANDS.fullmatch(text.partition(" ;")[0])
    if parsed is None:
        return "-"
    name, registers, base, offset = parsed.groups()
    regs = registers.removesuffix(", ").split(", ")
    tail = f"rn{_number(base)} {int(offset or 0):+d}"

    def width(suffix: str | None) -> int:
        return BYTES[suffix] if suffix else 4 if regs[0].startswith("w") else 8

    if match := ATOMIC.fullmatch(name):
        rs = _number(regs[0])
        rt = _number(regs[1]) if match.group(1) == "ld" else 31
        return f"ld{match.group(2)} {width(match.group(3))} rs{rs} rt{rt} {tail}"
    if match := SWAP.fullmatch(name):
        rs, rt = map(_number, regs)
        return f"{match.group(1)} {width(match.group(2))} rs{rs} rt{rt} {tail}"
    if PAIR.fullmatch(name):
        if regs[0].startswith("x"):
            return "-"  # 16 bytes: no unaligned form
        return f"casp 8 rs{_number(regs[0])} rt{_number(regs[2])} {tail}"
    if match := ORDERED.fullmatch(name):
        # The unused Rs and Rt2 "should be one"; llvm-objdump lets other values pass, no assembler
        # writes them and the kernel leaves them alone.
        ones = {"ldapur": 0, "stlur": 0, "ldapr": 0x001F0000}.get(match.group(1), 0x001F7C00)
        if word & ones != ones:
            return "-"
        kind = "store" if name.startswith("st") else "load"
        unscaled = " u" if match.group(1) in ("ldapur", "stlur") else ""
        return f"{kind} {width(match.group(2))}{unscaled} rs31 rt{_number(regs[0])} {tail}"
    if match := EXTENDED.fullmatch(name):
        extend = "sw" if regs[0].startswith("w") else "sx"
        return f"load {BYTES[match.group(1)]} {extend} u rs31 rt{_number(regs[0])} {tail}"
    return "-"


def test_decoder_is_the_disassemblers(tmp_path: Path) -> None:
    cc = _clang()
    binary = _build(tmp_path, cc)
    rng = random.Random(27)
    words = [
        group << 24 | bits << 10 | rng.getrandbits(10)
        for group in GROUPS
        for bits in range(1 << 14)
    ]
    dumped = _disassemble(_assemble(tmp_path, cc, [f".long {w:#010x}" for w in words]))
    assert [w for w, _ in dumped] == words
    accepted = 0
    for mine, (word, text) in zip(_decode(tmp_path, binary, words), dumped, strict=True):
        assert mine == _expected(word, text), f"{word:#010x} {text}"
        accepted += mine != "-"
    # 144 atomics and swaps and 16 CAS with 32 Rs; LDAR, LDLAR, LDAPR, STLR, STLLR; 13 with imm9
    assert accepted >= (144 + 16) * 32 + 20 + 13 * 512


def test_decoder_on_assembled_instructions(tmp_path: Path) -> None:
    """Written by hand: what is taken, and what must be left to the ordinary SIGBUS."""
    cc = _clang()
    taken = {
        "ldar x1, [x2]": "load 8 rs31 rt1 rn2 +0",
        "ldarb w3, [sp]": "load 1 rs31 rt3 rn31 +0",
        "ldaprh w4, [x5]": "load 2 rs31 rt4 rn5 +0",
        "ldlar w6, [x7]": "load 4 rs31 rt6 rn7 +0",
        "stlr xzr, [x8]": "store 8 rs31 rt31 rn8 +0",
        "stllrh w9, [x10]": "store 2 rs31 rt9 rn10 +0",
        "stlur w11, [x12, #-256]": "store 4 u rs31 rt11 rn12 -256",
        "stlurb wzr, [x12, #255]": "store 1 u rs31 rt31 rn12 +255",
        "ldapur x13, [x14, #9]": "load 8 u rs31 rt13 rn14 +9",
        "ldapursw x15, [x16, #-1]": "load 4 sx u rs31 rt15 rn16 -1",
        "ldapursb w17, [x18, #1]": "load 1 sw u rs31 rt17 rn18 +1",
        "ldadd w1, w2, [x3]": "ldadd 4 rs1 rt2 rn3 +0",
        "stclrlb w1, [x3]": "ldclr 1 rs1 rt31 rn3 +0",
        "ldeorah w1, w2, [x3]": "ldeor 2 rs1 rt2 rn3 +0",
        "ldsetal x1, x2, [x3]": "ldset 8 rs1 rt2 rn3 +0",
        "ldsmaxb w1, w2, [x3]": "ldsmax 1 rs1 rt2 rn3 +0",
        "ldsminl x1, x2, [x3]": "ldsmin 8 rs1 rt2 rn3 +0",
        "ldumaxa w1, w2, [x3]": "ldumax 4 rs1 rt2 rn3 +0",
        "lduminalh w1, w2, [x3]": "ldumin 2 rs1 rt2 rn3 +0",
        "swpal x30, x29, [x28]": "swp 8 rs30 rt29 rn28 +0",
        "casb w1, w2, [x3]": "cas 1 rs1 rt2 rn3 +0",
        "casal x1, x2, [x3]": "cas 8 rs1 rt2 rn3 +0",
        "caspl w4, w5, w6, w7, [x8]": "casp 8 rs4 rt6 rn8 +0",
    }
    left = [
        "ldxr x1, [x2]",
        "ldaxrh w1, [x2]",
        "stxr w3, x1, [x2]",
        "stlxrb w3, w1, [x2]",
        "ldxp x1, x3, [x2]",
        "ldaxp w1, w3, [x2]",
        "stlxp w4, x1, x3, [x2]",
        "caspal x4, x5, x6, x7, [x8]",
        "ldr x1, [x2]",
        "ldur x1, [x2, #3]",
        "str w1, [x2, #4]",
        "ldtr x1, [x2]",
        "ldp x1, x3, [x2]",
        "ldraa x1, [x2]",
        "prfm pldl1keep, [x2]",
        "ldr q1, [x2]",
        "ld1 {v1.16b}, [x2]",
        "dc zva, x2",
    ]
    reserved = [
        0x08217C62,  # CASP with an odd Rs
        0x08207C63,  # and with an odd Rt
        0x99C00000,  # LDAPURS of a word to 32 bits
        0xD9800000,  # of 8 bytes
        0xD9C00000,
    ]
    words = [w for w, _ in _disassemble(_assemble(tmp_path, cc, [*taken, *left]))]
    assert len(words) == len(taken) + len(left)
    got = _decode(tmp_path, _build(tmp_path, cc), [*words, *reserved])
    assert dict(zip(taken, got, strict=False)) == taken
    assert got[len(taken) :] == ["-"] * (len(left) + len(reserved))


def _run(binary: Path, *args: str) -> list[str]:
    ran = subprocess.run(
        [str(binary), *args], capture_output=True, text=True, check=False, timeout=60
    )
    assert ran.returncode == 0, ran.stdout[-4000:] + ran.stderr
    assert ran.stderr == "", ran.stderr
    lines = ran.stdout.splitlines()
    assert lines[-1].endswith(" 0 failed"), lines[-1]
    print(lines[-1])
    return lines


def test_every_form_at_every_offset(tmp_path: Path) -> None:
    last = _run(_build(tmp_path, _clang()), "run", "2000")[-1]
    match = re.fullmatch(r"total (\d+) forms (\d+) cases (\d+) refused 0 failed", last)
    assert match is not None, last
    assert int(match.group(1)) == FORMS
    assert int(match.group(2)) >= 6_000_000
    assert int(match.group(3)) >= 1_000_000


def test_threads_lose_nothing(tmp_path: Path) -> None:
    lines = _run(_build(tmp_path, _clang()), "threads", "1000000")
    assert [line.split()[1] for line in lines[:-1]] == [
        "count",
        "cas",
        "overlap",
        "tokens",
        "torn",
        "halves",
    ]


def test_loads_do_not_write(tmp_path: Path) -> None:
    assert _run(_build(tmp_path, _clang()), "readonly") == ["total 53 loads 0 failed"]


def test_under_sanitizers(tmp_path: Path) -> None:
    binary = _build(tmp_path, _clang(), sanitized=True)
    _run(binary, "run", "50")
    _run(binary, "readonly")
