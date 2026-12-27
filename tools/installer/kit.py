"""The factory: assemble a versioned kit from the repository and the products of its builds.

    python -m tools.installer kit --inputs FILE --out dist

The kit is a zip whose content is a closed list (``kitlist.py``), read by the two checks of
``refuse.py`` before a byte of it is written: one problem and there is no kit. ``MANIFEST.json`` has
the size, the SHA-256, the mode, the licence and the origin of each file, and the versions and
commits they were made from. Nothing in the kit says when or where it was made, so two runs with the
same inputs give the same bytes.

Builds made without ``-ffile-prefix-map`` have the folder of who built them in their strings, and
the check refuses them. ``--scrub OLD=NEW`` writes NEW over OLD in the Mach-O files, at the same
length (a folder is filled with slashes, a word with underscores), and signs again, ad hoc, those
that were signed. The manifest says which files were changed so.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
import tempfile
import time
import zipfile
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path

from tools.installer.common import (
    EXIT_MISSING,
    EXIT_REFUSED,
    EXIT_USAGE,
    InstallError,
    human,
    run,
    say,
)
from tools.installer.kernel import PAYLOAD_CAP
from tools.installer.kitlist import (
    BINARIES,
    FILES,
    INPUT_NAMES,
    INPUTS,
    MACOS_BUILD,
    MACOS_VERSION,
    PYTHON,
    PYTHON_FACTORY_ONLY,
    REPOSITORY,
    Input,
    Item,
)
from tools.installer.refuse import DATA, MACHO, TEXT, Subject, apple_problems, personal_problems

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = "MANIFEST.json"
MANIFEST_FORMAT = 1
# an address that is part of the text of a licence, which must be given whole
PUBLISHED_ADDRESSES: dict[str, frozenset[str]] = {
    "THIRD_PARTY_LICENSES.md": frozenset({"mariobalanica02@gmail.com"}),
}
KERNEL_VERSION = re.compile(rb"Darwin Kernel Version [^\0\n]{10,300}")


@dataclass
class Scrub:
    """One ``--scrub OLD=NEW``: the same length, so that no address in a program moves."""

    old: bytes
    new: bytes

    @classmethod
    def parse(cls, text: str) -> Scrub:
        old, equal, new = text.partition("=")
        if not equal or not old or not new:
            raise InstallError(f"--scrub {text!r}: OLD=NEW is expected", code=EXIT_USAGE)
        if len(new) > len(old):
            raise InstallError(f"--scrub {text!r}: NEW is longer than OLD", code=EXIT_USAGE)
        filler = "/" if old.startswith("/") else "_"
        return cls(old.encode(), new.ljust(len(old), filler).encode())


@dataclass
class KitFile:
    """One file ready for the kit."""

    path: str
    content: bytes
    kind: str
    licence: str
    origin: str
    executable: bool = False
    scrubbed: bool = False

    def record(self) -> dict[str, object]:
        entry: dict[str, object] = {
            "path": self.path,
            "size": len(self.content),
            "sha256": hashlib.sha256(self.content).hexdigest(),
            "mode": "755" if self.executable else "644",
            "kind": self.kind,
            "licence": self.licence,
            "origin": self.origin,
        }
        if self.scrubbed:
            entry["scrubbed"] = True
        return entry


@dataclass
class Plan:
    """What a kit is made from."""

    inputs: Mapping[str, Path]
    version: str
    partial: bool = False
    scrubs: Sequence[Scrub] = ()
    words: Sequence[str] = ()  # more words that must not be in it: the name of who builds
    loader_features: Sequence[str] = ()
    collection: Path | None = None  # to record the digest of the prelinked kernel, never shipped
    commit: str = ""
    dirty: bool = False
    commit_time: int = 0
    problems: list[str] = field(default_factory=list)


# ---- the repository ----


def _git(*arguments: str) -> str:
    done = subprocess.run(["git", "-C", str(ROOT), *arguments], capture_output=True, text=True)
    return done.stdout.strip() if done.returncode == 0 else ""


def describe_repository() -> tuple[str, bool, int]:
    """(commit, whether tracked files are changed, the commit's date)."""
    commit = _git("rev-parse", "HEAD")
    dirty = bool(_git("status", "--porcelain", "--untracked-files=no"))
    return commit, dirty, int(_git("log", "-1", "--format=%ct") or 0)


def default_version(commit: str, dirty: bool) -> str:
    text = (ROOT / "pyproject.toml").read_text(encoding="utf-8")
    match = re.search(r'^version = "([^"]+)"', text, re.M)
    base = match.group(1) if match else "0"
    return f"{base}+{commit[:7] or 'unknown'}{'.dirty' if dirty else ''}"


# ---- gathering ----


def read_inputs(path: Path | None, given: Sequence[str]) -> dict[str, Path]:
    """The inputs: the usual places, then the JSON file, then ``--input NAME=PATH``."""
    places = {entry.name: ROOT / entry.default for entry in INPUTS}
    if path is not None:
        try:
            document = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            raise InstallError(f"{path}: {error}", code=EXIT_USAGE) from None
        for name, place in document.items():
            if name.startswith("#"):
                continue
            _known(name)
            places[name] = path.parent / Path(place).expanduser()
    for text in given:
        name, equal, place = text.partition("=")
        if not equal:
            raise InstallError(f"--input {text!r}: NAME=PATH is expected", code=EXIT_USAGE)
        _known(name)
        places[name] = Path(place).expanduser()
    return places


def _known(name: str) -> None:
    if name not in INPUT_NAMES:
        raise InstallError(
            f"no input is called {name!r} (they are {', '.join(INPUT_NAMES)})", code=EXIT_USAGE
        )


def missing_inputs(inputs: Mapping[str, Path]) -> list[str]:
    missing = []
    for entry in INPUTS:
        place = inputs[entry.name]
        if not (place.is_dir() if entry.folder else place.is_file()):
            missing.append(entry.name)
    return missing


def _python_items() -> list[Item]:
    items = []
    for pattern in PYTHON:
        found = sorted(ROOT.glob(pattern))
        if not found:
            raise InstallError(f"no file of the repository matches {pattern}", code=EXIT_MISSING)
        for path in found:
            name = path.relative_to(ROOT).as_posix()
            if name not in PYTHON_FACTORY_ONLY:
                items.append(Item(name, REPOSITORY, name, TEXT, "MIT"))
    return items


def gather(plan: Plan) -> tuple[list[KitFile], list[str]]:
    """Read every file of the list. Inputs that are missing are given back, for a partial kit."""
    missing = missing_inputs(plan.inputs)
    if missing and not plan.partial:
        lines = [
            f"  {entry.name}: {plan.inputs[entry.name]} (made by {entry.made_by})"
            for entry in INPUTS
            if entry.name in missing
        ]
        raise InstallError(
            "these inputs are missing:\n" + "\n".join(lines),
            hint="build them, say where they are (--input NAME=PATH), or make a --partial kit",
            code=EXIT_MISSING,
        )
    items = (*FILES, *_python_items(), *BINARIES)
    explicit = {item.path for item in items if not item.folder}
    files: list[KitFile] = []
    for item in items:
        if item.source in missing:
            continue
        base = ROOT if item.source == REPOSITORY else plan.inputs[item.source]
        path = base / item.part if item.part else base
        if item.folder:
            files.extend(_gather_folder(item, path, explicit))
            continue
        if path.is_symlink() or not path.is_file():
            raise InstallError(f"{item.path}: {path} is not a file", code=EXIT_MISSING)
        origin = f"{REPOSITORY}:{item.part}" if item.source == REPOSITORY else item.source
        files.append(
            KitFile(item.path, path.read_bytes(), item.kind, item.licence, origin, item.executable)
        )
    for entry in INPUTS:
        if entry.folder and entry.name not in missing:
            _nothing_else(entry, plan.inputs[entry.name])
    return files, missing


def _gather_folder(item: Item, folder: Path, explicit: set[str]) -> list[KitFile]:
    """Expand a folder item into sorted files; explicit items inside it keep their own entry."""
    if folder.is_symlink() or not folder.is_dir():
        raise InstallError(f"{item.path}: {folder} is not a folder", code=EXIT_MISSING)
    gathered: list[KitFile] = []
    any_file = False
    for child in sorted(folder.rglob("*")):
        if child.name == ".DS_Store":
            continue
        rel = child.relative_to(folder).as_posix()
        kit_path = f"{item.path}/{rel}"
        if child.is_symlink():
            raise InstallError(f"{kit_path}: {child} is not a file", code=EXIT_MISSING)
        if child.is_dir():
            continue
        any_file = True
        if kit_path in explicit:
            continue
        part = f"{item.part}/{rel}" if item.part else rel
        origin = f"{REPOSITORY}:{part}" if item.source == REPOSITORY else item.source
        gathered.append(
            KitFile(kit_path, child.read_bytes(), item.kind, item.licence, origin, item.executable)
        )
    if not any_file:
        raise InstallError(f"{item.path}: {folder} has no files", code=EXIT_MISSING)
    return gathered


def _nothing_else(entry: Input, folder: Path) -> None:
    """A folder given as an input holds what the list says and no more."""
    listed = {
        item.part for item in BINARIES if item.source == entry.name and not item.folder
    } | set(entry.ignored)
    folders = tuple(
        f"{item.part}/" if item.part else ""
        for item in BINARIES
        if item.source == entry.name and item.folder
    )
    found = {
        path.relative_to(folder).as_posix()
        for path in folder.rglob("*")
        if (path.is_file() or path.is_symlink()) and path.name != ".DS_Store"
    }
    extra = sorted(
        name for name in found if name not in listed and not (folders and name.startswith(folders))
    )
    if extra:
        raise InstallError(
            f"the input {entry.name} has files that the list does not: {', '.join(extra)}",
            hint="add them to tools/installer/kitlist.py, with their licence, or take them out",
            code=EXIT_REFUSED,
        )


# ---- the builder's name ----


def scrub(files: list[KitFile], scrubs: Sequence[Scrub]) -> None:
    changed = []
    for entry in files:
        if entry.kind != MACHO:
            continue
        content = entry.content
        for rule in scrubs:
            content = content.replace(rule.old, rule.new)
        if content != entry.content:
            entry.content = content
            entry.scrubbed = True
            changed.append(entry)
    if changed:
        _sign_again(files, changed)


def _sign_again(files: list[KitFile], changed: list[KitFile]) -> None:
    """Sign ad hoc what was signed: a bundle as a whole, a program by itself."""
    signed = [entry for entry in changed if _is_signed(entry.content)]
    if not signed:
        return
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        for entry in files:
            path = root / entry.path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(entry.content)
            path.chmod(0o755 if entry.executable else 0o644)
        targets = []
        for entry in signed:
            bundle, inside, rest = entry.path.partition("/Contents/")
            if inside and rest.startswith("MacOS/"):
                targets.append(bundle)
            else:
                targets.insert(0, entry.path)  # what is in a bundle is signed before the bundle
        for target in dict.fromkeys(targets):
            run(
                ["codesign", "--force", "--sign", "-", "--timestamp=none"]
                + ["--preserve-metadata=identifier,entitlements,flags", root / target],
                what=f"signing {target} again",
            )
        for entry in files:
            entry.content = (root / entry.path).read_bytes()


def _is_signed(content: bytes) -> bool:
    count = int.from_bytes(content[16:20], "little")
    place = 32
    for _ in range(count):
        command = int.from_bytes(content[place : place + 4], "little")
        if command == 0x1D:
            return True
        place += max(int.from_bytes(content[place + 4 : place + 8], "little"), 8)
    return False


# ---- the checks and the manifest ----


def check(files: Sequence[KitFile], words: Sequence[str]) -> list[str]:
    """Every problem of every file: empty for a kit that may be published."""
    problems = []
    seen: set[str] = set()
    for entry in files:
        if entry.path.lower() in seen:
            problems.append(f"{entry.path}: twice in the kit")
        seen.add(entry.path.lower())
        allowed = PUBLISHED_ADDRESSES.get(entry.path, frozenset())
        subject = Subject(entry.path, entry.kind, entry.content, allowed)
        problems += apple_problems(subject)
        problems += personal_problems(subject, words)
    return problems


def kernel_version(files: Sequence[KitFile]) -> str:
    for entry in files:
        if entry.path == "kernel/kernel" and (match := KERNEL_VERSION.search(entry.content)):
            return match.group(0).decode("ascii", "replace")
    return ""


def kernel_features(files: Sequence[KitFile]) -> list[str]:
    """A kernel that reads a second line of arguments has the name of the property in it."""
    found = any(e.path == "kernel/kernel" and b"dtv-kernel-args" in e.content for e in files)
    return ["kernel-args"] if found else []


def loader_features(plan: Plan, files: Sequence[KitFile]) -> list[str]:
    """What the installer may ask of the loader: one that knows LZ4 has the messages for it."""
    features = set(plan.loader_features)
    text = b"corrupt LZ4 block in compressed payload"
    if any(entry.path == "boot/kernel8.img" and text in entry.content for entry in files):
        features.add("compressed-payload")
    return sorted(features)


def manifest(plan: Plan, files: Sequence[KitFile], missing: Sequence[str]) -> dict[str, object]:
    document: dict[str, object] = {
        "format": MANIFEST_FORMAT,
        "name": "darwin-pi5-installer",
        "version": plan.version,
        "partial": bool(missing),
        "missing": list(missing),
        "source": {"commit": plan.commit, "changed": plan.dirty},
        "macos": {"version": MACOS_VERSION, "build": MACOS_BUILD},
        "kernel": {"version": kernel_version(files), "features": kernel_features(files)},
        "loader": {"features": loader_features(plan, files)},
        "checks": {
            "apple": f"none of the {len(files)} files is Apple's",
            "personal": f"nothing personal in the {len(files)} files",
        },
        "files": [entry.record() for entry in sorted(files, key=lambda entry: entry.path)],
    }
    if plan.collection is not None and not missing:
        document["prelinked"] = _prelinked(plan, files)
    return document


def _prelinked(plan: Plan, files: Sequence[KitFile]) -> dict[str, str]:
    """What the user's Mac must get when it joins Apple's kexts to this kernel."""
    from tools.installer.kernel import prelink  # the installer's own step, run here once

    assert plan.collection is not None
    with tempfile.TemporaryDirectory() as temporary:
        kit = Path(temporary, "kit")
        for entry in files:
            if entry.path.startswith("kernel/"):
                (kit / entry.path).parent.mkdir(parents=True, exist_ok=True)
                (kit / entry.path).write_bytes(entry.content)
        out = Path(temporary, "prelinked")
        prelink(kit, plan.collection, out)
        return {
            "sha256": hashlib.sha256(out.read_bytes()).hexdigest(),
            "collection_sha256": hashlib.sha256(plan.collection.read_bytes()).hexdigest(),
        }


# ---- writing ----


def write_zip(out: Path, top: str, files: Sequence[KitFile], when: int) -> None:
    """The same files give the same bytes: sorted, one date, plain modes, one compression level."""
    date = time.gmtime(max(when, 315532800))[:6]
    temporary = out.with_name(out.name + ".part")
    with zipfile.ZipFile(temporary, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for entry in sorted(files, key=lambda entry: entry.path):
            info = zipfile.ZipInfo(f"{top}/{entry.path}", date)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.create_system = 3
            info.external_attr = (0o100755 if entry.executable else 0o100644) << 16
            archive.writestr(info, entry.content, compresslevel=9)
    temporary.replace(out)


def make(plan: Plan, folder: Path) -> Path:
    """Gather, check, write. Raises, with every problem, when a check does not pass."""
    say(f"== the files of the kit ({'partial' if plan.partial else 'complete'})")
    files, missing = gather(plan)
    if missing:
        say(f"   without: {', '.join(missing)}")
    if plan.scrubs:
        scrub(files, plan.scrubs)
        say(f"   the builder's paths replaced in {sum(e.scrubbed for e in files)} programs")
    say(f"== the two checks, on {len(files)} files")
    problems = check(files, plan.words)
    if problems:
        shown = "\n".join(f"  {line}" for line in problems[:40])
        more = f"\n  and {len(problems) - 40} more" if len(problems) > 40 else ""
        raise InstallError(
            f"refused, no kit is written: {len(problems)} problems\n{shown}{more}",
            hint="nothing of Apple's and nothing personal may be in a kit "
            "(docs/installer-factory.md)",
            code=EXIT_REFUSED,
        )
    say("   nothing of Apple's, nothing personal")
    document = manifest(plan, files, missing)
    text = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode()
    if found := personal_problems(Subject(MANIFEST, TEXT, text), plan.words):
        raise InstallError("refused: the manifest itself\n  " + "\n  ".join(found))
    files.append(KitFile(MANIFEST, text, TEXT, "MIT", "the factory"))
    top = f"darwin-pi5-installer-{plan.version}" + ("-partial" if missing else "")
    folder.mkdir(parents=True, exist_ok=True)
    out = folder / f"{top}.zip"
    write_zip(out, top, files, plan.commit_time)
    digest = hashlib.sha256(out.read_bytes()).hexdigest()
    (folder / f"{top}.zip.sha256").write_text(f"{digest}  {out.name}\n", encoding="ascii")
    say(f"== {out}: {human(out.stat().st_size)}, {len(files)} files, SHA-256 {digest}")
    return out


# ---- the loader ----


def build_loader(out: Path, *, cross_compile: str, cap: int = PAYLOAD_CAP) -> None:
    """The board's loader as the firmware wants it on a disk: at 0x80000, payloads of 128 MiB."""
    with tempfile.TemporaryDirectory() as temporary:
        copy = Path(temporary, "bootloader")
        shutil.copytree(ROOT / "bootloader", copy, ignore=shutil.ignore_patterns("build"))
        run(
            ["make", "-C", copy, "BOARD=pi5", "LOAD_ADDR=0x00080000", "BUILD_NAME=installer"]
            + [f"PAYLOAD_CAP={cap:#010x}", f"CROSS_COMPILE={cross_compile}"],
            what="building the loader",
        )
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(copy / "build" / "installer" / "loader8.img", out)
    say(f"== {out}: {human(out.stat().st_size)}")


__all__ = ["DATA", "MACHO", "TEXT", "KitFile", "Plan", "Scrub", "build_loader", "check", "make"]
