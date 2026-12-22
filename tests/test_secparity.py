"""Tests for tools/bench/secparity: compare.py on small texts, and the whole bench on a Mac.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import importlib.util
import platform
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
BENCH = ROOT / "tools" / "bench" / "secparity"

_spec = importlib.util.spec_from_file_location("secparity_compare", BENCH / "compare.py")
assert _spec.loader is not None
compare = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(compare)


def _write(tmp_path: Path, name: str, text: str) -> str:
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return str(path)


def test_compare_equal(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    ref = _write(tmp_path, "ref.txt", "SEC sip enabled\nSEC wx-adhoc allowed\nSEC end 2\n")
    new = _write(tmp_path, "new.txt", "SEC sip enabled\nSEC wx-adhoc allowed\nSEC end 2\n")
    assert compare.main([ref, new]) == 0
    out = capsys.readouterr().out
    assert "3 equal, 0 different, 0 missing" in out
    assert "different:" not in out
    assert "missing:" not in out


def test_compare_different(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    ref = _write(tmp_path, "ref.txt", "SEC sip enabled\nSEC end 1\n")
    new = _write(tmp_path, "new.txt", "SEC sip disabled\nSEC end 1\n")
    assert compare.main([ref, new]) == 1
    out = capsys.readouterr().out
    assert "different:" in out
    assert "sip" in out
    assert "enabled" in out
    assert "disabled" in out
    assert "1 equal, 1 different, 0 missing" in out


def test_compare_missing(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    ref = _write(tmp_path, "ref.txt", "SEC sip enabled\nSEC wx-adhoc allowed\nSEC end 2\n")
    new = _write(tmp_path, "new.txt", "SEC sip enabled\nSEC end 2\n")
    assert compare.main([ref, new]) == 1
    out = capsys.readouterr().out
    assert "missing:" in out
    assert "wx-adhoc" in out
    assert "2 equal, 0 different, 1 missing" in out


def test_compare_noisy_log(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    # SEC records inside other log text, with \r, tabs and prefixes on the line.
    ref = _write(
        tmp_path,
        "ref.txt",
        "some log line without records\n"
        "2026-12-11T10:00:00.123 SEC sip enabled\r\n"
        "\tSEC wx-adhoc allowed\n"
        "PREFIXSEC kerntask denied\rSEC end 3\n"
        "no sec record here\n",
    )
    new = _write(
        tmp_path,
        "new.txt",
        "SEC sip enabled\nSEC wx-adhoc allowed\nSEC kerntask denied\nSEC end 3\n",
    )
    assert compare.main([ref, new]) == 0
    out = capsys.readouterr().out
    assert "4 equal, 0 different, 0 missing" in out


def test_compare_allow_list(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    ref = _write(tmp_path, "ref.txt", "SEC sip enabled\nSEC wx-adhoc allowed\nSEC end 2\n")
    new = _write(tmp_path, "new.txt", "SEC sip disabled\nSEC end 2\n")
    allow = _write(tmp_path, "allow.txt", "sip\n# checks that may differ\n\nwx-adhoc\n")
    assert compare.main([ref, new, "--allow", allow]) == 0
    out = capsys.readouterr().out
    # The differences are still reported and counted; only the exit status changes.
    assert "1 equal, 1 different, 1 missing" in out
    assert out.count("(allowed)") == 2


def test_compare_allow_list_does_not_excuse_others(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ref = _write(tmp_path, "ref.txt", "SEC sip enabled\nSEC wx-adhoc allowed\nSEC end 2\n")
    new = _write(tmp_path, "new.txt", "SEC sip disabled\nSEC end 2\n")
    allow = _write(tmp_path, "allow.txt", "sip\n")
    assert compare.main([ref, new, "--allow", allow]) == 1
    out = capsys.readouterr().out
    assert "1 equal, 1 different, 1 missing" in out


def _on_mac_arm64_with_xcrun() -> bool:
    return (
        sys.platform == "darwin"
        and platform.machine() == "arm64"
        and shutil.which("xcrun") is not None
    )


@pytest.mark.skipif(
    not _on_mac_arm64_with_xcrun(), reason="needs macOS on arm64 with xcrun (the bench Mac)"
)
def test_bench_on_mac(tmp_path: Path) -> None:
    """Build and run the bench once; assert only what every Mac with SIP gives."""
    out_dir = tmp_path / "b"
    build = subprocess.run(
        ["sh", str(BENCH / "build.sh"), str(out_dir)],
        capture_output=True,
        text=True,
        timeout=120,
    )
    if build.returncode != 0:
        said = (build.stderr or build.stdout).strip()[-600:]
        # The bench asks questions about macOS 27; an older Mac's tools may not build it.
        if int(platform.mac_ver()[0].split(".")[0]) < 27:
            pytest.skip(f"the bench does not build on macOS {platform.mac_ver()[0]}: {said}")
        pytest.fail(said)
    run = subprocess.run(
        ["sh", str(BENCH / "secparity.sh"), str(out_dir)],
        check=True,
        capture_output=True,
        text=True,
        timeout=60,
    )
    secs = compare.parse_sec_lines(run.stdout)
    assert secs.get("run-adhoc") == "hello"
    assert secs.get("run-unsigned") == "signal 9"
    assert secs.get("system-write") == "denied"
    assert secs.get("dyld-insert-platform") == "ignored"
    assert secs.get("tfp-launchd") == "denied"
    assert secs.get("kerntask") == "denied"
    assert secs.get("sbx-read", "").startswith("denied")
    # The end line counts the check lines, and every check emitted exactly one line.
    assert secs.get("end", "").isdigit()
    assert int(secs["end"]) == len(secs) - 1
