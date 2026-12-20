"""The disk cache of compiled shaders (dtvmetal_cache=1, RWA_SHADER_CACHE=1).

Runs ``build/gpu/host-v3d/v3d-dryrun`` (tools/gpu/dryrun) with the cache on and off and
reads the ``cache N hits M misses`` line it prints from the library's
``rwa_shader_cache_stats`` (V3D_DEBUG=cache says nothing in this build: mesa_logd is
compiled out without MESA_DEBUG). Skips when the program has not been built
(``bash scripts/build-mesa.sh --host-v3d``) or when the Metal toolchain is absent, the
same reasons as tests/test_v3d_dryrun.py.

What is in the cache is run by the GPU, which has no protection between processes, so
the tests also try to make it use something wrong: a file cut in half, a file with one
byte changed (in its checksum, in its payload, in its uncompressed size), a directory
that is a symlink, one that is world-writable, one that cannot be written, one owned by
another user, two processes at once on an empty cache, and another build's key. Each
time the draw must still succeed and nothing wrong must be used.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
DRYRUN = ROOT / "build" / "gpu" / "host-v3d" / "v3d-dryrun"
DYLIB = ROOT / "build" / "gpu" / "host-v3d" / "libdtv-air.dylib"
BUILD_HINT = "v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d"

pytestmark = pytest.mark.skipif(not DRYRUN.is_file(), reason=BUILD_HINT)

SHADERS = """
#include <metal_stdlib>
using namespace metal;

struct Corner {
    float4 position [[position]];
    float2 uv;
};

static Corner corner(float2 c)
{
    return {float4(c * 2.0 - 1.0, 0.0, 1.0), c};
}

vertex Corner numbered(uint vid [[vertex_id]], device const float2 *corners [[buffer(0)]])
{
    return corner(corners[vid]);
}

vertex Corner instanced(uint vid [[vertex_id]], uint iid [[instance_id]],
                        device const float2 *corners [[buffer(0)]])
{
    return corner(corners[vid] + corners[4 + iid]);
}

fragment half4 shade(Corner in [[stage_in]], texture2d<half> image [[texture(0)]],
                     sampler linear [[sampler(0)]])
{
    return image.sample(linear, in.uv);
}

fragment half4 over(Corner in [[stage_in]], half4 under [[color(0)]],
                    texture2d<half> image [[texture(0)]], sampler linear [[sampler(0)]])
{
    half4 c = image.sample(linear, in.uv);
    return c + under * (1.0h - c.a);
}

fragment half4 writes(Corner in [[stage_in]], device float4 *out [[buffer(1)]])
{
    out[0] = in.position;
    return half4(1);
}

fragment half4 solid(Corner in [[stage_in]])
{
    return half4(1, 0, 0, 1);
}
"""

VERTEX = ("numbered", "instanced")
FRAGMENT = ("shade", "over", "writes", "solid")

CACHE_LINE = re.compile(r"^cache (\d+) hits (\d+) misses$", re.MULTILINE)


def clean_env() -> dict[str, str]:
    return {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}


def dryrun(
    library: Path,
    *args: str,
    cache_dir: Path | None = None,
    on: bool = True,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = clean_env()
    env["NIR_DEBUG"] = "novalidate"  # see tools/gpu/dryrun/README.md
    if on:
        env["RWA_SHADER_CACHE"] = "1"
    if cache_dir is not None:
        env["RWA_SHADER_CACHE_DIR"] = str(cache_dir)
    env.update(extra_env or {})
    return subprocess.run(
        [str(DRYRUN), str(library), *args],
        env=env,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=120,
        check=False,
    )


def cache_counts(done: subprocess.CompletedProcess[str]) -> tuple[int, int]:
    m = CACHE_LINE.search(done.stdout)
    assert m, done.stdout + done.stderr
    return int(m.group(1)), int(m.group(2))


def item_files(cache_dir: Path) -> list[Path]:
    """The cache's item files: everything but the fixed index and marker."""
    return sorted(
        p for p in cache_dir.rglob("*") if p.is_file() and p.name not in ("index", "marker")
    )


@pytest.fixture(scope="module")
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    if shutil.which("xcrun") is None:
        pytest.skip("no xcrun: the Metal toolchain is Xcode's")
    out = tmp_path_factory.mktemp("metal")
    probe = ["xcrun", "--sdk", "macosx", "metal", "--version"]
    if subprocess.run(probe, capture_output=True, check=False).returncode != 0:
        pytest.skip("no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain")
    (out / "shaders.metal").write_text(SHADERS)
    for command in (
        ["metal", "-c", "shaders.metal", "-o", "shaders.air"],
        ["metallib", "shaders.air", "-o", "shaders.metallib"],
    ):
        done = subprocess.run(
            ["xcrun", "--sdk", "macosx", *command],
            cwd=out,
            capture_output=True,
            text=True,
            check=False,
        )
        assert done.returncode == 0, done.stderr
    return out / "shaders.metallib"


def test_first_run_misses_and_writes_second_hits(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    first = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert first.returncode == 0, first.stderr
    hits, misses = cache_counts(first)
    assert hits == 0 and misses > 0, first.stdout
    written = item_files(cache)
    assert written, "the first run wrote no cache item"
    # the directory is 0700 and every file in it 0600: what the GPU runs is not
    # readable by group or others, and no .tmp name is left behind (write + rename)
    assert cache.stat().st_mode & 0o777 == 0o700, oct(cache.stat().st_mode)
    for p in cache.rglob("*"):
        assert p.stat().st_mode & 0o077 == 0, f"{p} is readable by group or others"
        assert not p.name.endswith(".tmp"), f"{p} was never renamed into place"

    second = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert second.returncode == 0, second.stderr
    hits2, misses2 = cache_counts(second)
    assert hits2 == misses and misses2 == 0, second.stdout


def test_the_command_lists_are_the_same_with_a_hit(library: Path, tmp_path: Path) -> None:
    """A hit must give the fake kernel the same command lists and shaders as a miss:
    the decoded command lists on stderr and the run's own lines on stdout are the
    same, byte for byte, but the cache line."""
    cache = tmp_path / "cache"
    env = {"V3D_DEBUG": "cl"}
    cold = dryrun(library, "numbered", "over", cache_dir=cache, extra_env=env)
    assert cold.returncode == 0, cold.stderr
    assert cache_counts(cold)[0] == 0
    warm = dryrun(library, "numbered", "over", cache_dir=cache, extra_env=env)
    assert warm.returncode == 0, warm.stderr
    assert cache_counts(warm)[1] == 0, warm.stdout
    strip = lambda out: CACHE_LINE.sub("", out)  # noqa: E731
    assert strip(warm.stdout) == strip(cold.stdout)
    assert warm.stderr == cold.stderr


def test_the_cache_off_makes_no_file(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    done = dryrun(library, "numbered", "shade", cache_dir=cache, on=False)
    assert done.returncode == 0, done.stderr
    assert cache_counts(done) == (0, 0), done.stdout
    assert not cache.exists(), "the cache made a directory while off"


def _corrupt_item(cache: Path, edit) -> Path:
    items = item_files(cache)
    assert items, "no cache item to corrupt"
    target = items[0]
    data = bytearray(target.read_bytes())
    edit(data)
    target.write_bytes(bytes(data))
    return target


def _header_offsets(data: bytearray) -> tuple[int, int, int]:
    """(md_type, crc32, uncompressed_size) offsets in a cache item file.

    The header is the driver keys blob (cache version byte, the build id string,
    the gpu name string, the pointer size byte, the driver flags), then the metadata
    type, then {crc32, uncompressed_size}, then the compressed payload.
    """
    i = 1
    i = data.index(0, i) + 1  # driver id string
    i = data.index(0, i) + 1  # gpu name string
    i += 1 + 8  # pointer size + driver flags
    assert int.from_bytes(data[i : i + 4], "little") == 0, "metadata type is not 0"
    return i, i + 4, i + 8


def test_a_file_cut_in_half_is_ignored(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    assert dryrun(library, "numbered", "shade", cache_dir=cache).returncode == 0

    def cut(data: bytearray) -> None:
        del data[len(data) // 2 :]

    _corrupt_item(cache, cut)
    done = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert done.returncode == 0, done.stderr
    hits, misses = cache_counts(done)
    assert hits > 0 and misses >= 1, done.stdout  # the cut entry missed, the others hit


def test_a_file_with_one_byte_changed_is_ignored(library: Path, tmp_path: Path) -> None:
    """One byte changed in the checksum, in the payload, and in the uncompressed size.

    The checksum byte is what catches a build that ignores the checksum: the payload
    is still intact, so only the checksum comparison can refuse the entry. The size
    byte catches a build that lets a wrong size reach inflate (a debug build asserts
    there; a release build would read past the data).
    """

    def flip_checksum(data: bytearray) -> None:
        data[_header_offsets(data)[1]] ^= 0xFF

    def flip_payload(data: bytearray) -> None:
        data[len(data) // 2] ^= 0xFF

    def grow_size(data: bytearray) -> None:
        data[_header_offsets(data)[2] + 1] = 0x40

    for name, edit in (
        ("checksum", flip_checksum),
        ("payload", flip_payload),
        ("uncompressed_size", grow_size),
    ):
        cache = tmp_path / name
        assert dryrun(library, "numbered", "shade", cache_dir=cache).returncode == 0
        _corrupt_item(cache, edit)
        done = dryrun(library, "numbered", "shade", cache_dir=cache)
        assert done.returncode == 0, f"{name}: {done.stderr}"
        hits, misses = cache_counts(done)
        assert misses >= 1, f"{name}: the altered entry was used: {done.stdout}"


def test_a_directory_that_is_a_symlink_is_refused(library: Path, tmp_path: Path) -> None:
    real = tmp_path / "real"
    real.mkdir()
    link = tmp_path / "link"
    link.symlink_to(real)
    done = dryrun(library, "numbered", "shade", cache_dir=link)
    assert done.returncode == 0, done.stderr
    hits, misses = cache_counts(done)
    assert hits == 0 and misses > 0, done.stdout
    assert list(real.iterdir()) == [], "something was written through the symlink"
    assert "not a directory" in done.stderr, done.stderr


def test_a_world_writable_directory_is_refused(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    cache.mkdir()
    cache.chmod(0o777)
    done = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert done.returncode == 0, done.stderr
    hits, misses = cache_counts(done)
    assert hits == 0 and misses > 0, done.stdout
    assert item_files(cache) == [], "something was written into a world-writable directory"
    assert "writable by group or others" in done.stderr, done.stderr


def test_a_directory_that_cannot_be_written_still_draws(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    cache.mkdir()
    cache.chmod(0o500)
    try:
        done = dryrun(library, "numbered", "shade", cache_dir=cache)
    finally:
        cache.chmod(0o700)
    assert done.returncode == 0, done.stderr
    hits, misses = cache_counts(done)
    assert hits == 0 and misses > 0, done.stdout
    # a disk error says at most one line, and here not even that
    errors = [ln for ln in done.stderr.splitlines() if "cache" in ln.lower()]
    assert len(errors) <= 1, done.stderr


def test_a_directory_owned_by_another_user_is_refused(library: Path, tmp_path: Path) -> None:
    """/usr is root's, a directory, and not writable by group or others: only the
    owner check refuses it. Without that check the cache would read entries another
    user planted there."""
    done = dryrun(library, "numbered", "shade", cache_dir=Path("/usr"))
    assert done.returncode == 0, done.stderr
    hits, misses = cache_counts(done)
    assert hits == 0 and misses > 0, done.stdout
    assert "owned by uid" in done.stderr, done.stderr


def test_two_processes_at_once_on_an_empty_cache(library: Path, tmp_path: Path) -> None:
    cache = tmp_path / "cache"
    env = clean_env()
    env.update(RWA_SHADER_CACHE="1", RWA_SHADER_CACHE_DIR=str(cache), NIR_DEBUG="novalidate")
    procs = [
        subprocess.Popen(
            [str(DRYRUN), str(library), "numbered", "shade"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        for _ in range(2)
    ]
    results = [p.communicate(timeout=120) + (p.returncode,) for p in procs]
    for _out, err, rc in results:
        assert rc == 0, err
    assert item_files(cache), "neither process wrote an item"
    third = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert third.returncode == 0, third.stderr
    hits, misses = cache_counts(third)
    assert hits > 0 and misses == 0, third.stdout


def _flip_macho_uuid(path: Path) -> None:
    """Change the LC_UUID of a Mach-O: what distinguishes one build of the library
    from another in the cache key (mesa patch 0012)."""
    data = bytearray(path.read_bytes())
    (magic,) = struct.unpack_from("<I", data, 0)
    assert magic == 0xFEEDFACF, hex(magic)
    (ncmds,) = struct.unpack_from("<I", data, 16)
    off = 32  # mach_header_64
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x1B:  # LC_UUID
            data[off + 8] ^= 0xFF
            path.write_bytes(bytes(data))
            return
        off += cmdsize
    raise AssertionError("no LC_UUID in " + str(path))


def test_another_builds_key_is_not_hit(library: Path, tmp_path: Path) -> None:
    """A different build of the library (another LC_UUID) must not hit this build's
    entries, and must not disturb them."""
    cache = tmp_path / "cache"
    first = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert first.returncode == 0, first.stderr
    hits, misses = cache_counts(first)
    assert hits == 0 and misses > 0, first.stdout

    other = tmp_path / "other"
    other.mkdir()
    shutil.copy(DRYRUN, other / "v3d-dryrun")
    shutil.copy(DYLIB, other / "libdtv-air.dylib")
    _flip_macho_uuid(other / "libdtv-air.dylib")
    for f in (other / "v3d-dryrun", other / "libdtv-air.dylib"):
        subprocess.run(["codesign", "-f", "-s", "-", str(f)], check=True, capture_output=True)

    env = clean_env()
    env.update(RWA_SHADER_CACHE="1", RWA_SHADER_CACHE_DIR=str(cache), NIR_DEBUG="novalidate")
    other_run = subprocess.run(
        [str(other / "v3d-dryrun"), str(library), "numbered", "shade"],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert other_run.returncode == 0, other_run.stderr
    hits2, misses2 = cache_counts(other_run)
    assert hits2 == 0 and misses2 > 0, "another build hit this build's entries: " + other_run.stdout

    again = dryrun(library, "numbered", "shade", cache_dir=cache)
    assert again.returncode == 0, again.stderr
    hits3, misses3 = cache_counts(again)
    assert hits3 == misses and misses3 == 0, "the other build disturbed this build's entries"


def test_the_cache_evicts_at_its_size_cap(library: Path, tmp_path: Path) -> None:
    """Mesa's own eviction, with the cap lowered so it shows without 64 MB of shaders.
    Each item accounts its blocks (4096 bytes here), so 16K holds about four."""
    cache = tmp_path / "cache"
    cap = {"MESA_SHADER_CACHE_MAX_SIZE": "16K"}
    pairs = [(v, f) for v in VERTEX for f in FRAGMENT]
    for vertex, fragment in pairs:
        done = dryrun(library, vertex, fragment, cache_dir=cache, extra_env=cap)
        assert done.returncode == 0, done.stderr
    items = item_files(cache)
    attempted = 3 * len(pairs)  # fragment, vertex, and the coordinate shader of a pair
    assert len(items) < attempted, f"nothing was evicted: {len(items)} of {attempted} remain"
    total = sum(p.stat().st_blocks * 512 for p in items)
    assert total <= 16 * 1024 + 4 * 4096, f"the cap did not hold: {total} bytes in items"

    # what remains is used (a hit), what was evicted is compiled again (a miss);
    # the pseudo-LRU picks at random, and about every other time nothing of the last pair
    # is left: one hit in many runs is what shows that the cache still serves
    for _ in range(40):
        last = dryrun(library, pairs[-1][0], pairs[-1][1], cache_dir=cache, extra_env=cap)
        assert last.returncode == 0, last.stderr
        hits, misses = cache_counts(last)
        assert hits + misses == 3, last.stdout
        if hits > 0:
            break
    assert hits > 0, last.stdout
