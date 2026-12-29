"""Host tests for the CYW43455 core of kexts/DtvGraphics (``dtv_cyw43455.c``).

``tests/cyw43455_host.c`` includes ``dtv_cyw43455.c`` itself and runs it over a fake BCM2712
SDIO2 host and a fake CYW43455: the four register windows the core maps, every SDIO command
it issues (CMD0, CMD5, CMD3, CMD7, CMD52, CMD53 in byte and block mode), the card's function
spaces (the CCCR, the FBRs, the CIS of the three functions), the chip's backplane behind
function 1 (chipcommon, the EROM, the CR4, SDIO and D11 cores with their wrappers, the CR4's
TCM compared byte by byte with the firmware), and an SDPCM peer on function 2 that speaks
BCDC, answers the ioctls and iovars of the bring-up, keeps the sequence numbers and the credit
window, and sends what each scenario asks: escan events, a glommed superframe, data frames, a
truncated frame, a frame whose header does not check, a card that stops answering.

The fake is strict on purpose and fails the test on what the real device refuses or on a use
that would be a bug: a register access past its window or misaligned, a CMD53 whose block size
is not the function's, a transfer to a function that is not enabled, F2 enabled before the
firmware's mailbox, a TCM access while the CR4 runs, a frame sent with a stale sequence or no
credit, a padding byte that is not zero, the interrupt line unmasked while the card still
asserts it, two million register accesses without a delay (a busy loop), and the text of a
network's name in a log line.  Every check prints one line on failure; the last line is
"N checks, F failed".

WPA3 is the firmware's own work, so the fake plays that firmware (7.45.234's words) or one without
it (7.45.265's), and an access point that judges the password.  Each join finds the settings of its
kind, checked at the fake: a WPA2 one is compared command by command with what the core sent before
it knew of SAE.  The password is looked for in the core's state, its buffers and the log.

The fake also makes an association request of its own and lets it be read as the scenario says,
with an access point that refuses a message 2 which is not that request's; and it holds the
command and data lines after an error of the bus until they are reset, as the host does.

The speed of the link is the fake's too: the card and the host each have their mode (CCCR 0x13
and ``HOSTCTL2``), a transfer sent with the two apart ends in a CRC error, and DDR50 takes no odd
size.  The scenarios of DDR50 give every fault the driver guards against -- not offered by the
card or by the host, a card that takes the mode and does not keep it, patterns that come back
changed, an upload that fails, a CRC error later -- and each states the mode that is left, that
the start succeeds, and the one log line.  The buffer data port is exercised both ways, by the
core's ``rd_fifo``/``wr_fifo`` and a word at a time, and what crosses it is compared.

Nothing proprietary enters the tests: the firmware, the NVRAM and the CLM the fake serves are
bytes of its own.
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
CORE_C = KEXT / "dtv_cyw43455.c"
CORE_H = KEXT / "dtv_cyw43455.h"
HOST_SOURCE = ROOT / "tests" / "cyw43455_host.c"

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

EXPECTED_CASES = [
    "== identify: the host, the pins, the card and the chip",
    "== no firmware in the payload: the driver stops cleanly",
    "== the firmware up, a scan, the table and the lines",
    "== a scan under dtvquiet: one line with the count, no bss line",
    "== the data path: twenty frames out, three in",
    "== a frame goes to the card in one transfer",
    "== a glommed superframe",
    "== a truncated frame",
    "== a frame whose header does not check",
    "== the card stops answering",
    "== no credit: the sender waits",
    "== the card keeps DAT1 asserted",
    "== a scan the firmware never ends",
    "== no interrupt line: the poll alone",
    "== the country of the NVRAM",
    "== the station: a join, the port, a leave",
    "== the station: the joins that are refused",
    "== the station: which networks it takes",
    "== the station: messages played back, forged, flooded, a downgrade",
    "== the station: data before the keys",
    "== the station: the link lost and joined again",
    "== the station: the group keys, a key the firmware refuses",
    "== the station: the requests, the scans, no credit",
    "== the station: other threads",
    "== frame retry limits: 15 tries, and firmware refusal is not fatal",
    "== the station: M4 leaves 150 ms before keys, repeats, and disconnect during wait",
    "== the station: failed join retried up to 3 tries in 6 s, never after handshake",
    "== the data path answers without the safety net",
    "== the interrupt is lost: one poll, not two, and it is said",
    "== the firmware's power save is turned off",
    "== macOS: every network heard whole, and nothing by itself",
    "== macOS: a scan of chosen channels, and its one end whatever happens",
    "== macOS: a scan in a network, with traffic",
    "== macOS: the access points asked for, in their order",
    "== macOS: a link lost is not joined again, and says why",
    "== macOS: the radio off in any state, and on again",
    "== macOS: the country, a private address, the channels",
    "== macOS: the level and the rate, every 5 s",
    "== macOS: a full table keeps the network in use",
    "== macOS: networks that hide their names",
    "== the card stops, and is started again",
    "== macOS: the card stops at any command, and is started again",
    "== macOS: requests in any order",
    "== macOS: requests from another thread",
    "== WPA3 by the firmware: whether it can",
    "== WPA3 by the firmware: a join, a leave, WPA2 after it",
    "== WPA3 by the firmware: WPA3 or WPA2, and which network",
    "== WPA3 by the firmware: the joins that fail",
    "== WPA3 by the firmware: a link lost, a card started again",
    "== WPA3 by the firmware: the password",
    "== the station: M2 repeats the RSN element the firmware sent",
    "== a transfer error: the command and data lines are reset",
    "== DDR50: the link proved, and used",
    "== DDR50 off: dtvwifi_ddr=0",
    "== DDR50: not offered by the card",
    "== DDR50: not offered by the host",
    "== DDR50: the card takes it and does not keep it",
    "== the tail of one to three bytes of a transfer",
    "== the buffer data port by the FIFO ops, and a word at a time",
    "== DDR50: wrong at 1.8 V signalling 0, right at 1",
    "== DDR50: wrong at both, and not asked again",
    "== DDR50: the upload fails there, and is done again at high speed",
    "== DDR50: a CRC error later, the card started again",
]

# A boot's worth of the core under ASan: well under this on the host.  A core with an unbounded
# wait never returns, and the fake's clock moves only on a delay: the bound turns that into a
# failure instead of a hang.
RUN_TIMEOUT_S = 120


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_core_compiles_standalone_with_strict_warnings(tmp_path: Path) -> None:
    """The core alone, C11, with no kernel header: a translation unit that includes it and
    defines nothing (every function is static; the API is declared by its header)."""
    cc = compiler()
    tu = tmp_path / "core_alone.c"
    tu.write_text('#include "dtv_cyw43455.c"\nint dtv_cyw_core_alone(void) { return 0; }\n')
    obj = tmp_path / "core_alone.o"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", "-c", str(tu), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_core_header_compiles_alone(tmp_path: Path) -> None:
    """The contract alone, in C and in C++ (the shell is C++), with no kernel header."""
    cc = compiler()
    for std, name in (("c11", "h_c.c"), ("c++17", "h_cpp.cpp")):
        tu = tmp_path / name
        tu.write_text(
            '#include "dtv_cyw43455.h"\n'
            "int dtv_cyw_header_alone(void) { return DTV_CYW_BUF_DATA; }\n"
        )
        obj = tmp_path / f"{name}.o"
        built = subprocess.run(
            [
                cc,
                f"-std={std}",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{KEXT}",
                "-c",
                str(tu),
                "-o",
                str(obj),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_cyw43455_over_the_fake(tmp_path: Path) -> None:
    cc = compiler()
    binary = tmp_path / "cyw43455_host"
    # The core and the WPA2 supplicant are separate translation units (their static
    # helpers share names); the host file includes the core, the supplicant is compiled
    # apart and linked.
    wpa2_obj = tmp_path / "dtv_wpa2.o"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", "-c", str(KEXT / "dtv_wpa2.c"), "-o", str(wpa2_obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    linked = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{KEXT}",
            f"-I{ROOT / 'tests'}",
            str(HOST_SOURCE),
            str(wpa2_obj),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert linked.returncode == 0, linked.stderr.decode(errors="replace")
    assert b"warning" not in linked.stderr, linked.stderr.decode(errors="replace")

    ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "runtime error" not in stderr, stderr
    assert "AddressSanitizer" not in stderr, stderr

    lines = stdout.splitlines()
    assert lines, "the fake printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, "\n".join(lines[-20:])
    checks = int(match.group(1))
    assert checks >= 250, checks

    seen = [ln for ln in lines if ln.startswith("== ")]
    assert seen == EXPECTED_CASES, seen
    assert not any(ln.startswith("FAIL") for ln in lines), "\n".join(
        ln for ln in lines if ln.startswith("FAIL")
    )
