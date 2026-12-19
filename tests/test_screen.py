"""hil-screen's verdict: an offline capture source is never a signal, whatever the frame shows."""

import json
from pathlib import Path

import pytest

from hil_tools.hilkit import screen
from hil_tools.hilkit.config import HilError


def jpeg(lit: bool) -> bytes:
    """A JPEG stand-in; the analysis is stubbed, so only its marker and the lit flag matter."""
    return b"\xff\xd8LIT" if lit else b"\xff\xd8DARK"


def streamer_state(online: object) -> bytes:
    return json.dumps({"ok": True, "result": {"streamer": {"source": {"online": online}}}}).encode()


@pytest.fixture
def pikvm_api(monkeypatch):
    """Answers /api/streamer/snapshot and /api/streamer from the test's values, no network.

    The image analysis is stubbed (Pillow is a bench dependency, not a test one): a lit frame
    has 1.78 % of its pixels lit, like the "NO LIVE VIDEO" placard, a dark one none.
    """
    answers: dict[str, object] = {}

    def analyze(data: bytes) -> dict[str, float]:
        lit = 0.0178 if data.endswith(b"LIT") else 0.0
        return {"width": 1920, "height": 1080, "max": 108 if lit else 0, "mean": 1.8, "lit": lit}

    monkeypatch.setattr(screen, "analyze", analyze)

    def api_get(cfg, path, *, retries=2):
        value = answers[path]
        if isinstance(value, Exception):
            raise value
        return value

    monkeypatch.setattr(screen.pikvm, "api_get", api_get)
    return answers


@pytest.mark.parametrize(
    ("lit", "state", "expected", "words"),
    [
        (True, streamer_state(False), False, "hors ligne"),
        (False, streamer_state(False), False, "hors ligne"),
        (True, streamer_state(True), True, "signal"),
        (False, streamer_state(True), False, "toute noire"),
        (True, HilError("api down"), True, "signal"),
        (True, b"not json", True, "signal"),
        (True, streamer_state("yes"), True, "signal"),
    ],
)
def test_capture_verdict(pikvm_api, tmp_path: Path, capsys, lit, state, expected, words):
    pikvm_api["/api/streamer/snapshot"] = jpeg(lit)
    pikvm_api["/api/streamer"] = state
    out = tmp_path / "shot.jpg"
    assert screen.capture({}, out) is expected
    assert out.read_bytes().startswith(b"\xff\xd8")
    assert words in capsys.readouterr().out


def test_source_online_reads_the_streamer_state(pikvm_api):
    pikvm_api["/api/streamer"] = streamer_state(True)
    assert screen.source_online({}) is True
    pikvm_api["/api/streamer"] = json.dumps({"result": {}}).encode()
    assert screen.source_online({}) is None
