"""Tests of tools/rootimage/apfsrole.py.

The Fletcher-64, a synthetic APSB block, every refusal of ``set``, and — on a host with
``hdiutil`` and ``newfs_apfs`` — a real 64 MiB bare container: ``show`` finds the ``xART``
volume with role 0 and correct checksums, ``set`` gives it role ``0x100``, and the image
re-attached read-only makes ``diskutil apfs list`` print the volume with the xART role.  No
``sudo`` anywhere; the image is detached in a ``finally``.
"""

from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

from tools.rootimage import apfsrole
from tools.rootimage.apfsrole import main

BLOCK = apfsrole.BLOCK_SIZE


def make_block(
    name: bytes = b"xART",
    role: int = 0,
    oid: int = 0x402,
    xid: int = 0x2,
    index: int = 0,
    good_checksum: bool = True,
) -> bytes:
    """A synthetic 4096-byte APSB block, with a correct checksum unless asked otherwise."""
    block = bytearray(BLOCK)
    struct.pack_into("<Q", block, apfsrole.OID_OFFSET, oid)
    struct.pack_into("<Q", block, apfsrole.XID_OFFSET, xid)
    block[apfsrole.MAGIC_OFFSET : apfsrole.MAGIC_OFFSET + 4] = apfsrole.APSB_MAGIC
    struct.pack_into("<I", block, apfsrole.VOLUME_INDEX_OFFSET, index)
    block[apfsrole.NAME_OFFSET : apfsrole.NAME_OFFSET + len(name) + 1] = name + b"\0"
    struct.pack_into("<H", block, apfsrole.ROLE_OFFSET, role)
    if good_checksum:
        struct.pack_into("<Q", block, apfsrole.CHECKSUM_OFFSET, apfsrole.fletcher64(block[8:]))
    else:
        struct.pack_into("<Q", block, apfsrole.CHECKSUM_OFFSET, 0xDEADBEEF)
    return bytes(block)


def write_image(path: Path, blocks: dict[int, bytes], total_blocks: int = 8) -> None:
    """A bare image of ``total_blocks`` zero blocks, with ``blocks`` at their block numbers."""
    with path.open("wb") as stream:
        for number in range(total_blocks):
            stream.write(blocks.get(number, b"\0" * BLOCK))


def read_block(path: Path, number: int) -> bytes:
    with path.open("rb") as stream:
        stream.seek(number * BLOCK)
        return stream.read(BLOCK)


# --- Fletcher-64 ---------------------------------------------------------------


def test_fletcher64_of_empty_data_is_all_ones() -> None:
    assert apfsrole.fletcher64(b"") == 0xFFFFFFFFFFFFFFFF


def test_fletcher64_written_then_verified_and_broken_by_one_byte() -> None:
    block = make_block()
    assert apfsrole.checksum_ok(block)
    corrupted = bytearray(block)
    corrupted[100] ^= 0x01
    assert not apfsrole.checksum_ok(bytes(corrupted))
    corrupted = bytearray(block)
    corrupted[BLOCK - 1] ^= 0x80
    assert not apfsrole.checksum_ok(bytes(corrupted))


# --- show ----------------------------------------------------------------------


def test_show_prints_one_line_per_apsb_block(tmp_path: Path, capsys) -> None:
    image = tmp_path / "c.img"
    write_image(image, {2: make_block(), 5: make_block(name=b"other", role=0x40, xid=0x9)})
    assert main(["show", str(image)]) == 0
    lines = capsys.readouterr().out.splitlines()
    assert len(lines) == 2
    assert "block 2" in lines[0] and "oid 0x402" in lines[0] and "xid 0x2" in lines[0]
    assert "index 0" in lines[0] and "name xART" in lines[0]
    assert "role 0x0000" in lines[0] and "checksum ok" in lines[0]
    assert "block 5" in lines[1] and "name other" in lines[1] and "role 0x0040" in lines[1]


def test_show_marks_a_wrong_checksum(tmp_path: Path, capsys) -> None:
    image = tmp_path / "c.img"
    write_image(image, {3: make_block(good_checksum=False)})
    assert main(["show", str(image)]) == 0
    line = capsys.readouterr().out
    assert "block 3" in line and "checksum bad" in line


def test_show_of_a_file_without_apsb_prints_nothing(tmp_path: Path, capsys) -> None:
    image = tmp_path / "empty.img"
    write_image(image, {})
    assert main(["show", str(image)]) == 0
    assert capsys.readouterr().out == ""


# --- set on a synthetic image --------------------------------------------------


def test_set_changes_the_role_keeps_the_checksum_and_the_rest_of_the_block(
    tmp_path: Path, capsys
) -> None:
    image = tmp_path / "c.img"
    write_image(image, {3: make_block()})
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 0
    out = capsys.readouterr().out
    assert "block 3" in out and "name xART" in out
    assert "role 0x0000 -> 0x0100" in out and "checksum 0x" in out
    before = make_block()
    after = read_block(image, 3)
    assert struct.unpack_from("<H", after, apfsrole.ROLE_OFFSET)[0] == 0x100
    assert apfsrole.checksum_ok(after)
    # nothing else moved: only o_cksum (bytes 0..8) and the role (bytes 964..966) differ
    assert after[8:964] == before[8:964]
    assert after[966:] == before[966:]
    assert after[:8] != before[:8]


def test_set_writes_every_copy_of_the_volume(tmp_path: Path, capsys) -> None:
    image = tmp_path / "c.img"
    write_image(
        image,
        {2: make_block(oid=0x402, xid=0x2), 6: make_block(oid=0x403, xid=0x1, role=0x40)},
    )
    assert main(["set", str(image), "--volume-name", "xART", "--role", "256"]) == 0
    lines = capsys.readouterr().out.splitlines()
    assert len(lines) == 2 and "block 2" in lines[0] and "block 6" in lines[1]
    for number in (2, 6):
        block = read_block(image, number)
        assert struct.unpack_from("<H", block, apfsrole.ROLE_OFFSET)[0] == 0x100
        assert apfsrole.checksum_ok(block)


def test_set_accepts_a_decimal_role(tmp_path: Path) -> None:
    image = tmp_path / "c.img"
    write_image(image, {1: make_block()})
    assert main(["set", str(image), "--volume-name", "xART", "--role", "64"]) == 0
    assert struct.unpack_from("<H", read_block(image, 1), apfsrole.ROLE_OFFSET)[0] == 0x40


# --- the refusals of set -------------------------------------------------------


def test_refuses_an_image_larger_than_2_gib(tmp_path: Path, capsys) -> None:
    image = tmp_path / "big.img"
    with image.open("wb") as stream:
        stream.truncate(apfsrole.MAX_IMAGE_BYTES + BLOCK)  # sparse, still a multiple of 4096
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 3
    assert "more than 2 GiB" in capsys.readouterr().err
    assert image.stat().st_size == apfsrole.MAX_IMAGE_BYTES + BLOCK


def test_refuses_a_size_that_is_not_a_multiple_of_4096(tmp_path: Path, capsys) -> None:
    image = tmp_path / "odd.img"
    image.write_bytes(b"\0" * (BLOCK + 512))
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 3
    assert "not a multiple of 4096" in capsys.readouterr().err


def test_refuses_a_missing_image(tmp_path: Path, capsys) -> None:
    missing = tmp_path / "nope.img"
    assert main(["set", str(missing), "--volume-name", "xART", "--role", "0x100"]) == 3
    assert "error:" in capsys.readouterr().err


def test_refuses_an_absent_volume_name_without_writing(tmp_path: Path, capsys) -> None:
    image = tmp_path / "c.img"
    write_image(image, {4: make_block(name=b"other")})
    before = image.read_bytes()
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 4
    assert "no APSB block names a volume 'xART'" in capsys.readouterr().err
    assert image.read_bytes() == before


def test_refuses_a_wrong_checksum_without_writing(tmp_path: Path, capsys) -> None:
    image = tmp_path / "c.img"
    write_image(image, {2: make_block(), 5: make_block(oid=0x403, xid=0x1, good_checksum=False)})
    before = image.read_bytes()
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 5
    err = capsys.readouterr().err
    assert "block 5" in err and "wrong stored checksum" in err and "nothing written" in err
    assert image.read_bytes() == before


@pytest.mark.parametrize("role", ["0x10000", "65536", "-1", "banana", "0b11"])
def test_refuses_a_role_outside_0_0xffff(role: str, tmp_path: Path) -> None:
    image = tmp_path / "c.img"
    write_image(image, {1: make_block()})
    with pytest.raises(SystemExit) as raised:
        main(["set", str(image), "--volume-name", "xART", "--role", role])
    assert raised.value.code == 2


def test_parse_role_accepts_decimal_and_hexadecimal() -> None:
    assert apfsrole.parse_role("0") == 0
    assert apfsrole.parse_role("0xFFFF") == 0xFFFF
    assert apfsrole.parse_role("0x100") == 0x100
    assert apfsrole.parse_role("256") == 0x100
    with pytest.raises(argparse.ArgumentTypeError):
        apfsrole.parse_role("0x10000")


# --- integration: a real 64 MiB container, skipped without hdiutil/newfs_apfs ----

needs_apfs_tools = pytest.mark.skipif(
    shutil.which("hdiutil") is None or shutil.which("newfs_apfs") is None,
    reason="needs hdiutil and newfs_apfs",
)


def _run(command: list[str]) -> str:
    result = subprocess.run(command, capture_output=True, text=True, check=False, timeout=120)
    if result.returncode != 0:
        raise RuntimeError(
            f"{' '.join(command)}: exit {result.returncode}: {result.stderr.strip()}"
        )
    return result.stdout


def _attach(image: Path, *extra: str) -> list[str]:
    """Attach the raw image; returns its device nodes, the whole disk first."""
    output = _run(
        [
            "hdiutil",
            "attach",
            "-nomount",
            "-noverify",
            "-imagekey",
            "diskimage-class=CRawDiskImage",
            *extra,
            str(image),
        ]
    )
    return [line.split()[0] for line in output.splitlines() if line.startswith("/dev/")]


def _detach(device: str) -> None:
    subprocess.run(
        ["hdiutil", "detach", device, "-quiet"], capture_output=True, check=False, timeout=60
    )


@needs_apfs_tools
def test_a_real_container_gets_the_xart_role(tmp_path: Path, capsys) -> None:
    image = tmp_path / "xart.img"
    with image.open("wb") as stream:
        stream.truncate(64 * 1024 * 1024)
    devices = _attach(image)
    try:
        _run(["newfs_apfs", "-v", "xART", devices[0]])
    finally:
        for device in devices:
            _detach(device)

    # show: the xART volume, role 0, correct checksums
    assert main(["show", str(image)]) == 0
    lines = [line for line in capsys.readouterr().out.splitlines() if "name xART" in line]
    assert len(lines) == 1
    assert "role 0x0000" in lines[0] and "checksum ok" in lines[0]

    # set: role 0x100, then show again
    assert main(["set", str(image), "--volume-name", "xART", "--role", "0x100"]) == 0
    capsys.readouterr()
    assert main(["show", str(image)]) == 0
    lines = [line for line in capsys.readouterr().out.splitlines() if "name xART" in line]
    assert len(lines) == 1
    assert "role 0x0100" in lines[0] and "checksum ok" in lines[0]

    # re-attach read-only: Apple's own parser must report the xART role
    devices = _attach(image, "-readonly")
    try:
        listing = ""
        for device in devices:
            result = subprocess.run(
                ["diskutil", "apfs", "list", device],
                capture_output=True,
                text=True,
                check=False,
                timeout=120,
            )
            if result.returncode == 0 and "APFS Container Reference:" in result.stdout:
                listing = result.stdout
                break
        assert listing, "no attached device is an APFS container"
        role_lines = [line for line in listing.splitlines() if "APFS Volume Disk (Role):" in line]
        assert len(role_lines) == 1
        assert "(xART)" in role_lines[0]
        assert "No specific role" not in role_lines[0]
    finally:
        for device in devices:
            _detach(device)
