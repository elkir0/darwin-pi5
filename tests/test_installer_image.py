"""The restore image, the payloads, the account and the command line of the installer."""

from __future__ import annotations

import base64
import hashlib
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

import pytest

from tests.test_launchdlist import fake_rootless_plist
from tests.test_payload import make_macho
from tools import launchdlist
from tools.adt.adt import blob_value
from tools.installer import apfs, boot, cli, image, kernel, media, rootfs, verify
from tools.installer.common import InstallError
from tools.installer.kernel import DiskIdentity
from tools.payload.payload import parse_payload

ROOT = Path(__file__).resolve().parents[1]
DISK = DiskIdentity(
    "368C57E1-0000-4EE3-8238-AA5CA2E8187D",
    "36B21AB1-0000-410F-8D8C-3A834AC510E6",
    "2729E29D-0000-4E4B-89CF-6E5159EA36B6",
)
openssl = pytest.mark.skipif(not Path(media.OPENSSL).exists(), reason="no /usr/bin/openssl")


# ---- the restore image ----


def aea_header(url: str, sealed: bytes, wrapped: bytes) -> bytes:
    answer = {"enc-request": base64.b64encode(sealed).decode()}
    answer["wrapped-key"] = base64.b64encode(wrapped).decode()
    data = b""
    for name, value in (
        (b"com.apple.wkms.fcs-response", json.dumps(answer).encode()),
        (b"com.apple.wkms.fcs-key-url", url.encode()),
    ):
        entry = name + b"\0" + value
        data += struct.pack("<I", 4 + len(entry)) + entry
    return b"AEA1" + struct.pack("<II", 1, len(data)) + data + bytes(100)


def test_the_header_of_an_encrypted_image_says_where_its_key_is() -> None:
    url = media.KEY_HOST + "fcs-keys/abc"
    assert media.key_request(aea_header(url, b"\4" * 65, b"w" * 48)) == (
        url,
        b"\4" * 65,
        b"w" * 48,
    )
    for wrong in (b"", b"AEA2" + bytes(64), aea_header(url, b"", b"")[:50]):
        with pytest.raises(InstallError):
            media.key_request(wrong)


@pytest.mark.parametrize(
    "url", ["http://wkms-public.apple.com/x", "https://wkms-public.apple.com.evil.org/x"]
)
def test_a_key_is_asked_of_apple_s_public_server_and_no_other(url: str) -> None:
    with pytest.raises(InstallError, match="another server"):
        media.key_request(aea_header(url, b"\4" * 65, b"w" * 48))


@openssl
def test_a_key_is_unwrapped_and_a_wrong_one_is_seen(tmp_path: Path) -> None:
    """The other half of the exchange is played here: a sender seals a key for a server's key."""

    def public(key: Path) -> bytes:
        return media._openssl("pkey", "-in", str(key), "-pubout", "-outform", "DER")[-65:]

    server, sender = tmp_path / "server.pem", tmp_path / "sender.pem"
    for path in (server, sender):
        path.write_bytes(
            media._openssl(
                *("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256"),
                *("-pkeyopt", "ec_param_enc:named_curve"),
            )
        )
    peer = tmp_path / "peer.pem"
    peer.write_bytes(media._openssl("pkey", "-in", str(server), "-pubout"))
    shared = media._openssl("pkeyutl", "-derive", "-inkey", str(sender), "-peerkey", str(peer))
    key, nonce = media.hpke_schedule(shared, public(sender), public(server))
    secret = bytes(range(32))
    content = media._openssl(
        "enc", "-aes-256-ctr", "-K", key.hex(), "-iv", (nonce + b"\0\0\0\2").hex(), data=secret
    )
    counter = bytes(16) + nonce + b"\0\0\0\1"
    blocks = media._openssl("enc", "-aes-256-ecb", "-nopad", "-K", key.hex(), data=counter)
    tag = media._ghash(blocks[:16], content) ^ int.from_bytes(blocks[16:32], "big")
    wrapped = content + tag.to_bytes(16, "big")
    assert media.unwrap_key(server.read_bytes(), public(sender), wrapped) == secret
    with pytest.raises(InstallError, match="authenticate"):
        media.unwrap_key(
            server.read_bytes(), public(sender), wrapped[:-1] + bytes([wrapped[-1] ^ 1])
        )


@pytest.mark.parametrize(
    ("said", "key", "words"),
    [
        (
            "curl: (60) SSL certificate problem: certificate is not yet valid",
            "clock",
            "clock says 20",
        ),
        ("curl: (6) Could not resolve host: wkms-public.apple.com", "", "needs the network once"),
    ],
)
def test_a_wrong_clock_is_named_and_a_missing_network_too(
    monkeypatch: pytest.MonkeyPatch, said: str, key: str, words: str
) -> None:
    """Python and then curl refuse: what the second one says is what the user is told to look at."""

    def refuses(*_what: object, **_how: object) -> bytes:
        raise urllib.error.URLError("refused")

    def curl(*_what: object, **_how: object) -> bytes:
        raise InstallError(f"curl failed (curl, 60):\n  {said}")

    monkeypatch.setattr(urllib.request, "urlopen", refuses)
    monkeypatch.setattr(media, "run", curl)
    with pytest.raises(InstallError, match="could not be read from") as error:
        media._get(media.KEY_HOST + "x")
    assert error.value.key == key
    assert words in error.value.hint


def test_ghash_of_the_standard() -> None:
    """Test case 2 of the GCM specification (McGrew and Viega)."""
    key = bytes.fromhex("66e94bd4ef8a2c3b884cfa59ca342b2e")
    content = bytes.fromhex("0388dace60b6a392f328c2b971b2fe78")
    assert media._ghash(key, content) == 0xF38CBB1AD69223DCC3457AE5B6B0F885


def test_a_restore_image_of_another_size_or_content_is_refused(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    path = tmp_path / media.IPSW_NAME
    path.write_bytes(b"not it")
    with pytest.raises(InstallError, match="has 6 bytes"):
        media.check_ipsw(path)
    assert media.find_ipsw([tmp_path]) is None
    monkeypatch.setattr(media, "IPSW_SIZE", 6)
    with pytest.raises(InstallError, match="not Apple's"):
        media.check_ipsw(path)
    monkeypatch.setattr(media, "IPSW_SHA256", hashlib.sha256(b"not it").hexdigest())
    media.check_ipsw(path)
    assert media.find_ipsw([tmp_path / "no", tmp_path]) == path
    assert media.is_checked(path, media.IPSW_SHA256)
    path.write_bytes(b"other!")  # the same size: the stamp must not vouch for it
    assert not media.is_checked(path, media.IPSW_SHA256)


@pytest.mark.skipif(not Path(media.CURL).exists(), reason="no /usr/bin/curl")
def test_a_download_goes_on_where_it_stopped(tmp_path: Path) -> None:
    source = tmp_path / "server" / "image"
    source.parent.mkdir()
    source.write_bytes(bytes(range(256)) * 40)
    folder = tmp_path / "work"
    folder.mkdir()
    (folder / (media.IPSW_NAME + ".part")).write_bytes(source.read_bytes()[:5000])
    got = media.download_ipsw(folder, url=source.as_uri(), size=source.stat().st_size)
    assert got.name == media.IPSW_NAME and got.read_bytes() == source.read_bytes()
    assert [path.name for path in folder.iterdir()] == [media.IPSW_NAME]


def test_the_manifest_of_another_macos_is_refused(tmp_path: Path) -> None:
    path = tmp_path / "x.zip"
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("BuildManifest.plist", plistlib.dumps({"BuildIdentities": []}))
    with zipfile.ZipFile(path) as archive, pytest.raises(InstallError, match="27.2.1"):
        media.manifest_entries(archive)


# ---- the payloads ----


def test_an_im4p_is_opened_when_it_is_one() -> None:
    def element(tag: int, content: bytes) -> bytes:
        return bytes([tag, len(content)]) + content

    parts = element(0x16, b"IM4P") + element(0x16, b"krnl") + element(0x16, b"1")
    blob = element(0x30, parts + element(0x04, b"the content"))
    assert kernel.open_im4p(blob) == b"the content"
    for wrong in (b"", b"\x30", element(0x30, element(0x16, b"IMG4") * 4)):
        with pytest.raises(InstallError):
            kernel.open_im4p(wrong)


@pytest.fixture
def payload(tmp_path: Path) -> bytes:
    macho, _, _ = make_macho()
    (tmp_path / "kernel").write_bytes(macho)
    (tmp_path / "cache").write_bytes(struct.pack("<II", 1, 8) + bytes(24))
    out = tmp_path / "payload.bin"
    kernel.make_payload(
        out,
        kernel=tmp_path / "kernel",
        cache=tmp_path / "cache",
        line=kernel.boot_line(kernel.PROFILES["open"], split=True),
        sip_off=2,
        disk=DISK,
        when=1,
    )
    return out.read_bytes()


def test_a_payload_names_the_volumes_and_fits(payload: bytes) -> None:
    config = "ramfsaddr=0x10000000\n"
    assert boot.check_payload(payload, config, "payload.bin") == DISK
    with pytest.raises(InstallError, match="over the payload"):
        boot.check_payload(payload, "ramfsaddr=0x03000000\n", "payload.bin")
    with pytest.raises(InstallError, match="above the firmware"):
        boot.check_payload(payload, "ramfsaddr=0x2efec000\n", "payload.bin")
    with pytest.raises(InstallError, match="CRC"):
        boot.check_payload(payload[:-1] + bytes([payload[-1] ^ 1]), config, "payload.bin")


def test_a_payload_carries_blobs_such_as_launchd_list(tmp_path: Path) -> None:
    macho, _, _ = make_macho()
    (tmp_path / "kernel").write_bytes(macho)
    (tmp_path / "cache").write_bytes(struct.pack("<II", 1, 8) + bytes(24))
    apples, _ = fake_rootless_plist()
    services = (ROOT / "tools/guest-update/services.tsv").read_text(encoding="utf-8")
    list_file = tmp_path / "launchd-list.plist"
    list_file.write_bytes(launchdlist.extend(apples, launchdlist.labels(services)))
    out = tmp_path / "payload.bin"
    kernel.make_payload(
        out,
        kernel=tmp_path / "kernel",
        cache=tmp_path / "cache",
        line=kernel.boot_line(kernel.PROFILES["strict"], split=True),
        sip_off=0,
        disk=DISK,
        blobs={launchdlist.BLOB: list_file},
        when=1,
    )
    raw = out.read_bytes()
    assert boot.check_payload(raw, "ramfsaddr=0x10000000\n", "payload.bin") == DISK
    _, _, adt, _ = parse_payload(raw)
    assert blob_value(adt, launchdlist.BLOB) == list_file.read_bytes()


def test_the_loader_says_whether_it_takes_a_compressed_payload() -> None:
    assert not kernel.can_compress({"loader": {"features": []}})
    assert not kernel.can_compress({})
    assert kernel.can_compress({"loader": {"features": ["compressed-payload"]}})


def test_the_radio_s_files_are_taken_by_their_names(tmp_path: Path) -> None:
    with pytest.raises(InstallError, match="no firmware") as error:
        image.radio_files(tmp_path)
    assert "radio --download" in error.value.hint
    (tmp_path / "BCM4345C0.hcd").write_bytes(b"bt")
    found = image.radio_files(tmp_path)
    assert list(found) == [image.BLUETOOTH]
    notes = image.radio_notes(found)
    assert [note.split()[0] for note in notes] == ["Wi-Fi"]
    assert "radio --download" in notes[0]
    (tmp_path / "brcmfmac43455-sdio.bin").write_bytes(b"fw")
    with pytest.raises(InstallError, match="clm_blob") as partial:
        image.radio_files(tmp_path)
    assert "radio --download" in partial.value.hint
    for name in ("brcmfmac43455-sdio.txt", "brcmfmac43455-sdio.clm_blob"):
        (tmp_path / name).write_bytes(b"x")
    assert image.radio_notes(image.radio_files(tmp_path)) == []
    empty_notes = image.radio_notes({})
    assert len(empty_notes) == 2 and all("radio --download" in note for note in empty_notes)


def test_the_boot_files_carry_their_digests(tmp_path: Path) -> None:
    folder = tmp_path / "boot"
    folder.mkdir()
    shutil.copy(ROOT / "configs/installer/config.txt", folder / "config.txt")
    for name in (boot.LOADER, boot.DEVICE_TREE, "README.txt"):
        (folder / name).write_bytes(name.encode())
    (tmp_path / "p").write_bytes(b"payload")
    files = boot.boot_files(
        tmp_path, {"strict": tmp_path / "p"}, profile="strict", disk=DISK, record={"x": 1}
    )
    record = json.loads(files[boot.RECORD])  # type: ignore[arg-type]
    assert record["volumes"]["group"] == DISK.group and record["x"] == 1
    assert record["files"]["payload-strict.bin"] == hashlib.sha256(b"payload").hexdigest()
    assert set(record["files"]) == set(files) - {boot.RECORD}


# ---- the account and the settings ----


class FakeTree:
    """The Data volume of the tests: a folder, and what root would own in it."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.files: dict[str, dict] = {}

    def path(self, guest: str) -> str:
        return str(self.root / guest.lstrip("/"))

    def add_folder(self, guest: str, **more: int) -> None:
        Path(self.path(guest)).mkdir(parents=True, exist_ok=True)
        self.files[guest] = more

    def add_file(self, guest: str, content: bytes | Path, **more: object) -> None:
        path = Path(self.path(guest))
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content if isinstance(content, bytes) else content.read_bytes())
        self.files[guest] = dict(more)

    def add_link(self, guest: str, destination: str) -> None:
        path = Path(self.path(guest))
        path.parent.mkdir(parents=True, exist_ok=True)
        path.symlink_to(destination)
        self.files[guest] = {}

    def plist(self, guest: str) -> dict:
        return plistlib.loads(Path(self.path(guest)).read_bytes())


CHOICES = rootfs.Choices(
    "marie", "Marie C", "a secret!", hostname="pi", language="fr-FR", keyboard="french"
)
VERSION = {"ProductVersion": "27.2.1", "ProductBuildVersion": "26B131"}


@pytest.fixture
def data(tmp_path: Path) -> FakeTree:
    tree = FakeTree(tmp_path / "data")
    group = {"users": ["root"], "groupmembers": ["FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000"]}
    tree.add_file("/private/var/db/dslocal/nodes/Default/groups/admin.plist", plistlib.dumps(group))
    return tree


def test_the_account_is_an_administrator_and_its_password_is_not_written(
    data: FakeTree, tmp_path: Path
) -> None:
    rootfs.add_account(data, ROOT, CHOICES, VERSION, tmp_path)  # type: ignore[arg-type]
    rootfs.add_settings(data, ROOT, CHOICES)  # type: ignore[arg-type]
    users = "/private/var/db/dslocal/nodes/Default"
    user = data.plist(f"{users}/users/marie.plist")
    group = data.plist(f"{users}/groups/admin.plist")
    assert group["users"] == ["root", "marie"]
    assert group["groupmembers"][1] == user["generateduid"][0]
    assert data.files[f"{users}/users/marie.plist"]["mode"] == 0o600
    assert data.files["/Users/marie"]["uid"] == 501
    assert "/private/etc/kcpassword" not in data.files
    everything = b"".join(p.read_bytes() for p in data.root.rglob("*") if p.is_file())
    assert b"a secret!" not in everything and "a secret!" not in repr(CHOICES)
    assert not (tmp_path / "account").exists()


def test_the_settings_say_what_was_chosen(data: FakeTree) -> None:
    rootfs.add_settings(data, ROOT, CHOICES)  # type: ignore[arg-type]
    languages = data.plist("/Library/Preferences/.GlobalPreferences.plist")
    assert languages == {"AppleLanguages": ["fr-FR"], "AppleLocale": "fr_FR"}
    keyboard = data.plist("/Users/marie/Library/Preferences/com.apple.HIToolbox.plist")
    assert keyboard["AppleSelectedInputSources"][0]["KeyboardLayout Name"] == "French"
    conf = Path(data.path(f"{rootfs.LIBEXEC}/firstboot.conf")).read_text()
    assert conf == "hostname=pi\ntimezone=Etc/UTC\n"
    # the hour of the login window, before the first session
    assert os.readlink(data.path("/private/etc/localtime")) == "/var/db/timezone/zoneinfo/Etc/UTC"
    store = data.plist(
        "/Users/marie/Library/Application Support/com.apple.wallpaper/Store/Index.plist"
    )
    choice = store["SystemDefault"]["Linked"]["Content"]["Choices"][0]
    assert choice["Files"][0]["path"] == rootfs.WALLPAPER
    dock_apps = [
        tile["tile-data"]["file-data"]["_CFURLString"]
        for tile in data.plist("/Users/marie/Library/Preferences/com.apple.dock.plist")[
            "persistent-apps"
        ]
    ]
    settings_index = dock_apps.index("/System/Applications/System Settings.app")
    assert dock_apps[settings_index + 1] == "/Applications/Pi Companion.app"


def test_the_metal_bundle_is_protected_and_the_rest_is_not(data: FakeTree, tmp_path: Path) -> None:
    metal = "Library/GPUBundles/DtvMetal.bundle/Contents/MacOS/DtvMetal"
    helper = "usr/local/libexec/dtv/dtv-companion-helper"
    app_bin = "Applications/Pi Companion.app/Contents/MacOS/PiCompanion"
    app_info = "Applications/Pi Companion.app/Contents/Info.plist"
    for name in (metal, helper, app_bin, app_info, "Library/LaunchDaemons/a.plist"):
        path = tmp_path / "kit" / "guest" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x")
    for exe in (metal, helper, app_bin):
        (tmp_path / "kit/guest" / exe).chmod(0o755)
    rootfs.add_kit_files(data, tmp_path / "kit")  # type: ignore[arg-type]
    assert data.files["/" + metal] == {
        "mode": 0o755,
        "flags": rootfs.SF_RESTRICTED,
        "xattrs": {"com.apple.rootless": b"KernelExtensionManagement"},
    }
    assert data.files["/Library/GPUBundles/DtvMetal.bundle"]["flags"] == rootfs.SF_RESTRICTED
    assert data.files["/Library/LaunchDaemons/a.plist"]["flags"] == 0
    assert data.files["/" + helper]["mode"] == 0o755 and data.files["/" + helper]["flags"] == 0
    assert data.files["/" + app_bin]["mode"] == 0o755 and data.files["/" + app_bin]["flags"] == 0
    assert data.files["/" + app_info]["mode"] == 0o644 and data.files["/" + app_info]["flags"] == 0


def test_verify_check_data_checks_companion_files() -> None:
    class FakeVolume:
        def __init__(self, entries: dict[str, apfs.Inode]) -> None:
            self._paths = {path: idx for idx, path in enumerate(entries, start=10)}
            self._inodes = [(idx, entries[path]) for path, idx in self._paths.items()]

        def paths(self) -> dict[str, int]:
            return dict(self._paths)

        def inodes(self) -> list[tuple[int, apfs.Inode]]:
            return list(self._inodes)

    good = {
        path: apfs.Inode(uid, gid, 0o100000 | mode, flags)
        for path, uid, gid, mode, flags in verify.DATA_FILES
    }
    good["/Users/marie"] = apfs.Inode(501, 20, 0o40755, 0)
    messages: list[str] = []
    verify.check_data(FakeVolume(good), messages.append)  # type: ignore[arg-type]
    assert any("owners and flags right" in line for line in messages)

    for required in (
        "/usr/local/libexec/dtv/dtv-companion-helper",
        "/Library/LaunchDaemons/org.darwin-pi5.companion.plist",
        "/Applications/Pi Companion.app/Contents/MacOS/PiCompanion",
    ):
        missing = {k: v for k, v in good.items() if k != required}
        with pytest.raises(InstallError, match="has no"):
            verify.check_data(FakeVolume(missing), lambda _line: None)  # type: ignore[arg-type]
        wrong_mode = dict(good)
        inode = good[required]
        wrong_mode[required] = apfs.Inode(inode.uid, inode.gid, 0o100600, inode.flags)
        with pytest.raises(InstallError, match="not 0:0"):
            verify.check_data(FakeVolume(wrong_mode), lambda _line: None)  # type: ignore[arg-type]


def test_make_launchd_list_and_warnings(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    kit = tmp_path / "kit"
    services = kit / "guest/usr/local/libexec/dtv/services.tsv"
    services.parent.mkdir(parents=True)
    shutil.copy(ROOT / "tools/guest-update/services.tsv", services)

    system = tmp_path / "system"
    target = system / launchdlist.PATH
    out = tmp_path / "launchd-list.plist"

    # Missing Apple file -> one-line warning, no output
    assert not rootfs.make_launchd_list(system, kit, out)
    assert not out.exists()
    warn = capsys.readouterr().out.strip().splitlines()
    assert len(warn) == 1 and "warning:" in warn[0]

    # Valid Apple file -> written with same size and all services
    apples, base_labels = fake_rootless_plist()
    target.parent.mkdir(parents=True)
    target.write_bytes(apples)
    assert rootfs.make_launchd_list(system, kit, out)
    assert out.stat().st_size == 3445
    assert set(base_labels) <= set(plistlib.loads(out.read_bytes())["RemovableServices"])

    # Another form -> one-line warning, stale output removed
    target.write_bytes(plistlib.dumps({"Other": True}, fmt=plistlib.FMT_XML))
    assert not rootfs.make_launchd_list(system, kit, out)
    assert not out.exists()
    warn = capsys.readouterr().out.strip().splitlines()
    assert len(warn) == 1 and "warning:" in warn[0]

    # No room -> one-line warning, no output
    target.write_bytes(
        plistlib.dumps({"RemovableServices": {"org.demo.only": True}}, fmt=plistlib.FMT_BINARY)
    )
    assert not rootfs.make_launchd_list(system, kit, out)
    assert not out.exists()
    warn = capsys.readouterr().out.strip().splitlines()
    assert len(warn) == 1 and "warning:" in warn[0]


# ---- the state and the command line ----


def test_a_step_is_done_again_when_what_it_was_made_from_changes(tmp_path: Path) -> None:
    made = tmp_path / "made"
    made.write_bytes(b"x")
    image.State(tmp_path).set("step", ["a", 1], account="marie")
    state = image.State(tmp_path)
    assert state.done("step", ["a", 1], made) and state.steps["step"]["account"] == "marie"
    assert not state.done("step", ["a", 2], made)
    assert not state.done("step", ["a", 1], tmp_path / "gone")
    assert not state.done("other", ["a", 1])
    assert not image.State(tmp_path, again=True).done("step", ["a", 1], made)


def test_a_partial_kit_and_a_changed_one_make_no_disk(tmp_path: Path) -> None:
    (tmp_path / "file").write_bytes(b"right")
    entry = {"path": "file", "sha256": hashlib.sha256(b"right").hexdigest()}
    manifest = {"partial": False, "missing": [], "files": [entry]}
    image.check_kit(tmp_path, manifest)
    with pytest.raises(InstallError, match="partial"):
        image.check_kit(tmp_path, {**manifest, "partial": True, "missing": ["kernel"]})
    (tmp_path / "file").write_bytes(b"wrong")
    with pytest.raises(InstallError, match="not what its manifest says"):
        image.check_kit(tmp_path, manifest)


def options(*more: str):  # type: ignore[no-untyped-def]
    return cli.parser().parse_args(["image", *more])


@pytest.mark.parametrize(
    "more",
    [
        ["--name", "Marie"],
        ["--name", "root"],
        ["--name", "marie", "--hostname", "a b; rm -rf /"],
        ["--name", "marie", "--language", "french"],
        ["--name", "marie", "--timezone", "../../etc/passwd"],
        ["--name", "marie", "--timezone", "Europe/Nowhere"],
    ],
)
def test_wrong_answers_are_refused(more: list[str], tmp_path: Path) -> None:
    (tmp_path / "password").write_text("a secret!\n")
    given = options("--password-file", str(tmp_path / "password"), *more)
    with pytest.raises(InstallError):
        cli.choices(given)


def test_there_is_no_default_password(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys.stdin, "isatty", lambda: False, raising=False)
    with pytest.raises(InstallError, match="password is needed"):
        cli.choices(options("--name", "marie"))
    for wrong in ("", "abc\n", "accentué\n"):
        (tmp_path / "password").write_text(wrong, encoding="utf-8")
        with pytest.raises(InstallError):
            cli.choices(options("--name", "marie", "--password-file", str(tmp_path / "password")))


def test_a_slip_in_the_password_is_asked_again(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    typed = iter(["a secret!", "a secrte!", "abc", "abc", "a secret!", "a secret!"])
    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli.getpass, "getpass", lambda _question: next(typed))
    assert cli._password(options()) == "a secret!"
    said = capsys.readouterr().out
    assert "not the same" in said and "4 characters" in said and "secret" not in said

    def closed(_question: str) -> str:
        raise EOFError

    monkeypatch.setattr(cli.getpass, "getpass", closed)
    with pytest.raises(InstallError, match="no answer"):
        cli._password(options())


@pytest.mark.parametrize("made", [False, True])
def test_the_questions_come_before_the_long_steps(
    made: bool, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    asked: list[str] = []

    def long_step(_path: Path) -> None:
        asked.append("the restore image")
        raise InstallError("far enough")

    monkeypatch.setattr(image, "read_manifest", lambda _kit: {"files": []})
    monkeypatch.setattr(image, "check_kit", lambda _kit, _manifest: None)
    monkeypatch.setattr(image, "need_free", lambda *_: None)
    monkeypatch.setattr(image.medias, "check_ipsw", long_step)
    if made:  # by a run that something stopped: its account is there, nothing is asked
        (tmp_path / "macos.img").write_bytes(b"")
        (tmp_path / "state.json").write_text('{"macos": {"from": "", "account": "marie"}}')
    request = image.Request(
        kit=tmp_path,
        work=tmp_path,
        out=tmp_path / "out.img",
        size=image.DEFAULT_SIZE,
        profile="open",
        local_network=False,
        second_screen=False,
        ipsw=tmp_path / "x.ipsw",
        media=None,
        radio={},
        choices=lambda: asked.append("the account"),  # type: ignore[arg-type, return-value]
    )
    with pytest.raises(InstallError, match="far enough"):
        image.make(request)
    assert asked == (["the restore image"] if made else ["the account", "the restore image"])


def test_image_step5_step6_launchd_list_state_and_cleanup(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    kit = tmp_path / "kit"
    work = tmp_path / "work"
    media_dir = tmp_path / "media"
    media_dir.mkdir()
    for name in ("sys.dmg", "os.dmg", "kc", "tc"):
        (media_dir / name).write_bytes(name.encode())
    given = media.Media(
        media_dir / "sys.dmg",
        media_dir / "os.dmg",
        None,
        media_dir / "kc",
        (media_dir / "tc",),
    )

    macos_calls = 0
    payload_blobs: list[dict[str, Path]] = []

    def fake_make_isc(out: Path) -> None:
        out.write_bytes(b"isc")

    def fake_kernel(_kit: Path, _manifest: object, _media: object, k: Path, c: Path) -> None:
        k.write_bytes(b"kernel")
        c.write_bytes(b"cache")

    def fake_make_macos(
        _kit: Path,
        _media: object,
        out: Path,
        *,
        size: int,
        choices: rootfs.Choices,
        launchd_list: Path | None = None,
    ) -> DiskIdentity:
        nonlocal macos_calls
        macos_calls += 1
        out.write_bytes(b"macos")
        if launchd_list is not None:
            launchd_list.write_bytes(b"list-bytes")
        return DISK

    def fake_make_payload(
        out: Path, *, blobs: dict[str, Path] | None = None, **_more: object
    ) -> None:
        payload_blobs.append(dict(blobs or {}))
        out.write_bytes(b"payload")

    def fake_compose(out: Path, **_more: object) -> None:
        out.write_bytes(b"disk")

    manifest = {
        "version": "1.0",
        "source": {"commit": "abc"},
        "macos": {"version": "27.2.1", "build": "26B131"},
        "files": [],
    }
    monkeypatch.setattr(image, "read_manifest", lambda _kit: manifest)
    monkeypatch.setattr(image, "check_kit", lambda _kit, _m: None)
    monkeypatch.setattr(image, "need_free", lambda *_: None)
    monkeypatch.setattr(image.kernels, "check_collection", lambda _kit, _c: None)
    monkeypatch.setattr(image, "_kernel", fake_kernel)
    monkeypatch.setattr(image.rootfs, "make_isc", fake_make_isc)
    monkeypatch.setattr(image.rootfs, "make_macos", fake_make_macos)
    monkeypatch.setattr(image.kernels, "make_payload", fake_make_payload)
    monkeypatch.setattr(image, "boot_files", lambda *_, **__: {})
    monkeypatch.setattr(image, "compose", fake_compose)
    monkeypatch.setattr(image.verify, "check_image", lambda *_: None)

    def run_once(out_name: str, *, keep_parts: bool) -> None:
        request = image.Request(
            kit=kit,
            work=work,
            out=tmp_path / out_name,
            size=image.DEFAULT_SIZE,
            profile="open",
            local_network=False,
            second_screen=False,
            ipsw=None,
            media=given,
            radio={},
            choices=lambda: CHOICES,
            keep_parts=keep_parts,
            apple_checks=False,
        )
        image.make(request)

    # First run with keep_parts=True: step 5 runs, both payloads get launchd-list, file kept.
    run_once("disk1.img", keep_parts=True)
    assert macos_calls == 1
    assert payload_blobs == [{launchdlist.BLOB: work / image.LAUNCHD_LIST}] * 2
    assert (work / image.LAUNCHD_LIST).is_file()

    # Second run with volumes and launchd-list kept: step 5 is skipped.
    payload_blobs.clear()
    run_once("disk2.img", keep_parts=True)
    assert macos_calls == 1
    assert payload_blobs == [{launchdlist.BLOB: work / image.LAUNCHD_LIST}] * 2

    # Remove launchd-list.plist while macos.img is kept: step 5 must run again,
    # and keep_parts=False removes launchd-list.plist at the end.
    (work / image.LAUNCHD_LIST).unlink()
    payload_blobs.clear()
    run_once("disk3.img", keep_parts=False)
    assert macos_calls == 2
    assert payload_blobs == [{launchdlist.BLOB: work / image.LAUNCHD_LIST}] * 2
    assert not (work / image.LAUNCHD_LIST).exists()


def test_a_dry_run_changes_nothing(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(media, "find_ipsw", lambda _folders: tmp_path / "x.ipsw")
    work = tmp_path / "work"
    assert options().profile == "strict"
    assert cli.main(["image", "--dry-run", "--work", str(work)]) == 0
    assert cli.main(["ipsw", "--dry-run", "--work", str(work)]) == 0
    out = capsys.readouterr().out
    assert "strict is the one that starts" in out
    assert "7. would put it together" in out
    assert not work.exists()


def test_the_starter_of_the_kit_runs(tmp_path: Path) -> None:
    starter = tmp_path / "darwin-pi5-install"
    shutil.copy(ROOT / "configs/installer/darwin-pi5-install", starter)
    (tmp_path / "tools").symlink_to(ROOT / "tools")
    for more in ([], ["-I"]):
        done = subprocess.run(
            [sys.executable, *more, str(starter), "--help"], capture_output=True, text=True
        )
        assert done.returncode == 0 and "list-drives" in done.stdout


def test_the_first_start_script_is_the_guest_s_and_does_nothing_elsewhere() -> None:
    script = ROOT / "configs/installer/firstboot.sh"
    done = subprocess.run(["/bin/sh", str(script)], capture_output=True, text=True)
    assert done.returncode == 0 and done.stdout == ""


@pytest.mark.parametrize("console", ["heard", "taken away"])
def test_the_first_start_is_done_though_nobody_hears_it(tmp_path: Path, console: str) -> None:
    """macOS takes /dev/console from the job when the login window comes: its words then fail, and
    the work once counted as refused, to be done again at each start."""
    here, commands = tmp_path / "dtv", tmp_path / "bin"
    here.mkdir()
    commands.mkdir()
    for name in ("quiet-services.sh", "rest-services.sh", "network-time.sh", "services.tsv"):
        shutil.copy(ROOT / "tools/guest-update" / name, here / name)
    for name in ("networksetup", "scutil", "systemsetup", "launchctl", "killall", "id"):
        (commands / name).write_text("#!/bin/sh\n" + ("echo 0\n" if name == "id" else ""))
        (commands / name).chmod(0o755)
    (here / "firstboot.conf").write_text("hostname=pi\ntimezone=Europe/Paris\n")
    path = f"PATH={commands}:/usr/bin:/bin"
    script = (ROOT / "configs/installer/firstboot.sh").read_text()
    script = script.replace("HERE=/usr/local/libexec/dtv", f"HERE={here}")
    script = script.replace("PATH=/usr/bin:/bin:/usr/sbin:/sbin", path)
    for part in here.glob("*.sh"):
        text = part.read_text().replace("PATH=/usr/bin:/bin:/usr/sbin:/sbin", path)
        part.write_text(text)
    job = tmp_path / "firstboot.sh"
    job.write_text(script.replace("JOB=/Library", f"JOB={tmp_path}/Library"))
    environment = {
        "PATH": f"{commands}:/usr/bin:/bin",
        "NTP_CONF": str(tmp_path / "ntp.conf"),
        "REST_STATE": str(tmp_path / "taken"),
    }
    how = "" if console == "heard" else " >&- 2>&-"
    done = subprocess.run(
        ["/bin/sh", "-c", f"/bin/sh {job}{how}"], env=environment, capture_output=True, text=True
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert not (here / "firstboot.conf").exists()  # done: it does not come back
    assert (here / "rest-services.asked").exists()
    assert ("first boot: done" in done.stdout) == (console == "heard")


@pytest.mark.skipif(not Path("/usr/bin/python3").exists(), reason="no /usr/bin/python3")
def test_the_python_of_a_mac_can_load_all_of_the_kit() -> None:
    """Python 3.9 on a Mac: each module that a kit has, the repository's tools included."""
    from tools.installer.kitlist import PYTHON, PYTHON_FACTORY_ONLY

    names = [
        path.relative_to(ROOT).with_suffix("").as_posix().replace("/", ".")
        for pattern in PYTHON
        for path in sorted(ROOT.glob(pattern))
        if path.relative_to(ROOT).as_posix() not in PYTHON_FACTORY_ONLY
        and path.name not in ("__main__.py", "__init__.py")
    ]
    program = "import importlib, sys\nimport tools.installer.py39\n"
    program += "for name in sys.argv[1:]:\n    importlib.import_module(name)\n"
    done = subprocess.run(
        ["/usr/bin/python3", "-c", program, *names], cwd=ROOT, capture_output=True, text=True
    )
    assert done.returncode == 0, done.stderr[-600:]
    assert "tools.installer.cli" in names and "tools.prelink.emit" in names
    assert "tools.launchdlist" in names


@pytest.mark.parametrize(
    ("language", "keyboard"),
    [
        ("fr-FR", "french"),
        ("fr-CA", "canadian"),
        ("en-CA", "us"),
        ("en-US", "us"),
        ("en-GB", "british"),
        ("de-DE", "german"),
        ("de-CH", "swiss-german"),
        ("fr-CH", "swiss-french"),
        ("it-CH", "swiss-french"),
        ("zh-Hant-TW", "us"),
    ],
)
def test_the_keyboard_that_is_offered_goes_with_the_language(language: str, keyboard: str) -> None:
    assert cli._usual_keyboard(language) == keyboard
    assert keyboard in rootfs.KEYBOARDS
