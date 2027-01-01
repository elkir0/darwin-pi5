"""The window of the installer (tools/window/ui): its words, its policy, its ids, its colours.

Nothing here opens a window: the words are read, the keys are counted, the contrast is worked out.
"""

from __future__ import annotations

import json
import plistlib
import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
WINDOW = ROOT / "tools" / "window"
UI = WINDOW / "ui"
MAC = WINDOW / "mac"
LANGUAGES = ("en", "fr")
SCRIPTS = ("logic.js", "bridge.js", "demo.js", "app.js", "missing.js")
PAGES = ("index.html", "missing.html")
PLACE = re.compile(r"\{(\w+)\}")
URL = re.compile(r"(?:https?|wss?|ftp)://|\bwww\.", re.I)
# What may give words: the call with a literal, or with a family of the contract.
CALL = re.compile(r"(?<!function )\bt\(([^,)\n]*)")
LITERAL = re.compile(r"""^(?:'([^']*)'|"([^"]*)")$""")
FAMILY = re.compile(r"""^(?:'([a-z.]+)'|"([a-z.]+)") \+ [\w.]+(?: \+ '(\.[a-z]+)')?$""")
# What must not be in a script: the engine's words are never written as code nor as HTML.
FORBIDDEN = (
    "innerHTML",
    "outerHTML",
    "insertAdjacentHTML",
    "document.write",
    "eval(",
    "new Function(",
)
# The errors that have a sentence of advice too ("what to do").
HINTED = {
    "bad-request",
    "not-a-drive",
    "settings",
    "another-drive",
    "drive-refused",
    "another-name",
    "room",
    "exists",
    "busy",
    "engine-gone",
    "in-use",
    "clock",
    "not-allowed",
    "internal",
}
# The keys of the errors that are ours: the contract does not name them.
OWN_ERRORS = ("no-engine", "engine-gone", "unknown", "password2")
STATES = ("todo", "here", "done", "bad")
VARIANT = re.compile(r"@(windows|linux)$")
# Keys whose text on Windows still speaks of the Pi's Mac or of macOS as the installed system.
WINDOWS_MAC_ALLOWED = {"w3.pi"}
WINDOWS_MACOS_ALLOWED = {
    "step.2",
    "w1.what",
    "w1.kit",
    "w1.honest",
    "w3.language.help",
    "w4.erase.body",
    "w4.erase.body.empty",
    "error.volumes",
    "stage.volumes",
    "stage.volumes.now",
}
WINDOWS_FORBIDDEN = re.compile(
    r"\b(?:finder|sudo|terminal|system settings|réglages système|xcode-select)\b",
    re.I,
)


def words(language: str) -> dict[str, str]:
    text = (UI / "words" / f"{language}.json").read_text(encoding="utf-8")
    return json.loads(text)


def contract() -> dict[str, tuple[str, ...]]:
    """The keys of the contract, read where its page (tools/window/README.md) names them."""
    # The lists wrap from line to line: they are read as one.
    text = re.sub(r"\s+", " ", (WINDOW / "README.md").read_text(encoding="utf-8"))
    listed = r"((?:`[a-z-]+`(?:, )?)+)"

    def names(line: str) -> tuple[str, ...]:
        return tuple(re.findall(r"`([a-z-]+)`", line))

    line = "The stages, in order, each only when there is something to do: "
    stages = names(re.search(line + listed, text)[1])
    refused = names(re.search(r"`key` one of " + listed, text)[1])
    paragraph = re.search(r"It is refused, before anything is done.*?\(`busy`\)", text)[0]
    refused_at_start = tuple(key for key in names(paragraph) if key not in refused)
    others = (
        "bad-request",
        "not-a-drive",
        "stopped",
        "in-use",
        "clock",
        "not-allowed",
        "internal",
    )
    for key in others:
        assert f"`{key}`" in text or f'"{key}"' in text, key
    wanted = [
        "radio",
        "download",
        "check",
        "open",
        "kernel",
        "volumes",
        "disk",
        "write",
        "read-back",
    ]
    assert stages == tuple(wanted)
    assert "settings" in refused_at_start and "busy" in refused_at_start
    return {
        "stages": stages,
        "refused": refused,
        "refused_at_start": refused_at_start,
        "others": others,
    }


def error_keys() -> set[str]:
    keys = set(OWN_ERRORS)
    for group in contract().values():
        keys |= set(group)
    return keys


def keyboards() -> tuple[str, ...]:
    """The keyboards the command line knows (tools/installer/rootfs.py), in its order."""
    text = (ROOT / "tools" / "installer" / "rootfs.py").read_text(encoding="utf-8")
    block = re.search(r"KEYBOARDS = \{(.*?)\n\}", text, re.S)[1]
    return tuple(re.findall(r'"([a-z-]+)": \(', block))


def family_keys(prefix: str, suffix: str) -> set[str]:
    """Every key of a family: `error.<key>`, `stage.<key>.now`, `state.<state>`, ..."""
    if prefix == "error.":
        members = error_keys()
        if suffix == ".hint":
            members &= HINTED
    elif prefix == "stage.":
        members = set(contract()["stages"])
    elif prefix == "state.":
        members = set(STATES)
    elif prefix == "step.":
        members = set("12345")
    elif prefix == "lang.":
        members = set(LANGUAGES)
    elif prefix == "keyboard.":
        members = set(keyboards())
    elif prefix == "missing.":
        members = {"no-python", "no-kit", "no-start"}
        if not suffix:
            members.add("title")
    else:
        raise AssertionError(f"a family nobody counts: {prefix}")
    return {prefix + member + suffix for member in members}


def used_keys() -> set[str]:
    keys: set[str] = set()
    for name in ("app.js", "missing.js"):
        text = (UI / name).read_text(encoding="utf-8")
        for argument in CALL.findall(text):
            literal = LITERAL.match(argument)
            if literal:
                keys.add(literal[1] or literal[2])
                continue
            family = FAMILY.match(argument)
            if family is None:
                # `t(message.getAttribute('data-i18n'))`: a key of the page, counted there.
                assert "data-i18n" in argument, f"{name}: t({argument})"
                continue
            keys |= family_keys(family[1] or family[2], family[3] or "")
    for name in PAGES:
        text = (UI / name).read_text(encoding="utf-8")
        keys |= set(re.findall(r'data-i18n(?:-aria-label)?="([^"]+)"', text))
    for path in sorted(MAC.glob("*.swift")):
        text = path.read_text(encoding="utf-8")
        keys |= set(re.findall(r'\bShell\.text\("([^"]+)"\)', text))
    return keys


def css_colours(theme: str) -> dict[str, str]:
    text = (UI / "style.css").read_text(encoding="utf-8")
    if theme == "dark":
        text = re.search(r"prefers-color-scheme: dark\) \{\s*:root \{(.*?)\}", text, re.S)[1]
    else:
        text = re.search(r":root \{(.*?)\}", text, re.S)[1]
    return dict(re.findall(r"--([\w-]+):\s*(#[0-9a-fA-F]{6})", text))


def luminance(colour: str) -> float:
    parts = [int(colour[index : index + 2], 16) / 255 for index in (1, 3, 5)]
    linear = [
        part / 12.92 if part <= 0.04045 else ((part + 0.055) / 1.055) ** 2.4 for part in parts
    ]
    weights = (0.2126, 0.7152, 0.0722)
    return sum(weight * part for weight, part in zip(weights, linear, strict=True))


def contrast(first: str, second: str) -> float:
    light, dark = sorted((luminance(first), luminance(second)), reverse=True)
    return (light + 0.05) / (dark + 0.05)


def tokens(html: str, attribute: str) -> set[str]:
    found: set[str] = set()
    for value in re.findall(rf'{attribute}="([^"]*)"', html):
        found |= set(value.split())
    return found


# ---- the words ----


def test_both_languages_have_the_same_keys_in_the_same_order() -> None:
    english, french = (words(language) for language in LANGUAGES)
    assert list(english) == list(french)


@pytest.mark.parametrize("language", LANGUAGES)
def test_no_words_are_empty_or_left_as_a_key(language: str) -> None:
    for key, sentence in words(language).items():
        assert sentence == sentence.strip() != "", key
        assert not re.fullmatch(r"[a-z]+(\.[a-z0-9_-]+)+", sentence), key


def test_the_places_of_the_values_are_the_same() -> None:
    english, french = (words(language) for language in LANGUAGES)
    for key, sentence in english.items():
        assert sorted(PLACE.findall(sentence)) == sorted(PLACE.findall(french[key])), key
        assert "{" not in PLACE.sub("", sentence + french[key]), key


@pytest.mark.parametrize("language", LANGUAGES)
def test_no_jargon_and_no_address_in_the_words(language: str) -> None:
    for key, sentence in words(language).items():
        assert not re.search(r"\b(image|payload|ipsw)\b", sentence, re.I), key
        assert not URL.search(sentence), key


def test_french_says_vous_and_keeps_its_spaces() -> None:
    for key, sentence in words("fr").items():
        assert not re.search(r"\b(tu|ton|ta|tes|t')\b", sentence), key
        assert not re.search(r" [:;?!»]|« ", sentence), key


def test_every_key_used_exists_and_none_is_unused() -> None:
    used = used_keys()
    assert len(used) > 150  # the search above still finds them
    assert not {key for key in used if key.endswith(".") or "+" in key}, "a key not counted"
    for language in LANGUAGES:
        known = set(words(language))
        plain = {key for key in known if not VARIANT.search(key)}
        variants = known - plain
        assert {VARIANT.sub("", key) for key in variants} <= plain, (
            f"{language}: variant without plain key"
        )
        assert used - plain == set(), f"{language}: used, and without words"
        assert plain - used == set(), f"{language}: words nobody shows"


def test_windows_variants_exist_in_both_languages_and_keep_places() -> None:
    english, french = (words(language) for language in LANGUAGES)
    en_variants = {key for key in english if key.endswith("@windows")}
    fr_variants = {key for key in french if key.endswith("@windows")}
    assert en_variants == fr_variants
    assert len(en_variants) >= 20
    for language, table in (("en", english), ("fr", french)):
        for key in sorted(en_variants):
            base = key.removesuffix("@windows")
            assert base in table, f"{language}: {key} has no plain key"
            assert sorted(PLACE.findall(table[key])) == sorted(PLACE.findall(table[base])), (
                f"{language}: {key} places differ from {base}"
            )


@pytest.mark.parametrize("language", LANGUAGES)
def test_windows_words_do_not_speak_of_a_mac(language: str) -> None:
    table = words(language)
    for key in sorted(table):
        if VARIANT.search(key):
            continue
        text = table.get(f"{key}@windows", table[key])
        if key not in WINDOWS_MAC_ALLOWED:
            assert not re.search(r"\bmac\b", text, re.I), f"{language}: {key} -> {text}"
        if key not in WINDOWS_MACOS_ALLOWED:
            assert not re.search(r"\bmacos\b", text, re.I), f"{language}: {key} -> {text}"
        assert not WINDOWS_FORBIDDEN.search(text), f"{language}: {key} -> {text}"


def test_mac_words_are_unchanged() -> None:
    english, french = (words(language) for language in LANGUAGES)
    assert english["w1.mac"] == "This Mac"
    assert french["w1.mac"] == "Ce Mac"
    assert "Apple silicon" in english["w1.fact.mac.ok"]
    assert "Puce Apple" in french["w1.fact.mac.ok"]
    assert "Finder" in english["error.in-use.hint"]
    assert "Finder" in french["error.in-use.hint"]
    assert "System Settings" in english["error.clock.hint"]
    assert "Réglages Système" in french["error.clock.hint"]
    assert "Terminal" in english["missing.no-python.detail"]
    assert "Terminal" in french["missing.no-python.detail"]
    assert english["error.system"] == "It is this Mac's own drive."
    assert french["error.system"] == "C’est le disque de ce Mac."


def test_a_sentence_for_each_error_and_stage_of_the_contract() -> None:
    errors = error_keys()
    assert len(errors) >= 20
    for language in LANGUAGES:
        known = set(words(language))
        assert {key for key in errors if f"error.{key}" not in known} == set(), language
        assert {f"error.{key}.hint" for key in HINTED} <= known, language
        stages = contract()["stages"]
        assert {f"stage.{key}" for key in stages} <= known, language
        assert {f"stage.{key}.now" for key in stages} <= known, language
        assert {f"keyboard.{key}" for key in keyboards()} <= known, language


# ---- the policy and the page ----


@pytest.mark.parametrize("name", PAGES)
def test_the_policy_forbids_the_network(name: str) -> None:
    html = (UI / name).read_text(encoding="utf-8")
    policies = re.findall(r'http-equiv="Content-Security-Policy" content="([^"]*)"', html)
    assert len(policies) == 1
    rules = dict(rule.strip().split(" ", 1) for rule in policies[0].split(";") if rule.strip())
    assert rules["default-src"] == "'none'"
    assert "unsafe-inline" not in rules["script-src"] and "unsafe-eval" not in rules["script-src"]
    assert rules["style-src"].strip() == "'self' file:"
    assert "connect-src" not in rules or rules["connect-src"] == "'none'"
    assert not re.search(r"https?:", policies[0])
    # The policy comes before anything the page loads.
    policy = html.index("Content-Security-Policy")
    assert policy < html.index("<script") and policy < html.index("<link")


def test_no_address_in_the_window() -> None:
    files = [*UI.glob("*.js"), *UI.glob("*.html"), *UI.glob("*.css"), *UI.glob("words/*.json")]
    assert len(files) >= 10
    for path in files:
        assert not URL.search(path.read_text(encoding="utf-8")), path.name


def test_nothing_of_the_engine_is_written_as_html() -> None:
    for name in SCRIPTS:
        text = (UI / name).read_text(encoding="utf-8")
        for forbidden in FORBIDDEN:
            assert forbidden not in text, f"{name}: {forbidden}"


def test_the_models_the_page_copies_are_there() -> None:
    html = (UI / "index.html").read_text(encoding="utf-8")
    script = (UI / "app.js").read_text(encoding="utf-8")
    models = [
        name
        for call in re.findall(r"clone\(([^)]*)\)", script)
        for name in re.findall(r"'([^']+)'", call)
    ]
    assert len(models) >= 7
    for model in models:
        assert f'<template id="{model}">' in html, model


def test_ids_and_labels_match() -> None:
    html = (UI / "index.html").read_text(encoding="utf-8")
    ids = re.findall(r'\bid="([^"]+)"', html)
    assert len(ids) == len(set(ids)), "an id twice"
    known = set(ids)
    for label in re.findall(r'<label\b[^>]*\bfor="([^"]+)"', html):
        assert label in known, label
    # The labels without a control (the groups, the dialogs) name what is there.
    for attribute in ("aria-labelledby", "aria-describedby"):
        for listed in re.findall(rf'{attribute}="([^"]+)"', html):
            assert set(listed.split()) <= known, f"{attribute}: {listed}"
    # What the scripts look for is in their page.
    for script, page in (("app.js", "index.html"), ("missing.js", "missing.html")):
        text = (UI / script).read_text(encoding="utf-8")
        page_ids = set(re.findall(r'\bid="([^"]+)"', (UI / page).read_text(encoding="utf-8")))
        for wanted in re.findall(r"\$\('([^']+)'\)", text):
            assert wanted in page_ids, f"{script}: #{wanted}"
        page_text = (UI / page).read_text()
        for call in re.findall(r"clone\(([^)]*)\)", text):
            for model in re.findall(r"'([^']+)'", call):
                assert f'<template id="{model}">' in page_text, f"{script}: {model}"
    # What the page looks for by its class is in the page.
    classes = tokens(html, "class")
    text = (UI / "app.js").read_text(encoding="utf-8")
    for name in re.findall(r"querySelector(?:All)?\('\.([\w-]+)'", text):
        assert name in classes, f".{name}"


@pytest.mark.parametrize("theme", ("light", "dark"))
def test_every_pair_of_colours_is_readable(theme: str) -> None:
    css = css_colours(theme)
    for front in ("text", "muted", "accent", "danger", "off", "focus"):
        for back in ("bg", "bg-side", "card"):
            assert contrast(css[front], css[back]) >= 4.5, f"{theme}: --{front} on --{back}"
    for front, back in (("on-accent", "accent"), ("on-danger", "danger")):
        assert contrast(css[front], css[back]) >= 4.5, f"{theme}: --{front} on --{back}"
    # The edges of the fields are seen against their ground: three to one at least.
    for back in ("bg", "card"):
        assert contrast(css["edge"], css[back]) >= 3, f"{theme}: --edge on --{back}"


def test_the_states_have_their_marks_and_the_motion_is_left_a_choice() -> None:
    css = (UI / "style.css").read_text(encoding="utf-8")
    for state in STATES:
        assert f'[data-state="{state}"]' in css, state
    assert "@media (prefers-reduced-motion: no-preference)" in css
    assert "@media (prefers-color-scheme: dark)" in css
    assert css.index("transition") > css.index("prefers-reduced-motion")


def test_the_property_list() -> None:
    info = plistlib.loads((WINDOW / "Info.plist").read_bytes())
    assert info["CFBundleIdentifier"] == "org.darwin-pi5.installer"
    assert info["CFBundleExecutable"] == "darwin-pi5-installer"
    assert info["CFBundleName"] == "darwin-pi5 Installer"
    assert info["CFBundleIconFile"] == "AppIcon"
    assert info["LSMinimumSystemVersion"] == "14.0"
    assert info["CFBundleLocalizations"] == list(LANGUAGES)
    # The version of the kit: numbers alone in the key of Apple, the whole text in ours.
    version = re.search(r'^version = "([^"]+)"$', (ROOT / "pyproject.toml").read_text(), re.M)[1]
    short = re.match(r"\d+\.\d+\.\d+", version)[0]
    assert info["CFBundleShortVersionString"] == short
    assert re.fullmatch(r"\d+", info["CFBundleVersion"])
    assert version == f"{short}b{info['CFBundleVersion']}"
    assert info["DPInstallerVersion"] == f"{short}-beta.{info['CFBundleVersion']}"


def test_the_build_leaves_the_demo_out_and_makes_the_words() -> None:
    text = (ROOT / "scripts" / "build-installer-app.sh").read_text()
    assert text.startswith("#!/usr/bin/env bash\n")
    assert "set -euo pipefail" in text
    assert "demo.js" in text and "words.js" in text
    assert "codesign --force --sign -" in text


def test_lines_of_swift_are_not_too_long() -> None:
    for path in [*sorted(MAC.glob("*.swift")), WINDOW / "icon" / "make-icon.swift"]:
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            assert len(line) <= 110 and "\t" not in line, f"{path.name}:{number}"
