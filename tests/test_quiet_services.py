"""tools/guest-update/quiet-services.sh, with stand-ins for ``launchctl`` and ``id``.

The stand-in keeps the state in a file and prints it as ``launchctl print-disabled`` of macOS 27.
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "guest-update" / "quiet-services.sh"

LAUNCHCTL = """#!/bin/sh
state={box}/state; echo "$@" >> {box}/calls
case "$1" in
print-disabled)
    printf 'disabled services = {{\\n'; cat "$state"; printf '}}\\n' ;;
enable | disable)
    [ -e {box}/refuses ] && exit 1
    name=${{2#system/}}; grep -v "\\"$name\\"" "$state" > "$state.new"
    printf '\\t"%s" => %sd\\n' "$name" "$1" >> "$state.new"; mv "$state.new" "$state" ;;
esac
"""


@pytest.fixture
def box(tmp_path: Path) -> Path:
    (tmp_path / "bin").mkdir()
    (tmp_path / "state").write_text(
        '\t"com.apple.ftpd" => disabled\n\t"com.openssh.sshd" => enabled\n'
    )
    for name, body in (
        ("launchctl", LAUNCHCTL.format(box=tmp_path)),
        ("id", '#!/bin/sh\necho "${FAKE_UID:-0}"\n'),
    ):
        path = tmp_path / "bin" / name
        path.write_text(body)
        path.chmod(0o755)
    return tmp_path


def run(box: Path, *arguments: str, uid: str = "0") -> subprocess.CompletedProcess[str]:
    (box / "calls").write_text("")
    env = {**os.environ, "PATH": f"{box}/bin:{os.environ['PATH']}", "FAKE_UID": uid}
    return subprocess.run(
        ["/bin/sh", str(SCRIPT), *arguments],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )


def changes(box: Path) -> list[str]:
    return [c for c in (box / "calls").read_text().splitlines() if not c.startswith("print-")]


def test_disables_the_two_and_a_second_run_does_nothing(box: Path) -> None:
    others = (box / "state").read_text()
    done = run(box)
    assert done.returncode == 0, done.stderr
    assert changes(box) == [
        "disable system/com.apple.fairplayd",
        "kill 9 system/com.apple.fairplayd",
        "disable system/com.apple.lskdd",
        "kill 9 system/com.apple.lskdd",
    ]
    assert (box / "state").read_text().startswith(others)
    again = run(box)
    assert (again.returncode, again.stdout, changes(box)) == (0, "", [])


def test_undo_gives_them_back_and_only_what_was_taken(box: Path) -> None:
    assert (run(box, "--undo").returncode, changes(box)) == (0, [])
    run(box)
    done = run(box, "--undo")
    assert done.returncode == 0
    assert changes(box) == ["enable system/com.apple.fairplayd", "enable system/com.apple.lskdd"]
    assert (run(box, "--undo").returncode, changes(box)) == (0, [])


def test_says_when_it_cannot(box: Path) -> None:
    done = run(box, uid="501")
    assert done.returncode == 1
    assert "root" in done.stdout
    assert changes(box) == []
    (box / "refuses").touch()
    done = run(box)
    assert done.returncode == 1
    assert done.stdout.count("launchctl refused") == 2
