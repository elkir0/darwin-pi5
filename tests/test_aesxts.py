"""The kernel's own AES-XTS, which encrypts macOS's swap file, against OpenSSL on a Mac.

``libkern/crypto/dtv_aesxts.h`` and ``osfmk/arm64/dtv_aesxts.s`` stand in for corecrypto's kext,
which this kernel does not load. They are compiled as they are, with a stand-in for ``arm64/asm.h``
and ``pexpert/arm64/board_config.h``: the vectors of IEEE 1619, then 3,000 random texts in both
directions, with keys of 128 and 256 bits, at any address, and the bytes around them. The C part
runs again under the sanitizers.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "third_party" / "xnu"
HEADER = XNU / "libkern" / "crypto" / "dtv_aesxts.h"
ASM = XNU / "osfmk" / "arm64" / "dtv_aesxts.s"
HOST = ROOT / "tests" / "aesxts_host.c"

OPENSSL = (Path("/opt/homebrew/opt/openssl"), Path("/usr/local/opt/openssl"))
STUB_ASM = "#define EXT(x) _##x\n#define LEXT(x) _##x:\n"
STUB_BOARD = "#define ARM64_BOARD_CONFIG_BCM2712 1\n"


@pytest.mark.parametrize(
    "flags",
    [["-O2"], ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]],
    ids=["plain", "sanitized"],
)
def test_aesxts_is_openssls(tmp_path: Path, flags: list[str]) -> None:
    cc = shutil.which("clang")
    if cc is None or platform.machine() != "arm64" or platform.system() != "Darwin":
        pytest.skip("needs clang on an arm64 Mac")
    openssl = next((p for p in OPENSSL if (p / "include" / "openssl" / "evp.h").is_file()), None)
    if openssl is None:
        pytest.skip("needs OpenSSL's headers: brew install openssl")
    if not HEADER.exists() or not ASM.exists():
        pytest.skip("third_party/xnu is not there, or without the kernel's AES-XTS")
    for name, text in (("arm64/asm.h", STUB_ASM), ("pexpert/arm64/board_config.h", STUB_BOARD)):
        stub = tmp_path / "stub" / name
        stub.parent.mkdir(parents=True, exist_ok=True)
        stub.write_text(text)
    out = tmp_path / "aesxts"
    warn = ["-Wall", "-Wextra", "-Werror", "-std=gnu11"]
    include = [f"-I{tmp_path / 'stub'}", f"-I{HEADER.parent}"]
    obj = tmp_path / "asm.o"
    subprocess.run(
        [cc, "-x", "assembler-with-cpp", *include, "-c", str(ASM), "-o", str(obj)], check=True
    )
    crypto = [f"-I{openssl / 'include'}", f"-L{openssl / 'lib'}", "-lcrypto"]
    subprocess.run(
        [cc, *warn, *flags, *include, *crypto, str(HOST), str(obj), "-o", str(out)], check=True
    )
    done = subprocess.run([str(out)], capture_output=True, text=True, timeout=120, check=False)
    assert done.returncode == 0, done.stdout + done.stderr
    total = re.search(r"^(\d+) checks, 0 failed$", done.stdout, re.M)
    assert total is not None and int(total.group(1)) > 15000, done.stdout
