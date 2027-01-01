"""The bridge between the window and its shell: the logic of the page run by JavaScriptCore, the
core of the Swift shell on the host, and the words as the build makes them. No window is opened.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
WINDOW = ROOT / "tools" / "window"
UI = WINDOW / "ui"
MAC = WINDOW / "mac"
CORE = MAC / "Core.swift"
HOST_TEST = ROOT / "tests" / "window_host.swift"
JSC = Path("/System/Library/Frameworks/JavaScriptCore.framework/Versions/Current/Helpers/jsc")

# What logic.js is asked, in a JavaScript engine without a page. It ends by a line that says all is
# right; anything else, or an exception, fails the test.
DRIVER = """
var failures = 0;
function same(got, wanted, what) {
	if (JSON.stringify(got) !== JSON.stringify(wanted)) {
		failures += 1;
		print('FAIL ' + what + ': got ' + JSON.stringify(got));
		print('   wanted ' + JSON.stringify(wanted));
	}
}
// The short name follows the full one: small letters, without accents or spaces.
same(Logic.shortName('Marie Dupont'), 'mariedupont', 'the spaces go');
same(Logic.shortName('Élise Müller'), 'elisemuller', 'the accents go');
same(Logic.shortName("O'Brien"), 'obrien', 'the apostrophe goes');
same(Logic.shortName('Jean-Luc Picard'), 'jean-lucpicard', 'a hyphen stays');
same(Logic.shortName('  Anne  de   Gaulle '), 'annedegaulle', 'the spaces around and within');
same(Logic.shortName('42 Martin'), 'martin', 'what is before the first letter goes');
same(Logic.shortName('1234'), '', 'digits only');
same(Logic.shortName('M. Curie'), 'mcurie', 'a point goes');
same(Logic.shortName('李小龙'), '', 'nothing Latin');
same(Logic.shortName(''), '', 'nothing');
same(Logic.shortName(null), '', 'nothing at all');
var long = 'abcdefghijklmnopqrstuvwxyzabcdef';
same(Logic.shortName(long), 'abcdefghijklmnopqrstuvwxyzabcde', '31 at most');
// The bar over the stages: each done one for its weight, the one going on for its share.
var stages = [{key: 'a', weight: 1}, {key: 'b', weight: 3}, {key: 'c', weight: 1}];
same(Logic.overall(stages, null, 0, 0).percent, 0, 'nothing begun');
same(Logic.overall(stages, 'a', 0, 100).now, 0, 'the first stage begins');
same(Logic.overall(stages, 'a', 50, 100).now, 0.5, 'half of the first');
same(Logic.overall(stages, 'a', 50, 100).percent, 10, 'its share of the whole');
same(Logic.overall(stages, 'b', 50, 100).now, 2.5, 'the first done, half of the second');
same(Logic.overall(stages, 'b', 50, 100).percent, 50, 'half of the whole');
same(Logic.overall(stages, 'b', 0, 0).now, 1, 'a stage without a known length: the bar waits');
same(Logic.overall(stages, 'c', 0, 0).percent, 80, 'the last begins');
same(Logic.overall(stages, 'c', 100, 100).percent, 100, 'all done');
same(Logic.overall(stages, 'a', 500, 100).now, 1, 'never more than the whole');
same(Logic.overall([], 'a', 1, 2).percent, null, 'no stages');
same(Logic.overall([{key: 'a'}], 'a', 50, 100).percent, 50, 'a missing weight counts for one');
same(Logic.overall([{key: 'a', weight: 0}, {key: 'b'}], 'b', 0, 0).percent, 50, 'a weight of zero');
// The time left: only for stages whose length is known, from the speed measured, ten seconds in.
var samples = [];
for (var t = 0; t <= 20; t += 1) { samples.push({t: t, done: t * 10}); }
same(Logic.timeLeft('download', samples, 1000, 20), 80, '10 a second: 80 seconds for the 800 left');
same(Logic.timeLeft('write', samples, 1000, 20), 80, 'the writing too');
same(Logic.timeLeft('read-back', samples, 1000, 20), 80, 'the reading back too');
same(Logic.timeLeft('download', samples, 1000, 9.9), null, 'under ten seconds of measures');
same(Logic.timeLeft('download', samples.slice(0, 11), 1000, 10), 90, 'ten seconds: shown');
same(Logic.timeLeft('check', samples, 1000, 20), null, 'a stage without a known length');
same(Logic.timeLeft('kernel', samples, 1000, 20), null, 'another one');
same(Logic.timeLeft('write', samples, 0, 20), null, 'no total');
same(Logic.timeLeft('write', [], 1000, 20), null, 'no measure');
same(Logic.timeLeft('write', [{t: 0, done: 0}], 1000, 20), null, 'one measure');
same(Logic.timeLeft('write', [{t: 0, done: 500}, {t: 15, done: 500}], 1000, 20), null, 'a stall');
// The speed is the one of the last thirty seconds, not of the whole.
var slow = [];
for (var t = 0; t <= 100; t += 5) { slow.push({t: t, done: t < 50 ? t : 50 + (t - 50) * 9}); }
same(Math.round(Logic.timeLeft('download', slow, 1000, 100)), 56, 'the last window');
same(Logic.timeLeft('download', samples, 100, 20), 0, 'nothing left to do');
// A choice kept over a refresh: the same device and the same fingerprint, still allowed.
var drives = [
	{device: 'disk4', fingerprint: 'f4', refused: null},
	{device: 'disk5', fingerprint: 'f5', refused: {key: 'system', text: 'macOS runs from it'}},
];
same(Logic.keepChoice(drives, {device: 'disk4', fingerprint: 'f4'}).device, 'disk4', 'kept');
var changed = {device: 'disk4', fingerprint: 'another'};
same(Logic.keepChoice(drives, changed), null, 'the drive changed');
same(Logic.keepChoice(drives, {device: 'disk9', fingerprint: 'x'}), null, 'gone');
same(Logic.keepChoice(drives, null), null, 'nothing was chosen');
same(Logic.keepChoice(null, {device: 'disk4', fingerprint: 'f4'}), null, 'no list');
same(
	Logic.keepChoice(
		[{device: 'disk4', fingerprint: 'f4', refused: {key: 'too-small'}}],
		{device: 'disk4', fingerprint: 'f4'}
	),
	null,
	'refused now'
);
// The step that repairs a failure.
same(Logic.repairStep({key: 'settings'}), 3, 'a setting');
same(Logic.repairStep({key: 'room'}), 2, 'the room');
same(Logic.repairStep({key: 'radio'}), 2, 'a stage of the system');
same(Logic.repairStep({key: 'download'}), 2, 'another one');
same(Logic.repairStep({key: 'kernel'}), 2, 'the heart');
same(Logic.repairStep({key: 'another-drive'}), 4, 'the drive changed');
same(Logic.repairStep({key: 'drive-refused'}), 4, 'the drive refused');
same(Logic.repairStep({key: 'another-name'}), 4, 'the name changed');
same(Logic.repairStep({key: 'exists'}), 4, 'the file is there');
same(Logic.repairStep({key: 'write'}), 4, 'the writing');
same(Logic.repairStep({key: 'read-back'}), 4, 'the reading back');
same(Logic.repairStep({key: 'stopped'}), 4, 'stopped: the choice again');
same(Logic.repairStep({key: 'busy'}), 5, 'still at work');
same(Logic.repairStep({key: 'bad-request'}), 1, 'a bug: from the start');
same(Logic.repairStep({key: 'http', stage: 'download'}), 2, 'an unknown key, a known stage');
same(Logic.repairStep({key: 'anything', stage: 'volumes'}), 4, 'another one');
same(Logic.repairStep({key: 'anything'}), 2, 'nothing known');
same(Logic.repairStep(null), 2, 'nothing at all');
same(
	Logic.stages.join(' '),
	'radio download check open kernel volumes disk write read-back',
	'the order of the contract'
);
same(Logic.timed.join(' '), 'download write read-back', 'those with a time left');
// The language of the system.
same(Logic.language('fr-FR'), 'fr', 'French of France');
same(Logic.language('fr-CA'), 'fr', 'French of Canada');
same(Logic.language('fr'), 'fr', 'French');
same(Logic.language('en-US'), 'en', 'English');
same(Logic.language('de-DE'), 'en', 'anything else');
same(Logic.language(undefined), 'en', 'nothing');
// Sizes and durations.
same(Logic.bytes(500, 'en'), '500 B', 'bytes');
same(Logic.bytes(1000, 'en'), '1 KB', 'a thousand');
same(Logic.bytes(1500, 'en'), '1.5 KB', 'under ten: one figure');
same(Logic.bytes(61_969_519_072, 'en'), '62 GB', 'a drive of 64 GB as its maker counts');
same(Logic.bytes(500_107_862_016, 'en'), '500 GB', 'above a hundred: none');
same(Logic.bytes(734_003, 'en'), '734 KB', 'the files of the radio');
same(Logic.bytes(734_003, 'fr'), '734 Ko', 'in French');
same(Logic.bytes(1500, 'fr'), '1,5 Ko', 'a comma in French');
same(Logic.bytes(27_487_790_694, 'fr'), '27,5 Go', 'the system of Apple');
same(Logic.bytes(3_000_000_000_000, 'en'), '3 TB', 'terabytes');
same(Logic.bytes(-1, 'en'), '', 'nothing under zero');
same(Logic.bytes('x', 'en'), '', 'nothing of a text');
same(Logic.bytes(0, 'en'), '0 B', 'zero');
same(Logic.clock(45), '0:45', 'seconds');
same(Logic.clock(303), '5:03', 'minutes');
same(Logic.clock(3723), '1:02:03', 'hours');
same(Logic.clock(-5), '0:00', 'nothing under zero');
same(Logic.clock('x'), '0:00', 'nothing of a text');
same(Logic.clock(59.9), '0:59', 'under a second');
same(Logic.stageIndex(stages, 'b'), 1, 'the place of a stage');
same(Logic.stageIndex(stages, 'zz'), -1, 'not there');
same(Logic.stageIndex([], 'a'), -1, 'no stages');
// System detection and system-specific word lookup.
same(Logic.system('mac'), 'mac', 'mac');
same(Logic.system('windows'), 'windows', 'windows');
same(Logic.system('linux'), 'linux', 'linux');
same(Logic.system(''), 'mac', 'empty defaults to mac');
same(Logic.system(undefined), 'mac', 'undefined defaults to mac');
same(Logic.system('freebsd'), 'mac', 'unknown system defaults to mac');
same(Logic.system('Windows'), 'mac', 'case mismatch defaults to mac');
same(Logic.system('toString'), 'mac', 'prototype key defaults to mac');
var sampleWords = {
	en: {
		'a': 'Mac {n}',
		'a@windows': 'PC {n}',
		'b': 'Both',
		'only-en': 'Mac EN',
		'only-en@windows': 'PC EN',
	},
	fr: {
		'a': 'Mac FR {n}',
		'a@windows': 'PC FR {n}',
		'b': 'Les deux',
	},
};
same(Logic.word(sampleWords, 'en', 'mac', 'a', {n: 1}), 'Mac 1', 'plain key on mac');
same(Logic.word(sampleWords, 'en', 'windows', 'a', {n: 1}), 'PC 1', 'variant on windows');
same(Logic.word(sampleWords, 'fr', 'windows', 'a', {n: 2}), 'PC FR 2', 'French variant on windows');
same(Logic.word(sampleWords, 'fr', 'windows', 'b'), 'Les deux', 'falls back to plain key');
same(Logic.word(sampleWords, 'fr', 'windows', 'only-en'), 'PC EN', 'falls back to English variant');
same(Logic.word(sampleWords, 'fr', 'mac', 'only-en'), 'Mac EN', 'falls back to English plain');
same(Logic.word(sampleWords, 'en', 'windows', 'missing.key'), 'missing.key', 'unknown returns key');
same(Logic.lookup(sampleWords, 'en', 'windows', 'missing.key'), null, 'lookup unknown is null');
if (failures === 0) {
	print('window_logic: all tests passed');
} else {
	throw new Error(failures + ' failed');
}
"""


# The roads of tests/window_page.js: a name, what the page was asked, the language of the system.
ROADS = [
    ("road", "?demo&speed=8", "en-US"),
    ("fail", "?demo=fail-write&step=4&speed=8", "en-US"),
    ("file", "?demo=no-drive&step=4&speed=8", "en-US"),
    ("unplug", "?demo=unplug&step=3&speed=8", "en-US"),
    ("tools", "?demo=missing-tools&speed=8", "en-US"),
    ("room", "?demo=no-room&speed=8", "en-US"),
    ("french", "?demo&lang=fr&speed=8", "en-US"),
    ("system", "?demo&speed=8", "fr-FR"),
    ("keys", "?demo&step=2&speed=8", "en-US"),
    ("stop", "?demo&step=4&speed=8", "en-US"),
    ("found", "?demo=found&speed=8", "en-US"),
    ("alone", "", "en-US"),
    ("alone-win-query", "?system=windows", "en-US"),
    ("win-road", "?demo&system=windows&speed=8", "en-US"),
    ("win-fr", "?demo&system=windows&lang=fr&speed=8", "en-US"),
    ("win-old", "?demo=old&system=windows&speed=8", "en-US"),
    ("win-arch", "?demo=arch&system=windows&speed=8", "en-US"),
    ("win-not-admin", "?demo=not-admin&system=windows&speed=8", "en-US"),
    ("win-tools", "?demo=missing-tools&system=windows&speed=8", "en-US"),
]


@pytest.fixture(scope="module")
def built(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """The window as the build makes it for a browser, with its demo and its words.js."""
    made = tmp_path_factory.mktemp("window") / "ui"
    build = subprocess.run(
        ["bash", str(ROOT / "scripts" / "build-installer-app.sh"), "--ui-only", str(made)],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert build.returncode == 0, build.stderr
    return made


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
@pytest.mark.parametrize(("road", "query", "language"), ROADS, ids=[road[0] for road in ROADS])
def test_the_page_walks_its_roads(
    tmp_path: Path, built: Path, road: str, query: str, language: str
) -> None:
    """The real scripts of the page, on a document of wood, with the demo engine: the whole road."""
    boot = tmp_path / "boot.js"
    boot.write_text(
        f'var PAGE = "{built}";\nvar QUERY = "{query}";\n'
        f'var NAVIGATOR = "{language}";\nvar SCENARIO = "{road}";\n',
        encoding="utf-8",
    )
    run = subprocess.run(
        [
            str(JSC),
            str(boot),
            str(ROOT / "tests" / "window_dom.js"),
            str(built / "words.js"),
            str(built / "logic.js"),
            str(built / "bridge.js"),
            str(built / "app.js"),
            str(ROOT / "tests" / "window_page.js"),
        ],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert f"window_page: {road} ok" in run.stdout
    assert "FAIL" not in run.stdout


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
def test_what_a_dead_engine_was_asked_fails_and_the_shell_still_answers(
    tmp_path: Path, built: Path
) -> None:
    """A request that waited for ever kept the list of the drives waiting with it."""
    boot = tmp_path / "boot.js"
    boot.write_text(
        f'var PAGE = "{built}";\nvar QUERY = "";\nvar NAVIGATOR = "en-US";\n'
        "var sent = [], told = [];\n"
        'var shell = { system: "windows", send: function (line) { sent.push(line); } };\n',
        encoding="utf-8",
    )
    check = tmp_path / "check.js"
    check.write_text(
        "window.Bridge.onEvent(function (event) { told.push(event.event); });\n"
        "window.Bridge.request('drives')"
        ".then(null, function (e) { told.push('drives ' + e.key); });\n"
        "window.Bridge.request('shell.pick-image')"
        ".then(function (path) { told.push(path); });\n"
        "var pick = sent[sent.length - 1].id;\n"
        "window.shell.receive({ event: 'engine-gone', code: 1 });\n"
        "drainMicrotasks();\n"
        "window.shell.receive({ id: pick, path: 'C:/a.ipsw' });\n"
        "drainMicrotasks();\n"
        "print(told.join('|'));\n",
        encoding="utf-8",
    )
    scripts = [built / name for name in ("words.js", "logic.js", "bridge.js")]
    run = subprocess.run(
        [
            str(JSC),
            str(boot),
            str(ROOT / "tests" / "window_dom.js"),
            *map(str, scripts),
            str(check),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip() == "engine-gone|drives engine-gone|C:/a.ipsw"


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
def test_shell_system_wins_over_default_on_index(tmp_path: Path, built: Path) -> None:
    """When the shell sets window.shell.system = 'windows', index.html uses Windows words."""
    boot = tmp_path / "boot.js"
    boot.write_text(
        f'var PAGE = "{built}";\n'
        'var QUERY = "";\n'
        'var NAVIGATOR = "en-US";\n'
        "var sent = [];\n"
        'var shell = { system: "windows", send: function (line) { sent.push(line); } };\n',
        encoding="utf-8",
    )
    check = tmp_path / "check.js"
    check.write_text(
        "drainMicrotasks();\n"
        "var pane = document.getElementById('pane-1');\n"
        "var h2 = pane.querySelector('[data-i18n=\"w1.mac\"]').textContent;\n"
        "if (window.shell.system !== 'windows') throw new Error('shell.system lost');\n"
        "if (h2 !== 'This PC') throw new Error('got ' + h2);\n"
        "print('shell_system: ok');\n",
        encoding="utf-8",
    )
    run = subprocess.run(
        [
            str(JSC),
            str(boot),
            str(ROOT / "tests" / "window_dom.js"),
            str(built / "words.js"),
            str(built / "logic.js"),
            str(built / "bridge.js"),
            str(built / "app.js"),
            str(check),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert "shell_system: ok" in run.stdout


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
@pytest.mark.parametrize(
    ("query", "expected_text", "expected_detail_part"),
    [
        ("?why=no-python", "This Mac has no Python 3.9 or later.", "Terminal"),
        ("?why=no-python&system=windows", "This application is not whole.", "ZIP"),
        ("?why=no-kit&system=windows", "A part of this application is missing.", "Extract All"),
        (
            "?why=no-kit&system=windows&lang=fr",
            "Il manque une partie de cette application.",
            "Extraire tout",
        ),
        ("?why=no-python&system=bogus", "This Mac has no Python 3.9 or later.", "Terminal"),
    ],
)
def test_missing_page_speaks_for_the_system(
    tmp_path: Path, built: Path, query: str, expected_text: str, expected_detail_part: str
) -> None:
    boot = tmp_path / "boot.js"
    boot.write_text(
        f'var PAGE = "{built}";\n'
        'var PAGE_FILE = "missing.html";\n'
        f'var QUERY = "{query}";\n'
        'var NAVIGATOR = "en-US";\n',
        encoding="utf-8",
    )
    check = tmp_path / "check.js"
    check.write_text(
        "print(document.getElementById('missing-text').textContent);\n"
        "print(document.getElementById('missing-detail').textContent);\n",
        encoding="utf-8",
    )
    run = subprocess.run(
        [
            str(JSC),
            str(boot),
            str(ROOT / "tests" / "window_dom.js"),
            str(built / "words.js"),
            str(built / "logic.js"),
            str(built / "missing.js"),
            str(check),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    text, detail = run.stdout.strip().split("\n")
    assert text == expected_text
    assert expected_detail_part in detail


def test_fake_engine_plays_windows() -> None:
    env = dict(os.environ)
    env.pop("FAKE_ENGINE_OPTIONS", None)
    env["DTV_FAKE_SYSTEM"] = "windows"
    proc = subprocess.Popen(
        [sys.executable, str(WINDOW / "fake_engine.py"), "serve", "--speed", "8"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    assert proc.stdin is not None and proc.stdout is not None
    try:
        requests = [
            {"id": 1, "do": "look"},
            {"id": 2, "do": "drives", "needed": 60_006_349_952},
        ]
        for req in requests:
            proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
        proc.stdin.flush()

        raw_look = proc.stdout.readline()
        assert raw_look.endswith(b"\n") and not raw_look.endswith(b"\r\n")
        look = json.loads(raw_look.decode("utf-8"))["result"]
        assert look["system"] == "windows"
        assert look["mac"] is None
        assert look["computer"] == {
            "name": "Windows 11",
            "version": "10.0.26100",
            "fit": True,
            "why": "",
        }

        raw_drives = proc.stdout.readline()
        assert raw_drives.endswith(b"\n") and not raw_drives.endswith(b"\r\n")
        drives = json.loads(raw_drives.decode("utf-8"))["result"]["drives"]
        writable = [drive for drive in drives if drive["refused"] is None]
        assert writable[0]["device"] == "PhysicalDrive1"
        assert writable[0]["volumes"] == ["E:"]

        target = {
            "kind": "drive",
            "device": writable[0]["device"],
            "fingerprint": writable[0]["fingerprint"],
            "name": writable[0]["name"],
        }
        start_req = {
            "id": 3,
            "do": "start",
            "image": {"from": "apple"},
            "radio": True,
            "settings": {
                "name": "marie",
                "full_name": "Marie",
                "password": "abcd",
                "hostname": "pi",
                "language": "en-US",
                "keyboard": "us",
                "timezone": "Etc/UTC",
                "autologin": False,
                "second_screen": False,
                "local_network": False,
            },
            "target": target,
        }
        proc.stdin.write((json.dumps(start_req) + "\n").encode("utf-8"))
        proc.stdin.flush()

        start_ans = json.loads(proc.stdout.readline().decode("utf-8"))
        assert start_ans["ok"] is True
        events = []
        while True:
            raw = proc.stdout.readline()
            assert raw.endswith(b"\n") and not raw.endswith(b"\r\n")
            event = json.loads(raw.decode("utf-8"))
            events.append(event)
            if event.get("event") == "finished":
                break
        assert events[-1]["ok"] is True
        assert all(event.get("event") != "asks-password" for event in events)

        proc.stdin.write((json.dumps({"id": 4, "do": "quit"}) + "\n").encode("utf-8"))
        proc.stdin.flush()
        proc.stdin.close()
        assert proc.wait(timeout=15) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def swiftc() -> list[str] | None:
    if sys.platform != "darwin":
        return None
    for command in (["xcrun", "swiftc"], ["swiftc"]):
        if shutil.which(command[0]) is None:
            continue
        probe = subprocess.run(
            [command[0], *command[1:], "--version"], capture_output=True, check=False
        )
        if probe.returncode == 0:
            return command
    return None


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
def test_the_logic_of_the_page_in_javascriptcore(tmp_path: Path) -> None:
    driver = tmp_path / "driver.js"
    driver.write_text(DRIVER, encoding="utf-8")
    run = subprocess.run(
        [str(JSC), str(UI / "logic.js"), str(driver)],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    assert "window_logic: all tests passed" in run.stdout
    assert "FAIL" not in run.stdout


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
def test_the_scripts_are_read_by_javascriptcore() -> None:
    for name in ("logic.js", "bridge.js", "demo.js", "app.js", "missing.js"):
        # Parsed, not run: the page is not here.
        code = f"new Function(readFile('{UI / name}'))"
        run = subprocess.run(
            [str(JSC), "-e", code],
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
        assert run.returncode == 0, f"{name}: {run.stdout}{run.stderr}"


@pytest.mark.skipif(not JSC.is_file(), reason="JavaScriptCore's jsc is macOS's")
def test_the_words_the_build_makes_are_read_as_written(tmp_path: Path) -> None:
    if shutil.which("bash") is None:
        pytest.skip("bash is not here")
    made = tmp_path / "ui"
    build = subprocess.run(
        ["bash", str(ROOT / "scripts" / "build-installer-app.sh"), "--ui-only", str(made)],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert build.returncode == 0, build.stderr
    assert (made / "demo.js").is_file() and (made / "words.js").is_file()
    run = subprocess.run(
        [
            str(JSC),
            "-e",
            "var window = {}; "
            + (made / "words.js").read_text(encoding="utf-8")
            + " print(JSON.stringify(Object.keys(window.WORDS).sort()))"
            + "; print(window.WORDS.fr['step.1']); print(window.WORDS.en['w4.drive.meta']);",
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, run.stdout + run.stderr
    languages, french, meta = run.stdout.strip().split("\n")
    assert json.loads(languages) == ["en", "fr"]
    assert french == json.loads((UI / "words" / "fr.json").read_text(encoding="utf-8"))["step.1"]
    assert meta == "{device} · {size} · {bus}"


def test_the_core_of_the_shell_on_the_host(tmp_path: Path) -> None:
    compiler = swiftc()
    if compiler is None:
        pytest.skip("swiftc is not available on this host")
    binary = tmp_path / "window_host"
    build = subprocess.run(
        [*compiler, "-O", "-parse-as-library", str(CORE), str(HOST_TEST), "-o", str(binary)],
        capture_output=True,
        text=True,
        timeout=180,
        check=False,
    )
    assert build.returncode == 0, build.stderr
    assert build.stderr == "", f"unexpected compiler warnings:\n{build.stderr}"
    run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60, check=False)
    assert run.returncode == 0, run.stdout + run.stderr
    assert "all tests passed" in run.stdout


def test_the_shell_compiles_whole(tmp_path: Path) -> None:
    """The application itself, compiled for the Mac: never run (a window would open)."""
    compiler = swiftc()
    if compiler is None:
        pytest.skip("swiftc is not available on this host")
    build = subprocess.run(
        [
            *compiler,
            "-O",
            "-target",
            "arm64-apple-macos14.0",
            "-parse-as-library",
            *sorted(str(path) for path in MAC.glob("*.swift")),
            "-o",
            str(tmp_path / "darwin-pi5-installer"),
        ],
        capture_output=True,
        text=True,
        timeout=300,
        check=False,
    )
    assert build.returncode == 0, build.stderr
    assert build.stderr == "", f"unexpected compiler warnings:\n{build.stderr}"
