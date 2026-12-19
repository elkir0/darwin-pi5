"""``tools.rootimage.owners``: macOS's owners and modes go into the root image, offline.

The pure-Python tests build a tiny HFS+ image by hand -- a volume header at byte 1024, one
catalog extent, a header node and a leaf node -- whose records carry a full
``HFSPlusBSDInfo`` (owner, group, flags, mode), and pin the default 0:0 applied to every
record including the root folder, the manifest/--set/--keep rules, the permission-bits-only
mode patch, the refusals inherited from ``tools.rootimage.restrict`` (not HFS+, non-empty
journal) and the idempotence.  The ``manifest`` subcommand is tested on a ``tmp_path``
tree.  The macOS-only test writes a real image with hdiutil, populates it through a mount,
and checks the owners with ``os.lstat`` after a read-only re-attach.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import unicodedata
from pathlib import Path

import pytest

from tools.rootimage.owners import (
    apply_owners,
    list_owners,
    main,
    read_manifest,
    write_manifest,
)
from tools.rootimage.restrict import RestrictError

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


def _record(
    parent: int,
    name: str,
    record_type: int,
    record_id: int,
    owner: int = 501,
    group: int = 20,
    admin: int = 0,
    mode: int | None = None,
) -> bytes:
    """A catalog record with a full HFSPlusBSDInfo: owner/group at data+32, flags, fileMode."""
    if mode is None:
        mode = 0o40755 if record_type == 1 else 0o100644
    key = _key(parent, name)
    data = bytearray(48)
    struct.pack_into(">HH", data, 0, record_type, 0)  # recordType, flags
    struct.pack_into(">I", data, 4, 1 if record_type == 1 else 0)  # valence / reserved
    struct.pack_into(">I", data, 8, record_id)
    struct.pack_into(">IIIII", data, 12, 0, 0, 0, 0, 0)  # the five dates
    struct.pack_into(">II", data, 32, owner, group)  # ownerID, groupID
    data[40] = admin  # adminFlags
    data[41] = 0  # ownerFlags
    struct.pack_into(">H", data, 42, mode)  # fileMode, file-type bits included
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


def _tiny_image(
    path: Path,
    tree: list[tuple[int, int, str, int]] = TREE,
    attributes: int = 0x100,
    styles: dict[str, dict] | None = None,
) -> dict[str, dict[str, int]]:
    """Write a minimal HFSX volume at ``path`` (every record owned by 501:20 by default).

    Return {stored name: {"owner", "group", "admin", "mode"}} with the file offsets of each
    field; the root folder record is stored under the name "root".  ``styles`` overrides a
    record's owner/group/admin/mode by stored name.
    """
    styles = styles or {}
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
    records: list[bytes] = []
    offsets: dict[str, dict[str, int]] = {}
    cursor = CATALOG_BLOCK * BLOCK + NODE_SIZE + NODE_DESCRIPTOR_SIZE

    def add(parent: int, name: str, record_type: int, record_id: int) -> None:
        nonlocal cursor
        record = _record(parent, name, record_type, record_id, **styles.get(name, {}))
        records.append(record)
        data = cursor + len(_key(parent, name))
        offsets[name] = {
            "owner": data + 32,
            "group": data + 36,
            "admin": data + 40,
            "mode": data + 42,
        }
        cursor += len(record)

    add(1, "root", 1, 2)  # the root folder: parent 1, id 2
    for record_type, parent, name, record_id in tree:
        add(parent, name, record_type, record_id)
    catalog = _header_node(len(records)) + _leaf_node(records)
    image[CATALOG_BLOCK * BLOCK : CATALOG_BLOCK * BLOCK + len(catalog)] = catalog
    path.write_bytes(image)
    return offsets


def _read_at(path: Path, offset: int, size: int) -> bytes:
    with path.open("rb") as handle:
        handle.seek(offset)
        return handle.read(size)


def _u32_at(path: Path, offset: int) -> int:
    return struct.unpack(">I", _read_at(path, offset, 4))[0]


def _u16_at(path: Path, offset: int) -> int:
    return struct.unpack(">H", _read_at(path, offset, 2))[0]


def _patch(path: Path, offset: int, data: bytes) -> None:
    with path.open("r+b") as handle:
        handle.seek(offset)
        handle.write(data)


def _digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


# --- pure-Python tests: the hand-built image -----------------------------------


def test_the_default_applies_to_every_record_including_the_root_folder(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    offsets = _tiny_image(image)
    original = image.read_bytes()
    report = apply_owners(image)
    assert report.records == 12  # the 11 records of TREE plus the root folder
    assert (report.from_set, report.from_manifest, report.to_default) == (0, 0, 12)
    assert (report.kept, report.already, report.manifest_missing) == (0, 0, 0)
    for name, fields in offsets.items():
        assert _u32_at(image, fields["owner"]) == 0, name
        assert _u32_at(image, fields["group"]) == 0, name
        # the mode is left as it is: the stored fileMode still has its file-type bits
        assert (
            _u16_at(image, fields["mode"]) == struct.unpack_from(">H", original, fields["mode"])[0]
        ), name
    assert list_owners(image)[0] == ("/", 0, 0, 0o755)  # the root folder, listed as "/"
    assert len(list_owners(image)) == 12
    # every byte outside the owner/group/mode fields is unchanged
    skipped: set[int] = set()
    for fields in offsets.values():
        skipped.update(range(fields["owner"], fields["owner"] + 8))
        skipped.update(range(fields["mode"], fields["mode"] + 2))
    new = image.read_bytes()
    assert len(new) == len(original)
    assert all(
        was == now or index in skipped
        for index, (was, now) in enumerate(zip(original, new, strict=True))
    )


def test_manifest_entries_are_applied_and_file_type_bits_preserved(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    offsets = _tiny_image(image)
    manifest = {
        "/sys": (0, 0, 0o700),
        "/sys/a": (282, 282, 0o600),
        "/usr/local/c": (205, 205, 0o1777),
    }
    report = apply_owners(image, manifest=manifest)
    assert (report.from_manifest, report.to_default, report.manifest_missing) == (3, 9, 0)
    assert (_u32_at(image, offsets["sys"]["owner"]), _u32_at(image, offsets["sys"]["group"])) == (
        0,
        0,
    )
    assert _u16_at(image, offsets["sys"]["mode"]) == 0o40700  # 0o40000 | 0o700
    assert (_u32_at(image, offsets["a"]["owner"]), _u32_at(image, offsets["a"]["group"])) == (
        282,
        282,
    )
    assert _u16_at(image, offsets["a"]["mode"]) == 0o100600
    assert _u16_at(image, offsets["c"]["mode"]) == 0o101777  # the sticky bit survives
    # a record the manifest does not name: default 0:0, mode untouched
    assert (_u32_at(image, offsets["d"]["owner"]), _u32_at(image, offsets["d"]["group"])) == (0, 0)
    assert _u16_at(image, offsets["d"]["mode"]) == 0o100644


def test_set_wins_over_the_manifest_and_keep_leaves_a_subtree_untouched(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    offsets = _tiny_image(image)
    manifest = {"/sys": (10, 10, 0o700), "/usr/x": (1, 1, 0o644)}
    sets = {"/sys": (0, 0, 0o755)}
    report = apply_owners(image, manifest=manifest, sets=sets, keeps=["/usr"])
    # --set wins over the manifest on /sys; the manifest still wins over --keep on /usr/x
    assert (report.from_set, report.from_manifest, report.kept, report.to_default) == (1, 1, 3, 7)
    assert report.manifest_missing == 0
    assert _u16_at(image, offsets["sys"]["mode"]) == 0o40755  # the --set mode, not the manifest's
    assert (_u32_at(image, offsets["x"]["owner"]), _u32_at(image, offsets["x"]["group"])) == (1, 1)
    assert _u16_at(image, offsets["x"]["mode"]) == 0o100644
    for name in ("usr", "local", "c"):  # under the --keep path: untouched, still 501:20
        assert _u32_at(image, offsets[name]["owner"]) == 501
        assert _u32_at(image, offsets[name]["group"]) == 20
        assert _u16_at(image, offsets[name]["mode"]) in (0o40755, 0o100644)


def test_a_record_without_file_type_bits_gets_its_owner_but_not_its_mode(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    offsets = _tiny_image(
        image, tree=TREE + [(2, 2, "plain", 106)], styles={"plain": {"mode": 0o644}}
    )
    report = apply_owners(image, sets={"/plain": (0, 0, 0o777)})
    assert report.from_set == 1
    assert (
        _u32_at(image, offsets["plain"]["owner"]),
        _u32_at(image, offsets["plain"]["group"]),
    ) == (
        0,
        0,
    )
    assert _u16_at(image, offsets["plain"]["mode"]) == 0o644  # no type bits: the mode is untouched


def test_a_second_run_writes_nothing_and_reports_everything_as_already(tmp_path: Path) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    manifest = {"/sys": (0, 0, 0o755)}
    sets = {"/other/d": (0, 0, 0o600)}
    first = apply_owners(image, manifest=manifest, sets=sets)
    assert (first.from_manifest, first.from_set, first.to_default) == (1, 1, 10)
    after_first = _digest(image)
    second = apply_owners(image, manifest=manifest, sets=sets)
    assert (second.from_set, second.from_manifest, second.to_default) == (0, 0, 0)
    assert (second.kept, second.already, second.manifest_missing) == (0, 12, 0)
    assert _digest(image) == after_first  # the second run wrote nothing


def test_dry_run_writes_nothing(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    before = _digest(image)
    report = apply_owners(image, manifest={"/sys": (0, 0, 0o755)}, dry_run=True)
    assert (report.from_manifest, report.to_default) == (1, 11)
    assert _digest(image) == before
    assert main([str(image), "--manifest", str(tmp_path / "absent.tsv")]) == 1
    assert "error:" in capsys.readouterr().err
    assert main([str(image), "--dry-run"]) == 0
    out = capsys.readouterr().out
    assert "records: 12" in out and "set to the default 0:0: 12" in out
    assert "dry run: nothing was written" in out
    assert _digest(image) == before


def test_list_prints_path_uid_gid_mode_sorted(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    assert main([str(image), "--list"]) == 0
    assert capsys.readouterr().out.splitlines() == [
        "/\t501\t20\t0755",
        "/other\t501\t20\t0755",
        "/other/d\t501\t20\t0644",
        "/sys\t501\t20\t0755",
        "/sys/a\t501\t20\t0644",
        "/sys/co:lon\t501\t20\t0644",
        "/sys/lib\t501\t20\t0755",
        "/sys/lib/b\t501\t20\t0644",
        "/usr\t501\t20\t0755",
        "/usr/local\t501\t20\t0755",
        "/usr/local/c\t501\t20\t0644",
        "/usr/x\t501\t20\t0644",
    ]
    assert list_owners(image)[0] == ("/", 501, 20, 0o755)
    assert len(list_owners(image)) == 12


def test_names_are_compared_nfd_and_relative_paths_are_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image = tmp_path / "tiny.img"
    stored = unicodedata.normalize("NFD", "café-ü")  # HFSX stores names decomposed
    offsets = _tiny_image(image, tree=[(2, 2, stored, 100)])
    nfc = unicodedata.normalize("NFC", "café-ü")
    report = apply_owners(image, sets={f"/{nfc}": (7, 8, 0o600)})
    assert report.from_set == 1 and report.manifest_missing == 0
    assert (_u32_at(image, offsets[stored]["owner"]), _u32_at(image, offsets[stored]["group"])) == (
        7,
        8,
    )
    assert _u16_at(image, offsets[stored]["mode"]) == 0o100600
    with pytest.raises(RestrictError, match="not absolute"):
        apply_owners(image, sets={"sys": (0, 0, None)})
    with pytest.raises(RestrictError, match="not absolute"):
        apply_owners(image, keeps=["usr/"])
    assert main([str(image), "--set", "sys=0:0"]) == 2  # an argument error
    assert "not absolute" in capsys.readouterr().err
    assert main([str(image), "--set", "/sys=0:0:888"]) == 2  # 888 is not octal
    assert "octal" in capsys.readouterr().err
    assert main([str(image), "--default", "0"]) == 2
    assert "UID:GID" in capsys.readouterr().err


def test_malformed_manifest_lines_are_refused_with_their_line_number(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    manifest = tmp_path / "m.tsv"
    manifest.write_text("# comment\n\n/a\t0\t0\t755\nno tabs here\n")
    with pytest.raises(RestrictError, match=rf"{re.escape(str(manifest))}:4"):
        read_manifest(manifest)
    manifest.write_text("/a\t0\t0\t755\n/b\t0\t0\t888\n")  # 888 is not octal
    with pytest.raises(RestrictError, match=rf"{re.escape(str(manifest))}:2"):
        read_manifest(manifest)
    manifest.write_text("/a\t0\t0\t100644\n")  # bits outside the permission bits
    with pytest.raises(RestrictError, match=rf"{re.escape(str(manifest))}:1"):
        read_manifest(manifest)
    manifest.write_text("relative\t0\t0\t755\n")
    with pytest.raises(RestrictError, match="not absolute"):
        read_manifest(manifest)
    manifest.write_text("/a\t0\t0\t755\n# c\n\n/b/\t501\t20\t1777\n")
    assert read_manifest(manifest) == {"/a": (0, 0, 0o755), "/b": (501, 20, 0o1777)}
    manifest.write_text("nope\n")
    assert main([str(image), "--manifest", str(manifest)]) == 1
    error = capsys.readouterr().err
    assert "error:" in error and f"{manifest}:1" in error


def test_not_hfs_not_a_file_and_a_non_empty_journal_are_refused(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    junk = tmp_path / "junk.img"
    junk.write_bytes(b"not a volume at all" * 256)  # big enough to hold a volume header
    with pytest.raises(RestrictError, match="not HFS"):
        apply_owners(junk)
    with pytest.raises(RestrictError, match="not HFS"):
        list_owners(junk)
    with pytest.raises(RestrictError, match="not a file"):
        apply_owners(tmp_path / "absent.img")
    assert main([str(junk)]) == 1
    assert "error:" in capsys.readouterr().err
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    # journaled volume, journal info block at block 1 (byte 512), journal header at byte 1536
    _patch(image, 1024 + 4, struct.pack(">I", 0x2100))  # unmounted + journaled
    _patch(image, 1024 + 12, struct.pack(">I", 1))  # journalInfoBlock = block 1
    _patch(image, 512, struct.pack(">I8sQQ", 0x8001, b"\0" * 8, 1536, 512))
    _patch(image, 1536, struct.pack(">IIQQQIII", 0x4A4E4C78, 0x12345678, 100, 200, 512, 512, 0, 44))
    with pytest.raises(RestrictError, match="journal is not empty"):
        apply_owners(image)
    _patch(image, 1536 + 8, struct.pack(">Q", 200))  # start = end = 200: the journal is empty
    assert apply_owners(image).to_default == 12


def test_cli_report_and_exit_status(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    image = tmp_path / "tiny.img"
    _tiny_image(image)
    manifest = tmp_path / "m.tsv"
    manifest.write_text("/sys\t0\t0\t755\n/nope\t1\t1\t700\n")
    arguments = [
        str(image),
        "--manifest",
        str(manifest),
        "--set",
        "/other/d=0:0:600",
        "--keep",
        "/usr",
    ]
    assert main(arguments) == 0
    assert capsys.readouterr().out.splitlines() == [
        "records: 12",
        "set from --set: 1",
        "set from the manifest: 1",
        "set to the default 0:0: 6",
        "kept: 4",
        "already as wanted: 0",
        "manifest paths not in the image: 1",
    ]
    assert main(arguments) == 0  # the second run writes nothing
    assert capsys.readouterr().out.splitlines() == [
        "records: 12",
        "set from --set: 0",
        "set from the manifest: 0",
        "set to the default 0:0: 0",
        "kept: 4",
        "already as wanted: 8",
        "manifest paths not in the image: 1",
    ]
    assert main([str(image), "--default", "501:20"]) == 0
    out = capsys.readouterr().out
    # the eight records that were 0:0 go to 501:20; the kept /usr subtree already is 501:20
    assert "set to the default 501:20: 8" in out and "already as wanted: 4" in out


# --- the manifest subcommand, on a tmp_path tree --------------------------------


def _build_volume(volume: Path) -> None:
    (volume / "sys" / "lib").mkdir(parents=True)
    (volume / "private" / "var" / "db" / "locationd").mkdir(parents=True)
    (volume / "System" / "Library" / "Templates" / "Data" / "private" / "var" / "db").mkdir(
        parents=True
    )
    (volume / "System" / "Library" / "Templates" / "Data" / "usr").mkdir(parents=True)
    (volume / "sys" / "a").write_text("hi\n")
    os.chmod(volume / "sys" / "a", 0o644)
    os.chmod(volume / "private" / "var" / "db" / "locationd", 0o755)
    os.chmod(volume / "System" / "Library" / "Templates" / "Data" / "private" / "var" / "db", 0o700)
    (volume / "System" / "Library" / "Templates" / "Data" / "usr" / "standalone").write_text("s\n")
    (volume / "sys" / "link").symlink_to("lib")  # a symlink: recorded, never followed


def _line_for(lines: list[str], path: str) -> str:
    matches = [line for line in lines if line.split("\t")[0] == path]
    assert len(matches) == 1, path
    return matches[0]


def test_the_manifest_subcommand_reads_a_volume_and_remaps_the_template(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = tmp_path / "vol"
    _build_volume(volume)
    out = tmp_path / "manifest.tsv"
    assert main(["manifest", str(volume), "--out", str(out)]) == 0
    summary = capsys.readouterr().out
    lines = out.read_text().splitlines()
    paths = [line.split("\t")[0] for line in lines]
    assert paths == sorted(paths)  # sorted by path
    assert "/System/Library/Templates/Data" not in paths  # not written under its own path
    assert "/System/Library/Templates" in paths
    # the template's contents are written as if at the root, and override the volume's own:
    # .../Data/private/var/db (mode 0700) wins over the volume's own /private/var/db (0755)
    template_db = volume / "System" / "Library" / "Templates" / "Data" / "private" / "var" / "db"
    info = os.lstat(template_db)
    assert _line_for(lines, "/private/var/db") == (
        f"/private/var/db\t{info.st_uid}\t{info.st_gid}\t{format(stat.S_IMODE(info.st_mode), 'o')}"
    )
    assert _line_for(lines, "/private/var/db").endswith("\t700")  # the template's 0700 won
    volume_locationd = os.lstat(volume / "private" / "var" / "db" / "locationd")
    assert _line_for(lines, "/private/var/db/locationd") == (
        f"/private/var/db/locationd\t{volume_locationd.st_uid}\t{volume_locationd.st_gid}"
        f"\t{format(stat.S_IMODE(volume_locationd.st_mode), 'o')}"
    )
    assert _line_for(lines, "/private/var/db/locationd").endswith("\t755")  # the volume's own entry
    assert "/usr/standalone" in paths  # a template-only entry, at the root
    # a plain entry, with the mode in octal, permission bits only, no leading zero
    info = os.lstat(volume / "sys" / "a")
    assert _line_for(lines, "/sys/a") == (
        f"/sys/a\t{info.st_uid}\t{info.st_gid}\t{format(stat.S_IMODE(info.st_mode), 'o')}"
    )
    assert _line_for(lines, "/sys/a").endswith("\t644")
    # the symlink is statted with lstat and not followed
    info = os.lstat(volume / "sys" / "link")
    assert _line_for(lines, "/sys/link") == (
        f"/sys/link\t{info.st_uid}\t{info.st_gid}\t{format(stat.S_IMODE(info.st_mode), 'o')}"
    )
    assert not any(path.startswith("/sys/link/") for path in paths)
    assert "/sys/lib" in paths and "/sys" in paths  # directories are entries too
    # the one-line summary: the number of entries and how many are not 0:0
    match = re.fullmatch(r"entries: (\d+), not 0:0: (\d+), written to (.+)", summary.strip())
    assert match is not None, summary
    assert int(match.group(1)) == len(lines)
    assert int(match.group(2)) == sum(
        1 for line in lines if tuple(int(field) for field in line.split("\t")[1:3]) != (0, 0)
    )
    # the written manifest parses back with read_manifest
    parsed = read_manifest(out)
    a_info = os.lstat(volume / "sys" / "a")
    assert parsed["/sys/a"] == (a_info.st_uid, a_info.st_gid, stat.S_IMODE(a_info.st_mode))
    assert parsed["/private/var/db"][2] == 0o700  # the template's entry won
    assert parsed["/private/var/db/locationd"][2] == 0o755


def test_the_manifest_subcommand_with_a_custom_template_and_a_refusal(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    volume = tmp_path / "vol2"
    (volume / "tmpl" / "etc").mkdir(parents=True)
    (volume / "etc").mkdir()
    (volume / "tmpl" / "etc" / "hosts").write_text("h\n")
    os.chmod(volume / "tmpl" / "etc" / "hosts", 0o444)
    out = tmp_path / "m2.tsv"
    assert main(["manifest", str(volume), "--out", str(out), "--template", "tmpl"]) == 0
    capsys.readouterr()
    lines = out.read_text().splitlines()
    paths = [line.split("\t")[0] for line in lines]
    assert "/tmpl" not in paths and "/etc" in paths and "/etc/hosts" in paths
    info = os.lstat(volume / "tmpl" / "etc" / "hosts")
    assert _line_for(lines, "/etc/hosts").endswith(f"\t{format(stat.S_IMODE(info.st_mode), 'o')}")
    not_a_directory = tmp_path / "file"
    not_a_directory.write_text("x")
    assert main(["manifest", str(not_a_directory), "--out", str(out)]) == 1
    assert "error:" in capsys.readouterr().err
    # write_manifest refuses the same way, and never writes inside the volume
    with pytest.raises(RestrictError, match="not a directory"):
        write_manifest(not_a_directory, out)


# --- macOS-only test: a real image from hdiutil ----------------------------------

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


@needs_hdiutil
def test_a_real_image_takes_the_owners_and_stays_valid(tmp_path: Path) -> None:
    work = tmp_path / "work"
    work.mkdir()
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
    try:
        device = _attach(image, mountpoint=mount)
    except RuntimeError as error:
        pytest.skip(f"hdiutil attach is not permitted here: {error}")
    try:
        (mount / "sys").mkdir()
        (mount / "sys" / "a").write_text("hello\n")
        os.chmod(mount / "sys" / "a", 0o644)
        root_mode = stat.S_IMODE(os.lstat(mount).st_mode)
    finally:
        _detach(device)
    sets = {"/sys": (0, 0, 0o700), "/sys/a": (282, 282, 0o600)}
    report = apply_owners(image, sets=sets)  # everything else, the root folder included, to 0:0
    assert report.records >= 3 and report.from_set == 2
    assert report.to_default + report.already == report.records - 2  # some were 0:0 already
    owners = dict((path, (uid, gid, mode)) for path, uid, gid, mode in list_owners(image))
    assert owners["/"] == (0, 0, root_mode)  # the root folder: 0:0, its mode left as it was
    assert owners["/sys"] == (0, 0, 0o700)
    assert owners["/sys/a"] == (282, 282, 0o600)
    before = _digest(image)
    again = apply_owners(image, sets=sets)
    assert again.already == report.records and _digest(image) == before  # idempotent
    # the real driver sees the new modes (hdiutil mounts with "noowners", so st_uid is the
    # mounting user; the modes are the volume's own)
    try:
        device = _attach(image, "-readonly", mountpoint=mount)
    except RuntimeError as error:
        pytest.skip(f"hdiutil attach is not permitted here: {error}")
    try:
        assert stat.S_IMODE(os.lstat(mount).st_mode) == root_mode
        assert stat.S_IMODE(os.lstat(mount / "sys").st_mode) == 0o700
        assert stat.S_IMODE(os.lstat(mount / "sys" / "a").st_mode) == 0o600
        assert (mount / "sys" / "a").read_text() == "hello\n"  # contents are intact
    finally:
        _detach(device)
    # and the volume is still consistent after the edit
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
