"""The Wi-Fi and Bluetooth chip's firmware: check it, or download it from its distributors.

The Raspberry Pi 5's CYW43455 chip needs four firmware files: three for Wi-Fi (from
linux-firmware) and one for Bluetooth (from RPi-Distro/bluez-firmware). The kit does not carry
them; this module downloads them to the user's work folder and checks each by size and SHA-256.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import subprocess
import sys
import urllib.error
import urllib.request
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import urlsplit

from tools.installer.common import (
    EXIT_CHECK,
    EXIT_MISSING,
    InstallError,
    human,
    need_free,
    no_window,
    say,
    sha256_file,
)

CURL = "/usr/bin/curl"
CURLE_FILESIZE_EXCEEDED = 63


@dataclass(frozen=True)
class Firmware:
    """One firmware file of the radio chip, pinned by size and SHA-256."""

    name: str
    size: int
    sha256: str
    url: str


FILES: tuple[Firmware, ...] = (
    Firmware(
        "brcmfmac43455-sdio.bin",
        643651,
        "d408faa9d0d5b1a2f9912dcea53ab0be48217288e398406d117f0edafe7c3edd",
        "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/"
        "f97e316775237ca5d46a4bc0614a3073ebec5a9e/cypress/cyfmac43455-sdio.bin",
    ),
    Firmware(
        "brcmfmac43455-sdio.clm_blob",
        4733,
        "15f50a27020b263d1bea215c8f68d0550d912932d1d9ef19ffd59f18d82dd460",
        "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/"
        "f97e316775237ca5d46a4bc0614a3073ebec5a9e/cypress/cyfmac43455-sdio.clm_blob",
    ),
    Firmware(
        "brcmfmac43455-sdio.txt",
        1883,
        "edb6f4e4fb19e18940004124feb4ffe160d72fc607243a07a4480338a28b2748",
        "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/"
        "58825f74eb0156822065c449a770644a69044d88/brcm/"
        "brcmfmac43455-sdio.raspberrypi,4-model-b.txt",
    ),
    Firmware(
        "BCM4345C0.hcd",
        63806,
        "51c45e77ddad91a19e96dc8fb75295b2087c279940df2634b23baf71b6dea42c",
        "https://raw.githubusercontent.com/RPi-Distro/bluez-firmware/"
        "5f2251f7c967905ba88254d7b95505f423591805/debian/firmware/broadcom/BCM4345C0.hcd",
    ),
)
TOTAL_SIZE = sum(entry.size for entry in FILES)


def is_right(folder: Path, entry: Firmware) -> bool:
    """Whether ``entry`` is in ``folder`` with the expected size and SHA-256."""
    path = folder / entry.name
    return (
        path.is_file() and path.stat().st_size == entry.size and sha256_file(path) == entry.sha256
    )


def have(folder: Path, *, files: Sequence[Firmware] | None = None) -> bool:
    """Whether all firmware files are in ``folder`` and each digest is right."""
    entries = FILES if files is None else files
    return all(is_right(folder, entry) for entry in entries)


def _fetch_by_python(entry: Firmware, part: Path) -> None:
    """The same without ``curl``: at most the size that is known, and one byte more to see that
    there is no more."""
    request = urllib.request.Request(entry.url, headers={"User-Agent": "darwin-pi5-install"})
    try:
        with urllib.request.urlopen(request, timeout=30) as answer:
            content = answer.read(entry.size + 1)
    except (urllib.error.URLError, OSError) as error:
        raise InstallError(
            f"{entry.name}: download failed ({getattr(error, 'reason', error)})",
            hint="check the network and run `radio --download` again, or give --radio-firmware DIR",
            code=EXIT_MISSING,
        ) from None
    if len(content) > entry.size:
        raise InstallError(
            f"{entry.name}: larger than {entry.size} bytes; nothing was kept", code=EXIT_CHECK
        )
    part.write_bytes(content)


def _fetch(entry: Firmware, part: Path) -> None:
    from tools.installer.media import tool

    curl = tool(CURL)
    if curl is None and sys.platform != "darwin":
        _fetch_by_python(entry, part)
        return
    command = [
        curl or CURL,
        "-q",
        "-sS",
        "--fail",
        "--location",
        "--proto",
        "=https,file",
        "--retry",
        "5",
        "--max-filesize",
        str(entry.size),
        "--output",
        str(part),
        entry.url,
    ]
    try:
        done = subprocess.run(command, capture_output=True, creationflags=no_window())
    except FileNotFoundError:
        raise InstallError(
            f"{entry.name}: {CURL} is not on this computer",
            hint="run `doctor` to see which tools are missing, or give --radio-firmware DIR",
            code=EXIT_MISSING,
        ) from None
    if done.returncode == CURLE_FILESIZE_EXCEEDED:
        raise InstallError(
            f"{entry.name}: larger than {entry.size} bytes; nothing was kept",
            code=EXIT_CHECK,
        )
    if done.returncode:
        text = (done.stderr + done.stdout).decode("utf-8", "replace").strip()
        tail = text.splitlines()[-1] if text else f"curl exited {done.returncode}"
        raise InstallError(
            f"{entry.name}: download failed ({tail})",
            hint="check the network and run `radio --download` again, or give --radio-firmware DIR",
            code=EXIT_MISSING,
        )


def download(folder: Path, *, files: Sequence[Firmware] | None = None) -> Path:
    """Download missing or wrong firmware files into ``folder``, checking size and SHA-256."""
    entries = FILES if files is None else files
    missing = [entry for entry in entries if not is_right(folder, entry)]
    if not missing:
        return folder
    total = sum(entry.size for entry in missing)
    need_free(folder, total, "the radio firmware")
    folder.mkdir(parents=True, exist_ok=True)
    hosts = sorted({urlsplit(entry.url).netloc for entry in missing if urlsplit(entry.url).netloc})
    origin = f" from {', '.join(hosts)}" if hosts else ""
    say(f"== downloading radio firmware ({human(total)}){origin} into {folder}")
    for entry in entries:
        final = folder / entry.name
        if is_right(folder, entry):
            say(f"   {entry.name}: there already")
            continue
        part = final.with_name(final.name + ".part")
        part.unlink(missing_ok=True)
        try:
            _fetch(entry, part)
            got_size = part.stat().st_size if part.is_file() else -1
            if got_size != entry.size:
                raise InstallError(
                    f"{entry.name}: has {got_size} bytes, not {entry.size}; nothing was kept",
                    code=EXIT_CHECK,
                )
            got_sha = sha256_file(part)
            if got_sha != entry.sha256:
                raise InstallError(
                    f"{entry.name}: the SHA-256 is {got_sha}, not {entry.sha256}; nothing was kept",
                    code=EXIT_CHECK,
                )
            part.replace(final)
        except BaseException:
            part.unlink(missing_ok=True)
            raise
        say(f"   {entry.name}: {human(entry.size)}, its SHA-256 is right")
    return folder
