"""Host tests for ``kexts/DtvGraphics/dtv_hdmirange.h``.

Checks that the header compiles standalone as strict C11 and C++17, and runs
``tests/dtv_hdmirange_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
HEADER = KEXT / "dtv_hdmirange.h"
HOST_SOURCE = ROOT / "tests" / "dtv_hdmirange_host.c"


def compiler() -> str:
    """The host C compiler, or a skip."""
    cc = shutil.which(os.environ.get("CC", "cc"))
    if cc is None:
        pytest.skip("no C compiler")
    return cc


def cxx_compiler() -> str:
    """The host C++ compiler, or a skip."""
    cxx = shutil.which(os.environ.get("CXX", "clang++"))
    if cxx is None:
        pytest.skip("no C++ compiler")
    return cxx


def test_hdmirange_header_compiles_standalone(tmp_path: Path) -> None:
    """Strict C11 and C++17 syntax checks on the header alone."""
    tu = tmp_path / "hdmirange_alone.c"
    tu.write_text(f'#include "{HEADER.name}"\n')

    c_flags = ["-x", "c", "-std=c11", "-fsyntax-only", "-Wall", "-Wextra", "-Werror", "-pedantic"]
    c_built = subprocess.run(
        [compiler(), *c_flags, f"-I{KEXT}", str(tu)],
        capture_output=True,
        check=False,
    )
    assert c_built.returncode == 0, c_built.stderr.decode(errors="replace")

    cxx_flags = ["-x", "c++", "-std=c++17", "-fsyntax-only", "-Wall", "-Wextra", "-Werror"]
    cxx_built = subprocess.run(
        [cxx_compiler(), *cxx_flags, f"-I{KEXT}", str(tu)],
        capture_output=True,
        check=False,
    )
    assert cxx_built.returncode == 0, cxx_built.stderr.decode(errors="replace")


def test_hdmirange_host(tmp_path: Path) -> None:
    """The rules, over the registers the board showed in m27-hw-176."""
    binary = tmp_path / "dtv_hdmirange_host"
    sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O1", *sanitize]
    built = subprocess.run(
        [compiler(), *flags, f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    output = ran.stdout.decode(errors="replace") + ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, output
    match = re.search(r"(\d+) checks, 0 failed", output)
    assert match is not None and int(match.group(1)) == 43, output
