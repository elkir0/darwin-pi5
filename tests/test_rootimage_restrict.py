"""``tools.rootimage.restrict``: the SF_RESTRICTED flag goes into the image, offline.

The pure-Python tests build a tiny HFS+ image by hand -- a volume header at byte 1024, one
catalog extent, a header node and a leaf node -- and pin the path building, the include/exclude
selection, the one-byte flag patch, the refusals (not HFS+, extents overflow, non-empty
journal) and the idempotence.  The macOS-only tests write a real image with hdiutil, populate
it through a mount, and check the flag with ``stat``/``ls -lO`` and the volume with
``fsck_hfs``.
"""

from __future__ import annotations

import hashlib
import shutil
import struct
import subprocess
import sys
import unicodedata
from pathlib import Path

import pytest

from tools.rootimage.restrict import RestrictError, list_restricted, main, restrict_image

# --- the tiny hand-built image -------------------------------------------------
# 24 allocation blocks of 512 bytes; the volume header at block 2 (byte 1024), the catalog
# in blocks 8-23 (byte 4096): node 0 is the B-tree header, node 1 the only leaf (4096 bytes).

BLOCK = 512
NODE_SIZE = 4096
CATALOG_BLOCK = 8
CATALOG_BLOCKS = 2 * NODE_SIZE // BLOCK
TOTAL_BLOCKS = CATALOG_BLOCK + CATALOG_BLOCKS
NODE_DESCRIPTOR_SIZE = 14

# (recordType, parentID, stored name, id); the root folder record is added by the builder.
# "co/lon" is how HFS+ stores the POSIX name "co:lon".
TREE = [
    (1, 2, "sys", 10),
    (1, 10, "lib", 11),
    (2, 10, "a", 100),
    (2, 11, "b", 101),
    (2, 10, "co/lon", 105),
    (1, 2, "usr", 20),
    (1, 20, "local", 21),
    (2, 21, "c", 102),
    (2, 20, "x", 103),
    (1, 2, "other", 30),
    (2, 30, "d", 104),
]


def _key(parent: int, name: str) -> bytes:
    """An HFSPlusCatalogKey: keyLength (not counting itself), parentID, name length, UTF-16BE."""
    encoded = name.encode("utf-16-be")
    return struct.pack(">HIH", 4 + 2 + len(encoded), parent, len(name)) + encoded


def _record(parent: int, name: str, record_type: int, record_id: int, admin: int = 0) -> bytes:
    """A catalog record: key, then the data (padded to an even offset) with its adminFlags."""
    key = _key(parent, name)
    data = bytearray(48)
    struct.pack_into(">HH", data, 0, record_type, 0)  # recordType, flags
    struct.pack_into(">I", data, 4, 1 if record_type == 1 else 0)  # valence / reserved
    struct.pack_into(">I", data, 8, record_id)
    struct.pack_into(">IIIII", data, 12, 0, 0, 0, 0, 0)  # the five dates
    struct.pack_into(">II", data, 32, 0, 0)  # ownerID, groupID
    data[40] = admin  # adminFlags: SF_RESTRICTED is bit 0x08
    struct.pack_into(">H", data, 42, 0o100644)  # fileMode
    return key + bytes(data)  # the key is always even, so the data starts right after it


def _header_node(leaf_records: int) -> bytes:
    node = bytearray(NODE_SIZE)
    struct.pack_into(">IIbBHH", node, 0, 0, 0, 1, 0, 3, 0)  # kind 1 = header node
    struct.pack_into(
        ">HIIIIHHII",
        node,
        NODE_DESCRIPTOR_SIZE,
        2,  # treeDepth
        1,  # rootNode
        leaf_records,
        1,  # firstLeafNode
        1,  # lastLeafNode
        NODE_SIZE,
        255,  # maxKeyLength
        2,  # totalNodes
        0,  # freeNodes
    )
    return bytes(node)


def _leaf_node(records: list[bytes]) -> bytes:
    node = bytearray(NODE_SIZE)
    struct.pack_into(">IIbBHH", node, 0, 0, 0, -1, 1, len(records), 0)  # kind -1 = leaf
    offset = NODE_DESCRIPTOR_SIZE
    offsets = []
    for record in records:
        offsets.append(offset)
        node[offset : offset + len(record)] = record
        offset += len(record)
    for index, record_offset in enumerate(offsets):
        struct.pack_into(">H", node, NODE_SIZE - 2 * (index + 1), record_offset)
    return bytes(node)


def _tiny_image(path: Path, tree: list[tuple[int, int, str, int]] = TREE, attributes: int = 0x100):
    """Write a minimal HFSX volume at ``path``; return {stored name: file offset of adminFlags}."""
    image = bytearray(TOTAL_BLOCKS * BLOCK)
    header = bytearray(BLOCK)
    struct.pack_into(">HH", header, 0, 0x4858, 5)  # "HX", version 5
    struct.pack_into(">I", header, 4, attributes)
    struct.pack_into(">I", header, 12, 0)  # journalInfoBlock
    struct.pack_into(">I", header, 40, BLOCK)
    struct.pack_into(">I", header, 44, TOTAL_BLOCKS)
    # catalog fork: logicalSize, clumpSize, totalBlocks, then the 8 extents
    struct.pack_into(">QII", header, 272, 2 * NODE_SIZE, 2 * NODE_SIZE, CATALOG_BLOCKS)
    struct.pack_into(">II", header, 272 + 16, CATALOG_BLOCK, CATALOG_BLOCKS)  # extent 0
    image[1024 : 1024 + BLOCK] = header
    records = [_record(1, "root", 1, 2)]  # the root folder: parent 1, id 2, never touched
    admin_offsets: dict[str, int] = {}
    leaf_base = CATALOG_BLOCK * BLOCK + NODE_SIZE
    cursor = leaf_base + NODE_DESCRIPTOR_SIZE + len(records[0])
    for record_type, parent, name, record_id in tree:
        record = _record(parent, name, record_type, record_id)
        records.append(record)
        admin_offsets[name] = cursor + len(_key(parent, name)) + 40
        cursor += len(record)
    catalog = _header_node(len(records)) + _leaf_node(records)
    image[CATALOG_BLOCK * BLOCK : CATALOG_BLOCK * BLOCK + len(catalog)] = catalog
    path.write_bytes(image)
    return admin_offsets


def _patch(path: Path, offset: int, data: bytes) -> None:
    with path.open("r+b") as handle:
        handle.seek(offset)
        handle.write(data)


def _admin_byte(path: Path, offset: int) -> int:
    with path.open("rb") as handle:
        handle.seek(offset)
        return handle.read(1)[0]


# --- pure-Python tests: the hand-built image -----------------------------------


def test_selects_includes_minus_excludes_and_patches_one_byte(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    offsets = _tiny_image(image)
    report = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    assert (report.files, report.folders, report.already, report.skipped) == (4, 3, 0, 4)
    assert report.missing == []
    # the adminFlags byte of every selected record has bit 0x08 set, the others are untouched
    for name in ("sys", "lib", "a", "b", "co/lon", "usr", "x"):
        assert _admin_byte(image, offsets[name]) & 0x08, name
    for name in ("local", "c", "other", "d"):
        assert not _admin_byte(image, offsets[name]) & 0x08, name
    # the root folder record is never touched (its adminFlags sits at leaf offset 14 + 16 + 40)
    assert _admin_byte(image, CATALOG_BLOCK * BLOCK + NODE_SIZE + 14 + 16 + 40) == 0
    assert list_restricted(image) == {
        "/sys",
        "/sys/lib",
        "/sys/a",
        "/sys/lib/b",
        "/sys/co:lon",  # stored as "co/lon", reported with the POSIX ":"
        "/usr",
        "/usr/x",
    }


def test_a_second_run_reports_everything_as_already(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    first = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    second = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    assert (second.files, second.folders, second.already) == (0, 0, first.files + first.folders)


def test_dry_run_writes_nothing(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    before = hashlib.sha256(image.read_bytes()).hexdigest()
    report = restrict_image(image, ["/sys"], dry_run=True)
    assert (report.files, report.folders) == (3, 2)
    assert hashlib.sha256(image.read_bytes()).hexdigest() == before
    assert list_restricted(image) == set()


def test_missing_include_paths_are_reported(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    report = restrict_image(image, ["/sys", "/nope", "/other/deeper"])
    assert report.missing == ["/nope", "/other/deeper"]


def test_the_root_folder_is_never_selected(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    report = restrict_image(image, ["/"])
    assert (report.files, report.folders, report.skipped) == (6, 5, 0)
    assert "/" not in list_restricted(image)
    assert len(list_restricted(image)) == 11


def test_trailing_slash_paths_are_normalised_and_relative_ones_refused(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    report = restrict_image(image, ["/sys/"], ["/usr/local/"])
    assert (report.files, report.folders) == (3, 2)
    with pytest.raises(RestrictError, match="not absolute"):
        restrict_image(image, ["sys"])


def test_names_are_compared_nfd(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    stored = unicodedata.normalize("NFD", "caf\u00e9-\u00fc")  # HFSX stores names decomposed
    _tiny_image(image, [(2, 2, stored, 100)])
    nfc = unicodedata.normalize("NFC", "caf\u00e9-\u00fc")
    report = restrict_image(image, [f"/{nfc}"])
    assert report.files == 1 and report.missing == []
    assert list_restricted(image) == {"/" + stored}


def test_a_file_that_is_not_hfs_is_refused(tmp_path: Path) -> None:
    image = tmp_path / "junk.img"
    image.write_bytes(b"not a volume at all" * 256)  # big enough to hold a volume header
    with pytest.raises(RestrictError, match="not HFS"):
        restrict_image(image, ["/sys"])
    with pytest.raises(RestrictError, match="not HFS"):
        list_restricted(image)
    with pytest.raises(RestrictError, match="not a file"):
        restrict_image(tmp_path / "absent.img", ["/sys"])


def test_extents_overflow_is_refused(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    _patch(image, 1024 + 272 + 12, struct.pack(">I", CATALOG_BLOCKS + 1))  # one block too many
    with pytest.raises(RestrictError, match="extents overflow not supported"):
        restrict_image(image, ["/sys"])


def test_a_non_empty_journal_is_refused_an_empty_one_is_not(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    # journaled volume, journal info block at block 1 (byte 512), journal header at byte 1536
    _patch(image, 1024 + 4, struct.pack(">I", 0x2100))  # unmounted + journaled
    _patch(image, 1024 + 12, struct.pack(">I", 1))  # journalInfoBlock = block 1
    _patch(image, 512, struct.pack(">I8sQQ", 0x8001, b"\0" * 8, 1536, 512))
    _patch(image, 1536, struct.pack(">IIQQQIII", 0x4A4E4C78, 0x12345678, 100, 200, 512, 512, 0, 44))
    with pytest.raises(RestrictError, match="journal is not empty"):
        restrict_image(image, ["/sys"])
    _patch(image, 1536 + 8, struct.pack(">Q", 200))  # start = end = 200: the journal is empty
    assert restrict_image(image, ["/sys"]).folders == 2
    # a journal on another device (the in-FS bit unset) is not looked at either
    _patch(image, 512, struct.pack(">I8sQQ", 0x0001, b"\0" * 8, 0, 0))
    assert restrict_image(image, ["/usr"]).folders == 2  # usr and local


def test_cli_reports_and_exit_status(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    assert (
        main(
            [
                str(image),
                "--include",
                "/sys",
                "--include",
                "/usr",
                "--exclude",
                "/usr/local",
                "--dry-run",
            ]
        )
        == 0
    )
    out = capsys.readouterr().out
    assert "files:   4" in out and "folders: 3" in out and "dry run" in out
    assert main([str(image), "--include", "/sys"]) == 0
    capsys.readouterr()  # the report of that run
    assert main([str(image), "--list"]) == 0
    listed = capsys.readouterr().out.splitlines()
    assert listed == ["/sys", "/sys/a", "/sys/co:lon", "/sys/lib", "/sys/lib/b"]
    assert main([str(image), "--include", "/nope"]) == 0
    assert "missing includes: /nope" in capsys.readouterr().out
    assert main([str(tmp_path / "junk.img"), "--include", "/sys"]) == 1
    assert "error:" in capsys.readouterr().err


# --- macOS-only tests: a real image from hdiutil --------------------------------

ON_MACOS = sys.platform == "darwin" and shutil.which("hdiutil") is not None
needs_hdiutil = pytest.mark.skipif(not ON_MACOS, reason="needs macOS and hdiutil")


def _run(command: list[str]) -> str:
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(
            f"{' '.join(command)}: exit {result.returncode}: {result.stderr.strip()}"
        )
    return result.stdout


def _attach(image: Path, *extra: str, mountpoint: Path | None = None) -> str:
    command = ["hdiutil", "attach", "-nobrowse", *extra]
    if mountpoint is not None:
        command += ["-mountpoint", str(mountpoint)]
    output = _run(command + [str(image)])
    for line in output.splitlines():
        if line.startswith("/dev/"):
            return line.split()[0]
    raise RuntimeError(f"no device node in {output!r}")


def _detach(device: str) -> None:
    subprocess.run(["hdiutil", "detach", device, "-quiet"], capture_output=True, check=False)


@pytest.fixture(scope="module")
def hfs_image(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """A raw HFSX image (HX at byte 1024) holding /sys, /usr/local, /usr/x, /other and a few
    awkward names, written with hdiutil and populated through a mount."""
    if not ON_MACOS:
        pytest.skip("needs macOS and hdiutil")
    work = tmp_path_factory.mktemp("restrict")
    dmg = work / "base.dmg"
    _run(
        [
            "hdiutil",
            "create",
            "-quiet",
            "-size",
            "20m",
            "-layout",
            "NONE",
            "-fs",
            "Case-sensitive Journaled HFS+",
            "-volname",
            "T",
            "-type",
            "UDIF",
            "-ov",
            str(dmg),
        ]
    )
    raw = work / "vol.dmg"  # a UDRW conversion is a raw volume file despite the name
    _run(["hdiutil", "convert", "-quiet", "-format", "UDRW", "-o", str(raw), str(dmg)])
    with raw.open("rb") as handle:
        handle.seek(1024)
        signature = handle.read(2)
    if signature != b"HX":
        pytest.skip(f"could not produce a raw HFSX image (byte 1024 is {signature!r})")
    image = work / "test.dmg"
    shutil.copyfile(raw, image)
    mount = work / "mnt"
    device = _attach(image, mountpoint=mount)
    try:
        (mount / "sys" / "lib").mkdir(parents=True)
        (mount / "usr" / "local").mkdir(parents=True)
        (mount / "other").mkdir()
        (mount / "sys" / "a").write_text("hello\n")
        (mount / "sys" / "lib" / "b").write_text("world\n")
        (mount / "usr" / "local" / "c").write_text("c\n")
        (mount / "usr" / "x").write_text("x\n")
        (mount / "other" / "d").write_text("d\n")
        (mount / "sys" / "link").symlink_to("a")
        name = unicodedata.normalize("NFD", "café-ü")
        (mount / "sys" / name).write_text("unicode\n")
        (mount / "sys" / "co:lon").write_text("colon\n")
    finally:
        _detach(device)
    return image


@needs_hdiutil
def test_flags_what_is_selected_and_nothing_else(hfs_image: Path, tmp_path: Path) -> None:
    image = tmp_path / "vol.dmg"
    shutil.copyfile(hfs_image, image)
    report = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    # files: a, lib/b, link, café-ü, co:lon, x; folders: sys, lib, usr
    assert (report.files, report.folders) == (6, 3)
    assert report.already == 0 and report.missing == []
    mount = tmp_path / "mnt"
    device = _attach(image, "-readonly", mountpoint=mount)
    try:

        def flags(relative: str) -> int:
            # stat -f %f prints the raw BSD flags; SF_RESTRICTED is 0x80000 (524288)
            return int(_run(["stat", "-f", "%f", str(mount / relative)]).strip())

        flagged = [
            "sys",
            "sys/a",
            "sys/lib",
            "sys/lib/b",
            "sys/link",
            "sys/" + unicodedata.normalize("NFD", "café-ü"),
            "sys/co:lon",
            "usr",
            "usr/x",
        ]
        for relative in flagged:
            assert flags(relative) & 0x80000, relative  # SF_RESTRICTED
        for relative in ["usr/local", "usr/local/c", "other", "other/d", ""]:
            assert not flags(relative) & 0x80000, relative
        assert "restricted" in _run(["ls", "-lO", str(mount / "sys")])
        assert (mount / "sys" / "a").read_text() == "hello\n"  # contents are intact
        assert (mount / "sys" / "lib" / "b").read_text() == "world\n"
    finally:
        _detach(device)


@needs_hdiutil
def test_fsck_hfs_is_happy_after_the_edit(hfs_image: Path, tmp_path: Path) -> None:
    image = tmp_path / "vol.dmg"
    shutil.copyfile(hfs_image, image)
    restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    device = _attach(image, "-nomount")
    try:
        result = subprocess.run(
            ["fsck_hfs", "-n", "-f", device], capture_output=True, text=True, check=False
        )
    finally:
        _detach(device)
    output = result.stdout + result.stderr
    if result.returncode != 0 and (
        "Operation not permitted" in output or "Permission denied" in output
    ):
        pytest.skip(f"fsck_hfs needs privileges here: {output.strip()}")
    assert result.returncode == 0, output
    assert "appears to be OK" in output


@needs_hdiutil
def test_idempotence_dry_run_and_missing_on_a_real_image(
    hfs_image: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image = tmp_path / "vol.dmg"
    shutil.copyfile(hfs_image, image)
    before = hashlib.sha256(image.read_bytes()).hexdigest()
    dry = restrict_image(image, ["/sys", "/usr"], ["/usr/local"], dry_run=True)
    assert dry.files > 0 and dry.folders > 0
    assert hashlib.sha256(image.read_bytes()).hexdigest() == before  # the dry run wrote nothing
    first = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    assert (first.files, first.folders) == (dry.files, dry.folders)
    second = restrict_image(image, ["/sys", "/usr"], ["/usr/local"])
    assert (second.files, second.folders, second.already) == (0, 0, first.files + first.folders)
    assert restrict_image(image, ["/sys", "/nope"]).missing == ["/nope"]
    assert main([str(image), "--include", "/sys", "--list"]) == 0
    listed = capsys.readouterr().out.splitlines()
    assert "/sys" in listed and "/sys/a" in listed and "/other/d" not in listed


def test_the_fingerprint_says_whether_the_system_tree_is_flagged(tmp_path: Path) -> None:
    from tools.rootimage.fingerprint import ROOTLESS_MARKER, rootless_line

    plain = tmp_path / "plain.img"
    plain.write_bytes(b"\0" * 4096)
    flagged = tmp_path / "flagged.img"
    flagged.write_bytes(b"\0" * 2048 + ROOTLESS_MARKER + b"\n" + b"\0" * 2048)
    assert rootless_line(plain) == "rootless SF_RESTRICTED: not set"
    assert rootless_line(flagged) == "rootless SF_RESTRICTED: set on the system tree (ADR 0017)"
