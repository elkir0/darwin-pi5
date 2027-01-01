"""Windows 10 and 11 host backend: discover, lock, dismount, open and write whole drives.

Uses ``ctypes`` alone (``kernel32``, ``shell32``, ``winreg``), all imported or loaded only inside
:class:`Win32System` methods so this module imports cleanly on macOS and Linux as well as Python
3.9. Not tried on Windows hardware; all Win32 calls go through :class:`Win32System` so every rule
and sector-alignment path is tested with recorded answers and fakes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import ctypes
import errno
import io
import os
import platform
import re
import shutil
import struct
import uuid
from collections.abc import Iterator
from dataclasses import dataclass
from typing import Any, BinaryIO

from tools.installer import drives, gpt, settings
from tools.installer.common import (
    EXIT_CHECK,
    EXIT_REFUSED,
    EXIT_USAGE,
    InstallError,
    human,
)
from tools.installer.hosts import Computer, FixedDrive

# Win32 access, sharing, creation and file flags (winnt.h / winbase.h)
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
FILE_SHARE_READ = 0x00000001
FILE_SHARE_WRITE = 0x00000002
OPEN_EXISTING = 3
FILE_FLAG_NO_BUFFERING = 0x20000000
FILE_FLAG_WRITE_THROUGH = 0x80000000

ERROR_FILE_NOT_FOUND = 2
ERROR_ACCESS_DENIED = 5
ERROR_NO_MORE_FILES = 18
ERROR_WRITE_PROTECT = 19
ERROR_SHARING_VIOLATION = 32
ERROR_MORE_DATA = 234

# CTL_CODE(DeviceType, Function, Method, Access)
METHOD_BUFFERED = 0
FILE_ANY_ACCESS = 0
FILE_READ_ACCESS = 1
FILE_DEVICE_DISK = 0x00000007
FILE_DEVICE_FILE_SYSTEM = 0x00000009
FILE_DEVICE_MASS_STORAGE = 0x0000002D
IOCTL_VOLUME_BASE = 0x00000056  # 'V'


def _ctl_code(device_type: int, function: int, method: int, access: int) -> int:
    return (device_type << 16) | (access << 14) | (function << 2) | method


IOCTL_STORAGE_QUERY_PROPERTY = _ctl_code(
    FILE_DEVICE_MASS_STORAGE, 0x0500, METHOD_BUFFERED, FILE_ANY_ACCESS
)
IOCTL_STORAGE_GET_DEVICE_NUMBER = _ctl_code(
    FILE_DEVICE_MASS_STORAGE, 0x0420, METHOD_BUFFERED, FILE_ANY_ACCESS
)
IOCTL_STORAGE_EJECT_MEDIA = _ctl_code(
    FILE_DEVICE_MASS_STORAGE, 0x0202, METHOD_BUFFERED, FILE_READ_ACCESS
)
IOCTL_DISK_IS_WRITABLE = _ctl_code(FILE_DEVICE_DISK, 0x0009, METHOD_BUFFERED, FILE_ANY_ACCESS)
IOCTL_DISK_GET_DRIVE_LAYOUT_EX = _ctl_code(
    FILE_DEVICE_DISK, 0x0014, METHOD_BUFFERED, FILE_ANY_ACCESS
)
IOCTL_DISK_GET_DRIVE_GEOMETRY_EX = _ctl_code(
    FILE_DEVICE_DISK, 0x0028, METHOD_BUFFERED, FILE_ANY_ACCESS
)
IOCTL_DISK_UPDATE_PROPERTIES = _ctl_code(FILE_DEVICE_DISK, 0x0050, METHOD_BUFFERED, FILE_ANY_ACCESS)
IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS = _ctl_code(
    IOCTL_VOLUME_BASE, 0x0000, METHOD_BUFFERED, FILE_ANY_ACCESS
)
FSCTL_LOCK_VOLUME = _ctl_code(FILE_DEVICE_FILE_SYSTEM, 0x0006, METHOD_BUFFERED, FILE_ANY_ACCESS)
FSCTL_UNLOCK_VOLUME = _ctl_code(FILE_DEVICE_FILE_SYSTEM, 0x0007, METHOD_BUFFERED, FILE_ANY_ACCESS)
FSCTL_DISMOUNT_VOLUME = _ctl_code(FILE_DEVICE_FILE_SYSTEM, 0x0008, METHOD_BUFFERED, FILE_ANY_ACCESS)

# STORAGE_BUS_TYPE (winioctl.h)
BUS_TYPE_UNKNOWN = 0
BUS_TYPE_SCSI = 1
BUS_TYPE_ATAPI = 2
BUS_TYPE_ATA = 3
BUS_TYPE_1394 = 4
BUS_TYPE_SSA = 5
BUS_TYPE_FIBRE = 6
BUS_TYPE_USB = 7
BUS_TYPE_RAID = 8
BUS_TYPE_ISCSI = 9
BUS_TYPE_SAS = 10
BUS_TYPE_SATA = 11
BUS_TYPE_SD = 12
BUS_TYPE_MMC = 13
BUS_TYPE_VIRTUAL = 14
BUS_TYPE_FILE_BACKED_VIRTUAL = 15
BUS_TYPE_SPACES = 16
BUS_TYPE_NVME = 17
BUS_TYPE_SCM = 18
BUS_TYPE_UFS = 19

OUTSIDE = (BUS_TYPE_UNKNOWN, BUS_TYPE_1394, BUS_TYPE_USB, BUS_TYPE_SD, BUS_TYPE_MMC)

BUS_NAMES: dict[int, str] = {
    BUS_TYPE_UNKNOWN: "Unknown",
    BUS_TYPE_SCSI: "SCSI",
    BUS_TYPE_ATAPI: "ATAPI",
    BUS_TYPE_ATA: "ATA",
    BUS_TYPE_1394: "FireWire",
    BUS_TYPE_SSA: "SSA",
    BUS_TYPE_FIBRE: "Fibre",
    BUS_TYPE_USB: "USB",
    BUS_TYPE_RAID: "RAID",
    BUS_TYPE_ISCSI: "iSCSI",
    BUS_TYPE_SAS: "SAS",
    BUS_TYPE_SATA: "SATA",
    BUS_TYPE_SD: "SD",
    BUS_TYPE_MMC: "MMC",
    BUS_TYPE_VIRTUAL: "Virtual",
    BUS_TYPE_FILE_BACKED_VIRTUAL: "Virtual",
    BUS_TYPE_SPACES: "Spaces",
    BUS_TYPE_NVME: "NVMe",
    BUS_TYPE_SCM: "SCM",
    BUS_TYPE_UFS: "UFS",
}

PARTITION_STYLE_MBR = 0
PARTITION_STYLE_GPT = 1
MBR_PARTITION_LDM = 0x42
GPT_LDM_METADATA_GUID = "5808C8AA-7E8F-42E0-85D2-E1E90434CFB3"
GPT_LDM_DATA_GUID = "AF9B60A0-1431-4F62-BC68-3311714A69AD"
GPT_STORAGE_SPACES_GUID = "E75CAF8F-F680-4CEE-AFA3-B001E56EFC2D"

STORAGE_PROPERTY_QUERY_DEVICE = struct.pack("<III", 0, 0, 0)
MAX_PHYSICAL_DRIVES = 64
ALIGNED_CHUNK = 4 << 20
LAYOUT_ROOM = 48 + 144 * 256  # a table has 128 partitions at most

OLDEST_WINDOWS = (10, 0, 18362)  # 1903: the first with .NET Framework 4.8 and icu.dll
WINDOWS_11_BUILD = 22000
BITS64 = ("AMD64", "ARM64")  # what platform.machine() says on a 64-bit Windows
NO_WORK_FILE_SYSTEM = ("FAT32", "EXFAT")  # no file over 4 GB on FAT32, no sparse file on either


# ---- binary Win32 struct parsers ----


@dataclass(frozen=True)
class StorageDescriptor:
    bus_type: int
    removable: bool
    vendor: str
    product: str
    revision: str
    serial: str


@dataclass(frozen=True)
class DriveGeometry:
    disk_size: int
    bytes_per_sector: int


@dataclass(frozen=True)
class DeviceNumber:
    device_type: int
    device_number: int
    partition_number: int


@dataclass(frozen=True)
class DiskExtent:
    disk_number: int
    starting_offset: int
    extent_length: int


@dataclass(frozen=True)
class DriveLayoutInfo:
    style: int
    is_dynamic: bool
    is_storage_spaces: bool
    identity: str = ""  # of the partition table: the GUID of a GPT disk, the signature of an MBR


def _read_c_string(buf: bytes, offset: int) -> str:
    if offset <= 0 or offset >= len(buf):
        return ""
    end = buf.find(b"\x00", offset)
    raw = buf[offset:] if end == -1 else buf[offset:end]
    text = raw.decode("ascii", "replace")
    return re.sub(r"[\x00-\x1f\x7f]+", " ", text).strip()


def parse_storage_device_descriptor(buf: bytes) -> StorageDescriptor:
    """Parse ``STORAGE_DEVICE_DESCRIPTOR`` returned by ``IOCTL_STORAGE_QUERY_PROPERTY``."""
    if len(buf) < 36:
        raise ValueError("STORAGE_DEVICE_DESCRIPTOR truncated")
    (
        _version,
        _size,
        _dev_type,
        _dev_mod,
        removable,
        _cmd_queue,
        vendor_off,
        product_off,
        rev_off,
        serial_off,
        bus_type,
    ) = struct.unpack_from("<IIBBBBIIIII", buf, 0)
    return StorageDescriptor(
        bus_type=bus_type,
        removable=bool(removable),
        vendor=_read_c_string(buf, vendor_off),
        product=_read_c_string(buf, product_off),
        revision=_read_c_string(buf, rev_off),
        serial=_read_c_string(buf, serial_off),
    )


def parse_drive_geometry_ex(buf: bytes) -> DriveGeometry:
    """Parse ``DISK_GEOMETRY_EX`` returned by ``IOCTL_DISK_GET_DRIVE_GEOMETRY_EX``."""
    if len(buf) < 32:
        raise ValueError("DISK_GEOMETRY_EX truncated")
    _cyl, _media, _tracks, _spt, bytes_per_sector, disk_size = struct.unpack_from("<qIIIIq", buf, 0)
    return DriveGeometry(disk_size=max(0, disk_size), bytes_per_sector=bytes_per_sector)


def parse_storage_device_number(buf: bytes) -> DeviceNumber:
    """Parse ``STORAGE_DEVICE_NUMBER`` returned by ``IOCTL_STORAGE_GET_DEVICE_NUMBER``."""
    if len(buf) < 12:
        raise ValueError("STORAGE_DEVICE_NUMBER truncated")
    dev_type, dev_num, part_num = struct.unpack_from("<III", buf, 0)
    return DeviceNumber(dev_type, dev_num, part_num)


def parse_volume_disk_extents(buf: bytes) -> tuple[DiskExtent, ...]:
    """Parse ``VOLUME_DISK_EXTENTS`` returned by ``IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS``."""
    if len(buf) < 8:
        raise ValueError("VOLUME_DISK_EXTENTS truncated")
    (count,) = struct.unpack_from("<I", buf, 0)
    extents: list[DiskExtent] = []
    for index in range(count):
        base = 8 + index * 24
        if base + 24 > len(buf):
            break
        disk_num, _pad, start, length = struct.unpack_from("<IIqq", buf, base)
        extents.append(DiskExtent(disk_num, start, length))
    return tuple(extents)


def parse_drive_layout_ex(buf: bytes) -> DriveLayoutInfo:
    """Inspect ``DRIVE_LAYOUT_INFORMATION_EX`` for dynamic (LDM) and Storage Spaces partitions."""
    if len(buf) < 48:
        return DriveLayoutInfo(style=-1, is_dynamic=False, is_storage_spaces=False)
    style, count = struct.unpack_from("<II", buf, 0)
    length = {PARTITION_STYLE_MBR: 4, PARTITION_STYLE_GPT: 16}.get(style, 0)
    identity = buf[8 : 8 + length].hex()
    is_dynamic = False
    is_spaces = False
    for index in range(count):
        base = 48 + index * 144
        if base + 144 > len(buf):
            break
        (part_style,) = struct.unpack_from("<I", buf, base)
        if part_style == PARTITION_STYLE_MBR:
            part_type = buf[base + 32]
            if part_type == MBR_PARTITION_LDM:
                is_dynamic = True
        elif part_style == PARTITION_STYLE_GPT:
            part_guid = str(uuid.UUID(bytes_le=buf[base + 32 : base + 48])).upper()
            if part_guid in (GPT_LDM_METADATA_GUID, GPT_LDM_DATA_GUID):
                is_dynamic = True
            elif part_guid == GPT_STORAGE_SPACES_GUID:
                is_spaces = True
    return DriveLayoutInfo(style, is_dynamic, is_spaces, identity)


# ---- aligned buffer allocation and RawIOBase ----


def _aligned_buffer(size: int, align: int) -> tuple[Any, Any]:
    """Allocate a ctypes ``c_char * size`` whose memory address is a multiple of ``align``.

    Returns ``(backing, aligned_array)``; keep ``backing`` alive while ``aligned_array`` is used.
    """
    raw = (ctypes.c_char * (size + align))()
    offset = (-ctypes.addressof(raw)) % align
    view = (ctypes.c_char * size).from_buffer(raw, offset)
    return raw, view


class AlignedDrive(io.RawIOBase):
    """Sector-aligned ``io.RawIOBase`` over a Windows ``FILE_FLAG_NO_BUFFERING`` handle.

    Every underlying ``read_file`` / ``write_file`` call is guaranteed to be aligned in file
    offset, transfer length and memory address to ``sector`` bytes. Unaligned writes perform a
    read-modify-write of only the partial head and/or tail sectors.
    """

    def __init__(
        self,
        system: Win32System,
        handle: int,
        *,
        size: int,
        sector: int = gpt.SECTOR,
        max_chunk: int = ALIGNED_CHUNK,
    ) -> None:
        super().__init__()
        if sector <= 0 or (sector & (sector - 1)) != 0:
            raise ValueError(f"sector size must be a positive power of two, got {sector}")
        self._system = system
        self._handle = handle
        self.size = size
        self.sector = sector
        self._max_chunk = max(sector, (max_chunk // sector) * sector)
        self._pos = 0
        self._closed = False

    def readable(self) -> bool:
        return True

    def writable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            target = offset
        elif whence == io.SEEK_CUR:
            target = self._pos + offset
        elif whence == io.SEEK_END:
            target = self.size + offset
        else:
            raise ValueError(f"invalid whence: {whence}")
        if target < 0:
            raise ValueError("negative seek position")
        self._pos = target
        return self._pos

    def tell(self) -> int:
        return self._pos

    def _read_aligned(self, offset: int, length: int) -> bytes:
        """Read ``length`` bytes from ``offset`` (both sector-aligned) using an aligned buffer."""
        out = bytearray()
        pos = offset
        remaining = length
        while remaining > 0:
            step = min(remaining, self._max_chunk)
            backing, buf = _aligned_buffer(step, self.sector)
            _ = backing
            got = self._system.read_file(self._handle, pos, buf, step)
            if got <= 0:
                break
            if got % self.sector != 0:
                raise OSError(errno.EIO, f"unaligned short read ({got} bytes)")
            out.extend(memoryview(buf)[:got])
            pos += got
            remaining -= got
        return bytes(out)

    def _write_aligned(self, offset: int, buf: Any, length: int) -> None:
        """Write ``length`` bytes from an aligned ``c_char`` buffer at aligned ``offset``."""
        written_total = 0
        while written_total < length:
            step = length - written_total
            if written_total == 0:
                slice_buf = buf
                keep: Any = None
            else:
                keep, slice_buf = _aligned_buffer(step, self.sector)
                ctypes.memmove(
                    ctypes.addressof(slice_buf),
                    ctypes.addressof(buf) + written_total,
                    step,
                )
            _ = keep
            wrote = self._system.write_file(self._handle, offset + written_total, slice_buf, step)
            if wrote <= 0:
                raise OSError(errno.EIO, "short write: Windows wrote 0 bytes")
            if wrote % self.sector != 0:
                raise OSError(errno.EIO, f"unaligned short write ({wrote} bytes)")
            written_total += wrote

    def readinto(self, b: Any) -> int:
        view = memoryview(b).cast("B")
        want = len(view)
        if want == 0 or self._pos >= self.size:
            return 0
        count = min(want, self.size - self._pos)
        start = self._pos
        end = start + count
        aligned_start = (start // self.sector) * self.sector
        aligned_end = ((end + self.sector - 1) // self.sector) * self.sector
        raw = self._read_aligned(aligned_start, aligned_end - aligned_start)
        head = start - aligned_start
        available = max(0, min(count, len(raw) - head))
        view[:available] = raw[head : head + available]
        self._pos += available
        return available

    def read(self, size: int = -1) -> bytes:
        if size is None or size < 0:
            count = max(0, self.size - self._pos)
        else:
            count = min(size, max(0, self.size - self._pos))
        if count == 0:
            return b""
        buf = bytearray(count)
        got = self.readinto(buf)
        return bytes(buf[:got])

    def write(self, b: Any) -> int:
        data = memoryview(b).cast("B")
        count = len(data)
        if count == 0:
            return 0
        if self._pos + count > self.size:
            raise OSError(errno.ENOSPC, "write past end of drive")

        start = self._pos
        end = start + count
        aligned_start = (start // self.sector) * self.sector
        aligned_end = ((end + self.sector - 1) // self.sector) * self.sector
        aligned_len = aligned_end - aligned_start

        # Fast path: completely aligned write, chunked to self._max_chunk
        if start == aligned_start and end == aligned_end:
            offset = 0
            while offset < count:
                step = min(count - offset, self._max_chunk)
                backing, buf = _aligned_buffer(step, self.sector)
                _ = backing
                memoryview(buf).cast("B")[:] = data[offset : offset + step]
                self._write_aligned(start + offset, buf, step)
                offset += step
            self._pos = end
            return count

        # Unaligned write: read-modify-write partial head/tail sectors
        backing, buf = _aligned_buffer(aligned_len, self.sector)
        _ = backing
        buf_view = memoryview(buf).cast("B")
        need_first = (start != aligned_start) or (aligned_len == self.sector and end != aligned_end)
        need_last = (end != aligned_end) and (aligned_len > self.sector)
        if need_first:
            first_sector = self._read_aligned(aligned_start, self.sector)
            if len(first_sector) != self.sector:
                raise OSError(errno.EIO, "short read on partial first sector")
            buf_view[: self.sector] = first_sector
        if need_last:
            last_offset = aligned_end - self.sector
            last_sector = self._read_aligned(last_offset, self.sector)
            if len(last_sector) != self.sector:
                raise OSError(errno.EIO, "short read on partial last sector")
            buf_view[aligned_len - self.sector :] = last_sector

        head = start - aligned_start
        buf_view[head : head + count] = data

        offset = 0
        while offset < aligned_len:
            step = min(aligned_len - offset, self._max_chunk)
            if offset == 0 and step == aligned_len:
                self._write_aligned(aligned_start, buf, aligned_len)
            else:
                chunk_keep, chunk_buf = _aligned_buffer(step, self.sector)
                _ = chunk_keep
                memoryview(chunk_buf).cast("B")[:] = buf_view[offset : offset + step]
                self._write_aligned(aligned_start + offset, chunk_buf, step)
            offset += step

        self._pos = end
        return count

    def flush(self) -> None:
        return None

    def fsync(self) -> None:
        self._system.flush_file_buffers(self._handle)

    def close(self) -> None:
        self._closed = True
        super().close()


# ---- Win32 system boundary ----


class Win32Error(OSError):
    """OSError carrying the Win32 ``GetLastError()`` code."""

    def __init__(self, winerror: int, message: str = "") -> None:
        super().__init__(errno.EIO, message or f"Win32 error {winerror}")
        self.winerror = winerror


class Win32System:
    """Thin ctypes boundary for Windows API calls.

    ``ctypes.WinDLL`` and ``winreg`` are accessed strictly inside methods so importing this module
    works on macOS and Linux too.
    """

    def _kernel32(self) -> Any:
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        kernel32.DeviceIoControl.restype = ctypes.c_int
        kernel32.DeviceIoControl.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_void_p,
        ]
        kernel32.SetFilePointerEx.restype = ctypes.c_int
        kernel32.SetFilePointerEx.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int64,
            ctypes.POINTER(ctypes.c_int64),
            ctypes.c_uint32,
        ]
        kernel32.ReadFile.restype = ctypes.c_int
        kernel32.ReadFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_void_p,
        ]
        kernel32.WriteFile.restype = ctypes.c_int
        kernel32.WriteFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_void_p,
        ]
        kernel32.FlushFileBuffers.restype = ctypes.c_int
        kernel32.FlushFileBuffers.argtypes = [ctypes.c_void_p]
        kernel32.CloseHandle.restype = ctypes.c_int
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel32.FindFirstVolumeW.restype = ctypes.c_void_p
        kernel32.FindFirstVolumeW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
        kernel32.FindNextVolumeW.restype = ctypes.c_int
        kernel32.FindNextVolumeW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_uint32]
        kernel32.FindVolumeClose.restype = ctypes.c_int
        kernel32.FindVolumeClose.argtypes = [ctypes.c_void_p]
        kernel32.GetVolumePathNamesForVolumeNameW.restype = ctypes.c_int
        kernel32.GetVolumePathNamesForVolumeNameW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
        ]
        kernel32.GetWindowsDirectoryW.restype = ctypes.c_uint32
        kernel32.GetWindowsDirectoryW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
        return kernel32

    def _invalid_handle(self) -> int:
        return int(ctypes.c_void_p(-1).value or -1)

    def create_file(self, path: str, access: int, share: int, flags: int = 0) -> int:
        k32 = self._kernel32()
        handle = k32.CreateFileW(path, access, share, None, OPEN_EXISTING, flags, None)
        if not handle or handle == self._invalid_handle():
            code = ctypes.get_last_error()
            raise Win32Error(code, f"CreateFileW({path}) failed ({code})")
        return int(handle)

    def close_handle(self, handle: int) -> None:
        self._kernel32().CloseHandle(ctypes.c_void_p(handle))

    def device_io_control(
        self, handle: int, code: int, in_data: bytes = b"", out_size: int = 0
    ) -> bytes:
        k32 = self._kernel32()
        in_buf = ctypes.create_string_buffer(in_data, len(in_data)) if in_data else None
        out_buf = ctypes.create_string_buffer(out_size) if out_size else None
        returned = ctypes.c_uint32(0)
        ok = k32.DeviceIoControl(
            ctypes.c_void_p(handle),
            code,
            in_buf,
            len(in_data),
            out_buf,
            out_size,
            ctypes.byref(returned),
            None,
        )
        if not ok:
            err = ctypes.get_last_error()
            raise Win32Error(err, f"DeviceIoControl(0x{code:08x}) failed ({err})")
        return bytes(out_buf.raw[: returned.value]) if out_buf is not None else b""

    def read_file(self, handle: int, offset: int, aligned_buf: Any, length: int) -> int:
        k32 = self._kernel32()
        new_pos = ctypes.c_int64(0)
        if not k32.SetFilePointerEx(ctypes.c_void_p(handle), offset, ctypes.byref(new_pos), 0):
            err = ctypes.get_last_error()
            raise Win32Error(err, f"SetFilePointerEx({offset}) failed ({err})")
        got = ctypes.c_uint32(0)
        ok = k32.ReadFile(
            ctypes.c_void_p(handle),
            ctypes.byref(aligned_buf),
            length,
            ctypes.byref(got),
            None,
        )
        if not ok:
            err = ctypes.get_last_error()
            raise Win32Error(err, f"ReadFile({offset}, {length}) failed ({err})")
        return int(got.value)

    def write_file(self, handle: int, offset: int, aligned_buf: Any, length: int) -> int:
        k32 = self._kernel32()
        new_pos = ctypes.c_int64(0)
        if not k32.SetFilePointerEx(ctypes.c_void_p(handle), offset, ctypes.byref(new_pos), 0):
            err = ctypes.get_last_error()
            raise Win32Error(err, f"SetFilePointerEx({offset}) failed ({err})")
        wrote = ctypes.c_uint32(0)
        ok = k32.WriteFile(
            ctypes.c_void_p(handle),
            ctypes.byref(aligned_buf),
            length,
            ctypes.byref(wrote),
            None,
        )
        if not ok:
            err = ctypes.get_last_error()
            raise Win32Error(err, f"WriteFile({offset}, {length}) failed ({err})")
        return int(wrote.value)

    def flush_file_buffers(self, handle: int) -> None:
        if not self._kernel32().FlushFileBuffers(ctypes.c_void_p(handle)):
            err = ctypes.get_last_error()
            raise Win32Error(err, f"FlushFileBuffers failed ({err})")

    def list_volumes(self) -> list[str]:
        k32 = self._kernel32()
        buf = ctypes.create_unicode_buffer(1024)
        find = k32.FindFirstVolumeW(buf, len(buf))
        if not find or find == self._invalid_handle():
            return []
        volumes: list[str] = []
        try:
            volumes.append(buf.value)
            while k32.FindNextVolumeW(ctypes.c_void_p(find), buf, len(buf)):
                volumes.append(buf.value)
        finally:
            k32.FindVolumeClose(ctypes.c_void_p(find))
        return volumes

    def volume_mount_points(self, volume_name: str) -> list[str]:
        k32 = self._kernel32()
        buf = ctypes.create_unicode_buffer(4096)
        needed = ctypes.c_uint32(0)
        ok = k32.GetVolumePathNamesForVolumeNameW(volume_name, buf, len(buf), ctypes.byref(needed))
        if not ok:
            return []
        raw = ctypes.wstring_at(buf, max(0, needed.value - 1))
        return [item for item in raw.split("\x00") if item]

    def windows_directory(self) -> str:
        k32 = self._kernel32()
        buf = ctypes.create_unicode_buffer(512)
        length = k32.GetWindowsDirectoryW(buf, len(buf))
        if length:
            return buf.value
        return os.environ.get("SYSTEMROOT", r"C:\Windows")

    def system_partition_path(self) -> str:
        """Read ``HKLM\\SYSTEM\\Setup\\SystemPartition`` (e.g. ``\\Device\\HarddiskVolume1``)."""
        try:
            import winreg  # type: ignore[import-not-found]

            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\Setup") as key:
                value, _ = winreg.QueryValueEx(key, "SystemPartition")
                return str(value)
        except OSError:
            return ""

    def pagefile_paths(self) -> list[str]:
        """Read active pagefile paths from Memory Management registry values."""
        found: list[str] = []
        try:
            import winreg  # type: ignore[import-not-found]

            path = r"SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management"
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as key:
                for name in ("ExistingPageFiles", "PagingFiles"):
                    try:
                        value, _ = winreg.QueryValueEx(key, name)
                    except OSError:
                        continue
                    if isinstance(value, list):
                        found.extend(str(item) for item in value if item)
                    elif value:
                        found.append(str(value))
        except OSError:
            pass
        return found

    def time_zone_key_name(self) -> str:
        """``TimeZoneKeyName`` of ``HKLM\\SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation``
        (``SA Western Standard Time``), or nothing."""
        try:
            import winreg  # type: ignore[import-not-found]

            path = r"SYSTEM\CurrentControlSet\Control\TimeZoneInformation"
            where = winreg.HKEY_LOCAL_MACHINE  # type: ignore[attr-defined]
            with winreg.OpenKey(where, path) as key:  # type: ignore[attr-defined]
                value, _ = winreg.QueryValueEx(key, "TimeZoneKeyName")  # type: ignore[attr-defined]
        except (OSError, TypeError):
            return ""
        return str(value).strip()

    def is_admin(self) -> bool:
        try:
            shell32 = ctypes.WinDLL("shell32", use_last_error=True)  # type: ignore[attr-defined]
            shell32.IsUserAnAdmin.restype = ctypes.c_int
            return bool(shell32.IsUserAnAdmin())
        except (AttributeError, OSError):
            return False

    # ---- what the engine of the window asks of this computer ----

    def windows_version(self) -> tuple[int, int, int, int]:
        """``sys.getwindowsversion()``: (major, minor, build, and 1 when it is a server)."""
        import sys

        found = sys.getwindowsversion()  # type: ignore[attr-defined]
        return found.major, found.minor, found.build, int(found.product_type != 1)

    def machine(self) -> str:
        """``platform.machine()``: ``AMD64``, ``ARM64``… (the processor the Python runs on)."""
        return platform.machine()

    def region(self) -> str:
        """The region of the user as Windows names it (``GP`` for Guadeloupe), or nothing."""
        try:
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
        except (AttributeError, OSError):
            return ""
        kernel32.GetUserDefaultGeoName.restype = ctypes.c_int
        kernel32.GetUserDefaultGeoName.argtypes = [ctypes.c_wchar_p, ctypes.c_int]
        buffer = ctypes.create_unicode_buffer(8)
        if kernel32.GetUserDefaultGeoName(buffer, len(buffer)):
            return buffer.value.strip().upper()
        return ""

    def icu_zone(self, windows_zone: str, region: str) -> str:
        """The name of the zone database for a zone of Windows, by the system's ``icu.dll``
        (Windows 10 1903 and later); nothing when it cannot be said. The zone and the answer are
        text of 16 bits, the region is not: ``const char *`` in ``ucal.h``."""
        try:
            folder = os.path.join(self.windows_directory(), "System32")
            icu = ctypes.WinDLL(os.path.join(folder, "icu.dll"))  # type: ignore[attr-defined]
            get_id = icu.ucal_getTimeZoneIDForWindowsID
        except (AttributeError, OSError):
            return ""
        get_id.restype = ctypes.c_int32
        get_id.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_int32,
            ctypes.c_char_p,
            ctypes.c_wchar_p,
            ctypes.c_int32,
            ctypes.POINTER(ctypes.c_int32),
        ]
        output = ctypes.create_unicode_buffer(64)
        status = ctypes.c_int32(0)
        given = region.encode("ascii", "ignore") or None
        length = get_id(windows_zone, -1, given, output, len(output), ctypes.byref(status))
        # a status above 0 is an error, below 0 a remark
        return output.value if status.value <= 0 and 0 < length < len(output) else ""

    def user_locale(self) -> str:
        """The locale of the user as Windows names it (``fr-FR``, ``fr_GP``)."""
        try:
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
        except (AttributeError, OSError):
            return ""
        kernel32.GetUserDefaultLocaleName.restype = ctypes.c_int
        kernel32.GetUserDefaultLocaleName.argtypes = [ctypes.c_wchar_p, ctypes.c_int]
        buffer = ctypes.create_unicode_buffer(85)
        if kernel32.GetUserDefaultLocaleName(buffer, len(buffer)):
            return buffer.value
        return ""

    def fixed_drives(self) -> list[tuple[str, int, str]]:
        """``[(letter, free bytes, file system)]`` of the drives with a letter that are fixed
        (``GetDriveTypeW`` = 3: a disk inside the computer, or a USB one that is not a stick), by
        the order of their letters."""
        try:
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
        except (AttributeError, OSError):
            return []
        kernel32.GetLogicalDrives.restype = ctypes.c_uint32
        kernel32.GetDriveTypeW.restype = ctypes.c_uint32
        kernel32.GetDriveTypeW.argtypes = [ctypes.c_wchar_p]
        kernel32.GetVolumeInformationW.restype = ctypes.c_int
        kernel32.GetVolumeInformationW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_wchar_p,
            ctypes.c_uint32,
        ]
        mask = kernel32.GetLogicalDrives()
        found = []
        for index in range(26):
            if not mask >> index & 1:
                continue
            letter = f"{chr(ord('A') + index)}:\\"
            if kernel32.GetDriveTypeW(letter) != 3:
                continue
            try:
                free = shutil.disk_usage(letter).free
            except OSError:
                free = 0
            system = ctypes.create_unicode_buffer(32)
            if not kernel32.GetVolumeInformationW(letter, None, 0, None, None, None, system, 32):
                continue
            found.append((letter, free, system.value.upper()))
        return found

    def work_folder_of_ours(self, letter: str) -> bool:
        """Whether a ``darwin-pi5-work`` folder that an engine made is at the root of ``letter``
        (the engine's own folder ``window`` is in it)."""
        return os.path.isdir(os.path.join(letter, "darwin-pi5-work", "window"))

    def physical_drive_numbers(self) -> list[int]:
        r"""Probe ``\\.\PhysicalDrive0..63`` and return existing disk numbers."""
        numbers: list[int] = []
        for index in range(MAX_PHYSICAL_DRIVES):
            try:
                handle = self.create_file(
                    f"\\\\.\\PhysicalDrive{index}",
                    0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                )
            except Win32Error as error:
                if error.winerror == ERROR_FILE_NOT_FOUND:
                    continue
                if error.winerror == ERROR_ACCESS_DENIED:
                    numbers.append(index)
                continue
            self.close_handle(handle)
            numbers.append(index)
        return numbers


# ---- Windows host logic ----


def _drive_letter_from_path(path: str) -> str:
    cleaned = path.strip()
    if cleaned.startswith("\\??\\"):
        cleaned = cleaned[4:]
    match = re.match(r"^([A-Za-z]):", cleaned)
    return f"{match.group(1).upper()}:" if match else ""


def _volume_drive_letter(mount: str) -> str:
    """Return ``'E:'`` if ``mount`` is a drive-letter root (``E:\\``), else ``''``."""
    match = re.fullmatch(r"([A-Za-z]):", mount.strip().rstrip("\\"))
    return f"{match.group(1).upper()}:" if match else ""


def _parse_disk_number(device: str) -> int:
    match = re.fullmatch(r"(?:\\\\\.\\)?PhysicalDrive(\d+)", device.strip(), re.IGNORECASE)
    if not match:
        raise InstallError(
            f"{device!r} is not a Windows whole-disk identifier (expected PhysicalDriveN)",
            code=EXIT_USAGE,
            key="not-a-drive",
        )
    return int(match.group(1))


class WindowsHost:
    """Windows 10/11 implementation of :class:`tools.installer.hosts.Host`."""

    name = "windows"

    def __init__(self, system: Win32System | None = None) -> None:
        self.system = Win32System() if system is None else system

    def _query_volume_extents(self, volume_path: str) -> tuple[DiskExtent, ...]:
        device_path = volume_path.rstrip("\\")
        try:
            handle = self.system.create_file(
                device_path,
                0,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
            )
        except Win32Error:
            return ()
        try:
            raw = self.system.device_io_control(
                handle, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, b"", 1024
            )
            return parse_volume_disk_extents(raw)
        except (Win32Error, ValueError):
            try:
                raw_num = self.system.device_io_control(
                    handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, b"", 32
                )
                dev_num = parse_storage_device_number(raw_num)
                return (DiskExtent(dev_num.device_number, 0, 0),)
            except (Win32Error, ValueError):
                return ()
        finally:
            self.system.close_handle(handle)

    def _disk_numbers_for_path(self, device_path: str) -> set[int]:
        return {extent.disk_number for extent in self._query_volume_extents(device_path)}

    def _collect_volumes(
        self,
    ) -> tuple[dict[int, list[str]], dict[int, list[str]], set[int], dict[str, set[int]]]:
        """Scan every Windows volume via ``FindFirstVolumeW``.

        Returns ``(disk_volume_guids, disk_mount_points, multi_disk_extents, letter_to_disks)``.
        """
        disk_volumes: dict[int, list[str]] = {}
        disk_mounts: dict[int, list[str]] = {}
        multi_disk: set[int] = set()
        letter_to_disks: dict[str, set[int]] = {}
        for vol in self.system.list_volumes():
            extents = self._query_volume_extents(vol)
            if not extents:
                continue
            disks = {extent.disk_number for extent in extents}
            if len(disks) > 1:
                multi_disk |= disks
            mounts = self.system.volume_mount_points(vol)
            for disk_num in disks:
                disk_volumes.setdefault(disk_num, []).append(vol)
                disk_mounts.setdefault(disk_num, []).extend(mounts)
            for mount in mounts:
                letter = _volume_drive_letter(mount)
                if letter:
                    letter_to_disks.setdefault(letter, set()).update(disks)
        return disk_volumes, disk_mounts, multi_disk, letter_to_disks

    def _protected_disks(
        self, letter_to_disks: dict[str, set[int]]
    ) -> tuple[set[int], set[int], set[int]]:
        """Return ``(windows_disks, system_part_disks, pagefile_disks)``."""
        # 1. Disk of the Windows folder
        win_dir = self.system.windows_directory()
        win_letter = _drive_letter_from_path(win_dir)
        windows_disks = set(letter_to_disks.get(win_letter, ()))
        if win_letter and not windows_disks:
            windows_disks |= self._disk_numbers_for_path(f"\\\\.\\{win_letter}")

        # 2. Disk of the system partition
        sys_part_disks: set[int] = set()
        sys_part = self.system.system_partition_path()
        if sys_part:
            nt_path = sys_part if sys_part.startswith("\\\\.\\") else f"\\\\.\\GLOBALROOT{sys_part}"
            sys_part_disks |= self._disk_numbers_for_path(nt_path)

        # 3. Disk(s) of any page file
        pagefile_disks: set[int] = set()
        for entry in self.system.pagefile_paths():
            first_token = entry.strip().split()[0] if entry.strip() else ""
            letter = _drive_letter_from_path(first_token)
            if not letter:
                continue
            disks = set(letter_to_disks.get(letter, ()))
            if not disks:
                disks |= self._disk_numbers_for_path(f"\\\\.\\{letter}")
            pagefile_disks |= disks

        return windows_disks, sys_part_disks, pagefile_disks

    def _inspect_disk(
        self, disk_num: int
    ) -> tuple[StorageDescriptor, DriveGeometry, DeviceNumber, DriveLayoutInfo, bool] | None:
        path = f"\\\\.\\PhysicalDrive{disk_num}"
        try:
            handle = self.system.create_file(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE)
        except Win32Error:
            return None
        try:
            raw_desc = self.system.device_io_control(
                handle, IOCTL_STORAGE_QUERY_PROPERTY, STORAGE_PROPERTY_QUERY_DEVICE, 1024
            )
            descriptor = parse_storage_device_descriptor(raw_desc)
            raw_geom = self.system.device_io_control(
                handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, b"", 256
            )
            geometry = parse_drive_geometry_ex(raw_geom)
            try:
                raw_num = self.system.device_io_control(
                    handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, b"", 32
                )
                dev_num = parse_storage_device_number(raw_num)
            except (Win32Error, ValueError):
                dev_num = DeviceNumber(FILE_DEVICE_DISK, disk_num, 0)
            try:
                raw_layout = self.system.device_io_control(
                    handle, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, b"", LAYOUT_ROOM
                )
                layout = parse_drive_layout_ex(raw_layout)
            except (Win32Error, ValueError):
                layout = DriveLayoutInfo(style=-1, is_dynamic=False, is_storage_spaces=False)
            writable = True
            try:
                self.system.device_io_control(handle, IOCTL_DISK_IS_WRITABLE, b"", 0)
            except Win32Error as error:
                if error.winerror == ERROR_WRITE_PROTECT:
                    writable = False
            return descriptor, geometry, dev_num, layout, writable
        except (Win32Error, ValueError):
            return None
        finally:
            self.system.close_handle(handle)

    def _why_not(
        self,
        disk_num: int,
        descriptor: StorageDescriptor,
        geometry: DriveGeometry,
        layout: DriveLayoutInfo,
        writable: bool,
        *,
        needed: int,
        windows_disks: set[int],
        sys_part_disks: set[int],
        pagefile_disks: set[int],
        multi_disk: set[int],
        mounts: list[str],
    ) -> tuple[str, str]:
        if disk_num in windows_disks:
            return "holds the Windows folder", "system"
        if disk_num in sys_part_disks:
            return "holds the Windows system partition", "system"
        if disk_num in pagefile_disks:
            return "holds a Windows page file", "system"

        if (
            descriptor.bus_type == BUS_TYPE_SPACES
            or layout.is_storage_spaces
            or "storage space" in f"{descriptor.vendor} {descriptor.product}".lower()
        ):
            return "Storage Spaces disk", "managed"
        if disk_num in multi_disk or layout.is_dynamic:
            return "dynamic disk", "managed"

        if descriptor.bus_type in (BUS_TYPE_VIRTUAL, BUS_TYPE_FILE_BACKED_VIRTUAL):
            return "not a physical disk (virtual)", "not-physical"

        letters = [_volume_drive_letter(m) for m in mounts]
        letters = [letter for letter in letters if letter]
        is_usb_or_sd = descriptor.bus_type in (BUS_TYPE_USB, BUS_TYPE_SD)
        is_removable_mmc = descriptor.bus_type == BUS_TYPE_MMC and descriptor.removable

        if letters and not is_usb_or_sd:
            bus_label = BUS_NAMES.get(descriptor.bus_type, str(descriptor.bus_type))
            joined = ", ".join(sorted(set(letters)))
            return (
                f"has volume {joined} with a drive letter on {bus_label} (not USB or SD)",
                "inside",
            )

        if not (is_usb_or_sd or is_removable_mmc):
            bus_label = BUS_NAMES.get(descriptor.bus_type, str(descriptor.bus_type))
            if descriptor.bus_type == BUS_TYPE_MMC:
                return "built-in MMC storage, not removable", "inside"
            return f"not on a USB, SD or removable MMC bus ({bus_label})", "inside"

        if not writable:
            return "write-protected", "write-protected"

        if geometry.disk_size == 0:
            return "size 0 (no medium)", "too-small"

        if geometry.bytes_per_sector != gpt.SECTOR:
            return (
                f"its sectors have {geometry.bytes_per_sector} bytes, not {gpt.SECTOR}",
                "sector-size",
            )

        minimum = max(drives.SMALLEST, needed)
        if geometry.disk_size < minimum:
            return f"too small: {human(minimum)} are needed", "too-small"

        return "", ""

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        _disk_vols, disk_mounts, multi_disk, letter_to_disks = self._collect_volumes()
        windows_disks, sys_part_disks, pagefile_disks = self._protected_disks(letter_to_disks)
        if not windows_disks:
            raise InstallError(
                "Windows does not say which disk the Windows folder is on: nothing is offered",
                code=EXIT_CHECK,
            )

        result: list[drives.Drive] = []
        for disk_num in sorted(set(self.system.physical_drive_numbers())):
            inspected = self._inspect_disk(disk_num)
            if inspected is None:
                continue
            descriptor, geometry, dev_num, layout, writable = inspected
            mounts = sorted(set(disk_mounts.get(disk_num, [])))
            refused, why = self._why_not(
                disk_num,
                descriptor,
                geometry,
                layout,
                writable,
                needed=needed,
                windows_disks=windows_disks,
                sys_part_disks=sys_part_disks,
                pagefile_disks=pagefile_disks,
                multi_disk=multi_disk,
                mounts=mounts,
            )
            device = f"PhysicalDrive{disk_num}"
            name = f"{descriptor.vendor} {descriptor.product}".strip() or device
            bus = BUS_NAMES.get(descriptor.bus_type, f"Bus{descriptor.bus_type}")
            place = (
                f"disk={dev_num.device_number};bus={descriptor.bus_type};"
                f"rev={descriptor.revision};rm={int(descriptor.removable)};"
                f"table={layout.identity}"  # two sticks of one model, without a serial number
            )
            result.append(
                drives.Drive(
                    device=device,
                    name=name,
                    size=geometry.disk_size,
                    bus=bus,
                    place=place,
                    volumes=tuple(_volume_drive_letter(m) or m for m in mounts),
                    refused=refused,
                    why=why,
                    serial=descriptor.serial,
                )
            )
        return result

    def unmount(self, device: str, *, again: str = "run the same command again") -> None:
        """Validate ``device``; Windows locks and dismounts volumes inside ``open_for_writing``
        so those volume handles remain held until read-back completes."""
        _parse_disk_number(device)

    def eject(self, device: str) -> bool:
        """Best-effort eject on Windows: optional because many USB SSDs do not support it."""
        path = self.path_of(device)
        try:
            handle = self.system.create_file(
                path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE
            )
        except Win32Error:
            return False
        try:
            self.system.device_io_control(handle, IOCTL_STORAGE_EJECT_MEDIA, b"", 0)
            return True
        except Win32Error:
            return False
        finally:
            self.system.close_handle(handle)

    @contextlib.contextmanager
    def open_for_writing(self, path: str) -> Iterator[BinaryIO]:
        disk_num = _parse_disk_number(path)
        disk_path = self.path_of(f"PhysicalDrive{disk_num}")
        disk_vols, _mounts, _multi, _letters = self._collect_volumes()
        volumes = sorted(set(disk_vols.get(disk_num, [])))

        locked_handles: list[int] = []
        disk_handle: int | None = None
        succeeded = False
        try:
            # Lock and dismount every volume on this disk, keeping handles open until the end
            # so Windows cannot remount BOOT or offer to format during copy or read-back.
            for vol in volumes:
                vol_path = vol.rstrip("\\")
                try:
                    vh = self.system.create_file(
                        vol_path,
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                    )
                except Win32Error as error:
                    if error.winerror == ERROR_ACCESS_DENIED:
                        raise InstallError(
                            f"PhysicalDrive{disk_num} cannot be opened: access denied",
                            hint=self.how_to_be_admin(),
                            code=EXIT_REFUSED,
                            key="not-allowed",
                        ) from None
                    raise InstallError(
                        f"volume {vol} on PhysicalDrive{disk_num} could not be opened: "
                        f"{error}; nothing was written",
                        hint="close Explorer windows and programs using the drive, then try again",
                        code=EXIT_REFUSED,
                        key="in-use",
                    ) from None
                locked_handles.append(vh)
                try:
                    self.system.device_io_control(vh, FSCTL_LOCK_VOLUME, b"", 0)
                except Win32Error as error:
                    raise InstallError(
                        f"volume {vol} on PhysicalDrive{disk_num} could not be locked "
                        f"(error {error.winerror}): nothing was written",
                        hint="close Explorer windows and programs using the drive, then try again",
                        code=EXIT_REFUSED,
                        key="in-use",
                    ) from None
                try:
                    self.system.device_io_control(vh, FSCTL_DISMOUNT_VOLUME, b"", 0)
                except Win32Error as error:
                    raise InstallError(
                        f"volume {vol} on PhysicalDrive{disk_num} could not be dismounted "
                        f"(error {error.winerror}): nothing was written",
                        hint="close Explorer windows and programs using the drive, then try again",
                        code=EXIT_REFUSED,
                        key="in-use",
                    ) from None

            try:
                disk_handle = self.system.create_file(
                    disk_path,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
                )
            except Win32Error as error:
                if error.winerror == ERROR_ACCESS_DENIED:
                    raise InstallError(
                        f"PhysicalDrive{disk_num} cannot be opened: access denied",
                        hint=self.how_to_be_admin(),
                        code=EXIT_REFUSED,
                        key="not-allowed",
                    ) from None
                raise InstallError(
                    f"PhysicalDrive{disk_num} cannot be opened (error {error.winerror}): "
                    "nothing was written",
                    code=EXIT_REFUSED,
                ) from None

            raw_geom = self.system.device_io_control(
                disk_handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, b"", 256
            )
            geometry = parse_drive_geometry_ex(raw_geom)
            stream = AlignedDrive(
                self.system,
                disk_handle,
                size=geometry.disk_size,
                sector=geometry.bytes_per_sector or gpt.SECTOR,
            )
            try:
                yield stream  # type: ignore[misc]
                succeeded = True
            finally:
                stream.close()
        finally:
            if disk_handle is not None:
                try:
                    if succeeded:
                        self.system.flush_file_buffers(disk_handle)
                        with contextlib.suppress(Win32Error):
                            self.system.device_io_control(
                                disk_handle, IOCTL_DISK_UPDATE_PROPERTIES, b"", 0
                            )
                finally:
                    self.system.close_handle(disk_handle)
            for vh in reversed(locked_handles):
                with contextlib.suppress(Win32Error):
                    self.system.close_handle(vh)

    def path_of(self, device: str) -> str:
        disk_num = _parse_disk_number(device)
        return f"\\\\.\\PhysicalDrive{disk_num}"

    def fsync(self, target: BinaryIO) -> None:
        target.flush()
        sync = getattr(target, "fsync", None)
        if callable(sync):
            sync()
        else:
            os.fsync(target.fileno())

    def is_admin(self) -> bool:
        return self.system.is_admin()

    def how_to_be_admin(self) -> str:
        return (
            "Writing a drive on Windows needs an Administrator terminal. "
            "Right-click Terminal or PowerShell, choose 'Run as administrator', "
            "and run the command again."
        )

    def missing_tools(self) -> list[str]:
        return []

    def computer(self) -> Computer:
        """Windows 10 or 11 by its build number (22000 and later is 11; a server says so), fit
        from 10.0.18362, 64-bit, and run by an administrator."""
        major, minor, build, server = self.system.windows_version()
        if server:
            name = "Windows Server"
        else:
            name = "Windows 11" if build >= WINDOWS_11_BUILD else "Windows 10"
        version = f"{major}.{minor}.{build}"
        if (major, minor, build) < OLDEST_WINDOWS:
            return Computer(name, version, False, "old")
        if self.system.machine() not in BITS64:
            return Computer(name, version, False, "arch")
        if not self.system.is_admin():
            return Computer(name, version, False, "not-admin")
        return Computer(name, version, True)

    def zone(self) -> str:
        """The zone of Windows as the zone database names it: ``TimeZoneKeyName`` of the registry
        (``SA Western Standard Time``), given to ICU with the region of the user (``GP``), which
        answers ``America/Guadeloupe``. ``Etc/UTC`` when nothing can be read."""
        key = self.system.time_zone_key_name()
        found = self.system.icu_zone(key, self.system.region()) if key else ""
        if not found and key:
            found = self.system.icu_zone(key, "")  # the zone alone, for a region ICU does not know
        return found or "Etc/UTC"

    def language(self) -> str:
        """The locale of the user as the installer names a language (``fr_GP`` gives ``fr-GP``);
        nothing when Windows says none."""
        given = self.system.user_locale().replace("_", "-").split(".")[0]
        found = settings.LANGUAGE.match(given)
        return found.group(0) if found else ""

    def fixed_drives(self) -> list[FixedDrive]:
        """The disks inside the computer that have a letter. Windows calls a USB disk fixed too:
        it is left out, for it may be the one to erase, or be gone tomorrow; so is a disk that
        does not say its bus. ``ours`` says that a ``darwin-pi5-work`` folder of an engine is at
        the root of the disk (its own folder ``window`` is in it)."""
        return [
            FixedDrive(letter, free, system, self.system.work_folder_of_ours(letter))
            for letter, free, system in self.system.fixed_drives()
            if self._inside(letter)
        ]

    def _inside(self, letter: str) -> bool:
        numbers = self._disk_numbers_for_path("\\\\.\\" + letter.rstrip("\\"))
        found = [self._inspect_disk(number) for number in numbers]
        return bool(found) and all(
            disk is not None and disk[0].bus_type not in OUTSIDE for disk in found
        )
