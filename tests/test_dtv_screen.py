"""The second screen (``dtvscreen2=1|2``), as far as the host can see it.

``kexts/DtvGraphics/dtv_screen.c``, what its thread does next, runs with ``tests/dtv_screen_host.c``
under AddressSanitizer and UndefinedBehaviorSanitizer.  The shell needs the kernel; what is checked
of its text is what two files must say alike: the second display's facts about Apple's class are the
first one's, read once in the collection.
"""

from __future__ import annotations

import os
import plistlib
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
HOST_SOURCE = ROOT / "tests" / "dtv_screen_host.c"
FIRST = KEXT / "DtvMobileFramebuffer.cpp"
APPLE = KEXT / "DtvScreenApple.h"
SCREEN_H = KEXT / "DtvScreen.h"
STRICT = ["-Wall", "-Wextra", "-Werror"]


def tool(variable: str, name: str) -> str:
    """The host compiler of that name, or a skip."""
    found = shutil.which(os.environ.get(variable, name))
    if found is None:
        pytest.skip(f"no {name}")
    return found


def plain(path: Path) -> str:
    """C++ without its comments, and one space for any."""
    text = re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.DOTALL)
    return " ".join(text.split())


def constants(text: str) -> dict[str, int]:
    """The offsets of Apple's structures that a file names."""
    found = re.findall(r"\b(k(?:FB|Swap|Notify)_\w+)\s*=\s*(0x[0-9a-f]+)", text)
    return {name: int(value, 16) for name, value in found}


def test_the_core_is_strict_c11_and_its_header_c_plus_plus(tmp_path: Path) -> None:
    """The core alone as C11, the header alone as C++17."""
    built = subprocess.run(
        [
            tool("CC", "cc"),
            "-std=c11",
            "-pedantic",
            "-fsyntax-only",
            *STRICT,
            KEXT / "dtv_screen.c",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    alone = tmp_path / "alone.cpp"
    alone.write_text('#include "dtv_screen.h"\n')
    built = subprocess.run(
        [tool("CXX", "clang++"), "-std=c++17", "-fsyntax-only", *STRICT, f"-I{KEXT}", alone],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr


def test_the_decisions_of_the_screen(tmp_path: Path) -> None:
    """Scenarios, a random walk and the arithmetic, under the sanitizers."""
    binary = tmp_path / "dtv_screen_host"
    sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    sources = [HOST_SOURCE, KEXT / "dtv_screen.c", KEXT / "dtv_modes.c"]
    built = subprocess.run(
        [tool("CC", "cc"), "-std=gnu11", "-g", "-O1", *STRICT, *sanitize, f"-I{KEXT}", *sources]
        + ["-o", binary],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([binary], capture_output=True, text=True, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    match = re.search(r"(\d+) checks, 0 failed", ran.stdout)
    assert match is not None and int(match.group(1)) >= 100_000, ran.stdout


def test_both_displays_say_the_same_of_apple_s_class() -> None:
    """The offsets, the mangled names and the kernel's calls of the first display."""
    first, second = constants(plain(FIRST)), constants(plain(APPLE))
    ours = {name for name in second if name.startswith("kFB_Power")}
    assert len(ours) == 5 and not ours & set(first)
    shared = set(second) - ours
    assert len(shared) >= 18
    assert {name: second[name] for name in shared} == {name: first[name] for name in shared}

    names = set(re.findall(r'"(__ZN\w+)"', plain(APPLE)))
    assert len(names) == 6 and names <= set(re.findall(r'"(__ZN\w+)"', plain(FIRST)))
    for call in ("dtv_v3d_wait_surface", "dtv_v3d_present_target", "dtv_v3d_present_to"):
        declared = re.search(rf"int {call}\(.*?\);", plain(APPLE))
        assert declared is not None and declared.group(0) in plain(FIRST), call


def test_both_displays_answer_alike() -> None:
    """The slots whose body is their answer: all of the first display's, with its values."""
    first = dict(
        re.findall(r'DTV_LOCAL_SLOT_RET\((\d+), "\w+", (.*?)\);', plain(FIRST).split("#undef")[0])
    )
    first |= dict.fromkeys(re.findall(r'DTV_LOCAL_SLOT_IMPL\((\d+), "\w+"\)', plain(FIRST)), "0")
    same = {"DTV_APD_RET": "DTV_SCREEN_THIS", "DTV_UNSUPPORTED": "DTV_SCREEN_UNSUPPORTED"}
    same["dtv_iomfb_default_current_absolute_time()"] = "dtv_screen_absolute_time()"
    same["(uint64_t)(uintptr_t)this + 0x1498"] = "DTV_SCREEN_THIS + 0x1498"
    answers = dict(
        re.findall(r"DTV_SCREEN_ANSWER\((\d+), (.*?)\)(?= DTV_| private)", plain(SCREEN_H))
    )
    slots = set(re.findall(r"DTV_SCREEN_SLOT\((\d+)\)", plain(SCREEN_H)))
    assert len(first) == 85
    assert set(first) <= set(answers) | slots
    for slot in sorted(set(first) & set(answers) - {"369"}):
        assert answers[slot] == same.get(first[slot], first[slot]), slot
    # The number a program tells two framebuffers apart by.
    assert (first["369"], answers["369"]) == ("0x11", "0x12")


def test_the_screen_is_matched_on_its_own_and_checked() -> None:
    """A personality for the service and none for its framebuffer, which it makes itself; both
    vtables compared at the build; an identity that is not the first display's."""
    info = plistlib.loads((KEXT / "Info.plist").read_bytes())
    classes = [item["IOClass"] for item in info["IOKitPersonalities"].values()]
    assert classes.count("DtvScreen") == 1 and "DtvScreenFramebuffer" not in classes
    assert info["IOKitPersonalities"]["DtvScreen"]["IOProviderClass"] == "IOResources"
    build = (ROOT / "scripts" / "build-kext.sh").read_text()
    assert "DtvScreenFramebuffer:IOMobileFramebufferLegacy" in build
    assert "DtvScreen:IOService" in build
    uuid = re.compile(r'"([0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12})"')
    ours = set(uuid.findall((KEXT / "DtvScreenFramebuffer.cpp").read_text()))
    assert len(ours) == 1 and not ours & set(uuid.findall(FIRST.read_text()))
