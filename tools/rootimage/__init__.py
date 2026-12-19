"""The recipe of the macOS bench's root image, and the fingerprint of its cache.

``tools.rootimage.build`` writes an HFS+ volume from a tree and a dyld shared
cache; ``tools.rootimage.fingerprint`` says which corecrypto code sections an
image actually holds, because a boot that reads them cannot be trusted to
remember what it was built from.

Nothing is imported here: ``python -m tools.rootimage.build`` is how the recipe
runs, and importing the submodules from the package would execute them twice.
"""
