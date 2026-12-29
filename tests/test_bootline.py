"""tools/bootline: rendering, the edits, the bound, the errors, and the three profiles.

The fixture is the boot line of the m27-hw-111 lot, the ``# cmdline:`` line of
``build/scratch/ref/manifest-111.txt``: ``daily.conf`` must render it with each
duplicate given once, the last occurrence kept (``PE_parse_boot_argn`` keeps
scanning after a match, ``pexpert/gen/bootargs.c``).
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from tools.bootline import (
    BOOT_LINE_MAX,
    KERNEL_ONLY,
    BootlineError,
    check_profiles,
    diff_profile,
    load_profile,
    main,
    parse_argument,
    parse_profile,
    render_arguments,
    render_profile,
    render_split,
)

# The boot line of m27-hw-111 (922 bytes), from the "# cmdline:" line of its manifest.
MANIFEST_111_LINE = (
    "debug=0xc serial=3 cpus=4 keepsyms=1 -noprogress dtvcrash=1 dtvsha3=1 dtvtrap=1 "
    "dtv_permissive=1 ipc_control_port_options=0 rootauth=0 dtvpacpager=1 dtvmetal_generic=1 "
    "dtvmetal_fc=1 "
    "dtvhidepath=/System/Library/CoreServices/UserAccountUpdater,/usr/libexec/mobileactivationd "
    "dtvmetal_procs=WindowServer,iconservicesagent,Chess,com.apple.WebKit.GPU,"
    "Preview,Grapher,glwin "
    "dtvgpu=1 dtvgpu_csd=1 dtvmetal_stderr=1 dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 "
    "dtvmetal_xrclamp=1 dtvfbcursor=1 ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100 "
    "dtvmetal_stats=2 dtvfbcost=2 dtvrtc=1 dtvfan=1 dtvbutton=1 dtvwifi=2 dtvmetal_async=2 "
    "dtvupdate=1 dtvfbgpu=1 dtveth=1 dtvnvme=1 dtvfbcost=10 dtvmetal_cache=1 "
    "dtvmetal_apple2=Chess dtvsmc=1 dtvclock=3 dtvsysinfo=1 dtvpacjit=1 "
    "dtvmetal_mac2=com.apple.WebKit.GPU dtvedid=1 dtvjscvt_fast=1 dtvmetal_ci=Preview dtvfbmode=1 "
    "dtvhdmiaudio=3 dtvfbmodes=1 dtvgl=1 dtvmetal_apple5=Grapher,glwin"
)


def name_of(token: str) -> str:
    return token.partition("=")[0]


def dedup_keeping_last(line: str) -> str:
    """The line with each name given once, at its last occurrence's position."""
    tokens = line.split()
    last = {name_of(token): index for index, token in enumerate(tokens)}
    return " ".join(token for index, token in enumerate(tokens) if last[name_of(token)] == index)


def write_profile(directory: Path, name: str, text: str) -> None:
    (directory / f"{name}.conf").write_text(text, encoding="utf-8")


# --- the profiles of the repository -----------------------------------------


# What the daily profile changed since that lot, on purpose: no list of programs any more
# (dtvmetal_auto), what WindowServer keeps of the GPU, fewer debug lines, and no measure of the
# swap queue (dtvswapexact), whose place in the line other arguments need.
DAILY_REMOVED = (
    "dtvmetal_procs",
    "dtvmetal_apple2",
    "dtvmetal_mac2",
    "dtvmetal_ci",
    "dtvmetal_apple5",
    "dtvswapexact",
)
DAILY_ADDED = (
    "dtvgpu_reserve=512",
    "dtvgpu_mem=auto",
    "dtvnet_open=2",
    "dtvbt=1",
    "dtvgpu_queue=1",
    "dtvgpu_quick=3",
    "dtvgpu_slice=8",
    "dtvmetal_auto=31",
    "dtvmetal_fence=1",
    "dtvmetal_early=1",
    "dtvmetal_aircache=1",
    "dtvmetal_ycbcr=1",
    "dtvgpu_import=1",
    "dtvmetal_gpuout=1",
    "dtvmetal_wrapper=1",
    "dtvfbpace=1",
    "dtvfbring=2",
    "dtvfbdamage=1",
    "dtvhdmirange=1",
    "dtvfbident=1",
    "dtvhevc=1",
    "dtvisa=3",
    "dtvquiet=1",
    "dtvpower=3",
    "dtvwatchdog=15",  # the board starts again by itself: m27-ssd-23
)
# The same argument with another value: the list of resolutions with the Underscan slider.
DAILY_CHANGED = {"dtvfbmodes=1": "dtvfbmodes=2"}


def test_daily_is_the_manifest_line_with_the_known_changes() -> None:
    tokens = render_arguments(load_profile("daily")).split()
    before = dedup_keeping_last(MANIFEST_111_LINE).split()
    kept = [
        DAILY_CHANGED.get(token, token) for token in before if name_of(token) not in DAILY_REMOVED
    ]
    assert len(before) - len(kept) == len(DAILY_REMOVED)
    assert [token for token in tokens if token not in DAILY_ADDED] == kept
    assert sorted(token for token in tokens if token in DAILY_ADDED) == sorted(DAILY_ADDED)
    # the duplicate of the manifest line is dtvfbcost, and the last occurrence wins
    assert MANIFEST_111_LINE.split().count("dtvfbcost=2") == 1
    assert "dtvfbcost=2" not in tokens
    assert tokens.count("dtvfbcost=10") == 1


def test_strict_is_daily_with_apple_s_security() -> None:
    """The line of m27-hw-280, now the usual one: three arguments apart, in place."""
    daily = render_arguments(load_profile("daily")).split()
    strict = render_arguments(load_profile("strict")).split()
    relaxed = {"ipc_control_port_options=0", "dtvsbcheck=1"}
    assert relaxed < set(daily)
    assert strict == [token for token in daily if token not in relaxed] + ["dtvapplesec=255"]
    # a program reads the mask (tools/guest-update/vaults.sh): it stays on the first line
    assert "dtvapplesec=255" in render_split("strict")[0].split()


def test_no_profile_names_a_program() -> None:
    for name in ("daily", "minimal", "strict"):
        assert not {arg.name for arg in load_profile(name)} & set(DAILY_REMOVED)


def test_minimal_is_a_subset_of_daily() -> None:
    daily = {arg.name for arg in load_profile("daily")}
    minimal = {arg.name for arg in load_profile("minimal")}
    assert minimal < daily  # a strict subset
    assert {"dtvgpu", "dtvnvme", "dtveth", "dtvfan", "dtv_permissive"} <= minimal
    assert (
        not {
            "dtvhdmiaudio",
            "dtvgl",
            "dtvmetal_apple5",
            "dtvmetal_ci",
            "dtvmetal_mac2",
            "dtvclock",
            "dtvfbmodes",
            "dtvedid",
            "dtvmetal_async",
        }
        & minimal
    )


def test_every_profile_renders_within_the_bound(capsys: pytest.CaptureFixture[str]) -> None:
    for name in ("daily", "minimal", "strict"):
        first, kernel = render_split(name)
        assert len(first) <= BOOT_LINE_MAX
        assert len(kernel) < 4096, "/chosen/dtv-kernel-args has no bound; this is common sense"
    assert main(["check"]) == 0
    out = capsys.readouterr().out
    assert "daily:" in out and "minimal:" in out and "strict:" in out


# --- rendering -------------------------------------------------------------------


def test_render_keeps_the_order_and_strips_comments(tmp_path: Path) -> None:
    write_profile(
        tmp_path,
        "p",
        "# a comment of its own\na=1 # trailing comment\n\n-noprogress\nb=two # another\n",
    )
    assert render_profile("p", tmp_path) == "a=1 -noprogress b=two"


def test_render_cli_prints_the_line_on_one_line(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\n")
    monkeypatch.setattr("tools.bootline.PROFILES_DIR", tmp_path)
    assert main(["render", "p"]) == 0
    assert capsys.readouterr().out == "a=1 b=2\n"


# --- the edits -------------------------------------------------------------------


def test_set_replaces_in_place(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\nc=3\n")
    # the mutation proof of the in-place replacement: appending instead would
    # give "a=1 b=2 c=3 b=9", and this test would fail
    assert render_profile("p", tmp_path, sets=["b=9"]) == "a=1 b=9 c=3"


def test_set_appends_an_absent_name(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\n")
    assert render_profile("p", tmp_path, sets=["c=3"]) == "a=1 b=2 c=3"


def test_set_a_bare_word(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    assert render_profile("p", tmp_path, sets=["-noprogress"]) == "a=1 -noprogress"


def test_unset_removes_and_append_adds_at_the_end(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\nc=3\n")
    assert render_profile("p", tmp_path, unsets=["b"], appends=["d=4"]) == "a=1 c=3 d=4"


def test_edits_apply_in_the_order_set_unset_append(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    # --set first, then --unset: the argument ends removed, whatever the argv order
    assert render_profile("p", tmp_path, sets=["a=2"], unsets=["a"]) == ""
    assert render_profile("p", tmp_path, unsets=["a"], appends=["a=3"]) == "a=3"


def test_set_replaces_in_place_through_the_cli(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\nc=3\n")
    monkeypatch.setattr("tools.bootline.PROFILES_DIR", tmp_path)
    assert main(["render", "p", "--set", "b=9"]) == 0
    assert capsys.readouterr().out == "a=1 b=9 c=3\n"


def test_append_refuses_a_duplicate_name(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    with pytest.raises(BootlineError, match="duplicate name 'a'"):
        render_profile("p", tmp_path, appends=["a=2"])


# --- the bound -------------------------------------------------------------------


def test_bound_1023_passes(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a" * BOOT_LINE_MAX + "\n")
    line = render_profile("p", tmp_path)
    assert len(line) == BOOT_LINE_MAX == 1023


def test_bound_1024_fails_with_the_length_the_excess_and_the_longest(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a" * (BOOT_LINE_MAX + 1) + "\n")
    with pytest.raises(BootlineError) as caught:
        render_profile("p", tmp_path)
    message = str(caught.value)
    assert "1024 bytes" in message
    assert "by 1" in message
    assert "the five longest arguments" in message


def test_bound_reports_the_five_longest_arguments(tmp_path: Path) -> None:
    # distinct letters, so no word is a substring of another
    longest = [
        letter * size for letter, size in zip("abcdef", (700, 600, 500, 400, 300, 200), strict=True)
    ]
    write_profile(tmp_path, "p", "\n".join(f"k{i}={word}" for i, word in enumerate(longest)))
    with pytest.raises(BootlineError) as caught:
        render_profile("p", tmp_path)
    message = str(caught.value)
    for word in longest[:5]:
        assert word in message
    assert longest[5] not in message


def test_warning_from_960_up_and_not_below(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    write_profile(tmp_path, "warn", "a" * 960 + "\n")
    write_profile(tmp_path, "quiet", "a" * 959 + "\n")
    render_profile("warn", tmp_path)
    assert "warning" in capsys.readouterr().err
    render_profile("quiet", tmp_path)
    assert capsys.readouterr().err == ""


# --- the errors ------------------------------------------------------------------


def test_unknown_profile_exits_2(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["render", "no-such-profile"]) == 2
    assert "unknown profile" in capsys.readouterr().err


def test_malformed_profile_name_exits_2(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["render", "../daily"]) == 2
    assert "malformed profile name" in capsys.readouterr().err


@pytest.mark.parametrize(
    "token",
    [
        "a b",  # a space
        'a"b',  # a quote
        "a'b",
        "caf\u00e9=1",  # non-ASCII
        "=1",  # an empty name
        "",
    ],
)
def test_malformed_arguments_are_refused(token: str) -> None:
    with pytest.raises(BootlineError, match="malformed argument|empty argument"):
        parse_argument(token, "test")


def test_malformed_set_values_are_refused(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    with pytest.raises(BootlineError, match="malformed argument"):
        render_profile("p", tmp_path, sets=["a b"])
    with pytest.raises(BootlineError, match="malformed argument"):
        render_profile("p", tmp_path, sets=['a"b'])
    with pytest.raises(BootlineError, match="non-ASCII"):
        render_profile("p", tmp_path, sets=["caf\u00e9=1"])
    with pytest.raises(BootlineError, match="empty name"):
        render_profile("p", tmp_path, sets=["=1"])


def test_malformed_set_exits_2(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    monkeypatch.setattr("tools.bootline.PROFILES_DIR", tmp_path)
    assert main(["render", "p", "--set", "a b"]) == 2
    assert "malformed argument" in capsys.readouterr().err


def test_duplicate_name_in_a_profile(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\na=3\n")
    with pytest.raises(BootlineError, match="duplicate name 'a'"):
        load_profile("p", tmp_path)


def test_one_argument_per_line(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1 b=2\n")
    with pytest.raises(BootlineError, match="one argument per line"):
        load_profile("p", tmp_path)


def test_unset_of_something_absent(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    with pytest.raises(BootlineError, match="no argument named 'zz'"):
        render_profile("p", tmp_path, unsets=["zz"])
    assert main(["render", "daily", "--unset", "zz"]) == 2


def test_unset_takes_a_name_not_a_value(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    with pytest.raises(BootlineError, match="--unset takes a name"):
        render_profile("p", tmp_path, unsets=["a=1"])


# --- include ---------------------------------------------------------------------


def test_include_expands_at_the_top(tmp_path: Path) -> None:
    write_profile(tmp_path, "base", "a=1\nb=2\n")
    write_profile(tmp_path, "p", "# comment\ninclude base\nc=3\n")
    assert render_profile("p", tmp_path) == "a=1 b=2 c=3"


def test_include_comes_once_at_the_top(tmp_path: Path) -> None:
    write_profile(tmp_path, "base", "a=1\n")
    write_profile(tmp_path, "p", "c=3\ninclude base\n")
    with pytest.raises(BootlineError, match="include comes once, at the top"):
        load_profile("p", tmp_path)
    write_profile(tmp_path, "p", "include base\ninclude base\n")
    with pytest.raises(BootlineError, match="include comes once, at the top"):
        load_profile("p", tmp_path)


def test_without_leaves_out_an_included_argument(tmp_path: Path) -> None:
    write_profile(tmp_path, "base", "a=1\n-b\nc=3\n")
    write_profile(tmp_path, "p", "include base\nwithout a # why\nwithout -b\nd=4\n")
    assert render_profile("p", tmp_path) == "c=3 d=4"
    # left out, a name may come back with another value
    write_profile(tmp_path, "p", "include base\nwithout a\na=2\n")
    assert render_profile("p", tmp_path) == "-b c=3 a=2"


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("include base\nwithout zz\n", "'base' has no argument 'zz'"),
        ("include base\nwithout a\nwithout a\n", "'base' has no argument 'a'"),
        ("include base\nwithout a=1\n", "malformed without line"),
        ("include base\nwithout\n", "malformed without line"),
        ("include base\nwithout a c\n", "malformed without line"),
        ("without a\n", "right under the include"),
        ("include base\nd=4\nwithout a\n", "right under the include"),
    ],
)
def test_a_wrong_without(tmp_path: Path, text: str, message: str) -> None:
    write_profile(tmp_path, "base", "a=1\nc=3\n")
    write_profile(tmp_path, "p", text)
    with pytest.raises(BootlineError, match=message):
        load_profile("p", tmp_path)


def test_include_of_an_unknown_profile(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "include nosuch\n")
    with pytest.raises(BootlineError, match="unknown profile 'nosuch'"):
        load_profile("p", tmp_path)


def test_include_cycle(tmp_path: Path) -> None:
    write_profile(tmp_path, "a", "include b\n")
    write_profile(tmp_path, "b", "include a\n")
    with pytest.raises(BootlineError, match="include cycle"):
        load_profile("a", tmp_path)


def test_include_duplicate_across_the_boundary(tmp_path: Path) -> None:
    write_profile(tmp_path, "base", "a=1\n")
    write_profile(tmp_path, "p", "include base\na=2\n")
    with pytest.raises(BootlineError, match="duplicate name 'a'"):
        load_profile("p", tmp_path)


def test_parse_profile_reports_the_line_of_the_duplicate() -> None:
    with pytest.raises(BootlineError, match=r"p.conf:3: duplicate name 'a'"):
        parse_profile("a=1\n# c\na=2\n", "p.conf")


# --- diff ------------------------------------------------------------------------


def test_diff_identical(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\n")
    assert diff_profile("p", "a=1 b=2", tmp_path) == 0
    assert capsys.readouterr().out == "identical\n"


def test_diff_more_less_different(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\nc=3\n")
    assert diff_profile("p", "a=1 b=9 d=4", tmp_path) == 1
    out = capsys.readouterr().out
    assert "more: d=4" in out
    assert "less: c=3" in out
    assert "different: b: profile has 'b=2', the line has 'b=9'" in out


def test_diff_reads_the_cmdline_of_a_manifest(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    write_profile(tmp_path, "p", "a=1\nb=2\n")
    manifest = tmp_path / "manifest.txt"
    manifest.write_text("# mk-pi5-set.sh today\n# cmdline: a=1 b=2\n# EXTRA_LINE: x\n")
    assert diff_profile("p", f"@{manifest}", tmp_path) == 0
    assert capsys.readouterr().out == "identical\n"


def test_diff_manifest_without_a_cmdline_line(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "a=1\n")
    manifest = tmp_path / "manifest.txt"
    manifest.write_text("# no cmdline here\n")
    with pytest.raises(BootlineError, match="no '# cmdline:' line"):
        diff_profile("p", f"@{manifest}", tmp_path)


def test_diff_reports_a_duplicate_and_compares_the_last_value(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    write_profile(tmp_path, "p", "a=2\n")
    # the line's effective value is the last occurrence, as in PE_parse_boot_argn
    assert diff_profile("p", "a=1 a=2", tmp_path) == 1
    out = capsys.readouterr().out
    assert "duplicate: 'a=1' then 'a=2'" in out
    assert "different" not in out


def test_diff_against_the_manifest_of_m27_hw_111(
    capsys: pytest.CaptureFixture[str],
) -> None:
    # the repository's daily profile against the lot's own line: the known changes only
    assert diff_profile("daily", MANIFEST_111_LINE) == 1
    out = capsys.readouterr().out
    assert "duplicate: 'dtvfbcost=2' then 'dtvfbcost=10' (the last wins)\n" in out
    less = {line.split()[1] for line in out.splitlines() if line.startswith("less: ")}
    more = {
        line.split()[1].partition("=")[0] for line in out.splitlines() if line.startswith("more: ")
    }
    assert less == set(DAILY_ADDED)
    assert more == set(DAILY_REMOVED)
    different = [line for line in out.splitlines() if line.startswith("different: ")]
    assert different == [
        f"different: {name_of(old)}: profile has {new!r}, the line has {old!r}"
        for old, new in DAILY_CHANGED.items()
    ]


# --- check -----------------------------------------------------------------------


def test_check_reports_every_profile(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    write_profile(tmp_path, "a", "x=1\n")
    write_profile(tmp_path, "b", "y=2\nz=3\n")
    assert check_profiles(tmp_path) == 0
    out = capsys.readouterr().out
    assert "a: 3 bytes, 1 arguments" in out
    assert "b: 7 bytes, 2 arguments" in out


def test_check_exits_2_on_a_bad_profile(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    write_profile(tmp_path, "good", "x=1\n")
    write_profile(tmp_path, "bad", "x=1\nx=2\n")
    assert check_profiles(tmp_path) == 2
    assert "duplicate name" in capsys.readouterr().err


def test_check_exits_2_on_an_over_bound_profile(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    write_profile(tmp_path, "big", "a" * (BOOT_LINE_MAX + 1) + "\n")
    assert check_profiles(tmp_path) == 2
    assert "over the 1023-byte bound" in capsys.readouterr().err


# --- the two lines ---------------------------------------------------------------


def test_split_keeps_every_argument_once_and_binds_the_first_line_only(tmp_path: Path) -> None:
    write_profile(tmp_path, "p", "debug=0xc\ndtvisa=3\ndtvmetal_auto=31\ndtvrtc=1\n")
    assert render_split("p", tmp_path) == ("debug=0xc dtvmetal_auto=31", "dtvisa=3 dtvrtc=1")
    long = "dtvhidepath=/" + "a" * BOOT_LINE_MAX
    first, kernel = render_split("p", tmp_path, sets=[long])
    assert len(first) < 40 and long in kernel
    with pytest.raises(BootlineError, match="1023"):
        render_split("p", tmp_path, appends=["-" + "a" * BOOT_LINE_MAX])


def test_the_daily_profile_splits_into_what_it_renders_whole() -> None:
    first, kernel = render_split("daily")
    names = [word.split("=")[0] for word in (first + " " + kernel).split()]
    assert sorted(names) == sorted(a.name for a in load_profile("daily"))
    assert "dtv_permissive=1" in first.split(), "whoever asks the system is told"


def test_no_program_reads_an_argument_that_only_the_kernel_is_given() -> None:
    """kern.bootargs shows the first line: a program that reads a name there must find it."""
    root = Path(__file__).resolve().parents[1]
    readers = [
        path
        for pattern in ("tools/**/*", "scripts/*")
        for path in root.glob(pattern)
        if path.suffix in {".c", ".m", ".h", ".mm", ".sh", ".pl", ".swift"}
        and not {"bench", "mesa-patches"} & set(path.parts)
        and "bootargs" in path.read_text(errors="replace")
    ]
    assert len(readers) >= 5
    for path in readers:
        code = re.sub(r"/\*.*?\*/|//[^\n]*|^\s*#[^\n]*", "", path.read_text(), flags=re.S | re.M)
        words = set(re.findall(r"[A-Za-z_][A-Za-z0-9_-]*", code))
        assert not words & KERNEL_ONLY, path
