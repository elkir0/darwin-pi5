"""tools/guest-update: protect-data.sh, isc-volumes.sh and vaults.sh, each in a box.

The three scripts run in the guest as root, with SIP off; here each runs in a box: a copy of
the script under a temporary directory, its absolute paths moved into the box, and stand-ins
for the commands that would touch the real system (``find``, ``xattr``, ``chflags``,
``diskutil``, ``mount``, ``perl``, ``newfs_apfs``, ``sysctl``, ``sync``) in a
``bin`` directory put first in PATH, plus ``umount-xart`` where isc-volumes.sh calls it by
path. A stand-in finds its box through the BOX environment variable and refuses to run
without one. Every stand-in appends its name and arguments, tab-separated, to the box's
``calls`` log, so a test can read back what ran and in which order. ``mv`` in vaults.sh is
the real one, but only on folders inside the box. Nothing runs outside a box, never with
sudo, and no real disk or volume is touched.
"""

from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
GUEST = ROOT / "tools" / "guest-update"

pytestmark = pytest.mark.skipif(
    sys.platform != "darwin", reason="the scripts run in the macOS guest"
)

# Canned ``diskutil list``: an ordinary Apple_APFS container, and the small Apple_APFS_ISC
# partition (physical store disk3s5) whose APFS container is disk5. Only what the script
# parses is load-bearing: the Apple_APFS_ISC word, "Container disk5" and the last field.
DISKUTIL_LIST = """\
/dev/disk0 (internal, physical):
   #:                       TYPE NAME                    SIZE       IDENTIFIER
   0:      GUID_partition_scheme                         *128.0 GB   disk0
   1:                        EFI EFI                     209.7 MB   disk0s1
   2:                 Apple_APFS Container disk1         127.9 GB   disk0s2

/dev/disk3 (internal, physical):
   #:                       TYPE NAME                    SIZE       IDENTIFIER
   0:      GUID_partition_scheme                          *64.0 GB   disk3
   1:                        EFI EFI                     209.7 MB   disk3s1
   2:                  Apple_APFS_ISC Container disk5     524.3 MB   disk3s5
"""

DISKUTIL_LIST_NO_ISC = """\
/dev/disk0 (internal, physical):
   #:                       TYPE NAME                    SIZE       IDENTIFIER
   0:      GUID_partition_scheme                         *128.0 GB   disk0
   1:                        EFI EFI                     209.7 MB   disk0s1
   2:                 Apple_APFS Container disk1         127.9 GB   disk0s2
"""

# Canned ``mount``: the xART volume of container disk5 is mounted at /System/Volumes/xarts.
MOUNT_TABLE = """\
/dev/disk1s1 on / (apfs, local, read-only, journaled)
/dev/disk5s1 on /System/Volumes/xarts (apfs, local, journaled, nobrowse)
"""

# Canned ``diskutil apfs list`` for container disk5, one per scenario. Only the
# "Volume Disk (Role)" lines carrying (Preboot) or (Hardware) are parsed.
APFS_NONE = """\
+-- Container disk5
    +-> Volume disk5s1
        Name:                      xART
        Mount Point:               /System/Volumes/xarts
"""

APFS_PREBOOT = """\
+-- Container disk5
    +-> Volume disk5s1
        Name:                      xART
        Mount Point:               /System/Volumes/xarts
    +-> Volume disk5s2
        APFS Volume Disk (Role):   disk5s2 (Preboot)
        Name:                      iSCPreboot
"""

APFS_BOTH = """\
+-- Container disk5
    +-> Volume disk5s1
        Name:                      xART
        Mount Point:               /System/Volumes/xarts
    +-> Volume disk5s2
        APFS Volume Disk (Role):   disk5s2 (Preboot)
        Name:                      iSCPreboot
    +-> Volume disk5s3
        APFS Volume Disk (Role):   disk5s3 (Hardware)
        Name:                      Hardware
"""

# 0x3F is 63: bit 16, Apple's Sandbox (dtvapplesec=0x10), is on.
BOOTARGS_SANDBOX_ON = "cpus=4 dtvapplesec=0x3F x=1"

# The stand-ins are /bin/sh scripts that find their box through $BOX and stop dead without
# it. Each sources logcall.sh and logs its name and arguments before its canned work, so the
# calls log holds one tab-separated row per call, in order; an argument with spaces stays
# one field. find answers the three forms the scripts use and defers the rest to the real
# find, which only ever sees paths inside the box.
LOGCALL = """\
logcall() {
	name=$1
	shift
	{
		printf '%s' "$name"
		for arg in "$@"; do printf '\\t%s' "$arg"; done
		printf '\\n'
	} >> "$BOX/calls"
}
"""

FIND = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall find "$@"
case " $* " in
*" -xattrname "*)
	/bin/cat "$BOX/find-xattrname"
	;;
*" -print0"*)
	/bin/cat "$BOX/find-restricted"
	;;
*" +datavault "*)
	/bin/cat "$BOX/find-datavault"
	;;
*)
	exec /usr/bin/find "$@"
	;;
esac
"""

# xattr answers from a db of "path<TAB>value" lines. A -wx write is remembered in the db,
# unless the path is listed in xattr-refuse; -p only answers with its status.
XATTR = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall xattr "$@"
db="$BOX/xattr-db"
case $1 in
-px)
	/usr/bin/awk -F '\\t' -v p="$3" '$1==p{v=$2;f=1}END{if(!f)exit 1;print v}' "$db"
	;;
-p)
	/usr/bin/awk -F '\\t' -v p="$3" '$1==p{f=1}END{exit !f}' "$db"
	;;
-wx)
	if [ -f "$BOX/xattr-refuse" ] && /usr/bin/grep -qF -x "$4" "$BOX/xattr-refuse"; then
		exit 1
	fi
	/usr/bin/awk -F '\\t' -v p="$4" '$1!=p' "$db" > "$db.tmp"
	printf '%s\\t%s\\n' "$4" "$3" >> "$db.tmp"
	/bin/mv "$db.tmp" "$db"
	;;
esac
"""

CHFLAGS = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall chflags "$@"
[ -f "$BOX/chflags-fail" ] && exit 1
exit 0
"""

SYNC = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall sync "$@"
exit 0
"""

DISKUTIL = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall diskutil "$@"
case $1 in
list)
	/bin/cat "$BOX/diskutil-list"
	;;
apfs)
	/bin/cat "$BOX/diskutil-apfs-list"
	;;
esac
"""

MOUNT = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall mount "$@"
if [ $# -eq 0 ]; then
	/bin/cat "$BOX/mount-table"
fi
exit 0
"""

PERL = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall perl "$@"
[ -f "$BOX/perl-fail" ] && exit 1
exit 0
"""

NEWFS_APFS = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall newfs_apfs "$@"
exit 0
"""

UMOUNT_XART = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall umount-xart "$@"
[ -f "$BOX/umount-fail" ] && exit 1
exit 0
"""

SYSCTL = """\
: "${BOX:?BOX is not set}"
. "$BOX/logcall.sh"
logcall sysctl "$@"
/bin/cat "$BOX/bootargs"
"""

_cache: Path | None = None


@pytest.fixture(scope="module", autouse=True)
def _stand_in_cache(tmp_path_factory: pytest.TempPathFactory) -> None:
    """One directory per session, on the same volume as the boxes, for the stand-in cache."""
    global _cache
    _cache = tmp_path_factory.mktemp("stand-ins")


def tool(box: Path, name: str, body: str, folder: str = "bin") -> None:
    """Install a stand-in command in the box, hardlinked from the session's cache.

    macOS scans a new executable file on its first exec, which costs ~0.2 s here; the cache
    holds one file per stand-in body, so that scan is paid once per session and every box
    links to the already-scanned inode instead of paying it again.
    """
    assert _cache is not None, "the stand-in cache is set up by a pytest fixture"
    text = f"#!/bin/sh\n{body}"
    cached = _cache / hashlib.sha1(text.encode()).hexdigest()
    if not cached.exists():
        cached.write_text(text)
        cached.chmod(0o755)
    os.link(cached, box / folder / name)


def make_box(tmp_path: Path) -> Path:
    """The box's skeleton: bin and tmp directories and the logcall.sh stand-ins source."""
    box = tmp_path / "box"
    (box / "bin").mkdir(parents=True)
    (box / "tmp").mkdir()
    (box / "logcall.sh").write_text(LOGCALL)
    return box


def mark_guest(box: Path, on: bool = True) -> None:
    if on:
        (box / "root/usr/local/libexec/dtv").mkdir(parents=True)


def rewrite(box: Path, script: str, pairs: tuple[tuple[str, str], ...]) -> None:
    """Copy a script into the box, each of its absolute paths moved inside the box."""
    text = (GUEST / script).read_text()
    for old, new in pairs:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    (box / script).write_text(text)


def protect_box(tmp_path: Path, guest: bool = True) -> Path:
    box = make_box(tmp_path)
    template = box / "root/System/Library/Templates/Data"
    data = box / "root/System/Volumes/Data"
    template.mkdir(parents=True)
    data.mkdir(parents=True)
    mark_guest(box, guest)
    (box / "xattr-db").write_text("")
    (box / "find-xattrname").write_text("")
    (box / "find-restricted").write_bytes(b"")
    for name, body in (
        ("find", FIND),
        ("xattr", XATTR),
        ("chflags", CHFLAGS),
        ("sync", SYNC),
    ):
        tool(box, name, body)
    rewrite(
        box,
        "protect-data.sh",
        (
            ("T=/System/Library/Templates/Data", f"T={template}"),
            ("D=${1:-/System/Volumes/Data}", f"D=${{1:-{data}}}"),
            ("[ -d /usr/local/libexec/dtv ]", f"[ -d {box}/root/usr/local/libexec/dtv ]"),
            ("/private/var/tmp", str(box / "tmp")),
        ),
    )
    return box


def isc_box(tmp_path: Path, guest: bool = True) -> Path:
    box = make_box(tmp_path)
    libexec = box / "libexec"
    libexec.mkdir()
    mark_guest(box, guest)
    shutil.copy(GUEST / "isc-maxfs.pl", libexec / "isc-maxfs.pl")
    for name, body in (
        ("diskutil", DISKUTIL),
        ("mount", MOUNT),
        ("perl", PERL),
        ("newfs_apfs", NEWFS_APFS),
        ("sync", SYNC),
    ):
        tool(box, name, body)
    tool(box, "umount-xart", UMOUNT_XART, folder="libexec")
    rewrite(
        box,
        "isc-volumes.sh",
        (("[ -d /usr/local/libexec/dtv ]", f"[ -d {box}/root/usr/local/libexec/dtv ]"),),
    )
    return box


def vaults_box(
    tmp_path: Path,
    guest: bool = True,
    bootargs: str = BOOTARGS_SANDBOX_ON,
) -> Path:
    box = make_box(tmp_path)
    data = box / "root/System/Volumes/Data"
    data.mkdir(parents=True)
    mark_guest(box, guest)
    (box / "xattr-db").write_text("")
    (box / "find-datavault").write_text("")
    (box / "bootargs").write_text(bootargs + "\n")
    for name, body in (
        ("sysctl", SYSCTL),
        ("find", FIND),
        ("xattr", XATTR),
        ("chflags", CHFLAGS),
        ("sync", SYNC),
    ):
        tool(box, name, body)
    rewrite(
        box,
        "vaults.sh",
        (
            ("D=${1:-/System/Volumes/Data}", f"D=${{1:-{data}}}"),
            ("[ -d /usr/local/libexec/dtv ]", f"[ -d {box}/root/usr/local/libexec/dtv ]"),
            ("/private/var/tmp", str(box / "tmp")),
        ),
    )
    return box


def run(box: Path, script: str, *args: str) -> subprocess.CompletedProcess[str]:
    """Run the boxed script with the stand-ins first in PATH; the box's tmp stays empty."""
    env = dict(os.environ)
    env["PATH"] = f"{box}/bin:/usr/bin:/bin:/usr/sbin:/sbin"
    env["TMPDIR"] = str(box / "tmp")
    env["BOX"] = str(box)
    done = subprocess.run(
        ["/bin/sh", str(box / script), *args],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
        env=env,
        stdin=subprocess.DEVNULL,
    )
    assert list((box / "tmp").iterdir()) == [], "its temporary directory stays clean"
    return done


def calls(box: Path, name: str | None = None) -> list[list[str]]:
    """The calls log as rows: the command name, then each argument, tab-separated."""
    log = box / "calls"
    if not log.exists():
        return []
    rows = [line.split("\t") for line in log.read_text().splitlines()]
    return [row for row in rows if name is None or row[0] == name]


def test_protect_data_does_nothing_outside_a_guest(tmp_path: Path) -> None:
    box = protect_box(tmp_path, guest=False)
    done = run(box, "protect-data.sh")
    assert done.returncode == 1
    assert done.stdout == "protect-data: not one of our guests: nothing done\n"
    assert calls(box) == []


def test_protect_data_copies_each_mark_once(tmp_path: Path) -> None:
    box = protect_box(tmp_path)
    template = box / "root/System/Library/Templates/Data"
    data = box / "root/System/Volumes/Data"
    (template / "Library/Apple").mkdir(parents=True)
    for name in ("a", "b", "c"):
        (template / f"Library/Apple/{name}").write_text(name)
    (data / "Library/Apple").mkdir(parents=True)
    (data / "Library/Apple/a").write_text("a")
    (data / "Library/Apple/c").write_text("c")
    # a is in Data without the mark, b is not in Data, c already carries the same mark there
    (box / "find-xattrname").write_text("Library/Apple/a\nLibrary/Apple/b\nLibrary/Apple/c\n")
    (box / "xattr-db").write_text(
        f"Library/Apple/a\t00aa\nLibrary/Apple/c\t00cc\n{data}/Library/Apple/c\t00cc\n"
    )
    first = run(box, "protect-data.sh")
    assert first.returncode == 0, first.stderr
    assert "protect-data: 1 rootless marks written, 0 refused" in first.stdout
    writes = [row for row in calls(box, "xattr") if row[1] == "-wx"]
    assert writes == [["xattr", "-wx", "com.apple.rootless", "00aa", f"{data}/Library/Apple/a"]]
    assert not (data / "Library/Apple/b").exists()
    second = run(box, "protect-data.sh")
    assert second.returncode == 0, second.stderr
    assert "protect-data: 0 rootless marks written, 0 refused" in second.stdout
    assert [row for row in calls(box, "xattr") if row[1] == "-wx"] == writes


def test_protect_data_restricts_only_what_exists_in_data(tmp_path: Path) -> None:
    box = protect_box(tmp_path)
    template = box / "root/System/Library/Templates/Data"
    data = box / "root/System/Volumes/Data"
    (template / "Library/Apple").mkdir(parents=True)
    (data / "Library/Apple").mkdir(parents=True)
    for name in ("a", "with space", "gone"):
        (template / f"Library/Apple/{name}").write_text(name)
    for name in ("a", "with space"):
        (data / f"Library/Apple/{name}").write_text(name)
    (box / "find-restricted").write_bytes(
        b"Library/Apple/a\0Library/Apple/with space\0Library/Apple/gone\0"
    )
    done = run(box, "protect-data.sh")
    assert done.returncode == 0, done.stderr
    assert calls(box, "chflags") == [
        ["chflags", "-h", "restricted", "Library/Apple/a", "Library/Apple/with space"]
    ]


def test_protect_data_counts_a_refused_mark(tmp_path: Path) -> None:
    box = protect_box(tmp_path)
    template = box / "root/System/Library/Templates/Data"
    data = box / "root/System/Volumes/Data"
    (template / "Library/Apple").mkdir(parents=True)
    (template / "Library/Apple/a").write_text("a")
    (data / "Library/Apple").mkdir(parents=True)
    (data / "Library/Apple/a").write_text("a")
    (box / "find-xattrname").write_text("Library/Apple/a\n")
    (box / "xattr-db").write_text("Library/Apple/a\t00aa\n")
    (box / "xattr-refuse").write_text(f"{data}/Library/Apple/a\n")
    done = run(box, "protect-data.sh")
    assert done.returncode == 1
    assert "protect-data: 0 rootless marks written, 1 refused" in done.stdout
    assert [row for row in calls(box, "xattr") if row[1] == "-wx"] == [
        ["xattr", "-wx", "com.apple.rootless", "00aa", f"{data}/Library/Apple/a"]
    ]
    assert f"{data}/Library/Apple/a" not in (box / "xattr-db").read_text()


def test_isc_volumes_does_nothing_outside_a_guest(tmp_path: Path) -> None:
    box = isc_box(tmp_path, guest=False)
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 1
    assert done.stdout == "isc-volumes: not one of our guests: nothing done\n"
    assert calls(box) == []


def test_isc_volumes_does_nothing_when_both_volumes_exist(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST)
    (box / "diskutil-apfs-list").write_text(APFS_BOTH)
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 0, done.stderr
    assert "disk5 has both volumes already" in done.stdout
    assert calls(box) == [["diskutil", "list"], ["diskutil", "apfs", "list", "disk5"]]


def test_isc_volumes_creates_both_volumes_when_none_exists(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST)
    (box / "diskutil-apfs-list").write_text(APFS_NONE)
    (box / "mount-table").write_text(MOUNT_TABLE)
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 0, done.stderr
    rows = calls(box)
    assert [row[0] for row in rows] == [
        "diskutil",
        "diskutil",
        "mount",
        "umount-xart",
        "perl",
        "newfs_apfs",
        "newfs_apfs",
        "mount",
        "sync",
        "diskutil",
    ]
    # xART is unmounted before the container changes and mounted again after them
    assert rows[4] == ["perl", f"{box}/libexec/isc-maxfs.pl", "/dev/rdisk3s5", "3", "write"]
    assert rows[5] == ["newfs_apfs", "-A", "-v", "iSCPreboot", "-R", "b", "disk5"]
    assert rows[6] == ["newfs_apfs", "-A", "-v", "Hardware", "-R", "h", "disk5"]
    assert rows[7] == [
        "mount",
        "-t",
        "apfs",
        "-o",
        "nobrowse",
        "/dev/disk5s1",
        "/System/Volumes/xarts",
    ]
    assert "disk5 has both volumes: they are mounted at the next boot" in done.stdout


def test_isc_volumes_creates_only_hardware_when_preboot_exists(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST)
    (box / "diskutil-apfs-list").write_text(APFS_PREBOOT)
    (box / "mount-table").write_text(MOUNT_TABLE)
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 0, done.stderr
    assert calls(box, "newfs_apfs") == [["newfs_apfs", "-A", "-v", "Hardware", "-R", "h", "disk5"]]
    assert calls(box, "perl") == [
        ["perl", f"{box}/libexec/isc-maxfs.pl", "/dev/rdisk3s5", "3", "write"]
    ]


def test_isc_volumes_stops_when_xart_cannot_be_unmounted(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST)
    (box / "diskutil-apfs-list").write_text(APFS_NONE)
    (box / "mount-table").write_text(MOUNT_TABLE)
    (box / "umount-fail").write_text("")
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 1
    assert "cannot be unmounted" in done.stdout
    assert [row[0] for row in calls(box)] == ["diskutil", "diskutil", "mount", "umount-xart"]


def test_isc_volumes_remounts_xart_when_maxfs_fails(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST)
    (box / "diskutil-apfs-list").write_text(APFS_NONE)
    (box / "mount-table").write_text(MOUNT_TABLE)
    (box / "perl-fail").write_text("")
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 1
    rows = calls(box)
    assert [row[0] for row in rows] == [
        "diskutil",
        "diskutil",
        "mount",
        "umount-xart",
        "perl",
        "mount",
        "sync",
        "diskutil",
    ]
    assert rows[5] == [
        "mount",
        "-t",
        "apfs",
        "-o",
        "nobrowse",
        "/dev/disk5s1",
        "/System/Volumes/xarts",
    ]


def test_isc_volumes_refuses_without_an_isc_partition(tmp_path: Path) -> None:
    box = isc_box(tmp_path)
    (box / "diskutil-list").write_text(DISKUTIL_LIST_NO_ISC)
    done = run(box, "isc-volumes.sh", str(box / "libexec"))
    assert done.returncode == 1
    assert "no Apple_APFS_ISC partition here" in done.stdout
    assert calls(box) == [["diskutil", "list"]]


def test_vaults_does_nothing_outside_a_guest(tmp_path: Path) -> None:
    box = vaults_box(tmp_path, guest=False)
    done = run(box, "vaults.sh")
    assert done.returncode == 1
    assert done.stdout == "vaults: not one of our guests: nothing done\n"
    assert calls(box) == []


@pytest.mark.parametrize(
    "bootargs",
    ["cpus=4 x=1", "cpus=4 dtvapplesec=0x2F"],
    ids=["dtvapplesec absent", "bit 16 clear"],
)
def test_vaults_does_nothing_without_the_sandbox_bit(tmp_path: Path, bootargs: str) -> None:
    box = vaults_box(tmp_path, bootargs=bootargs)
    folder = box / "root/System/Volumes/Data/Library/Caches/A"
    folder.mkdir(parents=True)
    (folder / "cache").write_text("data")
    (box / "find-datavault").write_text(f"{folder}\n")
    done = run(box, "vaults.sh")
    assert done.returncode == 1
    assert "Apple's Sandbox is off" in done.stdout
    assert sorted(p.name for p in folder.parent.iterdir()) == ["A"]
    assert (folder / "cache").read_text() == "data"
    assert [row[0] for row in calls(box)] == ["sysctl"]


def test_vaults_sets_aside_folders_without_the_attribute(tmp_path: Path) -> None:
    box = vaults_box(tmp_path)  # dtvapplesec=0x3F (63)
    caches = box / "root/System/Volumes/Data/Library/Caches"
    without = caches / "A"
    without.mkdir(parents=True)
    (without / "cache").write_text("data")
    kept = caches / "B"
    kept.mkdir(parents=True)
    (kept / "cache").write_text("kept")
    (box / "find-datavault").write_text(f"{without}\n{kept}\n")
    (box / "xattr-db").write_text(f"{kept}\t00bb\n")
    done = run(box, "vaults.sh")
    assert done.returncode == 0, done.stderr
    assert not without.exists()
    assert (caches / "A.before-sandbox/cache").read_text() == "data"
    assert (kept / "cache").read_text() == "kept"
    assert "vaults: set aside: /Library/Caches/A" in done.stdout
    assert done.stdout.splitlines()[-1] == "vaults: 1 set aside, 1 good, 0 refused"
    assert calls(box, "chflags") == [["chflags", "-R", "nodatavault", str(without)]]


def test_vaults_picks_another_name_when_before_sandbox_exists(tmp_path: Path) -> None:
    box = vaults_box(tmp_path)
    caches = box / "root/System/Volumes/Data/Library/Caches"
    folder = caches / "A"
    folder.mkdir(parents=True)
    (folder / "cache").write_text("data")
    old = caches / "A.before-sandbox"
    old.mkdir(parents=True)
    (old / "cache").write_text("old")
    (box / "find-datavault").write_text(f"{folder}\n")
    done = run(box, "vaults.sh")
    assert done.returncode == 0, done.stderr
    assert not folder.exists()
    assert (old / "cache").read_text() == "old"
    new = [p for p in caches.iterdir() if p.name.startswith("A.before-sandbox.")]
    assert len(new) == 1
    assert (new[0] / "cache").read_text() == "data"
    assert done.stdout.splitlines()[-1] == "vaults: 1 set aside, 0 good, 0 refused"


def test_vaults_keeps_the_folder_when_chflags_refuses(tmp_path: Path) -> None:
    box = vaults_box(tmp_path)
    caches = box / "root/System/Volumes/Data/Library/Caches"
    folder = caches / "A"
    folder.mkdir(parents=True)
    (folder / "cache").write_text("data")
    (box / "find-datavault").write_text(f"{folder}\n")
    (box / "chflags-fail").write_text("")
    done = run(box, "vaults.sh")
    assert done.returncode == 1
    assert (folder / "cache").read_text() == "data"
    assert sorted(p.name for p in caches.iterdir()) == ["A"]
    assert "vaults: refused: /Library/Caches/A" in done.stdout
    assert done.stdout.splitlines()[-1] == "vaults: 0 set aside, 0 good, 1 refused"


def account(box: Path, letters: str, name: str, labelled: bool) -> Path:
    """An account's folder of temporary files, with one vault in it that has its own label."""
    folder = box / "root/System/Volumes/Data/private/var/folders" / letters / name
    vault = folder / "0/dmd"
    vault.mkdir(parents=True)
    marked = [vault, folder, folder.parent] if labelled else [vault]
    with (box / "xattr-db").open("a") as labels, (box / "find-datavault").open("a") as vaults:
        labels.writelines(f"{path}\t00bb\n" for path in marked)
        vaults.write(f"{vault}\n")
    return folder


def test_vaults_sets_aside_an_accounts_folder_without_its_label(tmp_path: Path) -> None:
    """macOS asked for the label while our stand-in answered; every vault below is refused then,
    its own label or not: dmd and ScreenTimeAgent ended at each start (m27-ssd-16)."""
    box = vaults_box(tmp_path)
    good, made_then = account(box, "px", "one", True), account(box, "vd", "two", False)
    (box / "find-datavault").write_text(f"{good}/0/dmd\n")  # as find sees them after the move
    done = run(box, "vaults.sh")
    assert done.returncode == 0, done.stderr
    assert (good / "0/dmd").is_dir()
    assert not made_then.parent.exists()  # the folder of two letters was made with it
    aside = box / "root/System/Volumes/Data/private/var/folders-vd.before-sandbox"
    assert (aside / "two/0/dmd").is_dir()
    assert calls(box, "chflags") == [["chflags", "-R", "nodatavault", str(made_then.parent)]]
    assert done.stdout.splitlines() == [
        "vaults: set aside: /private/var/folders/vd",
        "vaults: restart now: the temporary files of an account were set aside",
        "vaults: 1 set aside, 1 good, 0 refused",
    ]
    again = run(box, "vaults.sh")
    assert again.stdout == "vaults: 0 set aside, 1 good, 0 refused\n"


def test_vaults_leaves_the_neighbours_of_an_accounts_folder(tmp_path: Path) -> None:
    box = vaults_box(tmp_path)
    service = account(box, "zz", "service", True)
    made_then = service.parent / "two"
    (made_then / "0").mkdir(parents=True)
    (box / "find-datavault").write_text("")
    done = run(box, "vaults.sh")
    assert done.returncode == 0, done.stderr
    assert service.is_dir() and not made_then.exists()
    var = box / "root/System/Volumes/Data/private/var"
    assert (var / "folders-two.before-sandbox/0").is_dir()


def test_vaults_keeps_an_accounts_folder_that_is_refused(tmp_path: Path) -> None:
    box = vaults_box(tmp_path)
    made_then = account(box, "vd", "two", False)
    (box / "find-datavault").write_text("")
    (box / "chflags-fail").write_text("")
    done = run(box, "vaults.sh")
    assert done.returncode == 1 and (made_then / "0/dmd").is_dir()
    assert done.stdout.splitlines() == [
        "vaults: refused: /private/var/folders/vd",
        "vaults: 0 set aside, 0 good, 1 refused",
    ]
