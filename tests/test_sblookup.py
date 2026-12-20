"""The host test of dtv_sb_lookup_answer(), the block patch 0192 adds to bsd/kern/amfi_static.c.

``bsd/kern/amfi_static.c`` is created by the patches themselves (0029 brings it in as a new
file, and no patch of the series starts from Apple's own text), so the test rebuilds it the
way tests/test_rootless.py rebuilds security/mac_dtv_rootless.c: the part of every patch
that touches it, applied in order to a temporary directory.  The file needs the whole kernel
to compile, so the test cuts the block out of the rebuilt file instead: the text from the
line ``TUNABLE(int, dtv_sb_lookup_enabled, "dtvsblookup", 1);`` to the closing brace of
``dtv_sb_lookup_answer``, unchanged, written next to a stand-in header that declares what the
block needs -- TUNABLE as a plain variable the harness can change, copyin, copyinstr,
copyout, proc_name, pid_t, user_addr_t, and printf as the harness's counting fake.  The
harness tests/sblookup_host.c includes the stand-in header and then the block, fakes the
copies and the process names, and prints one line per check and last ``N checks, F failed``.

``SBLOOKUP_PATCHES`` names other directories of patches, separated by ``os.pathsep``.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "sblookup_host.c"
KERNEL_FILE = "bsd/kern/amfi_static.c"
PATCHES = [
    Path(part)
    for part in os.environ.get("SBLOOKUP_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
BLOCK = "sblookup_block.h"
STANDINS = "dtv_sblookup_standins.h"
TUNABLE_LINE = b'TUNABLE(int, dtv_sb_lookup_enabled, "dtvsblookup", 1);'
FUNCTION = b"dtv_sb_lookup_answer(user_addr_t arg)"

# One header with the declarations the block needs, with the shapes of the Mac's headers;
# the errno values are defined, not included, as in tests/test_rootless.py.  TUNABLE becomes
# a plain variable so the harness can turn the boot argument off, and printf becomes the
# harness's fake, which counts the announcements; the harness #undefs printf after it
# includes the block, so its own lines go to the real printf.
STANDIN_HEADER = r"""/* Stand-ins for the XNU declarations the block of bsd/kern/amfi_static.c
 * uses (patch 0192), for the host test.  Written by tests/test_sblookup.py next to the
 * block cut out of the rebuilt file; -I puts this directory before the system's.
 * SPDX-License-Identifier: MIT */
#ifndef DTV_SBLOOKUP_STANDINS_H
#define DTV_SBLOOKUP_STANDINS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* <sys/errno.h>: the values of the Mac, defined and not included. */
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 63
#endif

/* <sys/types.h> */
typedef int32_t pid_t;
typedef uint64_t user_addr_t;

/* <sys/systm.h> */
int copyin(user_addr_t from, void *to, size_t size);
int copyout(const void *from, user_addr_t to, size_t size);
int copyinstr(user_addr_t from, char *to, size_t size, size_t *done);

/* <sys/proc_internal.h>: proc_name copies the process's name, truncated to the buffer. */
void proc_name(pid_t pid, char *buf, size_t size);

/* <pexpert/pexpert.h>: a tunable is a plain variable here, so the harness can turn it off. */
#define TUNABLE(type, name, bootarg, value) type name = value

/* <sys/systm.h>: the block's printf is the harness's fake, which counts the announcements. */
int dtv_host_printf(const char *fmt, ...);
#define printf dtv_host_printf

#endif /* DTV_SBLOOKUP_STANDINS_H */
"""


def part_of_patch(patch: Path, path: str) -> bytes | None:
    """The part of ``patch`` that touches ``path``, from its line "diff --git" to the next one.

    None when the patch leaves the file alone.
    """
    part: list[bytes] = []
    # The lines are bytes: a patch of the series is not valid UTF-8.
    for line in patch.read_bytes().splitlines(keepends=True):
        if line.startswith(b"diff --git "):
            if part:
                break
            if line.rstrip(b"\r\n").endswith(f" b/{path}".encode()):
                part.append(line)
        elif part:
            part.append(line)
    return b"".join(part) if part else None


def file_of_patches(directory: Path, path: str) -> bytes | None:
    """The content of ``path`` as the patches leave it: None when none touches it."""
    # One series across the directories, in the order of the numbers of the patches (their
    # names): a directory of work in progress may sort before patches/ by its path.
    patches = sorted(
        (patch for patches in PATCHES for patch in patches.glob("*.patch")),
        key=lambda patch: (patch.name, str(patch)),
    )
    if not patches:
        return None
    if not shutil.which("git"):
        pytest.skip("no git: the parts of the patches are applied with git apply")
    touched = False
    for patch in patches:
        part = part_of_patch(patch, path)
        if part is None:
            continue
        # Outside a repository, git apply changes the files of the directory, as patch does.
        (directory / "part.patch").write_bytes(part)
        applied = subprocess.run(
            ["git", "apply", "--whitespace=nowarn", "part.patch"],
            cwd=directory,
            capture_output=True,
            check=False,
        )
        assert applied.returncode == 0, f"{patch.name}: {applied.stderr.decode(errors='replace')}"
        touched = True
    return (directory / path).read_bytes() if touched else None


def block_of(text: bytes) -> bytes | None:
    """The block of patch 0192 inside the rebuilt file: the lines from the TUNABLE line to
    the closing brace of dtv_sb_lookup_answer, unchanged.  None when the file has no block.

    The function's name is on its own line and its opening brace on the next (XNU style);
    counting braces from the opening one finds the function's closing brace.  The block's
    text has no brace in a string or a comment, so counting the characters is enough.
    """
    lines = text.splitlines()
    if TUNABLE_LINE not in lines:
        return None
    start = lines.index(TUNABLE_LINE)
    try:
        name = next(i for i in range(start, len(lines)) if FUNCTION in lines[i])
    except StopIteration:
        return None
    opening = name
    while opening < len(lines) and b"{" not in lines[opening]:
        opening += 1
    if opening == len(lines):
        return None
    depth = 0
    for end in range(opening, len(lines)):
        depth += lines[end].count(b"{") - lines[end].count(b"}")
        if depth == 0:
            return b"\n".join(lines[start : end + 1]) + b"\n"
    return None


def write_inputs(tmp_path: Path) -> None:
    """Rebuild the kernel file, cut the block out, and write it and the stand-ins beside it."""
    if file_of_patches(tmp_path, KERNEL_FILE) is None:
        pytest.skip(f"no patch of {[str(d) for d in PATCHES]} touches {KERNEL_FILE}")
    block = block_of((tmp_path / KERNEL_FILE).read_bytes())
    if block is None:
        pytest.skip(f"{KERNEL_FILE} as the patches leave it has no dtv_sb_lookup_answer block")
    (tmp_path / BLOCK).write_bytes(block)
    (tmp_path / STANDINS).write_text(STANDIN_HEADER)


def compiler() -> str:
    cc = shutil.which("clang")
    if cc is None:
        pytest.skip("clang is absent: the host test builds the block with clang")
    return cc


def run_checks(tmp_path: Path) -> int:
    """Build the harness with the block under the sanitizers and run it; the last line must
    be "N checks, 0 failed" and the exit status 0.  Returns N."""
    binary = tmp_path / "sblookup_host"
    built = subprocess.run(
        [
            compiler(),
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{tmp_path}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=120)
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    lines = out.strip().splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1]) if lines else None
    assert match is not None, out
    return int(match.group(1))


def test_sblookup_host_checks(tmp_path: Path) -> None:
    """The harness passes: every check of the answer, under the address and undefined
    sanitizers."""
    write_inputs(tmp_path)
    checks = run_checks(tmp_path)
    assert checks >= 26, checks
