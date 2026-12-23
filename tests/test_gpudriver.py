"""The host test of the Metal-driver rule of the macOS route: security/mac_dtv_gpudriver.c
and the walk it plugs into mac_file_check_mmap() in security/mac_file.c, both added by the
patch 0225-security-our-Metal-driver-for-the-Sandbox-profiles-that-map-Apple-s-macOS-route.patch.

When macOS's Sandbox policy refuses to map our graphics driver as executable code, the kernel
asks that policy again about a file of Apple's and follows the answer.  The rule must never
allow more than its header comment says, and these tests are there to prove it.

The clone of XNU is not in the repository (scripts/fetch-xnu.sh), so the test takes the driver
file out of the patches as the series leaves it, the way tests/test_rootless.py does (the part
of every patch that touches it, applied in order to a temporary directory; GPUDRIVER_PATCHES
names other directories of patches, separated by os.pathsep).  The walk over the policies is
not a whole file but the hunk of security/mac_file.c: the test extracts the lines added between
"#if defined(DARWIN_TV_KEXT_ABI_MACOSX)" and "#else" inside mac_file_check_mmap() from the
patch and compiles them inside a function of the same signature in a generated .c file, with
stand-ins of MAC_POLICY_ITERATE, MAC_CHECK_CALL, MAC_CHECK_RSLT and mac_error_select and the
lines that follow the macro in the kernel function (the panic guard, from the hunk's context;
the store of maxp and the return follow it in the kernel function).

Both files are compiled unchanged with -DDARWIN_TV_KEXT_ABI_MACOSX=1 against stand-in headers
the test writes next to them (dtv_gpudriver_standins.h and a one-line shim per kernel header
the driver file includes), and built with tests/gpudriver_host.c under the address and
undefined sanitizers.  The harness fakes the policies (a list the scenario orders, each with a
programmable answer per file and a log of its calls), the vnodes and the fileglobs, counts
vnode_open/vnode_put/fg_alloc_init/fg_set_data/fg_get_data/fg_drop/zalloc_flags/zfree so that
after every check nothing is leaked and nothing released twice, and prints one line per check
and last "N checks, F failed".  It also carries an independent model of the rule, written from
the header comment and not from the code, and 20,000 random cases from a fixed seed compare the
walk against it.  A second run of the program, chosen by its argument "off", reads the boot
argument dtvgpudriver as 0 and must let the first refusal always stand, no file opened.

Checked: the good case (our driver, private read+execute, the Sandbox refuses and accepts
Apple's file: allowed, the Sandbox asked exactly twice, the second time about Apple's file
opened FREAD with a NULL label and the same prot, flags and offset, every other policy asked
exactly once with the real file; libdtv-air.dylib in Contents/Frameworks the same); the
Sandbox refusing both (the first refusal's errno is returned); the Sandbox accepting at once
(no file opened, no second question); each other policy refusing, before and after the Sandbox,
with the Sandbox refusing or accepting (the final answer is a refusal, and the Sandbox's second
answer does not change it); each condition of "a file of our driver" alone missing (another
folder, the bundleX and Other.bundle spellings, the bundle itself and Contents without what
follows, the Data-volume spelling, vn_getpath failing, a directory, a symbolic link, uid 501,
SF_RESTRICTED absent, attributes failing, each attribute not supported, not a platform binary,
opened FREAD|FWRITE, PROT_WRITE added, MAP_SHARED, not a vnode fileglob, a NULL vnode, no
PROT_EXEC: the first refusal stands and Apple's file is never opened); vnode_open of Apple's
file failing (the refusal stands, nothing leaked); a policy other than the Sandbox passed
directly to dtv_gpudriver_check_mmap() (its refusal unchanged, refusal 0 comes back 0 with no
question asked); the maximum protections (a refusing Sandbox's cut leaves no trace when the
second answer allows, the second answer's cut is kept, maxprot never grows, and growth by an
allowing policy trips the panic guard); dtvgpudriver=0 (the first refusal always stands, no
file opened, the argument read once); never more than eight printed lines over 100 answers and
no line for a file outside our folder; and the 20,000 random cases against the model.  In
Python: without DARWIN_TV_KEXT_ABI_MACOSX the file defines no symbol (nm); the patch's
mac_file.c hunk keeps the plain MAC_CHECK(file_check_mmap, ...) in its #else; and the file is
in security/conf/files.  Finally, ten copies with one line broken each (the uid, SF_RESTRICTED,
platform-binary, FWRITE and policy-name tests removed, the path prefix without its last
/Contents/, fg_drop removed, vnode_put removed, the walk giving the second answer for every
policy's refusal, the walk keeping the step's error in place of mac_error_select) must each
still build and each fail the run, so the tests are proved to bite.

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
HOST_SOURCE = ROOT / "tests" / "gpudriver_host.c"
KERNEL_FILE = "security/mac_dtv_gpudriver.c"
WALK_FILE = "security/mac_file.c"
CONF_FILES = "security/conf/files"
WALK_SOURCE = "dtv_gpudriver_walk.c"
PATCHES = [
    Path(part)
    for part in os.environ.get("GPUDRIVER_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
# Every header the kernel file includes: each is a one-line shim onto the stand-ins.
KERNEL_HEADERS = (
    "sys/param.h",
    "sys/systm.h",
    "sys/proc.h",
    "sys/errno.h",
    "sys/fcntl.h",
    "sys/mman.h",
    "sys/vnode.h",
    "sys/stat.h",
    "sys/file_internal.h",
    "sys/kauth.h",
    "sys/codesign.h",
    "kern/zalloc.h",
    "pexpert/pexpert.h",
    "libkern/OSAtomic.h",
    "security/mac_internal.h",
)
STANDINS = "dtv_gpudriver_standins.h"

# The lines of the walk hunk the extraction looks for.
WALK_HUNK = b"mac_file_check_mmap"
WALK_IF = b"#if defined(DARWIN_TV_KEXT_ABI_MACOSX)"
WALK_ELSE = b"#else"
WALK_ENDIF = b"#endif"
WALK_MAC_CHECK = b"MAC_CHECK(file_check_mmap, cred, fg, NULL, prot, flags, offset, &maxp);"

# One header with all the declarations the two files need (types, macros, prototypes), with
# the shapes of the Mac's headers; the errno values are defined, not included, because the
# real <errno.h> would reach these very shims.  Only what the files and the harness use is
# here.  printf becomes the harness's fake, which counts the lines the rule prints; panic
# becomes the harness's fake, which records the call.
STANDIN_HEADER = r"""/* Stand-ins for the XNU headers security/mac_dtv_gpudriver.c includes and for
 * the walk extracted from security/mac_file.c, for the host test.  Written by
 * tests/test_gpudriver.py next to the files taken from the patches; every header
 * the kernel file includes is a one-line shim onto this one, and -I puts this
 * directory before the system's.
 * SPDX-License-Identifier: MIT */
#ifndef DTV_GPUDRIVER_STANDINS_H
#define DTV_GPUDRIVER_STANDINS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* <sys/param.h> */
#define MAXPATHLEN 1024
#define MAXCOMLEN 16

/* <sys/errno.h>: the values of the Mac. */
#ifndef EPERM
#define EPERM 1
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EIO
#define EIO 5
#endif
#ifndef EACCES
#define EACCES 13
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

/* <sys/systm.h>: printf and panic are the harness's fakes. */
int dtv_host_printf(const char *fmt, ...);
#define printf dtv_host_printf
void panic(const char *fmt, ...);

/* <sys/proc.h> */
struct proc;
void proc_selfname(char *buf, size_t size);
int proc_selfpid(void);

/* <sys/fcntl.h> */
#define FREAD 0x00000001
#define FWRITE 0x00000002

/* <sys/mman.h> */
#define PROT_READ 0x01
#define PROT_WRITE 0x02
#define PROT_EXEC 0x04
#define MAP_SHARED 0x0001
#define MAP_PRIVATE 0x0002

/* <sys/vnode.h> */
struct vnode;
struct vfs_context;
typedef struct vnode *vnode_t;
typedef struct vfs_context *vfs_context_t;
#define NULLVP ((vnode_t)0)
enum vtype { VNON = 0, VREG = 1, VDIR = 2, VBLK = 3, VCHR = 4, VLNK = 5, VSOCK = 6, VFIFO = 7 };
#define VNODE_LOOKUP_NOFOLLOW 0x0010
#define VATTR_BIT_va_type (1ULL << 0)
#define VATTR_BIT_va_uid (1ULL << 1)
#define VATTR_BIT_va_flags (1ULL << 2)
struct vnode_attr {
	uint64_t va_supported;
	uint64_t va_wanted;
	int va_type;
	uint32_t va_uid;
	uint64_t va_flags;
};
#define VATTR_INIT(vap) \
	do { \
		(vap)->va_supported = 0; \
		(vap)->va_wanted = 0; \
		(vap)->va_type = VNON; \
		(vap)->va_uid = 0; \
		(vap)->va_flags = 0; \
	} while (0)
#define VATTR_WANTED(vap, field) ((vap)->va_wanted |= VATTR_BIT_##field)
#define VATTR_IS_SUPPORTED(vap, field) ((vap)->va_supported & VATTR_BIT_##field)
int vnode_open(const char *path, int fmode, int cmode, int flags, vnode_t *vpp,
    vfs_context_t ctx);
int vnode_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx);
void vnode_put(vnode_t vp);
int vn_getpath(vnode_t vp, char *path, int *len);
vfs_context_t vfs_context_kernel(void);

/* <sys/stat.h> */
#define SF_RESTRICTED 0x00080000ULL

/* <sys/file_internal.h> */
struct fileops {
	int fo_dummy;
};
struct fileglob {
	void *fg_data;
	const struct fileops *fg_ops;
	uint32_t fg_flag;
	uint32_t fg_type;
};
#define FILEGLOB_DTYPE(fg) ((fg)->fg_type)
#define DTYPE_VNODE 1
#define DTYPE_SOCKET 2
#define FG_NOPROC ((struct proc *)0)
struct fileglob *fg_alloc_init(vfs_context_t ctx);
void fg_set_data(struct fileglob *fg, void *data);
void *fg_get_data(struct fileglob *fg);
void fg_drop(struct proc *p, struct fileglob *fg);

/* <sys/kauth.h> */
struct ucred;

/* <sys/codesign.h> */
bool csfg_get_platform_binary(struct fileglob *fg);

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
typedef int32_t SInt32;
SInt32 OSAddAtomic(SInt32 amount, SInt32 *address);

/* <security/mac_internal.h>, reduced to what the walk uses.  The policy list is
 * the harness's; MAC_CHECK_CALL and MAC_CHECK_RSLT bracket the call in the
 * kernel without changing the answer, so they are no-ops here. */
struct label;
struct mac_policy_ops {
	int (*mpo_file_check_mmap)(struct ucred *cred, struct fileglob *fg,
        struct label *label, int prot, int flags, uint64_t offset, int *maxprot);
};
struct mac_policy_conf {
	const char *mpc_name;
	const char *mpc_fullname;
	const struct mac_policy_ops *mpc_ops;
};
extern struct mac_policy_conf *dtv_host_policies[];
extern unsigned dtv_host_policy_count;
/* The harness's Sandbox conf, named by the broken-copy test that gives every
 * policy's refusal the second answer. */
extern struct mac_policy_conf *dtv_host_sandbox_conf;
#define MAC_POLICY_ITERATE(block) \
	do { \
		struct mac_policy_conf *mpc; \
		for (unsigned dtv_host_i = 0; dtv_host_i < dtv_host_policy_count; dtv_host_i++) { \
			mpc = dtv_host_policies[dtv_host_i]; \
			block; \
		} \
	} while (0)
#define MAC_CHECK_CALL(label, mpc) do { (void)(mpc); } while (0)
#define MAC_CHECK_RSLT(label, mpc) do { (void)(mpc); } while (0)
/* The kernel's mac_error_select keeps an error over 0: a refusal always wins. */
static inline int
mac_error_select(int e1, int e2)
{
	return e1 != 0 ? e1 : e2;
}

/* The two entry points under test: the driver file's, declared by the patch in
 * mac_file.c, and the walk the same patch builds in mac_file_check_mmap(). */
int dtv_gpudriver_check_mmap(struct mac_policy_conf *mpc, struct ucred *cred,
    struct fileglob *fg, int prot, int flags, uint64_t offset, int *maxprot, int refusal);
int mac_file_check_mmap(struct ucred *cred, struct fileglob *fg, int prot, int flags,
    uint64_t offset, int *maxprot);

#endif /* DTV_GPUDRIVER_STANDINS_H */
"""


def all_patches() -> list[Path]:
    """One series across the directories, in the order of the patches' names."""
    return sorted(
        (patch for patches in PATCHES for patch in patches.glob("*.patch")),
        key=lambda patch: (patch.name, str(patch)),
    )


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
    patches = all_patches()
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


def kernel_bytes(tmp_path: Path) -> bytes:
    """The driver file as the patches leave it."""
    data = file_of_patches(tmp_path, KERNEL_FILE)
    if data is None:
        pytest.skip(f"no patch of {[str(d) for d in PATCHES]} touches {KERNEL_FILE}")
    return data


def walk_part() -> bytes:
    """The part of the patch series that adds the walk to security/mac_file.c."""
    for patch in all_patches():
        part = part_of_patch(patch, WALK_FILE)
        if part is not None and WALK_IF in part and WALK_HUNK in part:
            return part
    raise AssertionError(f"no patch of {[str(d) for d in PATCHES]} adds the walk to {WALK_FILE}")


def walk_hunk_lines(part: bytes) -> list[bytes]:
    """The lines of the hunk whose header names mac_file_check_mmap, without the header."""
    lines = part.splitlines()
    start = next(
        (i for i, line in enumerate(lines) if line.startswith(b"@@") and WALK_HUNK in line),
        None,
    )
    assert start is not None, f"{WALK_FILE}: no hunk names {WALK_HUNK.decode()}"
    end = next(
        (i for i in range(start + 1, len(lines)) if lines[i].startswith((b"@@", b"diff --git "))),
        len(lines),
    )
    return lines[start + 1 : end]


def extract_walk(part: bytes) -> tuple[bytes, bytes, bytes]:
    """From the mac_file_check_mmap hunk: the lines added between the added "#if" and the
    added "#else" (the walk), the context lines that follow the added "#endif" (the panic
    guard), and the lines of the "#else" branch (which must keep the plain MAC_CHECK)."""
    walk: list[bytes] = []
    guard: list[bytes] = []
    otherwise: list[bytes] = []
    state = "before"
    for line in walk_hunk_lines(part):
        tag, text = line[:1], line[1:]
        if state == "before":
            if tag == b"+" and text.strip() == WALK_IF:
                state = "walk"
        elif state == "walk":
            if tag == b"+" and text.strip() == WALK_ELSE:
                state = "else"
            elif tag == b"+":
                walk.append(text)
            else:
                raise AssertionError(f"context line inside the walk: {line!r}")
        elif state == "else":
            if tag == b"+" and text.strip() == WALK_ENDIF:
                state = "after"
            elif tag in (b" ", b"+"):
                otherwise.append(text)
            else:
                raise AssertionError(f"unexpected line in the #else branch: {line!r}")
        else:
            if tag == b" ":
                guard.append(text)
            else:
                break
    assert state == "after", "the walk hunk has no added #endif after its #else"
    assert walk, "the walk hunk adds no line between its #if and its #else"
    joined_walk = b"\n".join(walk)
    assert b"MAC_POLICY_ITERATE" in joined_walk, "the walk does not iterate the policies"
    assert b"dtv_gpudriver_check_mmap" in joined_walk, "the walk never calls the driver file"
    joined_guard = b"\n".join(guard)
    assert b"panic(" in joined_guard and b"maxp | *maxprot" in joined_guard, (
        "the lines after the macro are not the panic guard on maxprot"
    )
    return joined_walk, joined_guard, b"\n".join(otherwise)


def walk_source(part: bytes) -> bytes:
    """The generated .c file: the walk's added lines inside a function of the kernel's
    signature, then the lines that follow the macro in the kernel function (the panic guard
    from the hunk's context; the store of maxp and the return follow it in the kernel
    function, past the hunk's context)."""
    walk, guard, _ = extract_walk(part)
    lines = [
        b"/* Generated by tests/test_gpudriver.py from the security/mac_file.c hunk of the",
        b" * patch series: the lines mac_file_check_mmap() gained between",
        b' * "#if defined(DARWIN_TV_KEXT_ABI_MACOSX)" and "#else", then the lines that follow',
        b" * the macro in the kernel function (the panic guard, from the hunk's context; the",
        b" * store of maxp and the return follow it in the kernel function).",
        b" * SPDX-License-Identifier: MIT */",
        b"#include <dtv_gpudriver_standins.h>",
        b"",
        b"int",
        b"mac_file_check_mmap(struct ucred *cred, struct fileglob *fg, int prot,",
        b"    int flags, uint64_t offset, int *maxprot)",
        b"{",
        b"\tint error;",
        b"\tint maxp;",
        b"",
        b"\tmaxp = *maxprot;",
    ]
    lines += walk.split(b"\n")
    lines += guard.split(b"\n")
    lines += [
        b"\t*maxprot = maxp;",
        b"\treturn error;",
        b"}",
        b"",
    ]
    return b"\n".join(lines)


def compiler() -> str:
    cc = shutil.which("clang")
    if cc is None:
        pytest.skip("clang is absent: the host test builds the kernel files with clang")
    return cc


def compile_file(
    tmp_path: Path, src: Path, out: Path, *defines: str
) -> subprocess.CompletedProcess[str]:
    """Compile one file alone against the stand-ins, with -Wall -Wextra -Werror."""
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


def write_sources(tmp_path: Path, gpudriver: bytes, walk: bytes) -> tuple[Path, Path]:
    """Write the two sources and the stand-ins into ``tmp_path``."""
    src = tmp_path / KERNEL_FILE
    src.parent.mkdir(parents=True, exist_ok=True)
    src.write_bytes(gpudriver)
    walk_src = tmp_path / WALK_SOURCE
    walk_src.write_bytes(walk)
    write_standins(tmp_path)
    return src, walk_src


def build_binary(
    tmp_path: Path, gpudriver: bytes, walk: bytes, binary: Path
) -> subprocess.CompletedProcess[str]:
    """Build the harness with the two files under the sanitizers."""
    src, walk_src = write_sources(tmp_path, gpudriver, walk)
    return subprocess.run(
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
            str(walk_src),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def run_binary(binary: Path, *args: str) -> tuple[int, str]:
    ran = subprocess.run(
        [str(binary), *args], capture_output=True, text=True, check=False, timeout=120
    )
    return ran.returncode, ran.stdout + ran.stderr


def run_checks(tmp_path: Path, gpudriver: bytes, walk: bytes, *args: str) -> int:
    """Build and run; the last line must be "N checks, 0 failed" and the exit status 0.
    Returns N."""
    binary = tmp_path / "gpudriver_host"
    built = build_binary(tmp_path, gpudriver, walk, binary)
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr
    rc, out = run_binary(binary, *args)
    assert rc == 0, out
    lines = out.strip().splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1]) if lines else None
    assert match is not None, out
    return int(match.group(1))


def test_gpudriver_file_compiles_alone(tmp_path: Path) -> None:
    """The file unchanged, with the variant's macro, builds clean against the stand-ins."""
    src, _ = write_sources(tmp_path, kernel_bytes(tmp_path), b"")
    built = compile_file(
        tmp_path, src, tmp_path / "mac_dtv_gpudriver.o", "-DDARWIN_TV_KEXT_ABI_MACOSX=1"
    )
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr


def test_gpudriver_host_checks(tmp_path: Path) -> None:
    """The harness passes: every directed check and the 20,000 random cases against the
    model, under the address and undefined sanitizers."""
    checks = run_checks(tmp_path, kernel_bytes(tmp_path), walk_source(walk_part()))
    assert checks >= 20000, checks


def test_gpudriver_boot_argument_off(tmp_path: Path) -> None:
    """The second run, "off": dtvgpudriver reads 0, the first refusal always stands, no file
    is opened, and the boot argument is read once."""
    checks = run_checks(tmp_path, kernel_bytes(tmp_path), walk_source(walk_part()), "off")
    assert checks >= 2000, checks


def test_gpudriver_default_build_defines_no_symbol(tmp_path: Path) -> None:
    """Without DARWIN_TV_KEXT_ABI_MACOSX the file compiles to an object defining no symbol."""
    if shutil.which("nm") is None:
        pytest.skip("no nm to read the object's symbols")
    src, _ = write_sources(tmp_path, kernel_bytes(tmp_path), b"")
    default_obj = tmp_path / "mac_dtv_gpudriver_default.o"
    built = compile_file(tmp_path, src, default_obj)
    assert built.returncode == 0, built.stderr
    syms = subprocess.run(["nm", str(default_obj)], capture_output=True, text=True, check=False)
    assert syms.returncode == 0, syms.stderr
    # A defined symbol is a line with an address and a global type letter; the local labels
    # clang emits (ltmp0) are lowercase and do not count.
    assert not re.search(r"^[0-9a-f]+ [A-Z] ", syms.stdout, re.MULTILINE), syms.stdout
    # With the variant's macro the same compile does define the entry point, so the check
    # above can see symbols at all.
    macos_obj = tmp_path / "mac_dtv_gpudriver_macosx.o"
    built = compile_file(tmp_path, src, macos_obj, "-DDARWIN_TV_KEXT_ABI_MACOSX=1")
    assert built.returncode == 0, built.stderr
    syms = subprocess.run(["nm", str(macos_obj)], capture_output=True, text=True, check=False)
    assert re.search(r"^[0-9a-f]+ T _dtv_gpudriver_check_mmap$", syms.stdout, re.MULTILINE), (
        syms.stdout
    )


def test_walk_hunk_keeps_the_plain_mac_check() -> None:
    """The patch's mac_file.c hunk keeps the plain MAC_CHECK(file_check_mmap, ...) in its
    #else, for the builds without the variant's macro."""
    _, _, otherwise = extract_walk(walk_part())
    assert WALK_MAC_CHECK in otherwise, otherwise.decode(errors="replace")


def test_file_is_in_conf_files() -> None:
    """A patch of the series adds security/mac_dtv_gpudriver.c to security/conf/files."""
    added = False
    for patch in all_patches():
        part = part_of_patch(patch, CONF_FILES)
        if part is None:
            continue
        for line in part.splitlines():
            if line.startswith(b"+") and line[1:].strip().startswith(
                b"security/mac_dtv_gpudriver.c"
            ):
                added = True
    assert added, f"no patch of {[str(d) for d in PATCHES]} lists {KERNEL_FILE} in {CONF_FILES}"


# The broken copies: one line each, in the driver file or in the generated walk.  Each must
# still build (so the compiler is not what catches it) and must fail the run.
BREAKS = [
    (
        "the uid test removed",
        "gpudriver",
        b'\tif (va.va_uid != 0) {\n\t\treturn "not root\'s";\n\t}\n',
        b"",
    ),
    (
        "the SF_RESTRICTED test removed",
        "gpudriver",
        b'\tif ((va.va_flags & SF_RESTRICTED) == 0) {\n\t\treturn "not restricted";\n\t}\n',
        b"",
    ),
    (
        "the platform-binary test removed",
        "gpudriver",
        b'\tif (!csfg_get_platform_binary(fg)) {\n\t\treturn "not in the trust cache";\n\t}\n',
        b"",
    ),
    (
        "the FWRITE test removed",
        "gpudriver",
        b'\tif ((fg->fg_flag & FWRITE) != 0) {\n\t\treturn "opened for writing";\n\t}\n',
        b"",
    ),
    (
        "the policy-name test removed",
        "gpudriver",
        b" || strcmp(mpc->mpc_name, DTV_GPUDRIVER_POLICY) != 0",
        b"",
    ),
    (
        "the path prefix without its last /Contents/",
        "gpudriver",
        b'"/Library/GPUBundles/DtvMetal.bundle/Contents/"',
        b'"/Library/GPUBundles/DtvMetal.bundle"',
    ),
    (
        "fg_drop removed",
        "gpudriver",
        b"\t(void)fg_drop(FG_NOPROC, apples);\n",
        b"",
    ),
    (
        "vnode_put removed",
        "gpudriver",
        b"\t(void)vnode_put(vp);\n",
        b"",
    ),
    (
        "the walk gives the second answer for every policy's refusal",
        "walk",
        b"__step_err = dtv_gpudriver_check_mmap(mpc, cred, fg, prot, flags, offset, &maxp, "
        b"__step_err);",
        b"__step_err = dtv_gpudriver_check_mmap(dtv_host_sandbox_conf, cred, fg, prot, flags, "
        b"offset, &maxp, __step_err);",
    ),
    (
        "the walk keeps the step's error in place of mac_error_select",
        "walk",
        b"error = mac_error_select(__step_err, error);",
        b"error = __step_err;",
    ),
]


@pytest.mark.parametrize(
    ("name", "target", "old", "new"),
    BREAKS,
    ids=[entry[0] for entry in BREAKS],
)
def test_broken_copy_fails(tmp_path: Path, name: str, target: str, old: bytes, new: bytes) -> None:
    """A copy with one line broken still builds, and the run fails: the tests bite."""
    sources = {
        "gpudriver": kernel_bytes(tmp_path),
        "walk": walk_source(walk_part()),
    }
    text = sources[target]
    assert text.count(old) == 1, f"{name}: the line to break is not found exactly once"
    sources[target] = text.replace(old, new, 1)
    binary = tmp_path / "gpudriver_host_broken"
    built = build_binary(tmp_path, sources["gpudriver"], sources["walk"], binary)
    assert built.returncode == 0, f"{name}: the broken copy does not build:\n{built.stderr}"
    rc, out = run_binary(binary, "short")
    lines = out.strip().splitlines()
    last = lines[-1] if lines else ""
    assert rc != 0 or not re.fullmatch(r"\d+ checks, 0 failed", last), (
        f"{name}: the broken copy passed:\n{out[-2000:]}"
    )
