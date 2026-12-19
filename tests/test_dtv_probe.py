"""``configs/macos-27/lab``: the probe of the multi-user route, its daemon and its reader.

The guest of that route has no shell, so macOS is observed by a LaunchDaemon of the lab placed in
Data: ``/Library/LaunchDaemons`` and ``/usr/local/libexec/dtv`` are Data's through the firmlinks,
and ``scripts/apfs-guest-pass.sh`` stages both files there, owned by root:wheel (launchd refuses a
daemon of another owner). The plist must be the one launchd loads and nothing more; the pass must be
POSIX ``sh`` — no bashism — with each of its six sections titled, a new file per pass under
``/private/var/tmp/dtv-probe`` and never an overwrite, and a program that is missing, fails or never
answers must leave one line and not end the passes (Q147, Q156 of the session probe). The reader
prints the newest pass, and filters it when asked.
"""

from __future__ import annotations

import os
import plistlib
import re
import subprocess
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / "configs" / "macos-27" / "lab"
PLIST = LAB / "dtv-probe.plist"
PROBE = LAB / "dtv-probe"
READER = LAB / "dtv-probe-read"
# a pass, whole: the title of each section, with the command line that fills it
TITLES = (
    "1. date",
    "2. mount",
    "3. ls -ld /Users/dtv /private/var/tmp",
    "4. ps -axo pid,ppid,uid,etime,comm",
    "5. launchctl list (first 60 lines)",
    "6. vm_stat",
)
# the programs of those sections, by full path: a daemon's PATH is not the shell's
PROGRAMS = ("/bin/date", "/sbin/mount", "/bin/ls", "/bin/ps", "/bin/launchctl", "/usr/bin/vm_stat")
# what a POSIX sh does not have
BASHISMS = ("[[", "function ", "local ", "declare ", "shopt ", "pipefail", "echo -e", "$'")
PASS_FILE = re.compile(r"passage-\d{8}T\d{6}Z\.txt")


def passes(directory: Path) -> list[Path]:
    """The passes of a directory, oldest name first."""
    return sorted(directory.glob("passage-*.txt"))


def run_probe(directory: Path) -> subprocess.CompletedProcess[str]:
    """One pass, written into ``directory`` (the probe's DTV_PROBE_DIR, as on the bench's Mac)."""
    return subprocess.run(
        ["/bin/sh", str(PROBE)],
        env={**os.environ, "DTV_PROBE_DIR": str(directory)},
        capture_output=True,
        text=True,
        check=False,
        timeout=300,
    )


def read(*arguments: str) -> str:
    """The reader's output, on a command line it must accept."""
    done = subprocess.run(
        ["/bin/sh", str(READER), *arguments], capture_output=True, text=True, check=False
    )
    assert done.returncode == 0, done.stderr
    return done.stdout


def function(name: str) -> str:
    """One shell function of the probe, as the file has it."""
    match = re.search(rf"^{name}\(\) \{{\n.*?^\}}\n", PROBE.read_text(), re.M | re.S)
    assert match, f"the {name} function of dtv-probe"
    return match.group(0)


def test_the_daemon_plist_is_the_one_launchd_loads() -> None:
    """RunAtLoad and a 120 s interval, the program of Data, its output in /private/var/tmp, and
    nothing launchd would not need: a skeleton the guest pass copies as
    com.darwintv.probe.plist."""
    content = plistlib.loads(PLIST.read_bytes())
    assert content == {
        "Label": "com.darwintv.probe",
        "ProgramArguments": ["/bin/sh", "/usr/local/libexec/dtv/dtv-probe"],
        "RunAtLoad": True,
        "StartInterval": 120,
        "StandardOutPath": "/private/var/tmp/dtv-probe/probe.out",
        "StandardErrorPath": "/private/var/tmp/dtv-probe/probe.err",
    }


@pytest.mark.skipif(not os.path.exists("/usr/bin/plutil"), reason="plutil is macOS's")
def test_the_daemon_plist_passes_plutil_lint() -> None:
    lint = subprocess.run(
        ["/usr/bin/plutil", "-lint", str(PLIST)], capture_output=True, text=True, check=False
    )
    assert lint.returncode == 0, lint.stdout + lint.stderr


def test_the_probe_is_posix_sh() -> None:
    """The guest's /bin/sh runs it, so a bashism would end the pass before its second section."""
    text = PROBE.read_text()
    assert text.startswith("#!/bin/sh\n")
    for bashism in BASHISMS:
        assert bashism not in text, bashism
    for program in PROGRAMS:
        assert program in text, program


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_the_probe_parses_as_sh() -> None:
    subprocess.run(["/bin/sh", "-n", str(PROBE)], check=True)


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_a_pass_holds_the_six_sections_in_order(tmp_path: Path) -> None:
    directory = tmp_path / "passes"
    done = run_probe(directory)
    assert done.returncode == 0, done.stderr
    files = passes(directory)
    assert len(files) == 1, files
    assert PASS_FILE.fullmatch(files[0].name), files[0].name
    text = files[0].read_text()
    assert re.findall(r"^=== (.+) ===$", text, re.M) == list(TITLES)
    # the section of `date` holds the guest's date, and only the pass file is on stdout: launchd
    # sends it to /private/var/tmp/dtv-probe/probe.out
    assert re.search(r"^=== 1\. date ===\n\S.*\d{4}\n", text, re.M), text[:400]
    assert done.stdout == f"dtv probe: {files[0]}\n"


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_a_second_pass_never_overwrites_the_first(tmp_path: Path) -> None:
    directory = tmp_path / "passes"
    assert run_probe(directory).returncode == 0
    first = passes(directory)
    assert len(first) == 1, first
    kept = first[0].read_bytes()
    assert run_probe(directory).returncode == 0
    both = passes(directory)
    assert len(both) == 2, both
    assert both[0].read_bytes() == kept, "the first pass was written again"
    # dernier.txt is a relative link to the newest pass, so the directory can be copied
    link = directory / "dernier.txt"
    assert link.is_symlink(), link
    assert os.readlink(link) == both[-1].name, os.readlink(link)


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_a_program_missing_failing_or_hanging_does_not_end_a_pass(tmp_path: Path) -> None:
    """Q147 and Q156 in the session probe: a program that never answered stopped the passes after
    the first. Each of the four cases leaves its line, and the sections after it are written."""
    script = tmp_path / "sections.sh"
    script.write_text(
        "limit=1\n"
        "capture=$PWD/capture\n"
        + function("header")
        + function("run")
        + function("section")
        + "section '1. date' 0 /usr/bin/dtv-probe-not-there\n"
        + "section '2. mount' 0 /bin/sh -c 'exit 3'\n"
        + "section '3. lines' 1 /bin/sh -c 'printf \"a\\nb\\nc\\n\"'\n"
        + "section '4. hung' 0 /bin/sleep 30\n"
    )
    started = time.monotonic()
    done = subprocess.run(
        ["/bin/sh", str(script)], cwd=tmp_path, capture_output=True, text=True, timeout=120
    )
    assert done.returncode == 0, done.stderr
    assert time.monotonic() - started < 30
    assert "=== 1. date ===\nmissing: /usr/bin/dtv-probe-not-there\n" in done.stdout
    assert "=== 2. mount ===\nfailed (3): /bin/sh -c exit 3\n" in done.stdout
    # at most the one line asked for, and the group of the pass goes on after it
    assert "=== 3. lines ===\na\n\n=== 4. hung ===\n" in done.stdout, done.stdout
    assert "hung: /bin/sleep 30 killed after 1 s\n" in done.stdout


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_the_reader_prints_the_newest_pass(tmp_path: Path) -> None:
    """The dates decide, not the names: a pass whose name is the smaller is still the newest when
    its date is. Two files of the same date, as a copy of the directory may leave them, leave it to
    the names."""
    directory = tmp_path / "passes"
    directory.mkdir()
    later = directory / "passage-20261216T010101Z.txt"
    earlier = directory / "passage-20261216T020202Z.txt"
    later.write_text("=== 1. date ===\nthe later pass\n")
    earlier.write_text("=== 1. date ===\nthe earlier pass\n")
    os.utime(earlier, (1_700_000_100, 1_700_000_100))
    os.utime(later, (1_700_000_200, 1_700_000_200))
    assert read(str(directory)) == later.read_text()
    os.utime(earlier, (1_700_000_300, 1_700_000_300))
    os.utime(later, (1_700_000_300, 1_700_000_300))
    assert read(str(directory)) == earlier.read_text()


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_the_reader_filters_the_pass(tmp_path: Path) -> None:
    directory = tmp_path / "passes"
    directory.mkdir()
    (directory / "passage-20261216T010101Z.txt").write_text(
        "=== 4. ps -axo pid,ppid,uid,etime,comm ===\n  501     1    0 00:01 /System/WindowServer\n"
        "  502     1  501 00:02 /Applications/Dock\n"
    )
    assert (
        read("--grep", "WindowServer", str(directory))
        == "  501     1    0 00:01 /System/WindowServer\n"
    )
    done = subprocess.run(
        ["/bin/sh", str(READER), "--grep", "KeyNotFound", str(directory)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 1, done
    assert done.stdout == ""


@pytest.mark.skipif(not os.path.exists("/bin/sh"), reason="needs a POSIX sh")
def test_the_reader_says_what_it_cannot_read(tmp_path: Path) -> None:
    def refused(*arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["/bin/sh", str(READER), *arguments], capture_output=True, text=True, check=False
        )

    missing = refused(str(tmp_path / "not-there"))
    assert missing.returncode == 1
    assert "no such directory" in missing.stderr, missing.stderr
    empty = tmp_path / "empty"
    empty.mkdir()
    assert refused(str(empty)).returncode == 1
    assert "no pass" in refused(str(empty)).stderr
    # a command line it does not read: its usage, and the status of a usage error
    unknown = refused("--frobnicate")
    assert unknown.returncode == 2
    assert "unknown option" in unknown.stderr, unknown.stderr
    assert "usage: dtv-probe-read" in unknown.stderr, unknown.stderr
