"""Linux host tests: every refusal rule, deep slaves/holders, lsblk edge cases, O_EXCL/BLKFLSBUF.

Uses a pure in-memory FakeLinuxSystem; never opens a real device or runs umount/lsblk/sudo.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import errno
import io
import json
import random
from collections.abc import Sequence
from pathlib import Path
from typing import Any

import pytest

from tools.installer import compose, drives, gpt
from tools.installer.common import EXIT_CHECK, EXIT_REFUSED, InstallError
from tools.installer.hosts.linux import BLKFLSBUF, BLKRRPART, LinuxHost, LinuxSystem

GB = 10**9
MIB = 1 << 20
GUIDS = [f"{number:08X}-0000-4000-8000-000000000000" for number in range(1, 5)]


def dev(
    name: str,
    *,
    kind: str = "disk",
    tran: str | None = "usb",
    rm: object = True,
    hotplug: object = True,
    ro: object = False,
    size: object = 64 * GB,
    log_sec: object = 512,
    model: str | None = "SanDisk Extreme",
    serial: str | None = "SN0001",
    wwn: str | None = None,
    fstype: str | None = None,
    uuid: str | None = None,
    label: str | None = None,
    maj_min: str = "8:16",
    mountpoints: list[str | None] | None = None,
    children: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    item: dict[str, Any] = {
        "name": name,
        "kname": name,
        "maj:min": maj_min,
        "type": kind,
        "tran": tran,
        "rm": rm,
        "hotplug": hotplug,
        "ro": ro,
        "size": size,
        "log-sec": log_sec,
        "model": model,
        "serial": serial,
        "wwn": wwn,
        "fstype": fstype,
        "uuid": uuid,
        "label": label,
        "mountpoints": mountpoints if mountpoints is not None else [None],
    }
    if children is not None:
        item["children"] = children
    return item


def part(
    name: str,
    mountpoints: list[str | None] | None = None,
    *,
    kind: str = "part",
    fstype: str | None = "vfat",
    uuid: str | None = None,
    label: str | None = "USB",
    children: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    item: dict[str, Any] = {
        "name": name,
        "kname": name,
        "type": kind,
        "fstype": fstype,
        "uuid": uuid,
        "label": label,
        "mountpoints": mountpoints if mountpoints is not None else [None],
    }
    if children is not None:
        item["children"] = children
    return item


class FakeBlockDevice:
    """In-memory fake block device tracking writes, fsyncs and ioctls."""

    def __init__(
        self,
        size: int,
        *,
        busy: bool = False,
        permission_denied: bool = False,
        max_write: int = 0,
        flip_on_read_at: int = -1,
    ) -> None:
        self.data = bytearray(size)
        self.pos = 0
        self.busy = busy
        self.permission_denied = permission_denied
        self.max_write = max_write
        self.flip_on_read_at = flip_on_read_at
        self.writes = 0
        self.syncs = 0
        self.ioctls: list[int] = []
        self.opened = False


class FakeLinuxSystem(LinuxSystem):
    """Complete virtual Linux machine: lsblk, sysfs, procfs, umount/udisksctl and block fds."""

    def __init__(self, blockdevices: list[dict[str, Any]] | None = None) -> None:
        self.blockdevices: list[dict[str, Any]] = list(blockdevices or [])
        self.files: dict[str, str] = {}
        self.dirs: dict[str, list[str]] = {}
        self.links: dict[str, str] = {}
        self.stat_devs: dict[str, tuple[int, int]] = {}
        self.stat_blocks: dict[str, tuple[int, int]] = {}
        self.existing_paths: set[str] = {"/"}
        self.tools: set[str] = {"lsblk", "umount", "udisksctl", "eject"}
        self.euid = 0
        self.devices: dict[str, FakeBlockDevice] = {}
        self.open_fds: dict[int, FakeBlockDevice] = {}
        self.next_fd = 100
        self.commands: list[list[str]] = []
        self.lsblk_override: Any = None
        self.umount_rc = 0
        self.umount_err = ""
        self.udisks_rc = 0
        self.udisks_err = ""
        self.eject_rc = 0
        self.live = True  # started from a live system, unless a disk is said to hold "/"

    def add_device(self, name: str, size: int = 4096, **kwargs: Any) -> FakeBlockDevice:
        bd = FakeBlockDevice(size, **kwargs)
        self.devices[f"/dev/{name}"] = bd
        self.links.setdefault(f"/sys/block/{name}", f"/sys/devices/virtual/block/{name}")
        return bd

    def any_writes(self) -> int:
        return sum(d.writes for d in self.devices.values())

    def run(self, argv: Sequence[str]) -> tuple[int, str, str]:
        cmd = list(argv)
        self.commands.append(cmd)
        if cmd[0] == "lsblk":
            if callable(self.lsblk_override):
                return self.lsblk_override(cmd)
            return 0, json.dumps({"blockdevices": self.blockdevices}), ""
        if cmd[0] == "umount":
            return self.umount_rc, "", self.umount_err
        if cmd[0] == "udisksctl":
            if "unmount" in cmd:
                return self.udisks_rc, "", self.udisks_err
            if "power-off" in cmd:
                return self.eject_rc, "", "" if self.eject_rc == 0 else "power-off failed"
        if cmd[0] == "eject":
            return self.eject_rc, "", "" if self.eject_rc == 0 else "eject failed"
        return 127, "", f"{cmd[0]}: not found"

    def read_text(self, path: str) -> str | None:
        text = self.files.get(path)
        if path == "/proc/mounts" and self.live:
            lines = (text or "").splitlines()
            if not any(line.split()[1:2] == ["/"] for line in lines):
                text = "\n".join(["/cow / overlay rw 0 0", *lines])
        return text

    def list_dir(self, path: str) -> list[str]:
        return list(self.dirs.get(path, []))

    def realpath(self, path: str) -> str | None:
        if path in self.links:
            return self.links[path]
        if path in self.existing_paths or path in self.dirs or path in self.files:
            return path
        return None

    def path_exists(self, path: str) -> bool:
        return (
            path in self.existing_paths
            or path in self.files
            or path in self.dirs
            or path in self.links
        )

    def stat_dev(self, path: str) -> tuple[int, int] | None:
        return self.stat_devs.get(path)

    def stat_block(self, path: str) -> tuple[int, int] | None:
        return self.stat_blocks.get(path)

    def open_rw_excl(self, path: str) -> int:
        if path not in self.devices:
            raise OSError(errno.ENOENT, "No such device")
        bd = self.devices[path]
        if bd.permission_denied or self.euid != 0:
            raise PermissionError(errno.EACCES, "Permission denied")
        if bd.busy:
            raise OSError(errno.EBUSY, "Device or resource busy")
        fd = self.next_fd
        self.next_fd += 1
        bd.pos = 0
        bd.opened = True
        self.open_fds[fd] = bd
        return fd

    def close(self, fd: int) -> None:
        bd = self.open_fds.pop(fd, None)
        if bd is not None:
            bd.opened = False

    def read(self, fd: int, size: int) -> bytes:
        bd = self.open_fds[fd]
        start = bd.pos
        end = min(len(bd.data), start + size)
        out = bytearray(bd.data[start:end])
        if start <= bd.flip_on_read_at < end:
            out[bd.flip_on_read_at - start] ^= 0x01
        bd.pos = end
        return bytes(out)

    def write(self, fd: int, data: bytes) -> int:
        bd = self.open_fds[fd]
        count = len(data)
        if bd.max_write > 0:
            count = min(count, bd.max_write)
        bd.data[bd.pos : bd.pos + count] = data[:count]
        bd.pos += count
        bd.writes += 1
        return count

    def lseek(self, fd: int, offset: int, whence: int) -> int:
        bd = self.open_fds[fd]
        if whence == io.SEEK_SET:
            bd.pos = offset
        elif whence == io.SEEK_CUR:
            bd.pos += offset
        elif whence == io.SEEK_END:
            bd.pos = len(bd.data) + offset
        return bd.pos

    def fsync(self, fd: int) -> None:
        self.open_fds[fd].syncs += 1

    def ioctl(self, fd: int, request: int) -> None:
        self.open_fds[fd].ioctls.append(request)

    def geteuid(self) -> int:
        return self.euid

    def which(self, name: str) -> str | None:
        return f"/usr/bin/{name}" if name in self.tools else None


def laptop_system() -> FakeLinuxSystem:
    """A laptop with an NVMe system disk and a 64 GB USB SSD (rm=0, tran=usb)."""
    sys_fake = FakeLinuxSystem(
        [
            dev(
                "nvme0n1",
                tran="nvme",
                rm=False,
                hotplug=False,
                size=512 * GB,
                model="WD Black SN850",
                serial="NVME-1",
                maj_min="259:0",
                children=[
                    part("nvme0n1p1", ["/boot/efi"], fstype="vfat"),
                    part("nvme0n1p2", ["/"], fstype="ext4"),
                ],
            ),
            dev(
                "sda",
                tran="usb",
                rm=False,  # USB SSDs often report RM=0 on Linux
                hotplug=True,
                size=64 * GB,
                model="Samsung T7",
                serial="T7-001",
                maj_min="8:0",
                children=[part("sda1", ["/media/alex/BACKUP"])],
            ),
        ]
    )
    sys_fake.add_device("nvme0n1")
    sys_fake.add_device("sda")
    sys_fake.links["/sys/block/sda"] = "/sys/devices/pci0000:00/usb2/2-1/block/sda"
    return sys_fake


def make_small_image(tmp_path: Path) -> Path:
    noise = random.Random(11)
    isc = tmp_path / "isc"
    container = tmp_path / "container"
    isc.write_bytes(noise.randbytes(MIB))
    container.write_bytes(noise.randbytes(2 * MIB))
    out = tmp_path / "disk.img"
    compose.compose(
        out,
        boot={"config.txt": b"kernel=kernel8.img\n"},
        isc=isc,
        container=container,
        boot_size=40 * MIB,
        guids=GUIDS,
    )
    return out


# ---- Machine scenarios ----


def test_laptop_with_nvme_system_disk_and_usb_ssd() -> None:
    sys_fake = laptop_system()
    host = LinuxHost(sys_fake)
    found = {d.device: d for d in host.list_drives()}
    assert found["nvme0n1"].refused and found["nvme0n1"].why == "system"
    assert not found["sda"].refused
    assert found["sda"].bus == "USB"
    assert found["sda"].name == "Samsung T7"
    assert sys_fake.any_writes() == 0


def test_system_itself_running_on_usb_ssd_is_refused() -> None:
    sys_fake = FakeLinuxSystem(
        [
            dev(
                "sda",
                tran="usb",
                rm=False,
                size=256 * GB,
                model="Crucial X9",
                serial="X9-SYS",
                maj_min="8:0",
                children=[part("sda1", ["/boot"], fstype="vfat"), part("sda2", ["/"])],
            ),
            dev("sdb", tran="usb", rm=True, size=64 * GB, model="Spare USB", serial="SPARE"),
        ]
    )
    sys_fake.add_device("sda")
    sys_fake.add_device("sdb")
    host = LinuxHost(sys_fake)
    found = {d.device: d for d in host.list_drives()}
    assert found["sda"].refused and "/" in found["sda"].refused
    assert not found["sdb"].refused
    with pytest.raises(InstallError):
        drives.choose("sda", list(found.values()))
    assert sys_fake.any_writes() == 0


def test_two_identical_usb_sticks_have_distinct_fingerprints() -> None:
    sys_fake = FakeLinuxSystem(
        [
            dev("sdb", model="Generic Flash", serial="", maj_min="8:16"),
            dev("sdc", model="Generic Flash", serial="", maj_min="8:32"),
        ]
    )
    sys_fake.add_device("sdb")
    sys_fake.add_device("sdc")
    sys_fake.links["/sys/block/sdb"] = "/sys/devices/pci0000:00/usb2/2-1/block/sdb"
    sys_fake.links["/sys/block/sdc"] = "/sys/devices/pci0000:00/usb2/2-2/block/sdc"
    listed = LinuxHost(sys_fake).list_drives()
    assert [d.device for d in listed] == ["sdb", "sdc"]
    assert all(not d.refused for d in listed)
    assert listed[0].fingerprint != listed[1].fingerprint
    assert sys_fake.any_writes() == 0


def test_card_in_builtin_reader_offered_while_emmc_refused() -> None:
    sys_fake = FakeLinuxSystem(
        [
            dev("mmcblk0", tran="mmc", rm=False, size=64 * GB, model="SDXC", maj_min="179:0"),
            dev("mmcblk1", tran="mmc", rm=False, size=64 * GB, model="eMMC", maj_min="179:32"),
        ]
    )
    sys_fake.add_device("mmcblk0")
    sys_fake.add_device("mmcblk1")
    sys_fake.files["/sys/block/mmcblk0/device/type"] = "SD"
    sys_fake.files["/sys/block/mmcblk1/device/type"] = "MMC"
    found = {d.device: d for d in LinuxHost(sys_fake).list_drives()}
    assert not found["mmcblk0"].refused and found["mmcblk0"].bus == "SD"
    assert found["mmcblk1"].refused and "MMC" in found["mmcblk1"].refused
    assert sys_fake.any_writes() == 0


def test_encrypted_home_on_second_disk_followed_through_slaves_and_holders() -> None:
    """Deep stack: /home -> dm-2 (LVM) -> dm-1 (LUKS) -> md0p1 -> md0 -> sdb1 -> sdb."""
    sys_fake = FakeLinuxSystem(
        [
            dev(
                "nvme0n1",
                tran="nvme",
                rm=False,
                size=512 * GB,
                children=[part("nvme0n1p1", ["/"])],
            ),
            # Suppose lsblk does not even nest the mapper children under sdb; sysfs slaves/holders
            # alone must still catch it!
            dev("sdb", tran="usb", rm=False, size=256 * GB, model="Home Disk", maj_min="8:16"),
            dev("sdc", tran="usb", rm=True, size=64 * GB, model="Target Stick", maj_min="8:32"),
        ]
    )
    sys_fake.add_device("nvme0n1")
    sys_fake.add_device("sdb")
    sys_fake.add_device("sdc")

    # Wire deep slaves chain from /home (253:2 -> dm-2 -> dm-1 -> md0p1 -> md0 -> sdb1 -> sdb)
    sys_fake.existing_paths.update(
        {
            "/home",
            "/sys/devices/virtual/block/dm-2",
            "/sys/devices/virtual/block/dm-1",
            "/sys/devices/virtual/block/md0",
            "/sys/devices/virtual/block/md0/md0p1",
            "/sys/devices/virtual/block/md0/md0p1/partition",
            "/sys/devices/usb/block/sdb",
            "/sys/devices/usb/block/sdb/sdb1",
            "/sys/devices/usb/block/sdb/sdb1/partition",
        }
    )
    sys_fake.stat_devs["/home"] = (253, 2)
    sys_fake.links["/sys/dev/block/253:2"] = "/sys/devices/virtual/block/dm-2"
    sys_fake.dirs["/sys/devices/virtual/block/dm-2/slaves"] = ["dm-1"]
    sys_fake.links["/sys/devices/virtual/block/dm-2/slaves/dm-1"] = (
        "/sys/devices/virtual/block/dm-1"
    )
    sys_fake.dirs["/sys/devices/virtual/block/dm-1/slaves"] = ["md0p1"]
    sys_fake.links["/sys/devices/virtual/block/dm-1/slaves/md0p1"] = (
        "/sys/devices/virtual/block/md0/md0p1"
    )
    sys_fake.dirs["/sys/devices/virtual/block/md0/slaves"] = ["sdb1"]
    sys_fake.links["/sys/devices/virtual/block/md0/slaves/sdb1"] = "/sys/devices/usb/block/sdb/sdb1"

    found = {d.device: d for d in LinuxHost(sys_fake).list_drives()}
    assert found["sdb"].refused and "/home" in found["sdb"].refused
    assert found["sdb"].why == "system"
    assert not found["sdc"].refused
    assert sys_fake.any_writes() == 0


# ---- Refusal table: one case per refusal rule ----


def _refusal_case(name: str) -> tuple[FakeLinuxSystem, str, str]:
    """Build (system, refused_device, expected_substring) for each Linux refusal rule."""
    if name == "root":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/"])])])
        s.add_device("sdb")
        return s, "sdb", "/"
    if name == "boot":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/boot"])])])
        s.add_device("sdb")
        return s, "sdb", "/boot"
    if name == "home":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/home"])])])
        s.add_device("sdb")
        return s, "sdb", "/home"
    if name == "swap-lsblk":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["[SWAP]"])])])
        s.add_device("sdb")
        return s, "sdb", "swap"
    if name == "swap-proc":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1")])])
        s.add_device("sdb")
        s.files["/proc/swaps"] = "Filename Type Size Used Priority\n/dev/sdb1 partition 1024 0 -2\n"
        return s, "sdb", "swap"
    if name == "swapfile-on-mnt":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/mnt/usb"])])])
        s.add_device("sdb")
        s.files["/proc/swaps"] = (
            "Filename Type Size Used Priority\n/mnt/usb/swapfile file 1024 0 -2\n"
        )
        return s, "sdb", "swap"
    if name == "mounted-outside-allowed":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/srv/data"])])])
        s.add_device("sdb")
        return s, "sdb", "/srv/data"
    if name == "mounted-prefix-trick":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/media2/disk"])])])
        s.add_device("sdb")
        return s, "sdb", "/media2/disk"
    if name == "lvm-child":
        s = FakeLinuxSystem(
            [dev("sdb", children=[part("sdb1", children=[part("vg-lv", kind="lvm")])])]
        )
        s.add_device("sdb")
        return s, "sdb", "LVM"
    if name == "lvm-fstype":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", fstype="LVM2_member")])])
        s.add_device("sdb")
        return s, "sdb", "LVM"
    if name == "raid-child":
        s = FakeLinuxSystem(
            [dev("sdb", children=[part("sdb1", children=[part("md0", kind="raid1")])])]
        )
        s.add_device("sdb")
        return s, "sdb", "RAID"
    if name == "raid-fstype":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", fstype="linux_raid_member")])])
        s.add_device("sdb")
        return s, "sdb", "RAID"
    if name == "dm-crypt-child":
        s = FakeLinuxSystem(
            [dev("sdb", children=[part("sdb1", children=[part("crypt0", kind="crypt")])])]
        )
        s.add_device("sdb")
        return s, "sdb", "dm-crypt"
    if name == "dm-crypt-fstype":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", fstype="crypto_LUKS")])])
        s.add_device("sdb")
        return s, "sdb", "dm-crypt"
    if name == "holders-deep":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1")])])
        s.add_device("sdb")
        s.links["/sys/block/sdb/sdb1"] = "/sys/devices/usb/block/sdb/sdb1"
        s.dirs["/sys/devices/usb/block/sdb/sdb1/holders"] = ["dm-0"]
        s.links["/sys/devices/usb/block/sdb/sdb1/holders/dm-0"] = "/sys/devices/virtual/block/dm-0"
        s.dirs["/sys/devices/virtual/block/dm-0/holders"] = ["dm-1"]
        s.files["/sys/block/dm-0/dm/uuid"] = "CRYPT-LUKS2-abc"
        s.files["/sys/block/dm-1/dm/uuid"] = "LVM-xyz"
        return s, "sdb", "dm-crypt"
    if name == "zfs":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", fstype="zfs_member")])])
        s.add_device("sdb")
        return s, "sdb", "ZFS"
    if name == "btrfs-multidisk-sysfs":
        s = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/mnt/pool"], fstype="btrfs")])])
        s.add_device("sdb")
        s.dirs["/sys/fs/btrfs"] = ["uuid-1"]
        s.dirs["/sys/fs/btrfs/uuid-1/devices"] = ["sdb1", "sdc1"]
        s.links["/sys/fs/btrfs/uuid-1/devices/sdb1"] = "/sys/devices/usb/block/sdb/sdb1"
        s.existing_paths.add("/sys/devices/usb/block/sdb/sdb1/partition")
        return s, "sdb", "multi-disk btrfs"
    if name == "btrfs-multidisk-uuid":
        s = FakeLinuxSystem(
            [
                dev("sdb", children=[part("sdb1", fstype="btrfs", uuid="shared-btrfs")]),
                dev("sdc", children=[part("sdc1", fstype="btrfs", uuid="shared-btrfs")]),
            ]
        )
        s.add_device("sdb")
        s.add_device("sdc")
        return s, "sdb", "multi-disk btrfs"
    if name == "loop-backing-file":
        s = FakeLinuxSystem(
            [
                dev("sdb", children=[part("sdb1", ["/mnt/usb"])]),
                dev("loop0", kind="loop", tran=None, size=4 * GB),
            ]
        )
        s.add_device("sdb")
        s.files["/sys/block/loop0/loop/backing_file"] = "/mnt/usb/root.img"
        return s, "sdb", "backing file"
    if name == "read-only-lsblk":
        s = FakeLinuxSystem([dev("sdb", ro=True)])
        s.add_device("sdb")
        return s, "sdb", "read-only"
    if name == "read-only-sysfs":
        s = FakeLinuxSystem([dev("sdb", ro=False)])
        s.add_device("sdb")
        s.files["/sys/block/sdb/ro"] = "1"
        return s, "sdb", "read-only"
    if name == "not-removable-not-usb-sata":
        s = FakeLinuxSystem([dev("sda", tran="sata", rm=False, hotplug=False)])
        s.add_device("sda")
        return s, "sda", "not removable and not USB"
    if name == "not-removable-not-usb-nvme":
        s = FakeLinuxSystem([dev("nvme1n1", tran="nvme", rm=False, hotplug=False)])
        s.add_device("nvme1n1")
        return s, "nvme1n1", "NVMe"
    if name == "size-zero":
        s = FakeLinuxSystem([dev("sdb", size=0)])
        s.add_device("sdb")
        return s, "sdb", "size 0"
    if name == "wrong-sector-size":
        s = FakeLinuxSystem([dev("sdb", log_sec=4096)])
        s.add_device("sdb")
        return s, "sdb", "4096"
    if name == "too-small":
        s = FakeLinuxSystem([dev("sdb", size=16 * GB)])
        s.add_device("sdb")
        return s, "sdb", "too small"
    if name == "loop-device":
        s = FakeLinuxSystem([dev("loop0", kind="loop", tran=None)])
        s.add_device("loop0")
        return s, "loop0", "loop"
    if name == "partition-top-level":
        s = FakeLinuxSystem([dev("sdb1", kind="part")])
        s.add_device("sdb1")
        return s, "sdb1", "not a whole disk"
    raise AssertionError(name)


@pytest.mark.parametrize(
    "case",
    [
        "root",
        "boot",
        "home",
        "swap-lsblk",
        "swap-proc",
        "swapfile-on-mnt",
        "mounted-outside-allowed",
        "mounted-prefix-trick",
        "lvm-child",
        "lvm-fstype",
        "raid-child",
        "raid-fstype",
        "dm-crypt-child",
        "dm-crypt-fstype",
        "holders-deep",
        "zfs",
        "btrfs-multidisk-sysfs",
        "btrfs-multidisk-uuid",
        "loop-backing-file",
        "read-only-lsblk",
        "read-only-sysfs",
        "not-removable-not-usb-sata",
        "not-removable-not-usb-nvme",
        "size-zero",
        "wrong-sector-size",
        "too-small",
        "loop-device",
        "partition-top-level",
    ],
)
def test_every_linux_refusal_refuses_with_reason_and_writes_nothing(case: str) -> None:
    sys_fake, device_name, expected = _refusal_case(case)
    host = LinuxHost(sys_fake)
    listed = host.list_drives()
    by_name = {d.device: d for d in listed}
    assert by_name[device_name].refused, f"{case} should be refused"
    assert expected.lower() in by_name[device_name].refused.lower(), (
        f"{case}: {expected!r} not in {by_name[device_name].refused!r}"
    )
    with pytest.raises(InstallError) as err:
        drives.choose(device_name, listed)
    assert err.value.code == EXIT_REFUSED
    assert sys_fake.any_writes() == 0


@pytest.mark.parametrize("mount", ["/media/user/USB", "/run/media/user/USB", "/mnt/usb"])
def test_allowed_mount_prefixes_are_offered_and_single_disk_btrfs_passes(mount: str) -> None:
    sys_fake = FakeLinuxSystem(
        [dev("sdb", children=[part("sdb1", [mount], fstype="btrfs", uuid="solo-uuid")])]
    )
    sys_fake.add_device("sdb")
    sys_fake.dirs["/sys/fs/btrfs"] = ["solo-uuid"]
    sys_fake.dirs["/sys/fs/btrfs/solo-uuid/devices"] = ["sdb1"]
    listed = LinuxHost(sys_fake).list_drives()
    assert not listed[0].refused


# ---- lsblk edge cases ----


def test_lsblk_failure_empty_output_and_unknown_columns() -> None:
    sys_fail = FakeLinuxSystem()
    sys_fail.lsblk_override = lambda _cmd: (1, "", "lsblk: fatal error")
    with pytest.raises(InstallError, match="lsblk failed"):
        LinuxHost(sys_fail).list_drives()

    sys_empty = FakeLinuxSystem()
    sys_empty.lsblk_override = lambda _cmd: (0, "   \n", "")
    with pytest.raises(InstallError, match="printed nothing"):
        LinuxHost(sys_empty).list_drives()

    sys_bad_json = FakeLinuxSystem()
    sys_bad_json.lsblk_override = lambda _cmd: (0, "{broken", "")
    with pytest.raises(InstallError, match="could not be read"):
        LinuxHost(sys_bad_json).list_drives()

    # Older util-linux rejects MOUNTPOINTS as unknown column, succeeds on MOUNTPOINT with strings
    # and even returns an unexpected extra column.
    old_output = {
        "blockdevices": [
            {
                "name": "sdb",
                "kname": "sdb",
                "maj:min": "8:16",
                "type": "disk",
                "tran": "usb",
                "rm": "1",
                "ro": "0",
                "size": str(64 * GB),
                "log-sec": "512",
                "model": "Old Stick",
                "serial": "OLD1",
                "mountpoint": None,
                "future-unknown-col": "ignored",
            }
        ]
    }
    sys_old = FakeLinuxSystem()

    def old_lsblk(cmd: list[str]) -> tuple[int, str, str]:
        cols = cmd[-1]
        if "MOUNTPOINTS" in cols or "HOTPLUG" in cols:
            return 1, "", "lsblk: unknown column: MOUNTPOINTS"
        return 0, json.dumps(old_output), ""

    sys_old.lsblk_override = old_lsblk
    listed = LinuxHost(sys_old).list_drives()
    assert len(listed) == 1 and not listed[0].refused and listed[0].name == "Old Stick"

    # All column sets rejected as unknown -> fail closed
    sys_unknown = FakeLinuxSystem()
    sys_unknown.lsblk_override = lambda _cmd: (1, "", "lsblk: unknown column: FOO")
    with pytest.raises(InstallError, match="lsblk failed"):
        LinuxHost(sys_unknown).list_drives()


# ---- Unmount (umount & udisksctl), admin check, O_EXCL, BLKFLSBUF, BLKRRPART ----


def test_unmount_uses_umount_and_falls_back_to_udisksctl() -> None:
    sys_fake = FakeLinuxSystem(
        [
            dev(
                "sdb",
                children=[
                    part("sdb1", ["/media/user/USB"]),
                    part("sdb2", ["/media/user/USB/nested"]),
                ],
            )
        ]
    )
    sys_fake.add_device("sdb")
    host = LinuxHost(sys_fake)

    # First: umount succeeds, deepest mountpoint unmounted first
    host.unmount("sdb")
    umount_cmds = [c for c in sys_fake.commands if c[0] == "umount"]
    assert umount_cmds == [["umount", "/media/user/USB/nested"], ["umount", "/media/user/USB"]]

    # Second: umount fails -> udisksctl fallback succeeds
    sys_fake.commands.clear()
    sys_fake.umount_rc = 1
    sys_fake.umount_err = "must be superuser"
    sys_fake.udisks_rc = 0
    host.unmount("sdb")
    udisks_cmds = [c for c in sys_fake.commands if c[0] == "udisksctl"]
    assert udisks_cmds == [
        ["udisksctl", "unmount", "-b", "/dev/sdb2", "--no-user-interaction"],
        ["udisksctl", "unmount", "-b", "/dev/sdb1", "--no-user-interaction"],
    ]

    # Third: both fail -> refused
    sys_fake.udisks_rc = 1
    sys_fake.udisks_err = "target is busy"
    with pytest.raises(InstallError, match="could not be unmounted"):
        host.unmount("sdb")
    assert sys_fake.any_writes() == 0


def test_unmount_refuses_disallowed_mountpoint() -> None:
    sys_fake = FakeLinuxSystem([dev("sdb", children=[part("sdb1", ["/srv/important"])])])
    sys_fake.add_device("sdb")
    with pytest.raises(InstallError, match="/srv/important"):
        LinuxHost(sys_fake).unmount("sdb")
    assert not any(c[0] in ("umount", "udisksctl") for c in sys_fake.commands)
    assert sys_fake.any_writes() == 0


def test_no_administrator_never_runs_sudo_and_writes_nothing() -> None:
    sys_fake = laptop_system()
    sys_fake.euid = 1000
    host = LinuxHost(sys_fake)
    assert not host.is_admin()
    assert "sudo" in host.how_to_be_admin()
    with (
        pytest.raises(InstallError, match="permission denied") as err,
        host.open_for_writing("/dev/sda"),
    ):
        pass
    assert err.value.key == "not-allowed"
    assert "sudo" in err.value.hint
    assert not any(c[0] == "sudo" for c in sys_fake.commands)
    assert sys_fake.any_writes() == 0


def test_busy_device_on_o_excl_refuses_without_writing() -> None:
    sys_fake = laptop_system()
    sys_fake.devices["/dev/sda"].busy = True
    host = LinuxHost(sys_fake)
    with pytest.raises(InstallError, match="O_EXCL") as err, host.open_for_writing("/dev/sda"):
        pass
    assert err.value.key == "in-use"
    assert sys_fake.any_writes() == 0


def test_full_write_sync_drop_cache_read_back_and_reread_partitions(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size + 2 * MIB
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    sys_fake = FakeLinuxSystem(
        [
            dev(
                "sdb",
                size=size,
                model="USB SSD",
                serial="LIN-SSD",
                children=[part("sdb1", ["/mnt/u"])],
            )
        ]
    )
    bd = sys_fake.add_device("sdb", size=size, max_write=256 * 1024)
    host = LinuxHost(sys_fake)
    chosen = host.list_drives(needed=image.stat().st_size)[0]

    drives.write_on_drive(image, "sdb", chosen.fingerprint, current_host=host)

    assert not bd.opened
    assert bd.syncs >= 3  # tail sync, head sync, drop_cache sync, close sync
    assert BLKFLSBUF in bd.ioctls
    assert BLKRRPART in bd.ioctls
    assert bd.ioctls.index(BLKFLSBUF) < bd.ioctls.index(BLKRRPART)
    assert gpt.read(io.BytesIO(bd.data), size // gpt.SECTOR).sectors == size // gpt.SECTOR


def test_linux_read_back_catches_one_flipped_bit(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    sys_fake = FakeLinuxSystem([dev("sdb", size=size, model="USB SSD", serial="LIN-FLIP")])
    bd = sys_fake.add_device("sdb", size=size, flip_on_read_at=MIB + 4097)
    host = LinuxHost(sys_fake)
    chosen = host.list_drives(needed=size)[0]

    with pytest.raises(InstallError, match="does not give back") as err:
        drives.write_on_drive(image, "sdb", chosen.fingerprint, current_host=host)
    assert err.value.code == EXIT_CHECK
    assert BLKFLSBUF in bd.ioctls
    assert BLKRRPART not in bd.ioctls  # write did not succeed cleanly


def test_linux_missing_tools() -> None:
    sys_fake = FakeLinuxSystem()
    assert LinuxHost(sys_fake).missing_tools() == []
    sys_fake.tools = {"udisksctl"}
    assert LinuxHost(sys_fake).missing_tools() == ["lsblk"]
    sys_fake.tools = {"lsblk"}
    assert LinuxHost(sys_fake).missing_tools() == ["umount"]


def test_linux_drive_swapped_between_choice_and_opening_writes_nothing(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)

    sys_fake = FakeLinuxSystem([dev("sdb", size=size, model="USB A", serial="SER-A")])
    sys_fake.add_device("sdb", size=size)
    host = LinuxHost(sys_fake)
    chosen = host.list_drives(needed=size)[0]

    # Another stick takes sdb before opening
    sys_fake.blockdevices[0]["serial"] = "SER-B"
    with pytest.raises(InstallError, match="another drive"):
        drives.write_on_drive(image, "sdb", chosen.fingerprint, current_host=host)
    assert sys_fake.any_writes() == 0


def test_linux_mapper_symlink_in_proc_mounts_is_followed_to_disk() -> None:
    sys_fake = FakeLinuxSystem(
        [
            dev("nvme0n1", tran="nvme", rm=False, children=[part("nvme0n1p1", ["/"])]),
            dev("sdb", tran="usb", rm=False, model="Encrypted Home"),
        ]
    )
    sys_fake.add_device("sdb")
    sys_fake.files["/proc/mounts"] = "/dev/mapper/vg-home /home ext4 rw 0 0\n"
    sys_fake.links["/dev/mapper/vg-home"] = "/dev/dm-0"
    sys_fake.links["/sys/block/dm-0"] = "/sys/devices/virtual/block/dm-0"
    sys_fake.dirs["/sys/devices/virtual/block/dm-0/slaves"] = ["sdb1"]
    sys_fake.links["/sys/devices/virtual/block/dm-0/slaves/sdb1"] = (
        "/sys/devices/usb/block/sdb/sdb1"
    )
    sys_fake.existing_paths.add("/sys/devices/usb/block/sdb/sdb1/partition")
    found = {d.device: d for d in LinuxHost(sys_fake).list_drives()}
    assert found["sdb"].refused and "/home" in found["sdb"].refused
    assert sys_fake.any_writes() == 0


# ---- the disk of the running system, when Linux does not name it ----


def usb_stick() -> dict[str, Any]:
    return dev("sdb", tran="usb", rm=True, size=64 * GB, model="Stick", serial="S-2")


@pytest.mark.parametrize("mounts", ["", "/dev/unknown9 / ext4 rw 0 0\n", "none / btrfs rw 0 0\n"])
def test_nothing_is_offered_when_the_disk_of_the_system_is_not_known(mounts: str) -> None:
    fake = FakeLinuxSystem([usb_stick()])
    fake.live = False
    fake.files["/proc/mounts"] = mounts
    with pytest.raises(InstallError, match="nothing is offered"):
        LinuxHost(fake).list_drives()


def test_a_live_system_has_no_disk_of_its_own_and_its_medium_is_refused() -> None:
    medium = dev("sda", tran="usb", rm=True, size=64 * GB, model="Live", serial="S-1")
    medium["mountpoints"] = ["/cdrom"]
    fake = FakeLinuxSystem([medium, usb_stick()])
    found = {drive.device: drive.refused for drive in LinuxHost(fake).list_drives()}
    assert "mounted at /cdrom" in found["sda"]
    assert found["sdb"] == ""


def test_a_drive_that_cannot_be_ejected_is_no_failure(capsys: pytest.CaptureFixture[str]) -> None:
    fake = FakeLinuxSystem([usb_stick()])
    fake.eject_rc = 1
    assert LinuxHost(fake).eject("sdb") is False
    fake.eject_rc = 0
    assert LinuxHost(fake).eject("sdb") is True
    assert "could not be ejected" in capsys.readouterr().err
