# darwin-pi5

**The macOS 27.2.1 desktop on a Raspberry Pi 5, on an XNU kernel built from source.**

darwin-pi5 builds Apple's open-source XNU (`xnu-12377.121.6`) with the patches of this repository for the Raspberry Pi 5
(BCM2712), and runs macOS 27.2.1's userland on it, its desktop drawn by the Pi's GPU through Mesa. Many pages were written
along the way and speak of an earlier route (macOS 13.5 on `xnu-8796.141.3`, frozen under QEMU, or tvOS 16.6) or of the
branch `macos-27`, which is `main` here: their date says which.

## Start here

- [Status](status.md) — what exists, what is blocked, the task queue.
- [Canonical facts](facts.md) — addresses, clocks, versions, sources, confidence.
- [Open questions](open-questions.md) — what is unknown and how to test it.
- [AI handoff](ai-handoff.md) — how to continue without guessing.
- [Getting started](getting-started.md) — build the loader and wire the serial console.
- [Raspberry Pi 5 hardware](hardware/pi5.md) — addresses, UART, boot configuration.
- [Boot flow](boot-flow.md) — firmware → loader → XNU → userland.
- [Building XNU](building-xnu.md) — macOS/GitHub Actions, pins, patches, payload.
- [The restore image (IPSW)](ipsw.md) — the restore images, their roles and commands.
- [Patch plan](patches.md) — the XNU series and dependencies.
- [Test rig](hardware/test-rig.md) — fill in the actual hardware.
- [Safety](safety.md) — 3.3 V, EEPROM recovery, known-good slots.
- [Initial survey](research/2026-11-08-initial-survey.md) — the research that motivated the project.
- [Decisions](decisions/0001-fresh-repo.md) — why this is a fresh repo and not a fork.
- [ADR 0016 — a repository for the macOS route](decisions/0016-a-repository-for-the-macos-route.md) —
  the import from DarwinTV on 2026-12-11.

## The shape of the project

```text
Pi 5 firmware → darwin-pi5 loader → XNU (patched xnu-12377.121.6)
                                      ├─ PL011 console
                                      ├─ GIC-400 + architectural timer
                                      ├─ USB SSD, APFS root
                                      └─ launchd → WindowServer (macOS 27.2.1)
```

## What we do not do

- We do not distribute Apple firmware, IPSWs, kernelcaches, device trees or userland.
- We do not bypass activation or DRM. Security subsystems are relaxed only under the permissive
  development profile of [ADR 0019](decisions/0019-permissive-development-profile.md), each listed
  in [the security debt](security-debt.md).
- We do not pretend the Pi 5 is a Mac to Apple's servers: nothing the image runs talks to them.

See [the restore image (IPSW)](ipsw.md) for the legal and practical boundaries.
