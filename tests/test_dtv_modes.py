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
    assert '"dtvfbmodes", &modes' in start and "modes != 1 && modes != 2" in start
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
    for change in ("gActiveID =", "gActiveW =", "gActiveH =", "dtvConsoleBlack();"):
        assert change in active, change
    assert "row[x] = 0" in body(code, "static void\ndtvConsoleBlack(void)\n{")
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


def test_the_ring_is_off_without_its_argument_and_gives_way() -> None:
    """dtvfbring: off by default, and the console's frame is what every doubt goes back to."""
    code = strip_comments(SHELL.read_text())
    start = body(code, "void\ndtvRingStart(DtvMobileFramebuffer *self)\n{")
    assert '"dtvfbring", &gRingArg' in start
    assert start.index("if (why != nullptr)") < start.index("gRingOn = true;")
    assert code.count("gRingOn = true;") == 1
    usable = body(code, "bool\ndtvRingUsable(void)\n{")
    for part in ("gRingOn", "!gModesTesting", "gConsoleVideo.v_width", "gConsoleVideo.v_height"):
        assert part in usable, part
    # A frame that went to the console's, a mode, a test, a failure and a stop forget the frames
    # on their way.
    assert "dtv_fbring_forget(&gRing)" in body(code, "void\ndtvRingToConsole(void)\n{")
    active = body(code, "static void\ndtvModesActive(const struct dtv_mode *mode)")
    begin = body(code, "static IOReturn\ndtvModesTestBeginGated(")
    for part in (active, begin):
        assert "dtv_fbring_forget(&gRing);" in part and "gRingFront = -1;" in part
    for name in ("static void\ndtvRingGiveUp(", "void\ndtvRingStop(void)\n{"):
        part = body(code, name)
        assert part.index("gRingOn = false;") < part.index("dtvRingToConsole();")
    present = body(code, "\ndtvPresent(IOSurface *surface)\n{")
    assert present.index("if (gPresentCopied) {") < present.index("dtvRingToConsole();")


def test_a_swap_waits_for_the_copy_of_the_frame_before_it() -> None:
    """Both ways a presented swap completes ask dtv_fbring_may_complete()."""
    code = strip_comments(SHELL.read_text())
    retire = body(code, "void\ndtvRetireAction(OSObject *owner, IOTimerEventSource * )")
    assert retire.index("!dtv_fbring_may_complete(&gRing)") < retire.index("dtvSwapComplete(")
    exact = body(code, "uint64_t\ndtvSwapBeginExact(DtvMobileFramebuffer *self)\n{")
    assert exact.index("dtv_fbring_may_complete(&gRing)") < exact.index("dtvSwapComplete(")


def test_the_ring_draws_the_cursor_before_it_flips() -> None:
    """The buffer is whole, cursor included and written out, when the HVS may read it."""
    code = strip_comments(SHELL.read_text())
    show = body(code, "static IOReturn\ndtvRingShowGated(")
    order = ["dtvRingUsable()", "gRingFront = step->buffer;", "gCursorSaveValid = false;"]
    order += ["dtvCursorDraw();", '"dsb sy"', "dtvHvsRingArm("]
    places = [show.index(part) for part in order]
    assert places == sorted(places)
    for name in ("\ndtvCursorErase(void)\n{", "\ndtvCursorDraw(void)\n{"):
        assert "uint8_t *dst = dtvShownFrame();" in body(code, name)


def test_underscan_is_off_by_default_and_gates_field_76() -> None:
    """dtvunderscan=1 or dtvfbmodes=2, and field 76 (0x4c) is written only under it."""
    code = strip_comments(SHELL.read_text())
    start = body(code, "void\ndtvUnderscanStart(DtvMobileFramebuffer *self)\n{")
    assert '"dtvunderscan", &underscan' in start and "underscan != 1" in start
    # dtvfbmodes=2 is both; dtvunderscan=, read after it, has the last word.
    assert "uint32_t modes = 0;" in start
    both = start.index("underscan = modes == 2 ? 1 : 0;")
    assert both < start.index('"dtvunderscan", &underscan')
    assert "if (!gModesOn)" in start
    assert code.count("gUnderscanOn = true;") == 1 and "gUnderscanOn = true;" in start
    # QuartzCore insets the picture of an external display alone.
    external = 'setProperty("external", true);'
    assert code.count(external) == 1 and start.index("gUnderscanOn = true;") < start.index(external)
    announce = body(code, "void\ndtvAnnounceDisplayMode(DtvMobileFramebuffer *self)\n{")
    assert code.count("data + 0x4c") == 1 and "data + 0x4c" in announce
    # SkyLight takes an external display without an identity for an unplugged one.
    identity = announce[announce.index("} else if (gUnderscanOn) {") :]
    assert 'setProperty("IOMFBUUID", "D77D15B0-0001-4000-8000-000000000001");' in identity
    match = re.search(
        r"if \(gUnderscanOn\)\s*\{\s*\*\(uint32_t \*\)\(data \+ 0x4c\) = 1u;\s*\}",
        announce,
    )
    assert match is not None, "field 76 must be written only directly inside if (gUnderscanOn)"


def test_underscan_wires_follow_ring_cursor_and_stop() -> None:
    """Underscan arms through dtvHvsScaleRect, disables the ring, converts the cursor and stops."""
    code = strip_comments(SHELL.read_text())
    follow = body(code, "void\ndtvModesFollow(const uint8_t *req, IOSurface *surface)")
    assert "if (gUnderscanOn)" in follow
    assert "dtv_modes_underscan(" in follow
    assert "dtvUnderscanFollow(" in follow
    assert "!gUnderscanActive && mode.width == gActiveW" in follow
    ufollow = body(code, "static bool\ndtvUnderscanFollow(")
    assert code.count("dtvHvsScaleRect(") == 1 and "dtvHvsScaleRect(" in ufollow
    arm = ufollow.index("dtvHvsScaleRect(")
    refused = ufollow.index("gUnderscanRefused = *rect;")
    assert arm < refused < ufollow.index("gUnderscanActive = true;")
    for part in ("dtvConsoleBlack();", "dtv_fbring_forget(&gRing);", "gRingFront = -1;"):
        assert part in ufollow, part
    assert "gUnderscanLogPending" in ufollow and "gUnderscanArmSeq" in ufollow
    assert "!gUnderscanActive" in body(code, "bool\ndtvRingUsable(void)\n{")
    cursor = body(code, "bool\ndtvCursorNote(const uint8_t *req, uint32_t layerMask)")
    assert "if (gUnderscanActive)" in cursor and "gUnderscanRect.x" in cursor
    stop = body(code, "void\ndtvModesStop(void)\n{")
    assert "gUnderscanActive" in stop and "dtvUnderscanReset();" in stop
