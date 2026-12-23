"""The GPU's job queue of the kernel (``dtvgpu_queue=1``), on the host.

Its decisions, ``iokit/Kernel/arm/dtv_v3d_queue.c``, against a naive model over a million random
calls (``dtv_v3d_queue_host.c``); and its lock, sleeps and worker thread,
``iokit/Kernel/arm/DtvV3DQueue.cpp`` itself, with six clients, a presenter and a fake GPU over
pthreads (``dtv_v3d_queue_threads.cpp``).  The files are taken out of the repository's patches, as
``test_dtv_v3d.py`` does (``DTV_V3D_PATCHES``).  Each mutation of ``MUTATIONS`` is a bug put
into them, which the same tests must catch.
"""

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
import test_dtv_v3d as v3d

TESTS = Path(__file__).resolve().parent
ARM = "iokit/Kernel/arm"
FILES = ("dtv_v3d_drm.h", "dtv_v3d_queue.h", "dtv_v3d_queue.c", "DtvV3DQueue.h", "DtvV3DQueue.cpp")
# What DtvV3DQueue.h includes since the slices (dtvgpu_slice=N): the core's header, and the ABI's.
HEADERS = ("dtv_v3d_abi.h", "dtv_v3d_hw.h")
# The kernel's headers DtvV3DQueue.cpp includes: each is the shim on the host.
KERNEL_HEADERS = (
    "pexpert/arm64/board_config.h",
    "IOKit/IOLib.h",
    "IOKit/IOLocks.h",
    "IOKit/IOReturn.h",
    "kern/clock.h",
    "kern/thread.h",
)
WARNINGS = ["-O1", "-g", "-Wall", "-Wextra", "-Werror"]
ADDRESS = "address,undefined"


@pytest.fixture(scope="module")
def queue_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The files of the queue as the patches leave them, and the shim's headers."""
    directory = tmp_path_factory.mktemp("queue")
    for name in (*FILES, *HEADERS):
        content = v3d.file_of_patches(directory, f"{ARM}/{name}")
        if content is None:
            pytest.skip(f"no patch gives the kernel {name}")
        (directory / name).write_bytes(content)
    for header in KERNEL_HEADERS:
        path = directory / "shim" / header
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "dtv_v3d_queue_shim.h"\n')
    return directory


def run(command: list[str], timeout: float = 600) -> subprocess.CompletedProcess[str]:
    # ThreadSanitizer's symbolizer may hang on macOS: its reports give addresses, for atos.
    env = {**os.environ, "TSAN_OPTIONS": "symbolize=0"} if sys.platform == "darwin" else None
    return subprocess.run(
        command, capture_output=True, text=True, check=False, timeout=timeout, env=env
    )


def build(directory: Path, binary: Path, sanitizer: str, threads: bool) -> None:
    """The model's test, or the one with threads, over the files of ``directory``."""
    cc = v3d.compiler()
    cxx = shutil.which("clang++") if v3d.is_clang(cc) else shutil.which("c++")
    flags = [*WARNINGS, f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all", f"-I{directory}"]
    core = str(directory / "dtv_v3d_queue.c")
    if threads:
        if cxx is None:
            pytest.skip("no host C++ compiler")
        flags += ["-DBCM2712", "-DDARWIN_TV_KEXT_ABI_MACOSX", "-pthread"]
        flags += [f"-I{directory / 'shim'}", f"-I{TESTS}"]
        core_o = f"{binary}.core.o"
        shell = [str(TESTS / "dtv_v3d_queue_threads.cpp"), str(directory / "DtvV3DQueue.cpp")]
        commands = [
            [cc, "-std=c11", *flags, "-c", core, "-o", core_o],
            [cxx, "-std=c++17", *flags, *shell, core_o, "-o", str(binary)],
        ]
    else:
        host = str(TESTS / "dtv_v3d_queue_host.c")
        commands = [[cc, "-std=c11", *flags, host, core, "-o", str(binary)]]
    for command in commands:
        built = run(command)
        assert built.returncode == 0, built.stderr


def checks_of(ran: subprocess.CompletedProcess[str]) -> int:
    assert ran.returncode == 0, ran.stdout[-4000:] + ran.stderr[-4000:]
    match = re.fullmatch(r"(\d+) checks, 0 failed", ran.stdout.splitlines()[-1])
    assert match is not None, ran.stdout[-2000:]
    return int(match.group(1))


def test_core_compiles_with_kernel_warning_flags(queue_dir: Path, tmp_path: Path) -> None:
    cc = v3d.compiler()
    if not v3d.is_clang(cc):
        pytest.skip(f"{cc} is not clang: -Weverything requires clang")
    source = str(queue_dir / "dtv_v3d_queue.c")
    built = run([cc, *v3d.KERNEL_WFLAGS, "-c", source, "-o", str(tmp_path / "queue.o")])
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr


def test_queue_against_the_model(queue_dir: Path, tmp_path: Path) -> None:
    """1,000,000 random steps over eight seeds, compared one by one with the naive model."""
    build(queue_dir, tmp_path / "host", ADDRESS, threads=False)
    seeds = [str(seed) for seed in range(1, 9)]
    assert checks_of(run([str(tmp_path / "host"), "125000", *seeds])) >= 2_000_000


@pytest.mark.parametrize("sanitizer", ["thread", ADDRESS])
def test_queue_with_threads(queue_dir: Path, tmp_path: Path, sanitizer: str) -> None:
    """The thread tests in both settings of dtvgpu_quick (absent, and bit 2), each also
    once with the argument STUCK (no killer: a death also wakes a thread whose wake-up was
    forgotten).  dtvgpu_quick is an argument of the binary, so one build serves both."""
    build(queue_dir, tmp_path / "threads", sanitizer, threads=True)
    for quick in ("", "quick=2"):
        extra = [quick] if quick else []
        for seed in ("1", "2", "3"):
            assert checks_of(run([str(tmp_path / "threads"), "3000", seed, *extra])) >= 50_000
        assert checks_of(run([str(tmp_path / "threads"), "3000", "1", "10", *extra])) >= 50_000


# What dtv_v3d_queue.h has with the overlap (dtvgpu_overlap=1): a job binned beside another.
OVERLAP = "#define DTV_V3D_QUEUE_ROW "

# What dtv_v3d_queue.h has with the slices (dtvgpu_slice=N): a job answered AGAIN.
SLICE = "#define DTV_V3D_QUEUE_AGAIN "


@pytest.mark.parametrize("sanitizer", ["thread", ADDRESS])
def test_queue_with_threads_and_the_slices(queue_dir: Path, tmp_path: Path, sanitizer: str) -> None:
    """The same threads with the long jobs cut in slices (slice=1): first the tests of the
    slices, one at a time -- the others' jobs pass one each in turn between two, what waits for
    the job waits for its last slice, a present passes, a close drops it, a failure in a slice
    ends it once, a reset by another job leaves it where it was --; then the random part, where
    a job in four is cut, with the overlap and with dtvgpu_quick=2."""
    if SLICE not in (queue_dir / "dtv_v3d_queue.h").read_text():
        pytest.skip("the patches do not have the slices")
    build(queue_dir, tmp_path / "threads", sanitizer, threads=True)
    binary = str(tmp_path / "threads")
    for more in (["slice=1"], ["slice=1", "quick=2"], ["slice=1", "overlap=1"]):
        for seed in ("1", "2"):
            ran = run([binary, "3000", seed, *more])
            assert checks_of(ran) >= 50_000
            assert "jobs cut" in ran.stdout
    assert checks_of(run([binary, "3000", "1", "10", "slice=1"])) >= 50_000


@pytest.mark.parametrize("sanitizer", ["thread", ADDRESS])
def test_queue_with_threads_and_the_overlap(
    queue_dir: Path, tmp_path: Path, sanitizer: str
) -> None:
    """The same threads, the fake GPU given the next job while it runs one."""
    if OVERLAP not in (queue_dir / "dtv_v3d_queue.h").read_text():
        pytest.skip("the patches do not have the overlap")
    build(queue_dir, tmp_path / "threads", sanitizer, threads=True)
    for more in (["1"], ["2"], ["3", "quick=2"], ["1", "10"], ["2", "10", "quick=2"]):
        ran = run([str(tmp_path / "threads"), "3000", *more, "overlap=1"])
        assert checks_of(ran) >= 50_000


# name: (file, what is in it, what the bug makes of it, whether the threads must see it,
# the extra argument of the threads binary: "quick=2" for the mutations of the bit, and how
# the bug must show: "model" (the model run fails), "watchdog" (a thread sleeps for ever:
# run without a killer, which would also wake it, and with a short watchdog), "fail" (some
# seed's run fails)).
MUTATIONS = {
    "a freed BO is given back by its names only": (
        "dtv_v3d_queue.c",
        "\tbo->after = conn->last_seq;\n",
        "",
        False,
        "",
        "model",
    ),
    "a surface orders nothing between connections": (
        "dtv_v3d_queue.c",
        "job->waits[i / 64u] |= 1ULL << (i % 64u);",
        "job->waits[i / 64u] |= 0u;",
        False,
        "",
        "model",
    ),
    "an error is lost": (
        "dtv_v3d_queue.c",
        "\tif (conn->error == 0) {\n\t\tconn->error = status;\n",
        "\tif (conn->error == 0 && status == -1) {\n\t\tconn->error = status;\n",
        False,
        "",
        "model",
    ),
    "a connection is served again before the others": (
        "dtv_v3d_queue.c",
        "\tbest->conn->turn = ++q->turns;\n",
        "",
        False,
        "",
        "model",
    ),
    "a freed BO is given back under a running job": (
        "dtv_v3d_queue.c",
        "\tif (q->running != NULL || q->holds != 0u || q->keep_bos) {\n",
        "\tif (q->holds != 0u || q->keep_bos) {\n",
        False,
        "",
        "model",
    ),
    "a blocked submitter is not woken": (
        "DtvV3DQueue.cpp",
        "\t\t\twake = true;\n",
        "",
        True,
        "",
        "watchdog",
    ),
    "a BO freed while others are given back waits for the next submission": (
        "DtvV3DQueue.cpp",
        "\t\t\tif (dtv_v3d_queue_has_freed(&dtv_v3d_kq)) {\n\t\t\t\tcontinue;\n",
        "\t\t\tif (false) {\n\t\t\t\tcontinue;\n",
        True,
        "",
        "fail",
    ),
    "a wait succeeds for a job that a close dropped": (
        "DtvV3DQueue.cpp",
        "\t\tif (conn != NULL && conn->q.closed) {\n\t\t\tret = kIOReturnAborted;\n",
        "\t\tif (false) {\n\t\t\tret = kIOReturnAborted;\n",
        True,
        "",
        "fail",
    ),
    "a job that was dropped has failed": (
        "dtv_v3d_queue.c",
        "\tif (job->status != 0 && job->status != DTV_V3D_QUEUE_CANCELLED) {\n",
        "\tif (job->status != 0) {\n",
        False,
        "",
        "model",
    ),
    "a close does not wait for the running job": (
        "DtvV3DQueue.cpp",
        "\twhile (conn->q.head != NULL) {\n",
        "\twhile (false) {\n",
        True,
        "",
        "fail",
    ),
    "a node is left on the list after a kill": (
        "DtvV3DQueue.cpp",
        "\tdtv_v3d_kq_waiter_remove(&w);\n"
        "\tIOLockUnlock(fQueueLock);\n"
        "\treturn ret;\n}\n\nint\ndtv_v3d_kq_take_error",
        "\tif (ret == kIOReturnSuccess) {\n"
        "\t\tdtv_v3d_kq_waiter_remove(&w);\n"
        "\t}\n\tIOLockUnlock(fQueueLock);\n"
        "\treturn ret;\n}\n\nint\ndtv_v3d_kq_take_error",
        True,
        "quick=2",
        "fail",
    ),
    "a job's end that forgets the submitter waiting for a place is not woken": (
        "DtvV3DQueue.cpp",
        "\tif (w->kind == DTV_V3D_KQ_WAIT_PLACE) {\n",
        "\tif (w->kind == DTV_V3D_KQ_WAIT_PLACE) {\n\t\treturn false;\n",
        True,
        "quick=2",
        "watchdog",
    ),
    "a wait for a key is not woken": (
        "DtvV3DQueue.cpp",
        "\treturn dtv_v3d_kq_ended(w->conn, w->what, w->which, w->seq);\n}",
        "\treturn w->what != DTV_V3D_KQ_KEY &&\n"
        "\t    dtv_v3d_kq_ended(w->conn, w->what, w->which, w->seq);\n}",
        True,
        "quick=2",
        "watchdog",
    ),
    # The wake-ups of the isolated tests (a) to (g) of dtv_v3d_queue_threads.cpp, each
    # with nobody else moving, so that no killer or close can mask a forgotten wake-up.
    "DTV_V3D_KQ_ALL is never ended": (
        "DtvV3DQueue.cpp",
        "\tcase DTV_V3D_KQ_ALL:\n\t\tbreak;\n\t}\n"
        "\treturn dtv_v3d_queue_all_ended(&dtv_v3d_kq, seq);",
        "\tcase DTV_V3D_KQ_ALL:\n\t\treturn false;\n\t}\n"
        "\treturn dtv_v3d_queue_all_ended(&dtv_v3d_kq, seq);",
        True,
        "quick=2",
        "watchdog",
    ),
    "DTV_V3D_KQ_FREED is never ended": (
        "DtvV3DQueue.cpp",
        "\tcase DTV_V3D_KQ_FREED:\n\t\treturn conn->q.bo_head == NULL;",
        "\tcase DTV_V3D_KQ_FREED:\n\t\treturn false;",
        True,
        "quick=2",
        "watchdog",
    ),
    "dtv_v3d_kq_finish's node is never due": (
        "DtvV3DQueue.cpp",
        "\treturn dtv_v3d_kq_ended(w->conn, w->what, w->which, w->seq);\n}",
        "\treturn w->which != w->seq &&\n"
        "\t    dtv_v3d_kq_ended(w->conn, w->what, w->which, w->seq);\n}",
        True,
        "quick=2",
        "watchdog",
    ),
    "the wake-up after reap() is removed": (
        "DtvV3DQueue.cpp",
        "\t\t\tdtv_v3d_kq_wake_nodes(false);\n"
        "\t\t}\n"
        "\t\tpicked = dtv_v3d_queue_pick(&dtv_v3d_kq, dtv_v3d_kq_now_ns());",
        "\t\t}\n\t\tpicked = dtv_v3d_queue_pick(&dtv_v3d_kq, dtv_v3d_kq_now_ns());",
        True,
        "quick=2",
        "watchdog",
    ),
    "DTV_V3D_KQ_CONN waits for an empty connection": (
        "DtvV3DQueue.cpp",
        "\t\treturn dtv_v3d_queue_conn_ended(&conn->q, which < seq ? which : seq);",
        "\t\treturn dtv_v3d_queue_conn_ended(&conn->q, UINT64_MAX);",
        True,
        "quick=2",
        "fail",
    ),
    "a close wakes only the nodes whose wait has ended": (
        "DtvV3DQueue.cpp",
        "\tjob = dtv_v3d_queue_cancel(&dtv_v3d_kq, &conn->q);\n\tdtv_v3d_kq_wake_nodes(true);",
        "\tjob = dtv_v3d_queue_cancel(&dtv_v3d_kq, &conn->q);\n\tdtv_v3d_kq_wake_nodes(false);",
        True,
        "quick=2",
        "fail",
    ),
    "the bound on passed is removed": (
        "DtvV3DQueue.cpp",
        "\t\treturn place && w->passed >= DTV_V3D_QUEUE_BATCH;\n",
        "\t\treturn false;\n",
        True,
        "quick=2",
        "fail",
    ),
    # The slices (dtvgpu_slice=N): the queue's side of "again".  The model has the step, and
    # the test of it one at a time (test_again_in_turn).
    "the slot of a job that answered again is freed": (
        "dtv_v3d_queue.c",
        "\t\tjob->state = DTV_V3D_QUEUE_QUEUED;\n\t\tq->running = NULL;\n",
        "\t\tjob->state = DTV_V3D_QUEUE_QUEUED;\n\t\tq->job[job->slot] = NULL;\n"
        "\t\tq->running = NULL;\n",
        False,
        "",
        "model",
    ),
    "a job between two slices is served before the others": (
        "dtv_v3d_queue.c",
        "\t\tjob->state = DTV_V3D_QUEUE_QUEUED;\n\t\tq->running = NULL;\n",
        "\t\tjob->state = DTV_V3D_QUEUE_QUEUED;\n\t\tjob->conn->turn = 0;\n"
        "\t\tq->running = NULL;\n",
        False,
        "",
        "model",
    ),
    "a job whose connection closed runs its slices still": (
        "dtv_v3d_queue.c",
        "\tif (!conn->closed) {\n\t\t/* The running job is its connection's head still",
        "\tif (conn->closed || true) {\n\t\t/* The running job is its connection's head still",
        False,
        "",
        "model",
    ),
    "the end of a slice does not move the clock of the idle time": (
        "dtv_v3d_queue.c",
        "\t\tq->running = NULL;\n\t\tq->last_end = now;\n\t\treturn NULL;\n",
        "\t\tq->running = NULL;\n\t\treturn NULL;\n",
        False,
        "",
        "model",
    ),
    "a job dropped at the end of a slice wakes nobody": (
        "DtvV3DQueue.cpp",
        "\t\t\twake = picked->conn->closed;\n",
        "\t\t\twake = false;\n",
        True,
        "slice=1",
        "watchdog",
    ),
}
SLICE_MUTATIONS = (
    "the slot of a job that answered again is freed",
    "a job between two slices is served before the others",
    "a job whose connection closed runs its slices still",
    "the end of a slice does not move the clock of the idle time",
    "a job dropped at the end of a slice wakes nobody",
)
# The same, of the overlap: "overlap=1" is what the threads are given.
OVERLAP_MUTATIONS = {
    "the job binned early is not the next": (
        "dtv_v3d_queue.c",
        "\tbest = q->early != NULL ? q->early : dtv_v3d_queue_next(q, NULL);\n",
        "\tbest = dtv_v3d_queue_next(q, NULL);\n",
        False,
        "",
        "model",
    ),
    "a job is binned beside one that asks for a clean": (
        "dtv_v3d_queue.c",
        "!q->running->lets_bin || ",
        "",
        False,
        "",
        "model",
    ),
    "a job that waits for another than the running one is binned early": (
        "dtv_v3d_queue.c",
        "\t\tif (waits != 0u) {\n\t\t\treturn true;\n",
        "\t\tif (waits != 0u && over == NULL) {\n\t\t\treturn true;\n",
        False,
        "",
        "model",
    ),
    "a bin goes past a present that holds the queue": (
        "dtv_v3d_queue.c",
        "q->early_busy = q->early != NULL && q->holds == 0u;",
        "q->early_busy = q->early != NULL;",
        False,
        "",
        "model",
    ),
    "the freed BOs wait for ever": (
        "dtv_v3d_queue.c",
        "\tif (q->row >= DTV_V3D_QUEUE_ROW) {\n",
        "\tif (false) {\n",
        False,
        "",
        "model",
    ),
    "a job that comes under a render is not told of": (
        "DtvV3DQueue.cpp",
        "\t\tnudge = dtv_v3d_kq_nudges();\n",
        "",
        True,
        "overlap=1",
        "fail",
    ),
}
MUTATIONS |= OVERLAP_MUTATIONS


@pytest.mark.parametrize("name", MUTATIONS)
def test_a_bug_put_in_is_caught(queue_dir: Path, tmp_path: Path, name: str) -> None:
    file, right, wrong, threads, quick, how = MUTATIONS[name]
    if name in OVERLAP_MUTATIONS and OVERLAP not in (queue_dir / "dtv_v3d_queue.h").read_text():
        pytest.skip("the patches do not have the overlap")
    if name in SLICE_MUTATIONS and SLICE not in (queue_dir / "dtv_v3d_queue.h").read_text():
        pytest.skip("the patches do not have the slices")
    mutant = tmp_path / "mutant"
    shutil.copytree(queue_dir, mutant)
    source = (mutant / file).read_text()
    assert source.count(right) == 1, f"{file} no longer holds what this mutation changes"
    (mutant / file).write_text(source.replace(right, wrong))
    build(mutant, tmp_path / "test", ADDRESS, threads)
    extra = [quick] if quick else []
    if how == "model":
        assert run([str(tmp_path / "test"), "20000", "1", "2", "3", *extra]).returncode != 0
    elif how == "watchdog":
        # STUCK=2: no killer, which would also wake a thread whose wake-up was forgotten.
        ran = run([str(tmp_path / "test"), "3000", "1", "2", *extra])
        assert ran.returncode == 2 and "sleeps for ever" in ran.stdout, ran.stdout[-2000:]
    else:
        assert any(
            run([str(tmp_path / "test"), "3000", str(seed), *extra]).returncode != 0
            for seed in range(1, 6)
        )
