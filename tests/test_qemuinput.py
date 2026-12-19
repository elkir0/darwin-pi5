"""Tests of tools.qemuinput: a fake QMP server on a unix socket, no QEMU started.

The server speaks the protocol a QMP monitor does: it writes the greeting, answers
``qmp_capabilities`` and records every command after it, so the tests read the events
the tool would have injected into a guest.
"""

from __future__ import annotations

import json
import shutil
import socket
import tempfile
import threading
from collections.abc import Iterator
from pathlib import Path

import pytest

from tools.qemuinput.__main__ import InputError, absolute_value, main

GREETING = {
    "QMP": {
        "version": {"qemu": {"major": 11, "minor": 1, "micro": 0}, "package": ""},
        "capabilities": [],
    }
}


class FakeQmp:
    """A QMP monitor on a unix socket: greeting, handshake, recorded commands.

    ``greeting`` replaces the QMP greeting (for the not-QMP path) and ``error`` makes
    every command after the handshake answer ``{"error": ...}``.
    """

    def __init__(
        self,
        path: Path,
        *,
        greeting: dict | None = None,
        error: dict | None = None,
    ) -> None:
        self.path = path
        self.greeting = GREETING if greeting is None else greeting
        self.error = error
        self.capabilities = False
        self.commands: list[dict] = []
        self._closed = False
        self._server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._server.bind(str(path))
        self._server.listen(1)
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def _serve(self) -> None:
        """Serve one connection after the other: each main() call opens its own."""
        while True:
            try:
                conn, _ = self._server.accept()
            except OSError:
                return
            with conn:
                self._converse(conn)

    def _converse(self, conn: socket.socket) -> None:
        conn.sendall(json.dumps(self.greeting).encode() + b"\n")
        buffer = b""
        enabled = False
        while True:
            while b"\n" not in buffer:
                chunk = conn.recv(65536)
                if not chunk:
                    return
                buffer += chunk
            line, _, buffer = buffer.partition(b"\n")
            message = json.loads(line)
            if message["execute"] == "qmp_capabilities" and not enabled:
                enabled = True
                self.capabilities = True
                reply: dict = {"return": {}}
            else:
                self.commands.append(message)
                reply = {"error": self.error} if self.error else {"return": {}}
            conn.sendall(json.dumps(reply).encode() + b"\n")

    def events(self, index: int = 0) -> list[dict]:
        """The events of the ``index``-th recorded ``input-send-event``."""
        events: list[dict] = self.commands[index]["arguments"]["events"]
        return events

    def keys(self, index: int = 0) -> list[tuple[str, bool]]:
        """The (qcode, down) pairs of the ``index``-th recorded command."""
        return [
            (event["data"]["key"]["data"], event["data"]["down"]) for event in self.events(index)
        ]

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            self._server.close()


@pytest.fixture
def sockdir() -> Iterator[Path]:
    """A directory short enough for an AF_UNIX path: darwin caps one at 104 bytes."""
    path = Path(tempfile.mkdtemp(prefix="qemuinput-"))
    try:
        yield path
    finally:
        shutil.rmtree(path, ignore_errors=True)


@pytest.fixture
def qmp(sockdir: Path) -> Iterator[FakeQmp]:
    server = FakeQmp(sockdir / "t.qmp.sock")
    try:
        yield server
    finally:
        server.close()


def serviced(
    sockdir: Path,
    argv: list[str],
    *,
    greeting: dict | None = None,
    error: dict | None = None,
) -> tuple[int, FakeQmp]:
    """Run ``main(argv)`` against a fresh fake monitor, then close it.

    The socket path takes the place of the ``@SOCK`` the argv carries.
    """
    server = FakeQmp(sockdir / "run.qmp.sock", greeting=greeting, error=error)
    try:
        status = main([part.replace("@SOCK", str(server.path)) for part in argv])
    finally:
        server.close()
    return status, server


# --- the pointer ------------------------------------------------------------


def test_click_scales_the_absolute_pointer_to_the_corners_and_the_centre(qmp: FakeQmp) -> None:
    """Pixel 0 is 0 and pixel WIDTH-1 is 32767, so the centre is just off 16383."""
    assert main(["--sock", str(qmp.path), "click", "0", "0", "--hold-ms", "0"]) == 0
    assert qmp.capabilities
    assert [event["data"]["value"] for event in qmp.events(0)] == [0, 0]

    # The click is three commands: the move, the press, the release.
    assert main(["--sock", str(qmp.path), "move", "1279", "799"]) == 0
    assert [event["data"]["value"] for event in qmp.events(3)] == [32767, 32767]

    assert main(["--sock", str(qmp.path), "move", "640", "400"]) == 0
    # 640*32767/1279 = 16396.31 and 400*32767/799 = 16404.005.
    assert [event["data"]["value"] for event in qmp.events(4)] == [16396, 16404]
    # Every move is an absolute event on both axes, in x then y order.
    assert [event["type"] for event in qmp.events(4)] == ["abs", "abs"]
    assert [event["data"]["axis"] for event in qmp.events(4)] == ["x", "y"]


def test_click_presses_then_releases_the_button(qmp: FakeQmp) -> None:
    assert main(["--sock", str(qmp.path), "click", "640", "400", "--hold-ms", "0"]) == 0
    move, down, up = qmp.commands
    assert all(command["execute"] == "input-send-event" for command in qmp.commands)
    assert move["arguments"]["events"][0]["type"] == "abs"
    assert down["arguments"]["events"] == [
        {"type": "btn", "data": {"button": "left", "down": True}}
    ]
    assert up["arguments"]["events"] == [{"type": "btn", "data": {"button": "left", "down": False}}]

    assert (
        main(["--sock", str(qmp.path), "click", "1", "1", "--hold-ms", "0", "--button", "right"])
        == 0
    )
    assert len(qmp.commands) == 6
    assert qmp.events(4) == [{"type": "btn", "data": {"button": "right", "down": True}}]


def test_absolute_value_clamps_and_refuses_a_degenerate_frame() -> None:
    assert absolute_value(-5, 1280) == 0
    assert absolute_value(5000, 1280) == 32767
    assert absolute_value(0, 800) == 0
    with pytest.raises(InputError):
        absolute_value(0, 1)


# --- the keys ---------------------------------------------------------------


def test_key_combo_holds_the_modifier_then_releases_in_reverse(qmp: FakeQmp) -> None:
    # cmd and space are the human-monitor aliases of meta_l and spc.
    assert main(["--sock", str(qmp.path), "key", "cmd-space"]) == 0
    assert qmp.keys(0) == [("meta_l", True), ("spc", True), ("spc", False), ("meta_l", False)]


def test_key_single_key_and_several_combinations(qmp: FakeQmp) -> None:
    assert main(["--sock", str(qmp.path), "key", "ret", "esc"]) == 0
    assert len(qmp.commands) == 2
    assert qmp.keys(0) == [("ret", True), ("ret", False)]
    assert qmp.keys(1) == [("esc", True), ("esc", False)]


def test_key_refuses_an_unknown_name(sockdir: Path, capsys: pytest.CaptureFixture[str]) -> None:
    status, _ = serviced(sockdir, ["--sock", "@SOCK", "key", "meta_l-bogus"])
    assert status == 1
    assert "unknown key 'bogus'" in capsys.readouterr().err


# --- the text ---------------------------------------------------------------


def test_type_an_uppercase_letter_is_shift_plus_the_letter(qmp: FakeQmp) -> None:
    assert main(["--sock", str(qmp.path), "type", "Hello", "--delay-ms", "0"]) == 0
    assert qmp.keys(0) == [("shift", True), ("h", True), ("h", False), ("shift", False)]
    assert qmp.keys(1) == [("e", True), ("e", False)]
    assert len(qmp.commands) == 5
    assert [qmp.keys(i)[0][0] for i in range(5)] == ["shift", "e", "l", "l", "o"]


def test_type_digits_and_punctuation(qmp: FakeQmp) -> None:
    assert main(["--sock", str(qmp.path), "type", "a1 ./_-", "--delay-ms", "0"]) == 0
    typed = [qmp.keys(i) for i in range(len(qmp.commands))]
    assert typed[0] == [("a", True), ("a", False)]
    assert typed[1] == [("1", True), ("1", False)]
    assert typed[2] == [("spc", True), ("spc", False)]
    assert typed[3] == [("dot", True), ("dot", False)]
    assert typed[4] == [("slash", True), ("slash", False)]
    assert typed[5] == [("shift", True), ("minus", True), ("minus", False), ("shift", False)]
    assert typed[6] == [("minus", True), ("minus", False)]


def test_type_refuses_a_character_it_cannot_send(
    sockdir: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    status, _ = serviced(sockdir, ["--sock", "@SOCK", "type", "héllo"])
    assert status == 1
    assert "cannot type 'é'" in capsys.readouterr().err


# --- the handshake and its failures ----------------------------------------


def test_the_handshake_precedes_every_command(qmp: FakeQmp) -> None:
    assert main(["--sock", str(qmp.path), "move", "10", "20"]) == 0
    assert qmp.capabilities
    assert [command["execute"] for command in qmp.commands] == ["input-send-event"]


def test_an_error_reply_fails_with_the_class_and_the_description(
    sockdir: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    status, server = serviced(
        sockdir,
        ["--sock", "@SOCK", "click", "1", "1", "--hold-ms", "0"],
        error={"class": "GenericError", "desc": "no such device"},
    )
    assert status == 1
    err = capsys.readouterr().err
    assert "QEMU refused input-send-event" in err
    assert "GenericError: no such device" in err
    # The handshake had happened, and the failed command is the one already recorded.
    assert server.capabilities
    assert len(server.commands) == 1


def test_a_greeting_that_is_not_qmp_fails(
    sockdir: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    status, _ = serviced(sockdir, ["--sock", "@SOCK", "move", "1", "1"], greeting={"hello": 1})
    assert status == 1
    assert "not a QMP greeting" in capsys.readouterr().err


def test_a_missing_socket_fails_with_the_path(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    missing = tmp_path / "absent.qmp.sock"
    assert main(["--sock", str(missing), "move", "1", "1"]) == 1
    assert f"no QMP socket at {missing}" in capsys.readouterr().err


def test_sock_is_required_unless_dry_run() -> None:
    with pytest.raises(SystemExit) as exc:
        main(["move", "1", "1"])
    assert exc.value.code == 2


# --- the dry run ------------------------------------------------------------


def test_dry_run_prints_the_json_and_opens_no_socket(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sock = tmp_path / "absent.qmp.sock"
    assert main(["--sock", str(sock), "--dry-run", "click", "640", "400"]) == 0
    assert not sock.exists()
    lines = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    assert [line["execute"] for line in lines] == ["input-send-event"] * 3
    assert [event["data"]["value"] for event in lines[0]["arguments"]["events"]] == [16396, 16404]
    assert lines[1]["arguments"]["events"][0]["data"] == {"button": "left", "down": True}


def test_dry_run_types_one_command_per_character(
    capsys: pytest.CaptureFixture[str],
) -> None:
    assert main(["--dry-run", "type", "ab"]) == 0
    lines = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    assert len(lines) == 2
    assert lines[0]["arguments"]["events"] == [
        {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": "a"}}},
        {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": "a"}}},
    ]


def test_fb_comes_after_the_command(capsys: pytest.CaptureFixture[str]) -> None:
    """--fb is an option of click and move, written where the documented lines write it."""
    assert main(["--dry-run", "click", "799", "599", "--fb", "800x600"]) == 0
    lines = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    assert [event["data"]["value"] for event in lines[0]["arguments"]["events"]] == [32767, 32767]
