<!-- Read-only study of 2026-12-15 written for ADR 0023 by a research agent; kept as it was handed back, home paths shortened. -->

# The APFS / Apple-security / post-validation PAC pivot: our side

Date: 2026-12-15. Repository: `~/dev/darwin-pi5`, branch `macos-27` (HEAD `9e82639`). Kernel tree:
`third_party/xnu`, branch `darwintv-12377` (`xnu-12377.121.6-121-g7f79387`, patches 0001 to 0136).
Lab: `~/dev/darwintv-apple/macos27`. The 27.2.1 kernel collection is
`~/dev/darwintv-apple/macos27/extract/kc-vma2-27.2.1.bin` (81,674,240 bytes; its kernel is
`xnu-13432.41.4~25/RELEASE_ARM64_VMAPPLE`, 236 `__PRELINK_INFO` entries, 216 fileset entries).

Method: read-only. Nothing in the repository or the lab was changed, no QEMU guest was started, nothing was
built. `qemu-system-aarch64 --version`, `-M help` and `-device help` were queried (no guest). The closures,
placements and unresolved symbols come from the repository's own prelinker (`tools.prelink`), called in memory
with `emit(..., allow_missing=True)`. No image was written; the scripts and JSON outputs are in
`(scratchpad, not kept)/an/` (`closures.py`, `closures-all.json`, `names.py`,
`names-sec.txt`, `kc.json`, `virtio-cstrings.txt`). The run uses the lab kernel `work/kernel.variant-b65`
(+ `.unstripped`), the kernel of `m27-b87`.

Confidence tags: **[measured]** run or read here; **[source]** read in source at the cited line;
**[inferred]** reasoned from those; **[unverified]** a claim not checked here.

---

## 0. Findings in one page

1. **Block device.** Under QEMU the kernel drives no disk device at all. `tools/qemuboot` starts
   `-M virt,gic-version=2 -cpu cortex-a76` with `-kernel/-initrd/-dtb`, `-nic none` and no `-drive`/`-device`.
   The root is a RAM disk at `0x90000000`, read by `dtv_disk`'s mock host (0049) and written in place
   with `dtv_mock_rw=1` (0130). On the Pi the only disk is the microSD card. It is driven by PIO, read-only
   (CMD17/CMD18; no write command exists in the driver) at a measured 4.01 MiB/s.
   **Neither path publishes an `IOMedia`**, and APFS attaches only to an `IOMedia`, so both need a new
   `IOBlockStorageDevice` nub. The 27.2.1 KC carries Apple's `AppleVirtIO` (it includes
   `AppleVirtIOBlockStorageDevice`), but it has **only a PCI transport** (`AppleVirtIOPCITransport`, vendor
   `0x1af4`) and no virtio-mmio transport. Apple's only PCIe host for it is `AppleVirtualPlatformPCIE`
   (`pcie,vmapple1` under an `AppleARMIODevice`), which drags in the whole `AppleVirtualPlatform`.
   **Shortest path:** a virtio-blk class of ours on QEMU virt's virtio-mmio transports. It would be an
   `IOBlockStorageDevice`, polled at first, and could live in the `DtvGraphics` kext since the prelinker
   places one external kext. Add a sparse raw disk (`-drive … -device virtio-blk-device`) and an
   `/arm-io` node in the ADT. The longer road with more payoff is an ECAM `IOPCIBridge` of ours: it would
   unlock Apple's whole `AppleVirtIO` (block, net, keyboard, mouse, console, entropy, virtiofs) and
   `AppleUSBXHCIPCI`.
2. **Closure.** The current 33-module closure already holds AMFI, AppleImage4, Image4, CoreTrust,
   corecrypto, IOPCIFamily and IOStorageFamily.
   - Adding APFS, Sandbox, Quarantine, AppleSystemPolicy, AppleVirtIO and AppleVirtIOStorage gives **42
     modules and 15.03 MB of executables** (+3.68 MB).
   - The image grows only from **75,022,336 to 75,202,560 bytes**, without DtvGraphics. The prelinker
     moves each segment family rigidly and the families already span most of the KC. That is under the
     128 MiB lab cap and over the repository loader's 64 MiB.
   - **9 symbols stay unresolved:** APFS `cluster_update_range_with_callback`,
     `vfs_context_ignores_content_protection`, `vfs_context_is_strict_content_protection` and
     `xts_start`/`xts_encrypt`/`xts_decrypt`/`xts_done`; Sandbox `task_get_sanitizer_config` and
     `vnodeop_desc_name`. There are no class collisions.
   - The closure also binds the 0129 stand-ins (`query_trust_cache_with_length`,
     `csblob_get_cdhash_with_length`, `image4_v2_*`). These answer "absent" today and must become real once
     AMFI and AppleImage4 actually start.
3. **Retirements.**
   - **Obsolete:** the userland PAC rewrite and re-hash chain (`tools.pacstrip.cache`/`codesign`,
     `mark_slice_arm64`, `tools.rootimage.corecrypto`, `apple-signed-trees.txt`). Also `codeedit` +
     `sepguard.edits` (Q157), the closure/include-trees/fonts lists, `owners` and plain-user patches
     0044/0046, ADR 0017 (`--restrict-system`, 0101), ADR 0015 (`--neutralise-endpointsecurity`), and the
     RAM-disk patches (0057/0063/0064/0130 under QEMU).
   - **Obsolete, and they collide with Apple's policies (EEXIST), so they must be switched off, not just
     left idle:** the stand-ins 0048/0116/0135/0136 ("Sandbox"), 0115 ("Quarantine") and 0134 ("AMFI").
     The same holds for 0131 and the static AMFI 0029/0047/0059/0108, whose `amfi_interface_register`
     double registration panics.
   - **Stays:** 0082 (arm64e on a v8 host), 0084/0088/0099/0123/0091/0092 (EL0 fallbacks, for JIT, corecrypto
     and LDRAA beyond simm9), 0133 SHA-3, 0085/0127 (data-pointer fixups), 0125/0124/0126, boot-uuid,
     DtvGraphics/DtvNullEthernet, 0062 DtvKeyStore, 0118/0128/0129 (to extend), and the prelinker's
     `--rewrite-pac` for kexts.
4. **Kernel hook.**
   - User pages are validated lazily in `vm_fault_enter_prepare` → `vm_fault_validate_cs` →
     `vm_page_validate_cs` → `cs_validate_page`, through the physical aperture. Our kernel has no
     code-signing monitor.
   - XNU already contains the exact pattern needed: the **apple_protect pager** (`CONFIG_CODE_DECRYPTION`,
     on for BCM2712). It faults the pristine source page from the vnode object and validates it there. It
     then copies the validated/tainted/nx bits to the destination page and calls a
     `page_decrypt(src, dst, offset, ops)` hook per 4 KiB.
   - `vm_map_apple_protected()` swaps an executable mapping onto such a pager. A PAC rewriter written as a
     `page_decrypt` (reusing `rewrite_word`'s logic, already mirrored in `sleh.c`) needs these insertion
     points: `map_segment` (exec), `mmap`/`mprotect` of `PROT_EXEC`, and
     `vm_shared_region_map_file_setup` for the cache's executable mappings.
   - This keeps Apple's bytes in the unified buffer cache, so `read()` and `F_NOCACHE` see pristine
     bytes and signatures stay Apple's.
   - Pitfalls: instruction-section ranges are needed (data in `__TEXT`); libcorecrypto must be excluded
     (FIPS self-MAC); JIT pages still trap; mprotect-to-X paths; COW/debugger writes taint as on Apple.
5. **Disk.**
   - The restore system volume uses 13.38 GB (12.76 GiB) and the cryptex 2.67 GB (2.55 GiB).
   - A fresh copy is about 17 to 18 GB. That does not fit beside the lab's 12 GB `MINFREE` guard with 22
     to 26 GiB free.
   - Built as an **APFS clone** of the already-decrypted DMG (a raw APFS container), grown sparsely and
     given Data/Preboot/VM volumes on the host, the base costs only metadata plus what is written. Each
     boot is then a `cp -c` clone of the base (0 bytes, then its writes).
   - Dropping the 13 GiB `memory-backend-file` RAM file (no RAM disk to harvest) also removes the
     largest per-boot cost.

---

## 1. Block devices

### 1.1 What the kernel drives under QEMU today [source, measured]

- `tools/qemuboot/layout.py:341-394` (`qemu_argv`) builds the guest's command line:
  `qemu-system-aarch64 -M virt,gic-version=2 -cpu cortex-a76 -smp N -m MEMG`. With a RAM file it adds
  `-object memory-backend-file,…,share=on -machine memory-backend=mem` (:367-373). Then come
  `-kernel loader8.img -initrd payload -dtb … -chardev socket … -serial chardev:uart -display none -monitor none -nic none`.
  **There is no `-drive`, no `-device`, no virtio, no PCI device.** `tools/qemuboot/runner.py:47-66` dumps
  QEMU's own `virt` dtb, and `make_dtb` (:69-101) adds a `ramdisk@` reserved node and an optional
  `framebuffer@`.
- The root is a RAM disk. `RAMDISK_BASE = 0x90000000` (`layout.py:26-27`), and in card mode the whole
  card image is copied into the RAM file. The boot line uses `dtvdisk=ramdisk rd=disk0s2` (`layout.py:41-51`).
- The kernel reads it through `bsd/dev/dtv_disk.c`, a BSD block device `disk0` with MBR slices (patch
  0049), via its mock host `bsd/dev/dtv_disk_mock.c`. It writes in place with `dtv_mock_rw=1` (patch 0130;
  that host only has a `write()`), or into a kernel-memory COW layer with `dtv_cow=1` (0063/0064).
  `IOFindBSDRoot()` calls `dtv_disk_boot()` first (`iokit/bsddev/IOKitBSDInit.cpp:799-809`).
- The lab boot (`~/dev/darwintv-apple/macos27/bin/boot-card.sh`) runs `scripts/mkcard-macos.sh` then
  `tools.qemuboot card … --multiuser --mem ${MEM:-4}`. The current line uses `MEM=13` with a
  10,400 MB HFS+ root (`NEXT_TASK.md:33-37`, `:46-48`).
- QEMU's `virt` machine offers more than we use (`~/dev/darwintv-apple/macos27/work/machine-13g.dts`):
  - **32 `virtio,mmio` transports** at `0x0a000000` + n×`0x200`, SPI 16+n edge (:39-44, 32 nodes);
  - a **PCIe host `pci-host-ecam-generic`** with ECAM at `0x40_1000_0000` (256 MiB), PIO at
    `0x3eff0000`, 32-bit MMIO `0x1000_0000`–`0x3eff_0000`, 64-bit MMIO `0x80_0000_0000` (512 GiB), and
    INTx through `interrupt-map` to SPI 3-6 level (:284-298);
  - a **GICv2m MSI frame** at `0x0802_0000` (:329-333);
  - a PL031 RTC, a PL061 GPIO and two CFI flash banks.
- **Our ADT for QEMU** (`tools/adt/adt.py:303-323`, board `QEMU_VIRT`) maps an `/arm-io` window of
  `0x0800_0000`–`0x0A00_0000` only (`soc_base`, `soc_size`). It holds `uart0`, `gic` and `timer`
  (:678-701) and nothing at or above `0x0a000000`: no virtio and no pcie node.
- **Our kernel has no PCI host driver and no virtio driver.** IOKit drivers in the kernel image are
  `iokit/Kernel/arm/{BCM2712PlatformExpert,DtvV3D,DtvAccelerator,DtvSurface,DtvKeyStore,DtvWatchdog,DtvCPU,AppleARMSMP}.cpp`.
  `BCM2712PlatformExpert` is an `IODTPlatformExpert` that `createNubs()` the `/arm-io` children
  (:30, :66-87). Only `AppleARMSMP.cpp` mentions an `IOInterruptController`, so **interrupts are not
  plumbed for kexts**.
- `IOPCIFamily` and `IOStorageFamily` are already in the prelinked closure (report of `gfx-q142f`), but
  nothing publishes an `IOPCIDevice` or an `IOBlockStorageDevice`.
- Host QEMU is 11.1.0. It has **no `vmapple` machine** in this build, and no raspi5. Its block devices are
  `virtio-blk-pci` (alias `virtio-blk`), `virtio-blk-device` (virtio-mmio bus), `nvme`, `ich9-ahci`,
  `sdhci-pci` and `usb-storage`, plus `apple-gfx-pci` [measured].

### 1.2 What the kernel drives on the Pi [source, docs]

- Patch 0049 (`bsd/dev/dtv_disk.{c,h}`, +661/+104) adds a BSD block device. It is **read-only in three
  places** (open → EROFS, character device, strategy), and "no command that writes, erases or locks a
  card exists below".
- Patch 0050 (`bsd/dev/dtv_sdhci.c`, `dtv_sdhci_bcm2712.c`) drives the SD Host Controller 3.00 by PIO
  through the Buffer Data Port. It uses a ladder of bus configurations from 4-bit/25 MHz down to
  1-bit/400 kHz.
- Patch 0067 adds CMD18 + Auto-CMD12 runs of up to 64 KiB, still by PIO. The first CMD18 on the board
  failed its data CRC and the driver fell back to 12.5 MHz (`docs/facts.md:539`).
- 0061 measured **4107 KiB/s (4.01 MiB/s), 121.7 µs a block, CMD17, 4-bit 25 MHz**
  (`docs/facts.md:413`). There is **no DMA, no UHS-I (SDR50/104, 1.8 V), no write**.
- 0063 is the RAM COW layer (`dtv_cow=1`). 0130's `write()` exists only for QEMU's mock host and is
  ignored on the card.
- G3f (the card by DMA) and G3g (USB mass storage via RP1) are proposed and not started
  (`docs/decisions/0014-pcie-and-rp1.md:111-135`).
- A RAM root is impossible on 4/8 GB (`NEXT_TASK.md:46`).

### 1.3 Why both paths need an `IOMedia` [measured, source]

APFS's personalities all attach to `IOMedia`. `AppleAPFSContainerScheme` matches Content Hint
`7C3457EF-…`, `AppleAPFSContainerSchemeWholeDisk` matches `{'Whole': True}`, and `AppleAPFSContainer`
matches `EF57347C-…` (all from KC `__PRELINK_INFO`). `dtv_disk` is a BSD `bdevsw`/`cdevsw` device with no
IOKit object, so APFS cannot see it. The fix on both machines is an `IOBlockStorageDevice` subclass
(`IOStorageFamily`, already prelinked). Then `IOBlockStorageDriver` → `IOMedia` → `IOGUIDPartitionScheme`
(or WholeDisk) → APFS → `IOMediaBSDClient` names `diskN`.

Pitfalls:

- `dtv_disk` names its devices `disk0…` with its own majors. If it stays (Pi) next to an
  `IOMediaBSDClient`, the names collide, so `dtv_disk` should step aside or be renamed.
- The root is then chosen by `rd=diskNsM`/`rootdev`, or with no `rd=` by `/chosen` `root-matching` or
  `boot-uuid`, published for `AppleFileSystemDriver` (`IOKitBSDInit.cpp:730-760`; `apfs-preboot-uuid`
  at :463).
- `bsd_init()` requires `FSIOC_KERNEL_ROOTAUTH` on a non-RAM root when `require_rootauth`
  (`bsd/kern/bsd_init.c:940-972`). Only a `dtv_disk` root is excused (:956-968).
  - For macOS arm64 it is `!imageboot_desired()` under `CONFIG_IMAGEBOOT` (:943-947). `config_imageboot`
    is only in `BSD_DEV`/`BSD_DEBUG` of `config/MASTER.arm64.bcm2712`. Whether our RELEASE variant has
    `XNU_TARGET_OS_OSX` set is to be checked [unverified].
  - The restore image's system volume is **not sealed** (`diskutil info disk12s1`: "Sealed: No"; `diskutil
    apfs listSnapshots`: "No snapshots"; the cryptex volume is sealed) [measured]. So an unsealed System
    volume will fail ROOTAUTH unless the excuse is widened (a new security-debt row) or the volume is
    sealed on the host from the IPSW's `Firmware/141-12228-174.dmg.aea.mtree` + `.root_hash` (Apple
    side).

### 1.4 Apple's VirtIO and VM kexts in 27.2.1's KC [measured]

| Bundle id (version, exec bytes) | What it holds | `OSBundleLibraries` (non-KPI) | Matching |
| --- | --- | --- | --- |
| `com.apple.driver.AppleVirtIO` (263, 317,840) | `AppleVirtIOPCITransport`; `AppleVirtIOBlockStorageDevice`, `AppleVirtIOConsole`, `AppleVirtIOEntropy`, `AppleVirtIONetwork`, `AppleVirtIOInput` (Keyboard/Mouse/Trackpad), `AppleVirtIOBalloon`, `AppleVirtIOSocket`, `AppleVirtIO9P`, `AppleVirtIOFS`, `AppleVirtIOSound`, `AppleVirtIOIOMMU` | IOHIDFamily, IONetworkingFamily, IOPCIFamily, IOSerialFamily, IOStorageFamily | Transport: `IOProviderClass IOPCIDevice`, `IOPCIPrimaryMatch 0x00001af4&0x0000FFFF` (any Red Hat/QEMU virtio PCI function). Every device class: `IOProviderClass AppleVirtIOTransport`. **No MMIO transport class exists in the KC's strings** |
| `com.apple.iokit.AppleVirtIOStorage` (1.0.0, 121,404) | `AppleVirtIOStorageDevice` (Apple's "util" block device, VZ aux/NVRAM storage); refuses legacy features ("unsupported legacy features found") | AppleARMPlatform, AppleVirtIO, IOPCIFamily, IOStorageFamily | `AppleVirtIOUtilPCITransport`: `IOPCIPrimaryMatch 0x1a00106b` |
| `com.apple.driver.AppleVirtualPlatform` (1, 303,370) | VZ platform: `AppleVirtualPlatformARMPE` (`IONameMatch AppleVirtualPlatformARM`), `AppleVirtualPlatformIO` (`arm-io,vmapple1`), **`AppleVirtualPlatformPCIE`** (`pcie,vmapple1` on `AppleARMIODevice`, score 1000; strings `fEcamMM`, `device-interrupt-parent`, `msi-frame-index`, its own `AppleVirtualPlatformPCIEMSIController` and `…InterruptResolver`), PL031 RTC, PSCI, power source/buttons, identity/provisioning messengers, virtual USB device controller | AppleARMPlatform, AppleCallbackPowerSource, **AppleMobileFileIntegrity**, AppleVirtIO, AppleVirtIOStorage, IOAccessoryManager, IOCryptoAcceleratorFamily, IOHIDFamily, IOPCIFamily, IOSerialFamily, IOStorageFamily, IOUSBDeviceFamily, corecrypto | Closure alone 25 modules; leaves **8 unresolved** `IORTC::_RESERVEDIORTC0..7` vtable slots on our kernel |
| `com.apple.iokit.IOPCIFamily` (2.9, 393,038) | `IOPCIBridge`, `IOPCIDevice`, configurator, PCI-to-PCI bridges | — | already in our closure |
| `com.apple.driver.AppleEmbeddedPCIE` (284,908) | Apple SoC PCIe (needs DART/PIODMA) | AppleARMPlatform, ApplePIODMA, IODARTFamily, IOAccessoryManager, IOPortFamily, IOReportFamily | no personality here; not for QEMU's ECAM |
| `com.apple.driver.AppleSDXC` (3.6.0, 184,504) | PCI SD reader | AppleARMPlatform, AppleEmbeddedPCIE, … | `IONameMatch pci17a0,9755` (Genesys) only; QEMU's `sdhci-pci` (1b36:0007) does not match |
| `com.apple.driver.ApplePVPanic` (9,394) | `ApplePVPanicMMIO` | — | `qemu,pvpanic-mmio` on `AppleARMIODevice` |
| `com.apple.driver.AppleParavirtGPUIOGPUFamily` / `com.apple.iokit.AppleParavirtIOSurface` | paravirt GPU | … | `paravirtualizedgraphics,gpu` / `,iosurface` on `AppleARMIODevice` (MMIO, vmapple only) |
| `com.apple.driver.AppleVPKeyStore` (953,727), `com.apple.security.AppleVPBootPolicy`, `com.apple.driver.AppleVPCredentialManager` | VM keystore, boot policy | AppleVPKeyStore needs AppleVirtualPlatform, AMFI, AppleImage4 | `AppleKeyStore` on IOResources |
| also present | `com.apple.driver.usb.AppleUSBXHCIPCI`, `AppleUSBXHCI`, `com.apple.iokit.IOUSBMassStorageDriver`, `IOUSBHostFamily` | | a PCI xHCI (QEMU `qemu-xhci`, class 0x0c0330) could match once a PCI host exists [inferred] |

There is no NVMe driver (no IONVMeFamily) and no AHCI driver in this KC [measured, module list].

### 1.5 The shortest path to a writable 30-60 GB APFS disk under QEMU

**Option A (shortest): a virtio-mmio block class of ours**, `DtvVirtioBlock : IOBlockStorageDevice`.

1. ADT: widen `QEMU_VIRT`'s `/arm-io` window to cover `0x0a000000`–`0x0a004000` (`tools/adt/adt.py:307-313`).
   Add a node (`compatible "virtio,mmio"`, `reg`, `interrupts` SPI 16+n edge), or let the class probe the
   32 slots for MagicValue `0x74726976`/DeviceID 2. QEMU fills virtio-mmio transports from the
   highest-addressed slot down [unverified].
2. The class goes into the **existing `DtvGraphics` kext**, the way `DtvNullEthernet` did, or the
   prelinker learns several external kexts: `tools/prelink` places exactly one
   (`tools/prelink/__main__.py:15-18`, `--external-plist`/`--external-kext` single). The kext is linked by
   ADR 0020 and its parent declaration comes from `tools/kexthdr generate` (`IOBlockStorageDevice`).
3. Implement legacy (v1) or modern (v2) virtio-mmio, one request queue, and `doAsyncReadWrite` with
   **polled completion first**. No `IOInterruptController` for the GIC is reachable from a kext today, as
   for the timer-driven `DtvMobileFramebuffer`. Add `DKIOCSYNCHRONIZE` (VIRTIO_BLK_F_FLUSH); discard
   later.
4. `tools.qemuboot` gets `--disk FILE`, giving
   `-drive file=FILE,if=none,id=d0,format=raw,cache=writeback -device virtio-blk-device,drive=d0`. It can
   then boot without the RAM-disk modes and without `memory-backend-file`.
5. The closure adds `com.apple.filesystems.apfs` (and `com.apple.driver.AppleFileSystemDriver` if rooting
   by boot-uuid). Boot with `rd=` naming the APFS volume, or `/chosen` `boot-uuid`/`root-matching` from
   `tools.payload`.

**Option B (bigger payoff): an ECAM `IOPCIBridge` of ours** for QEMU's `pci-host-ecam-generic`.

- It provides config space through ECAM and the windows of the `ranges`. `IOPCIConfigurator` assigns
  BARs: QEMU without firmware leaves them unassigned [inferred].
- Interrupts come through INTx (SPI 3-6 via `interrupt-map`) or MSI via the GICv2m frame; both need GIC
  plumbing into IOKit.
- It unlocks Apple's `AppleVirtIO` unchanged: `virtio-blk-pci` (vendor 0x1af4) → `AppleVirtIOBlockStorageDevice`.
  It also unlocks `AppleVirtIOInput` (the lab has no keyboard or mouse today), `AppleVirtIONetwork`,
  `AppleVirtIOConsole`, `AppleVirtIOEntropy`, `AppleVirtIOFS` (host sharing for harvests) and
  `AppleUSBXHCIPCI` for `qemu-xhci`.
- It adds 3 modules and 0.5 MB to the closure (AppleVirtIO, AppleVirtIOStorage, IOSerialFamily), with 0
  new unresolved symbols (section 2).
- Unknown: whether `AppleVirtIOPCITransport` needs MSI-X [unverified].

**Option C (not recommended): Apple's `AppleVirtualPlatformPCIE`.** It needs an ADT shaped like vmapple's
(`arm-io,vmapple1`, `pcie,vmapple1`, `device-interrupt-parent`, `msi-frame-index`) and Apple's
`AppleARMIODevice` nubs, i.e. Apple's `AppleARMIO`/GIC (`AppleARMGIC`) beside our in-kernel GICv2 and
`BCM2712PlatformExpert`. It pulls 25 modules including IOAccessoryManager and IOUSBDeviceFamily, and leaves
8 unresolved `IORTC` slots.

**Pi equivalent.** Wrap `dtv_sdhci`'s host in a `DtvSDHCIStorage : IOBlockStorageDevice`. Writes need
CMD24/CMD25, which the driver does not have, and speed needs ADMA2 plus UHS-I (G3f). At 4 MiB/s, 1 GB of
boot reads takes about 4 min 16 s. The USB SSD road (G3g) needs RP1 and a host for its DWC3; RP1's xHCI
is not a standalone PCI function, so Apple's `AppleUSBXHCIPCI` would not match without a nub of ours
[inferred from ADR 0014].

---

## 2. The kext closure in 27.2.1's KC [measured]

Tool: `tools.prelink`'s `resolve_closure` → `choose_placement` → `emit(allow_missing=True,
kernel_symbols_image=…, drop_personalities=(AppleARMPlatform:AppleARMCPU), data_words=(the 3 of the
README))`, in memory, without `--rewrite-pac` (the rewrite does not change sizes or bindings). The
baseline reproduces the current lab: 33 modules, 0 unresolved, 75,022,336 bytes. `gfx-q142f.macho` is
75,218,944 with DtvGraphics placed.

### 2.1 Closures of each root alone (modules / summed `_PrelinkExecutableSize`)

| Root | Modules | Exec bytes | New versus the current 33-module closure |
| --- | --- | --- | --- |
| `com.apple.filesystems.apfs` (3288.41.1, 1,921,653) | 9 | 3,415,546 | **apfs, AppleEffaceableStorage** (34,468); rest already in: corecrypto, CoreTrust, AppleImage4, Image4, IOCryptoAcceleratorFamily, CoreAnalyticsFamily, IOStorageFamily |
| `com.apple.security.sandbox` (300.0, 1,078,586) | 10 | 2,965,069 | **sandbox, AppleMatch** (12,155); links AMFI |
| `com.apple.driver.AppleMobileFileIntegrity` (1.0.5, 414,903) | 7 | 1,642,018 | none (already prelinked, start skipped by 0106) |
| `com.apple.security.AppleImage4` (7.0.0, 316,853) | 4 | 1,025,132 | none (already prelinked, start skipped by 0106) |
| `com.apple.security.quarantine` (4, 52,236) | 11 | 3,017,305 | quarantine + sandbox + AppleMatch |
| `com.apple.AppleSystemPolicy` (2.0.0, 78,591) | 12 | 3,095,896 | ASP + quarantine + sandbox + AppleMatch |
| `com.apple.iokit.EndpointSecurity` (984,231) | 12 | 4,001,536 | ES + quarantine + sandbox + AppleMatch |
| AppleVirtIO + AppleVirtIOStorage | 11 | 2,973,906 | AppleVirtIO, AppleVirtIOStorage, IOSerialFamily |

`AppleSecurityExtension = true`: AMFI, Sandbox, Quarantine, AppleSystemPolicy, EndpointSecurity, AppleImage4,
Image4, CoreTrust. These are loaded by `KLDBootstrap::loadSecurityExtensions()` (`libsa/bootstrap.cpp:505-560`,
hooked at :162) from `mac_policy_initmach()` (`security/mac_base.c:365-378`), before `mac_late`.

### 2.2 Combined closures and the payload cap

| Root set | Modules | Exec bytes | Image bytes (no DtvGraphics) | Unresolved |
| --- | --- | --- | --- | --- |
| current (11 roots) | 33 | 11,355,989 | 75,022,336 | 0 |
| + APFS | 35 | 13,312,110 | 75,071,488 | 7 |
| + APFS + Sandbox/AMFI/Img4/Quarantine/ASP | 39 | 14,533,678 | 75,104,256 | 9 |
| **+ APFS + security + AppleVirtIO/Storage** | **42** | **15,033,470** | **75,202,560** | **9** |
| … + EndpointSecurity | 43 | 16,017,701 | 75,251,712 | 9 |
| … + AppleVirtualPlatform | 48 | 17,185,770 | 75,530,240 | 25 |
| the pivot without HFS+ | 41 | 14,627,118 | 75,202,560 | 9 |

- The image barely moves. Placement is per segment family, moved rigidly (`placement.rigid_move`), and
  the five families already span most of the collection:
  - `__PLK_TEXT_EXEC` 31.06 MB
  - `__PLK_LINKEDIT` 16.17 MB
  - `__PRELINK_TEXT` 7.09 MB
  - `__PLK_DATA_CONST` 5.75 MB
  - `__PRELINK_DATA` 1.38 MB
- With DtvGraphics (+~0.2 MB) the pivot payload is about **75.4 MB**. That is under the lab loader's
  **128 MiB** cap (134,217,728, the "13.5 route's 128 MiB-cap copy of the QEMU loader",
  `docs/facts.md:798`; `BOOTSIZE=134217728` sizes the card's FAT, `boot-card.sh`). It is over the
  repository loader's `PAYLOAD_MAX_SIZE 0x04000000` (64 MiB, `bootloader/include/payload.h:10`, Q135,
  `docs/open-questions.md:936-952`).
- Even the whole KC (81.7 MB) plus the kernel (12.5 MB) would stay under 128 MiB.
- No B/BL needs relocation (`branches.relocated 0`) and there are no class collisions.

### 2.3 What our kernel would leave unresolved (9 names) [measured, source]

| Name | Module | In xnu-12377 source? | Fix |
| --- | --- | --- | --- |
| `_xts_start`, `_xts_encrypt`, `_xts_decrypt`, `_xts_done` | apfs | yes: `libkern/crypto/corecrypto_aesxts.c`, built only `optional crypto` (`libkern/conf/files:102`); exported by `config/Private.arm64.MacOSX.exports:33-36`; BCM2712's `LIBKERN_BASE` is `libkerncpp config_blocks config_kec_fips zlib crypto_sha2`, no `crypto` (`config/MASTER.arm64.bcm2712:70`) | build the `crypto` option. These call through `g_crypto_funcs`, which corecrypto's start registers (`register_crypto_functions`), and that start is skipped today (the FIPS row of 0106). Or stand-ins that fail (only encrypted volumes use them) |
| `_cluster_update_range_with_callback` | apfs | **no** (xnu-13432 KPI) | must be implemented, not stubbed: APFS's cluster I/O likely calls it on writes [inferred] |
| `_vfs_context_ignores_content_protection`, `_vfs_context_is_strict_content_protection` | apfs | **no** | stand-ins in `osfmk/kern/dtv_kpi_stand_ins.c` (0129) answering "no" |
| `_task_get_sanitizer_config` | sandbox | **no** | stand-in (0129) |
| `_vnodeop_desc_name` | sandbox | **no** | stand-in returning the vnodeop descriptor's name (`vdesc_name`) |

The closure also binds kernel names that 0129 stands in for with "absent" answers. Once AMFI and
AppleImage4 really start, these must become real: `_query_trust_cache_with_length`,
`_csblob_get_cdhash_with_length`, `_match/_set_compilation_service_cdhash_with_length`,
`_unrestrict_local_signing_cdhash_with_length` and `_image4_v2_interface_register` with
`_image4_v2_load_diavlo_root_ca`, `_load_local_policy`, `_roll_nonce` and `_set_nonce_digest`
(`patches/0129-…:50-61`).

The closure further binds `_amfi_interface_register`, `_amfi_core_entitlements_register`,
`_img4_interface_register` (v1 too), `_load_trust_cache(_with_type)`, `_check_trust_cache_runtime_for_uuid`,
`_kernel_image4_storage_data`, `_kernel_image4_monitor_trap`, `_register_crypto_functions` and
`_mac_policy_register` (`scratchpad/an/names-sec.txt`, 2,192 kernel names bound in all).

### 2.4 Start-time blockers on our kernel [source, docs]

- **MAC policy name collisions.** `mac_policy_register` refuses a second policy of the same name with
  `EEXIST` (`security/mac_base.c:677-685`). Our kernel registers "Sandbox" (`bsd/kern/amfi_static.c:525`,
  patch 0048), "Quarantine" (`security/mac_dtv_quarantine.c:80`, 0115) and "AMFI"
  (`security/mac_dtv_amfi.c:97`, 0134), all at early boot. Apple's kexts would fail to register while
  ours are present.
- **AMFI interface double registration panics** ("AppleMobileFileIntegrity interface already set",
  `libkern/amfi/amfi.c:9-15`). Our static one registers at `bsd/kern/amfi_static.c:186`. The same holds
  for img4 (`libkern/img4/interface.c:12-17`).
- **Trust-cache runtime is compiled out for BCM2712.** `#if !defined(BCM2712)` around
  `trust_cache_runtime_init()` / `load_static_trust_cache()` (`osfmk/kern/startup.c:864-873`, patch 0018).
  The static trust cache comes from ADT `/chosen/memory-map` `TrustCache` (`bsd/kern/kern_trustcache.c:1167-1197`):
  the loader/`tools.payload` must place it. The IPSW carries
  `Firmware/141-12228-174.dmg.aea.trustcache` (443,569 B) and the cryptex's `141-12293-176.dmg.aea.trustcache`
  (3,503 B) [measured, `unzip -l`].
- **`__PLK_DATA_CONST` read-only before AMFI's start.** It becomes RNX in `arm_vm_prot_finalize`
  (`osfmk/arm64/arm_vm_init.c:1722`) from `machine_lockdown()` (`osfmk/arm64/machine_routines.c:572`,
  called at `osfmk/kern/startup.c:896`). Security extensions must therefore start before it. The
  security-debt row "AMFI's own start routine not called" records the panic seen when they did not
  (`m5-v21c`); the early-security-initializer path of 0038 (`libkern/c++/OSKext.cpp:8504-8540`) exists
  for that.
- **AppleImage4's start panics** on "failed to get previous splat manifest hash: 19" (security-debt row,
  patch 0106). Corecrypto's kernel FIPS POST fails (-2074, Q110, likely because the prelinker's PAC
  rewrite changes corecrypto's text, `docs/open-questions.md:433-441`). Both need answers before AMFI,
  CoreTrust and the XTS path work.

---

## 3. Retirements

"Obsolete" = the pivot removes its reason; it should leave once the replacing component is proved. "Must
be switched off" = it conflicts with Apple's component and has to go in the same step. "Stays" = still
needed.

### 3.1 Kernel patches

| Patch(es) | What | Verdict |
| --- | --- | --- |
| 0029, 0047, 0059, 0108 (`bsd/kern/amfi_static.c`, `iokit/Kernel/arm/DtvEntitlements.cpp`) | static AMFI interface, platform-binary policy "DarwinTV AMFI", csops XML entitlements, priv grant | **must be switched off** when Apple's AMFI starts (double `amfi_interface_register` panics) |
| 0048, 0116, 0135, 0136 (`amfi_static.c` "Sandbox") | Sandbox stand-in, sentinel sysctl, extension issue/consume tokens | **must be switched off** (EEXIST against Apple's "Sandbox") |
| 0115 (`security/mac_dtv_quarantine.c`) | "Quarantine" stand-in | **must be switched off** (EEXIST) |
| 0134 (`security/mac_dtv_amfi.c`) | "AMFI" syscalls stand-in (code requirement answered match) | **must be switched off** (EEXIST) |
| 0101 (`security/mac_dtv_rootless.c`, ADR 0017) | rootless check from `SF_RESTRICTED` | obsolete: Apple's Sandbox answers it; and `--restrict-system` / `tools.rootimage.restrict` with it |
| 0131 (`osfmk/ipc`) | check-in with no message filter | obsolete: Sandbox registers the filter |
| 0106 (`osfmk/kern/dtv_permissive.c`, `OSKext.cpp`, `ipc_init.c`) | rows: AMFI start skipped, AppleImage4 start skipped, corecrypto FIPS skipped, control ports | AMFI and Img4 rows: the pivot raises them (each needs its blocker of 2.4 fixed). FIPS row: stays until Q110. `ipc_control_port_options` row: unrelated, stays |
| 0018 (`startup.c`, `IOStartIOKit.cpp`) | trust-cache runtime skipped; IORTC wait skipped | trust-cache half: **reverted** (real trust caches). IORTC half: stays (no RTC) |
| 0129 (`dtv_kpi_stand_ins.c`) | 12 KPIs of xnu-13432 answered "absent" | **stays and grows**: real trust-cache/cdhash/image4-v2 bodies, plus the 5 new names of 2.3 |
| 0044 (`bsd/vm/vm_unix.c`), 0046 (`bsd/vfs/kpi_vfs.c`) | shared cache / files of a root built by a plain user | obsolete with Apple's volume (root-owned, cache cdhash in the cryptex trust cache, `vm_unix.c:1622-1640`) |
| 0049 (`dtv_disk` root hook + ROOTAUTH excuse), 0050/0061/0067/0079/0094/0117 (SD) | BSD disk and SD driver | QEMU: **unused** once the root is on virtio. Pi: the host stays, the BSD disk is replaced by an `IOBlockStorageDevice` (1.3). The ROOTAUTH excuse (`bsd_init.c:956-968`) must move to the new device or become a security-debt row |
| 0057, 0063, 0064, 0130 | RAM root rw, COW layer, mock rw | obsolete under QEMU (writes go to the disk; harvest reads the image); 0063 maybe kept on the Pi until SD writes exist |
| 0024, 0025, 0027, 0043 (mockfs, RAM-disk root) | early boards | unaffected (not this route's root) |
| 0065 (`vfs`: data-protection class answered done) | HFS+ has no content protection | likely obsolete on APFS [unverified: APFS on a VM without SEP, keystore of ours 0062] |
| 0058 (exchange for HFS's missing `rename_swap`) | HFS+ only | obsolete on APFS (APFS implements swap) [inferred] |
| 0083 | `ptrauth_disabled=1` only for arm64-labelled images | stays, dormant (no relabelled images any more) |
| 0082 | arm64e slice graded on a v8 host | **stays** (Apple's untouched arm64e binaries must exec) |
| 0084, 0088, 0089, 0091, 0092, 0099, 0123 (`osfmk/arm64/sleh.c`) | EL0 emulation of PAC/LDRAA/RCpc/DIT/SB | **stay** as the fallback (JIT, excluded libcorecrypto, LDRAA beyond simm9, v8.3+ words) |
| 0133 | SHA-3 emulation at EL0 | **stays** |
| 0085, 0127 | arm64e chained fixups / authenticated pointers slid without ptrauth | **stay** (data pointers, not code) |
| 0124, 0125, 0126 | 39-bit user space, 8 GiB shared region, zone VA | stay |
| 0062 `DtvKeyStore` | AppleKeyStore of ours | stays (Apple's `AppleVPKeyStore` needs `AppleVirtualPlatform`) |
| 0118, 0128, 0056/0073, 0103/0105/0132, 0060, 0109, 0114 | RTC calendar, diagnostics | stay |
| boot-uuid (`tools.payload --boot-uuid`), machine identifier | ADT values | stay (rows unchanged) |

### 3.2 Recipe, tools and lab edits

| Item | Verdict |
| --- | --- |
| `tools/pacstrip/cache.py` rewrite (`rewrite_cache`, `--ldraa`), `tools/pacstrip/codesign.py` (re-hash), `rewrite.py:mark_slice_arm64` (:325), `tools/rootimage/overlay.py`'s rewrite + ad hoc re-sign | **obsolete**: pages are rewritten after validation in the kernel. `census`/`layout_cache` survive as offline analysis, and possibly as the generator of an instruction-range side table (4.4) |
| `tools/rootimage/corecrypto.py` | obsolete; becomes the kernel's exclusion list (4.4) |
| `configs/macos-27/apple-signed-trees.txt`, `--apple-signed` | obsolete (everything stays Apple-signed) |
| `tools/rootimage/codeedit.py`, `--code-edits`, `configs/macos-27/lab/sepguard.edits` (Q157) | obsolete: the crash is the SecureToken context being NULL "on a root that is not APFS" (`docs/open-questions.md:1355-1380`), and code edits are impossible on Apple's untouched files anyway |
| `tools/rootimage/closure.py`, `configs/macos-27/{paths-core,include-trees,launchagents,fonts}.txt`, `mkroot-v14y` lists | obsolete (the whole System volume; `fonts=LATIN-33-LAB`, `icons/dmd/appexpt/designlib=TREES-LAB` tags go) |
| `tools/rootimage/owners.py`, `--owners` | obsolete for Apple's files (the volume carries them); may survive for lab-created Data directories |
| `tools/rootimage/datatemplate.py` (reconstructed dslocal node, Q139) | likely replaced by a real Data volume created on the host; keep until Q139 is settled |
| `--neutralise-endpointsecurity` (ADR 0015) | obsolete if EndpointSecurity is prelinked (+1 module, +0.98 MB, 0 new unresolved) |
| `--restrict-system`, `tools/rootimage/restrict.py` (ADR 0017) | obsolete |
| `--size`, `rootsize=10400M-LAB`, `dtvdisk=ramdisk`, `dtv_mock_rw=1`, `MEM=13`, `HARVEST` via RAM file | obsolete under QEMU (the disk image replaces them) |
| `--plist-edit` lab files (`push-off`, `loops-off`, `clocksyncd-off`, `nsurlsessiond`, `xprotectd`, `wallpaperagent`, `windowserver-debug`), `--account`, `--loginwindow-plist`, probes (`logread`, `sync`, `csprobe`, `sessionprobe`) | stay as lab inputs, now written into the Data volume, or as plist overrides where allowed (System is read-only and sealed or unsealed) |
| `tools/prelink --rewrite-pac`, `--data-word`s | stay (kexts run at EL1, no trap fallback there) |
| `scripts/build-kext.sh`, `DtvGraphics`, `DtvNullEthernet` | stay; the virtio class joins them (1.5) |

### 3.3 Security-debt rows (`docs/security-debt.md`)

| Row | Pivot outcome |
| --- | --- |
| EndpointSecurity boot task neutralised (ADR 0015) | raised if ES is prelinked and its boot task succeeds |
| rootless from `SF_RESTRICTED` (0101, ADR 0017) | raised (Apple's Sandbox) |
| AMFI start not called (0106) | raised once AMFI starts (blockers 2.4) |
| AppleImage4 start not called (0106) | raised once the splat-manifest question is answered |
| corecrypto FIPS skipped (0106) | stays (Q110) |
| entitlements without `CS_VALID` (0112) | already raised (0119); the pivot keeps `CS_VALID` by construction (4.4) |
| Quarantine stand-in (0115), AMFI syscalls (0134), Sandbox issue/consume (0135, 0136), check-in filter (0131) | raised (Apple's policies) |
| world-writable `/var/folders/zz` (`com.darwintv.usertemp.plist`) | to retest (likely the same; owner of the service unknown) |
| machine identifier, panic backtrace (0128), lab account, xprotectd no-relaunch | unchanged |
| new: unsealed System volume root accepted (if ROOTAUTH is excused) | to add if chosen (1.3) |

---

## 4. Kernel hook for the post-validation PAC rewrite

### 4.1 How a user code page is validated on this XNU [source]

- `vm_fault_internal` (`osfmk/vm/vm_fault.c:4806`) → `vm_fault_enter` (:4158) → `vm_fault_enter_prepare`
  (:3977). At :4082-4085 it calls `vm_fault_validate_cs` (:3260), which calls
  `vm_fault_cs_check_violation` (:2783).
  - If `vm_fault_cs_need_validation` (:2700-2745: user pmap, `object->code_signed`, not all-tainted, not
    validated or `wpmapped`) holds, it calls `vm_page_validate_cs` (:2831/:2834).
  - It then decides the violation: tainted, unsigned-exec (`!VMP_CS_VALIDATED && prot&EXECUTE`), NX, or
    immutable-written (:2873-2925).
  - A violation goes to `vm_fault_cs_handle_violation` (:2935) → `cs_invalid_page` (:2975;
    `bsd/kern/kern_cs.c:249`).
  - The page is then entered by `vm_fault_attempt_pmap_enter` (:3813) /
    `pmap_enter_object_options_check` (:3670). **That is where it becomes executable**: the prot carries
    `VM_PROT_EXECUTE` and the PTE loses UXN.
- `vm_page_validate_cs` (:9043) → `vm_page_validate_cs_fast` (bitmap/flags) or
  `vm_page_map_and_validate_cs` (:8975-9040).
  - That maps the page with `vm_paging_map_object` (`osfmk/vm/vm_pageout.c:9666-9688`). For a single page
    this is `phystokv()`, the **physical aperture**, RW on our kernel (no PPL/SPTM:
    `bsd/sys/code_signing_internal.h:43-57` gives `CODE_SIGNING_MONITOR 0`, prefix `xnu`).
  - It then calls `vm_page_validate_cs_mapped_slow` (:8905) → `cs_validate_page` (:8940;
    `bsd/kern/ubc_subr.c:6076`, `cs_validate_hash` :5838, `cs_validate_range` :6000). The result is set
    in `vmp_cs_validated/tainted/nx` (per 4 KiB sub-page under 16 KiB pages; `__ARM_16K_PG__` in
    `pexpert/pexpert/arm64/BCM2712.h:35`).
- **Validation happens once per page residency.** A validated page that is never write-mapped is not
  revalidated. If the page is reclaimed, the next fault pages it in again and validates it again.

### 4.2 Shared region (dyld cache) [source]

- `shared_region_map_and_slide` (`bsd/vm/vm_unix.c`) checks each file mapping with
  `ubc_cs_is_range_codesigned` when `cs_system_enforcement()` (:1835-1867). On error, under
  `XNU_TARGET_OS_OSX && __arm64__`, it accepts a cache whose cdhash is in a **Cryptex1BootOS/Static/Engineering
  trust cache** (:1599-1640), else requires root ownership (:1642-…; our 0044 bends that).
- `vm_shared_region_map_file_setup` (`osfmk/vm/vm_shared_region.c:1481`) maps every file-backed mapping
  **directly from the cache file's vnode pager** (`map_port = file_object->pager`, :1760; `mach_vm_map_kernel`
  :1832-1844) into the region's submap. The submap has CS enforcement on (:853-858).
- Text pages are validated at fault time like any file page (4.1): `object->code_signed` is set once
  dyld registered the cache's signature.
- Only slid data mappings get a pager: `shared_region_pager_setup` (:2738;
  `osfmk/vm/vm_shared_region_pager.c:1249`), where 0127 writes plain pointers.

### 4.3 The precedent to reuse: the apple_protect pager [source]

- `apple_protect_pager_data_request` (`osfmk/vm/vm_apple_protect.c:318`):
  - for each page, `vm_fault_page()` on the **source** object, i.e. the vnode object (:420-440);
  - `phystokv()` of source and destination (:501-505);
  - `vm_page_validate_cs_mapped(src_page, …)` on the pristine source (:511-516);
  - `UPL_SET_CS_VALIDATED/TAINTED/NX` copied to the destination (:520-525);
  - then per 4096 bytes either `bcopy` (outside the crypto range) or
    `pager->crypt_info->page_decrypt(src, dst, offset, crypt_ops)` (:541-590; the hook call is at :583).
- `struct pager_crypt_info { page_decrypt; crypt_end; crypt_ops; crypt_refcnt; }`
  (`osfmk/kern/page_decrypt.h`).
- `vm_map_apple_protected(map, start, end, crypto_backing_offset, crypt_info, cryptid)`
  (`osfmk/vm/vm_map.c:1298`) replaces an existing **executable** entry (it refuses a non-`VM_PROT_EXECUTE`
  entry, :1386-1391) with an `apple_protect_pager_setup` object (:1495). It maps over it fixed,
  overwriting even immutable/permanent entries (:1508-1530). Pagers are cached and shared across
  processes for the same backing object, offset and crypt_info (`cache_pager`, :1479).
- Callers today:
  - DSMOS segments in `mach_loader.c:2247-2279` (whose `page_decrypt` is a transform hook, the closest
    analogue);
  - `set_code_unprotect` (`mach_loader.c:3990-4090`);
  - `mremap_encrypted` (`kern_mman.c:1808-1880`).
- `CONFIG_CODE_DECRYPTION` is on for our kernel (`config_code_decryption` in `VM_BASE`,
  `config/MASTER.arm64.bcm2712:86`).
- Because the destination object is not `code_signed`, `vm_fault_cs_need_validation` does not revalidate
  it. The inherited `VMP_CS_VALIDATED` bit satisfies the exec check (:2911-2919), so **`CS_VALID` is kept
  and no page hash is ever recomputed.**

### 4.4 Proposed hook

- **Transformer.** `dtv_pac_page_transform(src, dst, offset, ops)` copies 4096 bytes, then rewrites
  32-bit words inside the instruction ranges of `ops`.
  - The word logic is `tools/pacstrip/rewrite.py` `classify_word` (:133) / `rewrite_word` (:181):
    `retaa/retab`→`ret`; `braa*`→`br`; `blraa*`→`blr`; `pacga`→`mov Xd,xzr`; `pac*/aut*/xpac*`
    register forms → `nop`; `ldraa/ldrab` with |offset| ≤ 255 → `ldur`/pre-index `ldr`; DIT/SSBS/TCO
    `msr`→`nop`, `mrs`→`mov xzr`.
  - The same decode exists in C in `osfmk/arm64/sleh.c` `dtv_emulate_pac_at_el0` (:1430-1590; classes
    :1196-1208; dispatch :1665-1676). Factor one table into e.g. `osfmk/arm64/dtv_pac.c`, used by both,
    so trap and rewrite cannot disagree.
  - Leave alone, as offline: `LDRAA_NO_EQUIV`, HINT-space PAC (NOP on the A76), and FJCVTZS/LDAPUR/STLUR/
    FCMLA/SHA-3. Those stay on the EL0 fallback (0084/0091/0099/0123/0133).
- **Insertion points**, each calling `vm_map_apple_protected(map, start, end, -1, &dtv_pac_crypt_info, CRYPTID_…)`
  for an executable mapping of a code-signed vnode whose slice is `CPU_SUBTYPE_ARM64E`:
  1. `map_segment` (`bsd/kern/mach_loader.c:2307`, enter at :2370): the main executable and dyld.
  2. `mmap` (`bsd/kern/kern_mman.c:279`, enter at :899) with `PROT_EXEC`: dyld's non-cache images.
  3. `mprotect` adding `PROT_EXEC` to a file mapping (`kern_mman.c:1163` → `mach_vm_protect` :1276;
     `vm_map_protect` `osfmk/vm/vm_map.c:5801`).
  4. `vm_shared_region_map_file_setup` after `mach_vm_map_kernel` (`osfmk/vm/vm_shared_region.c:1832-1844`)
     for each mapping with `sms_max_prot & VM_PROT_EXECUTE`. This happens once per cache: the pager is
     shared by every process of the region.
- **Instruction ranges (data-in-code).** A `__TEXT` segment holds `__cstring`, `__const`,
  `__unwind_info` and `__eh_frame` in the same pages, so rewriting every word would corrupt data that
  happens to match (e.g. `0xDAC1xxxx`). The offline tool rewrites only `S_ATTR_PURE/SOME_INSTRUCTIONS`
  sections (`rewrite.py:266` `_parse_sections`; for the cache `cache.py:418` `_parse_image_sections`,
  :558 `_with_stub_ranges`, :719 `_rewrite_ranges`).
  - In the kernel, for files: read the slice's load commands via the cs_blob's `csb_base_offset`
    (registered by `F_ADDFILESIGS_RETURN` before dyld's mmap) and cache the ranges on the blob.
  - For the cache: parse `dyld_cache_header` and each image's header at map time (thousands of images).
    Alternatively load an offline side table (ranges only, no Apple bytes) keyed by the cache UUID; it
    could come from `tools.pacstrip.cache.layout_cache` (`cache.py:691`).
- **Exclusions.** Keep libcorecrypto (`libcorecrypto`, `_noasm`, `_trace`: `__text`, `__auth_stubs`)
  pristine. Its FIPS self-test MACs its own mapped code: a rewritten copy exits 230
  (`tools/rootimage/corecrypto.py` docstring). Those words go to the EL0 trap as today.

### 4.5 Pitfalls

- **Unified buffer cache.** Never rewrite the vnode object's page in place. `read()`, `mmap(PROT_READ)`
  and `F_NOCACHE` reads served from resident pages (patch 0117's Security.framework hashing) would see
  rewritten bytes and break userland signature checks. The pager gives a separate copy for X mappings
  only.
- **Reclaim and re-fault.** Pager pages are clean and never written back. On reclaim they are
  re-requested, the source page is re-faulted and revalidated, and the rewrite runs again. The rewrite
  must be deterministic, which it is.
- **Copy-on-write and debuggers.** Writing into a text page (`mach_vm_protect(VM_PROT_COPY)`,
  breakpoints) copies the rewritten page. The copy loses the validated bit and is tainted or killed under
  CS enforcement, exactly as on Apple's kernels (`CS_DEBUGGED` rules unchanged).
- **`cs_invalid_page` and tainting.** Bits come from the pristine source, so a tampered file still taints.
  Nothing calls `cs_invalid_page` for our rewrite. The 0112 failure mode (rewritten cache with stale
  hashes) disappears without the offline re-hash.
- **Split words.** None: instructions are 4-byte aligned, and `page_decrypt` works on 4096-byte chunks,
  a multiple of 4.
- **Mappings that become executable later.** `mprotect` to X; `vm_map_remap` of an X region
  (dyld's `map_with_linking_np` uses the dyld pager, `vm_dyld_pager.c:973`, for data only);
  `vm_shared_region` re-slide (`reslide`). Each path that creates an X entry over a file object must go
  through the hook, or the page reaches EL0 unrewritten and every PAC word traps (correct but slow).
- **JIT** (`MAP_JIT`, anonymous): JavaScriptCore on arm64e emits PAC instructions. They stay on the trap
  fallback.
- **Kernel side.** Kexts are prelinked offline (`--rewrite-pac`). There is no EL1 trap path for PAC
  (`handle_uncategorized` panics on an undefined kernel instruction, `sleh.c:1659`).
- **Performance.** One extra 16 KiB copy and a 4,096-word scan per text page-in. That is small beside a
  disk read. Text pages are shared across processes through the cached pager.

---

## 5. Disk space

### Measured on 2026-12-15

- Host `df -g`: 26 GiB available on `/System/Volumes/Data`. The caller's figure was ~22 GiB.
- Lab total `~/dev/darwintv-apple`: 119 GiB.
  - `macos27/work`: 44 GiB. The kept roots are `root-sys-v14y.img` 10.9 GB, `v11` 10.1 GB, `v13f` 10.1 GB
    and `root-sys/root-sys-v6.img` 7.9 GB, which must not be deleted (memory rule). `root-rd-v1.dmg` is
    1.26 GB.
  - `macos27/extract`: 16 GiB, of which the decrypted DMGs `dec/141-12228-174.dmg` are 14,289,993,728 B
    and `dec/141-12293-176.dmg` 2,894,069,760 B. Both are **raw APFS containers** (`NXSB` at 0x20).
  - `macos27/ipsw`: 24 GiB (25.6 GB IPSW).
- Volume usage: system "Macintosh HD" at `/private/tmp/m27os` uses 13,376,352 KiB (12.76 GiB) of a
  13,955,072 KiB container, unsealed, unencrypted. The cryptex `FizzB26B131.arm64eSystemCryptex` uses
  2,674,260 KiB (2.55 GiB), sealed.
- Lab rules: `boot-card.sh` stops QEMU under `MINFREE_GB=12`; `NEXT_TASK.md` asks ≥ 31 GiB free before a
  boot.
- Today each boot also creates a memory-backend RAM file the size of the guest (13 GiB, holding the
  10.4 GB root). The host swaps several GB on top of that.

### Estimate for the new lab

| Piece | Fresh copy | APFS clone route |
| --- | --- | --- |
| System volume | 13.4 GB | 0 (clone of `dec/141-12228-174.dmg`) |
| Cryptex | 2.7 GB (as a volume, or as `os.dmg` in Preboot) | 0 as a second virtio disk cloned from `dec/141-12293-176.dmg`; 2.9 GB if copied into Preboot |
| Container growth, Data/Preboot/VM volumes, account, lab files | 0.3–1 GB | 0.3–1 GB (`diskutil apfs resizeContainer`/`addVolume` on the attached clone writes metadata only) |
| Per boot (logs, caches, dyld closures, swap files in VM) | 0.5–3 GB | same, in a `cp -c` clone of the base |
| RAM file | gone (no RAM disk to harvest) | gone |
| **Total new** | **~17–18 GB + per-boot** | **~0.5–4 GB + per-boot** |

- **The fresh-copy route does not fit.** `asr restore` into a new GPT sparse image leaves about 26 − 18 =
  8 GB, under `MINFREE_GB=12`. It would only fit after freeing space the author must approve, such as the
  24 GiB IPSW (re-downloadable) or the 17 GB decrypted DMGs once copied.
- **The clone route fits:**
  1. `cp -c dec/141-12228-174.dmg base.img`, which is instant and free.
  2. Extend the file sparsely (`truncate -s 48g`).
  3. Attach it raw on the host (`hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount`) and grow
     the container.
  4. Add Data (role D), Preboot (B) and VM (V) volumes, then lay in the lab's Data inputs.
  5. Per boot, `cp -c base.img m27-bNN.img`. QEMU writes it raw, and the harvest attaches it read-only on
     the host.

  A whole-disk APFS container (no GPT) is matched by `AppleAPFSContainerSchemeWholeDisk`.
  `dec/*.dmg` must then be kept. Deleting them would free little, since the blocks are shared.
- **qcow2 with a backing file** gives the same economy. The harvest then needs `qemu-img convert`, which
  temporarily writes a full raw copy, so raw plus APFS clones is better on this macOS host.
- **Sparse caveats.** Raw files on APFS stay sparse only until written; a sparse file never shrinks
  without guest TRIM (virtio `VIRTIO_BLK_F_DISCARD`, later). The VM volume's swap files and logd's store
  are the main growth: cap them, as the lab caps daemons.
- Without the RAM disk, `MEM` can drop from 13 to about 6–8 GiB [inferred]. That reduces host swap,
  though Q130's memory pressure was measured with the RAM disk.

---

## Appendix: commands run (read-only)

- `python -I scratchpad/an/list_kc.py` lists the KC's `__PRELINK_INFO` (236 entries) into `kc.json`.
- `python -I scratchpad/an/closures.py` runs `resolve_closure`/`choose_placement`/`emit(allow_missing=True)`
  in memory for 16 root sets into `closures-all.json`. The "alone" sets show placement only: their emit
  refused the Libm data word.
- `python -I scratchpad/an/names.py …` lists the kernel names bound by the pivot closure into
  `names-sec.txt`.
- Also run:
  - `qemu-system-aarch64 --version | -M help | -device help`;
  - `diskutil info`/`apfs listSnapshots` on the mounted volumes;
  - `unzip -l` of the IPSW;
  - `df`, `du`, and `strings` of the KC.
