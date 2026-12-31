"""Host-specific drive discovery, unmounting, opening and syncing.

Each operating system implements the same :class:`Host` protocol behind :func:`host`: macOS
delegates to the existing routines in :mod:`tools.installer.drives`; Linux uses ``lsblk`` and
``/sys``; Windows uses Win32 ``DeviceIoControl`` through ``ctypes`` alone.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import sys
from contextlib import AbstractContextManager
from typing import TYPE_CHECKING, BinaryIO, Protocol

from tools.installer.common import EXIT_USAGE, InstallError

if TYPE_CHECKING:
    from tools.installer.drives import Drive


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
