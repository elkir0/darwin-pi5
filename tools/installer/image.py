"""``image``: from a restore image to a file that is a whole disk, step by step.

Each step leaves a file in the work folder and a line in ``state.json``: what it was made from. The
same command, run again, goes on where it stopped, and makes again only what was made from
something else.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
from collections.abc import Callable, Mapping
from dataclasses import dataclass
from pathlib import Path

from tools.installer import kernel as kernels
from tools.installer import media as medias
from tools.installer import (
    py39,  # noqa: F401 -- before the tools
    rootfs,
    verify,
)
from tools.installer.boot import boot_files
from tools.installer.common import (
    EXIT_CHECK,
    EXIT_MISSING,
    InstallError,
    human,
    need_free,
    say,
    sha256_file,
)
from tools.installer.compose import compose
from tools.installer.kernel import PROFILES, DiskIdentity
from tools.installer.media import Media

DEFAULT_SIZE = 56 * 10**9  # with BOOT and iSC, under what a drive sold as 64 GB really has
ROOM = 75 * 10**9  # with a restore image that is there: opened images, volumes, the disk
LAUNCHD_LIST = "launchd-list.plist"
BLUETOOTH = "cyw43455-bt"
FIRMWARE_FILES = {
    "cyw43455-fw": ("brcmfmac43455-sdio.bin", "fw.bin"),
    "cyw43455-nvram": ("brcmfmac43455-sdio.txt", "nvram.txt"),
    "cyw43455-clm": ("brcmfmac43455-sdio.clm_blob", "clm.bin"),
    BLUETOOTH: ("BCM4345C0.hcd",),
}


@dataclass
class Request:
    kit: Path
    work: Path
    out: Path
    size: int
    profile: str
    local_network: bool
    second_screen: bool
    ipsw: Path | None
    media: Media | None  # parts given one by one: a lab, or another way to open them
    radio: Mapping[str, Path]
    choices: Callable[[], rootfs.Choices]  # asked for at the start, if the volumes are to be made
    again: bool = False
    keep_parts: bool = False
    apple_checks: bool = True
    opened: Path | None = None  # where the restore image is opened: WORK/opened of the command line
    on_step: Callable[[str], None] | None = None  # told at the start of each step, by its name


# ---- the kit ----


def read_manifest(kit: Path) -> dict:
    try:
        return json.loads((kit / "MANIFEST.json").read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise InstallError(
            f"{kit} is not a kit of darwin-pi5: {error}",
            hint="start darwin-pi5-install from the folder of the kit, as it was unpacked",
            code=EXIT_MISSING,
        ) from None


def check_kit(kit: Path, manifest: Mapping) -> None:
    """Each file of the kit against its manifest, and that it is a complete one."""
    if manifest["partial"]:
        raise InstallError(
            f"this kit is partial: it has no {', '.join(manifest['missing'])}",
            hint="it shows what a kit is; take a complete one to make a disk",
            code=EXIT_MISSING,
        )
    for entry in manifest["files"]:
        path = kit / entry["path"]
        if not path.is_file() or sha256_file(path) != entry["sha256"]:
            raise InstallError(
                f"{entry['path']} is missing from the kit, or not what its manifest says",
                hint="unpack the kit again",
                code=EXIT_CHECK,
            )


def radio_files(folder: Path) -> dict[str, Path]:
    """The firmware of the Wi-Fi (three files) and of Bluetooth (one), whichever is there.

    They are Raspberry Pi OS's, by the names they have there. They are not ours to give.
    """
    found = {
        blob: folder / name
        for blob, names in FIRMWARE_FILES.items()
        for name in names[::-1]
        if (folder / name).is_file()
    }
    wifi = [blob for blob in found if blob != BLUETOOTH]
    if 0 < len(wifi) < len(FIRMWARE_FILES) - 1:
        missing = [FIRMWARE_FILES[blob][0] for blob in FIRMWARE_FILES if blob not in found]
        raise InstallError(
            f"{folder} has a part of the Wi-Fi's files only: no {', '.join(missing)}",
            hint="`radio --download` takes all four files from their distributors",
            code=EXIT_MISSING,
        )
    if not found:
        raise InstallError(
            f"{folder} has no firmware of the radio",
            hint="`radio --download` takes it from its distributors, or see docs/install.md",
            code=EXIT_MISSING,
        )
    return found


def radio_notes(files: Mapping[str, Path]) -> list[str]:
    """What stays off, one line each."""
    notes = []
    if not set(files) - {BLUETOOTH}:
        notes.append(
            "Wi-Fi stays off: its firmware is not given "
            "(`radio --download`, or --radio-firmware DIR)"
        )
    if BLUETOOTH not in files:
        notes.append(
            f"Bluetooth stays off: no {FIRMWARE_FILES[BLUETOOTH][0]} "
            "(`radio --download`, or --radio-firmware DIR)"
        )
    return notes


# ---- the state of the work ----


class State:
    """What each step was made from, on disk after each."""

    def __init__(self, folder: Path, *, again: bool = False) -> None:
        self.path = folder / "state.json"
        self.steps: dict[str, dict] = {}
        if self.path.exists() and not again:
            try:
                self.steps = json.loads(self.path.read_text(encoding="utf-8"))
            except ValueError:
                self.steps = {}

    def done(self, step: str, made_from: object, *files: Path) -> bool:
        known = self.steps.get(step)
        return (
            known is not None
            and known["from"] == digest(made_from)
            and all(path.exists() for path in files)
        )

    def set(self, step: str, made_from: object, **more: object) -> None:
        self.steps[step] = {"from": digest(made_from), **more}
        self._write()

    def forget(self, *steps: str) -> None:
        """Forget steps: what they made is not trusted to have been made for now's answers."""
        if not any(step in self.steps for step in steps):
            return
        for step in steps:
            self.steps.pop(step, None)
        self._write()

    def _write(self) -> None:
        part = self.path.with_name(self.path.name + ".part")
        part.write_text(json.dumps(self.steps, indent=2) + "\n", encoding="utf-8")
        part.replace(self.path)


def digest(value: object) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def _of(path: Path) -> list[object]:
    status = path.stat()
    return [path.name, status.st_size, status.st_mtime_ns]


# ---- the steps ----


def steps(request: Request) -> list[str]:
    """What the command does, for ``--dry-run`` and for the guide."""
    source = str(request.ipsw) if request.ipsw else "the parts given on the command line"
    return [
        "check each file of the kit against its manifest",
        f"open {source}: the System volume, two cryptexes, the kernel collection, trust caches "
        "(one GET on Apple's public key server)"
        if request.media is None
        else f"use {source}",
        "join Apple's kexts to our kernel, and make the trust cache",
        "make the small container iSC (xART, Preboot, Hardware)",
        f"make the container of macOS ({human(request.size)}): System as a clone, Data, Preboot, "
        "VM; the account; owners and flags written offline",
        f"pack the payloads ({', '.join(PROFILES)}); {request.profile} is the one that starts",
        f"put it together in {request.out} and check it, Apple's fsck included",
    ]


def make(request: Request) -> Path:
    manifest = read_manifest(request.kit)
    if request.out.exists():
        raise InstallError(
            f"{request.out} exists already",
            hint="`verify` checks it, `write` writes it; give another --out to make one more",
        )

    def enter(step: str) -> None:
        """A step begins: who shows where the work is is told, then comes the line as before."""
        if request.on_step is not None:
            request.on_step(step)

    enter("kit")
    say("== 1. the kit")
    check_kit(request.kit, manifest)
    need_free(request.out.parent, 26 * 10**9, "the disk image")
    request.work.mkdir(parents=True, exist_ok=True)
    state = State(request.work, again=request.again)

    def part_of_kit(*folders: str) -> list[list[str]]:
        """What a step takes from the kit: another version of the rest does not undo it."""
        return [
            [entry["path"], entry["sha256"]]
            for entry in manifest["files"]
            if entry["path"].startswith(folders)
        ]

    # The questions come before the long steps: a wrong answer must not cost their minutes (Pectin,
    # issue 62). Volumes that are there already are kept or not at step 5, which may still ask.
    macos = request.work / "macos.img"
    choices = None if "macos" in state.steps and macos.exists() else request.choices()

    enter("restore")
    say("== 2. the restore image")
    if request.media is not None:
        media = request.media
        media.check()
        kernels.check_collection(request.kit, media.collection)
    else:
        assert request.ipsw is not None
        medias.check_ipsw(request.ipsw)
        opened = request.opened if request.opened is not None else request.work / "opened"
        media = medias.open_ipsw(request.kit, request.ipsw, opened)

    enter("kernel")
    say("== 3. the kernel and the trust cache")
    kernel, cache = request.work / "kernel.prelinked", request.work / "trust.cache"
    made_from: list = [part_of_kit("kernel/", "guest/"), _of(media.collection)]
    made_from += [_of(path) for path in media.trust_caches]
    if not state.done("kernel", made_from, kernel, cache):
        _kernel(request.kit, manifest, media, kernel, cache)
        state.set("kernel", made_from)

    enter("isc")
    say("== 4. the container iSC")
    isc = request.work / "isc.img"
    if not state.done("isc", rootfs.ISC_SIZE, isc):
        rootfs.make_isc(isc)
        state.set("isc", rootfs.ISC_SIZE)

    enter("volumes")
    say("== 5. the volumes of macOS")
    launchd_list = request.work / LAUNCHD_LIST
    made_from = [part_of_kit("guest/", "configs/"), request.size]
    made_from += [
        _of(path) for path in (media.system, media.system_cryptex, media.app_cryptex) if path
    ]
    need_list = state.steps.get("macos", {}).get("launchd_list", True)
    required = (macos, launchd_list) if need_list else (macos,)
    if state.done("macos", made_from, *required):
        known = state.steps["macos"]
        say(f"   made already, with the account {known['account']!r}")
        say("   (--again makes them anew: do it for another drive)")
        disk = DiskIdentity(**known["disk"])
    else:
        choices = choices or request.choices()
        disk = rootfs.make_macos(
            request.kit,
            media,
            macos,
            size=request.size,
            choices=choices,
            launchd_list=launchd_list,
        )
        state.set(
            "macos",
            made_from,
            account=choices.name,
            disk=disk.__dict__,
            launchd_list=launchd_list.is_file(),
        )

    enter("payloads")
    say("== 6. the payloads")
    from tools import launchdlist

    payloads = {}
    compress = kernels.can_compress(manifest)
    split = kernels.has_feature(manifest, "kernel", "kernel-args")
    blobs = {launchdlist.BLOB: launchd_list} if launchd_list.is_file() else {}
    for profile in PROFILES.values():
        path = request.work / profile.payload
        line = kernels.boot_line(
            profile,
            local_network=request.local_network,
            second_screen=request.second_screen,
            split=split,
        )
        kernels.make_payload(
            path,
            kernel=kernel,
            cache=cache,
            line=line,
            sip_off=profile.sip_off,
            disk=disk,
            firmware=request.radio,
            blobs=blobs,
            compress=compress,
        )
        payloads[profile.name] = path
        kind = "compressed, " if compress else ""
        beside = f" and {len(line.kernel)} beside it" if line.kernel else ""
        say(
            f"   {profile.payload}: {kind}{human(path.stat().st_size)}, "
            f"a boot line of {len(line.line)} bytes{beside}"
        )
    enter("disk")
    say("== 7. the disk")
    record = {
        "kit": {"version": manifest["version"], "commit": manifest["source"]["commit"]},
        "macos": manifest["macos"],
        "network": "local" if request.local_network else "web",
        "second_screen": request.second_screen,
        "radio_firmware": sorted(request.radio),
    }
    files = boot_files(request.kit, payloads, profile=request.profile, disk=disk, record=record)
    compose(request.out, boot=files, isc=isc, container=macos)
    verify.check_image(request.out, lambda line: say(f"   {line}"))
    if request.apple_checks:
        verify.check_with_apple(request.out, lambda line: say(f"   {line}"))
    if not request.keep_parts:
        for path in (macos, isc, kernel, launchd_list, *payloads.values()):
            path.unlink(missing_ok=True)
    say(f"== {request.out}: {human(request.out.stat().st_size)}, right")
    return request.out


def _kernel(kit: Path, manifest: Mapping, media: Media, kernel: Path, cache: Path) -> None:
    kernels.prelink(kit, media.collection, kernel)
    expected = manifest.get("prelinked")
    if expected and sha256_file(kernel) != expected["sha256"]:
        raise InstallError(
            "the kernel made here is not the one that the kit was made for", code=EXIT_CHECK
        )
    ours = [
        kit / entry["path"]
        for entry in manifest["files"]
        if entry["kind"] == "mach-o" and entry["path"].startswith("guest/")
    ]
    kernels.trust_cache(media.trust_caches, ours, cache)
    same = ", the one that the kit names" if expected else ""
    say(f"   the kernel: {human(kernel.stat().st_size)}{same}; {len(ours)} programs of ours")
