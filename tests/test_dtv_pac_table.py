"""Host verification of the kernel's shared PAC table (``osfmk/arm64/dtv_pac.c``).

Compiles ``dtv_pac.c`` directly for the host with ``-DDTV_PAC_HOST_TEST`` and
compares ``dtv_pac_classify`` and ``dtv_pac_rewrite`` word for word against
``tools/pacstrip/rewrite.py`` over:

1. Every instruction word in ``tests/test_pacstrip.py``;
2. An exhaustive sweep of the opcode masks and sub-spaces across all 13 top
   bytes named by ``tools.pacstrip.cache.PREFIX``;
3. ``2**20`` (1,048,576) pseudorandom 32-bit words;
4. ``dtv_pac_page_transform`` boundary, data-in-``__TEXT`` exclusion, and
   determinism checks.

The kernel tree comes from ``DTV_XNU_TREE`` (default ``third_party/xnu``); if
``osfmk/arm64/dtv_pac.c`` is absent there, the suite skips cleanly.
"""

from __future__ import annotations

import array
import ctypes
import os
import random
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

from tests import test_pacstrip
from tools.pacstrip.cache import PREFIX
from tools.pacstrip.rewrite import Category, classify_word, rewrite_word

ROOT = Path(__file__).resolve().parents[1]
HARNESS_C = ROOT / "tests" / "c" / "dtv_pac_table_host.c"

# Exact index order of enum dtv_pac_category in osfmk/arm64/dtv_pac.h.
CATEGORY_BY_ID: tuple[Category, ...] = (
    Category.RET,
    Category.ERET,
    Category.BR,
    Category.BLR,
    Category.PACGA,
    Category.PAC_REG,
    Category.LDRAA,
    Category.LDRAA_NO_EQUIV,
    Category.PSTATE,
    Category.HINT_PAC,
    Category.V83_FJCVTZS,
    Category.V83_LDAPUR,
    Category.V83_STLUR,
    Category.V83_FCMLA,
    Category.V83_CRYPTO,
    Category.OTHER,
)
ID_BY_CATEGORY: dict[Category, int] = {cat: idx for idx, cat in enumerate(CATEGORY_BY_ID)}


def _xnu_tree() -> Path:
    raw = os.environ.get("DTV_XNU_TREE", "third_party/xnu")
    path = Path(raw)
    if not path.is_absolute():
        path = ROOT / path
    return path


def _compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


class _PacLib:
    """Thin ctypes handle around the host-compiled dtv_pac.c shared library."""

    def __init__(self, lib_path: Path) -> None:
        lib = ctypes.CDLL(str(lib_path))
        lib.dtv_pac_classify.argtypes = [ctypes.c_uint32]
        lib.dtv_pac_classify.restype = ctypes.c_int
        lib.dtv_pac_rewrite.argtypes = [ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32)]
        lib.dtv_pac_rewrite.restype = ctypes.c_int
        lib.dtv_pac_host_batch.argtypes = [
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint8),
            ctypes.c_size_t,
        ]
        lib.dtv_pac_host_batch.restype = None
        lib.dtv_pac_host_transform_page.argtypes = [
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_uint64,
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.c_uint32,
        ]
        lib.dtv_pac_host_transform_page.restype = ctypes.c_int
        self._lib = lib

    def batch(self, words: array.array) -> tuple[array.array, bytearray]:
        n = len(words)
        out_words = array.array("I", [0]) * n
        out_cats = bytearray(n)
        in_ptr = (ctypes.c_uint32 * n).from_buffer(words)
        out_ptr = (ctypes.c_uint32 * n).from_buffer(out_words)
        cat_ptr = (ctypes.c_uint8 * n).from_buffer(out_cats)
        self._lib.dtv_pac_host_batch(in_ptr, out_ptr, cat_ptr, n)
        return out_words, out_cats

    def transform_page(self, src: bytes, offset: int, ranges: list[tuple[int, int]]) -> bytes:
        assert len(src) == 4096
        dst = ctypes.create_string_buffer(4096)
        n = len(ranges)
        if n > 0:
            starts = (ctypes.c_uint64 * n)(*(s for s, _ in ranges))
            ends = (ctypes.c_uint64 * n)(*(e for _, e in ranges))
        else:
            starts = ctypes.POINTER(ctypes.c_uint64)()
            ends = ctypes.POINTER(ctypes.c_uint64)()
        rc = self._lib.dtv_pac_host_transform_page(src, dst, offset, starts, ends, n)
        assert rc == 0
        return dst.raw


@pytest.fixture(scope="module")
def pac_lib(tmp_path_factory: pytest.TempPathFactory) -> _PacLib:
    tree = _xnu_tree()
    src_c = tree / "osfmk" / "arm64" / "dtv_pac.c"
    src_h = tree / "osfmk" / "arm64" / "dtv_pac.h"
    if not src_c.is_file() or not src_h.is_file():
        pytest.skip(f"{src_c} not present in DTV_XNU_TREE={tree}")

    cc = _compiler()
    out_dir = tmp_path_factory.mktemp("dtv_pac_host")
    lib_path = out_dir / "libdtv_pac_host.dylib"
    cmd = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-shared",
        "-fPIC",
        "-DDTV_PAC_HOST_TEST",
        "-I",
        str(src_h.parent),
        str(src_c),
        str(HARNESS_C),
        "-o",
        str(lib_path),
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, f"clang failed:\n{proc.stderr}"
    return _PacLib(lib_path)


def _assert_matches_python(pac_lib: _PacLib, words: array.array) -> None:
    """Assert C classification and rewrite equal tools.pacstrip.rewrite for every word."""
    c_words, c_cats = pac_lib.batch(words)
    id_by_cat = ID_BY_CATEGORY
    py_rewrite = rewrite_word
    for idx, w in enumerate(words):
        exp_word, exp_cat = py_rewrite(w)
        exp_id = id_by_cat[exp_cat]
        got_id = c_cats[idx]
        got_word = c_words[idx]
        if got_id != exp_id or got_word != exp_word:
            got_name = (
                CATEGORY_BY_ID[got_id].value if got_id < len(CATEGORY_BY_ID) else f"ERR({got_id})"
            )
            pytest.fail(
                f"word 0x{w:08x}: C=({got_name}, 0x{got_word:08x}) "
                f"!= Python=({exp_cat.value}, 0x{exp_word:08x})"
            )


def _test_pacstrip_words() -> list[int]:
    """Collect every 32-bit instruction constant and case from tests/test_pacstrip.py."""
    words: set[int] = set()
    for name, value in vars(test_pacstrip).items():
        if name.isupper() and isinstance(value, int) and 0 <= value <= 0xFFFFFFFF:
            words.add(value)
    # Additional explicit literals tested inside tests/test_pacstrip.py methods.
    words.update(
        (
            0xF87FD508,
            0xF821F420,
            0xF8200D09,
            0xF8FFEC41,
            0xF821FC83,
            0xF8FE0CC5,
            0xF8204D09,
            0xF87DF420,
            0xF8400D09,
            0xF8400020,
            0xD69F0BFF,  # eretaa
            0xD69F0FFF,  # eretab
            0xD503415F,  # msr DIT, #1
            0xD503419F,  # msr TCO, #1
            0xD51B42C0,  # msr SSBS, x0
            0xD51B42E1,  # msr TCO, x1
            0xD53B42C2,  # mrs x2, SSBS
            0xD53B42E3,  # mrs x3, TCO
            0xD50330FF,  # sb
            0xD9400020,  # ldapur x0, [x1]
            0x99404062,  # ldapur w2, [x3, #4]
            0x594020A4,  # ldapurh w4, [x5, #2]
            0x195FF0E6,  # ldapurb w6, [x7, #-1]
            0x59C00128,  # ldapursh w8, [x9]
            0x1980016A,  # ldapursb x10, [x11]
            0xD9000020,  # stlur x0, [x1]
            0x6E82C420,  # fcmla
            0x6E82E420,  # fcadd
            0x6E828420,  # sqrdmlah (neighbor, OTHER)
            0xCE020C20,  # eor3
            0xCE628C20,  # rax1
        )
    )
    return sorted(words)


def test_pacstrip_cases_exact_match(pac_lib: _PacLib) -> None:
    """Every instruction word from tests/test_pacstrip.py matches word for word."""
    words = array.array("I", _test_pacstrip_words())
    _assert_matches_python(pac_lib, words)
    # Also verify single-word classify_word agrees directly.
    for w in words:
        assert CATEGORY_BY_ID[pac_lib._lib.dtv_pac_classify(w)] is classify_word(w)


def test_prefix_classes_exhaustive_sweep(pac_lib: _PacLib) -> None:
    """Exhaustive sweep of the opcode masks across all 13 top-byte classes in PREFIX."""
    words = array.array("I")

    # 1. For every top byte in PREFIX, sweep all 2**14 combinations of bits [23:10]
    #    with representative low-10-bit register/imm patterns.
    low_patterns = (0x000, 0x01F, 0x05F, 0x09F, 0x2A5, 0x3DF, 0x3FF)
    for top in sorted(PREFIX):
        base = top << 24
        for mid in range(1 << 14):
            prefix = base | (mid << 10)
            for low in low_patterns:
                words.append(prefix | low)

    # 2. Full 16-bit low-half sweeps for subspaces whose masks inspect bits [9:0]
    #    (HINT_PAC, PSTATE, RET/ERET, BR/BLR).
    for hi16 in (
        0xD503,  # HINT_PAC and MSR imm (DIT/TCO)
        0xD51B,  # MSR reg (DIT/SSBS/TCO)
        0xD53B,  # MRS reg (DIT/SSBS/TCO)
        0xD61F,  # BRAAZ/BRABZ
        0xD63F,  # BLRAAZ/BLRABZ
        0xD65F,  # RETAA/RETAB
        0xD69F,  # ERETAA/ERETAB
        0xD71F,  # BRAA/BRAB
        0xD73F,  # BLRAA/BLRAB
    ):
        base = hi16 << 16
        words.extend(base | lo for lo in range(1 << 16))

    _assert_matches_python(pac_lib, words)


def test_random_one_million_words(pac_lib: _PacLib) -> None:
    """2**20 pseudorandom 32-bit words match classify_word and rewrite_word."""
    rng = random.Random(0xD77A23)
    count = 1 << 20
    # Generate 2**20 uint32 words quickly from random bytes.
    raw = rng.randbytes(count * 4)
    words = array.array("I")
    words.frombytes(raw)
    assert len(words) == count
    _assert_matches_python(pac_lib, words)


def test_page_transform_ranges_and_determinism(pac_lib: _PacLib) -> None:
    """dtv_pac_page_transform rewrites only inside instruction ranges and is deterministic."""
    page_offset = 0x10000
    # Fill a 4 KiB page with PAC words at every slot; only words inside ranges should change.
    pattern = [
        test_pacstrip.RETAA,
        test_pacstrip.BREA_X5,
        test_pacstrip.BLRAA,
        test_pacstrip.PACGA,
        test_pacstrip.PACDA,
        test_pacstrip.LDRAA_OK,
        test_pacstrip.LDRAA_FAR,
        test_pacstrip.MSR_DIT,
        test_pacstrip.MRS_DIT,
        test_pacstrip.PACIBSP,
        test_pacstrip.ADD,
    ]
    src_words = [pattern[i % len(pattern)] for i in range(1024)]
    src = struct.pack("<1024I", *src_words)

    # Two disjoint ranges: one crossing the page start, one interior (leaving data gaps
    # simulating __cstring / __const and an excluded libcorecrypto section untouched).
    ranges = [
        (page_offset - 64, page_offset + 128),  # covers words [0, 32)
        (page_offset + 512, page_offset + 1024),  # covers words [128, 256)
        (page_offset + 4096, page_offset + 8192),  # next page: must not affect this page
    ]
    dst1 = pac_lib.transform_page(src, page_offset, ranges)
    dst2 = pac_lib.transform_page(src, page_offset, ranges)
    assert dst1 == dst2  # deterministic

    got_words = struct.unpack("<1024I", dst1)
    for i, orig in enumerate(src_words):
        in_range = (0 <= i < 32) or (128 <= i < 256)
        if in_range:
            expected, _ = rewrite_word(orig)
            assert got_words[i] == expected, (
                f"word {i} in range: 0x{got_words[i]:08x} != 0x{expected:08x}"
            )
        else:
            assert got_words[i] == orig, f"word {i} outside range was modified!"

    # Empty ranges must copy the page byte-for-byte unchanged.
    dst_empty = pac_lib.transform_page(src, page_offset, [])
    assert dst_empty == src
