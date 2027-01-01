"""A tree copied from a volume macOS made, two ways: mounted (``filetree.Tree``, as on a Mac)
and offline (``offline.OfflineTree`` over the reader, as elsewhere). Both containers are mounted
again, ``-nobrowse``, and compared path by path with the source: what was put in comes back.

The source is made with Apple's own tools in the test's temporary folder (``newfs_apfs``,
``ditto --hfsCompression``, ``chmod +a``, ``chflags``) and holds files of every kind the installer
carries. Every image is detached, also when a test fails. The tests that need no Mac run everywhere.
"""

from __future__ import annotations

import contextlib
import os
import stat
import subprocess
import sys
import time
from collections.abc import Iterator
from pathlib import Path

import pytest

from tests.test_installer_apfswrite import NOW, identity, opened, recount
from tools.installer import apfs, offline
from tools.installer.apfs import BLOCK, SF_RESTRICTED, ImageFile
from tools.installer.apfswrite import files, read, write
from tools.installer.apfswrite.files import IFDIR, IFREG, File, Stream
from tools.installer.apfswrite.write import ContainerWriter
from tools.installer.common import InstallError, make_room
from tools.installer.diskimage import Attached
from tools.installer.filetree import QUARANTINE, Tree

macos = pytest.mark.skipif(
    sys.platform != "darwin", reason="needs macOS's tools to make the source"
)
SIZE = 2 << 30  # the smallest container our writer makes
BIG = 10 * 10**9  # the sparse file's size
SMALL_XATTR = ("org.example.small", b"value")
BIG_XATTR = ("org.example.big", bytes(range(256)) * 40)  # 10,240 bytes: a stream
ACL = "everyone allow read"
WHEN = (1_600_000_000_123_456_789, 1_500_000_000_987_654_321)  # atime, mtime
PROVENANCE = "com.apple.provenance"  # what macOS adds to every file it writes


# ---- the source, by Apple's tools ----


def shell(*command: str) -> str:
    done = subprocess.run(command, capture_output=True, text=True)
    assert done.returncode == 0, f"{command}: {done.stdout} {done.stderr}"
    return done.stdout


@contextlib.contextmanager
def apple_volume(
    folder: Path, name: str, blocks: int = SIZE // BLOCK
) -> Iterator[tuple[Attached, Path, Path]]:
    """``(attached, mount point, image)``: a container ``newfs_apfs`` made, with one volume ``name``
    mounted ``-nobrowse``. Detached and unmounted on leaving, also when the test fails."""
    image = folder / f"{name.lower()}.img"
    with image.open("wb") as handle:
        make_room(handle, blocks * BLOCK)
    attached = Attached(image)
    with attached as disk:
        shell("newfs_apfs", "-v", name, f"/dev/{disk.whole}")
        for _ in range(40):  # diskutil sees a new container a moment after it was made
            try:
                disk.container()
                break
            except InstallError:
                time.sleep(0.5)
        yield disk, disk.mount(disk.volume(name), folder / f"{name.lower()}-mnt"), image


def make_source(mount: Path, folder: Path, *, ten_gb: bool = True) -> None:
    """Files of every kind on the mounted volume, as macOS stores them.

    ``ten_gb`` adds a sparse file of 10 GB. macOS's own copy (``copyfile``, which ``filetree.Tree``
    uses on a Mac) writes its zeros out: it fills a 2 GiB volume. The installer's template holds no
    such file, and the mounted way is not asked to carry one; the offline way keeps its holes.
    """
    tree = Tree(mount)

    def put(name: str, data: bytes, mode: int = 0o644) -> None:
        (mount / name).parent.mkdir(parents=True, exist_ok=True)
        (mount / name).write_bytes(data)
        (mount / name).chmod(mode)

    put("plain", b"hello world\n")
    put("empty", b"")
    put("dir/nested", b"deep", 0o700)
    put("é-nfc.txt", b"composed")
    put("e\u0301-nfd.txt", b"decomposed")
    put("🙂.txt", b"emoji")
    put("a" * 255, b"a name of 255 bytes")
    for size in (4095, 4096, 4097, 10_000):
        put(f"size{size}", (bytes(range(256)) * 400)[:size])
    os.link(mount / "plain", mount / "hard")  # a hard link
    os.symlink("dir/nested", mount / "link")  # a symbolic link
    (mount / "empty-folder").mkdir()
    if ten_gb:
        with open(mount / "sparse", "wb") as handle:  # a hole, a block, a hole, the end
            make_room(handle, BIG)
            handle.seek(5 << 30)
            handle.write(b"mark")
            handle.seek(BIG - 5)
            handle.write(b"tail!")
    with open(mount / "small-sparse", "wb") as handle:  # 1 GiB, with a hole in the middle
        make_room(handle, 1 << 30)
        handle.seek(1 << 29)
        handle.write(b"middle")
    origin = folder / "origin"  # compressed, as a download is stored
    origin.write_bytes(b"abc" * 100_000)
    shell("ditto", "--hfsCompression", str(origin), str(mount / "packed"))
    tree.mark("plain", *SMALL_XATTR)
    tree.mark("plain", *BIG_XATTR)
    tree.mark("link", "org.example.onalink", b"yes")  # a link carries attributes too
    shell("chmod", "+a", ACL, str(mount / "plain"))
    shell("chflags", "hidden", str(mount / "dir"))
    shell("chflags", "nodump", str(mount / "empty"))
    os.utime(mount / "plain", ns=WHEN, follow_symlinks=False)
    os.utime(mount / "link", ns=WHEN, follow_symlinks=False)


# ---- what a volume holds, path by path ----


def describe(root: Path, system: object) -> dict:
    """Everything about each path below ``root``: type, bits, flags, dates, attributes with their
    values, the access list, the content (or the stored form of a compressed file), the target of a
    link, and whether two paths are one inode."""
    found: dict[str, dict] = {}
    for here, dirs, names in os.walk(root, followlinks=False):
        for name in [*dirs, *names]:
            full = Path(here) / name
            guest = "/" + full.relative_to(root).as_posix()
            status = full.lstat()
            kind = stat.S_IFMT(status.st_mode)
            names_ = [n for n in system.names(str(full), 1) if n != PROVENANCE and n != QUARANTINE]
            entry: dict = {
                "type": kind,
                "bits": stat.S_IMODE(status.st_mode),
                "flags": status.st_flags & ~0x20 if kind != stat.S_IFREG else status.st_flags,
                "mtime": status.st_mtime_ns,
                "xattrs": {n: system.get(str(full), n) for n in names_},
                "acl": []
                if kind == stat.S_IFLNK
                else shell("ls", "-lde", str(full)).splitlines()[1:],
                "inode": status.st_ino,
            }
            if kind == stat.S_IFREG:
                entry["size"] = status.st_size
                if status.st_flags & 0x20:
                    entry["compressed"] = True
                elif status.st_size <= 10_000:
                    entry["content"] = full.read_bytes()
                else:  # a sparse file: its marks, not its zeros
                    with open(full, "rb") as handle:
                        marks = []
                        for at in (0, 5 << 30, 1 << 29, status.st_size - 5):
                            handle.seek(min(at, status.st_size))
                            marks.append(handle.read(6))
                    entry["marks"] = marks
            elif kind == stat.S_IFLNK:
                entry["target"] = os.readlink(full)
            elif kind == stat.S_IFDIR:
                entry["listing"] = sorted(p.name for p in full.iterdir())
            found[guest] = entry
    return found


def same_inode(found: dict, a: str, b: str) -> bool:
    return found[a]["inode"] == found[b]["inode"]


# ---- the two ways, on a Mac ----


@macos
def test_a_tree_copied_both_ways_gives_back_what_was_put_in(tmp_path: Path) -> None:
    source = tmp_path / "source"
    source.mkdir()
    second = tmp_path / "offline.img"
    with apple_volume(source, "Source") as (_disk, mount, image):
        make_source(mount, source, ten_gb=False)
        wanted = describe(mount, _system())
    # detached, the image holds everything; it is attached again read-only for the copies, as the
    # installer reads Apple's volumes (never one that is being written)
    with (
        apple_volume(tmp_path, "Data") as (disk, target, first),
        Attached(image, readonly=True) as attached,
        ImageFile(image) as container,
    ):
        source_volume = container.volume(name="Source")
        wanted_owners = owners_of(source_volume)
        mount = attached.mount(attached.volume("Source"), source / "again")
        # way one: mounted, as the installer does on a Mac
        tree = Tree(target)
        tree.copy_from(mount, source_volume.find_inode)
        edits = tree.inode_edits()
    with ImageFile(first, writable=True) as container:
        container.volume(name="Data").edit_inodes(edits)
    # way two: offline, through the reader, into our own container
    with second.open("w+b") as handle, image.open("rb") as reader:
        make_room(handle, SIZE)
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        tree = offline.OfflineTree(now=NOW)
        tree.copy_from((read.Container(reader).volume(name="Source"), read.ROOT_DIR))
        tree.write(writer, "Data", write.DATA)
        writer.finish()
    recount(second)
    assert_same_paths(wanted, first, "Data", wanted_owners)
    assert_same_paths(wanted, second, "Data", wanted_owners)


class _Reader:
    """The attributes of a path, through the calls of libSystem that ``filetree`` wraps."""

    def __init__(self) -> None:
        self._system = Tree(Path("/"))._system  # noqa: SLF001 -- the one wrapper there is
        self.lib = self._system.lib

    def names(self, path: str, options: int) -> list[str]:
        return self._system.names(path, options)

    def get(self, path: str, name: str) -> bytes:
        import ctypes

        raw = os.fsencode(path)
        size = self.lib.getxattr(raw, name.encode(), None, 0, 0, 1)
        assert size >= 0, (path, name)
        buffer = ctypes.create_string_buffer(size or 1)
        got = self.lib.getxattr(raw, name.encode(), buffer, size, 0, 1)
        assert got == size
        return buffer.raw[:got]


def _system() -> object:
    return _Reader()


def owners_of(volume: apfs.Volume) -> dict[str, tuple[int, int, int, int]]:
    """``{path: (uid, gid, mode, flags)}`` as the records say, not as a mount shows them."""
    inodes = dict(volume.inodes())
    return {
        path: (inodes[n].uid, inodes[n].gid, inodes[n].mode, inodes[n].flags)
        for path, n in volume.paths().items()
    }


def assert_same_paths(wanted: dict, image: Path, name: str, wanted_owners: dict) -> None:
    """The volume ``name`` of ``image``, mounted read-only, is the source path by path; its records
    say the same owners; and ``fsck_apfs -n`` has no complaint."""
    system = _system()
    with Attached(image, readonly=True) as disk:
        got = describe(disk.mount(disk.volume(name), image.parent / "again"), system)
        fsck = subprocess.run(
            ["fsck_apfs", "-n", f"/dev/r{disk.whole}"], capture_output=True, text=True
        )
    assert fsck.returncode == 0, fsck.stdout + fsck.stderr
    assert not [line for line in (fsck.stdout + fsck.stderr).splitlines() if complains(line)]
    for path, entry in wanted.items():
        assert path in got, (image.name, path)
        for key, value in entry.items():
            if key == "inode":
                continue
            if key == "mtime" and entry["type"] == stat.S_IFDIR:
                continue  # a folder's date changes with its last file: neither way keeps it
            if key == "blocks":
                continue  # the Mac way writes a hole's zeros (copyfile): the bytes are the same
            assert got[path][key] == value, (image.name, path, key, got[path][key], value)
    for a, b in (("/plain", "/hard"),):
        assert same_inode(wanted, a, b) == same_inode(got, a, b), image.name
    assert {p for p in got} == {p for p in wanted}
    with ImageFile(image) as container:
        assert owners_of(container.volume(name=name)) == wanted_owners


def complains(line: str) -> bool:
    return any(word in line.lower() for word in ("error", "invalid", "repair")) and "OK" not in line


@macos
def test_the_offline_way_never_reads_a_large_content_whole(tmp_path: Path) -> None:
    """A 10 GB sparse file and a compressed one are references to the image, streamed by the
    writer."""
    source = tmp_path / "source"
    source.mkdir()
    with apple_volume(source, "Source") as (_disk, mount, image):
        make_source(mount, source)  # with the 10 GB sparse file
    with image.open("rb") as reader:
        tree = offline.OfflineTree(now=NOW)
        tree.copy_from((read.Container(reader).volume(name="Source"), read.ROOT_DIR))
    sparse = _find(tree.root, "sparse")
    assert sparse.data is not None and sparse.data.extents is None
    assert all(isinstance(chunk, tuple) for _, chunk in sparse.data.chunks)  # type: ignore[union-attr]
    assert sparse.data.size == BIG
    # the holes are kept: 10 GB of size, and only the blocks around the two marks are copied
    lengths = [chunk[2] for _, chunk in sparse.data.chunks]  # type: ignore[union-attr]
    assert len(lengths) == 2 and sum(lengths) * 1000 < BIG
    packed = _find(tree.root, "packed")
    assert packed.bsd_flags & files.UF_COMPRESSED
    fork = packed.xattrs[files.FORK][1]
    assert isinstance(fork, Stream) and fork.extents is None
    assert _find(tree.root, "é-nfc.txt") is not _find(tree.root, "e\u0301-nfd.txt")


def _find(folder: File, name: str) -> File:
    assert folder.children is not None
    return folder.children[name.encode() + b"\0"][0]  # type: ignore[index]


# ---- everywhere: the offline tree ----


def test_names_that_differ_only_by_case_are_refused(tmp_path: Path) -> None:
    tree = offline.OfflineTree(now=NOW)
    tree.add_file("/Applications/Safari.app/Contents", b"a")
    with pytest.raises(InstallError, match="only by case"):
        tree.add_file("/Applications/SAFARI.app/Contents", b"b")
    with pytest.raises(InstallError, match="only by case"):
        tree.add_folder("/Applications/SAFARI.APP")
    # found as macOS would find it: by the hash of the name, not its spelling
    assert tree.read("/applications/safari.app/contents") == b"a"
    # a composed name over a decomposed one is the same entry too
    tree.add_file("/é.txt", b"one")
    with pytest.raises(InstallError, match="normal form"):
        tree.add_file("/e\u0301.txt", b"two")


def test_a_name_of_256_bytes_is_refused_and_255_is_not(tmp_path: Path) -> None:
    tree = offline.OfflineTree(now=NOW)
    tree.add_file("/" + "a" * 255, b"ok")
    with pytest.raises(InstallError, match="255"):
        tree.add_file("/" + "b" * 256, b"too long")


def test_a_name_in_another_normal_form_is_the_same_entry(tmp_path: Path) -> None:
    """APFS hashes the decomposed, case-folded name: on a volume of macOS, ``é`` and ``e\u0301``
    resolve to one file (seen: a create of the second wrote into the first). The tree refuses to
    make two, and finds either spelling as the one that is there."""
    tree = offline.OfflineTree(now=NOW)
    tree.add_file("/é.txt", b"composed")
    with pytest.raises(InstallError, match="normal form"):
        tree.add_file("/e\u0301.txt", b"decomposed")
    assert tree.read("/e\u0301.txt") == b"composed"


def test_a_file_replaces_a_file_but_not_a_folder_with_something_in_it(tmp_path: Path) -> None:
    tree = offline.OfflineTree(now=NOW)
    tree.add_file("/a", b"one")
    tree.add_file("/a", b"two")
    assert tree.read("/a") == b"two"
    tree.add_folder("/d")
    tree.add_file("/d/inside", b"x")
    with pytest.raises(InstallError, match="folder with something"):
        tree.add_file("/d", b"no")
    assert tree.read("/d/inside") == b"x"
    with pytest.raises(InstallError, match="not on the volume"):
        tree.read("/nothing")


def test_owners_flags_and_marks_are_written_in_the_records(tmp_path: Path) -> None:
    origin = tmp_path / "origin"
    origin.write_bytes(b"a file of the host")
    path = tmp_path / "image"
    with path.open("w+b") as handle:
        make_room(handle, SIZE)
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        tree = offline.OfflineTree(now=NOW)
        tree.add_folder("/private/var/db", uid=0, gid=0, mode=0o700)
        tree.add_file(
            "/private/var/db/x", b"secret", uid=501, gid=20, mode=0o600, flags=SF_RESTRICTED
        )
        tree.mark("/private/var/db/x", "com.apple.FinderInfo", bytes(32))
        tree.add_file("/from/a/path", origin, mode=0o755)  # a reference to a file of the host
        tree.add_link("/private/etc/localtime", "/var/db/timezone/zoneinfo/Etc/UTC")
        tree.write(writer, "Data", write.DATA)
        writer.finish()
    recount(path)
    with ImageFile(path) as ours:
        inodes = dict(ours.volume(name="Data").inodes())
        paths = ours.volume(name="Data").paths()
        assert inodes[paths["/private/var/db/x"]] == apfs.Inode(501, 20, 0o100600, SF_RESTRICTED)
        assert inodes[paths["/private/var/db"]] == apfs.Inode(0, 0, 0o40700, 0)
        assert inodes[paths["/private/etc/localtime"]].mode == 0o120755
    with opened(path) as container:  # the contents are read through the open image
        root = files.load(container.volumes[0])
        db = _find(_find(_find(root, "private"), "var"), "db")
        assert _find(db, "x").xattrs[b"com.apple.FinderInfo\0"] == (2, bytes(32))
        link = _find(_find(_find(root, "private"), "etc"), "localtime")
        target = link.xattrs[b"com.apple.fs.symlink\0"][1]
        assert target == b"/var/db/timezone/zoneinfo/Etc/UTC\0"
        by_path = _find(_find(_find(root, "from"), "a"), "path")
        assert by_path.contents() == b"a file of the host"


def test_copy_from_a_folder_of_an_image(tmp_path: Path) -> None:
    """``copy_from`` reads a folder of an image through the reader: contents, hard links, owners,
    flags and dates as they are, and ``add_flags`` on everything below."""
    source = tmp_path / "source"
    with source.open("w+b") as handle:
        make_room(handle, SIZE)
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        root = File(IFDIR | 0o755, now=NOW)
        template = File(IFDIR | 0o755, now=NOW)
        template.uid, template.gid = 501, 20
        root.children[b"Templates\0"] = (template, NOW)  # type: ignore[index]
        model = File(IFREG | 0o600, b"model", now=NOW)
        model.uid, model.gid, model.bsd_flags = 501, 20, SF_RESTRICTED
        template.children[b"model\0"] = (model, NOW)  # type: ignore[index]
        twin = File(IFDIR | 0o755, now=NOW)
        template.children[b"twin\0"] = (twin, NOW)  # type: ignore[index]
        twin.children[b"model\0"] = (model, NOW)  # type: ignore[index]  # a hard link
        writer.volume("System", write.SYSTEM, root)
        writer.finish()
    target = tmp_path / "target"
    with source.open("rb") as reader, target.open("w+b") as handle:
        make_room(handle, SIZE)
        volume = read.Container(reader).volume(name="System")
        tree = offline.OfflineTree(now=NOW)
        tree.add_folder("/Users")
        tree.copy_from((volume, volume.lookup("Templates")), to="/Users/marie", add_flags=0x40000)
        assert tree.copied == 2  # by entry, as filetree.Tree counts: the link is in two folders
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        tree.write(writer, "Data", write.DATA)
        writer.finish()
    recount(target)
    with opened(target) as container:  # the content is read through the open image
        got = files.load(container.volumes[0])
        marie = _find(_find(got, "Users"), "marie")
        assert (marie.uid, marie.gid) == (501, 20)
        model_again = _find(marie, "model")
        assert (model_again.uid, model_again.gid, model_again.mode) == (501, 20, 0o100600)
        assert model_again.bsd_flags == SF_RESTRICTED | 0x40000
        assert _find(_find(marie, "twin"), "model") is model_again  # still one inode
        assert model_again.contents() == b"model"


def test_copy_from_refuses_a_name_that_is_already_there(tmp_path: Path) -> None:
    source = tmp_path / "source"
    with source.open("w+b") as handle:
        make_room(handle, SIZE)
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        root = File(IFDIR | 0o755, now=NOW)
        root.children[b"file\0"] = (File(IFREG | 0o644, b"x", now=NOW), NOW)  # type: ignore[index]
        writer.volume("System", write.SYSTEM, root)
        writer.finish()
    with source.open("rb") as reader:
        volume = read.Container(reader).volume(name="System")
        tree = offline.OfflineTree(now=NOW)
        tree.add_file("/file", b"mine")
        with pytest.raises(InstallError, match="already"):
            tree.copy_from((volume, read.ROOT_DIR))


def test_the_tree_does_not_depend_on_the_host(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The same tree under another umask and another time zone gives the same bytes."""
    first, second = tmp_path / "one", tmp_path / "two"
    old = os.umask(0o077)
    try:
        _write_tree(first, tmp_path)
    finally:
        os.umask(old)
    monkeypatch.setenv("TZ", "Pacific/Auckland")
    _write_tree(second, tmp_path)
    assert first.read_bytes() == second.read_bytes()


def _write_tree(path: Path, folder: Path) -> None:
    origin = folder / "origin"
    origin.write_bytes(b"a file of the host")
    with path.open("w+b") as handle:
        make_room(handle, SIZE)
        writer = ContainerWriter(handle, 0, SIZE // BLOCK, identity=identity())
        tree = offline.OfflineTree(now=NOW)
        tree.add_folder("/a/b", mode=0o750)
        tree.add_file("/a/b/c", b"content", mode=0o640)
        tree.add_file("/a/d", origin)
        tree.add_link("/a/link", "b/c")
        tree.write(writer, "Data", write.DATA)
        writer.finish()


def test_the_modules_use_nothing_a_windows_or_a_mac_s_python_39_has_not() -> None:
    """No ``fcntl``, no ``os.pread``, no ``os.pwrite``, no ``mmap`` in what runs elsewhere."""
    package = Path(offline.__file__).parent
    for name in (
        "offline.py",
        "apfswrite/read.py",
        "apfswrite/write.py",
        "apfswrite/files.py",
        "apfswrite/tree.py",
    ):
        text = (package / name).read_text()
        for forbidden in ("import fcntl", "os.pread(", "os.pwrite(", "import mmap"):
            assert forbidden not in text, (name, forbidden)
