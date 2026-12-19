"""``tools.rootimage.overlay`` with synthetic sources and faked rewrite/sign/macOS commands.

No Apple byte and no macOS command: the Mach-O stand-ins are a fat magic
header plus arbitrary bytes, the rewrite and the sign are fakes, and the
image wrapper runs against the same fake ``cp``/``diskutil``/``hdiutil`` as
``tests/test_rootimage_neutralise_image.py``.
"""

from __future__ import annotations

import os
import plistlib
import stat
import struct
import threading
import time
from collections.abc import Callable
from pathlib import Path

import pytest

from tools.rootimage import overlay as ov
from tools.rootimage.build import MARKER_NAME, MARKER_TEXT, BuildError
from tools.rootimage.codeedit import WordEdit
from tools.rootimage.overlay import (
    NoArm64eSlice,
    OverlayError,
    apply_overlay,
    overlay_image,
    parse_paths_file,
    rewrite_file,
)

# A fat Mach-O stand-in: the 8-byte fat header (magic + one slice) plus bytes.
FAT_MACHO = b"\xca\xfe\xba\xbe" + struct.pack(">I", 1) + b"pac pac pac pac pac pac pac"
TEXT = b"not a mach-o\n"
# A fat Mach-O whose only slice is x86_64, and a thin arm64 one: no arm64e.
X86_64_FAT = (
    b"\xca\xfe\xba\xbe" + struct.pack(">I", 1) + struct.pack(">4I", 0x01000007, 3, 0x1000, 0x40)
)
ARM64_THIN = struct.pack("<3I", 0xFEEDFACF, 0x0100000C, 0) + b"\x00" * 20


def write(path: Path, data: bytes, mode: int = 0o755) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.chmod(path, mode)
    return path


class FakeRewriteSign:
    """Records the calls; one path (matched by suffix) can be made to raise ValueError."""

    def __init__(self, fail_on: str | None = None, words: int = 7) -> None:
        self.rewritten: list[Path] = []
        self.signed: list[Path] = []
        self.fail_on = fail_on
        self.words = words

    def rewrite(self, path: Path) -> int:
        self.rewritten.append(path)
        if self.fail_on is not None and str(path).endswith(self.fail_on):
            raise ValueError("boom")
        return self.words

    def sign(self, path: Path) -> None:
        self.signed.append(path)


def make_source(tmp_path: Path) -> Path:
    """One source root: a Mach-O, a text file and a symlink."""
    source = tmp_path / "m1os"
    write(source / "usr/libexec/tzinit", FAT_MACHO)
    write(source / "etc/motd", TEXT, mode=0o644)
    bin_dir = source / "usr/bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    os.symlink("../libexec/tzinit", bin_dir / "sh")
    return source


def info_plist(bundle: Path, executable: str) -> None:
    """The Info.plist of the bundle at ``bundle``, naming its main executable."""
    write(bundle / "Contents/Info.plist", plistlib.dumps({"CFBundleExecutable": executable}))


def guest_path(source: Path, path: Path) -> str:
    """The guest path of ``path`` of the source tree."""
    return "/" + path.relative_to(source).as_posix()


class FakeCodesign:
    """A rewrite and a sign that refuse what ``codesign`` refuses in a bundle.

    ``sign`` is given one file of the copy, as in the recipe.  It fails as codesign does when the
    file is the main executable of a bundle (its name is ``CFBundleExecutable``) and another
    Mach-O under the bundle is not signed yet: "code object is not signed at all".  It records in
    ``broken`` a sign that overlaps another sign of the same bundle (the ``.cstemp`` race), and
    holds each sign for a moment so that an overlap is seen.  ``rewrite`` sleeps on a path ending
    with ``slow``: the real one writes the file again, and the file is no Mach-O until it is done.
    ``fails(path, attempt)`` says whether the sign number ``attempt`` of a file fails.
    """

    def __init__(
        self,
        mount: Path,
        slow: str = "",
        fails: Callable[[Path, int], bool] | None = None,
    ) -> None:
        self.mount = mount
        self.slow = slow
        self.fails = fails or (lambda path, attempt: False)
        self.calls: list[str] = []  # the signs tried, guest paths in call order
        self.attempts: dict[str, int] = {}  # guest path -> signs tried
        self.broken: list[str] = []  # what codesign would have refused
        self._signed: set[str] = set()
        self._active: set[Path] = set()  # the bundles whose sign is in progress
        self._lock = threading.Lock()

    def rewrite(self, path: Path) -> int:
        if self.slow and guest_path(self.mount, path).endswith(self.slow):
            time.sleep(0.2)
        return 7

    def sign(self, path: Path) -> None:
        guest = guest_path(self.mount, path)
        bundle = self._bundle_of(path)
        with self._lock:
            attempt = self.attempts[guest] = self.attempts.get(guest, 0) + 1
            self.calls.append(guest)
            if bundle in self._active:
                self.broken.append(f"{guest}: another sign of {bundle.name} in progress")
            self._active.add(bundle)
        signed = False
        try:
            time.sleep(0.02)
            if self.fails(path, attempt):
                raise RuntimeError(f"codesign: exit {attempt}")
            if self._is_main(path, bundle):
                for nested in self._code_under(bundle):
                    if nested != guest and nested not in self._signed:
                        self.broken.append(f"{guest}: {nested} is not signed")
                        raise RuntimeError("code object is not signed at all")
            signed = True
        finally:
            with self._lock:
                self._active.discard(bundle)
                if signed:
                    self._signed.add(guest)

    def _bundle_of(self, path: Path) -> Path:
        """The nearest directory of the copy that holds a ``Contents``: the file itself if none."""
        for parent in path.parents:
            if (parent / "Contents").is_dir():
                return parent
        return path

    def _is_main(self, path: Path, bundle: Path) -> bool:
        """Whether signing ``path`` seals the bundle: it is ``CFBundleExecutable``."""
        if path.parent != bundle / "Contents/MacOS":
            return False
        with open(bundle / "Contents/Info.plist", "rb") as handle:
            return plistlib.load(handle).get("CFBundleExecutable") == path.name

    def _code_under(self, bundle: Path) -> list[str]:
        """The guest paths of the Mach-O files under ``bundle`` in the copy."""
        found = []
        for path in sorted(bundle.rglob("*")):
            if path.is_file() and not path.is_symlink():
                with open(path, "rb") as handle:
                    if handle.read(4) == FAT_MACHO[:4]:
                        found.append(guest_path(self.mount, path))
        return found


def nested_app(source: Path) -> dict[str, str]:
    """An app holding code four ways, laid out as Apple's bundles are; its Mach-O files, by role.

    A bare Mach-O in ``XPCServices`` (as ``SpotlightHelper``), an XPC service that holds one
    itself, and a framework of the old layout, which has no ``Contents``.
    """
    app = source / "System/Library/CoreServices/App.app"
    info_plist(app, "App")
    write(app / "Contents/MacOS/App", FAT_MACHO)
    write(app / "Contents/XPCServices/Helper", FAT_MACHO)
    service = app / "Contents/XPCServices/S.xpc"
    info_plist(service, "S")
    write(service / "Contents/MacOS/S", FAT_MACHO)
    deep = service / "Contents/XPCServices/Deep.xpc"
    info_plist(deep, "Deep")
    write(deep / "Contents/MacOS/Deep", FAT_MACHO)
    write(app / "Contents/Frameworks/F.framework/Versions/A/F", FAT_MACHO)
    return {
        "app": guest_path(source, app / "Contents/MacOS/App"),
        "helper": guest_path(source, app / "Contents/XPCServices/Helper"),
        "service": guest_path(source, service / "Contents/MacOS/S"),
        "deep": guest_path(source, deep / "Contents/MacOS/Deep"),
        "framework": guest_path(source, app / "Contents/Frameworks/F.framework/Versions/A/F"),
    }


def every_file(source: Path, first: str | None = None) -> list[str]:
    """The guest paths of every file of ``source``, sorted, ``first`` moved to the front."""
    paths = [guest_path(source, path) for path in sorted(source.rglob("*")) if path.is_file()]
    if first is not None:
        paths.remove(first)
        paths.insert(0, first)
    return paths


def test_copy_fidelity_mode_mtime_symlink_and_replacement(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = make_source(tmp_path)
    target = source / "usr/libexec/tzinit"
    os.utime(target, (1234567890, 1234567890))
    write(mount / "usr/libexec/tzinit", b"the old program")  # replaced by the overlay
    fake = FakeRewriteSign()
    report = apply_overlay(
        mount,
        [source],
        ["/usr/libexec/tzinit", "/etc/motd", "/usr/bin/sh"],
        rewrite=fake.rewrite,
        sign=fake.sign,
    )
    dest = mount / "usr/libexec/tzinit"
    assert dest.read_bytes() == FAT_MACHO
    assert stat.S_IMODE(dest.stat().st_mode) == 0o755
    assert dest.stat().st_mtime == 1234567890
    assert (mount / "etc/motd").read_bytes() == TEXT
    assert stat.S_IMODE((mount / "etc/motd").stat().st_mode) == 0o644
    link = mount / "usr/bin/sh"
    assert link.is_symlink() and os.readlink(link) == "../libexec/tzinit"
    assert report.copied == ["/etc/motd", "/usr/libexec/tzinit"]
    assert report.rewritten == {"/usr/libexec/tzinit": 7}
    assert report.signed == ["/usr/libexec/tzinit"]
    assert report.untouched == ["/etc/motd"]
    assert report.missing == [] and report.failed == {}
    assert [path.name for path in fake.rewritten] == ["tzinit"]
    assert [path.name for path in fake.signed] == ["tzinit"]


def test_directory_bundle_is_copied_recursively_and_merged(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    contents = mount / "Applications/X.app/Contents"  # an existing directory to merge into
    write(contents / "old.txt", b"keep me")
    source = tmp_path / "src"
    app = source / "Applications/X.app/Contents"
    write(app / "MacOS/x", FAT_MACHO)
    write(app / "Info.plist", TEXT, mode=0o644)
    os.symlink("MacOS/x", app / "X")
    fake = FakeRewriteSign()
    report = apply_overlay(
        mount, [source], ["/Applications/X.app"], rewrite=fake.rewrite, sign=fake.sign
    )
    assert (contents / "old.txt").read_bytes() == b"keep me"
    assert (contents / "MacOS/x").read_bytes() == FAT_MACHO
    assert (contents / "Info.plist").read_bytes() == TEXT
    assert (contents / "X").is_symlink() and os.readlink(contents / "X") == "MacOS/x"
    assert report.copied == [
        "/Applications/X.app/Contents/Info.plist",
        "/Applications/X.app/Contents/MacOS/x",
    ]
    assert report.rewritten == {"/Applications/X.app/Contents/MacOS/x": 7}
    assert report.signed == ["/Applications/X.app/Contents/MacOS/x"]
    assert report.untouched == ["/Applications/X.app/Contents/Info.plist"]


def test_the_first_source_root_wins_and_the_second_fills_the_gaps(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    first = tmp_path / "m1os"
    second = tmp_path / "m1cryptex"
    write(first / "x", b"from the first")
    write(second / "x", b"from the second")
    write(second / "y", b"only in the second")
    fake = FakeRewriteSign()
    report = apply_overlay(
        mount, [first, second], ["/x", "/y"], rewrite=fake.rewrite, sign=fake.sign
    )
    assert (mount / "x").read_bytes() == b"from the first"
    assert (mount / "y").read_bytes() == b"only in the second"
    assert report.copied == ["/x", "/y"]
    assert report.untouched == ["/x", "/y"]


def test_every_macho_magic_is_rewritten_and_a_text_file_is_not(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    magics = [b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca", b"\xfe\xed\xfa\xcf", b"\xcf\xfa\xed\xfe"]
    paths = []
    for index, magic in enumerate(magics):
        write(source / f"m{index}", magic + b"rest of the file")
        paths.append(f"/m{index}")
    write(source / "plain", TEXT)
    paths.append("/plain")
    fake = FakeRewriteSign()
    report = apply_overlay(mount, [source], paths, rewrite=fake.rewrite, sign=fake.sign)
    assert len(report.rewritten) == 4 and len(report.signed) == 4
    assert report.untouched == ["/plain"]
    assert len(fake.rewritten) == 4 and len(fake.signed) == 4


def test_a_macho_without_an_arm64e_slice_is_untouched(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "x86_64", X86_64_FAT)
    write(source / "arm64", ARM64_THIN)
    with pytest.raises(NoArm64eSlice):
        rewrite_file(source / "x86_64")
    with pytest.raises(NoArm64eSlice):
        rewrite_file(source / "arm64")
    signed: list[Path] = []
    report = apply_overlay(
        mount, [source], ["/x86_64", "/arm64"], rewrite=rewrite_file, sign=signed.append
    )
    assert report.untouched == ["/arm64", "/x86_64"]
    assert report.rewritten == {} and report.signed == []
    assert signed == []
    assert (mount / "x86_64").read_bytes() == X86_64_FAT


def test_a_missing_path_raises_and_with_skip_missing_is_listed(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = make_source(tmp_path)
    with pytest.raises(OverlayError, match="/nope: in none of the source roots"):
        apply_overlay(mount, [source], ["/nope"], rewrite=FakeRewriteSign().rewrite)
    report = apply_overlay(
        mount,
        [source],
        ["/nope", "/etc/motd"],
        rewrite=FakeRewriteSign().rewrite,
        skip_missing=True,
    )
    assert report.missing == ["/nope"]
    assert report.copied == ["/etc/motd"]
    assert "missing: /nope" in report.lines()


def test_a_failing_rewrite_is_recorded_and_the_run_goes_on(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "a", FAT_MACHO)
    write(source / "b", FAT_MACHO)
    fake = FakeRewriteSign(fail_on="/a")
    report = apply_overlay(mount, [source], ["/a", "/b"], rewrite=fake.rewrite, sign=fake.sign)
    assert report.failed == {"/a": "boom"}
    assert report.rewritten == {"/b": 7}
    assert report.signed == ["/b"]
    assert (mount / "a").read_bytes() == FAT_MACHO  # left as copied
    assert "failed: /a: boom" in report.lines()
    assert [path.name for path in fake.signed] == ["b"]


def test_the_report_does_not_depend_on_the_number_of_jobs(tmp_path: Path) -> None:
    source = tmp_path / "src"
    paths = []
    for index in range(6):
        write(source / f"f{index}", FAT_MACHO if index % 2 == 0 else TEXT)
        paths.append(f"/f{index}")
    reports = []
    for jobs in (1, 3):
        mount = tmp_path / f"mnt{jobs}"
        mount.mkdir()
        reports.append(
            apply_overlay(
                mount,
                [source],
                paths,
                rewrite=FakeRewriteSign().rewrite,
                sign=lambda path: None,
                jobs=jobs,
            )
        )
    assert reports[0] == reports[1]
    assert len(reports[0].copied) == 6
    assert len(reports[0].rewritten) == 3 and len(reports[0].untouched) == 3


def test_report_lines_give_counts_then_missing_and_failed(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "a", FAT_MACHO)
    fake = FakeRewriteSign(fail_on="/a")
    report = apply_overlay(
        mount, [source], ["/a", "/gone"], rewrite=fake.rewrite, sign=fake.sign, skip_missing=True
    )
    lines = report.lines()
    assert lines[0] == (
        "overlay: 1 file(s) copied, 0 rewritten (0 word(s)), 0 signed, "
        "0 untouched, 1 missing, 1 failed, 0 dropped"
    )
    assert lines[1:] == ["missing: /gone", "failed: /a: boom"]


def test_an_apple_signed_tree_is_copied_as_apple_shipped_it(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    bundle = "System/Library/CoreServices/SecurityAgentPlugins/loginwindow.bundle/Contents"
    write(source / f"{bundle}/MacOS/loginwindow", FAT_MACHO)
    write(source / f"{bundle}/Info.plist", TEXT, mode=0o644)
    fake = FakeRewriteSign()
    report = apply_overlay(
        mount,
        [source],
        [f"/{bundle}"],
        rewrite=fake.rewrite,
        sign=fake.sign,
        apple_signed=["/System/Library/CoreServices/SecurityAgentPlugins/"],
    )
    assert (mount / f"{bundle}/MacOS/loginwindow").read_bytes() == FAT_MACHO
    assert fake.rewritten == [] and fake.signed == []
    assert report.rewritten == {} and report.signed == [] and report.untouched == []
    assert report.apple_signed == [f"/{bundle}/Info.plist", f"/{bundle}/MacOS/loginwindow"]
    assert report.lines()[-1] == (
        "apple-signed: 2 file(s) copied as Apple signed them, neither rewritten nor signed"
    )


def test_an_apple_signed_file_leaves_its_neighbours_rewritten(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = make_source(tmp_path)
    write(source / "x", FAT_MACHO)
    fake = FakeRewriteSign()
    report = apply_overlay(
        mount,
        [source],
        ["/usr/libexec/tzinit", "/etc/motd", "/x"],
        rewrite=fake.rewrite,
        sign=fake.sign,
        apple_signed=["/usr/libexec/tzinit"],
    )
    assert report.apple_signed == ["/usr/libexec/tzinit"]
    assert report.rewritten == {"/x": 7} and report.signed == ["/x"]
    assert report.untouched == ["/etc/motd"]
    assert len(report.lines()) == 2 and report.lines()[-1].startswith("apple-signed: 1 file(s)")


def test_an_apple_signed_entry_no_file_was_copied_under_is_an_error(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = make_source(tmp_path)
    # a tree that is not copied; a directory named as a file
    for kept in ("/nowhere/", "/usr/libexec"):
        with pytest.raises(OverlayError, match="no file was copied under it") as raised:
            apply_overlay(
                mount,
                [source],
                ["/usr/libexec/tzinit"],
                rewrite=FakeRewriteSign().rewrite,
                skip_missing=True,
                apple_signed=[kept],
            )
        assert f"apple-signed: {kept}:" in str(raised.value)


@pytest.mark.parametrize("first", ["app", "service"])
def test_nested_code_is_signed_before_its_container_whatever_the_input_order(
    tmp_path: Path, first: str
) -> None:
    """Four workers, the container listed first or last: the deepest code is signed first."""
    source = tmp_path / "src"
    guests = nested_app(source)
    paths = every_file(source, guests[first])  # the path lists of the recipe name every file
    mount = tmp_path / "mnt"
    mount.mkdir()
    fake = FakeCodesign(mount, slow="XPCServices/S.xpc/Contents/MacOS/S")
    report = apply_overlay(mount, [source], paths, rewrite=fake.rewrite, sign=fake.sign, jobs=4)
    assert report.failed == {}
    assert report.signed == sorted(guests.values())
    calls = fake.calls
    assert calls.index(guests["deep"]) < calls.index(guests["service"]) < calls.index(guests["app"])
    assert calls.index(guests["helper"]) < calls.index(guests["app"])
    assert calls.index(guests["framework"]) < calls.index(guests["app"])
    assert fake.broken == []


def test_the_files_of_one_bundle_are_signed_one_after_the_other_and_its_executable_last(
    tmp_path: Path,
) -> None:
    """As NetAuthAgent.app: two executables in MacOS, a Mach-O in Resources, four workers."""
    source = tmp_path / "src"
    app = source / "System/Library/CoreServices/Agent.app"
    info_plist(app, "Agent")
    write(app / "Contents/MacOS/Agent", FAT_MACHO)
    write(app / "Contents/MacOS/AgentSysAgent", FAT_MACHO)
    write(app / "Contents/Resources/AgentTool", FAT_MACHO)
    main = guest_path(source, app / "Contents/MacOS/Agent")
    paths = every_file(source, main)
    mount = tmp_path / "mnt"
    mount.mkdir()
    fake = FakeCodesign(mount)
    report = apply_overlay(mount, [source], paths, rewrite=fake.rewrite, sign=fake.sign, jobs=4)
    assert report.failed == {} and len(report.signed) == 3
    assert fake.broken == []
    assert fake.calls[-1] == main  # the sign of the main executable seals the bundle: last


def test_a_framework_of_the_old_layout_is_signed_after_its_plugins(tmp_path: Path) -> None:
    """As CoreMediaIO.framework: no ``Contents``, a plugin under ``Versions/A/Resources``."""
    source = tmp_path / "src"
    framework = source / "System/Library/Frameworks/Media.framework"
    write(framework / "Versions/A/Media", FAT_MACHO)
    plugin = framework / "Versions/A/Resources/Capture.plugin"
    info_plist(plugin, "Capture")
    write(plugin / "Contents/MacOS/Capture", FAT_MACHO)
    media = guest_path(source, framework / "Versions/A/Media")
    capture = guest_path(source, plugin / "Contents/MacOS/Capture")
    mount = tmp_path / "mnt"
    mount.mkdir()
    fake = FakeCodesign(mount, slow="Capture.plugin/Contents/MacOS/Capture")
    report = apply_overlay(
        mount, [source], every_file(source, media), rewrite=fake.rewrite, sign=fake.sign, jobs=4
    )
    assert report.failed == {}
    assert fake.calls == [capture, media]


def test_the_rounds_are_the_depths_deepest_first_and_the_loose_files_with_the_deepest() -> None:
    """A round holds no group of another of its groups; the loose files wait for no bundle."""
    groups = [(0, ["loose"]), (2, ["deep-a"]), (1, ["app"]), (2, ["deep-b"])]
    assert ov._waves(groups) == [
        [["loose"], ["deep-a"], ["deep-b"]],  # a round of groups: depth 0 with depth 2
        [["app"]],  # then depth 1, its nested bundles signed
    ]
    assert ov._waves([(1, ["app"]), (0, ["loose"])]) == [
        [["app"], ["loose"]]
    ]  # one depth: one round, no barrier at all
    assert ov._waves([(1, ["app"])]) == [[["app"]]]
    assert ov._waves([(0, ["loose"])]) == [[["loose"]]]
    assert ov._waves([]) == []


def _counting_sign(
    attempts: dict[str, int], fail_when: Callable[[str, int], bool]
) -> Callable[[Path], None]:
    """A sign that counts its attempts per file; it fails when ``fail_when`` says so."""

    def sign(path: Path) -> None:
        attempt = attempts[path.name] = attempts.get(path.name, 0) + 1
        if fail_when(path.name, attempt):
            raise RuntimeError("codesign: exit 1")

    return sign


def test_a_sign_that_always_fails_leaves_the_file_unsigned(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "a", FAT_MACHO)
    write(source / "b", FAT_MACHO)
    attempts: dict[str, int] = {}
    sign = _counting_sign(attempts, lambda name, attempt: name == "a")
    report = apply_overlay(
        mount, [source], ["/a", "/b"], rewrite=FakeRewriteSign().rewrite, sign=sign
    )
    assert report.failed == {"/a": "sign: codesign: exit 1"}
    assert report.unsigned == ["/a"]  # rewritten, and not signed: an invalid signature
    assert report.rewritten == {"/b": 7} and report.signed == ["/b"]
    assert attempts == {"a": 1 + ov.SIGN_RETRIES, "b": 1}


def test_a_sign_that_fails_once_is_signed_again_at_the_end(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "a", FAT_MACHO)
    write(source / "b", FAT_MACHO)
    attempts: dict[str, int] = {}
    sign = _counting_sign(attempts, lambda name, attempt: name == "a" and attempt == 1)
    report = apply_overlay(
        mount, [source], ["/a", "/b"], rewrite=FakeRewriteSign().rewrite, sign=sign
    )
    assert report.failed == {} and report.unsigned == []
    assert report.rewritten == {"/a": 7, "/b": 7} and report.signed == ["/a", "/b"]
    assert attempts == {"a": 2, "b": 1}  # signed again, once; never rewritten again


def test_a_nested_bundle_without_code_is_not_copied(tmp_path: Path) -> None:
    """As Dock.app on the arm64 restore image: an x86-64 XPC service whose MacOS is empty."""
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    core = source / "System/Library/CoreServices"
    dock = core / "Dock.app"
    info_plist(dock, "Dock")
    write(dock / "Contents/MacOS/Dock", FAT_MACHO)
    service = dock / "Contents/XPCServices/extra.arm64.xpc"
    info_plist(service, "extra.arm64")
    write(service / "Contents/MacOS/extra.arm64", FAT_MACHO)
    stub = dock / "Contents/XPCServices/extra.x86-64.xpc"
    info_plist(stub, "extra.x86-64")
    (stub / "Contents/MacOS").mkdir(parents=True)
    write(stub / "Contents/version.plist", TEXT)
    icons = dock / "Contents/Resources/Icons.bundle"  # resources only: no MacOS directory at all
    info_plist(icons, "Icons")
    raw = core / "Raw.bundle"  # a bundle without code, but nested in none: copied as asked
    info_plist(raw, "Raw")
    (raw / "Contents/MacOS").mkdir(parents=True)
    write(raw / "Contents/version.plist", TEXT)
    paths = every_file(source)
    assert any(path.startswith(guest_path(source, stub)) for path in paths)  # listed file by file
    fake = FakeRewriteSign()
    report = apply_overlay(mount, [source], paths, rewrite=fake.rewrite, sign=fake.sign, jobs=4)
    stub_guest = guest_path(source, stub)
    assert report.dropped == [stub_guest]
    assert not any(path.startswith(stub_guest) for path in report.copied)
    assert not (mount / stub_guest.lstrip("/")).exists()
    assert guest_path(source, stub / "Contents/version.plist") not in report.copied
    for kept in (
        guest_path(source, service / "Contents/MacOS/extra.arm64"),
        guest_path(source, icons / "Contents/Info.plist"),
        guest_path(source, raw / "Contents/version.plist"),
    ):
        assert kept in report.copied
    assert report.failed == {}
    assert any(line.startswith(f"dropped: {stub_guest}") for line in report.lines())


def test_a_bundle_listed_as_a_directory_loses_its_nested_bundle_without_code(
    tmp_path: Path,
) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    app = source / "System/App.app"
    info_plist(app, "App")
    write(app / "Contents/MacOS/App", FAT_MACHO)
    stub = app / "Contents/PlugIns/Stub.appex"
    info_plist(stub, "Stub")
    (stub / "Contents/MacOS").mkdir(parents=True)
    write(stub / "Contents/PkgInfo", TEXT)
    report = apply_overlay(
        mount, [source], ["/System/App.app"], rewrite=FakeRewriteSign().rewrite, sign=lambda p: None
    )
    assert report.dropped == ["/System/App.app/Contents/PlugIns/Stub.appex"]
    assert report.copied == [
        "/System/App.app/Contents/Info.plist",
        "/System/App.app/Contents/MacOS/App",
    ]
    assert not (mount / "System/App.app/Contents/PlugIns/Stub.appex").exists()


def test_parse_paths_file_ignores_blank_and_comment_lines(tmp_path: Path) -> None:
    paths_file = tmp_path / "boot-tasks.txt"
    paths_file.write_text(
        "# the boot tasks launchd names\n\n/usr/libexec/tzinit\n  /usr/bin/foo  \n# a comment\n"
    )
    assert parse_paths_file(paths_file) == ["/usr/libexec/tzinit", "/usr/bin/foo"]


class Fake:
    """Records every command, and makes the 'mount' appear where diskutil is told to."""

    def __init__(self, with_launchd: bool = True, prefill: dict[str, bytes] | None = None) -> None:
        self.commands: list[list[str]] = []
        self.with_launchd = with_launchd
        self.prefill = prefill or {}
        self.edited: list[Path] = []

    def run(self, command: list[str]) -> str:
        self.commands.append(command)
        if command[0] == "cp":
            Path(command[-1]).write_bytes(Path(command[-2]).read_bytes())
        if command[:2] == ["diskutil", "mount"]:
            mount = Path(command[command.index("-mountPoint") + 1])
            (mount / "sbin").mkdir(parents=True, exist_ok=True)
            if self.with_launchd:
                (mount / "sbin" / "launchd").write_bytes(b"launchd")
            for relative, data in self.prefill.items():
                target = mount / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
        return ""

    def edit(self, path: Path) -> int:
        self.edited.append(path)
        return 2


def install(monkeypatch: pytest.MonkeyPatch, fake: Fake, rewrite=None, sign=None) -> None:
    monkeypatch.setattr(ov, "_run", fake.run)
    monkeypatch.setattr(ov, "attach", lambda image: "/dev/diskX")
    monkeypatch.setattr(ov, "apply_to_launchd", fake.edit)
    if rewrite is not None:
        monkeypatch.setattr(ov, "rewrite_file", rewrite)
    if sign is not None:
        monkeypatch.setattr(ov, "codesign_adhoc", sign)


def make_image(tmp_path: Path) -> tuple[Path, Path, Path]:
    source_root = tmp_path / "m1os"
    write(source_root / "usr/libexec/tzinit", FAT_MACHO)
    source = tmp_path / "root.img"
    source.write_bytes(b"image")
    return source_root, source, tmp_path / "out.img"


def test_overlay_image_copies_rewrites_and_signs(tmp_path: Path, monkeypatch, capsys) -> None:
    source_root, source, out = make_image(tmp_path)
    fake = Fake()
    rw = FakeRewriteSign()
    install(monkeypatch, fake, rewrite=rw.rewrite, sign=rw.sign)
    report = overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"])
    assert source.read_bytes() == b"image"
    assert out.read_bytes() == b"image"
    assert fake.commands[0][:2] == ["cp", "-c"]
    assert [command[:2] for command in fake.commands[1:]] == [
        ["diskutil", "mount"],
        ["diskutil", "unmount"],
        ["hdiutil", "detach"],
    ]
    assert len(rw.rewritten) == 1 and rw.rewritten[0].name == "tzinit"
    assert len(rw.signed) == 1 and rw.signed[0].name == "tzinit"
    assert report.rewritten == {"/usr/libexec/tzinit": 7}
    printed = capsys.readouterr().out
    assert "overlay: 1 file(s) copied, 1 rewritten (7 word(s)), 1 signed" in printed
    assert "NEUTRALISED" not in printed
    assert fake.edited == []


def test_overlay_image_replaces_an_existing_file_in_the_image(tmp_path: Path, monkeypatch) -> None:
    source_root, source, out = make_image(tmp_path)
    fake = Fake(prefill={"usr/libexec/tzinit": b"the old program"})
    seen: dict[str, bytes] = {}

    def sign(path: Path) -> None:
        seen[path.name] = path.read_bytes()

    install(monkeypatch, fake, rewrite=FakeRewriteSign().rewrite, sign=sign)
    overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"])
    assert seen == {"tzinit": FAT_MACHO}


def test_overlay_image_never_overwrites(tmp_path: Path, monkeypatch) -> None:
    source_root, source, out = make_image(tmp_path)
    install(monkeypatch, Fake(), rewrite=FakeRewriteSign().rewrite, sign=lambda path: None)
    out.write_bytes(b"precious")
    with pytest.raises(BuildError, match="exists already"):
        overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"])
    assert out.read_bytes() == b"precious"


def test_overlay_image_cleans_up_a_half_written_out_on_failure(tmp_path: Path, monkeypatch) -> None:
    source_root, source, out = make_image(tmp_path)
    fake = Fake()
    install(monkeypatch, fake, rewrite=FakeRewriteSign().rewrite, sign=lambda path: None)
    cleanup: list[list[str]] = []
    monkeypatch.setattr("subprocess.run", lambda command, **kwargs: cleanup.append(command))
    with pytest.raises(OverlayError, match="/nope"):
        overlay_image(source, out, [source_root], ["/nope"])
    assert not out.exists()
    assert ["diskutil", "unmount", "/dev/diskX"] in cleanup
    assert ["hdiutil", "detach", "/dev/diskX", "-quiet"] in cleanup


def test_overlay_image_neutralise_edits_launchd_and_writes_the_marker(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    source_root, source, out = make_image(tmp_path)
    fake = Fake()
    install(monkeypatch, fake, rewrite=FakeRewriteSign().rewrite, sign=lambda path: None)
    written: list[tuple[str, str]] = []
    original = Path.write_text

    def spy(self: Path, text: str, *args, **kwargs):
        written.append((self.name, text))
        return original(self, text, *args, **kwargs)

    monkeypatch.setattr(Path, "write_text", spy)
    report = overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"], neutralise=True)
    assert len(fake.edited) == 1 and fake.edited[0].name == "launchd"
    assert (MARKER_NAME, MARKER_TEXT) in written
    assert report.rewritten == {"/usr/libexec/tzinit": 7}
    printed = capsys.readouterr().out
    assert "NEUTRALISED: EndpointSecurity boot task (ADR 0015)" in printed
    assert "overlay:" in printed


def test_overlay_image_without_neutralise_leaves_launchd_alone(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    source_root, source, out = make_image(tmp_path)
    fake = Fake()
    install(monkeypatch, fake, rewrite=FakeRewriteSign().rewrite, sign=lambda path: None)
    written: list[tuple[str, str]] = []
    original = Path.write_text

    def spy(self: Path, text: str, *args, **kwargs):
        written.append((self.name, text))
        return original(self, text, *args, **kwargs)

    monkeypatch.setattr(Path, "write_text", spy)
    overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"], neutralise=False)
    assert fake.edited == []
    assert (MARKER_NAME, MARKER_TEXT) not in written
    assert "NEUTRALISED" not in capsys.readouterr().out


def test_cli_usage_errors_exit_two(tmp_path: Path) -> None:
    with pytest.raises(SystemExit) as raised:
        ov.main(["--image", str(tmp_path / "a"), "--out", str(tmp_path / "b")])
    assert raised.value.code == 2
    with pytest.raises(SystemExit) as raised:
        ov.main(
            [
                "--image",
                str(tmp_path / "a"),
                "--out",
                str(tmp_path / "b"),
                "--source",
                str(tmp_path),
            ]
        )
    assert raised.value.code == 2  # no --path, no --paths-file
    with pytest.raises(SystemExit) as raised:
        ov.main(
            [
                "--image",
                str(tmp_path / "a"),
                "--out",
                str(tmp_path / "b"),
                "--source",
                str(tmp_path),
                "--path",
                "/x",
                "--jobs",
                "0",
            ]
        )
    assert raised.value.code == 2


def test_cli_runs_and_exits_zero(tmp_path: Path, monkeypatch, capsys) -> None:
    source_root, source, out = make_image(tmp_path)
    write(source_root / "etc/motd", TEXT, mode=0o644)
    paths_file = tmp_path / "boot-tasks.txt"
    paths_file.write_text("# boot tasks\n\n/etc/motd\n/gone\n")
    fake = Fake()
    rw = FakeRewriteSign()
    install(monkeypatch, fake, rewrite=rw.rewrite, sign=rw.sign)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--paths-file",
            str(paths_file),
            "--skip-missing",
            "--jobs",
            "3",
        ]
    )
    assert code == 0
    assert out.exists()
    assert len(rw.rewritten) == 1 and len(rw.signed) == 1
    printed = capsys.readouterr().out
    assert "overlay: 2 file(s) copied, 1 rewritten (7 word(s)), 1 signed" in printed
    assert "missing: /gone" in printed


def test_cli_keeps_the_apple_signed_file_as_apple_shipped_it(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    source_root, source, out = make_image(tmp_path)
    apple_signed = tmp_path / "apple-signed.txt"
    apple_signed.write_text("# vouched for by authd\n/usr/libexec/\n")
    fake = Fake()
    rw = FakeRewriteSign()
    install(monkeypatch, fake, rewrite=rw.rewrite, sign=rw.sign)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--apple-signed",
            str(apple_signed),
        ]
    )
    assert code == 0
    assert rw.rewritten == [] and rw.signed == []
    assert "apple-signed: 1 file(s) copied as Apple signed them" in capsys.readouterr().out
    assert (
        ov.main(
            [
                "--image",
                str(source),
                "--out",
                str(tmp_path / "out2.img"),
                "--source",
                str(source_root),
                "--path",
                "/usr/libexec/tzinit",
                "--apple-signed",
                str(tmp_path / "no-such-file.txt"),
            ]
        )
        == 2
    )


def test_cli_exits_one_on_a_missing_path_without_skip_missing(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    source_root, source, out = make_image(tmp_path)
    install(monkeypatch, Fake(), rewrite=FakeRewriteSign().rewrite, sign=lambda path: None)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/nope",
        ]
    )
    assert code == 1
    assert not out.exists()
    assert "/nope: in none of the source roots" in capsys.readouterr().err


def test_the_cli_exits_one_and_keeps_no_image_when_a_rewrite_fails(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    """A failure is no longer a line of the report the recipe goes on from."""
    source_root, source, out = make_image(tmp_path)
    rw = FakeRewriteSign(fail_on="tzinit")
    install(monkeypatch, Fake(), rewrite=rw.rewrite, sign=rw.sign)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
        ]
    )
    assert code == 1
    assert not out.exists()
    printed = capsys.readouterr()
    assert "failed: /usr/libexec/tzinit: boom" in printed.out
    assert "1 failed" in printed.out
    assert "invalid signature" not in printed.err  # left as copied: Apple's bytes, not rewritten
    assert "left as copied" in printed.err and "/usr/libexec/tzinit" in printed.err


def test_a_file_rewritten_and_not_signed_is_an_invalid_signature_and_no_image(
    tmp_path: Path, monkeypatch, capsys
) -> None:
    source_root, source, out = make_image(tmp_path)

    def sign(path: Path) -> None:
        raise RuntimeError("codesign: exit 1: code object is not signed at all")

    install(monkeypatch, Fake(), rewrite=FakeRewriteSign().rewrite, sign=sign)
    with pytest.raises(OverlayError, match="invalid signature"):
        overlay_image(source, out, [source_root], ["/usr/libexec/tzinit"])
    assert not out.exists()
    assert "failed: /usr/libexec/tzinit: sign: codesign" in capsys.readouterr().out
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
        ]
    )
    assert code == 1
    assert not out.exists()
    err = capsys.readouterr().err
    assert err.startswith("error: ") and "invalid signature" in err and "/usr/libexec/tzinit" in err


def test_make_directories_creates_parents_and_leaves_existing_ones(tmp_path: Path) -> None:
    from tools.rootimage.overlay import make_directories

    (tmp_path / "private/var").mkdir(parents=True)
    made = make_directories(tmp_path, ["/private/var/db/timezone", "/private/var"])
    assert made == ["/private/var/db/timezone"]
    assert (tmp_path / "private/var/db/timezone").is_dir()
    assert make_directories(tmp_path, ["/private/var/db/timezone"]) == []


def test_make_directories_refuses_a_file_and_a_relative_path(tmp_path: Path) -> None:
    from tools.rootimage.overlay import make_directories

    (tmp_path / "etc").write_text("x")
    with pytest.raises(OverlayError, match="not a directory"):
        make_directories(tmp_path, ["/etc"])
    with pytest.raises(OverlayError, match="absolute"):
        make_directories(tmp_path, ["etc/x"])


def test_the_cli_reads_the_directories_to_create_from_a_file(tmp_path, monkeypatch) -> None:
    """A root's list of directories is too long for a command line: --mkdir-file carries it."""
    source_root, source, out = make_image(tmp_path)
    fake = Fake()
    rw = FakeRewriteSign()
    install(monkeypatch, fake, rewrite=rw.rewrite, sign=rw.sign)
    given: list[list[str]] = []
    real = ov.make_directories

    def spy(mount: Path, guests: list[str]) -> list[str]:
        given.append(list(guests))
        return real(mount, guests)

    monkeypatch.setattr(ov, "make_directories", spy)
    dirs_file = tmp_path / "dirs.txt"
    dirs_file.write_text(
        "# a data volume's directories\n\n/private/var/db/timezone\n/private/var/db\n"
    )
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--mkdir",
            "/private/etc",
            "--mkdir-file",
            str(dirs_file),
        ]
    )
    assert code == 0
    assert given == [["/private/etc", "/private/var/db/timezone", "/private/var/db"]]


def test_the_cli_exits_two_on_a_mkdir_file_that_cannot_be_read(tmp_path) -> None:
    source_root, source, out = make_image(tmp_path)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--mkdir-file",
            str(tmp_path / "no-such-dirs.txt"),
        ]
    )
    assert code == 2
    assert not out.exists()


# --- code edits of ours (tools.rootimage.codeedit) --------------------------------------------

ARM64E_WORDS = (0xD50323FF, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, 0x17FFE60C)
ARM64E_EDITED = (0xD50323FF, 0xB4000060, 0x17FFE60E, 0xD4388E20, 0xD65F03C0)
SEPGUARD = (  # three words of the lab's guard of Q157, at the offsets of the stand-in's words
    WordEdit("/usr/libexec/tzinit", 0x1004, 0xCA1E07D0, 0xB4000060),
    WordEdit("/usr/libexec/tzinit", 0x1008, 0xB6F00050, 0x17FFE60E),
    WordEdit("/usr/libexec/tzinit", 0x1010, 0x17FFE60C, 0xD65F03C0),
)


def arm64e_macho(words: tuple[int, ...]) -> bytes:
    """A thin arm64e Mach-O stand-in: a header, one __TEXT segment, its __text holding ``words``."""
    section = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text",
        b"__TEXT",
        0x1000,
        4 * len(words),
        0x1000,
        2,
        0,
        0,
        0x80000000 | 0x400,
        0,
        0,
        0,
    )
    segment = struct.pack("<II16sQQQQiiII", 0x19, 152, b"__TEXT", 0, 0x2000, 0, 0x2000, 7, 5, 1, 0)
    header = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0x80000002, 6, 1, 152, 0, 0)
    return header + segment + section + bytes(0x1000 - 184) + struct.pack(f"<{len(words)}I", *words)


class SealingFake(FakeRewriteSign):
    """``FakeRewriteSign`` whose sign keeps the bytes of the file it signs."""

    def __init__(self) -> None:
        super().__init__()
        self.seen: dict[str, bytes] = {}

    def sign(self, path: Path) -> None:
        self.seen[path.name] = path.read_bytes()
        super().sign(path)


def test_code_edits_are_written_between_the_rewrite_and_the_signature(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "usr/libexec/tzinit", arm64e_macho(ARM64E_WORDS))
    write(source / "etc/motd", TEXT, mode=0o644)
    fake = SealingFake()
    report = apply_overlay(
        mount,
        [source],
        ["/usr/libexec/tzinit", "/etc/motd"],
        rewrite=fake.rewrite,
        sign=fake.sign,
        code_edits=SEPGUARD,
    )
    assert (mount / "usr/libexec/tzinit").read_bytes() == arm64e_macho(ARM64E_EDITED)
    assert fake.seen["tzinit"] == arm64e_macho(ARM64E_EDITED)  # the signature covers the new words
    assert report.edited == {"/usr/libexec/tzinit": 3}
    assert report.rewritten == {"/usr/libexec/tzinit": 7}
    assert report.signed == ["/usr/libexec/tzinit"] and report.untouched == ["/etc/motd"]
    assert report.failed == {}
    assert "code edits: 3 word(s) of ours written in 1 file(s)" in report.lines()


def test_a_file_not_as_its_code_edits_say_is_failed_and_never_signed(tmp_path: Path) -> None:
    # a file of another build: one word differs, none is written, and it is not signed again
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    other_build = (0xD50323FF, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, 0x14000000)
    write(source / "usr/libexec/tzinit", arm64e_macho(other_build))
    fake = SealingFake()
    report = apply_overlay(
        mount,
        [source],
        ["/usr/libexec/tzinit"],
        rewrite=fake.rewrite,
        sign=fake.sign,
        code_edits=SEPGUARD,
    )
    assert list(report.failed) == ["/usr/libexec/tzinit"]
    assert (
        "not the file its edits were written for: 0x1010 is 0x14000000"
        in report.failed["/usr/libexec/tzinit"]
    )
    assert report.edited == {} and report.signed == [] and fake.seen == {}
    assert (mount / "usr/libexec/tzinit").read_bytes() == arm64e_macho(other_build)


def test_a_code_edit_names_a_copied_file_and_none_that_apple_signed(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = make_source(tmp_path)
    fake = FakeRewriteSign()
    nowhere = (WordEdit("/usr/libexec/other", 0x1004, 0xCA1E07D0, 0xB4000060),)
    with pytest.raises(OverlayError, match="other: no file was copied there"):
        apply_overlay(
            mount,
            [source],
            ["/usr/libexec/tzinit"],
            rewrite=fake.rewrite,
            sign=fake.sign,
            code_edits=nowhere,
        )
    with pytest.raises(OverlayError, match="tzinit: a file kept as Apple signed it is not edited"):
        apply_overlay(
            mount,
            [source],
            ["/usr/libexec/tzinit"],
            rewrite=fake.rewrite,
            sign=fake.sign,
            apple_signed=["/usr/libexec/"],
            code_edits=SEPGUARD,
        )


def test_the_cli_reads_its_code_edit_files(tmp_path, monkeypatch, capsys) -> None:
    source_root, source, out = make_image(tmp_path)
    write(source_root / "usr/libexec/tzinit", arm64e_macho(ARM64E_WORDS))
    fake = Fake()
    rw = FakeRewriteSign()
    install(monkeypatch, fake, rewrite=rw.rewrite, sign=rw.sign)
    edits = tmp_path / "lab.edits"
    edits.write_text(
        "# a lab workaround, not a fix\n"
        "/usr/libexec/tzinit 0x1004 0xca1e07d0 0xb4000060\n"
        "/usr/libexec/tzinit 0x1008 0xb6f00050 0x17ffe60e\n"
        "/usr/libexec/tzinit 0x1010 0x17ffe60c 0xd65f03c0\n"
    )
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--code-edits",
            str(edits),
        ]
    )
    assert code == 0
    assert (
        "code edits: 3 word(s) of ours written in 1 file(s)" in capsys.readouterr().out.splitlines()
    )


def test_the_cli_exits_two_on_a_code_edit_file_that_cannot_be_read(tmp_path) -> None:
    source_root, source, out = make_image(tmp_path)
    code = ov.main(
        [
            "--image",
            str(source),
            "--out",
            str(out),
            "--source",
            str(source_root),
            "--path",
            "/usr/libexec/tzinit",
            "--code-edits",
            str(tmp_path / "no-such.edits"),
        ]
    )
    assert code == 2
    assert not out.exists()


def test_a_code_edit_of_a_file_without_an_arm64e_slice_fails_it(tmp_path: Path) -> None:
    mount = tmp_path / "mnt"
    mount.mkdir()
    source = tmp_path / "src"
    write(source / "x86_64", X86_64_FAT)
    signed: list[Path] = []
    edit = (WordEdit("/x86_64", 0x1004, 0xCA1E07D0, 0xB4000060),)
    report = apply_overlay(
        mount, [source], ["/x86_64"], rewrite=rewrite_file, sign=signed.append, code_edits=edit
    )
    assert report.failed == {"/x86_64": "no arm64e slice to edit"}
    assert report.signed == [] and report.untouched == [] and signed == []
    assert (mount / "x86_64").read_bytes() == X86_64_FAT
