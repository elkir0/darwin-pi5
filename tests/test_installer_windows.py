"""Windows 10/11 host tests: binary Win32 structs, refusal table, volume locking and AlignedDrive.

Uses a pure in-memory FakeWin32System and strict sector-aligned fake device; never calls
ctypes.WinDLL or opens any real device.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import ctypes
import io
import random
import struct
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pytest

from tools.installer import compose, drives, gpt
from tools.installer.common import EXIT_CHECK, EXIT_REFUSED, InstallError
from tools.installer.hosts.windows import (
    BUS_TYPE_FILE_BACKED_VIRTUAL,
    BUS_TYPE_MMC,
    BUS_TYPE_NVME,
    BUS_TYPE_SATA,
    BUS_TYPE_SCSI,
    BUS_TYPE_SD,
    BUS_TYPE_SPACES,
    BUS_TYPE_USB,
    BUS_TYPE_VIRTUAL,
    ERROR_ACCESS_DENIED,
    ERROR_FILE_NOT_FOUND,
    ERROR_SHARING_VIOLATION,
    ERROR_WRITE_PROTECT,
    FILE_FLAG_NO_BUFFERING,
    FILE_FLAG_WRITE_THROUGH,
    FSCTL_DISMOUNT_VOLUME,
    FSCTL_LOCK_VOLUME,
    GPT_LDM_DATA_GUID,
    GPT_LDM_METADATA_GUID,
    GPT_STORAGE_SPACES_GUID,
    IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
    IOCTL_DISK_GET_DRIVE_LAYOUT_EX,
    IOCTL_DISK_IS_WRITABLE,
    IOCTL_DISK_UPDATE_PROPERTIES,
    IOCTL_STORAGE_EJECT_MEDIA,
    IOCTL_STORAGE_GET_DEVICE_NUMBER,
    IOCTL_STORAGE_QUERY_PROPERTY,
    IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
    MBR_PARTITION_LDM,
    PARTITION_STYLE_GPT,
    PARTITION_STYLE_MBR,
    AlignedDrive,
    Win32Error,
    Win32System,
    WindowsHost,
    parse_drive_geometry_ex,
    parse_drive_layout_ex,
    parse_storage_device_descriptor,
    parse_storage_device_number,
    parse_volume_disk_extents,
)

GB = 10**9
MIB = 1 << 20
GUIDS = [f"{number:08X}-0000-4000-8000-000000000000" for number in range(1, 5)]


# ---- binary Win32 struct builders (matching winioctl.h layouts) ----


def pack_storage_descriptor(
    *,
    bus_type: int = BUS_TYPE_USB,
    removable: bool = True,
    vendor: str = "SanDisk",
    product: str = "Extreme",
    revision: str = "1.0",
    serial: str = "WIN-001",
) -> bytes:
    header_size = 36
    strings = bytearray()

    def add(text: str) -> int:
        if not text:
            return 0
        off = header_size + len(strings)
        strings.extend(text.encode("ascii") + b"\x00")
        return off

    v_off = add(vendor)
    p_off = add(product)
    r_off = add(revision)
    s_off = add(serial)
    total = header_size + len(strings)
    header = struct.pack(
        "<IIBBBBIIIIII",
        header_size,
        total,
        0,
        0,
        int(removable),
        0,
        v_off,
        p_off,
        r_off,
        s_off,
        bus_type,
        len(strings),
    )
    return header + bytes(strings)


def pack_geometry_ex(size: int, bytes_per_sector: int = 512) -> bytes:
    cyl = size // max(bytes_per_sector, 1)
    return struct.pack("<qIIIIq", cyl, 12, 1, 1, bytes_per_sector, size)


def pack_device_number(disk_num: int, part_num: int = 0) -> bytes:
    return struct.pack("<III", 7, disk_num, part_num)


def pack_volume_extents(disks: list[int]) -> bytes:
    body = bytearray(struct.pack("<II", len(disks), 0))
    for disk_num in disks:
        body.extend(struct.pack("<IIqq", disk_num, 0, MIB, 10 * MIB))
    return bytes(body)


def pack_drive_layout_mbr(part_types: list[int]) -> bytes:
    header = bytearray(48)
    struct.pack_into("<II", header, 0, PARTITION_STYLE_MBR, len(part_types))
    for index, ptype in enumerate(part_types):
        entry = bytearray(144)
        struct.pack_into("<I", entry, 0, PARTITION_STYLE_MBR)
        struct.pack_into("<I", entry, 24, index + 1)
        entry[32] = ptype
        header.extend(entry)
    return bytes(header)


def pack_drive_layout_gpt(part_guids: list[str]) -> bytes:
    header = bytearray(48)
    struct.pack_into("<II", header, 0, PARTITION_STYLE_GPT, len(part_guids))
    for index, guid_str in enumerate(part_guids):
        entry = bytearray(144)
        struct.pack_into("<I", entry, 0, PARTITION_STYLE_GPT)
        struct.pack_into("<I", entry, 24, index + 1)
        entry[32:48] = uuid.UUID(guid_str).bytes_le
        header.extend(entry)
    return bytes(header)


# ---- Fake Win32 system with strict sector-aligned device ----


@dataclass
class FakeDisk:
    number: int
    bus_type: int = BUS_TYPE_USB
    removable: bool = True
    vendor: str = "SanDisk"
    product: str = "Extreme"
    revision: str = "1.0"
    serial: str = "WIN-001"
    size: int = 64 * GB
    sector: int = 512
    writable: bool = True
    layout: bytes = b""
    backing_size: int = 0  # non-zero allocates an actual byte buffer for read/write tests
    data: bytearray = field(default_factory=bytearray)
    max_write: int = 0
    zero_write: bool = False
    flip_on_read_at: int = -1
    eject_fails: bool = False
    writes: int = 0
    flushes: int = 0
    update_properties_calls: int = 0
    open_flags_seen: list[int] = field(default_factory=list)
    volume_locks_active_during_writes: list[bool] = field(default_factory=list)
    volume_locks_active_during_reads: list[bool] = field(default_factory=list)

    def __post_init__(self) -> None:
        if self.backing_size and not self.data:
            self.data = bytearray(self.backing_size)


@dataclass
class FakeVolume:
    guid_path: str  # e.g. \\?\Volume{...}\
    disks: list[int]
    mounts: list[str] = field(default_factory=list)
    lock_error: int = 0
    dismount_error: int = 0
    locked: bool = False
    lock_handle: int | None = None
    dismounted: bool = False
    lock_calls: int = 0
    dismount_calls: int = 0


class FakeWin32System(Win32System):
    """Virtual Windows 10/11 system with strict alignment checks on ReadFile/WriteFile."""

    def __init__(self) -> None:
        self.disks: dict[int, FakeDisk] = {}
        self.volumes: dict[str, FakeVolume] = {}
        self.win_dir: str = r"C:\Windows"
        self.sys_part_nt: str = ""
        self.sys_part_disks: list[int] = []
        self.pagefiles: list[str] = []
        self.admin: bool = True
        self._handles: dict[int, tuple[str, Any]] = {}
        self._next_handle = 1000
        self.events: list[str] = []
        # What the engine of the window asks of the computer: Windows 11 on an Intel PC, run by
        # an administrator, whose user is in Guadeloupe and reads French.
        self.version: tuple[int, int, int, int] = (10, 0, 26100, 0)
        self.processor = "AMD64"
        self.time_zone = "SA Western Standard Time"
        self.geo = "GP"
        self.icu: dict[tuple[str, str], str] = {
            ("SA Western Standard Time", "GP"): "America/Guadeloupe",
            ("Romance Standard Time", "FR"): "Europe/Paris",
            ("UTC", "GP"): "Etc/UTC",
            ("UTC", ""): "Etc/UTC",
        }
        self.locale = "fr_GP"
        self.drives_fixed: list[tuple[str, int, str]] = [("C:\\", 512 * GB, "NTFS")]
        self.ours: set[str] = set()  # the letters whose disk has a work folder of an engine

    def add_disk(self, disk: FakeDisk) -> FakeDisk:
        self.disks[disk.number] = disk
        return disk

    def add_volume(self, volume: FakeVolume) -> FakeVolume:
        self.volumes[volume.guid_path] = volume
        return volume

    def any_writes(self) -> int:
        return sum(d.writes for d in self.disks.values())

    def _vol_for_path(self, path: str) -> FakeVolume | None:
        norm = path.rstrip("\\")
        for vol in self.volumes.values():
            if vol.guid_path.rstrip("\\").lower() == norm.lower():
                return vol
            for m in vol.mounts:
                if f"\\\\.\\{m.rstrip(chr(92))}".lower() == norm.lower():
                    return vol
        return None

    def _all_volumes_locked_for_disk(self, disk_num: int) -> bool:
        vols = [v for v in self.volumes.values() if disk_num in v.disks]
        return all(v.locked and v.dismounted for v in vols)

    def physical_drive_numbers(self) -> list[int]:
        return sorted(self.disks)

    def create_file(self, path: str, access: int, share: int, flags: int = 0) -> int:
        writing = bool(access & 0x40000000)
        if writing and not self.admin:
            raise Win32Error(ERROR_ACCESS_DENIED, "Access is denied")

        if self.sys_part_nt and path.lower() == f"\\\\.\\globalroot{self.sys_part_nt}".lower():
            h = self._next_handle
            self._next_handle += 1
            self._handles[h] = ("syspart", list(self.sys_part_disks))
            return h

        vol = self._vol_for_path(path)
        if vol is not None:
            h = self._next_handle
            self._next_handle += 1
            self._handles[h] = ("volume", vol)
            if writing:
                self.events.append(f"open-vol:{vol.guid_path}")
            return h

        lower = path.lower()
        if lower.startswith("\\\\.\\physicaldrive"):
            num = int(lower.removeprefix("\\\\.\\physicaldrive"))
            if num not in self.disks:
                raise Win32Error(ERROR_FILE_NOT_FOUND, "Not found")
            disk = self.disks[num]
            if writing:
                disk.open_flags_seen.append(flags)
                self.events.append(f"open-disk:{num}")
            h = self._next_handle
            self._next_handle += 1
            self._handles[h] = ("disk", disk)
            return h

        raise Win32Error(ERROR_FILE_NOT_FOUND, f"Unknown path {path}")

    def close_handle(self, handle: int) -> None:
        kind, obj = self._handles.pop(handle)
        if kind == "volume":
            # Only closing the handle that acquired FSCTL_LOCK_VOLUME releases the lock.
            if obj.locked and obj.lock_handle == handle:
                obj.locked = False
                obj.lock_handle = None
                self.events.append(f"close-vol:{obj.guid_path}")
        elif kind == "disk" and obj.open_flags_seen:
            self.events.append(f"close-disk:{obj.number}")

    def device_io_control(
        self, handle: int, code: int, in_data: bytes = b"", out_size: int = 0
    ) -> bytes:
        kind, obj = self._handles[handle]
        if kind == "syspart":
            if code == IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
                return pack_volume_extents(obj)
            raise Win32Error(1, "unsupported")
        if kind == "volume":
            vol: FakeVolume = obj
            if code == IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
                return pack_volume_extents(vol.disks)
            if code == FSCTL_LOCK_VOLUME:
                vol.lock_calls += 1
                self.events.append(f"lock:{vol.guid_path}")
                if vol.lock_error:
                    raise Win32Error(vol.lock_error, "Volume in use")
                vol.locked = True
                vol.lock_handle = handle
                return b""
            if code == FSCTL_DISMOUNT_VOLUME:
                vol.dismount_calls += 1
                self.events.append(f"dismount:{vol.guid_path}")
                if vol.dismount_error:
                    raise Win32Error(vol.dismount_error, "Dismount failed")
                vol.dismounted = True
                return b""
            raise Win32Error(1, f"unexpected volume ioctl 0x{code:x}")
        if kind == "disk":
            disk: FakeDisk = obj
            if code == IOCTL_STORAGE_QUERY_PROPERTY:
                return pack_storage_descriptor(
                    bus_type=disk.bus_type,
                    removable=disk.removable,
                    vendor=disk.vendor,
                    product=disk.product,
                    revision=disk.revision,
                    serial=disk.serial,
                )
            if code == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
                return pack_geometry_ex(disk.size, disk.sector)
            if code == IOCTL_STORAGE_GET_DEVICE_NUMBER:
                return pack_device_number(disk.number)
            if code == IOCTL_DISK_IS_WRITABLE:
                if not disk.writable:
                    raise Win32Error(ERROR_WRITE_PROTECT, "Write protected")
                return b""
            if code == IOCTL_DISK_GET_DRIVE_LAYOUT_EX:
                if disk.layout:
                    return disk.layout
                return pack_drive_layout_gpt([])
            if code == IOCTL_DISK_UPDATE_PROPERTIES:
                disk.update_properties_calls += 1
                self.events.append(f"update-properties:{disk.number}")
                return b""
            if code == IOCTL_STORAGE_EJECT_MEDIA:
                if disk.eject_fails:
                    raise Win32Error(1, "Eject not supported")
                self.events.append(f"eject:{disk.number}")
                return b""
            raise Win32Error(1, f"unexpected disk ioctl 0x{code:x}")
        raise Win32Error(1, "bad handle")

    def read_file(self, handle: int, offset: int, aligned_buf: Any, length: int) -> int:
        kind, disk = self._handles[handle]
        assert kind == "disk"
        # Enforce strict FILE_FLAG_NO_BUFFERING alignment rules!
        assert offset % disk.sector == 0, f"unaligned read offset {offset}"
        assert length % disk.sector == 0, f"unaligned read length {length}"
        assert ctypes.addressof(aligned_buf) % disk.sector == 0, "unaligned read buffer address"
        disk.volume_locks_active_during_reads.append(self._all_volumes_locked_for_disk(disk.number))
        end = min(len(disk.data), offset + length)
        chunk = bytearray(disk.data[offset:end])
        if offset <= disk.flip_on_read_at < end:
            chunk[disk.flip_on_read_at - offset] ^= 0x01
        got = len(chunk)
        memoryview(aligned_buf).cast("B")[:got] = chunk
        return got

    def write_file(self, handle: int, offset: int, aligned_buf: Any, length: int) -> int:
        kind, disk = self._handles[handle]
        assert kind == "disk"
        # Enforce strict FILE_FLAG_NO_BUFFERING alignment rules!
        assert offset % disk.sector == 0, f"unaligned write offset {offset}"
        assert length % disk.sector == 0, f"unaligned write length {length}"
        assert ctypes.addressof(aligned_buf) % disk.sector == 0, "unaligned write buffer address"
        disk.volume_locks_active_during_writes.append(
            self._all_volumes_locked_for_disk(disk.number)
        )
        if disk.zero_write:
            return 0
        count = length
        if disk.max_write > 0:
            count = min(count, disk.max_write)
        disk.data[offset : offset + count] = memoryview(aligned_buf).cast("B")[:count]
        disk.writes += 1
        return count

    def flush_file_buffers(self, handle: int) -> None:
        kind, disk = self._handles[handle]
        assert kind == "disk"
        disk.flushes += 1
        self.events.append(f"flush:{disk.number}")

    def list_volumes(self) -> list[str]:
        return list(self.volumes)

    def volume_mount_points(self, volume_name: str) -> list[str]:
        vol = self.volumes.get(volume_name)
        return list(vol.mounts) if vol else []

    def windows_directory(self) -> str:
        return self.win_dir

    def system_partition_path(self) -> str:
        return self.sys_part_nt

    def pagefile_paths(self) -> list[str]:
        return list(self.pagefiles)

    def is_admin(self) -> bool:
        return self.admin

    # ---- what the engine of the window asks (tests/test_installer_service_windows.py) ----

    def windows_version(self) -> tuple[int, int, int, int]:
        return self.version

    def time_zone_key_name(self) -> str:
        return self.time_zone

    def machine(self) -> str:
        return self.processor

    def region(self) -> str:
        return self.geo

    def icu_zone(self, windows_zone: str, region: str) -> str:
        self.events.append(f"icu:{windows_zone}:{region}")
        return self.icu.get((windows_zone, region), "")

    def user_locale(self) -> str:
        return self.locale

    def fixed_drives(self) -> list[tuple[str, int, str]]:
        return list(self.drives_fixed)

    def work_folder_of_ours(self, letter: str) -> bool:
        return letter in self.ours


def base_windows_pc() -> FakeWin32System:
    """Windows 11 laptop: NVMe Disk 0 (C:\\Windows) + USB SSD Disk 1 (E:\\)."""
    sys_fake = FakeWin32System()
    sys_fake.add_disk(
        FakeDisk(
            0,
            bus_type=BUS_TYPE_NVME,
            removable=False,
            vendor="WD",
            product="SN850",
            size=512 * GB,
            serial="NV0",
        )
    )
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{win}\\", [0], ["C:\\"]))
    sys_fake.add_disk(
        FakeDisk(
            1,
            bus_type=BUS_TYPE_USB,
            removable=False,
            vendor="Samsung",
            product="T7",
            size=64 * GB,
            serial="T7-1",
        )
    )
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{usb1}\\", [1], ["E:\\"]))
    return sys_fake


def make_small_image(tmp_path: Path) -> Path:
    noise = random.Random(19)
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


# ---- Binary Win32 struct parsing ----


def test_win32_binary_struct_parsers() -> None:
    desc = parse_storage_device_descriptor(
        pack_storage_descriptor(
            bus_type=BUS_TYPE_USB,
            removable=True,
            vendor="SanDisk",
            product="Pro",
            revision="2.1",
            serial="XYZ9",
        )
    )
    assert desc.bus_type == BUS_TYPE_USB
    assert desc.removable is True
    assert (desc.vendor, desc.product, desc.revision, desc.serial) == (
        "SanDisk",
        "Pro",
        "2.1",
        "XYZ9",
    )

    geom = parse_drive_geometry_ex(pack_geometry_ex(64 * GB, 512))
    assert geom.disk_size == 64 * GB and geom.bytes_per_sector == 512

    dnum = parse_storage_device_number(pack_device_number(3, 1))
    assert (dnum.device_number, dnum.partition_number) == (3, 1)

    extents = parse_volume_disk_extents(pack_volume_extents([1, 2]))
    assert [e.disk_number for e in extents] == [1, 2]

    mbr_ldm = parse_drive_layout_ex(pack_drive_layout_mbr([0x07, MBR_PARTITION_LDM]))
    assert mbr_ldm.is_dynamic and not mbr_ldm.is_storage_spaces

    gpt_spaces = parse_drive_layout_ex(pack_drive_layout_gpt([GPT_STORAGE_SPACES_GUID]))
    assert gpt_spaces.is_storage_spaces and not gpt_spaces.is_dynamic
    assert len(gpt_spaces.identity) == 32 and len(mbr_ldm.identity) == 8


# ---- Machine scenarios ----


def test_windows_laptop_with_nvme_and_usb_ssd() -> None:
    sys_fake = base_windows_pc()
    found = {d.device: d for d in WindowsHost(sys_fake).list_drives()}
    assert found["PhysicalDrive0"].refused and found["PhysicalDrive0"].why == "system"
    assert not found["PhysicalDrive1"].refused
    assert found["PhysicalDrive1"].bus == "USB"
    assert found["PhysicalDrive1"].name == "Samsung T7"
    assert sys_fake.any_writes() == 0


def test_windows_system_itself_on_usb_ssd_is_refused() -> None:
    sys_fake = FakeWin32System()
    sys_fake.add_disk(
        FakeDisk(0, bus_type=BUS_TYPE_USB, removable=False, product="WinToGo", serial="WTG")
    )
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{wtg}\\", [0], ["C:\\"]))
    sys_fake.add_disk(
        FakeDisk(1, bus_type=BUS_TYPE_USB, removable=True, product="Target", serial="TGT")
    )
    found = {d.device: d for d in WindowsHost(sys_fake).list_drives()}
    assert found["PhysicalDrive0"].refused and "Windows folder" in found["PhysicalDrive0"].refused
    assert not found["PhysicalDrive1"].refused
    assert sys_fake.any_writes() == 0


def test_windows_two_identical_usb_sticks_have_distinct_fingerprints() -> None:
    sys_fake = base_windows_pc()
    sys_fake.disks.pop(1)
    sys_fake.add_disk(FakeDisk(1, vendor="Generic", product="Flash", serial=""))
    sys_fake.add_disk(FakeDisk(2, vendor="Generic", product="Flash", serial=""))
    listed = [d for d in WindowsHost(sys_fake).list_drives() if not d.refused]
    assert [d.device for d in listed] == ["PhysicalDrive1", "PhysicalDrive2"]
    assert listed[0].fingerprint != listed[1].fingerprint
    assert sys_fake.any_writes() == 0


def test_windows_card_in_builtin_reader_offered_while_nonremovable_mmc_refused() -> None:
    sys_fake = base_windows_pc()
    sys_fake.add_disk(
        FakeDisk(2, bus_type=BUS_TYPE_SD, removable=True, product="SD Card", serial="SD1")
    )
    sys_fake.add_disk(
        FakeDisk(3, bus_type=BUS_TYPE_MMC, removable=True, product="MMC Reader", serial="MMC-R")
    )
    sys_fake.add_disk(
        FakeDisk(4, bus_type=BUS_TYPE_MMC, removable=False, product="BuiltIn eMMC", serial="EMMC")
    )
    found = {d.device: d for d in WindowsHost(sys_fake).list_drives()}
    assert not found["PhysicalDrive2"].refused
    assert not found["PhysicalDrive3"].refused
    assert found["PhysicalDrive4"].refused and "MMC" in found["PhysicalDrive4"].refused
    assert sys_fake.any_writes() == 0


# ---- Refusal table: one case per refusal rule ----


def _win_refusal_case(case: str) -> tuple[FakeWin32System, str, str]:
    s = base_windows_pc()
    s.disks.pop(1)
    s.volumes.pop("\\\\?\\Volume{usb1}\\", None)
    if case == "windows-folder":
        return s, "PhysicalDrive0", "Windows folder"
    if case == "system-partition":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, product="Boot USB", serial="SYS1"))
        s.sys_part_nt = r"\Device\HarddiskVolume2"
        s.sys_part_disks = [1]
        return s, "PhysicalDrive1", "system partition"
    if case == "pagefile":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, product="Page USB", serial="PG1"))
        s.add_volume(FakeVolume("\\\\?\\Volume{pg}\\", [1], ["D:\\"]))
        s.pagefiles = [r"\??\D:\pagefile.sys"]
        return s, "PhysicalDrive1", "page file"
    if case == "drive-letter-not-usb-or-sd":
        s.add_disk(
            FakeDisk(1, bus_type=BUS_TYPE_SATA, removable=False, product="Data HDD", serial="S1")
        )
        s.add_volume(FakeVolume("\\\\?\\Volume{d}\\", [1], ["D:\\"]))
        return s, "PhysicalDrive1", "drive letter"
    if case == "drive-letter-on-mmc":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_MMC, removable=True, product="MMC", serial="M1"))
        s.add_volume(FakeVolume("\\\\?\\Volume{m}\\", [1], ["F:\\"]))
        return s, "PhysicalDrive1", "drive letter"
    if case == "dynamic-mbr":
        s.add_disk(
            FakeDisk(1, bus_type=BUS_TYPE_USB, layout=pack_drive_layout_mbr([MBR_PARTITION_LDM]))
        )
        return s, "PhysicalDrive1", "dynamic disk"
    if case == "dynamic-gpt-meta":
        s.add_disk(
            FakeDisk(
                1, bus_type=BUS_TYPE_USB, layout=pack_drive_layout_gpt([GPT_LDM_METADATA_GUID])
            )
        )
        return s, "PhysicalDrive1", "dynamic disk"
    if case == "dynamic-gpt-data":
        s.add_disk(
            FakeDisk(1, bus_type=BUS_TYPE_USB, layout=pack_drive_layout_gpt([GPT_LDM_DATA_GUID]))
        )
        return s, "PhysicalDrive1", "dynamic disk"
    if case == "dynamic-spanned-extents":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, serial="SP1"))
        s.add_disk(FakeDisk(2, bus_type=BUS_TYPE_USB, serial="SP2"))
        s.add_volume(FakeVolume("\\\\?\\Volume{span}\\", [1, 2], ["G:\\"]))
        return s, "PhysicalDrive1", "dynamic disk"
    if case == "storage-spaces-bus":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_SPACES, removable=False, product="Storage Space"))
        return s, "PhysicalDrive1", "Storage Spaces"
    if case == "storage-spaces-guid":
        s.add_disk(
            FakeDisk(
                1, bus_type=BUS_TYPE_USB, layout=pack_drive_layout_gpt([GPT_STORAGE_SPACES_GUID])
            )
        )
        return s, "PhysicalDrive1", "Storage Spaces"
    if case == "read-only":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, writable=False))
        return s, "PhysicalDrive1", "write-protected"
    if case == "not-usb-nvme":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_NVME, removable=False))
        return s, "PhysicalDrive1", "NVMe"
    if case == "not-usb-scsi":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_SCSI, removable=False))
        return s, "PhysicalDrive1", "SCSI"
    if case == "virtual-disk":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_VIRTUAL, removable=False))
        return s, "PhysicalDrive1", "virtual"
    if case == "vhd-disk":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_FILE_BACKED_VIRTUAL, removable=False))
        return s, "PhysicalDrive1", "virtual"
    if case == "wrong-sector-size":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, sector=4096))
        return s, "PhysicalDrive1", "4096"
    if case == "size-zero":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, size=0))
        return s, "PhysicalDrive1", "size 0"
    if case == "too-small":
        s.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB, size=16 * GB))
        return s, "PhysicalDrive1", "too small"
    raise AssertionError(case)


@pytest.mark.parametrize(
    "case",
    [
        "windows-folder",
        "system-partition",
        "pagefile",
        "drive-letter-not-usb-or-sd",
        "drive-letter-on-mmc",
        "dynamic-mbr",
        "dynamic-gpt-meta",
        "dynamic-gpt-data",
        "dynamic-spanned-extents",
        "storage-spaces-bus",
        "storage-spaces-guid",
        "read-only",
        "not-usb-nvme",
        "not-usb-scsi",
        "virtual-disk",
        "vhd-disk",
        "wrong-sector-size",
        "size-zero",
        "too-small",
    ],
)
def test_every_windows_refusal_refuses_with_reason_and_writes_nothing(case: str) -> None:
    sys_fake, device_name, expected = _win_refusal_case(case)
    host = WindowsHost(sys_fake)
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


def test_windows_fails_closed_when_windows_disk_cannot_be_identified() -> None:
    sys_fake = FakeWin32System()
    sys_fake.add_disk(FakeDisk(1, bus_type=BUS_TYPE_USB))
    with pytest.raises(InstallError, match="nothing is offered"):
        WindowsHost(sys_fake).list_drives()
    assert sys_fake.any_writes() == 0


# ---- No admin & volume locking ----


def test_windows_no_administrator_writes_nothing() -> None:
    sys_fake = base_windows_pc()
    sys_fake.admin = False
    host = WindowsHost(sys_fake)
    assert not host.is_admin()
    assert "Administrator" in host.how_to_be_admin()
    assert host.missing_tools() == []
    with (
        pytest.raises(InstallError, match="access denied") as err,
        host.open_for_writing(r"\\.\PhysicalDrive1"),
    ):
        pass
    assert err.value.key == "not-allowed"
    assert sys_fake.any_writes() == 0


def test_volume_that_cannot_be_locked_writes_nothing_and_releases_prior_locks() -> None:
    sys_fake = base_windows_pc()
    vol1 = sys_fake.volumes["\\\\?\\Volume{usb1}\\"]
    vol2 = sys_fake.add_volume(
        FakeVolume("\\\\?\\Volume{usb2}\\", [1], ["F:\\"], lock_error=ERROR_SHARING_VIOLATION)
    )
    host = WindowsHost(sys_fake)
    with (
        pytest.raises(InstallError, match="could not be locked") as err,
        host.open_for_writing(r"\\.\PhysicalDrive1"),
    ):
        pass
    assert err.value.code == EXIT_REFUSED
    assert err.value.key == "in-use"
    assert vol1.lock_calls == 1
    assert vol2.lock_calls == 1
    assert not vol1.locked  # cleaned up on failure
    assert not vol2.locked
    assert sys_fake.any_writes() == 0


# ---- AlignedDrive: unaligned writes of 1 to 5,000 bytes & short writes ----


def test_aligned_drive_unaligned_writes_1_to_5000_bytes_match_reference() -> None:
    """Every WriteFile/ReadFile is checked for 512-byte offset, length and address alignment."""
    total = 64 * 1024
    rng = random.Random(42)
    initial = bytes(rng.getrandbits(8) for _ in range(total))
    ref = bytearray(initial)

    sys_fake = FakeWin32System()
    disk = sys_fake.add_disk(FakeDisk(1, size=total, backing_size=total))
    disk.data[:] = initial
    handle = sys_fake.create_file(
        r"\\.\PhysicalDrive1",
        0xC0000000,
        3,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
    )
    stream = AlignedDrive(sys_fake, handle, size=total, sector=512, max_chunk=2048)

    test_sizes = [
        1,
        2,
        3,
        7,
        15,
        63,
        255,
        511,
        512,
        513,
        777,
        1023,
        1024,
        1025,
        1536,
        2047,
        2048,
        2049,
        3333,
        4095,
        4096,
        4999,
        5000,
    ]
    offsets = [0, 1, 17, 510, 511, 512, 513, 1021, 2048, 4099, 12345]

    for index, length in enumerate(test_sizes):
        pos = offsets[index % len(offsets)] + (index * 37) % 1024
        payload = bytes(rng.getrandbits(8) for _ in range(length))
        stream.seek(pos)
        wrote = stream.write(payload)
        assert wrote == length
        assert stream.tell() == pos + length
        ref[pos : pos + length] = payload

        # Also check unaligned read back around the edited range
        read_start = max(0, pos - 13)
        read_len = min(total - read_start, length + 29)
        stream.seek(read_start)
        assert stream.read(read_len) == bytes(ref[read_start : read_start + read_len])

    assert bytes(disk.data) == bytes(ref)
    sys_fake.close_handle(handle)


def test_aligned_drive_handles_short_writes_and_fails_on_zero_write() -> None:
    total = 16 * 1024
    sys_fake = FakeWin32System()
    disk = sys_fake.add_disk(FakeDisk(1, size=total, backing_size=total, max_write=512))
    handle = sys_fake.create_file(r"\\.\PhysicalDrive1", 0xC0000000, 3, FILE_FLAG_NO_BUFFERING)
    stream = AlignedDrive(sys_fake, handle, size=total, sector=512)

    payload = random.Random(99).randbytes(4096)
    stream.seek(100)
    assert stream.write(payload) == 4096
    assert bytes(disk.data[100:4196]) == payload
    assert disk.writes >= 9  # 4608 aligned bytes / 512 max_write

    disk.zero_write = True
    stream.seek(0)
    with pytest.raises(OSError, match="0 bytes"):
        stream.write(b"x" * 512)
    sys_fake.close_handle(handle)


# ---- Full Windows write_on_drive lifecycle, volume locks held through read-back, bit flip ----


def test_windows_write_keeps_volumes_locked_until_after_read_back_and_updates_properties(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size + 2 * MIB
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    sys_fake = FakeWin32System()
    sys_fake.add_disk(FakeDisk(0, bus_type=BUS_TYPE_NVME, removable=False, size=512 * GB))
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{win}\\", [0], ["C:\\"]))
    usb = sys_fake.add_disk(
        FakeDisk(
            1,
            bus_type=BUS_TYPE_USB,
            removable=True,
            product="Pi SSD",
            size=size,
            backing_size=size,
            max_write=512 * 1024,
            eject_fails=True,  # eject is optional on Windows
        )
    )
    vol = sys_fake.add_volume(FakeVolume("\\\\?\\Volume{boot}\\", [1], ["E:\\"]))

    host = WindowsHost(sys_fake)
    chosen = [d for d in host.list_drives(needed=image.stat().st_size) if not d.refused][0]
    drives.write_on_drive(image, chosen.device, chosen.fingerprint, current_host=host)

    # Opened with NO_BUFFERING | WRITE_THROUGH
    assert usb.open_flags_seen == [FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH]
    # Volumes stayed locked & dismounted through EVERY write AND EVERY read-back!
    assert usb.volume_locks_active_during_writes and all(usb.volume_locks_active_during_writes)
    assert usb.volume_locks_active_during_reads and all(usb.volume_locks_active_during_reads)
    # FlushFileBuffers called, IOCTL_DISK_UPDATE_PROPERTIES called, volumes closed after disk
    assert usb.flushes >= 3
    assert usb.update_properties_calls == 1
    assert not vol.locked
    assert sys_fake.events.index("update-properties:1") < sys_fake.events.index(
        "close-vol:\\\\?\\Volume{boot}\\"
    )
    assert gpt.read(io.BytesIO(usb.data), size // gpt.SECTOR).sectors == size // gpt.SECTOR
    # Optional eject succeeds quietly even when IOCTL_STORAGE_EJECT_MEDIA fails
    assert host.eject("PhysicalDrive1") is False


def test_windows_read_back_catches_one_flipped_bit(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    sys_fake = FakeWin32System()
    sys_fake.add_disk(FakeDisk(0, bus_type=BUS_TYPE_NVME, removable=False, size=512 * GB))
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{win}\\", [0], ["C:\\"]))
    usb = sys_fake.add_disk(
        FakeDisk(
            1,
            bus_type=BUS_TYPE_USB,
            size=size,
            backing_size=size,
            flip_on_read_at=2 * MIB + 515,
        )
    )
    vol = sys_fake.add_volume(FakeVolume("\\\\?\\Volume{boot}\\", [1], ["E:\\"]))

    host = WindowsHost(sys_fake)
    chosen = [d for d in host.list_drives(needed=size) if not d.refused][0]
    with pytest.raises(InstallError, match="does not give back") as err:
        drives.write_on_drive(image, chosen.device, chosen.fingerprint, current_host=host)
    assert err.value.code == EXIT_CHECK
    assert not vol.locked
    assert usb.update_properties_calls == 0


def test_windows_drive_swapped_between_choice_and_opening_writes_nothing(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)

    sys_fake = FakeWin32System()
    sys_fake.add_disk(FakeDisk(0, bus_type=BUS_TYPE_NVME, removable=False, size=512 * GB))
    sys_fake.add_volume(FakeVolume("\\\\?\\Volume{win}\\", [0], ["C:\\"]))
    usb = sys_fake.add_disk(
        FakeDisk(1, bus_type=BUS_TYPE_USB, serial="FIRST", size=size, backing_size=size)
    )
    host = WindowsHost(sys_fake)
    chosen = [d for d in host.list_drives(needed=size) if not d.refused][0]

    # Another stick takes PhysicalDrive1 before opening
    usb.serial = "SECOND"
    with pytest.raises(InstallError, match="another drive"):
        drives.write_on_drive(image, "PhysicalDrive1", chosen.fingerprint, current_host=host)
    assert sys_fake.any_writes() == 0


def test_two_sticks_of_one_model_without_a_serial_are_two_drives() -> None:
    """One was taken out during the hours of the work, and its twin put in: the same words of
    the drive, the same number. The partition table is what tells them apart."""
    seen = []
    for table in (b"\x11" * 16, b"\x22" * 16, b"\x11" * 16):
        system = base_windows_pc()
        system.disks[1].serial = ""
        layout = bytearray(pack_drive_layout_gpt([]))
        layout[8:24] = table
        system.disks[1].layout = bytes(layout)
        (stick,) = (d for d in WindowsHost(system).list_drives() if d.device == "PhysicalDrive1")
        seen.append(stick.fingerprint)
    assert seen[0] != seen[1] and seen[0] == seen[2]
