"""Reader for a split arm64 dyld shared cache.

A split cache directory contains the main file ``dyld_shared_cache_arm64`` and its subcaches
(``dyld_shared_cache_arm64.01``, ``dyld_shared_cache_arm64.dyldlinkedit``, and so on).  Each file
begins with a little-endian header whose ``mappingOffset`` (u32 at ``0x10``) and ``mappingCount``
(u32 at ``0x14``) locate its 32-byte mapping entries.  The main file also carries
``imagesTextOffset`` and ``imagesTextCount`` (two u64 values at ``0x88``) describing the images in
the cache.

What dyld ships beside the cache files is not one of them and is not opened: the text ``.map``,
the ``.atlas`` of macOS 27, the ``.symbols`` of the older caches.  A directory with no
``dyld_shared_cache_arm64`` takes for its main file the one ``dyld_shared_cache_*`` file with no
numeric sub-cache suffix: the SystemOS cryptex of macOS 27.2.1 ships ``dyld_shared_cache_arm64e``
alone.

Used to place addresses from kernel crash and sample logs (``docs/patches.md`` 0056 and 0060) and
to read Mach-O headers and export tries across subcache files.  Nothing of Apple's enters the
repository: ``DyldCache`` reads only the directory passed by the caller.
"""

from __future__ import annotations

import bisect
import struct
from dataclasses import dataclass
from pathlib import Path
from types import TracebackType
from typing import BinaryIO

MAIN_CACHE_NAME = "dyld_shared_cache_arm64"
# beside the cache files, and not one of them
COMPANION_SUFFIXES = (".map", ".atlas", ".symbols")
_HEADER_MAPPINGS_OFFSET = 0x10
_HEADER_IMAGES_TEXT_OFFSET = 0x88
_MAPPING_STRUCT = struct.Struct("<QQQII")
_IMAGE_TEXT_STRUCT = struct.Struct("<16sQII")


@dataclass(frozen=True)
class Mapping:
    """One virtual-address mapping in a dyld cache file."""

    address: int
    size: int
    file_offset: int
    filename: str
    max_prot: int = 0
    init_prot: int = 0

    @property
    def end(self) -> int:
        return self.address + self.size


@dataclass(frozen=True)
class Image:
    """One image listed in the main cache file's ``imagesText`` table."""

    address: int
    path: str
    text_size: int = 0

    @property
    def name(self) -> str:
        return self.path.rsplit("/", 1)[-1]


def main_cache_name(directory: Path) -> str:
    """The name of the main cache file of ``directory``.

    ``MAIN_CACHE_NAME`` when the directory has it; else the one ``dyld_shared_cache_*`` file
    with no suffix: a sub-cache always carries one (``.01``, ``.dyldlinkedit``, ``.25.dylddata``)
    and a companion one too.  A directory with none, or with two of them, answers
    ``MAIN_CACHE_NAME``: the reader then fails on that name, as before.
    """
    if (directory / MAIN_CACHE_NAME).is_file():
        return MAIN_CACHE_NAME
    mains = [
        entry.name
        for entry in sorted(directory.iterdir(), key=lambda entry: entry.name)
        if entry.is_file() and entry.name.startswith("dyld_shared_cache_") and not entry.suffix
    ]
    return mains[0] if len(mains) == 1 else MAIN_CACHE_NAME


class DyldCache:
    """Read-only view of a split dyld shared cache directory."""

    def __init__(self, directory: str | Path) -> None:
        self.directory = Path(directory)
        # a directory that is not one keeps the old answer: the error names the usual main file
        self.main_name = (
            main_cache_name(self.directory) if self.directory.is_dir() else MAIN_CACHE_NAME
        )
        main_path = self.directory / self.main_name
        if not main_path.is_file():
            raise FileNotFoundError(f"missing main cache file: {main_path}")

        self._files: dict[str, BinaryIO] = {}
        try:
            self._open_files()
            self.mappings = self._load_mappings()
            self._mapping_starts = [m.address for m in self.mappings]
            self.images = self._load_images(main_path)
            self._image_starts = [img.address for img in self.images]
            self._images_by_name = {img.name: img for img in self.images}
            self._images_by_path = {img.path: img for img in self.images}
        except Exception:
            self.close()
            raise

    def _open_files(self) -> None:
        prefix = self.main_name + "."
        candidates = sorted(
            p
            for p in self.directory.iterdir()
            if p.is_file()
            and (p.name == self.main_name or p.name.startswith(prefix))
            and p.suffix not in COMPANION_SUFFIXES
        )
        for path in candidates:
            self._files[path.name] = path.open("rb")

    def _load_mappings(self) -> list[Mapping]:
        mappings: list[Mapping] = []
        for name, handle in self._files.items():
            handle.seek(_HEADER_MAPPINGS_OFFSET)
            header = handle.read(8)
            if len(header) < 8:
                continue
            mapping_offset, mapping_count = struct.unpack("<II", header)
            if mapping_count == 0:
                continue
            handle.seek(mapping_offset)
            raw = handle.read(_MAPPING_STRUCT.size * mapping_count)
            if len(raw) < _MAPPING_STRUCT.size * mapping_count:
                raise ValueError(f"truncated mapping table in {name}")
            for i in range(mapping_count):
                address, size, file_offset, max_prot, init_prot = _MAPPING_STRUCT.unpack_from(
                    raw, i * _MAPPING_STRUCT.size
                )
                if size == 0:
                    continue
                mappings.append(
                    Mapping(
                        address=address,
                        size=size,
                        file_offset=file_offset,
                        filename=name,
                        max_prot=max_prot,
                        init_prot=init_prot,
                    )
                )
        mappings.sort(key=lambda m: m.address)
        return mappings

    def _load_images(self, main_path: Path) -> list[Image]:
        main_bytes = main_path.read_bytes()
        if len(main_bytes) < _HEADER_IMAGES_TEXT_OFFSET + 16:
            raise ValueError(f"truncated main cache header in {main_path}")
        text_off, text_count = struct.unpack_from("<QQ", main_bytes, _HEADER_IMAGES_TEXT_OFFSET)
        images: list[Image] = []
        for i in range(text_count):
            _uuid, load_address, text_size, path_offset = _IMAGE_TEXT_STRUCT.unpack_from(
                main_bytes, text_off + i * _IMAGE_TEXT_STRUCT.size
            )
            nul = main_bytes.index(b"\0", path_offset)
            path = main_bytes[path_offset:nul].decode("latin-1")
            images.append(Image(address=load_address, path=path, text_size=text_size))
        images.sort(key=lambda img: img.address)
        return images

    def close(self) -> None:
        """Close all open cache file handles."""
        for handle in self._files.values():
            handle.close()
        self._files.clear()

    def __enter__(self) -> DyldCache:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def _mapping_for(self, address: int) -> Mapping | None:
        idx = bisect.bisect_right(self._mapping_starts, address) - 1
        if idx < 0:
            return None
        mapping = self.mappings[idx]
        if address >= mapping.end:
            return None
        return mapping

    def contains(self, address: int) -> bool:
        """Whether ``address`` lies inside one of the cache's mappings."""
        return self._mapping_for(address) is not None

    def read(self, address: int, size: int) -> bytes:
        """Read ``size`` bytes at unslid ``address``, spanning contiguous mappings if needed."""
        if size < 0:
            raise ValueError(f"negative read size: {size}")
        if size == 0:
            return b""

        chunks: list[bytes] = []
        cursor = address
        remaining = size
        while remaining > 0:
            mapping = self._mapping_for(cursor)
            if mapping is None:
                raise ValueError(f"{address:#x}+{size:#x} is not in the cache")
            take = min(remaining, mapping.end - cursor)
            handle = self._files[mapping.filename]
            handle.seek(mapping.file_offset + (cursor - mapping.address))
            chunk = handle.read(take)
            if len(chunk) < take:
                raise ValueError(f"{address:#x}+{size:#x} is truncated in {mapping.filename}")
            if take == size:
                return chunk
            chunks.append(chunk)
            cursor += take
            remaining -= take
        return b"".join(chunks)

    def u64(self, address: int) -> int:
        """Read one little-endian 64-bit unsigned integer at ``address``."""
        return int(struct.unpack("<Q", self.read(address, 8))[0])

    def cstring(self, address: int, limit: int = 400) -> str:
        """Read a NUL-terminated latin-1 string at ``address`` up to ``limit`` bytes."""
        out = bytearray()
        while len(out) < limit:
            cursor = address + len(out)
            mapping = self._mapping_for(cursor)
            if mapping is None:
                raise ValueError(f"{cursor:#x}+0x1 is not in the cache")
            take = min(64, limit - len(out), mapping.end - cursor)
            chunk = self.read(cursor, take)
            nul = chunk.find(b"\0")
            if nul != -1:
                out.extend(chunk[:nul])
                return out.decode("latin-1")
            out.extend(chunk)
        return out.decode("latin-1")

    def image_at(self, address: int) -> Image | None:
        """Return the image whose load address is at or immediately below ``address``."""
        idx = bisect.bisect_right(self._image_starts, address) - 1
        if idx < 0:
            return None
        return self.images[idx]

    def image_named(self, name: str) -> Image | None:
        """Look up an image by its basename, or by full path if ``name`` contains ``/``."""
        if "/" in name:
            return self._images_by_path.get(name)
        return self._images_by_name.get(name)
