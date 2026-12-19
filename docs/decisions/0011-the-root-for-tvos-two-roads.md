# ADR 0011 — The root for tvOS: Apple's own kexts behind gates, the HFS+ root kept whole

- **Status:** Superseded by ADR 0016 (the tvOS route is paused; this repository is the macOS route); before: proposed; applied as gated experiments since 2026-12-06, for the author to confirm or revert
- **Date:** 2026-12-06
- **Deciders:** the agent that executed step C of `NEXT_TASK.md`, which asked for the study before the choice

## Context

ADR 0010, point 5, copies the system volume of tvOS 16.6 into an HFS+ root of our own.
Before the first daemon of Apple runs, that road needs HFS+ with rights and writes, AMFI with
entitlements, AppleKeyStore, a sandbox policy, a block driver and a root image whose owners a
plain user cannot write on the bench Mac: 97 per cent of the entries are root:wheel.

[The study of 2026-12-06](../research/2026-12-06-tvos-root-two-roads.md) measured the other road,
the one UniXNU walks:

- The kernelcache of tvOS 16.6 is a static prelink of 150 kexts, in the format that the kit
  XnuPrelink (BSD-2-Clause-Patent) takes without a KDK.
- Every kernel symbol that the kexts of an APFS root set import is exported by our kernel, by name.
- What is missing is small and known: two exports, a packer and a loader that accept a segment
  below the header, the trust cache guard of patch 0018 reversed, and a block driver.
- The kernelcache was built from `xnu-8796.143.1`, not from our pin `xnu-8796.141.3`: a tag that
  is not published, three exported functions apart, and layouts behind `com.apple.kpi.private`
  that nothing can check but a boot.

## Decision

1. **Road B is tried first, as gated experiments.** A gate that fails stops it; a gate that
   passes opens the next one.
   - B0, on the host: the kit's two patches ported, the kernel built, the kit emitting a kernel
     prelinked with the APFS root set.
   - B1, under QEMU: packer and loader take that kernel; it boots on the RAM-disk root and a
     security extension loads.
   - B2, under QEMU: a block driver for the disk of QEMU; the IPSW's own system image is the
     root, through Apple's APFS.
   - B3, on the bench: the same on the Pi 5, with the upper memory bank (Q37) and the SDHCI driver.
2. **Road A stays the plan of record until B2 passes.** None of its patches is dropped, and
   ADR 0010, point 5, is amended, not superseded. The day B2 passes, a new ADR replaces it.
3. **The rules do not move.** No Apple binary enters the repository: the prelinked kernel is
   built outside it, as the IPSW is kept outside it. Nothing talks to Apple's servers, and
   nothing is written to make Apple's activation pass: Apple's AMFI and trust caches run as they
   are, and what blocks on activation is written down, not bypassed.
4. **The pin stays `xnu-8796.141.3`** (ADR 0010, point 6). The drift to `143.1` is a measured
   risk, carried by the gates and by Q42.

## Consequences

- If B2 passes, the plan of `docs/patches.md` loses HFS+ and the stand-ins that Apple's kexts
  replace; the root pipeline of `tools/rootfs/` is not written.
- If a gate fails, Road A starts where the study left it: HFS+ first, and a root image made in a
  Linux VM, since a plain user cannot preserve the owners.
- The first result costs B0, a build and one run of the kit on the host.

## Alternatives considered

- **Stay on Road A only:** rejected for now; it is six ports and a root pipeline before the first
  line of Apple's `launchd`.
- **Drop Road A for Road B:** rejected; the drift of the kernel and the closed AMFI are not
  measured until a boot.
