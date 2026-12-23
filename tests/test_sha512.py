"""The kernel's SHA-512 (osfmk/arm64/dtv_sha512.h) against the instructions of the Mac it runs on.

macOS 27's userland emits SHA512H, SHA512H2, SHA512SU0 and SHA512SU1 with no feature check and the
Pi 5's Cortex-A76 has no FEAT_SHA512, so the kernel computes the four in integers (the hook in
osfmk/arm64/sleh.c, next to the SHA-3 one, under the same boot argument). Each of the four against
the machine's own instruction: the edge values, out aliased with each input, the decoder over every
rd, rn and rm and over its neighbours, and two million random inputs per instruction; then a whole
SHA-512 of "abc" and of a 200-byte message built out of the four functions, against hashlib. The
same binary again under AddressSanitizer and UndefinedBehaviorSanitizer, on fewer inputs. Skipped
on a host without FEAT_SHA512.
"""

from __future__ import annotations

import hashlib
import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "third_party" / "xnu" / "osfmk" / "arm64" / "dtv_sha512.h"
HOST = ROOT / "tests" / "sha512_host.c"
NAMES = ("sha512h", "sha512h2", "sha512su0", "sha512su1")

RECORD = re.compile(r"^(edge|alias|random) ([a-z0-9]+)(?: combo (\d+))? (\d+) checks (\d+) failed$")
DECODE = re.compile(r"^decode (\d+) checks (\d+) failed$")
TOTAL = re.compile(r"^total (\d+) checks (\d+) failed$")


def _clang() -> str:
    cc = shutil.which("clang")
    if cc is None or platform.machine() != "arm64":
        pytest.skip("needs clang and an arm64 machine that has FEAT_SHA512")
    if not HEADER.exists():
        pytest.skip("third_party/xnu is not there, or without the SHA-512 emulation")
    if platform.system() == "Darwin":
        has = subprocess.run(
            ["sysctl", "-n", "hw.optional.arm.FEAT_SHA512"],
            capture_output=True,
            text=True,
            check=False,
        )
        if has.stdout.strip() != "1":
            pytest.skip("this Mac says it has no FEAT_SHA512")
    return cc


def _run(tmp_path: Path, cc: str, sanitized: bool, quick: bool) -> str:
    binary = tmp_path / ("sha512-san" if sanitized else "sha512")
    cmd = [
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-march=armv8.4-a+sha3",
    ]
    if sanitized:
        cmd += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    cmd += [f"-I{HEADER.parent}", str(HOST), "-o", str(binary)]
    built = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert built.returncode == 0, built.stderr
    argv = [str(binary)] + (["--quick"] if quick else [])
    ran = subprocess.run(argv, capture_output=True, text=True, check=False, timeout=300)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert ran.stderr == "", ran.stderr
    return ran.stdout


def _check_output(out: str, min_random: int) -> None:
    """Every line accounted for, no failure anywhere, the digests those of hashlib."""
    seen: set[tuple[str, str, int | None]] = set()
    random_checks: dict[str, int] = {}
    digests: dict[str, str] = {}
    decode_checks = 0
    total: tuple[int, int] | None = None
    for line in out.strip().splitlines():
        if line.startswith("digest "):
            _, name, hexdigest = line.split()
            digests[name] = hexdigest
            continue
        match = TOTAL.match(line)
        if match:
            total = (int(match.group(1)), int(match.group(2)))
            continue
        match = DECODE.match(line)
        if match:
            decode_checks = int(match.group(1))
            assert int(match.group(2)) == 0, line
            seen.add(("decode", "", None))
            continue
        match = RECORD.match(line)
        assert match is not None, f"unparsed line: {line!r}"
        kind, name = match.group(1), match.group(2)
        combo = int(match.group(3)) if match.group(3) is not None else None
        checks, failed = int(match.group(4)), int(match.group(5))
        assert failed == 0, line
        assert checks > 0, line
        seen.add((kind, name, combo))
        if kind == "random":
            random_checks[name] = random_checks.get(name, 0) + checks
    assert total is not None and total[0] > 0 and total[1] == 0, out
    assert decode_checks >= 100_000, decode_checks
    for name in NAMES:
        for combo in (0, 1, 2):
            assert ("edge", name, combo) in seen, (name, combo)
            assert ("random", name, combo) in seen, (name, combo)
        assert ("alias", name, None) in seen, name
        assert random_checks.get(name, 0) >= min_random, (name, random_checks.get(name))
    assert digests.get("abc") == hashlib.sha512(b"abc").hexdigest()
    msg200 = bytes((i * 37 + 11) & 0xFF for i in range(200))
    assert digests.get("msg200") == hashlib.sha512(msg200).hexdigest()


def test_sha512_is_the_hardwares(tmp_path: Path) -> None:
    out = _run(tmp_path, _clang(), sanitized=False, quick=False)
    _check_output(out, min_random=2_000_000)


def test_sha512_under_sanitizers(tmp_path: Path) -> None:
    out = _run(tmp_path, _clang(), sanitized=True, quick=True)
    _check_output(out, min_random=20_000)
