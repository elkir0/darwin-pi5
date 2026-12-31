"""The files of one volume held in memory, to be written into a container without macOS.

What :class:`tools.installer.filetree.Tree` does on a mounted volume, done on a tree of
:class:`tools.installer.apfswrite.files.File`: the same methods, for the installer's code that fills
Data and Preboot, so that it is written once and runs on a Mac (where the tree is a mounted volume)
and elsewhere (where it is this). The owner, the permission bits and the flags go into the records
directly: nothing has to be written afterwards as root.

A large content is never held whole: a file given by its path is a reference to it, and a tree
copied from an image holds references to the blocks of that image. Both are streamed by the writer.

The path of a volume is checked as it is added: two names that differ only by case are refused,
since macOS would take one for the other; so is a name of more than 255 bytes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

from tools.installer.apfs import Inode  # noqa: F401 -- the type the callers give
from tools.installer.apfswrite import files
from tools.installer.apfswrite.files import IFDIR, IFLNK, IFREG, File, Stream
from tools.installer.apfswrite.read import BLOCK, name_field
from tools.installer.apfswrite.write import ContainerWriter
from tools.installer.common import InstallError

SKIPPED_XATTRS = {b"com.apple.provenance\0", b"com.apple.quarantine\0"}  # as filetree.QUARANTINE
NAME_MAX = 255
Progress = Callable[[int, int], None]


def plain(guest: str) -> str:
    """/a//b/ -> /a/b; ``..`` and ``.`` are refused."""
    parts = [part for part in guest.split("/") if part]
    if ".." in parts or "." in parts:
        raise InstallError(f"{guest!r} is not a plain path of the volume")
    return "/" + "/".join(parts)


def name_hash(name: bytes) -> int:
    """The hash of a directory entry's key, without the length packed below it."""
    return name_field(name) >> 10


def _another_spelling(part: str, there: bytes) -> str:
    return (
        f"{part!r} differs from {there[:-1].decode()!r} only by case or by normal form: "
        "the volume would take one for the other"
    )


def _key(name: str) -> bytes:
    raw = name.encode("utf-8") + b"\0"
    if len(raw) > NAME_MAX + 1:
        raise InstallError(f"{name[:40]!r} is a name of {len(raw) - 1} bytes, 255 at the most")
    return raw


@dataclass
class OfflineTree:
    """The files of one volume in memory: ``root`` is its root folder."""

    now: int = 0
    copied: int = 0
    copied_bytes: int = 0
    progress: Progress | None = None
    root: File = field(init=False)

    def __post_init__(self) -> None:
        self.root = File(IFDIR | 0o755, now=self.now)
        self.root.bsd_flags |= files.UF_NODUMP  # as newfs_apfs writes the root of a volume

    # ---- finding one's way ----

    def _child(self, folder: File, part: str) -> tuple[File, bytes] | None:
        """(file, its name as the folder holds it) for ``part`` below ``folder``.

        A volume of macOS finds a directory entry by the hash of its name: the name decomposed,
        folded to lower case. So a name spelled in another case, or in another normal form, is
        the same entry, and is found here as it is there.
        """
        assert folder.children is not None
        key = _key(part)
        found = folder.children.get(key)
        if found is not None:
            return found[0], key
        wanted = name_hash(key)
        for other, (file, _) in folder.children.items():
            if name_hash(other) == wanted:  # the hash alone: the length is not part of it
                return file, other
        return None

    def _folder(self, guest: str, *, create: bool = True, strict: bool = False) -> File | None:
        """The folder at ``guest``, made with its parents if it is not there (or None then, when
        ``create`` is false). A parent that is a file is refused. With ``strict``, a component
        that is there in another spelling is refused too: that is for adding, where a name must
        be the one on the volume."""
        folder = self.root
        for part in [part for part in guest.split("/") if part]:
            found = self._child(folder, part)
            if found is None:
                if not create:
                    return None
                assert folder.children is not None
                folder.children[_key(part)] = (File(IFDIR | 0o755, now=self.now), self.now)
                found = folder.children[_key(part)]
            elif found[0].children is None:
                raise InstallError(f"/{part} is a file, not a folder")
            elif strict and found[1] != _key(part):
                raise InstallError(_another_spelling(part, found[1]))
            folder = found[0]
        return folder

    def _entry(self, guest: str) -> tuple[File, bytes, File] | None:
        """(file, its name, its folder) of a path that is there; None when it is not."""
        parts = [part for part in guest.split("/") if part]
        if not parts:
            return self.root, b"", self.root
        folder = self._folder("/" + "/".join(parts[:-1]), create=False)
        if folder is None:
            return None
        found = self._child(folder, parts[-1])
        return None if found is None else (found[0], found[1], folder)

    def path(self, guest: str) -> str:
        """The path of the volume, plain; here for the signature of ``filetree.Tree.path``."""
        return plain(guest)

    READ_WHOLE_MAX = 4 << 20  # what ``read`` may hold in memory at once

    def read(self, guest: str) -> bytes:
        """The content of a small file that is already there.

        The installer reads back what it wrote (a property list it is about to change). A file that
        is a reference to an image or to a file of the host is read through its source, in blocks,
        and kept: from then on it is held in memory, so the tree holds it only if it is small.
        """
        found = self._entry(guest)
        if found is None:
            raise InstallError(f"{guest} is not on the volume")
        file = found[0]
        if file.children is not None:
            raise InstallError(f"{guest} is a folder")
        if file.data is None:
            return b""
        stream = file.data
        if stream.chunks is None or any(
            not isinstance(source, bytes) for _, source in stream.chunks
        ):
            if stream.size > self.READ_WHOLE_MAX:
                raise InstallError(f"{guest} is too large to be read whole here")
            stream = file.data = Stream(stream.size, chunks=[(0, self._read_stream(stream))])
        return stream.read()

    def _read_stream(self, stream: Stream) -> bytes:
        """A referenced content, read block by block from its sources."""
        data = bytearray(stream.size + BLOCK)
        for offset, source in stream.chunks:  # type: ignore[union-attr]
            if isinstance(source, bytes):
                piece = source
            else:
                reader, first, length = source
                piece = bytearray()
                for block in range(-(-length // BLOCK)):
                    piece += reader.read(first + block, 1)
                piece = piece[:length]
            data[offset : offset + len(piece)] = piece
        return bytes(data[: stream.size])

    # ---- one file at a time ----

    def add_folder(
        self, guest: str, *, uid: int = 0, gid: int = 0, mode: int = 0o755, flags: int = 0
    ) -> None:
        """A folder, made if it is not there; owner, bits and flags are written either way. A
        name that is there in another spelling is refused."""
        parts = [part for part in guest.split("/") if part]
        folder = self._folder("/" + "/".join(parts[:-1]), strict=True)
        assert folder is not None and folder.children is not None
        found = self._child(folder, parts[-1])
        if found is None:
            key = _key(parts[-1])
            folder.children[key] = (File(IFDIR | 0o755, now=self.now), self.now)
            file: File = folder.children[key][0]
        else:
            file, key = found
            if key != _key(parts[-1]):
                raise InstallError(_another_spelling(parts[-1], key))
        if file.children is None:
            raise InstallError(f"{guest} is a file, not a folder")
        file.uid, file.gid, file.mode = uid, gid, IFDIR | mode
        file.bsd_flags = (file.bsd_flags & files.UF_COMPRESSED) | flags

    def add_file(
        self,
        guest: str,
        content: bytes | Path,
        *,
        uid: int = 0,
        gid: int = 0,
        mode: int = 0o644,
        flags: int = 0,
        xattrs: dict[str, bytes] | None = None,
    ) -> None:
        file = File(IFREG | mode, now=self.now)
        file.uid, file.gid, file.bsd_flags = uid, gid, flags
        if isinstance(content, Path):
            # a reference: the file is read when the volume is written, never whole here
            size = content.stat().st_size
            file.data = Stream(size, chunks=[(0, (_FileSource(content), 0, size))])
        else:
            file.data = Stream(len(content), chunks=[(0, bytes(content))]) if content else None
        for name, value in (xattrs or {}).items():
            file.xattrs[name.encode() + b"\0"] = (files.IN_RECORD, value)
        self._put(guest, file)

    def add_link(self, guest: str, destination: str) -> None:
        file = File(IFLNK | 0o755, now=self.now)
        file.xattrs[b"com.apple.fs.symlink\0"] = (files.IN_RECORD, destination.encode() + b"\0")
        self._put(guest, file)

    def mark(self, guest: str, name: str, value: bytes) -> None:
        found = self._entry(guest)
        if found is None:
            raise InstallError(f"{guest} is not on the volume")
        found[0].xattrs[name.encode() + b"\0"] = (files.IN_RECORD, bytes(value))

    def _put(self, guest: str, file: File) -> None:
        """Put ``file`` at ``guest`` in place of what is there.

        A folder with something in it is kept, and the caller is told. A name that is there in
        another spelling is refused: macOS would take one for the other.
        """
        parts = [part for part in guest.split("/") if part]
        folder = self._folder("/" + "/".join(parts[:-1]), strict=True)
        assert folder is not None and folder.children is not None
        found = self._child(folder, parts[-1])
        if found is not None:
            old, key = found
            if key != _key(parts[-1]):
                raise InstallError(_another_spelling(parts[-1], key))
            if old.children is not None and old.children:
                raise InstallError(f"{guest} is a folder with something in it")
            del folder.children[key]
        folder.children[_key(parts[-1])] = (file, self.now)

    # ---- a whole tree ----

    def copy_from(
        self,
        source: object,
        owners: object = None,
        *,
        to: str = "/",
        add_flags: int = 0,
    ) -> None:
        """Copy the content of a folder of an APFS image below ``to``.

        ``source`` is ``(volume, object id)`` as ``apfswrite.read`` gives them: a folder read
        through the reader, contents, hard links, symbolic links, compressed files as stored,
        sparse files, extended attributes, access lists, BSD flags, owners, modes and dates. A
        content is a reference to blocks of the image, streamed when the volume is written.
        ``owners`` is accepted for the signature of ``filetree.Tree.copy_from`` and not needed: the
        records of the image say who owns each file.
        """
        volume, oid = source  # type: ignore[misc]
        tree = files.load(volume, oid)
        base = plain(to)
        if base == "/":  # the content of the source becomes the root's, as filetree.Tree does
            # and the root takes the owner, the bits, the flags and the attributes of the source's
            root = self.root
            root.uid, root.gid, root.mode = tree.uid, tree.gid, tree.mode
            root.bsd_flags = tree.bsd_flags | add_flags
            root.times, root.xattrs, root.extra = tree.times, dict(tree.xattrs), list(tree.extra)
            self._merge(root, tree, add_flags)
            return
        target = self._folder(base)
        assert target is not None
        # the folder itself takes the owner, the bits and the flags of the source, with add_flags
        target.uid, target.gid = tree.uid, tree.gid
        target.mode, target.bsd_flags = tree.mode, tree.bsd_flags | add_flags
        target.times = tree.times
        target.xattrs = dict(tree.xattrs)
        self._merge(target, tree, add_flags)

    def _merge(self, into: File, tree: File, add_flags: int) -> None:
        """The children of ``tree`` below ``into``, each with ``add_flags``; what is there already
        is kept."""
        assert into.children is not None and tree.children is not None
        for name, (child, added) in tree.children.items():
            if name in into.children:
                if child.children is not None and into.children[name][0].children is not None:
                    self._merge(into.children[name][0], child, add_flags)
                    continue
                raise InstallError(f"/{name[:-1].decode()} is already on the volume")
            into.children[name] = (child, added)
            self._count(child, add_flags)

    def _count(self, file: File, add_flags: int) -> None:
        file.bsd_flags |= add_flags
        if file.children is not None:
            for child, _ in file.children.values():
                self._count(child, add_flags)
            return
        self.copied += 1
        self.copied_bytes += file.data.size if file.data else 0
        if self.progress is not None and self.copied % 500 == 0:
            self.progress(self.copied, self.copied_bytes)

    # ---- the whole volume ----

    def write(self, writer: ContainerWriter, name: str, role: int, **more: object) -> None:
        """The tree as a volume of the container being written."""
        writer.volume(name, role, self.root, **more)  # type: ignore[arg-type]

    def inode_edits(self) -> dict[int, Inode]:
        """Nothing to write afterwards: the owners are in the tree. Here for the signature."""
        return {}


class _FileSource:
    """A file of this computer as the writer reads a container: ``read(first block, count)``. The
    last block is short in the file and whole here, as a content of APFS always is."""

    def __init__(self, path: Path) -> None:
        self.path = path

    def read(self, first: int, count: int) -> bytes:
        with self.path.open("rb") as handle:
            handle.seek(first * BLOCK)
            data = handle.read(count * BLOCK)
        return data.ljust(count * BLOCK, b"\0")


__all__ = ["NAME_MAX", "OfflineTree", "plain"]
