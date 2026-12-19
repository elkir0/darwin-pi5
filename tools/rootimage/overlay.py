"""Add programs of Apple's OS to a copy of a root image, rewritten and signed.

launchd's boot tasks and daemons name programs and bundles the root currently
does not hold, and the ones that are there still carry arm64e pointer
authentication, so they die with SIGILL on the A76 (``/usr/libexec/tzinit``
is in the image with 7 PAC encodings left).  This step clones an existing image
(``cp -c``, never overwriting it), mounts the copy read-write, and copies the
named guest paths into it from Apple's OS tree mounted read-only on the host --
two source roots, searched in order (``/private/tmp/m1os``,
``/private/tmp/m1cryptex``).  Every regular file copied that is a Mach-O is
rewritten for its arm64e slice (:func:`rewrite_file`, the
``python -m tools.pacstrip`` step, in place) and re-signed ad hoc
(:func:`tools.rootimage.neutralise.codesign_adhoc`), so the programs launchd
names run on a core without pointer authentication.

The paths of ``--apple-signed`` are the exception.  A program that another one
vouches for with an ``anchor apple`` code requirement keeps Apple's signature
or is refused (macOS 27's ``authd`` refuses an ad hoc ``SecurityAgent``:
"the responder does not satisfy the required code identity"): its files are
copied as Apple signed them, and the kernel emulates, instruction by
instruction, what the rewrite would have replaced.

The signatures are made in the order ``codesign`` needs.  Signing a bundle's
executable seals the bundle: the code nested in it (an XPC service, a plug-in,
a framework, a helper of ``Contents/MacOS``) must already carry its final
signature, or codesign refuses ("code object is not signed at all / In
subcomponent: ..."); and two signs of one bundle at once race on the
``Contents/*.cstemp`` it writes ("cannot find code object on disk").  So the
files are grouped by the bundle that holds them -- the innermost one, known by
its ``Contents`` directory or by its extension --, and the groups run deepest
bundles first, a round of them finished before the next starts (the loose
files, in no bundle, go with the first); one group is walked by one worker, the
main executable last (:func:`_groups`).  A file whose rewrite succeeded but
whose signature failed is signed again at the end, at most ``SIGN_RETRIES``
times (:func:`_process`).  A bundle nested in another one whose
``Contents/MacOS`` is empty -- what the arm64 restore image keeps of an
x86-64-only service, as ``Dock.app``'s
``com.apple.dock.external.extra.x86-64.xpc`` -- is not copied: nothing in it
runs, and codesign refuses to seal it into its container's signature.

A file in the report's ``failed`` ends the recipe: :func:`overlay_image`
prints the report and raises, the half-written image is removed and
:func:`main` exits 1.  A rewritten file whose signature failed carries an
invalid signature; one whose rewrite failed is left as copied.

    python -m tools.rootimage.overlay --image SRC.img --out OUT.img \
        --source /private/tmp/m1os --source /private/tmp/m1cryptex \
        --path /usr/libexec/tzinit --paths-file boot-tasks.txt

macOS only, as a plain user.  No Apple byte is stored in this repository: the
image and the source roots are inputs, outside the checkout.

With ``--neutralise-endpointsecurity`` (ADR 0015, default off -- the one switch
that reverses it) the step also neutralises the ``EndpointSecurity`` boot task
of the copy's ``/sbin/launchd`` and writes the marker, exactly as
:mod:`tools.rootimage.neutralise_image` does.
"""

from __future__ import annotations

import argparse
import os
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import threading
from collections.abc import Callable, Sequence
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath

from tools.pacstrip.rewrite import (
    CPU_TYPE_ARM64,
    FAT_MAGIC,
    FAT_MAGIC_64,
    MH_MAGIC_64,
    Category,
)
from tools.pacstrip.rewrite import rewrite_file as _pacstrip_rewrite_file
from tools.rootimage.build import BuildError, _cloned_mount, _neutralise_on_mount, _run, attach
from tools.rootimage.codeedit import CodeEditError, WordEdit, apply_edits, parse_edits
from tools.rootimage.neutralise import apply_to_launchd, codesign_adhoc

DEFAULT_JOBS = 4
# A rewritten file whose signature failed is signed again at the end, this many times at most.
SIGN_RETRIES = 2

# What ends the name of a directory that is a bundle without a ``Contents`` directory: the old
# layout of the frameworks.  Every other bundle is known by its ``Contents``, whatever its name.
_BUNDLE_SUFFIXES = (
    ".app",
    ".appex",
    ".bundle",
    ".driver",
    ".framework",
    ".kext",
    ".plugin",
    ".service",
    ".xpc",
)

# A file is a Mach-O when its first four bytes are one of these: a fat header
# (either byte order) or a thin 64-bit header (either byte order).
_MACHO_MAGICS = frozenset(
    {b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca", b"\xfe\xed\xfa\xcf", b"\xcf\xfa\xed\xfe"}
)

# The instruction classes rewrite_word actually changes; their counts are the
# words a rewrite changed.
_REWRITTEN = frozenset(
    {
        Category.RET,
        Category.ERET,
        Category.BR,
        Category.BLR,
        Category.PACGA,
        Category.PAC_REG,
        Category.LDRAA,
        Category.PSTATE,
    }
)


class OverlayError(Exception):
    """A guest path is in none of the source roots or is not a guest absolute path, or a copied
    Mach-O could not be rewritten or signed: the image is not kept."""


class NoArm64eSlice(Exception):
    """The Mach-O has no arm64e slice: nothing to rewrite, and nothing to sign."""


def _has_arm64e_slice(data: bytes) -> bool:
    """Whether these bytes hold an arm64e slice (a fat entry, or the thin header)."""
    if len(data) < 12:
        return False
    magic_le = struct.unpack_from("<I", data, 0)[0]
    if magic_le == MH_MAGIC_64:
        _magic, cputype, cpusubtype = struct.unpack_from("<3I", data, 0)
        return cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFF000000) != 0
    magic_be = struct.unpack_from(">I", data, 0)[0]
    if magic_be not in (FAT_MAGIC, FAT_MAGIC_64):
        return False
    nfat = struct.unpack_from(">I", data, 4)[0]
    entry_size = 32 if magic_be == FAT_MAGIC_64 else 20
    for index in range(nfat):
        base = 8 + index * entry_size
        if base + entry_size > len(data):
            return False
        cputype, cpusubtype = struct.unpack_from(">2I", data, base)
        if cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFF000000) != 0:
            return True
    return False


def rewrite_file(path: Path) -> int:
    """Rewrite the arm64e slice of the Mach-O at ``path`` in place.

    Calls :func:`tools.pacstrip.rewrite.rewrite_file` exactly as
    ``python -m tools.pacstrip FILE`` does -- in place, the arm64e slice -- and
    returns how many instruction words changed.  Raises :class:`NoArm64eSlice`
    when the file has no arm64e slice (only x86_64, a dylib of another arch):
    nothing to rewrite, and nothing to sign.
    """
    if not _has_arm64e_slice(path.read_bytes()):
        raise NoArm64eSlice(f"{path}: no arm64e slice")
    results = _pacstrip_rewrite_file(path, None, arch="arm64e", mark_arm64=False)
    return sum(result.counts.get(category, 0) for result in results for category in _REWRITTEN)


@dataclass
class OverlayReport:
    """What one overlay run did, per class of file; the lists are sorted by guest path."""

    copied: list[str] = field(default_factory=list)  # regular files copied, guest paths
    rewritten: dict[str, int] = field(default_factory=dict)  # guest path -> words changed
    edited: dict[str, int] = field(default_factory=dict)  # guest path -> words of ours written
    signed: list[str] = field(default_factory=list)
    untouched: list[str] = field(default_factory=list)  # copied, neither rewritten nor signed
    missing: list[str] = field(default_factory=list)  # in no source root, with skip_missing
    failed: dict[str, str] = field(default_factory=dict)  # guest path -> message
    dropped: list[str] = field(default_factory=list)  # nested bundles without code, not copied
    unsigned: list[str] = field(default_factory=list)  # of ``failed``: rewritten, not signed
    apple_signed: list[str] = field(default_factory=list)  # as Apple signed them: neither step ran

    @property
    def words(self) -> int:
        """How many instruction words the rewrites changed."""
        return sum(self.rewritten.values())

    def lines(self) -> list[str]:
        """A short human summary: the counts, then every missing, dropped and failed path."""
        out = [
            f"overlay: {len(self.copied)} file(s) copied, "
            f"{len(self.rewritten)} rewritten ({self.words} word(s)), "
            f"{len(self.signed)} signed, {len(self.untouched)} untouched, "
            f"{len(self.missing)} missing, {len(self.failed)} failed, {len(self.dropped)} dropped"
        ]
        if self.edited:
            out.append(
                f"code edits: {sum(self.edited.values())} word(s) of ours written in "
                f"{len(self.edited)} file(s)"
            )
        out.extend(f"missing: {path}" for path in self.missing)
        out.extend(f"dropped: {path} (a bundle without code)" for path in self.dropped)
        out.extend(f"failed: {path}: {message}" for path, message in self.failed.items())
        if self.apple_signed:
            out.append(
                f"apple-signed: {len(self.apple_signed)} file(s) copied as Apple signed them, "
                f"neither rewritten nor signed"
            )
        return out

    def failure(self, out: Path) -> str:
        """Why a run whose ``failed`` is not empty keeps no image: the unsigned files first."""
        unsigned = set(self.unsigned)
        said = []
        if self.unsigned:
            said.append(
                f"{len(self.unsigned)} rewritten but not signed, so carrying an invalid signature "
                f"({', '.join(self.unsigned)})"
            )
        as_copied = [path for path in self.failed if path not in unsigned]
        if as_copied:
            said.append(f"{len(as_copied)} not rewritten, left as copied ({', '.join(as_copied)})")
        return f"{len(self.failed)} file(s) failed, {out} is not kept: " + "; ".join(said)


def _relative(guest: str) -> PurePosixPath:
    """The guest path as a relative POSIX path; anything that escapes the mount is refused."""
    if not guest.startswith("/") or guest == "/":
        raise OverlayError(f"{guest}: not a guest absolute path")
    relative = PurePosixPath(guest.lstrip("/"))
    if ".." in relative.parts:
        raise OverlayError(f"{guest}: not a guest absolute path")
    return relative


def _find(sources: Sequence[Path], guest: str) -> Path | None:
    """The first source root that holds ``guest``: ``SOURCE + guest``."""
    relative = _relative(guest)
    for source in sources:
        candidate = source / relative
        if os.path.lexists(candidate):
            return candidate
    return None


def _bundle_roots(guest: str) -> list[tuple[str, ...]]:
    """The roots of the bundles that hold ``guest``, outermost first; a loose file has none.

    A directory is the root of a bundle when the part after it is ``Contents`` -- every bundle
    of macOS, whatever its name: ``osx-spotlight.appex`` holds an XPC service named
    ``SpotlightHelper`` -- or when its name ends with one of ``_BUNDLE_SUFFIXES``: a framework
    of the old layout has no ``Contents``.  ``guest`` may name a directory: its own root is not
    counted, only the bundles it is in.
    """
    parts = _relative(guest).parts
    roots = []
    for index in range(len(parts) - 1):
        if parts[index + 1] == "Contents" or parts[index].endswith(_BUNDLE_SUFFIXES):
            roots.append(parts[: index + 1])
    return roots


def _has_no_code(bundle: Path) -> bool:
    """Whether the bundle at ``bundle`` has an Info.plist and an empty MacOS directory.

    What the arm64 restore image keeps of a bundle whose only executable was x86-64: Apple's
    ``Dock.app`` holds ``com.apple.dock.external.extra.x86-64.xpc`` this way.
    """
    try:
        macos = bundle / "Contents" / "MacOS"
        return (bundle / "Contents" / "Info.plist").is_file() and os.listdir(macos) == []
    except OSError:  # no MacOS directory: a bundle of resources, sealed as such
        return False


def _bundle_without_code(source: Path, guest: str) -> str | None:
    """The guest path of the bundle without code that is ``guest`` or holds it, if any.

    Only a bundle nested in another one counts: codesign refuses to seal it into the signature
    of the bundle that holds it, and nothing in it can run.  One that is in no bundle is copied
    as asked.  A path listed inside such a bundle is concerned too: the path lists of the recipe
    name every file of a bundle.
    """
    roots = _bundle_roots(guest)
    if not roots:
        return None
    if _has_no_code(source):
        return guest
    parts = _relative(guest).parts
    for root in roots[1:]:  # roots[0] is in no bundle: its empty MacOS directory harms no signature
        if _has_no_code(source.parents[len(parts) - len(root) - 1]):
            return "/" + "/".join(root)
    return None


def _replace(dest: Path) -> None:
    """Remove whatever sits at ``dest``, so a copy can take its place."""
    if dest.is_symlink() or dest.is_file():
        dest.unlink()
    elif dest.is_dir():
        shutil.rmtree(dest)


def _copy_file(source: Path, dest: Path) -> None:
    """Copy contents, permission bits and times -- not the BSD flags or extended attributes.

    ``shutil.copy2`` also copies ``st_flags``; Apple's restore image marks files ``restricted`` and
    ``compressed``, and setting those on the copy is refused (EPERM).  The guest's own flags are
    not wanted here anyway: the volume is ours.
    """
    shutil.copyfile(source, dest)
    info = source.stat()
    os.chmod(dest, stat.S_IMODE(info.st_mode))
    os.utime(dest, ns=(info.st_atime_ns, info.st_mtime_ns))


def _copy_entry(
    source: Path, dest: Path, guest: str, files: list[tuple[str, Path]], dropped: list[str]
) -> None:
    """Copy one entry, appending the regular files copied to ``files`` as (guest, path).

    Nothing of a bundle without code nested in a bundle is copied: ``dropped`` gets the guest
    path of the bundle, once (:func:`_bundle_without_code`).
    """
    without_code = _bundle_without_code(source, guest)
    if without_code is not None:
        if without_code not in dropped:
            dropped.append(without_code)
        return
    if source.is_symlink():
        _replace(dest)
        dest.parent.mkdir(parents=True, exist_ok=True)
        os.symlink(os.readlink(source), dest)
    elif source.is_dir():
        if dest.is_symlink() or (dest.exists() and not dest.is_dir()):
            _replace(dest)
        dest.mkdir(parents=True, exist_ok=True)
        for entry in sorted(os.scandir(source), key=lambda entry: entry.name):
            _copy_entry(
                Path(entry.path), dest / entry.name, f"{guest}/{entry.name}", files, dropped
            )
    elif stat.S_ISREG(source.stat().st_mode):
        _replace(dest)
        dest.parent.mkdir(parents=True, exist_ok=True)
        _copy_file(source, dest)
        files.append((guest, dest))
    # anything else (device node, fifo, socket) is ignored


def _is_apple_signed(guest: str, apple_signed: Sequence[str]) -> bool:
    """Whether ``guest`` is a path of ``apple_signed``, or under a tree of it (a trailing ``/``)."""
    for kept in apple_signed:
        if kept.endswith("/"):
            if guest.startswith(kept):
                return True
        elif guest == kept:
            return True
    return False


def _main_parts(guest: str, path: Path, root: tuple[str, ...]) -> tuple[str, ...] | None:
    """The parts of the guest path of the main executable of the bundle at ``root``, or None.

    Read in the copy, off ``path`` (a file of the bundle, of guest path ``guest``):
    ``CFBundleExecutable`` in its ``Contents/Info.plist``.  It only orders the files of a
    bundle: one without a readable Info.plist, a framework of the old layout, gets None and
    :func:`_is_main` knows its executable by its name.
    """
    bundle = path.parents[len(_relative(guest).parts) - len(root) - 1]
    try:
        with open(bundle / "Contents" / "Info.plist", "rb") as handle:
            name = plistlib.load(handle)["CFBundleExecutable"]
    except Exception:  # only an order: an unreadable Info.plist leaves the copy order
        return None
    if isinstance(name, str) and name and "/" not in name:
        return root + ("Contents", "MacOS", name)
    return None


def _is_main(guest: str, root: tuple[str, ...], main: tuple[str, ...] | None) -> bool:
    """Whether ``guest`` is the file whose sign seals the bundle at ``root``."""
    parts = _relative(guest).parts
    if main is not None:
        return parts == main
    return (
        root[-1].endswith(".framework")
        and len(parts) > len(root)
        and parts[-1] == root[-1]
        and (len(parts) == len(root) + 1 or parts[len(root)] == "Versions")
    )


def _groups(files: list[tuple[str, Path]]) -> list[tuple[int, list[tuple[str, Path]]]]:
    """``files`` by the bundle that holds them, the bundles to be signed last first.

    ``codesign`` seals the bundle of the executable it is given, so every file under
    ``X/Contents/`` has a place in one signature, ``X``'s, directly or as nested code, and two
    signs of one bundle at once race on the ``Contents/*.cstemp`` it writes: the files of the
    innermost bundle that holds them (:func:`_bundle_roots`) make one group, walked by a single
    worker.  A loose file is a group of its own.  The groups come deepest bundles first, each
    with the depth of its bundle -- the number of bundles nested in one another down to it --,
    so that a bundle is signed once everything nested in it is: no group of a depth holds
    another.  In a group the main executable, the file whose sign seals the bundle, is last:
    the signature it writes then names the nested code as it ends up, not as Apple shipped it.
    """
    groups: dict[tuple[tuple[str, ...], int], list[tuple[str, Path]]] = {}
    for item in files:
        roots = _bundle_roots(item[0])
        root = roots[-1] if roots else _relative(item[0]).parts
        groups.setdefault((root, len(roots)), []).append(item)
    ordered = []
    for (root, depth), items in sorted(groups.items(), key=lambda group: -group[0][1]):
        main = _main_parts(items[0][0], items[0][1], root) if depth else None
        ordered.append((depth, sorted(items, key=lambda item: _is_main(item[0], root, main))))
    return ordered


def _waves(
    groups: list[tuple[int, list[tuple[str, Path]]]],
) -> list[list[list[tuple[str, Path]]]]:
    """The groups of :func:`_groups` as the rounds the pool runs one after the other.

    A round is a depth, the deepest first; the loose files go with the deepest bundles: they
    are in no bundle, so they are in the way of none.  No group of a round holds another group
    of the round.
    """
    present = {depth for depth, _ in groups}
    rounds = [[depth] for depth in sorted(present - {0}, reverse=True)]
    if 0 in present:
        if rounds:
            rounds[0].insert(0, 0)
        else:
            rounds = [[0]]
    return [[items for depth, items in groups if depth in round_] for round_ in rounds]


def _process(
    files: list[tuple[str, Path]],
    rewrite: Callable[[Path], int],
    sign: Callable[[Path], object],
    jobs: int,
    edits: dict[str, tuple[WordEdit, ...]] | None = None,
) -> tuple[dict[str, int], list[str], list[str], dict[str, str], list[str], dict[str, int]]:
    """Rewrite and sign every copied Mach-O, classifying each file.

    The files named by ``edits`` (by guest path) get their words of ours written between the rewrite
    and the signature (:func:`tools.rootimage.codeedit.apply_edits`); a file whose words are not as
    its edits say is in ``failed`` like one whose rewrite failed, and is not signed again: a
    signature would cover words the edit file did not ask for.  The report's ``edited`` is
    returned last.

    The groups of :func:`_groups` run round by round (:func:`_waves`) in a thread pool of
    ``jobs`` (the sign step spawns ``codesign``): a round is finished before the next starts,
    and a group is walked by one worker.  The classification is keyed by guest path, so the
    result does not depend on the order the pool finishes in.  A file whose rewrite succeeded
    and whose sign failed is signed again at the end, in the groups' order and without a pool,
    ``SIGN_RETRIES`` rounds at most: one left so is rewritten and carries an invalid signature.
    Returns the rewritten, the signed, the untouched, the failed and, last, the guest paths of
    the files left without a signature.
    """
    rewritten: dict[str, int] = {}
    signed: list[str] = []
    untouched: list[str] = []
    failed: dict[str, str] = {}
    unsigned: dict[str, int] = {}  # guest path -> words changed, while the file is not signed
    edited: dict[str, int] = {}  # guest path -> words of ours written
    lock = threading.Lock()

    def sign_error(path: Path) -> str | None:
        try:
            sign(path)
        except Exception as error:  # codesign failed
            return f"sign: {error}"
        return None

    def forget(guest: str) -> None:
        """Drop what an earlier pass of ``guest`` recorded: the last pass of a file wins."""
        for record in (rewritten, failed, unsigned, edited):
            record.pop(guest, None)
        for listed in (signed, untouched):
            if guest in listed:
                listed.remove(guest)

    def one(item: tuple[str, Path]) -> None:
        guest, path = item
        with open(path, "rb") as handle:
            magic = handle.read(4)
        words: int | None = None  # the rewrite's count: set once the file is rewritten
        written = 0  # the words of ours the file's edits wrote
        edit_failed = False  # the file is not as its edits say: it is not signed again
        message: str | None = None  # why the file is in ``failed``
        if magic in _MACHO_MAGICS:
            mode = stat.S_IMODE(path.stat().st_mode)
            if not mode & stat.S_IWUSR:
                # Apple ships some programs 0555; the rewrite and the signature write in place.
                os.chmod(path, mode | stat.S_IWUSR)
            try:
                try:
                    words = rewrite(path)
                except NoArm64eSlice:
                    if edits and guest in edits:
                        message = "no arm64e slice to edit"
                except (ValueError, OSError) as error:  # MachOError is a ValueError
                    message = str(error)
                else:
                    if edits and guest in edits:
                        try:
                            written = apply_edits(guest, path, edits[guest])
                        except CodeEditError as error:
                            message = str(error)
                            edit_failed = True
                    if message is None:
                        message = sign_error(path)
            finally:
                os.chmod(path, mode)
        with lock:
            forget(guest)
            if written:
                edited[guest] = written
            if message is not None:
                failed[guest] = message
                if words is not None and not edit_failed:
                    unsigned[guest] = words  # rewritten, and not signed
            elif words is not None:
                rewritten[guest] = words
                signed.append(guest)
            else:
                untouched.append(guest)

    def run_group(items: list[tuple[str, Path]]) -> None:
        for item in items:
            one(item)

    def resign(guest: str, path: Path) -> None:
        mode = stat.S_IMODE(path.stat().st_mode)
        if not mode & stat.S_IWUSR:
            os.chmod(path, mode | stat.S_IWUSR)
        try:
            error = sign_error(path)
        finally:
            os.chmod(path, mode)
        if error is None:
            failed.pop(guest)
            rewritten[guest] = unsigned.pop(guest)
            signed.append(guest)
        else:
            failed[guest] = error

    groups = _groups(files)
    for wave in _waves(groups):
        with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
            list(pool.map(run_group, wave))
    for _ in range(SIGN_RETRIES):
        left = [item for _, items in groups for item in items if item[0] in unsigned]
        if not left:
            break
        for guest, path in left:
            resign(guest, path)
    return rewritten, signed, untouched, failed, sorted(unsigned), edited


def apply_overlay(
    mount: Path,
    sources: Sequence[Path],
    paths: Sequence[str],
    *,
    rewrite: Callable[[Path], int] = rewrite_file,
    sign: Callable[[Path], object] = codesign_adhoc,
    jobs: int = 1,
    skip_missing: bool = False,
    apple_signed: Sequence[str] = (),
    code_edits: Sequence[WordEdit] = (),
) -> OverlayReport:
    """Copy ``paths`` from ``sources`` into ``mount``, rewriting and signing the Mach-O files.

    ``paths`` are guest absolute paths (``/usr/libexec/tzinit``,
    ``/System/Library/CoreServices/Setup Assistant.app``).  For each path the
    first source directory that contains it wins (``SOURCE + path``); a path in
    none of them raises :class:`OverlayError`, unless ``skip_missing``, when it
    is listed in the report's ``missing``.  A regular file is copied with its
    mode and mtime kept, an existing file replaced; a symlink is copied as a
    symlink; a directory is copied recursively (symlinks kept, device nodes
    ignored), merging into an existing directory.  Every regular file copied
    that is a Mach-O goes through ``rewrite`` then ``sign``, in the order of
    :func:`_groups`; a file that is not a Mach-O, or a Mach-O with no arm64e
    slice, is copied and counted as ``untouched``.  A ``ValueError``/
    ``MachOError`` from ``rewrite`` for one file does not stop the other
    files: it is recorded in ``failed`` with the message and left as copied,
    like a file whose sign failed, which is then in ``unsigned`` too: what
    ``overlay_image`` refuses to keep.  A nested bundle without code is not
    copied: it is in ``dropped``.

    ``apple_signed`` names guest paths (a file, or a tree by a trailing ``/``)
    that another program vouches for with an ``anchor apple`` requirement: their
    files are copied as Apple signed them, neither rewritten nor signed (the
    kernel emulates what a core without pointer authentication lacks), and are
    in the report's ``apple_signed``, not in ``untouched``.  An entry under
    which no file was copied is an :class:`OverlayError``.

    ``code_edits`` (:func:`tools.rootimage.codeedit.parse_edits`) are written in the files they
    name, after the rewrite and before the signature, and counted in the report's ``edited``.  An
    edit of a file kept as Apple signed it, or of a path no file was copied to, is an
    :class:`OverlayError``.
    """
    files: list[tuple[str, Path]] = []
    missing: list[str] = []
    dropped: list[str] = []
    for guest in paths:
        source = _find(sources, guest)
        if source is None:
            if not skip_missing:
                roots = ", ".join(str(root) for root in sources)
                raise OverlayError(f"{guest}: in none of the source roots ({roots})")
            missing.append(guest)
            continue
        dest = mount / _relative(guest)
        _copy_entry(source, dest, guest, files, dropped)
    if apple_signed:
        copied = [guest for guest, _ in files]
        for kept in apple_signed:
            if not any(_is_apple_signed(guest, (kept,)) for guest in copied):
                raise OverlayError(f"apple-signed: {kept}: no file was copied under it")
    kept = {guest for guest, _ in files if _is_apple_signed(guest, apple_signed)}
    edits: dict[str, list[WordEdit]] = {}
    for edit in code_edits:
        edits.setdefault(edit.guest, []).append(edit)
    for guest in edits:
        if _is_apple_signed(guest, apple_signed):
            raise OverlayError(f"code edit: {guest}: a file kept as Apple signed it is not edited")
    rewritten, signed, untouched, failed, unsigned, edited = _process(
        [item for item in files if item[0] not in kept],
        rewrite,
        sign,
        jobs,
        {guest: tuple(words) for guest, words in edits.items()},
    )
    for guest in edits:
        if guest not in rewritten and guest not in failed:
            raise OverlayError(f"code edit: {guest}: no file was copied there, nothing was edited")
    return OverlayReport(
        copied=sorted(guest for guest, _ in files),
        rewritten=dict(sorted(rewritten.items())),
        edited=dict(sorted(edited.items())),
        signed=sorted(signed),
        untouched=sorted(untouched),
        missing=sorted(missing),
        failed=dict(sorted(failed.items())),
        dropped=sorted(dropped),
        unsigned=unsigned,
        apple_signed=sorted(kept),
    )


def overlay_image(
    source_image: Path,
    out: Path,
    sources: Sequence[Path],
    paths: Sequence[str],
    *,
    neutralise: bool = False,
    rewrite: Callable[[Path], int] | None = None,
    sign: Callable[[Path], object] | None = None,
    jobs: int = DEFAULT_JOBS,
    skip_missing: bool = False,
    size: str | None = None,
    mkdir: Sequence[str] = (),
    apple_signed: Sequence[str] = (),
    code_edits: Sequence[WordEdit] = (),
) -> OverlayReport:
    """Write ``out``: a copy of ``source_image`` with ``paths`` overlaid from ``sources``.

    Follows :func:`tools.rootimage.neutralise_image.neutralise_image` step for
    step: ``out`` is never an existing name, the source is cloned (``cp -c``),
    attached, mounted read-write, the overlay is applied, and the copy is
    unmounted and detached; a half-written ``out`` is removed on failure and
    the junk directories are removed.  With ``neutralise`` the
    EndpointSecurity boot task of the copy's ``/sbin/launchd`` is neutralised
    and the marker written, exactly as ``neutralise_image`` does (ADR 0015).
    With ``size`` (an ``hdiutil`` size such as ``6g``) the copy is a new, larger
    volume the source's files are copied into, for an overlay that does not fit
    the source's own free space.  A file in the report's ``failed`` -- not
    rewritten, or rewritten and not signed -- prints the report and raises
    :class:`OverlayError`, so ``out`` is removed: an image is kept only whole.
    Otherwise prints the report's lines, and the NEUTRALISED line when
    neutralised; returns the report.  ``apple_signed`` and ``code_edits`` go to
    :func:`apply_overlay`.
    """
    if rewrite is None:
        rewrite = rewrite_file
    if sign is None:
        sign = codesign_adhoc
    roots = [Path(source) for source in sources]
    for root in roots:
        if not root.is_dir():
            raise BuildError(f"{root}: not a source root")
    with _cloned_mount(
        source_image,
        out,
        run=_run,
        attach=attach,
        quiet=subprocess.run,
        prefix="dtv-overlay.",
        size=size,
    ) as mount:
        report = apply_overlay(
            mount,
            roots,
            paths,
            rewrite=rewrite,
            sign=sign,
            jobs=jobs,
            skip_missing=skip_missing,
            apple_signed=apple_signed,
            code_edits=code_edits,
        )
        if report.failed:
            print("\n".join(report.lines()))
            raise OverlayError(report.failure(out))
        made = make_directories(mount, mkdir)
        if made:
            print(f"overlay: {len(made)} directorie(s) made")
        count = _neutralise_on_mount(mount, apply_to_launchd) if neutralise else 0
        print("\n".join(report.lines()))
        if neutralise:
            print(
                f"NEUTRALISED: EndpointSecurity boot task (ADR 0015): RequireSuccess=false "
                f"in {out} ({count} slice(s))"
            )
    return report


def make_directories(mount: Path, guests: Sequence[str]) -> list[str]:
    """Create the guest directories ``guests`` (with their parents) inside ``mount``.

    What the data volume of a macOS install holds before anything runs there (``/private/var/db``
    and the like) is not in Apple's OS volume; a program that expects it fails with ENOENT.  Each
    path is absolute in the guest; an existing directory is left alone; a path that exists as
    something else is an :class:`OverlayError`.  Returns the paths created.
    """
    created: list[str] = []
    for guest in guests:
        if not guest.startswith("/"):
            raise OverlayError(f"{guest}: a guest path is absolute")
        target = mount / guest.lstrip("/")
        if target.is_dir() and not target.is_symlink():
            continue
        if target.exists() or target.is_symlink():
            raise OverlayError(f"{guest}: exists and is not a directory")
        target.mkdir(parents=True, mode=0o755)
        created.append(guest)
    return created


def parse_paths_file(path: Path) -> list[str]:
    """Read guest paths from ``path``: one per line; blank lines and ``#`` lines ignored."""
    guests: list[str] = []
    for line in path.read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            guests.append(line)
    return guests


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.overlay",
        description="Add programs of Apple's OS to a copy of a root image, rewritten and signed.",
    )
    parser.add_argument("--image", type=Path, required=True, help="the root image to copy")
    parser.add_argument("--out", type=Path, required=True, help="the image to write (new name)")
    parser.add_argument(
        "--source",
        type=Path,
        action="append",
        required=True,
        help="a read-only root of Apple's OS tree, searched in order (repeatable)",
    )
    parser.add_argument(
        "--path", action="append", default=[], help="a guest absolute path to copy (repeatable)"
    )
    parser.add_argument(
        "--paths-file", type=Path, default=None, help="a file of guest paths, one per line"
    )
    parser.add_argument(
        "--apple-signed",
        type=Path,
        default=None,
        help="a file of guest paths, one per line like --paths-file (a trailing / names a tree), "
        "copied as Apple signed them, neither rewritten nor signed: programs another one vouches "
        "for with an `anchor apple` requirement keep Apple's signature",
    )
    parser.add_argument(
        "--code-edits",
        type=Path,
        action="append",
        default=[],
        help="a file of code edits of ours (tools.rootimage.codeedit: a guest path, an offset and "
        "two words per line; repeatable), written in the arm64e slice after the rewrite and before "
        "the signature",
    )
    parser.add_argument(
        "--neutralise-endpointsecurity",
        action="store_true",
        help="also neutralise the EndpointSecurity boot task in the copy (ADR 0015); default off",
    )
    parser.add_argument(
        "--skip-missing", action="store_true", help="list missing paths instead of failing"
    )
    parser.add_argument(
        "--jobs", type=int, default=DEFAULT_JOBS, help=f"worker threads (default {DEFAULT_JOBS})"
    )
    parser.add_argument(
        "--mkdir",
        action="append",
        default=[],
        help="a guest directory to create, with its parents (repeatable): what a data volume "
        "holds before anything runs, such as /private/var/db/timezone",
    )
    parser.add_argument(
        "--mkdir-file",
        type=Path,
        default=None,
        help="a file of guest directories to create, one per line, read like --paths-file and "
        "added to --mkdir: a list of thousands does not fit a command line",
    )
    parser.add_argument(
        "--size",
        default=None,
        help="make the copy a new volume of this size (hdiutil syntax, e.g. 6g) when the "
        "overlay does not fit the source's free space",
    )
    args = parser.parse_args(argv)
    paths = list(args.path)
    if args.paths_file is not None:
        try:
            paths.extend(parse_paths_file(args.paths_file))
        except OSError as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
    if not paths:
        parser.error("no guest path given (--path or --paths-file)")
    apple_signed: list[str] = []
    if args.apple_signed is not None:
        try:
            apple_signed = parse_paths_file(args.apple_signed)
        except OSError as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
    mkdir = list(args.mkdir)
    if args.mkdir_file is not None:
        try:
            mkdir.extend(parse_paths_file(args.mkdir_file))
        except OSError as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
    code_edits: list[WordEdit] = []
    for file in args.code_edits:
        try:
            for words in parse_edits(file).values():
                code_edits.extend(words)
        except (OSError, CodeEditError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")
    try:
        overlay_image(
            args.image,
            args.out,
            args.source,
            paths,
            neutralise=args.neutralise_endpointsecurity,
            jobs=args.jobs,
            skip_missing=args.skip_missing,
            size=args.size,
            mkdir=mkdir,
            apple_signed=apple_signed,
            code_edits=code_edits,
        )
    except (BuildError, OverlayError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
