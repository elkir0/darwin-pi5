"""hil-uart offline: what it asks the PiKVM to type, what the script there types,
and what this side records.

The SSH transport, the serial port and the clock are fakes: nothing here reaches
the bench, and no test waits for a real delay.
"""

from __future__ import annotations

import argparse
import ast
import builtins
import contextlib
import io
import json
import shlex
import signal
import subprocess
import sys
import types
from collections.abc import Iterator
from pathlib import Path
from typing import IO, Any

import pytest

from hil_tools.hilkit import run, uart
from hil_tools.hilkit.config import HilError

# `--send 'echo hello\r'` as typed: the escape is two characters. HELLO_HEX is
# what stands for it in argv: the bytes once translated, as hex.
HELLO = "echo hello\\r"
HELLO_HEX = "6563686f2068656c6c6f0d"


def hil(tool: str, argv: list[str]) -> argparse.Namespace:
    """Parse ``hil <tool> <argv>`` the way hil's main() does."""
    parser = argparse.ArgumentParser(prog="hil")
    sub = parser.add_subparsers(dest="tool", required=True)
    uart.add_parser(sub)
    run.add_parser(sub)
    return parser.parse_args([tool, *argv])


def sent_lines(lines: list[str]) -> list[str]:
    return [line for line in lines if line.startswith("SENT")]


def schedule(*pairs: tuple[str, str]) -> list[str]:
    """The argv of a schedule out of (delay, letter typed) pairs."""
    return [part for delay, letter in pairs for part in ("--send", delay, letter.encode().hex())]


# What --send types.


def test_translate_turns_the_three_escapes_into_their_characters() -> None:
    assert uart.translate(HELLO) == "echo hello\r"
    assert uart.translate(r"ls\n") == "ls\n"
    assert uart.translate(r"cd a\\b") == r"cd a\b"


def test_translate_leaves_any_other_backslash_as_typed() -> None:
    """\\t is not an escape here: the DUT gets the backslash and the t."""
    assert uart.translate(r"echo \t \q") == r"echo \t \q"
    assert uart.translate("ends with a backslash\\") == "ends with a backslash\\"


def test_the_parser_refuses_an_empty_text(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exit:
        hil("uart", ["--send", "", "--at", "45"])

    assert exit.value.code == 2
    assert "nothing to type" in capsys.readouterr().err


def test_the_parser_refuses_a_negative_delay(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exit:
        hil("uart", ["--send", HELLO, "--at", "-1"])

    assert exit.value.code == 2
    assert "not negative" in capsys.readouterr().err


def test_a_send_without_its_at_is_a_parser_error(capsys: pytest.CaptureFixture[str]) -> None:
    lone = (
        ["--send", HELLO],
        ["--at", "45"],
        ["--send", HELLO, "--send", HELLO, "--at", "45"],
    )
    for argv in lone:
        args = hil("uart", argv)
        with pytest.raises(SystemExit) as exit:
            args.func(args)
        assert exit.value.code == 2

    assert "--send and --at come as a pair" in capsys.readouterr().err


def test_several_pairs_keep_their_order() -> None:
    args = hil("uart", ["--send", "a\r", "--at", "45", "--send", "b\r", "--at", "30"])

    assert list(zip(args.send, args.at, strict=True)) == [("a\r", 45.0), ("b\r", 30.0)]


# What Tap.start() launches. The SSH session is a fake that keeps the command.


class Stdin(io.BytesIO):
    """stdin of the session: Tap.start() writes the source there and closes it; the
    test still reads it afterwards."""

    def close(self) -> None:
        pass


class Session:
    """The ``ssh ... python3 -u -`` that Tap.start() launches: stdin takes the source,
    stdout says what the test told it to, as text or as bytes as it was opened."""

    def __init__(self, argv: list[str], reply: bytes, text: bool = False) -> None:
        self.argv = argv
        self.stdin = Stdin()
        self.stdout: IO[Any] = io.StringIO(reply.decode()) if text else io.BytesIO(reply)
        self.terminated = False

    def poll(self) -> int | None:
        return 0 if self.terminated else None

    def terminate(self) -> None:
        self.terminated = True

    def wait(self, timeout: float | None = None) -> int:
        return 0

    def kill(self) -> None:
        self.terminated = True


class Link:
    """Stands between this Mac and the PiKVM: pikvm_args() and Popen() are replaced."""

    def __init__(self) -> None:
        self.reply = b""
        self.session: Session | None = None

    def popen(self, argv: list[str], **kwargs: Any) -> Session:
        self.session = Session(argv, self.reply, text=kwargs.get("text", False))
        return self.session


@pytest.fixture
def link(monkeypatch: pytest.MonkeyPatch) -> Link:
    link = Link()
    monkeypatch.setattr(uart.ssh, "pikvm_args", lambda cfg: ["ssh", "pikvm"])
    monkeypatch.setattr(subprocess, "Popen", link.popen)
    return link


def test_start_passes_the_schedule_in_argv_and_the_source_on_stdin(link: Link) -> None:
    tap = uart.Tap({}, 60.0, [(45.0, HELLO), (60.0, r"ls\n")])
    tap.start()
    tap.stop()

    assert link.session is not None
    assert link.session.argv == [
        "ssh",
        "pikvm",
        f"python3 -u - /dev/ttyUSB0 65 --send 45.0 {HELLO_HEX} --send 60.0 6c730a",
    ]
    assert link.session.stdin.getvalue() == uart.REMOTE_CAPTURE.encode()


def test_start_without_a_schedule_keeps_the_command_line(link: Link) -> None:
    tap = uart.Tap({"PIKVM_SERIAL_DEV": "/dev/ttyUSB1"}, 60.0)
    tap.start()
    tap.stop()

    assert link.session is not None
    assert link.session.argv == ["ssh", "pikvm", "python3 -u - /dev/ttyUSB1 65"]
    assert link.session.stdin.getvalue() == uart.REMOTE_CAPTURE.encode()


def test_start_orders_the_schedule_by_time(link: Link) -> None:
    tap = uart.Tap({}, 1.0, [(60.0, r"ls\n"), (45.0, HELLO)])
    tap.start()
    tap.stop()

    assert link.session is not None
    assert link.session.argv[-1].endswith(f"--send 45.0 {HELLO_HEX} --send 60.0 6c730a")


def test_hil_run_passes_the_pair_to_hil_uart(link: Link) -> None:
    link.reply = b"@ready /tmp/uart_x.log\n"

    proc, log = run.start_capture(hil("run", ["--send", HELLO, "--at", "45"]))

    assert log == Path("/tmp/uart_x.log")
    assert link.session is not None
    assert proc is link.session
    assert link.session.argv == [
        sys.executable,
        "-m",
        "hilkit",
        "uart",
        "--timeout",
        "90.0",
        "--send",
        HELLO,
        "--at",
        "45.0",
    ]


def test_hil_run_drops_nothing_of_a_lone_send(link: Link) -> None:
    """hil-uart owns the pairing rule: hil run forwards the flags as given."""
    link.reply = b"hil uart: error: --send and --at come as a pair\n"

    with pytest.raises(HilError, match="come as a pair"):
        run.start_capture(hil("run", ["--send", HELLO]))

    assert link.session is not None
    assert link.session.argv[-2:] == ["--send", HELLO]


# What the script does on the PiKVM. Its imports are resolved through a private
# __import__ to fakes; only sys.argv is patched, and only for the run.


class SerialException(Exception):
    """pyserial's, for the except clause of the script."""


class Clock:
    """time.monotonic() on the PiKVM: only a read of the port moves it, by the read
    timeout of the script, 0.2 s. t0 is the origin."""

    def __init__(self) -> None:
        self.origin = 1000.0
        self.reads = 0
        self.step = 0.0

    def monotonic(self) -> float:
        return self.origin + self.reads * self.step


class Port:
    """pyserial's Serial as the script sees it: what it writes is kept; what it reads
    is what the test put on the wire."""

    def __init__(self, clock: Clock, on_the_wire: bytes, opened_with: dict[str, Any]) -> None:
        self.clock = clock
        self.on_the_wire = on_the_wire
        self.opened_with = opened_with
        self.writes: list[tuple[float, bytes]] = []  # (seconds since t0, bytes)
        self.closed = False

    def reset_input_buffer(self) -> None:
        pass

    def read(self, size: int) -> bytes:
        self.clock.reads += 1
        data, self.on_the_wire = self.on_the_wire[:size], self.on_the_wire[size:]
        return data

    def write(self, data: bytes) -> int:
        rel = round(self.clock.monotonic() - self.clock.origin, 3)
        self.writes.append((rel, bytes(data)))
        return len(data)

    def close(self) -> None:
        self.closed = True


class PiKVM:
    """Where REMOTE_CAPTURE runs in the tests: nobody else holds the port, the clock
    only moves on a read, and nothing comes from the DUT unless put on the wire."""

    def __init__(self, monkeypatch: pytest.MonkeyPatch, on_the_wire: bytes = b"") -> None:
        self.monkeypatch = monkeypatch
        self.clock = Clock()
        self.on_the_wire = on_the_wire
        self.port: Port | None = None
        self.lines: list[str] = []  # what the script printed
        self.exit: object = None  # what sys.exit() was given; None if it ran to its end

    def run(self, *argv: str, source: str = "") -> PiKVM:
        """``python3 -u - <argv>``, with REMOTE_CAPTURE on stdin unless given another."""

        def serial(dev: str, baudrate: int, timeout: float, exclusive: bool) -> Port:
            self.clock.step = timeout
            self.port = Port(
                self.clock,
                self.on_the_wire,
                {"dev": dev, "baudrate": baudrate, "timeout": timeout, "exclusive": exclusive},
            )
            return self.port

        fakes = {
            "os": types.SimpleNamespace(listdir=lambda path: []),  # a /proc with no other pid
            "time": self.clock,
            "serial": types.SimpleNamespace(Serial=serial, SerialException=SerialException),
        }

        def importer(name: str, *args: Any) -> object:
            return fakes[name] if name in fakes else __import__(name, *args)

        # `import` looks __import__ up in the builtins of a frame before its globals.
        namespace = {"__builtins__": {**vars(builtins), "__import__": importer}}
        out = io.StringIO()
        with self.monkeypatch.context() as patch, contextlib.redirect_stdout(out):
            patch.setattr(sys, "argv", ["-", *argv])
            try:
                exec(compile(source or uart.REMOTE_CAPTURE, "<stdin>", "exec"), namespace)
            except SystemExit as exit:
                self.exit = exit.code
        self.lines = out.getvalue().splitlines()
        return self


@pytest.fixture
def kvm(monkeypatch: pytest.MonkeyPatch) -> PiKVM:
    return PiKVM(monkeypatch)


def test_the_remote_script_stays_python_38() -> None:
    """The PiKVM runs 3.14 today; the script asks for nothing newer than 3.8."""
    ast.parse(uart.REMOTE_CAPTURE, feature_version=(3, 8))


def test_the_script_opens_the_port_exclusively_and_closes_it_at_its_timeout(
    kvm: PiKVM,
) -> None:
    kvm.run("/dev/ttyUSB0", "1")

    assert kvm.port is not None
    assert kvm.port.opened_with == {
        "dev": "/dev/ttyUSB0",
        "baudrate": 115200,
        "timeout": 0.2,
        "exclusive": True,
    }
    assert kvm.clock.reads == 5  # 1 s, read after read of 0.2 s
    assert kvm.port.closed
    assert kvm.exit is None


def test_the_script_types_nothing_without_a_schedule(kvm: PiKVM) -> None:
    kvm.run("/dev/ttyUSB0", "1")

    assert kvm.port is not None and kvm.port.writes == []
    assert kvm.lines[0] == "READY"
    assert sent_lines(kvm.lines) == []


def test_the_script_types_the_text_once_at_its_time_not_before(kvm: PiKVM) -> None:
    kvm.run("/dev/ttyUSB0", "1", "--send", "0.45", HELLO_HEX)

    assert kvm.port is not None
    assert kvm.port.writes == [(0.6, b"echo hello\r")]  # the first wake-up at or after +0.45
    assert kvm.lines[0] == "READY"
    assert sent_lines(kvm.lines) == ["SENT\t0.600\t11"]
    assert kvm.port.closed


def test_the_script_types_several_sends_in_order_of_their_times(kvm: PiKVM) -> None:
    kvm.run(
        "/dev/ttyUSB0", "1.2", *schedule(("0.9", "A"), ("0.25", "B"), ("0.5", "C"), ("0.25", "D"))
    )

    assert kvm.port is not None
    assert kvm.port.writes == [(0.4, b"B"), (0.4, b"D"), (0.6, b"C"), (1.0, b"A")]
    assert sent_lines(kvm.lines) == [
        "SENT\t0.400\t1",
        "SENT\t0.400\t1",
        "SENT\t0.600\t1",
        "SENT\t1.000\t1",
    ]


def test_the_script_types_a_send_due_as_the_capture_ends(kvm: PiKVM) -> None:
    """Due inside the last read before the timeout: typed at that wake-up, then closed."""
    kvm.run("/dev/ttyUSB0", "1", "--send", "0.95", HELLO_HEX)

    assert kvm.port is not None
    assert kvm.port.writes == [(1.0, b"echo hello\r")]
    assert kvm.port.closed


def test_the_script_keeps_reading_the_uart_while_it_types(monkeypatch: pytest.MonkeyPatch) -> None:
    kvm = PiKVM(monkeypatch, on_the_wire=b"Booting Linux\r\n")
    kvm.run("/dev/ttyUSB0", "0.4", "--send", "0", HELLO_HEX)

    assert kvm.lines == ["READY", "SENT\t0.000\t11", "0.200\tBooting Linux"]


def test_the_script_refuses_a_malformed_schedule_before_touching_the_port(kvm: PiKVM) -> None:
    kvm.run("/dev/ttyUSB0", "1", "--send", "0.5")

    assert kvm.exit == "usage: python3 - <dev> <timeout> [--send SEC HEX]..."
    assert kvm.port is None


def test_what_start_ships_is_what_the_pikvm_runs(link: Link, kvm: PiKVM) -> None:
    """The two halves as one: the command line and the source Tap.start() really
    produced are what runs here, the way the shell of the PiKVM splits them."""
    tap = uart.Tap({}, 0.6, [(45.0, HELLO), (0.25, "A")])
    tap.start()
    tap.stop()
    assert link.session is not None
    remote = shlex.split(link.session.argv[-1])
    assert remote[:3] == ["python3", "-u", "-"]

    kvm.run(*remote[3:], source=link.session.stdin.getvalue().decode())

    assert kvm.port is not None
    assert kvm.port.writes == [(0.4, b"A")]  # +45 is beyond the 6 s this capture lasts
    assert kvm.exit is None


# What this side records, end to end through cmd_uart.


@pytest.fixture
def logs(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> Iterator[Path]:
    """hil-uart on this Mac without the bench: logs in tmp_path, no journal entry,
    and the signal handlers put back afterwards."""
    monkeypatch.setattr(uart, "load_config", lambda: {"PIKVM_SERIAL_DEV": "/dev/ttyUSB0"})
    monkeypatch.setattr(uart, "LOG_DIR", tmp_path)
    monkeypatch.setattr(uart, "LIVE_POINTER", tmp_path / "uart_live")
    monkeypatch.setattr(uart, "log_event", lambda event, **fields: 0.0)
    monkeypatch.setattr(uart, "power_on_before", lambda t, since: None)
    handlers = {sig: signal.getsignal(sig) for sig in (signal.SIGTERM, signal.SIGINT)}
    yield tmp_path
    for sig, handler in handlers.items():
        signal.signal(sig, handler)


def capture(link: Link, logs: Path, argv: list[str]) -> tuple[str, dict[str, Any]]:
    """Run hil-uart on the scripted session; return its log and its JSON summary."""
    args = hil("uart", argv)
    assert args.func(args) == 0
    log = next(logs.glob("uart_*.log"))
    return (
        log.read_text(encoding="utf-8"),
        json.loads(log.with_suffix(".json").read_text(encoding="utf-8")),
    )


def test_a_sent_line_is_recorded_apart_from_the_uart_lines(
    link: Link, logs: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    link.reply = b"READY\nSENT\t45.000\t11\nPING 47.000\n1.500\tBooting Linux\n"
    # The stop list would match the SENT and the PING line if they were UART lines.
    text, data = capture(link, logs, ["--send", HELLO, "--at", "45", "--stop-on", "SENT|PING"])

    assert data["lines"] == 1  # one UART line: SENT and PING are not some
    assert data["stop"] is None
    assert data["markers"]["linux"]["text"] == "Booting Linux"
    assert data["sent"] == [{"rel": 45.0, "bytes": 11, "text": HELLO}]
    assert "] >> sent +   45.000  11 bytes  echo hello\\r\n" in text
    assert "] +   45.000  " not in text
    assert capsys.readouterr().out.count(">> sent") == 1


def test_each_sent_line_gets_the_text_of_its_rank(link: Link, logs: Path) -> None:
    link.reply = b"READY\nSENT\t30.010\t5\nSENT\t45.012\t11\n"

    _, data = capture(link, logs, ["--send", "root\r", "--at", "30", "--send", HELLO, "--at", "45"])

    assert data["sent"] == [
        {"rel": 30.01, "bytes": 5, "text": "root\r"},
        {"rel": 45.012, "bytes": 11, "text": HELLO},
    ]


def test_a_control_character_in_a_text_stays_on_one_log_line(link: Link, logs: Path) -> None:
    """hil-power tails the capture line by line: a typed tab must not split one."""
    link.reply = b"READY\nSENT\t1.000\t3\n"

    text, data = capture(link, logs, ["--send", "a\tb", "--at", "1"])

    assert data["sent"] == [{"rel": 1.0, "bytes": 3, "text": "a\tb"}]
    assert "] >> sent +    1.000  3 bytes  a\\tb\n" in text


def test_what_a_keyboard_types_is_kept_nowhere(
    link: Link, logs: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """The kernels before 27/12/2026 say the bytes of some reports: maybe a password."""
    link.reply = (
        b"READY\n1.500\tdtv xhci: hid0: report 10, 8 bytes: 02 00 1a 00 00 00 00 00\n"
        b"1.600\tdtv xhci: hid0: report 100, 8 bytes\n"
    )

    text, data = capture(link, logs, ["--stop-on", "report 100"])

    out = capsys.readouterr().out
    for kept in (text, json.dumps(data), out):
        assert "1a" not in kept.replace(str(logs), "")
    assert "hid0: report 10, 8 bytes: (not kept)\n" in text
    assert "hid0: report 100, 8 bytes\n" in text


def test_a_capture_without_a_schedule_reads_as_before(
    link: Link, logs: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    link.reply = b"READY\n1.500\tDarwinTV loader\n"

    text, data = capture(link, logs, [])

    assert data["lines"] == 1
    assert data["sent"] == []
    assert "] +    1.500  DarwinTV loader\n" in text
    assert "sent:" not in text and ">> sent" not in text
    out = capsys.readouterr().out
    assert out.count("@ready") == 1 and ">> sent" not in out


def test_cmd_uart_hands_its_schedule_to_the_capture(link: Link, logs: Path) -> None:
    link.reply = b"READY\nSENT\t30.010\t5\nSENT\t45.012\t11\n"

    capture(link, logs, ["--send", HELLO, "--at", "45", "--send", "root\r", "--at", "30"])

    # What the PiKVM is asked to run: its timeout is 5 s more, the texts by their times.
    assert link.session is not None
    assert link.session.argv[-1].endswith(f"65 --send 30.0 726f6f740d --send 45.0 {HELLO_HEX}")


def test_a_send_the_capture_ends_before_is_reported_as_not_typed(link: Link, logs: Path) -> None:
    """The default stop list ends the capture at the login prompt, long before +45."""
    link.reply = b"READY\n30.100\traspberrypi login: \n"

    text, data = capture(link, logs, ["--send", HELLO, "--at", "45"])

    assert data["sent"] == []
    assert data["stop"] == ["login:", 30.1]
    assert (
        "  sent: +   45.000  not typed: the capture ended first  echo hello\\r\n"
        "stopped: /login:/ at +30.100s\n"
    ) in text


def test_the_summary_lists_every_scheduled_send(tmp_path: Path) -> None:
    sent = [{"rel": 45.012, "bytes": 11, "text": HELLO}]
    schedule = [(45.0, HELLO), (60.0, "ls\r")]

    text = uart.summarize(
        tmp_path / "uart_x.log", 0.0, 1, {}, ("login:", 30.1), False, sent, schedule
    )

    assert (
        "  sent: +   45.012  11 bytes  echo hello\\r\n"
        "  sent: +   60.000  not typed: the capture ended first  ls\\r\n"
        "stopped: /login:/ at +30.100s\n"
    ) in text


# What a wait reads: the DUT's lines, never the texts the bench typed.


def test_is_uart_line_tells_what_the_dut_said_from_what_the_bench_typed() -> None:
    said = "[09:41:04.070] +   32.712  dtv-init: tick 1"
    typed = "[09:41:14.804] >> sent +   65.000  6 bytes  dtv# \\r"
    assert uart.is_uart_line(said)
    assert not uart.is_uart_line(typed)
    # A line of the DUT that happens to carry the mark after its text is still its line.
    assert uart.is_uart_line("[09:41:14.804] +   65.000  echo ] >> sent +   1.000  6 bytes")


def test_hil_run_expects_what_the_dut_said_not_what_the_bench_typed(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    log = tmp_path / "uart_x.log"
    log.with_suffix(".json").write_text(json.dumps({"markers": {}}), encoding="utf-8")
    args = argparse.Namespace(note="", expect="dtv#")

    log.write_text("[09:41:14.804] >> sent +   65.000  6 bytes  dtv# \\r\n", encoding="utf-8")
    assert run.report(log, 0.0, False, args) is False
    capsys.readouterr()

    log.write_text("[09:41:14.804] +   65.000  dtv# \n", encoding="utf-8")
    assert run.report(log, 0.0, False, args) is True
