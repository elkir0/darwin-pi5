#!/usr/bin/env python3
"""soakread.py — read a soak log (tools/bench/soak/soak.sh) and judge the run.

Usage: soakread.py [--json] LOG

The log is either a file taken from the Pi ($LOG_DIR/soak-YYYYmmdd-HHMMSS.log) or the bench's
console log, whose lines carry a time prefix and a "gNNN: " prefix and may contain damaged or
interleaved lines. Every marker is searched anywhere in the line, and a measure line is parsed
token by token, so a kernel message interleaved into a line costs at most the tokens it touches.

Printed: rounds, seconds held, whether the WindowServer pid changed, the rounds with
applications not up, the crash reports, the step timeouts, the site failures (apart: a dead
bench network explains them, they are not faults), the GPU faults, and for each numeric measure
first / median of the first quarter / median of the last quarter / slope per hour / verdict.

Statistics exclude the first WARMUP_ROUNDS rounds (warm-up). The slope is the Theil-Sen
estimator (median of all pairwise slopes) per hour over the remaining rounds. A key verdicts
"grows" when its slope per hour exceeds its threshold in GROWTH_PER_HOUR (table below) AND the
rise from the first to the last quarter exceeds twice the median absolute deviation; "falls" is
the mirror image; otherwise "flat" ("na" when there are too few samples). Keys outside the
table are reported but can only verdict "flat".

Faults (exit 1): the WindowServer pid changed, new crash reports (ips > 0 or "soak: report"
lines; an ExcUserFault_ report, of a program that goes on, is shown and is no fault), step
timeouts, a GPU fault counter that moved during the run (gpu_timeouts, gpu_vios, gpu_resets,
gpu_refused: last minus first round), a display mode not restored ("soak: mode-back=no"), or
an application not up (up < 6 or "soak: app-down" lines). Site failures are reported apart and
never fault.

Exit code: 0 when nothing grows and no fault, 1 otherwise, 2 when the log has fewer than
MIN_ROUNDS rounds (too few to judge).
"""

from __future__ import annotations

import json
import re
import statistics
import sys
from pathlib import Path

WARMUP_ROUNDS = 3
MIN_ROUNDS = 6
MIN_MEASURE_KEYS = 8  # a measure line with fewer known keys is a damaged fragment

# slope-per-hour threshold above which a key verdicts "grows" (with the rise condition)
GROWTH_PER_HOUR = {
    "ws_mb": 15.0,
    "ws_fp": 15.0,
    "ws_h": 50.0,
    "kern_mb": 20.0,
    "zone_mb": 20.0,
    "comp_mb": 20.0,
    "swap_mb": 50.0,
    "gpu_h": 50.0,
    "gpu_mb": 20.0,
    "procs": 5.0,
}

# the keys of the "soak: m " line, in order; r, t and ws are axes, not drift measures
KNOWN_KEYS = (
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
)
AXES = frozenset({"r", "t", "ws"})
GPU_FAULT_KEYS = ("gpu_timeouts", "gpu_vios", "gpu_resets", "gpu_refused")

RE_MEASURE = re.compile(r"soak: m (.*)$")
RE_STEP_TIMEOUT = re.compile(r"soak: step-timeout (\S+)")
RE_SITE_FAIL = re.compile(r"soak: r\d+ site-fail (\S+)")
RE_SITE_OK = re.compile(r"soak: r\d+ site-ok (\S+)")
RE_REPORT = re.compile(r"soak: report (.+?)\s*$")
RE_APP_DOWN = re.compile(r"soak: r\d+ app-down (.+?)\s*$")
RE_MODE_BACK_NO = re.compile(r"soak: r\d+ mode-back=no")
RE_MOVE_BEGINS = re.compile(r"soak: move begins")
RE_ENDS = re.compile(r"soak: ends after (\d+) rounds, (\d+) s")
RE_TOKEN = re.compile(r"^([a-z][a-z0-9_]*)=(.*)$")


def parse_number(text: str) -> float | None:
    """A measure value as a float, or None for na / damaged tokens."""
    text = text.strip()
    if not text or text == "na":
        return None
    try:
        return float(text)
    except ValueError:
        return None


def parse_measure(body: str) -> dict | None:
    """One "soak: m " body into {"r", "t", "m"}; None when the line is a damaged fragment."""
    measures: dict[str, float | None] = {}
    for tok in body.split():
        m = RE_TOKEN.match(tok)
        if not m:
            continue
        key, val = m.group(1), m.group(2)
        if key not in KNOWN_KEYS:
            continue
        measures[key] = parse_number(val)
    r = measures.get("r")
    t = measures.get("t")
    if r is None or t is None or len(measures) < MIN_MEASURE_KEYS:
        return None
    return {"r": r, "t": t, "m": measures}


def parse_log(text: str) -> dict:
    """All markers of a log; tolerant of prefixes, damage and interleaved lines."""
    parsed = {
        "rounds": [],
        "step_timeouts": [],
        "site_failures": [],
        "site_ok": [],
        "reports": [],
        "app_down": [],
        "mode_back_no": 0,
        "moves": 0,
        "ends": None,
    }
    for raw in text.splitlines():
        line = raw.rstrip("\r")
        m = RE_MEASURE.search(line)
        if m:
            rec = parse_measure(m.group(1))
            if rec is not None:
                rounds = parsed["rounds"]
                # a line written twice (stdout and the console) is not two rounds
                if rounds and (rec["r"], rec["t"]) == (rounds[-1]["r"], rounds[-1]["t"]):
                    continue
                rounds.append(rec)
        m = RE_STEP_TIMEOUT.search(line)
        if m:
            parsed["step_timeouts"].append(m.group(1))
        m = RE_SITE_FAIL.search(line)
        if m:
            parsed["site_failures"].append(m.group(1))
        m = RE_SITE_OK.search(line)
        if m:
            parsed["site_ok"].append(m.group(1))
        m = RE_REPORT.search(line)
        if m:
            parsed["reports"].append(m.group(1))
        m = RE_APP_DOWN.search(line)
        if m:
            parsed["app_down"].append(m.group(1))
        if RE_MODE_BACK_NO.search(line):
            parsed["mode_back_no"] += 1
        if RE_MOVE_BEGINS.search(line):
            parsed["moves"] += 1
        m = RE_ENDS.search(line)
        if m:
            parsed["ends"] = {"rounds": int(m.group(1)), "seconds": int(m.group(2))}
    return parsed


def theil_sen_per_hour(samples: list[tuple[float, float]]) -> float | None:
    """Median of all pairwise slopes (v per t) scaled to per hour; None when no pair advances."""
    slopes = []
    for i, (ti, vi) in enumerate(samples):
        for tj, vj in samples[i + 1 :]:
            if tj > ti:
                slopes.append((vj - vi) / (tj - ti) * 3600.0)
    if not slopes:
        return None
    return statistics.median(slopes)


def key_stats(key: str, samples: list[tuple[float, float]]) -> dict:
    """first / quarter medians / Theil-Sen slope per hour / MAD / rise / verdict for one key."""
    out = {
        "key": key,
        "n": len(samples),
        "first": None,
        "q1": None,
        "q4": None,
        "slope_per_hour": None,
        "mad": None,
        "rise": None,
        "verdict": "na",
    }
    if not samples:
        return out
    values = [v for _, v in samples]
    out["first"] = values[0]
    if len(samples) < 4:
        return out
    q = max(1, len(samples) // 4)
    q1 = statistics.median(values[:q])
    q4 = statistics.median(values[-q:])
    med = statistics.median(values)
    mad = statistics.median([abs(v - med) for v in values])
    slope = theil_sen_per_hour(samples)
    rise = q4 - q1
    out.update(q1=q1, q4=q4, mad=mad, rise=rise, slope_per_hour=slope)
    verdict = "flat"
    threshold = GROWTH_PER_HOUR.get(key)
    if slope is not None and threshold is not None:
        if slope > threshold and rise > 2 * mad:
            verdict = "grows"
        elif slope < -threshold and rise < -2 * mad:
            verdict = "falls"
    out["verdict"] = verdict
    return out


def analyze(parsed: dict) -> dict:
    """Turn the parsed log into the full result, faults and exit code included."""
    rounds = parsed["rounds"]
    post = rounds[WARMUP_ROUNDS:]
    measures = {}
    for key in KNOWN_KEYS:
        if key in AXES:
            continue
        samples = [(rec["t"], rec["m"][key]) for rec in post if rec["m"].get(key) is not None]
        measures[key] = key_stats(key, samples)

    ws_vals = [rec["m"]["ws"] for rec in rounds if rec["m"].get("ws") is not None]
    ws_changed = len(set(ws_vals)) > 1
    ips_vals = [rec["m"]["ips"] for rec in rounds if rec["m"].get("ips") is not None]
    ips_max = max(ips_vals) if ips_vals else 0.0
    gpu_deltas = {}
    for key in GPU_FAULT_KEYS:
        vals = [rec["m"][key] for rec in rounds if rec["m"].get(key) is not None]
        gpu_deltas[key] = (vals[-1] - vals[0]) if len(vals) >= 2 else 0.0
    jobs_vals = [rec["m"]["gpu_jobs"] for rec in rounds if rec["m"].get("gpu_jobs") is not None]
    jobs_delta = (jobs_vals[-1] - jobs_vals[0]) if len(jobs_vals) >= 2 else 0.0
    app_down_rounds = [
        rec["r"] for rec in rounds if rec["m"].get("up") is not None and rec["m"]["up"] < 6
    ]

    faults = []
    if ws_changed:
        faults.append("windowserver-changed")
    # A program that goes on after it reported a fault of its own leaves an ExcUserFault_ report:
    # shown, not a crash. ips counts them too, so it speaks for itself only when no name was read.
    names = list(dict.fromkeys(parsed["reports"]))
    crashes = [name for name in names if not name.startswith("ExcUserFault_")]
    if crashes or ips_max > len(names) - len(crashes):
        faults.append("crash-reports")
    if parsed["step_timeouts"]:
        faults.append("step-timeouts")
    if any(d > 0 for d in gpu_deltas.values()):
        faults.append("gpu-faults")
    if parsed["mode_back_no"] > 0:
        faults.append("mode-not-restored")
    if app_down_rounds or parsed["app_down"]:
        faults.append("applications-not-up")
    grows = [k for k, s in measures.items() if s["verdict"] == "grows"]

    n_rounds = len(rounds)
    if n_rounds < MIN_ROUNDS:
        exit_code = 2
    elif faults or grows:
        exit_code = 1
    else:
        exit_code = 0

    last_t = rounds[-1]["t"] if rounds else None
    seconds_held = parsed["ends"]["seconds"] if parsed["ends"] else last_t
    return {
        "rounds": n_rounds,
        "r_first": rounds[0]["r"] if rounds else None,
        "r_last": rounds[-1]["r"] if rounds else None,
        "seconds_held": seconds_held,
        "ends": parsed["ends"],
        "windowserver": {
            "pids": sorted(set(ws_vals)),
            "changed": ws_changed,
            "first": ws_vals[0] if ws_vals else None,
            "last": ws_vals[-1] if ws_vals else None,
        },
        "applications_not_up": {"rounds": app_down_rounds, "names": parsed["app_down"]},
        "crash_reports": {"ips_max": ips_max, "names": names},
        "step_timeouts": parsed["step_timeouts"],
        "site_failures": parsed["site_failures"],
        "site_ok": parsed["site_ok"],
        "gpu_faults": {"deltas": gpu_deltas, "jobs_delta": jobs_delta},
        "mode_back_no": parsed["mode_back_no"],
        "moves": parsed["moves"],
        "measures": measures,
        "faults": faults,
        "grows": grows,
        "exit": exit_code,
    }


def fmt(v: float | None, slope: bool = False) -> str:
    """A number for the text report: integer when integral, signed for slopes."""
    if v is None:
        return "na"
    if slope:
        return f"{v:+.1f}"
    if float(v).is_integer():
        return str(int(v))
    return f"{v:.2f}"


def render_text(result: dict, log: str) -> str:
    """The human-readable report."""
    lines = [f"log: {log}"]
    r_first, r_last = result["r_first"], result["r_last"]
    lines.append(
        f"rounds: {result['rounds']} (r {fmt(r_first)}..{fmt(r_last)}), "
        f"seconds held: {fmt(result['seconds_held'])}"
    )
    ws = result["windowserver"]
    if ws["changed"]:
        lines.append(f"WindowServer: CHANGED {fmt(ws['first'])} -> {fmt(ws['last'])}")
    elif ws["pids"]:
        lines.append(f"WindowServer: {fmt(ws['first'])} (stable)")
    else:
        lines.append("WindowServer: unknown (no pid in the log)")
    app = result["applications_not_up"]
    if app["rounds"] or app["names"]:
        lines.append(f"applications not up: rounds {app['rounds']}, names {app['names'] or '-'}")
    else:
        lines.append("applications not up: none")
    cr = result["crash_reports"]
    lines.append(
        f"crash reports: {fmt(cr['ips_max'])} new"
        + (f" ({', '.join(cr['names'])})" if cr["names"] else "")
    )
    st = result["step_timeouts"]
    lines.append(f"step timeouts: {len(st)}" + (f" ({', '.join(st)})" if st else ""))
    sf = result["site_failures"]
    lines.append(
        f"site failures: {len(sf)} (apart, not faults)" + (f" ({', '.join(sf)})" if sf else "")
    )
    gpu = result["gpu_faults"]
    deltas = {k: v for k, v in gpu["deltas"].items() if v}
    if deltas:
        lines.append(f"GPU faults: {deltas} (jobs {fmt(gpu['jobs_delta'])})")
    else:
        lines.append(f"GPU faults: none (jobs {fmt(gpu['jobs_delta'])})")
    lines.append(f"mode not restored: {result['mode_back_no']}, window moves: {result['moves']}")
    lines.append(f"measures (statistics after {WARMUP_ROUNDS} warm-up rounds):")
    lines.append(f"{'key':10} {'first':>8} {'q1-med':>8} {'q4-med':>8} {'slope/h':>9}  verdict")
    for key, s in result["measures"].items():
        lines.append(
            f"{key:10} {fmt(s['first']):>8} {fmt(s['q1']):>8} {fmt(s['q4']):>8} "
            f"{fmt(s['slope_per_hour'], slope=True):>9}  {s['verdict']}"
        )
    if result["exit"] == 2:
        lines.append(f"result: TOO FEW ROUNDS ({result['rounds']} < {MIN_ROUNDS})")
    elif result["exit"] == 1:
        why = []
        if result["grows"]:
            why.append("grows: " + ", ".join(result["grows"]))
        if result["faults"]:
            why.append("faults: " + ", ".join(result["faults"]))
        lines.append("result: BAD (" + "; ".join(why) + ")")
    else:
        lines.append("result: OK (nothing grows, no fault)")
    lines.append(f"exit: {result['exit']}")
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    args = list(argv[1:])
    as_json = "--json" in args
    if as_json:
        args.remove("--json")
    if len(args) != 1:
        print("usage: soakread.py [--json] LOG", file=sys.stderr)
        return 2
    path = Path(args[0])
    try:
        text = path.read_bytes().decode("utf-8", "replace")
    except OSError as exc:
        print(f"soakread: cannot read {path}: {exc}", file=sys.stderr)
        return 2
    result = analyze(parse_log(text))
    if as_json:
        result["log"] = str(path)
        print(json.dumps(result, indent=2))
    else:
        print(render_text(result, str(path)))
    return int(result["exit"])


if __name__ == "__main__":
    sys.exit(main(sys.argv))
