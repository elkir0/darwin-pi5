"""Make the two APFS containers of the disk on a Mac, without root and without starting macOS once.

``iSC``: the small container of every Apple silicon Mac, with its volumes xART, Preboot and
Hardware. ``apfs_boot_util`` stops the start without xART, and waits half a minute for each of the
others.

``macOS``: an APFS clone of the image of Apple's System volume, never mounted, with UUIDs of its own
for the container and for System, so that two disks of ours are two disks to macOS; the volumes
Data, Preboot and VM added to it by ``diskutil``; Data filled from Apple's own template (which is on
the System volume), then with the files of the kit and the account; Preboot with the content of the
two cryptexes. Then, the image detached, ``apfs.py`` writes what only root may: owners, flags, roles
and the group of System and Data. ``fsck_apfs`` has the last word.

The lab did all this in five starts of a kernel under QEMU, as root there
(``scripts/apfs-guest-pass.sh``).

Elsewhere than a Mac, or with ``DTV_INSTALL_PORTABLE=1``, the same two containers are written by
``tools.installer.apfswrite`` (a port of Project Malum's writer, MIT) into plain files: the same
volumes, roles and group, the same files, owners and flags; Apple's System volume is copied block by
block into the new container rather than cloned. What macOS's tools would have made is left as it
is on a Mac.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import json
import os
import plistlib
import shutil
import sys
import tempfile
import time
import uuid
from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path, PurePosixPath
from xml.parsers.expat import ExpatError

from tools.installer import apfs, py39  # noqa: F401 -- py39 before the tools
from tools.installer.apfs import BLOCK, SF_RESTRICTED, ImageFile
from tools.installer.apfswrite import read
from tools.installer.apfswrite.write import ContainerWriter, Identity
from tools.installer.common import (
    CHUNK,
    EXIT_CHECK,
    InstallError,
    Progress,
    human,
    make_room,
    need_free,
    run,
    say,
)
from tools.installer.diskimage import Attached
from tools.installer.filetree import Tree
from tools.installer.kernel import DiskIdentity
from tools.installer.media import Media
from tools.installer.offline import OfflineTree

SYSTEM, DATA, PREBOOT, VM = "Macintosh HD", "Macintosh HD - Data", "Preboot", "VM"
ISC_VOLUMES = {
    "xART": apfs.ROLE_XART,
    "iSCPreboot": apfs.ROLE_PREBOOT,
    "Hardware": apfs.ROLE_HARDWARE,
}
ISC_SIZE = 2 << 30  # an APFS container holds one volume for each 512 MiB
SMALLEST = 32 * 10**9
TEMPLATE = "System/Library/Templates/Data"
WALLPAPER = "/System/Library/Desktop Pictures/Mac Blue.heic"
VOLUME_PICTURE = "System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Internal.icns"
CUSTOM_ICON = bytes(8) + b"\x04\0" + bytes(22)  # the Finder flag "has a picture of its own"
GPU_BUNDLES = "/Library/GPUBundles"
BOARD_TYPES = "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/DtvTypes.bundle"
LIBEXEC = "/usr/local/libexec/dtv"

# the identifiers that macOS gives its keyboard layouts (com.apple.HIToolbox)
KEYBOARDS = {
    "us": ("U.S.", 0),
    "abc": ("ABC", 252),
    "french": ("French", 1),
    "british": ("British", 2),
    "german": ("German", 3),
    "swiss-french": ("Swiss French", 18),
    "swiss-german": ("Swiss German", 19),
    "canadian": ("Canadian French - CSA", 80),
}


@dataclass(frozen=True)
class Choices:
    """What the user chose. The password lives here for the time of the step, and in no file."""

    name: str
    full_name: str
    password: str = field(repr=False)
    autologin: bool = False
    hostname: str = "darwin-pi5"
    language: str = "en-US"
    keyboard: str = "us"
    timezone: str = "Etc/UTC"


# ---- iSC ----


def portable() -> bool:
    """Whether our own writer makes the containers: elsewhere than a Mac, or when asked to."""
    return os.environ.get("DTV_INSTALL_PORTABLE") == "1" or sys.platform != "darwin"


def make_isc(out: Path, *, identity: Identity | None = None) -> None:
    """The iSC container in ``out``, by macOS's tools or by ours (``portable()``)."""
    part = out.with_name(out.name + ".part")
    part.unlink(missing_ok=True)
    if portable():
        _make_isc_portable(part, identity)
        part.replace(out)
        return
    with part.open("wb") as handle:
        handle.truncate(ISC_SIZE)
    first, *others = ISC_VOLUMES
    with Attached(part) as disk:
        run(["newfs_apfs", "-v", first, f"/dev/{disk.whole}"], what="newfs_apfs on iSC")
        container = _wait_for_container(disk)
        for name in others:
            _add_volume(container, name)
    with ImageFile(part, writable=True) as container_file:
        for name, role in ISC_VOLUMES.items():
            container_file.volume(name=name).set_role(role)
    check_apfs(part)
    part.replace(out)


def _make_isc_portable(part: Path, identity: Identity | None) -> None:
    """The iSC by our writer: three empty volumes with their roles, in a file of 2 GiB."""
    from tools.installer.apfswrite import isc

    with part.open("w+b") as handle:
        make_room(handle, isc.SIZE)
        isc.write(handle, identity=identity or Identity(now=_now()))


def _copy_used(source: Path, target: object, size: int) -> int:
    """Copy the blocks in use of the container in ``source`` to the start of ``target``; returns the
    first block after them.

    A block that is free stays as it is in ``target``, a hole in a sparse file: on a 64 GB drive
    that is most of the 14 GB of Apple's image. Only what is used is written, and how much is said.
    """
    with source.open("rb") as handle:
        used = read.allocated(handle, source.stat().st_size)
    behind = max((end for _, end in used), default=0)
    if behind > size:
        raise InstallError("the size is less than that of Apple's System volume")
    total = sum(end - start for start, end in used)
    say(f"   Apple's System volume, {human(total)} to copy in {len(used)} runs")
    progress = Progress("copying the System volume", total)
    with source.open("rb") as reader:
        for start, end in used:
            _copy_range(reader, target, start, end - start)
            progress.add(end - start)
    progress.end()
    return behind // BLOCK


def _copy_range(reader: object, target: object, start: int, length: int) -> None:
    """``length`` bytes of ``reader`` from ``start`` to the same place of ``target``: with the
    kernel's copy where Python has it (Linux), through memory otherwise."""
    done = 0
    if hasattr(os, "copy_file_range"):  # Linux: the two files share the blocks where they can
        source, out = reader.fileno(), target.fileno()
        try:
            while done < length:
                at = start + done
                count = os.copy_file_range(source, out, length - done, at, at)
                if not count:
                    break
                done += count
        except OSError:  # not between these two file systems: what is left is read and written
            pass
        if done == length:
            return
    start, length = start + done, length - done
    reader.seek(start)
    left = length
    while left:
        chunk = reader.read(min(CHUNK, left))
        if not chunk:
            raise InstallError("the System volume ended before its size")
        target.seek(start + length - left)
        target.write(chunk)
        left -= len(chunk)


def _wait_for_container(disk: Attached) -> str:
    """``diskutil`` sees a new container a moment after it was made."""
    for _ in range(40):
        try:
            return disk.container()
        except InstallError:
            time.sleep(0.5)
    return disk.container()


def _add_volume(container: str, name: str, role: str = "") -> None:
    command = ["diskutil", "apfs", "addVolume", container, "APFS", name]
    command += ["-role", role] if role else []
    run([*command, "-nomount"], what=f"adding the volume {name}")


def check_apfs(image: Path) -> None:
    """Apple's own check of a container in a file, which repairs nothing."""
    with Attached(image, readonly=True) as disk:
        run(["fsck_apfs", "-n", f"/dev/r{disk.whole}"], what=f"fsck_apfs on {image.name}")


# ---- the container of macOS ----


def make_macos(
    kit: Path,
    media: Media,
    out: Path,
    *,
    size: int,
    choices: Choices,
    launchd_list: Path | None = None,
    identity: Identity | None = None,
    salt: bytes | None = None,
) -> DiskIdentity:
    """Clone, grow, add, fill, detach, write the owners, check. ``out`` appears when it is right.

    ``identity`` (the UUIDs and the date) and ``salt`` (of the account's password) are for the
    portable way only, where the same inputs give the same bytes; on a Mac the tools of macOS and
    the password's own salt make every disk a disk of its own.
    """
    size -= size % BLOCK
    if size < SMALLEST:
        raise InstallError(f"macOS needs {human(SMALLEST)} at least, not {human(size)}")
    if size < media.system.stat().st_size:
        raise InstallError("the size is less than that of Apple's System volume")
    need_free(out.parent, 14 * 10**9, "making macOS's volumes")
    part = out.with_name(out.name + ".part")
    part.unlink(missing_ok=True)
    if portable():
        disk_identity = _make_macos_portable(
            kit,
            media,
            part,
            size=size,
            choices=choices,
            launchd_list=launchd_list,
            identity=identity,
            salt=salt,
        )
        part.replace(out)
        return disk_identity
    say("   Apple's System volume, as a clone")
    run(["cp", "-c", str(media.system), str(part)], what="cloning the System volume")
    part.chmod(0o644)
    os.truncate(part, size)
    with tempfile.TemporaryDirectory(prefix="dpi5-", dir=out.parent) as temporary:
        say("   an identity of its own")
        identity = give_identity(part)
        folder = Path(temporary)
        staged_list = folder / "launchd-list.plist" if launchd_list is not None else None
        with Attached(part) as disk:
            container = disk.container()
            run(["diskutil", "apfs", "resizeContainer", container, "0"], what="growing macOS")
            for name, role in ((DATA, "D"), (PREBOOT, "B"), (VM, "V")):
                _add_volume(container, name, role)
            group = disk.volume_uuid(DATA)
            data = _fill_data(kit, media, disk, folder, choices, staged_list)
            preboot = _fill_preboot(media, disk, folder, group)
        say("   owners, flags and the volume group")
        disk_identity = _write_what_root_writes(part, data, preboot, group, identity)
        say("   fsck_apfs")
        check_apfs(part)
        if launchd_list is not None:
            if staged_list is not None and staged_list.is_file():
                staged_list.replace(launchd_list)
            else:
                launchd_list.unlink(missing_ok=True)
    part.replace(out)
    return disk_identity


def _now() -> int:
    """The date of the files of a volume: given by ``SOURCE_DATE_EPOCH`` when it is set (seconds),
    else the clock. In nanoseconds, as APFS keeps it."""
    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    return (int(epoch) * 10**9) if epoch else time.time_ns()


def _make_macos_portable(
    kit: Path,
    media: Media,
    part: Path,
    *,
    size: int,
    choices: Choices,
    launchd_list: Path | None = None,
    identity: Identity | None = None,
    salt: bytes | None = None,
) -> DiskIdentity:
    """The container of macOS by our writer, in ``part``: what ``make_macos`` asks of macOS's tools,
    written directly.

    Apple's System volume is copied into the start of the file, block by block and only the blocks
    in use, then adopted; Data is filled from Apple's template read through the reader; Preboot
    from the two cryptexes; VM is empty. ``fsck_apfs -n`` has the last word where there is a Mac.
    """
    blocks = size // BLOCK
    with part.open("w+b") as handle, media.system.open("rb") as source:
        # the image stays open for the whole making: the adopted volume and the template are read
        # through it while the container is written
        old = read.Container(source)
        make_room(handle, size)
        behind = _copy_used(media.system, handle, size)
        system_volume = old.volumes[0]
        identity = identity or Identity(now=_now())
        # Data's UUID is the group of System and Data: macOS looks Preboot's folder up by it
        group = identity.volume(DATA)
        own = (str(identity.container).upper(), str(identity.volume(SYSTEM)).upper())
        say("   an identity of its own")
        writer = ContainerWriter(
            handle,
            0,
            blocks,
            first_free=behind,
            xid=old.sb["next_xid"],
            next_oid=old.sb["next_oid"],
            identity=identity,
        )
        writer.adopt(system_volume, group, volume_id=identity.volume(SYSTEM))
        with tempfile.TemporaryDirectory(prefix="dpi5-", dir=part.parent) as temporary:
            folder = Path(temporary)
            staged_list = folder / "launchd-list.plist" if launchd_list is not None else None
            _fill_data_portable(kit, old, writer, folder, choices, staged_list, identity, salt)
            _fill_preboot_portable(media, writer, identity)
            writer.volume(VM, apfs.ROLE_VM, volume_id=identity.volume(VM))
            free = writer.finish()
            say(f"   {human(free * BLOCK)} free of {human(size)}")
            writer.read_back()
            if launchd_list is not None:
                if staged_list is not None and staged_list.is_file():
                    staged_list.replace(launchd_list)
                else:
                    launchd_list.unlink(missing_ok=True)
    if sys.platform == "darwin":
        say("   fsck_apfs")
        check_apfs(part)
    return DiskIdentity(own[1], str(identity.volume(PREBOOT)).upper(), str(group).upper())


def _fill_data_portable(
    kit: Path,
    system: read.Container,
    writer: ContainerWriter,
    folder: Path,
    choices: Choices,
    launchd_list: Path | None,
    identity: Identity,
    salt: bytes | None = None,
) -> None:
    """Data, as ``_fill_data`` fills it on a Mac: Apple's template read from the image, the files
    of the kit, the account and the settings."""
    say("   Data: Apple's template")
    volume = system.volume(name=SYSTEM)
    tree = OfflineTree(now=identity.now, progress=_progress("Data"))
    tree.copy_from((volume, volume.lookup(TEMPLATE)))
    version = plistlib.loads(_read_file(volume, "System/Library/CoreServices/SystemVersion.plist"))
    try:
        picture = _read_file(volume, VOLUME_PICTURE)
    except FileNotFoundError:
        picture = None
    if picture is not None:
        tree.add_file("/.VolumeIcon.icns", picture)
        tree.mark("/", "com.apple.FinderInfo", CUSTOM_ICON)
    if launchd_list is not None:
        make_launchd_list(Path(), kit, launchd_list, read=lambda guest: _read_file(volume, guest))
    say("   Data: the files of the kit and the account")
    add_kit_files(tree, kit)
    # add_kit_files protects what is below the folder of the Metal bundle, not the folder: on a
    # Mac it comes from Apple's template with its flag, here from the reader as the image has it,
    # and verify asks the flag of the folder too whenever the kit has a bundle to put there.
    if (kit / "guest" / GPU_BUNDLES.lstrip("/")).is_dir():
        tree.add_folder(GPU_BUNDLES, flags=SF_RESTRICTED)
    add_account(tree, kit, choices, version, folder, str(identity.volume("generateduid")), salt)
    add_settings(tree, kit, choices)
    tree.write(
        writer, DATA, apfs.ROLE_DATA, volume_id=identity.volume(DATA), group=identity.volume(DATA)
    )


def _fill_preboot_portable(media: Media, writer: ContainerWriter, identity: Identity) -> None:
    """Preboot, as ``_fill_preboot`` fills it on a Mac: the content of the cryptexes, protected.

    The files are copied, each streamed from its image, not pointed at blocks inside the partition
    as Project Malum does: that needs the cryptex's blocks marked used in the new container while
    no extent of Preboot owns all of them, which was not proved sound with ``fsck_apfs`` here.
    """
    tree = OfflineTree(now=identity.now, progress=_progress("Preboot"))
    # macOS names the folder with the Data volume's UUID in upper case, and looks for it so
    tree.add_folder("/" + str(identity.volume(DATA)).upper())
    with contextlib.ExitStack() as stack:  # the images stay open until the volume is written
        for name, image in (("OS", media.system_cryptex), ("App", media.app_cryptex)):
            if image is None:
                continue
            say(f"   Preboot: the cryptex {name}")
            container = read.Container(stack.enter_context(image.open("rb")))
            if len(container.volumes) != 1:
                raise InstallError(f"{image.name}: {len(container.volumes)} volumes, 1 expected")
            tree.add_folder("/Cryptexes")
            tree.copy_from(
                (container.volumes[0], read.ROOT_DIR),
                to=f"/Cryptexes/{name}",
                add_flags=SF_RESTRICTED,
            )
        tree.write(writer, PREBOOT, apfs.ROLE_PREBOOT, volume_id=identity.volume(PREBOOT))


def _read_file(volume: read.Volume, guest: str) -> bytes:
    """A small file of a volume in an image, read whole through the reader."""
    from tools.installer.apfswrite import files

    return files.load(volume, volume.lookup(guest)).contents()


def give_identity(image: Path) -> tuple[str, str]:
    """New UUIDs for the container and for System, before the image is attached the first time.

    Each disk is a clone of Apple's image and had its UUIDs. macOS looks a container up by the first
    and the Pi finds its root by the second: with two disks of ours the start ended in a panic, or
    could take the other's system (after Pectin's 3fe0705b, MIT, for the container).
    """
    own = str(uuid.uuid4()).upper(), str(uuid.uuid4()).upper()
    with ImageFile(image, writable=True) as container:
        container.volume(name=SYSTEM).set_uuid(own[1])
        container.set_uuid(own[0])
    return own


def _write_what_root_writes(
    image: Path,
    data: Mapping[int, apfs.InodeEdit],
    preboot: Mapping[int, apfs.InodeEdit],
    group: str,
    own: tuple[str, str],
) -> DiskIdentity:
    with ImageFile(image, writable=True) as container:
        if (container.uuid, container.volume(name=SYSTEM).uuid) != own:
            raise InstallError("the image has not the identity that it was given")
        found = container.volume(name=DATA).uuid
        if found != group:  # Preboot has a folder of that name, and macOS looks for it
            raise InstallError(f"the Data volume is {found} in the image, and macOS said {group}")
        for name, edits in ((DATA, data), (PREBOOT, preboot)):
            container.volume(name=name).edit_inodes(edits)
        for name in (SYSTEM, DATA):
            container.volume(name=name).set_group(group)
        return DiskIdentity(
            container.volume(name=SYSTEM).uuid, container.volume(name=PREBOOT).uuid, group
        )


def _progress(what: str) -> Callable[[int, int], None]:
    def show(files: int, size: int) -> None:
        if files % 5000 == 0:
            say(f"   {what}: {files} files, {human(size)}")

    return show


def make_launchd_list(
    system: Path, kit: Path, out: Path, read: Callable[[str], bytes] | None = None
) -> bool:
    """Extend Apple's launchd RemovableServices list with the kit's ``services.tsv``.

    ``system`` is the System volume mounted (a folder), or ``read`` gives a file of it by its path
    when the volume is only an image. Missing file, unexpected form or insufficient room: warns in
    one line and leaves no file.
    """
    from tools import launchdlist

    out.unlink(missing_ok=True)
    if read is not None:
        try:
            apples = read(launchdlist.PATH)
        except (OSError, InstallError, ValueError):
            apples = None
    else:
        apples = (
            (system / launchdlist.PATH).read_bytes()
            if (system / launchdlist.PATH).is_file()
            else None
        )
    if not apples:
        say(f"   warning: no {launchdlist.PATH} in the restore image; launchd's list is left out")
        return False
    services = kit / "guest" / LIBEXEC.lstrip("/") / "services.tsv"
    try:
        made = launchdlist.extend(apples, launchdlist.labels(services.read_text(encoding="utf-8")))
    except (OSError, ValueError, ExpatError) as error:
        say(f"   warning: launchd's list left out ({error})")
        return False
    part = out.with_name(out.name + ".part")
    part.write_bytes(made)
    part.replace(out)
    return True


def _fill_data(
    kit: Path,
    media: Media,
    disk: Attached,
    folder: Path,
    choices: Choices,
    launchd_list: Path | None = None,
) -> dict[int, apfs.InodeEdit]:
    say("   Data: Apple's template")
    tree = Tree(disk.mount(disk.volume(DATA), folder / "data"), progress=_progress("Data"))
    # A shadow file takes what is written: a folder of the template must be opened to be read.
    with Attached(media.system, shadow=folder / "system.shadow") as source:
        system = source.mount(source.volume(SYSTEM), folder / "system")
        with ImageFile(media.system) as container:
            volume = container.volume(role=apfs.ROLE_SYSTEM)
            tree.copy_from(system / TEMPLATE, volume.find_inode)
        version = plistlib.loads(
            (system / "System/Library/CoreServices/SystemVersion.plist").read_bytes()
        )
        picture = system / VOLUME_PICTURE
        if picture.is_file():
            tree.add_file("/.VolumeIcon.icns", picture.read_bytes())
            tree.mark("/", "com.apple.FinderInfo", CUSTOM_ICON)
        if launchd_list is not None:
            make_launchd_list(system, kit, launchd_list)
    say("   Data: the files of the kit and the account")
    add_kit_files(tree, kit)
    add_account(tree, kit, choices, version, folder)
    add_settings(tree, kit, choices)
    return tree.inode_edits()


_ABOVE_GUEST = (PurePosixPath("guest"), PurePosixPath("."))


def _kit_modes(kit: Path) -> dict[str, int]:
    """The mode of each file of the kit, as its manifest says it.

    Not what the computer says: Windows has no such bit and calls every file a program, and a kit
    that Linux unpacked may have lost it. A program without it would not run on the Pi.
    """
    listed = json.loads((kit / "MANIFEST.json").read_text(encoding="utf-8"))["files"]
    return {entry["path"]: int(entry["mode"], 8) for entry in listed}


def add_kit_files(tree: Tree, kit: Path) -> None:
    """The programs of ours, at their places; the Metal bundle protected as macOS wants it."""
    root = kit / "guest"
    modes = _kit_modes(kit)
    listed = {PurePosixPath(name) for name in modes if name.startswith("guest/")}
    # What the manifest does not name stays out: a computer leaves files of its own in a folder
    # (._name of a Mac's copy, Thumbs.db, desktop.ini), and they would be in macOS's Library.
    for name in sorted(listed.union(*(name.parents for name in listed)) - {*_ABOVE_GUEST}):
        guest = "/" + name.relative_to("guest").as_posix()
        path = root / name.relative_to("guest")
        if name not in listed:
            if guest.startswith((f"{GPU_BUNDLES}/", BOARD_TYPES)):
                tree.add_folder(guest, flags=SF_RESTRICTED)
            continue
        mode = modes[name.as_posix()]
        protected = guest.startswith(f"{GPU_BUNDLES}/")
        # the same marks as Apple's own bundles there: the flag, and who may change them
        marks = {"com.apple.rootless": b"KernelExtensionManagement"} if protected else {}
        flags = SF_RESTRICTED * (protected or guest.startswith(f"{BOARD_TYPES}/"))
        tree.add_file(guest, path, mode=mode, flags=flags, xattrs=marks)


def add_account(
    tree: Tree,
    kit: Path,
    choices: Choices,
    version: Mapping[str, str],
    folder: Path,
    generateduid: str = "",
    salt: bytes | None = None,
) -> None:
    """The user's account, an administrator, by ``tools.rootimage.account``.

    ``generateduid`` is the account's generated UUID and ``salt`` the 32 bytes its password is
    salted with: both made at random when not given, as on a Mac, where every disk is a disk of
    its own. The portable way can give them, so that the same inputs give the same bytes.
    """
    from tools.rootimage.account import AccountConfig, AccountError, write_account

    config = AccountConfig(
        name=choices.name,
        uid=501,
        password=choices.password,
        realname=choices.full_name,
        shell="/bin/zsh",
        autologin=choices.autologin,
        product_version=version["ProductVersion"],
        build_version=version["ProductBuildVersion"],
        secure_token_disabled=True,
    )
    staging = folder / "account"
    lab = kit / "configs" / "macos-27" / "lab"
    try:
        report = write_account(
            staging,
            config,
            loginwindow_plist=lab / "loginwindow.plist" if choices.autologin else None,
            iterations=60000,
            salt=salt,
        )
    except AccountError as error:
        raise InstallError(str(error), code=EXIT_CHECK) from None
    identifier = generateduid.upper() or str(uuid.uuid4()).upper()
    record = f"/private/var/db/dslocal/nodes/Default/users/{choices.name}.plist"
    for guest, uid, gid, mode in report.entries:
        path = staging / guest.lstrip("/")
        if path.is_dir():
            tree.add_folder(guest, uid=uid, gid=gid, mode=mode)
            continue
        content = path.read_bytes()
        if guest == record:
            user = plistlib.loads(content)
            user["generateduid"] = [identifier]
            content = plistlib.dumps(user, fmt=plistlib.FMT_BINARY)
        tree.add_file(guest, content, uid=uid, gid=gid, mode=mode)
    shutil.rmtree(staging)
    group = "/private/var/db/dslocal/nodes/Default/groups/admin.plist"
    members = plistlib.loads(tree.read(group))
    for key, value in (("users", choices.name), ("groupmembers", identifier)):
        members[key] = [*members.get(key, []), value]
    tree.add_file(group, plistlib.dumps(members, fmt=plistlib.FMT_BINARY), mode=0o600)


def add_settings(tree: Tree, kit: Path, choices: Choices) -> None:
    """Language, keyboard, screen, updates: what Setup Assistant would have asked."""
    locale = choices.language.replace("-", "_")
    languages = {"AppleLanguages": [choices.language], "AppleLocale": locale}
    layout, number = KEYBOARDS[choices.keyboard]
    source = {
        "InputSourceKind": "Keyboard Layout",
        "KeyboardLayout ID": number,
        "KeyboardLayout Name": layout,
    }
    keyboard = {
        "AppleEnabledInputSources": [source],
        "AppleSelectedInputSources": [source],
        "AppleCurrentKeyboardLayoutInputSourceID": "com.apple.keylayout."
        + layout.replace(" ", "").replace(".", ""),
    }
    updates = dict.fromkeys(
        ("AutomaticCheckEnabled", "AutomaticDownload", "AutomaticallyInstallMacOSUpdates"), False
    )
    system: dict[str, dict] = {
        ".GlobalPreferences": languages,
        "com.apple.HIToolbox": keyboard,
        "com.apple.SoftwareUpdate": updates,
    }
    for name, value in system.items():
        tree.add_file(f"/Library/Preferences/{name}.plist", _binary(value))
    lab = kit / "configs/macos-27/lab/prefs/Library/Preferences"
    for path in sorted(lab.glob("*.plist")):
        tree.add_file(f"/Library/Preferences/{path.name}", path.read_bytes())
    # the still picture that is chosen for the login window and the desktop: the one of macOS is a
    # film
    picture = _binary({"override-picture-path": WALLPAPER})
    for place in ("", f"{choices.name}/"):
        tree.add_file(f"/Library/Managed Preferences/{place}com.apple.desktop.plist", picture)
    home = f"/Users/{choices.name}/Library"
    mine = {"uid": 501, "gid": 20}
    for name, value in {
        ".GlobalPreferences": languages,
        "com.apple.HIToolbox": keyboard,
        "com.apple.wallpaper": {
            "SonomaFirstRunMigrationPerformed": True,
            "StoreIndexMigrationVersion": 10,
        },
        "com.apple.dock": dock(),
    }.items():
        tree.add_file(f"{home}/Preferences/{name}.plist", _binary(value), mode=0o600, **mine)
    support = f"{home}/Application Support/com.apple.wallpaper"
    for path in (support, f"{support}/Store"):
        tree.add_folder(path, **mine)
    tree.add_file(f"{support}/Store/Index.plist", _binary(wallpaper(datetime(2026, 1, 1))), **mine)
    for name in ("com.apple.iconservices", "com.apple.iconservices.store"):
        tree.add_folder(f"{home}/Caches/{name}", **mine)
    # the login window of the first start comes before firstboot.sh: without this link, which macOS
    # keeps in its own form, it shows the hour of the template, California's
    tree.add_link("/private/etc/localtime", f"/var/db/timezone/zoneinfo/{choices.timezone}")
    settings = f"hostname={choices.hostname}\ntimezone={choices.timezone}\n"
    tree.add_file(f"{LIBEXEC}/firstboot.conf", settings.encode())


def dock() -> dict:
    """A short Dock: what is there and works."""
    places = (
        "/Applications/Safari.app",
        "/System/Applications/System Settings.app",
        "/Applications/Pi Companion.app",
        "/System/Applications/Utilities/Terminal.app",
        "/System/Applications/TextEdit.app",
    )
    tiles = [
        {"tile-data": {"file-data": {"_CFURLString": place, "_CFURLStringType": 0}}}
        for place in places
    ]
    settings = {"persistent-apps": tiles, "persistent-others": [], "show-recents": False}
    return {**settings, "static-only": False, "version": 1, "mod-count": 1}


def wallpaper(when: datetime) -> dict:
    """The wallpaper's store with one still picture, as WallpaperAgent 27.2.1 reads it."""
    url = "file://" + WALLPAPER.replace(" ", "%20")
    chosen = {"path": WALLPAPER, "file": WALLPAPER, "relative": url, "url": url}
    choice = {
        "Provider": "com.apple.wallpaper.choice.image",
        "Files": [chosen],
        "Configuration": b"",
    }
    content = {"Choices": [choice], "EncodedOptionValues": "$null", "Shuffle": "$null"}
    linked = {"Content": content, "LastSet": when, "LastUse": when}
    everywhere = {"Linked": linked, "Type": "linked"}
    return {
        "AllSpacesAndDisplays": everywhere,
        "SystemDefault": everywhere,
        "Displays": {},
        "Spaces": {},
    }


def _binary(value: object) -> bytes:
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)


def _fill_preboot(
    media: Media, disk: Attached, folder: Path, group: str
) -> dict[int, apfs.InodeEdit]:
    """The content of the cryptexes, protected: a Mac grafts signed images there, we have copies."""
    tree = Tree(disk.mount(disk.volume(PREBOOT), folder / "preboot"), progress=_progress("Preboot"))
    tree.add_folder(f"/{group}")
    for name, image in (("OS", media.system_cryptex), ("App", media.app_cryptex)):
        if image is None:
            continue
        say(f"   Preboot: the cryptex {name}")
        with Attached(image, shadow=folder / f"{name}.shadow") as source:
            volumes = source.volumes()
            if len(volumes) != 1:
                raise InstallError(f"{image.name}: {len(volumes)} volumes, 1 expected")
            place = source.mount(volumes[0]["DeviceIdentifier"], folder / f"cryptex-{name}")
            with ImageFile(image) as container:
                owners = container.volumes()[0].find_inode
                to = f"/Cryptexes/{name}"
                tree.add_folder("/Cryptexes")
                tree.copy_from(place, owners, to=to, add_flags=SF_RESTRICTED)
    return tree.inode_edits()
