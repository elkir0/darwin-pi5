"""Write a local macOS account into a root image, as files of an overlay source.

``loginwindow`` shows its login panel, and opening a session needs a local user
account in the image's Open Directory.  This tool writes that account as plain
files under ``--out DIR``, a directory meant to be the first ``--source`` of
``tools.rootimage.overlay`` (``scripts/mkroot-macos.sh --account``): the dslocal
user record with a ShadowHash (SALTED-SHA512-PBKDF2), the marker that the
installation is finished (``/private/var/db/.AppleSetupDone``), the home
folder's skeleton, the Setup Assistant's "already seen" plist and, with
``autologin=yes``, the obfuscated ``/private/etc/kcpassword`` plus a
``com.apple.loginwindow.plist`` merged from ``--loginwindow-plist``.  The guest's
Open Directory reads the record, verifies the password, and ``loginwindow``
attempts the automatic login.

Command line::

    python -m tools.rootimage.account --config FILE --out DIR --manifest-out FILE --paths-out FILE
        [--loginwindow-plist FILE] [--iterations N] [--salt-hex HEX]

``--config`` is a text file of ``KEY=VALUE`` lines; ``#`` comment lines and blank
lines are ignored, an unknown key or a malformed line is an error that names its
line number, and a bad value names the line of its key:

    name             required; ^[a-z_][a-z0-9_-]{0,30}$
    uid              required; a decimal integer 501..60000
    gid              an integer >= 0 (default 20)
    realname         non-empty (default the name)
    password         required; non-empty, ASCII printable
    shell            an absolute path (default /bin/bash)
    autologin        yes or no (default no)
    product_version  non-empty (default 13.5)
    build_version    non-empty (default 22G74)
    secure_token_disabled
                     yes or no (default no); yes adds ``;DisabledTags;SecureToken`` to
                     ``authentication_authority``: without a Secure Enclave a password
                     change fails creating the token's credential, and the tag makes the
                     account ineligible, as on a Mac without FileVault users (the form of
                     ``third_party/refs/yzddmr6_onepluspad-2pro-macos-5c7882b/image/seed_settings.py``)

Under ``DIR`` (which must not exist, or exist empty; anything else is refused with
an error naming it) the tool writes, as guest paths:

1. ``/private/var/db/dslocal/nodes/Default/users/NAME.plist``, a binary plist
   whose every value is an array: ``name``, ``realname``, ``uid``, ``gid``,
   ``home`` (``/Users/NAME``), ``shell``, ``passwd`` (``********``), ``hint``
   (``""``), ``generateduid`` (the uppercase uuid5, in the DNS namespace, of
   ``darwintv.local-user.NAME`` -- stable across rebuilds),
   ``authentication_authority`` (``;ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>``, and
   a second element ``;DisabledTags;SecureToken`` with ``secure_token_disabled=yes``),
   ``ShadowHashData`` (a binary plist blob holding the entropy, salt and
   iterations under ``SALTED-SHA512-PBKDF2``) and ``_writers_passwd``,
   ``_writers_hint``, ``_writers_picture``, ``_writers_realname`` (each ``[NAME]``).
   The entropy is ``hashlib.pbkdf2_hmac("sha512", password, salt, iterations, 128)``
   with a 32-byte salt (``os.urandom(32)``, or ``--salt-hex``, exactly 32 bytes)
   and ``--iterations`` (default 25000, minimum 1000).
2. ``/private/var/db/.AppleSetupDone``, an empty file (0644): the marker that the
   installation is finished.  ``loginwindow`` reads it before it chooses between
   its panel and Setup Assistant (``should_run_language_chooser enter,
   appleSetupDonePresent:%d, ...``, a string of the 27.2.1 binary).  Measured
   without it, on macOS 13.5 (``docs/research/2026-12-12-macos-display-supervisor.md``)
   and on 27.2.1 (boot ``m27-b64``: ``No local users found``, then the Setup
   Assistant path, which never shows): an account in the image means the
   installation is finished, so the marker goes with every account.  None of the
   other first-run files ``loginwindow`` 27.2.1 looks for next to it is written
   (``.AppleSetupResume`` or ``.RunLanguageChooserToo`` would resume the assistant).
3. the home folder ``/Users/NAME`` (0755) with ``Public`` (0755) and ``Desktop``,
   ``Documents``, ``Downloads``, ``Library``, ``Library/Preferences``,
   ``Library/Caches``, ``Library/Keychains``, ``Library/Application Support``,
   ``Library/Logs`` (0700),
   ``/Users/NAME/.skipbuddy`` (an empty file, 0600: Setup Assistant's MiniBuddy does
   not run for the account, so ``loginwindow`` starts the Dock and the Finder --
   without it MiniBuddy, every pane skipped, never finishes; the marker of the
   OnePlus Pad 2 Pro ports of macOS 27 under ``third_party/refs/``), and
   ``/Users/NAME/Library/Preferences/com.apple.SetupAssistant.plist`` (a
   binary plist, 0600) that marks every first-run screen as seen.
4. only with ``autologin=yes``: ``/private/etc/kcpassword`` (0600), the password
   zero-padded to the next multiple of 12 (a length that is already a multiple
   of 12 gets 12 more zero bytes), each byte XORed with the key
   ``7d 89 52 23 d2 bc dd ea a3 b9 1f`` repeated; and
   ``/Library/Preferences/com.apple.loginwindow.plist`` (0644, an XML plist),
   every key of ``--loginwindow-plist`` kept, with ``autoLoginUser`` (the name)
   and ``autoLoginUserUID`` (the uid) set.  ``--loginwindow-plist`` is required
   then, and is read as XML or binary.

``--manifest-out FILE`` gets one line per path written (directories included),
sorted by path: ``GUESTPATH<TAB>UID<TAB>GID<TAB>MODE`` with MODE in octal without
a leading zero -- the format ``tools.rootimage.owners --manifest`` reads.  The
dslocal record, the setup marker, ``kcpassword`` and the loginwindow plist are ``0 0``; everything
under ``/Users/NAME``, the folder included, is ``UID GID``.  Parent directories
the tool created only to reach those paths (``/Users``, ``/private``, ...) are
not listed.  ``--paths-out FILE`` gets the same guest paths, one per line, sorted,
for the overlay's ``--paths-file``.

The modes are set with ``os.chmod`` on what the tool writes; nothing else under
``DIR`` is touched.  Usage and config errors print ``error: ...`` on stderr and
exit 2.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import re
import sys
import uuid
from dataclasses import dataclass
from pathlib import Path

DEFAULT_GID = 20
DEFAULT_SHELL = "/bin/bash"
DEFAULT_PRODUCT_VERSION = "13.5"
DEFAULT_BUILD_VERSION = "22G74"
DEFAULT_ITERATIONS = 25000
MIN_ITERATIONS = 1000
SALT_SIZE = 32
ENTROPY_SIZE = 128

NAME_RE = re.compile(r"[a-z_][a-z0-9_-]{0,30}")
DECIMAL_RE = re.compile(r"[0-9]+")
SALT_HEX_RE = re.compile(r"[0-9a-fA-F]{64}")

# The fixed key of /private/etc/kcpassword, repeated over the padded password.
KCPASSWORD_KEY = bytes((0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F))

CONFIG_KEYS = (
    "name",
    "uid",
    "gid",
    "realname",
    "password",
    "shell",
    "autologin",
    "product_version",
    "build_version",
    "secure_token_disabled",
)

# The Setup Assistant screens marked as seen, so no first-run dialog interrupts the session.
SETUP_ASSISTANT_SEEN = (
    "DidSeeCloudSetup",
    "DidSeeSiriSetup",
    "DidSeePrivacy",
    "DidSeeScreenTime",
    "DidSeeAppearanceSetup",
    "DidSeeTouchIDSetup",
    "DidSeeApplePaySetup",
    "DidSeeAccessibility",
    "DidSeeActivationLock",
    "DidSeeSyncSetup",
    "DidSeeSyncSetup2",
    "DidSeeiCloudLoginForStorageServices",
    "DidSeeLockdownMode",
    "SkipFirstLoginOptimization",
    "RunNonInteractive",
)

# The home folder's directories: 0700, except Public and the folder itself (0755).  A Mac makes
# ``Library/Keychains`` with the account; without it the Security framework fails to create the
# login keychain at the first login (m27-b76: "Creating login keychain", then its atomic file's
# "Couldn't create temp file").
HOME_PRIVATE_DIRS = (
    "Desktop",
    "Documents",
    "Downloads",
    "Library",
    "Library/Preferences",
    "Library/Caches",
    "Library/Keychains",
    "Library/Application Support",
    "Library/Logs",
)

RECORD_MODE = 0o600
SETUP_DONE_GUEST = "/private/var/db/.AppleSetupDone"
SETUP_DONE_MODE = 0o644
SKIP_BUDDY_NAME = ".skipbuddy"
SKIP_BUDDY_MODE = 0o600
SETUP_ASSISTANT_MODE = 0o600
KCPASSWORD_MODE = 0o600
LOGINWINDOW_MODE = 0o644
HOME_MODE = 0o755
HOME_PRIVATE_MODE = 0o700


class AccountError(Exception):
    """A config file or an argument is invalid, or the output directory is not empty."""


@dataclass
class AccountConfig:
    """The parsed ``--config`` file."""

    name: str
    uid: int
    password: str
    gid: int = DEFAULT_GID
    realname: str = ""
    shell: str = DEFAULT_SHELL
    autologin: bool = False
    product_version: str = DEFAULT_PRODUCT_VERSION
    build_version: str = DEFAULT_BUILD_VERSION
    secure_token_disabled: bool = False


@dataclass
class AccountReport:
    """What :func:`write_account` wrote."""

    name: str
    uid: int
    gid: int
    autologin: bool
    entries: list[tuple[str, int, int, int]]  # (guest path, uid, gid, mode), sorted by path


def parse_config(path: Path) -> AccountConfig:
    """Read a ``KEY=VALUE`` config file into an :class:`AccountConfig`.

    ``#`` comment lines and blank lines are ignored.  An unknown key or a malformed
    line raises :class:`AccountError` naming the file and the line number; a bad value
    names the line of its key; a missing required key names the key.
    """
    if not path.is_file():
        raise AccountError(f"{path}: not a file")
    values: dict[str, tuple[str, int]] = {}
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        where = f"{path}:{lineno}"
        key, separator, value = line.partition("=")
        key, value = key.strip(), value.strip()
        if not separator or not key:
            raise AccountError(f"{where}: malformed line (wanted KEY=VALUE): {raw!r}")
        if key not in CONFIG_KEYS:
            raise AccountError(f"{where}: unknown key {key!r}")
        if key in values:
            raise AccountError(
                f"{where}: duplicate key {key!r} (first set at {path}:{values[key][1]})"
            )
        values[key] = (value, lineno)

    def required(key: str) -> tuple[str, int]:
        if key not in values:
            raise AccountError(f"{path}: missing required key {key!r}")
        return values[key]

    def checked(key: str) -> tuple[str, int]:
        return values.get(key, ("", 0))

    def bad(key: str, lineno: int, message: str) -> AccountError:
        return AccountError(f"{path}:{lineno}: {key} {values[key][0]!r} {message}")

    name, name_line = required("name")
    if not NAME_RE.fullmatch(name):
        raise AccountError(
            f"{path}:{name_line}: name {name!r} does not match ^[a-z_][a-z0-9_-]{{0,30}}$"
        )
    uid_text, uid_line = required("uid")
    if not DECIMAL_RE.fullmatch(uid_text):
        raise bad("uid", uid_line, "is not a decimal integer")
    uid = int(uid_text, 10)
    if not 501 <= uid <= 60000:
        raise AccountError(f"{path}:{uid_line}: uid {uid} is outside 501..60000")
    gid_text, gid_line = checked("gid")
    gid = DEFAULT_GID
    if gid_text:
        if not DECIMAL_RE.fullmatch(gid_text):
            raise bad("gid", gid_line, "is not a decimal integer")
        gid = int(gid_text, 10)
        if gid < 0:
            raise AccountError(f"{path}:{gid_line}: gid {gid} is negative")
    password, password_line = required("password")
    if not password:
        raise AccountError(f"{path}:{password_line}: password is empty")
    if not all(0x20 <= ord(char) <= 0x7E for char in password):
        raise AccountError(f"{path}:{password_line}: password has a non-printable-ASCII byte")
    realname, realname_line = checked("realname")
    if realname_line and not realname:
        raise AccountError(f"{path}:{realname_line}: realname is empty")
    shell, shell_line = checked("shell")
    if shell_line and not shell.startswith("/"):
        raise AccountError(f"{path}:{shell_line}: shell {shell!r} is not an absolute path")
    autologin_text, autologin_line = checked("autologin")
    autologin = False
    if autologin_text:
        if autologin_text not in ("yes", "no"):
            raise bad("autologin", autologin_line, "is neither yes nor no")
        autologin = autologin_text == "yes"
    product_version, product_line = checked("product_version")
    if product_line and not product_version:
        raise AccountError(f"{path}:{product_line}: product_version is empty")
    build_version, build_line = checked("build_version")
    if build_line and not build_version:
        raise AccountError(f"{path}:{build_line}: build_version is empty")
    secure_token_text, secure_token_line = checked("secure_token_disabled")
    secure_token_disabled = False
    if secure_token_text:
        if secure_token_text not in ("yes", "no"):
            raise bad("secure_token_disabled", secure_token_line, "is neither yes nor no")
        secure_token_disabled = secure_token_text == "yes"
    return AccountConfig(
        name=name,
        uid=uid,
        password=password,
        gid=gid,
        realname=realname or name,
        shell=shell or DEFAULT_SHELL,
        autologin=autologin,
        product_version=product_version or DEFAULT_PRODUCT_VERSION,
        build_version=build_version or DEFAULT_BUILD_VERSION,
        secure_token_disabled=secure_token_disabled,
    )


def generated_uid(name: str) -> str:
    """The account's generateduid: uuid5 of ``darwintv.local-user.NAME``, uppercase."""
    return str(uuid.uuid5(uuid.NAMESPACE_DNS, "darwintv.local-user." + name)).upper()


def kcpassword(password: str) -> bytes:
    """The obfuscated ``/private/etc/kcpassword`` of ``password``.

    The password bytes are zero-padded to the next multiple of 12 (a length that is
    already a multiple of 12 gets 12 more zero bytes), then each byte is XORed with
    the fixed key repeated.
    """
    data = password.encode("ascii")
    padded = data + b"\0" * ((len(data) // 12 + 1) * 12 - len(data))
    return bytes(
        byte ^ KCPASSWORD_KEY[index % len(KCPASSWORD_KEY)] for index, byte in enumerate(padded)
    )


def user_record(config: AccountConfig, *, entropy: bytes, salt: bytes, iterations: int) -> dict:
    """The dslocal user record: every value an array, ShadowHashData a binary plist blob."""
    shadow_hash = plistlib.dumps(
        {"SALTED-SHA512-PBKDF2": {"entropy": entropy, "salt": salt, "iterations": iterations}},
        fmt=plistlib.FMT_BINARY,
    )
    name = config.name
    authorities = [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]
    if config.secure_token_disabled:
        authorities.append(";DisabledTags;SecureToken")
    return {
        "name": [name],
        "realname": [config.realname],
        "uid": [str(config.uid)],
        "gid": [str(config.gid)],
        "home": [f"/Users/{name}"],
        "shell": [config.shell],
        "passwd": ["********"],
        "hint": [""],
        "generateduid": [generated_uid(name)],
        "authentication_authority": authorities,
        "ShadowHashData": [shadow_hash],
        "_writers_passwd": [name],
        "_writers_hint": [name],
        "_writers_picture": [name],
        "_writers_realname": [name],
    }


def setup_assistant_plist(config: AccountConfig) -> dict:
    """The Setup Assistant plist of the account's home: every first-run screen seen."""
    plist: dict = {key: True for key in SETUP_ASSISTANT_SEEN}
    plist["MiniBuddyShouldLaunchToResumeSetup"] = False
    plist["MiniBuddyLaunchReason"] = 0
    plist["GestureMovieSeen"] = "none"
    plist["LastSeenCloudProductVersion"] = config.product_version
    plist["LastSeenSyncProductVersion"] = config.product_version
    plist["LastPreLoginTasksPerformedVersion"] = config.product_version
    plist["LastSeenBuddyBuildVersion"] = config.build_version
    plist["LastPreLoginTasksPerformedBuild"] = config.build_version
    return plist


def load_loginwindow_plist(path: Path) -> dict:
    """Read ``--loginwindow-plist`` (XML or binary); every key is kept by the merge."""
    if not path.is_file():
        raise AccountError(f"{path}: not a file")
    with path.open("rb") as handle:
        try:
            plist = plistlib.load(handle)
        except plistlib.InvalidFileException as error:
            raise AccountError(f"{path}: not a plist: {error}") from None
    if not isinstance(plist, dict):
        raise AccountError(f"{path}: the plist is not a dict")
    return plist


def write_account(
    out: Path,
    config: AccountConfig,
    *,
    loginwindow_plist: Path | None = None,
    iterations: int = DEFAULT_ITERATIONS,
    salt: bytes | None = None,
) -> AccountReport:
    """Write the account's files under the guest root ``out``; return the report.

    ``out`` must not exist or be an empty directory; anything else is refused with an
    error naming it.  The salt is ``salt`` or 32 random bytes; the entropy is the
    PBKDF2-SHA512 of the password with it.  With ``autologin``, ``loginwindow_plist``
    is required and its keys are kept in the merged loginwindow plist.  The entries of
    the returned report are ``(guest path, uid, gid, mode)`` sorted by path.
    """
    if config.autologin and loginwindow_plist is None:
        raise AccountError("--loginwindow-plist is required when autologin=yes")
    if iterations < MIN_ITERATIONS:
        raise AccountError(f"iterations {iterations} is below the minimum {MIN_ITERATIONS}")
    if salt is None:
        salt = os.urandom(SALT_SIZE)
    if len(salt) != SALT_SIZE:
        raise AccountError(f"the salt is {len(salt)} bytes, wanted {SALT_SIZE}")
    merged_loginwindow = load_loginwindow_plist(loginwindow_plist) if config.autologin else None
    if out.exists():
        if not out.is_dir() or any(out.iterdir()):
            raise AccountError(f"{out}: exists and is not empty; refusing to write into it")
    else:
        out.mkdir(parents=True)

    entropy = hashlib.pbkdf2_hmac(
        "sha512", config.password.encode("ascii"), salt, iterations, ENTROPY_SIZE
    )
    entries: list[tuple[str, int, int, int]] = []

    def host(guest: str) -> Path:
        return out / guest.lstrip("/")

    def write_file(guest: str, data: bytes, mode: int, uid: int, gid: int) -> None:
        path = host(guest)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        os.chmod(path, mode)
        entries.append((guest, uid, gid, mode))

    def make_dir(guest: str, mode: int, uid: int, gid: int) -> None:
        path = host(guest)
        path.mkdir(parents=True, exist_ok=True)
        os.chmod(path, mode)
        entries.append((guest, uid, gid, mode))

    name = config.name
    record = plistlib.dumps(
        user_record(config, entropy=entropy, salt=salt, iterations=iterations),
        fmt=plistlib.FMT_BINARY,
    )
    write_file(
        f"/private/var/db/dslocal/nodes/Default/users/{name}.plist", record, RECORD_MODE, 0, 0
    )
    # An account in the image means the installation is finished (the module docstring, item 2):
    # without the marker, loginwindow waits for a Setup Assistant that never shows.
    write_file(SETUP_DONE_GUEST, b"", SETUP_DONE_MODE, 0, 0)
    make_dir(f"/Users/{name}", HOME_MODE, config.uid, config.gid)
    make_dir(f"/Users/{name}/Public", HOME_MODE, config.uid, config.gid)
    for relative in HOME_PRIVATE_DIRS:
        make_dir(f"/Users/{name}/{relative}", HOME_PRIVATE_MODE, config.uid, config.gid)
    write_file(f"/Users/{name}/{SKIP_BUDDY_NAME}", b"", SKIP_BUDDY_MODE, config.uid, config.gid)
    setup = plistlib.dumps(setup_assistant_plist(config), fmt=plistlib.FMT_BINARY)
    write_file(
        f"/Users/{name}/Library/Preferences/com.apple.SetupAssistant.plist",
        setup,
        SETUP_ASSISTANT_MODE,
        config.uid,
        config.gid,
    )
    if config.autologin:
        assert merged_loginwindow is not None
        write_file("/private/etc/kcpassword", kcpassword(config.password), KCPASSWORD_MODE, 0, 0)
        merged_loginwindow["autoLoginUser"] = name
        merged_loginwindow["autoLoginUserUID"] = config.uid
        write_file(
            "/Library/Preferences/com.apple.loginwindow.plist",
            plistlib.dumps(merged_loginwindow, fmt=plistlib.FMT_XML),
            LOGINWINDOW_MODE,
            0,
            0,
        )
    entries.sort(key=lambda entry: entry[0])
    return AccountReport(
        name=name, uid=config.uid, gid=config.gid, autologin=config.autologin, entries=entries
    )


def write_outputs(
    manifest_out: Path, paths_out: Path, entries: list[tuple[str, int, int, int]]
) -> None:
    """Write the owners manifest and the paths file of ``entries`` (both sorted by path).

    The manifest is ``GUESTPATH<TAB>UID<TAB>GID<TAB>MODE`` per line, MODE in octal
    without a leading zero; the paths file is one guest path per line.
    """
    manifest_out.parent.mkdir(parents=True, exist_ok=True)
    paths_out.parent.mkdir(parents=True, exist_ok=True)
    manifest_out.write_text(
        "".join(f"{path}\t{uid}\t{gid}\t{format(mode, 'o')}\n" for path, uid, gid, mode in entries),
        encoding="utf-8",
    )
    paths_out.write_text(
        "".join(f"{path}\n" for path, _uid, _gid, _mode in entries), encoding="utf-8"
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.account",
        description="Write a local macOS account into a root image's overlay source, as files.",
    )
    parser.add_argument(
        "--config", type=Path, required=True, metavar="FILE", help="the KEY=VALUE config file"
    )
    parser.add_argument(
        "--out",
        type=Path,
        required=True,
        metavar="DIR",
        help="the guest root to write under (must be empty or absent)",
    )
    parser.add_argument(
        "--manifest-out",
        type=Path,
        required=True,
        metavar="FILE",
        help="the owners manifest to write: GUESTPATH<TAB>UID<TAB>GID<TAB>MODE per line, sorted",
    )
    parser.add_argument(
        "--paths-out",
        type=Path,
        required=True,
        metavar="FILE",
        help="the guest paths written, one per line, sorted (the overlay's --paths-file)",
    )
    parser.add_argument(
        "--loginwindow-plist",
        type=Path,
        default=None,
        metavar="FILE",
        help="the loginwindow plist to merge autoLoginUser into (required when autologin=yes)",
    )
    parser.add_argument(
        "--iterations",
        type=int,
        default=DEFAULT_ITERATIONS,
        metavar="N",
        help=f"the PBKDF2 iterations of the ShadowHash "
        f"(default {DEFAULT_ITERATIONS}, minimum {MIN_ITERATIONS})",
    )
    parser.add_argument(
        "--salt-hex",
        default=None,
        metavar="HEX",
        help="the 32-byte ShadowHash salt as 64 hex digits (default: random)",
    )
    args = parser.parse_args(argv)
    try:
        config = parse_config(args.config)
        salt = None
        if args.salt_hex is not None:
            if not SALT_HEX_RE.fullmatch(args.salt_hex):
                raise AccountError("--salt-hex must be 64 hex digits (32 bytes)")
            salt = bytes.fromhex(args.salt_hex)
        report = write_account(
            args.out,
            config,
            loginwindow_plist=args.loginwindow_plist,
            iterations=args.iterations,
            salt=salt,
        )
        write_outputs(args.manifest_out, args.paths_out, report.entries)
    except AccountError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"user: {report.name} (uid {report.uid}, gid {report.gid})")
    print(f"paths written: {len(report.entries)}")
    print(f"autologin: {'yes' if report.autologin else 'no'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
