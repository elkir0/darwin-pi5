"""Recompute the code-signature page hashes of a rewritten dyld shared cache (L18, Q120).

``tools.pacstrip.cache`` rewrites the PAC instructions of the cache in place and
``tools.rootimage.corecrypto`` puts Apple's corecrypto sections back; both keep every file
size.  The code signature of each cache file still carries the hashes of the original pages,
so the kernel finds a rewritten page invalid when a process faults it in and clears the
process's ``CS_VALID`` (``cs_invalid_page … allowing (remove VALID)``).  This tool recomputes
the code slots of every CodeDirectory of every file of the cache, in place: the pages validate
again (a boot after the recomputation showed zero ``cs_invalid_page`` lines).

Layouts are those of macOS 13.5: the ``dyld_cache_header`` carries the code signature at
``codeSignatureOffset`` (0x28) and ``codeSignatureSize`` (0x30), little-endian u64; the
SuperBlob and the CodeDirectories are big-endian.  Special slots (the negative indexes before
``hashOffset``), the requirements and the CMS blob are left untouched, and a scatter vector
is refused.  Every file of the cache is validated before any of them is written; a file
whose signature does not parse is refused whole, and nothing is written.

No Apple binary enters the repository: the tool reads and writes the files given on the
command line, and the tests build a synthetic cache.
"""

from __future__ import annotations

import argparse
import hashlib
import mmap
import struct
import sys
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

from tools.pacstrip.cache import CACHE_HEADER_SIZE, CACHE_MAGIC_PREFIX, CacheError, cache_files

CODE_SIGNATURE_OFFSET_FIELD = 0x28
CODE_SIGNATURE_SIZE_FIELD = 0x30

SUPERBLOB_MAGIC = 0xFADE0CC0
CODEDIRECTORY_MAGIC = 0xFADE0C02
CSSLOT_CODEDIRECTORY = 0x0
CSSLOT_ALTERNATE_CODEDIRECTORIES = 0x1000  # 0x1000..0x1005
CD_SLOT_TYPES = frozenset({CSSLOT_CODEDIRECTORY, *range(0x1000, 0x1006)})

# hashType -> (hashlib name, name printed in the report); type 3 is SHA-256 truncated to hashSize.
HASH_ALGORITHMS = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}
HASH_NAMES = {1: "sha1", 2: "sha256", 3: "sha256-truncated", 4: "sha384"}


@dataclass(frozen=True)
class CodeDirectoryPlan:
    """Where the code slots of one CodeDirectory live in its cache file."""

    slot_type: int
    blob_offset: int  # absolute file offset of the CodeDirectory blob
    slot_offset: int  # absolute file offset of code slot 0
    hash_type: int
    hash_size: int
    page_log2: int
    limit: int
    n_code_slots: int

    @property
    def hash_name(self) -> str:
        return HASH_NAMES[self.hash_type]

    @property
    def page_size(self) -> int:
        return 1 << self.page_log2


@dataclass(frozen=True)
class FilePlan:
    """The validated code signature of one cache file."""

    path: Path
    signature_offset: int
    signature_size: int
    directories: tuple[CodeDirectoryPlan, ...]


@dataclass
class CDReport:
    """One CodeDirectory of one file: what the pass saw and did (or would do)."""

    slot_type: int
    hash_name: str
    page_size: int
    slots: int
    changed: int


@dataclass
class FileReport:
    """What the pass saw and did to one cache file."""

    name: str
    directories: list[CDReport] = field(default_factory=list)


@dataclass
class SignReport:
    """What a pass over a whole cache saw and did (or would do, with ``check``)."""

    files: list[FileReport] = field(default_factory=list)

    @property
    def changed(self) -> int:
        """Slots rewritten, or stale in a ``check`` pass."""
        return sum(cd.changed for file_report in self.files for cd in file_report.directories)

    @property
    def slots(self) -> int:
        return sum(cd.slots for file_report in self.files for cd in file_report.directories)


def _cd_header_size(version: int) -> int:
    if version >= 0x20400:
        return 88
    if version >= 0x20300:
        return 64
    if version >= 0x20200:
        return 52
    if version >= 0x20100:
        return 48
    return 44


def _plan_code_directory(
    path: Path, blob: bytes, blob_offset: int, slot_type: int, signature_offset: int
) -> CodeDirectoryPlan:
    if len(blob) < 44:
        raise CacheError(f"{path}: CodeDirectory at {blob_offset:#x} is shorter than its header")
    (
        magic,
        length,
        version,
        _flags,
        hash_offset,
        _ident_offset,
        _n_special_slots,
        n_code_slots,
        code_limit,
    ) = struct.unpack_from(">IIIIIIIII", blob, 0)
    if magic != CODEDIRECTORY_MAGIC:
        raise CacheError(
            f"{path}: SuperBlob slot {slot_type:#x} at {blob_offset:#x} is not a CodeDirectory "
            f"(magic {magic:#x})"
        )
    header_size = _cd_header_size(version)
    if length < header_size:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: length {length} is below its "
            f"{header_size} byte header (version {version:#x})"
        )
    hash_size, hash_type, _platform, page_log2 = struct.unpack_from(">BBBB", blob, 36)
    if hash_type not in HASH_ALGORITHMS:
        raise CacheError(f"{path}: CodeDirectory at {blob_offset:#x}: unknown hashType {hash_type}")
    digest_size = hashlib.new(HASH_ALGORITHMS[hash_type]).digest_size
    if not 0 < hash_size <= digest_size:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: hashSize {hash_size} does not fit "
            f"{HASH_NAMES[hash_type]}"
        )
    scatter_offset = 0
    code_limit64 = 0
    if version >= 0x20100:
        (scatter_offset,) = struct.unpack_from(">I", blob, 44)
    if version >= 0x20300:
        (code_limit64,) = struct.unpack_from(">Q", blob, 56)
    if scatter_offset:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: scatter vectors are not supported"
        )
    limit = code_limit64 if version >= 0x20300 and code_limit64 else code_limit
    if limit > signature_offset:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: codeLimit {limit:#x} is beyond the "
            f"code signature at {signature_offset:#x}"
        )
    page = 1 << page_log2
    expected = (limit + page - 1) // page
    if n_code_slots != expected:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: {n_code_slots} code slots for a limit "
            f"of {limit:#x} and pages of {page:#x} (expected {expected})"
        )
    if hash_offset < header_size or hash_offset + n_code_slots * hash_size > length:
        raise CacheError(
            f"{path}: CodeDirectory at {blob_offset:#x}: the hash table overflows the CodeDirectory"
        )
    return CodeDirectoryPlan(
        slot_type,
        blob_offset,
        blob_offset + hash_offset,
        hash_type,
        hash_size,
        page_log2,
        limit,
        n_code_slots,
    )


def _plan_superblob(
    path: Path, signature: bytes, signature_offset: int
) -> tuple[CodeDirectoryPlan, ...]:
    if len(signature) < 12:
        raise CacheError(
            f"{path}: the code signature at {signature_offset:#x} is too short for a SuperBlob"
        )
    magic, length, count = struct.unpack_from(">III", signature, 0)
    if magic != SUPERBLOB_MAGIC:
        raise CacheError(
            f"{path}: the code signature at {signature_offset:#x} is not a SuperBlob "
            f"(magic {magic:#x})"
        )
    if length < 12 + 8 * count or length > len(signature):
        raise CacheError(
            f"{path}: SuperBlob length {length} does not fit its {len(signature)} byte blob"
        )
    plans: list[CodeDirectoryPlan] = []
    for i in range(count):
        slot_type, offset = struct.unpack_from(">II", signature, 12 + 8 * i)
        if offset + 8 > length:
            raise CacheError(
                f"{path}: SuperBlob index entry {i} (type {slot_type:#x}) points outside the "
                f"SuperBlob"
            )
        blob_magic, blob_length = struct.unpack_from(">II", signature, offset)
        if blob_length < 8 or offset + blob_length > length:
            raise CacheError(
                f"{path}: SuperBlob entry {i} (type {slot_type:#x}) overflows the SuperBlob"
            )
        if blob_magic == CODEDIRECTORY_MAGIC or slot_type in CD_SLOT_TYPES:
            plans.append(
                _plan_code_directory(
                    path,
                    signature[offset : offset + blob_length],
                    signature_offset + offset,
                    slot_type,
                    signature_offset,
                )
            )
    return tuple(plans)


def plan_file(path: Path) -> FilePlan:
    """Parse and validate the code signature of one cache file; read nothing else, write nothing."""
    path = Path(path)
    size = path.stat().st_size
    with path.open("rb") as handle:
        header = handle.read(CACHE_HEADER_SIZE)
    if len(header) < CACHE_HEADER_SIZE or not header.startswith(CACHE_MAGIC_PREFIX):
        raise CacheError(f"{path}: not a dyld shared cache file")
    signature_offset, signature_size = struct.unpack_from(
        "<QQ", header, CODE_SIGNATURE_OFFSET_FIELD
    )
    if signature_offset + signature_size > size:
        raise CacheError(
            f"{path}: the code signature [{signature_offset:#x}, "
            f"{signature_offset + signature_size:#x}) is outside the {size:#x} byte file"
        )
    with path.open("rb") as handle:
        handle.seek(signature_offset)
        signature = handle.read(signature_size)
    if len(signature) != signature_size:
        raise CacheError(f"{path}: the code signature at {signature_offset:#x} is truncated")
    return FilePlan(
        path, signature_offset, signature_size, _plan_superblob(path, signature, signature_offset)
    )


def _hash_file_worker(job: tuple[str, FilePlan]) -> tuple[str, list[list[tuple[int, bytes]]]]:
    """The code slots of one file whose stored hash no longer matches the file (read-only).

    Returns, per CodeDirectory, the ``(slot, digest)`` pairs that differ; the digests are
    already truncated to ``hashSize``.
    """
    _name, plan = job
    diffs: list[list[tuple[int, bytes]]] = []
    with plan.path.open("rb") as handle:
        mapped = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            for directory in plan.directories:
                page = directory.page_size
                algorithm = HASH_ALGORITHMS[directory.hash_type]
                file_diffs: list[tuple[int, bytes]] = []
                for slot in range(directory.n_code_slots):
                    start = slot * page
                    end = min(start + page, directory.limit)
                    digest = hashlib.new(algorithm, mapped[start:end]).digest()[
                        : directory.hash_size
                    ]
                    position = directory.slot_offset + slot * directory.hash_size
                    if digest != mapped[position : position + directory.hash_size]:
                        file_diffs.append((slot, digest))
                diffs.append(file_diffs)
        finally:
            mapped.close()
    return _name, diffs


def _write_slots(path: Path, plan: FilePlan, diffs: list[list[tuple[int, bytes]]]) -> None:
    """Write the differing code slots of one file, in place; the size never changes."""
    with path.open("r+b") as handle:
        mapped = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_WRITE)
        try:
            for directory, file_diffs in zip(plan.directories, diffs, strict=True):
                for slot, digest in file_diffs:
                    position = directory.slot_offset + slot * directory.hash_size
                    mapped[position : position + directory.hash_size] = digest
            mapped.flush()
        finally:
            mapped.close()


def _file_report(plan: FilePlan, diffs: list[list[tuple[int, bytes]]]) -> FileReport:
    return FileReport(
        name=plan.path.name,
        directories=[
            CDReport(
                directory.slot_type,
                directory.hash_name,
                directory.page_size,
                directory.n_code_slots,
                len(file_diffs),
            )
            for directory, file_diffs in zip(plan.directories, diffs, strict=True)
        ],
    )


def resign_file(path: Path, *, check: bool = False) -> FileReport:
    """Recompute the code slots of one cache file, in place.

    With ``check`` nothing is written and ``changed`` counts the stale slots.
    """
    plan = plan_file(path)
    _name, diffs = _hash_file_worker((str(path), plan))
    report = _file_report(plan, diffs)
    if not check and any(file_diffs for file_diffs in diffs):
        _write_slots(plan.path, plan, diffs)
    return report


def resign_cache(directory: Path, *, check: bool = False, jobs: int = 1) -> SignReport:
    """Recompute the code slots of every file of the cache in ``directory``, in place.

    Every file is parsed and validated before any of them is written.  With ``check``
    nothing is written and ``changed`` counts the stale slots.  ``jobs`` above one hashes
    the files in parallel processes; the result is the same as with one.
    """
    main, subs = cache_files(Path(directory))
    files = [main, *subs]
    plans = [plan_file(path) for path in files]  # validate every file before writing any
    jobs_list = [(str(path), plan) for path, plan in zip(files, plans, strict=True)]
    if jobs > 1 and len(jobs_list) > 1:
        with ProcessPoolExecutor(max_workers=min(jobs, len(jobs_list))) as pool:
            results = list(pool.map(_hash_file_worker, jobs_list))
    else:
        results = [_hash_file_worker(job) for job in jobs_list]
    sizes_before = {path.name: path.stat().st_size for path in files}
    report = SignReport()
    for plan, result in zip(plans, results, strict=True):
        diffs = result[1]
        report.files.append(_file_report(plan, diffs))
        if not check and any(file_diffs for file_diffs in diffs):
            _write_slots(plan.path, plan, diffs)
    sizes_after = {path.name: path.stat().st_size for path in files}
    if sizes_after != sizes_before:
        raise CacheError(
            f"{directory}: a rewrite changed a file size: {sizes_before} -> {sizes_after}"
        )
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.pacstrip.codesign",
        description="Recompute the code-signature page hashes of a dyld shared cache, in place.",
    )
    parser.add_argument("directory", type=Path, help="directory holding dyld_shared_cache_*")
    parser.add_argument(
        "--check", action="store_true", help="write nothing; exit 1 if any code slot is stale"
    )
    parser.add_argument(
        "--jobs", type=int, default=1, help="processes used for the hashing (default 1)"
    )
    args = parser.parse_args(argv)

    try:
        report = resign_cache(args.directory, check=args.check, jobs=args.jobs)
    except (CacheError, OSError, struct.error) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1

    verb = "stale" if args.check else "rewritten"
    code_directories = 0
    for file_report in report.files:
        for cd in file_report.directories:
            code_directories += 1
            print(
                f"{file_report.name}: CD {cd.slot_type:#x} {cd.hash_name} page {cd.page_size}: "
                f"{cd.changed} of {cd.slots} slots {verb}"
            )
    print(
        f"total: {len(report.files)} files, {code_directories} code directories, "
        f"{report.changed} of {report.slots} slots {verb}"
    )
    if args.check and report.changed:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
