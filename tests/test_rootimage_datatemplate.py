"""``tools.rootimage.datatemplate`` on a synthetic volume built under tmp_path.

No Apple byte: the volume is a directory of text files, a symlink and a fake
``sbin/mount`` the tests write themselves, with their own tiny invented
``passwd`` and ``group``.  The tests pin the paths and dirs lists, the unreadable
report, the dslocal user and group records (loaded back from the binary plists),
the generateduids, ``master.passwd``'s exact lines and mode, the marker, the
mount shim, the refusals and the ``--json`` counts.
"""

from __future__ import annotations

import json
import os
import plistlib
import stat
from pathlib import Path

import pytest

from tools.rootimage.datatemplate import (
    DataTemplateError,
    group_generateduid,
    main,
    parse_group,
    parse_passwd,
    user_generateduid,
)

# Invented accounts, not Apple's: a comment, a blank line, uid 0, uid 266, uid -2.
PASSWD = (
    "# a comment in the template's passwd\n"
    "\n"
    "root:*:0:0:System Administrator:/var/root:/bin/sh\n"
    "labuser:*:266:20:Lab User:/Users/labuser:/bin/sh\n"
    "nobody:*:-2:-2:Unprivileged User:/var/empty:/usr/bin/false\n"
)

# Invented groups: one with members (and empty member fields), one with one
# member, one with none.
GROUP = (
    "# a comment in the template's group\n"
    "wheel:*:0:root,,labuser,\n"
    "staff:*:20:labuser\n"
    "nogroup:*:99:\n"
)

# The template's readable files and symlinks of make_volume, sorted.
TEMPLATE_PATHS = [
    "/private/etc/group",
    "/private/etc/hosts",
    "/private/etc/hosts-link",
    "/private/etc/passwd",
    "/private/var/db/sub/file",
]

# The files the tool writes under --out, sorted.
WRITTEN_PATHS = [
    "/private/etc/dtv-dslocal-reconstructed",
    "/private/etc/master.passwd",
    "/private/var/db/dslocal/nodes/Default/groups/nogroup.plist",
    "/private/var/db/dslocal/nodes/Default/groups/staff.plist",
    "/private/var/db/dslocal/nodes/Default/groups/wheel.plist",
    "/private/var/db/dslocal/nodes/Default/users/labuser.plist",
    "/private/var/db/dslocal/nodes/Default/users/nobody.plist",
    "/private/var/db/dslocal/nodes/Default/users/root.plist",
]

# --dirs-out of a run on make_volume: the template's directories, the fixed set
# and the node directories, sorted.
EXPECTED_DIRS = [
    "/System/Volumes/Data",
    "/System/Volumes/Preboot",
    "/Users",
    "/Volumes",
    "/dev",
    "/private/etc",
    "/private/tmp",
    "/private/var",
    "/private/var/db",
    "/private/var/db/dslocal",
    "/private/var/db/dslocal/nodes",
    "/private/var/db/dslocal/nodes/Default",
    "/private/var/db/dslocal/nodes/Default/aliases",
    "/private/var/db/dslocal/nodes/Default/computers",
    "/private/var/db/dslocal/nodes/Default/groups",
    "/private/var/db/dslocal/nodes/Default/networks",
    "/private/var/db/dslocal/nodes/Default/users",
    "/private/var/db/sub",
    "/private/var/log",
    "/private/var/run",
    "/private/var/tmp",
]

EXPECTED_MASTER_PASSWD = (
    "# a comment in the template's passwd\n"
    "root:*:0:0::0:0:System Administrator:/var/root:/bin/sh\n"
    "labuser:*:266:20::0:0:Lab User:/Users/labuser:/bin/sh\n"
    "nobody:*:-2:-2::0:0:Unprivileged User:/var/empty:/usr/bin/false\n"
)


def make_volume(tmp_path: Path) -> Path:
    """A synthetic read-only system volume: the Data template and ``sbin/mount``."""
    volume = tmp_path / "os"
    etc = volume / "System/Library/Templates/Data/private/etc"
    var = volume / "System/Library/Templates/Data/private/var"
    etc.mkdir(parents=True)
    (var / "db" / "sub").mkdir(parents=True)
    (etc / "passwd").write_text(PASSWD, encoding="utf-8")
    (etc / "group").write_text(GROUP, encoding="utf-8")
    (etc / "hosts").write_text("127.0.0.1\tlocalhost\n", encoding="utf-8")
    (etc / "hosts-link").symlink_to("hosts")
    (var / "db" / "sub" / "file").write_text("a var file\n", encoding="utf-8")
    (volume / "sbin").mkdir(parents=True)
    (volume / "sbin/mount").write_bytes(b"#!/bin/mount-real\n")
    return volume


class Run:
    """The output files of one run, and the argv that writes them."""

    def __init__(self, tmp_path: Path, name: str = "") -> None:
        self.out = tmp_path / f"out{name}"
        self.paths = tmp_path / f"paths{name}.txt"
        self.dirs = tmp_path / f"dirs{name}.txt"
        self.unreadable = tmp_path / f"unreadable{name}.txt"

    def argv(self, volume: Path, *extra: str) -> list[str]:
        return [
            "--os",
            str(volume),
            "--out",
            str(self.out),
            "--paths-out",
            str(self.paths),
            "--dirs-out",
            str(self.dirs),
            "--unreadable-out",
            str(self.unreadable),
            *extra,
        ]

    def read(self, path: Path) -> list[str]:
        return path.read_text(encoding="utf-8").splitlines()


def run(tmp_path: Path, *extra: str, volume: Path | None = None, name: str = "") -> tuple[int, Run]:
    """Build a synthetic volume (or take ``volume``) and run the tool on it."""
    if volume is None:
        volume = make_volume(tmp_path)
    result = Run(tmp_path, name)
    code = main(result.argv(volume, *extra))
    return code, result


def record(out: Path, kind: str, name: str) -> tuple[bytes, dict]:
    """The raw bytes and the parsed plist of one node record."""
    path = out / f"private/var/db/dslocal/nodes/Default/{kind}/{name}.plist"
    raw = path.read_bytes()
    return raw, plistlib.loads(raw)


def test_paths_out_template_files_then_our_files(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    assert result.read(result.paths) == TEMPLATE_PATHS + WRITTEN_PATHS


def test_dirs_out_template_dirs_fixed_set_and_node_dirs(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    assert result.read(result.dirs) == EXPECTED_DIRS
    assert result.read(result.unreadable) == []


def test_node_directories_exist_on_disk_and_every_directory_is_0755(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    for directory in EXPECTED_DIRS:
        if directory.startswith("/private/var/db/dslocal"):
            host = result.out / directory.lstrip("/")
            assert host.is_dir(), directory
    for dirpath, _dirnames, _filenames in os.walk(result.out):
        assert stat.S_IMODE(os.stat(dirpath).st_mode) == 0o755, dirpath


def test_user_records_exact_keys_and_values(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    raw, root = record(result.out, "users", "root")
    assert raw.startswith(b"bplist00")  # a binary plist
    assert root == {
        "name": ["root"],
        "uid": ["0"],
        "gid": ["0"],
        "realname": ["System Administrator"],
        "home": ["/var/root"],
        "shell": ["/bin/sh"],
        "passwd": ["*"],
        "generateduid": ["FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000"],
    }
    _raw, labuser = record(result.out, "users", "labuser")
    assert labuser == {
        "name": ["labuser"],
        "uid": ["266"],
        "gid": ["20"],
        "realname": ["Lab User"],
        "home": ["/Users/labuser"],
        "shell": ["/bin/sh"],
        "passwd": ["*"],
        "generateduid": ["FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000010A"],
    }
    for name in ("root", "labuser", "nobody"):
        raw, plist = record(result.out, "users", name)
        assert raw.startswith(b"bplist00")
        for value in plist.values():
            assert isinstance(value, list)
            assert all(isinstance(item, str) for item in value), name
        record_path = result.out / f"private/var/db/dslocal/nodes/Default/users/{name}.plist"
        mode = stat.S_IMODE(os.stat(record_path).st_mode)
        assert mode == 0o644, name


def test_generateduid_for_uid_0_266_and_minus_2(tmp_path: Path) -> None:
    assert user_generateduid(0) == "FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000"
    assert user_generateduid(266) == "FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000010A"
    assert user_generateduid(-2) == "FFFFEEEE-DDDD-CCCC-BBBB-AAAAFFFFFFFE"  # wraps
    assert group_generateduid(0) == "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000000"
    assert group_generateduid(20) == "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000014"
    code, result = run(tmp_path)
    assert code == 0
    _raw, nobody = record(result.out, "users", "nobody")
    assert nobody["generateduid"] == ["FFFFEEEE-DDDD-CCCC-BBBB-AAAAFFFFFFFE"]
    assert nobody["uid"] == ["-2"] and nobody["gid"] == ["-2"]


def test_group_records_with_and_without_members(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    _raw, wheel = record(result.out, "groups", "wheel")
    assert wheel == {
        "name": ["wheel"],
        "gid": ["0"],
        "passwd": ["*"],
        "realname": ["wheel"],
        "generateduid": ["ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000000"],
        "users": ["root", "labuser"],  # the empty member fields are dropped
    }
    _raw, staff = record(result.out, "groups", "staff")
    assert staff["users"] == ["labuser"]
    assert staff["generateduid"] == ["ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000014"]
    _raw, nogroup = record(result.out, "groups", "nogroup")
    assert nogroup == {  # no members: no users key at all
        "name": ["nogroup"],
        "gid": ["99"],
        "passwd": ["*"],
        "realname": ["nogroup"],
        "generateduid": ["ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000063"],
    }
    assert "users" not in nogroup


def test_comment_and_blank_lines_are_skipped(tmp_path: Path) -> None:
    volume = make_volume(tmp_path)
    items = parse_passwd(volume / "System/Library/Templates/Data/private/etc/passwd")
    accounts = [item.entry for item in items if item.entry is not None]
    comments = [item for item in items if item.entry is None]
    assert [entry.name for entry in accounts] == ["root", "labuser", "nobody"]
    assert len(comments) == 1 and comments[0].raw == "# a comment in the template's passwd"
    assert all(item.raw != "" for item in items)  # the blank line is dropped entirely
    groups = parse_group(volume / "System/Library/Templates/Data/private/etc/group")
    assert [(entry.name, entry.gid, entry.members) for entry in groups] == [
        ("wheel", 0, ["root", "labuser"]),
        ("staff", 20, ["labuser"]),
        ("nogroup", 99, []),
    ]
    code, result = run(tmp_path, volume=volume)
    assert code == 0
    users_dir = result.out / "private/var/db/dslocal/nodes/Default/users"
    users = sorted(path.name for path in users_dir.iterdir())
    assert users == ["labuser.plist", "nobody.plist", "root.plist"]  # no plist for the comment


def test_master_passwd_exact_lines_and_mode_0600(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    path = result.out / "private/etc/master.passwd"
    assert path.read_text(encoding="utf-8") == EXPECTED_MASTER_PASSWD
    assert stat.S_IMODE(os.stat(path).st_mode) == 0o600


def test_the_marker_names_the_tool_q139_and_the_counts(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    path = result.out / "private/etc/dtv-dslocal-reconstructed"
    text = path.read_text(encoding="utf-8")
    assert "tools.rootimage.datatemplate" in text
    assert "/private/var/db/dslocal/nodes/Default" in text
    assert "/private/etc/master.passwd" in text
    assert "Q139" in text
    assert "reconstruction" in text
    assert "Apple's files" in text  # ... not Apple's files (wrapped over two lines)
    assert "have not been" in text  # Apple's node and master.passwd have not been read
    assert "Users written: 3" in text
    assert "Groups written: 3" in text
    assert stat.S_IMODE(os.stat(path).st_mode) == 0o644


def test_mount_shim_writes_both_files_with_modes_and_paths(tmp_path: Path) -> None:
    volume = make_volume(tmp_path)
    shim = tmp_path / "mount-shim.sh"
    shim.write_bytes(b"#!/bin/sh\necho shim\n")
    code, result = run(tmp_path, "--mount-shim", str(shim), "--json", volume=volume)
    assert code == 0
    mount = result.out / "sbin/mount"
    mount_real = result.out / "sbin/mount.real"
    assert mount.read_bytes() == b"#!/bin/sh\necho shim\n"
    assert mount_real.read_bytes() == b"#!/bin/mount-real\n"  # the volume's sbin/mount
    assert stat.S_IMODE(os.stat(mount).st_mode) == 0o755
    assert stat.S_IMODE(os.stat(mount_real).st_mode) == 0o755
    assert result.read(result.paths) == TEMPLATE_PATHS + WRITTEN_PATHS + [
        "/sbin/mount",
        "/sbin/mount.real",
    ]


def test_without_mount_shim_no_sbin_is_written(tmp_path: Path) -> None:
    code, result = run(tmp_path)
    assert code == 0
    assert not (result.out / "sbin").exists()
    assert not any(path.startswith("/sbin") for path in result.read(result.paths))


@pytest.mark.skipif(os.geteuid() == 0, reason="root can read anything")
def test_unreadable_file_and_directory_are_reported_and_skipped(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = make_volume(tmp_path)
    etc = volume / "System/Library/Templates/Data/private/etc"
    var = volume / "System/Library/Templates/Data/private/var"
    locked = etc / "locked"
    locked.write_text("secret\n", encoding="utf-8")
    os.chmod(locked, 0o000)
    (etc / "locked-link").symlink_to("locked")  # a symlink is readable whatever it points at
    lockeddir = var / "lockeddir"
    lockeddir.mkdir()
    (lockeddir / "inside").write_text("hidden\n", encoding="utf-8")
    os.chmod(lockeddir, 0o000)
    code, result = run(tmp_path, "--json", volume=volume)
    assert code == 0
    assert result.read(result.unreadable) == ["/private/etc/locked", "/private/var/lockeddir"]
    paths = result.read(result.paths)
    assert "/private/etc/locked" not in paths
    assert "/private/etc/locked-link" in paths  # the symlink itself is listed
    assert "/private/var/lockeddir/inside" not in paths  # not walked
    dirs = result.read(result.dirs)
    assert "/private/var/lockeddir" not in dirs
    counts = json.loads(capsys.readouterr().out)
    assert counts["unreadable"] == 2
    assert counts["template_files"] == len(TEMPLATE_PATHS) + 1  # + the locked-link symlink
    assert counts["template_dirs"] == 4


def test_a_non_empty_out_is_refused_and_an_empty_one_is_fine(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = make_volume(tmp_path)
    occupied = tmp_path / "occupied"
    (occupied / "keep").mkdir(parents=True)
    (occupied / "keep/file").write_text("mine\n", encoding="utf-8")
    code = main(
        [
            "--os",
            str(volume),
            "--out",
            str(occupied),
            "--paths-out",
            str(tmp_path / "p.txt"),
            "--dirs-out",
            str(tmp_path / "d.txt"),
        ]
    )
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and str(occupied) in error and "not empty" in error
    assert (occupied / "keep/file").read_text(encoding="utf-8") == "mine\n"  # untouched
    empty = tmp_path / "empty"
    empty.mkdir()
    code = main(
        [
            "--os",
            str(volume),
            "--out",
            str(empty),
            "--paths-out",
            str(tmp_path / "p2.txt"),
            "--dirs-out",
            str(tmp_path / "d2.txt"),
        ]
    )
    assert code == 0
    assert (empty / "private/etc/master.passwd").is_file()


def test_a_malformed_passwd_line_is_refused_with_its_line_number(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = make_volume(tmp_path)
    passwd = volume / "System/Library/Templates/Data/private/etc/passwd"
    broken_line = len(PASSWD.splitlines()) + 1
    passwd.write_text(PASSWD + "broken:*:1:2:oops\n", encoding="utf-8")  # 5 fields
    out = tmp_path / "out"
    code = main(
        [
            "--os",
            str(volume),
            "--out",
            str(out),
            "--paths-out",
            str(tmp_path / "p.txt"),
            "--dirs-out",
            str(tmp_path / "d.txt"),
        ]
    )
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and str(passwd) in error and f":{broken_line}:" in error
    assert not out.exists()  # refused before writing anything
    with pytest.raises(DataTemplateError, match=rf":{broken_line}:"):
        parse_passwd(passwd)


def test_a_malformed_group_line_is_refused_with_its_line_number(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = make_volume(tmp_path)
    group = volume / "System/Library/Templates/Data/private/etc/group"
    broken_line = len(GROUP.splitlines()) + 1
    group.write_text(GROUP + "bad:*:1\n", encoding="utf-8")  # 3 fields
    out = tmp_path / "out"
    code = main(
        [
            "--os",
            str(volume),
            "--out",
            str(out),
            "--paths-out",
            str(tmp_path / "p.txt"),
            "--dirs-out",
            str(tmp_path / "d.txt"),
        ]
    )
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and str(group) in error and f":{broken_line}:" in error
    assert not out.exists()
    with pytest.raises(DataTemplateError, match=rf":{broken_line}:"):
        parse_group(group)


def test_json_counts(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    code, _result = run(tmp_path, "--json")
    assert code == 0
    counts = json.loads(capsys.readouterr().out)
    assert counts == {
        "template_files": 5,
        "template_dirs": 4,
        "unreadable": 0,
        "users": 3,
        "groups": 3,
        "mount_shim": 0,
    }


def test_the_summary_line_without_json(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    code, _result = run(tmp_path)
    assert code == 0
    lines = capsys.readouterr().out.splitlines()
    assert len(lines) == 1
    assert "datatemplate:" in lines[0]
    assert "5 template file(s)" in lines[0]
    assert "4 template dir(s)" in lines[0]
    assert "3 user(s), 3 group(s)" in lines[0]
    assert "mount shim: no" in lines[0]


def test_missing_os_missing_template_and_missing_mount_shim_are_errors(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    argv_tail = ["--paths-out", str(tmp_path / "p.txt"), "--dirs-out", str(tmp_path / "d.txt")]
    # a missing --os directory
    code = main(["--os", str(tmp_path / "absent"), "--out", str(tmp_path / "o1"), *argv_tail])
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and "absent" in error
    # a volume without the Data template
    bare = tmp_path / "bare"
    (bare / "sbin").mkdir(parents=True)
    code = main(["--os", str(bare), "--out", str(tmp_path / "o2"), *argv_tail])
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and "template" in error
    assert not (tmp_path / "o2").exists()
    # a missing --mount-shim file
    volume = make_volume(tmp_path)
    code, _result = run(tmp_path, "--mount-shim", str(tmp_path / "nope"), volume=volume)
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and "nope" in error
