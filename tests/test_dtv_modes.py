"""The modes of ``dtvfbmodes=1``: the table on the host, and how the kext is wired to it.

``kexts/DtvGraphics/dtv_modes.c`` is the pure half (which modes, which IDs), built unchanged with
``tests/dtv_modes_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer.  The plane that
shows a mode is ``tests/test_dtv_hvs.py``'s.  The IOKit half cannot run here: what is checked of
it is the source, for the properties that would be hard to see on the board.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_modes.c"
SHELL = KEXT / "DtvMobileFramebuffer.cpp"
HOST_SOURCE = ROOT / "tests" / "dtv_modes_host.c"


def compiler() -> str:
    """The host C compiler, or a skip."""
    cc = shutil.which(os.environ.get("CC", "cc"))
    if cc is None:
        pytest.skip("no C compiler")
    return cc


def strip_comments(text: str) -> str:
    """The source without its comments."""
    return re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)


def body(code: str, head: str) -> str:
    """The function whose definition starts with ``head``, to its closing brace."""
    start = code.index(head)
    return code[start : code.index("\n}\n", start)]


def test_modes_core_compiles_standalone(tmp_path: Path) -> None:
    """Strict C11, with no header but the C library's."""
    flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic"]
    built = subprocess.run(
        [compiler(), *flags, "-c", str(CORE_C), "-o", str(tmp_path / "dtv_modes.o")],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_modes_host(tmp_path: Path) -> None:
    """The table, the IDs and the lookups."""
    binary = tmp_path / "dtv_modes_host"
    sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O1", *sanitize]
    built = subprocess.run(
        [compiler(), *flags, f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    output = ran.stdout.decode(errors="replace") + ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, output
    match = re.search(r"(\d+) checks, 0 failed", output)
    assert match is not None and int(match.group(1)) >= 60, output


def test_modes_are_off_without_both_arguments() -> None:
    """Nothing turns the modes on but dtvfbmodes=1 with dtvfbmode=1, and the test needs them."""
    code = strip_comments(SHELL.read_text())
    start = body(code, "void\ndtvModesStart(void)\n{")
    assert '"dtvfbmodes", &modes' in start and "modes != 1" in start
    assert '"dtvfbmode", &fbmode' in start and "fbmode != 1" in start
    assert code.count("gModesOn = true;") == 1 and "gModesOn = true;" in start
    schedule = body(code, "void\ndtvModesTestSchedule(DtvMobileFramebuffer *self)\n{")
    assert "if (!gModesOn ||" in schedule
    # The HVS is reached from one function, and the two callers with no gModesOn test of
    # their own are reached with the modes on only.
    assert code.count("dtvHvsScale(") == 1
    assert "gModesOn &&" in body(code, "void\ndtvModesStop(void)\n{")


def test_a_switch_arms_the_plane_before_it_changes_the_mode() -> None:
    """A list that is not taken leaves the mode as it was: the arm and its return come first."""
    code = strip_comments(SHELL.read_text())
    active = body(code, "static void\ndtvModesActive(const struct dtv_mode *mode)")
    for change in ("gActiveID =", "gActiveW =", "gActiveH =", "row[x] = 0"):
        assert change in active, change
    switch = body(code, "IOReturn\ndtvModesSwitchGated(OSObject *owner, void *arg,")
    arm = switch.index('dtvModesArm("switch", mode)')
    refused = switch.index("return kIOReturnIOError;")
    for change in ("dtvModesActive(mode)", "kFB_DisplayWidth"):
        assert arm < refused < switch.index(change), change
    slot = body(code, "DtvMobileFramebuffer::__kexthdr_slot_291(")
    assert "runAction(&dtvModesSwitchGated" in slot
    assert code.count("dtvModesSwitchGated(") == 2  # its declaration and its definition


def test_the_scaling_follows_the_picture_macos_sends() -> None:
    """macOS asks for no mode (m27-hw-108): the size of its frames is the request."""
    code = strip_comments(SHELL.read_text())
    follow = body(code, "void\ndtvModesFollow(const uint8_t *req, IOSurface *surface)")
    arm = follow.index('dtvModesArm("picture", &mode)')
    assert follow.index("dtv_modes_fits(") < arm
    assert arm < follow.index("gRefusedW = mode.width") < follow.index("dtvModesActive(&mode)")
    assert code.count("dtvPresent(surface);") == 2
    for part in code.split("dtvPresent(surface);")[:2]:
        assert "dtvModesFollow(req, surface);" in part[-1200:]
    note = code.index("bool cursorChanged = gFbCursor && dtvCursorNote(req, layerMask);")
    assert "dtvModesFollow(req, surface);" in code[note - 200 : note]


def test_frames_and_cursor_are_clipped_to_the_active_mode() -> None:
    """The console's size bounds nothing that is drawn any more: the active mode does."""
    code = strip_comments(SHELL.read_text())
    present = body(code, "\ndtvPresent(IOSurface *surface)\n{")
    assert "surfaceWidth < gActiveW ? surfaceWidth : gActiveW" in present
    assert "surfaceHeight < gActiveH ? surfaceHeight : gActiveH" in present
    assert "surfaceWidth >= gActiveW && surfaceHeight >= gActiveH" in present
    cursor = body(code, "\ndtvCursorDraw(void)\n{")
    for name in ("gConsoleVideo.v_width", "gConsoleVideo.v_height"):
        assert name not in present and name not in cursor, name
