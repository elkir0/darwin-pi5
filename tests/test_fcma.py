"""The kernel's FCMLA, FCADD, FMLAL and FMLSL (osfmk/arm64/dtv_fcma.h) against this Mac's own.

macOS 27's libBLAS runs FCMLA and FCADD (FEAT_FCMA) with no feature check, programs made for
Apple's cores run FMLAL and FMLSL (FEAT_FHM), and the Pi 5's Cortex-A76 has neither. The kernel
emulates them at EL0 with the boot argument dtvisa=1 (osfmk/arm64/sleh.c): integer code arranges
the operands and one FADD or FMLA of the core does the arithmetic in the program's own FPCR.

Three questions. The decoder: the 131,072 words of the groups that hold the instructions, each
printed as the decoder sees it, against llvm-objdump, so that a form accepted, refused, or read
with a wrong field is a failure. The arithmetic: every form, 134 of them, in 64 settings of FPCR
(the four rounding modes, FZ, FZ16, DN, AHP) on random inputs full of NaNs, infinities, denormals
and zeros, result and FPSR against the machine's own instruction; every half through the widening
of FMLAL. The caller: its FPCR and FPSR come back. The same under the sanitizers, on fewer inputs.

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
HEADER = XNU / "osfmk" / "arm64" / "dtv_fcma.h"
HOST = ROOT / "tests" / "fcma_host.c"
GROUPS = (0x0E, 0x2E, 0x4E, 0x6E, 0x0F, 0x2F, 0x4F, 0x6F)
MNEMONICS = {"fcmla", "fcadd", "fmlal", "fmlal2", "fmlsl", "fmlsl2"}
FORMS = 134

FORM = re.compile(r"^form (\S+ .+) failed (\d+)$")
HALVES = re.compile(r"^halves (\d+) failed (\d+)$")
TOTAL = re.compile(r"^total (\d+) forms (\d+) cases (\d+) failed$")
DUMPED = re.compile(r"^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+(.*)$")


def _clang() -> str:
    cc = shutil.which("clang")
    if cc is None or platform.system() != "Darwin" or platform.machine() != "arm64":
        pytest.skip("needs clang and a Mac with FEAT_FCMA and FEAT_FHM")
    if not HEADER.exists():
        pytest.skip(f"{HEADER} is not there: a kernel tree without the FCMA emulation")
    for feature in ("FEAT_FCMA", "FEAT_FHM"):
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
    binary = tmp_path / ("fcma-san" if sanitized else "fcma")
    cmd = [cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-mcpu=apple-m1"]
    if sanitized:
        cmd += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    cmd += [f"-I{HEADER.parent}", str(HOST), "-o", str(binary)]
    built = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert built.returncode == 0, built.stderr
    return binary


def _disassemble(tmp_path: Path, cc: str, words: list[int]) -> list[str]:
    """What llvm-objdump calls each word, in the notation of the host program."""
    source, obj = tmp_path / "words.s", tmp_path / "words.o"
    source.write_text(".text\n" + "".join(f".long {w:#010x}\n" for w in words))
    subprocess.run([cc, "-arch", "arm64", "-c", str(source), "-o", str(obj)], check=True)
    dump = subprocess.run(
        [
            "xcrun",
            "llvm-objdump",
            "-d",
            "--no-print-imm-hex",
            "-mllvm",
            "--aarch64-neon-syntax=generic",
            "--mattr=+fullfp16,+fp16fml,+complxnum",
            str(obj),
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    out = []
    for line in dump.stdout.splitlines():
        match = DUMPED.match(line)
        if match:
            out.append(" ".join(match.group(2).split()))
    assert len(out) == len(words)
    return out


def test_decoder_is_the_disassemblers(tmp_path: Path) -> None:
    cc = _clang()
    binary = _build(tmp_path, cc)
    rng = random.Random(27)
    words = [
        group << 24 | bits << 10 | rng.getrandbits(10)
        for group in GROUPS
        for bits in range(1 << 14)
    ]
    path = tmp_path / "words.bin"
    path.write_bytes(struct.pack(f"<{len(words)}I", *words))
    ran = subprocess.run(
        [str(binary), "decode", str(path)], capture_output=True, text=True, check=True
    )
    ours = ran.stdout.splitlines()
    assert len(ours) == len(words)
    accepted = 0
    for word, mine, theirs in zip(words, ours, _disassemble(tmp_path, cc, words), strict=True):
        want = theirs if theirs.split(" ")[0] in MNEMONICS else "-"
        assert mine == want, f"{word:#010x}"
        accepted += want != "-"
    # 30 vector forms of FCMLA and FCADD with 32 Rm, 32 by element, 8 and 64 of FMLAL (16 Rm)
    assert accepted == (30 + 32 + 8) * 32 + 64 * 16


def _run(binary: Path, cases: int) -> tuple[int, int]:
    ran = subprocess.run(
        [str(binary), "run", str(cases)], capture_output=True, text=True, check=False, timeout=600
    )
    assert ran.returncode == 0, ran.stdout[-4000:] + ran.stderr
    assert ran.stderr == "", ran.stderr
    forms: set[str] = set()
    halves = total = None
    for line in ran.stdout.splitlines():
        if match := FORM.match(line):
            forms.add(match.group(1))
            assert match.group(2) == "0", line
        elif match := HALVES.match(line):
            halves = (int(match.group(1)), int(match.group(2)))
        elif match := TOTAL.match(line):
            total = tuple(int(x) for x in match.groups())
        else:
            assert line == "state failed 0", line
    assert halves == (4 * 65536, 0)
    assert len(forms) == FORMS
    assert total is not None and total[0] == FORMS and total[2] == 0
    print(ran.stdout.splitlines()[-1])
    return total[0], total[1]


def test_arithmetic_is_the_hardwares(tmp_path: Path) -> None:
    _, cases = _run(_build(tmp_path, _clang()), 2000)
    assert cases >= 17_000_000


def test_under_sanitizers(tmp_path: Path) -> None:
    _run(_build(tmp_path, _clang(), sanitized=True), 50)
