"""The numbers of the file systems in our kernel image (patch 0256).

``getvfsbyname(3)`` asks the kernel for every number below the highest one, so a large number in
the table of ``bsd/vfs/vfs_conf.c`` costs every program that asks for a file system by its name.
``tests/guest/vfs_names_guest.c`` asks the running kernel the same thing.

The tests skip when ``third_party/xnu`` is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

TABLE = Path(__file__).resolve().parents[1] / "third_party/xnu/bsd/vfs/vfs_conf.c"


@pytest.fixture(scope="module")
def numbers() -> dict[str, int]:
    if not TABLE.is_file() or "FT_MSDOSFS" not in TABLE.read_text():
        pytest.skip("no third_party/xnu with our file systems")
    body = re.search(r"enum fs_type_num \{(.*?)\};", TABLE.read_text(), re.DOTALL)
    assert body is not None
    code = re.sub(r"/\*.*?\*/", "", body[1], flags=re.DOTALL)
    return {name: int(value, 0) for name, value in re.findall(r"(FT_\w+)\s*=\s*(\w+)", code)}


def test_every_number_is_below_those_that_kexts_are_given(numbers: dict[str, int]) -> None:
    first = re.search(r"int fstypenumstart = (FT_\w+) \+ 1;", TABLE.read_text())
    assert first is not None
    assert {name for name, value in numbers.items() if value > numbers[first[1]]} == set()
    assert numbers[first[1]] < 100  # OID_AUTO_START


def test_no_number_is_held_twice(numbers: dict[str, int]) -> None:
    assert len(set(numbers.values())) == len(numbers)
    assert min(numbers.values()) > 2  # 0 is nothing, 2 is what Apple's nfs.kext asks for
