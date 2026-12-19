# The next route: macOS 27 on `xnu-12377.121.6` — the analysis before the branch (2026-12-13)

Read-only analysis made before the branch was opened, on the author's order of 2026-12-13 (« nouvelle
branche pour [un] macOS plus récent, donc phase préalable d'analyse »). Nothing here was booted. It
complements [ADR 0021](../decisions/0021-macos-13-5-proof-of-concept-then-a-current-macos.md), whose
measurements of macOS 27's cache it does not repeat. The decisions taken from it are
[ADR 0022](../decisions/0022-macos-27-on-xnu-12377-on-a-branch.md): **macOS 27.2.1 on `xnu-12377.121.6`**,
on the branch `macos-27`, the 13.5 route frozen.

## The target

- **macOS 27's kernel source is still not published.** The newest tag of Apple's `xnu` repository is
  `xnu-12377.121.6`; the repository was last pushed on 2026-06-18. Rule 4 of ADR 0021 therefore named
  **macOS 26**; ADR 0022 chose macOS 27 on this kernel instead, for the reasons below.
- **The pairing:** Apple's open-source distribution maps `macos-265` to `xnu-12377.121.6` and `macos-264`
  to `xnu-12377.101.15`; no `macos-266` tag exists. The userland that matches the newest published
  kernel is **macOS 26.5, build 25F71**. Its restore image is `UniversalMac_26.5_25F71_Restore.ipsw`,
  19.77 GB, on Apple's CDN (`updates.cdn-apple.com/2026SpringFCS/fullrestores/122-58869/…`, listed by
  ipsw.me for `VirtualMac2,1`). The newest macOS 26 overall is 26.6.2 (25G83), whose kernel source is
  not published. Apple's own catalog (`mesu.apple.com`) now lists only macOS 27.2.1 (26B131).
- **Why the pairing matters:** our kernel is Apple's source with our patches, and the kexts of the
  restore image's kernel collection are prelinked against it (ADR 0020). On 13.5 the tree and the
  restore image were the same release. On macOS 27 they are not: the kexts of 27's kernel collection were
  built against a newer kernel than `xnu-12377`, so their interface to ours (symbols, vtables, structure
  layouts) is what the prelinker checks first. The tablet port below shows the gap can be bridged on
  this tree.

## The kernel: what a rebase from `xnu-8796.141.3` to `xnu-12377.121.6` moves

Measured on `third_party/xnu` (branch `darwintv`, 118 patches) against the two upstream tags, through
GitHub's API (no source downloaded):

| | Count |
| --- | --- |
| Files our patches add (`dtv_*`, our drivers, our policies) | 69 files, 27,808 lines |
| Upstream files our patches modify | 97 files, +3,219 / −159 lines, 288 hunks |
| … unchanged upstream between the two tags | 11 |
| … changed upstream | 84 |
| … gone or moved (`osfmk/kern/task_policy.c`, `libkern/conf/Makefile.template`) | 2 |

The patches are additive (159 deleted lines in all), so most hunks are insertions that move with their
context. The nine heaviest upstream files are `pexpert/arm/pe_serial.c` (+395), `osfmk/arm64/sleh.c`
(+302, our EL0 emulation), `osfmk/kern/exception.c` (+246, the crash log and the sampler),
`osfmk/prng/prng_random.c` (+199), `libkern/c++/OSKext.cpp` (+199), `bsd/vfs/vfs_subr.c`,
`osfmk/arm64/start.s`, `osfmk/kern/kalloc.c` and `osfmk/arm/pmap/pmap.c`. The 69 files of our own
compile against XNU's internal interfaces (kalloc, pmap, IOKit, the MAC framework), which three major
releases changed: they are the larger half of the work, not the hunks.

What ADR 0021 already established and this rebase must respect: `xnu-12377`'s macOS configuration
builds without SPTM unless `MASTER_CONFIG_ENABLE_SPTM`, the PPL path stays, and the arm64 shared region
is 6 GiB (4 GiB in `xnu-8796`).

## The instructions the Cortex-A76 lacks

Our kernel's EL0 fallback (`osfmk/arm64/sleh.c`) already emulates the PAC branches and loads
(`retaa`, `braa`, `blraa`, `ldraa`), `pacga`, the PAC register forms, `ldapur`/`stlur` (RCpc 2) and
the PSTATE registers `S3_3_C4_C2_5/6/7` (DIT among them). Not yet:

- `fcmla` and `fjcvtzs` (ARMv8.3): ADR 0021 counted 15 and 789 sites in 13.5's cache, 10,557 and
  2,161 in 27.0.1's; 27.2.1's are counted again on its cache.
- From the macOS 27.2.1 port of another project (`yrlmz14/MacOS-on-Raspberry-Pi`, 2026-12-13, an HLE
  route, not a kernel): `CNTPCTSS_EL0`/`CNTVCTSS_EL0` (ARMv8.6), `SB`, `MSR/MRS DIT`, and SHA3's `EOR3`,
  `BCAX`, `RAX1`, `XAR` met at run time on the A76. Their list was met at run time on 27.2.1; we
  count the same instructions statically with ADR 0021's scanner.
- SME (`smstart`/`smstop`), on code paths taken only when the CPU reports SME: the kernel must not
  report it.

## The shared cache and `tools.pacstrip`

`tools.pacstrip.cache` reads 13.5's layout only (one main file, slide info version 3). macOS 27's cache
is 80 files with slide info version 5 (ADR 0021). The method carries over (the PAC density is 2.4 % to
2.7 % of executable words), the reader does not: it must learn sub-caches and slide info 5. The size of
27.2.1's cache against the kernel's 6 GiB region is the first number to measure: 27.0.1's asks for
6.90 GiB and does not fit the region as published. How the tablet's port makes it fit is read in its
patches, not copied.

## What else is measured again

- **The kernel collection and our kexts** (ADR 0020): `DtvMobileFramebuffer` subclasses
  `IOMobileFramebufferLegacy` and `DtvMetalAccelerator` subclasses `IOAccelerator`; the prelinker
  compares vtables slot by slot, so 27's families are compared again.
- **The Metal device** (`DtvMetal.bundle`) subclasses Metal's private classes (`_MTLDevice`,
  `_MTLCommandBuffer`, …) and patches a few of their methods; macOS 27 is of the Metal 4 generation, so
  the object graph is measured again before any rebuild.
- **WindowServer and the design of macOS 26 and 27**: their translucent material is composited with blurs; under
  QEMU our renderer is software, so the cost of a frame is measured early.
- **Memory**: 13.5's cache is 3.43 GB, 27's 7.04 GB; the guest is 10 GiB with the root as a RAM disk
  (Q130), and the bench board has 4 GB. A root on a virtual disk instead of in RAM becomes necessary.
- **The userland walls of 13.5** (Q120–Q130): most were missing files or launchd jobs of Apple's; the
  recipe that writes the image should carry them from the start (the path list, the Data template, the
  LaunchAgents, the power and jetsam settings, the device-tree options `--sleep-disabled` and
  `--host-time`).

## What carries over unchanged

The board's drivers outside XNU (the loader, the framebuffer and scaler, the SD controller), Mesa and
`libdtv-air`, the prelinker's method, `tools.rootimage` (owners, restrict, account), `tools.qemuboot` and
its options, the probes' method (`dtvcrash`, `dtvtrace`, `dtvsample`), and the diagnostic habits of this
mission.

## The order of work on the branch

1. Measure macOS 27's cache (this Mac's 27.0.1 first, then 27.2.1's from its restore image): size against
   6 GiB, sub-caches, slide info, the A76-missing instructions.
2. Build Apple's `xnu-12377.121.6` (fetched into `third_party/xnu`) without our patches, in Apple's VMAPPLE
   configuration, since the board's configuration is ours
   (the "count what breaks" step of the roadmap's durable road).
3. Rebase the patches in three groups: boot and board (loader interface, serial, timer, interrupts,
   CPUs), memory and VM (pmap, kalloc, the shared region), then the macOS-variant policies (AMFI,
   Sandbox, Quarantine stand-ins, ADR 0019).
4. Teach `tools.pacstrip.cache` the new layout; teach the prelinker 27's kernel collection.
5. Boot under QEMU to the shell, then to `WindowServer`, carrying the 13.5 image changes in the recipe.

## Other projects that bear on the next route (read on 2026-12-13, not reproduced)

To go into `docs/research/prior-art.yaml` once the session that keeps it has committed its current
records. None of their code is taken; they are read as references.

- **UniXNU** (`github.com/UniXNU`, 3,439 stars, created 2026-10-19, no licence declared): a framework
  that runs iOS and macOS on non-Apple arm64 hardware through UEFI — a bootloader (`DarwinBoot`), a
  device-tree platform expert (`ArmDTPlatform`), a QEMU platform (`ArmVirtPlatform`), a CPU, GIC and timer
  driver (`ArmCpu`), virtio block and console drivers, a RAM block with a persistent overlay, a native
  Adreno 740 driver and a Metal frontend over `metal2vulkan`. Its macOS 27 profile follows the kernel
  patches of **macOS-DroidVM** (`github.com/Droid-VM/macOS-DroidVM`): the union root volume, code
  signature pages on a 4 KiB kernel, the 24 MHz timebase, realtime and `mmap` fixes, exec denial.
- **UniXNU-gts8wifi** (`github.com/Jakjjeong/UniXNU-gts8wifi`, licence "Other"): **macOS 27.3
  (26C5035r) native on a Galaxy Tab S8 (SM8450)** with UniXNU — desktop, Finder, Safari, touch, Wi-Fi
  (Linux's ath11k built for XNU), Bluetooth, USB, storage that survives a restart, cameras; no sleep, no
  hardware video decoding, no Apple Account (no Secure Enclave). **Checked in its `patches/xnu-macos/series`,
  whose first line reads "macOS 27.3 (xnu-12377) on SM8450": macOS 27's userland runs there on the
  published `xnu-12377`, with 16 patches.** Among them: a 4 KiB kernel whose user pmaps get four-level
  tables and a 47-bit range ("arm64e macOS processes map above the iOS 36-bit range"); the
  `security.mac.lockdown_mode_state_public` sysctl that Darwin 26's userland reads (without it,
  `os_lockdown_mode_enabled` aborts launchd); the virtual timer in place of a trapped physical one; and
  board patches (idle, parked cores, USB power tree). Its board file notes that `xnu-12377` needs Apple's
  clang (we build on macOS). This questions ADR 0021's premise that macOS 27 waits for its own kernel
  source (27's cache asks for 6.90 GiB against the published kernel's 6 GiB region).
- **MacOS-on-Raspberry-Pi** (`github.com/yrlmz14/MacOS-on-Raspberry-Pi`, GPL-3.0-or-later, created
  2026-12-13): macOS 27.2.1 (26B131) on a 4 GB Raspberry Pi 5 through `tiann/iDroid`'s high-level
  emulation (`ikernel`: Apple's userland on Linux, no XNU), Metal over Vulkan on `llvmpipe`, 30 frames a
  second at 1280×800, HDMI and USB input. Its engineering log shows a first attempt with UniXNU under KVM
  on the Pi 5 (iPadOS 17 to the root mount), then the move to iDroid. Useful to us: its list of the
  instructions the A76 lacks for macOS 27, and its measurements of a 4 GB board (zram, swap).

**What the author chose (ADR 0022):** macOS 27 on the published `xnu-12377`, rather than macOS 26.5
(the exact pair of that kernel, which ADR 0021's rule gave): it is the current release, what the other
projects run, and what this Mac runs (macOS 27.0.1, 26A434), whose own cache, in
`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/`, can be measured without any download.

## Downloads (the author's word, 2026-12-13)

- The tag `xnu-12377.121.6`, fetched into `third_party/xnu` at depth 1 from the remote it already has
  (`github.com/apple-oss-distributions/xnu`; commit `ac9718fb1af6`).
- `UniversalMac_27.2.1_26B131_Restore.ipsw` (25.6 GB) from Apple's CDN, as Apple's own catalog
  (`mesu.apple.com`) lists it, with the SHA-1 that catalog gives; kept outside the repository.

## The cleanup of `main` before the branch (audit of 2026-12-13, 543 tracked files)

Checked by hand where marked ✓. Four lots, each its own commit, each with `make check`; the author chose all
four:

**A. The front pages say false or stale things** (the first thing a reader sees):
- ✓ `README.md` says Apple's security subsystems are "not stood in for or made permissive" apart from
  ADR 0015's exception: false since ADR 0019 and `docs/security-debt.md`.
- `STATUS.md`, `ROADMAP.md`, `docs/ai-handoff.md`, `docs/index.md` date from 2026-12-11 (patches
  0001–0097, M4's gate still "not passed"); ADR 0019's status says "not yet implemented" (0106 does).
- `NEXT_TASK.md`: 750 lines, eleven stacked boxes and the M5 mission prompt; condensed to the current
  state and the next route, the rest moved to `docs/archive/`.
- `ARCHITECTURE.md` lacks `kexts/`, `tools/qemuboot`, `tools/qemufb`, `tools/dyldcache`, `hil_tools/`,
  `configs/macos-root`.

**B. Licences and credits:**
- ✓ `THIRD_PARTY_LICENSES.md` and `NOTICE` say of HakiOS "no code is copied", while 26 files of
  `tools/gpu/air` and `tools/gpu/metal` carry its notice; Mesa (patch 0069's `v3d_drm.h`,
  `tools/gpu/mesa-patches`) and Apple's `msdosfs` (patch 0034) are missing. `tools/gpu/air/air_metal.h`
  lacks its notice and has drifted from its twin in `tools/gpu/metal/`.
- ✓ `pyproject.toml`, `CITATION.cff`, `docs/getting-started.md`, `docs/contributing.md` point at
  `github.com/Vincas94/darwintv` (DarwinTV's original repository).

**C. Dead code and leftovers of the tvOS route:**
- `scripts/build-metal.sh` and `tests/test_build_metal.py` (AppleTVOS SDK only; no test covers
  `build-metal-macos.sh`), `tools/gpu/metal/Info.plist` (AppleTVOS); `scripts/build-loader.sh`
  (duplicates `make loader`); `scripts/publish-netboot.sh`, `flash-payload.sh`, `power-cycle.sh`,
  `serial-capture.sh` and their Makefile targets (replaced by `hil_tools`); `configs/pi5/config-payload.txt`;
  `configs/pi5/eeprom-netboot.conf` (the old Linux host's, with a home LAN address); `.env.example`
  (AppleTV5,3). Kept: `build-mesa.sh --tvos`, the only cross-build of Mesa's `v3d` for an Apple guest,
  until a `--macos-guest` v3d build replaces it.
- `docs/ipsw.md` (AppleTV5,3 16.6) rewritten for macOS; `docs/updates.md`, `docs/large-images.md`,
  `docs/comparison.md` archived; ADR 0003 and 0011 marked superseded by ADR 0016.
- Docstrings that still say "tvOS" in tools used by the macOS route (`tools/dyldcache`, `tools/qemufb`,
  `tools/init/shim_mount.c`).

**D. The kernel's dormant patch 0112** (`csops` answers, "test met, dormant" in the security debt):
removed by a reverting patch 0119 rather than by rewriting `darwintv`'s history; the variant and the
default build checked, one boot.

**Left for the publication pass (ADR 0021 step 2), not done now:** the author's name and personal
e-mail in 104 patch headers and the 46 commits (18 patches use the placeholder `x <x@x>`); the home
network details (`docs/network-boot.md`, `docs/hardware/test-rig.md`); the `~/dev/...` paths of the
author's machine in the notes; what the notes and `docs/research/prior-art.yaml` say of other projects
(ADR 0016's pass). Moving the tvOS rows out of `docs/facts.md` and `docs/open-questions.md` is also
left for later: large, and not misleading where they are marked as inherited.

