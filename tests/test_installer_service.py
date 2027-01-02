"""The engine of the installer's window: each request, bad lines, a job from end to end on a drive
that is a file, stop, a failure at each stage, the password, and the opening by authopen."""

from __future__ import annotations

import builtins
import dataclasses
import json
import os
import platform
import plistlib
import subprocess
import sys
import threading
import time
import types
from collections.abc import Callable
from pathlib import Path

import pytest

from tests import installer_window as fake
from tools.installer import (
    cli,
    common,
    drives,
    gpt,
    hosts,
    image,
    kit,
    media,
    radio,
    rootfs,
    service,
    settings,
)
from tools.installer.common import InstallError
from tools.installer.hosts.mac import MacHost

# Off a Mac the engine goes by the host of the system, and not by the diskutil imitated here: its
# tests are in test_installer_service_windows.py, for every system, which imports from here.
pytestmark = pytest.mark.skipif(
    sys.platform != "darwin",
    reason="the engine as a Mac runs it: diskutil, hdiutil, authopen",
)

ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20
WHOLE = ["download", "check", "open", "kernel", "volumes", "disk", "write", "read-back"]
WORKING = "   fake: working"
ACCEPTANCE = '{"id":1,"do":"choices"}\n{"id":2,"do":"nope"}\nnot json\n{"id":3,"do":"quit"}\n'
FAKE_AUTHOPEN = """\
import os, socket, sys
path = sys.argv[-1]
with open(os.environ["FAKE_AUTHOPEN_SAW"], "w") as saw:
    saw.write(" ".join(sys.argv[1:]))
if os.environ.get("FAKE_AUTHOPEN_MODE") == "refuse":
    sys.stderr.write("authopen: Authorization failed\\n")
    sys.exit(1)
source = os.environ.get("FAKE_AUTHOPEN_OTHER") or path
wire = socket.socket(fileno=1)
socket.send_fds(wire, [b"here"], [os.open(source, os.O_RDWR)])
while wire.recv(1):
    pass
"""


# ---- speaking to the engine ----


class Lines:
    """What an engine said, one object a line, and a way to wait for the one that matters."""

    def __init__(self) -> None:
        self.raw: list[str] = []
        self.lock = threading.Lock()
        self.cursor = 0  # what ``wait`` has read already: each wait takes the next line that suits

    def __call__(self, line: str) -> None:
        with self.lock:
            self.raw.append(line)

    @property
    def lines(self) -> list[dict]:
        with self.lock:
            return [json.loads(line) for line in self.raw]

    def wait(self, wanted: Callable[[dict], bool], timeout: float = 120.0) -> dict:
        """The next line that ``wanted`` takes, once it came."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            lines = self.lines
            for index in range(self.cursor, len(lines)):
                if wanted(lines[index]):
                    self.cursor = index + 1
                    return lines[index]
            time.sleep(0.02)
        raise AssertionError("no such line; the last ones were:\n" + "\n".join(self.raw[-8:]))

    def events(self, name: str) -> list[dict]:
        return [line for line in self.lines if line.get("event") == name]

    def stages(self) -> list[str]:
        return [line["key"] for line in self.events("stage")]

    def finished(self) -> dict:
        return self.wait(lambda line: line.get("event") == "finished")


class Inline(service.Handle):
    """A job in a thread of the test: what ``stop`` does is done by the next word the job says
    (in a child, SIGTERM makes the exception wherever the job is)."""

    def __init__(self, line: str, events: object, tools: service.Tools) -> None:
        self.events, self.stop_next, self.running = events, False, True
        threading.Thread(target=self._run, args=(line, tools), daemon=True).start()

    def _word(self, text: str) -> None:
        if self.stop_next:
            self.stop_next = False
            raise service.Stopped()
        self.events.put(("event", text))  # type: ignore[attr-defined]

    def _run(self, line: str, tools: service.Tools) -> None:
        try:
            service.run_job(line, self._word, tools)
        finally:
            self.running = False
            self.events.put(("gone", ""))  # type: ignore[attr-defined]

    def alive(self) -> bool:
        return self.running

    def terminate(self) -> None:
        self.stop_next = True

    def kill(self) -> None:
        self.stop_next = True


def inline(line: str, events: object, tools: service.Tools) -> Inline:
    return Inline(line, events, tools)


class Window(Lines):
    """The engine in a thread of the test, spoken to as the shell of the window speaks to it."""

    def __init__(self, tools: service.Tools, spawn: Callable = inline) -> None:
        super().__init__()
        self.code: int | None = None
        reader, self.writer = os.pipe()
        self.thread = threading.Thread(target=self._serve, args=(reader, tools, spawn), daemon=True)
        self.thread.start()

    def _serve(self, reader: int, tools: service.Tools, spawn: Callable) -> None:
        with os.fdopen(reader, "rb") as stdin:
            self.code = service.serve(stdin, self, tools=tools, spawn=spawn)

    def send(self, text: str) -> None:
        os.write(self.writer, (text + "\n").encode("utf-8"))

    def ask(self, **request: object) -> dict:
        self.send(json.dumps(request))
        return self.wait(lambda line: "id" in line and line["id"] == request.get("id"))

    def __enter__(self) -> Window:
        return self

    def __exit__(self, *_error: object) -> None:
        self.close()

    def close(self) -> int:
        if self.writer >= 0:
            os.close(self.writer)
            self.writer = -1
        self.thread.join(120)
        assert not self.thread.is_alive(), "the engine did not end"
        assert self.code is not None
        return self.code


class Spawns:
    """The spawner of the kit, keeping what it started for the test."""

    def __init__(self) -> None:
        self.children: list[service.Child] = []
        self.groups: list[tuple[int, int]] = []

    def __call__(self, line: str, events: object, tools: service.Tools) -> service.Handle:
        child = service.spawn_child(line, events, tools)  # type: ignore[arg-type]
        self.children.append(child)
        pid = child.process.pid
        self.groups.append((pid, os.getpgid(pid)))
        return child


class Shell(Lines):
    """The engine as the shell of the window starts it: a process of its own, spoken to by pipes."""

    def __init__(self, environment: dict[str, str]) -> None:
        super().__init__()
        self.errors: list[str] = []
        self.process = subprocess.Popen(
            [sys.executable, "-m", "tools.installer.cli", "serve"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(ROOT),
            env=environment,
            text=True,
            encoding="utf-8",
        )
        assert self.process.stdout is not None and self.process.stderr is not None
        self.readers = [
            threading.Thread(target=self._pump, args=(stream, take), daemon=True)
            for stream, take in (
                (self.process.stdout, self),
                (self.process.stderr, self.errors.append),
            )
        ]
        for reader in self.readers:
            reader.start()

    @staticmethod
    def _pump(stream: object, take: Callable[[str], None]) -> None:
        for line in stream:  # type: ignore[union-attr]
            take(line.rstrip("\n"))

    def send(self, text: str) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(text + "\n")
        self.process.stdin.flush()

    def ask(self, **request: object) -> dict:
        self.send(json.dumps(request))
        return self.wait(lambda line: "id" in line and line["id"] == request.get("id"))

    def end_input(self) -> None:
        assert self.process.stdin is not None
        self.process.stdin.close()

    def kill(self) -> None:
        self.process.kill()

    def finish(self, timeout: float = 60.0) -> int:
        code = self.process.wait(timeout)
        for reader in self.readers:
            reader.join(5)
        return code


# ---- the Mac of the tests ----


@pytest.fixture
def mac(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> fake.Fakes:
    monkeypatch.setattr(drives, "SMALLEST", MIB)  # the drives of the tests are files
    return fake.Fakes(tmp_path).prepare()


def start(mac: fake.Fakes, **more: object) -> dict[str, object]:
    """A ``start`` on the drive of the test, from Apple's restore image."""
    return {
        "image": {"from": "apple"},
        "radio": False,
        "settings": fake.settings(),
        "target": mac.target(),
        **more,
    }


def environment_of(mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch) -> dict[str, str]:
    """The environment of a child of the test: the same Mac, the same fakes, and never a
    password."""
    given = mac.environment()
    for key, value in given.items():
        monkeypatch.setenv(key, value)
    return {key: value for key, value in os.environ.items() if key != "PYTEST_CURRENT_TEST"}


def everywhere(mac: fake.Fakes) -> bytes:
    """All that the work folder, the drive and the kit hold."""
    content = bytearray()
    for path in [*mac.work.rglob("*"), mac.drive_file, mac.kit / "MANIFEST.json"]:
        if path.is_file() and not path.is_symlink():
            content += path.read_bytes()
    return bytes(content)


def the_drive_holds(drive: Path, source: Path) -> None:
    """The drive has the image, with a partition table of its own size."""
    with drive.open("rb") as handle, source.open("rb") as original:
        size = handle.seek(0, os.SEEK_END)
        found = gpt.read(handle, size // gpt.SECTOR)
        same = gpt.read(original, source.stat().st_size // gpt.SECTOR)
        assert found.partitions == same.partitions and found.sectors == size // gpt.SECTOR
        end = found.partitions[-1].offset + found.partitions[-1].size
        handle.seek(MIB)
        original.seek(MIB)
        assert handle.read(end - MIB) == original.read(end - MIB)


def gone(pid: int, timeout: float = 15.0) -> bool:
    """Whether no process has this number any more."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return True
        time.sleep(0.1)
    return False


def child_pid(mac: fake.Fakes) -> int:
    end = time.monotonic() + 15
    while not (mac.root / "child.pid").exists() and time.monotonic() < end:
        time.sleep(0.05)
    assert (mac.root / "child.pid").exists(), "the child of the test never said its number"
    return int((mac.root / "child.pid").read_text())


# ---- look, choices, check, drives ----


def test_look_says_what_this_mac_and_this_kit_have(mac: fake.Fakes) -> None:
    with Window(mac.tools()) as window:
        result = window.ask(id=1, do="look")["result"]
        (mac.work / fake.NAME).write_bytes(b"the restore image, not checked yet")
        unchecked = window.ask(id=2, do="look")["result"]
    assert result["kit"] == {"version": "1.2.3", "macos": "27.2.1", "build": "26B131"}
    assert result["mac"] == {
        "version": platform.mac_ver()[0],
        "arm64": platform.machine() == "arm64",
    }
    assert set(result["missing"]) <= {"macOS", *(name for name, _ in common.TOOLS)}
    assert result["image"] is None
    assert (result["image_size"], result["image_name"]) == (media.IPSW_SIZE, media.IPSW_NAME)
    assert result["image_host"] == "updates.cdn-apple.com"
    assert result["radio"] == {
        "have": False,
        "size": radio.TOTAL_SIZE,
        "count": 4,
        "hosts": ["gitlab.com", "raw.githubusercontent.com"],
    }
    assert result["room"] == {
        "free": 10**12,
        "needed": media.IPSW_SIZE + image.ROOM,
        "folder": str(mac.work),
    }
    assert result["disk_size"] == fake.sample(mac.root).stat().st_size
    assert unchecked["image"] == {"path": str(mac.work / fake.NAME), "checked": False}
    # the restore image is there: its opening, the volumes and the disk are what is still needed
    assert unchecked["room"]["needed"] == image.ROOM


def test_look_counts_only_what_is_still_missing(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(drives, "SMALLEST", MIB)
    already = fake.Fakes(tmp_path).prepare(ipsw=True, opened=True)
    (already.work / (fake.NAME + ".checked")).write_text("{}")
    with Window(already.tools()) as window:
        result = window.ask(id=1, do="look")["result"]
    assert result["image"]["checked"] is True
    assert result["room"]["needed"] == service.VOLUMES_ROOM + service.DISK_ROOM


def test_choices_says_what_may_be_chosen(monkeypatch: pytest.MonkeyPatch) -> None:
    # the Mac's own language, not among the usual ones: it comes first
    monkeypatch.setattr(settings, "mac_language", lambda: "eu-ES")
    monkeypatch.setattr(settings, "mac_zone", lambda: "Europe/Paris")
    with Window(service.Tools()) as window:
        result = window.ask(id=1, do="choices")["result"]
    assert result["defaults"] == {
        "language": "eu-ES",
        "keyboard": "us",
        "timezone": "Europe/Paris",
        "hostname": "darwin-pi5",
    }
    assert result["keyboards"] == list(rootfs.KEYBOARDS)
    assert result["timezones"] == sorted(result["timezones"])
    assert {"Europe/Paris", "Etc/UTC", "America/Los_Angeles"} <= set(result["timezones"])
    languages = result["languages"]
    assert languages[0] == {"id": "eu-ES", "name": "eu-ES"}
    assert {"id": "fr-FR", "name": "Français (France)"} in languages
    assert {"id": "en-US", "name": "English (United States)"} in languages
    assert len(languages) >= 40 and [entry["id"] for entry in languages].count("eu-ES") == 1
    assert len({entry["id"] for entry in languages}) == len(languages)
    assert all(settings.LANGUAGE.fullmatch(entry["id"]) for entry in languages)
    listed = settings.languages("fr-FR")
    assert {"id": "fr-FR", "name": "Français (France)"} in listed
    assert "eu-ES" not in {entry["id"] for entry in listed}


def test_check_lists_every_problem_in_the_order_of_the_command_line(mac: fake.Fakes) -> None:
    given = fake.settings(
        name="root",
        full_name=7,
        password="abc",
        hostname="a b",
        language="french",
        keyboard="dvorak",
        timezone="Nowhere",
        autologin="yes",
    )
    with Window(mac.tools()) as window:
        answer = window.ask(id=1, do="check", settings=given)
        right = window.ask(id=2, do="check", settings=fake.settings())
        filled = window.ask(id=3, do="check", settings=fake.settings(language="de-CH"))
    problems = answer["result"]["problems"]
    assert [(problem["field"], problem["key"]) for problem in problems] == [
        ("name", "reserved"),
        ("full_name", "invalid"),
        ("password", "invalid"),
        ("hostname", "invalid"),
        ("language", "invalid"),
        ("keyboard", "unknown"),
        ("timezone", "unknown"),
        ("autologin", "invalid"),
    ]
    texts = [problem["text"] for problem in problems]
    assert texts[0] == "'root' is a name of the system's"
    assert texts[2] == settings.PASSWORD_RULE and "Nowhere" not in texts[2]
    assert texts[3] == "'a b' is not a name of a computer (example: darwin-pi5)"
    assert texts[5] == "no keyboard is called 'dvorak'"
    assert texts[6] == "no time zone is called 'Nowhere'"
    assert texts[7] == "autologin is true or false"
    assert "abc" not in json.dumps(answer) and fake.MARKED not in json.dumps(answer)
    assert right == {"id": 2, "ok": True, "result": {"problems": []}}
    assert filled["result"] == {"problems": []}


def test_the_rules_fill_the_defaults_and_never_say_the_password() -> None:
    problems, filled = settings.check_settings(
        {"name": " marie ", "password": "a secret!", "language": "de-CH", "second_screen": True},
        {"hostname": "darwin-pi5", "language": "fr-FR", "timezone": "Europe/Paris"},
    )
    assert problems == []
    assert filled == {
        "name": "marie",
        "full_name": "Marie",
        "password": "a secret!",
        "hostname": "darwin-pi5",
        "language": "de-CH",
        "keyboard": "swiss-german",
        "timezone": "Europe/Paris",
        "autologin": False,
        "second_screen": True,
        "local_network": False,
    }
    assert settings.choices_of(filled) == rootfs.Choices(
        "marie", "Marie", "a secret!", False, "darwin-pi5", "de-CH", "swiss-german", "Europe/Paris"
    )
    of_the_mac = {"hostname": "darwin-pi5", "language": "fr-FR", "timezone": "Europe/Paris"}
    for wrong in ("", "abc", "accentué", "a b\tc"):
        found, _ = settings.check_settings({"name": "marie", "password": wrong}, of_the_mac)
        assert [(problem.field, problem.key) for problem in found] == [("password", "invalid")]
        assert wrong.strip() == "" or wrong.strip() not in " ".join(p.text for p in found)
    found, _ = settings.check_settings({"name": "marie"})
    assert [(problem.field, problem.key) for problem in found] == [
        ("password", "missing"),
        ("hostname", "missing"),
        ("language", "missing"),
        ("timezone", "missing"),
    ]
    found, filled = settings.check_settings(
        {"name": "marie", "password": "a secret!"}, settings.mac_defaults()
    )
    assert found == [] and filled["full_name"] == "Marie"  # nothing said: the short name
    found, _ = settings.check_settings({})
    assert [(problem.field, problem.key) for problem in found][:2] == [
        ("name", "missing"),
        ("password", "missing"),
    ]
    found, filled = settings.check_settings({"name": "marie", "password": 123456})
    assert found[0].key == "invalid" and "123456" not in found[0].text


@pytest.mark.parametrize(
    ("more", "key", "words"),
    [
        ({}, None, ""),
        ({"Internal": True}, "inside", "inside the Mac"),
        ({"WritableMedia": False}, "write-protected", "write-protected"),
        ({"VirtualOrPhysical": "Virtual"}, "not-physical", "not a physical disk"),
        ({"WholeDisk": False}, "not-whole", "not a whole disk"),
        ({"DeviceBlockSize": 4096}, "sector-size", "4096 bytes"),
        ({"TotalSize": 1}, "too-small", "too small"),
    ],
)
def test_drives_says_why_each_one_may_not_be_written(
    mac: fake.Fakes, more: dict, key: str | None, words: str
) -> None:
    size = mac.drive_file.stat().st_size
    mac.disk.disks["disk4"] = fake.info(**{"TotalSize": size, **more})
    with Window(mac.tools()) as window:
        drives_now = window.ask(id=1, do="drives")["result"]["drives"]
        small = window.ask(id=2, do="drives", needed=10**13)["result"]["drives"]
    by_device = {drive["device"]: drive for drive in drives_now}
    refused = by_device["disk0"]["refused"]
    assert refused["key"] == "system" and refused["text"].startswith("macOS runs from it")
    drive = by_device["disk4"]
    assert (drive["name"], drive["bus"], drive["volumes"], drive["size"]) == (
        "Good Drive",
        "USB",
        ["Old"],
        1 if "TotalSize" in more else size,
    )
    assert drive["fingerprint"] == drives.list_drives(mac.disk)[1].fingerprint
    sentence = drives.list_drives(mac.disk, needed=fake.sample(mac.root).stat().st_size)[1].refused
    assert drive["refused"] == (None if key is None else {"key": key, "text": sentence})
    assert words in sentence
    refused = {drive["device"]: drive["refused"] for drive in small}["disk4"]
    if key is None:  # large enough for the image, not for what was asked
        assert refused["key"] == "too-small" and "10.0 TB" in refused["text"]
    else:  # the first reason comes first
        assert refused["key"] == key


# ---- bad lines ----


@pytest.mark.parametrize(
    ("line", "who"),
    [
        ("not json", None),
        ("", None),
        ("[]", None),
        ("{}", None),
        ('{"id":1}', 1),
        ('{"id":1,"do":"nope"}', 1),
        ('{"id":1,"do":"check"}', 1),
        ('{"id":1,"do":"drives","needed":"58g"}', 1),
        ('{"id":1,"do":"drives","needed":-5}', 1),
        ('{"id":1,"do":"start"}', 1),
        ('{"id":1,"do":"start","image":{"from":"apple"}}', 1),
        (
            '{"id":1,"do":"start","image":{"from":"apple"},"radio":"yes","settings":{},'
            '"target":{"kind":"drive","device":"disk4","fingerprint":"x","name":"Good Drive"}}',
            1,
        ),
        (
            '{"id":1,"do":"start","image":{"from":"file"},"radio":true,"settings":{},'
            '"target":{"kind":"file","path":"relative.img"}}',
            1,
        ),
        (
            '{"id":1,"do":"start","image":{"from":"apple"},"radio":false,"settings":{},'
            '"target":{"kind":"disk","device":"disk4"}}',
            1,
        ),
    ],
)
def test_a_line_that_cannot_be_acted_on_is_said_and_the_engine_goes_on(
    mac: fake.Fakes, line: str, who: int | None
) -> None:
    with Window(mac.tools()) as window:
        window.send(line)
        window.send('{"id":9,"do":"choices"}')
        refused = window.wait(lambda answer: answer.get("ok") is False)
        after = window.wait(lambda answer: answer.get("id") == 9)
    assert refused["id"] == who and refused["ok"] is False
    assert refused["error"]["key"] == "bad-request" and refused["error"]["code"] == 2
    assert refused["error"]["hint"] == "" and set(refused["error"]) == {
        "key",
        "text",
        "hint",
        "code",
    }
    assert after["ok"] is True and "keyboards" in after["result"]


@pytest.mark.parametrize(
    "line", ['{"id":"x","do":"look"}', '{"id":1.5,"do":"look"}', '{"do":"look"}']
)
def test_an_id_that_is_not_a_whole_number_is_answered_with_null(mac: fake.Fakes, line: str) -> None:
    with Window(mac.tools()) as window:
        window.send(line)
        answer = window.wait(lambda answer: "ok" in answer)
    assert answer["id"] is None and answer["ok"] is True and "mac" in answer["result"]


def test_lines_too_long_or_not_utf8_are_bad_requests(mac: fake.Fakes) -> None:
    with Window(mac.tools()) as window:
        window.send(" " * (service.LIMIT + 10))
        window.wait(lambda answer: answer.get("ok") is False)
        os.write(window.writer, b'\xff\xfe{"id":5,"do":"look"}\n')
        window.send('{"id":6,"do":"look"}')
        after = window.wait(lambda answer: answer.get("id") == 6)
        refused = [line for line in window.lines if line.get("ok") is False]
    (too_long, broken) = refused
    assert "megabyte" in too_long["error"]["text"]
    assert "not JSON" in broken["error"]["text"] and broken["id"] is None
    assert after["ok"] is True


# ---- start refused before anything is done ----


@pytest.mark.parametrize(
    ("change", "key", "code", "words"),
    [
        ("gone", "not-a-drive", 2, "no drive is called disk4"),
        ("stale", "another-drive", 5, "is now another drive (Good Drive)"),
        ("inside", "drive-refused", 5, "cannot be written: inside the Mac"),
        ("renamed", "another-name", 5, "another name"),
        ("exists", "exists", 5, "exists already"),
        ("room", "room", 3, "needs"),
    ],
)
def test_start_is_refused_before_anything_is_done(
    mac: fake.Fakes, change: str, key: str, code: int, words: str
) -> None:
    request = start(mac)
    target = dict(request["target"])  # type: ignore[arg-type]
    if change == "gone":
        mac.disk.disks.pop("disk4")
    elif change == "stale":
        target["fingerprint"] = "0" * 16
    elif change == "inside":
        mac.disk.disks["disk4"] = fake.info(TotalSize=mac.drive_file.stat().st_size, Internal=True)
    elif change == "renamed":
        target["name"] = "Good"
    elif change == "exists":
        out = mac.root / "elsewhere" / "disk.img"
        out.parent.mkdir()
        out.write_bytes(b"something else is there")
        target = {"kind": "file", "path": str(out)}
    else:
        mac.free = 10**9
    with Window(mac.tools()) as window:
        answer = window.ask(id=1, do="start", **{**request, "target": target})
    assert answer["ok"] is False
    assert (answer["error"]["key"], answer["error"]["code"]) == (key, code)
    assert words in answer["error"]["text"] and fake.MARKED not in json.dumps(answer)
    assert mac.calls == [] and not mac.window.exists()


def test_start_with_a_wrong_setting_says_settings(mac: fake.Fakes) -> None:
    with Window(mac.tools()) as window:
        answer = window.ask(id=1, do="start", **start(mac, settings=fake.settings(name="Marie")))
    assert answer["error"]["key"] == "settings"
    assert answer["error"]["text"] == "'Marie' is not a short name (example: marie)"
    assert "`check`" in answer["error"]["hint"]
    assert mac.calls == []


# ---- a whole job ----


def test_a_whole_job_on_a_drive_that_is_a_file(mac: fake.Fakes) -> None:
    size = mac.drive_file.stat().st_size
    with Window(mac.tools()) as window:
        answer = window.ask(id=1, do="start", **start(mac))
        finished = window.finished()
        lines = window.lines
    assert answer["ok"] is True
    stages = answer["result"]["stages"]
    assert [stage["key"] for stage in stages] == WHOLE
    assert all(stage["weight"] > 0 for stage in stages)
    assert window.stages() == WHOLE
    # each progress is in the stage that was begun last, and the last one ends at its total
    stage, last = "", {}
    for line in lines:
        if line.get("event") == "stage":
            stage = line["key"]
        elif line.get("event") == "progress":
            assert line["key"] == stage and 0 <= line["done"] <= line["total"]
            last[stage] = line
    assert set(last) == {"write", "read-back"}
    assert all(line["done"] == line["total"] > 0 for line in last.values())
    assert last["write"]["total"] == last["read-back"]["total"] < size
    logs = [line["text"] for line in window.events("log")]
    assert logs == [
        *image.radio_notes({}),  # the radio was not asked for: it stays off
        "   fake: downloading the restore image",
        f"   fake: checking {fake.NAME}",
        *[f"   fake: {step}" for step in fake.STEPS],
        "   disk4: written and read back",
    ]
    # macOS is asked for its password just before the drive is opened, in the stage write
    (asked,) = window.events("asks-password")
    at = lines.index(asked)
    assert lines[at - 1] == {"event": "stage", "key": "write"}
    assert lines[at + 1]["event"] == "progress" and lines[at + 1]["key"] == "write"
    assert finished == {
        "event": "finished",
        "ok": True,
        "target": start(mac)["target"],
        "seconds": finished["seconds"],
    }
    assert isinstance(finished["seconds"], int) and finished["seconds"] >= 0
    assert lines[-1] == finished
    the_drive_holds(mac.drive_file, fake.sample(mac.root))
    assert [what for what, _ in mac.calls] == [
        "download",
        "check",
        "make",
        "unmount",
        "opener",
        "eject",
    ]
    assert mac.calls[2][1] == str(mac.window / service.IMAGE)
    # the image is removed after a good write; what was downloaded stays
    assert not (mac.window / service.IMAGE).exists()
    assert not (mac.window / service.MARK).exists()
    assert (mac.work / fake.NAME).is_file()


def test_a_job_for_a_file_makes_the_image_where_asked_and_leaves_it(mac: fake.Fakes) -> None:
    (mac.work / fake.NAME).write_bytes(b"the restore image")
    out = mac.root / "elsewhere" / "darwin-pi5.img"
    with Window(mac.tools()) as window:
        answer = window.ask(
            id=1,
            do="start",
            image={"from": "file", "path": str(mac.work / fake.NAME)},
            radio=True,
            settings=fake.settings(),
            target={"kind": "file", "path": str(out)},
        )
        finished = window.finished()
    assert [stage["key"] for stage in answer["result"]["stages"]] == [
        "radio",
        "check",
        "open",
        "kernel",
        "volumes",
        "disk",
    ]
    assert finished["ok"] is True and finished["target"] == {"kind": "file", "path": str(out)}
    assert out.read_bytes() == fake.sample(mac.root).read_bytes()
    assert [what for what, _ in mac.calls] == ["radio", "check", "make"]
    assert [note for note in window.events("log") if "stays off" in note["text"]] == []


def test_the_radio_stays_off_when_it_is_not_asked_for(mac: fake.Fakes) -> None:
    (mac.work / fake.NAME).write_bytes(b"the restore image")
    with Window(mac.tools()) as window:
        window.ask(id=1, do="start", **start(mac))
        assert window.finished()["ok"] is True
        logs = [line["text"] for line in window.events("log")]
    assert logs[:2] == image.radio_notes({})
    assert "radio" not in window.stages() and "download" not in window.stages()
    assert window.stages() == ["check", "open", "kernel", "volumes", "disk", "write", "read-back"]


def test_start_while_work_is_going_on_is_busy_and_the_rest_is_answered(mac: fake.Fakes) -> None:
    mac.slow = 5
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        window.wait(lambda line: line.get("text") == WORKING)
        busy = window.ask(id=2, do="start", **start(mac))
        look = window.ask(id=3, do="look")
        drives_now = window.ask(id=4, do="drives")
        check = window.ask(id=5, do="check", settings=fake.settings())
        window.send('{"id":6,"do":"stop"}')
        window.finished()
        answered = window.wait(lambda line: line.get("id") == 6)
    assert busy["ok"] is False and busy["error"]["key"] == "busy"
    assert fake.MARKED not in json.dumps(busy)
    assert look["ok"] and drives_now["ok"] and check["result"] == {"problems": []}
    assert answered == {"id": 6, "ok": True, "result": {}}


def test_stop_ends_the_work_and_says_so(mac: fake.Fakes) -> None:
    mac.slow = 10
    before = mac.drive_file.read_bytes()
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        window.wait(lambda line: line.get("text") == WORKING)
        window.send('{"id":2,"do":"stop"}')
        finished = window.finished()
        answered = window.wait(lambda line: line.get("id") == 2)
        lines = window.lines
        idle = window.ask(id=3, do="stop")
        again = window.ask(id=4, do="stop")
    assert finished == {
        "event": "finished",
        "ok": False,
        "error": service.STOPPED,
        "stage": "kernel",
    }
    assert answered == {"id": 2, "ok": True, "result": {}}
    assert lines.index(finished) < lines.index(answered)  # the work has ended, then the answer
    assert idle == {"id": 3, "ok": True, "result": {}} and again["ok"]
    assert mac.drive_file.read_bytes() == before  # nothing was written
    assert [what for what, _ in mac.calls] == ["download", "check"]


def test_quit_ends_the_engine_after_the_work_is_stopped(mac: fake.Fakes) -> None:
    mac.slow = 10
    before = mac.drive_file.read_bytes()
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        window.wait(lambda line: line.get("text") == WORKING)
        window.send('{"id":2,"do":"quit"}')
        answered = window.wait(lambda line: line.get("id") == 2)
        lines = window.lines
    assert [line.get("event") for line in lines[-2:]] == ["finished", None]
    assert lines[-2]["error"]["key"] == "stopped"
    assert answered == {"id": 2, "ok": True, "result": {}} and lines[-1] == answered
    assert mac.drive_file.read_bytes() == before


@pytest.mark.parametrize(
    ("fail_at", "stage", "key", "words", "kept"),
    [
        ("radio", "radio", "radio", "download failed", False),
        ("download", "download", "download", "the download stopped", False),
        ("check", "check", "check", "SHA-256", False),
        ("restore", "open", "open", "stopped at restore", False),
        ("kernel", "kernel", "kernel", "stopped at kernel", False),
        ("isc", "volumes", "volumes", "stopped at isc", False),
        ("volumes", "volumes", "volumes", "stopped at volumes", False),
        ("payloads", "disk", "disk", "stopped at payloads", False),
        ("disk", "disk", "disk", "stopped at disk", False),
        ("write", "write", "write", "second copy is at sector", True),
        ("read-back", "read-back", "read-back", "does not give back", True),
        ("unmount", "write", "in-use", "Finder.app", True),
        ("opener", "write", "not-allowed", "Authorization failed", True),
    ],
)
def test_a_failure_at_each_stage_is_one_finished_that_names_it(
    mac: fake.Fakes, fail_at: str, stage: str, key: str, words: str, kept: bool
) -> None:
    mac.fail_at = fail_at
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac, radio=fail_at == "radio"))["ok"] is True
        finished = window.finished()
        after = window.ask(id=2, do="look")
        assert (mac.window / service.IMAGE).is_file() is kept  # for a second writing
    assert finished["ok"] is False and finished["stage"] == stage
    assert finished["error"]["key"] == key and words in finished["error"]["text"]
    assert set(finished["error"]) == {"key", "text", "hint", "code"}
    assert window.events("finished") == [finished] and after["ok"] is True
    # another engine could not use it, the password being in no file: it goes with this one
    assert not (mac.window / service.IMAGE).exists()


# ---- what is kept, and what is made again ----


def test_the_image_kept_after_a_failed_write_is_written_again_without_being_made(
    mac: fake.Fakes,
) -> None:
    mac.change = True
    kept = mac.window / service.IMAGE
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        first = window.finished()
        assert (first["error"]["key"], first["stage"]) == ("another-drive", "write")
        size = fake.sample(mac.root).stat().st_size + 7 * MIB
        assert kept.is_file() and mac.drive_file.read_bytes() == b"\xaa" * size
        mark = json.loads((mac.window / service.MARK).read_text(encoding="utf-8"))
        assert set(mark) == {"digest"} and len(mark["digest"]) == 64
        mac.calls.clear()
        # the drive as it is now: the image is there for these very answers, password included
        again = window.ask(id=2, do="start", **start(mac))
        assert [stage["key"] for stage in again["result"]["stages"]] == ["write", "read-back"]
        second = window.finished()
    assert second["ok"] is True
    assert [what for what, _ in mac.calls] == ["verify", "unmount", "opener", "eject"]
    assert not kept.exists() and not (mac.window / service.MARK).exists()
    the_drive_holds(mac.drive_file, fake.sample(mac.root))


def test_what_was_made_for_other_answers_is_made_again(mac: fake.Fakes) -> None:
    mac.fail_at = "opener"
    kept = mac.window / service.IMAGE
    other = fake.settings(password="another-pass-1")
    assert other["password"] != fake.MARKED
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        assert window.finished()["error"]["key"] == "not-allowed" and kept.is_file()
        # the same session, another password: the volumes may be the other password's
        mac.calls.clear()
        made = window.ask(id=2, do="start", **start(mac, settings=other))
        assert "open" in [stage["key"] for stage in made["result"]["stages"]]
        assert window.finished()["error"]["key"] == "not-allowed"
        assert [what for what, _ in mac.calls] == ["make", "unmount", "opener"]
        # the same session, the same answers: written again without being made
        mac.calls.clear()
        same = window.ask(id=3, do="start", **start(mac, settings=other))
        assert [stage["key"] for stage in same["result"]["stages"]] == ["write", "read-back"]
        assert window.finished()["error"]["key"] == "not-allowed"
        assert [what for what, _ in mac.calls] == ["verify", "unmount", "opener"]
    # another session cannot know whether the password was the same: made again
    with Window(mac.tools()) as window:
        made = window.ask(id=4, do="start", **start(mac, settings=other))
        assert "open" in [stage["key"] for stage in made["result"]["stages"]]
        assert window.finished()["error"]["key"] == "not-allowed"


def test_the_volumes_of_other_answers_are_not_trusted(mac: fake.Fakes) -> None:
    mac.window.mkdir()
    (mac.window / "state.json").write_text(
        '{"kernel": {"from": "a"}, "isc": {"from": "c"}, "macos": {"from": "b", "account": "x"}}'
    )
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        assert window.finished()["ok"] is True
    steps = json.loads((mac.window / "state.json").read_text(encoding="utf-8"))
    assert steps == {"kernel": {"from": "a"}, "isc": {"from": "c"}}


@pytest.mark.parametrize("kept", [False, True])
def test_the_password_is_in_nothing_but_the_request_line(mac: fake.Fakes, kept: bool) -> None:
    mac.fail_at = "" if kept else "opener"
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        finished = window.finished()
        window.ask(id=2, do="check", settings=fake.settings())
        raw = "\n".join(window.raw)
    assert finished["ok"] is kept
    assert fake.MARKED.encode() not in everywhere(mac)
    assert fake.MARKED not in raw


def test_an_internal_error_says_its_class_and_its_message_with_the_password_hidden(
    mac: fake.Fakes,
) -> None:
    mac.fail_at = "internal"
    with Window(mac.tools()) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        finished = window.finished()
        after = window.ask(id=2, do="look")
        raw = "\n".join(window.raw)
    assert finished["ok"] is False and finished["stage"] == "kernel"
    assert finished["error"]["key"] == "internal"
    assert finished["error"]["text"] == "RuntimeError: the password of the account is ••••"
    assert "Traceback" in raw and "in make" in raw and fake.MARKED not in raw
    assert after["ok"] is True  # the engine goes on


def test_an_unexpected_error_of_the_engine_is_one_answer_and_the_engine_goes_on(
    mac: fake.Fakes,
) -> None:
    def broken(_kit: Path) -> dict:
        raise RuntimeError("nothing foreseen")

    with Window(dataclasses.replace(mac.tools(), manifest=broken)) as window:
        answer = window.ask(id=1, do="look")
        after = window.ask(id=2, do="choices")
    assert answer == {
        "id": 1,
        "ok": False,
        "error": {
            "key": "internal",
            "text": "RuntimeError: nothing foreseen",
            "hint": "please tell the project, with the log above",
            "code": 1,
        },
    }
    assert "in broken" in "\n".join(line["text"] for line in window.events("log"))  # the trace
    assert after["ok"] is True


# ---- the child ----


def test_the_job_runs_in_a_child_of_its_own_group(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    environment_of(mac, monkeypatch)
    seen: list[tuple[list[str], dict]] = []
    real = subprocess.Popen

    def popen(arguments: list[str], **more: object) -> subprocess.Popen[bytes]:
        seen.append((arguments, more))
        return real(arguments, **more)  # type: ignore[arg-type]

    monkeypatch.setattr(subprocess, "Popen", popen)
    spawns = Spawns()
    with Window(mac.tools(), spawn=spawns) as window:
        answer = window.ask(id=1, do="start", **start(mac))
        finished = window.finished()
    assert answer["ok"] is True and [stage["key"] for stage in answer["result"]["stages"]] == WHOLE
    assert finished["ok"] is True and finished["target"] == start(mac)["target"]
    assert window.events("asks-password") == [{"event": "asks-password"}]
    pid = int((mac.root / "child.pid").read_text())
    assert pid != os.getpid()  # a child, not a thread
    assert spawns.groups == [(pid, pid)]  # alone in its process group
    ((arguments, more),) = [call for call in seen if "job" in call[0]]
    assert fake.MARKED not in " ".join(arguments) and "env" not in more  # nothing of it there
    assert arguments[:4] == [sys.executable, "-I", "-B", "-c"]
    assert arguments[-2:] == [str(mac.kit), "job"]
    assert more["stdin"] == subprocess.PIPE and more["start_new_session"] is True
    assert spawns.children[0].code() == 0
    the_drive_holds(mac.drive_file, fake.sample(mac.root))


def test_stop_ends_the_child_with_sigterm(mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch) -> None:
    mac.slow = 30
    environment_of(mac, monkeypatch)
    spawns = Spawns()
    with Window(mac.tools(), spawn=spawns) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        window.wait(lambda line: line.get("text") == WORKING)
        window.send('{"id":2,"do":"stop"}')
        finished = window.finished()
        answered = window.wait(lambda line: line.get("id") == 2)
        pid = child_pid(mac)
    assert finished == {
        "event": "finished",
        "ok": False,
        "error": service.STOPPED,
        "stage": "kernel",
    }
    assert answered == {"id": 2, "ok": True, "result": {}}
    assert spawns.children[0].code() == 130 and gone(pid)


def test_a_child_that_ignores_the_term_is_killed_and_what_it_left_is_detached(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    mac.stuck = True
    mac.attached = ["disk7", "disk8"]
    environment_of(mac, monkeypatch)
    monkeypatch.setattr(service, "GRACE", 0.6)
    spawns = Spawns()
    with Window(mac.tools(), spawn=spawns) as window:
        assert window.ask(id=1, do="start", **start(mac))["ok"] is True
        window.wait(lambda line: line.get("text") == WORKING)
        window.send('{"id":2,"do":"stop"}')
        finished = window.finished()
        answered = window.wait(lambda line: line.get("id") == 2)
        logs = [line["text"] for line in window.events("log")]
        pid = child_pid(mac)
    assert finished["error"]["key"] == "stopped" and answered["result"] == {}
    assert spawns.children[0].code() == -9 and gone(pid)
    assert [who for what, who in mac.calls if what == "detach"] == ["disk7", "disk8"]
    assert [line for line in logs if "detached" in line] == [
        "disk7, left attached, is detached",
        "disk8, left attached, is detached",
    ]


def test_a_second_signal_to_a_child_that_is_ending_is_no_error() -> None:
    """macOS answers EPERM, and not ESRCH, for a group whose last process is dead and not yet
    waited for: the engine kills a child that ignores its stop at each turn of its loop."""
    process = subprocess.Popen(
        [sys.executable, "-c", ""], stdin=subprocess.PIPE, start_new_session=True
    )
    state, end = "", time.monotonic() + 60
    while not state.startswith("Z") and time.monotonic() < end:  # dead, and not waited for
        state = subprocess.run(
            ["ps", "-o", "stat=", "-p", str(process.pid)], capture_output=True, text=True
        ).stdout.strip()
    assert state.startswith("Z")
    child = service.Child(process)
    child.terminate()
    child.kill()
    assert not child.alive()
    child.kill()  # and once it is gone
    child.close()


def test_the_engine_as_the_shell_starts_it_speaks_only_json_on_its_output(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    environment = environment_of(mac, monkeypatch)
    monkeypatch.setenv(fake.STRAY, "1")
    environment[fake.STRAY] = "1"
    shell = Shell(environment)
    try:
        assert shell.ask(id=1, do="start", **start(mac))["ok"] is True
        finished = shell.finished()
        shell.end_input()
        code = shell.finish()
    finally:
        if shell.process.poll() is None:
            shell.kill()
    assert finished["ok"] is True and code == 0
    assert all(json.loads(line) for line in shell.raw)  # one JSON object a line, nothing stray
    logs = [line["text"] for line in shell.events("log")]
    assert {line for line in logs if "stray" in line} == {
        "stray words on the standard output",
        "stray words on the standard error",
        "stray words from a child",
    }
    assert shell.errors == [] and fake.MARKED not in "\n".join(shell.raw)


def test_the_password_of_a_child_s_job_is_in_nothing_but_the_request_line(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    environment = environment_of(mac, monkeypatch)
    assert fake.MARKED not in " ".join(environment.values())  # nor in the environment of a child
    for fail_at in ("", "internal"):
        mac.fail_at = fail_at
        environment[fake.FAIL_AT] = fail_at
        shell = Shell(environment)
        try:
            shell.ask(id=1, do="start", **start(mac))
            finished = shell.finished()
            shell.end_input()
            shell.finish()
        finally:
            if shell.process.poll() is None:
                shell.kill()
        assert finished["ok"] is (fail_at == "")
        assert fake.MARKED not in "\n".join(shell.raw + shell.errors)
        assert "••••" in shell.raw[-1] or fail_at == ""
        assert fake.MARKED.encode() not in everywhere(mac)


def test_the_end_of_the_engine_s_input_ends_the_child(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    mac.slow = 60
    shell = Shell(environment_of(mac, monkeypatch))
    try:
        assert shell.ask(id=1, do="start", **start(mac))["ok"] is True
        pid = child_pid(mac)
        shell.end_input()
        code = shell.finish()
    finally:
        if shell.process.poll() is None:
            shell.kill()
    assert code == 0 and shell.events("finished")[0]["error"]["key"] == "stopped"
    assert gone(pid)


def test_the_engine_killed_ends_the_child_too(
    mac: fake.Fakes, monkeypatch: pytest.MonkeyPatch
) -> None:
    mac.slow = 60
    shell = Shell(environment_of(mac, monkeypatch))
    try:
        assert shell.ask(id=1, do="start", **start(mac))["ok"] is True
        pid = child_pid(mac)
        shell.kill()
        shell.process.wait(10)
    finally:
        if shell.process.poll() is None:
            shell.kill()
    assert gone(pid)  # its pipe to the engine closed: the job stopped by itself


# ---- the opening by authopen ----


@pytest.fixture
def authopen(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    """``authopen`` as a small Python program: it sends the descriptor of the file that is asked
    for, unless told to refuse, or to send another one's."""
    program = tmp_path / "authopen.py"
    program.write_text(FAKE_AUTHOPEN, encoding="utf-8")
    monkeypatch.setenv("FAKE_AUTHOPEN_SAW", str(tmp_path / "saw"))
    return program


def test_authopen_hands_over_the_descriptor_and_waits_for_the_socket_to_close(
    tmp_path: Path, authopen: Path
) -> None:
    file = tmp_path / "rdisk4"
    file.write_bytes(b"nothing yet")
    asked: list[str] = []
    opener = drives.Authopen(lambda: asked.append("asked"), program=[sys.executable, str(authopen)])
    with opener(str(file)) as target:
        assert asked == ["asked"]  # macOS is asked just before
        target.seek(0)
        target.write(b"written as root")
    assert file.read_bytes() == b"written as root"
    assert (tmp_path / "saw").read_text() == f"-stdoutpipe -o 34 {file}"  # O_RDWR | O_EXLOCK


def test_a_refusal_by_macos_or_the_user_writes_nothing(
    tmp_path: Path, authopen: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("FAKE_AUTHOPEN_MODE", "refuse")
    file = tmp_path / "rdisk4"
    file.write_bytes(b"untouched")
    opener = drives.Authopen(program=[sys.executable, str(authopen)])
    with pytest.raises(InstallError) as refused, opener(str(file)):
        pass
    assert refused.value.key == "not-allowed" and refused.value.code == common.EXIT_REFUSED
    assert "Authorization failed" in str(refused) and "administrator" in refused.value.hint
    assert file.read_bytes() == b"untouched"


def test_a_descriptor_of_another_file_is_not_the_drive(
    tmp_path: Path, authopen: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    other = tmp_path / "another"
    other.write_bytes(b"somebody else's")
    monkeypatch.setenv("FAKE_AUTHOPEN_OTHER", str(other))
    file = tmp_path / "rdisk4"
    file.write_bytes(b"untouched")
    opener = drives.Authopen(program=[sys.executable, str(authopen)])
    with pytest.raises(InstallError) as refused, opener(str(file)):
        pass
    assert refused.value.key == "another-drive"
    assert file.read_bytes() == b"untouched" and other.read_bytes() == b"somebody else's"


# ---- what the engine and the command line share ----


def test_a_step_of_the_state_can_be_forgotten(tmp_path: Path) -> None:
    made = tmp_path / "made"
    made.write_bytes(b"x")
    image.State(tmp_path).set("kernel", ["a"], more=1)
    image.State(tmp_path).set("macos", ["b"], account="marie")
    before = (tmp_path / "state.json").read_text()
    image.State(tmp_path).forget("isc")  # nothing to forget: nothing is written
    assert (tmp_path / "state.json").read_text() == before
    image.State(tmp_path).forget("macos")
    assert set(image.State(tmp_path).steps) == {"kernel"}
    assert image.State(tmp_path).done("kernel", ["a"], made)


def test_image_make_tells_its_steps_and_opens_where_it_is_told(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    told: list[str] = []
    monkeypatch.setattr(image, "read_manifest", lambda _kit: {"files": []})
    monkeypatch.setattr(image, "check_kit", lambda _kit, _manifest: None)
    monkeypatch.setattr(image, "need_free", lambda *_: None)
    monkeypatch.setattr(image.medias, "check_ipsw", lambda _path: None)
    opened: list[Path] = []

    def far_enough(*_: object) -> None:
        raise InstallError("far enough")

    def opening(_kit: Path, _ipsw: Path, folder: Path) -> None:
        opened.append(folder)
        raise InstallError("far enough")

    monkeypatch.setattr(image.medias, "open_ipsw", opening)
    request = image.Request(
        kit=tmp_path,
        work=tmp_path / "work",
        out=tmp_path / "out.img",
        size=image.DEFAULT_SIZE,
        profile="open",
        local_network=False,
        second_screen=False,
        ipsw=tmp_path / "x.ipsw",
        media=None,
        radio={},
        choices=lambda: rootfs.Choices("marie", "Marie", "a secret!"),
        opened=tmp_path / "shared" / "opened",
        on_step=told.append,
    )
    with pytest.raises(InstallError, match="far enough"):
        image.make(request)
    assert told == ["kit", "restore"] and opened == [tmp_path / "shared" / "opened"]


def test_the_listener_of_the_common_gets_what_the_terminal_would_show() -> None:
    class Ear:
        def __init__(self) -> None:
            self.said: list[str] = []
            self.warned: list[str] = []
            self.bars: list[tuple[str, int, int]] = []

        def say(self, message: str) -> None:
            self.said.append(message)

        def warn(self, message: str) -> None:
            self.warned.append(message)

        def progress(self, what: str, done: int, total: int) -> None:
            self.bars.append((what, done, total))

    ear = Ear()
    common.listen(ear)
    try:
        common.say("a line")
        common.warn("a warning")
        common.Progress("writing", 100).end()
        quick = common.Progress("copy", 1000)
        for _ in range(1000):
            quick.add(1)
        quick.end()
        assert ear.bars == [("writing", 0, 100), ("copy", 1000, 1000)]
        slow = common.Progress("slow", 4000)
        end = time.monotonic() + 1.05
        while time.monotonic() < end:
            slow.add(10)
            time.sleep(0.005)
        during = len(ear.bars) - 2
        slow.end()
        assert during <= 4  # at most four times a second
        assert ear.bars[-1] == ("slow", slow.done, 4000)  # and once at the end
    finally:
        common.listen(None)
    assert (ear.said, ear.warned) == (["a line"], ["a warning"])


def test_without_a_listener_the_messages_print_as_before(
    capsys: pytest.CaptureFixture[str],
) -> None:
    common.say("a line")
    common.warn("a warning")
    progress = common.Progress("copy", 1000)
    progress.add(1000)
    progress.end()
    assert capsys.readouterr() == ("a line\n", "warning: a warning\n")  # a line every 20 s only


def test_the_download_tells_a_listener_how_far_it_is(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    part = tmp_path / (media.IPSW_NAME + ".part")

    class Curl:
        """curl of the test: 1.2 s, 4000 bytes in four steps, then exit code 6."""

        def __init__(self, *_arguments: object, **_more: object) -> None:
            self.begun = time.monotonic()
            self.returncode: int | None = None

        def poll(self) -> int | None:
            elapsed = time.monotonic() - self.begun
            part.write_bytes(b"x" * min(4000, int(elapsed / 0.3) * 1000))
            self.returncode = 6 if elapsed >= 1.2 else None
            return self.returncode

        def wait(self, timeout: int | None = None) -> int:
            assert self.returncode is not None
            return self.returncode

        def kill(self) -> None:
            pass

    monkeypatch.setattr(media.subprocess, "Popen", Curl)
    seen: list[tuple[str, int, int]] = []
    ear = types.SimpleNamespace(
        say=lambda _message: None,
        warn=lambda _message: None,
        progress=lambda what, done, total: seen.append((what, done, total)),
    )
    common.listen(ear)
    try:
        with pytest.raises(InstallError, match="download stopped"):
            media.download_ipsw(tmp_path)
    finally:
        common.listen(None)
    assert seen[0][0] == "downloading" and seen[-1] == ("downloading", 4000, media.IPSW_SIZE)
    assert 2 <= len(seen) <= 6 and [done for _, done, _ in seen] == sorted(
        done for _, done, _ in seen
    )
    quiet = media._curl_command(part, "https://example.com/x", quiet=True)
    assert quiet[:5] == [media.CURL, "-q", "--silent", "--show-error", "--fail"]
    bar = media._curl_command(part, "https://example.com/x", quiet=False)
    assert "--silent" not in bar and "--show-error" not in bar


def test_without_a_listener_the_download_shows_curl_s_own_bar(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    commands: list[list[str]] = []

    def run(command: list[str], **_more: object) -> subprocess.CompletedProcess[bytes]:
        commands.append(command)
        return subprocess.CompletedProcess(command, 7, b"", b"")

    monkeypatch.setattr(media.subprocess, "run", run)
    with pytest.raises(InstallError, match="download stopped"):
        media.download_ipsw(tmp_path)
    (command,) = commands
    assert "--silent" not in command and command[0] == media.CURL
    assert capsys.readouterr().out.endswith("\n")  # curl's last line is closed


def test_a_drive_in_use_without_a_terminal_says_what_to_do_next(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    busy = b"Unmount of disk4 failed: at least one volume could not be unmounted\n"

    def diskutil(*_arguments: object, **_more: object) -> subprocess.CompletedProcess[bytes]:
        return subprocess.CompletedProcess([], 1, b"", busy)

    monkeypatch.setattr(hosts, "host", lambda *_: MacHost())  # diskutil's words, on any machine
    monkeypatch.setattr(drives.subprocess, "run", diskutil)
    monkeypatch.setattr(sys.stdin, "isatty", lambda: False, raising=False)
    with pytest.raises(InstallError) as stopped:
        drives.unmount("disk4", again="start again")
    assert stopped.value.key == "in-use"
    assert (
        stopped.value.hint
        == "close what uses it: a window of the Finder, a program, a copy; then start again"
    )


def test_every_refusal_of_a_drive_has_its_word(monkeypatch: pytest.MonkeyPatch) -> None:
    listed = drives.list_drives(fake.FakeDiskutil(64 * 10**9))
    (good, system) = sorted(listed, key=lambda drive: drive.device)[1], listed[0]
    assert good.refused == "" and good.why == ""
    assert system.refused.startswith("macOS runs from it") and system.why == "system"
    with pytest.raises(InstallError) as refused:
        drives.choose("disk99", listed)
    assert (refused.value.key, str(refused.value)) == ("not-a-drive", "no drive is called disk99")
    with pytest.raises(InstallError) as refused:
        drives.choose("disk0", listed)
    assert refused.value.key == "system"
    with pytest.raises(InstallError) as refused:
        drives.named(good, "Good")
    assert refused.value.key == "another-name"
    seen: list[list[str]] = []
    monkeypatch.setattr(hosts, "host", lambda *_: MacHost())
    monkeypatch.setattr(drives, "run", lambda command, **_more: seen.append(command))
    drives.eject("disk4")
    assert seen == [["diskutil", "eject", "disk4"]]


def test_the_images_attached_from_a_folder_are_found(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    here, elsewhere = tmp_path / "window", tmp_path / "elsewhere"
    listed = plistlib.dumps(
        {
            "images": [
                {
                    "image-path": str(here / "macos.img.part"),
                    "system-entities": [{"dev-entry": "/dev/disk7"}, {"dev-entry": "/dev/disk7s1"}],
                },
                {
                    "image-path": str(elsewhere / "other.dmg"),
                    "system-entities": [{"dev-entry": "/dev/disk9"}],
                },
                {
                    "image-path": str(elsewhere / "exact.img"),
                    "system-entities": [{"dev-entry": "/dev/disk5"}],
                },
            ]
        }
    )
    monkeypatch.setattr(service, "run", lambda *_a, **_kw: listed)
    assert service.attached(here, [elsewhere / "exact.img"]) == ["disk7", "disk5"]
    assert service.attached(here) == ["disk7"]


def test_what_an_error_becomes() -> None:
    assert service.refused(InstallError("no room", code=common.EXIT_MISSING)) == {
        "key": "missing",
        "text": "no room",
        "hint": "",
        "code": 3,
    }
    assert (
        service.refused(InstallError("a drive", key="another-drive", code=5))["key"]
        == "another-drive"
    )
    assert service.refused(OSError(28, "No space left"))["key"] == "room"
    assert service.refused(OSError(13, "denied"))["key"] == "not-allowed"
    assert service.refused(RuntimeError("boom")) == {
        "key": "internal",
        "text": "RuntimeError: boom",
        "hint": "please tell the project, with the log above",
        "code": 1,
    }
    assert (
        service.refused(RuntimeError("boom"), lambda text: text.replace("boom", "••••"))["text"]
        == "RuntimeError: ••••"
    )


# ---- the command line does not change ----


RADIO = (
    "Take the firmware of the Wi-Fi and Bluetooth chip from its distributors (4 files, 0.7 MB)? "
    "[Y/n]: Wi-Fi stays off: its firmware is not given "
    "(`radio --download`, or --radio-firmware DIR)\n"
    "Bluetooth stays off: no BCM4345C0.hcd (`radio --download`, or --radio-firmware DIR)\n"
    "The account of the Pi's macOS (an administrator):\n  Short name, in small letters: "
)
KEYBOARDS = "Keyboard (us, abc, french, british, german, swiss-french, swiss-german, canadian)"


@pytest.mark.parametrize(
    ("name", "extra", "answers", "out", "err", "code"),
    [
        (
            "asked",
            [],
            ["n", "marie", "", "a secret!", "a secret!", "", "", "", ""],
            RADIO
            + f"  Full name [Marie]:   Name of the computer [darwin-pi5]:   Language [fr-FR]: "
            f"  {KEYBOARDS} [french]:   Time zone [Europe/Paris]:    made for marie\n"
            "Next: ./darwin-pi5-install write WORK/darwin-pi5.img\n",
            "",
            0,
        ),
        (
            "upper",
            [],
            ["n", "Marie"],
            RADIO,
            "error: 'Marie' is not a short name (example: marie)\n",
            2,
        ),
        (
            "root",
            [],
            ["n", "root"],
            RADIO,
            "error: 'root' is a name of the system's\n",
            2,
        ),
        (
            "slips",
            [],
            [
                "n",
                "marie",
                "",
                "a secret!",
                "a secrte!",
                "abc",
                "abc",
                "a secret!",
                "a secret!",
                "a b; rm",
                "french",
                "dvorak",
                "Nowhere",
            ],
            RADIO
            + "  Full name [Marie]:   the two are not the same\n  a password has 4 characters "
            "at least, letters without accents, digits, signs\n"
            "  Name of the computer [darwin-pi5]: "
            f"  Language [fr-FR]:   {KEYBOARDS} [us]:   Time zone [Europe/Paris]: ",
            "error: 'a b; rm' is not a name of a computer (example: darwin-pi5)\n",
            2,
        ),
        (
            "dry",
            [
                "--name",
                "marie",
                "--password-file",
                "PASSWORD",
                "--hostname",
                "pi",
                "--language",
                "fr-FR",
                "--keyboard",
                "french",
                "--timezone",
                "Europe/Paris",
                "--dry-run",
                "--no-radio",
            ],
            [],
            "1. would check each file of the kit against its manifest\n"
            "2. would open IPSW: the System volume, two cryptexes, the kernel collection, "
            "trust caches "
            "(one GET on Apple's public key server)\n"
            "3. would join Apple's kexts to our kernel, and make the trust cache\n"
            "4. would make the small container iSC (xART, Preboot, Hardware)\n"
            "5. would make the container of macOS (56.0 GB): System as a clone, Data, Preboot, VM; "
            "the account; owners and flags written offline\n"
            "6. would pack the payloads (open, strict); strict is the one that starts\n"
            "7. would put it together in WORK/darwin-pi5.img and check it, Apple's fsck included\n",
            "",
            0,
        ),
    ],
)
def test_the_command_line_prints_what_it_printed_before(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
    name: str,
    extra: list[str],
    answers: list[str],
    out: str,
    err: str,
    code: int,
) -> None:
    work = tmp_path / "work"
    ipsw, password = tmp_path / "x.ipsw", tmp_path / "password"
    password.write_text("abc\n")
    typed = iter(answers)

    def ask(question: str) -> str:
        print(question, end="")
        return next(typed)

    monkeypatch.setattr(builtins, "input", ask)
    monkeypatch.setattr(cli.getpass, "getpass", lambda _question: next(typed))
    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(settings, "mac_language", lambda: "fr-FR")
    monkeypatch.setattr(settings, "mac_zone", lambda: "Europe/Paris")
    monkeypatch.setattr(cli.media, "find_ipsw", lambda _folders: ipsw)
    monkeypatch.setattr(
        cli.image,
        "make",
        lambda request: (print(f"   made for {request.choices().name}"), request.out)[1],
    )
    monkeypatch.setattr(
        cli.radio, "download", lambda _folder: (_ for _ in ()).throw(AssertionError("network"))
    )
    arguments = ["image", "--work", str(work), *extra]
    if "PASSWORD" in arguments:
        arguments[arguments.index("PASSWORD")] = str(password)
    assert cli.main(arguments) == code
    said = capsys.readouterr()
    for place in ("WORK", "IPSW", "PASSWORD"):
        out = out.replace(
            place, {"WORK": str(work), "IPSW": str(ipsw), "PASSWORD": str(password)}[place]
        )
    assert (said.out, said.err) == (out, err)


def test_serve_and_job_are_not_in_the_help_and_serve_is_a_command() -> None:
    help_ = cli.parser().format_help()
    assert not [line for line in help_.splitlines() if line.strip().startswith(("serve", "job"))]
    assert cli.parser().parse_args(["serve"]).action is cli.serve_command
    assert cli.parser().parse_args(["job"]).action is cli.job_command


def test_the_service_is_in_the_kit() -> None:
    names = [item.path for item in kit._python_items()]
    assert {"tools/installer/service.py", "tools/installer/settings.py"} <= set(names)


def test_the_engine_speaks_under_the_python_of_a_mac() -> None:
    python = "/usr/bin/python3"
    if not Path(python).exists():
        pytest.skip("no /usr/bin/python3")
    done = subprocess.run(
        [python, "-m", "tools.installer.cli", "serve"],
        input=ACCEPTANCE,
        capture_output=True,
        text=True,
        cwd=str(ROOT),
    )
    assert done.returncode == 0, done.stderr[-600:]
    answers = [json.loads(line) for line in done.stdout.splitlines()]
    assert [answer["id"] for answer in answers] == [1, 2, None, 3]
    assert answers[0]["result"]["keyboards"] == list(rootfs.KEYBOARDS)
    assert answers[1]["error"]["key"] == "bad-request"
    assert answers[-1] == {"id": 3, "ok": True, "result": {}}
    assert done.stderr == ""


def test_the_engine_speaks_from_the_repository() -> None:
    done = subprocess.run(
        [sys.executable, "-m", "tools.installer.cli", "serve"],
        input=ACCEPTANCE,
        capture_output=True,
        text=True,
        cwd=str(ROOT),
    )
    assert done.returncode == 0 and done.stderr == "", done.stderr[-600:]
    answers = [json.loads(line) for line in done.stdout.splitlines()]
    assert [answer["id"] for answer in answers] == [1, 2, None, 3]
    assert all(len(line) <= service.LIMIT for line in done.stdout.splitlines())


def test_the_engine_looks_for_the_restore_image_in_its_own_folder_only(mac: fake.Fakes) -> None:
    """macOS asks the user before an application looks in Downloads or on the Desktop."""
    assert service.places(mac.tools()) == [mac.tools().work]


def test_the_engine_ends_cleanly_while_its_input_is_still_open(tmp_path: Path) -> None:
    """The shell sends ``quit`` and keeps the pipe: Python's own end must not abort on it."""
    process = subprocess.Popen(
        [sys.executable, "-B", "-m", "tools.installer.cli", "serve"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=ROOT,
        env={**os.environ, "HOME": str(tmp_path)},
    )
    assert process.stdin is not None and process.stdout is not None
    assert process.stderr is not None
    process.stdin.write(b'{"id": 1, "do": "quit"}\n')
    process.stdin.flush()
    assert process.wait(timeout=30) == 0  # with the input open
    assert json.loads(process.stdout.read()) == {"id": 1, "ok": True, "result": {}}
    assert process.stderr.read() == b""
    process.stdin.close()
    process.stdout.close()
    process.stderr.close()
