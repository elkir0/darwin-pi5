"""Parse kernel crash and thread-sample logs and place their addresses in a dyld cache.

The kernel emits two kinds of userland backtraces on the serial console (``docs/patches.md``):

- Patch 0056 (``dtvcrash=1``): ``dtv crash: NAME[PID] sig ... slide 0xS mh 0xM``, an optional
  ``dtv crash: NAME pc 0x.. lr 0x.. ...`` line, and ``dtv crash: NAME bt 0x.. 0x..``.
- Patch 0060 (``dtvsample=<names>``): ``dtv sample: NAME[PID] slide 0xS mh 0xM``, followed by
  ``dtv sample: NAME tN pc 0x.. lr 0x.. sp 0x.. bt 0x.. 0x..`` for each sampled thread.

An address whose unslid value (``address - slide``) falls in a cache mapping is placed as
``IMAGE+0xoff`` (or ``?0x...`` when below the first image); an address outside the cache at or
above ``mh`` is placed as ``binary+(address - mh)``; anything else is formatted as ``?0x...``.
Nothing of Apple's enters the repository: the module reads only the cache and log paths given by
the caller.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

from tools.dyldcache.cache import DyldCache, Image
from tools.dyldcache.exports import exports, nearest

_HEX_ADDR_RE = re.compile(r"0x[0-9a-fA-F]+")
_SAMPLE_HEAD_RE = re.compile(
    r"^.*dtv sample: (\S+)\[(\d+)\] slide 0x([0-9a-fA-F]+) mh 0x([0-9a-fA-F]+)"
)
_SAMPLE_THREAD_RE = re.compile(
    r"^.*dtv sample: (\S+) (t\d+) pc (0x[0-9a-fA-F]+) lr (0x[0-9a-fA-F]+)"
    r" sp 0x[0-9a-fA-F]+ bt(.*)$"
)
_CRASH_HEAD_RE = re.compile(
    r"^.*dtv crash: (\S+)\[(\d+)\] sig (\d+)\b.*?\bslide 0x([0-9a-fA-F]+) mh 0x([0-9a-fA-F]+)"
)
_CRASH_REGS_RE = re.compile(r"^.*dtv crash: (\S+) pc (0x[0-9a-fA-F]+) lr (0x[0-9a-fA-F]+)\b")
_CRASH_BT_RE = re.compile(r"^.*dtv crash: (\S+) bt(?:\s+(.*))?$")


@dataclass(frozen=True)
class PlacedFrame:
    """One placed frame address from a sample or crash line."""

    kind: Literal["cache", "binary", "unknown"]
    address: int
    image: Image | None = None
    offset: int = 0
    symbol: str | None = None
    delta: int = 0

    def format(self) -> str:
        if self.kind == "cache" and self.image is not None:
            base = f"{self.image.name}+{self.offset:#x}"
            if self.symbol is not None:
                return f"{base}({self.symbol}+{self.delta:#x})"
            return base
        if self.kind == "binary":
            return f"binary+{self.offset:#x}"
        return f"?{self.address:#x}"


@dataclass(frozen=True)
class _ProcessContext:
    name: str
    pid: str
    slide: int
    mh: int


def read_log(path: str | Path) -> str:
    """Read a serial log as raw bytes and decode as latin-1 (logs are not UTF-8)."""
    return Path(path).read_bytes().decode("latin-1")


def place_address(
    cache: DyldCache,
    address: int,
    slide: int,
    mh: int,
    *,
    with_names: bool = False,
    export_cache: dict[int, list[tuple[int, str]]] | None = None,
) -> PlacedFrame:
    """Place one raw address using the process's cache ``slide`` and main binary ``mh``."""
    unslid = address - slide
    if cache.contains(unslid):
        image = cache.image_at(unslid)
        if image is None:
            return PlacedFrame(kind="unknown", address=unslid)
        offset = unslid - image.address
        symbol: str | None = None
        delta = 0
        if with_names:
            if export_cache is None:
                syms = exports(cache, image)
            else:
                cached = export_cache.get(image.address)
                if cached is None:
                    cached = exports(cache, image)
                    export_cache[image.address] = cached
                syms = cached
            hit = nearest(syms, offset)
            if hit is not None:
                symbol, delta = hit
        return PlacedFrame(
            kind="cache",
            address=unslid,
            image=image,
            offset=offset,
            symbol=symbol,
            delta=delta,
        )
    if mh and address >= mh:
        return PlacedFrame(kind="binary", address=address, offset=address - mh)
    return PlacedFrame(kind="unknown", address=address)


def _format_addresses(
    cache: DyldCache,
    raw_addresses: list[str],
    ctx: _ProcessContext,
    *,
    with_names: bool,
    export_cache: dict[int, list[tuple[int, str]]],
) -> list[str]:
    return [
        place_address(
            cache,
            int(token, 16),
            ctx.slide,
            ctx.mh,
            with_names=with_names,
            export_cache=export_cache,
        ).format()
        for token in raw_addresses
    ]


def format_log(cache: DyldCache, text: str, *, with_names: bool = False) -> list[str]:
    """Place every sample and crash frame in ``text`` and return the formatted output lines."""
    lines: list[str] = []
    sample_ctx: _ProcessContext | None = None
    crash_ctx: _ProcessContext | None = None
    export_cache: dict[int, list[tuple[int, str]]] = {}

    for line in text.splitlines():
        m = _SAMPLE_HEAD_RE.match(line)
        if m:
            sample_ctx = _ProcessContext(
                name=m.group(1),
                pid=m.group(2),
                slide=int(m.group(3), 16),
                mh=int(m.group(4), 16),
            )
            lines.append("")
            lines.append(
                f"{sample_ctx.name}[{sample_ctx.pid}] slide {sample_ctx.slide:#x}"
                f" mh {sample_ctx.mh:#x}"
            )
            continue

        m = _SAMPLE_THREAD_RE.match(line)
        if m and sample_ctx is not None and m.group(1) == sample_ctx.name:
            bt_tokens = _HEX_ADDR_RE.findall(m.group(5))
            placed = _format_addresses(
                cache,
                [m.group(3), m.group(4), *bt_tokens],
                sample_ctx,
                with_names=with_names,
                export_cache=export_cache,
            )
            bt_part = f" bt {' '.join(placed[2:])}" if placed[2:] else " bt"
            lines.append(f"  {m.group(2)} pc {placed[0]} lr {placed[1]}{bt_part}")
            continue

        m = _CRASH_HEAD_RE.match(line)
        if m:
            crash_ctx = _ProcessContext(
                name=m.group(1),
                pid=m.group(2),
                slide=int(m.group(4), 16),
                mh=int(m.group(5), 16),
            )
            sig = m.group(3)
            lines.append("")
            lines.append(
                f"{crash_ctx.name}[{crash_ctx.pid}] sig {sig} slide {crash_ctx.slide:#x}"
                f" mh {crash_ctx.mh:#x}"
            )
            continue

        m = _CRASH_REGS_RE.match(line)
        if m and crash_ctx is not None and m.group(1) == crash_ctx.name:
            placed = _format_addresses(
                cache,
                [m.group(2), m.group(3)],
                crash_ctx,
                with_names=with_names,
                export_cache=export_cache,
            )
            lines.append(f"  pc {placed[0]} lr {placed[1]}")
            continue

        m = _CRASH_BT_RE.match(line)
        if m and crash_ctx is not None and m.group(1) == crash_ctx.name:
            bt_tokens = _HEX_ADDR_RE.findall(m.group(2) or "")
            placed = _format_addresses(
                cache,
                bt_tokens,
                crash_ctx,
                with_names=with_names,
                export_cache=export_cache,
            )
            bt_part = f"  bt {' '.join(placed)}" if placed else "  bt"
            lines.append(bt_part)

    return lines
