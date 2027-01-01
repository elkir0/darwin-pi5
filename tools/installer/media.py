"""The restore image of macOS: find it, or download it when the user says so, and open it.

What is taken from it: the System volume and the two cryptexes (SystemOS: the shared cache and
WebKit; AppOS: Safari), the kernel collection and the trust caches. Two of the images are encrypted
(AEA); the restore image itself says where the key that opens theirs is, on a public server of
Apple's. One GET of that address is all that is ever sent to Apple beside the download: no
identifier, no device.

The download that resumes, the unwrapping of the key with ``openssl`` and the standard library, and
the decryption through macOS's ``aea`` follow Project Malum's ``install_media.py`` and
``fetch_macos27_rootfs.py`` (https://github.com/Cam396/ProjectMalum, 8bb9bed), MIT, Copyright (c)
2026 cam396. The digests were first pinned by Pectin (https://github.com/Cosmo/pectin, 093ac1c),
MIT, and measured again here on our own copy.

Without Apple's tools (Linux, Windows; or ``DTV_INSTALL_PORTABLE=1`` anywhere) the same is done by
``crypto`` (libcrypto, else ``openssl``), ``aea`` (ours) and ``lzfse``; the download goes by
``curl`` wherever it is found, else by ``urllib`` with ranges. On a Mac, nothing changes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import base64
import contextlib
import hashlib
import hmac
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path
from typing import IO

from tools.installer import aea as aea_reader
from tools.installer import crypto
from tools.installer.common import (
    CHUNK,
    EXIT_CHECK,
    EXIT_MISSING,
    InstallError,
    Progress,
    hearing,
    human,
    need_free,
    no_window,
    run,
    say,
    warn,
)
from tools.installer.kernel import open_collection

VERSION, BUILD = "27.2.1", "26B131"
IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/"
    "UniversalMac_27.2.1_26B131_Restore.ipsw"
)
IPSW_NAME = IPSW_URL.rsplit("/", 1)[1]
IPSW_SIZE = 25_595_954_706
IPSW_SHA256 = "233e85a09887579d47d0b195e7db72be7f204261059c6946f719acf6b300814f"
MANIFEST_SHA256 = "45be69d19a69efd09e7ccf75664e524117604dc8257a4e1a03e6462f952face2"
IDENTITY = ("vma2macosap", "Customer Erase Install (IPSW)")

OPENSSL = "/usr/bin/openssl"
AEA = "/usr/bin/aea"
CURL = "/usr/bin/curl"
KEY_HOST = "https://wkms-public.apple.com/"
P256_PREFIX = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d030107034200")
PORTABLE = "DTV_INSTALL_PORTABLE"


def portable() -> bool:
    """Whether Apple's tools are left alone even where they are: the user said so."""
    return os.environ.get(PORTABLE, "") == "1"


def tool(path: str) -> str | None:
    """A tool by its fixed path when it is there, else by its name on the ``PATH``; None when it
    is nowhere (the Python of a kit may run on a Linux that has ``curl`` in ``/usr/bin`` only).

    On Windows only a program of the system's own folder is taken: the installer runs there as
    administrator, and ``C:\\usr`` or a folder of the ``PATH`` may be made by anybody."""
    if sys.platform == "win32":
        from tools.installer.hosts.windows import Win32System

        folder = Path(Win32System().windows_directory()) / "System32"
        found = folder / f"{Path(path).name}.exe"
        return str(found) if found.is_file() else None
    if Path(path).is_file():
        return path
    found = shutil.which(Path(path).name)
    return found or None


@dataclass(frozen=True)
class Image:
    """One disk image of the restore image: its name once opened, and its digest then."""

    key: str  # in the build manifest
    name: str
    sha256: str | None  # of the decrypted image; None: not encrypted, the manifest's own digest


IMAGES = (
    Image("OS", "os.dmg", "6a7a7d1e4ddf03760b976527e9ede8585dc4c1357ce5127e9079445d274efbc1"),
    Image(
        "Cryptex1,SystemOS",
        "system-cryptex.dmg",
        "51af8c0b45364da2c0156bf552645ebbb453672f75686263c087c337bee299f9",
    ),
    Image("Cryptex1,AppOS", "app-cryptex.dmg", None),
)
CACHES = {
    "StaticTrustCache": "os.trustcache",
    "Cryptex1,SystemTrustCache": "system-cryptex.trustcache",
    "Cryptex1,AppTrustCache": "app-cryptex.trustcache",
}
COLLECTION = "kernel-collection.bin"
OPENED = "opened.json"


@dataclass(frozen=True)
class Media:
    """The parts of a restore image, opened, as files of the user's."""

    system: Path  # the image of the System volume
    system_cryptex: Path
    app_cryptex: Path | None
    collection: Path
    trust_caches: tuple[Path, ...]

    def check(self) -> None:
        files = [self.system, self.system_cryptex, self.collection, *self.trust_caches]
        files += [self.app_cryptex] if self.app_cryptex else []
        missing = [str(path) for path in files if not path.is_file()]
        if missing:
            raise InstallError(f"missing: {', '.join(missing)}", code=EXIT_MISSING)


# ---- the restore image ----


def _digest(stream: IO[bytes], total: int, what: str, algorithm: str, *writers: Callable) -> str:
    digest, progress = hashlib.new(algorithm), Progress(what, total)
    while chunk := stream.read(CHUNK):
        digest.update(chunk)
        for write in writers:
            write(chunk)
        progress.add(len(chunk))
    progress.end()
    return digest.hexdigest()


def _stamp(path: Path) -> Path:
    return path.with_name(path.name + ".checked")


def _identity(path: Path, digest: str) -> dict[str, object]:
    status = path.stat()
    return {"size": status.st_size, "date": status.st_mtime_ns, "sha256": digest}


def is_checked(path: Path, digest: str) -> bool:
    """Whether this very file was checked before: its size and date have not changed since."""
    try:
        return json.loads(_stamp(path).read_text()) == _identity(path, digest)
    except (OSError, ValueError):
        return False


def check_ipsw(path: Path, *, stamp: bool = True) -> None:
    """The size, then the SHA-256 (some two minutes, once)."""
    if not path.is_file():
        raise InstallError(f"{path} is not there", code=EXIT_MISSING)
    if path.stat().st_size != IPSW_SIZE:
        raise InstallError(
            f"{path} has {path.stat().st_size} bytes, not the {IPSW_SIZE} of macOS {VERSION} "
            f"({BUILD})",
            hint=f"only {IPSW_NAME} is known to this kit",
            code=EXIT_CHECK,
        )
    if is_checked(path, IPSW_SHA256):
        return
    with path.open("rb") as handle:
        found = _digest(handle, IPSW_SIZE, "checking the restore image", "sha256")
    if found != IPSW_SHA256:
        raise InstallError(
            f"{path}: the SHA-256 is {found}, not Apple's",
            hint="it was left where it is; delete it, or give another copy",
            code=EXIT_CHECK,
        )
    if stamp:
        # in a folder that cannot be written, it is checked again the next time
        with contextlib.suppress(OSError):
            _stamp(path).write_text(json.dumps(_identity(path, IPSW_SHA256)))


def find_ipsw(folders: list[Path]) -> Path | None:
    """A file of the right name and size in one of the folders."""
    for folder in folders:
        path = folder / IPSW_NAME
        if path.is_file() and path.stat().st_size == IPSW_SIZE:
            return path
    return None


def usual_folders(work: Path) -> list[Path]:
    """Where a restore image of the user's may be: this folder, the work folder, Downloads, the
    Desktop."""
    home = Path.home()
    return [Path.cwd(), work, home / "Downloads", home / "Desktop"]


def _curl_command(part: Path, url: str, *, quiet: bool) -> list[str]:
    """``curl``'s line: its own bar on a terminal; silent, with its errors, for a listener."""
    silent = ["--silent", "--show-error"] if quiet else []
    command = [curl() or CURL, "-q", *silent, "--fail", "--location", "--proto", "=https,file"]
    return [*command, "--retry", "5", "--continue-at", "-", "--output", str(part), url]


def curl() -> str | None:
    """``curl`` by its path on a Mac, by its name elsewhere, or None."""
    return tool(CURL)


RETRIES, PATIENCE = 5, 60.0  # of the download by urllib: attempts, seconds without a byte


class _Remote:
    """The file of a server, read from ``have`` on with range requests. A connection that is cut
    is made again; a server that ignores ranges, or gives less than it says, ends the download
    with an error, never with a short file taken for whole."""

    def __init__(self, url: str, size: int, have: int) -> None:
        self.url, self.size, self.place = url, size, have
        self._response = None

    def _connect(self) -> None:
        request = urllib.request.Request(
            self.url, headers={"User-Agent": "darwin-pi5-install", "Range": f"bytes={self.place}-"}
        )
        answer = urllib.request.urlopen(request, timeout=30)
        partial = answer.status == 206 and str(answer.headers.get("Content-Range", "")).startswith(
            f"bytes {self.place}-"
        )
        whole = answer.status == 200 and self.place == 0  # no ranges, nothing to resume: fine
        if not (partial or whole):
            answer.close()
            raise InstallError(
                f"{self.url.split('/')[2]} does not send a part of the file: the download "
                "cannot go on where it was",
                hint="delete the .part file and run again",
            )
        self._response = answer

    def close(self) -> None:
        if self._response is not None:
            with contextlib.suppress(OSError):
                self._response.close()
        self._response = None

    def read(self, count: int) -> bytes:
        """The next ``count`` bytes of what is left; ``b""`` at the end of the file."""
        if self.place >= self.size:
            return b""
        try:
            if self._response is None:
                self._connect()
            data = self._response.read(min(count, self.size - self.place))
        except urllib.error.HTTPError as error:
            raise InstallError(f"HTTP {error.code} from {self.url.split('/')[2]}") from None
        except (urllib.error.URLError, OSError, ValueError) as error:
            self.close()
            raise OSError(str(getattr(error, "reason", error)) or type(error).__name__) from None
        if data:
            self.place += len(data)
        return data  # type: ignore[no-any-return]


def _pull_urllib(part: Path, url: str, size: int) -> int:
    """``curl``'s exit code, for a download by ``urllib``: 0 when whole. What ``curl`` would say
    is a warning, as before; a run that is stopped raises ``KeyboardInterrupt`` as it does."""
    have = part.stat().st_size if part.exists() else 0
    if have > size:
        raise InstallError(f"{part} is longer than the restore image", hint="delete it, run again")
    progress = Progress("downloading", size)
    progress.done = have
    remote = _Remote(url, size, have)
    tries, pause = 0, 1.0
    try:
        with part.open("ab") as target:
            while remote.place < size:
                try:
                    data = remote.read(CHUNK)
                except OSError as error:
                    tries += 1
                    if tries > RETRIES:
                        warn(f"{error}")
                        return 56  # curl's CURLE_RECV_ERROR
                    warn(f"connection lost ({error}), trying again in {pause:.0f} s")
                    time.sleep(pause)
                    pause = min(2 * pause, 30)
                    remote = _Remote(url, size, remote.place)
                    continue
                if not data:
                    # the answer ended before the file does: a cut looks exactly like that, so
                    # the connection is made again at the same place, and counted like a loss
                    if remote.place >= size:
                        break
                    tries += 1
                    if tries > RETRIES:
                        raise InstallError(
                            f"the download stopped at {human(remote.place)} of {human(size)}",
                            hint="run the same command to go on",
                        )
                    warn(
                        f"the answer ended at {human(remote.place)}, trying again in {pause:.0f} s"
                    )
                    time.sleep(pause)
                    pause = min(2 * pause, 30)
                    remote = _Remote(url, size, remote.place)
                    continue
                tries, pause = 0, 1.0  # something came: the count starts again
                target.write(data)
                progress.add(len(data))
    finally:
        remote.close()
        progress.end()
    return 0 if remote.place >= size else 18  # curl's CURLE_PARTIAL_FILE


def _pull(command: list[str], part: Path, size: int) -> int:
    """``curl``'s exit code. On a terminal it shows its own bar; to a listener the size of what is
    there is told twice a second, and what ``curl`` complained about is a warning. The wait for
    ``curl`` is made of short looks, so that a stop of the job (Ctrl-C, or on Windows the
    interrupt of its main thread) is seen at once, and ``curl`` is ended with it."""
    if hearing() is None:
        code = subprocess.run(command).returncode
        if code:
            say("")  # curl leaves its last line open
        return code
    progress = Progress("downloading", size)
    with tempfile.TemporaryFile() as errors:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=errors,
            creationflags=no_window(),
        )
        try:
            while process.poll() is None:
                progress.add(max(0, part.stat().st_size - progress.done) if part.exists() else 0)
                time.sleep(0.5)
        finally:
            if process.poll() is None:  # stopped: no curl stays behind
                process.kill()
            process.wait()
            progress.add(max(0, part.stat().st_size - progress.done) if part.exists() else 0)
            progress.end()
        errors.seek(0)
        for line in errors.read().decode("utf-8", "replace").splitlines():
            if line.strip():
                warn(line)
    return int(process.returncode)


def _check_part(path: Path) -> None:
    check_ipsw(path, stamp=False)


def download_ipsw(
    folder: Path,
    *,
    url: str = IPSW_URL,
    size: int = IPSW_SIZE,
    checking: Callable[[Path], None] = _check_part,
) -> Path:
    """Download with ``curl`` (found by name where it is not at its Mac's path), else with
    ``urllib`` and ranges; a download that stopped goes on where it was. ``checking`` checks what
    came (the engine of the window gives one that says its stage first)."""
    final = folder / IPSW_NAME
    if final.exists():
        check_ipsw(final)
        return final
    part = final.with_name(final.name + ".part")
    have = part.stat().st_size if part.exists() else 0
    if have > size:
        raise InstallError(f"{part} is longer than the restore image", hint="delete it, run again")
    need_free(folder, size - have, "the restore image")
    folder.mkdir(parents=True, exist_ok=True)
    if have < size:
        say(f"== downloading {human(size - have)} from {url.split('/')[2]} into {folder}")
        say("   it can be stopped (Ctrl-C) and goes on from there the next time")
        found = curl()
        if found is not None:
            command = _curl_command(part, url, quiet=hearing() is not None)
            code = _pull(command, part, size)
        else:
            code = _pull_urllib(part, url, size)
        if code:
            raise InstallError("the download stopped", hint="run the same command to go on")
        got = part.stat().st_size if part.exists() else 0
        if got != size:  # never a short file taken for whole
            raise InstallError(
                f"the download ended at {human(got)} of {human(size)}",
                hint="run the same command to go on",
            )
    if size == IPSW_SIZE:
        checking(part)
    part.replace(final)
    _stamp(part).unlink(missing_ok=True)  # of who checked it under its first name
    if size == IPSW_SIZE:
        _stamp(final).write_text(json.dumps(_identity(final, IPSW_SHA256)))
    return final


# ---- the key of an encrypted image ----


def _openssl(*arguments: str, data: bytes | None = None) -> bytes:
    """``openssl`` the program: at its Mac's path, or by its name (the tests and the program's way
    of ``crypto`` both come here)."""
    return run([tool(OPENSSL) or OPENSSL, *arguments], what=f"openssl {arguments[0]}", data=data)


def key_request(header: bytes) -> tuple[str, bytes, bytes]:
    """(the address of the key, the encapsulated key, the wrapped key) from an AEA's header."""
    if len(header) < 12:
        raise InstallError("not an encrypted archive", code=EXIT_CHECK)
    magic, profile, length = struct.unpack_from("<4sII", header)
    data = header[12 : 12 + length]
    if magic != b"AEA1" or profile & 0xFFFFFF != 1 or len(data) != length:
        raise InstallError("not an Apple Encrypted Archive of profile 1", code=EXIT_CHECK)
    fields: dict[bytes, bytes] = {}
    place = 0
    while place + 4 <= length:
        size = struct.unpack_from("<I", data, place)[0]
        if size < 5 or place + size > length:
            break
        name, _, value = data[place + 4 : place + size].partition(b"\0")
        fields[name] = value
        place += size
    try:
        url = fields[b"com.apple.wkms.fcs-key-url"].decode("ascii").strip("\0")
        answer = json.loads(fields[b"com.apple.wkms.fcs-response"])
        sealed = base64.b64decode(answer["enc-request"]), base64.b64decode(answer["wrapped-key"])
    except (KeyError, ValueError) as error:
        raise InstallError(f"the archive does not say where its key is ({error})") from None
    if not url.startswith(KEY_HOST):
        raise InstallError(f"the archive names another server for its key: {url.split('/')[2:3]}")
    return url, *sealed


def _extract_key(salt: bytes, data: bytes) -> bytes:
    return hmac.new(salt or bytes(32), data, hashlib.sha256).digest()


def _expand_key(key: bytes, info: bytes, length: int) -> bytes:
    """HKDF-Expand (RFC 5869) for at most one block."""
    return hmac.new(key, info + b"\x01", hashlib.sha256).digest()[:length]


def hpke_schedule(shared: bytes, sealed: bytes, public: bytes) -> tuple[bytes, bytes]:
    """RFC 9180, base mode, DHKEM(P-256, HKDF-SHA256), HKDF-SHA256, AES-256-GCM: (key, nonce)."""
    kem = b"HPKE-v1KEM\x00\x10"
    secret = _extract_key(b"", kem + b"eae_prk" + shared)
    secret = _expand_key(secret, b"\0\x20" + kem + b"shared_secret" + sealed + public, 32)
    suite = b"HPKE-v1HPKE\x00\x10\x00\x01\x00\x02"
    context = b"\0" + _extract_key(b"", suite + b"psk_id_hash")
    context += _extract_key(b"", suite + b"info_hash")
    last = _extract_key(secret, suite + b"secret")
    key = _expand_key(last, b"\0\x20" + suite + b"key" + context, 32)
    return key, _expand_key(last, b"\0\x0c" + suite + b"base_nonce" + context, 12)


def _ghash(key: bytes, content: bytes) -> int:
    """GHASH (NIST SP 800-38D), without additional data."""
    factor = int.from_bytes(key, "big")
    data = content + bytes(-len(content) % 16) + struct.pack(">QQ", 0, len(content) * 8)
    total = 0
    for place in range(0, len(data), 16):
        total ^= int.from_bytes(data[place : place + 16], "big")
        product, value = 0, factor
        for bit in range(127, -1, -1):
            if total >> bit & 1:
                product ^= value
            value = value >> 1 ^ (0xE1 << 120 if value & 1 else 0)
        total = product
    return total


def gcm_open(key: bytes, nonce: bytes, sealed: bytes) -> bytes:
    """AES-256-GCM of a short message, by ``crypto``: the program on a Mac (it has the cipher,
    not the mode, on its line), libcrypto elsewhere."""
    return crypto.picked().gcm_open(key, nonce, sealed)


def unwrap_key(private: bytes, sealed: bytes, wrapped: bytes) -> bytes:
    """The key of an image: the server's key opens what it sealed for our public key."""
    public, shared = crypto.picked().ecdh(private, sealed)
    key, nonce = hpke_schedule(shared, sealed, public)
    return gcm_open(key, nonce, wrapped)


def _get(url: str) -> bytes:
    request = urllib.request.Request(url, headers={"User-Agent": "darwin-pi5-install"})
    try:
        with urllib.request.urlopen(request, timeout=30) as answer:
            return answer.read()
    except (urllib.error.URLError, OSError) as error:
        # the Python of the command line tools may have no certificates: curl has the system's
        found = curl()
        if found is None:
            raise InstallError(
                f"the key of the image could not be read from {KEY_HOST} ({error})",
                hint="this step needs the network once, even with a restore image of your own",
            ) from None
        try:
            return run([found, "-q", "--fail", "-sS", "--proto", "=https", url], what="curl")
        except InstallError as second:
            failed = f"the key of the image could not be read from {KEY_HOST} ({error})"
            # A certificate counts from one date to another: one that both refuse is most often a
            # clock that is wrong (after Project Malum's a4e971b).  curl's 60 is that refusal.
            if "certificate" in str(second).lower() or "(60)" in str(second):
                raise InstallError(
                    failed,
                    hint=f"this Mac's clock says {time.strftime('%Y-%m-%d %H:%M')}: when that is "
                    "wrong, set it (System Settings, General, Date & Time) and begin again; when "
                    "it is right, something on this network answers in Apple's place",
                    key="clock",
                ) from None
            raise InstallError(
                failed,
                hint="this step needs the network once, even with a restore image of your own",
            ) from None


# ---- opening ----


def _decrypt(source: IO[bytes], total: int, key: bytes, out: Path, what: str) -> str:
    """Through macOS's ``aea`` when it is there (and not ``DTV_INSTALL_PORTABLE=1``), else through
    ours; both ways at once: the SHA-256 of what comes out."""
    if not portable() and Path(AEA).is_file():
        return _decrypt_apple(source, total, key, out, what)
    return _decrypt_ours(source, total, key, out, what)


def _decrypt_ours(source: IO[bytes], total: int, key: bytes, out: Path, what: str) -> str:
    """Our reader (``aea.py``): a stream in, a file out, every cluster checked before a byte
    of it is written. A wrong byte is an ``InstallError`` that names the image and the cluster."""
    digest = hashlib.sha256()
    with out.open("wb") as target:

        def write(piece: bytes) -> None:
            target.write(piece)
            digest.update(piece)

        try:
            aea_reader.extract(source.read, key, write, name=what)
        except OSError as error:
            raise InstallError(f"{what}: {error}") from None
    return digest.hexdigest()


def _decrypt_apple(source: IO[bytes], total: int, key: bytes, out: Path, what: str) -> str:
    """Through macOS's ``aea``, both ways at once; the SHA-256 of what comes out."""
    # The key goes by a file that this user alone reads: a command line can be read by any user.
    with tempfile.TemporaryDirectory() as folder, out.open("wb") as target:
        secret = Path(folder, "key")
        with open(os.open(secret, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as handle:
            handle.write(key)
        process = subprocess.Popen(
            [AEA, "decrypt", "-key", str(secret)], stdin=subprocess.PIPE, stdout=subprocess.PIPE
        )
        assert process.stdin is not None and process.stdout is not None
        digest = hashlib.sha256()
        failed: list[OSError] = []
        plain = process.stdout

        def drain() -> None:
            try:
                while chunk := plain.read(CHUNK):
                    digest.update(chunk)
                    target.write(chunk)
            except OSError as error:
                failed.append(error)
                process.kill()

        reader = threading.Thread(target=drain)
        reader.start()
        progress = Progress(what, total)
        try:
            while chunk := source.read(CHUNK):
                process.stdin.write(chunk)
                progress.add(len(chunk))
            process.stdin.close()
        except BrokenPipeError:
            pass
        code = process.wait()
        reader.join()
        progress.end()
    if failed:
        raise InstallError(f"{what}: {failed[0]}")
    if code:
        raise InstallError(f"{what}: aea stopped ({code})", hint="run the same command again")
    return digest.hexdigest()


def manifest_entries(archive: zipfile.ZipFile) -> dict[str, dict]:
    """The parts that a restore of a virtual Mac takes, by name."""
    content = archive.read("BuildManifest.plist")
    if hashlib.sha256(content).hexdigest() != MANIFEST_SHA256:
        raise InstallError(
            f"the build manifest is not that of {VERSION} ({BUILD})", code=EXIT_CHECK
        )
    found = [
        identity["Manifest"]
        for identity in plistlib.loads(content)["BuildIdentities"]
        if (identity["Info"]["DeviceClass"], identity["Info"]["Variant"]) == IDENTITY
    ]
    if len(found) != 1:
        raise InstallError(f"{len(found)} build identities {IDENTITY[0]}", code=EXIT_CHECK)
    return found[0]


def open_ipsw(kit: Path, ipsw: Path, folder: Path) -> Media:
    """Write the parts of the restore image into ``folder``. What is there and right is kept."""
    folder.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(ipsw) as archive:
        entries = manifest_entries(archive)

        def member(key: str) -> tuple[zipfile.ZipInfo, str]:
            entry = entries[key]
            return archive.getinfo(entry["Info"]["Path"]), entry["Digest"].hex()

        for image in IMAGES:
            info, listed = member(image.key)
            out = folder / image.name
            wanted = image.sha256 or listed
            if is_checked(out, wanted):
                say(f"   {image.name}: there already")
                continue
            need_free(folder, int(info.file_size * 1.1), image.name)
            part = out.with_name(out.name + ".part")
            with archive.open(info) as source:
                if image.sha256 is None:
                    with part.open("wb") as target:
                        what = f"extracting {image.name}"
                        found = _digest(source, info.file_size, what, "sha384", target.write)
                else:
                    url, sealed, wrapped = key_request(source.read(1 << 16))
                    secret = unwrap_key(_get(url), sealed, wrapped)
                    with archive.open(info) as again:
                        what = f"decrypting {image.name}"
                        found = _decrypt(again, info.file_size, secret, part, what)
            if found != wanted:
                part.unlink()
                raise InstallError(f"{image.name}: the digest is wrong", code=EXIT_CHECK)
            part.replace(out)
            _stamp(out).write_text(json.dumps(_identity(out, wanted)))
            say(f"   {image.name}: {human(out.stat().st_size)}, its digest is right")
        small = {**CACHES, "KernelCache": COLLECTION}
        for key, name in small.items():
            info, listed = member(key)
            content = archive.read(info)
            if hashlib.sha384(content).hexdigest() != listed:
                raise InstallError(f"{name}: not what the manifest says", code=EXIT_CHECK)
            if key == "KernelCache":
                open_collection(kit, content, folder / name)
            else:
                (folder / name).write_bytes(content)
        say("   the kernel collection and three trust caches: their digests are right")
    return opened(folder)


def opened(folder: Path) -> Media:
    """The parts as :func:`open_ipsw` leaves them."""
    media = Media(
        folder / IMAGES[0].name,
        folder / IMAGES[1].name,
        folder / IMAGES[2].name,
        folder / COLLECTION,
        tuple(folder / name for name in CACHES.values()),
    )
    media.check()
    return media
