"""The APFS writer on containers made here, recounted block by block; Apple's ``fsck_apfs`` when
asked.

``recount`` is after Project Malum's ``test_apfs_write.py`` (commit ``add7cab``), MIT, Copyright (c)
2026 cam396: their test kept what ``fsck_apfs`` and the kernel accepted from changing unnoticed.
The Mac-only tests attach images in the test's own temporary folder and always detach, also when
they fail.
"""

from __future__ import annotations

import contextlib
import struct
import subprocess
import sys
import uuid
from collections.abc import Iterator
from pathlib import Path

import pytest

from tools.installer import apfs
from tools.installer.apfswrite import files, isc, read, write
from tools.installer.apfswrite.files import IFDIR, IFLNK, IFREG, File, Stream
from tools.installer.apfswrite.read import BLOCK
from tools.installer.apfswrite.write import ContainerWriter, Identity, queue_limits
from tools.installer.common import make_room

macos = pytest.mark.skipif(sys.platform != "darwin", reason="fsck_apfs and hdiutil are macOS's")
ODD = 790_001  # neither a whole number of space manager chunks nor of MiB
NOW = 1_700_000_000_000_000_000
SEED = uuid.UUID("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE")
OWN = uuid.UUID("11111111-2222-4333-8444-555555555555")


def identity(now: int = NOW) -> Identity:
    return Identity(container=OWN, seed=SEED, now=now)


def new_file(folder: File, name: str, data: bytes | None = b"", mode: int = IFREG | 0o644) -> File:
    file = File(mode, data, now=NOW)
    folder.children[name.encode() + b"\0"] = (file, NOW)  # type: ignore[index]
    return file


def sample() -> File:
    """Every kind of file the installer has to carry, in one tree."""
    root = File(IFDIR | 0o755, now=NOW)
    new_file(root, "hello.txt", b"hi\n")
    new_file(root, "empty")
    new_file(root, "é-nfc.txt", b"x")  # composed
    new_file(root, "e\u0301-nfd.txt", b"y")  # decomposed: another file to APFS
    new_file(root, "🙂.txt", b"emoji")
    new_file(root, "a" * 255, b"a name of 255 bytes")
    new_file(root, "Ünïcode ß.txt", b"x" * 5000)
    link = new_file(root, "link", None, IFLNK | 0o755)
    link.xattrs[b"com.apple.fs.symlink\0"] = (2, b"hello.txt\0")
    folder = new_file(root, "folder", None, IFDIR | 0o700)
    folder.uid, folder.gid, folder.bsd_flags = 501, 20, apfs.SF_RESTRICTED
    folder.children[b"hard\0"] = root.children[b"hello.txt\0"]  # type: ignore[index]
    folder.children[b"empty-folder\0"] = (File(IFDIR | 0o755, now=NOW), NOW)  # type: ignore[index]
    many = new_file(root, "many", None, IFDIR | 0o755)
    for i in range(3000):  # the B-tree has several levels
        new_file(many, f"file number {i}", str(i).encode())
    sparse = new_file(root, "sparse", None)
    sparse.data = Stream(
        10 * BLOCK + 7, chunks=[(2 * BLOCK, b"a" * BLOCK), (10 * BLOCK, b"end\0\0\0\0")]
    )
    sparse.flags |= files.SPARSE
    for size in (4095, 4096, 4097):
        new_file(root, f"size{size}", bytes(size))
    for size in (3804, 3805, 100_000):  # the last two in a stream, as macOS keeps them
        new_file(root, f"attr{size}").xattrs[b"org.size\0"] = (2, bytes([size & 0xFF]) * size)
    new_file(root, "attributes").xattrs.update(
        {
            b"small\0": (2, b"value"),
            b"large\0": (2, Stream(9000, chunks=[(0, bytes(range(250)) * 36)])),
        }
    )
    # a compressed file as APFS stores it: the flag, decmpfs (type 3: zlib, then the plain size),
    # the rest in the resource fork, and the inode's flags that say so
    packed = new_file(root, "packed", None)
    packed.bsd_flags |= files.UF_COMPRESSED
    packed.flags = files.HAS_FORK  # not NO_FORK: the data is in the resource fork
    packed.xattrs[files.COMPRESSION] = (2, struct.pack("<II", 3, 6000))
    packed.xattrs[files.FORK] = (2, Stream(4000, chunks=[(0, b"z" * 4000)]))
    # 5,000 extents: data and holes side by side
    fragmented = new_file(root, "fragmented", None)
    fragmented.flags |= files.SPARSE
    fragmented.data = Stream(
        10_000 * BLOCK, chunks=[(2 * i * BLOCK, bytes([i & 0xFF]) * BLOCK) for i in range(5000)]
    )
    return root


def flat(file: File, path: str = "") -> dict:
    """``{path: everything about it}``, contents included.

    What is compared is what a volume keeps: the content of each attribute, not the flag that says
    whether it is in the record or in a stream (over 3,804 bytes it is in a stream, as macOS keeps
    it: the test says so).
    """

    def data(value: bytes | Stream) -> bytes:
        return value.read() if isinstance(value, Stream) else value

    content = data(file.data) if file.data is not None else b""
    found = {
        path: (
            oct(file.mode),
            file.uid,
            file.gid,
            file.bsd_flags,
            file.times,
            content,
            {name: data(value) for name, (_, value) in file.xattrs.items()},
        )
    }
    for name, (child, _) in (file.children or {}).items():
        found.update(flat(child, f"{path}/{name[:-1].decode()}"))
    return found


def written(file: File) -> dict:
    """``flat`` of a tree as the writer leaves it: a root that is given is written as it is."""
    return flat(file)


# ---- the check that runs everywhere ----


def recount(path: Path, offset: int = 0) -> None:
    """Every block that the trees use is marked as used and nothing else is, no block twice, every
    checksum is right, every object is reachable, and the counters are right."""
    with path.open("rb") as handle:
        container = read.Container(handle, offset)
        sb = container.sb
        used = {0} | set(range(sb["desc_base"], sb["desc_base"] + sb["desc_blocks"]))
        used |= set(range(sb["data_base"], sb["data_base"] + sb["data_blocks"]))

        def add(blocks: list[int]) -> None:
            for block in blocks:
                assert block not in used, f"block {block} is used twice"
                used.add(block)

        def object_map(omap: read.ObjectMap) -> None:
            nodes: list[int] = []
            list(container.tree(omap.root, visit=nodes.append))
            add([omap.number, *nodes])

        object_map(container.omap)
        for volume in container.volumes:
            before = len(used)
            fs_nodes: list[int] = []
            extent_nodes: list[int] = []
            snapshot_nodes: list[int] = []
            last, count = None, 0
            for key, _ in volume.records(fs_nodes.append):
                order = read.record_order(key)
                assert last is None or order > last, "records are out of order"
                last, count = order, count + 1
            for start, length in volume.data_blocks(extent_nodes.append):
                add(range(start, start + length))
            list(container.tree(volume.sb["snap_meta_tree_oid"], visit=snapshot_nodes.append))
            add([*fs_nodes, *extent_nodes, *snapshot_nodes])
            object_map(volume.omap)
            assert len(used) - before == volume.sb["alloc_count"], volume.name
            root = read.Node(container.read(volume.root()))
            assert root.info[6:] == (count, len(fs_nodes))
            assert len(volume.omap.entries()) == len(fs_nodes)
            kinds = {IFREG: 0, IFDIR: 0, IFLNK: 0}
            for node in (read.Node(container.read(number)) for number in fs_nodes):
                for key, value in node.items:  # in an index node the value is a child, 8 bytes
                    if value is None or len(value) < 92 or key[7] >> 4 != read.INODE:
                        continue
                    if struct.unpack_from("<Q", key)[0] & read.ID_MASK >= read.FIRST_ID:
                        kinds[struct.unpack_from("<H", value, 80)[0] & files.IFMT] += 1
            assert (kinds[IFREG], kinds[IFDIR], kinds[IFLNK]) == tuple(
                volume.sb[n] for n in ("num_files", "num_directories", "num_symlinks")
            ), volume.name
            add([container.omap[volume.oid]])
            private = next(
                v for k, v in volume.records_of(read.PRIVATE_DIR) if k[7] >> 4 == read.INODE
            )
            assert struct.unpack_from("<H", private, 80)[0] & files.IFMT == IFDIR
            total = sum(length for _, length in volume.data_blocks())
            assert total == volume.sb["total_alloced"], volume.name

        # every block the checkpoint names as an object carries its checksum
        for number in range(sb["desc_base"], sb["desc_base"] + sb["desc_blocks"]):
            block = container.read(number)
            if block[32:36] == b"NXSB" or struct.unpack_from("<I", block, 24)[0] & 0xFFFF:
                assert read.intact(block), f"checkpoint block {number} is damaged"
        for number in used:
            block = container.read(number)
            if block[8:16] != bytes(8) and struct.unpack_from("<I", block, 24)[0] & 0xFFFF in (
                read.BTREE,
                read.BTREE_NODE,
                read.OMAP,
                read.VOLUME,
                read.CIB,
                read.PHYSICAL | read.OMAP,
            ):
                assert read.intact(block), f"block {number} is an object and is damaged"

        marked = {
            block
            for start, end in read.allocated(handle, sb["block_count"] * BLOCK, offset)
            for block in range(start // BLOCK, end // BLOCK)
        }
        pool = marked - used  # the space manager's own blocks, which are in none of the trees
        assert not used - marked, "blocks in use are marked as free"
        assert max(pool) - min(pool) + 1 == len(pool), "blocks nobody uses are marked as used"
        free = struct.unpack_from("<Q", spaceman(handle, container), 72)[0]
        assert free == sb["block_count"] - len(marked), "the space manager's free count"


@contextlib.contextmanager
def opened(path: Path, offset: int = 0) -> Iterator[read.Container]:
    """A container of a file, its handle open for as long as it is used."""
    with path.open("rb") as handle:
        yield read.Container(handle, offset)


def spaceman(handle: object, container: read.Container) -> bytes:
    """The space manager's blocks, through the checkpoint's mapping block."""
    sb = container.sb
    for number in range(sb["desc_base"], sb["desc_base"] + sb["desc_blocks"]):
        block = container.read(number)
        if struct.unpack_from("<I", block, 24)[0] & 0xFFFF != read.CHECKPOINT_MAP:
            continue
        count = struct.unpack_from("<I", block, 36)[0]
        for at in range(40, 40 + 40 * count, 40):
            kind, _, length, _, _, oid, address = struct.unpack_from("<IIIIQQQ", block, at)
            if oid == sb["spaceman_oid"] and kind & 0xFFFF == read.SPACEMAN:
                return b"".join(container.read(address + n) for n in range(length // BLOCK))
    raise AssertionError("no space manager in the checkpoint")


def used_blocks(writer: ContainerWriter) -> set[int]:
    """What the writer marked, straight from its bitmaps."""
    marked: set[int] = set()
    for chunk, bitmap in writer.space.bitmaps.items():
        bits = int.from_bytes(bitmap, "little")
        while bits:
            low = bits & -bits
            marked.add(chunk * write.CHUNK + low.bit_length() - 1)
            bits ^= low
    return marked


# ---- the writer ----


def write_sample(path: Path, blocks: int = ODD + 256, offset: int = 256 * BLOCK) -> ContainerWriter:
    with path.open("w+b") as handle:
        make_room(handle, blocks * BLOCK)
        writer = ContainerWriter(handle, offset, ODD, identity=identity())
        writer.volume("Data", write.DATA, sample(), group=SEED)
        writer.volume("VM", write.VM)
        writer.finish()
    return writer


def test_round_trip(tmp_path: Path) -> None:
    path = tmp_path / "image"
    write_sample(path)
    want = written(sample())
    recount(path, 256 * BLOCK)
    with opened(path, 256 * BLOCK) as container:
        data, vm = container.volumes
        assert (data.name, data.sb["role"], data.sb["volume_group"]) == (
            "Data",
            write.DATA,
            SEED.bytes,
        )
        assert (vm.name, vm.sb["role"], vm.sb["volume_group"]) == ("VM", write.VM, bytes(16))
        got = files.load(data)
        assert flat(got) == want
        # over 3,804 bytes the value is in a stream, and the record says where
        for owner_name, name, size in (
            (b"attr100000\0", b"org.size\0", 100_000),
            (b"attributes\0", b"large\0", 9000),
        ):
            owner = got.children[owner_name][0]  # type: ignore[index,union-attr]
            flags, value = owner.xattrs[name]
            assert flags == files.IN_STREAM | files.STREAM_FLAG and isinstance(value, Stream)
            assert value.size == size
        hard = got.children[b"folder\0"][0].children[b"hard\0"][0]  # type: ignore[index,union-attr]
        assert got.children[b"hello.txt\0"][0] is hard  # type: ignore[index,union-attr]
        assert flat(files.load(vm)) == {"": flat(files.load(vm))[""]}
    with path.open("rb") as handle:
        assert handle.read(256 * BLOCK) == bytes(256 * BLOCK), "wrote in front of the container"


def test_the_same_inputs_give_the_same_bytes(tmp_path: Path) -> None:
    first, second = tmp_path / "one", tmp_path / "two"
    write_sample(first)
    write_sample(second)
    assert first.read_bytes() == second.read_bytes()


def test_the_date_and_the_uuids_are_given_not_taken(tmp_path: Path) -> None:
    path = tmp_path / "image"
    with path.open("w+b") as handle:
        make_room(handle, ODD * BLOCK)
        writer = ContainerWriter(handle, 0, ODD, identity=Identity(now=42))
        writer.volume("Data", write.DATA)
        writer.finish()
    with path.open("rb") as handle:
        container = read.Container(handle)
    assert container.sb["uuid"] == writer.identity.container.bytes
    assert container.volumes[0].sb["last_mod_time"] == 42
    assert container.volumes[0].sb["formatted_by"][32:40] == struct.pack("<Q", 42)
    assert container.volumes[0].sb["uuid"] == writer.identity.volume("Data").bytes


def test_nothing_points_at_an_unfinished_container(tmp_path: Path) -> None:
    path = tmp_path / "image"
    with path.open("w+b") as handle:
        make_room(handle, ODD * BLOCK)
        old = ContainerWriter(handle, 0, ODD, xid=900, identity=identity())  # what was there before
        old.volume("Old", write.DATA)
        old.finish()
    with path.open("rb") as handle:
        assert read.Container(handle).volumes[0].name == "Old"
    with path.open("r+b") as handle:
        writer = ContainerWriter(handle, 0, ODD, identity=identity())
        with pytest.raises(read.ReadError):
            read.Container(handle)
        writer.volume("New", write.DATA, sample())
        with pytest.raises(read.ReadError):
            read.Container(handle)
        writer.finish()
    with path.open("rb") as handle:
        assert [v.name for v in read.Container(handle).volumes] == [
            "New"
        ]  # not the old, higher xid


def test_queue_limits_are_what_macos_uses() -> None:
    # (1, 231) is what newfs_apfs (3288.1.3) wrote in a container of 2 GiB
    for blocks, pool, want in (
        (786_432, 75, (1, 347)),
        (524_288, 51, (1, 231)),
        (7_340_032, 678, (1, 512)),
        (7_026_427, 651, (1, 512)),
        (488_112_128, 45_045, (40, 512)),
    ):
        assert queue_limits(blocks, pool) == want, blocks


def test_name_hashes_are_what_macos_writes() -> None:
    for name, crc in (
        ("private-dir", 0x2B29A3),
        ("root", 0x2D9C79),
        (".fseventsd", 0x272F85),
        ("a", 0x1E55EC),
        ("Ünïcode ß.txt", 0xEAA4F),
        ("0000000007b03ae1", 0x1AAE94),
    ):
        raw = name.encode() + b"\0"
        assert read.name_field(raw) == crc << 10 | len(raw), name
    assert read.name_field("É\0".encode()) >> 10 == read.name_field("e\u0301\0".encode()) >> 10
    assert read.name_field(b"A\0", fold=False) != read.name_field(b"a\0", fold=False)


def test_refuses_what_it_cannot_do(tmp_path: Path) -> None:
    path = tmp_path / "image"
    with path.open("w+b") as handle:
        make_room(handle, ODD * BLOCK)
        for blocks in (write.MIN_BLOCKS - 1, write.MAX_BLOCKS + 1):
            with pytest.raises(read.ReadError):
                ContainerWriter(handle, 0, blocks, identity=identity())
        writer = ContainerWriter(handle, 0, ODD, identity=identity())
        with pytest.raises(read.ReadError):
            writer.write(ODD - 1, bytes(2 * BLOCK))
        with pytest.raises(read.ReadError):
            writer.space.mark(0)  # the superblock's
        with pytest.raises(read.ReadError, match="too small"):
            writer.space.take(ODD)
        pipe = File(0o010644, now=NOW)
        root = File(IFDIR | 0o755, now=NOW)
        root.children[b"pipe\0"] = (pipe, NOW)  # type: ignore[index]
        with pytest.raises(read.ReadError, match="neither a file"):
            writer.volume("Data", write.DATA, root)


# ---- a volume adopted from a copy at the start: Apple's System volume ----

OLD = 600_000


def make_system(path: Path) -> None:
    """A stand-in for Apple's image: one volume with files, spread over the container."""
    with path.open("w+b") as handle:
        make_room(handle, OLD * BLOCK)
        old = ContainerWriter(handle, 0, OLD, xid=40, identity=identity())
        root = sample()
        new_file(root, "Extensions", None, IFDIR | 0o755)
        old.volume("System", write.SYSTEM, root)
        old.finish()


def copy_used(source: Path, handle: object) -> None:
    with source.open("rb") as reader:
        for start, end in read.allocated(reader, OLD * BLOCK):
            handle.seek(start)  # type: ignore[attr-defined]
            reader.seek(start)
            handle.write(reader.read(end - start))  # type: ignore[attr-defined]


def test_a_volume_adopted_from_a_copy(tmp_path: Path) -> None:
    source, target = tmp_path / "source", tmp_path / "target"
    make_system(source)
    with source.open("rb") as handle:
        before = flat(files.load(read.Container(handle).volumes[0]))
    with target.open("w+b") as handle:
        make_room(handle, ODD * BLOCK)
        copy_used(source, handle)
        old_container = read.Container(handle)
        system = old_container.volumes[0]
        writer = ContainerWriter(
            handle,
            0,
            ODD,
            old_container.sb["block_count"],
            old_container.sb["next_xid"],
            identity(),
            old_container.sb["next_oid"],
        )
        bundle = File(IFDIR | 0o755, now=NOW)
        for i in range(200):
            new_file(bundle, f"part {i}", bytes([i]) * 6000)
        writer.adopt(system, SEED, {"Extensions": {b"New.bundle\0": bundle}})
        writer.volume("Data", write.DATA, sample(), volume_id=SEED, group=SEED)
        writer.finish()
    recount(target)
    with opened(target) as container:
        system, data = container.volumes
        assert (system.sb["volume_group"], data.sb["uuid"]) == (SEED.bytes, SEED.bytes)
        after = flat(files.load(system))
    added = {name for name in after if name.startswith("/Extensions/New.bundle")}
    assert len(added) == 201
    assert after["/Extensions/New.bundle/part 7"][5] == bytes([7]) * 6000
    rest = {name: value for name, value in after.items() if name not in added}
    for tree_ in (rest, before):
        tree_["/Extensions"] = tree_["/Extensions"][:4]  # its times change
    assert rest == before


def test_adopt_unchanged(tmp_path: Path) -> None:
    path = tmp_path / "image"
    make_system(path)
    with path.open("rb") as handle:
        before = flat(files.load(read.Container(handle).volumes[0]))
    with path.open("r+b") as handle:
        make_room(handle, (OLD + 10_000) * BLOCK)  # the container is grown behind the image
        system = read.Container(handle).volumes[0]
        writer = ContainerWriter(handle, 0, OLD + 10_000, OLD, 41, identity(), 2048)
        writer.adopt(system, SEED)
        writer.finish()
    recount(path)
    with opened(path) as container:
        assert flat(files.load(container.volumes[0])) == before


def test_adopt_refuses_a_name_that_exists(tmp_path: Path) -> None:
    path = tmp_path / "image"
    make_system(path)
    with path.open("r+b") as handle:
        make_room(handle, (OLD + 10_000) * BLOCK)
        system = read.Container(handle).volumes[0]
        writer = ContainerWriter(handle, 0, OLD + 10_000, OLD, 41, identity(), 2048)
        with pytest.raises(
            read.ReadError, match="already in"
        ):  # the volume doesn't tell cases apart
            writer.adopt(system, SEED, {"": {b"EXTENSIONS\0": File(IFDIR | 0o755, now=NOW)}})


def test_adopt_refuses_numbers_that_would_be_used_again(tmp_path: Path) -> None:
    path = tmp_path / "image"
    make_system(path)
    with path.open("r+b") as handle:
        make_room(handle, (OLD + 10_000) * BLOCK)
        system = read.Container(handle).volumes[0]
        with pytest.raises(read.ReadError, match="used again"):
            ContainerWriter(handle, 0, OLD + 10_000, OLD, 1, identity(), 2048).adopt(system, SEED)


def test_flipped_bytes_are_noticed(tmp_path: Path) -> None:
    path = tmp_path / "image"
    write_sample(path, blocks=ODD, offset=0)
    with path.open("rb") as handle:
        volume = read.Container(handle).volumes[0]
        places = [volume.root(), volume.omap.number, volume.sb["extentref_tree_oid"]]
    content = bytearray(path.read_bytes())
    for block in places:
        content[block * BLOCK + 700] ^= 1
        path.write_bytes(content)
        with path.open("rb") as handle, pytest.raises(read.ReadError):
            volume = read.Container(handle).volumes[0]
            files.load(volume)
            list(volume.data_blocks())
        content[block * BLOCK + 700] ^= 1
    path.write_bytes(content)


# ---- the iSC ----


def test_the_isc_has_its_three_volumes_and_roles(tmp_path: Path) -> None:
    path = tmp_path / "isc"
    with path.open("w+b") as handle:
        make_room(handle, isc.SIZE)
        free = isc.write(handle, identity=identity())
    assert 0 < free < isc.SIZE // BLOCK
    recount(path)
    with opened(path) as container:
        assert [(v.name, v.sb["role"]) for v in container.volumes] == list(isc.VOLUMES)
    with apfs.ImageFile(path) as ours:
        assert {v.name: v.role for v in ours.volumes()} == dict(isc.VOLUMES)


# ---- big containers, sparse files: the bitmaps and the free queues grow ----


@pytest.mark.parametrize("size", [32, 64, 256, 1000], ids=["32G", "64G", "256G", "1T"])
def test_big_containers_are_laid_out(tmp_path: Path, size: int) -> None:
    path = tmp_path / "big"
    blocks = size * 10**9 // BLOCK
    with path.open("w+b") as handle:
        make_room(handle, blocks * BLOCK)
        writer = ContainerWriter(handle, 0, blocks, identity=identity())
        writer.volume("Data", write.DATA, sample())
        free = writer.finish()
        assert free == blocks - len(used_blocks(writer))
    recount(path)


def test_a_container_beyond_the_internal_pool_s_bitmap_is_refused() -> None:
    """The pool has one bitmap block of 32,768 bits a transaction; at 2 TB it would need two, which
    fsck_apfs refuses as written here ("spaceman ip bm block count is bad": tried)."""
    blocks = 2 * 10**12 // BLOCK
    assert blocks > write.MAX_BLOCKS
    with pytest.raises(read.ReadError, match="isn't supported"):
        # no file is needed: the bound is checked first
        ContainerWriter(_NoFile(), 0, blocks, identity=identity())


class _NoFile:
    def fileno(self) -> int:  # pragma: no cover
        raise AssertionError("the bound is checked before the file is touched")


@macos
@pytest.mark.parametrize("size", [None, 64, 1000], ids=["small", "64G", "1T"])
def test_fsck_apfs_says_ok(tmp_path: Path, size: int | None) -> None:
    """Apple's own check of what the writer made: no line that says error, invalid or repair."""
    from tools.installer.diskimage import Attached

    path = tmp_path / "image"
    blocks = (size * 10**9 // BLOCK) if size else ODD
    with path.open("w+b") as handle:
        make_room(handle, blocks * BLOCK)
        writer = ContainerWriter(handle, 0, blocks, identity=identity())
        writer.volume("Data", write.DATA, sample(), group=SEED)
        writer.volume("VM", write.VM)
        writer.finish()
    with opened(path) as container:
        volumes = len(container.volumes)
    with Attached(path, readonly=True) as disk:
        done = subprocess.run(
            ["fsck_apfs", "-n", f"/dev/r{disk.whole}"], capture_output=True, text=True
        )
    text = done.stdout + done.stderr
    assert done.returncode == 0, text
    assert not [line for line in text.splitlines() if _bad(line)], text
    assert text.count("appears to be OK") == 1 + volumes


@macos
def test_fsck_apfs_says_ok_of_the_isc(tmp_path: Path) -> None:
    from tools.installer.diskimage import Attached

    path = tmp_path / "isc"
    with path.open("w+b") as handle:
        make_room(handle, isc.SIZE)
        isc.write(handle, identity=identity())
    with Attached(path, readonly=True) as disk:
        done = subprocess.run(
            ["fsck_apfs", "-n", f"/dev/r{disk.whole}"], capture_output=True, text=True
        )
    text = done.stdout + done.stderr
    assert done.returncode == 0, text
    assert not [line for line in text.splitlines() if _bad(line)], text


def test_a_damaged_image_is_seen(tmp_path: Path) -> None:
    """``recount`` and the reader refuse an image that was changed behind the writer: a block
    marked used that nothing owns, an object with a flipped byte, a free count that lies."""
    path = tmp_path / "image"
    write_sample(path, blocks=800_000, offset=0)
    recount(path)  # sound
    with opened(path) as container, path.open("r+b") as handle:
        bitmap = _first_bitmap(container)
        # 1. a free block marked as used: the chunk's free count no longer agrees with its bitmap
        handle.seek(bitmap * BLOCK)
        bits = bytearray(handle.read(BLOCK))
        bit = next(i for i in range(BLOCK * 8) if not bits[i // 8] >> (i & 7) & 1)
        bits[bit // 8] |= 1 << (bit & 7)
        handle.seek(bitmap * BLOCK)
        handle.write(bits)
    with pytest.raises(read.ReadError, match="bitmap and its free count disagree"):
        recount(path)
    with opened(path) as container, path.open("r+b") as handle:
        handle.seek(bitmap * BLOCK)
        handle.write(
            bits[: bit // 8] + bytes([bits[bit // 8] & ~(1 << (bit & 7))]) + bits[bit // 8 + 1 :]
        )
        root = container.volumes[0].root()
        # 2. a flipped byte in an object: its checksum
        handle.seek(root * BLOCK + 700)
        handle.write(bytes([handle.read(1)[0] ^ 1]))
    with pytest.raises(read.ReadError, match="damaged"):
        recount(path)


def _first_bitmap(container: read.Container) -> int:
    """The block of the first chunk's bitmap, through the checkpoint and the space manager."""
    sb = container.sb
    for number in range(sb["desc_base"], sb["desc_base"] + sb["desc_len"]):
        block = container.read(number)
        if struct.unpack_from("<I", block, 24)[0] & 0xFFFF != read.CHECKPOINT_MAP:
            continue
        count = struct.unpack_from("<I", block, 36)[0]
        for at in range(40, 40 + 40 * count, 40):
            _kind, _sub, _length, _, _, oid, address = struct.unpack_from("<IIIIQQQ", block, at)
            if oid == sb["spaceman_oid"]:
                spaceman = container.read(address)
                cib = struct.unpack_from("<Q", spaceman, struct.unpack_from("<I", spaceman, 80)[0])[
                    0
                ]
                return struct.unpack_from("<Q", container.read(cib), 64)[0]
    raise AssertionError("no space manager in the checkpoint")


def _bad(line: str) -> bool:
    return any(word in line.lower() for word in ("error", "invalid", "repair")) and "OK" not in line
