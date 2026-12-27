"""The user side of the HEVC decoder of the Raspberry Pi 5 (``tools/video/hevc``), on a Mac.

Pectin's front end, engine and VideoToolbox provider are linked into the programs of
``tests/video`` with the kernel's service played in the process (``standin.c``: every argument
is checked against ``kexts/DtvGraphics/dtv_hevc_uapi.h``, and a job "decodes" by writing the
picture Apple's software decoder gave for the same sample into the decoder's columns). A stream
made by ffmpeg and x265 is decoded once by Apple's software decoder (the reference), then by
ours; every picture must come back once, with the reference's MD5 and in its order.

- ``session_host``: whole ``VTDecompressionSession`` s: plain, asynchronous, a jump at a key
  picture, a session closed while jobs run, ten sessions at once, no service, a refused open (a
  Sandbox), and the kernel's faults (``MH_ERROR`` on a job, a job never answered, ``MH_DEAD``):
  the software decoder takes over and the pictures stay right.
- ``engine_host``: the engine under a client of the test, for an arm64e process, where CoreMedia
  authenticates a decoder's table with discriminators ``dtv_vt_spi.h`` does not carry (the
  board's kernel turns the authentication into plain moves, ADR 0023).
- Pectin's three tests (the sizes, the context writer's SHA-256, the SAND converter) and its
  proof of the private interface (``vt_spi_host.c``).
- ``hevc-probe`` against Apple's own decoders, its checksums against ffmpeg's framemd5.
- The constructor of the plug-in: what it costs, and ``DTV_HEVC=0``.

No test here opens a window or reaches WindowServer, and none may: every program runs under
``sandbox-exec`` with WindowServer's services refused, and refuses to run without that
(``guard.h``).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import os
import platform
import re
import shutil
import statistics
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak

ROOT = Path(__file__).resolve().parents[1]
VIDEO = ROOT / "tools" / "video"
HEVC = VIDEO / "hevc"
TESTS = ROOT / "tests" / "video"
KEXTS_UAPI = ROOT / "kexts" / "DtvGraphics" / "dtv_hevc_uapi.h"
SANDBOX = (
    "(version 1)(allow default)"
    '(deny file-write* (literal "/dev/console"))'
    "(deny mach-lookup"
    ' (global-name-regex #"[Ww]indow[Ss]erver")'
    ' (global-name-regex #"CARenderServer")'
    ' (global-name-regex #"CoreDisplay"))'
)
CONTEXTS_SHA256 = "54275254834fd5f567a91b9a421090b597b3dc8b226cddf354bf04d9a8e46d1d"
HEVC_SOURCES = (
    "lib/hevc_layout.c",
    "lib/decoder.c",
    "lib/params.c",
    "lib/slice.c",
    "lib/emit.c",
    "src/provider.c",
    "src/engine.c",
    "src/kept.c",
    "src/software.c",
    "src/sand.c",
    "src/kern_dtv.c",
    "plugin/hook.c",
)
LIB = [HEVC / name for name in HEVC_SOURCES[:5]]
SRC = [HEVC / name for name in HEVC_SOURCES[5:11]]
FRAMEWORKS = ["-framework", "CoreFoundation", "-framework", "CoreMedia", "-framework", "CoreVideo"]

pytestmark = [
    pytest.mark.skipif(
        platform.system() != "Darwin" or platform.machine() != "arm64",
        reason="VideoToolbox, CoreMedia and CoreVideo of an arm64 Mac",
    ),
    pytest.mark.skipif(
        shutil.which("xcrun") is None or shutil.which("sandbox-exec") is None,
        reason="needs Xcode's clang and sandbox-exec",
    ),
]

FFMPEG = shutil.which("ffmpeg")

# name: (size, frames, pixel format, x265 parameters of its own, the sample entry)
STREAMS = {
    "small8": ("320x176", 75, "yuv420p", "slices=2:wpp=1", "hvc1"),
    "small10": ("320x176", 75, "yuv420p10le", "tile-columns=1:wpp=0", "hvc1"),
    "small8_gop15": (
        "320x176",
        45,
        "yuv420p",
        "bframes=8:b-adapt=2:keyint=15:min-keyint=15",
        "hvc1",
    ),
    "small8_hev1": ("320x176", 75, "yuv420p", "repeat-headers=1", "hev1"),
    # coded 1920x1088 (min-cu-size=32), a conformance window of 8 rows: 1080 is shown
    "big8": ("1920x1080", 61, "yuv420p", "min-cu-size=32:slices=3:wpp=1", "hvc1"),
    "big10": ("1920x1080", 61, "yuv420p10le", "min-cu-size=32", "hvc1"),
    "small12": ("320x176", 20, "yuv420p12le", "", "hvc1"),  # Main 12: ours refuses it
}
X265 = "bframes=3:b-adapt=1:keyint=30:min-keyint=30:scenecut=0:log-level=error"
DECODABLE = [name for name in STREAMS if name not in ("small12", "small8_hev1")]
ALL = list(STREAMS)


def run(cmd: list[str], timeout: int = 300) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=ROOT,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=timeout,
        check=False,
    )


def built(cmd: list[str], output: Path) -> Path:
    done = run(cmd)
    assert done.returncode == 0, f"{' '.join(str(c) for c in cmd)} failed:\n{done.stderr[-4000:]}"
    return output


def sandboxed(program: Path, *args: str, timeout: int = 600, env: dict[str, str] | None = None):
    return subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, str(program), *args],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=timeout,
        check=False,
        env={**os.environ, **(env or {})},
    )


def clang_flags(sanitize: bool = False, arch: str = "arm64") -> list[str]:
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    flags = [
        "-isysroot",
        sdk,
        "-target",
        f"{arch}-apple-macos13.0",
        "-std=gnu11",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-O1",
        "-g",
        "-fvisibility=hidden",
        f"-I{TESTS}",
        f"-I{VIDEO}",
        f"-I{HEVC / 'src'}",
        f"-I{HEVC / 'lib'}",
    ]
    if arch == "arm64e":
        flags.append("-mcpu=cortex-a76+pauth")
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    return flags


@pytest.fixture(scope="module")
def clang() -> str:
    return run(["xcrun", "--sdk", "macosx", "-f", "clang"]).stdout.strip()


@pytest.fixture(scope="module")
def streams(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The test streams, made by ffmpeg and x265 when they are there."""
    if FFMPEG is None:
        pytest.skip("ffmpeg with libx265 makes the streams")
    out = tmp_path_factory.mktemp("hevc-streams")
    for name, (size, frames, pix, own, tag) in STREAMS.items():
        target = out / f"{name}.mp4"
        if target.exists():
            continue
        done = run(
            [
                FFMPEG,
                "-hide_banner",
                "-loglevel",
                "error",
                "-y",
                "-f",
                "lavfi",
                "-i",
                f"testsrc2=size={size}:rate=30",
                "-frames:v",
                str(frames),
                "-pix_fmt",
                pix,
                "-c:v",
                "libx265",
                "-preset",
                "veryfast",
                "-x265-params",
                f"{X265}:{own}" if own else X265,
                "-tag:v",
                tag,
                str(target),
            ]
        )
        assert done.returncode == 0, f"{name}: {done.stderr[-2000:]}"
    return out


def names(folder: Path, which: list[str]) -> list[str]:
    return [str(folder / f"{name}.mp4") for name in which]


# ---- Pectin's tests ------------------------------------------------------------------------------


def test_layout(clang: str, tmp_path: Path) -> None:
    """hfe_sizes over every size the decoder takes (Pectin's tests/hevc/layout.c)."""
    program = tmp_path / "layout"
    built(
        [
            clang,
            *clang_flags(),
            "-O2",
            str(TESTS / "layout.c"),
            str(HEVC / "lib/hevc_layout.c"),
            "-o",
            str(program),
        ],
        program,
    )
    done = sandboxed(program)
    assert done.returncode == 0, done.stdout + done.stderr


def test_contexts(clang: str, tmp_path: Path) -> None:
    """The CABAC context writer's commands, by the SHA-256 Pectin's Makefile pins."""
    program = tmp_path / "contexts"
    built(
        [
            clang,
            *clang_flags(),
            "-O2",
            "-Wl,-dead_strip",
            str(TESTS / "contexts.c"),
            "-o",
            str(program),
        ],
        program,
    )
    raw = subprocess.run([str(program)], capture_output=True, timeout=120, check=False).stdout
    assert hashlib.sha256(raw).hexdigest() == CONTEXTS_SHA256


def test_sand(clang: str, tmp_path: Path) -> None:
    """The SAND converter against a plain per-sample version, then its time for a picture."""
    program = tmp_path / "sand"
    built(
        [
            clang,
            *clang_flags(),
            "-O2",
            "-fobjc-arc",
            str(TESTS / "sand.m"),
            str(HEVC / "src/sand.c"),
            "-framework",
            "CoreVideo",
            "-framework",
            "CoreFoundation",
            "-o",
            str(program),
        ],
        program,
    )
    checked = sandboxed(program, "4000", "check")
    assert checked.returncode == 0, checked.stdout + checked.stderr
    assert "4000 random pictures" in checked.stdout and "nothing touched outside" in checked.stdout
    timed = sandboxed(program, "200")
    assert timed.returncode == 0, timed.stdout + timed.stderr
    for line in timed.stdout.splitlines():
        print(line)
    # one thread, 1920x1080 of 8 bits: memory-bound already (6 MiB moved)
    (median,) = re.findall(
        r"1920x1080  8 bit, bands of 1080 rows: median ([0-9.]+) ms", timed.stdout
    )
    assert float(median) < 4.0, timed.stdout


def test_vt_spi_host(clang: str, tmp_path: Path) -> None:
    """dtv_vt_spi.h against the VideoToolbox of this Mac: the proof of the private interface."""
    if ak.virtual_mac():
        pytest.skip("VideoToolbox opens no session of ours in a virtual Mac")
    program = tmp_path / "vt_spi_host"
    built(
        [
            clang,
            *clang_flags(),
            "-O2",
            str(TESTS / "vt_spi_host.c"),
            "-framework",
            "CoreFoundation",
            "-framework",
            "CoreMedia",
            "-framework",
            "CoreVideo",
            "-framework",
            "VideoToolbox",
            "-o",
            str(program),
        ],
        program,
    )
    done = sandboxed(program)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "started 1 decoded 2 emitted 2 given 2 width 64" in done.stdout


# ---- the plug-in's constructor -------------------------------------------------------------------


def _timed(program: Path, bundle: Path) -> float:
    done = sandboxed(program, str(bundle))
    assert done.returncode == 0, done.stdout + done.stderr
    (ms,) = re.findall(r"the plug-in came in ([0-9.]+) ms", done.stdout)
    return float(ms)


def test_hook_constructor(clang: str, streams: Path, tmp_path: Path) -> None:
    """What the plug-in costs a program, and DTV_HEVC=0.

    dyld's work is the bundle without hook.c; the constructor is the difference. On this Mac the
    closure of CoreFoundation brings VideoToolbox with it (81 images before the plug-in, 390
    after), so the constructor always ends in the entries: there is no process with the plug-in
    and without VideoToolbox here to be measured, and the walk of the images alone was measured
    apart (0.03 ms for 390 images; 1.5 ms by dladdr, as Pectin's did).
    """
    out = tmp_path / "hook"
    out.mkdir()
    flags = [*clang_flags(), "-O2"]
    objects = []
    for source in HEVC_SOURCES:
        obj = out / f"{Path(source).stem}.o"
        built([clang, *flags, "-c", str(HEVC / source), "-o", str(obj)], obj)
        objects.append(str(obj))
    made = {}
    for name, objs in (("plug-in", objects), ("without hook.c", objects[:-1])):
        bundle = out / f"{name.replace(' ', '_').replace('.', '')}.bundle"
        built(
            [
                clang,
                *flags,
                "-bundle",
                *objs,
                "-framework",
                "IOKit",
                "-framework",
                "CoreFoundation",
                "-o",
                str(bundle),
            ],
            bundle,
        )
        made[name] = bundle
        run(["codesign", "--force", "--sign", "-", str(bundle)])
    loader = out / "hookload"
    built([clang, *flags, str(TESTS / "hookload.c"), "-o", str(loader)], loader)
    loader_vt = out / "hookload_vt"
    built(
        [
            clang,
            *flags,
            "-DHAS_VIDEOTOOLBOX",
            str(TESTS / "hookload.c"),
            str(VIDEO / "hevcread.c"),
            *FRAMEWORKS,
            "-framework",
            "VideoToolbox",
            "-o",
            str(loader_vt),
        ],
        loader_vt,
    )

    medians = {}
    for name, bundle in made.items():
        times = [_timed(loader, bundle) for _ in range(21)]
        medians[name] = statistics.median(times)
        print(f"hookload: {name}: median {medians[name]:.3f} ms of dlopen, min {min(times):.3f}")
    constructor = medians["plug-in"] - medians["without hook.c"]
    print(f"hookload: the constructor: {constructor:.3f} ms")
    assert constructor < 8.0, medians

    hev1 = str(streams / "small8_hev1.mp4")
    done = sandboxed(loader_vt, str(made["plug-in"]), hev1)
    assert done.returncode == 0 and "the decoder is registered" in done.stdout, done.stdout
    done = sandboxed(loader_vt, str(made["plug-in"]), hev1, env={"DTV_HEVC": "0"})
    assert done.returncode == 0 and "the decoder is not registered" in done.stdout, done.stdout


# ---- hevc-probe ----------------------------------------------------------------------------------


def _pictures(text: str) -> dict[float, str]:
    return {
        float(at): md5
        for at, md5 in re.findall(
            r"picture \d+ at ([0-9.]+) s: \S+ \d+x\d+ md5 ([0-9a-f]{32})", text
        )
    }


def _framemd5(path: Path, pixel: str) -> dict[float, str]:
    assert FFMPEG is not None
    done = run(
        [
            FFMPEG,
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            str(path),
            "-pix_fmt",
            pixel,
            "-f",
            "framemd5",
            "-",
        ]
    )
    assert done.returncode == 0, done.stderr[-2000:]
    scale = re.search(r"#tb 0: (\d+)/(\d+)", done.stdout)
    assert scale
    num, den = int(scale[1]), int(scale[2])
    pictures = {}
    for line in done.stdout.splitlines():
        if line and not line.startswith("#"):
            fields = [field.strip() for field in line.split(",")]
            pictures[round(int(fields[2]) * num / den, 6)] = fields[-1]  # as the probe prints
    return pictures


@pytest.fixture(scope="module")
def probe(clang: str, tmp_path_factory: pytest.TempPathFactory) -> Path:
    """hevc-probe with the flags scripts/build-metal-macos.sh gives it (arm64 slice)."""
    program = tmp_path_factory.mktemp("hevc-probe") / "hevc-probe"
    built(
        [
            clang,
            "-isysroot",
            run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip(),
            "-target",
            "arm64-apple-macos13.0",
            "-std=gnu11",
            "-fno-objc-arc",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            str(VIDEO / "hevcprobe.c"),
            str(VIDEO / "hevcread.c"),
            str(VIDEO / "picture_md5.c"),
            *FRAMEWORKS,
            "-framework",
            "VideoToolbox",
            "-framework",
            "Metal",
            "-lobjc",
            "-o",
            str(program),
        ],
        program,
    )
    return program


@pytest.mark.parametrize("name", DECODABLE)
def test_probe_apple_decoders(probe: Path, streams: Path, name: str) -> None:
    """hevc-probe on Apple's own decoders: hardware and software give ffmpeg's framemd5."""
    path = streams / f"{name}.mp4"
    runs = [
        sandboxed(probe, str(path), "--md5"),
        sandboxed(probe, str(path), "--md5", "--software"),
    ]
    for done in runs:
        assert done.returncode == 0, done.stdout + done.stderr
        assert "decoder: UsingHardwareAcceleratedVideoDecoder = " in done.stdout
        assert re.search(r"pictures \d+ for \d+ samples given, 0 failed", done.stdout), done.stdout
        assert "processor: user" in done.stdout and "pictures a second" in done.stdout
    hardware, software = (_pictures(done.stdout) for done in runs)
    assert hardware and hardware == software
    assert FFMPEG, "ffmpeg is here: the streams were made with it"
    depth = "10" if "10" in name else "8"
    assert hardware == _framemd5(path, "yuv420p10le" if depth == "10" else "yuv420p")


def test_probe_options(probe: Path, streams: Path, tmp_path: Path) -> None:
    """--frames, --rate (the samples at the pace of their times), and files it cannot read."""
    small = str(streams / "small8.mp4")
    done = sandboxed(probe, small, "--md5", "--frames", "5")
    assert done.returncode == 0 and "pictures 5 for" in done.stdout, done.stdout
    assert len(_pictures(done.stdout)) == 5
    done = sandboxed(probe, small, "--rate", timeout=120)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "pace: 75 pictures" in done.stdout, done.stdout
    (late,) = re.findall(r"(\d+) late", done.stdout)
    assert int(late) <= 3, done.stdout
    garbage = tmp_path / "garbage.mp4"
    garbage.write_bytes(b"not a file of boxes at all" * 8)
    done = sandboxed(probe, str(garbage))
    assert done.returncode == 2 and "not a file of boxes" in done.stdout
    fragmented = tmp_path / "fragmented.mp4"
    data = (streams / "small8.mp4").read_bytes()
    at = data.index(b"moov")
    fragmented.write_bytes(data[:at] + b"\0\0\0\x08moof" + data[at:])
    done = sandboxed(probe, str(fragmented))
    assert done.returncode == 2 and "fragmented" in done.stdout, done.stdout


# ---- the harnesses -------------------------------------------------------------------------------


def _harness(clang: str, out: Path, sanitize: bool, arch: str, which: str) -> Path:
    program = out / f"{which}_host"
    built(
        [
            clang,
            *clang_flags(sanitize, arch),
            str(TESTS / f"{which}_host.c"),
            str(TESTS / "standin.c"),
            str(TESTS / "reference.c"),
            str(VIDEO / "hevcread.c"),
            str(VIDEO / "picture_md5.c"),
            *[str(path) for path in (*LIB, *SRC)],
            *FRAMEWORKS,
            "-framework",
            "VideoToolbox",
            "-o",
            str(program),
        ],
        program,
    )
    run(["codesign", "--force", "--sign", "-", str(program)])
    return program


@pytest.fixture(scope="module")
def session_host(clang: str, tmp_path_factory: pytest.TempPathFactory) -> Path:
    return _harness(clang, tmp_path_factory.mktemp("hevc-session"), False, "arm64", "session")


MODES = {
    "everything": [],
    "no service": ["--no-service"],
    "refused open": ["--refuse-open"],
    "MH_ERROR on a job": ["--fault", "E", "7", "--only", "fault"],
    "a job never answered": ["--fault", "H", "7", "--only", "fault"],
    "MH_DEAD": ["--fault", "D", "7", "--only", "fault"],
}


@pytest.mark.parametrize("mode", MODES, ids=list(MODES))
def test_session_harness(session_host: Path, streams: Path, mode: str) -> None:
    """The decoder behind whole sessions, with the kernel's service, or without it."""
    done = sandboxed(session_host, *MODES[mode], *names(streams, ALL))
    assert done.returncode == 0, done.stdout[-6000:] + done.stderr[-2000:]
    assert "failures 0" in done.stdout and "FAIL" not in done.stdout
    # "stand-in: refused:" would be an argument the interface does not allow
    assert "stand-in: refused:" not in done.stdout and "stand-in: left:" not in done.stdout
    if mode == "everything":
        for line in done.stdout.splitlines():
            if line.startswith("session_host:") and " ten: " in line:
                print(line)
        assert re.search(r"ten: 10 of 10 sessions right", done.stdout)


def test_session_harness_sanitizers(clang: str, streams: Path, tmp_path: Path) -> None:
    """The same under the address and undefined behaviour sanitizers (VideoToolbox accepts them)."""
    program = _harness(clang, tmp_path, True, "arm64", "session")
    for mode in (
        "everything",
        "MH_ERROR on a job",
        "a job never answered",
        "MH_DEAD",
        "refused open",
    ):
        done = sandboxed(program, *MODES[mode], *names(streams, ALL), timeout=900)
        assert done.returncode == 0, f"{mode}:\n{done.stdout[-6000:]}{done.stderr[-4000:]}"
        assert "failures 0" in done.stdout and "FAIL" not in done.stdout
        assert "Sanitizer" not in done.stderr and "runtime error" not in done.stderr


def test_engine_harness(clang: str, streams: Path, tmp_path: Path) -> None:
    """The engine under a client of the test, in arm64 and in arm64e.

    In an arm64e process VideoToolbox cannot instantiate a decoder of ours (EXC_ARM_PAC_FAIL in
    CoreMedia's CMDerivedObjectCreate: the discriminators dtv_vt_spi.h does not carry), so the
    engine, kern_dtv.c, sand.c and software.c are driven below the provider there.
    """
    files = names(streams, ALL)
    for arch, sanitize in (("arm64", False), ("arm64", True), ("arm64e", False)):
        (tmp_path / arch).mkdir(exist_ok=True)
        program = _harness(clang, tmp_path / arch, sanitize, arch, "engine")
        for fault in ([], ["--fault", "E", "7"], ["--fault", "H", "7"], ["--fault", "D", "7"]):
            done = sandboxed(program, *fault, *(files if not fault else files[:1] + files[4:5]))
            assert done.returncode == 0, (
                f"{arch} {fault}:\n{done.stdout[-4000:]}{done.stderr[-4000:]}"
            )
            assert "failures 0" in done.stdout and "FAIL" not in done.stdout
            assert "Sanitizer" not in done.stderr and "runtime error" not in done.stderr
        done = sandboxed(program, *files)
        assert done.stdout.count("every one the reference's, in its order") == len(DECODABLE) + 1
