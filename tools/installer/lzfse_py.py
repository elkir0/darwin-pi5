"""An LZFSE stream decoded in pure Python: the framing and the stored forms whole, the compressed
blocks refused by name.

Written here from the format as it is published in Apple's open-source ``lzfse``
(https://github.com/lzfse/lzfse), BSD-3-Clause, Copyright (c) 2015-2016, Apple
Inc., and measured against Apple's ``libcompression`` on a Mac. A stream is:

* ``bvx-``: a stored stream: the magic, ``n_raw`` (u32, little-endian), the raw bytes, ``bvx$``;
* ``bvx2``: compressed blocks, then ``bvx$``; the blocks are LZVN (``bvxn``, two lengths and a
  payload) or LZFSE (``bvxy`` and ``bvxz``, FSE-coded), and none of those is decoded here.

Why the compressed blocks are refused and not decoded: their grammar was not at hand when this
was written, and a decoder that guesses a bit layout gives wrong bytes, not an error. A wrong
byte in a kernel collection is the one failure this must never make, so a compressed block is an
``InstallError`` that names the block and its offset. Every path that has a library decodes it
(``lzfse.py``); this module is for the rest.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import struct

from tools.installer.common import EXIT_CHECK, InstallError

STORED = b"bvx-"
COMPRESSED = b"bvx2"
END = b"bvx$"
BLOCK_KINDS = {b"bvxn": "LZVN", b"bvxy": "LZFSE v1", b"bvxz": "LZFSE v2"}
HEADER = 8  # a magic and a u32


def decode(packed: bytes, size: int) -> bytes:
    """``size`` bytes of an LZFSE stream. A stored stream is read whole; anything compressed is
    refused by name; a stream that ends early is refused too."""
    if len(packed) < HEADER:
        raise InstallError("an LZFSE stream is cut short", code=EXIT_CHECK)
    magic, n_raw = struct.unpack_from("<4sI", packed)
    if magic == STORED:
        end = HEADER + n_raw
        if len(packed) < end + 4:
            raise InstallError(
                f"a stored LZFSE stream says {n_raw} bytes and has {len(packed) - HEADER}",
                code=EXIT_CHECK,
            )
        if packed[end : end + 4] != END:
            raise InstallError("a stored LZFSE stream has no end mark", code=EXIT_CHECK)
        if n_raw != size:
            raise InstallError(
                f"an LZFSE stream holds {n_raw} bytes, not the {size} announced", code=EXIT_CHECK
            )
        return packed[HEADER:end]
    if magic == COMPRESSED or magic in BLOCK_KINDS:
        # a stream that is one LZVN block begins with its own magic, not with bvx2
        raise InstallError(_names_block(packed), code=EXIT_CHECK)
    raise InstallError(f"{magic!r} is not an LZFSE stream (bvx-, bvx2)", code=EXIT_CHECK)


def _names_block(packed: bytes) -> str:
    """The message for a compressed stream: which block, where, and what to do."""
    at = 0 if packed[:4] in BLOCK_KINDS else 4
    while at + 4 <= len(packed):
        mark = packed[at : at + 4]
        if mark == END:
            break
        if mark in BLOCK_KINDS:
            return (
                f"an LZFSE stream has a {BLOCK_KINDS[mark]} block at byte {at}, which is decoded "
                "by a library only (liblzfse, or libcompression on a Mac): none is loaded here"
            )
        at += 1
    return (
        "an LZFSE stream is compressed (bvx2) and is decoded by a library only (liblzfse, or "
        "libcompression on a Mac): none is loaded here"
    )


def is_stored(packed: bytes) -> bool:
    """Whether a stream is the stored form, which this module reads alone."""
    return len(packed) >= HEADER and packed[:4] == STORED
