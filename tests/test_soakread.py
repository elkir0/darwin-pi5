"""Tests for tools/bench/soak/soakread.py and a stubbed run of tools/bench/soak/soak.sh.

Two kinds of tests:

* Synthetic logs through the soakread.py CLI: flat, a leak of one GPU handle a round in noise,
  a step that then stays flat (not a leak), a warm-up, a changed WindowServer, damaged and
  interleaved console lines, a site failure that must not fail the run, an application not up,
  GPU fault counters (only the delta during the run counts), crash reports, a mode not restored,
  too few rounds, and two mutation proofs (the warm-up exclusion, and — on a copy of soak.sh —
  the step bound).

* soak.sh itself, run on this Mac with every guest command replaced by a stub directory first
  in PATH (open, launchctl, osascript, pkill, pgrep, top, ioreg, afplay, shutdown, sync,
  vm_stat, footprint, sysctl, ps, sleep) plus a directory of symlinks to the harmless tools it
  needs (bash, perl, date, awk, grep, sed, find, ...). The real open, osascript, launchctl,
  pkill and shutdown are unreachable: they are in neither directory, the stubs never exec them,
  and soak.sh refuses to run off the guest unless SOAK_TEST=1. These runs prove the order of
  the steps, that a hanging stub is killed by the step bound (and the round goes on), that HALT
  reaches the shutdown stub, and that the measure line parses in soakread.
"""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SOAK_DIR = ROOT / "tools" / "bench" / "soak"
SOAKREAD = SOAK_DIR / "soakread.py"
SOAK_SH = SOAK_DIR / "soak.sh"
SOAK_START_SH = SOAK_DIR / "soak-start.sh"

MEASURE_KEYS = {
    "r",
    "t",
    "up",
    "ws",
    "ws_mb",
    "ws_fp",
    "wk_mb",
    "kern_mb",
    "zone_mb",
    "free_mb",
    "comp_mb",
    "swap_mb",
    "load",
    "temp",
    "ips",
    "procs",
    "gpu_h",
    "gpu_mb",
    "gpu_jobs",
    "gpu_timeouts",
    "gpu_vios",
    "gpu_resets",
    "gpu_refused",
    "ws_h",
}

BASE = {
    "up": 6,
    "ws": 424,
    "ws_mb": 512,
    "ws_fp": 512,
    "wk_mb": 0,
    "kern_mb": 4000,
    "zone_mb": "na",
    "free_mb": 1500,
    "comp_mb": 800,
    "swap_mb": 128,
    "load": 1.2,
    "temp": 62.5,
    "ips": 0,
    "procs": 300,
    "gpu_h": 100,
    "gpu_mb": 100,
    "gpu_jobs": 5000,
    "gpu_timeouts": 0,
    "gpu_vios": 0,
    "gpu_resets": 0,
    "gpu_refused": 0,
    "ws_h": 7,
}


def mline(r: int, t: int, **kw: object) -> str:
    """One synthetic measure line; BASE values overridden by kw."""
    vals = dict(BASE)
    vals.update(kw)
    body = " ".join(f"{k}={v}" for k, v in vals.items())
    return f"soak: m r={r} t={t} {body}"


def write_log(tmp_path: Path, name: str, lines: list[str]) -> Path:
    path = tmp_path / name
    path.write_text("\n".join(lines) + "\n")
    return path


def run_soakread(log: Path, script: Path = SOAKREAD) -> tuple[int, dict]:
    proc = subprocess.run(
        [sys.executable, str(script), "--json", str(log)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    return proc.returncode, json.loads(proc.stdout)


def run_soakread_text(log: Path) -> tuple[int, str]:
    proc = subprocess.run(
        [sys.executable, str(SOAKREAD), str(log)],
        capture_output=True,
        text=True,
        timeout=60,
    )
    return proc.returncode, proc.stdout


# --- synthetic logs -----------------------------------------------------------------------------


def test_flat_log_exits_zero(tmp_path: Path) -> None:
    log = write_log(tmp_path, "flat.log", [mline(r, 60 * r) for r in range(1, 11)])
    rc, data = run_soakread(log)
    assert rc == 0
    assert data["rounds"] == 10
    assert data["grows"] == []
    assert data["faults"] == []
    assert data["windowserver"]["changed"] is False
    assert all(s["verdict"] not in ("grows", "falls") for s in data["measures"].values())
    assert data["measures"]["ws_fp"]["verdict"] == "flat"
    assert data["measures"]["zone_mb"]["verdict"] == "na"  # na in every round: no samples
    rc_text, out = run_soakread_text(log)
    assert rc_text == 0
    assert "result: OK" in out


def test_handle_leak_of_one_a_round_grows(tmp_path: Path) -> None:
    noise = [0, 1, -1, 0, 1, -1, 0, 1, -1, 0, 1, -1]
    lines = [mline(r, 60 * r, gpu_h=100 + r + noise[r - 1]) for r in range(1, 13)]
    rc, data = run_soakread(write_log(tmp_path, "leak.log", lines))
    assert rc == 1
    assert data["grows"] == ["gpu_h"]
    assert data["measures"]["gpu_h"]["verdict"] == "grows"
    assert data["measures"]["gpu_h"]["slope_per_hour"] == pytest.approx(60.0)
    assert data["faults"] == []


def test_step_then_flat_is_not_a_leak(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r, ws_fp=500 if r < 5 else 700) for r in range(1, 13)]
    lines.append("soak: step-timeout webgl")
    rc, data = run_soakread(write_log(tmp_path, "step.log", lines))
    assert data["measures"]["ws_fp"]["verdict"] == "flat"  # the jump is not a leak
    assert data["grows"] == []
    assert data["step_timeouts"] == ["webgl"]
    assert rc == 1  # a step timeout is a fault, but not drift
    assert data["faults"] == ["step-timeouts"]


def test_warmup_rounds_are_excluded(tmp_path: Path) -> None:
    # rounds 1-3 rise steeply, rounds 4-7 are flat: with the warm-up excluded the slope is 0.
    # (Seven rounds, not eight: with eight, the zero-slope pairs would still dominate the
    # Theil-Sen median even without the exclusion, and the mutation below would not be caught.)
    rises = [100, 200, 300, 300, 300, 300, 300]
    lines = [mline(r, 60 * r, ws_fp=rises[r - 1]) for r in range(1, 8)]
    rc, data = run_soakread(write_log(tmp_path, "warm.log", lines))
    assert rc == 0
    assert data["measures"]["ws_fp"]["verdict"] == "flat"
    assert data["grows"] == []


def test_mutation_warmup_exclusion_is_caught(tmp_path: Path) -> None:
    """With the warm-up exclusion reverted, the warm-up log must verdict grows (exit 1)."""
    mutated = tmp_path / "soakread-mutated.py"
    text = SOAKREAD.read_text()
    assert "WARMUP_ROUNDS = 3" in text
    mutated.write_text(text.replace("WARMUP_ROUNDS = 3", "WARMUP_ROUNDS = 0"))
    rises = [100, 200, 300, 300, 300, 300, 300]
    lines = [mline(r, 60 * r, ws_fp=rises[r - 1]) for r in range(1, 8)]
    log = write_log(tmp_path, "warm.log", lines)
    rc, data = run_soakread(log, script=mutated)
    assert rc == 1
    assert data["measures"]["ws_fp"]["verdict"] == "grows"


def test_windowserver_changed_is_a_fault(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r, ws=424 if r < 7 else 425) for r in range(1, 13)]
    rc, data = run_soakread(write_log(tmp_path, "ws.log", lines))
    assert rc == 1
    assert data["windowserver"]["changed"] is True
    assert "windowserver-changed" in data["faults"]


def test_damaged_and_interleaved_lines(tmp_path: Path) -> None:
    lines = []
    for r in range(1, 11):
        line = mline(r, 60 * r)
        if r == 2:
            line = "2026-12-22 03:14:15.123 +0000 g12: " + line  # console prefix
        if r == 3:
            line = line[:60]  # truncated mid-token: a damaged fragment, dropped
        if r == 4:
            line = line.replace("ws=424", "ws=424panic(cpu 0 caller 0xffffff)")  # interleaved
        if r == 5:
            lines.append(line)  # written twice (stdout and console): counted once
        if r == 6:
            lines.append(line[:60])  # split across two physical lines: both fragments dropped
            lines.append(line[60:])
            continue
        lines.append(line)
    lines.append("panic(cpu 0 caller 0xffffff00)")  # garbage between the rounds
    lines.append("")
    lines.append("\x00\x01binary garbage")
    rc, data = run_soakread(write_log(tmp_path, "damaged.log", lines))
    assert rc == 0
    # rounds 3 (truncated) and 6 (split) are lost; the duplicate of 5 is counted once
    assert data["rounds"] == 8
    assert data["grows"] == []
    assert data["faults"] == []


def test_site_failure_is_not_a_fault(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r) for r in range(1, 9)]
    lines.append("soak: r3 site-fail http://site-a.example/")
    lines.append("soak: r5 site-fail http://site-b.example/")
    rc, data = run_soakread(write_log(tmp_path, "sites.log", lines))
    assert rc == 0
    assert data["site_failures"] == ["http://site-a.example/", "http://site-b.example/"]
    assert data["faults"] == []


def test_application_not_up_is_a_fault(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r, up=5 if r == 7 else 6) for r in range(1, 9)]
    lines.append("soak: r7 app-down Photos")
    rc, data = run_soakread(write_log(tmp_path, "appdown.log", lines))
    assert rc == 1
    assert "applications-not-up" in data["faults"]
    assert data["applications_not_up"]["rounds"] == [7]
    assert data["applications_not_up"]["names"] == ["Photos"]


def test_gpu_fault_delta_during_the_run_counts(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r, gpu_timeouts=0 if r < 7 else 2) for r in range(1, 13)]
    rc, data = run_soakread(write_log(tmp_path, "gpufault.log", lines))
    assert rc == 1
    assert "gpu-faults" in data["faults"]
    assert data["gpu_faults"]["deltas"]["gpu_timeouts"] == 2


def test_gpu_fault_baseline_before_the_run_does_not_count(tmp_path: Path) -> None:
    # faults from boot, not from the soak: the delta over the run is zero
    lines = [mline(r, 60 * r, gpu_timeouts=5) for r in range(1, 13)]
    rc, data = run_soakread(write_log(tmp_path, "gpubase.log", lines))
    assert rc == 0
    assert data["gpu_faults"]["deltas"]["gpu_timeouts"] == 0
    assert "gpu-faults" not in data["faults"]


def test_crash_reports_are_a_fault(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r, ips=0 if r < 6 else 1) for r in range(1, 9)]
    lines.append("soak: report WindowServer-2026-12-22-031415.ips")
    rc, data = run_soakread(write_log(tmp_path, "crash.log", lines))
    assert rc == 1
    assert "crash-reports" in data["faults"]
    assert data["crash_reports"]["names"] == ["WindowServer-2026-12-22-031415.ips"]


def test_a_reported_user_fault_is_shown_but_is_no_crash(tmp_path: Path) -> None:
    """ExcUserFault_ is written by a program that goes on (iconservicesagent, on the Pi)."""
    lines = [mline(r, 60 * r, ips=0 if r < 6 else 1) for r in range(1, 9)]
    name = "ExcUserFault_iconservicesagent-2026-12-21-212900.ips"
    lines += [f"soak: report {name}"] * 2  # the console carries each line twice
    rc, data = run_soakread(write_log(tmp_path, "fault.log", lines))
    assert rc == 0
    assert data["crash_reports"]["names"] == [name]
    lines.append(mline(9, 540, ips=2))  # one more report, whose name was lost
    rc, data = run_soakread(write_log(tmp_path, "lost.log", lines))
    assert rc == 1
    assert "crash-reports" in data["faults"]


def test_mode_not_restored_is_a_fault(tmp_path: Path) -> None:
    lines = [mline(r, 60 * r) for r in range(1, 9)]
    lines.append("soak: r4 mode-back=no (now 1280x720)")
    rc, data = run_soakread(write_log(tmp_path, "mode.log", lines))
    assert rc == 1
    assert "mode-not-restored" in data["faults"]


def test_too_few_rounds_exit_2(tmp_path: Path) -> None:
    log = write_log(tmp_path, "few.log", [mline(r, 60 * r) for r in range(1, 6)])
    rc, data = run_soakread(log)
    assert rc == 2
    assert data["rounds"] == 5


def test_empty_log_exit_2(tmp_path: Path) -> None:
    rc, data = run_soakread(write_log(tmp_path, "empty.log", []))
    assert rc == 2
    assert data["rounds"] == 0


# --- soak.sh on this Mac, every guest command stubbed ---------------------------------------------

SYMLINKS = {
    "bash": "/bin/bash",
    "sh": "/bin/sh",
    "perl": "/usr/bin/perl",
    "date": "/bin/date",
    "awk": "/usr/bin/awk",
    "grep": "/usr/bin/grep",
    "sed": "/usr/bin/sed",
    "cat": "/bin/cat",
    "ls": "/bin/ls",
    "mkdir": "/bin/mkdir",
    "cp": "/bin/cp",
    "rm": "/bin/rm",
    "mv": "/bin/mv",
    "chmod": "/bin/chmod",
    "tr": "/usr/bin/tr",
    "cut": "/usr/bin/cut",
    "head": "/usr/bin/head",
    "tail": "/usr/bin/tail",
    "sort": "/usr/bin/sort",
    "wc": "/usr/bin/wc",
    "comm": "/usr/bin/comm",
    "basename": "/usr/bin/basename",
    "uname": "/usr/bin/uname",
    "stat": "/usr/bin/stat",
    "find": "/usr/bin/find",
}

# the guest commands, replaced by stubs; the real ones must be unreachable
STUBBED = [
    "open",
    "launchctl",
    "osascript",
    "pkill",
    "pgrep",
    "top",
    "ioreg",
    "afplay",
    "shutdown",
    "sync",
    "vm_stat",
    "footprint",
    "sysctl",
    "netstat",
    "ps",
    "sleep",
]

REAL_DANGEROUS = {
    "open": "/usr/bin/open",
    "osascript": "/usr/bin/osascript",
    "launchctl": "/bin/launchctl",
    "pkill": "/usr/bin/pkill",
    "shutdown": "/sbin/shutdown",
}

STUB_BODIES = {
    "open": """
echo "open $*" >> "$STUB_LOG"
case "$*" in
*Chess*) [ -f "$STUB_DIR/hang" ] && exec /bin/sleep "${STUB_HANG_S:-6}" ;;
esac
exit 0
""",
    "launchctl": """
echo "launchctl $*" >> "$STUB_LOG"
if [ "${1:-}" = asuser ]; then shift 2; fi
if [ "${1:-}" = sudo ]; then shift 3; fi
if [ $# -gt 0 ]; then exec "$@"; fi
exit 0
""",
    "osascript": """
echo "osascript $*" >> "$STUB_LOG"
echo "8 moves in 0.0 s"
exit 0
""",
    "netstat": """
echo "netstat $*" >> "$STUB_LOG"
[ -f "$STUB_DIR/no-proxy" ] && exit 0
echo "tcp4  0  0  192.168.77.20.49712  192.168.77.1.8118  ESTABLISHED"
echo "tcp4  0  0  192.168.77.20.49713  192.168.77.1.8118  TIME_WAIT"
""",
    "pkill": """
echo "pkill $*" >> "$STUB_LOG"
exit 0
""",
    "pgrep": """
echo "pgrep $*" >> "$STUB_LOG"
case "$*" in
*WindowServer*) echo 424 ;;
*WebKit*) echo 425 ;;
*) echo 431 ;;
esac
exit 0
""",
    "top": """
echo "top $*" >> "$STUB_LOG"
cat "$STUB_DIR/top.txt"
""",
    "ioreg": """
echo "ioreg $*" >> "$STUB_LOG"
case "$*" in
*DtvV3D*) cat "$STUB_DIR/ioreg-v3d.txt" ;;
*DtvFan*) cat "$STUB_DIR/ioreg-fan.txt" ;;
*) echo "ioreg: no such entry" ;;
esac
""",
    "afplay": """
echo "afplay $*" >> "$STUB_LOG"
exit "${STUB_AFPLAY_RC:-0}"
""",
    "shutdown": """
echo "shutdown $*" >> "$STUB_LOG"
touch "$STUB_DIR/CALLED-shutdown"
exit 0
""",
    "sync": """
echo "sync $*" >> "$STUB_LOG"
exit 0
""",
    "vm_stat": """
echo "vm_stat $*" >> "$STUB_LOG"
cat "$STUB_DIR/vmstat.txt"
""",
    "footprint": """
echo "footprint $*" >> "$STUB_LOG"
if [ -f "$STUB_DIR/fp-fail" ]; then exit 1; fi
cat "$STUB_DIR/footprint.txt"
""",
    "sysctl": """
echo "sysctl $*" >> "$STUB_LOG"
case "$*" in
*swapusage*) cat "$STUB_DIR/sysctl-swapusage.txt" ;;
*loadavg*) cat "$STUB_DIR/sysctl-loadavg.txt" ;;
*pagesize*) cat "$STUB_DIR/sysctl-pagesize.txt" ;;
*) echo "sysctl: unknown" ;;
esac
""",
    "ps": """
echo "ps $*" >> "$STUB_LOG"
case "$*" in
*"-o rss="*)
  case "$*" in
  *424*) echo "  524288" ;;
  *425*) echo "  262144" ;;
  *) echo "  104857" ;;
  esac
  ;;
*"-axo pid="*) printf '1\\n2\\n3\\n' ;;
*"-axo rss="*)
  printf '524288 WindowServer\\n262144 Safari\\n131072 Chess\\n'
  printf '65536 Calculator\\n32768 TextEdit\\n'
  ;;
*) echo "ps: unknown" ;;
esac
""",
    "sleep": """
exit 0
""",
}

DMODE_BODY = """
echo "dmode $*" >> "$STUB_LOG"
state="$STUB_DIR/dmode-state"
cur=$(cat "$state" 2>/dev/null || echo "1920x1080")
if [ $# -ge 2 ]; then
  echo "$1x$2" > "$state"
  printf 'switch: begin 0 configure 0 complete 0\\n'
  printf 'after %sx%s pixels %sx%s 60.0 Hz id 2 flags 0x0 usable 1\\n' "$1" "$2" "$1" "$2"
  exit 0
fi
printf 'now %s pixels %s 60.0 Hz id 1 flags 0x0 usable 1\\n' "$cur" "$cur"
printf '6 modes\\n'
printf ' mode %s pixels %s 60.0 Hz id 1 flags 0x0 usable 1\\n' "$cur" "$cur"
printf ' mode 1280x720 pixels 1280x720 60.0 Hz id 2 flags 0x0 usable 1\\n'
printf ' mode 640x480 pixels 640x480 60.0 Hz id 3 flags 0x0 usable 1\\n'
"""

STUB_FILES = {
    "title.txt": "Soak Site\n",
    "ioreg-v3d.txt": (
        "+-o DtvV3D  <class DtvV3D, id 0x100000123, registered, matched, active>\n"
        "  {\n"
        '    "DtvGpuHandles" = 100\n'
        '    "DtvGpuBytes" = 104857600\n'
        '    "DtvGpuJobs" = 5000\n'
        '    "DtvGpuTimeouts" = 0\n'
        '    "DtvGpuViolations" = 0\n'
        '    "DtvGpuResets" = 0\n'
        '    "DtvGpuRefused" = 0\n'
        '    "DtvGpuClients" = "WindowServer:424:7:52428800,com.apple.WebKit.GPU:425:3:52428800"\n'
        "  }\n"
    ),
    "ioreg-fan.txt": (
        "+-o DtvFan  <class DtvFan, id 0x100000124, registered, matched, active>\n"
        "  {\n"
        '    "temperature-millicelsius" = 62500\n'
        '    "fan-duty" = 128\n'
        "  }\n"
    ),
    "vmstat.txt": (
        "Mach Virtual Memory Statistics: (page size of 16384 bytes)\n"
        "Pages free:                                 100000.\n"
        "Pages active:                               200000.\n"
        "Pages inactive:                             150000.\n"
        "Pages speculative:                           10000.\n"
        "Pages throttled:                                 0.\n"
        "Pages wired down:                           300000.\n"
        "Pages purgeable:                              5000.\n"
        "Pages occupied by compressor:               50000.\n"
    ),
    "sysctl-swapusage.txt": "total = 1024.00M  used = 128.50M  free = 895.50M  (encrypted)\n",
    "sysctl-loadavg.txt": "{ 1.23 1.10 0.99 }\n",
    "sysctl-pagesize.txt": "16384\n",
    "top.txt": "PID COMMAND MEM\n424 WindowServer 256M\n",
    "footprint.txt": (
        "Process summary for pid 424:\n  Dirty: 512M\n  Clean: 128M\nfootprint total: 512M\n"
    ),
}

SITES = ["http://site-a.example/", "http://site-b.example/", "http://site-c.example/"]


def write_executable(path: Path, body: str) -> None:
    path.write_text("#!/bin/bash\n" + body)
    path.chmod(0o755)


def make_world(tmp_path: Path) -> dict:
    """The stub directory, the symlink directory, the kit and the guest scratch dirs."""
    stub = tmp_path / "stubs"
    sym = tmp_path / "sym"
    stub.mkdir()
    sym.mkdir()
    for name, body in STUB_BODIES.items():
        write_executable(stub / name, body)
    for name, target in SYMLINKS.items():
        assert Path(target).exists(), f"missing host tool {target}"
        (sym / name).symlink_to(target)
    for name, content in STUB_FILES.items():
        (stub / name).write_text(content)

    kit = tmp_path / "kit"
    kit.mkdir()
    shutil.copy(SOAK_DIR / "dtv-move.js", kit / "dtv-move.js")
    for page in ("webgl.html", "benchr.html", "cssbench.html"):
        shutil.copy(SOAK_DIR / page, kit / page)
    (kit / "tone.wav").write_bytes(b"RIFF\x24\x00\x00\x00WAVEfmt ")  # a dummy sound file
    write_executable(kit / "dmode", DMODE_BODY)

    grapher = tmp_path / "grapher"
    grapher.mkdir()
    (grapher / "a.gcx").write_text("grapher doc a")
    (grapher / "b.gcx").write_text("grapher doc b")
    for d in ("ips1", "ips2", "library"):
        (tmp_path / d).mkdir()
    (tmp_path / "sites.txt").write_text("# the sites of the night\n" + "\n".join(SITES) + "\n")

    # the real dangerous tools must be unreachable: not in sym, stubbed in stub, never exec'd
    for name, real in REAL_DANGEROUS.items():
        assert not (sym / name).exists(), f"real {name} reachable through sym"
        stub_text = (stub / name).read_text()
        assert real not in stub_text, f"stub {name} references the real {real}"
    return {"stub": stub, "sym": sym, "kit": kit, "grapher": grapher}


def make_env(tmp_path: Path, world: dict, **overrides: str) -> dict:
    env = {
        "PATH": f"{world['stub']}:{world['sym']}",
        "HOME": str(tmp_path),
        "LANG": "C",
        "STUB_DIR": str(world["stub"]),
        "STUB_LOG": str(tmp_path / "stub.log"),
        "SOAK_TEST": "1",
        "SOAK_USER": "501",
        "SOAK_SLEEP": str(world["stub"] / "sleep"),
        "SOAK_TMP": str(tmp_path / "guest"),
        "KIT": str(world["kit"]),
        "WEB_DIR": str(tmp_path / "web"),
        "LOG_DIR": str(tmp_path / "guest" / "soak"),
        "LIMIT_PL": str(SOAK_DIR / "limit.pl"),
        "SRV_PL": str(SOAK_DIR / "srv.pl"),
        "SRV_PORT": "0",
        "MOVE_JS": str(world["kit"] / "dtv-move.js"),
        "DMODE": str(world["kit"] / "dmode"),
        "GRAPHER_DIR": str(world["grapher"]),
        "IPS_DIR1": str(tmp_path / "ips1"),
        "IPS_DIR2": str(tmp_path / "ips2"),
        "SAFARI_LIB": str(tmp_path / "library"),
        "SITES": str(tmp_path / "sites.txt"),
        "SOUND_FILE": str(world["kit"] / "tone.wav"),
        "GUEST_MARKER": str(tmp_path / "no-such-marker"),
        "DUR": "100000",
        "ROUNDS": "4",
        "HALT": "0",
        "MODES": "1",
        "SOUND": "1",
        "CONSOLE": "0",
        "APPS_WAIT": "0",
        "GRAPHER_WAIT": "0",
        "WEBGL_LIMIT": "0",
        "PAGE2_LIMIT": "0",
        "SITE_WAIT": "1",
        "MODE_WAIT": "0",
        "MOVE_WAIT": "0",
        "REST": "0",
        "STEP_APPS": "10",
        "STEP_GRAPHER": "10",
        "STEP_WEBGL": "10",
        "STEP_PAGE2": "10",
        "STEP_SITES": "10",
        "STEP_SOUND": "10",
        "STEP_MODES": "10",
        "STEP_MOVE": "10",
        "STEP_CLOSE": "10",
        "FP_LIMIT": "5",
        "TOP_LIMIT": "5",
        "IOREG_LIMIT": "5",
    }
    env.update(overrides)
    return env


def run_script(script: Path, env: dict, timeout: int = 90) -> tuple[int, str, str]:
    proc = subprocess.Popen(
        ["/bin/bash", str(script)],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
    )
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        out, err = proc.communicate()
        raise AssertionError(f"{script.name} did not finish in {timeout}s\n{out}\n{err}") from None
    return proc.returncode, out, err


def read_log(tmp_path: Path) -> str:
    logs = sorted((tmp_path / "guest" / "soak").glob("soak-*.log"))
    assert logs, "soak.sh wrote no log"
    return logs[-1].read_text()


def read_stub_log(tmp_path: Path) -> list[str]:
    path = tmp_path / "stub.log"
    return path.read_text().splitlines() if path.exists() else []


def interesting(records: list[str]) -> list[str]:
    out = []
    for rec in records:
        if rec.startswith("launchctl "):
            continue  # the as() wrapper; the inner command records itself
        if rec.startswith(("open ", "afplay ", "dmode", "pkill -x")) or "dtv-move.js" in rec:
            out.append(rec.rstrip())
    return out


def measure_dict(log: str, r: int) -> dict:
    for line in log.splitlines():
        if f"soak: m r={r} " in line:
            body = line.split("soak: m ", 1)[1]
            return dict(tok.split("=", 1) for tok in body.split())
    raise AssertionError(f"no measure line for round {r}")


def test_soak_sh_stubbed_run_proves_order_and_measures(tmp_path: Path) -> None:
    world = make_world(tmp_path)
    env = make_env(tmp_path, world)
    rc, out, err = run_script(SOAK_SH, env)
    assert rc == 0, f"stdout:\n{out}\nstderr:\n{err}"

    log = read_log(tmp_path)
    assert "soak: begins" in log
    assert log.count("soak: move begins") == 4
    assert log.count("soak: move ends") == 4
    assert log.index("soak: move begins") < log.index("soak: move ends")
    assert "soak: r4 mode-back=yes" in log
    assert "soak: ends after 4 rounds" in log
    assert "site-fail" not in log  # the stub has a connection to the proxy: every site shows

    # the measure lines: all 24 keys, and the values the stubs give
    for r in range(1, 5):
        m = measure_dict(log, r)
        assert set(m) == MEASURE_KEYS
    m1 = measure_dict(log, 1)
    expected = {
        "up": "6",
        "ws": "424",
        "ws_mb": "512",
        "ws_fp": "512",
        "wk_mb": "256",
        "kern_mb": "4687",
        "zone_mb": "na",
        "free_mb": "1562",
        "comp_mb": "781",
        "swap_mb": "128",
        "load": "1.23",
        "temp": "62.5",
        "ips": "0",
        "procs": "3",
        "gpu_h": "100",
        "gpu_mb": "100",
        "gpu_jobs": "5000",
        "gpu_timeouts": "0",
        "gpu_vios": "0",
        "gpu_resets": "0",
        "gpu_refused": "0",
        "ws_h": "7",
    }
    for key, val in expected.items():
        assert m1[key] == val, f"{key}: want {val}, got {m1[key]}"
    assert "soak: p WindowServer=512" in log

    # the order of the steps, from the stub records
    kit = world["kit"]
    grapher = world["grapher"]
    expected_records = []
    for r in range(1, 5):
        doc = "a.gcx" if r % 2 == 1 else "b.gcx"
        i1 = (2 * (r - 1)) % len(SITES)
        i2 = (2 * (r - 1) + 1) % len(SITES)
        expected_records += [
            "open -a Calculator --args -ApplePersistenceIgnoreState YES",
            "open -a TextEdit --args -ApplePersistenceIgnoreState YES",
            "open -a System Settings --args -ApplePersistenceIgnoreState YES",
            "open -a Activity Monitor --args -ApplePersistenceIgnoreState YES",
            "open -a Photos --args -ApplePersistenceIgnoreState YES",
            "open -a Chess --args -ApplePersistenceIgnoreState YES",
            f"open -a Grapher {grapher}/{doc}",
            "pkill -x Grapher",  # s_grapher quits Grapher at the end of its step
            f"open -a Safari http://127.0.0.1:0/webgl.html?v=2&anim=30&r={r}",
            f"open -a Safari http://127.0.0.1:0/benchr.html?r={r}",
            f"open -a Safari {SITES[i1]}",
            f"open -a Safari {SITES[i2]}",
            f"afplay -t 12 {kit}/tone.wav",
        ]
        if r % 4 == 0:
            expected_records += ["dmode", "dmode 1280 720", "dmode 1920 1080", "dmode"]
        expected_records += [
            f"osascript -l JavaScript {kit}/dtv-move.js 0",
            "pkill -x Calculator",
            "pkill -x TextEdit",
            "pkill -x System Settings",
            "pkill -x Activity Monitor",
            "pkill -x Photos",
            "pkill -x Chess",
            "pkill -x Safari",
            "pkill -x Grapher",
        ]
    assert interesting(read_stub_log(tmp_path)) == expected_records
    assert not (world["stub"] / "CALLED-shutdown").exists()  # HALT=0

    # the measure line parses in soakread: 4 rounds is too few to judge (exit 2), nothing else
    log_path = sorted((tmp_path / "guest" / "soak").glob("soak-*.log"))[-1]
    rc2, data = run_soakread(log_path)
    assert rc2 == 2
    assert data["rounds"] == 4
    assert data["measures"]["ws_fp"]["first"] == 512
    assert data["measures"]["gpu_h"]["first"] == 100
    assert data["windowserver"]["changed"] is False
    assert data["step_timeouts"] == []
    assert data["moves"] == 4


def test_soak_sh_new_report_is_logged_and_the_run_goes_on(tmp_path: Path) -> None:
    """A crash report that appears during the run: one line, counted, and the next round runs.

    On the Pi (m27-hw-119) the line went into the count itself: the arithmetic error that
    followed ended the run at round 1.
    """
    world = make_world(tmp_path)
    ips = tmp_path / "ips1"
    afplay = next(p for p in tmp_path.rglob("afplay") if p.is_file())
    write_report = (
        f'name=zeta; [ -e "{ips}/zeta.ips" ] && name=alpha-1\n'
        f'[ -e "{ips}/alpha-1.ips" ] && name=alpha-2\n'
        f': > "{ips}/$name.ips"\n'
    )
    afplay.write_text(afplay.read_text().replace("exit ", write_report + "exit ", 1))
    env = make_env(tmp_path, world, ROUNDS="3")
    rc, out, err = run_script(SOAK_SH, env)
    assert rc == 0, f"stdout:\n{out}\nstderr:\n{err}"
    assert "syntax error" not in err
    log = read_log(tmp_path)
    assert [measure_dict(log, r)["ips"] for r in (1, 2, 3)] == ["1", "2", "3"]
    reports = [line for line in log.splitlines() if line.startswith("soak: report ")]
    assert reports == [f"soak: report {n}.ips" for n in ("zeta", "alpha-1", "alpha-2")]
    assert "soak: ends after 3 rounds" in log


def test_soak_sh_hanging_stub_is_killed_and_the_round_goes_on(tmp_path: Path) -> None:
    world = make_world(tmp_path)
    (world["stub"] / "hang").write_text("hang the Chess open\n")
    env = make_env(tmp_path, world, ROUNDS="1", STEP_APPS="3", STUB_HANG_S="6")
    rc, out, err = run_script(SOAK_SH, env, timeout=60)
    assert rc == 0, f"stdout:\n{out}\nstderr:\n{err}"
    log = read_log(tmp_path)
    assert "soak: step-timeout apps" in log  # the bound killed the hanging open
    m = measure_dict(log, 1)
    assert m["up"] == "na"  # the apps step died before counting
    records = read_stub_log(tmp_path)
    assert any(rec.startswith("open -a Chess") for rec in records)
    assert any(rec.startswith("open -a Grapher") for rec in records)  # the round went on
    assert records.index(next(r for r in records if r.startswith("open -a Chess"))) < records.index(
        next(r for r in records if r.startswith("open -a Grapher"))
    )


def test_mutation_step_bound_is_caught(tmp_path: Path) -> None:
    """With the bound removed from step(), the hanging stub is never killed: no step-timeout."""
    world = make_world(tmp_path)
    (world["stub"] / "hang").write_text("hang the Chess open\n")
    mutated = tmp_path / "soak-mutated.sh"
    text = SOAK_SH.read_text()
    bound = '\tlim "$t" "$BASH_BIN" "$SELF" --step "$name" "$@"'
    assert bound in text
    mutated.write_text(text.replace(bound, '\t"$BASH_BIN" "$SELF" --step "$name" "$@"'))
    mutated.chmod(0o755)
    env = make_env(tmp_path, world, ROUNDS="1", STEP_APPS="3", STUB_HANG_S="6")
    rc, out, err = run_script(mutated, env, timeout=60)
    assert rc == 0, f"stdout:\n{out}\nstderr:\n{err}"
    log = read_log(tmp_path)
    assert "soak: step-timeout" not in log  # without the bound nothing kills and logs the hang
    assert measure_dict(log, 1)["up"] == "6"  # the step ran to its end instead


def test_soak_sh_halt_reaches_the_shutdown_stub(tmp_path: Path) -> None:
    world = make_world(tmp_path)
    (world["stub"] / "fp-fail").write_text("footprint refused\n")  # exercise the top fallback
    env = make_env(tmp_path, world, ROUNDS="1", HALT="1")
    rc, out, err = run_script(SOAK_SH, env, timeout=60)
    assert rc == 0, f"stdout:\n{out}\nstderr:\n{err}"
    records = read_stub_log(tmp_path)
    assert any(rec.startswith("shutdown -h now") for rec in records)
    assert any(rec.startswith("sync") for rec in records)
    log = read_log(tmp_path)
    assert measure_dict(log, 1)["ws_fp"] == "256"  # footprint refused: top's MEM column


def test_soak_sh_refuses_off_the_guest(tmp_path: Path) -> None:
    world = make_world(tmp_path)
    env = make_env(tmp_path, world)
    del env["SOAK_TEST"]  # no lift: the rail must refuse on this Mac (no guest marker)
    rc, out, err = run_script(SOAK_SH, env, timeout=30)
    assert rc == 1
    assert "refusing" in err
    assert read_stub_log(tmp_path) == []  # nothing ran
    assert not (tmp_path / "guest").exists()


def test_soak_start_refuses_off_the_guest(tmp_path: Path) -> None:
    world = make_world(tmp_path)
    env = make_env(tmp_path, world)
    del env["SOAK_TEST"]
    rc, out, err = run_script(SOAK_START_SH, env, timeout=30)
    assert rc == 1
    assert "refusing" in err
    assert not (tmp_path / "guest").exists()
    assert read_stub_log(tmp_path) == []
