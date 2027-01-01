"""The mark of a download stays on the Mac: launchd refuses a job whose file has it.

And a disk that somebody ejects meanwhile does not stop an installation, nor does another disk of
ours on the Mac give its UUIDs to the new one.
"""

from __future__ import annotations

import plistlib
import subprocess
import sys
from pathlib import Path

import pytest

from tools.installer import diskimage
from tools.installer.apfs import Inode
from tools.installer.common import InstallError
from tools.installer.filetree import QUARANTINE, Tree

macos = pytest.mark.skipif(sys.platform != "darwin", reason="extended attributes of macOS")
MARK = "0083;00000000;Safari;"


def marks(path: Path) -> list[str]:
    return subprocess.run(
        ["xattr", path], capture_output=True, text=True, check=True
    ).stdout.split()


@pytest.fixture
def downloaded(tmp_path: Path) -> Path:
    folder = tmp_path / "kit"
    folder.mkdir()
    (folder / "job.plist").write_bytes(b"<plist/>")
    subprocess.run(["xattr", "-w", QUARANTINE, MARK, folder / "job.plist"], check=True)
    subprocess.run(["xattr", "-w", "org.example.kept", "yes", folder / "job.plist"], check=True)
    assert QUARANTINE in marks(folder / "job.plist")
    return folder


@macos
def test_a_file_of_a_downloaded_kit_loses_its_mark(downloaded: Path, tmp_path: Path) -> None:
    tree = Tree(tmp_path / "data")
    tree.add_file("/Library/LaunchDaemons/job.plist", downloaded / "job.plist")
    written = tmp_path / "data/Library/LaunchDaemons/job.plist"
    assert written.read_bytes() == b"<plist/>"
    assert QUARANTINE not in marks(written)
    assert QUARANTINE in marks(downloaded / "job.plist")  # the source is left as it is


@macos
def test_so_does_a_file_of_a_whole_tree(downloaded: Path, tmp_path: Path) -> None:
    tree = Tree(tmp_path / "data")
    tree.copy_from(downloaded, lambda number: Inode(0, 0, 0o100644, 0))
    found = marks(tmp_path / "data/job.plist")
    assert QUARANTINE not in found
    assert "org.example.kept" in found


def test_a_disk_on_its_way_out_is_passed_over(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    ours = {
        "ContainerReference": "disk13",
        "PhysicalStores": [{"DeviceIdentifier": "disk11s3"}],
    }
    listed = plistlib.dumps({"Containers": [{"ContainerReference": "disk9"}, ours]})
    monkeypatch.setattr(diskimage, "run", lambda command, what: listed)
    image = diskimage.Attached(tmp_path / "disk.img")
    image.whole = "disk11"
    assert image.container() == "disk13"


def test_the_uuid_of_a_volume_is_the_volumes_own(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """A twin on the Mac: both containers have the UUID of Apple's image; the list mixes them."""
    volume = {"DeviceIdentifier": "disk13s2", "Name": "Data", "APFSVolumeUUID": "THE-TWIN-S"}
    ours = {
        "ContainerReference": "disk13",
        "PhysicalStores": [{"DeviceIdentifier": "disk11s3"}],
        "Volumes": [volume],
    }

    def said(command: list[str], what: str) -> bytes:
        if command[1] == "info":
            assert command[-1] == "disk13s2"
            return plistlib.dumps({"VolumeUUID": "its-own"})
        return plistlib.dumps({"Containers": [ours]})

    monkeypatch.setattr(diskimage, "run", said)
    image = diskimage.Attached(tmp_path / "disk.img")
    image.whole = "disk11"
    assert image.volume_uuid("Data") == "ITS-OWN"


def test_a_busy_mac_is_asked_again(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    """Just after an image is attached, ``diskutil`` may not have its container, then no list."""
    other = {"ContainerReference": "disk9", "PhysicalStores": [{"DeviceIdentifier": "disk0s2"}]}
    ours = {
        "ContainerReference": "disk13",
        "PhysicalStores": [{"DeviceIdentifier": "disk11s3"}],
        "Volumes": [{"DeviceIdentifier": "disk13s2", "Name": "Data"}],
    }
    answers = [
        {"Containers": [other]},  # not there yet
        {"Containers": [other, ours]},
        {"Error": True, "ErrorMessage": "disk13 is not an APFS Container"},  # known, not listed
        {"Containers": [ours]},
    ]
    waits: list[float] = []
    monkeypatch.setattr(diskimage, "run", lambda *_a, **_k: plistlib.dumps(answers.pop(0)))
    monkeypatch.setattr(diskimage.time, "sleep", waits.append)
    image = diskimage.Attached(tmp_path / "disk.img")
    image.whole = "disk11"
    assert image.volume("Data") == "disk13s2"
    assert not answers and len(waits) == 2


def test_a_mac_that_never_lists_the_image_ends_with_a_reason(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(diskimage, "run", lambda *_a, **_k: plistlib.dumps({"Error": True}))
    monkeypatch.setattr(diskimage.time, "sleep", lambda _seconds: None)
    image = diskimage.Attached(tmp_path / "disk.img")
    image.whole = "disk11"
    with pytest.raises(InstallError, match="0 APFS containers"):
        image.volume("Data")
