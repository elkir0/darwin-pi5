# Architecture decision records

An ADR records a decision that is expensive to reverse. Add one when you change the target,
the boot medium, the test strategy, the XNU pin, or the legal boundary.

| ADR | Decision |
|---|---|
| [0001](0001-fresh-repo.md) | Fresh repository; pinned XNU + patches, not a fork |
| [0002](0002-pinned-xnu-and-patches.md) | Pin `xnu-8796.141.3`; carry a patch series |
| [0003](0003-target-appletv5-3-tvos-16.md) | Target Apple TV HD / tvOS 16.6 |
| [0004](0004-qemu-first.md) | QEMU before hardware |
| [0005](0005-update-workflow.md) | File-based updates, not reflashing |
| [0006](0006-large-image-boot.md) | Block-backed large images; RAM disk for bring-up |
| [0007](0007-test-strategy.md) | Test pyramid; hardware smoke; UART fallback |
| [0008](0008-ethernet-first.md) | Ethernet/TFTP as the primary hardware loop |
| [0009](0009-bcm2712-backport.md) | Backport BCM2712 to `xnu-8796.141.3`; 16 KiB pages; GICv2 first |
| [0010](0010-port-from-the-ecosystem.md) | Port the patches of `ios-sweet` and the others instead of deriving them; supersedes point 4 of 0001 |
| [0011](0011-the-root-for-tvos-two-roads.md) | The root for tvOS: Apple's own kexts prelinked behind gates first; the HFS+ root of 0010 kept whole until B2 passes |
| [0012](0012-resume-behind-two-gates.md) | The work resumes behind two exit gates: Apple's userland drawn by the processor, then the GPU through Mesa; a local `BNCH` |
| [0013](0013-g2b-metal-through-gallium.md) | Gate G2b: a Metal device of ours through Gallium, on HakiOS's first generation |
| [0014](0014-pcie-and-rp1.md) | The rest of the hardware: the PCIe of the BCM2712 and RP1 behind it, one gate at a time (proposed; amended 2026-12-10: an SSD as a boot medium later, the card meanwhile) |
| [0015](0015-endpointsecurity-boot-task-neutralised-locally.md) | The `EndpointSecurity` boot task neutralised locally on the macOS route, until the durable road is ready |
| [0016](0016-a-repository-for-the-macos-route.md) | A repository of its own for the macOS route, imported from DarwinTV with a fresh history |
| [0017](0017-rootless-check-answered-from-sf-restricted.md) | macOS's rootless check answered from `SF_RESTRICTED` alone, in the kernel variant, until the real Sandbox policy is loaded |
| [0018](0018-windowserver-display-through-apple-graphics-families.md) | WindowServer's display through Apple's own graphics families, prelinked, under subclasses of ours |
| [0019](0019-permissive-development-profile.md) | A permissive development profile on the macOS route, behind a switch, written in a debt table and raised later |
| [0020](0020-our-kexts-linked-at-their-final-addresses.md) | Our kexts on the macOS route: built here, linked by Apple's linker at their final addresses, placed by `tools/prelink` |
| [0021](0021-macos-13-5-proof-of-concept-then-a-current-macos.md) | macOS 13.5 to a working proof of concept, published on GitHub, then frozen; the next route on macOS 27, or 26 without 27's XNU source |
| [0022](0022-macos-27-on-xnu-12377-on-a-branch.md) | The 13.5 route frozen at its QEMU state; the next route is macOS 27 on `xnu-12377`, on the branch `macos-27` (amends 0021) |
| [0023](0023-whole-system-on-apfs-apple-security-pac-after-validation.md) | The whole macOS system on APFS, Apple's security kexts on our kernel, the PAC rewrite after validation; the neighbours' code reused and credited (amends 0022) |
| [0024](0024-an-installer-factory.md) | An installer factory: a kit without anything of Apple's, refused as a whole otherwise; a disk made on the user's Mac, without root |

## Template

```markdown
# ADR NNNN — Title

- **Status:** proposed | accepted | superseded
- **Date:** YYYY-MM-DD
- **Deciders:** ...

## Context
...
## Decision
...
## Consequences
...
## Alternatives considered
...
```
