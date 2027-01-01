"""AES, ECDH and the MACs the restore image needs without Apple's tools: P-256 ECDH, AES-256-CTR,
AES-256-GCM and HMAC-SHA256, in one class with two ways to work.

* ``library``: ``libcrypto`` through ``ctypes``: the one that Python itself has loaded for
  ``_ssl`` and ``_hashlib``, then the system's, then on Windows the ``libcrypto-3*.dll`` beside
  Python. A key never leaves the process this way. A :class:`Cipher` keeps one context per
  stream and ``update`` writes into a buffer of the caller, so a segment is decrypted in place,
  never copied block by block. What a library can do is asked of it once (:func:`_abilities`):
  a LibreSSL too old for GCM still does CTR and ECDH, and GCM alone goes to the program.
* ``program``: ``openssl`` as before, one process per operation and the key on its line. On a
  Mac that is the first way, so nothing changes for the user there; elsewhere it is the last one.

The library is taken by the path ``_ssl`` was linked against, never from the global namespace of
the process: on macOS the system's BoringSSL exports the same names, and a context made by one
library given to the other is a segmentation fault (seen here, 2026-12-30).

The EVP calls of CTR follow Project Malum's ``aea.py``
(https://github.com/Cam396/ProjectMalum, 8bb9bed), MIT, Copyright (c) 2026 cam396. The GCM half,
the probe, the lookup on macOS and Windows and the ECDH through the library are ours.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import base64
import ctypes
import ctypes.util
import hashlib
import hmac
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from tools.installer.common import EXIT_CHECK, EXIT_ERROR, EXIT_MISSING, InstallError, run

OPENSSL = "/usr/bin/openssl"
P256_PREFIX = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d030107034200")
EVP_CTRL_GCM_SET_IVLEN = 0x9
EVP_CTRL_GCM_GET_TAG = 0x10
EVP_CTRL_GCM_SET_TAG = 0x11
# NIST SP 800-38D, test case 14: AES-256-GCM, a zero key, a zero IV, no text
_PROBE_KEY, _PROBE_IV = bytes(32), bytes(12)
_PROBE_TAG = bytes.fromhex("530f8afbc74536b9a963b4f1c4cb738b")

VP, CI = ctypes.c_void_p, ctypes.c_int


def ghash(key: bytes, content: bytes) -> int:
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


def _bind(lib: ctypes.CDLL) -> ctypes.CDLL:
    """The prototypes of the ciphers: a wrong one is a crash, so each is written out."""
    lib.EVP_CIPHER_CTX_new.restype = VP
    lib.EVP_CIPHER_CTX_new.argtypes = []
    lib.EVP_CIPHER_CTX_free.restype = None
    lib.EVP_CIPHER_CTX_free.argtypes = [VP]
    for name in ("EVP_aes_256_ctr", "EVP_aes_256_gcm"):
        getattr(lib, name).restype = VP
        getattr(lib, name).argtypes = []
    for name in ("EVP_DecryptInit_ex", "EVP_EncryptInit_ex"):
        getattr(lib, name).restype = CI
        getattr(lib, name).argtypes = [VP, VP, VP, VP, VP]
    for name in ("EVP_DecryptUpdate", "EVP_EncryptUpdate"):
        getattr(lib, name).restype = CI
        getattr(lib, name).argtypes = [VP, VP, ctypes.POINTER(CI), VP, CI]
    for name in ("EVP_DecryptFinal_ex", "EVP_EncryptFinal_ex"):
        getattr(lib, name).restype = CI
        getattr(lib, name).argtypes = [VP, VP, ctypes.POINTER(CI)]
    lib.EVP_CIPHER_CTX_ctrl.restype = CI
    lib.EVP_CIPHER_CTX_ctrl.argtypes = [VP, CI, CI, VP]
    return lib


def _bind_keys(lib: ctypes.CDLL) -> ctypes.CDLL:
    """The prototypes of the ECDH: the same names in OpenSSL 1.1.1, 3, 4 and LibreSSL."""
    lib.BIO_new_mem_buf.restype = VP
    lib.BIO_new_mem_buf.argtypes = [ctypes.c_char_p, CI]
    lib.BIO_free.restype = CI
    lib.BIO_free.argtypes = [VP]
    for name in ("PEM_read_bio_PrivateKey", "PEM_read_bio_PUBKEY"):
        getattr(lib, name).restype = VP
        getattr(lib, name).argtypes = [VP, VP, VP, VP]
    lib.EVP_PKEY_CTX_new.restype = VP
    lib.EVP_PKEY_CTX_new.argtypes = [VP, VP]
    lib.EVP_PKEY_derive_init.restype = CI
    lib.EVP_PKEY_derive_init.argtypes = [VP]
    lib.EVP_PKEY_derive_set_peer.restype = CI
    lib.EVP_PKEY_derive_set_peer.argtypes = [VP, VP]
    lib.EVP_PKEY_derive.restype = CI
    lib.EVP_PKEY_derive.argtypes = [VP, VP, ctypes.POINTER(CI)]
    lib.EVP_PKEY_free.restype = None
    lib.EVP_PKEY_free.argtypes = [VP]
    lib.EVP_PKEY_CTX_free.restype = None
    lib.EVP_PKEY_CTX_free.argtypes = [VP]
    lib.i2d_PUBKEY.restype = CI
    lib.i2d_PUBKEY.argtypes = [VP, ctypes.POINTER(ctypes.c_char_p)]
    lib.CRYPTO_free.restype = None
    lib.CRYPTO_free.argtypes = [VP]
    return lib


def _probe_gcm(lib: ctypes.CDLL) -> bool:
    """Whether the library seals the NIST's test case 14 as it should: it has GCM, and the
    prototypes are right for it."""
    ctx = None
    try:
        ctx = lib.EVP_CIPHER_CTX_new()
        if not ctx:
            return False
        n, out, tag = CI(), ctypes.create_string_buffer(16), ctypes.create_string_buffer(16)
        ok = lib.EVP_EncryptInit_ex(ctx, lib.EVP_aes_256_gcm(), None, None, None) == 1
        ok = ok and lib.EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, None) == 1
        ok = ok and lib.EVP_EncryptInit_ex(ctx, None, None, _PROBE_KEY, _PROBE_IV) == 1
        ok = ok and lib.EVP_EncryptFinal_ex(ctx, out, ctypes.byref(n)) == 1
        ok = ok and lib.EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1
        return bool(ok and hmac.compare_digest(tag.raw[:16], _PROBE_TAG))
    except (AttributeError, OSError, ValueError):
        return False
    finally:
        if ctx:
            lib.EVP_CIPHER_CTX_free(ctx)


def _libraries_of(path: str) -> list[str]:
    """The shared libraries a Mach-O was linked against (macOS)."""
    try:
        done = subprocess.run(
            ["/usr/bin/otool", "-L", path], capture_output=True, text=True, check=False
        )
    except OSError:
        return []
    names = []
    for line in done.stdout.splitlines()[1:]:
        name = line.strip().split(" (compatibility")[0]
        if name:
            names.append(name)
    return names


def _candidates() -> list[str]:
    """Where the library may be, in the order of the brief."""
    places: list[str] = []
    if sys.platform == "win32":
        beside = Path(sys.executable).parent
        for folder in (beside / "DLLs", beside):
            if folder.is_dir():
                for name in sorted(os.listdir(folder)):
                    if name.lower().startswith("libcrypto-3") and name.lower().endswith(".dll"):
                        places.append(str(folder / name))
        return places
    try:
        import _ssl  # noqa: PLC0415 -- for its side effect: it brings libcrypto into the process

        for name in _libraries_of(_ssl.__file__ or ""):
            if "libcrypto" in os.path.basename(name):
                places.append(name)
    except (ImportError, TypeError):
        pass
    if sys.platform == "darwin":
        # Only the one Python has. Loading /usr/lib/libcrypto.dylib, the system's, ends a Mac's
        # Python 3.9 with "loading libcrypto in an unsafe way" (seen here, 2026-12-30); and the
        # program is the first way there anyway.
        return places
    system = ctypes.util.find_library("crypto")
    if system:
        places.append(system)
    for name in ("libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so"):
        if name not in places:
            places.append(name)
    return places


class Cipher:
    """One AES-256 stream: CTR from a 16-byte counter (both ways), GCM from a 12-byte nonce
    (opening). ``update`` writes into ``out`` when one is given: a 1 MiB segment costs one pass."""

    def __init__(self, lib: ctypes.CDLL, key: bytes, iv: bytes, *, gcm: bool = False) -> None:
        if len(key) != 32 or len(iv) != (12 if gcm else 16):
            raise InstallError("a key or a nonce has another length", code=EXIT_CHECK)
        self._lib, self._gcm = lib, gcm
        self._ctx = lib.EVP_CIPHER_CTX_new()
        if not self._ctx:
            raise InstallError("libcrypto could not make a context", code=EXIT_ERROR)
        self._count = CI()
        self._tag: bytes | None = None
        self._last = b""
        cipher = lib.EVP_aes_256_gcm() if gcm else lib.EVP_aes_256_ctr()
        ok = lib.EVP_DecryptInit_ex(self._ctx, cipher, None, None, None) == 1
        if gcm:
            ok = ok and lib.EVP_CIPHER_CTX_ctrl(self._ctx, EVP_CTRL_GCM_SET_IVLEN, 12, None) == 1
        ok = ok and lib.EVP_DecryptInit_ex(self._ctx, None, None, key, iv) == 1
        if not ok:
            self.close()
            raise InstallError("libcrypto refused a key or a nonce", code=EXIT_CHECK)

    def update(self, data: bytes, out: bytearray | memoryview | None = None) -> int:
        """Decrypt ``data``: into ``out`` when given (it must have room for it), else into a
        buffer of the stream (``take``); returns how many bytes were written."""
        if out is None:
            target = ctypes.create_string_buffer(max(len(data), 1))
        else:
            if isinstance(out, memoryview) and out.readonly:
                raise TypeError("out must be writable")
            if len(out) < len(data):
                raise ValueError("out is too small")
            target = (ctypes.c_char * len(out)).from_buffer(out)
        count = self._count
        if (
            self._lib.EVP_DecryptUpdate(self._ctx, target, ctypes.byref(count), data, len(data))
            != 1
        ):
            self.close()
            raise InstallError("libcrypto could not decrypt", code=EXIT_CHECK)
        if out is None:
            self._last = target.raw[: count.value]
        return count.value

    def take(self) -> bytes:
        """What the last ``update`` without ``out`` wrote."""
        return self._last

    def expect(self, tag: bytes) -> None:
        """GCM: the tag the stream must end with."""
        self._tag = tag

    def finish(self) -> bool:
        """GCM: whether the tag was the one expected. Closes the stream either way."""
        try:
            if not self._gcm:
                return True
            if self._tag is None or len(self._tag) != 16:
                return False
            tag = ctypes.create_string_buffer(self._tag, 16)
            if self._lib.EVP_CIPHER_CTX_ctrl(self._ctx, EVP_CTRL_GCM_SET_TAG, 16, tag) != 1:
                return False
            count = CI()
            return (
                self._lib.EVP_DecryptFinal_ex(
                    self._ctx, ctypes.create_string_buffer(16), ctypes.byref(count)
                )
                == 1
            )
        finally:
            self.close()

    def close(self) -> None:
        if self._ctx is not None:
            self._lib.EVP_CIPHER_CTX_free(self._ctx)
            self._ctx = None


class Crypto:
    """One way to work: ``kind`` is ``library`` or ``program``; ``name`` says which."""

    def __init__(self, kind: str, name: str, lib: ctypes.CDLL | None = None) -> None:
        self.kind, self.name, self._lib = kind, name, lib
        self.gcm = kind == "program" or (lib is not None and _probe_gcm(lib))

    def __repr__(self) -> str:  # for the tests and the messages
        return f"Crypto({self.kind}, {self.name})"

    # ---- what both ways share

    @staticmethod
    def hmac(key: bytes, *parts: bytes, salt: bytes = b"") -> bytes:
        """HMAC-SHA256 of ``salt``, then ``parts``, then the length of ``salt`` as a little-endian
        64-bit count: the form of every MAC of an Apple Encrypted Archive."""
        digest = hmac.new(key, salt, hashlib.sha256)
        for part in parts:
            digest.update(part)
        digest.update(struct.pack("<Q", len(salt)))
        return digest.digest()

    @staticmethod
    def same(left: bytes, right: bytes) -> bool:
        return hmac.compare_digest(left, right)

    @staticmethod
    def hkdf(key: bytes, salt: bytes, info: bytes, length: int) -> bytes:
        """HKDF-SHA256 (RFC 5869)."""
        prk = hmac.new(salt or bytes(32), key, hashlib.sha256).digest()
        out, block, index = b"", b"", 1
        while len(out) < length:
            block = hmac.new(prk, block + info + bytes([index]), hashlib.sha256).digest()
            out, index = out + block, index + 1
        return out[:length]

    # ---- AES

    def stream(self, key: bytes, iv: bytes, *, gcm: bool = False) -> Cipher:
        """A stream of AES-256 through the library."""
        if self.kind != "library" or self._lib is None:
            raise RuntimeError("no library was chosen")
        if gcm and not self.gcm:
            raise RuntimeError("this library has no GCM: gcm_open goes by the program")
        return Cipher(self._lib, key, iv, gcm=gcm)

    def ctr(self, key: bytes, iv: bytes, data: bytes) -> bytes:
        """AES-256-CTR of a whole buffer: its own inverse."""
        if self.kind == "library" and self._lib is not None:
            stream = self.stream(key, iv)
            try:
                stream.update(data)
                return stream.take()
            finally:
                stream.close()
        return self.openssl(
            "enc", "-d", "-aes-256-ctr", "-K", key.hex(), "-iv", iv.hex(), data=data
        )

    def gcm_open(self, key: bytes, nonce: bytes, sealed: bytes) -> bytes:
        """AES-256-GCM of a short message: the last 16 bytes are the tag. A wrong tag is an
        ``InstallError`` in both ways."""
        if len(sealed) < 16:
            raise InstallError("the key of the image does not authenticate", code=EXIT_CHECK)
        content, tag = sealed[:-16], sealed[-16:]
        if self.gcm and self.kind == "library" and self._lib is not None:
            stream = self.stream(key, nonce, gcm=True)
            try:
                stream.update(content)
                plain = stream.take()
                stream.expect(tag)
                if not stream.finish():
                    raise InstallError(
                        "the key of the image does not authenticate", code=EXIT_CHECK
                    )
            finally:
                stream.close()
            return plain
        # the program has the cipher, not the mode, on its line: GHASH by hand, as before
        counter = nonce + b"\0\0\0\1"
        blocks = self.openssl(
            "enc", "-aes-256-ecb", "-nopad", "-K", key.hex(), data=bytes(16) + counter
        )
        expected = ghash(blocks[:16], content) ^ int.from_bytes(blocks[16:32], "big")
        if not hmac.compare_digest(expected.to_bytes(16, "big"), tag):
            raise InstallError("the key of the image does not authenticate", code=EXIT_CHECK)
        start = (nonce + b"\0\0\0\2").hex()
        return self.openssl(
            "enc", "-d", "-aes-256-ctr", "-K", key.hex(), "-iv", start, data=content
        )

    # ---- ECDH

    def ecdh(self, private: bytes, peer: bytes) -> tuple[bytes, bytes]:
        """(our public key, 65 bytes in X9.63 form; the shared secret, 32 bytes) of P-256.
        ``private`` is a PEM private key, ``peer`` a point in X9.63 form."""
        if len(peer) != 65 or peer[0] != 4:
            raise InstallError("the key of the image has another form", code=EXIT_CHECK)
        if self.kind == "library" and self._lib is not None:
            return self._ecdh_library(private, peer)
        return self._ecdh_program(private, peer)

    def _ecdh_library(self, private: bytes, peer: bytes) -> tuple[bytes, bytes]:
        lib = _bind_keys(self._lib)  # type: ignore[arg-type]
        other_pem = (
            b"-----BEGIN PUBLIC KEY-----\n"
            + base64.encodebytes(P256_PREFIX + peer)
            + b"-----END PUBLIC KEY-----\n"
        )
        mine_bio = lib.BIO_new_mem_buf(private, len(private))
        other_bio = lib.BIO_new_mem_buf(other_pem, len(other_pem))
        mine = lib.PEM_read_bio_PrivateKey(mine_bio, None, None, None) if mine_bio else None
        other = lib.PEM_read_bio_PUBKEY(other_bio, None, None, None) if other_bio else None
        context = lib.EVP_PKEY_CTX_new(mine, None) if mine else None
        public: bytes | None = None
        secret = ctypes.create_string_buffer(64)
        length = CI()
        try:
            ok = other is not None and context is not None
            if ok:
                place = ctypes.c_char_p()
                size = lib.i2d_PUBKEY(mine, ctypes.byref(place))
                if size > 0:
                    public = ctypes.string_at(place, size)[-65:]
                lib.CRYPTO_free(place)
            ok = ok and public is not None
            ok = ok and lib.EVP_PKEY_derive_init(context) == 1
            ok = ok and lib.EVP_PKEY_derive_set_peer(context, other) == 1
            # *keylen is the size of the buffer going in and the size of the secret coming out:
            # the buffer must be large, and the same variable carries both (OpenSSL 1.1.1, 3, 4)
            length.value = len(secret)
            ok = ok and lib.EVP_PKEY_derive(context, secret, ctypes.byref(length)) == 1
            if not ok or length.value != 32:
                raise InstallError("the key of the image could not be unwrapped", code=EXIT_CHECK)
        finally:
            if context:
                lib.EVP_PKEY_CTX_free(context)
            if mine:
                lib.EVP_PKEY_free(mine)
            if other:
                lib.EVP_PKEY_free(other)
            if mine_bio:
                lib.BIO_free(mine_bio)
            if other_bio:
                lib.BIO_free(other_bio)
        assert public is not None
        return public, secret.raw[:32]

    def _ecdh_program(self, private: bytes, peer: bytes) -> tuple[bytes, bytes]:
        """The way of the Mac, as before: the private key goes by a file this user alone reads."""
        with tempfile.TemporaryDirectory() as folder:
            mine, other = Path(folder, "key.pem"), Path(folder, "other.pem")
            mine.write_bytes(private)
            other.write_bytes(
                b"-----BEGIN PUBLIC KEY-----\n"
                + base64.encodebytes(P256_PREFIX + peer)
                + b"-----END PUBLIC KEY-----\n"
            )
            public = self.openssl("pkey", "-in", str(mine), "-pubout", "-outform", "DER")
            shared = self.openssl("pkeyutl", "-derive", "-inkey", str(mine), "-peerkey", str(other))
        if not public.startswith(P256_PREFIX) or len(public) != len(P256_PREFIX) + 65:
            raise InstallError("the server's key is not a P-256 key", code=EXIT_CHECK)
        return public[len(P256_PREFIX) :], shared

    def openssl(self, *arguments: str, data: bytes | None = None) -> bytes:
        if sys.platform == "win32":  # none in Windows, and none is taken from elsewhere
            raise InstallError(
                "the libcrypto of this Python was not found",
                hint="extract the whole ZIP again, or take Python from python.org",
                code=EXIT_MISSING,
            )
        return run([OPENSSL, *arguments], what=f"openssl {arguments[0]}", data=data)


# ---- the choice, once ----


def _load(place: str) -> Crypto | None:
    try:
        lib = _bind(ctypes.CDLL(place))
    except (OSError, AttributeError):
        return None
    return Crypto("library", place, lib)


def pick(*, program: bool | None = None) -> Crypto:
    """The way to work. ``program`` forces the program; otherwise, on a Mac the program is the
    first (nothing changes for the user), and elsewhere the library is, the program last."""
    if program:
        return Crypto("program", "openssl")
    if sys.platform == "darwin" and Path(OPENSSL).is_file():
        return Crypto("program", "openssl")
    for place in _candidates():
        found = _load(place)
        if found is not None:
            return found
    if sys.platform == "darwin" and not Path(OPENSSL).is_file():
        raise InstallError(f"{OPENSSL} is not on this Mac", code=EXIT_MISSING)
    return Crypto("program", "openssl")


_PICKED: Crypto | None = None


def picked() -> Crypto:
    """The way chosen once for this process."""
    global _PICKED
    if _PICKED is None:
        _PICKED = pick()
    return _PICKED


def reset() -> None:
    """Forget the choice (the tests)."""
    global _PICKED
    _PICKED = None
