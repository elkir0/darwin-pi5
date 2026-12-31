"""Write an image on a drive: which drives may be written, the last question, the copy, the reading
back.

A drive is offered only when ``diskutil`` says that it is a whole physical disk, external (or a
card in the Mac's own reader), writable, with sectors of 512 bytes, large enough, and not one that
the running system is on. Each other one is listed with the reason. The user types the drive's own
name; what the drive is (size, name, place on the bus) is read again just before it is opened, for
a number like ``disk4`` goes to another drive when one is pulled out.

macOS lets only root write to a whole drive. On the command line that part alone runs under
``sudo``, and says so first. The engine of the window stays as the user: ``authopen`` asks macOS
for the administrator's password itself (neither the window nor the engine sees it) and hands over
the descriptor of the drive, opened by root. Each way is an *opener* of the same copy.

The order of the copy: the first MiB is cleared, so that a copy that is interrupted leaves a drive
without a partition table, not one that starts half a system; then everything but the table; then
its second copy at the drive's own end; its first copy last. Then all of it is read back and
compared.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import hashlib
import os
import plistlib
import re
import socket
import stat
import subprocess
import sys
import tempfile
from collections.abc import Callable, Iterator, Sequence
from contextlib import AbstractContextManager
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, BinaryIO, Protocol

from tools.installer import gpt
from tools.installer.common import (
    CHUNK,
    EXIT_CHECK,
    EXIT_REFUSED,
    EXIT_USAGE,
    InstallError,
    Progress,
    human,
    run,
    say,
)

if TYPE_CHECKING:
    from tools.installer.hosts import Host

SMALLEST = 32 * 10**9
HEAD = 1 << 20  # what comes before the first partition
O_EXLOCK = 0x20  # macOS: nobody else has the device open
AUTHOPEN = "/usr/libexec/authopen"


class Diskutil(Protocol):
    def __call__(self, *arguments: str) -> dict: ...


def diskutil(*arguments: str) -> dict:
    """``diskutil … -plist``, read."""
    done = subprocess.run(["diskutil", *arguments], capture_output=True)
    if done.returncode:
        text = (done.stderr or done.stdout).decode("utf-8", "replace").strip()
        raise InstallError(f"diskutil {arguments[0]}: {text}")
    return plistlib.loads(done.stdout)


@dataclass(frozen=True)
class Drive:
    device: str  # disk4
    name: str
    size: int
    bus: str
    place: str  # on the bus: changes when another drive takes the number
    volumes: tuple[str, ...]
    refused: str = ""  # why it may not be written; empty when it may
    why: str = ""  # the word of the window for that reason (tools/window/README.md)
    serial: str = ""

    @property
    def fingerprint(self) -> str:
        text = "\n".join(
            (self.device, self.name, str(self.size), self.bus, self.serial, self.place)
        )
        return hashlib.sha256(text.encode()).hexdigest()[:16]

    def line(self) -> str:
        volumes = f", with {', '.join(self.volumes)}" if self.volumes else ""
        return f"{self.device}  {self.name!r}  {human(self.size)}  {self.bus}{volumes}"


def _home_volume() -> str:
    """Where the volume of the home folder is mounted: people move it to an external drive."""
    folder = os.path.realpath(Path.home())
    while not os.path.ismount(folder):
        folder = os.path.dirname(folder)
    return folder


def _disks_in_use(ask: Diskutil, home: str) -> set[str]:
    """The disks of every volume that macOS runs with, not the one of ``/`` alone.

    With two disks that hold a macOS, it may start from one and take its Preboot, its data or its
    keys from the other (after Project Malum fcf755bf, MIT).
    """
    found = set()
    for entry in ask("list", "-plist").get("AllDisksAndPartitions", []):
        volumes = [*entry.get("APFSVolumes", []), *entry.get("Partitions", []), entry]
        places = [volume.get("MountPoint") or "" for volume in volumes]
        if any(at in ("/", home) or at.startswith("/System/Volumes/") for at in places):
            stores = [
                store.get("DeviceIdentifier", "") for store in entry.get("APFSPhysicalStores", [])
            ]
            found.update([entry.get("DeviceIdentifier", ""), *stores])
    return found


def _system_disks(ask: Diskutil) -> set[str]:
    """The physical disks that the running macOS is on, through its APFS containers."""
    root = ask("info", "-plist", "/")
    stores = [entry.get("APFSPhysicalStore", "") for entry in root.get("APFSPhysicalStores", [])]
    if root.get("FilesystemType", "apfs") == "apfs" and not any(stores):
        return set()  # half an answer: the caller offers nothing
    found = {root.get("ParentWholeDisk", ""), *stores, *_disks_in_use(ask, _home_volume())}
    return {match.group(0) for name in found if (match := re.match(r"disk\d+", name))}


def list_drives(ask: Diskutil = diskutil, *, needed: int = 0) -> list[Drive]:
    """Every physical disk of the Mac, those that are refused with the reason."""
    system = _system_disks(ask)
    if not system:
        raise InstallError("diskutil does not say which disk macOS runs from: nothing is offered")
    listed = ask("list", "-plist", "physical")
    drives = []
    for entry in listed.get("AllDisksAndPartitions", []):
        device = entry["DeviceIdentifier"]
        info = ask("info", "-plist", device)
        volumes = tuple(
            part.get("VolumeName") or part.get("Content", "?")
            for part in entry.get("Partitions", [])
        )
        refused, why = _why_not(device, info, system, needed)
        drives.append(
            Drive(
                device,
                (info.get("MediaName") or info.get("IORegistryEntryName") or device).strip(),
                int(info.get("TotalSize") or info.get("Size") or 0),
                info.get("BusProtocol", "?"),
                info.get("DeviceTreePath", ""),
                volumes,
                refused,
                why,
                str(info.get("DeviceSerial") or "").strip(),
            )
        )
    return drives


def _why_not(device: str, info: dict, system: set[str], needed: int) -> tuple[str, str]:
    """(the sentence, the word of the window) that say why a drive may not be written."""
    size = int(info.get("TotalSize") or info.get("Size") or 0)
    card = info.get("BusProtocol") == "Secure Digital"
    if device in system:
        return "macOS runs from it, or has files in use on it", "system"
    if not re.fullmatch(r"disk\d+", device) or not info.get("WholeDisk", False):
        return "not a whole disk", "not-whole"
    if info.get("VirtualOrPhysical") != "Physical":
        return "not a physical disk", "not-physical"
    # a word that is missing counts as the worse answer
    if info.get("Internal", True) and not card:
        return "inside the Mac", "inside"
    if not info.get("WritableMedia", False):
        return "write-protected", "write-protected"
    if info.get("DeviceBlockSize") != gpt.SECTOR:
        size_word = f"its sectors have {info.get('DeviceBlockSize')} bytes, not {gpt.SECTOR}"
        return size_word, "sector-size"
    if size < max(SMALLEST, needed):
        return f"too small: {human(max(SMALLEST, needed))} are needed", "too-small"
    return "", ""


def _normalize_device(device: str) -> str:
    wanted = device.strip()
    if wanted.startswith("/dev/"):
        wanted = wanted[5:]
        if re.fullmatch(r"rdisk\d+", wanted):
            wanted = wanted[1:]
        return wanted
    if re.fullmatch(r"rdisk\d+", wanted):
        return wanted[1:]
    match = re.fullmatch(r"(?:\\\\\.\\)?PhysicalDrive(\d+)", wanted, re.IGNORECASE)
    if match:
        return f"PhysicalDrive{match.group(1)}"
    return wanted


def choose(device: str, drives: Sequence[Drive]) -> Drive:
    """The drive that the user named, or the reason why it is not one."""
    wanted = _normalize_device(device)
    found = [drive for drive in drives if drive.device == wanted]
    if not found:
        raise InstallError(
            f"no drive is called {device}",
            hint="`list-drives` shows them; a partition (disk4s1) is not a drive",
            code=EXIT_USAGE,
            key="not-a-drive",
        )
    if found[0].refused:
        raise InstallError(
            f"{wanted} ({found[0].name}) cannot be written: {found[0].refused}",
            code=EXIT_REFUSED,
            key=found[0].why,
        )
    return found[0]


def find(
    device: str,
    fingerprint: str,
    *,
    needed: int = 0,
    ask: Diskutil | None = None,
    current_host: Host | None = None,
) -> Drive:
    """Read the drive again just before opening it and check its fingerprint."""
    if ask is not None:
        listed = list_drives(ask, needed=needed)
    else:
        from tools.installer import hosts

        listed = (current_host or hosts.host()).list_drives(needed=needed)
    drive = choose(device, listed)
    if drive.fingerprint != fingerprint:
        raise InstallError(
            f"{drive.device} is now another drive ({drive.name}): nothing was written",
            code=EXIT_REFUSED,
            key="another-drive",
        )
    return drive


def named(drive: Drive, name: str) -> None:
    """The name typed has to be the drive's own: that makes sure the right one was chosen."""
    if name.strip() != drive.name:
        raise InstallError(
            "another name: nothing was written", code=EXIT_REFUSED, key="another-name"
        )


def confirm(drive: Drive, ask: Callable[[str], str], typed: str | None = None) -> None:
    """Everything on the drive goes: its name has to be typed, or given with ``--confirm-name``."""
    say(f"This drive will be erased, all of it:\n   {drive.line()}")
    named(drive, typed if typed is not None else ask(f"Type its name to go on ({drive.name}): "))


# ---- the copy, as root on a drive, as the user on a file ----


def _image_table(image: BinaryIO) -> gpt.Table:
    image.seek(0, os.SEEK_END)
    return gpt.read(image, image.tell() // gpt.SECTOR)


def table_for(image: BinaryIO, size: int) -> gpt.Table:
    """The image's partitions, in a table for a drive of ``size`` bytes."""
    table = _image_table(image)
    moved = gpt.Table(table.guid, size // gpt.SECTOR, table.partitions)
    gpt.check_layout(moved)
    return moved


def _spans(table: gpt.Table) -> list[tuple[int, int]]:
    """(start, end) of what is copied: from the first partition to the end of the last."""
    return [(HEAD, table.partitions[-1].offset + table.partitions[-1].size)]


def copy(image: BinaryIO, target: BinaryIO, size: int) -> gpt.Table:
    """Write ``image`` on ``target``, which holds ``size`` bytes, in the order that is safe."""
    table = table_for(image, size)
    if table.partitions[0].offset < HEAD:
        raise InstallError("the image begins before its first MiB", code=EXIT_CHECK)
    target.seek(0)
    _write_all(target, bytes(HEAD))
    ((start, end),) = _spans(table)
    progress = Progress("writing", end - start)
    image.seek(start)
    target.seek(start)
    place = start
    while place < end:
        chunk = image.read(min(CHUNK, end - place))
        if not chunk:
            raise InstallError("the image ends before its last partition", code=EXIT_CHECK)
        _write_all(target, chunk)
        place += len(chunk)
        progress.add(len(chunk))
    progress.end()
    head, tail = gpt.render(table)
    target.seek((table.sectors - gpt.END_SECTORS) * gpt.SECTOR)
    _write_all(target, tail)
    _sync(target)
    target.seek(0)
    _write_all(target, head)
    _sync(target)
    return table


def _write_all(target: BinaryIO, data: bytes) -> None:
    view = memoryview(data)
    while view:
        written = target.write(view)
        if written is None or written <= 0:
            raise InstallError("the drive stopped taking data (short write)", code=EXIT_CHECK)
        view = view[written:]


def _read_exact(stream: BinaryIO, length: int) -> bytes:
    chunks: list[bytes] = []
    remaining = length
    while remaining > 0:
        chunk = stream.read(remaining)
        if not chunk:
            break
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def _sync(target: BinaryIO) -> None:
    target.flush()
    sync = getattr(target, "fsync", None)
    if callable(sync):
        sync()
        return
    from tools.installer import hosts

    hosts.host().fsync(target)


def read_back(image: BinaryIO, target: BinaryIO, table: gpt.Table) -> None:
    """Compare what the drive gives with the image, and read both copies of its table."""
    drop_cache = getattr(target, "drop_cache", None)
    if callable(drop_cache):
        drop_cache()
    ((start, end),) = _spans(table)
    progress = Progress("reading back", end - start)
    image.seek(start)
    target.seek(start)
    place = start
    while place < end:
        length = min(CHUNK, end - place)
        if _read_exact(image, length) != _read_exact(target, length):
            raise InstallError(
                f"the drive does not give back what was written, near byte {place}",
                hint="write it again; a second time means a bad drive, cable or reader",
                code=EXIT_CHECK,
            )
        place += length
        progress.add(length)
    progress.end()
    if gpt.read(target, table.sectors) != table:
        raise InstallError("the partition table of the drive is not right", code=EXIT_CHECK)


def _unmount_mac(device: str, *, again: str = "run the same command again") -> None:
    """Take the drive from the Mac. Who still uses it is named, and the user may try again: the
    image is checked and the name of the drive typed already (Pectin, issue 62). Without a terminal
    there is nobody to ask (the engine of the window never asks): the error says what to do
    (``again``)."""
    while True:
        done = subprocess.run(["diskutil", "unmountDisk", device], capture_output=True)
        if done.returncode == 0:
            return
        said = (done.stderr + done.stdout).decode("utf-8", "replace").strip().splitlines()
        problem = "\n  ".join([f"{device} is in use on this Mac, nothing was written:", *said])
        close = "close what uses it: a window of the Finder, a program, a copy"
        if not sys.stdin.isatty():
            raise InstallError(problem, hint=f"{close}; then {again}", key="in-use")
        say(problem)
        try:
            input(f"  -> {close}; then press Return (Ctrl-C stops): ")
        except EOFError:
            raise InstallError("no answer: nothing was written", code=EXIT_USAGE) from None


def _eject_mac(device: str) -> None:
    """Take the drive from the Mac once it is written: macOS would write on it otherwise."""
    run(["diskutil", "eject", device], what="ejecting the drive")


def unmount(device: str, *, again: str = "run the same command again") -> None:
    """Take the drive from the current host before writing."""
    from tools.installer import hosts

    hosts.host().unmount(device, again=again)


def eject(device: str) -> bool:
    """Eject the drive on the current host once it is written; False when it stays connected."""
    from tools.installer import hosts

    return hosts.host().eject(device)


# ---- who opens the drive: root through sudo, or root through authopen ----


class Opener(Protocol):
    """Opens a whole drive for writing: ``with opener(path) as target``."""

    def __call__(self, path: str) -> AbstractContextManager[BinaryIO]: ...


def _nothing(_stage: str) -> None:
    pass


class Direct:
    """The opening of ``sudo``'s side: the drive's device, with the lock of macOS."""

    def __init__(self, folder: str = "/dev") -> None:
        self.folder = folder

    @contextlib.contextmanager
    def __call__(self, path: str) -> Iterator[BinaryIO]:
        flags = os.O_RDWR | (O_EXLOCK if sys.platform == "darwin" and self.folder == "/dev" else 0)
        try:
            descriptor = os.open(path, flags)
        except OSError as error:
            device = os.path.basename(path)[1:]
            raise InstallError(f"{device} cannot be opened: {error.strerror}") from None
        with os.fdopen(descriptor, "r+b", buffering=0) as target:
            yield target


class Authopen:
    """The opening of the engine of the window, as the user: ``authopen`` has macOS ask for the
    administrator's password itself, opens the drive as root with ``O_RDWR | O_EXLOCK``, and hands
    the descriptor over a socket. It ends when the socket is closed: that is the life of the
    opening. ``on_ask`` runs just before macOS asks."""

    def __init__(
        self,
        on_ask: Callable[[], None] | None = None,
        *,
        program: Sequence[str] = (AUTHOPEN,),
    ) -> None:
        self.program, self.on_ask = tuple(program), on_ask

    @contextlib.contextmanager
    def __call__(self, path: str) -> Iterator[BinaryIO]:
        here, there = socket.socketpair()
        if self.on_ask is not None:
            self.on_ask()
        with tempfile.TemporaryFile() as complaints:
            try:
                process = subprocess.Popen(
                    [*self.program, "-stdoutpipe", "-o", str(os.O_RDWR | O_EXLOCK), path],
                    stdin=subprocess.DEVNULL,
                    stdout=there.fileno(),
                    stderr=complaints,
                )
            except OSError as error:
                here.close()
                there.close()
                raise InstallError(
                    f"{os.path.basename(path)[1:]} was not opened: {self.program[0]} could not "
                    f"be started ({error.strerror})",
                    hint="run `doctor` to see which tools are missing",
                    code=EXIT_REFUSED,
                    key="not-allowed",
                ) from None
            there.close()  # authopen's end alone: its end, or its exit, closes the socket
            try:
                descriptor = _received(here, complaints, path)
                try:
                    _same_file(descriptor, path)
                except BaseException:
                    os.close(descriptor)
                    raise
                with os.fdopen(descriptor, "r+b", buffering=0) as target:
                    yield target
            finally:
                here.close()
                _let_end(process)


def _received(sock: socket.socket, complaints: BinaryIO, path: str) -> int:
    """The descriptor that ``authopen`` sent. A refusal (the user said no, or is not an
    administrator) is an error that says what it printed."""
    try:
        _, descriptors, _, _ = socket.recv_fds(sock, 1, 1024)
    except (OSError, RuntimeError, ValueError):
        descriptors = []
    if not descriptors:
        complaints.seek(0)
        said = complaints.read().decode("utf-8", "replace").strip().splitlines()
        why = said[-1] if said else "macOS did not allow it"
        raise InstallError(
            f"{os.path.basename(path)[1:]} was not opened: {why}",
            hint="writing a drive needs the password of an administrator of this Mac, which "
            "macOS itself asks for; nothing was written",
            code=EXIT_REFUSED,
            key="not-allowed",
        )
    return descriptors[0]


def _same_file(descriptor: int, path: str) -> None:
    """The descriptor is what was asked for, and still is: a number like ``disk4`` goes to another
    drive when one is pulled out, even while the password was being typed."""
    got, want = os.fstat(descriptor), os.stat(path)
    if stat.S_ISCHR(want.st_mode):
        same = stat.S_ISCHR(got.st_mode) and got.st_rdev == want.st_rdev
    else:  # the drives of the tests are files
        same = (got.st_dev, got.st_ino) == (want.st_dev, want.st_ino)
    if not same:
        raise InstallError(
            f"{os.path.basename(path)[1:]} is not the drive that was opened: nothing was written",
            hint="start again",
            code=EXIT_REFUSED,
            key="another-drive",
        )


def _let_end(process: subprocess.Popen[bytes]) -> None:
    """``authopen`` ends by itself once its socket is closed; it is not waited for long."""
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def write_on_drive(
    image: Path,
    device: str,
    fingerprint: str,
    ask: Diskutil | None = None,
    opener: Opener | None = None,
    *,
    path: str = "",
    unmount_first: Callable[[str], None] | None = unmount,
    stage: Callable[[str], None] = _nothing,
    current_host: Host | None = None,
) -> None:
    """Look at the drive again, have ``opener`` (or ``host().open_for_writing``) open ``path``
    (``host().path_of(device)`` when not said), write it and read it back. ``stage`` is told
    ``write`` and ``read-back`` as they begin."""
    from tools.installer import hosts

    size = image.stat().st_size
    stage("write")
    drive = find(device, fingerprint, needed=size, ask=ask, current_host=current_host)
    if unmount_first is unmount and current_host is not None:
        current_host.unmount(drive.device)
    elif unmount_first is not None:
        unmount_first(drive.device)
    active_host = current_host
    if opener is None or (not path and (ask is None or current_host is not None)):
        active_host = current_host or hosts.host()
    open_drive = opener if opener is not None else active_host.open_for_writing  # type: ignore[union-attr]
    if path:
        target_path = path
    elif ask is not None and current_host is None:
        target_path = f"/dev/r{drive.device}"
    else:
        target_path = active_host.path_of(drive.device)  # type: ignore[union-attr]
    with open_drive(target_path) as target, image.open("rb") as source:
        # the number of the drive may have changed hands between the look and the opening
        find(device, fingerprint, needed=size, ask=ask, current_host=current_host)
        table = copy(source, target, drive.size)
        stage("read-back")
        read_back(source, target, table)
    say(f"   {drive.device}: written and read back")


def write_as_root(
    image: Path, device: str, fingerprint: str, ask: Diskutil = diskutil, *, folder: str = "/dev"
) -> None:
    """What runs under ``sudo``: look at the drive again, then write it and read it back."""
    if folder == "/dev" and sys.platform != "darwin":
        write_on_drive(image, device, fingerprint)
        return
    write_on_drive(
        image,
        device,
        fingerprint,
        ask,
        Direct(folder),
        path=os.path.join(folder, f"r{device}"),
        unmount_first=unmount if folder == "/dev" else None,
    )
