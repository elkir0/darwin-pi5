"""A shader translated once is found on the disk by the next process (dtvmetal_aircache=1).

``tools/gpu/air/air_cache.c`` keeps what ``air_to_nir`` gives -- the NIR and the interface -- in
Mesa's disk cache. Two programs look at it:

- ``tests/air_cache_entry_host.c``, with the address and undefined-behaviour sanitizers and Mesa's
  assertions: an entry read back is what was stored, to the last field; one that is cut, changed, of
  another version, or whose counts lie under a good hash is a miss; and the key changes with each
  thing a translation depends on;
- ``tests/air_cache_host.c``, over ``libdtv-air.dylib`` and softpipe: pipelines of each kind, made
  and run by one process after another over one cache directory. What the second finds is counted,
  and what it computes and draws has to be, byte for byte, what a process with no cache does.

``v3d-dryrun`` then compares what the GPU would be told (V3D_DEBUG=cl) for a shader read back.

Skipped without the Mesa tree of ``bash scripts/build-mesa.sh --host-v3d`` (the softpipe-only one
has no disk cache) or the Metal toolchain. Never commit, copy or print an Apple shader.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import resource
import shlex
import shutil
import signal
import struct
import subprocess
import tempfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import air_variants as av
from tests import test_air_variant_cache as variant_cache

TREE = "mesa-host-v3d"
SOURCES = ("air_to_nir.c", "air_metal.c")
DRAWING_HOST = ak.ROOT / "tests" / "air_cache_host.c"
ENTRY_HOST = ak.ROOT / "tests" / "air_cache_entry_host.c"
DRYRUN = ak.ROOT / "build" / "gpu" / "host-v3d" / "v3d-dryrun"
QUARTZCORE = Path(
    "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"
)
# the generic shader CoreAnimation draws with while a configuration's own pipeline is made
# (tests/test_air_variant_specialize.py)
CONSTANTS_GENERIC = "0=1 3=0 4=1 5=1 " + " ".join(f"{i}=1" for i in range(7, 28))
SANITIZE = ("-fsanitize=address,undefined", "-fno-sanitize-recover=all")
# the archives of the host build that the translator's own objects need, in link order
ARCHIVES = (
    "src/compiler/nir/libnir.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
    "src/c11/impl/libmesa_util_c11.a",
)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

constant bool k_bool [[function_constant(0)]];
constant char k_char [[function_constant(1)]];
constant ushort k_ushort [[function_constant(2)]];
constant int k_int [[function_constant(3)]];
constant uint k_uint [[function_constant(4)]];
constant float k_float [[function_constant(5)]];
constant half k_half [[function_constant(6)]];
constant float4 k_float4 [[function_constant(7)]];
constant bool2 k_bool2 [[function_constant(8)]];
constant long k_long [[function_constant(9)]];
constant int4 k_int4 [[function_constant(10)]];
constant bool has_float = is_function_constant_defined(k_float);

kernel void typed(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                  uint i [[thread_position_in_grid]])
{
    float v = in[i];
    if (k_bool)
        v += 1.0;
    v += k_char * 2.0 + k_ushort * 3.0 + k_int * 5.0 + k_uint * 7.0;
    v += has_float ? k_float : 100.0;
    v += k_half * 0.5 + k_float4[i & 3];
    v += (k_bool2.x ? 0.125 : 0.0) + (k_bool2.y ? 0.25 : 0.0);
    v += float(k_long >> 33) + k_int4[i & 3] * 11.0;
    out[i] = v;
}

[[visible]] float twice(float x) { return x * 2.0; }
[[visible]] float cube(float x) { return x * x * x; }
[[visible]] float shape(float x);

kernel void linked(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                   uint i [[thread_position_in_grid]])
{
    out[i] = shape(in[i]);
}

constant float table[8] = {1, 5, 2, 8, 3, 9, 4, 7};

kernel void tabled(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],
                   uint i [[thread_position_in_grid]])
{
    out[i] = in[i] + table[uint(in[i] * 4.0) & 7];
}

struct Members {
    device const float *data [[id(0)]];
    float gain [[id(1)]];
};

kernel void members(constant Members &m [[buffer(2)]], device float *out [[buffer(1)]],
                    uint i [[thread_position_in_grid]])
{
    out[i] = m.data[i] * m.gain;
}

struct Staged {
    float4 a [[attribute(0)]];
};

kernel void staged(Staged s [[stage_in]], device float4 *out [[buffer(1)]],
                   uint i [[thread_position_in_grid]])
{
    out[i] = s.a * 2.0 + 1.0;
}

struct Corner {
    float4 position [[position]];
    float2 uv;
    float3 more;
};

vertex Corner corner(uint vid [[vertex_id]], constant float *in [[buffer(0)]])
{
    float2 c = float2((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0);
    if (k_bool)
        c *= 0.5;
    return {float4(c, 0.0, 1.0), c * 0.5 + in[3], float3(in[1], in[2], c.x)};
}

fragment float4 paint(Corner in [[stage_in]], constant float *b [[buffer(0)]])
{
    return float4(in.uv, in.more.z * b[2], k_float);
}

/* (a framebuffer fetch: the translation of this one has a note) */
fragment float4 over(Corner in [[stage_in]], float4 below [[color(0)]])
{
    return below * 0.5 + float4(in.uv, 0.0, 1.0);
}
"""

# a value for each constant of `typed`, as Metal stores it
CONSTANTS = {
    0: struct.pack("<B", 1),
    1: struct.pack("<b", -2),
    2: struct.pack("<H", 3),
    3: struct.pack("<i", -7),
    4: struct.pack("<I", 5),
    5: struct.pack("<f", 0.5),
    6: struct.pack("<e", 0.5),
    7: struct.pack("<4f", 1, 2, 3, 4),
    8: struct.pack("<2B", 0, 1),
    9: struct.pack("<q", 4 << 33),
    10: struct.pack("<4i", 1, 2, 3, 4),
}
OTHERS = {
    0: struct.pack("<B", 0),
    1: struct.pack("<b", 2),
    2: struct.pack("<H", 0x103),
    3: struct.pack("<i", 7),
    4: struct.pack("<I", 6),
    5: struct.pack("<f", -0.75),
    6: struct.pack("<e", 2.0),
    7: struct.pack("<4f", 1, 2, 3, 5),  # (the last component, past the first 64 bits)
    8: struct.pack("<2B", 1, 1),
    9: struct.pack("<q", 5 << 33),
    10: struct.pack("<4i", 1, 2, 3, 5),
}


def typed(constants: dict[int, bytes]) -> str:
    return "compute typed.bc typed " + " ".join(f"c={i}:{b.hex()}" for i, b in constants.items())


# (a pipeline, how many translations it takes)
JOBS = [
    (typed(CONSTANTS), 1),
    (typed({}), 1),
    ("compute tabled.bc tabled", 1),
    ("compute linked.bc linked link=twice:twice.bc", 1),
    ("compute linked.bc linked link=cube:cube.bc", 1),
    ("compute members.bc members argbuf", 1),
    ("compute staged.bc staged stage_in=31 threads=8", 1),  # MTLAttributeFormatFloat4
    ("compute staged.bc staged stage_in=30 threads=8", 1),  # Float3
    ("draw corner.bc corner paint.bc paint", 2),
    ("draw corner.bc corner c=0:01 paint.bc paint c=5:0000803e", 2),
    ("draw corner.bc corner over.bc over", 1),  # (this vertex stage is in memory)
]
TRANSLATIONS = sum(count for _, count in JOBS)


def clean_env() -> dict[str, str]:
    prefixes = ("RWA_", "MESA_", "NIR_", "AIR_", "V3D_")
    return {k: v for k, v in os.environ.items() if not k.startswith(prefixes)}


def cached(cache: Path) -> dict[str, str]:
    return {
        "RWA_SHADER_CACHE": "1",
        "RWA_AIR_CACHE": "1",
        "RWA_SHADER_CACHE_DIR": str(cache),
    }


@dataclass(frozen=True)
class Ran:
    results: bytes
    jobs: list[tuple[str, int, int]]  # name, from the disk, made
    disk: int
    made: int
    log: str


@dataclass(frozen=True)
class Host:
    program: Path
    modules: Path
    out: Path

    def run(
        self,
        jobs: list[str] | None = None,
        env: dict[str, str] | None = None,
        prefix: tuple[str, ...] = (),
        **popen: object,
    ) -> Ran:
        with tempfile.TemporaryDirectory(dir=self.out) as made:
            listed = Path(made) / "jobs"
            listed.write_text("".join(f"{j}\n" for j in jobs or [job for job, _ in JOBS]))
            done = subprocess.run(
                [*prefix, str(self.program), str(listed)],
                cwd=self.modules,
                env={**clean_env(), "RWA_SOFTWARE": "1", **(env or {})},
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
                **popen,
            )
            assert done.returncode == 0, done.stdout[-2000:] + done.stderr[-2000:]
            total = re.search(r"total disk (\d+) [\d.]+ ms made (\d+) [\d.]+ ms", done.stdout)
            each = re.findall(r"job (\S+) disk (\d+) made (\d+) ms", done.stdout)
            assert total, done.stdout
            return Ran(
                b"".join(map(bytes.fromhex, re.findall(r"^result (\w+)$", done.stdout, re.M))),
                [(name, int(disk), int(count)) for name, disk, count in each],
                int(total[1]),
                int(total[2]),
                done.stderr,
            )


@pytest.fixture(scope="module")
def modules(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_metal()
    out = tmp_path_factory.mktemp("aircache")
    ak.cut_bitcode(ak.compile_metal(SHADERS, out, "shaders"), out)
    return out


@pytest.fixture(scope="module")
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.patched_library(tmp_path_factory, *SOURCES, tree_name=TREE)


@pytest.fixture(scope="module")
def host(library: Path, modules: Path, tmp_path_factory: pytest.TempPathFactory) -> Host:
    out = tmp_path_factory.mktemp("aircache_host")
    return Host(ak.build_harness(library, out, DRAWING_HOST), modules, out)


@pytest.fixture(scope="module")
def without(host: Host) -> Ran:
    """What a process with no cache computes and draws."""
    ran = host.run()
    assert (ran.disk, ran.made) == (0, TRANSLATIONS)
    return ran


def item_files(cache: Path) -> list[Path]:
    """The cache's entries: a directory of two hex digits each, as Mesa lays them out."""
    return sorted(p for p in cache.rglob("??/*") if p.is_file())


# ---- from one process to the next ---------------------------------------------


class TestTheNextProcess:
    def test_finds_every_translation(self, host: Host, without: Ran, tmp_path: Path) -> None:
        first = host.run(env=cached(tmp_path / "cache"))
        assert (first.disk, first.made) == (0, TRANSLATIONS)
        second = host.run(env=cached(tmp_path / "cache"))
        assert (second.disk, second.made) == (TRANSLATIONS, 0)
        assert [disk for _, disk, _ in second.jobs] == [count for _, count in JOBS]
        assert first.results == second.results == without.results
        # what each pipeline gives is something, and not what its neighbour gives
        assert len({without.results[i : i + 256] for i in range(0, 8 * 256, 256)}) == 8
        assert second.log == without.log

    def test_off_unless_asked(self, host: Host, without: Ran, tmp_path: Path) -> None:
        """Neither switch alone keeps anything."""
        for switch in ("RWA_SHADER_CACHE", "RWA_AIR_CACHE"):
            cache = tmp_path / switch
            for _ in range(2):
                ran = host.run(env={switch: "1", "RWA_SHADER_CACHE_DIR": str(cache)})
                assert (ran.disk, ran.made) == (0, TRANSLATIONS)
                assert ran.results == without.results
            assert not cache.exists() or item_files(cache) == []

    def test_constants_do_not_share(self, host: Host, tmp_path: Path) -> None:
        """Each constant of each type changed alone: another translation, another result."""
        asked = [CONSTANTS, *({**CONSTANTS, i: other} for i, other in OTHERS.items())]
        asked += [{k: v for k, v in CONSTANTS.items() if k != i} for i in CONSTANTS]
        jobs = [typed(constants) for constants in asked]
        alone = host.run(jobs)
        first = host.run(jobs, cached(tmp_path / "cache"))
        second = host.run(jobs, cached(tmp_path / "cache"))
        assert (first.disk, first.made) == (0, len(jobs))
        assert (second.disk, second.made) == (len(jobs), 0)
        assert alone.results == first.results == second.results
        changed = (1 + len(OTHERS)) * 256
        assert len({alone.results[i : i + 256] for i in range(0, changed, 256)}) == changed // 256

    def test_environment_does_not_share(self, host: Host, tmp_path: Path) -> None:
        env = cached(tmp_path / "cache")
        # (softpipe does not take the narrow scratch AIR_NARROW_SCRATCH leaves in the others)
        jobs = ["compute tabled.bc tabled", "draw corner.bc corner paint.bc paint"]
        assert host.run(jobs, env).made == 3
        for name in ("AIR_DEMOTE", "AIR_NARROW_SCRATCH", "AIR_LOOP_CAP"):
            assert host.run(jobs, {**env, name: "1"}).made == 3, name
            assert host.run(jobs, {**env, name: "1"}).disk == 3, name
        assert host.run(jobs, env).disk == 3

    def test_another_build_does_not_share(
        self,
        host: Host,
        without: Ran,
        tmp_path: Path,
        monkeypatch: pytest.MonkeyPatch,
    ) -> None:
        """A translator with one byte changed, over the same Mesa: its library has another
        LC_UUID, which names the cache's entries."""
        changed = tmp_path / "air"
        shutil.copytree(ak.AIR_INCLUDE, changed)
        source = (changed / "air_to_nir.c").read_text()
        old = "the framebuffer fetch reads its layer"
        assert source.count(old) == 1
        (changed / "air_to_nir.c").write_text(source.replace(old, old.replace("the", "The")))
        monkeypatch.setattr(ak, "AIR_INCLUDE", changed)
        library = ak.build_patched_library(tmp_path / "lib", *SOURCES, tree_name=TREE)
        assert library is not None
        other = Host(ak.build_harness(library, tmp_path, DRAWING_HOST), host.modules, tmp_path)

        env = cached(tmp_path / "cache")
        assert host.run(env=env).made == TRANSLATIONS
        ran = other.run(env=env)
        assert (ran.disk, ran.made) == (0, TRANSLATIONS)
        assert ran.results == without.results
        assert other.run(env=env).disk == host.run(env=env).disk == TRANSLATIONS

    def test_several_at_once(self, host: Host, without: Ran, tmp_path: Path) -> None:
        """Processes that write the same entries at the same time."""
        env = cached(tmp_path / "cache")
        with ThreadPoolExecutor(6) as pool:
            for ran in pool.map(lambda _: host.run(env=env), range(12)):
                assert ran.results == without.results
                assert ran.disk + ran.made == TRANSLATIONS
        assert host.run(env=env).disk == TRANSLATIONS


# ---- entries that are not whole -----------------------------------------------


def payload_at(item: bytes) -> int:
    """Where an item's compressed bytes start: after the driver's keys (a version byte, the
    driver's id and the GPU's name with their NULs, a pointer's size, 8 bytes of flags), the
    metadata's type, the CRC and the size (tests/test_shader_cache.py)."""
    at = item.index(b"\0", 1) + 1
    at = item.index(b"\0", at) + 1 + 1 + 8 + 4
    return at + 8


def rewrap(path: Path, change: object) -> None:
    """Change an entry inside Mesa's own wrapping, whose CRC then holds."""
    item = path.read_bytes()
    at = payload_at(item)
    crc, size = struct.unpack_from("<II", item, at - 8)
    assert crc == ~zlib.crc32(item[at:]) & 0xFFFFFFFF
    data = bytearray(zlib.decompress(item[at:]))
    assert len(data) == size and data[:4] == b"DTVA"
    data = change(data)
    packed = zlib.compress(bytes(data), 9)
    path.write_bytes(
        item[: at - 8] + struct.pack("<II", ~zlib.crc32(packed) & 0xFFFFFFFF, len(data)) + packed
    )


def flipped(at: int) -> object:
    def change(data: bytearray) -> bytearray:
        data[at] ^= 0x10
        return data

    return change


DAMAGE = {
    "the first byte of the NIR": flipped(-8),
    "a byte of the interface": flipped(60),
    "the hash": flipped(20),
    "a size": flipped(41),
    "another version": flipped(4),
    "another magic": flipped(0),
    "a short one": lambda data: data[: len(data) // 2],
    "a very short one": lambda data: data[:7],
    "an empty one": lambda data: data[:0],
}


class TestDamagedEntries:
    @pytest.mark.parametrize("how", DAMAGE)
    def test_a_miss_and_then_repaired(
        self, how: str, host: Host, without: Ran, tmp_path: Path
    ) -> None:
        env = cached(tmp_path / "cache")
        host.run(env=env)
        items = item_files(tmp_path / "cache")
        assert len(items) == TRANSLATIONS
        for path in items:
            rewrap(path, DAMAGE[how])
        ran = host.run(env=env)
        assert (ran.disk, ran.made) == (0, TRANSLATIONS)
        assert ran.results == without.results
        # said once, however many they are
        assert ran.log.count("translation is damaged") == 1, ran.log
        # and written again: Mesa's cache leaves a file that is there alone
        again = host.run(env=env)
        assert (again.disk, again.made) == (TRANSLATIONS, 0)
        assert again.results == without.results
        assert "damaged" not in again.log

    def test_a_file_mesa_refuses(self, host: Host, without: Ran, tmp_path: Path) -> None:
        env = cached(tmp_path / "cache")
        host.run(env=env)
        for i, path in enumerate(item_files(tmp_path / "cache")):
            item = path.read_bytes()
            path.write_bytes([item[:-3], item[:10], item[:-1] + b"\xff\0", b""][i % 4])
        ran = host.run(env=env)
        assert (ran.disk, ran.made) == (0, TRANSLATIONS)
        assert ran.results == without.results
        assert host.run(env=env).disk == TRANSLATIONS


class TestNowhereToWrite:
    def test_no_directory(self, host: Host, without: Ran, tmp_path: Path) -> None:
        """A directory that cannot be made, one that cannot be written, and a file."""
        closed, plain = tmp_path / "closed", tmp_path / "file"
        closed.mkdir(mode=0o500)
        plain.write_text("not a directory")
        for where in (Path("/usr/dtv-air-cache"), closed, plain, plain / "below"):
            for _ in range(2):
                ran = host.run(env=cached(where))
                assert (ran.disk, ran.made) == (0, TRANSLATIONS), where
                assert ran.results == without.results
        assert plain.read_text() == "not a directory"

    def test_a_full_disk(self, host: Host, without: Ran, tmp_path: Path) -> None:
        """No byte can be written to a file: what write() answers then is EFBIG, not ENOSPC, and
        it is as much of an error."""
        env = cached(tmp_path / "cache")
        host.run(env=env)
        items = item_files(tmp_path / "cache")
        for path in items:
            path.unlink()

        def full() -> None:
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))

        ran = host.run(env=env, preexec_fn=full)
        assert (ran.disk, ran.made) == (0, TRANSLATIONS)
        assert ran.results == without.results
        assert [p for p in item_files(tmp_path / "cache") if p.stat().st_size] == []
        ran = host.run(env=env)
        assert (ran.disk, ran.made) == (0, TRANSLATIONS)
        assert host.run(env=env).disk == TRANSLATIONS

    @pytest.mark.skipif(shutil.which("sandbox-exec") is None, reason="no sandbox-exec")
    @pytest.mark.parametrize("what", ["file-write*", "file-read* file-write*"])
    def test_a_sandbox(self, what: str, host: Host, without: Ran, tmp_path: Path) -> None:
        cache = Path(os.path.realpath(tmp_path)) / "cache"
        env = cached(cache)
        rule = f'(version 1)(allow default)(deny {what} (subpath "{cache}"))'
        box = ("sandbox-exec", "-p", rule)
        for _ in range(2):
            ran = host.run(env=env, prefix=box)
            assert (ran.disk, ran.made) == (0, TRANSLATIONS)
            assert ran.results == without.results
        host.run(env=env)
        ran = host.run(env=env, prefix=box)
        assert ran.results == without.results
        assert ran.disk + ran.made == TRANSLATIONS


# ---- an entry and a key, alone ------------------------------------------------


def build_entry_host(tree: Path) -> Path:
    """tests/air_cache_entry_host.c with every file of the translator, all of it instrumented.
    Kept, as ``build_patched_library`` keeps its own, under a hash of what it is made of."""
    entries = json.loads((tree / "compile_commands.json").read_text())
    ours = [e for e in entries if "/libair.a.p/" in e["output"]]
    names = sorted({Path(e["file"]).name for e in ours} | {"air_cache.c"})
    parts = [ENTRY_HOST, Path(__file__), *sorted(ak.AIR_INCLUDE.glob("*.h"))]
    parts += [ak.AIR_INCLUDE / name for name in names]
    key = hashlib.sha256(b"".join(p.read_bytes() for p in parts) + str(tree).encode())
    out = Path(tempfile.gettempdir()) / "dtv-patched-air" / f"cache-{key.hexdigest()[:16]}"
    program = out / "air_cache_entry_host"
    if program.is_file():
        return program
    out.mkdir(parents=True, exist_ok=True)
    # the tree's own flags for a file of this archive, without its files
    words = shlex.split(ours[0]["command"])
    drop = ("-o", "-MF", "-MQ")
    flags = [
        word
        for word, before in zip(words, ["", *words], strict=False)
        if before not in drop and word not in (*drop, "-MD", "-c") and not word.endswith(".c")
    ]
    # this directory's headers before the tree's copy of them
    flags[1:1] = ["-I", str(ak.AIR_INCLUDE)]
    flags += [*SANITIZE, "-g", "-O1"]

    def build(source: Path) -> Path:
        obj = out / f"{source.name}.o"
        extra = []
        if source.name in ("air_cache.c", ENTRY_HOST.name):
            # (Mesa's own headers are not clean under -Wextra)
            clean = ("unused-parameter", "sign-compare", "missing-field-initializers")
            extra = ["-Wextra", "-Werror", *(f"-Wno-{warning}" for warning in clean)]
        done = subprocess.run(
            [*flags, *extra, "-c", str(source), "-o", str(obj)],
            cwd=tree,
            capture_output=True,
            text=True,
            check=False,
        )
        assert done.returncode == 0, done.stderr[-4000:]
        return obj

    with ThreadPoolExecutor() as pool:
        objects = list(pool.map(build, [ENTRY_HOST, *(ak.AIR_INCLUDE / n for n in names)]))
    linker = [words[0] + "++", *SANITIZE]
    if "-isysroot" in words:
        linker += ["-isysroot", words[words.index("-isysroot") + 1]]
    made = out / "linked"
    done = subprocess.run(
        [*linker, *map(str, objects), *(str(tree / a) for a in ARCHIVES), "-lm", "-lz"]
        + ["-o", str(made)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-4000:]
    made.rename(program)
    return program


@pytest.fixture(scope="module")
def entries() -> Path:
    tree = ak.mesa_host_tree(TREE)
    if tree is None:
        pytest.skip(ak.PATCHED_HINT)
    return build_entry_host(tree)


def check(program: Path, *args: object) -> str:
    done = subprocess.run(
        [str(program), *(str(a) for a in args)],
        env={**clean_env(), "UBSAN_OPTIONS": "print_stacktrace=1"},
        capture_output=True,
        text=True,
        errors="replace",
        timeout=60,
        check=False,
    )
    assert "Sanitizer" not in done.stderr, done.stderr[-4000:]
    assert done.returncode == 0 and "all as expected" in done.stdout, (
        done.stdout[-3000:] + done.stderr[-3000:]
    )
    return done.stdout


class TestAnEntry:
    def test_every_field(self, entries: Path) -> None:
        check(entries, "fields")

    @pytest.mark.parametrize(
        ("name", "constants"),
        [
            ("typed", ["0=1", "5=0x3f000000", "9=0x800000000"]),
            ("tabled", []),
            ("members", []),
            ("staged", []),
            ("corner", ["0=1"]),
            ("paint", []),
            ("over", []),
        ],
    )
    def test_a_function(
        self, name: str, constants: list[str], entries: Path, modules: Path
    ) -> None:
        said = check(entries, "module", modules / f"{name}.bc", name, *constants)
        # what each is here for
        assert name != "tabled" or "32 bytes of constant data" in said, said
        assert name != "over" or ", 1 notes" in said, said

    def test_apples_functions(self, entries: Path, tmp_path: Path) -> None:
        """Every function of QuartzCore's own library, read where it is: once with the constants
        at zero and once with the ones the generic shader has."""
        if not QUARTZCORE.is_file():
            pytest.skip("no QuartzCore library on this machine")
        listed = tmp_path / "functions"
        listed.write_text(
            "".join(f"{f.offset} {f.size} {f.name}\n" for f in av.functions(QUARTZCORE))
        )
        for constants in ([], CONSTANTS_GENERIC.split()):
            said = check(entries, "functions", QUARTZCORE, listed, *constants)
            count = re.search(r"(\d+) functions, (\d+) not translated", said)
            assert count and int(count[1]) > 100, said

    def test_the_key(self, entries: Path, modules: Path) -> None:
        check(entries, "keys", modules / "typed.bc", "typed")

    def test_every_field_is_named(self) -> None:
        """A field added to a structure where it was padding changes no size, so no assertion of
        air_cache.c fails: its name has to be there, in the function of its structure."""
        header = re.sub(r"/\*.*?\*/", "", (ak.AIR_INCLUDE / "nir_air.h").read_text(), flags=re.S)
        source = (ak.AIR_INCLUDE / "air_cache.c").read_text()

        def body(text: str, start: str) -> str:
            at = text.index(start)
            end = text.index("\n}", at)
            return text[at:end]

        looked = 0
        for structure, function in {
            "air_sampler_state": "io_sampler_state(struct",
            "air_resource": "io_resource(struct",
            "air_varying": "io_varying(struct",
            "air_vertex_attribute": "io_attribute(struct",
            "air_shader_info": "io_info(struct",
            "air_constant_value": "key_constants(struct",
            "air_linked_function": "\nair_translation_key(",
            "air_to_nir_options": "\nair_translation_key(",
        }.items():
            fields = body(header, f"struct {structure} {{")
            # the two structures declared inside air_shader_info, each with its own function
            for inner, own in (
                ("air_argbuf_set_layout", "io_argbuf_set(struct"),
                ("air_argbuf_value", "io_argbuf_value(struct"),
            ):
                found = re.search(rf"struct {inner} \{{(.*?)\}}", fields, re.S)
                if found:
                    for field in re.findall(r"(\w+)(?:\[\d+\])?\s*[,;]", found[1]):
                        assert f"->{field}" in body(source, own), f"{inner}.{field}"
                        looked += 1
                    fields = fields.replace(found[0], "struct inner")
            for field in re.findall(r"(\w+)(?:\[\d+\])?\s*[,;]", fields):
                assert re.search(rf"->{field}\b", body(source, function)), f"{structure}.{field}"
                looked += 1
        assert looked > 90

    def test_every_variable_is_known(self) -> None:
        """A variable of the environment that the translator reads is in the key, or only prints."""
        printing = {"AIR_FIELD_DEBUG", "AIR_LIVE_DEBUG", "AIR_SPEC_DEBUG", "AIR_TIME"}
        tree = ak.mesa_host_tree(TREE)
        if tree is None:
            pytest.skip(ak.PATCHED_HINT)
        entries = json.loads((tree / "compile_commands.json").read_text())
        names = {Path(e["file"]).name for e in entries if "/libair.a.p/" in e["output"]}
        read = set()
        for name in names:
            text = (ak.AIR_INCLUDE / name).read_text()
            read |= set(re.findall(r'(?:getenv|_option)\("(\w+)"', text))
            assert "sysctl" not in text, f"{name} reads a boot argument"
        source = (ak.AIR_INCLUDE / "air_cache.c").read_text()
        listed = source[source.index("translation_env[] = {") :]
        counted = set(re.findall(r'"(\w+)"', listed[: listed.index("};")]))
        assert read - printing == counted


# ---- the GPU's driver ---------------------------------------------------------


@pytest.fixture(scope="module")
def dryrun(library: Path, tmp_path_factory: pytest.TempPathFactory) -> Path:
    if not DRYRUN.is_file():
        pytest.skip("v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d")
    out = tmp_path_factory.mktemp("dryrun")
    shutil.copy(library, out / library.name)
    return Path(shutil.copy(DRYRUN, out / DRYRUN.name))


def gpu(dryrun: Path, *args: object, **env: str) -> subprocess.CompletedProcess[str]:
    done = subprocess.run(
        [str(dryrun), *(str(a) for a in args)],
        env={**clean_env(), "NIR_DEBUG": "novalidate", **env},
        capture_output=True,
        text=True,
        errors="replace",
        timeout=300,
        check=False,
    )
    assert done.returncode == 0, done.stderr[-4000:]
    return done


def keep_translations_only(cache: Path) -> int:
    """Take the backend's own entries out of a cache, so that it compiles again."""
    kept = 0
    for path in item_files(cache):
        item = path.read_bytes()
        if zlib.decompress(item[payload_at(item) :])[:4] == b"DTVA":
            kept += 1
        else:
            path.unlink()
    return kept


class TestTheGpusDriver:
    def test_the_same_program(self, dryrun: Path, modules: Path, tmp_path: Path) -> None:
        """What the V3D compiles from a translation read back is what it compiles from a fresh
        one, instruction for instruction."""
        cache = tmp_path / "cache"
        library = modules / "shaders.metallib"
        for fragment in ("paint", "over"):
            args = (library, "corner", fragment)
            debug = {"V3D_DEBUG": "cl,qpu"}  # (which is in the keys of Mesa's cache)
            env = {**cached(cache), **debug}
            plain = gpu(dryrun, *args, **debug)
            gpu(dryrun, *args, **env)
            assert keep_translations_only(cache) == 2
            back = gpu(dryrun, *args, **env)
            assert "2 hits" in back.stdout, back.stdout
            assert "nop" in plain.stderr and len(plain.stderr.splitlines()) > 50
            assert back.stderr == plain.stderr
            # and it finds what the backend stored for the fresh one
            warm = gpu(dryrun, *args, **env)
            assert " 0 misses" in warm.stdout, warm.stdout
            shutil.rmtree(cache)

    def test_the_variants_of_a_kept_stage(self, dryrun: Path, tmp_path: Path) -> None:
        """dtvmetal_varcache=1 beside this: a stage with a run-time configuration has the same
        identity (config_base_hash) fresh and read back, so a variant made of the one is found by
        the other, and the GPU is told the same."""
        library = ak.compile_metal(variant_cache.SHADER, tmp_path, "generic")
        args = (library, "fullscreen", "generic_config", "--draws", 8, "--vary-config")
        cache = tmp_path / "cache"
        varcache = {
            "RWA_SHADER_CACHE": "1",
            "RWA_SHADER_CACHE_DIR": str(cache),
            "RWA_VARIANT_CACHE": "1",
            "V3D_DEBUG": "cl",
        }
        first = gpu(dryrun, *args, **varcache)
        second = gpu(dryrun, *args, **varcache, RWA_AIR_CACHE="1")
        third = gpu(dryrun, *args, **varcache, RWA_AIR_CACHE="1")
        for ran, restored in ((first, 0), (second, 8), (third, 8)):
            assert ran.stderr.count("restored from the disk cache") == restored, ran.stderr
        assert " 0 misses" in third.stdout, third.stdout
        told = [
            [line for line in ran.stderr.splitlines() if "config variant" not in line]
            for ran in (first, second, third)
        ]
        assert told[0] == told[1] == told[2]

    def test_the_time_of_a_big_function(
        self, dryrun: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
    ) -> None:
        """CoreAnimation's generic shader, read where it is: its pipeline translated, and with
        the translation from the disk. Printed; what is asserted is far from what is measured."""
        if not QUARTZCORE.is_file():
            pytest.skip("no QuartzCore library on this machine")
        args = (QUARTZCORE, "fixed_vert_lph_gen", "fixed_frag_lph_cpf")
        args += ("--constants-fragment", CONSTANTS_GENERIC)
        line = re.compile(r"([\d.]+) ms: fragment ([\d.]+), vertex ([\d.]+), .*compiled ([\d.]+)")

        def times(**env: str) -> list[float]:
            runs = [gpu(dryrun, *args, RWA_TIMES="1", **env).stderr for _ in range(3)]
            return min([float(x) for x in line.search(run).groups()] for run in runs)

        cache = tmp_path / "cache"
        made = times()
        gpu(dryrun, *args, **cached(cache))
        keep_translations_only(cache)
        size = max(p.stat().st_size for p in item_files(cache))
        found = times(**cached(cache))
        with capsys.disabled():
            print(
                f"\nfixed_frag_lph_cpf: a pipeline in {made[0]} ms ({made[1]} translating the "
                f"fragment stage), {found[0]} ms with the translation from the disk ({found[1]}); "
                f"the entry takes {size} bytes on the disk"
            )
        assert found[1] < made[1] / 4
        # a hundred of them are not a quarter of the cache's 64 MB
        assert size * 100 < 16 << 20
