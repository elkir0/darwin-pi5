"""``python -m tools.bootline``: render, check and diff the boot lines of the profiles.

The profiles live in ``configs/macos-27/profiles/NAME.conf``, one argument per line
(``name=value`` or a bare word), ``#`` comments after the argument or on their own
line, and at most one ``include NAME`` at the top, which expands the named profile
before this one's own arguments; ``without NAME``, under it, leaves out one of the
included arguments (an absent name is an error). Order is kept. A duplicate name, in
one file or across an include, is an error: the kernel's ``PE_parse_boot_argn`` keeps
scanning after a ``name=value`` match (``pexpert/gen/bootargs.c``), so a duplicate
would silently take the last value, and this tool refuses to write such a line.

    python -m tools.bootline render PROFILE [--set NAME=VALUE]... [--unset NAME]...
        [--append WORD]...
    python -m tools.bootline diff PROFILE LINE-OR-@FILE
    python -m tools.bootline check

``render`` prints the line on one line. ``--set`` replaces in place the argument
the profile has with that name, or appends it; ``--unset`` removes it (an absent
name is an error); ``--append`` adds a word, refusing a name the line already has
(use ``--set`` to replace). The edits apply in the order --set, --unset, --append,
whatever their order on the command line. A value that begins with ``-`` needs the
``--option=value`` form (``--append=-noprogress``). An argument is malformed when
it holds a space, a quote, a non-ASCII character or an empty name.

The line is checked against the kernel's bound: ``BOOT_LINE_LENGTH`` is 1024 bytes
with its NUL (``pexpert/pexpert/arm64/boot.h``), so 1023 bytes pass and 1024 fail.
Over the bound, ``render`` exits 2 with the length, the excess and the five longest
arguments; from 960 bytes up it warns on stderr. ``check`` renders every profile of
the directory and reports the lengths, exiting 2 when one fails or is over.

``render --split`` prints two lines: the arguments that a program of the system may read, for
``--cmdline`` of ``tools.payload pack``, then those of ``KERNEL_ONLY``, for ``--kernel-args``: the
kernel looks at the second when the first has no such argument, and only the first is bound.

``diff`` prints what a line has more, less or different against the profile, by
name, the effective value of a duplicated name being its last occurrence (the
kernel's rule); a duplicate in the line is reported too. ``LINE-OR-@FILE`` is
either the line itself or ``@FILE``, the ``# cmdline:`` line of a manifest.
Exit status: 0 when the line matches, 1 when it differs, 2 on an error.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

BOOT_LINE_MAX = 1023  # BOOT_LINE_LENGTH 1024 with its NUL (pexpert/pexpert/arm64/boot.h)
WARN_AT = 960
PROFILES_DIR = Path(__file__).resolve().parent.parent / "configs" / "macos-27" / "profiles"
_PROFILE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")


# The arguments that only the kernel and its kexts read, by PE_parse_boot_argn(): no program of
# ours asks kern.bootargs for one of them (tests/test_bootline.py reads their sources), and none
# of Apple's knows them.  dtv_permissive stays on the first line, for whoever asks the system.
_KERNEL_ONLY_NAMES = """
    dtvsha3 dtvisa dtvtrap dtvpacpager dtvpacjit dtvjscvt_fast ipc_control_port_options
    dtvhidepath dtvgpu dtvgpu_quick dtvgpu_slice dtvsbcheck dtvfbpid dtvfbcursor
    ml-timeout-lock-scale ml-timeout-ticket-lock-scale ml-timeout-lock-panic-scale
    dtvrtc dtvfan dtvbutton dtvpower dtvwatchdog dtvwdogtest dtvpcie_high sbc
    dtvfbgpu dtveth dtvnvme dtvfbcost dtvfbpace dtvsmc dtvclock dtvsysinfo dtvfbident
    dtvfbmode dtvhdmirange dtvquiet dtvfbmodes dtvhevc dtvbt dtvnet_open dtvcons dtvusb
"""
KERNEL_ONLY = frozenset(_KERNEL_ONLY_NAMES.split())


class BootlineError(Exception):
    """A profile or usage error: the message is printed on stderr, exit status 2."""


@dataclass(frozen=True)
class Argument:
    """One boot argument: its name (the token up to the first '='), value and text."""

    name: str
    value: str | None  # None for a bare word
    text: str


def parse_argument(token: str, where: str) -> Argument:
    """Validate one token and split it into an Argument."""
    if not token:
        raise BootlineError(f"{where}: empty argument")
    if any(c in token for c in " \t'\""):
        raise BootlineError(f"{where}: malformed argument {token!r} (space or quote)")
    if not token.isascii():
        raise BootlineError(f"{where}: malformed argument {token!r} (non-ASCII)")
    name, sep, value = token.partition("=")
    if not name:
        raise BootlineError(f"{where}: malformed argument {token!r} (empty name)")
    return Argument(name, value if sep else None, token)


def _profile_path(name: str, profiles_dir: Path) -> Path:
    if not _PROFILE_NAME.fullmatch(name) or ".." in name:
        raise BootlineError(f"malformed profile name {name!r}")
    path = profiles_dir / f"{name}.conf"
    if not path.is_file():
        raise BootlineError(f"unknown profile {name!r} (no {path})")
    return path


def parse_profile(text: str, source: str) -> tuple[str | None, list[str], list[Argument]]:
    """Parse a profile's text: the include at the top and what it leaves out, the arguments."""
    include: str | None = None
    without: list[str] = []
    args: list[Argument] = []
    first_line: dict[str, int] = {}
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        where = f"{source}:{number}"
        if line == "include" or line.startswith("include "):
            parts = line.split()
            if len(parts) != 2:
                raise BootlineError(f"{where}: malformed include line {line!r}")
            if include is not None or args:
                raise BootlineError(f"{where}: include comes once, at the top")
            include = parts[1]
            continue
        if line == "without" or line.startswith("without "):
            parts = line.split()
            if len(parts) != 2 or "=" in parts[1]:
                raise BootlineError(f"{where}: malformed without line {line!r} (one name)")
            if include is None or args:
                raise BootlineError(f"{where}: without comes right under the include")
            without.append(parts[1])
            continue
        if len(line.split()) != 1:
            raise BootlineError(f"{where}: one argument per line: {line!r}")
        arg = parse_argument(line, where)
        if arg.name in first_line:
            raise BootlineError(
                f"{where}: duplicate name {arg.name!r} (first at line {first_line[arg.name]})"
            )
        first_line[arg.name] = number
        args.append(arg)
    return include, without, args


def load_profile(
    name: str, profiles_dir: Path = PROFILES_DIR, _chain: tuple[str, ...] = ()
) -> list[Argument]:
    """Load a profile, expanding its include; duplicate names across it are an error."""
    if name in _chain:
        raise BootlineError(f"include cycle: {' -> '.join((*_chain, name))}")
    path = _profile_path(name, profiles_dir)
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise BootlineError(f"cannot read {path}: {error}") from error
    include, without, args = parse_profile(text, str(path))
    if include is None:
        return args
    try:
        base = load_profile(include, profiles_dir, (*_chain, name))
    except BootlineError as error:
        raise BootlineError(f"{path}: include {include!r}: {error}") from error
    for left_out in without:
        if left_out not in {arg.name for arg in base}:
            raise BootlineError(f"{path}: without: {include!r} has no argument {left_out!r}")
        base = [arg for arg in base if arg.name != left_out]
    combined = [*base, *args]
    seen: dict[str, str] = {}
    for arg in combined:
        if arg.name in seen:
            raise BootlineError(
                f"{path}: duplicate name {arg.name!r} with the included profile {include!r}"
            )
        seen[arg.name] = arg.text
    return combined


def render_arguments(args: list[Argument]) -> str:
    """The boot line: the arguments' texts, joined by single spaces."""
    return " ".join(arg.text for arg in args)


def split_arguments(args: list[Argument]) -> tuple[list[Argument], list[Argument]]:
    """The arguments of the first line and those of the kernel's own, each in its order."""
    first = [a for a in args if a.name not in KERNEL_ONLY]
    return first, [a for a in args if a.name in KERNEL_ONLY]


def apply_edits(
    args: list[Argument], sets: list[str], unsets: list[str], appends: list[str]
) -> list[Argument]:
    """Apply --set (replace in place or append), --unset, --append, in that order."""
    out = list(args)
    for token in sets:
        arg = parse_argument(token, "--set")
        for index, existing in enumerate(out):
            if existing.name == arg.name:
                out[index] = arg
                break
        else:
            out.append(arg)
    for token in unsets:
        if "=" in token:
            raise BootlineError(f"--unset takes a name, not {token!r}")
        name = parse_argument(token, "--unset").name
        for index, existing in enumerate(out):
            if existing.name == name:
                del out[index]
                break
        else:
            raise BootlineError(f"--unset: no argument named {name!r}")
    for token in appends:
        arg = parse_argument(token, "--append")
        if any(existing.name == arg.name for existing in out):
            raise BootlineError(f"--append: duplicate name {arg.name!r} (use --set to replace)")
        out.append(arg)
    return out


def check_length(line: str, args: list[Argument], profile: str) -> None:
    """Refuse a line over the kernel's bound, warn near it."""
    length = len(line.encode("utf-8"))  # arguments are ASCII, so this is len(line)
    if length > BOOT_LINE_MAX:
        longest = sorted(args, key=lambda arg: -len(arg.text))[:5]
        raise BootlineError(
            f"{profile}: the line is {length} bytes, over the {BOOT_LINE_MAX}-byte bound "
            f"(BOOT_LINE_LENGTH 1024 with its NUL) by {length - BOOT_LINE_MAX}; "
            "the five longest arguments: "
            + ", ".join(f"{arg.text} ({len(arg.text)} bytes)" for arg in longest)
        )
    if length >= WARN_AT:
        print(
            f"bootline: warning: {profile}: the line is {length} bytes, "
            f"within {WARN_AT}..{BOOT_LINE_MAX} of the {BOOT_LINE_MAX}-byte bound",
            file=sys.stderr,
        )


def render_profile(
    name: str,
    profiles_dir: Path = PROFILES_DIR,
    sets: list[str] | None = None,
    unsets: list[str] | None = None,
    appends: list[str] | None = None,
) -> str:
    """Load a profile, apply the edits, check the bound, and return the line."""
    args = load_profile(name, profiles_dir)
    args = apply_edits(args, sets or [], unsets or [], appends or [])
    line = render_arguments(args)
    check_length(line, args, name)
    return line


def render_split(
    name: str,
    profiles_dir: Path = PROFILES_DIR,
    sets: list[str] | None = None,
    unsets: list[str] | None = None,
    appends: list[str] | None = None,
) -> tuple[str, str]:
    """As ``render_profile``, in two lines: the first is bound, the kernel's own is not."""
    args = load_profile(name, profiles_dir)
    first, kernel = split_arguments(apply_edits(args, sets or [], unsets or [], appends or []))
    line = render_arguments(first)
    check_length(line, first, name)
    return line, render_arguments(kernel)


def _read_line(line_or_file: str) -> str:
    """The line itself, or the '# cmdline:' line of the manifest behind @FILE."""
    if not line_or_file.startswith("@"):
        return line_or_file
    path = Path(line_or_file[1:])
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise BootlineError(f"cannot read {path}: {error}") from error
    for raw in text.splitlines():
        if raw.startswith("# cmdline:"):
            return raw[len("# cmdline:") :].strip()
    raise BootlineError(f"{path}: no '# cmdline:' line (a manifest's)")


def diff_profile(name: str, line_or_file: str, profiles_dir: Path = PROFILES_DIR) -> int:
    """Print what the line has more, less or different against the profile."""
    profile = {arg.name: arg for arg in load_profile(name, profiles_dir)}
    line_args = [parse_argument(token, "the line") for token in _read_line(line_or_file).split()]
    line: dict[str, Argument] = {}
    duplicates: list[tuple[Argument, Argument]] = []
    for arg in line_args:
        if arg.name in line:
            duplicates.append((line[arg.name], arg))
        line[arg.name] = arg  # the last occurrence wins, as in PE_parse_boot_argn
    more = [arg for key, arg in line.items() if key not in profile]
    less = [arg for key, arg in profile.items() if key not in line]
    different = [
        (profile[key], line[key])
        for key in profile
        if key in line and profile[key].text != line[key].text
    ]
    for arg in more:
        print(f"more: {arg.text}")
    for arg in less:
        print(f"less: {arg.text}")
    for ours, theirs in different:
        print(f"different: {ours.name}: profile has {ours.text!r}, the line has {theirs.text!r}")
    for first, last in duplicates:
        print(f"duplicate: {first.text!r} then {last.text!r} (the last wins)")
    if not (more or less or different or duplicates):
        print("identical")
        return 0
    return 1


def check_profiles(profiles_dir: Path = PROFILES_DIR) -> int:
    """Render every profile of the directory and report the lengths."""
    status = 0
    for path in sorted(profiles_dir.glob("*.conf")):
        try:
            args, kernel = split_arguments(load_profile(path.stem, profiles_dir))
            line = render_arguments(args)
            check_length(line, args, path.stem)
        except BootlineError as error:
            print(f"bootline: error: {error}", file=sys.stderr)
            status = 2
            continue
        print(
            f"{path.stem}: {len(line)} bytes, {len(args)} arguments (bound {BOOT_LINE_MAX}), and "
            f"{len(kernel)} of the kernel's own, {len(render_arguments(kernel))} bytes"
        )
    return status


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m tools.bootline",
        description="Render, check and diff the boot lines of configs/macos-27/profiles/.",
    )
    sub = parser.add_subparsers(dest="command", required=True)
    render = sub.add_parser("render", help="print the profile's boot line on one line")
    render.add_argument("profile")
    render.add_argument("--set", action="append", default=[], dest="sets", metavar="NAME=VALUE")
    render.add_argument("--unset", action="append", default=[], dest="unsets", metavar="NAME")
    render.add_argument("--append", action="append", default=[], dest="appends", metavar="WORD")
    render.add_argument(
        "--split",
        action="store_true",
        help="two lines: the boot line, then the arguments only the kernel reads (--kernel-args)",
    )
    diff = sub.add_parser("diff", help="print what a line has more, less or different")
    diff.add_argument("profile")
    diff.add_argument("line", metavar="LINE-OR-@FILE")
    sub.add_parser("check", help="render every profile and report the lengths")
    args = parser.parse_args(argv)
    try:
        if args.command == "render" and args.split:
            print(
                "\n".join(
                    render_split(args.profile, PROFILES_DIR, args.sets, args.unsets, args.appends)
                )
            )
            return 0
        if args.command == "render":
            line = render_profile(
                args.profile, PROFILES_DIR, sets=args.sets, unsets=args.unsets, appends=args.appends
            )
            print(line)
            return 0
        if args.command == "diff":
            return diff_profile(args.profile, args.line, PROFILES_DIR)
        return check_profiles(PROFILES_DIR)
    except BootlineError as error:
        print(f"bootline: error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
