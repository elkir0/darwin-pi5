"""The testable parts of the APFS disk recipe: the argument plan, the plist parsers, the UUID JSON.

``scripts/mkapfs-macos.sh`` (P3 of ADR 0023) builds, from the already decrypted restore image of
macOS 27.2.1, a sparse raw disk file holding Apple's OS container as a clone: the System volume as
Apple ships it, plus Data, Preboot (the OS cryptex unpacked under ``Preboot/Cryptexes/OS``) and VM
volumes in one volume group, a local account seeded for automatic login, and a JSON file of the
UUIDs the kernel's device tree needs.  The shell script orchestrates ``hdiutil``, ``diskutil``,
``ditto`` and ``tools.rootimage.account``; this module holds the parts worth testing in Python:

- the argument plan: :func:`build_plan` parses and validates the recipe's command line and
  :func:`format_plan` prints it as shell assignments, so the script can ``eval`` a tested plan;
- the parsers of the ``diskutil``/``hdiutil`` plist output the script saves: :func:`parse_imageinfo`
  (``hdiutil imageinfo -plist``: the image class to attach with), :func:`parse_attach_entities`
  (``hdiutil attach -nomount -plist``: the whole disk, the APFS container, the volumes and their
  mount points), :func:`parse_apfs_list` (``diskutil apfs list -plist``: the container UUID and
  every volume's device, UUID, name and roles) and :func:`parse_volume_info`
  (``diskutil info -plist``: the volume UUID, its volume group UUID, its mount point, sealed);
- sizes and free space: :func:`parse_size` (the ``--size`` argument, hdiutil syntax) and
  :func:`parse_df_k` (``df -k`` output, used and available bytes);
- the UUID JSON: :func:`build_uuid_report` and :func:`write_uuid_report`, with the container,
  System, Data, Preboot and VM volume UUIDs, the volume group UUID the device tree needs, and the
  preboot group UUID (the group UUID when grouped, else the Data volume's);
- the privileged steps: :func:`privileged_commands` prints, for the author, the exact ``chown``
  commands of the account's owners manifest (the recipe runs as the user who attached the image)
  and the volume-group bind, which ``diskutil`` refuses on an unsealed restore System volume.

Command line::

    python -m tools.rootimage.apfsdisk plan [the recipe's arguments]
    python -m tools.rootimage.apfsdisk image-class IMAGE
    python -m tools.rootimage.apfsdisk attach-info [--prefix P] PLIST
    python -m tools.rootimage.apfsdisk apfs-snapshot --container DISK [--json FILE]
    python -m tools.rootimage.apfsdisk mount-point DISK
    python -m tools.rootimage.apfsdisk volume-uuid DISK
    python -m tools.rootimage.apfsdisk uuids --snapshot FILE --image FILE --size-bytes N \
        --os DMG --cryptex DMG [--json FILE]
    python -m tools.rootimage.apfsdisk df --path DIR
    python -m tools.rootimage.apfsdisk print-privileged --manifest FILE \
        --system-index N --data-index N [--no-vgadd] [--cryptex-copy SRC DST]

``plan`` prints one ``KEY=value`` line per assignment (paths shell-quoted), for the script to
``eval``: ``OS``, ``CRYPTEX``, ``OUT``, ``SIZE``, ``SIZE_BYTES``, ``ACCOUNT``,
``LOGINWINDOW_PLIST``, ``JSON``, ``WORK``, ``MIN_FREE_GIB``, ``PRINT_PRIVILEGED`` (0 or 1).
Usage and argument errors print ``error: ...`` on stderr and exit 2; a failing tool exits 1.

``attach-info`` prints shell assignments of one attach: ``WHOLE`` (the image's whole disk, for
``hdiutil detach``), ``CONTAINER`` (the main APFS container, for ``diskutil apfs``),
``CONTAINERS`` (all of them, space-separated, in the plist's order), ``VOLUMES`` (the volume
devices, space-separated) and ``MOUNT_<device>`` (the bare identifier, e.g. ``MOUNT_disk19s1``)
for every volume already mounted; with ``--prefix P`` every name is prefixed.  An image may hold
two containers -- a small iSC one holding only xART, and the main one with System, Data, Preboot
and VM -- and ``CONTAINER`` is then the one the most volumes attach to, the first in the plist on
a tie.

``apfs-snapshot`` prints the same shape for one container (``container``, ``container_uuid``,
``volumes``, and ``sys_dev``/``data_dev``/``preboot_dev``/``vm_dev`` with their ``*_index``), and
with ``--json`` writes the full parsed snapshot.  ``uuids`` reads that snapshot, writes the UUID
JSON and prints the volume list with roles and UUIDs.  ``df`` prints the used and available bytes
of the filesystem holding a path, two integers on one line.  ``volume-uuid`` prints one volume's
UUID from ``diskutil info -plist``, through a runner injectable in tests.
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import re
import shlex
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

from tools.rootimage.account import AccountError
from tools.rootimage.account import parse_config as parse_account_config

# The content hints of an hdiutil attach plist: the APFS container scheme and an APFS volume.
APFS_CONTAINER_HINT = "EF57347C-0000-11AA-AA11-00306543ECAC"
APFS_VOLUME_HINT = "41504653-0000-11AA-AA11-00306543ECAC"

# The role names of "diskutil apfs list" to the role letters of "diskutil apfs addVolume -role".
ROLE_LETTERS = {
    "System": "S",
    "Data": "D",
    "Preboot": "B",
    "VM": "V",
    "Recovery": "R",
    "Update": "I",
    "xART": "X",
    "Hardware": "H",
    "Enterprise": "E",
    "ProcessorTrace": "T",
}

# The roles the recipe looks for, by letter: System, Data, Preboot, VM.
WANTED_ROLES = ("S", "D", "B", "V")

DEFAULT_MIN_FREE_GIB = 15

# hdiutil size suffixes: b is 512-byte blocks, k/m/g/t are 1024-based, none is bytes.
SIZE_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([bkmgt]?)\s*$", re.IGNORECASE)
SIZE_SUFFIXES = {"": 1, "b": 512, "k": 1024, "m": 1024**2, "g": 1024**3, "t": 1024**4}

GIB = 1024**3


class PlanError(Exception):
    """An argument of the recipe is invalid."""


class ToolError(Exception):
    """An external tool (hdiutil, diskutil) failed."""


@dataclass
class ImageInfo:
    """The parsed ``hdiutil imageinfo -plist`` of one image."""

    class_name: str
    format: str
    partition_scheme: str
    partition_hint: str | None
    total_bytes: int
    sector_count: int
    block_size: int


@dataclass
class AttachVolume:
    """One mountable entity of an ``hdiutil attach -plist``."""

    device: str
    mount_point: str | None


@dataclass
class AttachInfo:
    """The parsed ``hdiutil attach -nomount -plist`` of one attached image."""

    whole_disk: str
    container: str
    containers: list[str] = field(default_factory=list)
    volumes: list[AttachVolume] = field(default_factory=list)


@dataclass
class ApfsVolume:
    """One volume of ``diskutil apfs list -plist``."""

    device: str
    uuid: str
    name: str
    roles: list[str]

    @property
    def role(self) -> str | None:
        """The volume's first role as a letter (S, D, B, ...), None when it has none."""
        for name in self.roles:
            if name in ROLE_LETTERS:
                return ROLE_LETTERS[name]
        return None


@dataclass
class ApfsContainer:
    """One container of ``diskutil apfs list -plist``."""

    device: str
    uuid: str
    volumes: list[ApfsVolume] = field(default_factory=list)


@dataclass
class VolumeDetails:
    """The parsed ``diskutil info -plist /dev/diskX`` of one volume."""

    device: str
    uuid: str
    name: str
    mount_point: str | None
    sealed: bool
    volume_group_uuid: str | None


@dataclass
class Plan:
    """The recipe's validated command line."""

    out: Path
    print_privileged: bool = False
    os: Path | None = None
    cryptex: Path | None = None
    size_text: str = ""
    size_bytes: int = 0
    account: Path | None = None
    loginwindow_plist: Path | None = None
    json: Path | None = None
    work: Path | None = None
    min_free_gib: int = DEFAULT_MIN_FREE_GIB


def parse_size(text: str) -> int:
    """Parse a ``--size`` argument in hdiutil syntax into bytes.

    A plain number is bytes; a ``b`` suffix is 512-byte blocks and ``k``/``m``/``g``/``t`` are
    1024-based (``64g`` is 68719476736).  Anything else is an error naming the value.
    """
    match = SIZE_RE.match(text)
    if match is None:
        raise PlanError(f"size {text!r} is not a number with an optional b/k/m/g/t suffix")
    value, suffix = match.group(1), match.group(2).lower()
    size = int(round(float(value) * SIZE_SUFFIXES[suffix]))
    if size <= 0:
        raise PlanError(f"size {text!r} is not positive")
    return size


def parse_df_k(text: str) -> tuple[int, int]:
    """Parse ``df -k`` output into (used bytes, available bytes).

    The last statistics line is used, whether the device name shares it (short names) or stands
    on its own line above it (long names).
    """
    lines = [line for line in text.splitlines() if line.strip()]
    for line in reversed(lines[1:] if len(lines) > 1 else lines):
        fields = line.split()
        if not fields:
            continue
        if fields[0].isdigit():
            total, used, avail = fields[0], fields[1], fields[2]
        elif len(fields) > 3 and fields[1].isdigit():
            total, used, avail = fields[1], fields[2], fields[3]
        else:
            continue
        if int(total) <= 0:
            continue
        return int(used) * 1024, int(avail) * 1024
    raise PlanError("df -k output has no statistics line")


def _load_plist(data: bytes) -> dict:
    try:
        value = plistlib.loads(data)
    except plistlib.InvalidFileException as error:
        raise ToolError(f"not a plist: {error}") from None
    if not isinstance(value, dict):
        raise ToolError("the plist is not a dict")
    return value


def parse_imageinfo(data: bytes) -> ImageInfo:
    """Parse ``hdiutil imageinfo -plist`` output into an :class:`ImageInfo`.

    The image class (``Class Name``, e.g. ``CRawDiskImage`` for the raw decrypted images of the
    restore) is what ``hdiutil attach -imagekey diskimage-class=...`` takes.
    """
    plist = _load_plist(data)
    class_name = plist.get("Class Name")
    if not isinstance(class_name, str) or not class_name:
        raise ToolError("imageinfo has no Class Name")
    partitions = plist.get("partitions")
    partitions = partitions if isinstance(partitions, dict) else {}
    entries = partitions.get("partitions")
    entries = entries if isinstance(entries, list) else []
    hint = None
    if entries and isinstance(entries[0], dict):
        hint = entries[0].get("partition-hint")
    size = plist.get("Size Information")
    size = size if isinstance(size, dict) else {}
    total_bytes = size.get("Total Bytes")
    sector_count = size.get("Sector Count")
    if not isinstance(total_bytes, int) or not isinstance(sector_count, int):
        raise ToolError("imageinfo has no Size Information")
    block_size = partitions.get("block-size")
    return ImageInfo(
        class_name=class_name,
        format=str(plist.get("Format", "")),
        partition_scheme=str(partitions.get("partition-scheme", "")),
        partition_hint=hint if isinstance(hint, str) else None,
        total_bytes=total_bytes,
        sector_count=sector_count,
        block_size=block_size if isinstance(block_size, int) else 0,
    )


def _is_whole_disk_hint(hint: object) -> bool:
    """Whether an attach entity's content hint is a whole disk (a scheme, or none at all)."""
    if hint is None:
        return True
    text = str(hint)
    return "partition_scheme" in text or text.startswith(("FDisk", "Apple_"))


def _main_container(containers: list[str], volumes: list[AttachVolume]) -> str:
    """The container the most volumes attach to, the first in the plist on a tie.

    A volume's device is its container's with an ``s`` and an index appended (``/dev/disk19s1``
    belongs to ``/dev/disk19``), so a container's volumes are the ones whose device starts with
    its device plus ``s``.
    """
    best = 0
    best_count = -1
    for index, container in enumerate(containers):
        count = sum(1 for volume in volumes if volume.device.startswith(container + "s"))
        if count > best_count:
            best, best_count = index, count
    return containers[best]


def parse_attach_entities(data: bytes) -> AttachInfo:
    """Parse ``hdiutil attach -nomount -plist`` output into an :class:`AttachInfo`.

    The APFS containers are the entities whose content hint is the APFS container scheme; the
    whole disk (what ``hdiutil detach`` takes) is the entity with a partition-scheme hint or no
    hint at all; the mountable volumes are the entities with the APFS volume hint.  An image may
    hold two containers -- a small iSC one with only xART, the main one with the System, Data,
    Preboot and VM volumes -- so ``container`` is the one the most volumes attach to, the first
    in the plist on a tie, and ``containers`` keeps them all in the plist's order.
    """
    plist = _load_plist(data)
    entities = plist.get("system-entities")
    if not isinstance(entities, list) or not entities:
        raise ToolError("the attach plist has no system-entities")
    containers: list[str] = []
    whole = ""
    volumes: list[AttachVolume] = []
    for entity in entities:
        if not isinstance(entity, dict):
            continue
        device = entity.get("dev-entry")
        hint = entity.get("content-hint")
        if not isinstance(device, str):
            continue
        if isinstance(hint, str) and hint.startswith(APFS_CONTAINER_HINT):
            containers.append(device)
        elif isinstance(hint, str) and hint.startswith(APFS_VOLUME_HINT):
            mount = entity.get("mount-point")
            volumes.append(AttachVolume(device, mount if isinstance(mount, str) else None))
        elif whole == "" and _is_whole_disk_hint(hint):
            whole = device
    if not containers:
        raise ToolError("the attach plist has no APFS container entity")
    container = _main_container(containers, volumes)
    if not whole:
        whole = container
    return AttachInfo(whole_disk=whole, container=container, containers=containers, volumes=volumes)


def parse_apfs_list(data: bytes) -> list[ApfsContainer]:
    """Parse ``diskutil apfs list -plist`` output into a list of :class:`ApfsContainer`."""
    plist = _load_plist(data)
    containers = plist.get("Containers")
    if not isinstance(containers, list):
        raise ToolError("the apfs list plist has no Containers")
    result: list[ApfsContainer] = []
    for entry in containers:
        if not isinstance(entry, dict):
            continue
        device = entry.get("ContainerReference")
        uuid = entry.get("APFSContainerUUID")
        if not isinstance(device, str) or not isinstance(uuid, str):
            continue
        volumes: list[ApfsVolume] = []
        raw_volumes = entry.get("Volumes")
        if isinstance(raw_volumes, list):
            for volume in raw_volumes:
                if not isinstance(volume, dict):
                    continue
                vol_device = volume.get("DeviceIdentifier")
                vol_uuid = volume.get("APFSVolumeUUID")
                name = volume.get("Name")
                roles = volume.get("Roles")
                if not isinstance(vol_device, str) or not isinstance(vol_uuid, str):
                    continue
                volumes.append(
                    ApfsVolume(
                        device=vol_device,
                        uuid=vol_uuid,
                        name=name if isinstance(name, str) else "",
                        roles=[str(role) for role in roles] if isinstance(roles, list) else [],
                    )
                )
        result.append(ApfsContainer(device=device, uuid=uuid, volumes=volumes))
    return result


def parse_volume_info(data: bytes) -> VolumeDetails:
    """Parse ``diskutil info -plist /dev/diskX`` output into a :class:`VolumeDetails`."""
    plist = _load_plist(data)
    device = plist.get("DeviceIdentifier")
    uuid = plist.get("VolumeUUID", plist.get("DiskUUID"))
    if not isinstance(device, str) or not isinstance(uuid, str):
        raise ToolError("the volume info plist has no DeviceIdentifier/VolumeUUID")
    mount = plist.get("MountPoint")
    if not isinstance(mount, str) or mount == "Not Mounted":
        mount = None
    group = plist.get("APFSVolumeGroupID")
    sealed = plist.get("Sealed")
    return VolumeDetails(
        device=device,
        uuid=uuid,
        name=plist.get("Name") if isinstance(plist.get("Name"), str) else "",
        mount_point=mount,
        sealed=sealed == "Yes",
        volume_group_uuid=group if isinstance(group, str) else None,
    )


def _run(command: list[str]) -> bytes:
    """Run a tool and return its stdout, or raise :class:`ToolError` with its stderr."""
    result = subprocess.run(command, capture_output=True)
    if result.returncode != 0:
        message = result.stderr.decode("utf-8", errors="replace").strip()
        raise ToolError(f"{' '.join(command)}: {message or 'failed'}")
    return result.stdout


def volume_uuid(device: str, runner: Callable[[list[str]], bytes] | None = None) -> str:
    """Return one volume's UUID, from ``diskutil info -plist /dev/DISK``.

    ``device`` is the bare identifier (``disk21s2``), as the recipe's ``*_dev`` variables hold it.
    ``runner`` is the subprocess call returning the plist's bytes (default :func:`_run`), so tests
    inject a fake and no real ``diskutil`` runs.
    """
    run = _run if runner is None else runner
    return parse_volume_info(run(["diskutil", "info", "-plist", f"/dev/{device}"])).uuid


def _quoted(value: object) -> str:
    """A value as a shell assignment operand (empty and None become '')."""
    if value is None or value == "":
        return "''"
    return shlex.quote(str(value))


def build_plan(argv: list[str]) -> Plan:
    """Parse and validate the recipe's command line into a :class:`Plan`.

    In build mode ``--os``, ``--cryptex``, ``--out`` and ``--size`` are required; ``--out`` must
    not exist (the recipe never overwrites an image), ``--size`` must be at least the OS image's
    size, and an ``--account`` with ``autologin=yes`` requires ``--loginwindow-plist``.  In
    ``--print-privileged`` mode only ``--out`` is required.  Every problem raises
    :class:`PlanError` naming the argument.
    """
    parser = argparse.ArgumentParser(
        prog="scripts/mkapfs-macos.sh",
        description="Build Apple's whole macOS system as a sparse APFS disk, by clone.",
    )
    parser.add_argument(
        "--os", type=Path, metavar="DMG", help="the decrypted OS image (APFS container)"
    )
    parser.add_argument(
        "--cryptex", type=Path, metavar="DMG", help="the decrypted OS (SystemOS) cryptex image"
    )
    parser.add_argument(
        "--out", type=Path, metavar="FILE", help="the image to write; must not exist"
    )
    parser.add_argument(
        "--size", metavar="SIZE", help="the new image's size, hdiutil syntax (e.g. 64g)"
    )
    parser.add_argument(
        "--account", type=Path, metavar="CONF", help="a tools.rootimage.account config file"
    )
    parser.add_argument(
        "--loginwindow-plist",
        type=Path,
        metavar="PLIST",
        help="the loginwindow plist to merge autologin into",
    )
    parser.add_argument("--json", type=Path, metavar="FILE", help="where to write the UUID JSON")
    parser.add_argument(
        "--work", type=Path, metavar="DIR", help="scratch directory (default: OUT.work)"
    )
    parser.add_argument(
        "--min-free-gib",
        type=int,
        default=DEFAULT_MIN_FREE_GIB,
        metavar="N",
        help=f"minimum free GiB on the output's filesystem (default {DEFAULT_MIN_FREE_GIB})",
    )
    parser.add_argument(
        "--print-privileged",
        action="store_true",
        help="print the exact privileged commands for the author and exit",
    )
    args = parser.parse_args(argv)

    if args.out is None:
        raise PlanError("--out is required")
    if args.print_privileged:
        return Plan(out=args.out, print_privileged=True, work=args.work)
    if args.os is None:
        raise PlanError("--os is required")
    if args.cryptex is None:
        raise PlanError("--cryptex is required")
    if args.size is None:
        raise PlanError("--size is required")
    for option, path in (("--os", args.os), ("--cryptex", args.cryptex)):
        if not path.is_file():
            raise PlanError(f"{option} {path}: no such image file")
        if not os.access(path, os.R_OK):
            raise PlanError(f"{option} {path}: not readable")
    if args.out.exists():
        raise PlanError(f"{args.out}: exists already; this recipe never overwrites an image")
    size_bytes = parse_size(args.size)
    os_size = args.os.stat().st_size
    if size_bytes < os_size:
        raise PlanError(
            f"--size {args.size} ({size_bytes} B) is smaller than the OS image "
            f"{args.os} ({os_size} B)"
        )
    if args.account is not None and not args.account.is_file():
        raise PlanError(f"--account {args.account}: no such file")
    if args.account is not None:
        try:
            config = parse_account_config(args.account)
        except AccountError as error:
            raise PlanError(str(error)) from None
        if config.autologin and args.loginwindow_plist is None:
            raise PlanError("--loginwindow-plist is required when the account has autologin=yes")
    if args.loginwindow_plist is not None:
        if args.account is None:
            raise PlanError("--loginwindow-plist is only used together with --account")
        if not args.loginwindow_plist.is_file():
            raise PlanError(f"--loginwindow-plist {args.loginwindow_plist}: no such file")
    if args.min_free_gib < 0:
        raise PlanError(f"--min-free-gib {args.min_free_gib} is negative")
    work = args.work if args.work is not None else Path(str(args.out) + ".work")
    return Plan(
        out=args.out,
        os=args.os,
        cryptex=args.cryptex,
        size_text=args.size,
        size_bytes=size_bytes,
        account=args.account,
        loginwindow_plist=args.loginwindow_plist,
        json=args.json,
        work=work,
        min_free_gib=args.min_free_gib,
    )


def format_plan(plan: Plan) -> str:
    """Format a :class:`Plan` as shell assignments, one per line, for the script to ``eval``."""
    return (
        "\n".join(
            [
                f"OS={_quoted(plan.os)}",
                f"CRYPTEX={_quoted(plan.cryptex)}",
                f"OUT={_quoted(plan.out)}",
                f"SIZE={_quoted(plan.size_text)}",
                f"SIZE_BYTES={plan.size_bytes}",
                f"ACCOUNT={_quoted(plan.account)}",
                f"LOGINWINDOW_PLIST={_quoted(plan.loginwindow_plist)}",
                f"JSON={_quoted(plan.json)}",
                f"WORK={_quoted(plan.work)}",
                f"MIN_FREE_GIB={plan.min_free_gib}",
                f"PRINT_PRIVILEGED={1 if plan.print_privileged else 0}",
            ]
        )
        + "\n"
    )


def format_attach(info: AttachInfo, prefix: str = "") -> str:
    """Format an :class:`AttachInfo` as shell assignments (``WHOLE``, ``CONTAINER``, ...)."""
    lines = [
        f"{prefix}WHOLE={_quoted(info.whole_disk)}",
        f"{prefix}CONTAINER={_quoted(info.container)}",
        f"{prefix}CONTAINERS={_quoted(' '.join(info.containers))}",
        f"{prefix}VOLUMES={_quoted(' '.join(volume.device for volume in info.volumes))}",
    ]
    for volume in info.volumes:
        # the mount-point variable name uses the bare device identifier (disk19s1), so the script
        # can reach it as ${prefix}MOUNT_$device
        lines.append(
            f"{prefix}MOUNT_{volume.device.removeprefix('/dev/')}={_quoted(volume.mount_point)}"
        )
    return "\n".join(lines) + "\n"


def build_snapshot(container_device: str) -> dict:
    """Run ``diskutil apfs list`` and ``diskutil info`` for one container into a snapshot dict.

    The snapshot is ``{"container": {"device", "uuid"}, "volumes": [...]}`` with one entry per
    volume: its index in the container, device, UUID, name, role names, role letter, sealed flag,
    volume group UUID and mount point.
    """
    containers = parse_apfs_list(_run(["diskutil", "apfs", "list", container_device, "-plist"]))
    container = next((c for c in containers if c.device == container_device), None)
    if container is None:
        if containers:
            container = containers[0]
        else:
            raise ToolError(f"diskutil apfs list {container_device}: no container")
    volumes: list[dict] = []
    for index, volume in enumerate(container.volumes):
        details = parse_volume_info(_run(["diskutil", "info", "-plist", f"/dev/{volume.device}"]))
        volumes.append(
            {
                "index": index,
                "device": volume.device,
                "uuid": volume.uuid,
                "name": volume.name or details.name,
                "roles": volume.roles,
                "role": volume.role,
                "sealed": details.sealed,
                "volume_group_uuid": details.volume_group_uuid,
                "mount_point": details.mount_point,
            }
        )
    return {"container": {"device": container.device, "uuid": container.uuid}, "volumes": volumes}


def system_volume(volumes: list[dict]) -> dict | None:
    """The container's System volume: the one with role S, else the first volume.

    The restore image's System volume carries role S; a synthetic image's only volume may carry
    none, and it is then the one Apple's container was cloned with.
    """
    for volume in volumes:
        if volume.get("role") == "S":
            return volume
    return volumes[0] if volumes else None


def format_snapshot(snapshot: dict) -> str:
    """Format a snapshot as shell assignments (``snap_container``, ``sys_dev``, ...).

    ``grouped`` is 1 when the System and Data volumes share a volume group, with its UUID in
    ``group_uuid``; the ``*_dev``/``*_index`` pairs give each wanted role's volume.
    """
    volumes = snapshot["volumes"]
    by_role = {volume.get("role"): volume for volume in volumes}
    system = system_volume(volumes)
    data = by_role.get("D")
    grouped = bool(
        system
        and data
        and system.get("volume_group_uuid")
        and system["volume_group_uuid"] == data.get("volume_group_uuid")
    )
    group_uuid = system.get("volume_group_uuid") if grouped else None
    lines = [
        f"snap_container={_quoted(snapshot['container']['device'])}",
        f"snap_container_uuid={_quoted(snapshot['container']['uuid'])}",
        f"snap_volumes={_quoted(' '.join(volume['device'] for volume in volumes))}",
        f"grouped={1 if grouped else 0}",
        f"group_uuid={_quoted(group_uuid)}",
    ]
    for letter, name in (("S", "sys"), ("D", "data"), ("B", "preboot"), ("V", "vm")):
        volume = system if letter == "S" else by_role.get(letter)
        if volume is None:
            lines.append(f"{name}_dev=''")
            lines.append(f"{name}_index=-1")
        else:
            lines.append(f"{name}_dev={_quoted(volume['device'])}")
            lines.append(f"{name}_index={volume['index']}")
    return "\n".join(lines) + "\n"


def build_uuid_report(
    *,
    image: Path,
    size_bytes: int,
    os_image: Path,
    cryptex_image: Path,
    snapshot: dict,
) -> dict:
    """Build the UUID JSON of one built image from its apfs snapshot.

    The report carries the container UUID, the System/Data/Preboot/VM volume UUIDs and the volume
    group UUID (the System and Data volumes' shared group, ``null`` when they are not grouped),
    plus a per-volume detail list with device, name, roles, sealed flag and mount point.
    ``preboot_group_uuid`` names the preboot group directory the recipe makes on Preboot and
    libignition opens as ``/System/Volumes/Preboot/<boot-uuid>/``: the volume group UUID when
    System and Data are grouped, else the Data volume's UUID (``null`` when there is no Data
    volume), the UUID a group created from that Data volume takes.
    """
    volumes = snapshot["volumes"]
    by_role = {volume.get("role"): volume for volume in volumes}
    system = system_volume(volumes)
    data = by_role.get("D")

    def uuid_of(letter: str) -> str | None:
        volume = system if letter == "S" else by_role.get(letter)
        return volume["uuid"] if volume else None

    group_uuid = None
    grouped = False
    note = ""
    if system and data:
        if system.get("volume_group_uuid") and system["volume_group_uuid"] == data.get(
            "volume_group_uuid"
        ):
            group_uuid = system["volume_group_uuid"]
            grouped = True
            note = "System and Data share this volume group"
        else:
            note = (
                "System and Data are not in a volume group: diskutil refused -groupWith on the "
                "unsealed restore System volume; bind the group with the privileged vgadd printed "
                "by scripts/mkapfs-macos.sh --print-privileged (AppleAPFSUserClient selector 41)"
            )
    preboot_group_uuid = group_uuid if grouped else (data["uuid"] if data else None)
    report = {
        "image": str(image),
        "size_bytes": size_bytes,
        "os_image": str(os_image),
        "cryptex_image": str(cryptex_image),
        "container": snapshot["container"],
        "container_uuid": snapshot["container"]["uuid"],
        "system_uuid": uuid_of("S"),
        "data_uuid": uuid_of("D"),
        "preboot_uuid": uuid_of("B"),
        "vm_uuid": uuid_of("V"),
        "volume_group_uuid": group_uuid,
        "volume_group": {"uuid": group_uuid, "grouped": grouped, "note": note},
        "preboot_group_uuid": preboot_group_uuid,
        "volumes": [
            {
                "index": volume["index"],
                "role": volume.get("role"),
                "roles": volume.get("roles", []),
                "device": volume["device"],
                "uuid": volume["uuid"],
                "name": volume.get("name", ""),
                "sealed": volume.get("sealed", False),
                "mount_point": volume.get("mount_point"),
            }
            for volume in volumes
        ],
    }
    return report


def write_uuid_report(path: Path, report: dict) -> None:
    """Write the UUID JSON to ``path`` (UTF-8, two-space indent, one trailing newline)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


def format_summary(report: dict) -> str:
    """Format the UUID report's summary: the container, one line per volume, the volume group
    and the preboot group directory UUID."""
    lines = [
        f"container {report['container']['device']} uuid {report['container_uuid']}",
    ]
    for volume in report["volumes"]:
        roles = ",".join(volume["roles"]) or "no role"
        sealed = "sealed" if volume["sealed"] else "not sealed"
        mount = volume["mount_point"] or "not mounted"
        lines.append(
            f"volume {volume['index']} {volume['device']} role {volume['role'] or '-'} ({roles}) "
            f"uuid {volume['uuid']} name {volume['name']!r} {sealed} {mount}"
        )
    group = report["volume_group"]
    if group["grouped"]:
        lines.append(f"volume group {group['uuid']} ({group['note']})")
    else:
        lines.append(f"volume group: none ({group['note']})")
    lines.append(f"preboot group directory: {report['preboot_group_uuid'] or 'none'}")
    return "\n".join(lines) + "\n"


def privileged_commands(
    manifest_text: str,
    *,
    system_index: int,
    data_index: int,
    include_vgadd: bool = True,
    cryptex_copy: tuple[str, str] | None = None,
) -> str:
    """Format the privileged steps of a finished build, as a script for the author.

    ``manifest_text`` is a ``tools.rootimage.account`` owners manifest (``GUESTPATH<TAB>UID<TAB>
    GID<TAB>MODE`` per line): the recipe writes the account's files as the attaching user, so their
    owners on the Data volume need root.  Each line becomes a ``sudo chown`` of ``$DATA`` plus the
    guest path.  With ``include_vgadd``, the volume-group bind is printed too: the restore image's
    System volume is not sealed, so ``diskutil apfs addVolume -groupWith`` is refused, and the
    group is bound through AppleAPFSUserClient selector 41 (``vgadd``), which needs a tool built
    for it and root.  With ``cryptex_copy`` (source mount, destination directory), the cryptex
    re-unpack with ``ditto`` as root is printed as well: the cryptex's files carry SF_RESTRICTED,
    which only root can set, so as a plain user the recipe fell back to ``cp -R`` and lost the
    decmpfs compression.
    """
    lines = [
        "# Privileged steps of scripts/mkapfs-macos.sh, for the author to run as root.",
        "# Attach the built image and mount its Data volume first, e.g.:",
        "#   hdiutil attach -nomount -plist BASE.img > attach.plist   # CONTAINER/whole from it",
        "#   diskutil mount <data volume device>             # DATA=/Volumes/<Data name>",
        "# Then:",
        "DATA=${DATA:?set DATA to the mounted Data volume}"
        " CONT=${CONT:?set CONT to the APFS container device}",
        "",
        "# 1. the account files' owners on the Data volume (the recipe runs as a plain user):",
    ]
    for raw in manifest_text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split("\t")
        if len(parts) != 4:
            raise PlanError(f"manifest line is not GUESTPATH<TAB>UID<TAB>GID<TAB>MODE: {raw!r}")
        guest, uid, gid, _mode = parts
        lines.append(f'sudo chown {uid}:{gid} "$DATA{guest}"')
    if include_vgadd:
        lines += [
            "",
            "# 2. bind System and Data into one volume group (AppleAPFSUserClient",
            "#    selector 41), which diskutil refuses on the unsealed restore System",
            "#    volume.  Needs a tool built for the selector, run as root, e.g.",
            "#    Project Malum's apfs_grow:",
            "#    Upstream: ProjectMalum fbeba67 malum-xlate/apfs_grow.c (MIT)",
            f'sudo "${{APFS_GROW:?the vgadd tool}}" vgadd "$CONT" {system_index} {data_index}',
        ]
    if cryptex_copy is not None:
        source, destination = cryptex_copy
        lines += [
            "",
            "# 3. optional: redo the cryptex unpack with ditto as root, to keep the decmpfs",
            "#    compression (as a plain user ditto cannot set the cryptex's SF_RESTRICTED",
            "#    flags and the recipe fell back to cp -R):",
            f'sudo rm -rf "$PREBOOT/{destination}"',
            f'sudo ditto "$CRYPT_MOUNT" "$PREBOOT/{destination}"',
            f"# with CRYPT_MOUNT={source} and PREBOOT the mounted Preboot volume",
        ]
    return "\n".join(lines) + "\n"


def _cmd_image_class(args: argparse.Namespace) -> int:
    info = parse_imageinfo(_run(["hdiutil", "imageinfo", "-plist", str(args.image)]))
    print(info.class_name)
    return 0


def _cmd_attach_info(args: argparse.Namespace) -> int:
    data = sys.stdin.buffer.read() if args.plist == "-" else Path(args.plist).read_bytes()
    sys.stdout.write(format_attach(parse_attach_entities(data), args.prefix))
    return 0


def _cmd_apfs_snapshot(args: argparse.Namespace) -> int:
    snapshot = build_snapshot(args.container)
    sys.stdout.write(format_snapshot(snapshot))
    if args.json is not None:
        Path(args.json).write_text(json.dumps(snapshot, indent=2) + "\n", encoding="utf-8")
    return 0


def _cmd_mount_point(args: argparse.Namespace) -> int:
    details = parse_volume_info(_run(["diskutil", "info", "-plist", f"/dev/{args.device}"]))
    if details.mount_point:
        print(details.mount_point)
    return 0


def _cmd_volume_uuid(args: argparse.Namespace) -> int:
    print(volume_uuid(args.device))
    return 0


def _cmd_uuids(args: argparse.Namespace) -> int:
    snapshot = json.loads(Path(args.snapshot).read_text(encoding="utf-8"))
    report = build_uuid_report(
        image=args.image,
        size_bytes=args.size_bytes,
        os_image=args.os,
        cryptex_image=args.cryptex,
        snapshot=snapshot,
    )
    if args.json is not None:
        write_uuid_report(args.json, report)
    sys.stdout.write(format_summary(report))
    return 0


def _cmd_df(args: argparse.Namespace) -> int:
    used, avail = parse_df_k(
        subprocess.run(
            ["df", "-k", str(args.path)], capture_output=True, text=True, check=True
        ).stdout
    )
    print(used, avail)
    return 0


def _cmd_print_privileged(args: argparse.Namespace) -> int:
    manifest = Path(args.manifest).read_text(encoding="utf-8")
    sys.stdout.write(
        privileged_commands(
            manifest,
            system_index=args.system_index,
            data_index=args.data_index,
            include_vgadd=not args.no_vgadd,
            cryptex_copy=tuple(args.cryptex_copy) if args.cryptex_copy else None,
        )
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    # "plan" takes the recipe's own arguments, options included, so it is handled before the
    # subcommand parser (argparse's REMAINDER does not keep leading options).
    if argv and argv[0] == "plan":
        rest = argv[1:]
        if rest and rest[0] == "--":
            rest = rest[1:]
        try:
            sys.stdout.write(format_plan(build_plan(rest)))
            return 0
        except PlanError as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.apfsdisk",
        description="The testable parts of scripts/mkapfs-macos.sh (the APFS disk recipe).",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    image_class = sub.add_parser("image-class", help="print an image's hdiutil image class")
    image_class.add_argument("image", type=Path)
    image_class.set_defaults(func=_cmd_image_class)

    attach_info = sub.add_parser("attach-info", help="parse a saved hdiutil attach plist")
    attach_info.add_argument("plist", help="the plist file, or - for stdin")
    attach_info.add_argument("--prefix", default="", help="prefix the assignment names")
    attach_info.set_defaults(func=_cmd_attach_info)

    snapshot = sub.add_parser("apfs-snapshot", help="run diskutil apfs list for one container")
    snapshot.add_argument("--container", required=True, metavar="DISK")
    snapshot.add_argument("--json", type=Path, metavar="FILE")
    snapshot.set_defaults(func=_cmd_apfs_snapshot)

    mount_point = sub.add_parser("mount-point", help="print a volume's mount point, if mounted")
    mount_point.add_argument("device", metavar="DISK")
    mount_point.set_defaults(func=_cmd_mount_point)

    volume_uuid_cmd = sub.add_parser(
        "volume-uuid", help="print a volume's UUID (diskutil info -plist /dev/DISK)"
    )
    volume_uuid_cmd.add_argument("device", metavar="DISK")
    volume_uuid_cmd.set_defaults(func=_cmd_volume_uuid)

    uuids = sub.add_parser("uuids", help="build the UUID JSON from an apfs snapshot")
    uuids.add_argument("--snapshot", required=True, type=Path, metavar="FILE")
    uuids.add_argument("--image", required=True, type=Path)
    uuids.add_argument("--size-bytes", required=True, type=int)
    uuids.add_argument("--os", required=True, type=Path)
    uuids.add_argument("--cryptex", required=True, type=Path)
    uuids.add_argument("--json", type=Path, metavar="FILE")
    uuids.set_defaults(func=_cmd_uuids)

    df = sub.add_parser("df", help="print the used and available bytes of a path's filesystem")
    df.add_argument("--path", required=True, type=Path)
    df.set_defaults(func=_cmd_df)

    privileged = sub.add_parser(
        "print-privileged", help="print the privileged commands for the author"
    )
    privileged.add_argument("--manifest", required=True, type=Path)
    privileged.add_argument("--system-index", required=True, type=int)
    privileged.add_argument("--data-index", required=True, type=int)
    privileged.add_argument("--no-vgadd", action="store_true", help="omit the volume-group bind")
    privileged.add_argument(
        "--cryptex-copy",
        nargs=2,
        metavar=("SRC", "DST"),
        help="the cryptex unpack to redo with ditto as root (source mount, Cryptexes/OS path)",
    )
    privileged.set_defaults(func=_cmd_print_privileged)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except PlanError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    except ToolError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
