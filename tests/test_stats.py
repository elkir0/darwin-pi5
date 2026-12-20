"""Host checks for ``tools/gpu/metal/stats.h``, the counters and the one line behind
``dtvmetal_stats=N`` (tools/gpu/metal/README.md).

Compiles ``tests/stats_host.c`` with the host compiler under ASan and UBSan, runs it,
and checks exit status 0 and ``^\\d+ checks, 0 failed$`` with at least 30 checks, and
that the example line it prints is byte-for-byte the line the README documents. The
header is pure C on purpose, so that what the line says about a frame can be checked
here rather than inferred from a guest's log.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "stats_host.c"
STATS_INC = ROOT / "tools" / "gpu" / "metal"

SUMMARY = re.compile(r"^(\d+) checks, 0 failed$", re.MULTILINE)

EXAMPLE_LINE = (
    "stats 1.00 s: 14 buffers 212 draws 3 dispatches 1 blits | run 613 ms max 71 | "
    "gpu 96 jobs 402 ms, 1 csd 0.6 ms, 0 failed | in 12 copies 41.2 MB 88 ms | "
    "out 14 copies 110.9 MB 190 ms | hash 41 in 22 ms | compile 2 in 310 ms | "
    "draws a buffer 15.1"
)

EXAMPLE_LINE2 = (
    "stats+ draw 45 ms setup 20.1 ms finish 3 ms | textures 4 in 18.2 ms | "
    "away 900 ms max 120 | bo 12 new 33.1 MB 41 ms, 12 mapped 3 ms, 9 closed 1.2 ms, "
    "other 120 in 0.8 ms | variants 2 in 70.1 ms | import 3 draws 2 | cache 5 hits 2 misses"
)


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_stats_header_compiles_standalone_c11(tmp_path: Path) -> None:
    """stats.h is self-contained pure C: one include and -Wall -Wextra -Werror."""
    cc = compiler()
    tu = tmp_path / "stats_check.c"
    tu.write_text('#include "stats.h"\nint rw_stats_check(void) { return 0; }\n')
    obj = tmp_path / "stats_check.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{STATS_INC}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def build(tmp_path: Path) -> Path:
    cc = compiler()
    binary = tmp_path / "stats_host"
    cmd = [
        cc,
        "-std=c11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        f"-I{STATS_INC}",
        str(HOST_SOURCE),
        "-o",
        str(binary),
    ]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=120, check=False)
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    return binary


def test_stats_host_checks(tmp_path: Path) -> None:
    binary = build(tmp_path)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120, check=False)
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    match = SUMMARY.search(ran.stdout)
    assert match is not None, out
    assert int(match.group(1)) >= 30, out


def test_stats_example_line(tmp_path: Path) -> None:
    """The line the host prints for a known interval is the README's, exactly."""
    binary = build(tmp_path)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = [ln for ln in ran.stdout.splitlines() if ln.startswith("LINE: ")]
    assert len(lines) == 1, ran.stdout
    assert lines[0] == "LINE: " + EXAMPLE_LINE, lines[0]
    assert len(EXAMPLE_LINE) <= 400


def test_stats_second_line(tmp_path: Path) -> None:
    """The second line the host prints for a known interval is the README's, exactly."""
    binary = build(tmp_path)
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = [ln for ln in ran.stdout.splitlines() if ln.startswith("LINE2: ")]
    assert len(lines) == 1, ran.stdout
    assert lines[0] == "LINE2: " + EXAMPLE_LINE2, lines[0]
    assert len(EXAMPLE_LINE2) <= 400


def test_plug_in_counts_nanoseconds_not_ticks() -> None:
    """stats.h wants nanoseconds; mach_absolute_time() counts ticks, 18.5 ns on the Pi 5."""
    source = (STATS_INC / "DtvMetalDevice.m").read_text()
    calls = re.findall(
        r"\brw_stats_(?:run|hash|compile|copy_in|copy_out|draw|setup|finish|texture|away)\([^;]*;",
        source,
    )
    assert len(calls) == 13, calls
    for call in calls:
        assert (
            "rw_stats_ns_since(" in call
            or "rw_stats_ns_between(" in call
            or "tb.numer / tb.denom" in call
        ), call
    # the between helper itself converts ticks to nanoseconds, as ns_since does
    helper = re.search(
        r"rw_stats_ns_between\(uint64_t t0, uint64_t t1\)\n\{(.*?)\n\}", source, re.DOTALL
    )
    assert helper is not None, "rw_stats_ns_between not found"
    assert "tb.numer / tb.denom" in helper.group(1), helper.group(1)
