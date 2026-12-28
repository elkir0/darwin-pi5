"""Host tests for the HID part of the xHCI core, iokit/Kernel/arm/dtv_xhci.c.

``tests/xhci_hid_host.c`` includes ``dtv_xhci.c`` itself and runs it over a fake xHCI
controller (registers, two root ports, the command ring, the control transfers of scripted
devices, the event ring, doorbells), strict on what a real controller refuses: a Configure
Endpoint whose Context Entries is below a running endpoint, an endpoint configured twice, a
transfer on a disabled slot, a second SET_CONFIGURATION.  The cases cover the parser (one,
two, three HID interfaces, a vendor interface in between, alternate settings, a cut
descriptor at every length), a keyboard alone, keyboard and mouse of one receiver, a report
descriptor too large, a STALL on it, a device that leaves and comes back, units coming back
in another order, two receivers, a fifth interface, units running out, a device leaving
mid-bind, and the recovery of a halted shared unit.

The keyboard-alone scenario is also run against the core as ``HEAD`` leaves it (built with
``-DDTV_XHCI_HOST_LEGACY=1``) and the trace of every command, request, doorbell and log line
must be identical: binding one interface of one device changes nothing.

The tests skip when ``third_party/xnu/iokit/Kernel/arm/dtv_xhci.c`` is absent or has no HID
attach function: the checkout may be without the dtv patches.
"""

from __future__ import annotations

import difflib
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
HOST_SOURCE = ROOT / "tests" / "xhci_hid_host.c"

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
    "== parser: one HID interface",
    "== parser: the walk over two, three, vendor, alternate, incomplete interfaces",
    "== parser: a cut descriptor at every length",
    "== parser: a malformed descriptor stops the walk",
    "== a keyboard alone",
    "== keyboard and mouse of one receiver",
    "== the mouse's report descriptor too large",
    "== a STALL on the mouse's report descriptor",
    "== two interfaces with the same endpoint address",
    "== the device leaves, then comes back",
    "== units come back in another order",
    "== two receivers: four units",
    "== a fifth interface: left out, no endless loop",
    "== units run out with interfaces still to bind",
    "== the device leaves while its second interface binds",
    "== recover: a halted shared unit is reset on its own slot and DCI",
    "== a disk that the HID scan met first, beside a keyboard",
    "== a disk that the enumeration probe met first",
]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def core_skip_reason() -> str | None:
    """None when the core is there with its HID attach, else the reason to skip."""
    if not CORE_C.is_file() or not CORE_H.is_file():
        return f"{CORE_C.relative_to(ROOT)} is absent: third_party/xnu is not fetched"
    text = CORE_C.read_text(errors="replace")
    if "dtv_xhci_attach_hid" not in text or "dtv_xhci_find_hid" not in text:
        return (
            f"{CORE_C.relative_to(ROOT)} has no HID attach function: "
            "the checkout is without the dtv patches"
        )
    return None


_SKIP = core_skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def build_host(tmp_path: Path, name: str, include: Path, extra: list[str]) -> Path:
    """Build the host harness with dtv_xhci.c included from ``include``."""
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


def run_host(binary: Path, mode: str) -> subprocess.CompletedProcess:
    return subprocess.run([str(binary), mode], capture_output=True, check=False)


def head_core(tmp_path: Path, name: str) -> Path | None:
    """The core as HEAD leaves it, in its own directory; None when there is none."""
    if not shutil.which("git"):
        return None
    out = tmp_path / name
    out.mkdir()
    for file in ("dtv_xhci.c", "dtv_xhci.h"):
        shown = subprocess.run(
            ["git", "-C", str(XNU), "show", f"HEAD:iokit/Kernel/arm/{file}"],
            capture_output=True,
            check=False,
        )
        if shown.returncode != 0:
            return None
        (out / file).write_bytes(shown.stdout)
    if b"dtv_xhci_attach_hid" not in (out / "dtv_xhci.c").read_bytes():
        return None
    return out


def test_xhci_hid_host(tmp_path: Path) -> None:
    """The whole suite over the fake controller, under ASan and UBSan."""
    binary = build_host(tmp_path, "xhci_hid_host", XNU_ARM, [])
    ran = run_host(binary, "all")
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= 400, match.group(1)
    for case in EXPECTED_CASES:
        assert case in lines, case


def test_xhci_hid_keyboard_unchanged(tmp_path: Path) -> None:
    """A keyboard alone: the same commands and the same log as before the change.

    The harness is built twice, against the worktree core and against the core as HEAD
    leaves it (with -DDTV_XHCI_HOST_LEGACY=1, which compiles out everything that only
    exists after the composite-device change), and the trace of the keyboard scenario must
    be byte-identical.
    """
    legacy = head_core(tmp_path, "legacy")
    if legacy is None:
        pytest.skip("no git, or HEAD has no patched dtv_xhci.c to compare against")
    old = build_host(tmp_path, "xhci_hid_legacy", legacy, ["-DDTV_XHCI_HOST_LEGACY=1"])
    new = build_host(tmp_path, "xhci_hid_new", XNU_ARM, [])
    ran_old = run_host(old, "trace-kbd")
    ran_new = run_host(new, "trace-kbd")
    assert ran_old.returncode == 0, ran_old.stdout.decode(errors="replace")
    assert ran_new.returncode == 0, ran_new.stdout.decode(errors="replace")
    # a core older than patch 0252 printed what was typed after the number of bytes
    trace_old = re.sub(r"(hid\d+: report \d+, \d+ bytes): .*", r"\1", ran_old.stdout.decode())
    trace_new = ran_new.stdout.decode(errors="replace")
    assert "CMD EnableSlot" in trace_old, "the legacy run traced nothing"
    diff = "\n".join(
        difflib.unified_diff(trace_old.splitlines(), trace_new.splitlines(), lineterm="")
    )
    assert trace_old == trace_new, f"the keyboard-alone trace changed:\n{diff}"


def test_what_is_typed_is_never_in_the_log(tmp_path: Path) -> None:
    """The log says that a report came and how long it is, never what is in it."""
    ran = run_host(build_host(tmp_path, "xhci_hid_log", XNU_ARM, []), "trace-kbd")
    assert ran.returncode == 0
    said = [line for line in ran.stdout.decode().splitlines() if re.search(r"hid\d+: report", line)]
    assert said, "the log tells of no report"
    for line in said:
        assert re.search(r"hid\d+: report \d+, \d+ bytes$", line), line


def test_xhci_hid_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean with and without the macOS kext ABI macro."""
    for macro in ([], ["-DDARWIN_TV_KEXT_ABI_MACOSX=1"]):
        obj = tmp_path / ("core-mac.o" if macro else "core.plain.o")
        built = subprocess.run(
            [
                compiler(),
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *macro,
                "-c",
                str(CORE_C),
                "-o",
                str(obj),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")
        assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_xhci_hid_same_without_the_macro(tmp_path: Path) -> None:
    """Without DARWIN_TV_KEXT_ABI_MACOSX the core is exactly what HEAD leaves."""
    if not shutil.which("unifdef"):
        pytest.skip("no unifdef: cannot compare the core without the macro")
    legacy = head_core(tmp_path, "legacy-unifdef")
    if legacy is None:
        pytest.skip("no git, or HEAD has no patched dtv_xhci.c to compare against")

    def unifdef(source: Path) -> bytes:
        # unifdef exits 1 when it processed any line: the output is what matters.
        ran = subprocess.run(
            ["unifdef", "-U", "DARWIN_TV_KEXT_ABI_MACOSX", str(source)],
            capture_output=True,
            check=False,
        )
        assert ran.returncode in (0, 1), ran.stderr.decode(errors="replace")
        return ran.stdout

    assert unifdef(CORE_C) == unifdef(legacy / "dtv_xhci.c")
