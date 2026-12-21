"""What the AIR tests share: the harnesses, the Metal toolchain, one dispatch.

``tests/air_kernel_host.c`` is built here against a libdtv-air.dylib -- the host's (softpipe) or
the host-v3d one (the Pi 5's V3D over the fake kernel) -- and Metal source is compiled to a
.metallib whose functions are cut out one module each, the way Metal hands a driver a function's
bytes. A kernel is then dispatched through the harness and its output buffer read back.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HARNESS_SRC = ROOT / "tests" / "air_kernel_host.c"
AIR_INCLUDE = ROOT / "tools" / "gpu" / "air"
FIXTURE_DIR = ROOT / "tools" / "gpu" / "air" / "tests"

HOST_DIR = ROOT / "build" / "gpu" / "host"
HOST_DYLIB = HOST_DIR / "libdtv-air.dylib"
HOST_HINT = "host libdtv-air.dylib not built; run: bash scripts/build-mesa.sh --host"

V3D_DIR = ROOT / "build" / "gpu" / "host-v3d"
V3D_DYLIB = V3D_DIR / "libdtv-air.dylib"
V3D_HINT = "host-v3d libdtv-air.dylib not built; run: bash scripts/build-mesa.sh --host-v3d"

METAL_HINT = "no Metal toolchain; run: xcodebuild -downloadComponent MetalToolchain"

# NIR validation stops at widen_16bit on values it has replaced (tools/gpu/air/air_metal.c), so
# every run of these tests asks Mesa not to validate.
ALWAYS_ENV = {"NIR_DEBUG": "novalidate"}


def host_available() -> bool:
    return HOST_DYLIB.is_file()


def v3d_available() -> bool:
    return V3D_DYLIB.is_file()


def require_host() -> None:
    if not host_available():
        pytest.skip(HOST_HINT)


def require_v3d() -> None:
    if not v3d_available():
        pytest.skip(V3D_HINT)


def require_metal() -> None:
    """Skip when the Metal toolchain is absent, as the other AIR tests do."""
    if shutil.which("xcrun") is None:
        pytest.skip("no xcrun: the Metal toolchain is Xcode's")
    probe = ["xcrun", "--sdk", "macosx", "metal", "--version"]
    if subprocess.run(probe, capture_output=True, check=False).returncode != 0:
        pytest.skip(METAL_HINT)


def find_llvm_as() -> str | None:
    """llvm-as on PATH or in Homebrew's llvm, the way tests/test_air_host.py looks for it."""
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


def assemble_fixture(llvm_as: str, name: str, out_dir: Path) -> Path:
    """tools/gpu/air/tests/NAME.ll assembled to NAME.bc in `out_dir`."""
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
    return dst


def pack_metallib(modules: list[tuple[str, int, bytes]]) -> bytes:
    """Pack (name, TYPE, bitcode) modules into an MTLB container; TYPE 0 is a vertex
    function, 1 a fragment one.

    The layout air_metal_test's parse_functions, air_metallib_parse and v3d-dryrun all
    read: a 0x58-byte header (total size at 0x10, function list at 0x18, its end at 0x20,
    the bitcode section at 0x48/0x50), then the list -- a count and one entry per
    function, each a size word counting from itself, NAME/TYPE/OFFT/MDSZ tags and an
    ENDT -- then the modules themselves, OFFT offsets relative to the section. A bare
    .bc is one entry point, and a draw needs two, so the pair is packed here.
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


def _xcrun_find(*args: str) -> str:
    res = subprocess.run(["xcrun", *args], capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stderr
    return res.stdout.strip()


def build_harness(dylib: Path, out: Path, source: Path = HARNESS_SRC) -> Path:
    """A harness of tests/ (air_kernel_host.c) built against the dylib at `dylib`, in `out`."""
    sdk = _xcrun_find("--sdk", "macosx", "--show-sdk-path")
    clang = _xcrun_find("--sdk", "macosx", "-f", "clang")
    obj = out / f"{source.stem}.o"
    binary = out / source.stem
    compile_ = subprocess.run(
        [
            clang,
            "-isysroot",
            sdk,
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(AIR_INCLUDE),
            "-c",
            str(source),
            "-o",
            str(obj),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert compile_.returncode == 0, compile_.stderr
    link = subprocess.run(
        [
            clang,
            "-isysroot",
            sdk,
            str(obj),
            str(dylib),
            f"-Wl,-rpath,{dylib.parent}",
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert link.returncode == 0, link.stderr
    subprocess.run(["codesign", "-f", "-s", "-", str(binary)], capture_output=True, check=False)
    return binary


def compile_metal(source: str, out: Path, name: str = "kernels") -> Path:
    """Metal source to a .metallib in `out`, through xcrun's metal and metallib."""
    (out / f"{name}.metal").write_text(source)
    for command in (
        ["metal", "-c", f"{name}.metal", "-o", f"{name}.air"],
        ["metallib", f"{name}.air", "-o", f"{name}.metallib"],
    ):
        done = subprocess.run(
            ["xcrun", "--sdk", "macosx", *command],
            cwd=out,
            capture_output=True,
            text=True,
            check=False,
        )
        assert done.returncode == 0, done.stderr
    return out / f"{name}.metallib"


def cut_bitcode(metallib: Path, out: Path) -> dict[str, Path]:
    """Each function's module cut out of a .metallib, by name.

    The container's layout is the one air_metal_test's parse_functions and air_metallib_parse
    read: the function list at 0x18, the bitcode section at 0x48, and in each entry the NAME,
    OFFT and MDSZ tags -- OFFT's third word is the module's offset in the section, MDSZ its size.
    """
    data = metallib.read_bytes()
    (list_at,) = struct.unpack_from("<Q", data, 0x18)
    (section_at,) = struct.unpack_from("<Q", data, 0x48)
    (count,) = struct.unpack_from("<I", data, list_at)
    modules: dict[str, Path] = {}
    p = list_at + 4
    for _ in range(count):
        (size,) = struct.unpack_from("<I", data, p)
        entry = data[p : p + size]
        tags: dict[bytes, bytes] = {}
        q = 4
        while q < size and entry[q : q + 4] != b"ENDT":
            (length,) = struct.unpack_from("<H", entry, q + 4)
            tags[entry[q : q + 4]] = entry[q + 6 : q + 6 + length]
            q += 6 + length
        name = tags[b"NAME"].rstrip(b"\0").decode()
        (offset,) = struct.unpack_from("<Q", tags[b"OFFT"], 16)
        (module_size,) = struct.unpack_from("<Q", tags[b"MDSZ"])
        path = out / f"{name}.bc"
        path.write_bytes(data[section_at + offset : section_at + offset + module_size])
        modules[name] = path
        p += size
    return modules


def run_kernel(
    harness: Path,
    bitcode: Path,
    function: str,
    threads: int,
    input_path: Path,
    output_path: Path,
    *,
    software: bool,
    extra_env: dict[str, str] | None = None,
    texture: tuple[Path, int, int, int, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    """One dispatch of one kernel through the harness; the output buffer lands in `output_path`.

    `texture` is (TEX.bin, PIXELFORMAT, WIDTH, HEIGHT, SWIZZLE): the harness writes TEX.bin's
    bytes into a texture of that shape and binds a view of it, with that swizzle, at texture
    index 0 (tests/air_kernel_host.c).
    """
    env = {**os.environ, **ALWAYS_ENV}
    if software:
        env["RWA_SOFTWARE"] = "1"
    if extra_env:
        env.update(extra_env)
    command = [
        str(harness),
        str(bitcode),
        function,
        str(threads),
        str(input_path),
        str(output_path),
    ]
    if texture is not None:
        tex_path, pixel_format, width, height, swizzle = texture
        command += [str(tex_path), str(pixel_format), str(width), str(height), swizzle]
    return subprocess.run(
        command,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
