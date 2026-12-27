"""What the AIR tests share: the harnesses, the Metal toolchain, one dispatch.

``tests/air_kernel_host.c`` is built here against a libdtv-air.dylib -- the host's (softpipe) or
the host-v3d one (the Pi 5's V3D over the fake kernel) -- and Metal source is compiled to a
.metallib whose functions are cut out one module each, the way Metal hands a driver a function's
bytes. A kernel is then dispatched through the harness and its output buffer read back.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import os
import platform
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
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

# the shaders of the Metal plug-in's own, which scripts/build-metal-macos.sh embeds in it
PLUGIN_SHADERS = ("rw_null", "rw_depth", "rw_ycbcr_load", "rw_ycbcr_luma", "rw_ycbcr_chroma")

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


def virtual_mac() -> bool:
    """Whether this Mac is a virtual machine, as those of GitHub's Actions are: its GPU and its
    video decoders are the host's, through a paravirtual device, and no reference for ours."""
    asked = ["sysctl", "-n", "kern.hv_vmm_present"]
    if platform.system() != "Darwin":
        return False
    done = subprocess.run(asked, capture_output=True, text=True, check=False)
    return done.stdout.strip() == "1"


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


def assemble_kernels(llvm_as: str, name: str, out_dir: Path) -> dict[str, Path]:
    """tools/gpu/air/tests/NAME.ll, a fixture of several kernels, assembled to one module per
    kernel, by name: the translator takes a module's one entry point, as Metal hands it over."""
    text = (FIXTURE_DIR / f"{name}.ll").read_text()
    entries = re.findall(r"^!(\d+) = !\{ptr @(\w+), !\d+, !\d+\}$", text, re.M)
    assert entries, f"no kernel in {name}.ll"
    modules = {}
    for node, kernel in entries:
        only = re.sub(r"^!air\.kernel = .*$", f"!air.kernel = !{{!{node}}}", text, flags=re.M)
        modules[kernel] = out_dir / f"{kernel}.bc"
        done = subprocess.run(
            [llvm_as, "-o", str(modules[kernel]), "-"],
            input=only,
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        assert done.returncode == 0, f"llvm-as failed on {name}.ll:\n{done.stderr}"
    return modules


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


def mesa_host_tree(name: str = "mesa-host") -> Path | None:
    """The read-only Mesa host build a patched library is relinked from: softpipe's, or with
    "mesa-host-v3d" the V3D's over the fake kernel.

    The worktree's own build first, then the main checkout's, the way test_glcoreir.py looks
    for v3d-dryrun. None when neither has been built.
    """
    for candidate in (
        ROOT / "build" / name / "mesa",
        Path.home() / "dev" / "darwin-pi5" / "build" / name / "mesa",
    ):
        commands = candidate / "compile_commands.json"
        if commands.is_file() and (candidate / "build.ninja").is_file():
            return candidate
    return None


PATCHED_HINT = "no read-only Mesa host build tree to relink the translator from"


def build_patched_library(
    out_root: Path, *sources: str, tree_name: str = "mesa-host"
) -> Path | None:
    """A libdtv-air.dylib in `out_root` with the worktree's translator `sources` compiled in.

    The Mesa host build tree is read-only, so each named file of tools/gpu/air/ is compiled
    with the tree's own command (its compile_commands.json entry, the source path swapped)
    and the dylib relinked from the tree's archives, the recompiled objects replacing their
    members in a copy of libair.a, or their own object (air_metal.c is linked by itself). The
    result is content-addressed: a directory named by a hash of the sources, the headers beside
    them and the tree with its libair.a, so an edit or a new Mesa build rebuilds, and two test
    files share one build. air_metal.c brings along the library's sources that the tree does not
    have yet: it calls them, and they are in no archive there.
    None when the tree or ninja is absent; the tree itself is never written to.
    """
    tree = mesa_host_tree(tree_name)
    ninja = shutil.which("ninja")
    if tree is None or ninja is None:
        return None
    commands = json.loads((tree / "compile_commands.json").read_text())
    if "air_metal.c" in sources:
        known = {Path(entry["file"]).name for entry in commands} | set(sources)
        listed_sources = (AIR_INCLUDE / "meson.build").read_text()
        sources += tuple(
            path.name
            for path in sorted(AIR_INCLUDE.glob("*.c"))
            if path.name not in known and f"'{path.name}'" in listed_sources
        )
    inputs = [AIR_INCLUDE / name for name in sources] + sorted(AIR_INCLUDE.glob("*.h"))
    inputs += sorted(tree.glob("**/libair.a"))  # the rest of the translator, as the tree has it
    key = hashlib.sha256(
        b"".join(path.read_bytes() for path in inputs) + str(tree).encode()
    ).hexdigest()[:16]
    out = out_root / f"patched-{key}"
    dylib = out / "libdtv-air.dylib"
    if dylib.is_file():
        return dylib
    out.mkdir(parents=True, exist_ok=True)
    objects = []
    linked = {}  # (air_metal.c is an object of the dylib itself, not a member of libair.a)
    for name in sources:
        built_as = name
        entry = next((e for e in commands if e["file"].endswith(f"/air/{name}")), None)
        if entry is None:  # a file newer than the tree: as its neighbour, into the archive
            built_as = "air_to_nir.c"
            entry = next((e for e in commands if e["file"].endswith(f"/air/{built_as}")), None)
        assert entry is not None, f"no compile command for {name} in {tree}"
        rewritten = []
        skip = False
        for arg in shlex.split(entry["command"]):
            if skip:
                skip = False
                continue
            if arg == "-o":
                obj = out / f"{name}.o"
                rewritten += ["-o", str(obj)]
                if "/libair.a.p/" in entry["output"]:
                    objects.append(obj)
                else:
                    linked[entry["output"]] = obj
                skip = True
                continue
            if arg in ("-MF", "-MQ"):
                skip = True
                continue
            if arg == "-MD":
                continue
            if arg.endswith(f"/air/{built_as}") and not arg.startswith("-"):
                rewritten.append(str(AIR_INCLUDE / name))
                continue
            rewritten.append(arg)
        done = subprocess.run(rewritten, cwd=tree, capture_output=True, text=True)
        assert done.returncode == 0, done.stderr[-4000:]
    archive = out / "libair.a"
    shutil.copy(tree / "src" / "compiler" / "air" / "libair.a", archive)
    if objects:
        subprocess.run(
            ["ar", "r", str(archive), *(str(o) for o in objects)], check=True, capture_output=True
        )
    listed = subprocess.run(
        [ninja, "-C", str(tree), "-t", "commands", "src/gallium/libdtv-air.dylib"],
        capture_output=True,
        text=True,
    )
    assert listed.returncode == 0, listed.stderr
    link = next(
        (ln for ln in listed.stdout.splitlines() if " -o src/gallium/libdtv-air.dylib " in ln),
        None,
    )
    assert link is not None, "no link command for libdtv-air.dylib in the build tree"
    link = link.replace("-o src/gallium/libdtv-air.dylib", f"-o {dylib}")
    link = link.replace("src/compiler/air/libair.a", str(archive))
    for built, obj in linked.items():
        assert built in link, f"{built} is not in the link command of {tree}"
        link = link.replace(built, str(obj))
    done = subprocess.run(shlex.split(link), cwd=tree, capture_output=True, text=True)
    assert done.returncode == 0, done.stderr[-4000:]
    subprocess.run(["codesign", "-f", "-s", "-", str(dylib)], capture_output=True, check=False)
    return dylib


def patched_library(
    tmp_path_factory: pytest.TempPathFactory, *sources: str, tree_name: str = "mesa-host"
) -> Path:
    """The fixture body for a test module that needs the worktree's translator built in."""
    out_root = Path(tempfile.gettempdir()) / "dtv-patched-air"
    dylib = build_patched_library(out_root, *sources, tree_name=tree_name)
    if dylib is None:
        pytest.skip(PATCHED_HINT)
    return dylib


def link_fixture(name: str, out: Path) -> Path:
    """tools/gpu/air/tests/NAME.ll as a .metallib this Mac's own Metal loads, through xcrun's air-as
    and metallib. Its AIR is macOS 27's, the first with the opaque pointers of our fixtures."""
    if int(platform.mac_ver()[0].split(".")[0] or 0) < 27:
        pytest.skip("this Mac's Metal does not read AIR of macOS 27")
    air, metallib = out / f"{name}.air", out / f"{name}.metallib"
    for command in (
        ["air-as", str(FIXTURE_DIR / f"{name}.ll"), "-o", str(air)],
        ["metallib", str(air), "-o", str(metallib)],
    ):
        _xcrun_find("--sdk", "macosx", *command)
    return metallib


def mac_answers(
    metallib: Path, kernels: list[str], threads: int, input_path: Path, out: Path
) -> dict[str, bytes]:
    """What this Mac's own GPU writes for each kernel dispatched as ``run_kernel`` does it
    (tests/metal_kernel_ref.m): offscreen, by a command-line program. Skips without a GPU."""
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        pytest.skip("the reference is an Apple GPU")
    reference = out / "metal_kernel_ref"
    clang = ["clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "-framework", "Foundation"]
    source = ROOT / "tests" / "metal_kernel_ref.m"
    _xcrun_find("--sdk", "macosx", *clang, "-framework", "Metal", "-o", str(reference), str(source))
    done = subprocess.run(
        [str(reference), str(metallib), str(threads), str(input_path), str(out), *kernels],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    if done.returncode == 2:
        pytest.skip("no Metal device")
    assert done.returncode == 0, done.stderr
    return {kernel: (out / f"{kernel}.bin").read_bytes() for kernel in kernels}
