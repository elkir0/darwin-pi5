"""``tools.rootimage.account``: a local macOS account written into a root image, as files.

The tests run the tool on a ``tmp_path`` guest root with a fixed ``--salt-hex`` where the
ShadowHash matters, and pin the dslocal record (keys, values, every value an array, the binary
plist format, the stable uppercase generateduid, the PBKDF2 entropy, the optional SecureToken
tag), the kcpassword obfuscation (known vector and the multiple-of-12 padding), the Setup
Assistant plist, the loginwindow merge (kept keys, XML output), the autologin gate, the manifest
and paths files, the modes on disk, the two markers of a finished installation (the empty
``/private/var/db/.AppleSetupDone``, the account's ``.skipbuddy``) and no other first-run file,
the config errors (each naming its line where it applies) and the non-empty ``--out`` refusal.
The lab's own macOS 27 inputs (``configs/macos-27/lab/account.conf`` and its ``loginwindow.plist``)
are run as the deliverable is.
"""

from __future__ import annotations

import hashlib
import os
import plistlib
import stat
import uuid
from pathlib import Path

import pytest

from tools.rootimage.account import (
    KCPASSWORD_KEY,
    SETUP_ASSISTANT_SEEN,
    SETUP_DONE_GUEST,
    AccountError,
    generated_uid,
    kcpassword,
    main,
    parse_config,
)

BASE_CONFIG = "name=dtv\nuid=501\nrealname=DarwinTV\npassword=darwintv\nautologin=yes\n"

# The lab's macOS 27 inputs of the recipe, run here as the deliverable is.
LAB = Path(__file__).resolve().parents[1] / "configs" / "macos-27" / "lab"

# The first-run files loginwindow 27.2.1 looks for under /private/var/db, with the setup marker
# (strings of its binary): the image holds the marker only -- .AppleSetupResume or
# .RunLanguageChooserToo would resume Setup Assistant.
FIRST_RUN_FILES = {
    "/private/var/db/.AppleSetupDone",
    "/private/var/db/.AppleSetupResume",
    "/private/var/db/.AppleLaunchMigration",
    "/private/var/db/.AppleUpgrade",
    "/private/var/db/.AppleLaunchSoftwareUpdate",
    "/private/var/db/.RunLanguageChooserToo",
    "/private/var/db/.SoftwareUpdateAtLogout",
    "/private/var/db/.SoftwareUpdateOptions",
    "/private/var/db/AutoUnlockUserInfo.plist",
    "/private/var/db/com.apple.loginwindow.debugFlags",
    "/private/var/db/com.apple.loginwindow.failureModeFlags",
    "/private/var/db/PanicReporter/current.panic",
}

# The account's two markers of a finished installation, as the owners manifest names them.
SETUP_DONE_LINE = f"{SETUP_DONE_GUEST}\t0\t0\t644"
SKIP_BUDDY_LINE = "/Users/dtv/.skipbuddy\t501\t20\t600"

# A loginwindow plist with keys of its own, to prove the merge keeps them.
LOGINWINDOW = {
    "SystemVersionStampAsString": "13.5",
    "BuildVersionStampAsString": "22G74",
    "someOtherKey": 7,
}

RECORD_KEYS = [
    "name",
    "realname",
    "uid",
    "gid",
    "home",
    "shell",
    "passwd",
    "hint",
    "generateduid",
    "authentication_authority",
    "ShadowHashData",
    "_writers_passwd",
    "_writers_hint",
    "_writers_picture",
    "_writers_realname",
]

# The manifest of a full autologin run of BASE_CONFIG: sorted guest paths with their owners.
EXPECTED_MANIFEST = [
    "/Library/Preferences/com.apple.loginwindow.plist\t0\t0\t644",
    "/Users/dtv\t501\t20\t755",
    "/Users/dtv/.skipbuddy\t501\t20\t600",
    "/Users/dtv/Desktop\t501\t20\t700",
    "/Users/dtv/Documents\t501\t20\t700",
    "/Users/dtv/Downloads\t501\t20\t700",
    "/Users/dtv/Library\t501\t20\t700",
    "/Users/dtv/Library/Application Support\t501\t20\t700",
    "/Users/dtv/Library/Caches\t501\t20\t700",
    "/Users/dtv/Library/Keychains\t501\t20\t700",
    "/Users/dtv/Library/Logs\t501\t20\t700",
    "/Users/dtv/Library/Preferences\t501\t20\t700",
    "/Users/dtv/Library/Preferences/com.apple.SetupAssistant.plist\t501\t20\t600",
    "/Users/dtv/Public\t501\t20\t755",
    "/private/etc/kcpassword\t0\t0\t600",
    SETUP_DONE_LINE,
    "/private/var/db/dslocal/nodes/Default/users/dtv.plist\t0\t0\t600",
]


def _run(
    tmp_path: Path,
    config_text: str,
    *extra: str,
    out: Path | None = None,
    loginwindow: bool = True,
    loginwindow_format: int = plistlib.FMT_XML,
) -> tuple[int, Path, Path, Path]:
    """Write ``config_text`` and run the tool; return (exit code, out, manifest, paths)."""
    config = tmp_path / "account.conf"
    config.write_text(config_text, encoding="utf-8")
    out = tmp_path / "root" if out is None else out
    manifest = tmp_path / "owners.tsv"
    paths = tmp_path / "paths.txt"
    arguments = [
        "--config",
        str(config),
        "--out",
        str(out),
        "--manifest-out",
        str(manifest),
        "--paths-out",
        str(paths),
    ]
    if loginwindow:
        source = tmp_path / "loginwindow.plist"
        source.write_bytes(plistlib.dumps(LOGINWINDOW, fmt=loginwindow_format))
        arguments += ["--loginwindow-plist", str(source)]
    arguments += list(extra)
    code = main(arguments)
    return code, out, manifest, paths


def _record(out: Path, name: str = "dtv") -> dict:
    raw = (out / f"private/var/db/dslocal/nodes/Default/users/{name}.plist").read_bytes()
    assert raw.startswith(b"bplist00")  # a binary plist
    return plistlib.loads(raw)


def test_the_dslocal_record_keys_and_values(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code, out, _manifest, _paths = _run(tmp_path, BASE_CONFIG, "--salt-hex", "00" * 32)
    assert code == 0
    out_text = capsys.readouterr().out
    assert "user: dtv (uid 501, gid 20)" in out_text
    assert "paths written: 17" in out_text
    assert "autologin: yes" in out_text
    record = _record(out)
    assert set(record) == set(RECORD_KEYS)  # a binary plist stores its keys sorted
    for value in record.values():
        assert isinstance(value, list) and len(value) == 1
    assert record["name"] == ["dtv"]
    assert record["realname"] == ["DarwinTV"]
    assert record["uid"] == ["501"]
    assert record["gid"] == ["20"]
    assert record["home"] == ["/Users/dtv"]
    assert record["shell"] == ["/bin/bash"]
    assert record["passwd"] == ["********"]
    assert record["hint"] == [""]
    assert record["authentication_authority"] == [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]
    for key in ("_writers_passwd", "_writers_hint", "_writers_picture", "_writers_realname"):
        assert record[key] == ["dtv"]
    guid = str(uuid.uuid5(uuid.NAMESPACE_DNS, "darwintv.local-user.dtv")).upper()
    assert record["generateduid"] == [guid]
    assert guid == guid.upper() and len(guid) == 36
    shadow = plistlib.loads(record["ShadowHashData"][0])
    assert list(shadow) == ["SALTED-SHA512-PBKDF2"]
    entry = shadow["SALTED-SHA512-PBKDF2"]
    assert set(entry) == {"entropy", "salt", "iterations"}
    assert entry["salt"] == b"\0" * 32
    assert entry["iterations"] == 25000  # the default
    assert entry["entropy"] == hashlib.pbkdf2_hmac("sha512", b"darwintv", b"\0" * 32, 25000, 128)


def test_generateduid_is_stable_across_rebuilds_and_uppercase(tmp_path: Path) -> None:
    _code, out1, _m1, _p1 = _run(tmp_path, BASE_CONFIG, "--salt-hex", "00" * 32)
    other = tmp_path / "second"
    _code, out2, _m2, _p2 = _run(tmp_path, BASE_CONFIG, "--salt-hex", "11" * 32, out=other)
    guid1 = _record(out1)["generateduid"]
    guid2 = _record(out2)["generateduid"]
    assert guid1 == guid2 == [generated_uid("dtv").upper()]
    assert guid1[0].upper() == guid1[0]
    # a different salt changes the ShadowHash, not the generateduid
    assert _record(out1)["ShadowHashData"] != _record(out2)["ShadowHashData"]


def test_pbkdf2_entropy_with_a_fixed_salt_and_iterations(tmp_path: Path) -> None:
    salt_hex = "ab" * 32
    _code, out, _m, _p = _run(
        tmp_path, BASE_CONFIG, "--salt-hex", salt_hex, "--iterations", "40000"
    )
    entry = plistlib.loads(_record(out)["ShadowHashData"][0])["SALTED-SHA512-PBKDF2"]
    salt = bytes.fromhex(salt_hex)
    assert entry["salt"] == salt
    assert entry["iterations"] == 40000
    assert entry["entropy"] == hashlib.pbkdf2_hmac("sha512", b"darwintv", salt, 40000, 128)
    assert len(entry["entropy"]) == 128


def test_kcpassword_known_vector_and_the_multiple_of_12_case(tmp_path: Path) -> None:
    _code, out, _m, _p = _run(tmp_path, BASE_CONFIG)
    blob = (out / "private/etc/kcpassword").read_bytes()
    # password "darwintv" (8 bytes, padded to 12): the known vector
    assert blob == bytes.fromhex("19e82054bbd2a99ca3b91f7d")
    # a 12-byte password gets 12 more zero bytes, so 24 bytes out
    config = BASE_CONFIG.replace("password=darwintv", "password=darwintv1234")
    _code, out2, _m, _p = _run(tmp_path, config, out=tmp_path / "root2")
    blob2 = (out2 / "private/etc/kcpassword").read_bytes()
    assert len(blob2) == 24
    padded = b"darwintv1234" + b"\0" * 12
    expected = bytes(byte ^ KCPASSWORD_KEY[index % 11] for index, byte in enumerate(padded))
    assert blob2 == expected
    # the pure function agrees, and pads a 24-byte password to 36
    assert len(kcpassword("x" * 24)) == 36
    assert kcpassword("darwintv") == bytes.fromhex("19e82054bbd2a99ca3b91f7d")


def test_the_setup_assistant_plist(tmp_path: Path) -> None:
    config = BASE_CONFIG + "product_version=13.5\nbuild_version=22G74\n"
    _code, out, _m, _p = _run(tmp_path, config)
    path = out / "Users/dtv/Library/Preferences/com.apple.SetupAssistant.plist"
    raw = path.read_bytes()
    assert raw.startswith(b"bplist00")
    plist = plistlib.loads(raw)
    for key in SETUP_ASSISTANT_SEEN:
        assert plist[key] is True, key
    assert plist["MiniBuddyShouldLaunchToResumeSetup"] is False
    assert plist["MiniBuddyLaunchReason"] == 0 and isinstance(plist["MiniBuddyLaunchReason"], int)
    assert plist["GestureMovieSeen"] == "none"
    assert plist["LastSeenCloudProductVersion"] == "13.5"
    assert plist["LastSeenSyncProductVersion"] == "13.5"
    assert plist["LastPreLoginTasksPerformedVersion"] == "13.5"
    assert plist["LastSeenBuddyBuildVersion"] == "22G74"
    assert plist["LastPreLoginTasksPerformedBuild"] == "22G74"
    # other versions flow through
    config = BASE_CONFIG + "product_version=14.0\nbuild_version=23A344\n"
    _code, out2, _m, _p = _run(tmp_path, config, out=tmp_path / "root2")
    plist2 = plistlib.loads(
        (out2 / "Users/dtv/Library/Preferences/com.apple.SetupAssistant.plist").read_bytes()
    )
    assert plist2["LastSeenCloudProductVersion"] == "14.0"
    assert plist2["LastSeenBuddyBuildVersion"] == "23A344"


def test_the_loginwindow_plist_merge_keeps_existing_keys_and_is_xml(tmp_path: Path) -> None:
    for fmt in (plistlib.FMT_XML, plistlib.FMT_BINARY):  # the source may be XML or binary
        _code, out, _m, _p = _run(tmp_path, BASE_CONFIG, loginwindow_format=fmt)
        path = out / "Library/Preferences/com.apple.loginwindow.plist"
        raw = path.read_bytes()
        assert raw.startswith(b"<?xml")  # written as XML
        plist = plistlib.loads(raw)
        assert plist["SystemVersionStampAsString"] == "13.5"  # kept
        assert plist["BuildVersionStampAsString"] == "22G74"  # kept
        assert plist["someOtherKey"] == 7  # kept, type included
        assert plist["autoLoginUser"] == "dtv"
        assert plist["autoLoginUserUID"] == 501 and isinstance(plist["autoLoginUserUID"], int)


def test_autologin_no_writes_neither_kcpassword_nor_the_loginwindow_plist(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    config = "name=dtv\nuid=501\npassword=darwintv\nautologin=no\n"
    code, out, manifest, paths = _run(tmp_path, config, loginwindow=False)
    assert code == 0
    assert "autologin: no" in capsys.readouterr().out
    assert not (out / "private/etc/kcpassword").exists()
    assert not (out / "Library/Preferences/com.apple.loginwindow.plist").exists()
    lines = manifest.read_text().splitlines()
    assert len(lines) == 15  # the record, the setup marker and the home folder, no autologin files
    assert "/Users/dtv/Library/Keychains\t501\t20\t700" in lines  # the login keychain's folder
    assert not any("kcpassword" in line or "loginwindow" in line for line in lines)
    # the two markers go with every account, autologin or not
    assert SETUP_DONE_LINE in lines and SKIP_BUDDY_LINE in lines
    assert paths.read_text().splitlines() == [line.split("\t")[0] for line in lines]


def test_autologin_yes_requires_the_loginwindow_plist(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code, out, _m, _p = _run(tmp_path, BASE_CONFIG, loginwindow=False)
    assert code == 2
    error = capsys.readouterr().err
    assert "error:" in error and "--loginwindow-plist" in error
    assert not out.exists()  # refused before writing anything


def test_the_setup_marker_is_an_empty_file_of_root_with_mode_644(tmp_path: Path) -> None:
    _code, out, manifest, paths = _run(tmp_path, BASE_CONFIG)
    lines = manifest.read_text().splitlines()
    assert SETUP_DONE_LINE in lines  # root:wheel, 644
    assert SETUP_DONE_GUEST in paths.read_text().splitlines()
    marker = out / SETUP_DONE_GUEST.lstrip("/")
    assert marker.is_file() and marker.read_bytes() == b""
    assert stat.S_IMODE(marker.stat().st_mode) == 0o644


def test_the_accounts_skip_buddy_is_an_empty_file_with_mode_600(tmp_path: Path) -> None:
    _code, out, manifest, paths = _run(tmp_path, BASE_CONFIG)
    assert SKIP_BUDDY_LINE in manifest.read_text().splitlines()  # 501:20, 600
    assert "/Users/dtv/.skipbuddy" in paths.read_text().splitlines()
    skip_buddy = out / "Users/dtv/.skipbuddy"
    assert skip_buddy.is_file() and skip_buddy.read_bytes() == b""
    assert stat.S_IMODE(skip_buddy.stat().st_mode) == 0o600


def test_the_setup_marker_is_the_only_first_run_file_written(tmp_path: Path) -> None:
    for autologin in ("yes", "no"):
        config = BASE_CONFIG.replace("autologin=yes", f"autologin={autologin}")
        _code, _out, _m, paths = _run(tmp_path, config, out=tmp_path / f"root-{autologin}")
        written = set(paths.read_text().splitlines())
        # .AppleSetupResume or .RunLanguageChooserToo would resume Setup Assistant (27.2.1)
        assert written & FIRST_RUN_FILES == {SETUP_DONE_GUEST}, autologin


def test_secure_token_disabled_adds_a_second_authority_element(tmp_path: Path) -> None:
    _code, out, _m, _p = _run(tmp_path, BASE_CONFIG + "secure_token_disabled=yes\n")
    assert _record(out)["authentication_authority"] == [
        ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
        ";DisabledTags;SecureToken",
    ]
    # off by default: the macOS 13.5 route keeps its record
    for index, extra in enumerate(("", "secure_token_disabled=no\n")):
        _code, other, _m, _p = _run(tmp_path, BASE_CONFIG + extra, out=tmp_path / f"root{index}")
        authority = _record(other)["authentication_authority"]
        assert authority == [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]


def test_the_lab_inputs_of_macos_27_carry_the_versions_of_the_images_os(tmp_path: Path) -> None:
    config = parse_config(LAB / "account.conf")
    assert (config.name, config.uid, config.autologin) == ("dtv", 501, True)
    # the stamps of the image's OS: ProductVersion and ProductBuildVersion of its SystemVersion
    assert (config.product_version, config.build_version) == ("27.2.1", "26B131")
    assert not config.secure_token_disabled  # the lab keeps the form measured on 13.5
    out, manifest, paths = tmp_path / "root", tmp_path / "owners.tsv", tmp_path / "paths.txt"
    code = main(
        [
            "--config",
            str(LAB / "account.conf"),
            "--out",
            str(out),
            "--manifest-out",
            str(manifest),
            "--paths-out",
            str(paths),
            "--loginwindow-plist",
            str(LAB / "loginwindow.plist"),
        ]
    )
    assert code == 0
    setup = plistlib.loads(
        (out / "Users/dtv/Library/Preferences/com.apple.SetupAssistant.plist").read_bytes()
    )
    for key in (
        "LastSeenCloudProductVersion",
        "LastSeenSyncProductVersion",
        "LastPreLoginTasksPerformedVersion",
    ):
        assert setup[key] == "27.2.1", key
    assert setup["LastSeenBuddyBuildVersion"] == "26B131"
    assert setup["LastPreLoginTasksPerformedBuild"] == "26B131"
    # the merged loginwindow plist: the lab's two stamps of the image's OS, and the autologin keys
    merged = plistlib.loads((out / "Library/Preferences/com.apple.loginwindow.plist").read_bytes())
    assert merged == {
        "BuildVersionStampAsString": "26B131",
        "SystemVersionStampAsString": "27.2.1",
        "autoLoginUser": "dtv",
        "autoLoginUserUID": 501,
    }
    lines = manifest.read_text().splitlines()
    assert SETUP_DONE_LINE in lines and SKIP_BUDDY_LINE in lines
    assert paths.read_text().splitlines() == [line.split("\t")[0] for line in lines]


def test_the_manifest_and_the_paths_file(tmp_path: Path) -> None:
    _code, _out, manifest, paths = _run(tmp_path, BASE_CONFIG)
    assert manifest.read_text().splitlines() == EXPECTED_MANIFEST
    assert paths.read_text().splitlines() == [line.split("\t")[0] for line in EXPECTED_MANIFEST]
    # parent directories the tool created only to reach the account are not listed
    listed = paths.read_text().splitlines()
    for parent in ("/Users", "/private", "/private/etc", "/Library", "/Library/Preferences"):
        assert parent not in listed
    assert listed == sorted(listed)


def test_the_modes_on_disk_match_the_manifest(tmp_path: Path) -> None:
    _code, out, manifest, _paths = _run(tmp_path, BASE_CONFIG)
    for line in manifest.read_text().splitlines():
        guest, _uid, _gid, mode = line.split("\t")
        info = os.stat(out / guest.lstrip("/"))
        assert stat.S_IMODE(info.st_mode) == int(mode, 8), guest
    # spot checks of the spec's modes
    assert stat.S_IMODE(os.stat(out / "Users/dtv").st_mode) == 0o755
    assert stat.S_IMODE(os.stat(out / "Users/dtv/Public").st_mode) == 0o755
    assert stat.S_IMODE(os.stat(out / "Users/dtv/Library").st_mode) == 0o700
    assert stat.S_IMODE(os.stat(out / "private/etc/kcpassword").st_mode) == 0o600
    assert stat.S_IMODE(os.stat(out / SETUP_DONE_GUEST.lstrip("/")).st_mode) == 0o644
    assert stat.S_IMODE(os.stat(out / "Users/dtv/.skipbuddy").st_mode) == 0o600
    assert (
        stat.S_IMODE(os.stat(out / "Library/Preferences/com.apple.loginwindow.plist").st_mode)
        == 0o644
    )


def test_the_config_defaults(tmp_path: Path) -> None:
    config = "name=lab_user\nuid=60000\npassword=pw\n"  # no gid/realname/shell/versions/autologin
    code, out, manifest, _paths = _run(tmp_path, config, loginwindow=False)
    assert code == 0
    record = _record(out, "lab_user")
    assert record["gid"] == ["20"]
    assert record["realname"] == ["lab_user"]  # defaults to the name
    assert record["shell"] == ["/bin/bash"]
    assert record["home"] == ["/Users/lab_user"]
    assert record["uid"] == ["60000"]
    plist = plistlib.loads(
        (out / "Users/lab_user/Library/Preferences/com.apple.SetupAssistant.plist").read_bytes()
    )
    assert plist["LastSeenCloudProductVersion"] == "13.5"
    assert plist["LastSeenBuddyBuildVersion"] == "22G74"
    assert "lab_user" in manifest.read_text()


def test_config_errors_name_their_line_and_exit_2(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    cases = [
        # (config text, expected fragments of the stderr message)
        ("name=dtv\nuid=501\n", ["missing required key", "'password'"]),
        ("name=dtv\nuid=500\npassword=x\n", [":2:", "501..60000"]),
        ("name=dtv\nuid=abc\npassword=x\n", [":2:", "not a decimal integer"]),
        ("name=9dtv\nuid=501\npassword=x\n", [":1:", "name"]),
        ("name=dtv\nuid=501\npassword=x\nfoo=bar\n", [":4:", "unknown key", "'foo'"]),
        ("name=dtv\nuid=501\npassword=x\nno equals sign\n", [":4:", "malformed line"]),
        ("name=dtv\nuid=501\npassword=\n", [":3:", "password is empty"]),
        ("name=dtv\nuid=501\npassword=pâss\n", [":3:", "printable"]),
        ("name=dtv\nuid=501\npassword=x\nshell=bin/bash\n", [":4:", "not an absolute path"]),
        ("name=dtv\nuid=501\npassword=x\nautologin=maybe\n", [":4:", "yes nor no"]),
        ("name=dtv\nuid=501\npassword=x\nsecure_token_disabled=maybe\n", [":4:", "yes nor no"]),
        ("name=dtv\nuid=501\npassword=x\nname=other\n", [":4:", "duplicate key"]),
        ("name=dtv\nuid=501\ngid=-1\npassword=x\n", [":3:", "not a decimal integer"]),
        ("# comment\n\nname=dtv\nuid=501\npassword=x\n", []),  # comments and blanks are fine
    ]
    for index, (text, fragments) in enumerate(cases):
        config = tmp_path / f"case{index}.conf"
        config.write_text(text, encoding="utf-8")
        out = tmp_path / f"out{index}"
        code = main(
            [
                "--config",
                str(config),
                "--out",
                str(out),
                "--manifest-out",
                str(tmp_path / f"m{index}.tsv"),
                "--paths-out",
                str(tmp_path / f"p{index}.txt"),
            ]
        )
        error = capsys.readouterr().err
        if fragments:
            assert code == 2, (text, error)
            assert "error:" in error, (text, error)
            for fragment in fragments:
                assert fragment in error, (text, fragment, error)
            assert not out.exists()  # refused before writing anything
        else:
            assert code == 0, (text, error)
    # a missing config file is an error too
    assert (
        main(
            [
                "--config",
                str(tmp_path / "absent.conf"),
                "--out",
                str(tmp_path / "o"),
                "--manifest-out",
                str(tmp_path / "m.tsv"),
                "--paths-out",
                str(tmp_path / "p.txt"),
            ]
        )
        == 2
    )
    assert "not a file" in capsys.readouterr().err
    # parse_config raises the same errors as exceptions
    config = tmp_path / "bad.conf"
    config.write_text("name=dtv\nuid=501\npassword=x\nwhat\n")
    with pytest.raises(AccountError, match=r"bad\.conf:4"):
        parse_config(config)


def test_a_non_empty_out_directory_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "root"
    (out / "Users").mkdir(parents=True)
    (out / "Users/keep").write_text("mine\n")
    code, _out, _m, _p = _run(tmp_path, BASE_CONFIG, out=out)
    assert code == 2
    error = capsys.readouterr().err
    assert "error:" in error and str(out) in error and "not empty" in error
    assert (out / "Users/keep").read_text() == "mine\n"  # untouched
    # an existing empty directory is fine
    empty = tmp_path / "empty"
    empty.mkdir()
    code, _out, _m, _p = _run(tmp_path, BASE_CONFIG, out=empty)
    assert code == 0
    assert (empty / "private/var/db/dslocal/nodes/Default/users/dtv.plist").is_file()


def test_salt_hex_and_iterations_are_checked(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    bad = (["--salt-hex", "00" * 31], ["--salt-hex", "zz" * 32], ["--iterations", "999"])
    for index, extra in enumerate(bad):
        code, _out, _m, _p = _run(tmp_path, BASE_CONFIG, *extra, out=tmp_path / f"o{index}")
        assert code == 2, extra
        assert "error:" in capsys.readouterr().err
    code, out, _m, _p = _run(
        tmp_path, BASE_CONFIG, "--salt-hex", "ff" * 32, "--iterations", "1000", out=tmp_path / "ok"
    )
    assert code == 0
    entry = plistlib.loads(_record(out)["ShadowHashData"][0])["SALTED-SHA512-PBKDF2"]
    assert entry["salt"] == b"\xff" * 32 and entry["iterations"] == 1000
