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
make BOARD=pi5 PAYLOAD_CAP=0x08000000  # override the 64 MiB PAYLOAD_MAX_SIZE cap
make clean
```

The Pi 5 firmware loads an arm64 kernel at `0x80000` when neither an armstub nor
`kernel_address` says otherwise (measured on the bench, `HIL_JOURNAL.md`). For that path:

```sh
make BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=pi5-0x80000   # -> build/pi5-0x80000/loader8.img
```

The loader keeps the `IBRD`/`FBRD` it finds: the firmware has already configured
115200 8N1.
When the firmware left the UART alone (`IBRD` 0, a disk without `uart_2ndstage=1`), the loader sets
115200 itself, from the 9.216 MHz of the device tree, and says so on the line `uart:`.
A UART that transmits nothing all the same costs the loader one bounded wait; the kernel's own console
(`pexpert/arm/pe_serial.c`) still waits for it without a bound.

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
5. builds static EL1 identity-map translation tables (`src/mmu.c`) from the FDT's `/memory`
   banks and reservations (or the board window in `board.h` without an FDT), cleans and
   invalidates the loader image, FDT and payload by VA (`dc civac`, line size from `CTR_EL0`),
   and enables the EL1 MMU, D-cache and I-cache (`mmu: on`),
6. if the loaded region starts with the `DTVPLZ41` container magic, validates the container's
   header, block table and CRC32, refuses any root image appended behind it, peeks block 0 to
   locate the kernel destination, picks the first 2 MiB boundary after the container inside the
   same RAM bank away from reserved ranges, the FDT and the kernel destination, and unpacks the
   raw `DTVPLD01` payload (`src/lz4.c`, printing `unpack:`),
7. validates the raw payload (`payload.bin` at `PAYLOAD_ADDR`, or where
   `/chosen/linux,initrd-start` says the firmware loaded one, or the unpacked buffer): magic,
   version, bounds, and CRC32 (using ARMv8 `crc32x`/`crc32b` when `ID_AA64ISAR0_EL1.CRC32`
   reports them, else the nibble table, printing `crc:`),
8. prints the entry, bases, segments and command line,
9. copies the segments to `phys_base + 16 KiB + (vmaddr - virt_base)` and zeroes their tails
   using 64-byte `ldp`/`stp` loops (printing `copy:` before the Pi 5 counter rate change),
   patches the ADT (`dram-base`, `dram-size`, `timebase-frequency`, `random-seed`), builds
   `boot_args` behind it, cleans and invalidates everything the kernel reads and everything
   the loader wrote to PoC (`dc civac`), then runs an aligned no-stack, no-data assembly
   routine (`.handoff`) that turns off `SCTLR_EL1.M/C/I` (`0x30d00800`), restores `TCR_EL1`,
   `MAIR_EL1` and `TTBR0_EL1` to their entry values, invalidates I-cache and EL1 TLBs, and
   jumps to the entry at EL1 with `x0` = physical `boot_args`, MMU and caches off.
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

## EL1 MMU and caches

`src/mmu.c` builds static EL1 identity-map tables (4 KiB granule, TTBR0 only, `T0SZ = 24` for
a 40-bit VA space, `IPS` from `ID_AA64MMFR0_EL1.PARange`). Level 1 maps uniform 1 GiB banks
directly; Level 2 uses 2 MiB blocks for split banks; Level 3 (4 KiB pages) is used only where
a 2 MiB block holds an MMIO page, the loader's executable code, or a reserved range sharing a
2 MiB block with the loader, FDT, initrd or bootloader log.

- RAM banks are Normal inner/outer write-back write-allocate, inner shareable, and execute-never
  everywhere except the loader's own `.text` (`[__loader_start, __text_end)`).
- Device pages (`PL011_BASE` on all boards; on Pi 5 also RNG200, local prescaler and the 1 MHz
  system timer) are Device-nGnRnE and execute-never. The loader does not touch framebuffer
  pixels, so the framebuffer is not mapped.
- Firmware-reserved ranges (`/reserved-memory` excluding reusable `linux,cma`-like pools that
  lack `no-map`, plus `/memreserve/`) are left unmapped to prevent speculative fetches (or
  mapped Device-nGnRnE XN on the exact 4 KiB pages of the FDT, initrd or `/chosen/log` when
  one lies in a reservation or outside `/memory`). Unneeded addresses are left unmapped.
- Cache maintenance uses VA operations (`dc civac`, line size from `CTR_EL0`) only, never
  set/way operations. `fault_report` remains reachable while the MMU is on.

## Compressed payload container (`DTVPLZ41`)

A `DTVPLD01` payload can be wrapped in a `DTVPLZ41` container with `tools.payload pack
--compress` or `python3 -m tools.payload compress IN OUT` (and inspected with `tools.payload
info`). The container is little-endian:

- 64-byte header: `magic[8]` (`"DTVPLZ41"`), `u32 header_size` (64), `u32 nblocks`,
  `u64 total_size`, `u64 raw_size`, `u32 block_size` (1 MiB by default), `u32 crc32` (of the
  whole container with this field zeroed), 24 reserved zero bytes.
- Block table: `nblocks` entries of `{u32 comp_size, u32 raw_size}`.
- Blocks: independent raw LZ4 blocks (no LZ4 frame). A block with `comp_size == raw_size` is
  stored uncompressed.

The loader checks both the container's CRC32 and the unpacked payload's CRC32. A root image
appended behind a compressed payload is refused; payloads with a root image behind them stay
uncompressed. `PAYLOAD_MAX_SIZE` defaults to 64 MiB (`0x04000000`) and can be overridden at
build time with `PAYLOAD_CAP=`.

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
