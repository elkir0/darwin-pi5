"""hil relay: the temporary web relay on the PiKVM (hil_tools/relay/webrelay.py).

The Pi 5 hangs on a direct cable with no router and no DNS, and its own guard stays closed. The
relay is an HTTP proxy that listens on the cable's address only and lets through either the names
of a list (the default, allow-night.txt) or any non-Apple name (--open). It is TEMPORARY: copied
to /tmp (a RAM disk), run as `nobody` with no privilege to gain, no file or setting of the PiKVM
touched, and it ends by itself.

    hil relay start [--open | --allow FILE] [--max-seconds N]
    hil relay status | log [N] | stop
"""

from __future__ import annotations

import argparse
import shlex
import time

from . import ssh
from .config import REPO_DIR, HilError, load_config

HERE = REPO_DIR / "hil_tools" / "relay"
REMOTE = "/tmp/darwintv-relay"
PORT = 8118
# the relay's own process, and nothing else that mentions its name
PID = f'p=$(cat {REMOTE}/pid 2>/dev/null) && grep -qa webrelay.py "/proc/$p/cmdline" 2>/dev/null'


def _put(cfg: dict[str, str], name: str, data: bytes) -> None:
    ssh.pikvm(cfg, f"cat > {REMOTE}/{shlex.quote(name)}", stdin=data, binary=True)


def _start(cfg: dict[str, str], args: argparse.Namespace) -> int:
    if args.open and args.allow is not None:
        raise HilError("--open and --allow exclude each other")
    address = cfg.get("HIL_IPV4", "192.168.77.1/24")
    ip = address.split("/")[0]
    net = ip.rsplit(".", 1)[0] + ".0/24"
    if ssh.pikvm(cfg, PID, check=False).returncode == 0:
        raise HilError("the relay already runs: `hil relay stop` first")
    ssh.pikvm(cfg, f"rm -rf {REMOTE}; mkdir -m 0755 {REMOTE}")
    _put(cfg, "webrelay.py", (HERE / "webrelay.py").read_bytes())
    if args.open:
        mode_arg = "--open"
    else:
        allow_path = args.allow if args.allow is not None else HERE / "allow-night.txt"
        _put(cfg, "allow.txt", allow_path.read_bytes())
        mode_arg = f"--allow {REMOTE}/allow.txt"
    run = (
        f"python3 -I {REMOTE}/webrelay.py --listen {ip} --port {PORT} --peer-net {net}"
        f" {mode_arg} --log {REMOTE}/out/relay.jsonl"
        f" --max-seconds {int(args.max_seconds)}"
    )
    ssh.pikvm(
        cfg,
        # one command per line: an "a && b &" would leave a shell of root's around the relay,
        # which holds the ssh session open
        f"set -e; install -d -o nobody -m 0700 {REMOTE}/out; cd /\n"
        f"setsid nohup setpriv --reuid=65534 --regid=65534 --clear-groups --no-new-privs {run}"
        f" > {REMOTE}/stdout 2>&1 < /dev/null &\necho $! > {REMOTE}/pid\nsleep 1.5\n{PID}",
    )
    return _status(cfg)


def _status(cfg: dict[str, str]) -> int:
    cp = ssh.pikvm(
        cfg,
        f'{PID} && echo "runs, pid $p, user $(stat -c %U /proc/$p), $(ps -o etime= -p $p)" || '
        f"echo 'does not run'; ss -ltn | grep ':{PORT} '; tail -3 {REMOTE}/stdout 2>/dev/null; "
        f"wc -l {REMOTE}/out/relay.jsonl 2>/dev/null",
        check=False,
    )
    print(cp.stdout.strip())
    return 0 if cp.stdout.startswith("runs") else 1


def _keep(cfg: dict[str, str]) -> None:
    """A copy of the relay's log in logs/: the next start empties the directory on the PiKVM."""
    log = ssh.pikvm(cfg, f"cat {REMOTE}/out/relay.jsonl 2>/dev/null", check=False).stdout
    if log.strip():
        out = REPO_DIR / "logs" / time.strftime("relay_%Y%m%d-%H%M%S.jsonl")
        out.parent.mkdir(exist_ok=True)
        out.write_text(log)
        print(f"log kept in {out} ({log.count(chr(10))} lines)")


def _stop(cfg: dict[str, str]) -> int:
    ssh.pikvm(cfg, f'{PID} && kill "$p"; sleep 1; {PID} && kill -9 "$p"; true')
    _keep(cfg)
    return 0 if _status(cfg) == 1 else 1


def _run(args: argparse.Namespace) -> int:
    cfg = load_config()
    if args.action == "start":
        return _start(cfg, args)
    if args.action == "status":
        return _status(cfg)
    if args.action == "stop":
        return _stop(cfg)
    lines = max(1, int(args.lines))
    print(ssh.pikvm(cfg, f"tail -n {lines} {REMOTE}/out/relay.jsonl", check=False).stdout, end="")
    return 0


def add_parser(sub: argparse._SubParsersAction) -> None:
    from pathlib import Path

    p = sub.add_parser("relay", help="the temporary web relay on the PiKVM")
    p.add_argument("action", choices=("start", "status", "log", "stop"))
    p.add_argument("lines", nargs="?", default="20", help="log: how many lines")
    p.add_argument(
        "--allow",
        type=Path,
        default=None,
        help="allow-list file (default: allow-night.txt; mutually exclusive with --open)",
    )
    p.add_argument(
        "--open",
        action="store_true",
        help="allow any non-Apple name (mutually exclusive with --allow)",
    )
    p.add_argument("--max-seconds", type=int, default=50400)
    p.set_defaults(func=_run)
