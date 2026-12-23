"""Which part of a surface the GPU's jobs wrote, as the kernel keeps it, on the host.

``iokit/Kernel/arm/dtv_v3d_damage.h`` (boot argument ``dtvfbdamage`` of the macOS route) is taken
out of the patches as ``tests/test_dtv_v3d.py`` takes the hardware core (``DTV_V3D_PATCHES`` names
more directories), and built unchanged with ``tests/dtv_v3d_damage_host.c`` under the sanitizers:
its rules, then random jobs on small surfaces compared with the texels they wrote.  How the
driver calls it is in ``tests/test_dtv_v3d_driver.py``.
"""

import re
import subprocess
from pathlib import Path

import pytest
from test_dtv_v3d import KERNEL_WFLAGS, compiler, file_of_patches, is_clang

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "dtv_v3d_damage_host.c"
ABI = ROOT / "tools" / "gpu" / "dtvdrm" / "dtv_v3d_abi.h"
ARM = "iokit/Kernel/arm"

# Each must be caught by the host: what is replaced in the header, and by what.
MUTANTS = {
    "a job that says nothing is trusted": ("if (!said) {", "if (!said && false) {"),
    "a wrong stride is trusted": ("c->stride != image->stride ||", ""),
    "a wrong offset is trusted": ("c->offset != image->offset", "false"),
    "the last job alone": ("all->x0 = r.x0 < all->x0 ? r.x0 : all->x0;", "all->x0 = r.x0;"),
    "the first question answered nothing": ("f->damage.known = 0u;\n\t}\n\t*out", "}\n\t*out"),
    "a BO that goes is kept": ("f->page = 0u;", "(void)f;"),
    "what is taken stays": ("f->damage.rect = nothing.rect;", ""),
    "a texel written in part is left out": (" + (c->x1 % 4u != 0u)", ""),
    "a rectangle out of the surface": ("r.y1 = r.y1 < image->height ? r.y1 : image->height;", ""),
}


def header(directory: Path) -> str:
    content = file_of_patches(directory, f"{ARM}/dtv_v3d_damage.h")
    if content is None:
        pytest.skip("no patch adds dtv_v3d_damage.h")
    abi = file_of_patches(directory, f"{ARM}/dtv_v3d_abi.h")
    assert abi == ABI.read_bytes()
    (directory / "dtv_v3d_abi.h").write_bytes(abi)
    return content.decode()


def host(directory: Path, content: str) -> subprocess.CompletedProcess[str]:
    (directory / "dtv_v3d_damage.h").write_text(content)
    binary = directory / "dtv_v3d_damage_host"
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", f"-I{directory}"]
    flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    subprocess.run([compiler(), *flags, str(HOST_SOURCE), "-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, check=False, text=True)


def test_damage(tmp_path: Path) -> None:
    content = header(tmp_path)
    ran = host(tmp_path, content)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = ran.stdout.splitlines()
    assert lines[:-1] == ["test_followed", "test_seeds", "test_random"]
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None and int(match.group(1)) >= 1_000_000, lines[-1]
    if is_clang(compiler()):
        # The header alone with the kernel's warning flags, every function used by nobody.
        alone = tmp_path / "alone.c"
        alone.write_text('#include "dtv_v3d_damage.h"\n')
        subprocess.run([compiler(), *KERNEL_WFLAGS, "-fsyntax-only", str(alone)], check=True)


@pytest.mark.parametrize("name", MUTANTS)
def test_the_host_sees(tmp_path: Path, name: str) -> None:
    content = header(tmp_path)
    old, new = MUTANTS[name]
    assert content.count(old) == 1
    ran = host(tmp_path, content.replace(old, new))
    assert ran.returncode != 0 and "FAIL" in ran.stdout


def plain(text: str) -> str:
    """C without its comments, and one space for any."""
    return " ".join(re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL).split())


def test_the_framebuffer_declares_the_kernel_s(tmp_path: Path) -> None:
    """DtvMobileFramebuffer.cpp has no header of the kernel's for them: the same text."""
    damage = plain(header(tmp_path))
    kernel_h = file_of_patches(tmp_path, f"{ARM}/dtv_v3d_kernel.h")
    assert kernel_h is not None
    kernel = plain(kernel_h.decode())
    kext = plain((ROOT / "kexts/DtvGraphics/DtvMobileFramebuffer.cpp").read_text())
    for name in ("dtv_v3d_rect", "dtv_v3d_damage"):
        found = re.search(rf"struct {name} {{.*?}};", damage)
        assert found is not None and found.group(0) in kext, name
    for name in ("dtv_v3d_take_damage", "dtv_v3d_present_part"):
        found = re.search(rf"int {name}\(.*?\);", kernel)
        assert found is not None and found.group(0) in kext, name
    parts = re.search(r"#define DTV_V3D_PRESENT_PARTS (\d+)u", kernel)
    rects = (ROOT / "kexts/DtvGraphics/dtv_fbdamage.h").read_text()
    assert parts and f"#define DTV_FBDAMAGE_RECTS {parts.group(1)}u" in rects
