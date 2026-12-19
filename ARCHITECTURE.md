# Architecture

## Target

The project's target is **macOS 13.5's userland** — `launchd`, `WindowServer`, the desktop — on
XNU `xnu-8796.141.3` built from source for the Raspberry Pi 5 (BCM2712). The repository was
imported on 2026-12-11 from DarwinTV, the tvOS 16.6 port on the same board, which is paused;
[ADR 0016](docs/decisions/0016-a-repository-for-the-macos-route.md) records the split. The
platform below (loader, boot chain, memory layout) is DarwinTV's, verified on the board, and
carried over unchanged.

## Design principles

1. **Fresh repository, pinned upstreams.** The project is not a fork of XNU or of another port.
   Apple's source is fetched at a tag; our changes live in `patches/`.
2. **Serial first, display later.** Every milestone must be observable on the 3-pin debug UART.
3. **QEMU before hardware.** The loader and kernel changes are exercised under QEMU `raspi4b`
   (and `virt` for generic ARM64) before touching the Pi 5.
4. **No Apple binaries in git.** IPSWs, kernelcaches, device trees and userland are fetched or
   extracted locally; `.gitignore` and CI enforce it.
5. **One logical change per patch.** Patches are reviewable and rebasable.

## Components

| Component | Responsibility | Milestone |
|---|---|---|
| `bootloader/` | EL3/EL2→EL1, PL011 console, FDT parse, ADT + `boot_args`, jump to XNU | M1–M2 |
| `patches/` | XNU board config, platform expert, GICv2, timer, PL011, SDHCI, GPU, the macOS kext-ABI variant | M2–M6 |
| `tools/adt/` | Host-side Apple Device Tree writer, shared with tests | M1 |
| `tools/ipsw/` | List/extract local IPSW entries | M0 |
| `tools/payload/` | Payload packer/inspector and the loader-side format | M1 |
| `tools/pacstrip/` | Rewrites the arm64e PAC encodings of macOS 13.5's binaries and dyld shared cache | macOS M0–M1 |
| `tools/rootimage/` | The versioned recipe of the macOS 13.5 root image | macOS M2r |
| `tools/cardimage/` | The whole-card image of macOS (MBR, FAT32 `BOOT`, HFS+ root), filled by `scripts/mkcard-macos.sh` | macOS M3 |
| `tools/prelink/` | Our `__PLK_*` prelinker for macOS kext closures | macOS M4 |
| `tools/gpu/` | The GPU through Mesa: dtvdrm, `libdtv-air`, the Metal bundle | G2a–G2b |
| `tools/qemuboot/` | The QEMU `virt` boot runner of the macOS route: pack a payload, boot it, pump the UART, record provenance | macOS M5 |
| `tools/qemufb/` | Reads the QEMU guest's framebuffer from the file that backs its RAM | macOS M5 |
| `tools/dyldcache/` | Reads Apple's split dyld shared cache to place crash and sample addresses in images and resolve exports | macOS M5 |
| `tools/kexthdr/` | Generates at build time the declarations of the Apple kext classes our kexts subclass, and checks a built kext against them | macOS M6 |
| `kexts/` | Our kexts of the macOS route (`DtvGraphics`), built here and linked by `ld -kext` at their final addresses, placed by `tools/prelink` (ADR 0020) | macOS M6 |
| `configs/pi5/` | `config.txt`, serial settings, wiring | M1 |
| `configs/macos-root/` | The overlay files the recipe lays into the macOS root image (our LaunchDaemons, the loginwindow preferences) | macOS M5 |
| `hil_tools/` | The HIL bench harness: power, UART, screen and deploy, over SSH and the PiKVM API | M0–M1 |
| `docs/` | Hardware facts, boot flow, research notes, ADRs | all |

## Boot chain

```text
BCM2712 boot ROM
  └─ SPI EEPROM bootloader (rpi-eeprom)
      └─ reads config.txt from the FAT boot partition
          └─ loads kernel8.img at 0x200000, DTB address in x0
              └─ TF-A BL31 runs at EL3, drops to EL2
                  └─ darwin-pi5 bootloader
                      ├─ parks secondary cores
                      ├─ parses the firmware FDT (/memory)
                      ├─ copies the XNU Mach-O to 0x03000000 + 0x4000
                      ├─ writes the ADT and boot_args behind the kernel
                      └─ EL2 → EL1, x0 = boot_args, jump
                          └─ XNU → platform expert → bsd_init
```

## Memory layout (first boot)

| Region | Address | Notes |
|---|---|---|
| Loader | `0x00200000` | Pi 5 `kernel_address`; must end before `0x03000000` |
| XNU base | `0x03000000` | the page below the image; XNU maps its image in 32 MiB blocks, so it must sit in a block the way the kernel's link base does (`0xfffffff007000000`) |
| XNU Mach-O header | `0x03004000` | the first bytes of `__TEXT`, 16 KiB above the base |
| ADT | after the kernel | page-aligned |
| `boot_args` | after the ADT | `topOfKernelData` = end |
| RAM window | `0x03000000` … min(RAM, 4 GB) | cap below the BCM2712 peripheral hole |
| Debug UART | `0x107d001000` | PL011, not RP1 |
| GIC-400 | `0x107fff9000` / `0x107fffa000` | GICD / GICC |
| microSD | `0x1000fff000` | SDHCI `sdio1` |

## Why the kernel window is capped

The BCM2712 `soc` block is mapped at `0x10_7c000000`, about 65.9 GiB — above the 16 GiB maximum
RAM (`0x4_0000_0000`), so it is not a RAM conflict. The first boot caps the kernel window at 4 GiB
as a conservative bring-up choice pending the firmware `/memory` dump; high memory is a later
patch. This is a `C` fact in `docs/facts.md`.

## Why not a fork

See [`docs/decisions/0001-fresh-repo.md`](docs/decisions/0001-fresh-repo.md).
