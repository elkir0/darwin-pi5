"""The words of the window of "Pi Companion" (tools/companion), without Swift nor macOS.

Every key the Swift files use is in both languages, and every group of services.tsv has its words.
"""

from __future__ import annotations

import plistlib
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
COMPANION = ROOT / "tools" / "companion"
RESOURCES = COMPANION / "Resources"
LANGUAGES = ("en", "fr")
SWIFT = sorted((COMPANION / "Sources" / "App").glob("*.swift"))

ENTRY = re.compile(r'^"((?:[^"\\]|\\.)+)" = "((?:[^"\\]|\\.)*)";$')
# A key in the source: words with dots between them, some of which Swift fills in.
KEY = re.compile(r'"((?:[a-z]+|\\\([\w.]+\))(?:\.(?:[a-z]+|\\\([\w.]+\)))+)"')
PLACE = re.compile(r"%(?:\d\$)?[@d]")
PRESETS = ("fast", "full")


def strings(language: str, table: str = "Localizable") -> dict[str, str]:
    """The entries of a strings file; one a line, comments on their own lines."""
    found: dict[str, str] = {}
    text = (RESOURCES / f"{language}.lproj" / f"{table}.strings").read_text(encoding="utf-8")
    for line in re.sub(r"/\*.*?\*/", "", text, flags=re.S).splitlines():
        if not line.strip():
            continue
        entry = ENTRY.match(line)
        assert entry, f"{language}/{table}: {line!r}"
        key, words = entry.groups()
        assert key not in found, f"{language}/{table}: {key} twice"
        found[key] = words
    return found


def groups() -> dict[str, str]:
    """The groups of services.tsv, in its order, and their kinds."""
    lines = (ROOT / "tools" / "guest-update" / "services.tsv").read_text().splitlines()
    rows = [line.split("\t") for line in lines if line and not line.startswith("#")]
    return {row[0]: row[1] for row in rows}


def used_keys() -> set[str]:
    """The keys of the Swift files, with every value Swift can put in them."""
    keys: set[str] = set()
    for path in SWIFT:
        # Only where words are asked for: a symbol ("hare.fill") has the shape of a key too.
        for line in path.read_text(encoding="utf-8").splitlines():
            if not re.search(r"Words\.(text|known)\(|section\(|heading\(|part\(", line):
                continue
            for key in KEY.findall(line):
                if key.startswith("group."):
                    keys |= {key.replace("\\(id)", group) for group in wanted_groups(key)}
                elif key.startswith("preset."):
                    keys |= {key.replace("\\(preset.rawValue)", preset) for preset in PRESETS}
                else:
                    keys.add(key)
    return keys


def wanted_groups(key: str) -> list[str]:
    """Only the groups "With care" ask before a change."""
    care = key.endswith((".on", ".off"))
    return [group for group, kind in groups().items() if not care or kind != "rest"]


@pytest.mark.parametrize("table", ["Localizable", "InfoPlist"])
def test_both_languages_have_the_same_keys(table: str) -> None:
    english, french = (strings(language, table) for language in LANGUAGES)
    assert list(english) == list(french)


@pytest.mark.parametrize("language", LANGUAGES)
def test_no_words_are_empty_or_left_as_a_key(language: str) -> None:
    for key, words in strings(language).items():
        assert words.strip() == words != "", key
        assert not re.fullmatch(r"[a-z]+(\.[a-z]+)+", words), key


def test_the_places_of_the_values_are_the_same() -> None:
    english, french = (strings(language) for language in LANGUAGES)
    for key, words in english.items():
        assert sorted(PLACE.findall(words)) == sorted(PLACE.findall(french[key])), key
        assert "%" not in PLACE.sub("", words + french[key]), key


@pytest.mark.parametrize("language", LANGUAGES)
def test_every_group_has_its_words(language: str) -> None:
    words = strings(language)
    for group, kind in groups().items():
        wanted = ["name", "line", "stops", "needs"] + (["on", "off"] if kind != "rest" else [])
        assert [w for w in wanted if f"group.{group}.{w}" not in words] == [], group


def test_the_keys_of_the_program_and_of_the_files_are_the_same() -> None:
    used = used_keys()
    assert len(used) > 60  # the search above still finds them
    assert not {key for key in used if "\\" in key}, "a key built in a way this test does not know"
    words = set(strings("en"))
    assert used - words == set(), "used, and without words"
    assert words - used == set(), "words nobody shows"


def test_the_window_knows_the_groups_and_their_kinds() -> None:
    look = (COMPANION / "Sources" / "App" / "Look.swift").read_text(encoding="utf-8")
    assert dict(re.findall(r'Face\(id: "(\w+)", kind: \.(\w+),', look)) == groups()
    assert re.findall(r'Face\(id: "(\w+)"', look) == list(groups())


def test_french_spaces_do_not_break() -> None:
    for key, words in strings("fr").items():
        assert not re.search(r" [:;?!»]|« ", words), key


def test_the_property_list() -> None:
    info = plistlib.loads((COMPANION / "Info.plist").read_bytes())
    assert info["CFBundleIdentifier"] == "org.darwin-pi5.companion.app"
    assert info["CFBundleShortVersionString"] == "1.0"
    assert info["LSMinimumSystemVersion"] == "14.0"
    assert info["CFBundleExecutable"] == "PiCompanion"
    assert info["CFBundleLocalizations"] == list(LANGUAGES)
    assert (RESOURCES / f"{info['CFBundleIconFile']}.icns").stat().st_size < 300_000
    # What Finder shows is the English name, unless a language has its own.
    assert info["CFBundleDisplayName"] == strings("en", "InfoPlist")["CFBundleDisplayName"]
    for language in LANGUAGES:
        names = strings(language, "InfoPlist")
        assert names["CFBundleDisplayName"] == strings(language)["app.name"]


def test_lines_of_swift_are_not_too_long() -> None:
    for path in [*SWIFT, COMPANION / "icon" / "make-icon.swift"]:
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            assert len(line) <= 110 and "\t" not in line, f"{path.name}:{number}"


@pytest.mark.skipif(shutil.which("plutil") is None, reason="plutil is macOS's")
def test_plutil_accepts_the_files() -> None:
    files = [
        COMPANION / "Info.plist",
        COMPANION / "PiCompanion.entitlements",
        *RESOURCES.glob("*.lproj/*.strings"),
    ]
    assert len(files) == 6
    subprocess.run(["plutil", "-lint", *map(str, files)], check=True, capture_output=True)
