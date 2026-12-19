"""``tools.rootimage.neutralise_image`` with the macOS commands faked: no image, no mount."""

from __future__ import annotations

from pathlib import Path

import pytest

from tools.rootimage import neutralise_image as step
from tools.rootimage.build import MARKER_NAME, MARKER_TEXT, BuildError


class Fake:
    """Records every command, and makes the 'mount' appear where diskutil is told to."""

    def __init__(self, with_launchd: bool = True) -> None:
        self.commands: list[list[str]] = []
        self.with_launchd = with_launchd
        self.edited: list[Path] = []

    def run(self, command: list[str]) -> str:
        self.commands.append(command)
        if command[0] == "cp":
            Path(command[-1]).write_bytes(Path(command[-2]).read_bytes())
        if command[:2] == ["diskutil", "mount"]:
            mount = Path(command[command.index("-mountPoint") + 1])
            (mount / "sbin").mkdir(parents=True, exist_ok=True)
            if self.with_launchd:
                (mount / "sbin" / "launchd").write_bytes(b"launchd")
        return ""

    def edit(self, path: Path) -> int:
        self.edited.append(path)
        return 2


def install(monkeypatch: pytest.MonkeyPatch, fake: Fake) -> None:
    monkeypatch.setattr(step, "_run", fake.run)
    monkeypatch.setattr(step, "attach", lambda image: "/dev/diskX")
    monkeypatch.setattr(step, "apply_to_launchd", fake.edit)


def test_copy_edit_marker_and_detach(tmp_path: Path, monkeypatch, capsys) -> None:
    fake = Fake()
    install(monkeypatch, fake)
    source = tmp_path / "root.img"
    source.write_bytes(b"image")
    out = tmp_path / "root-es.img"
    assert step.neutralise_image(source, out) == out
    assert source.read_bytes() == b"image"
    assert out.exists()
    assert fake.commands[0][:2] == ["cp", "-c"]
    assert [c[0:2] for c in fake.commands[1:]] == [
        ["diskutil", "mount"],
        ["diskutil", "unmount"],
        ["hdiutil", "detach"],
    ]
    assert len(fake.edited) == 1 and fake.edited[0].name == "launchd"
    assert "NEUTRALISED: EndpointSecurity boot task (ADR 0015)" in capsys.readouterr().out


def test_marker_is_written_in_the_image(tmp_path: Path, monkeypatch) -> None:
    fake = Fake()
    install(monkeypatch, fake)
    written: list[tuple[str, str]] = []
    original = Path.write_text

    def spy(self: Path, text: str, *args, **kwargs):
        written.append((self.name, text))
        return original(self, text, *args, **kwargs)

    monkeypatch.setattr(Path, "write_text", spy)
    source = tmp_path / "root.img"
    source.write_bytes(b"image")
    step.neutralise_image(source, tmp_path / "out.img")
    assert (MARKER_NAME, MARKER_TEXT) in written


def test_never_overwrites(tmp_path: Path, monkeypatch) -> None:
    install(monkeypatch, Fake())
    source = tmp_path / "root.img"
    source.write_bytes(b"image")
    out = tmp_path / "out.img"
    out.write_bytes(b"precious")
    with pytest.raises(BuildError, match="exists already"):
        step.neutralise_image(source, out)
    assert out.read_bytes() == b"precious"


def test_missing_launchd_leaves_no_image(tmp_path: Path, monkeypatch) -> None:
    fake = Fake(with_launchd=False)
    install(monkeypatch, fake)
    cleanup: list[list[str]] = []

    def quiet(command: list[str], **kwargs):
        cleanup.append(command)

    monkeypatch.setattr(step.subprocess, "run", quiet)
    source = tmp_path / "root.img"
    source.write_bytes(b"image")
    out = tmp_path / "out.img"
    with pytest.raises(BuildError, match="not in the image"):
        step.neutralise_image(source, out)
    assert not out.exists()
    assert ["diskutil", "unmount", "/dev/diskX"] in cleanup
    assert ["hdiutil", "detach", "/dev/diskX", "-quiet"] in cleanup


def test_missing_source(tmp_path: Path, monkeypatch) -> None:
    install(monkeypatch, Fake())
    with pytest.raises(BuildError, match="not an image"):
        step.neutralise_image(tmp_path / "none.img", tmp_path / "out.img")
