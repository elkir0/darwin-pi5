"""tools/gpu/*/boot_args.h: the boot line for the Metal driver, also where a sandbox hides it."""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "tools" / "gpu" / "air" / "boot_args.h"
QUIET = {"dtvmetal_stderr", "dtvmetal_stats"}  # they only print

PROGRAM = r"""
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
static int refusal;
static int stub(const char *name, void *out, size_t *size, void *in, size_t n)
{
	(void)in; (void)n;
	if (strcmp(name, "kern.bootargs") != 0) return -2;
	if (refusal) { errno = refusal; return -1; }
	strcpy(out, "cpus=4"); *size = 7;
	return 0;
}
#define sysctlbyname stub
#include "boot_args.h"
int main(void)
{
	char args[1024] = "", small[16] = "";
	size_t size = sizeof(args) - 1;
	printf("%d %s\n", dtv_boot_args(args, &size), args);
	refusal = EPERM; args[0] = 0; size = sizeof(args) - 1;
	printf("%d %s\n", dtv_boot_args(args, &size), args);
	size = sizeof(small) - 1;
	printf("%d %s\n", dtv_boot_args(small, &size), small);
	refusal = ENOENT; args[0] = 0; size = sizeof(args) - 1;
	printf("%d %s\n", dtv_boot_args(args, &size), args);
	return 0;
}
"""


def hidden() -> str:
    text = HEADER.read_text()
    start = text.index("#define DTV_HIDDEN_BOOT_ARGS")
    return "".join(re.findall(r'"([^"]*)"', text[start : text.index("/* As sysctlbyname")]))


def test_a_hidden_line_is_the_everyday_profile() -> None:
    lines = (ROOT / "configs/macos-27/profiles/daily.conf").read_text().splitlines()
    words = [line.split()[0] for line in lines if line and line[0] not in "# "]
    metal = [w for w in words if w.startswith(("dtvmetal_", "dtvgpu_import="))]
    assert hidden().split() == [w for w in metal if w.split("=")[0] not in QUIET]


def test_both_copies_are_the_same_and_nobody_goes_round_it() -> None:
    assert HEADER.read_bytes() == (ROOT / "tools/gpu/metal/boot_args.h").read_bytes()
    for name in ("metal/DtvMetalDevice.m", "metal/drawable.m", "air/air_metal.c"):
        assert '"kern.bootargs"' not in (ROOT / "tools/gpu" / name).read_text(), name


@pytest.mark.skipif(shutil.which("cc") is None, reason="needs a C compiler")
def test_the_line_and_what_stands_for_it(tmp_path: Path) -> None:
    (tmp_path / "t.c").write_text(PROGRAM)
    build = ["cc", "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations"]
    subprocess.run(
        [*build, "-I", str(HEADER.parent), "-o", str(tmp_path / "t"), str(tmp_path / "t.c")],
        check=True,
    )
    said = subprocess.run([tmp_path / "t"], capture_output=True, text=True, check=True).stdout
    assert said.splitlines() == ["0 cpus=4", f"0 {hidden()}", "-1 ", "-1 "]
