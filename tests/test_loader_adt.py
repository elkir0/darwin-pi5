"""The loader's write of the board's revision into /product, on the host.

``bootloader/src/adt.c`` is built unchanged with ``tests/loader_adt_host.c``,
with the address and undefined sanitizers, and driven on the real trees
``tools.adt.adt`` builds (``pi5_adt()``, ``virt_adt()``). The model strings are
the ones the firmware's tree carries -- "Raspberry Pi 5 Model B Rev 1.1", the
line the loader prints as "fdt:     model " (bootloader/src/fdt.c) -- and the
write is the one the handoff makes in step 3 (bootloader/src/boot.c): the
revision at the end of /model replaces the "Rev 1.x" of /product's
product-name and product-description, in place, in both or in neither.

Every case also checks that all the other bytes of the tree are the same as
before: the expected tree is the original with only the two property values
replaced, or the original byte for byte when nothing was written.

``DTV_LOADER_ADT_DRIVER`` names a prebuilt driver to test instead of the one
compiled here.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from collections.abc import Iterator
from pathlib import Path
from typing import NamedTuple

import pytest

from tools.adt.adt import PI5, QEMU_VIRT, Node, pi5_adt, read_prop, virt_adt

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_adt_host.c"
WRITER_SOURCE = ROOT / "bootloader" / "src" / "adt.c"
INCLUDES = ROOT / "bootloader" / "include"
DRIVER_OVERRIDE = "DTV_LOADER_ADT_DRIVER"

# The model of the firmware's tree of the Pi 5, as the loader prints it and as
# tests/test_loader_fdt.py builds it (bench_tree).
PI5_MODEL = "Raspberry Pi 5 Model B Rev 1.1"


class Result(NamedTuple):
    """What the driver answered: the return of adt_product_revision and the
    tree as it was left."""

    revised: int
    tree: bytes


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def sanitizer_flags(cc: str, directory: Path) -> list[str]:
    """The sanitizer flags, when the compiler has a runtime that runs them."""
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    source = directory / "probe.c"
    source.write_text("int main(void)\n{\n\treturn 0;\n}\n")
    binary = directory / "probe"
    built = subprocess.run([cc, *flags, str(source), "-o", str(binary)], check=False)
    if built.returncode != 0:
        return []
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    return flags if ran.returncode == 0 else []


def compile_driver(binary: Path, directory: Path) -> None:
    cc = compiler()
    subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            *sanitizer_flags(cc, directory),
            f"-I{INCLUDES}",
            str(DRIVER_SOURCE),
            str(WRITER_SOURCE),
            "-o",
            str(binary),
        ],
        check=True,
    )


class Driver:
    """The compiled writer, run on one tree and one model at a time."""

    def __init__(self, binary: Path, directory: Path) -> None:
        self.binary = binary
        self.directory = directory

    def run(self, tree: bytes, model: str, length: int) -> Result:
        path = self.directory / "tree.adt"
        path.write_bytes(tree)
        ran = subprocess.run(
            [str(self.binary), str(path), model, str(length)],
            capture_output=True,
            timeout=10,
            check=True,
        )
        report, separator, left = ran.stdout.partition(b"tree:\n")
        assert separator, ran.stdout
        found = re.search(rb"^adt:     revised (\d)$", report, re.M)
        assert found is not None, report
        return Result(int(found[1]), left)

    def rename(self, tree: bytes, path_name: str, name: str) -> Result:
        """adt_put_name on the node at ``path_name``: what it answered, and the tree as
        it was left."""
        path = self.directory / "tree.adt"
        path.write_bytes(tree)
        ran = subprocess.run(
            [str(self.binary), str(path), "rename", path_name, name],
            capture_output=True,
            timeout=10,
            check=True,
        )
        report, separator, left = ran.stdout.partition(b"tree:\n")
        assert separator, ran.stdout
        found = re.search(rb"^adt:     renamed (\d)$", report, re.M)
        assert found is not None, report
        return Result(int(found[1]), left)


@pytest.fixture(scope="session")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Iterator[Driver]:
    directory = tmp_path_factory.mktemp("loader-adt")
    binary = os.environ.get(DRIVER_OVERRIDE)
    if binary is None:
        path = directory / "loader_adt_host"
        compile_driver(path, directory)
        binary = str(path)
    yield Driver(Path(binary), directory)


def test_a_node_is_renamed_in_place(driver: Driver) -> None:
    """The panic log's node is named PRAM by the packer, a name XNU never looks up; the
    loader names it pram once it has kept the RAM (bootloader/src/paniclog.c). Only the
    four letters of the name move: the tree is the same length, and no other byte changes."""
    tree = pi5_adt()
    got = driver.rename(tree, "/PRAM", "pram")
    assert got.revised == 1
    assert len(got.tree) == len(tree)
    assert read_prop(got.tree, "/PRAM", "reg") is None
    assert read_prop(got.tree, "/pram", "reg") == bytes(16)
    assert [i for i in range(len(tree)) if tree[i] != got.tree[i]] == [
        tree.index(b"PRAM") + i for i in range(4)
    ]


def test_a_name_of_another_length_writes_nothing(driver: Driver) -> None:
    """The tree keeps the length of every property and nothing moves: a longer or a
    shorter name is refused, and the tree is byte for byte what it was."""
    tree = pi5_adt()
    for name in ("", "pra", "pramx", "pram ", "x" * 32):
        got = driver.rename(tree, "/PRAM", name)
        assert (got.revised, got.tree) == (0, tree), name


def test_a_node_that_is_not_there_is_left_alone(driver: Driver) -> None:
    """The tree of an older payload has no PRAM: nothing is written."""
    tree = virt_adt().replace(b"PRAM\0", b"XRAM\0")
    got = driver.rename(tree, "/PRAM", "pram")
    assert (got.revised, got.tree) == (0, tree)


def test_a_node_is_renamed_once(driver: Driver) -> None:
    """The node is found by the name it has: after the rename, the old name is nobody's."""
    tree = pi5_adt()
    once = driver.rename(tree, "/PRAM", "pram")
    twice = driver.rename(once.tree, "/PRAM", "pram")
    assert (twice.revised, twice.tree) == (0, once.tree)


def prop_span(tree: bytes, name: str) -> tuple[int, int]:
    """The span of the value of the /product property ``name`` in ``tree``."""
    header = name.encode().ljust(32, b"\0")
    assert tree.count(header) == 1
    at = tree.index(header)
    (length,) = struct.unpack_from("<I", tree, at + 32)
    return at + 36, at + 36 + length


def with_prop_value(tree: bytes, name: str, value: bytes) -> bytes:
    """The tree with the value of the /product property ``name`` replaced.

    The value keeps its length: the loader writes in place.
    """
    start, end = prop_span(tree, name)
    assert end - start == len(value)
    return tree[:start] + value + tree[end:]


def without_props(tree: bytes, *names: str) -> bytes:
    """The tree with the named /product properties removed and the node's
    count of properties adjusted: the tree of an older payload."""
    out = bytearray(tree)
    spans = []
    for name in names:
        header = name.encode().ljust(32, b"\0")
        assert out.count(header) == 1
        at = out.index(header)
        (length,) = struct.unpack_from("<I", out, at + 32)
        spans.append((at, at + 36 + length + (-length & 3)))
    # The node header lies 8 bytes before its first property, the "name" one.
    named = out.index(b"name".ljust(32, b"\0") + struct.pack("<I", 8) + b"product\0")
    node = named - 8
    (nprops,) = struct.unpack_from("<I", out, node)
    for start, end in sorted(spans, reverse=True):
        del out[start:end]
    struct.pack_into("<I", out, node, nprops - len(spans))
    return bytes(out)


def revised_name(revision: str) -> bytes:
    """The product-name of the Pi 5 with the revision written into the
    placeholder, as the loader leaves it."""
    return PI5.product_name.replace("Rev 1.x", f"Rev {revision}").encode() + b"\0"


def expected_write(tree: bytes, revision: str) -> bytes:
    """The tree after a write of ``revision``: only the two values move."""
    name = revised_name(revision)
    return with_prop_value(with_prop_value(tree, "product-name", name), "product-description", name)


def test_the_revision_of_the_board_is_written_in_place(driver: Driver) -> None:
    """The real tree of the Pi 5 and the model of its firmware's tree: the
    "1.x" of product-name and of product-description becomes "1.1", in both,
    and no other byte of the tree moves."""
    tree = pi5_adt()
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 1
    assert got.tree == expected_write(tree, "1.1")
    assert read_prop(got.tree, "/product", "product-name") == revised_name("1.1")
    assert read_prop(got.tree, "/product", "product-description") == revised_name("1.1")
    # Nothing else of the machine's identity moves.
    assert read_prop(got.tree, "/product", "product-soc-name") == b"Broadcom BCM2712\0"
    assert read_prop(got.tree, "/product", "sub-product-type") == PI5.model.encode() + b"\0"
    assert read_prop(got.tree, "/", "model") == PI5.model.encode() + b"\0"
    assert read_prop(got.tree, "/", "compatible") == PI5.compatible.encode() + b"\0"


def test_another_revision_is_written(driver: Driver) -> None:
    """A board of revision 1.0: the same three characters, another value."""
    tree = pi5_adt()
    model = "Raspberry Pi 5 Model B Rev 1.0"
    got = driver.run(tree, model, len(model) + 1)
    assert got.revised == 1
    assert got.tree == expected_write(tree, "1.0")


@pytest.mark.parametrize(
    "model",
    [
        pytest.param("Raspberry Pi 5 Model B", id="no-revision"),
        pytest.param("Raspberry Pi 5 Model B Rev 1.10", id="four-characters"),
        pytest.param("Raspberry Pi 5 Model B Rev 1.", id="two-characters"),
        pytest.param("Raspberry Pi 5 Model B Rev 1.1 ", id="something-after"),
        pytest.param("Raspberry Pi 5 Model B rev 1.1", id="lower-case"),
        pytest.param(QEMU_VIRT.model, id="another-boards-model"),
    ],
)
def test_a_model_without_a_revision_writes_nothing(driver: Driver, model: str) -> None:
    """Any other shape of /model: nothing is written, and the tree is byte for
    byte what it was."""
    tree = pi5_adt()
    got = driver.run(tree, model, len(model) + 1)
    assert got.revised == 0
    assert got.tree == tree


def test_a_length_that_holds_no_nul_writes_nothing(driver: Driver) -> None:
    """len is not trusted to hold the NUL: a length that stops one byte short
    of it."""
    tree = pi5_adt()
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL))
    assert got.revised == 0
    assert got.tree == tree


def test_a_length_of_zero_writes_nothing(driver: Driver) -> None:
    tree = pi5_adt()
    got = driver.run(tree, PI5_MODEL, 0)
    assert got.revised == 0
    assert got.tree == tree


def test_another_board_s_tree_is_unchanged(driver: Driver) -> None:
    """The model of the Pi 5 on the tree of the virt machine: its
    product-name holds no "Rev ", so nothing is written. The virt machine's
    own model has no revision either."""
    tree = virt_adt()
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 0
    assert got.tree == tree
    model = QEMU_VIRT.model
    got = driver.run(tree, model, len(model) + 1)
    assert got.revised == 0
    assert got.tree == tree


def test_a_tree_without_the_two_properties_is_unchanged(driver: Driver) -> None:
    """An older payload: /product carries no product-name and no
    product-description."""
    tree = without_props(pi5_adt(), "product-name", "product-description")
    assert read_prop(tree, "/product", "product-name") is None
    assert read_prop(tree, "/product", "product-description") is None
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 0
    assert got.tree == tree


@pytest.mark.parametrize(
    "kept",
    [
        pytest.param("product-name", id="only-name"),
        pytest.param("product-description", id="only-description"),
    ],
)
def test_a_tree_with_only_one_of_the_two_is_unchanged(driver: Driver, kept: str) -> None:
    """Never one of the two alone: with only one of the properties present,
    neither is written."""
    dropped = "product-description" if kept == "product-name" else "product-name"
    tree = without_props(pi5_adt(), dropped)
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 0
    assert got.tree == tree
    assert read_prop(got.tree, "/product", kept) == PI5.product_name.encode() + b"\0"


def test_a_tree_without_the_product_node_is_unchanged(driver: Driver) -> None:
    tree = Node("device-tree").build()
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 0
    assert got.tree == tree


def test_a_property_that_is_not_a_c_string_writes_nothing(driver: Driver) -> None:
    """A product-name without its NUL is not a C string: nothing is written,
    not even in the product-description that has one."""
    root = Node("device-tree")
    product = root.child("product")
    product.prop("product-name", PI5.product_name.encode())  # bytes: no NUL added
    product.prop("product-description", PI5.product_name)
    tree = root.build()
    got = driver.run(tree, PI5_MODEL, len(PI5_MODEL) + 1)
    assert got.revised == 0
    assert got.tree == tree
