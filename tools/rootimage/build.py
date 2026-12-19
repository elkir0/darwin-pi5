"""The recipe of the macOS bench's root image: a tree, plus one dyld shared cache.

The image is a case-sensitive HFS+ volume, attached without a partition map
(``hdiutil create -layout NONE``), holding a tree of Apple's userland and our
own few files, and ``/System/Library/dyld/dyld_shared_cache_*`` copied from the
cache directory given on the command line -- the rewritten cache, or a restored
one, but never a stale copy that happened to sit in the tree.

Why not ``tools/init/mkhfsroot.sh``: that one copies the tree as it is, which
is right for our own small root file system and wrong here, where the cache is
3.4 GB and must be copied once, from the state the run is about, not twice.

The image is written with a name no file has yet: the recipe never overwrites
an image, because an experiment whose control image was silently replaced
measures nothing (mission M2, erratum of 2026-12-10).  After writing, it reads
the six corecrypto code sections back out of the file it produced and prints
their SHA-256, so the digest in the log is the one the guest reads, not the one
the cache directory was believed to hold.

macOS only, as a plain user.  No Apple byte is stored in this repository: the
tree and the cache are inputs, outside the checkout.

With ``--neutralise-endpointsecurity`` (ADR 0015, default off — the one switch
that reverses it) the recipe also flips the ``RequireSuccess`` boolean of
launchd's ``EndpointSecurity`` boot task inside the image, and writes a marker
file saying so; ``tools.rootimage.neutralise`` is the step, and
``tools.rootimage.fingerprint`` reports what an image holds.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from pathlib import Path

from tools.pacstrip.cache import CacheError, cache_files
from tools.rootimage.fingerprint import core_crypto_sections, describe, fingerprints
from tools.rootimage.neutralise import NeutraliseError, apply_to_launchd

# The size of the M2 image, as hdiutil takes it; the volume holds 3.4 GB of cache
# and 40 MB of userland, and the guest's RAM disk is 3.5 GiB.
DEFAULT_SIZE = "3.7g"
DEFAULT_LABEL = "DTVROOT"

# ADR 0015: the one switch of the recipe.  When on, the EndpointSecurity boot
# task of the tree's /sbin/launchd is neutralised inside the image and a marker
# file in /private/etc says so; when off (the default) Apple's bytes stay.
MARKER_NAME = "dtv-endpointsecurity-neutralised"
MARKER_TEXT = (
    "EndpointSecurity boot task neutralised by tools.rootimage (ADR 0015): RequireSuccess=false\n"
)


class BuildError(Exception):
    """The image was not written, and nothing on disk was changed."""


def _run(command: list[str]) -> str:
    result = subprocess.run(command, check=False, capture_output=True, text=True)
    if result.returncode != 0:
        raise BuildError(f"{' '.join(command)}: exit {result.returncode}: {result.stderr.strip()}")
    return result.stdout


def skip_the_cache(tree: Path):
    """An ignore function for ``shutil.copytree``: the *directory* ``System/Library/dyld``.

    Not every entry named ``dyld``: ``/usr/lib/dyld`` is the dynamic linker, and
    an image built without it panics before init -- `load_init_program:
    attempting to load /sbin/launchd` then `unexpected SIGKILL of init with
    reason -- namespace 9 code 0x1` (OS_REASON_EXEC, EXEC_EXIT_REASON_BAD_MACHO),
    which is what the first run of this recipe did on 2026-12-10.
    """
    cache_directory = tree / "System" / "Library"

    def ignore(directory: str, names: list[str]) -> set[str]:
        if Path(directory) == cache_directory:
            return {name for name in names if name == "dyld"}
        return set()

    return ignore


def attach(image: Path) -> str:
    """Attach a raw volume image without mounting it, and return its device node."""
    output = _run(["diskutil", "image", "attach", "--noMount", str(image)])
    for line in output.splitlines():
        if line.startswith("/dev/"):
            return line.split()[0]
    raise BuildError(f"{image}: no device node in the attachment")


# Junk a mounted HFS+ volume of Apple's OS carries and the recipe drops.
_JUNK = (".fseventsd", ".Trashes", ".Spotlight-V100")


@contextmanager
def _cloned_mount(
    source: Path,
    out: Path,
    *,
    run: Callable[[list[str]], str],
    attach: Callable[[Path], str],
    quiet: Callable[..., subprocess.CompletedProcess],
    prefix: str,
    size: str | None = None,
) -> Iterator[Path]:
    """Clone ``source`` to a new ``out`` (``cp -c``) and yield its read-write mount point.

    The shared mount of the steps that edit an existing image in a copy of it
    (:mod:`tools.rootimage.neutralise_image`, :mod:`tools.rootimage.overlay`):
    ``out`` is never an existing name, the source stays what it was, the copy is
    attached, mounted read-write, and on success the junk directories are removed,
    the volume is unmounted and detached and ``out`` is kept.  On any error the
    half-written ``out`` is removed and the device detached.  ``run`` (checked),
    ``attach`` and ``quiet`` (cleanup) are the caller's macOS commands, passed in
    so a test fakes the ones of the module it is testing.
    """
    if out.exists():
        raise BuildError(f"{out}: exists already; this recipe never overwrites an image")
    if not source.is_file():
        raise BuildError(f"{source}: not an image")
    descriptor = os.open(out, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
    os.close(descriptor)
    out.unlink()
    work = Path(tempfile.mkdtemp(prefix=prefix))
    device = ""
    mounted = False
    try:
        mount = work / "mnt"
        mount.mkdir()
        if size is None:
            run(["cp", "-c", str(source), str(out)])
            device = attach(out)
            run(["diskutil", "mount", "-mountPoint", str(mount), device])
            mounted = True
        else:
            # A volume cannot grow in place (a raw image has no partition map to resize), so the
            # copy is a new, larger volume that the source's files are copied into.
            _grow_into(source, out, size, mount, work, run=run, attach=attach, quiet=quiet)
            device = attach(out)
            run(["diskutil", "mount", "-mountPoint", str(mount), device])
            mounted = True
        yield mount
        for junk in _JUNK:
            quiet(["rm", "-rf", str(mount / junk)], check=False)
        os.sync()
        run(["diskutil", "unmount", device])
        mounted = False
        run(["hdiutil", "detach", device, "-quiet"])
        device = ""
    except BaseException:
        if not mounted and not device:
            out.unlink(missing_ok=True)
        raise
    finally:
        if device:
            if mounted:
                quiet(["diskutil", "unmount", device], check=False, capture_output=True)
            quiet(["hdiutil", "detach", device, "-quiet"], check=False, capture_output=True)
            out.unlink(missing_ok=True)
        quiet(["rm", "-rf", str(work)], check=False)


def _grow_into(
    source: Path,
    out: Path,
    size: str,
    scratch: Path,
    work: Path,
    *,
    run: Callable[[list[str]], str],
    attach: Callable[[Path], str],
    quiet: Callable[..., subprocess.CompletedProcess],
) -> None:
    """Write ``out`` as a new case-sensitive HFS+ volume of ``size`` holding ``source``'s files.

    ``source`` is attached read-only and copied with ``ditto``; both devices are detached before
    this returns, and ``out`` is a bare volume image like the ones ``build`` writes.
    """
    image = work / "grown.dmg"
    run(
        [
            "hdiutil",
            "create",
            "-quiet",
            "-size",
            size,
            "-layout",
            "NONE",
            "-fs",
            "Case-sensitive Journaled HFS+",
            "-volname",
            DEFAULT_LABEL,
            "-o",
            str(image),
        ]
    )
    new_device = old_device = ""
    new_mount = work / "new"
    old_mount = work / "old"
    try:
        new_device = attach(image)
        new_mount.mkdir()
        run(["diskutil", "mount", "-mountPoint", str(new_mount), new_device])
        old_device = attach(source)
        old_mount.mkdir()
        run(["diskutil", "mount", "readOnly", "-mountPoint", str(old_mount), old_device])
        run(["ditto", str(old_mount), str(new_mount)])
        os.sync()
        run(["diskutil", "unmount", old_device])
        run(["diskutil", "unmount", new_device])
    finally:
        for device in (old_device, new_device):
            if device:
                quiet(["diskutil", "unmount", device], check=False, capture_output=True)
                quiet(["hdiutil", "detach", device, "-quiet"], check=False, capture_output=True)
    out.unlink(missing_ok=True)
    os.replace(image, out)


def _neutralise_on_mount(mount: Path, apply: Callable[[Path], int]) -> int:
    """Neutralise the EndpointSecurity boot task of ``mount``'s ``/sbin/launchd``, write the marker.

    The step :mod:`tools.rootimage.neutralise_image` runs on an existing image
    and :mod:`tools.rootimage.overlay` on a copy of one; ``apply`` is
    :func:`tools.rootimage.neutralise.apply_to_launchd`, passed in so a test
    fakes the one of the module it is testing.  Returns the slices edited.
    """
    launchd = mount / "sbin" / "launchd"
    if not launchd.is_file():
        raise BuildError(f"{launchd}: not in the image")
    try:
        count = apply(launchd)
    except NeutraliseError as error:
        raise BuildError(f"{launchd}: {error}") from error
    etc = mount / "private" / "etc"
    etc.mkdir(parents=True, exist_ok=True)
    (etc / MARKER_NAME).write_text(MARKER_TEXT)
    return count


def build(
    cache: Path,
    tree: Path,
    out: Path,
    size: str = DEFAULT_SIZE,
    label: str = DEFAULT_LABEL,
    neutralise_endpointsecurity: bool = False,
) -> Path:
    """Write ``out`` from ``tree`` and the cache in ``cache``; never overwrite.

    Returns the path written, ready for ``tools.rootimage.fingerprint``.
    With ``neutralise_endpointsecurity`` (ADR 0015, default off) the
    EndpointSecurity boot task of the copied ``/sbin/launchd`` is neutralised
    before unmounting, and a marker file records it in the image.
    """
    if out.exists():
        raise BuildError(f"{out}: exists already; this recipe never overwrites an image")
    if not tree.is_dir():
        raise BuildError(f"{tree}: not a directory")
    try:
        main, subs = cache_files(cache)
    except (CacheError, OSError) as error:
        raise BuildError(f"{cache}: {error}") from error

    work = Path(tempfile.mkdtemp(prefix="dtv-rootimage."))
    device = ""
    mounted = False
    try:
        image = work / "root.dmg"
        _run(
            [
                "hdiutil",
                "create",
                "-quiet",
                "-size",
                size,
                "-layout",
                "NONE",
                "-fs",
                "Case-sensitive Journaled HFS+",
                "-volname",
                label,
                "-o",
                str(image),
            ]
        )
        device = attach(image)
        mount = work / "mnt"
        mount.mkdir()
        _run(["diskutil", "mount", "-mountPoint", str(mount), device])
        mounted = True

        # The tree without its cache: that one comes from ``cache``, once.
        try:
            shutil.copytree(
                tree,
                mount,
                dirs_exist_ok=True,
                symlinks=True,
                ignore=skip_the_cache(tree),
            )
        except OSError as error:
            raise BuildError(f"{tree}: {error} (is --size {size} too small?)") from error
        dyld = mount / "System/Library/dyld"
        dyld.mkdir(parents=True, exist_ok=True)
        for source in (main, *subs):
            shutil.copyfile(source, dyld / source.name)

        for junk in (".fseventsd", ".Trashes", ".Spotlight-V100"):
            shutil.rmtree(mount / junk, ignore_errors=True)
        for apple_double in mount.rglob("._*"):
            apple_double.unlink()

        if neutralise_endpointsecurity:
            launchd = mount / "sbin" / "launchd"
            if not launchd.is_file():
                raise BuildError(
                    f"{launchd}: not in the tree; the EndpointSecurity boot task "
                    "cannot be neutralised"
                )
            try:
                count = apply_to_launchd(launchd)
            except NeutraliseError as error:
                raise BuildError(f"{launchd}: {error}") from error
            etc = mount / "private" / "etc"
            etc.mkdir(parents=True, exist_ok=True)
            (etc / MARKER_NAME).write_text(MARKER_TEXT)
            print(
                f"NEUTRALISED: EndpointSecurity boot task (ADR 0015): "
                f"RequireSuccess=false in {launchd} ({count} slice(s))"
            )
        else:
            print("endpointsecurity: required (as Apple ships it)")

        os.sync()
        _run(["diskutil", "unmount", device])
        mounted = False
        _run(["hdiutil", "detach", device, "-quiet"])
        device = ""

        # Reserve the name, so two runs cannot write the same image, and so a
        # reader never sees a half-written one under the final name.
        descriptor = os.open(out, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
        os.close(descriptor)
        os.replace(image, out)
        return out
    finally:
        if device:
            quiet = {"check": False, "capture_output": True}
            if mounted:
                subprocess.run(["diskutil", "unmount", device], **quiet)
            subprocess.run(["hdiutil", "detach", device, "-quiet"], **quiet)
        shutil.rmtree(work, ignore_errors=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.build",
        description="Write the root image of the macOS bench: a tree and a dyld shared cache.",
    )
    parser.add_argument("--cache", type=Path, required=True, help="the cache directory to embed")
    parser.add_argument("--tree", type=Path, required=True, help="the userland tree to embed")
    parser.add_argument("--out", type=Path, required=True, help="the image to write; must be new")
    parser.add_argument(
        "--size", default=DEFAULT_SIZE, help=f"hdiutil size (default {DEFAULT_SIZE})"
    )
    parser.add_argument(
        "--label", default=DEFAULT_LABEL, help=f"volume name (default {DEFAULT_LABEL})"
    )
    parser.add_argument(
        "--neutralise-endpointsecurity",
        action="store_true",
        help="neutralise the EndpointSecurity boot task in the image (ADR 0015); default off",
    )
    args = parser.parse_args(argv)
    try:
        image = build(
            args.cache,
            args.tree,
            args.out,
            args.size,
            args.label,
            neutralise_endpointsecurity=args.neutralise_endpointsecurity,
        )
        sections = core_crypto_sections(args.cache)
    except (BuildError, CacheError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print(f"{image}: {image.stat().st_size} bytes")
    for line in describe(image, sections, fingerprints(image, sections)):
        print(line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
