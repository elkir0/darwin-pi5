"""Attach an image file on a Mac without mounting it, mount its volumes where we say, detach it.

Always as the user, always a file, and always detached, also when a step fails. ``hdiutil`` says
which devices it made; nothing is ever looked for by name or by number.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import plistlib
import re
import time
from collections.abc import Callable
from pathlib import Path

from tools.installer.common import InstallError, run, warn

RAW = "diskimage-class=CRawDiskImage"
SYNTHESIZED = "EF57347C-0000-11AA-AA11-00306543ECAC"  # the disk that stands for a container
TRIES = 15  # a second apart


class Attached:
    """``with Attached(path) as disk``: a raw image as a disk of the Mac, nothing mounted."""

    def __init__(self, path: Path, *, readonly: bool = False, shadow: Path | None = None) -> None:
        self.path, self.readonly, self.shadow = path, readonly, shadow
        self.whole = ""
        self.entities: list[dict] = []
        self._mounted: list[str] = []

    def __enter__(self) -> Attached:
        if not self.path.is_file():
            raise InstallError(f"{self.path} is not a file")
        command = ["hdiutil", "attach", "-nomount", "-noverify", "-noautofsck", "-plist"]
        command += ["-imagekey", RAW]
        if self.readonly:
            command.append("-readonly")
        if self.shadow is not None:
            command += ["-shadow", str(self.shadow)]
        answer = run([*command, str(self.path)], what=f"attaching {self.path.name}")
        self.entities = plistlib.loads(answer[answer.index(b"<?xml") :])["system-entities"]
        # the disk of the file, among the disks that macOS makes from its APFS containers
        found = [
            entry["dev-entry"].removeprefix("/dev/")
            for entry in self.entities
            if re.fullmatch(r"/dev/disk\d+", entry["dev-entry"])
            and entry.get("content-hint") != SYNTHESIZED
        ]
        if len(found) != 1:
            raise InstallError(f"{self.path.name}: hdiutil made {len(found)} disks, 1 expected")
        self.whole = found[0]
        return self

    def __exit__(self, *_error: object) -> None:
        for volume in reversed(self._mounted):
            self._quietly(["diskutil", "unmount", volume])
        for attempt in range(6):
            if self._quietly(["hdiutil", "detach", self.whole]):
                return
            time.sleep(1 + attempt)
        if not self._quietly(["hdiutil", "detach", "-force", self.whole]):
            warn(f"{self.path.name} is still attached: hdiutil detach {self.whole}")

    @staticmethod
    def _quietly(command: list[str]) -> bool:
        try:
            run(command, what=command[0])
        except InstallError:
            return False
        return True

    def partition(self, kind: str) -> str:
        """The device of the only partition of a type (its GUID, or Apple's name for it)."""
        names = {
            "C12A7328-F81F-11D2-BA4B-00A0C93EC93B": ("EFI", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"),
            "7C3457EF-0000-11AA-AA11-00306543ECAC": ("Apple_APFS", kind),
            "69646961-6700-11AA-AA11-00306543ECAC": ("Apple_APFS_ISC", kind),
        }[kind]
        found = [
            entry["dev-entry"].removeprefix("/dev/")
            for entry in self.entities
            if entry.get("content-hint") in names
            and entry["dev-entry"].removeprefix("/dev/").startswith(f"{self.whole}s")
        ]
        if len(found) != 1:
            raise InstallError(f"{self.path.name}: {len(found)} partitions of type {names[0]}")
        return found[0]

    def _listed(self, container: str, wanted: Callable[[dict], bool]) -> list[dict]:
        """The APFS containers that ``diskutil`` lists and that are ``wanted``. A Mac that is very
        busy may know nothing yet of an image that was just attached: it is asked again."""
        command = ["diskutil", "apfs", "list", "-plist"] + ([container] if container else [])
        for attempt in range(TRIES):
            listed = plistlib.loads(run(command, what="diskutil"))
            if found := [entry for entry in listed.get("Containers", []) if wanted(entry)]:
                return found
            if attempt + 1 < TRIES:
                time.sleep(1)
        return []

    def container(self) -> str:
        """The disk that macOS makes for the only APFS container of the image."""

        def ours(entry: dict) -> bool:
            # a container of another disk, on its way out, is listed without its stores
            stores = [store["DeviceIdentifier"] for store in entry.get("PhysicalStores", [])]
            return any(name == self.whole or name.startswith(f"{self.whole}s") for name in stores)

        found = self._listed("", ours)
        if len(found) != 1:
            raise InstallError(f"{self.path.name}: {len(found)} APFS containers, 1 expected")
        return found[0]["ContainerReference"]

    def volumes(self) -> list[dict]:
        """What ``diskutil`` says of each volume of the container."""
        found = self._listed(self.container(), lambda entry: "Volumes" in entry)
        if len(found) != 1:
            raise InstallError(f"{self.path.name}: macOS does not list its volumes")
        return found[0]["Volumes"]

    def volume(self, name: str) -> str:
        found = [entry["DeviceIdentifier"] for entry in self.volumes() if entry["Name"] == name]
        if len(found) != 1:
            raise InstallError(f"{self.path.name}: {len(found)} volumes {name!r}, 1 expected")
        return found[0]

    def volume_uuid(self, name: str) -> str:
        """The UUID of a volume, asked of the volume itself.

        ``diskutil apfs list`` knows a container by its UUID, which every disk of ours has from
        Apple's image: with one of them on the Mac, it may give the UUIDs of the other's volumes.
        """
        answer = run(["diskutil", "info", "-plist", self.volume(name)], what="diskutil")
        return plistlib.loads(answer)["VolumeUUID"].upper()

    def mount(self, volume: str, folder: Path) -> Path:
        """Mount a volume in ``folder``, out of the Finder's sight, its owners ignored."""
        folder.mkdir(parents=True, exist_ok=True)
        command = ["diskutil", "mount"] + (["readOnly"] if self.readonly else [])
        command += ["-mountOptions", "nobrowse,noowners", "-mountPoint", str(folder), volume]
        run(command, what=f"mounting {volume}")
        self._mounted.append(volume)
        return folder
