"""Host tests for the kernel's dtvquiet=1 helper, ``osfmk/kern/dtv_quiet.h`` of the patches.

The helper quiets the frequent debug lines of the daily boot behind one boot argument,
``dtvquiet=1``, off by default: the first 8 lines of each kind still print, then totals at
the powers of two of the count, and an error whose (selector, result) pair was never seen
always prints.  The decision functions are pure C in that header (no kernel header), so the
same file compiles in the kernel — bsd, security, iokit include it as ``<kern/dtv_quiet.h>``
— and here, where ``tests/dtv_quiet_host.c`` exercises them over the boundary cases: the
first-8 bound, the powers of two, the new-pair rule, the table full, and four threads
racing the counter and the pair table.

The host program is built twice: under AddressSanitizer and UndefinedBehaviorSanitizer, and
under ThreadSanitizer, which must report nothing on the four-thread scenarios.  The header
must also compile alone, strictly, as C11 and as C++ (DtvKeyStore.cpp includes it).
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest
from test_dtv_v3d import file_of_patches

ROOT = Path(__file__).resolve().parents[1]
HEADER = "osfmk/kern/dtv_quiet.h"
HOST_SOURCE = ROOT / "tests" / "dtv_quiet_host.c"

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]

TSAN_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=thread",
]

# The scenarios tests/dtv_quiet_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "== the first-8 bound",
    "== the powers of two",
    "== the cadence of a counted kind",
    "== the count event helper",
    "== the first-event helper, then silent",
    "== the call decision: first 8, then totals at powers of two",
    "== the call decision: a new (selector, result) pair always prints",
    "== the errors of the first 8 record their pair",
    "== the pair table full",
    "== four threads on the call decision",
    "== four threads on the pair table",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 518

RUN_TIMEOUT_S = 120


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def cxx_compiler() -> str:
    for name in (os.environ.get("CXX"), "clang++", "c++"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C++ compiler: install clang")


@pytest.fixture(scope="module")
def osfmk(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """An include directory with the header alone: a clone without Apple's sources tests it too."""
    directory = tmp_path_factory.mktemp("quiet")
    content = file_of_patches(directory, HEADER)
    if content is None:
        pytest.skip(f"no patch adds {HEADER}")
    (directory / "kern").mkdir()
    (directory / "kern" / "dtv_quiet.h").write_bytes(content)
    return directory


def test_quiet_header_compiles_alone_c_and_cxx(tmp_path: Path, osfmk: Path) -> None:
    """The header compiles alone, strictly, as C11 and as C++: the kernel's call sites
    include it from C files (vm_unix.c, mac_dtv_quarantine.c) and from C++ (DtvKeyStore.cpp),
    and the host test includes it as <kern/dtv_quiet.h>."""
    cc = compiler()
    tu = tmp_path / "include_only.c"
    tu.write_text("#include <kern/dtv_quiet.h>\nint dtv_quiet_include_check(void) { return 0; }\n")
    obj = tmp_path / "include_only.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{osfmk}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    cxx = cxx_compiler()
    tu_cxx = tmp_path / "include_only.cpp"
    tu_cxx.write_text(
        "#include <kern/dtv_quiet.h>\nint dtv_quiet_include_check_cxx() { return 0; }\n"
    )
    obj_cxx = tmp_path / "include_only_cxx.o"
    built = subprocess.run(
        [
            cxx,
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{osfmk}",
            "-c",
            str(tu_cxx),
            "-o",
            str(obj_cxx),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def run_host(
    tmp_path: Path, osfmk: Path, flags: list[str], name: str
) -> subprocess.CompletedProcess:
    cc = compiler()
    binary = tmp_path / name
    built = subprocess.run(
        [
            cc,
            *flags,
            "-pthread",
            f"-I{osfmk}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    return subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)


def check_run(ran: subprocess.CompletedProcess) -> None:
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    assert "Sanitizer" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)
    seen = [ln for ln in lines if ln.startswith("== ")]
    assert seen == EXPECTED_SCENARIOS, seen


def test_quiet_host_asan_ubsan(tmp_path: Path, osfmk: Path) -> None:
    """The whole suite over the decision functions, under ASan and UBSan."""
    check_run(run_host(tmp_path, osfmk, BUILD_FLAGS, "dtv_quiet_host"))


def test_quiet_host_tsan(tmp_path: Path, osfmk: Path) -> None:
    """The same suite under ThreadSanitizer: the four-thread scenarios race the counter and
    the pair table, and TSan must report nothing."""
    check_run(run_host(tmp_path, osfmk, TSAN_FLAGS, "dtv_quiet_host_tsan"))


def test_quiet_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert name in main, name
    for fn in re.findall(r"^static void (test_\w+)\(void\)$", text, flags=re.M):
        assert f"\t{fn}();" in main, fn
