# Roadmap

> **2026-12-20:** the macOS 27.2.1 route has reached the desktop on the board ([`STATUS.md`](STATUS.md)); what comes next is
> in [`NEXT_TASK.md`](NEXT_TASK.md). The text below dates from 2026-12-15 and is kept as the record of the plan. The branch
> `macos-27` it names is this repository's `main`.

Status as of 2026-12-15, darwin-pi5. The repository was imported on 2026-12-11 from DarwinTV
at commit `4b3aaca` to carry the macOS route on its own
([ADR 0016](docs/decisions/0016-a-repository-for-the-macos-route.md)); DarwinTV, the tvOS 16.6
port on the same board, is paused and keeps the tvOS route. A milestone is done only when its exit
criterion is reproducible by someone else. The journal of every run on the bench is
`HIL_JOURNAL.md`; the kernel's patches are `patches/` (0001 to 0136), their plan
`docs/patches.md`. **The 13.5 route is frozen at its QEMU state**
([ADR 0022](docs/decisions/0022-macos-27-on-xnu-12377-on-a-branch.md), tag `macos-13.5-frozen`);
the next route is macOS 27.2.1 on `xnu-12377.121.6`, on the branch `macos-27`.

## Where it stands

On a stock Raspberry Pi 5 (4 GB, rev 1.1, EEPROM untouched but for `BOOT_ORDER`), from the network
and the microSD card: XNU `xnu-8796.141.3` with our patches (0001–0119) runs on **four CPUs**, and
the **macOS 13.5 route is frozen at its QEMU state** — under QEMU, on our own kernel, the login
window and an open session (2026-12-13): the user `dtv` logged in, `WindowServer`, the Dock, the
Finder, the menu bar and the desktop picture drawn, the walls Q120 to Q129 answered, Q130 (memory
pressure) open. On the real board the route stands at two verified points: a root of macOS 13.5
out of the card to a shell (2026-12-11, 05:52) and the multi-user boot of the same card running
**twenty `launchd` boot tasks before it stops at `EndpointSecurity`** (2026-12-11, 06:13,
`logs/uart_20261211-061256.log`). What the 13.5 route did not reach on the board: no frame on
HDMI from macOS, no GPU path through Mesa's `v3d`, no USB input, and the image finished by hand
(`root-mac-v54.img` changed in place) rather than by the recipe. The platform underneath is
proven: the loader, the card's driver, Apple's HFS+ as a root, and the GPU through Mesa (gates G2a
and G2b, 2026-12-08), which renders into the IOSurfaces on the V3D 7.1's interrupts.

**The next route, macOS 27.2.1 on `xnu-12377.121.6` (branch `macos-27`, 2026-12-15):** under QEMU, on
our kernel built from source, a root made by the recipe boots to the session of uid 501: `loginwindow` goes to
the end of the automatic login and `Dock`, `Finder`, `SystemUIServer`, `ControlCenter` and `WallpaperAgent` live
under uid 501 with one pid each and no crash (`m27-b87`). No desktop is drawn yet (Q168: under TCG the session's
agents have not drawn by T+35), so B1 to B4 of the desktop are open; the work is paused since 2026-12-15
(`NEXT_TASK.md`). The Pi 5 has not been booted on this route.

## Milestones

### The platform (verified, came with the import)

| Milestone | Status | Exit criterion |
|---|---|---|
| M0 — Reference | done (2026-12-05/06) | QEMU `raspi4b`, `virt`, `virt` with a device tree; IPSW tooling, ADT writer, payload packer, HIL bench |
| M1 — Hello UART | done (2026-12-05) | the loader's banner on the Pi 5's UART; network boot by TFTP from the PiKVM |
| M2 — XNU console | done (2026-12-06, 09:43) | XNU's banner and a shell on the Pi 5's UART |
| M3 — Interrupts | done (2026-12-08) | GICv2: the timer, the console's receive, the card's, the GPU's; IPIs |
| M4 — Root from the card | done for reading (2026-12-07) | an HFS+ root on the card mounts on the board and `launchd` starts; writes and speed remain (gate G3f) |
| M5 — The GPU (G2a, G2b) | done (2026-12-08) | CoreAnimation draws through a Metal device of ours over Mesa's `v3d`, on HDMI |
| M6 — SMP | done (2026-12-08) | `cpus=4` stable on the board, 600 s |
| M7 — The rest of the hardware | proposed (ADR 0014) | gates G3a to G3g below |

### The macOS route (M0 to M6 done under QEMU; the 13.5 route frozen, the board's half not run)

| Milestone | Status | Exit criterion |
|---|---|---|
| macOS M0 | done (2026-12-10) | the PAC rewriter tested and reproducing the report's counts; a rewritten macOS 13.5 binary accepted under QEMU |
| macOS M1 | done (2026-12-10) | the rewritten shared cache mapped; `/bin/ls` of 13.5 prints; Apple's `launchd` of 13.5 is pid 1 to a root shell |
| macOS M2/M2r | done (2026-12-10) | multi-user boot measured; the FIPS wall answered (the rewrite was the cause); the wall moved to `EndpointSecurity` |
| macOS M3 | done (2026-12-11) | Q106 closed; patch 0093; the card of macOS; on the board, a root of 13.5 out of the card to a shell (05:52) and twenty boot tasks stopping at `EndpointSecurity` (06:13) |
| macOS M4 | done (2026-12-11) | Q108 closed; a kernel variant at the macOS kext ABI boots to a shell; `tools/prelink/` written and its closures measured |
| macOS M5 | done under QEMU (2026-12-11) | M4's gate passed (macOS's own HFS+ mounts the root on the padded kernel, `quota` in); the multi-user boot past `EndpointSecurity` with 57 services and ten minutes stable; five walls written, the fifth (`launchd` refuses event streams: `rootless_check_trusted` is `ENOSYS` without Sandbox) a decision |
| **macOS M6** | **done under QEMU (2026-12-13); the board not run** | ADR 0017 answered Q109; patches 0101 to 0119; the login window and an open session (the user `dtv` logged in; `WindowServer`, the Dock, the Finder, the menu bar, the desktop picture drawn); Q120 to Q129 answered; patch 0119 reverts 0112; Q130 (memory pressure) open; the image still finished by hand, not by the recipe |

**The 13.5 route is frozen at that state** (ADR 0022, 2026-12-13; tag `macos-13.5-frozen`): no new
features on it, only document fixes on `main` until the next route replaces it.

## The next route's first steps (ADR 0022's Consequences, in order)

On the branch `macos-27` (the kernel tree `third_party/xnu` on `darwintv-12377`, cut from `xnu-12377.121.6`),
for macOS 27.2.1 (26B131); on the branch the macOS kernel variant is the only kernel:

1. **Measure macOS 27's cache** (this Mac's 27.0.1, then 27.2.1's): the shared region it asks for
   against `xnu-12377`'s 6 GiB, the sub-caches and slide info version 5, and the instructions the
   A76 lacks (`fcmla`, `fjcvtzs`, `pacga`, `CNTVCTSS_EL0`/`CNTPCTSS_EL0`, `SB`, SHA3's
   `EOR3`/`BCAX`/`RAX1`/`XAR`, SME).
2. **Build Apple's `xnu-12377.121.6` without our patches**, in Apple's VMAPPLE configuration (the board's
   configuration is ours, added by our patches), and count what breaks.
3. **Rebase the patches in three groups**: boot and board, memory and VM, then the macOS variant's
   policies; dormant or superseded patches are dropped rather than carried.
4. **Teach `tools.pacstrip.cache` the new layout** and the prelinker macOS 27's kernel collection.
5. **Boot under QEMU to the shell, then to `WindowServer`**, with the recipe carrying the image
   changes the 13.5 route made by hand (the path list, the Data template's directories, the
   LaunchAgents, the power and jetsam settings, `--sleep-disabled` and `--host-time`). *Reached
   2026-12-14 to 2026-12-15 (`m27-b4` to `m27-b87`): `WindowServer` presents frames, the login window
   starts its agent, the automatic login verifies the password and opens the session, whose agents live;
   the desktop is the next step (L9's eighth increment, Q168).*

ADR 0021's proof-of-concept criteria move to this route: an image made end to end by the recipe,
booted on the Pi 5 to the user's session on HDMI, drawn by the GPU through Mesa's `v3d`, driven by
a USB keyboard and mouse (G3d), up 30 minutes with no crash of `WindowServer` or of the session's
agents, `make check` passing and every relaxation in force in `docs/security-debt.md`.

## Gates

### The platform's gates

Gates G2a and G2b are passed and consolidated (2026-12-08; [ADR 0013](docs/decisions/0013-g2b-metal-through-gallium.md)):
the GPU renders into the IOSurfaces (28 → 56 swaps a second), the scaler copies by the TFU, the
GPU's jobs end on its interrupts, Mesa's CLIF decoder reads V3D 7.1, and the kernel runs on four
CPUs (patches 0074–0081).

**Gates 3: the rest of the hardware** ([ADR 0014](docs/decisions/0014-pcie-and-rp1.md), proposed;
the author decides D1 and D2 before G3a starts):

| Gate | Criterion | Budget (sessions) | First step |
|---|---|---|---|
| **G3a — RP1 read** | the kernel reads RP1's configuration space (`1de4:0001`), maps BAR1 and reads the chip id `0x20001927`; no write to RP1 | 1 | `DtvPCIe`, built in; `pciex4_reset=0` in the bench's `config.txt` |
| **G3b — an interrupt of RP1** | `mip0` and RP1's MSI-X set for one line; one interrupt taken through the GIC | 1 | `irq-bcm2712-mip.c` and `drivers/mfd/rp1.c` read |
| **G3c — Ethernet** | a DHCP lease from the bench and a `ping` answered | 2 | RP1's Cadence GEM as an `IOEthernetController` |
| **G3d — USB, the keyboard** | a key of a USB keyboard reaches the interface | 3 | a study first: Apple's `IOUSBHostFamily` with an xHCI of ours; the cache has no xHCI driver |
| **G3e — sound on HDMI** | `mediaserverd` up with an output on HDMI | a study first | the BCM2712's HDMI audio |
| **G3f — the card by DMA** | ADMA2 and high speed, the root read well above 4 MiB/s | 1 | the SoC's SDHCI (0050) |
| **G3g — USB mass storage** (amendment of 2026-12-10) | a USB SSD enumerated on RP1's xHCI, its capacity read, a sustained read measured | after G3d's study | the mass-storage class over the stack G3d chose |

### The tvOS route's gates

G1c (a frame of Apple's tvOS interface on HDMI) and the setup wall behind it (Q40) stayed with
DarwinTV when the repository split; DarwinTV's archive holds them.

## Known issues and small tasks, in no order

- **HDMI at ten frames a second**: `DtvFramebuffer` copies the presented frame into the loader's
  framebuffer by the CPU, ten times a second unless `dtvfb_hz` says otherwise; the GPU could
  present (a TFU copy, or the scan-out of the surface itself).
- **The scaler's default** (the author's): with four CPUs the TFU gives 52.9 swaps a second and
  the CPU's copy 55.3; 0077 keeps the TFU; `dtvscaler_gpu=0` keeps the CPU.
- **The cost of coherence**: 16.6 MB of cache cleaned and invalidated per submission for an
  imported target (about 0.9 GB/s at 56 frames a second).
- **The TFU's own 8 ms** for a raster copy of 8 MB; a blit by the GPU's render pipeline may be
  faster.
- **The console's receive buffer** (0042) still relies on masking the CPU's interrupts; its direct
  FIFO read with four CPUs is not proven.
- **With several CPUs**, each idle entry flushes the data cache by set and way; no `CPU_OFF`, no
  sleep.
- **`cpus=4` in the bench's payloads**: opt-in today; the next payloads should carry it.
- **The card driver** reads one block at a time, at 4.01 MiB/s, and writes nothing; DMA, high
  speed and the measure of Q85 remain (gate G3f).
- **The ADT's `pcie2` node** (registers, `mip0`, interrupts) comes with G3a, as `gpu` came with
  0078.
- **On the frozen 13.5 route**: Q130 (jetsam kills daemons and the Dock in loops under memory
  pressure in the 10 GiB guest) is open; the image is still finished by hand (`root-mac-v54.img`
  changed in place), not end to end by the recipe; the relaxations of ADR 0019 in force are the
  rows of [`docs/security-debt.md`](docs/security-debt.md).

## Deliberately deferred

- High memory above 4 GB (the board has 4 GB; the window stops below the peripherals' hole).
- The Bluetooth and the Wi-Fi of the board: after G3, their bus not yet read.
- Training the link to RP1 ourselves (ADR 0014, point 1), until inheriting it is not enough.
- An SSD as the boot medium: USB mass storage (gate G3g, after G3d) or NVMe on the PCIe
  connector; the card remains the medium of the experiments until it hinders
  ([ADR 0014](docs/decisions/0014-pcie-and-rp1.md), amendment of 2026-12-10).

## Non-goals

- Apple ID, iCloud, the App Store, Apple's activation servers: nothing of darwin-pi5 talks to
  them.
- Distributing Apple firmware or userland.
- A graphical macOS by rewriting Apple's binaries without record: every rewrite is measured,
  audited and logged; security relaxations happen only under the permissive development profile
  of [ADR 0019](docs/decisions/0019-permissive-development-profile.md), each a row of
  [`docs/security-debt.md`](docs/security-debt.md).
