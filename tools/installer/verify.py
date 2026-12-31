"""Check a disk image, or the parts that a drive was given, without changing it.

First with our own reading: both copies of the partition table; BOOT, each of its files against the
record of the installer, the payload as the loader would read it; the containers, their volumes,
roles and group; that the payloads name the volumes of this disk; on Data, the owners and flags
that macOS does not start without. Then with Apple's: ``fsck_msdos -n`` and ``fsck_apfs -n`` on the
image attached read-only and not mounted.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import sys
from collections.abc import Callable
from pathlib import Path
from typing import BinaryIO

from tools.adt.nvram import NVRAM_FILE_SIZE
from tools.installer import apfs, fat32, gpt
from tools.installer.apfs import BLOCK, SF_RESTRICTED, Container, Volume
from tools.installer.boot import (
    CONFIG,
    DEVICE_TREE,
    LOADER,
    NVRAM,
    OWNED_BY_THE_DISK,
    RECORD,
    RECORD_FORMAT,
    check_payload,
    chosen_payload,
    ramdisk_files,
)
from tools.installer.common import EXIT_CHECK, InstallError, human, run, say
from tools.installer.diskimage import Attached
from tools.installer.kernel import PROFILES, DiskIdentity

Report = Callable[[str], None]

METAL = "/Library/GPUBundles/DtvMetal.bundle/Contents/MacOS/DtvMetal"
COMPANION = "/Applications/Pi Companion.app/Contents/MacOS/PiCompanion"
# (path on Data, owner, group, permission bits, flags that must be there)
DATA_FILES = (
    ("/private/var/db/dslocal/nodes/Default/users/root.plist", 0, 0, 0o600, 0),
    ("/private/var/db/dslocal/nodes/Default", 0, 0, 0o600, 0),
    ("/private/var/db/.AppleSetupDone", 0, 0, 0o644, 0),
    ("/Library/LaunchDaemons/com.darwintv.display-keep.plist", 0, 0, 0o644, 0),
    ("/usr/local/libexec/dtv/dtv-companion-helper", 0, 0, 0o755, 0),
    ("/Library/LaunchDaemons/org.darwin-pi5.companion.plist", 0, 0, 0o644, 0),
    (COMPANION, 0, 0, 0o755, 0),
    ("/usr/local/bin/dtv-wifi", 0, 0, 0o755, 0),
    (METAL, 0, 0, 0o755, SF_RESTRICTED),
    ("/Library/GPUBundles", 0, 0, 0o755, SF_RESTRICTED),
)


def _fail(text: str) -> InstallError:
    return InstallError(text, hint="make the image again; do not write this one", code=EXIT_CHECK)


def check_boot(handle: BinaryIO, table: gpt.Table, report: Report) -> dict:
    """BOOT against its own record; returns the record.

    ``nvram.bin`` is not asked for: a disk made before it existed has none, and starts without
    the NVRAM kept from one start to the next.
    """
    first = table.partitions[0]
    files = fat32.read_files(handle, first.offset)
    missing = [name for name in (CONFIG, LOADER, DEVICE_TREE, RECORD) if not files.get(name)]
    if missing:
        raise _fail(f"BOOT has no {', '.join(missing)}")
    try:
        record = json.loads(files[RECORD])
        listed = dict(record["files"])
        volumes = record["volumes"]
        disk = DiskIdentity(volumes["system"], volumes["preboot"], volumes["group"])
    except (ValueError, KeyError, TypeError) as error:
        raise _fail(f"BOOT: {RECORD} cannot be read ({error})") from None
    if record.get("format") != RECORD_FORMAT:
        raise _fail(f"BOOT: {RECORD} is of another version of the installer")
    for name, digest in listed.items():
        if name in OWNED_BY_THE_DISK:
            # config.txt: its owner may have chosen another profile there.  nvram.bin: macOS
            # writes it as it runs (the driver DtvNvram), so its digest changes with use.
            continue
        if name not in files or hashlib.sha256(files[name]).hexdigest() != digest:
            raise _fail(f"BOOT: {name} is not what was written")
    if NVRAM in files and len(files[NVRAM]) != NVRAM_FILE_SIZE:
        raise _fail(f"BOOT: {NVRAM} has {len(files[NVRAM])} bytes, not {NVRAM_FILE_SIZE}")
    config = files[CONFIG].decode("utf-8", "replace")
    chosen = chosen_payload(config)
    if chosen not in files:
        raise _fail(f"config.txt names {chosen}, which BOOT does not have")
    if NVRAM in listed and NVRAM not in files:
        raise _fail(f"BOOT has no {NVRAM}: the NVRAM of macOS would not be kept")
    for line in re.findall(r"^(#?)ramfsfile=(\S+)$", config, re.M):
        # A disk made with nvram.bin must load it: a line that names the payload alone
        # starts without the NVRAM of the disk, as a disk of before would.
        if not line[0] and NVRAM in files and line[1] != ramdisk_files(chosen):
            raise _fail(f"config.txt must name {NVRAM} behind the payload: ramfsfile={line[1]}")
    for profile in PROFILES.values():
        if profile.payload in files:
            if check_payload(files[profile.payload], config, profile.payload) != disk:
                raise _fail(f"{profile.payload} names the volumes of another disk")
            mark = ", the one that starts" if profile.payload == chosen else ""
            size = human(len(files[profile.payload]))
            report(f"BOOT: {profile.payload} ({profile.name}{mark}), {size}")
    report(f"BOOT: {len(files)} files, the digests of the record are right")
    if NVRAM in files:
        report(f"BOOT: {NVRAM}: the NVRAM of macOS, {human(NVRAM_FILE_SIZE)}, which macOS writes")
    return record


def _volume(volumes: list[Volume], role: int, where: str) -> Volume:
    found = [volume for volume in volumes if volume.role == role]
    if len(found) != 1:
        name = apfs.ROLE_NAMES[role]
        raise _fail(f"{where}: {len(found)} volumes have the role {name}, 1 expected")
    return found[0]


def check_containers(handle: BinaryIO, table: gpt.Table, record: dict, report: Report) -> Volume:
    """The two containers; returns the volume Data."""
    _, isc, macos = table.partitions
    small, large = Container(handle, isc.offset), Container(handle, macos.offset)
    for name, container, entry in (("iSC", small, isc), ("macOS", large, macos)):
        if container.block_count * BLOCK > entry.size:
            raise _fail(f"{name}: the container is larger than its partition")
    roles = small.volumes()
    for role in (apfs.ROLE_XART, apfs.ROLE_PREBOOT, apfs.ROLE_HARDWARE):
        _volume(roles, role, "iSC")
    report("iSC: the volumes xART, Preboot and Hardware")
    volumes = large.volumes()
    system, data, preboot, _ = (
        _volume(volumes, role, "macOS")
        for role in (apfs.ROLE_SYSTEM, apfs.ROLE_DATA, apfs.ROLE_PREBOOT, apfs.ROLE_VM)
    )
    if any(volume.encrypted for volume in volumes):
        raise _fail("macOS: a volume is encrypted")
    if not data.group or data.group != system.group:
        raise _fail("macOS: System and Data are not in one volume group")
    names = record["volumes"]
    found = {"system": system.uuid, "preboot": preboot.uuid, "group": data.group}
    if found != names:
        raise _fail("macOS: the payloads name other volumes than those of this disk")
    report("macOS: System, Data, Preboot and VM; one group; the payloads name them")
    return data


def check_data(data: Volume, report: Report) -> None:
    """The owners and flags that only an offline write or root can have put there."""
    paths = data.paths()
    inodes = dict(data.inodes())
    for path, uid, gid, mode, flags in DATA_FILES:
        if path not in paths:
            raise _fail(f"Data has no {path}")
        inode = inodes[paths[path]]
        if (inode.uid, inode.gid, inode.mode & 0o7777) != (uid, gid, mode):
            raise _fail(
                f"Data: {path} is {inode.uid}:{inode.gid} {inode.mode & 0o7777:o}, "
                f"not {uid}:{gid} {mode:o}"
            )
        if inode.flags & flags != flags:
            raise _fail(f"Data: {path} is not protected (restricted)")
    homes = [
        path for path in paths if path.count("/") == 2 and path.startswith("/Users/") and path[7:]
    ]
    owned = [path for path in homes if inodes[paths[path]].uid >= 501]
    if not owned:
        raise _fail("Data has no home folder of a user")
    report(f"Data: {len(paths)} files and folders, owners and flags right")


def check_image(path: Path, report: Report = say) -> gpt.Table:
    """Our own reading of the image."""
    size = os.path.getsize(path)
    if size % gpt.SECTOR:
        raise _fail(f"{path} is not a whole number of sectors")
    with path.open("rb") as handle:
        table = gpt.read(handle, size // gpt.SECTOR)
        kinds = [entry.kind for entry in table.partitions]
        if kinds != [gpt.EFI, gpt.APFS_ISC, gpt.APFS]:
            raise _fail("the partitions are not BOOT, iSC and macOS")
        parts = ", ".join(f"{entry.name} {human(entry.size)}" for entry in table.partitions)
        report(f"partition table: both copies right; {parts}")
        record = check_boot(handle, table, report)
        data = check_containers(handle, table, record, report)
        check_data(data, report)
    return table


def check_with_apple(path: Path, report: Report = say) -> None:
    """Apple's own checks, that never repair (``-n``). Only a Mac has them: elsewhere our own
    reading (``check_image``) is the check, and that is said."""
    if sys.platform != "darwin":
        report("Apple's fsck is only on a Mac: the disk is right by our own reading")
        return
    with Attached(path, readonly=True) as disk:
        boot = disk.partition(gpt.EFI)
        run(["fsck_msdos", "-n", f"/dev/r{boot}"], what="fsck_msdos on BOOT")
        report("fsck_msdos -n: BOOT is sound")
        for kind, name in ((gpt.APFS_ISC, "iSC"), (gpt.APFS, "macOS")):
            run(["fsck_apfs", "-n", f"/dev/r{disk.partition(kind)}"], what=f"fsck_apfs on {name}")
            report(f"fsck_apfs -n: {name} is sound")
