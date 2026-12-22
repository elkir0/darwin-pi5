"""tools/guest-update/gloop: the loop that runs the bench's scripts in the guest.

It runs here in a box: its folder is a temporary one, and its PATH holds nothing but stand-ins, so
that it cannot reach the Mac's ``shutdown``, ``launchctl`` or ``date``.  ``curl`` is the real one,
sent to a TFTP server on 127.0.0.1; ``gtftp.pl`` is the real one too, but for the BPF device, which
is a UDP socket that carries its frames to a stand-in for the wire.
"""

from __future__ import annotations

import io
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tarfile
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
GLOOP = ROOT / "tools" / "guest-update" / "gloop"
HOST, GUEST = bytes([192, 168, 77, 1]), bytes([192, 168, 77, 21])
HOST_MAC, GUEST_MAC = bytes.fromhex("020000000001"), bytes.fromhex("020000000021")
FLOOR = 1797800000

pytestmark = pytest.mark.skipif(
    sys.platform != "darwin" or shutil.which("curl") is None, reason="needs macOS's userland"
)


def tftp_answer(files: dict[str, bytes], state: dict, packet: bytes) -> bytes | None:
    """One step of a server: the packet that answers `packet`, or None."""
    op = struct.unpack("!H", packet[:2])[0]
    if op == 1:
        name = packet[2:].split(b"\0")[0].decode()
        state["asked"].append(name)
        if name not in files:
            return struct.pack("!HH", 5, 1) + b"File not found\0"
        # What is served is the file as it was when the transfer began, like a real server's.
        state["body"], block = files[name], 1
        state["after"](name)
    elif op == 4:
        block = struct.unpack("!H", packet[2:4])[0] + 1
        if (block - 1) * 512 > len(state["body"]):
            return None
    else:
        return None
    return struct.pack("!HH", 3, block) + state["body"][(block - 1) * 512 : block * 512]


def checksum(data: bytes) -> int:
    data += b"\0" * (len(data) % 2)
    total = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return total


def bpf_record(frame: bytes) -> bytes:
    record = struct.pack("=IIIIH", 0, 0, len(frame), len(frame), 18) + frame
    return record + b"\0" * (-len(record) % 4)


def wire_answer(files: dict[str, bytes], state: dict, frame: bytes) -> bytes | None:
    """The bench at the other end of the cable: ARP, then TFTP over UDP over IPv4."""
    assert frame[6:12] == GUEST_MAC
    if frame[12:14] == b"\x08\x06":
        assert frame[:6] == b"\xff" * 6
        assert frame[14:] == (
            bytes.fromhex("0001080006040001") + GUEST_MAC + GUEST + b"\0" * 6 + HOST
        )
        return (
            GUEST_MAC + HOST_MAC + bytes.fromhex("08060001080006040002")
            + HOST_MAC + HOST + GUEST_MAC + GUEST + b"\0" * 18
        )  # fmt: skip
    ip = frame[14:]
    assert frame[:6] == HOST_MAC and frame[12:14] == b"\x08\0"
    assert checksum(ip[:20]) == 0xFFFF and struct.unpack("!H", ip[2:4])[0] == len(ip)
    assert ip[12:20] == GUEST + HOST
    assert checksum(ip[12:20] + struct.pack("!HH", 17, len(ip) - 20) + ip[20:]) == 0xFFFF
    sport, dport = struct.unpack("!HH", ip[20:24])
    assert dport == (69 if ip[28:30] == b"\0\1" else 3069)
    data = tftp_answer(files, state, ip[28:])
    if data is None:
        return None
    udp = struct.pack("!HHHH", 3069, sport, 8 + len(data), 0) + data
    head = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(udp), 7, 0, 64, 17, 0) + HOST + GUEST
    answer = GUEST_MAC + HOST_MAC + b"\x08\0" + head + udp
    return answer + b"\0" * max(0, 60 - len(answer))


class Bench:
    """The files the bench publishes, served to curl (`port`) and on the wire (`wire`)."""

    def __init__(self) -> None:
        self.files: dict[str, bytes] = {}
        self.asked: list[str] = []
        self.after: Callable[[str], None] = lambda name: None
        self.errors: list[BaseException] = []
        self.sockets = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
        for sock, serve in zip(self.sockets, (self.tftp, self.cable), strict=True):
            sock.bind(("127.0.0.1", 0))
            sock.settimeout(0.1)
            threading.Thread(target=self.run, args=(sock, serve), daemon=True).start()
        self.port, self.wire = (sock.getsockname()[1] for sock in self.sockets)
        self.states: dict = {}

    def run(self, sock: socket.socket, serve: Callable[[bytes, dict], bytes | None]) -> None:
        while sock.fileno() >= 0:
            try:
                packet, peer = sock.recvfrom(65536)
            except TimeoutError:
                continue
            except OSError:
                return
            state = self.states.setdefault(peer, {"asked": self.asked, "after": self.after})
            state["after"] = self.after
            try:
                answer = serve(packet, state)
            except BaseException as error:
                self.errors.append(error)
                raise
            if answer is not None:
                sock.sendto(answer, peer)

    def tftp(self, packet: bytes, state: dict) -> bytes | None:
        return tftp_answer(self.files, state, packet)

    def cable(self, frame: bytes, state: dict) -> bytes | None:
        answer = wire_answer(self.files, state, frame)
        # Another machine's frame comes in the same read, before it.
        return answer and bpf_record(b"\xff" * 12 + b"\x08\x06" + b"\0" * 29) + bpf_record(answer)

    def publish(self, number: int, script: str, clock: bytes | None = None) -> None:
        self.files["gcmd.tgz"] = archive(number, script)
        self.files.pop("gcmd.t", None)
        if clock is not None:
            self.files["gcmd.t"] = clock
        self.files["gcmd.n"] = str(number).encode()


def archive(number: int, script: str) -> bytes:
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:gz") as tar:
        for name, text in (("n", str(number)), ("limit", "20\n"), ("run.sh", script)):
            info = tarfile.TarInfo(f"./{name}")
            info.size = len(text)
            tar.addfile(info, io.BytesIO(text.encode()))
    return out.getvalue()


@pytest.fixture
def bench() -> Iterator[Bench]:
    bench = Bench()
    yield bench
    for sock in bench.sockets:
        sock.close()
    assert bench.errors == []


class Box:
    def __init__(self, path: Path, bench: Bench) -> None:
        self.path, self.bench, self.w = path, bench, path / "w"
        self.log = path / "console"
        self.loop: subprocess.Popen[bytes] | None = None
        (path / "bin").mkdir()
        self.w.mkdir()
        for name in ("sh", "cat", "rm", "mkdir"):
            self.tool(name, f'exec /bin/{name} "$@"')
        for name in ("tar", "head", "tr", "sed", "awk", "grep"):
            self.tool(name, f'exec /usr/bin/{name} "$@"')
        for name in ("shutdown", "launchctl"):
            self.tool(name, f'echo "$@" >> "{path}/{name}"')
        self.tool("sleep", "exec /bin/sleep 0.05")
        self.tool("stat", "echo someone")
        self.tool("sysctl", f'cat "{path}/boot"')
        self.tool("route", 'echo "  interface: en7"')
        self.link("active")
        self.tool("curl", self.curl())
        self.tool(
            "perl",
            f'case "$*" in *CLOCK_MONOTONIC*) [ ! -e "{path}/mono" ] || exec cat "{path}/mono" ;;'
            ' esac\nexec /usr/bin/perl "$@"',
        )
        # date: the real clock plus an offset; setting it changes the offset, whatever the options.
        self.tool(
            "date",
            f'case "$*" in\n"-u +%s") echo $(($(/bin/date +%s) + $(cat "{path}/offset"))) ;;\n'
            '"-u -r "*) exec /bin/date "$@" ;;\n'
            f'*) echo "$@" >> "{path}/set"\n'
            "s=$(/bin/date -j -u -f %m%d%H%M%Y.%S $2 +%s)\n"
            f'echo $((s - $(/bin/date +%s))) > "{path}/offset" ;;\nesac',
        )
        (path / "offset").write_text("0")
        (path / "boot").write_text("BOOT-1")
        shutil.copy(GLOOP / "limit.pl", self.w)
        (self.w / "gtftp.pl").write_text(
            f"require '{GLOOP / 'gtftp.pl'}'; no warnings;\n"
            "*open_bpf = sub { die if $_[0] ne 'en7'; socket(my $s, 2, 2, 17) or die;\n"
            f"connect($s, pack('C2 n C4 x8', 16, 2, {bench.wire}, 127, 0, 0, 1)) or die;\n"
            "return ($s, 65536) };\nexit main(@ARGV);\n"
        )

    def curl(self) -> str:
        url = f"s,tftp://192.168.77.1/,tftp://127.0.0.1:{self.bench.port}/,"
        return (
            'for a do shift; set -- "$@" "$(echo "$a" | /usr/bin/sed '
            f'{url})"; done\nexec /usr/bin/curl "$@"'
        )

    def tool(self, name: str, body: str) -> None:
        path = self.path / "bin" / name
        new = path.with_suffix(".new")
        new.write_text(f"#!/bin/sh\n{body}\n")
        new.chmod(0o755)
        new.rename(path)

    def link(self, status: str) -> None:
        conf = f"ether {GUEST_MAC.hex(':')}\n\tinet 192.168.77.21 netmask 0xffffff00"
        self.tool("ifconfig", f"echo '\t{conf}\n\tstatus: {status}'")

    def env(self) -> dict[str, str]:
        return {"PATH": str(self.path / "bin")}

    def start(self, **changes: str) -> None:
        text = (GLOOP / "gloop.sh").read_text()
        changes = {"W=/private/var/tmp": f"W='{self.w}'"} | changes
        for old, new in changes.items():
            assert text.count(old) == 1, old
            text = text.replace(old, new)
        assert not re.search(r"(?<!\S)/(usr/)?s?bin/", text.split("\n", 1)[1])
        (self.w / "gloop.sh").write_text(text)
        with self.log.open("ab") as log:
            self.loop = subprocess.Popen(
                ["/bin/sh", str(self.w / "gloop.sh")],
                env=self.env(),
                stdout=log,
                stderr=log,
                stdin=subprocess.DEVNULL,
            )

    def stop(self) -> None:
        if self.loop is not None:
            self.loop.kill()
            self.loop.wait()

    def console(self) -> str:
        return self.log.read_text() if self.log.exists() else ""

    def wait(self, text: str, seconds: float = 20, count: int = 1) -> None:
        self.until(lambda: self.console().count(text) >= count, text, seconds)

    def until(self, done: Callable[[], bool], what: str, seconds: float = 20) -> None:
        end = time.monotonic() + seconds
        while not done():
            assert time.monotonic() < end, f"no {what!r} in:\n{self.console()}"
            time.sleep(0.02)

    def polls(self, count: int = 3) -> None:
        """Let the loop turn `count` times more."""
        seen = self.bench.asked.count("gcmd.n")
        self.until(lambda: self.bench.asked.count("gcmd.n") >= seen + count, "polls")

    def read(self, name: str) -> str:
        path = self.path / name
        return path.read_text() if path.exists() else ""


@pytest.fixture
def box(tmp_path: Path, bench: Bench) -> Iterator[Box]:
    box = Box(tmp_path, bench)
    yield box
    box.stop()
    assert box.read("launchctl") == ""


def test_a_script_runs_once_with_its_files_and_the_desktop_user(box: Box, bench: Bench) -> None:
    bench.publish(7, 'echo "hello $user"; exit 3')
    box.start()
    box.wait("g7: end of script")
    assert "g7: hello someone\ng7: left with 3\ng7: end of script\n" in box.console()
    box.polls()
    bench.publish(8, "echo next")
    box.wait("g8: end of script")
    assert box.console().count("g7: end of script") == 1
    assert "failed" not in box.console()


def test_a_transfer_that_hangs_is_cut_and_the_other_transport_runs_the_script(
    box: Box, bench: Bench
) -> None:
    box.tool("curl", "exec /bin/sleep 40")
    bench.publish(7, "echo here")
    box.start(**{"$(($1 + 5))": '"$1"', "get 10 gcmd.n": "get 1 gcmd.n"})
    box.wait("g7: end of script", 15)
    assert box.console().count("failed by curl") == 1
    assert "transfers work again, by gtftp" in box.console()


@pytest.mark.parametrize("status", [7, 55])  # EHOSTUNREACH at once, EPERM at the first packet
def test_curl_refused_goes_to_the_second_transport(box: Box, bench: Bench, status: int) -> None:
    bench.publish(7, "echo before")
    box.start()
    box.wait("g7: end of script")
    box.tool("curl", f"exit {status}")
    bench.publish(8, "echo after")
    box.wait("g8: end of script")
    assert "3 rounds in a row failed by curl: trying gtftp" in box.console()
    # And back, when it is the second one that fails.
    box.tool("curl", box.curl())
    (box.w / "gtftp.pl").write_text("exit 1;")
    bench.publish(9, "echo back")
    box.wait("g9: end of script")
    assert "3 rounds in a row failed by gtftp: trying curl" in box.console()


def test_an_outage_is_said_once(box: Box, bench: Bench) -> None:
    box.tool("curl", f'echo x >> "{box.path}/tries"; exit 7')
    (box.w / "gtftp.pl").write_text("exit 1;")
    box.start()
    box.until(lambda: len(box.read("tries")) >= 2 * 8, "tries")
    assert box.console().count("failed by") == 1


def test_a_truncated_archive_is_not_run_and_is_asked_for_again(box: Box, bench: Bench) -> None:
    bench.publish(7, "echo whole #" + os.urandom(3000).hex())
    whole = bench.files["gcmd.tgz"]
    bench.files["gcmd.tgz"] = whole[: len(whole) // 2]
    box.start()
    box.polls()
    assert "g7:" not in box.console()
    bench.files["gcmd.tgz"] = whole
    box.wait("g7: end of script")
    assert box.console().count("g7: whole") == 1


def test_a_number_that_changes_during_the_download(box: Box, bench: Bench) -> None:
    bench.publish(7, "echo seven")

    def replace(name: str) -> None:
        if name == "gcmd.n":
            bench.after = lambda name: None
            bench.publish(8, "echo eight")

    bench.after = replace
    box.start()
    box.wait("g8: end of script")
    assert "g8: eight" in box.console() and "g7:" not in box.console()


def test_what_a_script_leaves_behind_does_not_hold_the_loop(box: Box, bench: Bench) -> None:
    bench.publish(
        7,
        "/usr/bin/perl -e 'setpgrp(0, 0); open F, q(>), q(out); sleep 40' &\n"
        "until [ -e out ]; do sleep 1; done",
    )
    box.start(**{"$((${l:-300} + 15))": "2"})
    box.wait("g7: end of script", 10)


def test_the_loop_started_again_in_the_same_boot(box: Box, bench: Bench) -> None:
    (box.w / "gloop.deadman").touch()
    bench.publish(7, f': > "{box.w}/gloop.deadman"; kill -9 $(cat "{box.path}/pid"); echo "$user"')
    box.tool("sysctl", f'echo $PPID > "{box.path}/pid"; cat "{box.path}/boot"')
    box.start()
    assert box.loop is not None
    box.loop.wait(20)
    box.tool("stat", "echo root")
    asked = bench.asked.count("gcmd.n")
    box.start()
    box.until(lambda: bench.asked.count("gcmd.n") >= asked + 3, "polls")
    assert bench.asked.count("gcmd.tgz") == 1  # not run twice: it may be what killed WindowServer
    assert (box.w / "gloop.deadman").exists()
    bench.publish(8, 'echo "for $user"')
    box.wait("g8: for someone")
    # Another boot runs what is published, and is not armed by the last one.
    box.stop()
    (box.path / "boot").write_text("BOOT-2")
    box.start()
    box.wait("g8: end of script", count=2)
    assert not (box.w / "gloop.deadman").exists()


def deadman(box: Box, armed: bool = True) -> None:
    """The loop, 899 s after its last transfer, nothing answering, its clock put forward."""
    (box.path / "mono").write_text("1000")
    box.bench.publish(7, "echo up")
    box.start()
    box.wait("g7: end of script")
    if armed:
        (box.w / "gloop.deadman").touch()
    (box.w / "gtftp.pl").write_text("exit 1;")
    box.tool("curl", f'echo x >> "{box.path}/tries"; exit 7')
    turns(box)
    (box.path / "offset").write_text("86400")
    (box.path / "mono").write_text("1899")
    turns(box)
    assert box.read("shutdown") == ""


def turns(box: Box) -> None:
    before = len(box.read("tries"))
    box.until(lambda: len(box.read("tries")) >= before + 2 * 5, "turns")


def test_the_deadman_halts_once_after_15_minutes_whatever_the_clock(box: Box) -> None:
    deadman(box)
    (box.path / "mono").write_text("1900")
    box.until(lambda: box.read("shutdown") != "", "shutdown")
    turns(box)
    assert box.read("shutdown") == "-h now\n"
    assert "the deadman is armed: halting" in box.console()


@pytest.mark.parametrize("case", ["not armed", "link down"])
def test_the_deadman_does_nothing(box: Box, case: str) -> None:
    deadman(box, armed=case != "not armed")
    if case == "link down":
        box.link("inactive")
    (box.path / "mono").write_text("9000")
    turns(box)
    assert box.read("shutdown") == ""


def test_the_heartbeat(box: Box, bench: Bench) -> None:
    (box.path / "mono").write_text("1000")
    bench.publish(7, "echo up")
    box.start()
    box.wait("g7: end of script")
    (box.path / "offset").write_text("86400")
    box.polls()
    assert "alive" not in box.console()
    (box.path / "mono").write_text("1600")
    box.wait("gloop: alive: 10 min, ")
    box.polls()
    assert re.findall(r"alive.*", box.console()) == [
        re.search(r"alive: 10 min, \d+ polls, 1 scripts, by curl", box.console())[0]  # type: ignore[index]
    ]


def test_the_clock_is_set_before_the_script(box: Box, bench: Bench) -> None:
    (box.path / "offset").write_text("-5040")
    bench.publish(7, "echo the date is $(date -u +%s)", b"%d\n" % time.time())
    box.start()
    box.wait("g7: end of script")
    said = re.search(r"gloop: clock: set by (\d+) s\n", box.console())
    assert said and 5020 <= int(said[1]) <= 5040  # less the time to come and read it
    ran = re.search(r"the date is (\d+)", box.console())
    assert ran and abs(int(ran[1]) - time.time()) <= 20
    # A clock that is right is left alone; one that is early goes back, for a publication just made.
    bench.publish(8, "echo again", b"%d\n" % time.time())
    box.wait("g8: end of script")
    assert box.console().count("clock:") == 1
    box.polls()
    (box.path / "offset").write_text("600")
    bench.publish(9, "echo back", b"%d\n" % time.time())
    box.wait("g9: end of script")
    assert re.search(r"clock: set by -6[0-2]\d s", box.console())


def test_an_old_publication_does_not_put_the_clock_back(box: Box, bench: Bench) -> None:
    bench.publish(7, "echo from the last boot", b"%d\n" % (time.time() - 3600))
    box.start()
    box.wait("g7: end of script")
    assert "clock:" not in box.console() and box.read("set") == ""


@pytest.mark.parametrize(
    "clock",
    [None, b"", b"soon\n", b"17979000001\n", b"-179790000\n", b"1797900000 1\n", b"%d\n" % FLOOR],
)
def test_a_bad_date_changes_nothing(box: Box, bench: Bench, clock: bytes | None) -> None:
    (box.path / "offset").write_text(str(FLOOR - 86400 - int(time.time())))
    bench.publish(7, "echo ran", clock)
    box.start()
    box.wait("g7: end of script")
    assert "g7: ran" in box.console() and "failed" not in box.console()
    assert "clock:" not in box.console() and box.read("set") == ""


@pytest.mark.parametrize("size", [0, 1, 511, 512, 1400, 200_000])
def test_gtftp_brings_the_file_whole(box: Box, bench: Bench, size: int) -> None:
    bench.files["f"] = os.urandom(size)
    out = box.path / "out"
    command = ["/usr/bin/perl", str(box.w / "gtftp.pl"), "192.168.77.1", "f", str(out)]
    subprocess.run(command, env=box.env(), check=True, timeout=30)
    assert out.read_bytes() == bench.files["f"]
    out.unlink()
    del bench.files["f"]
    result = subprocess.run(command, env=box.env(), capture_output=True, text=True, timeout=30)
    assert result.returncode == 1 and not out.exists()
    assert "the server answers error 1" in result.stderr


def test_gtftp_refuses_a_block_of_another_file(
    box: Box, bench: Bench, monkeypatch: pytest.MonkeyPatch
) -> None:
    """dnsmasq 2.93 with a transfer left open: the first block of a file is the last one it sent."""
    bench.files["f"] = os.urandom(700)
    mixed, ended, strays = [b"896"], [], []
    answer_right, wire, record = tftp_answer, wire_answer, bpf_record

    def answer(files: dict[str, bytes], state: dict, packet: bytes) -> bytes | None:
        op, block = struct.unpack("!HH", packet[:4])
        if op == 1:
            assert packet == b"\0\1f\0octet\0tsize\0000\0"
            answer_right(files, state, packet)
            return b"\0\6tsize\0%d\0" % len(files["f"])
        if op == 5:
            ended.append(block)
            return None
        if block == 0 and mixed:
            return struct.pack("!HH", 3, 1) + mixed.pop()
        return answer_right(files, state, packet)

    def cable(files: dict[str, bytes], state: dict, frame: bytes) -> bytes | None:
        if frame[12:14] == b"\x08\0" and frame[36:38] == struct.pack("!H", 3070):
            strays.append((frame[34:36], frame[42:44]))
            return None
        return wire(files, state, frame)

    data = struct.pack("!HHHH", 3070, 5000, 15, 0) + b"\0\3\0\1old"
    head = struct.pack("!BBHHHBBH", 0x45, 0, 35, 7, 0, 64, 17, 0) + HOST + GUEST
    stray = GUEST_MAC + HOST_MAC + b"\x08\0" + head + data + b"\0" * 20
    monkeypatch.setitem(globals(), "tftp_answer", answer)
    monkeypatch.setitem(globals(), "wire_answer", cable)
    monkeypatch.setitem(globals(), "bpf_record", lambda frame: record(stray) + record(frame))
    out = box.path / "out"
    command = ["/usr/bin/perl", str(box.w / "gtftp.pl"), "192.168.77.1", "f", str(out)]
    result = subprocess.run(command, env=box.env(), capture_output=True, text=True, timeout=30)
    assert result.returncode == 1 and not out.exists()
    assert "f: 3 bytes instead of 700" in result.stderr
    subprocess.run(command, env=box.env(), check=True, timeout=30)
    assert out.read_bytes() == bench.files["f"]
    time.sleep(0.3)
    assert ended == [0]
    assert strays and set(strays) == {(struct.pack("!H", 5000), b"\0\5")}


def test_the_ioctls_of_gtftp_are_those_of_the_headers(tmp_path: Path) -> None:
    names = ["BIOCSBLEN", "BIOCSETIF", "BIOCIMMEDIATE", "BIOCSHDRCMPLT", "BIOCSSEESENT"]
    source = tmp_path / "ioctls.c"
    source.write_text(
        "#include <stdio.h>\n#include <sys/types.h>\n#include <sys/time.h>\n"
        "#include <sys/ioctl.h>\n#include <sys/socket.h>\n#include <net/if.h>\n"
        "#include <net/bpf.h>\nint main(void) {\n"
        + "".join(f'printf("0x%lx {n}\\n", (unsigned long){n});\n' for n in names)
        + "return 0;\n}\n"
    )
    subprocess.run(["cc", "-o", str(tmp_path / "ioctls"), str(source)], check=True)
    wanted = subprocess.run([str(tmp_path / "ioctls")], capture_output=True, text=True, check=True)
    text = (GLOOP / "gtftp.pl").read_text()
    found = re.findall(r'ioctl \$fh, (0x\w+), .*fail\("(\w+)', text)
    assert [f"{number} {name}" for number, name in found] == wanted.stdout.splitlines()
