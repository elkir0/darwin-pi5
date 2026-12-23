# bootloader

The M1 loader: a freestanding AArch64 image that parks secondary cores, drops
EL3/EL2 to EL1, and prints a banner on the PL011 console.

| Board | `BOARD=` | Load address | UART |
|---|---|---|---|
| Raspberry Pi 5 | `pi5` | `0x00200000` | `0x107d001000` (UART10 debug connector) |
| QEMU `raspi4b` | `qemu-raspi4b` | `0x00080000` | `0xfe201000` (PL011) |
| QEMU `virt` | `qemu-virt` | `0x40000000` | `0x09000000` (PL011) |

```sh
make BOARD=pi5            # -> build/pi5/loader8.img
make BOARD=qemu-raspi4b   # -> build/qemu-raspi4b/loader8.img
make clean
```

The Pi 5 firmware loads an arm64 kernel at `0x80000` when neither an armstub nor
`kernel_address` says otherwise (measured on the bench, `HIL_JOURNAL.md`). For that path:

```sh
make BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=pi5-0x80000   # -> build/pi5-0x80000/loader8.img
```

The loader deliberately does **not** touch `IBRD`/`FBRD`: the firmware has
already configured 115200 8N1, and the BCM2712 UART reference clock is not yet
modelled here.

## Boot flow

On a board with a firmware device tree, the loader:

1. checks its runtime address against `LOAD_ADDR` and prints a clear EEPROM error on mismatch,
2. saves the firmware DTB pointer (`x0`), prints it plus `CNTFRQ_EL0` and `CTR_EL0` (the cache
   line sizes the kernel assumes for the board), `ID_AA64MMFR1_EL1`, `ID_AA64ISAR0_EL1` and
   `ID_AA64PFR0_EL1` (`mmfr1:`, `isar0:`, `pfr0:`: PAN, the architected random number generator
   and the exception levels the core reports), and reports what the device tree says about
   memory (`fdt:` lines),
3. installs EL1/EL2 exception vectors that print `ESR`/`ELR`/`FAR`/`SPSR`,
4. copies `MIDR_EL1`/`MPIDR_EL1` to `VPIDR_EL2`/`VMPIDR_EL2` before the EL drop,
5. validates the payload (`payload.bin` at `PAYLOAD_ADDR`, or where
   `/chosen/linux,initrd-start` says the firmware loaded one): magic, version, bounds, CRC32,
6. prints the entry, bases, segments and command line,
7. copies the segments to `phys_base + 16 KiB + (vmaddr - virt_base)`, patches the ADT
   (`dram-base`, `dram-size`, `timebase-frequency`, `random-seed`), builds `boot_args` behind
   it, and jumps to the entry at EL1 with `x0` = physical `boot_args`, MMU and caches off.
   `random-seed` starts as a counter through an xorshift; on a Pi 5 the numbers of the BCM2712's
   generator (RNG200, `src/entropy.c`) are then mixed in, if all of them came and passed its own
   health tests. The console says which: `random:  rng200`, or why not.
   Just before the jump it enables floating point and SIMD at EL1 (`CPACR_EL1.FPEN`, then
   `isb`): XNU's `start.s` enables them with one write and no context synchronization event,
   which QEMU forgives and the Cortex-A76 of the bench did not.
   `virtBase` is `virt_base - 16 KiB`, the page below the image: XNU's `start.s` moves both
   bases to the header itself, then maps the image with 32 MiB blocks whose index comes from the
   virtual address. So `phys_base` has to sit in its block as the link base does, which the
   loader checks (the default is `0x03000000`, 16 MiB into a block like `0xfffffff007000000`).
   `deviceTreeP` is the one field that is not physical: XNU keeps that pointer as it is given
   and still reads the tree once the identity map is gone, so it is handed over at the kernel
   address `virtBase + (ADT - physBase)`.

On the Pi 5, before it patches the ADT, it sets the counter of the cores to 24 MHz, the rate of
every Mac, which some of macOS's programs have written in (`src/counter.c`). It measures the result
against the 1 MHz system timer, puts the divider back if the rate is not right, and prints the one
it hands over (`counter:`). `dtvcounter=0` in the payload's command line leaves the firmware's
54 MHz.

Without a valid payload it prints `no valid payload at` and stops. Without a device tree it
still hands off: the payload's own window is then the only memory limit.

A root image behind the payload, in the ramdisk the firmware loaded, is not copied
(`fdt_initrd_root`). The host writes `payload.bin` as the payload, padding to 16 KiB, then the
image, and puts the ramdisk where the whole file fits (`ramfsaddr`). The loader reads the region
the firmware declares (`/chosen/linux,initrd-start`, `linux,initrd-end`), prints it, gives what
stands behind the payload to `/chosen/memory-map/RAMDisk`, and withholds it from the kernel in
`/chosen/reserved-ranges`: XNU keeps nothing out of its free memory for `/chosen/memory-map`
(iBoot does that on a device of Apple's). The payload is packed for it with `--upper-bank` and
with an empty `RAMDisk` to overwrite (`--ramdisk-base 0 --ramdisk-size 0`). A payload alone,
whose region ends with its own size, is taken as before.
`make testpayload` builds a stub that prints what it was handed and checks it the way XNU's
`start.s` does (`xnu layout: ok`); the chain is checked under QEMU (`make qemu BOARD=qemu-virt-dtb
QEMU_EXTRA="-initrd <stub payload>"`), not yet on a Pi 5. The same command with a packed
`BCM2712` kernel prints XNU's banner under QEMU (`docs/building-xnu.md`).

`make testpayload VARIANT=probe` builds a second image, `build/test-payload-<board>-probe.bin`,
whose stub also runs a read-only probe (`test/probe.c`) after its checks and before its last
line. The probe reads, and writes nothing: the Distributor and the CPU interface of the GIC
(never `GICC_IAR`, whose read acknowledges an interrupt, nor the write-only `GICC_EOIR`), the
core's system registers and, on the Pi 5 only, the always-on GPIO block, the SDHCI controller
with its `cfg` block, and the PCIe root complex `pcie2` with its two reset controllers, in that
order. Each block comes behind a line that names it, and each register is one line whose label
is printed before the register is read, so that a hang can be attributed to a block, and to the
register whose line has no value. Under QEMU (`BOARD=qemu-virt-dtb`) the first two blocks run;
the Pi 5 blocks have not run on a board yet.
