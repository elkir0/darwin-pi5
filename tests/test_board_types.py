"""The picture of the board in "About This Mac" (tools/board-types), without macOS.

macOS looks for the type whose tag is the machine's model: the one that our device tree says.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import plistlib
from pathlib import Path

from tools.installer import kitlist, rootfs

ROOT = Path(__file__).resolve().parents[1]
TYPES = plistlib.loads((ROOT / "tools" / "board-types" / "Info.plist").read_bytes())


def test_the_tag_is_the_model_of_the_device_tree() -> None:
    (board,) = TYPES["UTExportedTypeDeclarations"]
    (tag,) = board["UTTypeTagSpecification"]["com.apple.device-model-code"]
    assert f'model="{tag}"' in (ROOT / "tools" / "adt" / "adt.py").read_text(encoding="utf-8")
    assert board["UTTypeConformsTo"] == ["com.apple.mac"]


def test_the_installer_puts_it_beside_apple_s_own() -> None:
    (board,) = TYPES["UTExportedTypeDeclarations"]
    icon = board["UTTypeIcons"]["UTTypeIconFile"]
    paths = {item.path for item in kitlist.BINARIES}
    root = kitlist.GUEST + rootfs.BOARD_TYPES
    assert {f"{root}/Contents/Info.plist", f"{root}/Contents/Resources/{icon}"} <= paths
