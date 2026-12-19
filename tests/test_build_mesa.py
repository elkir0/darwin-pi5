"""``scripts/build-mesa.sh``: its options, and the macOS guest v3d build when it is there.

The option tests read ``--help`` and the parser's refusal, which the script answers before it
looks for meson or Mesa, so they always run.  The artifact tests read
``build/gpu/macos-guest-v3d/`` and skip when it has not been built
(``bash scripts/build-mesa.sh --macos-guest-v3d``), so ``make check`` stays fast.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "build-mesa.sh"
V3D_DIR = ROOT / "build" / "gpu" / "macos-guest-v3d"
V3D_DYLIB = V3D_DIR / "libdtv-air.dylib"
V3D_CLEAR = V3D_DIR / "dtv-v3d-clear"
INSTALL_NAME = "/usr/local/lib/libdtv-air.dylib"
V3D_HINT = "macOS guest v3d build absent; run: bash scripts/build-mesa.sh --macos-guest-v3d"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(SCRIPT), *args], capture_output=True, text=True, check=False, timeout=60
    )


def tool(*argv: str) -> str:
    done = subprocess.run(list(argv), capture_output=True, text=True, check=False, timeout=60)
    assert done.returncode == 0, done.stderr
    return done.stdout


def test_the_script_parses() -> None:
    parsed = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert parsed.returncode == 0, parsed.stderr


def test_help_names_every_target() -> None:
    done = run("--help")
    assert done.returncode == 0
    assert done.stderr == ""
    for option in ("--host", "--host-v3d", "--macos-guest", "--macos-guest-v3d", "--tvos"):
        assert option in done.stdout
    assert "build/gpu/host-v3d/" in done.stdout
    assert "v3d-dryrun" in done.stdout
    assert "build/gpu/macos-guest-v3d/" in done.stdout
    assert "dtv-v3d-clear" in done.stdout
    assert "dtvmetal_software=1" in done.stdout


def test_an_unknown_option_is_refused_with_the_usage() -> None:
    done = run("--macos-guest-v4d")
    assert done.returncode == 2
    assert "unknown option '--macos-guest-v4d'" in done.stderr
    assert "--macos-guest-v3d" in done.stderr


v3d_built = pytest.mark.skipif(not V3D_DYLIB.is_file(), reason=V3D_HINT)


@v3d_built
def test_v3d_library_is_arm64e_with_the_guest_install_name() -> None:
    assert "arm64e" in tool("lipo", "-info", str(V3D_DYLIB))
    assert INSTALL_NAME in tool("otool", "-D", str(V3D_DYLIB))
    build = tool("otool", "-l", str(V3D_DYLIB))
    assert "minos 13.0" in build


@v3d_built
def test_v3d_library_has_v3d_dtvdrm_and_softpipe_and_exports_only_rwa() -> None:
    symbols = tool("nm", str(V3D_DYLIB))
    linked_in = (
        "_v3d_drm_screen_create",
        "_dtvdrm_open",
        "_dtvdrm_close",
        "_softpipe_create_screen",
    )
    for name in linked_in:
        assert f" {name}\n" in symbols, name
    exported = [ln for ln in tool("nm", "-gU", str(V3D_DYLIB)).splitlines() if ln.strip()]
    assert exported
    assert all(" _rwa_" in ln for ln in exported), [ln for ln in exported if " _rwa_" not in ln]
    # the IOKit service dtvdrm opens, and the fallback's line (air_metal.c)
    strings = tool("strings", "-a", str(V3D_DYLIB))
    assert "DtvV3D" in strings
    assert "falling back to softpipe: %s" in strings
    # the V3D stand-ins' line (air_metal.c, standin_say)
    assert "the %s stage of %s binds a stand-in %s at unit %u" in strings


@v3d_built
def test_v3d_clear_tool_is_arm64e() -> None:
    assert V3D_CLEAR.is_file(), V3D_HINT
    assert "arm64e" in tool("lipo", "-info", str(V3D_CLEAR))
    assert "minos 13.0" in tool("otool", "-l", str(V3D_CLEAR))
