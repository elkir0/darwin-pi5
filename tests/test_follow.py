"""Host test of ``tools/gpu/metal/follow.h``: when a texture over a buffer looks at it again.

Looking reads the whole buffer, uncached on the Pi 5: at each draw, it was 1.25 s of a frame of 1.3.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_follow_rule(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no host C compiler: install clang")
    program = tmp_path / "follow_host"
    subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined"]
        + [f"-I{ROOT / 'tools/gpu/metal'}", str(ROOT / "tests/follow_host.c"), "-o", str(program)],
        check=True,
    )
    ran = subprocess.run([str(program)], capture_output=True, text=True, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert "follow: 13 checks, 0 failed" in ran.stdout
