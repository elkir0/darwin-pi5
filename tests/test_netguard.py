"""The network guard of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_netguard.c`` and ``dtv_netguard.h`` are the network guard: one
pure function of a frame, ``dtv_netguard_allows()``, which the network drivers (Ethernet,
Wi-Fi) call to keep macOS on the local network — AGENTS.md's rule that nothing the image
runs talks to an Apple server.  No state, no allocation, no kernel header, no ops; the
verdict of each frame is an ``enum dtv_netguard_verdict`` for the drivers' counters.

This test builds the core unchanged with ``tests/netguard_host.c`` under AddressSanitizer
and UndefinedBehaviorSanitizer.  The host harness is strict about the frame, which is the
guard's whole input: every directed frame (one per rule of the brief, in and out, with
and without the 802.1Q tag, the first and last address of each prefix and the address
just outside on both sides) is also cut at every length from 0 to its end, each cut in a
buffer malloc'd to the exact size so a read past the end is an ASan error, and compared
at every cut with a second, deliberately naive implementation of the same rules written
in the harness.  A million random frames from a fixed seed compare the two as well, and
the passing cuts of every frame must form a suffix of its lengths.

The core must also compile alone, strictly, as C11, and stay pure: no allocation, no
kernel header, no logging, no mutable state, no floating point.
"""

from __future__ import annotations

import importlib.util
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_netguard.c"
CORE_H = KEXT / "dtv_netguard.h"
ETH_ARG_H = KEXT / "DtvEthArg.h"
RELAY_PY = ROOT / "hil_tools" / "relay" / "webrelay.py"
HOST_SOURCE = ROOT / "tests" / "netguard_host.c"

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

# The scenarios tests/netguard_host.c runs: a test fails when one is missing.
EXPECTED_SCENARIOS = [
    "test_guard_off_passes_everything",
    "test_too_short_is_refused",
    "test_8023_and_llc_are_refused",
    "test_one_8021q_tag_allowed",
    "test_eapol_passes_when_whole",
    "test_arp_passes_when_whole",
    "test_ipv4_private_and_link_local_prefixes",
    "test_ipv4_multicast_and_broadcast",
    "test_ipv4_loopback_shared_and_global_refused",
    "test_ipv4_unspecified_is_dhcp_only",
    "test_ipv4_header_checked_against_the_frame",
    "test_ipv4_options_and_icmp_inner_ignored",
    "test_ipv4_fragments_judged_by_addresses",
    "test_ipv4_tunnels_refused",
    "test_ipv6_local_prefixes",
    "test_ipv6_global_and_mapped_refused",
    "test_ipv6_unspecified_is_nd_and_mld_only",
    "test_ipv6_header_checked_against_the_frame",
    "test_ipv6_tunnels_refused",
    "test_ipv6_ula_and_link_local_look_inside_at_nothing",
    "test_other_ethertypes_refused",
    "test_verdicts_and_reasons",
    "test_web_ipv4_global_and_apple",
    "test_web_ipv6_global_and_apple",
    "test_web_dns_and_ports",
    "test_web_dns_fuzz_20000",
    "sweep_all",
    "test_million_random_frames",
]

# Checks the suite runs today: it may only grow.  The million random frames alone
# contribute three million; the directed frames and their cuts add the rest.
MIN_CHECKS = 3_000_000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def stripped(text: str) -> str:
    """The code of a C source, without its comments."""
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//.*", "", code)


def test_netguard_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_netguard.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_netguard.h"\nint dtv_netguard_include_check(void) { return 0; }\n')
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


def test_netguard_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    code = stripped(CORE_C.read_text() + CORE_H.read_text())
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_netguard_core_is_pure() -> None:
    """No allocation, no kernel header, no logging, no mutable state: a pure function."""
    code = stripped(CORE_C.read_text())
    for forbidden in (
        "malloc",
        "calloc",
        "realloc",
        "free",
        "IOLog",
        "printf",
        "volatile",
        "asm",
        "__asm",
    ):
        assert not re.search(rf"\b{forbidden}\b", code), forbidden
    for path in (CORE_C, CORE_H):
        for line in path.read_text().splitlines():
            if line.startswith("#include"):
                assert line in ('#include "dtv_netguard.h"', "#include <stdint.h>"), line
    # every file-scope static is a function or a const table: the guard has no state
    for line in code.splitlines():
        if re.match(r"^static\b", line):
            head = line.split("=", 1)[0]
            assert "(" in head or "const" in head, line


def test_netguard_header_documents_the_blind_spots() -> None:
    """The header says what the guard cannot see, as the brief asks."""
    text = CORE_H.read_text()
    for phrase in ("proxy", "VPN", "DNS", "DNS over HTTPS", "development guard", "not a firewall"):
        assert phrase in text, phrase


def test_apple_domain_lists_match_webrelay() -> None:
    """dtv_netguard.c and webrelay.py share the exact same Apple domain and TLD lists."""
    spec = importlib.util.spec_from_file_location("webrelay_check", RELAY_PY)
    assert spec is not None and spec.loader is not None
    webrelay = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(webrelay)

    text = stripped(CORE_C.read_text())

    def extract_array(name: str) -> tuple[str, ...]:
        m = re.search(rf"\b{name}\s*\[\]\s*=\s*\{{(.*?)\}};", text, flags=re.S)
        assert m is not None, f"missing array {name} in {CORE_C}"
        return tuple(re.findall(r'"([^"]+)"', m.group(1)))

    assert extract_array("kAppleNames") == webrelay.APPLE_NAMES
    assert extract_array("kAppleTlds") == webrelay.APPLE_TLDS


def test_dtv_netguard_mode_boot_arg_parser(tmp_path: Path) -> None:
    """DtvEthArg.h parses dtvnet_open=0|1|2 strictly and maps anything else to 0."""
    cc = compiler()
    # Stub minimal IOKit/pexpert headers so DtvEthArg.h compiles and runs on the host.
    (tmp_path / "IOKit").mkdir()
    (tmp_path / "IOKit" / "IOLib.h").write_text("#pragma once\n")
    (tmp_path / "pexpert").mkdir()
    (tmp_path / "pexpert" / "pexpert.h").write_text(
        "#pragma once\n"
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "bool PE_parse_boot_arg_str(const char *arg_string, void *arg_ptr, int max_len);\n"
    )
    harness = tmp_path / "arg_test.c"
    harness.write_text(
        "#include <assert.h>\n"
        "#include <stdbool.h>\n"
        "#include <string.h>\n"
        "#include <pexpert/pexpert.h>\n"
        "static const char *g_arg = NULL;\n"
        "bool PE_parse_boot_arg_str(const char *name, void *out, int max_len) {\n"
        '    if (strcmp(name, "dtvnet_open") != 0 || g_arg == NULL) return false;\n'
        "    strncpy((char *)out, g_arg, (size_t)max_len - 1u);\n"
        "    ((char *)out)[max_len - 1] = '\\0';\n"
        "    return true;\n"
        "}\n"
        '#include "DtvEthArg.h"\n'
        "int main(void) {\n"
        "    g_arg = NULL;  assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n"
        '    g_arg = "0";   assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "1";   assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_OPEN);\n'
        '    g_arg = "2";   assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_WEB);\n'
        '    g_arg = "3";   assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "-1";  assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "1x";  assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "02";  assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "";    assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        '    g_arg = "web"; assert(dtvNetGuardMode() == DTV_NETGUARD_MODE_LOCAL);\n'
        "    return 0;\n"
        "}\n"
    )
    binary = tmp_path / "arg_test"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{tmp_path}",
            f"-I{KEXT}",
            str(harness),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    assert ran.returncode == 0, ran.stderr.decode(errors="replace")


def test_netguard_host(tmp_path: Path) -> None:
    """The whole suite over the frames, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "netguard_host"
    built = subprocess.run(
        [*([cc] + BUILD_FLAGS), f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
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


def test_netguard_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name
