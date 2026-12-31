"""The BOOT partition: what the firmware of the Pi 5 reads, and the record of what the disk is.

``nvram.bin`` is the NVRAM of macOS on the disk (``tools/adt/nvram.py``): the firmware loads it
behind the payload (``ramfsfile=payload-strict.bin,nvram.bin``), the loader hands its banks to
the kernel (``bootloader/src/nvram.c``) and the driver ``DtvNvram`` writes the changes of macOS
back into it.  So macOS writes that file, as the owner may edit ``config.txt``: the record keeps
a digest of what was written, and a change to either is no damage to the disk.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Mapping
from pathlib import Path

from tools.adt.nvram import NVRAM_FILE_SIZE, nvram_file
from tools.installer import py39  # noqa: F401 -- before the tools
from tools.installer.common import EXIT_CHECK, InstallError, sha256_file
from tools.installer.kernel import PROFILES, DiskIdentity

BOOT_SIZE = 512 << 20
CONFIG, LOADER, DEVICE_TREE, RECORD = (
    "config.txt",
    "kernel8.img",
    "bcm2712-rpi-5-b.dtb",
    "install.json",
)
NVRAM = "nvram.bin"  # the NVRAM of macOS, loaded by the firmware behind the payload
RECORD_FORMAT = 1
FIRMWARE_CEILING = 0x2EFEC200  # the firmware's own device tree (docs/facts.md)
RAM_CEILING = 0x3F400000  # the framebuffer begins there
# After a line of 98 characters, a comment too, the firmware of the Pi 5 skips the next one: the
# first disk lost ramfsaddr so, and started no kernel (docs/facts.md, "A long line of config.txt").
LONGEST_LINE = 80
CHOICE = re.compile(r"^(#?)ramfsfile=(\S+)$", re.M)
# The files whose change is no damage, although the record holds a digest of them: the owner
# may choose another way to start in config.txt, and macOS writes nvram.bin as it runs.
OWNED_BY_THE_DISK = frozenset({CONFIG, NVRAM})


def ramdisk_files(payload: str) -> str:
    """What a ``ramfsfile`` line names: the payload, then the NVRAM behind it."""
    return f"{payload},{NVRAM}"


def config_text(template: str, profile: str) -> str:
    """``config.txt`` with a line for each profile, the chosen one alone without its ``#``."""
    if profile not in PROFILES:
        raise InstallError(f"no profile is called {profile!r} ({', '.join(PROFILES)})")
    lines = [
        ("" if entry.name == profile else "#") + f"ramfsfile={ramdisk_files(entry.payload)}"
        for entry in PROFILES.values()
    ]
    if template.count("@RAMFSFILE@") != 1:
        raise InstallError("boot/config.txt of the kit has no place for the profile")
    text = template.replace("@RAMFSFILE@", "\n".join(lines))
    long = [line for line in text.splitlines() if len(line.encode()) > LONGEST_LINE]
    if long:
        raise InstallError(f"boot/config.txt of the kit has a line too long: {long[0]}")
    return text


def chosen_payload(config: str) -> str:
    """The payload that a ``config.txt`` names: one line, not two.

    Each line names the NVRAM file behind the payload; only the payload is answered.
    """
    chosen = [name.split(",")[0] for mark, name in CHOICE.findall(config) if not mark]
    if len(chosen) != 1:
        raise InstallError(
            f"config.txt names {len(chosen)} payloads: exactly one line ramfsfile= must have no #",
            code=EXIT_CHECK,
        )
    return chosen[0]


def setting(config: str, name: str) -> str | None:
    found = re.findall(rf"^{re.escape(name)}=(\S+)$", config, re.M)
    return found[-1] if found else None


def boot_files(
    kit: Path,
    payloads: Mapping[str, Path],
    *,
    profile: str,
    disk: DiskIdentity,
    record: Mapping[str, object],
) -> dict[str, bytes | Path]:
    """Every file of BOOT. ``payloads``: profile -> file. The record has the digest of each."""
    folder = kit / "boot"
    template = (folder / "config.txt").read_text(encoding="utf-8")
    files: dict[str, bytes | Path] = {
        CONFIG: config_text(template, profile).encode(),
        LOADER: folder / LOADER,
        DEVICE_TREE: folder / DEVICE_TREE,
        "README.txt": folder / "README.txt",
        # macOS and Spotlight leave the partition alone when somebody looks into it on a Mac
        ".metadata_never_index": b"",
        # the NVRAM of macOS as a new disk starts: one empty bank and one that was never written
        NVRAM: nvram_file(),
    }
    for name, path in payloads.items():
        files[PROFILES[name].payload] = path
    digests = {
        name: sha256_file(content)
        if isinstance(content, Path)
        else hashlib.sha256(content).hexdigest()
        for name, content in files.items()
    }
    document = {
        "format": RECORD_FORMAT,
        **record,
        "volumes": {"system": disk.system, "preboot": disk.preboot, "group": disk.group},
        "files": digests,
    }
    files[RECORD] = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode()
    return files


def check_payload(content: bytes, config: str, name: str) -> DiskIdentity:
    """Read a payload as the loader does, and that it fits where ``config.txt`` puts it."""
    from tools.adt.adt import boot_uuid, has_brcm_pcie, owner_preboot_uuid, root_matching
    from tools.payload.payload import KERNEL_HEADER_OFFSET, parse_payload

    try:
        header, segments, adt, line = parse_payload(content)
    except ValueError as error:
        raise InstallError(f"{name}: {error}", code=EXIT_CHECK) from None
    problems = []
    end = max(segment.vmaddr + segment.vmsize for segment in segments) - header.virt_base
    kernel_end = header.phys_base + KERNEL_HEADER_OFFSET + end
    place = int(setting(config, "ramfsaddr") or "0", 0)
    if kernel_end + 0x10000 > place:
        problems.append(f"the kernel ends at {kernel_end:#x}, over the payload at {place:#x}")
    # The file of the NVRAM is loaded right behind the payload, in the same ramdisk.
    if place + len(content) + NVRAM_FILE_SIZE > FIRMWARE_CEILING:
        problems.append(f"the payload ends above the firmware's limit, {FIRMWARE_CEILING:#x}")
    if kernel_end > RAM_CEILING:
        problems.append("the kernel ends in the framebuffer")
    if not has_brcm_pcie(adt):
        problems.append("no PCIe host for the board: no USB and no disk")
    if len(line) > 1023:
        problems.append(f"the boot line has {len(line)} bytes, over 1023")
    matching, group, preboot = root_matching(adt), boot_uuid(adt), owner_preboot_uuid(adt)
    found = re.search(r"<string>([0-9A-Fa-f-]{36})</string>", matching or "")
    if found is None or group is None or preboot is None:
        problems.append("it does not name the volumes of the disk")
    if problems:
        raise InstallError(f"{name}: " + "; ".join(problems), code=EXIT_CHECK)
    assert found is not None and group is not None and preboot is not None
    return DiskIdentity(found.group(1).upper(), preboot.upper(), group.upper())
