"""What the plug-in tells macOS's OpenGL renderer about a pipeline's arguments.

AppleMetalOpenGLRenderer binds its uniforms, the matrices among them, at the index of the buffer
argument named "vs_uniform_buffer". Until the reflection listed the arguments, every draw of
Grapher's 3D view lacked that buffer; and an argument that raises at a question it does not know
ends the program (m27-hw-110).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import platform
import shutil
import subprocess
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests import test_air_msaa as msaa

ROOT = Path(__file__).resolve().parents[1]

pytestmark = pytest.mark.skipif(
    platform.system() != "Darwin" or shutil.which("xcrun") is None,
    reason="Objective-C and Foundation of a Mac",
)


def test_reflection_answers_the_renderer(tmp_path: Path) -> None:
    program = tmp_path / "gl_reflection_host"
    built = subprocess.run(
        ["xcrun", "clang", "-fno-objc-arc", "-Wall", "-Wextra", "-Werror", "-g"]
        + ["-fsanitize=address,undefined", f"-I{ROOT / 'tools/gpu/metal'}"]
        + [str(ROOT / "tests/gl_reflection_host.m"), str(ROOT / "tools/gpu/metal/glcoreir.m")]
        + ["-framework", "Foundation", "-o", str(program)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    done = subprocess.run([str(program)], capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "failures 0" in done.stdout


def test_opengl_waits_before_it_takes_every_handle() -> None:
    """The kernel has 8,190 GPU handles for every process; one program must not hold them all."""
    text = (ROOT / "tools/gpu/metal/DtvMetalDevice.m").read_text()
    limit = int(text.split("RW_GL_BUFFERS = ")[1].split(" ")[0])
    # the renderer puts 2,048 draws in a command buffer, with a buffer or two for each
    assert 0 < limit + 2 * 2048 < 8190 - 1024
    share = int(text.split("RW_PROGRAM_BUFFERS = ")[1].split(" ")[0])
    assert limit + 2 * 2048 < share < 8190 - 1024
    # and it finds the buffers it may use again by the storage mode it asked for
    assert "_askedPrivate = ((options >> 4) & 15) == 2" in text
    taken = text.index("_mesa = MESA(buffer_create, [device mesaDevice], length")
    assert "rw_gl_wait_for_buffers();" in text[taken - 260 : taken]


SHADERS = """
#include <metal_stdlib>
using namespace metal;
struct In { float4 p [[attribute(0)]]; };
vertex float4 vs(In in [[stage_in]], constant float4x4 &vs_uniform_buffer [[buffer(3)]],
                 constant float4 &unread [[buffer(4)]]) {
    return vs_uniform_buffer * in.p;
}
fragment float4 fs(texture2d<float> picture [[texture(1)]], sampler how [[sampler(2)]]) {
    constexpr sampler own(filter::linear);
    return picture.sample(how, float2(0.5)) + picture.sample(own, float2(0.5));
}
"""


def test_library_lists_the_arguments(tmp_path: Path) -> None:
    ak.require_metal()
    ak.require_host()
    modules = ak.cut_bitcode(ak.compile_metal(SHADERS, tmp_path, "shaders"), tmp_path)
    harness = ak.build_harness(ak.HOST_DYLIB, tmp_path, ROOT / "tests" / "air_draw_host.c")
    vertices = tmp_path / "vertices.bin"
    vertices.write_bytes(bytes(4 * msaa.STRIDE))
    done = subprocess.run(
        [str(harness), str(modules["vs"]), "vs", str(modules["fs"]), "fs"]
        + [str(msaa.VERTEX_FORMAT_FLOAT4), str(vertices), str(msaa.STRIDE)]
        + [str(msaa.RGBA8_UNORM), str(tmp_path / "out.bin")],
        env=msaa._softpipe_env(),
        capture_output=True,
        text=True,
        check=False,
    )
    # (the draw itself is refused after this: the program binds none of these arguments)
    said = [line for line in done.stdout.splitlines() if line.startswith("argument ")]
    assert "argument vertex vs_uniform_buffer type 0 index 3 active 1" in said, done.stderr
    # (declared and read by nothing: still listed, and called active unless specialization saw it)
    assert any(line.startswith("argument vertex unread type 0 index 4 ") for line in said)
    assert "argument fragment picture type 2 index 1 active 1" in said
    assert "argument fragment how type 3 index 2 active 1" in said
    # the sampler the shader declares itself is no argument: no index
    assert [line for line in said if line.endswith("index -1 active 1")]
