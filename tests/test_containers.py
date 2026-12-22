# SPDX-License-Identifier: MIT
"""The host test of tools/guest-update/containers.sh, on made-up homes.

Apple's programs written down as "invalid" become "platform", every other owner stays, the rest
of the record and the file's mode stay, and a second run changes nothing."""

import json
import os
import plistlib
import shutil
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "guest-update" / "containers.sh"
RECORD = ".com.apple.containermanagerd.metadata.plist"

pytestmark = pytest.mark.skipif(shutil.which("plutil") is None, reason="plutil is a macOS tool")


def owners(*entries: tuple[str, str]) -> str:
    return json.dumps(
        [{"validationCategory": c, "signingIdentifier": i} for c, i in entries],
        separators=(",", ":"),
    )


def make(home: Path, name: str, info: dict) -> Path:
    path = home / "Library" / "Containers" / name / RECORD
    path.parent.mkdir(parents=True)
    path.write_bytes(
        plistlib.dumps(
            {"MCMMetadataIdentifier": name, "MCMMetadataInfo": info}, fmt=plistlib.FMT_BINARY
        )
    )
    path.chmod(0o600)
    return path


def run(*homes: Path) -> str:
    env = dict(os.environ, CONTAINERS_TEST="1")
    done = subprocess.run(
        ["sh", str(SCRIPT), *map(str, homes)], env=env, capture_output=True, text=True, check=True
    )
    return done.stdout.strip()


def test_owners(tmp_path: Path) -> None:
    home = tmp_path / "some one"
    weather = make(
        home,
        "com.apple.weather",
        {"Owners": owners(("invalid", "com.apple.weather")), "Data": b"\0x"},
    )
    both = make(home, "both", {"Owners": owners(("invalid", "com.apple.a"), ("invalid", "org.b"))})
    turned = make(
        home,
        "com.apple.geod",
        {"Owners": '[{"signingIdentifier":"com.apple.geod","validationCategory":"invalid"}]'},
    )
    others = {
        "org.turned": {
            "Owners": '[{"signingIdentifier":"org.turned","validationCategory":"invalid"}]'
        },
        "org.example": {"Owners": owners(("invalid", "org.example"))},
        "org.com.apple.fake": {"Owners": owners(("invalid", "org.com.apple.fake"))},
        "comXapple": {"Owners": owners(("invalid", "comXapple.y"))},
        "com.apple.good": {"Owners": owners(("platform", "com.apple.good"))},
        "com.apple.none": {"Other": 1},
    }
    kept = {name: make(home, name, info) for name, info in others.items()}
    before = {name: path.read_bytes() for name, path in kept.items()}
    inode = weather.stat().st_ino

    assert run(home) == "containers: 9 containers, 3 corrected, 0 failed"
    record = plistlib.loads(weather.read_bytes())
    assert record["MCMMetadataInfo"] == {
        "Owners": owners(("platform", "com.apple.weather")),
        "Data": b"\0x",
    }
    assert record["MCMMetadataIdentifier"] == "com.apple.weather"
    assert plistlib.loads(both.read_bytes())["MCMMetadataInfo"]["Owners"] == owners(
        ("platform", "com.apple.a"), ("invalid", "org.b")
    )
    assert (
        plistlib.loads(turned.read_bytes())["MCMMetadataInfo"]["Owners"]
        == '[{"signingIdentifier":"com.apple.geod","validationCategory":"platform"}]'
    )
    assert (weather.stat().st_ino, weather.stat().st_mode & 0o777) == (inode, 0o600)
    assert {name: path.read_bytes() for name, path in kept.items()} == before
    assert run(home) == "containers: 9 containers, 0 corrected, 0 failed"


def test_never_on_a_mac(tmp_path: Path) -> None:
    if Path("/usr/local/libexec/dtv").exists():
        pytest.skip("this is one of our guests")
    path = make(tmp_path, "com.apple.weather", {"Owners": owners(("invalid", "com.apple.weather"))})
    before = path.read_bytes()
    env = {k: v for k, v in os.environ.items() if k != "CONTAINERS_TEST"}
    done = subprocess.run(
        ["sh", str(SCRIPT), str(tmp_path)], env=env, capture_output=True, text=True, check=False
    )
    assert done.returncode == 1 and "nothing done" in done.stdout and path.read_bytes() == before
