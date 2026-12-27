"""The Wi-Fi and Bluetooth firmware: download, verification, CLI prompts and doctor."""

from __future__ import annotations

import hashlib
import re
import subprocess
import sys
from pathlib import Path
from urllib.parse import urlsplit

import pytest

from tools.installer import cli, image, media, radio
from tools.installer.common import EXIT_CHECK, EXIT_MISSING, InstallError

curl = pytest.mark.skipif(not Path(radio.CURL).exists(), reason="no /usr/bin/curl")

FAKE_PAYLOADS = (
    ("brcmfmac43455-sdio.bin", b"wifi-firmware-bytes-" * 8),
    ("brcmfmac43455-sdio.clm_blob", b"clm-blob-bytes"),
    ("brcmfmac43455-sdio.txt", b"nvram=1\n"),
    ("BCM4345C0.hcd", b"bluetooth-hcd-bytes-" * 4),
)


def make_fixture(tmp_path: Path) -> tuple[Path, tuple[radio.Firmware, ...]]:
    source = tmp_path / "distributors"
    source.mkdir()
    entries = []
    for name, content in FAKE_PAYLOADS:
        path = source / name
        path.write_bytes(content)
        entries.append(
            radio.Firmware(
                name,
                len(content),
                hashlib.sha256(content).hexdigest(),
                path.as_uri(),
            )
        )
    return source, tuple(entries)


# ---- download and verification ----


@curl
def test_download_all_good_and_already_there(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    source, files = make_fixture(tmp_path)
    folder = tmp_path / "work" / "radio"
    assert not radio.have(folder, files=files)
    assert radio.download(folder, files=files) == folder
    assert radio.have(folder, files=files)
    for name, content in FAKE_PAYLOADS:
        assert (folder / name).read_bytes() == content
    assert sorted(p.name for p in folder.iterdir()) == sorted(name for name, _ in FAKE_PAYLOADS)

    # Already there and right: curl is not invoked again, even if the sources disappear.
    for path in source.iterdir():
        path.unlink()

    def no_curl(*_args: object, **_kwargs: object) -> object:
        raise AssertionError("curl should not be called when all files are already right")

    monkeypatch.setattr(radio.subprocess, "run", no_curl)
    assert radio.download(folder, files=files) == folder
    assert radio.have(folder, files=files)


@curl
def test_a_wrong_digest_leaves_nothing_behind(tmp_path: Path) -> None:
    source, files = make_fixture(tmp_path)
    bad = files[0]
    (source / bad.name).write_bytes(b"X" * bad.size)
    folder = tmp_path / "radio"
    with pytest.raises(InstallError) as exc:
        radio.download(folder, files=files)
    assert exc.value.code == EXIT_CHECK
    assert bad.name in str(exc.value) and "nothing was kept" in str(exc.value)
    assert list(folder.iterdir()) == []
    assert not radio.have(folder, files=files)


@curl
def test_a_too_long_file_is_refused_and_leaves_nothing_behind(tmp_path: Path) -> None:
    source, files = make_fixture(tmp_path)
    bad = files[0]
    (source / bad.name).write_bytes((source / bad.name).read_bytes() + b"extra")
    folder = tmp_path / "radio"
    with pytest.raises(InstallError) as exc:
        radio.download(folder, files=files)
    assert exc.value.code == EXIT_CHECK
    assert bad.name in str(exc.value) and "nothing was kept" in str(exc.value)
    assert list(folder.iterdir()) == []


@curl
def test_a_cut_file_is_refused_and_leaves_nothing_behind(tmp_path: Path) -> None:
    source, files = make_fixture(tmp_path)
    bad = files[0]
    (source / bad.name).write_bytes((source / bad.name).read_bytes()[:-3])
    folder = tmp_path / "radio"
    with pytest.raises(InstallError) as exc:
        radio.download(folder, files=files)
    assert exc.value.code == EXIT_CHECK
    assert bad.name in str(exc.value) and "nothing was kept" in str(exc.value)
    assert list(folder.iterdir()) == []


@curl
def test_curl_failure_on_missing_file_gives_hint_and_leaves_no_part(tmp_path: Path) -> None:
    source, files = make_fixture(tmp_path)
    missing = files[1]
    (source / missing.name).unlink()
    folder = tmp_path / "radio"
    with pytest.raises(InstallError) as exc:
        radio.download(folder, files=files)
    assert exc.value.code == EXIT_MISSING
    assert missing.name in str(exc.value) and exc.value.hint
    assert not (folder / missing.name).exists()
    assert not list(folder.glob("*.part"))


@curl
def test_a_wrong_existing_file_is_replaced(tmp_path: Path) -> None:
    _, files = make_fixture(tmp_path)
    folder = tmp_path / "radio"
    folder.mkdir()
    (folder / files[0].name).write_bytes(b"corrupt")
    (folder / files[2].name).write_bytes(b"X" * files[2].size)
    assert not radio.have(folder, files=files)
    radio.download(folder, files=files)
    assert radio.have(folder, files=files)
    for name, content in FAKE_PAYLOADS:
        assert (folder / name).read_bytes() == content
    assert not list(folder.glob("*.part"))


# ---- CLI: radio, image, doctor ----


@curl
def test_radio_command_checks_and_downloads(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    _, files = make_fixture(tmp_path)
    monkeypatch.setattr(radio, "FILES", files)
    work = tmp_path / "work"

    assert cli.main(["radio", "--work", str(work)]) == 0
    out = capsys.readouterr().out
    assert "missing" in out and "radio --download" in out
    assert not (work / "radio").exists()

    assert cli.main(["radio", "--download", "--work", str(work)]) == 0
    assert radio.have(work / "radio", files=files)
    capsys.readouterr()

    assert cli.main(["radio", "--work", str(work)]) == 0
    out = capsys.readouterr().out
    assert "all 4 files are there and right" in out
    assert "missing" not in out


def _stub_image(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, files: tuple[radio.Firmware, ...]
) -> list[image.Request]:
    captured: list[image.Request] = []
    monkeypatch.setattr(radio, "FILES", files)
    monkeypatch.setattr(media, "find_ipsw", lambda _folders: tmp_path / "fake.ipsw")

    def fake_make(request: image.Request) -> Path:
        captured.append(request)
        return request.out

    monkeypatch.setattr(image, "make", fake_make)
    return captured


@curl
@pytest.mark.parametrize(("typed", "want_radio"), [("y", True), ("", True), ("n", False)])
def test_image_question_on_terminal(
    typed: str,
    want_radio: bool,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    _, files = make_fixture(tmp_path)
    captured = _stub_image(tmp_path, monkeypatch, files)
    work = tmp_path / "work"
    prompts: list[str] = []

    def fake_ask(question: str) -> str:
        prompts.append(question)
        return typed

    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli, "ask", fake_ask)

    assert cli.main(["image", "--work", str(work)]) == 0
    assert prompts == [cli.RADIO_QUESTION]
    assert len(captured) == 1
    out = capsys.readouterr().out
    if want_radio:
        assert set(captured[0].radio) == set(image.FIRMWARE_FILES)
        assert radio.have(work / "radio", files=files)
        assert "Wi-Fi stays off" not in out
    else:
        assert captured[0].radio == {}
        assert not (work / "radio").exists()
        assert "Wi-Fi stays off" in out and "radio --download" in out


def test_image_without_terminal_goes_on_without_asking(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    _, files = make_fixture(tmp_path)
    captured = _stub_image(tmp_path, monkeypatch, files)
    work = tmp_path / "work"

    def fail_ask(_question: str) -> str:
        raise AssertionError("should not ask without a terminal")

    monkeypatch.setattr(sys.stdin, "isatty", lambda: False, raising=False)
    monkeypatch.setattr(cli, "ask", fail_ask)

    assert cli.main(["image", "--work", str(work)]) == 0
    assert captured[0].radio == {}
    out = capsys.readouterr().out
    assert "Wi-Fi stays off" in out and "Bluetooth stays off" in out
    assert not (work / "radio").exists()


@curl
def test_image_uses_work_radio_when_already_right(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    _, files = make_fixture(tmp_path)
    captured = _stub_image(tmp_path, monkeypatch, files)
    work = tmp_path / "work"
    radio.download(work / "radio", files=files)
    capsys.readouterr()

    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli, "ask", lambda _q: (_ for _ in ()).throw(AssertionError("asked")))

    assert cli.main(["image", "--work", str(work)]) == 0
    out = capsys.readouterr().out
    assert str(work / "radio") in out
    assert set(captured[0].radio) == set(image.FIRMWARE_FILES)


@curl
def test_no_radio_skips_question_and_existing_work_radio(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _, files = make_fixture(tmp_path)
    captured = _stub_image(tmp_path, monkeypatch, files)
    work = tmp_path / "work"
    radio.download(work / "radio", files=files)

    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli, "ask", lambda _q: (_ for _ in ()).throw(AssertionError("asked")))

    assert cli.main(["image", "--work", str(work), "--no-radio"]) == 0
    assert captured[0].radio == {}


@curl
def test_radio_firmware_option_wins(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    _, files = make_fixture(tmp_path)
    captured = _stub_image(tmp_path, monkeypatch, files)
    work = tmp_path / "work"
    radio.download(work / "radio", files=files)
    custom = tmp_path / "custom-radio"
    custom.mkdir()
    for name, content in FAKE_PAYLOADS:
        (custom / name).write_bytes(content + b"-custom")

    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli, "ask", lambda _q: (_ for _ in ()).throw(AssertionError("asked")))

    assert (
        cli.main(["image", "--work", str(work), "--no-radio", "--radio-firmware", str(custom)]) == 0
    )
    assert set(captured[0].radio) == set(image.FIRMWARE_FILES)
    assert all(path.parent == custom for path in captured[0].radio.values())


@curl
def test_doctor_reports_radio_status(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    _, files = make_fixture(tmp_path)
    monkeypatch.setattr(radio, "FILES", files)
    work = tmp_path / "work"

    cli.main(["doctor", "--work", str(work)])
    before = capsys.readouterr().out.splitlines()
    idx = before.index("The radio")
    assert before[idx + 1].startswith("  note     ")
    assert "radio --download" in before[idx + 1]

    radio.download(work / "radio", files=files)
    capsys.readouterr()

    cli.main(["doctor", "--work", str(work)])
    after = capsys.readouterr().out.splitlines()
    idx = after.index("The radio")
    assert after[idx + 1].startswith("  ok       ")


def test_dry_run_downloads_nothing_and_does_not_ask(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _, files = make_fixture(tmp_path)
    monkeypatch.setattr(radio, "FILES", files)
    monkeypatch.setattr(media, "find_ipsw", lambda _folders: tmp_path / "fake.ipsw")
    monkeypatch.setattr(sys.stdin, "isatty", lambda: True, raising=False)
    monkeypatch.setattr(cli, "ask", lambda _q: (_ for _ in ()).throw(AssertionError("asked")))
    monkeypatch.setattr(
        radio.subprocess,
        "run",
        lambda *_a, **_kw: (_ for _ in ()).throw(AssertionError("curl called")),
    )
    work = tmp_path / "work"

    assert cli.main(["radio", "--dry-run", "--work", str(work)]) == 0
    assert cli.main(["radio", "--download", "--dry-run", "--work", str(work)]) == 0
    assert cli.main(["image", "--dry-run", "--work", str(work)]) == 0
    assert not work.exists()


def test_real_table_is_well_formed() -> None:
    assert len(radio.FILES) == 4
    names = [entry.name for entry in radio.FILES]
    assert len(set(names)) == 4
    expected_names = {aliases[0] for aliases in image.FIRMWARE_FILES.values()}
    assert set(names) == expected_names
    hosts = set()
    for entry in radio.FILES:
        assert entry.url.startswith("https://")
        assert isinstance(entry.size, int) and entry.size > 0
        assert re.fullmatch(r"[0-9a-f]{64}", entry.sha256)
        host = urlsplit(entry.url).netloc
        assert host
        hosts.add(host)
    assert len(hosts) <= 2


def test_default_profile_is_strict() -> None:
    parsed = cli.parser().parse_args(["image"])
    assert parsed.profile == "strict"


@pytest.mark.skipif(not Path("/usr/bin/python3").exists(), reason="no /usr/bin/python3")
def test_radio_module_loads_under_macos_python39() -> None:
    done = subprocess.run(
        ["/usr/bin/python3", "-c", "import tools.installer.radio"],
        cwd=Path(__file__).resolve().parents[1],
        capture_output=True,
        text=True,
    )
    assert done.returncode == 0, done.stderr
