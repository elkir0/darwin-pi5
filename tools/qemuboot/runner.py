"""The QEMU process, its UART socket and the driver loop of one boot.

``subprocess`` is used only through ``run_capture`` and ``popen``, so a test can
replace them; no test ever starts QEMU. ``drive`` works against any object with
the ``BootLike`` shape, which is how the driver loop is tested with a fake
boot that replays bytes.
"""

from __future__ import annotations

import socket
import subprocess
import threading
import time
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

from tools.qemuboot.layout import RAMDISK_BASE, add_framebuffer, add_reserved_memory, patch_dts

# Markers the one-line summary reports when the log contains them.
SUMMARY_MARKERS = (
    "Darwin Kernel Version",
    "Kernel data abort",
    "panic(",
    "hfs: mounted",
    "sh-3.2#",
    "dtv_disk: disk0",
    "BSD root: disk0s2",
    "md0",
    "mockfs",
    "launchd",
)


def run_capture(argv: list[str], *, cwd: Path | None = None) -> subprocess.CompletedProcess:
    """Run an external program (``dtc``, ``tools.payload``), check it, capture it."""
    return subprocess.run(argv, cwd=cwd, check=True, capture_output=True)


def popen(argv: list[str], *, stdout: Any) -> subprocess.Popen:
    """Start QEMU; the only ``Popen`` in the package."""
    return subprocess.Popen(argv, stdout=stdout, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)


def cpus_suffix(cpus: int) -> str:
    """The file-name suffix of a tree dumped for ``cpus`` cores.

    The one-core tree keeps the historical names (no suffix); a tree for more
    cores gets ``-cN`` so the old dumps stay in place, reproducible.
    """
    return "" if cpus == 1 else f"-c{cpus}"


def machine_dtb(
    work: Path, mem: int, cpus: int = 1, runner: Callable[..., Any] = run_capture
) -> Path:
    """QEMU's own device tree of the ``virt`` machine, dumped and decompiled once.

    With ``cpus`` > 1 the dump runs with ``-cpu cortex-a76 -smp cpus``, like the
    boot itself, so the tree describes ``cpus`` ``cpu@`` nodes; the files then
    carry a ``-cN`` suffix. With ``cpus`` = 1 the dump command and the file
    names are exactly the one-core ones.

    Returns the ``.dtb``; its decompiled ``.dts`` sits next to it and is reused
    while it exists.
    """
    suffix = cpus_suffix(cpus)
    dtb = work / f"machine-{mem}g{suffix}.dtb"
    dts = work / f"machine-{mem}g{suffix}.dts"
    if not dts.exists():
        argv = [
            "qemu-system-aarch64",
            "-M",
            f"virt,gic-version=2,dumpdtb={dtb}",
            "-m",
            f"{mem}G",
        ]
        if cpus > 1:
            argv += ["-cpu", "cortex-a76", "-smp", str(cpus)]
        argv += ["-display", "none"]
        runner(argv)
        runner(["dtc", "-I", "dtb", "-O", "dts", "-o", str(dts), str(dtb)])
    return dtb


def make_dtb(
    work: Path,
    size: int,
    *,
    mem: int,
    base: int = RAMDISK_BASE,
    fb: tuple[int, int, int] | None = None,
    cpus: int = 1,
    runner: Callable[..., Any] = run_capture,
) -> Path:
    """The machine dtb with a ``ramdisk@BASE`` node of ``size`` bytes, compiled.

    With ``fb`` (address, width, height) the dts also gets a ``framebuffer@ADDR``
    node as the last child of the root node; without it the patched dts, and so
    the dtb, is exactly the one a boot without ``--fb`` builds. ``cpus`` names the
    cores of the underlying machine dump, hence the ``-cN`` suffix for N > 1.
    """
    machine = machine_dtb(work, mem, cpus=cpus, runner=runner)
    dts = machine.with_suffix(".dts")
    stem = f"ramdisk-{base:x}-{size:x}{cpus_suffix(cpus)}"
    if fb is not None:
        stem += f"-fb{fb[0]:x}"
    patched = work / f"{stem}.dts"
    dtb = work / f"{stem}.dtb"
    text = dts.read_text()
    # QEMU's own tree has no reserved-memory node on some versions (11.1.0 among them). The
    # loader withholds the RAM disk from the kernel only as a child of that node: without it the
    # kernel took the disk's pages as free memory and wrote over the root (the corrupt catalog
    # of the WindowServer mission, 2026-12-12). So the node is made when it is missing.
    text = patch_dts(add_reserved_memory(text), base=base, size=size)
    if fb is not None:
        text = add_framebuffer(text, fb[0], fb[1], fb[2])
    patched.write_text(text)
    runner(["dtc", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(patched)])
    return dtb


def make_fb_dtb(
    work: Path,
    *,
    mem: int,
    fb: tuple[int, int, int],
    cpus: int = 1,
    runner: Callable[..., Any] = run_capture,
) -> Path:
    """The machine dtb with a ``framebuffer@ADDR`` node and no ramdisk, compiled.

    ``cpus`` names the cores of the underlying machine dump (``-cN`` suffix, N > 1).
    """
    machine = machine_dtb(work, mem, cpus=cpus, runner=runner)
    dts = machine.with_suffix(".dts")
    stem = f"machine-{mem}g{cpus_suffix(cpus)}-fb{fb[0]:x}"
    patched = work / f"{stem}.dts"
    dtb = work / f"{stem}.dtb"
    text = add_framebuffer(dts.read_text(), fb[0], fb[1], fb[2])
    patched.write_text(text)
    runner(["dtc", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(patched)])
    return dtb


class BootLike(Protocol):
    """What the driver loop needs from a boot."""

    def text(self) -> str: ...

    def send(self, text: str) -> None: ...

    def exited(self) -> bool: ...

    def stop(self) -> None: ...


@dataclass
class DriverResult:
    """Outcome of one driver loop."""

    hit: bool
    elapsed: float
    nbytes: int
    events: list[str] = field(default_factory=list)
    markers: list[str] = field(default_factory=list)


def drive(
    boot: BootLike,
    *,
    seconds: float,
    typed: Sequence[tuple[float, str]],
    until: str | None = None,
    markers: Sequence[str] = SUMMARY_MARKERS,
    clock: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
) -> DriverResult:
    """Type the ``SECONDS:COMMAND`` pairs at their time and watch the log.

    A literal ``\\n`` in a command becomes a newline when typed, and one newline
    is appended. The loop stops on ``until``, on guest exit or after ``seconds``;
    ``hit`` says whether ``until`` was seen. The boot is always stopped.
    """
    pending = sorted(typed)
    events: list[str] = []
    began = clock()
    hit = False
    while clock() - began < seconds:
        now = clock() - began
        while pending and pending[0][0] <= now:
            _, command = pending.pop(0)
            events.append(f"typing at {now:.0f}s: {command!r}")
            boot.send(command.replace("\\n", "\n") + "\n")
        if until is not None and until in boot.text():
            hit = True
            events.append(f"{until!r} seen at {now:.0f}s")
            break
        if boot.exited():
            events.append("qemu exited")
            break
        sleep(0.2)
    if until is not None and not hit:
        hit = until in boot.text()
    boot.stop()
    text = boot.text()
    return DriverResult(
        hit=hit,
        elapsed=clock() - began,
        nbytes=len(text),
        events=events,
        markers=[marker for marker in markers if marker in text],
    )


class Boot:
    """One QEMU run: its UART socket pumped into the log file."""

    def __init__(self, name: str, work: Path, argv: list[str], *, header: bytes = b"") -> None:
        self.name = name
        self.work = work
        self.argv = argv
        self.log = work / f"{name}.log"
        self.qemu_out = work / f"{name}.qemu.out"
        self.sockpath = work / f"{name}.sock"
        self.header = header
        self.buffer = bytearray()
        self.proc: subprocess.Popen | None = None
        self.conn: socket.socket | None = None
        self._handle: Any = None

    def start(self, *, wait: float = 30.0) -> None:
        """Start QEMU, connect the UART socket, pump it into the log.

        The ``header`` bytes are written first, so they precede any guest byte.
        """
        if self.sockpath.exists():
            self.sockpath.unlink()
        self._handle = self.log.open("wb")
        self._handle.write(self.header)
        self._handle.flush()
        out = self.qemu_out.open("wb")
        self.proc = popen(self.argv, stdout=out)
        deadline = time.monotonic() + wait
        while not self.sockpath.exists() and time.monotonic() < deadline:
            time.sleep(0.25)
        self.conn = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.conn.connect(str(self.sockpath))
        self.conn.setblocking(False)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self) -> None:
        assert self.conn is not None and self._handle is not None
        while True:
            try:
                data = self.conn.recv(65536)
            except BlockingIOError:
                time.sleep(0.05)
                continue
            except OSError:
                return
            if not data:
                return
            self.buffer += data
            self._handle.write(data)
            self._handle.flush()

    def text(self) -> str:
        """Everything the guest has printed so far."""
        return bytes(self.buffer).decode("latin-1")

    def send(self, text: str) -> None:
        """Type a line on the guest's serial console."""
        assert self.conn is not None
        self.conn.sendall(text.encode("latin-1"))

    def exited(self) -> bool:
        return self.proc is not None and self.proc.poll() is not None

    def wait_for(self, needle: str, timeout: float) -> bool:
        """Wait until the log contains ``needle`` or the guest exits."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if needle in self.text():
                return True
            if self.exited():
                return needle in self.text()
            time.sleep(0.4)
        return False

    def stop(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.conn is not None:
            self.conn.close()
        if self._handle is not None:
            self._handle.close()
