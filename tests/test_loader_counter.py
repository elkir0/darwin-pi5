"""The loader's two decisions about the counter (bootloader/src/counter.c), on the host.

The registers are the board's alone; what is tested is when the counter is left as it is
(``dtvcounter=0``) and which measure is taken for 24 MHz.
"""

from __future__ import annotations

import ctypes
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
APPLE_HZ = 24_000_000


@pytest.fixture(scope="module")
def counter(tmp_path_factory: pytest.TempPathFactory) -> ctypes.CDLL:
    cc = shutil.which("cc") or shutil.which("clang")
    if cc is None:
        pytest.skip("no C compiler")
    out = tmp_path_factory.mktemp("counter") / "counter.dylib"
    flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC"]
    source = ROOT / "bootloader" / "src" / "counter.c"
    include = f"-I{ROOT / 'bootloader' / 'include'}"
    subprocess.run([cc, *flags, include, str(source), "-o", str(out)], check=True)
    library = ctypes.CDLL(str(out))
    library.counter_asked.argtypes = [ctypes.c_char_p]
    library.counter_matches.argtypes = [ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint32]
    library.counter_start.argtypes = [ctypes.c_uint64, ctypes.c_char_p]
    library.counter_start.restype = ctypes.c_uint64
    return library


@pytest.mark.parametrize(
    ("line", "asked"),
    [
        (None, 1),
        (b"", 1),
        (b"debug=0xc serial=3", 1),
        (b"dtvcounter=0", 0),
        (b"debug=0xc dtvcounter=0 serial=3", 0),
        (b"serial=3 dtvcounter=0", 0),
        (b"dtvcounter=1", 1),
        (b"dtvcounter=01", 1),
        (b"xdtvcounter=0", 1),
        (b"dtvcounter=", 1),
    ],
)
def test_the_boot_argument(counter: ctypes.CDLL, line: bytes | None, asked: int) -> None:
    assert counter.counter_asked(line) == asked


@pytest.mark.parametrize(
    ("ticks", "elapsed_us", "right"),
    [
        (240_000, 10_000, 1),
        (241_100, 10_000, 1),
        (238_900, 10_000, 1),
        (241_300, 10_000, 0),
        (238_700, 10_000, 0),
        (540_000, 10_000, 0),  # the divider did not take: still 54 MHz
        (0, 10_000, 0),  # a counter that stands still
        (242_400, 10_100, 1),
        (242_424, 10_101, 0),  # read too late
        (239_976, 9_999, 0),  # read too early
    ],
)
def test_the_measure(counter: ctypes.CDLL, ticks: int, elapsed_us: int, right: int) -> None:
    assert counter.counter_matches(ticks, elapsed_us, APPLE_HZ) == right


def test_another_board_keeps_its_rate(counter: ctypes.CDLL) -> None:
    assert counter.counter_start(62_500_000, b"") == 62_500_000
