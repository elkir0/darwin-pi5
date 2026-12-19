"""The guest paths a macOS root must carry for its launchd services.

``scripts/mkroot-macos.sh --paths FILE`` copies, rewrites and signs the guest
paths FILE lists into an HFS+ root image (:mod:`tools.rootimage.overlay`), so
the list holds files and symlinks and the directories go to ``--dirs``.  This
module writes that list for a set of launchd plists: it reads a mounted,
read-only macOS system volume and lists every path a bootable root needs for
the services it is given -- each launchd plist, the program the plist runs,
the whole bundle that program lives in, the symlinks on the way, and the files
named explicitly.

    python -m tools.rootimage.closure --os /Volumes/System \
        --seed-dir /System/Library/LaunchDaemons \
        --seed-plist /Library/LaunchDaemons/com.example.x.plist \
        --include-file extra-paths.txt --exclude /System/Library/PrivateFrameworks \
        --out paths.txt --dirs-out dirs.txt --missing-out missing.tsv \
        --unreadable-out unreadable.txt --json

With ``--cache DIR`` (a dyld shared cache directory), every Mach-O file the
closure lists is also parsed for its dylib load commands, and a dependency the
cache does not hold is followed on the volume, to a fixed point; the ones
neither in the cache nor on the volume go to ``--missing-dylibs-out``:

    python -m tools.rootimage.closure --os /Volumes/System \
        --seed-dir /System/Library/LaunchDaemons --cache /Volumes/Preboot/Cryptexes/OS \
        --out paths.txt --dirs-out dirs.txt --missing-dylibs-out missing-dylibs.tsv --json

macOS 27 splits the guest's files between the OS volume and the SystemOS
cryptex, mounted apart but seen merged at ``/``; ``--also-root DIR`` (repeatable)
adds such a second (third, ...) root: every guest path is looked up in ``--os``
first, then in each ``--also-root`` in order, and the first root where the path
exists wins.  Output paths stay guest paths.

A framework whose code the cache holds leaves no file in the closure, and
nothing else lists its directory; but a daemon or an agent asks NSBundle for
it at run time (``bundleWithIdentifier:``, a nib, a loctable, an asset catalog)
and fails without its ``Resources``.  With ``--cache`` and
``--linked-framework-trees MIB``, the whole directory of every framework under
``/System/Library/Frameworks`` and ``/System/Library/PrivateFrameworks`` that a
listed Mach-O links is listed too, when the directory is on the volume and its
files take at most MIB MiB; ``--framework-trees-out FILE`` writes
``BYTES<TAB>LISTED|TOO_LARGE<TAB>PATH`` for each.

The tool reads only; it writes the output text files and nothing else.  No
Apple byte is stored in this repository: the volume is an input, and the tests
build synthetic trees.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import os
import plistlib
import posixpath
import stat
import struct
import sys
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path

from tools.pacstrip.cache import CacheError, DyldCache
from tools.pacstrip.rewrite import (
    FAT_MAGIC,
    FAT_MAGIC_64,
    MH_MAGIC_64,
    _fat_slices,
)

# The directory names a bundle is recognized by: the innermost directory on a
# program's path whose name ends in one of these holds the whole tree.
DEFAULT_BUNDLE_SUFFIXES = (
    ".app",
    ".xpc",
    ".bundle",
    ".plugin",
    ".appex",
    ".framework",
    ".systemextension",
)

# A bare program name (no slash) is looked up in these guest directories, in order.
PROGRAM_SEARCH_DIRS = ("/usr/libexec", "/usr/sbin", "/usr/bin", "/sbin", "/bin")

# How many symlinks one path may chain before the chain is left unfollowed.
MAX_LINK_DEPTH = 32

# Mach-O load commands that name a dylib dependency, and LC_RPATH.  The dylib
# commands all share the dylib_command layout: the install name is the C string
# at the command's name offset (byte 8 of the command).
LC_LOAD_DYLIB = 0x0C
LC_LOAD_WEAK_DYLIB = 0x80000018  # 0x18 | LC_REQ_DYLD
LC_REEXPORT_DYLIB = 0x8000001F
LC_LAZY_LOAD_DYLIB = 0x20
LC_LOAD_UPWARD_DYLIB = 0x80000023
LC_RPATH = 0x8000001C
DYLIB_LOAD_COMMANDS = frozenset(
    (
        LC_LOAD_DYLIB,
        LC_LOAD_WEAK_DYLIB,
        LC_REEXPORT_DYLIB,
        LC_LAZY_LOAD_DYLIB,
        LC_LOAD_UPWARD_DYLIB,
    )
)
# The labels _fat_slices gives the slices whose cputype is ARM64: plain arm64
# and arm64e (and the other capability-flagged arm64 subtypes).
ARM64_SLICE_LABELS = frozenset(("arm64", "arm64e"))


def is_macho(data: bytes) -> bool:
    """Whether ``data`` starts with a thin 64-bit or a fat Mach-O magic."""
    if len(data) < 4:
        return False
    if struct.unpack_from("<I", data, 0)[0] == MH_MAGIC_64:
        return True
    return struct.unpack_from(">I", data, 0)[0] in (FAT_MAGIC, FAT_MAGIC_64)


def _c_string(data: bytes, start: int, end: int) -> str:
    return data[start:end].split(b"\0")[0].decode("latin-1")


def _thin_commands(data: bytes, offset: int, size: int) -> tuple[list[str], list[str]]:
    """(dylib install names, rpaths) of one thin arm64 slice; best effort."""
    deps: list[str] = []
    rpaths: list[str] = []
    if size < 32 or offset + 32 > len(data):
        return deps, rpaths
    magic, _cputype, _cpusubtype, _filetype, ncmds, sizeofcmds = struct.unpack_from(
        "<6I", data, offset
    )
    if magic != MH_MAGIC_64:
        return deps, rpaths
    pos = offset + 32
    end = min(offset + 32 + sizeofcmds, offset + size, len(data))
    for _ in range(ncmds):
        if pos + 8 > end:
            break
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmdsize < 8 or pos + cmdsize > end:
            break
        if cmd in DYLIB_LOAD_COMMANDS or cmd == LC_RPATH:
            (name_offset,) = struct.unpack_from("<I", data, pos + 8)
            if 8 <= name_offset < cmdsize:
                text = _c_string(data, pos + name_offset, pos + cmdsize)
                if cmd == LC_RPATH:
                    rpaths.append(text)
                else:
                    deps.append(text)
        pos += cmdsize
    return deps, rpaths


def macho_dylib_commands(data: bytes) -> tuple[list[str], list[str]]:
    """(dylib install names, rpaths) over every arm64 slice of a Mach-O image.

    A fat file contributes the union of its arm64 and arm64e slices; a file
    whose load commands do not parse contributes what parsed before the damage.
    """
    if len(data) < 8:
        return [], []
    if struct.unpack_from("<I", data, 0)[0] == MH_MAGIC_64:
        return _thin_commands(data, 0, len(data))
    if struct.unpack_from(">I", data, 0)[0] in (FAT_MAGIC, FAT_MAGIC_64):
        deps: list[str] = []
        rpaths: list[str] = []
        try:
            slices = _fat_slices(data)
        except (struct.error, ValueError):
            return [], []
        for label, offset, size in slices:
            if label not in ARM64_SLICE_LABELS:
                continue
            slice_deps, slice_rpaths = _thin_commands(data, offset, size)
            deps.extend(slice_deps)
            rpaths.extend(slice_rpaths)
        return deps, rpaths
    return [], []


def dependency_candidates(dep: str, dependent: str, rpaths: Sequence[str]) -> list[str]:
    """The guest paths a dylib install name may mean, in order; empty when unresolvable.

    ``@loader_path`` and ``@executable_path`` both mean the directory of the
    dependent file for this tool.  ``@rpath`` expands against every rpath of
    the dependent, in order.
    """
    base = posixpath.dirname(dependent)
    if dep.startswith("/"):
        return [posixpath.normpath(dep)]
    for prefix in ("@loader_path/", "@executable_path/"):
        if dep.startswith(prefix):
            return [posixpath.normpath(f"{base}/{dep[len(prefix) :]}")]
    if dep.startswith("@rpath/"):
        rest = dep[len("@rpath/") :]
        candidates = []
        for rpath in rpaths:
            for prefix in ("@loader_path/", "@executable_path/"):
                if rpath.startswith(prefix):
                    rpath = f"{base}/{rpath[len(prefix) :]}"
                    break
            if not rpath.startswith("/"):
                continue  # a relative rpath resolves against nothing here
            candidates.append(posixpath.normpath(f"{rpath}/{rest}"))
        return candidates
    return []


class ClosureError(Exception):
    """A guest path is not a guest absolute path, or a named input does not exist."""


def normalize_guest(guest: str) -> str:
    """The guest path normalized; anything that is not a guest absolute path is refused."""
    if not guest.startswith("/") or ".." in guest.split("/"):
        raise ClosureError(f"{guest}: not a guest absolute path")
    return posixpath.normpath(guest)


FRAMEWORK_DIRS = ("/System/Library/Frameworks/", "/System/Library/PrivateFrameworks/")


def framework_root(guest: str) -> str | None:
    """The directory of the framework a guest path is in, None for any other path.

    ``/System/Library/PrivateFrameworks/Kits.framework/Versions/A/Kits`` and its
    sub-frameworks all give ``/System/Library/PrivateFrameworks/Kits.framework``:
    a sub-framework comes with the tree of the one that holds it.
    """
    for prefix in FRAMEWORK_DIRS:
        if guest.startswith(prefix):
            parts = guest[len(prefix) :].split("/", 1)
            if parts[0].endswith(".framework"):
                return prefix + parts[0]
    return None


@dataclass
class ClosureReport:
    """What one closure run found: sorted lists, and the counts by kind."""

    paths: list[str]  # files and symlinks, guest absolute paths
    dirs: list[str]  # bundle/include-tree directories with no listed file under them
    missing: list[str]  # "LABEL<TAB>PROGRAM" for programs not on the volume
    missing_dylibs: list[str]  # "DEPENDENT<TAB>DEPENDENCY" for dylibs neither cached nor on disk
    unreadable: list[str]  # guest paths a plain user cannot read or traverse
    unparsable: list[str]  # seed plists that are listed but do not parse
    not_found: list[str]  # include-file lines for paths not on the volume
    counts: dict[str, int]
    framework_trees: list[str] = field(default_factory=list)  # BYTES<TAB>LISTED|TOO_LARGE<TAB>ROOT


@dataclass
class Closure:
    """One run over one mounted volume: the accumulating state."""

    root: Path
    excludes: list[str]
    also_roots: tuple[Path, ...] = ()  # further guest roots, tried after root, in order
    suffixes: tuple[str, ...] = DEFAULT_BUNDLE_SUFFIXES
    paths: set[str] = field(default_factory=set)
    tree_dirs: set[str] = field(default_factory=set)  # bundle/include-tree directories
    plist_paths: set[str] = field(default_factory=set)
    bundle_paths: set[str] = field(default_factory=set)
    include_paths: set[str] = field(default_factory=set)
    seen_plists: set[str] = field(default_factory=set)
    seen_programs: set[str] = field(default_factory=set)
    seen_bundles: set[str] = field(default_factory=set)
    missing: set[str] = field(default_factory=set)
    missing_dylibs: set[str] = field(default_factory=set)
    dylib_paths: set[str] = field(default_factory=set)  # files and links added by the dylib rule
    framework_paths: set[str] = field(default_factory=set)  # files of --linked-framework-trees
    # the framework roots the listed Mach-Os link, each with the number of them
    cache_frameworks: dict[str, int] = field(default_factory=dict)
    unreadable: set[str] = field(default_factory=set)
    unparsable: list[str] = field(default_factory=list)
    not_found: list[str] = field(default_factory=list)

    def host(self, guest: str) -> Path:
        """The host path of a guest path: the first root where it exists, else ROOT + guest.

        With no ``also_roots`` this is exactly ROOT + guest.
        """
        parts = guest.lstrip("/").split("/")
        for root in (self.root, *self.also_roots):
            candidate = root.joinpath(*parts)
            if os.path.lexists(candidate):
                return candidate
        return self.root.joinpath(*parts)

    def excluded(self, guest: str) -> bool:
        """Whether a guest path is one of the --exclude prefixes or under one."""
        path = guest.rstrip("/")
        for prefix in self.excludes:
            if prefix != "/" and (path == prefix or path.startswith(prefix + "/")):
                return True
        return False

    def resolve(self, guest: str, limit: int = MAX_LINK_DEPTH) -> tuple[list[str], str | None]:
        """Follow the symlinks of ``guest`` inside the roots, component by component.

        Returns the symlink guest paths met on the way (the leaf included, when it
        is a link) and the final guest path -- or None when a link points outside
        the roots or the depth limit is hit, so nothing outside the roots is ever
        followed.  A relative and an absolute link target both mean a path inside
        the guest; each component is looked up in every root, --os first, so a
        link on one root may point at a file only another root holds.
        """
        links: list[str] = []
        pending = guest.lstrip("/").split("/")
        resolved: list[str] = []
        depth = 0
        while pending:
            component = pending.pop(0)
            if component in ("", "."):
                continue
            if component == "..":
                if resolved:
                    resolved.pop()
                else:
                    return links, None  # the link points outside the root
                continue
            resolved.append(component)
            host = self.host("/" + "/".join(resolved))
            if not os.path.islink(host):
                continue
            if depth >= limit:
                return links, None  # too deep: the link is listed, not followed
            depth += 1
            links.append("/" + "/".join(resolved))
            target = os.readlink(host)
            resolved.pop()
            parts = [part for part in target.split("/") if part != ""]
            if target.startswith("/"):
                resolved.clear()  # an absolute target is a guest path
            pending = parts + pending
        return links, ("/" + "/".join(resolved)) if resolved else "/"

    def _add_file(self, guest: str, bucket: set[str] | None) -> bool:
        """List one existing file or symlink; an unreadable regular file goes to unreadable.

        Symlinks are always listable.  Returns whether the path was listed.
        """
        if self.excluded(guest):
            return False
        host = self.host(guest)
        if not os.path.lexists(host):
            return False
        if os.path.islink(host):
            self.paths.add(guest)
            if bucket is not None:
                bucket.add(guest)
            return True
        if stat.S_ISREG(os.lstat(host).st_mode):
            if os.access(host, os.R_OK):
                self.paths.add(guest)
                if bucket is not None:
                    bucket.add(guest)
                return True
            self.unreadable.add(guest)
        return False

    def walk_tree(self, guest_dir: str, bucket: set[str]) -> None:
        """List every file and symlink under ``guest_dir``, following symlinked directories.

        Every directory walked is remembered in ``tree_dirs`` (for ``--dirs-out``);
        a directory that cannot be traversed goes to ``unreadable`` with nothing
        under it.
        """
        stack = [guest_dir]
        visited: set[str] = set()
        while stack:
            directory = stack.pop()
            if self.excluded(directory):
                continue
            links, final = self.resolve(directory)
            for link in links:
                if not self.excluded(link):
                    self.paths.add(link)
                    bucket.add(link)
            if final is None:
                continue
            host = self.host(final)
            real = os.path.realpath(host)
            if real in visited:
                continue
            visited.add(real)
            if not os.path.isdir(host):
                self._add_file(final, bucket)
                continue
            if not os.access(host, os.R_OK | os.X_OK):
                self.unreadable.add(final)
                continue
            self.tree_dirs.add(final)
            try:
                with os.scandir(host) as scan:
                    entries = sorted(scan, key=lambda entry: entry.name)
            except OSError:
                self.unreadable.add(final)
                continue
            for entry in entries:
                guest = f"{final}/{entry.name}"
                if self.excluded(guest):
                    continue
                if entry.is_symlink():
                    link_paths, link_final = self.resolve(guest)
                    for link in link_paths:
                        if not self.excluded(link):
                            self.paths.add(link)
                            bucket.add(link)
                    if link_final is not None:
                        target_host = self.host(link_final)
                        if os.path.isdir(target_host) and not os.path.islink(target_host):
                            stack.append(link_final)
                        else:
                            self._add_file(link_final, bucket)
                elif entry.is_dir(follow_symlinks=False):
                    stack.append(guest)
                elif entry.is_file(follow_symlinks=False):
                    self._add_file(guest, bucket)
                # anything else (device node, fifo, socket) is ignored

    def add_path(self, guest: str, bucket: set[str]) -> None:
        """List one guest path: a file or symlink as itself, a directory as its whole tree."""
        guest = normalize_guest(guest)
        if self.excluded(guest):
            return
        if not os.path.lexists(self.host(guest)):
            self.not_found.append(guest)
            return
        links, final = self.resolve(guest)
        for link in links:
            if not self.excluded(link):
                self.paths.add(link)
                bucket.add(link)
        if final is None:
            return
        host = self.host(final)
        if os.path.isdir(host) and not os.path.islink(host):
            self.walk_tree(final, bucket)
        else:
            self._add_file(final, bucket)

    def tree_bytes(self, guest_dir: str) -> int:
        """The bytes the regular files under ``guest_dir`` take, walked as ``walk_tree`` walks.

        Symlinked directories are followed and a file reached twice (through a
        ``Current`` link beside its version) counts once.
        """
        total = 0
        seen: set[str] = set()
        stack = [guest_dir]
        while stack:
            directory = stack.pop()
            if self.excluded(directory):
                continue
            _links, final = self.resolve(directory)
            if final is None:
                continue
            host = self.host(final)
            real = os.path.realpath(host)
            if real in seen:
                continue
            seen.add(real)
            try:
                mode = os.lstat(host).st_mode
            except OSError:
                continue
            if stat.S_ISREG(mode):
                total += os.lstat(host).st_size
            elif stat.S_ISDIR(mode) and os.access(host, os.R_OK | os.X_OK):
                with os.scandir(host) as scan:
                    stack.extend(f"{final}/{entry.name}" for entry in scan)
        return total

    def add_linked_framework_trees(self, limit: int) -> list[tuple[int, bool, str]]:
        """List the directory of every linked cached framework that takes at most ``limit`` bytes.

        Returns (bytes, listed, root) for each framework of ``cache_frameworks``
        whose directory is on the volume, sorted by root.
        """
        measured: list[tuple[int, bool, str]] = []
        for root in sorted(self.cache_frameworks):
            if self.excluded(root) or not os.path.isdir(self.host(root)):
                continue
            size = self.tree_bytes(root)
            listed = size <= limit
            if listed:
                self.add_path(root, self.framework_paths)
            measured.append((size, listed, root))
        return measured

    def find_bundle(self, guest: str) -> str | None:
        """The innermost directory on ``guest``'s path whose name is a bundle name."""
        parts = guest.lstrip("/").split("/")
        found = None
        for index in range(1, len(parts)):
            if any(parts[index].endswith(suffix) for suffix in self.suffixes):
                found = "/" + "/".join(parts[: index + 1])
        return found

    def find_framework(self, bundle: str) -> str | None:
        """The innermost ``.framework`` directory above ``bundle``, if any."""
        if ".framework" not in self.suffixes:
            return None
        parts = bundle.lstrip("/").split("/")
        found = None
        for index in range(1, len(parts)):
            if parts[index - 1].endswith(".framework"):
                found = "/" + "/".join(parts[:index])
        return found

    def _program_of(self, plist: dict, plist_guest: str) -> str | None:
        """The program the plist runs: Program, ProgramArguments[0], or BundleProgram."""
        program = plist.get("Program")
        if isinstance(program, str) and program:
            return program
        arguments = plist.get("ProgramArguments")
        if (
            isinstance(arguments, list)
            and arguments
            and isinstance(arguments[0], str)
            and arguments[0]
        ):
            return arguments[0]
        bundle_program = plist.get("BundleProgram")
        if isinstance(bundle_program, str) and bundle_program:
            if bundle_program.startswith("/"):
                return bundle_program
            base = self.find_bundle(plist_guest) or posixpath.dirname(plist_guest)
            return posixpath.normpath(f"{base}/{bundle_program}")
        return None

    def _program_guest(self, program: str, plist_guest: str) -> str | None:
        """The program as a guest path: absolute, relative to its bundle, or a bare name.

        A bare name is looked up in PROGRAM_SEARCH_DIRS, in order; None when no
        directory holds it.
        """
        if program.startswith("/"):
            return posixpath.normpath(program)
        if "/" in program:
            base = self.find_bundle(plist_guest) or posixpath.dirname(plist_guest)
            return posixpath.normpath(f"{base}/{program}")
        for directory in PROGRAM_SEARCH_DIRS:
            candidate = f"{directory}/{program}"
            if os.path.lexists(self.host(candidate)):
                return candidate
        return None

    def process_plist(self, guest: str) -> None:
        """List one launchd plist and everything its program needs."""
        guest = normalize_guest(guest)
        if self.excluded(guest) or guest in self.seen_plists:
            return
        self.seen_plists.add(guest)
        if not os.path.lexists(self.host(guest)):
            raise ClosureError(f"{guest}: no such file on the volume")
        links, final = self.resolve(guest)
        for link in links:
            if not self.excluded(link):
                self.paths.add(link)
        if final is None or not self._add_file(final, self.plist_paths):
            return
        try:
            plist = plistlib.loads(self.host(final).read_bytes())
        except Exception:  # any parse failure: the plist is listed, the program is unknown
            self.unparsable.append(guest)
            return
        if not isinstance(plist, dict):
            self.unparsable.append(guest)
            return
        label = plist.get("Label")
        if not isinstance(label, str) or not label:
            label = guest
        program = self._program_of(plist, guest)
        if program is None:
            return
        program_guest = self._program_guest(program, guest)
        if program_guest is None or not os.path.lexists(self.host(program_guest)):
            self.missing.add(f"{label}\t{program}")
            return
        self.seen_programs.add(program_guest)
        links, program_final = self.resolve(program_guest)
        for link in links:
            if not self.excluded(link):
                self.paths.add(link)
        if program_final is not None:
            self._add_file(program_final, None)
        bundle = self.find_bundle(program_guest)
        if program_final is not None:
            bundle = bundle or self.find_bundle(program_final)
        if bundle is None or bundle in self.seen_bundles:
            return
        self.seen_bundles.add(bundle)
        self.walk_tree(bundle, self.bundle_paths)
        framework = self.find_framework(bundle)
        if framework is not None:
            # the framework's Resources, resolved through Versions/Current; not the
            # rest of the framework
            self.add_path(f"{framework}/Resources", self.bundle_paths)

    def process_seed_dir(self, guest: str) -> None:
        """Every ``*.plist`` file directly in the guest directory is a launchd plist."""
        guest = normalize_guest(guest)
        if not os.path.lexists(self.host(guest)):
            raise ClosureError(f"{guest}: no such directory on the volume")
        links, final = self.resolve(guest)
        for link in links:
            if not self.excluded(link):
                self.paths.add(link)
        if final is None:
            raise ClosureError(f"{guest}: not a directory on the volume")
        host = self.host(final)
        if not os.path.isdir(host):
            raise ClosureError(f"{guest}: not a directory on the volume")
        if not os.access(host, os.R_OK | os.X_OK):
            self.unreadable.add(final)
            return
        try:
            with os.scandir(host) as scan:
                names = sorted(entry.name for entry in scan)
        except OSError:
            self.unreadable.add(final)
            return
        for name in names:
            if name.endswith(".plist"):
                self.process_plist(f"{final}/{name}")

    def follow_dylibs(self, cache_images: set[str]) -> None:
        """Follow the dylib dependencies the cache does not hold, to a fixed point.

        Every Mach-O file already listed is parsed for its dylib load commands
        (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB,
        LC_LOAD_UPWARD_DYLIB, LC_LAZY_LOAD_DYLIB).  A dependency that is an
        image of the cache is skipped; one that exists on the volume is listed
        with its symlink chain and parsed in turn; one that is neither goes to
        ``missing_dylibs`` as "DEPENDENT<TAB>DEPENDENCY".  Each file is parsed
        once, so cycles terminate.  An unreadable dependency is reported through
        ``unreadable`` and not parsed.
        """
        parsed: set[str] = set()
        pending = sorted(self.paths)
        index = 0
        while index < len(pending):
            guest = pending[index]
            index += 1
            _links, final = self.resolve(guest)
            if final is None or final in parsed:
                continue
            host = self.host(final)
            try:
                mode = os.lstat(host).st_mode
            except FileNotFoundError:
                continue  # a listed link whose target is on no root (/System/Cryptexes/App)
            if not stat.S_ISREG(mode) or not os.access(host, os.R_OK):
                continue
            parsed.add(final)
            with host.open("rb") as handle:
                head = handle.read(4)
                if not is_macho(head):
                    continue
                data = head + handle.read()
            deps, rpaths = macho_dylib_commands(data)
            for dep in dict.fromkeys(deps):
                candidates = dependency_candidates(dep, final, rpaths)
                cached = [candidate for candidate in candidates if candidate in cache_images]
                if cached:
                    for candidate in cached:
                        root = framework_root(candidate)
                        if root is not None:
                            self.cache_frameworks[root] = self.cache_frameworks.get(root, 0) + 1
                    continue  # the dyld shared cache holds this image
                target = next(
                    (
                        candidate
                        for candidate in candidates
                        if os.path.lexists(self.host(candidate))
                    ),
                    None,
                )
                if target is None:
                    self.missing_dylibs.add(f"{final}\t{candidates[0] if candidates else dep}")
                    continue
                links, dep_final = self.resolve(target)
                for link in links:
                    if not self.excluded(link):
                        self.paths.add(link)
                        self.dylib_paths.add(link)
                if dep_final is None:
                    continue
                if self._add_file(dep_final, self.dylib_paths) and dep_final not in parsed:
                    pending.append(dep_final)

    def apply_include_file(self, path: Path) -> None:
        """Apply one include file: plain paths, ``/``-suffixed trees, and globs."""
        for raw in path.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if "*" in line or "?" in line:
                for match in self.glob(line):
                    self.add_path(match, self.include_paths)
            else:
                try:
                    self.add_path(line.rstrip("/"), self.include_paths)
                except ClosureError:
                    self.not_found.append(line)

    def glob(self, pattern: str) -> list[str]:
        """The guest paths matching ``pattern``: fnmatch per component, ``**`` any depth."""
        parts = [part for part in pattern.split("/") if part not in ("", ".")]
        if any(part == ".." for part in parts):
            return []
        matches: set[str] = set()

        def walk(remaining: list[str], directory: str) -> None:
            if not remaining:
                matches.add(directory)
                return
            head, rest = remaining[0], remaining[1:]
            host = self.host(directory)
            try:
                names = sorted(os.listdir(host))
            except OSError:
                return
            for name in names:
                child = f"{directory}/{name}" if directory != "/" else f"/{name}"
                if self.excluded(child):
                    continue
                child_host = self.host(child)
                if head == "**":
                    if os.path.isdir(child_host) and not os.path.islink(child_host):
                        walk(remaining, child)
                    elif not rest:
                        matches.add(child)
                elif fnmatch.fnmatchcase(name, head):
                    if rest:
                        if os.path.isdir(child_host):
                            walk(rest, child)
                    else:
                        matches.add(child)
            if head == "**":
                walk(rest, directory)  # "**" matching zero directories

        walk(parts, "/")
        return sorted(matches)


def compute_closure(
    root: Path | str,
    *,
    seed_dirs: Sequence[str] = (),
    seed_plists: Sequence[str] = (),
    include_files: Sequence[Path | str] = (),
    excludes: Sequence[str] = (),
    suffixes: Sequence[str] = DEFAULT_BUNDLE_SUFFIXES,
    cache: Path | str | None = None,
    also_roots: Sequence[Path | str] = (),
    linked_framework_trees: int = 0,
) -> ClosureReport:
    """Run the closure over the volume mounted at ``root``; see the module docstring.

    With ``cache`` (a dyld shared cache directory), the Mach-O files the
    closure lists are also followed for the dylib dependencies the cache does
    not hold.  With ``also_roots``, every guest path is looked up in ``root``
    first, then in each of them in order; the first root where the path exists
    wins.  With ``linked_framework_trees`` (MiB, and a cache), the directory of
    each linked cached framework that takes at most that much is listed too.
    """
    volume = Path(root)
    if not volume.is_dir():
        raise ClosureError(f"{volume}: not a mounted volume directory")
    also = []
    for extra in also_roots:
        extra_volume = Path(extra)
        if not extra_volume.is_dir():
            raise ClosureError(f"{extra_volume}: not a mounted volume directory")
        also.append(extra_volume)
    cleaned = []
    for prefix in excludes:
        if not prefix.startswith("/"):
            raise ClosureError(f"{prefix}: not a guest absolute path")
        cleaned.append(posixpath.normpath(prefix).rstrip("/") or "/")
    cache_images: set[str] = set()
    if cache is not None:
        cache_dir = Path(cache)
        if not cache_dir.is_dir():
            raise ClosureError(f"{cache_dir}: not a dyld shared cache directory")
        try:
            cache_images = {
                posixpath.normpath(entry.path) for entry in DyldCache(cache_dir).images()
            }
        except (CacheError, OSError) as error:
            raise ClosureError(f"{cache_dir}: {error}") from error
    closure = Closure(
        root=volume, excludes=cleaned, also_roots=tuple(also), suffixes=tuple(suffixes)
    )
    for guest in seed_dirs:
        closure.process_seed_dir(guest)
    for guest in seed_plists:
        closure.process_plist(guest)
    for path in include_files:
        closure.apply_include_file(Path(path))
    if cache is not None:
        closure.follow_dylibs(cache_images)
    measured: list[tuple[int, bool, str]] = []
    if cache is not None and linked_framework_trees > 0:
        measured = closure.add_linked_framework_trees(linked_framework_trees << 20)
    paths = sorted(closure.paths)
    dirs = sorted(
        directory
        for directory in closure.tree_dirs
        if not any(path.startswith(directory + "/") for path in paths)
    )
    counts = {
        "plists": len(closure.plist_paths),
        "programs": len(closure.seen_programs),
        "bundles": len(closure.seen_bundles),
        "bundle_files": len(closure.bundle_paths),
        "symlinks": sum(1 for path in paths if os.path.islink(closure.host(path))),
        "includes": len(closure.include_paths),
        "missing": len(closure.missing),
        "unreadable": len(closure.unreadable),
    }
    if cache is not None:
        counts["dylibs"] = len(closure.dylib_paths)
        counts["missing_dylibs"] = len(closure.missing_dylibs)
    if linked_framework_trees > 0:
        counts["framework_trees"] = sum(1 for m in measured if m[1])
        counts["framework_trees_too_large"] = sum(1 for m in measured if not m[1])
        counts["framework_tree_files"] = len(closure.framework_paths)
    return ClosureReport(
        paths=paths,
        dirs=dirs,
        missing=sorted(closure.missing),
        missing_dylibs=sorted(closure.missing_dylibs),
        unreadable=sorted(closure.unreadable),
        unparsable=sorted(closure.unparsable),
        not_found=sorted(closure.not_found),
        counts=counts,
        framework_trees=[
            f"{size}\t{'LISTED' if listed else 'TOO_LARGE'}\t{root}"
            for size, listed, root in measured
        ],
    )


def write_lines(path: Path, lines: Sequence[str]) -> None:
    """Write ``lines`` to ``path``, one per line; an empty list is an empty file."""
    path.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.closure",
        description="List the guest paths a macOS root needs for its launchd services.",
    )
    parser.add_argument(
        "--os", type=Path, required=True, help="the mounted, read-only macOS system volume"
    )
    parser.add_argument(
        "--also-root",
        type=Path,
        action="append",
        default=[],
        metavar="DIR",
        help="another guest root (e.g. the SystemOS cryptex) merged at / after --os (repeatable)",
    )
    parser.add_argument(
        "--seed-dir",
        action="append",
        default=[],
        metavar="GUEST_DIR",
        help="a guest directory whose *.plist files are launchd plists (repeatable)",
    )
    parser.add_argument(
        "--seed-plist",
        action="append",
        default=[],
        metavar="GUEST_PATH",
        help="one launchd plist (repeatable)",
    )
    parser.add_argument(
        "--include-file",
        type=Path,
        action="append",
        default=[],
        help="a text file of guest paths to list too, one per line (repeatable)",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        metavar="PREFIX",
        help="a guest path prefix never listed (repeatable)",
    )
    parser.add_argument(
        "--out", type=Path, required=True, help="the file to write the sorted guest paths to"
    )
    parser.add_argument(
        "--dirs-out",
        type=Path,
        required=True,
        help="the file to write the empty bundle/include-tree directories to",
    )
    parser.add_argument(
        "--missing-out",
        type=Path,
        default=None,
        help="the file to write LABEL<TAB>PROGRAM to, for programs not on the volume",
    )
    parser.add_argument(
        "--unreadable-out",
        type=Path,
        default=None,
        help="the file to write the unreadable guest paths to, one per line",
    )
    parser.add_argument(
        "--cache",
        type=Path,
        default=None,
        metavar="DIR",
        help="a dyld shared cache directory; every listed Mach-O's dylib dependencies "
        "that the cache does not hold are followed on the volume",
    )
    parser.add_argument(
        "--missing-dylibs-out",
        type=Path,
        default=None,
        help="the file to write DEPENDENT<TAB>DEPENDENCY to, for dylib dependencies "
        "neither in --cache nor on the volume",
    )
    parser.add_argument(
        "--linked-framework-trees",
        type=int,
        default=0,
        metavar="MIB",
        help="with --cache: list the whole directory of every linked framework of /System/Library "
        "whose files take at most MIB MiB (default: none)",
    )
    parser.add_argument(
        "--framework-trees-out",
        type=Path,
        default=None,
        metavar="FILE",
        help="the file to write BYTES<TAB>LISTED|TOO_LARGE<TAB>PATH to, one line per linked "
        "framework",
    )
    parser.add_argument(
        "--bundle-suffix",
        action="append",
        default=None,
        metavar="SUFFIX",
        help="a bundle suffix, replacing the default (" + " ".join(DEFAULT_BUNDLE_SUFFIXES) + ")",
    )
    parser.add_argument(
        "--json", action="store_true", help="print the counts by kind as JSON on stdout"
    )
    args = parser.parse_args(argv)
    if not (args.seed_dir or args.seed_plist or args.include_file):
        parser.error("no seed given (--seed-dir, --seed-plist or --include-file)")
    if args.bundle_suffix:
        for suffix in args.bundle_suffix:
            if not suffix.startswith("."):
                parser.error(f"--bundle-suffix {suffix}: must start with '.'")
    suffixes = tuple(args.bundle_suffix) if args.bundle_suffix else DEFAULT_BUNDLE_SUFFIXES
    try:
        report = compute_closure(
            args.os,
            seed_dirs=args.seed_dir,
            seed_plists=args.seed_plist,
            include_files=args.include_file,
            excludes=args.exclude,
            suffixes=suffixes,
            cache=args.cache,
            also_roots=args.also_root,
            linked_framework_trees=max(0, args.linked_framework_trees),
        )
        write_lines(args.out, report.paths)
        write_lines(args.dirs_out, report.dirs)
        if args.framework_trees_out is not None:
            write_lines(args.framework_trees_out, report.framework_trees)
        if args.missing_out is not None:
            write_lines(args.missing_out, report.missing)
        if args.missing_dylibs_out is not None:
            write_lines(args.missing_dylibs_out, report.missing_dylibs)
        if args.unreadable_out is not None:
            write_lines(args.unreadable_out, report.unreadable)
    except (ClosureError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    for guest in report.unparsable:
        print(f"unparsable plist: {guest}", file=sys.stderr)
    for guest in report.not_found:
        print(f"not found on the volume: {guest}", file=sys.stderr)
    if args.json:
        print(json.dumps(report.counts, sort_keys=True))
    else:
        counts = report.counts
        line = (
            f"closure: {len(report.paths)} path(s), {len(report.dirs)} empty dir(s) -> {args.out}: "
            f"{counts['plists']} plist(s), {counts['programs']} program(s), "
            f"{counts['bundles']} bundle(s), {counts['bundle_files']} bundle file(s), "
            f"{counts['symlinks']} symlink(s), {counts['includes']} include(s), "
            f"{counts['missing']} missing, {counts['unreadable']} unreadable"
        )
        if "dylibs" in counts:
            line += f", {counts['dylibs']} dylib(s), {counts['missing_dylibs']} missing dylib(s)"
        print(line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
