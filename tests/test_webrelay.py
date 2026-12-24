"""Tests for hil_tools/relay/webrelay.py -- the relay that refuses by default.

The module is loaded by path with importlib, as the task asks.  No Internet: the
resolver and the connect function are injected (constructor arguments of
``Relay``), so a public address like 93.184.216.34 is "connected" to a local
test server, and every name resolves to whatever the fake says.

Covered, line by line: the listen validation (exit 2), the peer net, CONNECT /
GET / HEAD and 405 for the rest, ports 80 and 443 only, origin form, Host is the
checked name, Proxy-* and hop-by-hop removed, Connection: close both ways, the
GET/HEAD body rules, bare CR / NUL / folded lines, the name syntax (IP forms in
dotted, decimal, hexadecimal, octal refused without any resolution), the Apple
blocklist before the list is read, default deny, the any-address check (private,
mapped, mixed public+private, Apple's networks, multicast, 6to4, Teredo, NAT64,
compatible, unparseable, empty), connect by number with a resolver that changes
its answer, the bounds (head size and time, 160 connections, idle, one hour,
256 MiB, 8 GiB, log 32 MiB), backpressure and half-close, the self-stop and
SIGTERM/SIGINT (subprocess, exit 0), the log (JSON lines, 0600, never a path or
query, log-full), and an exception in one connection never stopping the relay.
"""

from __future__ import annotations

import asyncio
import importlib.util
import ipaddress
import json
import re
import signal
import socket
import stat
import subprocess
import sys
import time
from contextlib import suppress
from datetime import datetime
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
RELAY_PY = ROOT / "hil_tools" / "relay" / "webrelay.py"
ALLOW_NIGHT = ROOT / "hil_tools" / "relay" / "allow-night.txt"

_spec = importlib.util.spec_from_file_location("webrelay", RELAY_PY)
webrelay = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(webrelay)

PUB = "93.184.216.34"  # a public address the fake resolver hands out
CONNECT_REQ = b"CONNECT example.com:443 HTTP/1.1\r\n\r\n"


# --- fakes --------------------------------------------------------------------
class FakeResolver:
    """Answers with the given lists, in order; the last one repeats."""

    def __init__(self, *answers):
        self.answers = [list(a) for a in answers] or [[]]
        self.calls = []

    async def __call__(self, name):
        self.calls.append(name)
        return self.answers[min(len(self.calls) - 1, len(self.answers) - 1)]


class SlowResolver:
    def __init__(self):
        self.calls = []

    async def __call__(self, name):
        self.calls.append(name)
        await asyncio.sleep(30)
        return [PUB]


class FakeConnect:
    """Connects to a local test server whatever address it is given."""

    def __init__(self, port):
        self.port = port
        self.calls = []

    async def __call__(self, host, port, timeout):
        self.calls.append((host, port))
        return await asyncio.open_connection("127.0.0.1", self.port)


class NoConnect:
    def __init__(self):
        self.calls = []

    async def __call__(self, host, port, timeout):
        self.calls.append((host, port))
        raise OSError("no upstream in this test")


class EchoServer:
    """Accepts connections and echoes every byte back."""

    def __init__(self):
        self.server = None
        self.port = 0
        self.connections = 0

    async def start(self):
        self.server = await asyncio.start_server(self._handle, "127.0.0.1", 0, backlog=256)
        self.port = self.server.sockets[0].getsockname()[1]
        return self

    async def _handle(self, r, w):
        self.connections += 1
        try:
            while True:
                data = await r.read(65536)
                if not data:
                    break
                w.write(data)
                await w.drain()
        except OSError:
            pass
        finally:
            w.close()

    def close(self):
        self.server.close()


class HttpServer:
    """Reads one request head, records it, answers a canned response, closes.

    The canned response says Connection: keep-alive on purpose: the relay must
    still close and must tell the client Connection: close.
    """

    def __init__(self, response=None):
        self.requests = []
        self.response = response or (
            b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nhello"
        )
        self.server = None
        self.port = 0

    async def start(self):
        self.server = await asyncio.start_server(self._handle, "127.0.0.1", 0, backlog=256)
        self.port = self.server.sockets[0].getsockname()[1]
        return self

    async def _handle(self, r, w):
        try:
            head = await r.readuntil(b"\r\n\r\n")
        except (asyncio.IncompleteReadError, ConnectionError):
            w.close()
            return
        self.requests.append(head)
        try:
            w.write(self.response)
            await w.drain()
        except OSError:
            pass
        w.close()

    def close(self):
        self.server.close()


class FlakyAllow:
    """Raises once, then delegates: an exception in one connection."""

    def __init__(self, inner):
        self.inner = inner
        self.calls = 0

    def __len__(self):
        return len(self.inner)

    def allows(self, name):
        self.calls += 1
        if self.calls == 1:
            raise RuntimeError("boom")
        return self.inner.allows(name)


# --- helpers ------------------------------------------------------------------
def make_relay(
    tmp_path, allow_text="example.com\n", resolver=None, connector=None, allow=None, **kw
):
    if allow is None:
        allow = webrelay.AllowList.from_text(allow_text)
    peer_net = kw.pop("peer_net", "127.0.0.0/8")
    return webrelay.Relay(
        "127.0.0.1",
        0,
        allow,
        str(tmp_path / "relay.log"),
        peer_net,
        resolver=resolver or FakeResolver([PUB]),
        connector=connector or NoConnect(),
        **kw,
    )


class Running:
    """Starts the relay on an ephemeral port and shuts it down after."""

    def __init__(self, relay):
        self.relay = relay
        self.port = 0

    async def __aenter__(self):
        await self.relay.start()
        self.port = self.relay.server.sockets[0].getsockname()[1]
        return self

    async def __aexit__(self, *exc):
        await self.relay.shutdown()
        return False


async def ask(port, data, timeout=5.0):
    """Sends raw bytes and reads until the relay closes (it always does)."""
    r, w = await asyncio.open_connection("127.0.0.1", port)
    w.write(data)
    await w.drain()
    try:
        out = await asyncio.wait_for(r.read(), timeout)
    except (TimeoutError, ConnectionResetError):
        out = b""
    w.close()
    return out


async def ask_head(port, data, timeout=5.0):
    """Sends raw bytes and reads one response head; the relay closes after an
    answer, and a head arrives immediately even when a tunnel stays open."""
    r, w = await asyncio.open_connection("127.0.0.1", port)
    w.write(data)
    await w.drain()
    try:
        head = await asyncio.wait_for(r.readuntil(b"\r\n\r\n"), timeout)
    except (TimeoutError, ConnectionResetError, asyncio.IncompleteReadError):
        head = b""
    w.close()
    return head


async def open_tunnel(port, target, timeout=5.0):
    r, w = await asyncio.open_connection("127.0.0.1", port)
    w.write(f"CONNECT {target} HTTP/1.1\r\n\r\n".encode())
    await w.drain()
    head = await asyncio.wait_for(r.readuntil(b"\r\n\r\n"), timeout)
    return r, w, head


def status_of(head: bytes) -> int:
    return int(head.split(b" ", 2)[1])


async def wait_active_zero(relay, timeout=5.0):
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout
    while relay.active != 0 and loop.time() < deadline:
        await asyncio.sleep(0.02)
    return relay.active


def read_log(path):
    return [json.loads(ln) for ln in Path(path).read_text().splitlines() if ln.strip()]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_for_log(path, needle, timeout=15.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists() and needle in path.read_bytes():
            return True
        time.sleep(0.05)
    return False


# --- unit: listen, names, Apple, addresses, allow list ------------------------
def test_check_listen():
    assert str(webrelay.check_listen("127.0.0.1")) == "127.0.0.1"
    assert str(webrelay.check_listen("192.168.77.1")) == "192.168.77.1"
    assert str(webrelay.check_listen("::1")) == "::1"
    for bad in ("0.0.0.0", "::", "8.8.8.8", PUB, "localhost", "example.com", "127.1", "0x7f000001"):
        with pytest.raises(ValueError):
            webrelay.check_listen(bad)


def test_main_exit_2(tmp_path):
    allow = tmp_path / "allow.txt"
    allow.write_text("example.com\n")
    log = tmp_path / "relay.log"
    base = ["--port", "8118", "--allow", str(allow), "--log", str(log)]
    for listen in ("0.0.0.0", "::", "8.8.8.8", "localhost", "example.com"):
        assert webrelay.main(["--listen", listen, *base]) == 2
    assert webrelay.main(["--listen", "127.0.0.1", "--max-seconds", "50401", *base]) == 2
    assert webrelay.main(["--listen", "127.0.0.1", "--max-seconds", "0", *base]) == 2
    assert webrelay.main(["--listen", "127.0.0.1", "--peer-net", "not-a-net", *base]) == 2
    for port in ("0", "70000"):
        assert (
            webrelay.main(
                ["--listen", "127.0.0.1", "--port", port, "--allow", str(allow), "--log", str(log)]
            )
            == 2
        )


@pytest.mark.parametrize(
    "raw,expected",
    [
        ("example.com", "example.com"),
        ("WWW.Example.COM", "www.example.com"),
        ("example.com.", "example.com"),  # ONE trailing dot removed
        ("a.b.c", "a.b.c"),
        ("under_score.example", "under_score.example"),
        ("x" * 63 + ".com", "x" * 63 + ".com"),
    ],
)
def test_check_name_accepts(raw, expected):
    assert webrelay.check_name(raw) == expected


def test_check_name_253_characters():
    name = ".".join(["a" * 63, "b" * 63, "c" * 63, "d" * 61])
    assert len(name) == 253
    assert webrelay.check_name(name) == name
    assert webrelay.check_name(name + "e") is None  # 254 is refused


@pytest.mark.parametrize(
    "raw",
    [
        "127.0.0.1",
        "2130706433",
        "0x7f000001",
        "0177.0.0.1",
        "[::1]",
        "127.1",
        "example.0x7f",  # hexadecimal last label
        "example.123",  # last label without a letter
        "exa mple.com",
        "example..com",
        ".example.com",
        "example.com..",  # only ONE trailing dot is removed
        "a" * 64 + ".com",  # label too long
        "a" * 250 + ".com",  # name too long (254)
        "exámple.com",  # not ASCII
        "",
        ".",
        "example.com:443",
    ],
)
def test_check_name_refuses(raw):
    assert webrelay.check_name(raw) is None


@pytest.mark.parametrize(
    "raw",
    [
        "apple.com",
        "APPLE.com.",
        "www.Apple.COM",
        "apple.com.",
        "icloud.com",
        "a.b.icloud.com",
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
        "x.apple",
        "beats",
        "foo.beats",
        "apple",
    ],
)
def test_apple_names_refused(raw):
    name = webrelay.check_name(raw)
    assert name is not None
    assert webrelay.is_apple(name)


def test_pineapple_is_not_apple():
    assert webrelay.check_name("pineapple.com") == "pineapple.com"
    for name in ("pineapple.com", "myapple.com", "apple.com.evil.com", "beatswork.com"):
        assert not webrelay.is_apple(name)


@pytest.mark.parametrize("addr", [PUB, "8.8.8.8", "2606:2800:220:1:248:1893:25c8:1946"])
def test_address_ok_accepts(addr):
    assert webrelay.address_ok(ipaddress.ip_address(addr))


@pytest.mark.parametrize(
    "addr",
    [
        "192.168.1.5",
        "10.0.0.1",
        "127.0.0.1",
        "169.254.1.1",
        "0.0.0.0",
        "224.0.0.1",
        "240.0.0.1",  # multicast, reserved
        "17.253.144.10",
        "17.0.0.1",  # Apple's own network
        "::1",
        "::",
        "::ffff:192.168.1.5",
        "::ffff:8.8.8.8",  # mapped, even of a public IP
        "::8.8.8.8",  # IPv4-compatible
        "2002::1",  # 6to4
        "2001::1",  # Teredo
        "64:ff9b::1",  # NAT64
        "2620:149::1",
        "2a01:b740::1",
        "2403:300::1",  # Apple's own networks
        "fe80::1",
        "ff02::1",
    ],
)
def test_address_ok_refuses(addr):
    assert not webrelay.address_ok(ipaddress.ip_address(addr))


def test_allow_list_semantics():
    allow = webrelay.AllowList.from_text(
        "# comment\n\nexample.com\n.wikipedia.org\nNews.YCombinator.COM.\n"
    )
    assert len(allow) == 3
    assert allow.allows("example.com")
    assert not allow.allows("www.example.com")  # an entry is that name only
    assert allow.allows("wikipedia.org")
    assert allow.allows("en.wikipedia.org")
    assert allow.allows("a.b.wikipedia.org")
    assert not allow.allows("wikipedia.org.evil.com")
    assert not allow.allows("notwikipedia.org")
    assert allow.allows("news.ycombinator.com")  # lowercased, one trailing dot removed
    assert not allow.allows("www.news.ycombinator.com")


def test_allow_night_file():
    exact = [
        "example.com",
        "news.ycombinator.com",
        "ajax.googleapis.com",
        "fonts.googleapis.com",
        "fonts.gstatic.com",
    ]
    suffix = [
        "wikipedia.org",
        "wikimedia.org",
        "mediawiki.org",
        "python.org",
        "kernel.org",
        "debian.org",
        "raspberrypi.com",
        "mozilla.org",
        "w3.org",
        "gnu.org",
        "openstreetmap.org",
        "github.com",
        "githubassets.com",
        "githubusercontent.com",
        "badssl.com",
        "iana.org",
    ]
    allow = webrelay.AllowList.from_text(ALLOW_NIGHT.read_text())
    assert len(allow) == len(exact) + len(suffix) == 21
    for name in exact:
        assert allow.allows(name)
        assert not allow.allows("www." + name)
    for domain in suffix:
        assert allow.allows(domain)
        assert allow.allows("www." + domain)
        assert allow.allows("a.b." + domain)
        assert not allow.allows(domain + ".evil.com")
        assert not allow.allows("not" + domain)


# --- integration: tunnels, forwarding, refusals --------------------------------
def test_connect_tunnel_echo_halfclose_and_connect_by_number(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        connector = FakeConnect(echo.port)
        relay = make_relay(tmp_path, connector=connector)
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.write(b"ping")
            await w.drain()
            assert await asyncio.wait_for(r.readexactly(4), 5) == b"ping"
            w.write_eof()  # half-close: propagated upstream, the echo still comes back
            assert await asyncio.wait_for(r.read(), 5) == b""
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        # connected to the checked address by number, never by name
        assert connector.calls == [(PUB, 443)]
        log = read_log(tmp_path / "relay.log")
        opened = [e for e in log if e.get("event") == "open"]
        closed = [e for e in log if e.get("event") == "close"]
        assert opened and opened[0]["host"] == "example.com"
        assert opened[0]["port"] == 443 and opened[0]["method"] == "CONNECT"
        assert closed and closed[0]["up"] >= 4 and closed[0]["down"] >= 4
        assert closed[0]["reason"] == "eof" and "ms" in closed[0]

    asyncio.run(scenario())


def test_get_origin_form_host_headers_and_log(tmp_path):
    async def scenario():
        http = await HttpServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(http.port))
        async with Running(relay) as run:
            resp = await ask(
                run.port,
                b"GET http://example.com/secret-path-xyz?topsecret=42 HTTP/1.1\r\n"
                b"Host: evil.example\r\n"
                b"X-Test: yes\r\n"
                b"Proxy-Connection: keep-alive\r\n"
                b"Proxy-Authorization: secret\r\n"
                b"Connection: keep-alive, X-Foo\r\n"
                b"X-Foo: bar\r\n"
                b"\r\n",
            )
            assert resp.startswith(b"HTTP/1.1 200")
            assert resp.endswith(b"hello")
            assert b"Connection: close" in resp  # forced toward the client too
            assert await wait_active_zero(relay) == 0
        http.close()
        assert len(http.requests) == 1
        head = http.requests[0]
        lines = head.split(b"\r\n")
        assert lines[0] == b"GET /secret-path-xyz?topsecret=42 HTTP/1.1"  # origin form
        assert b"Host: example.com" in lines  # the checked name, never the client's
        assert b"Host: evil.example" not in head
        assert b"X-Test: yes" in lines  # end-to-end headers survive
        assert b"Proxy-Connection" not in head
        assert b"Proxy-Authorization" not in head
        assert b"X-Foo" not in head  # named by the Connection header
        assert head.count(b"Connection:") == 1
        assert b"Connection: close" in head  # ...and toward the origin
        # the log never carries the path, the query, a header or the content
        raw = (tmp_path / "relay.log").read_bytes()
        assert b"secret-path-xyz" not in raw
        assert b"topsecret" not in raw
        assert b"evil.example" not in raw
        assert b"X-Test" not in raw
        assert b"Proxy-Authorization" not in raw
        assert b"hello" not in raw
        log = read_log(tmp_path / "relay.log")
        closed = [e for e in log if e.get("event") == "close" and e.get("method") == "GET"]
        assert closed and closed[0]["host"] == "example.com" and closed[0]["port"] == 80
        assert closed[0]["up"] > 0 and closed[0]["down"] > 0

    asyncio.run(scenario())


def test_head_forwarded(tmp_path):
    async def scenario():
        http = await HttpServer(
            response=b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n"
        ).start()
        relay = make_relay(tmp_path, connector=FakeConnect(http.port))
        async with Running(relay) as run:
            resp = await ask(run.port, b"HEAD http://example.com/some-path HTTP/1.1\r\n\r\n")
            assert resp.startswith(b"HTTP/1.1 200")
            assert b"Connection: close" in resp
        http.close()
        assert http.requests[0].split(b"\r\n")[0] == b"HEAD /some-path HTTP/1.1"

    asyncio.run(scenario())


@pytest.mark.parametrize("method", [b"POST", b"PUT", b"OPTIONS", b"DELETE", b"get", b"CONNECTX"])
def test_other_methods_405(tmp_path, method):
    async def scenario():
        relay = make_relay(tmp_path)
        async with Running(relay) as run:
            resp = await ask(run.port, method + b" http://example.com/ HTTP/1.1\r\n\r\n")
            assert status_of(resp) == 405
            assert b"Allow: CONNECT, GET, HEAD" in resp
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "method" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


def test_port_check(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        http = await HttpServer().start()
        connector = FakeConnect(echo.port)
        relay = make_relay(tmp_path, connector=connector)
        async with Running(relay) as run:
            for target in ("example.com:22", "example.com:8080", "example.com:1"):
                resp = await ask_head(run.port, f"CONNECT {target} HTTP/1.1\r\n\r\n".encode())
                assert status_of(resp) == 403, target
            for url in ("http://example.com:22/", "http://example.com:8080/"):
                resp = await ask_head(run.port, f"GET {url} HTTP/1.1\r\n\r\n".encode())
                assert status_of(resp) == 403, url
            # malformed targets are 400, not 403
            assert (
                status_of(await ask_head(run.port, b"CONNECT example.com HTTP/1.1\r\n\r\n")) == 400
            )
            assert (
                status_of(await ask_head(run.port, b"CONNECT example.com:abc HTTP/1.1\r\n\r\n"))
                == 400
            )
            # 80 and 443 are allowed, for both
            relay.connector = FakeConnect(echo.port)
            _, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.close()
            _, w, head = await open_tunnel(run.port, "example.com:80")
            assert status_of(head) == 200
            w.close()
            relay.connector = FakeConnect(http.port)
            assert (
                status_of(await ask(run.port, b"GET http://example.com/ HTTP/1.1\r\n\r\n")) == 200
            )
            assert (
                status_of(await ask(run.port, b"GET http://example.com:443/ HTTP/1.1\r\n\r\n"))
                == 200
            )
            assert await wait_active_zero(relay) == 0
        echo.close()
        http.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "port" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


@pytest.mark.parametrize(
    "name", ["127.0.0.1", "2130706433", "0x7f000001", "0177.0.0.1", "[::1]", "127.1"]
)
def test_ip_forms_refused_without_resolution(tmp_path, name):
    async def scenario():
        resolver = FakeResolver([PUB])
        connector = NoConnect()
        relay = make_relay(tmp_path, resolver=resolver, connector=connector)
        async with Running(relay) as run:
            resp = await ask(run.port, f"CONNECT {name}:443 HTTP/1.1\r\n\r\n".encode())
            assert status_of(resp) == 403, name
            resp = await ask(run.port, f"GET http://{name}/ HTTP/1.1\r\n\r\n".encode())
            assert status_of(resp) == 403, name
        assert resolver.calls == []  # no resolution is even tried
        assert connector.calls == []
        log = read_log(tmp_path / "relay.log")
        assert all(e.get("reason") == "name" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


def test_apple_refused_even_when_listed(tmp_path):
    async def scenario():
        resolver = FakeResolver([PUB])
        relay = make_relay(
            tmp_path,
            allow_text="apple.com\n.icloud.com\nexample.com\n",
            resolver=resolver,
        )
        async with Running(relay) as run:
            for target in (
                "apple.com:443",
                "APPLE.com.:443",
                "www.Apple.COM:443",
                "apple.com.:443",
                "x.icloud.com:443",
            ):
                resp = await ask(run.port, f"CONNECT {target} HTTP/1.1\r\n\r\n".encode())
                assert status_of(resp) == 403, target
            # pineapple.com is not apple.com (label boundary): simply not listed
            resp = await ask(run.port, b"CONNECT pineapple.com:443 HTTP/1.1\r\n\r\n")
            assert status_of(resp) == 403
        assert resolver.calls == []  # refused before the list, before any resolution
        log = read_log(tmp_path / "relay.log")
        reasons = [e.get("reason") for e in log if e.get("event") == "deny"]
        assert reasons.count("apple") == 5
        assert reasons.count("allow") == 1  # pineapple.com
        # the log carries the name after checking: lowercased, one dot removed
        hosts = [e["host"] for e in log if e.get("event") == "deny" and "host" in e]
        assert "apple.com" in hosts
        assert "www.apple.com" in hosts
        assert "x.icloud.com" in hosts

    asyncio.run(scenario())


def test_default_deny(tmp_path):
    async def scenario():
        resolver = FakeResolver([PUB])
        relay = make_relay(tmp_path, resolver=resolver)
        async with Running(relay) as run:
            assert (
                status_of(await ask(run.port, b"CONNECT unlisted.example:443 HTTP/1.1\r\n\r\n"))
                == 403
            )
            assert (
                status_of(await ask(run.port, b"GET http://unlisted.example/ HTTP/1.1\r\n\r\n"))
                == 403
            )
        assert resolver.calls == []
        log = read_log(tmp_path / "relay.log")
        assert all(e.get("reason") == "allow" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


@pytest.mark.parametrize(
    "answers",
    [
        ["192.168.1.5"],  # a listed name resolving to a private address
        ["::ffff:192.168.1.5"],  # IPv4-mapped
        [PUB, "192.168.1.5"],  # one public AND one private
        ["17.253.144.10"],  # Apple's own network
        ["224.0.0.1"],  # multicast
        ["::1"],
        ["::8.8.8.8"],  # IPv4-compatible
        ["2002::1"],  # 6to4
        ["2001::1"],  # Teredo
        ["64:ff9b::1"],  # NAT64
        ["2620:149::1"],  # Apple's own IPv6 network
        ["not-an-ip"],  # unparseable
        [],  # empty answer
    ],
)
def test_bad_resolutions_refused(tmp_path, answers):
    async def scenario():
        resolver = FakeResolver(answers)
        connector = NoConnect()
        relay = make_relay(tmp_path, resolver=resolver, connector=connector)
        async with Running(relay) as run:
            resp = await ask(run.port, CONNECT_REQ)
            assert status_of(resp) == 403, answers
        assert connector.calls == []  # never connected anywhere
        log = read_log(tmp_path / "relay.log")
        denies = [e for e in log if e.get("event") == "deny"]
        assert denies and denies[-1]["reason"] in ("address", "resolve")

    asyncio.run(scenario())


def test_rebinding_connects_to_the_first_checked_address(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        # the second answer would be evil; the relay must never ask twice
        resolver = FakeResolver([PUB], ["127.0.0.1"])
        connector = FakeConnect(echo.port)
        relay = make_relay(tmp_path, resolver=resolver, connector=connector)
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.write(b"ping")
            await w.drain()
            assert await asyncio.wait_for(r.readexactly(4), 5) == b"ping"
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        assert resolver.calls == ["example.com"]  # resolved exactly once
        assert connector.calls == [(PUB, 443)]  # the first, checked address, by number

    asyncio.run(scenario())


def test_resolution_timeout(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path, resolver=SlowResolver(), resolve_timeout=0.2)
        async with Running(relay) as run:
            t0 = time.monotonic()
            resp = await ask(run.port, CONNECT_REQ)
            assert status_of(resp) == 403
            assert time.monotonic() - t0 < 5
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "resolve" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


def test_connect_failure_502(tmp_path):
    async def scenario():
        connector = NoConnect()
        relay = make_relay(tmp_path, connector=connector)
        async with Running(relay) as run:
            resp = await ask(run.port, CONNECT_REQ)
            assert status_of(resp) == 502
        assert connector.calls == [(PUB, 443)]  # tried the checked address, by number
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("event") == "error" and e.get("reason") == "connect" for e in log)

    asyncio.run(scenario())


def test_peer_outside_net_closed_at_once(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path, peer_net="192.168.77.0/24")  # excludes 127.0.0.1
        async with Running(relay) as run:
            r, w = await asyncio.open_connection("127.0.0.1", run.port)
            w.write(CONNECT_REQ)
            await w.drain()
            try:
                out = await asyncio.wait_for(r.read(), 3)
            except ConnectionResetError:
                out = b""
            assert out == b""  # no answer, closed at once
            w.close()
            assert await wait_active_zero(relay) == 0
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "peer" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


def test_request_cut_in_the_middle(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path)
        async with Running(relay) as run:
            r, w = await asyncio.open_connection("127.0.0.1", run.port)
            w.write(b"GET http://example.com/ HT")  # cut in the middle of the head
            await w.drain()
            w.close()
            assert await wait_active_zero(relay) == 0  # no leak
            # no answer was owed, and the relay still serves
            assert (
                status_of(await ask(run.port, b"CONNECT nope.example:443 HTTP/1.1\r\n\r\n")) == 403
            )
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "cut" for e in log if e.get("event") == "close")

    asyncio.run(scenario())


def test_slow_head(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path, head_timeout=0.3)
        async with Running(relay) as run:
            r, w = await asyncio.open_connection("127.0.0.1", run.port)
            w.write(b"GET http://example.com/ HTTP/1.1\r\n")  # partial, then silence
            await w.drain()
            try:
                out = await asyncio.wait_for(r.read(), 5)
            except ConnectionResetError:
                out = b""
            assert out == b""  # given up, no answer
            w.close()
            assert await wait_active_zero(relay) == 0
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "head-timeout" for e in log if e.get("event") == "close")

    asyncio.run(scenario())


def test_head_too_large(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path)
        async with Running(relay) as run:
            resp = await ask(run.port, b"A" * 20000)  # no separator, over 16 KiB
            assert status_of(resp) == 400
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "head-too-large" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


@pytest.mark.parametrize(
    "head",
    [
        b"GET http://example.com/ HTTP/1.1\r\nX-A: b\rc: d\r\n\r\n",  # bare CR
        b"GET http://example.com/ HTTP/1.1\r\nX-A: b\x00c\r\n\r\n",  # NUL
        b"GET http://example.com/ HTTP/1.1\r\nX-A: b\r\n c\r\n\r\n",  # folded line
        b"GET http://example.com/ HTTP/1.1\r\nBad Header\r\n\r\n",  # no colon
        b"GET http://example.com/ HTTP/1.1\r\nX-A b\r\n\r\n",  # no colon either
        b"GET  http://example.com/ HTTP/1.1\r\n\r\n",  # bad request line
        b"GET http://example.com/ HTTP/2.0\r\n\r\n",  # bad version
    ],
)
def test_bad_heads_400(tmp_path, head):
    async def scenario():
        relay = make_relay(tmp_path)
        async with Running(relay) as run:
            resp = await ask(run.port, head)
            assert status_of(resp) == 400

    asyncio.run(scenario())


def test_get_body_rules(tmp_path):
    async def scenario():
        http = await HttpServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(http.port))
        async with Running(relay) as run:
            resp = await ask(
                run.port, b"GET http://example.com/ HTTP/1.1\r\nContent-Length: 5\r\n\r\n"
            )
            assert status_of(resp) == 400
            resp = await ask(
                run.port, b"GET http://example.com/ HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            )
            assert status_of(resp) == 400
            resp = await ask(
                run.port, b"GET http://example.com/ HTTP/1.1\r\nContent-Length: 0\r\n\r\n"
            )
            assert status_of(resp) == 200  # Content-Length: 0 is allowed
        http.close()
        assert len(http.requests) == 1
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "body-not-allowed" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


# --- bounds --------------------------------------------------------------------
def test_two_hundred_connections_at_once(tmp_path):
    async def scenario():
        assert webrelay.MAX_CONNECTIONS == 160
        echo = await EchoServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port))
        async with Running(relay) as run:

            async def one(i):
                r, w = await asyncio.open_connection("127.0.0.1", run.port)
                w.write(CONNECT_REQ)
                await w.drain()
                head = await asyncio.wait_for(r.readuntil(b"\r\n\r\n"), 15)
                return r, w, status_of(head)

            # Pace the SYNs in waves: macOS clamps the accept queue to
            # kern.ipc.somaxconn (128 here) and RSTs the excess, whatever the
            # requested backlog.  All 200 connections stay open at once, which
            # is what the 160-connection bound is about.
            sem = asyncio.Semaphore(32)

            async def one_paced(i):
                async with sem:
                    return await one(i)

            results = await asyncio.gather(*(one_paced(i) for i in range(200)))
            statuses = [s for _, _, s in results]
            assert statuses.count(200) == 160
            assert statuses.count(503) == 40
            for _, w, _ in results:
                w.close()
            assert await wait_active_zero(relay, timeout=10) == 0
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert sum(1 for e in log if e.get("reason") == "max-connections") == 40

    asyncio.run(scenario())


def test_idle_timeout_ends_tunnel(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port), idle_timeout=0.3)
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            try:
                rest = await asyncio.wait_for(r.read(), 5)  # not a byte either way
            except ConnectionResetError:
                rest = b""
            assert rest == b""
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "idle" for e in log if e.get("event") == "close")

    asyncio.run(scenario())


def test_connection_byte_limit(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port), conn_max_bytes=100)
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.write(b"x" * 200)  # over the 100-byte per-connection bound
            await w.drain()
            with suppress(ConnectionResetError, TimeoutError):
                await asyncio.wait_for(r.read(), 5)
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "conn-bytes" for e in log if e.get("event") == "close")

    asyncio.run(scenario())


def test_connection_time_limit(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        relay = make_relay(
            tmp_path,
            connector=FakeConnect(echo.port),
            conn_max_seconds=0.3,
            idle_timeout=30.0,
        )
        async with Running(relay) as run:
            t0 = time.monotonic()
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            with suppress(ConnectionResetError, TimeoutError):
                await asyncio.wait_for(r.read(), 5)
            assert time.monotonic() - t0 < 5
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "conn-time" for e in log if e.get("event") == "close")

    asyncio.run(scenario())


def test_total_byte_budget_then_503(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        resolver = FakeResolver([PUB])
        relay = make_relay(
            tmp_path, resolver=resolver, connector=FakeConnect(echo.port), total_max_bytes=100
        )
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.write(b"x" * 200)  # 400 bytes through, over the 100-byte run budget
            await w.drain()
            assert await asyncio.wait_for(r.readexactly(200), 5) == b"x" * 200  # the echo
            w.close()
            assert await wait_active_zero(relay) == 0
            calls_before = len(resolver.calls)
            resp = await ask(run.port, CONNECT_REQ)  # every request now gets 503
            assert status_of(resp) == 503
            assert len(resolver.calls) == calls_before  # refused before resolving
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("reason") == "total-bytes" for e in log if e.get("event") == "deny")

    asyncio.run(scenario())


def test_log_stops_growing_at_its_limit(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path, log_max_bytes=2000)
        log_path = tmp_path / "relay.log"
        async with Running(relay) as run:
            for _ in range(30):
                resp = await ask(run.port, b"CONNECT nope.example:443 HTTP/1.1\r\n\r\n")
                assert status_of(resp) == 403
            raw1 = log_path.read_bytes()
            assert b"log-full" in raw1  # one last line says so
            for _ in range(10):
                resp = await ask(run.port, b"CONNECT nope.example:443 HTTP/1.1\r\n\r\n")
                assert status_of(resp) == 403  # the relay goes on
            assert log_path.read_bytes() == raw1  # the log stopped growing

    asyncio.run(scenario())


def test_log_mode_and_fields(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port))
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.close()
            await ask(run.port, b"CONNECT nope.example:443 HTTP/1.1\r\n\r\n")
            assert await wait_active_zero(relay) == 0
        echo.close()
        mode = stat.S_IMODE((tmp_path / "relay.log").stat().st_mode)
        assert mode == 0o600
        log = read_log(tmp_path / "relay.log")
        events = {e["event"] for e in log}
        assert events <= {"start", "open", "deny", "close", "error", "stop"}
        assert {"start", "open", "deny", "close", "stop"} <= events
        for e in log:
            assert "t" in e and "event" in e
            datetime.fromisoformat(e["t"])
        start = next(e for e in log if e["event"] == "start")
        assert start["listen"].startswith("127.0.0.1:")
        assert start["names"] == 1 and "limits" in start
        stop = next(e for e in log if e["event"] == "stop")
        assert {"conns", "denied", "up", "down", "ms"} <= set(stop)

    asyncio.run(scenario())


def test_exception_in_one_connection_never_stops_the_relay(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        allow = FlakyAllow(webrelay.AllowList.from_text("example.com\n"))
        relay = make_relay(tmp_path, allow=allow, connector=FakeConnect(echo.port))
        async with Running(relay) as run:
            resp = await ask(run.port, CONNECT_REQ)  # the first allows() raises
            assert resp == b""  # that connection dies without an answer
            assert await wait_active_zero(relay) == 0
            r, w, head = await open_tunnel(run.port, "example.com:443")  # the relay lives
            assert status_of(head) == 200
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(
            e.get("event") == "error" and e.get("reason") == "exception:RuntimeError" for e in log
        )

    asyncio.run(scenario())


def test_self_stop(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port), max_seconds=0.6)
        task = asyncio.create_task(relay.run())
        for _ in range(100):
            if relay.server is not None:
                break
            await asyncio.sleep(0.02)
        port = relay.server.sockets[0].getsockname()[1]
        r, w, head = await open_tunnel(port, "example.com:443")
        assert status_of(head) == 200
        t0 = time.monotonic()
        await asyncio.wait_for(task, 10)  # returns when the relay stops itself
        assert 0.3 <= time.monotonic() - t0 < 8
        try:
            rest = await asyncio.wait_for(r.read(), 5)
        except ConnectionResetError:
            rest = b""
        assert rest == b""  # the open connection was closed with the relay
        w.close()
        assert await wait_active_zero(relay) == 0
        with pytest.raises(OSError):
            await asyncio.open_connection("127.0.0.1", port)  # listener closed
        echo.close()
        log = read_log(tmp_path / "relay.log")
        assert any(e.get("event") == "stop" for e in log)

    asyncio.run(scenario())


# --- the command line, in a subprocess ----------------------------------------
def run_cli(args, timeout=30):
    return subprocess.run(
        [sys.executable, str(RELAY_PY), *args], capture_output=True, timeout=timeout
    )


def test_cli_exit_2(tmp_path):
    allow = tmp_path / "allow.txt"
    allow.write_text("example.com\n")
    log = tmp_path / "relay.log"
    base = ["--port", "8118", "--allow", str(allow), "--log", str(log)]
    proc = run_cli(["--listen", "8.8.8.8", *base])
    assert proc.returncode == 2
    assert b"private or loopback" in proc.stderr
    proc = run_cli(["--listen", "0.0.0.0", *base])
    assert proc.returncode == 2
    proc = run_cli(["--listen", "localhost", *base])
    assert proc.returncode == 2
    proc = run_cli(["--listen", "127.0.0.1", "--max-seconds", "50401", *base])
    assert proc.returncode == 2
    assert b"max-seconds" in proc.stderr


def start_cli(tmp_path, extra):
    allow = tmp_path / "allow.txt"
    allow.write_text("example.com\n")
    log = tmp_path / "relay.log"
    port = free_port()
    proc = subprocess.Popen(
        [
            sys.executable,
            str(RELAY_PY),
            "--listen",
            "127.0.0.1",
            "--port",
            str(port),
            "--allow",
            str(allow),
            "--log",
            str(log),
            "--peer-net",
            "127.0.0.0/8",
            *extra,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return proc, log, port


@pytest.mark.parametrize("sig", [signal.SIGTERM, signal.SIGINT])
def test_cli_signal_exits_zero(tmp_path, sig):
    proc, log, _ = start_cli(tmp_path, ["--max-seconds", "60"])
    try:
        assert wait_for_log(log, b'"event": "start"')
        proc.send_signal(sig)
        assert proc.wait(timeout=15) == 0
        assert b'"event": "stop"' in log.read_bytes()
    finally:
        if proc.poll() is None:
            proc.kill()


def test_cli_self_stop(tmp_path):
    proc, log, _ = start_cli(tmp_path, ["--max-seconds", "1"])
    try:
        t0 = time.monotonic()
        assert proc.wait(timeout=30) == 0
        assert time.monotonic() - t0 >= 0.9  # it really waited
        assert b'"event": "stop"' in log.read_bytes()
    finally:
        if proc.poll() is None:
            proc.kill()


# --- the bounds as constants, and the remaining behaviours --------------------
def test_bounds_constants():
    """The bounds the task fixes, as constants at the top of the file."""
    assert webrelay.HEAD_MAX == 16 * 1024
    assert webrelay.HEAD_TIMEOUT == 10.0
    assert webrelay.RESOLVE_TIMEOUT == 5.0
    assert webrelay.CONNECT_TIMEOUT == 10.0
    assert webrelay.IDLE_TIMEOUT == 120.0
    assert webrelay.CONN_MAX_SECONDS == 3600.0
    assert webrelay.CONN_MAX_BYTES == 256 * 1024 * 1024
    assert webrelay.TOTAL_MAX_BYTES == 8 * 1024**3
    assert webrelay.MAX_CONNECTIONS == 160
    assert webrelay.LOG_MAX_BYTES == 32 * 1024 * 1024
    assert webrelay.DEFAULT_MAX_SECONDS == 50400
    assert webrelay.MAX_MAX_SECONDS == 50400
    assert webrelay.ALLOWED_PORTS == (80, 443)


class FailHostConnect:
    """Fails for one address, connects to a local test server for the others."""

    def __init__(self, port, fail_host):
        self.port = port
        self.fail_host = fail_host
        self.calls = []

    async def __call__(self, host, port, timeout):
        self.calls.append((host, port))
        if host == self.fail_host:
            raise OSError("no route to host")
        return await asyncio.open_connection("127.0.0.1", self.port)


def test_addresses_tried_in_order(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        resolver = FakeResolver(["8.8.8.8", PUB])
        connector = FailHostConnect(echo.port, "8.8.8.8")
        relay = make_relay(tmp_path, resolver=resolver, connector=connector)
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        # the first address failed, the second was tried, by number, in order
        assert connector.calls == [("8.8.8.8", 443), (PUB, 443)]

    asyncio.run(scenario())


def test_refused_host_is_sanitized_in_the_log(tmp_path):
    async def scenario():
        relay = make_relay(tmp_path)
        async with Running(relay) as run:
            resp = await ask(run.port, b'CONNECT evil"><script>.com:443 HTTP/1.1\r\n\r\n')
            assert status_of(resp) == 403
            resp = await ask(run.port, b"CONNECT " + b"a" * 150 + b".com:443 HTTP/1.1\r\n\r\n")
            assert status_of(resp) == 403
        log = read_log(tmp_path / "relay.log")
        hosts = [e["host"] for e in log if e.get("event") == "deny" and "host" in e]
        assert "evil???script?.com" in hosts  # everything outside [A-Za-z0-9._:-] is '?'
        assert "a" * 100 in hosts  # truncated to 100 characters
        for h in hosts:
            assert re.fullmatch(r"[A-Za-z0-9._:-?]{1,100}", h)  # '?' is the replacement

    asyncio.run(scenario())


def test_slow_client_does_not_block_others(tmp_path):
    """Backpressure: a client that does not read must not stall the relay,
    and everything it sent still arrives intact when it reads."""

    async def scenario():
        echo = await EchoServer().start()
        http = await HttpServer().start()
        relay = make_relay(tmp_path, connector=FakeConnect(echo.port))
        async with Running(relay) as run:
            ra, wa, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            payload = b"y" * (256 * 1024)
            wa.write(payload)
            with suppress(TimeoutError):
                await asyncio.wait_for(wa.drain(), 2)  # may back up: A does not read yet
            relay.connector = FakeConnect(http.port)
            t0 = time.monotonic()
            resp = await ask(run.port, b"GET http://example.com/ HTTP/1.1\r\n\r\n", timeout=10)
            assert status_of(resp) == 200  # B is served while A holds the tunnel
            assert time.monotonic() - t0 < 10
            got = b""
            while len(got) < len(payload):  # A reads now: all of it arrives intact
                chunk = await asyncio.wait_for(ra.read(65536), 10)
                if not chunk:
                    break
                got += chunk
            assert got == payload
            wa.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        http.close()

    asyncio.run(scenario())


# --- --open mode, caching, happy eyeballs, TCP_NODELAY, duplex drain ----------
def test_open_mode_bounds_and_constants(tmp_path):
    assert webrelay.OPEN_CONN_MAX_BYTES == 4 * 1024**3
    assert webrelay.OPEN_TOTAL_MAX_BYTES == 64 * 1024**3
    assert webrelay.OPEN_MAX_CONNECTIONS == 512
    assert webrelay.DNS_CACHE_TTL == 60.0
    assert webrelay.DNS_CACHE_MAX == 512
    assert webrelay.HAPPY_EYEBALLS_DELAY == 0.25

    allow_dir = tmp_path / "allow"
    allow_dir.mkdir()
    allow_relay = make_relay(allow_dir)
    allow_relay.log.close()
    assert allow_relay.max_connections == 160
    assert allow_relay.conn_max_bytes == 256 * 1024**2
    assert allow_relay.total_max_bytes == 8 * 1024**3

    open_dir = tmp_path / "open"
    open_dir.mkdir()
    open_relay = webrelay.Relay(
        "127.0.0.1",
        0,
        None,
        str(open_dir / "relay.log"),
        "127.0.0.0/8",
        open_mode=True,
        resolver=FakeResolver([PUB]),
        connector=NoConnect(),
    )
    open_relay.log.close()
    assert open_relay.max_connections == 512
    assert open_relay.conn_max_bytes == 4 * 1024**3
    assert open_relay.total_max_bytes == 64 * 1024**3

    with pytest.raises(ValueError):
        webrelay.Relay(
            "127.0.0.1",
            0,
            webrelay.AllowList.from_text("example.com\n"),
            str(open_dir / "bad.log"),
            "127.0.0.0/8",
            open_mode=True,
        )


def test_open_mode_cli_and_mutual_exclusion(tmp_path):
    allow = tmp_path / "allow.txt"
    allow.write_text("example.com\n")
    log = tmp_path / "relay.log"
    base = ["--listen", "127.0.0.1", "--port", "8118", "--log", str(log)]
    # Neither --open nor --allow
    assert webrelay.main(base) == 2
    # Both --open and --allow exclude each other
    assert webrelay.main([*base, "--open", "--allow", str(allow)]) == 2

    proc = run_cli([*base, "--open", "--allow", str(allow)])
    assert proc.returncode == 2
    assert b"exclude each other" in proc.stderr

    # Subprocess with --open starts, logs "open" in start event, exits 0 on SIGTERM
    port = free_port()
    cli_log = tmp_path / "open_cli.log"
    sub = subprocess.Popen(
        [
            sys.executable,
            str(RELAY_PY),
            "--listen",
            "127.0.0.1",
            "--port",
            str(port),
            "--open",
            "--log",
            str(cli_log),
            "--peer-net",
            "127.0.0.0/8",
            "--max-seconds",
            "60",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        assert wait_for_log(cli_log, b'"event": "start"')
        sub.send_signal(signal.SIGTERM)
        assert sub.wait(timeout=15) == 0
        lines = cli_log.read_text().splitlines()
        start = json.loads(lines[0])
        assert start["event"] == "start"
        assert start["mode"] == "open"
        assert "open" in lines[0]
        assert start["limits"]["connections"] == 512
        assert start["limits"]["conn"][1] == 4 * 1024**3
        assert start["limits"]["total_bytes"] == 64 * 1024**3
    finally:
        if sub.poll() is None:
            sub.kill()


def test_open_mode_allows_unlisted_and_still_enforces_rules(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        http = await HttpServer().start()
        resolver = FakeResolver([PUB])
        relay = webrelay.Relay(
            "127.0.0.1",
            0,
            None,
            str(tmp_path / "relay.log"),
            "127.0.0.0/8",
            open_mode=True,
            resolver=resolver,
            connector=FakeConnect(echo.port),
        )
        async with Running(relay) as run:
            # Unlisted public site passes (CONNECT and GET)
            r, w, head = await open_tunnel(run.port, "any-unlisted-site.example:443")
            assert status_of(head) == 200
            w.write(b"ok")
            await w.drain()
            assert await asyncio.wait_for(r.readexactly(2), 5) == b"ok"
            w.close()

            relay.connector = FakeConnect(http.port)
            resp = await ask(run.port, b"GET http://another.unlisted.example/ HTTP/1.1\r\n\r\n")
            assert status_of(resp) == 200

            # Apple names still refused before resolution
            calls_before = len(resolver.calls)
            for target in ("apple.com:443", "a.icloud.com:443", "x.apple:443", "y.beats:443"):
                resp = await ask(run.port, f"CONNECT {target} HTTP/1.1\r\n\r\n".encode())
                assert status_of(resp) == 403, target
            assert len(resolver.calls) == calls_before

            # Ports other than 80 and 443 still refused
            for target in ("any-unlisted-site.example:22", "any-unlisted-site.example:8080"):
                resp = await ask(run.port, f"CONNECT {target} HTTP/1.1\r\n\r\n".encode())
                assert status_of(resp) == 403, target

            # Private address, Apple network, and mixed public+private list all refused
            for idx, bad_addrs in enumerate(
                (
                    ["192.168.1.5"],
                    ["10.0.0.1"],
                    ["17.253.144.10"],
                    ["2403:300::1"],
                    [PUB, "192.168.1.5"],
                )
            ):
                relay.resolver = FakeResolver(bad_addrs)
                resp = await ask(
                    run.port, f"CONNECT bad{idx}.example:443 HTTP/1.1\r\n\r\n".encode()
                )
                assert status_of(resp) == 403, bad_addrs

            assert await wait_active_zero(relay) == 0
        echo.close()
        http.close()

        log = read_log(tmp_path / "relay.log")
        start = next(e for e in log if e["event"] == "start")
        assert start["mode"] == "open"
        denies = [e["reason"] for e in log if e.get("event") == "deny"]
        assert denies.count("apple") == 4
        assert denies.count("port") == 2
        assert denies.count("address") == 5

    asyncio.run(scenario())


def test_dns_cache_dedup_expiry_and_eviction(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        calls = []

        async def slow_once_resolver(name):
            calls.append(name)
            await asyncio.sleep(0.05)
            return [PUB]

        relay = webrelay.Relay(
            "127.0.0.1",
            0,
            None,
            str(tmp_path / "relay.log"),
            "127.0.0.0/8",
            open_mode=True,
            resolver=slow_once_resolver,
            connector=FakeConnect(echo.port),
            dns_cache_ttl=10.0,
            dns_cache_max=2,
        )
        async with Running(relay) as run:
            # 6 concurrent connections for the same host -> resolved exactly once
            async def one(host):
                r, w, head = await open_tunnel(run.port, f"{host}:443")
                assert status_of(head) == 200
                w.close()

            await asyncio.gather(*(one("cached.example") for _ in range(6)))
            assert calls == ["cached.example"]

            # Follow-up hits the cache
            await one("cached.example")
            assert calls == ["cached.example"]

            # LRU eviction when max_entries (2) is exceeded
            await one("second.example")
            await one("third.example")
            assert calls == ["cached.example", "second.example", "third.example"]
            # cached.example was evicted -> resolves again
            await one("cached.example")
            assert calls == ["cached.example", "second.example", "third.example", "cached.example"]

            assert await wait_active_zero(relay) == 0

        # Separate short-TTL relay to test expiry cleanly without CPU-load races
        exp_calls = []

        async def fast_resolver(name):
            exp_calls.append(name)
            return [PUB]

        exp_relay = webrelay.Relay(
            "127.0.0.1",
            0,
            None,
            str(tmp_path / "relay_exp.log"),
            "127.0.0.0/8",
            open_mode=True,
            resolver=fast_resolver,
            connector=FakeConnect(echo.port),
            dns_cache_ttl=0.25,
            dns_cache_max=8,
        )
        async with Running(exp_relay) as run:
            r, w, head = await open_tunnel(run.port, "ttl.example:443")
            assert status_of(head) == 200
            w.close()
            assert exp_calls == ["ttl.example"]
            await asyncio.sleep(0.35)
            r, w, head = await open_tunnel(run.port, "ttl.example:443")
            assert status_of(head) == 200
            w.close()
            assert exp_calls == ["ttl.example", "ttl.example"]
            assert await wait_active_zero(exp_relay) == 0
        echo.close()

    asyncio.run(scenario())


def test_happy_eyeballs_dead_ipv6_falls_back_to_ipv4(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        v6_a = "2606:2800:220:1::1"
        v6_b = "2606:2800:220:1::2"
        started = []
        cancelled = []

        async def dead_v6_connector(host, port, timeout):
            started.append((host, time.monotonic()))
            if ":" in host:
                try:
                    await asyncio.sleep(10.0)
                except asyncio.CancelledError:
                    cancelled.append(host)
                    raise
            return await asyncio.open_connection("127.0.0.1", echo.port)

        relay = webrelay.Relay(
            "127.0.0.1",
            0,
            None,
            str(tmp_path / "relay.log"),
            "127.0.0.0/8",
            open_mode=True,
            resolver=FakeResolver([v6_a, v6_b, PUB]),
            connector=dead_v6_connector,
            connect_timeout=5.0,
            happy_eyeballs_delay=0.25,
        )
        async with Running(relay) as run:
            t0 = time.monotonic()
            r, w, head = await open_tunnel(run.port, "dualstack.example:443")
            elapsed = time.monotonic() - t0
            assert status_of(head) == 200
            # Fell back after ~250 ms head start, well under the 5 s connect timeout
            assert 0.2 <= elapsed < 2.0
            w.write(b"hi")
            await w.drain()
            assert await asyncio.wait_for(r.readexactly(2), 5) == b"hi"
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        # Families interleaved: first v6_a, then after 250 ms IPv4 PUB (not v6_b)
        assert [h for h, _ in started] == [v6_a, PUB]
        assert started[1][1] - started[0][1] >= 0.2
        assert cancelled == [v6_a]

    asyncio.run(scenario())


def test_tcp_nodelay_enabled_on_both_sides(tmp_path):
    async def scenario():
        echo = await EchoServer().start()
        client_nodelay = []
        upstream_writers = []

        async def recording_connect(host, port, timeout):
            r, w = await asyncio.open_connection("127.0.0.1", echo.port)
            upstream_writers.append(w)
            return r, w

        class InspectRelay(webrelay.Relay):
            async def _handle(self, reader, writer, conn):
                sock = writer.get_extra_info("socket")
                if sock is not None:
                    client_nodelay.append(sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY))
                return await super()._handle(reader, writer, conn)

        relay = InspectRelay(
            "127.0.0.1",
            0,
            None,
            str(tmp_path / "relay.log"),
            "127.0.0.0/8",
            open_mode=True,
            resolver=FakeResolver([PUB]),
            connector=recording_connect,
        )
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "nodelay.example:443")
            assert status_of(head) == 200
            assert len(upstream_writers) == 1
            up_sock = upstream_writers[0].get_extra_info("socket")
            assert up_sock is not None
            assert up_sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY) != 0
            w.close()
            assert await wait_active_zero(relay) == 0
        echo.close()
        assert client_nodelay and client_nodelay[0] != 0

    asyncio.run(scenario())


def test_drain_in_one_direction_does_not_block_the_other(tmp_path):
    """When downstream cw.drain() stalls because the client stops reading,
    client->upstream traffic still flows through without blocking."""

    async def scenario():
        got_up = asyncio.Event()
        received_up = bytearray()
        blast_size = 2 * 1024 * 1024  # large enough to fill kernel + asyncio buffers

        async def duplex_upstream(ur, uw):
            async def send_blast():
                chunk = b"D" * 65536
                sent = 0
                try:
                    while sent < blast_size:
                        uw.write(chunk)
                        await uw.drain()
                        sent += len(chunk)
                except OSError:
                    pass

            async def read_up():
                try:
                    while True:
                        data = await ur.read(4096)
                        if not data:
                            break
                        received_up.extend(data)
                        if b"UP-WHILE-DOWN-STALLED" in received_up:
                            got_up.set()
                except OSError:
                    pass

            sender = asyncio.create_task(send_blast())
            reader = asyncio.create_task(read_up())
            await asyncio.wait({sender, reader}, return_when=asyncio.ALL_COMPLETED)
            uw.close()

        server = await asyncio.start_server(duplex_upstream, "127.0.0.1", 0)
        up_port = server.sockets[0].getsockname()[1]
        relay = make_relay(tmp_path, connector=FakeConnect(up_port))
        async with Running(relay) as run:
            r, w, head = await open_tunnel(run.port, "example.com:443")
            assert status_of(head) == 200
            # Do NOT read from `r` yet; let downstream fill buffers and stall cw.drain().
            await asyncio.sleep(0.15)
            w.write(b"UP-WHILE-DOWN-STALLED")
            await w.drain()
            # Upstream must receive our message promptly while downstream is stalled.
            await asyncio.wait_for(got_up.wait(), timeout=3.0)
            w.write_eof()
            # Now drain downstream so the tunnel closes cleanly.
            total_down = 0
            while total_down < blast_size:
                chunk = await asyncio.wait_for(r.read(65536), 10.0)
                if not chunk:
                    break
                total_down += len(chunk)
            assert total_down == blast_size
            w.close()
            assert await wait_active_zero(relay) == 0
        server.close()

    asyncio.run(scenario())


def test_hilkit_relay_start_modes(tmp_path, monkeypatch):
    """hil relay start keeps the allow list by default, accepts --open, and rejects both."""
    import argparse

    hil_tools_dir = str(ROOT / "hil_tools")
    if hil_tools_dir not in sys.path:
        sys.path.insert(0, hil_tools_dir)
    from hilkit import config as hil_config
    from hilkit import relay as hil_relay

    calls = []

    class FakeCP:
        def __init__(self, rc=0, stdout=""):
            self.returncode = rc
            self.stdout = stdout

    def fake_pikvm(cfg, cmd, *, stdin=None, binary=False, check=True):
        calls.append((cmd, stdin))
        if cmd == hil_relay.PID:
            return FakeCP(rc=1)  # not running
        if "ss -ltn" in cmd:
            return FakeCP(rc=0, stdout="runs, pid 123, user nobody, 00:01")
        return FakeCP(rc=0)

    monkeypatch.setattr(hil_relay.ssh, "pikvm", fake_pikvm)

    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers()
    hil_relay.add_parser(sub)

    # Default: uses allow-night.txt, no --open
    calls.clear()
    args = parser.parse_args(["relay", "start"])
    assert hil_relay._start({}, args) == 0
    cmds = "\n".join(c for c, _ in calls)
    assert "cat > /tmp/darwintv-relay/allow.txt" in cmds
    assert "--allow /tmp/darwintv-relay/allow.txt" in cmds
    assert "--open" not in cmds

    # --open: no allow.txt uploaded, passes --open
    calls.clear()
    args = parser.parse_args(["relay", "start", "--open"])
    assert hil_relay._start({}, args) == 0
    cmds = "\n".join(c for c, _ in calls)
    assert "allow.txt" not in cmds
    assert "--open" in cmds

    # Both --open and --allow: refused
    custom = tmp_path / "custom.txt"
    custom.write_text("example.com\n")
    args = parser.parse_args(["relay", "start", "--open", "--allow", str(custom)])
    with pytest.raises(hil_config.HilError):
        hil_relay._start({}, args)
