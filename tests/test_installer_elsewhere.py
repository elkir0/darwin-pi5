"""The command line of the installer on a computer that is not a Mac: the glue between the drives,
the restore image and the volumes, whose own tests are beside this one."""

from __future__ import annotations

import os
import sys
import urllib.request
from pathlib import Path

import pytest

from tools.installer import cli, drives, hosts, radio, rootfs, settings, verify
from tools.installer.common import EXIT_REFUSED, InstallError, make_room
from tools.rootimage import gptdisk

STICK = drives.Drive("sdb", "Stick", 64 * 10**9, "USB", "place", ())


class Here:
    """A computer with one drive."""

    def __init__(self, *, admin: bool) -> None:
        self.admin, self.ejected = admin, []

    def list_drives(self, needed: int = 0) -> list[drives.Drive]:
        return [STICK]

    def is_admin(self) -> bool:
        return self.admin

    def how_to_be_admin(self) -> str:
        return "be an administrator"

    def missing_tools(self) -> list[str]:
        return []

    def eject(self, device: str, **_more: object) -> None:
        self.ejected.append(device)


def _write(monkeypatch: pytest.MonkeyPatch, tmp_path: Path, system: str, *, admin: bool):
    here, done = Here(admin=admin), []
    monkeypatch.setattr("sys.platform", system)
    monkeypatch.setattr(hosts, "host", lambda *_: here)
    monkeypatch.setattr(verify, "check_image", lambda *_: None)
    monkeypatch.setattr(drives, "write_as_root", lambda *a, **_: done.append(("direct", *a)))
    monkeypatch.setattr("os.spawnvp", lambda _m, _f, words: done.append(words) or 0, raising=False)
    image = tmp_path / "disk.img"
    image.write_bytes(b"x")
    arguments = ["write", str(image), "--drive", "sdb", "--confirm-name", "Stick"]
    return here, done, cli.main(arguments)


def test_linux_asks_sudo_and_names_the_drive_by_its_fingerprint(monkeypatch, tmp_path) -> None:
    here, done, code = _write(monkeypatch, tmp_path, "linux", admin=False)
    assert code == 0 and here.ejected == ["sdb"]
    ((sudo, *words),) = done
    assert sudo == "sudo" and words[-3:] == ["sdb", "--fingerprint", STICK.fingerprint]


@pytest.mark.parametrize("system", ["linux", "win32"])
def test_an_administrator_writes_directly(monkeypatch, tmp_path, system: str) -> None:
    here, done, code = _write(monkeypatch, tmp_path, system, admin=True)
    assert code == 0 and here.ejected == ["sdb"]
    assert [entry[0] for entry in done] == ["direct"] and done[0][2:] == ("sdb", STICK.fingerprint)


def test_windows_without_an_administrator_writes_nothing(monkeypatch, tmp_path, capsys) -> None:
    here, done, code = _write(monkeypatch, tmp_path, "win32", admin=False)
    assert code == EXIT_REFUSED and not done and not here.ejected
    assert "be an administrator" in capsys.readouterr().err


def test_apples_fsck_is_not_asked_for_elsewhere(monkeypatch, tmp_path) -> None:
    monkeypatch.setattr("sys.platform", "linux")
    said: list[str] = []
    verify.check_with_apple(tmp_path / "none.img", said.append)
    assert "only on a Mac" in said[0]


@pytest.mark.parametrize(
    ("given", "expected"),
    [("fr_FR.UTF-8", "fr-FR"), ("de_CH", "de-CH"), ("C", "en-US"), ("C.UTF-8", "en-US")],
)
def test_the_language_of_linux(monkeypatch, given: str, expected: str) -> None:
    monkeypatch.setattr("sys.platform", "linux")
    monkeypatch.setenv("LANG", given)
    assert settings.mac_language() == expected


def test_the_radio_without_curl(monkeypatch, tmp_path) -> None:
    source = tmp_path / "there"
    source.write_bytes(b"firmware!")
    entry = radio.Firmware("a.bin", 9, "", source.as_uri())
    radio._fetch_by_python(entry, tmp_path / "part")
    assert (tmp_path / "part").read_bytes() == b"firmware!"
    with pytest.raises(InstallError, match="larger than 8"):
        radio._fetch_by_python(radio.Firmware("a", 8, "", source.as_uri()), tmp_path / "other")
    assert not (tmp_path / "other").exists()

    def broken(*_a: object, **_k: object) -> None:
        raise urllib.request.URLError("no route")

    monkeypatch.setattr(urllib.request, "urlopen", broken)
    with pytest.raises(InstallError, match="no route"):
        radio._fetch_by_python(entry, tmp_path / "third")


def test_without_pread_the_place_is_moved(monkeypatch, tmp_path) -> None:
    monkeypatch.delattr("os.pread", raising=False)  # Windows has none
    monkeypatch.delattr("os.pwrite", raising=False)
    path = tmp_path / "file"
    with path.open("w+b") as handle:
        make_room(handle, 100)
        gptdisk._pwrite_all(handle.fileno(), b"abc", 50)
        assert gptdisk._pread_exact(handle.fileno(), 5, 49) == b"\0abc\0"
    assert path.stat().st_size == 100


def on_the_disk(path: Path) -> int:
    """The bytes that a file takes on the disk, its holes left out."""
    if sys.platform != "win32":
        return path.stat().st_blocks * 512
    import ctypes

    size = ctypes.WinDLL("kernel32").GetCompressedFileSizeW
    size.restype, high = ctypes.c_uint32, ctypes.c_uint32()
    low = size(str(path), ctypes.byref(high))
    return (high.value << 32) + low


def test_room_is_made_without_writing_it(tmp_path: Path) -> None:
    """60 GB in no time and no place, and what was there stays: on a real Windows, ``truncate``
    wrote them all, and a disk image took its whole size."""
    path = tmp_path / "file"
    with path.open("w+b") as handle:
        handle.write(b"abc")
        make_room(handle, 60 << 30)
        assert handle.tell() == 3
        handle.seek(50 << 30)
        handle.write(b"far")
        make_room(handle, 58 << 30)
    with path.open("rb") as handle:
        assert handle.read(4) == b"abc\0"
        handle.seek(50 << 30)
        assert handle.read(4) == b"far\0"
    assert path.stat().st_size == 58 << 30
    assert on_the_disk(path) < 1 << 28


@pytest.mark.skipif(not hasattr(os, "pread"), reason="no os.pread: this is not a Unix")
@pytest.mark.parametrize("stops", ["never", "at once", "midway", "refused"])
def test_the_copy_of_linux_and_what_it_leaves(monkeypatch, tmp_path, stops: str) -> None:
    """``os.copy_file_range`` as Linux has it (this Mac has none): the order of its arguments, a
    short count, and a file system that refuses."""
    content = bytes(range(256)) * 300
    source, target = tmp_path / "source", tmp_path / "target"
    source.write_bytes(content)
    calls: list[int] = []

    def linux(src: int, dst: int, count: int, offset_src: int, offset_dst: int) -> int:
        calls.append(count)
        if stops == "refused" or (stops == "midway" and len(calls) > 2):
            raise OSError(18, "Invalid cross-device link")
        if stops == "at once":
            return 0
        piece = os.pread(src, min(count, 7000), offset_src)
        return os.pwrite(dst, piece, offset_dst)

    monkeypatch.setattr("os.copy_file_range", linux, raising=False)
    with source.open("rb") as reader, target.open("w+b") as writer:
        make_room(writer, len(content))
        rootfs._copy_range(reader, writer, 4096, 50000)
    expected = bytes(4096) + content[4096:54096] + bytes(len(content) - 54096)
    assert target.read_bytes() == expected and calls
