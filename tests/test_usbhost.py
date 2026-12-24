"""Host tests of the cores between the Pi 5's xHCI controllers and Apple's USB stack.

``tests/usbhost_host.c`` includes ``dtv_pci_bridge.c`` (the configuration space of two functions
that are not on a PCI bus), ``dtv_xhci_handoff.c`` (a controller the firmware left running, over a
fake one on a simulated clock), ``dtv_dma_window.c`` (RP1's bus window and the cache lines at the
ends of a buffer, against a model of write-back lines) and ``dtv_dwc3.c`` (the global registers the
device tree asks for), under ASan and UBSan.  QEMU has none of
them: its controller is on a real bus, halted, and inside the coherency of the caches.

The same harness is built against copies of a core with one line broken, and must fail: that is the
proof the tests bite.  The tests skip when the kernel checkout has no such core.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
XNU_ARM = ROOT / "third_party" / "xnu" / "iokit" / "Kernel" / "arm"
HOST_SOURCE = ROOT / "tests" / "usbhost_host.c"
CORES = ("dtv_pci_bridge", "dtv_xhci_handoff", "dtv_dma_window", "dtv_dwc3")
HEADERS = ("dtv_pcie_brcm.h",)
SUMMARY = re.compile(r"^(\d+) checks, (\d+) failed$", re.M)
BUILD_FLAGS = (
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
)

# The core, the line as it stands and what replaces it.
MUTATIONS = {
    "bar-not-sized": ("dtv_pci_bridge", "\t\treturn 0xf0u;\n", "\t\treturn 0xffu;\n"),
    "absent-function-shown": (
        "dtv_pci_bridge",
        "\t\tb->present[i] = cpu[i] != 0u;\n",
        "\t\tb->present[i] = true;\n",
    ),
    "range-past-the-bar": (
        "dtv_pci_bridge",
        "off >= DTV_PCI_BRIDGE_BAR_SIZE || len > DTV_PCI_BRIDGE_BAR_SIZE - off",
        "off >= DTV_PCI_BRIDGE_BAR_SIZE",
    ),
    "reset-while-running": ("dtv_xhci_handoff", "\t\tif (i == HALT_STEPS) {\n", "\t\tif (1) {\n"),
    "halt-ignored": (
        "dtv_xhci_handoff",
        "\t\tif (halted_and_ready(out->sts_after)) {\n\t\t\tbreak;\n",
        "\t\tif (true) {\n\t\t\tbreak;\n",
    ),
    "eint-in-place-of-iman": (
        "dtv_xhci_handoff",
        "iman = rd(ops, ctx, h->rt + XHCI_IR0);",
        "iman = rd(ops, ctx, h->op + XHCI_USBSTS) != 0u ? 3u : 0u;",
    ),
    "end-of-the-buffer": (
        "dtv_dma_window",
        "((cpu | (cpu + len)) & ((uint64_t)w->line - 1u)) != 0u",
        "((cpu | (len & 0u)) & ((uint64_t)w->line - 1u)) != 0u",
    ),
    "length-not-in-the-window": (
        "dtv_dma_window",
        "addr - base < size && len <= size - (addr - base)",
        "addr - base < size",
    ),
    "memory-below-the-port": (
        "dtv_dma_window",
        "bus <= first + (len - 1u)",
        "bus <= first + len",
    ),
    "limit-counted-from-one": (
        "dtv_dwc3",
        "(7u << DTV_DWC3_GSBUSCFG1_PIPETRANSLIMIT_SHIFT)",
        "(8u << DTV_DWC3_GSBUSCFG1_PIPETRANSLIMIT_SHIFT)",
    ),
    "other-cores-fields": (
        "dtv_dwc3",
        "rc == DTV_DWC3_OK && info.ip_id == DTV_DWC3_GSNPSID_USB3",
        "rc == DTV_DWC3_OK",
    ),
}

pytestmark = pytest.mark.skipif(
    not all((XNU_ARM / f"{core}.c").is_file() for core in CORES),
    reason="third_party/xnu has no dtv_pci_bridge.c: it is not fetched, or before dtvusb=apple",
)


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build_and_run(tmp_path: Path, include: Path) -> subprocess.CompletedProcess[str]:
    binary = tmp_path / "usbhost_host"
    built = subprocess.run(
        [compiler(), *BUILD_FLAGS, f"-I{include}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


def test_usbhost_cores(tmp_path: Path) -> None:
    ran = build_and_run(tmp_path, XNU_ARM)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    summary = SUMMARY.search(ran.stdout)
    assert summary is not None, ran.stdout
    assert int(summary[1]) > 60_000 and int(summary[2]) == 0, ran.stdout


@pytest.mark.parametrize("name", sorted(MUTATIONS))
def test_a_broken_core_fails(tmp_path: Path, name: str) -> None:
    core, old, new = MUTATIONS[name]
    copy = tmp_path / "arm"
    copy.mkdir()
    for file in (*(f"{c}.{suffix}" for c in CORES for suffix in "ch"), *HEADERS):
        shutil.copy(XNU_ARM / file, copy / file)
    source = (copy / f"{core}.c").read_text()
    assert source.count(old) == 1, f"{core}.c has not the line this case breaks"
    (copy / f"{core}.c").write_text(source.replace(old, new))
    ran = build_and_run(tmp_path, copy)
    assert ran.returncode != 0, f"{name}: the harness does not see it\n{ran.stdout}"
