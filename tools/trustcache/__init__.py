"""Apple static trust cache decoder, merger and serializer for XNU.

XNU's ``load_static_trust_cache()`` (``bsd/kern/kern_trustcache.c``) reads a
``trust_cache_offsets_t`` container from ``/chosen/memory-map/TrustCache``. On a
RELEASE kernel without engineering caches, only module 0 (``kTCTypeStatic``) is
always loaded, so Apple's trust caches and our own Mach-O CDHashes are merged
into one sorted, de-duplicated version-2 module at index 0.
"""

from tools.trustcache.trustcache import (
    CDHASH_SIZE,
    ENTRY_SIZES,
    HASH_ALGORITHMS,
    HASH_NAMES,
    MAX_VERSION,
    MODULE_HEADER_SIZE,
    UUID_SIZE,
    BuildReport,
    TrustCacheEntry,
    TrustCacheModule,
    build_trustcache,
    decode_trustcache,
    format_dump,
    macho_cdhashes,
    main,
    parse_container,
    parse_module,
    serialize_module,
    serialize_static_container,
    unwrap_im4p,
)

__all__ = [
    "BuildReport",
    "CDHASH_SIZE",
    "ENTRY_SIZES",
    "HASH_ALGORITHMS",
    "HASH_NAMES",
    "MAX_VERSION",
    "MODULE_HEADER_SIZE",
    "TrustCacheEntry",
    "TrustCacheModule",
    "UUID_SIZE",
    "build_trustcache",
    "decode_trustcache",
    "format_dump",
    "macho_cdhashes",
    "main",
    "parse_container",
    "parse_module",
    "serialize_module",
    "serialize_static_container",
    "unwrap_im4p",
]
