"""What a Metal function takes: the reader of tools/gpu/air/air_reflect.c, and the pipeline
reflection the driver makes of it (tools/gpu/metal/DtvMetalReflection.m).

SceneKit binds every buffer of a draw by its pipeline's reflection, so a wrong name or a wrong
size is an empty view. Three programs look at both ends, over the functions of
``tests/metal_reflection.metal`` as Apple's ``metal`` compiles them:

- ``tests/air_reflect_host.c``, the reader alone, with the address and undefined-behaviour
  sanitizers: what it reads, printed and compared with the source here, then files cut short,
  bytes changed, and metadata whose nodes, strings and numbers were exchanged, or that was made
  to nest, to loop and to share;
- ``tests/metal_reflection_host.m`` ``compare``: each pipeline is also made by the driver of this
  Mac's own GPU, and every public property of the two reflections, down to the last member, has to
  be the same;
- the same program's ``driver`` and ``missing``: the device's methods, with the options, the
  completion handlers and OpenGL's own object, and Metal without one of the classes, selectors or
  ivars this needs.

No test here opens a window or reaches WindowServer, and none may (``tests/test_gldrawable.py``):
``sandbox-exec`` refuses its services, and the program refuses to run without that.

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
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from tests import air_kernels as ak
from tests.test_metal_device import SANDBOX, command

METAL_DIR = ak.ROOT / "tools" / "gpu" / "metal"
SHADERS = ak.ROOT / "tests" / "metal_reflection.metal"
READER_HOST = ak.ROOT / "tests" / "air_reflect_host.c"
METAL_HOST = ak.ROOT / "tests" / "metal_reflection_host.m"
SOURCES = ("air_to_nir.c", "air_reflect.c", "air_metal.c")
SCENEKIT = Path(
    "/System/Library/Frameworks/SceneKit.framework/Versions/A/Resources/default.metallib"
)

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
# the three lookups DtvMetalReflection.m makes, so that the host can answer that one fails
LOOKUPS = ("objc_getClass", "class_getInstanceMethod", "class_getInstanceVariable")

needs_metal_driver = pytest.mark.skipif(
    platform.system() != "Darwin"
    or platform.machine() != "arm64"
    or shutil.which("sandbox-exec") is None,
    reason="Metal of an arm64 Mac, and sandbox-exec",
)


@pytest.fixture(scope="module")
def shaders(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_metal()
    out = tmp_path_factory.mktemp("reflection")
    command("xcrun", "--sdk", "macosx", "metal", SHADERS, "-o", out / "shaders.metallib")
    return out / "shaders.metallib"


@pytest.fixture(scope="module")
def modules(shaders: Path) -> dict[str, Path]:
    return ak.cut_bitcode(shaders, shaders.parent)


# ---- the reader alone ---------------------------------------------------------


def build_reader(tree: Path) -> Path:
    """The reader's host with every file of the translator, all of it instrumented. Kept, as
    ``build_patched_library`` keeps its own, under a hash of what it is made of."""
    entries = json.loads((tree / "compile_commands.json").read_text())
    ours = [e for e in entries if "/libair.a.p/" in e["output"]]
    names = sorted({Path(e["file"]).name for e in ours} | {"air_reflect.c"})
    parts = [READER_HOST, Path(__file__), *sorted(ak.AIR_INCLUDE.glob("*.h"))]
    parts += [ak.AIR_INCLUDE / name for name in names]
    key = hashlib.sha256(b"".join(p.read_bytes() for p in parts) + str(tree).encode())
    out = Path(tempfile.gettempdir()) / "dtv-patched-air" / f"reflect-{key.hexdigest()[:16]}"
    program = out / "air_reflect_host"
    if program.is_file():
        return program
    out.mkdir(parents=True, exist_ok=True)
    # the tree's own flags for a file of this archive, without its files
    words = shlex.split(ours[0]["command"])
    flags = []
    for word, before in zip(words, ["", *words], strict=False):
        if before not in ("-o", "-MF", "-MQ") and word not in ("-o", "-MF", "-MQ", "-MD", "-c"):
            flags.append(word)
    flags = [f for f in flags if not f.endswith(".c")]
    # this directory's headers before the tree's copy of them
    flags[1:1] = ["-I", str(ak.AIR_INCLUDE)]
    flags += [*SANITIZE, "-g", "-O1"]

    def build(source: Path) -> Path:
        obj = out / f"{source.name}.o"
        extra = []
        if source.name == "air_reflect.c":
            extra = ["-Dair_module_read=test_module_read", "-Wextra", "-Werror"]
        elif source == READER_HOST:
            extra = ["-Wextra", "-Werror"]
        # Mesa's own headers are not clean under -Wextra
        clean = ("unused-parameter", "sign-compare", "missing-field-initializers")
        extra += [f"-Wno-{warning}" for warning in clean] if extra else []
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
        objects = list(pool.map(build, [READER_HOST, *(ak.AIR_INCLUDE / n for n in names)]))
    linker = [words[0] + "++", *SANITIZE]
    if "-isysroot" in words:
        linker += ["-isysroot", words[words.index("-isysroot") + 1]]
    archives = [str(tree / a) for a in ARCHIVES]
    made = out / "linked"
    command(*linker, *objects, *archives, "-lm", "-lz", "-o", made)
    made.rename(program)
    return program


@pytest.fixture(scope="module")
def reader() -> Path:
    tree = ak.mesa_host_tree()
    if tree is None:
        pytest.skip(ak.PATCHED_HINT)
    return build_reader(tree)


def read(reader: Path, mode: str, module: Path, *args: object) -> str:
    done = subprocess.run(
        [str(reader), mode, str(module), *(str(a) for a in args)],
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=300,
        env={**os.environ, "UBSAN_OPTIONS": "print_stacktrace=1"},
    )
    assert "Sanitizer" not in done.stderr and done.returncode in (0, 1), done.stderr[-4000:]
    assert "broken" not in done.stdout, done.stdout
    return done.stdout


# What the source of each function says, by hand: MTLDataType 3 float, 5 float3, 6 float4,
# 15 float4x4, 1 struct, 2 array, 58 texture, 60 pointer; access 0 read, 1 read-write, 2 write.
SHOWN = {
    "partly": """\
buffer 0 m count 1 access 0 size 64 align 16
  to 15 access 0 size 64 align 16 constant
attributes 0x21
""",
    "flat_fragment": """\
buffer 0 leaves count 1 access 0 size 64 align 16
  to 1 access 0 size 64 align 16 constant
    struct
      c @0 type 6
      p @16 type 2
        3 of 5 every 12 ids 0
attributes 0x0
""",
    # a constant buffer of three bytes a pixel, and one of a byte, bind at multiples of 4
    "plain_vertex": """\
buffer 0 p count 1 access 0 size 12 align 4
  to 5 access 0 size 12 align 4 constant
buffer 7 c count 1 access 0 size 8 align 8
  to 19 access 0 size 8 align 8 constant
buffer 8 small count 1 access 0 size 1 align 4
  to 49 access 0 size 1 align 4 constant
attributes 0x0
""",
    # threadgroup memory is what is in it; v, tb and tc are declared and not read; a reference to
    # an array is one to its element, as Apple's compiler writes it
    "small": """\
texture 0 us count 1 access 0 size 0 align 0
  texture 2 of 41 access 0
buffer 0 v count 1 access 0 size 12 align 4 unused
  to 5 access 0 size 12 align 4 constant
threadgroup 0 tu count 1 access 1 size 4 align 4
threadgroup 2 tb count 1 access 0 size 1 align 1 unused
threadgroup 3 tc count 1 access 1 size 1 align 1 unused
attributes 0x0
""",
    # a list: `next` points at the struct it is in
    "nodes": """\
buffer 0 head count 1 access 1 size 24 align 8
  to 1 access 1 size 24 align 8 ids
    struct ids
      v @0 type 3 id 0
      next @8 type 60 id 1
        to 1 access 1 size 24 align 8 above
      data @16 type 60 id 2
        to 6 access 1 size 16 align 16
attributes 0x0
""",
    # attributes of the control points and one of the patch
    "tessellated": """\
buffer 0 m count 1 access 0 size 64 align 16
  to 15 access 0 size 64 align 16 constant
attributes 0x23
""",
}


@pytest.mark.parametrize("name", SHOWN)
def test_the_arguments_of_the_source(reader: Path, modules: dict[str, Path], name: str) -> None:
    assert read(reader, "show", modules[name], name) == SHOWN[name]


def test_members_of_a_struct(reader: Path, modules: dict[str, Path]) -> None:
    """Nested structs, an array of structs, a two-dimensional array, packed and matrix types."""
    text = read(reader, "show", modules["meshes"], "meshes")
    for line in (
        "buffer 1 u count 1 access 0 size 1344 align 16",
        "      mvp @0 type 15",
        "      lights @64 type 2\n        8 of 1 every 128 ids 0",
        "            direction @32 type 5",
        "            n @112 type 2\n              4 of 29 every 4 ids 0",
        "      inner @1104 type 1\n        struct\n          h @0 type 17",
        "            2 of 52 every 4 ids 0",
        "      grid @1160 type 2\n        15 of 3 every 4 ids 0",
        "      h42 @1312 type 26",
        "buffer 2 x count 1 access 0 size 16 align 16",
        "buffer 3 unused count 1 access 0 size 4 align 4 unused",
        "attributes 0x3",
    ):
        assert f"{line}\n" in text, line


def test_ids_of_an_argument_buffer(reader: Path, modules: dict[str, Path]) -> None:
    text = read(reader, "show", modules["argument_buffer"], "argument_buffer")
    for line in (
        "      ts @0 type 2 id 0\n        4 of 58 every 0 ids 1 values",
        "      ms @56 type 2 id 7\n        4 of 1 every 0 ids 2 values",
        "      am @120 type 1 id 15",
        "      aa @152 type 1 id 19",
        "      mix @528 type 2 id 77\n        3 of 1 every 32 ids 3 values",
        "      inl @912 type 1 id 200",
        "      px @396 type 70 id 50 pixels 70 as 19",
        "        to 1 access 0 size 16 align 8 constant ids",
    ):
        assert f"{line}\n" in text, line


def test_function_constants(reader: Path, modules: dict[str, Path]) -> None:
    """An argument whose constant is false does not exist; an index can be a constant."""
    on = read(reader, "show", modules["special"], "special", "0=1", "1=3").splitlines()
    off = read(reader, "show", modules["special"], "special", "0=0", "1=2").splitlines()
    assert [x.split(" count")[0] for x in on if x[0] != " "][:-1] == [
        "buffer 0 o",
        "buffer 1 a",
        "texture 3 t",
    ]
    assert [x.split(" count")[0] for x in off if x[0] != " "][:-1] == [
        "buffer 0 o",
        "buffer 2 b",
        "texture 2 t",
    ]


def test_no_such_function(reader: Path, modules: dict[str, Path]) -> None:
    text = read(reader, "show", modules["small"], "smaller")
    assert text == "reflection: no function smaller to describe\n"


@pytest.mark.parametrize(
    ("shape", "answer"),
    [
        ("ring", "a struct inside itself"),
        ("graph", None),  # 40 structs, 2^40 ways down
        ("deepest", None),  # 64 structs
        ("deep", "structs nested deeper than 64"),
        ("deeper", "structs nested deeper than 64"),  # 200,000
        ("joined", "structs nested deeper than 64"),  # by chains that are short one by one
        ("wide", "more than 65536 fields"),
        ("long", "field 0 of a struct is not one"),  # a name of 5000 characters
    ],
)
def test_metadata_no_compiler_wrote(
    reader: Path, modules: dict[str, Path], shape: str, answer: str | None
) -> None:
    text = read(reader, "made", modules["compute"], "compute", shape).strip()
    assert text == (f"reflection: l: {answer}" if answer else "read")


@pytest.mark.parametrize("name", ["compute", "argument_buffer", "textures", "tessellated"])
def test_hostile_modules(reader: Path, modules: dict[str, Path], name: str) -> None:
    """No crash, no loop, no undefined behaviour, and a result that holds together or a reason."""
    cut = read(reader, "cut", modules[name], name)
    flipped = read(reader, "flip", modules[name], name, 20000)
    shuffled = read(reader, "shuffle", modules[name], name, 20000)
    counts = [int(text.split()[0]) for text in (cut, flipped, shuffled)]
    # a good part is still read, and a good part is refused: neither run is idle
    assert counts[0] >= 1 and 2000 < counts[1] < 19000 and 2000 < counts[2] < 19900, counts


# ---- the two reflections ------------------------------------------------------


@pytest.fixture(scope="module")
def program(shaders: Path) -> Path:
    """The harness, with the plug-in's sources and its embedded shaders."""
    out = shaders.parent
    metal = ("xcrun", "--sdk", "macosx", "metal")
    for name in ak.PLUGIN_SHADERS:
        air = out / f"{name}.air"
        command(*metal, "-std=metal3.0", "-c", METAL_DIR / f"{name}.metal", "-o", air)
        data = air.read_bytes()
        (out / f"{name}_air.h").write_text(
            f"static const unsigned char {name}_air[] = {{{', '.join(map(str, data))}}};\n"
            f"static const unsigned int {name}_air_len = {len(data)}u;\n"
        )
    clang = ("xcrun", "--sdk", "macosx", "clang", "-fno-objc-arc", "-O1", "-g")
    warnings = ("-Wall", "-Wextra", "-Werror")
    command(
        *(*clang, *warnings, "-c", METAL_DIR / "DtvMetalReflection.m"),
        *(f"-D{name}=test_{name.split('_', 1)[1]}" for name in LOOKUPS),
        *("-o", out / "reflection.o"),
    )
    frameworks = ("CoreFoundation", "Foundation", "IOKit", "IOSurface", "Metal")
    command(
        *(*clang, *warnings, '-DDTV_AIR_LIBRARY=getenv("TEST_AIR_LIBRARY")'),
        *("-I", METAL_DIR, "-I", out, "-lobjc"),
        *(word for name in frameworks for word in ("-framework", name)),
        *(METAL_HOST, out / "reflection.o"),
        *(METAL_DIR / f"{name}.m" for name in ("drawable", "stitchable", "glcoreir", "gldrawable")),
        METAL_DIR / "ycbcr_target.m",
        *("-o", out / "metal_reflection_host"),
    )
    return out / "metal_reflection_host"


@pytest.fixture(scope="module")
def library(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return ak.patched_library(tmp_path_factory, *SOURCES)


def run(program: Path, library: Path, metallib: Path, *args: str) -> tuple[str, str]:
    done = subprocess.run(
        ["sandbox-exec", "-p", SANDBOX, str(program), str(metallib), *args],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=600,
        check=False,
        env={
            **os.environ,
            **ak.ALWAYS_ENV,
            "MESA_LOG_FILE": "/dev/null",
            "RWA_SOFTWARE": "1",
            "TEST_AIR_LIBRARY": str(library),
        },
    )
    if "no library" in done.stdout:
        pytest.skip(done.stdout.strip())
    assert done.returncode == 0, done.stdout[-4000:] + done.stderr[-4000:]
    assert "FAIL" not in done.stdout and "checks, 0 failed" in done.stdout, done.stdout
    return done.stdout, done.stderr


@needs_metal_driver
def test_the_same_as_apples_driver(program: Path, library: Path, shaders: Path) -> None:
    out, _ = run(program, library, shaders, "compare")
    assert "35 checks, 0 failed" in out


@needs_metal_driver
def test_the_device_answers_it(program: Path, library: Path, shaders: Path) -> None:
    out, _ = run(program, library, shaders, "driver")
    assert "24 checks, 0 failed" in out


@needs_metal_driver
@pytest.mark.skipif(not SCENEKIT.is_file(), reason="no SceneKit library on this Mac")
def test_scenekits_own_functions(program: Path, library: Path) -> None:
    out, _ = run(program, library, SCENEKIT, "functions")
    found = re.search(r"functions: (\d+) compared, \d+ skipped, 0 differ", out)
    assert found is not None and int(found[1]) > 100, out


def looked_up() -> list[str]:
    """Every class, selector and list the builder asks Metal for, from its own source."""
    source = (METAL_DIR / "DtvMetalReflection.m").read_text()
    classes = re.findall(r'class_named\("(\w+)"\)', source)
    lists = re.findall(r'list_of\(metal\.\w+, "(\w+)"\)', source)
    table = source[source.index("#define SELECTORS(X)") : source.index("static struct {")]
    # a selector's text goes over two lines when it is long
    selectors = [
        "".join(re.findall(r'"([^"]*)"', entry)) for entry in re.split(r"\bX\(", table)[1:]
    ]
    return classes + selectors + lists


def test_the_builders_table() -> None:
    names = looked_up()
    assert len(names) == len(set(names)) + 2, names  # two selectors belong to two classes
    assert len(names) > 30 and all(names)


@needs_metal_driver
@pytest.mark.parametrize("name", sorted(set(looked_up())))
def test_metal_without_one_of_them(program: Path, library: Path, shaders: Path, name: str) -> None:
    """The pipeline is made all the same, with no reflection and one line that says why."""
    out, err = run(program, library, shaders, "missing", name)
    assert "2 checks, 0 failed" in out
    assert err.count("has no reflection: ") == 1, err
    assert f"has no reflection: Metal has no {name} here\n" in err


@needs_metal_driver
def test_an_older_compiler_library(program: Path, library: Path, shaders: Path) -> None:
    out, err = run(program, library, shaders, "missing", "rwa_module_reflect")
    assert "2 checks, 0 failed" in out
    assert err.count("libdtv-air.dylib has no rwa_module_reflect") == 1, err


@needs_metal_driver
@pytest.mark.parametrize("mode", ["archive", "archive-ws"])
def test_fail_on_binary_archive_miss(
    program: Path, library: Path, shaders: Path, mode: str
) -> None:
    """MTLPipelineOptionFailOnBinaryArchiveMiss: empty archive misses except for WindowServer."""
    out, _ = run(program, library, shaders, mode)
    assert "11 checks, 0 failed" in out
