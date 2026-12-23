"""Host tests for ``kexts/DtvGraphics/dtv_fbdamage.h`` (``dtvfbdamage``).

Checks that the header compiles standalone as strict C11 and C++17, and runs
``tests/dtv_fbdamage_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer: the rules one
by one, then a model of the compositor, the GPU's driver, the frames on their way and the three
buffers, where every copy has to leave the buffer equal to the frame.

The model is only worth what it finds: the same program must fail with each of the mistakes
listed in ``MUTANTS``, and when the damage is asked for late.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest
from test_dtv_fbring import KEXT, ROOT, compiler, cxx_compiler

HEADER = KEXT / "dtv_fbdamage.h"
HOST_SOURCE = ROOT / "tests" / "dtv_fbdamage_host.c"

MUTANTS = {
    "without the damage of the frame held": ("for (k = held;", "for (k = held + 1u;"),
    "the cursor forgotten": ("rect[1] = d->buffer[buffer].cursor;", "rect[1] = nothing;"),
    "a frame given twice forgets the first": (
        "dtv_fbdamage_add(&d->frame[slot].drawn, &d->frame[before].drawn);",
        "",
    ),
    "the damage of the frame alone": ("for (k = held;", "for (k = number;"),
    "frames too old counted": ("].number != k)", "].number == 0u)"),
    "the processor's writes unseen": (
        "!dtv_fbdamage_seeds_own(d->surface[place].seed, lock, w)",
        "false",
    ),
    "a lock still held unseen": (
        "d->surface[place].quiet = lock == unlock;",
        "d->surface[place].quiet = true;",
    ),
    "a copy that failed counted": ("d->buffer[buffer].held = 0u;\n\trect[0]", "rect[0]"),
    "buffers trusted after a break": ("held < d->floor", "held == 0u"),
    "columns not rounded": ("r->x1 = (r->x1 + less) & ~less;", ""),
}


def test_header_compiles_standalone(tmp_path: Path) -> None:
    """Strict C11 and C++17 syntax checks on the header alone."""
    tu = tmp_path / "alone.c"
    tu.write_text(f'#include "{HEADER.name}"\n')
    flags = ["-fsyntax-only", "-Wall", "-Wextra", "-Werror", "-pedantic", f"-I{KEXT}", str(tu)]
    for command in (
        [compiler(), "-x", "c", "-std=c11", *flags],
        [cxx_compiler(), "-x", "c++", "-std=c++17", *flags],
    ):
        built = subprocess.run(command, capture_output=True, check=False, text=True)
        assert built.returncode == 0, built.stderr


def build(tmp_path: Path, include: Path, *extra: str) -> Path:
    """The host program over the header found in ``include``."""
    binary = tmp_path / "dtv_fbdamage_host"
    flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O2", *extra]
    built = subprocess.run(
        [compiler(), *flags, f"-I{include}", f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
        text=True,
    )
    assert built.returncode == 0, built.stderr
    return binary


def test_host(tmp_path: Path) -> None:
    """The rules, and the model over 280,000 steps."""
    sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    binary = build(tmp_path, KEXT, *sanitize)
    ran = subprocess.run([str(binary)], capture_output=True, check=False, text=True)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    match = re.search(r"(\d+) checks, 0 failed", ran.stdout)
    assert match is not None and int(match.group(1)) >= 50000, ran.stdout


@pytest.mark.parametrize("how", ["late", "hasty"])
def test_mistakes_of_the_caller_are_seen(tmp_path: Path, how: str) -> None:
    """Asked for when the copy begins ("late"), the damage holds what the next frame's jobs write;
    a frame copied before its jobs ended is not what the buffer holds ("hasty")."""
    ran = subprocess.run(
        [str(build(tmp_path, KEXT)), how], capture_output=True, check=False, text=True
    )
    assert ran.returncode == 1, ran.stdout
    assert "FAIL copy_ends" in ran.stdout


@pytest.mark.parametrize("mistake", MUTANTS)
def test_mistakes_are_seen(tmp_path: Path, mistake: str) -> None:
    """The host program fails with each mistake."""
    right, wrong = MUTANTS[mistake]
    source = HEADER.read_text()
    assert source.count(right) == 1, right
    (tmp_path / HEADER.name).write_text(source.replace(right, wrong))
    ran = subprocess.run(
        [str(build(tmp_path, tmp_path))], capture_output=True, check=False, text=True
    )
    assert ran.returncode == 1, ran.stdout + ran.stderr


def test_the_count_is_broken_wherever_frames_are_forgotten() -> None:
    """The framebuffer's own rule, which no host program runs: what the buffers hold is not known
    any more wherever a frame on its way to them is forgotten."""
    source = (KEXT / "DtvMobileFramebuffer.cpp").read_text()
    forgets = re.findall(r"^\t+dtv_fbring_forget\(&gRing\);.*\n\t+(.*)$", source, re.MULTILINE)
    assert len(forgets) == source.count("dtv_fbring_forget(") == 4
    assert set(forgets) == {"dtv_fbdamage_break(&gDamage);"}
