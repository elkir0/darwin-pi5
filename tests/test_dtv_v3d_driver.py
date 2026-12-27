"""A few functions of the kernel's V3D service, ``iokit/Kernel/arm/DtvV3D.cpp``, on the host.

The service itself needs the kernel; these functions need little of it.  They are cut out of the
file as the patches leave it (``DTV_V3D_PATCHES``, as ``test_dtv_v3d.py``), unchanged, and built
with ``dtv_v3d_driver_host.cpp``, which fakes what they call: the creation of a BO within the
limits of a program, the cache maintenance of the surfaces a job names, the waits for a BO
and for a surface, the order of the MMU's flush, of the jobs and of the memory given back, and
the presents (a frame copied by the TFU into the console's frame or into a buffer of the
display's, beside the GPU's jobs or after them): the order of their locks, of the queue's
worker, of the blits and of the resets, on a lock that ends the run when it is taken twice,
released unheld, or taken out of order; and, once a patch adds ``dtv_v3d_damage.h``, what the
jobs say that they write in a surface (dtvfbdamage) and the presents of a part of a frame.
"""

import re
import shutil
import subprocess
from pathlib import Path

import pytest
import test_dtv_v3d as v3d
import test_dtv_v3d_queue as queue

ARM = queue.ARM
HEADERS = ("dtv_v3d_abi.h", "dtv_v3d_kernel.h", "dtv_v3d_quota.h", "dtv_v3d_hw.c", "dtv_v3d_hw.h")
EXPORTS = "config/Private.arm64.darwintv.exports"
STRUCTS = (
    "dtv_v3d_bo",
    "dtv_v3d_client",
    "dtv_v3d_refusal",
    "dtv_v3d_gone",
    "dtv_v3d_present_dst",
    "dtv_v3d_present_target",
)
FUNCTIONS = (
    "dtv_v3d_bo_usable",
    "dtv_v3d_wired_bytes",
    "dtv_v3d_admit",
    "dtv_v3d_unadmit",
    "DtvV3D::createCountedBO",
    "DtvV3D::flushPass",
    "DtvV3D::flushImports",
    "DtvV3D::flushAppleImports",
    "dtv_v3d_queue_error",
    "DtvV3D::waitSeq",
    "DtvV3D::queueWaitSurface",
    "dtv_v3d_first_page",
    "dtv_v3d_wait_surface",
    "DtvV3D::waitBO",
    "dtv_v3d_uncount",
    "DtvV3D::resetGpu",
    "DtvV3D::gpuReady",
    "DtvV3D::runCL",
    "dtv_v3d_csd_piece",
    "dtv_v3d_prof_add_slice",
    "dtv_v3d_prof_end_slices",
    "DtvV3D::runCSD",
    "DtvV3D::freeBO",
    "DtvV3D::giveBack",
    "DtvV3D::releaseClientBOs",
    "DtvV3D::copySurface",
    "DtvV3D::present",
    "DtvV3D::presentTo",
    "DtvV3D::presentTarget",
    "dtv_v3d_present_errno",
    "dtv_v3d_present",
    "dtv_v3d_present_target",
    "dtv_v3d_present_to",
)
# What dtv_v3d_hw.h has with the slices (dtvgpu_slice=N): a compute job between two.
SLICE = "#define DTV_V3D_CSD_SLICE "
SLICE_SCENARIOS = ("test_csd_slices", "test_csd_slice_profile", "test_csd_slice_argument")

HW = "dtv_v3d_hw.c"
SERVICE = "DtvV3D.cpp"
AGAIN = "\tif (again) {\n\t\tif (prof) {\n"
# name: (file, what is in it, what the bug makes of it).  The slices, as the service runs them
# through the fake core: each is caught by a scenario of dtv_v3d_driver_host.cpp.
MUTATIONS = {
    "the offset of a slice is left out": (
        HW,
        "\tslice->cfg[0] = bx << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT | slice->x;\n"
        "\tslice->cfg[1] = by << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT | slice->y;\n"
        "\tslice->cfg[2] = bz << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT | slice->z;\n",
        "\tslice->cfg[0] = bx << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;\n"
        "\tslice->cfg[1] = by << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;\n"
        "\tslice->cfg[2] = bz << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;\n",
    ),
    "a slice says the batches of the whole grid": (
        HW,
        "\tslice->cfg[4] = slice->exact ? slice->batches : slice->batches - 1u;\n",
        "",
    ),
    "the first slice is not bounded by 1,024 batches": (
        HW,
        "\tslice->budget = DTV_V3D_CSD_SLICE_FIRST;\n",
        "\tslice->budget = DTV_V3D_CSD_SLICE_FIRST * 4u;\n",
    ),
    "the imports are invalidated after each slice": (
        SERVICE,
        AGAIN,
        "\tif (again) {\n"
        "\t\tif (count > 0u) {\n"
        "\t\t\tflushed += flushImports(client, handles, count, &imports_after);\n"
        "\t\t\tflushed += flushAppleImports(client, handles, count, &apple_after, true);\n"
        "\t\t}\n"
        "\t\tif (prof) {\n",
    ),
    "the imports are not invalidated after the last slice": (
        SERVICE,
        "\tif (imports > 0u || (cut && !first)) {\n",
        "\tif (imports > 0u) {\n",
    ),
    "a slice that failed is asked for the next": (
        SERVICE,
        "\tif (rc == DTV_V3D_OK && cut && dtv_v3d_csd_slice_next(slice, took_us)) {\n",
        "\tif (cut && dtv_v3d_csd_slice_next(slice, took_us)) {\n",
    ),
    "the profile of a job is made at each slice": (
        SERVICE,
        "\t\tIOLockUnlock(fJobLock);\n\t\treturn DTV_V3D_QUEUE_AGAIN;\n",
        "\t\tif (prof) {\n\t\t\tprofJob(client, &job);\n\t\t}\n"
        "\t\tIOLockUnlock(fJobLock);\n\t\treturn DTV_V3D_QUEUE_AGAIN;\n",
    ),
}
# With dtv_v3d_damage.h (dtvfbdamage).
DAMAGE = "dtv_v3d_damage.h"
DAMAGE_FUNCTIONS = (
    "dtv_v3d_bo_gone",
    "dtv_v3d_copy_claims",
    "dtv_v3d_free_claims",
    "dtv_v3d_note_job",
    "DtvV3D::submitCL",
    "DtvV3D::submitCSD",
    "DtvV3D::submitQueued",
    "DtvV3D::surfaceSeed",
    "DtvV3D::takeDamage",
    "dtv_v3d_take_damage",
    "DtvV3D::presentPart",
    "dtv_v3d_present_part",
)
DAMAGE_SCENARIOS = ("test_damage_jobs", "test_damage_seed", "test_present_parts")
# With the overlap (dtvgpu_overlap=1), which dtv_v3d_hw.h says that the patches have.
OVERLAP = "#define DTV_V3D_OVERLAP "
OVERLAP_FUNCTIONS = (
    "DtvV3D::queueRun",
    "DtvV3D::queueNudge",
    "DtvV3D::binBeside",
    "DtvV3D::keepForNext",
)
SCENARIOS = (
    "test_two_creations",
    "test_bad_creations",
    "test_flush_once",
    "test_wait_bo",
    "test_wait_surface",
    "test_flush_before_job",
    "test_give_back",
    "test_blocked",
    "test_present_console",
    "test_present_target",
    "test_present_to",
    "test_present_beside",
    "test_present_beside_stuck",
    "test_present_beside_reset",
    "test_present_not_ready",
    "test_copy_surface_locks",
)


def cut(source: str, pattern: str, end: str) -> str:
    """What begins at the one line ``pattern`` matches, up to the first line that is ``end``."""
    found = [match.start() for match in re.finditer(pattern, source, re.MULTILINE)]
    assert len(found) == 1, f"{len(found)} of {pattern}"
    return source[found[0] : source.index(f"\n{end}\n", found[0]) + len(end) + 2]


@pytest.fixture(scope="module")
def driver_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The kernel's files as the patches leave them, and the shim's headers."""
    directory = tmp_path_factory.mktemp("driver")
    for name in ("DtvV3D.cpp", *HEADERS, *queue.FILES):
        content = v3d.file_of_patches(directory, f"{ARM}/{name}")
        if content is None:
            pytest.skip(f"no patch gives the kernel {name}")
        (directory / name).write_bytes(content)
    damage = v3d.file_of_patches(directory, f"{ARM}/{DAMAGE}")
    if damage is not None:
        (directory / DAMAGE).write_bytes(damage)
    for header in (*queue.KERNEL_HEADERS, "DtvSurface.h"):
        path = directory / "shim" / header
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "dtv_v3d_queue_shim.h"\n')
    return directory


def cut_the_parts(directory: Path) -> list[str]:
    """The functions out of DtvV3D.cpp into driver_parts.inc, the structures into their file; what
    the host then prints as the name of each scenario it ran."""
    source = (directory / "DtvV3D.cpp").read_text()
    # The structures come in a file of their own: the host defines the file's tables of them
    # between the two.
    structs = [cut(source, rf"^struct {name} \{{$", "};") for name in STRUCTS]
    (directory / "driver_structs.inc").write_text("\n".join(structs))
    damage = (directory / DAMAGE).exists()
    overlap = OVERLAP in (directory / "dtv_v3d_hw.h").read_text()
    functions, scenarios = [*FUNCTIONS], [*SCENARIOS]
    if damage:
        functions += DAMAGE_FUNCTIONS
        scenarios += DAMAGE_SCENARIOS
    if overlap:
        functions += OVERLAP_FUNCTIONS
        scenarios.append("test_overlap")
    if SLICE in (directory / "dtv_v3d_hw.h").read_text():
        scenarios += SLICE_SCENARIOS
    # The line before the name is the type it returns.
    parts = [cut(source, rf"^[^\n]+\n{name}\([^;{{]*\)\n\{{$", "}") for name in functions]
    (directory / "driver_parts.inc").write_text("\n".join(parts))
    return scenarios


def build_driver(directory: Path, binary: Path) -> subprocess.CompletedProcess[str]:
    """dtv_v3d_driver_host.cpp over the kernel's files as ``directory`` holds them: built, run."""
    cc = v3d.compiler()
    cxx = shutil.which("clang++") if v3d.is_clang(cc) else shutil.which("c++")
    if cxx is None:
        pytest.skip("no host C++ compiler")
    flags = [*queue.WARNINGS, f"-fsanitize={queue.ADDRESS}", "-fno-sanitize-recover=all"]
    flags += ["-DBCM2712", "-DDARWIN_TV_KEXT_ABI_MACOSX", "-pthread", f"-I{directory}"]
    flags += [f"-I{directory / 'shim'}", f"-I{queue.TESTS}"]
    core = str(directory / "core.o")
    host = str(queue.TESTS / "dtv_v3d_driver_host.cpp")
    for command in (
        [cc, "-std=c11", *flags, "-c", str(directory / "dtv_v3d_hw.c"), "-o", core],
        [cxx, "-std=c++17", *flags, host, core, "-o", str(binary)],
    ):
        built = queue.run(command)
        assert built.returncode == 0, built.stderr
    return queue.run([str(binary)])


def test_parts_of_the_driver(driver_dir: Path, tmp_path: Path) -> None:
    scenarios = cut_the_parts(driver_dir)
    ran = build_driver(driver_dir, tmp_path / "host")
    assert queue.checks_of(ran) >= 100
    for scenario in scenarios:
        assert scenario in ran.stdout.splitlines()


@pytest.mark.parametrize("name", MUTATIONS)
def test_a_bug_put_in_is_caught(driver_dir: Path, tmp_path: Path, name: str) -> None:
    """A bug put into the slices, in the core that chooses them or in the service that runs them:
    the host's scenarios must see it."""
    file, right, wrong = MUTATIONS[name]
    mutant = tmp_path / "mutant"
    shutil.copytree(driver_dir, mutant)
    source = (mutant / file).read_text()
    assert source.count(right) == 1, f"{file} no longer holds what this mutation changes"
    (mutant / file).write_text(source.replace(right, wrong))
    cut_the_parts(mutant)
    ran = build_driver(mutant, tmp_path / "test")
    assert ran.returncode != 0, ran.stdout[-2000:]


def test_the_presents_are_declared_and_exported(tmp_path: Path) -> None:
    """What a kext sees of the presents: both calls in the macOS part of the kernel's header for
    the other drivers, as DtvMobileFramebuffer.cpp declares them, their flag and their count;
    both exported next to the first; and the buffers counted in the GPU's address space."""
    directory = tmp_path / "abi"
    directory.mkdir()
    content = {
        name: v3d.file_of_patches(directory, name if name == EXPORTS else f"{ARM}/{name}")
        for name in ("dtv_v3d_kernel.h", "dtv_v3d_hw.h", EXPORTS)
    }
    if any(text is None for text in content.values()):
        pytest.skip("no patch gives the kernel these files")
    header = content["dtv_v3d_kernel.h"].decode()
    for call in (
        r"dtv_v3d_present_target\(uint32_t index, IOMemoryDescriptor \*dst, uint32_t stride,\n"
        r"    uint32_t width, uint32_t height\);",
        r"dtv_v3d_present_to\(uint32_t index, uint32_t flags, IOMemoryDescriptor \*src, "
        r"uint64_t offset,\n"
        r"    uint32_t stride, uint32_t width, uint32_t height, uint64_t \*clean_ns, "
        r"uint64_t \*wait_ns,\n"
        r"    uint64_t \*copy_ns\);",
    ):
        assert re.search(rf"^int {call}", header, re.MULTILINE) is not None, call
    macos = header[header.index("#if defined(DARWIN_TV_KEXT_ABI_MACOSX)") :]
    macos = macos[: macos.index("#endif /* DARWIN_TV_KEXT_ABI_MACOSX */")]
    # three buffers for a display, and three more for the second (kexts/DtvGraphics/DtvScreen.h)
    assert "#define DTV_V3D_PRESENT_TARGETS 6u " in macos
    assert "#define DTV_V3D_PRESENT_BESIDE  1u" in macos
    after = macos.index("int dtv_v3d_present(")
    assert macos.index("int dtv_v3d_present_target(") > after

    parts = "int dtv_v3d_present_part(" in macos  # with dtvfbdamage
    assert parts == ("int dtv_v3d_take_damage(" in macos)
    names = [
        line for line in content[EXPORTS].decode().splitlines() if line.startswith("_dtv_v3d_")
    ]
    assert names == [
        "_dtv_v3d_present",
        *(["_dtv_v3d_present_part"] if parts else []),
        "_dtv_v3d_present_target",
        "_dtv_v3d_present_to",
        *(["_dtv_v3d_take_damage"] if parts else []),
        "_dtv_v3d_wait_surface",
        "_dtv_v3d_register_surface_ops",
    ]

    lines = content["dtv_v3d_hw.h"].decode().splitlines()
    last = max(
        i for i, line in enumerate(lines) if line.startswith("#define DTV_V3D_VA_MAX_RANGES")
    )
    assert "DTV_V3D_PRESENT_TARGETS + 1u" in "".join(lines[last : last + 2])
