"""Every C++ class of the kext has a name the kernel does not have.

The kernel panics as it loads a kext that brings a class it already knows ("OSMetaClass: ... is a
duplicate", m27-hw-179): our own classes built into XNU are in ``patches/``.
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLASS = re.compile(r"^\+?OSDefineMetaClass\w*\(\s*(\w+)", re.MULTILINE)


def test_the_kext_and_the_kernel_share_no_class() -> None:
    """The names given to OSDefineMetaClass*, in the kext and in the kernel's patches."""
    sources = sorted((ROOT / "kexts" / "DtvGraphics").glob("*.cpp"))
    kext = [name for path in sources for name in CLASS.findall(path.read_text())]
    kernel = {
        name
        for path in (ROOT / "patches").glob("*.patch")
        for name in CLASS.findall(path.read_text(errors="replace"))
    }

    assert len(kext) > 20 and "DtvWatchdog" in kernel
    assert len(kext) == len(set(kext))
    assert not kernel & set(kext)


def test_the_kext_is_compiled_for_the_processor_of_the_board() -> None:
    """clang's default for an Apple target is an M1: its eor3 in a loop of ours was a panic."""
    text = (ROOT / "scripts" / "build-kext.sh").read_text(encoding="utf-8")
    flags = re.search(r"^COMMON_FLAGS=\((.*?)\)$", text, re.MULTILINE | re.DOTALL)
    assert flags is not None
    assert "-mcpu=cortex-a76" in flags[1].split()
    assert text.count('"${COMMON_FLAGS[@]}"') == 3  # kmod_info, the C++ sources, the C sources
