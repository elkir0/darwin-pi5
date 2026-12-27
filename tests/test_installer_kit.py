"""The factory: the two refusals, the closed list, the same bytes twice."""

from __future__ import annotations

import io
import json
import plistlib
import struct
import tarfile
import zipfile
from pathlib import Path

import pytest

from tests.installer_fakes import MH_FILESET, info_plist, mach_o, signature
from tools.installer import kit as factory
from tools.installer.__main__ import main
from tools.installer.common import InstallError
from tools.installer.kitlist import BINARIES, INPUTS
from tools.installer.refuse import (
    DATA,
    MACHO,
    TEXT,
    Subject,
    apple_problems,
    personal_problems,
)

OURS = signature("org.darwin-pi5.test")


def apple(content: bytes, kind: str = DATA, path: str = "file") -> str:
    return "\n".join(apple_problems(Subject(path, kind, content)))


def personal(content: bytes, *words: str, path: str = "file", allowed: str = "") -> str:
    subject = Subject(path, DATA, content, frozenset({allowed} - {""}))
    return "\n".join(personal_problems(subject, words))


# ---- Apple's files ----


@pytest.mark.parametrize(
    ("content", "expected"),
    [
        (b"AEA1" + bytes(64), "Encrypted Archive"),
        (b"\x30\x20\x16\x04IM4P\x16\x04krnl" + bytes(16), "Image4 object (IM4P)"),
        (b"some data \x16\x04IMG4 more", "Image4 object (IMG4)"),
        (bytes(1024) + b"koly" + bytes(508), "disk image"),
        (bytes(32) + b"NXSB" + bytes(64), "APFS container"),
        (bytes(1024) + b"HX\x00\x05" + bytes(64), "HFSX"),
        (b"dyld_v1  arm64e\0" + bytes(64), "dyld shared cache"),
        (b"bvx2" + bytes(64), "LZFSE"),
        (b"pbzx" + bytes(64), "pbzx"),
    ],
)
def test_the_containers_of_apple_are_refused(content: bytes, expected: str) -> None:
    assert expected in apple(content)


def test_our_programs_pass() -> None:
    assert apple(mach_o(signed=OURS), MACHO) == ""
    assert apple(mach_o(), MACHO) == ""  # the kernel and the kext are not signed


@pytest.mark.parametrize(
    ("signed", "expected"),
    [
        (signature("com.apple.ls"), "identifier is Apple's: com.apple.ls"),
        (signature("ls", platform=26), "Apple's platform (26)"),
        (signature("tool", team="59GAB85EFG"), "signed by the team 59GAB85EFG"),
        (signature("tool", certificate=b"\x30\x82" + bytes(64)), "signed with a certificate"),
        (b"\0" * 32, "cannot be read"),
    ],
)
def test_a_program_that_another_signed_is_refused(signed: bytes, expected: str) -> None:
    assert expected in apple(mach_o(signed=signed), MACHO)


def test_a_mach_o_that_the_list_does_not_name_is_refused() -> None:
    assert "does not name as ours" in apple(mach_o(signed=OURS), DATA)
    assert "does not name as ours" in apple(mach_o(signed=OURS), TEXT)
    assert "inside another file, at byte 100" in apple(bytes(100) + mach_o(signed=OURS))
    assert "not a Mach-O" in apple(b"#!/bin/sh\n", MACHO)


def test_a_kernel_with_kexts_a_collection_and_a_system_library_are_refused() -> None:
    assert "kexts already in it" in apple(mach_o(prelinked=True), MACHO)
    assert "kernel collection" in apple(mach_o(kind=MH_FILESET), MACHO)
    assert "/usr/lib/libz.dylib" in apple(mach_o(install_name="/usr/lib/libz.dylib"), MACHO)
    assert apple(mach_o(install_name="/usr/local/lib/libdtv.dylib"), MACHO) == ""
    assert "universal" in apple(b"\xca\xfe\xba\xbe\0\0\0\x02" + bytes(64), MACHO)


def test_a_bundle_identifier_of_apple_is_refused() -> None:
    assert "com.apple.Safari" in apple(info_plist("com.apple.Safari"), TEXT)
    binary = plistlib.dumps({"Label": "com.apple.notifyd"}, fmt=plistlib.FMT_BINARY)
    assert "com.apple.notifyd" in apple(binary)
    assert apple(info_plist("com.darwintv.metal"), TEXT) == ""


def test_an_archive_is_opened() -> None:
    packed = io.BytesIO()
    with tarfile.open(fileobj=packed, mode="w:gz") as archive:
        content = mach_o(signed=signature("com.apple.ls"))
        info = tarfile.TarInfo("bin/ls")
        info.size = len(content)
        archive.addfile(info, io.BytesIO(content))
    outer = io.BytesIO()
    with zipfile.ZipFile(outer, "w") as archive:
        archive.writestr("update.tgz", packed.getvalue())
        archive.writestr("note.txt", "made in /Users/jane/src")
    assert "file!update.tgz!bin/ls: the signature's identifier" in apple(outer.getvalue())
    assert "file!note.txt: the home folder of a user: /Users/jane" in personal(outer.getvalue())
    assert "cannot be read" in apple(b"PK\x03\x04 not a zip")
    assert "not an archive" in apple(b"\x1f\x8b not a tar")


def test_binary_data_where_text_is_meant_is_refused() -> None:
    assert "binary data" in apple(b"text\0more", TEXT)


# ---- personal data ----


@pytest.mark.parametrize(
    ("content", "expected"),
    [
        (b"built in /Users/jane.doe/dev", "/Users/jane.doe"),
        (b"\0/home/jane/src/x.c\0", "/home/jane"),
        (b"mail jane@mail.example.fr now", "jane@mail.example.fr"),
        (b"http://192.168.1.20:8080/", "192.168.1.20"),
        (b"addr=10.0.0.7;", "10.0.0.7"),
        (b"via 172.20.1.1 dev", "172.20.1.1"),
        (b"-----BEGIN OPENSSH PRIVATE KEY-----", "a private key"),
        (b"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIabc jane", "SSH public key"),
    ],
)
def test_what_points_at_a_person_is_refused(content: bytes, expected: str) -> None:
    assert expected in personal(content)


@pytest.mark.parametrize(
    "content",
    [
        b"/Users/NAME and /Users/Shared/x",
        b"name@example.com, git@host",
        b"version 10.0.0, 1.10.0.0.7, 172.32.0.1, 192.169.0.1, 127.0.0.1",
        b"@property foo@2x.png",
        b"/Users/",
    ],
)
def test_what_only_looks_like_it_passes(content: bytes) -> None:
    assert personal(content) == ""


def test_the_name_of_who_builds_is_refused_as_a_word() -> None:
    assert "the word 'jane'" in personal(b"RELEASE; Jane:xnu-1", "jane")
    assert personal(b"janeiro", "jane") == ""
    assert "the word 'jane'" in personal(b"", "jane", path="guest/jane/x")


def test_the_address_in_a_licence_is_allowed_where_it_is_listed() -> None:
    notice = b"Copyright (c) 2024, A <a@writer.org>"
    assert "a@writer.org" in personal(notice)
    assert personal(notice, allowed="a@writer.org") == ""


# ---- the kit ----


@pytest.fixture
def lab(tmp_path: Path) -> Path:
    """Products of builds, as small as they can be, and the JSON file that says where they are."""
    places = {}
    for entry in INPUTS:
        place = tmp_path / "in" / entry.name
        for item in (item for item in BINARIES if item.source == entry.name):
            path = place / item.part if item.part else place
            if item.folder:
                for rel, content in (
                    ("Contents/Info.plist", info_plist("org.darwin-pi5.companion.app")),
                    ("Contents/_CodeSignature/CodeResources", info_plist("org.darwin-pi5.test")),
                    ("Contents/Resources/AppIcon.icns", b"icns\0\0\0\x08"),
                    (
                        "Contents/Resources/en.lproj/Localizable.strings",
                        b'"app" = "Pi Companion";\n',
                    ),
                ):
                    child = path / rel
                    child.parent.mkdir(parents=True, exist_ok=True)
                    child.write_bytes(content)
                continue
            path.parent.mkdir(parents=True, exist_ok=True)
            if item.kind == MACHO:
                path.write_bytes(mach_o(text=item.path.encode(), signed=OURS))
            elif item.part.endswith((".plist", "CodeResources")):
                path.write_bytes(info_plist("org.darwin-pi5.test"))
            else:
                path.write_bytes(b"content of " + item.path.encode())
        for ignored in entry.ignored:
            extra = place / ignored
            extra.parent.mkdir(parents=True, exist_ok=True)
            extra.write_bytes(info_plist("org.darwin-pi5.ignored"))
        places[entry.name] = str(place)
    inputs = tmp_path / "inputs.json"
    inputs.write_text(json.dumps(places))
    return inputs


def run_kit(lab: Path, out: Path, *more: str) -> int:
    return main(["kit", "--inputs", str(lab), "--out", str(out), "--version", "1.2", *more])


def test_two_runs_give_the_same_bytes_and_the_kit_checks(lab: Path, tmp_path: Path) -> None:
    assert run_kit(lab, tmp_path / "a") == run_kit(lab, tmp_path / "b") == 0
    first = tmp_path / "a" / "darwin-pi5-installer-1.2.zip"
    assert first.read_bytes() == (tmp_path / "b" / first.name).read_bytes()
    assert main(["check", str(first)]) == 0
    with zipfile.ZipFile(first) as archive:
        top = "darwin-pi5-installer-1.2"
        document = json.loads(archive.read(f"{top}/MANIFEST.json"))
        starter = archive.getinfo(f"{top}/darwin-pi5-install")
        names = set(archive.namelist())
    assert starter.external_attr >> 16 == 0o100755
    assert not document["partial"]
    assert {f"{top}/{entry['path']}" for entry in document["files"]} == names - {
        f"{top}/MANIFEST.json"
    }
    assert all(len(entry["sha256"]) == 64 and entry["licence"] for entry in document["files"])


def test_a_file_of_apple_slipped_in_an_input_is_refused(
    lab: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    target = Path(json.loads(lab.read_text())["display-keep"])
    target.write_bytes(mach_o(signed=signature("com.apple.ls", platform=26)))
    assert run_kit(lab, tmp_path / "out") == 5
    assert "identifier is Apple's: com.apple.ls" in capsys.readouterr().err
    assert not (tmp_path / "out").exists()


def test_a_personal_path_is_refused_then_scrubbed(
    lab: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    target = Path(json.loads(lab.read_text())["kext"])
    target.write_bytes(mach_o(text=b"\0/Users/jane/src/a.cpp\0"))
    assert run_kit(lab, tmp_path / "out") == 5
    assert "kernel/DtvGraphics: the home folder of a user: /Users/jane" in capsys.readouterr().err
    assert run_kit(lab, tmp_path / "out", "--scrub", "/Users/jane=/src") == 0
    with zipfile.ZipFile(next((tmp_path / "out").glob("*.zip"))) as archive:
        name = next(name for name in archive.namelist() if name.endswith("/DtvGraphics"))
        assert b"\0/src////////src/a.cpp\0" in archive.read(name)
        document = json.loads(archive.read("darwin-pi5-installer-1.2/MANIFEST.json"))
    changed = [entry["path"] for entry in document["files"] if entry.get("scrubbed")]
    assert changed == ["kernel/DtvGraphics"]


def test_a_file_that_the_list_does_not_have_is_refused(lab: Path, tmp_path: Path) -> None:
    bundle = Path(json.loads(lab.read_text())["metal"])
    (bundle / "Contents" / "extra.bin").write_bytes(b"x")
    assert run_kit(lab, tmp_path / "out") == 5


def test_companion_and_launchdlist_are_in_the_kit_and_checked(
    lab: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    companion = Path(json.loads(lab.read_text())["companion"])
    # A newly added file inside Pi Companion.app is picked up automatically.
    added = companion / "Pi Companion.app" / "Contents" / "Resources" / "de.lproj" / "Info.strings"
    added.parent.mkdir(parents=True, exist_ok=True)
    added.write_bytes(b'"app" = "Pi Companion";\n')

    assert run_kit(lab, tmp_path / "ok") == 0
    kit = tmp_path / "ok" / "darwin-pi5-installer-1.2.zip"
    with zipfile.ZipFile(kit) as archive:
        top = "darwin-pi5-installer-1.2"
        document = json.loads(archive.read(f"{top}/MANIFEST.json"))
        entries = {entry["path"]: entry for entry in document["files"]}
        job_path = "guest/Library/LaunchDaemons/org.darwin-pi5.companion.plist"
        plist_bytes = archive.read(f"{top}/{job_path}")

    assert entries["guest/usr/local/libexec/dtv/dtv-companion-helper"]["mode"] == "755"
    assert entries["guest/usr/local/libexec/dtv/dtv-companion-helper"]["kind"] == MACHO
    assert entries[job_path]["mode"] == "644"
    assert (
        entries[job_path]["origin"] == "repository:tools/companion/org.darwin-pi5.companion.plist"
    )
    repo_plist = factory.ROOT / "tools/companion/org.darwin-pi5.companion.plist"
    assert plist_bytes == repo_plist.read_bytes()
    app = "guest/Applications/Pi Companion.app"
    assert entries[f"{app}/Contents/MacOS/PiCompanion"]["mode"] == "755"
    assert entries[f"{app}/Contents/MacOS/PiCompanion"]["kind"] == MACHO
    assert entries[f"{app}/Contents/_CodeSignature/CodeResources"]["mode"] == "644"
    assert entries[f"{app}/Contents/Resources/AppIcon.icns"]["mode"] == "644"
    assert entries[f"{app}/Contents/Resources/de.lproj/Info.strings"]["mode"] == "644"
    assert entries[f"{app}/Contents/Resources/de.lproj/Info.strings"]["licence"] == "MIT"
    assert "tools/launchdlist.py" in entries
    assert "tools/installer/radio.py" in entries

    # A stray Mach-O or personal data inside Pi Companion.app is refused.
    added.write_bytes(mach_o(signed=OURS))
    assert run_kit(lab, tmp_path / "bad-macho") == 5
    assert "does not name as ours" in capsys.readouterr().err

    added.write_bytes(b"built in /Users/alice/src\n")
    assert run_kit(lab, tmp_path / "bad-personal") == 5
    assert "/Users/alice" in capsys.readouterr().err

    added.unlink()
    # A stray file in build/companion outside Pi Companion.app is refused.
    (companion / "extra.bin").write_bytes(b"x")
    assert run_kit(lab, tmp_path / "bad-extra") == 5
    assert "extra.bin" in capsys.readouterr().err


def test_a_missing_input_stops_the_kit_unless_it_is_partial(
    lab: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    Path(json.loads(lab.read_text())["kernel"]).unlink()
    assert run_kit(lab, tmp_path / "out") == 3
    assert "kernel: " in capsys.readouterr().err
    assert run_kit(lab, tmp_path / "out", "--partial") == 0
    out = tmp_path / "out" / "darwin-pi5-installer-1.2-partial.zip"
    with zipfile.ZipFile(out) as archive:
        document = json.loads(archive.read(f"{out.stem}/MANIFEST.json"))
    assert document["partial"] and document["missing"] == ["kernel"]


def test_the_manifest_says_what_the_kernel_and_the_loader_can_do(lab: Path, tmp_path: Path) -> None:
    def manifest(name: str) -> dict:
        assert run_kit(lab, tmp_path / name) == 0
        with zipfile.ZipFile(tmp_path / name / "darwin-pi5-installer-1.2.zip") as archive:
            return json.loads(archive.read("darwin-pi5-installer-1.2/MANIFEST.json"))

    before = manifest("a")
    assert before["kernel"]["features"] == before["loader"]["features"] == []
    places = json.loads(lab.read_text())
    Path(places["kernel"]).write_bytes(mach_o(text=b"\0dtv-kernel-args\0"))
    Path(places["loader"]).write_bytes(b"code\0corrupt LZ4 block in compressed payload\0")
    after = manifest("b")
    assert after["kernel"]["features"] == ["kernel-args"]
    assert after["loader"]["features"] == ["compressed-payload"]


def test_the_marks_of_the_features_are_those_of_the_sources() -> None:
    assert "corrupt LZ4 block in compressed payload" in (
        (factory.ROOT / "bootloader/src/payload.c").read_text()
    )
    patches = (factory.ROOT / "patches").glob("*.patch")
    assert any("dtv-kernel-args" in path.read_text(errors="replace") for path in patches)


def test_a_kit_changed_afterwards_does_not_check(lab: Path, tmp_path: Path) -> None:
    assert run_kit(lab, tmp_path) == 0
    kit = tmp_path / "darwin-pi5-installer-1.2.zip"
    with zipfile.ZipFile(kit, "a") as archive:
        archive.writestr("darwin-pi5-installer-1.2/tools/more.py", "x = 1\n")
    assert main(["check", str(kit)]) == 5


def test_a_scrub_keeps_the_length() -> None:
    rule = factory.Scrub.parse("/Users/jane=/src")
    assert rule.new == b"/src///////" and len(rule.new) == len(rule.old)
    for wrong in ("abc", "a=longer", "=x"):
        with pytest.raises(InstallError):
            factory.Scrub.parse(wrong)


def test_the_length_of_a_broken_program_does_not_stop_the_check() -> None:
    broken = struct.pack("<4sIIIIIII", b"\xcf\xfa\xed\xfe", 0x0100000C, 0, 2, 9, 999, 0, 0)
    assert "cut short" in apple(broken, MACHO)
    assert "cut short" in apple(broken[:20], MACHO)
