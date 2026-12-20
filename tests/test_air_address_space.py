"""Host softpipe tests for a buffer argument whose metadata names no address space.

Older AIR (metallib 2.4) writes no ``air.address_space`` entry in an ``air.buffer``
argument's metadata, and the translator then takes the address space from the argument's
own pointer type (``air_to_nir.c``: 1 device, 2 constant, 3 threadgroup; an argument that
is not a pointer is refused by name). Each fixture here is that shape -- what Apple's
compiler writes (``xcrun --sdk macosx metal -S -emit-llvm``) with the
``air.address_space`` pair taken out -- and runs on softpipe through
``build/gpu/host/air_metal_test``, checking the VALUES the shader computes, not just
that it translated. Skips when the host build or llvm-as is absent.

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

from tests import air_kernels as ak

ROOT = Path(__file__).resolve().parents[1]
HOST_DIR = ROOT / "build" / "gpu" / "host"
HOST_TEST_BIN = HOST_DIR / "air_metal_test"
HOST_DYLIB = HOST_DIR / "libdtv-air.dylib"
FIXTURE_DIR = ROOT / "tools" / "gpu" / "air" / "tests"
HARNESS_SRC = ROOT / "tests" / "air_threadgroup_host.c"

BUILD_HINT = "host air_metal_test not built; run: bash scripts/build-mesa.sh --host"

# air_metal_test fills every compute buffer with this byte (its default FILL).
FILL = 0xA5
FILL_WORD = FILL * 0x01010101
# ... and every draw fragment buffer with 48 bytes of (i * 7 + 13) & 0xff.
PATTERN = bytes((i * 7 + 13) & 0xFF for i in range(48))
RGBA32_FLOAT = "125"


def _find_llvm_as() -> str | None:
    found = shutil.which("llvm-as")
    if found:
        return found
    for candidate in (
        Path("/opt/homebrew/opt/llvm/bin/llvm-as"),
        Path("/opt/homebrew/opt/llvm@22/bin/llvm-as"),
        Path("/usr/local/opt/llvm/bin/llvm-as"),
    ):
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    opt_root = Path("/opt/homebrew/opt")
    if opt_root.is_dir():
        for p in sorted(opt_root.glob("llvm@*/bin/llvm-as"), reverse=True):
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
    return None


def _run_air_test(
    args: list[str], *, env: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    merged = dict(os.environ)
    merged.update(env or {})
    merged["RWA_SOFTWARE"] = "1"
    return subprocess.run(
        [str(HOST_TEST_BIN), *args],
        cwd=ROOT,
        env=merged,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )


def _assemble(llvm_as: str, name: str, out_dir: Path) -> str:
    src = FIXTURE_DIR / f"{name}.ll"
    assert src.is_file(), f"missing AIR test fixture: {src}"
    dst = out_dir / f"{name}.bc"
    res = subprocess.run(
        [llvm_as, "-o", str(dst), str(src)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    assert res.returncode == 0, f"llvm-as failed on {src.name}:\n{res.stderr}"
    return str(dst)


pytestmark = pytest.mark.skipif(not HOST_TEST_BIN.is_file(), reason=BUILD_HINT)


@pytest.fixture(scope="module")
def llvm_as_bin() -> str:
    tool = _find_llvm_as()
    if tool is None:
        pytest.skip("llvm-as not found in PATH or /opt/homebrew/opt/llvm*")
    return tool


def _buffer_words(out: str, index: int) -> tuple[bool, list[int]]:
    """One `buffer N was written|came back ...; first six words ...` line."""
    m = re.search(
        rf"buffer {index} (was written|came back as it went in); first six words "
        r"((?:[0-9a-f]{8} ){5}[0-9a-f]{8})",
        out,
    )
    assert m is not None, out
    return m[1] == "was written", [int(w, 16) for w in m[2].split()]


def _resource_line(out: str, name: str) -> str:
    """The RWA_PRINT_CS resource line naming one argument."""
    m = re.search(
        rf"^rwa:   resource \d+: (\S+) index \d+ read \d write \d name {name} ", out, re.M
    )
    assert m is not None, out
    return m[1]


def _pixels(out: str) -> list[tuple[float, float, float, float]]:
    """The two `the pixel at (x, y) ... came back as:` blocks, as float4s."""
    blocks = re.findall(
        r"the pixel at \(\d+, \d+\) of attachment \d+ came back as:\n((?: +\S+\n){4})", out
    )
    assert len(blocks) == 2, out
    return [tuple(float(v) for v in b.split()) for b in blocks]  # type: ignore[misc]


def _pack_metallib(modules: list[tuple[str, int, bytes]]) -> bytes:
    """Pack (name, TYPE, bitcode) modules into an MTLB container.

    The layout air_metal_test's parse_functions and air_metallib_parse both read: a
    0x58-byte header (total size at 0x10, function list at 0x18, its end at 0x20, the
    bitcode section at 0x48/0x50), then the list -- a count and one entry per function,
    each a size word counting from itself, NAME/TYPE/OFFT/MDSZ tags and an ENDT -- then
    the modules themselves, OFFT offsets relative to the section. A bare .bc is one
    entry point, and a draw needs two, so the pair is packed here.
    """
    entries = b""
    section = b""
    for name, ftype, code in modules:
        offset = len(section)
        section += code
        nb = name.encode()
        fields = b"NAME" + struct.pack("<H", len(nb)) + nb
        fields += b"TYPE" + struct.pack("<H", 1) + bytes([ftype])
        fields += b"OFFT" + struct.pack("<H", 24) + b"\0" * 16 + struct.pack("<Q", offset)
        fields += b"MDSZ" + struct.pack("<H", 8) + struct.pack("<Q", len(code))
        fields += b"ENDT" + b"\0" * 4
        size = 4 + len(fields)
        pad = (-size) % 8
        entries += struct.pack("<I", size + pad) + fields + b"\0" * pad
    funcs = struct.pack("<I", len(modules)) + entries
    funcs_off = 0x58
    list_end = funcs_off + len(funcs)
    bc_off = (list_end + 7) & ~7
    total = bc_off + len(section)
    header = bytearray(0x58)
    header[0:4] = b"MTLB"
    struct.pack_into("<H", header, 4, 2)
    struct.pack_into("<Q", header, 0x10, total)
    struct.pack_into("<Q", header, 0x18, funcs_off)
    struct.pack_into("<Q", header, 0x20, list_end)
    struct.pack_into("<Q", header, 0x48, bc_off)
    struct.pack_into("<Q", header, 0x50, len(section))
    out = bytes(header) + funcs
    out += b"\0" * (bc_off - len(out)) + section
    assert len(out) == total
    return out


@pytest.fixture(scope="module")
def threadgroup_host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """tests/air_threadgroup_host.c built against air_metal.h and libdtv-air.dylib.

    air_metal_test never calls rwa_threadgroup_memory_at, so it cannot give a
    threadgroup buffer its length and rwa_dispatch refuses such a kernel; the harness
    is the smallest program that does.
    """
    if shutil.which("xcrun") is None:
        pytest.skip("no xcrun; cannot build tests/air_threadgroup_host.c")
    return ak.build_harness(HOST_DYLIB, tmp_path_factory.mktemp("threadgroup_host"), HARNESS_SRC)


def test_kernel_device_write_constant_read_without_entry(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_kernel.ll: no air.address_space anywhere; the pointer types say it.

    `in` is ptr addrspace(2) (constant, read), `out` is ptr addrspace(1) (device,
    written). Buffers of 0xa5, so out[tid] = 0xa5a5a5a5 + tid.
    """
    bc = _assemble(llvm_as_bin, "as_kernel", tmp_path)
    res = _run_air_test([bc, "as_kernel"], env={"RWA_PRINT_CS": "1"})
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert "dispatched 1x1x1 threadgroups of 4x4x1 threads" in out, out
    # the address space each argument got, named in the resource list
    assert _resource_line(out, "in") == "constant-buffer", out
    assert _resource_line(out, "out") == "device-buffer", out
    written, words = _buffer_words(out, 1)
    assert written, out
    assert words == [FILL_WORD + i for i in range(6)], out
    written0, _ = _buffer_words(out, 0)
    assert not written0, out


def test_same_kernel_with_entry_gives_same_output(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_kernel_with.ll is as_kernel.ll WITH the air.address_space pairs: same words."""
    bc_without = _assemble(llvm_as_bin, "as_kernel", tmp_path)
    bc_with = _assemble(llvm_as_bin, "as_kernel_with", tmp_path)
    res_without = _run_air_test([bc_without, "as_kernel"])
    res_with = _run_air_test([bc_with, "as_kernel_with"])
    out_without = res_without.stdout + res_without.stderr
    out_with = res_with.stdout + res_with.stderr
    assert res_without.returncode == 0, out_without
    assert res_with.returncode == 0, out_with
    assert _buffer_words(out_without, 1) == _buffer_words(out_with, 1), (out_without, out_with)
    assert _buffer_words(out_with, 1)[1] == [FILL_WORD + i for i in range(6)], out_with


def test_threadgroup_buffer_write_read_back_store(
    llvm_as_bin: str, tmp_path: Path, threadgroup_host: Path
) -> None:
    """as_threadgroup.ll: a device buffer and a threadgroup buffer, no entries.

    `tg` is ptr addrspace(3); the kernel writes tg[tid] = tid + 1, reads it back and
    stores it to the device buffer, so buffer 0's words are 1, 2, 3, ... The length
    (64 bytes, sixteen uints) is given by the harness, which air_metal_test cannot do.
    """
    bc = _assemble(llvm_as_bin, "as_threadgroup", tmp_path)
    res = subprocess.run(
        [str(threadgroup_host), bc, "as_threadgroup", "64"],
        cwd=ROOT,
        env={**os.environ, "RWA_SOFTWARE": "1"},
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert "dispatched 1x1x1 threadgroups of 4x4x1 threads" in out, out
    written, words = _buffer_words(out, 0)
    assert written, out
    assert words == [1, 2, 3, 4, 5, 6], out


def test_vertex_and_fragment_draw_read_their_buffers(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_vertex.ll + as_fragment.ll, packed into one .metallib, one draw.

    The vertex function reads its constant buffer (ptr addrspace(2), no entry) -- the
    draw fills it with the quad's four clip-space corners, so the shader emits that
    quad and covers the attachment. The fragment reads a constant buffer (ptr
    addrspace(2)) and a device one (ptr addrspace(1)), both no entry; the draw fills
    every fragment buffer with the same 48 pattern bytes, so the pixel is twice the
    pattern's first float4.
    """
    bc_v = _assemble(llvm_as_bin, "as_vertex", tmp_path)
    bc_f = _assemble(llvm_as_bin, "as_fragment", tmp_path)
    lib = tmp_path / "as_vf.metallib"
    lib.write_bytes(
        _pack_metallib(
            [
                ("as_vertex", 0, Path(bc_v).read_bytes()),
                ("as_fragment", 1, Path(bc_f).read_bytes()),
            ]
        )
    )
    res = _run_air_test(["--draw-vertex", str(lib), "as_vertex", "as_fragment", RGBA32_FLOAT])
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert "vertex stage supplied" in out, out
    want = tuple(2.0 * v for v in struct.unpack_from("<4f", PATTERN, 0))
    for pixel in _pixels(out):
        assert pixel == pytest.approx(want, rel=1e-6), (out, pixel, want)


def test_argbuf_value_constant_without_entry(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_argbuf_constant.ll: a set holding a value, arriving as ptr addrspace(2).

    No air.address_space entry on the air.indirect_buffer node; the set's own buffer
    must be bound as a constant buffer and read there. out[tid] = 0xa5a5a5a5 + tid.
    """
    bc = _assemble(llvm_as_bin, "as_argbuf_constant", tmp_path)
    res = _run_air_test([bc, "as_argbuf_constant"], env={"RWA_PRINT_CS": "1"})
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert _resource_line(out, "set") == "constant-buffer", out
    written, words = _buffer_words(out, 1)
    assert written, out
    assert words == [FILL_WORD + i for i in range(6)], out
    written0, _ = _buffer_words(out, 0)
    assert not written0, out


def test_argbuf_value_device_without_entry(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_argbuf_device.ll: the same set arriving as ptr addrspace(1), written through.

    Without the entry the pointer type must make the set's own buffer a DEVICE buffer:
    a store through it is a store into constant memory otherwise, and is refused. Each
    thread owns one slot of the sixteen, so both buffers come back as 0xa5a5a5a5 + tid.
    """
    bc = _assemble(llvm_as_bin, "as_argbuf_device", tmp_path)
    res = _run_air_test([bc, "as_argbuf_device"], env={"RWA_PRINT_CS": "1"})
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert _resource_line(out, "set") == "device-buffer", out
    for index in (0, 1):
        written, words = _buffer_words(out, index)
        assert written, out
        assert words == [FILL_WORD + i for i in range(6)], out


def test_argbuf_device_with_entry_gives_same_output(llvm_as_bin: str, tmp_path: Path) -> None:
    """as_argbuf_device_with.ll is as_argbuf_device.ll WITH the entry: same words."""
    bc_without = _assemble(llvm_as_bin, "as_argbuf_device", tmp_path)
    bc_with = _assemble(llvm_as_bin, "as_argbuf_device_with", tmp_path)
    res_without = _run_air_test([bc_without, "as_argbuf_device"])
    res_with = _run_air_test([bc_with, "as_argbuf_device_with"])
    out_without = res_without.stdout + res_without.stderr
    out_with = res_with.stdout + res_with.stderr
    assert res_without.returncode == 0, out_without
    assert res_with.returncode == 0, out_with
    for index in (0, 1):
        assert _buffer_words(out_without, index) == _buffer_words(out_with, index), (
            out_without,
            out_with,
        )


@pytest.mark.parametrize(
    ("fixture", "sentence"),
    [
        (
            "as_not_pointer",
            "interface: an air.buffer argument (n) that is not a pointer",
        ),
        (
            "as_not_pointer_with",
            "interface: an air.buffer argument (n) that is not a pointer",
        ),
        ("as_addrspace0", "interface: a buffer in address space 0"),
        ("as_addrspace4", "interface: a buffer in address space 4"),
    ],
)
def test_refused_by_name_without_a_crash(
    llvm_as_bin: str, tmp_path: Path, fixture: str, sentence: str
) -> None:
    """The refusals: not a pointer (with and without the entry), address space 0 and 4.

    Each must come back with its sentence and a clean exit -- a crash would be a
    negative returncode.
    """
    bc = _assemble(llvm_as_bin, fixture, tmp_path)
    res = _run_air_test([bc, fixture])
    out = res.stdout + res.stderr
    assert res.returncode == 1, out
    assert sentence in out, out
