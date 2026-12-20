"""Tests for ``tools.rootimage.gptdisk``."""

from __future__ import annotations

import errno
import json
import os
import shutil
import struct
import subprocess
import uuid
import zlib
from pathlib import Path

import pytest

from tools.rootimage import gptdisk


def _make_sparse_container(
    path: Path,
    size_bytes: int,
    *,
    magic: bytes = b"NXSB",
    markers: list[tuple[int, bytes]] | None = None,
) -> Path:
    """Create a synthetic sparse raw APFS container with NXSB at offset 32 and holes."""
    with path.open("wb") as fh:
        fh.truncate(size_bytes)
        if magic:
            fh.seek(32)
            fh.write(magic)
        for offset, payload in markers or []:
            fh.seek(offset)
            fh.write(payload)
    return path


def _parse_header_raw(sector: bytes) -> tuple[object, ...]:
    return gptdisk._GPT_HEADER_STRUCT.unpack(sector[: gptdisk.GPT_HEADER_SIZE])


def test_build_and_check_layout_crc_data_and_seed(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    isc_size = 2 * 1024 * 1024 + 4096  # non-MiB-aligned (still multiple of 4096)
    src_size = 5 * 1024 * 1024
    isc_marker = (1024 * 1024 + 123, b"ISC-MIDDLE-PAYLOAD-0123456789")
    src_marker = (3 * 1024 * 1024 + 456, b"SRC-MIDDLE-PAYLOAD-ABCDEFGHIJ")

    isc = _make_sparse_container(tmp_path / "isc.raw", isc_size, markers=[isc_marker])
    src = _make_sparse_container(tmp_path / "src.raw", src_size, markers=[src_marker])
    out = tmp_path / "disk.raw"
    report_path = tmp_path / "disk.json"

    # Inputs are never opened for writing: mark both read-only.
    isc.chmod(0o444)
    src.chmod(0o444)

    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(src),
            "--isc",
            str(isc),
            "--out",
            str(out),
            "--json",
            str(report_path),
            "--seed",
            "bench-42",
        ]
    )
    assert rc == 0
    _ = capsys.readouterr()

    report = json.loads(report_path.read_text(encoding="utf-8"))
    assert report["sector_size"] == 512

    # Partition 1 starts at LBA 2048; isc_size = 4104 sectors -> last_lba = 6151.
    # Partition 2 aligns up to next 1 MiB (multiple of 2048) -> LBA 8192.
    # src_size = 10240 sectors -> last_lba = 18431.
    # total_lba = align_up(18432 + 33, 2048) = 20480 (10 MiB).
    p1_first = 2048
    p1_last = p1_first + isc_size // 512 - 1
    p2_first = 8192
    p2_last = p2_first + src_size // 512 - 1
    total_lba = 20480

    assert p1_first % 2048 == 0
    assert p2_first % 2048 == 0
    assert p2_first > p1_last
    assert total_lba % 2048 == 0
    assert total_lba >= (p2_last + 1) + 33
    assert out.stat().st_size == total_lba * 512
    assert report["total_bytes"] == total_lba * 512

    expected_disk_guid = uuid.uuid5(uuid.NAMESPACE_URL, "darwin-pi5-gptdisk:bench-42:disk")
    expected_p1_guid = uuid.uuid5(uuid.NAMESPACE_URL, "darwin-pi5-gptdisk:bench-42:p1")
    expected_p2_guid = uuid.uuid5(uuid.NAMESPACE_URL, "darwin-pi5-gptdisk:bench-42:p2")

    assert report["disk_guid"] == str(expected_disk_guid).upper()
    assert len(report["partitions"]) == 2

    rp1, rp2 = report["partitions"]
    assert rp1 == {
        "index": 1,
        "type": "69646961-6700-11AA-AA11-00306543ECAC",
        "name": "iBootSystemContainer",
        "guid": str(expected_p1_guid).upper(),
        "first_lba": p1_first,
        "last_lba": p1_last,
        "offset_bytes": p1_first * 512,
        "size_bytes": isc_size,
        "source": str(isc),
    }
    assert rp2 == {
        "index": 2,
        "type": "7C3457EF-0000-11AA-AA11-00306543ECAC",
        "name": "Container",
        "guid": str(expected_p2_guid).upper(),
        "first_lba": p2_first,
        "last_lba": p2_last,
        "offset_bytes": p2_first * 512,
        "size_bytes": src_size,
        "source": str(src),
    }

    # Verify raw on-disk structures byte-for-byte.
    disk_bytes = out.read_bytes()

    # Protective MBR at LBA 0.
    mbr = disk_bytes[:512]
    assert mbr[510:512] == b"\x55\xaa"
    boot, _schs, os_type, _echs, start_lba, size_lba = struct.unpack("<B3sB3sII", mbr[446:462])
    assert boot == 0
    assert os_type == 0xEE
    assert start_lba == 1
    assert size_lba == total_lba - 1
    assert mbr[462:510] == b"\x00" * 48

    # Primary and backup GPT headers.
    pri_hdr_sec = disk_bytes[512:1024]
    bak_hdr_sec = disk_bytes[(total_lba - 1) * 512 : total_lba * 512]
    pri = _parse_header_raw(pri_hdr_sec)
    bak = _parse_header_raw(bak_hdr_sec)

    assert pri[0] == b"EFI PART"
    assert pri[1] == 0x00010000
    assert pri[2] == 92
    assert pri[4] == 0
    assert pri[5] == 1
    assert pri[6] == total_lba - 1
    assert pri[7] == 34
    assert pri[8] == total_lba - 34
    assert pri[9] == expected_disk_guid.bytes_le
    assert pri[10] == 2
    assert pri[11] == 128
    assert pri[12] == 128

    # Backup matches primary except header_crc32, current_lba, backup_lba, entries_lba.
    assert bak[0] == pri[0]
    assert bak[1] == pri[1]
    assert bak[2] == pri[2]
    assert bak[4] == pri[4]
    assert bak[5] == total_lba - 1
    assert bak[6] == 1
    assert bak[7] == pri[7]
    assert bak[8] == pri[8]
    assert bak[9] == pri[9]
    assert bak[10] == total_lba - 33
    assert bak[11] == pri[11]
    assert bak[12] == pri[12]
    assert bak[13] == pri[13]

    # Entries tables at LBA 2 and LBA (total_lba - 33) are identical and match CRC.
    pri_entries = disk_bytes[2 * 512 : 34 * 512]
    bak_entries = disk_bytes[(total_lba - 33) * 512 : (total_lba - 1) * 512]
    assert pri_entries == bak_entries
    assert (zlib.crc32(pri_entries) & 0xFFFFFFFF) == pri[13]

    # Verify mixed-endian GUIDs and UTF-16LE names in entry 0 and entry 1.
    e1 = gptdisk._GPT_ENTRY_STRUCT.unpack(pri_entries[:128])
    e2 = gptdisk._GPT_ENTRY_STRUCT.unpack(pri_entries[128:256])
    assert e1[0] == gptdisk.ISC_TYPE_GUID.bytes_le
    assert e1[1] == expected_p1_guid.bytes_le
    assert e1[2] == p1_first
    assert e1[3] == p1_last
    assert e1[4] == 0
    assert e1[5] == "iBootSystemContainer".encode("utf-16-le").ljust(72, b"\x00")

    assert e2[0] == gptdisk.APFS_TYPE_GUID.bytes_le
    assert e2[1] == expected_p2_guid.bytes_le
    assert e2[2] == p2_first
    assert e2[3] == p2_last
    assert e2[4] == 0
    assert e2[5] == "Container".encode("utf-16-le").ljust(72, b"\x00")
    assert pri_entries[256:] == b"\x00" * (126 * 128)

    # Verify partition contents were copied byte-for-byte at exact offsets.
    assert disk_bytes[p1_first * 512 : p1_first * 512 + isc_size] == isc.read_bytes()
    assert disk_bytes[p2_first * 512 : p2_first * 512 + src_size] == src.read_bytes()

    # Verify check CLI in both text and JSON modes.
    rc = gptdisk.main(["check", str(out)])
    assert rc == 0
    check_text = capsys.readouterr().out.strip().splitlines()
    assert len(check_text) == 2
    assert "iBootSystemContainer" in check_text[0]
    assert "69646961-6700-11AA-AA11-00306543ECAC" in check_text[0]
    assert str(p1_first) in check_text[0] and str(p1_last) in check_text[0]
    assert str(isc_size) in check_text[0]
    assert "Container" in check_text[1]
    assert "7C3457EF-0000-11AA-AA11-00306543ECAC" in check_text[1]

    rc = gptdisk.main(["check", str(out), "--json"])
    assert rc == 0
    check_json = json.loads(capsys.readouterr().out)
    assert check_json["sector_size"] == 512
    assert check_json["total_bytes"] == total_lba * 512
    assert check_json["disk_guid"] == str(expected_disk_guid).upper()
    assert len(check_json["partitions"]) == 2
    assert check_json["partitions"][0]["name"] == "iBootSystemContainer"
    assert check_json["partitions"][1]["name"] == "Container"


def test_deterministic_seed_and_random_default(tmp_path: Path) -> None:
    isc = _make_sparse_container(tmp_path / "isc.raw", 1024 * 1024)
    src = _make_sparse_container(tmp_path / "src.raw", 1024 * 1024)

    out_a = tmp_path / "a.raw"
    out_b = tmp_path / "b.raw"
    out_r1 = tmp_path / "r1.raw"
    out_r2 = tmp_path / "r2.raw"

    gptdisk.build_disk(container=src, isc=isc, out=out_a, seed="same-seed")
    gptdisk.build_disk(container=src, isc=isc, out=out_b, seed="same-seed")
    assert out_a.read_bytes() == out_b.read_bytes()

    l1 = gptdisk.build_disk(container=src, isc=isc, out=out_r1)
    l2 = gptdisk.build_disk(container=src, isc=isc, out=out_r2)
    assert l1.disk_guid != l2.disk_guid
    assert l1.partitions[0].guid != l2.partitions[0].guid
    assert l1.partitions[1].guid != l2.partitions[1].guid


def test_protective_mbr_clamps_large_disk() -> None:
    mbr = gptdisk.build_protective_mbr(0x1_5000_0000)
    assert mbr[510:512] == b"\x55\xaa"
    _boot, _schs, os_type, _echs, start_lba, size_lba = struct.unpack("<B3sB3sII", mbr[446:462])
    assert os_type == 0xEE
    assert start_lba == 1
    assert size_lba == 0xFFFFFFFF


def test_sparse_holes_preserved_seek_and_fallback(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    # APFS keeps holes sparse when unwritten gaps exceed 16 MiB, so use a 40 MiB
    # main container with a marker at 20 MiB (two ~20 MiB holes, ~32 KiB on disk).
    isc = _make_sparse_container(
        tmp_path / "isc.raw",
        2 * 1024 * 1024,
        markers=[(1024 * 1024, b"ISC-SPARSE-MARKER")],
    )
    src = _make_sparse_container(
        tmp_path / "src.raw",
        40 * 1024 * 1024,
        markers=[(20 * 1024 * 1024, b"SRC-SPARSE-MARKER")],
    )

    out_seek = tmp_path / "out_seek.raw"
    gptdisk.build_disk(container=src, isc=isc, out=out_seek)
    st_seek = out_seek.stat()
    assert st_seek.st_size >= 42 * 1024 * 1024
    # Allocated disk space must be far smaller than logical size.
    assert st_seek.st_blocks * 512 < st_seek.st_size // 4

    # Test fallback path when SEEK_DATA raises EINVAL.
    real_lseek = os.lseek

    def _failing_lseek(fd: int, pos: int, how: int) -> int:
        if how in (getattr(os, "SEEK_DATA", -1), getattr(os, "SEEK_HOLE", -1)):
            raise OSError(errno.EINVAL, "SEEK_DATA not supported")
        return real_lseek(fd, pos, how)

    monkeypatch.setattr(os, "lseek", _failing_lseek)

    out_fallback = tmp_path / "out_fallback.raw"
    gptdisk.build_disk(container=src, isc=isc, out=out_fallback, seed="fallback")
    st_fb = out_fallback.stat()
    assert st_fb.st_size == st_seek.st_size
    assert st_fb.st_blocks * 512 < st_fb.st_size // 4

    # Verify fallback output passes check and has exact markers.
    layout = gptdisk.check_disk(out_fallback)
    p1, p2 = layout.partitions
    with out_fallback.open("rb") as fh:
        fh.seek(p1.offset_bytes + 1024 * 1024)
        assert fh.read(len(b"ISC-SPARSE-MARKER")) == b"ISC-SPARSE-MARKER"
        fh.seek(p2.offset_bytes + 20 * 1024 * 1024)
        assert fh.read(len(b"SRC-SPARSE-MARKER")) == b"SRC-SPARSE-MARKER"


def test_refusals_leave_no_output_file(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    good_isc = _make_sparse_container(tmp_path / "good_isc.raw", 1024 * 1024)
    good_src = _make_sparse_container(tmp_path / "good_src.raw", 1024 * 1024)

    # 1. Existing output file must be refused and left untouched.
    existing = tmp_path / "existing.raw"
    existing.write_bytes(b"DO-NOT-CLOBBER")
    rc = gptdisk.main(
        ["build", "--container", str(good_src), "--isc", str(good_isc), "--out", str(existing)]
    )
    assert rc != 0
    assert "exists" in capsys.readouterr().err.lower()
    assert existing.read_bytes() == b"DO-NOT-CLOBBER"

    # 2. Missing NXSB at offset 32 (both isc and container).
    bad_magic = _make_sparse_container(tmp_path / "bad_magic.raw", 1024 * 1024, magic=b"XXXX")
    out_missing_magic_isc = tmp_path / "no1.raw"
    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(good_src),
            "--isc",
            str(bad_magic),
            "--out",
            str(out_missing_magic_isc),
        ]
    )
    assert rc != 0
    assert "NXSB" in capsys.readouterr().err
    assert not out_missing_magic_isc.exists()

    out_missing_magic_src = tmp_path / "no2.raw"
    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(bad_magic),
            "--isc",
            str(good_isc),
            "--out",
            str(out_missing_magic_src),
        ]
    )
    assert rc != 0
    assert "NXSB" in capsys.readouterr().err
    assert not out_missing_magic_src.exists()

    # 3. Size not a multiple of 4096.
    bad_size = _make_sparse_container(tmp_path / "bad_size.raw", 4096 + 512)
    out_bad_size = tmp_path / "no3.raw"
    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(bad_size),
            "--isc",
            str(good_isc),
            "--out",
            str(out_bad_size),
        ]
    )
    assert rc != 0
    assert "4096" in capsys.readouterr().err
    assert not out_bad_size.exists()

    # 4. Empty input file.
    empty = tmp_path / "empty.raw"
    empty.write_bytes(b"")
    out_empty_isc = tmp_path / "no4.raw"
    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(good_src),
            "--isc",
            str(empty),
            "--out",
            str(out_empty_isc),
        ]
    )
    assert rc != 0
    assert "empty" in capsys.readouterr().err.lower()
    assert not out_empty_isc.exists()

    out_empty_src = tmp_path / "no5.raw"
    rc = gptdisk.main(
        [
            "build",
            "--container",
            str(empty),
            "--isc",
            str(good_isc),
            "--out",
            str(out_empty_src),
        ]
    )
    assert rc != 0
    assert "empty" in capsys.readouterr().err.lower()
    assert not out_empty_src.exists()


def test_check_detects_corruptions(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    isc = _make_sparse_container(tmp_path / "isc.raw", 1024 * 1024)
    src = _make_sparse_container(tmp_path / "src.raw", 1024 * 1024)
    base = tmp_path / "valid.raw"
    layout = gptdisk.build_disk(container=src, isc=isc, out=base, seed="corrupt-test")
    raw_valid = base.read_bytes()

    def _write_variant(name: str, mutate_offset: int) -> Path:
        data = bytearray(raw_valid)
        data[mutate_offset] ^= 0x01
        path = tmp_path / name
        path.write_bytes(data)
        return path

    # Flip one byte in primary partition entries table (LBA 2).
    bad_pri_entries = _write_variant("bad_pri_entries.raw", 2 * 512 + 60)
    assert gptdisk.main(["check", str(bad_pri_entries)]) != 0
    assert "CRC32" in capsys.readouterr().err

    # Flip one byte in backup partition entries table.
    bad_bak_entries = _write_variant("bad_bak_entries.raw", (layout.total_lba - 33) * 512 + 60)
    assert gptdisk.main(["check", str(bad_bak_entries)]) != 0
    assert "CRC32" in capsys.readouterr().err

    # Flip one byte in primary GPT header.
    bad_pri_hdr = _write_variant("bad_pri_hdr.raw", 512 + 60)
    assert gptdisk.main(["check", str(bad_pri_hdr)]) != 0
    assert "CRC32" in capsys.readouterr().err

    # Flip one byte in backup GPT header.
    bad_bak_hdr = _write_variant("bad_bak_hdr.raw", (layout.total_lba - 1) * 512 + 60)
    assert gptdisk.main(["check", str(bad_bak_hdr)]) != 0
    assert "CRC32" in capsys.readouterr().err

    # Corrupt MBR signature.
    bad_mbr = _write_variant("bad_mbr.raw", 511)
    assert gptdisk.main(["check", str(bad_mbr)]) != 0
    assert "MBR" in capsys.readouterr().err

    # Corrupt NXSB magic in partition 2.
    p2 = layout.partitions[1]
    bad_nxsb = _write_variant("bad_nxsb.raw", p2.offset_bytes + 32)
    assert gptdisk.main(["check", str(bad_nxsb)]) != 0
    assert "NXSB" in capsys.readouterr().err

    # Primary/backup mismatch: update primary entries + primary header CRCs only.
    mismatch_data = bytearray(raw_valid)
    mismatch_data[2 * 512 + 60] ^= 0x01
    new_entries = bytes(mismatch_data[2 * 512 : 34 * 512])
    new_entries_crc = zlib.crc32(new_entries) & 0xFFFFFFFF
    new_pri_hdr = gptdisk.build_gpt_header(
        current_lba=1,
        backup_lba=layout.total_lba - 1,
        first_usable_lba=34,
        last_usable_lba=layout.total_lba - 34,
        disk_guid=layout.disk_guid,
        entries_lba=2,
        entries_crc32=new_entries_crc,
    )
    mismatch_data[512:1024] = new_pri_hdr
    bad_mismatch = tmp_path / "bad_mismatch.raw"
    bad_mismatch.write_bytes(mismatch_data)
    assert gptdisk.main(["check", str(bad_mismatch)]) != 0
    assert "mismatch" in capsys.readouterr().err.lower()


@pytest.mark.skipif(
    shutil.which("hdiutil") is None or shutil.which("diskutil") is None,
    reason="hdiutil/diskutil not available on this platform",
)
def test_apple_hdiutil_and_diskutil_parse_gpt(tmp_path: Path) -> None:
    isc = _make_sparse_container(tmp_path / "isc.raw", 2 * 1024 * 1024)
    src = _make_sparse_container(tmp_path / "src.raw", 4 * 1024 * 1024)
    out = tmp_path / "apple_check.raw"
    gptdisk.build_disk(container=src, isc=isc, out=out, seed="apple-parser")

    attach = subprocess.run(
        [
            "hdiutil",
            "attach",
            "-nomount",
            "-noverify",
            "-imagekey",
            "diskimage-class=CRawDiskImage",
            str(out),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    whole_disk: str | None = None
    for line in attach.stdout.splitlines():
        # The container's synthesized disk may be listed before the image's own.
        if line.startswith("/dev/disk") and "GUID_partition_scheme" in line:
            whole_disk = line.split()[0]
            break
    assert whole_disk is not None, f"could not find attached disk in: {attach.stdout!r}"

    try:
        listed = subprocess.run(
            ["diskutil", "list", whole_disk],
            check=True,
            capture_output=True,
            text=True,
        )
        lines = listed.stdout.splitlines()
        disk_name = whole_disk.removeprefix("/dev/")
        p0_lines = [ln for ln in lines if "0:" in ln and disk_name in ln]
        p1_lines = [ln for ln in lines if f"{disk_name}s1" in ln]
        p2_lines = [ln for ln in lines if f"{disk_name}s2" in ln]
        assert len(p0_lines) == 1, listed.stdout
        assert "GUID_partition_scheme" in p0_lines[0], listed.stdout
        assert len(p1_lines) == 1, listed.stdout
        assert len(p2_lines) == 1, listed.stdout
        assert "Apple_APFS_ISC" in p1_lines[0], listed.stdout
        assert "Apple_APFS" in p2_lines[0] and "Apple_APFS_ISC" not in p2_lines[0], listed.stdout
    finally:
        subprocess.run(["hdiutil", "detach", whole_disk], check=False, capture_output=True)
