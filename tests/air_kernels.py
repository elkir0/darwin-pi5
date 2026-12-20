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
) -> subprocess.CompletedProcess[str]:
    """One dispatch of one kernel through the harness; the output buffer lands in `output_path`."""
    env = {**os.environ, **ALWAYS_ENV}
    if software:
        env["RWA_SOFTWARE"] = "1"
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [str(harness), str(bitcode), function, str(threads), str(input_path), str(output_path)],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
