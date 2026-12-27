"""tools/guest-update/rest-services.sh, with a stand-in for ``launchctl``.

The stand-in keeps a state file for each domain, printed as ``launchctl print-disabled`` does.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "guest-update" / "rest-services.sh"
CATALOGUE = ROOT / "tools" / "guest-update" / "services.tsv"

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


def rest_rows() -> list[tuple[str, str, str]]:
    """Return (group, domain, label) for every kind 'rest' row in services.tsv."""
    rows: list[tuple[str, str, str]] = []
    for raw in CATALOGUE.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        group, kind, domain, label = raw.split("\t")
        if kind == "rest":
            rows.append((group, domain, label))
    return rows


def labels(domain: str) -> list[str]:
    return [label for _, row_domain, label in rest_rows() if row_domain == domain]


@pytest.fixture
def box(tmp_path: Path) -> Path:
    (tmp_path / "bin").mkdir()
    (tmp_path / "state.system").write_text('\t"com.apple.apsd" => disabled\n')
    path = tmp_path / "bin" / "launchctl"
    path.write_text(LAUNCHCTL.format(box=tmp_path))
    path.chmod(0o755)
    shutil.copy(CATALOGUE, tmp_path / "services.tsv")
    return tmp_path


def run(
    box: Path, *arguments: str, env_extra: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    env = {
        **os.environ,
        "PATH": f"{box}/bin:{os.environ['PATH']}",
        "REST_STATE": str(box / "dtv" / "taken"),
    }
    if env_extra:
        env.update(env_extra)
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


def test_no_service_that_the_desktop_needs_is_named() -> None:
    names = labels("system") + labels("user")
    assert len(names) == len(set(names)) > 30
    assert all(n.startswith("com.apple.") for n in names)
    assert [n for n in names if KEPT.search(n)] == []


def test_on_then_off_gives_back_what_was_taken_and_no_more(box: Path) -> None:
    system, agents = labels("system"), labels("user")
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


def test_group_argument_changes_only_that_group(box: Path) -> None:
    photos = [label for group, _, label in rest_rows() if group == "photos"]
    assert len(photos) >= 3

    assert run(box, "on").returncode == 0
    all_taken = (box / "dtv" / "taken").read_text().splitlines()

    off_photos = run(box, "off", "photos")
    assert off_photos.returncode == 0, off_photos.stderr
    assert f"{len(photos)} services run again" in off_photos.stdout

    remaining = (box / "dtv" / "taken").read_text().splitlines()
    assert len(remaining) == len(all_taken) - len(photos)
    for label in photos:
        assert f"user/501 {label}" not in remaining

    show_photos = run(box, "show", "photos")
    assert show_photos.returncode == 0
    assert show_photos.stdout.count("runs") == len(photos)
    assert "rests" not in show_photos.stdout

    on_photos = run(box, "on", "photos")
    assert on_photos.returncode == 0, on_photos.stderr
    after = (box / "dtv" / "taken").read_text().splitlines()
    assert set(after) == set(all_taken)
    assert "runs" not in run(box, "show", "photos").stdout


def test_unknown_group_is_refused(box: Path) -> None:
    for bad in ("nope", "protected", "spotlight"):
        done = run(box, "on", bad)
        assert done.returncode == 2
        assert bad in done.stderr
    assert not (box / "calls").exists()


def test_missing_catalogue_fails_without_changing_anything(box: Path) -> None:
    (box / "services.tsv").unlink()
    done = run(box, "on")
    assert done.returncode == 1
    assert "services.tsv" in done.stderr
    assert not (box / "calls").exists()
    assert not (box / "dtv" / "taken").exists()

    overridden = run(box, "show", env_extra={"REST_LIST": str(box / "missing.tsv")})
    assert overridden.returncode == 1
    assert "missing.tsv" in overridden.stderr


def test_a_refusal_is_not_counted(box: Path) -> None:
    (box / "refuses").touch()
    assert run(box, "on").returncode == 0
    assert (box / "dtv" / "taken").read_text() == ""


def test_an_unknown_word_is_refused(box: Path) -> None:
    assert run(box, "maybe").returncode == 2
    assert not (box / "calls").exists()
