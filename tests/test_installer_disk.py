"""The disk: FAT32, the partition table, the boot files, the composer, the copy on a drive."""

from __future__ import annotations

import io
import os
import random
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tools.installer import boot, compose, drives, fat32, gpt, hosts
from tools.installer.common import InstallError, parse_size
from tools.installer.hosts.mac import MacHost
from tools.installer.kernel import MEASURES, PROFILES, boot_line

MIB = 1 << 20
GUIDS = [f"{number:08X}-0000-4000-8000-000000000000" for number in range(1, 5)]
TEMPLATE = (Path(boot.__file__).parents[2] / "configs/installer/config.txt").read_text()


# ---- FAT32 ----


def test_the_files_of_a_fat32_partition_come_back(tmp_path: Path) -> None:
    large = tmp_path / "large"
    large.write_bytes(random.Random(1).randbytes(3 * MIB + 17))
    files = {
        "config.txt": b"kernel=kernel8.img\n",
        "bcm2712-rpi-5-b.dtb": b"\xd0\x0d\xfe\xed" * 100,
        "payload.bin": large,
        "payload-strict.bin": b"x" * 512,
        ".metadata_never_index": b"",
        "README.txt": b"what this is",
    }
    image = tmp_path / "disk"
    with image.open("w+b") as handle:
        handle.truncate(MIB + 64 * MIB)
        fat32.write(handle, MIB, 64 * MIB, files, volume_id=7)
        found = fat32.read_files(handle, MIB)
        shape = fat32.read_shape(handle, MIB)
    assert found == {
        name: content.read_bytes() if isinstance(content, Path) else content
        for name, content in files.items()
    }
    assert shape["label"] == "BOOT" and shape["sectors"] == 64 * MIB // 512
    _fsck_msdos(image, MIB, 64 * MIB)


def _fsck_msdos(image: Path, offset: int, size: int) -> None:
    """Apple's or dosfstools' own opinion, where there is one."""
    tool = shutil.which("fsck.fat", path="/usr/sbin:/sbin:/usr/bin")
    if tool is None:
        return
    part = image.with_name("part")
    part.write_bytes(image.read_bytes()[offset : offset + size])
    assert subprocess.run([tool, "-n", str(part)], capture_output=True).returncode == 0


def test_fat32_refuses_what_does_not_fit_or_is_no_name() -> None:
    for files in ({"a/b": b""}, {"A": b"", "a": b""}, {"big": b"x" * (65 * MIB)}):
        with pytest.raises(InstallError):
            fat32.write(io.BytesIO(), 0, 64 * MIB, files)
    with pytest.raises(InstallError):
        fat32.write(io.BytesIO(), 0, 16 * MIB, {})  # that would be FAT16


def test_a_broken_table_is_seen(tmp_path: Path) -> None:
    disk = io.BytesIO(bytes(64 * MIB))
    fat32.write(disk, 0, 64 * MIB, {"a": b"x" * 5000})
    disk.seek(32 * 512 + 12)
    disk.write(b"\x05\0\0\0")
    with pytest.raises(InstallError, match="differ"):
        fat32.read_files(disk, 0)


# ---- the partition table ----


def table(sectors: int = 8192) -> gpt.Table:
    parts = gpt.sequence([(gpt.EFI, GUIDS[1], "BOOT", MIB), (gpt.APFS, GUIDS[2], "macOS", MIB)])
    return gpt.Table(GUIDS[0], sectors, parts)


def test_the_table_comes_back_and_a_change_is_seen() -> None:
    disk = io.BytesIO(bytes(8192 * 512))
    gpt.write(disk, table())
    assert gpt.read(disk, 8192) == table()
    for place in (512 + 40, 1024 + 5, (8192 - 1) * 512 + 40, (8192 - 33) * 512 + 5):
        broken = io.BytesIO(disk.getvalue())
        broken.seek(place)
        byte = broken.read(1)[0]
        broken.seek(place)
        broken.write(bytes([byte ^ 1]))
        with pytest.raises(InstallError):
            gpt.read(broken, 8192)
    with pytest.raises(InstallError, match="not at the end"):
        gpt.read(disk, 9000)


def test_the_table_is_what_the_other_tool_of_the_repository_reads(tmp_path: Path) -> None:
    from tools.rootimage.gptdisk import _parse_gpt_header

    head, tail = gpt.render(table())
    assert _parse_gpt_header(head[512:1024], "primary")
    assert _parse_gpt_header(tail[-512:], "backup")


def test_partitions_over_each_other_or_outside_are_refused() -> None:
    one = gpt.Partition(gpt.EFI, GUIDS[1], 2048, 4095, "one")
    for other in ((4095, 5000), (5000, 8190), (3, 100), (6000, 5000)):
        two = gpt.Partition(gpt.APFS, GUIDS[2], *other, "two")
        with pytest.raises(InstallError):
            gpt.render(gpt.Table(GUIDS[0], 8192, (one, two)))


# ---- BOOT ----


@pytest.mark.parametrize("profile", list(PROFILES))
def test_config_txt_starts_the_chosen_profile(profile: str) -> None:
    text = boot.config_text(TEMPLATE, profile)
    assert boot.chosen_payload(text) == PROFILES[profile].payload
    assert text.count("ramfsfile=") == len(PROFILES)
    # Each line loads the NVRAM of macOS behind the payload: the payload, a comma, the file.
    for entry in PROFILES.values():
        line = f"ramfsfile={entry.payload},{boot.NVRAM}"
        assert text.count(line) == 1 and len(line) <= boot.LONGEST_LINE
        assert boot.ramdisk_files(entry.payload) == f"{entry.payload},{boot.NVRAM}"
    assert boot.setting(text, "ramfsaddr") == "0x10000000"
    assert boot.setting(text, "pciex4_reset") == "0"
    assert boot.setting(text, "usb_max_current_enable") == "1"


def test_config_txt_with_two_payloads_or_none_is_refused() -> None:
    text = boot.config_text(TEMPLATE, "open")
    for wrong in (text.replace("#ramfsfile", "ramfsfile"), text.replace("\nramfsfile", "\n#x")):
        with pytest.raises(InstallError, match="payloads"):
            boot.chosen_payload(wrong)


def test_a_long_line_of_config_txt_is_refused() -> None:
    # after a comment of 98 characters the firmware skips the next line (docs/facts.md)
    for size, good in ((boot.LONGEST_LINE, True), (boot.LONGEST_LINE + 1, False), (98, False)):
        template = "#" * size + "\n" + TEMPLATE
        if good:
            assert boot.config_text(template, "strict").startswith("#" * size)
        else:
            with pytest.raises(InstallError, match="too long"):
                boot.config_text(template, "strict")


def words(profile: str, **more: bool) -> set[str]:
    line = boot_line(PROFILES[profile], **more)
    assert len(line.line) <= 1023
    assert bool(line.kernel) == more.get("split", False)
    return set(line.line.split()) | set(line.kernel.split())


@pytest.mark.parametrize("split", [False, True])
def test_the_two_starts_have_apples_protections_and_differ_by_one(split: bool) -> None:
    """Where stand-ins answered for Apple's Sandbox, macOS kept the Wi-Fi off, and the folders that
    it made were refused to their own programs under the real one (m27-ssd-14, m27-ssd-16)."""
    assert set(PROFILES) == {"open", "strict"}
    assert (PROFILES["open"].sip_off, PROFILES["strict"].sip_off) == (2, 0)
    assert words("open", split=split) == words("strict", split=split)
    for name in PROFILES:
        line = words(name, split=split)
        assert "dtvapplesec=255" in line
        assert not {"ipc_control_port_options", "dtvsbcheck"} & {w.split("=")[0] for w in line}
        # on one line, what only measures may have made room; nothing else goes
        gone = {word.split("=")[0] for word in words(name, split=True) - line}
        assert gone <= (set() if split else set(MEASURES))
    for profile in PROFILES:
        assert "dtvnet_open=0" in words(profile, split=split, local_network=True)
        assert "dtvnet_open=2" in words(profile, split=split)
        assert "dtvnet_open=1" not in words(profile, split=split)
        assert "dtvscreen2=1" in words(profile, split=split, second_screen=True)
        assert "dtvscreen2=1" not in words(profile, split=split)
        assert "dtvnvme=1" in words(profile, split=split)  # on by itself: nothing to ask for


# ---- the composer ----


@pytest.fixture
def image(tmp_path: Path) -> Path:
    """A small disk: the containers are random bytes, for the composer does not look into them."""
    noise = random.Random(2)
    isc, container = tmp_path / "isc", tmp_path / "container"
    isc.write_bytes(noise.randbytes(MIB))
    with container.open("wb") as handle:
        handle.write(noise.randbytes(MIB))
        handle.seek(5 * MIB)
        handle.write(noise.randbytes(4096))
        handle.truncate(8 * MIB)
    out = tmp_path / "disk.img"
    compose.compose(
        out,
        boot={"config.txt": b"hello"},
        isc=isc,
        container=container,
        boot_size=40 * MIB,
        guids=GUIDS,
    )
    return out


def test_the_parts_are_at_their_places(image: Path, tmp_path: Path) -> None:
    with image.open("rb") as handle:
        found = gpt.read(handle, image.stat().st_size // 512)
        assert [entry.name for entry in found.partitions] == ["BOOT", "iSC", "macOS"]
        assert [entry.kind for entry in found.partitions] == [gpt.EFI, gpt.APFS_ISC, gpt.APFS]
        assert all(entry.offset % MIB == 0 for entry in found.partitions)
        assert fat32.read_files(handle, found.partitions[0].offset) == {"config.txt": b"hello"}
        for name, entry in zip(("isc", "container"), found.partitions[1:], strict=True):
            handle.seek(entry.offset)
            assert handle.read(entry.size) == (tmp_path / name).read_bytes()


def test_an_image_that_is_there_is_never_replaced(image: Path, tmp_path: Path) -> None:
    before = image.read_bytes()
    with pytest.raises(InstallError, match="exists already"):
        compose.compose(image, boot={}, isc=tmp_path / "isc", container=tmp_path / "container")
    assert image.read_bytes() == before


def test_a_composition_that_fails_leaves_nothing(tmp_path: Path) -> None:
    (tmp_path / "small").write_bytes(bytes(4096))
    with pytest.raises(InstallError):
        compose.compose(
            tmp_path / "out",
            boot={"a/b": b""},
            isc=tmp_path / "small",
            container=tmp_path / "small",
        )
    assert [path.name for path in tmp_path.iterdir()] == ["small"]


# ---- the drive ----


def info(**more: object) -> dict:
    """What ``diskutil info`` says of a good USB drive."""
    return {
        "WholeDisk": True,
        "VirtualOrPhysical": "Physical",
        "Internal": False,
        "WritableMedia": True,
        "DeviceBlockSize": 512,
        "TotalSize": 64 * 10**9,
        "BusProtocol": "USB",
        "MediaName": "Good Drive",
        "DeviceTreePath": "IODeviceTree:/usb@1",
        **more,
    }


class FakeDiskutil:
    """The Mac of the tests: its system is on disk3, whose APFS container is on disk0."""

    def __init__(self, **disks: dict) -> None:
        system = info(Internal=True, MediaName="APPLE SSD", BusProtocol="Apple Fabric")
        self.disks = {"disk0": system, **disks}

    def __call__(self, *arguments: str) -> dict:
        if arguments[0] == "list":
            listed = [
                {"DeviceIdentifier": name, "Partitions": [{"VolumeName": "Old"}]}
                for name in self.disks
            ]
            return {"AllDisksAndPartitions": listed}
        if arguments[-1] == "/":
            stores = [{"APFSPhysicalStore": "disk0s2"}]
            return {"ParentWholeDisk": "disk3", "APFSPhysicalStores": stores}
        return self.disks[arguments[-1]]


@pytest.mark.parametrize(
    ("more", "reason"),
    [
        ({}, ""),
        ({"Internal": True, "BusProtocol": "Secure Digital"}, ""),
        ({"Internal": True}, "inside the Mac"),
        ({"WritableMedia": False}, "write-protected"),
        ({"VirtualOrPhysical": "Virtual"}, "not a physical disk"),
        ({"WholeDisk": False}, "not a whole disk"),
        ({"DeviceBlockSize": 4096}, "4096 bytes"),
        ({"TotalSize": 16 * 10**9}, "too small"),
    ],
)
def test_which_drives_may_be_written(more: dict, reason: str) -> None:
    found = {drive.device: drive for drive in drives.list_drives(FakeDiskutil(disk4=info(**more)))}
    assert found["disk0"].refused.startswith("macOS runs from it")
    assert reason in found["disk4"].refused and bool(found["disk4"].refused) == bool(reason)


@pytest.mark.parametrize("missing", ["Internal", "WritableMedia", "VirtualOrPhysical", "WholeDisk"])
def test_a_word_that_diskutil_does_not_say_refuses_the_drive(missing: str) -> None:
    said = info()
    del said[missing]
    assert drives.list_drives(FakeDiskutil(disk4=said))[1].refused


def test_the_disk_of_the_system_is_refused_even_outside_the_mac() -> None:
    ask = FakeDiskutil()
    ask.disks["disk0"] = info()  # a Mac that runs from a USB drive
    with pytest.raises(InstallError, match="macOS runs from it"):
        drives.choose("disk0", drives.list_drives(ask))


@pytest.mark.parametrize(
    ("place", "offered"),
    [
        ("/System/Volumes/Preboot", False),
        ("/System/Volumes/Data", False),
        ("/System/Volumes/VM", False),
        ("/Volumes/Work", False),  # the home folder is there
        ("/Volumes/Backup", True),
        ("", True),
    ],
)
def test_a_drive_that_the_running_macos_uses_is_refused(
    place: str, offered: bool, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Two disks that hold a macOS: the start is from one, a volume of the other is in use."""
    monkeypatch.setattr(drives, "_home_volume", lambda: "/Volumes/Work")
    ask = FakeDiskutil(disk4=info(), disk6=info(MediaName="Other Drive"))
    container = {
        "DeviceIdentifier": "disk5",
        "APFSPhysicalStores": [{"DeviceIdentifier": "disk4s3"}],
        "APFSVolumes": [{"DeviceIdentifier": "disk5s1"}, {"MountPoint": place}],
    }

    def two_systems(*arguments: str) -> dict:
        said = ask(*arguments)
        if arguments == ("list", "-plist"):
            said["AllDisksAndPartitions"].append(container)
        return said

    found = {drive.device: drive for drive in drives.list_drives(two_systems)}
    assert bool(found["disk4"].refused) != offered
    assert found["disk4"].why == ("" if offered else "system")
    assert not found["disk6"].refused


def test_a_plain_volume_with_the_home_folder_is_refused(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(drives, "_home_volume", lambda: "/Volumes/Work")
    ask = FakeDiskutil(disk4=info())

    def plain(*arguments: str) -> dict:
        said = ask(*arguments)
        if arguments[0] == "list":
            said["AllDisksAndPartitions"][1]["Partitions"] = [{"MountPoint": "/Volumes/Work"}]
        return said

    assert drives.list_drives(plain)[1].why == "system"


def test_the_volume_of_the_home_folder_is_found(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    folder = tmp_path / "drive" / "people" / "me"
    folder.mkdir(parents=True)
    monkeypatch.setattr(Path, "home", lambda: folder)
    real = os.path.realpath(tmp_path / "drive")
    monkeypatch.setattr(os.path, "ismount", lambda path: str(path) in (real, "/"))
    assert drives._home_volume() == real


def test_nothing_is_offered_when_the_disk_of_the_system_is_not_known() -> None:
    ask = FakeDiskutil(disk4=info())

    def half(*arguments: str) -> dict:
        return {"ParentWholeDisk": "disk3"} if arguments[-1] == "/" else ask(*arguments)

    with pytest.raises(InstallError, match="nothing is offered"):
        drives.list_drives(half)


def test_a_drive_is_chosen_by_its_exact_name() -> None:
    found = drives.list_drives(FakeDiskutil(disk4=info()))
    assert drives.choose("/dev/disk4", found).name == "Good Drive"
    for wrong in ("disk4s1", "disk40", "", "Good Drive"):
        with pytest.raises(InstallError):
            drives.choose(wrong, found)


@pytest.mark.parametrize("typed", ["", "y", "yes", "good drive", "disk4", "Good"])
def test_only_the_name_of_the_drive_confirms(typed: str) -> None:
    drive = drives.list_drives(FakeDiskutil(disk4=info()))[1]
    with pytest.raises(InstallError, match="nothing was written"):
        drives.confirm(drive, lambda _question: typed)
    drives.confirm(drive, lambda _question: " Good Drive ")


def small_drive(monkeypatch: pytest.MonkeyPatch, folder: Path, size: int) -> FakeDiskutil:
    """A file in the place of ``/dev/rdisk4``."""
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    (folder / "rdisk4").write_bytes(b"\xaa" * size)
    return FakeDiskutil(disk4=info(TotalSize=size))


def test_a_drive_gets_the_image_and_a_table_of_its_own_size(
    image: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    size = image.stat().st_size + 7 * MIB
    ask = small_drive(monkeypatch, tmp_path, size)
    mark = drives.list_drives(ask)[1].fingerprint
    drives.write_as_root(image, "disk4", mark, ask, folder=str(tmp_path))
    with (tmp_path / "rdisk4").open("rb") as handle, image.open("rb") as source:
        assert handle.seek(0, os.SEEK_END) == size
        found = gpt.read(handle, size // 512)
        same = gpt.read(source, image.stat().st_size // 512)
        assert found.partitions == same.partitions and found.sectors == size // 512
        end = found.partitions[-1].offset + found.partitions[-1].size
        handle.seek(MIB)
        source.seek(MIB)
        assert handle.read(end - MIB) == source.read(end - MIB)


def test_another_drive_with_the_same_number_is_not_written(
    image: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    ask = small_drive(monkeypatch, tmp_path, image.stat().st_size)
    mark = drives.list_drives(ask)[1].fingerprint
    ask.disks["disk4"] = {**ask.disks["disk4"], "DeviceTreePath": "IODeviceTree:/usb@2"}
    before = (tmp_path / "rdisk4").read_bytes()
    with pytest.raises(InstallError, match="another drive"):
        drives.write_as_root(image, "disk4", mark, ask, folder=str(tmp_path))
    assert (tmp_path / "rdisk4").read_bytes() == before


def test_a_drive_too_small_is_not_written(
    image: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    ask = small_drive(monkeypatch, tmp_path, image.stat().st_size - MIB)
    mark = drives.list_drives(ask)[1].fingerprint
    with pytest.raises(InstallError, match="too small"):
        drives.write_as_root(image, "disk4", mark, ask, folder=str(tmp_path))


def test_a_drive_that_is_in_use_can_be_tried_again(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    busy = b"Unmount of disk4 failed: at least one volume could not be unmounted\n"
    busy += b"Unmount was dissented by PID 957 (/System/Library/CoreServices/Finder.app)\n"
    answers = [subprocess.CompletedProcess([], 1, b"", busy)] * 2
    answers.append(subprocess.CompletedProcess([], 0, b"", b""))
    questions: list[str] = []
    calls: list[list[str]] = []

    def run(command: list[str], **_more: object) -> subprocess.CompletedProcess:
        calls.append(command)
        return answers[len(calls) - 1]

    monkeypatch.setattr(hosts, "host", lambda *_: MacHost())  # diskutil's words, on any machine
    monkeypatch.setattr(drives.subprocess, "run", run)
    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr("builtins.input", questions.append)
    drives.unmount("disk4")
    assert calls == [["diskutil", "unmountDisk", "disk4"]] * 3 and len(questions) == 2
    assert "Finder.app" in capsys.readouterr().out

    # a script has nobody to ask: it ends with the same words
    calls.clear()
    monkeypatch.setattr(sys.stdin, "isatty", lambda: False, raising=False)
    with pytest.raises(InstallError, match="Finder.app") as stopped:
        drives.unmount("disk4")
    assert "run the same command again" in stopped.value.hint


class Faulty(io.BytesIO):
    """A drive that stops, or that forgets what it was given."""

    stop_after = 0
    forget_at = -1

    def write(self, data) -> int:  # type: ignore[no-untyped-def]
        if self.stop_after and self.tell() >= self.stop_after:
            raise OSError("the cable was pulled out")
        return super().write(data)

    def read(self, size: int = -1) -> bytes:
        place = self.tell()
        data = super().read(size)
        if place <= self.forget_at < place + len(data):
            at = self.forget_at - place
            data = data[:at] + bytes([data[at] ^ 1]) + data[at + 1 :]
        return data

    def fileno(self) -> int:
        return os.open(os.devnull, os.O_RDONLY)


def test_a_copy_that_stops_leaves_no_partition_table(
    image: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(drives, "_sync", lambda _target: None)
    monkeypatch.setattr(drives, "CHUNK", MIB)
    target = Faulty(image.read_bytes())
    target.stop_after = 20 * MIB
    with image.open("rb") as source, pytest.raises(OSError, match="cable"):
        drives.copy(source, target, image.stat().st_size)
    with pytest.raises(InstallError):
        gpt.read(target, image.stat().st_size // 512)


def test_a_drive_that_does_not_give_back_what_it_was_given_is_seen(
    image: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(drives, "_sync", lambda _target: None)
    size = image.stat().st_size
    target = Faulty(bytes(size))
    with image.open("rb") as source:
        found = drives.copy(source, target, size)
        drives.read_back(source, target, found)
        target.forget_at = 43 * MIB
        with pytest.raises(InstallError, match="does not give back"):
            drives.read_back(source, target, found)


def test_sizes() -> None:
    assert parse_size("60g") == 60 * 10**9 and parse_size("512MB") == 512 * 10**6
    for wrong in ("", "g", "-1g", "1.5g", "60x"):
        with pytest.raises(InstallError):
            parse_size(wrong)
