"""The probes of ``tests/guest`` whose answers a Mac gives, run again on a Mac of macOS 27.

The same programs run on the board (``docs/patches.md``, 0250, 0251, 0254, 0256, 0257, 0259 and
0260), and what they say there is compared with the same files.
"""

from __future__ import annotations

import platform
import subprocess
from pathlib import Path

import pytest

GUEST = Path(__file__).parent / "guest"
PROBES = (
    "work_interval_guest",
    "new_syscalls_guest",
    "vfs_names_guest",
    "wait_owner_guest",
    "mac_rights_guest",
)


def lines(text: str) -> list[str]:
    """The answers that must be the same everywhere."""
    return [line for line in text.splitlines() if "may differ" not in line]


def built(name: str, tmp_path: Path) -> Path:
    """The probe as a program of this Mac, where that is a reference."""
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        pytest.skip("a Mac's own kernel is the reference")
    if int(platform.mac_ver()[0].split(".")[0]) < 27:
        pytest.skip("the answers are those of macOS 27")
    program = tmp_path / name
    flags = ["-arch", "arm64", "-Wall", "-Wextra", "-Werror"]
    flags += ["-Wno-deprecated-declarations", "-Wno-availability", "-Wl,-undefined,dynamic_lookup"]
    subprocess.run(["xcrun", "clang", *flags, "-o", program, GUEST / f"{name}.c"], check=True)
    return program


@pytest.mark.parametrize("name", PROBES)
def test_a_mac_still_gives_the_stored_answers(name: str, tmp_path: Path) -> None:
    program = built(name, tmp_path)
    said = subprocess.run([program], check=True, capture_output=True, text=True, timeout=60).stdout
    assert lines(said) == lines((GUEST / f"{name}.expected").read_text())


def test_the_request_that_macos_loses_is_asked_for_in_one_call(tmp_path: Path) -> None:
    """A Mac is no reference here: macOS 27.0.1 loses the request, and a later one may not."""
    run = subprocess.run(
        [built("lost_request_guest", tmp_path)], capture_output=True, text=True, timeout=60
    )
    said = run.stdout.splitlines()
    assert said[0] == "a request: a thread came for it"
    lost = "a request and a guess: a thread came, with empty hands" in said
    assert said[-1] == f"lost_request_guest: {'THE REQUEST IS LOST' if lost else 'right'}"
    assert run.returncode == int(lost)


@pytest.mark.parametrize("name", PROBES)
def test_the_stored_answers_are_whole(name: str) -> None:
    stored = (GUEST / f"{name}.expected").read_text().splitlines()
    assert stored[-1].endswith(": end")
    assert len(stored) > 9
