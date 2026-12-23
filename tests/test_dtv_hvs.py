"""The HVS core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_hvs.c`` and ``dtv_hvs.h`` are the core of ``DtvHvs``: the BCM2712's
display compositor read, the firmware's display list decoded, and one page flip proved -- the
list copied into a free slot of the list memory, armed, taken, and the firmware's list armed
again.  The core reaches the board only through ``struct dtv_hvs_ops``; this test builds it
unchanged with ``tests/dtv_hvs_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer,
over a fake register file that holds a firmware-like list.

The fake's list is not invented: its ten words are those Pectin writes for such a plane
(Pectin 3c57ff2, MIT, ``drivers/display/hdmi_kms_bcm2712.cpp``), and the expectations are worked
out from those literals by hand.

The fake is strict: it fails the test on any write but a channel's LPTRS or a word of the list
memory that no list of the firmware's reaches, on an address out of the block or unaligned, and
on a log that grows past what a boot may carry.  The scenarios cover the identifier, the
snapshot (Pectin's words on both layouts, a disabled channel, every format and address mode
refused, a list that moved), the free region (walked past every list of every channel, a list
of two planes, a list that never ends, no room for a copy), the flip itself (only the copy's
words and LPTRS written, the firmware's list untouched, the original pointer restored, the
hold between the arms), every doubt writing nothing, the wait (nothing taken, a counter that
never moves, the cap at 100 ms, the six-bit wrap), the two failures after a write, and the log;
then the scaled picture of dtvfbmodes=1 (the words against literals printed by Pectin's own
hvs_plane.hpp, the arm, the way back, the roll-back of a list that is not taken, the bars, every
refusal); then the ring of screen buffers (its lists against literals worked out by hand, every
refusal, a word that does not read back, the arm as one write, what is free at rest, armed,
running and with a frame starting between the two readings, the way to a scaled mode and back,
the roll-back to a ring list, the firmware moving on, home, and a seeded walk of 20,000 steps
against a model: a free never names the buffer that runs).

The core must also compile alone, strictly, as C11, and reach the board through its ops only.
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
CORE_C = KEXT / "dtv_hvs.c"
CORE_H = KEXT / "dtv_hvs.h"
HOST_SOURCE = ROOT / "tests" / "dtv_hvs_host.c"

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
]

# The scenarios tests/dtv_hvs_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_flip_a_frame_between_a_counter_reading_and_the_arm",
    "test_flip_across_the_wrap_of_the_counter",
    "test_flip_gives_up_when_nothing_is_taken",
    "test_flip_gives_up_when_the_counter_never_moves",
    "test_flip_holds_ours_between_the_arms",
    "test_flip_on_the_d0_layout",
    "test_flip_ours_taken_and_the_firmware_s_not_taken_back",
    "test_flip_refuses_a_disabled_channel",
    "test_flip_refuses_a_list_that_does_not_end_there",
    "test_flip_builds_pectins_list_from_the_firmwares_plane",
    "test_flip_refuses_a_plane_too_large",
    "test_flip_refuses_an_address_too_wide",
    "test_flip_refuses_an_odd_plane",
    "test_flip_refuses_when_the_channel_changed_lists",
    "test_flip_the_copy_goes_past_a_second_firmware_list",
    "test_flip_the_firmware_moved_on_during_the_hold",
    "test_flip_to_ours_and_back",
    "test_format_one_line_per_channel",
    "test_free_word_a_zero_word_ends_a_list",
    "test_free_word_after_the_firmware_list",
    "test_free_word_is_past_every_list",
    "test_free_word_is_unknown_when_a_list_does_not_end",
    "test_free_word_no_room_for_a_copy",
    "test_free_word_walks_each_plane",
    "test_free_word_with_no_firmware_list",
    "test_identify",
    "test_snapshot_a_disabled_channel",
    "test_snapshot_an_empty_list",
    "test_snapshot_a_list_that_moved_under_the_read",
    "test_snapshot_a_plane_shorter_than_eight_words",
    "test_snapshot_decodes_pectins_words",
    "test_snapshot_pectins_d0_word_and_a_wide_address",
    "test_snapshot_refuses_what_it_must",
    "test_scaled_words_are_pectins",
    "test_scaled_words_of_an_unscaled_picture",
    "test_scaled_place",
    "test_scale_to_a_mode_and_back",
    "test_scale_the_output_s_size_is_the_firmware_s_list",
    "test_scale_between_two_modes",
    "test_scale_bars_set_the_background_and_clear_it",
    "test_scale_not_taken_rolls_back",
    "test_scale_not_taken_from_a_scaled_mode",
    "test_scale_refuses_and_writes_nothing",
    "test_scale_the_firmware_moved_on",
    "test_flip_refuses_while_a_scaled_mode_is_on",
    "test_ring_set_writes_three_lists",
    "test_ring_set_refuses_and_writes_nothing",
    "test_ring_set_a_word_that_does_not_read_back",
    "test_ring_arm_writes_lptrs_once",
    "test_ring_free_at_rest_armed_and_running",
    "test_ring_free_a_frame_start_between_the_reads",
    "test_ring_two_arms_in_a_frame_free_the_first",
    "test_ring_to_a_scaled_mode_and_back",
    "test_ring_not_taken_rolls_back_to_the_ring_list",
    "test_ring_the_firmware_moved_on",
    "test_ring_home",
    "test_ring_random_walk",
    "test_scaled_rect_words",
    "test_scale_rect_underscan_and_back",
    "test_scale_rect_refuses_and_not_taken",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 63000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def strip_comments(text: str) -> str:
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def test_hvs_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_hvs.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_hvs.h"\nint dtv_hvs_include_check(void) { return 0; }\n')
    inc = tmp_path / "include_only.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{KEXT}",
            "-c",
            str(tu),
            "-o",
            str(inc),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_hvs_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    code = strip_comments(CORE_C.read_text() + CORE_H.read_text())
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_hvs_host(tmp_path: Path) -> None:
    """The whole suite over the fake register file, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_hvs_host"
    built = subprocess.run(
        [*([cc] + BUILD_FLAGS), f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_hvs_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name
    # And no scenario is in main() that is not named here.
    called = re.findall(r"^\t(test_[a-z0-9_]+)\(\);$", main, flags=re.M)
    assert sorted(called) == sorted(EXPECTED_SCENARIOS)


def test_hvs_core_reaches_the_board_through_the_ops_only() -> None:
    """No register, delay or log of its own: the core has no volatile, no asm, no IOLog."""
    code = strip_comments(CORE_C.read_text())
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden


def test_hvs_core_writes_through_one_function() -> None:
    """
    The brief's constraint, held by the source: nothing in the core calls the ops' wr32 but
    the one place that arms a list (the flip's, the scaled picture's and the ring's arms all go
    through it), the one loop that writes the flip's copy, and, for the scaled picture and the
    ring, the one that writes their words and the one that turns the background bit.
    """
    code = strip_comments(CORE_C.read_text())
    writes = [m.start() for m in re.finditer(r"\bwr\(ops, ctx,", code)]
    assert len(writes) == 4, f"{len(writes)} write sites in the core"
    for writer in (
        "static void arm_list(",
        "enum dtv_hvs_flip_result dtv_hvs_flip_test(",
        "static void put_words(",
        "static void set_bars(",
    ):
        start = code.index(writer)
        assert code[start : code.index("\n}\n", start)].count("wr(ops, ctx,") == 1, writer
    # None is in a function that reads only: identify, snapshot, free_word, format, and the
    # ring's two readings.
    for reader in (
        "uint32_t dtv_hvs_identify(",
        "bool dtv_hvs_snapshot(",
        "bool dtv_hvs_free_word(",
        "void dtv_hvs_format(",
        "uint32_t dtv_hvs_ring_free(",
        "uint32_t dtv_hvs_ring_running(",
    ):
        start = code.index(reader)
        body = code[start : code.index("\n}\n", start)]
        assert "wr(ops, ctx," not in body, reader
    # The ring's arms go through the one place that arms, and nowhere else.
    for function in (
        "bool dtv_hvs_ring_arm(",
        "void dtv_hvs_ring_home(",
    ):
        start = code.index(function)
        body = code[start : code.index("\n}\n", start)]
        assert body.count("arm_list(ops, ctx,") == 1, function


def test_hvs_host_fake_refuses_a_write_to_the_firmware_list() -> None:
    """The fake is strict where it matters: it names the firmware's words, and refuses them."""
    text = HOST_SOURCE.read_text()
    assert "f_firmware_word" in text
    assert "not a channel's LPTRS, nor a free" in text


def test_hvs_core_has_two_independent_guards_where_one_mistake_would_corrupt_a_list() -> None:
    """
    Two of the core's checks are deliberately redundant, each with another that refuses the
    same case: the safety of the firmware's list rests on no single line.

    Mutation proof (2026-12-20, 30 mutations of dtv_hvs.c, each applied and reverted): 28 are
    killed by a failing check.  The two that survive change nothing observable -- an END word
    is refused by plane_words() as well as by the decoder's mask, and a list that leaves no
    room for the copy is refused by dtv_hvs_free_word() as well as by the flip's own bound --
    which was verified by probing the mutated core: every such case is still refused, with no
    write.  This test holds both redundancies in place, so that removing one guard does not
    silently leave the other as the only one.
    """
    code = strip_comments(CORE_C.read_text())
    # An END word: refused in the decoder's mask, and again by plane_words().
    assert "DTV_HVS_W_END | DTV_HVS_W_VALID | DTV_HVS_W_ADDRMODE_MASK" in code
    assert re.search(
        r"plane_words\(uint32_t control\)\n\{.*?"
        r"\(control & \(DTV_HVS_W_END \| DTV_HVS_W_VALID\)\) != DTV_HVS_W_VALID",
        code,
        flags=re.S,
    )
    # No room after the firmware's lists: refused by the flip, and again by the walk.
    assert "s.ch.list + DTV_HVS_COPY_WORDS > DTV_HVS_DLIST_WORDS" in code
    assert "DTV_HVS_DLIST_WORDS - DTV_HVS_COPY_WORDS" in code
