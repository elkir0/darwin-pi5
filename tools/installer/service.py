"""``serve``: the engine of the installer's window (tools/window/README.md).

The shell of the window writes requests on the engine's standard input, one JSON object a line,
and reads answers and events on its standard output: nothing else ever reaches that stream. The
work of one ``start`` runs in a child of its own, ``darwin-pi5-install job``, alone in its process
group: the engine goes on answering while it works, ``stop`` ends the group, and the end of the
child's pipe (the engine's death) ends the child.

The account's password comes in the line of ``start`` and goes to the child by its standard input:
in no argument, environment, file, log, event or error. And what was made for other answers than
now's is never reused: the volumes of macOS remember the password they were made with.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import dataclasses
import errno
import hashlib
import importlib
import json
import os
import platform
import plistlib
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import traceback
from collections.abc import Callable, Iterator, Mapping, Sequence
from contextlib import AbstractContextManager
from dataclasses import dataclass
from pathlib import Path, PureWindowsPath
from typing import Any, BinaryIO, TextIO, cast
from urllib.parse import urlsplit

from tools.installer import (
    common,
    compose,
    drives,
    gpt,
    hosts,
    image,
    media,
    py39,  # noqa: F401 -- before the tools
    radio,
    rootfs,
    settings,
    verify,
)
from tools.installer.common import (
    EXIT_CHECK,
    EXIT_ERROR,
    EXIT_MISSING,
    EXIT_REFUSED,
    EXIT_USAGE,
    KIT,
    TOOLS,
    WORK,
    InstallError,
    human,
    run,
)
from tools.installer.hosts import FixedDrive, Host

FOLDER = "window"  # the engine's own folder in WORK, apart from the steps of the command line
IMAGE = "darwin-pi5.img"  # the image for a drive, in FOLDER
MARK = "darwin-pi5.settings.json"  # beside IMAGE: the digest of what it was made from
OPENED = "opened"  # where the restore image is opened, shared with the command line
BOM = b"\xef\xbb\xbf"
LIMIT = 1 << 20  # a line of the protocol is never over a megabyte
LOG_SIZE = 60_000  # nor is the text of a log event, in characters
GRACE = 5.0  # seconds between the stop of the job and its end for good
WINDOWS = sys.platform == "win32"  # on Windows: no signal, no process group, no SIGHUP
SYSTEMS = {  # what ``look`` says of the system it runs on (the word of the window)
    "darwin": "mac",
    "win32": "windows",
}
REQUESTS = ("look", "choices", "check", "drives", "start", "stop", "quit")
MAKING = ("open", "kernel", "volumes", "disk")
STAGE_OF = {  # the steps of image.make, by the name they tell, in the stages of the window
    "kit": "open",
    "restore": "open",
    "kernel": "kernel",
    "isc": "volumes",
    "volumes": "volumes",
    "payloads": "disk",
    "disk": "disk",
}
VOLUMES_ROOM = 14 * 10**9  # what image.make asks for the volumes of macOS
DISK_ROOM = 26 * 10**9  # … and for the disk image
# shares of the whole time, from what each step takes on the bench (a good line, a fast drive)
WEIGHTS: dict[str, int] = {
    "radio": 1,
    "download": 60,
    "check": 12,
    "open": 24,
    "kernel": 9,
    "volumes": 90,
    "disk": 18,
    "write": 30,
    "read-back": 15,
}
KEYS_BY_CODE = {EXIT_USAGE: "usage", EXIT_MISSING: "missing", EXIT_CHECK: "check"}
GIVEN = "DARWIN_PI5_INSTALL_TOOLS"  # the tests only: "module:function" that gives a Tools
WORK_OF_ENGINE = (
    "DARWIN_PI5_INSTALL_WORK"  # the engine's work folder, to its jobs (no password there)
)
Writer = Callable[[str], None]  # one line of the protocol, without its end of line
Spawner = Callable[[str, "queue.Queue[tuple[str, str]]", "Tools"], "Handle"]
Hider = Callable[[str], str]

STOPPED: dict[str, object] = {
    "key": "stopped",
    "text": "stopped: nothing of what was made is lost",
    "hint": "what was downloaded and opened is kept for the next time",
    "code": 130,
}


# ---- what the engine touches ----


def _checked(path: Path) -> bool:
    return media.is_checked(path, media.IPSW_SHA256)


def _verify(path: Path) -> None:
    """Our own reading of an image that is there already (Apple's fsck was run when it was made)."""
    verify.check_image(path)


def _opened(folder: Path) -> bool:
    """Whether the parts of the restore image are all in ``folder`` already."""
    try:
        media.opened(folder)
    except InstallError:
        return False
    return True


def places(tools: Tools) -> list[Path]:
    """Where the engine looks for a restore image: its own folder. The command line looks in
    Downloads and on the Desktop too; from an application, macOS would ask the user for each of
    them before the window has said a word. A file from there is chosen in the window."""
    return [tools.work]


def existing(folder: Path) -> Path:
    """``folder``, or the first of its parents that is there: where room is measured."""
    probe = folder
    while not probe.exists():
        probe = probe.parent
    return probe


def _free(folder: Path) -> int:
    return shutil.disk_usage(existing(folder)).free


WORK_NAME = "darwin-pi5-work"  # the folder of the work, in the home or at the root of a disk
NO_WORK_FILE_SYSTEM = ("FAT32", "EXFAT")  # never a work folder: no file over 4 GB, no sparse file


def work_folder(
    needed: int,
    home: Path,
    fixed: Sequence[FixedDrive],
    free: Callable[[Path], int] = _free,
    there: Callable[[Path], bool] = Path.is_dir,
) -> Path:
    """Where the engine of the window keeps its work on Windows, where the disk of the home
    folder is often nearly full. ``home`` is ``~/darwin-pi5-work`` and ``fixed`` what the host
    says of the disks that have a letter. ``free`` and ``there`` look at the home folder.

    ``home`` when its disk has the room or the folder is there already. Else the first fixed NTFS
    disk that has a work folder of ours (one an engine made). Else the fixed NTFS disk with the
    most room, if it has enough. Else ``home`` again: the room is short there, and ``look`` says
    so as it always did. FAT32 and exFAT are never taken, and a sentence says why when one of
    them has the room.
    """
    if free(home) >= needed or there(home):
        return home
    ours, best = None, None
    for disk in fixed:
        system = disk.system.upper()  # as Windows names it: ``NTFS``, ``FAT32``, ``exFAT``
        if system in NO_WORK_FILE_SYSTEM:
            if disk.free >= needed:
                common.warn(
                    f"{disk.letter} has room, but is {disk.system}: it cannot be the work folder, "
                    "for its files cannot be over 4 GB and it has no sparse files"
                )
            continue
        if system != "NTFS":
            continue
        folder = Path(disk.letter) / WORK_NAME
        if ours is None and disk.ours:
            ours = folder
        if best is None or disk.free > best[1]:
            best = (folder, disk.free)
    if ours is not None:
        return ours
    if best is not None and best[1] >= needed:
        return best[0]
    return home


def attached(under: Path, exactly: Sequence[Path] = ()) -> list[str]:
    """The whole disks of the images that ``hdiutil`` has attached from ``under``, or whose file
    is one of ``exactly``: what a job that was stopped may have left. Nothing off a Mac: nothing
    is attached there, and no command is run."""
    if sys.platform != "darwin":
        return []
    listed = plistlib.loads(run(["hdiutil", "info", "-plist"], what="hdiutil"))
    wanted = [path.resolve() for path in exactly]
    here = under.resolve()
    found = []
    for entry in listed.get("images", []):
        path = Path(entry.get("image-path", ""))
        if path.resolve() not in wanted and here not in path.resolve().parents:
            continue
        for entity in entry.get("system-entities", []):
            if re.fullmatch(r"/dev/disk\d+", entity.get("dev-entry", "")):
                found.append(entity["dev-entry"].removeprefix("/dev/"))
    return found


def detach(device: str) -> None:
    """Take from the Mac an image that a stopped job left attached; forced when it resists."""
    if sys.platform != "darwin":
        return
    try:
        run(["hdiutil", "detach", device], what=f"detaching {device}")
    except InstallError:
        run(["hdiutil", "detach", "-force", device], what=f"detaching {device}")


def disk_size() -> int:
    """The bytes of the image that will be written: the table of a disk as large as its content."""
    return compose.layout(rootfs.ISC_SIZE, image.DEFAULT_SIZE).sectors * gpt.SECTOR


@dataclass
class Tools:
    """What the engine and its jobs touch outside themselves; the tests give fakes.

    On a Mac the drive goes by ``diskutil``, ``authopen`` and the functions above, as ever.
    Elsewhere it goes by ``host``: the host layer of the system (``hosts.host()``) when nothing
    is given, or the fake of a test."""

    kit: Path = KIT
    work: Path = WORK
    manifest: Callable[[Path], Mapping[str, object]] = image.read_manifest
    diskutil: drives.Diskutil = drives.diskutil
    unmount: Callable[..., None] = drives.unmount
    eject: Callable[[str], object] = drives.eject
    # the opener takes what runs just before macOS asks for the password
    opener: Callable[[Callable[[], None]], drives.Opener] = drives.Authopen
    make: Callable[[image.Request], Path] = image.make
    verify: Callable[[Path], None] = _verify
    find_ipsw: Callable[[list[Path]], Path | None] = media.find_ipsw
    checked: Callable[[Path], bool] = _checked
    check_ipsw: Callable[[Path], None] = media.check_ipsw
    download_ipsw: Callable[..., Path] = media.download_ipsw
    opened: Callable[[Path], bool] = _opened
    radio_here: Callable[[Path], bool] = radio.have
    radio_download: Callable[[Path], Path] = radio.download
    radio_files: Callable[[Path], dict[str, Path]] = image.radio_files
    free: Callable[[Path], int] = _free
    size: Callable[[], int] = disk_size  # the bytes of the image that will be written
    images: Callable[..., list[str]] = attached
    detach: Callable[[str], None] = detach
    host: Host | None = None

    @classmethod
    def given(cls) -> Tools:
        """The real ones, or those that the environment names (the fakes of a test, in a child).
        On Windows the real ones may keep their work on another disk than the home folder's
        (:func:`work_folder`): the engine chooses it once, and its jobs take the folder the
        engine names them (``WORK_OF_ENGINE``), for the room of a disk changes under them. The
        command line has ``--work`` and is not concerned."""
        named = os.environ.get(GIVEN, "")
        if not named:
            tools = cls()
            if WINDOWS:  # off Windows the work folder is the home's, as the command line's
                chosen = os.environ.get(WORK_OF_ENGINE, "")
                tools.work = (
                    Path(chosen)
                    if chosen
                    else work_folder(
                        needed(tools, image_here=True, source=None),
                        tools.work,
                        hosts.host().fixed_drives(),
                        tools.free,
                    )
                )
            return tools
        module, _, attribute = named.partition(":")
        given = getattr(importlib.import_module(module), attribute or "tools")
        return cast(Tools, given() if callable(given) else given)

    def drives_host(self) -> Host | None:
        """The host that lists, unmounts, opens and ejects the drives; ``None`` on a Mac, where
        everything goes by ``diskutil`` and ``authopen`` exactly as before. A host that was given
        (the fake of a test) is heard on every system: nothing gives one but a test."""
        if self.host is not None:
            return self.host
        if sys.platform == "darwin":
            return None
        return hosts.host()


# ---- the requests ----


class Bad(InstallError):
    """A request that cannot be acted on. Its text names a field, never what was sent: a line
    may hold a password."""

    def __init__(self, text: str) -> None:
        super().__init__(text, code=EXIT_USAGE, key="bad-request")


def loads(text: str) -> dict[str, object]:
    """The line as a JSON object; anything else is a bad request."""
    try:
        document = json.loads(text)
    except ValueError as error:
        raise Bad(f"the line is not JSON (near byte {getattr(error, 'pos', 0) + 1})") from None
    if not isinstance(document, dict):
        raise Bad("the line is not a JSON object")
    return document


def identifier(document: Mapping[str, object]) -> int | None:
    """The request's ``id`` when it is a whole number."""
    value = document.get("id")
    return value if isinstance(value, int) and not isinstance(value, bool) else None


def _object(document: Mapping[str, object], name: str) -> Mapping[str, object]:
    value = document.get(name)
    if not isinstance(value, dict):
        raise Bad(f"{name!r} is missing, or is not an object")
    return value


def _text(where: Mapping[str, object], name: str) -> str:
    value = where.get(name)
    if not isinstance(value, str) or not value:
        raise Bad(f"{name!r} is missing, or is not text")
    return value


def secret_of(document: object) -> str:
    """The password that a ``start`` line carries, for the redaction alone."""
    if isinstance(document, dict):
        given = document.get("settings")
        if isinstance(given, dict):
            password = given.get("password")
            if isinstance(password, str) and len(password) >= 4:
                return password
    return ""


def _same(text: str) -> str:
    return text


def _hider(secret: str) -> Hider:
    """What keeps the password out of a text, when there is one to keep out."""
    if not secret:
        return _same
    return lambda text: text.replace(secret, "••••")


@dataclass(frozen=True)
class Start:
    """A ``start`` request that is well formed, its settings right."""

    choices: rootfs.Choices
    radio: bool
    second_screen: bool
    local_network: bool
    source: Path | None  # the restore image of the user; None: Apple's, found or downloaded
    target: dict[str, object]  # as ``finished`` says it back
    device: str  # disk4; empty for a file
    fingerprint: str
    name: str
    out: Path  # where the image is made: FOLDER/IMAGE for a drive, else the file that was asked


def parse_start(document: Mapping[str, object], tools: Tools) -> Start:
    """The form of a ``start``, then its settings; the drive and the room are for the engine to
    check."""
    origin = _object(document, "image")
    source: Path | None
    kind = _text(origin, "from")
    if kind == "apple":
        source = None
    elif kind == "file":
        source = Path(_text(origin, "path"))
        if not source.is_absolute():
            raise Bad("'path' of the image is not an absolute path")
    else:
        raise Bad('"from" of the image is not "apple" or "file"')
    radio_flag = document.get("radio")
    if not isinstance(radio_flag, bool):
        raise Bad("'radio' is missing, or is not true or false")
    given = _object(document, "settings")
    target = _object(document, "target")
    device = fingerprint = name = ""
    path: Path | None = None
    kind = _text(target, "kind")
    shown: dict[str, object]
    if kind == "drive":
        device = _text(target, "device").removeprefix("/dev/").removeprefix("r")
        fingerprint, name = _text(target, "fingerprint"), _text(target, "name")
        shown = {"kind": "drive", "device": device, "fingerprint": fingerprint, "name": name}
    elif kind == "file":
        path = Path(_text(target, "path"))
        if not path.is_absolute():
            raise Bad("'path' of the target is not an absolute path")
        shown = {"kind": "file", "path": str(path)}
    else:
        raise Bad('"kind" of the target is not "drive" or "file"')
    problems, filled = settings.check_settings(given, settings.mac_defaults())
    if problems:
        fields = ", ".join(dict.fromkeys(problem.field for problem in problems))
        raise InstallError(
            problems[0].text,
            hint=f"{len(problems)} of the settings are not right ({fields}): `check` says each",
            code=EXIT_USAGE,
            key="settings",
        )
    return Start(
        settings.choices_of(filled),
        radio_flag,
        cast(bool, filled["second_screen"]),
        cast(bool, filled["local_network"]),
        source,
        shown,
        device,
        fingerprint,
        name,
        path if path is not None else tools.work / FOLDER / IMAGE,
    )


def digest_of(start: Start, manifest: Mapping[str, object], size: int) -> str:
    """What the image is made from, without the password: two requests with one digest differ at
    most by the password, and only the volumes can know it."""
    who, source = start.choices, cast(Mapping[str, str], manifest["source"])
    return image.digest(
        {
            "account": [who.name, who.full_name, who.autologin],
            "setup": [who.hostname, who.language, who.keyboard, who.timezone],
            "options": [start.radio, start.second_screen, start.local_network],
            "size": [image.DEFAULT_SIZE, size],
            "kit": [manifest["version"], source["commit"]],
        }
    )


def drives_now(tools: Tools, needed: int) -> list[drives.Drive]:
    """The drives as this computer lists them: by ``diskutil`` on a Mac, by the host elsewhere.
    ``needed`` is the size of what will be written on one of them."""
    here = tools.drives_host()
    if here is None:
        return drives.list_drives(tools.diskutil, needed=needed)
    # Windows: the letter of the work folder (``E:``). Its disk is not one to erase: the image
    # that would be written is on it.
    letter = PureWindowsPath(tools.work).drive.upper()
    return [
        dataclasses.replace(drive, refused="the installer works on it", why="work")
        if letter and not drive.refused and letter in drive.volumes
        else drive
        for drive in here.list_drives(needed)
    ]


def admit(start: Start, tools: Tools) -> None:
    """Refuse, before anything is done, what cannot be done."""
    if start.device:
        found_now = drives_now(tools, tools.size())
        found = [drive for drive in found_now if drive.device == start.device]
        if not found:
            raise InstallError(
                f"no drive is called {start.device}",
                hint="ask `drives` again: it may have been unplugged; a partition (disk4s1) is "
                "not a drive",
                code=EXIT_USAGE,
                key="not-a-drive",
            )
        drive = found[0]
        if drive.fingerprint != start.fingerprint:
            raise InstallError(
                f"{drive.device} is now another drive ({drive.name}): nothing was written",
                code=EXIT_REFUSED,
                key="another-drive",
            )
        if drive.refused:
            raise InstallError(
                f"{drive.device} ({drive.name}) cannot be written: {drive.refused}",
                code=EXIT_REFUSED,
                key="drive-refused",
            )
        drives.named(drive, start.name)
        _room(tools, tools.work, needed(tools, image_here=True, source=start.source), "the work")
        return
    if start.out.exists() or start.out.is_symlink():
        raise InstallError(
            f"{start.out} exists already",
            hint="give another name, or move it away",
            code=EXIT_REFUSED,
            key="exists",
        )
    _room(tools, start.out.parent, DISK_ROOM, "the disk image")
    _room(tools, tools.work, needed(tools, image_here=False, source=start.source), "the work")
    try:
        start.out.parent.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        raise InstallError(
            f"{start.out.parent} cannot be made: {error.strerror}",
            hint="choose a folder that is there",
            code=EXIT_REFUSED,
            key="not-allowed",
        ) from None


def _room(tools: Tools, folder: Path, size: int, what: str) -> None:
    free = tools.free(folder)
    if free < size:
        raise InstallError(
            f"{what} needs {human(size)} free in {folder}, and there is {human(free)}",
            hint="free some space, or choose another folder",
            code=EXIT_MISSING,
            key="room",
        )


def needed(tools: Tools, *, image_here: bool, source: Path | None) -> int:
    """Bytes that the work folder still needs: the restore image if it is not there, its opening
    if it was not done, the volumes, and the disk image unless it goes elsewhere."""
    total = 0
    if source is None and tools.find_ipsw(places(tools)) is None:
        total += media.IPSW_SIZE
    opened = tools.work / OPENED
    if not tools.opened(opened):
        there = sum(path.stat().st_size for path in opened.glob("*") if path.is_file())
        total += max(0, image.ROOM - VOLUMES_ROOM - DISK_ROOM - there)
    return total + VOLUMES_ROOM + (DISK_ROOM if image_here else 0)


def plan(start: Start, tools: Tools, reuse: bool) -> list[str]:
    """The stages that have something to do, in order: what ``start`` answers and what the job
    walks."""
    found = start.source
    if found is None:
        found = tools.find_ipsw(places(tools))
    stages = []
    if start.radio and not tools.radio_here(tools.work / "radio"):
        stages.append("radio")
    if found is None:
        stages += ["download", "check"]
    elif not tools.checked(found):
        stages.append("check")
    if not reuse:
        stages += MAKING
    if start.device:
        stages += ["write", "read-back"]
    return stages


def refused(error: BaseException, hide: Hider = _same, stage: str = "") -> dict[str, object]:
    """The ``error`` of the protocol for what was raised: a word of the window when there is
    one, else the stage of the work that failed, and the sentences of the installer always."""
    if isinstance(error, InstallError):
        return {
            "key": error.key or stage or KEYS_BY_CODE.get(error.code, "failed"),
            "text": hide(str(error))[:LOG_SIZE],
            "hint": hide(error.hint)[:LOG_SIZE],
            "code": error.code,
        }
    if isinstance(error, OSError):
        keys = {errno.ENOSPC: "room", errno.EACCES: "not-allowed", errno.EPERM: "not-allowed"}
        text = hide(f"{type(error).__name__}: {error}")[:LOG_SIZE]
        key = keys.get(error.errno or 0, stage or "failed")
        return {"key": key, "text": text, "hint": "", "code": EXIT_ERROR}
    text = hide(f"{type(error).__name__}: {error}")[:LOG_SIZE]
    return {
        "key": "internal",
        "text": text,
        "hint": "please tell the project, with the log above",
        "code": EXIT_ERROR,
    }


# ---- the job ----


class Stopped(BaseException):
    """The job was told to stop (``stop``, or the engine's end): the cleaning of each step runs."""


class Emitter:
    """The job's listener, and its events: one JSON object a line on the job's real stdout, the
    password kept out of every word."""

    def __init__(self, write: Writer) -> None:
        self.write, self.secret, self.stage = write, "", ""
        self.lock = threading.Lock()

    def hide(self, text: str) -> str:
        return text.replace(self.secret, "••••") if self.secret else text

    def event(self, name: str, **fields: object) -> None:
        line = json.dumps({"event": name, **fields}, ensure_ascii=False)
        try:
            with self.lock:
                self.write(line)
        except OSError:
            pass  # the engine is gone: nobody reads the events any more

    def say(self, message: str) -> None:
        self.event("log", text=self.hide(message)[:LOG_SIZE])

    def warn(self, message: str) -> None:
        self.say(f"warning: {message}")

    def progress(self, what: str, done: int, total: int) -> None:
        self.event("progress", key=self.stage, done=done, total=total)

    def enter(self, stage: str) -> None:
        """A stage begins: it is the key of the progress that comes, and the stage of a failure."""
        if stage != self.stage:
            self.stage = stage
            self.event("stage", key=stage)


def run_job(line: str, write: Writer, tools: Tools) -> int:
    """The work of one ``start``: stages, logs and progress as events, and one ``finished`` at
    the end, whatever happened. Returns the exit code of the child."""
    emit, before, code = Emitter(write), common.hearing(), 0
    common.listen(emit)
    started = time.monotonic()
    try:
        document = loads(line)
        emit.secret = secret_of(document)
        start = parse_start(document, tools)
        _work(start, digest_of(start, tools.manifest(tools.kit), tools.size()), emit, tools)
        seconds = int(time.monotonic() - started)
        emit.event("finished", ok=True, target=start.target, seconds=seconds)
    except InstallError as error:
        code = error.code
        emit.say(f"error: {error}")
        why = refused(error, emit.hide, emit.stage)
        emit.event("finished", ok=False, error=why, stage=emit.stage)
    except (Stopped, KeyboardInterrupt):
        code = 130
        emit.event("finished", ok=False, error=STOPPED, stage=emit.stage)
    except BaseException as error:
        code = EXIT_ERROR
        for piece in traceback.format_exc().splitlines():
            emit.say(piece)
        why = refused(error, emit.hide, emit.stage)
        emit.event("finished", ok=False, error=why, stage=emit.stage)
    finally:
        common.listen(before)
    return code


def _work(start: Start, digest: str, emit: Emitter, tools: Tools) -> None:
    """The stages in order, each begun by an explicit call: the progress takes the key of the
    stage that is on."""
    folder = tools.work / FOLDER
    folder.mkdir(parents=True, exist_ok=True)
    reuse = bool(start.device) and start.out.is_file()
    stages = plan(start, tools, reuse)
    emit.enter(stages[0])
    firmware: dict[str, Path] = {}
    if start.radio:
        if "radio" in stages:
            tools.radio_download(tools.work / "radio")
        firmware = tools.radio_files(tools.work / "radio")
    for note in image.radio_notes(firmware):
        common.say(note)
    source = start.source
    if "download" in stages:

        def checking(path: Path) -> None:
            emit.enter("check")
            tools.check_ipsw(path)

        emit.enter("download")
        source = tools.download_ipsw(tools.work, checking=checking)
    if source is None:
        source = tools.find_ipsw(places(tools))
        if source is None:  # the download brings it: this is only if something else went by
            raise InstallError(f"{media.IPSW_NAME} is not in {tools.work}", code=EXIT_MISSING)
    if "check" in stages and "download" not in stages:
        emit.enter("check")
        tools.check_ipsw(source)
    if reuse:
        emit.enter("disk")  # made in this session for these answers: checked again, not made again
        tools.verify(start.out)
    else:
        request = image.Request(
            kit=tools.kit,
            work=folder,
            out=start.out,
            size=image.DEFAULT_SIZE,
            profile="strict",
            local_network=start.local_network,
            second_screen=start.second_screen,
            ipsw=source,
            media=None,
            radio=firmware,
            choices=lambda: start.choices,
            opened=tools.work / OPENED,
            on_step=lambda step: emit.enter(STAGE_OF.get(step, "disk")),
        )
        tools.make(request)
        if start.device:
            (folder / MARK).write_text(json.dumps({"digest": digest}) + "\n", encoding="utf-8")
    here = tools.drives_host()
    if start.device and here is not None:
        _write_by_host(start, emit, tools, here, folder)
        return
    if start.device:

        def opening(path: str) -> AbstractContextManager[BinaryIO]:
            # made at the opening: macOS asks for its password then, not before
            return tools.opener(lambda: emit.event("asks-password"))(path)

        drives.write_on_drive(
            start.out,
            start.device,
            start.fingerprint,
            tools.diskutil,
            opening,
            unmount_first=lambda device: tools.unmount(device, again="start again"),
            stage=emit.enter,
        )
        try:
            tools.eject(start.device)
        except InstallError as error:
            common.warn(
                f"{start.device} is written and read back, but was not ejected ({error}): "
                "eject it yourself before you unplug it"
            )
        _forget(folder)


def _write_by_host(start: Start, emit: Emitter, tools: Tools, here: Host, folder: Path) -> None:
    """The writing of a drive off a Mac, by the host of the system: it lists the drive again,
    takes it from the system, opens it (as administrator on Windows, where the application is
    started so: no password is asked here), writes it and reads it back. No ``diskutil`` and no
    ``authopen`` are run."""
    drives.write_on_drive(
        start.out, start.device, start.fingerprint, stage=emit.enter, current_host=here
    )
    if not here.eject(start.device):
        common.warn(
            f"{start.device} is written and read back, and is still connected: wait until its "
            "light is still, then unplug it"
        )
    _forget(folder)


def _forget(folder: Path) -> None:
    """The image of a drive that was written, and its mark: the next start makes one anew."""
    (folder / IMAGE).unlink(missing_ok=True)
    (folder / MARK).unlink(missing_ok=True)


def _marked(path: Path) -> str:
    """The digest that the mark beside the image carries, or nothing."""
    try:
        return str(json.loads(path.read_text(encoding="utf-8"))["digest"])
    except (OSError, ValueError, KeyError, TypeError):
        return ""


# ---- the child ----


class Handle:
    """What the engine needs of the job it started: whether it lives, how to end it, and what it
    returned when it is gone."""

    def alive(self) -> bool:
        raise NotImplementedError

    def terminate(self) -> None:
        raise NotImplementedError

    def kill(self) -> None:
        raise NotImplementedError

    def code(self) -> int | None:
        return None

    def close(self) -> None:
        """The job is gone: what it left is let go."""


PROGRAM = (  # the child starts the kit's own command line, and nothing of the folder around
    "import sys\n"
    "sys.path.insert(0, sys.argv.pop(1))\n"
    "from tools.installer.cli import main\n"
    "raise SystemExit(main(sys.argv[1:]))\n"
)


class Child(Handle):
    """The job as a child process, alone in its process group: a signal to the group reaches all
    of it, ``hdiutil``, ``cp`` and ``authopen`` included."""

    def __init__(self, process: subprocess.Popen[bytes]) -> None:
        self.process = process
        self.left = 2  # the pipes that are not at their end yet
        self.lock = threading.Lock()

    def alive(self) -> bool:
        return self.process.poll() is None

    def _signal(self, number: int) -> None:
        # the group is gone already, or (EPERM, macOS) its last process is dead and not waited for
        with contextlib.suppress(ProcessLookupError, PermissionError):
            os.killpg(self.process.pid, number)

    def terminate(self) -> None:
        self._signal(signal.SIGTERM)

    def kill(self) -> None:
        self._signal(signal.SIGKILL)

    def code(self) -> int | None:
        return self.process.returncode

    def close(self) -> None:
        assert self.process.stdin is not None
        self.process.stdin.close()  # its end of the pipe: the child's signal that it is over
        self.process.wait()


class Kernel:
    """The calls of ``kernel32`` that a job object needs, by ``ctypes``: ``argtypes`` and
    ``restype`` declared, handles of 64 bits. The tests give one that calls nothing."""

    CREATE_NO_WINDOW = 0x08000000  # creation flags of a process: a console program without a
    CREATE_NEW_PROCESS_GROUP = 0x00000200  # console window, in a process group of its own (where
    # Ctrl-C is disabled: the stop of the job goes by its line ``stop``, never by Ctrl-C)
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000
    JOB_OBJECT_EXTENDED_LIMIT_INFORMATION = 9
    PROCESS_SET_QUOTA = 0x0100  # what AssignProcessToJobObject asks of its process handle
    PROCESS_TERMINATE = 0x0001

    def __init__(self) -> None:
        import ctypes  # Windows alone: imported here, so that the module imports elsewhere

        self.ctypes = ctypes
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]

        class BASIC_LIMIT_INFORMATION(ctypes.Structure):
            _fields_ = [
                ("PerProcessUserTimeLimit", ctypes.c_int64),
                ("PerJobUserTimeLimit", ctypes.c_int64),
                ("LimitFlags", ctypes.c_uint32),
                ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t),
                ("ActiveProcessLimit", ctypes.c_uint32),
                ("Affinity", ctypes.c_size_t),
                ("PriorityClass", ctypes.c_uint32),
                ("SchedulingClass", ctypes.c_uint32),
            ]

        class IO_COUNTERS(ctypes.Structure):
            _fields_ = [
                (name, ctypes.c_uint64)
                for name in (
                    "ReadOperationCount",
                    "WriteOperationCount",
                    "OtherOperationCount",
                    "ReadTransferCount",
                    "WriteTransferCount",
                    "OtherTransferCount",
                )
            ]

        class EXTENDED_LIMIT_INFORMATION(ctypes.Structure):
            _fields_ = [
                ("BasicLimitInformation", BASIC_LIMIT_INFORMATION),
                ("IoInfo", IO_COUNTERS),
                ("ProcessMemoryLimit", ctypes.c_size_t),
                ("JobMemoryLimit", ctypes.c_size_t),
                ("PeakProcessMemoryUsed", ctypes.c_size_t),
                ("PeakJobMemoryUsed", ctypes.c_size_t),
            ]

        self.EXTENDED = EXTENDED_LIMIT_INFORMATION
        k32 = self.kernel32
        k32.CreateJobObjectW.restype = ctypes.c_void_p
        k32.CreateJobObjectW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
        k32.SetInformationJobObject.restype = ctypes.c_int
        k32.SetInformationJobObject.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_void_p,
            ctypes.c_uint32,
        ]
        k32.AssignProcessToJobObject.restype = ctypes.c_int
        k32.AssignProcessToJobObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        k32.TerminateJobObject.restype = ctypes.c_int
        k32.TerminateJobObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        k32.OpenProcess.restype = ctypes.c_void_p
        k32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        k32.CloseHandle.restype = ctypes.c_int
        k32.CloseHandle.argtypes = [ctypes.c_void_p]

    def _handle(self, job: int | None) -> Any:
        assert job is not None
        return self.ctypes.c_void_p(job)

    def create_job(self) -> int | None:
        """The handle of a new job, or ``None`` when Windows would not make one."""
        return self.kernel32.CreateJobObjectW(None, None) or None

    def set_kill_on_close(self, job: int | None) -> bool:
        """Set ``JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`` on the job."""
        ctypes = self.ctypes
        info = self.EXTENDED()
        info.BasicLimitInformation.LimitFlags = Kernel.JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        return bool(
            self.kernel32.SetInformationJobObject(
                self._handle(job),
                Kernel.JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
                ctypes.byref(info),
                ctypes.sizeof(info),
            )
        )

    def assign(self, job: int | None, process: subprocess.Popen[bytes]) -> bool:
        """Put ``process`` in the job. A handle of the process is opened here, by its number,
        with the two rights the call asks for (``PROCESS_SET_QUOTA`` and ``PROCESS_TERMINATE``):
        the least it needs, and no private name of ``subprocess`` is read."""
        ctypes = self.ctypes
        handle = self.kernel32.OpenProcess(
            Kernel.PROCESS_SET_QUOTA | Kernel.PROCESS_TERMINATE, 0, process.pid
        )
        if not handle:
            return False
        try:
            return bool(
                self.kernel32.AssignProcessToJobObject(self._handle(job), ctypes.c_void_p(handle))
            )
        finally:
            self.kernel32.CloseHandle(ctypes.c_void_p(handle))

    def terminate(self, job: int | None) -> bool:
        """End every process of the job."""
        return bool(self.kernel32.TerminateJobObject(self._handle(job), 1))

    def close(self, job: int) -> bool:
        return bool(self.kernel32.CloseHandle(self.ctypes.c_void_p(job)))


class JobObject:
    """A job of Windows that holds the child of a ``start`` and all its own children (``curl``).
    ``KILL_ON_JOB_CLOSE`` is set on it: when the engine dies its handle closes with it, and
    every process of the job ends. The tests give a ``kernel`` that calls nothing."""

    def __init__(self, kernel: Kernel) -> None:
        self.kernel = kernel
        handle = kernel.create_job()
        if handle is None:
            raise OSError("CreateJobObject failed: Windows made no job")
        self.handle: int | None = handle

    def limit(self) -> None:
        """Ask that the end of the handle ends the job."""
        if not self.kernel.set_kill_on_close(self.handle):
            raise OSError("SetInformationJobObject failed")

    def take(self, process: subprocess.Popen[bytes]) -> None:
        """Put ``process`` in the job."""
        if not self.kernel.assign(self.handle, process):
            raise OSError("AssignProcessToJobObject failed")

    def terminate(self) -> None:
        """End every process of the job. May be asked again: the engine does so at each turn of
        its loop until the child is gone."""
        if self.handle is not None:
            self.kernel.terminate(self.handle)

    def close(self) -> None:
        """The job is gone: its handle is let go."""
        if self.handle is not None:
            self.kernel.close(self.handle)
            self.handle = None


class WinChild(Child):
    """The job as a child in a job of Windows: the line ``stop`` on its standard input ends it
    (every ``finally`` of the steps runs), and the end of the job kills it and all that it
    started."""

    def __init__(self, process: subprocess.Popen[bytes], job: JobObject) -> None:
        super().__init__(process)
        self.job = job

    def terminate(self) -> None:
        assert self.process.stdin is not None
        with contextlib.suppress(OSError, ValueError):  # gone already: the pipes ended
            self.process.stdin.write(b"stop\n")
            self.process.stdin.flush()

    def kill(self) -> None:
        with contextlib.suppress(OSError):
            self.job.terminate()

    def close(self) -> None:
        try:
            super().close()
        finally:
            self.job.close()


def spawn_child(line: str, events: queue.Queue[tuple[str, str]], tools: Tools) -> Handle:
    """The job in a child of its own, by the Python that runs the engine: the request on its
    stdin (which stays open: its end is the engine's end), its events on its stdout and its stray
    words on its stderr. On a Mac and Linux it is alone in its process group, and a signal to
    the group reaches all of it; on Windows, where there is neither, it is in a job object that
    ends it and its own children with the engine."""
    if WINDOWS:
        return _spawn_windows(line, events, tools)
    process = subprocess.Popen(
        [sys.executable, "-I", "-B", "-c", PROGRAM, str(tools.kit), "job"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=str(tools.kit),
        start_new_session=True,
    )
    assert process.stdin is not None and process.stdout is not None and process.stderr is not None
    process.stdin.write((line + "\n").encode("utf-8"))
    process.stdin.flush()
    child = Child(process)
    _pumps(process, child, events)
    return child


def _spawn_windows(line: str, events: queue.Queue[tuple[str, str]], tools: Tools) -> Handle:
    """``spawn_child`` on Windows. The child is created running and put in its job just after:
    the race is taken as it is, not closed by a suspended start (which needs the handle of the
    child's main thread, that ``subprocess.Popen`` closes as soon as the child is launched). The
    child's first act is to read one whole line of its standard input, and nothing is started
    before that line is whole, so no grandchild is to be expected outside the job. The folder
    of the work that the engine chose is said to the child in its environment: no password is
    ever there."""
    assert KERNEL is not None
    job = JobObject(KERNEL)
    job.limit()
    try:
        process = subprocess.Popen(
            [sys.executable, "-I", "-B", "-c", PROGRAM, str(tools.kit), "job"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(tools.kit),
            env={**os.environ, WORK_OF_ENGINE: str(tools.work)},
            creationflags=Kernel.CREATE_NO_WINDOW | Kernel.CREATE_NEW_PROCESS_GROUP,
        )
    except BaseException:
        job.close()
        raise
    try:
        job.take(process)
        assert process.stdin is not None
        process.stdin.write((line + "\n").encode("utf-8"))
        process.stdin.flush()
    except BaseException:
        process.kill()  # outside the job, or not asked anything: it must not outlive this
        process.wait()
        job.close()
        raise
    child = WinChild(process, job)
    _pumps(process, child, events)
    return child


def _pumps(
    process: subprocess.Popen[bytes], child: Child, events: queue.Queue[tuple[str, str]]
) -> None:
    """The threads that read the child's two pipes into the engine's queue."""
    for kind, pipe in (("event", process.stdout), ("log", process.stderr)):
        assert pipe is not None
        threading.Thread(target=_pump, args=(pipe, kind, events, child), daemon=True).start()


KERNEL: Kernel | None = None  # set by ``serve`` on Windows; the tests give one that calls nothing


def _pump(pipe: BinaryIO, kind: str, events: queue.Queue[tuple[str, str]], child: Child) -> None:
    """The lines of one of the child's pipes go to the engine's queue; when the last pipe ends,
    the job is gone."""
    with pipe:
        while True:
            line = pipe.readline(LIMIT + 1)
            if not line:
                break
            text = line.decode("utf-8", "replace").rstrip("\r\n")
            if text.strip():
                events.put((kind, text[:LOG_SIZE] + ("…" if len(text) > LOG_SIZE else "")))
    with child.lock:
        child.left -= 1
        gone = child.left == 0
    if gone:
        events.put(("gone", ""))


_stopping = False


def _stop(_number: int, _frame: object) -> None:
    """SIGTERM is ``stop``: an exception, so that every ``finally`` and ``with`` of the steps runs
    its cleaning. The first one only: a second would cut that cleaning short."""
    global _stopping
    if not _stopping:
        _stopping = True
        raise Stopped()


def _interrupt_main(number: signal.Signals) -> None:
    """Simulate the signal ``number`` in the main thread, from the thread that watches the
    engine's pipe: what Windows has instead of a signal to the job itself. The main thread runs
    the handler of that signal at its next instruction, as after a real signal: ``_stop``, which
    ``job`` sets, raises ``Stopped`` there. (Python 3.9 knows no number: it simulates SIGINT,
    whose default raises ``KeyboardInterrupt``, that ``run_job`` takes as a stop too.)"""
    import _thread

    if sys.version_info >= (3, 10):  # noqa: UP036 -- a kit may run on 3.9
        _thread.interrupt_main(number)
    else:
        _thread.interrupt_main()


def _stop_asked() -> None:
    """End the job as a ``stop`` does, from the thread that watches the engine's pipe. On a Mac
    and on Linux the job signals itself and ``_stop`` raises where the work is. On Windows
    ``os.kill`` with SIGTERM would end the process at once (``TerminateProcess``, says the
    documentation of Python), and no ``finally`` would run: the main thread is interrupted
    instead (``_interrupt_main``)."""
    if not WINDOWS:
        os.kill(os.getpid(), signal.SIGTERM)
        return
    _interrupt_main(signal.SIGTERM)


def _watch(wire: int, done: threading.Event) -> None:
    """The engine's end is the job's: its pipe closes when it dies, killed or not. On Windows the
    engine writes the line ``stop`` on the pipe for a ``stop`` of the window: the job ends the
    same way, and every ``finally`` runs. Elsewhere the engine writes nothing on it."""
    try:
        while True:
            piece = os.read(wire, 4096)
            if not piece:
                break
            if WINDOWS and b"stop" in piece:
                break
    except OSError:
        pass
    if not done.is_set():
        _stop_asked()


def job(wire: int, write: Writer, *, tools: Tools | None = None) -> int:
    """What the child runs: the request is the first line of ``wire``, and the end of ``wire``
    (the engine's end) ends the job. On Windows the line ``stop`` on ``wire`` ends it too. The
    handler of SIGTERM is set on every system: on Windows the watcher simulates that signal in
    the main thread, and the handler is what raises ``Stopped`` there."""
    with os.fdopen(os.dup(wire), "rb") as pipe:
        line = pipe.readline(LIMIT + 1)
    if not line.endswith(b"\n"):
        return 0  # nothing was asked: the engine is gone already
    done = threading.Event()
    signal.signal(signal.SIGTERM, _stop)
    threading.Thread(target=_watch, args=(wire, done), daemon=True).start()
    code = 0
    try:
        given = tools if tools is not None else Tools.given()
        code = run_job(line.decode("utf-8", "replace"), write, given)
    except Stopped:  # the end of the pipe came between the last event and here
        code = 130
    finally:
        done.set()
        if not WINDOWS:
            # On Windows the C library makes a close wait for the read that ``_watch`` is in, and
            # that read ends with the engine: the job would never end. Its own end closes the pipe.
            os.close(wire)
    return code


# ---- the engine ----


class Leave(BaseException):
    """A signal to the engine (its terminal closing, a kill): it ends as after ``quit``."""


class Later(Exception):
    """The answer of a request waits for the job to end."""


class Engine:
    """Reads the requests, answers them, and minds the job."""

    def __init__(
        self,
        out: Writer,
        tools: Tools,
        spawn: Callable[[str, queue.Queue[tuple[str, str]], Tools], Handle],
    ) -> None:
        self.out, self.tools, self.spawn = out, tools, spawn
        self.queue: queue.Queue[tuple[str, str]] = queue.Queue()
        self.job: Handle | None = None
        self.stops: list[int | None] = []  # the ``stop`` requests that wait for the end
        self.quits: list[int | None] = []  # the ``quit`` requests that wait for the end
        self.salt = os.urandom(16)  # the mark of a password is good for this engine only
        self.made: tuple[str, str] | None = None  # (digest, mark) of the last start's answers
        self.finished = False  # whether the job said ``finished`` itself
        self.stage = ""  # the stage the job was in
        self.stopped = False  # whether the engine is what ended the job
        self.stopping: float | None = None  # when the group was told to end
        self.dead_since: float | None = None  # when the child was first seen dead
        self.exactly: list[Path] = []  # the files whose attached images a stopped job may leave
        self.leaving = False
        self.code = 0

    def loop(self) -> int:
        try:
            self._loop()
        except (Leave, KeyboardInterrupt):
            self.leaving, self.code = True, 130
        except OSError:
            self.leaving, self.code = True, EXIT_ERROR  # the shell is gone: nothing can be said
        finally:
            self._end_job()
            self._leave_nothing()
        return self.code

    def _leave_nothing(self) -> None:
        """An image kept for a second writing is good for this engine only (the mark of its password
        goes with it): it would take its 26 GB for nothing."""
        if self.made is not None:
            with contextlib.suppress(OSError):
                _forget(self.tools.work / FOLDER)

    def _loop(self) -> None:
        while not (self.leaving and self.job is None):
            try:
                kind, text = self.queue.get(timeout=0.1)
            except queue.Empty:
                kind, text = "", ""
            if kind == "request":
                self._request(text)
            elif kind == "long":
                self._answer(None, error=refused(Bad("the line is over a megabyte")))
            elif kind == "eof":
                self.leaving = True
                if self.job is not None:
                    self._tell_end()
            elif kind == "event":
                self._event(text)
            elif kind == "log":
                self._emit({"event": "log", "text": text})
            elif kind == "gone":
                self._gone()
            self._mind()

    def _end_job(self) -> None:
        """However the engine leaves, the job does not outlive it."""
        job, self.job = self.job, None
        if job is None:
            return
        if job.alive():
            job.terminate()
            limit = time.monotonic() + GRACE
            while job.alive() and time.monotonic() < limit:
                time.sleep(0.05)
            if job.alive():
                job.kill()
            while job.alive():
                time.sleep(0.05)
        job.close()

    def read_requests(self, stdin: BinaryIO) -> None:
        """One line of the input at a time; the end of it is a ``quit`` without an answer."""
        first = True
        while True:
            line = stdin.readline(LIMIT + 1)
            if first:  # .NET may begin the pipe with the mark of UTF-8 (a Windows set to it)
                line, first = line.removeprefix(BOM), False
            if not line:
                self.queue.put(("eof", ""))
                return
            if len(line) > LIMIT and not line.endswith(b"\n"):
                while line and not line.endswith(b"\n"):
                    line = stdin.readline(LIMIT)
                self.queue.put(("long", ""))
                continue
            self.queue.put(("request", line.decode("utf-8", "replace").rstrip("\r\n")))

    def _emit(self, document: Mapping[str, object]) -> None:
        self.out(json.dumps(document, ensure_ascii=False))

    def _answer(
        self,
        who: int | None,
        result: Mapping[str, object] | None = None,
        error: Mapping[str, object] | None = None,
    ) -> None:
        if error is None:
            self._emit({"id": who, "ok": True, "result": dict(result or {})})
        else:
            self._emit({"id": who, "ok": False, "error": dict(error)})

    def _event(self, text: str) -> None:
        """An event of the job, said again as it came; one that is not an event is a log."""
        try:
            document = json.loads(text)
            name = document.get("event") if isinstance(document, dict) else None
            if not isinstance(name, str):
                raise ValueError("not an event")
        except ValueError:
            self._emit({"event": "log", "text": text[:LOG_SIZE]})
            return
        if name == "finished":
            self.finished = True
        elif name == "stage":
            self.stage = str(document.get("key", ""))
        self.out(text)

    def _request(self, text: str) -> None:
        who, hide = None, _hider("")
        try:
            document = loads(text)
            who = identifier(document)
            do = document.get("do")
            if not isinstance(do, str):
                raise Bad("the request has no 'do'")
            if do not in REQUESTS:
                raise Bad(f"no request is called {do[:40]!r}")
            hide = _hider(secret_of(document))
            result = self._dispatch(do, document, text)
        except Later:
            return
        except InstallError as error:
            self._answer(who, error=refused(error, hide))
        except Exception as error:
            for piece in traceback.format_exc().splitlines():
                self._emit({"event": "log", "text": hide(piece)[:LOG_SIZE]})
            self._answer(who, error=refused(error, hide))
        else:
            self._answer(who, result)

    def _dispatch(self, do: str, document: Mapping[str, object], text: str) -> dict[str, object]:
        if do == "look":
            return self._look(document, text)
        if do == "choices":
            return self._choices(document, text)
        if do == "check":
            return self._check(document, text)
        if do == "drives":
            return self._drives(document, text)
        if do == "start":
            return self._start(document, text)
        if do == "stop":
            return self._stop(document, text)
        return self._quit(document, text)

    def _look(self, _document: Mapping[str, object], _text: str) -> dict[str, object]:
        tools = self.tools
        manifest = tools.manifest(tools.kit)
        macos = cast(Mapping[str, str], manifest["macos"])
        found = tools.find_ipsw(places(tools))
        found = found if found is not None and found.is_file() else None
        here = tools.drives_host()
        if here is None:  # a Mac: as ever
            system = SYSTEMS["darwin"]
            mac: dict[str, object] | None = {
                "version": platform.mac_ver()[0],
                "arm64": platform.machine() == "arm64",
            }
            missing: list[str] = [name for name, place in TOOLS if not os.access(place, os.X_OK)]
            computer = hosts.host().computer().said()
        else:
            system = "windows" if WINDOWS else SYSTEMS.get(sys.platform, "linux")
            mac = None
            missing = list(here.missing_tools())
            computer = here.computer().said()
        image_info: dict[str, object] | None = None
        if found is not None:
            image_info = {"path": str(found), "checked": tools.checked(found)}
        return {
            "kit": {
                "version": manifest["version"],
                "macos": macos["version"],
                "build": macos["build"],
            },
            "system": system,
            "computer": computer,
            "mac": mac,
            "missing": missing,
            "image": image_info,
            "image_size": media.IPSW_SIZE,
            "image_name": media.IPSW_NAME,
            "image_host": urlsplit(media.IPSW_URL).netloc,
            "radio": {
                "have": tools.radio_here(tools.work / "radio"),
                "size": radio.TOTAL_SIZE,
                "count": len(radio.FILES),
                "hosts": sorted({urlsplit(entry.url).netloc for entry in radio.FILES}),
            },
            "room": {
                "free": tools.free(tools.work),
                "needed": needed(tools, image_here=True, source=None),
                "folder": str(tools.work),
            },
            "disk_size": self.tools.size(),
        }

    def _choices(self, _document: Mapping[str, object], _text: str) -> dict[str, object]:
        defaults = settings.mac_defaults()
        return {
            "defaults": defaults,
            "keyboards": list(rootfs.KEYBOARDS),
            "timezones": list(settings.zones()),
            "languages": settings.languages(defaults["language"]),
        }

    def _check(self, document: Mapping[str, object], _text: str) -> dict[str, object]:
        problems, _ = settings.check_settings(
            _object(document, "settings"), settings.mac_defaults()
        )
        return {"problems": [{"field": p.field, "key": p.key, "text": p.text} for p in problems]}

    def _drives(self, document: Mapping[str, object], _text: str) -> dict[str, object]:
        wanted = document.get("needed", self.tools.size())
        if isinstance(wanted, bool) or not isinstance(wanted, int) or wanted < 0:
            raise Bad("'needed' is not a number of bytes")
        drives_out = []
        for drive in drives_now(self.tools, wanted):
            refusal: dict[str, str] | None = None
            if drive.refused:
                refusal = {"key": drive.why, "text": drive.refused}
            drives_out.append(
                {
                    "device": drive.device,
                    "name": drive.name,
                    "size": drive.size,
                    "bus": drive.bus,
                    "volumes": list(drive.volumes),
                    "fingerprint": drive.fingerprint,
                    "refused": refusal,
                }
            )
        return {"drives": drives_out}

    def _start(self, document: Mapping[str, object], text: str) -> dict[str, object]:
        if self.job is not None or self.leaving:
            raise InstallError(
                "work is going on already: stop it first, or wait",
                code=EXIT_USAGE,
                key="busy",
            )
        tools = self.tools
        start = parse_start(document, tools)
        admit(start, tools)
        digest = digest_of(start, tools.manifest(tools.kit), tools.size())
        reuse = self._set_apart(start, digest, secret_of(document))
        stages = plan(start, tools, reuse)
        self.job = self.spawn(text, self.queue, tools)
        self.finished, self.stage, self.stopped = False, "", False
        self.stopping = self.dead_since = None
        self.stops.clear()
        self.exactly = [] if start.device else [start.out]
        return {"stages": [{"key": key, "weight": WEIGHTS[key]} for key in stages]}

    def _set_apart(self, start: Start, digest: str, secret: str) -> bool:
        """Forget what the work folder keeps from other answers. Says whether the image that is
        there was made for these very ones, password included: that cannot be known after the
        engine restarted, for the password is in no file."""
        mark = hashlib.sha256(self.salt + secret.encode()).hexdigest()
        same = self.made == (digest, mark)
        self.made = (digest, mark)
        folder = self.tools.work / FOLDER
        if not same:
            image.State(folder).forget("macos")
        if not start.device:
            return False
        out = folder / IMAGE
        if out.is_symlink() or (out.exists() and not out.is_file()):
            raise InstallError(
                f"{out} is not a regular file",
                hint="move it away, then start again",
                code=EXIT_REFUSED,
                key="exists",
            )
        keep = same and out.is_file() and _marked(folder / MARK) == digest
        if not keep:
            _forget(folder)
        return keep

    def _stop(self, document: Mapping[str, object], _text: str) -> dict[str, object]:
        if self.job is None:
            return {}
        self._tell_end()
        self.stops.append(identifier(document))
        raise Later()

    def _quit(self, document: Mapping[str, object], _text: str) -> dict[str, object]:
        self.leaving = True
        if self.job is not None:
            self._tell_end()
            self.quits.append(identifier(document))
            raise Later()
        return {}

    def _tell_end(self) -> None:
        """End the job as ``stop`` does: SIGTERM to its group, SIGKILL five seconds later. A job
        that said ``finished`` is on its way out: it is not signalled, only killed if it lingers."""
        self.stopped = True
        if self.stopping is None:
            assert self.job is not None
            if not self.finished:
                self.job.terminate()
            self.stopping = time.monotonic()

    def _mind(self) -> None:
        job, now = self.job, time.monotonic()
        if job is None:
            return
        if not job.alive():
            # its pipes are still open: something of its group lives on
            self.dead_since = now if self.dead_since is None else self.dead_since
            if now - self.dead_since > GRACE:
                job.kill()
        elif self.stopping is not None and now - self.stopping > GRACE:
            job.kill()

    def _gone(self) -> None:
        """The job ended and all it had to say was said."""
        job, self.job = self.job, None
        if job is None:
            return
        self.stopping = self.dead_since = None
        code = job.code()
        job.close()
        if not self.finished:
            self._clean()
            if self.stopped:
                error: dict[str, object] = dict(STOPPED)
            else:
                error = {
                    "key": "internal",
                    "text": f"the job ended without a word (exit {code})",
                    "hint": "please tell the project, with the log above",
                    "code": EXIT_ERROR,
                }
            self._emit({"event": "finished", "ok": False, "error": error, "stage": self.stage})
        for who in self.stops:
            self._answer(who, {})
        self.stops.clear()
        if self.quits:
            for who in self.quits:
                self._answer(who, {})
            self.quits.clear()
            self.leaving = True

    def _clean(self) -> None:
        """What a job that did not end by itself left: images attached, temporary folders."""
        folder = self.tools.work / FOLDER
        left = self.tools.images(folder, self.exactly)
        left += self.tools.images(self.tools.work / OPENED, [])
        for device in dict.fromkeys(left):
            try:
                self.tools.detach(device)
            except InstallError:
                text = f"{device} is still attached by the job that was stopped: "
                text += f"hdiutil detach {device}"
                self._emit({"event": "log", "text": text})
            else:
                self._emit({"event": "log", "text": f"{device}, left attached, is detached"})
        for path in folder.glob("dpi5-*"):
            shutil.rmtree(path, ignore_errors=True)


@contextlib.contextmanager
def _signals() -> Iterator[None]:
    """SIGTERM, SIGINT and SIGHUP end the engine as ``quit`` does: its job is stopped first.
    Windows has no SIGHUP, and nothing sends SIGTERM to a console process there: its engine ends
    by the end of its standard input, which is watched always."""
    if WINDOWS:
        yield
        return
    numbers = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)
    before = {number: signal.getsignal(number) for number in numbers}
    for number in numbers:
        signal.signal(number, _leave)
    try:
        yield
    finally:
        for number, handler in before.items():
            signal.signal(number, handler)


def _leave(_number: int, _frame: object) -> None:
    raise Leave()


def _writer(stream: TextIO) -> Writer:
    def write(line: str) -> None:
        stream.write(line + "\n")
        stream.flush()

    return write


def kept_stdout() -> Writer:
    """The real standard output, kept for the protocol alone: from now on ``sys.stdout`` and fd 1
    are standard error, so that nothing stray (a print, a child) can mix with the protocol. Lines
    end with ``\\n`` alone on every system."""
    real = os.dup(1)
    os.dup2(2, 1)
    sys.stdout = sys.stderr
    return _writer(os.fdopen(real, "w", encoding="utf-8", buffering=1, newline="\n"))


def job_streams() -> tuple[int, Writer]:
    """For the child: the descriptor of the pipe from the engine, and the writer of its events.
    From then on the child's fd 0 is ``/dev/null`` (its own children must not read the engine's
    pipe), and its fd 1 and ``sys.stdout`` are standard error: the engine makes logs of it. Lines
    end with ``\\n`` alone on every system (``nul`` is the null device of Windows)."""
    events, wire = os.dup(1), os.dup(0)
    os.dup2(2, 1)
    null = os.open(os.devnull, os.O_RDONLY)
    os.dup2(null, 0)
    os.close(null)
    sys.stdout = sys.stderr
    return wire, _writer(os.fdopen(events, "w", encoding="utf-8", buffering=1, newline="\n"))


def serve(
    stdin: BinaryIO,
    out: Writer,
    *,
    tools: Tools | None = None,
    spawn: Spawner = spawn_child,
) -> int:
    """The engine: reads the requests of ``stdin`` until ``quit`` or its end, and answers on
    ``out``; the job of a ``start`` is started by ``spawn`` and never outlives the engine."""
    global KERNEL
    if WINDOWS and KERNEL is None:
        KERNEL = Kernel()  # the job objects of the children
    engine = Engine(out, tools if tools is not None else Tools.given(), spawn)
    threading.Thread(target=engine.read_requests, args=(stdin,), daemon=True).start()
    if threading.current_thread() is threading.main_thread():
        with _signals():
            return engine.loop()
    return engine.loop()
