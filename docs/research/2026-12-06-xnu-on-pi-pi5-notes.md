---
title: xnu-on-pi on the Pi 5, the loader, the memory contract and the 23 commits against xnu-8796
date: 2026-12-06
kind: research
sources: local clones under third_party/refs (make refs), read at two commits, tansanrao/xnu-on-pi 684b06f of 2026-12-03 and tansanrao/xnu branch xnu-on-pi 0c7ff38 of 2026-09-04 (23 commits on ac9718f, xnu-12377.121.6); our tree third_party/xnu (xnu-8796.141.3 with patches 0001 to 0034); the firmware device tree pinned in docs/facts.md (blob 8a2e69fd), decompiled with dtc
confidence: A for every quoted name, value and line, read in the clones, in our tree or in the decompiled device tree; lines marked "inferred" are deductions; nothing was built, run or fetched and no hardware was touched
---

# xnu-on-pi on the Pi 5: the loader, the memory contract, the 23 commits against xnu-8796

A second reading of the `xnu-on-pi` reference, from its two local clones under `third_party/refs/` (ignored by git: `make refs`).
It extends [the reading of 2026-12-05](2026-12-05-xnu-on-pi-reference.md) and does not repeat it: that note holds the GIC design, the serial path, the build configuration and the list of non-Apple workarounds.
New here: the files of the loader and its memory contract, a verdict on each of the 23 commits for our tree, what the commits say the firmware leaves behind, and the consequences for our loader, our ADT writer and [our open questions](../open-questions.md).
The state of our port is taken from [docs/patches.md](../patches.md) and [docs/facts.md](../facts.md); none of it was derived again.
Neither clone has a licence file: both are references to read, never code to copy.
Notation: `L/` is the front repository at `684b06f`, `R/` the kernel branch at `0c7ff38`, `X/` our `third_party/xnu` with `patches/0001` to `0034`, and `DTB:n` line n of our pinned firmware device tree ([docs/facts.md](../facts.md), "Firmware base DTB"), decompiled again with `dtc` for this note.

## 1. Summary

- By the author's account, its Pi 5 image boots from the SD card through the stock firmware to XNU on four Cortex-A76 cores, an HFS+ RAM root and a single-user zsh prompt (`darwin#`), with networking and sockets disabled (`L/loader/README.md:231-239`, `L/support/session.md:3-7`).
- Versions: the kernel is `xnu-12377.121.6` plus 23 commits at 4 KiB pages, built `DEVELOPMENT ARM64 BCM2712` with the 26.5 KDK (`L/support/kernel.mk:3-16`); the loader is Embedded Swift (`L/loader/Makefile:34-43`); the userland is rebuilt from the macOS 26.4 sources (`L/support/runtime.md:12-13`).
- At the tip, PID 1 is the project's own `userspace/init.c`, staged as `/sbin/launchd` and running `/bin/sh /etc/rc`; the `launchd` of the README's checkpoints belongs to earlier images (`L/support/console.md:3-8,48-50`).
- Commits studied: `ca29a30` to `0c7ff38`, 23 on `ac9718f`; every diff read, save the two BCM2711 test files of `03371d2`, taken by file list.
- Memory: XNU manages one contiguous range, from the kernel base to the end of the low bank or to the first reservation above it; the upper bank is never managed, only counted in `boot_args.memSizeActual`; on our bench that first reservation is `0x3fd23240`, which our loader reports and does not clip at (section 2).
- The GIC is driven from its Non-secure view and BL31 owns the group registers; secondaries start by PSCI `CPU_ON` into a trampoline of the loader; RNG200 at `0x107d208000` seeds the loader and reseeds the kernel PRNG.
- For `xnu-8796`: 9 commits apply as an idea, 5 need adaptation and 9 are not applicable.
- The drivers among them carry no page-size constant; the 4 KiB choice sits in the hunks the earlier note lists in its section 9 and in the loader's `kernelPageSize = 0x1000`.
- Upstream: <https://github.com/tansanrao/xnu-on-pi> for the loader, the userland and the docs, and <https://github.com/tansanrao/xnu/tree/xnu-on-pi> for the kernel branch.
- The clones carry no licence file: read them, cite them, do not copy from them.

## 2. How it boots on the Pi 5

### The card

The chain is the stock EEPROM firmware, then `loader.img`, then XNU: "no custom `armstub` is supplied" (`L/loader/README.md:74-77`), and no other stage is named (inferred from that chain).
The image is 129 MiB, an MBR and one 128 MiB FAT32 partition, which `L/loader/sdimage.py` writes with the Python standard library alone (`L/loader/sdimage.py:12-14`).
The partition holds `loader.img`, `pi5.dtb`, `overlays/bcm2712d0.dtbo`, `overlays/overlay_map.dtb` and a `config.txt` of nine lines (`L/loader/README.md:59-72`, `L/loader/sdimage.py:20-29`):

```ini
[pi5]
kernel=loader.img
kernel_address=0x80000
device_tree=pi5.dtb
device_tree_address=0x10000000
enable_uart=1
auto_initramfs=0
camera_auto_detect=0
display_auto_detect=0
```

- `pi5.dtb` is the firmware's own `bcm2712-rpi-5-b.dtb`, which the README fetches at firmware revision `2768f610` (`L/loader/README.md:20-23`).
- The DTB goes to 256 MiB "so firmware cannot put it in the loader's BSS, stack, or embedded payload area below 32 MiB" (`L/loader/README.md:74-75`).
- `loader.img` is one raw image, the loader with the kernel and the root image embedded; it is linked at `0x00080000`, aligns the kernel to 16 KiB, and a linker assertion keeps its runtime below `0x02000000` (`L/loader/linker.ld:5,22-32,58-61`).
- The firmware applies the D0 overlay by itself: "Its UART10 interrupt is SPI 120 (INTID 152), while C1 uses SPI 121 (INTID 153)" (`L/loader/README.md:79-84`).

### The loader, step by step

`L/loader/start.S` hands over to `loader_main` (`Loader.swift:967`); line numbers are those two files.

1. Entry: `DAIF` masked; `MPIDR_EL1` is tested on Affinity1, `ubfx x3, x3, #8, #8`, and a core that is not CPU 0 parks, because "A76 core number is Aff1. Firmware holds secondary CPUs in PSCI" (`start.S:5-10`).
2. EL2 to EL1: `HCR_EL2.RW` and nothing else ("no virtualization or SMC trap"), `CNTHCTL_EL2 = 3`, `CNTVOFF_EL2 = 0`, `CPTR_EL2 = 0`, `SCTLR_EL1 = 0x30d00800`, `SPSR 0x3c5`, then `eret` (`start.S:49-70`).
3. BSS, stack, and `CPACR_EL1 = 3 << 20` for the loader's own floating point (`start.S:72-84`).
4. A temporary identity map: one L1 table, 39-bit addresses, 1 GiB blocks, "First 8 GiB is Normal RAM; all other blocks are Device, PXN, UXN", then the MMU and the caches are turned on (`start.S:86-119`).
5. `loader_main(x0 = firmware FDT, x1 = kernel image, x2 = its size, x3 = CNTFRQ_EL0, x4 = root image, x5 = its size, x6 = entry EL)` (`start.S:120-130`, `Loader.swift:967-975`).
6. UART10, at the hard-coded `0x10_7d00_1000`: `UARTIMSC = 0`, `UARTICR = 0x7ff`, and `UARTCR` set to what it reads with `0x301` ORed in, which is "Keep the firmware's 115200 8N1 divisor/line setup, enable receive as well as transmit, and use polling until XNU owns the interrupts" (`Loader.swift:8,976-983`).
7. The firmware FDT is parsed by `L/loader/Firmware.swift`, with every access bounded: the root `compatible` must contain `brcm,bcm2712`; the four `/cpus` nodes must have `enable-method = "psci"` and a `reg` equal to the core number shifted by 8; `/psci` must say `method = "smc"` with `arm,psci-0.2` or `arm,psci-1.0`; the node `serial@7d001000` must be `arm,pl011`, at `reg = <0x7d001000, at least 0x48>`, with `interrupts = <0, 120 or 121, 4>`, and `uartINTID = spi + 32` (`Firmware.swift:140-148,229-233,256-280`).
8. `PSCI_VERSION` (`0x84000000`, `smc #0`): a return of −1 stops the loader (`Loader.swift:1007-1013`, `start.S:178-184`).
9. `CNTFRQ_EL0` must be non-zero and fit in 32 bits (`Loader.swift:1014-1017`).
10. The Mach-O is validated in two passes and copied to `0x0200_0000 + 0x4000`: "XNU's embedded arm64 layout places the Mach header 16 KiB after the managed-memory base; preserving that offset physically is required by its bootstrap block mappings" (`Loader.swift:44-54,255-501`).
11. The root image is copied behind the last segment: "Everything below topOfKernelData is excluded from the VM allocator. Copy the disk there so md0's virtual backing stays mapped and reserved" (`Loader.swift:1036-1047`).
12. The ADT is written right behind the root image, in a 16 KiB reserve; `boot_args` follows, on a 4 KiB boundary; `topOfKernelData` is its end rounded to 4 KiB (`Loader.swift:66,1048-1084`).
13. `enter_xnu` cleans everything from `_start` to `topOfKernelData` to the point of coherency, with the line size of `CTR_EL0`, turns the MMU and the caches off, and jumps to the entry with `x0` holding the physical address of `boot_args` (`start.S:136-168`); the last line printed is "Entering XNU at EL1." (`Loader.swift:1094`).
14. `DIAGNOSTIC=1`, the default for `BOARD=bcm2712`, stops before step 10: it prints the entry EL, the FDT address, every RAM bank and reservation, the usable range, the UART INTID, the PSCI version and the counter frequency, then echoes characters (`L/loader/Makefile:16-18`, `Loader.swift:948-959,985-1021`, `Firmware.swift:109-119,301-302`).

### The boot arguments

The command line is `"debug=0xa serial=3 -noprogress rd=md0"`; the ABI test images add `enable_skstb=1` (`Loader.swift:899-908`).
`boot_args` is zeroed and filled at fixed offsets, for a 1152-byte structure: `Revision = 2` at 0, `Version = 2` at 2, `virtBase` at 8, `physBase` at 16, `memSize` at 24, `topOfKernelData` at 32, `deviceTreeP` at 96, `deviceTreeLength` at 104, `CommandLine` at 108, `memSizeActual` at 1144 (`Loader.swift:836-929`).
`virtBase` is the link address of the Mach-O header minus `0x4000`, the page below the image, as in our loader (`Loader.swift:497`, `bootloader/src/boot.c:307-309`).
`deviceTreeP` is a kernel virtual address, `virtBase + (ADT − physBase)`, the rule of [the boot contract](2026-12-05-xnu-8796-boot-contract.md) (`Loader.swift:886-891`).
Our ABI agrees up to the command line and ends at 736 bytes, with `memSizeActual` at 728 by the layout of `X/pexpert/pexpert/arm64/boot.h` (inferred).

### The device tree it writes

The ADT is built at run time, not converted from the FDT: "XNU does not consume the standard flattened device tree supplied by firmware" (`Loader.swift:503-510`).
Every value below is copied from `buildAppleDeviceTree` (`Loader.swift:702-830`) and `writeCPUNode` (`Loader.swift:671-700`).

| Node | Properties, as written |
|---|---|
| root | `name` = `device-tree`; six children |
| `/chosen` | `name`; `embedded-panic-log-size` = `<0x80000>`; `dram-base` = `<0x0008_0000>`; `dram-size` = `<physicalMemorySize − 0x0008_0000>`; `random-seed` = 256 bytes; `entropy-source` = `rng200` |
| `/chosen/memory-map` | `name`; `RAMDisk` = `<root address, root size>` |
| `/cpus/cpu0` | `name`; `device_type` = `cpu`; `compatible` = `brcm,bcm2712-cpu`; `state` = `running`; `reg` = `<0>`; `enable-method` = `psci`; `psci-entry-addr` = the loader's `psci_secondary_entry`; `timebase-frequency` and `fixed-frequency` = `CNTFRQ_EL0`; `bus-frequency` and `peripheral-frequency` = `<100000000>`; `memory-frequency` = `<400000000>`; `clock-frequency` = `<2400000000>`; `l2-cache-size` = `<0x80000>`; `l2-cache-id` = `<0>`; `cluster-core-id` = `<0>` |
| `/cpus/cpu1` to `cpu3` | the same, with `state` = `halted`, `reg` = `<0x100>`, `<0x200>`, `<0x300>`, and `l2-cache-id` and `cluster-core-id` = `<1>`, `<2>`, `<3>` |
| `/arm-io` | `name`; `device_type` = `soc`; `ranges` = `<0, 0x10_0000_0000>` |
| `/arm-io/uart0` | `name`; `compatible` = `arm,pl011`; `AAPL,phandle` = `<1>`; `interrupt-parent` = `<2>`; `interrupts` = `<uartINTID, 1, 0xa0, 0>` ("firmware-selected INTID, level, priority, CPU 0"); `reg` = `<0x7d00_1000, 0x1000>` |
| `/arm-io/interrupt-controller` | `name`; `compatible` = `arm,gic-400`; `AAPL,phandle` = `<2>`; `#interrupt-cells` = `<4>`; `interrupt-controller` = `master`; `reg` = `<0x7fff_9000, 0x1000>`; `cpu-reg` = `<0x7fff_a000, 0x2000>` |
| `/pram` | `name`; `reg` = `<panic buffer address, 0x80000>` |
| `/defaults` | `name`; `serial-device` = `<1>` |
| `/psci` | `name`; `compatible` = `arm,psci-0.2`; `method` = `smc` |

- `cpu-reg`, `psci-entry-addr`, `enable-method` and the four-cell `interrupts` are the port's own conventions; the kernel reads `cpu-reg` in `pe_arm_map_interrupt_controller` and the four cells in its interrupt controller ([earlier note](2026-12-05-xnu-on-pi-reference.md), sections 4 and 8).
- `/pram` with `embedded-panic-log-size` gives XNU a 512 KiB volatile panic buffer "below the 32 MiB XNU managed-memory base"; "firmware does not preserve or extract this buffer across boots" (`L/loader/README.md:210-214`).
- `random-seed` is 256 bytes from RNG200, or `0xa5` bytes under the QEMU-only `TEST_ENTROPY`, which also writes `entropy-source` = `test-only` (`Loader.swift:654-668,736-741`).
- There is no `timer` node: the timer is PPI 27 by a constant of the driver, `BCM2712_GIC_TIMER 27U` (`R/osfmk/arm64/bcm2712_interrupt.h:12`).

### How memory is described to XNU

XNU receives two numbers, not a bank list (`Loader.swift:59-62`).

- "The current XNU boot ABI receives one contiguous managed range. Limit that range at the first firmware reservation or RAM hole; report all RAM separately."
- `physicalMemorySize` is where that range ends, `min(usableEnd, 8 GiB)`: the end of the bank that holds the kernel, or the start of the first reservation above the kernel base, rounded down to 4 KiB (`Loader.swift:61-62,992,1001`, `Firmware.swift:13`).
- `actualMemorySize` is `totalRAM`, the sum of the `reg` lengths of every `/memory` node of the firmware FDT (`Loader.swift:62,1000`, `Firmware.swift:301-310`).
- A reservation is an entry of the FDT reservation map or a `/reserved-memory` child with a `reg`, of non-zero length and ending above the kernel base; a child with a `size` only is skipped ("A reservation with only 'size' asks an OS allocator for memory; it has no physical range yet") (`Firmware.swift:109-119,281-312`).

| Field | Value the reference passes | Where |
|---|---|---|
| `boot_args.physBase` | `0x0200_0000` | `L/loader/Loader.swift:48,868-872` |
| `boot_args.memSize` | `physicalMemorySize − 0x0200_0000` | `:874-878` |
| `boot_args.memSizeActual` | `actualMemorySize`, every bank | `:924-928,1000` |
| `boot_args.topOfKernelData` | end of `boot_args`, rounded to 4 KiB | `:1077-1080` |
| `/chosen/dram-base` | `0x0008_0000`, the loader's own base | `:51,730` |
| `/chosen/dram-size` | `physicalMemorySize − 0x0008_0000` | `:731-734` |
| `/chosen/memory-map/RAMDisk` | the root image, inside the managed range | `:747` |

- The upper bank is therefore not used: "The usable XNU range is conservatively clipped at the first RAM-bank boundary or static reservation above 32 MiB. It therefore uses just under 1 GiB on the observed 8-GiB board; full use of the discontiguous RAM banks remains future kernel work" (`L/loader/README.md:148-153`).
- The tests show the intended shape: banks `0x0+0x40000000` and `0x100000000+0x1c0000000` give `totalRAM = 0x200000000` and `usableEnd = 0x40000000`; a reservation at `0x30000000` gives `usableEnd = 0x30000000`; one below the kernel, `0x0+0x80000`, is ignored (`L/loader/test-loader.py:128,131-132`).
- What XNU does with the two numbers, in our tree: `memSize` fixes the range the VM manages, `gPhysSize = mem_size = ((gPhysBase + args->memSize) & ~PAGE_MASK) − gPhysBase` (`X/osfmk/arm64/arm_vm_init.c:1847`); a non-zero `memSizeActual` becomes `max_mem_actual` (`:1849-1855`), which scales the limits at start-up (3 GiB and up gives `scale = 2` below 8 GiB, `X/osfmk/kern/startup.c:972-986`) and makes `ml_get_booter_memory_size()` return the difference (`X/osfmk/arm/machine_routines_common.c:1166-1181`), recorded as `booter_size` (`X/osfmk/vm/vm_resident.c:1216`).
- `dram-base` and `dram-size` are mandatory, on pain of "Unable to find 'dram-base' entry in the 'chosen' DT node" (`X/osfmk/arm/arm_init.c:627-636`); their one consumer in 8796 is `is_dram_addr()` in `wimg_to_pte()` (`X/osfmk/arm/pmap/pmap.c:5657`).
- On our bench (`0x0+0x3f400000`, `0x40000000+0xc0000000`; `/reserved-memory` children with a `reg`: `0x0+0x80000`, `0x3fd23240+0x37` and one of length 0, with no `memreserve` line; `logs/uart_20261206-044604.log:263-267`), the same algorithm would give `memSizeActual = 0xff400000` and a managed range ending at `0x3fd23000`, the second of those children being the first reservation above the kernel (inferred).
- Our loader holds the same rule in its source, without the rounding to 4 KiB, with the payload's window as one more cap and with a reservation counted when its start, not its end, is above the kernel (`bootloader/src/boot.c:150-209,246,269`), and it passes `memSizeActual = memSize` (`:319`) and `dram-base = phys_base` (`:284`).
- The bench does not show that clipping: the eleven captures of 2026-12-06 that reach the handoff all end at `ram end 0x3f400000`; the one of 04:46 prints the reserved child `0x3fd23240+0x37` at line 266 and `ram end 0x3f400000` at line 290 (`logs/uart_20261206-044604.log`), where the walk of `:187-201` reads as if the end should be `0x3fd23240` (inferred from the source); the cause was not looked for here, and no test under `tests/` names `usable_ram_end()`.

## 3. The 23 commits

From `git log --reverse --stat ac9718f..0c7ff38`: 23 commits, 214 file touches, +4702/−448 counted commit by commit, so with the tracing that was later removed counted twice; the net diff against the base is +4412/−158 ([earlier note](2026-12-05-xnu-on-pi-reference.md), section 1).
The verdict is for `xnu-8796` with our patches: **applies as an idea** when the logic carries as it stands (already ours, or for a planned patch); **needs adaptation** when it must be reworked for our tree; **not applicable** when it is BCM2711 hardware, their userland, a reduced configuration we do not build, or a step later superseded.

| sha | subject | files | size | purpose | for `xnu-8796` |
|---|---|---|---|---|---|
| `ca29a30` | get a successful build for BCM2711 | 17 | +178/−34 | machine configuration, board header, pmap without SART and UAT, empty `APPLY_TUNABLES`, stubs | applies as an idea: ours are 0008 to 0012 and 0015; SPTM, Tightbeam and Large Memory do not exist in 8796; the `casa` replacement is for the Cortex-A72, and our BCM2712 build keeps `casa` (`X/osfmk/arm/commpage/commpage_asm.s:276`) |
| `2e27db0` | Add BCM2711 Darwin configuration and BearSSL provider | 69 | +1218/−109 | Darwin platform, reduced configuration, BearSSL digests and PRNG, pthread in the image, expert and CPU driver | needs adaptation: the wait for all CPUs in `kernel_bootstrap_thread` goes to 0038; the `!MACH_KDP` guards only if that option ever goes (ours keeps it); the platform switch and BearSSL have no counterpart |
| `03371d2` | Add BCM2711 GIC dispatch and interrupt-driven console input | 20 | +1319/−71 | IOKit `IOInterruptController` over the GIC, PL011 receive interrupt, opt-in tests | needs adaptation: for 0037; our GIC is `pexpert/arm/pe_gicv2.c` (0021) and our PL011 driver (0014) has no interrupt members; the tests stay BCM2711 |
| `85978b0` | Boot an HFS RAM-disk root and validate 4 KiB BCM2711 userspace | 15 | +133/−15 | built-in HFS, `md` root without a storage provider, no AMFI, 4 KiB user page shift | needs adaptation: boot-CPU-first registration goes to 0038; `ARM64_USER_PAGE_SHIFT 12` must not be taken; HFS comes from their fork (0044); AMFI is our 0029 and MD5 our 0033 |
| `f6f80f1` | Enable BCM2711 networking dependencies for launchd Unix sockets | 18 | +96/−10 | selects the network stack for Unix sockets; no driver | not applicable: the configuration of their reduced kernel, partly undone by `01630b3`; ours builds networking already |
| `89206c0` | Use normal Mach message options in standalone libsyscall | 1 | +2/−1 | no simulator voucher fallback | not applicable: their rebuilt libsyscall |
| `0939228` | Start BCM2711 serial input only once | 1 | +7/−0 | atomic guard in `serial_keyboard_init()` | applies as an idea: with 0037; the same function is at `X/osfmk/console/serial_general.c:52` |
| `0eb567b` | Add BCM2712 board configuration | 6 | +88/−9 | `MASTER.arm64.bcm2712`, `BCM2712.h`, `board_config.h`, `-mcpu=cortex-a76` | applies as an idea: ours is 0015 with the opposite page choice; `PLATFORM_FOR_CONFIG` and `ARM64_LARGE_MEMORY` do not exist in 8796 |
| `21d9e9e` | Boot XNU on BCM2712 hardware | 27 | +1267/−41 | GIC core and PSCI calls, IOKit CPU, expert, interrupt controller and serial, Affinity1 mask | needs adaptation: for 0037 and 0038; `reset_vector_vaddr` does not exist in 8796, where `ml_vtophys(&LowResetVectorBase)` is the call used for that address (`X/osfmk/arm64/cpu.c:1087`) |
| `095d7a7` | Respect GIC security ownership on BCM2712 | 1 | +22/−14 | no `GICD_IGROUPR` write from NS-EL1; a fuller validation | applies as an idea: to the driver of 0021 and to Q33 |
| `2eef906` | Trace BCM2712 secondary CPU startup | 2 | +32/−2 | raw PL011 checkpoints on the MMU-off reset path | applies as an idea: a temporary technique for 0038, not a patch to keep |
| `8d14bb9` | Use unique labels in BCM2712 UART trace | 1 | +2/−2 | a label local to the macro | not applicable: a fix to the trace of `2eef906`, removed with it |
| `2699f75` | Publish BCM2712 reset metadata to secondaries | 1 | +5/−0 | flush `ResetHandlerData` | not applicable: reverted by `847130f` and landed again in `f41618e` |
| `847130f` | Address BCM2712 CPU data from the reset vector | 2 | +16/−5 | `CpuDataEntries` taken PC-relative, `ResetHandlerData` no longer read | not applicable: superseded by `f41618e` |
| `3bc00ae` | Index BCM2712 CPU data by Affinity1 | 1 | +11/−10 | direct slot index | not applicable: superseded by `f41618e`; its comment is the hardware fact, "Affinity1 is the logical CPU slot" |
| `f41618e` | Publish BCM2712 reset data before starting secondary CPUs | 4 | +14/−19 | point-of-coherency flushes of `const_boot_args`, `cpu_ttep` and `ResetHandlerData`; no `__ARM_COHERENT_IO__` | applies as an idea: for 0038; the three flushes are missing from 8796 and the macro is already absent from our board header |
| `2426119` | Enable XNU PAN handling on Cortex-A76 | 1 | +3/−0 | `__ARM_PAN_AVAILABLE__ 1` | applies as an idea: already ours as 0030, same stall and same cure |
| `7ab72db` | Remove temporary Broadcom startup tracing | 6 | +3/−49 | drops the UART marks and the register dump | not applicable: a cleanup; keep only its habit of logging `CPU_ON` on failure |
| `157c972` | Treat empty shared regions as informational events | 1 | +5/−1 | a trace goes from error level to information | applies as an idea: the same trace is at `X/bsd/vm/vm_unix.c:2122`; it only matters when dylibs load without a shared cache |
| `bd12e01` | Map the BCM2711 watchdog before panic restart | 1 | +7/−1 | the `PM` watchdog mapped in `start()`, not in the panic path | not applicable: the `PM` block of BCM2711; BCM2712 restarts through `PSCI_SYSTEM_RESET` |
| `01630b3` | Disable networking for standalone Broadcom console kernels | 5 | +3/−49 | drops `NETWORK_BASE`, undoes the BearSSL network crypto | not applicable: their console kernels; ours keeps networking |
| `b80a4ff` | Feed BCM2712 hardware entropy into the kernel PRNG | 10 | +253/−1 | RNG200 reader, PRNG reseed hook, `entropy-source` gate, a sysctl | needs adaptation: the reader and the gate are independent of page size, but the hook sits in `register_and_init_prng()`, which nothing calls in our tree before 0036 |
| `0c7ff38` | Support console resizing and fdesc; fix sigsuspend event wakeups | 4 | +18/−5 | `TIOCSWINSZ` allowed on the console, `sigsuspend` loops until a signal, `fdesc` | applies as an idea: `X/bsd/dev/arm/km.c:200` and `X/bsd/kern/kern_sig.c:853-887` hold the code the commit changes, with the single `tsleep0` of `sigsuspend_nocancel` and none in `sigcontinue`; `fdesc` is a configuration option, in our `FILESYS_DEV` and `FILESYS_DEBUG` only |

Counts: 9 apply as an idea, 5 need adaptation, 9 are not applicable.

- Measured at the tip: `R/iokit/Kernel/arm/BCM2712InterruptController.cpp`, its header and `BCM2712Serial.cpp` are the BCM2711 files with the chip name replaced (a `diff` of each pair after `sed`).
- `BCM2712CPU.cpp` differs from its BCM2711 twin in the release mechanism only: `cpu-release-addr` and a spin table there, `psci-entry-addr` and `PSCI_CPU_ON` here.
- Thirteen commits carry a subject only; their reasons are in code comments or in the messages of the ten that have a body.
- Four bring-up sequences show in the order: the GIC's security view (`21d9e9e`, `095d7a7`), the secondary entry (`2eef906` to `f41618e`, closed by `7ab72db`), PAN (`2426119`) and entropy (`b80a4ff`).

## 4. The hardware knowledge of BCM2712 in these commits

For each item: the commit, the file, the register or property as the source names it, what the author says the firmware leaves behind, and where each number comes from.
"Firmware device tree" means our pinned blob, decompiled (`DTB:n`); the reference reads it at run time and quotes none of it.
The full register lists of the GIC driver are in the earlier note, section 4.

### Secondary CPUs (`21d9e9e`, `f41618e`; bring-up `2eef906`, `8d14bb9`, `2699f75`, `847130f`, `3bc00ae`, `7ab72db`)

- The calls: `PSCI_CPU_ON_64 0xc4000003U` and `PSCI_SYSTEM_RESET 0x84000009U`, both through `smc #0` (`R/osfmk/arm64/machine_routines_bcm2712.c:34-35,358,364`).
- The arguments, in `BCM2712CPU::startCPU`: the target is `reg` of the CPU node, the entry is `psci-entry-addr`, and the context is the physical address of XNU's `LowResetVectorBase`, `ml_vtophys(reset_vector_vaddr)` (`R/iokit/Kernel/arm/BCM2712CPU.cpp:145-146`).
- The entry is the loader's own trampoline: "PSCI CPU_ON enters a secondary at EL2 when EL2 is available. x0 carries XNU's physical low-reset-vector address as the PSCI context value" (`L/loader/start.S:31-32`); the trampoline sets `HCR_EL2.RW`, `CNTHCTL_EL2`, `CNTVOFF_EL2` and `CPTR_EL2` as for the boot CPU and returns to EL1h with the MMU off (`L/loader/start.S:48-70`).
- So the firmware never runs a secondary through the kernel image: "Firmware holds secondary CPUs in PSCI" (`L/loader/start.S:8`).
- The identity of a core is `MPIDR_EL1` Affinity1: `and x0, x15, #0xFF00 // BCM2712 core number is in Affinity1` in `reset_vector` (`R/osfmk/arm64/start.s:153-154`, from `21d9e9e`), which then walks the CPU data entries until `CPU_PHYS_ID` equals that value (`R/osfmk/arm64/start.s:160-172`); `BCM2712CPU::start` reads `reg` of its node, `0x000`, `0x100`, `0x200` or `0x300`, and `ml_processor_register` publishes it as `cpu_phys_id` before `startCPU` can run (`R/iokit/Kernel/arm/BCM2712CPU.cpp:73-92,107`, `R/osfmk/arm64/machine_routines.c:1649,1681`).
- The same values are in the firmware device tree: `cpu@0` has `reg = <0x00>`, `cpu@1` `<0x100>`, `cpu@2` `<0x200>`, `cpu@3` `<0x300>`, each with `enable-method = "psci"` (`DTB:160-242`), and `/psci` has `method = "smc"` and `compatible = "arm,psci-1.0", "arm,psci-0.2"` (`DTB:275-278`); the loader refuses the board otherwise (`L/loader/Firmware.swift:140-148,270-280`).
- What a secondary needs before its MMU is on, published by the boot CPU: `const_boot_args` and `cpu_ttep` in `arm_init` ("start_cpu reads these globals before enabling its MMU and data cache", `R/osfmk/arm/arm_init.c:642-645`), and `ResetHandlerData` in `cpu_machine_idle_init` ("The low reset vector reads this pointer with its MMU/cache off. cpu_start() separately publishes the selected entry and CPU data", `R/osfmk/arm64/cpu.c:1223-1227`).
- Those flushes must be real: `BCM2712.h` does not define `__ARM_COHERENT_IO__`, because "an MMU-off Cortex-A76 secondary cannot observe dirty cache lines" (`R/pexpert/pexpert/arm64/BCM2712.h:16-18`, from `f41618e`).
- The path that got there: flush `ResetHandlerData` (`2699f75`); stop reading it from the reset vector and take `CpuDataEntries` PC-relative instead (`847130f`); index the table by Affinity1 directly (`3bc00ae`); then the real flushes and the shared lookup again (`f41618e`, "Validated four-CPU startup on Pi 5 candidate 12").
- Our `cpu_start()` already flushes the entry and the CPU data of the target (`X/osfmk/arm64/cpu.c:923-924`) and, like the reference before `f41618e`, nothing else.
- IPIs: `GICD_SGIR = (target << 16) | (1U << 15) | BCM2712_GIC_IPI`, with `BCM2712_GIC_IPI 0U` (`R/osfmk/arm64/machine_routines_bcm2712.c:312-313`); bit 15 carries no comment there, and the BCM2711 file at `2e27db0` called it "NSATT set for the Group 1 SGI configured above".
- Order: `bcm_wait_for_all_cpus()` blocks `kernel_bootstrap_thread` on `gIOAllCPUInitializedKey` before the user bootstrap (`R/iokit/Kernel/arm/BCM2712CPU.cpp:21-24`, `R/osfmk/kern/startup.c:925`), and an AP waits for the boot CPU to register first, because "AP startup can immediately cause an IPI from the boot CPU" (`85978b0`, `BCM2712CPU.cpp:102-106,116-118`).
- By the author's account it holds under load: "The Pi 5 hardware run passed all eight stages and all 2,048 cycles on 2026-09-04", with 256 bound fork/exec cycles on every CPU (`L/support/runtime.md:118-122`).

### The GIC's security ownership (`21d9e9e`, `095d7a7`)

- The driver never writes `GICD_IGROUPR`: "BL31 assigns normal-world sources to Group 1. GICD_IGROUPR is a secure-view ownership register and is not configured from NS-EL1" (`095d7a7`, `R/osfmk/arm64/machine_routines_bcm2712.c:112-114`); `21d9e9e` still set the bit of each configured source and read the register back, and `095d7a7` removed both.
- It enables one group only: `GICD_CTLR = 1` ("The non-secure distributor view exposes EnableGrp1 as bit zero", `:335-336`) and `GICC_CTLR = 1` ("Enable the non-secure Group 1 CPU interface. EOImodeNS remains zero, so EOIR both drops priority and deactivates the source", `:291-294`).
- The BCM2711 twin, which the comment says runs under QEMU, does the opposite: `GICD_IGROUPR = 0xffffffff`, `GICC_CTLR = 7` ("AckCtl lets common IAR acknowledge Group 1 in QEMU's secure view") and `GICD_CTLR = 3` (`R/osfmk/arm64/machine_routines_bcm2711.c:265,278-281,323`).
- What it expects to find, on pain of "BCM2712: GIC validation CPU %u target=0x%x stored=0x%x enabled=0x%x pri=0x%x/0x%x cfg=0x%x pmr=0x%x ctlr=0x%x bpr=0x%x": SGI 0 and PPI 27 enabled, at priorities `0x40` and `0x60`; PPI 27 level-triggered; one CPU target, read from `GICD_ITARGETSR` byte 0; `GICC_PMR & 0xf0 == 0xf0`; `GICC_CTLR & 1 == 1`; `GICC_BPR` at most 3 (`:221-250`).
- The other registers it names: `GICD_TYPER` (the number of INTIDs in bits 4 to 0, capped at 1020), `GICD_ISENABLER`, `GICD_ICENABLER`, `GICD_ISPENDR`, `GICD_ICPENDR`, `GICD_ICACTIVER`, `GICD_IPRIORITYR`, `GICD_ITARGETSR`, `GICD_ICFGR`, `GICD_CPENDSGIR`, `GICC_IAR`, `GICC_EOIR` (`:14-32`); INTID 1023 is spurious and 1022 a panic (`:150-156`).
- So the driver is written for a kernel in Non-secure state, which the board accepts by the author's account: the firmware leaves the normal-world sources already in Group 1, and the kernel neither sees nor changes the group of an interrupt.
- The loader never touches the GIC: its two offsets are hard-coded and written into the ADT only (`L/loader/Loader.swift:11-12,796-805`); they equal the firmware device tree, `interrupt-controller@7fff9000` with `reg = <0x7fff9000 0x1000 0x7fffa000 0x2000 …>` (`DTB:661-663`).
- The interrupt count comes from `GICD_TYPER` at run time; `GICD_TYPER`, `GICD_IIDR` and `GICC_IIDR` were printed until `7ab72db`, and no value is recorded in the clone.

### The timer

- PPI 27 as a plain IRQ, level, priority `0x60`, served by the bare handler before any dispatch (`R/osfmk/arm64/machine_routines_bcm2712.c:158-161,283`).
- The firmware device tree lists it third of four PPIs: `interrupts = <0x01 0x0d 0xf08 0x01 0x0e 0xf08 0x01 0x0b 0xf08 0x01 0x0a 0xf08>` (`DTB:2555`).
- `CNTFRQ_EL0` is passed by the loader as `timebase-frequency` and `fixed-frequency`; no value is recorded in the clone.

### The UART and its interrupt (`03371d2`, `21d9e9e`; front repository `57ed11a`)

- Address: `uartOffset 0x7d00_1000` and `socBase 0x10_0000_0000`, hard-coded in the loader (`L/loader/Loader.swift:9-10`), which checks the first cell of the FDT `reg` against it (`L/loader/Firmware.swift:257-259`); the firmware device tree has `serial@7d001000`, `reg = <0x7d001000 0x200>` (`DTB:380-382`).
- Interrupt: `interrupts = <0x00 0x79 0x04>` in the firmware device tree (`DTB:383`), SPI 121; the loader takes it from the FDT at run time, accepts SPI 120 or 121 only, and writes `uartINTID = spi + 32` into the ADT (`L/loader/Firmware.swift:262-268`).
- Why from the FDT: "Keep the D0 overlay on the card: without it, the base DTB describes the wrong receive interrupt on D0 even though polled UART output still works" (`L/loader/README.md:82-84`), and "Candidate 12's firmware-derived INTID 152 restores UART input" (`:233-234`).
- The firmware's divisor stays: no write to `IBRD` or `FBRD` anywhere in the driver, and the loader changes `UARTCR` only by `0x301`, "enable receive as well as transmit" (`L/loader/Loader.swift:977-982`); by the `CR` bits of our own header, `0x301` is enable, transmit and receive (`bootloader/include/pl011.h:20-22`).
- The kernel arms the receive, timeout and error interrupts, `PL011_RX_IRQS ((1U << 4) | (1U << 6) | (0xfU << 7))`, with `UARTIFLS = 0` ("RX threshold 1/8 FIFO + receive timeout"); transmit stays polled (`R/pexpert/arm/pe_serial.c:208,694,770,1159`).

### Entropy (`b80a4ff`; front repository `6cd26ec`)

- The block: RNG200 at `0x107d208000`, mapped for `0x28` bytes by the kernel (`R/osfmk/arm64/bcm2712_entropy.c:55`) and at `0x10_7d20_8000` by the loader (`L/loader/Loader.swift:660`); both addresses are hard-coded.
- Where the number comes from: the author cites "the upstream Broadcom RNG200 driver" (`iproc-rng200.c`) and the BCM2712 device tree (`L/support/entropy.md:11-13`); the firmware device tree has `rng@7d208000`, `reg = <0x7d208000 0x28>`, `compatible = "brcm,bcm2711-rng200"`, `status = "okay"` (`DTB:859-864`).
- The registers, as offsets in `R/pexpert/pexpert/arm64/bcm_rng200.h`: control at `0x00` (bits `0x1fff`, bit 0 enables), `0x04` and `0x08` (a reset bit each), interrupt status at `0x18` (write 1 to clear; `0x80000020` are failures), FIFO data at `0x20`, FIFO count at `0x24` (bits `0xff`).
- The read (`bcm_rng200.h:19-69`): reset, enable, then whole blocks of four words, "At most four FIFO reads; never waits"; a block that is all zero, all one, or equal to the previous one is a failure, as is the status mask.
- The loader draws 256 bytes within one second of `CNTPCT` ("Never substitute timer data or a constant"), discards the first block, erases the seed on failure and stops the boot (`L/loader/Entropy.c:34-65`).
- What the firmware leaves behind: nothing is assumed, the loader resets the block itself, and the kernel must find it as the loader left it: `bcm2712_entropy_start` panics with "BCM2712 RNG200 lost healthy loader state" unless control bits `0x1fff` read `1` and the status has no failure bit (`bcm2712_entropy.c:53-63`), because "Preserve loader initialization and latched health faults; never reset here".
- At run time: one 64-byte batch per second at most, hashed by SHA-512 with the timing collector (`R/osfmk/prng/prng_random.c:336-353`); a FIFO stalled for five seconds is a panic (`bcm2712_entropy.c:99-104`).
- The gate: the kernel panics with "BCM2712 requires an RNG200-seeded loader" unless `/chosen/entropy-source` is `rng200` (`R/pexpert/gen/pe_gen.c:187-195`); the sysctl `kern.bcm2712_entropy_batches` counts the batches (`R/bsd/kern/kern_sysctl.c`).
- The author's result on a Pi 5, 2026-09-04: "RANDOM hardware reseed PASS: batches=3 -> 4" (`L/support/entropy.md:78-80`).

### PAN (`2426119`)

- `__ARM_PAN_AVAILABLE__ 1` in `BCM2712.h`, with "Cortex-A76 sets PAN on EL1 exception entry with XNU's SCTLR.SPAN=0. Use XNU's existing copyio guards to access user memory deliberately" (`R/pexpert/pexpert/arm64/BCM2712.h:12-14`).
- The stall it cured: "This fixes the first EL0 open syscall stalling when the kernel accesses its pathname" (commit message): the one our patch 0030 met under QEMU.
- Our bench answers the question for its own core: `ID_AA64MMFR1_EL1 = 0x0000000010212122`.

### The watchdog (`bd12e01`, BCM2711 only)

- BCM2711: the `PM` watchdog of `/arm-io/watchdog`, `reg = <0x00100000, 0x1000>` (`L/loader/Loader.swift:807-812`), with `BCM2711_PM_RSTC 0x1c`, `BCM2711_PM_WDOG 0x24`, password `0x5a000000`, `BCM2711_PM_RSTC_WRCFG_CLEAR 0xffffffcf`, `BCM2711_PM_RSTC_FULL_RESET 0x20` and ten ticks of 1/65536 s (`R/iokit/Kernel/arm/BCM2711PlatformExpert.cpp:14-18,83-91`, from `2e27db0`).
- `bd12e01` maps it in `start()` because "Panic restart cannot allocate mappings or acquire VM locks".
- BCM2712 has no watchdog node and no watchdog driver: the expert restarts with `bcm2712_psci_system_reset()` for `kPERestartCPU`, `kPEPanicRestartCPU` and `kPEPanicRestartCPUNoCallouts` (`R/iokit/Kernel/arm/BCM2712PlatformExpert.cpp:42-47`).
- The firmware device tree does describe one, unused by the reference: `watchdog@7d200000`, `reg = <0x7d200000 0x604>`, `compatible = "brcm,bcm2712-pm", "brcm,bcm2835-pm-wdt"`, `system-power-controller` (`DTB:391-399`).
- The BCM2711 constants carry no citation in the commit: the author's own, from a Broadcom source or from a measurement; the file does not say.

### SD card and networking

- None of either.
- The root is an HFS+ RAM disk; "SD storage and persistent HFS+" is the second milestone of `L/support/next-steps.md:70-80`, to begin with "Identify the Pi 5 controller".
- `f6f80f1` switched the network stack on for Unix sockets and states "No physical network driver is added"; `01630b3` switched it off again, so socket calls return `ENOSYS` (`L/support/console.md:56-58`).

### Not verified here

- The meaning of bit 15 in `GICD_SGIR` (above) was not checked against the ARM manual.
- The register map of RNG200 is cited by the author to `iproc-rng200.c`; it was not read at our Linux pin.

## 5. What our loader and ADT writer should take

Our loader runs with the MMU and the caches off (`bootloader/src/start.S:95-105`), so the identity map and the point-of-coherency clean of the reference (`L/loader/start.S:86-119,143-165`) are not needed.
Its UART initialisation reaches the reference's `UARTCR` value: `CR = 0`, `LCRH` = 8 data bits with the FIFO, `IMSC = 0`, `ICR = 0x7ff`, then `CR = UARTEN | TXE | RXE`, the `0x301` that the reference ORs into the firmware's value instead (`bootloader/src/pl011.c:24-28`, `bootloader/include/pl011.h:20-22`, `L/loader/Loader.swift:979-982`); nothing in `bootloader/` calls `pl011_set_baud()`, so the divisor stays.
It enables FP/SIMD before the jump, as the reference does at entry (`L/loader/start.S:83-84`); that the reference never hit our patch 0035 is inferred from that line.

### `bootloader/`

1. `src/boot.c:319`, `memSizeActual`: decide between today's value (`memSize`) and the reference's (the sum of every bank).
   A bank sum needs a new function, since `usable_ram_end()` (`:150-209`) keeps only the bank that holds the kernel.
   Reporting the whole RAM would make 8796 scale its limits for a 4 GiB machine and record about 3 GiB as the booter's (`X/osfmk/kern/startup.c:972-986`, `X/osfmk/arm/machine_routines_common.c:1166-1181`), which is honest only as a report: the VM would still manage 964 MiB.
   Keeping `memSizeActual = memSize` until the upper bank is managed is the conservative choice (inferred).
   The reservation rule comes with it: on our bench the reference would stop at `0x3fd23000` (section 2), and the first step is to learn why `usable_ram_end()` does not.
2. `src/boot.c:284-285`, `dram-base` and `dram-size`: keep them; their one consumer in 8796, `is_dram_addr()`, would tell the reference's `0x0008_0000` from our `phys_base` only for a mapping between the two (inferred).
3. `src/start.S:45-52`: the park test reads `MPIDR_EL1.Aff0`, which the firmware device tree gives as 0 on every core of this SoC (`DTB:160-242`; "A76 core number is Aff1", `L/loader/start.S:8`), so it never names a secondary; it is harmless only because the firmware does not start one there (the author's statement).
   For 0038, test Affinity1 as the reference does (`L/loader/start.S:7-10`).
4. For 0038, a `psci_secondary_entry` trampoline (`L/loader/start.S:31-70`), whose address the loader writes into `psci-entry-addr` of each CPU node, as it patches `timebase-frequency` (`src/boot.c:286`).
5. `src/fdt.c`: the read-only checks the reference makes before it promises SMP, each a `fdt:` line for the journal: `/psci` `method = "smc"`, four CPU nodes with `enable-method = "psci"` and `reg` equal to `n << 8`, the debug UART's `interrupts` (`L/loader/Firmware.swift:256-280`).
   Its `PSCI_VERSION` call (`L/loader/start.S:178-184`) is a call into the EL3 firmware: a deliberate step on the bench, not a silent one.
6. `src/boot.c:129-145`, `random_seed()`: for 0042, the RNG200 protocol of `L/loader/Entropy.c` and `R/pexpert/pexpert/arm64/bcm_rng200.h` replaces the xorshift.
   The address `0x107d208000` needs a row in [docs/facts.md](../facts.md) and [docs/hardware/pi5.md](../hardware/pi5.md) first: it is in the firmware device tree (`DTB:859-864`), and the register map must be sourced at our Linux pin.
7. A diagnostic mode like `DIAGNOSTIC=1`: RAM banks, reservations, usable range, UART INTID, PSCI version, counter frequency, then a UART echo loop (`L/loader/Loader.swift:948-959`), which tests receive on the bench without a kernel.
8. `config.txt` for the SD path, when we document it: `kernel_address=0x80000`, `device_tree_address=0x10000000` (the firmware's DTB away from the loader and its payload), `enable_uart=1` (`L/loader/README.md:62-72`).

### `tools/adt/adt.py`

1. CPU nodes (`:190-199`), for 0038 and not before: add `device_type` = `cpu`, `compatible` = `brcm,bcm2712-cpu`, `enable-method` = `psci`, `psci-entry-addr`, `l2-cache-size` (0x80000 is in the firmware device tree, `DTB:176`), `l2-cache-id` and `cluster-core-id`; add `cpu1` to `cpu3` with `state` = `halted` and `reg` 0x100, 0x200, 0x300.
   `psci-entry-addr` is a run-time value, so the loader patches it.
2. `uart0` (`:205-208`), for 0037: add `interrupt-parent` and the four-cell `interrupts`, `<INTID, 1, 0xa0, 0>`, with the INTID patched from the FDT at run time (SPI 121, INTID 153, in the base firmware tree; SPI 120, INTID 152, with the D0 overlay).
3. `gic` (`:210-216`): ours declares `#interrupt-cells` = 3 and a `timer` node with three cells; the reference's controller decodes four.
   0037 decides: adopt the four-cell form, or decode our three cells in the controller of 0021.
4. `chosen` (`:179-188`): `entropy-source` = `rng200` on the day the loader seeds from RNG200, and not before, since the kernel check of `b80a4ff` panics without it.
5. No change: `ranges` (`:203`) has three words where the reference has two, and XNU reads the second; the `timer` node (`:218-222`) is read by `pe_gicv2.c`.
6. Optional: a `/psci` node (`compatible` = `arm,psci-0.2`, `method` = `smc`), and `/pram` with `embedded-panic-log-size` for a 512 KiB panic buffer that 8796 maps with `ml_io_map_wcomb` (`X/pexpert/arm/pe_init.c:122-142`).
7. Tests: the fixtures of `L/loader/test-loader.py:117-143` (one bank of 8 GiB, discontiguous banks, a reservation hole, a reservation map hole, a high reservation, firmware below the kernel) are a ready table for the bank sum of item 1.

## 6. Which of our open questions these commits answer

From [docs/open-questions.md](../open-questions.md).

| Question | What the reference answers | Still needs the bench |
|---|---|---|
| Q4 | The policy, which is ours too: clip at the end of the bank that holds the kernel or at the first reservation above it, a `/reserved-memory` child with a `reg` counting like an entry of the reservation map. Its diagnostic prints the ranges, but the clone records no value. | Nothing from the reference: our banks and reserved children are measured (`logs/uart_20261206-044604.log:263-267`); why our loader still reports `ram end 0x3f400000` is ours to find (section 2). |
| Q5 | Nothing numeric: `GICD_TYPER`, `GICD_IIDR` and `GICC_IIDR` were printed until `7ab72db` and no value is in the clone. The INTID count is taken from bits 4 to 0 of `GICD_TYPER`. | For `GICD_PIDR2` and `GICC_IIDR` only: our kernel already reads 320 interrupts and 4 CPU interfaces ([docs/facts.md](../facts.md), "GIC as the kernel finds it"). |
| Q11 | By its example, both: the bare handler keeps the timer, the IPIs and the acknowledge; the IOKit `IOInterruptController` owns the SPIs and the per-CPU PPIs. | No. |
| Q12 | By the author's account, yes: the kernel that runs on the board takes PPI 27 as a plain IRQ, level, priority 0x60. | Yes, on our kernel. |
| Q13 | By the author's account, yes: `PSCI_CPU_ON` `0xc4000003` by `smc #0`, target = MPIDR, entry = the loader's trampoline, context = the physical `LowResetVectorBase`. | Yes. |
| Q14 | Partly: the firmware's 115200 divisor is kept and the loader enables receive itself, by `0x301` in `UARTCR`; on a D0 board the interrupt is SPI 120. | Yes: receive on the Pi 5. |
| Q15 | Nothing new: the second word of `ranges` is `0x10_0000_0000`. | No. |
| Q26 | Sidestepped: the firmware holds the secondaries in PSCI, so there is no parked core to wake, and `CPU_ON` enters the loader's trampoline, not a parked loop. | Yes: confirm that no secondary ever enters our loader. |
| Q28 | Nothing in the 23 commits asks for the 12377 base: the five adaptations are for the shape of our tree, none for the page size. | No. |
| Q29 | No new value: the loader passes `CNTFRQ_EL0` as `timebase-frequency`, as ours does. | Already measured on our bench. |
| Q33 | By the author's code: Non-secure. NS-EL1; BL31 owns `GICD_IGROUPR`; bit 0 of `GICD_CTLR` and of `GICC_CTLR` enables Group 1. | Yes, for the state: nothing of ours reads it yet; the timer half is on the bench, since the boot of 04:46 reaches `BSD root: md0` (`HIL_JOURNAL.md:436-439`). |
| Q34 | Confirmed on our bench (PAN is present); the reference met the same stall and cured it the same way. | Done. |
| Q35 | Not answered; two differences to weigh: the reference matches on the nub name `device-tree` at score `1000:32`, and publishes the `cpus` and `arm-io` nubs in its own `processTopLevel`. | Yes. |
| Q36 | Nothing on the exit: the only change of the 23 commits under `bsd/kern/kern_exec.c` is `MACH_KDP` guards (`2e27db0`). Its stage-1 entry makes no stack access before its first `write`, and its first one keeps the alignment the kernel gave (`L/userspace/static.S:5-27,43-45`), so it neither supports nor rules out the lead of the question. | Yes: the four instructions of the lead, one boot. |
| Q37 | Not given: one contiguous range, the upper bank only counted in `memSizeActual`, and "full use of the discontiguous RAM banks remains future kernel work" (`L/loader/README.md:148-153`); the ADT carries nothing for it, and 8796 reads one `memSize` as well (`X/osfmk/arm64/arm_vm_init.c:1847`). | Yes: a kernel change that manages a second range, to design; nothing of the reference to test. |
| Q38 | Its loader's diagnostic ends in a UART echo loop, which tests receive without a kernel (`L/loader/Loader.swift:948-959`); its kernel takes input on the author's Pi 5 D0 by the receive interrupt, with the INTID read from the firmware tree (`L/loader/README.md:233-234`). | Yes: send bytes through the PiKVM and read the echo. |

Not answered: Q1 and Q2 (the firmware's 115200 is kept); Q7 and Q8 (it boots from an SD card only), and nothing new for Q9 and Q10 (the boot of 2026-12-06 got past both, `HIL_JOURNAL.md:425-447`), Q30 and Q31; Q16, Q17 and Q18 (no SD card, no framebuffer, a rebuilt userland); Q19 to Q25 and Q27 (nothing); Q32 (no `CTR_EL0` value recorded in the clone; our bench has answered it).

## 7. What we take, in order

1. The loader, before any kernel change: test Affinity1 for the park, read the PSCI method and the CPU `reg` of the firmware tree, take the UART INTID from it, sum every `/memory` bank and print the total; all of it is loader work, ahead of the kernel side of 0037 and 0038.
2. 0035 stays first, on the bench; the reference enables FP/SIMD in its loader before XNU runs (`L/loader/start.S:83-84`), as ours does, and carries no fix on the kernel side.
3. 0036, then 0042: the RNG200 protocol from the loader, the `entropy-source` gate and the kernel reader, which are independent of page size, once the address has its row in [docs/facts.md](../facts.md).
4. 0037: keep the timer and the IPIs in the pexpert handler, as the reference keeps them in its bare handler; add the IOKit controller over it; add the PL011 receive interrupt with the single-start guard of `0939228`.
5. 0038: `and x0, x15, #0xFF00` in `reset_vector`; the three flushes of `f41618e`; PSCI `CPU_ON` through the trampoline of the loader; the boot CPU registered first; the wait for all CPUs before the user bootstrap; never a write to `GICD_IGROUPR`.
6. With 0038 or before it: `PSCI_SYSTEM_RESET` in the `haltRestart` of our expert, the only restart path the reference has for BCM2712, which gives the bench a clean reboot.
7. Not taken: the 4 KiB policy and `ARM64_USER_PAGE_SHIFT 12`, BearSSL, the Darwin platform, the standalone userland, the BCM2711 spin table and `PM` watchdog.
8. Left open: the upper 3 GiB bank stays unused, since the reference gives XNU one contiguous range too.

## 8. Sources

- Front repository, local clone (`make refs`), `tansanrao/xnu-on-pi` at `684b06f`: `loader/README.md`, `loader/Loader.swift`, `loader/Firmware.swift`, `loader/start.S`, `loader/Makefile`, `loader/linker.ld`, `loader/Entropy.c`, `loader/kernel_blob.S`, `loader/root_blob.S`, `loader/sdimage.py`, `loader/test-loader.py`; `support/entropy.md`, `support/next-steps.md`, `support/console.md`, `support/session.md`, `support/runtime.md`, `support/shell-commands.md` (head), `support/kernel.mk`, `support/platform.mk`, `support/console.mk`, `support/entropy-tests.mk`, `support/bcm2712-entropy-host.h`, `support/rng200-test.c`, `support/panic-test.py`, `support/irq-test.py`; `userspace/init.c` (head), `userspace/static.S`, `userspace/rc`; `.gitmodules`, `.gitignore`, `AGENTS.md`.
- Kernel branch, local clone (`make refs`), `tansanrao/xnu` `xnu-on-pi` at `0c7ff38`: `git log --reverse --stat ac9718f..0c7ff38` and `git show` of the 23 commits `ca29a30`, `2e27db0`, `03371d2`, `85978b0`, `f6f80f1`, `89206c0`, `0939228`, `0eb567b`, `21d9e9e`, `095d7a7`, `2eef906`, `8d14bb9`, `2699f75`, `847130f`, `3bc00ae`, `f41618e`, `2426119`, `7ab72db`, `157c972`, `bd12e01`, `01630b3`, `b80a4ff`, `0c7ff38`.
- Same clone, at the tip: `osfmk/arm64/machine_routines_bcm2712.c`, `bcm2712_interrupt.h`, `bcm2712_entropy.c`, `bcm2712_entropy.h`, `start.s`, `cpu.c`, `machine_routines.c`, `machine_routines_bcm2711.c`; `osfmk/arm/arm_init.c`, `osfmk/kern/startup.c`, `osfmk/prng/prng_random.c`, `osfmk/console/serial_general.c`, `bsd/kern/kern_sig.c`, `bsd/kern/kern_exec.c` (`git diff` of the branch); `pexpert/pexpert/arm64/BCM2712.h`, `bcm_rng200.h`, `pexpert/gen/pe_gen.c`, `pexpert/arm/pe_init.c`, `pexpert/arm/pe_serial.c`; `iokit/Kernel/arm/BCM2712CPU.cpp`, `BCM2712PlatformExpert.cpp`, `BCM2712Serial.cpp`, `BCM2712InterruptController.cpp` and their BCM2711 twins, `BCM2711PlatformExpert.cpp`.
- Ours: [docs/patches.md](../patches.md), [docs/open-questions.md](../open-questions.md), [docs/hardware/pi5.md](../hardware/pi5.md), [docs/facts.md](../facts.md), [the earlier note](2026-12-05-xnu-on-pi-reference.md); `bootloader/src/boot.c`, `main.c`, `adt.c`, `fdt.c`, `pl011.c`, `bootloader/src/start.S`, `bootloader/README.md`, `bootloader/include/boot_args.h`, `bootloader/include/pl011.h`, `tools/adt/adt.py`, `tools/payload/payload.py`, `HIL_JOURNAL.md`, `logs/uart_20261206-044604.log` and a `grep` for `ram end` over every capture of `logs/`; in `third_party/xnu`: `pexpert/pexpert/arm64/boot.h`, `BCM2712.h`, `board_config.h`, `pexpert/arm/pe_init.c`, `pe_serial.c`, `osfmk/arm64/arm_vm_init.c`, `start.s`, `cpu.c`, `osfmk/arm/arm_init.c`, `caches.c`, `machine_routines_common.c`, `pmap/pmap.c`, `osfmk/kern/startup.c`, `osfmk/vm/vm_resident.c`, `osfmk/console/serial_general.c`, `bsd/dev/arm/km.c`, `bsd/kern/kern_sig.c`, `bsd/vm/vm_unix.c`, `libsyscall/mach/mach_msg.c`, `config/MASTER`, `config/MASTER.arm64.bcm2712`.
- The firmware device tree `build/bcm2712-rpi-5-b.dtb` (blob `8a2e69fd`, [docs/facts.md](../facts.md)), decompiled with `dtc -I dtb -O dts`: lines 4, 160-262, 275-278, 380-399, 661-669, 859-864, 2553-2556.
- Not read: `bsd/dev/arm/bcm2711_irq_test.c` and `iokit/Kernel/arm/BCM2711InterruptTests.cpp` (the opt-in tests of `03371d2`); in `L/support/`, `console-build.py`, `session-build.py`, `link-runtime.py`, `console-test.py`, `abi-test.py`, `runtime-checks-test.py`, the two `audit-*.py` and `apple-sources.py`; `support/shell-commands.json`; the `userspace/` probes; and every submodule (none is cloned).
