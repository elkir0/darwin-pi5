# Boot flow

## From power-on to XNU

```text
BCM2712 boot ROM
  └─ SPI EEPROM bootloader (rpi-eeprom)
      ├─ reads config.txt from the FAT boot partition
      ├─ loads kernel8.img / kernel_2712.img at 0x200000, then relocates it to 0x80000
      ├─ loads the ramdisk of `ramfsfile` into the lower bank, and says where in `/chosen`
      ├─ loads the DTB and passes its address in x0
      └─ TF-A BL31 armstub runs at EL3, drops to EL2
          └─ DarwinTV bootloader (EL2)
              ├─ parks secondary cores, drops EL2 → EL1
              ├─ parses the firmware FDT (/memory, /reserved-memory, initrd)
              ├─ enables EL1 MMU and caches (identity map, RAM Normal WB, MMIO Device, reserved unmapped)
              ├─ unpacks a DTVPLZ41 LZ4 container if present, validates CRC32 (ARMv8 crc32x/crc32b)
              ├─ copies the XNU Mach-O to 0x03000000 + 0x4000 (64-byte ldp/stp loops)
              ├─ builds the ADT and boot_args behind the kernel
              └─ cleans caches to PoC, disables MMU/caches, restores EL1 state, x0 = boot_args, jump
                  └─ XNU → platform expert → bsd_init
```

## `boot_args`

XNU arm64 expects a `struct boot_args` (Revision 2, Version 2) in `x0`, with the MMU and caches
off at EL1. The fields the loader must fill:

| Field | Value |
|---|---|
| `virtBase` | the base below the kernel image, not the header: the header's link address minus 16 KiB (`0xfffffff007000000` for a kernel linked at XNU's `ARM64_LINK_ADDR`). XNU's `start.s` moves it to the header itself |
| `physBase` | the page below the image (`0x03000000`); it must sit in a 32 MiB block as the link base does, because XNU maps its image with whole blocks |
| `memSize` | usable RAM end minus `physBase` |
| `topOfKernelData` | end of ADT + `boot_args`, page-aligned |
| `deviceTreeP` | ADT **kernel virtual** address: `virtBase + (ADT physical address - physBase)`. XNU keeps the pointer as it is given (`PE_init_platform`) and still reads the tree after `arm_vm_init` has dropped the identity map. With a physical address the kernel prints nothing |
| `deviceTreeLength` | ADT size |
| `CommandLine` | `debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress` |
| `memSizeActual` | full RAM size |

## Apple Device Tree

XNU does **not** understand an FDT. The loader builds an ADT with:

```text
/device-tree
  /chosen
    dram-base, dram-size, boot-args, random-seed
    /memory-map
  /cpus/cpu0
    state = "running", reg, timebase-frequency, clock frequencies
    # timebase-frequency is the rate the loader measured: 24 MHz on the Pi 5, which
    # it sets itself (bootloader/src/counter.c), else CNTFRQ_EL0.
  /arm-io
    ranges = <0, 0x107c000000, 0x04000000>
    /uart0    compatible "arm,pl011", reg <0x001001000, 0x200>
    /gic      compatible "arm,gic-400", reg <4×u64>
    /timer    compatible "arm,armv8-timer", interrupts <1 11 0xf08>
  /defaults
    serial-device = 1
```

The host-side reference is `tools/adt/adt.py`. The real identity later copies `/product` from the
Apple TV's `DeviceTree.j42dap.im4p` so `MobileGestalt` and `PineBoard` see the right device.

## Memory layout

| Region | Address |
|---|---|
| Loader | `0x00200000` |
| XNU Mach-O header | `0x03004000` (16 KiB above a base that lines up with the link address) |
| ADT | after the kernel |
| `boot_args` | after the ADT |
| Kernel RAM window | `0x03000000` … min(RAM, 4 GB) |
| Ramdisk of the firmware (`ramfsfile`) | where `ramfsaddr` says, in the lower bank only: `0x08000000` over the network, `0x06000000` on the card (`configs/pi5/config-netboot.txt`, `config-sdcard.txt`). At `ramfsaddr=0x40000000` the firmware refuses it; its ceiling is the device tree of the firmware, at `0x2efec200`. Over the network the firmware ends a read 30 s after its request: about 100 MB at most; wrapping the payload in a `DTVPLZ41` LZ4 container (`tools.payload pack --compress` or `compress IN OUT`) cuts transfer size and unpacks at the first clear 2 MiB boundary after the container inside the same bank. From the card it read 651 MiB in 29.5 s. The root image, when there is one, follows an uncompressed payload at the next multiple of 16 KiB: `/chosen/memory-map/RAMDisk`, withheld through `/chosen/reserved-ranges`; a root image behind a compressed payload is refused; the root of the card, 616 MiB, ends at `0x2eb54000` (`docs/facts.md`, "The root of tvOS from the card") |

The BCM2712 `soc` block at `0x10_7c000000` is about 65.9 GiB, well above the 16 GiB maximum RAM
(the 16 GiB end is `0x4_0000_0000`). It is not a RAM conflict. The first boot caps the kernel
window at 4 GiB as a conservative bring-up choice pending a dump of the firmware `/memory` and
`/reserved-memory` nodes. High-memory support is a later patch; the real reason for the cap is
marked `C` in `docs/facts.md`.

## Why the loader is at 0x200000

The Pi 5 firmware's documented 64-bit load address is `0x200000`. The loader must end before
`0x03000000`, where the XNU kernel image begins. The linker script asserts this.

On the bench, the firmware of the EEPROM loads the image at `0x200000` and relocates it to
`0x80000` (`Kernel relocated to 0x80000`), so the image of the bench is linked for `0x80000`:
`make -C bootloader BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=pi5-0x80000`. One linked for
`0x200000` stops on `DarwinTV: wrong load address; update EEPROM` (`docs/facts.md`, "Where the
firmware of the bench runs the loader").


## Secondary cores

The loader parks secondary cores in a `wfe` loop before the EL drop. A core parked that way cannot
later be started by PSCI `CPU_ON`; it must be left in the state the firmware/TF-A expects, or
started by the kernel. On the Pi 5 the TF-A stub likely holds secondaries off, so this mainly
matters under QEMU. First boot uses `cpus=1`; SMP is a separate milestone (Q26 in
`docs/open-questions.md`).
