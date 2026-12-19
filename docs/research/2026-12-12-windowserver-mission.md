# Mission WindowServer, first session: from the rootless answer to `opendirectoryd` (2026-12-11/12)

Under QEMU only. Goal of the mission: a PNG of the framebuffer drawn by macOS 13.5's own `WindowServer` on
the darwin-pi5 kernel, with the logs of the same boot and ten minutes without a respawn. **Not reached in
this session.** This note says how far the boot went, wall by wall, with the evidence of each step, and
what stands now.

Every log named here is in `~/dev/darwintv-apple/m5/work/` (outside the repository); every boot has its
provenance header (kernel, image and their digests, command line, `endpointsecurity=NEUTRALISED`,
`rootless=SF_RESTRICTED-ADR0017`).

## Resume

- **Lot A (baseline of ADR 0017):** with patch 0101 and an image built with `--restrict-system`, the 21 lines
  `Non-system service tried to claim event stream` are gone and `notifyd` runs (`m5-v15s`, `m5-v15t`).
- **Walls passed, in order** (each with proof, fix, proof of the fix):
  1. `launchd` exits, pid 1 with it: `could not re-join root audit session` (`m5-v15s`). macOS's launchd joins
     the root audit session for system services; our kernel had no `CONFIG_AUDIT`. Patch 0102: `config_audit`
     in the macOS variant, as in Apple's `MASTER.arm64.MacOSX`. After it: ten minutes, no panic (`m5-v15t`).
  2. `WindowServer` exits with status 1, 36 ms after its start (`m5-v16b` to `m5-v16d`). A diagnostic of
     ours (patch 0103, `dtvexit=`) printed the frames of the `exit()`: `main` of `WindowServer`, its
     environment set-up (`getpwuid`, `confstr(_CS_DARWIN_USER_TEMP_DIR)`, `sandbox_init_with_parameters`)
     (`m5-v16e`). The cause was **a regression of ours**: patch 0101 as first written answered every Sandbox
     call 2, the generic `sandbox_check`, and refused the ones that were not the rootless shape; `launchd`
     asks that call for every Mach lookup: 20,283 `denied lookup … error = 159: Sandbox restriction` in
     `m5-v15t`, 0 in `m5-mu-v13` and `m5-mu-v14b` before 0101. Fixed in 0101: only the exact shape that
     `rootless_check_trusted_internal` builds is answered, every other check keeps the stub's answer. After
     it: 0 denied lookups, `WindowServer` stays `running` ten minutes (`m5-v16f`).
  3. `WindowServer` waits in `confstr` → `_dirhelper` → `mbr_uid_to_uuid` for `opendirectoryd`
     (`dtvsample`, `m5-v16f`). `opendirectoryd` loops on `Initialization: Still trying to open …`: the image
     had no local directory (`/private/var/db/dslocal`, which a Mac's data volume takes from
     `/System/Library/Templates/Data`) and no `/System/Library/OpenDirectory` modules. Both added.
  4. `opendirectoryd` dies of `SIGSYS` in `identitysvc` (syscall 293), compiled only with
     `CONFIG_EXT_RESOLVER` (`m5-v16i`). Patch 0104: the userland file-system options of
     `MASTER.arm64.MacOSX` (`config_ext_resolver`, `config_volfs`, `config_triggers`, `config_file_leases`).
  5. `opendirectoryd` crashes in its `PlistFile` module: `CFNumberFormatterCreate` returns NULL and the next
     call dereferences it (`m5-v16j`, `m5-v16k`; the module found by matching the four return addresses of
     the frames against each module's code). No ICU data in the image: `/usr/share/icu` added; no crash after
     (`m5-v16l`).
- **Where it stands: `opendirectoryd`'s `SystemCache` module holds every libinfo and membership request for a
  user other than root.** Measured on the guest's own console shell (`com.darwintv.consolesh`, driven by
  `tools.qemuboot --type`): `launchctl print` shows all of `opendirectoryd`'s Mach services checked in
  (`m5-v16r`); `dscl . -read /Users/_windowserver` answers `UniqueID: 88`, `GeneratedUID
  FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000058` (`m5-v16w`); the numeric search and `/Search` answer too
  (`dscl . -search /Users UniqueID 88`, `m5-v16z`); `dscacheutil -q user -a name root` answers, but the same for
  `_windowserver` never does, and `dscacheutil -statistics` says `Unable to get details from the cache node`
  (`m5-v16y`). `odutil show all` lists the requests that wait, all with `Current Module: SystemCache`, some for
  150 s and more: `getpwnam` of `xpcproxy` and `keybagd`, `getgrnam` of `auditd`, `mbr_identifier_translate` of
  `syslogd` and of **`WindowServer`** (`m5-v16y`). The module's strings carry `maximum number of libinfo calls
  are already in flight`. Two hypotheses tested and refuted: a race at boot (a `launchctl kickstart -k` of
  `opendirectoryd` on a settled system leaves the new requests, `WindowServer`'s re-sent one among them, in the
  same state, `m5-v17b`), and a cache in a bad state (`dscacheutil -flushcache` changes nothing; `getgrnam` of
  `wheel` and a lookup by uid hang the same way, `m5-v17c`). The guest's `os_log` cannot be read yet: `logd` stores it,
  but `/var/db/uuidtext` is empty and `log show` composes nothing (`<compose failure [shared UUID]>`, `m5-v17e`).
  Cause not found: see Q113.
- **A second problem, found and fixed on the way: the RAM disk was not withheld from the kernel under QEMU.**
  From `m5-v16l` on, the guest reported a corrupt catalog B-tree at run time (`hfs_swap_BTNode: invalid forward
  link`, `hfs_mark_inconsistent`, about three minutes in) while the images pass `fsck_hfs -n -f`. The loader gave
  the kernel `0x23f000000` bytes from `0x41000000` and `vm_page_bootstrap` counted 579,940 free pages: the 6 GiB
  RAM disk at `0x90000000` was free memory to the kernel. The loader withholds only the children of
  `/reserved-memory` (`fdt_ram_limit`, and `/chosen/reserved-ranges` with the upper bank of patch 0039); QEMU
  11.1's tree has no such node, and M5 had made `tools/qemuboot` compile the tree without the ramdisk node rather
  than make one. Fixed (`6e97af2`): the node is made, and two faults of `patch_dts` that this exposed (a `}};` and
  a 6 GiB size in one cell) are fixed with a test that compiles a card-sized node with `dtc`. After it:
  `reserved ranges: 1, 393280 pages withheld`, 186,660 free pages, no corruption and no panic in ten minutes
  (`m5-v16u`). **Every QEMU boot of M5 before this ran with the root unprotected;** their results stand where
  they used little memory, but none of them is evidence of memory behaviour.
- **An independent piece of step 3, checked on the host:** our AIR front end (`tools/gpu/air`, softpipe) reads the
  55 functions of 13.5's `SkyLightShaders.air64.metallib` (`WindowServer`'s own shaders) and draws 37 of its 43
  fragment functions; the 6 others are refused by the draw's binding validation (the harness binds 48-byte buffers
  and 2D textures where they declare 64 or 144 bytes and a `texture1d`), the 11 vertex functions are untested
  (`prior-art.yaml`, PA-131).
- **Display (lots C and D): not reached.** Q112 (ADR 0018's families bring Apple's AMFI and the FIPS wall): the
  author answered "IOSurface seul d'abord" for the first family; the two others still wait on the author.
- **`IOSurface` alone, after the author's answer (`m5-v18a`).** `python -m tools.prelink --kernel
  kernel.variant-0104 --collection kc-mac14g.bin` with the three HFS+ roots and `--root com.apple.iokit.IOSurface`
  (`--anchor 0xfffffff007c00000 --rewrite-pac`): 4 modules, 0 names unresolved, 6,740 branches relocated (the
  same closure from `kc-vma2.bin` gives the same counts). The `__PRELINK_INFO` entry is copied whole, its
  `IOKitPersonalities` with it, so the catalog matches it at boot. In the guest, `ioreg` lists `IOSurfaceRoot
  <class IOSurfaceRoot>` under `IOResources`, `registered, matched, active`, beside our `DtvSurfaceRoot` (named
  `IOCoreSurfaceRoot`). They do not collide: 13.5's dyld cache carries `IOSurfaceRoot` and
  `IOSurfaceRootUserClient` and never `IOCoreSurfaceRoot`, so macOS's framework finds the root by its class. No
  user client at four minutes: `WindowServer` (pid 99) still waits on `opendirectoryd`. No panic in seven minutes.
  The image has no `grep` or `head`: typed commands must not pipe into them.

## After the session's answer to Q112: Q113's cause (2026-12-12, 05:05 to 06:52)

- `launchctl debug … --environment OS_ACTIVITY_DT_MODE=YES` on `opendirectoryd` printed nothing of its `os_log`
  (`m5-v18c`; `launchctl debug` stays in the foreground, so it must be sent with `&`, `m5-v18b`). But the
  `kickstart -k` showed the old process ignoring `SIGKILL` (`service is still not a zombie, abandoning`): a thread
  waiting in the kernel, uninterruptibly.
- `dtvsample=opendirectoryd` (`m5-v18d`), placed with `tools.dyldcache place --names`: one thread in
  `___gethostuuid` under the binary's code, ten in `dispatch_sync` (`kevent_id`) behind it, one in `___identitysvc`
  (the resolver's idle wait, patch 0104). The kernel's `gethostuuid` → `IOBSDGetPlatformUUID` → `waitForService`
  of the `IOPlatformUUID` resource, with no timeout when the caller passes none; the arm64 kernel derives the UUID
  only from `/chosen/unique-chip-id` and `chip-id`, which our ADT carries only when asked. The same wait held
  tvOS's `configd` on 2026-12-07 (the comment of `MACHINE_UNIQUE_CHIP_ID` in `tools/adt/adt.py`).
- `tools.qemuboot` learnt `--machine-identifier` (passed to `tools.payload pack`). With it (`m5-v18e`):
  `odutil show requests` lists nothing, `WindowServer` no longer waits on `opendirectoryd`, and exits with status 1
  every ten seconds; `dtvexit=WindowServer` puts the exit in `main` (binary `+0x3680` ← `+0x33b0`, `m5-v18f`),
  the site of `m5-v16e`'s exits. Not read further: the session's time limit (06:24) was passed by 28 minutes
  before this was noticed.
- Not decided here: whether the machine identifier of ours belongs on the macOS card (Q113's decision). Nothing in
  `scripts/mkcard-macos.sh` changed.

## What was checked, what was not

- **Verified under QEMU:** every boot named above, its log in `~/dev/darwintv-apple/m5/work/`; the default kernel
  after 0101 to 0104 (5,815 exported names, `diff` empty against the 0099 baseline, same size, built clean at
  `78c208b`); `make check` before each commit. The variant kernel booted in this session (`hfs-0104.macho`) was
  built before a last change of 0101 that only puts `__unused` back on a parameter for the embedded build.
- **Not verified:** nothing on the board (the bench was not used); no tvOS boot; the display path (what
  `WindowServer` opens) was never reached, so no `IOMobileFramebuffer`, `IOSurface` or accelerator opening is
  claimed; the vertex functions of `SkyLightShaders`.
- **Copied from older notes, not re-checked:** the M5 walls before this session, except where a boot above
  re-ran them.

## Gestures for the author

None for this session's work. Decisions: Q112 (ii) to (iv), for `IOGPUFamily` and `IOMobileGraphicsFamily`; (i) is
answered and applied.
