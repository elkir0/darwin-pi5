"""``configs/macos-27/lab``: the probes the lab's macOS 27 root boots with.

The recipe copies listed guest paths only, extras included, so the files of the lab's ``--extra``
directories and the programs the session probe runs have to be in ``lab/paths.txt``. The plists
parse, every file and every program is listed (no path twice), the recipe of the README names
every ``--extra`` directory, ``dtv-sessionprobe`` parses as POSIX ``sh``, its loop appends
passes framed by their markers and tagged on the console, where programs are missing (a Linux
CI) as well as on a Mac, its ``run`` kills a command that hangs (``/usr/bin/uptime`` in
m27-b66) and lets one that ends through, and the measures that may not answer (``sysctl hw.memsize
vm.swapusage`` in m27-b70 to m27-b74) come after the pass's end, for the file only.
"""

from __future__ import annotations

import os
import plistlib
import re
import shutil
import signal
import subprocess
import time
from contextlib import suppress
from pathlib import Path

import pytest

from tools.rootimage.codeedit import parse_edits

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / "configs" / "macos-27" / "lab"
SEPGUARD = LAB / "sepguard.edits"
PLISTFILE = "/System/Library/OpenDirectory/Modules/PlistFile.bundle/Contents/MacOS/PlistFile"
EXTRAS = ("logread", "sync", "sessionprobe", "prefs")
PROBE = LAB / "sessionprobe" / "usr" / "local" / "bin" / "dtv-sessionprobe"
PLISTS = sorted(LAB.glob("*/System/Library/LaunchDaemons/*.plist"))
WATCHED = (
    "WindowServer",
    "loginwindow",
    "Dock",
    "Finder",
    "SystemUIServer",
    "ControlCenter",
    "WallpaperAgent",
    "pboard",
    "launchd",
    "lsd",
    "SecurityAgent",
    "authorizationhost",
)
# an absolute path of a program, as the probe writes them
PROGRAM = re.compile(
    r"(?<![\w./-])(/(?:bin|sbin|usr/bin|usr/sbin|usr/libexec|usr/local/bin)/[\w.+-]+)"
)
# a pass of the file, whole: its markers included
PASS = re.compile(rb"^(dtv session: begin (\d+) \d+\n.*?^dtv session: end \2 \d+\n)", re.M | re.S)


def listed(path: Path) -> list[str]:
    """The paths a list file names, one per line, comment lines out."""
    lines = path.read_text().splitlines()
    return [line.strip() for line in lines if line.strip() and not line.startswith("#")]


def read(path: Path) -> bytes:
    return path.read_bytes() if path.exists() else b""


@pytest.mark.parametrize("plist", PLISTS, ids=lambda p: p.name)
def test_lab_plists_parse(plist: Path) -> None:
    with plist.open("rb") as stream:
        content = plistlib.load(stream)
    arguments = content["ProgramArguments"]
    assert content["Label"] == plist.stem
    assert arguments and all(isinstance(arg, str) for arg in arguments)
    assert content["RunAtLoad"] is True


def test_extra_files_and_probe_programs_are_listed() -> None:
    paths = listed(LAB / "paths.txt")
    assert len(paths) == len(set(paths)), "a path listed twice"
    for extra in EXTRAS:
        for file in (LAB / extra).rglob("*"):
            if file.is_file():
                assert "/" + file.relative_to(LAB / extra).as_posix() in paths, file
    programs = set(PROGRAM.findall(PROBE.read_text()))
    assert "/bin/ps" in programs, "the pattern no longer finds what the probe runs"
    assert programs <= set(paths), programs - set(paths)


def test_recipe_names_every_extra_directory() -> None:
    readme = (LAB / "README.md").read_text()
    for extra in EXTRAS:
        assert f"--extra configs/macos-27/lab/{extra}" in readme, extra


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_sessionprobe_parses_as_sh() -> None:
    subprocess.run(["/bin/sh", "-n", str(PROBE)], check=True)


def test_sessionprobe_does_without_the_images_of_opendirectoryd() -> None:
    """From m27-b78 to m27-b83 the file of every boot ended at the images; no second pass came."""
    launchdaemons = LAB / "sessionprobe" / "System" / "Library" / "LaunchDaemons"
    plist = launchdaemons / "com.darwintv.lab-session.plist"
    environment = plistlib.loads(plist.read_bytes())["EnvironmentVariables"]
    assert environment == {"DTV_SESSION_ODIMAGES": "0"}


@pytest.mark.skipif(not os.path.exists("/bin/sleep"), reason="the probe waits with /bin/sleep")
def test_sessionprobe_appends_tagged_passes(tmp_path: Path) -> None:
    out = tmp_path / "dtv-session.txt"
    console = tmp_path / "console.txt"
    env = {
        **os.environ,
        "DTV_SESSION_DELAY": "0",
        "DTV_SESSION_INTERVAL": "1",
        "DTV_SESSION_MAX": "2",
        "DTV_SESSION_OUT": str(out),
        "DTV_SESSION_CONSOLE": str(console),
        "DTV_SESSION_ODIMAGES": "0",  # not the host's opendirectoryd
    }
    probe = subprocess.Popen(
        ["/bin/sh", str(PROBE)],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    try:
        deadline = time.monotonic() + 30
        while b"dtv session: end 2 " not in read(out) and time.monotonic() < deadline:
            time.sleep(0.05)
        time.sleep(1.5)  # one interval more: the limit of two passes holds
    finally:
        with suppress(ProcessLookupError):
            # the loop ends only with its process: its sleep goes with it
            os.killpg(probe.pid, signal.SIGKILL)
        probe.wait()

    passes = PASS.findall(read(out))
    assert [int(number) for _, number in passes] == [1, 2]
    # the table of ps is in the pass; a program macOS only has may be missing (its error is too)
    assert re.search(rb"^\s*PID\s+PPID\s+UID\s+ELAPSED\s+STAT\s+COMM$", passes[0][0], re.M)
    # what is left of the root too (the host's root here)
    filesystem = rb"^Filesystem\s+1024-blocks\s+Used\s+Available\s+Capacity"
    assert re.search(filesystem, passes[0][0], re.M)
    for name in WATCHED:
        pattern = rf"^{name} (pid=\d+ uid=-?\d+ etime=[\d:.-]+ state=\S+|absent)$".encode()
        assert re.search(pattern, passes[0][0], re.M), name
    # the console gets the last pass, every line tagged; the file keeps its lines untagged
    tag = b"dtv session 2: "
    console_lines = read(console).split(b"\n")
    assert console_lines[-1] == b""
    assert all(line.startswith(tag) for line in console_lines[:-1])
    untagged = [line[len(tag) :] for line in console_lines[:-1]]
    assert untagged == passes[1][0].split(b"\n")[:-1]
    assert b"dtv session 2: " not in read(out)
    # the measures that may not answer are after the end of the pass, in the file only
    whole = read(out)
    first = whole.index(b"dtv session: end 1 ")
    measures = re.search(
        rb"^dtv session: measures 1 \d+\n(.*?)^dtv session: begin 2 ", whole[first:], re.M | re.S
    )
    assert measures, "no measures between the first pass and the second"
    assert b"Mach Virtual Memory Statistics" in measures.group(
        1
    ) or b"hung: /usr/bin/vm_stat" in measures.group(1)
    assert not any(
        b"dtv session: measures" in line or b"Mach Virtual" in line for line in console_lines
    )
    # the summary of the pass is inside it: written before the measures began
    assert b"Dock " in whole[:first]
    # each measure names itself first: in m27-b75 nothing followed "measures 1", so which one hung
    # could not be read
    named = re.findall(rb"^dtv session: measure 1: (\S+)", measures.group(1), re.M)
    assert named == [
        b"/usr/bin/vm_stat",
        b"/usr/sbin/sysctl",
        b"/usr/sbin/sysctl",
        b"/usr/bin/memory_pressure",
        b"/usr/bin/uptime",
    ], named
    assert b"dtv session: measured 1 " in measures.group(1)


def _run_of_the_probe(tmp_path: Path, limit: int, command: str) -> tuple[str, str]:
    """The ``run`` function of the probe, run alone in /bin/sh: status and lines of one command."""
    match = re.search(r"^run\(\) \{\n.*?^\}\n", PROBE.read_text(), re.M | re.S)
    assert match, "the run function of dtv-sessionprobe"
    script = tmp_path / "run.sh"
    script.write_text(
        f"limit={limit}\ncapture=$PWD/capture\nlines=\n"
        'line() { lines="$lines$1\n"; }\n' + match.group(0) + f"run {command}\n"
        'printf \'%s|%s\\n\' "$status" "$lines"\n'
    )
    done = subprocess.run(
        ["/bin/sh", str(script)], cwd=tmp_path, capture_output=True, text=True, timeout=30
    )
    assert done.returncode == 0, done.stderr
    return done.stdout.rstrip("\n").split("|", 1)


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_sessionprobe_kills_a_command_that_hangs(tmp_path: Path) -> None:
    # /usr/bin/uptime never returned in m27-b66: the passes after the first never came
    started = time.monotonic()
    status, lines = _run_of_the_probe(tmp_path, 1, "/bin/sleep 60")
    assert time.monotonic() - started < 10
    assert status == "137"
    assert lines == "hung: /bin/sleep 60 killed after 1 s"


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_sessionprobe_runs_a_command_that_ends(tmp_path: Path) -> None:
    status, lines = _run_of_the_probe(tmp_path, 5, "/bin/echo ok")
    assert status == "0"
    assert lines == "ok"


def test_the_sep_guard_edits_three_words_of_the_plistfile_module() -> None:
    """sepguard.edits (Q157, tag sepcredentials=NULL-GUARD-LAB): one guest path, three words, each
    a different word; the path is under the Open Directory tree the root carries, and the recipe
    of the README names the file."""
    edits = parse_edits(SEPGUARD)
    assert list(edits) == [PLISTFILE]
    words = edits[PLISTFILE]
    assert [(hex(w.offset), hex(w.expected), hex(w.new)) for w in words] == [
        ("0x30a84", "0xca1e07d0", "0xb4000060"),
        ("0x30a88", "0xb6f00050", "0x17ffe60e"),
        ("0x30a90", "0x17ffe60c", "0xd65f03c0"),
    ]
    assert "# Lab workaround of Q157" in SEPGUARD.read_text()
    trees = (ROOT / "configs" / "macos-27" / "include-trees.txt").read_text()
    assert "/System/Library/OpenDirectory/\n" in trees  # the tree the closure takes the module from
    assert "--code-edits configs/macos-27/lab/sepguard.edits" in (LAB / "README.md").read_text()


def test_log_directories_each_have_an_owner_and_a_mode() -> None:
    """logs-dirs.txt: the Data template's directories under /Library/Logs and
    /Library/CoreAnalytics, where ReportCrash and analyticsd write, each with one row of
    logs-owners.tsv (PATH, UID, GID, octal mode), and none of them a directory or an owner the
    other lab lists already name."""
    dirs = listed(LAB / "logs-dirs.txt")
    assert len(dirs) == len(set(dirs)), "a directory listed twice"
    assert dirs[0] == "/Library/Logs"
    others = listed(LAB / "dirs.txt") + listed(LAB / "windowserver-dirs.txt")
    assert set(dirs).isdisjoint(others), set(dirs) & set(others)
    rows = [line.split("\t") for line in listed(LAB / "logs-owners.tsv")]
    owners = {row[0]: row[1:] for row in rows}
    assert len(owners) == len(rows), "a path listed twice"
    assert owners.keys() == set(dirs), owners.keys() ^ set(dirs)
    for uid, gid, mode in owners.values():
        assert uid.isdigit() and gid.isdigit()
        assert re.fullmatch(r"0[0-7]{3}", mode), mode
    windowserver = {line.split("\t")[0] for line in listed(LAB / "windowserver-owners.tsv")}
    assert owners.keys().isdisjoint(windowserver), owners.keys() & windowserver


@pytest.mark.parametrize(
    ("edits", "tag", "daemons"),
    [
        ("push-off.edits", "push=OFF-LAB", ["com.apple.apsd", "com.apple.mobileactivationd"]),
        (
            "loops-off.edits",
            "loops=OFF-LAB",
            ["com.apple.contextstored", "com.apple.airportd", "com.apple.Kerberos.digest-service"],
        ),
    ],
)
def test_daemons_that_loop_are_left_out(edits: str, tag: str, daemons: list[str]) -> None:
    """An edits file of daemons left out: ``drop`` lines only, one LaunchDaemon each, its
    boot tag on the first line, and the file named by the README's recipe."""
    text = (LAB / edits).read_text()
    lines = [line for line in text.splitlines() if line.strip()]
    assert all(
        line.startswith("#") or line.startswith("drop /System/Library/LaunchDaemons/")
        for line in lines
    )
    assert tag in lines[0], lines[0]
    drops = [line.removeprefix("drop ") for line in lines if not line.startswith("#")]
    assert drops == [f"/System/Library/LaunchDaemons/{daemon}.plist" for daemon in daemons], drops
    assert f"--plist-edit configs/macos-27/lab/{edits}" in (LAB / "README.md").read_text()


def test_the_screen_saver_never_starts_in_the_lab() -> None:
    """The lab's com.apple.screensaver.plist disarms the screen saver for the session and for the
    login window, is listed for the recipe, and its boot tag is in the README."""
    with (LAB / "prefs/Library/Preferences/com.apple.screensaver.plist").open("rb") as stream:
        assert plistlib.load(stream) == {"idleTime": 0, "loginWindowIdleTime": 0}
    assert "/Library/Preferences/com.apple.screensaver.plist" in listed(LAB / "paths.txt")
    assert "screensaver=OFF-LAB" in (LAB / "README.md").read_text()


def test_the_display_never_sleeps_in_the_lab() -> None:
    """The lab's com.apple.PowerManagement.plist disarms the display sleep timer on every power
    source, is listed for the recipe, and its boot tag is in the README."""
    with (LAB / "prefs/Library/Preferences/com.apple.PowerManagement.plist").open("rb") as stream:
        preferences = plistlib.load(stream)
    assert sorted(preferences) == ["AC Power", "Battery Power", "UPS Power"]
    assert all(
        value == {"Display Sleep Timer": 0, "Display Sleep Uses Timer": False}
        for value in preferences.values()
    )
    assert "/Library/Preferences/com.apple.PowerManagement.plist" in listed(LAB / "paths.txt")
    assert "displaysleep=OFF-LAB" in (LAB / "README.md").read_text()


def test_nsurlsessionds_relaunch_is_throttled() -> None:
    """nsurlsessiond.edits: one ``set`` of ``ThrottleInterval`` at an hour, its boot tag on the
    first line, the file named by the README's recipe; the folders it once laid in the image are
    gone."""
    text = (LAB / "nsurlsessiond.edits").read_text()
    lines = [line for line in text.splitlines() if line.strip()]
    assert "nsurlsessiond=THROTTLED-LAB" in lines[0], lines[0]
    operations = [line for line in lines if not line.startswith("#")]
    assert operations == [
        "set /System/Library/LaunchDaemons/com.apple.nsurlsessiond.plist ThrottleInterval integer"
        " 3600"
    ]
    readme = (LAB / "README.md").read_text()
    assert "--plist-edit configs/macos-27/lab/nsurlsessiond.edits" in readme
    assert "nsurlsessiond=THROTTLED-LAB" in readme
    assert not (LAB / "nsurlsessiond-dirs.txt").exists()
    assert not (LAB / "nsurlsessiond-owners.tsv").exists()


def test_the_wallpaper_agent_starts_with_the_session() -> None:
    """wallpaperagent.edits: one ``set`` of ``RunAtLoad``, its boot tag on the first line, the file
    named by the README's recipe."""
    text = (LAB / "wallpaperagent.edits").read_text()
    lines = [line for line in text.splitlines() if line.strip()]
    assert "wallpaperagent=RUNATLOAD-LAB" in lines[0], lines[0]
    operations = [line for line in lines if not line.startswith("#")]
    assert operations == [
        "set /System/Library/LaunchAgents/com.apple.wallpaper.plist RunAtLoad bool true"
    ]
    readme = (LAB / "README.md").read_text()
    assert "--plist-edit configs/macos-27/lab/wallpaperagent.edits" in readme
    assert "wallpaperagent=RUNATLOAD-LAB" in readme


def test_xprotectd_is_not_relaunched() -> None:
    """xprotectd.edits: one ``delete`` of ``KeepAlive``, its boot tag on the first line, the file
    named by the README's recipe, and the row of the security debt that carries the tag."""
    text = (LAB / "xprotectd.edits").read_text()
    lines = [line for line in text.splitlines() if line.strip()]
    assert "xprotectd=NO-RELAUNCH-LAB" in lines[0], lines[0]
    operations = [line for line in lines if not line.startswith("#")]
    assert operations == [
        "delete /System/Library/LaunchDaemons/com.apple.security.xprotectd.plist KeepAlive"
    ]
    readme = (LAB / "README.md").read_text()
    assert "--plist-edit configs/macos-27/lab/xprotectd.edits" in readme
    debt = (ROOT / "docs" / "security-debt.md").read_text()
    assert "xprotectd=NO-RELAUNCH-LAB" in debt


def test_windowserver_is_started_with_debug() -> None:
    """windowserver-debug.edits: one ``append`` of ``-debug`` to the arguments of WindowServer, its
    boot tag on the first line, and the file named by the README's recipe."""
    text = (LAB / "windowserver-debug.edits").read_text()
    lines = [line for line in text.splitlines() if line.strip()]
    assert "wsdebug=NO-COUNTDOWN-LAB" in lines[0], lines[0]
    assert [line for line in lines if not line.startswith("#")] == [
        "append /System/Library/LaunchDaemons/com.apple.WindowServer.plist "
        "ProgramArguments string -debug"
    ]
    readme = (LAB / "README.md").read_text()
    assert "--plist-edit configs/macos-27/lab/windowserver-debug.edits" in readme


def _owners_rows(name: str) -> dict[str, list[str]]:
    rows = [line.split("\t") for line in listed(LAB / name)]
    owners = {row[0]: row[1:] for row in rows}
    assert len(owners) == len(rows), "a path listed twice"
    for uid, gid, mode in owners.values():
        assert uid.isdigit() and gid.isdigit()
        assert re.fullmatch(r"0[0-7]{3}", mode), mode
    return owners


def test_system_home_folders_each_have_an_owner_and_a_mode() -> None:
    """homes-dirs.txt: the home folder under /private/var/db of 28 system accounts (a Mac
    has 40, the root had 12), each with one row of homes-owners.tsv whose owner is the
    account's uid, and a directory no other lab list names: without them analyticsd and
    nsurlsessiond exited with 1 at every request (m27-b76) and SecurityAgent could not
    make its caches (Q158)."""
    dirs = listed(LAB / "homes-dirs.txt")
    assert len(dirs) == 28 == len(set(dirs)), dirs
    assert all(re.fullmatch(r"/private/var/db/[A-Za-z.]+", d) for d in dirs), dirs
    others = (
        listed(LAB / "dirs.txt")
        + listed(LAB / "logs-dirs.txt")
        + listed(LAB / "windowserver-dirs.txt")
    )
    assert set(dirs).isdisjoint(others), set(dirs) & set(others)
    owners = _owners_rows("homes-owners.tsv")
    assert owners.keys() == set(dirs), owners.keys() ^ set(dirs)
    # the owner is the account of the folder's name, never root
    assert all(uid != "0" for uid, gid, mode in owners.values())
    assert owners["/private/var/db/securityagent"] == ["92", "92", "0750"]
    assert owners["/private/var/db/analyticsd"] == ["263", "263", "0750"]
    recipe = (LAB / "README.md").read_text()
    assert "--owners configs/macos-27/lab/homes-owners.tsv" in recipe


def test_coreduet_directories_each_have_an_owner_and_a_mode() -> None:
    """coreduet-dirs.txt: CoreDuet's store as this Mac has it, each directory with one row of
    the owners file (contextstored aborts on a nil knowledge directory)."""
    dirs = listed(LAB / "coreduet-dirs.txt")
    assert dirs == [
        "/private/var/db/CoreDuet",
        "/private/var/db/CoreDuet/Caches",
        "/private/var/db/CoreDuet/People",
        "/private/var/db/DuetActivityScheduler",
    ], dirs
    others = (
        listed(LAB / "dirs.txt")
        + listed(LAB / "logs-dirs.txt")
        + listed(LAB / "windowserver-dirs.txt")
    )
    others += listed(LAB / "homes-dirs.txt")
    assert set(dirs).isdisjoint(others), set(dirs) & set(others)
    owners = _owners_rows("coreduet-owners.tsv")
    assert owners.keys() == set(dirs), owners.keys() ^ set(dirs)
    assert owners["/private/var/db/CoreDuet/Caches"] == ["0", "0", "0700"]
    assert "--owners configs/macos-27/lab/coreduet-owners.tsv" in (LAB / "README.md").read_text()


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_recipe_merge_commands_keep_the_lab_entries(tmp_path: Path) -> None:
    """The two commands of the README that merge the closure's lists with the lab's,
    run as the README has them (the closure's ``paths.txt`` and ``dirs.txt`` in the
    working directory, the lab's lists under ``configs/macos-27/lab``): every lab entry
    is in the merged list as itself. With two files ``grep`` names the file of each
    line unless it is told not to: the lists of the first root meant to carry the log
    directories had lost them that way (m27-b73)."""
    commands = {}
    for line in (LAB / "README.md").read_text().splitlines():
        if line.startswith("{ cat dirs.txt;"):
            commands["dirs-lab.txt"] = line
        elif line.startswith("{ cat paths.txt;"):
            commands["paths-lab.txt"] = line
    assert len(commands) == 2, commands
    shutil.copytree(LAB, tmp_path / "configs" / "macos-27" / "lab")
    (tmp_path / "dirs.txt").write_text("/System\n")
    (tmp_path / "paths.txt").write_text("/System/Library/CoreServices/SystemVersion.plist\n")
    merged = {}
    for name, command in commands.items():
        done = subprocess.run(
            ["/bin/sh", "-c", command],
            cwd=tmp_path,
            env={**os.environ, "PATH": "/usr/bin:/bin"},
            capture_output=True,
            text=True,
            timeout=30,
        )
        assert done.returncode == 0, done.stderr
        merged[name] = listed(tmp_path / name)
    for name, files in (
        ("dirs-lab.txt", ("dirs.txt", "logs-dirs.txt")),
        ("paths-lab.txt", ("paths.txt",)),
    ):
        entries = [entry for file in files for entry in listed(LAB / file)]
        assert entries, files
        assert set(entries) <= set(merged[name]), set(entries) - set(merged[name])
        assert not any(".txt:" in line for line in merged[name]), "grep named the file of a line"


def test_the_fonts_of_a_latin_desktop() -> None:
    """``fonts.txt`` (m27-b86: no font in the root, and fontd ended Finder on each of its requests):
    font files of the system's directory, one per line, the system font and the last resort among
    them, none of the files too heavy for the RAM disk of the lab, and the closure of the README
    names the list."""
    fonts = listed(ROOT / "configs" / "macos-27" / "fonts.txt")
    assert len(fonts) == len(set(fonts)), "a font listed twice"
    names = [font.removeprefix("/System/Library/Fonts/") for font in fonts]
    assert all(
        "/" not in name and name.rsplit(".", 1)[-1] in {"ttf", "ttc", "otf"} for name in names
    )
    assert {
        "SFNS.ttf",
        "SFNSRounded.ttf",
        "Helvetica.ttc",
        "LastResort.otf",
        "Apple Symbols.ttf",
    } <= set(names)
    heavy = {
        "Apple Color Emoji.ttc",
        "STHeiti Light.ttc",
        "STHeiti Medium.ttc",
        "AppleSDGothicNeo.ttc",
        "AquaKana.ttc",
        "DecoTypeNastaleeqUrdu.ttc",
    }
    assert heavy.isdisjoint(names)
    assert (
        "--include-file configs/macos-27/fonts.txt"
        in (ROOT / "configs" / "macos-27" / "README.md").read_text()
    )
