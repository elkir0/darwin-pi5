"""Display identity selection (``dtvfbident=1``): pure core on the host, plus kext wiring checks.

``kexts/DtvGraphics/dtv_ident.c`` chooses every value ``DtvMobileFramebuffer`` publishes in
``DisplayAttributes`` from a parsed EDID or from today's fixed defaults, in integer arithmetic
with no kernel header.  Built unchanged with ``tests/dtv_ident_host.c`` under AddressSanitizer
and UndefinedBehaviorSanitizer.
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
CORE_C = KEXT / "dtv_ident.c"
CORE_H = KEXT / "dtv_ident.h"
HOST_SOURCE = ROOT / "tests" / "dtv_ident_host.c"
FB_SHELL = KEXT / "DtvMobileFramebuffer.cpp"
EDID_SHELL = KEXT / "DtvEdid.cpp"
EDID_OPS_H = KEXT / "DtvEdidOps.h"
DAILY_PROFILE = ROOT / "configs" / "macos-27" / "profiles" / "daily.conf"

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

EXPECTED_SCENARIOS = [
    "test_defaults_without_dtvfbident",
    "test_p3_edid_full_identity_and_y",
    "test_fbpid_keeps_meaning_with_edid",
    "test_zero_product_serial_missing_name_and_size",
    "test_unusable_chromaticity_falls_back_to_srgb",
    "test_missing_or_refused_edid_keeps_defaults",
    "test_srgb_edid_and_extreme_triangle_y_arithmetic",
]

MIN_CHECKS = 150


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def cxx_compiler() -> str:
    for name in (os.environ.get("CXX"), "clang++", "c++"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C++ compiler: install clang++")


def strip_comments(text: str) -> str:
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def body(code: str, head: str) -> str:
    start = code.index(head)
    return code[start : code.index("\n}\n", start)]


def test_ident_core_compiles_standalone(tmp_path: Path) -> None:
    """Strict C11 on its own, and C/C++ include-only checks for dtv_ident.h."""
    cc = compiler()
    obj = tmp_path / "dtv_ident.o"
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
            str(CORE_C),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")

    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_ident.h"\nint dtv_ident_include_check(void) { return 0; }\n')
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
            str(tmp_path / "include_only.o"),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")

    cxx = cxx_compiler()
    tu_cpp = tmp_path / "include_only.cpp"
    tu_cpp.write_text(
        '#include "DtvEdidOps.h"\n#include "dtv_ident.h"\nint dtv_ident_cxx_check() { return 0; }\n'
    )
    built = subprocess.run(
        [
            cxx,
            "-std=gnu++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{KEXT}",
            "-c",
            str(tu_cpp),
            "-o",
            str(tmp_path / "include_only_cpp.o"),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_ident_core_has_no_floating_point() -> None:
    """No float, double, __int128 or long long in the core: the kext is built without them."""
    code = strip_comments(CORE_C.read_text() + CORE_H.read_text())
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_ident_host(tmp_path: Path) -> None:
    """Run every scenario under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_ident_host"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_ident_host_runs_every_scenario() -> None:
    """Every scenario is called in main(): one cannot be silently dropped."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_framebuffer_wiring_and_profile_default() -> None:
    """dtvfbident=1 is off by default, shares DtvEdid's ops, and is in daily.conf with dtvedid=1."""
    assert EDID_OPS_H.is_file()
    fb = strip_comments(FB_SHELL.read_text())
    edid_cpp = strip_comments(EDID_SHELL.read_text())
    assert '#include "DtvEdidOps.h"' in fb
    assert '#include "DtvEdidOps.h"' in edid_cpp
    assert "dtvEdidOps()" in edid_cpp

    announce = body(fb, "void\ndtvAnnounceDisplayMode(DtvMobileFramebuffer *self)\n{")
    assert '"dtvfbident", &fbident' in announce
    assert "fbident == 1" in announce
    assert "dtv_edid_read(dtvEdidOps()" in announce
    assert "dtv_edid_parse(" in announce
    assert "dtv_ident_choose(" in announce
    assert '"LegacyManufacturerID"' in announce
    assert '"AlphanumericSerialNumber"' in announce
    assert 'attrs->setObject("DefaultWhitePoint"' in announce
    assert "ident.publish_top_white_point" in announce
    assert "ident.has_legacy_manufacturer_id" in announce
    assert "ident.has_alphanumeric_serial" in announce

    daily = DAILY_PROFILE.read_text()
    assert "\ndtvfbident=1 " in daily
    assert "\ndtvedid=1 " in daily
