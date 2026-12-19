"""Tests for ``tools.rootimage``: the recipe's refusals and the fingerprint.

The fingerprint is what a boot log keeps, so the tests pin the two ways it can
lie: a section found by an offset instead of its own bytes, and a section that
is simply not in the file.  The image builder needs hdiutil and a mounted
volume, so what is tested here is that it refuses -- before touching anything
-- an image name that already exists, a tree that is not there, and a directory
that is not a cache.
"""

from __future__ import annotations

import hashlib
from pathlib import Path

import pytest
from test_pacstrip_cache import write_cache

from tools.rootimage.build import BuildError, build, skip_the_cache
from tools.rootimage.build import main as build_main
from tools.rootimage.fingerprint import (
    Section,
    core_crypto_sections,
    describe,
    fingerprints,
)
from tools.rootimage.fingerprint import (
    main as fingerprint_main,
)

TEXT = b"\x1f\x20\x03\xd5" * 64  # 64 nops
STUBS = b"\xc0\x03\x5f\xd6" * 16  # 16 rets
OTHER = b"\x1f\x20\x03\xd5" * 8


def blob(*parts: tuple[int, bytes]) -> bytes:
    """A file with each part at its offset, zero elsewhere."""
    size = max(offset + len(body) for offset, body in parts)
    data = bytearray(size)
    for offset, body in parts:
        data[offset : offset + len(body)] = body
    return bytes(data)


def test_fingerprints_finds_a_section_by_its_bytes(tmp_path: Path) -> None:
    path = tmp_path / "image.img"
    path.write_bytes(blob((0x100, TEXT), (0x800, STUBS)))
    found = fingerprints(path, [Section("a:__text", TEXT), Section("b:__stubs", STUBS)])
    assert [hit.offset for hit in found] == [0x100, 0x800]
    assert [hit.digest for hit in found] == [
        hashlib.sha256(TEXT).hexdigest(),
        hashlib.sha256(STUBS).hexdigest(),
    ]


def test_the_offset_is_the_files_not_the_volumes(tmp_path: Path) -> None:
    path = tmp_path / "boot.ram.img"
    path.write_bytes(blob((0x50000000 + 0x72F86880, TEXT)))
    found = fingerprints(path, [Section("t", TEXT)], base=0x50000000)
    assert found[0].offset == 0x72F86880


def test_a_copy_below_the_base_belongs_to_the_guest(tmp_path: Path) -> None:
    """The guest writes its own pages into a .ram.img: they are counted, not reported."""
    path = tmp_path / "boot.ram.img"
    path.write_bytes(blob((0x1000, TEXT), (0x50000000 + 0x8000, TEXT)))
    sections = [Section("t", TEXT)]
    found = fingerprints(path, sections, base=0x50000000)
    assert found[0].offset == 0x8000
    assert found[0].copies == 2
    assert "(2 copies)" in describe(path, sections, found)[1]


def test_a_section_that_is_not_there_is_reported(tmp_path: Path) -> None:
    path = tmp_path / "image.img"
    path.write_bytes(blob((0x100, TEXT)))
    sections = [Section("gone", STUBS)]
    found = fingerprints(path, sections)
    assert found[0].offset is None
    assert found[0].digest is None
    assert not found[0].ok
    assert "MISSING" in describe(path, sections, found)[1]


def test_one_flipped_byte_hides_the_section(tmp_path: Path) -> None:
    path = tmp_path / "image.img"
    damaged = bytearray(TEXT)
    damaged[100] ^= 0xFF
    path.write_bytes(blob((0x100, bytes(damaged))))
    assert fingerprints(path, [Section("t", TEXT)])[0].offset is None


def test_core_crypto_sections_follows_the_three_images(tmp_path: Path) -> None:
    cache = write_cache(
        tmp_path / "cache",
        [
            ("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5, 0xD65F03C0], None),
            ("/usr/lib/system/libcorecrypto_noasm.dylib", [0x1F2003D5], None),
            ("/usr/lib/system/libcorecrypto_trace.dylib", [0xD65F03C0], None),
            ("/usr/lib/system/libsystem_m.dylib", [0x1F2003D5], None),
        ],
    )
    sections = core_crypto_sections(cache)
    assert [section.label.rsplit(":", 1)[0] for section in sections] == [
        "/usr/lib/system/libcorecrypto.dylib",
        "/usr/lib/system/libcorecrypto_noasm.dylib",
        "/usr/lib/system/libcorecrypto_trace.dylib",
    ]
    assert sections[0].data == b"\xd5\x03\x20\x1f\xc0\x03\x5f\xd6"


def test_the_tree_s_copy_of_the_cache_is_skipped() -> None:
    """The rule M2 broke, and the trap the first run of the recipe fell into."""
    ignore = skip_the_cache(Path("/x"))
    assert ignore("/x/System/Library", ["dyld", "PrivateFrameworks"]) == {"dyld"}
    assert ignore("/x/System/Library", ["PrivateFrameworks"]) == set()
    # /usr/lib/dyld is the dynamic linker: an image without it panics at init.
    assert ignore("/x/usr/lib", ["dyld"]) == set()


def test_the_fingerprint_cli_says_zero_when_every_section_is_there(tmp_path: Path, capsys) -> None:
    cache = write_cache(
        tmp_path / "cache", [("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5], None)]
    )
    sections = core_crypto_sections(cache)
    image = tmp_path / "image.img"
    image.write_bytes(blob((0x400, sections[0].data)))
    assert fingerprint_main(["--cache", str(cache), str(image)]) == 0
    out = capsys.readouterr().out
    assert "0x00000400" in out
    assert "MISSING" not in out


def test_the_fingerprint_cli_says_one_when_a_section_is_missing(tmp_path: Path) -> None:
    cache = write_cache(
        tmp_path / "cache", [("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5], None)]
    )
    empty = tmp_path / "empty.img"
    empty.write_bytes(blob((0x10, OTHER)))
    assert fingerprint_main(["--cache", str(cache), str(empty)]) == 1


def test_build_never_overwrites_an_image(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    tree.mkdir()
    out = tmp_path / "root.img"
    out.write_bytes(b"the control image of an experiment")
    with pytest.raises(BuildError, match="never overwrites"):
        build(tmp_path / "cache", tree, out)
    assert out.read_bytes() == b"the control image of an experiment"
    refused = ["--cache", str(tmp_path / "cache"), "--tree", str(tree), "--out", str(out)]
    assert build_main(refused) == 2


def test_build_refuses_a_directory_that_is_not_a_cache(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    tree.mkdir()
    with pytest.raises(BuildError):
        build(tmp_path / "nothing", tree, tmp_path / "root.img")
    assert not (tmp_path / "root.img").exists()


def test_build_refuses_a_tree_that_is_not_a_directory(tmp_path: Path) -> None:
    cache = write_cache(
        tmp_path / "cache", [("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5], None)]
    )
    with pytest.raises(BuildError, match="not a directory"):
        build(cache, tmp_path / "no-tree", tmp_path / "root.img")
    assert not (tmp_path / "root.img").exists()
