"""LZFSE without Apple's tools: the pure Python against the stored forms, the library against
Apple's own, and what each refuses.

Apple's ``libcompression`` is used here, by ``ctypes``, to *make* the streams of the test (random
and compressible data, at sizes around every boundary); the tests that need it are skipped where
it is not. No file of Apple's is opened.
"""

from __future__ import annotations

import ctypes
import os
from collections.abc import Callable

import pytest

from tools.installer import kernel, lzfse, lzfse_py
from tools.installer.common import InstallError

APPLE = "/usr/lib/libcompression.dylib"
COMPRESSION_LZFSE = 0x801


def _has_apple() -> bool:
    """Whether libcompression loads: on a Mac it is in the dyld cache, where ``exists`` says no."""
    try:
        ctypes.CDLL(APPLE)
        return True
    except OSError:
        return False


needs_apple = pytest.mark.skipif(not _has_apple(), reason="no libcompression here")

# around the boundaries: 0 and 1 (if Apple's tool makes one), a block, several blocks
SIZES = (
    0,
    1,
    2,
    15,
    16,
    17,
    255,
    256,
    4095,
    4096,
    4097,
    65535,
    65536,
    65537,
    1 << 20,
    (1 << 20) + 1,
)


def _exact(make: Callable[[int], bytes]) -> Callable[[int], bytes]:
    """A generator of exactly n bytes (the slicing of a repeated pattern can fall short)."""

    def generate(n: int) -> bytes:
        data = make(n)
        assert len(data) == n, f"{len(data)} bytes for {n}"
        return data

    return generate


KINDS = {
    "random": lambda n: os.urandom(n),
    "zeros": lambda n: bytes(n),
    "text": lambda n: (b"the quick brown fox jumps over the lazy dog\n" * (n // 44 + 1))[:n],
    "mixed": lambda n: b"".join(os.urandom(7) + b"ab" * 11 for _ in range(n // 29 + 1))[:n],
}
KINDS = {name: _exact(make) for name, make in KINDS.items()}


def apple() -> ctypes.CDLL:
    lib = ctypes.CDLL(APPLE)
    lib.compression_encode_buffer.restype = ctypes.c_size_t
    lib.compression_encode_buffer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.c_void_p,
        ctypes.c_int,
    ]
    lib.compression_decode_buffer.restype = ctypes.c_size_t
    lib.compression_decode_buffer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.c_void_p,
        ctypes.c_int,
    ]
    return lib


def apple_encode(lib: ctypes.CDLL, data: bytes) -> bytes:
    room = len(data) + len(data) // 8 + 4096
    out = ctypes.create_string_buffer(room)
    got = lib.compression_encode_buffer(out, room, data, len(data), None, COMPRESSION_LZFSE)
    assert got, "Apple's library packed nothing"
    return out.raw[:got]


def apple_decode(lib: ctypes.CDLL, packed: bytes, room: int) -> bytes:
    out = ctypes.create_string_buffer(room)
    got = lib.compression_decode_buffer(out, room, packed, len(packed), None, COMPRESSION_LZFSE)
    return out.raw[:got]


def stored(magic: bytes, n_raw: int, body: bytes, end: bytes = b"bvx$") -> bytes:
    import struct

    return magic + struct.pack("<I", n_raw) + body + end


# ---- the pure Python: the framing and the stored forms ----


@pytest.mark.parametrize("size", SIZES)
def test_the_pure_python_reads_a_stored_stream_whole(size: int) -> None:
    data = os.urandom(size)
    assert lzfse_py.decode(stored(b"bvx-", size, data), size) == data


@pytest.mark.parametrize(
    ("packed", "size", "words"),
    [
        (b"", 0, "cut short"),
        (b"bvx-\0\0", 0, "cut short"),
        (stored(b"bvx-", 5, b"abc"), 5, "says 5 bytes"),
        (stored(b"bvx-", 3, b"abc", end=b"xxxx"), 3, "no end mark"),
        (stored(b"bvx-", 3, b"abc"), 4, "holds 3 bytes, not the 4"),
        (b"bvx2" + bytes(64), 64, "library only"),
        (b"bvxn" + bytes(64), 64, "LZVN block at byte 0"),
        (b"notlzfse", 8, "not an LZFSE stream"),
    ],
)
def test_the_pure_python_refuses_what_it_cannot_read(packed: bytes, size: int, words: str) -> None:
    with pytest.raises(InstallError, match=words):
        lzfse_py.decode(packed, size)


def test_the_pure_python_says_once_that_a_library_would_be_faster(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(lzfse, "library", lambda _kit=None: None)
    monkeypatch.setattr(lzfse, "_SLOW_SAID", False)
    data = os.urandom(100)
    assert lzfse.decode(stored(b"bvx-", 100, data), 100) == data
    lzfse.decode(stored(b"bvx-", 100, data), 100)
    said = [line for line in capsys.readouterr().err.splitlines() if "liblzfse" in line]
    assert len(said) == 1 and "slowly" in said[0]


# ---- the library: against Apple's own, byte for byte ----


@pytest.fixture
def lib() -> ctypes.CDLL:
    return apple()


@needs_apple
@pytest.mark.parametrize("kind", KINDS)
@pytest.mark.parametrize("size", SIZES)
def test_the_library_gives_what_apple_packed_back(lib: ctypes.CDLL, kind: str, size: int) -> None:
    data = KINDS[kind](size)
    assert len(data) == size
    packed = apple_encode(lib, data)
    assert lzfse.decode(packed, size) == data
    if size:  # a room of one byte cannot hold an empty stream's "nothing" from "no room"
        assert lzfse.decode_stream(packed, size + 1) == data


@needs_apple
@pytest.mark.parametrize("kind", KINDS)
def test_the_two_decoders_agree_on_what_apple_stored(lib: ctypes.CDLL, kind: str) -> None:
    """What Apple's library stores verbatim, the pure Python reads; what it compresses, the pure
    Python refuses by name and the library reads: never a wrong byte between them."""
    for size in SIZES:
        data = KINDS[kind](size)
        packed = apple_encode(lib, data)
        if lzfse_py.is_stored(packed):
            assert lzfse_py.decode(packed, size) == data
        else:
            with pytest.raises(InstallError, match="library only"):
                lzfse_py.decode(packed, size)
        assert lzfse.decode(packed, size) == data


@needs_apple
def test_the_library_refuses_a_block_that_does_not_give_the_size_it_announces(
    lib: ctypes.CDLL,
) -> None:
    data = KINDS["text"](70000)
    packed = apple_encode(lib, data)
    with pytest.raises(InstallError, match="not the 70001 it announces"):
        lzfse.decode(packed, 70001)
    with pytest.raises(InstallError, match="gives 4048 bytes, not the 4095"):
        lzfse.decode(apple_encode(lib, KINDS["text"](4048)), 4095)
    with pytest.raises(InstallError, match="gives 0 bytes"):
        lzfse.decode(packed[:-1], 70000)
    with pytest.raises(InstallError, match="nothing, or more than the room"):
        lzfse.decode_stream(packed, 16)


@needs_apple
@pytest.mark.parametrize("size", (0, 1, 16, 1000, 65536))
def test_a_truncated_stream_gives_nothing_not_a_short_file(lib: ctypes.CDLL, size: int) -> None:
    """A stream cut anywhere is refused: Apple's library says 0 for a cut block, and the stored
    form is checked against its length and its end mark."""
    data = KINDS["mixed"](size)
    packed = apple_encode(lib, data)
    for cut in range(0, len(packed), max(1, len(packed) // 7)):
        cut_stream = packed[:cut]
        if cut_stream == packed:
            break  # whole
        if lzfse_py.is_stored(cut_stream):
            with pytest.raises(InstallError):
                lzfse_py.decode(cut_stream, size)
        with pytest.raises(InstallError):
            lzfse.Library("compression", APPLE, lib).decode(cut_stream, size)


# ---- the kernel collection, through the module ----


@needs_apple
def test_an_im4p_compressed_by_apple_is_opened_through_the_module(lib: ctypes.CDLL) -> None:
    def element(tag: int, content: bytes) -> bytes:
        return bytes([tag, len(content)]) + content

    content = apple_encode(lib, KINDS["text"](3000))
    blob = element(
        0x30,
        element(0x16, b"IM4P")
        + element(0x16, b"krnl")
        + element(0x16, b"1")
        + element(0x04, content),
    )
    assert kernel.open_im4p(blob) == KINDS["text"](3000)
    with pytest.raises(InstallError, match="does not decompress"):
        kernel.open_im4p(
            element(
                0x30,
                element(0x16, b"IM4P")
                + element(0x16, b"krnl")
                + element(0x16, b"1")
                + element(0x04, b"bvx2" + bytes(64)),
            )
        )


# ---- the table of the kit ----


def test_the_kit_s_libraries_are_looked_for_by_their_names(tmp_path, monkeypatch) -> None:
    monkeypatch.setattr(lzfse, "KIT", tmp_path)
    assert lzfse.kit_library() is None  # nothing carried for this machine here
    for name in lzfse.PLATFORMS:
        folder = tmp_path / "lib" / name
        folder.mkdir(parents=True)
        (folder / lzfse.PLATFORMS[name]).write_bytes(b"not a library")
    found = lzfse.kit_library()
    if lzfse.platform() is None:
        assert found is None  # a Mac: no row for it, Apple's own library is used
    else:
        assert found == tmp_path / "lib" / lzfse.platform() / lzfse.PLATFORMS[lzfse.platform()]
        lzfse.reset()
        found = lzfse.library()  # passed over: the system's, or none and the pure Python
        assert found is None or found.kind == "lzfse"
    assert set(lzfse.PLATFORMS) == {"linux-x86_64", "linux-aarch64", "windows-x86_64"}


def test_a_bad_library_in_the_kit_is_not_loaded(tmp_path, monkeypatch) -> None:
    """A file with the right name and the wrong bytes is passed over, never crashed on."""
    monkeypatch.setattr(lzfse, "KIT", tmp_path)
    monkeypatch.setattr(lzfse, "platform", lambda: "linux-x86_64")
    folder = tmp_path / "lib" / "linux-x86_64"
    folder.mkdir(parents=True)
    (folder / "liblzfse.so").write_bytes(b"not an ELF")
    lzfse.reset()
    monkeypatch.setattr(lzfse, "platform", lambda: None)
    assert lzfse.kit_library() is None  # passed over: the wrong bytes
    monkeypatch.setattr(lzfse, "platform", lambda: "linux-x86_64")
    assert lzfse.kit_library() == folder / "liblzfse.so"  # named, but not loaded
    lzfse.reset()
    assert lzfse._load(folder / "liblzfse.so", "lzfse") is None  # noqa: SLF001 -- not a library


def test_threads_share_no_scratch_buffer() -> None:
    """The segments of an archive are decoded by several threads through one ``Library``: a scratch
    buffer of the object's would be written by all of them at once (only where liblzfse is used, so
    never on the Mac that the tests run on)."""
    given: list[object] = []

    class Call:
        restype: object = None
        argtypes: object = None

        def __call__(self, target, room, packed, length, scratch):  # noqa: ANN001, ANN204
            given.append(scratch)
            return room - 1

    class Fake:
        lzfse_decode_buffer = Call()

    library = lzfse.Library("lzfse", "fake", Fake())  # type: ignore[arg-type]
    library.decode(b"bvx2" + bytes(8), 5)
    assert given == [None]
