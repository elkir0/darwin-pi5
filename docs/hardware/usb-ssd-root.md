# The macOS 27 root on a USB SSD (Pi 5)

Booting the macOS 27.2.1 root from the SD card is far too slow on the board. DarwinTV, the earlier
tvOS port on the same board, rooted tvOS on a USB SSD through its own RP1 xHCI driver and USB mass
storage (DarwinTV `STATUS.md`, Lot F, cycle 41: `64 MiB in 379 ms (168.5 MiB/s)`, `hfs: mounted
TVOS` 8.3 s after the XNU banner). Patches 0162 and up bring that stack here (`docs/patches.md`),
and the kext class `DtvUSBBlock` (`kexts/DtvGraphics/DtvUSBBlock.cpp`) turns the disk into an
`IOBlockStorageDevice`, so that Apple's IOStorageFamily publishes the GPT's `IOMedia` and APFS
mounts the System volume, as `DtvVirtioBlock` does under QEMU.

**Status (2026-12-17):** proven under QEMU only, nothing of it has run on the board. Boot
`m27-usb-1` (bench tree, `work/m27-usb-1.log`): kernel of patches 0001–0170 (the USB series 0162–0170 on top of 0161), prelink `u1` with
`DtvUSBBlock`, a clone of `base-27.2.1-gpt-gpu5.img` on `qemu-xhci` + `usb-storage` and no virtio disk:
`dtv usb-disk: unit 0, 135270400 blocks x 512 B, QEMU QEMU HARDDISK`, then `Got boot device =
IOService:/IOResources/DtvUSBBlock/IOBlockStorageDriver/USB QEMU QEMU HARDDISK
Media/IOGUIDPartitionScheme/…/Macintosh HD@1`, APFS mounts System as root, then Preboot, VM, xART and
Data; launchd, loginwindow and WindowServer start; 0 panics, 0 I/O errors in 900 s. The steps below
are the author's to run; no tool of this repository writes a disk, the EEPROM or the board.

## What runs where

| Piece | Where it comes from |
|---|---|
| Firmware, loader, payload (kernel + ADT + prelinked kexts) | the network (TFTP, `docs/network-boot.md`) or the SD card, as today |
| Root (GPT: p1 iSC, p2 the APFS container with System and Data) | the USB SSD |

The kernel does not need the EEPROM to know about USB: the firmware never reads the SSD. The
kernel's `DtvPCIe` finds the RP1 behind PCIe2, `DtvXHCI` starts both DWC3 controllers with RP1's
MSI-X, the mass storage driver takes the first Bulk-Only Transport disk it finds, and the kernel
publishes the resource `DtvUSBDisk`; `DtvUSBBlock` matches it. The root is chosen by
`/chosen/root-matching` (the APFS volume's UUID, `tools/adt`), whatever the transport.

## 1. The image

On the Mac, from a lab base, never written in place:

```sh
cd ~/dev/darwintv-apple/macos27/work/apfs
cp -c base-27.2.1-gpt-gpu5.img ssd-27.2.1.img   # a clone; base-* stays untouched
```

Prepare `ssd-27.2.1.img` as for a QEMU boot (`configs/macos-27/lab/README.md`, the relaunch of
2026-12-16), and check it boots under QEMU from the USB path first (section 4).

## 2. Writing the SSD (the author)

Write `ssd-27.2.1.img` to the whole SSD with `dd` (or Raspberry Pi Imager's custom image). The
image is a GPT disk; the container's size is that of the image, the rest of the SSD stays free.

## 3. The board

- Plug the SSD into a **USB 3 port** (DarwinTV's proof: the lower USB 3 port, `xhci[0]` port 3).
- Keep `BOOT_ORDER` as it is (network first, then SD): the loader and payload come from TFTP or the
  card. **Do not** add USB (`4`) to `BOOT_ORDER` for this route: the SSD carries no FAT boot
  partition, so the EEPROM would find nothing on it. (A later option is a third GPT partition,
  FAT32, with the firmware files and `payload.bin`, and `BOOT_ORDER=0xf14`; not prepared.)
- Build the payload with the same ADT options as the QEMU disk boot, minus the QEMU-only nodes
  (`--disk`/`--usb-disk` publish virtio-mmio and the QEMU ECAM node; the board finds PCIe on its
  own): the root-matching UUID is the same, since the SSD holds the same volume.
- Boot arguments: those of the lab disk boot. `dtvxhci=0` turns the USB stack off if it gets in the
  way of a board-only test.

## 4. Checking under QEMU first

```sh
python -m tools.qemuboot disk NAME --usb-disk ~/dev/darwintv-apple/macos27/work/apfs/ssd-27.2.1.img ...
```

`--usb-disk` adds QEMU's `qemu-xhci` and a `usb-storage` device on it, and the ECAM node the
kernel's QEMU path reads: `/arm-io/pcie`, `compatible = "pci-host-ecam-generic"`, its ECAM at
`0x40_1000_0000` (the machine is then named `highmem=on`). It can be given with `--disk`, the
virtio-mmio disk of the same image, so that one boot compares the two transports. Never run two
QEMU at once on the lab's work directory.

## What to read in the serial log

In this order, on a good boot:

1. `dtv xhci: controller at …` (or, on the board, the two RP1 DWC3 controllers);
2. the mass storage line: `USB <vendor> <product>: N blocks x 512 B (M MiB)` and its read test;
3. `DtvUSBBlock` starting, then `IOMedia` for the disk and its two partitions;
4. `apfs` mounting the System volume as root.

A disk that stops at step 2 is the kernel's; a disk that stops at step 3 or 4 is the kext's or
APFS's. Report the log with the boot's tags, as for any HIL boot (`HIL_JOURNAL.md`).
