"""The program that answers launchd's mount boot tasks (tools/init/shim_mount.c)."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

TOOLS_INIT = Path(__file__).resolve().parent.parent / "tools" / "init"
PROGRAM = TOOLS_INIT / "dtv-shim-mount"

needs_xcode = pytest.mark.skipif(
    shutil.which("xcrun") is None or shutil.which("codesign") is None,
    reason="the program is built with Xcode's clang and signed with codesign",
)


@needs_xcode
def test_the_built_program_is_apple_s_mount_by_its_identifier_and_signature_alone() -> None:
    """launchd stops the machine on a boot task whose identifier is not Apple's.

    What makes it ours stays plain: an ad hoc signature, no team.
    """
    build = subprocess.run(
        ["make", "-C", str(TOOLS_INIT), "shim"], capture_output=True, text=True, check=False
    )
    assert build.returncode == 0, build.stderr

    info = subprocess.run(
        ["codesign", "-dv", str(PROGRAM)], capture_output=True, text=True, check=False
    )
    assert info.returncode == 0, info.stderr
    assert "Identifier=com.apple.mount\n" in info.stderr
    assert "Signature=adhoc\n" in info.stderr
    assert "TeamIdentifier=not set\n" in info.stderr
