"""GLCoreIR -> AIR with Apple's own converter, on this Mac.

``tools/gpu/metal/glcoreir.m`` converts the GLCoreIR blobs that macOS's OpenGL over Metal
(AppleMetalOpenGLRenderer, used when ``dtvgl=1`` names our accelerator) puts in a
function's ``-bitcodeData`` into AIR, calling Apple's own converter in-process
(libGLDPlugin32023.dylib over GPUCompiler's libLLVM.dylib; study:
``build/scratch/gl-re/NOTES.md``). This test drives it through
``tests/glcoreir_host.m``, which is compiled together with ``glcoreir.m``:

- ``capture`` makes a CGL context on this Mac, draws a fixed-function ``glBegin``
  triangle and a GLSL 1.20 triangle, and captures each function's ``bitcodeData`` (by
  swizzling ``-[_MTLDevice newFunctionWithGLCoreIR:inputsDescription:functionType:]``)
  and the fragment plugin data (by swizzling ``-[MTLRenderPipelineDescriptorInternal
  newSerializedFragmentDataWithFlags:options:]``). The blobs are generated at test
  time; nothing Apple is committed.
- ``convert`` runs ONE conversion per process (the converter is Apple's private plugin
  and does not tolerate repeated conversions of one blob in a process) and writes the
  AIR out.

The converted AIR is then run through our translator with ``v3d-dryrun`` (packed into a
minimal .metallib by this file, because both converted modules name their entry
``__main`` and Xcode's ``metallib`` refuses the pair -- and refuses AIR 2.3.0 besides).
Two things are measured about the converter on the macOS 27.0.1 host and encoded here:

- It reads its plugin data as a fixed-size structure and does not stop at the length it
  is handed. ``glcoreir.m`` therefore copies the data into a zero-padded buffer; without
  that the outcome depends on the heap (a static 16-byte zero array crashed the vertex
  conversion outright during this study). The determinism test guards the padding.
- With a safely sized buffer, 16 zero bytes as the fragment's plugin data do NOT fail
  the conversion on this build: the output is byte-identical to the conversion with the
  descriptor's serialized data (identical md5 over repeated fresh-process runs). The
  study saw ``FS NULL with zero pd``; what follows the buffer in memory decided that,
  and the padding now defines it as zeros. The zero-plugin-data test therefore asserts
  what is stable -- the conversion never crashes the process -- and prints which world
  we are in. The load-bearing mutation proof is the unconverted blob: the translator
  refuses it with ``reader: not LLVM bitcode`` while it reads the converted AIR.

Skips cleanly when not on an arm64 Mac, when the two converter dylibs cannot be
dlopen()ed, or when there is no clang. The v3d-dryrun tests skip when it is not built.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import ctypes
import os
import platform
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "glcoreir_host.m"
GLCOREIR_SOURCE = ROOT / "tools" / "gpu" / "metal" / "glcoreir.m"
LLVM_DYLIB = Path(
    "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib"
)
PLUGIN_DYLIB = Path(
    "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/"
    "libGLDPlugin32023.dylib"
)
DRYRUN_CANDIDATES = [
    ROOT / "build" / "gpu" / "host-v3d" / "v3d-dryrun",
    Path.home() / "dev" / "darwin-pi5" / "build" / "gpu" / "host-v3d" / "v3d-dryrun",
]

NO_CONTEXT = 77  # glcoreir_host.m: this machine makes no legacy OpenGL context
PROGRAMS = ("ff", "glsl120")
CONVERSIONS = [(prog, stage) for prog in PROGRAMS for stage in ("vertex", "fragment")]

BITCODE_MAGICS = (b"\xde\xc0\x17\x0b", b"BC\xc0\xde")  # 0x0B17C0DE wrapper, raw module


def dlopenable(path: Path) -> bool:
    """The dylibs live in the dyld shared cache, not on disk: dlopen, don't stat."""
    try:
        ctypes.CDLL(str(path))
        return True
    except OSError:
        return False


pytestmark = [
    pytest.mark.skipif(
        platform.system() != "Darwin" or platform.machine() != "arm64",
        reason="the converter dylibs are macOS arm64 only",
    ),
    pytest.mark.skipif(
        not (dlopenable(LLVM_DYLIB) and dlopenable(PLUGIN_DYLIB)),
        reason="Apple's GLCoreIR converter dylibs cannot be dlopen()ed on this Mac",
    ),
    pytest.mark.skipif(shutil.which("xcrun") is None, reason="no xcrun: clang is Xcode's"),
]


def dryrun_binary() -> Path | None:
    for candidate in DRYRUN_CANDIDATES:
        if candidate.is_file():
            return candidate
    return None


def run(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        args, capture_output=True, text=True, errors="replace", timeout=300, check=False
    )


@pytest.fixture(scope="module")
def host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """Compile tests/glcoreir_host.m together with tools/gpu/metal/glcoreir.m."""
    clang = run(["xcrun", "--sdk", "macosx", "-f", "clang"]).stdout.strip()
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    out = tmp_path_factory.mktemp("glcoreir") / "glcoreir_host"
    done = run(
        [
            clang,
            "-isysroot",
            sdk,
            "-fno-objc-arc",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(GLCOREIR_SOURCE.parent),
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "OpenGL",
            "-lobjc",
            str(HOST_SOURCE),
            str(GLCOREIR_SOURCE),
            "-o",
            str(out),
        ]
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return out


@pytest.fixture(scope="module")
def captured(host: Path, tmp_path_factory: pytest.TempPathFactory) -> dict[str, dict[str, Path]]:
    """Draw both programs on this Mac and capture the blobs and the fragment plugin data."""
    out = tmp_path_factory.mktemp("glcap")
    done = run([str(host), "capture", str(out)])
    if done.returncode == NO_CONTEXT:
        pytest.skip("no accelerated OpenGL context on this machine (a CI runner has no GPU)")
    assert done.returncode == 0, done.stdout + done.stderr
    files: dict[str, dict[str, Path]] = {prog: {} for prog in PROGRAMS}
    for line in done.stdout.splitlines():
        if not line.startswith("CAPTURE "):
            continue
        match = re.fullmatch(
            r"CAPTURE prog=(\S+) stage=(\S+) file=(\S+) bytes=(\d+)(?: tag=(\d+))?", line
        )
        assert match, f"unparsed capture line: {line!r}\n{done.stdout}"
        prog, stage, path, size = (
            match.group(1),
            match.group(2),
            match.group(3),
            int(match.group(4)),
        )
        assert size > 0, line
        files[prog][stage] = Path(path)
    for prog in PROGRAMS:
        assert set(files[prog]) == {"vertex", "fragment", "fragment-pd"}, files[prog]
    # The draws themselves must have happened: the renderer only makes GLCoreIR
    # functions for a real draw, and a black pixel means the capture caught nothing.
    pixels = re.findall(r"DRAW prog=(\S+) pixel=(\d+),(\d+),(\d+),(\d+)", done.stdout)
    assert len(pixels) == len(PROGRAMS), done.stdout
    for _prog, r, g, b, _a in pixels:
        assert (int(r), int(g), int(b)) != (0, 0, 0), done.stdout
    return files


def convert(
    host: Path, blob: Path, stage: str, pd: Path | None, outprefix: Path
) -> tuple[int, str]:
    done = run(
        [
            str(host),
            "convert",
            str(blob),
            stage,
            str(pd) if pd is not None else "-",
            str(outprefix),
        ]
    )
    return done.returncode, done.stdout + done.stderr


def assert_bitcode(path: Path) -> bytes:
    data = path.read_bytes()
    assert len(data) > 256, f"{path} is only {len(data)} bytes"
    assert data[:4] in BITCODE_MAGICS, f"{path} does not begin with bitcode magic: {data[:4].hex()}"
    return data


@pytest.mark.parametrize(("prog", "stage"), CONVERSIONS)
def test_conversion_produces_bitcode(
    host: Path,
    captured: dict[str, dict[str, Path]],
    tmp_path: Path,
    prog: str,
    stage: str,
) -> None:
    blob = captured[prog][stage]
    pd = captured[prog]["fragment-pd"] if stage == "fragment" else None
    outprefix = tmp_path / f"{prog}-{stage}"
    rc, log = convert(host, blob, stage, pd, outprefix)
    assert rc == 0, log
    match = re.search(r"tag=(\d+)", log)
    assert match and 1 <= int(match.group(1)) <= 4, f"not a GLCoreIR tag: {log}"
    assert "ok=1" in log, log
    assert_bitcode(outprefix.with_suffix(".air"))
    if stage == "fragment":
        # The reflection object answers this data; the converter returned 82 bytes of
        # it for every fragment conversion measured on this build.
        plist = outprefix.with_suffix(".plist")
        assert plist.is_file() and plist.stat().st_size > 0, log


def test_conversion_is_deterministic(
    host: Path, captured: dict[str, dict[str, Path]], tmp_path: Path
) -> None:
    """The same blob converted twice answers the same module.

    This is what the zero-padded plugin data buffer in dtv_glcoreir_to_air buys: without
    it the converter reads past the plugin data and the heap decides the outcome.
    """
    blob = captured["ff"]["fragment"]
    pd = captured["ff"]["fragment-pd"]
    first = tmp_path / "first"
    second = tmp_path / "second"
    for outprefix in (first, second):
        rc, log = convert(host, blob, "fragment", pd, outprefix)
        assert rc == 0, log
    assert first.with_suffix(".air").read_bytes() == second.with_suffix(".air").read_bytes()


def test_apple_length_prefix_is_stripped(
    host: Path, captured: dict[str, dict[str, Path]], tmp_path: Path
) -> None:
    """A bitcodeData that still carries Apple's u32 length is stripped, and converts the same.

    On this build -bitcodeData already drops the length (the blob begins with the tag),
    so this exercises the defensive path in dtv_glcoreir_payload for a build that keeps
    it: the prefixed blob must convert to the very same module.
    """
    blob = captured["ff"]["fragment"].read_bytes()
    prefixed = tmp_path / "prefixed.bin"
    prefixed.write_bytes(struct.pack("<I", len(blob)) + blob)
    pd = captured["ff"]["fragment-pd"]
    plain_out = tmp_path / "plain"
    prefixed_out = tmp_path / "prefixed"
    rc, log = convert(host, captured["ff"]["fragment"], "fragment", pd, plain_out)
    assert rc == 0, log
    rc, log = convert(host, prefixed, "fragment", pd, prefixed_out)
    assert rc == 0, log
    assert "stripped=1" in log, log
    plain = plain_out.with_suffix(".air").read_bytes()
    assert plain == prefixed_out.with_suffix(".air").read_bytes()


# --- v3d-dryrun: our translator on the converted AIR ---------------------------------------

requires_dryrun = pytest.mark.skipif(
    dryrun_binary() is None,
    reason="v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d",
)


def rename_fragment_entry(data: bytes) -> bytes:
    """Give the fragment module's entry a name distinct from the vertex module's.

    Both converted modules name their entry ``__main`` (and their internal function
    ``#internal_main``), so a container holding both cannot be looked up by name: the
    first match would answer for both stages. The names live in the module's string
    table as plain bytes -- the last ``__main`` occurrence (an earlier one, when
    present, sits inside the embedded bplist plugin return data) -- and every reference
    points at the string by offset, so a same-length replacement renames the function
    everywhere. ``__main`` -> ``__frag``, ``#internal_main`` -> ``#internal_frag``.
    """
    out = bytearray(data)
    occurrences = [m.start() for m in re.finditer(b"__main", bytes(out))]
    assert occurrences, "the converted module names no __main entry"
    at = occurrences[-1]
    out[at : at + 6] = b"__frag"
    internal = [m.start() for m in re.finditer(b"#internal_main", bytes(out))]
    assert len(internal) == 1, f"#internal_main occurrences: {internal}"
    out[internal[0] : internal[0] + 14] = b"#internal_frag"
    return bytes(out)


def field(tag: bytes, value: bytes) -> bytes:
    return tag + struct.pack("<H", len(value)) + value


def metallib_entry(name: str, ftype: int, module_off: int, module_size: int) -> bytes:
    body = field(b"NAME", name.encode() + b"\0") + field(b"TYPE", bytes([ftype]))
    body += field(b"MDSZ", struct.pack("<Q", module_size))
    body += field(b"OFFT", b"\0" * 16 + struct.pack("<Q", module_off))
    body += b"ENDT" + struct.pack("<H", 0)
    return struct.pack("<I", 4 + len(body)) + body


def pack_metallib(modules: list[tuple[str, int, bytes]], out: Path) -> None:
    """Write a minimal MTLB container (the format tools/gpu/dryrun/draw.c reads).

    Xcode's own ``metallib`` will not pack these modules: it refuses two entries named
    ``__main`` and, besides, expects AIR 1.8 where the converter emits 2.3.0.
    """
    code = b"".join(module[2] for module in modules)
    offsets = []
    at = 0
    for module in modules:
        offsets.append(at)
        at += len(module[2])
    entries = b"".join(
        metallib_entry(module[0], module[1], offsets[i], len(module[2]))
        for i, module in enumerate(modules)
    )
    functions = struct.pack("<I", len(modules)) + entries
    header = bytearray(0x58)
    header[0:4] = b"MTLB"
    struct.pack_into("<HH", header, 4, 0x8001, 2)
    code_off = 0x58 + len(functions)
    struct.pack_into("<Q", header, 0x10, code_off + len(code))
    struct.pack_into("<Q", header, 0x18, 0x58)
    struct.pack_into("<Q", header, 0x48, code_off)
    struct.pack_into("<Q", header, 0x50, len(code))
    out.write_bytes(bytes(header) + functions + code)


def dryrun(pair: Path, vertex: str, fragment: str) -> subprocess.CompletedProcess[str]:
    binary = dryrun_binary()
    assert binary is not None
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}
    env.update(V3D_DEBUG="cl", NIR_DEBUG="novalidate")
    return subprocess.run(
        [str(binary), str(pair), vertex, fragment],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=300,
        check=False,
        env=env,
    )


@pytest.fixture(scope="module")
def converted_pairs(
    host: Path, captured: dict[str, dict[str, Path]], tmp_path_factory: pytest.TempPathFactory
) -> dict[str, Path]:
    """Convert both programs' stages and pack each pair into a .metallib."""
    out = tmp_path_factory.mktemp("pairs")
    pairs = {}
    for prog in PROGRAMS:
        prefixes = {}
        for stage in ("vertex", "fragment"):
            prefix = out / f"{prog}-{stage}"
            pd = captured[prog]["fragment-pd"] if stage == "fragment" else None
            rc, log = convert(host, captured[prog][stage], stage, pd, prefix)
            assert rc == 0, log
            prefixes[stage] = prefix
        vertex = prefixes["vertex"].with_suffix(".air").read_bytes()
        fragment = rename_fragment_entry(prefixes["fragment"].with_suffix(".air").read_bytes())
        pair = out / f"{prog}.metallib"
        pack_metallib([("__main", 0, vertex), ("__frag", 1, fragment)], pair)
        pairs[prog] = pair
    return pairs


@requires_dryrun
@pytest.mark.parametrize("prog", PROGRAMS)
def test_translator_reads_the_converted_air(converted_pairs: dict[str, Path], prog: str) -> None:
    """The translator accepts the converted modules; the exact outcome is printed.

    What v3d-dryrun does with the pair on this build: both stages translate (the
    refusal it prints names the translated vertex interface -- ``attrib_0, float4`` --
    which only exists once the module was read), and then refuses the pipeline because
    dryrun configures no vertex descriptor while the GL vertex shader reads
    attribute 0. That refusal is dryrun's shape, not the AIR's; a full compile to V3D
    instructions needs a vertex layout dryrun's command line cannot give.
    """
    done = dryrun(converted_pairs[prog], "__main", "__frag")
    log = done.stdout + done.stderr
    print(f"\n--- v3d-dryrun {prog} (rc={done.returncode}) ---\n{log.strip()[-2000:]}")
    assert "not LLVM bitcode" not in log, log
    assert "reader:" not in log, log


@requires_dryrun
def test_mutation_unconverted_blob_is_refused(
    captured: dict[str, dict[str, Path]], tmp_path: Path
) -> None:
    """Mutation proof: without the conversion the translator refuses the very same blobs.

    The raw GLCoreIR blobs packed as modules are refused with the exact sentence the
    device used to refuse GL pipelines with; the converted AIR of the same blobs is
    read (test_translator_reads_the_converted_air). Reverting the conversion -- handing
    the translator the blob as bitcodeData gives it -- restores the refusal.
    """
    pair = tmp_path / "raw.metallib"
    pack_metallib(
        [
            ("rawvert", 0, captured["ff"]["vertex"].read_bytes()),
            ("rawfrag", 1, captured["ff"]["fragment"].read_bytes()),
        ],
        pair,
    )
    done = dryrun(pair, "rawvert", "rawfrag")
    log = done.stdout + done.stderr
    print(f"\n--- v3d-dryrun on the UNCONVERTED blobs (rc={done.returncode}) ---\n{log.strip()}")
    assert done.returncode != 0, log
    assert "not LLVM bitcode" in log, log


def test_mutation_zero_plugin_data(
    host: Path, captured: dict[str, dict[str, Path]], tmp_path: Path
) -> None:
    """The task's mutation: 16 zero bytes as the fragment's plugin data.

    On this build (macOS 27.0.1, compiler generation 32023) that conversion SUCCEEDS
    and answers a module byte-identical to the one the descriptor's serialized data
    produces -- the converter reads its plugin data past the length it is handed, and
    with the zero-padded buffer the tail is zeros either way (measured: identical md5
    over repeated fresh-process runs; a corrupted tail instead crashes the plugin
    deterministically). The study saw ``FS NULL with zero pd`` with an unpadded
    buffer. What is asserted here is what holds in both worlds: the conversion never
    crashes the process (a signal returncode would mean the padding regressed), and a
    refusal carries a sentence.
    """
    zeros = tmp_path / "zeros16.bin"
    zeros.write_bytes(b"\0" * 16)
    outprefix = tmp_path / "mutated"
    rc, log = convert(host, captured["ff"]["fragment"], "fragment", zeros, outprefix)
    print(
        f"\n--- fragment conversion with 16 zero bytes of plugin data (rc={rc}) ---\n{log.strip()}"
    )
    assert rc >= 0, f"the conversion crashed the process (signal {-rc}): {log}"
    if rc == 0:
        assert_bitcode(outprefix.with_suffix(".air"))
    else:
        match = re.search(r"ok=0 why=(.+)", log)
        assert match and match.group(1).strip(), log
