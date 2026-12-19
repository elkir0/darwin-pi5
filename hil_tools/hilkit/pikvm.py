"""PiKVM HTTPS API (self-signed certificate, Basic auth)."""

from __future__ import annotations

import base64
import json
import ssl
import time
import urllib.error
import urllib.request

from .config import HilError


def api_get(cfg: dict[str, str], path: str, *, retries: int = 2) -> bytes:
    """GET an API path and return the body on HTTP 200; a 503 is retried."""
    url = cfg["PIKVM_API_URL"].rstrip("/") + path
    req = urllib.request.Request(url)
    token = base64.b64encode(f"{cfg['PIKVM_API_USER']}:{cfg['PIKVM_API_PASS']}".encode()).decode()
    req.add_header("Authorization", f"Basic {token}")
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    last = ""
    for _ in range(retries + 1):
        try:
            with urllib.request.urlopen(req, timeout=15, context=ctx) as resp:
                if resp.status == 200:
                    return resp.read()
                last = f"HTTP {resp.status}"
        except urllib.error.HTTPError as exc:
            last = f"HTTP {exc.code}"
        except OSError as exc:
            last = str(exc)
        time.sleep(1.0)
    raise HilError(f"PiKVM API {path}: {last}")


def api_json(cfg: dict[str, str], path: str) -> dict:
    """GET an API path and return the ``result`` object."""
    return json.loads(api_get(cfg, path)).get("result", {})
