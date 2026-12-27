"""The second HDMI port's core, compiled and tested on the host.

``kexts/DtvGraphics/dtv_kms.c`` lights and drives one HDMI port of BCM2712 by itself, after Pectin
8faf196 (MIT), while the other port shows the console, lit by the firmware.  It reaches the board
only through ``struct dtv_kms_ops``; this test builds it unchanged, with ``dtv_hvs.c`` whose scaled
plane it uses, and ``tests/kms_host.c``, under AddressSanitizer and UndefinedBehaviorSanitizer.

The fake chip of ``kms_host.c`` keeps the registers of both ports by their physical addresses and is
strict: a write that touches the other port, a bit of a shared register that is not our port's, a
clock lowered, HD's ENABLE cleared, a list written while it is read, a step out of the reference's
order or a loop with no delay fails the test (the head of that file has the whole list), and one
scenario breaks each rule on purpose to see that the fake knows it.

Checked once by hand, not here: the writes of a start and of a stop, in order, against those of
Pectin's whole engine compiled on the host with its own test's mock, for six signals, both ports and
both steppings: the same, but for what the head of dtv_kms.c says is not done.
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
CORE_C = KEXT / "dtv_kms.c"
CORE_H = KEXT / "dtv_kms.h"
HVS_C = KEXT / "dtv_hvs.c"
HOST_SOURCE = ROOT / "tests" / "kms_host.c"

WARNINGS = ["-Wall", "-Wextra", "-Werror"]
SANITIZERS = ["-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

# The scenarios of tests/kms_host.c: the suite cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_banks",
    "test_init_looks_and_writes_nothing",
    "test_init_refuses",
    "test_the_console_is_on_our_port",
    "test_the_console_moves_to_our_port",
    "test_the_pll_words",
    "test_start_1080p60",
    "test_start_every_signal_on_both_ports_and_chips",
    "test_a_dvi_monitor",
    "test_start_refuses_what_the_port_or_the_monitor_does_not_take",
    "test_start_again_with_another_signal",
    "test_three_pictures_in_turn",
    "test_a_long_walk",
    "test_a_scaled_picture",
    "test_the_other_channel_scales",
    "test_the_prefetch_memory",
    "test_the_line_buffer",
    "test_the_line_buffer_given_out_anew",
    "test_the_firmwares_lists_are_in_the_way",
    "test_the_shared_clocks",
    "test_each_step_that_fails",
    "test_no_pixel_clock_on_dvi",
    "test_scrambling_is_said_again",
    "test_the_monitor_leaves_at_any_time",
    "test_edid_of_1_2_4_and_8_blocks",
    "test_edid_that_comes_wrong",
    "test_edid_with_no_answer",
    "test_a_port_the_firmware_lit",
    "test_a_port_that_does_not_stop",
    "test_a_channel_that_keeps_its_mode",
    "test_the_bench",
    "test_a_port_with_no_monitor",
    "test_hds_shared_register_is_left",
    "test_the_consoles_driver_goes_on",
    "test_the_report_in_each_state",
    "test_the_fake_sees_each_mistake",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 34000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build(args: list[str]) -> None:
    built = subprocess.run([compiler(), *args], capture_output=True, check=False)
    stderr = built.stderr.decode(errors="replace")
    assert built.returncode == 0, stderr
    assert "warning" not in stderr, stderr


def code_of(path: Path) -> str:
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.S))


def functions(code: str) -> dict[str, str]:
    """The body of each function of the core, by its name."""
    found = re.finditer(r"^[a-z][^;{}()=]*?(\w+)\([^;{}]*\)\n\{\n(.*?)\n\}\n", code, re.M | re.S)
    return {match.group(1): match.group(2) for match in found}


def test_kms_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, as C11."""
    build(["-std=c11", "-pedantic", *WARNINGS, "-c", str(CORE_C), "-o", str(tmp_path / "kms.o")])


@pytest.mark.parametrize(
    ("std", "suffix"),
    [("c11", "c"), ("c++17", "cpp")],
)
def test_kms_header_compiles_alone(tmp_path: Path, std: str, suffix: str) -> None:
    """The header needs nothing before it, in the core's language and in the kext's shell's."""
    unit = tmp_path / f"alone.{suffix}"
    unit.write_text(
        '#include "dtv_kms.h"\n'
        "int dtv_kms_alone(const struct dtv_kms *k);\n"
        "int dtv_kms_alone(const struct dtv_kms *k) { return k->allow_cob_split ? 1 : 0; }\n"
    )
    build([f"-std={std}", *WARNINGS, f"-I{KEXT}", "-c", str(unit), "-o", str(tmp_path / "alone.o")])


def test_kms_core_is_freestanding() -> None:
    """No floating point, no libc, and no way to the board but the ops."""
    code = code_of(CORE_C) + code_of(CORE_H)
    for word in ("float", "double", "__int128", "volatile", "asm", "IOLog", "printf", "malloc"):
        # The ops' log is declared as a printf-like function: that is its attribute's word.
        text = code.replace("format(printf, 2, 3)", "")
        assert not re.search(rf"\b{word}\b", text), word
    includes = re.findall(r"#include [<\"]([^>\"]+)[>\"]", CORE_C.read_text())
    assert sorted(includes) == ["dtv_hvs.h", "dtv_kms.h", "stddef.h"]


def test_kms_core_writes_the_shared_blocks_in_known_places() -> None:
    """
    What the two ports share is written by these functions alone, and every write goes through
    ``wr``: the rule that nothing of the console's is touched can be read in one sitting.
    """
    bodies = functions(code_of(CORE_C))
    assert len(bodies) > 40, sorted(bodies)
    assert [name for name, body in bodies.items() if "ops->wr32(" in body] == ["wr"]
    places = {
        "DTV_KMS_HVS": ["channel_start", "darken", "dtv_kms_arm", "put_word"],
        "DTV_KMS_HD": ["darken", "video_start"],
        "DTV_KMS_DVP_CLK": ["ungate"],
    }
    for bank, writers in places.items():
        found = [
            name
            for name, body in bodies.items()
            if re.search(rf"\b(?:wr|edit)\(\s*k,\s*{bank}\b", body)
        ]
        assert sorted(found) == writers, bank
    # The clocks are asked for in one place, and HD's ENABLE is never among bits to clear.
    assert [name for name, body in bodies.items() if "ops->clock_set(" in body] == ["clocks_raise"]
    assert "~VID_ENABLE" not in code_of(CORE_C)
    # What only looks never writes.
    for reader in (
        "dtv_kms_init",
        "dtv_kms_connected",
        "dtv_kms_running",
        "dtv_kms_free",
        "dtv_kms_beam",
        "dtv_kms_report",
        "plan_signal",
        "cob_pick",
        "prefetch_pick",
        "lists_pick",
        "clocks_look",
    ):
        assert not re.search(r"\b(?:wr|edit|put_word)\(|clock_set\(", bodies[reader]), reader


def test_kms_host(tmp_path: Path) -> None:
    """The whole suite over the fake chip, under ASan and UBSan."""
    binary = tmp_path / "kms_host"
    sources = [str(HOST_SOURCE), str(CORE_C), str(HVS_C)]
    build(["-std=gnu11", *WARNINGS, *SANITIZERS, f"-I{KEXT}", *sources, "-o", str(binary)])
    ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=60)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout[-8000:] + stderr[-8000:]
    assert "FAIL" not in stdout, stdout[-8000:]
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_kms_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(), and none is there that is not named here."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    called = re.findall(r"^\t(test_[a-z0-9_]+)\(\);$", main, flags=re.M)
    assert sorted(called) == sorted(EXPECTED_SCENARIOS)
    for name in EXPECTED_SCENARIOS:
        assert text.count(f"static void {name}(void)") == 1, name
