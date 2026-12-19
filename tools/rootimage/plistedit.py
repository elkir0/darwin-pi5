"""Recorded edits of Apple's plists for a root image, applied to the image's sources.

A boot of the lab image sometimes needs one of Apple's launchd plists changed -- a key removed,
a value set, an element appended to an array -- or a file left out of the image.  Doing that by
hand on a copy of the image is what this project forbids: the recipe
(`scripts/mkroot-macos.sh --plist-edit FILE`) instead applies the edits from a small text file at
build time, and this module is the tool behind it.

    python -m tools.rootimage.plistedit --edits FILE [--edits FILE ...] \\
        --source DIR [--source DIR ...] --out DIR --paths-in FILE --paths-out FILE

An edit file is UTF-8 text, one operation per line; blank lines and lines whose first non-blank
character is ``#`` are skipped, and the fields are split with :func:`shlex.split`, so a value
with spaces or ``:`` is quoted.  Four verbs:

``delete GUEST_PLIST KEYPATH``
    Remove the key at ``KEYPATH``.  ``KEYPATH`` is the dictionary keys joined by ``:``
    (PlistBuddy style, ``MachServices:com.apple.system.opendirectoryd.membership``); an integer
    component indexes an array (``ProgramArguments:2``).  A key that is not there is an error:
    the edit file is stale, and a boot that silently kept Apple's key would mislead.

``set GUEST_PLIST KEYPATH TYPE VALUE``
    Set the value at ``KEYPATH``, creating the last component if it is absent (its parent must
    exist; an array element must be in range).  ``TYPE`` is ``string``, ``bool`` (``true`` or
    ``false``) or ``integer``.

``append GUEST_PLIST KEYPATH TYPE VALUE``
    Append ``VALUE`` to the array at ``KEYPATH``, every component of which must exist; a keypath
    that names no array is an error.

``drop GUEST_PATH``
    Leave the file out of the image: the path is removed from the paths file.  Dropping a path
    the paths file does not hold is an error.

``GUEST_PLIST`` and ``GUEST_PATH`` are guest absolute paths
(``/System/Library/LaunchDaemons/com.apple.opendirectoryd.plist``); under a source directory
``SRC`` a guest path is ``SRC/System/Library/LaunchDaemons/com.apple.opendirectoryd.plist``.

Every edit file is parsed, and every plist edited, before anything is written: an error prints
``error: ...`` on stderr, naming the edit file and the line number, exits 1 and leaves ``--out``
untouched.  Then, for each plist named by a ``delete`` or ``set``, in the order of first
appearance, the first ``--source`` that holds it provides it (an error when none does, or when
it is not a property list); its operations are applied in file order, the edit files in the
order given; and it is written to ``OUT/<guest path>`` in the format it had (a ``bplist00``
header stays binary, XML stays XML) with the mode it had.  A plist the paths file does not list
is an error -- an edited file the image would not carry is a mistake -- and an edited plist that
is also dropped is one, so it stays in the list.

``--paths-out`` gets the lines of ``--paths-in`` minus every dropped path, plus the marker's
guest path, sorted and unique.  Under ``--out`` (which must not exist, or exist empty; anything
else is refused) the tool also writes the marker ``/private/etc/dtv-plist-edits`` (0644): the
text says these plists were edited at build time by this tool and are not Apple's files as
shipped, then one line per applied operation, ``<edit file basename>:<line>: <the operation as
written>``, so an image on the bench says what was changed.

``--out`` is meant to be the recipe's first overlay source, so the edited plists are searched
before Apple's own trees.  Nothing of Apple's is stored in this repository: the sources are
inputs, outside the checkout.
"""

from __future__ import annotations

import argparse
import os
import plistlib
import shlex
import stat
import sys
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath
from typing import Any
from xml.parsers.expat import ExpatError

# The marker the image carries, its guest path, and the mode of the files written here.
MARKER_GUEST = "/private/etc/dtv-plist-edits"
MARKER_MODE = 0o644

# A binary property list starts with this; anything else plistlib reads is XML.
BINARY_HEADER = b"bplist00"

VERBS = ("delete", "set", "append", "drop")
TYPES = ("string", "bool", "integer")

# How many fields each verb takes: the verb itself, then its arguments.
FIELD_COUNTS = {"delete": 3, "set": 5, "append": 5, "drop": 2}


class PlistEditError(Exception):
    """An edit file, a plist, a source root, --out or the paths file is invalid."""


@dataclass(frozen=True)
class Operation:
    """One line of an edit file: what it does, and how the marker quotes it."""

    verb: str  # delete, set, append or drop
    guest: str  # the guest path of the plist, or of the dropped file
    keypath: tuple[str, ...]  # empty for drop
    kind: str | None  # set's and append's TYPE
    value: Any  # set's and append's parsed VALUE
    text: str  # the line as written, for the marker
    source: str  # the edit file's name
    line: int  # its line number

    def where(self) -> str:
        """How errors and the marker name this operation: ``FILE:LINE``."""
        return f"{self.source}:{self.line}"


@dataclass(frozen=True)
class EditedPlist:
    """One plist to write out: its guest path, its new bytes, and the mode it had."""

    guest: str
    data: bytes
    mode: int


@dataclass
class PlistEditReport:
    """What one run applied: the plists edited, the paths dropped, the marker and the paths."""

    plists: list[EditedPlist] = field(default_factory=list)
    dropped: list[str] = field(default_factory=list)
    marker_text: str = ""
    paths: list[str] = field(default_factory=list)
    operations: list[Operation] = field(default_factory=list)  # as the files write them

    def lines(self) -> list[str]:
        """A one-line summary of the run."""
        return [
            f"plistedit: {len(self.plists)} plist(s) edited, "
            f"{len(self.dropped)} path(s) dropped, marker {MARKER_GUEST}"
        ]


def _guest_path(guest: str, where: str) -> str:
    """``guest`` if it is a guest absolute path that stays inside the source root."""
    if not guest.startswith("/") or guest == "/" or ".." in PurePosixPath(guest).parts:
        raise PlistEditError(f"{where}: {guest}: not a guest absolute path")
    return guest


def _keypath(text: str, where: str) -> tuple[str, ...]:
    """The components of a KEYPATH, ``MachServices:...`` or ``ProgramArguments:2``."""
    components = tuple(text.split(":"))
    if not text or any(component == "" for component in components):
        raise PlistEditError(f"{where}: {text!r}: not a key path (keys joined by ':')")
    return components


def _value(kind: str, text: str, where: str) -> Any:
    """The value of a ``set``: a string, a bool spelled true/false, or an integer."""
    if kind not in TYPES:
        raise PlistEditError(f"{where}: TYPE is string, bool or integer, not {kind!r}")
    if kind == "string":
        return text
    if kind == "bool":
        if text == "true":
            return True
        if text == "false":
            return False
        raise PlistEditError(f"{where}: a bool VALUE is true or false, not {text!r}")
    try:
        return int(text)
    except ValueError:
        raise PlistEditError(f"{where}: an integer VALUE is a decimal integer: {text!r}") from None


def parse_edit_file(path: Path) -> list[Operation]:
    """Parse one edit file; the first bad line raises :class:`PlistEditError` with its number."""
    try:
        text = path.read_text(encoding="utf-8")
    except UnicodeDecodeError as error:
        raise PlistEditError(f"{path}: not UTF-8 text: {error}") from None
    operations: list[Operation] = []
    for lineno, raw in enumerate(text.splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        where = f"{path}:{lineno}"
        try:
            fields = shlex.split(line)
        except ValueError as error:  # an unbalanced quote
            raise PlistEditError(f"{where}: {error}") from None
        if not fields:  # a line of spaces and nothing else
            continue
        verb = fields[0]
        if verb not in VERBS:
            raise PlistEditError(
                f"{where}: unknown verb {verb!r} (delete, set, append, drop): {line}"
            )
        wanted = FIELD_COUNTS[verb]
        if len(fields) != wanted:
            raise PlistEditError(
                f"{where}: {verb} takes {wanted - 1} field(s), not {len(fields) - 1}: {line}"
            )
        guest = _guest_path(fields[1], where)
        if verb == "drop":
            operations.append(Operation(verb, guest, (), None, None, line, path.name, lineno))
            continue
        keypath = _keypath(fields[2], where)
        if verb == "delete":
            operations.append(Operation(verb, guest, keypath, None, None, line, path.name, lineno))
            continue
        kind = fields[3]  # set and append take the same fields
        operations.append(
            Operation(
                verb,
                guest,
                keypath,
                kind,
                _value(kind, fields[4], where),
                line,
                path.name,
                lineno,
            )
        )
    return operations


def _index(container: list[Any], component: str, where: str, label: str) -> int:
    """The array index a keypath component names; out of range is an error."""
    try:
        index = int(component)
    except ValueError:
        raise PlistEditError(f"{where}: {label}: {component!r} is not an array index") from None
    if not 0 <= index < len(container):
        raise PlistEditError(
            f"{where}: {label}: index {index} of an array of {len(container)} element(s)"
        )
    return index


def _child(container: Any, component: str, where: str, label: str) -> Any:
    """The value a keypath component names in ``container``; a missing one is an error."""
    if isinstance(container, dict):
        if component not in container:
            raise PlistEditError(f"{where}: {label}: no such key")
        return container[component]
    if isinstance(container, list):
        return container[_index(container, component, where, label)]
    raise PlistEditError(f"{where}: {label}: not a dictionary or an array")


def _parent(root: Any, keypath: Sequence[str], where: str) -> tuple[Any, str]:
    """Walk every component but the last; return the container it names and that component."""
    container = root
    walked: list[str] = []
    for component in keypath[:-1]:
        label = ":".join([*walked, component])
        container = _child(container, component, where, label)
        walked.append(component)
    return container, keypath[-1]


def delete_key(root: Any, keypath: Sequence[str], where: str) -> None:
    """Remove the key ``keypath`` names from ``root``; a key that is not there is an error."""
    container, last = _parent(root, keypath, where)
    label = ":".join(keypath)
    if isinstance(container, dict):
        if last not in container:
            raise PlistEditError(f"{where}: {label}: no such key")
        del container[last]
    elif isinstance(container, list):
        del container[_index(container, last, where, label)]
    else:
        raise PlistEditError(f"{where}: {label}: not a dictionary or an array")


def set_key(root: Any, keypath: Sequence[str], value: Any, where: str) -> None:
    """Set the value ``keypath`` names, creating the last component; its parent must exist."""
    container, last = _parent(root, keypath, where)
    label = ":".join(keypath)
    if isinstance(container, dict):
        container[last] = value
    elif isinstance(container, list):
        container[_index(container, last, where, label)] = value
    else:
        raise PlistEditError(f"{where}: {label}: not a dictionary or an array")


def append_value(root: Any, keypath: Sequence[str], value: Any, where: str) -> None:
    """Append ``value`` to the array ``keypath`` names; a missing key or a non-array is an error."""
    label = ":".join(keypath)
    container = root
    for component in keypath:
        container = _child(container, component, where, label)
    if not isinstance(container, list):
        raise PlistEditError(f"{where}: {label}: not an array")
    container.append(value)


def _find(sources: Sequence[Path], guest: str) -> Path | None:
    """The first source root that holds ``guest``: ``SOURCE + guest``."""
    relative = PurePosixPath(guest).relative_to("/")
    for source in sources:
        candidate = source / relative
        if candidate.is_file():
            return candidate
    return None


def _load(data: bytes, host: Path) -> Any:
    """The property list these bytes hold, or :class:`PlistEditError` when they hold none."""
    try:
        return plistlib.loads(data)
    except (ValueError, ExpatError) as error:  # InvalidFileException is a ValueError
        raise PlistEditError(f"{host}: not a property list: {error}") from None


def marker_text(operations: Sequence[Operation]) -> str:
    """The text of ``/private/etc/dtv-plist-edits``: what was edited, and by which line."""
    head = (
        "The plists this image carries were edited at build time by\n"
        "tools.rootimage.plistedit, from the edit files of the recipe\n"
        "(scripts/mkroot-macos.sh --plist-edit). They are not Apple's files as shipped.\n"
        "\n"
    )
    return head + "".join(f"{operation.where()}: {operation.text}\n" for operation in operations)


def read_paths(path: Path) -> list[str]:
    """Read guest paths from ``path``: one per line; blank lines and ``#`` lines ignored."""
    guests: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            guests.append(line)
    return guests


def build_plistedit(
    edits: Sequence[Path], sources: Sequence[Path], paths: Sequence[str]
) -> PlistEditReport:
    """Parse every edit file and apply its operations in memory; nothing is written here.

    Every error of the edit files, the paths list and the sources raises
    :class:`PlistEditError` before any output exists, so a refused run writes nothing.
    """
    operations: list[Operation] = []
    for path in edits:
        operations.extend(parse_edit_file(path))
    listed = sorted(set(paths))
    known = set(listed)
    dropped: list[str] = []
    for operation in operations:
        if operation.verb == "drop":
            if operation.guest not in known:
                raise PlistEditError(
                    f"{operation.where()}: drop of {operation.guest}: not in the paths file"
                )
            dropped.append(operation.guest)
    # The distinct plists, in the order of first appearance, with their operations in file order.
    order: list[str] = []
    by_guest: dict[str, list[Operation]] = {}
    for operation in operations:
        if operation.verb == "drop":
            continue
        if operation.guest in dropped:
            raise PlistEditError(
                f"{operation.where()}: {operation.guest}: edited and dropped; the image cannot "
                f"carry an edit of a file it leaves out"
            )
        if operation.guest not in known:
            raise PlistEditError(
                f"{operation.where()}: {operation.guest}: not in the paths file, so the image "
                f"would not carry it"
            )
        if operation.guest not in by_guest:
            order.append(operation.guest)
            by_guest[operation.guest] = []
        by_guest[operation.guest].append(operation)
    report = PlistEditReport(
        dropped=dropped, paths=sorted(set(listed) - set(dropped) | {MARKER_GUEST})
    )
    for guest in order:
        host = _find(sources, guest)
        if host is None:
            roots = ", ".join(str(source) for source in sources)
            raise PlistEditError(f"{guest}: in none of the source roots ({roots})")
        data = host.read_bytes()
        root = _load(data, host)
        for operation in by_guest[guest]:
            if operation.verb == "delete":
                delete_key(root, operation.keypath, operation.where())
            elif operation.verb == "append":
                append_value(root, operation.keypath, operation.value, operation.where())
            else:
                set_key(root, operation.keypath, operation.value, operation.where())
        binary = data.startswith(BINARY_HEADER)
        report.plists.append(
            EditedPlist(
                guest=guest,
                data=plistlib.dumps(root, fmt=plistlib.FMT_BINARY if binary else plistlib.FMT_XML),
                mode=stat.S_IMODE(host.stat().st_mode),
            )
        )
    # Every operation of the files is applied by the time this line is reached, in the order
    # the files hold them: that is what the marker names.
    report.operations = list(operations)
    report.marker_text = marker_text(operations)
    return report


def write_report(report: PlistEditReport, out: Path) -> None:
    """Write the edited plists and the marker under ``out``, with the modes they had."""
    out.mkdir(parents=True, exist_ok=True)
    for plist in report.plists:
        path = out / plist.guest.lstrip("/")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(plist.data)
        os.chmod(path, plist.mode)
    marker = out / MARKER_GUEST.lstrip("/")
    marker.parent.mkdir(parents=True, exist_ok=True)
    marker.write_text(report.marker_text, encoding="utf-8")
    os.chmod(marker, MARKER_MODE)


def write_lines(path: Path, lines: Sequence[str]) -> None:
    """Write ``lines`` to ``path``, one per line; an empty list is an empty file."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")


def run_plistedit(
    edits: Sequence[Path],
    sources: Sequence[Path],
    paths_in: Path,
    out: Path,
    paths_out: Path,
) -> PlistEditReport:
    """Apply ``edits`` over ``sources`` and write ``out`` and ``paths_out``; return the report.

    ``out`` must not exist or be an empty directory; everything is computed before the first
    file is written, so an error leaves both outputs as they were.
    """
    for source in sources:
        if not source.is_dir():
            raise PlistEditError(f"{source}: not a source root (--source)")
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise PlistEditError(f"{out}: exists and is not empty; refusing to write into it")
    report = build_plistedit(edits, sources, read_paths(paths_in))
    write_report(report, out)
    write_lines(paths_out, report.paths)
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.plistedit",
        description="Apply recorded edits of Apple's plists to the sources of a root image.",
    )
    parser.add_argument(
        "--edits",
        type=Path,
        action="append",
        required=True,
        metavar="FILE",
        help="an edit file: delete/set lines for Apple's plists, drop lines for paths "
        "(repeatable; applied in the order given)",
    )
    parser.add_argument(
        "--source",
        type=Path,
        action="append",
        required=True,
        metavar="DIR",
        help="a read-only root of Apple's OS tree, searched in order (repeatable)",
    )
    parser.add_argument(
        "--out",
        type=Path,
        required=True,
        metavar="DIR",
        help="the directory to write the edited plists and the marker under (absent or empty)",
    )
    parser.add_argument(
        "--paths-in",
        type=Path,
        required=True,
        metavar="FILE",
        help="the guest paths the image carries, one per line, that the edits are checked against",
    )
    parser.add_argument(
        "--paths-out",
        type=Path,
        required=True,
        metavar="FILE",
        help="the guest paths to write: --paths-in minus the dropped paths, plus the marker",
    )
    args = parser.parse_args(argv)
    try:
        report = run_plistedit(args.edits, args.source, args.paths_in, args.out, args.paths_out)
    except (PlistEditError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    for line in report.lines():
        print(line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
