"""The APFS volume role and volume group tool of the guest pass: built, signed ad hoc, and called.

``tools/apfsvg/dtv-apfsvg.c`` is built for arm64 and signed ad hoc by
``scripts/build-dtv-apfsvg.sh`` into a directory outside the repository, since a compiled binary
never enters it.  It is then copied into a macOS 27 arm64 guest and run as root there; a test on
the host can only see the file itself, a Mach-O arm64 executable with an ad hoc signature, the
usage it prints on stdout with a non-zero status when its command line is not one of its three
commands, and -- for a command line the tool cannot even look up -- the failure it reports before
it asks any container.

``DTV_APFSVG`` names the binary to test; without it, the path the script writes by default.
"""

import os
import subprocess
from pathlib import Path

import pytest

DEFAULT_BINARY = Path.home() / "dev/darwintv-apple/macos27/work/mission-apfs/bin/dtv-apfsvg"

# The exit codes the tool documents (tools/apfsvg/dtv-apfsvg.c).
EXIT_DISK = 2
EXIT_USAGE = 64

# A BSD name no machine carries, so that a command line the tool accepts still ends at the first
# lookup instead of at a container's user client.
NO_SUCH_DISK = "disk999"
# What the tool prints when it asks IOKit for that name and gets nothing: the line that says the
# command line was valid, since a rejected one never gets this far.
NO_SUCH_DISK_LINE = "no IOService carries the BSD name"


def binary() -> Path:
    """The tool to test: ``DTV_APFSVG``, or where the build script writes it by default."""
    named = os.environ.get("DTV_APFSVG", "")
    path = Path(named).expanduser() if named else DEFAULT_BINARY
    if not path.is_file():
        pytest.skip(f"no dtv-apfsvg at {path}: run scripts/build-dtv-apfsvg.sh")
    return path


def run(*arguments: str) -> subprocess.CompletedProcess[str]:
    """The tool, run with these arguments: a command line it rejects talks to no container."""
    return subprocess.run([str(binary()), *arguments], capture_output=True, text=True, check=False)


def test_the_tool_is_an_arm64_mach_o() -> None:
    described = subprocess.run(["file", str(binary())], capture_output=True, text=True, check=False)
    assert described.returncode == 0, described.stderr
    assert "Mach-O" in described.stdout, described.stdout
    assert "arm64" in described.stdout, described.stdout


def test_the_tool_is_signed_ad_hoc() -> None:
    shown = subprocess.run(
        ["codesign", "-dvv", str(binary())], capture_output=True, text=True, check=False
    )
    assert shown.returncode == 0, shown.stderr
    # codesign -d writes its report to stderr; an ad hoc signature says "Signature=adhoc".
    report = shown.stdout + shown.stderr
    assert "Signature=adhoc" in report, report


@pytest.mark.parametrize(
    "arguments",
    [
        (),
        ("setrole",),
        ("setrole", "disk24"),
        ("setrole", "disk24", "0"),
        ("setrole", "disk24", "0", "0x100", "extra"),
        ("getrole",),
        ("getrole", "disk24"),
        ("getrole", "disk24", "0", "1"),
        ("vgadd",),
        ("vgadd", "disk24"),
        ("vgadd", "disk24", "0"),
        ("frobnicate",),
    ],
    ids=[
        "no-command",
        "setrole-alone",
        "setrole-without-role",
        "setrole-without-role-number",
        "setrole-too-many-arguments",
        "getrole-alone",
        "getrole-without-index",
        "getrole-too-many-arguments",
        "vgadd-alone",
        "vgadd-without-indexes",
        "vgadd-one-index",
        "unknown-command",
    ],
)
def test_a_command_line_it_does_not_know_prints_the_usage_and_fails(
    arguments: tuple[str, ...],
) -> None:
    ran = run(*arguments)
    assert ran.returncode == EXIT_USAGE, ran.stdout
    assert "usage" in ran.stdout, ran.stdout


def test_the_usage_names_the_three_commands() -> None:
    ran = run()
    for command in ("getrole", "setrole", "vgadd"):
        assert command in ran.stdout, ran.stdout


@pytest.mark.parametrize(
    "role", ["System", "xart", "0x10000", "65536", "70000", "0x", "", "-1", "0x1g", "1 0"]
)
def test_setrole_refuses_a_role_that_is_not_one_before_it_asks_iokit(role: str) -> None:
    """A role the tool cannot read is a usage error, and the tool stops before any lookup."""
    ran = run("setrole", NO_SUCH_DISK, "0", role)
    assert ran.returncode == EXIT_USAGE, ran.stdout
    assert "usage" in ran.stdout, ran.stdout
    # The lookup is the tool's first use of IOKit: a rejected role must not print its line.
    assert NO_SUCH_DISK_LINE not in ran.stdout, ran.stdout


@pytest.mark.parametrize("role", ["0", "1", "0x100", "256", "0X40", "0xffff", "65535"])
def test_setrole_takes_a_decimal_or_a_hexadecimal_role(role: str) -> None:
    """A role in either notation is accepted, so the command line reaches the disk lookup."""
    ran = run("setrole", NO_SUCH_DISK, "0", role)
    assert ran.returncode == EXIT_DISK, ran.stdout
    assert NO_SUCH_DISK_LINE in ran.stdout, ran.stdout


@pytest.mark.parametrize(
    "arguments",
    [("getrole", NO_SUCH_DISK, "0"), ("vgadd", NO_SUCH_DISK, "0", "1")],
    ids=["getrole", "vgadd"],
)
def test_getrole_and_vgadd_still_reach_the_disk_lookup(arguments: tuple[str, ...]) -> None:
    ran = run(*arguments)
    assert ran.returncode == EXIT_DISK, ran.stdout
    assert NO_SUCH_DISK_LINE in ran.stdout, ran.stdout
