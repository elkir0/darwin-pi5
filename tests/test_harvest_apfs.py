"""Tests of scripts/harvest-apfs.sh: its options and the guest paths it harvests.

The script is the APFS route's harvest (the Data volume of a clone, by its UUID, through a shadow
file); a harvest attaches and mounts an image, which needs macOS's hdiutil and diskutil, so the
tests drive the parts that answer before any tool runs: the usage text, the argument errors and
--list-paths, which prints the default guest paths out of the script's own list. No image is
attached by a test.
"""

import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts" / "harvest-apfs.sh"

# The guest paths of scripts/harvest-boot.sh, read out of the Data volume by the APFS route.
DEFAULT_PATHS = [
    "/private/var/db/diagnostics",
    "/private/var/db/uuidtext",
    "/private/var/log",
    "/Library/Logs",
    "/private/var/tmp",
]
DATA_UUID = "2729E29D-DF02-4E4B-89CF-6E5159EA36B6"
DEFAULT_UUIDTEXT = "work/uuidtext-27.2.1"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    """The script with ``args``; it never gets far enough to attach an image."""
    return subprocess.run(
        [str(SCRIPT), *args], capture_output=True, text=True, check=False, timeout=60
    )


@pytest.fixture
def disk(tmp_path: Path) -> Path:
    """A stand-in for a clone: the options under test are answered before it is attached."""
    path = tmp_path / "boot.img"
    path.write_bytes(b"not an image")
    return path


def test_help(tmp_path: Path) -> None:
    done = run("--help")
    assert done.returncode == 0
    assert done.stderr == ""
    for option in ("--disk", "--out", "--paths", "--predicate", "--list-paths"):
        assert option in done.stdout
    # the defaults the brief fixes, so that a change of either is a deliberate one
    assert DATA_UUID in done.stdout
    assert DEFAULT_UUIDTEXT in done.stdout
    assert "--keep-shadow" in done.stdout
    assert "--keep is an alias" in done.stdout


def test_disk_is_required() -> None:
    done = run()
    assert done.returncode == 2
    assert "error: --disk IMAGE is required" in done.stderr
    assert "--disk" in done.stderr  # the usage text follows the error


def test_out_is_required(disk: Path) -> None:
    done = run("--disk", str(disk))
    assert done.returncode == 2
    assert "error: --out DIR is required" in done.stderr


def test_no_such_image(tmp_path: Path) -> None:
    missing = tmp_path / "nope.img"
    done = run("--disk", str(missing), "--out", str(tmp_path / "out"))
    assert done.returncode == 1
    assert f"error: {missing}: no such disk image" in done.stderr


def test_out_must_not_exist(tmp_path: Path, disk: Path) -> None:
    out = tmp_path / "exists"
    out.mkdir()
    done = run("--disk", str(disk), "--out", str(out))
    assert done.returncode == 1
    assert "exists already" in done.stderr


def test_unknown_argument() -> None:
    done = run("--bogus")
    assert done.returncode == 2
    assert "unknown argument: --bogus" in done.stderr


def test_bad_data_uuid(tmp_path: Path, disk: Path) -> None:
    done = run("--disk", str(disk), "--out", str(tmp_path / "out"), "--data-uuid", "nonsense")
    assert done.returncode == 2
    assert "error: --data-uuid: not a UUID: nonsense" in done.stderr


def test_list_paths() -> None:
    """The harvest's default guest paths, printed from the script's own list."""
    done = run("--list-paths")
    assert done.returncode == 0
    assert done.stdout.splitlines() == DEFAULT_PATHS


def test_paths_must_be_absolute(tmp_path: Path, disk: Path) -> None:
    paths = tmp_path / "paths.txt"
    paths.write_text("# a comment\n/private/var/log\nrelative/path\n")
    done = run("--disk", str(disk), "--out", str(tmp_path / "out"), "--paths", str(paths))
    assert done.returncode == 1
    assert f"error: {paths}: not an absolute guest path: relative/path" in done.stderr


def test_paths_may_not_climb_out(tmp_path: Path, disk: Path) -> None:
    paths = tmp_path / "paths.txt"
    paths.write_text("/private/../../etc\n")
    done = run("--disk", str(disk), "--out", str(tmp_path / "out"), "--paths", str(paths))
    assert done.returncode == 1
    assert f"error: {paths}: guest path with '..': /private/../../etc" in done.stderr


def test_paths_file_must_hold_a_path(tmp_path: Path, disk: Path) -> None:
    paths = tmp_path / "paths.txt"
    paths.write_text("# only a comment\n\n")
    done = run("--disk", str(disk), "--out", str(tmp_path / "out"), "--paths", str(paths))
    assert done.returncode == 1
    assert f"error: {paths}: no guest path in it" in done.stderr


def test_data_volume_is_found_by_uuid_never_by_disk_number() -> None:
    """The Data volume is matched on its UUID: a disk number means nothing across attaches."""
    code = "\n".join(
        line
        for line in SCRIPT.read_text(encoding="utf-8").splitlines()
        if not line.lstrip().startswith("#")
    )
    assert "disk1" not in code
    assert DATA_UUID in code
    assert "diskutil mount readOnly" in code
    assert "-shadow" in code
    assert "attach-info" in code
