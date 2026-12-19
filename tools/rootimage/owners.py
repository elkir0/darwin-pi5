"""Write macOS's owners, groups and permission bits into a root image, offline.

The root image of the recipe is written on the Mac by a plain user, so every catalog record
carries ``ownerID 501, groupID 20``.  The kernel (patch 0046) then reports every file of such
a root as ``root:wheel`` — it does that only when the root folder of the image is not owned by
root — and daemons that run as their own user (trustd as 282, locationd as 205, ...) cannot
write their own directories.  The fix is to give the image real owners: ``root:wheel`` by
default, the root folder included, and macOS's own owner/group/mode for every path that macOS
ships with a different one.

Like ``tools.rootimage.restrict`` sets SF_RESTRICTED, this tool edits the catalog records in
place in a detached raw HFS+/HFSX image: each folder/file record's data holds an
``HFSPlusBSDInfo`` whose ``ownerID`` (u32 BE) sits 8 bytes before the ``adminFlags`` byte,
``groupID`` (u32 BE) 4 bytes before it and ``fileMode`` (u16 BE) 2 bytes after it.  Only the
permission bits ``0o7777`` of ``fileMode`` are replaced; its file-type bits ``0o170000`` are
kept, and a record whose stored ``fileMode`` has no file-type bits gets its owner/group but
not its mode.  HFS+ has no catalog checksum and the journal is required to be empty, so
nothing replays over the edit.  A manifest of macOS's own values is read from a mounted
Apple volume at build time (the ``manifest`` subcommand below); it is derived from Apple's
image and never committed.

Command line — the first word selects the action, ``apply`` (the default) or ``manifest``::

    python -m tools.rootimage.owners IMAGE [--default UID:GID] [--manifest FILE]
        [--set PATH=UID:GID[:MODE]]... [--keep PATH]... [--dry-run] [--list]
    python -m tools.rootimage.owners manifest VOLUME --out FILE
        [--template System/Library/Templates/Data]

``apply`` (also selected by an explicit ``apply`` first word) walks every folder and file
record of the catalog, the root folder included (its guest path is ``/``), and for each record:

1. if its path is given by ``--set`` → that uid/gid, and the permission bits if a MODE is given;
2. else if its path is in the manifest → the manifest's uid/gid and permission bits;
3. else if its path equals or lies under a ``--keep`` path → untouched;
4. else → the ``--default`` uid/gid (default ``0:0``), the mode left as it is.

Paths are compared NFD-normalised and must be absolute; trailing slashes are normalised.
Only bytes that change are written, so a second run writes nothing.  ``--dry-run`` writes
nothing, ``--list`` is read-only and prints ``path<TAB>uid<TAB>gid<TAB>mode`` (mode as 4 octal
digits) for every record, sorted by path.

The manifest is tab-separated, one entry per line: ``PATH<TAB>UID<TAB>GID<TAB>MODE`` with
MODE in octal (permission bits only, e.g. ``755`` or ``1777``); ``#`` lines and blank lines
are ignored and a malformed line is an error that names its line number.

``manifest`` walks the mounted volume ``VOLUME`` with ``os.walk``/``os.lstat`` (symlinks are
never followed) and writes every entry below it as ``/relative/path<TAB>uid<TAB>gid<TAB>mode``,
sorted by path.  The directory ``VOLUME/<template>`` (default
``System/Library/Templates/Data``) is not written under its own path: its contents are written
as if they were at the root, and they override system-volume entries with the same path.  The
subcommand only reads the volume; it writes only ``--out``.
"""

from __future__ import annotations

import argparse
import os
import stat
import struct
import sys
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

from tools.rootimage.restrict import (
    FOLDER_RECORD,
    ROOT_FOLDER_ID,
    RestrictError,
    _build_entries,
    _catalog_to_file,
    _check_journal,
    _nfd,
    _parse_volume,
    _read_catalog,
    _Segment,
    _walk_catalog,
)

MODE_PERMISSION_BITS = 0o7777
MODE_FILE_TYPE_BITS = 0o170000
DEFAULT_TEMPLATE = "System/Library/Templates/Data"


@dataclass
class OwnersReport:
    """What :func:`apply_owners` did (with ``dry_run``: what it would do)."""

    records: int  # every folder/file record of the catalog, the root folder included
    from_set: int = 0  # records set from a --set path
    from_manifest: int = 0  # records set from the manifest
    to_default: int = 0  # records set to the --default uid/gid
    kept: int = 0  # records left untouched (--keep, or a parent chain that cannot be resolved)
    already: int = 0  # records that already carried the wanted owner/group/mode
    manifest_missing: int = 0  # manifest paths that matched no record of the image


@dataclass
class _OwnerEntry:
    """A catalog file or folder record with its guest path and its stored BSD info."""

    path: str | None  # None when the parent chain cannot be resolved; "/" for the root folder
    is_folder: bool
    admin_offset: int  # catalog-relative byte offset of the adminFlags byte
    owner: int
    group: int
    file_mode: int  # the stored u16 fileMode, file-type bits included


def _u32(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def _u16(data: bytes, offset: int) -> int:
    return struct.unpack_from(">H", data, offset)[0]


def _bsd_info(catalog: bytes, admin_offset: int) -> tuple[int, int, int]:
    """The (ownerID, groupID, fileMode) stored around a record's adminFlags byte."""
    owner = _u32(catalog, admin_offset - 8)
    group = _u32(catalog, admin_offset - 4)
    mode = _u16(catalog, admin_offset + 2) if admin_offset + 4 <= len(catalog) else 0
    return owner, group, mode


def _scan(image: Path) -> tuple[list[_OwnerEntry], list[_Segment]]:
    """Read a detached HFS+ image's catalog and resolve every record, the root included."""
    if not image.is_file():
        raise RestrictError(f"{image}: not a file")
    with image.open("rb") as handle:
        volume = _parse_volume(handle, image)
        _check_journal(handle, volume, image)
        catalog = _read_catalog(handle, volume, image)
    raw = _walk_catalog(catalog, image)
    root = next(
        (record for record in raw if record[0] == FOLDER_RECORD and record[3] == ROOT_FOLDER_ID),
        None,
    )
    if root is None:
        raise RestrictError(f"{image}: the catalog has no root folder record (id 2)")
    entries: list[_OwnerEntry] = []
    for entry in _build_entries(catalog, image):
        owner, group, mode = _bsd_info(catalog, entry.admin_flags_offset)
        entries.append(
            _OwnerEntry(entry.path, entry.is_folder, entry.admin_flags_offset, owner, group, mode)
        )
    root_owner, root_group, root_mode = _bsd_info(catalog, root[5])
    entries.append(_OwnerEntry("/", True, root[5], root_owner, root_group, root_mode))
    return entries, volume.catalog_segments


def _normalise_guest_path(path: str, where: str) -> str:
    """NFD-normalise an absolute guest path and drop a trailing "/" ("/" itself stays "/")."""
    if not path.startswith("/"):
        raise RestrictError(f"{where}: guest path {path!r} is not absolute")
    normalised = _nfd(path)
    if len(normalised) > 1:
        normalised = normalised.rstrip("/") or "/"
    return normalised


def _covers(prefix: str, path: str) -> bool:
    """True when ``path`` equals ``prefix`` or lies under it (both normalised; "/" covers all)."""
    if prefix == "/":
        return path.startswith("/")
    return path == prefix or path.startswith(prefix + "/")


def _parse_id(text: str, what: str) -> int:
    try:
        value = int(text, 10)
    except ValueError:
        raise ValueError(f"{what}: {text!r} is not a decimal uid/gid") from None
    if not 0 <= value <= 0xFFFFFFFF:
        raise ValueError(f"{what}: {value} does not fit the u32 of an HFSPlusBSDInfo")
    return value


def _parse_mode(text: str, what: str) -> int:
    try:
        value = int(text, 8)
    except ValueError:
        raise ValueError(f"{what}: {text!r} is not an octal mode") from None
    if not 0 <= value <= MODE_PERMISSION_BITS:
        raise ValueError(f"{what}: mode {text!r} has bits outside the permission bits 0o7777")
    return value


def _parse_uid_gid(spec: str, what: str) -> tuple[int, int]:
    parts = spec.split(":")
    if len(parts) != 2:
        raise ValueError(f"{what}: {spec!r} is not UID:GID")
    return _parse_id(parts[0], what), _parse_id(parts[1], what)


def _parse_set(spec: str) -> tuple[str, int, int, int | None]:
    """Parse ``PATH=UID:GID[:MODE]`` (the path may itself contain "=")."""
    path, separator, rest = spec.rpartition("=")
    if not separator or not path:
        raise ValueError(f"--set {spec!r} is not PATH=UID:GID[:MODE]")
    parts = rest.split(":")
    if len(parts) == 2:
        uid_text, gid_text, mode_text = parts[0], parts[1], None
    elif len(parts) == 3:
        uid_text, gid_text, mode_text = parts
    else:
        raise ValueError(f"--set {spec!r} is not PATH=UID:GID[:MODE]")
    uid = _parse_id(uid_text, f"--set {spec!r}")
    gid = _parse_id(gid_text, f"--set {spec!r}")
    mode = _parse_mode(mode_text, f"--set {spec!r}") if mode_text is not None else None
    return path, uid, gid, mode


def read_manifest(path: Path) -> dict[str, tuple[int, int, int]]:
    """Read a tab-separated manifest into {normalised guest path: (uid, gid, mode)}.

    A malformed line raises :class:`RestrictError` naming the file and the line number.
    """
    entries: dict[str, tuple[int, int, int]] = {}
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        where = f"{path}:{lineno}"
        fields = line.split("\t")
        if len(fields) != 4:
            raise RestrictError(
                f"{where}: malformed manifest line (wanted PATH<TAB>UID<TAB>GID<TAB>MODE): {line!r}"
            )
        raw_path, raw_uid, raw_gid, raw_mode = fields
        try:
            uid = _parse_id(raw_uid, where)
            gid = _parse_id(raw_gid, where)
            mode = _parse_mode(raw_mode, where)
        except ValueError as error:
            raise RestrictError(f"{where}: {error}") from None
        entries[_normalise_guest_path(raw_path, where)] = (uid, gid, mode)
    return entries


def _field_diffs(old: int, new: int, size: int, catalog_offset: int) -> list[tuple[int, int]]:
    """The (catalog offset, byte) pairs in which a big-endian field of ``size`` bytes differs."""
    old_bytes = old.to_bytes(size, "big")
    new_bytes = new.to_bytes(size, "big")
    return [
        (catalog_offset + index, now)
        for index, (was, now) in enumerate(zip(old_bytes, new_bytes, strict=True))
        if was != now
    ]


def _write_diffs(
    image: Path, segments: Sequence[_Segment], diffs: Sequence[tuple[int, int]]
) -> None:
    """Write the changed bytes, merged into runs, in one pass after every offset is known."""
    file_diffs = sorted(
        (_catalog_to_file(segments, catalog_offset, image), byte) for catalog_offset, byte in diffs
    )
    runs: list[list] = []  # [file offset, bytearray]
    for offset, byte in file_diffs:
        if runs and runs[-1][0] + len(runs[-1][1]) == offset:
            runs[-1][1].append(byte)
        else:
            runs.append([offset, bytearray([byte])])
    with image.open("r+b") as handle:
        for offset, data in runs:
            handle.seek(offset)
            handle.write(bytes(data))
        handle.flush()
        os.fsync(handle.fileno())


def apply_owners(
    image: Path,
    *,
    default: tuple[int, int] = (0, 0),
    manifest: dict[str, tuple[int, int, int]] | None = None,
    sets: dict[str, tuple[int, int, int | None]] | None = None,
    keeps: Sequence[str] = (),
    dry_run: bool = False,
) -> OwnersReport:
    """Set the owners, groups and permission bits of every catalog record of ``image``.

    ``manifest`` maps guest paths to ``(uid, gid, mode)``; ``sets`` maps guest paths to
    ``(uid, gid, mode-or-None)`` and wins over the manifest; ``keeps`` are guest paths whose
    subtree is left untouched; every other record gets ``default`` and keeps its mode.  All
    paths are NFD-normalised and must be absolute.  The root folder (``/``) follows the same
    rules.  Only the permission bits ``0o7777`` of a stored ``fileMode`` are replaced, and a
    record whose stored mode has no file-type bits gets no mode at all.  All patches are
    computed first and written in one pass afterwards, so a failure leaves the image
    untouched; running again reports every record as ``already``.  With ``dry_run`` nothing
    is written.
    """
    set_map = {_normalise_guest_path(path, "--set"): want for path, want in (sets or {}).items()}
    manifest_map = {
        _normalise_guest_path(path, "manifest"): want for path, want in (manifest or {}).items()
    }
    keep_list = [_normalise_guest_path(path, "--keep") for path in keeps]
    entries, segments = _scan(image)
    report = OwnersReport(records=len(entries))
    matched_manifest: set[str] = set()
    diffs: list[tuple[int, int]] = []
    for entry in entries:
        if entry.path is None:
            report.kept += 1  # no guest path: nothing can select it, leave it alone
            continue
        if entry.path in manifest_map:
            matched_manifest.add(entry.path)
        if entry.path in set_map:
            uid, gid, mode = set_map[entry.path]
            source = "set"
        elif entry.path in manifest_map:
            uid, gid, mode = manifest_map[entry.path]
            source = "manifest"
        elif any(_covers(keep, entry.path) for keep in keep_list):
            report.kept += 1
            continue
        else:
            uid, gid, mode = default[0], default[1], None
            source = "default"
        new_mode = entry.file_mode
        if mode is not None and entry.file_mode & MODE_FILE_TYPE_BITS:
            new_mode = (entry.file_mode & MODE_FILE_TYPE_BITS) | (mode & MODE_PERMISSION_BITS)
        if (uid, gid, new_mode) == (entry.owner, entry.group, entry.file_mode):
            report.already += 1
            continue
        diffs += _field_diffs(entry.owner, uid, 4, entry.admin_offset - 8)
        diffs += _field_diffs(entry.group, gid, 4, entry.admin_offset - 4)
        if new_mode != entry.file_mode:
            diffs += _field_diffs(entry.file_mode, new_mode, 2, entry.admin_offset + 2)
        if source == "set":
            report.from_set += 1
        elif source == "manifest":
            report.from_manifest += 1
        else:
            report.to_default += 1
    report.manifest_missing = len(manifest_map) - len(matched_manifest)
    if diffs and not dry_run:
        _write_diffs(image, segments, diffs)
    return report


def list_owners(image: Path) -> list[tuple[str, int, int, int]]:
    """Every record of ``image`` as (path, uid, gid, permission bits), sorted by path."""
    entries, _segments = _scan(image)
    return sorted(
        (entry.path, entry.owner, entry.group, entry.file_mode & MODE_PERMISSION_BITS)
        for entry in entries
        if entry.path is not None
    )


def _manifest_entries(volume: Path, template: str) -> dict[str, tuple[int, int, int]]:
    """Walk ``volume`` and collect {guest path: (uid, gid, mode)}; the template maps to ``/``.

    ``os.walk`` never follows symlinks and every entry is statted with ``os.lstat``.  The
    entries under ``volume/<template>`` are recorded with the template prefix stripped and
    override the volume's own entries of the same path.
    """
    entries: dict[str, tuple[int, int, int]] = {}

    def record(full: Path, guest: str) -> None:
        info = os.lstat(full)
        entries[_nfd(guest)] = (info.st_uid, info.st_gid, stat.S_IMODE(info.st_mode))

    def guest_of(child_relative: str) -> str:
        return "/" + child_relative.replace(os.sep, "/")

    for dirpath, dirnames, filenames in os.walk(volume, followlinks=False):
        relative_dir = os.path.relpath(dirpath, volume)
        for name in list(dirnames):
            child = name if relative_dir == "." else f"{relative_dir}{os.sep}{name}"
            if child.replace(os.sep, "/") == template:
                dirnames.remove(name)  # not walked here and not written under its own path
        for name in dirnames + filenames:
            child = name if relative_dir == "." else f"{relative_dir}{os.sep}{name}"
            record(Path(dirpath) / name, guest_of(child))
    template_dir = volume / Path(*template.split("/"))
    if template_dir.is_dir():
        for dirpath, dirnames, filenames in os.walk(template_dir, followlinks=False):
            relative_dir = os.path.relpath(dirpath, template_dir)
            for name in dirnames + filenames:
                child = name if relative_dir == "." else f"{relative_dir}{os.sep}{name}"
                record(Path(dirpath) / name, guest_of(child))
    return entries


def write_manifest(volume: Path, out: Path, template: str = DEFAULT_TEMPLATE) -> tuple[int, int]:
    """Write the owners and modes of the mounted ``volume`` to ``out``; return (entries, not 0:0).

    The output is sorted by path, one ``PATH<TAB>UID<TAB>GID<TAB>MODE`` line per entry with
    MODE in octal (permission bits only).  The volume is only read, never written.
    """
    if not volume.is_dir():
        raise RestrictError(f"{volume}: not a directory")
    parts = template.split("/")
    if template.startswith("/") or not template or ".." in parts or "." in parts:
        raise RestrictError(f"template {template!r} is not a relative path below the volume")
    entries = _manifest_entries(volume, template)
    lines = [
        f"{path}\t{uid}\t{gid}\t{format(mode, 'o')}"
        for path, (uid, gid, mode) in sorted(entries.items())
    ]
    out.write_text("\n".join(lines) + "\n" if lines else "", encoding="utf-8")
    not_root = sum(1 for uid, gid, _mode in entries.values() if (uid, gid) != (0, 0))
    return len(entries), not_root


def _apply_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.owners",
        description="Write owners, groups and permission bits into a detached HFS+ root image.",
    )
    parser.add_argument("image", type=Path, help="the raw HFS+ volume image, not attached")
    parser.add_argument(
        "--default",
        default="0:0",
        metavar="UID:GID",
        help="the owner given to every record that no other rule selects (default: 0:0)",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        metavar="FILE",
        help="a tab-separated manifest of PATH<TAB>UID<TAB>GID<TAB>MODE read from Apple's volume",
    )
    parser.add_argument(
        "--set",
        action="append",
        default=[],
        dest="sets",
        metavar="PATH=UID:GID[:MODE]",
        help="set one absolute guest path (repeatable); wins over the manifest",
    )
    parser.add_argument(
        "--keep",
        action="append",
        default=[],
        metavar="PATH",
        help="leave one absolute guest path and everything under it untouched (repeatable)",
    )
    parser.add_argument("--dry-run", action="store_true", help="report only; write nothing")
    parser.add_argument(
        "--list",
        action="store_true",
        help="print path<TAB>uid<TAB>gid<TAB>mode for every record, sorted by path, and exit",
    )
    return parser


def _main_apply(argv: list[str]) -> int:
    parser = _apply_parser()
    args = parser.parse_args(argv)
    try:
        default = _parse_uid_gid(args.default, "--default")
        sets: dict[str, tuple[int, int, int | None]] = {}
        for spec in args.sets:
            path, uid, gid, mode = _parse_set(spec)
            sets[_normalise_guest_path(path, "--set")] = (uid, gid, mode)
        keeps = [_normalise_guest_path(path, "--keep") for path in args.keep]
    except (ValueError, RestrictError) as error:
        print(f"{parser.prog}: error: {error}", file=sys.stderr)
        return 2
    try:
        if args.list:
            for path, uid, gid, mode in list_owners(args.image):
                print(f"{path}\t{uid}\t{gid}\t{mode:04o}")
            return 0
        manifest = read_manifest(args.manifest) if args.manifest is not None else {}
        report = apply_owners(
            args.image,
            default=default,
            manifest=manifest,
            sets=sets,
            keeps=keeps,
            dry_run=args.dry_run,
        )
    except (RestrictError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"records: {report.records}")
    print(f"set from --set: {report.from_set}")
    print(f"set from the manifest: {report.from_manifest}")
    print(f"set to the default {default[0]}:{default[1]}: {report.to_default}")
    print(f"kept: {report.kept}")
    print(f"already as wanted: {report.already}")
    print(f"manifest paths not in the image: {report.manifest_missing}")
    if args.dry_run:
        print("dry run: nothing was written")
    return 0


def _manifest_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.owners manifest",
        description="Read the owners and modes of a mounted macOS volume into a manifest.",
    )
    parser.add_argument("volume", type=Path, help="the mounted volume to read (never written)")
    parser.add_argument(
        "--out", type=Path, required=True, metavar="FILE", help="the manifest file to write"
    )
    parser.add_argument(
        "--template",
        default=DEFAULT_TEMPLATE,
        metavar="RELATIVE/DIR",
        help="the data template whose contents are written as if at the root "
        f"(default: {DEFAULT_TEMPLATE})",
    )
    return parser


def _main_manifest(argv: list[str]) -> int:
    parser = _manifest_parser()
    args = parser.parse_args(argv)
    try:
        entries, not_root = write_manifest(args.volume, args.out, args.template)
    except (RestrictError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"entries: {entries}, not 0:0: {not_root}, written to {args.out}")
    return 0


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "manifest":
        return _main_manifest(argv[1:])
    if argv and argv[0] == "apply":
        argv = argv[1:]
    return _main_apply(argv)


if __name__ == "__main__":
    raise SystemExit(main())
