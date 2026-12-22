"""What a program may take of the GPU's BOs, compiled and tested on the host.

``iokit/Kernel/arm/dtv_v3d_quota.h`` decides who may create one more BO under the boot arguments
``dtvgpu_reserve`` and ``dtvgpu_mem`` of the macOS route.  It is taken out of the patches as
``tests/test_dtv_v3d.py`` takes the hardware core (``DTV_V3D_PATCHES`` names more directories),
and built unchanged with ``tests/dtv_v3d_quota_host.c`` under the sanitizers: the edges of each
limit, then random sequences compared with a naive model, and the promise of the reserve (the
window server can always hold that many BOs) checked after every step.
"""

import re
import subprocess
from pathlib import Path

import pytest
from test_dtv_v3d import KERNEL_WFLAGS, compiler, file_of_patches, is_clang

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "dtv_v3d_quota_host.c"
HEADER = "iokit/Kernel/arm/dtv_v3d_quota.h"


def test_quota(tmp_path: Path) -> None:
    content = file_of_patches(tmp_path, HEADER)
    if content is None:
        pytest.skip(f"no patch adds {HEADER}")
    (tmp_path / "dtv_v3d_quota.h").write_bytes(content)
    cc = compiler()
    if is_clang(cc):
        # The header alone with the kernel's warning flags, every function used by nobody.
        alone = tmp_path / "alone.c"
        alone.write_text('#include "dtv_v3d_quota.h"\n')
        subprocess.run([cc, *KERNEL_WFLAGS, "-fsyntax-only", str(alone)], check=True)
    binary = tmp_path / "dtv_v3d_quota_host"
    subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{tmp_path}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        check=True,
    )
    ran = subprocess.run([str(binary)], capture_output=True, check=False, text=True)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = ran.stdout.splitlines()
    scenarios = [
        "test_who",
        "test_off",
        "test_reserve",
        "test_memory",
        "test_making",
        "test_random",
    ]
    if b"dtv_v3d_top_add" in content:
        scenarios.append("test_top")  # the clients as the registry shows them
    for scenario in scenarios:
        assert scenario in lines
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None and int(match.group(1)) >= 900_000, lines[-1]


def test_every_slot_emptied_is_uncounted(tmp_path: Path) -> None:
    """The driver itself is not built here: that FREE_BO, the close of a connection and the
    queue's giveBack() give a BO back to its owner's count is read in its source, before each
    slot is cleared."""
    driver = file_of_patches(tmp_path, "iokit/Kernel/arm/DtvV3D.cpp")
    if driver is None or b"dtv_v3d_quota.h" not in driver:
        pytest.skip("no patch counts the BOs of a client")
    parts = driver.split(b"bzero(slot, sizeof(*slot));")
    assert len(parts) == 4
    assert all(b"dtv_v3d_uncount(slot);" in part for part in parts[:-1])
