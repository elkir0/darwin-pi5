# ADR 0014 — The rest of the hardware: the PCIe of the BCM2712 and RP1 behind it, one gate at a time

- **Status:** proposed (2026-12-08), for the author; amended on 2026-12-10 (an SSD as a boot medium, last section), D1 and D2 still open
- **Date:** 2026-12-08
- **Deciders:** the author; written by the agent of the session "DarwinTV Pi5 bringup"

## Context

Gate G2b is passed and consolidated (patches 0074 to 0081): the GPU renders the boot screen of tvOS
16.6 into its IOSurfaces, on its interrupts, with four CPUs. What the kernel drives on the Pi 5 is
the SoC's own: the console, the GIC, the timer, the SD card (by PIO, 0049 to 0079), the GPU, the
framebuffer the loader hands over. Everything else on the board is behind PCIe: **RP1**, the
southbridge of the Pi 5, holds the Ethernet, the two USB controllers (the keyboard), the GPIO, and
more (`docs/research/2026-12-06-pi5-storage-pcie-rp1.md`, section 3.6). The bench reaches the board
only by the firmware's network boot and the UART.

What is known (sources in `docs/facts.md` and the research note):

- The root complex `pcie2` (`brcm,bcm2712-pcie`) at `0x10_00120000`, a link of four lanes to RP1,
  PCI device `1de4:0001`. RP1's registers are reached through its BAR1; Linux maps RP1's space
  (PCIe `0x0`, `0x410000` bytes) at CPU `0x1f_00000000`. RP1's own map: SYSCFG `0x8000`, CLOCKS
  `0x18000`, ETH_IP `0x100000` (a Cadence GEM), PCIE_APBS `0x108000` (its interrupt control),
  USBHOST0 `0x200000` and USBHOST1 `0x300000` (two DWC3 xHCI), DMA `0x188000` (research note, 3.3).
- RP1's 61 interrupts are MSI-X writes to `0xff_fffff000`, routed by the controller's third inbound
  window to `mip0` (`0x10_00130000`), which raises GIC SPIs 128 to 191, edge-triggered; Linux's
  `drivers/mfd/rp1.c` reads the chip id `0x20001927` at BAR1 + 0, then enables each line at BAR1 +
  `0x108000` (research note, 4.7, 5.1, 5.2). Ethernet would be SPI 134, USB0 SPI 159 (B: inferred).
- **New on 2026-12-08** (`docs/facts.md`, "PCIe 2 with `pciex4_reset=0`"): the firmware enumerates
  RP1 itself (`PCIe scan 00001de4:00000001`, `RP1_CHIP_INFO 20001927`) and boots by RP1's Ethernet;
  with the documented line `pciex4_reset=0` in `config.txt` it no longer resets the controller before
  the OS: at the handoff the link is up (`DL_ACTIVE`, `PHYLINKUP`) and PERST# released. Its windows
  are those of the default (outbound 0: PCIe `0x80000000` to CPU `0x1c_00000000`, 1 GiB); where it
  placed BAR1 is not read. Without that line the link is down at the handoff, and Linux brings it
  up with two reset controllers, the PHY's calibration and a training of the link (research note,
  section 4): some 3,540 lines on the path to RP1, plus the generic PCI and MSI code.
- **What tvOS brings** (the kernelcache of tvOS 16.6, `kernelcache.release.j42d`): the families
  `com.apple.iokit.IOPCIFamily`, `IONetworkingFamily`, `IOSkywalkFamily`, `IOUSBHostFamily` and
  `IOHIDFamily` are in it, with Apple's drivers for the A8 (`AppleEmbeddedUSBHost`,
  `AppleSynopsysOTGDevice`, `AppleBCMWLANCore`); **no xHCI driver** (`AppleUSBXHCI*` absent): the
  Apple TV HD has none. The kit of ADR 0011 prelinks kexts of that cache (HFS+ and its decompressor
  since G1a), so Apple's families can come in the same way, and our drivers subclass them.
- QEMU has neither the BCM2712's controller nor RP1. As for the card and the GPU, the hardware layer
  of each driver is built on the host against a fake (`tests/dtv_sdhci_host.c`,
  `tests/dtv_v3d_host.c`), QEMU proves that a machine without the hardware loses nothing, and the
  board is where the hardware answers.

## Decision

1. **Inherit the link first.** The netboot trees of the bench carry `pciex4_reset=0` in their
   `config.txt` (a documented option of the bootloader; the EEPROM is not touched), and the first
   driver reads the link the firmware left, its windows and RP1's BAR1, before it writes anything.
   Training the link ourselves (Linux's sequence) is a later gate, needed only if inheriting fails or
   a reset of RP1 is needed at run time.
2. **One gate at a time, in this order**, each with its measured criterion, its budget in sessions,
   QEMU for non-regression and a host test of every hardware layer:

   | Gate | What passes it | Budget |
   |---|---|---|
   | **G3a, RP1 read** | A driver of ours, `DtvPCIe` (built in, `BCM2712`), checks the link is up before any access (an access without link aborts the CPU: `pcie-brcmstb.c`), reads RP1's configuration space through the controller (`1de4:0001`, its class, the BARs the firmware assigned), maps BAR1 through the firmware's outbound window, and reads RP1's chip id `0x20001927` and platform word. No write to RP1. | 1 |
   | **G3b, an interrupt of RP1** | `mip0` programmed, RP1's MSI-X table and its interrupt control at BAR1 + `0x108000` set for one line; one interrupt of RP1 (the Ethernet MAC's on the link to the PiKVM) taken through `mip0` and the GIC and counted. | 1 |
   | **G3c, Ethernet** | A driver of RP1's GEM: the link to the PiKVM, a DHCP lease from the bench's `dnsmasq`, and the board answers a `ping` from the PiKVM; then a log or a file pulled over the network. | 2 |
   | **G3d, USB, the keyboard** | One of RP1's xHCI controllers up, a USB keyboard enumerated, and a key pressed on it reaching `backboardd` (`IOHIDEventSystem`). The keyboard is plugged by the author. | 3 |
   | **G3e, sound on HDMI (Q61)** | Not RP1: the HDMI audio of the BCM2712 and what `mediaserverd` asks of the HAL (its plug-in `VirtualAudio` faults, Q61). Its own study and ADR before work. | study first |
   | **G3f, the card by DMA** | Not RP1: the SoC's SDHCI by ADMA2 and in high speed (the card's M4), the root read faster than 4 MiB/s. | 1 |

   A gate not passed in its budget stops its line and is reported with where it stands, as ADR 0012
   does for gates 1 and 2.
3. **Sources.** Linux (GPL) is read, never copied: `drivers/pci/controller/pcie-brcmstb.c`,
   `drivers/irqchip/irq-bcm2712-mip.c`, `drivers/mfd/rp1.c`, `drivers/net/ethernet/cadence/macb*`,
   `drivers/usb/dwc3`, fetched into `third_party/refs/linux-rpi-f8b81668/` beside the parts already
   there; every register cites its line, as `dtv_v3d_hw.c` does. RP1's datasheet (Raspberry Pi,
   "RP1 peripherals") is the primary source where it says more than Linux.
   ProjectMalum (MIT) has drivers of RP1's GEM and xHCI and of the SDHCI by ADMA2, for Apple's
   kernelcache: a second reference, read and never trusted, its results being maintainer-reported.
   What it gives G3d (three xHCI ring rules and a test of the ring's wrap) was read from its tree on
   2026-12-10 (a reading kept in DarwinTV's archive).
4. **Where the drivers sit** is decided at each gate's start, with a recommendation here:
   - G3a and G3b: our own drivers built into the kernel, as the card's and the GPU's, no family.
   - G3c: Apple's `IONetworkingFamily` prelinked from the cache, the GEM as an `IOEthernetController`
     of ours: `configd` names network interfaces from the registry (`IONetworkInterface`), which an
     `ifnet` made through the BSD KPI alone would not give it.
   - G3d: a study first, between Apple's `IOUSBHostFamily` with an xHCI controller of ours (Apple's
     controller interface is private) and a small xHCI of ours that publishes an `IOHIDEventService`
     (the interface of `IOHIDFamily` is open source) for the keyboard alone.

## The two decisions asked of the author

- **D1.** `pciex4_reset=0` in the bench's `config.txt` (TFTP trees, and the card's `BOOT` volume when
  it boots alone), and inheriting the link before training it (point 1).
- **D2.** The order and budgets of the gates G3a to G3f (point 2), and the families of point 4.

## Consequences

- The next session opens G3a with a read-only probe, on the board only after its host test passes;
  nothing of RP1 is written before G3b.
- The ADT of the Pi 5 gains a node for `pcie2` (its registers, `mip0`, the interrupts) as it gained
  `gpu` for 0078; facts read on the board go to `docs/facts.md` with their logs.
- The wall of `Setup` (`lockdownd` and FairPlay, Q40) is untouched by any of this: no gate writes an
  activation or a state of the first setup.

## Alternatives considered

- **Train the link as Linux does from the start.** More code and more risk (the PHY's calibration,
  two reset controllers) for nothing the inherited link does not give at first.
- **Apple's whole stack for each device.** No xHCI driver is in the cache, and Apple's controller
  interfaces are private: for USB at least, part of the stack has to be ours.
- **A device tree for RP1's children in the ADT, as Linux's overlay does.** Kept for later: the
  drivers of G3a to G3c find RP1 by its PCI identity, and its children's addresses come from its
  own map (`rp1.h`).

## Amendment of 2026-12-10: an SSD as a boot medium later, the card meanwhile

The author decided on 2026-12-10: « on va documenter pour que le SSD soit une possibilité de boot
à l'avenir pour le moment on continu avec expériences en SD tant que ça gêne pas ».
The facts are gathered in [the note of the same day](../research/2026-12-10-boot-from-an-ssd.md).

1. **A new gate is proposed with the others, under D2: G3g, USB mass storage.**
   - What passes it: one of RP1's xHCI controllers enumerates a USB mass storage device (an SSD),
     its capacity is read, and a sustained read is measured; the figure goes to `docs/facts.md`
     with its log.
   - Budget: proposed once the study of G3d is done, since that study decides whose USB stack
     carries the mass-storage driver.
   - It depends on G3d and on nothing after it.
2. **The loader keeps coming from the network or the card.** A root on the SSD needs no write to
   the EEPROM.
   Having the firmware load the loader from the SSD as well would need USB in the `BOOT_ORDER`
   (mode `4`; NVMe is `6`), and the active order of the bench is `0xf12` (the network, the card,
   a restart; the lower slot keeps `0xf461`): that write is a separate decision of the author,
   never part of a gate.
3. **NVMe stays the other road to an SSD**, not started: the PCIe connector, then an NVMe driver.
   Nobody has observed what the firmware leaves on that connector, and training `pcie1` is not
   written; whether that road is shorter than USB is unknown.
4. **Nothing else changes.** D1 and D2 are still open, G3f (the card by DMA) stays proposed as it
   is, and the card remains the medium of the experiments until it hinders.
