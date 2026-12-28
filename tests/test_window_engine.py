"""The fake engine of the window (tools/window/fake_engine.py) speaks the contract of
tools/window/README.md: it is asked as the shell asks it, a JSON line in, a JSON line out.
"""

from __future__ import annotations

import ast
import json
import os
import queue
import subprocess
import sys
import threading
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import pytest

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / "tools" / "window" / "fake_engine.py"
STAGES = ("radio", "download", "check", "open", "kernel", "volumes", "disk", "write", "read-back")
REFUSED = (
    "system",
    "not-whole",
    "not-physical",
    "inside",
    "write-protected",
    "sector-size",
    "too-small",
)
SIZED = {"download", "disk", "write", "read-back"}
LINE_LONGEST = 1 << 20
SECRET = "open-sesame-7"
GOOD = {
    "name": "marie",
    "full_name": "Marie",
    "password": SECRET,
    "hostname": "pi",
    "language": "fr-FR",
    "keyboard": "french",
    "timezone": "Europe/Paris",
    "autologin": False,
    "second_screen": False,
    "local_network": False,
}
TARGET_FILE = "/Users/demo/Downloads/UniversalMac_27.2.1_26B131_Restore.ipsw"


class Engine:
    """The engine, asked as the shell does: a line in, a line out."""

    def __init__(
        self,
        *options: str,
        arguments: list[str] | None = None,
        environment: dict[str, str] | None = None,
    ) -> None:
        env = dict(os.environ)
        env.pop("FAKE_ENGINE_OPTIONS", None)  # what is around must not decide here
        env.update(environment or {})
        self.process = subprocess.Popen(
            [sys.executable, str(ENGINE), *(arguments or ["serve", "--speed", "8"]), *options],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            env=env,
        )
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.events: list[dict[str, Any]] = []  # what came before an answer waited for
        self.seen: list[str] = []
        self.number = 0
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            self.lines.put(line)
        self.lines.put(None)  # the end

    def send(self, line: dict[str, Any] | str) -> None:
        assert self.process.stdin is not None
        text = line if isinstance(line, str) else json.dumps(line)
        assert "\n" not in text
        self.process.stdin.write(text + "\n")
        self.process.stdin.flush()

    def answer(self, timeout: float = 15) -> Any:
        """The next line: an object, or the text of one that is not JSON."""
        line = self.lines.get(timeout=timeout)
        if line is None:
            return None
        self.seen.append(line)
        assert len(line) <= LINE_LONGEST + 1, "a line over 1 MiB"
        try:
            return json.loads(line)
        except ValueError:
            return line

    def ask(self, do: str, **fields: Any) -> dict[str, Any]:
        """A request and its answer: the events of a work going on come between, they are kept."""
        self.number += 1
        self.send({"id": self.number, "do": do, **fields})
        while True:
            answer = self.answer()
            assert isinstance(answer, dict), answer
            if answer.get("id") == self.number:
                return answer
            assert "event" in answer, answer
            self.events.append(answer)

    def until(self, event: str = "finished", timeout: float = 30) -> list[dict[str, Any]]:
        """The events up to the one that ends the work, it included."""
        events = self.events
        self.events = []
        while not events or events[-1].get("event") != event:
            answer = self.answer(timeout)
            assert isinstance(answer, dict), answer
            events.append(answer)
        return events

    def idle(self, seconds: float = 0.4) -> None:
        """Nothing comes in that time: no work began."""
        try:
            line = self.lines.get(timeout=seconds)
        except queue.Empty:
            return
        raise AssertionError(f"something came: {line}")

    def quit(self) -> int:
        self.number += 1
        self.send({"id": self.number, "do": "quit"})
        assert self.answer() == {"id": self.number, "ok": True, "result": {}}
        return self.end()

    def end(self) -> int:
        assert self.process.stdin is not None
        self.process.stdin.close()
        code = self.process.wait(timeout=15)
        rest = self.answer()
        assert rest is None, rest
        return code

    def close(self) -> None:
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()


@pytest.fixture
def engine() -> Iterator[Engine]:
    the = Engine()
    yield the
    the.close()


def writable(engine: Engine) -> dict[str, Any]:
    return next(drive for drive in engine.ask("drives")["result"]["drives"] if not drive["refused"])


def drive_target(drive: dict[str, Any]) -> dict[str, Any]:
    return {
        "kind": "drive",
        "device": drive["device"],
        "fingerprint": drive["fingerprint"],
        "name": drive["name"],
    }


def start(
    engine: Engine, target: dict[str, Any], image: dict[str, Any] | None = None
) -> dict[str, Any]:
    return engine.ask(
        "start",
        image=image or {"from": "apple"},
        radio=True,
        settings=GOOD,
        target=target,
    )


# ---- what the engine knows ----


def test_look_tells_the_state_of_the_mac(engine: Engine) -> None:
    answer = engine.ask("look")
    assert answer["ok"] is True
    result = answer["result"]
    assert set(result) == {
        "kit",
        "mac",
        "missing",
        "image",
        "image_size",
        "image_name",
        "image_host",
        "radio",
        "room",
        "disk_size",
    }
    assert set(result["kit"]) == {"version", "macos", "build"}
    assert set(result["mac"]) == {"version", "arm64"}
    assert result["mac"]["arm64"] is True
    assert result["missing"] == []
    assert result["image"] is None
    assert result["image_size"] > 0 and result["disk_size"] > 0
    assert set(result["radio"]) == {"have", "size", "count", "hosts"}
    assert result["radio"]["count"] >= 1 and result["radio"]["size"] > 0
    assert set(result["room"]) == {"free", "needed", "folder"}
    assert result["room"]["free"] >= result["room"]["needed"] > 0


def test_choices_gives_the_defaults_and_the_lists(engine: Engine) -> None:
    result = engine.ask("choices")["result"]
    assert set(result) == {"defaults", "keyboards", "timezones", "languages"}
    assert set(result["defaults"]) == {"language", "keyboard", "timezone", "hostname"}
    assert result["defaults"]["keyboard"] in result["keyboards"]
    assert result["defaults"]["timezone"] in result["timezones"]
    assert result["defaults"]["language"] in [language["id"] for language in result["languages"]]
    assert all(set(language) == {"id", "name"} for language in result["languages"])
    # Each language in its own words.
    assert any(not language["name"].isascii() for language in result["languages"])


def test_check_says_the_problems_and_never_the_password(engine: Engine) -> None:
    problems = engine.ask("check", settings={})["result"]["problems"]
    assert {"name", "full_name", "password", "hostname"} <= {
        problem["field"] for problem in problems
    }
    assert all(set(problem) == {"field", "key", "text"} for problem in problems)
    assert engine.ask("check", settings=GOOD)["result"]["problems"] == []
    engine.ask("check", settings={**GOOD, "password": "é"})
    assert SECRET not in "".join(engine.seen)
    assert "é" not in "".join(engine.seen)


def test_drives_show_what_may_be_written_and_why_not(engine: Engine) -> None:
    drives = engine.ask("drives", needed=60_006_349_952)["result"]["drives"]
    assert all(
        set(drive) == {"device", "name", "size", "bus", "volumes", "fingerprint", "refused"}
        for drive in drives
    )
    writable_ = [drive for drive in drives if drive["refused"] is None]
    refused = [drive for drive in drives if drive["refused"]]
    assert writable_ and refused
    assert all(drive["size"] >= 60_006_349_952 for drive in writable_)
    assert {drive["refused"]["key"] for drive in refused} <= set(REFUSED)
    assert all({"key", "text"} <= set(drive["refused"]) for drive in refused)
    assert len({drive["fingerprint"] for drive in drives}) == len(drives)
    # A size that is wanted makes the small ones refused too, with the reason.
    bigger = engine.ask("drives", needed=10**15)["result"]["drives"]
    assert all(drive["refused"] for drive in bigger)
    assert any(drive["refused"]["key"] == "too-small" for drive in bigger)


# ---- the work ----


def test_start_runs_the_stages_and_ends_well(engine: Engine) -> None:
    drive = writable(engine)
    target = drive_target(drive)
    before = engine.ask("look")["result"]["room"]["needed"]
    answer = start(engine, target)
    assert answer["ok"] is True
    stages = answer["result"]["stages"]
    assert [stage["key"] for stage in stages] == list(STAGES)
    assert all(set(stage) == {"key", "weight"} and stage["weight"] > 0 for stage in stages)
    events = engine.until()
    kinds = [event["event"] for event in events]
    assert kinds[0] == "stage" and kinds[-1] == "finished"
    assert [event["key"] for event in events if event["event"] == "stage"] == list(STAGES)
    progress = [event for event in events if event["event"] == "progress"]
    assert progress
    assert {event["key"] for event in progress} == SIZED
    assert all(0 < event["done"] <= event["total"] for event in progress)
    # The password of the Mac is asked once the writing began, before anything of it is read back.
    asked = kinds.index("asks-password")
    stages_seen = [event["key"] for event in events[:asked] if event["event"] == "stage"]
    assert stages_seen[-1] == "write"
    assert kinds.count("asks-password") == 1
    last = events[-1]
    assert last["ok"] is True and "error" not in last
    assert last["target"] == target and last["seconds"] >= 0
    assert any(event["event"] == "log" and event["text"] for event in events)
    assert SECRET not in "".join(engine.seen)
    # The files of the radio are there now, and a file of Apple's system spares the download.
    assert engine.ask("look")["result"]["radio"]["have"] is True
    again = start(
        engine,
        {"kind": "file", "path": "/Users/demo/darwin-pi5-work/darwin-pi5.img"},
        {"from": "file", "path": TARGET_FILE},
    )
    assert again["ok"] is True
    keys = [stage["key"] for stage in again["result"]["stages"]]
    assert keys == [stage for stage in STAGES if stage not in ("radio", "download")]
    assert engine.until()[-1]["ok"] is True
    look = engine.ask("look")["result"]
    assert look["image"] == {"path": TARGET_FILE, "checked": True}
    assert look["room"]["needed"] < before  # the download is no longer wanted


def test_a_stage_can_be_made_to_fail() -> None:
    the = Engine("--fail", "write:read-back")
    try:
        drive = writable(the)
        assert start(the, drive_target(drive))["ok"] is True
        last = the.until()[-1]
        assert last["ok"] is False and last["stage"] == "write"
        assert last["error"]["key"] == "read-back"
        assert {"key", "text", "hint", "code"} <= set(last["error"])
        # A stage whose length is not known fails too.
        again = start(the, drive_target(drive))
        assert again["ok"] is True
        assert the.until()[-1]["stage"] == "write"
    finally:
        the.close()
    other = Engine("--fail", "open")
    try:
        assert (
            start(other, {"kind": "file", "path": "/Users/demo/darwin-pi5-work/a.img"})["ok"]
            is True
        )
        last = other.until()[-1]
        assert last["ok"] is False and last["stage"] == "open"
        assert last["error"]["key"] == "open"
    finally:
        other.close()


def test_stop_ends_the_work_then_is_answered() -> None:
    the = Engine("--speed", "0.5")  # some four seconds of work
    try:
        drive = writable(the)
        assert start(the, drive_target(drive))["ok"] is True
        the.number += 1
        the.send({"id": the.number, "do": "stop"})
        last = the.until()[-1]
        assert last["ok"] is False and last["error"]["key"] == "stopped"
        # The answer comes once the work has ended.
        assert the.answer() == {"id": the.number, "ok": True, "result": {}}
        # Nothing goes on any more: a new start is accepted.
        assert start(the, drive_target(drive))["ok"] is True
        assert the.until()[-1]["ok"] is True
    finally:
        the.close()


def test_the_end_of_the_input_ends_the_engine(engine: Engine) -> None:
    assert engine.end() == 0


def test_quit_is_answered_then_the_engine_ends(engine: Engine) -> None:
    assert engine.quit() == 0


# ---- what is refused ----


def test_what_is_not_understood_is_refused_and_the_engine_goes_on(engine: Engine) -> None:
    for line in ("not json", "[1, 2]", '"a string"', "{}"):
        engine.send(line)
        answer = engine.answer()
        assert answer["ok"] is False and answer["id"] is None, line
        assert {"key", "text", "hint", "code"} <= set(answer["error"])
        assert answer["error"]["key"] == "bad-request"
    engine.send({"id": 7, "do": "fly"})
    answer = engine.answer()
    assert answer["id"] == 7 and answer["error"]["key"] == "bad-request"
    assert "fly" in answer["error"]["text"]
    assert engine.ask("check")["error"]["key"] == "bad-request"  # no settings
    missing = engine.ask("start", settings=GOOD)
    assert missing["error"]["key"] == "bad-request"
    assert "`image`" in missing["error"]["text"] and "`target`" in missing["error"]["text"]
    engine.send("x" * (LINE_LONGEST + 1))
    assert engine.answer()["error"]["key"] == "bad-request"
    assert engine.ask("look")["ok"] is True
    assert engine.quit() == 0


@pytest.mark.parametrize(
    ("change", "key"),
    [
        (
            {"target": {"kind": "drive", "device": "disk99", "fingerprint": "x", "name": "x"}},
            "another-drive",
        ),
        (
            {"target": {"kind": "drive", "device": "disk4", "fingerprint": "another", "name": "a"}},
            "another-drive",
        ),
        ({"refused": True}, "drive-refused"),
        ({"other_name": True}, "another-name"),
        ({"target": {"kind": "elsewhere"}}, "bad-request"),
        ({"settings": {**GOOD, "name": "root"}}, "settings"),
    ],
)
def test_start_is_refused_before_anything_is_done(engine: Engine, change: dict, key: str) -> None:
    drive = writable(engine)
    fields: dict[str, Any] = {
        "image": {"from": "apple"},
        "radio": True,
        "settings": GOOD,
        "target": drive_target(drive),
    }
    if change.get("refused"):
        fields["target"] = drive_target(
            next(d for d in engine.ask("drives")["result"]["drives"] if d["refused"])
        )
    elif change.get("other_name"):
        fields["target"] = {**drive_target(drive), "name": "another name"}
    else:
        fields.update(change)
    engine.number += 1
    engine.send({"id": engine.number, "do": "start", **fields})
    answer = engine.answer()
    assert answer["id"] == engine.number and answer["ok"] is False
    assert answer["error"]["key"] == key
    engine.idle()  # no stage began
    assert start(engine, drive_target(drive))["ok"] is True
    assert engine.until()[-1]["ok"] is True


def test_start_is_refused_when_the_file_is_there(engine: Engine, tmp_path: Path) -> None:
    there = tmp_path / "darwin-pi5.img"
    there.write_bytes(b"")
    answer = start(engine, {"kind": "file", "path": str(there)})
    assert answer["ok"] is False and answer["error"]["key"] == "exists"
    engine.idle()


def test_start_is_refused_without_room_unless_the_file_is_there(tmp_path: Path) -> None:
    the = Engine("--free", "1000")
    try:
        room = the.ask("look")["result"]["room"]
        assert room["free"] < room["needed"]
        target = {"kind": "file", "path": str(tmp_path / "darwin-pi5.img")}
        answer = the.ask(
            "start", image={"from": "apple"}, radio=False, settings=GOOD, target=target
        )
        assert answer["ok"] is False and answer["error"]["key"] == "room"
        the.idle()
        given = the.ask(
            "start",
            image={"from": "file", "path": TARGET_FILE},
            radio=False,
            settings=GOOD,
            target=target,
        )
        assert given["ok"] is True
        assert the.until()[-1]["ok"] is True
    finally:
        the.close()


def test_start_is_refused_while_work_goes_on(engine: Engine) -> None:
    drive = writable(engine)
    target = drive_target(drive)
    assert start(engine, target)["ok"] is True
    again = start(engine, target)
    assert again["ok"] is False and again["error"]["key"] == "busy"
    assert engine.until()[-1]["ok"] is True


# ---- the engine itself ----


def test_the_options_can_come_from_the_environment() -> None:
    the = Engine(
        arguments=["serve"], environment={"FAKE_ENGINE_OPTIONS": "--no-drive --missing python3"}
    )
    try:
        drives = the.ask("drives")["result"]["drives"]
        assert drives and all(drive["refused"] for drive in drives)
        look = the.ask("look")["result"]
        assert look["missing"] == ["python3"]
        assert the.quit() == 0
    finally:
        the.close()


def test_only_serve_is_a_command() -> None:
    run = subprocess.run(
        [sys.executable, str(ENGINE), "fly"],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    assert run.returncode == 2
    assert "serve" in run.stderr


def test_the_engine_is_python_39_and_the_standard_library_only() -> None:
    source = ENGINE.read_text(encoding="utf-8")
    tree = ast.parse(source, feature_version=(3, 9))
    modules = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            modules |= {alias.name.split(".")[0] for alias in node.names}
        elif isinstance(node, ast.ImportFrom):
            modules.add((node.module or "").split(".")[0])
    assert modules <= {
        "__future__",
        "argparse",
        "json",
        "os",
        "re",
        "shlex",
        "sys",
        "threading",
        "pathlib",
        "typing",
    }, modules
    assert source.startswith("#!/usr/bin/env python3\n")
