"""``tools.rootimage.plistedit`` on the synthetic sources built under tmp_path.

No Apple byte: the sources are two directories of invented launchd-style plists the
tests write themselves (one binary, one XML), a text file to drop, and edit files of the
tests' own making.  The tests pin the first source winning, both formats and the modes
kept, ``delete`` of a nested key and of an array element, ``set`` of each type (new key
and replaced key), the marker's exact lines, ``--paths-out``, and every refusal, each of
which must leave ``--out`` without a written plist.  The last test parses the recipe and
reads its ``--help``.
"""

from __future__ import annotations

import os
import plistlib
import stat
import subprocess
from pathlib import Path

import pytest

from tools.rootimage.plistedit import MARKER_GUEST, PlistEditError, main, parse_edit_file

ONE_GUEST = "/System/Library/LaunchDaemons/com.example.one.plist"
TWO_GUEST = "/System/Library/CoreServices/com.example.two.plist"
DROPPED_GUEST = "/System/Library/CoreServices/example.txt"
ABSENT_GUEST = "/System/Library/Absent/com.example.plist"

# Invented plists, not Apple's: a binary one with a nested dictionary, an array and a
# false bool; an XML one with a nested dictionary.
ONE = {
    "Label": "com.example.one",
    "ProgramArguments": ["/usr/libexec/example-one", "-x", "-y"],
    "MachServices": {"com.example.one.xpc": True},
    "RunAtLoad": False,
    "ThrottleInterval": 10,
}
TWO = {"Label": "com.example.two", "KeepAlive": {"SuccessfulExit": False}}

# The second source's copy of the same guest plist: the first source must win.
ONE_ELSEWHERE = {"Label": "com.example.elsewhere", "RunAtLoad": True}

BINARY_MODE = 0o644
XML_MODE = 0o640

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "mkroot-macos.sh"


def make_sources(tmp_path: Path) -> tuple[Path, Path]:
    """The two source roots: the first holds both plists and the file to drop."""
    first = tmp_path / "source-first"
    second = tmp_path / "source-second"
    for root in (first, second):
        (root / "System/Library/LaunchDaemons").mkdir(parents=True)
        (root / "System/Library/CoreServices").mkdir(parents=True)
    one = first / ONE_GUEST.lstrip("/")
    one.write_bytes(plistlib.dumps(ONE, fmt=plistlib.FMT_BINARY))
    os.chmod(one, BINARY_MODE)
    two = first / TWO_GUEST.lstrip("/")
    two.write_bytes(plistlib.dumps(TWO, fmt=plistlib.FMT_XML))
    os.chmod(two, XML_MODE)
    (first / DROPPED_GUEST.lstrip("/")).write_text("a file to leave out\n", encoding="utf-8")
    (second / ONE_GUEST.lstrip("/")).write_bytes(plistlib.dumps(ONE_ELSEWHERE))
    return first, second


def make_paths(tmp_path: Path, lines: list[str] | None = None, name: str = "paths.txt") -> Path:
    """A paths file for the two plists and the file to drop, sorted."""
    if lines is None:
        lines = sorted([ONE_GUEST, TWO_GUEST, DROPPED_GUEST])
    path = tmp_path / name
    path.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
    return path


def make_edits(tmp_path: Path, text: str, name: str = "edits.txt") -> Path:
    """An edit file holding ``text`` as it stands."""
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return path


class Run:
    """The outputs of one run, and the argv that writes them."""

    def __init__(self, tmp_path: Path, name: str = "") -> None:
        self.out = tmp_path / f"out{name}"
        self.paths_out = tmp_path / f"paths-out{name}.txt"

    def argv(self, edits: list[Path], sources: list[Path], paths_in: Path) -> list[str]:
        argv: list[str] = []
        for edit in edits:
            argv += ["--edits", str(edit)]
        for source in sources:
            argv += ["--source", str(source)]
        argv += ["--out", str(self.out), "--paths-in", str(paths_in)]
        return [*argv, "--paths-out", str(self.paths_out)]

    def plist(self, guest: str) -> Path:
        """The written plist at ``guest`` under --out."""
        return self.out / guest.lstrip("/")

    def loaded(self, guest: str) -> dict:
        """The written plist at ``guest``, parsed."""
        return plistlib.loads(self.plist(guest).read_bytes())

    def read(self, path: Path) -> list[str]:
        """The lines of one of the output text files."""
        return path.read_text(encoding="utf-8").splitlines()


def run(
    tmp_path: Path,
    edits_text: str,
    *,
    paths_lines: list[str] | None = None,
    sources: tuple[Path, Path] | None = None,
    name: str = "",
) -> tuple[int, Run]:
    """Build the sources and an edit file, then run the tool on them."""
    if sources is None:
        sources = make_sources(tmp_path)
    edits = make_edits(tmp_path, edits_text, name=f"edits{name}.txt")
    result = Run(tmp_path, name)
    paths_in = make_paths(tmp_path, paths_lines, f"paths{name}.txt")
    code = main(result.argv([edits], list(sources), paths_in))
    return code, result


def assert_refused(
    capsys: pytest.CaptureFixture[str], code: int, result: Run, *fragments: str
) -> str:
    """A refused run: exit 1, an error naming its fragments, and no plist written."""
    assert code == 1
    error = capsys.readouterr().err
    assert error.startswith("error: "), error
    for fragment in fragments:
        assert fragment in error, error
    assert not result.out.exists() or not any(result.out.iterdir())
    return error


def test_the_first_source_that_holds_a_plist_provides_it(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"set {ONE_GUEST} RunAtLoad bool false\n"
        f"set {TWO_GUEST} Label string com.example.two.edited\n",
    )
    assert code == 0
    one = result.loaded(ONE_GUEST)
    # the second source's Label and RunAtLoad=True are not what the edit was applied to
    assert one["Label"] == "com.example.one"
    assert one["RunAtLoad"] is False
    assert result.loaded(TWO_GUEST)["Label"] == "com.example.two.edited"


def test_binary_stays_binary_and_xml_stays_xml(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"set {ONE_GUEST} ThrottleInterval integer 30\nset {TWO_GUEST} Label string two\n",
    )
    assert code == 0
    assert result.plist(ONE_GUEST).read_bytes().startswith(b"bplist00")
    assert result.plist(TWO_GUEST).read_bytes().startswith(b"<?xml")


def test_the_modes_of_the_original_files_are_kept(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"set {ONE_GUEST} ThrottleInterval integer 30\nset {TWO_GUEST} Label string two\n",
    )
    assert code == 0
    assert stat.S_IMODE(os.stat(result.plist(ONE_GUEST)).st_mode) == BINARY_MODE
    assert stat.S_IMODE(os.stat(result.plist(TWO_GUEST)).st_mode) == XML_MODE


def test_delete_of_a_nested_key_and_of_an_array_element(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"delete {ONE_GUEST} MachServices:com.example.one.xpc\n"
        f"delete {ONE_GUEST} ProgramArguments:1\n"
        f"delete {ONE_GUEST} ThrottleInterval\n",
    )
    assert code == 0
    one = result.loaded(ONE_GUEST)
    assert one["MachServices"] == {}
    assert one["ProgramArguments"] == ["/usr/libexec/example-one", "-y"]
    assert "ThrottleInterval" not in one
    # everything the edit files do not name is kept as the source had it
    assert one["Label"] == "com.example.one"
    assert one["RunAtLoad"] is False


def test_set_of_each_type_a_new_key_and_a_replaced_key(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"set {ONE_GUEST} ProgramArguments:0 string /usr/libexec/example\n"  # replaced
        f"set {ONE_GUEST} RunAtLoad bool true\n"  # replaced
        f"set {ONE_GUEST} ThrottleInterval integer 45\n"  # replaced
        f"set {ONE_GUEST} EnvironmentVariables string 'A=b c'\n"  # a new key
        f"set {TWO_GUEST} KeepAlive:SuccessfulExit bool true\n"  # a nested key
        f"set {TWO_GUEST} KeepAlive:Another string quoted\n",  # a new nested key
    )
    assert code == 0
    one = result.loaded(ONE_GUEST)
    assert one["ProgramArguments"][0] == "/usr/libexec/example"
    assert one["RunAtLoad"] is True
    assert one["ThrottleInterval"] == 45
    assert one["EnvironmentVariables"] == "A=b c"  # the quotes are shlex's, not the value's
    two = result.loaded(TWO_GUEST)
    assert two["KeepAlive"] == {"SuccessfulExit": True, "Another": "quoted"}


def test_append_to_an_array(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"append {ONE_GUEST} ProgramArguments string -debug\n"
        f"append {ONE_GUEST} ProgramArguments integer 7\n",
    )
    assert code == 0
    one = result.loaded(ONE_GUEST)
    assert one["ProgramArguments"] == [*ONE["ProgramArguments"], "-debug", 7]


def test_a_value_may_hold_a_colon_and_spaces_when_quoted(tmp_path: Path) -> None:
    code, result = run(tmp_path, f"set {TWO_GUEST} AKey string 'one: two three'\n")
    assert code == 0
    assert result.loaded(TWO_GUEST)["AKey"] == "one: two three"


def test_comments_and_blank_lines_are_skipped_and_operations_keep_their_order(
    tmp_path: Path,
) -> None:
    code, result = run(
        tmp_path,
        "# an edit of the example daemon\n"
        "\n"
        f"set {ONE_GUEST} ThrottleInterval integer 1\n"
        "   # an indented comment\n"
        f"set {ONE_GUEST} ThrottleInterval integer 2\n",
    )
    assert code == 0
    assert result.loaded(ONE_GUEST)["ThrottleInterval"] == 2  # the later line wins
    marker = (result.out / MARKER_GUEST.lstrip("/")).read_text(encoding="utf-8")
    assert "edits.txt:3:" in marker and "edits.txt:5:" in marker
    assert "comment" not in marker


def test_the_marker_says_apple_did_not_ship_these_and_names_every_operation(
    tmp_path: Path,
) -> None:
    first = make_edits(tmp_path, f"set {ONE_GUEST} RunAtLoad bool true\n", name="first.txt")
    second = make_edits(
        tmp_path,
        f"delete {ONE_GUEST} ThrottleInterval\ndrop {DROPPED_GUEST}\n",
        name="second.txt",
    )
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    code = main(result.argv([first, second], list(sources), make_paths(tmp_path)))
    assert code == 0
    marker_path = result.out / MARKER_GUEST.lstrip("/")
    text = marker_path.read_text(encoding="utf-8")
    assert "tools.rootimage.plistedit" in text
    assert "not Apple's files as shipped" in text
    assert "build time" in text
    assert stat.S_IMODE(os.stat(marker_path).st_mode) == 0o644
    # one line per applied operation, naming the edit file, the line and the operation
    named = [line for line in text.splitlines() if line.startswith(("first.txt:", "second.txt:"))]
    assert named == [
        f"first.txt:1: set {ONE_GUEST} RunAtLoad bool true",
        f"second.txt:1: delete {ONE_GUEST} ThrottleInterval",
        f"second.txt:2: drop {DROPPED_GUEST}",
    ]


def test_paths_out_loses_the_dropped_path_and_gains_the_marker(tmp_path: Path) -> None:
    code, result = run(tmp_path, f"drop {DROPPED_GUEST}\nset {TWO_GUEST} Label string two\n")
    assert code == 0
    assert result.read(result.paths_out) == [TWO_GUEST, ONE_GUEST, MARKER_GUEST]


def test_paths_out_is_sorted_unique_and_keeps_an_unrelated_line(tmp_path: Path) -> None:
    code, result = run(
        tmp_path,
        f"set {TWO_GUEST} Label string two\n",
        paths_lines=[TWO_GUEST, "/usr/libexec/example", TWO_GUEST, ONE_GUEST],
    )
    assert code == 0
    assert result.read(result.paths_out) == [
        TWO_GUEST,
        ONE_GUEST,
        MARKER_GUEST,
        "/usr/libexec/example",
    ]


def test_the_markers_guest_path_in_the_paths_file_is_not_duplicated(tmp_path: Path) -> None:
    code, result = run(
        tmp_path, f"set {TWO_GUEST} Label string two\n", paths_lines=[TWO_GUEST, MARKER_GUEST]
    )
    assert code == 0
    assert result.read(result.paths_out) == [TWO_GUEST, MARKER_GUEST]


def test_an_empty_out_directory_is_written_into(tmp_path: Path) -> None:
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    result.out.mkdir()
    edits = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n")
    code = main(result.argv([edits], list(sources), make_paths(tmp_path)))
    assert code == 0
    assert result.loaded(TWO_GUEST)["Label"] == "two"


def test_the_summary_line(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    code, _result = run(tmp_path, f"drop {DROPPED_GUEST}\nset {TWO_GUEST} Label string two\n")
    assert code == 0
    lines = capsys.readouterr().out.splitlines()
    assert lines == [f"plistedit: 1 plist(s) edited, 1 path(s) dropped, marker {MARKER_GUEST}"]


@pytest.mark.parametrize(
    ("text", "fragments"),
    [
        pytest.param("remove {guest} Label\n", ("unknown verb", "remove"), id="unknown-verb"),
        pytest.param("drop\n", ("drop takes 1 field(s)",), id="drop-without-a-path"),
        pytest.param(
            "set {guest} Label string\n", ("set takes 4 field(s), not 3",), id="set-short"
        ),
        pytest.param(
            "delete {guest} Label extra\n", ("delete takes 2 field(s), not 3",), id="delete-long"
        ),
        pytest.param(
            "append {guest} ProgramArguments string\n", ("append takes 4",), id="append-short"
        ),
        pytest.param(
            "append {one} Label string x\n", ("Label: not an array",), id="append-not-an-array"
        ),
        pytest.param(
            "append {one} NoSuchKey string x\n", ("NoSuchKey: no such key",), id="append-no-key"
        ),
        pytest.param(
            "set {guest} RunAtLoad bool yes\n",
            ("a bool VALUE is true or false", "yes"),
            id="bad-bool",
        ),
        pytest.param(
            "set {guest} ThrottleInterval float 1.5\n",
            ("TYPE is string, bool or integer", "float"),
            id="bad-type",
        ),
        pytest.param(
            "set {guest} ThrottleInterval integer ten\n",
            ("an integer VALUE is a decimal integer", "ten"),
            id="bad-integer",
        ),
        pytest.param(
            "set {guest} Label: string x\n", ("not a key path", "Label:"), id="empty-component"
        ),
        pytest.param("'unbalanced {guest} Label\n", ("No closing quotation",), id="unbalanced"),
        pytest.param(
            "delete {guest} MachServices:com.example.absent\n",
            ("MachServices", "no such key"),
            id="missing-nested-key",
        ),
        pytest.param(
            "delete {guest} Absent:key\n", ("Absent", "no such key"), id="missing-parent-key"
        ),
        pytest.param(
            "delete {one} ProgramArguments:7\n",
            ("index 7 of an array of 3",),
            id="index-out-of-range",
        ),
        pytest.param(
            "delete {one} ProgramArguments:first\n", ("not an array index",), id="not-an-index"
        ),
        pytest.param(
            "delete {guest} Label:deeper\n", ("Label:deeper", "not a dictionary"), id="not-a-dict"
        ),
        pytest.param(
            "set {one} ProgramArguments:7 string x\n",
            ("index 7 of an array of 3",),
            id="set-out-of-range",
        ),
        pytest.param(
            "drop {absent}\n", (ABSENT_GUEST, "not in the paths file"), id="drop-unlisted"
        ),
        pytest.param("set {absent} Label string x\n", ("would not carry it",), id="plist-unlisted"),
        pytest.param(
            "set relative Label string x\n", ("not a guest absolute path",), id="not-absolute"
        ),
        pytest.param(
            "set /System/../x Label string x\n", ("not a guest absolute path",), id="dotdot"
        ),
    ],
)
def test_a_bad_line_is_refused_with_its_file_and_line_number(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    text: str,
    fragments: tuple[str, ...],
) -> None:
    line = text.format(guest=TWO_GUEST, one=ONE_GUEST, absent=ABSENT_GUEST)  # line 2
    code, result = run(tmp_path, f"# a comment\n{line}\n")
    error = assert_refused(capsys, code, result, *fragments)
    assert "edits.txt:2:" in error


def test_the_error_names_the_edit_file_and_the_line_number(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code, result = run(tmp_path, "# a comment, so the bad line is the second\nbogus line here\n")
    error = assert_refused(capsys, code, result, "edits.txt:2:", "bogus line here")
    assert error.startswith("error: ")


def test_a_plist_in_no_source_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code, result = run(
        tmp_path, f"set {ABSENT_GUEST} Label string x\n", paths_lines=[ONE_GUEST, ABSENT_GUEST]
    )
    assert_refused(capsys, code, result, ABSENT_GUEST, "in none of the source roots")


def test_all_edit_files_are_parsed_before_anything_is_written(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    good = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n", name="good.txt")
    bad = make_edits(tmp_path, "# a comment\nnonsense\n", name="bad.txt")
    result = Run(tmp_path)
    sources = make_sources(tmp_path)
    code = main(result.argv([good, bad], list(sources), make_paths(tmp_path)))
    assert_refused(capsys, code, result, "bad.txt:2:")
    assert not result.out.exists()  # the good edit file's plist was not written either


def test_every_plist_is_edited_before_the_first_file_is_written(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    # the second plist's key is missing: nothing of the first plist is written either
    code, result = run(
        tmp_path,
        f"set {ONE_GUEST} ThrottleInterval integer 3\ndelete {TWO_GUEST} KeepAlive:Absent\n",
    )
    assert_refused(capsys, code, result, "KeepAlive:Absent", "edits.txt:2:")
    assert not result.out.exists()


def test_a_source_file_that_is_not_a_plist_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sources = make_sources(tmp_path)
    broken = sources[0] / TWO_GUEST.lstrip("/")
    broken.write_text("this is not a property list\n", encoding="utf-8")
    code, result = run(tmp_path, f"set {TWO_GUEST} Label string two\n", sources=sources)
    assert_refused(capsys, code, result, str(broken), "not a property list")


def test_a_plist_that_is_edited_and_dropped_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code, result = run(tmp_path, f"drop {TWO_GUEST}\nset {TWO_GUEST} Label string two\n")
    assert_refused(capsys, code, result, "edited and dropped")


def test_a_non_empty_out_is_refused(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    (result.out / "keep").mkdir(parents=True)
    (result.out / "keep/file").write_text("mine\n", encoding="utf-8")
    edits = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n")
    code = main(result.argv([edits], list(sources), make_paths(tmp_path)))
    assert code == 1
    error = capsys.readouterr().err
    assert "error:" in error and str(result.out) in error and "not empty" in error
    assert (result.out / "keep/file").read_text(encoding="utf-8") == "mine\n"  # untouched
    assert not (result.out / TWO_GUEST.lstrip("/")).exists()
    assert not result.paths_out.exists()


def test_an_out_that_is_a_file_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    result.out.write_text("a file, not a directory\n", encoding="utf-8")
    edits = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n")
    code = main(result.argv([edits], list(sources), make_paths(tmp_path)))
    assert code == 1
    assert "not empty" in capsys.readouterr().err
    assert result.out.read_text(encoding="utf-8") == "a file, not a directory\n"


def test_a_source_that_is_not_a_directory_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sources = make_sources(tmp_path)
    absent = tmp_path / "absent"
    edits = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n")
    result = Run(tmp_path)
    code = main(result.argv([edits], [*sources, absent], make_paths(tmp_path)))
    assert_refused(capsys, code, result, str(absent), "not a source root")


def test_a_missing_paths_file_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sources = make_sources(tmp_path)
    edits = make_edits(tmp_path, f"set {TWO_GUEST} Label string two\n")
    result = Run(tmp_path)
    code = main(result.argv([edits], list(sources), tmp_path / "absent.txt"))
    assert code == 1
    assert "absent.txt" in capsys.readouterr().err
    assert not result.out.exists()


def test_a_missing_edit_file_is_refused(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    code = main(result.argv([tmp_path / "absent.txt"], list(sources), make_paths(tmp_path)))
    assert code == 1
    assert "absent.txt" in capsys.readouterr().err
    assert not result.out.exists()


def test_parse_edit_file_keeps_the_operation_as_written(tmp_path: Path) -> None:
    edits = make_edits(
        tmp_path, f"set {TWO_GUEST} Label string 'a label'\n\ndrop {DROPPED_GUEST}\n"
    )
    operations = parse_edit_file(edits)
    assert [operation.verb for operation in operations] == ["set", "drop"]
    assert operations[0].keypath == ("Label",)
    assert operations[0].kind == "string" and operations[0].value == "a label"
    assert operations[0].line == 1 and operations[0].source == edits.name
    assert operations[1].keypath == () and operations[1].value is None


def test_parse_edit_file_refuses_an_unknown_verb(tmp_path: Path) -> None:
    edits = make_edits(tmp_path, f"purge {ONE_GUEST}\n")
    with pytest.raises(PlistEditError, match="unknown verb 'purge'"):
        parse_edit_file(edits)


def test_parse_edit_file_raises_on_a_missing_file() -> None:
    with pytest.raises(OSError):
        parse_edit_file(Path("/nonexistent-edits-9f3a/edits.txt"))


def test_a_line_that_is_not_utf8_is_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    edits = tmp_path / "latin1.txt"
    edits.write_bytes(b"set /x Label string caf\xe9\n")  # latin-1, not UTF-8
    sources = make_sources(tmp_path)
    result = Run(tmp_path)
    code = main(result.argv([edits], list(sources), make_paths(tmp_path)))
    assert_refused(capsys, code, result, "latin1.txt", "not UTF-8")


def test_the_recipe_parses_and_its_help_names_the_plist_edit_option() -> None:
    parsed = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert parsed.returncode == 0, parsed.stderr
    assert parsed.stderr == ""
    helped = subprocess.run(["bash", str(SCRIPT), "--help"], capture_output=True, text=True)
    assert helped.returncode == 2  # usage() exits 2
    text = helped.stdout + helped.stderr
    assert "--plist-edit" in text
    assert "tools.rootimage.plistedit" in text


def test_the_recipes_loginwindow_plist_option_is_named_and_checked_before_any_build(
    tmp_path: Path,
) -> None:
    helped = subprocess.run(["bash", str(SCRIPT), "--help"], capture_output=True, text=True)
    assert helped.returncode == 2  # usage() exits 2
    text = helped.stdout + helped.stderr
    assert "--loginwindow-plist" in text
    default = "configs/macos-root/Library/Preferences/com.apple.loginwindow.plist"
    assert default in text  # the macOS 13.5 plist, when the option is not given
    assert "configs/macos-27/lab/loginwindow.plist" in text

    base = tmp_path / "base.img"
    base.write_bytes(b"")
    paths = tmp_path / "paths.txt"
    paths.write_text("")
    account = tmp_path / "account.conf"
    account.write_text("name=dtv\n")

    def recipe(loginwindow: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [
                "bash",
                str(SCRIPT),
                "--base",
                str(base),
                "--os",
                str(tmp_path / "os"),
                "--cryptex",
                str(tmp_path / "cryptex"),
                "--paths",
                str(paths),
                "--out",
                str(tmp_path / "root.img"),
                "--account",
                str(account),
                "--loginwindow-plist",
                str(loginwindow),
            ],
            capture_output=True,
            text=True,
        )

    # a plist that is not there is refused, naming it, before the recipe's first step
    missing = tmp_path / "absent.plist"
    refused = recipe(missing)
    assert refused.returncode == 1
    assert refused.stderr == f"error: {missing}: no such file\n"
    # a plist that is there passes the check; the recipe stops at its next one (the OS volume must
    # be mounted with owners on) before anything is written: no image, no work directory
    present = tmp_path / "loginwindow.plist"
    present.write_text("<plist/>")
    stopped = recipe(present)
    assert stopped.returncode == 1
    assert "must be mounted with owners on" in stopped.stderr
    assert not (tmp_path / "root.img").exists() and not (tmp_path / "root-cache").exists()
