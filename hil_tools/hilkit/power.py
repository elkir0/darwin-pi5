"""hil-power: the one smart plug that powers the DUT.

Identity (alias + MAC) is checked before every action: the plugs get their
addresses from DHCP, and a stale address would cut something else.

While the SD-card OS runs it is shut down cleanly first; a darwintv boot has no
OS to shut down and is cut as is.
"""

from __future__ import annotations

import argparse
import asyncio
import os
import re
import time
from collections.abc import Callable
from pathlib import Path

from . import pikvm, ssh, uart
from .config import LIVE_POINTER, HilError, clock, load_config, log_event

# The Pi 5 PMIC (DA9091) needs this long to discharge: a shorter cut is not a cold reset.
OFF_SETTLE = 3.0
# Plug on but SSH silent: the SD OS may still be booting (login prompt at ~27 s).
DEFAULT_WAIT_SD = 30.0
Say = Callable[[str], None]


async def _plug(cfg: dict[str, str]):
    from kasa import Device

    try:
        dev = await Device.connect(host=cfg["KASA_HOST"])
    except Exception as exc:  # kasa raises protocol, timeout and OS errors
        raise HilError(f"plug {cfg['KASA_HOST']} unreachable: {exc!r}") from exc
    alias = (dev.alias or "").strip()
    mac = (dev.mac or "").lower()
    if alias != cfg["KASA_ALIAS"].strip() or mac != cfg["KASA_MAC"].lower():
        raise HilError(
            f"REFUSING: {cfg['KASA_HOST']} is {alias!r} / {dev.mac}, "
            f"expected {cfg['KASA_ALIAS'].strip()!r} / {cfg['KASA_MAC']}"
        )
    return dev


async def _is_on(cfg: dict[str, str]) -> bool:
    return bool((await _plug(cfg)).is_on)


async def _set(cfg: dict[str, str], on: bool) -> None:
    dev = await _plug(cfg)
    for _ in range(3):
        if bool(dev.is_on) != on:
            await (dev.turn_on() if on else dev.turn_off())
        await dev.update()
        if bool(dev.is_on) == on:
            return
    raise HilError(f"plug did not report {'on' if on else 'off'}")


def sd_os_running(cfg: dict[str, str]) -> bool:
    cp = ssh.pi5(cfg, "sudo -n true", timeout=8)
    return cp is not None and cp.returncode == 0


def _live_capture() -> Path | None:
    try:
        path = Path(LIVE_POINTER.read_text(encoding="utf-8").strip())
    except OSError:
        return None
    return path if path.is_file() else None


def _tail_until(path: Path, rx: re.Pattern[str], timeout: float) -> bool:
    with path.open(encoding="utf-8", errors="replace") as fh:
        fh.seek(0, os.SEEK_END)
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = fh.readline()
            if not line:
                if os.fstat(fh.fileno()).st_size < fh.tell():
                    fh.seek(0)  # file was rewritten
                time.sleep(0.2)
                continue
            if uart.is_uart_line(line) and rx.search(line):
                return True
    return False


def wait_for_power_down(cfg: dict[str, str], say: Say, timeout: float = 90.0) -> None:
    """Block until the SD OS prints 'reboot: Power down' on the UART."""
    live = _live_capture()
    try:
        if live is not None:
            say(f"waiting for 'reboot: Power down' in the live capture {live.name}")
            seen = _tail_until(live, uart.POWER_DOWN, timeout)
        else:
            say("waiting for 'reboot: Power down' on the UART")
            tap = uart.Tap(cfg, timeout)
            seen = False
            try:
                tap.start()
                for _t, _rel, text in tap.lines():
                    if text.startswith("BUSY"):
                        break
                    if uart.POWER_DOWN.search(text):
                        seen = True
                        break
            finally:
                tap.stop()
    except OSError as exc:
        say(f"warning: cannot watch the UART ({exc})")
        seen = False
    if seen:
        time.sleep(2.0)  # let the kernel finish halting
        return
    say("warning: 'reboot: Power down' not seen; waiting for SSH to go down + 10 s")
    deadline = time.time() + timeout
    while sd_os_running(cfg) and time.time() < deadline:
        time.sleep(2.0)
    time.sleep(10.0)


def graceful_shutdown(cfg: dict[str, str], say: Say, wait_sd: float = DEFAULT_WAIT_SD) -> None:
    """Cleanly stop the SD OS if it runs; return at once otherwise."""
    reachable = sd_os_running(cfg)
    deadline = time.time() + wait_sd
    while not reachable and time.time() < deadline:
        time.sleep(3.0)
        reachable = sd_os_running(cfg)
    if not reachable:
        say("SD OS not reachable: no clean shutdown (expected for a darwintv boot)")
        return
    say("SD OS reachable: clean shutdown (sudo -n poweroff)")
    cp = ssh.pi5(cfg, "sudo -n poweroff", timeout=15)
    if cp is not None and cp.returncode != 0:
        raise HilError(f"poweroff failed on the Pi 5: exit {cp.returncode}")
    wait_for_power_down(cfg, say)


def cycle(
    cfg: dict[str, str],
    say: Say,
    wait_sd: float = DEFAULT_WAIT_SD,
    off_for: float = OFF_SETTLE,
) -> float:
    """Off -> settle -> on. Returns the power-on time (wall clock)."""
    if wait_sd >= 0 and asyncio.run(_is_on(cfg)):
        log_event("cycle_start")
        graceful_shutdown(cfg, say, wait_sd)
    asyncio.run(_set(cfg, False))
    t_off = log_event("power_off")
    say(f"off at {clock(t_off)}")
    time.sleep(max(OFF_SETTLE, off_for))
    asyncio.run(_set(cfg, True))
    t_on = log_event("power_on")
    say(f"on at {clock(t_on)} (power cut for {time.time() - t_off:.1f}s)")
    return t_on


def status(cfg: dict[str, str], say: Say) -> int:
    try:
        say(
            f"plug: {'on' if asyncio.run(_is_on(cfg)) else 'off'} "
            f"({cfg['KASA_ALIAS'].strip()}, alias and MAC verified)"
        )
    except HilError as exc:
        say(f"plug: {exc}")
    try:
        cp = ssh.pikvm(
            cfg,
            "uptime -p; vcgencmd get_throttled; "
            "echo carrier=$(cat /sys/class/net/eth0/carrier) "
            "speed=$(cat /sys/class/net/eth0/speed); "
            "ip -4 -br addr show eth0 | tr -s ' '; "
            "echo root=$(findmnt -no OPTIONS /)",
        )
        say("pikvm: " + " | ".join(line.strip() for line in cp.stdout.splitlines() if line.strip()))
    except HilError as exc:
        say(f"pikvm: {exc}")
    try:
        pikvm.api_get(cfg, "/api/info")
        say("pikvm API: 200")
    except HilError as exc:
        say(f"pikvm API: {exc}")
    say(f"pi5 SD OS: {'reachable' if sd_os_running(cfg) else 'not reachable'}")
    return 0


def cmd_power(args: argparse.Namespace) -> int:
    cfg = load_config()

    def say(msg: str) -> None:
        print(f"[hil-power {clock(time.time())}] {msg}", flush=True)

    if args.action == "status":
        return status(cfg, say)
    asyncio.run(_plug(cfg))  # identity check before anything else
    say(f"plug {cfg['KASA_ALIAS'].strip()!r} / {cfg['KASA_MAC']} at {cfg['KASA_HOST']}: verified")
    if args.action == "on":
        if asyncio.run(_is_on(cfg)):
            say("already on")
            return 0
        asyncio.run(_set(cfg, True))
        say(f"on at {clock(log_event('power_on'))}")
        return 0
    if args.action == "off":
        if asyncio.run(_is_on(cfg)):
            graceful_shutdown(cfg, say, args.wait_sd)
        asyncio.run(_set(cfg, False))
        say(f"off at {clock(log_event('power_off'))}")
        return 0
    cycle(cfg, say, args.wait_sd, args.off_for)
    return 0


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("power", help="on|off|cycle the DUT plug")
    p.add_argument("action", choices=["on", "off", "cycle", "status"])
    p.add_argument(
        "--wait-sd",
        type=float,
        default=DEFAULT_WAIT_SD,
        metavar="SEC",
        help="plug on but SSH silent: wait this long for the SD OS to answer (0 to cut at once)",
    )
    p.add_argument(
        "--off-for",
        type=float,
        default=OFF_SETTLE,
        metavar="SEC",
        help=f"cycle: keep the plug off this long (never less than {OFF_SETTLE:.0f} s)",
    )
    p.set_defaults(func=cmd_power)
