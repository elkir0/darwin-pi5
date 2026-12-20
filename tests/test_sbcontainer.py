"""The host test of dtv_sb_container_set() / dtv_sb_container_get(), the block that
remembers the container path a process gives for itself with its profile and answers the
get of a container path in ``bsd/kern/amfi_static.c`` (the Sandbox stand-in, calls 0 and 4
of __mac_syscall: 0 is SYSCALL_SET_USERLAND_PROFILE, whose argument is the profile, its
length, the container's path and the path's length; 4 is sandbox_container_path_for_pid()).

The block is uncommitted work in the clone of XNU, so the test takes it from the working
tree's ``third_party/xnu/bsd/kern/amfi_static.c`` when the clone is there, and otherwise
rebuilds the file from the patches the way tests/test_sblookup.py does (the part of every
patch that touches it, applied in order to a temporary directory); ``SBCONTAINER_PATCHES``
names other directories of patches, separated by ``os.pathsep``; ``SBCONTAINER_XNU`` points
at another clone of XNU (a broken copy, to show the test fails on it).  When a source exists
but has no block, the test fails: the fix is missing.  It skips only when there is no source
at all.

The file needs the whole kernel to compile, so the test cuts the block out of it instead:
the text from the line ``TUNABLE(int, dtv_sb_container_enabled, "dtvsbcontainer", 1);`` to
the closing brace of ``dtv_sb_container_get``, unchanged, written next to a stand-in header
that declares what the block needs -- TUNABLE as a plain variable the harness can change,
copyin, copyinstr, copyout, the process and cred accessors, the statically declared mutex,
dtv_permissive_on, pid_t, user_addr_t, and printf as the harness's counting fake.  The
harness tests/sbcontainer_host.c includes the stand-in header and then the block, fakes the
copies, the processes and their creds and the mutex, and prints one line per check and last
``N checks, F failed``; its fakes assert the lock's discipline (no copy of the user's memory
under the mutex, every question about a process inside it, but the set's reading of its own
caller's pid and version).  The set is void and records for the caller itself, so the
harness judges it by the table.  The test also checks the switch of
``amfi_static_sandbox_syscall``: its ``case 0:`` must call the set and answer 0, the get must
be wired to ``case 4:``, and no ``0x42`` may remain, so a block that is not wired in fails
too.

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
HOST_SOURCE = ROOT / "tests" / "sbcontainer_host.c"
KERNEL_FILE = "bsd/kern/amfi_static.c"
# The clone of XNU to read; SBCONTAINER_XNU points at another tree (a broken copy, for
# showing that the test fails on it).
XNU = Path(os.environ.get("SBCONTAINER_XNU", ROOT / "third_party" / "xnu"))
PATCHES = [
    Path(part)
    for part in os.environ.get("SBCONTAINER_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
BLOCK = "sbcontainer_block.h"
STANDINS = "dtv_sbcontainer_standins.h"
TUNABLE_LINE = b'TUNABLE(int, dtv_sb_container_enabled, "dtvsbcontainer", 1);'
SET_FUNCTION = b"dtv_sb_container_set(struct proc *p, user_addr_t arg)"
GET_FUNCTION = b"dtv_sb_container_get(struct proc *p, user_addr_t arg)"
# The switch of amfi_static_sandbox_syscall must call both functions, from case 0 and
# case 4, and no 0x42 may remain: the board traced that call 0x42 is never made.
WIRING = (b"if (dtv_sb_container_get(p, arg))", b"dtv_sb_container_set(p, arg);", b"case 0:")
FORBIDDEN = (b"0x42",)

# One header with the declarations the block needs, with the shapes of the Mac's headers;
# the errno values are defined, not included, as in tests/test_sblookup.py.  TUNABLE becomes
# a plain variable so the harness can turn the boot argument off, and printf becomes the
# harness's fake, which counts the announcements; the harness #undefs printf after it
# includes the block, so its own lines go to the real printf.
STANDIN_HEADER = r"""/* Stand-ins for the XNU declarations the block of bsd/kern/amfi_static.c
 * uses (the container mapping the userland sets, remembered and answered), for the host
 * test.  Written by tests/test_sbcontainer.py next to the block cut out of the file;
 * -I puts this directory before the system's.
 * SPDX-License-Identifier: MIT */
#ifndef DTV_SBCONTAINER_STANDINS_H
#define DTV_SBCONTAINER_STANDINS_H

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
typedef uint32_t uid_t;
typedef uint64_t user_addr_t;

/* <mach/boolean.h> */
typedef int boolean_t;
#define TRUE 1
#define FALSE 0

/* <sys/systm.h> */
int copyin(user_addr_t from, void *to, size_t size);
int copyout(const void *from, user_addr_t to, size_t size);
int copyinstr(user_addr_t from, char *to, size_t size, size_t *done);

/* <sys/proc.h>, <sys/proc_internal.h>: the process the block asks about. */
struct proc;
typedef struct proc *proc_t;
#define PROC_NULL ((proc_t)0)
pid_t proc_pid(proc_t p);
proc_t proc_find(pid_t pid);
void proc_rele(proc_t p);
int proc_pidversion(proc_t p);

/* <sys/kauth.h>: the credentials of a process, retained and dropped. */
typedef struct dtv_host_cred *kauth_cred_t;
kauth_cred_t kauth_cred_proc_ref(proc_t p);
uid_t kauth_cred_getuid(kauth_cred_t cred);
void kauth_cred_unref(kauth_cred_t *credp);

/* <kern/locks.h>: a mutex declared statically, auto-initialized on the Mac.  The stand-in's
 * LCK_MTX_DECLARE does not reference the group, hence the unused attribute on it. */
typedef struct {
	int dummy;
} lck_grp_t;
typedef struct {
	int dummy;
} lck_mtx_t;
#define LCK_GRP_DECLARE(var, name) lck_grp_t var __attribute__((unused))
#define LCK_MTX_DECLARE(var, grp) lck_mtx_t var
void lck_mtx_lock(lck_mtx_t *lck);
void lck_mtx_unlock(lck_mtx_t *lck);

/* osfmk/kern/dtv_permissive.c: the permissive development profile of ADR 0019. */
int dtv_permissive_on(void);

/* <pexpert/pexpert.h>: a tunable is a plain variable here, so the harness can turn it off. */
#define TUNABLE(type, name, bootarg, value) type name = value

/* <sys/systm.h>: the block's printf is the harness's fake, which counts the announcements. */
int dtv_host_printf(const char *fmt, ...);
#define printf dtv_host_printf

#endif /* DTV_SBCONTAINER_STANDINS_H */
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


def kernel_text(tmp_path: Path) -> tuple[bytes, str] | None:
    """The kernel file and where it came from: the working tree's clone first, the patches
    otherwise.  None when there is no source at all."""
    working = XNU / KERNEL_FILE
    if working.exists():
        return working.read_bytes(), f"the working tree's {working}"
    rebuilt = file_of_patches(tmp_path, KERNEL_FILE)
    if rebuilt is not None:
        return rebuilt, f"the patches of {[str(d) for d in PATCHES]}"
    return None


def block_of(text: bytes) -> bytes | None:
    """The block inside the kernel file: the lines from the TUNABLE line to the closing
    brace of dtv_sb_container_get, unchanged.  None when the file has no block.

    The function's name is on its own line and its opening brace on the next (XNU style);
    counting braces from the opening one finds the function's closing brace.  The block's
    text has no brace in a string or a comment, so counting the characters is enough.
    """
    lines = text.splitlines()
    if TUNABLE_LINE not in lines:
        return None
    start = lines.index(TUNABLE_LINE)
    try:
        name = next(i for i in range(start, len(lines)) if GET_FUNCTION in lines[i])
    except StopIteration:
        return None
    if not any(SET_FUNCTION in line for line in lines[start:name]):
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


def case_zero_body(text: bytes) -> bytes | None:
    """The body of the switch's ``case 0:``, from its label to the next label: None when the
    file has no such case."""
    lines = text.splitlines()
    start = next((i for i, line in enumerate(lines) if line.lstrip().startswith(b"case 0:")), None)
    if start is None:
        return None
    end = next(
        (
            i
            for i in range(start + 1, len(lines))
            if lines[i].lstrip().startswith((b"case ", b"default:"))
        ),
        len(lines),
    )
    return b"\n".join(lines[start:end])


def compiler() -> str:
    cc = shutil.which("clang")
    if cc is None:
        pytest.skip("clang is absent: the host test builds the block with clang")
    return cc


def run_checks(tmp_path: Path) -> int:
    """Build the harness with the block under the sanitizers and run it; the last line must
    be "N checks, 0 failed" and the exit status 0.  Returns N."""
    binary = tmp_path / "sbcontainer_host"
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


def test_sbcontainer_host_checks(tmp_path: Path) -> None:
    """The harness passes: every check of the remembered mapping and its answer, under the
    address and undefined sanitizers."""
    sourced = kernel_text(tmp_path)
    if sourced is None:
        pytest.skip(
            f"no clone at {XNU} and no patch of {[str(d) for d in PATCHES]} builds {KERNEL_FILE}"
        )
    text, origin = sourced
    block = block_of(text)
    assert block is not None, f"{KERNEL_FILE} from {origin} has no dtv_sb_container block"
    for needle in WIRING:
        assert needle in text, f"amfi_static_sandbox_syscall does not call {needle.decode()}"
    for needle in FORBIDDEN:
        assert needle not in text, f"{KERNEL_FILE} still mentions {needle.decode()}"
    # The switch's case 0 must give the profile to the set and answer 0, and nothing else.
    body = case_zero_body(text)
    assert body is not None, "amfi_static_sandbox_syscall has no case 0"
    assert b"dtv_sb_container_set(p, arg);" in body, "case 0 does not call the set"
    returns = [line.strip() for line in body.splitlines() if line.strip().startswith(b"return")]
    assert returns == [b"return 0;"], f"case 0 answers {returns}, not 0"
    (tmp_path / BLOCK).write_bytes(block)
    (tmp_path / STANDINS).write_text(STANDIN_HEADER)
    checks = run_checks(tmp_path)
    assert checks >= 51, checks
