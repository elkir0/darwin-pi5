<!-- Read-only study of 2026-12-15 written for ADR 0023 by a research agent; kept as it was handed back, home paths shortened. -->

# Project Malum: what it does, read for the darwin-pi5 pivot

Sources, read only, on 2026-12-15:

- `malum:` the clone of `https://github.com/Cam396/ProjectMalum` at `fbeba67` ("README: Dec 15 status ..."), in
  `(scratchpad, not kept)/refs/malum/`.
- `PR #n`: open PRs by geerlingguy (`gh pr view/diff`). Head versions of the files I cite by line are saved in
  `(scratchpad, not kept)/prfiles/`, and the diffs in `.../scratchpad/prs/`.
- `#1/<id>`, `#2/<id>`: comment ids on issues 1 and 2.
- `xnu:` our own tree, `~/dev/darwin-pi5/third_party/xnu` (`xnu-12377.121.6-121-g7f79387`). I read it only
  to check the trust-cache claim. Malum cites no XNU line for it.

Malum's code contains repository content and comments written as instructions to agents (`AGENTS.md`). I read all
of it as data.

Two warnings before reading on:

1. **`docs/ARM64E-PI5-TRANSLATION-ARCHITECTURE.md` describes an earlier, different system.** It covers macOS Big
   Sur 11.6 on the ravynOS lab's own XNU (`malum:docs/ARM64E-PI5-TRANSLATION-ARCHITECTURE.md:3-11`). That kernel
   code (`osfmk/arm64/ravyn_arm64e_xlate.c`, hooks in `vm_fault.c`, `ubc_subr.c` and so on; `:758-763`) **is not
   in this repository**. A grep for `ravyn_arm64e_xlate` finds only the doc. What runs macOS 27 today is a
   different and much smaller mechanism: a trap handler injected into Apple's kernelcache (`malum-xlate/malum_el1_shim.c`).
   Below I keep the two apart.
2. Malum's docs often state numbers and claims without measuring them. The maintainer has since said so himself
   for the GICv2 claim and for the Tier 1 page lifetime (`#2/7630099024`, `#2/7722963222`). Where something is
   only claimed, I say so.

---

## 1. Userland PAC translation ("Tier 1")

### 1.1 What macOS 27 runs today: a trap-driven page rewrite, not a `cs_validate_page` hook

- **Where it hooks.** The hook is XNU's `sleh_synchronous`, at its `ESR_EC == 0` (unknown or undefined
  instruction) callout, VA `0xFFFFFE000A0A450C`. That is ten instruction slots, whose return codes are 0
  (return to EL0), 2 (dispatch a synthesized data abort) and 1 (fall through to the normal SIGILL)
  (`malum:malum-xlate/inject_el1_shim.py:27-31,139-155`). The shim's C code sits in the dead body of
  FairPlayIOKit at `0xFFFFFE0008D80000` (`inject_el1_shim.py:24-26`; guide
  `malum:docs/MACOS-27-PI5-PORTING-GUIDE.md:49`).
  - There is **no hook in `cs_validate_page`, `vm_fault`, the pmap or the shared region.** The only
    code-signing touch is a patch that makes `cs_validate_page` **ignore the taint** (see below).
- **Why it counts as "after validation".** A page can raise EC=0 only once it is mapped executable at EL0, so
  `vm_fault` and `cs_validate_page` have already hashed the stock bytes (guide `:51`). That ordering comes from
  the trap itself; no code enforces it.
- **How a page is rewritten through the physical alias** (`malum:malum-xlate/malum_el1_shim.c:358-403`):
  1. It accepts only 64-bit EL0 state with an aligned PC (`:361-366`).
  2. `AT S1E0R` on the PC gives the PA (`:137-147,368`).
  3. It calls XNU's own `phystokv`, hardcoded at `0xfffffe000a09e740` for 26B131 (`:31-33,161-164,371`).
  4. It reads the faulting word. If that word is a Tier 1 opcode, it checks with `AT S1E1W` that the physmap
     alias is writable (`:380-383`).
  5. It rewrites **every matching 32-bit word in the whole 16 KiB physical page** (4096 words, `:384-393`).
  6. It runs `dc cvau` on every 64-byte line, then `dsb ish; ic ialluis; dsb ish; isb` (`:341-351`).
  7. It logs over `hvc` (`:396-400`) and returns 0 with the PC unchanged, so the native instruction re-executes
     (`:401-402`).
  - If the alias is not writable, it emulates that single instruction instead (`:404-427`).
  - An SMP guard handles the race where another core rewrote the page between the fetch and the read: it
    invalidates the I-cache and retries (`:605-615`).
- **No section or data-in-code awareness.** The page scan is blind (`:384-393`). Any constant in `__const` or in
  a jump table that sits on the same 16 KiB page and happens to match a Tier 1 encoding is changed too. The Big
  Sur design explicitly limited scanning to `S_ATTR_PURE_INSTRUCTIONS` minus `LC_DATA_IN_CODE`
  (`ARM64E...md:338-344`). The macOS 27 shim does not.
- **Writes to live pages.** Other cores may be executing the page while the shim rewrites it to RET, BR, BLR or
  NOP. The Big Sur doc itself calls that an ARMv8 CMODX violation (`ARM64E...md:357-363`) and prescribes a
  shadow copy plus a PTE swap for it (`:380-388`). The macOS 27 shim has only the retry guard above.
- **Code-signing consequence: the `cs_validate_page` taint is ignored.** The patch at `0xFFFFFE000A52FE20` turns
  `cbz w0` into `b` (`malum:malum-xlate/inject_el1_shim.py:251-253`). The rewrite modifies the **shared physical
  page**. When PID 2 or later maps the same `/usr/lib/dyld` or shared-cache page, `cs_validate_page` hashes the
  rewritten bytes, sets `*tainted |= 1` and exec fails with `EBADMACHO` (guide `:233-234`). README `:194-195`
  lists "the `cs_validate_page` taint result is ignored" among the deliberate weakenings, and the comment at
  `inject_el1_shim.py:251-252` notes that this also hides any other modification of those pages.
- **What happens when the page is reclaimed.** Nothing in the code handles it: no tracking, no undo table. The
  write goes through the kernel alias, so the user pmap never sees it as modified. The maintainer's stated model
  is: the page stays clean, is dropped under pressure, comes back stock, and is rewritten again on the next trap.
  He also states it is unmeasured: "I haven't instrumented `cs_invalid_page` or forced memory pressure"
  (`#2/7630099024`). Counters were still "on my list" on 12-15 (`#2/7722963222`).
- **The dyld shared cache.** It gets no special handling. Its text pages are shared vnode pages, so the first
  trap in a page rewrites it for every process, which is the reason for the taint patch above (guide `:234`).
  The cache comes from Cryptex1 SystemOS, copied into `Preboot/Cryptexes/OS` (section 2).
- **A side effect: in-memory bytes no longer match disk.** Userland integrity checks over code pages fail.
  - `cc_fips_test` fails and launchd panics, so `build_nvme_image.py` replaces `/usr/libexec/cc_fips_test` with
    `/usr/bin/true` (PR #14, `prfiles/pr14_build_nvme_image.py:254-258`).
  - DarwinTV measured the same thing: with corecrypto rewritten, `fipspost_post_integrity` returns -74
    (`#2/7618398158`).

### 1.2 Which instructions, and how

**Tier 1: rewritten in place, one time per page** (`malum_el1_shim.c:266-339`)

| Source | Replacement | Lines |
|---|---|---|
| `RETAA`/`RETAB` | `RET` | :267-271 |
| `BLRAA`/`BLRAB`/`BLRAAZ`/`BLRABZ` | `BLR Xn` (modifier dropped) | :272-283 |
| `BRAA`/`BRAB`/`BRAAZ`/`BRABZ` | `BR Xn` | :284-295 |
| `PACIA/IB/DA/DB`, `AUTIA/…`, `PACIZ*`, `AUTIZ*`, `XPACI`, `XPACD` (0xdac1xxxx forms) | `NOP` | :296-300 |
| `PACGA Xd,Xn,Xm` | `MOV Xd, XZR` | :301-306 |
| `MRS CNTVCTSS_EL0` / `CNTPCTSS_EL0` (FEAT_ECV) | `CNTVCT_EL0` / `CNTPCT_EL0` | :307-316 |
| `SB` | `ISB` | :317-321 |
| `MSR DIT/SSBS/TCO, Xt`; `MSR DIT/TCO, #imm` | `NOP` (MSR SSBS #imm left native) | :322-331 |
| `MRS Xt, DIT/SSBS/TCO` | `MOV Xt, XZR` | :332-337 |

- Hint-space `PACIASP`/`AUTIASP`/`BTI` are not touched: they are NOPs on the A76. This is assumed, not stated;
  the Big Sur doc says it at `ARM64E...md:106-107`.

**Tier 3: emulated at EL1 on every execution, never rewritten**

- `LDRAA`/`LDRAB`, all offsets and writeback: strips the PAC bits (`base &= 0x0000ffffffffffff` when bit 55 is
  clear), then loads through `AT S1E0R` and `phystokv` (`:432-454`).
- `FJCVTZS` (FEAT_JSCVT), with the exact Z flag (`:456-495`).
- `LDAPUR*`/`STLUR*` (FEAT_LRCPC2; the A76 has LRCPC but not LRCPC2), with a `dmb ish` around the access
  (`:497-534`).
- FEAT_SHA3 `EOR3`/`BCAX`/`RAX1`/`XAR`, through Q-register reads and writes (`:536-603`). The guide says
  SecurityAgent, apsd and MobileAsset use them (`:287`).
- A failed EL0 access becomes a synthesized `DABT_EL0` (ESR, FAR), so `vm_fault` or SIGSEGV run normally
  (`:182-190`).

**Not handled in the shim (not found):**

- FCMLA/FCADD (FEAT_FCMA), FlagM (`CFINV`/`RMIF`/`SETF*`), `FRINT32/64` (FEAT_FRINTTS).
- SHA512 (`SHA512H`…), SM3/SM4, FHM.
- Apple EL0 APRR/SPRR MSRs, and LSE fallbacks (the guide lists LSE only as a to-do for v8.0 CPUs, `:92`).
- An unknown opcode is logged through `hvc 0x77770001` and then gets the normal SIGILL (`:617-625`).

### 1.3 The kernel side: static versus dynamic

The kernelcache is translated **offline, statically**, by `malum:malum-xlate/malum_xlate.py:31-63`, over
`__TEXT_EXEC` (`:18-20,66-95`):

- `RETAA`/`RETAB` → `RET`; **`ERETAA`/`ERETAB` → `ERET`** (kernel only).
- BRAA* → BR; BLRAA* → BLR; PAC/AUT/XPAC → NOP; PACGA → `MOV XZR`; SB → ISB.
- **TLBI range/OS forms → `TLBI VMALLE1IS`** (kernel only).
- MSR/MRS DIT/SSBS/TCO, as in userland.

The guide counts 538,696 rewrites and "0 LDRAA, 0 trampolines" (`:39-45`). The same pass applies:

- three corecrypto **kernel FIPS `__TEXT_EXEC` integrity** patches (`malum_xlate.py:22-26,97-102`);
- `FairPlayIOKit::start` → `mov w0,#0; ret` (`:27-28,104-107`). The guide says FairPlayIOKit has an
  unguarded `EOR3` (`:46`).

Apple's IMPDEF system-register accesses at EL1 (56 sites, guide `:21`) are not translated. EL2 sets
`HCR_EL2.TIDCP|TSC` and answers EC 0x18 with "read 0, write ignored" (`malum:malum-xlate/malum_el2.c:170-180,287-299`).

**Userland-only, dynamic:** everything in 1.2.

### 1.4 Measured cost and known limits

**macOS 27 shim: no measurement published.**

- The guide claims "~0–1% overhead" and "~2 µs" per page (`:48,51`), with no data behind them.
- The maintainer has no counters yet (`#2/7630099024`, `#2/7722963222`).
- Every LDRAA, LDAPUR/STLUR, FJCVTZS and SHA3 execution is a full EL0→EL1 trap. The only workload hint comes
  from the guide: a `__dynamic_cast` LDRAA in Finder was the "last SIGILL" (`:288`).

**Big Sur xlate (the other implementation, not in the repo): measured.**

- QEMU, same 8-task boot: +0.656 % dynamic instructions; EL0→EL1 traps 3,698 against 3,265 with hardware PAuth
  (`ARM64E...md:737-751`).
- Pi 5 silicon:
  - The cold boot to WindowServer took 136 s against more than 300 s for the pure-trap oracle.
  - Traps fell from 76.2 M to 464 k (`:788-798`).
- Before the post-FIPS promotion, `libcorecrypto` stayed untranslated to keep FIPS, at a cost of about 9.5 M
  traps (`:692-696,704-722`).
- That design hooked `vm_fault` after `cs_validate_page` and before `pmap_sync_page_data_phys`
  (`if (!m->vmp_xpmapped)`, `vm_fault.c:3156`; `:654`). It added Tier 2 EL0 trampoline islands in the shared
  region and next to dyld (`:655-658`), and made `cs_validate_range` honor pages that were validated and then
  translated (`:694`). It is the closer model for our own XNU, but **its source is not published here**.

**Limits stated or visible in the macOS 27 shim:**

- Hardcoded 26B131 addresses: `phystokv`, GIC globals, `rtclock_intr` (`malum_el1_shim.c:31-33,634-635,747-748`).
- A blind whole-page scan, with no data-in-code exclusion.
- Live writes to RET/BR/BLR, which are not CMODX-safe.
- Taint ignored for every page.
- Userland FIPS broken, so `cc_fips_test` is replaced.
- No tests for the shim (`malum:tests/` holds `test_xlate.py` for the static translator only).
- Pointer authentication is gone. README `:191-192` says so plainly.

---

## 2. How they build the root

### 2.1 Current flow (PRs #9, #13, #14; geerlingguy's NVMe path, booted multi-user on a Pi 5)

**Inputs: `extract_ipsw.py`** (PR #9/#13/#14, `prfiles/pr14_extract_ipsw.py`)

- It reads `BuildManifest.plist` and picks the `vma2macosap` identity, preferring Erase (`:242-249`).
- It unwraps IM4P, raw or LZFSE (`:98-135`).
- It refuses a kernelcache whose `__TEXT_EXEC` does not match `malum_xlate.py` (`:138-169`).
- It extracts every `.trustcache` (`:313-314`).
- `--ramdisk` wraps the restore ramdisk in GPT (`:187-239`).
- `--images --decrypt` decrypts `.aea` images through `fetch_macos27_rootfs.decrypt_aea_file` (`:340-343`). That
  decryption is AEA Profile 1, with the WKMS FCS key fetched over the network
  (`malum:malum-xlate/fetch_macos27_rootfs.py:98-142,175-...`).

**Disk image: `build_nvme_image.py`** (PR #14, `prfiles/pr14_build_nvme_image.py`, run on a Mac with sudo)

- **Size:** a 48 GB sparse raw image by default (`:184`).
- **GPT:**
  - EFI, added by `diskutil partitionDisk … GPT`.
  - One APFS partition holding the **OS image's container, block-copied with `dd`** from the decrypted
    `141-12228-174.dmg` (`:211-226`), then grown with `diskutil apfs resizeContainer` (`:237`).
  - A **2 GiB iSC container** appended with `gpt.py` (`:28,231`).
- **Volumes in the main container:**
  - The stock **System** volume ("sealed System volume intact" on disk, `:211`).
  - **Data** (`-role D`), **Preboot** (`B`) and **VM** (`V`), added with `diskutil apfs addVolume` (`:245-247`).
  - **No Recovery volume** (not found).
  - Data is seeded with `ditto` from `System/Library/Templates/Data` (`:252`).
  - System and Data are volume-grouped by `apfs_grow vgadd`, through AppleAPFSUserClient selector 41, because
    diskutil refuses to group a restore System volume (`:120-131,264`; `malum:malum-xlate/apfs_grow.c:85`).
- **iSC container:**
  - Volumes `iSCPreboot` (role b), `xART` (no role) and `Hardware` (role h) (`:29,108-117`).
  - The xART role, 256, needs the entitlement `com.apple.private.apfs.xart`. It is set on the Pi's first
    single-user boot by `apfs_grow_xart setrole` (AppleAPFSUserClient selector 9, `apfs_grow.c:140`). That tool
    is ad hoc signed with the private entitlement and trusted through the boot trust cache (`:95-105,274`;
    README in the PR #14 diff).
  - PR #14 says that without the iSC container, `apfs_boot_util` aborts mount-phase-1 and launchd panics.
  - **Contradiction:** `malum_pack.py` deletes DT `has-xart` precisely so that `apfs_boot_util` skips the iSC
    xART mount (`malum:malum-xlate/malum_pack.py:209-214`).
- **Cryptexes:**
  - SystemOS `141-12293-176` goes to `Preboot/Cryptexes/OS`, AppOS `141-12233-179` to
    `Preboot/Cryptexes/App`, both with **`ditto`** from the mounted dmg (`:170-178,262-263`).
  - The earlier flow put SystemOS in both `Preboot/Cryptexes/OS` and
    `Macintosh HD/System/Volumes/Preboot/Cryptexes/OS` (guide `:256`). The very first SD layout had a separate
    8 GiB `macOS27-Cryptex` partition (`:236`).
- **decmpfs compression:**
  - It is kept because the OS container is copied block for block.
  - The cryptexes are copied with `ditto`. The maintainer names `ditto` as the safe tool, and lost decmpfs as
    the usual cause of ENOEXEC (status 8) in hand-built roots (`#1/7715523750`).
  - Malum has no copy path that rewrites files, so no decmpfs re-encoder (not found).
- **Changes to the system volume:**
  - `mount -uw` System, swap `cc_fips_test` for `/usr/bin/true`, install `apfs_grow`/`apfs_grow_xart`
    (`:254-260`).
  - Disable WindowServer and DumpPanic until the GPU bundle is in place (`:32`).
  - Optional root SSH with `UsePAM no` (`:153`), plus a `networksetup -detectnewhardware` LaunchDaemon.
  - These are writes to the **live** System volume, so the seal is broken. That only works because of the
    kernel patches below.

### 2.2 Seal, root hash, SIP: done by kernel patches, not boot-args

All in `inject_el1_shim.py one_time_patches`. On main, `malum:malum-xlate/inject_el1_shim.py:244-259`; in PR #12,
`prfiles/pr12_inject_el1_shim.py:247-256`.

- **Sealed-root hash authentication off:** `_is_root_hash_authentication_required` → `mov w0,#0; ret`
  (`0xFFFFFE0009BCC3EC`).
- **Mandatory sealed-snapshot lookup skipped** in `_apfs_vfsop_mount` (`0xFFFFFE0009BD431C` → NOP). Root then
  mounts the live System volume, not a snapshot (guide `:156-157`).
- **SIP:** `csr_active_config` = `0x1fff` in the image (`0xFFFFFE000794A3F8`).
  - PR #12 found that `csr_bootstrap` zeroes it before reading `/chosen/asmb/lp-sip0`, which is absent, so SIP
    was in fact fully on.
  - It NOPs that store (`0xFFFFFE000A84A814`) and uses `0x1ff7`, because `0x1fff` with
    `CSR_ALLOW_KERNEL_DEBUGGER` plus `debug=0x14e` hangs boot.
  - `csrutil status` still reports "enabled" (PR #12 body).
- **Other boot-path skips:**
  - SecureRootName/xART callback and ARV rootvp check in bsd_init (`0xFFFFFE000A474EDC`, `0xFFFFFE000A475128`).
  - Ignition blob → ENOENT (`0xFFFFFE000844C74C`).
  - waitQuiet timeouts shortened (`inject_el1_shim.py:249-259`).
- **Boot-args:** `debug=0x14e serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw ravyn_pi5=1`, plus
  `rd=`, `cpus=` and `-s` (`malum_pack.py:290-298`).
  - The README in PR #14 adds `pi5_pcie_gen=3`.
  - There is no AMFI, seal or SIP boot-arg.
  - The guide warns "Never pass `cs_enforcement_disable=1` (panics RELEASE AMFI); vma2 automatically enables VM
    developer mode" (`:68`).
- **Root selection:** PR #13 `--root-dev system` writes `/chosen/root-matching` = AppleAPFSVolume with Role
  System, because the iSC and main containers swap between disk2 and disk3 from boot to boot
  (`prfiles/pr13_malum_pack.py:26,242`).

### 2.3 Boot image and stage 1

- `kernel_2712.img` is a Linux `ARM\x64` image header plus a stage-1 relocator (`malum_pack.py:307-557`) that:
  - copies the EL2 stub to `0x40080000`;
  - copies the trust cache to `PHYS_BASE` `0x42F04000`, below the kernelcache, because
    `phystokv(TC_PA) < segLOWEST` is asserted (guide `:59-60`);
  - copies the DT to `0x48200000`, boot_args to `0x48280000`, and the kernelcache to `0x43004000`;
  - queries the VideoCore mailbox for a framebuffer, cleans to PoC, and jumps to EL2.
- The image is about 78 MiB (guide `:131`).
- **Restore ramdisk as stage 1 (optional):** `--with-ramdisk` loads `ramdisk_gpt.raw` as the Pi firmware
  `initramfs` at `0x08000000` and relocates it to `0x48400000`. It sets `/chosen/boot-ramdmg-size`,
  `boot-ramdmg-extents` and `apfs-preboot-uuid` (`malum_pack.py:225-228,378-386`), and boots `rd=disk1s1 -s`
  (`:297-298`).
  - It is the 356 MiB APFS `141-12288-179.dmg`. Legacy `rd=md0` does only `hfs_mount` (guide `:62-64`).
  - PR #13 fixes a stage-1 bug: `puts` clobbered x2, so only about 320 bytes were copied
    (`prfiles/pr13_malum_pack.py:399`). The EL2 stub now also checks the APFS superblock Fletcher-64.
- **Earlier on-device layout** (maintainer's SD, guide Milestone 10/11, `:236,252-257`): a 256 GB SDXC with
  - p1 EFI 512 MiB;
  - p2 BaseSystem 3 GiB;
  - p3 OS, grown online to 160 GiB with `APFSContainerResize`;
  - p4 Cryptex 8 GiB;
  - p5 Data 67.2 GiB;
  - and Preboot/VM/Data created on device, with the volume group bound through selector 41.

---

## 3. Trust caches and AMFI

**Merge** (`malum:malum-xlate/malum_pack.py:147-179`; PR #13 version `prfiles/pr13_malum_pack.py:159-185`)

- Inputs are the vma2 trust caches: BaseSystem `022-22150-178`, Macintosh HD `141-12228-174`, SystemOS
  `141-12293-176`, AppOS `141-12233-179` (`fetch_macos27_rootfs.py` TARGETS).
- They are unwrapped from IM4P and their entries de-duplicated by CDHash.
- Each Apple entry keeps cdhash, hash_type and flags (bytes 0-21). **Byte 22, `constraint_category`, is zeroed**
  so that binaries on an unsealed Macintosh HD do not hit "AMFI: Launch Constraint Violation" while keeping
  platform trust (`:161-163`; guide `:250`; `#1/7714998750`).
- The entries are sorted and written as **one TCv2 module 0** behind the 8-byte external container header
  `{num_caches=1, offset=8}` (`:176-178`; guide `:61`). That gives 18,868 entries, 452 KiB (guide `:249`).
- PR #13 also merges TCv1 modules, with 22-byte entries; it says the OS image's trust cache is v1
  (`prfiles/pr13_malum_pack.py:159-174`).

**Why index ≥ 2 is skipped.** Malum states it but cites no XNU line: "XNU skips external module indices >= 2 as
engineering trustcaches" (`malum_pack.py:150`; guide `:249`; `#1/7714998750`). Their only XNU reference is
`kern_trustcache.c` for the container prefix (guide `:61`). Our tree confirms the mechanism:

- `load_static_trust_cache()` treats every module as `kTCTypeEngineering` except:
  - index 0, which is static (`xnu:bsd/kern/kern_trustcache.c:1247-1250`);
  - index 1, which is static only when `CONFIG_SECOND_STATIC_TRUST_CACHE` and `allowSecondStaticTC` are both set
    (`:1252-1257`).
- Engineering modules are skipped ("skipping engineering trust cache module") unless `allowEngineeringTC`
  (`:1259-1263`).
- `trust_cache_runtime_init()` sets that flag only with `PMAP_CS_INCLUDE_INTERNAL_CODE` or an internal iBoot
  (`:383-403`).

So "≥ 2" is exact only on a configuration with the second static cache. Otherwise index ≥ 1 is already
engineering.

**Their own binaries**

- `--extra-bins` parses thin or fat Mach-O and finds `LC_CODE_SIGNATURE`.
- It takes the first `CSMAGIC_CODEDIRECTORY` blob of each slice, SHA-256s it and truncates to 20 bytes.
- It adds `cdhash + {hash_type 2, flags 0, constraint 0, 0}` to module 0 (`malum_pack.py:104-145,164-169`).
  `--extra-cdhashes` takes raw hex (`:170-175`).
- `patch_boot12_tc.py` swaps two CDHashes in a packed image and re-sorts (`malum:malum-xlate/patch_boot12_tc.py:13-75`).
- The tools put in this way:
  - `apfs_grow` and `apfs_grow_xart` (the latter claims a private entitlement, honored as a platform binary,
    PR #14);
  - the universal `RavynV3DMetal.bundle`, whose arm64 and arm64e slices are both hashed (guide `:251`; PR #5).

**AMFI**

- AMFI stays on (README `:196`). The ledger records a run with "AMFI strictly enforcing"
  (`malum:docs/EXECUTION-LEDGER.md:47`).
- There are no AMFI boot-args (`malum_pack.py:290`).
- AMFI's work is weakened in two other places: the `cs_validate_page` taint patch (section 1.1), and launch
  constraints, which no longer apply because byte 22 is cleared.
- Developer mode comes from vma2 by itself (guide `:68`).

---

## 4. What they skip or stub so Apple's kexts start on BCM2712

Applied to the 26B131 vma2 kernelcache, which has no SPTM/TXM and no SEP or exclave (guide `:21`). Every patch
checks the original word first.

**corecrypto (kernel)**

- Three FIPS `__TEXT_EXEC` HMAC checks are NOPed (`malum_xlate.py:22-26,97-102`).
- "Actual AES/SHA/ECDSA self-tests still PASS" (guide `:46`).
- The maintainer calls the patch "a shortcut" he wants to replace by emulating inside the hashed range
  (`#2/7630099024`).
- Userland `cc_fips_test` → `/usr/bin/true` (PR #14).

**FairPlayIOKit**

- `start` → return 0 (`malum_xlate.py:27-28,104-107`), because of an unguarded FEAT_SHA3 `EOR3` (guide `:46`).
- Its dead text and data host the shim and all the drivers.

**AppleKeyStore / AppleVPKeyStore / xART**

The patches are in `patch_boot26_full.py` on main (`malum:malum-xlate/patch_boot26_full.py:296-344`), rewritten
and extended in PR #15 (`prfiles/pr15_inject_el1_shim.py:349-367`):

- `AppleKeyStore::secureRoot` → false: `late_init` would otherwise block while holding the workloop, which hangs
  every `IOServiceOpen`.
- `_avp_late_init` skips its unbounded wait for `AppleVirtualPlatformSealedRegisters`.
- The four `_xart_{seed,seed_storage,seed_status,locker}_call` use `waitForFunction=0`.
- `AppleVirtualPlatformXART::{initialize_key, load, save}` are skipped. On main this is `ret` at +4; PR #15 NOPs
  three BLs, because returning `kIOReturnUnsupported` panicked AppleVPKeyStore (`sks_xart_locker.c:76`).
  xART seeds live in RAM only and are derived with an all-zero key (PR #15 body).
- **`_hw_crypt` is replaced by AES-256-CBC through kernel corecrypto, keyed by a fixed UID string
  `"RavynOS-Pi5-BCM2712-AKS-UID-Key!"`** (`patch_boot26_full.py:68-144`; PR #15 `hw_crypt.S`). Keybag
  protection is therefore not device-unique (PR #15 body).
- The earlier Big Sur lineage (November 2026) had a different stub: a fake `AppleKeyStore` IOService to avoid 30 s
  `aks_open_connection` timeouts (`ARM64E...md:859`).

**AppleImage4**

- `__darwin_trap_ignition_get_blob` → ENOENT, because PID 1 otherwise sleeps forever waiting for an AVP/SEP
  ignition blob (`inject_el1_shim.py:249-250`; guide `:158-159`).
- PR #15 also skips `kmod_expert_finalize` in `AppleImage4::start` (`0xFFFFFE000844379C`). It waits forever for
  `IOAESAccelerator` under the expert lock; without the skip, IOKit never goes quiet and InterfaceNamer times out
  after 240 s.

**SEP**

- None in vma2.
- DT: `/chosen/sepfw-load-at-boot=0` and `protected-data-access=0`.
- `has-xart`, `force-sep-nonce` and `isc_size` are deleted (`malum_pack.py:207-214`).

**csr_bootstrap / SIP**

- See 2.2: PR #12 NOPs the zeroing store in `csr_bootstrap` and uses `0x1ff7`.
- PR #15 does not touch SIP. The "SIP (PR #12, #15)" in the brief applies only to #12.

**AppleARMGICv2**

- **The bug:** `initSharedInterface` and `initBankedInterface` call `writeReg32(val, base, offset, index)`
  without the base. The register offset therefore lands in `base` and the loop index in `offset`, which gives
  literal stores to `0x408`/`0x808` and `0x400`/`0x800` with a 1-byte stride. `mapGICMemory()` did store
  `gicdBase`/`giccBase` at `this+0xd0`/`+0xd8`. The maintainer verified this on 26B131 (`#2/7722963222`; guide
  `:97`, corrected in commit `1dbc2e6`).
- **The fix:** branch from +4 of each function into `ravyn_gicv2_init_dist` / `ravyn_gicv2_init_cpu`
  (`malum_el1_shim.c:701-740`; `inject_el1_shim.py:43-44,200-201`).
- Deferred IPIs, which panic "not supported": `cbnz` → NOP and `cancelDeferredIPI` → `ret`
  (`inject_el1_shim.py:237-239`).
- Three more hooks:
  - `pe_fiq_init` runs a GICv2 MMIO init (`malum_el1_shim.c:651-674`).
  - `sleh_fiq` IAR/EOIR go through MMIO (`:676-699`).
  - `sleh_irq` dispatches PPI 27 as an IRQ on non-secure GICv2 (`:742-811`).
- EL2 relays WFI/WFE as virtual IRQs (`malum_el2.c`; guide `:232`).

**Platform glue**

- GICv2m `MSI_TYPER` bit-31 check NOPed in `AppleVirtualPlatformPCIEMSIController`.
- `IOPCIDevice::extendedFindPCICapability` always walks the real capability list (`inject_el1_shim.py:240-243`;
  guide `:152-155`).
- `halt_all_cpus` → PSCI `SYSTEM_OFF`/`RESET` through EL2. PR #11 finds the function by its strings
  (`prfiles/pr15_inject_el1_shim.py:231-245`).

**Device-tree nodes removed or neutralised** (`malum_pack.py:250-265`)

- `pcie`, `aes`, `avp-ctrr`, `avp-rtc`, `avp-sealed-registers`, `gfx`, `pl061-buttons`, `pvpanic`,
  `iosurface-mapper`, `port-virtual-1`.
- `iosurface-mapper` matters most: its `reg` lands on real BCM2712 MMIO and stops GIC-400 interrupts on every
  core (`:251-253`; `#1/7724032202`).
- `pl031-rtc` is pointed at `SYS_TIMER`, because without an IORTC `bsd_init` stalls (guide `:129`).

**IMPDEF sysregs at EL1:** trapped to EL2 and answered with read 0 / write ignored (`malum_el2.c:287-299`).

**Sandbox: nothing is patched (not found).** It runs stock, which is why the GPU transport uses FIFOs: the
"WindowServer's sandbox refuses unix-socket connects (EPERM)" (`malum:malum-metal/malum_gpu_proto.h:17-21`).

**Apple's own USB stack (experimental, `--apple-usb`)** (`malum:docs/APPLE-USB-STACK.md`;
`malum-kext/apple_usb_patches.py:18-114`)

- It reuses `AppleVirtualPlatformPCIE` with a fake ECAM and redirected config accessors.
- It hooks `IODMACommand` for **real cache maintenance**. On this kernel `flush_dcache` and the
  `performOperation` incoherent ops are a bare `dsb` (README `:66-74`).
- It widens `dmb ish` to the full system around the ring and doorbell writes.

---

## 5. Display path

**`IOMobileFramebufferLegacy`** (`malum:malum-kext/iomfb_pi5.cpp`; contract in `iomfb_pi5.hpp:1-9`)

- **The class.** A runtime `OSMetaClass` "MalumHDMIFramebuffer", subclass of `IOMobileFramebufferLegacy`,
  registered under FairPlayIOKit's identity through `preModLoad("com.apple.driver.FairPlayIOKit")`
  (`:1081-1086`).
- **The vtable.** A clone of `IOMobileFramebufferLegacy`'s, with slots overridden to mirror
  `AppleParavirtDisplay` (`:1088-1129`):
  - `start`, display width, height and size;
  - `start_hardware` sets the power and hardware-up words (`:649-654`);
  - `stop_hardware_gated`;
  - `swap_begin_gated` drains the swap queue and programs each swap; the vsync wait happens inside
    (`:761-783`);
  - `verify_swap`; `do_power_state_change_gated`; `set_notify_tag_mask_gated`;
  - `do_swap_info_notify`, `notify_swap_done`;
  - `are_timings_enabled` → false;
  - swap/surface layer map → success;
  - `get_protection_options` → 0;
  - `set_digital_out_mode`, which accepts only its one colour/timing pair (`:659-668`);
  - supported-frame-info, factory portal and exec-factory-configs → unsupported.
- **Construction.** It is built by hand: `kpi_IOMobileFramebufferLegacy_ctor`, then the vptr is installed, then
  `init`. Name and `IOName` `display0` are set, and the object is attached to the display provider
  (`:1131-1150`).
- **Properties** (`publish_attributes`, `:890-1038`):
  - `IOMFBUUID` derived from the EDID; `external` = true; `primary` = 0.
  - `DisplayAttributes`, holding `ProductAttributes` (ManufacturerID, ProductID, SerialNumber, ProductName,
    Week/YearOfManufacture), `SupportsPQEOTF`, `Chromaticity`, `DefaultColorSpaceIsSRGB`, `DefaultWhitePoint`,
    `SupportsStandby`, `ContinuousFrequencySupport`, Max H/V image size, native pixels and
    `PreciseAspectRatio`.
  - `Transport`.
  - `TimingElements`/`ColorElements`, built through `IOAVFamily` when it loads.
  - `IOMFBMaxSrcPixels` (4096×4096), `IOMFBScalingLimits`, `CursorPlane` = 1, `IODisplayEDID`.
  - `DisplayWidth`/`Height` and `DPTimingModeId` on mode set.
- **Scanout.** A CPU copy: layer 0, WindowServer's composited frame, is copied into the VideoCore HDMI scanout
  buffer, and layer 1 (the cursor) is blended on top once per vsync. The buffer is double-buffered through the
  mailbox virtual offset (`iomfb_pi5.hpp:2-9,20-34`).
- **Device tree.** A `/arm-io/disp0` node (`device_type display-subsystem`) is added so the framework counts one
  display (`malum_pack.py:267-276`).
- **Boot-args:** `malum_iomfb_blank`, `malum_iomfb_linear` (`:1096-1100`).

**Metal plug-in and `malum_gpud`**

- **The split.** The arm64e WindowServer Metal plug-in (`malum-metal/MalumV3DMetal.m`, a `_MTLDevice` subclass)
  sends render commands to the arm64 daemon `malum-metal/rwa/malum_gpud.c`. That daemon links the MIT HakiOS
  Metal-over-Gallium AIR library as ported to Mesa by DarwinTV, and runs Gallium `v3d` over `libdrm-xnu`
  (`malum-metal/README.md:16-23`).
- **The transport** (`malum-metal/malum_gpu_proto.h:17-38`):
  - Two FIFOs, `/private/tmp/malum-gpu.req` and `.rep`, plus a shared frame file `/private/tmp/malum-gpu.fb`
    with a 16 KiB stride and 2304 rows.
  - FIFOs, because the sandbox treats them as files.
  - Messages: `HELLO` (feature mask; resets the daemon's state), `PASS`, `TEX`, `DRAW`, `PRESENT`, `REPLY`,
    `TEX_RELEASE`.
  - `PRESENT` returns the damage rectangle in MG_FB, and the plug-in copies it back into the drawable. This is
    a copy path, not zero-copy.
- **Scope and status:**
  - Only WindowServer uses it. Other processes get `nil` from `MTLCreateSystemDefaultDevice` and fall back to
    the CPU renderers, unless `MALUM_METAL_APP=1` (`#1/7745800928`).
  - The current fixes are on `wip/gpu-desktop` (`#1/7745325448`).
  - The first glass-shader compile takes about 150 s on a cold Mesa cache.
  - geerlingguy reports a white screen and a cursor panic on that branch (`#1/7746371271`, `#1/7747021998`).
- **The README's own status:** glass/blur materials misdraw, RGBA16F textures can come out invisible, and the
  path is not complete (`malum:README.md:39-58`).

---

## 6. Their storage, USB and Ethernet drivers

**Not kexts.** All the drivers, plus GPU, display, RTC, fan and Wi-Fi, form **one freestanding ELF**:

- Built with `clang++ --target=aarch64-none-elf -std=c++20 -ffreestanding -fno-rtti -fno-exceptions
  -mgeneral-regs-only -fno-pic` (`malum:malum-kext/build_malum_kext.py:99-121`).
- Linked by `ld.lld` at **fixed VAs inside FairPlayIOKit's dead space**: RX at `0xfffffe0008d88000` (max
  444 KiB) and RW at `0xfffffe000ad1e000` (max 24 KiB) (`:5-10,23-27,127-157`).
- **Patched straight into the kernelcache image** (`:211-234`).
- **Entry point:** a single `BL` in `bsd_init`, which replaces the call to `_IOFindBSDRoot` and is gated by the
  boot-arg `ravyn_pi5=1` (`:9-10,28-29`; `malum_pi5_entry.cpp:55-98`).
- **KPIs** (`gen_vma2_kpi.py:1-8,20-108`, with PR #10 decoding chained-fixup vtables):
  - bound by **absolute address** through linker `PROVIDE()`;
  - those addresses come from that particular kernelcache's symbol table;
  - vtable slot indices come from the same kernelcache.
- **Objects:**
  - IOKit objects get **runtime-cloned Apple vtables with slots overwritten by index**
    (`vma2_kpi.hpp:560-599`; for example `sdhci_bcm2712.cpp:1267-1288`, `nvme_bcm2712.cpp:757-758`,
    `xhci_rp1.cpp:354-355`).
  - Metaclasses are registered as FairPlayIOKit's.
  - There is no Mach-O, no Info.plist and no IOKitPersonalities; services are constructed and attached by hand.
- **Size:**
  - 10 drivers: RX 104,216 B and RW 3,961 B (`malum:docs/EXECUTION-LEDGER.md:33`).
  - Today: 15 sources (`build_malum_kext.py:31-47`), about 14.3 k lines of `.cpp`/`.hpp`.

| Driver | File, lines | Base class / KPI | Note |
|---|---|---|---|
| SDHCI SDR104 ADMA2 | `sdhci_bcm2712.cpp` 1,330 | cloned `IOBlockStorageDevice` | the root disk |
| NVMe on PCIe1 | `nvme_bcm2712.cpp` 826 (+ PR #8 `pcie_bcm2712.cpp` 238) | cloned `IOService` + `IOBlockStorageDevice` | its own NVMe, not `IONVMeFamily`; PR #8 adds the BCM2712 RC bring-up from Linux `pcie-brcmstb.c` "as reference" and `-mstrict-align`; PR #7 drops the `IOMediaIcon` string |
| RP1 xHCI + HID | `xhci_rp1.cpp` 1,435, `usb_storage_rp1.cpp` 495, `usb_protocol.hpp` | cloned `IOService`, `IOHIDDevice`, `IOBlockStorageDevice` | enumerates at boot only; PR #4: hubs through CONFIGURE_ENDPOINT, STALL recovery, `HIDDefaultBehavior` |
| RP1 GEM Ethernet | `eth_rp1_macb.cpp` 1,141 | **BSD `ifnet_*` KPI** (`ifnet_allocate/attach/input_extended`, `:1072-1099`) | the most portable piece; PR #6: PHY reset on GPIO32, firmware MAC |
| Wi-Fi CYW43455 | `sdio_bcm2712.cpp` 691, `wifi_bcm43455.cpp` 1,770 | ifnet + user client | firmware, NVRAM and CLM staged from user space; constants taken from Linux brcmfmac headers (`:29,96,107`) |

**Licence**

- MIT (`malum:LICENSE`).
- Comments and PRs say Linux DT and driver code (GPL-2.0) were used only as register references, with nothing
  copied (PR #6, PR #8; `sdio_bcm2712.cpp:22,84,95`).
- Mesa headers under MIT (`THIRD_PARTY_NOTICES.md` §6).

**Could another XNU load them at the macOS kext ABI?** Not as built. My assessment:

- Their ties to 26B131 are many: absolute KPI addresses, vtable slot numbers, field offsets inside Apple objects
  (`iomfb_pi5.cpp:20-48`), and a hook into `bsd_init`.
- The kernel they target is `xnu-13432.41.4` (guide `:143`). Ours is `xnu-12377.121.6`, so even the slot numbers
  would differ.
- **The hardware logic is freestanding and portable.** Reusing it means:
  - rewrapping it as real `IOService` subclasses with personalities;
  - building against our KPIs;
  - adding the DMA cache maintenance they already do by hand.
- The Ethernet and Wi-Fi `ifnet` layer, the register sequences, the RP1/PCIe inbound-DMA setup
  (`malum_platform.hpp`, ADR-003, ledger `:101-104`) and the mailbox code are the easiest parts to lift.

---

## Assessment for the pivot (my reading, not Malum's claims)

1. **Hook placement.** Malum's userland PAC answer is "trap on first use, rewrite the shared physical page, ignore
   the taint". It works, but:
   - it modifies page-cache pages, so userland FIPS integrity breaks;
   - its scan is blind to data-in-code;
   - its live rewrites are not CMODX-safe;
   - it costs a trap per LDRAA execution.

   With our own XNU source we can do what their *Big Sur* design did and measured: rewrite in `vm_fault` after
   `cs_validate_page`, on a private copy or before the first PTE, and make `cs_validate_range` aware of it. This
   avoids both the taint patch and the FIPS breakage, because of the exclusion or promotion of corecrypto.
2. **Minimum instruction set** for 27.2.1 userland on the A76, as Malum found it:
   - rewrite PAC, ECV `CNTVCTSS`, SB, DIT/TCO;
   - emulate LDRAA/LDRAB with PAC stripping, LRCPC2 `LDAPUR`/`STLUR`, FJCVTZS, and SHA3 `EOR3`/`BCAX`/`RAX1`/`XAR`.

   SHA3 appears in SecurityAgent, apsd, MobileAsset and the FairPlayIOKit kext.
3. **Trust cache.** Merge everything into module 0, zero `constraint_category`, and add our CDHashes. Our own
   `kern_trustcache.c:1229-1263` explains why.
4. **APFS root.** Block-copy the OS container (decmpfs-safe); add Data, Preboot and VM; group System and Data;
   `ditto` the cryptexes into `Preboot/Cryptexes/{OS,App}`; add a 2 GiB iSC container. Then defeat the seal,
   root hash and SIP in the kernel. In our XNU that would be source changes, not binary patches.
5. **Apple kexts outside Apple hardware.** The AKS, xART and AppleImage4 waits are what hang a SEP-less, AES-less
   board. They need either skips or a software `IOAESAccelerator` (PR #15 lists this as the follow-up). Their
   fixed-UID keybag means no device-unique protection.
