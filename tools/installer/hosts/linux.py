"""Linux host backend: discover, validate, unmount, open and sync whole drives.

Adapted in part from Project Malum (``core/installer/install_drive.py`` and
``core/installer/install_linux.py``, commit ``9e7ee669``, MIT), extended with deep
``slaves``/``holders`` traversal, swap/ZFS/multi-disk btrfs/loop backing file guards, ``udisksctl``
unmount fallback, ``BLKFLSBUF`` cache drop before read-back and ``BLKRRPART`` after write.

Not tried on the board; Linux system calls are isolated in :class:`LinuxSystem` so every rule is
tested with recorded answers and fakes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import errno
import io
import json
import os
import platform
import re
import shutil
import stat
import subprocess
from collections.abc import Iterator, Sequence
from pathlib import Path
from typing import Any, BinaryIO

from tools.installer import drives, gpt, settings
from tools.installer.common import (
    EXIT_CHECK,
    EXIT_REFUSED,
    EXIT_USAGE,
    InstallError,
    human,
    warn,
)
from tools.installer.hosts import Computer, FixedDrive

# Linux <linux/fs.h> ioctl requests for block devices.
BLKRRPART = 0x125F  # _IO(0x12, 95) -- re-read partition table
BLKFLSBUF = 0x1261  # _IO(0x12, 97) -- flush buffer cache

ALLOWED_MOUNT_PREFIXES = ("/media", "/run/media", "/mnt")
PROTECTED_PATHS = ("/", "/boot", "/home")

# Try modern util-linux columns first, then older util-linux without MOUNTPOINTS / HOTPLUG / WWN.
LSBLK_COLUMN_SETS = (
    "NAME,KNAME,MAJ:MIN,TYPE,TRAN,RM,HOTPLUG,RO,SIZE,LOG-SEC,MODEL,SERIAL,WWN,FSTYPE,UUID,LABEL,MOUNTPOINTS",
    "NAME,KNAME,MAJ:MIN,TYPE,TRAN,RM,HOTPLUG,RO,SIZE,LOG-SEC,MODEL,SERIAL,WWN,FSTYPE,UUID,LABEL,MOUNTPOINT",
    "NAME,KNAME,MAJ:MIN,TYPE,TRAN,RM,RO,SIZE,LOG-SEC,MODEL,SERIAL,FSTYPE,UUID,LABEL,MOUNTPOINT",
)

LVM_FSTYPES = frozenset({"LVM2_member", "LVM1_member"})
RAID_FSTYPES = frozenset(
    {
        "linux_raid_member",
        "isw_raid_member",
        "ddf_raid_member",
        "promise_fasttrack_raid_member",
        "adaptec_raid_member",
        "jmicron_raid_member",
        "lsi_mega_raid_member",
        "nvidia_raid_member",
        "silicon_medley_raid_member",
        "via_raid_member",
    }
)
CRYPT_FSTYPES = frozenset({"crypto_LUKS", "BitLocker"})
ZFS_FSTYPES = frozenset({"zfs_member"})
ROOTS_WITHOUT_DISK = frozenset({"overlay", "tmpfs", "squashfs", "nfs", "nfs4", "9p", "zfs"})


class LinuxSystem:
    """System-call boundary for Linux: all subprocess, sysfs, procfs and fd calls go here."""

    def run(self, argv: Sequence[str]) -> tuple[int, str, str]:
        try:
            done = subprocess.run(list(argv), capture_output=True, text=True)
        except FileNotFoundError:
            return 127, "", f"{argv[0]}: command not found"
        except OSError as error:
            return 1, "", error.strerror or str(error)
        return done.returncode, done.stdout, done.stderr

    def read_text(self, path: str) -> str | None:
        try:
            return Path(path).read_text(encoding="utf-8", errors="replace").strip()
        except OSError:
            return None

    def list_dir(self, path: str) -> list[str]:
        try:
            return sorted(entry.name for entry in Path(path).iterdir())
        except OSError:
            return []

    def realpath(self, path: str) -> str | None:
        try:
            if not os.path.lexists(path):
                return None
            return os.path.realpath(path)
        except OSError:
            return None

    def path_exists(self, path: str) -> bool:
        try:
            return os.path.exists(path)
        except OSError:
            return False

    def stat_dev(self, path: str) -> tuple[int, int] | None:
        try:
            st = os.stat(path)
        except OSError:
            return None
        return os.major(st.st_dev), os.minor(st.st_dev)

    def stat_block(self, path: str) -> tuple[int, int] | None:
        try:
            st = os.stat(path)
        except OSError:
            return None
        if not stat.S_ISBLK(st.st_mode):
            return None
        return os.major(st.st_rdev), os.minor(st.st_rdev)

    def open_rw_excl(self, path: str) -> int:
        return os.open(path, os.O_RDWR | os.O_EXCL)

    def close(self, fd: int) -> None:
        os.close(fd)

    def read(self, fd: int, size: int) -> bytes:
        return os.read(fd, size)

    def write(self, fd: int, data: bytes) -> int:
        return os.write(fd, data)

    def lseek(self, fd: int, offset: int, whence: int) -> int:
        return os.lseek(fd, offset, whence)

    def fsync(self, fd: int) -> None:
        os.fsync(fd)

    def ioctl(self, fd: int, request: int) -> None:
        import fcntl

        fcntl.ioctl(fd, request)

    def geteuid(self) -> int:
        return os.geteuid() if hasattr(os, "geteuid") else 1

    def which(self, name: str) -> str | None:
        return shutil.which(name)

    def machine(self) -> str:
        return platform.machine()

    def release(self) -> str:
        return platform.release()


class LinuxDrive(io.RawIOBase):
    """Unbuffered whole-drive stream backed by :class:`LinuxSystem`."""

    def __init__(self, system: LinuxSystem, fd: int) -> None:
        super().__init__()
        self._system = system
        self._fd = fd
        self._closed = False

    def readable(self) -> bool:
        return True

    def writable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def fileno(self) -> int:
        if self._closed:
            raise ValueError("I/O operation on closed file")
        return self._fd

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        return self._system.lseek(self._fd, offset, whence)

    def tell(self) -> int:
        return self._system.lseek(self._fd, 0, io.SEEK_CUR)

    def read(self, size: int = -1) -> bytes:
        if size is None or size < 0:
            chunks: list[bytes] = []
            while True:
                part = self._system.read(self._fd, 1 << 20)
                if not part:
                    break
                chunks.append(part)
            return b"".join(chunks)
        if size == 0:
            return b""
        return self._system.read(self._fd, size)

    def readinto(self, b: Any) -> int:
        view = memoryview(b).cast("B")
        data = self._system.read(self._fd, len(view))
        count = len(data)
        view[:count] = data
        return count

    def write(self, b: Any) -> int:
        data = bytes(b)
        if not data:
            return 0
        return self._system.write(self._fd, data)

    def flush(self) -> None:
        return None

    def fsync(self) -> None:
        self._system.fsync(self._fd)

    def drop_cache(self) -> None:
        """Sync and drop the kernel block buffer cache so read-back reads the medium."""
        self._system.fsync(self._fd)
        try:
            self._system.ioctl(self._fd, BLKFLSBUF)
        except OSError as error:
            if error.errno not in (errno.ENOTTY, errno.EINVAL):
                raise

    def close(self) -> None:
        self._closed = True
        super().close()


def _flag(value: object) -> bool:
    if isinstance(value, bool):
        return value
    if isinstance(value, int):
        return value != 0
    if isinstance(value, str):
        return value.strip().lower() in ("1", "true", "yes")
    return False


def _num(value: object) -> int:
    try:
        return int(value)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return 0


def _sanitize_name(text: object, fallback: str) -> str:
    raw = str(text or "").strip()
    cleaned = re.sub(r"[\x00-\x1f\x7f]+", " ", raw).strip()
    return cleaned or fallback


def _is_allowed_mount(place: str) -> bool:
    clean = place.rstrip("/") or "/"
    return any(
        clean == prefix or clean.startswith(prefix + "/") for prefix in ALLOWED_MOUNT_PREFIXES
    )


def _node_mounts(dev: dict[str, Any]) -> list[str]:
    raw = dev.get("mountpoints")
    if isinstance(raw, list):
        found = [str(m) for m in raw if m]
    else:
        single = dev.get("mountpoint")
        found = [str(single)] if single else []
    for child in dev.get("children") or []:
        if isinstance(child, dict):
            found.extend(_node_mounts(child))
    return found


def _node_descendants(dev: dict[str, Any]) -> list[dict[str, Any]]:
    items: list[dict[str, Any]] = []
    for child in dev.get("children") or []:
        if isinstance(child, dict):
            items.append(child)
            items.extend(_node_descendants(child))
    return items


def _mounted_children(dev: dict[str, Any]) -> list[tuple[str, str]]:
    """Return ``(device_name, mountpoint)`` pairs for ``dev`` and its descendants."""
    pairs: list[tuple[str, str]] = []
    name = str(dev.get("kname") or dev.get("name") or "")
    raw = dev.get("mountpoints")
    if isinstance(raw, list):
        places = [str(m) for m in raw if m]
    else:
        single = dev.get("mountpoint")
        places = [str(single)] if single else []
    for place in places:
        if place and place != "[SWAP]":
            pairs.append((name, place))
    for child in dev.get("children") or []:
        if isinstance(child, dict):
            pairs.extend(_mounted_children(child))
    return pairs


def _unescape_mount(text: str) -> str:
    """Decode octal escapes used in ``/proc/mounts`` (e.g. ``\\040`` for space)."""
    return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), text)


def _sysfs_whole_disk(system: LinuxSystem, real_path: str) -> str:
    """Given a resolved sysfs block node path, return its whole-disk basename."""
    if system.path_exists(f"{real_path}/partition"):
        return os.path.basename(os.path.dirname(real_path))
    return os.path.basename(real_path)


def _resolve_slaves_to_disks(system: LinuxSystem, start_nodes: Sequence[str]) -> set[str]:
    """Follow sysfs ``slaves`` links as deep as they go, returning bottom-most whole disk names."""
    disks: set[str] = set()
    visited: set[str] = set()
    stack = [node for node in start_nodes if node]
    while stack:
        current = stack.pop()
        real = system.realpath(current) or current
        if real in visited:
            continue
        visited.add(real)

        # Collect slaves on this node; if it is a partition, also check its parent whole device
        # (for example, a partition on top of an md RAID or dm multipath device).
        slaves_dir = f"{real}/slaves"
        slaves = system.list_dir(slaves_dir)
        is_part = system.path_exists(f"{real}/partition")
        parent = os.path.dirname(real) if is_part else ""
        parent_slaves = system.list_dir(f"{parent}/slaves") if parent else []

        if slaves:
            for entry in slaves:
                stack.append(f"{slaves_dir}/{entry}")
        elif parent_slaves:
            for entry in parent_slaves:
                stack.append(f"{parent}/slaves/{entry}")
        else:
            disks.add(_sysfs_whole_disk(system, real))
    return disks


def _disks_for_majmin(system: LinuxSystem, maj: int, minor: int) -> set[str]:
    node = f"/sys/dev/block/{maj}:{minor}"
    real = system.realpath(node)
    if not real:
        return set()
    return _resolve_slaves_to_disks(system, [real])


def _disks_for_sysfs_name(system: LinuxSystem, name: str) -> set[str]:
    """Resolve a block device name (``sda``, ``sda1``, ``dm-0``, ``md0``) to whole disks."""
    clean = name.removeprefix("/dev/")
    for candidate in (f"/sys/block/{clean}", f"/sys/class/block/{clean}"):
        real = system.realpath(candidate)
        if real:
            return _resolve_slaves_to_disks(system, [real])
    block = system.stat_block(f"/dev/{clean}")
    if block is not None:
        return _disks_for_majmin(system, block[0], block[1])
    return set()


def _collect_holders(system: LinuxSystem, disk: str, child_names: Sequence[str]) -> list[str]:
    """Follow sysfs ``holders`` upward from ``disk`` and its partitions as deep as they go."""
    found: list[str] = []
    seen: set[str] = set()
    queue: list[str] = [f"/sys/block/{disk}"]
    for child in child_names:
        if child and child != disk:
            queue.append(f"/sys/block/{disk}/{child}")
            queue.append(f"/sys/class/block/{child}")
    while queue:
        node = queue.pop(0)
        real = system.realpath(node) or node
        holders_dir = f"{real}/holders"
        for holder in system.list_dir(holders_dir):
            if holder in seen:
                continue
            seen.add(holder)
            found.append(holder)
            queue.append(f"{holders_dir}/{holder}")
    return found


def _holder_kind(system: LinuxSystem, holder: str) -> str:
    dm_uuid = system.read_text(f"/sys/block/{holder}/dm/uuid") or ""
    if dm_uuid.startswith("CRYPT-"):
        return "dm-crypt"
    if dm_uuid.startswith("LVM-"):
        return "LVM"
    if dm_uuid:
        return f"device-mapper ({holder})"
    if holder.startswith("md") or system.path_exists(f"/sys/block/{holder}/md"):
        return "RAID"
    return holder


def _parse_proc_mounts(system: LinuxSystem) -> list[tuple[str, str, str]]:
    """Return ``(source, mountpoint, fstype)`` entries from ``/proc/mounts``."""
    text = system.read_text("/proc/mounts")
    if not text:
        return []
    entries: list[tuple[str, str, str]] = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            entries.append((_unescape_mount(parts[0]), _unescape_mount(parts[1]), parts[2]))
    return entries


def _is_root_without_disk(mounts: Sequence[tuple[str, str, str]]) -> bool:
    """Whether ``/`` is of a kind that has no disk of its own (a live system, the network, ZFS).

    The disks of such a system are refused for what else is on them: the mount of the live medium,
    the members of the pool.
    """
    kinds = [kind for _source, place, kind in mounts if place == "/"]
    return bool(kinds) and kinds[-1] in ROOTS_WITHOUT_DISK


def _parse_proc_swaps(system: LinuxSystem) -> list[tuple[str, str]]:
    """Return ``(filename, kind)`` entries from ``/proc/swaps``."""
    text = system.read_text("/proc/swaps")
    if not text:
        return []
    entries: list[tuple[str, str]] = []
    for line in text.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2:
            entries.append((parts[0], parts[1]))
    return entries


def _resolve_device_source(
    system: LinuxSystem,
    source: str,
    name_to_disk: dict[str, str],
) -> set[str]:
    """Resolve a ``/dev/...`` device path to its underlying whole disk(s)."""
    disks: set[str] = set()
    if source.startswith("/dev/"):
        resolved = system.realpath(source) or source
        majmin = system.stat_block(resolved) or system.stat_block(source)
        if majmin is not None:
            disks |= _disks_for_majmin(system, majmin[0], majmin[1])
        base = os.path.basename(resolved)
        disks |= _disks_for_sysfs_name(system, base)
        if base in name_to_disk:
            disks.add(name_to_disk[base])
        orig_base = os.path.basename(source)
        if orig_base in name_to_disk:
            disks.add(name_to_disk[orig_base])
    return disks


def _disk_for_file_path(
    system: LinuxSystem,
    path: str,
    mounts: Sequence[tuple[str, str, str]],
    name_to_disk: dict[str, str],
    mountpoint_to_disks: dict[str, set[str]],
) -> set[str]:
    """Find whole disk(s) holding ``path`` via ``stat_dev`` and longest mountpoint prefix."""
    found: set[str] = set()
    majmin = system.stat_dev(path)
    if majmin is not None and majmin[0] != 0:
        found |= _disks_for_majmin(system, majmin[0], majmin[1])
    clean = path.rstrip("/") or "/"
    best_len = -1
    best_disks: set[str] = set()
    for mnt, mnt_disks in mountpoint_to_disks.items():
        norm = mnt.rstrip("/") or "/"
        matches = clean == norm or norm == "/" or clean.startswith(norm + "/")
        if matches and len(norm) > best_len:
            best_len = len(norm)
            best_disks = set(mnt_disks)
    for source, mnt, _fstype in mounts:
        norm = mnt.rstrip("/") or "/"
        matches = clean == norm or norm == "/" or clean.startswith(norm + "/")
        if matches and len(norm) > best_len:
            resolved = _resolve_device_source(system, source, name_to_disk)
            if resolved:
                best_len = len(norm)
                best_disks = resolved
    found |= best_disks
    return found


def _btrfs_multidisk_members(
    system: LinuxSystem,
    blockdevices: Sequence[dict[str, Any]],
) -> set[str]:
    """Return whole disks that belong to a btrfs filesystem spanning more than one disk."""
    members: set[str] = set()
    # 1. Mounted btrfs filesystems in /sys/fs/btrfs/<uuid>/devices/
    for entry in system.list_dir("/sys/fs/btrfs"):
        devices_dir = f"/sys/fs/btrfs/{entry}/devices"
        devs = system.list_dir(devices_dir)
        if len(devs) > 1:
            for dev_name in devs:
                real = system.realpath(f"{devices_dir}/{dev_name}")
                if real:
                    members |= _resolve_slaves_to_disks(system, [real])
                else:
                    members |= _disks_for_sysfs_name(system, dev_name)
    # 2. Same btrfs UUID appearing on multiple top-level disks in lsblk
    by_uuid: dict[str, set[str]] = {}
    for top in blockdevices:
        top_name = str(top.get("name") or "")
        if not top_name:
            continue
        for node in [top, *_node_descendants(top)]:
            if str(node.get("fstype") or "").lower() == "btrfs":
                fs_uuid = str(node.get("uuid") or "").strip()
                if fs_uuid:
                    by_uuid.setdefault(fs_uuid, set()).add(top_name)
    for disks in by_uuid.values():
        if len(disks) > 1:
            members |= disks
    return members


def _loop_backing_disks(
    system: LinuxSystem,
    blockdevices: Sequence[dict[str, Any]],
    mounts: Sequence[tuple[str, str, str]],
    name_to_disk: dict[str, str],
    mountpoint_to_disks: dict[str, set[str]],
) -> set[str]:
    """Return whole disks that hold the backing file of any active loop device."""
    loop_names: set[str] = set()
    for entry in system.list_dir("/sys/block"):
        if entry.startswith("loop"):
            loop_names.add(entry)
    for dev in blockdevices:
        name = str(dev.get("name") or "")
        if dev.get("type") == "loop" or name.startswith("loop"):
            loop_names.add(name)

    protected: set[str] = set()
    for loop_name in sorted(loop_names):
        backing = system.read_text(f"/sys/block/{loop_name}/loop/backing_file")
        if not backing:
            continue
        backing = backing.removesuffix(" (deleted)").strip()
        if backing:
            protected |= _disk_for_file_path(
                system, backing, mounts, name_to_disk, mountpoint_to_disks
            )
    return protected


def _map_tree_nodes(
    blockdevices: Sequence[dict[str, Any]],
) -> tuple[dict[str, str], dict[str, set[str]]]:
    """Map every descendant device name and mountpoint in ``lsblk`` to its top-level disk(s)."""
    name_to_disk: dict[str, str] = {}
    mountpoint_to_disks: dict[str, set[str]] = {}
    for dev in blockdevices:
        top = str(dev.get("name") or "")
        if not top:
            continue
        for node in [dev, *_node_descendants(dev)]:
            for key in ("name", "kname"):
                val = str(node.get(key) or "")
                if val:
                    name_to_disk[val] = top
            for mnt in _node_mounts(node):
                if mnt and mnt != "[SWAP]":
                    mountpoint_to_disks.setdefault(mnt, set()).add(top)
    return name_to_disk, mountpoint_to_disks


def _read_lsblk(system: LinuxSystem) -> list[dict[str, Any]]:
    """Run ``lsblk -J -b`` with fallback column lists for older util-linux; fail closed."""
    last_error = ""
    for columns in LSBLK_COLUMN_SETS:
        rc, stdout, stderr = system.run(["lsblk", "-J", "-b", "-o", columns])
        if rc == 0:
            if not stdout.strip():
                raise InstallError(
                    "lsblk printed nothing: nothing is offered",
                    hint="check that util-linux is installed and working",
                    code=EXIT_CHECK,
                )
            try:
                parsed = json.loads(stdout)
            except ValueError as error:
                raise InstallError(
                    f"lsblk output could not be read ({error}): nothing is offered",
                    code=EXIT_CHECK,
                ) from None
            if not isinstance(parsed, dict) or not isinstance(parsed.get("blockdevices"), list):
                raise InstallError(
                    "lsblk did not return a blockdevices list: nothing is offered",
                    code=EXIT_CHECK,
                )
            return [entry for entry in parsed["blockdevices"] if isinstance(entry, dict)]
        last_error = (stderr or stdout).strip()
        if "unknown column" not in last_error.lower():
            break
    raise InstallError(
        f"lsblk failed ({last_error or 'no output'}): nothing is offered",
        hint="install util-linux and try again",
        code=EXIT_CHECK,
    )


class LinuxHost:
    """Linux implementation of :class:`tools.installer.hosts.Host`."""

    name = "linux"

    def __init__(self, system: LinuxSystem | None = None) -> None:
        self.system = LinuxSystem() if system is None else system

    def _protected_sets(
        self, blockdevices: Sequence[dict[str, Any]]
    ) -> tuple[dict[str, str], set[str], set[str], set[str], dict[str, list[str]]]:
        """Compute per-disk refusal reasons derived from system paths, swaps, btrfs and loops."""
        name_to_disk, mountpoint_to_disks = _map_tree_nodes(blockdevices)
        mounts = _parse_proc_mounts(self.system)

        # 1. Disks holding /, /boot, /home (plus /boot/efi if present)
        system_disks: dict[str, str] = {}
        for path in PROTECTED_PATHS:
            if path != "/" and not self.system.path_exists(path):
                # Still check lsblk / proc/mounts even if stat fails on a fake system
                disks: set[str] = set()
            else:
                disks = _disk_for_file_path(
                    self.system, path, mounts, name_to_disk, mountpoint_to_disks
                )
            # Also explicitly check direct mountpoints matching path or sub-mounts of /boot
            for mnt, mnt_disks in mountpoint_to_disks.items():
                norm = mnt.rstrip("/") or "/"
                if norm == path or (path == "/boot" and norm.startswith("/boot/")):
                    disks |= mnt_disks
            for source, mnt, _fstype in mounts:
                norm = mnt.rstrip("/") or "/"
                if norm == path or (path == "/boot" and norm.startswith("/boot/")):
                    disks |= _resolve_device_source(self.system, source, name_to_disk)
            for disk in disks:
                system_disks.setdefault(disk, path)
            if path == "/" and not disks and not _is_root_without_disk(mounts):
                raise InstallError(
                    "Linux does not say which disk it runs from: nothing is offered",
                    code=EXIT_CHECK,
                )

        # 2. Disks holding active swap (/proc/swaps + lsblk [SWAP])
        swap_disks: set[str] = set()
        for filename, kind in _parse_proc_swaps(self.system):
            if kind == "file":
                swap_disks |= _disk_for_file_path(
                    self.system, filename, mounts, name_to_disk, mountpoint_to_disks
                )
            else:
                swap_disks |= _resolve_device_source(self.system, filename, name_to_disk)
        for dev in blockdevices:
            top = str(dev.get("name") or "")
            if "[SWAP]" in _node_mounts(dev):
                swap_disks.add(top)

        # 3. Multi-disk btrfs and loop backing files
        btrfs_multi = _btrfs_multidisk_members(self.system, blockdevices)
        loop_backing = _loop_backing_disks(
            self.system, blockdevices, mounts, name_to_disk, mountpoint_to_disks
        )

        # 4. Extra mountpoints per disk from /proc/mounts
        extra_mounts: dict[str, list[str]] = {}
        for source, mnt, _fstype in mounts:
            for disk in _resolve_device_source(self.system, source, name_to_disk):
                extra_mounts.setdefault(disk, []).append(mnt)

        return system_disks, swap_disks, btrfs_multi, loop_backing, extra_mounts

    def _why_not(
        self,
        dev: dict[str, Any],
        needed: int,
        system_disks: dict[str, str],
        swap_disks: set[str],
        btrfs_multi: set[str],
        loop_backing: set[str],
        extra_mounts: dict[str, list[str]],
    ) -> tuple[str, str]:
        name = str(dev.get("name") or "")
        kind = str(dev.get("type") or "")

        if not re.fullmatch(r"[a-zA-Z0-9._-]+", name):
            return "not a whole disk", "not-whole"
        if kind == "loop" or name.startswith("loop"):
            return "loop device, not a physical disk", "not-physical"
        if kind in ("rom",) or name.startswith(("zram", "ram")):
            return "not a physical disk", "not-physical"
        if kind != "disk":
            return "not a whole disk", "not-whole"

        if name in system_disks:
            mount = system_disks[name]
            return f"the system uses it ({mount})", "system"
        if name in swap_disks:
            return "swap is in use on it", "system"

        descendants = _node_descendants(dev)
        child_names = [
            str(node.get("kname") or node.get("name") or "") for node in descendants if node
        ]

        # Check sysfs holders recursively (LVM, dm-crypt, RAID, multipath, etc.)
        holders = _collect_holders(self.system, name, child_names)
        if holders:
            # Also check if any holder or its descendants hold /, /boot, /home or swap
            kinds = sorted({_holder_kind(self.system, h) for h in holders})
            return f"in use by {', '.join(kinds)}", "in-use"

        # Check lsblk descendant types & filesystem types (LVM, RAID, dm-crypt, ZFS)
        for node in [dev, *descendants]:
            node_type = str(node.get("type") or "").lower()
            fstype = str(node.get("fstype") or "")
            if node_type == "crypt" or fstype in CRYPT_FSTYPES:
                return "member of dm-crypt / encrypted volume", "in-use"
            if node_type == "lvm" or fstype in LVM_FSTYPES:
                return "member of LVM", "in-use"
            if node_type.startswith(("raid", "md")) or fstype in RAID_FSTYPES:
                return "member of RAID", "in-use"
            if fstype in ZFS_FSTYPES:
                return "member of ZFS pool", "in-use"
            if node is not dev and node_type and node_type != "part":
                return f"in use ({node_type})", "in-use"

        if name in btrfs_multi:
            return "part of a multi-disk btrfs filesystem", "in-use"
        if name in loop_backing:
            return "holds a loop device's backing file in use", "in-use"

        # Mountpoint check: only /media, /run/media, /mnt may be auto-unmounted
        all_mounts = sorted(set(_node_mounts(dev)) | set(extra_mounts.get(name, ())))
        disallowed = [m for m in all_mounts if m and m != "[SWAP]" and not _is_allowed_mount(m)]
        if disallowed:
            shown = ", ".join(disallowed[:3])
            return f"mounted at {shown}; unmount it first", "in-use"

        # Read-only check (lsblk or sysfs)
        sysfs_ro = self.system.read_text(f"/sys/block/{name}/ro")
        if _flag(dev.get("ro")) or sysfs_ro == "1":
            return "read-only", "write-protected"

        # Size 0 check (e.g. empty card reader)
        size = _num(dev.get("size"))
        if size == 0:
            return "size 0 (no medium)", "too-small"

        # Bus / removable check: whole disks on USB or an SD card reader (mmcblk)
        tran = str(dev.get("tran") or "").strip().lower()
        rm = _flag(dev.get("rm")) or self.system.read_text(f"/sys/block/{name}/removable") == "1"
        hotplug = _flag(dev.get("hotplug"))
        if tran == "usb":
            pass
        elif name.startswith("mmcblk") or tran == "mmc":
            card_type = self.system.read_text(f"/sys/block/{name}/device/type")
            if card_type != "SD":
                label = card_type or "MMC"
                return f"built-in {label} storage, not an SD card", "inside"
        elif tran == "nvme" or name.startswith("nvme"):
            return "internal NVMe disk (not removable and not USB)", "inside"
        elif not rm and not hotplug:
            bus_note = f" ({tran})" if tran else ""
            return f"not removable and not USB{bus_note}", "inside"
        else:
            return f"not on a USB or SD bus ({tran or 'unknown'})", "inside"

        # Sector size check
        sector = _num(dev.get("log-sec"))
        if sector == 0:
            sector = _num(self.system.read_text(f"/sys/block/{name}/queue/logical_block_size"))
        if sector != gpt.SECTOR:
            return f"its sectors have {sector} bytes, not {gpt.SECTOR}", "sector-size"

        minimum = max(drives.SMALLEST, needed)
        if size < minimum:
            return f"too small: {human(minimum)} are needed", "too-small"

        return "", ""

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        blockdevices = _read_lsblk(self.system)
        system_disks, swap_disks, btrfs_multi, loop_backing, extra_mounts = self._protected_sets(
            blockdevices
        )
        result: list[drives.Drive] = []
        for dev in blockdevices:
            name = str(dev.get("name") or "")
            if not name:
                continue
            refused, why = self._why_not(
                dev,
                needed,
                system_disks,
                swap_disks,
                btrfs_multi,
                loop_backing,
                extra_mounts,
            )
            tran = str(dev.get("tran") or "").strip().lower()
            if name.startswith("mmcblk") or tran == "mmc":
                bus = "SD"
            elif tran == "usb":
                bus = "USB"
            else:
                bus = tran.upper() if tran else "?"
            model = _sanitize_name(dev.get("model"), name)
            serial = _sanitize_name(dev.get("serial"), "")
            majmin = str(dev.get("maj:min") or "")
            wwn = str(dev.get("wwn") or "")
            sys_path = self.system.realpath(f"/sys/block/{name}") or f"/sys/block/{name}"
            place = "|".join(part for part in (sys_path, majmin, wwn) if part)
            volumes = tuple(
                str(c.get("label") or c.get("fstype") or c.get("name") or "?")
                for c in (dev.get("children") or [])
                if isinstance(c, dict)
            )
            result.append(
                drives.Drive(
                    device=name,
                    name=model,
                    size=_num(dev.get("size")),
                    bus=bus,
                    place=place,
                    volumes=volumes,
                    refused=refused,
                    why=why,
                    serial=serial,
                )
            )
        return result

    def unmount(self, device: str, *, again: str = "run the same command again") -> None:
        clean = self._clean_device(device)
        blockdevices = _read_lsblk(self.system)
        entry = next((d for d in blockdevices if d.get("name") == clean), None)
        if entry is None:
            return
        targets = _mounted_children(entry)
        # Refuse to unmount anything outside /media, /run/media, /mnt
        for _child, place in targets:
            if not _is_allowed_mount(place):
                raise InstallError(
                    f"{clean} is mounted at {place}: nothing was written",
                    hint=f"unmount {place} yourself, then {again}",
                    code=EXIT_REFUSED,
                    key="in-use",
                )
        # Unmount deepest mountpoints first
        for child, place in sorted(targets, key=lambda pair: len(pair[1]), reverse=True):
            self._unmount_one(clean, child, place, again)

    def _unmount_one(self, disk: str, child: str, place: str, again: str) -> None:
        has_umount = bool(self.system.which("umount"))
        has_udisks = bool(self.system.which("udisksctl"))
        errors: list[str] = []
        if has_umount:
            rc, out, err = self.system.run(["umount", place])
            if rc == 0:
                return
            errors.append((err or out).strip())
        if has_udisks:
            rc, out, err = self.system.run(
                ["udisksctl", "unmount", "-b", f"/dev/{child}", "--no-user-interaction"]
            )
            if rc == 0:
                return
            errors.append((err or out).strip())
        detail = "; ".join(msg for msg in errors if msg) or "neither umount nor udisksctl succeeded"
        raise InstallError(
            f"{disk} ({place}) could not be unmounted, nothing was written: {detail}",
            hint=f"close what uses it and unmount it; then {again}",
            code=EXIT_REFUSED,
            key="in-use",
        )

    def eject(self, device: str) -> bool:
        """Turn the drive off once it is written. It is written and read back by then: a system that
        cannot do it (no desktop, a card reader) is no failure, and the user is told."""
        path = self.path_of(device)
        for command in (
            ["udisksctl", "power-off", "-b", path, "--no-user-interaction"],
            ["eject", path],
        ):
            if self.system.which(command[0]) and self.system.run(command)[0] == 0:
                return True
        warn(f"{path} is written, but it could not be ejected")
        return False

    @contextlib.contextmanager
    def open_for_writing(self, path: str) -> Iterator[BinaryIO]:
        device = os.path.basename(path)
        try:
            fd = self.system.open_rw_excl(path)
        except OSError as error:
            if error.errno in (errno.EACCES, errno.EPERM):
                raise InstallError(
                    f"{device} cannot be opened: permission denied",
                    hint=self.how_to_be_admin(),
                    code=EXIT_REFUSED,
                    key="not-allowed",
                ) from None
            if error.errno == errno.EBUSY:
                raise InstallError(
                    f"{device} is in use (kernel refused O_EXCL): nothing was written",
                    hint="unmount it and stop LVM, RAID or encryption on it first",
                    code=EXIT_REFUSED,
                    key="in-use",
                ) from None
            raise InstallError(
                f"{device} cannot be opened: {error.strerror or error}",
                code=EXIT_REFUSED,
            ) from None

        stream = LinuxDrive(self.system, fd)
        succeeded = False
        try:
            yield stream  # type: ignore[misc]
            succeeded = True
        finally:
            try:
                if succeeded:
                    stream.fsync()
                    with contextlib.suppress(OSError):
                        self.system.ioctl(fd, BLKRRPART)
            finally:
                stream.close()
                self.system.close(fd)

    def _clean_device(self, device: str) -> str:
        clean = device.strip()
        if clean.startswith("/dev/"):
            clean = clean[5:]
        if not re.fullmatch(r"[a-zA-Z0-9._-]+", clean) or clean in (".", ".."):
            raise InstallError(
                f"{device!r} is not a Linux block device name",
                code=EXIT_USAGE,
                key="not-a-drive",
            )
        return clean

    def path_of(self, device: str) -> str:
        return f"/dev/{self._clean_device(device)}"

    def fsync(self, target: BinaryIO) -> None:
        target.flush()
        sync = getattr(target, "fsync", None)
        if callable(sync):
            sync()
        else:
            self.system.fsync(target.fileno())

    def is_admin(self) -> bool:
        return self.system.geteuid() == 0

    def how_to_be_admin(self) -> str:
        return (
            "Writing a drive on Linux needs root privileges. "
            "Run the command yourself with sudo (for example: sudo darwin-pi5-install write ...)."
        )

    def missing_tools(self) -> list[str]:
        missing: list[str] = []
        if not self.system.which("lsblk"):
            missing.append("lsblk")
        if not self.system.which("umount") and not self.system.which("udisksctl"):
            missing.append("umount")
        return missing

    def computer(self) -> Computer:
        """Linux, by its kernel; 64-bit or not by its processor (``x86_64``, ``aarch64``)."""
        machine = self.system.machine()
        bits64 = machine in ("x86_64", "aarch64", "arm64", "ppc64le", "riscv64", "s390x")
        return Computer("Linux", self.system.release(), bits64, "" if bits64 else "arch")

    def zone(self) -> str:
        """The zone of this computer, as the defaults of the command line already read it
        (``/etc/localtime``): no second reading of the system."""
        return settings.mac_zone()

    def language(self) -> str:
        return settings.mac_language()

    def fixed_drives(self) -> list[FixedDrive]:
        return []
