#!/usr/bin/env python3
"""A fake engine for the window: the contract of tools/window/README.md, with invented data.

    python3 tools/window/fake_engine.py serve [--fail STAGE[:KEY]] [--no-drive] [--free BYTES]
                                              [--missing TOOL ...] [--speed N]

The shell of the Mac uses it when ``DTV_INSTALLER_ENGINE`` points at this file; the same options are
read from ``FAKE_ENGINE_OPTIONS`` then, one a word. Nothing here is true: the drives, the sizes, the
versions. Standard library only, Python 3.9 or later, for a Mac without the kit.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import sys
import threading
from pathlib import Path
from typing import Any

STAGES = ("radio", "download", "check", "open", "kernel", "volumes", "disk", "write", "read-back")
WEIGHTS = {
    "radio": 1,
    "download": 40,
    "check": 2,
    "open": 1,
    "kernel": 2,
    "volumes": 1,
    "disk": 6,
    "write": 40,
    "read-back": 7,
}
SECONDS = {
    "radio": 0.05,
    "download": 0.4,
    "check": 0.05,
    "open": 0.05,
    "kernel": 0.1,
    "volumes": 0.05,
    "disk": 0.1,
    "write": 0.6,
    "read-back": 0.4,
}
IMAGE_SIZE = 27_487_790_694  # 25.6 GB
DISK_SIZE = 60_006_349_952
SIZES = {"download": IMAGE_SIZE, "disk": DISK_SIZE, "write": DISK_SIZE, "read-back": DISK_SIZE}
SLACK = 1_000_000_000  # what the disk needs beside the system of Apple
LINE_LONGEST = 1 << 20

NAME = re.compile(r"[a-z_][a-z0-9_-]{0,30}")
HOSTNAME = re.compile(r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?")
LANGUAGE = re.compile(r"[a-z]{2,3}(?:-[A-Z][a-z]{3})?-[A-Z]{2}")
RESERVED_NAMES = ("root", "daemon", "nobody", "admin", "guest", "wheel", "staff", "shared")
KEYBOARDS = ("us", "abc", "french", "british", "german", "swiss-french", "swiss-german", "canadian")
LANGUAGES = (
    ("en-US", "English"),
    ("fr-FR", "Français"),
    ("de-DE", "Deutsch"),
    ("es-ES", "Español"),
    ("it-IT", "Italiano"),
    ("nl-NL", "Nederlands"),
    ("pt-BR", "Português do Brasil"),
    ("ja-JP", "日本語"),
    ("zh-Hans-CN", "简体中文"),
    ("ko-KR", "한국어"),
)
TIMEZONES = (
    "Africa/Cairo",
    "Africa/Johannesburg",
    "America/Bogota",
    "America/Chicago",
    "America/Denver",
    "America/Los_Angeles",
    "America/Mexico_City",
    "America/New_York",
    "America/Sao_Paulo",
    "America/Toronto",
    "America/Vancouver",
    "Asia/Dubai",
    "Asia/Hong_Kong",
    "Asia/Kolkata",
    "Asia/Seoul",
    "Asia/Shanghai",
    "Asia/Singapore",
    "Asia/Tokyo",
    "Australia/Adelaide",
    "Australia/Sydney",
    "Etc/UTC",
    "Europe/Amsterdam",
    "Europe/Berlin",
    "Europe/Brussels",
    "Europe/Copenhagen",
    "Europe/Dublin",
    "Europe/Lisbon",
    "Europe/London",
    "Europe/Madrid",
    "Europe/Milan",
    "Europe/Oslo",
    "Europe/Paris",
    "Europe/Stockholm",
    "Europe/Vienna",
    "Europe/Warsaw",
    "Europe/Zurich",
    "Pacific/Auckland",
    "Pacific/Honolulu",
)
DEFAULTS = {"language": "fr-FR", "keyboard": "french", "timezone": "Europe/Paris", "hostname": "pi"}
RADIO = {"have": False, "size": 734_003, "count": 4, "hosts": ("linux-firmware", "bluez-firmware")}
FOLDER = "/Users/demo/darwin-pi5-work"
WINDOWS_FOLDER = r"C:\Users\demo\darwin-pi5-work"
IMAGE_NAME = "UniversalMac_27.2.1_26B131_Restore.ipsw"
IMAGE_HOST = "updates.example.com"  # a name of nothing: all is invented

WRITABLE = (
    {
        "device": "disk4",
        "name": "Samsung SSD T7",
        "size": 500_107_862_016,
        "bus": "USB",
        "volumes": ("T7", "BACKUP"),
    },
    {
        "device": "disk5",
        "name": "SanDisk Ultra",
        "size": 61_969_519_072,
        "bus": "USB",
        "volumes": (),
    },
)
REFUSED = (
    {
        "device": "disk2",
        "name": "APPLE SSD AP1024Z",
        "size": 1_024_827_758_592,
        "bus": "Apple Fabric",
        "volumes": ("Macintosh HD", "Recovery"),
        "refused": ("system", "macOS runs from it"),
    },
    {
        "device": "disk6",
        "name": "VMware Virtual Disk",
        "size": 128_849_018_880,
        "bus": "Virtual",
        "volumes": ("VM",),
        "refused": ("not-physical", "not a physical disk"),
    },
    {
        "device": "disk7",
        "name": "Kingston DataTraveler",
        "size": 30_064_771_072,
        "bus": "USB",
        "volumes": ("KINGSTON",),
        "refused": ("too-small", "too small: 60 GB are needed"),
    },
)
WINDOWS_WRITABLE = (
    {
        "device": "PhysicalDrive1",
        "name": "Samsung SSD T7",
        "size": 500_107_862_016,
        "bus": "USB",
        "volumes": ("E:",),
    },
    {
        "device": "PhysicalDrive2",
        "name": "SanDisk Ultra",
        "size": 61_969_519_072,
        "bus": "USB",
        "volumes": (),
    },
)
WINDOWS_REFUSED = (
    {
        "device": "PhysicalDrive0",
        "name": "Samsung SSD 990 PRO",
        "size": 1_024_827_758_592,
        "bus": "NVMe",
        "volumes": ("C:",),
        "refused": ("system", "Windows runs from it"),
    },
    {
        "device": "PhysicalDrive3",
        "name": "Microsoft Virtual Disk",
        "size": 128_849_018_880,
        "bus": "Virtual",
        "volumes": ("V:",),
        "refused": ("not-physical", "not a physical disk"),
    },
    {
        "device": "PhysicalDrive4",
        "name": "Kingston DataTraveler",
        "size": 30_064_771_072,
        "bus": "USB",
        "volumes": ("F:",),
        "refused": ("too-small", "too small: 60 GB are needed"),
    },
)


def fingerprint(drive: dict[str, Any]) -> str:
    """What tells a drive from another with the same name: device, name, size, bus."""
    return "|".join((drive["device"], drive["name"], str(drive["size"]), drive["bus"]))


def problem(key: str, text: str, hint: str = "", code: int = 2) -> dict[str, Any]:
    return {"key": key, "text": text, "hint": hint, "code": code}


def wrong(field: str, text: str) -> dict[str, Any]:
    return {"field": field, "key": field.replace("_", "-"), "text": text}


def check(settings: dict[str, Any] | None) -> list[dict[str, Any]]:
    """The rules of the command line's `check`. Never says the password back."""
    found: list[dict[str, Any]] = []
    s = settings or {}
    name = str(s.get("name") or "")
    if not NAME.fullmatch(name) or name in RESERVED_NAMES:
        found.append(wrong("name", "a short name has small letters, digits, - and _, 31 at most"))
    if not str(s.get("full_name") or "").strip():
        found.append(wrong("full_name", "the full name is empty"))
    password = str(s.get("password") or "")
    if len(password) < 4 or not all(" " <= char <= "~" for char in password):
        found.append(wrong("password", "a password has 4 characters at least, printable ones"))
    if not HOSTNAME.fullmatch(str(s.get("hostname") or "")):
        found.append(wrong("hostname", "a name of a computer has letters, digits and - only"))
    if not LANGUAGE.fullmatch(str(s.get("language") or "")):
        found.append(wrong("language", "a language is written like fr-FR"))
    if s.get("keyboard") not in KEYBOARDS:
        found.append(wrong("keyboard", f"no keyboard is called {s.get('keyboard')!r}"))
    if s.get("timezone") not in TIMEZONES:
        found.append(wrong("timezone", f"no time zone is called {s.get('timezone')!r}"))
    return found


class Fake:
    """The state of the invented Mac, and the work on it."""

    def __init__(self, options: argparse.Namespace) -> None:
        self.options = options
        raw_system = os.environ.get("DTV_FAKE_SYSTEM", "").strip().lower()
        self.system = raw_system if raw_system in ("mac", "windows", "linux") else ""
        self.free = options.free
        self.missing = list(options.missing)
        self.no_drive = options.no_drive
        self.image: str | None = None  # a file the window chose
        self.radio_have = False
        self.working = False
        self.stop = threading.Event()
        self.worker: threading.Thread | None = None

    def drives(self, needed: int = 0) -> list[dict[str, Any]]:
        """The drives of the invented computer; one too small for what is needed is refused."""

        def full(drive: dict[str, Any], why: tuple[str, str] | None) -> dict[str, Any]:
            refusal = None if why is None else problem(why[0], why[1])
            return {**drive, "fingerprint": fingerprint(drive), "refused": refusal}

        def too_small(drive: dict[str, Any]) -> bool:
            return drive["size"] < needed

        writable_list = WINDOWS_WRITABLE if self.system == "windows" else WRITABLE
        refused_list = WINDOWS_REFUSED if self.system == "windows" else REFUSED
        writable = [] if self.no_drive else [full(drive, None) for drive in writable_list]
        for drive in writable:
            if too_small(drive):
                drive["refused"] = problem("too-small", f"too small: {needed} bytes are needed")
        return writable + [full(drive, drive["refused"]) for drive in refused_list]

    def needed(self) -> int:
        """The room still missing: the system of Apple when it is not here, and the disk."""
        return DISK_SIZE + SLACK + (0 if self.image else IMAGE_SIZE)

    def look(self) -> dict[str, Any]:
        is_windows = self.system == "windows"
        result: dict[str, Any] = {
            "kit": {"version": "0.1.0-beta.7", "macos": "27.2.1", "build": "26B131"},
            "mac": None if is_windows else {"version": "15.3", "arm64": True},
            "missing": self.missing,
            "image": {"path": self.image, "checked": True} if self.image else None,
            "image_size": IMAGE_SIZE,
            "image_name": IMAGE_NAME,
            "image_host": IMAGE_HOST,
            "radio": {
                "have": self.radio_have,
                "size": RADIO["size"],
                "count": RADIO["count"],
                "hosts": list(RADIO["hosts"]),
            },
            "room": {
                "free": self.free,
                "needed": self.needed(),
                "folder": WINDOWS_FOLDER if is_windows else FOLDER,
            },
            "disk_size": DISK_SIZE,
        }
        if self.system:
            result["system"] = self.system
            if is_windows:
                result["computer"] = {
                    "name": "Windows 11",
                    "version": "10.0.26100",
                    "fit": True,
                    "why": "",
                }
            elif self.system == "linux":
                result["mac"] = None
                result["computer"] = {"name": "Linux", "version": "", "fit": True, "why": ""}
            else:
                result["computer"] = {"name": "macOS", "version": "15.3", "fit": True, "why": ""}
        return result

    def choices(self) -> dict[str, Any]:
        return {
            "defaults": dict(DEFAULTS),
            "keyboards": list(KEYBOARDS),
            "timezones": list(TIMEZONES),
            "languages": [{"id": code, "name": name} for code, name in LANGUAGES],
        }

    def stages(self) -> list[str]:
        wanted = [stage for stage in STAGES if stage != "radio" or not self.radio_have]
        return [stage for stage in wanted if stage != "download" or not self.image]

    def refuse(self, request: dict[str, Any]) -> dict[str, Any] | None:
        """Why `start` is refused before anything is done, or None when all is right."""
        if self.working:
            return problem("busy", "work is going on already", "wait for its end, or stop it")
        if check(request.get("settings")):
            return problem("settings", "a setting is not right", "see the problems of `check`")
        target = request.get("target") or {}
        if target.get("kind") == "drive":
            found = [drive for drive in self.drives() if drive["device"] == target.get("device")]
            if not found or found[0]["fingerprint"] != target.get("fingerprint"):
                return problem(
                    "another-drive", "the drive is not the one that was shown", "choose it again"
                )
            if found[0]["refused"]:
                why = found[0]["refused"]["text"]
                return problem(
                    "drive-refused",
                    f"{found[0]['device']} may not be written: {why}",
                    "choose another drive",
                    3,
                )
            if found[0]["name"] != target.get("name"):
                return problem("another-name", "the drive has another name", "choose it again")
        elif target.get("kind") == "file":
            if target.get("path") and Path(target["path"]).exists():
                return problem(
                    "exists", "the file of the target is there already", "choose another name"
                )
        else:
            return problem("bad-request", "the target is neither a drive nor a file")
        apple = (request.get("image") or {}).get("from") != "file"
        if self.image is None and apple and self.free < self.needed():
            text = f"only {self.free} bytes free, {self.needed()} are needed"
            return problem("room", text, "make room, or use a file you have")
        return None

    def accept(self, request: dict[str, Any]) -> None:
        """What a `start` that is accepted changes before its stages are announced."""
        if (request.get("image") or {}).get("from") == "file":
            self.image = request["image"].get("path") or ""

    def begin(self, request: dict[str, Any], say: Any) -> None:
        self.working = True
        self.stop.clear()
        self.worker = threading.Thread(target=self.run, args=(request, say), daemon=True)
        self.worker.start()

    def run(self, request: dict[str, Any], say: Any) -> None:
        """The work, in a thread: the events follow while the main thread reads the requests."""
        target = request["target"]
        seconds = 0.0
        fail_at = self.options.fail[0] if self.options.fail else None
        try:
            for stage in self.stages():
                if self.stop.is_set():
                    return self.stopped(say)
                say({"event": "stage", "key": stage})
                say({"event": "log", "text": f"   {stage}: begun"})
                if stage == "write" and self.system != "windows":
                    say({"event": "asks-password"})
                length = SECONDS[stage] / self.options.speed
                size = SIZES.get(stage, 0)
                seconds += length
                marks = max(1, int(length * 4))  # at most four times a second
                for mark in range(1, marks + 1):
                    if self.stop.wait(length / marks):
                        return self.stopped(say)
                    if stage == fail_at and mark == max(1, marks // 2):
                        return self.fail(stage, say)
                    if size:
                        done = size * mark // marks
                        say({"event": "progress", "key": stage, "done": done, "total": size})
                say({"event": "log", "text": f"   {stage}: done"})
            if request.get("radio", True):
                self.radio_have = True
            self.working = False
            say({"event": "finished", "ok": True, "target": target, "seconds": int(seconds)})
        except Exception as error:  # a bug of the fake engine is said, not lost
            self.working = False
            text = f"the fake engine failed: {error!r}"
            say(
                {
                    "event": "finished",
                    "ok": False,
                    "error": problem("bad-request", text),
                    "stage": None,
                }
            )

    def fail(self, stage: str, say: Any) -> None:
        self.working = False
        key = self.options.fail[1] if len(self.options.fail) > 1 else stage
        say({"event": "log", "text": f"   {stage}: FAILED on purpose (--fail)"})
        error = problem(key, f"the fake engine fails at {stage} on purpose", "start again", 3)
        say({"event": "finished", "ok": False, "stage": stage, "error": error})

    def stopped(self, say: Any) -> None:
        self.working = False
        say({"event": "finished", "ok": False, "error": problem("stopped", "stopped", "", 0)})

    def halt(self) -> None:
        """`stop`: the work ends, its `finished` is said, then the answer."""
        self.stop.set()
        if self.worker is not None:
            self.worker.join(timeout=10)
            self.worker = None


def parse_fail(text: str) -> list[str]:
    parts = text.split(":", 1)
    if parts[0] not in STAGES or (len(parts) == 2 and not re.fullmatch(r"[a-z-]+", parts[1])):
        stages = ", ".join(STAGES)
        raise argparse.ArgumentTypeError(f"--fail {text}: STAGE is one of {stages}, then :KEY")
    return parts


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(prog="fake_engine.py", description=__doc__.split("\n")[0])
    commands = root.add_subparsers(dest="command")
    serve = commands.add_parser("serve", help="talk JSON lines on stdin and stdout")
    serve.add_argument("--fail", type=parse_fail, metavar="STAGE[:KEY]", help="fail at that stage")
    serve.add_argument("--no-drive", action="store_true", help="no drive may be written")
    serve.add_argument(
        "--free", type=int, default=183_000_000_000, metavar="BYTES", help="room free on this Mac"
    )
    serve.add_argument(
        "--missing", nargs="*", default=[], metavar="TOOL", help="tools this Mac lacks"
    )
    serve.add_argument("--speed", type=float, default=1.0, metavar="N", help="N times faster")
    return root


def options(argv: list[str] | None) -> argparse.Namespace:
    if not argv:
        argv = ["serve"]
    # The shell gives a path alone: the options come from the environment then.
    argv = list(argv) + shlex.split(os.environ.get("FAKE_ENGINE_OPTIONS", ""))
    args = parser().parse_args(argv)
    if args.command != "serve":
        parser().error("the only command is serve")
    if args.speed <= 0:
        parser().error("--speed must be above 0")
    args.fail = args.fail or []
    return args


def serve(source: Any, sink: Any, args: argparse.Namespace) -> int:
    """Read the requests line by line; answer each one; the events of the work come between."""
    fake = Fake(args)
    lock = threading.Lock()

    def say(line: dict[str, Any]) -> None:
        with lock:
            sink.write(json.dumps(line, ensure_ascii=False) + "\n")
            sink.flush()

    def answer(identifier: Any, line: dict[str, Any]) -> None:
        say({"id": identifier, **line})

    def bad(identifier: Any, text: str) -> None:
        error = problem("bad-request", text, "see tools/window/README.md")
        answer(identifier, {"ok": False, "error": error})

    for raw in source:
        if len(raw.encode("utf-8", "replace")) > LINE_LONGEST:
            bad(None, "a line over 1 MiB")
            continue
        try:
            request = json.loads(raw)
        except ValueError:
            bad(None, "a line that is not JSON")
            continue
        if not isinstance(request, dict):
            bad(None, "a line that is not an object")
            continue
        identifier = request.get("id") if isinstance(request.get("id"), int) else None
        if not isinstance(request.get("do"), str):
            bad(identifier, "no `do` in the request")
            continue
        do = request["do"]
        if do == "look":
            answer(identifier, {"ok": True, "result": fake.look()})
        elif do == "choices":
            answer(identifier, {"ok": True, "result": fake.choices()})
        elif do == "check":
            if not isinstance(request.get("settings"), dict):
                bad(identifier, "`check` wants `settings`")
            else:
                answer(identifier, {"ok": True, "result": {"problems": check(request["settings"])}})
        elif do == "drives":
            needed = request.get("needed") if isinstance(request.get("needed"), int) else 0
            answer(identifier, {"ok": True, "result": {"drives": fake.drives(needed)}})
        elif do == "start":
            missing = [
                key for key in ("image", "radio", "settings", "target") if key not in request
            ]
            if missing:
                wanted = ", ".join(f"`{key}`" for key in missing)
                bad(identifier, f"`start` wants {wanted}")
                continue
            why = fake.refuse(request)
            if why:
                answer(identifier, {"ok": False, "error": why})
                continue
            fake.accept(request)
            stages = [{"key": key, "weight": WEIGHTS[key]} for key in fake.stages()]
            answer(identifier, {"ok": True, "result": {"stages": stages}})
            fake.begin(request, say)
        elif do == "stop":
            fake.halt()
            answer(identifier, {"ok": True, "result": {}})
        elif do == "quit":
            fake.stop.set()
            answer(identifier, {"ok": True, "result": {}})
            return 0
        else:
            bad(identifier, f"unknown `do`: {do}")
    return 0


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdin, "reconfigure"):
        sys.stdin.reconfigure(encoding="utf-8")
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", newline="\n")
    return serve(sys.stdin, sys.stdout, options(sys.argv[1:] if argv is None else argv))


if __name__ == "__main__":
    sys.exit(main())
