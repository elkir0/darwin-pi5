"""The Mac of the tests of the installer's window: a kit of nothing, a drive that is a file, a
maker of images that copies one made for the test.

The children of those tests load this module too (``Tools.given`` calls :func:`tools`), and read
what they are to do in the environment. Nothing here runs ``diskutil``, ``authopen``, ``hdiutil``
or ``curl``: every drive is a file of the test's.
"""

from __future__ import annotations

import contextlib
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from collections.abc import Callable, Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import BinaryIO

from tools.installer import compose, drives, image, media, service
from tools.installer.common import InstallError, say

MIB = 1 << 20
REPOSITORY = Path(__file__).resolve().parents[1]
ROOT = "DPI5_TEST_ROOT"
FAIL_AT = "DPI5_TEST_FAIL_AT"
SLOW = "DPI5_TEST_SLOW"
STUCK = "DPI5_TEST_STUCK"
FORGET = "DPI5_TEST_FORGET"
CHANGE = "DPI5_TEST_CHANGE"
STRAY = "DPI5_TEST_STRAY"  # the maker prints where it should not
SAMPLE = "DPI5_TEST_SAMPLE"
MARKED = "Zq7!vortex-Plum-42"  # a password that nothing else says
SETTINGS = {
    "name": "marie",
    "full_name": "Marie C",
    "password": MARKED,
    "hostname": "pi",
    "language": "fr-FR",
    "keyboard": "french",
    "timezone": "Etc/UTC",
}
MANIFEST = {
    "version": "1.2.3",
    "macos": {"version": "27.2.1", "build": "26B131"},
    "source": {"commit": "abc0123"},
    "files": [],
}
STEPS = ("kit", "restore", "kernel", "isc", "volumes", "payloads", "disk")
NAME = media.IPSW_NAME

_lock = threading.Lock()
_sample: Path | None = None


def sample(root: Path) -> Path:
    """A disk image as the installer makes small ones: BOOT with two files, two containers of
    random bytes (the composer does not look into them)."""
    global _sample
    with _lock:
        if os.environ.get(SAMPLE):
            return Path(os.environ[SAMPLE])
        if _sample is None:
            folder = Path(tempfile.mkdtemp(prefix="dpi5-sample-", dir=root))
            noise = random.Random(7)
            isc, container = folder / "isc", folder / "container"
            isc.write_bytes(noise.randbytes(MIB))
            with container.open("wb") as handle:
                handle.write(noise.randbytes(MIB))
                handle.seek(5 * MIB)
                handle.write(noise.randbytes(4096))
                handle.truncate(8 * MIB)
            _sample = folder / "sample.img"
            compose.compose(
                _sample,
                boot={"config.txt": b"hello", "README.txt": b"the kit's"},
                isc=isc,
                container=container,
                boot_size=40 * MIB,
            )
        return _sample


def settings(**more: object) -> dict[str, object]:
    return {**SETTINGS, **more}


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
    """The Mac of the tests: its system is on disk3, whose APFS container is on disk0; disk4 is a
    file."""

    def __init__(self, size: int) -> None:
        system = info(Internal=True, MediaName="APPLE SSD", BusProtocol="Apple Fabric")
        self.disks = {"disk0": system, "disk4": info(TotalSize=size)}

    def __call__(self, *arguments: str) -> dict:
        if arguments[0] == "list":
            return {
                "AllDisksAndPartitions": [
                    {"DeviceIdentifier": name, "Partitions": [{"VolumeName": "Old"}]}
                    for name in self.disks
                ]
            }
        if arguments[-1] == "/":
            stores = [{"APFSPhysicalStore": "disk0s2"}]
            return {"ParentWholeDisk": "disk3", "APFSPhysicalStores": stores}
        return self.disks[arguments[-1]]


class Forgetting:
    """A drive that forgets one byte of what it was given."""

    def __init__(self, target: BinaryIO) -> None:
        self.target, self.forget_at, self.told = target, 43 * MIB, False

    def seek(self, *where: int) -> int:
        return self.target.seek(*where)

    def tell(self) -> int:
        return self.target.tell()

    def write(self, data) -> int:  # type: ignore[no-untyped-def]
        return self.target.write(data)

    def read(self, size: int = -1) -> bytes:
        place = self.tell()
        data = self.target.read(size)
        if not self.told and place <= self.forget_at < place + len(data):
            at = self.forget_at - place
            data = data[:at] + bytes([data[at] ^ 1]) + data[at + 1 :]
            self.told = True
        return data

    def flush(self) -> None:
        self.target.flush()

    def fileno(self) -> int:
        return self.target.fileno()


REFUSAL_HINT = "writing a drive needs the password of an administrator of this Mac"


class Local(drives.Direct):
    """The opener of the tests: the drive is a file of the test's, whatever path is asked for, and
    macOS "asks" for the password as authopen makes it."""

    def __init__(
        self,
        folder: Path,
        on_ask: Callable[[], None],
        *,
        forget: bool = False,
        refuse: str = "",
    ) -> None:
        super().__init__(str(folder))
        self.on_ask, self.forget, self.refuse = on_ask, forget, refuse

    @contextlib.contextmanager
    def __call__(self, path: str) -> Iterator[BinaryIO]:  # type: ignore[override]
        self.on_ask()
        if self.refuse:  # macOS, or the user, said no
            raise InstallError(self.refuse, hint=REFUSAL_HINT, code=5, key="not-allowed")
        with drives.Direct.__call__(self, str(Path(self.folder) / Path(path).name)) as target:
            yield Forgetting(target) if self.forget else target


def _linger(fakes: Fakes) -> None:
    """Works for a while, saying so; a stuck one goes on even when told to stop."""
    end = time.monotonic() + (fakes.slow or 10**6)
    while True:
        try:
            if time.monotonic() >= end:
                return
            time.sleep(0.05)
            say("   fake: working")
        except service.Stopped:
            if not fakes.stuck:
                raise


def maker(fakes: Fakes) -> Callable[[image.Request], Path]:
    """The maker of images of the tests: it tells the steps as the real one does, says a word at
    each, and copies the sample (or ruins it, when the test wants the copy to fail)."""

    def make(request: image.Request) -> Path:
        tell = request.on_step or (lambda _step: None)
        for step in STEPS:
            tell(step)
            if fakes.fail_at == step:
                raise InstallError(f"the maker of the test stopped at {step}")
            say(f"   fake: {step}")
            if fakes.stray and step == "kit":  # what must never reach the protocol
                print("stray words on the standard output")
                sys.stderr.write("stray words on the standard error\n")
                subprocess.run([sys.executable, "-c", "print('stray words from a child')"])
            if fakes.fail_at == "internal" and step == "kernel":
                raise RuntimeError(f"the password of the account is {request.choices().password}")
            if fakes.stuck or (fakes.slow and step == "kernel"):
                _linger(fakes)
        if fakes.change:  # another drive took the number while the image was being made
            fakes.disk.disks["disk4"] = {
                **fakes.disk.disks["disk4"],
                "DeviceTreePath": "IODeviceTree:/usb@9",
            }
        shutil.copyfile(sample(fakes.root), request.out)
        if fakes.fail_at == "write":  # an image that ends before its last partition
            with request.out.open("r+b") as handle:
                handle.truncate(20 * MIB)
        fakes.calls.append(("make", str(request.out)))
        return request.out

    return make


@dataclass
class Fakes:
    """What the Mac of the test has, and what the tests want to happen."""

    root: Path
    fail_at: str = ""  # the step whose fake raises
    slow: float = 0.0  # seconds the maker works in its kernel step
    stuck: bool = False  # the maker ignores a stop
    forget: bool = False  # the drive forgets a byte
    change: bool = False  # the drive changes under the engine
    stray: bool = False  # the maker prints to the standard streams, and a child of its own too
    free: int = 10**12
    attached: list[str] = field(default_factory=list)
    calls: list[tuple[str, str]] = field(default_factory=list)

    @classmethod
    def of_environment(cls) -> Fakes:
        def flag(name: str) -> bool:
            return os.environ.get(name, "") not in ("", "0", "no")

        return cls(
            Path(os.environ[ROOT]),
            fail_at=os.environ.get(FAIL_AT, ""),
            slow=float(os.environ.get(SLOW, "") or 0),
            stuck=flag(STUCK),
            forget=flag(FORGET),
            change=flag(CHANGE),
            stray=flag(STRAY),
        )

    @property
    def work(self) -> Path:
        return self.root / "work"

    @property
    def dev(self) -> Path:
        return self.root / "dev"

    @property
    def kit(self) -> Path:
        return self.root / "kit"

    @property
    def window(self) -> Path:
        return self.work / service.FOLDER

    @property
    def drive_file(self) -> Path:
        return self.dev / "rdisk4"

    def prepare(self, *, ipsw: bool = False, opened: bool = False) -> Fakes:
        """The Mac of the test: its kit (the repository's tools, by two links), its drive that is
        a file of the image's size and 7 MiB, its work folder."""
        self.kit.mkdir(parents=True)
        for name in ("tools", "tests"):
            (self.kit / name).symlink_to(REPOSITORY / name)
        (self.kit / "MANIFEST.json").write_text(json.dumps(MANIFEST), encoding="utf-8")
        self.work.mkdir(parents=True)
        self.dev.mkdir(parents=True)
        with self.drive_file.open("wb") as handle:
            handle.write(b"\xaa" * (sample(self.root).stat().st_size + 7 * MIB))
        self.disk = FakeDiskutil(self.drive_file.stat().st_size)
        if ipsw:
            (self.work / NAME).write_bytes(b"restore image of the test")
        if opened:
            (self.work / "opened").mkdir()
            (self.work / "opened" / "os.dmg").write_bytes(b"opened")
        return self

    def environment(self) -> dict[str, str]:
        """What a child of the test reads to be the same Mac, with the same fakes."""
        given = {
            ROOT: str(self.root),
            SAMPLE: str(sample(self.root)),
            service.GIVEN: "tests.installer_window:tools",
            FAIL_AT: self.fail_at,
            SLOW: str(self.slow),
            STUCK: str(int(self.stuck)),
            FORGET: str(int(self.forget)),
            CHANGE: str(int(self.change)),
            STRAY: str(int(self.stray)),
        }
        return {**os.environ, **given}

    def target(self) -> dict[str, object]:
        """The drive as the window shows it (``drives.SMALLEST`` must be small already)."""
        drive = drives.list_drives(self.disk)[1]
        return {
            "kind": "drive",
            "device": drive.device,
            "fingerprint": drive.fingerprint,
            "name": drive.name,
        }

    def tools(self) -> service.Tools:
        fakes = self

        def note(what: str, who: object = "") -> None:
            fakes.calls.append((what, str(who)))

        def download(folder: Path, checking: Callable[[Path], None] | None = None) -> Path:
            note("download", folder)
            say("   fake: downloading the restore image")
            if fakes.fail_at == "download":
                raise InstallError("the download stopped", hint="run the same command to go on")
            (folder / NAME).write_bytes(b"restore image of the test")
            if checking is not None:
                checking(folder / NAME)
            return folder / NAME

        def check(path: Path) -> None:
            note("check", path)
            say(f"   fake: checking {path.name}")
            if fakes.fail_at == "check":
                raise InstallError(f"{path}: the SHA-256 is not Apple's", code=4)
            path.with_name(path.name + ".checked").write_text("{}", encoding="utf-8")

        def radio_download(folder: Path) -> Path:
            note("radio", folder)
            say("   fake: downloading the firmware")
            if fakes.fail_at == "radio":
                raise InstallError("brcmfmac43455-sdio.bin: download failed", code=3)
            folder.mkdir(parents=True, exist_ok=True)
            (folder / "fw.bin").write_bytes(b"fw")
            (folder / "bt.bin").write_bytes(b"bt")
            return folder

        def radio_files(folder: Path) -> dict[str, Path]:
            found = {}
            for blob in image.FIRMWARE_FILES:
                file = folder / ("bt.bin" if blob == image.BLUETOOTH else "fw.bin")
                if file.is_file():
                    found[blob] = file
            return found

        def unmount(device: str, **_more: str) -> None:
            note("unmount", device)
            if fakes.fail_at == "unmount":
                raise InstallError(
                    f"{device} is in use on this Mac, nothing was written:\n"
                    "  Unmount was dissented by PID 957 (/System/Library/CoreServices/Finder.app)",
                    hint="close what uses it; then start again",
                    key="in-use",
                )

        def eject(device: str) -> None:
            note("eject", device)

        def opener(on_ask: Callable[[], None]) -> drives.Opener:
            note("opener")
            refused = (
                "rdisk4 was not opened: Authorization failed" if fakes.fail_at == "opener" else ""
            )
            forgetting = fakes.forget or fakes.fail_at == "read-back"
            return Local(fakes.dev, on_ask, forget=forgetting, refuse=refused)

        def verify(path: Path) -> None:
            note("verify", path)

        if not hasattr(self, "disk"):
            self.disk = FakeDiskutil(self.drive_file.stat().st_size)
        found = self.work / NAME
        return service.Tools(
            kit=self.kit,
            work=self.work,
            manifest=lambda _kit: MANIFEST,
            diskutil=self.disk,
            unmount=unmount,
            eject=eject,
            opener=opener,
            make=maker(self),
            verify=verify,
            find_ipsw=lambda _folders: found if found.is_file() else None,
            checked=lambda path: path.with_name(path.name + ".checked").is_file(),
            check_ipsw=check,
            download_ipsw=download,
            opened=lambda folder: (folder / "os.dmg").is_file(),
            radio_here=lambda folder: (
                (folder / "fw.bin").is_file() and (folder / "bt.bin").is_file()
            ),
            radio_download=radio_download,
            radio_files=radio_files,
            free=lambda _folder: self.free,
            size=lambda: sample(self.root).stat().st_size,
            images=lambda _under, _exactly=(): list(self.attached),
            detach=lambda device: note("detach", device),
        )


def tools() -> service.Tools:
    """For a child of the tests: the Mac that the environment describes (``Tools.given``)."""
    fakes = Fakes.of_environment()
    drives.SMALLEST = MIB  # the drives of the tests are files
    (fakes.root / "child.pid").write_text(str(os.getpid()), encoding="utf-8")
    return fakes.tools()
