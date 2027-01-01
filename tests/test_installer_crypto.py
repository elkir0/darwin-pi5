"""The crypto of the installer without Apple's tools: the two ways of working against the
standards, and against each other."""

from __future__ import annotations

import hashlib
import hmac
import struct
import subprocess
import tempfile
from pathlib import Path

import pytest

from tools.installer import crypto, media
from tools.installer.common import InstallError

PROGRAM = crypto.Crypto("program", "openssl")


def _library() -> crypto.Crypto | None:
    """The library way, when a libcrypto loads here."""
    crypto.reset()
    for place in crypto._candidates():  # noqa: SLF001 -- the module's own
        found = crypto._load(place)  # noqa: SLF001
        if found is not None:
            return found
    return None


LIB = _library()
needs_library = pytest.mark.skipif(LIB is None, reason="no libcrypto that loads here")
needs_program = pytest.mark.skipif(media.tool(crypto.OPENSSL) is None, reason="no openssl program")
WAYS = [PROGRAM] if media.tool(crypto.OPENSSL) is not None or LIB is None else []
WAYS += [LIB] if LIB is not None else []
by_name = pytest.mark.parametrize("way", WAYS, ids=lambda way: way.kind)


@pytest.fixture
def lib() -> crypto.Crypto:
    if LIB is None:
        pytest.skip("no libcrypto that loads here")
    return LIB  # type: ignore[return-value]


# ---- HMAC and HKDF: RFC 5869 ----


@pytest.mark.parametrize(
    ("ikm", "salt", "info", "length", "okm"),
    [
        (
            b"\x0b" * 22,
            bytes(range(13)),
            bytes(range(0xF0, 0xFA)),
            42,
            "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865",
        ),
        (
            bytes(range(0, 0x50)),
            bytes(range(0x60, 0xB0)),
            bytes(range(0xB0, 0x100)),
            82,
            "b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c"
            "59045a99cac7827271cb41c65e590e09da3275600c2f09b8367793a9aca3db71"
            "cc30c58179ec3e87c14c01d5c1f3434f1d87",
        ),
        (
            b"\x0b" * 22,
            b"",
            b"",
            42,
            "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8",
        ),
    ],
)
def test_hkdf_is_that_of_rfc_5869(
    ikm: bytes, salt: bytes, info: bytes, length: int, okm: str
) -> None:
    assert crypto.Crypto.hkdf(ikm, salt, info, length).hex() == okm


def test_the_mac_of_an_archive_is_hmac_with_the_length_of_its_salt() -> None:
    key, salt, data = bytes(range(32)), b"salt", b"data"
    want = hmac.new(key, salt + data + struct.pack("<Q", len(salt)), hashlib.sha256).digest()
    assert crypto.Crypto.hmac(key, data, salt=salt) == want
    assert crypto.Crypto.hmac(key, data) == hmac.new(key, data + bytes(8), hashlib.sha256).digest()
    assert crypto.Crypto.same(want, want) and not crypto.Crypto.same(want, data)


# ---- AES-256-CTR: NIST SP 800-38A, F.5.5 ----

CTR_KEY = bytes.fromhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4")
CTR_IV = bytes.fromhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff")
CTR_PLAIN = bytes.fromhex(
    "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
    "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710"
)
CTR_SEALED = bytes.fromhex(
    "601ec313775789a5b7a7f504bbf3d228f443e3ca4d62b59aca84e990cacaf5c5"
    "2b0930daa23de94ce87017ba2d84988ddfc9c58db67aada613c2dd08457941a6"
)


@by_name
def test_aes_256_ctr_is_that_of_nist(way: crypto.Crypto) -> None:
    assert way.ctr(CTR_KEY, CTR_IV, CTR_PLAIN) == CTR_SEALED
    assert way.ctr(CTR_KEY, CTR_IV, CTR_SEALED) == CTR_PLAIN  # its own inverse


def test_a_stream_is_decrypted_in_place_and_in_pieces(lib: crypto.Crypto) -> None:
    """No copy per block: the bytes land in the buffer of the caller, a piece at a time."""
    stream = lib.stream(CTR_KEY, CTR_IV)
    out = bytearray(len(CTR_SEALED))
    view = memoryview(out)
    counts = (
        stream.update(CTR_SEALED[:16], view[:16]),
        stream.update(CTR_SEALED[16:33], view[16:33]),
        stream.update(CTR_SEALED[33:], view[33:]),
    )
    stream.close()
    assert counts == (16, 17, 31) and bytes(out) == CTR_PLAIN
    whole = lib.stream(CTR_KEY, CTR_IV)
    assert whole.update(CTR_SEALED) == len(CTR_SEALED) and whole.take() == CTR_PLAIN
    whole.close()


def test_a_stream_refuses_what_does_not_fit(lib: crypto.Crypto) -> None:
    with pytest.raises(InstallError, match="another length"):
        lib.stream(bytes(31), CTR_IV)
    with pytest.raises(InstallError, match="another length"):
        lib.stream(CTR_KEY, CTR_IV[:15])
    with pytest.raises(ValueError):
        lib.stream(CTR_KEY, CTR_IV).update(CTR_SEALED, memoryview(bytearray(8)))
    with pytest.raises(TypeError):
        lib.stream(CTR_KEY, CTR_IV).update(CTR_SEALED[:8], memoryview(bytes(8)))


# ---- AES-256-GCM: the test cases 14, 15 and 16 of the GCM specification ----

GCM_CASES = [  # (key, iv, plain, sealed, tag), AES-256, no additional data
    (bytes(32), bytes(12), b"", b"", "530f8afbc74536b9a963b4f1c4cb738b"),
    (
        bytes(32),
        bytes(12),
        bytes(16),
        bytes.fromhex("cea7403d4d606b6e074ec5d3baf39d18"),
        "d0d1c8a799996bf0265b98b5d48ab919",
    ),
    (
        bytes(range(32)),
        bytes(12),
        bytes(60),
        bytes.fromhex(
            "0ebcb5deb52c83bd08a8a935182c9199d24356532881602f809eb383c5ff5d56"
            "4e5fe6bc2af2b80633c371f5c1ce694ea90741e6797146a550b63f26"
        ),
        "d0f5d96f999d7e520e99e20c3908ccec",
    ),
]


@by_name
@pytest.mark.parametrize(("key", "iv", "plain", "sealed", "tag"), GCM_CASES)
def test_aes_256_gcm_opens_what_the_standard_sealed(
    way: crypto.Crypto, key: bytes, iv: bytes, plain: bytes, sealed: bytes, tag: str
) -> None:
    message = sealed + bytes.fromhex(tag)
    assert way.gcm_open(key, iv, message) == plain
    with pytest.raises(InstallError, match="authenticate"):
        way.gcm_open(key, iv, message[:-1] + bytes([message[-1] ^ 1]))
    with pytest.raises(InstallError, match="authenticate"):
        way.gcm_open(key, iv, sealed + bytes(16))
    with pytest.raises(InstallError, match="authenticate"):
        way.gcm_open(key, iv, message[:7])


@needs_program
def test_a_library_without_gcm_still_opens_one_by_the_program(lib: crypto.Crypto) -> None:
    """The way is asked what it can do, not assumed: a library with no GCM (a Mac's Python 3.9
    has a LibreSSL) gives GCM to the program and keeps CTR."""
    old = crypto.Crypto("library", lib.name, lib._lib)  # noqa: SLF001 -- the module's own
    old.gcm = False
    key, iv, plain, sealed, tag = GCM_CASES[1]
    assert old.gcm_open(key, iv, sealed + bytes.fromhex(tag)) == plain
    assert old.ctr(CTR_KEY, CTR_IV, CTR_PLAIN) == CTR_SEALED
    assert crypto._probe_gcm(lib._lib) == lib.gcm  # noqa: SLF001


def test_ghash_is_that_of_the_standard() -> None:
    """Test case 2 of the GCM specification (McGrew and Viega)."""
    key = bytes.fromhex("66e94bd4ef8a2c3b884cfa59ca342b2e")
    content = bytes.fromhex("0388dace60b6a392f328c2b971b2fe78")
    assert crypto.ghash(key, content) == 0xF38CBB1AD69223DCC3457AE5B6B0F885


# ---- P-256 ECDH ----


def new_key() -> bytes:
    return PROGRAM.openssl(
        "genpkey",
        "-algorithm",
        "EC",
        "-pkeyopt",
        "ec_paramgen_curve:P-256",
        "-pkeyopt",
        "ec_param_enc:named_curve",
    )


def public_point(private: bytes) -> bytes:
    """The public key of a PEM private key, 65 bytes in X9.63 form."""
    with tempfile.TemporaryDirectory() as folder:
        mine = Path(folder, "key.pem")
        mine.write_bytes(private)
        der = PROGRAM.openssl("pkey", "-in", str(mine), "-pubout", "-outform", "DER")
    assert der.startswith(crypto.P256_PREFIX) and len(der) == len(crypto.P256_PREFIX) + 65
    return der[len(crypto.P256_PREFIX) :]


@needs_program
def test_ecdh_of_the_program_is_shared_by_both_ends() -> None:
    server, sender = new_key(), new_key()
    public, shared = PROGRAM.ecdh(sender, public_point(server))
    assert public == public_point(sender) and len(shared) == 32
    assert shared == PROGRAM.ecdh(server, public_point(sender))[1]
    with pytest.raises(InstallError, match="another form"):
        PROGRAM.ecdh(sender, bytes(64))


@needs_program
def test_ecdh_of_the_library_is_that_of_the_program(lib: crypto.Crypto) -> None:
    server, sender = new_key(), new_key()
    point = public_point(server)
    assert lib.ecdh(sender, point) == PROGRAM.ecdh(sender, point)
    assert lib.ecdh(server, public_point(sender))[1] == lib.ecdh(sender, point)[1]
    bad = bytearray(point)
    bad[-1] ^= 1
    with pytest.raises(InstallError):
        lib.ecdh(sender, bytes(bad))


@needs_program
def test_the_key_of_an_image_is_unwrapped_by_hpke_and_a_wrong_one_is_seen() -> None:
    """RFC 9180's schedule, through the installer: a sender seals a key for a server's key, as
    Apple's server does; both ways open it, and a changed byte is refused."""
    server, sender = new_key(), new_key()
    with tempfile.TemporaryDirectory() as folder:
        a, b, peer = Path(folder, "a.pem"), Path(folder, "b.pem"), Path(folder, "peer.pem")
        a.write_bytes(sender)
        b.write_bytes(server)
        peer.write_bytes(PROGRAM.openssl("pkey", "-in", str(b), "-pubout"))
        shared = PROGRAM.openssl("pkeyutl", "-derive", "-inkey", str(a), "-peerkey", str(peer))
    key, nonce = media.hpke_schedule(shared, public_point(sender), public_point(server))
    secret = bytes(range(32))
    sealed = PROGRAM.ctr(key, nonce + b"\0\0\0\2", secret)
    first = int.from_bytes(PROGRAM.ctr(key, nonce + b"\0\0\0\1", bytes(16)), "big")
    tag = crypto.ghash(PROGRAM.ctr(key, bytes(16), bytes(16)), sealed) ^ first
    wrapped = sealed + tag.to_bytes(16, "big")
    for way in WAYS:
        crypto._PICKED = way  # noqa: SLF001 -- the module's own: the way the installer will use
        assert media.unwrap_key(server, public_point(sender), wrapped) == secret
    crypto.reset()
    with pytest.raises(InstallError, match="authenticate"):
        media.unwrap_key(server, public_point(sender), wrapped[:-1] + bytes([wrapped[-1] ^ 1]))


# ---- the choice of the way ----


def test_on_a_mac_the_program_is_first_and_elsewhere_the_library(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    crypto.reset()
    on_mac = crypto.sys.platform == "darwin"
    assert crypto.picked().kind == ("program" if on_mac or LIB is None else "library")
    assert crypto.pick(program=True).kind == "program"
    if on_mac:
        monkeypatch.setattr(crypto.sys, "platform", "linux")
    crypto.reset()
    assert crypto.picked().kind == ("library" if LIB is not None else "program")
    crypto.reset()


def test_the_library_is_never_taken_by_a_bare_name_on_a_mac() -> None:
    """``/usr/lib/libcrypto.dylib``, the system's, ends a Mac's Python 3.9 ("loading libcrypto in
    an unsafe way"): on macOS the only candidate is the one ``_ssl`` was linked against."""
    places = crypto._candidates()  # noqa: SLF001 -- the module's own
    if crypto.sys.platform == "darwin":
        assert places and all(place.startswith("/") for place in places)
        assert all("libcrypto." in place for place in places)


def test_on_windows_the_library_is_the_one_beside_python(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """In ``DLLs`` of the Python that runs, or beside ``python.exe``: never one of the ``PATH``."""
    (tmp_path / "DLLs").mkdir()
    for name in ("DLLs/libcrypto-3-x64.dll", "DLLs/libssl-3-x64.dll", "libcrypto-3.dll"):
        (tmp_path / name).write_bytes(b"")
    monkeypatch.setattr(crypto.sys, "platform", "win32")
    monkeypatch.setattr(crypto.sys, "executable", str(tmp_path / "python.exe"))
    assert crypto._candidates() == [  # noqa: SLF001 -- the module's own
        str(tmp_path / "DLLs" / "libcrypto-3-x64.dll"),
        str(tmp_path / "libcrypto-3.dll"),
    ]


def test_the_probe_decides_gcm_and_nothing_else(monkeypatch: pytest.MonkeyPatch) -> None:
    """With the probe refusing, a library still loads for CTR and ECDH, and says it has no GCM."""
    monkeypatch.setattr(crypto, "_probe_gcm", lambda _lib: False)
    for place in crypto._candidates():  # noqa: SLF001 -- the module's own
        found = crypto._load(place)  # noqa: SLF001
        if found is not None:
            assert found.gcm is False and found.ctr(CTR_KEY, CTR_IV, CTR_PLAIN) == CTR_SEALED
            return
    pytest.skip("no libcrypto that loads here")


@needs_program
def test_by_the_library_a_key_never_reaches_a_command_line(
    lib: crypto.Crypto, monkeypatch: pytest.MonkeyPatch
) -> None:
    started: list[list[str]] = []
    server, sender = new_key(), new_key()
    point = public_point(server)  # made by the program before it is taken away
    monkeypatch.setattr(subprocess, "run", lambda *a, **k: started.append(list(a[0])) or b"")
    monkeypatch.setattr(subprocess, "Popen", lambda *a, **k: started.append(list(a[0])))
    lib.ctr(CTR_KEY, CTR_IV, CTR_PLAIN)
    lib.ecdh(sender, point)
    assert started == []
