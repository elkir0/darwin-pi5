"""Tests for ``tools.rootimage.neutralise`` and its wiring into the recipe.

No Apple byte and no real ``launchd``: a synthetic fat-binary stand-in is built
from the plist entry exactly as launchd's ``__TEXT,__config`` section carries
it — twice, one per slice — among other boot tasks, one of which also has
``RequireSuccess`` true and must stay untouched.  The recipe's heavy parts
(hdiutil, diskutil, the tree copy) are faked the way ``tests/test_rootimage.py``
tests the builder's refusals, and the re-signing is injected, never run.
"""

from __future__ import annotations

import stat
import subprocess
from pathlib import Path

import pytest
from test_pacstrip_cache import write_cache

import tools.rootimage.build as build_mod
import tools.rootimage.fingerprint as fingerprint_mod
import tools.rootimage.neutralise as neutralise_mod
from tools.rootimage.build import BuildError
from tools.rootimage.fingerprint import launchd_lines, launchd_states
from tools.rootimage.neutralise import (
    ES_TASK,
    NeutraliseError,
    apply_to_launchd,
    codesign_adhoc,
    neutralise_config,
    state,
)
from tools.rootimage.neutralise import main as neutralise_main

TRUE_PAIR = b"\t\t\t<key>RequireSuccess</key>\n\t\t\t<true/>"
FALSE_PAIR = b"\t\t\t<key>RequireSuccess</key>\n\t\t<false/>"

# The boot-task entry, byte for byte as the __config plist carries it.
ENTRY = (
    b"\t\t<key>EndpointSecurity</key>\n"
    b"\t\t<dict>\n"
    b"\t\t\t<key>ProgramArguments</key>\n"
    b"\t\t\t<array>\n"
    b"\t\t\t\t<string>/usr/libexec/endpointsecurityd</string>\n"
    b"\t\t\t\t<string>--init</string>\n"
    b"\t\t\t</array>\n"
    b"\t\t\t<key>RequireSuccess</key>\n"
    b"\t\t\t<true/>\n"
    b"\t\t\t<key>PerformAfterUserspaceReboot</key>\n"
    b"\t\t\t<true/>\n"
    b"\t\t</dict>\n"
)
EDITED_ENTRY = ENTRY.replace(TRUE_PAIR, FALSE_PAIR)

# A sibling boot task that also requires success: the edit must not touch it,
# even though its RequireSuccess pair is the very same bytes.
SIBLING = (
    b"\t\t<key>opendirectoryd</key>\n"
    b"\t\t<dict>\n"
    b"\t\t\t<key>ProgramArguments</key>\n"
    b"\t\t\t<array>\n"
    b"\t\t\t\t<string>/usr/libexec/opendirectoryd</string>\n"
    b"\t\t\t</array>\n"
    b"\t\t\t<key>RequireSuccess</key>\n"
    b"\t\t\t<true/>\n"
    b"\t\t</dict>\n"
)


def plist() -> bytes:
    """A boot-task table shaped like launchd's __config plist."""
    return (
        b'<?xml version="1.0" encoding="UTF-8"?>\n'
        b'<plist version="1.0">\n'
        b"<dict>\n" + SIBLING + ENTRY + b"\t\t<key>init_featureflags</key>\n"
        b"\t\t<dict>\n"
        b"\t\t\t<key>ProgramArguments</key>\n"
        b"\t\t\t<array>\n"
        b"\t\t\t\t<string>/usr/libexec/init_featureflags</string>\n"
        b"\t\t\t</array>\n"
        b"\t\t</dict>\n" + b"</dict>\n"
        b"</plist>\n"
    )


def fat_file() -> bytes:
    """A synthetic fat binary: two slices carrying the same plist, in noise."""
    return bytes(range(256)) * 3 + plist() + b"\x9a" * 1000 + plist() + b"\x5c" * 777


def test_the_edit_keeps_the_length_and_touches_only_the_task() -> None:
    data = fat_file()
    edited, count = neutralise_config(data)
    assert count == 2
    assert len(edited) == len(data)
    assert edited == data.replace(ENTRY, EDITED_ENTRY)
    # Each slice's sibling keeps RequireSuccess true; both tasks' are false.
    assert data.count(TRUE_PAIR) == 4  # two slices, one task + one sibling each
    assert edited.count(TRUE_PAIR) == 2
    assert edited.count(FALSE_PAIR) == 2


def test_state_reads_required_neutralised_absent() -> None:
    data = fat_file()
    assert state(data) == "required"
    edited, _ = neutralise_config(data)
    assert state(edited) == "neutralised"
    assert state(b"no boot-task table in these bytes") == "absent"


def test_a_second_application_is_refused() -> None:
    edited, _ = neutralise_config(fat_file())
    with pytest.raises(NeutraliseError, match="already neutralised"):
        neutralise_config(edited)


def test_a_file_without_the_entry_is_refused() -> None:
    data = (
        b"<plist><dict><key>Other</key><dict><key>RequireSuccess</key><true/></dict></dict></plist>"
    )
    with pytest.raises(NeutraliseError, match=f"no <key>{ES_TASK}</key>"):
        neutralise_config(data)


def test_a_task_dict_without_require_success_is_refused() -> None:
    data = (
        b"<key>EndpointSecurity</key>\n<dict>\n"
        b"<key>ProgramArguments</key>\n<array>\n"
        b"<string>/usr/libexec/endpointsecurityd</string>\n"
        b"</array>\n</dict>\n"
    )
    with pytest.raises(NeutraliseError, match="no RequireSuccess"):
        neutralise_config(data)


def test_apply_to_launchd_writes_then_resigns(tmp_path: Path) -> None:
    path = tmp_path / "launchd"
    path.write_bytes(b"prefix" + plist() + b"suffix")
    path.chmod(0o750)
    calls: list[Path] = []

    def fake_resign(target: Path) -> None:
        calls.append(target)
        # The resign runs after the write: the file on disk is already edited.
        assert state(target.read_bytes()) == "neutralised"

    count = apply_to_launchd(path, resign=fake_resign)
    assert count == 1
    assert calls == [path]
    assert stat.S_IMODE(path.stat().st_mode) == 0o750
    assert state(path.read_bytes()) == "neutralised"


def test_codesign_adhoc_refuses_a_failed_signature(tmp_path: Path, monkeypatch) -> None:
    path = tmp_path / "launchd"
    path.write_bytes(b"x")
    monkeypatch.setattr(
        neutralise_mod.subprocess,
        "run",
        lambda *args, **kwargs: subprocess.CompletedProcess(args, 1, "", "boom"),
    )
    with pytest.raises(NeutraliseError, match="codesign"):
        codesign_adhoc(path)


def test_the_cli_check_prints_the_state(tmp_path: Path, capsys) -> None:
    path = tmp_path / "launchd"
    path.write_bytes(fat_file())
    assert neutralise_main([str(path), "--check"]) == 1
    assert capsys.readouterr().out.strip() == "required"
    edited, _ = neutralise_config(path.read_bytes())
    path.write_bytes(edited)
    assert neutralise_main([str(path), "--check"]) == 0
    assert capsys.readouterr().out.strip() == "neutralised"
    path.write_bytes(b"nothing here")
    assert neutralise_main([str(path), "--check"]) == 2
    assert capsys.readouterr().out.strip() == "absent"


def test_the_cli_applies_without_resigning(tmp_path: Path, capsys) -> None:
    path = tmp_path / "launchd"
    path.write_bytes(fat_file())
    assert neutralise_main([str(path), "--no-resign"]) == 0
    assert state(path.read_bytes()) == "neutralised"
    assert "RequireSuccess=false" in capsys.readouterr().out


def test_launchd_states_finds_every_slice_across_chunk_boundaries(
    tmp_path: Path, monkeypatch
) -> None:
    monkeypatch.setattr(fingerprint_mod, "LAUNCHD_CHUNK", 4096)
    # A decoy: the key named elsewhere in the image, without the boot task's
    # own ProgramArguments and endpointsecurityd after it.
    decoy = (
        b"<key>EndpointSecurity</key>\n"
        b"\t\t<dict>\n"
        b"\t\t\t<key>Label</key>\n"
        b"\t\t\t<string>com.apple.iokit.EndpointSecurity</string>\n"
        b"\t\t</dict>\n"
    )
    first = plist()
    second = plist()
    boundary = 4096
    data = (
        b"a" * 100
        + first
        + b"b" * (boundary - 60 - 100 - len(first))
        + second  # straddles the chunk boundary
        + b"c" * 5000
        + decoy
        + b"d" * 100
    )
    assert len(data) > boundary
    path = tmp_path / "image.img"
    path.write_bytes(data)
    assert launchd_states(path) == ["required", "required"]
    path.write_bytes(data.replace(ENTRY, EDITED_ENTRY))
    assert launchd_states(path) == ["neutralised", "neutralised"]
    assert launchd_lines(path) == [
        "launchd EndpointSecurity: neutralised",
        "launchd EndpointSecurity: neutralised",
    ]


def test_launchd_lines_says_absent_when_there_is_no_table(tmp_path: Path) -> None:
    path = tmp_path / "image.img"
    path.write_bytes(b"no launchd config in here" * 100)
    assert launchd_states(path) == []
    assert launchd_lines(path) == ["launchd EndpointSecurity: absent"]


def fake_build_world(
    tmp_path: Path, monkeypatch, launchd_bytes: bytes | None = None
) -> tuple[Path, Path, list[Path]]:
    """Fake the heavy parts of ``build``: hdiutil, diskutil, the tree copy.

    The mount point stays on disk (the work directory is not removed), so the
    test can read what the recipe wrote into the image.
    """
    cache = write_cache(
        tmp_path / "cache", [("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5], None)]
    )
    tree = tmp_path / "tree"
    tree.mkdir()
    work = tmp_path / "work"
    work.mkdir()
    mounts: list[Path] = []

    def fake_run(command: list[str]) -> str:
        if command[0] == "hdiutil" and "create" in command:
            Path(command[-1]).write_bytes(b"the image")
        return ""

    def fake_copytree(src: Path, dst: Path, **kwargs: object) -> None:
        mount = Path(dst)
        mounts.append(mount)
        if launchd_bytes is not None:
            (mount / "sbin").mkdir(parents=True)
            (mount / "sbin" / "launchd").write_bytes(launchd_bytes)

    monkeypatch.setattr(build_mod.tempfile, "mkdtemp", lambda prefix=None: str(work))
    monkeypatch.setattr(build_mod, "_run", fake_run)
    monkeypatch.setattr(build_mod, "attach", lambda image: "/dev/disk99")
    monkeypatch.setattr(build_mod.shutil, "copytree", fake_copytree)
    monkeypatch.setattr(build_mod.shutil, "rmtree", lambda *args, **kwargs: None)
    monkeypatch.setattr(
        build_mod.subprocess,
        "run",
        lambda *args, **kwargs: subprocess.CompletedProcess(args, 0, "", ""),
    )
    return cache, tree, mounts


def test_build_with_the_switch_off_leaves_the_task_required(
    tmp_path: Path, capsys, monkeypatch
) -> None:
    synthetic = b"noise" + plist() + b"noise"
    cache, tree, mounts = fake_build_world(tmp_path, monkeypatch, launchd_bytes=synthetic)
    applied: list[Path] = []
    monkeypatch.setattr(build_mod, "apply_to_launchd", lambda path: applied.append(Path(path)) or 1)
    out = tmp_path / "root.img"
    assert build_mod.build(cache, tree, out) == out
    assert applied == []
    assert (mounts[0] / "sbin" / "launchd").read_bytes() == synthetic
    assert not (mounts[0] / "private/etc/dtv-endpointsecurity-neutralised").exists()
    assert "endpointsecurity: required (as Apple ships it)" in capsys.readouterr().out


def test_build_with_the_switch_on_neutralises_and_marks(
    tmp_path: Path, capsys, monkeypatch
) -> None:
    cache, tree, mounts = fake_build_world(tmp_path, monkeypatch, launchd_bytes=fat_file())
    applied: list[Path] = []
    monkeypatch.setattr(build_mod, "apply_to_launchd", lambda path: applied.append(Path(path)) or 2)
    out = tmp_path / "root.img"
    assert build_mod.build(cache, tree, out, neutralise_endpointsecurity=True) == out
    mount = mounts[0]
    assert applied == [mount / "sbin" / "launchd"]
    marker = mount / "private/etc/dtv-endpointsecurity-neutralised"
    assert marker.read_text() == (
        "EndpointSecurity boot task neutralised by tools.rootimage (ADR 0015): "
        "RequireSuccess=false\n"
    )
    lines = capsys.readouterr().out.splitlines()
    assert any(
        line.startswith("NEUTRALISED: EndpointSecurity boot task (ADR 0015)") for line in lines
    )


def test_build_with_the_switch_on_refuses_a_tree_without_launchd(
    tmp_path: Path, monkeypatch
) -> None:
    cache, tree, _ = fake_build_world(tmp_path, monkeypatch)
    out = tmp_path / "root.img"
    with pytest.raises(BuildError, match="launchd"):
        build_mod.build(cache, tree, out, neutralise_endpointsecurity=True)
    assert not out.exists()


def test_the_cli_flag_reaches_build(tmp_path: Path, monkeypatch) -> None:
    cache = write_cache(
        tmp_path / "cache", [("/usr/lib/system/libcorecrypto.dylib", [0x1F2003D5], None)]
    )
    tree = tmp_path / "tree"
    tree.mkdir()
    out = tmp_path / "root.img"
    seen: dict[str, object] = {}

    def fake_build(
        cache: Path,
        tree: Path,
        out: Path,
        size: str = build_mod.DEFAULT_SIZE,
        label: str = build_mod.DEFAULT_LABEL,
        neutralise_endpointsecurity: bool = False,
    ) -> Path:
        seen["flag"] = neutralise_endpointsecurity
        out.write_bytes(b"\0" * 16)
        return out

    monkeypatch.setattr(build_mod, "build", fake_build)
    argv = ["--cache", str(cache), "--tree", str(tree), "--out", str(out)]
    assert build_mod.main([*argv, "--neutralise-endpointsecurity"]) == 0
    assert seen["flag"] is True
    assert build_mod.main(argv) == 0
    assert seen["flag"] is False


def test_codesign_keeps_the_entitlements_and_identifier_not_the_flags(tmp_path: Path) -> None:
    from tools.rootimage.neutralise import codesign_argv

    argv = codesign_argv(tmp_path / "notifyd")
    assert argv[:4] == ["codesign", "-f", "-s", "-"]
    assert "--preserve-metadata=entitlements,identifier" in argv
    assert argv[-1] == str(tmp_path / "notifyd")
