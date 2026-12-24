"""``python -m tools.installer``: the factory's command line (the installer's is ``cli.py``).

    python -m tools.installer kit [--inputs FILE] [--input NAME=PATH]... [--out DIR]
        [--version TEXT] [--partial] [--scrub OLD=NEW]... [--forbid WORD]... [--collection FILE]
    python -m tools.installer check ZIP [--forbid WORD]...
    python -m tools.installer loader --out FILE [--cross-compile PREFIX]
    python -m tools.installer inputs

``kit`` writes ``dist/darwin-pi5-installer-<version>.zip`` or refuses; ``check`` runs both checks
and the manifest's digests on a kit that exists; ``loader`` builds the loader a disk needs;
``inputs`` says what a kit is made from and what is there.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import getpass
import hashlib
import json
import sys
import zipfile
from pathlib import Path

from tools.installer import py39  # noqa: F401 -- a Mac has Python 3.9
from tools.installer.common import EXIT_CHECK, EXIT_MISSING, EXIT_REFUSED, InstallError, say
from tools.installer.kit import (
    MANIFEST,
    ROOT,
    KitFile,
    Plan,
    Scrub,
    build_loader,
    check,
    default_version,
    describe_repository,
    make,
    missing_inputs,
    read_inputs,
)
from tools.installer.kitlist import INPUTS

# names of accounts that say nothing of a person
COMMON_ACCOUNTS = {"root", "runner", "admin", "user", "build", "builder", "ci", "nobody"}


def forbidden_words(given: list[str]) -> list[str]:
    """The words of ``--forbid``, and the name of the account that builds."""
    name = getpass.getuser()
    return [*given, *([] if name in COMMON_ACCOUNTS else [name])]


def make_kit(options: argparse.Namespace) -> int:
    commit, dirty, when = describe_repository()
    plan = Plan(
        inputs=read_inputs(options.inputs, options.input),
        version=options.version or default_version(commit, dirty),
        partial=options.partial,
        scrubs=[Scrub.parse(text) for text in options.scrub],
        words=forbidden_words(options.forbid),
        loader_features=options.loader_feature,
        collection=options.collection,
        commit=commit,
        dirty=dirty,
        commit_time=when,
    )
    make(plan, options.out)
    return 0


def check_kit(options: argparse.Namespace) -> int:
    """Open a kit again as a stranger would: the digests, the list, the two checks."""
    problems = []
    try:
        with zipfile.ZipFile(options.kit) as archive:
            content = {
                info.filename.partition("/")[2]: archive.read(info)
                for info in archive.infolist()
                if not info.is_dir()
            }
        listed = {entry["path"]: entry for entry in json.loads(content[MANIFEST])["files"]}
    except (OSError, KeyError, ValueError, zipfile.BadZipFile) as error:
        raise InstallError(f"{options.kit} is not a kit: {error}", code=EXIT_CHECK) from None
    problems += [f"{path}: not in the manifest" for path in sorted(set(content) - set(listed))]
    problems.remove(f"{MANIFEST}: not in the manifest")
    problems += [f"{path}: missing" for path in sorted(set(listed) - set(content))]
    files = []
    for path, entry in listed.items():
        if path not in content:
            continue
        if hashlib.sha256(content[path]).hexdigest() != entry["sha256"]:
            problems.append(f"{path}: the SHA-256 is not the manifest's")
        files.append(KitFile(path, content[path], entry["kind"], entry["licence"], entry["origin"]))
    problems += check(files, forbidden_words(options.forbid))
    for line in problems:
        print(f"  {line}", file=sys.stderr)
    if problems:
        raise InstallError(f"{len(problems)} problems in {options.kit}", code=EXIT_REFUSED)
    say(f"{options.kit}: {len(files)} files, digests right, nothing of Apple's, nothing personal")
    return 0


def make_loader(options: argparse.Namespace) -> int:
    build_loader(options.out, cross_compile=options.cross_compile)
    return 0


def show_inputs(options: argparse.Namespace) -> int:
    places = read_inputs(options.inputs, options.input)
    missing = missing_inputs(places)
    for entry in INPUTS:
        state = "missing" if entry.name in missing else "there"
        say(f"{entry.name:15} {state:8} {places[entry.name]}  ({entry.made_by})")
    return EXIT_MISSING if missing else 0


def parser() -> argparse.ArgumentParser:
    top = argparse.ArgumentParser(prog="python -m tools.installer", description=__doc__)
    commands = top.add_subparsers(dest="command", required=True)
    kit = commands.add_parser("kit", help="make the kit")
    kit.add_argument("--out", type=Path, default=ROOT / "dist", metavar="DIR")
    kit.add_argument("--version", default="", help="default: the project's and the commit")
    kit.add_argument("--partial", action="store_true", help="go on without the inputs missing")
    kit.add_argument("--scrub", action="append", default=[], metavar="OLD=NEW")
    kit.add_argument("--forbid", action="append", default=[], metavar="WORD")
    kit.add_argument("--loader-feature", action="append", default=[], metavar="NAME")
    kit.add_argument(
        "--collection",
        type=Path,
        metavar="FILE",
        help="your own copy of Apple's kernel collection: the digest of the prelinked kernel is "
        "recorded; the file never enters the kit",
    )
    kit.set_defaults(run=make_kit)
    show = commands.add_parser("inputs", help="what a kit is made from")
    show.set_defaults(run=show_inputs)
    for command in (kit, show):
        command.add_argument("--inputs", type=Path, metavar="FILE", help="JSON: name -> path")
        command.add_argument("--input", action="append", default=[], metavar="NAME=PATH")
    again = commands.add_parser("check", help="check a kit that exists")
    again.add_argument("kit", type=Path)
    again.add_argument("--forbid", action="append", default=[], metavar="WORD")
    again.set_defaults(run=check_kit)
    loader = commands.add_parser("loader", help="build the loader for a disk")
    loader.add_argument("--out", type=Path, required=True)
    loader.add_argument("--cross-compile", default="aarch64-linux-gnu-", metavar="PREFIX")
    loader.set_defaults(run=make_loader)
    return top


def main(argv: list[str] | None = None) -> int:
    options = parser().parse_args(argv)
    try:
        return int(options.run(options))
    except InstallError as error:
        print(f"error: {error}", file=sys.stderr)
        if error.hint:
            print(f"  -> {error.hint}", file=sys.stderr)
        return error.code


if __name__ == "__main__":
    raise SystemExit(main())
