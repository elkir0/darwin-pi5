"""The HDMI audio core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_hdmiaudio.c`` and ``dtv_hdmiaudio.h`` are the core of ``DtvHdmiAudio``:
the BCM2712's HDMI audio out -- the MAI block, the audio InfoFrame in packet-RAM slot 4, N/CTS,
and DMA40 channel 10 in a self-looping ring -- after Pectin ``drivers/audio/`` (MIT, commit
``3c57ff2``), rewritten as plain C.  The core reaches the board only through
``struct dtv_hdmiaudio_ops``; this test builds it unchanged with ``tests/dtv_hdmiaudio_host.c``
under AddressSanitizer and UndefinedBehaviorSanitizer, over a fake of both ports' blocks, the
shared DVP clock and the shared DMA channel.

The fake is strict: it fails the test on a read or write outside a block or unaligned, on a
block that is not present, and on a log that grows past what a boot may carry; it models the
packet slot's status bit following the config bit only after a configurable number of reads
(never, to test the bounded waits), and a DMA channel that goes active, and resets, only when
the fake allows.  The scenarios cover the TMDS derivation and every refusal of it, the rate
table and the DREQ, the CTS table of the study and its rounding, the IEC 60958 subframe
(preambles, channel-status bits, even parity, cross-checked against a naive implementation over
every frame of the ring), the InfoFrame words, the DMA control block and every refusal of it,
the position, the probe (both ports logged, the port picked, nothing written), the start
sequence's writes in order with their values on both ports and both HVS revisions, the stop
restoring the firmware's words and the gate, every refusal writing nothing, a DMA that never
goes active (bounded, and undone), a slot that never idles, an InfoFrame that never starts, a
busy MAI, a stuck DMA, the config refusals, the feed mode (dtvhdmiaudio=3: the same start
sequence but the two DMA-arm writes missing, the channel never touched, and a stop with no DMA
halt), and the shared ring of dtv_hdmiaudio_ring.h (the header and its refusals, empty, full
without an overrun, the wrap, the free-running indices across the 2^32 wrap, corrupt indices,
and the plug-in's float-to-int16 clamp).

The core must also compile alone, strictly, as C11, and reach the board through its ops only.
"""

from __future__ import annotations

import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_hdmiaudio.c"
CORE_H = KEXT / "dtv_hdmiaudio.h"
SHELL_CPP = KEXT / "DtvHdmiAudio.cpp"
HOST_SOURCE = ROOT / "tests" / "dtv_hdmiaudio_host.c"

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

# The scenarios tests/dtv_hdmiaudio_host.c runs: a test fails when one is missing, so the suite
# cannot quietly lose one.
EXPECTED_SCENARIOS = [
    "test_tmds_hz",
    "test_rate_table_and_dreq",
    "test_cts",
    "test_subframe",
    "test_info_frame",
    "test_dma_cb",
    "test_dma_feed",
    "test_position",
    "test_probe",
    "test_start_sequence",
    "test_start_port0_hvs53",
    "test_stop_restores",
    "test_refusals_write_nothing",
    "test_dma_never_active",
    "test_slot_never_idle",
    "test_infoframe_never_starts",
    "test_mai_busy",
    "test_dma_stuck",
    "test_config_refused",
    "test_start_feed",
    "test_ring",
]

# Checks the suite runs today: it may only grow.
MIN_CHECKS = 1327664


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_hdmiaudio_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_hdmiaudio.o"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-c", str(CORE_C), "-o", str(obj)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text(
        '#include "dtv_hdmiaudio.h"\nint dtv_hdmiaudio_include_check(void) { return 0; }\n'
    )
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


def test_hdmiaudio_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_hdmiaudio_host(tmp_path: Path) -> None:
    """The whole suite over the fake blocks, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_hdmiaudio_host"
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


def test_hdmiaudio_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_hdmiaudio_ops_are_all_used() -> None:
    """The core reaches the board through the ops only: no register, clock or log of its own."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in ("volatile", "asm", "__asm", "mmio", "IOLog", "printf", "msleep", "delay("):
        assert forbidden not in code, forbidden


def test_hdmiaudio_credit_and_wiring() -> None:
    """The Pectin credit, the licence row, the plist personality and the class list are there."""
    head = CORE_C.read_text()[:600]
    credit = (
        "HDMI audio after Pectin drivers/audio/ (MIT, Copyright (c) 2026 pectin contributors, "
        "commit 3c57ff2)"
    )
    assert credit in head
    licenses = (ROOT / "THIRD_PARTY_LICENSES.md").read_text()
    pectin_row = next(line for line in licenses.splitlines() if line.startswith("| [Cosmo/pectin]"))
    assert "dtv_hdmiaudio.c" in pectin_row
    plist = (KEXT / "Info.plist").read_text()
    assert "<string>DtvHdmiAudio</string>" in plist
    assert "<string>DtvHdmiAudioUserClient</string>" in plist
    build = (ROOT / "scripts" / "build-kext.sh").read_text()
    assert "DtvHdmiAudio:IOService" in build
    assert "DtvHdmiAudioUserClient:IOUserClient" in build
    assert SHELL_CPP.exists()
    assert (KEXT / "dtv_hdmiaudio_ring.h").exists()
    readme = (ROOT / "kexts" / "README.md").read_text()
    assert "`DtvHdmiAudio`" in readme


def test_the_plug_in_names_the_user_client_it_opens() -> None:
    """Core Audio's host refuses a custom user client the plug-in's Info.plist does not name
    (CoreAudio/AudioServerPlugIn.h), and the kext must publish that very class."""
    plug_in = plistlib.loads((ROOT / "tools/audio/hdmi/Info.plist").read_bytes())
    kext = plistlib.loads((KEXT / "Info.plist").read_bytes())
    client = kext["IOKitPersonalities"]["DtvHdmiAudio"]["IOUserClientClass"]
    assert plug_in["AudioServerPlugIn_IOKitUserClients"] == [client]
    assert f"OSDefineMetaClassAndStructors({client}, IOUserClient)" in SHELL_CPP.read_text()


def test_hdmi_plug_in_host(tmp_path: Path) -> None:
    """The plug-in bundle loaded in-process over a fake platform (tests/hdmi_audio_host.c):
    both published states, the change between them, the trust rule when no EDID property
    exists, a refused read, and a hide while IO runs -- the device must stay listed until the
    host's StopIO and PerformDeviceConfigurationChange.  Headless; nothing is installed and no
    coreaudiod is talked to."""
    if sys.platform != "darwin" or shutil.which("xcrun") is None:
        pytest.skip("macOS with Xcode command line tools required")

    def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=False)
        assert proc.returncode == 0, f"{cmd} failed:\n{proc.stdout}\n{proc.stderr}"
        return proc

    build = ROOT / "tools" / "audio" / "hdmi" / "build.sh"
    arm = run(["bash", str(build)])
    assert "ARCHS=arm64e" in arm.stdout, arm.stdout
    arm64e_bin = (
        ROOT / "build" / "audio" / "DtvHdmiAudio.driver" / "Contents" / "MacOS" / "DtvHdmiAudio"
    )
    nm = run(["nm", "-gU", str(arm64e_bin)])
    assert any(line.endswith(" _DtvHdmiAudio_Create") for line in nm.stdout.splitlines()), nm.stdout

    run(["bash", str(build), "--host"])
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    cc = run(["xcrun", "-f", "clang"]).stdout.strip()
    harness = tmp_path / "hdmi_audio_host"
    run(
        [
            cc,
            "-isysroot",
            sdk,
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{ROOT / 'tools' / 'audio' / 'common'}",
            str(ROOT / "tests" / "hdmi_audio_host.c"),
            "-framework",
            "CoreFoundation",
            "-o",
            str(harness),
        ]
    )
    host_bin = (
        ROOT
        / "build"
        / "audio-host"
        / "DtvHdmiAudio.driver"
        / "Contents"
        / "MacOS"
        / "DtvHdmiAudio"
    )
    ran = run([str(harness), str(host_bin)])
    lines = ran.stdout.splitlines()
    for expected in (
        "ok dlopen",
        "ok factory",
        "ok initialize",
        "ok timers 1,2,5,10,30",
        "ok lists hidden at start, no service",
        "ok published when the service appears",
        "ok lists published service appeared",
        "ok device_name=Raspberry Pi HDMI",
        "ok device_uid=org.darwin-pi5.audio.hdmi:output",
        "ok nominal_rate=48000",
        "ok hidden when the sink takes no sound",
        "ok published on re-check",
        "ok bounded re-checks",
        "ok hide requested while IO runs",
        "ok lists published while IO runs",
        "ok still published after StopIO",
        "ok hidden after perform",
        "ok lists hidden after perform",
        "ok start_io refused when hidden",
        "ok published on trust when no EDID property",
        "ok refusal fails safe",
    ):
        assert any(line.startswith(expected) for line in lines), (expected, lines)
