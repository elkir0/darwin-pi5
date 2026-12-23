"""Tests for ``tools.cardimage``: what a reader of the card would misread.

The MBR writer and its reader are the part a boot depends on and the part a
test can hold: the driver of ``bsd/dev/dtv_disk.c`` reads the signature at byte
510, four entries at byte 446, the type at byte 4 of an entry, and the first
sector and the count at bytes 8 and 12. Every one of those is pinned here.

The volume work (``newfs_msdos``, a mount) is not tested: it needs the tools of
macOS and a mount point, and what it can get wrong -- a name it overwrites, a
tree that is not there -- is refused before it starts.
"""

from __future__ import annotations

import struct
from pathlib import Path

import pytest

from tools.cardimage.build import JUNK, BuildError, _populate_boot_volume, build, verify
from tools.cardimage.mbr import (
    SIGNATURE,
    TABLE_OFFSET,
    TYPE_FAT32_LBA,
    TYPE_HFS,
    MbrError,
    Slice,
    digest,
    parse,
    plan,
    read_table,
    table,
)

GIB = 1 << 30


def test_table_is_the_one_the_driver_reads() -> None:
    sector = table([Slice(TYPE_FAT32_LBA, 2048, 2097152), Slice(TYPE_HFS, 2099200, 4194304)])
    assert len(sector) == 512
    assert sector[510:512] == SIGNATURE
    assert sector[TABLE_OFFSET + 4] == TYPE_FAT32_LBA
    assert sector[TABLE_OFFSET + 16 + 4] == TYPE_HFS
    first, count = struct.unpack_from("<II", sector, TABLE_OFFSET + 8)
    assert (first, count) == (2048, 2097152)
    first, count = struct.unpack_from("<II", sector, TABLE_OFFSET + 16 + 8)
    assert (first, count) == (2099200, 4194304)
    assert sector[TABLE_OFFSET + 1 : TABLE_OFFSET + 4] == b"\xfe\xff\xff"


def test_parse_gives_back_what_table_wrote() -> None:
    slices = [Slice(TYPE_FAT32_LBA, 2048, 2048), Slice(TYPE_HFS, 4096, 8192)]
    assert parse(table(slices)) == slices


def test_parse_refuses_a_sector_without_its_signature() -> None:
    with pytest.raises(MbrError, match="signature"):
        parse(bytes(512))


def test_parse_ignores_an_empty_entry() -> None:
    sector = bytearray(table([Slice(TYPE_FAT32_LBA, 2048, 2048)]))
    assert len(parse(bytes(sector))) == 1


def test_table_refuses_five_slices() -> None:
    with pytest.raises(MbrError, match="four"):
        table([Slice(TYPE_FAT32_LBA, 2048, 8)] * 5)


def test_table_refuses_an_empty_slice() -> None:
    with pytest.raises(MbrError, match="sectors"):
        table([Slice(TYPE_HFS, 2048, 0)])


def test_table_refuses_overlapping_slices() -> None:
    with pytest.raises(MbrError, match="overlap"):
        table([Slice(TYPE_FAT32_LBA, 2048, 4096), Slice(TYPE_HFS, 4096, 4096)])


def test_table_sorts_by_first_sector() -> None:
    sector = table([Slice(TYPE_HFS, 4096, 8), Slice(TYPE_FAT32_LBA, 2048, 8)])
    assert [entry.first_lba for entry in parse(sector)] == [2048, 4096]


def test_plan_puts_the_boot_volume_first_and_the_root_behind_it() -> None:
    boot, root = plan(int(3.61 * GIB))
    assert boot.first_lba == 2048
    assert boot.size == GIB
    assert root.first_lba == 2048 + GIB // 512
    assert root.size >= int(3.61 * GIB)
    assert root.size % (2048 * 512) == 0


def test_plan_refuses_a_root_of_zero_bytes() -> None:
    with pytest.raises(MbrError, match="zero"):
        plan(0)


def test_digest_is_the_digest_of_the_slice_not_of_the_file(tmp_path: Path) -> None:
    image = tmp_path / "card.img"
    body = bytearray(4096)
    body[:512] = table([Slice(TYPE_FAT32_LBA, 2, 2), Slice(TYPE_HFS, 4, 4)])
    body[1024:1029] = b"BOOT!"
    image.write_bytes(bytes(body))
    slices = read_table(image)
    import hashlib

    assert digest(image, slices[0]) == hashlib.sha256(bytes(body[1024:2048])).hexdigest()
    assert digest(image, slices[0]) != hashlib.sha256(bytes(body)).hexdigest()


def sparse(path: Path, size: int) -> None:
    """A file of ``size`` bytes that costs no memory and no blocks."""
    with path.open("wb") as handle:
        handle.truncate(size)


def test_build_refuses_an_image_that_exists(tmp_path: Path) -> None:
    root = tmp_path / "root.img"
    sparse(root, GIB)
    boot = tmp_path / "boot"
    boot.mkdir()
    out = tmp_path / "card.img"
    out.write_bytes(b"")
    with pytest.raises(BuildError, match="exists already"):
        build(root, boot, out)


def test_build_refuses_a_boot_directory_that_is_not_there(tmp_path: Path) -> None:
    root = tmp_path / "root.img"
    root.write_bytes(bytes(1024))
    with pytest.raises(BuildError, match="not a directory"):
        build(root, tmp_path / "boot", tmp_path / "card.img")


def test_build_refuses_a_root_that_does_not_fit(tmp_path: Path) -> None:
    root = tmp_path / "root.img"
    root.write_bytes(bytes(1024))
    boot = tmp_path / "boot"
    boot.mkdir()
    with pytest.raises(BuildError, match="cannot hold"):
        build(root, boot, tmp_path / "card.img", total=GIB)


def image_with_table(path: Path, slices: list[Slice]) -> Path:
    """A file of just the table and the slices' bytes, for ``verify`` to read back."""
    size = max(entry.offset + entry.size for entry in slices)
    with path.open("wb") as handle:
        handle.truncate(size)
        handle.write(table(slices))
    return path


def test_verify_reads_the_table_and_hashes_each_slice(tmp_path: Path) -> None:
    slices = [Slice(TYPE_FAT32_LBA, 1, 2), Slice(TYPE_HFS, 8, 4)]
    card = image_with_table(tmp_path / "card.img", slices)
    lines = verify(card)
    assert lines[0].endswith(f"{card.stat().st_size} bytes")
    assert "p1 FAT32 1+2 1024 bytes at byte 512" in lines[1]
    assert "p2 HFS+ 8+4 2048 bytes at byte 4096" in lines[2]
    assert lines[3] == f"  p1 sha256 {digest(card, slices[0])}"
    assert lines[4] == f"  p2 sha256 {digest(card, slices[1])}"


def test_verify_refuses_a_slice_that_runs_past_the_end(tmp_path: Path) -> None:
    card = image_with_table(tmp_path / "short.img", [Slice(TYPE_HFS, 8, 4)])
    with card.open("r+b") as handle:
        handle.truncate(4096 + 512)
    with pytest.raises(BuildError, match="past the end"):
        verify(card)


def test_verify_refuses_a_table_that_names_nothing(tmp_path: Path) -> None:
    card = tmp_path / "empty.img"
    card.write_bytes(bytes(510) + SIGNATURE)
    with pytest.raises(BuildError, match="names no slice"):
        verify(card)


def test_populate_boot_volume_strips_junk_and_disables_spotlight(tmp_path: Path) -> None:
    source = tmp_path / "source"
    (source / "sub").mkdir(parents=True)
    (source / "config.txt").write_bytes(b"arm_64bit=1\n")
    (source / "sub" / "kernel8.img").write_bytes(b"img")

    mount = tmp_path / "mount"
    mount.mkdir()
    for name in JUNK:
        (mount / name).mkdir()
        (mount / name / "marker").write_bytes(b"junk")
    (mount / "._config.txt").write_bytes(b"ad")
    (mount / "sub").mkdir()
    (mount / "sub" / "._kernel8.img").write_bytes(b"ad")

    _populate_boot_volume(source, mount)

    assert (mount / "config.txt").read_bytes() == b"arm_64bit=1\n"
    assert (mount / "sub" / "kernel8.img").read_bytes() == b"img"
    for name in JUNK:
        assert not (mount / name).exists()
    assert list(mount.rglob("._*")) == []
    sentinel = mount / ".metadata_never_index"
    assert sentinel.is_file()
    assert sentinel.read_bytes() == b""
