"""Host test of ``tools/gpu/metal/pages.h``: the check sum that says whether pages changed."""

from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.skipif(platform.machine() not in ("arm64", "aarch64"), reason="CRC-32C of arm64")
def test_pages_hash(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no host C compiler: install clang")
    program = tmp_path / "pages_host"
    subprocess.run(
        [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined"]
        + ["-march=armv8-a+crc", f"-I{ROOT / 'tools/gpu/metal'}"]
        + [str(ROOT / "tests/pages_host.c"), "-o", str(program)],
        check=True,
    )
    ran = subprocess.run([str(program)], capture_output=True, text=True, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert re.search(r"^pages: \d{4,} checks, 0 failed$", ran.stdout, re.MULTILINE), ran.stdout
