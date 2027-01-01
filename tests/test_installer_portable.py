"""The two containers made without macOS's tools: ``make_isc`` and ``make_macos`` with
``DTV_INSTALL_PORTABLE=1``, against a small fake of the restore image.

The fake is built with our own writer from nothing of Apple's: a System volume with the template
Data is filled from and the files the installer reads, and a cryptex with a file. What comes out is
checked with ``verify.check_data``, with our reader, recounted block by block, and on a Mac with
``fsck_apfs -n`` and a mount. Nothing here opens the real restore image: that test is the
supervisor's (see the report for the command).
"""

from __future__ import annotations

import contextlib
import ctypes
import hashlib
import json
import os
import plistlib
import struct
import subprocess
import sys
import uuid
import zlib
from collections.abc import Iterator
from pathlib import Path

import pytest

from tests.test_installer_apfswrite import NOW, recount
from tests.test_installer_elsewhere import on_the_disk
from tests.test_launchdlist import fake_rootless_plist
from tools import launchdlist
from tools.installer import apfs, rootfs, verify
from tools.installer.apfs import BLOCK, SF_RESTRICTED, ImageFile
from tools.installer.apfswrite import files, isc, write
from tools.installer.apfswrite.files import IFDIR, IFREG, File
from tools.installer.apfswrite.write import ContainerWriter, Identity
from tools.installer.common import InstallError, make_room
from tools.installer.kernel import DiskIdentity
from tools.installer.media import Media
from tools.installer.offline import OfflineTree

macos = pytest.mark.skipif(sys.platform != "darwin", reason="fsck_apfs and hdiutil are macOS's")
SMALL = 2 << 30  # the fake images: the smallest container the writer makes
VERSION_PLIST = "System/Library/CoreServices/SystemVersion.plist"
VERSION = {"ProductVersion": "27.2.1", "ProductBuildVersion": "26B131"}
ROOT = Path(__file__).resolve().parents[1]
CHOICES = rootfs.Choices("marie", "Marie C", "a secret!", autologin=True, hostname="pi")
SIZE = 4 * 10**9  # make_macos wants 32 GB at the least; a small one is enough to prove the way


@contextlib.contextmanager
def portable() -> Iterator[None]:
    """Our writer makes the containers, with the date fixed."""
    old = os.environ.get("DTV_INSTALL_PORTABLE")
    os.environ["DTV_INSTALL_PORTABLE"] = "1"
    saved = rootfs._now
    rootfs._now = lambda: NOW  # noqa: SLF001 -- the one clock the portable way reads
    try:
        yield
    finally:
        rootfs._now = saved  # noqa: SLF001
        if old is None:
            os.environ.pop("DTV_INSTALL_PORTABLE")
        else:
            os.environ["DTV_INSTALL_PORTABLE"] = old


def identity(number: int) -> Identity:
    return Identity(uuid.UUID(int=number), uuid.UUID(int=number + 1), NOW)


def new_file(parent: File, name: str, data: bytes, mode: int = 0o644) -> File:
    file = File(IFREG | mode, data, now=NOW)
    parent.children[name.encode() + b"\0"] = (file, NOW)  # type: ignore[index]
    return file


def folder(parent: File, name: str, mode: int = IFDIR | 0o755) -> File:
    """The folder ``name`` below ``parent``, made if it is not there."""
    key = name.encode() + b"\0"
    assert parent.children is not None
    if key not in parent.children:
        parent.children[key] = (File(mode, now=NOW), NOW)
    found = parent.children[key][0]
    assert found.children is not None
    return found


def make_fake_media(where: Path) -> Media:
    """What ``media.opened`` gives, from images of our own making."""
    where.mkdir(parents=True, exist_ok=True)
    system = where / "os.dmg"
    with system.open("w+b") as handle:
        make_room(handle, SMALL)
        writer = ContainerWriter(handle, 0, SMALL // BLOCK, xid=9, identity=identity(7))
        root = File(IFDIR | 0o755, now=NOW)
        library = folder(folder(root, "System"), "Library")
        new_file(folder(library, "CoreServices"), "SystemVersion.plist", plistlib.dumps(VERSION))
        kext = folder(folder(folder(library, "Extensions"), "IOStorageFamily.kext"), "Contents")
        new_file(folder(kext, "Resources"), "Internal.icns", b"icns" + bytes(2000))
        plist, _ = fake_rootless_plist()
        new_file(folder(library, "Sandbox"), launchdlist.PATH.rsplit("/", 1)[1], plist)
        data = folder(folder(library, "Templates"), "Data")
        nodes = folder(folder(folder(data, "private"), "var"), "db")
        # as Apple's template has it: the node is 0600 (tools/rootimage/datatemplate.py)
        default = folder(folder(folder(nodes, "dslocal"), "nodes"), "Default", IFDIR | 0o600)
        users = folder(default, "users", IFDIR | 0o755)
        new_file(  # Apple's records are 0600 too (verify asks it of root.plist)
            users,
            "root.plist",
            plistlib.dumps({"name": "root", "uid": 0, "gid": 0, "password": "*"}),
            0o600,
        )
        groups = folder(default, "groups", IFDIR | 0o755)
        admin = {"name": "admin", "gid": 80, "users": ["root"], "groupmembers": ["AAAA"]}
        new_file(groups, "admin.plist", plistlib.dumps(admin), 0o600)
        var = folder(folder(data, "private"), "var")
        new_file(var, "db-placeholder", b"")
        var_db = folder(var, "db")
        new_file(var_db, ".AppleSetupDone", b"")
        libexec = folder(folder(folder(data, "usr"), "local"), "libexec")
        folder(libexec, "dtv")
        placeholder = new_file(data, "Applications-placeholder", b"")
        placeholder.uid, placeholder.gid = 501, 20
        writer.volume(rootfs.SYSTEM, write.SYSTEM, root, volume_id=identity(7).volume("System"))
        writer.finish()
    cryptex = where / "system-cryptex.dmg"
    with cryptex.open("w+b") as handle:
        make_room(handle, SMALL)
        writer = ContainerWriter(handle, 0, SMALL // BLOCK, identity=identity(9))
        root = File(IFDIR | 0o755, now=NOW)  # the root is what Preboot grafts under /Cryptexes/OS
        new_file(folder(root, "System"), "a-file", b"in the cryptex" * 100)
        writer.volume("SystemOS", write.SYSTEM, root)
        writer.finish()
    return Media(system, cryptex, None, where / "kernel-collection.bin", ())


def make_kit(where: Path) -> Path:
    """A kit of the installer: the files ``verify.DATA_FILES`` looks for, and the lab's property
    lists the settings copy; nothing of Apple's."""
    listed = [path for path, *_ in verify.DATA_FILES if not path.startswith("/private/var/db/")]
    for path, _uid, _gid, mode, _flags in verify.DATA_FILES:
        if path not in listed:
            continue
        file = where / "guest" / path.lstrip("/")
        file.parent.mkdir(parents=True, exist_ok=True)
        if any(other.startswith(path + "/") for other in listed):  # a folder of the list
            file.mkdir(exist_ok=True)
            continue
        file.write_bytes(b"#!/bin/sh\nexit 0\n" if path.endswith(("dtv-wifi", "helper")) else b"x")
        file.chmod(mode)
    services = where / "guest" / rootfs.LIBEXEC.lstrip("/") / "services.tsv"
    services.parent.mkdir(parents=True, exist_ok=True)
    services.write_text((ROOT / "tools/guest-update/services.tsv").read_text())
    lab = where / "configs" / "macos-27" / "lab"
    preferences = lab / "prefs" / "Library" / "Preferences"
    preferences.mkdir(parents=True, exist_ok=True)
    (preferences / "com.example.lab.plist").write_bytes(plistlib.dumps({"lab": True}))
    (lab / "loginwindow.plist").write_bytes(plistlib.dumps({"AutoLoginUser": "marie"}))
    files = [path for path in sorted((where / "guest").rglob("*")) if path.is_file()]
    modes = {f"guest{path}": mode for path, _uid, _gid, mode, _flags in verify.DATA_FILES}
    names = [path.relative_to(where).as_posix() for path in files]
    listed_files = [{"path": name, "mode": f"{modes.get(name, 0o644):o}"} for name in names]
    (where / "MANIFEST.json").write_text(json.dumps({"files": listed_files}))
    return where


def test_the_mode_of_a_program_is_the_manifests(tmp_path: Path) -> None:
    """Windows has no such bit, and a kit unpacked by some programs of Linux has lost it."""
    kit = make_kit(tmp_path)
    before = rootfs._kit_modes(kit)
    for path in (kit / "guest").rglob("*"):
        path.chmod(0o755 if path.is_dir() else 0o666)
    stranger = kit / "guest/Library/GPUBundles/._DtvMetal.bundle"  # a Mac's copy leaves such files
    stranger.parent.mkdir(parents=True, exist_ok=True)
    stranger.write_bytes(b"not ours")
    tree = OfflineTree()
    rootfs.add_kit_files(tree, kit)
    assert tree._entry("/Library/GPUBundles/._DtvMetal.bundle") is None
    programs = [path for path, mode in before.items() if mode == 0o755]
    assert programs
    for path, mode in before.items():
        found = tree._entry(path.removeprefix("guest"))
        assert found is not None and found[0].mode & 0o7777 == mode, path


def make_macos(
    media: Media,
    out: Path,
    who: Identity,
    kit: Path | None = None,
    salt: bytes | None = None,
    launchd_list: Path | None = None,
) -> DiskIdentity:
    kit = kit or make_kit(out.parent / "kit")
    with portable(), pytest.MonkeyPatch.context() as patched:
        patched.setattr(rootfs, "need_free", lambda *_: None)  # a sparse file
        patched.setattr(rootfs, "SMALLEST", SIZE - BLOCK)  # make_macos rounds the size down
        return rootfs.make_macos(
            kit,
            media,
            out,
            size=SIZE,
            choices=CHOICES,
            launchd_list=launchd_list,
            identity=who,
            salt=salt,
        )


# ---- iSC ----


def test_the_isc_by_our_writer(tmp_path: Path) -> None:
    out = tmp_path / "isc.img"
    with portable():
        rootfs.make_isc(out)
    assert out.stat().st_size == rootfs.ISC_SIZE
    recount(out)
    with ImageFile(out) as ours:
        assert {v.name: v.role for v in ours.volumes()} == dict(isc.VOLUMES)


def test_the_isc_is_the_same_for_the_same_identity(tmp_path: Path) -> None:
    one, two = tmp_path / "one", tmp_path / "two"
    for out in (one, two):
        with portable():
            rootfs.make_isc(out, identity=identity(3))
    assert one.read_bytes() == two.read_bytes()


# ---- macOS ----


def test_make_macos_by_our_writer_against_a_fake_media(tmp_path: Path) -> None:
    media = make_fake_media(tmp_path / "media")
    out = tmp_path / "macos.img"
    disk = make_macos(media, out, identity(3))
    assert isinstance(disk, DiskIdentity)
    assert out.stat().st_size == SIZE - SIZE % BLOCK  # rounded down to a block, as on a Mac
    assert on_the_disk(out) < 4 * SMALL  # the free space stayed a hole
    recount(out)
    with ImageFile(out) as ours:
        volumes = {v.name: v for v in ours.volumes()}
        assert set(volumes) == {rootfs.SYSTEM, rootfs.DATA, rootfs.PREBOOT, rootfs.VM}
        assert volumes[rootfs.SYSTEM].role == apfs.ROLE_SYSTEM
        assert volumes[rootfs.DATA].role == apfs.ROLE_DATA
        assert volumes[rootfs.PREBOOT].role == apfs.ROLE_PREBOOT
        assert volumes[rootfs.VM].role == apfs.ROLE_VM
        system, data, preboot = (
            volumes[rootfs.SYSTEM],
            volumes[rootfs.DATA],
            volumes[rootfs.PREBOOT],
        )
        assert (system.group, data.group) == (disk.group, disk.group)
        assert (system.uuid, preboot.uuid) == (disk.system, disk.preboot)
        assert system.uuid != "7" * 8 and data.uuid == disk.group  # not Apple's own
        messages: list[str] = []
        verify.check_data(data, messages.append)
    assert any(line.startswith("Data:") for line in messages), messages


def test_the_container_has_the_account_the_kit_and_the_cryptexes(tmp_path: Path) -> None:
    media = make_fake_media(tmp_path / "media")
    out = tmp_path / "macos.img"
    disk = make_macos(media, out, identity(3))
    with ImageFile(out) as ours:
        data = ours.volume(name=rootfs.DATA).paths()
        preboot = ours.volume(name=rootfs.PREBOOT).paths()
        inodes = dict(ours.volume(name=rootfs.DATA).inodes())
    assert "/.VolumeIcon.icns" in data
    assert "/Users/marie/Library/Preferences/com.apple.dock.plist" in data
    assert "/private/var/db/dslocal/nodes/Default/users/marie.plist" in data
    assert "/usr/local/libexec/dtv/firstboot.conf" in data
    assert inodes[data["/Users/marie"]].uid == 501
    assert inodes[data["/private/var/db/dslocal/nodes/Default"]].mode & 0o777 == 0o600
    assert inodes[data["/Library/GPUBundles"]].flags & SF_RESTRICTED
    assert inodes[data["/Library/GPUBundles/DtvMetal.bundle"]].flags & SF_RESTRICTED
    # Preboot: the folder of the Data volume's UUID, and the cryptex under /Cryptexes
    cryptex_file = "/Cryptexes/OS/System/a-file"
    assert cryptex_file in preboot, sorted(preboot)[:8]
    assert f"/{disk.group}" in preboot, sorted(preboot)[:8]  # the folder, in upper case


def test_the_fake_system_volume_is_left_as_it_was(tmp_path: Path) -> None:
    media = make_fake_media(tmp_path / "media")
    before = digest(media.system)
    make_macos(media, tmp_path / "macos.img", identity(3))
    assert digest(media.system) == before


def test_the_same_media_and_identity_give_the_same_container(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The same media, identity and date give the same bytes, byte for byte.

    One thing in the container is an input of its own: the salt of the account's password, 32
    random bytes of ``os.urandom`` (as it must be: a disk is salted afresh). It is pinned here,
    which is what proves that nothing else depends on the clock, the host or a random draw.
    """
    media = make_fake_media(tmp_path / "media")
    one, two, three = (tmp_path / f"{name}.img" for name in ("one", "two", "three"))
    make_macos(media, one, identity(3), salt=bytes(range(32)))
    make_macos(media, two, identity(3), salt=bytes(range(32)))
    assert digest(one) == digest(two)  # streamed: 4 GB each, compared by their SHA-256
    make_macos(media, three, identity(4), salt=bytes(range(32)))
    assert digest(three) != digest(one)


# ---- on a Mac ----


@macos
def test_fsck_apfs_says_ok_of_both(tmp_path: Path) -> None:
    from tools.installer.diskimage import Attached

    media = make_fake_media(tmp_path / "media")
    isc_image, macos_image = tmp_path / "isc.img", tmp_path / "macos.img"
    with portable():
        rootfs.make_isc(isc_image)
    make_macos(media, macos_image, identity(3))
    for image in (isc_image, macos_image):
        with Attached(image, readonly=True) as disk:
            done = subprocess.run(
                ["fsck_apfs", "-n", f"/dev/r{disk.whole}"], capture_output=True, text=True
            )
        text = done.stdout + done.stderr
        assert done.returncode == 0, text
        assert not [line for line in text.splitlines() if _bad(line)], text


@macos
def test_macos_mounts_the_volumes_and_reads_the_files_back(tmp_path: Path) -> None:
    """System and Data as macOS mounts them: the volumes are found, the files read back."""
    from tools.installer.diskimage import Attached

    media = make_fake_media(tmp_path / "media")
    out = tmp_path / "macos.img"
    make_macos(media, out, identity(3))
    with Attached(out, readonly=True) as disk:
        names = {v["Name"]: v["DeviceIdentifier"] for v in disk.volumes()}
        assert set(names) == {rootfs.SYSTEM, rootfs.DATA, rootfs.PREBOOT, rootfs.VM}
        data = disk.mount(names[rootfs.DATA], tmp_path / "data")
        assert (data / ".VolumeIcon.icns").read_bytes() == b"icns" + bytes(2000)
        firstboot = data / "usr/local/libexec/dtv/firstboot.conf"
        assert "hostname=pi" in firstboot.read_text()
        system = disk.mount(names[rootfs.SYSTEM], tmp_path / "system")
        assert (system / VERSION_PLIST).is_file()
        preboot = disk.mount(names[rootfs.PREBOOT], tmp_path / "preboot")
        found = [p for p in preboot.rglob("a-file")]
        assert len(found) == 1 and found[0].read_bytes() == b"in the cryptex" * 100


def digest(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as handle:
        while chunk := handle.read(8 << 20):
            hasher.update(chunk)
    return hasher.hexdigest()


def _bad(line: str) -> bool:
    return any(word in line.lower() for word in ("error", "invalid", "repair")) and "OK" not in line


def test_launchds_list_is_left_beside_the_volume(tmp_path: Path) -> None:
    """It is made in a folder that goes away: a first version was lost with it, without a word."""
    out = tmp_path / "launchd-list.plist"
    make_macos(
        make_fake_media(tmp_path / "media"), tmp_path / "macos.img", identity(3), launchd_list=out
    )
    assert plistlib.loads(out.read_bytes())


# ---- the files that macOS keeps compressed ----


def _compressed(kind: int, content: bytes, fork: bytes | None, inline: bytes = b"") -> File:
    header = struct.pack("<4sIQ", b"fpmc", kind, len(content)) + inline
    file = File(IFREG | 0o644, now=0)
    file.bsd_flags = files.UF_COMPRESSED
    file.xattrs[files.COMPRESSION] = (files.IN_RECORD, header)
    if fork is not None:
        stream = files.Stream(len(fork), chunks=[(0, fork)])
        file.xattrs[files.FORK] = (files.IN_STREAM, stream)
    return file


def _in_pieces(pieces: list[bytes]) -> bytes:
    places = [4 * (len(pieces) + 1)]
    for piece in pieces:
        places.append(places[-1] + len(piece))
    return struct.pack(f"<{len(places)}I", *places) + b"".join(pieces)


CONTENT = bytes(range(251)) * 600  # three pieces, the last one short


def _cut(content: bytes) -> list[bytes]:
    return [content[at : at + files.PIECE] for at in range(0, len(content), files.PIECE)]


@pytest.mark.parametrize("kind", [8, 12])
def test_a_file_in_stored_pieces_is_read(kind: int) -> None:
    mark = b"\x06" if kind == 8 else b"\xff"
    fork = _in_pieces([mark + piece for piece in _cut(CONTENT)])
    assert _compressed(kind, CONTENT, fork).contents() == CONTENT


def test_a_small_file_beside_its_header_is_read() -> None:
    assert _compressed(9, b"small", None, b"\xcc" + b"small").contents() == b"small"
    packed = zlib.compress(CONTENT[:5000])
    assert _compressed(3, CONTENT[:5000], None, packed).contents() == CONTENT[:5000]


@pytest.mark.skipif(sys.platform != "darwin", reason="Apple's library packs the pieces")
def test_the_pieces_that_apples_library_packs_are_read() -> None:
    library = ctypes.CDLL("/usr/lib/libcompression.dylib")
    library.compression_encode_buffer.restype = ctypes.c_size_t
    pieces = []
    for piece in _cut(CONTENT):
        room = ctypes.create_string_buffer(1 << 17)
        size = ctypes.c_size_t(1 << 17)
        length = ctypes.c_size_t(len(piece))
        got = library.compression_encode_buffer(room, size, piece, length, None, 0x900)
        pieces.append(room.raw[:got])
    assert _compressed(8, CONTENT, _in_pieces(pieces)).contents() == CONTENT


def test_a_damaged_or_unknown_file_is_refused_and_not_guessed() -> None:
    fork = _in_pieces([b"\x06" + piece for piece in _cut(CONTENT)])
    for wrong in (fork[:-1], b"\0" * 8 + fork[8:], struct.pack("<I", 99) + fork[4:]):
        with pytest.raises(InstallError):
            _compressed(8, CONTENT, wrong).contents()
    with pytest.raises(InstallError, match="kind 14"):
        _compressed(14, CONTENT, fork).contents()
    with pytest.raises(InstallError):
        _compressed(9, b"small", None, b"\xccsmal").contents()
