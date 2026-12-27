"""Write an image on a drive: which drives may be written, the last question, the copy, the reading
back.

A drive is offered only when ``diskutil`` says that it is a whole physical disk, external (or a
card in the Mac's own reader), writable, with sectors of 512 bytes, large enough, and not one that
the running system is on. Each other one is listed with the reason. The user types the drive's own
name; what the drive is (size, name, place on the bus) is read again just before it is opened, for
a number like ``disk4`` goes to another drive when one is pulled out.

macOS lets only root write to a whole drive: that part alone runs under ``sudo``, and says so first.

The order of the copy: the first MiB is cleared, so that a copy that is interrupted leaves a drive
without a partition table, not one that starts half a system; then everything but the table; then
its second copy at the drive's own end; its first copy last. Then all of it is read back and
compared.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import os
import plistlib
import re
import subprocess
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO, Protocol

from tools.installer import gpt
from tools.installer.common import (
    CHUNK,
    EXIT_CHECK,
    EXIT_REFUSED,
    EXIT_USAGE,
    InstallError,
    Progress,
    human,
    say,
)

SMALLEST = 32 * 10**9
HEAD = 1 << 20  # what comes before the first partition
O_EXLOCK = 0x20  # macOS: nobody else has the device open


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

    @property
    def fingerprint(self) -> str:
        text = "\n".join((self.device, self.name, str(self.size), self.bus, self.place))
        return hashlib.sha256(text.encode()).hexdigest()[:16]

    def line(self) -> str:
        volumes = f", with {', '.join(self.volumes)}" if self.volumes else ""
        return f"{self.device}  {self.name!r}  {human(self.size)}  {self.bus}{volumes}"


def _system_disks(ask: Diskutil) -> set[str]:
    """The physical disks that the running macOS is on, through its APFS container."""
    root = ask("info", "-plist", "/")
    stores = [entry.get("APFSPhysicalStore", "") for entry in root.get("APFSPhysicalStores", [])]
    if root.get("FilesystemType", "apfs") == "apfs" and not any(stores):
        return set()  # half an answer: the caller offers nothing
    found = {root.get("ParentWholeDisk", ""), *stores}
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
        drives.append(
            Drive(
                device,
                (info.get("MediaName") or info.get("IORegistryEntryName") or device).strip(),
                int(info.get("TotalSize") or info.get("Size") or 0),
                info.get("BusProtocol", "?"),
                info.get("DeviceTreePath", ""),
                volumes,
                _why_not(device, info, system, needed),
            )
        )
    return drives


def _why_not(device: str, info: dict, system: set[str], needed: int) -> str:
    size = int(info.get("TotalSize") or info.get("Size") or 0)
    card = info.get("BusProtocol") == "Secure Digital"
    if device in system:
        return "macOS runs from it"
    if not re.fullmatch(r"disk\d+", device) or not info.get("WholeDisk", False):
        return "not a whole disk"
    if info.get("VirtualOrPhysical") != "Physical":
        return "not a physical disk"
    # a word that is missing counts as the worse answer
    if info.get("Internal", True) and not card:
        return "inside the Mac"
    if not info.get("WritableMedia", False):
        return "write-protected"
    if info.get("DeviceBlockSize") != gpt.SECTOR:
        return f"its sectors have {info.get('DeviceBlockSize')} bytes, not {gpt.SECTOR}"
    if size < max(SMALLEST, needed):
        return f"too small: {human(max(SMALLEST, needed))} are needed"
    return ""


def choose(device: str, drives: Sequence[Drive]) -> Drive:
    """The drive that the user named, or the reason why it is not one."""
    wanted = device.removeprefix("/dev/").removeprefix("r")
    found = [drive for drive in drives if drive.device == wanted]
    if not found:
        raise InstallError(
            f"no drive is called {device}",
            hint="`list-drives` shows them; a partition (disk4s1) is not a drive",
            code=EXIT_USAGE,
        )
    if found[0].refused:
        raise InstallError(
            f"{wanted} ({found[0].name}) cannot be written: {found[0].refused}", code=EXIT_REFUSED
        )
    return found[0]


def confirm(drive: Drive, ask: Callable[[str], str], typed: str | None = None) -> None:
    """Everything on the drive goes: its name has to be typed, or given with ``--confirm-name``."""
    say(f"This drive will be erased, all of it:\n   {drive.line()}")
    answer = typed if typed is not None else ask(f"Type its name to go on ({drive.name}): ")
    if answer.strip() != drive.name:
        raise InstallError("another name: nothing was written", code=EXIT_REFUSED)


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
    target.write(bytes(HEAD))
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
        view = view[target.write(view) :]


def _sync(target: BinaryIO) -> None:
    target.flush()
    os.fsync(target.fileno())


def read_back(image: BinaryIO, target: BinaryIO, table: gpt.Table) -> None:
    """Compare what the drive gives with the image, and read both copies of its table."""
    ((start, end),) = _spans(table)
    progress = Progress("reading back", end - start)
    image.seek(start)
    target.seek(start)
    place = start
    while place < end:
        length = min(CHUNK, end - place)
        if image.read(length) != target.read(length):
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


def unmount(device: str) -> None:
    """Take the drive from the Mac. Who still uses it is named, and the user may try again: the
    image is checked and the name of the drive typed already (Pectin, issue 62)."""
    while True:
        done = subprocess.run(["diskutil", "unmountDisk", device], capture_output=True)
        if done.returncode == 0:
            return
        said = (done.stderr + done.stdout).decode("utf-8", "replace").strip().splitlines()
        problem = "\n  ".join([f"{device} is in use on this Mac, nothing was written:", *said])
        close = "close what uses it: a window of the Finder, a program, a copy"
        if not sys.stdin.isatty():
            raise InstallError(problem, hint=f"{close}; then run the same command again")
        say(problem)
        try:
            input(f"  -> {close}; then press Return (Ctrl-C stops): ")
        except EOFError:
            raise InstallError("no answer: nothing was written", code=EXIT_USAGE) from None


def write_as_root(
    image: Path, device: str, fingerprint: str, ask: Diskutil = diskutil, *, folder: str = "/dev"
) -> None:
    """What runs under ``sudo``: look at the drive again, then write it and read it back."""
    size = image.stat().st_size
    drive = choose(device, list_drives(ask, needed=size))
    if drive.fingerprint != fingerprint:
        raise InstallError(
            f"{device} is now another drive ({drive.name}): nothing was written", code=EXIT_REFUSED
        )
    if folder == "/dev":
        unmount(device)
    flags = os.O_RDWR | (O_EXLOCK if sys.platform == "darwin" and folder == "/dev" else 0)
    try:
        descriptor = os.open(os.path.join(folder, f"r{device}"), flags)
    except OSError as error:
        raise InstallError(f"{device} cannot be opened: {error.strerror}") from None
    with os.fdopen(descriptor, "r+b", buffering=0) as target, image.open("rb") as source:
        # the number of the drive may have changed hands between the look and the opening
        if choose(device, list_drives(ask, needed=size)).fingerprint != fingerprint:
            raise InstallError(f"{device} is now another drive: nothing was written")
        table = copy(source, target, drive.size)
        read_back(source, target, table)
    say(f"   {device}: written and read back")
