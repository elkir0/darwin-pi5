"""What every step of the installer shares: errors, messages, commands, sizes, places.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import sys
import time
from collections.abc import Sequence
from pathlib import Path
from typing import BinaryIO, Protocol

CHUNK = 4 << 20

KIT = Path(__file__).resolve().parents[2]  # the folder of the kit, with the manifest
WORK = Path.home() / "darwin-pi5-work"
TOOLS = (
    ("hdiutil", "/usr/bin/hdiutil"),
    ("diskutil", "/usr/sbin/diskutil"),
    ("aea", "/usr/bin/aea"),
    ("openssl", "/usr/bin/openssl"),
    ("curl", "/usr/bin/curl"),
    ("newfs_apfs", "/sbin/newfs_apfs"),
    ("fsck_apfs", "/sbin/fsck_apfs"),
    ("fsck_msdos", "/sbin/fsck_msdos"),
)

EXIT_OK = 0
EXIT_ERROR = 1
EXIT_USAGE = 2
EXIT_MISSING = 3  # a tool, a file or free space is missing
EXIT_CHECK = 4  # a digest or a check is wrong
EXIT_REFUSED = 5  # refused for safety: a drive, a file of Apple's, personal data


class InstallError(Exception):
    """A step cannot go on. The message says what happened, ``hint`` what to do next, and ``key``
    is the word of the installer's window for it when it has one (tools/window/README.md)."""

    def __init__(
        self, message: str, *, hint: str = "", code: int = EXIT_ERROR, key: str = ""
    ) -> None:
        super().__init__(message)
        self.hint = hint
        self.code = code
        self.key = key


class Listener(Protocol):
    """Who gets the messages instead of the terminal: the engine of the window."""

    def say(self, message: str) -> None: ...

    def warn(self, message: str) -> None: ...

    def progress(self, what: str, done: int, total: int) -> None: ...


_listener: Listener | None = None


def listen(who: Listener | None) -> None:
    """From now on ``say``, ``warn`` and ``Progress`` go to ``who``; with ``None`` they print as
    before."""
    global _listener
    _listener = who


def hearing() -> Listener | None:
    """The listener that is set, if any."""
    return _listener


def say(message: str) -> None:
    if _listener is None:
        print(message, flush=True)
    else:
        _listener.say(message)


def warn(message: str) -> None:
    if _listener is None:
        print(f"warning: {message}", file=sys.stderr, flush=True)
    else:
        _listener.warn(message)


def human(size: int) -> str:
    """A size as drives are sold: powers of ten."""
    value = float(size)
    for unit in ("bytes", "kB", "MB", "GB"):
        if value < 1000:
            return f"{value:.0f} {unit}" if unit == "bytes" else f"{value:.1f} {unit}"
        value /= 1000
    return f"{value:.1f} TB"


SIZE_SUFFIXES = {"": 1, "k": 10**3, "m": 10**6, "g": 10**9, "t": 10**12}


def parse_size(text: str) -> int:
    """``60g`` is 60,000,000,000 bytes; a bare number is in bytes."""
    lowered = text.strip().lower().removesuffix("b")
    digits = lowered.rstrip("kmgt")
    suffix = lowered[len(digits) :]
    if not digits.isdigit() or suffix not in SIZE_SUFFIXES:
        raise InstallError(f"{text!r} is not a size (examples: 60g, 512m)", code=EXIT_USAGE)
    return int(digits) * SIZE_SUFFIXES[suffix]


def run(
    command: Sequence[str | os.PathLike[str]],
    *,
    what: str,
    data: bytes | None = None,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
) -> bytes:
    """Run a command, return what it prints, or raise with its last lines."""
    words = [os.fspath(word) for word in command]
    try:
        done = subprocess.run(words, input=data, capture_output=True, cwd=cwd, env=env)
    except FileNotFoundError:
        raise InstallError(
            f"{what}: {words[0]} is not on this computer",
            hint="run `doctor` to see which tools are missing",
            code=EXIT_MISSING,
        ) from None
    if done.returncode:
        text = (done.stderr + done.stdout).decode("utf-8", "replace").strip()
        tail = "\n  ".join(text.splitlines()[-8:])
        raise InstallError(f"{what} failed ({Path(words[0]).name}, {done.returncode}):\n  {tail}")
    return done.stdout


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while chunk := handle.read(CHUNK):
            digest.update(chunk)
    return digest.hexdigest()


def need_free(folder: Path, size: int, what: str) -> None:
    """Refuse a step that the disk has no room for, before it starts."""
    probe = folder
    while not probe.exists():
        probe = probe.parent
    free = shutil.disk_usage(probe).free
    if free < size:
        raise InstallError(
            f"{what} needs {human(size)} free in {folder}, and there is {human(free)}",
            hint="free some space, or give another folder with --work",
            code=EXIT_MISSING,
        )


def make_room(handle: BinaryIO, size: int) -> None:
    """Give a new file its size without writing it. Linux and macOS leave a hole; Windows does so
    in a file that is marked sparse, and would take the whole size from the disk otherwise."""
    if sys.platform == "win32":
        import ctypes
        import msvcrt

        handle.flush()
        done = ctypes.c_uint32()
        # FSCTL_SET_SPARSE; a file system that has no such files (exFAT) refuses it, and is right
        ctypes.WinDLL("kernel32").DeviceIoControl(  # type: ignore[attr-defined]
            ctypes.c_void_p(msvcrt.get_osfhandle(handle.fileno())),  # type: ignore[attr-defined]
            0x000900C4,
            None,
            0,
            None,
            0,
            ctypes.byref(done),
            None,
        )
    handle.truncate(size)


class Progress:
    """One line that says how far a long copy is, a few times a minute when nobody watches; to a
    listener, at most four times a second, and once more at the end."""

    def __init__(self, what: str, total: int) -> None:
        self.what, self.total, self.done = what, total, 0
        self.live = sys.stdout.isatty()
        self.shown = time.monotonic()
        self.who = _listener

    def add(self, count: int) -> None:
        self.done += count
        now = time.monotonic()
        if self.who is not None:
            if now - self.shown >= 0.25:
                self.shown = now
                self.who.progress(self.what, self.done, self.total)
            return
        if now - self.shown < (0.5 if self.live else 20):
            return
        self.shown = now
        share = f"{100 * self.done // max(self.total, 1)} %"
        text = f"   {self.what}: {human(self.done)} of {human(self.total)}, {share}"
        print(
            "\r" + text.ljust(78) if self.live else text, end="" if self.live else "\n", flush=True
        )

    def end(self) -> None:
        if self.who is not None:
            self.who.progress(self.what, self.done, self.total)
        elif self.live:
            print("\r" + " " * 78 + "\r", end="", flush=True)
