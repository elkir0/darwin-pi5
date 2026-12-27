"""The HDMI/DVI timings core of DtvGraphics, compiled and tested on the host.

``kexts/DtvGraphics/dtv_timings.c`` and ``dtv_timings.h`` turn an untrusted monitor EDID into an
ordered list of whole progressive timings (pixel clock, porches, sync widths, polarities, VIC,
SCDC/scrambling) within the Raspberry Pi 5 HDMI port's bounds and the sink's capabilities.

This test builds the core standalone in C11, checks the header standalone in both C11 and C++17,
verifies the core stays free of floating point, libc calls, allocations and logging, and runs
``tests/timings_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer (table invariants,
monitor scenarios, and 200,000 fuzzed EDIDs in exact-sized heap buffers).
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_timings.c"
CORE_H = KEXT / "dtv_timings.h"
HOST_SOURCE = ROOT / "tests" / "timings_host.c"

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

EXPECTED_SCENARIOS = [
    "test_tables",
    "test_monitor_1080p60",
    "test_monitor_4k60_hdmi20_scdc",
    "test_monitor_1440p144_cta_and_displayid",
    "test_monitor_ultrawide_2560x1080_120",
    "test_monitor_dvi",
    "test_monitor_4k30_hdmi14",
    "test_monitor_4k60_without_scdc",
    "test_refused_modes",
    "test_bad_checksums",
    "test_more_than_32_modes",
    "test_empty_and_null",
    "test_preferred_dedup_find_best_eeodb",
    "test_fuzz_200k",
]

MIN_CHECKS = 400


def c_compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def cxx_compiler() -> str:
    for name in (os.environ.get("CXX"), "clang++", "c++"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C++ compiler: install clang++")


def strip_comments(text: str) -> str:
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def test_timings_core_and_header_compile_standalone(tmp_path: Path) -> None:
    """Core compiles alone in C11; header compiles alone in both C11 and C++17."""
    cc = c_compiler()
    cxx = cxx_compiler()

    core_obj = tmp_path / "dtv_timings.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-c",
            str(CORE_C),
            "-o",
            str(core_obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")

    c_tu = tmp_path / "include_only.c"
    c_tu.write_text('#include "dtv_timings.h"\nint dtv_timings_c11_check(void) { return 0; }\n')
    c_obj = tmp_path / "include_only_c.o"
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
            str(c_tu),
            "-o",
            str(c_obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")

    cxx_tu = tmp_path / "include_only.cpp"
    cxx_tu.write_text('#include "dtv_timings.h"\nint dtv_timings_cxx17_check() { return 0; }\n')
    cxx_obj = tmp_path / "include_only_cxx.o"
    built = subprocess.run(
        [
            cxx,
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{KEXT}",
            "-c",
            str(cxx_tu),
            "-o",
            str(cxx_obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_timings_core_constraints() -> None:
    """No floating point, libc calls, allocations, logging or assembly in the core."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = strip_comments(text)
    for word in (
        "float",
        "double",
        "__int128",
        "long long",
        "malloc",
        "calloc",
        "realloc",
        "free",
        "memcpy",
        "memset",
        "memcmp",
        "printf",
        "IOLog",
        "volatile",
        "asm",
        "__asm",
    ):
        assert not re.search(rf"\b{word}\b", code), word


def test_timings_host(tmp_path: Path) -> None:
    """The full host suite and 200,000-EDID fuzzer under ASan and UBSan."""
    cc = c_compiler()
    binary = tmp_path / "timings_host"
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

    t0 = time.monotonic()
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    elapsed = time.monotonic() - t0
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")

    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)
    assert elapsed < 20.0, f"timings_host took {elapsed:.2f}s (limit 20s)"


def test_timings_host_runs_every_scenario() -> None:
    """Every scenario is called from main() so none can be dropped silently."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name
