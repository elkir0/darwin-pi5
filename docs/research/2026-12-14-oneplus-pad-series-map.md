# The OnePlus Pad 2 Pro port's kernel series mapped onto our open walls (2026-12-14)

Read-only mapping of `yzddmr6/onepluspad-2pro-macos` at commit `5c7882b` (v0.10.1, 2026-12-14),
checked out at `third_party/refs/yzddmr6_onepluspad-2pro-macos-5c7882b/`, onto the walls of the
`macos-27` branch. Every path below is relative to that checkout; a patch's `#` is its position in
`kernel/patches/xnu-12377.121.6/series`. Nothing was built, run or fetched; what works there is
the project's own word in `README.en.md` and `CHANGELOG.en.md`, not something measured here. The
older pinned checkout at `third_party/refs/yzddmr6_onepluspad-2pro-macos/` (`f0fa2ca`) is cited
only where a file exists there alone. This note is read against [the first-kernel note](2026-12-13-macos-27-first-kernel.md)
(sections J4 onwards, L8, L9), [the open questions](../open-questions.md) (Q120 to Q143),
[the patch plan](../patches.md), [the security debt](../security-debt.md), [ADR 0019](../decisions/0019-permissive-development-profile.md)
and [ADR 0022](../decisions/0022-macos-27-on-xnu-12377-on-a-branch.md), and the earlier survey
[of 2026-12-07](2026-12-07-oneplus-pad-2pro-macos.md).

Licences, from `LICENSE`, `NOTICE` and the SPDX headers: the project's own code (tools, boot glue,
`image/`, drivers, `local/` patches it first authored) is BSD-2-Clause-Patent; every patch derived
from XNU — the whole `kernel/patches/xnu-12377.121.6/` series, `droidvm/`, `veil/`, `sm8750/` and
`local/` alike — is APSL-2.0; the IONetworkingFamily headers kept byte-for-byte under
`drivers/common/network/include/` are APSL-1.1 (`NOTICE`); Linux-derived tables linked into their
kernel collection are GPL-2.0-only (read only, never copied). darwin-pi5 adopts code only with an
`Upstream:` line naming project, commit and licence, as patch 0059 does for ios-sweet.

## Summary

The project runs macOS 27.3 (26C5035r) natively to the desktop on a OnePlus Pad 2 Pro
(Snapdragon 8 Elite, SM8750): `xnu-12377.121.6` — the same tag we rebased onto — plus a
146-entry patch series, Apple's own kexts relinked with their native drivers into a new kernel
collection, and Apple's sealed system volume as the root (`README.en.md`, `docs/ARCHITECTURE.en.md`,
`kernel/README.en.md`, `kernel/config/desktop-kc-keep.txt`, `image/system_disk.py`).

Findings that matter most to us:

1. **It starts Apple's Sandbox, AMFI, Image4 and Quarantine kexts on a non-Apple board**
   (`kernel/config/desktop-kc-keep.txt`). That is exactly the set our relaxations stand in for
   (patch 0131, patch 0115, the AMFI row of 0106, ADR 0017). The bring-up is mapped in series
   entries #31, #32, #33, #40, #43 and #110, in the keep-list, in the trust-cache tooling
   (`image/apple_trust.py`, `image/trust_gate.py`) and in the GOT-slot rebind of
   `tools/build-support/collection.py:59-75`.
2. **Q141 has a driver-level answer**: a built-in Ethernet-class interface with a MAC — even with
   no radio behind it — is what `IOTimeSyncClockManager` takes its clock ID from
   (`drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp:14-25`, the null-Ethernet pattern of
   `drivers/soc/wifi/Sm8750Wifi/UPSTREAM:269-273`).
3. **Their kernel is 4 KiB pages with a 47-bit user VA; ours is 16 KiB pages with 39 bits**
   (`docs/ARCHITECTURE.en.md`, `sm8750/k27/0075`, `droidvm/0010`, `local/vm-align-64-bit-…`). Many
   entries (native 4K code signing, T0SZ 17, VA width) are n/a for that reason alone; patch 0124
   already gives our processes all 39 bits our pmaps cover.
4. **`k27_compat.c` (series #26, #27, #109) is the fuller sibling of our patch 0129**: the KPIs
   macOS 27's kexts bind that `xnu-12377` does not define.
5. **The owner boot manifest (series #32) is how Image4 starts without Apple's boot chain** — the
   direct answer to our security-debt row "AppleImage4's start not called … previous splat
   manifest hash".
6. Their cores have PAC; ours has none, so their JOP/PAC-key entries (#9, #45, #100, #101) map to
   our 0083/0084/0099/0127 instead, not to a port.

## How the project differs from darwin-pi5

- **PAC.** The SM8750 cores have pointer authentication; their key handling (user JOP keys #9,
  A-keys-off per thread #45, all four keys off #100, plugin hosts #101) assumes keys exist. The
  A76 has none: our analogue is the arm64 label of patch 0083, the EL0 fallback of 0084/0099, and
  the unsigned slide of 0127. Files: `droidvm/0009-…`, `droidvm/0045-…`, `droidvm/pr2-nojop-…`,
  `local/exec-let-plugin-hosts-…`, `local/vm-share-authenticated-cache-mappings-…`.
- **Pages and VA.** Their kernel runs 4 KiB pages at EL1 with a 47-bit user VA (`docs/ARCHITECTURE.en.md`
  "EL1, 4 KiB pages"; `sm8750/k27/0075`; `droidvm/0010-…`; the 16 KiB
  alignment hooks of `local/vm-align-64-bit-user-VA-placements-…` exist only because their
  page size is 4 KiB while arm64e binaries assume 16 KiB). Ours is 16 KiB (`__ARM_16K_PG__`, patch
  0015) with 39-bit user VA (patch 0124; a first 47-bit form panicked, `m27-b6`). So their native
  4K code-signing entries (#17, #66, #69) and their page-shift binding (#37) are read as
  contrasts: on our kernel the page shift is 14, and 27's AMFI would read it through the same GOT
  slot with a different value.
- **Security kexts.** They keep and start `com.apple.security.sandbox`,
  `com.apple.driver.AppleMobileFileIntegrity`, `com.apple.security.AppleImage4`,
  `com.apple.security.quarantine` and `com.apple.AppleSystemPolicy`
  (`kernel/config/desktop-kc-keep.txt`), with trust caches bundled from the pinned IPSW
  (`image/apple_trust.py`) and a trust cache built from the final image's Mach-O inventory
  (`image/trust_gate.py`, `image/macho_inventory.c`), and they removed their own permissive
  Sandbox workarounds once the 27 kext ran (#40). We load none of them: our stand-ins are patches
  0048, 0101, 0115, 0131 and the ADR 0019 rows of 0106 (`docs/security-debt.md`).
- **Kernel collection.** They relink Apple's kexts plus their native drivers into a new fileset with
  an in-tree linker (`tools/build-support/kc/`, `tools/build-support/collection.py`), a keep-list
  (`kernel/config/desktop-kc-keep.txt`), and one GOT-slot rebind so Sandbox answers
  `kern.hv_vmm_present=1` only for itself (`collection.py:35-75` + series #110). We prelink a
  closure of Apple's kexts with `tools/prelink` and place our own `kexts/DtvGraphics` after it
  (ADR 0020, `kexts/README.md`).
- **Boot path.** Stock XBL/ABL untouched with Gunyah left at EL2; Stage 0, board UEFI, the
  `UniXNU.efi` menu, then DarwinBoot reads one bundle (kernel collection, device tree, Data seed,
  trust cache) from the ESP and jumps to EL1 (`boot/darwin/DarwinLoader.c`,
  `docs/ARCHITECTURE.en.md`); the ADT is synthesized as a `Mac17,11` identity
  (`boards/erhai/board.toml`). Ours is our own loader and payload over TFTP or the card, with the
  ADT written by `tools/adt` (`docs/boot-flow.md`).
- **Board and machine.** SM8750 under Gunyah (VM build) or bare metal with the hypervisor present,
  its own PMIC/RPMh power management and an Adreno 830 GPU driven by the `Sm8750Gpu` kext, Mesa
  Turnip and NativeMetal in userland (`drivers/soc/gpu/`, `userland/turnip/`, `userland/metal/`).
  We are BCM2712 under QEMU `virt` (GICv2, PL011, RAM-disk root `bsd/dev/dtv_disk*.c`), no PCIe
  host, no network, and the V3D 7.1 GPU through `kexts/DtvGraphics` and Mesa (`kexts/README.md`).

## The kernel series, entry by entry

All 146 entries of `kernel/patches/xnu-12377.121.6/series`, in series order, grouped by
directory in order of first appearance (droidvm, veil, sm8750, local). Every patch file is
APSL-2.0; the `droidvm/`, `veil/` and `sm8750/` imports keep their `Origin:` lines and upstream
authorship (`kernel/README.en.md`). Verdicts: **adopt** (take as is, with attribution), **adapt**
(the idea applies with changes for darwin-pi5), **reference** (read for understanding only),
**n/a** (does not apply, why given).

### `droidvm/` (Droid-VM/macOS-DroidVM imports; series #1–48 and #100)

| # | patch | what it does | verdict | bears on | why |
|---|---|---|---|---|---|
| 1 | `droidvm/0001-their-21-patches.patch` | base of their series: BCM2837/VM build fixes across config, `start.s`, pmap, rtclock; enables the `jetsam`/`memorystatus` VM options | reference | 0008–0015, Q130 | our build base is our own 0001–0015; whether our variant's config enables jetsam is not determined here |
| 2 | `droidvm/0002-merge-our-port-diff-on-top-of-their-21-patches.patch` | merges their port diff on top of the 21 patches | n/a | — | merge scaffolding of their series, no XNU change of its own |
| 3 | `droidvm/0003-macOS-target-fixes-use-KDK-headers-instead-of-stubs.patch` | macOS-target build fixes; uses KDK headers instead of stubs | reference | 0002, `scripts/xnu/deps.sh` | we build without a KDK with stand-in headers; their list shows which KDK headers the macOS target needs |
| 4 | `droidvm/0004-drop-duplicate-ml_device_is_prod_fused.patch` | drops a duplicate `ml_device_is_prod_fused` | adapt | 0012 | the same collision: our rebase adds the symbol in 0012's change |
| 5 | `droidvm/0005-dedupe-BCM2837-machine-flags.patch` | dedupes BCM2837 machine flags in makedefs | reference | 0015 | their board config; ours is BCM2712 in our 0015 |
| 6 | `droidvm/0006-bring-up-diagnostics-kalloc-empty-view-guard-macOS-t.patch` | bring-up diagnostics, kalloc empty-view guard, macOS target fixes | reference | 0105, 0128 | diagnostics of the same kind as our `dtvtrace`/panic backtrace |
| 7 | `droidvm/0007-macOS-target-build-ext_resolver-config-KC-segment-ad.patch` | macOS target build: `config_ext_resolver`, KC segment addresses, arm64e PAC defines, 4 KiB contiguous-hint and CTRR fallbacks | adapt | 0104 | the `config_ext_resolver` part is the option our 0104 adds (opendirectoryd died of SIGSYS without it); the PAC and 4 KiB parts are n/a |
| 8 | `droidvm/0008-owner-chain-scratch-page-before-the-mounts-default-D.patch` | owner chain: scratch page before the mounts, Data volume UUID, Data seed lookup, `rootauth=0` boot-arg | reference | 0043, Q70 (closed), ADR 0019 | the Data/root chain parallels our root work; `rootauth=0` is a relaxation we would have to table under ADR 0019, not port blind |
| 9 | `droidvm/0009-user-JOP-keys-default-jop-pid-1-shared-region-pager-.patch` | user JOP keys: default JOP pid 1, shared-region pager signs with the process key, no keys-off for 3P plugins | n/a | 0083, 0084, 0127 | their cores have PAC; ours has none, so key handling is our 0083/0084/0127 instead |
| 10 | `droidvm/0010-user-VA-width-hardware-T0SZ-17-from-the-first-instru.patch` | user VA width: hardware T0SZ 17 (47-bit) from the first instruction through a one-entry L0 shim; pmap geometry stays 39-bit | reference | 0124 | shows the 47-bit mechanics; our pmaps are 39-bit and 0124 gives processes all of it |
| 11 | `droidvm/0011-no-kqworkloop-limits-launchd-sets-3-10-daemons-need-.patch` | no kqworkloop limits — launchd sets 3/10 and daemons need more | adapt | Q137 | cheap and safe; a candidate if one of our daemons hits a kqworkloop limit (not yet observed) |
| 12 | `droidvm/0012-native_pmap_user_mappings-user-mappings-of-a-managed.patch` | `native_pmap_user_mappings`: user mappings of a managed page, for DroidVMGpu's BO release | n/a | — | their GPU driver's need |
| 13 | `droidvm/0013-shared-region-pager-release-the-source-page-before-g.patch` | shared-region pager releases the source page before gathering the rest of its 16 KiB slide page (deadlock fix) | adapt | 0125, 0127 | same pager and 16 KiB slide pages on our kernel; an exec-heavy boot could deadlock the same way |
| 14 | `droidvm/0014-bring-up-diagnostics-stderr-log-sc-trace-sample-pid-.patch` | bring-up diagnostics: stderr-log, sc-trace, sample-pid, crash-log registers, port breadcrumbs | reference | 0105, 0128 | same diagnostic family as ours |
| 15 | `droidvm/0015-union-lookup-stop-when-the-covered-path-leads-back-i.patch` | union lookup stops when the covered path leads back into the union; IOWorkLoop treats unresolved virtual-member casts as non-passive | adapt | ADR 0020 | the IOWorkLoop half is generic — without it "no IOInterruptEventSource ever ran" on their build, and a kext of ours with an interrupt source could hit it; we mount no union |
| 16 | `droidvm/0016-bring-up-diagnostics-reboot-logs-its-caller-exec-log.patch` | reboot() logs its caller; `exec-log=2` logs every image activation | reference | 0056, 0073 | diagnostics |
| 17 | `droidvm/0017-native-4K-code-signing-a-4K-page-wholly-past-codeLim.patch` | native 4K code signing: a 4K page wholly past codeLimit in the last 16K block validated NX; crash-log reads 39-bit user addresses | n/a | Q120 | their kernel is 4 KiB pages, ours validates whole 16 KiB pages; their symptom (loginwindow dying with `KERN_CODESIGN_ERROR`) is the same class as our Q120 |
| 18 | `droidvm/0018-virt_set_external_method_hook-a-driver-may-rewrite-a.patch` | `virt_set_external_method_hook`: a driver rewrites an external method's inband input (their display converts 27's 1760-byte IOMFB swap record to the 1416 bytes of the 26.5 family); `mach_absolute_time` from 0 on the BCM2837 board; `virt_log_user_backtrace` | adapt | ADR 0018, ADR 0020, `kexts/DtvGraphics` | the hook is generic IOKit and the clean way to bridge a family's record size; we read 27.2.1's slots directly today; their timebase note is board-specific |
| 19 | `droidvm/0019-bring-up-profiling-pc-sample-seconds-reports-every-p.patch` | pc-sample profiling: timer idle/user/kernel split, busiest tasks and kernel pcs, waitq and lock diagnostics | reference | 0060 (`dtvsample`) | diagnostics |
| 20 | `droidvm/0020-idle-end-every-idle-path-in-WFI-on-the-virtual-machi.patch` | idle ends every path in WFI on the VM (Gunyah traps WFI, runs WFE) | n/a | — | hypervisor-specific |
| 21 | `droidvm/0021-AMP-on-the-virtual-board-two-clusters-and-the-sched_.patch` | AMP on the virtual board: two clusters, `cluster-type` from the ADT, sched_amp | n/a | 0081 | their vCPU topology; our four cores are one cluster |
| 22 | `droidvm/0022-exec-env-NAME-VAR-VALUE-VAR-VALUE.-appends-each-VAR-.patch` | `exec-env=NAME:VAR=VALUE,...` appends variables to a named executable's environment at exec | adapt | Q137, L9 WindowServer walls | their verified example sets malloc env for WindowServer, whose launchd job lives on the read-only volume — our case too |
| 23 | `droidvm/0023-union-hide-lower-the-mount-over-the-root-volume-s-ro.patch` | union-hide-lower: the mount over the root reports MNT_ROOTFS (fseventsd never finished without it) | reference | Q70 | already read in our note of 2026-12-07; we mount no union over the root |
| 24 | `droidvm/0024-union-mounts-a-name-missing-from-a-read-only-union-l.patch` | union mounts: a name missing from a read-only union layer is looked up in the covered layer for a create too | n/a | — | no union mounts for us |
| 25 | `droidvm/0025-k27-base-snapshot-of-xnu-m-s-uncommitted-work-2026-1.patch` | k27 base: snapshot of xnu-m's uncommitted work (2026-10-30) | reference | — | their base snapshot |
| 26 | `droidvm/0026-k27-KPIs-the-macOS-27-kexts-bind-to-k27_compat.c.patch` | `k27_compat.c` (new, 189 lines): the KPIs macOS 27's kexts bind that `xnu-12377` lacks | adapt | 0129 | the fuller sibling of our 0129 stand-ins (cdhash-with-length, platform functions, sysctlbyname) |
| 27 | `droidvm/0027-k27-IOService-CallPlatformFunction-27-s-iig-method-r.patch` | `IOService::CallPlatformFunction` for 27's iig method, referenced by AppleARMPlatform | adapt | 0129 | the same name our 0129 stands in for |
| 28 | `droidvm/0028-k27-diagnostics-panic-spin-1-spins-after-a-panic-ins.patch` | `panic-spin=1` spins after a panic instead of restarting the VM | reference | 0128 | diagnostics |
| 29 | `droidvm/0029-k27-diagnostics-stall-dump-SECONDS-prints-blocked-ke.patch` | `stall-dump=SECONDS` prints blocked kernel threads' backtraces before launchd | reference | 0128, Q138 | diagnostics |
| 30 | `droidvm/0030-k27-diagnostics-stall-panic-SECONDS-panics-from-the-.patch` | `stall-panic=SECONDS` panics from the timer with every core's PC | reference | Q138 | diagnostics; our Q138 was found through 0128's backtrace |
| 31 | `droidvm/0031-k27-TrustCacheInterface_t-gains-queryWithLength-macO.patch` | `TrustCacheInterface_t` gains `queryWithLength` (AMFI interface v5); the 8-byte shift moves OSEntitlements/MTE after it | adapt | 0106, 0129, security-debt AMFI row | required before real AMFI from 27's collection can register; their PAC panic shows the cost of a wrong layout |
| 32 | `droidvm/0032-k27-the-owner-boot-manifest-replaces-the-all-zero-bo.patch` | the owner boot manifest replaces the all-zero boot-manifest-hash placeholder (27's Image4 needs one at start) | adapt | 0106, 0129, security-debt AppleImage4 row, Q110 | the direct answer to our "previous splat manifest hash ENODEV" wall |
| 33 | `droidvm/0033-k27-mpo_vnode_check_lookup_preflight-gains-macOS-27-.patch` | `mpo_vnode_check_lookup_preflight` gains macOS 27's int flags argument (PAC discriminator); pass 0 | adapt | 0048, 0101 | needed for 27's Sandbox hook signature; our stand-in policies do not call it yet |
| 34 | `droidvm/0034-iokit-log-print-each-distinct-external-method-call-c.patch` | iokit-log: print each distinct external method call (class, selector, result) of named processes | reference | 0107 | same as our selector logging |
| 35 | `droidvm/0035-k27-deny-exec-exec-of-the-listed-paths-fails-with-EP.patch` | `k27-deny-exec`: exec of listed paths fails EPERM (default `/usr/libexec/mobileactivationd`) | reference | Q137, Q123 | a deny-list is a relaxation; we disable jobs in launchd's disabled.plist in the image recipe instead |
| 36 | `droidvm/0036-k27-diagnostics-sample-name-takes-a-comma-list-the-f.patch` | sample-name takes a comma list; resource waits log the IOResources state | reference | 0109 | diagnostics |
| 37 | `droidvm/0037-k27-k27_amfi_page_shift-31-what-macOS-27-s-AMFI-read.patch` | `k27_amfi_page_shift` (31) bound through one GOT slot to what 27's AMFI reads as PAGE_SHIFT_CONST, so CoreEntitlements' stack-page check cannot trip | adapt | 0129, Q120 | the binding mechanism matters for us with the other page shift: ours is 14 (16 KiB pages), theirs 12 |
| 38 | `droidvm/0038-k27-real-firmlinks-for-the-root-s-writable-entries-a.patch` | real firmlinks for the root's writable entries; MNT_UNION hidden on the root-over-root mount so Sandbox's union-mounted-filesystem denials go | reference | 0104, ADR 0019 sandbox rows | firmlinks exist in `xnu-12377`, but we have a single root; the Sandbox part applies only with the real kext |
| 39 | `droidvm/0039-k27-the-Data-volume-at-System-Volumes-Data-with-macO.patch` | Data volume at `/System/Volumes/Data` with macOS's layout and firmlinks; dirhelper puts temp items only for paths on `/` or the Data volume | reference | Q140 | their note explains why the Data layout matters to dirhelper/confstr — the path our Q140 sits on |
| 40 | `droidvm/0040-k27-the-26.5-Sandbox-bring-up-workarounds-go-the-27-.patch` | the 26.5 Sandbox bring-up workarounds (`mac-sandbox-permissive`, `mac-sandbox-skip-exec`) are removed; the 27 Sandbox kext runs with 27's profiles natively | adapt | 0048, 0131, ADR 0019, Q142 | the model for raising our sandbox relaxations: no permissive MAC filter, the real kext's checks stand |
| 41 | `droidvm/0041-k27-a-realtime-computation-past-the-maximum-is-held-to-it.patch` | a realtime computation past the maximum is held to it, not refused (coreaudiod at 19.2 MHz vs 24 MHz) | reference | Q137 | board timebase differs (ours 54 MHz, Q29 closed); the thread-policy wall could still appear |
| 42 | `droidvm/0042-k27-a-24-MHz-timebase-for-userspace-over-the-host-s-.patch` | 24 MHz timebase for userspace over the host's 19.2 MHz counter (scaled reads, 125/3) | n/a | Q29 (closed) | their host clock is 19.2 MHz; our CNTFRQ is a real 54 MHz, no scaling needed |
| 43 | `droidvm/0043-k27-macOS-27.2-s-Sandbox-ends-a-rename-swap-mpo_vnod.patch` | macOS 27.2's Sandbox ends a rename swap: `mpo_vnode_notify_end_rename_swap` in the slot this kernel had as `mpo_reserved16` | adapt | 0048, 0131 | without it the first `RENAME_SWAP` returns to userspace with two rw locks held; needed if the real 27 Sandbox loads |
| 44 | `droidvm/0044-k27-the-OS-and-SystemOS-volume-UUIDs-come-from-the-b.patch` | OS and SystemOS volume UUIDs read from boot (mounted root's `f_uuid`, `/chosen/owner-systemos-uuid`) instead of constants | adapt | Q113 row (machine identifier), 0129 | the pattern for reading volume identity from boot rather than hardcoding it |
| 45 | `droidvm/0045-k27-arm64-not-arm64e-processes-run-with-the-A-keys-o.patch` | arm64 (not arm64e) processes run with the A keys off per thread | n/a | 0083 | PAC keys; our analogue is the arm64 label of 0083 |
| 46 | `droidvm/0046-k27-the-GPU-carveout-ends-at-256-GiB-room-for-Chromi.patch` | GPU carveout ends at 256 GiB, room for Chromium's pools in the 512 GiB user VA | n/a | 0124 | Adreno and their 47-bit VA |
| 47 | `droidvm/0048-k27-mmu_kvtop_wpreflight-synchronizes-PAR_EL1-with-a.patch` | `mmu_kvtop_wpreflight` synchronizes PAR_EL1 with an ISB (a stale fault sent `bcopy_phys` to a copy window) | reference | — | generic arm64 correctness fix in code our tree shares; no wall of ours observed |
| 48 | `droidvm/0049-k27-macOS-s-syscalls-the-iOS-based-config-left-out-s.patch` | macOS syscalls the iOS-based config left out: sendfile, System V IPC, searchfs, file leases | adapt | 0104 | compare with our 0104's list; sendfile and SysV IPC may be behind some daemon exits (Q137) |
| 100 | `droidvm/pr2-nojop-all-pac-keys-off.patch` | arm64 (not arm64e) processes run with all four PAC keys off | n/a | 0083, 0084 | PAC keys again |

### `veil/` (lenzhang/veil imports; series #49–51)

| # | patch | what it does | verdict | bears on | why |
|---|---|---|---|---|---|
| 49 | `veil/0050-vm-guest-tlb.patch` | VM-guest TLB safety: 16-bit ASIDs, non-global shared-region mappings (Gunyah flushes no other vCPU's TLB) | n/a | — | `XNU_VM_GUEST` under Gunyah; we run bare metal / QEMU without it |
| 50 | `veil/0051-vm-guest-poweroff-unmount-bootstrap-tables.patch` | VM guest: PSCI power-off at halt, dead union parents at the final unmount, bootstrap tables for >6 GiB | n/a | planned 0058 | the PSCI SYSTEM_OFF/RESET-at-halt half is the same mechanism as our planned clean-restart row, over their HVC conduit |
| 51 | `veil/0052-vm-guest-zone-va-12g.patch` | VM guest: 12 GiB of zone VA instead of 24 (guest RAM past 8 GiB) | n/a | 0126 | VM-guest sizing; our 0126 fixed the same zone claim for a RAM-disk root |

### `sm8750/` (UniXNU-xiaomipad8pro / erhai imports; series #52–72, #93–94)

| # | patch | what it does | verdict | bears on | why |
|---|---|---|---|---|---|
| 52 | `sm8750/k27/0053-k27-one-kernel-for-the-VM-and-the-HLOS-the-PSCI-conduit-from.patch` | one kernel for the VM and the HLOS: PSCI conduit read from the ADT's `/psci` method | n/a | 0081 | we already read `/psci` for `CPU_ON` (0081) |
| 53 | `sm8750/k27/0054-k27-SM8750-MPIDRs-Affinity2-in-the-reset-handler-s-and-ml_ge.patch` | SM8750 MPIDRs: Affinity2 masked in the reset handler's and `ml_get_cpu_number`'s lookups | n/a | 0081 | their prime cores sit in Aff2; our MPIDRs are 0x0–0x300 |
| 54 | `sm8750/k27/0055-k27-pstore-console-phys-the-console-mirrored-into-a-RAM-mail.patch` | `pstore-console=<phys>`: console mirrored into a RAM mailbox that survives a reset (11 copies, majority read) | n/a | 0128, Q138 | their DRAM loses bits across reset; our answer to the no-panic-region problem is 0128 + `dtvcrash` |
| 55 | `sm8750/k27/0056-k27-erhai-reset-after-s-PSCI-reset-after-N-seconds-Gunyah-wa.patch` | `erhai-reset-after=<s>`: PSCI reset after N seconds, Gunyah watchdog as backstop | n/a | — | bench automation for unattended native runs |
| 56 | `sm8750/k27/0057-k27-erhai-reset-to-bootloader-the-PMIC-SDAM-restart-reason-s.patch` | `erhai-reset-to=bootloader`: PMIC SDAM restart reason set so resets land in fastboot | n/a | — | SM8750 PMIC |
| 57 | `sm8750/k27/0058-k27-pstore-console-header-stored-11-times-too-DBGR.patch` | pstore-console header stored 11 times ("DBGR", majority on read) | n/a | — | same mailbox |
| 58 | `sm8750/k27/0059-k27-on-BSD-list-the-busy-IOServices-who-holds-the-IO.patch` | on !BSD, lists the busy IOServices that hold IOBSD matching up | reference | 0109 | diagnostic of the same kind as `dtvkexts` |
| 59 | `sm8750/k27/0060-k27-sm8750-rtc-1-the-calendar-from-the-PMIC-RTC.patch` | `sm8750-rtc=1`: calendar from the PMK8550 RTC counter plus the SDAM offset cell | n/a | 0118, Q101 | their PMIC RTC; our calendar floor is 0118 and Q101 (a real RTC on the board) stays open |
| 60 | `sm8750/k27/0061-k27-sm8750-cpuidle-N-the-idle-loop-s-WFI-becomes-a-PS.patch` | `sm8750-cpuidle=N`: the idle WFI becomes a PSCI CPU_SUSPEND vote when it fits | n/a | Q128 (answered) | SoC idle states; our sleep wall was answered without this |
| 61 | `sm8750/k27/0062-k27-sm8750-sleep-1-macOS-s-system-sleep-as-suspend-to.patch` | `sm8750-sleep=1`: macOS system sleep as suspend-to-idle | n/a | Q128 | deep s2idle work; not a wall for us today |
| 62 | `sm8750/k27/0063-k27-erhai-boot-guard-SECS-the-installed-system-s-boo.patch` | `erhai-boot-guard=SECS`: the installed system's boot guarded by the Gunyah watchdog | n/a | — | unattended-boot guard |
| 63 | `sm8750/k27/0064-k27-sm8750-llcc-island-live-1-and-sm8750-sleep-cancel-1.patch` | `sm8750-llcc-island-live=1` and `sm8750-sleep-cancel=1` | n/a | — | LLCC island and sleep cancel |
| 64 | `sm8750/k27/0065-k27-a-failed-contiguous-kmem-allocation-gives-its-pages-back-ungobbled.patch` | a failed contiguous kmem allocation gives its pages back ungobbled; a refused size is refused before the search | adapt | 0126, Q130 | generic `vm_kern.c` fix found on a 13 GiB window boot; our zone claims were fixed by 0126, this is the next leak on the same path |
| 65 | `sm8750/k27/0066-k27-erhai-boot-args-the-ADT-s-tail-appended-to-the-boot-args.patch` | `erhai-boot-args`: `/chosen/erhai-boot-args` appended past DarwinBoot's 1023-byte command line | reference | Q135 | their bootloader ABI clips at 1023 bytes; our loader's limit is the 64 MiB payload cap of Q135 |
| 66 | `sm8750/k27/0067-k27-cs-native4k-threads-N-and-cs-native4k-skip-1-the-native-4K-code-signing-pre-hash.patch` | `cs-native4k-threads=N` / `cs-native4k-skip=1`: the native 4K code-signing pre-hash in parallel or skipped | n/a | Q120 | exists only on a 4 KiB-page kernel; our 16 KiB kernel validates whole pages natively |
| 67 | `sm8750/k27/0068-k27-erhai-halt-trace-1-markers-on-the-halt-restart-path.patch` | `erhai-halt-trace=1`: markers on the halt/restart path ("Halt/Restart Timed Out") | reference | planned 0058 | their halt path hung in `IOPlatformExpert`; our clean-restart row is planned |
| 68 | `sm8750/k27/0069-k27-erhai-psci-halt-restart-and-power-off-through-PSCI-the-guard-keeps-a-started-restart-s-reason.patch` | `erhai-psci-halt`: restart and power-off through PSCI via the ADT conduit | adapt | planned 0058 | the mechanism (platform-expert haltRestart via PSCI) is what our planned 0058 needs, over SMC |
| 69 | `sm8750/k27/0070-k27-cs-native4k-skip-accepts-only-the-blobs-it-published-review-M4.patch` | `cs-native4k-skip` accepts only the blobs it published | n/a | — | 4K-only, and it tightens their own skip |
| 70 | `sm8750/k273/0001-darwin26-syscalls.patch` | darwin26: vectored AIO syscall fallbacks | reference | 0105, Q137 | 27.3 ABI on `xnu-12377`; ours is 27.2.1 — port only if a daemon shows an AIO error |
| 71 | `sm8750/k273/0002-k273-pipe2-retval-abi.patch` | k273: pipe2 descriptors returned via `retval[0..1]` | reference | Q137 | 27.3-specific ABI change |
| 72 | `sm8750/k273/0003-k273-pipe2-clofork.patch` | k273: report FD_CLOFORK in `fcntl(F_GETFD)` | reference | 0105 | pairs with local #126 |
| 94 | `sm8750/k27/0075-k27-user-va-47-bit.patch` | user VA 47-bit: 4 KiB level-0-rooted geometry, T0SZ_HW 17, `MACH_VM_MAX_ADDRESS 0x7FFFFE000000` | n/a | 0124 | their 4 KiB pmaps can root 47-bit tables; our 39-bit pmaps are all 0124 gives (a 47-bit form panicked, `m27-b6`) |
| 95 | `sm8750/k27/0076-k27-export-merged-erhai-boot-args.patch` | `kern.erhai_bootargs`: the merged boot-args readable from userland past the 1023-byte clip | n/a | Q135 | their boot-args plumbing |

### `local/` (the project's own patches; series #73–93, #96–99, #101–146)

| # | patch | what it does | verdict | bears on | why |
|---|---|---|---|---|---|
| 73 | `local/Append-early-kernel-console-output-to-the-ramoops-console-zo.patch` | appends early kernel console output to the ramoops console zone | n/a | 0128 | ramoops is Android's; we have no such zone |
| 74 | `local/arm64-capture-a-boot-framebuffer-thumbnail-before-timed-rese.patch` | captures a boot framebuffer thumbnail before a timed reset | n/a | 0128, Q138 | their DRAM-retention panic capture |
| 75 | `local/arm-skip-panic-region-writes-on-console-only-boots.patch` | skips panic-region writes on console-only boots | n/a | 0128 | no panic region on the tablet; our security-debt row covers the same ground |
| 76 | `local/arm64-prepare-the-boot-framebuffer-for-one-shot-panic-captur.patch` | prepares the boot framebuffer for one-shot panic capture | n/a | 0128 | same |
| 77 | `local/arm64-sample-the-panel-reset-line-at-early-console-and-frame.patch` | samples the panel reset line at early console and framebuffer capture | n/a | — | their display panel |
| 78 | `local/arm64-size-native-kernel-resources-for-the-macOS-desktop.patch` | sizes native kernel resources for the macOS desktop (MASTER config) | adapt | 0125, 0126 | compare with our shared-region 8 GiB and zone-VA 16 GiB |
| 79 | `local/Trace-native-boot-trust-cache-queries-for-the-GPU-module.patch` | traces native boot trust-cache queries for the GPU module | reference | 0018, security-debt | trust-cache diagnostics; we skip the trust-cache runtime (0018) |
| 80 | `local/Use-the-XNU-array-count-and-reserve-trace-entries-for-the-GP.patch` | uses XNU's array-count macros for the GPU trace entries | reference | — | follows #79 |
| 81 | `local/arm64-retain-framebuffer-snapshots-with-complement-pairs-and.patch` | retains framebuffer snapshots with complement pairs and CRC against RAM retention faults | n/a | 0128 | their DRAM retention |
| 82 | `local/arm64-preserve-color-in-retained-framebuffer-snapshots.patch` | preserves color in the retained snapshots | n/a | — | same |
| 83 | `local/arm64-report-bounded-frame-records-on-invalid-kernel-stacks.patch` | reports bounded frame records on invalid kernel stacks before the exception-stack panic | reference | 0128, Q138 | improves the panic path; ours prints 32 frames (0128) |
| 84 | `local/arm64-let-the-boot-guard-return-through-a-one-time-OS-select.patch` | lets the boot guard return through a one-time OS selector | n/a | — | their boot menu |
| 85 | `local/feat-macos-memory-window-kernel-policy-and-GPU-stack-work-fo.patch` | memory window: excluded ranges counted, `vm.pages_excluded` sysctl (UniXNU `window-memory-excluded-ranges`) | adapt | 0039, Q37 (closed) | their excluded-ranges mechanism parallels our `/chosen/reserved-ranges` of 0039 |
| 86 | `local/perf-macos-return-the-kernel-collection-s-boot-segments-and-.patch` | returns the collection's boot segments and smaller lazy answer chunks | reference | — | accounting only |
| 87 | `local/feat-macos-DRAM-outside-the-kernel-s-window-becomes-VM-memor.patch` | DRAM outside the kernel's window is adopted as VM memory | adapt | 0039, Q130 | the generalization of our withheld pages — theirs are adopted, ours stay wired; matters when RAM outgrows the window |
| 88 | `local/fix-retain-split-outside-memory-ranges-from-the-loader.patch` | retains split outside-memory ranges from the loader | reference | 0039 | loader side of #85–87; our loader writes one `/chosen/reserved-ranges` list |
| 89 | `local/vm-probe-every-page-in-loader-listed-outside-memory.patch` | probes every loader-listed outside page | reference | 0039 | diagnostic for #87/#90 |
| 90 | `local/arm64-distinguish-DDR-banks-reserved-holes-and-allocated-out.patch` | distinguishes DDR banks, reserved holes and allocated outside pages | adapt | 0039 | same family; our 0039 keeps holes out of the free lists instead |
| 91 | `local/arm64-make-PMIC-RTC-SDAM-offset-and-s2idle-wake-GPIOs-config.patch` | makes the PMIC RTC SDAM offset and s2idle wake GPIOs configurable | n/a | Q101 | SM8750 PMIC |
| 92 | `local/libkern-resolve-virtual-thunks-in-OSMetaClassBase-_ptmf2ptf.patch` | resolves virtual thunks in `OSMetaClassBase::_ptmf2ptf` (and the IOWorkLoop half of #15) | adapt | ADR 0020, `kexts/DtvGraphics` | a kext using member-function casts can hit unresolved thunks; ours builds against generated headers |
| 93 | `local/arm64-cap-s2idle-duration-when-erhai-reset-after-is-active.patch` | caps s2idle duration while the reset-after timer is active | n/a | Q128 | sleep |
| 96 | `local/vm-bound-opt-in-shared-region-unnest-backtraces.patch` | bounds the opt-in shared-region unnest backtraces | reference | 0128 | diagnostic |
| 97 | `local/vm-share-authenticated-cache-mappings-with-fixed-native-PAC-.patch` | shares authenticated cache mappings with fixed native PAC keys | n/a | 0127 | PAC keys; our 0127 slides the pointers unsigned |
| 98 | `local/config-allow-the-build-recipe-to-set-the-kernel-builder.patch` | lets the build recipe set the kernel builder string | reference | — | reproducible identity; not needed |
| 99 | `local/exec-mount-the-boot-bundle-s-project-image-over-its-own-dire.patch` | mounts the bundle's read-only project image over its own directories before launchd | reference | image recipe, `configs/macos-27/` | our root is one volume; their overlay carries the project's own userland and trust cache |
| 102 | `local/arm64-keep-a-time-set-in-the-PMIC-RTC-s-offset-cell.patch` | keeps a time set in the PMIC RTC's offset cell | n/a | 0118, Q101 | PMIC |
| 101 | `local/exec-let-plugin-hosts-run-keys-off-with-native-PAC.patch` | lets plugin hosts run keys-off with native PAC | n/a | 0083 | PAC |
| 103 | `local/arm64-end-a-restart-or-power-off-that-hangs-after-reboot-2.patch` | ends a restart or power-off that hangs after `reboot(2)` | reference | planned 0058 | shutdown-path hang fix in code our tree shares |
| 104 | `local/config-take-the-code-signing-and-security-options-of-MacOSX.patch` | takes the code-signing and security options of `MASTER.arm64.MacOSX` (drops `config_library_validation`, `config_embedded`; adds suid-mount etc.) | adapt | 0096, 0102, 0104, security-debt AMFI row | the config-level answer: on a Mac, library validation is per signature, not `CS_REQUIRE_LV` for every process — compare with our variant's options before the next prelink |
| 105 | `local/priv-let-the-MAC-policies-decide-the-work-interval-privilege.patch` | removes the blanket `PRIV_WORK_INTERVAL` grant now that macOS's Sandbox grants it | adapt | 0047, 0108 | ours grants from entitlements (0108) — the same direction once a real policy loads |
| 106 | `local/work_interval-match-macOS-CREATE2-privilege-selection.patch` | matches macOS's CREATE2 privilege selection (CA_CLIENT intervals admitted without the privilege) | adapt | 0108 | WindowServer's render interval is the wall 0047's note names |
| 107 | `local/work_interval-release-the-interval-s-thread-group-at-disposa.patch` | releases the interval's thread group at disposal | reference | 0108 | leak fix; no wall of ours observed |
| 108 | `local/vm-align-64-bit-user-VA-placements-and-image-slides-to-16-Ki.patch` | aligns 64-bit user VA placements and image slides to 16 KiB on a 4 KiB-page kernel | n/a | 0124 | we are 16 KiB natively; their fix is for 4 KiB kernels running 16 KiB-compiled binaries |
| 109 | `local/kqueue-support-discover-only-workloop-owner-probes-NOTE_WL-b.patch` | kqueue NOTE_WL bit 9 (discover-only owner probes) for 27.3's libdispatch | reference | Q140, Q142 | opendirectoryd's threads turn in workloops in `m27-b45`; whether 27.2.1's libdispatch passes bit 9 is not determined |
| 110 | `local/k27-answer-kern.hv_vmm_present-1-for-Sandbox-s-rebound-_sysc.patch` | answers `kern.hv_vmm_present=1` solely inside Sandbox's rebound `_sysctlbyname` GOT slot (`k27_sandbox_sysctlbyname`) | adapt | 0131, security-debt sandbox row | the key Sandbox bring-up trick, with the rebind of `tools/build-support/collection.py:59-75` |
| 111 | `local/necp-evaluate-SIGNING_IDENTIFIER-independently-of-APP_ID.patch` | evaluates necp SIGNING_IDENTIFIER independently of APP_ID | n/a | — | we have no network interface |
| 112 | `local/config-enable-nullfs-in-FILESYS_BASE-for-macOS-App-Transloca.patch` | enables nullfs so Gatekeeper's App Translocation works with the quarantine kext loaded | adapt | 0104, 0115 | needed if we load real quarantine (raising 0115) |
| 113 | `local/arm64-export-serialized-PMIC-SDAM-read-write-helpers.patch` | exports serialized PMIC SDAM read/write helpers | n/a | — | SM8750 |
| 114 | `local/arm64-observe-s2idle-sleep-blockers-and-reserve-LLCC-ISLAND1.patch` | maps SMEM read-only and logs subsystem sleep stats around s2idle | n/a | Q128 | sleep forensics |
| 115 | `local/arm64-align-LLCC-ISLAND1-views-with-llcc-qcom.patch` | aligns LLCC ISLAND1 bank views with Linux's llcc-qcom | n/a | — | sleep |
| 116 | `local/arm64-add-unified-SM8750-RPMh-transport-sleep-cache-and-TCS-.patch` | unified SM8750 RPMh transport, sleep cache and TCS flush | n/a | — | sleep |
| 117 | `local/arm64-add-unified-PDC-wakeup-for-Hall-GPIO-PMK8550-RTC-and-P.patch` | PDC wakeup registration for Hall GPIO, PMK8550 RTC and PON | n/a | — | sleep |
| 118 | `local/arm64-record-s2idle-elapsed-time-and-poll-count-in-PMIC-SDAM.patch` | records s2idle elapsed time and poll count in PMIC SDAM2 | n/a | — | sleep forensics |
| 119 | `local/arm64-wait-for-fresh-IRQ-and-order-cleanup-in-RPMh-active-TC.patch` | waits for a fresh IRQ and orders cleanup in RPMh active TCS | n/a | — | sleep |
| 120 | `local/arm64-withdraw-non-keepalive-BCMs-on-sleep-and-dump-RPMh-TCS.patch` | withdraws non-keepalive BCMs on sleep and dumps the RPMh TCSes | n/a | — | sleep |
| 121 | `local/arm64-pack-wake-IRQ-and-collapse-flags-into-SDAM2-0x68.0x6f.patch` | packs wake IRQ and flags into SDAM2 0x68..0x6f | n/a | — | sleep forensics |
| 122 | `local/arm64-dump-DISP-RSC-status-and-TCSes-on-sleep-entry.patch` | dumps the display RSC status and TCSes on sleep entry | n/a | — | sleep |
| 123 | `local/arm64-drain-IPCC-doorbell-in-s2idle-without-waking-and-count.patch` | drains the IPCC doorbell in s2idle without waking | n/a | — | sleep |
| 124 | `local/arm64-preserve-mmcx-sleep-vote-and-log-ddr-stats.patch` | preserves mmcx.lvl across sleep and logs DDR stats deltas | n/a | — | sleep |
| 125 | `local/arm64-harden-s2idle-pon-kbd-wake-and-lid-reopen-cancel.patch` | hardens s2idle PON/keyboard wake and lid reopen cancel | n/a | — | sleep |
| 126 | `local/bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch` | completes darwin26 clofork and *at semantics (`F_DUPFD_CLOFORK`, `FSOPT_RESOLVE_BENEATH`) | reference | 0105, Q137 | 27.3-targeted; our 0105 already logs the *at paths (`m27-b33`) |
| 127 | `local/arm64-validate-PMIC-RTC-count-across-carry-retries.patch` | validates the PMIC RTC count across carry retries | n/a | Q101 | PMIC |
| 128 | `local/arm64-restore-normal-restart-reason-on-orderly-reboot.patch` | restores the normal PMIC restart reason on orderly reboot | n/a | — | PMIC |
| 129 | `local/vfs-enable-CONFIG_VOLFS-and-traverse-union-mounts-in-volfs.patch` | enables CONFIG_VOLFS and traverses union mounts in volfs (`/.vol`) | reference | 0104 | our 0104 already sets `config_volfs`; the union traversal is n/a (we mount no unions) |
| 130 | `local/libkern-support-signed-macos-block-descriptors.patch` | supports signed macOS Block descriptors in libclosure | n/a | 0127 | PAC-signed blocks; our cache is rewritten unsigned |
| 131 | `local/arm64-record-how-the-last-session-ended-in-a-PMIC-SDAM-byte.patch` | records how the last session ended in a PMIC SDAM byte | n/a | 0128, Q138 | we have no persistent mailbox |
| 132 | `local/arm64-add-a-boot-argument-armed-panic-test-sysctl.patch` | adds a boot-argument-armed panic test sysctl | reference | 0128 | diagnostics |
| 133 | `local/arm64-keep-the-panic-string-and-the-console-before-it-across.patch` | keeps the panic string and console across the reset | n/a | 0128 | their reset wipes the ring; our loader does not reset |
| 134 | `local/vfs-keep-the-SystemOS-and-Data-mounts-until-shutdown.patch` | keeps the SystemOS and Data mounts until shutdown has suspended init | n/a | — | their union root; our shutdown panic was initproc, a different cause |
| 135 | `local/bsd-mount-the-Preboot-volume-before-launchd-instead-of-a-Sys.patch` | mounts the Preboot volume (OS cryptex, dyld cache) before launchd instead of a SystemOS union | reference | Q136, image recipe | our recipe copies the cache into the root instead; their layout is Apple's real disk |
| 136 | `local/arm64-withdraw-boot-chain-and-unused-HLOS-BCMs-in-the-sleep-.patch` | withdraws boot-chain and unused HLOS BCMs in the sleep set | n/a | Q128 | RPMh votes |
| 137 | `local/arm64-feed-the-s2idle-watchdog-from-the-PMIC-RTC-alarm.patch` | feeds the s2idle watchdog from the PMIC RTC alarm | n/a | — | sleep |
| 138 | `local/arm64-hold-the-SoCCP-s-bus-path-asleep-until-it-parks-in-D3.patch` | holds the SoCCP's bus path asleep until it parks in D3 | n/a | — | sleep |
| 139 | `local/arm64-keep-the-SoCCP-gate-open-once-its-image-has-parked.patch` | keeps the SoCCP gate open once its image has parked | n/a | — | sleep |
| 140 | `local/arm64-vote-xo.lvl-on-at-every-wake-as-Linux-s-clk-rpmh-does.patch` | votes xo.lvl on at every wake | n/a | — | RPMh |
| 141 | `local/arm64-honour-a-driver-s-sleep-cancel-without-a-boot-argument.patch` | honours a driver's sleep cancel without a boot-arg | n/a | Q128 | sleep |
| 142 | `local/arm64-keep-a-cpuidle-level-through-pending-wakeups-drop-it-o.patch` | keeps a cpuidle level through pending wakeups | n/a | — | sleep |
| 143 | `local/makedefs-pass-assembler-with-cpp-in-SFLAGS_GEN.patch` | passes `-x assembler-with-cpp` for `.s` files when building with Linux ccache | n/a | — | we build on macOS with Apple clang |
| 144 | `local/config-strip-DEVELOPMENT-sanitizer-and-debug-tracking-overhe.patch` | strips DEVELOPMENT sanitizer and debug-tracking overhead (their 0.10.0 speedup) | reference | 0002 | our builds are RELEASE; the same overhead class is why our 0002 keeps warnings as warnings |
| 145 | `local/vm-scale-4-KiB-macOS-free-page-reserve-limits-to-16-KiB-pari.patch` | scales macOS's free-page reserve caps 4x when PAGE_SHIFT is 12 | reference | Q130 | the caps are page counts; on our 16 KiB kernel they are already 4x larger in bytes — but the fact that they can sit below one framebuffer is a Q130 lead |
| 146 | `local/arm64-keep-shared-region-TLB-global-on-bare-metal-and-gate-i.patch` | keeps shared-region TLB global on bare metal and gates the VM idle stats | n/a | — | gates their hypervisor-era workarounds off on native; we have no such workarounds |

## Kept kexts

Their keep-list is `kernel/config/desktop-kc-keep.txt` (licence of the file itself:
BSD-2-Clause-Patent). Our closure is the one of `kexts/README.md`: HFS+,
AppleFSCompressionTypeZlib, IOSurface, IOHIDFamily, IOGPUFamily, IOAVFamily, IOGraphicsFamily,
IOMobileGraphicsFamily, IOTimeSyncFamily and IOgPTPPlugin. The lists share HFS+, zlib, IOHIDFamily,
IOTimeSyncFamily and IOgPTPPlugin. Theirs adds, and each would answer for us:

| Their kept kext | What it would answer for us |
|---|---|
| `com.apple.security.sandbox` | the message filter behind `mach_port_is_connection_for_service` — patch 0131's relaxation, and the XPC check-ins of Q140, Q142, Q143; raises the ADR 0017 rootless row too, since the real Sandbox answers it |
| `com.apple.driver.AppleMobileFileIntegrity` | the kext IOGPUFamily and IOMobileGraphicsFamily link against (Q112); its start registers the MAC policy — the 0106 security-debt row |
| `com.apple.security.AppleImage4` | manifest validation with the owner boot manifest of series #32 — the other 0106 row and the Q110 closure path |
| `com.apple.security.quarantine` | replaces our 0115 stand-in (iconservicesagent, xpcproxy, responsibility); needs nullfs (series #112) |
| `com.apple.AppleSystemPolicy` | amppolicy on the desktop; not determined what of ours it would replace |
| `com.apple.kec.pthread` | Apple's pthread kext, where we link the kernel half of libpthread statically (0022) |
| `com.apple.filesystems.apfs` | a root on Apple's real APFS layout instead of our HFS+ volume of ours (Q43-class questions) |
| `com.apple.AppleFSCompression.AppleFSCompressionTypeDataless` | dataless files of the cryptex |
| `com.apple.filesystems.lifs` | purpose not determined |
| `com.apple.driver.AppleDiskImages2` + the `DiskImages*` family | disk-image attach, incl. the restore RAM disk's UDIF |
| `com.apple.iokit.IOUSBHostFamily`, `com.apple.driver.usb.AppleUSBXHCI`, `com.apple.driver.driverkit.serial`, `com.apple.UVCService`, `com.apple.driver.usb.realtek8153patcher`, `com.apple.iokit.IOSCSIBlockCommandsDevice` | USB host — Q136's restore environment waits for a host on USB |
| `com.apple.driver.AppleMultitouchDriver`, `AppleTopCaseHIDEventDriver`, `AppleBluetoothMultitouch` | HID beyond IOHIDFamily (we have serial console input only) |
| `com.apple.driver.AppleActuatorDriver`, `AppleCredentialManager`, `com.apple.driver.FairPlayIOKit` | SEP-adjacent; our software key store (0062) and `drivers/common/platform/KeyStoreStandIn.cpp` cover the key-store need |
| `com.apple.filesystems.smbfs`, `nfs`, `autofs` | network file systems — we have no network interface |

## Drivers and userland items that answer our open questions

- **Q141 (TimeSync).** `drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp:14-25` (BSD-2-Clause-Patent):
  the built-in primary `en0` is an `IOEthernetController` "with no device behind it" in the null
  pattern of `drivers/soc/wifi/Sm8750Wifi/UPSTREAM:269-273` (`PianoNullEthernet`, whose bundle is
  `drivers/common/network/PianoNullEthernet.json` in the pinned `f0fa2ca` checkout, with
  `null-ethernet-address.patch`), and its comment records the mechanism — "IOTimeSyncClockManager
  takes its clock identifier from the first built-in Ethernet-class interface's MAC … clocksyncd,
  and WindowServer behind it, wait for that clock". The Apple IONetworkingFamily headers it
  includes are kept byte-for-byte in `drivers/common/network/include/` (APSL-1.1). Their keep-list
  also carries `IOTimeSyncFamily` and `IOgPTPPlugin`, as ours does since today. **Verdict: adapt** —
  a null-Ethernet kext of ours (controller with no provider device, built-in property, MAC from
  `/chosen`, own work loop) should let `IOTimeSyncClockManager` register and unblock `clocksyncd`
  and WindowServer without the `clocksyncd=OFF-LAB` workaround; risk is the closure size against the
  64 MiB payload cap (Q135).
- **The Sandbox/AMFI/Image4 start.** `kernel/config/desktop-kc-keep.txt` keeps them; series #40
  removes their permissive MAC filters so the 27 kext runs natively; series #110
  (`local/k27-answer-kern.hv_vmm_present-…`) plus `tools/build-support/collection.py:59-75` rebind
  Sandbox's sole `_sysctlbyname` GOT slot to `k27_sandbox_sysctlbyname`; series #31, #33, #43 adapt
  the amfi_t v5 layout, the MAC hook signature and the rename-swap hook the real 27 Sandbox needs;
  series #32 gives Image4 its owner boot manifest; the trust caches come from the pinned IPSW
  (`image/apple_trust.py`, BSD-2-Clause-Patent) and from the final image's Mach-O inventory
  (`image/trust_gate.py`, `image/macho_inventory.c`). **Verdict: adapt** — the mechanism is what
  could raise patch 0131, 0115, the AMFI and AppleImage4 rows of 0106 and the ADR 0017 row, one at
  a time per ADR 0019; risk: AMFI's start writes `mac_policy_conf` in its `__DATA_CONST` (the
  0106 wall), the corecrypto FIPS self-test (Q110), and the prelink size (Q135).
- **Q142 (RunningBoard).** Nothing in their tree names `runningboardd`; the mechanism that makes
  the handshake work there is the Sandbox message filter, which is what 0131 stands in for.
  **Verdict: reference** — read with the Sandbox bring-up above.
- **Q140 and Q139 (membership, dslocal).** Their Data volume is built from Apple's own template,
  including the real `private/var/db/dslocal/nodes/Default` (`image/data-template.sh`), and the
  account is seeded into that node (`image/seed_settings.py`, `USERS =
  'private/var/db/dslocal/nodes/Default/users'`), so `mbr_uid_to_uuid` answers there. Series #39
  records the dirhelper/`confstr` path our Q140 sits on. **Verdict: adapt** — use Apple's template
  node where it can be read, keeping our reconstruction (`tools.rootimage.datatemplate`, Q139) as
  the fallback, since the template's node is mode 0600 for a plain user.
- **Q143 (logs).** `image/bringup/erhai-state.sh:218` reads logd's persistent directory store "without
  a live logd connection"; `drivers/common/platform/DiagnosticDataReadOnly.cpp` publishes
  `AppleDiagnosticDataSysCfg` for MobileGestalt, which "waits for this IOService class when it
  cannot read SysCfg". **Verdict: reference** — we already read logd's store on this route
  (`configs/macos-27/lab/logread`, patch 0130's `dtv_mock_rw=1`, `scripts/harvest-boot.sh`); the
  SysCfg stand-in is new and worth keeping for a MobileGestalt wait.
- **WindowServer.** Series #22 (`exec-env=WindowServer:…`, their verified example sets malloc
  env for a daemon whose job lives on the read-only volume); series #11 (no kqworkloop limits —
  launchd sets 3/10); series #18 (`virt_set_external_method_hook`, their display converting 27's
  1760-byte IOMFB swap record to the 1416 bytes of the 26.5 family — we read 27.2.1's slots directly
  in `kexts/DtvGraphics`); series #109 (kqueue NOTE_WL bit 9, 27.3's libdispatch; whether 27.2.1's
  passes it is not determined). **Verdicts: adapt (#22, #11), reference (#18, #109)**.
- **The login session.** `image/seed_settings.py` seeds the admin account, auto-login and the
  skipped Setup panes into the Data overlay — the same shape as our `configs/macos-account.conf`
  row of `docs/security-debt.md` and PA-140. **Verdict: reference** (the recipe is ours already).
- **Q130 (jetsam/memory).** Series #85/#87/#88/#90 (memory window; DRAM outside the kernel's
  window adopted as VM memory) parallel our 0039; series #145 records that macOS's free-page
  reserve caps are page counts that sit below one framebuffer on a 4 KiB kernel — on our 16 KiB
  kernel they are 4x larger in bytes, but the throttle mechanism is a lead for Q130; series #1
  enables `jetsam`/`memorystatus` in their VM config (whether our variant's config has them is not
  determined here). **Verdicts: adapt (#85–#90 family, as a comparison with 0039), reference (#145)**.

## What to take first

Ordered by expected effect on our walls; each item keeps the ADR 0019 discipline (its own patch,
its own `dtv: … permissive` line if it is a relaxation, its debt row, raised one at a time).

1. **The Sandbox bring-up set** — keep-list policy (`kernel/config/desktop-kc-keep.txt`), series #40,
   #110 + `tools/build-support/collection.py:59-75`, #31, #32, #33, #43, and the trust caches
   (`image/apple_trust.py`, `image/trust_gate.py`). Expected: prelink `com.apple.security.sandbox`
   (then AMFI/Image4/quarantine) and raise patch 0131 and the sandbox rows of ADR 0019/0101/0115,
   unblocking the Q140/Q142/Q143 check-ins. Risk: AMFI's `__DATA_CONST` write (0106), the
   corecrypto FIPS self-test (Q110), the amfi_t v5 layout, prelink size (Q135).
2. **A null-Ethernet kext for Q141** — the `Sm8750WifiEthernet` mechanism
   (`drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp:14-25`, headers in
   `drivers/common/network/include/`). Expected: `IOTimeSyncClockManager` registers,
   `clocksyncd` answers, WindowServer passes TimeSync without `clocksyncd=OFF-LAB`. Risk:
   IONetworkingFamily + IOSkywalkFamily closure vs the 64 MiB cap (Q135).
3. **Merge `k27_compat.c` into our 0129** — series #26, #27, #110. Expected: every KPI name 27's
   kexts bind resolved as an absent feature, so a bigger closure prelinks. Risk: low; the stand-ins
   must keep answering "absent", never grant.
4. **The owner boot manifest (series #32)**. Expected: AppleImage4 starts without the "previous
   splat manifest hash" panic, raising that security-debt row. Risk: the manifest must be what
   Image4 verifies.
5. **`exec-env` (series #22)**. Expected: per-daemon environment (WindowServer) without editing
   the read-only root, for the L9 walls. Risk: none observed; keep it behind a boot argument.
6. **Work-interval CREATE2 semantics (series #105, #106) alongside 0108**. Expected:
   WindowServer's work interval admitted the way a Mac admits it. Risk: must not grant beyond
   macOS's rule.
7. **The MacOSX config options (series #104, #48, #112, #129)** compared with our 0096/0102/0104.
   Expected: fewer SIGSYS/exit-78 daemons (Q137), and nullfs ready if real quarantine loads.
   Risk: dropping `config_library_validation` is a policy change — record it if adopted.
8. **Apple's real dslocal node from the Data template + a seeded account** (`image/data-template.sh`,
   `image/seed_settings.py`). Expected: Q139/Q140 answered by Apple's own node, dirhelper makes
   uid 88's folder. Risk: the template node is mode 0600 — reading it needs the author; keep
   the reconstruction as fallback.
9. **The memory-window family (series #85, #87, #88, #90)** as a comparison with 0039.
   Expected: all RAM of the window usable; on the 4 GiB board less urgent than on theirs.
   Risk: adopting outside memory in the pmap is a large change.
10. **logd-store reading confirmed + the SysCfg stand-in** (`image/bringup/erhai-state.sh:218`,
    `drivers/common/platform/DiagnosticDataReadOnly.cpp`). Expected: Q143 stays covered by our
    `lab/logread` + 0130 + `scripts/harvest-boot.sh`, and a MobileGestalt SysCfg wait is answered
    if we meet it. Risk: none (read-only).

## Proposed prior-art records

For `docs/research/prior-art.yaml` (not edited here; another session owns it). One `projects`
entry and ten `findings`, PA-150 to PA-159, one per item of "What to take first".

```yaml
projects:
  - id: oneplus-pad-macos
    name: yzddmr6/onepluspad-2pro-macos
    what: macOS 27.3 (26C5035r) native on a OnePlus Pad 2 Pro (SM8750); xnu-12377.121.6 plus a 146-patch series, Apple's kexts relinked with native drivers into a new kernel collection, Apple's sealed system volume as the root
    url: https://github.com/yzddmr6/onepluspad-2pro-macos
    code_read:
      - "commit 5c7882b (v0.10.1): README.en.md, CHANGELOG.en.md, docs/ARCHITECTURE.en.md, kernel/patches/xnu-12377.121.6/series and its 146 patches, kernel/config/desktop-kc-keep.txt, tools/build-support/collection.py, tools/build-support/kc/, drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp, drivers/common/network/include/, drivers/common/platform/KeyStoreStandIn.cpp, drivers/common/platform/ARMPlatformStandIn.cpp, drivers/common/platform/SepManagerStandIn.cpp, drivers/common/platform/DiagnosticDataReadOnly.cpp, image/apple_trust.py, image/trust_gate.py, image/macho_inventory.c, image/data-template.sh, image/seed_settings.py, image/system_disk.py, image/bringup/erhai-state.sh, boot/darwin/DarwinLoader.c, boards/erhai/board.toml, LICENSE, NOTICE"
      - "pinned f0fa2ca: drivers/common/network/PianoNullEthernet.json, drivers/common/network/null-ethernet-address.patch"
    licence: BSD-2-Clause-Patent (own code); APSL-2.0 (XNU patches); APSL-1.1 (IONetworkingFamily headers); GPL-2.0-only (Linux-derived tables, read only); build outputs not distributable
    credibility: high (single pinned commit, full series and drivers in-tree, release changelog); claims not reproduced

findings:
  - id: PA-150
    topic: security
    fact: The project keeps and starts com.apple.security.sandbox, AppleMobileFileIntegrity, AppleImage4, quarantine and AppleSystemPolicy in its kernel collection on a non-Apple board (kernel/config/desktop-kc-keep.txt), removing its own permissive Sandbox workarounds once the 27 kext ran natively (droidvm/0040, series #40), answering kern.hv_vmm_present=1 only inside Sandbox's rebound _sysctlbyname GOT slot (local/k27-answer-kern.hv_vmm_present, series #110, rebound by tools/build-support/collection.py:59-75), with the amfi_t v5 layout, MAC hook signature and rename-swap hook of series #31/#33/#43, the owner boot manifest of series #32, and trust caches bundled from the IPSW (image/apple_trust.py) and built from the final image (image/trust_gate.py).
    source: "{project: oneplus-pad-macos, where: \"kernel/config/desktop-kc-keep.txt; 'kernel/config/desktop-kc-keep.txt; kernel/patches/xnu-12377.121.6 series #31, #32, #33, #40, #43, #110 (droidvm/ and local/k27-answer-kern.hv_vmm_present); tools/build-support/collection.py; image/apple_trust.py, image/trust_gate.py'\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: The set our relaxations stand in for (0131, 0115, the 0106 AMFI/AppleImage4 rows, ADR 0017); raising them one at a time per ADR 0019. Desktop boot is the project's claim, not reproduced.
  - id: PA-151
    topic: kernel
    fact: IOTimeSyncClockManager takes its clock identifier from the first built-in Ethernet-class interface's MAC, and clocksyncd and WindowServer wait for that clock; the project publishes such an interface with no radio behind it (Sm8750WifiEthernet, the PianoNullEthernet pattern), with Apple's IONetworkingFamily headers kept in drivers/common/network/include/.
    source: "{project: oneplus-pad-macos, where: \"drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp:14-25; drivers/soc/wifi/Sm8750Wifi/UPSTREAM:269-273; drivers/common/network/include/; pinned f0fa2ca drivers/common/network/PianoNullEthernet.json\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: Answers Q141 on our route without any network; their keep-list carries IOTimeSyncFamily and IOgPTPPlugin as ours does.
  - id: PA-152
    topic: kernel
    fact: k27_compat.c (189 lines, droidvm/0026 + 0027 + the sysctlbyname of local #110) provides the KPIs macOS 27's kexts bind that xnu-12377 does not define, as the fuller sibling of our patch 0129's twelve stand-in names.
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #26, #27 (droidvm/ k27_compat.c) and #110 (local/k27-answer-kern.hv_vmm_present)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adopt
    step: '-'
    notes: Merge into 0129; stand-ins must keep answering as an absent feature.
  - id: PA-153
    topic: security
    fact: Replacing the all-zero boot-manifest-hash placeholder with an owner boot manifest lets 27's Image4 complete its start on a non-Apple boot chain (droidvm/0032, series #32).
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #32 (droidvm/0032, owner boot manifest)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: "Answers our security-debt row \"AppleImage4's start not called ... previous splat manifest hash: 19\"."
  - id: PA-154
    topic: kernel
    fact: exec-env=NAME:VAR=VALUE[,VAR=VALUE...] appends variables to a named executable's environment at exec, verified on WindowServer (whose launchd job lives on the read-only volume) (droidvm/0022, series #22).
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #22 (droidvm/0022, exec-env)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: For the L9 WindowServer walls without editing the read-only root; keep behind a boot argument.
  - id: PA-155
    topic: kernel
    fact: macOS 27's release kernels admit a CA_CLIENT work interval without PRIV_WORK_INTERVAL and unrestricted grouped intervals of the default/coreaudio/CA types; the project matches that CREATE2 selection and lets the MAC policies decide the privilege (local/work_interval-match-macOS-CREATE2-..., local/priv-let-the-MAC-policies-..., series #106/#105).
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #105, #106 (local/ priv-let-the-MAC-policies, work_interval-match-macOS-CREATE2)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: With our 0108 (grant from entitlements); WindowServer's work interval was the wall in 0047's note.
  - id: PA-156
    topic: kernel
    fact: Their BCM2837 machine file started from MASTER.arm64.iPhoneOS and they take the code-signing and security options of MASTER.arm64.MacOSX (drop config_library_validation and config_embedded), enable nullfs for App Translocation with the quarantine kext, and add the macOS syscalls the iOS config left out (sendfile, SysV IPC, searchfs, file leases) (local/config-take-the-code-signing-..., series #104; local/config-enable-nullfs-..., series #112; droidvm/0049, series #48).
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #104 (local/ config-take-the-code-signing), #112 (local/ nullfs), #48 (droidvm/0049)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: '-'
    notes: Compare with our 0096/0102/0104 before the next prelink; dropping library validation is a policy change to record.
  - id: PA-157
    topic: boot
    fact: The Data volume is seeded from Apple's own Data template including the real private/var/db/dslocal/nodes/Default, and the admin account, auto-login and skipped Setup panes are written into that node and the loginwindow preferences (image/data-template.sh, image/seed_settings.py).
    source: "{project: oneplus-pad-macos, where: \"image/data-template.sh, image/seed_settings.py\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: adapt
    step: 4
    notes: Answers Q139/Q140 on our route with Apple's node instead of our reconstruction; the template's node is mode 0600 for a plain user, hence our reconstruction (Q139).
  - id: PA-158
    topic: kernel
    fact: Their kernel counts loader-excluded ranges in vm.pages_excluded and adopts DRAM outside the kernel's window as VM memory, generalizing the withheld-pages approach (local/feat-macos-memory-window-..., local/feat-macos-DRAM-outside-..., local/fix-retain-split-..., local/arm64-distinguish-DDR-banks-..., series #85/#87/#88/#90); macOS's free-page reserve caps are page counts that sit below one framebuffer on a 4 KiB kernel (local/vm-scale-4-KiB-..., series #145).
    source: "{project: oneplus-pad-macos, where: \"kernel/patches/xnu-12377.121.6 series #85, #87, #88, #90 (local/ memory-window family) and #145 (local/ vm-scale-4-KiB free-page reserve)\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: reference
    step: '-'
    notes: Comparison with our 0039 (/chosen/reserved-ranges); the reserve-cap fact is a Q130 lead on our 16 KiB kernel.
  - id: PA-159
    topic: boot
    fact: logd's persistent directory store can be read without a live logd connection (image/bringup/erhai-state.sh:218), and AppleDiagnosticDataAccessReadOnly publishes AppleDiagnosticDataSysCfg for MobileGestalt, which waits for that class when it cannot read SysCfg (drivers/common/platform/DiagnosticDataReadOnly.cpp).
    source: "{project: oneplus-pad-macos, where: \"image/bringup/erhai-state.sh, drivers/common/platform/DiagnosticDataReadOnly.cpp\"}"
    os: macOS 27.3 (26C5035r)
    status: code
    on_13_5: unread
    use: reference
    step: '-'
    notes: Q143 is already covered on our route by configs/macos-27/lab/logread, patch 0130 (dtv_mock_rw=1) and scripts/harvest-boot.sh; the SysCfg stand-in is new.
```
