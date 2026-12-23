"""Mesa's v3d driver on the Mac, with no GPU: what it tells the Pi 5's V3D about a draw.

Runs ``build/gpu/host-v3d/v3d-dryrun`` (tools/gpu/dryrun) on small Metal shaders compiled here
and reads the command lists ``V3D_DEBUG=cl`` prints, decoded by Mesa.  Skips when the program has
not been built (``bash scripts/build-mesa.sh --host-v3d``) or when the Metal toolchain is absent.

The shader record of V3D 7.1 is printed under the wrong names.  The driver packs the Pi 5's
(2712D0, revision 10) as ``GL Shader State Record Draw Index`` (src/broadcom/cle/v3d_packet.xml),
and Mesa's decoder, which does not look at the revision, prints every 7.1 record with the layout
of ``GL Shader State Record``.  The two agree up to bit 4; bits 5 and 6 then hold two new fields
of the coordinate shader, and what follows moves up.  So what the driver said is at these names:

=====  =====================================  ========================================
bit    the driver packed                      the decoder prints
=====  =====================================  ========================================
2      Vertex ID read by coordinate shader    Vertex ID read by coordinate shader
3      Instance ID read by coordinate shader  Instance ID read by coordinate shader
7      Vertex ID read by vertex shader        Base Instance ID read by vertex shader
8      Instance ID read by vertex shader      Fragment shader does Z writes
=====  =====================================  ========================================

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
DTVDRM_DIR = ROOT / "tools" / "gpu" / "dtvdrm"
DRYRUN_DIR = ROOT / "tools" / "gpu" / "dryrun"
MESA_UAPI = ROOT / "third_party" / "mesa" / "include" / "drm-uapi"
BUILD_HINT = "v3d-dryrun not built; run: bash scripts/build-mesa.sh --host-v3d"

pytestmark = pytest.mark.skipif(not DRYRUN.is_file(), reason=BUILD_HINT)

# The decoder's names for the four bits (see above).
COORDINATE_READS_VERTEX_ID = "Vertex ID read by coordinate shader"
COORDINATE_READS_INSTANCE_ID = "Instance ID read by coordinate shader"
VERTEX_READS_VERTEX_ID = "Base Instance ID read by vertex shader"
VERTEX_READS_INSTANCE_ID = "Fragment shader does Z writes"
COORDINATE_READS_BASE_INSTANCE = "Base Instance ID read by coordinate shader"
VERTEX_READS_BASE_INSTANCE = "Turn off early-z test"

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

constant bool by_number [[function_constant(3)]];

vertex Corner chosen(uint vid [[vertex_id]], device const float2 *corners [[buffer(0)]])
{
    return corner(corners[by_number ? vid : 0]);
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

struct Two {
    float4 colour [[color(0)]];
    half2 cover [[color(1)]];
};

constant uint4 mode [[function_constant(5)]];

/* More values alive at once than a thread has registers, and both targets read. */
#define TAKE(n) \\
    float4 a##n = image.sample(linear, at); \\
    at = a##n.yx + in.uv; \\
    float4 b##n = image.sample(linear, at); \\
    at = b##n.wz + in.uv;
#define USE(n) sum = fract(sum * a##n + b##n.wzyx);

fragment Two crowded(Corner in [[stage_in]], float4 under [[color(0)]], half2 cover [[color(1)]],
                     texture2d<float> image [[texture(0)]], sampler linear [[sampler(0)]])
{
    float2 at = in.uv;
    TAKE(0) TAKE(1) TAKE(2) TAKE(3) TAKE(4) TAKE(5) TAKE(6) TAKE(7) TAKE(8) TAKE(9)
    TAKE(10) TAKE(11) TAKE(12) TAKE(13) TAKE(14) TAKE(15)
    float4 sum = in.uv.xyxy * float(mode.y);
    USE(15) USE(14) USE(13) USE(12) USE(11) USE(10)
    USE(9) USE(8) USE(7) USE(6) USE(5) USE(4) USE(3) USE(2) USE(1) USE(0)
    return {sum + under, cover.yx + half2(sum.xy)};
}
"""


def dryrun(library: Path, *args: str, debug: str = "cl") -> subprocess.CompletedProcess[str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "V3D_"))}
    # novalidate: Mesa's NIR validation stops at widen_16bit (tools/gpu/dryrun/README.md)
    env.update(V3D_DEBUG=debug, NIR_DEBUG="novalidate")
    return subprocess.run(
        [str(DRYRUN), str(library), *args],
        env=env,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=120,
        check=False,
    )


@pytest.fixture(autouse=True, params=["0", "2"], ids=["no-queue", "queue"])
def kernel_queue(request: pytest.FixtureRequest, monkeypatch: pytest.MonkeyPatch) -> None:
    """Everything here is the same with the kernel's queue of jobs (tests/test_v3d_queue.py)."""
    monkeypatch.setenv("DTV_FAKE_QUEUE", request.param)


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


def blocks(log: str, header: str) -> list[dict[str, str]]:
    """The fields of each block of the decoded command lists whose first line matches."""
    found: list[dict[str, str]] = []
    inside = False
    for line in log.splitlines():
        line = line.removeprefix("MESA: info: ")
        if re.fullmatch(header, line.rstrip()):
            found.append({})
            inside = True
        elif inside and line.startswith("    "):
            name, _, value = line.strip().partition(": ")
            found[-1][name] = value.split(" /*")[0]  # "1 /* true */"
        else:
            inside = False
    return found


def shader_record(log: str) -> dict[str, str]:
    records = blocks(log, r"@format shadrec_gl_main")
    assert len(records) == 1, log[-4000:]
    return records[0]


def assert_one_attribute_read_by_both(log: str) -> None:
    """The V3D loads the vertex number only beside an attribute, so with none of its own the
    draw has a dummy one, of 1 value for each shader (GFXH-930, v3dx_draw.c)."""
    attributes = blocks(log, r"@format shadrec_gl_attr /\* \d+ \*/")
    assert len(attributes) == 1, attributes
    assert attributes[0]["Number of values read by Coordinate shader"] == "1"
    assert attributes[0]["Number of values read by Vertex shader"] == "1"


def test_the_vertex_number_is_loaded_for_both_vertex_stages(library: Path) -> None:
    """The fault that cost days on the board: without its bit, the V3D never loads the number,
    and every vertex is pulled from whatever the register held (declare_system_values(),
    tools/gpu/air/air_metal.c)."""
    done = dryrun(library, "numbered", "shade")
    assert done.returncode == 0, done.stderr[-4000:]
    record = shader_record(done.stderr)
    assert record[COORDINATE_READS_VERTEX_ID] == "1"
    assert record[VERTEX_READS_VERTEX_ID] == "1"
    assert record[COORDINATE_READS_INSTANCE_ID] == "0"
    assert record[VERTEX_READS_INSTANCE_ID] == "0"
    assert_one_attribute_read_by_both(done.stderr)


def test_the_instance_number_is_loaded_for_both_vertex_stages(library: Path) -> None:
    done = dryrun(library, "instanced", "shade")
    assert done.returncode == 0, done.stderr[-4000:]
    record = shader_record(done.stderr)
    assert record[COORDINATE_READS_VERTEX_ID] == "1"
    assert record[VERTEX_READS_VERTEX_ID] == "1"
    assert record[COORDINATE_READS_INSTANCE_ID] == "1"
    assert record[VERTEX_READS_INSTANCE_ID] == "1"
    # [[instance_id]] counts from the base instance, so the shader reads that one too. Without
    # its bits (Mesa patch 0019) it reads a vertex attribute in its place.
    assert record[COORDINATE_READS_BASE_INSTANCE] == "1"
    assert record[VERTEX_READS_BASE_INSTANCE] == "1"
    assert_one_attribute_read_by_both(done.stderr)


@pytest.mark.parametrize("value", ["0", "1"])
def test_a_function_constant_reaches_the_shader(library: Path, value: str) -> None:
    done = dryrun(library, "chosen", "shade", "--constants-vertex", f"3={value}")
    assert done.returncode == 0, done.stderr[-4000:]
    record = shader_record(done.stderr)
    assert record[COORDINATE_READS_VERTEX_ID] == value
    assert record[VERTEX_READS_VERTEX_ID] == value


def test_a_fragment_reads_the_framebuffer_from_the_tile_buffer(library: Path) -> None:
    """What the plug-in counts on when it gives CoreAnimation's generic shader a true
    fc_framebuffer_fetch (rw_function_air(), tools/gpu/metal/DtvMetalDevice.m): that shader blends
    by itself, and [[color(0)]] has to be what the tile holds, not a texture nobody bound."""
    reads = {}
    for fragment in ("shade", "over"):
        done = dryrun(library, "numbered", fragment, debug="fs")
        assert done.returncode == 0, done.stderr[-4000:]
        code = done.stderr.rpartition("MESA_SHADER_FRAGMENT")[2]
        assert "QPU" in code.splitlines()[0]
        reads[fragment] = len(re.findall(r"\bldtlbu?\b", code))
    # (half the colour a read: two 16-bit channels each)
    assert reads == {"shade": 0, "over": 2}


def test_no_thread_switch_cuts_a_load_from_the_tile_buffer(library: Path) -> None:
    """A colour is loaded in up to four words (four with RGBA32Float, two with RG16Float). With no
    register left Mesa spilled the first one before it read the second, and the thread switch of the
    spill let another thread load in between: the desktop's widgets were drawn with noise
    (tools/gpu/mesa-patches/0026-*)."""
    done = dryrun(library, "numbered", "crowded", "--format", "125,65", debug="fs,shaderdb")
    assert done.returncode == 0, done.stderr[-4000:]
    stats = re.search(r"SHADER-DB-crowded .*?(\d+):\d+ spills:fills", done.stderr)
    assert stats and int(stats[1]) > 0, "the shader has to spill, or this proves nothing"

    code = re.split(r"MESA_SHADER_FRAGMENT prog \S+ QPU:", done.stderr)[-1]
    lines = [line for line in code.splitlines() if re.search(r"\b0x[0-9a-f]{16}\b", line)]
    # a switch takes effect after the two instructions that follow it
    switches = [i + 2 for i, line in enumerate(lines) if re.search(r"\bthrsw\b", line)]
    # ldtlbu starts a load; the first target's may start without it
    words = [(i, "ldtlbu" in line) for i, line in enumerate(lines) if "ldtlb" in line]
    assert [starts for _, starts in words] == [True, False, False, False, True, False]
    for (word, _), (following, starts) in zip(words, words[1:], strict=False):
        if not starts:
            assert not [at for at in switches if word <= at < following], lines[word:following]


def test_a_constant_given_as_bytes(library: Path) -> None:
    """As a "fcvals" line of the plug-in has it: a vector does not fit a whole number."""
    whole = "5=x" + "00000000" + "02000000" + "00000000" * 2
    done = dryrun(
        library, "numbered", "crowded", "--constants-fragment", whole, "--format", "115,65"
    )
    assert done.returncode == 0, done.stderr[-4000:]
    for bad in ("5=x", "5=x0", "5=x0g"):
        done = dryrun(library, "numbered", "crowded", "--constants-fragment", bad)
        assert_refused(done, "expected INDEX=VALUE")


@pytest.fixture
def reads_free(monkeypatch: pytest.MonkeyPatch) -> None:
    """The processor may read a buffer a job reads: air_bounds.c does, to narrow a small draw."""
    monkeypatch.setenv("DTV_FAKE_READS", "1")


@pytest.mark.usefixtures("reads_free")
def test_the_draws_of_one_target_share_a_job(library: Path) -> None:
    """Each job loads and stores the whole target: on the Pi 5, a job a draw was 250 jobs and half a
    second an image (Mesa patch 0015).  Two draws that read the same buffers share one; a fragment
    stage that writes a buffer still ends the job before it, as nothing else orders the two."""
    jobs = {}
    for fragment in ("shade", "over", "writes"):
        done = dryrun(library, "numbered", fragment, "--draws", "8", debug="")
        assert done.returncode == 0, done.stderr[-4000:]
        count = re.search(r"^8 draws, (\d+) jobs$", done.stdout, re.MULTILINE)
        assert count, done.stdout
        jobs[fragment] = int(count.group(1))
    assert jobs == {"shade": 1, "over": 1, "writes": 8}


@pytest.mark.usefixtures("reads_free")
def test_a_draw_that_samples_its_target_ends_the_job(library: Path) -> None:
    """What the job drew is in the tile buffer, and the texture unit reads memory: a draw that goes
    on with the job reads old pixels (Mesa patch 0027)."""
    jobs = {}
    for options in ((), ("--sample-target", "0")):
        done = dryrun(library, "numbered", "shade", "--draws", "8", *options, debug="")
        assert done.returncode == 0, done.stderr[-4000:]
        count = re.search(r"^8 draws, (\d+) jobs$", done.stdout, re.MULTILINE)
        assert count, done.stdout
        jobs[options] = int(count.group(1))
    assert jobs == {(): 1, ("--sample-target", "0"): 8}


def test_the_air_slice_of_a_fat_file(library: Path, tmp_path: Path) -> None:
    """As Darwin 26 and 27 ship QuartzCore's library: GPU code first, then the AIR slice."""
    air = library.read_bytes()
    gpu_code = b"\xff" * 64
    head = struct.pack(">II", 0xCAFEBABE, 2)
    head += struct.pack(">5I", 0x01000013, 0, 48, len(gpu_code), 0)
    head += struct.pack(">5I", 0x01000017, 0, 48 + len(gpu_code), len(air), 0)
    fat = tmp_path / "fat.metallib"
    fat.write_bytes(head + gpu_code + air)
    done = dryrun(fat, "numbered", "shade")
    assert done.returncode == 0, done.stderr[-4000:]

    fat.write_bytes((head + gpu_code + air)[:-1])
    assert_refused(dryrun(fat, "numbered", "shade"), "cut short")


def assert_refused(done: subprocess.CompletedProcess[str], why: str) -> None:
    assert done.returncode == 1, (done.returncode, done.stderr[-4000:])
    assert done.stdout == ""
    assert re.fullmatch(r"v3d-dryrun: .+\n", done.stderr), done.stderr[-4000:]
    assert why in done.stderr


def test_a_library_cut_short_is_refused(library: Path, tmp_path: Path) -> None:
    whole = library.read_bytes()
    cut = tmp_path / "cut.metallib"
    for size in (1, 3, 8, 0x57, 0x58, 0x80, len(whole) // 2, len(whole) - 1):
        cut.write_bytes(whole[:size])
        assert_refused(dryrun(cut, "numbered", "shade"), "cut short")
    cut.write_bytes(b"")
    assert_refused(dryrun(cut, "numbered", "shade"), "empty")


def test_a_damaged_library_is_refused(library: Path, tmp_path: Path) -> None:
    """Offsets and lengths that point out of the file, in each place one is read."""
    whole = library.read_bytes()
    (entries,) = struct.unpack_from("<Q", whole, 0x18)
    module_size = whole.index(b"MDSZ", entries) + 6
    module_offset = whole.index(b"OFFT", entries) + 6 + 16
    name_size = whole.index(b"NAME", entries) + 4
    huge = 0xFFFFFFFFFFFFFFFF
    damaged = tmp_path / "damaged.metallib"
    for at, layout, value, why in (
        (0x18, "<Q", huge, "cut short"),
        (0x48, "<Q", huge - 7, "cut short"),
        (0x50, "<Q", huge, "cut short"),
        (entries + 4, "<I", 0, "damaged"),
        (entries + 4, "<I", 0xFFFFFFFF, "damaged"),
        (name_size, "<H", 0xFFFF, "damaged"),
        (module_offset, "<Q", huge, "damaged"),
        (module_size, "<Q", huge, "damaged"),
        (module_size, "<Q", 0, "damaged"),
    ):
        data = bytearray(whole)
        struct.pack_into(layout, data, at, value)
        damaged.write_bytes(data)
        # the first entry of the list is the one damaged, so it must be the one asked for
        first = re.match(rb"[^\0]+", whole[name_size + 2 :])
        assert first is not None
        assert_refused(dryrun(damaged, first[0].decode(), "shade"), why)


def test_a_function_that_is_not_there_is_refused(library: Path) -> None:
    assert_refused(dryrun(library, "absent", "shade"), "has no function named absent")
    assert_refused(dryrun(library, "numbered", "absent"), "has no function named absent")


FAKE_KERNEL_JOBS = """
#include <stdint.h>
#include <stdio.h>

#include "drm.h"
#include "dtvdrm.h"
#include "fake_kernel.h"
#include "v3d_drm.h"
#include "xf86drm.h"

int main(void)
{
    int fd = dtvdrm_open();
    struct drm_v3d_create_bo a = {.size = 100}, b = {.size = 8192};
    if (drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &a) || drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &b))
        return 2;
    uint32_t handles[2] = {a.handle, b.handle};
    const struct drm_v3d_submit_cl good = {
        .bcl_start = a.offset,
        .bcl_end = a.offset + 4096,
        .rcl_start = b.offset,
        .rcl_end = b.offset + 8,
        .qma = b.offset,
        .qms = 8192,
        .qts = b.offset,
        .bo_handles = (uintptr_t)handles,
        .bo_handle_count = 2,
    };
    struct drm_v3d_submit_cl jobs[7];
    for (int i = 0; i < 7; i++)
        jobs[i] = good;
    jobs[1].bcl_start = 0;
    jobs[2].bcl_end = a.offset + 4097;
    jobs[3].rcl_start = b.offset + 8192;
    jobs[4].rcl_end = a.offset - 1;
    jobs[5].qms = 8193;
    for (int i = 0; i < 6; i++)
        printf("%d", drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &jobs[i]));
    /* a job that names a BO given back */
    struct drm_gem_close gone = {.handle = a.handle};
    printf("%d", drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gone));
    jobs[6].bcl_start = jobs[6].bcl_end = 0;
    printf("%d", drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &jobs[6]));
    printf(" aligned=%d not_zero=%d apart=%d draws=%u faults=%u\\n",
           (a.offset | b.offset) % 4096 == 0, a.offset >= 4096 && b.offset >= 4096,
           b.offset >= a.offset + 4096, rwa_dryrun_draw_jobs(), rwa_dryrun_faults());
    return 0;
}
"""


def test_the_fake_kernel_refuses_a_job_that_points_nowhere(tmp_path: Path) -> None:
    """The checks at SUBMIT_CL, on jobs Mesa would not make: each refused in one line."""
    if not (MESA_UAPI / "v3d_drm.h").is_file():
        pytest.skip("third_party/mesa not fetched: run scripts/fetch-mesa.sh")
    (tmp_path / "jobs.c").write_text(FAKE_KERNEL_JOBS)
    built = subprocess.run(
        [
            *("clang", "-std=c11", "-g", "-Wall", "-Wextra", "-Werror", "-DDTVDRM_TEST"),
            *("-fsanitize=address,undefined", "-fno-sanitize-recover=all"),
            *(f"-I{directory}" for directory in (DTVDRM_DIR, DRYRUN_DIR, MESA_UAPI)),
            *(str(DTVDRM_DIR / "dtvdrm.c"), str(DRYRUN_DIR / "fake_kernel.c")),
            *(str(tmp_path / "jobs.c"), "-o", str(tmp_path / "jobs")),
            *("-framework", "IOKit", "-framework", "CoreFoundation"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([str(tmp_path / "jobs")], capture_output=True, text=True, check=False)
    assert ran.returncode == 0, ran.stderr
    assert ran.stdout == "0-1-1-1-1-10-1 aligned=1 not_zero=1 apart=1 draws=1 faults=6\n"
    refusals = ran.stderr.splitlines()
    assert len(refusals) == 6, ran.stderr
    for line, why in zip(
        refusals,
        (
            "binning list starts at 0x00000000, in no BO",
            "binning list ends at",
            "render list starts at",
            "render list ends at",
            "tile memory, 8193 bytes",
            "BO 0 of 2, handle 1, does not exist",
        ),
        strict=True,
    ):
        assert line.startswith("v3d-dryrun: the kernel refuses a job: "), line
        assert why in line
