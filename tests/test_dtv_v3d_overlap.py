"""The next GPU job binned while the GPU renders the one before (``dtvgpu_overlap=1``), on the host.

Two programs over one fake GPU, whose binner and renderer run at once (``dtv_v3d_overlap_gpu.h``):

- ``dtv_v3d_overlap_host.c``, one thread: the hardware core alone in each way a bin beside a
  render can go, then with the queue and random jobs;
- ``dtv_v3d_overlap_threads.cpp``: the service's own functions, cut out of ``DtvV3D.cpp`` as
  ``test_dtv_v3d_driver.py`` does, with the queue's worker and the hardware core, clients and
  presents in threads.

The kernel's files are taken out of the repository's patches (``DTV_V3D_PATCHES``, as
``test_dtv_v3d.py``); without the overlap in them everything here is skipped.  Each mutation of
``MUTATIONS`` is a bug put into them, which one of the two programs must catch.
"""

import shutil
from pathlib import Path

import pytest
import test_dtv_v3d as v3d
import test_dtv_v3d_driver as driver
import test_dtv_v3d_queue as queue

ARM = queue.ARM
FILES = (
    *queue.FILES,
    "dtv_v3d_abi.h",
    "dtv_v3d_kernel.h",
    "dtv_v3d_quota.h",
    "dtv_v3d_hw.h",
    "dtv_v3d_hw.c",
    "DtvV3D.cpp",
)
STRUCTS = ("dtv_v3d_bo", "dtv_v3d_client", "dtv_v3d_gone")
FUNCTIONS = (
    "dtv_v3d_bo_usable",
    "dtv_v3d_wired_bytes",
    "dtv_v3d_unadmit",
    "dtv_v3d_uncount",
    "DtvV3D::flushPass",
    "DtvV3D::flushImports",
    "DtvV3D::flushAppleImports",
    "dtv_v3d_queue_error",
    "DtvV3D::queueWaitSurface",
    "DtvV3D::resetGpu",
    "DtvV3D::gpuReady",
    "DtvV3D::runCL",
    "dtv_v3d_csd_piece",
    "dtv_v3d_prof_add_slice",
    "dtv_v3d_prof_end_slices",
    "DtvV3D::runCSD",
    "DtvV3D::submitQueued",
    "DtvV3D::freeBO",
    "DtvV3D::giveBack",
    "DtvV3D::releaseClientBOs",
    *driver.OVERLAP_FUNCTIONS,
    "DtvV3D::queueReap",
    "dtv_v3d_queue_stamp",
)
# With dtv_v3d_damage.h (dtvfbdamage), which the threads leave off.
DAMAGE_FUNCTIONS = ("dtv_v3d_copy_claims", "dtv_v3d_free_claims", "dtv_v3d_note_job")


@pytest.fixture(scope="module")
def overlap_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The files of the driver as the patches leave them, and the shim's headers."""
    directory = tmp_path_factory.mktemp("overlap")
    for name in FILES:
        content = v3d.file_of_patches(directory, f"{ARM}/{name}")
        if content is None:
            pytest.skip(f"no patch gives the kernel {name}")
        (directory / name).write_bytes(content)
    if driver.OVERLAP not in (directory / "dtv_v3d_hw.h").read_text():
        pytest.skip("the patches do not have the overlap")
    damage = v3d.file_of_patches(directory, f"{ARM}/{driver.DAMAGE}")
    if damage is not None:
        (directory / driver.DAMAGE).write_bytes(damage)
    for header in (*queue.KERNEL_HEADERS, "DtvSurface.h"):
        path = directory / "shim" / header
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "dtv_v3d_queue_shim.h"\n')
    return directory


def build(directory: Path, binary: Path, sanitizer: str, threads: bool) -> None:
    """One of the two programs, over the files of ``directory``."""
    cc = v3d.compiler()
    cxx = shutil.which("clang++") if v3d.is_clang(cc) else shutil.which("c++")
    flags = [*queue.WARNINGS, f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all"]
    flags += ["-DBCM2712", "-DDARWIN_TV_KEXT_ABI_MACOSX", "-pthread", f"-I{directory}"]
    flags += [f"-I{directory / 'shim'}", f"-I{queue.TESTS}"]
    cores = [str(directory / "dtv_v3d_hw.c"), str(directory / "dtv_v3d_queue.c")]
    if threads:
        if cxx is None:
            pytest.skip("no host C++ compiler")
        source = (directory / "DtvV3D.cpp").read_text()
        structs = [driver.cut(source, rf"^struct {name} \{{$", "};") for name in STRUCTS]
        (directory / "driver_structs.inc").write_text("\n".join(structs))
        functions = [*FUNCTIONS]
        if DAMAGE_FUNCTIONS[0] in source:
            functions[1:1] = DAMAGE_FUNCTIONS  # after the first, which they call
        parts = [
            driver.cut(source, rf"^[^\n]+\n{name}\([^;{{]*\)\n\{{$", "}") for name in functions
        ]
        (directory / "driver_parts.inc").write_text("\n".join(parts))
        objects = [f"{binary}.{i}.o" for i in range(len(cores))]
        commands = [
            [cc, "-std=c11", *flags, "-c", core, "-o", out]
            for core, out in zip(cores, objects, strict=True)
        ]
        host = str(queue.TESTS / "dtv_v3d_overlap_threads.cpp")
        shell = str(directory / "DtvV3DQueue.cpp")
        commands.append([cxx, "-std=c++17", *flags, host, shell, *objects, "-o", str(binary)])
    else:
        host = str(queue.TESTS / "dtv_v3d_overlap_host.c")
        commands = [[cc, "-std=c11", *flags, host, *cores, "-o", str(binary)]]
    for command in commands:
        built = queue.run(command)
        assert built.returncode == 0, built.stderr


def test_the_core_and_the_queue(overlap_dir: Path, tmp_path: Path) -> None:
    """Each way a bin beside a render can go, and 600 runs of random jobs."""
    build(overlap_dir, tmp_path / "host", queue.ADDRESS, threads=False)
    assert queue.checks_of(queue.run([str(tmp_path / "host"), "600"])) >= 2_000_000


@pytest.mark.parametrize("sanitizer", ["thread", queue.ADDRESS])
def test_the_service_with_threads(overlap_dir: Path, tmp_path: Path, sanitizer: str) -> None:
    """The whole path of a job, with the interrupts and by polling, and without the overlap."""
    build(overlap_dir, tmp_path / "threads", sanitizer, threads=True)
    for more in (["1"], ["2"], ["3", "poll"], ["4", "poll"], ["5", "overlap=0"]):
        ran = queue.run([str(tmp_path / "threads"), "6000", *more])
        assert queue.checks_of(ran) >= 100_000


HW = "dtv_v3d_hw.c"
CORE = "dtv_v3d_queue.c"
SERVICE = "DtvV3D.cpp"
IN_SYNC = "\tjob->bins_early = job->lets_bin && cl->in_sync_bcl == 0u &&\n"
# name: (whether the threads must see it, else the other program; then each change: the file,
# what is in it, what the bug makes of it).
MUTATIONS = {
    "the overflow pool is shared": (
        False,
        (HW, "if (hw->overflow[i].user == 0u) {", "if (hw->overflow[i].user != cl->user) {"),
    ),
    "a job's overflow memory is free at the end of its bin": (
        False,
        (
            HW,
            "\t\tcl->starved = false; /* the binner may ask",
            "\t\tdtv_v3d_overflow_release(hw, cl);\n\t\tcl->starved = false; /* the binner may ask",
        ),
    ),
    "what a bin waits for is not looked at": (
        False,
        (CORE, IN_SYNC, "\tjob->bins_early = job->lets_bin &&\n"),
    ),
    "what a bin waits for is not looked at, with threads": (
        True,
        (CORE, IN_SYNC, "\tjob->bins_early = job->lets_bin &&\n"),
    ),
    # Both the queue and the hardware core look at it: test_dtv_v3d_queue.py has the first alone.
    "a bin begins beside a job that asks for a clean": (
        False,
        (CORE, "!q->running->lets_bin || ", ""),
        (
            HW,
            "cl->faulted ||\n\t    (cl->args->flags & DRM_V3D_SUBMIT_CL_FLUSH_CACHE) != 0u) {",
            "cl->faulted) {",
        ),
    ),
    "a job that writes to memory is binned early": (
        False,
        (CORE, IN_SYNC, "\tjob->bins_early = cl->in_sync_bcl == 0u &&\n"),
    ),
    "a surface the render has is not looked at": (
        False,
        (CORE, "job->bins_early || (job->waits[0] | job->waits[1]) != 0u) {", "job->bins_early) {"),
    ),
    "the BOs are given back with a bin on the core": (
        True,
        (CORE, "\tif (q->early_busy) {\n\t\treturn NULL; /*", "\tif (false) {\n\t\treturn 0; /*"),
    ),
    "a close drops the job whose bin runs": (
        False,
        (CORE, "\tif (job != NULL && job == q->early) {", "\tif (false) {"),
    ),
    "a bin that waits for memory is not fed at the end of the render": (
        False,
        (HW, "\t\tif (bin->step == DTV_V3D_CL_BIN && bin->starved) {", "\t\tif (false) {"),
    ),
    "a violation is the render's alone": (
        False,
        (HW, "\tif (bin != NULL && !tlb) {", "\tif (bin != NULL && !tlb && false) {"),
    ),
    "a job that comes in the middle of a render is not asked for": (
        False,
        (HW, "\tif (!cl->asked || nudges != hw->nudges_seen) {", "\tif (!cl->asked) {"),
    ),
    "fJobLock is free with a bin on the core": (
        True,
        (SERVICE, "\t\tfJobKept = keepForNext();", "\t\t(void)keepForNext();"),
    ),
    "a present does not wait for the bin": (
        True,
        (SERVICE, "\tdtv_v3d_hw_finish_bin(&dtv_v3d_hw_state);\n", ""),
    ),
    "the caches of a surface are cleaned under the bin": (
        True,
        (SERVICE, "\tif (count > 0 && !early) {", "\tif (count > 0) {"),
    ),
}


@pytest.mark.parametrize("name", MUTATIONS)
def test_a_bug_put_in_is_caught(overlap_dir: Path, tmp_path: Path, name: str) -> None:
    threads, *changes = MUTATIONS[name]
    mutant = tmp_path / "mutant"
    shutil.copytree(overlap_dir, mutant)
    for file, right, wrong in changes:
        source = (mutant / file).read_text()
        assert source.count(right) == 1, f"{file} no longer holds what this mutation changes"
        (mutant / file).write_text(source.replace(right, wrong))
    build(mutant, tmp_path / "test", queue.ADDRESS, threads)
    if threads:
        assert any(
            queue.run([str(tmp_path / "test"), "3000", str(seed), "limit=60"]).returncode != 0
            for seed in range(1, 4)
        )
    else:
        assert queue.run([str(tmp_path / "test"), "100"]).returncode != 0
