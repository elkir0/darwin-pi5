"""tools/guest-update: what dtv-update.sh installs from the boot payload, and what it refuses.

The script runs in the guest as root, at boot. Here it runs in a box: its root moved under a
temporary directory, and stand-ins for ``sysctl``, ``ioreg``, ``chown`` and ``chflags``. The
extraction uses macOS's ``plutil``, so the test is for the Mac only.
"""

from __future__ import annotations

import io
import plistlib
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "guest-update" / "dtv-update.sh"
PACK = ROOT / "tools" / "guest-update" / "pack.sh"

pytestmark = pytest.mark.skipif(
    sys.platform != "darwin" or shutil.which("plutil") is None, reason="needs macOS's plutil"
)


def tool(box: Path, name: str, body: str) -> None:
    path = box / "bin" / name
    path.write_text(f"#!/bin/sh\n{body}\n")
    path.chmod(0o755)


def make_box(
    tmp_path: Path, update: bytes | None, bootargs: str = "cpus=4 dtvupdate=1 x=1"
) -> Path:
    box = tmp_path / "box"
    for directory in ("bin", "root/private/var/tmp", "root/usr/local/lib", "root/Library"):
        (box / directory).mkdir(parents=True)
    chosen: dict[str, object] = {"IOObjectClass": "IOService"}
    if update is not None:
        chosen["dtv,blob-update"] = update
    (box / "chosen.plist").write_bytes(plistlib.dumps([chosen]))
    tool(box, "sysctl", f'echo "{bootargs}"')
    tool(box, "ioreg", f'cat "{box}/chosen.plist"')
    tool(box, "chown", "exit 0")
    tool(box, "chflags", f'echo "$@" >> "{box}/flags"')
    text = SCRIPT.read_text()
    for old, new in (
        ("PATH=/usr/bin:", f"PATH={box}/bin:/usr/bin:"),
        ("STAMP=/usr/local", f"STAMP={box}/root/usr/local"),
        ("/private/var/tmp/dtv-update", f"{box}/root/private/var/tmp/dtv-update"),
        (
            "        dir=$(dirname ",
            f'        src=$path; path="{box}/root$path"\n        dir=$(dirname ',
        ),
        ('"$T/files$path"', '"$T/files$src"'),
    ):
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    (box / "update.sh").write_text(text)
    return box


def run(box: Path) -> str:
    done = subprocess.run(
        ["/bin/sh", str(box / "update.sh")], capture_output=True, text=True, timeout=60, check=False
    )
    assert list((box / "root/private/var/tmp").iterdir()) == [], "its temporary directory stays"
    return done.stdout


def pack(tmp_path: Path, *arguments: str) -> bytes:
    out = tmp_path / "update.tgz"
    subprocess.run(["bash", str(PACK), str(out), *arguments], check=True, capture_output=True)
    return out.read_bytes()


def test_installs_once_and_runs_the_script_at_every_boot(tmp_path: Path) -> None:
    (tmp_path / "lib").write_text("new")
    (tmp_path / "plist").write_text("plist")
    (tmp_path / "run").write_text("echo ran; exit 3\n")
    update = pack(
        tmp_path,
        *("--file", f"{tmp_path}/lib:/usr/local/lib/x.dylib:0755"),
        *("--file", f"{tmp_path}/plist:/Library/GPUBundles/Z.bundle/Info.plist:0644:restricted"),
        *("--run", f"{tmp_path}/run"),
    )
    box = make_box(tmp_path, update)
    installed = box / "root/usr/local/lib/x.dylib"
    installed.write_text("old")

    first = run(box)
    assert "2 files installed, 0 refused" in first
    assert "ran\n" in first and "run.sh ended with 3" in first
    assert installed.read_text() == "new"
    assert installed.stat().st_mode & 0o777 == 0o755
    assert (box / "root/Library/GPUBundles/Z.bundle/Info.plist").stat().st_mode & 0o777 == 0o644
    assert (
        "restricted " + str(box / "root/Library/GPUBundles/Z.bundle/Info.plist")
        in (box / "flags").read_text()
    )

    installed.write_text("changed since")
    second = run(box)
    assert "is installed already" in second and "ran\n" in second
    assert installed.read_text() == "changed since"


def test_refuses_the_system_volume_and_a_way_out(tmp_path: Path) -> None:
    data = io.BytesIO()
    owners = "/System/Library/x\t0\t0\t0644\t-\n/usr/local/../../etc/x\t0\t0\t0644\t-\n"
    with tarfile.open(fileobj=data, mode="w:gz") as archive:
        info = tarfile.TarInfo("owners.tsv")
        info.size = len(owners)
        archive.addfile(info, io.BytesIO(owners.encode()))
    box = make_box(tmp_path, data.getvalue())
    out = run(box)
    assert "0 files installed, 2 refused" in out
    assert not (box / "root/usr/local/libexec/dtv/update.applied").exists()

    (tmp_path / "x").write_text("x")
    refused = subprocess.run(
        ["bash", str(PACK), str(tmp_path / "o.tgz"), "--file", f"{tmp_path}/x:/System/x:0644"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert refused.returncode == 1 and "not a path of the Data volume" in refused.stderr


def test_what_a_start_cut_short_left_is_removed(tmp_path: Path) -> None:
    (tmp_path / "lib").write_text("new")
    update = pack(tmp_path, "--file", f"{tmp_path}/lib:/usr/local/lib/x.dylib:0755")
    box = make_box(tmp_path, update)
    left = box / "root/private/var/tmp/dtv-update.aB3xYz"
    left.mkdir()
    (left / "update.tgz").write_bytes(b"x")
    assert "1 files installed, 0 refused" in run(box)  # (run() looks for what stays)


def test_does_nothing_without_the_argument_or_the_blob(tmp_path: Path) -> None:
    (tmp_path / "a").mkdir()
    (tmp_path / "b").mkdir()
    assert run(make_box(tmp_path / "a", b"whatever", "cpus=4 dtvupdate=0")) == ""
    assert "no update in this payload" in run(make_box(tmp_path / "b", None))
