"""Host tests of what becomes of a kext's USB disk when it is unplugged: the kernel's
``iokit/Kernel/arm/dtv_usb_disk_use.h`` and the functions of ``DtvXHCI.cpp`` that use it.

On 2026-12-27 the USB disk with the root was unplugged for four seconds during a shutdown.  The
same driver went on writing once it was back, and APFS wrote a checkpoint that names blocks whose
writes were lost.  Since then a disk whose geometry a kext was given, and that left its port, is
refused until the next start, whatever is plugged later.

``DtvXHCI.cpp`` needs the kernel, but these functions need little of it.  They are cut out of the
file unchanged, with the lines of the driver's loop that look after the disk, and built with
``tests/usb_disk_use_host.cpp``, which fakes the ports, the core and the mutex, under ASan and
UBSan.  The mutex runs a script while its caller waits: that is how a disk leaves and comes back
under a request that waits, or under two of them.

The proof that the tests bite: the same harness is built with the driver as it was before (it must
fail in the case of the incident), and with one line of the new one broken.

The tests skip when ``third_party/xnu`` is absent or before ``dtv_usb_disk_use.h``.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "third_party" / "xnu"
XNU_ARM = XNU / "iokit" / "Kernel" / "arm"
DRIVER = "DtvXHCI.cpp"
USE = "dtv_usb_disk_use.h"
HEADERS = (USE, "dtv_usb_msd.h", "dtv_xhci.h")
HOST_SOURCE = ROOT / "tests" / "usb_disk_use_host.cpp"

# In the order of the file.  The driver from before has not those of NEW_FUNCTIONS.
FUNCTIONS = (
    "dtv_xhci_lock_for",
    "dtv_xhci_try_init_msd_locked",
    "dtv_msd_lock_for_kext",
    "dtv_msd_errno",
    "dtv_usb_disk_count",
    "dtv_usb_disk_geometry",
    "dtv_usb_disk_rw",
    "dtv_usb_disk_flush",
)
NEW_FUNCTIONS = ("dtv_msd_lock_for_kext", "dtv_msd_errno")
TURN_FIRST = "\t\t\tif (!dtv_msd_ready && now >= next_msd_retry_us[i]) {\n"
TURN_LAST = "\t\t\t\tdtv_msd_failed &= (uint8_t)~(1u << i);\n\t\t\t}\n"
BARRIER = re.compile(r'__asm__ volatile\("dmb ish(?:st|ld)" ::: "memory"\)')

BUILD_FLAGS = [
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-DDARWIN_TV_KEXT_ABI_MACOSX=1",
]

INCIDENT = "taken, gone, back: refused until the next start"
WAITERS = "two requests wait while the disk leaves and comes back"
WAITER_BEFORE = "a request that waits is for the disk of when it came"
NOT_TAKEN = "gone before it was taken: the next one is brought up"
JUST_LEFT = "the geometry of a disk that has just left is not given"
IN_A_REQUEST = "the departure is first seen by a request"
LEFT_ALONE = "a refused disk is left alone, and the loop goes on"
CASES = (
    INCIDENT,
    IN_A_REQUEST,
    NOT_TAKEN,
    JUST_LEFT,
    WAITERS,
    WAITER_BEFORE,
    "a sleep is no departure",
    LEFT_ALONE,
    "a disk whose SCSI init fails, as before",
    "arguments, as before",
    "random lives",
)

# The file, the lines as they stand, what replaces them, and the case that must fail.
MUTATIONS = {
    "never-refused": (USE, "\t\tu->refused = true;\n", "\t\tu->refused = false;\n", INCIDENT),
    "departure-not-told": (
        DRIVER,
        "\t\t\t\tdtv_usb_disk_use_left(&dtv_msd_use);\n#endif\n\t\t\t\tIOLog(",
        "#endif\n\t\t\t\tIOLog(",
        INCIDENT,
    ),
    "geometry-takes-nothing": (
        DRIVER,
        "\tdtv_usb_disk_use_take(&dtv_msd_use);\n",
        "",
        INCIDENT,
    ),
    "said-at-each-plug": (USE, "\tu->said = true;\n", "", INCIDENT),
    "refused-before-taken": (USE, "\tif (u->taken) {\n", "\tif (true) {\n", NOT_TAKEN),
    "the-port-alone": (
        USE,
        "return ticket != 0u && u->up == ticket && present;",
        "return ticket != 0u && u->count != 0u && present;",
        WAITERS,
    ),
    "any-disk-that-is-up": (USE, "u->up == ticket", "u->up != 0u", WAITER_BEFORE),
    "port-not-looked-at": (
        USE,
        "u->up == ticket && present;",
        "u->up == ticket && (present || true);",
        JUST_LEFT,
    ),
    "not-looked-at-again": (
        DRIVER,
        "\tif (!dtv_usb_disk_use_ok(&dtv_msd_use, ticket, dtv_xhci_states[idx].msd_present)) {\n",
        "\tif (idx >= DTV_XHCI_MAX_HC) {\n",
        WAITERS,
    ),
    "tried-at-every-turn": (
        DRIVER,
        "\t\tdtv_msd_failed |= (uint8_t)(1u << idx);\n\t\tif (dtv_usb_disk_use_say(",
        "\t\tif (dtv_usb_disk_use_say(",
        LEFT_ALONE,
    ),
}


def skip_reason() -> str | None:
    if not (XNU_ARM / DRIVER).is_file():
        return f"{DRIVER} is absent: third_party/xnu is not fetched, or without the dtv patches"
    if not (XNU_ARM / USE).is_file():
        return f"{USE} is absent: the kernel is before the refusal of a disk that went away"
    return None


_SKIP = skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def cxx_compiler() -> str:
    for name in (os.environ.get("CXX"), "clang++", "c++"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C++ compiler: install clang")


def cut_function(source: str, name: str) -> str:
    """The one definition of ``name``: its first line has the type, its last one is a brace."""
    found = list(re.finditer(rf"^[a-z][^\n;]*\b{name}\([^;{{]*\)\n\{{$", source, re.MULTILINE))
    assert len(found) == 1, f"{len(found)} definitions of {name}"
    return source[found[0].start() : source.index("\n}\n", found[0].start()) + 3]


def cut_the_driver(directory: Path) -> None:
    """What the harness includes, out of the DtvXHCI.cpp of ``directory``."""
    source = BARRIER.sub("__sync_synchronize()", (directory / DRIVER).read_text())
    new = "dtv_msd_use" in source
    names = [name for name in FUNCTIONS if new or name not in NEW_FUNCTIONS]
    parts = [cut_function(source, name) for name in names]
    (directory / "disk_parts.inc").write_text("\n".join(parts))
    assert source.count(TURN_FIRST) == 1 and source.count(TURN_LAST) == 1
    first, last = source.index(TURN_FIRST), source.index(TURN_LAST) + len(TURN_LAST)
    assert first < last
    (directory / "disk_turn.inc").write_text(source[first:last])


def copy_of_the_driver(directory: Path) -> Path:
    directory.mkdir()
    for name in (DRIVER, *HEADERS):
        shutil.copy(XNU_ARM / name, directory / name)
    return directory


def build_and_run(directory: Path) -> tuple[subprocess.CompletedProcess[str], int]:
    """The harness over the driver of ``directory``: its run, to the end, and its failed checks."""
    cut_the_driver(directory)
    binary = directory / "usb_disk_use_host"
    command = [cxx_compiler(), "-std=c++17", *BUILD_FLAGS, f"-I{directory}", str(HOST_SOURCE)]
    built = subprocess.run(
        [*command, "-o", str(binary)], capture_output=True, text=True, check=False
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, check=False)
    summary = re.search(r"^(\d+) checks, (\d+) failed$", ran.stdout, re.MULTILINE)
    assert summary is not None, ran.stdout[-2000:] + ran.stderr[-2000:]
    assert int(summary[1]) > 100_000, summary[0]
    return ran, int(summary[2])


def test_the_disk_of_a_kext(tmp_path: Path) -> None:
    ran, failed = build_and_run(copy_of_the_driver(tmp_path / "arm"))
    assert ran.returncode == 0 and failed == 0, ran.stdout[-4000:] + ran.stderr
    lines = ran.stdout.splitlines()
    for case in CASES:
        assert f"== {case}" in lines, case


def test_the_driver_of_before_fails(tmp_path: Path) -> None:
    """With the driver the incident happened with, the case of the incident must fail."""
    if not shutil.which("git"):
        pytest.skip("no git: cannot read the driver of before")
    git = ["git", "-C", str(XNU)]
    path = f"iokit/Kernel/arm/{DRIVER}"
    added = subprocess.run(
        [*git, "log", "--format=%H", "-S", USE, "HEAD", "--", path],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.split()
    base = f"{added[-1]}^" if added else "HEAD"
    shown = subprocess.run([*git, "show", f"{base}:{path}"], capture_output=True, check=False)
    if shown.returncode != 0 or b"dtv_usb_disk_rw" not in shown.stdout:
        pytest.skip("the driver of before is not in the history of third_party/xnu")
    directory = copy_of_the_driver(tmp_path / "before")
    (directory / DRIVER).write_bytes(shown.stdout)
    (directory / USE).unlink()
    ran, failed = build_and_run(directory)
    assert ran.returncode != 0 and failed > 0
    for case in (INCIDENT, WAITERS, WAITER_BEFORE):
        assert f"FAIL {case}: " in ran.stdout, ran.stdout[-4000:]


@pytest.mark.parametrize("name", MUTATIONS)
def test_a_broken_line_is_seen(tmp_path: Path, name: str) -> None:
    file, right, wrong, case = MUTATIONS[name]
    directory = copy_of_the_driver(tmp_path / "arm")
    source = (directory / file).read_text()
    assert source.count(right) == 1, f"{file} no longer holds the line this breaks"
    (directory / file).write_text(source.replace(right, wrong))
    ran, failed = build_and_run(directory)
    assert ran.returncode != 0 and failed > 0, ran.stdout[-2000:]
    assert f"FAIL {case}: " in ran.stdout, ran.stdout[-4000:]


def test_the_driver_joins_no_power_plane() -> None:
    """The machine never suspends: DtvXHCI has no code for it, so no resume enumerates the disk
    again, and a sleep cannot be taken for a departure.  Whoever adds one has to say, in
    dtv_usb_disk_use.h, that the same disk after a resume goes on: this test is the reminder."""
    source = (XNU_ARM / DRIVER).read_text()
    for name in ("PMinit", "joinPMtree", "registerPowerDriver", "setPowerState"):
        assert name not in source, name


@pytest.mark.parametrize("language", [("c", "-std=c11"), ("c++", "-std=c++17")])
def test_the_header_builds_alone(tmp_path: Path, language: tuple[str, str]) -> None:
    kind, standard = language
    unit = tmp_path / "alone.inc"
    unit.write_text(f'#include "{USE}"\n')
    built = subprocess.run(
        [cxx_compiler(), "-x", kind, standard, "-Wall", "-Wextra", "-Werror"]
        + ["-fsyntax-only", f"-I{XNU_ARM}", str(unit)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
