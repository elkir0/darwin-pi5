"""The engine of the installer's window on Windows (``darwin-pi5-install serve``): what ``look``
says there, the drives by the host, the job in a job object, the stop by the line ``stop``, the
zone and the language of Windows, and the folder of the work.

Every Win32 call goes through a fake: nothing here opens a drive, and the tests pass on a Mac, on
Linux and on Windows. One test alone wants the real Windows, and is skipped elsewhere: the job
object of the system, with a child that starts a grandchild.
"""

from __future__ import annotations

import _thread
import contextlib
import dataclasses
import io
import json
import os
import platform
import queue
import signal
import subprocess
import sys
import textwrap
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import BinaryIO

import pytest

from tests import installer_window as fake
from tests.test_installer_service import Window, the_drive_holds
from tests.test_installer_windows import GB, MIB, FakeDisk, FakeVolume, base_windows_pc
from tools.installer import common, drives, hosts, service, settings, zones
from tools.installer.common import InstallError
from tools.installer.hosts import Computer, FixedDrive
from tools.installer.hosts import mac as mac_host
from tools.installer.hosts.windows import BUS_TYPE_SATA, WINDOWS_11_BUILD, WindowsHost

NO_ROOM = (lambda _folder: 0, lambda _folder: False)  # the home is short, and not there


# ---- the computer ----


def test_the_windows_host_says_the_computer_as_the_contract_does() -> None:
    host = WindowsHost(base_windows_pc())
    assert host.computer().said() == {
        "name": "Windows 11",
        "version": "10.0.26100",
        "fit": True,
        "why": "",
    }
    system = base_windows_pc()
    system.version = (10, 0, 19045, 0)
    computer = WindowsHost(system).computer()
    assert (computer.name, computer.version) == ("Windows 10", "10.0.19045")
    system.version = (10, 0, WINDOWS_11_BUILD, 0)
    assert WindowsHost(system).computer().name == "Windows 11"  # 22000 and later is 11
    system.version = (10, 0, WINDOWS_11_BUILD - 1, 0)
    assert WindowsHost(system).computer().name == "Windows 10"
    system.version = (10, 0, 20348, 1)  # a server says so, whatever its build
    computer = WindowsHost(system).computer()
    assert (computer.name, computer.fit) == ("Windows Server", True)


@pytest.mark.parametrize(
    ("change", "why"),
    [
        ({"version": (10, 0, 18361, 0)}, "old"),
        ({"version": (6, 1, 7601, 0)}, "old"),
        ({"version": (10, 0, 18362, 0)}, ""),  # the oldest that is fit
        ({"processor": "x86"}, "arch"),
        ({"processor": "ARM64"}, ""),  # 64 bits too
        ({"admin": False}, "not-admin"),
    ],
)
def test_a_windows_that_cannot_be_used_says_why(change: dict, why: str) -> None:
    system = base_windows_pc()
    for name, value in change.items():
        setattr(system, name, value)
    computer = WindowsHost(system).computer()
    assert (computer.fit, computer.why) == (why == "", why)


def test_the_oldest_reason_comes_first() -> None:
    system = base_windows_pc()
    system.version, system.processor, system.admin = (6, 1, 7601, 0), "x86", False
    assert WindowsHost(system).computer().why == "old"  # not ``arch``, nor ``not-admin``


def test_the_mac_says_macos_and_its_chip() -> None:
    host = mac_host.MacHost(mac_host.MacSystem(machine=lambda: "arm64", mac_version=lambda: "27.2"))
    assert host.computer().said() == {"name": "macOS", "version": "27.2", "fit": True, "why": ""}
    older = mac_host.MacHost(mac_host.MacSystem(machine=lambda: "x86_64"))
    assert older.computer().fit is False and older.computer().why == "arch"


# ---- the zone and the language of Windows ----


def test_the_zone_of_windows_is_read_from_icu_with_the_region_of_the_user() -> None:
    system = base_windows_pc()
    assert WindowsHost(system).zone() == "America/Guadeloupe"  # SA Western Standard Time, GP
    assert system.events == ["icu:SA Western Standard Time:GP"]
    system.time_zone, system.geo = "Romance Standard Time", "FR"
    assert WindowsHost(system).zone() == "Europe/Paris"


def test_the_zone_of_windows_is_asked_again_without_the_region_then_alone() -> None:
    system = base_windows_pc()
    system.time_zone, system.geo = "Custom Zone", "XX"
    system.icu = {("Custom Zone", ""): "Europe/Paris"}  # known without a region only
    assert WindowsHost(system).zone() == "Europe/Paris"
    assert system.events == ["icu:Custom Zone:XX", "icu:Custom Zone:"]


def test_the_zone_of_windows_falls_back_to_etc_utc() -> None:
    system = base_windows_pc()
    system.time_zone, system.geo = "Nowhere Time", "FR"
    assert WindowsHost(system).zone() == "Etc/UTC"  # ICU knows it with no region
    assert system.events == ["icu:Nowhere Time:FR", "icu:Nowhere Time:"]
    system.events.clear()
    system.time_zone = ""  # nothing in the registry
    assert WindowsHost(system).zone() == "Etc/UTC" and system.events == []


def test_the_language_of_windows_is_the_locale_through_the_rule() -> None:
    system = base_windows_pc()
    host = WindowsHost(system)
    for given, found in (
        ("fr_GP", "fr-GP"),
        ("de_DE", "de-DE"),
        ("zh-Hans-CN", "zh-Hans-CN"),
        ("en", ""),  # no region: the rule of the installer wants one
        ("", ""),
    ):
        system.locale = given
        assert host.language() == found, given


def test_the_defaults_of_windows_come_from_the_host_and_are_known_zones(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    system = base_windows_pc()
    monkeypatch.setattr(sys, "platform", "win32")
    monkeypatch.setattr(hosts, "host", lambda *_a, **_k: WindowsHost(system))
    assert settings.mac_language() == "fr-GP"
    assert settings.mac_defaults() == {
        "language": "fr-GP",
        "keyboard": "french",  # the keyboard goes with the language, whatever the region
        "timezone": "America/Guadeloupe",
        "hostname": settings.DEFAULT_HOSTNAME,
    }
    system.locale, system.time_zone = "de_DE", "Romance Standard Time"
    assert settings.mac_defaults()["keyboard"] == "german"
    system.time_zone, system.geo = "Nowhere Time", "FR"
    assert settings.mac_zone() == "Etc/UTC"  # ICU has no name for it: the zone of no country


# ---- the zone list made on a Mac ----


def test_the_zone_list_is_the_zone_database_s() -> None:
    listed = zones.ZONES
    assert listed == tuple(sorted(listed)) and len(listed) == len(set(listed)) > 400
    assert "posixrules" not in listed  # a file of Apple's folder, not a zone to choose
    for name in ("Europe/Paris", "Etc/UTC", "America/Guadeloupe", "America/Argentina/Buenos_Aires"):
        assert name in listed
    assert all(settings.ZONE.fullmatch(name) for name in listed)
    source = Path(zones.__file__).read_bytes()
    assert source.isascii() and b"\0" not in source  # a text file of the kit
    assert max(len(line) for line in source.split(b"\n")) <= 100


@pytest.mark.skipif(sys.platform != "darwin", reason="the list was made on a Mac's database")
def test_a_mac_is_compared_to_the_list() -> None:
    """The list was made once on a Mac; a Mac whose zone database is newer says so here. Only a
    Mac: the database of Linux is another one (other folders, another version)."""
    if not settings.ZONEINFO.is_dir():
        pytest.skip("no zone database on this computer")
    read, listed = zones.from_database(), zones.ZONES
    if read != listed:
        pytest.fail(
            "the zone list is not this Mac's database: run `python3 -m tools.installer.zones` and "
            f"put its output in ZONES (only in the database: {sorted(set(read) - set(listed))}, "
            f"only in the list: {sorted(set(listed) - set(read))})"
        )


def test_where_there_is_no_zone_database_the_list_made_on_a_mac_is_given(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(settings, "ZONEINFO", Path("no-zoneinfo"))
    assert settings.timezones() == [] and settings.zones() == zones.ZONES
    engine = service.Engine(lambda _line: None, service.Tools(), service.spawn_child)
    offered = engine._choices({}, "")["timezones"]  # what the window shows: a real Windows had none
    assert offered == list(zones.ZONES)
    assert settings.known_zone("Europe/Paris") and not settings.known_zone("Mars/Olympus")
    filled = {"name": "marie", "password": "a secret!", "hostname": "pi", "language": "fr-FR"}
    assert settings.check_settings({**filled, "timezone": "Europe/Paris"})[0] == []
    (problem,) = settings.check_settings({**filled, "timezone": "Mars/Olympus"})[0]
    assert (problem.field, problem.key) == ("timezone", "unknown")


# ---- the folder of the work ----


def disk(letter: str, free: int, system: str = "NTFS", ours: bool = False) -> FixedDrive:
    return FixedDrive(f"{letter}:\\", free, system, ours)


def on(letter: str) -> str:
    """The folder of the work at the root of a disk, as this system writes it."""
    return os.fspath(Path(f"{letter}:\\") / "darwin-pi5-work")


def test_the_work_stays_in_the_home_when_its_disk_has_the_room() -> None:
    home = Path("home") / "darwin-pi5-work"
    fixed = [disk("D", 900 * GB)]
    assert service.work_folder(MIB, home, fixed, lambda _f: 10**12, lambda _f: False) == home
    # there already: kept, however little room there is
    assert service.work_folder(10**30, home, fixed, lambda _f: 0, lambda f: f == home) == home


def test_the_work_goes_to_the_fixed_ntfs_disk_with_the_most_room_if_it_has_enough() -> None:
    home = Path("home") / "darwin-pi5-work"
    fixed = [disk("D", 300 * GB), disk("E", 900 * GB), disk("F", 100 * GB)]
    found = service.work_folder(500 * GB, home, fixed, *NO_ROOM)
    assert os.fspath(found) == on("E")
    assert service.work_folder(10**30, home, fixed, *NO_ROOM) == home  # none has enough


def test_a_work_folder_of_ours_wins_over_the_disk_with_the_most_room() -> None:
    home = Path("home") / "darwin-pi5-work"
    fixed = [disk("D", 100 * GB, ours=True), disk("E", 900 * GB)]
    assert os.fspath(service.work_folder(500 * GB, home, fixed, *NO_ROOM)) == on("D")
    # the first of them in the order of the letters
    fixed = [disk("E", 900 * GB, ours=True), disk("F", 900 * GB, ours=True)]
    assert os.fspath(service.work_folder(MIB, home, fixed, *NO_ROOM)) == on("E")
    # one of ours is taken even when its disk is short: it is where the work already is
    fixed = [disk("D", 1 * GB, ours=True), disk("E", 900 * GB)]
    assert os.fspath(service.work_folder(500 * GB, home, fixed, *NO_ROOM)) == on("D")


def test_fat32_and_exfat_are_never_the_work_folder_and_it_is_said_why(
    capsys: pytest.CaptureFixture[str],
) -> None:
    home = Path("home") / "darwin-pi5-work"
    fixed = [disk("D", 900 * GB, "FAT32"), disk("E", 800 * GB, "exFAT"), disk("F", 10 * GB)]
    assert service.work_folder(500 * GB, home, fixed, *NO_ROOM) == home
    said = capsys.readouterr().err
    assert "D:\\ has room, but is FAT32: it cannot be the work folder" in said
    assert "E:\\ has room, but is exFAT" in said
    assert said.count("its files cannot be over 4 GB and it has no sparse files") == 2
    # the name of the file system is read without regard to its case
    assert service.work_folder(500 * GB, home, [disk("G", 900 * GB, "ExFAT")], *NO_ROOM) == home
    assert "G:\\ has room, but is ExFAT" in capsys.readouterr().err
    # one of them that is not the drive with the room is not named
    fixed = [disk("D", 1 * GB, "FAT32"), disk("F", 10 * GB)]
    assert service.work_folder(500 * GB, home, fixed, *NO_ROOM) == home
    assert capsys.readouterr().err == ""
    # and it is not taken even when it says it is ours
    assert service.work_folder(MIB, home, [disk("D", 900 * GB, "exFAT", True)], *NO_ROOM) == home


def test_a_disk_that_is_not_ntfs_is_not_taken() -> None:
    home = Path("home") / "darwin-pi5-work"
    assert service.work_folder(MIB, home, [disk("D", 900 * GB, "ReFS", True)], *NO_ROOM) == home


def test_the_host_says_which_fixed_disks_have_a_work_folder_of_ours() -> None:
    system = base_windows_pc()
    system.drives_fixed = [("C:\\", 512 * GB, "NTFS"), ("D:\\", 900 * GB, "NTFS")]
    # Windows says "fixed" of a USB SSD too: E: is not a place to work, but a drive to erase
    system.drives_fixed += [("E:\\", 900 * GB, "NTFS"), ("F:\\", 900 * GB, "NTFS")]
    system.ours = {"D:\\", "E:\\"}
    system.add_disk(FakeDisk(2, bus_type=BUS_TYPE_SATA, removable=False, serial="D2"))
    system.add_volume(FakeVolume("\\\\?\\Volume{two}\\", [2], ["D:\\"]))  # F: says no disk
    assert WindowsHost(system).fixed_drives() == [
        FixedDrive("C:\\", 512 * GB, "NTFS", False),
        FixedDrive("D:\\", 900 * GB, "NTFS", True),
    ]
    for elsewhere in ("darwin", "linux"):
        assert hosts.host(elsewhere).fixed_drives() == []


def windows_engine(monkeypatch: pytest.MonkeyPatch) -> tuple[list[tuple[object, ...]], Path]:
    """The real ``Tools`` on the way of Windows, with the choice of the work folder replaced by
    one that writes down what it is asked and answers another disk. The defaults of ``Tools``
    are the real ones (the home folder of whoever runs the test, the room of its disk): nothing
    is read there, for the choice alone is replaced."""
    system = base_windows_pc()
    system.drives_fixed = [("D:\\", 900 * GB, "NTFS")]
    system.add_disk(FakeDisk(2, bus_type=BUS_TYPE_SATA, removable=False, serial="D2"))
    system.add_volume(FakeVolume("\\\\?\\Volume{two}\\", [2], ["D:\\"]))
    monkeypatch.setattr(hosts, "host", lambda *_a, **_k: WindowsHost(system))
    monkeypatch.setattr(service, "needed", lambda _tools, **_more: 500 * GB)
    monkeypatch.delenv(service.WORK_OF_ENGINE, raising=False)
    asked: list[tuple[object, ...]] = []

    def choose(needed: int, home: Path, fixed: list[FixedDrive], free: object) -> Path:
        asked.append((needed, home, [disk.letter for disk in fixed], free))
        return Path("E:\\") / "darwin-pi5-work"

    monkeypatch.setattr(service, "work_folder", choose)
    monkeypatch.setattr(service, "WINDOWS", True)
    return asked, Path("E:\\") / "darwin-pi5-work"


def test_the_engine_chooses_the_work_folder_on_windows_with_what_it_needs(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """``WINDOWS`` is read once, at the import of the module: a test that wants the way of
    Windows sets it, as a change of ``sys.platform`` would come too late."""
    asked, elsewhere = windows_engine(monkeypatch)
    home = service.Tools().work  # the home of whoever runs the test: never read here
    given = service.Tools.given()
    assert given.work == elsewhere and asked == [(500 * GB, home, ["D:\\"], service._free)]


def test_the_engine_never_chooses_the_work_folder_elsewhere(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    asked, _ = windows_engine(monkeypatch)
    monkeypatch.setattr(service, "WINDOWS", False)
    assert service.Tools.given().work == service.Tools().work and asked == []


def test_a_job_of_the_engine_takes_the_folder_the_engine_chose(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """The room of a disk changes under a job: the engine chooses the folder once, and its jobs
    take the one the engine names them."""
    asked, elsewhere = windows_engine(monkeypatch)
    chosen = tmp_path / "elsewhere"
    monkeypatch.setenv(service.WORK_OF_ENGINE, str(chosen))
    assert service.Tools.given().work == chosen and asked == []  # not chosen again
    monkeypatch.setattr(service, "WINDOWS", False)
    assert service.Tools.given().work == service.Tools().work  # never elsewhere
    assert elsewhere != chosen


# ---- the engine on Windows: the drives by the host ----


def test_the_disk_of_the_work_folder_is_not_one_to_erase(monkeypatch: pytest.MonkeyPatch) -> None:
    """The image would be read from the very disk that it is written on."""
    host = WindowsHost(base_windows_pc())
    for work, refused in (("E:\\darwin-pi5-work", "work"), ("C:\\Users\\me\\w", "")):
        tools = service.Tools(host=host)
        monkeypatch.setattr(tools, "work", work)
        seen = {drive.device: drive.why for drive in service.drives_now(tools, 0)}
        assert seen == {"PhysicalDrive0": "system", "PhysicalDrive1": refused}


def test_the_mark_of_utf_8_before_the_first_request_is_nothing() -> None:
    """.NET Framework begins the pipe with it on a Windows whose code page is UTF-8."""
    engine = service.Engine(lambda _line: None, service.Tools(), service.spawn_child)
    engine.read_requests(io.BytesIO(service.BOM + b'{"id":1}\n' + service.BOM + b"{}\n"))
    assert engine.queue.get_nowait() == ("request", '{"id":1}')
    assert engine.queue.get_nowait() == ("request", "\ufeff{}")  # the first line alone


def test_on_windows_the_job_does_not_wait_for_its_own_pipe(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """A close there waits for the read of the thread that watches the pipe, which ends with the
    engine: a job that had ended stayed, and the engine answered ``busy`` for ever."""
    for windows, closed in ((True, []), (False, ["wire"])):
        read, write = os.pipe()
        monkeypatch.setattr(service, "WINDOWS", windows)
        monkeypatch.setattr(service, "run_job", lambda *_a: 7)
        monkeypatch.setattr(service, "_watch", lambda *_a: None)
        real, seen = os.close, []
        monkeypatch.setattr(
            service.os, "close", lambda fd, r=read, s=seen: fd == r and s.append("wire")
        )
        os.write(write, b"{}\n")
        before = signal.getsignal(signal.SIGTERM)
        try:
            assert service.job(read, lambda _line: None, tools=service.Tools()) == 7
        finally:
            signal.signal(signal.SIGTERM, before)
            monkeypatch.setattr(service.os, "close", real)
            real(read)
            real(write)
        assert seen == closed


class Here:
    """A host of Windows for the engine, with its Win32 calls faked: the drive is a file of the
    test's, and every call is written down. ``refuse`` makes the opening fail as Windows does
    when another program holds the drive."""

    name = "fake-windows"

    def __init__(self, fakes: fake.Fakes) -> None:
        self.fakes, self.calls, self.refuse, self.ejected = fakes, [], "", True
        self.lacking: list[str] = []
        size = fakes.drive_file.stat().st_size
        self.drive = drives.Drive(
            "PhysicalDrive2",
            "SanDisk Ultra",
            size,
            "USB",
            "disk=2;bus=7;rev=1.0;rm=1",
            ("E:\\",),
            serial="WIN-001",
        )
        self.computer_ = Computer("Windows 11", "10.0.26100", True)

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        self.calls.append(("list", needed))
        drive = self.drive
        if drive.size < max(drives.SMALLEST, needed):
            return [
                dataclasses.replace(drive, refused="too small: 1.0 MB are needed", why="too-small")
            ]
        return [drive]

    def unmount(self, device: str, *, again: str = "") -> None:
        self.calls.append(("unmount", device))

    def eject(self, device: str) -> bool:
        self.calls.append(("eject", device))
        return self.ejected

    def path_of(self, device: str) -> str:
        self.calls.append(("path_of", device))
        return f"\\\\.\\{device}"

    @contextlib.contextmanager
    def open_for_writing(self, path: str) -> Iterator[BinaryIO]:
        self.calls.append(("open", path))
        if self.refuse:
            raise InstallError("in use", key=self.refuse)
        with open(self.fakes.drive_file, "r+b") as stream:
            yield stream

    def computer(self) -> Computer:
        return self.computer_

    def missing_tools(self) -> list[str]:
        return self.lacking

    def zone(self) -> str:
        return "America/Guadeloupe"

    def language(self) -> str:
        return "fr-GP"

    def fixed_drives(self) -> list[FixedDrive]:
        return []


def a_windows(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> tuple[fake.Fakes, Here]:
    """The Mac of the tests, read through a host of Windows: the engine and its jobs take the
    way of Windows, and ``diskutil`` and ``authopen`` answer nothing if ever asked. The job
    objects go to a fake ``kernel32`` (:class:`FakeKernel`).

    No symbolic link is made: ``Fakes.prepare`` joins the kit to the repository by two, which a
    Windows without the right refuses. They serve a child started from the kit alone, and the
    jobs here run in a thread of the test: the kit has its manifest, and that is all it needs."""
    monkeypatch.setattr(drives, "SMALLEST", MIB)  # the drives of the tests are files
    monkeypatch.setattr(service, "WINDOWS", True)
    a_kernel(monkeypatch)
    fakes = fake.Fakes(tmp_path)
    fakes.kit.mkdir(parents=True)
    (fakes.kit / "MANIFEST.json").write_text(json.dumps(fake.MANIFEST), encoding="utf-8")
    fakes.work.mkdir(parents=True)
    fakes.dev.mkdir(parents=True)
    size = fake.sample(fakes.root).stat().st_size + 7 * MIB
    with fakes.drive_file.open("wb") as handle:
        handle.write(b"\xaa" * size)
    here = Here(fakes)

    def never(*_args: object, **_more: object) -> None:
        raise AssertionError("diskutil or authopen was asked on Windows")

    tools = dataclasses.replace(
        fakes.tools(),
        host=here,
        diskutil=never,
        opener=never,
        unmount=never,  # type: ignore[arg-type]
    )
    fakes.tools = lambda: tools  # type: ignore[method-assign]
    return fakes, here


def target_of(here: Here) -> dict[str, object]:
    drive = here.drive
    return {
        "kind": "drive",
        "device": drive.device,
        "fingerprint": drive.fingerprint,
        "name": drive.name,
    }


def start_(fakes: fake.Fakes, here: Here, **more: object) -> dict[str, object]:
    return {
        "image": {"from": "apple"},
        "radio": False,
        "settings": fake.settings(),
        "target": target_of(here),
        **more,
    }


def test_look_on_windows_says_the_system_and_the_computer(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    here.computer_ = Computer("Windows 10", "10.0.19045", False, "not-admin")
    with Window(fakes.tools()) as window:
        result = window.ask(id=1, do="look")["result"]
    assert result["system"] == "windows"
    assert result["computer"] == {
        "name": "Windows 10",
        "version": "10.0.19045",
        "fit": False,
        "why": "not-admin",
    }
    assert result["mac"] is None  # only a Mac has that
    assert "macOS" not in result["missing"]  # a computer that is not a Mac lacks no macOS
    assert here.calls == []  # nothing was asked of the drive for a ``look``


@pytest.mark.skipif(sys.platform != "darwin", reason="a Mac alone says ``mac``")
def test_a_mac_says_mac_and_its_tools_as_before(monkeypatch: pytest.MonkeyPatch) -> None:
    """The two fields the contract adds, on a Mac: the rest of ``look`` is as the tests of the
    Mac always said (tests/test_installer_service.py). No link is made here either."""
    asked: list[str] = []

    def diskutil(*arguments: str) -> dict:
        asked.append(arguments[0])
        raise AssertionError("diskutil was asked for a ``look``")

    tools = dataclasses.replace(
        service.Tools(),
        manifest=lambda _kit: fake.MANIFEST,
        diskutil=diskutil,
        work=Path("no-work"),
    )
    look = service.Engine(lambda _line: None, tools, service.spawn_child)._look({}, "")
    assert look["system"] == "mac" and look["mac"] is not None
    assert look["computer"] == {
        "name": "macOS",
        "version": platform.mac_ver()[0],
        "fit": platform.machine() == "arm64",
        "why": "" if platform.machine() == "arm64" else "arch",
    }
    assert set(look["missing"]) <= {name for name, _place in common.TOOLS}  # never "macOS"
    assert asked == []
    # and a real Tools on a Mac has no host: the drive goes by diskutil, exactly as before
    assert service.Tools().host is None and service.Tools().drives_host() is None
    monkeypatch.setattr(sys, "platform", "win32")
    assert isinstance(service.Tools().drives_host(), WindowsHost)  # elsewhere: the system's


def test_missing_off_a_mac_comes_from_the_host_and_macos_is_never_lacked(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    here.lacking = ["curl"]
    with Window(fakes.tools()) as window:
        result = window.ask(id=1, do="look")["result"]
    assert result["missing"] == ["curl"] and "macOS" not in result["missing"]
    assert result["system"] == "windows" and result["mac"] is None


def test_a_whole_job_on_windows_writes_the_drive_by_the_host_and_asks_no_password(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    with Window(fakes.tools()) as window:
        answer = window.ask(id=1, do="start", **start_(fakes, here))
        finished = window.finished()
    assert answer["ok"] is True
    assert [stage["key"] for stage in answer["result"]["stages"]] == [
        "download",
        "check",
        "open",
        "kernel",
        "volumes",
        "disk",
        "write",
        "read-back",
    ]
    assert finished == {
        "event": "finished",
        "ok": True,
        "target": start_(fakes, here)["target"],
        "seconds": finished["seconds"],
    }
    assert window.events("asks-password") == []  # the application runs as administrator
    assert "Authorization" not in "\n".join(window.raw)
    the_drive_holds(fakes.drive_file, fake.sample(fakes.root))
    names = [call[0] for call in here.calls]
    assert names == ["list", "list", "unmount", "path_of", "open", "list", "eject"]
    assert here.calls[2] == ("unmount", "PhysicalDrive2")
    assert here.calls[3] == ("path_of", "PhysicalDrive2")
    assert here.calls[4] == ("open", "\\\\.\\PhysicalDrive2")
    # the image is removed after a good write; what was downloaded stays
    assert not (fakes.window / service.IMAGE).exists()
    assert not (fakes.window / service.MARK).exists()
    assert (fakes.work / fake.NAME).is_file()
    assert "opener" not in [what for what, _who in fakes.calls]  # no authopen


# ---- the job in a job object ----


class FakeKernel:
    """``kernel32`` as the engine sees it for the job objects: every call is a line of a story,
    and each job has a number of its own. Nothing is asked of the system."""

    def __init__(self) -> None:
        self.story: list[tuple[str, int]] = []
        self.next = 100

    def create_job(self) -> int | None:
        self.next += 1
        self.story.append(("create", self.next))
        return self.next

    def set_kill_on_close(self, job: int | None) -> bool:
        assert job is not None
        self.story.append(("kill-on-close", job))
        return True

    def assign(self, job: int | None, process: object) -> bool:
        assert job is not None
        self.story.append(("assign", job))
        return True

    def terminate(self, job: int | None) -> bool:
        assert job is not None
        self.story.append(("terminate", job))
        return True

    def close(self, job: int) -> bool:
        self.story.append(("close", job))
        return True


def a_kernel(monkeypatch: pytest.MonkeyPatch) -> FakeKernel:
    kernel = FakeKernel()
    monkeypatch.setattr(service, "KERNEL", kernel)
    return kernel


# ---- the refusals keep their keys by the host ----


def a_start(fakes: fake.Fakes, here: Here) -> service.Start:
    """The ``start`` of the test, parsed as the engine does (its settings checked)."""
    return service.parse_start(start_(fakes, here), fakes.tools())


def test_drives_on_windows_come_from_the_host(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    with Window(fakes.tools()) as window:
        listed = window.ask(id=1, do="drives", needed=fakes.drive_file.stat().st_size + 1)
        asked = window.ask(id=2, do="drives", needed="58g")
    (drive,) = listed["result"]["drives"]
    assert drive == {
        "device": "PhysicalDrive2",
        "name": "SanDisk Ultra",
        "size": fakes.drive_file.stat().st_size,
        "bus": "USB",
        "volumes": ["E:\\"],
        "fingerprint": here.drive.fingerprint,
        "refused": {"key": "too-small", "text": "too small: 1.0 MB are needed"},
    }
    assert asked["ok"] is False and asked["error"]["key"] == "bad-request"


@pytest.mark.parametrize(
    ("change", "key", "code", "words"),
    [
        ("gone", "not-a-drive", common.EXIT_USAGE, "no drive is called PhysicalDrive2"),
        ("stale", "another-drive", common.EXIT_REFUSED, "is now another drive (SanDisk Ultra)"),
        ("inside", "drive-refused", common.EXIT_REFUSED, "cannot be written"),
        ("renamed", "another-name", common.EXIT_REFUSED, "another name"),
    ],
)
def test_start_is_refused_on_windows_as_on_a_mac_with_the_same_keys(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, change: str, key: str, code: int, words: str
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    request = start_(fakes, here)
    target = dict(request["target"])  # type: ignore[arg-type]
    if change == "gone":
        here.drive = dataclasses.replace(here.drive, device="PhysicalDrive3")
    elif change == "stale":
        target["fingerprint"] = "0" * 16
    elif change == "inside":
        here.drive = dataclasses.replace(
            here.drive, refused="holds the Windows folder", why="system"
        )
    else:
        target["name"] = "SanDisk"
    with Window(fakes.tools()) as window:
        answer = window.ask(id=1, do="start", **{**request, "target": target})
    assert answer["ok"] is False
    assert (answer["error"]["key"], answer["error"]["code"]) == (key, code)
    assert words in answer["error"]["text"] and fake.MARKED not in json.dumps(answer)
    assert not fakes.window.exists()  # nothing was made


def test_a_drive_in_use_on_windows_keeps_the_key_in_use(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    here.refuse = "in-use"
    with Window(fakes.tools()) as window:
        assert window.ask(id=1, do="start", **start_(fakes, here))["ok"] is True
        finished = window.finished()
        assert (fakes.window / service.IMAGE).is_file()  # kept for a second writing
    assert finished["ok"] is False and finished["stage"] == "write"
    assert finished["error"]["key"] == "in-use"
    # another engine could not use it, the password being in no file: it goes with this one
    assert not (fakes.window / service.IMAGE).exists()


def test_a_drive_refused_by_windows_keeps_the_key_not_allowed(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    here.refuse = "not-allowed"
    with Window(fakes.tools()) as window:
        assert window.ask(id=1, do="start", **start_(fakes, here))["ok"] is True
        finished = window.finished()
    assert finished["error"]["key"] == "not-allowed" and finished["stage"] == "write"


def test_another_drive_taking_the_number_before_the_opening_writes_nothing(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    before = fakes.drive_file.read_bytes()

    @contextlib.contextmanager
    def opening(_path: str) -> Iterator[BinaryIO]:
        here.drive = dataclasses.replace(here.drive, serial="ANOTHER")  # another stick
        with open(fakes.drive_file, "r+b") as stream:
            yield stream

    monkeypatch.setattr(here, "open_for_writing", opening)
    with Window(fakes.tools()) as window:
        assert window.ask(id=1, do="start", **start_(fakes, here))["ok"] is True
        finished = window.finished()
    assert (finished["error"]["key"], finished["stage"]) == ("another-drive", "write")
    assert fakes.drive_file.read_bytes() == before


def test_a_drive_that_cannot_be_ejected_is_written_and_it_is_said(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fakes, here = a_windows(tmp_path, monkeypatch)
    here.ejected = False
    with Window(fakes.tools()) as window:
        assert window.ask(id=1, do="start", **start_(fakes, here))["ok"] is True
        finished = window.finished()
        logs = [line["text"] for line in window.events("log")]
    assert finished["ok"] is True
    assert ("eject", "PhysicalDrive2") in here.calls
    assert [
        text
        for text in logs
        if "PhysicalDrive2 is written and read back, and is still connected" in text
    ] and any("light is still" in text for text in logs)
    assert not (fakes.window / service.IMAGE).exists()
    the_drive_holds(fakes.drive_file, fake.sample(fakes.root))


def test_attached_and_detach_run_no_command_off_a_mac(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    def never(*_args: object, **_more: object) -> None:
        raise AssertionError("hdiutil was asked off a Mac")

    monkeypatch.setattr(service, "run", never)
    monkeypatch.setattr(service.sys, "platform", "win32")
    assert service.attached(tmp_path, [tmp_path / "x.img"]) == []
    service.detach("disk7")  # nothing to take: nothing is run
    monkeypatch.setattr(service.sys, "platform", "linux")
    assert service.attached(tmp_path) == []
    service.detach("disk7")


# ---- the stop on Windows: the line ``stop``, then the end of the job ----


class Pipe:
    """A pipe of the test, as ``Popen`` shows it: what is written on it is kept; a read waits
    for a line as the end of a real pipe does, and ends only when the pipe is closed."""

    def __init__(self) -> None:
        self._buffer = io.BytesIO()
        self._ended = threading.Event()
        self._new = threading.Event()
        self.closed_on = 0

    def write(self, data: bytes) -> int:
        place = self._buffer.tell()
        self._buffer.seek(0, io.SEEK_END)
        self._buffer.write(data)
        self._buffer.seek(place)
        self._new.set()
        return len(data)

    def flush(self) -> None:
        return None

    def readline(self, limit: int = -1) -> bytes:
        """The next line; ``b""`` only at the end of the pipe. Waits for either."""
        while True:
            line = self._buffer.readline(limit)
            if line:
                return line
            if self._ended.is_set():
                return b""
            waiter = min(self._new, self._ended, key=lambda event: not event.is_set())
            waiter.wait(5)

    def getvalue(self) -> bytes:
        return self._buffer.getvalue()

    def __enter__(self) -> Pipe:
        return self

    def __exit__(self, *_error: object) -> None:
        self.close()

    def close(self) -> None:
        self.closed_on += 1
        self._ended.set()


class Process:
    """A child of Windows as ``Popen`` shows it, without a process: three pipes, a code, and
    whether it lives. ``wait`` ends it when it still lives."""

    def __init__(self) -> None:
        self.stdin, self.stdout, self.stderr = Pipe(), Pipe(), Pipe()
        self.pid = 4242
        self.returncode: int | None = None
        self.killed = 0

    def poll(self) -> int | None:
        return self.returncode

    def _end(self, code: int) -> int | None:
        self.returncode = code
        for pipe in (self.stdout, self.stderr):  # the child is gone: its pipes end
            pipe.close()
        return code

    def wait(self, timeout: float | None = None) -> int | None:
        return self.returncode if self.returncode is not None else self._end(0)

    def kill(self) -> None:
        self.killed += 1
        self._end(-1)


def a_win_child(monkeypatch: pytest.MonkeyPatch) -> tuple[service.WinChild, FakeKernel]:
    kernel = FakeKernel()
    monkeypatch.setattr(service, "KERNEL", kernel)
    job = service.JobObject(kernel)
    job.limit()
    return service.WinChild(Process(), job), kernel


def test_terminate_writes_the_line_stop_and_kill_ends_the_job(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    child, kernel = a_win_child(monkeypatch)
    child.terminate()
    assert child.process.stdin.getvalue() == b"stop\n"  # type: ignore[attr-defined]
    assert kernel.story == [("create", 101), ("kill-on-close", 101)]  # nothing ended yet
    child.kill()
    child.kill()  # the engine asks again at each turn of its loop until the child is gone
    assert kernel.story[2:] == [("terminate", 101), ("terminate", 101)]
    assert child.alive()  # the fake does not end the child: the real call does
    child.close()
    assert kernel.story[4:] == [("close", 101)]
    child.close()  # gone: nothing more is asked


def test_terminate_after_the_end_of_the_pipes_is_no_error(monkeypatch: pytest.MonkeyPatch) -> None:
    child, kernel = a_win_child(monkeypatch)
    child.process.stdin.close()  # type: ignore[attr-defined]
    child.terminate()  # the child is gone already: nothing to say, and no error
    assert kernel.story == [("create", 101), ("kill-on-close", 101)]  # and nothing ended


def test_stop_writes_the_line_stop_then_ends_the_job_when_the_grace_is_over(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A job that hears the line ``stop`` and ignores it: the engine ends its job ``GRACE``
    seconds later, as it kills the group of a job on a Mac."""
    fakes, _here = a_windows(tmp_path, monkeypatch)
    kernel = service.KERNEL
    assert isinstance(kernel, FakeKernel)
    monkeypatch.setattr(service, "GRACE", 0.5)
    child = Process()
    clock: list[tuple[float, str]] = []

    def terminate(job: int | None) -> bool:
        clock.append((time.monotonic(), "terminate"))
        child._end(1)  # ``TerminateJobObject`` ends the child with its job
        return True

    monkeypatch.setattr(kernel, "terminate", terminate)

    def spawn(line: str, events: queue.Queue, tools: service.Tools) -> service.Handle:
        clock.append((time.monotonic(), "spawn"))
        job = service.JobObject(kernel)
        job.limit()
        job.take(child)  # the child is in its job, as _spawn_windows does it
        handle = service.WinChild(child, job)
        child.stdin.write((line + "\n").encode("utf-8"))  # the request, as the engine does
        for kind, pipe in (("event", child.stdout), ("log", child.stderr)):
            threading.Thread(target=service._pump, args=(pipe, kind, events, handle)).start()
        # should the engine never end the job, the child is ended in its place after a while:
        # the test has failed by then, and the run goes on instead of waiting four minutes
        threading.Timer(10, child._end, args=(99,)).start()
        return handle

    with Window(fakes.tools(), spawn=spawn) as window:
        assert window.ask(id=1, do="start", **start_(fakes, _here))["ok"] is True
        time.sleep(0.2)
        window.send('{"id":2,"do":"stop"}')
        clock.append((time.monotonic(), "stop sent"))
        answered = window.wait(lambda line: line.get("id") == 2)
    assert answered == {"id": 2, "ok": True, "result": {}}
    asked = [call[0] for call in kernel.story]
    # the job was made, set to end with its handle, and the child put in it
    assert asked[:3] == ["create", "kill-on-close", "assign"]
    # the job is asked to end only after the grace, and may be asked again at each turn of the
    # engine until the child is seen gone (as a group is signalled again on a Mac)
    names = [name for _at, name in clock]
    assert names[0] == "spawn" and names[1] == "stop sent" and names[2] == "terminate"
    first, sent = clock[2][0], clock[1][0]
    assert first - sent >= 0.5 - 0.1  # the grace, give or take the turn of the loop
    assert asked[-1] == "close" and asked[3:-1] == ["terminate"] * (len(asked) - 4)
    # the request, then one line ``stop`` on the child's standard input, and nothing else
    request, stop = [line for line in child.stdin.getvalue().split(b"\n") if line]
    assert json.loads(request)["do"] == "start" and stop == b"stop"
    assert child.returncode == 1  # the job ended it: the line alone did not


def test_the_child_of_windows_is_started_with_the_flags_and_put_in_its_job(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    kernel = a_kernel(monkeypatch)
    made: list[tuple[list[str], dict]] = []
    process = Process()

    def popen(arguments: list[str], **more: object) -> Process:
        made.append((arguments, more))
        return process

    monkeypatch.setattr(service.subprocess, "Popen", popen)
    tools = service.Tools(kit=tmp_path, work=tmp_path / "work")
    handle = service._spawn_windows('{"id":1,"do":"start"}', queue.Queue(), tools)
    ((arguments, more),) = made
    assert arguments[:4] == [sys.executable, "-I", "-B", "-c"] and arguments[-2:] == [
        str(tmp_path),
        "job",
    ]
    assert (
        more["creationflags"]
        == service.Kernel.CREATE_NO_WINDOW | service.Kernel.CREATE_NEW_PROCESS_GROUP
    )
    assert "start_new_session" not in more  # never touched on Windows
    assert more["env"] == {**os.environ, service.WORK_OF_ENGINE: str(tools.work)}
    assert process.stdin.getvalue() == b'{"id":1,"do":"start"}\n'  # the request on its stdin
    assert kernel.story == [
        ("create", 101),
        ("kill-on-close", 101),
        ("assign", 101),  # the child is in its job
    ]
    assert isinstance(handle, service.WinChild)
    handle.terminate()
    assert process.stdin.getvalue().endswith(b"stop\n")


def test_a_child_that_cannot_be_put_in_its_job_is_killed_and_the_job_let_go(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    kernel = a_kernel(monkeypatch)
    process = Process()

    def popen(_arguments: list[str], **_more: object) -> Process:
        return process

    monkeypatch.setattr(service.subprocess, "Popen", popen)
    monkeypatch.setattr(
        kernel, "assign", lambda job, who: kernel.story.append(("assign", job)) or False
    )
    tools = service.Tools(kit=tmp_path, work=tmp_path / "work")
    with pytest.raises(OSError, match="AssignProcessToJobObject"):
        service._spawn_windows("{}", queue.Queue(), tools)
    assert process.killed == 1 and process.returncode == -1  # it must not outlive the engine
    assert kernel.story == [
        ("create", 101),
        ("kill-on-close", 101),
        ("assign", 101),
        ("close", 101),
    ]


# ---- the stop inside the job on Windows ----


def work_until_stopped(engine: Callable[[int, int], None]) -> list[str]:
    """The work of a job on the way of Windows, for real: the handler of SIGTERM that ``job``
    sets, the watcher of the engine's pipe, and a long work in the main thread. ``engine`` is
    what the engine does with the pipe while the work goes on: the work stops with ``Stopped``,
    and its ``finally`` runs, or the work ends by itself after twenty seconds. Nothing is faked:
    the signal is simulated in the main thread as on Windows, which works on every system. A
    ``KeyboardInterrupt`` is caught and written down: let loose, it would end the whole run of
    the tests, and the other tests would silently not run."""
    monkeypatch = pytest.MonkeyPatch()
    monkeypatch.setattr(service, "WINDOWS", True)
    try:
        service._stopping = False
        signal.signal(signal.SIGTERM, service._stop)  # what ``job`` does on every system
        reader, writer = os.pipe()
        done = threading.Event()
        threading.Thread(target=service._watch, args=(reader, done), daemon=True).start()
        steps: list[str] = []
        try:
            for _ in range(2000):
                steps.append("work")
                if len(steps) == 3:
                    engine(reader, writer)
                time.sleep(0.01)
            steps.append("never stopped")
        except service.Stopped:
            steps.append("stopped")
        except KeyboardInterrupt:
            steps.append("KeyboardInterrupt: a bare interrupt, as on 3.9, not the stop asked")
        finally:
            steps.append("finally ran")
            done.set()
            for descriptor in (reader, writer):
                with contextlib.suppress(OSError):
                    os.close(descriptor)
        return steps
    finally:
        monkeypatch.undo()


def test_the_line_stop_on_the_wire_stops_the_work_and_its_finally_runs() -> None:
    steps = work_until_stopped(lambda _reader, writer: os.write(writer, b"stop\n"))
    assert steps[0] == "work" and steps[-2:] == ["stopped", "finally ran"]
    assert 4 <= len(steps) < 400  # at once, and long before the end of the twenty seconds
    assert service._stopping is True


def test_the_end_of_the_wire_stops_the_work_as_the_engine_s_death() -> None:
    """The engine died: its pipe closes, and the job stops by itself, with its cleaning run."""
    steps = work_until_stopped(lambda _reader, writer: os.close(writer))
    assert steps[-2:] == ["stopped", "finally ran"] and len(steps) < 400


def test_the_interrupt_is_asked_with_the_signal_number_from_python_310(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    seen: list[tuple[object, ...]] = []
    monkeypatch.setattr(_thread, "interrupt_main", lambda *a: seen.append(a))
    for version, asked in (((3, 13, 0), (signal.SIGTERM,)), ((3, 10, 0), (signal.SIGTERM,))):
        monkeypatch.setattr(service.sys, "version_info", version, raising=False)
        service._interrupt_main(signal.SIGTERM)
        assert seen[-1] == asked
    monkeypatch.setattr(service.sys, "version_info", (3, 9, 6), raising=False)
    service._interrupt_main(signal.SIGTERM)
    assert seen[-1] == ()  # Python 3.9: no number, a KeyboardInterrupt that run_job takes too


def test_nothing_is_asked_once_the_job_is_over(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(service, "WINDOWS", True)
    asked: list[int] = []
    monkeypatch.setattr(service, "_interrupt_main", lambda number: asked.append(number))
    reader, writer = os.pipe()
    done = threading.Event()
    done.set()  # the job ended by itself: the watcher must not interrupt after it
    watcher = threading.Thread(target=service._watch, args=(reader, done), daemon=True)
    watcher.start()
    os.write(writer, b"stop\n")
    watcher.join(5)
    assert asked == []
    for descriptor in (reader, writer):
        os.close(descriptor)


# ---- the streams ----

LINE = '{"id": 1, "ok": true, "text": "déjà vu ••••"}'
OPENED = 'os.fdopen(fd, "w", encoding="utf-8", buffering=1, newline="\\n")'
IN_A_CHILD = textwrap.dedent(
    """
    import sys
    sys.path.insert(0, sys.argv[1])
    from tools.installer import service
    {body}
    write({line!r})
    """
)


def test_the_stream_of_the_protocol_ends_its_lines_with_a_lf_alone_in_utf8() -> None:
    """The stream as ``kept_stdout`` and ``job_streams`` open theirs (``newline="\\n"``): each
    line ends with ``\\n`` alone, on Windows too, and is UTF-8. The bytes are read at the other
    end of a pipe, where the end of line is seen as it is."""
    reader, writer = os.pipe()
    try:
        with eval(OPENED, {"os": os, "fd": writer}) as stream:  # noqa: S307 -- our own text
            service._writer(stream)(LINE)
        made = os.read(reader, 4096)
    finally:
        for descriptor in (reader, writer):
            with contextlib.suppress(OSError):
                os.close(descriptor)
    assert made == LINE.encode("utf-8") + b"\n" and b"\r" not in made


@pytest.mark.parametrize(
    ("opener", "body"),
    [
        ("kept_stdout", "write = service.kept_stdout()"),
        ("job_streams", "_wire, write = service.job_streams()"),
    ],
)
def test_the_engine_and_its_job_write_their_lines_with_a_lf_alone_in_utf8(
    opener: str, body: str
) -> None:
    """The real opener, in a child: it takes the standard streams of the process, which a test
    must not move. A line written through it comes out on the child's standard output with ``\\n``
    alone at its end (no ``\\r`` on Windows), in UTF-8; and nothing stray is on the other stream.
    The child is what the shell of the window starts; it runs on a Mac, on Linux and on Windows."""
    root = Path(service.__file__).resolve().parents[2]
    done = subprocess.run(
        [sys.executable, "-c", IN_A_CHILD.format(body=body, line=LINE), str(root)],
        capture_output=True,
        timeout=60,
        check=True,
    )
    assert done.stdout == LINE.encode("utf-8") + b"\n" and b"\r" not in done.stdout
    assert done.stderr == b""  # from then on the child's standard output is standard error


@pytest.mark.skipif(sys.platform != "win32", reason="Windows alone translates the end of line")
def test_a_text_stream_left_to_itself_ends_its_lines_with_crlf_on_windows() -> None:
    """Why ``newline`` is said: the same stream, opened as a text stream is by default, ends
    each line with ``\\r\\n`` on Windows."""
    reader, writer = os.pipe()
    try:
        with os.fdopen(writer, "w", encoding="utf-8", newline=None) as stream:
            service._writer(stream)(LINE)
        made = os.read(reader, 4096)
    finally:
        for descriptor in (reader, writer):
            with contextlib.suppress(OSError):
                os.close(descriptor)
    assert made.endswith(b"\r\n")


# ---- the real job object of Windows ----

A_CHILD = textwrap.dedent(
    """
    import subprocess, sys, time
    # A child of the engine. It waits for a word on its standard input, then starts a grandchild
    # (as the job starts ``curl``), says the number of each on a line, and works until it is ended.
    sys.stdin.readline()
    grand = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
    print(grand.pid, flush=True)
    time.sleep(600)
    """
)


def alive(pid: int) -> bool:
    """Whether a process of this number lives, by what Windows says of it."""
    import ctypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
    kernel32.OpenProcess.restype = ctypes.c_void_p
    kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    kernel32.GetExitCodeProcess.restype = ctypes.c_int
    kernel32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
    kernel32.CloseHandle.restype = ctypes.c_int
    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = kernel32.OpenProcess(0x1000, 0, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return False  # gone, or not ours to ask of: the test asks of its own children only
    try:
        code = ctypes.c_uint32()
        kernel32.GetExitCodeProcess(ctypes.c_void_p(handle), ctypes.byref(code))
        return code.value == 259  # STILL_ACTIVE
    finally:
        kernel32.CloseHandle(ctypes.c_void_p(handle))


def gone(pid: int, timeout: float = 15.0) -> bool:
    end = time.monotonic() + timeout
    while alive(pid):
        if time.monotonic() > end:
            return False
        time.sleep(0.05)
    return True


@pytest.mark.skipif(sys.platform != "win32", reason="the job object is Windows's alone")
def test_the_real_job_object_ends_the_child_and_its_grandchild() -> None:
    """With the job object of the system, made as the engine makes it: a child in the job starts
    a grandchild, ``kill()``, and the two are gone. The child is put in its job before it starts
    the grandchild: a child process is associated with the job of its parent by default
    (``AssignProcessToJobObject``, in the documentation of Windows)."""
    child = subprocess.Popen(
        [sys.executable, "-c", A_CHILD],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        creationflags=service.Kernel.CREATE_NO_WINDOW,
    )
    grand, taken = 0, False
    job = service.JobObject(service.Kernel())
    try:
        job.limit()
        job.take(child)
        taken = True
        assert child.stdin is not None and child.stdout is not None
        child.stdin.write(b"go\n")  # now the grandchild is started, inside the job
        child.stdin.flush()
        (said,) = child.stdout.readline().split()
        grand = int(said)
        time.sleep(0.5)  # the grandchild is let to be running
        assert child.poll() is None and alive(grand)
        service.WinChild(child, job).kill()  # ``TerminateJobObject``: the whole tree
        assert gone(child.pid), "the child lives on"
        assert gone(grand), "the grandchild lives on"
    finally:
        if child.poll() is None:  # the test failed before the kill: nothing is left behind
            if taken:
                job.terminate()
            if grand:
                with contextlib.suppress(OSError):
                    os.kill(grand, signal.SIGTERM)  # Windows: ends the process of that number
            child.kill()
        child.wait(15)
        job.close()


def test_a_windows_that_makes_no_job_refuses_the_start_and_no_child_is_started(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """Windows at its limit of handles would give no job: the ``start`` is refused before any
    child exists, with a sentence and not an assertion, and the job's handle is not leaked."""
    kernel = a_kernel(monkeypatch)
    monkeypatch.setattr(kernel, "create_job", lambda: None)
    started: list[list[str]] = []

    def popen(arguments: list[str], **_more: object) -> Process:
        started.append(arguments)
        return Process()

    monkeypatch.setattr(service.subprocess, "Popen", popen)
    with pytest.raises(OSError, match="CreateJobObject failed"):
        service._spawn_windows("{}", queue.Queue(), service.Tools(kit=tmp_path))
    assert started == [] and kernel.story == []
