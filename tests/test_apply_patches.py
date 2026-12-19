"""scripts/apply-patches.sh on a clone made for the test.

git apply alone does not tell an applied patch from a conflicting one once a
later patch has changed the lines of an earlier patch's hunks (0042 does it
in 0014): the reverse check and the forward check of the earlier patch both
fail then.  The series is applied in order, so the script takes a patch that
is applied as proof that every patch before it is applied: applied means
that the clone holds the commit the patch was exported from, or that the
patch can be reversed.
"""

import shutil
import subprocess
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "apply-patches.sh"

BASE = (
    "int one(void)\n{\n\treturn 1;\n}\n\n"
    "int two(void)\n{\n\treturn 2;\n}\n\n"
    "int three(void)\n{\n\treturn 3;\n}\n"
)
FIRST = BASE.replace("return 1;", "return 11;")
# The second patch changes its own function and the line the first one wrote.
SECOND = FIRST.replace("return 2;", "return 22;").replace("return 11;", "return 111;")
THIRD = SECOND.replace("return 3;", "return 33;")


def git(repo: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), "-c", "user.name=test", "-c", "user.email=test@test", *args],
        check=True,
        capture_output=True,
        text=True,
    ).stdout


def write(repo: Path, text: str) -> None:
    (repo / "a.c").write_text(text)


def commit(repo: Path, message: str) -> None:
    git(repo, "add", ".")
    git(repo, "commit", "-q", "-m", message)


def apply(tree: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(tree / "scripts" / "apply-patches.sh")], capture_output=True, text=True
    )


def patch_of(tree: Path, number: str) -> Path:
    return next((tree / "patches").glob(f"{number}-*.patch"))


@pytest.fixture
def tree(tmp_path: Path) -> Path:
    """The script, two patches and a clone that holds the base commit only."""
    (tmp_path / "scripts").mkdir()
    shutil.copy(SCRIPT, tmp_path / "scripts" / "apply-patches.sh")
    origin = tmp_path / "origin"
    origin.mkdir()
    git(origin, "init", "-q", "-b", "main")
    write(origin, BASE)
    commit(origin, "base")
    base = git(origin, "rev-parse", "HEAD").strip()
    write(origin, FIRST)
    commit(origin, "one")
    write(origin, SECOND)
    commit(origin, "two")
    names = git(origin, "format-patch", "-o", str(tmp_path / "patches"), f"{base}..HEAD").split()
    written = [Path(name).name for name in names if name.endswith(".patch")]
    assert [name[:4] for name in written] == ["0001", "0002"], written
    shutil.rmtree(origin)

    clone = tmp_path / "third_party" / "xnu"
    clone.mkdir(parents=True)
    git(clone, "init", "-q", "-b", "main")
    write(clone, BASE)
    commit(clone, "base")
    return tmp_path


def test_a_series_is_applied_once(tree: Path) -> None:
    clone = tree / "third_party" / "xnu"

    first = apply(tree)

    assert first.returncode == 0, first.stderr
    assert (clone / "a.c").read_text() == SECOND
    assert first.stdout.count("==> 000") == 2, first.stdout
    assert "committed in HEAD" not in first.stdout

    again = apply(tree)

    assert again.returncode == 0, again.stderr
    lines = again.stdout.splitlines()
    # 0002 changed the line 0001 wrote, so 0001 is known by 0002 alone.
    assert lines[1] == "    applied before 0002-two.patch; skipping"
    assert lines[3] == "    already applied; skipping"
    assert (clone / "a.c").read_text() == SECOND


def test_a_series_committed_on_the_clone_is_skipped(tree: Path) -> None:
    clone = tree / "third_party" / "xnu"
    assert apply(tree).returncode == 0
    commit(clone, "patches applied")

    result = apply(tree)

    assert result.returncode == 0, result.stderr
    lines = result.stdout.splitlines()
    assert lines[1] == "    applied before 0002-two.patch; skipping"
    assert lines[3] == "    already applied; skipping"
    assert git(clone, "status", "--short") == ""


def test_a_patch_after_the_applied_one_is_applied(tree: Path) -> None:
    clone = tree / "third_party" / "xnu"
    write(clone, FIRST)
    commit(clone, "one")

    result = apply(tree)

    assert result.returncode == 0, result.stderr
    lines = result.stdout.splitlines()
    assert lines[1] == "    already applied; skipping"
    assert (clone / "a.c").read_text() == SECOND


def test_a_committed_series_is_left_alone_under_a_local_change(tree: Path) -> None:
    # Each patch is exported from its own commit on the clone; the tree then
    # carries an edit in the lines of the last patch, as a kernel patch in
    # the making does.
    clone = tree / "third_party" / "xnu"
    write(clone, FIRST)
    commit(clone, "one")
    patch_of(tree, "0001").write_text(git(clone, "format-patch", "-1", "HEAD", "--stdout"))
    assert apply(tree).returncode == 0
    commit(clone, "two")
    patch_of(tree, "0002").write_text(git(clone, "format-patch", "-1", "HEAD", "--stdout"))
    edited = SECOND.replace("return 111;", "return 1111;")
    write(clone, edited)

    result = apply(tree)

    assert result.returncode == 0, result.stderr
    assert result.stdout.count("skipping") == 2
    assert (clone / "a.c").read_text() == edited


def test_a_clone_back_at_the_base_gets_the_series_again(tree: Path) -> None:
    clone = tree / "third_party" / "xnu"
    assert apply(tree).returncode == 0
    commit(clone, "patches 0001 and 0002 applied")
    git(clone, "reset", "-q", "--hard", "HEAD~1")

    result = apply(tree)

    assert result.returncode == 0, result.stderr
    assert "committed in HEAD" not in result.stdout
    assert (clone / "a.c").read_text() == SECOND


def test_a_conflict_stops_the_script_and_leaves_the_tree(tree: Path) -> None:
    clone = tree / "third_party" / "xnu"
    write(clone, BASE.replace("return 1;", "return 99;"))
    commit(clone, "a change the series conflicts with")

    result = apply(tree)

    assert result.returncode != 0
    assert (clone / "a.c").read_text().count("return 99;") == 1
    assert git(clone, "status", "--short") == ""
