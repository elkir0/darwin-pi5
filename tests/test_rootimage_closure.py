"""``tools.rootimage.closure`` on synthetic trees built under tmp_path.

No Apple byte: the volume is a directory of text files, symlinks and plists
the tests write themselves; the plists are made with plistlib in both the
XML and the binary format.
"""

from __future__ import annotations

import json
import os
import plistlib
import struct
from pathlib import Path

import pytest

from tests.test_pacstrip_cache import write_cache
from tools.pacstrip.rewrite import CPU_TYPE_ARM64, FAT_MAGIC, MH_MAGIC_64
from tools.rootimage import closure
from tools.rootimage.closure import (
    LC_LAZY_LOAD_DYLIB,
    LC_LOAD_DYLIB,
    LC_LOAD_UPWARD_DYLIB,
    LC_LOAD_WEAK_DYLIB,
    LC_REEXPORT_DYLIB,
    ClosureError,
    compute_closure,
    framework_root,
)

CPU_TYPE_X86_64 = 0x01000007
CPU_SUBTYPE_ARM64_ALL = 0
CPU_SUBTYPE_ARM64E = 0x80000002
NOP = 0xD503201F


def write(root: Path, guest: str, data: bytes = b"data\n", mode: int = 0o755) -> Path:
    path = root / guest.lstrip("/")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.chmod(path, mode)
    return path


def link(root: Path, guest: str, target: str) -> None:
    path = root / guest.lstrip("/")
    path.parent.mkdir(parents=True, exist_ok=True)
    os.symlink(target, path)


def plist(label: str, fmt: int = plistlib.FMT_XML, **keys: object) -> bytes:
    return plistlib.dumps({"Label": label, **keys}, fmt=fmt)


class Out:
    """The four output files of one run, and the argv that writes them."""

    def __init__(self, tmp_path: Path, name: str = "") -> None:
        self.paths = tmp_path / f"paths{name}.txt"
        self.dirs = tmp_path / f"dirs{name}.txt"
        self.missing = tmp_path / f"missing{name}.tsv"
        self.missing_dylibs = tmp_path / f"missing-dylibs{name}.tsv"
        self.unreadable = tmp_path / f"unreadable{name}.txt"

    def argv(self, root: Path, *extra: str) -> list[str]:
        return [
            "--os",
            str(root),
            "--out",
            str(self.paths),
            "--dirs-out",
            str(self.dirs),
            "--missing-out",
            str(self.missing),
            "--unreadable-out",
            str(self.unreadable),
            *extra,
        ]

    def read(self, path: Path) -> list[str]:
        return path.read_text().splitlines()


def run(root: Path, out: Out, *extra: str) -> int:
    return closure.main(out.argv(root, *extra))


def assert_invariants(root: Path, paths: list[str]) -> None:
    """Every listed path exists in ROOT, is not a directory, and the list is sorted unique."""
    assert paths == sorted(set(paths))
    for guest in paths:
        host = root / guest.lstrip("/")
        assert os.path.lexists(host), guest
        assert host.is_symlink() or not host.is_dir(), guest


def test_xml_plist_with_absolute_program(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(
        vol,
        "System/Library/LaunchDaemons/com.example.daemon.plist",
        plist("com.example.daemon", Program="/usr/libexec/daemon"),
    )
    write(vol, "usr/libexec/daemon", b"#!/usr/libexec/daemon\n")
    out = Out(tmp_path)
    assert run(vol, out, "--seed-dir", "/System/Library/LaunchDaemons") == 0
    assert out.read(out.paths) == [
        "/System/Library/LaunchDaemons/com.example.daemon.plist",
        "/usr/libexec/daemon",
    ]
    assert out.read(out.dirs) == []
    assert out.read(out.missing) == []
    assert out.read(out.unreadable) == []
    assert_invariants(vol, out.read(out.paths))


def test_binary_plist_with_program_arguments(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(
        vol,
        "Library/LaunchDaemons/b.plist",
        plist("b", fmt=plistlib.FMT_BINARY, ProgramArguments=["/usr/bin/runner", "-x"]),
    )
    write(vol, "usr/bin/runner", b"runner\n")
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/Library/LaunchDaemons/b.plist") == 0
    assert out.read(out.paths) == ["/Library/LaunchDaemons/b.plist", "/usr/bin/runner"]
    assert_invariants(vol, out.read(out.paths))


def test_bare_program_name_search_order(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "usr/libexec/tool")
    write(vol, "usr/bin/tool")  # the libexec copy wins
    write(vol, "usr/bin/only-bin")
    write(
        vol,
        "System/Library/LaunchDaemons/t.plist",
        plist("t", Program="tool"),
    )
    write(
        vol,
        "System/Library/LaunchDaemons/o.plist",
        plist("o", Program="only-bin"),
    )
    out = Out(tmp_path)
    assert run(vol, out, "--seed-dir", "/System/Library/LaunchDaemons") == 0
    paths = out.read(out.paths)
    assert "/usr/libexec/tool" in paths
    assert "/usr/bin/tool" not in paths
    assert "/usr/bin/only-bin" in paths
    assert_invariants(vol, paths)


def test_bare_program_name_not_found_is_missing(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "d/n.plist", plist("no.such.program", Program="gone-tool"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/n.plist") == 0
    assert out.read(out.paths) == ["/d/n.plist"]
    assert out.read(out.missing) == ["no.such.program\tgone-tool"]


def test_program_in_app_bundle_lists_the_whole_app(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    app = "Applications/Foo.app"
    write(vol, f"{app}/Contents/MacOS/Foo", b"macho\n")
    write(vol, f"{app}/Contents/Info.plist", plist("Foo"), mode=0o644)
    write(vol, f"{app}/Contents/Resources/icon.png", b"png", mode=0o644)
    write(vol, "Applications/Other.txt", b"not in the bundle\n", mode=0o644)
    write(
        vol,
        "System/Library/LaunchDaemons/foo.plist",
        plist("foo", Program=f"/{app}/Contents/MacOS/Foo"),
    )
    out = Out(tmp_path)
    assert run(vol, out, "--seed-dir", "/System/Library/LaunchDaemons") == 0
    assert out.read(out.paths) == [
        "/Applications/Foo.app/Contents/Info.plist",
        "/Applications/Foo.app/Contents/MacOS/Foo",
        "/Applications/Foo.app/Contents/Resources/icon.png",
        "/System/Library/LaunchDaemons/foo.plist",
    ]
    assert out.read(out.dirs) == []
    assert_invariants(vol, out.read(out.paths))


def test_xpc_in_framework_lists_xpc_and_resources_not_the_framework(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    fw = "System/Library/PrivateFrameworks/Bar.framework"
    xpc = f"{fw}/Versions/A/XPCServices/Baz.xpc"
    write(vol, f"{fw}/Versions/A/Bar", b"the framework binary\n")  # not listed
    write(vol, f"{fw}/Versions/A/Headers/h.h", b"#define\n", mode=0o644)  # not listed
    write(vol, f"{fw}/Versions/A/Resources/r.txt", b"resource\n", mode=0o644)
    write(vol, f"{xpc}/Contents/MacOS/Baz", b"macho\n")
    write(vol, f"{xpc}/Contents/Info.plist", plist("Baz"), mode=0o644)
    link(vol, f"{fw}/Versions/Current", "A")
    link(vol, f"{fw}/Resources", "Versions/Current/Resources")
    write(
        vol,
        "System/Library/LaunchDaemons/baz.plist",
        plist("baz", Program=f"/{xpc}/Contents/MacOS/Baz"),
    )
    out = Out(tmp_path)
    assert run(vol, out, "--seed-dir", "/System/Library/LaunchDaemons") == 0
    paths = out.read(out.paths)
    assert paths == [
        "/System/Library/LaunchDaemons/baz.plist",
        f"/{fw}/Resources",
        f"/{fw}/Versions/A/Resources/r.txt",
        f"/{fw}/Versions/A/XPCServices/Baz.xpc/Contents/Info.plist",
        f"/{fw}/Versions/A/XPCServices/Baz.xpc/Contents/MacOS/Baz",
        f"/{fw}/Versions/Current",
    ]
    assert not any("/Headers/" in path or path.endswith("/Bar") for path in paths)
    assert out.read(out.dirs) == []
    assert_invariants(vol, paths)


def test_symlinked_program_relative_target(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "usr/libexec/real-tool", b"real\n")
    link(vol, "usr/bin/tool", "../libexec/real-tool")
    write(vol, "d/t.plist", plist("t", Program="/usr/bin/tool"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/t.plist") == 0
    assert out.read(out.paths) == ["/d/t.plist", "/usr/bin/tool", "/usr/libexec/real-tool"]
    assert_invariants(vol, out.read(out.paths))


def test_symlinked_program_absolute_target(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "usr/libexec/real", b"real\n")
    link(vol, "usr/bin/absl", "/usr/libexec/real")  # an absolute target is a guest path
    write(vol, "d/a.plist", plist("a", Program="/usr/bin/absl"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/a.plist") == 0
    assert out.read(out.paths) == ["/d/a.plist", "/usr/bin/absl", "/usr/libexec/real"]


def test_symlink_chain_is_followed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "usr/libexec/final", b"final\n")
    link(vol, "usr/libexec/middle", "final")
    link(vol, "usr/bin/first", "../libexec/middle")
    write(vol, "d/c.plist", plist("c", Program="/usr/bin/first"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/c.plist") == 0
    assert out.read(out.paths) == [
        "/d/c.plist",
        "/usr/bin/first",
        "/usr/libexec/final",
        "/usr/libexec/middle",
    ]


def test_link_pointing_outside_the_root_does_not_escape(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "etc/secret", b"secret\n", mode=0o600)
    link(vol, "usr/bin/esc", "../../../../etc/secret")
    write(vol, "d/e.plist", plist("e", Program="/usr/bin/esc"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/e.plist") == 0
    paths = out.read(out.paths)
    assert paths == ["/d/e.plist", "/usr/bin/esc"]  # the link is listed, the target is not
    assert "/etc/secret" not in paths
    for guest in paths:  # a listed non-symlink entry stays inside the root
        host = vol / guest.lstrip("/")
        if not host.is_symlink():
            assert os.path.realpath(host).startswith(str(vol.resolve()) + os.sep)


def test_missing_program_written_to_missing_out(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "d/m.plist", plist("com.example.missing", Program="/usr/libexec/gone"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/m.plist") == 0
    assert out.read(out.paths) == ["/d/m.plist"]
    assert out.read(out.missing) == ["com.example.missing\t/usr/libexec/gone"]


@pytest.mark.skipif(os.geteuid() == 0, reason="root can read anything")
def test_unreadable_program_goes_to_unreadable_out(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "usr/libexec/locked", b"locked\n", mode=0o000)
    write(vol, "d/u.plist", plist("u", Program="/usr/libexec/locked"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/u.plist") == 0
    assert out.read(out.paths) == ["/d/u.plist"]
    assert out.read(out.unreadable) == ["/usr/libexec/locked"]


@pytest.mark.skipif(os.geteuid() == 0, reason="root can traverse anything")
def test_untraversable_directory_in_bundle(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    app = "Applications/Locked.app"
    write(vol, f"{app}/Contents/MacOS/Locked", b"macho\n")
    secret = write(vol, f"{app}/Contents/Private/hidden.txt", b"hidden\n", mode=0o644)
    os.chmod(secret.parent, 0o000)
    write(vol, "d/l.plist", plist("l", Program=f"/{app}/Contents/MacOS/Locked"))
    out = Out(tmp_path)
    try:
        assert run(vol, out, "--seed-plist", "/d/l.plist") == 0
    finally:
        os.chmod(secret.parent, 0o755)
    paths = out.read(out.paths)
    assert f"/{app}/Contents/MacOS/Locked" in paths
    assert f"/{app}/Contents/Private/hidden.txt" not in paths
    assert out.read(out.unreadable) == [f"/{app}/Contents/Private"]


def test_unparsable_plist_is_listed_and_recorded(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    write(vol, "d/bad.plist", b"this is not a plist at all\n")
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/bad.plist") == 0
    assert out.read(out.paths) == ["/d/bad.plist"]
    assert out.read(out.missing) == []
    captured = capsys.readouterr()
    assert "unparsable plist: /d/bad.plist" in captured.err
    report = compute_closure(vol, seed_plists=["/d/bad.plist"])
    assert report.unparsable == ["/d/bad.plist"]
    assert report.paths == ["/d/bad.plist"]


def test_include_file_plain_tree_glob_and_comment(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "etc/motd", b"hello\n", mode=0o644)
    write(vol, "etc/conf.d/a.conf", b"a\n", mode=0o644)
    write(vol, "etc/conf.d/b.conf", b"b\n", mode=0o644)
    write(vol, "usr/share/doc/x.txt", b"x\n", mode=0o644)
    write(vol, "usr/share/doc/sub/y.txt", b"y\n", mode=0o644)
    write(vol, "usr/share/bin/z", b"not matched\n")
    include = tmp_path / "include.txt"
    include.write_text(
        "# a comment\n\n/etc/motd\n/etc/conf.d/\n/usr/share/**/*.txt\n/no/such/file\n"
    )
    out = Out(tmp_path)
    assert run(vol, out, "--include-file", str(include)) == 0
    paths = out.read(out.paths)
    assert paths == [
        "/etc/conf.d/a.conf",
        "/etc/conf.d/b.conf",
        "/etc/motd",
        "/usr/share/doc/sub/y.txt",
        "/usr/share/doc/x.txt",
    ]
    assert out.read(out.dirs) == []
    assert_invariants(vol, paths)


def test_exclude_prefix_is_never_listed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    app = "Applications/Excluded.app"
    write(vol, f"{app}/Contents/MacOS/X", b"macho\n")
    write(vol, f"{app}/Contents/Info.plist", plist("X"), mode=0o644)
    write(vol, "Applications/Kept.txt", b"kept\n", mode=0o644)
    write(vol, "d/x.plist", plist("x", Program=f"/{app}/Contents/MacOS/X"))
    out = Out(tmp_path)
    code = run(vol, out, "--seed-plist", "/d/x.plist", "--exclude", "/Applications")
    assert code == 0
    paths = out.read(out.paths)
    assert paths == ["/d/x.plist"]  # the program and the bundle are under the excluded prefix
    assert_invariants(vol, paths)


def test_dirs_out_lists_empty_bundle_directories(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    app = "Applications/Empty.app"
    write(vol, f"{app}/Contents/MacOS/E", b"macho\n")
    (vol / f"{app.lstrip('/')}/Contents/Empty").mkdir(parents=True)  # empty directory
    write(vol, "d/e.plist", plist("e", Program=f"/{app}/Contents/MacOS/E"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/e.plist") == 0
    assert out.read(out.dirs) == [f"/{app}/Contents/Empty"]
    assert_invariants(vol, out.read(out.paths))


def test_determinism_two_runs_same_bytes(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    app = "Applications/Det.app"
    write(vol, f"{app}/Contents/MacOS/D", b"macho\n")
    write(vol, f"{app}/Contents/Info.plist", plist("D"), mode=0o644)
    write(vol, "usr/libexec/helper", b"helper\n")
    link(vol, "usr/bin/helper", "../libexec/helper")
    write(vol, "d/one.plist", plist("one", Program=f"/{app}/Contents/MacOS/D"))
    write(vol, "d/two.plist", plist("two", Program="/usr/bin/helper"))
    write(vol, "d/three.plist", plist("three", Program="/usr/libexec/nowhere"))
    include = tmp_path / "inc.txt"
    include.write_text("/usr/bin/helper\n# c\n")
    first, second = Out(tmp_path, "1"), Out(tmp_path, "2")
    assert run(vol, first, "--seed-dir", "/d", "--include-file", str(include)) == 0
    assert run(vol, second, "--seed-dir", "/d", "--include-file", str(include)) == 0
    for name in ("paths", "dirs", "missing", "unreadable"):
        assert getattr(first, name).read_bytes() == getattr(second, name).read_bytes()
    assert first.read(first.missing) == ["three\t/usr/libexec/nowhere"]
    assert_invariants(vol, first.read(first.paths))


def test_bundle_program_key_in_plist_inside_bundle(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    xpc = "System/Library/PrivateFrameworks/Svc.framework/Versions/A/XPCServices/S.xpc"
    write(vol, f"{xpc}/Contents/MacOS/S", b"macho\n")
    write(
        vol,
        f"{xpc}/Contents/Info.plist",
        plist("S", BundleProgram="Contents/MacOS/S"),
        mode=0o644,
    )
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", f"/{xpc}/Contents/Info.plist") == 0
    paths = out.read(out.paths)
    assert paths == [
        f"/{xpc}/Contents/Info.plist",
        f"/{xpc}/Contents/MacOS/S",
    ]


def test_json_counts(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    app = "Applications/J.app"
    write(vol, f"{app}/Contents/MacOS/J", b"macho\n")
    write(vol, f"{app}/Contents/Info.plist", plist("J"), mode=0o644)
    link(vol, "usr/bin/j", "/Applications/J.app/Contents/MacOS/J")
    write(vol, "d/j.plist", plist("j", Program="/usr/bin/j"))
    write(vol, "d/gone.plist", plist("gone", Program="/no/such/program"))
    out = Out(tmp_path)
    assert run(vol, out, "--seed-dir", "/d", "--json") == 0
    counts = json.loads(capsys.readouterr().out)
    assert set(counts) == {
        "plists",
        "programs",
        "bundles",
        "bundle_files",
        "symlinks",
        "includes",
        "missing",
        "unreadable",
    }
    assert counts["plists"] == 2
    assert counts["programs"] == 1
    assert counts["bundles"] == 1
    assert counts["bundle_files"] == 2  # MacOS/J and Info.plist
    assert counts["symlinks"] == 1  # /usr/bin/j
    assert counts["missing"] == 1
    assert counts["unreadable"] == 0
    assert_invariants(vol, out.read(out.paths))


def test_summary_line_without_json(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    write(vol, "d/s.plist", plist("s", Program="/bin/s"))
    write(vol, "bin/s", b"s\n")
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/s.plist") == 0
    line = capsys.readouterr().out
    assert line.count("\n") == 1
    assert "1 plist(s)" in line and "1 program(s)" in line and "0 missing" in line


def test_seed_plist_not_on_the_volume_is_an_error(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    vol.mkdir()
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/none.plist") == 1
    assert "no such file" in capsys.readouterr().err
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_plists=["/d/none.plist"])


def test_no_seed_is_a_usage_error(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    vol.mkdir()
    out = Out(tmp_path)
    with pytest.raises(SystemExit) as excinfo:
        run(vol, out)
    assert excinfo.value.code == 2


def test_custom_bundle_suffix(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "Plugins/Thing.thing/Contents/MacOS/T", b"macho\n")
    write(vol, "Plugins/Thing.thing/Contents/Info.plist", plist("T"), mode=0o644)
    write(vol, "d/t.plist", plist("t", Program="/Plugins/Thing.thing/Contents/MacOS/T"))
    out = Out(tmp_path)
    code = run(vol, out, "--seed-plist", "/d/t.plist", "--bundle-suffix", ".thing")
    assert code == 0
    assert out.read(out.paths) == [
        "/Plugins/Thing.thing/Contents/Info.plist",
        "/Plugins/Thing.thing/Contents/MacOS/T",
        "/d/t.plist",
    ]


def test_seed_dir_must_be_a_directory(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    write(vol, "afile", b"x\n")
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_dirs=["/afile"])
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_dirs=["/no/such/dir"])


# --- Mach-O fixtures and the --cache dylib rule -----------------------------
#
# No Apple byte: the tests write a minimal mach_header_64 plus load commands
# themselves, and the cache comes from the fixture builder of
# tests/test_pacstrip_cache.py.


def _pad8(size: int) -> int:
    return (size + 7) & ~7


def dylib_cmd(cmd: int, name: str) -> bytes:
    """One dylib_command (LC_LOAD_DYLIB and friends): name at offset 24."""
    raw = name.encode() + b"\0"
    size = _pad8(24 + len(raw))
    return struct.pack("<6I", cmd, size, 24, 0, 0, 0) + raw.ljust(size - 24, b"\0")


def rpath_cmd(path: str) -> bytes:
    """One LC_RPATH command: the path at offset 12."""
    raw = path.encode() + b"\0"
    size = _pad8(12 + len(raw))
    return struct.pack("<3I", closure.LC_RPATH, size, 12) + raw.ljust(size - 12, b"\0")


def thin_macho(deps: list[tuple[int, str]] | None = None, rpaths: list[str] | None = None) -> bytes:
    """A minimal thin arm64 Mach-O whose load commands are the given ones."""
    deps = deps or []
    rpaths = rpaths or []
    commands = b"".join(dylib_cmd(cmd, name) for cmd, name in deps)
    commands += b"".join(rpath_cmd(path) for path in rpaths)
    header = struct.pack(
        "<8I",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64_ALL,
        6,  # MH_EXECUTE
        len(deps) + len(rpaths),
        len(commands),
        0,
        0,
    )
    return header + commands


def fat_macho(slices: list[tuple[int, int, bytes]]) -> bytes:
    """A fat Mach-O (big-endian headers) of (cputype, cpusubtype, slice) triples."""
    entries = b""
    body = b""
    offset = 8 + 20 * len(slices)
    for cputype, subtype, blob in slices:
        entries += struct.pack(">5I", cputype, subtype, offset, len(blob), 0)
        body += blob
        offset += len(blob)
    return struct.pack(">II", FAT_MAGIC, len(slices)) + entries + body


def make_cache(tmp_path: Path, *image_paths: str) -> Path:
    """A synthetic dyld shared cache whose image table names ``image_paths``."""
    return write_cache(tmp_path / "cache", [(path, [NOP], None) for path in image_paths])


def run_cached(vol: Path, out: Out, cache_dir: Path, *extra: str) -> int:
    return run(
        vol,
        out,
        "--cache",
        str(cache_dir),
        "--missing-dylibs-out",
        str(out.missing_dylibs),
        *extra,
    )


def seed_tool(vol: Path, program: bytes = b"", guest: str = "/usr/libexec/tool") -> None:
    write(vol, "d/x.plist", plist("x", Program=guest))
    write(vol, guest.lstrip("/"), program or thin_macho())


def test_cache_image_dependency_is_not_listed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libSystem.B.dylib")]))
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 0
    assert report.counts["missing_dylibs"] == 0
    assert report.missing_dylibs == []
    assert_invariants(vol, out.read(out.paths))


def test_cache_image_wins_over_a_file_on_the_volume(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libcached.dylib")]))
    write(vol, "usr/lib/libcached.dylib", thin_macho())  # a stub on disk, but cached
    cache = make_cache(tmp_path, "/usr/lib/libcached.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(out.missing_dylibs) == []


def test_disk_dependency_is_listed_and_its_own_dependency_too(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libA.dylib")]),
    )
    write(vol, "usr/lib/libA.dylib", thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libB.dylib")]))
    write(vol, "usr/lib/libB.dylib", thin_macho())
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/lib/libA.dylib",
        "/usr/lib/libB.dylib",
        "/usr/libexec/tool",
    ]
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 2
    assert_invariants(vol, out.read(out.paths))


def test_symlinked_dependency_lists_the_whole_chain(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/liblink.dylib")]))
    write(
        vol,
        "usr/lib/libreal.dylib",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libC.dylib")]),
    )
    link(vol, "usr/lib/liblink.dylib", "libreal.dylib")
    write(vol, "usr/lib/libC.dylib", thin_macho())
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/lib/libC.dylib",
        "/usr/lib/liblink.dylib",
        "/usr/lib/libreal.dylib",
        "/usr/libexec/tool",
    ]
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 3  # the link and the two real dylibs
    assert_invariants(vol, out.read(out.paths))


def test_missing_dependency_is_reported(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/nothere.dylib")]))
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(out.missing_dylibs) == ["/usr/libexec/tool\t/usr/lib/nothere.dylib"]
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 0
    assert report.counts["missing_dylibs"] == 1


def test_rpath_via_loader_path(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[(LC_LOAD_DYLIB, "@rpath/libfoo.dylib")],
            rpaths=["@loader_path/../lib"],
        ),
    )
    write(vol, "usr/lib/libfoo.dylib", thin_macho())
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert "/usr/lib/libfoo.dylib" in out.read(out.paths)
    assert out.read(out.missing_dylibs) == []


def test_rpath_via_executable_path(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[(LC_LOAD_DYLIB, "@rpath/libbar.dylib")],
            rpaths=["@executable_path/../lib"],
        ),
        guest="/usr/bin/prog",
    )
    write(vol, "usr/lib/libbar.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert "/usr/lib/libbar.dylib" in out.read(out.paths)
    assert out.read(out.missing_dylibs) == []


def test_loader_path_and_executable_path_dependencies(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[
                (LC_LOAD_DYLIB, "@loader_path/libsibling.dylib"),
                (LC_LOAD_DYLIB, "@executable_path/libother.dylib"),
            ]
        ),
    )
    write(vol, "usr/libexec/libsibling.dylib", thin_macho())
    write(vol, "usr/libexec/libother.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    paths = out.read(out.paths)
    assert "/usr/libexec/libsibling.dylib" in paths
    assert "/usr/libexec/libother.dylib" in paths
    assert out.read(out.missing_dylibs) == []


def test_rpath_missing_reports_the_resolved_path(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[(LC_LOAD_DYLIB, "@rpath/gone.dylib")],
            rpaths=["@loader_path/../lib"],
        ),
    )
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.missing_dylibs) == ["/usr/libexec/tool\t/usr/lib/gone.dylib"]


def test_rpath_without_any_rpath_reports_the_raw_string(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "@rpath/nowhere.dylib")]))
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.missing_dylibs) == ["/usr/libexec/tool\t@rpath/nowhere.dylib"]


def test_cache_image_reached_through_rpath_is_not_listed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[(LC_LOAD_DYLIB, "@rpath/libSystem.B.dylib")],
            rpaths=["@loader_path/../lib"],
        ),
    )
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(out.missing_dylibs) == []


def test_dependency_cycle_terminates(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/liba.dylib")]))
    write(vol, "usr/lib/liba.dylib", thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libb.dylib")]))
    write(vol, "usr/lib/libb.dylib", thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/liba.dylib")]))
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/lib/liba.dylib",
        "/usr/lib/libb.dylib",
        "/usr/libexec/tool",
    ]
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 2  # each file listed once, the cycle closed


def test_self_dependency_terminates(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libself.dylib")]))
    write(
        vol,
        "usr/lib/libself.dylib",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libself.dylib")]),
    )
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert "/usr/lib/libself.dylib" in out.read(out.paths)
    assert out.read(out.missing_dylibs) == []


def test_weak_reexport_lazy_and_upward_dependencies_are_followed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[
                (LC_LOAD_WEAK_DYLIB, "/usr/lib/libweak.dylib"),
                (LC_REEXPORT_DYLIB, "/usr/lib/libre.dylib"),
                (LC_LAZY_LOAD_DYLIB, "/usr/lib/liblazy.dylib"),
                (LC_LOAD_UPWARD_DYLIB, "/usr/lib/libup.dylib"),
            ]
        ),
    )
    for name in ("libweak", "libre", "liblazy", "libup"):
        write(vol, f"usr/lib/{name}.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    paths = out.read(out.paths)
    for name in ("libweak", "libre", "liblazy", "libup"):
        assert f"/usr/lib/{name}.dylib" in paths
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 4


def test_fat_dependent_unions_the_arm64_slices(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    program = fat_macho(
        [
            (
                CPU_TYPE_ARM64,
                CPU_SUBTYPE_ARM64_ALL,
                thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libarm.dylib")]),
            ),
            (
                CPU_TYPE_ARM64,
                CPU_SUBTYPE_ARM64E,
                thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libarm64e.dylib")]),
            ),
            (
                CPU_TYPE_X86_64,
                3,
                thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libx86.dylib")]),
            ),
        ]
    )
    seed_tool(vol, program)
    write(vol, "usr/lib/libarm.dylib", thin_macho())
    write(vol, "usr/lib/libarm64e.dylib", thin_macho())
    write(vol, "usr/lib/libx86.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    paths = out.read(out.paths)
    assert "/usr/lib/libarm.dylib" in paths
    assert "/usr/lib/libarm64e.dylib" in paths
    assert "/usr/lib/libx86.dylib" not in paths  # the x86_64 slice is not followed
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 2


def test_without_cache_the_output_is_unchanged(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libA.dylib")]))
    write(vol, "usr/lib/libA.dylib", thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libB.dylib")]))
    write(vol, "usr/lib/libB.dylib", thin_macho())
    out = Out(tmp_path)
    assert run(vol, out, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]  # no dylib is followed
    report = compute_closure(vol, seed_plists=["/d/x.plist"])
    assert "dylibs" not in report.counts
    assert "missing_dylibs" not in report.counts
    assert report.missing_dylibs == []
    cache = make_cache(tmp_path, "/usr/lib/libA.dylib")
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    # libA is cached so not followed, and libB is only reachable through it
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]


def test_json_counts_gain_dylibs_and_missing_dylibs(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    seed_tool(
        vol,
        thin_macho(
            deps=[
                (LC_LOAD_DYLIB, "/usr/lib/libSystem.B.dylib"),  # in the cache
                (LC_LOAD_DYLIB, "/usr/lib/libdisk.dylib"),  # on the volume
                (LC_LOAD_DYLIB, "/usr/lib/gone.dylib"),  # nowhere
            ]
        ),
    )
    write(vol, "usr/lib/libdisk.dylib", thin_macho())
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist", "--json") == 0
    counts = json.loads(capsys.readouterr().out)
    assert set(counts) == {
        "plists",
        "programs",
        "bundles",
        "bundle_files",
        "symlinks",
        "includes",
        "missing",
        "unreadable",
        "dylibs",
        "missing_dylibs",
    }
    assert counts["dylibs"] == 1
    assert counts["missing_dylibs"] == 1
    assert out.read(out.missing_dylibs) == ["/usr/libexec/tool\t/usr/lib/gone.dylib"]


@pytest.mark.skipif(os.geteuid() == 0, reason="root can read anything")
def test_unreadable_dependency_is_reported_and_not_parsed(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/locked.dylib")]))
    write(
        vol,
        "usr/lib/locked.dylib",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/inner.dylib")]),
        mode=0o000,
    )
    write(vol, "usr/lib/inner.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    paths = out.read(out.paths)
    assert "/usr/lib/locked.dylib" not in paths  # unreadable: listed nowhere
    assert "/usr/lib/inner.dylib" not in paths  # the locked dylib was not parsed
    assert out.read(out.unreadable) == ["/usr/lib/locked.dylib"]
    assert out.read(out.missing_dylibs) == []  # it exists on the volume, so not missing
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    assert report.counts["dylibs"] == 0


def test_a_directory_that_is_not_a_cache_is_an_error(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol)
    not_a_cache = tmp_path / "notacache"
    not_a_cache.mkdir()
    (not_a_cache / "plain.txt").write_text("x\n")
    out = Out(tmp_path)
    assert run_cached(vol, out, not_a_cache, "--seed-plist", "/d/x.plist") == 1
    assert "error:" in capsys.readouterr().err
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_plists=["/d/x.plist"], cache=not_a_cache)
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_plists=["/d/x.plist"], cache=tmp_path / "absent")


# --- --also-root: the guest's files split over several mounted roots ---------


def run_also(vol: Path, out: Out, also: list[Path], *extra: str) -> int:
    argv: list[str] = []
    for root in also:
        argv += ["--also-root", str(root)]
    return run(vol, out, *argv, *extra)


def run_also_cached(vol: Path, out: Out, cache_dir: Path, also: list[Path], *extra: str) -> int:
    argv: list[str] = []
    for root in also:
        argv += ["--also-root", str(root)]
    return run(
        vol,
        out,
        "--cache",
        str(cache_dir),
        "--missing-dylibs-out",
        str(out.missing_dylibs),
        *argv,
        *extra,
    )


def test_dylib_dependency_found_only_in_the_second_root(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libCryptex.dylib")]))
    write(
        cryptex,
        "usr/lib/libCryptex.dylib",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libDeep.dylib")]),
    )
    write(cryptex, "usr/lib/libDeep.dylib", thin_macho())
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    out = Out(tmp_path)
    code = run_also_cached(vol, out, cache, [cryptex], "--seed-plist", "/d/x.plist")
    assert code == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/lib/libCryptex.dylib",
        "/usr/lib/libDeep.dylib",
        "/usr/libexec/tool",
    ]
    assert out.read(out.missing_dylibs) == []
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache, also_roots=[cryptex])
    assert report.counts["dylibs"] == 2


def test_program_only_in_the_second_root(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    write(vol, "d/x.plist", plist("x", Program="/usr/libexec/cryptex-tool"))
    write(
        cryptex,
        "usr/libexec/cryptex-tool",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libX.dylib")]),
    )
    write(cryptex, "usr/lib/libX.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    code = run_also_cached(vol, out, cache, [cryptex], "--seed-plist", "/d/x.plist")
    assert code == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/lib/libX.dylib",
        "/usr/libexec/cryptex-tool",
    ]
    assert out.read(out.missing) == []


def test_bundle_tree_in_the_second_root(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    app = "Applications/C.app"
    write(vol, "d/x.plist", plist("x", Program=f"/{app}/Contents/MacOS/C"))
    write(cryptex, f"{app}/Contents/MacOS/C", b"macho\n")
    write(cryptex, f"{app}/Contents/Info.plist", plist("C"), mode=0o644)
    write(cryptex, f"{app}/Contents/Resources/r.png", b"png", mode=0o644)
    out = Out(tmp_path)
    assert run_also(vol, out, [cryptex], "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == [
        f"/{app}/Contents/Info.plist",
        f"/{app}/Contents/MacOS/C",
        f"/{app}/Contents/Resources/r.png",
        "/d/x.plist",
    ]
    assert out.read(out.dirs) == []


def test_path_in_both_roots_the_first_root_wins(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    # the same guest program in both roots, with different dylib dependencies:
    # the first root's content is the one parsed
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libA.dylib")]))
    write(cryptex, "usr/libexec/tool", thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libB.dylib")]))
    write(vol, "usr/lib/libA.dylib", thin_macho())
    write(vol, "usr/lib/libB.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    code = run_also_cached(vol, out, cache, [cryptex], "--seed-plist", "/d/x.plist")
    assert code == 0
    paths = out.read(out.paths)
    assert "/usr/lib/libA.dylib" in paths  # the first root's dependency
    assert "/usr/lib/libB.dylib" not in paths  # the second root's program was not read
    assert out.read(out.missing_dylibs) == []


def test_symlink_on_the_first_root_pointing_into_the_second(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    write(vol, "d/x.plist", plist("x", Program="/usr/bin/tool"))
    link(vol, "usr/bin/tool", "/usr/libexec/real")  # an absolute target is a guest path
    write(
        cryptex,
        "usr/libexec/real",
        thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libR.dylib")]),
    )
    write(cryptex, "usr/lib/libR.dylib", thin_macho())
    cache = make_cache(tmp_path)
    out = Out(tmp_path)
    code = run_also_cached(vol, out, cache, [cryptex], "--seed-plist", "/d/x.plist")
    assert code == 0
    assert out.read(out.paths) == [
        "/d/x.plist",
        "/usr/bin/tool",
        "/usr/lib/libR.dylib",
        "/usr/libexec/real",
    ]
    assert out.read(out.missing_dylibs) == []


def test_include_file_path_only_in_the_second_root(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    write(vol, "etc/motd", b"hello\n", mode=0o644)
    write(cryptex, "etc/extra.conf", b"extra\n", mode=0o644)
    include = tmp_path / "include.txt"
    include.write_text("/etc/motd\n/etc/extra.conf\n")
    out = Out(tmp_path)
    assert run_also(vol, out, [cryptex], "--include-file", str(include)) == 0
    assert out.read(out.paths) == ["/etc/extra.conf", "/etc/motd"]


def test_without_also_root_the_output_is_byte_identical(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    cryptex = tmp_path / "cryptex"
    seed_tool(vol, thin_macho(deps=[(LC_LOAD_DYLIB, "/usr/lib/libA.dylib")]))
    write(vol, "usr/lib/libA.dylib", thin_macho())
    write(cryptex, "usr/lib/unrelated.dylib", thin_macho())  # never looked up
    write(cryptex, "usr/libexec/tool", b"a different tool\n")  # shadowed by --os
    cache = make_cache(tmp_path)
    plain, extra = Out(tmp_path, "1"), Out(tmp_path, "2")
    assert run_cached(vol, plain, cache, "--seed-plist", "/d/x.plist") == 0
    assert run_also_cached(vol, extra, cache, [cryptex], "--seed-plist", "/d/x.plist") == 0
    # --also-root only adds lookups; the same run with a second root present lists
    # exactly what the run without it lists, because --os wins every shared path
    for name in ("paths", "dirs", "missing", "missing_dylibs", "unreadable"):
        assert getattr(plain, name).read_bytes() == getattr(extra, name).read_bytes()
    empty = tmp_path / "empty"
    empty.mkdir()
    third = Out(tmp_path, "3")
    assert run_also_cached(vol, third, cache, [empty], "--seed-plist", "/d/x.plist") == 0
    for name in ("paths", "dirs", "missing", "missing_dylibs", "unreadable"):
        assert getattr(plain, name).read_bytes() == getattr(third, name).read_bytes()
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache)
    report_also = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache, also_roots=[empty])
    assert report.paths == report_also.paths
    assert report.counts == report_also.counts


def test_an_also_root_that_is_not_a_directory_is_an_error(tmp_path: Path, capsys) -> None:
    vol = tmp_path / "vol"
    seed_tool(vol)
    out = Out(tmp_path)
    assert run_also(vol, out, [tmp_path / "absent"], "--seed-plist", "/d/x.plist") == 1
    assert "not a mounted volume directory" in capsys.readouterr().err
    with pytest.raises(ClosureError):
        compute_closure(vol, seed_plists=["/d/x.plist"], also_roots=[tmp_path / "absent"])


def test_follow_dylibs_skips_a_listed_link_whose_target_is_on_no_root(tmp_path):
    # /System/Cryptexes/App on a restore image's system volume points at a Preboot path the
    # volume does not hold: the dylib rule must step over it, not stop the run.
    root = tmp_path / "os"
    (root / "System/Cryptexes").mkdir(parents=True)
    os.symlink("../../System/Volumes/Preboot/Cryptexes/App", root / "System/Cryptexes/App")
    include = tmp_path / "include.txt"
    include.write_text("/System/Cryptexes/App\n", encoding="utf-8")
    cache = make_cache(tmp_path, "/usr/lib/libSystem.B.dylib")
    report = compute_closure(root, include_files=[include], cache=cache)
    assert "/System/Cryptexes/App" in report.paths
    assert report.missing_dylibs == []


def test_load_command_values_are_mach_os_own() -> None:
    # The values of <mach-o/loader.h>: the tests build their binaries with the module's constants,
    # so a wrong constant would pass every other test (LC_LOAD_WEAK_DYLIB once read 0x18 and
    # missed every weak dependency of the macOS 27 volume).
    assert LC_LOAD_WEAK_DYLIB == 0x18 | 0x80000000
    assert LC_REEXPORT_DYLIB == 0x1F | 0x80000000
    assert LC_LOAD_UPWARD_DYLIB == 0x23 | 0x80000000
    assert LC_LAZY_LOAD_DYLIB == 0x20


# --- --linked-framework-trees -------------------------------------------------


INFO = b"<plist/>\n"


def seed_kit(vol: Path, big: int = 0) -> str:
    """A cached framework Kit whose directory holds its Resources through two links."""
    fw = "/System/Library/Frameworks/Kit.framework"
    write(vol, "usr/libexec/tool", thin_macho(deps=[(LC_LOAD_DYLIB, f"{fw}/Versions/A/Kit")]))
    write(vol, "d/x.plist", plist("x", Program="/usr/libexec/tool"))
    write(vol, f"{fw}/Versions/A/Resources/Info.plist", INFO)
    link(vol, f"{fw}/Versions/Current", "A")
    link(vol, f"{fw}/Resources", "Versions/Current/Resources")
    if big:
        write(vol, f"{fw}/Versions/A/Resources/Big.car", b"\0" * big)
    return fw


def test_framework_root_names_the_outermost_framework() -> None:
    assert framework_root("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit") == (
        "/System/Library/Frameworks/AppKit.framework"
    )
    assert (
        framework_root(
            "/System/Library/Frameworks/Carbon.framework/Versions/A/Frameworks/HIToolbox.framework"
            "/Versions/A/HIToolbox"
        )
        == "/System/Library/Frameworks/Carbon.framework"
    )
    assert framework_root("/usr/lib/libSystem.B.dylib") is None


def test_linked_framework_tree_is_listed_under_the_limit(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    fw = seed_kit(vol)
    cache = make_cache(tmp_path, f"{fw}/Versions/A/Kit")
    out = Out(tmp_path)
    trees = tmp_path / "trees.tsv"
    assert (
        run_cached(
            vol,
            out,
            cache,
            "--seed-plist",
            "/d/x.plist",
            "--linked-framework-trees",
            "8",
            "--framework-trees-out",
            str(trees),
        )
        == 0
    )
    listed = out.read(out.paths)
    assert f"{fw}/Versions/A/Resources/Info.plist" in listed
    assert f"{fw}/Resources" in listed
    assert f"{fw}/Versions/Current" in listed
    assert f"{fw}/Versions/A/Kit" not in listed  # the cache holds the code
    assert out.read(trees) == [f"{len(INFO)}\tLISTED\t{fw}"]
    assert_invariants(vol, listed)
    report = compute_closure(vol, seed_plists=["/d/x.plist"], cache=cache, linked_framework_trees=8)
    assert report.counts["framework_trees"] == 1
    assert report.counts["framework_trees_too_large"] == 0


def test_linked_framework_tree_over_the_limit_is_skipped(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    fw = seed_kit(vol, big=2 << 20)
    cache = make_cache(tmp_path, f"{fw}/Versions/A/Kit")
    out = Out(tmp_path)
    trees = tmp_path / "trees.tsv"
    assert (
        run_cached(
            vol,
            out,
            cache,
            "--seed-plist",
            "/d/x.plist",
            "--linked-framework-trees",
            "1",
            "--framework-trees-out",
            str(trees),
        )
        == 0
    )
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(trees) == [f"{(2 << 20) + len(INFO)}\tTOO_LARGE\t{fw}"]
    assert_invariants(vol, out.read(out.paths))


def test_without_the_option_a_framework_leaves_no_file(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    fw = seed_kit(vol)
    cache = make_cache(tmp_path, f"{fw}/Versions/A/Kit")
    out = Out(tmp_path)
    assert run_cached(vol, out, cache, "--seed-plist", "/d/x.plist") == 0
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]


def test_framework_without_a_directory_is_not_an_error(tmp_path: Path) -> None:
    vol = tmp_path / "vol"
    fw = "/System/Library/PrivateFrameworks/Nowhere.framework"
    write(vol, "usr/libexec/tool", thin_macho(deps=[(LC_LOAD_DYLIB, f"{fw}/Versions/A/Nowhere")]))
    write(vol, "d/x.plist", plist("x", Program="/usr/libexec/tool"))
    cache = make_cache(tmp_path, f"{fw}/Versions/A/Nowhere")
    out = Out(tmp_path)
    trees = tmp_path / "trees.tsv"
    assert (
        run_cached(
            vol,
            out,
            cache,
            "--seed-plist",
            "/d/x.plist",
            "--linked-framework-trees",
            "8",
            "--framework-trees-out",
            str(trees),
        )
        == 0
    )
    assert out.read(out.paths) == ["/d/x.plist", "/usr/libexec/tool"]
    assert out.read(trees) == []
