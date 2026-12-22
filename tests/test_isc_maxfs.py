"""tools/guest-update/isc-maxfs.pl on a made-up container: nothing else of it may change."""

from __future__ import annotations

import shutil
import struct
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).parent.parent / "tools/guest-update/isc-maxfs.pl"
BLOCK = 4096
BLOCKS = 64
CHECKPOINTS = 8

pytestmark = pytest.mark.skipif(shutil.which("perl") is None, reason="no perl here")


def seal(body: bytes) -> bytes:
    """The block with Apple's Fletcher-64 of bytes 8 to 4095 in its first 8 bytes."""
    s1 = s2 = 0
    for (word,) in struct.iter_unpack("<I", body[8:]):
        s1 = (s1 + word) % 0xFFFFFFFF
        s2 = (s2 + s1) % 0xFFFFFFFF
    c1 = 0xFFFFFFFF - (s1 + s2) % 0xFFFFFFFF
    c2 = 0xFFFFFFFF - (s1 + c1) % 0xFFFFFFFF
    return struct.pack("<II", c1, c2) + body[8:]


def superblock(xid: int, volumes: int, blocks: int = BLOCKS) -> bytes:
    b = bytearray(BLOCK)
    struct.pack_into("<QQ", b, 8, 1, xid)
    b[32:36] = b"NXSB"
    struct.pack_into("<IQ", b, 36, BLOCK, blocks)
    struct.pack_into("<I", b, 0x68, CHECKPOINTS)
    struct.pack_into("<Q", b, 0x70, 1)
    struct.pack_into("<I", b, 0xB4, volumes)
    return seal(bytes(b))


def image(tmp_path: Path, **changes: bytes) -> Path:
    blocks = [bytes([i]) * BLOCK for i in range(BLOCKS)]
    blocks[0] = superblock(3, 1)
    blocks[2] = superblock(2, 1)
    blocks[4] = superblock(3, 1)
    for name, data in changes.items():
        blocks[int(name[1:])] = data
    path = tmp_path / "isc.img"
    path.write_bytes(b"".join(blocks))
    return path


def run(*args: object) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["perl", str(SCRIPT), *map(str, args)], capture_output=True, text=True, check=False
    )


def test_every_valid_copy_gets_the_number_and_nothing_else_moves(tmp_path: Path) -> None:
    path = image(tmp_path)
    before = path.read_bytes()
    assert "3 copies of the superblock to change" in run(path, 3).stdout
    assert path.read_bytes() == before  # without "write" it only looks
    done = run(path, 3, "write")
    assert done.returncode == 0, done.stderr
    expected = bytearray(before)
    for block, xid in ((0, 3), (2, 2), (4, 3)):
        expected[block * BLOCK : (block + 1) * BLOCK] = superblock(xid, 3)
    assert path.read_bytes() == bytes(expected)
    assert "0 copies of the superblock changed" in run(path, 3, "write").stdout


def test_a_damaged_old_copy_is_left_alone(tmp_path: Path) -> None:
    damaged = b"\xff" * 8 + superblock(2, 1)[8:]
    path = image(tmp_path, b2=damaged)
    assert "2 copies of the superblock changed" in run(path, 3, "write").stdout
    assert path.read_bytes()[2 * BLOCK : 3 * BLOCK] == damaged


@pytest.mark.parametrize(
    ("first", "why"),
    [
        (b"\0" * BLOCK, "no valid APFS container superblock"),
        (superblock(3, 1, blocks=1 << 20), "not the iSC container"),  # 4 GiB: the system's own
        (superblock(3, 0), "says 0 volumes"),
    ],
)
def test_it_refuses_what_is_not_the_small_container(tmp_path: Path, first: bytes, why: str) -> None:
    path = image(tmp_path, b0=first)
    before = path.read_bytes()
    done = run(path, 3, "write")
    assert done.returncode != 0
    assert why in done.stderr
    assert path.read_bytes() == before


def test_the_number_must_be_small_and_whole(tmp_path: Path) -> None:
    path = image(tmp_path)
    for bad in ("0", "100", "3x", "-1"):
        assert run(path, bad, "write").returncode != 0
