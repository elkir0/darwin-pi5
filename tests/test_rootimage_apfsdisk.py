"""``tools.rootimage.apfsdisk``: the APFS disk recipe's plan, plist parsers and UUID JSON.

The unit tests feed the parsers canned ``diskutil``/``hdiutil`` plist outputs (the shapes the real
tools print on this host: a raw whole-disk APFS image and a GPT one) and check the argument plan's
assignments and errors, the size and ``df`` parsing, the UUID report written to disk, and the
privileged commands printed for the author.

The integration test (skipped when ``hdiutil`` is absent, i.e. off macOS) builds a tiny synthetic
APFS image with a file in it plus a tiny fake cryptex image, runs ``scripts/mkapfs-macos.sh`` on
them in a temporary directory with the lab's account, and checks the built image: the volumes and
their roles through ``diskutil apfs list``, the cryptex unpacked under ``Preboot/Cryptexes/OS``,
the account's files on Data, the privileged script, and the UUID JSON.
"""

from __future__ import annotations

import json
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tools.rootimage import apfsdisk
from tools.rootimage.apfsdisk import (
    APFS_CONTAINER_HINT,
    APFS_VOLUME_HINT,
    PlanError,
    ToolError,
    build_plan,
    build_uuid_report,
    format_attach,
    format_plan,
    format_snapshot,
    format_summary,
    main,
    parse_apfs_list,
    parse_attach_entities,
    parse_df_k,
    parse_imageinfo,
    parse_size,
    parse_volume_info,
    privileged_commands,
    system_volume,
    volume_uuid,
    write_uuid_report,
)

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / "configs" / "macos-27" / "lab"

UUID_RE = re.compile(r"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$")

# A canned "hdiutil imageinfo -plist" of the decrypted restore images: a raw image of a whole-disk
# APFS container (class CRawDiskImage, format UDRW, no partition scheme).
IMAGEINFO = plistlib.dumps(
    {
        "Class Name": "CRawDiskImage",
        "Format": "UDRW",
        "Properties": {"Encrypted": False, "Compressed": "no", "Partitioned": False},
        "Size Information": {
            "Total Bytes": 2894069760,
            "Sector Count": 5652480,
            "Total Non-Empty Bytes": 2894069760,
        },
        "partitions": {
            "partition-scheme": "none",
            "block-size": 512,
            "partitions": [
                {
                    "partition-name": "disque entier",
                    "partition-start": 0,
                    "partition-synthesized": True,
                    "partition-length": 5652480,
                    "partition-hint": "Apple_APFS",
                    "partition-filesystems": {"APFS": "Untitled"},
                }
            ],
        },
    }
)

# A canned "hdiutil attach -nomount -plist" of that raw image: the container scheme on the whole
# disk, one volume, and the backing store with no hint.
ATTACH_WHOLE_DISK = plistlib.dumps(
    {
        "system-entities": [
            {
                "content-hint": APFS_CONTAINER_HINT,
                "dev-entry": "/dev/disk21",
                "potentially-mountable": False,
            },
            {
                "content-hint": APFS_VOLUME_HINT,
                "dev-entry": "/dev/disk21s1",
                "potentially-mountable": True,
                "volume-kind": "apfs",
            },
            {"dev-entry": "/dev/disk20", "potentially-mountable": False},
        ]
    }
)

# The same attach for a GPT image: a partition scheme, the APFS partition, the synthesized
# container, and a volume already mounted.
ATTACH_GPT = plistlib.dumps(
    {
        "system-entities": [
            {
                "content-hint": "GUID_partition_scheme",
                "dev-entry": "/dev/disk18",
                "potentially-mountable": False,
            },
            {
                "content-hint": "Apple_APFS",
                "dev-entry": "/dev/disk18s1",
                "potentially-mountable": False,
            },
            {
                "content-hint": APFS_VOLUME_HINT,
                "dev-entry": "/dev/disk19s1",
                "potentially-mountable": True,
                "mount-point": "/Volumes/Seed",
                "volume-kind": "apfs",
            },
            {
                "content-hint": APFS_CONTAINER_HINT,
                "dev-entry": "/dev/disk19",
                "potentially-mountable": False,
            },
        ]
    }
)


# The system-entities of the same GPT image with two APFS containers instead of one: partition 1
# is the small iSC container (a lone xART volume), partition 2 the main one (System, Data,
# Preboot, VM, Update).  ``small_first`` puts the small container's entities before the main
# one's, so both plist orders are covered.
def _two_container_entities(small_first: bool) -> list[dict]:
    scheme: list[dict] = [
        {
            "content-hint": "GUID_partition_scheme",
            "dev-entry": "/dev/disk30",
            "potentially-mountable": False,
        },
        {
            "content-hint": "Apple_APFS",
            "dev-entry": "/dev/disk30s1",
            "potentially-mountable": False,
        },
        {
            "content-hint": "Apple_APFS",
            "dev-entry": "/dev/disk30s2",
            "potentially-mountable": False,
        },
    ]

    def container(device: str, volumes: list[str]) -> list[dict]:
        entities: list[dict] = [
            {
                "content-hint": APFS_CONTAINER_HINT,
                "dev-entry": device,
                "potentially-mountable": False,
            }
        ]
        entities += [
            {
                "content-hint": APFS_VOLUME_HINT,
                "dev-entry": volume,
                "potentially-mountable": True,
                "volume-kind": "apfs",
            }
            for volume in volumes
        ]
        return entities

    small = container("/dev/disk32", ["/dev/disk32s1"])
    main = container("/dev/disk31", [f"/dev/disk31s{index}" for index in range(1, 6)])
    return scheme + (small + main if small_first else main + small)


# The small container comes after the main one: keeping the last container seen picks the small
# one, so this is the fixture that fails on the old parser.
ATTACH_GPT_TWO_CONTAINERS = plistlib.dumps(
    {"system-entities": _two_container_entities(small_first=False)}
)

# The small container comes before the main one: also the main one, but ``CONTAINERS`` is in the
# other order.
ATTACH_GPT_TWO_CONTAINERS_SMALL_FIRST = plistlib.dumps(
    {"system-entities": _two_container_entities(small_first=True)}
)

# A canned "diskutil apfs list -plist" of the restore image's container: one System volume.
APFS_LIST = plistlib.dumps(
    {
        "Containers": [
            {
                "APFSContainerUUID": "EF7B7313-46E3-4281-8839-27080CBAC173",
                "ContainerReference": "disk21",
                "CapacityCeiling": 14289993728,
                "PhysicalStores": [{"DeviceIdentifier": "disk20", "Size": 14289993728}],
                "Volumes": [
                    {
                        "APFSVolumeUUID": "368C57E1-2C56-4EE3-8238-AA5CA2E8187D",
                        "DeviceIdentifier": "disk21s1",
                        "Name": "Macintosh HD",
                        "Roles": ["System"],
                        "Sealed": False,
                    }
                ],
            }
        ]
    }
)

# The same shape with Data, Preboot and VM added, Data grouped with System.
APFS_LIST_FULL = plistlib.dumps(
    {
        "Containers": [
            {
                "APFSContainerUUID": "EF7B7313-46E3-4281-8839-27080CBAC173",
                "ContainerReference": "disk21",
                "Volumes": [
                    {
                        "APFSVolumeUUID": "368C57E1-2C56-4EE3-8238-AA5CA2E8187D",
                        "DeviceIdentifier": "disk21s1",
                        "Name": "Macintosh HD",
                        "Roles": ["System"],
                    },
                    {
                        "APFSVolumeUUID": "A019DC40-DCC4-489C-B80C-B55EE53B3464",
                        "DeviceIdentifier": "disk21s2",
                        "Name": "Macintosh HD - Data",
                        "Roles": ["Data"],
                    },
                    {
                        "APFSVolumeUUID": "D3F1A2B3-0000-4000-8000-0000000000B0",
                        "DeviceIdentifier": "disk21s3",
                        "Name": "Preboot",
                        "Roles": ["Preboot"],
                    },
                    {
                        "APFSVolumeUUID": "D3F1A2B3-0000-4000-8000-0000000000C0",
                        "DeviceIdentifier": "disk21s4",
                        "Name": "VM",
                        "Roles": ["VM"],
                    },
                ],
            }
        ]
    }
)

# A canned "diskutil info -plist /dev/diskX": a grouped, mounted volume.
VOLUME_INFO_GROUPED = plistlib.dumps(
    {
        "DeviceIdentifier": "disk21s2",
        "VolumeUUID": "A019DC40-DCC4-489C-B80C-B55EE53B3464",
        "APFSVolumeGroupID": "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6",
        "MountPoint": "/Volumes/Macintosh HD - Data",
        "Name": "Macintosh HD - Data",
        "Sealed": "No",
    }
)

# One ungrouped, not mounted.
VOLUME_INFO_PLAIN = plistlib.dumps(
    {
        "DeviceIdentifier": "disk21s3",
        "VolumeUUID": "D3F1A2B3-0000-4000-8000-0000000000B0",
        "MountPoint": "Not Mounted",
        "Name": "Preboot",
        "Sealed": "No",
    }
)

# A snapshot as build_snapshot writes it, ungrouped (the -groupWith refusal's fallback).
SNAPSHOT_UNGROUPED = {
    "container": {"device": "disk21", "uuid": "EF7B7313-46E3-4281-8839-27080CBAC173"},
    "volumes": [
        {
            "index": 0,
            "device": "disk21s1",
            "uuid": "368C57E1-2C56-4EE3-8238-AA5CA2E8187D",
            "name": "Macintosh HD",
            "roles": ["System"],
            "role": "S",
            "sealed": False,
            "volume_group_uuid": None,
            "mount_point": None,
        },
        {
            "index": 1,
            "device": "disk21s2",
            "uuid": "A019DC40-DCC4-489C-B80C-B55EE53B3464",
            "name": "Macintosh HD - Data",
            "roles": ["Data"],
            "role": "D",
            "sealed": False,
            "volume_group_uuid": None,
            "mount_point": None,
        },
        {
            "index": 2,
            "device": "disk21s3",
            "uuid": "D3F1A2B3-0000-4000-8000-0000000000B0",
            "name": "Preboot",
            "roles": ["Preboot"],
            "role": "B",
            "sealed": False,
            "volume_group_uuid": None,
            "mount_point": None,
        },
        {
            "index": 3,
            "device": "disk21s4",
            "uuid": "D3F1A2B3-0000-4000-8000-0000000000C0",
            "name": "VM",
            "roles": ["VM"],
            "role": "V",
            "sealed": False,
            "volume_group_uuid": None,
            "mount_point": None,
        },
    ],
}

# The same, with System and Data sharing a volume group (the -groupWith success).
SNAPSHOT_GROUPED = json.loads(json.dumps(SNAPSHOT_UNGROUPED))
for volume in SNAPSHOT_GROUPED["volumes"][:2]:
    volume["volume_group_uuid"] = "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6"


def _plan_kwargs(tmp_path: Path, **overrides) -> list[str]:
    os_image = tmp_path / "os.dmg"
    os_image.write_bytes(b"x" * 4096)
    cryptex = tmp_path / "cryptex.dmg"
    cryptex.write_bytes(b"y" * 1024)
    args = [
        "--os",
        str(os_image),
        "--cryptex",
        str(cryptex),
        "--out",
        str(tmp_path / "base.img"),
        "--size",
        "64g",
    ]
    for key, value in overrides.items():
        args += [f"--{key.replace('_', '-')}", str(value)]
    return args


def _assignments(text: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for line in text.splitlines():
        key, separator, value = line.partition("=")
        assert separator, line
        result[key] = value
    return result


def _words(value: str) -> list[str]:
    """The words a space-separated assignment holds, as ``for word in $VAR`` would split them."""
    (text,) = shlex.split(value)
    return text.split()


# ---------------------------------------------------------------- sizes and df


def test_parse_size_hdiutil_syntax() -> None:
    assert parse_size("64g") == 64 * 1024**3
    assert parse_size("64G") == 64 * 1024**3
    assert parse_size("300m") == 300 * 1024**2
    assert parse_size("1k") == 1024
    assert parse_size("2b") == 1024  # b is 512-byte blocks
    assert parse_size("1024") == 1024
    assert parse_size(" 1.5g ") == int(1.5 * 1024**3)


@pytest.mark.parametrize("bad", ["", "abc", "64x", "-5g", "g", "1 2g"])
def test_parse_size_rejects(bad: str) -> None:
    with pytest.raises(PlanError):
        parse_size(bad)


def test_parse_df_k_single_line() -> None:
    text = (
        "Filesystem 1024-blocks Used Available Capacity iused ifree %iused Mounted on\n"
        "/dev/disk3s5 971350180 903917648 32272684 97% 6464919 322726880 2% /System/Volumes/Data\n"
    )
    used, avail = parse_df_k(text)
    assert used == 903917648 * 1024
    assert avail == 32272684 * 1024


def test_parse_df_k_wrapped_device_line() -> None:
    text = (
        "Filesystem 1024-blocks Used Available Capacity iused ifree %iused Mounted on\n"
        "/dev/disk3s5\n"
        "971350180 903917648 32272684 97% 6464919 322726880 2% /System/Volumes/Data\n"
    )
    used, avail = parse_df_k(text)
    assert (used, avail) == (903917648 * 1024, 32272684 * 1024)


def test_parse_df_k_garbage() -> None:
    with pytest.raises(PlanError):
        parse_df_k("Filesystem 1024-blocks\n")


# ---------------------------------------------------------------- plist parsers


def test_parse_imageinfo_raw_apfs() -> None:
    info = parse_imageinfo(IMAGEINFO)
    assert info.class_name == "CRawDiskImage"
    assert info.format == "UDRW"
    assert info.partition_scheme == "none"
    assert info.partition_hint == "Apple_APFS"
    assert info.total_bytes == 2894069760
    assert info.sector_count == 5652480
    assert info.block_size == 512


def test_parse_imageinfo_rejects_non_plist() -> None:
    with pytest.raises(ToolError):
        parse_imageinfo(b"not a plist")


def test_parse_attach_entities_whole_disk_apfs() -> None:
    info = parse_attach_entities(ATTACH_WHOLE_DISK)
    assert info.whole_disk == "/dev/disk20"
    assert info.container == "/dev/disk21"
    assert [(v.device, v.mount_point) for v in info.volumes] == [("/dev/disk21s1", None)]


def test_parse_attach_entities_gpt_with_mount() -> None:
    info = parse_attach_entities(ATTACH_GPT)
    assert info.whole_disk == "/dev/disk18"
    assert info.container == "/dev/disk19"
    assert [(v.device, v.mount_point) for v in info.volumes] == [("/dev/disk19s1", "/Volumes/Seed")]


def test_parse_attach_entities_requires_a_container() -> None:
    with pytest.raises(ToolError):
        parse_attach_entities(plistlib.dumps({"system-entities": [{"dev-entry": "/dev/disk1"}]}))


def test_format_attach_assignments_and_prefix() -> None:
    text = format_attach(parse_attach_entities(ATTACH_GPT), "CRYPT_")
    assignments = _assignments(text)
    assert assignments["CRYPT_WHOLE"] == "/dev/disk18"
    assert assignments["CRYPT_CONTAINER"] == "/dev/disk19"
    assert assignments["CRYPT_VOLUMES"] == "/dev/disk19s1"
    assert assignments["CRYPT_MOUNT_disk19s1"] == "/Volumes/Seed"


@pytest.mark.parametrize(
    ("data", "containers"),
    [
        (ATTACH_GPT_TWO_CONTAINERS, ["/dev/disk31", "/dev/disk32"]),
        (ATTACH_GPT_TWO_CONTAINERS_SMALL_FIRST, ["/dev/disk32", "/dev/disk31"]),
    ],
    ids=["small-container-after-main", "small-container-before-main"],
)
def test_parse_attach_entities_two_containers_picks_the_main_one(
    data: bytes, containers: list[str]
) -> None:
    info = parse_attach_entities(data)
    assert info.whole_disk == "/dev/disk30"
    # the main container is the one five volumes attach to, whichever order the plist has
    assert info.container == "/dev/disk31"
    assert info.containers == containers
    assert sorted(volume.device for volume in info.volumes) == [
        "/dev/disk31s1",
        "/dev/disk31s2",
        "/dev/disk31s3",
        "/dev/disk31s4",
        "/dev/disk31s5",
        "/dev/disk32s1",
    ]


def test_parse_attach_entities_breaks_a_volume_tie_by_plist_order() -> None:
    # one volume per container: the first container of the plist wins
    tie = plistlib.dumps(
        {
            "system-entities": [
                {
                    "content-hint": "GUID_partition_scheme",
                    "dev-entry": "/dev/disk30",
                    "potentially-mountable": False,
                },
                {
                    "content-hint": APFS_CONTAINER_HINT,
                    "dev-entry": "/dev/disk32",
                    "potentially-mountable": False,
                },
                {"content-hint": APFS_VOLUME_HINT, "dev-entry": "/dev/disk32s1"},
                {
                    "content-hint": APFS_CONTAINER_HINT,
                    "dev-entry": "/dev/disk31",
                    "potentially-mountable": False,
                },
                {"content-hint": APFS_VOLUME_HINT, "dev-entry": "/dev/disk31s1"},
            ]
        }
    )
    info = parse_attach_entities(tie)
    assert info.container == "/dev/disk32"
    assert info.containers == ["/dev/disk32", "/dev/disk31"]


def test_format_attach_two_containers_lists_them_all() -> None:
    assignments = _assignments(format_attach(parse_attach_entities(ATTACH_GPT_TWO_CONTAINERS)))
    assert assignments["WHOLE"] == "/dev/disk30"
    assert assignments["CONTAINER"] == "/dev/disk31"
    assert _words(assignments["CONTAINERS"]) == ["/dev/disk31", "/dev/disk32"]
    assert _words(assignments["VOLUMES"]) == [
        "/dev/disk31s1",
        "/dev/disk31s2",
        "/dev/disk31s3",
        "/dev/disk31s4",
        "/dev/disk31s5",
        "/dev/disk32s1",
    ]
    prefixed = _assignments(
        format_attach(parse_attach_entities(ATTACH_GPT_TWO_CONTAINERS_SMALL_FIRST), "CRYPT_")
    )
    assert prefixed["CRYPT_CONTAINER"] == "/dev/disk31"
    assert _words(prefixed["CRYPT_CONTAINERS"]) == ["/dev/disk32", "/dev/disk31"]


def test_parse_apfs_list_roles_and_uuids() -> None:
    containers = parse_apfs_list(APFS_LIST)
    assert len(containers) == 1
    container = containers[0]
    assert container.device == "disk21"
    assert container.uuid == "EF7B7313-46E3-4281-8839-27080CBAC173"
    assert len(container.volumes) == 1
    volume = container.volumes[0]
    assert volume.device == "disk21s1"
    assert volume.uuid == "368C57E1-2C56-4EE3-8238-AA5CA2E8187D"
    assert volume.name == "Macintosh HD"
    assert volume.roles == ["System"]
    assert volume.role == "S"


def test_parse_apfs_list_full_roles() -> None:
    container = parse_apfs_list(APFS_LIST_FULL)[0]
    assert [v.role for v in container.volumes] == ["S", "D", "B", "V"]


def test_parse_volume_info_grouped_and_plain() -> None:
    grouped = parse_volume_info(VOLUME_INFO_GROUPED)
    assert grouped.device == "disk21s2"
    assert grouped.uuid == "A019DC40-DCC4-489C-B80C-B55EE53B3464"
    assert grouped.volume_group_uuid == "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6"
    assert grouped.mount_point == "/Volumes/Macintosh HD - Data"
    assert grouped.sealed is False
    plain = parse_volume_info(VOLUME_INFO_PLAIN)
    assert plain.volume_group_uuid is None
    assert plain.mount_point is None


def test_system_volume_falls_back_to_the_first_volume() -> None:
    volumes = SNAPSHOT_UNGROUPED["volumes"]
    assert system_volume(volumes)["device"] == "disk21s1"
    no_role = json.loads(json.dumps(volumes))
    no_role[0]["role"] = None
    no_role[0]["roles"] = []
    assert system_volume(no_role)["device"] == "disk21s1"
    assert system_volume([]) is None


# ---------------------------------------------------------------- the plan


def test_plan_valid_build(tmp_path: Path) -> None:
    account = tmp_path / "account.conf"
    account.write_text("name=dtv\nuid=501\npassword=x\nautologin=yes\n", encoding="utf-8")
    loginwindow = tmp_path / "loginwindow.plist"
    loginwindow.write_text("<plist/>", encoding="utf-8")
    plan = build_plan(
        _plan_kwargs(
            tmp_path, account=account, loginwindow_plist=loginwindow, json=tmp_path / "base.json"
        )
    )
    assert plan.out == tmp_path / "base.img"
    assert plan.size_text == "64g"
    assert plan.size_bytes == 64 * 1024**3
    assert plan.account == account
    assert plan.loginwindow_plist == loginwindow
    assert plan.json == tmp_path / "base.json"
    assert plan.work == tmp_path / "base.img.work"
    assert plan.min_free_gib == 15
    assert plan.print_privileged is False
    assignments = _assignments(format_plan(plan))
    assert assignments["OS"] == str(tmp_path / "os.dmg")
    assert assignments["SIZE_BYTES"] == str(64 * 1024**3)
    assert assignments["PRINT_PRIVILEGED"] == "0"
    # the assignments must be evaluable shell
    assert (
        subprocess.run(
            [
                "bash",
                "-c",
                'eval "$1"; test "$OUT" = "$2" && test "$SIZE_BYTES" = "$3"',
                "_",
                format_plan(plan),
                str(plan.out),
                str(plan.size_bytes),
            ],
            check=True,
        ).returncode
        == 0
    )


def test_plan_requires_the_four_options(tmp_path: Path) -> None:
    args = _plan_kwargs(tmp_path)
    for missing in ("--os", "--cryptex", "--out", "--size"):
        trimmed = args.copy()
        index = trimmed.index(missing)
        del trimmed[index : index + 2]
        with pytest.raises(PlanError):
            build_plan(trimmed)


def test_plan_rejects_a_missing_image(tmp_path: Path) -> None:
    args = _plan_kwargs(tmp_path)
    args[1] = str(tmp_path / "nope.dmg")
    with pytest.raises(PlanError, match="no such image"):
        build_plan(args)


def test_plan_rejects_an_existing_out(tmp_path: Path) -> None:
    args = _plan_kwargs(tmp_path)
    (tmp_path / "base.img").write_bytes(b"")
    with pytest.raises(PlanError, match="never overwrites"):
        build_plan(args)


def test_plan_rejects_a_size_below_the_os_image(tmp_path: Path) -> None:
    args = _plan_kwargs(tmp_path)
    args[args.index("--size") + 1] = "1k"  # the fake os.dmg is 4096 bytes
    with pytest.raises(PlanError, match="smaller than the OS image"):
        build_plan(args)


def test_plan_autologin_needs_the_loginwindow_plist(tmp_path: Path) -> None:
    account = tmp_path / "account.conf"
    account.write_text("name=dtv\nuid=501\npassword=x\nautologin=yes\n", encoding="utf-8")
    args = _plan_kwargs(tmp_path, account=account)
    with pytest.raises(PlanError, match="loginwindow-plist is required"):
        build_plan(args)


def test_plan_loginwindow_plist_only_with_account(tmp_path: Path) -> None:
    args = _plan_kwargs(tmp_path, loginwindow_plist=LAB / "loginwindow.plist")
    with pytest.raises(PlanError, match="only used together with --account"):
        build_plan(args)


def test_plan_rejects_a_bad_account_config(tmp_path: Path) -> None:
    account = tmp_path / "account.conf"
    account.write_text("name=NOPE\nuid=1\n", encoding="utf-8")
    args = _plan_kwargs(tmp_path, account=account)
    with pytest.raises(PlanError, match="account.conf"):
        build_plan(args)


def test_plan_print_privileged_needs_only_out(tmp_path: Path) -> None:
    plan = build_plan(["--print-privileged", "--out", str(tmp_path / "base.img")])
    assert plan.print_privileged is True
    assert plan.os is None
    assert _assignments(format_plan(plan))["PRINT_PRIVILEGED"] == "1"


def test_main_plan_error_exits_2(tmp_path: Path, capsys: pytest.CaptureFixture) -> None:
    assert main(["plan", "--out", str(tmp_path / "x.img")]) == 2
    assert "error:" in capsys.readouterr().err


def test_main_plan_prints_assignments(tmp_path: Path, capsys: pytest.CaptureFixture) -> None:
    assert main(["plan", *_plan_kwargs(tmp_path)]) == 0
    out = capsys.readouterr().out
    assert "SIZE_BYTES=" in out and "OS=" in out


# ---------------------------------------------------------------- snapshot, report, privileged


def test_format_snapshot_assignments() -> None:
    assignments = _assignments(format_snapshot(SNAPSHOT_UNGROUPED))
    assert assignments["snap_container"] == "disk21"
    assert assignments["snap_container_uuid"] == "EF7B7313-46E3-4281-8839-27080CBAC173"
    assert assignments["sys_dev"] == "disk21s1"
    assert assignments["data_dev"] == "disk21s2"
    assert assignments["preboot_dev"] == "disk21s3"
    assert assignments["vm_dev"] == "disk21s4"
    assert assignments["sys_index"] == "0"
    assert assignments["data_index"] == "1"
    assert assignments["grouped"] == "0"
    grouped = _assignments(format_snapshot(SNAPSHOT_GROUPED))
    assert grouped["grouped"] == "1"
    assert grouped["group_uuid"] == "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6"


def test_uuid_report_ungrouped(tmp_path: Path) -> None:
    report = build_uuid_report(
        image=tmp_path / "base.img",
        size_bytes=64 * 1024**3,
        os_image=tmp_path / "os.dmg",
        cryptex_image=tmp_path / "cryptex.dmg",
        snapshot=SNAPSHOT_UNGROUPED,
    )
    assert report["container_uuid"] == "EF7B7313-46E3-4281-8839-27080CBAC173"
    assert report["system_uuid"] == "368C57E1-2C56-4EE3-8238-AA5CA2E8187D"
    assert report["data_uuid"] == "A019DC40-DCC4-489C-B80C-B55EE53B3464"
    assert report["preboot_uuid"] == "D3F1A2B3-0000-4000-8000-0000000000B0"
    assert report["vm_uuid"] == "D3F1A2B3-0000-4000-8000-0000000000C0"
    assert report["volume_group_uuid"] is None
    assert report["volume_group"]["grouped"] is False
    # ungrouped: the preboot group directory is named by the Data volume's UUID
    assert report["preboot_group_uuid"] == "A019DC40-DCC4-489C-B80C-B55EE53B3464"
    assert "print-privileged" in report["volume_group"]["note"]
    assert [v["role"] for v in report["volumes"]] == ["S", "D", "B", "V"]
    for key in ("system_uuid", "data_uuid", "preboot_uuid", "vm_uuid", "container_uuid"):
        assert UUID_RE.match(report[key])
    summary = format_summary(report)
    assert "volume group: none" in summary
    assert "preboot group directory: A019DC40-DCC4-489C-B80C-B55EE53B3464" in summary
    assert "disk21s2" in summary


def test_uuid_report_grouped(tmp_path: Path) -> None:
    report = build_uuid_report(
        image=tmp_path / "base.img",
        size_bytes=1024,
        os_image=tmp_path / "os.dmg",
        cryptex_image=tmp_path / "cryptex.dmg",
        snapshot=SNAPSHOT_GROUPED,
    )
    assert report["volume_group_uuid"] == "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6"
    assert report["volume_group"]["grouped"] is True
    # grouped: the preboot group directory is named by the volume group UUID
    assert report["preboot_group_uuid"] == "22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6"
    summary = format_summary(report)
    assert "share this volume group" in summary
    assert "preboot group directory: 22D4AB71-95EB-4FE0-BDB3-01860CC0FDC6" in summary


def test_uuid_report_preboot_group_uuid_without_data(tmp_path: Path) -> None:
    snapshot = json.loads(json.dumps(SNAPSHOT_UNGROUPED))
    snapshot["volumes"] = [volume for volume in snapshot["volumes"] if volume["role"] != "D"]
    report = build_uuid_report(
        image=tmp_path / "base.img",
        size_bytes=1024,
        os_image=tmp_path / "os.dmg",
        cryptex_image=tmp_path / "cryptex.dmg",
        snapshot=snapshot,
    )
    assert report["data_uuid"] is None
    assert report["preboot_group_uuid"] is None
    assert "preboot group directory: none" in format_summary(report)


def test_volume_uuid_with_a_fake_runner() -> None:
    calls: list[list[str]] = []

    def fake_runner(command: list[str]) -> bytes:
        calls.append(command)
        return VOLUME_INFO_GROUPED

    assert volume_uuid("disk21s2", runner=fake_runner) == "A019DC40-DCC4-489C-B80C-B55EE53B3464"
    assert calls == [["diskutil", "info", "-plist", "/dev/disk21s2"]]


def test_main_volume_uuid(monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture) -> None:
    monkeypatch.setattr(apfsdisk, "_run", lambda command: VOLUME_INFO_PLAIN)
    assert main(["volume-uuid", "disk21s3"]) == 0
    assert capsys.readouterr().out == "D3F1A2B3-0000-4000-8000-0000000000B0\n"


def test_main_volume_uuid_tool_error(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    def failing_runner(command: list[str]) -> bytes:
        raise ToolError("diskutil failed")

    monkeypatch.setattr(apfsdisk, "_run", failing_runner)
    assert main(["volume-uuid", "disk21s3"]) == 1
    assert "error:" in capsys.readouterr().err


def test_write_uuid_report_round_trip(tmp_path: Path) -> None:
    report = build_uuid_report(
        image=tmp_path / "base.img",
        size_bytes=1024,
        os_image=tmp_path / "os.dmg",
        cryptex_image=tmp_path / "cryptex.dmg",
        snapshot=SNAPSHOT_UNGROUPED,
    )
    out = tmp_path / "nested" / "base.json"
    write_uuid_report(out, report)
    assert json.loads(out.read_text(encoding="utf-8")) == report


MANIFEST = (
    "/Library/Preferences/com.apple.loginwindow.plist\t0\t0\t644\n"
    "/Users/dtv\t501\t20\t755\n"
    "/Users/dtv/.skipbuddy\t501\t20\t600\n"
    "/private/etc/kcpassword\t0\t0\t600\n"
    "/private/var/db/.AppleSetupDone\t0\t0\t644\n"
    "/private/var/db/dslocal/nodes/Default/users/dtv.plist\t0\t0\t600\n"
)


def test_privileged_commands_chown_and_vgadd() -> None:
    text = privileged_commands(MANIFEST, system_index=0, data_index=1)
    assert 'sudo chown 0:0 "$DATA/private/etc/kcpassword"' in text
    assert 'sudo chown 501:20 "$DATA/Users/dtv"' in text
    assert 'sudo chown 0:0 "$DATA/private/var/db/.AppleSetupDone"' in text
    assert 'vgadd "$CONT" 0 1' in text
    assert "Upstream: ProjectMalum fbeba67" in text
    assert text.count("sudo chown") == 6


def test_privileged_commands_without_vgadd() -> None:
    text = privileged_commands(MANIFEST, system_index=0, data_index=1, include_vgadd=False)
    assert "vgadd" not in text
    assert "sudo chown" in text


def test_privileged_commands_rejects_a_bad_manifest_line() -> None:
    with pytest.raises(PlanError):
        privileged_commands("/Users/dtv\t501\t20\n", system_index=0, data_index=1)


# ---------------------------------------------------------------- integration


def _run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, capture_output=True, text=True, timeout=600, **kwargs)


def _attach_entities(image: Path) -> dict:
    result = _run(["hdiutil", "attach", "-nomount", "-plist", str(image)])
    assert result.returncode == 0, result.stderr
    return plistlib.loads(result.stdout.encode())


def _container_of(image: Path) -> str:
    for entity in _attach_entities(image)["system-entities"]:
        if str(entity.get("content-hint", "")).startswith(APFS_CONTAINER_HINT):
            return entity["dev-entry"].removeprefix("/dev/")
    raise AssertionError("no APFS container in the attach plist")


def _mount_point(device: str) -> str:
    result = _run(["diskutil", "info", "-plist", f"/dev/{device}"])
    assert result.returncode == 0, result.stderr
    info = plistlib.loads(result.stdout.encode())
    mount = info.get("MountPoint")
    assert mount and mount != "Not Mounted", f"{device} did not mount"
    return mount


def _make_apfs_image(path: Path, size: str, volname: str, files: dict[str, bytes]) -> Path:
    """Create a small APFS image with files in it, and return its .dmg path."""
    image = path.with_suffix(".img.dmg") if path.suffix == ".img" else path
    result = _run(
        [
            "hdiutil",
            "create",
            "-size",
            size,
            "-fs",
            "APFS",
            "-layout",
            "GPTSPUD",
            "-ov",
            "-volname",
            volname,
            str(path),
        ]
    )
    assert result.returncode == 0, result.stderr
    image = path.parent / (path.name + ".dmg")
    assert image.is_file(), image
    whole = _run(["hdiutil", "attach", "-plist", str(image)])
    assert whole.returncode == 0, whole.stderr
    try:
        attach = parse_attach_entities(whole.stdout.encode())
        assert attach.volumes, "the attach mounted no volume"
        volume = attach.volumes[0].device.removeprefix("/dev/")
        mount = attach.volumes[0].mount_point or _mount_point(volume)
        for guest, data in files.items():
            target = Path(mount) / guest
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
    finally:
        _run(["hdiutil", "detach", attach.whole_disk.removeprefix("/dev/")])
    return image


@pytest.mark.skipif(
    shutil.which("hdiutil") is None or sys.platform != "darwin", reason="needs macOS hdiutil"
)
def test_recipe_on_a_synthetic_apfs_image(tmp_path: Path) -> None:
    # The seed image is 3g, not 300m: on macOS 27.0.1 an APFS container accepts further volumes
    # only past a size threshold (measured: 300m adds none, 1g one, 2g three, 3g five), and the
    # recipe adds Data, Preboot and VM.
    os_image = _make_apfs_image(
        tmp_path / "seed.img",
        "3g",
        "Seed",
        {"System/Library/CoreServices/SystemVersion.plist": b"seed"},
    )
    cryptex_image = _make_apfs_image(
        tmp_path / "cryptex.img",
        "64m",
        "Cryptex",
        {"System/Library/dyld/dyld_shared_cache_arm64e": b"fake cache"},
    )
    out = tmp_path / "base.img"
    json_out = tmp_path / "base.json"
    result = _run(
        [
            "bash",
            str(ROOT / "scripts" / "mkapfs-macos.sh"),
            "--os",
            str(os_image),
            "--cryptex",
            str(cryptex_image),
            "--out",
            str(out),
            "--size",
            "4g",
            "--account",
            str(LAB / "account.conf"),
            "--loginwindow-plist",
            str(LAB / "loginwindow.plist"),
            "--json",
            str(json_out),
            "--work",
            str(tmp_path / "work"),
            "--min-free-gib",
            "0",
        ]
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert out.is_file()
    assert json_out.is_file()

    # the JSON: the UUIDs the device tree needs, the volumes with their roles
    report = json.loads(json_out.read_text(encoding="utf-8"))
    for key in (
        "container_uuid",
        "system_uuid",
        "data_uuid",
        "preboot_uuid",
        "vm_uuid",
        "preboot_group_uuid",
    ):
        assert UUID_RE.match(report[key]), key
    assert "volume_group_uuid" in report
    # the synthetic seed volume carries no role, so it is the System volume by fallback
    assert {"D", "B", "V"} <= {v["role"] for v in report["volumes"]}
    assert report["system_uuid"] == report["volumes"][0]["uuid"]
    assert report["size_bytes"] == 4 * 1024**3

    # the built image itself: attach it once, check the volumes and roles, mount them read-only
    # to check the cryptex and the account
    attach = parse_attach_entities(
        _run(["hdiutil", "attach", "-nomount", "-plist", str(out)]).stdout.encode()
    )
    whole = attach.whole_disk.removeprefix("/dev/")
    container = attach.container.removeprefix("/dev/")
    listing = _run(["diskutil", "apfs", "list", container, "-plist"])
    assert listing.returncode == 0, listing.stderr
    parsed = parse_apfs_list(listing.stdout.encode())
    volumes = parsed[0].volumes
    by_role = {volume.role: volume for volume in volumes}
    assert by_role["D"] and by_role["B"] and by_role["V"]
    assert system_volume(
        [
            {
                "index": index,
                "device": volume.device,
                "uuid": volume.uuid,
                "name": volume.name,
                "roles": volume.roles,
                "role": volume.role,
            }
            for index, volume in enumerate(volumes)
        ]
    )

    preboot_mount = None
    data_mount = None
    try:
        # mount each volume read-only in turn; Preboot holds Cryptexes, Data holds private/var/db
        for volume in attach.volumes:
            device = volume.device.removeprefix("/dev/")
            _run(["diskutil", "mount", "-readonly", device])
            mount = _mount_point(device)
            if (Path(mount) / "Cryptexes").is_dir():
                preboot_mount = mount
            elif (Path(mount) / "private" / "var" / "db").is_dir():
                data_mount = mount
            else:
                _run(["diskutil", "unmount", device])
        assert preboot_mount, "Preboot volume not found/mounted"
        assert data_mount, "Data volume not found/mounted"
        assert (
            Path(preboot_mount)
            / "Cryptexes"
            / "OS"
            / "System"
            / "Library"
            / "dyld"
            / "dyld_shared_cache_arm64e"
        ).read_bytes() == b"fake cache"
        # the preboot group directory the recipe made on Preboot, named by preboot_group_uuid
        assert (Path(preboot_mount) / report["preboot_group_uuid"]).is_dir()
        assert (Path(data_mount) / "private" / "var" / "db" / ".AppleSetupDone").is_file()
        assert (
            Path(data_mount)
            / "private"
            / "var"
            / "db"
            / "dslocal"
            / "nodes"
            / "Default"
            / "users"
            / "dtv.plist"
        ).is_file()
        assert (Path(data_mount) / "Users" / "dtv").is_dir()
        assert (Path(data_mount) / "private" / "etc" / "kcpassword").is_file()
        assert (
            Path(data_mount) / "Library" / "Preferences" / "com.apple.loginwindow.plist"
        ).is_file()
    finally:
        _run(["hdiutil", "detach", whole])

    # the privileged script of the finished build
    privileged = Path(str(out) + ".privileged.sh").read_text(encoding="utf-8")
    assert 'sudo chown 0:0 "$DATA/private/etc/kcpassword"' in privileged
    assert 'sudo chown 501:20 "$DATA/Users/dtv"' in privileged
    assert "vgadd" in privileged

    # --print-privileged prints exactly that file
    printed = _run(
        ["bash", str(ROOT / "scripts" / "mkapfs-macos.sh"), "--print-privileged", "--out", str(out)]
    )
    assert printed.returncode == 0, printed.stderr
    assert printed.stdout == privileged

    # the recipe never overwrites an existing image
    again = _run(
        [
            "bash",
            str(ROOT / "scripts" / "mkapfs-macos.sh"),
            "--os",
            str(os_image),
            "--cryptex",
            str(cryptex_image),
            "--out",
            str(out),
            "--size",
            "4g",
            "--min-free-gib",
            "0",
        ]
    )
    assert again.returncode == 2
    assert "never overwrites" in again.stderr


def test_privileged_commands_with_cryptex_copy() -> None:
    text = privileged_commands(
        MANIFEST,
        system_index=0,
        data_index=1,
        cryptex_copy=("/private/tmp/m27cryptex", "Cryptexes/OS"),
    )
    assert 'sudo rm -rf "$PREBOOT/Cryptexes/OS"' in text
    assert 'sudo ditto "$CRYPT_MOUNT" "$PREBOOT/Cryptexes/OS"' in text
    assert "CRYPT_MOUNT=/private/tmp/m27cryptex" in text
    assert "vgadd" in text  # still there
