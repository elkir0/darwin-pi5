"""LZFSE and LZVN through a C library: a file of the kit first, then the system's, then on a Mac
Apple's own ``libcompression``.

The kit carries ``lib/lib<platform>/liblzfse.{so,dll}``, one per platform it is built for. The
names are in :data:`PLATFORMS`. When there is no library at all, :mod:`tools.installer.lzfse_py`
decodes the stored forms of a stream in pure Python and refuses the compressed blocks by name:
slow, but never wrong, and it says once that a library would be faster.

The kit's library is Apple's open-source ``lzfse`` (https://github.com/lzfse/lzfse),
BSD-3-Clause, Copyright (c) 2015-2016, Apple Inc. The ``lzfse_decode_buffer`` call through
``ctypes`` follows Project Malum's ``lzfse_decoder.py``
(https://github.com/Cam396/ProjectMalum, 8bb9bed), MIT, Copyright (c) 2026 cam396; the spare
byte that tells "exactly full" from "too long" is its finding.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import ctypes
import ctypes.util
import os
import struct
import sys
from pathlib import Path

from tools.installer.common import EXIT_CHECK, InstallError

# KIT/lib/<platform>/liblzfse.{so,dll}
PLATFORMS = {
    "linux-x86_64": "liblzfse.so",
    "linux-aarch64": "liblzfse.so",
    "windows-x86_64": "liblzfse.dll",
}
KIT = Path(__file__).resolve().parents[2]  # the folder of the kit, with the manifest
COMPRESSION_LZFSE = 0x801  # COMPRESSION_LZFSE of <compression.h>
MAGICS = (b"bvx-", b"bvx2", b"bvxn")  # a stored stream, compressed blocks, one LZVN block


def platform() -> str | None:
    """The name of this machine in the kit's table, or None when it is not there."""
    if sys.platform.startswith("linux"):
        machine = os.uname().machine
        return "linux-aarch64" if machine in ("aarch64", "arm64") else "linux-x86_64"
    if sys.platform == "win32":
        return "windows-x86_64"
    return None


def kit_library(kit: Path | None = None) -> Path | None:
    """The ``liblzfse`` the kit carries for this machine, when it carries one."""
    kit = kit or KIT
    name = platform()
    if name is None:
        return None
    path = kit / "lib" / name / PLATFORMS[name]
    return path if path.is_file() else None


class Library:
    """One loaded decoder: ``lzfse`` (the kit's or the system's) or ``libcompression``."""

    def __init__(self, kind: str, name: str, lib: ctypes.CDLL) -> None:
        self.kind, self.name, self._lib = kind, name, lib
        if kind == "lzfse":
            lib.lzfse_decode_buffer.restype = ctypes.c_size_t
            lib.lzfse_decode_buffer.argtypes = [
                ctypes.c_void_p,
                ctypes.c_size_t,
                ctypes.c_void_p,
                ctypes.c_size_t,
                ctypes.c_void_p,
            ]
        else:
            lib.compression_decode_buffer.restype = ctypes.c_size_t
            lib.compression_decode_buffer.argtypes = [
                ctypes.c_void_p,
                ctypes.c_size_t,
                ctypes.c_char_p,
                ctypes.c_size_t,
                ctypes.c_void_p,
                ctypes.c_int,
            ]

    def __repr__(self) -> str:
        return f"Library({self.kind}, {self.name})"

    def decode(self, packed: bytes, size: int) -> bytes:
        """The ``size`` bytes a block holds. A block that does not give exactly ``size`` is an
        ``InstallError``: liblzfse says "the buffer is full" with the buffer's own size, so one
        spare byte tells "exactly full" from "too long". The stream must begin with one of the
        magics of LZFSE: a library says "0 bytes" of anything, and 0 is a size a caller may ask."""
        if len(packed) < 4 or packed[:4] not in MAGICS:
            raise InstallError(f"{packed[:4]!r} is not an LZFSE stream", code=EXIT_CHECK)
        if packed[:4] == b"bvx-":  # the stored form: its length and its end mark are checked here
            n_raw = struct.unpack_from("<I", packed, 4)[0] if len(packed) >= 8 else -1
            if len(packed) < 12 + n_raw or packed[8 + n_raw : 12 + n_raw] != b"bvx$":
                raise InstallError(
                    f"a stored LZFSE stream says {n_raw} bytes and is cut", code=EXIT_CHECK
                )
        if self.kind == "lzfse":
            room = size + 1
            target = ctypes.create_string_buffer(room)
            # No scratch buffer: the library makes one for each call. One of ours would be shared by
            # the threads that decode the segments of an archive, each writing over the others'.
            got = self._lib.lzfse_decode_buffer(target, room, packed, len(packed), None)
            if got != size:
                raise InstallError(
                    f"an LZFSE block gives {got} bytes, not the {size} it announces",
                    code=EXIT_CHECK,
                )
            return target.raw[:size]
        target = ctypes.create_string_buffer(size + 1)
        got = self._lib.compression_decode_buffer(
            target, size + 1, packed, len(packed), None, COMPRESSION_LZFSE
        )
        if got != size:
            raise InstallError(
                f"an LZFSE block gives {got} bytes, not the {size} it announces",
                code=EXIT_CHECK,
            )
        return target.raw[:size]


class _Lzvn(ctypes.Structure):
    """``lzvn_decoder_state`` of ``lzvn_decode_base.h``."""

    _fields_ = (
        *((name, ctypes.c_void_p) for name in ("src", "src_end")),
        *((name, ctypes.c_void_p) for name in ("dst", "dst_begin", "dst_end", "dst_current")),
        *((name, ctypes.c_size_t) for name in ("L", "M", "D")),
        ("d_prev", ctypes.c_ssize_t),
        ("end_of_stream", ctypes.c_int),
    )


COMPRESSION_LZVN = 0x900  # of libcompression: a bare stream, without the header of a block


def decode_lzvn(packed: bytes, size: int, kit: Path | None = None) -> bytes:
    """``size`` bytes of a bare LZVN stream: a piece of a file that macOS keeps compressed. The
    pieces of macOS 27.2.1's own files have no mark of their end: the size alone says where to stop
    (3,000 of them read the same as by macOS)."""
    lib = library(kit)
    if lib is None:
        raise InstallError("a file of macOS is compressed, and there is no liblzfse here")
    target = ctypes.create_string_buffer(max(size, 1))
    if lib.kind == "lzfse":
        source = ctypes.create_string_buffer(packed, len(packed))
        start, into = ctypes.addressof(source), ctypes.addressof(target)
        state = _Lzvn(start, start + len(packed), into, into, into + size)
        run = lib._lib.lzvn_decode  # noqa: SLF001 -- the module's own
        run.restype, run.argtypes = None, [ctypes.c_void_p]
        run(ctypes.byref(state))
        got = (state.dst or into) - into
    else:
        got = lib._lib.compression_decode_buffer(  # noqa: SLF001
            target, size, packed, len(packed), None, COMPRESSION_LZVN
        )
    if got != size:
        raise InstallError(
            f"an LZVN stream gives {got} bytes, not the {size} it should", code=EXIT_CHECK
        )
    return target.raw[:size]


_LIBRARIES: dict[str, Library] = {}


def _load(path: str | Path, kind: str) -> Library | None:
    key = f"{kind}:{path}"
    if key in _LIBRARIES:
        return _LIBRARIES[key]
    try:
        lib = Library(kind, str(path), ctypes.CDLL(str(path)))
    except (OSError, AttributeError):
        lib = None
    _LIBRARIES[key] = lib  # type: ignore[assignment]
    return lib


def library(kit: Path | None = None) -> Library | None:
    """The first decoder there is: the kit's library, the system's, then on a Mac
    ``libcompression``; None when the pure Python has to do."""
    kit = kit or KIT
    carried = kit_library(kit)
    if carried is not None:
        found = _load(carried, "lzfse")
        if found is not None:
            return found
    system = ctypes.util.find_library("lzfse")
    if system:
        found = _load(system, "lzfse")
        if found is not None:
            return found
    if sys.platform == "darwin":
        return _load("/usr/lib/libcompression.dylib", "compression")
    return None


def reset() -> None:
    """Forget what was loaded (the tests)."""
    _LIBRARIES.clear()


_SLOW_SAID = False


def decode(packed: bytes, size: int, kit: Path | None = None) -> bytes:
    """``size`` bytes of an LZFSE stream: by a library when there is one, else by the pure
    Python, which says once that a library would be faster."""
    global _SLOW_SAID
    lib = library(kit)
    if lib is not None:
        return lib.decode(packed, size)
    from tools.installer import lzfse_py

    if not _SLOW_SAID:
        _SLOW_SAID = True
        try:
            from tools.installer.common import warn

            warn("no liblzfse here: LZFSE is decoded in pure Python, slowly")
        except ImportError:  # pragma: no cover -- the module is used alone in a test
            pass
    return lzfse_py.decode(packed, size)


def decode_stream(packed: bytes, room: int, kit: Path | None = None) -> bytes:
    """A whole stream whose size is not known ahead: at most ``room`` bytes come out, and a
    stream that gives nothing, or needs more than ``room``, is an ``InstallError``. This is the
    old contract of the kernel collection (Apple's ``libcompression`` says "full" with the
    room's own size). The pure Python reads the stored form only."""
    lib = library(kit)
    if lib is None:
        from tools.installer import lzfse_py

        return _within(lzfse_py, packed, room)
    if lib.kind == "lzfse":
        target = ctypes.create_string_buffer(room)
        got = lib._lib.lzfse_decode_buffer(  # noqa: SLF001 -- the module's own
            target, room, packed, len(packed), None
        )
    else:
        target = ctypes.create_string_buffer(room)
        got = lib._lib.compression_decode_buffer(  # noqa: SLF001
            target, room, packed, len(packed), None, COMPRESSION_LZFSE
        )
    if got in (0, room):
        raise InstallError(
            "the LZFSE stream gives nothing, or more than the room left for it", code=EXIT_CHECK
        )
    return target.raw[:got]


def _within(module: object, packed: bytes, room: int) -> bytes:
    data = module.decode(packed, _raw_size(module, packed))  # type: ignore[attr-defined]
    if len(data) > room:
        raise InstallError("the LZFSE stream needs more than the room left for it", code=EXIT_CHECK)
    return data


def _raw_size(module: object, packed: bytes) -> int:
    """The size a stored stream announces (the only form the pure Python reads)."""
    return struct.unpack_from("<I", packed, 4)[0]  # type: ignore[no-any-return]
