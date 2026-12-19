"""The gates of ``hil-deploy --empty``: the remote script is inspected, no SSH ever happens."""

import argparse
import shlex
import subprocess

import pytest

from hil_tools.hilkit import deploy, ssh
from hil_tools.hilkit.config import HilError

ROOT = "/srv/tftp"


def noop_say(msg: str) -> None:
    """Swallow the messages; cmd_deploy would print them."""


class FakePikvm:
    """Records the command and answers like ssh.pikvm does, without touching the network."""

    def __init__(self, returncode: int = 0, stdout: str = "") -> None:
        self.returncode = returncode
        self.stdout = stdout
        self.cmds: list[str] = []

    def __call__(
        self,
        cfg: dict[str, str],
        cmd: str,
        *,
        timeout: float = 60,
        check: bool = True,
        stdin: bytes | None = None,
        binary: bool = False,
    ) -> subprocess.CompletedProcess:
        self.cmds.append(cmd)
        if check and self.returncode != 0:
            raise HilError(f"pikvm: exit {self.returncode}: {cmd[:120]}")
        return subprocess.CompletedProcess(
            args=cmd, returncode=self.returncode, stdout=self.stdout, stderr=""
        )


def make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="hil")
    sub = parser.add_subparsers(dest="tool", required=True)
    deploy.add_parser(sub)
    return parser


def script_of(fake: FakePikvm) -> str:
    """The remote script is the second word of the single 'bash -c <script>' call."""
    assert len(fake.cmds) == 1
    words = shlex.split(fake.cmds[0])
    assert words[0:2] == ["bash", "-c"]
    return words[2]


def test_empty_wraps_the_deletion_in_rw_and_ro(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakePikvm()
    monkeypatch.setattr(ssh, "pikvm", fake)

    assert deploy.empty_root({"HIL_TFTP_ROOT": ROOT}, noop_say) == 0

    script = script_of(fake)
    assert script.startswith("set -e\nrw >/dev/null\ntrap 'ro >/dev/null' EXIT\n")
    assert f"find {ROOT} -mindepth 1 -delete\nsync\nro >/dev/null\n" in script


def test_empty_deletion_is_scoped_to_the_validated_root(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    fake = FakePikvm()
    monkeypatch.setattr(ssh, "pikvm", fake)

    deploy.empty_root({"HIL_TFTP_ROOT": ROOT}, noop_say)

    script = script_of(fake)
    # The root itself is never an operand (-mindepth 1) and no name goes through the
    # shell: no glob, no rm, so a hostile entry cannot escape nor follow its target.
    assert script.count(f"find {ROOT} -mindepth 1 -delete") == 1
    assert script.count(f"find {ROOT} -mindepth 1 -print | sort") == 1
    assert "rm " not in script
    assert "*" not in script  # no shell glob: the validated root cannot contain one either


def test_empty_normalizes_a_trailing_slash_root(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakePikvm()
    monkeypatch.setattr(ssh, "pikvm", fake)

    deploy.empty_root({"HIL_TFTP_ROOT": ROOT + "/"}, noop_say)

    assert f"find {ROOT} -mindepth 1 -delete" in script_of(fake)


@pytest.mark.parametrize("bad", ["", "/", "srv/tftp", "/srv tftp", "/srv/tftp;x", "/srv/tf'p"])
def test_unsafe_roots_are_refused_before_any_remote_call(
    monkeypatch: pytest.MonkeyPatch, bad: str
) -> None:
    fake = FakePikvm()
    monkeypatch.setattr(ssh, "pikvm", fake)

    with pytest.raises(HilError):
        deploy.empty_root({"HIL_TFTP_ROOT": bad}, noop_say)

    assert fake.cmds == []


def test_a_failing_remote_command_raises_hil_error(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakePikvm(returncode=1)
    monkeypatch.setattr(ssh, "pikvm", fake)

    with pytest.raises(HilError):
        deploy.empty_root({"HIL_TFTP_ROOT": ROOT}, noop_say)


def test_a_clean_root_exits_zero_and_says_the_bench_is_neutral(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    fake = FakePikvm(stdout="")
    monkeypatch.setattr(ssh, "pikvm", fake)
    said: list[str] = []

    code = deploy.empty_root({"HIL_TFTP_ROOT": ROOT}, said.append)

    assert code == 0
    assert any("kernel8.img" in msg and ROOT in msg for msg in said)


def test_leftovers_exit_non_zero_and_are_listed(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakePikvm(stdout=f"{ROOT}/kernel8.img\n{ROOT}/.stage\n")
    monkeypatch.setattr(ssh, "pikvm", fake)
    said: list[str] = []

    code = deploy.empty_root({"HIL_TFTP_ROOT": ROOT}, said.append)

    assert code != 0
    assert any(f"{ROOT}/kernel8.img" in msg for msg in said)
    assert any(f"{ROOT}/.stage" in msg for msg in said)


def test_parser_accepts_a_bare_empty() -> None:
    args = make_parser().parse_args(["deploy", "--empty"])

    assert args.empty is True
    assert args.fetch_firmware is None
    assert args.func is deploy.cmd_deploy


def test_parser_rejects_empty_with_an_artifact(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as excinfo:
        make_parser().parse_args(["deploy", "--empty", "build/netboot/darwintv"])

    assert excinfo.value.code == 2
    assert "not allowed with" in capsys.readouterr().err


def test_parser_rejects_empty_with_fetch_firmware(
    capsys: pytest.CaptureFixture[str],
) -> None:
    with pytest.raises(SystemExit) as excinfo:
        make_parser().parse_args(["deploy", "--empty", "--fetch-firmware", "/tmp/fw"])

    assert excinfo.value.code == 2
    assert "not allowed with" in capsys.readouterr().err
