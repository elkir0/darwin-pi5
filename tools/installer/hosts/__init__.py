"""Host-specific drive discovery, unmounting, opening and syncing.

Each operating system implements the same :class:`Host` protocol behind :func:`host`: macOS
delegates to the existing routines in :mod:`tools.installer.drives`; Linux uses ``lsblk`` and
``/sys``; Windows uses Win32 ``DeviceIoControl`` through ``ctypes`` alone.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import sys
from contextlib import AbstractContextManager
from dataclasses import dataclass
from typing import TYPE_CHECKING, BinaryIO, Protocol

from tools.installer.common import EXIT_USAGE, InstallError

if TYPE_CHECKING:
    from tools.installer.drives import Drive


@dataclass(frozen=True)
class Computer:
    """What the installer's window says of this computer: the name of its system and its version
    (as ``10.0.26100`` on Windows), whether a disk may be made and written there, and the word of
    the window when not: ``old`` (a Windows before 10.0.18362), ``arch`` (not 64-bit) or
    ``not-admin``."""

    name: str
    version: str
    fit: bool
    why: str = ""

    def said(self) -> dict[str, object]:
        return {"name": self.name, "version": self.version, "fit": self.fit, "why": self.why}


@dataclass(frozen=True)
class FixedDrive:
    """A disk of Windows that has a letter (``C:\\``) and is inside the computer. What the choice
    of the work folder needs of it."""

    letter: str
    free: int  # bytes
    system: str  # ``NTFS``, ``FAT32``, ``exFAT``…
    ours: bool = False  # it has a ``darwin-pi5-work`` folder that an engine made


class Host(Protocol):
    """Platform operations for finding, preparing, opening and syncing a drive."""

    name: str

    def list_drives(self, needed: int = 0) -> list[Drive]: ...

    def unmount(self, device: str, *, again: str = "run the same command again") -> None: ...

    def eject(self, device: str) -> bool: ...  # False: written, and still to be unplugged with care

    def open_for_writing(self, path: str) -> AbstractContextManager[BinaryIO]: ...

    def path_of(self, device: str) -> str: ...

    def fsync(self, target: BinaryIO) -> None: ...

    def is_admin(self) -> bool: ...

    def how_to_be_admin(self) -> str: ...

    def missing_tools(self) -> list[str]: ...

    def computer(self) -> Computer: ...

    def zone(self) -> str: ...

    def language(self) -> str: ...

    # The fixed disks that have a letter (Windows alone; empty elsewhere), for the work folder.
    def fixed_drives(self) -> list[FixedDrive]: ...


def host(platform: str | None = None) -> Host:
    """Return the :class:`Host` implementation for ``platform`` (default: ``sys.platform``)."""
    target = sys.platform if platform is None else platform
    if target == "darwin":
        from tools.installer.hosts.mac import MacHost

        return MacHost()
    if target.startswith("linux"):
        from tools.installer.hosts.linux import LinuxHost

        return LinuxHost()
    if target in ("win32", "cygwin"):
        from tools.installer.hosts.windows import WindowsHost

        return WindowsHost()
    raise InstallError(
        f"writing a drive is not supported on {target}",
        code=EXIT_USAGE,
    )
