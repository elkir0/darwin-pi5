"""The offline changes of an APFS container, on one made for the test; Apple's tools when asked."""

from __future__ import annotations

import os
import struct
import sys
from pathlib import Path

import pytest

from tests.installer_apfs import FILE, FOLDER, LAST, VOLUME_ID, container
from tools.installer import apfs
from tools.installer.apfs import BLOCK, ApfsError, ImageFile, Inode, InodeEdit
from tools.rootimage.apfsrole import fletcher64


@pytest.fixture
def image(tmp_path: Path) -> Path:
    path = tmp_path / "container"
    path.write_bytes(container())
    return path


def test_the_checksum_is_the_other_tool_s() -> None:
    for seed in (b"\0", b"\xff", bytes(range(256))):
        block = (seed * BLOCK)[:BLOCK]
        assert apfs.checksum(block) == fletcher64(block[8:])


def test_the_way_to_an_inode(image: Path) -> None:
    with ImageFile(image) as found:
        assert found.xid == 5  # the newest superblock, not the first
        volume = found.volume(name="Data")
        assert volume.uuid == str(VOLUME_ID).upper() and volume.group is None
        assert volume.inode(LAST) == Inode(501, 20, 0o100644, 0x20)
        assert volume.paths() == {"/": FOLDER, "/etc": FILE, "/etc/passwd": LAST}
        assert set(dict(volume.inodes())) == {FOLDER, FILE, LAST}
        with pytest.raises(ApfsError, match="no inode 25"):
            volume.inode(25)


def test_owners_flags_role_and_group_are_written_and_nothing_else(image: Path) -> None:
    before = image.read_bytes()
    edits = {
        FILE: InodeEdit(0, 80, 0o1777, apfs.SF_RESTRICTED),
        LAST: InodeEdit(0, 0, 0o600, 0),
    }
    with ImageFile(image, writable=True) as found:
        volume = found.volume(name="Data")
        assert volume.edit_inodes(edits) == 2
        volume.set_role(apfs.ROLE_DATA)
        volume.set_group(volume.uuid)
    with ImageFile(image) as found:
        volume = found.volume(role=apfs.ROLE_DATA)
        assert volume.group == volume.uuid
        # the type stays, and so does the bit that says how the content is stored
        assert volume.inode(FILE) == Inode(0, 80, 0o41777, apfs.SF_RESTRICTED | 0x20)
        assert volume.inode(LAST) == Inode(0, 0, 0o100600, 0x20)
        assert volume.inode(FOLDER) == Inode(501, 20, 0o40755, 0)
    after = image.read_bytes()
    changed = {place // BLOCK for place in range(len(before)) if before[place] != after[place]}
    assert changed == {5, 9, 10}
    size = sum(before[place] != after[place] for place in range(len(before)))
    assert size <= 3 * 8 + 2 * 14 + 2 + 16  # three checksums, two inodes, the role, the group


def test_an_inode_that_is_not_there_stops_everything(image: Path) -> None:
    before = image.read_bytes()
    with ImageFile(image, writable=True) as found, pytest.raises(ApfsError, match="1 inodes"):
        found.volume(name="Data").edit_inodes(
            {FILE: InodeEdit(0, 0, 0o755, 0), 99: InodeEdit(0, 0, 0o755, 0)}
        )
    assert image.read_bytes() == before


def test_a_block_with_a_wrong_checksum_is_not_trusted(image: Path) -> None:
    content = bytearray(image.read_bytes())
    content[10 * BLOCK + 200] ^= 1
    image.write_bytes(content)
    with ImageFile(image) as found, pytest.raises(ApfsError, match="block 10 has a wrong checksum"):
        found.volume(name="Data").inode(LAST)


def test_an_encrypted_volume_and_what_is_no_container_are_refused(tmp_path: Path) -> None:
    path = tmp_path / "container"
    path.write_bytes(container(encrypted=True))
    with ImageFile(path) as found, pytest.raises(ApfsError, match="encrypted"):
        found.volume(name="Data").inode(FILE)
    path.write_bytes(bytes(BLOCK * 4))
    with pytest.raises(ApfsError, match="no APFS container"), ImageFile(path):
        pass
    with pytest.raises(ApfsError, match="not a file"), ImageFile(Path("/dev/null")):
        pass


def test_a_container_inside_a_disk(tmp_path: Path) -> None:
    path = tmp_path / "disk"
    path.write_bytes(bytes(3 * BLOCK) + container())
    with ImageFile(path, base=3 * BLOCK) as found:
        assert found.volume(name="Data").inode(FILE).uid == 501


def test_the_group_is_written_in_the_order_of_its_text(image: Path) -> None:
    with ImageFile(image, writable=True) as found:
        found.volume(name="Data").set_group("01020304-0506-0708-090A-0B0C0D0E0F10")
    assert image.read_bytes()[5 * BLOCK + 0x3F0 :][:16] == bytes(range(1, 17))
    assert struct.unpack_from("<H", image.read_bytes(), 5 * BLOCK + 0x3C4)[0] == 0


# ---- an identity of its own ----

NEW = "01020304-0506-0708-090A-0B0C0D0E0F10"
NX_UUID = slice(0x48, 0x58)


def blocks_of(path: Path) -> list[bytes]:
    content = path.read_bytes()
    return [content[place : place + BLOCK] for place in range(0, len(content), BLOCK)]


def rewrite(path: Path, number: int, offset: int, data: bytes, *, seal: bool = True) -> None:
    """Change one block of a container, its checksum made right unless a wrong one is wanted."""
    content = bytearray(path.read_bytes())
    block = content[number * BLOCK : (number + 1) * BLOCK]
    block[offset : offset + len(data)] = data
    if seal:
        struct.pack_into("<Q", block, 0, apfs.checksum(block))
    content[number * BLOCK : (number + 1) * BLOCK] = block
    path.write_bytes(content)


@pytest.mark.parametrize("before", [0, 3])
def test_every_superblock_of_a_container_takes_the_new_uuid(tmp_path: Path, before: int) -> None:
    path = tmp_path / "container"
    path.write_bytes(bytes(before * BLOCK) + container())
    # block 1 becomes a checkpoint map: it is of the area and it is no superblock
    rewrite(path, before + 1, 32, b"\0\0\0\0")
    old = blocks_of(path)
    with ImageFile(path, base=before * BLOCK, writable=True) as found:
        xid = found.xid
        found.set_uuid(NEW)
        assert found.uuid == NEW and found.xid == xid
        assert found.superblock[NX_UUID] == bytes(range(1, 17))
    new = blocks_of(path)
    assert [n - before for n in range(len(old)) if old[n] != new[n]] == [0, 2]
    for number in (before, before + 2):
        assert struct.unpack_from("<Q", new[number])[0] == apfs.checksum(new[number])
        assert new[number][NX_UUID] == bytes(range(1, 17))
        assert new[number][8:0x48] + new[number][0x58:] == (
            old[number][8:0x48] + old[number][0x58:]
        )
    with ImageFile(path, base=before * BLOCK) as found:
        assert found.uuid == NEW and found.volume(name="Data").inode(FILE).uid == 501


@pytest.mark.parametrize(
    ("number", "offset", "data", "seal", "why"),
    [
        (2, 200, b"\1", False, "block 2 has a wrong checksum"),
        (2, 0x48, b"\7", True, "block 2 is the superblock of another container"),
        (2, 0x510, struct.pack("<QQ", 9, 1), True, "keybag"),
        (0, 0x510, struct.pack("<QQ", 9, 1), True, "keybag"),
    ],
)
def test_a_container_that_is_not_understood_keeps_its_uuid(
    image: Path, number: int, offset: int, data: bytes, seal: bool, why: str
) -> None:
    rewrite(image, number, offset, data, seal=seal)
    before = image.read_bytes()
    with ImageFile(image, writable=True) as found, pytest.raises(ApfsError, match=why):
        found.set_uuid(NEW)
    assert image.read_bytes() == before


def test_a_container_without_a_checkpoint_keeps_its_uuid(image: Path) -> None:
    for number in (1, 2):
        rewrite(image, number, 32, b"\0\0\0\0")
    before = image.read_bytes()
    with ImageFile(image, writable=True) as found, pytest.raises(ApfsError, match="no superblock"):
        found.set_uuid(NEW)
    assert image.read_bytes() == before


def test_a_volume_takes_a_new_uuid_unless_it_is_encrypted(tmp_path: Path) -> None:
    path = tmp_path / "container"
    path.write_bytes(container())
    old = blocks_of(path)
    with ImageFile(path, writable=True) as found:
        volume = found.volume(name="Data")
        volume.set_uuid(NEW)
        assert volume.uuid == NEW
    new = blocks_of(path)
    assert [n for n in range(len(old)) if old[n] != new[n]] == [5]
    assert new[5][0xF0:0x100] == bytes(range(1, 17))
    assert new[5][8:0xF0] + new[5][0x100:] == old[5][8:0xF0] + old[5][0x100:]
    path.write_bytes(container(encrypted=True))
    before = path.read_bytes()
    with ImageFile(path, writable=True) as found, pytest.raises(ApfsError, match="encrypted"):
        found.volume(name="Data").set_uuid(NEW)
    assert path.read_bytes() == before


def test_two_disks_of_one_image_are_not_twins(tmp_path: Path) -> None:
    from tools.installer import rootfs

    seen = {str(VOLUME_ID).upper()}
    for name in ("one", "two"):
        path = tmp_path / name
        path.write_bytes(container(volume_name=rootfs.SYSTEM))
        with ImageFile(path) as found:
            seen.add(found.uuid)
        own = rootfs.give_identity(path)
        with ImageFile(path) as found:
            assert own == (found.uuid, found.volume(name=rootfs.SYSTEM).uuid)
        seen.update(own)
    assert len(seen) == 2 + 4  # Apple's two, and two for each disk


@pytest.mark.parametrize("place", [0, 1])
def test_an_image_that_lost_its_identity_is_not_written(tmp_path: Path, place: int) -> None:
    """``diskutil`` had the image in its hands between the two."""
    from tools.installer import rootfs
    from tools.installer.common import InstallError

    path = tmp_path / "container"
    path.write_bytes(container(volume_name=rootfs.SYSTEM))
    own = list(rootfs.give_identity(path))
    own[place] = NEW
    before = path.read_bytes()
    with pytest.raises(InstallError, match="identity"):
        rootfs._write_what_root_writes(path, {}, {}, NEW, (own[0], own[1]))
    assert path.read_bytes() == before


@pytest.mark.skipif(
    sys.platform != "darwin" or not os.environ.get("INSTALLER_APPLE_TOOLS"),
    reason="attaches disk images: INSTALLER_APPLE_TOOLS=1 on a Mac",
)
def test_apple_s_own_tools_agree(tmp_path: Path) -> None:
    """The container iSC as the installer makes it, and a tree of files with other owners."""
    from tools.installer import rootfs
    from tools.installer.diskimage import Attached
    from tools.installer.filetree import Tree

    path = tmp_path / "isc.img"
    rootfs.make_isc(path)  # fsck_apfs is run inside
    with Attached(path) as disk:
        roles = {volume["Name"]: volume["Roles"] for volume in disk.volumes()}
        assert roles == {"xART": ["xART"], "iSCPreboot": ["Preboot"], "Hardware": ["Hardware"]}
        tree = Tree(disk.mount(disk.volume("Hardware"), tmp_path / "mounted"))
        tree.add_file("/a/b/c", b"hello", mode=0o600, flags=apfs.SF_RESTRICTED)
        tree.add_link("/a/link", "b/c")
        edits = tree.inode_edits()
    with ImageFile(path, writable=True) as found:
        found.volume(name="Hardware").edit_inodes(edits)
    rootfs.check_apfs(path)
    with ImageFile(path) as found:
        volume = found.volume(name="Hardware")
        assert volume.inode(volume.paths()["/a/b/c"]) == Inode(0, 0, 0o100600, apfs.SF_RESTRICTED)
