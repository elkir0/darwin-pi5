# SPDX-License-Identifier: MIT
"""The host test of the dtvapplesec= switch (ADR 0023): the boot mask that lets Apple's
own security kexts start bit by bit, and the stand-ins that must stand down for the bits
it carries.

The switch lives in three files the patches create, none of which is in git:
``osfmk/kern/dtv_permissive.c`` (the DTV_APPLESEC_* bits, the table
``dtv_permissive_kexts[]`` of the seven kexts and their bits, ``dtv_applesec()``,
``dtv_applesec_on()``, ``dtv_permissive_on()`` and ``dtv_permissive_skip_kext_start()``,
the function that says whether a kext's start routine is skipped),
``bsd/kern/amfi_static.c`` (the Sandbox stand-in: ``dtv_sandbox_policy_start()`` and
``dtv_sandbox_sentinel_start()`` with its two sysctls) and
``security/mac_dtv_quarantine.c`` (``dtv_quarantine_policy_start()``).  The test rebuilds
each file from the patches the way tests/test_rootless.py does (the part of every patch
that touches it, applied in order to a temporary directory); ``APPLESEC_PATCHES`` names
other directories of patches, separated by ``os.pathsep``.

Each file needs the whole kernel to compile, so the test cuts the needed pieces out of
the rebuilt files, unchanged, and writes them next to a stand-in header that declares
what they need: in dtv_permissive.c the region from the first DTV_APPLESEC_* define to
the closing brace of dtv_permissive_skip_kext_start; in each stand-in the policy conf
and the start function; in amfi_static.c also the _MANUAL sysctl declarations with the
sentinel start.  The harness tests/applesec_host.c includes the stand-in header and then
the block, fakes PE_parse_boot_argn (the boot arguments are the harness's), printf (a
line classifier), mac_policy_register and sysctl_register_oid (counted), and prints one
line per check and last ``N checks, F failed``.

Checked: for the masks 0, 0x8, 0x10, 0x20, 0x30, 0x3f, 0x40, 0x80, 0xff with
dtv_permissive=1, each of the seven kexts of the table is skipped exactly when its bit is
clear, and a kext not in the table never is; with dtv_permissive off the mask is still read
but nothing is skipped;
the Sandbox stand-in registers its policy exactly once when bit 0x10 is clear and not at
all when set, then prints one line that names dtvapplesec, and its two sysctls (sandbox,
then sentinel, parent before child) are registered exactly when the bit is clear; the
Quarantine stand-in answers the same for bit 0x20; and in amfi_static.c the sentinel's
node and string are declared with the _MANUAL macros, no static SYSCTL_NODE or
SYSCTL_STRING remaining (a static sysctl is permanent and Apple's kext panics on it).

The test skips only when git or clang is absent; a file no patch builds, or a piece the
cut cannot find, is a failure: the fix is missing.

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
HOST_SOURCE = ROOT / "tests" / "applesec_host.c"
PERMISSIVE_FILE = "osfmk/kern/dtv_permissive.c"
AMFI_FILE = "bsd/kern/amfi_static.c"
QUARANTINE_FILE = "security/mac_dtv_quarantine.c"
# The directories of patches to rebuild the files from; APPLESEC_PATCHES names others,
# separated by os.pathsep (a broken copy, to show the test fails on it).
PATCHES = [
    Path(part)
    for part in os.environ.get("APPLESEC_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
BLOCK = "applesec_block.h"
STANDINS = "dtv_applesec_standins.h"

# The lines the cut looks for.
FIRST_DEFINE = b"#define DTV_APPLESEC_CORECRYPTO"
SKIP_SIGNATURE = b"dtv_permissive_skip_kext_start(const char *identifier)"
SANDBOX_CONF = b"struct mac_policy_conf dtv_sandbox_conf = {"
SANDBOX_POLICY_SIGNATURE = b"dtv_sandbox_policy_start(void)"
SYSCTL_DECL_LINE = b"SYSCTL_DECL(_security_mac);"
SANDBOX_SENTINEL_SIGNATURE = b"dtv_sandbox_sentinel_start(void)"
QUARANTINE_CONF = b"struct mac_policy_conf dtv_quarantine_conf = {"
QUARANTINE_POLICY_SIGNATURE = b"dtv_quarantine_policy_start(void)"

# The text of the stand-in files must keep: the _MANUAL sysctls (a static sysctl is
# permanent and Apple's kext panics on it), the startup wiring of each start function,
# and the bit each file defines for its stand-down.
AMFI_NEEDLES = (
    b"SYSCTL_NODE_MANUAL(_security_mac, OID_AUTO, sandbox",
    b"SYSCTL_OID_MANUAL(_security_mac_sandbox, OID_AUTO, sentinel",
    b"STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, dtv_sandbox_policy_start);",
    b"STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, dtv_sandbox_sentinel_start);",
    b"#define DTV_APPLESEC_SANDBOX 0x10u",
)
AMFI_FORBIDDEN = (
    b"SYSCTL_NODE(_security_mac, OID_AUTO, sandbox",
    b"SYSCTL_STRING(_security_mac_sandbox",
)
QUARANTINE_NEEDLES = (
    b"STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, dtv_quarantine_policy_start);",
    b"#define DTV_APPLESEC_QUARANTINE 0x20u",
)

# One header with the declarations the pieces need, with the shapes of the Mac's
# headers.  Only the _MANUAL sysctl macros are defined on purpose: a static SYSCTL_NODE
# or SYSCTL_STRING does not compile here.  printf becomes the harness's fake, which
# classifies the lines; the harness #undefs printf after it includes the block, so its
# own lines go to the real printf.
STANDIN_HEADER = r"""/* Stand-ins for the XNU declarations the pieces cut out of
 * osfmk/kern/dtv_permissive.c, bsd/kern/amfi_static.c and
 * security/mac_dtv_quarantine.c use, for the host test.  Written by
 * tests/test_applesec.py next to the block; -I puts this directory before the system's.
 * SPDX-License-Identifier: MIT */
#ifndef DTV_APPLESEC_STANDINS_H
#define DTV_APPLESEC_STANDINS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* <mach/machine.h>: a plain extern here. */
#define __private_extern__

/* <sys/cdefs.h>: the branch hints are the plain test here. */
#define __improbable(x) (x)

/* <kern/startup.h>: the startup attribute means nothing on the host. */
#define __startup_func

/* <pexpert/pexpert.h>: the boot argument, answered by the harness's fake. */
bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int arg_len);

/* <sys/systm.h>: the pieces' printf is the harness's fake, which classifies the lines. */
int dtv_host_printf(const char *fmt, ...);
#define printf dtv_host_printf

/* <security/mac_policy.h>, reduced to what the pieces use. */
struct proc;
typedef uint64_t mac_policy_handle_t;
struct mac_policy_ops {
	int (*mpo_policy_syscall)(struct proc *p, int call, uint64_t arg);
};
struct mac_policy_conf {
	const char *mpc_name;
	const char *mpc_fullname;
	const struct mac_policy_ops *mpc_ops;
};
int mac_policy_register(struct mac_policy_conf *mpc, mac_policy_handle_t *handle, void *xd);

/* The ops the two cut policy confs point at; the harness defines them. */
extern const struct mac_policy_ops amfi_static_sandbox_mac_ops;
extern const struct mac_policy_ops dtv_quarantine_mac_ops;

/* <sys/sysctl.h>, reduced to the two _MANUAL declarations of amfi_static.c.  Only the
 * _MANUAL macros are defined on purpose: a static SYSCTL_NODE or SYSCTL_STRING does not
 * compile here, and a static sysctl is permanent, which is what the test forbids. */
#define OID_AUTO (-1)
#define CTLFLAG_RD 0x01
#define CTLFLAG_RW 0x02
#define CTLFLAG_LOCKED 0x04
#define CTLTYPE_STRING 0x10
struct sysctl_oid {
	struct sysctl_oid *oid_parent;
	const char *oid_name;
	int oid_kind;
	void *oid_arg1;
	int64_t oid_arg2;
	int (*oid_handler)(struct sysctl_oid *oidp, void *arg1, int64_t arg2, void *req);
	const char *oid_fmt;
	const char *oid_descr;
};
int sysctl_handle_string(struct sysctl_oid *oidp, void *arg1, int64_t arg2, void *req);
int sysctl_register_oid(struct sysctl_oid *oidp);
#define SYSCTL_DECL(name) extern struct sysctl_oid sysctl_##name
#define SYSCTL_NODE_MANUAL(parent, nbr, name, access, handler, descr) \
	struct sysctl_oid sysctl_##parent##_##name = { \
		.oid_parent = &sysctl_##parent, .oid_name = #name, .oid_kind = (access), \
		.oid_arg1 = (void *)(uintptr_t)(handler), .oid_descr = (descr), \
	}
#define SYSCTL_OID_MANUAL(parent, nbr, name, kind, arg1, arg2, handler, fmt, descr) \
	struct sysctl_oid sysctl_##parent##_##name = { \
		.oid_parent = &sysctl_##parent, .oid_name = #name, .oid_kind = (kind), \
		.oid_arg1 = (arg1), .oid_arg2 = (arg2), .oid_handler = (handler), \
		.oid_fmt = (fmt), .oid_descr = (descr), \
	}

#endif /* DTV_APPLESEC_STANDINS_H */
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


def kernel_texts(tmp_path: Path) -> dict[str, bytes]:
    """The three kernel files as the patches leave them.  A file no patch builds is a
    failure, not a skip: the fix is missing."""
    texts = {}
    for path in (PERMISSIVE_FILE, AMFI_FILE, QUARANTINE_FILE):
        text = file_of_patches(tmp_path, path)
        assert text is not None, f"no patch of {[str(d) for d in PATCHES]} builds {path}"
        texts[path] = text
    return texts


def brace_span(lines: list[bytes], start: int) -> tuple[int, int] | None:
    """The lines from ``start`` to the line where the braces it opens close again, None
    when they never do.  The pieces have no brace in a string or a comment, so counting
    the characters is enough."""
    depth = 0
    opened = False
    for end in range(start, len(lines)):
        depth += lines[end].count(b"{") - lines[end].count(b"}")
        if b"{" in lines[end]:
            opened = True
        if opened and depth == 0:
            return start, end
    return None


def function_span(lines: list[bytes], signature: bytes) -> tuple[int, int] | None:
    """The span of the function whose definition line is ``signature`` (stripped
    compare): from its first line -- XNU puts the storage class on the lines above the
    name -- to its closing brace.  None when the file has no such definition."""
    start = next((i for i, line in enumerate(lines) if line.strip() == signature), None)
    if start is None:
        return None
    first = start
    while first > 0:
        prev = lines[first - 1].strip()
        if not prev or prev.startswith((b"/*", b"*", b"#")) or prev.endswith((b";", b"{", b"}")):
            break
        first -= 1
    opening = start
    while opening < len(lines) and b"{" not in lines[opening]:
        opening += 1
    if opening == len(lines):
        return None
    span = brace_span(lines, opening)
    if span is None:
        return None
    return first, span[1]


def find_line(lines: list[bytes], needle: bytes, *, exact: bool = False) -> int:
    """The index of the first line holding ``needle`` (stripped compare when exact)."""
    for i, line in enumerate(lines):
        found = line.strip() == needle if exact else needle in line
        if found:
            return i
    raise AssertionError(f"no line holds {needle!r}")


def slice_of(lines: list[bytes], first: int, last: int) -> bytes:
    """The lines first..last inclusive, as text."""
    return b"\n".join(lines[first : last + 1]) + b"\n"


def build_block(tmp_path: Path, texts: dict[str, bytes]) -> None:
    """Cut the pieces out of the three rebuilt files and write the block header and the
    stand-in header next to it.  A piece the cut cannot find is a failure."""
    pieces: list[tuple[str, bytes]] = []

    lines = texts[PERMISSIVE_FILE].splitlines()
    skip = function_span(lines, SKIP_SIGNATURE)
    assert skip is not None, f"{PERMISSIVE_FILE} has no dtv_permissive_skip_kext_start"
    first = find_line(lines, FIRST_DEFINE)
    assert first < skip[0], f"{PERMISSIVE_FILE}: the bits come after the skip function"
    pieces.append((PERMISSIVE_FILE, slice_of(lines, first, skip[1])))

    lines = texts[AMFI_FILE].splitlines()
    conf = find_line(lines, SANDBOX_CONF)
    span = brace_span(lines, conf)
    assert span is not None, f"{AMFI_FILE} has no dtv_sandbox_conf"
    pieces.append((AMFI_FILE, slice_of(lines, conf, span[1])))
    policy = function_span(lines, SANDBOX_POLICY_SIGNATURE)
    assert policy is not None, f"{AMFI_FILE} has no dtv_sandbox_policy_start"
    pieces.append((AMFI_FILE, slice_of(lines, policy[0], policy[1])))
    decl = find_line(lines, SYSCTL_DECL_LINE, exact=True)
    sentinel = function_span(lines, SANDBOX_SENTINEL_SIGNATURE)
    assert sentinel is not None, f"{AMFI_FILE} has no dtv_sandbox_sentinel_start"
    assert decl < sentinel[0], f"{AMFI_FILE}: the sysctls come after the sentinel start"
    pieces.append((AMFI_FILE, slice_of(lines, decl, sentinel[1])))

    lines = texts[QUARANTINE_FILE].splitlines()
    conf = find_line(lines, QUARANTINE_CONF)
    span = brace_span(lines, conf)
    assert span is not None, f"{QUARANTINE_FILE} has no dtv_quarantine_conf"
    pieces.append((QUARANTINE_FILE, slice_of(lines, conf, span[1])))
    policy = function_span(lines, QUARANTINE_POLICY_SIGNATURE)
    assert policy is not None, f"{QUARANTINE_FILE} has no dtv_quarantine_policy_start"
    pieces.append((QUARANTINE_FILE, slice_of(lines, policy[0], policy[1])))

    block = b"".join(
        b"\n/* ---- " + source.encode() + b" ---- */\n" + piece for source, piece in pieces
    )
    (tmp_path / BLOCK).write_bytes(block)
    (tmp_path / STANDINS).write_text(STANDIN_HEADER)


def compiler() -> str:
    cc = shutil.which("clang")
    if cc is None:
        pytest.skip("clang is absent: the host test builds the pieces with clang")
    return cc


def run_checks(tmp_path: Path) -> int:
    """Build the harness with the block under the sanitizers and run it; the last line
    must be "N checks, 0 failed" and the exit status 0.  Returns N."""
    binary = tmp_path / "applesec_host"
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


def test_applesec_standin_text(tmp_path: Path) -> None:
    """The text of the stand-in files: the _MANUAL sysctls and no static ones, the
    startup wiring of each start function, the bit each file defines."""
    texts = kernel_texts(tmp_path)
    amfi = texts[AMFI_FILE]
    for needle in AMFI_NEEDLES:
        assert needle in amfi, f"{AMFI_FILE} misses {needle.decode()}"
    for needle in AMFI_FORBIDDEN:
        assert needle not in amfi, f"{AMFI_FILE} still has {needle.decode()}"
    quarantine = texts[QUARANTINE_FILE]
    for needle in QUARANTINE_NEEDLES:
        assert needle in quarantine, f"{QUARANTINE_FILE} misses {needle.decode()}"


def test_applesec_host_checks(tmp_path: Path) -> None:
    """The harness passes: the skip matrix over the masks, the stand-downs of the two
    stand-ins and their sysctls, under the address and undefined sanitizers."""
    texts = kernel_texts(tmp_path)
    build_block(tmp_path, texts)
    checks = run_checks(tmp_path)
    assert checks >= 150, checks
