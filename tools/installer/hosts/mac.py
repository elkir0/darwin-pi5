"""macOS host backend: delegates directly to the existing macOS routines in ``drives.py``.

Nothing changes on a Mac: ``diskutil`` lists, unmounts and ejects drives, and ``Direct`` opens
``/dev/rdiskN`` with ``O_EXLOCK``.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import re
import shutil
from collections.abc import Callable
from contextlib import AbstractContextManager
from typing import BinaryIO

from tools.installer import drives, settings
from tools.installer.common import EXIT_USAGE, InstallError
from tools.installer.hosts import Computer, FixedDrive


class MacSystem:
    """System-call boundary for macOS so tests can substitute every external call."""

    def __init__(
        self,
        *,
        diskutil: drives.Diskutil = drives.diskutil,
        unmount: Callable[..., None] | None = None,
        eject: Callable[[str], None] | None = None,
        opener: drives.Opener | None = None,
        geteuid: Callable[[], int] | None = None,
        which: Callable[[str], str | None] = shutil.which,
        fsync: Callable[[int], None] = os.fsync,
        machine: Callable[[], str] | None = None,
        mac_version: Callable[[], str] | None = None,
    ) -> None:
        self.diskutil = diskutil
        self.unmount = drives._unmount_mac if unmount is None else unmount
        self.eject = drives._eject_mac if eject is None else eject
        self.opener = drives.Direct() if opener is None else opener
        self.geteuid = (lambda: os.geteuid()) if geteuid is None else geteuid
        self.which = which
        self.fsync = fsync
        self.machine = machine or platform.machine
        self.mac_version = mac_version or (lambda: platform.mac_ver()[0])


class MacHost:
    """macOS implementation of :class:`tools.installer.hosts.Host`."""

    name = "darwin"

    def __init__(self, system: MacSystem | None = None) -> None:
        self.system = MacSystem() if system is None else system

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        return drives.list_drives(self.system.diskutil, needed=needed)

    def unmount(self, device: str, *, again: str = "run the same command again") -> None:
        self.system.unmount(device, again=again)

    def eject(self, device: str) -> bool:
        self.system.eject(device)
        return True

    def open_for_writing(self, path: str) -> AbstractContextManager[BinaryIO]:
        return self.system.opener(path)

    def path_of(self, device: str) -> str:
        clean = device.strip()
        if clean.startswith("/dev/"):
            clean = clean[5:]
        if re.fullmatch(r"rdisk\d+", clean):
            clean = clean[1:]
        if not re.fullmatch(r"disk\d+", clean):
            raise InstallError(
                f"{device!r} is not a macOS whole-disk identifier (expected diskN)",
                code=EXIT_USAGE,
                key="not-a-drive",
            )
        return f"/dev/r{clean}"

    def fsync(self, target: BinaryIO) -> None:
        target.flush()
        self.system.fsync(target.fileno())

    def is_admin(self) -> bool:
        return self.system.geteuid() == 0

    def how_to_be_admin(self) -> str:
        return "Run this command with sudo (macOS lets only root write to a whole drive)."

    def missing_tools(self) -> list[str]:
        return [] if self.system.which("diskutil") else ["diskutil"]

    def computer(self) -> Computer:
        """macOS, with Apple silicon or not: a disk may be made and written on a Mac of 64 bits
        only, and Apple silicon is the only 64-bit Mac there is."""
        arm64 = self.system.machine() == "arm64"
        return Computer("macOS", self.system.mac_version(), arm64, "" if arm64 else "arch")

    def zone(self) -> str:
        return settings.mac_zone()

    def language(self) -> str:
        return settings.mac_language()

    def fixed_drives(self) -> list[FixedDrive]:
        return []
