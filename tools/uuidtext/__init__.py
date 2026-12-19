"""Build and read the unified log's uuidtext store of format strings.

The guest never fills ``/private/var/db/uuidtext``, so ``log show`` on its archive composes
every message as ``<compose failure [UUID]>``.  This package generates that store on the host
from the macOS files themselves -- the Mach-O files of a mounted OS volume and the images of
the dyld shared cache -- in the exact on-disk format macOS uses, so the archive decodes:

* :mod:`tools.uuidtext.store` is the pure format code: build, parse and resolve the per-image
  files (``XX/YYYY...``) and the shared-cache file (``dsc/<UUID>``);
* :mod:`tools.uuidtext.build` walks the roots and the cache and writes the store;
* ``python -m tools.uuidtext`` is the command line.

Nothing of Apple's enters the repository: the tools only read the directories passed by the
caller, and the tests use synthetic fixtures.
"""

from __future__ import annotations

from tools.uuidtext.build import (
    ARCHES,
    BuildStats,
    CacheHandle,
    FileJob,
    FileResult,
    Slice,
    arch_matches,
    build_dsc_from_cache,
    build_dsc_from_cache_dir,
    build_store,
    file_image_ranges,
    find_main_cache,
    iter_files,
    mach_slices,
    open_cache,
    process_file,
    write_image_file,
)
from tools.uuidtext.store import (
    DSC_HEADER,
    DSC_MAJOR,
    DSC_MINOR,
    DSC_RANGE,
    DSC_SIGNATURE,
    DSC_UUID,
    IMAGE_ENTRY,
    IMAGE_HEADER,
    IMAGE_MAJOR,
    IMAGE_MINOR,
    IMAGE_SIGNATURE,
    DscFile,
    DscImage,
    DscRange,
    DscRangeEntry,
    DscUuidEntry,
    ImageEntry,
    ImageFile,
    Lookup,
    build_dsc,
    build_image_file,
    image_file_parts,
    parse_dsc,
    parse_image_file,
    resolve,
    resolve_dsc,
    resolve_image_file,
    uuid_hex,
)

__all__ = [
    "ARCHES",
    "DSC_HEADER",
    "DSC_MAJOR",
    "DSC_MINOR",
    "DSC_RANGE",
    "DSC_SIGNATURE",
    "DSC_UUID",
    "IMAGE_ENTRY",
    "IMAGE_HEADER",
    "IMAGE_MAJOR",
    "IMAGE_MINOR",
    "IMAGE_SIGNATURE",
    "BuildStats",
    "CacheHandle",
    "DscFile",
    "DscImage",
    "DscRange",
    "DscRangeEntry",
    "DscUuidEntry",
    "FileJob",
    "FileResult",
    "ImageEntry",
    "ImageFile",
    "Lookup",
    "Slice",
    "arch_matches",
    "build_dsc",
    "build_dsc_from_cache",
    "build_dsc_from_cache_dir",
    "build_image_file",
    "build_store",
    "file_image_ranges",
    "find_main_cache",
    "image_file_parts",
    "iter_files",
    "mach_slices",
    "open_cache",
    "parse_dsc",
    "parse_image_file",
    "process_file",
    "resolve",
    "resolve_dsc",
    "resolve_image_file",
    "uuid_hex",
    "write_image_file",
]
