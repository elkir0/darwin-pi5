#!/usr/bin/env python3
"""webrelay -- an HTTP relay that refuses Apple and local addresses on one wire.

The Pi 5's guard (dtv_netguard.c) stays closed, so this relay runs on the PiKVM,
listens only on the wire's address, and lets through either the names of an allow
list (--allow FILE) or any non-Apple name (--open).  Refuse on every doubt.
Python 3.11 stdlib only; the file is copied alone to the PiKVM.  See
hil_tools/README.md and docs/web-access.md for what it refuses.

    python3 webrelay.py --listen 192.168.77.1 --port 8118 (--allow FILE | --open) \\
        --log FILE [--max-seconds 50400] [--peer-net 192.168.77.0/24]
"""

from __future__ import annotations

import argparse
import asyncio
import ipaddress
import json
import os
import re
import signal
import socket
import sys
import urllib.parse
from collections import OrderedDict
from contextlib import suppress
from datetime import UTC, datetime

# --- bounds: every constant of the relay lives here --------------------------
HEAD_MAX, HEAD_TIMEOUT = 16 * 1024, 10.0  # request head: bytes, seconds
RESOLVE_TIMEOUT, CONNECT_TIMEOUT = 5.0, 10.0  # one resolution; all connects of a request
IDLE_TIMEOUT, CONN_MAX_SECONDS = 120.0, 3600.0  # no byte either way; one connection
CONN_MAX_BYTES, TOTAL_MAX_BYTES = 256 * 1024**2, 8 * 1024**3  # allow-list mode: per conn; run
MAX_CONNECTIONS, LOG_MAX_BYTES = 160, 32 * 1024 * 1024  # allow-list mode: at once; log cap
OPEN_CONN_MAX_BYTES, OPEN_TOTAL_MAX_BYTES = 4 * 1024**3, 64 * 1024**3  # --open mode byte limits
OPEN_MAX_CONNECTIONS = 512  # --open mode simultaneous connections
DNS_CACHE_TTL, DNS_CACHE_MAX = 60.0, 512  # resolved-address cache: at most 60 s and 512 names
HAPPY_EYEBALLS_DELAY = 0.25  # 250 ms head start before starting the next address family
DEFAULT_MAX_SECONDS = MAX_MAX_SECONDS = 50400  # 14 h; more is refused at start
DEFAULT_PEER_NET, ALLOWED_PORTS = "192.168.77.0/24", (80, 443)
LISTEN_BACKLOG, CHUNK, SEPARATOR = 256, 64 * 1024, b"\r\n\r\n"
WRITE_BUFFER_HIGH, WRITE_BUFFER_LOW = 256 * 1024, 64 * 1024

# Apple's names and networks: refused even when listed, before the list is read.
# Label boundary: pineapple.com is not apple.com.
# Kept identical to kexts/DtvGraphics/dtv_netguard.c (checked by tests/test_netguard.py).
APPLE_NAMES = (
    "apple.com",
    "icloud.com",
    "icloud-content.com",
    "me.com",
    "mac.com",
    "mzstatic.com",
    "cdn-apple.com",
    "apple-cloudkit.com",
    "apple-dns.net",
    "apple-dns.cn",
    "aaplimg.com",
    "applimg.com",
    "apple-mapkit.com",
    "itunes.com",
    "apple.news",
    "apple.co",
    "appattest.com",
)
APPLE_TLDS = ("apple", "beats")
# Public registry allocations verified via RDAP (see kexts/DtvGraphics/dtv_netguard.c):
#   17.0.0.0/8       ARIN  NET-17-0-0-0-1     (https://rdap.arin.net/registry/ip/17.0.0.0)
#   2620:149::/32    ARIN  NET6-2620-149-1    (https://rdap.arin.net/registry/ip/2620:149::)
#   2a01:b740::/32   RIPE  APPLE-INTERNET     (https://rdap.db.ripe.net/ip/2a01:b740::)
#   2403:300::/32    APNIC APPLE-SG           (https://rdap.apnic.net/ip/2403:300::)
APPLE_NETS = tuple(
    map(
        ipaddress.ip_network,
        ("17.0.0.0/8", "2620:149::/32", "2a01:b740::/32", "2403:300::/32"),
    )
)
# IPv6 forms never connected to, whatever is_global says on this Python.
SPECIAL6 = tuple(map(ipaddress.ip_network, ("::/96", "2002::/16", "2001::/32", "64:ff9b::/96")))
LABEL_RE = re.compile(r"[a-z0-9_-]{1,63}\Z")
HEXLAST_RE = re.compile(r"0x[0-9a-f]+\Z")
TOKEN_RE = re.compile(rb"[!#$%&'*+\-.^_`|~0-9A-Za-z]+\Z")
SANITIZE_RE = re.compile(r"[^A-Za-z0-9._:-]")
HOP_BY_HOP = frozenset(
    b"connection keep-alive proxy-authenticate proxy-authorization te trailer"
    b" transfer-encoding upgrade".split()
)
REASON_TEXT = dict(
    zip(
        (400, 403, 405, 502, 503),
        b"Bad Request|Forbidden|Method Not Allowed|Bad Gateway|Service Unavailable".split(b"|"),
        strict=True,
    )
)


def sanitize_host(raw: str) -> str:
    """A refused name for the log: 100 chars at most, doubt replaced by '?'."""
    return SANITIZE_RE.sub("?", raw)[:100]


def check_name(raw: str) -> str | None:
    """The checked name, or None when refused (no resolution is even tried)."""
    try:
        name = raw.encode("ascii").decode("ascii").lower()
    except UnicodeError:
        return None
    if name.endswith("."):  # ONE trailing dot removed
        name = name[:-1]
    labels = name.split(".")
    if not name or len(name) > 253 or any(not LABEL_RE.fullmatch(lb) for lb in labels):
        return None
    last = labels[-1]
    if not any("a" <= c <= "z" for c in last) or HEXLAST_RE.fullmatch(last):
        return None  # last label: a letter, not hex like 0x7f
    return name


def is_apple(name: str) -> bool:
    """Apple's names and all under them, plus the .apple and .beats TLDs."""
    return any(name == d or name.endswith("." + d) for d in APPLE_NAMES) or (
        name.rsplit(".", 1)[-1] in APPLE_TLDS
    )


def address_ok(ip) -> bool:
    """Every resolved address must pass; one bad address refuses the whole name."""
    if ip.is_multicast or ip.is_reserved or ip.is_unspecified or ip.is_loopback or not ip.is_global:
        return False
    if ip.version == 6 and (ip.ipv4_mapped is not None or any(ip in n for n in SPECIAL6)):
        return False
    return not any(ip in n for n in APPLE_NETS)


def check_listen(value: str):
    """--listen must be a private or loopback address written as an IP."""
    try:
        addr = ipaddress.ip_address(value)
    except ValueError:
        raise ValueError(f"--listen must be an IP address, not {value!r}") from None
    if addr.is_unspecified:
        raise ValueError("--listen must not be 0.0.0.0 or ::")
    if not (addr.is_private or addr.is_loopback):
        raise ValueError(f"--listen must be private or loopback, not {value!r}")
    return addr


class _Deny(Exception):
    """A refusal that ends the connection with an answer."""

    def __init__(self, code, reason, host=None, port=None, method=None):
        super().__init__(reason)
        self.code, self.reason = code, reason
        self.host, self.port, self.method = host, port, method


class AllowList:
    """An entry is that name only; a leading dot means the domain and all under it."""

    def __init__(self, exact, suffix):
        self.exact, self.suffix = exact, suffix

    @classmethod
    def from_text(cls, text):
        exact, suffix = set(), set()
        for line in text.splitlines():
            line = line.strip().lower()
            if not line or line.startswith("#"):
                continue
            if line.endswith("."):
                line = line[:-1]
            (suffix if line.startswith(".") else exact).add(line.lstrip("."))
        return cls(exact, suffix)

    def allows(self, name):
        return name in self.exact or any(name == d or name.endswith("." + d) for d in self.suffix)

    def __len__(self):
        return len(self.exact) + len(self.suffix)


def connect_target(target):
    """CONNECT authority form host:port; ports 80 and 443 only."""
    host, sep, port_s = target.rpartition(":")
    if not sep or not host or not port_s.isdigit():
        raise _Deny(400, "target")
    port = int(port_s)
    if port not in ALLOWED_PORTS:
        raise _Deny(403, "port", host=sanitize_host(host), port=port)
    return host, port, None


def get_target(target):
    """GET/HEAD absolute form http://host[:port]/path; ports 80 and 443 only."""
    try:
        url = urllib.parse.urlsplit(target)
        port = url.port
    except ValueError:
        raise _Deny(400, "target") from None
    if url.scheme.lower() != "http":
        raise _Deny(403, "scheme", host=sanitize_host(url.hostname or ""))
    if url.username is not None or url.password is not None:
        raise _Deny(400, "target")
    host = url.hostname or ""
    if not host:
        raise _Deny(400, "target")
    if port is None:
        port = 80
    if port not in ALLOWED_PORTS:
        raise _Deny(403, "port", host=sanitize_host(host), port=port)
    path = url.path or "/"
    if url.query:
        path += "?" + url.query
    return host, port, path


class Log:
    """One JSON object per line, flushed; never a path, query, header or content.
    Created 0600; stops growing at max_bytes, one last line says so."""

    def __init__(self, path, max_bytes):
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        os.fchmod(fd, 0o600)
        self.file = os.fdopen(fd, "a", encoding="utf-8")
        self.max, self.n, self.full = max_bytes, os.fstat(fd).st_size, False

    def write(self, **fields):
        if self.full:
            return
        fields.setdefault("t", datetime.now(UTC).isoformat())
        line = json.dumps(fields) + "\n"
        if self.n + len(line) > self.max:
            last = (
                json.dumps(
                    {"t": datetime.now(UTC).isoformat(), "event": "error", "reason": "log-full"}
                )
                + "\n"
            )
            self.file.write(last)
            self.file.flush()
            self.n += len(last)
            self.full = True
            return
        self.file.write(line)
        self.file.flush()
        self.n += len(line)

    def close(self):
        with suppress(OSError):
            self.file.close()


async def resolve_name(name):
    """The relay resolves the name itself; the caller bounds the time."""
    infos = await asyncio.get_running_loop().getaddrinfo(name, None, type=socket.SOCK_STREAM)
    out = []
    for info in infos:
        if info[4][0] not in out:
            out.append(info[4][0])
    return out


async def connect_address(host, port, timeout):
    """Connect to a checked address by number, never by name again."""
    return await asyncio.wait_for(asyncio.open_connection(host, port), timeout)


def _set_nodelay(writer: asyncio.StreamWriter) -> None:
    """Disable Nagle's algorithm so small TLS/HTTP frames are not held back."""
    sock = writer.get_extra_info("socket")
    if sock is not None:
        with suppress(OSError):
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)


def _set_write_limits(writer: asyncio.StreamWriter) -> None:
    """Keep bounded backpressure without stalling on every 64 KiB chunk."""
    with suppress(Exception):
        writer.transport.set_write_buffer_limits(high=WRITE_BUFFER_HIGH, low=WRITE_BUFFER_LOW)


def _interleave_families(
    ips: list[ipaddress.IPv4Address | ipaddress.IPv6Address]
    | tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...],
) -> list[ipaddress.IPv4Address | ipaddress.IPv6Address]:
    """Interleave IPv6 and IPv4 addresses (RFC 8305), preserving order within each family."""
    if len(ips) <= 1:
        return list(ips)
    first_ver = ips[0].version
    primary = [ip for ip in ips if ip.version == first_ver]
    secondary = [ip for ip in ips if ip.version != first_ver]
    out: list[ipaddress.IPv4Address | ipaddress.IPv6Address] = []
    for i in range(max(len(primary), len(secondary))):
        if i < len(primary):
            out.append(primary[i])
        if i < len(secondary):
            out.append(secondary[i])
    return out


class _Conn:
    __slots__ = ("t0", "last", "up", "down")

    def __init__(self, now):
        self.t0 = self.last = now
        self.up = self.down = 0


class Relay:
    def __init__(
        self,
        listen,
        port,
        allow,
        log_path,
        peer_net,
        max_seconds=DEFAULT_MAX_SECONDS,
        *,
        open_mode=False,
        resolver=None,
        connector=None,
        head_timeout=HEAD_TIMEOUT,
        head_max=HEAD_MAX,
        resolve_timeout=RESOLVE_TIMEOUT,
        connect_timeout=CONNECT_TIMEOUT,
        idle_timeout=IDLE_TIMEOUT,
        conn_max_seconds=CONN_MAX_SECONDS,
        conn_max_bytes=None,
        total_max_bytes=None,
        max_connections=None,
        log_max_bytes=LOG_MAX_BYTES,
        dns_cache_ttl=DNS_CACHE_TTL,
        dns_cache_max=DNS_CACHE_MAX,
        happy_eyeballs_delay=HAPPY_EYEBALLS_DELAY,
    ):
        if open_mode and allow is not None:
            raise ValueError("--open and --allow exclude each other")
        if not open_mode and allow is None:
            raise ValueError("allow list is required unless open_mode is set")
        self.listen = str(check_listen(listen))
        self.port, self.allow, self.open_mode = port, allow, bool(open_mode)
        self.peer_net = ipaddress.ip_network(peer_net, strict=False)
        self.max_seconds = max_seconds
        self.resolver, self.connector = resolver or resolve_name, connector or connect_address
        self.head_timeout, self.head_max = head_timeout, head_max
        self.resolve_timeout, self.connect_timeout = resolve_timeout, connect_timeout
        self.idle_timeout, self.conn_max_seconds = idle_timeout, conn_max_seconds
        self.conn_max_bytes = (
            (OPEN_CONN_MAX_BYTES if self.open_mode else CONN_MAX_BYTES)
            if conn_max_bytes is None
            else conn_max_bytes
        )
        self.total_max_bytes = (
            (OPEN_TOTAL_MAX_BYTES if self.open_mode else TOTAL_MAX_BYTES)
            if total_max_bytes is None
            else total_max_bytes
        )
        self.max_connections = (
            (OPEN_MAX_CONNECTIONS if self.open_mode else MAX_CONNECTIONS)
            if max_connections is None
            else max_connections
        )
        self.dns_cache_ttl = min(float(dns_cache_ttl), DNS_CACHE_TTL)
        self.dns_cache_max = min(int(dns_cache_max), DNS_CACHE_MAX)
        self.happy_eyeballs_delay = float(happy_eyeballs_delay)
        self.log = Log(log_path, log_max_bytes)
        self.active = self.served = self.denied = 0
        self.total_up = self.total_down = self.total_bytes = 0
        self.server, self.t0 = None, 0.0
        self._stop = asyncio.Event()
        self._timer, self._tasks, self._writers, self._down = None, set(), set(), False
        self._dns_cache: OrderedDict[
            str, tuple[float, tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...]]
        ] = OrderedDict()
        self._dns_inflight: dict[
            str, asyncio.Task[tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...]]
        ] = {}

    def stop(self):
        self._stop.set()

    def _ms(self, conn):
        return int((asyncio.get_running_loop().time() - conn.t0) * 1000)

    async def _stop_later(self):
        await asyncio.sleep(self.max_seconds)
        self.stop()

    async def start(self):
        self.t0 = asyncio.get_running_loop().time()
        backlog = max(LISTEN_BACKLOG, self.max_connections)
        self.server = await asyncio.start_server(
            self._accepted, self.listen, self.port, limit=self.head_max + 4, backlog=backlog
        )
        self._timer = asyncio.create_task(self._stop_later())
        host, port = self.server.sockets[0].getsockname()[:2]
        start_fields: dict[str, object] = {
            "event": "start",
            "listen": f"{host}:{port}",
            "mode": "open" if self.open_mode else "allow",
        }
        if not self.open_mode:
            start_fields["names"] = len(self.allow)
        start_fields["limits"] = {
            "head": (self.head_max, self.head_timeout),
            "resolve": self.resolve_timeout,
            "connect": self.connect_timeout,
            "idle": self.idle_timeout,
            "conn": (self.conn_max_seconds, self.conn_max_bytes),
            "total_bytes": self.total_max_bytes,
            "connections": self.max_connections,
            "max_seconds": self.max_seconds,
            "log_bytes": self.log.max,
        }
        self.log.write(**start_fields)

    async def run(self):
        await self.start()
        try:
            await self._stop.wait()
        finally:
            await self.shutdown()

    async def shutdown(self):
        if self._down:
            return
        self._down = True
        if self.server is not None:
            self.server.close()  # stop accepting first
        if self._timer is not None:
            self._timer.cancel()
        # Cancel the handlers and any in-flight DNS tasks before wait_closed(): since
        # Python 3.12 wait_closed() also waits for every handler to finish, and a handler
        # only ends when it is cancelled -- the other order deadlocks.
        tasks = [t for t in self._tasks if t is not asyncio.current_task()]
        tasks.extend(t for t in self._dns_inflight.values() if t is not asyncio.current_task())
        for t in tasks:
            t.cancel()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)
        for w in list(self._writers):
            with suppress(Exception):
                w.transport.abort()
        if self.server is not None:
            await self.server.wait_closed()
            self.server = None
        ms = int((asyncio.get_running_loop().time() - self.t0) * 1000)
        self.log.write(
            event="stop",
            conns=self.served,
            denied=self.denied,
            up=self.total_up,
            down=self.total_down,
            ms=ms,
        )
        self.log.close()

    async def _accepted(self, reader, writer):
        task = asyncio.current_task()
        if task is not None:
            self._tasks.add(task)
        try:
            peer = writer.get_extra_info("peername")
            try:
                ok = peer is not None and ipaddress.ip_address(peer[0]) in self.peer_net
            except ValueError:
                ok = False
            if not ok:  # a peer outside --peer-net
                self.denied += 1
                self.log.write(event="deny", reason="peer")
                writer.close()
                return
            _set_nodelay(writer)
            _set_write_limits(writer)
            over = self.active >= self.max_connections
            if not over:
                self.active += 1
                self._writers.add(writer)
            conn = _Conn(asyncio.get_running_loop().time())
            try:
                if over:
                    # read the head anyway, so the close is a FIN, not a RST eating the 503
                    with suppress(Exception):
                        await asyncio.wait_for(
                            reader.readuntil(SEPARATOR), min(self.head_timeout, 5.0)
                        )
                    await self._deny(writer, conn, 503, "max-connections")
                    return
                await self._handle(reader, writer, conn)
            except Exception as exc:  # one connection never stops the relay
                self.log.write(
                    event="error", reason=f"exception:{type(exc).__name__}", ms=self._ms(conn)
                )
            finally:
                if not over:
                    self.active -= 1
                    self._writers.discard(writer)
                with suppress(Exception):
                    writer.close()
        finally:
            if task is not None:
                self._tasks.discard(task)

    async def _handle(self, reader, writer, conn):
        method = None
        try:
            head = await asyncio.wait_for(reader.readuntil(SEPARATOR), self.head_timeout)
        except TimeoutError:
            self.log.write(event="close", reason="head-timeout", ms=self._ms(conn))
            return
        except asyncio.IncompleteReadError:
            self.log.write(event="close", reason="cut", ms=self._ms(conn))
            return
        except asyncio.LimitOverrunError:
            await self._deny(writer, conn, 400, "head-too-large")
            return
        try:
            if len(head) > self.head_max:
                raise _Deny(400, "head-too-large")
            if b"\x00" in head:
                raise _Deny(400, "bad-head")
            lines = head[: -len(SEPARATOR)].split(b"\r\n")
            if any(b"\r" in ln or b"\n" in ln or ln[:1] in (b" ", b"\t") for ln in lines):
                raise _Deny(400, "bad-head")  # bare CR/LF or a folded line
            parts = lines[0].split(b" ")
            if (
                len(parts) != 3
                or not TOKEN_RE.fullmatch(parts[0])
                or parts[2] not in (b"HTTP/1.0", b"HTTP/1.1")
            ):
                raise _Deny(400, "bad-request-line")
            method = parts[0].decode("ascii")
            try:
                target = parts[1].decode("ascii")
            except UnicodeError:
                raise _Deny(400, "bad-request-line") from None
            headers = []
            for ln in lines[1:]:
                hname, sep, value = ln.partition(b":")
                if not sep or not TOKEN_RE.fullmatch(hname):
                    raise _Deny(400, "bad-header")
                headers.append((hname.lower(), hname, value.strip(b" \t")))
            if method == "CONNECT":
                parse = connect_target
            elif method in ("GET", "HEAD"):
                parse = get_target
            else:
                raise _Deny(405, "method")
            host_raw, port, path = parse(target)
            name = check_name(host_raw)
            if name is None:
                raise _Deny(403, "name", host=sanitize_host(host_raw), port=port)
            if is_apple(name):
                raise _Deny(403, "apple", host=name, port=port)
            if not self.open_mode and not self.allow.allows(name):
                raise _Deny(403, "allow", host=name, port=port)
            if method in ("GET", "HEAD") and (
                any(
                    not (v.isdigit() and int(v) == 0)
                    for ln, _, v in headers
                    if ln == b"content-length"
                )
                or any(ln == b"transfer-encoding" for ln, _, _ in headers)
            ):
                raise _Deny(400, "body-not-allowed", host=name, port=port)
            if self.total_bytes >= self.total_max_bytes:
                raise _Deny(503, "total-bytes", host=name, port=port)
            ips = await self._resolve_checked(name, port)
        except _Deny as d:
            if d.method is None:
                d.method = method
            await self._deny(writer, conn, d.code, d.reason, d.host, d.port, d.method)
            return
        # Connect to a checked address, by number, never by name again: families
        # are interleaved and staggered (happy eyeballs), CONNECT_TIMEOUT in all.
        up_reader, up_writer = await self._connect_happy_eyeballs(ips, port)
        if up_writer is None:
            self.log.write(
                event="error",
                reason="connect",
                host=name,
                port=port,
                method=method,
                ms=self._ms(conn),
            )
            await self._respond(writer, 502)
            return
        _set_nodelay(up_writer)
        _set_write_limits(up_writer)
        self.served += 1
        self.log.write(event="open", host=name, port=port, method=method)
        reason = "eof"
        try:
            if method == "CONNECT":
                writer.write(b"HTTP/1.1 200 Connection Established\r\n\r\n")
                await writer.drain()
                reason = await self._pipe(conn, reader, writer, up_reader, up_writer, True)
            else:
                reason = await self._forward(
                    conn, writer, up_reader, up_writer, method, name, port, path, headers
                )
        except BaseException:
            reason = "error"
            raise
        finally:
            with suppress(Exception):
                up_writer.close()
            self.log.write(
                event="close",
                host=name,
                port=port,
                method=method,
                up=conn.up,
                down=conn.down,
                ms=self._ms(conn),
                reason=reason,
            )

    async def _do_resolve(
        self, name: str
    ) -> tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...]:
        loop = asyncio.get_running_loop()
        try:
            try:
                addrs = await asyncio.wait_for(self.resolver(name), self.resolve_timeout)
            except Exception:
                raise _Deny(403, "resolve", host=name) from None
            ips: list[ipaddress.IPv4Address | ipaddress.IPv6Address] = []
            for addr in addrs:
                try:
                    ip = ipaddress.ip_address(addr)
                except ValueError:
                    raise _Deny(403, "address", host=name) from None
                if not address_ok(ip):
                    raise _Deny(403, "address", host=name)
                ips.append(ip)
            if not ips:
                raise _Deny(403, "resolve", host=name)
            result = tuple(ips)
            if self.dns_cache_ttl > 0 and self.dns_cache_max > 0:
                self._dns_cache[name] = (loop.time() + self.dns_cache_ttl, result)
                self._dns_cache.move_to_end(name)
                while len(self._dns_cache) > self.dns_cache_max:
                    self._dns_cache.popitem(last=False)
            return result
        finally:
            self._dns_inflight.pop(name, None)

    async def _resolve_checked(
        self, name: str, port: int
    ) -> tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...]:
        """Resolve a name once across concurrent callers, with a bounded positive cache."""
        loop = asyncio.get_running_loop()
        now = loop.time()
        cached = self._dns_cache.get(name)
        if cached is not None:
            expires, ips = cached
            if now < expires:
                self._dns_cache.move_to_end(name)
                return ips
            self._dns_cache.pop(name, None)
        task = self._dns_inflight.get(name)
        if task is None:
            task = asyncio.create_task(self._do_resolve(name))
            # Retrieve any unawaited exception if every waiter cancels early.
            task.add_done_callback(lambda t: t.exception() if not t.cancelled() else None)
            self._dns_inflight[name] = task
        try:
            return await asyncio.wait_for(asyncio.shield(task), self.resolve_timeout)
        except _Deny as d:
            raise _Deny(d.code, d.reason, host=name, port=port) from None
        except Exception:
            raise _Deny(403, "resolve", host=name, port=port) from None

    async def _connect_happy_eyeballs(
        self,
        ips: tuple[ipaddress.IPv4Address | ipaddress.IPv6Address, ...],
        port: int,
    ) -> tuple[asyncio.StreamReader | None, asyncio.StreamWriter | None]:
        """Try interleaved address families with a head start, cancelling losers cleanly."""
        loop = asyncio.get_running_loop()
        ordered = _interleave_families(ips)
        deadline = loop.time() + self.connect_timeout
        pending: set[asyncio.Task[tuple[asyncio.StreamReader, asyncio.StreamWriter]]] = set()
        all_tasks: list[asyncio.Task[tuple[asyncio.StreamReader, asyncio.StreamWriter]]] = []
        winner: asyncio.Task[tuple[asyncio.StreamReader, asyncio.StreamWriter]] | None = None
        result: tuple[asyncio.StreamReader | None, asyncio.StreamWriter | None] = (None, None)
        idx = 0

        try:
            while idx < len(ordered) or pending:
                left = deadline - loop.time()
                if left <= 0:
                    break
                if idx < len(ordered):
                    ip = ordered[idx]
                    idx += 1
                    t = asyncio.create_task(self.connector(str(ip), port, left))
                    pending.add(t)
                    all_tasks.append(t)
                wait_for = min(self.happy_eyeballs_delay, left) if idx < len(ordered) else left
                step_deadline = loop.time() + wait_for
                while pending:
                    rem = step_deadline - loop.time()
                    if rem <= 0:
                        break
                    done, pending = await asyncio.wait(
                        pending, timeout=rem, return_when=asyncio.FIRST_COMPLETED
                    )
                    if not done:
                        break
                    for finished in done:
                        if finished.cancelled() or finished.exception() is not None:
                            continue
                        if winner is None:
                            winner = finished
                            result = finished.result()
                            return result
                    # An immediate failure lets the next address start without waiting the delay.
                    if idx < len(ordered) and len(done) > 0:
                        break
            return result
        finally:
            for t in all_tasks:
                if t is not winner and not t.done():
                    t.cancel()
            losers = [t for t in all_tasks if t is not winner]
            if losers:
                await asyncio.gather(*losers, return_exceptions=True)
                for t in losers:
                    if not t.cancelled() and t.exception() is None:
                        _, w = t.result()
                        with suppress(Exception):
                            w.close()

    async def _pipe(self, conn, cr, cw, ur, uw, up):
        """Relay bytes under the bounds; a half-closed side propagates by
        write_eof; writes apply backpressure.  Returns the reason it ended."""
        loop = asyncio.get_running_loop()
        abort = asyncio.Event()
        reason = "eof"
        gran = max(0.01, min(self.idle_timeout, self.conn_max_seconds, 5.0) / 4)

        async def pump(src, dst, direction):
            nonlocal reason
            try:
                while True:
                    data = await src.read(CHUNK)
                    if not data:
                        with suppress(OSError, RuntimeError):
                            dst.write_eof()
                        return
                    dst.write(data)
                    await dst.drain()
                    n = len(data)
                    if direction == "up":
                        conn.up, self.total_up = conn.up + n, self.total_up + n
                    else:
                        conn.down, self.total_down = conn.down + n, self.total_down + n
                    self.total_bytes += n
                    conn.last = loop.time()
                    if conn.up + conn.down > self.conn_max_bytes:
                        reason = "conn-bytes"
                        abort.set()
                        return
            except OSError:
                return
            except Exception:
                reason = "error"
                abort.set()

        async def watchdog():
            nonlocal reason
            while not abort.is_set():
                await asyncio.sleep(gran)
                now = loop.time()
                if now - conn.last >= self.idle_timeout:
                    reason = "idle"
                elif now - conn.t0 >= self.conn_max_seconds:
                    reason = "conn-time"
                else:
                    continue
                abort.set()

        tasks = [asyncio.create_task(pump(ur, cw, "down"))]
        if up and cr is not None:
            tasks.append(asyncio.create_task(pump(cr, uw, "up")))
        children = set(tasks) | {asyncio.create_task(watchdog())}
        try:
            pending = set(children)
            while pending:
                _, pending = await asyncio.wait(pending, return_when=asyncio.FIRST_COMPLETED)
                if abort.is_set() or all(t.done() for t in tasks):
                    break
        finally:
            # No orphaned pumps: cancel every child, also when this task is
            # cancelled from the outside (relay shutdown).
            for t in children:
                t.cancel()
            await asyncio.gather(*children, return_exceptions=True)
        if abort.is_set():
            for w in (cw, uw):
                with suppress(Exception):
                    w.transport.abort()
        return reason

    async def _send(self, conn, cw, data):
        cw.write(data)
        await cw.drain()
        conn.down, self.total_down = conn.down + len(data), self.total_down + len(data)
        self.total_bytes += len(data)
        conn.last = asyncio.get_running_loop().time()

    async def _forward(self, conn, cw, ur, uw, method, name, port, path, headers):
        """GET/HEAD in origin form; Host is the checked name, never the client's;
        Proxy-* and hop-by-hop headers removed; Connection: close both ways."""
        drop = set(HOP_BY_HOP)
        for lname, _, value in headers:
            if lname == b"connection":
                drop.update(t.strip().lower() for t in value.split(b","))
        host_hdr = name if port == 80 else f"{name}:{port}"
        out = bytearray(f"{method} {path} HTTP/1.1\r\nHost: {host_hdr}\r\n".encode("ascii"))
        for lname, orig, value in headers:
            if (
                lname in drop
                or lname.startswith(b"proxy-")
                or lname in (b"host", b"content-length")
            ):
                continue
            out += orig + b": " + value + b"\r\n"
        out += b"Connection: close\r\n\r\n"
        uw.write(bytes(out))
        await uw.drain()
        conn.up, self.total_up = conn.up + len(out), self.total_up + len(out)
        self.total_bytes += len(out)
        conn.last = asyncio.get_running_loop().time()
        # The answer head, bounded; Connection: close is forced toward the
        # client too, every other line stays verbatim (framing is preserved).
        try:
            head = await asyncio.wait_for(ur.readuntil(SEPARATOR), self.head_timeout)
        except asyncio.IncompleteReadError as exc:
            if exc.partial:
                await self._send(conn, cw, exc.partial)
            return "eof"
        except (TimeoutError, asyncio.LimitOverrunError):
            return "error"  # no clean answer head in bounds: drop
        if len(head) > self.head_max:
            await self._send(conn, cw, head)  # over the bound: relay verbatim
            return await self._pipe(conn, None, cw, ur, uw, False)
        lines = [
            ln
            for ln in head[: -len(SEPARATOR)].split(b"\r\n")
            if not ln.lower().startswith(b"connection:")
        ]
        await self._send(conn, cw, b"\r\n".join(lines) + b"\r\nConnection: close\r\n\r\n")
        return await self._pipe(conn, None, cw, ur, uw, False)

    async def _respond(self, writer, code, extra=b""):
        head = (
            b"HTTP/1.1 "
            + str(code).encode()
            + b" "
            + REASON_TEXT[code]
            + b"\r\nContent-Length: 0\r\nConnection: close\r\n"
            + extra
            + b"\r\n"
        )
        with suppress(OSError):
            writer.write(head)
            await writer.drain()

    async def _deny(self, writer, conn, code, reason, host=None, port=None, method=None):
        self.denied += 1
        fields = {"event": "deny", "reason": reason, "ms": self._ms(conn)}
        for key, value in (("host", host), ("port", port), ("method", method)):
            if value is not None:
                fields[key] = value
        self.log.write(**fields)
        await self._respond(writer, code, b"Allow: CONNECT, GET, HEAD\r\n" if code == 405 else b"")


async def _amain(relay):
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGTERM, signal.SIGINT):
        with suppress(NotImplementedError):
            loop.add_signal_handler(sig, relay.stop)
    await relay.run()


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="webrelay.py", description="an HTTP relay that refuses Apple and local addresses"
    )
    parser.add_argument("--listen", required=True, help="private or loopback IP to listen on")
    parser.add_argument("--port", required=True, type=int)
    parser.add_argument(
        "--allow", default=None, help="allow-list file (mutually exclusive with --open)"
    )
    parser.add_argument(
        "--open",
        action="store_true",
        help="allow any non-Apple name (mutually exclusive with --allow)",
    )
    parser.add_argument("--log", required=True, help="JSON log file, created 0600")
    parser.add_argument("--max-seconds", type=int, default=DEFAULT_MAX_SECONDS)
    parser.add_argument("--peer-net", default=DEFAULT_PEER_NET)
    args = parser.parse_args(argv)
    try:
        listen = check_listen(args.listen)
        if not 0 < args.port < 65536:
            raise ValueError("--port must be 1..65535")
        if not 0 < args.max_seconds <= MAX_MAX_SECONDS:
            raise ValueError(f"--max-seconds must be 1..{MAX_MAX_SECONDS}")
        peer_net = ipaddress.ip_network(args.peer_net, strict=False)
        if args.open and args.allow is not None:
            raise ValueError("--open and --allow exclude each other")
        if not args.open and args.allow is None:
            raise ValueError("one of --allow or --open is required")
        allow = None
        if not args.open:
            with open(args.allow, encoding="utf-8") as handle:
                allow = AllowList.from_text(handle.read())
    except (ValueError, OSError) as exc:
        print(f"webrelay: {exc}", file=sys.stderr)
        return 2
    relay = Relay(
        str(listen),
        args.port,
        allow,
        args.log,
        str(peer_net),
        max_seconds=args.max_seconds,
        open_mode=args.open,
    )
    try:
        asyncio.run(_amain(relay))
    except KeyboardInterrupt:
        pass
    except Exception as exc:
        print(f"webrelay: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
