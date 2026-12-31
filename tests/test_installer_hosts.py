"""Cross-platform host interface, Mac delegation, find() re-check and copy/read-back guards.

Never opens a real device or runs a real write/unmount/eject command.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import io
import os
import random
import subprocess
from collections.abc import Iterator
from pathlib import Path
from typing import BinaryIO

import pytest

from tools.installer import compose, drives, gpt, hosts
from tools.installer.common import EXIT_CHECK, EXIT_REFUSED, EXIT_USAGE, InstallError
from tools.installer.hosts.linux import LinuxHost
from tools.installer.hosts.mac import MacHost, MacSystem
from tools.installer.hosts.windows import WindowsHost

MIB = 1 << 20
GUIDS = [f"{number:08X}-0000-4000-8000-000000000000" for number in range(1, 5)]


def make_small_image(tmp_path: Path) -> Path:
    noise = random.Random(7)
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


class FakeRawTarget(io.RawIOBase):
    """In-memory raw drive stream recording writes, fsyncs and cache drops."""

    def __init__(
        self,
        initial: bytes,
        *,
        max_write: int = 0,
        zero_write_after: int = -1,
        flip_on_read_at: int = -1,
    ) -> None:
        super().__init__()
        self.buf = bytearray(initial)
        self.pos = 0
        self.max_write = max_write
        self.zero_write_after = zero_write_after
        self.flip_on_read_at = flip_on_read_at
        self.writes = 0
        self.syncs = 0
        self.cache_drops = 0

    def readable(self) -> bool:
        return True

    def writable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        elif whence == io.SEEK_END:
            self.pos = len(self.buf) + offset
        return self.pos

    def tell(self) -> int:
        return self.pos

    def read(self, size: int = -1) -> bytes:
        end = len(self.buf) if size is None or size < 0 else min(len(self.buf), self.pos + size)
        start = self.pos
        data = bytearray(self.buf[start:end])
        if start <= self.flip_on_read_at < end:
            data[self.flip_on_read_at - start] ^= 0x01
        self.pos = end
        return bytes(data)

    def write(self, b: object) -> int:
        view = memoryview(b).cast("B")  # type: ignore[arg-type]
        if self.zero_write_after >= 0 and self.writes >= self.zero_write_after:
            return 0
        count = len(view)
        if self.max_write > 0:
            count = min(count, self.max_write)
        self.buf[self.pos : self.pos + count] = view[:count]
        self.pos += count
        self.writes += 1
        return count

    def flush(self) -> None:
        return None

    def fsync(self) -> None:
        self.syncs += 1

    def drop_cache(self) -> None:
        self.cache_drops += 1


class FakeHost:
    """Minimal Host implementation for testing cross-platform orchestration in drives.py."""

    name = "fake"

    def __init__(self, drive_list: list[drives.Drive], target: FakeRawTarget) -> None:
        self.drive_list = drive_list
        self.target = target
        self.events: list[str] = []
        self.on_open_hook: object = None
        self.admin = True

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        self.events.append(f"list:{needed}")
        return list(self.drive_list)

    def unmount(self, device: str, *, again: str = "run the same command again") -> None:
        self.events.append(f"unmount:{device}")

    def eject(self, device: str) -> bool:
        self.events.append(f"eject:{device}")
        return True

    @contextlib.contextmanager
    def open_for_writing(self, path: str) -> Iterator[BinaryIO]:
        self.events.append(f"open:{path}")
        if callable(self.on_open_hook):
            self.on_open_hook()
        yield self.target  # type: ignore[misc]
        self.events.append(f"close:{path}")

    def path_of(self, device: str) -> str:
        return f"/fake/{device}"

    def fsync(self, target: BinaryIO) -> None:
        self.events.append("host-fsync")
        target.flush()

    def is_admin(self) -> bool:
        return self.admin

    def how_to_be_admin(self) -> str:
        return "run as admin"

    def missing_tools(self) -> list[str]:
        return []


# ---- host() dispatch & interface ----


def test_host_dispatch_selects_the_platform_backend() -> None:
    assert isinstance(hosts.host("darwin"), MacHost)
    assert isinstance(hosts.host("linux"), LinuxHost)
    assert isinstance(hosts.host("linux2"), LinuxHost)
    assert isinstance(hosts.host("win32"), WindowsHost)
    assert isinstance(hosts.host("cygwin"), WindowsHost)
    with pytest.raises(InstallError, match="not supported") as err:
        hosts.host("plan9")
    assert err.value.code == EXIT_USAGE


def test_all_three_hosts_expose_the_full_interface() -> None:
    required = (
        "list_drives",
        "unmount",
        "eject",
        "open_for_writing",
        "path_of",
        "fsync",
        "is_admin",
        "how_to_be_admin",
        "missing_tools",
    )
    for platform_name in ("darwin", "linux", "win32"):
        h = hosts.host(platform_name)
        for attr in required:
            assert callable(getattr(h, attr)), f"{platform_name} missing {attr}"
        assert isinstance(h.how_to_be_admin(), str) and len(h.how_to_be_admin()) > 10


# ---- MacHost delegation ----


def test_mac_host_delegates_to_drives_and_mac_system(tmp_path: Path) -> None:
    disk_info = {
        "disk0": {
            "WholeDisk": True,
            "VirtualOrPhysical": "Physical",
            "Internal": True,
            "WritableMedia": True,
            "DeviceBlockSize": 512,
            "TotalSize": 500 * 10**9,
            "BusProtocol": "Apple Fabric",
            "MediaName": "APPLE SSD",
            "DeviceTreePath": "IODeviceTree:/arm-io/ans",
        },
        "disk4": {
            "WholeDisk": True,
            "VirtualOrPhysical": "Physical",
            "Internal": False,
            "WritableMedia": True,
            "DeviceBlockSize": 512,
            "TotalSize": 64 * 10**9,
            "BusProtocol": "USB",
            "MediaName": "SanDisk Extreme",
            "DeviceTreePath": "IODeviceTree:/usb@1",
            "DeviceSerial": "SN1234",
        },
    }

    def fake_diskutil(*args: str) -> dict:
        if args[0] == "list":
            return {
                "AllDisksAndPartitions": [
                    {"DeviceIdentifier": name, "Partitions": []} for name in disk_info
                ]
            }
        if args[-1] == "/":
            return {
                "ParentWholeDisk": "disk3",
                "APFSPhysicalStores": [{"APFSPhysicalStore": "disk0s2"}],
            }
        return disk_info[args[-1]]

    seen: list[str] = []
    fake_file = tmp_path / "rdisk4"
    fake_file.write_bytes(bytes(4096))

    system = MacSystem(
        diskutil=fake_diskutil,
        unmount=lambda dev, again="": seen.append(f"unmount:{dev}:{again}"),
        eject=lambda dev: seen.append(f"eject:{dev}"),
        opener=drives.Direct(str(tmp_path)),
        geteuid=lambda: 501,
        which=lambda name: "/usr/sbin/diskutil" if name == "diskutil" else None,
        fsync=lambda fd: seen.append(f"fsync:{fd}"),
    )
    mac = MacHost(system)

    listed = mac.list_drives()
    assert [d.device for d in listed] == ["disk0", "disk4"]
    assert listed[0].why == "system"
    assert not listed[1].refused
    assert listed[1].serial == "SN1234"

    assert mac.path_of("disk4") == "/dev/rdisk4"
    assert mac.path_of("/dev/disk4") == "/dev/rdisk4"
    assert mac.path_of("/dev/rdisk4") == "/dev/rdisk4"
    with pytest.raises(InstallError):
        mac.path_of("disk4s1")

    mac.unmount("disk4", again="retry")
    assert mac.eject("disk4") is True
    assert seen[:2] == ["unmount:disk4:retry", "eject:disk4"]

    with mac.open_for_writing(str(fake_file)) as handle:
        handle.write(b"test")
        mac.fsync(handle)
    assert any(item.startswith("fsync:") for item in seen)

    assert not mac.is_admin()
    assert "sudo" in mac.how_to_be_admin()
    assert mac.missing_tools() == []

    no_tools = MacHost(MacSystem(which=lambda _n: None, geteuid=lambda: 0))
    assert no_tools.is_admin()
    assert no_tools.missing_tools() == ["diskutil"]


def test_drives_unmount_and_eject_route_through_host(monkeypatch: pytest.MonkeyPatch) -> None:
    target = FakeRawTarget(bytes(4096))
    fake = FakeHost([], target)
    monkeypatch.setattr(hosts, "host", lambda platform=None: fake)
    drives.unmount("sdb", again="try again")
    drives.eject("sdb")
    assert fake.events == ["unmount:sdb", "eject:sdb"]
    assert target.writes == 0


def test_mac_unmount_still_uses_diskutil_by_default(monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], **_kw: object) -> subprocess.CompletedProcess[bytes]:
        calls.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, b"", b"")

    monkeypatch.setattr(hosts, "host", lambda platform=None: MacHost())
    monkeypatch.setattr(drives.subprocess, "run", fake_run)
    drives.unmount("disk4")
    assert calls == [["diskutil", "unmountDisk", "disk4"]]


# ---- fingerprint & find() across changes and renumbering ----


@pytest.mark.parametrize(
    "field_change",
    [
        {"name": "Other Stick"},
        {"size": 128 * 10**9},
        {"bus": "SATA"},
        {"serial": "SERIAL-B"},
        {"place": "/sys/devices/usb2/2-2"},
    ],
)
def test_find_rejects_any_fingerprint_field_change_without_writing(
    field_change: dict[str, object],
) -> None:
    base = drives.Drive(
        device="sdb",
        name="SanDisk Extreme",
        size=64 * 10**9,
        bus="USB",
        place="/sys/devices/usb2/2-1",
        volumes=("OLD",),
        serial="SERIAL-A",
    )
    changed = drives.Drive(
        device=base.device,
        name=str(field_change.get("name", base.name)),
        size=int(field_change.get("size", base.size)),  # type: ignore[arg-type]
        bus=str(field_change.get("bus", base.bus)),
        place=str(field_change.get("place", base.place)),
        volumes=base.volumes,
        serial=str(field_change.get("serial", base.serial)),
    )
    assert base.fingerprint != changed.fingerprint
    target = FakeRawTarget(b"\xaa" * 4096)
    fake = FakeHost([changed], target)
    with pytest.raises(InstallError, match="another drive") as err:
        drives.find("sdb", base.fingerprint, current_host=fake)
    assert err.value.code == EXIT_REFUSED
    assert err.value.key == "another-drive"
    assert target.writes == 0


def test_find_rejects_drive_swapped_after_opening_before_any_write(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)

    original = drives.Drive("sdb", "Good SSD", size, "USB", "usb-1", (), serial="SER-1")
    intruder = drives.Drive("sdb", "Other SSD", size, "USB", "usb-2", (), serial="SER-2")
    initial_bytes = b"\xcc" * size
    target = FakeRawTarget(initial_bytes)
    fake = FakeHost([original], target)

    def swap_on_open() -> None:
        fake.drive_list = [intruder]

    fake.on_open_hook = swap_on_open

    with pytest.raises(InstallError, match="another drive"):
        drives.write_on_drive(image, "sdb", original.fingerprint, current_host=fake)
    assert target.writes == 0
    assert bytes(target.buf) == initial_bytes


def test_find_rejects_drive_taking_anothers_number(tmp_path: Path) -> None:
    drive_a = drives.Drive("sdb", "Stick A", 64 * 10**9, "USB", "usb-1", (), serial="AAA")
    drive_b = drives.Drive("sdc", "Stick B", 64 * 10**9, "USB", "usb-2", (), serial="BBB")
    # Drive A was unplugged and Drive B took device name sdb.
    drive_b_as_sdb = drives.Drive("sdb", "Stick B", 64 * 10**9, "USB", "usb-2", (), serial="BBB")
    target = FakeRawTarget(b"\x55" * 4096)
    fake = FakeHost([drive_b_as_sdb], target)
    assert drive_a.fingerprint != drive_b.fingerprint
    with pytest.raises(InstallError, match="another drive"):
        drives.find("sdb", drive_a.fingerprint, current_host=fake)
    with pytest.raises(InstallError, match="no drive is called sdc"):
        drives.find("sdc", drive_b.fingerprint, current_host=fake)
    assert target.writes == 0


# ---- write_on_drive, short writes and read-back bit flip ----


def test_write_on_drive_handles_short_writes_and_drops_cache_before_read_back(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size + 2 * MIB
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    good = drives.Drive("sdb", "USB SSD", size, "USB", "usb-1", (), serial="SSD1")
    # Every write() call accepts at most 131072 bytes (short writes!)
    target = FakeRawTarget(b"\xff" * size, max_write=128 * 1024)
    fake = FakeHost([good], target)
    stages: list[str] = []

    drives.write_on_drive(image, "sdb", good.fingerprint, stage=stages.append, current_host=fake)

    assert stages == ["write", "read-back"]
    assert fake.events == [
        f"list:{image.stat().st_size}",
        "unmount:sdb",
        "open:/fake/sdb",
        f"list:{image.stat().st_size}",
        "close:/fake/sdb",
    ]
    assert target.syncs >= 2
    assert target.cache_drops == 1
    assert target.writes > (40 * MIB) // (128 * 1024)
    assert gpt.read(target, size // gpt.SECTOR).sectors == size // gpt.SECTOR


def test_zero_byte_short_write_raises_install_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)

    target = FakeRawTarget(bytes(size), zero_write_after=2)
    with image.open("rb") as source, pytest.raises(InstallError, match="short write") as err:
        drives.copy(source, target, size)
    assert err.value.code == EXIT_CHECK


def test_read_back_catches_one_flipped_bit(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    image = make_small_image(tmp_path)
    size = image.stat().st_size
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    monkeypatch.setattr(drives, "CHUNK", MIB)

    good = drives.Drive("sdb", "USB SSD", size, "USB", "usb-1", (), serial="SSD1")
    target = FakeRawTarget(bytes(size), flip_on_read_at=2 * MIB + 137)
    fake = FakeHost([good], target)

    with pytest.raises(InstallError, match="does not give back") as err:
        drives.write_on_drive(image, "sdb", good.fingerprint, current_host=fake)
    assert err.value.code == EXIT_CHECK
    assert target.cache_drops == 1


def test_choose_normalizes_linux_mac_and_windows_device_names() -> None:
    listed = [
        drives.Drive("disk4", "Mac USB", 64 * 10**9, "USB", "p1", ()),
        drives.Drive("sdb", "Linux USB", 64 * 10**9, "USB", "p2", ()),
        drives.Drive("ramdisk0", "Edge Name", 64 * 10**9, "USB", "p3", ()),
        drives.Drive("PhysicalDrive2", "Win USB", 64 * 10**9, "USB", "p4", ()),
    ]
    assert drives.choose("/dev/rdisk4", listed).device == "disk4"
    assert drives.choose("/dev/sdb", listed).device == "sdb"
    assert drives.choose("/dev/ramdisk0", listed).device == "ramdisk0"
    assert drives.choose(r"\\.\PhysicalDrive2", listed).device == "PhysicalDrive2"
    assert drives.choose("physicaldrive2", listed).device == "PhysicalDrive2"
    assert os.fspath(Path("ok")) == "ok"


def test_kitlist_includes_all_host_modules() -> None:
    from tools.installer import kitlist

    root = Path(drives.__file__).resolve().parents[2]
    matched = {
        path.relative_to(root).as_posix()
        for pattern in kitlist.PYTHON
        for path in root.glob(pattern)
    }
    for name in ("__init__.py", "mac.py", "linux.py", "windows.py"):
        assert f"tools/installer/hosts/{name}" in matched
