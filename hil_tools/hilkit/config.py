"""Bench configuration, log paths and the shared event journal.

Everything that identifies the bench (addresses, API password, device names)
comes from ``hil_tools/hil.env``, which is gitignored. No tool may hardcode it.
"""

from __future__ import annotations

import json
import os
import time
from pathlib import Path

HIL_DIR = Path(__file__).resolve().parent.parent
REPO_DIR = HIL_DIR.parent
LOG_DIR = REPO_DIR / "logs"
EVENTS_FILE = LOG_DIR / "events.jsonl"
# Log of the UART capture in progress (hil-power tails it for a clean shutdown).
LIVE_POINTER = LOG_DIR / "uart_live"


class HilError(Exception):
    """A bench condition the operator must see (bad identity, missing file...)."""


def load_config() -> dict[str, str]:
    """Parse hil.env into a dict; ``~`` is expanded in values."""
    path = Path(os.environ.get("HIL_ENV", HIL_DIR / "hil.env")).expanduser()
    if not path.is_file():
        raise HilError(f"missing {path}: copy hil.env.example to hil.env and fill it in")
    cfg: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        cfg[key.strip()] = val.split(" #", 1)[0].strip()
    for key, val in cfg.items():
        if val.startswith("~"):
            cfg[key] = os.path.expanduser(val)
    return cfg


def clock(t: float) -> str:
    """Wall clock with milliseconds, e.g. 16:20:04.234."""
    lt = time.localtime(t)
    return f"{lt.tm_hour:02d}:{lt.tm_min:02d}:{lt.tm_sec:02d}.{int(t % 1 * 1000):03d}"


def log_event(event: str, **fields: object) -> float:
    """Append to logs/events.jsonl; lets hil-uart align markers on power-on."""
    t = time.time()
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    with EVENTS_FILE.open("a", encoding="utf-8") as fh:
        fh.write(json.dumps({"t": t, "event": event, **fields}) + "\n")
    return t


def power_on_before(t: float, since: float) -> float | None:
    """Time of the last power_on event in [since, t], if any."""
    last = None
    if not EVENTS_FILE.is_file():
        return None
    for raw in EVENTS_FILE.read_text(encoding="utf-8").splitlines():
        try:
            ev = json.loads(raw)
        except json.JSONDecodeError:
            continue
        if ev.get("event") == "power_on" and since <= ev["t"] <= t:
            last = float(ev["t"])
    return last
