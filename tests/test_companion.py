"""Tests for Pi Companion: catalogue, launchd job plist, and Swift Core host tests."""

from __future__ import annotations

import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
CATALOGUE = ROOT / "tools" / "guest-update" / "services.tsv"
JOB_PLIST = ROOT / "tools" / "companion" / "org.darwin-pi5.companion.plist"
CORE_DIR = ROOT / "tools" / "companion" / "Sources" / "Core"
HOST_TEST = ROOT / "tests" / "companion_host.swift"

GROUP_RE = re.compile(r"^[a-z]+$")
LABEL_RE = re.compile(r"^com\.apple\.[A-Za-z0-9._-]+$")
KINDS = {"rest", "quiet", "keep"}
DOMAINS = {"system", "user"}


def test_services_tsv_is_well_formed_and_kinds_are_right() -> None:
    lines = CATALOGUE.read_text(encoding="utf-8").splitlines()
    group_kinds: dict[str, str] = {}
    group_labels: dict[str, list[str]] = {}
    seen_labels: set[str] = set()

    for line_no, raw in enumerate(lines, start=1):
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        fields = raw.split("\t")
        assert len(fields) == 4, f"line {line_no}: expected 4 fields, got {len(fields)}"
        group, kind, domain, label = fields
        assert GROUP_RE.match(group), f"line {line_no}: invalid group {group!r}"
        assert kind in KINDS, f"line {line_no}: invalid kind {kind!r}"
        assert domain in DOMAINS, f"line {line_no}: invalid domain {domain!r}"
        assert LABEL_RE.match(label), f"line {line_no}: invalid label {label!r}"
        assert label not in seen_labels, f"line {line_no}: duplicate label {label!r}"
        seen_labels.add(label)

        if group in group_kinds:
            assert group_kinds[group] == kind, f"line {line_no}: mixed kinds in group {group!r}"
        else:
            group_kinds[group] = kind
        group_labels.setdefault(group, []).append(label)

    assert len(seen_labels) > 30
    assert group_kinds["protected"] == "quiet"
    assert set(group_labels["protected"]) == {"com.apple.fairplayd", "com.apple.lskdd"}
    assert group_kinds["spotlight"] == "keep"
    assert group_labels["spotlight"] == ["com.apple.campo"]
    rest_groups = [group for group, kind in group_kinds.items() if kind == "rest"]
    assert len(rest_groups) == 9
    assert set(group_kinds) == set(rest_groups) | {"protected", "spotlight"}


def test_helper_job_plist_is_valid() -> None:
    raw = JOB_PLIST.read_bytes()
    doc = plistlib.loads(raw)
    assert doc["Label"] == "org.darwin-pi5.companion"
    assert doc["MachServices"] == {"org.darwin-pi5.companion": True}
    assert doc["ProgramArguments"] == ["/usr/local/libexec/dtv/dtv-companion-helper"]
    assert doc["RunAtLoad"] is True

    plutil = shutil.which("plutil")
    if plutil is not None:
        lint = subprocess.run(
            [plutil, "-lint", str(JOB_PLIST)],
            capture_output=True,
            text=True,
            check=False,
        )
        assert lint.returncode == 0, lint.stdout + lint.stderr


def _swiftc() -> list[str] | None:
    if sys.platform != "darwin":
        return None
    if shutil.which("xcrun") is not None:
        probe = subprocess.run(
            ["xcrun", "--find", "swiftc"],
            capture_output=True,
            text=True,
            check=False,
        )
        if probe.returncode == 0:
            return ["xcrun", "swiftc"]
    if shutil.which("swiftc") is not None:
        return ["swiftc"]
    return None


def test_companion_core_swift_host_suite(tmp_path: Path) -> None:
    compiler = _swiftc()
    if compiler is None:
        pytest.skip("swiftc is not available on this host")

    core_files = sorted(CORE_DIR.glob("*.swift"))
    assert core_files, "Core Swift files are missing"
    binary = tmp_path / "companion_host"
    build = subprocess.run(
        [
            *compiler,
            "-O",
            "-parse-as-library",
            *(str(path) for path in core_files),
            str(HOST_TEST),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert build.returncode == 0, build.stderr
    assert build.stderr == "", f"unexpected compiler warnings:\n{build.stderr}"

    run = subprocess.run(
        [str(binary), str(CATALOGUE)],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert "all tests passed" in run.stdout
