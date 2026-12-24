# The restore image (IPSW)

The macOS route reads Apple's restore image of **macOS 13.5, build 22G74**:

```text
UniversalMac_13.5_22G74_Restore.ipsw
```

It is read locally, on the host, and never put in the repository, nor is anything taken out of it
([M2](research/2026-12-10-m2-multiuser.md), its header and its sources: "Apple, read locally and
never in the repository"). No Apple binary is committed (`AGENTS.md`, hard rules), and
`tests/test_layout.py` fails on any `.ipsw`, `.dmg` or `.im4p` file under the repository's root,
ignored or not.

For macOS 27.2.1, the route in use, the installer does all of it: the address, the digests, the keys and the
extraction are in `tools/installer/media.py` ([the installer factory](installer-factory.md)). What follows is 13.5's.

Where the file is downloaded from, its digests, and the commands that open it and mount its volumes
are not documented here yet.

## What is taken from it, and the tool that handles each part

| Part | What the route uses it for | Tool of this repository |
|---|---|---|
| Apple's OS tree (the system volume) | the programs and libraries of the root | `tools.rootimage.build --tree`, `tools.rootimage.overlay --source` |
| The SystemOS cryptex | a second source root for the same step | `tools.rootimage.overlay --source` |
| The dyld shared cache | `/System/Library/dyld/` of the root; names for crash and sample logs | `tools.pacstrip`, `tools.rootimage.build --cache`, `tools.dyldcache` |
| The kernel collection | Apple's kexts, prelinked into our kernel; the layout of Apple's classes | `tools.prelink`, `tools/kexthdr` |

### The system volume and the SystemOS cryptex

- M2 mounted the image's SystemOS cryptex read-only at `/private/tmp/m1cryptex` (M2, header and
  sources).
- `tools.rootimage.overlay` adds programs to a copy of a root image from "Apple's OS tree mounted
  read-only on the host", two source roots searched in order, `/private/tmp/m1os` then
  `/private/tmp/m1cryptex`. Each Mach-O it copies is rewritten for its arm64e slice (the
  `tools.pacstrip` step) and signed ad hoc, so that it runs on a core without pointer
  authentication (`tools/rootimage/overlay.py`); the Cortex-A76 has none
  ([ADR 0020](decisions/0020-our-kexts-linked-at-their-final-addresses.md), point 2).
- `tools.rootimage.build --tree` embeds "a tree of Apple's userland and our own few files" in a
  case-sensitive HFS+ volume (`hdiutil create -layout NONE`), and never overwrites an image
  (`tools/rootimage/build.py`). M2's tree was the pruned root of M1 (M2, sources).
- The boot-task list does not need the cryptex: the tasks that read it fail soft, and `dyld` serves
  every library from `/System/Library/dyld/` (M2, "The root shape").

### The dyld shared cache

- `tools.rootimage.build --cache DIR` copies `/System/Library/dyld/dyld_shared_cache_*` from the
  cache directory it is given, "the rewritten cache, or a restored one", into the image; the cache
  is 3.4 GB. After writing, it prints the SHA-256 of six corecrypto code sections read back from the
  image it produced (`tools.rootimage.fingerprint`), because the FIPS self-test hashes corecrypto
  and `tools/pacstrip` rewrites it (`tools/rootimage/build.py`, `tools/rootimage/fingerprint.py`).
- The rewrite is `tools/pacstrip` (`rewrite.py` and `cache.py`, M2's sources); M2 recounted its
  work with `python3 -m tools.pacstrip.cache ~/dev/scratch/m1/cache --check` over the 6,585
  instruction sections of the 13.5 cache (M2, S0.1).
- `tools.dyldcache` reads a split cache directory (`dyld_shared_cache_arm64` and its subcaches,
  `.01`, `.dyldlinkedit` and the others) to place the frames of the kernel's crash reports
  (`dtvcrash=1`, patch 0056) and thread samples (`dtvsample=`, patch 0060) in their images and name
  them by exports:

  ```sh
  python -m tools.dyldcache place DYLD_DIR LOG [--names]
  python -m tools.dyldcache name DYLD_DIR IMAGE+0xOFF [IMAGE+0xOFF ...]
  ```

  The window server mission placed `opendirectoryd`'s samples that way
  ([its note](research/2026-12-12-windowserver-mission.md)).
- Which volume of the image the cache directory is copied from, and how, is not documented here yet.

### The kernel collection

- Our kexts are linked at their final addresses and placed by `tools.prelink` next to the closure of
  Apple's kexts; `tools/kexthdr` reads a class's vtable in "the author's collection" and writes a C++
  header into `build/` only. A kext cannot be built without that collection, "like the prelinked
  kernel itself" ([ADR 0020](decisions/0020-our-kexts-linked-at-their-final-addresses.md)).
- The collections the sources name are `kc-vma2.bin` (ADR 0020) and `kc-mac14g.bin`:
  `python -m tools.prelink --kernel kernel.variant-0104 --collection kc-mac14g.bin`, with the three
  HFS+ roots and `--root com.apple.iokit.IOSurface`, gives 4 modules, and the same closure from
  `kc-vma2.bin` gives the same counts ([the window server note](research/2026-12-12-windowserver-mission.md)).
- Which entry of the image each collection comes from, and how it is extracted, is not documented
  here yet.

## Where the parts end up

`scripts/mkcard-macos.sh --root IMAGE --kernel KERNEL.macho --out IMAGE` writes the image of a
card, as a file: a master boot record with p1, FAT32 `BOOT` (the loader linked for `0x80000`, the
firmware's device tree, `config.txt`, the payload), and p2, the HFS+ root made by
`tools.rootimage.build`, which the kernel reads through its own driver (`rd=disk0s2`). `--kernel`
is "the kernel of the tree prelinked with Apple's HFS+, for the board" (`scripts/mkcard-macos.sh
--help`).

## Legal

The restore image and everything taken out of it are Apple's: they stay on the host and are never
committed or distributed (`AGENTS.md`, hard rules; [Safety](safety.md), "Legal").
