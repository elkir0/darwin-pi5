"""float-probe (tools/gpu/metal/tests/float_probe.m) checked on the host.

The probe itself runs on the board against DtvMetalDevice (or on a Mac against Apple's GPU);
no Metal program runs here, and the probe is only ever run with `--source`, which prints its
shader and exits before any Metal call. What the host proves: scripts/build-metal-macos.sh
builds float-probe and lists it among its products; the probe compiles with -Wall -Wextra
-Werror both under the build's -fno-objc-arc and under a -fobjc-arc syntax check; `--source`
prints a shader whose switch cases match the entry table one for one (the compute switch leaves
out the fragment-only rows); and that shader compiles offline with the metal compiler the build
script uses, with -ffast-math and with -fno-fast-math. tools/gpu/metal/README.md lists the probe
in its table of files.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

METAL_DIR = ak.ROOT / "tools" / "gpu" / "metal"
PROBE_SRC = METAL_DIR / "tests" / "float_probe.m"
BUILD_SCRIPT = ak.ROOT / "scripts" / "build-metal-macos.sh"
README = METAL_DIR / "README.md"

pytestmark = pytest.mark.skipif(
    platform.system() != "Darwin" or platform.machine() != "arm64" or shutil.which("xcrun") is None,
    reason="Metal of an arm64 Mac, and xcrun",
)


def run(*args: object) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(a) for a in args], capture_output=True, text=True, errors="replace", check=False
    )


def xcrun(*args: str) -> str:
    done = run("xcrun", "--sdk", "macosx", *args)
    assert done.returncode == 0, done.stderr
    return done.stdout.strip()


def metal_compiler() -> str:
    """The metal binary the build script uses: the one beside metallib when it is there."""
    sibling = Path(xcrun("-f", "metallib")).parent / "metal"
    return str(sibling) if sibling.is_file() else xcrun("-f", "metal")


@pytest.fixture(scope="module")
def probe(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """float-probe built with the build script's flags (arm64 slice, -fno-objc-arc)."""
    ak.require_metal()
    out = tmp_path_factory.mktemp("float_probe") / "float-probe"
    done = run(
        xcrun("-f", "clang"),
        "-isysroot",
        xcrun("--show-sdk-path"),
        "-target",
        "arm64-apple-macos13.0",
        "-fno-objc-arc",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-lobjc",
        PROBE_SRC,
        "-o",
        out,
    )
    assert done.returncode == 0, done.stderr
    return out


def test_build_script_builds_and_lists_float_probe() -> None:
    script = BUILD_SCRIPT.read_text()
    assert "tests/float_probe.m" in script
    assert 'FLOAT_PROBE_BIN="$OUT_DIR/float-probe"' in script
    assert "$FLOAT_PROBE_BIN" in script.split("==> Produced:")[1]


def test_readme_lists_float_probe() -> None:
    readme = README.read_text()
    assert "`tests/float_probe.m`" in readme
    assert "`float-probe`" in readme


def test_probe_compiles_under_both_arc_modes(probe: Path) -> None:
    """The build uses -fno-objc-arc; the acceptance syntax check uses -fobjc-arc."""
    done = run(
        "xcrun",
        "--sdk",
        "macosx",
        "clang",
        "-fobjc-arc",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsyntax-only",
        PROBE_SRC,
    )
    assert done.returncode == 0, done.stderr


def test_source_matches_the_table_and_compiles_offline(probe: Path, tmp_path: Path) -> None:
    done = run(probe, "--source")
    assert done.returncode == 0, done.stderr
    source = done.stdout
    for name in ("k_probe_f", "k_probe_h", "f_probe_f", "f_probe_h", "v_full", "f_vals", "f_opaq"):
        assert name in source
    text = PROBE_SRC.read_text()
    rows = len(re.findall(r"X\(\d+,", text))
    frag_only = len(re.findall(r", FRAG\)", text))
    cases = len(re.findall(r"case \d+:", source))
    assert rows > 0
    assert cases == 2 * rows - frag_only  # the compute switch leaves out the FRAG rows
    metal = tmp_path / "float.metal"
    metal.write_text(source)
    sdk = xcrun("--show-sdk-path")
    for flag in ("-ffast-math", "-fno-fast-math"):
        done = run(
            metal_compiler(),
            "-isysroot",
            sdk,
            "-std=metal3.0",
            "-mmacosx-version-min=13.0",
            "-c",
            metal,
            "-o",
            tmp_path / f"float{flag}.air",
            flag,
        )
        assert done.returncode == 0, done.stderr
