"""The GPU driver of the kernel, compiled for the host against a fake BCM2712 V3D 7.1 GPU.

``iokit/Kernel/arm/dtv_v3d_hw.c`` and its headers (``dtv_v3d_abi.h``, ``dtv_v3d_drm.h``,
``dtv_v3d_hw.h``) are added to XNU by the repository's patches (starting at 0069).  The clone of
XNU is not in the repository (``scripts/fetch-xnu.sh``).  The tests take the four files out of the
patches, as the series leaves them: for each, the part of every patch that touches it, applied in
order to a temporary directory.  First, the hardware core is built alone with XNU's warning flags
and must compile with no warning.  Second, the kernel copy of ``dtv_v3d_abi.h`` is checked to be
byte-identical to ``tools/gpu/dtvdrm/dtv_v3d_abi.h``.  Third, the core is built unchanged with
``tests/dtv_v3d_host.c``, the fake V3D 7.1 GPU under the sanitizers, which prints one line per
check and last "N checks, F failed".

``DTV_V3D_PATCHES`` names other directories of patches, separated by ``os.pathsep``.
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "dtv_v3d_host.c"
USERSPACE_ABI = ROOT / "tools" / "gpu" / "dtvdrm" / "dtv_v3d_abi.h"
PATCHES = [
    Path(part)
    for part in os.environ.get("DTV_V3D_PATCHES", str(ROOT / "patches")).split(os.pathsep)
    if part
]
# The hardware core of the V3D driver in XNU, headers first and implementation last.
SOURCES = (
    "iokit/Kernel/arm/dtv_v3d_abi.h",
    "iokit/Kernel/arm/dtv_v3d_drm.h",
    "iokit/Kernel/arm/dtv_v3d_hw.h",
    "iokit/Kernel/arm/dtv_v3d_hw.c",
)
# XNU's WARNFLAGS_STD/CWARNFLAGS_STD as read on 2026-12-07.
KERNEL_WFLAGS = [
    "-std=c11",
    "-O1",
    "-g",
    "-Weverything",
    "-Werror",
    "-Wno-poison-system-directories",
    "-Wundef-prefix=TARGET_OS_",
    "-Wundef-prefix=LCK_GRP_USE_ARG",
    "-Wno-pedantic",
    "-Wno-bad-function-cast",
    "-Wno-bitwise-instead-of-logical",
    "-Wno-c++-compat",
    "-Wno-c++98-compat",
    "-Wno-conditional-uninitialized",
    "-Wno-covered-switch-default",
    "-Wno-disabled-macro-expansion",
    "-Wno-documentation-unknown-command",
    "-Wno-extra-semi-stmt",
    "-Wno-format-non-iso",
    "-Wno-language-extension-token",
    "-Wno-missing-variable-declarations",
    "-Wno-packed",
    "-Wno-padded",
    "-Wno-partial-availability",
    "-Wno-reserved-id-macro",
    "-Wno-shift-sign-overflow",
    "-Wno-switch-enum",
    "-Wno-unaligned-access",
    "-Wno-undef",
    "-Wno-unused-macros",
    "-Wno-used-but-marked-unused",
    "-Wno-variadic-macros",
    "-Wno-vla",
    "-Wno-zero-length-array",
    "-Wno-unknown-warning-option",
    "-Wno-anon-enum-enum-conversion",
    "-Wno-error=enum-enum-conversion",
    "-Wno-error=c99-designator",
    "-Wno-error=reorder-init-list",
    "-Wno-error=declaration-after-statement",
    "-Wno-reserved-identifier",
    "-Wno-pre-c11-compat",
    "-Wno-format-signedness",
    "-Wno-cast-function-type-strict",
    "-Wno-incompatible-function-pointer-types-strict",
    "-Wno-missing-designated-field-initializers",
    "-Wno-ms-bitfield-padding",
    "-Wno-suggest-override",
    "-Wno-suggest-destructor-override",
    "-Wno-unnecessary-virtual-specifier",
    "-Wno-unused-but-set-variable",
    "-Wno-switch-default",
    "-Wno-global-constructors",
    "-Wno-single-bit-bitfield-constant-conversion",
    "-Wno-implicit-int-conversion",
    "-Wno-implicit-int-float-conversion",
    "-Wno-null-pointer-subtraction",
    "-Wno-nrvo",
    "-Wno-enum-compare",
    "-Wno-gnu-folding-constant",
    "-Wno-void-pointer-to-enum-cast",
    "-Wno-void-pointer-to-int-cast",
    "-Wno-pointer-to-int-cast",
    "-Wno-tautological-value-range-compare",
    "-Wno-implicit-fallthrough",
    "-Wno-four-char-constants",
    "-Wno-invalid-offsetof",
    "-Wno-unterminated-string-initialization",
    "-Wno-sign-compare",
    "-Wno-sign-conversion",
    "-Wpointer-arith",
    "-Wxnu-typed-allocators",
]


def part_of_patch(patch: Path, path: str) -> bytes | None:
    """The part of ``patch`` that touches ``path``, from its line "diff --git" to the next one.
    None when the patch leaves the file alone."""
    part: list[bytes] = []
    # The lines are bytes: a patch of the series is not valid UTF-8.
    for line in patch.read_bytes().splitlines(keepends=True):
        if line.startswith(b"diff --git "):
            if part:
                break
            if line.rstrip(b"\r\n").endswith(f" b/{path}".encode()):
                part.append(line)
        elif part:
            part.append(line)
    return b"".join(part) if part else None


def all_patches() -> list[Path]:
    """Every patch of the series, in the order of the numbers of their names."""
    return sorted(
        (patch for patches in PATCHES for patch in patches.glob("*.patch")),
        key=lambda patch: (patch.name, str(patch)),
    )


def patches_without_slices() -> list[Path]:
    """The series without the patches that give the core its slices (``dtvgpu_slice``): the core
    as it was before them."""
    return [
        patch
        for patch in all_patches()
        if b"DTV_V3D_CSD_SLICE" not in (part_of_patch(patch, SOURCES[2]) or b"")
    ]


def file_of_patches(directory: Path, path: str, patches: list[Path] | None = None) -> bytes | None:
    """The content of ``path`` as the patches leave it: None when none touches it."""
    # One series across the directories, in the order of the numbers of the patches (their
    # names): a directory of work in progress may sort before patches/ by its path.
    if patches is None:
        patches = all_patches()
    if not patches:
        return None
    if not shutil.which("git"):
        pytest.skip("no git: the parts of the patches are applied with git apply")
    touched = False
    for patch in patches:
        part = part_of_patch(patch, path)
        if part is None:
            continue
        # Outside a repository, git apply changes the files of the directory, as patch does.
        (directory / "part.patch").write_bytes(part)
        applied = subprocess.run(
            ["git", "apply", "--whitespace=nowarn", "part.patch"],
            cwd=directory,
            capture_output=True,
            check=False,
        )
        assert applied.returncode == 0, f"{patch.name}: {applied.stderr.decode(errors='replace')}"
        touched = True
    return (directory / path).read_bytes() if touched else None


def sources(directory: Path, patches: list[Path] | None = None) -> list[Path]:
    """The four files of the V3D hardware core, from the patches, written flat in the directory."""
    files = []
    for path in SOURCES:
        content = file_of_patches(directory, path, patches)
        if content is None:
            pytest.skip(f"no patch of {[str(d) for d in PATCHES]} touches {path}")
        (directory / Path(path).name).write_bytes(content)
        files.append(directory / Path(path).name)
    return files


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def is_clang(cc: str) -> bool:
    version = subprocess.run([cc, "--version"], capture_output=True, check=False)
    output = (version.stdout + version.stderr).decode(errors="replace")
    return "clang" in output.lower()


def test_v3d_hw_core_compiles_with_kernel_warning_flags(tmp_path: Path) -> None:
    files = sources(tmp_path)
    cc = compiler()
    if not is_clang(cc):
        pytest.skip(f"{cc} is not clang: -Weverything requires clang")
    obj = tmp_path / "dtv_v3d_hw.o"
    built = subprocess.run(
        [
            cc,
            *KERNEL_WFLAGS,
            f"-I{files[0].parent}",
            "-c",
            str(files[-1]),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr.lower(), built.stderr.decode(errors="replace")


def test_v3d_abi_header_matches_userspace(tmp_path: Path) -> None:
    files = sources(tmp_path)
    kernel_abi = files[0].read_bytes()
    userspace_abi = USERSPACE_ABI.read_bytes()
    assert kernel_abi == userspace_abi, (
        "kernel patch dtv_v3d_abi.h differs from tools/gpu/dtvdrm/dtv_v3d_abi.h"
    )


def run_on_the_fake_gpu(files: list[Path], binary: Path, defines: list[str]) -> int:
    """Build the core with the fake GPU (``defines`` added) and run it: the number of checks."""
    cc = compiler()
    built = subprocess.run(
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
            *defines,
            f"-I{files[0].parent}",
            str(HOST_SOURCE),
            str(files[-1]),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    lines = ran.stdout.decode().splitlines()
    assert ran.returncode == 0, ran.stdout.decode() + ran.stderr.decode()
    assert lines, "the fake printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    return int(match.group(1))


# What a core that keeps the times of its last CL job announces in its header; the harness
# then runs the scenarios of it (dtv_v3d_host.c, "job time").
JOB_TIME = b"#define DTV_V3D_JOB_TIME 1"
JOB_TIME_DEFINES = ["-DDTV_V3D_JOB_TIME"]


def test_v3d_driver_on_the_fake_gpu(tmp_path: Path) -> None:
    files = sources(tmp_path)
    job_time = JOB_TIME in (tmp_path / "dtv_v3d_hw.h").read_bytes()
    checks = run_on_the_fake_gpu(
        files, tmp_path / "dtv_v3d_host", JOB_TIME_DEFINES if job_time else []
    )
    assert checks >= 150, checks
    if job_time:
        # 8 for the times of a job (the polling half of scenario 5j).
        assert checks >= 158, checks


def test_v3d_driver_macos_variant_on_the_fake_gpu(tmp_path: Path) -> None:
    """The macOS kernel variant (``DTV_KEXT_ABI_MACOSX=1``, the macro
    ``DARWIN_TV_KEXT_ABI_MACOSX``): a job that meets an MMU violation is waited for, one the
    GPU does not finish asks for a reset, and ``dtv_v3d_hw_reset`` resets the GPU; compute
    dispatches (``dtv_v3d_hw_submit_csd``) run only once ``dtv_v3d_hw_set_csd`` turns them on
    (the boot argument ``dtvgpu_csd=1``); and the TFU job of a present (``dtv_v3d_hw_tfu_present``,
    ``dtvfbgpu=1``) with its table of sources: the blit done by the fake through the page
    table and checked texel for texel, the source's lines cleaned to the point of coherency
    over the rows copied (the fake reads only what was cleaned), a timeout, an MMU violation,
    a TFU that does not come back from its reset, the job beside a render, and the table
    (hit, miss, eviction, a descriptor reused for another length, a page that changed); and,
    with the surface-ops door (0187), the decisions of an import: the bounds of the surface's
    geometry, the clean-before machine (a seed moved and not by us, or the first use) and the
    book of the ops (calls in progress, holds outstanding).
    Skipped while no patch gives the core its reset."""
    files = sources(tmp_path)
    if b"dtv_v3d_hw_reset" not in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        pytest.skip("no patch gives the V3D core dtv_v3d_hw_reset (the macOS variant's reset)")
    cc = compiler()
    if is_clang(cc):
        obj = tmp_path / "dtv_v3d_hw_macos.o"
        built = subprocess.run(
            [
                cc,
                *KERNEL_WFLAGS,
                "-DDARWIN_TV_KEXT_ABI_MACOSX",
                f"-I{files[0].parent}",
                "-c",
                str(files[-1]),
                "-o",
                str(obj),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")
        assert b"warning" not in built.stderr.lower(), built.stderr.decode(errors="replace")
    job_time = JOB_TIME in (tmp_path / "dtv_v3d_hw.h").read_bytes()
    checks = run_on_the_fake_gpu(
        files,
        tmp_path / "dtv_v3d_host_macos",
        ["-DDARWIN_TV_KEXT_ABI_MACOSX", *(JOB_TIME_DEFINES if job_time else [])],
    )
    # 301 for the fault wait and the reset (0173), the CSD scenarios on top (0174), and
    # the present's TFU job and its table of sources on top of those (0180).
    assert checks >= 370, checks
    if b"dtv_v3d_hw_tfu_present" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        assert checks >= 547, checks
    if b"dtv_v3d_import_open" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        # The import's decisions on top (0187): the bounds of the surface's
        # geometry, the clean-before machine and the book of the surface ops.
        assert checks >= 573, checks
    if b"DTV_V3D_MAX_BOS" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        # As many mappings as there can be at once, one in two freed (0190).
        assert checks >= 582, checks
    if job_time:
        # The times of a job: the polling half of scenario 5j, and the waits of the
        # interrupts (scenario 11b) on top.
        assert checks >= 595, checks
    if b"#define DTV_V3D_JOB_PROF 1" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        # Where the time of a job goes (dtvgpu_prof=1, scenario 11c).
        assert checks >= 633, checks
    if b"#define DTV_V3D_OVERLAP 1" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        # A job binned beside the render of another (dtvgpu_overlap=1, scenario 17).
        assert checks >= 716, checks
    if b"#define DTV_V3D_CSD_SLICE 1" in (tmp_path / "dtv_v3d_hw.h").read_bytes():
        # A compute job in slices (dtvgpu_slice=N, scenario 12b): said with numbers, 2,400
        # random grids, and through the fake GPU.
        assert checks >= 10396, checks


def test_a_dispatch_is_written_as_before(tmp_path: Path) -> None:
    """What a compute dispatch costs the registers, in order, with its logs and its counters: the
    same in the core as the patches before the slices leave it and in the core as they all leave
    it, by polling and by interrupt.  Dispatches under 1,024 batches and far over (the whole grid
    each time: the slices are the service's), one refused, one that faulted, one never finished,
    one after the reset.  ``dtv_v3d_host.c csd-trace`` prints one line each, and the two must be
    the same byte for byte: without ``dtvgpu_slice`` nothing changes on the GPU."""
    (tmp_path / "before").mkdir()
    before = sources(tmp_path / "before", patches_without_slices())
    assert b"DTV_V3D_CSD_SLICE" not in before[2].read_bytes()
    (tmp_path / "after").mkdir()
    after = sources(tmp_path / "after")
    assert b"DTV_V3D_CSD_SLICE" in after[2].read_bytes()
    cc = compiler()
    traces = []
    for name, files in (("before", before), ("after", after)):
        binary = tmp_path / f"trace_{name}"
        built = subprocess.run(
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
                "-DDARWIN_TV_KEXT_ABI_MACOSX",
                f"-I{files[0].parent}",
                str(HOST_SOURCE),
                str(files[-1]),
                "-o",
                str(binary),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")
        ran = subprocess.run(
            [str(binary), "csd-trace"], capture_output=True, check=False, timeout=300
        )
        assert ran.returncode == 0, ran.stdout.decode()[-2000:] + ran.stderr.decode()[-2000:]
        traces.append(ran.stdout)
    assert b"dispatch 2: rc 0" in traces[0] and traces[0].count(b"\nev ") > 100
    assert traces[0] == traces[1]
