"""The panic log core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_paniclog.c`` and ``dtv_paniclog.h`` are the core of ``DtvPanicLog``:
the copy of the kernel's panic log that the bootloader kept in RAM (``bootloader/src/paniclog.h``)
checked, served as a read-only disk of 1 MiB, and known to have been read to its end. The
core reaches the copy only through the pointer it is given; this test builds it unchanged
with ``tests/dtv_paniclog_host.c`` under AddressSanitizer and UndefinedBehaviorSanitizer,
over a buffer of exactly 1 MiB and destinations of exactly the bytes asked for.

The scenarios cover what is and is not a log (none, a log, the magic with offsets outside
the copy, a wrong checksum), the record the bootloader leaves, the root device the driver
waits for, reads by pieces and out of order, reads past the end, a refused write, and the
disk complete once the last byte was read and not before.

The layout of the header is XNU's ``struct embedded_panic_header``
(``osfmk/kern/debug.h``): when the kernel's sources are there (``third_party/xnu``, or the
tree ``DTV_XNU_SOURCE`` names), the offsets and the size the core is built with are read from
that very header, compiled on the host, so that a new version of it cannot pass unseen.

The core must also compile alone, strictly, as C11.
"""

from __future__ import annotations

import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_paniclog.c"
CORE_H = KEXT / "dtv_paniclog.h"
SHELL_CPP = KEXT / "DtvPanicLog.cpp"
HOST_SOURCE = ROOT / "tests" / "dtv_paniclog_host.c"
# The kernel's sources: third_party/xnu once fetched (make xnu-fetch), or the tree
# DTV_XNU_SOURCE names, a kernel tree elsewhere.
XNU_DEBUG_H = (
    Path(os.environ.get("DTV_XNU_SOURCE", str(ROOT / "third_party" / "xnu")))
    / "osfmk"
    / "kern"
    / ("debug.h")
)

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]

EXPECTED_SCENARIOS = [
    "test_no_log",
    "test_a_log",
    "test_magic_but_offsets_outside",
    "test_wrong_checksum",
    "test_crc32",
    "test_record",
    "test_root",
    "test_pieces_in_order",
    "test_out_of_order",
    "test_past_the_end",
    "test_write_refused",
    "test_whole_at_once_and_full_size",
]

MIN_CHECKS = 6000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def core_constant(name: str) -> int:
    """A ``#define`` of the core's header, as an integer."""
    text = CORE_H.read_text()
    found = re.search(rf"^#define {name} (0x[0-9a-f]+u|\d+u?)\b", text, re.M)
    assert found is not None, name
    return int(found[1].rstrip("u"), 0)


def test_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_paniclog.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-c",
            str(CORE_C),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    for language, name in (("c", "include_only.c"), ("c++", "include_only.cpp")):
        tu = tmp_path / name
        tu.write_text(
            '#include "dtv_paniclog.h"\nint dtv_paniclog_include_check(void) { return 0; }\n'
        )
        inc = tmp_path / f"{name}.o"
        std = "-std=c11" if language == "c" else "-std=c++17"
        built = subprocess.run(
            [
                cc,
                std,
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pedantic",
                f"-I{KEXT}",
                "-c",
                str(tu),
                "-o",
                str(inc),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_core_reaches_the_copy_through_its_arguments_only() -> None:
    """No register, no assembler, no log and no wait in the core: it is built in the kext and
    on the host, and the shell does all that."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in (
        "volatile",
        "asm",
        "__asm",
        "mmio",
        "IOLog",
        "printf",
        "msleep",
        "delay(",
        "malloc",
    ):
        assert forbidden not in code, forbidden
    includes = re.findall(r"^#include <([a-z.]+)>", code, re.M)
    assert sorted(includes) == ["stddef.h", "string.h"]


def test_host(tmp_path: Path) -> None:
    """The whole suite over a copy of 1 MiB, under ASan and UBSan."""
    cc = compiler()
    binary = tmp_path / "dtv_paniclog_host"
    built = subprocess.run(
        [cc, *BUILD_FLAGS, f"-I{KEXT}", str(HOST_SOURCE), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    stdout = ran.stdout.decode(errors="replace")
    stderr = ran.stderr.decode(errors="replace")
    assert ran.returncode == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    assert "AddressSanitizer" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)


def test_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(void)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


# --- The layout, against the kernel's own header ---------------------------------------------


def test_the_header_is_the_kernel_s(tmp_path: Path) -> None:
    """The offsets, the size and the magic of ``struct embedded_panic_header`` as the core is
    built with them are those of ``osfmk/kern/debug.h`` in the kernel's sources: the header
    is copied out of it, as it stands, and compiled on the host."""
    if not XNU_DEBUG_H.is_file():
        pytest.skip("no kernel sources: make xnu-fetch, or name a tree with DTV_XNU_SOURCE")
    text = XNU_DEBUG_H.read_text(errors="replace")
    # From the struct's brace to its own end: a brace at the head of a line, which the
    # union inside it does not have (it is indented).
    struct = re.search(
        r"^struct embedded_panic_header \{.*?^\} __attribute__\(\(packed\)\);", text, re.S | re.M
    )
    magic = re.search(r"^#define EMBEDDED_PANIC_MAGIC .*$", text, re.M)
    osversion = re.search(r"^#define EMBEDDED_PANIC_HEADER_OSVERSION_LEN .*$", text, re.M)
    assert struct is not None and magic is not None and osversion is not None
    cc = compiler()
    source = tmp_path / "header.c"
    # The header uses Apple's fixed-width types and its UUID string; both are declared as
    # the kernel's headers declare them.
    # The struct as the kernel's headers let it compile: Apple's fixed-width types, its
    # UUID string of 37 characters (bsd/sys/_types.h), its flags as the plain integer the
    # options declare, and the two defines of the header itself, verbatim.
    prelude = (
        "#include <stdint.h>\n"
        "#include <stddef.h>\n"
        "#include <stdio.h>\n"
        "typedef char uuid_string_t[37];\n"
        "typedef uint64_t eph_panic_flags_t;\n" + osversion.group(0) + "\n" + magic.group(0) + "\n"
    )
    fields = (
        "sizeof(struct embedded_panic_header)",
        "offsetof(struct embedded_panic_header, eph_crc)",
        "offsetof(struct embedded_panic_header, eph_version)",
        "offsetof(struct embedded_panic_header, eph_panic_log_offset)",
        "offsetof(struct embedded_panic_header, eph_stackshot_offset)",
        "offsetof(struct embedded_panic_header, eph_other_log_offset)",
        "sizeof(((struct embedded_panic_header *)0)->eph_panic_log_offset)",
    )
    source.write_text(
        prelude
        + struct.group(0)
        + "\n"
        + "int main(void)\n{\n"
        + '    printf("%u %u %u %u %u %u %u 0x%x\\n", '
        + ", ".join(f"(unsigned){field}" for field in fields)
        + ", (unsigned)EMBEDDED_PANIC_MAGIC);\n"
        + "    return 0;\n}\n"
    )
    binary = tmp_path / "header"
    built = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Werror", str(source), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    ran = subprocess.run([str(binary)], capture_output=True, check=True, text=True)
    size, crc, version, log, stackshot, other, section, magic_value = ran.stdout.split()
    assert (int(size), int(crc), int(version), int(log), int(stackshot), int(other)) == (
        core_constant("DTV_PANICLOG_HEADER"),
        core_constant("DTV_PANICLOG_CRC"),
        core_constant("DTV_PANICLOG_VERSION"),
        core_constant("DTV_PANICLOG_PANIC_LOG"),
        core_constant("DTV_PANICLOG_STACKSHOT"),
        core_constant("DTV_PANICLOG_OTHER_LOG"),
    )
    assert int(section) == core_constant("DTV_PANICLOG_SECTION_BYTES") // 2
    assert int(magic_value, 16) == core_constant("DTV_PANICLOG_MAGIC") == 0x46554E4B
    # Three sections, the panic log, the stackshot and the other log, eight bytes apart.
    assert core_constant("DTV_PANICLOG_STACKSHOT") - core_constant(
        "DTV_PANICLOG_PANIC_LOG"
    ) == core_constant("DTV_PANICLOG_SECTION_BYTES")
    assert core_constant("DTV_PANICLOG_OTHER_LOG") - core_constant(
        "DTV_PANICLOG_STACKSHOT"
    ) == core_constant("DTV_PANICLOG_SECTION_BYTES")
    assert core_constant("DTV_PANICLOG_SECTIONS") == 3
    # The checksum is taken from eph_version to the end of the copy (PE_update_panic_crc).
    assert core_constant("DTV_PANICLOG_CHECKED_FROM") == core_constant("DTV_PANICLOG_VERSION")


def test_the_copy_is_the_one_the_loader_keeps() -> None:
    """The size of the copy is the loader's (bootloader/include/paniclog.h): 1 MiB in blocks
    of 512 bytes, and the record of it two u64."""
    paniclog_h = (ROOT / "bootloader" / "include" / "paniclog.h").read_text()
    loader_size = re.search(r"#define PANICLOG_SIZE (0x[0-9a-f]+u)", paniclog_h)
    loader_record = re.search(r"#define PANICLOG_RECORD_SIZE (\d+u)", paniclog_h)
    assert loader_size is not None and loader_record is not None
    assert int(loader_size[1].rstrip("u"), 16) == core_constant("DTV_PANICLOG_BYTES") == 0x100000
    assert int(loader_record[1].rstrip("u")) == core_constant("DTV_PANICLOG_RECORD_BYTES") == 16
    assert core_constant("DTV_PANICLOG_BLOCK") == 512
    assert core_constant("DTV_PANICLOG_BLOCKS") * core_constant(
        "DTV_PANICLOG_BLOCK"
    ) == core_constant("DTV_PANICLOG_BYTES")


# --- The shell's vtable, against Apple's collection ------------------------------------------
#
# The check of scripts/build-kext.sh, step 5, on the two files of this driver alone: it
# needs Apple's collection and an unstripped kernel of ours, which a checkout may not
# have. Name them with DTV_KEXT_COLLECTION and DTV_KERNEL_SYMBOLS to run it; without
# them it is skipped, and the reason says what was not checked.

KEXT_FLAGS = [
    "-target",
    "arm64-apple-macos13.0",
    "-mcpu=cortex-a76",
    "-mkernel",
    "-fno-rtti",
    "-fno-exceptions",
    "-fno-builtin",
    "-fno-common",
    "-nostdinc",
    "-O2",
    "-DKERNEL",
    "-DKERNEL_PRIVATE",
    "-DPRIVATE",
    "-DDRIVER_PRIVATE",
    "-DAPPLE",
    "-DNeXT",
    "-DDARWIN_TV_KEXT_ABI_MACOSX",
    "-Wall",
    "-Werror",
    "-Wno-c99-designator",
]


def test_the_vtable_of_the_shell_is_apple_s(tmp_path: Path) -> None:
    """DtvPanicLog's vtable against IOBlockStorageDevice of the collection, slot by slot:
    the 14 pure slots implemented, 8 overridden, nothing else of Apple's displaced. A
    method that fails to override its placeholder (a wrong signature) leaves a pure slot
    or displaces another: only this read of the linked vtable shows it."""
    collection = os.environ.get("DTV_KEXT_COLLECTION")
    kernel = os.environ.get("DTV_KERNEL_SYMBOLS")
    if not collection or not kernel:
        pytest.skip(
            "name Apple's collection and an unstripped kernel with DTV_KEXT_COLLECTION and "
            "DTV_KERNEL_SYMBOLS: the vtable was not checked"
        )
    if not shutil.which("xcrun"):
        pytest.skip("no Xcode: the vtable was not checked")
    # The inputs of scripts/build-kext.sh: the exported headers of a built kernel
    # (XNU_EXPORT_HDRS), the SDK's TargetConditionals.h, and the kernel's own headers.
    export = Path(
        os.environ.get(
            "XNU_EXPORT_HDRS", str(ROOT / "third_party" / "xnu" / "BUILD" / "obj" / "EXPORT_HDRS")
        )
    )
    xnu = Path(os.environ.get("DTV_XNU_SOURCE", str(ROOT / "third_party" / "xnu")))
    if not (export / "iokit").is_dir() or not (xnu / "EXTERNAL_HEADERS" / "stdint.h").is_file():
        pytest.skip("no built kernel to read the headers of: the vtable was not checked")
    sdk = tmp_path / "sdk"
    sdk.mkdir()
    sdk_path = subprocess.run(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], capture_output=True, text=True, check=True
    ).stdout.strip()
    shutil.copy(Path(sdk_path) / "usr" / "include" / "TargetConditionals.h", sdk)

    # The generator and the check are this repository's own tools: they run with the
    # interpreter that runs the tests.
    env = dict(os.environ, PYTHONPATH=str(ROOT))
    header = tmp_path / "IOBlockStorageDevice.h"
    generated = subprocess.run(
        [
            sys.executable,
            "-m",
            "tools.kexthdr",
            "generate",
            "--collection",
            collection,
            "--kernel",
            kernel,
            "--chain",
            "IOService:IOBlockStorageDevice",
            "--pure-names-from",
            "AppleVirtIOBlockStorageDevice",
            "--output",
            str(header),
        ],
        capture_output=True,
        env=env,
        check=False,
    )
    assert generated.returncode == 0, generated.stderr.decode(errors="replace")
    parts = ("osfmk", "bsd", "iokit", "libkern", "libsa", "pexpert", "security")
    flags = [
        *KEXT_FLAGS,
        f"-I{tmp_path}",
        f"-I{sdk}",
        f"-I{xnu / 'EXTERNAL_HEADERS'}",
        *(f"-I{export / part}" for part in parts),
    ]
    objects = []
    for source, extra in (
        (KEXT / "kmod_info.c", ["-std=gnu17", "-Wno-visibility"]),
        (SHELL_CPP, ["-fapple-kext", "-std=gnu++17"]),
        (CORE_C, ["-std=gnu17", "-Wno-visibility"]),
    ):
        obj = tmp_path / f"{source.stem}.o"
        built = subprocess.run(
            [
                "xcrun",
                "clang++" if source.suffix == ".cpp" else "clang",
                *flags,
                *extra,
                "-c",
                str(source),
                "-o",
                str(obj),
            ],
            capture_output=True,
            check=False,
        )
        assert built.returncode == 0, built.stderr.decode(errors="replace")
        objects.append(obj)
    bundle = tmp_path / "DtvPanicLog.kext"
    linked = subprocess.run(
        [
            "xcrun",
            "clang++",
            "-target",
            "arm64-apple-macos13.0",
            "-nostdlib",
            "-Xlinker",
            "-kext",
            *map(str, objects),
            "-o",
            str(bundle),
        ],
        capture_output=True,
        check=False,
    )
    assert linked.returncode == 0, linked.stderr.decode(errors="replace")
    checked = subprocess.run(
        [
            sys.executable,
            "-m",
            "tools.kexthdr",
            "check",
            "--collection",
            collection,
            "--class",
            "IOBlockStorageDevice",
            "--kext",
            str(bundle),
            "--kext-class",
            "DtvPanicLog",
        ],
        capture_output=True,
        env=env,
        check=False,
    )
    text = checked.stdout.decode()
    assert checked.returncode == 0, text + checked.stderr.decode(errors="replace")
    assert "14 pure implemented, 0 added by the kext; 0 mismatches" in text
    assert "304 equal, 8 overridden" in text

    # Every symbol of ours that the bundle needs is one it also defines. A slot
    # declared in the class and never written leaves the vtable pointing at a
    # method that is nobody's: ld -kext links it as an undefined symbol, and the
    # slot-by-slot read counts it as implemented, the slot carrying the name of
    # our class (KextBundle.vtable names an external relocation by its symbol).
    # The kext would then fail to load. Only the undefined symbols show it.
    from tools.kexthdr.kext import KextBundle

    symbols = KextBundle.from_path(bundle).symbols
    missing = sorted(
        symbol.name
        for symbol in symbols
        if symbol.external and not symbol.defined and "11DtvPanicLog" in symbol.name
    )
    assert missing == [], f"declared by DtvPanicLog and defined nowhere: {missing}"
    # And the bundle does hold the class and its core: the check read them.
    defined = {symbol.name for symbol in symbols if symbol.defined}
    assert any("ZTV11DtvPanicLog" in name for name in defined)
    assert "_dtv_paniclog_transfer" in defined and "_dtv_paniclog_root" in defined


# --- The shell and its wiring ----------------------------------------------------------------


def test_wired_in_kext() -> None:
    """DtvPanicLog is wired in Info.plist and build-kext.sh: matched on IOResources as
    DtvHardwareReset is, and its vtable checked against IOBlockStorageDevice."""
    plist = plistlib.loads((KEXT / "Info.plist").read_bytes())
    personalities = plist["IOKitPersonalities"]
    reset = personalities["DtvHardwareReset"]
    p = personalities["DtvPanicLog"]
    assert p["IOClass"] == "DtvPanicLog"
    for key in ("CFBundleIdentifier", "IOProviderClass", "IOResourceMatch"):
        assert p[key] == reset[key]
    assert p["IOProviderClass"] == "IOResources" and p["IOResourceMatch"] == "IOKit"
    assert p["IOMatchCategory"] == "DtvPanicLog"
    assert "com.apple.iokit.IOStorageFamily" in plist["OSBundleLibraries"]

    build = (ROOT / "scripts" / "build-kext.sh").read_text()
    assert re.search(r"^\s+DtvPanicLog:IOBlockStorageDevice \\$", build, re.M)


def test_shell_follows_the_design() -> None:
    """What the shell does, as the design settles it: the disk DumpPanic searches for, the
    copy read once by its address, a wait for the root on a thread call and never in start,
    the core asked for every transfer, and the disk taken away once it was read."""
    shell = SHELL_CPP.read_text()
    assert 'setProperty("EmbeddedDeviceTypePanicLog", true)' in shell
    assert "IOMemoryDescriptor::withPhysicalAddress(" in shell
    assert "dtv_platform_map(" not in shell  # RAM, not registers (DtvPlatform.h)
    assert "dtv_paniclog_record_ok(" in shell and "dtv_paniclog_valid(" in shell
    assert "dtv_paniclog_transfer(" in shell and "dtv_paniclog_root(" in shell
    assert '"dtvpaniclog"' in shell
    # The wait is on the thread call: start() does not wait.
    start = shell[shell.index("bool DtvPanicLog::start(IOService *provider)") :]
    start = start[: start.index("\n}\n")]
    assert "waitForMatchingService" not in start and "IOSleep" not in start
    publish = shell[shell.index("void DtvPanicLog::publish()") :]
    publish = publish[: publish.index("\n}\n")]
    assert publish.index("waitForMatchingService") < publish.index("registerService()")
    assert re.search(r"\bpanic\(", shell) is None  # the shell never panics the kernel
    readme = (ROOT / "kexts" / "README.md").read_text()
    assert "DtvPanicLog" in readme and "dtvpaniclog" in readme
