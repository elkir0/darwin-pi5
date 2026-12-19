---
title: Booting from an SSD — what the firmware can do, what our kernel would need
date: 2026-12-10
kind: research
sources: the Raspberry Pi documentation (repository raspberrypi/documentation, branch master, read on 2026-12-10 through the GitHub API), this repository's logs and notes
confidence: every statement is tagged [DOC: file] (read in the official documentation), [VERIFIED: source] (this repository), [CLAIM: who] , [SPECULATION: reasoning] or [UNKNOWN]
---

# Booting from an SSD: what the firmware can do, what our kernel would need

On 2026-12-10 the author set the direction: the microSD card is not a long-term solution, an SSD must be a possible boot medium in the future, and the experiments continue on the card meanwhile, « tant que ça gêne pas ».
The decision is recorded in [ADR 0014](../decisions/0014-pcie-and-rp1.md), amendment of 2026-12-10.
This note gathers what is known about the two roads, USB and NVMe, so that nobody derives it again.

## The answer on one screen

- **Loading our loader from a USB disk needs no code of ours, but an EEPROM decision.**
  The firmware boots from USB mass storage provided USB is in its `BOOT_ORDER`.
  The bench's order is `0xf12`, which has neither USB nor NVMe.
- **A root on an SSD needs no EEPROM write.**
  The loader and the kernel keep coming from the network or the card, and the kernel then reads the root on the SSD.
- **What is missing is in our kernel, on both roads.**
  On the Pi 5 the USB ports sit behind RP1, on the PCIe bus, and no gate of ADR 0014 is started.
- **No speed has been measured by us** for a USB SSD or an NVMe disk, and the official pages read here give none.
  Our only figure is the card's 4,107 KiB/s by PIO.

## Stage 1: the firmware, which loads the loader

- **USB boot is a function of the bootloader.**
  - [DOC: `raspberry-pi/boot-msd.adoc`] "Raspberry Pi 4 and newer classic single-board computers and Compute Module devices since Compute Module 4 and 4S support USB boot by default, as long as you specify USB boot in the `BOOT_ORDER` configuration."
- **The digits of `BOOT_ORDER` are read right to left.**
  - [DOC: `raspberry-pi/boot-nvme.adoc`] The UART example of the documentation prints `Boot mode: SD (01) order f64`, then `Boot mode: USB-MSD (04) order f6`, then `Boot mode: NVME (06) order f`: `1` is the card, `4` USB mass storage, `6` NVMe, `f` a restart of the sequence.
  - [VERIFIED: `docs/network-boot.md`] Our own reading of `0xf12`: `2` is the network, `1` the card, `f` a restart.
- **The EEPROM of the bench has neither USB nor NVMe in its order.**
  - [VERIFIED: `STATUS.md`, "The bench"; `docs/facts.md`, the row "EEPROM config after the change (2026-12-05, 23:33)"] The upper slot is `BOOT_ORDER=0xf12`: the network, then the card, then a restart; the lower slot keeps `0xf461`.
  - [SPECULATION: from the two statements above] So the firmware of the bench never looks at a USB disk or an NVMe disk, and having it load our loader from one needs another write to the EEPROM.
  - [VERIFIED: `AGENTS.md`, the hard rules] "No flashing, no EEPROM writes" without an explicit human confirmation.
    That write is the author's decision alone, and never part of a gate.
- **The loader can stay where it is.**
  - [VERIFIED: `docs/decisions/0014-pcie-and-rp1.md`, decision D1; `ROADMAP.md`, "Paused"] Today the bench loads the kernel by TFTP, and the card's `BOOT` volume carries it when the board boots alone.
    A root on an SSD changes neither.
- **What a USB boot asks of the hardware**, all from the documentation:
  - [DOC: `raspberry-pi/boot-msd.adoc`] "The default timeout for checking bootable USB devices is two seconds. Some flash drives and hard disks power up too slowly"; a file named `timeout` on the SD card extends it to five seconds.
  - [DOC: same file] "Some flash drives have a very specific protocol requirement that isn't handled by the bootcode and might be incompatible."
  - [DOC: same file] "the bootloader scans all USB mass storage devices in parallel and selects the first to respond."
  - [DOC: same file] Some USB SATA adapters "can be supported by the bootloader in mass storage mode, but fail if Linux selects USB Attached SCSI-UAS mode".
  - [DOC: `raspberry-pi/bootflow-eeprom.adoc`] "USB boot is disabled by default when connected to a 3A power supply. Set `usb_max_current_enable=1` in `/boot/firmware/config.txt` to enable USB boot."
  - [DOC: `raspberry-pi/power-supplies.adoc`] "Raspberry Pi 5 provides 1.6 A of power to downstream USB peripherals when connected to a power supply capable of 5 A at +5 V (25 W). When connected to any other compatible power supply, Raspberry Pi 5 restricts downstream USB devices to 600 mA of power."
  - [UNKNOWN] The power supply of the bench was not checked for this note.
- **NVMe boot is the same kind of decision.**
  - [DOC: `raspberry-pi/boot-nvme.adoc`] "By default, Raspberry Pi devices do not boot from PCIe storage. To enable boot from PCIe, change the `BOOT_ORDER` in the bootloader configuration."

## Stage 2: our kernel, which reads the root

### The USB road

- **The USB ports are not in the SoC.**
  - [VERIFIED: `docs/decisions/0014-pcie-and-rp1.md`, Context] RP1, the southbridge, holds the two USB controllers, behind the PCIe root complex `pcie2`.
- **Nothing of it is written.**
  - [VERIFIED: `ROADMAP.md`, gates 3] ADR 0014 is proposed, and G3a (read RP1), G3b (one of its interrupts) and G3d (USB, the keyboard) wait for the author's word.
- **No xHCI driver comes from Apple's tvOS.**
  - [VERIFIED: `docs/decisions/0014-pcie-and-rp1.md`, Context] The kernelcache of tvOS 16.6 has `IOUSBHostFamily` but no `AppleUSBXHCI*`, so the controller driver is ours.
- **What an SSD adds to G3d.**
  - [SPECULATION: the order of a USB stack] The mass-storage class over the stack that G3d chooses (the bulk-only transport first, UAS later), a disk that the BSD layer names, and a file system on it.
    ADR 0014 proposes it as gate G3g.
- **The study of G3d decides for the disk too.**
  - [VERIFIED: `docs/decisions/0014-pcie-and-rp1.md`, point 4] G3d opens with a study between Apple's `IOUSBHostFamily` and a small xHCI of ours, and the mass-storage driver depends on that choice.

### The NVMe road

- **The connector.**
  - [DOC: `raspberry-pi/pcie.adoc`] "Raspberry Pi 5 has an FPC connector on the left side of the board. This connector breaks out a PCIe Gen 2.0 ×1 interface for fast peripherals."
- **Enabled by a HAT+, or by hand.**
  - [DOC: same file] "By default, the PCIe connector is not enabled unless connected to a HAT+ device"; `dtparam=pciex1` enables it otherwise.
- **Generation 3 is not certified.**
  - [DOC: same file] "The Raspberry Pi 5 isn't certified for Gen 3.0 speeds. PCIe Gen 3.0 connections might be unstable."
- **Behind a switch.**
  - [DOC: same file] "Only certain devices support enumeration of PCIe devices behind a switch."
- **In our tree.**
  - [VERIFIED: [the note on PCIe and RP1](2026-12-06-pi5-storage-pcie-rp1.md), sections 3.1 and 4.8] The device tree declares `pcie1` at `0x10_00110000`, `status = "disabled"`, the only controller with a power supply to drive (`pcie1_3v3`).
- **What is not known.**
  - [UNKNOWN] What the firmware leaves on that connector when a HAT+ is present, and whether the link can be inherited as ADR 0014 plans for RP1 or must be trained.
    Training it is not written.

### Which road is shorter

- [UNKNOWN] Neither has a line of code, and nobody has observed the firmware's hand-over on the PCIe connector.
  What is sure is that RP1 is on the road of both operating systems anyway, for the Ethernet and the keyboard.

## Why it matters

- **The card is slow and read-only for us today.**
  - [VERIFIED: `STATUS.md`, "What is not done"; `docs/facts.md`, "The rate of the reads of the driver"] The driver reads one block at a time, at 4,107 KiB/s, and writes nothing.
- **macOS cannot keep its root in RAM on a 4 GB board.**
  - [VERIFIED: [the M1 note](2026-12-10-m1-shared-cache-and-launchd.md)] Its bench is a 6 GiB guest whose RAM disk carries a dyld cache of 3.19 GiB.
  - [VERIFIED: [the feasibility report](2026-12-09-real-macos-on-pi5.md)] The kernel manages 3.9 GiB on the board.
- **macOS writes from its first minutes.**
  - [CLAIM: yzddmr6, `tools/build:1228-1235`, cited by the feasibility report] A macOS desktop writes 1.5 to 1.8 GiB in its first ten minutes.
  - [VERIFIED: same report, `docs/facts.md`] Our root keeps its writes in RAM, capped at a quarter of the memory.
- **An SSD would also carry the writes**, which the driver of the card does not do today.
- **Not measured.**
  - [UNKNOWN] The random reads and the writes of a boot on a card by DMA (gate G3f).

## When the card starts to hinder

The author's criterion is his own sentence: the card remains the medium « tant que ça gêne pas ».
Proposed to him, to make it measurable; none is decided:

1. a boot that needs its root written to its medium, and not kept in RAM;
2. a boot whose time is dominated by the reads of the card, measured on the UART;
3. a root that neither the RAM nor the card of the bench can carry;
4. a card worn by writes.

## Sources

- Raspberry Pi documentation, repository `raspberrypi/documentation`, branch `master`, read on 2026-12-10 through the GitHub API: `documentation/asciidoc/computers/raspberry-pi/boot-msd.adoc`, `boot-nvme.adoc`, `pcie.adoc`, `bootflow-eeprom.adoc`, `power-supplies.adoc`, and `documentation/asciidoc/computers/config_txt/boot.adoc` (`pciex4_reset`).
- This repository: `AGENTS.md`, `STATUS.md`, `ROADMAP.md`, `NEXT_TASK.md`, `docs/network-boot.md`, `docs/facts.md`, `HIL_JOURNAL.md`, `logs/eeprom_apply_20261205-2333.log`, [ADR 0014](../decisions/0014-pcie-and-rp1.md), [the note on PCIe and RP1](2026-12-06-pi5-storage-pcie-rp1.md), [the feasibility report](2026-12-09-real-macos-on-pi5.md), [the M1 note](2026-12-10-m1-shared-cache-and-launchd.md).
