"""The iSC container: the small one, which Apple's ``apfs_boot_util`` stops the start without.

The partition ``Apple_APFS_ISC`` (``69646961-6700-11AA-AA11-00306543ECAC``) holds a container with
three volumes: ``xART`` (role ``0x100``), ``iSCPreboot`` and ``Hardware``. macOS 27's
``apfs_boot_util`` (``mount-phase-1``) refuses to start without the first, and waits half a minute
for each of the others.

``newfs_apfs -R x`` refuses the role ``xART`` without Apple's private entitlement
``com.apple.private.apfs.xart``, and so does ``diskutil`` for a user. On a Mac the installer makes
the container with ``newfs_apfs`` and writes the role in the file afterwards
(``tools.installer.apfs``, ``Volume.set_role``; the way to the live superblock follows Project
Malum's ``apfs_isc.py`` and Pectin's ``apfs_xart.py``, both MIT). Elsewhere the container is
written here by :mod:`tools.installer.apfswrite.write`, with the roles from the start.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

from typing import BinaryIO

from tools.installer import apfs
from tools.installer.apfswrite.write import ContainerWriter, Identity

SIZE = 2 << 30  # an APFS container holds one volume for each 512 MiB: 4 at the most here
# (name, role), in the order of the installer on a Mac: the first is the volume of newfs_apfs
VOLUMES = (
    ("xART", apfs.ROLE_XART),
    ("iSCPreboot", apfs.ROLE_PREBOOT),
    ("Hardware", apfs.ROLE_HARDWARE),
)


def write(handle: BinaryIO, *, identity: Identity | None = None) -> int:
    """The iSC container in an open file of ``SIZE`` bytes at least: three empty volumes with their
    roles. Returns the number of free blocks."""
    writer = ContainerWriter(handle, 0, SIZE // apfs.BLOCK, identity=identity)
    for name, role in VOLUMES:
        writer.volume(name, role)
    return writer.finish()


__all__ = ["SIZE", "VOLUMES", "write"]
