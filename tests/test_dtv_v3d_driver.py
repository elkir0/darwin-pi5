"""A few functions of the kernel's V3D service, ``iokit/Kernel/arm/DtvV3D.cpp``, on the host.

The service itself needs the kernel; these functions need little of it.  They are cut out of the
file as the patches leave it (``DTV_V3D_PATCHES``, as ``test_dtv_v3d.py``), unchanged, and built
with ``dtv_v3d_driver_host.cpp``, which fakes what they call: the creation of a BO within the
limits of a program, the cache maintenance of the surfaces a job names, the waits for a BO
and for a surface, and the order of the MMU's flush, of the jobs and of the memory given back.
"""

import re
import shutil
from pathlib import Path

import pytest
import test_dtv_v3d as v3d
import test_dtv_v3d_queue as queue

ARM = queue.ARM
HEADERS = ("dtv_v3d_abi.h", "dtv_v3d_kernel.h", "dtv_v3d_quota.h", "dtv_v3d_hw.c", "dtv_v3d_hw.h")
STRUCTS = ("dtv_v3d_bo", "dtv_v3d_client", "dtv_v3d_refusal", "dtv_v3d_gone")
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
    "DtvV3D::runCSD",
    "DtvV3D::freeBO",
    "DtvV3D::giveBack",
    "DtvV3D::releaseClientBOs",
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
)


def cut(source: str, pattern: str, end: str) -> str:
    """What begins at the one line ``pattern`` matches, up to the first line that is ``end``."""
    found = [match.start() for match in re.finditer(pattern, source, re.MULTILINE)]
    assert len(found) == 1, f"{len(found)} of {pattern}"
    return source[found[0] : source.index(f"\n{end}\n", found[0]) + len(end) + 2]


def test_parts_of_the_driver(tmp_path: Path) -> None:
    directory = tmp_path / "driver"
    directory.mkdir()
    for name in ("DtvV3D.cpp", *HEADERS, *queue.FILES):
        content = v3d.file_of_patches(directory, f"{ARM}/{name}")
        if content is None:
            pytest.skip(f"no patch gives the kernel {name}")
        (directory / name).write_bytes(content)
    source = (directory / "DtvV3D.cpp").read_text()
    parts = [cut(source, rf"^struct {name} \{{$", "};") for name in STRUCTS]
    # The line before the name is the type it returns.
    parts += [cut(source, rf"^[^\n]+\n{name}\([^;{{]*\)\n\{{$", "}") for name in FUNCTIONS]
    (directory / "driver_parts.inc").write_text("\n".join(parts))
    for header in (*queue.KERNEL_HEADERS, "DtvSurface.h"):
        path = directory / "shim" / header
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "dtv_v3d_queue_shim.h"\n')

    cc = v3d.compiler()
    cxx = shutil.which("clang++") if v3d.is_clang(cc) else shutil.which("c++")
    if cxx is None:
        pytest.skip("no host C++ compiler")
    flags = [*queue.WARNINGS, f"-fsanitize={queue.ADDRESS}", "-fno-sanitize-recover=all"]
    flags += ["-DBCM2712", "-DDARWIN_TV_KEXT_ABI_MACOSX", "-pthread", f"-I{directory}"]
    flags += [f"-I{directory / 'shim'}", f"-I{queue.TESTS}"]
    core, binary = str(directory / "core.o"), str(directory / "host")
    host = str(queue.TESTS / "dtv_v3d_driver_host.cpp")
    for command in (
        [cc, "-std=c11", *flags, "-c", str(directory / "dtv_v3d_hw.c"), "-o", core],
        [cxx, "-std=c++17", *flags, host, core, "-o", binary],
    ):
        built = queue.run(command)
        assert built.returncode == 0, built.stderr
    ran = queue.run([binary])
    assert queue.checks_of(ran) >= 100
    for scenario in SCENARIOS:
        assert scenario in ran.stdout.splitlines()
