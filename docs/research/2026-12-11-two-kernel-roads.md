---
title: Two kernel roads to macOS on the Pi 5 — Apple's binary vma2 kernel and our source-built XNU
date: 2026-12-11
kind: research
sources: this repository (the XNU tree at xnu-8796.141.3 and its patches, the M3 note, the bench logs); Cam396/ProjectMalum at a927bb6 (public, read-only clone, never executed) and its docs/MACOS-27-PI5-PORTING-GUIDE.md; the macOS 13.5 (22G74) restore image on the bench Mac
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# Two kernel roads to macOS on the Pi 5

Two projects run Apple's userland on the same board from opposite ends of the kernel.
[ProjectMalum](https://github.com/Cam396/ProjectMalum) runs **Apple's binary kernel**: the
`kernelcache.release.vma2` of macOS 27.2.1, the kernel of Apple's virtual machines, patched at fixed
addresses and fitted to the board by an EL2 stub and kexts linked by address. DarwinTV runs **XNU
built from source** (`xnu-8796.141.3`) as an embedded kernel for the BCM2712, with 94 patches and
in-tree drivers, under the userland of tvOS 16.6 and, since mission M1, of macOS 13.5. This note
compares them without taking a side, then names what they share and the path it suggests to a
graphical macOS. The cold summary: **each road solved the half the other has not.**

## Evidence on each side

- [VERIFIED: `logs/uart_20261211-055243.log`, `logs/uart_20261211-061256.log`] DarwinTV: the root
  of macOS 13.5 boots from the card on the board to a shell; multi-user, `launchd` runs twenty boot
  tasks and stops at `EndpointSecurity`.
- [VERIFIED: `STATUS.md`, `HIL_JOURNAL.md` of 2026-12-08] DarwinTV, tvOS route: `backboardd`
  composes tvOS's boot screen through our Metal device on Mesa's `v3d`, drawn by the GPU on HDMI.
- [VERIFIED: [M4](2026-12-11-m4-macos-kext-abi.md), commit `a6e93f1`] DarwinTV, since M4: a kernel
  variant at macOS's kext ABI (patches 0095 to 0097) boots under QEMU to a shell on a root that needs
  no prelinked kext, and `tools/prelink` lays macOS kexts into it (the `EndpointSecurity` closure:
  18,088 sites, 0 names unresolved). Its gate — macOS's own HFS+ mounting the root — is not passed:
  the second boot stops on the closure's shared `__LINKEDIT`, not backed by physical memory.
- [CLAIM: Cam396, the porting guide and the README] Malum: macOS 27.2.1 to a desktop, an APFS volume
  group on the card, four cores, 7.45 GB. No log is public: `logs/` and `evidence/` are excluded by
  `.gitignore`, `main` has not moved since 2026-12-09 16:01 UTC, and the two "proofs" are PNGs
  (its tree, read on 2026-12-09). Class C.

## The comparison

| Criterion | Binary `vma2` (Malum) | Source XNU (DarwinTV) |
|---|---|---|
| Kernel, kexts and userland agree | **by construction**: APFS, AMFI, Sandbox, EndpointSecurity are Apple's own, at their ABI | **they diverge**: the vtable ABI and the exports (Q107; answered by M4's variant), and the user address space — 63 GiB in an embedded build against 128 TiB on macOS [VERIFIED: `osfmk/mach/arm/vm_param.h:135-139`], which our multi-user log shows as `malloc: nano zone abandoned due to inability to reserve vm space` |
| The A76 is ARMv8.2 without PAC | the kernel **and** every kext are arm64e: all of it translated, at EL1 too (static rewrite plus trap-and-patch) [CLAIM: the guide] | the kernel is built plain arm64, nothing to translate; only Apple's userland and prelinked kexts are rewritten (`tools.pacstrip`) |
| Fitting the board | binary patches at fixed addresses of one build, an EL2 stub, kexts linked by address (`gen_vma2_kpi.py`) | source patches (`patches/`), drivers in the tree |
| Debugging | blind: no symbols, no rebuild | full: `printf`, symbols, rebuild |
| Updates | every macOS release moves every address | frozen at 13.5 by our patches; newer published sources exist (`xnu-12377`, macOS 26, `third_party/xnu-deps/NOTES.md`) |
| Security subsystems | AMFI kept enforcing by rewriting pages after validation [CLAIM: the guide]; corecrypto's FIPS integrity check **patched out** [CLAIM: the guide] | no AMFI yet; the FIPS POST **passes** on Apple's own corecrypto, the missing instructions emulated (`docs/research/2026-12-10-m2r-review.md`) |
| File system | APFS native [CLAIM] | HFS+; macOS's own kexts wait on the prelinker of M4 passing its first gate |
| Graphics | a Metal device partly stubbed, the AIR compiler not wired into the runtime (its tree, read on 2026-12-09) | a Metal device over Mesa's `v3d`, proven for CoreAnimation on tvOS 16.6, which is Darwin 22 like macOS 13.5 |
| Evidence | none public | a UART capture behind every milestone |

**The binary road's strengths are real**: the walls of M3 and M4 — EndpointSecurity, AMFI, APFS — do
not exist there, the userland is current, and `vma2` is Apple's most generic platform (GIC, PL011,
PSCI, 16 KiB pages). **Its weaknesses are structural**: one build, no fix at the source, a PAC
translation at EL1, a security check removed, graphics stubbed, and nothing shown.

**The source road's strengths are real too**: a native kernel we can read, change and debug, evidence
at each step, and the GPU stack that works. **Its weakness is structural**: the kernel is built as an
embedded platform and carries macOS. Every wall of M3 and M4 is a symptom of that; M4's road (a′)
fixes three of them (vtables, containers, exports) in a build variant, not the address space, and
how many more exist is not known.

## A middle road the XNU tree already holds

- [VERIFIED: `makedefs/MakeInc.def:32`, `:62`; `pexpert/pexpert/arm64/VMAPPLE.h`;
  `config/MASTER.arm64.MacOSX`] `xnu-8796` carries a **`VMAPPLE` machine configuration** — the source
  of the `vma2` kernel — and a macOS master configuration. A macOS-platform kernel of ours, built from
  `VMAPPLE`, would remove the whole embedded-against-macOS class at its root (vtables, exports,
  address space, Apple's kexts at their native ABI) while keeping the source.
- [VERIFIED: `VMAPPLE.h`] What it assumes and the board lacks: `HAS_GIC_V3` (the BCM2712 has a
  GIC-400; we have `pe_gicv2.c`), `CPU_HAS_APPLE_PAC` with `HAS_PARAVIRTUALIZED_PAC` (a hypercall,
  `osfmk/arm64/arm64_hypercall.c`), `-march=armv8.5a` (the A76 is v8.2), `USE_APPLEARMSMP`.
- [SPECULATION: untested] Two risks: our 94 patches are written against the embedded BCM2712
  configuration, and a macOS arm64 kernel normally loads its kexts from a fileset, not from the old
  `__PLK_*` segments our prelinks use. The first test is one build of `VMAPPLE` as it is, then a
  count of what breaks.
- [VERIFIED: `unzip -l` of `UniversalMac_13.5_22G74_Restore.ipsw`] The restore image on the bench
  holds **`kernelcache.release.vma2`** (18,030,318 bytes) beside the `mac13g`/`mac14g` caches: the
  binary road, at our userland's own version. Our root on Apple's kernel would be an **oracle** —
  it would say which walls come from our kernel and which from the board — and a fallback if the
  source road stalls.

## Where the two roads converge

1. **A GPU stack that does not depend on the kernel.** The AIR→NIR→V3D compiler and the Metal device,
   over a narrow and stable kernel interface, serve both roads. It is the critical path to anything
   graphical, and ours is proven on tvOS; macOS 13.5 is the same Darwin 22. Still to show:
   `WindowServer` on that device.
2. **Translation that leaves security on.** Malum rewrites a page after AMFI has validated it; M2r
   showed that emulating, rather than rewriting, keeps FIPS's integrity check passing. Together: Apple's
   signed bytes and Apple's trust cache untouched, translation done in the kernel after page
   validation. A source kernel can implement it cleanly, it answers AMFI and FIPS at once, and it
   survives a macOS update, since no binary is rewritten or re-signed. Whether it fits the project's
   security rule is the author's decision.
3. **Apple's `vma2` as an oracle**, above.
4. **Board facts at register level** (RP1, xHCI, the RTC, SD high-speed, the GEM): both projects are
   MIT, and these facts hold whatever the kernel.
5. **Evidence discipline**: UART captures and reproducible recipes are what make either road
   checkable.

## A resilient path to a graphical macOS

*Amended the same day: the author allowed road (c) as a local workaround
([ADR 0015](../decisions/0015-endpointsecurity-boot-task-neutralised-locally.md)), which puts the
measurement of the later walls ahead of the durable road instead of behind it.*

1. **Measure past `EndpointSecurity` now**, on the current kernel with the boot task neutralised:
   the volume model (`mount-phase-2`, the Data volume), the daemons that need it, and whether
   `WindowServer` starts and what it asks of a GPU. This sizes the walls that decide whether a
   desktop is reachable.
2. **`WindowServer` on the Metal device carried over from tvOS**, first under QEMU with `softpipe`,
   then on the board with `v3d`: **the first macOS frame on HDMI drawn by V3D**.
3. In parallel, the durable road: pass M4's gate (macOS's own HFS+ through `tools/prelink`, past the
   unbacked `__LINKEDIT`), and, with `third_party/xnu` free, build `VMAPPLE` as it is and count what
   breaks, to choose between the embedded kernel fixed symptom by symptom and a macOS base.
4. Then the exit of ADR 0015: the `EndpointSecurity` closure prelinked, with code signing answered by
   translation after validation in the kernel (the author's decision on security), and the
   neutralisation removed.
5. APFS, or HFS+ with a shim for the volume group, as step 1 shows it needs.

At every step, the tvOS route stays the non-regression reference and `vma2` the oracle.

## What this note does not claim

- That Malum boots macOS 27 on a Pi 5, or that it does not: nothing public can decide it.
- That `VMAPPLE` builds on this bench, or that it can be fitted to the BCM2712 at a known cost.
- That Apple's `vma2` of 13.5 runs on the A76 or under QEMU without the work Malum describes.
- That translation after validation is acceptable under `AGENTS.md`'s security rules: it is the
  author's to decide.
