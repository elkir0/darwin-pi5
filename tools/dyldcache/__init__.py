"""Read Apple's split dyld shared cache: place frames in images and name them by exports.

The kernel prints userland crash backtraces with ``dtvcrash=1`` (``docs/patches.md`` 0056) and
periodic thread samples with ``dtvsample=<names>`` (``docs/patches.md`` 0060).  This package
reads a split ``dyld_shared_cache_arm64`` directory on the host to place those addresses in their
cache images and to resolve each offset to the nearest exported symbol from the image's Mach-O
export trie.

Nothing of Apple's enters the repository: every command reads a cache directory given on the
command line.
"""

from __future__ import annotations

from tools.dyldcache.cache import MAIN_CACHE_NAME, DyldCache, Image, Mapping
from tools.dyldcache.exports import exports, nearest, parse_trie, read_uleb128
from tools.dyldcache.samples import PlacedFrame, format_log, place_address, read_log

__all__ = [
    "MAIN_CACHE_NAME",
    "DyldCache",
    "Image",
    "Mapping",
    "PlacedFrame",
    "exports",
    "format_log",
    "nearest",
    "parse_trie",
    "place_address",
    "read_log",
    "read_uleb128",
]
