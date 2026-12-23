"""Host tests for the sleeps of the xHCI core's waits, iokit/Kernel/arm/dtv_xhci.c.

``tests/xhci_sleep_host.c`` includes the core and calls wait_flag() on a struct dtv_xhci set up
by hand: an event ring in memory, a register file in an array, a command or a bulk transfer
pending, over a fake controller on a simulated clock.  A script says when the wait's event
lands on the ring, when an interrupt is taken, when another event lands (a port change, a HID
report, a completion that is not the wait's), when the port an attach call works on loses its
device, and whether interrupts storm with nothing on the ring; delay_us moves the clock by its
argument and irq_wait to the next interrupt or to the end of a nap of 2,000 us, both applying
the script on the way.  The cases: ops without irq_count and irq_wait poll as before the sleeps
(20 delays of 10 us, then 100 us each); an event and its interrupt at 500 us end the wait in
one nap; an event landing between the look at the ring and the sleep wakes it at once, irq_wait
being given the count read before the look; an event without its interrupt costs one nap and is
counted late, and three in a row turn the later waits to polling; interrupts for other events
are counted and do not end the wait; no event ends in ETIMEDOUT no sooner than the timeout and
no later than a nap more, with irq_wait asleep or always answering POLL; a storm of interrupts
with nothing on the ring ends by the clock and not before; a clock that stands still ends the
wait by the count of its turns; the busy flag is taken down before a sleep, or the wait's own
interrupt would be held back; the attach port losing its device ends the wait at once; and
5,000 random scripts from fixed seeds never give a success without the event, never later than
the event, a nap and a poll, and always give irq_wait the count read before the last look.

The same harness is also built against copies of the core with one line broken (the count read
after the last look at the ring; the busy flag left up; the turns counted whatever the clock; a
late counter never raised; the nap's answer ignored) and must fail
in the case that line serves: that is the proof the tests bite.

The tests skip when ``third_party/xnu/iokit/Kernel/arm/dtv_xhci.c`` is absent or has no
``irq_wait``: the checkout may be without the dtv patches, or before the sleeps.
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
CORE_C = XNU_ARM / "dtv_xhci.c"
CORE_H = XNU_ARM / "dtv_xhci.h"
HOST_SOURCE = ROOT / "tests" / "xhci_sleep_host.c"
CORE_FILES = ("dtv_xhci.c", "dtv_xhci.h")

# The flags the brief gives the host build, plus debug info and no sanitize recovery.
BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-DDARWIN_TV_KEXT_ABI_MACOSX=1",
]

EXPECTED_CASES = [
    "== sleep: ops without irq_count and irq_wait poll as before",
    "== sleep: the event and its interrupt at 500 us end the wait in one nap",
    "== sleep: an event between the look at the ring and the sleep wakes it at once",
    "== sleep: the busy flag is taken down before a sleep",
    "== sleep: a clock that stands still ends the wait by the count of its turns",
    "== sleep: an event without its interrupt costs one nap",
    "== sleep: three interrupts missing in a row turn the later waits to polling",
    "== sleep: interrupts for other events do not end the wait",
    "== sleep: no event ever: ETIMEDOUT no sooner than the timeout, no later than a nap more",
    "== sleep: a storm of interrupts with nothing on the ring still ends",
    "== sleep: the attach port losing its device ends the wait at once",
    "== sleep: 5,000 random scripts from fixed seeds",
]

# One line of the core, broken: what it is, the line as it stands, what replaces it, and the
# case that must fail.
MUTATIONS = {
    "count-after-look": (
        "the count read after the last look at the ring",
        "\t\t\tnap = x->ops->irq_wait(x->ctx, x->irq_seen);\n",
        "\t\t\tx->irq_seen = x->ops->irq_count(x->ctx);\n"
        "\t\t\tnap = x->ops->irq_wait(x->ctx, x->irq_seen);\n",
        "an event between the look at the ring and the sleep wakes it at once",
    ),
    "flag-left-up": (
        "the busy flag left up before a sleep",
        "\t\t\tif (rearm(x)) {\n\t\t\t\tcontinue;\n\t\t\t}\n",
        "\t\t\t(void)&rearm;\n",
        "the busy flag is taken down before a sleep",
    ),
    "turns-counted": (
        "the wait bounded by its turns, however much time went by",
        "\t\tstill = now == last ? still + 1u : 0u;\n",
        "\t\tstill += now >= last ? 1u : 0u;\n",
        "a storm of interrupts with nothing on the ring still ends",
    ),
    "late-counter": (
        "the late counter never raised",
        "\tx->irq_late++;\n",
        "",
        "an event without its interrupt costs one nap",
    ),
    "late-run-counter": (
        "the run of late interrupts never raised",
        "\tx->irq_late_run++;\n",
        "",
        "three interrupts missing in a row turn the later waits to polling",
    ),
    "nap-ignored": (
        "the nap's answer ignored",
        "\t\t\tnap = x->ops->irq_wait(x->ctx, x->irq_seen);\n",
        "\t\t\t(void)x->ops->irq_wait(x->ctx, x->irq_seen);\n",
        "the event and its interrupt at 500 us end the wait in one nap",
    ),
}

SUMMARY = re.compile(r"(\d+) checks, (\d+) failed")
RANDOM = re.compile(
    r"^   5000 scripts: (\d+) successes \((\d+) after a nap that ran out\), "
    r"(\d+) timeouts, (\d+) devices lost$",
    re.M,
)


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def core_skip_reason() -> str | None:
    """None when the core is there with its sleeps, else the reason."""
    for path in (CORE_C, CORE_H):
        if not path.is_file():
            return f"{path.relative_to(ROOT)} is absent: third_party/xnu is not fetched"
    if "irq_wait" not in CORE_C.read_text(errors="replace"):
        return f"{CORE_C.relative_to(ROOT)} has no irq_wait: the core is before the sleeps"
    return None


_SKIP = core_skip_reason()
pytestmark = pytest.mark.skipif(_SKIP is not None, reason=_SKIP or "")


def build_host(tmp_path: Path, name: str, include: Path) -> Path:
    """Build the host harness with the core included from ``include``."""
    binary = tmp_path / name
    built = subprocess.run(
        [
            compiler(),
            *BUILD_FLAGS,
            f"-I{include}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    return binary


def run_host(binary: Path) -> subprocess.CompletedProcess:
    return subprocess.run([str(binary), "all"], capture_output=True, check=False)


def ran_to_the_end(stdout: str) -> tuple[int, int]:
    """The counts of the summary line: the harness ran every case."""
    found = SUMMARY.findall(stdout)
    assert len(found) == 1, stdout[-2000:]
    return int(found[0][0]), int(found[0][1])


def test_xhci_sleep_host(tmp_path: Path) -> None:
    """The whole suite over the fake controller and its clock, under ASan and UBSan."""
    binary = build_host(tmp_path, "xhci_sleep_host", XNU_ARM)
    ran = run_host(binary)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    checks, failed = ran_to_the_end(stdout)
    assert failed == 0 and checks >= 50_000, (checks, failed)
    lines = stdout.splitlines()
    for case in EXPECTED_CASES:
        assert case in lines, case
    scripts = RANDOM.search(stdout)
    assert scripts is not None, stdout
    successes, late_ok, timeouts, gone = map(int, scripts.groups())
    assert successes + timeouts + gone == 5000
    assert late_ok > 0  # naps ran out before the event was found: lost interrupts exercised


def broken_core(tmp_path: Path, name: str, old: str, new: str) -> Path:
    """The core files in their own directory, one line of dtv_xhci.c replaced."""
    out = tmp_path / name
    out.mkdir()
    for file in CORE_FILES:
        shutil.copy(XNU_ARM / file, out / file)
    text = (out / "dtv_xhci.c").read_text()
    assert text.count(old) == 1, f"the line to break is not there, once:\n{old}"
    (out / "dtv_xhci.c").write_text(text.replace(old, new))
    return out


@pytest.mark.parametrize("mutation", MUTATIONS)
def test_xhci_sleep_bites(tmp_path: Path, mutation: str) -> None:
    """Built against a copy of the core with one line broken, the suite must fail in its case.

    Each copy differs from the core by one line; everything else is identical to the build
    that passes, so the failures are the tests doing their work.
    """
    _, old, new, case = MUTATIONS[mutation]
    broken = broken_core(tmp_path, mutation, old, new)
    binary = build_host(tmp_path, f"xhci_sleep_{mutation}", broken)
    ran = run_host(binary)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    checks, _ = ran_to_the_end(stdout)  # it ran to the end: nothing crashed
    assert checks >= 50_000, checks
    assert ran.returncode != 0 and "FAIL" in stdout, (
        "the broken core passed the tests: they prove nothing\n" + stdout[-2000:] + stderr
    )
    assert f"FAIL {case} " in stdout, stdout
