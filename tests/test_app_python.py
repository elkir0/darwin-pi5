"""What scripts/app-python.py takes from the archive, without the archive.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import importlib.util
import subprocess
import sys
from pathlib import Path
from types import ModuleType

import pytest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "app-python.py"


@pytest.fixture(scope="module")
def script() -> ModuleType:
    spec = importlib.util.spec_from_file_location("app_python", SCRIPT)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module  # its dataclasses look for it there, before Python 3.14
    spec.loader.exec_module(module)
    return module


@pytest.mark.parametrize(
    ("name", "taken"),
    [
        ("python/bin/python3.13", True),
        ("python/bin/python3", True),
        ("python/bin/pip3", False),
        ("python/lib/python3.13/json/__init__.py", True),
        ("python/lib/python3.13/LICENSE.txt", True),
        ("python/lib/python3.13/lib-dynload/_hashlib.cpython-313-darwin.so", True),
        ("python/lib/python3.13/lib-dynload/_tkinter.cpython-313-darwin.so", False),
        ("python/lib/python3.13/lib-dynload/readline.cpython-313-darwin.so", False),
        ("python/lib/python3.13/config-3.13-darwin/Makefile", False),
        ("python/lib/python3.13/site-packages/pip/__init__.py", False),
        ("python/lib/python3.13/test/test_os.py", False),
        ("python/lib/python3.13/json/__pycache__/decoder.cpython-313.pyc", False),
        ("python/lib/libpython3.13.dylib", False),
        ("python/lib/tcl9.0/init.tcl", False),
        ("python/include/python3.13/Python.h", False),
    ],
)
def test_what_goes_in_the_application(script: ModuleType, name: str, taken: bool) -> None:
    assert script.wanted(name) is taken


def test_another_archive_is_refused(tmp_path: Path) -> None:
    other = tmp_path / "python.tar.gz"
    other.write_bytes(b"not it")
    done = subprocess.run(
        [sys.executable, str(SCRIPT), str(other), str(tmp_path / "out")],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode != 0
    assert "SHA-256" in done.stderr
    assert not (tmp_path / "out").exists()


def test_the_licences_are_there(script: ModuleType) -> None:
    text = script.LICENCES.read_text(encoding="utf-8")
    for name in (
        "Python Software Foundation License",
        "Apache License",
        "expat",
        "bzip2",
        "liblzma",
    ):
        assert name.lower() in text.lower(), name
