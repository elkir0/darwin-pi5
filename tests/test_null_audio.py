"""Host build and runtime verification for tools/audio/null (DtvNullAudio.driver).

The harness (tests/null_audio_host.c) loads the host-arch bundle in-process with dlopen and
drives the choice monitor of tools/audio/common/dtv_audio_choice.c over a fake platform: both
published states, the change between them, a hide while IO runs (the device must stay listed
until the host's StopIO and PerformDeviceConfigurationChange), the bounded re-checks, and a
refused read.  Nothing is installed and no coreaudiod is talked to.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
BUILD_SCRIPT = ROOT / "tools" / "audio" / "null" / "build.sh"
HARNESS_SRC = ROOT / "tests" / "null_audio_host.c"
COMMON_DIR = ROOT / "tools" / "audio" / "common"
ARM64E_BUNDLE = ROOT / "build" / "audio" / "DtvNullAudio.driver"
HOST_BUNDLE = ROOT / "build" / "audio-host" / "DtvNullAudio.driver"

pytestmark = pytest.mark.skipif(
    sys.platform != "darwin" or shutil.which("xcrun") is None,
    reason="macOS with Xcode command line tools required",
)


def _run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, f"{cmd} failed:\n{proc.stdout}\n{proc.stderr}"
    return proc


def test_null_audio_build_and_host_harness(tmp_path: Path) -> None:
    """Build arm64e and host-arch bundles, validate Info.plist/symbols, and run the harness."""
    arm64e_build = _run(["bash", str(BUILD_SCRIPT)])
    assert "ARCHS=arm64e" in arm64e_build.stdout, arm64e_build.stdout

    plist = ARM64E_BUNDLE / "Contents" / "Info.plist"
    _run(["plutil", "-lint", "-s", str(plist)])

    arm64e_bin = ARM64E_BUNDLE / "Contents" / "MacOS" / "DtvNullAudio"
    nm = _run(["nm", "-gU", str(arm64e_bin)])
    exports = nm.stdout.splitlines()
    assert any(line.endswith(" _DtvNullAudio_Create") for line in exports), nm.stdout

    _run(["bash", str(BUILD_SCRIPT), "--host"])

    sdk = _run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    cc = _run(["xcrun", "-f", "clang"]).stdout.strip()
    harness = tmp_path / "null_audio_host"
    cmd = [
        cc,
        "-isysroot",
        sdk,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{COMMON_DIR}",
        str(HARNESS_SRC),
        "-framework",
        "CoreFoundation",
        "-o",
        str(harness),
    ]
    _run(cmd)

    host_bin = HOST_BUNDLE / "Contents" / "MacOS" / "DtvNullAudio"
    ran = _run([str(harness), str(host_bin)])
    lines = ran.stdout.splitlines()
    for expected in (
        "ok dlopen",
        "ok factory",
        "ok initialize",
        "ok timers 1,2,5,10,30",
        "ok lists published at start",
        "ok device_name=Raspberry Pi Null Audio",
        "ok device_uid=org.darwin-pi5.audio.null:output",
        "ok nominal_rate=48000",
        "ok stream_format channels=2 bits=32 rate=48000",
        "ok clock ",
        "ok io_stop",
        "ok hide requested while IO runs",
        "ok lists published while IO runs",
        "ok still published after StopIO",
        "ok hidden after perform",
        "ok lists hidden after perform",
        "ok start_io refused when hidden",
        "ok published on re-check",
        "ok bounded re-checks",
        "ok hidden at once when idle",
        "ok refusal fails safe",
    ):
        assert any(line.startswith(expected) for line in lines), (expected, lines)
