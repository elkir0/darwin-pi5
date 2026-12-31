"""``./darwin-pi5-install``: the command line of the kit (docs/install.md).

    doctor        what this computer has and lacks
    ipsw          find the restore image of macOS, or download it when you say so
    radio         check or download the Wi-Fi and Bluetooth chip's firmware
    image         make the disk image, from the restore image and your answers
    verify FILE   check an image
    list-drives   the drives that may be written, and why the others may not
    write FILE    write an image on a drive, after its name has been typed

``--dry-run`` says what a command would do and changes nothing. Two commands are not listed, for
other programs start them: ``write-as-root`` (by ``write``, under sudo) and ``serve``, the engine of
the installer's window with its own child ``job`` (tools/window/README.md).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import getpass
import os
import platform
import shutil
import sys
from collections.abc import Callable
from pathlib import Path

from tools.installer import (
    drives,
    hosts,
    image,
    lzfse,
    media,
    py39,  # noqa: F401 -- before the tools
    radio,
    rootfs,
    service,
    settings,
    verify,
)
from tools.installer.common import (
    EXIT_ERROR,
    EXIT_MISSING,
    EXIT_REFUSED,
    EXIT_USAGE,
    KIT,
    TOOLS,
    WORK,
    InstallError,
    human,
    parse_size,
    say,
)
from tools.installer.kernel import PROFILES

RADIO_QUESTION = (
    "Take the firmware of the Wi-Fi and Bluetooth chip from its distributors "
    "(4 files, 0.7 MB)? [Y/n]: "
)


def ask(question: str) -> str:
    if not sys.stdin.isatty():
        raise InstallError(
            f"an answer is needed: {question.strip()}",
            hint="run it in a terminal, or give the option that answers (--help)",
            code=EXIT_USAGE,
        )
    try:
        return input(question)
    except EOFError:
        raise InstallError("no answer", code=EXIT_USAGE) from None


# ---- doctor ----


def doctor(options: argparse.Namespace) -> int:
    """Look, change nothing. Fails when something that a disk cannot be made without is missing."""
    bad = 0

    def tell(good: bool | None, text: str) -> None:
        nonlocal bad
        bad += good is False
        say({True: "  ok       ", False: "  missing  ", None: "  note     "}[good] + text)

    say("This computer")
    if sys.platform == "darwin":
        tell(True, f"macOS {platform.mac_ver()[0]}")
        apple = platform.machine() == "arm64" or None
        tell(apple, f"processor {platform.machine()} (Apple silicon)")
        for name, place in TOOLS:
            tell(os.access(place, os.X_OK), f"{name} ({place})")
    else:
        tell(True, f"{platform.system()} {platform.release()}, processor {platform.machine()}")
        tell(True, "macOS is made without the tools of a Mac (experimental)")
        for name in hosts.host().missing_tools():
            tell(False, name)
        fast = lzfse.library() is not None
        tell(fast, "LZFSE decoder" + ("" if fast else ": install liblzfse1, or use a whole kit"))
    tell(True, f"Python {platform.python_version()}")
    say("This kit")
    try:
        manifest = image.read_manifest(KIT)
        say(f"  version {manifest['version']}, for macOS {media.VERSION} ({media.BUILD})")
        image.check_kit(KIT, manifest)
        tell(True, f"{len(manifest['files'])} files, each what the manifest says")
    except InstallError as error:
        tell(False, str(error))
    say("The restore image")
    found = options.ipsw or media.find_ipsw(media.usual_folders(options.work))
    if found and Path(found).is_file():
        known = media.is_checked(Path(found), media.IPSW_SHA256)
        tell(True, f"{found}" + (", checked" if known else ", not checked yet (`ipsw` does)"))
    else:
        tell(None, f"{media.IPSW_NAME} is not here: `ipsw --download` takes it from Apple")
    say("The radio")
    radio_dir = options.work / "radio"
    if radio.have(radio_dir):
        tell(True, f"{radio_dir} ({len(radio.FILES)} files, checked)")
    else:
        tell(None, f"not in {radio_dir}: `radio --download` takes it from its distributors")
    say("Room")
    place = options.work
    while not place.exists():
        place = place.parent
    free, needed = shutil.disk_usage(place).free, image.ROOM + (0 if found else media.IPSW_SIZE)
    tell(free >= needed, f"{human(free)} free in {options.work}, {human(needed)} needed at most")
    say("ready" if not bad else f"{bad} things are missing")
    return EXIT_MISSING if bad else 0


# ---- the restore image ----


def ipsw(options: argparse.Namespace) -> int:
    path = options.ipsw or media.find_ipsw(media.usual_folders(options.work))
    if path is None and not options.download:
        folders = ", ".join(str(folder) for folder in media.usual_folders(options.work))
        raise InstallError(
            f"{media.IPSW_NAME} is in none of {folders}",
            hint=f"--ipsw FILE says where it is; --download takes it from Apple "
            f"({human(media.IPSW_SIZE)}, {media.IPSW_URL})",
            code=EXIT_MISSING,
        )
    if options.dry_run:
        say(
            f"would check the size and the SHA-256 of {path}"
            if path
            else f"would download {media.IPSW_URL} ({human(media.IPSW_SIZE)}) into {options.work}"
        )
        return 0
    if path is None:
        path = media.download_ipsw(options.work)
    media.check_ipsw(path)
    say(f"{path}: macOS {media.VERSION} ({media.BUILD}), the SHA-256 is Apple's")
    return 0


# ---- the radio firmware ----


def radio_command(options: argparse.Namespace) -> int:
    folder = options.work / "radio"
    if options.dry_run:
        if options.download:
            missing = [entry for entry in radio.FILES if not radio.is_right(folder, entry)]
            if not missing:
                say(f"{folder}: all {len(radio.FILES)} files are there and right")
            else:
                total = sum(entry.size for entry in missing)
                say(f"would download {len(missing)} files ({human(total)}) into {folder}")
                for entry in missing:
                    say(f"  {entry.name} ({human(entry.size)}) <- {entry.url}")
        else:
            say(f"would check the {len(radio.FILES)} firmware files in {folder}")
        return 0
    if options.download:
        radio.download(folder)
        say(f"{folder}: {len(radio.FILES)} files, each SHA-256 right")
        return 0
    present = radio.have(folder)
    say(
        f"Radio firmware in {folder}: all {len(radio.FILES)} files are there and right"
        if present
        else f"Radio firmware in {folder}: not all here yet"
    )
    for entry in radio.FILES:
        path = folder / entry.name
        if radio.is_right(folder, entry):
            state = "ok"
        elif path.is_file():
            state = "wrong"
        else:
            state = "missing"
        say(f"  {state:<8} {entry.name} ({human(entry.size)})  {entry.url}")
    if not present:
        say("run `radio --download` to take them from their distributors")
    return 0


def _ask_radio() -> bool:
    while True:
        answer = ask(RADIO_QUESTION).strip().lower()
        if answer in ("", "y", "yes"):
            return True
        if answer in ("n", "no"):
            return False
        say("  answer y or n")


def _resolve_radio(options: argparse.Namespace) -> dict[str, Path]:
    if options.radio_firmware is not None:
        return image.radio_files(options.radio_firmware)
    if options.no_radio:
        return {}
    folder = options.work / "radio"
    if radio.have(folder):
        if not options.dry_run:
            say(f"Using the radio firmware in {folder} ({len(radio.FILES)} files, checked).")
        return image.radio_files(folder)
    if options.dry_run or not sys.stdin.isatty():
        return {}
    if _ask_radio():
        radio.download(folder)
        return image.radio_files(folder)
    return {}


# ---- the image ----


def _password(options: argparse.Namespace) -> str:
    """From the file, or typed twice. A slip of the hand is asked again (Pectin, issue 62)."""
    typed = options.password_file is None
    if typed and not sys.stdin.isatty():
        raise InstallError("a password is needed", hint="--password-file FILE", code=EXIT_USAGE)
    while True:
        if typed:
            try:
                password = getpass.getpass("Password of the account (it is not shown): ")
                same = password == getpass.getpass("The same again: ")
            except EOFError:
                raise InstallError("no answer", code=EXIT_USAGE) from None
        else:
            text = options.password_file.read_text(encoding="utf-8")
            password, same = text.splitlines()[0] if text else "", True
        if not same:
            problem = "the two are not the same"
        else:
            problem = settings.password_problem(password)
            if not problem:
                return password
        if not typed:
            raise InstallError(problem, code=EXIT_USAGE)
        say(f"  {problem}")


def _answer(value: str | None, question: str, default: str) -> str:
    """The option, or the answer; the default for an empty one, or without a terminal."""
    if value is not None:
        return value
    if not sys.stdin.isatty():
        return default
    return ask(f"{question} [{default}]: ").strip() or default


def choices(options: argparse.Namespace) -> rootfs.Choices:
    """The account and the settings: options first, questions for what they do not say. The rules
    are ``settings.check_settings``; the first problem stops, as a wrong answer always did."""
    if options.name is None:
        say("The account of the Pi's macOS (an administrator):")
    name = options.name or ask("  Short name, in small letters: ").strip()
    problem = settings.name_problem(name)
    if problem is not None:
        raise InstallError(problem.text, code=EXIT_USAGE)
    full = _answer(options.full_name, "  Full name", name.capitalize())
    password = _password(options)
    host = _answer(options.hostname, "  Name of the computer", settings.DEFAULT_HOSTNAME)
    language = _answer(options.language, "  Language", settings.mac_language())
    keyboards = f"  Keyboard ({', '.join(rootfs.KEYBOARDS)})"
    keyboard = _answer(options.keyboard, keyboards, settings.usual_keyboard(language))
    zone = _answer(options.timezone, "  Time zone", settings.mac_zone())
    if options.autologin:
        say("  Automatic login: the password can be read back by whoever holds the disk.")
    given = {
        "name": name,
        "full_name": full,
        "password": password,
        "hostname": host,
        "language": language,
        "keyboard": keyboard,
        "timezone": zone,
        "autologin": options.autologin,
    }
    problems, filled = settings.check_settings(given)
    if problems:
        raise InstallError(problems[0].text, code=EXIT_USAGE)
    return settings.choices_of(filled)


_usual_keyboard = settings.usual_keyboard


def _given_media(options: argparse.Namespace) -> media.Media | None:
    parts = (options.os_image, options.system_cryptex, options.collection, options.trust_cache)
    if not any(parts):
        return None
    if not all(parts):
        raise InstallError(
            "--os-image, --system-cryptex, --collection and --trust-cache go together",
            code=EXIT_USAGE,
        )
    return media.Media(
        options.os_image,
        options.system_cryptex,
        options.app_cryptex,
        options.collection,
        tuple(options.trust_cache),
    )


def make_image(options: argparse.Namespace) -> int:
    given = _given_media(options)
    source = options.ipsw or (None if given else media.find_ipsw(media.usual_folders(options.work)))
    if given is None and source is None:
        raise InstallError(
            "there is no restore image", hint="`ipsw` finds it or downloads it", code=EXIT_MISSING
        )
    radio_map = _resolve_radio(options)
    request = image.Request(
        kit=KIT,
        work=options.work,
        out=options.out or options.work / "darwin-pi5.img",
        size=options.size,
        profile=options.profile,
        local_network=options.local_network,
        second_screen=options.second_screen,
        ipsw=source,
        media=given,
        radio=radio_map,
        choices=lambda: choices(options),
        again=options.again,
        keep_parts=options.keep_parts,
    )
    if options.dry_run:
        for number, step in enumerate(image.steps(request), 1):
            say(f"{number}. would {step}")
        return 0
    for note in image.radio_notes(request.radio):
        say(note)
    out = image.make(request)
    say(f"Next: ./darwin-pi5-install write {out}")
    return 0


def check_image(options: argparse.Namespace) -> int:
    if options.dry_run:
        say(f"would read {options.image} whole, then run fsck_msdos -n and fsck_apfs -n on it")
        return 0
    if not options.image.is_file():
        raise InstallError(f"{options.image} is not a file", code=EXIT_MISSING)
    verify.check_image(options.image)
    if options.quick:
        say(f"{options.image}: right, by our own reading (without Apple's fsck)")
    else:
        verify.check_with_apple(options.image)
        say(f"{options.image}: right")
    return 0


# ---- the drive ----


def show_drives(_options: argparse.Namespace) -> int:
    found = hosts.host().list_drives()
    good = [drive for drive in found if not drive.refused]
    say("Drives that may be written:" if good else "No drive may be written.")
    for drive in good:
        say(f"  {drive.line()}")
    for drive in found:
        if drive.refused:
            say(f"  not {drive.device} ({drive.name}): {drive.refused}")
    return 0


def write(options: argparse.Namespace) -> int:
    path = options.image.resolve()
    if not path.is_file():
        raise InstallError(f"{path} is not a file", code=EXIT_MISSING)
    say("== the image")
    verify.check_image(path, lambda line: say(f"   {line}"))
    here = hosts.host()
    found = here.list_drives(needed=path.stat().st_size)
    device = options.drive
    if device is None:
        show_drives(options)
        device = ask("Which one? ").strip()
    drive = drives.choose(device, found)
    if options.dry_run:
        say(f"would erase and write {drive.line()}")
        say(f"would write {human(path.stat().st_size)}, read it all back, and eject the drive")
        return 0
    drives.confirm(drive, ask, options.confirm_name)
    if here.is_admin() and sys.platform != "darwin":
        drives.write_as_root(path, drive.device, drive.fingerprint)
    elif sys.platform == "win32":
        raise InstallError(
            "nothing was written: Windows lets only an administrator write to a whole drive",
            hint=here.how_to_be_admin(),
            code=EXIT_REFUSED,
        )
    else:
        _write_by_sudo(path, drive)
    pi = "put it on a blue USB port of the Pi, and power it on."
    if drives.eject(drive.device):
        say(f"{drive.name} is ready and ejected: {pi}")
    else:
        say(f"{drive.name} is ready, and still connected: wait until its light is still,")
        say(f"unplug it, then {pi}")
    return 0


def _write_by_sudo(path: Path, drive: drives.Drive) -> None:
    system = "macOS" if sys.platform == "darwin" else "Linux"
    say(f"{system} lets only root write to a whole drive: the next step asks for YOUR password on")
    say("this computer (sudo), and does nothing else as root than write this drive and read it")
    say("back.")
    command = ["sudo", "--", sys.executable, "-I", str(KIT / "darwin-pi5-install"), "write-as-root"]
    done = os.spawnvp(
        os.P_WAIT, "sudo", [*command, str(path), drive.device, "--fingerprint", drive.fingerprint]
    )
    if done:
        raise InstallError(
            "the drive was not written whole: it does not start as it is",
            hint="run the same command again",
        )


def write_as_root(options: argparse.Namespace) -> int:
    drives.write_as_root(options.image, options.device, options.fingerprint)
    return 0


def serve_command(_options: argparse.Namespace) -> int:
    """The engine of the window (tools/window/README.md): requests in, answers and events out."""
    code = service.serve(sys.stdin.buffer, service.kept_stdout(), tools=service.Tools.given())
    # the thread that reads the requests still waits in standard input, whose lock Python wants at
    # its own end: it would abort there ("could not acquire lock for … stdin")
    sys.stderr.flush()
    os._exit(code)


def job_command(_options: argparse.Namespace) -> int:
    """What ``serve`` starts for one ``start``: the request on stdin, the events on stdout."""
    return service.job(*service.job_streams(), tools=service.Tools.given())


# ---- the command line ----


def parser() -> argparse.ArgumentParser:
    top = argparse.ArgumentParser(
        prog="darwin-pi5-install",
        description="Make a disk that starts macOS on a Raspberry Pi 5, from your own restore "
        "image. Experimental: use a drive and a Pi with nothing on them that you need.",
    )
    commands = top.add_subparsers(dest="command", required=True, metavar="COMMAND")

    def add(name: str, what: str, action: Callable[[argparse.Namespace], int]):
        command = commands.add_parser(name, help=what, description=what)
        command.set_defaults(action=action)
        command.add_argument("--dry-run", action="store_true", help="say what would be done")
        return command

    look = add("doctor", "what this computer has and lacks", doctor)
    restore = add("ipsw", "find the restore image, or download it when you say so", ipsw)
    restore.add_argument("--download", action="store_true", help="from Apple's public server")
    wireless = add("radio", "check or download the Wi-Fi and Bluetooth firmware", radio_command)
    wireless.add_argument("--download", action="store_true", help="from their distributors")
    wireless.add_argument("--work", type=Path, default=WORK, metavar="DIR", help=f"({WORK})")
    make = add("image", "make the disk image", make_image)
    for command in (look, restore, make):
        command.add_argument("--ipsw", type=Path, metavar="FILE", help="your restore image")
        command.add_argument("--work", type=Path, default=WORK, metavar="DIR", help=f"({WORK})")
    make.add_argument("--out", type=Path, metavar="FILE", help="(WORK/darwin-pi5.img)")
    make.add_argument(
        "--size", type=parse_size, default=image.DEFAULT_SIZE, help="of macOS's part (56g)"
    )
    make.add_argument("--profile", choices=tuple(PROFILES), default="strict", help="(strict)")
    make.add_argument(
        "--local-network", action="store_true", help="keep the Pi off the Internet (no web)"
    )
    make.add_argument(
        "--second-screen",
        action="store_true",
        help="drive the other HDMI port too (not tried with a monitor yet; takes 99 MB)",
    )
    make.add_argument(
        *("--radio-firmware", "--wifi-firmware"),
        type=Path,
        metavar="DIR",
        help="folder of Wi-Fi and Bluetooth firmware (wins over WORK/radio)",
    )
    make.add_argument(
        "--no-radio",
        action="store_true",
        help="leave Wi-Fi and Bluetooth off, without asking",
    )
    make.add_argument("--again", action="store_true", help="make everything anew")
    make.add_argument("--keep-parts", action="store_true", help="keep the parts of the disk")
    who = make.add_argument_group("the account and the settings (asked for when not given)")
    who.add_argument("--name", help="short name")
    who.add_argument("--full-name")
    who.add_argument("--password-file", type=Path, metavar="FILE", help="its first line")
    who.add_argument("--autologin", action="store_true", help="open the session by itself")
    who.add_argument("--hostname")
    who.add_argument("--language", metavar="xx-YY")
    who.add_argument("--keyboard", choices=tuple(rootfs.KEYBOARDS))
    who.add_argument("--timezone", metavar="AREA/CITY")
    parts = make.add_argument_group("parts opened already, in place of a restore image")
    for name in ("--os-image", "--system-cryptex", "--app-cryptex", "--collection"):
        parts.add_argument(name, type=Path, metavar="FILE")
    parts.add_argument("--trust-cache", type=Path, action="append", metavar="FILE")

    check = add("verify", "check an image", check_image)
    check.add_argument("image", type=Path)
    check.add_argument("--quick", action="store_true", help="without Apple's fsck")
    add("list-drives", "the drives that may be written", show_drives)
    put = add("write", "write an image on a drive", write)
    put.add_argument("image", type=Path)
    put.add_argument("--drive", metavar="diskN")
    put.add_argument("--confirm-name", metavar="NAME", help="the drive's name, for a script")
    root = commands.add_parser("write-as-root")  # not in the help: `write` starts it
    root.set_defaults(action=write_as_root)
    root.add_argument("image", type=Path)
    root.add_argument("device")
    root.add_argument("--fingerprint", required=True)
    engine = commands.add_parser("serve")  # not in the help: the window's shell starts it
    engine.set_defaults(action=serve_command)
    job = commands.add_parser("job")  # not in the help: `serve` starts it, one for each `start`
    job.set_defaults(action=job_command)
    return top


def main(argv: list[str] | None = None) -> int:
    options = parser().parse_args(argv)
    try:
        return options.action(options)
    except InstallError as error:
        print(f"error: {error}", file=sys.stderr)
        if error.hint:
            print(f"  -> {error.hint}", file=sys.stderr)
        return error.code
    except KeyboardInterrupt:
        print("\nstopped; the same command goes on from here", file=sys.stderr)
        return 130
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_ERROR


if __name__ == "__main__":  # python -m tools.installer.cli, from the repository
    raise SystemExit(main())
