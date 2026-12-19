"""Tests of tools.qemuboot.report: synthetic boot logs, no QEMU started, no Apple byte."""

import json
import subprocess
import sys
from pathlib import Path

import pytest

from tools.qemuboot.report import main, parse_log

ROOT = Path(__file__).resolve().parents[1]


def ld(stamp: str, rest: str) -> str:
    """One launchd line; the pieces keep every source line under 100 columns."""
    return f"com.apple.xpc.launchd|1970-01-01 {stamp} {rest}"


LOG = (
    "\n".join(
        [
            "# kernel: /path/kernel size=37187584 sha256=deadbeef",
            "# cmdline: debug=0xc serial=3 launchd_log_serial=1 dtvcrash=1",
            "# tag: endpointsecurity=NEUTRALISED",
            ld("00:00:01.487174", "(mount-phase-1) <Notice>: Doing boot task"),
            ld("00:00:02.551655", "(EndpointSecurity) <Notice>: Doing boot task"),
            ld("00:00:02.551598", "(auearlyboot) <Notice>: optional boot task not present"),
            "endpointsecurityd: Timed out waiting for EndpointSecurityDriver to appear "
            "(30.000000 seconds).",
            ld("00:00:34.240820", "<Emergency>: Boot task failed: tzinit - exited due to SIGSEGV"),
            ld(
                "00:00:39.722278",
                "(system/com.apple.notifyd [100]) <Notice>: service state: running",
            ),
            ld(
                "00:00:39.900000",
                "(system/com.apple.notifyd [100]) <Notice>: service state: running",
            ),
            ld(
                "00:00:40.000000",
                "(system/com.apple.opendirectoryd [88]) <Notice>: service state: running",
            ),
            ld(
                "00:00:40.500000",
                "(system/com.apple.notifyd [100]) <Notice>: Service only ran for 0 seconds. "
                "Pushing respawn out by 10 seconds.",
            ),
            ld(
                "00:00:41.000000",
                "(system/com.apple.notifyd [102]) <Error>: exited due to SIGTRAP "
                "| sent by exc handler[99]",
            ),
            ld(
                "00:00:42.000000",
                "(system/com.apple.notifyd [104]) <Error>: exited due to SIGTRAP "
                "| sent by exc handler[99]",
            ),
            ld(
                "00:00:43.000000",
                "(system/com.apple.systemstats.analysis [60]) <Error>: exited due to exit(255)",
            ),
            ld(
                "00:00:44.000000",
                "(system/com.apple.notifyd [106]) <Notice>: Service only ran for 1 seconds. "
                "Pushing respawn out by 10 seconds.",
            ),
            "dtv crash: notifyd[85] sig 5 code 0x600000001 sub 0x102e7056c "
            "slide 0x7f4c000 mh 0x102e68000",
            "dtv crash: notifyd pc 0x102e7056c lr 0x18819a874 sp 0x16d01e960 fp 0x16d01e970 "
            "far 0x16d130000",
            "dtv crash: notifyd bt 0x18819c400 0x1881a5a10 0x0",
            "CODE SIGNING: cs_invalid_page(0x1b064c000): p=13[endpointsecurity] final status "
            "0x22000000, allowing (remove VALID) page",
            "panic(cpu 0 caller 0xfffffff00789e8dc): userspace panic: "
            "boot task failure: tzinit - exited due to SIGSEGV",
            "Kernel data abort at 0x1234 / panic(cpu 0 caller 0x5678): second panic",
        ]
    )
    + "\n"
)

NO_PANIC = (
    "\n".join(
        [
            "# kernel: /k size=1 sha256=x",
            ld("00:00:01.487174", "(mount) <Notice>: Doing boot task"),
            ld("00:00:05.000000", "(system/com.apple.foo [9]) <Notice>: service state: running"),
            "com.apple.xpc.launchd|1969-12-31 16:00:35.000000 (late) <Notice>: Doing boot task",
        ]
    )
    + "\n"
)

GLUED = (
    "\n".join(
        [
            "# tag: glued=1",
            f"boot noise {ld('00:00:02.000000', '(glued-task) <Notice>: Doing boot task')}",
            ld("00:00:03.000000", "(system/com.apple.glued [7]) <Notice>: service state: running")
            + "TRAILING",
            "noise dtv crash: gluedproc[3] sig 11 code 0x1 sub 0x2 slide 0x3 mh 0x4",
            "panic(cpu 0 caller 0xaa): glued panic",
        ]
    )
    + "\n"
)


# --- parsing ---------------------------------------------------------------


def test_provenance_header_lines() -> None:
    assert parse_log(LOG)["provenance"] == [
        "# kernel: /path/kernel size=37187584 sha256=deadbeef",
        "# cmdline: debug=0xc serial=3 launchd_log_serial=1 dtvcrash=1",
        "# tag: endpointsecurity=NEUTRALISED",
    ]


def test_boot_tasks_in_order_with_the_absent_one() -> None:
    assert parse_log(LOG)["boot_tasks"] == [
        {"name": "mount-phase-1", "stamp": 0.0, "status": "done"},
        {"name": "EndpointSecurity", "stamp": pytest.approx(1.064481), "status": "done"},
        {"name": "auearlyboot", "stamp": pytest.approx(1.064424), "status": "absent"},
    ]


def test_failed_boot_task() -> None:
    assert parse_log(LOG)["failed_boot_task"] == {
        "name": "tzinit",
        "reason": "exited due to SIGSEGV",
        "stamp": pytest.approx(32.753646),
    }


def test_running_services_are_distinct_with_their_first_stamp() -> None:
    assert parse_log(LOG)["running_services"] == {
        "system/com.apple.notifyd": pytest.approx(38.235104),
        "system/com.apple.opendirectoryd": pytest.approx(38.512826),
    }


def test_abnormal_exits_counted_per_name_and_reason() -> None:
    assert parse_log(LOG)["abnormal_exits"] == [
        {"name": "system/com.apple.notifyd", "reason": "SIGTRAP", "count": 2},
        {"name": "system/com.apple.systemstats.analysis", "reason": "exit(255)", "count": 1},
    ]


def test_respawn_counts_per_service() -> None:
    assert parse_log(LOG)["respawns"] == {"system/com.apple.notifyd": 2}


def test_dtv_crashes_grouped_by_process() -> None:
    assert parse_log(LOG)["crashes"] == [
        {
            "process": "notifyd",
            "count": 3,
            "signal": 5,
            "pc": "0x102e7056c",
            "lr": "0x18819a874",
            "far": "0x16d130000",
            "mh": "0x102e68000",
            "slide": "0x7f4c000",
            "bt": ["0x18819c400", "0x1881a5a10", "0x0"],
        }
    ]


def test_last_three_lines() -> None:
    assert parse_log(LOG)["last_lines"] == LOG.splitlines()[-3:]


def test_verdict_is_the_first_panic_line() -> None:
    assert parse_log(LOG)["verdict"] == (
        "panic: userspace panic: boot task failure: tzinit - exited due to SIGSEGV"
    )


def test_verdict_without_panic_reports_the_last_guest_stamp() -> None:
    report = parse_log(NO_PANIC)
    assert report["verdict"] == "no panic in 57633.512826 s of guest time"
    assert report["failed_boot_task"] is None
    assert [task["name"] for task in report["boot_tasks"]] == ["mount", "late"]
    assert report["last_lines"] == NO_PANIC.splitlines()[1:]


def test_glued_lines_still_match() -> None:
    report = parse_log(GLUED)
    assert report["boot_tasks"] == [{"name": "glued-task", "stamp": 0.0, "status": "done"}]
    assert report["running_services"] == {"system/com.apple.glued": 1.0}
    assert report["crashes"] == [
        {
            "process": "gluedproc",
            "count": 1,
            "signal": 11,
            "pc": None,
            "lr": None,
            "far": None,
            "mh": "0x4",
            "slide": "0x3",
            "bt": [],
        }
    ]
    assert report["verdict"] == "panic: glued panic"


# --- the entry point -------------------------------------------------------


def test_text_report(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    log = tmp_path / "boot.log"
    log.write_text(LOG, encoding="latin-1")
    assert main([str(log)]) == 0
    out = capsys.readouterr().out
    assert "provenance:" in out
    assert "  # tag: endpointsecurity=NEUTRALISED" in out
    assert "boot tasks:" in out
    assert "  1.064424  auearlyboot  absent" in out
    assert "failed boot task:" in out
    assert "  32.753646  tzinit  exited due to SIGSEGV" in out
    assert "services running:" in out
    assert "  38.235104  system/com.apple.notifyd" in out
    assert "services exited abnormally:" in out
    assert "  system/com.apple.notifyd  SIGTRAP  x2" in out
    assert "pushed to respawn:" in out
    assert "  system/com.apple.notifyd  x2" in out
    assert "dtv crash records:" in out
    assert "notifyd  x3  signal=5" in out
    assert "last 3 lines:" in out
    assert "verdict:" in out
    assert "  panic: userspace panic: boot task failure: tzinit - exited due to SIGSEGV" in out


def test_json_output_round_trips(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    log = tmp_path / "boot.log"
    log.write_text(LOG, encoding="latin-1")
    assert main([str(log), "--json"]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["provenance"][0] == "# kernel: /path/kernel size=37187584 sha256=deadbeef"
    assert report["boot_tasks"][0] == {"name": "mount-phase-1", "stamp": 0.0, "status": "done"}
    assert report["failed_boot_task"]["name"] == "tzinit"
    assert report["running_services"]["system/com.apple.notifyd"] == pytest.approx(38.235104)
    assert report["abnormal_exits"][0] == {
        "name": "system/com.apple.notifyd",
        "reason": "SIGTRAP",
        "count": 2,
    }
    assert report["respawns"] == {"system/com.apple.notifyd": 2}
    assert report["crashes"][0]["process"] == "notifyd"
    assert report["crashes"][0]["bt"] == ["0x18819c400", "0x1881a5a10", "0x0"]
    assert report["last_lines"] == LOG.splitlines()[-3:]
    assert report["verdict"] == (
        "panic: userspace panic: boot task failure: tzinit - exited due to SIGSEGV"
    )


def test_module_entry_point(tmp_path: Path) -> None:
    log = tmp_path / "boot.log"
    log.write_text(NO_PANIC, encoding="latin-1")
    done = subprocess.run(
        [sys.executable, "-m", "tools.qemuboot.report", str(log), "--json"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stderr
    assert json.loads(done.stdout)["verdict"] == "no panic in 57633.512826 s of guest time"


def test_latin1_guest_bytes(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    log = tmp_path / "boot.log"
    log.write_bytes(b"# tag: x=1\ncaf\xe9 \xff guest line\n")
    assert main([str(log)]) == 0
    assert "café ÿ guest line" in capsys.readouterr().out


def test_unreadable_log_exits_2(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main([str(tmp_path / "missing.log")]) == 2
    assert "error" in capsys.readouterr().err
    assert main([str(tmp_path)]) == 2
