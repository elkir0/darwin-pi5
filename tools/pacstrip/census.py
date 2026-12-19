"""The extended instruction census: the classes a Cortex-A76 lacks, as masks.

A Cortex-A76 is ARMv8.2 plus RCpc and the dot product; everything in
``CLASS_TABLE`` is architectural only from ARMv8.3/SME/SVE and friends on,
so well-behaved code never reaches it (the kernel answers the ID registers
in the commpage, and patch 0084 counts anything that does at EL0).

Each class is a list of ``(mask, value)`` pairs: a word belongs to the class
when ``word & mask == value`` for some pair.  The classes are disjoint (a
word gets at most one class) and none of them claims an encoding the A76
executes.  ``pacga`` and ``fjcvtzs`` reuse the encodings of
``tools.pacstrip.rewrite``; ``ldapur``/``stlur`` are deliberately absent
(the A76 has FEAT_LRCPC and runs them).

Every pair was derived from the Arm ARM and verified against the host
clang's assembler on this Mac (2026-12-13)::

    clang -c -target arm64-apple-macos14 \
        -march=armv9.4-a+sme2+sme-f64f64+sme-i16i64+mops+cssc+wfxt+ls64+bf16+i8mm \
        +fp16fml+flagm+sha3+sm4+sve2+faminmax+the+dit+sb+dotprod+rcpc+crc \
        +crypto+pauth+lse+rdm+fp16+predres+ssbs+sve2p1

with the words dumped by ``llvm-objdump -d`` (Xcode toolchain) and hard-coded
in ``tests/test_pacstrip_census.py``, together with the near neighbours an
A76 executes (``sqrdmlah``, ``fmla``, ``sdot``, ``ldapur``, ``hint`` NOPs,
``dmb``/``dsb``/``isb``, ``mrs x0, cntpct_el0``, ``ld1``/``st1``, ``crc32*``,
``aese``/``aesd``/``sha256h``, plain ``fcvt``, ``frintz``/``frintx``,
``msr daifset``, ...) that no class may claim.
"""

from __future__ import annotations

# The classes of the census, in the order of the report.  Each value is the
# list of (mask, value) pairs of the class; see the module docstring.
CLASS_TABLE: tuple[tuple[str, tuple[tuple[int, int], ...]], ...] = (
    ("pacga", ((0xFFE0FC00, 0x9AC03000),)),
    ("fjcvtzs", ((0xFFFFFC00, 0x1E7E0000),)),
    (
        "fcmla",
        (
            (0xBF20E400, 0x2E00C400),
            (0xBF009400, 0x2F001000),
        ),
    ),
    ("fcadd", ((0xBF20EC00, 0x2E00E400),)),
    ("cntpctss", ((0xFFFFFFE0, 0xD53BE0A0),)),
    ("cntvctss", ((0xFFFFFFE0, 0xD53BE0C0),)),
    ("sb", ((0xFFFFFFFF, 0xD50330FF),)),
    ("eor3", ((0xFFE00000, 0xCE000000),)),
    ("bcax", ((0xFFE00000, 0xCE200000),)),
    ("rax1", ((0xFFE0FC00, 0xCE608C00),)),
    ("xar", ((0xFFE00000, 0xCE800000),)),
    (
        "sha512",
        (
            (0xFFE0FC00, 0xCE608000),
            (0xFFE0FC00, 0xCE608400),
            (0xFFE0FC00, 0xCEC08000),
            (0xFFE0FC00, 0xCE608800),
        ),
    ),
    (
        "sm3",
        (
            (0xFFE0FC00, 0xCE60C000),
            (0xFFE0FC00, 0xCE60C400),
            (0xFFE00C00, 0xCE400000),
            (0xFFE00C00, 0xCE400400),
            (0xFFE00C00, 0xCE400800),
            (0xFFE00C00, 0xCE400C00),
            (0xFFE00000, 0xCE400000),
        ),
    ),
    (
        "sm4",
        (
            (0xFFE0FC00, 0xCEC08400),
            (0xFFE0FC00, 0xCE60C800),
        ),
    ),
    (
        "sme_mode",
        (
            (0xFFFFFEFF, 0xD503427F),
            (0xFFFFFEFF, 0xD503447F),
            (0xFFFFFEFF, 0xD503467F),
        ),
    ),
    (
        "sme_sysreg",
        (
            (0xFFFFFFE0, 0xD53B4240),
            (0xFFFFFFE0, 0xD53BD0A0),
            (0xFFFFFFE0, 0xD53812C0),
            (0xFFFFFFE0, 0xD5381280),
            (0xFFFFFFE0, 0xD53900C0),
            (0xFFFFFFE0, 0xD53804A0),
            (0xFFFFFFE0, 0xD51BD0A0),
            (0xFFFFFFE0, 0xD51812C0),
            (0xFFFFFFE0, 0xD5181280),
        ),
    ),
    ("sme_space", ((0x9E000000, 0x80000000),)),
    ("sve_space", ((0x1E000000, 0x04000000),)),
    (
        "frint3264",
        (
            (0xFFFFFC00, 0x1E684000),
            (0xFFFFFC00, 0x1E284000),
            (0xFFFFFC00, 0x1E694000),
            (0xFFFFFC00, 0x1E294000),
            (0xFFFFFC00, 0x1E68C000),
            (0xFFFFFC00, 0x1E29C000),
            (0xFFFFFC00, 0x1E69C000),
            (0xFFE0FC00, 0x4E60E800),
            (0xFFE0FC00, 0x4E20F800),
            (0xFFE0FC00, 0x6E60E800),
        ),
    ),
    (
        "bf16",
        (
            (0xFFFFFC00, 0x1E634000),
            (0xFFFFFC00, 0x0EA16800),
            (0xFFFFFC00, 0x4EA16800),
            (0xFFE0FC00, 0x2E40FC00),
            (0xFFE0FC00, 0x6E40EC00),
            (0xFFE0FC00, 0x2EC0FC00),
            (0xFFE0FC00, 0x6EC0FC00),
        ),
    ),
    (
        "i8mm",
        (
            (0xFFE0FC00, 0x4E80A400),
            (0xFFE0FC00, 0x6E80A400),
            (0xFFE0FC00, 0x4E80AC00),
            (0xFFE0FC00, 0x4E809C00),
            (0xFFE0FC00, 0x0E809C20),
        ),
    ),
    (
        "fhm",
        (
            (0xFFE0FC00, 0x4E20EC00),
            (0xFFE0FC00, 0x6E20CC00),
            (0xFFE0FC00, 0x4EA0EC00),
            (0xFFE0FC00, 0x6EA0CC00),
            (0xDFC03C00, 0x4F800000),
        ),
    ),
    (
        "flagm",
        (
            (0xFFFFFFFF, 0xD500401F),
            (0xFFE0F800, 0xBA008000),
            (0xFFE0E000, 0x3A000000),
            (0xFFE0E000, 0x3A004000),
            (0xFFFFFFFF, 0xD500405F),
            (0xFFFFFFFF, 0xD500403F),
        ),
    ),
    (
        "cssc",
        (
            (0x7FFFFC00, 0x5AC02000),
            (0x7FFFFC00, 0x5AC01800),
            (0xFFFFFC00, 0x4E205800),
            (0xFFFFFC00, 0x0E205800),
            (0x7FE0FC00, 0x1AC06000),
            (0x7FE0FC00, 0x1AC06000),
            (0x7FE0FC00, 0x1AC06800),
            (0x7FE0FC00, 0x1AC06400),
            (0x7FE0FC00, 0x1AC06C00),
            (0x7FE00000, 0x11C00000),
            (0x7FE00000, 0x11C00000),
            (0x7FE00000, 0x11C00000),
            (0x7FE00000, 0x11C00000),
            (0x7FE00000, 0x11C00000),
        ),
    ),
    ("mops", ((0xFB200C00, 0x19000400),)),
    (
        "wfxt",
        (
            (0xFFFFE020, 0xD5030000),
            (0xFFFFE020, 0xD5030020),
        ),
    ),
    (
        "ls64",
        (
            (0xFFFFFC00, 0xF83FD000),  # ld64b
            (0xFFFFFC00, 0xF83F9000),  # st64b
            (0xFFE0FC00, 0xF820B000),  # st64bv
            (0xFFE0FC00, 0xF820A000),  # st64bv0
        ),
    ),
)

# The class names in report order.
CENSUS_CLASSES: tuple[str, ...] = tuple(name for name, _ in CLASS_TABLE)

# The flat (name, mask, value) pairs, for the pre-filter and the classifier.
_FLAT: tuple[tuple[str, int, int], ...] = tuple(
    (name, mask, value) for name, pairs in CLASS_TABLE for mask, value in pairs
)


def build_top_byte_table() -> bytes:
    """A 256-entry lookup: 1 where the top byte can start a census class.

    A word can match ``(mask, value)`` only if its top byte agrees with
    ``value`` on every bit the mask fixes in the top byte, so the table is
    exact: the common word costs one lookup and never reaches the classifier.
    """
    table = bytearray(256)
    for _name, mask, value in _FLAT:
        mb = (mask >> 24) & 0xFF
        vb = (value >> 24) & mb
        for top in range(256):
            if (top & mb) == vb:
                table[top] = 1
    return bytes(table)


TOP_BYTE_TABLE: bytes = build_top_byte_table()


def classify_census(word: int) -> str | None:
    """The census class of one 32-bit instruction word, or None."""
    for name, mask, value in _FLAT:
        if (word & mask) == value:
            return name
    return None


def build_top_byte_index() -> dict[int, tuple[tuple[int, int, str], ...]]:
    """The candidate ``(mask, value, name)`` pairs of each top byte.

    Same exactness as :func:`build_top_byte_table`, but indexed: a word only
    ever scans the pairs that can match its top byte, which keeps the scan
    of a billion words affordable in pure Python.
    """
    index: dict[int, list[tuple[int, int, str]]] = {}
    for name, mask, value in _FLAT:
        mb = (mask >> 24) & 0xFF
        vb = (value >> 24) & mb
        for top in range(256):
            if (top & mb) == vb:
                index.setdefault(top, []).append((mask, value, name))
    return {top: tuple(pairs) for top, pairs in index.items()}


TOP_BYTE_INDEX: dict[int, tuple[tuple[int, int, str], ...]] = build_top_byte_index()
