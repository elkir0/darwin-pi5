"""tools/guest-update/rest-services.sh, with a stand-in for ``launchctl``.

The stand-in keeps a state file for each domain, printed as ``launchctl print-disabled`` does.
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "guest-update" / "rest-services.sh"

LAUNCHCTL = """#!/bin/sh
echo "$@" >> {box}/calls
f() {{ echo "{box}/state.$(echo "$1" | tr / _)"; }}
case "$1" in
print-disabled)
    printf 'disabled services = {{\\n'; cat "$(f "$2")" 2> /dev/null; printf '}}\\n' ;;
enable | disable)
    [ -e {box}/refuses ] && exit 1
    name=${{2##*/}} s=$(f "${{2%/*}}"); touch "$s"; grep -v "\\"$name\\"" "$s" > "$s.new"
    printf '\\t"%s" => %sd\\n' "$name" "$1" >> "$s.new"; mv "$s.new" "$s" ;;
esac
"""

# What the desktop, the network, the accounts and the disks need: never to be put to rest.
KEPT = re.compile(
    r"WindowServer|loginwindow|Dock|Finder|cfprefsd|opendirectoryd|securityd|\.secd|trustd|tccd|"
    r"syspolicyd|amfid|sandboxd|coreaudiod|audiomxd|configd|mDNSResponder|airportd|wifi|bluetooth|"
    r"diskarbitrationd|fseventsd|\.mds|corespotlightd|iconservices|WindowManager|NotificationCenter|"
    r"usernoted|runningboardd|dasd|\.logd|notifyd|powerd|geod|locationd|cloudd|bird|accountsd|akd|"
    r"campo|mobileassetd|\.lsd|pkd|photolibraryd|darwintv"
)


@pytest.fixture
def box(tmp_path: Path) -> Path:
    (tmp_path / "bin").mkdir()
    (tmp_path / "state.system").write_text('\t"com.apple.apsd" => disabled\n')
    path = tmp_path / "bin" / "launchctl"
    path.write_text(LAUNCHCTL.format(box=tmp_path))
    path.chmod(0o755)
    return tmp_path


def run(box: Path, *arguments: str) -> subprocess.CompletedProcess[str]:
    env = {
        **os.environ,
        "PATH": f"{box}/bin:{os.environ['PATH']}",
        "REST_STATE": str(box / "dtv" / "taken"),
    }
    script = SCRIPT.read_text().replace("PATH=/usr/bin:/bin:/usr/sbin:/sbin", ":")
    copy = box / "rest-services.sh"
    copy.write_text(script)
    return subprocess.run(
        ["/bin/sh", str(copy), *arguments],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )


def labels(name: str) -> list[str]:
    found = re.search(rf'^{name}="\n(.*?)^"$', SCRIPT.read_text(), re.M | re.S)
    assert found
    return found[1].split()


def test_no_service_that_the_desktop_needs_is_named() -> None:
    names = labels("SYSTEM") + labels("AGENTS")
    assert len(names) == len(set(names)) > 30
    assert all(n.startswith("com.apple.") for n in names)
    assert [n for n in names if KEPT.search(n)] == []


def test_on_then_off_gives_back_what_was_taken_and_no_more(box: Path) -> None:
    system, agents = labels("SYSTEM"), labels("AGENTS")
    done = run(box, "on")
    assert done.returncode == 0, done.stderr
    taken = (box / "dtv" / "taken").read_text().splitlines()
    assert len(taken) == len(system) + len(agents) - 1
    assert "system com.apple.apsd" not in taken, "it was disabled before us"
    assert f"user/501 {agents[0]}" in taken
    assert "runs" not in run(box, "show").stdout

    assert run(box, "on").returncode == 0
    assert (box / "dtv" / "taken").read_text().splitlines() == taken, "a second run adds nothing"

    assert run(box, "off").returncode == 0
    state = (box / "state.system").read_text() + (box / "state.user_501").read_text()
    assert re.findall(r'"(.*)" => disabled', state) == ["com.apple.apsd"]
    assert not (box / "dtv" / "taken").exists()
    assert "nothing was put to rest" in run(box, "off").stdout


def test_a_refusal_is_not_counted(box: Path) -> None:
    (box / "refuses").touch()
    assert run(box, "on").returncode == 0
    assert (box / "dtv" / "taken").read_text() == ""


def test_an_unknown_word_is_refused(box: Path) -> None:
    assert run(box, "maybe").returncode == 2
    assert not (box / "calls").exists()
