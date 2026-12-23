"""tools/guest-update/display-keep: what dtv-display-keep decides, and the file it keeps.

The program's pure part is compiled on the host (``DTV_DISPLAY_KEEP_TEST``, sanitizers on) behind a
driver taking its commands on its command line; the rest, which calls SkyLight, is never built here.
"""

from __future__ import annotations

import plistlib
import shutil
import subprocess
from pathlib import Path

import pytest

KEEP = Path(__file__).resolve().parents[1] / "tools" / "guest-update" / "display-keep"

pytestmark = pytest.mark.skipif(shutil.which("cc") is None, reason="needs a C compiler")

# The driver takes commands of two arguments each: decide LIVE KEPT, load PATH, put UUID FACTOR,
# save PATH, write PATH TEXT; an argument a command does not need is "-". A command prints what it
# returns, and the driver ends by printing the displays, the first one first.
DRIVER = r"""
#define DTV_DISPLAY_KEEP_TEST
#include "dtv-display-keep.c"

int
main(int argc, char **argv)
{
	struct kept k;
	const char *action[] = { "NOTHING", "GIVE", "TAKE" };

	memset(&k, 0, sizeof(k));
	for (int i = 1; i + 2 < argc; i += 3) {
		char **a = argv + i;

		if (strcmp(a[0], "decide") == 0) {
			double live = strtod(a[1], NULL), kept = strtod(a[2], NULL);

			printf("%s\n", action[keep_decide(live, kept, false)]);
			printf("%s\n", action[keep_decide(live, kept, true)]);
		} else if (strcmp(a[0], "load") == 0) {
			keep_load(a[1], &k);
		} else if (strcmp(a[0], "put") == 0) {
			keep_put(&k, a[1], strtod(a[2], NULL));
		} else if (strcmp(a[0], "save") == 0) {
			printf("%s\n", keep_save(a[1], &k) ? "ok" : "fail");
		} else if (strcmp(a[0], "write") == 0) {
			printf("%s\n", keep_write(a[1], a[2]) ? "ok" : "fail");
		}
	}
	for (unsigned j = 0; j < k.count; j++) {
		printf("%s %.4f\n", k.display[j].uuid, k.display[j].factor);
	}
	return 0;
}
"""


@pytest.fixture(scope="module")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Path:
    out = tmp_path_factory.mktemp("display-keep") / "driver"
    flags = (
        "-std=c11 -Wall -Wextra -Werror -Wno-unused-function "
        "-fsanitize=address,undefined -fno-sanitize-recover=all"
    )
    command = ["cc", *flags.split(), "-x", "c", "-iquote", str(KEEP), "-", "-o", str(out)]
    done = subprocess.run(command, input=DRIVER, text=True, capture_output=True)
    assert done.returncode == 0, done.stderr
    return out


def run(driver: Path, *commands: str) -> list[str]:
    done = subprocess.run(
        [str(driver), *commands], capture_output=True, text=True, timeout=60, umask=0o022
    )
    assert done.returncode == 0, done.stderr  # a sanitizer stops the driver with a message
    return done.stdout.splitlines()


UUIDS = [f"{n:036d}" for n in range(17)]  # a display's UUID: 36 characters, as the file has them


def puts(*displays: tuple[int, str]) -> list[str]:
    return [argument for n, factor in displays for argument in ("put", UUIDS[n], factor)]


# live, kept, the first run of a window server, the runs after it; -1: no kept value.
DECIDE = [
    (1.0, 0.92, "GIVE", "TAKE"),  # "Off" is a choice too
    (0.92, 1.0, "GIVE", "TAKE"),
    (0.9205, 0.92, "NOTHING", "NOTHING"),  # equal within 0.001
    (0.92, 0.92, "NOTHING", "NOTHING"),
    (0.85, 0.92, "GIVE", "TAKE"),
    (0.92, -1, "TAKE", "TAKE"),
    (0.85, -1, "TAKE", "TAKE"),
    (1.0, -1, "NOTHING", "NOTHING"),
    (0.75, -1, "TAKE", "TAKE"),  # the slider's end
]


@pytest.mark.parametrize("live, kept, first, later", DECIDE)
def test_decide(driver: Path, live: float, kept: float, first: str, later: str) -> None:
    assert run(driver, "decide", repr(live), repr(kept)) == [first, later]


@pytest.mark.parametrize("live", [0, 0.5, 1.2, -1, float("nan")])
def test_decide_ignores_a_live_value_that_makes_no_sense(driver: Path, live: float) -> None:
    assert run(driver, "decide", repr(live), "0.92") == ["NOTHING", "NOTHING"]


def test_save_then_load_gives_back_the_same_displays_in_order(driver: Path, tmp_path: Path) -> None:
    state = tmp_path / "underscan"
    displays = ((0, "0.92"), (1, "1"), (2, "0.75"), (3, "0.83333"))
    saved = [f"{UUIDS[n]} {float(value):.4f}" for n, value in reversed(displays)]
    assert run(driver, *puts(*displays), "save", str(state), "-") == ["ok", *saved]
    assert state.read_text() == "".join(f"{line}\n" for line in saved)
    assert state.stat().st_mode & 0o777 == 0o644  # what open asks for, under run()'s umask
    assert not (tmp_path / "underscan.new").exists()
    assert run(driver, "load", str(state), "-") == saved


GOOD = [f"{UUIDS[0]} 0.9200", f"{UUIDS[1]} 1.0000"]


@pytest.mark.parametrize(
    "lines, wanted",
    [
        (None, []),  # no file
        ([], []),  # an empty file
        ([GOOD[0], "short 0.9200", GOOD[1]], GOOD),  # a short UUID
        ([GOOD[0], f"{UUIDS[2]} 0.5", GOOD[1]], GOOD),  # not a value of the slider
        ([GOOD[0], f"{UUIDS[2]} hello", GOOD[1]], GOOD),  # text for the number
    ],
)
def test_load_keeps_only_the_lines_that_make_sense(
    driver: Path, tmp_path: Path, lines: list[str] | None, wanted: list[str]
) -> None:
    state = tmp_path / "underscan"
    if lines is not None:
        state.write_text("".join(f"{line}\n" for line in lines))
    assert run(driver, "load", str(state), "-") == wanted


def test_put_brings_the_last_display_moved_to_the_front_and_keeps_16(driver: Path) -> None:
    assert run(driver, *puts((0, "0.9"), (1, "0.95"), (2, "1")), "put", UUIDS[1], "0.75") == [
        f"{UUIDS[1]} 0.7500",
        f"{UUIDS[2]} 1.0000",
        f"{UUIDS[0]} 0.9000",
    ]
    assert run(driver, *puts(*[(n, "0.8") for n in range(16)]), "put", UUIDS[16], "0.9") == [
        f"{UUIDS[16]} 0.9000",
        *[f"{UUIDS[n]} 0.8000" for n in range(15, 0, -1)],
    ]


def test_write_fails_where_it_cannot_and_creates_nothing(driver: Path, tmp_path: Path) -> None:
    assert run(driver, "write", str(tmp_path / "nope" / "underscan"), "hello") == ["fail"]
    assert list(tmp_path.iterdir()) == []
    target = tmp_path / "target"
    target.write_text("target")
    (tmp_path / "underscan.new").symlink_to(target)
    assert run(driver, "write", str(tmp_path / "underscan"), "hello") == ["fail"]
    assert target.read_text() == "target"
    assert not (tmp_path / "underscan").exists()


def test_the_plist_starts_the_program_at_boot_and_at_each_write_of_window_server() -> None:
    path = KEEP / "com.darwintv.display-keep.plist"
    plist = plistlib.loads(path.read_bytes())
    assert plist["Label"] == path.stem
    assert plist["ProgramArguments"] == ["/usr/local/libexec/dtv/dtv-display-keep"]
    assert plist["RunAtLoad"] is True
    assert plist["WatchPaths"] == ["/Library/Preferences/com.apple.windowserver.displays.plist"]
    assert "KeepAlive" not in plist
    assert plist["ThrottleInterval"] == 1
