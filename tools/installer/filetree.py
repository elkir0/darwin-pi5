"""Fill a mounted volume with files as a plain user, and remember who must own them.

On a volume that a user mounted, macOS ignores owners and refuses the flags of the super-user. So
the files are written with what the user may write (content, compression, extended attributes,
access lists, dates), and what only root may write is kept in :class:`Tree`: owner, group,
permission bits and flags of each path. ``tools.installer.apfs`` writes them in the image once it
is detached.

The content of a file that APFS keeps compressed is copied as it is stored: reading it back
uncompressed would take five times the room. ``ditto`` does the same but gives up on each folder
whose ``restricted`` flag it cannot set, with all that is below it.

macOS only (``libSystem`` through ``ctypes``).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import ctypes
import os
import shutil
import stat
from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Protocol

from tools.installer.apfs import SF_RESTRICTED, UF_COMPRESSED, Inode, InodeEdit
from tools.installer.common import InstallError

XATTR_NOFOLLOW, XATTR_SHOWCOMPRESSION = 0x1, 0x20
COPYFILE_ACL, COPYFILE_NOFOLLOW = 1 << 0, (1 << 18) | (1 << 19)
DECMPFS, RESOURCE_FORK = "com.apple.decmpfs", "com.apple.ResourceFork"
QUARANTINE = "com.apple.quarantine"
SKIPPED_XATTRS = {"com.apple.provenance", QUARANTINE, DECMPFS}
XATTR_CHUNK = 8 << 20


class Owners(Protocol):
    """An inode number -> its record in the image; None for what the image does not have."""

    def __call__(self, number: int) -> Inode | None: ...


class _System:
    """The calls of libSystem that Python's ``os`` does not have on macOS."""

    def __init__(self) -> None:
        self.lib = ctypes.CDLL(None, use_errno=True)
        size, ssize, text = ctypes.c_size_t, ctypes.c_ssize_t, ctypes.c_char_p
        raw, word, number = ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int
        self.lib.getxattr.argtypes = [text, text, raw, size, word, number]
        self.lib.getxattr.restype = ssize
        self.lib.setxattr.argtypes = [text, text, raw, size, word, number]
        self.lib.removexattr.argtypes = [text, text, number]
        self.lib.listxattr.argtypes = [text, raw, size, number]
        self.lib.listxattr.restype = ssize
        self.lib.copyfile.argtypes = [text, text, raw, word]

    def _check(self, result: int, path: str, what: str) -> int:
        if result < 0:
            code = ctypes.get_errno()
            raise OSError(code, f"{what}: {os.strerror(code)}", path)
        return result

    def names(self, path: str, options: int) -> list[str]:
        raw = os.fsencode(path)
        size = self._check(self.lib.listxattr(raw, None, 0, options), path, "listxattr")
        if size == 0:
            return []
        buffer = ctypes.create_string_buffer(size)
        size = self._check(self.lib.listxattr(raw, buffer, size, options), path, "listxattr")
        return [name.decode() for name in buffer.raw[:size].split(b"\0") if name]

    def copy_xattr(self, source: str, target: str, name: str, options: int) -> None:
        raw, key = os.fsencode(source), name.encode()
        total = self._check(
            self.lib.getxattr(raw, key, None, 0, 0, options), source, f"getxattr {name}"
        )
        if name != RESOURCE_FORK:
            buffer = ctypes.create_string_buffer(total or 1)
            size = self.lib.getxattr(raw, key, buffer, total, 0, options)
            self._check(size, source, f"getxattr {name}")
            self.set_xattr(target, name, buffer.raw[:size], options)
            return
        for position in range(0, total, XATTR_CHUNK):
            size = min(XATTR_CHUNK, total - position)
            buffer = ctypes.create_string_buffer(size)
            size = self.lib.getxattr(raw, key, buffer, size, position, options)
            self._check(size, source, f"getxattr {name}")
            self.set_xattr(target, name, buffer.raw[:size], options, position)

    def set_xattr(
        self, path: str, name: str, value: bytes, options: int = XATTR_NOFOLLOW, position: int = 0
    ) -> None:
        result = self.lib.setxattr(
            os.fsencode(path), name.encode(), value, len(value), position, options
        )
        self._check(result, path, f"setxattr {name}")

    def drop_xattr(self, target: str, name: str) -> None:
        """Take an attribute off, if it is there."""
        if name in self.names(target, XATTR_NOFOLLOW):
            result = self.lib.removexattr(os.fsencode(target), name.encode(), XATTR_NOFOLLOW)
            self._check(result, target, f"removexattr {name}")

    def copy_acl(self, source: str, target: str) -> None:
        result = self.lib.copyfile(
            os.fsencode(source), os.fsencode(target), None, COPYFILE_ACL | COPYFILE_NOFOLLOW
        )
        self._check(result, target, "copy of the access list")


@dataclass
class Tree:
    """The files of one volume: ``root`` is where it is mounted, ``edits`` what root must own."""

    root: Path
    edits: dict[str, InodeEdit] = field(default_factory=dict)
    copied: int = 0
    copied_bytes: int = 0
    progress: Callable[[int, int], None] | None = None

    def __post_init__(self) -> None:
        self._system = _System()

    def path(self, guest: str) -> str:
        """The place on the Mac of a path of the volume; one that leaves the volume is refused."""
        parts = [part for part in guest.split("/") if part]
        if ".." in parts or "." in parts:
            raise InstallError(f"{guest!r} is not a plain path of the volume")
        return os.path.join(self.root, *parts)

    def read(self, guest: str) -> bytes:
        """The content of a file that is already there (the installer reads back what it wrote)."""
        return Path(self.path(guest)).read_bytes()

    def _copy_data(self, source: str | Path, target: str) -> None:
        """The content, without the mark of a download.

        copyfile(3) carries that mark over whatever it is asked, and every file of an application or
        a kit that a browser took has it. launchd refuses a job whose file is marked: the disk
        starts, and nothing of ours runs in it.
        """
        shutil.copyfile(source, target)
        self._system.drop_xattr(target, QUARANTINE)

    # ---- one file at a time ----

    def _parents(self, guest: str) -> None:
        parts = [part for part in guest.split("/") if part][:-1]
        for count in range(1, len(parts) + 1):
            parent = "/" + "/".join(parts[:count])
            if not os.path.lexists(self.path(parent)):
                self.add_folder(parent)

    def add_folder(
        self, guest: str, *, uid: int = 0, gid: int = 0, mode: int = 0o755, flags: int = 0
    ) -> None:
        """A folder, made if it is not there; owner, bits and flags are written either way."""
        self._parents(guest)
        os.makedirs(self.path(guest), exist_ok=True)
        self.edits[_plain(guest)] = InodeEdit(uid, gid, mode, flags)

    def add_file(
        self,
        guest: str,
        content: bytes | Path,
        *,
        uid: int = 0,
        gid: int = 0,
        mode: int = 0o644,
        flags: int = 0,
        xattrs: Mapping[str, bytes] | None = None,
    ) -> None:
        self._parents(guest)
        target = self.path(guest)
        if os.path.lexists(target):
            os.unlink(target)
        if isinstance(content, Path):
            self._copy_data(content, target)
        else:
            Path(target).write_bytes(content)
        for name, value in (xattrs or {}).items():
            self._system.set_xattr(target, name, value)
        self.edits[_plain(guest)] = InodeEdit(uid, gid, mode, flags)

    def add_link(self, guest: str, destination: str) -> None:
        self._parents(guest)
        target = self.path(guest)
        if os.path.lexists(target):
            os.unlink(target)
        os.symlink(destination, target)
        self.edits[_plain(guest)] = InodeEdit(0, 0, 0o755, 0)

    def mark(self, guest: str, name: str, value: bytes) -> None:
        self._system.set_xattr(self.path(guest), name, value)

    # ---- a whole tree ----

    def copy_from(self, source: Path, owners: Owners, *, to: str = "/", add_flags: int = 0) -> None:
        """Copy the content of the folder ``source`` below ``to``, each entry with its owner.

        ``source`` is on a volume that is ours to spoil (an attached image with a shadow file):
        a folder that its owner alone may read is opened to him there, for macOS takes the user of
        the Mac for the owner of every file of the volume. ``owners`` gives the real owner of an
        inode.
        """
        links: dict[int, str] = {}
        base = _plain(to)
        waiting = [(os.fspath(source), base)]
        while waiting:
            folder, guest = waiting.pop()
            status = os.lstat(folder)
            owner = owners(status.st_ino)
            if owner is None:  # made by the Mac when it mounted the volume (.fseventsd)
                continue
            if status.st_mode & 0o500 != 0o500:
                os.chmod(folder, stat.S_IMODE(status.st_mode) | 0o700)
            target = self.path(guest)
            os.makedirs(target, exist_ok=True)
            self._finish(folder, target, guest, status, owner, add_flags)
            with os.scandir(folder) as entries:
                for entry in entries:
                    child = f"{guest.rstrip('/')}/{entry.name}"
                    if entry.is_dir(follow_symlinks=False):
                        waiting.append((entry.path, child))
                    else:
                        self._copy_one(entry.path, child, links, owners, add_flags)

    def _copy_one(
        self, source: str, guest: str, links: dict[int, str], owners: Owners, add_flags: int
    ) -> None:
        status = os.lstat(source)
        owner = owners(status.st_ino)
        if owner is None:
            return
        target = self.path(guest)
        if os.path.lexists(target):
            os.unlink(target)
        if status.st_nlink > 1 and status.st_ino in links:
            os.link(links[status.st_ino], target)
            return
        if stat.S_ISLNK(status.st_mode):
            os.symlink(os.readlink(source), target)
        elif stat.S_ISREG(status.st_mode):
            if status.st_flags & UF_COMPRESSED:
                self._copy_compressed(source, target, status.st_size)
            else:
                shutil.copyfile(source, target)
        else:
            raise InstallError(f"{source} is neither a file, a folder nor a link")
        if status.st_nlink > 1:
            links[status.st_ino] = target
        self._finish(source, target, guest, status, owner, add_flags)
        self.copied += 1
        self.copied_bytes += status.st_size
        if self.progress is not None and self.copied % 500 == 0:
            self.progress(self.copied, self.copied_bytes)

    def _copy_compressed(self, source: str, target: str, size: int) -> None:
        with open(target, "wb"):
            pass
        options = XATTR_NOFOLLOW | XATTR_SHOWCOMPRESSION
        names = self._system.names(source, options)
        if RESOURCE_FORK in names:
            self._system.copy_xattr(source, target, RESOURCE_FORK, options)
        self._system.copy_xattr(source, target, DECMPFS, options)
        os.chflags(target, UF_COMPRESSED)
        if os.lstat(target).st_size != size:
            raise InstallError(f"{target}: the compressed content did not come over whole")

    def _finish(
        self,
        source: str,
        target: str,
        guest: str,
        status: os.stat_result,
        owner: Inode,
        add_flags: int,
    ) -> None:
        names = self._system.names(source, XATTR_NOFOLLOW)
        for name in names:
            if name not in SKIPPED_XATTRS and not (
                name == RESOURCE_FORK and status.st_flags & UF_COMPRESSED
            ):
                self._system.copy_xattr(source, target, name, XATTR_NOFOLLOW)
        if not stat.S_ISLNK(status.st_mode):
            self._system.copy_acl(source, target)
        if QUARANTINE in names:  # copyfile(3) carries it over, whatever it is asked to copy
            self._system.drop_xattr(target, QUARANTINE)
        if not stat.S_ISDIR(status.st_mode):
            os.utime(target, ns=(status.st_atime_ns, status.st_mtime_ns), follow_symlinks=False)
        self.edits[guest] = InodeEdit(
            owner.uid, owner.gid, stat.S_IMODE(owner.mode), owner.flags | add_flags
        )

    def inode_edits(self) -> dict[int, InodeEdit]:
        """The edits by inode number, read from the volume while it is still mounted."""
        return {os.lstat(self.path(guest)).st_ino: edit for guest, edit in self.edits.items()}


def _plain(guest: str) -> str:
    return "/" + "/".join(part for part in guest.split("/") if part)


__all__ = ["SF_RESTRICTED", "Tree"]
