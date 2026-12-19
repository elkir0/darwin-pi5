"""hil-screen: HDMI snapshot of the DUT through the PiKVM capture stick.

Without a signal (DUT off or halted) the stick still delivers a black frame
and the stream stays online, so the presence of a signal is decided from the
image content, not from the stream state. A missing or dead stick is the other
case: the streamer reports its source offline and serves its own "NO LIVE VIDEO"
placard, which is lit and must not count as a signal.
"""

from __future__ import annotations

import argparse
import io
import json
import time
from pathlib import Path

from . import pikvm, ssh
from .config import LOG_DIR, HilError, load_config

# Above this luma a pixel counts as lit; JPEG noise on black stays well below.
LIT = 40
# At least this fraction of the picture must be lit to call it a signal
# (0.05 % of a 1080p frame = ~1000 pixels: a text cursor or one line of text).
MIN_LIT = 0.0005


def snapshot(cfg: dict[str, str], out: Path) -> bytes:
    """Fetch a JPEG into ``out``; API first, ustreamer socket over SSH as fallback."""
    try:
        data = pikvm.api_get(cfg, "/api/streamer/snapshot")
    except HilError as exc:
        print(f"[hil-screen] API snapshot failed ({exc}); using the ustreamer socket", flush=True)
        cp = ssh.pikvm(
            cfg,
            "curl -sf --unix-socket /run/kvmd/ustreamer.sock http://localhost/snapshot",
            binary=True,
        )
        data = cp.stdout
    if not data.startswith(b"\xff\xd8"):
        raise HilError("the PiKVM returned something that is not a JPEG")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(data)
    return data


def source_online(cfg: dict[str, str]) -> bool | None:
    """The streamer's view of the capture stick: False when it has no input, None if unknown."""
    try:
        state = json.loads(pikvm.api_get(cfg, "/api/streamer"))
    except (HilError, ValueError):
        return None
    source = ((state.get("result") or {}).get("streamer") or {}).get("source") or {}
    online = source.get("online")
    return online if isinstance(online, bool) else None


def analyze(data: bytes) -> dict[str, float]:
    from PIL import Image

    with Image.open(io.BytesIO(data)) as im:
        width, height = im.size
        hist = im.convert("L").histogram()
    total = width * height
    lit = sum(hist[LIT:]) / total
    return {
        "width": width,
        "height": height,
        "max": max(i for i, n in enumerate(hist) if n),
        "mean": sum(i * n for i, n in enumerate(hist)) / total,
        "lit": lit,
    }


def capture(cfg: dict[str, str], out: Path) -> bool:
    """Grab a frame, report the verdict; True when the DUT outputs a signal."""
    data = snapshot(cfg, out)
    st = analyze(data)
    if source_online(cfg) is False:
        signal = False
        verdict = "pas d'entrée de capture (source du streamer hors ligne : clé absente ou muette)"
    else:
        signal = st["lit"] >= MIN_LIT
        verdict = "signal" if signal else "pas de signal (image toute noire)"
    print(
        f"[hil-screen] {out} ({len(data) // 1024} KiB, {st['width']}x{st['height']}): {verdict}; "
        f"lit={st['lit'] * 100:.2f}% max={st['max']:.0f} mean={st['mean']:.2f}",
        flush=True,
    )
    return signal


def cmd_screen(args: argparse.Namespace) -> int:
    cfg = load_config()
    out = (
        Path(args.output)
        if args.output
        else LOG_DIR / f"screen_{time.strftime('%Y%m%d-%H%M%S')}.jpg"
    )
    capture(cfg, out)
    return 0


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("screen", help="HDMI snapshot of the DUT")
    p.add_argument("output", nargs="?", help="JPEG path (default logs/screen_<ts>.jpg)")
    p.set_defaults(func=cmd_screen)
