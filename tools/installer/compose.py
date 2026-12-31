"""Put the parts of a disk in one file: the partition table, BOOT, iSC and the container of macOS.

    1 MiB   BOOT   EFI system partition, FAT32, 512 MiB   the firmware reads it
            iSC    Apple_APFS_ISC                         apfs_boot_util wants its volume xART
            macOS  Apple_APFS                             System, Data, Preboot, VM

macOS comes last, so that its container can take the rest of a larger drive. The firmware of the
Pi 5 reads GPT and goes on to the partition that is FAT, whatever its place (Raspberry Pi's
documentation, *USB mass storage boot*). The type of BOOT, and iSC as a partition of its own, are
what Project Malum and Pectin start from on the same board.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import uuid
from collections.abc import Mapping, Sequence
from pathlib import Path

from tools.installer import fat32, gpt
from tools.installer.apfs import BLOCK
from tools.installer.boot import BOOT_SIZE
from tools.installer.common import InstallError, make_room
from tools.rootimage.gptdisk import copy_sparse_fd

BOOT_NAME, ISC_NAME, MACOS_NAME = "BOOT", "iSC", "macOS"


def layout(
    isc_size: int, container_size: int, *, boot_size: int = BOOT_SIZE, guids: Sequence[str] = ()
) -> gpt.Table:
    """The table of a disk as large as its content. ``guids``: the disk's, then each partition's."""
    for name, size in ((ISC_NAME, isc_size), (MACOS_NAME, container_size)):
        if size <= 0 or size % BLOCK:
            raise InstallError(f"{name}: {size} bytes is not a whole number of APFS blocks")
    names = list(guids) or [str(uuid.uuid4()).upper() for _ in range(4)]
    partitions = gpt.sequence(
        [
            (gpt.EFI, names[1], BOOT_NAME, boot_size),
            (gpt.APFS_ISC, names[2], ISC_NAME, isc_size),
            (gpt.APFS, names[3], MACOS_NAME, container_size),
        ]
    )
    sectors = partitions[-1].last + 1 + gpt.END_SECTORS
    return gpt.Table(names[0], gpt.aligned(sectors, (1 << 20) // gpt.SECTOR), partitions)


def compose(
    out: Path,
    *,
    boot: Mapping[str, bytes | Path],
    isc: Path,
    container: Path,
    boot_size: int = BOOT_SIZE,
    guids: Sequence[str] = (),
    when: float = 0,
) -> gpt.Table:
    """Write the image. It gets its name when it is whole; one that is there is never replaced."""
    if out.exists():
        raise InstallError(f"{out} exists already", hint="give another name, or move it away")
    table = layout(isc.stat().st_size, container.stat().st_size, boot_size=boot_size, guids=guids)
    part = out.with_name(out.name + ".part")
    out.parent.mkdir(parents=True, exist_ok=True)
    try:
        with part.open("w+b") as handle:
            make_room(handle, table.sectors * gpt.SECTOR)
            first, second, third = table.partitions
            volume_id = uuid.UUID(first.guid).int & 0xFFFFFFFF
            fat32.write(
                handle,
                first.offset,
                first.size,
                boot,
                label=BOOT_NAME,
                volume_id=volume_id,
                when=when,
            )
            handle.flush()
            for source, entry in ((isc, second), (container, third)):
                with source.open("rb") as content:
                    copy_sparse_fd(content.fileno(), handle.fileno(), entry.size, entry.offset)
            gpt.write(handle, table)
            handle.flush()
            os.fsync(handle.fileno())
        part.rename(out)
    except BaseException:
        part.unlink(missing_ok=True)
        raise
    return table
