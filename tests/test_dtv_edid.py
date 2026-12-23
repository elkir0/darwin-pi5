"""The EDID core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_edid.c`` and ``dtv_edid.h`` are the core of ``DtvEdid``: the monitor's
EDID read from the firmware through ``GET_EDID_BLOCK`` and parsed -- the base block's identity,
its detailed timing descriptors with the refresh computed to the millihertz, the monitor name,
the established and standard timings, the CTA-861 extension's VICs (translated by a table
covering at least the VICs 1-64, 93-107 and 117-118), its short audio descriptors, its HDMI
vendor-specific data block and basic audio bit -- plus the firmware's view of the display
(``GET_NUM_DISPLAYS``, ``GET_DISPLAY_SETTINGS``).  The parsing is after Project Malum's
``malum-kext/display_edid.cpp`` and the firmware calls after its ``vc_mailbox.cpp`` (MIT,
``287c30b``).  The core reaches the firmware only through ``struct dtv_edid_ops``; this test
builds it unchanged with ``tests/dtv_edid_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, over a fake firmware and byte-array fixtures.

The fake is strict: it fails the test on a tag that is not one of the three the core uses, on
a value buffer that is not the size the tag's layout says, on a request whose room after its
first word is not zero, on a block or a display index the fake does not hold.  The fixtures
are built in C, no binary files: (a) a 1920x1080@60 HDMI monitor with a CTA-861 extension
(VICs 16 native, 4, 3, 97; an LPCM 2-channel 32/44.1/48 kHz audio descriptor; an HDMI VSDB),
(b) a DVI-only 1280x1024 base block with no extension, (c) a block with a bad checksum, (d) a
fake firmware that answers ``GET_EDID_BLOCK`` with a nonzero status for block 1.  The
scenarios check the parsed values exactly -- the DTD timings, the refresh to the millihertz,
the VIC translation, the audio rates, the HDMI flag, the mode list without duplicates with the
preferred mode first -- the established and standard timings bit by bit, the VIC table's
coverage, the mode list's cap, the reader (the blocks asked, the caps, the errors said), the
display count and settings, and ``dtv_edid_takes_lpcm48`` -- the sound rule the kernel
publishes as ``DtvEDIDAudio``: true on the basic audio bit or an LPCM descriptor with 48 kHz,
false on a DVI monitor, an extension without audio, descriptors without 48 kHz and a non-LPCM
descriptor.

The core must also compile alone, strictly, as C11.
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
CORE_C = KEXT / "dtv_edid.c"
CORE_H = KEXT / "dtv_edid.h"
HOST_SOURCE = ROOT / "tests" / "dtv_edid_host.c"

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

# The scenarios tests/dtv_edid_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_parse_hdmi_monitor",
    "test_parse_dvi_monitor",
    "test_takes_lpcm48",
    "test_parse_refuses_a_bad_checksum",
    "test_parse_refuses_a_bad_header",
    "test_established_timings_bits",
    "test_standard_timings_aspects",
    "test_vic_table",
    "test_mode_list_cap",
    "test_read_blocks",
    "test_read_caps_and_refuses",
    "test_read_stops_on_a_firmware_error",
    "test_display_count_and_settings",
    "test_identity_and_text_descriptors",
    "test_chromaticity_usability",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 510


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def strip_comments(text: str) -> str:
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def test_edid_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_edid.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_edid.h"\nint dtv_edid_include_check(void) { return 0; }\n')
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


def test_edid_core_has_no_floating_point(tmp_path: Path) -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = strip_comments(text)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_edid_host(tmp_path: Path) -> None:
    """The whole suite over the fake firmware, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_edid_host"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{KEXT}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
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


def test_edid_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_edid_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the firmware through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    code = strip_comments(text)
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden
