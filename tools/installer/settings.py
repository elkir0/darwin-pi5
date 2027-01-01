"""The account and the settings of the Pi's macOS: the rules, the defaults taken from this Mac, and
the lists that the window offers.

The rules are one function that gives every problem (:func:`check_settings`): the command line
raises the first, the engine of the window shows them all. The password is among the settings: no
problem ever says it back.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import sys
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import cast

from tools.installer import rootfs
from tools.installer.common import InstallError, run

NAME = re.compile(r"[a-z_][a-z0-9_-]{0,30}")
HOSTNAME = re.compile(r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?")
LANGUAGE = re.compile(r"[a-z]{2,3}(?:-[A-Z][a-z]{3})?-[A-Z]{2}")
ZONE = re.compile(r"[A-Za-z0-9_+-]+(?:/[A-Za-z0-9_+-]+)*")
RESERVED_NAMES = frozenset(
    {"root", "daemon", "nobody", "admin", "guest", "wheel", "staff", "shared"}
)
DEFAULT_HOSTNAME = "darwin-pi5"
PASSWORD_RULE = "a password has 4 characters at least, letters without accents, digits, signs"
TEXT_FIELDS = ("name", "full_name", "password", "hostname", "language", "keyboard", "timezone")
FLAG_FIELDS = ("autologin", "second_screen", "local_network")
# how each setting is named in the sentences of the command line, and what a right answer looks like
WHAT = {
    "name": "a short name",
    "full_name": "a full name",
    "password": "a password",
    "hostname": "a name of a computer",
    "language": "a language",
    "keyboard": "a keyboard",
    "timezone": "a time zone",
}
EXAMPLE = {
    "name": "marie",
    "full_name": "Marie",
    "hostname": "darwin-pi5",
    "language": "fr-FR",
    "keyboard": "us",
    "timezone": "Europe/Paris",
}
ZONEINFO = Path("/usr/share/zoneinfo")
NOTHING: Mapping[str, str] = {}


def zone_database() -> bool:
    """Whether this computer has the zone database. Never on Windows, whatever ``C:\\usr`` has."""
    return sys.platform != "win32" and ZONEINFO.is_dir()


def zones() -> tuple[str, ...]:
    """The names of the zone database, in order: ``Europe/Paris``, ``Etc/UTC``… Where the folder
    of the database is not there (Windows), the list made on a Mac is given instead
    (:data:`tools.installer.zones.ZONES`)."""
    if not zone_database():
        from tools.installer import zones as made

        return made.ZONES
    return tuple(timezones())


def known_zone(zone: str) -> bool:
    """Whether the zone database has this name: a file where it is, a name of the list elsewhere."""
    if zone_database():
        return (ZONEINFO / zone).is_file()
    return zone in zones()


# the languages of macOS that are the most usual, each as macOS names it in its own words
LANGUAGES: tuple[tuple[str, str], ...] = (
    ("ar-EG", "العربية (مصر)"),
    ("bg-BG", "Български (България)"),
    ("ca-ES", "Català (Catalunya)"),
    ("cs-CZ", "Čeština (Česko)"),
    ("da-DK", "Dansk (Danmark)"),
    ("de-AT", "Deutsch (Österreich)"),
    ("de-CH", "Deutsch (Schweiz)"),
    ("de-DE", "Deutsch (Deutschland)"),
    ("el-GR", "Ελληνικά (Ελλάδα)"),
    ("en-AU", "English (Australia)"),
    ("en-CA", "English (Canada)"),
    ("en-GB", "English (United Kingdom)"),
    ("en-US", "English (United States)"),
    ("es-ES", "Español (España)"),
    ("es-MX", "Español (México)"),
    ("fi-FI", "Suomi (Suomi)"),
    ("fr-CA", "Français (Canada)"),
    ("fr-CH", "Français (Suisse)"),
    ("fr-FR", "Français (France)"),
    ("he-IL", "עברית (ישראל)"),
    ("hi-IN", "हिन्दी (भारत)"),
    ("hu-HU", "Magyar (Magyarország)"),
    ("id-ID", "Indonesia (Indonesia)"),
    ("it-IT", "Italiano (Italia)"),
    ("ja-JP", "日本語 (日本)"),
    ("ko-KR", "한국어 (대한민국)"),
    ("ms-MY", "Bahasa Melayu (Malaysia)"),
    ("nb-NO", "Norsk bokmål (Norge)"),
    ("nl-BE", "Nederlands (België)"),
    ("nl-NL", "Nederlands (Nederland)"),
    ("pl-PL", "Polski (Polska)"),
    ("pt-BR", "Português (Brasil)"),
    ("pt-PT", "Português (Portugal)"),
    ("ro-RO", "Română (România)"),
    ("ru-RU", "Русский (Россия)"),
    ("sk-SK", "Slovenčina (Slovensko)"),
    ("sv-SE", "Svenska (Sverige)"),
    ("th-TH", "ไทย (ไทย)"),
    ("tr-TR", "Türkçe (Türkiye)"),
    ("uk-UA", "Українська (Україна)"),
    ("vi-VN", "Tiếng Việt (Việt Nam)"),
    ("zh-Hans-CN", "中文 (简体, 中国大陆)"),
    ("zh-Hant-HK", "中文 (繁體, 香港)"),
    ("zh-Hant-TW", "中文 (繁體, 台灣)"),
)


@dataclass(frozen=True)
class Problem:
    """One setting that cannot be used: which, why (``missing``, ``invalid``, ``reserved`` or
    ``unknown``), and the sentence of the command line."""

    field: str
    key: str
    text: str


def password_problem(password: str) -> str:
    """Why the password cannot be used, or nothing. The password itself is never said."""
    if len(password) < 4 or not all(" " <= char <= "~" for char in password):
        return PASSWORD_RULE
    return ""


def name_problem(name: str) -> Problem | None:
    """What is wrong with the short name, if anything: the command line asks nothing else until
    the name is right."""
    if not NAME.fullmatch(name):
        return Problem("name", "invalid", f"{name!r} is not a short name (example: marie)")
    if name in RESERVED_NAMES or name.startswith("_"):
        return Problem("name", "reserved", f"{name!r} is a name of the system's")
    return None


def check_settings(
    given: Mapping[str, object], defaults: Mapping[str, str] = NOTHING
) -> tuple[list[Problem], dict[str, object]]:
    """Every problem of the settings, in the order the command line asks the questions, and the
    settings with their defaults filled in (to be read only when there is no problem). A setting
    that is empty takes its default, as an empty answer does on the command line."""
    problems: list[Problem] = []
    filled: dict[str, object] = {}

    def text(field: str) -> str | None:
        """The setting as text, stripped, with its default when empty; ``None`` when it is not."""
        value = given.get(field)
        if value is None:
            value = defaults.get(field)  # not sent at all: what this Mac uses
        if not isinstance(value, str):
            if value is None:
                sentence = f"{WHAT[field]} is needed"
            elif field == "password":
                sentence = PASSWORD_RULE
            else:
                sentence = f"{value!r} is not {WHAT[field]} (example: {EXAMPLE[field]})"
            problems.append(Problem(field, "missing" if value is None else "invalid", sentence))
            filled[field] = ""
            return None
        value = value.strip() or defaults.get(field, "")
        filled[field] = value
        return value

    def wrong(field: str, key: str, sentence: str) -> None:
        problems.append(Problem(field, key, sentence))

    name = text("name")
    if name is not None:
        problem = name_problem(name)
        if problem is not None:
            problems.append(problem)

    given_full = given.get("full_name")
    if given_full is not None and not isinstance(given_full, str):
        wrong("full_name", "invalid", f"{given_full!r} is not a full name")
        given_full = ""
    full = (given_full or "").strip()  # the short name, capitalized, when nothing is said
    filled["full_name"] = full or (name or "").capitalize()

    password = text("password")
    if password is not None and password_problem(password):
        wrong("password", "invalid", PASSWORD_RULE)

    host = text("hostname")
    if host is not None and not HOSTNAME.fullmatch(host):
        wrong("hostname", "invalid", f"{host!r} is not a name of a computer (example: darwin-pi5)")
    language = text("language")
    if language is not None and not LANGUAGE.fullmatch(language):
        wrong("language", "invalid", f"{language!r} is not a language (example: fr-FR)")
    zone = text("timezone")
    if zone is not None and not ZONE.fullmatch(zone):
        wrong("timezone", "invalid", f"{zone!r} is not a time zone (example: Europe/Paris)")

    # the keyboard goes with the language that was chosen, not with the Mac's
    keyboard = given.get("keyboard")
    if keyboard is not None and not isinstance(keyboard, str):
        wrong("keyboard", "invalid", f"{keyboard!r} is not a keyboard (example: us)")
        keyboard = ""
    elif isinstance(keyboard, str):
        keyboard = keyboard.strip()
    keyboard = keyboard or usual_keyboard(language or defaults.get("language", "en-US"))
    filled["keyboard"] = keyboard
    if keyboard not in rootfs.KEYBOARDS:
        wrong("keyboard", "unknown", f"no keyboard is called {keyboard!r}")
    if zone is not None and zone and not known_zone(zone):
        wrong("timezone", "unknown", f"no time zone is called {zone!r}")

    for field in FLAG_FIELDS:
        value = given.get(field, False)
        if not isinstance(value, bool):
            wrong(field, "invalid", f"{field.replace('_', ' ')} is true or false")
        filled[field] = value if isinstance(value, bool) else False
    return problems, filled


def choices_of(filled: Mapping[str, object]) -> rootfs.Choices:
    """The settings, checked already, as the step of the volumes takes them."""
    return rootfs.Choices(
        cast(str, filled["name"]),
        cast(str, filled["full_name"]),
        cast(str, filled["password"]),
        bool(filled["autologin"]),
        cast(str, filled["hostname"]),
        cast(str, filled["language"]),
        cast(str, filled["keyboard"]),
        cast(str, filled["timezone"]),
    )


# ---- what this Mac uses ----


def usual_keyboard(language: str) -> str:
    """The keyboard that most people of a language have, among those that the installer knows."""
    parts = language.split("-")
    by_country = {"CA": "canadian", "GB": "british", "IE": "british"}
    if parts[-1] == "CH":
        return "swiss-german" if parts[0] == "de" else "swiss-french"
    if parts[-1] in by_country and (parts[0], parts[-1]) != ("en", "CA"):
        return by_country[parts[-1]]
    return {"fr": "french", "de": "german"}.get(parts[0], "us")


def mac_zone() -> str:
    """The zone of this computer, as the zone database names it. Windows has no zone database:
    its host reads the name Windows keeps and gives it a name of the list."""
    if sys.platform == "win32":
        from tools.installer import hosts

        zone = hosts.host().zone()
        return zone if zone in zones() else "Etc/UTC"
    link = os.path.realpath("/etc/localtime")
    return link.split("zoneinfo/", 1)[1] if "zoneinfo/" in link else "Etc/UTC"


def mac_language() -> str:
    """The first language of this computer that has a region, as the installer writes it.
    Windows has no ``LANG``: its host asks the system."""
    if sys.platform == "win32":
        from tools.installer import hosts

        found = LANGUAGE.match(hosts.host().language().replace("_", "-"))
        return found.group(0) if found else "en-US"
    if sys.platform != "darwin":
        import locale

        given = os.environ.get("LANG") or (locale.getlocale()[0] or "")
        match = LANGUAGE.match(given.split(".")[0].replace("_", "-"))
        return match.group(0) if match else "en-US"
    try:
        text = run(["defaults", "read", "-g", "AppleLanguages"], what="defaults").decode()
    except InstallError:
        return "en-US"
    match = LANGUAGE.search(text)
    return match.group(0) if match else "en-US"


def mac_defaults() -> dict[str, str]:
    """What is used for what the user says nothing: the language, the keyboard and the zone of
    this Mac, and the name of the computer."""
    language = mac_language()
    return {
        "language": language,
        "keyboard": usual_keyboard(language),
        "timezone": mac_zone(),
        "hostname": DEFAULT_HOSTNAME,
    }


# ---- what the window shows ----


def languages(mac: str) -> list[dict[str, str]]:
    """The usual languages, each in its own words; the Mac's own first when it is not among them."""
    listed = [{"id": key, "name": name} for key, name in LANGUAGES]
    if mac and mac not in {key for key, _ in LANGUAGES}:
        listed.insert(0, {"id": mac, "name": mac})
    return listed


def timezones() -> list[str]:
    """The names of the zone database of this Mac, in order: ``Europe/Paris``, ``Etc/UTC``… An
    empty list where the folder of the database is not there (see :func:`zones`)."""
    if not zone_database():  # Windows: zones() has the list made on a Mac
        return []
    found = []
    for path in ZONEINFO.rglob("*"):
        try:
            if path.is_symlink() or not path.is_file():
                continue
            with path.open("rb") as handle:
                if handle.read(4) == b"TZif":
                    found.append(path.relative_to(ZONEINFO).as_posix())
        except OSError:
            continue  # cannot be read now: it is not a zone to offer
    return sorted(found)
