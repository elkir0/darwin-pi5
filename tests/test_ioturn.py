"""kexts/DtvGraphics/dtv_ioturn.h, reads and writes in turns, on the host under the sanitizers.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
INCLUDE = ROOT / "kexts" / "DtvGraphics"


def test_reads_and_writes_take_turns(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no C compiler")
    out = tmp_path / "ioturn"
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O1"]
    flags.append("-fsanitize=address,undefined")
    source = ROOT / "tests" / "ioturn_host.c"
    subprocess.run([cc, *flags, f"-I{INCLUDE}", str(source), "-o", str(out)], check=True)
    done = subprocess.run([str(out)], capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stdout + done.stderr
    assert re.search(r"^12 checks, 0 failed$", done.stdout, re.M), done.stdout
