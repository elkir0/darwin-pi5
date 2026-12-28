from __future__ import annotations

import argparse
import sys

from . import deploy, eeprom, hid, power, relay, run, screen, setup, uart
from .config import HilError


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="hil", description="DarwinTV HIL bench tools")
    sub = parser.add_subparsers(dest="tool", required=True)
    for module in (power, uart, screen, deploy, setup, run, eeprom, relay, hid):
        module.add_parser(sub)
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except HilError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        return 130


raise SystemExit(main())
