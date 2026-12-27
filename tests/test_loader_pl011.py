"""The loader's UART (bootloader/src/pl011.c), on the host: a boot does not hang on it.

The firmware sets the debug UART up when ``config.txt`` asks it to. On a disk that does not, the
loader has to set it up itself, and to go on when nothing leaves it: every line is written before
the kernel starts, and no screen would say why it does not.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
LOADER = ROOT / "bootloader"


def test_a_uart_that_is_off_does_not_hold_the_boot(tmp_path: Path) -> None:
    cc = shutil.which("cc") or shutil.which("clang")
    if cc is None:
        pytest.skip("no C compiler")
    binary = tmp_path / "pl011"
    flags = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{LOADER / 'include'}"]
    sources = [str(ROOT / "tests" / "loader_pl011_host.c"), str(LOADER / "src" / "pl011.c")]
    subprocess.run([cc, *flags, *sources, "-o", str(binary)], check=True)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    assert ran.returncode == 0 and ran.stdout.endswith("0 failed\n"), ran.stdout


def test_the_disks_that_are_made_ask_the_firmware_for_it() -> None:
    """The usual way is the firmware's: every config.txt of ours asks for it."""
    configs = [ROOT / "configs/installer/config.txt", *(ROOT / "configs/pi5").glob("config*.txt")]
    assert len(configs) >= 4
    for path in configs:
        assert "\nuart_2ndstage=1\n" in path.read_text(encoding="utf-8"), path
