"""The NVMe core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_nvme.c`` and ``dtv_nvme.h`` are the core of ``DtvNVMe``: the
controller's reset and enable, the admin queue, Identify Controller and Namespace, one I/O
queue pair of 64 entries, PRP lists, read, write and flush, the maximum transfer size
(MDTS) with requests split to fit it, the volatile write cache, the timeout recovery
(abort, then a controller reset, every request tried again once, never lost and never
completed twice) and the normal shutdown notification.  The core reaches the controller
only through ``struct dtv_nvme_ops``; this test builds it unchanged with
``tests/nvme_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer, over a fake
NVMe controller.

The fake is strict: it fails the test on a doorbell rung past the ring or for a queue that
does not exist, on a tail that jumps, on a submission entry reused before its completion
was acknowledged, on a completion queue entry read without being invalidated first, on
memory the controller reads that the CPU had not cleaned, on a PRP list walked otherwise
than the specification walks it, on a command past the namespace or over MDTS, and on a
register written while the controller is enabled.  The scenarios cover the bring-up, reads
and writes checked against a model of the medium, thousands of random reads and writes
with completions out of order, a command that never completes (aborted, then the controller
reset), a controller in fatal status, 4096-byte blocks, a short namespace, the depth of
the queue, the flush and the volatile write cache, the shutdown notification, and the
controllers the core refuses.

The core must also compile alone, strictly, as C11.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_nvme.c"
CORE_H = KEXT / "dtv_nvme.h"
HOST_SOURCE = ROOT / "tests" / "nvme_host.c"

# The kernel half of the driver: the PCI core of third_party/xnu and its host test.
KERNEL_ARM = ROOT / "third_party" / "xnu" / "iokit" / "Kernel" / "arm"
PCI_CORE_C = KERNEL_ARM / "dtv_nvme_pci.c"
PCI_CORE_H = KERNEL_ARM / "dtv_nvme_pci.h"
PCI_HOST_SOURCE = ROOT / "tests" / "dtv_nvme_pci_host.c"
PCIE_ECAM_C = KERNEL_ARM / "dtv_pcie_ecam.c"
PCIE_BRCM_C = KERNEL_ARM / "dtv_pcie_brcm.c"

needs_kernel_core = pytest.mark.skipif(
    not PCI_CORE_C.is_file(),
    reason=f"{PCI_CORE_C.relative_to(ROOT)} is absent: third_party/xnu is not fetched",
)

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
]

# The scenarios tests/nvme_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_bringup",
    "test_read_write",
    "test_random",
    "test_stuck",
    "test_fatal",
    "test_block_sizes",
    "test_flush_shutdown",
    "test_no_cache",
    "test_refusals",
    "test_identify_bits",
    "test_buffers_given_back",
    "test_wakeup_window",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 9473

# The scenarios of the kernel PCI core's host test, and its checks today.
PCI_SCENARIOS = [
    "test_ecam_find_and_assign",
    "test_ecam_refusals",
    "test_brcm_bringup",
    "test_brcm_empty_connector",
    "test_brcm_refusals",
]
PCI_MIN_CHECKS = 102

# A run may not hang: a lock taken twice deadlocks, and the suite must say so, not wait.
RUN_TIMEOUT_S = 180


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_nvme_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_nvme.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_nvme.h"\nint dtv_nvme_include_check(void) { return 0; }\n')
    inc = tmp_path / "include_only.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{KEXT}",
            "-c",
            str(tu),
            "-o",
            str(inc),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_nvme_core_has_no_floating_point_or_wide_math(tmp_path: Path) -> None:
    """No float, double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    code = re.sub(r'"(?:[^"\\]|\\.)*"', "", code)
    for word in ("float", "double", "__int128"):
        assert not re.search(rf"\b{word}\b", code), word


def test_nvme_host(tmp_path: Path) -> None:
    """The whole suite over the fake controller, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "nvme_host"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{KEXT}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    try:
        ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)
    except subprocess.TimeoutExpired as exc:
        pytest.fail(f"the host suite did not finish in {RUN_TIMEOUT_S} s: {exc}")
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_nvme_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_nvme_ops_are_all_used(tmp_path: Path) -> None:
    """The core reaches the controller through the ops only: no register or log of its own."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    code = re.sub(r'"(?:[^"\\]|\\.)*"', "", code)
    for forbidden in ("__asm", "asm", "IOLog", "printf", "msleep", "IORegistryEntry"):
        assert forbidden not in code, forbidden


@needs_kernel_core
def test_nvme_pci_core_compiles_standalone(tmp_path: Path) -> None:
    """The kernel PCI core compiles clean on its own, strictly, as C11."""
    cc = compiler()
    obj = tmp_path / "dtv_nvme_pci.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{KERNEL_ARM}",
            "-c",
            str(PCI_CORE_C),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


@needs_kernel_core
def test_nvme_pci_host(tmp_path: Path) -> None:
    """The PCI core over the fake ECAM bus and the fake BCM2712 root complex, ASan+UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_nvme_pci_host"
    built = subprocess.run(
        [
            cc,
            *BUILD_FLAGS,
            f"-I{KERNEL_ARM}",
            str(PCI_HOST_SOURCE),
            str(PCI_CORE_C),
            str(PCIE_ECAM_C),
            str(PCIE_BRCM_C),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    try:
        ran = subprocess.run([str(binary)], capture_output=True, check=False, timeout=RUN_TIMEOUT_S)
    except subprocess.TimeoutExpired as exc:
        pytest.fail(f"the PCI host suite did not finish in {RUN_TIMEOUT_S} s: {exc}")
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= PCI_MIN_CHECKS, match.group(1)


def test_nvme_pci_host_runs_every_scenario() -> None:
    """Every scenario of the PCI harness is in its main(): one cannot be dropped silently."""
    text = PCI_HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in PCI_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name
