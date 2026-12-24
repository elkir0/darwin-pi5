"""Host tests for the USB mass storage recovery, iokit/Kernel/arm/dtv_xhci.c and
dtv_usb_msd.c.

``tests/xhci_msd_host.c`` includes both cores and runs them over a scripted BOT/SCSI disk and
a fake xHCI controller that models endpoint states in the output device context, TDs left on a
ring, host and device sequence numbers per endpoint, Context State Error for a Reset Endpoint
on a Running endpoint, for a Stop Endpoint on a Halted one and for a Set TR Dequeue Pointer on
an endpoint that is neither Stopped nor in Error, the Command Abort, a disk that is unplugged,
and babble when the device has more to send than a finished TD. The cases cover the BOT layer
(a lost answer in each stage for a read, a write and a flush, a device that never answers,
ENODEVICE, a CHECK CONDITION, UNIT ATTENTION after a reset, a retried write's data, a short
read) and the whole stack (the recovery commands, the clear_halt paths, the sequence-number
resync, late events, and the real case replayed: the CSW never comes, then the retry succeeds
with no babble and no stale TD consumed, with 32-byte and 64-byte contexts). Each step of the
recovery is also made to fail (the class request, each CLEAR_FEATURE, each command, a disk
unplugged in the middle), and the disk is compared byte for byte with a model that only the
writes reported good change, at last over 2,000 requests with random faults from fixed seeds.

The same scenarios are also built against the cores as ``HEAD`` leaves them (with
``-DDTV_MSD_HOST_LEGACY=1``, which compiles out the checks that name fields the HEAD cores do
not have) and must fail there: that is the proof the tests bite.

The tests skip when ``third_party/xnu/iokit/Kernel/arm/dtv_xhci.c`` is absent or has no mass
storage attach: the checkout may be without the dtv patches.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "third_party" / "xnu"
XNU_ARM = XNU / "iokit" / "Kernel" / "arm"
CORE_C = XNU_ARM / "dtv_xhci.c"
CORE_H = XNU_ARM / "dtv_xhci.h"
MSD_C = XNU_ARM / "dtv_usb_msd.c"
MSD_H = XNU_ARM / "dtv_usb_msd.h"
HOST_SOURCE = ROOT / "tests" / "xhci_msd_host.c"
CORE_FILES = ("dtv_xhci.c", "dtv_xhci.h", "dtv_usb_msd.c", "dtv_usb_msd.h")

# The flags the brief gives the host build, plus debug info and no sanitize recovery.
BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-DDARWIN_TV_KEXT_ABI_MACOSX=1",
]

EXPECTED_CASES = [
    "== bot: a lost answer in the command stage, read",
    "== bot: a lost answer in the data stage, read",
    "== bot: a lost answer in the status stage, read",
    "== bot: a lost answer in the command stage, write",
    "== bot: a lost answer in the data stage, write",
    "== bot: a lost answer in the status stage, write",
    "== bot: a lost answer in the command stage, flush",
    "== bot: a lost answer in the status stage, flush",
    "== bot: a device that never answers gives up after 4 tries",
    "== bot: ENODEVICE is returned at once",
    "== bot: a CHECK CONDITION that is not UNIT ATTENTION is not retried",
    "== bot: UNIT ATTENTION after the reset is retried",
    "== bot: a retried write sends the same bytes at the same LBA",
    "== bot: a short read is reset and retried",
    "== bot: the retry log is bounded, then powers of two",
    "== stack: attach, init and a plain read",
    "== stack: BOT reset with both endpoints running",
    "== stack: clear_halt on a halted endpoint keeps the classic path",
    "== stack: clear_halt on a running endpoint stops and re-configures it",
    "== stack: BOT reset with one endpoint halted resets that one",
    "== stack: a Stop answering Context State Error is not an error",
    "== stack: sequence numbers that disagree give no completion",
    "== stack: a late Stopped event completes nothing",
    "== stack: the real case replayed, 32-byte contexts",
    "== stack: the real case replayed, 64-byte contexts",
    "== stack: a retried write over the whole stack",
    "== stack: a retried flush over the whole stack",
    "== stack: a late event during the recovery changes nothing",
    "== bot: a write that is not whole is no success, whatever the CSW says",
    "== bot: a reset that fails is owed before any command",
    "== bot: a REQUEST SENSE without an answer, or without a disk",
    "== bot: one request has 30 s for all its chunks",
    "== stack: a data stage that is not whole, with a CSW that says passed",
    "== stack: a request of the BOT reset fails",
    "== stack: a command of the recovery fails or never completes",
    "== stack: the Command Abort, three ways",
    "== stack: the disk is unplugged during the recovery",
    "== stack: the three Stopped codes",
    "== stack: an error event of another transfer",
    "== stack: an old read lands during the next write",
    "== stack: a disk that answers nothing, then works again",
    "== stack: a lost CSW near the deadline ends the request on time, read",
    "== stack: a lost CSW near the deadline ends the request on time, write",
    "== stack: a lost CSW near the deadline ends the request on time, flush",
    "== stack: a STALL near the deadline is not recovered past it, read",
    "== stack: a STALL near the deadline is not recovered past it, write",
    "== stack: a STALL near the deadline is not recovered past it, flush",
    "== stack: a late event on EP0 does not end the request",
    "== stack: random faults, the disk against its model",
]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def core_skip_reason() -> str | None:
    """None when the cores are there with their mass storage attach, else the reason."""
    for path in (CORE_C, CORE_H, MSD_C, MSD_H):
        if not path.is_file():
            return f"{path.relative_to(ROOT)} is absent: third_party/xnu is not fetched"
    text = CORE_C.read_text(errors="replace")
    if "dtv_xhci_attach_msd" not in text:
        return (
            f"{CORE_C.relative_to(ROOT)} has no mass storage attach: "
            "the checkout is without the dtv patches"
        )
    if "dtv_usb_msd_read512" not in MSD_C.read_text(errors="replace"):
        return f"{MSD_C.relative_to(ROOT)} has no BOT layer: the checkout is incomplete"
    return None


_SKIP = core_skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def build_host(tmp_path: Path, name: str, include: Path, extra: list[str]) -> Path:
    """Build the host harness with the cores included from ``include``."""
    binary = tmp_path / name
    built = subprocess.run(
        [
            compiler(),
            *BUILD_FLAGS,
            *extra,
            f"-I{include}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    return binary


def run_host(binary: Path) -> subprocess.CompletedProcess:
    return subprocess.run([str(binary), "all"], capture_output=True, check=False)


# patch 0236: the longest Normal TRB, which the macOS route makes larger
NAMED_SINCE = {b"DTV_XHCI_BULK_TRB_BYTES": b"32768u"}


def head_core(tmp_path: Path, name: str) -> Path | None:
    """The four core files as they were before the recovery, in their own directory.

    That is the parent of the commit that gave the operations their clock (now_us), or HEAD
    where the recovery is not committed yet.  None when they are absent.
    """
    if not shutil.which("git"):
        return None
    header = "iokit/Kernel/arm/dtv_usb_msd.h"
    found = subprocess.run(
        ["git", "-C", str(XNU), "log", "--format=%H", "-S", "now_us", "HEAD", "--", header],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.split()
    base = f"{found[-1]}^" if found else "HEAD"
    out = tmp_path / name
    out.mkdir()
    for file in CORE_FILES:
        shown = subprocess.run(
            ["git", "-C", str(XNU), "show", f"{base}:iokit/Kernel/arm/{file}"],
            capture_output=True,
            check=False,
        )
        if shown.returncode != 0:
            return None
        (out / file).write_bytes(shown.stdout)
    if b"dtv_xhci_attach_msd" not in (out / "dtv_xhci.c").read_bytes():
        return None
    return out


def test_xhci_msd_host(tmp_path: Path) -> None:
    """The whole suite over the fake disk and controller, under ASan and UBSan."""
    binary = build_host(tmp_path, "xhci_msd_host", XNU_ARM, [])
    ran = run_host(binary)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= 5000, match.group(1)
    for case in EXPECTED_CASES:
        assert case in lines, case


def test_xhci_msd_old_code_fails(tmp_path: Path) -> None:
    """The same scenarios built against the cores without the recovery must fail: the tests bite.

    The harness is built with -DDTV_MSD_HOST_LEGACY=1, which compiles out the checks that
    name the recovery counters these cores do not have; everything else is identical.
    """
    legacy = head_core(tmp_path, "legacy")
    if legacy is None:
        pytest.skip("no git, or no patched cores to compare against")
    binary = build_host(tmp_path, "xhci_msd_legacy", legacy, ["-DDTV_MSD_HOST_LEGACY=1"])
    ran = run_host(binary)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert "checks," in stdout, stdout + stderr  # it ran to the end
    assert ran.returncode != 0 or "FAIL" in stdout, (
        "the old cores passed the new tests: they prove nothing"
    )


def test_xhci_msd_compiles_standalone(tmp_path: Path) -> None:
    """Both cores compile clean with and without the macOS kext ABI macro."""
    for source in (CORE_C, MSD_C):
        for macro in ([], ["-DDARWIN_TV_KEXT_ABI_MACOSX=1"]):
            obj = tmp_path / (source.stem + ("-mac.o" if macro else "-plain.o"))
            built = subprocess.run(
                [
                    compiler(),
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    *macro,
                    "-c",
                    str(source),
                    "-o",
                    str(obj),
                ],
                capture_output=True,
                check=False,
            )
            assert built.returncode == 0, built.stderr.decode(errors="replace")
            assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_xhci_msd_same_without_the_macro(tmp_path: Path) -> None:
    """Without DARWIN_TV_KEXT_ABI_MACOSX all four files are the code of before the recovery.

    A constant that got a name since (NAMED_SINCE) is put back as the number it stands for, and
    the comments are left out: the route without the macro has to run the same code.
    """
    if not shutil.which("unifdef"):
        pytest.skip("no unifdef: cannot compare the cores without the macro")
    legacy = head_core(tmp_path, "legacy-unifdef")
    if legacy is None:
        pytest.skip("no git, or no patched cores to compare against")

    def unifdef(source: Path) -> bytes:
        # unifdef exits 1 when it processed any line: the output is what matters.
        ran = subprocess.run(
            ["unifdef", "-U", "DARWIN_TV_KEXT_ABI_MACOSX", str(source)],
            capture_output=True,
            check=False,
        )
        assert ran.returncode in (0, 1), ran.stderr.decode(errors="replace")
        text = re.sub(rb"/\*.*?\*/", b"", ran.stdout, flags=re.S)
        for name, value in NAMED_SINCE.items():
            text = re.sub(rb"#define %s %s[^\n]*\n" % (name, value), b"", text)
            text = re.sub(rb"\b%s\b" % name, value, text)
        return b"\n".join(line.rstrip() for line in text.splitlines() if line.strip())

    for file in CORE_FILES:
        assert unifdef(XNU_ARM / file) == unifdef(legacy / file), file
