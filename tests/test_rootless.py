"""The rootless check of the macOS route, security/mac_dtv_rootless.c, against fakes on the host.

``security/mac_dtv_rootless.c`` is added to XNU by the repository's patches (0101, 0151, 0191).
In the kernel built for macOS's userland it answers ``__mac_syscall("Sandbox", 2, arg)``, the
call libsystem_sandbox's rootless_check_trusted*() end in: the 64-bit result is 1 for trusted, 0
for not, and the errno of the lookup for a path that names nothing (never 1: EPERM has the value
1).  The clone of XNU is not in the repository (``scripts/fetch-xnu.sh``), so the test takes the
file out of the patches, as the series leaves it: the part of every patch that touches it,
applied in order to a temporary directory.

The file is compiled unchanged with ``-DDARWIN_TV_KEXT_ABI_MACOSX=1`` against stand-in headers
the test writes next to it: one header with every declaration the file needs, and a one-line shim
for each header the file includes, the directory passed with ``-I`` before the system's.  Four
things are checked: the file alone builds with ``-Wall -Wextra -Werror``; built with
``tests/rootless_host.c`` under the sanitizers it passes every check of the answer (the harness
fakes copyin, copyout, copyinstr, vnode_lookup, vnode_getattr, vn_getpath, file_vnode, file_drop,
vnode_put, vfs_context_current, zalloc_flags, zfree, PE_parse_boot_argn, OSCompareAndSwap and
dtv_permissive_on, counts that every vnode got is put, every zalloc freed and every fd dropped,
and prints one line per check and last ``N checks, F failed``); a second run of the program,
chosen by its argument ``sf0``, reads the boot argument ``dtv_rootless_sf`` as 0 and must answer
0 and write nothing; and without ``DARWIN_TV_KEXT_ABI_MACOSX`` the file compiles to an object
that defines no symbol (``nm``).

``ROOTLESS_PATCHES`` names other directories of patches, separated by ``os.pathsep``.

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
HOST_SOURCE = ROOT / "tests" / "rootless_host.c"
KERNEL_FILE = "security/mac_dtv_rootless.c"
PATCHES = [
    Path(part)
    for part in os.environ.get("ROOTLESS_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
# Every header the kernel file includes: each is a one-line shim onto the stand-ins.
KERNEL_HEADERS = (
    "sys/param.h",
    "sys/systm.h",
    "sys/proc.h",
    "sys/errno.h",
    "sys/vnode.h",
    "sys/stat.h",
    "sys/file.h",
    "sys/kauth.h",
    "sys/malloc.h",
    "kern/zalloc.h",
    "pexpert/pexpert.h",
    "libkern/OSAtomic.h",
    "security/mac_internal.h",
)
STANDINS = "dtv_rootless_standins.h"

# One header with all the declarations the file needs (types, macros, prototypes), with the
# shapes of the Mac's headers; the errno values are defined, not included, because the real
# <errno.h> would reach these very shims.  Only what the file and the harness use is here.
STANDIN_HEADER = r"""/* Stand-ins for the XNU headers security/mac_dtv_rootless.c
 * includes, for the host test.  Written by tests/test_rootless.py next to the file
 * extracted from the patches; every header the file includes is a one-line shim onto
 * this one, and -I puts this directory before the system's.
 * SPDX-License-Identifier: MIT */
#ifndef DTV_ROOTLESS_STANDINS_H
#define DTV_ROOTLESS_STANDINS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* <sys/param.h> */
#define MAXPATHLEN 1024

/* <sys/errno.h>: the values of the Mac. */
#ifndef EPERM
#define EPERM 1
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef ENOTDIR
#define ENOTDIR 20
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 63
#endif

/* <sys/systm.h>, <sys/proc.h> */
typedef uint64_t user_addr_t;
struct proc;
typedef struct proc *proc_t;
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
int copyin(user_addr_t from, void *to, size_t size);
int copyout(const void *from, user_addr_t to, size_t size);
int copyinstr(user_addr_t from, char *to, size_t size, size_t *done);
int printf(const char *fmt, ...);

/* <sys/vnode.h>, <sys/kauth.h> */
struct vnode;
struct vfs_context;
typedef struct vnode *vnode_t;
typedef struct vfs_context *vfs_context_t;
#define NULLVP ((vnode_t)0)

/* struct vnode_attr, reduced to the one attribute the file wants, va_flags. */
#define VATTR_BIT_va_flags (1ULL << 0)
struct vnode_attr {
	uint64_t va_supported;
	uint64_t va_wanted;
	uint64_t va_flags;
};
#define VATTR_INIT(vap) \
	do { (vap)->va_supported = 0; (vap)->va_wanted = 0; (vap)->va_flags = 0; } while (0)
#define VATTR_WANTED(vap, field) ((vap)->va_wanted |= VATTR_BIT_##field)
#define VATTR_IS_SUPPORTED(vap, field) ((vap)->va_supported & VATTR_BIT_##field)

int vnode_lookup(const char *path, int flags, vnode_t *vpp, vfs_context_t ctx);
int vnode_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx);
void vnode_put(vnode_t vp);
int vn_getpath(vnode_t vp, char *path, int *len);
vfs_context_t vfs_context_current(void);

/* <sys/stat.h> */
#define SF_RESTRICTED 0x00080000ULL

/* <sys/file.h> */
int file_vnode(int fd, vnode_t *vpp);
void file_drop(int fd);

/* <kern/zalloc.h> */
typedef void *zone_t;
extern zone_t ZV_NAMEI;
#define Z_WAITOK 0x02
#define Z_ZERO 0x08
void *zalloc_flags(zone_t zone, uint32_t flags);
void zfree(zone_t zone, void *address);

/* <pexpert/pexpert.h> */
bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int arg_len);

/* <libkern/OSAtomic.h> */
bool OSCompareAndSwap(int32_t old_value, int32_t new_value, int32_t *address);

#endif /* DTV_ROOTLESS_STANDINS_H */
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


def write_standins(directory: Path) -> None:
    """Write the stand-ins: the one header, and a one-line shim for each header the file
    includes.  ``-I`` puts this directory before the system's."""
    (directory / STANDINS).write_text(STANDIN_HEADER)
    for header in KERNEL_HEADERS:
        shim = directory / header
        shim.parent.mkdir(parents=True, exist_ok=True)
        shim.write_text(f"#include <{STANDINS}>\n")


def kernel_file(tmp_path: Path) -> Path:
    """The file as the patches leave it, with the stand-in headers written beside it."""
    if file_of_patches(tmp_path, KERNEL_FILE) is None:
        pytest.skip(f"no patch of {[str(d) for d in PATCHES]} touches {KERNEL_FILE}")
    write_standins(tmp_path)
    return tmp_path / KERNEL_FILE


def compiler() -> str:
    cc = shutil.which("clang")
    if cc is None:
        pytest.skip("clang is absent: the host test builds the kernel file with clang")
    return cc


def compile_file(
    tmp_path: Path, src: Path, out: Path, *defines: str
) -> subprocess.CompletedProcess[str]:
    """Compile the kernel file alone against the stand-ins, with ``-Wall -Wextra -Werror``."""
    return subprocess.run(
        [
            compiler(),
            "-std=c11",
            "-O1",
            "-Wall",
            "-Wextra",
            "-Werror",
            *defines,
            f"-I{tmp_path}",
            "-c",
            str(src),
            "-o",
            str(out),
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def run_checks(tmp_path: Path, src: Path, *args: str) -> int:
    """Build the file unchanged with the harness under the sanitizers and run it; the last
    line must be "N checks, 0 failed" and the exit status 0.  Returns N."""
    binary = tmp_path / "rootless_host"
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
            "-DDARWIN_TV_KEXT_ABI_MACOSX=1",
            f"-I{tmp_path}",
            str(HOST_SOURCE),
            str(src),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    ran = subprocess.run(
        [str(binary), *args], capture_output=True, text=True, check=False, timeout=120
    )
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    lines = out.strip().splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1]) if lines else None
    assert match is not None, out
    return int(match.group(1))


def test_rootless_file_compiles_alone(tmp_path: Path) -> None:
    """The file unchanged, with the variant's macro, builds clean against the stand-ins."""
    src = kernel_file(tmp_path)
    built = compile_file(
        tmp_path, src, tmp_path / "mac_dtv_rootless.o", "-DDARWIN_TV_KEXT_ABI_MACOSX=1"
    )
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr


def test_rootless_host_checks(tmp_path: Path) -> None:
    """The harness passes: every check of the answer, and no leak after any of them."""
    checks = run_checks(tmp_path, kernel_file(tmp_path))
    assert checks >= 30, checks


def test_rootless_boot_argument_off(tmp_path: Path) -> None:
    """The second run, "sf0": dtv_rootless_sf reads 0, every call answers 0 and writes nothing."""
    checks = run_checks(tmp_path, kernel_file(tmp_path), "sf0")
    assert checks >= 5, checks


def test_rootless_default_build_defines_no_symbol(tmp_path: Path) -> None:
    """Without DARWIN_TV_KEXT_ABI_MACOSX the file compiles to an object defining no symbol."""
    if shutil.which("nm") is None:
        pytest.skip("no nm to read the object's symbols")
    src = kernel_file(tmp_path)
    default_obj = tmp_path / "mac_dtv_rootless_default.o"
    built = compile_file(tmp_path, src, default_obj)
    assert built.returncode == 0, built.stderr
    syms = subprocess.run(["nm", str(default_obj)], capture_output=True, text=True, check=False)
    assert syms.returncode == 0, syms.stderr
    # A defined symbol is a line with an address and a global type letter; the local labels
    # clang emits (ltmp0) are lowercase and do not count.
    assert not re.search(r"^[0-9a-f]+ [A-Z] ", syms.stdout, re.MULTILINE), syms.stdout
    # With the variant's macro the same compile does define the entry point, so the check
    # above can see symbols at all.
    macos_obj = tmp_path / "mac_dtv_rootless_macosx.o"
    built = compile_file(tmp_path, src, macos_obj, "-DDARWIN_TV_KEXT_ABI_MACOSX=1")
    assert built.returncode == 0, built.stderr
    syms = subprocess.run(["nm", str(macos_obj)], capture_output=True, text=True, check=False)
    assert re.search(r"^[0-9a-f]+ T _dtv_rootless_syscall$", syms.stdout, re.MULTILINE), syms.stdout
