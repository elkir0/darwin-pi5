"""Tests for tools/cryptex/app-cryptex.sh and install-app-cryptex.sh."""

import hashlib
import os
import plistlib
import shutil
import stat
import subprocess
import zipfile
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parent.parent
HOST_SCRIPT = REPO / "tools" / "cryptex" / "app-cryptex.sh"
GUEST_SCRIPT = REPO / "tools" / "cryptex" / "install-app-cryptex.sh"
REAL_MANIFEST = REPO / "build" / "inputs" / "BuildManifest.plist"


def make_fake_ipsw(
    path: Path,
    *,
    member: str = "141-12233-179.dmg",
    digest: bytes = b"\xab" * 48,
    member_payload: bytes | None = None,
) -> Path:
    """Write a minimal synthetic IPSW zip with a BuildManifest.plist."""
    manifest = {
        "BuildIdentities": [
            {
                "Manifest": {
                    "Cryptex1,AppOS": {
                        "Digest": digest,
                        "Info": {"Path": member},
                    }
                }
            }
        ]
    }
    with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr("BuildManifest.plist", plistlib.dumps(manifest))
        if member_payload is not None:
            zf.writestr(member, member_payload)
    return path


def make_tiny_package(tmp_path: Path) -> tuple[Path, Path]:
    """Create a tiny ditto cpio archive with app.count and app.sha256."""
    src = tmp_path / "src"
    app_dir = src / "System" / "Applications" / "Tiny.app" / "Contents"
    app_dir.mkdir(parents=True)
    (app_dir / "Info.plist").write_text("tiny-plist\n", encoding="utf-8")
    (app_dir / "Current").symlink_to("Info.plist")

    pkg = tmp_path / "pkg"
    pkg.mkdir()
    archive = pkg / "app.cpgz"
    subprocess.run(["ditto", "-c", str(src), str(archive)], check=True)

    with archive.open("rb") as fh:
        listing = subprocess.run(
            ["cpio", "-it"],
            stdin=fh,
            capture_output=True,
            text=True,
            check=True,
        )
    entries = {
        line
        for line in listing.stdout.splitlines()
        if line and not (line.startswith("._") or "/._" in line)
    }
    (pkg / "app.count").write_text(f"{len(entries)}\n", encoding="utf-8")
    sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    (pkg / "app.sha256").write_text(f"{sha}  app.cpgz\n", encoding="utf-8")
    return src, pkg


def test_manifest_lookup_on_copied_real_build_manifest(tmp_path: Path) -> None:
    if not REAL_MANIFEST.is_file():
        pytest.skip("build/inputs/BuildManifest.plist is absent")

    copied = tmp_path / "BuildManifest.plist"
    shutil.copyfile(REAL_MANIFEST, copied)
    ipsw = tmp_path / "restore.ipsw"
    with zipfile.ZipFile(ipsw, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.write(copied, arcname="BuildManifest.plist")

    res = subprocess.run(
        [str(HOST_SCRIPT), "--manifest-only", str(ipsw)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr
    name, digest_hex = res.stdout.strip().split()
    assert name == "141-12233-179.dmg"
    assert len(bytes.fromhex(digest_hex)) == 48


def test_manifest_lookup_on_synthetic_ipsw(tmp_path: Path) -> None:
    digest = bytes(range(48))
    ipsw = make_fake_ipsw(tmp_path / "fake.ipsw", member="099-00001-001.dmg", digest=digest)

    res = subprocess.run(
        [str(HOST_SCRIPT), "--manifest-only", str(ipsw)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr
    assert res.stdout.strip() == f"099-00001-001.dmg {digest.hex()}"


def test_refuses_missing_member(tmp_path: Path) -> None:
    ipsw = make_fake_ipsw(tmp_path / "missing.ipsw", member="missing-app.dmg")
    out = tmp_path / "out"

    res = subprocess.run(
        [str(HOST_SCRIPT), str(ipsw), str(out)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode != 0
    assert "missing-app.dmg" in res.stderr
    assert not (out / "app.cpgz").exists()


def test_refuses_non_apfs_member(tmp_path: Path) -> None:
    ipsw = make_fake_ipsw(
        tmp_path / "not-apfs.ipsw",
        member="fake-app.dmg",
        member_payload=b"this is definitely not a raw APFS image\n",
    )
    out = tmp_path / "out"

    res = subprocess.run(
        [str(HOST_SCRIPT), str(ipsw), str(out)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode != 0
    assert "APFS" in res.stderr
    assert not (out / "app.cpgz").exists()


def test_shellcheck_both_scripts() -> None:
    shellcheck = shutil.which("shellcheck")
    if shellcheck is None:
        pytest.skip("shellcheck is not installed")

    res = subprocess.run(
        [shellcheck, str(HOST_SCRIPT), str(GUEST_SCRIPT)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr


def test_guest_install_dry_run_and_idempotency(tmp_path: Path) -> None:
    if shutil.which("ditto") is None:
        pytest.skip("ditto requires macOS")

    _, pkg = make_tiny_package(tmp_path)
    guest_copy = pkg / "install-app-cryptex.sh"
    shutil.copy2(GUEST_SCRIPT, guest_copy)
    dest = tmp_path / "Preboot" / "Cryptexes" / "App"
    env = {
        **os.environ,
        "CRYPTEX_DEST": str(dest),
        "CRYPTEX_NO_CHOWN": "1",
    }

    first = subprocess.run(
        [str(guest_copy)],
        cwd=tmp_path,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert first.returncode == 0, first.stderr
    assert first.stdout.strip().splitlines()[-1] == "ok"
    plist = dest / "System" / "Applications" / "Tiny.app" / "Contents" / "Info.plist"
    link = dest / "System" / "Applications" / "Tiny.app" / "Contents" / "Current"
    assert plist.read_text(encoding="utf-8") == "tiny-plist\n"
    assert link.is_symlink()

    # Second run must move the existing App aside to App.old cleanly.
    marker = dest / "previous-run-marker"
    marker.write_text("old\n", encoding="utf-8")
    second = subprocess.run(
        [str(GUEST_SCRIPT), str(pkg)],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert second.returncode == 0, second.stderr
    assert second.stdout.strip().splitlines()[-1] == "ok"
    old_dest = dest.with_name("App.old")
    assert (old_dest / "previous-run-marker").read_text(encoding="utf-8") == "old\n"
    assert not marker.exists()
    assert plist.read_text(encoding="utf-8") == "tiny-plist\n"


def test_guest_install_tolerates_nonzero_ditto_when_count_matches(tmp_path: Path) -> None:
    ditto = shutil.which("ditto")
    if ditto is None:
        pytest.skip("ditto requires macOS")

    _, pkg = make_tiny_package(tmp_path)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    wrapper = fake_bin / "ditto"
    wrapper.write_text(
        f'#!/usr/bin/env bash\n"{ditto}" "$@"\n'
        'echo "Could not init quarantine state" >&2\nexit 1\n',
        encoding="utf-8",
    )
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR)

    dest = tmp_path / "App"
    env = {
        **os.environ,
        "PATH": f"{fake_bin}:{os.environ.get('PATH', '')}",
        "CRYPTEX_DEST": str(dest),
        "CRYPTEX_NO_CHOWN": "1",
    }

    res = subprocess.run(
        [str(GUEST_SCRIPT), str(pkg)],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr
    assert res.stdout.strip().splitlines()[-1] == "ok"

    # Inflating app.count must fail even when ditto itself exits zero.
    (pkg / "app.count").write_text("999\n", encoding="utf-8")
    bad = subprocess.run(
        [str(GUEST_SCRIPT), str(pkg)],
        env={**os.environ, "CRYPTEX_DEST": str(dest), "CRYPTEX_NO_CHOWN": "1"},
        capture_output=True,
        text=True,
        check=False,
    )
    assert bad.returncode != 0
    assert "incomplete" in bad.stderr
