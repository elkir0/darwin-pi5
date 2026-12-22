# ADR 0023 — The whole macOS system on APFS, Apple's security kexts on our kernel, the PAC rewrite after validation

- **Status:** accepted (2026-12-15, the author). Amends point 4 of
  [ADR 0022](0022-macos-27-on-xnu-12377-on-a-branch.md) (the other projects' code is reused, credited, not
  only read). Replaces, phase by phase, the minimal root of the macOS 27 route and the stand-ins it needed;
  [ADR 0015](0015-endpointsecurity-boot-task-neutralised-locally.md) and
  [ADR 0017](0017-rootless-check-answered-from-sf-restricted.md) end with the phases that make them useless.
- **Date:** 2026-12-15
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

From 2026-12-14 16:46 to 2026-12-15 13:45 one agent session (ZCode, GLM-5.4) booted `m27-b65` to `m27-b87`
under QEMU and made about sixty commits: the session of uid 501 of macOS 27.2.1 opens on our kernel and its
agents live without a crash, but nothing is drawn (`NEXT_TASK.md`, Q168). The author paused it for its token
cost. Read again on 2026-12-15, the walls it lifted fall in five classes:

| Origin | Walls (boot) |
|---|---|
| The minimal root: its closure follows code, not data | Cocoa, DiskManagement, StorageKit (b66-b67); SecurityAgent's 18 bundles (b68); SF Symbols (b72); AvatarKit and VFX (b74); the system accounts' homes (b76); ContainerManagerCommon, CoreDuet (b79); ExtensionFoundation (b85); fonts, `.appexpt`, dmd's models, the icons' frameworks (b86) |
| HFS+ instead of APFS | opendirectoryd dies on "SecureTokens … requires APFS" (b75; `sepguard.edits`, Q157) |
| The offline PAC rewrite and our stand-ins | authd refuses an ad hoc SecurityAgent (b69); AMFI's syscall 102 has no policy (b77, patch 0134); the Sandbox stand-in's extensions (patches 0135, 0136) |
| The hardware and our device tree | SHA-3 on the A76 (b73, patch 0133); `/chosen/boot-uuid` (b70-b72) |
| The QEMU lab | the screen saver without input (b78); SkyLight's countdown under TCG (Q153); the slow session (b87) |

About two thirds of them come from the method, not from the board. Two neighbouring projects do not meet
them:

- **Project Malum** (`Cam396/ProjectMalum`, MIT) boots Apple's `vma2` kernelcache of 26B131 on a real Pi 5 to
  the desktop on HDMI, with Apple's APFS system volume, Apple's AMFI and Apple's trust caches; it was
  reproduced by two other people on 2026-12-15.
- **The OnePlus Pad 2 Pro port** (`yzddmr6/onepluspad-2pro-macos`, BSD-2-Clause-Patent, XNU patches
  APSL-2.0) boots macOS 27.3 to the desktop on `xnu-12377.121.6` — our tag — with Apple's Sandbox, AMFI,
  AppleImage4 and Quarantine kexts relinked against their kernel and Apple's system volume as the root.

The same reading found 693,492,097 `braa`/`brab` traps in `m27-b87` (2,395,889 `retaa`/`retab`): the
stub islands of the dyld cache were never rewritten (fixed offline in `b0440f4`, not yet measured at boot).

Three read-only studies of 2026-12-15 back this decision:
[Malum](../research/2026-12-15-pivot-malum.md), [the OnePlus port's security kexts, APFS root and
collection](../research/2026-12-15-pivot-oneplus.md), and [our side of the pivot](../research/2026-12-15-pivot-ours.md).
They found, among the rest: Malum's macOS 27 code rewrites PAC by trapping the first use and patching the
shared physical page in place with `cs_validate_page`'s taint ignored (userland FIPS then fails and
`cc_fips_test` is replaced); its earlier design, documented but not published, rewrote in `vm_fault` after
validation (on a Pi 5: traps 76.2 M → 464 k, cold boot to WindowServer > 300 s → 136 s). Our XNU already
has the pattern for that, the apple_protect pager. Under QEMU our kernel drives no disk (the root is a RAM
disk), and neither QEMU nor the card publishes an `IOMedia`, which APFS needs.

The author, on 2026-12-15: « moi je suis OK on doit mettre tout le system sur APFS ça nous simplifiera la
vie. le reste aussi on reprend ce qui marche sur les projets voisins et on adapte à notre noyau » ; « on écrit
notre propre réécriture après validation et on reprend de Malum ce qui peut l'être » ; on Malum's author:
« on utilise ses travaux tout en les lui attribuant ».

## Decision

1. **The root is Apple's whole system, on APFS.** The OS container of the 27.2.1 restore image, as Apple
   ships it — the System volume, Data, Preboot (the OS and App cryptexes unpacked under
   `Preboot/Cryptexes`), VM, one volume group — built on the host from an APFS clone of the decrypted image,
   never a copy. The System volume is mounted unauthenticated (it is the restore image's unsealed volume):
   that is a relaxation of ADR 0019, one row. The minimal HFS+ root, its closure lists (`include-trees`,
   `fonts`, `apple-signed-trees`) and its lab edits stop growing now and are retired once gate G1 passes.
2. **A block device of ours under APFS.** An `IOBlockStorageDevice` of ours publishes the disk to Apple's
   `IOStorageFamily`: a virtio-mmio block device under QEMU first, then the card on the board (SDHCI with
   ADMA2 and writes, Malum's register logic credited) or a USB SSD. The RAM-disk root (patches 0049, 0057,
   0063, 0064, 0130) is retired under QEMU after G1.
3. **Apple's security kexts on our kernel.** `com.apple.filesystems.apfs`,
   `com.apple.security.sandbox`, `com.apple.driver.AppleMobileFileIntegrity`,
   `com.apple.security.AppleImage4`, `com.apple.security.quarantine` and the Dataless compressor are
   prelinked on our kernel by our prelinker, which learns corecrypto's FIPS re-seal after our rewrite, a
   per-kext slot rebind and interior pointer targets. The kernel gets the KPI layer `xnu-12377` lacks for
   them (the OnePlus port's `k27_compat` set and series #31, #33, #43, ported with `Upstream:` lines).
   Apple's trust caches (from the restore image) and ours are merged into static module 0 and placed by
   the loader in `/chosen/memory-map/TrustCache`. Our stand-ins are switched off when the matching Apple kext
   is in the image, then removed: AMFI (0029, 0047, 0059, 0108, 0134), Sandbox (0048, 0101, 0116, 0131,
   0135, 0136), Quarantine (0115).
4. **The PAC rewrite is ours, in the kernel, after validation.** A pager on the model of XNU's
   apple_protect pager validates Apple's page and gives executable mappings a copy with the PAC words of its
   instruction ranges rewritten, through one decode table shared with the EL0 emulation (patches 0084,
   0099, 0123). It is inserted where a file mapping becomes executable: `map_segment`, `mmap` and `mprotect`
   with `PROT_EXEC`, and the shared region's executable mappings. Apple's files and signatures stay
   untouched; libcorecrypto stays pristine and trapped (its FIPS self-test hashes its own code). The offline
   rewrite of the root is retired once gate G2 passes; the prelinker keeps `--rewrite-pac` for the kexts.
   Malum's macOS 27 method (rewrite the shared page in place, taint ignored) is not adopted.
5. **The neighbours' work is reused and credited.** Code of Project Malum and of the OnePlus Pad port is
   taken and adapted, each file or patch with an `Upstream:` line (project, commit, licence) and the README's
   credits; GPL code is read, never copied. Collaboration with Malum's author is welcome; anything posted on
   his repository needs the author's go.
6. **Unchanged:** our XNU built from source, macOS 27.2.1 on `xnu-12377.121.6` (ADR 0022); relaxations only
   through ADR 0019, each with its row — the unauthenticated root (`rootauth=0`, `lp-sip1`) and the Sandbox
   answer of series #110 are new rows; Malum's fixed key-store key is not adopted without its own decision;
   no Apple bytes in the tree; patches numbered and exported. The EL0 fallbacks, patch 0133 (SHA-3),
   `boot-uuid`, `DtvGraphics` and `DtvNullEthernet` stay.

## Consequences

The route is cut into phases, each closed by a gate under QEMU unless it says otherwise:

| Phase | Work | Gate |
|---|---|---|
| P1 | Prelinker: FIPS re-seal, `--rebind`, interior pointer targets, the new roots | the closure builds; corecrypto's seal checked by an independent computation; the unresolved names are the nine of [our study](../research/2026-12-15-pivot-ours.md) |
| P2 | Kernel KPI layer: 0129's answers made real, the five missing names, series #31, #33, #43, the `crypto` option | the kernel builds; the prelinker reports no unresolved name; a boot of the old root does not regress |
| P3 | The disk and the boot data: virtio-mmio block device, the APFS disk recipe by clone, `/chosen` (`root-matching`, `boot-uuid` of the volume group, `owner-preboot-uuid`, `boot-manifest-hash`, `crypto-hash-method`), the merged trust cache, `tools.qemuboot --disk` | **G1:** Apple's APFS kext mounts the System volume from the virtio disk as the root and `launchd` reaches a shell (stand-ins on, PAC by traps) |
| P4 | The PAC pager | **G2:** the G1 boot with its PAC traps down by 95 % or more, no code-signing kill, corecrypto's userland self-test passing |
| P5 | Apple's AMFI, AppleImage4 and trust caches: trust-cache runtime on (0018 narrowed), the AMFI stand-ins off, AMFI's start order measured | **G3:** Apple's "AMFI" policy registered, our AMFI stand-ins off, `loginwindow` up |
| P6 | Sandbox and Quarantine: #110's rebind, their stand-ins off | **G4:** the session of uid 501 opens as in `m27-b87`, without patches 0115, 0131, 0135, 0136 |
| P7 | The desktop under QEMU | B1 to B4 of `NEXT_TASK.md` |
| P8 | The board: the card (ADMA2, writes) or a USB SSD under APFS, HDMI, the GPU path, USB input | ADR 0022's proof-of-concept criteria |

G4 was reached under QEMU on 2026-12-22 (`m27-sec-12`, `dtvapplesec=63`, SIP on), then with Apple's
`EndpointSecurity` and `AppleSystemPolicy` too (`m27-sec-21`, `dtvapplesec=255`), without
`ipc_control_port_options=0`. The board runs it since `m27-hw-128`, the same day. `dtv_permissive=1` is
still in the boot line ([facts](../facts.md)).

- P1, P2, the disk device, the disk recipe, the boot data and P4 are independent and go to fleet workers in
  parallel (briefs under the lab notes (not published)); the boots, the gates and the review of every
  diff stay with the supervising session.
- The lab needs little disk: the APFS base is a clone of the decrypted image (about 0.5 to 4 GB of its own),
  each boot a clone of the base, and without a RAM disk the 13 GiB RAM file of each boot goes away.
- Until G2, every PAC word of Apple's userland traps: the G1 boot is slow on purpose and only measures the
  root.
- The board's 4 GB is a known risk for a whole macOS 27 (Malum runs on 8 GB).
- A boot of the APFS route is not comparable to `m27-b87`'s; the old route's last state stays tagged by its
  commits and `NEXT_TASK.md`'s archive.

## Alternatives considered

- **Keep the minimal root and lift its walls one by one:** about two thirds of the walls of `m27-b65` to
  `m27-b87` came from it; rejected by the author for its cost.
- **Apple's `vma2` kernelcache, translated, as Malum does:** fastest to the desktop, but not a kernel built
  from source, which is this project's difference; rejected.
- **Malum's macOS 27 PAC method** (trap, then rewrite the shared physical page in place, taint ignored):
  breaks userland FIPS and rewrites pages other cores may be running; rejected for the pager.
- **The offline rewrite kept, with our cdhashes in the trust cache:** fewer kernel changes, but Apple's
  signatures and the code-identity checks (`anchor apple`) would rest on our trust cache; kept as the
  fallback if P4 stalls.
- **Apple's `AppleVirtualPlatformPCIE` for Apple's virtio:** 25 modules and 8 unresolved names; an ECAM
  PCI bridge of ours, which would bring Apple's virtio block, input and network, is a later step, not the
  first disk.
