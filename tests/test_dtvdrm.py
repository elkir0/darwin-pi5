"""Host tests for tools/gpu/dtvdrm (IOKit libdrm shim for Mesa v3d).

Compiles ``tools/gpu/dtvdrm/dtv_v3d_abi.h`` standalone in C11 (and checks the
layout of the structure of the surface import, version 2 of the interface),
compiles ``tools/gpu/dtvdrm/dtvdrm.c`` with strict warnings, and links it
against ``tests/dtvdrm_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer to verify every request/selector translation, BO
mmap/munmap, framebuffer open, the import of an IOSurface by its ID
(``drmPrimeFDToHandle()``, ``DTV_V3D_SEL_IMPORT_SURFACE``) and the size of a BO
(``dtvdrm_bo_size()``), an import the kernel answered but that could not be
recorded (the handle is given back with ``DTV_V3D_SEL_FREE_BO``), sync objects,
unsupported ioctl logging, IOReturn
error mapping, and the submission statistics of ``dtvdrm_get_stats()`` (SUBMIT_CL
and SUBMIT_CSD calls, failures, and the nanoseconds inside the kernel call), plus
the kernel-call totals beside them: the BOs created (with their bytes), mapped and
closed, and every other kernel call together, succeeding and failing.

``tests/dtvdrm_queue_host.c`` does the same over a fake kernel that has the job queue
(``dtvgpu_queue=1``): which waits ask the kernel and which do not, the sync objects, the
failure of a job told once, the wait for memory; then four threads under ThreadSanitizer.

``tests/dtvdrm_key_host.c``: connection keys, eight threads, and two mutants that must fail.
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
DTVDRM_DIR = ROOT / "tools" / "gpu" / "dtvdrm"
DTVDRM_SRC = DTVDRM_DIR / "dtvdrm.c"
ABI_HEADER = DTVDRM_DIR / "dtv_v3d_abi.h"
MESA_UAPI = ROOT / "third_party" / "mesa" / "include" / "drm-uapi"
HOST_SOURCE = ROOT / "tests" / "dtvdrm_host.c"
QUEUE_SOURCE = ROOT / "tests" / "dtvdrm_queue_host.c"
KEY_SOURCE = ROOT / "tests" / "dtvdrm_key_host.c"


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def test_dtv_v3d_abi_compiles_standalone_c11(tmp_path: Path) -> None:
    cc = compiler()
    tu = tmp_path / "abi_check.c"
    tu.write_text('#include "dtv_v3d_abi.h"\nint dtv_abi_check(void) { return 0; }\n')
    obj = tmp_path / "abi_check.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{DTVDRM_DIR}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


def test_dtv_v3d_abi_import_surface_layout(tmp_path: Path) -> None:
    """Selector 8 and its structure: the kernel reads the same 24 bytes the library writes;
    selector 9, the compute dispatch."""
    cc = compiler()
    tu = tmp_path / "abi_layout.c"
    tu.write_text(
        "#include <stddef.h>\n"
        '#include "dtv_v3d_abi.h"\n'
        '_Static_assert(DTV_V3D_ABI_VERSION == 2u, "version");\n'
        '_Static_assert(DTV_V3D_SEL_OPEN_FB == 7, "open fb");\n'
        '_Static_assert(DTV_V3D_SEL_IMPORT_SURFACE == 8, "import");\n'
        '_Static_assert(DTV_V3D_SEL_SUBMIT_CSD == 9, "submit csd");\n'
        '_Static_assert(DTV_V3D_SEL_SUBMIT_CL_QUEUED == 10, "submit cl queued");\n'
        '_Static_assert(DTV_V3D_SEL_SUBMIT_CSD_QUEUED == 11, "submit csd queued");\n'
        '_Static_assert(DTV_V3D_SEL_WAIT_SEQ == 12, "wait seq");\n'
        '_Static_assert(DTV_V3D_SEL_SURFACE_SEED == 13, "surface seed");\n'
        '_Static_assert(DTV_V3D_SEL_COUNT == 14, "count");\n'
        '_Static_assert(sizeof(struct dtv_v3d_damage_claim) == 32, "claim");\n'
        '_Static_assert(offsetof(struct dtv_v3d_damage_claim, y1) == 28, "y1");\n'
        '_Static_assert(sizeof(struct dtv_v3d_damage_ext) == 32, "extension");\n'
        '_Static_assert(offsetof(struct dtv_v3d_damage_ext, claims) == 16, "claims");\n'
        '_Static_assert(offsetof(struct dtv_v3d_damage_ext, id) == 8, "as DRM has it");\n'
        '_Static_assert(sizeof(struct dtv_v3d_import_surface) == 24, "size");\n'
        '_Static_assert(offsetof(struct dtv_v3d_import_surface, surface_id) == 0, "id");\n'
        '_Static_assert(offsetof(struct dtv_v3d_import_surface, handle) == 4, "handle");\n'
        '_Static_assert(offsetof(struct dtv_v3d_import_surface, offset) == 8, "offset");\n'
        '_Static_assert(offsetof(struct dtv_v3d_import_surface, pad) == 12, "pad");\n'
        '_Static_assert(offsetof(struct dtv_v3d_import_surface, size) == 16, "size");\n'
        "int dtv_abi_layout(void) { return 0; }\n"
    )
    obj = tmp_path / "abi_layout.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{DTVDRM_DIR}",
            "-c",
            str(tu),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_dtvdrm_translation_layer(tmp_path: Path) -> None:
    if platform.system() != "Darwin":
        pytest.skip("dtvdrm host test requires macOS (CoreFoundation/IOKit headers)")
    if not (MESA_UAPI / "v3d_drm.h").is_file():
        pytest.skip("third_party/mesa not fetched: run scripts/fetch-mesa.sh")

    cc = compiler()

    # Compile dtvdrm.c alone with strict warnings.
    obj = tmp_path / "dtvdrm.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-DDTVDRM_TEST",
            f"-I{DTVDRM_DIR}",
            f"-I{MESA_UAPI}",
            "-c",
            str(DTVDRM_SRC),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")

    # Build and run the host harness under ASan + UBSan.
    binary = tmp_path / "dtvdrm_host"
    linked = subprocess.run(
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
            "-DDTVDRM_TEST",
            f"-I{DTVDRM_DIR}",
            f"-I{MESA_UAPI}",
            str(DTVDRM_SRC),
            str(HOST_SOURCE),
            "-framework",
            "IOKit",
            "-framework",
            "CoreFoundation",
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert linked.returncode == 0, linked.stderr.decode(errors="replace")

    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr

    lines = stdout.splitlines()
    assert lines, "host harness printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    checks = int(match.group(1))
    assert checks >= 100, checks

    # The import of a surface and the size of its BO were checked, not skipped.
    passed = {ln.removeprefix("PASS: ") for ln in lines if ln.startswith("PASS: ")}
    for check in (
        "dtvdrm_open probes the job queue with WAIT_SEQ(0, 0)",
        "WAIT_BO makes no kernel call when the kernel has no job queue",
        "drmPrimeFDToHandle calls DTV_V3D_SEL_IMPORT_SURFACE",
        "drmPrimeFDToHandle returns the kernel's handle",
        "dtvdrm_bo_size returns the size of the imported surface",
        "an old kernel's kIOReturnUnsupported gives -1 / EIO",
        "an import that cannot be recorded gives -1 / ENOMEM",
        "the half-way import gives the handle back with FREE_BO",
        "the half-way import records no BO",
        "dtvdrm_bo_size of a handle never imported fails with ENOENT",
        "dtvdrm_get_stats makes no kernel call",
        "dtvdrm_get_stats counts the SUBMIT_CL calls and the failed one",
        "dtvdrm_get_stats counts the SUBMIT_CSD calls and the two failed",
        "dtvdrm_get_stats counts nanoseconds inside the kernel calls",
        "stats: 257 creates counted, the bytes only of the 256 that succeeded",
        "stats: 257 maps counted, succeeding and failing",
        "stats: 257 closes counted, succeeding and failing",
        "stats: 257 other kernel calls counted, succeeding and failing",
        "stats: no submission figure moves for BO calls",
        "dtvdrm_close's service_close counts as one other kernel call",
    ):
        assert check in passed, check

    # Unsupported ioctl request was called twice; must be logged to stderr once.
    unsupported_lines = [ln for ln in stderr.splitlines() if "unsupported ioctl request" in ln]
    assert len(unsupported_lines) == 1, stderr


@pytest.mark.parametrize("sanitizer", ["address,undefined", "thread"])
def test_dtvdrm_with_the_kernels_job_queue(tmp_path: Path, sanitizer: str) -> None:
    if platform.system() != "Darwin":
        pytest.skip("dtvdrm host test requires macOS (CoreFoundation/IOKit headers)")
    if not (MESA_UAPI / "v3d_drm.h").is_file():
        pytest.skip("third_party/mesa not fetched: run scripts/fetch-mesa.sh")

    binary = tmp_path / "dtvdrm_queue_host"
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DDTVDRM_TEST"]
    includes = [f"-I{DTVDRM_DIR}", f"-I{MESA_UAPI}"]
    frameworks = ["-framework", "IOKit", "-framework", "CoreFoundation"]
    built = subprocess.run(
        [
            *(compiler(), *flags, f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all"),
            *(*includes, str(DTVDRM_SRC), str(QUEUE_SOURCE), *frameworks, "-o", str(binary)),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr

    args = ["threads"] if sanitizer == "thread" else []
    ran = subprocess.run(
        [str(binary), *args], capture_output=True, text=True, check=False, timeout=120
    )
    assert ran.returncode == 0, ran.stdout + ran.stderr
    if args:
        assert ran.stdout.splitlines()[-1] == "threads: 0 wrong"
        return
    match = re.fullmatch(r"(\d+) checks, 0 failed", ran.stdout.splitlines()[-1])
    assert match is not None and int(match.group(1)) >= 44, ran.stdout


def test_dtvdrm_connection_keys(tmp_path: Path) -> None:
    """The key dtvdrm_open() gives each connection (tests/dtvdrm_key_host.c): the read end of
    a pipe() when pipe() is allowed, else the library's own file or a folder above it -- a key
    a connection already has is passed over -- else /dev/null. dtvdrm.c is compiled with
    -Dpipe=test_pipe -Dopen=test_open, and the harness's test_pipe()/test_open() answer for
    both, through the real call or with EPERM by path. Eight threads open and close connections
    under ThreadSanitizer too. The tests must bite: two mutants of dtvdrm.c (the search for a
    taken key removed, dtvdrm_open() without its lock) must fail."""
    if platform.system() != "Darwin":
        pytest.skip("dtvdrm host test requires macOS (CoreFoundation/IOKit headers)")
    if not (MESA_UAPI / "v3d_drm.h").is_file():
        pytest.skip("third_party/mesa not fetched: run scripts/fetch-mesa.sh")

    cc = compiler()
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DDTVDRM_TEST"]
    includes = [f"-I{DTVDRM_DIR}", f"-I{MESA_UAPI}"]
    frameworks = ["-framework", "IOKit", "-framework", "CoreFoundation"]
    renames = ["-Dpipe=test_pipe", "-Dopen=test_open"]

    def build(work: Path, source: Path, sanitizer: str, binary: Path) -> None:
        """dtvdrm.c with pipe/open renamed to the harness's test_pipe/test_open, the harness
        itself compiled without the renames, the two linked under the sanitizer."""
        work.mkdir(parents=True, exist_ok=True)
        common = [cc, *flags, f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all", *includes]
        for src, extra, obj in (
            (source, renames, work / "dtvdrm.o"),
            (KEY_SOURCE, [], work / "host.o"),
        ):
            built = subprocess.run(
                [*common, *extra, "-c", str(src), "-o", str(obj)],
                capture_output=True,
                text=True,
                check=False,
            )
            assert built.returncode == 0, built.stderr
        linked = subprocess.run(
            [
                cc,
                f"-fsanitize={sanitizer}",
                "-fno-sanitize-recover=all",
                str(work / "dtvdrm.o"),
                str(work / "host.o"),
                *frameworks,
                "-o",
                str(binary),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        assert linked.returncode == 0, linked.stderr

    def run(
        binary: Path, *args: str, env: dict[str, str] | None = None
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(binary), *args],
            capture_output=True,
            text=True,
            check=False,
            timeout=120,
            env=env,
        )

    # The host tests, under ASan + UBSan.
    binary = tmp_path / "dtvdrm_key_host"
    build(tmp_path / "build_asan", DTVDRM_SRC, "address,undefined", binary)
    ran = run(binary)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = ran.stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None and int(match.group(1)) >= 55, ran.stdout[-2000:]
    passed = {ln.removeprefix("PASS: ") for ln in lines if ln.startswith("PASS: ")}
    for expected in (
        "pipe allowed: the key is a pipe",
        "pipe allowed: no file of the library is opened",
        "pipe refused: the program's own file is opened O_RDONLY|O_CLOEXEC",
        "pipe refused: the key is the program's own file (st_dev/st_ino)",
        "pipe refused: the key closes on exec",
        "pipe refused: three connections open without closing the first",
        "pipe refused: the three keys are different",
        "pipe refused: key 2 is the folder above it",
        "GET_PARAM through key 1 reaches its own connection",
        "GET_PARAM through key 3 reaches its own connection",
        "GET_PARAM through a duplicate of key 2 reaches its own connection",
        "the freed key is taken again by the next connection",
        "first candidate refused: the key is the next folder up",
        "first candidate refused: no descriptor leaked",
        "all paths but /dev/null refused: the key is /dev/null",
        "all paths but /dev/null refused: every candidate tried, /dev/null last",
        "everything refused: dtvdrm_open fails",
        "everything refused: errno is set",
        "everything refused: the kernel's connection is closed again",
        "everything refused: no descriptor leaked",
        "more connections than folders: all open, the search ends",
        "more connections than folders: the extra connections fall back to /dev/null",
        "eight threads: no two live connections share a key, no open or close fails",
    ):
        assert expected in passed, expected

    # The same source under ThreadSanitizer, for the eight-thread rounds.
    tsan = tmp_path / "dtvdrm_key_host_tsan"
    build(tmp_path / "build_tsan", DTVDRM_SRC, "thread", tsan)
    ran = run(tsan, "threads", env={**os.environ, "TSAN_OPTIONS": "symbolize=0"})
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert ran.stdout.splitlines()[-1] == "threads: 0 wrong", ran.stdout[-2000:]

    # The tests bite: a dtvdrm.c without the search for a taken key must fail.
    source = DTVDRM_SRC.read_text()
    taken_search = (
        "\t\t\tbool taken = false;\n"
        "\n"
        "\t\t\tpthread_mutex_lock(&g_lock);\n"
        "\t\t\tfor (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {\n"
        "\t\t\t\tif (g_conns[i].in_use && g_conns[i].st_dev == st_out->st_dev &&\n"
        "\t\t\t\t    g_conns[i].st_ino == st_out->st_ino)\n"
        "\t\t\t\t\ttaken = true;\n"
        "\t\t\t}\n"
        "\t\t\tpthread_mutex_unlock(&g_lock);\n"
        "\t\t\tif (!taken)\n"
        "\t\t\t\treturn fd;\n"
    )
    assert source.count(taken_search) == 1, "dtvdrm.c no longer holds the taken-key search"
    mutant = tmp_path / "mutant_no_taken_search.c"
    mutant.write_text(source.replace(taken_search, "\t\t\treturn fd;\n"))
    bad = tmp_path / "mutant_no_taken_search"
    build(tmp_path / "build_mutant_taken", mutant, "address,undefined", bad)
    ran = run(bad)
    assert ran.returncode != 0, "without the taken-key search the tests still pass"

    # ... and one where dtvdrm_open() takes no lock must fail the thread rounds.
    opening = (
        "int dtvdrm_open(void)\n"
        "{\n"
        "\t/* one at a time: a key is chosen before the connection that takes it is recorded */\n"
        "\tstatic pthread_mutex_t opening = PTHREAD_MUTEX_INITIALIZER;\n"
        "\n"
        "\tpthread_mutex_lock(&opening);\n"
        "\tint fd = open_connection();\n"
        "\tint saved = errno;\n"
        "\tpthread_mutex_unlock(&opening);\n"
        "\terrno = saved;\n"
        "\treturn fd;\n"
        "}\n"
    )
    assert source.count(opening) == 1, "dtvdrm.c no longer holds dtvdrm_open()'s lock"
    mutant = tmp_path / "mutant_no_open_lock.c"
    mutant.write_text(
        source.replace(opening, "int dtvdrm_open(void)\n{\n\treturn open_connection();\n}\n")
    )
    bad = tmp_path / "mutant_no_open_lock"
    build(tmp_path / "build_mutant_lock", mutant, "address,undefined", bad)
    for attempt in range(3):
        ran = run(bad, "threads")
        assert ran.returncode != 0, f"without its lock dtvdrm_open() passed round {attempt}"
