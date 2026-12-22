"""What an OpenGL context attached to a window draws into, without a window.

``tools/gpu/metal/gldrawable.m`` answers ``-[MTLDevice newGLDrawable]`` for macOS's OpenGL
over Metal (``dtvgl=1``) and shows a layer-backed view's frames when the kernel has no
surface client (study: ``docs/research/2026-12-21-gl-drawable.md``).

``tests/gldrawable_host.m`` includes that file and stands in, in its own process, for the
window server's questions, CoreAnimation's image queue, AppKit's surface and OpenGL's
callbacks. It checks the methods, the sizes, the lifetimes, a resize while a frame is on
the screen, every pixel of twelve frames, the pace, and the decoder that finds
libGFXShared's callbacks.

No test here opens a window or reaches WindowServer, and none may: an experiment that bound
a surface in a way of our own crashed the Mac's WindowServer and ended the login session.
``sandbox-exec`` refuses WindowServer's services to the program, and the program refuses to
run without that. What only a screen can show is tried on the board.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import platform
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "gldrawable_host.m"
METAL_DIR = ROOT / "tools" / "gpu" / "metal"
SANDBOX = (
    "(version 1)(allow default)(deny mach-lookup"
    ' (global-name-regex #"[Ww]indow[Ss]erver")'
    ' (global-name-regex #"CARenderServer")'
    ' (global-name-regex #"CoreDisplay"))'
)

pytestmark = [
    pytest.mark.skipif(
        platform.system() != "Darwin" or platform.machine() != "arm64",
        reason="Objective-C, Metal and IOSurface of an arm64 Mac",
    ),
    pytest.mark.skipif(
        shutil.which("xcrun") is None or shutil.which("sandbox-exec") is None,
        reason="needs Xcode's clang and sandbox-exec",
    ),
]


def run(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        args, capture_output=True, text=True, errors="replace", timeout=120, check=False
    )


@pytest.fixture(scope="module")
def host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    clang = run(["xcrun", "--sdk", "macosx", "-f", "clang"]).stdout.strip()
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    out = tmp_path_factory.mktemp("gldrawable") / "gldrawable_host"
    flags = ["-isysroot", sdk, "-fno-objc-arc", "-O1", "-g", "-Wall", "-Wextra", "-Werror"]
    frameworks = ["-framework", "Foundation", "-framework", "Metal", "-framework", "IOSurface"]
    done = run(
        [clang, *flags, "-I", str(METAL_DIR), *frameworks, "-lobjc", str(HOST_SOURCE)]
        + ["-o", str(out)]
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return out


@pytest.mark.parametrize("copies", ["cpu", "gpu"])
def test_drawable_without_a_window(host: Path, copies: str) -> None:
    done = run(["sandbox-exec", "-p", SANDBOX, str(host), copies])
    if done.returncode == 3:
        pytest.skip("no Metal device")
    assert done.returncode == 0, done.stdout + done.stderr
    assert "failures 0" in done.stdout


def test_program_refuses_to_run_outside_the_sandbox(host: Path) -> None:
    done = run([str(host), "cpu"])
    assert done.returncode == 4, done.stdout + done.stderr
    assert "nothing is run" in done.stdout


def test_no_window_and_no_binding_of_ours() -> None:
    """The call that crashed WindowServer stays out of the plug-in and of its test."""
    for source in (HOST_SOURCE, METAL_DIR / "gldrawable.m"):
        text = source.read_text()
        for name in ('"SLSBindSurface"', "contextWithCGSConnection", "NSWindow ", "NSApplication"):
            assert name not in text, f"{source.name}: {name}"
