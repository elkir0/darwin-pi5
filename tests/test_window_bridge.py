"""The bridge between the window and its shell: the logic of the page run by JavaScriptCore, the
core of the Swift shell on the host, and the words as the build makes them. No window is opened.
"""

from __future__ import annotations

import json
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
