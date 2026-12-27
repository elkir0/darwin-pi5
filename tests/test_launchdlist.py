"""Tests for tools.launchdlist: extending launchd's RemovableServices list at fixed length."""

from __future__ import annotations

import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tools import launchdlist

ROOT = Path(__file__).resolve().parents[1]
SERVICES = ROOT / "tools" / "guest-update" / "services.tsv"


def fake_rootless_plist() -> tuple[bytes, list[str]]:
    """A synthetic 3,445-byte XML plist with 62 plausible labels (never Apple's file)."""
    names = [f"org.demo.job.{index:02d}" for index in range(1, 63)]

    def render(entries: list[str]) -> bytes:
        lines = [
            '<?xml version="1.0" encoding="UTF-8"?>',
            '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN"'
            ' "http://www.apple.com/DTDs/PropertyList-1.0.dtd">',
            '<plist version="1.0">',
            "<dict>",
            "    <key>RemovableServices</key>",
            "    <dict>",
        ]
        for name in entries:
            lines.append(f"        <key>{name}</key>")
            lines.append("        <true/>")
        lines.extend(["    </dict>", "</dict>", "</plist>", ""])
        return "\n".join(lines).encode("utf-8")

    diff = 3445 - len(render(names))
    assert diff >= 0
    for index in range(diff):
        names[index % len(names)] += "d"
    xml = render(names)
    assert len(xml) == 3445
    assert len(names) == 62
    return xml, names


def test_extend_preserves_length_entries_and_parses(tmp_path: Path) -> None:
    apples, base_labels = fake_rootless_plist()
    ours = launchdlist.labels(SERVICES.read_text(encoding="utf-8"))
    assert len(ours) > 30

    made = launchdlist.extend(apples, ours)
    assert len(made) == len(apples) == 3445
    assert made.startswith(b"bplist00")

    parsed = plistlib.loads(made)
    removable = parsed["RemovableServices"]
    assert set(removable) == set(base_labels) | set(ours)
    assert all(value is True for value in removable.values())

    if sys.platform == "darwin" and shutil.which("plutil"):
        out = tmp_path / "launchd-list.plist"
        out.write_bytes(made)
        lint = subprocess.run(["plutil", "-lint", str(out)], capture_output=True, text=True)
        assert lint.returncode == 0, lint.stdout + lint.stderr


def test_extend_refuses_when_there_is_no_room() -> None:
    tiny = plistlib.dumps({"RemovableServices": {"org.demo.one": True}}, fmt=plistlib.FMT_BINARY)
    with pytest.raises(ValueError, match="bytes"):
        launchdlist.extend(tiny, [f"org.demo.extra.{index:03d}" for index in range(50)])


@pytest.mark.parametrize(
    "payload",
    [
        plistlib.dumps(["org.demo.a"], fmt=plistlib.FMT_XML),
        plistlib.dumps({"OtherKey": {"org.demo.a": True}}, fmt=plistlib.FMT_XML),
        plistlib.dumps({"RemovableServices": ["org.demo.a"]}, fmt=plistlib.FMT_XML),
        plistlib.dumps({"RemovableServices": {"org.demo.a": False}}, fmt=plistlib.FMT_XML),
        plistlib.dumps({"RemovableServices": {"org.demo.a": "yes"}}, fmt=plistlib.FMT_XML),
        b"not a plist at all",
    ],
)
def test_extend_refuses_another_form(payload: bytes) -> None:
    with pytest.raises(ValueError):
        launchdlist.extend(payload, ["org.demo.added"])


@pytest.mark.parametrize(
    "text",
    [
        "",
        "# comment only\n",
        "group\trest\tsystem\n",
        "group\trest\tsystem\torg.demo.one\textra\n",
        "   \n",
    ],
)
def test_labels_refuses_bad_services_tsv(text: str) -> None:
    with pytest.raises(ValueError, match="four columns"):
        launchdlist.labels(text)


def test_cli_exit_codes(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    apples, base_labels = fake_rootless_plist()
    source = tmp_path / "apples.plist"
    source.write_bytes(apples)
    out = tmp_path / "out.plist"

    assert launchdlist.main([str(source), str(out)]) == 0
    assert out.stat().st_size == 3445
    assert "3445 bytes" in capsys.readouterr().out
    ours = launchdlist.labels(SERVICES.read_text(encoding="utf-8"))
    assert set(plistlib.loads(out.read_bytes())["RemovableServices"]) == set(base_labels) | set(
        ours
    )

    # Custom --services file
    custom = tmp_path / "services.tsv"
    custom.write_text("# header\ngroup\trest\tsystem\torg.demo.custom\n", encoding="utf-8")
    out2 = tmp_path / "out2.plist"
    assert launchdlist.main([str(source), str(out2), "--services", str(custom)]) == 0
    assert "org.demo.custom" in plistlib.loads(out2.read_bytes())["RemovableServices"]

    # Missing input file -> exit 1
    assert launchdlist.main([str(tmp_path / "missing.plist"), str(out)]) == 1
    assert "launchdlist:" in capsys.readouterr().err

    # Bad services.tsv -> exit 1
    bad_tsv = tmp_path / "bad.tsv"
    bad_tsv.write_text("only\ttwo\n", encoding="utf-8")
    assert launchdlist.main([str(source), str(out), "--services", str(bad_tsv)]) == 1
    assert "four columns" in capsys.readouterr().err

    # Input plist of another form -> exit 1
    wrong = tmp_path / "wrong.plist"
    wrong.write_bytes(plistlib.dumps({"Wrong": True}, fmt=plistlib.FMT_XML))
    assert launchdlist.main([str(wrong), str(out)]) == 1
    assert "RemovableServices" in capsys.readouterr().err
