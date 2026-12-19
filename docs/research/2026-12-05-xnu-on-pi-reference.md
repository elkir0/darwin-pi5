---
title: The xnu-on-pi BCM2712 port as a backport reference
date: 2026-12-05
kind: research
sources: github.com/tansanrao/xnu branch xnu-on-pi (head 0c7ff38, 2026-09-04) and tansanrao/xnu-on-pi
confidence: A for quoted lines; section 9 is analysis
---

# The `xnu-on-pi` BCM2712 port as a backport reference

A read-only analysis of the prior-art BCM2712 port, to backport what it
teaches onto `xnu-8796.141.3` with 16 KiB pages. `R/` is that branch, `X/` our
pinned XNU.

**Correction to one claim below:** the port's `boot_args` is 1152 bytes with
`memSizeActual` at offset 1144, i.e. the layout of `xnu-12377` where
`BOOT_LINE_LENGTH` is 1024. It is *not* byte-identical to our tag: in
`xnu-8796.141.3`, `pexpert/pexpert/arm64/boot.h:26` has `BOOT_LINE_LENGTH 608`
and the struct is 736 bytes. The DarwinTV loader uses the 8796 layout.

**Correction to `docs/facts.md`:** the branch is 23 commits on top of
`xnu-12377.121.6`, not on `xnu-8796.101.5` (that is only the linear-history
merge base of GitHub's compare view).

RESULT

The reference port is not based on xnu-8796.101.5. Branch `xnu-on-pi` is 23 commits on top of `xnu-12377.121.6`: the parent of the first port commit ca29a30 is ac9718f = `xnu-12377.121.6`. "Merge base 8796.101.5" is only the linear-history merge base (GitHub compare: 33 ahead, 0 behind).
It is therefore a forward-based reference: 134 files, +4412/-158 over its own base, and every hunk has to be carried down to 8796.141.3 by hand.
Page size is 4 KiB only because of an explicit override. The GIC, PSCI, PL011 and RNG200 drivers contain no page-size constants.

Notation: `R/` = /tmp/dtv-ref/xnu-on-pi/ (clone, HEAD 0c7ff38). `X/` = ~/dev/darwinTV/third_party/xnu/ (8796.141.3, read-only).
Two things I did beyond the literal clone, both inside the rules:
- `git fetch --depth 1` of commit ac9718f into `R/`, to diff port-only changes (no commits; `git status` clean).
- Read the companion repo `tansanrao/xnu-on-pi` `loader/` files through the GitHub API for section 8 (no clone, nothing written).

1. HISTORY AND FOOTPRINT

- `git log --oneline -40` in the depth-1 clone prints one line: `0c7ff38 Support console resizing and fdesc; fix sigsuspend event wakeups`.
- Head: 0c7ff3823a5e7bc45a6a703fb9484691bfa7b1da, Tanuj Ravi Rao, 2026-09-04.
- History via API, oldest first (all 2026-09-02..05):
  - ca29a30 get a successful build for BCM2711
  - 2e27db0 Add BCM2711 Darwin configuration and BearSSL provider
  - 03371d2 Add BCM2711 GIC dispatch and interrupt-driven console input
  - 85978b0 Boot an HFS RAM-disk root and validate 4 KiB BCM2711 userspace
  - f6f80f1 Enable BCM2711 networking dependencies for launchd Unix sockets
  - 89206c0 Use normal Mach message options in standalone libsyscall
  - 0939228 Start BCM2711 serial input only once
  - 0eb567b Add BCM2712 board configuration
  - 21d9e9e Boot XNU on BCM2712 hardware
  - 095d7a7 Respect GIC security ownership on BCM2712
  - 2eef906 Trace BCM2712 secondary CPU startup
  - 8d14bb9 Use unique labels in BCM2712 UART trace
  - 2699f75 Publish BCM2712 reset metadata to secondaries
  - 847130f Address BCM2712 CPU data from the reset vector
  - 3bc00ae Index BCM2712 CPU data by Affinity1
  - f41618e Publish BCM2712 reset data before starting secondary CPUs
  - 2426119 Enable XNU PAN handling on Cortex-A76
  - 7ab72db Remove temporary Broadcom startup tracing
  - 157c972 Treat empty shared regions as informational events
  - bd12e01 Map the BCM2711 watchdog before panic restart
  - 01630b3 Disable networking for standalone Broadcom console kernels
  - b80a4ff Feed BCM2712 hardware entropy into the kernel PRNG
  - 0c7ff38 (head)
- The port started on BCM2711 (Pi 4) and moved to BCM2712. Every driver has a BCM2711 sibling.
- Files mentioning BCM2712 (31): R/config/MASTER, R/config/MASTER.arm64.bcm2712, R/makedefs/MakeInc.def, R/iokit/KernelConfigTables.cpp, R/iokit/conf/files.arm64, R/iokit/Kernel/arm/BCM2712{CPU,InterruptController,InterruptController.h,PlatformExpert,Serial}.cpp, R/osfmk/conf/files.arm64, R/osfmk/arm64/{Makefile,bcm2712_entropy.c,bcm2712_entropy.h,bcm2712_interrupt.h,cpu.c,machine_routines_bcm2712.c,proc_reg.h,start.s}, R/osfmk/arm/arm_init.c, R/osfmk/arm/commpage/commpage_asm.s, R/osfmk/arm/pmap/pmap.c, R/osfmk/prng/prng_random.c, R/pexpert/arm/pe_identify_machine.c, R/pexpert/gen/pe_gen.c, R/pexpert/pexpert/arm64/{BCM2712.h,Makefile,apple_arm64_cpu.h,bcm_rng200.h,board_config.h}, R/bsd/kern/kern_sysctl.c.
- BCM2711-only siblings (13): R/config/MASTER.arm64.bcm2711, R/pexpert/pexpert/arm64/BCM2711.h, R/osfmk/arm64/{bcm2711_interrupt.h,machine_routines_bcm2711.c}, R/iokit/Kernel/arm/BCM2711{CPU,InterruptController,InterruptController.h,InterruptTests,PlatformExpert,Serial}.cpp, R/bsd/dev/arm/bcm2711_irq_test.c, R/bsd/conf/files.arm64.
- Pre-existing files modified by the port (the rest of the 134):
  - config: MASTER, MASTER.arm64.MacOSX.
  - makedefs: MakeInc.def, MakeInc.kernel.
  - conf/files: osfmk/conf/{files,files.arm64,Makefile.template}, bsd/conf/{files,files.arm64,Makefile.template}, iokit/conf/files.arm64, libkern/conf/{files,Makefile.template}.
  - pexpert: arm/pe_serial.c, arm/pe_identify_machine.c, arm/protos.h, gen/pe_gen.c, pexpert/arm64/{Makefile,apple_arm64_cpu.h,board_config.h}.
  - osfmk: arm/{arm_init.c,model_dep.c}, arm/commpage/{commpage.c,commpage_asm.s}, arm/pmap/{pmap.c,pmap_internal.h}, arm64/{Makefile,cpu.c,loose_ends.c,proc_reg.h,start.s}, mach/arm/vm_param.h, conf/Makefile.template, console/{serial_general.c,serial_protos.h}, ipc/ipc_policy.c, prng/prng_random.c.
  - osfmk/kern: ast, debug, exception_policy, exclaves, kalloc, processor, sched_prim, startup, task, thread, zalloc, zalloc_internal.h.
  - osfmk/vm: vm_apple_protect, vm_compressor, vm_user.
  - bsd: conf files, dev/arm/{km.c,bcm2711_irq_test.c}, dev/arm64/cpu_in_cksum.s, dev/unix_startup.c, pthread/pthread_static.c, vfs/{vfs_cprotect,vfs_init,vfs_lookup,vfs_syscalls,vfs_xattr}.c, vm/vm_unix.c, security/audit/audit_syscalls.c.
  - bsd/kern: bsd_init, kern_event, kern_exec, kern_ktrace, kern_malloc, kern_memorystatus, kern_shutdown, kern_sig, kern_sysctl, mach_loader, proc_info, sys_generic, syscalls.master, ubc_subr.
  - bsd net/skywalk: dlil, ether_inet_pr_module, kpi_interface, necp, net_stubs, route, tcp_subr, udp_usrreq, ip_output, esp.h, ip6_output, udp6_usrreq, flow_entry, flow_manager, nexus_traffic_rule.
  - iokit: Kernel/{IOPMrootDomain,IOPolledInterface,IOService,IOUserClient,IOUserServer}.cpp, bsddev/IOKitBSDInit.cpp.
  - libkern: crypto/{bearssl_backend.h,bearssl_digest.c,bearssl_rand.c,corecrypto_sha1.c}, libkern/OSMalloc.h. Plus security/{mac_socket,mac_vfs}.c, libsyscall (3 files), osfmk/prng/bearssl_prng.c, doc/lifecycle/startup.md, .gitignore.

2. BUILD CONFIG

R/config/MASTER.arm64.bcm2712:16-33 (comment-form lists; lines 37-38 are the only directives: `machine "arm64"`, `makeoptions OSFMK_MACHINE = "arm64"`):

```
#  ARM_EXTRAS_BASE = [ bcm2712_arm ]
#  KERNEL_BASE =     [ arm64 bsmall msgb_small config_embedded config_requires_u32_munging ARM_EXTRAS_BASE ]
#  BSD_BASE =        [ mach_bsd psynch config_proc_uuid_policy config_pthread_static ]
#  FILESYS_BASE =    [ devfs fdesc config_hfs_static ]
#  IOKIT_BASE =      [ iokit iokitcpp no_kernel_hid ]
#  LIBKERN_BASE =    [ libkerncpp config_blocks crypto_sha2 config_crypto_bearssl zlib ]
#  MACH_BASE =       [ mach importance_inheritance config_atm config_coalitions config_iosched config_telemetry ]
#  SCHED_BASE =      [ config_sched_timeshare_core config_sched_deferred_ast ]
#  SECURITY_BASE =   [ config_macf config_no_amfi ]
#  VM_BASE =         [ vm_pressure_events memorystatus ]
```

- Not present: config_pmap_ppl, kernel_integrity, config_code_decryption, jetsam, config_sleep, mach_kdp, kperf, config_dtrace, networking/sockets/inet, config_img4, config_sptm/exclaves.
- The header comment (lines 4-8) is stale: "Configuration scaffold only: the loader ... still need BCM2712 support".
- R/config/MASTER:337-338 `options BCM2711_ARM`, `options BCM2712_ARM`; :80 CONFIG_PTHREAD_STATIC; :136 CONFIG_NO_AMFI; :137 CONFIG_HFS_STATIC; :176 CONFIG_CRYPTO_BEARSSL.
- R/makedefs/MakeInc.def:
  - :32 `SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2711 BCM2712 T6000 ... VMAPPLE`
  - :84 `MACHINE_FLAGS_ARM64_BCM2712 = -DARM64_BOARD_CONFIG_BCM2712 -DARM64_BOARD_CONFIG_BCM -mcpu=cortex-a76`
  - :102 `override PLATFORM_FOR_CONFIG := Darwin`
  - :365 `ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG := arm64` (not arm64e, so no PAC)
  - :462-466 "BCM2711 and BCM2712 use the embedded 4 KiB kernel virtual-address layout." `ARM64_LARGE_MEMORY = 0`, `ARM64_PLKSEG_ADDR = 0xfffffff004004000`, `ARM64_LINK_ADDR = 0xfffffff007004000`
  - :1174 skips the KDK `lib$(CURRENT_MACHINE_CONFIG).os.*.a` force-load; Tightbeam detection also skipped.
- R/osfmk/conf/files.arm64: `bcm2712_arm` selects the same non-SPTM files as `nos_arm_asm` + `config_pmap_ppl`: R/osfmk/arm/pmap/pmap*.c, R/osfmk/arm/arm_init.c, R/osfmk/arm64/{arm_vm_init.c,start.s,locore.s,iofilter.c,gxf_exceptions.s,pinst.s,cswitch.s,pcb.c,machine_routines_asm.s}, R/osfmk/arm/machine_routines_apple.c, plus `machine_routines_bcm2712.c`, `caches_asm.s`, `bcm2712_entropy.c`. kdp_machdep.c and kdp_vm.c become `standard`.

R/pexpert/pexpert/arm64/BCM2712.h in full:

```
#ifndef _PEXPERT_ARM64_BCM2712_H
#define _PEXPERT_ARM64_BCM2712_H

/* Cortex-A76 baseline for the BCM2712 platform port. */
#define NO_MONITOR 1
#define NO_ECORE 1
#define BCM2712 1

#define __ARM_ARCH__ 8
#define __ARM_VMSA__ 8
#define __ARM_VFP__ 4
/* Cortex-A76 sets PAN on EL1 exception entry with XNU's SCTLR.SPAN=0.
 * Use XNU's existing copyio guards to access user memory deliberately. */
#define __ARM_PAN_AVAILABLE__ 1
#define __ARM_COHERENT_CACHE__ 1
/* Do not define __ARM_COHERENT_IO__: an MMU-off Cortex-A76 secondary
 * cannot observe dirty cache lines. XNU's cache-maintenance calls must
 * issue real PoC operations, including when publishing CPU reset data. */
#define __ARM_IC_NOALIAS_ICACHE__ 1
#define __ARM_DEBUG__ 7
#define __ARM_ENABLE_SWAP__ 1
#define __ARM_V8_CRYPTO_EXTENSIONS__ 1

#define ARM_ARCH_TIMER 1

/* Retain the port's 4 KiB granule; do not enable __ARM_16K_PG__. */
#ifndef ASSEMBLER
#define PL011_UART 1
#define PLATFORM_PANIC_LOG_DISABLED 1
#endif

#endif /* _PEXPERT_ARM64_BCM2712_H */
```

- R/pexpert/pexpert/arm64/board_config.h:148-156: `MAX_L2_CLINE 6`, `MAX_CPUS 4`, `MAX_CPU_CLUSTERS 1`, `NO_XNU_PLATFORM_ERROR_HANDLER 1`. No USE_APPLEARMSMP.
- Page-size override: R/osfmk/arm/arm_init.c:428-430 `PAGE_SHIFT_CONST = ARM_PGSHIFT;` (base code picks 16 KiB when `memSize > 1 GiB`).
- R/osfmk/mach/arm/vm_param.h:79-83 `ARM64_USER_PAGE_SHIFT 12` (Apple: 14), consumed at R/osfmk/arm/commpage/commpage.c:157-158 and R/bsd/kern/mach_loader.c:803 (`vm_map_pageshift`).

3. PLATFORM EXPERT (R/iokit/Kernel/arm/BCM2712PlatformExpert.cpp)

- Matching is purely by nub name. R/iokit/KernelConfigTables.cpp:60-83:
  - `'IOClass' = BCM2712PlatformExpert; 'IOProviderClass' = IOPlatformExpertDevice; 'IONameMatch' = 'device-tree'; 'IOProbeScore' = 1000:32`
  - `BCM2712CPU` on `IOPlatformDevice`, `'IONameMatch' = 'brcm,bcm2712-cpu'`
  - `BCM2712InterruptController` on `'arm,gic-400'`
  - `BCM2712Serial` on `'arm,pl011'`
- There is no compatible, /product or board-id check. Base `IODTPlatformExpert::probe` only does `provider->compareNames( getProperty( gIONameMatchKey ))` (R/iokit/Kernel/IOPlatformExpert.cpp:1615-1628).
- `start` (:27-37): `super::start` then `bcm2712_entropy_start(); ml_set_max_cpus(ml_get_max_cpu_number() + 1);`
- `haltRestart` (:39-51): `kPERestartCPU`, `kPEPanicRestartCPU`, `kPEPanicRestartCPUNoCallouts` → `bcm2712_psci_system_reset()`, else `super`.
- `processTopLevel` (:53-70): nubs for children of `cpus` and `arm-io`, then `IODTFindMatchingEntries(rootEntry, kIODTExclusive, "('chosen', 'cpus', 'defaults')")`.
- `deleteList` returns `"()"`; `excludeList` returns `('chosen', 'cpus', 'defaults')`.
- It publishes nothing itself. Properties come from base `IOPlatformExpert::start` (R/iokit/Kernel/IOPlatformExpert.cpp:129-195): `clock-frequency`, `Platform Memory Ranges`, platform UUID via `generatePlatformUUID()`, `IONVRAM`. The loader's device tree has no `/product` node.
- PE_state is unmodified base code (R/pexpert/arm/pe_init.c:443-460): `PE_state.bootArgs = boot_args_ptr; PE_state.deviceTreeHead = boot_args_ptr->deviceTreeP; PE_state.deviceTreeSize = ...`, video fields zero.
- Stubs versus Apple boards: no AppleARMSMP, no AIC, no RTC. R/iokit/Kernel/IOStartIOKit.cpp:80-81 still waits 30 s for `"IORTC"`. No power management beyond base. No watchdog (BCM2711 only).

4. INTERRUPTS AND TIMER

- Three layers:
  - Bare-metal GIC: R/osfmk/arm64/machine_routines_bcm2712.c + R/osfmk/arm64/bcm2712_interrupt.h.
  - IOKit controller: R/iokit/Kernel/arm/BCM2712InterruptController.{cpp,h}.
  - pe_identify hook.
- Constants (bcm2712_interrupt.h:9-12): `BCM2712_GIC_MAX_CPUS 8U`, `BCM2712_GIC_MAX_INTIDS 1020U`, `BCM2712_GIC_IPI 0U`, `BCM2712_GIC_TIMER 27U`.
- Addresses: R/pexpert/arm/pe_identify_machine.c:213-223.
  - Finds the node with `interrupt-controller = "master"`; `gPicBase = ml_io_map(soc_phys + *reg_prop, *(reg_prop + 1))` from `reg`.
  - Port adds `gPicCPUBase` from a custom `cpu-reg` property.
  - `soc_phys` is the second u64 of `/arm-io` `ranges` (pe_identify_machine.c:163-177).
  - :230-235 returns 0 if either is unmapped, and skips Apple's `timer` node lookup.
- Early init: :265 `bcm2712_gic_init(gPicBase, gPicCPUBase)` → machine_routines_bcm2712.c:317-338: reads `GICD_TYPER`, disables and clears SPIs, runs `bcm2712_gic_init_cpu()`, then `GICD_CTLR = 1` ("The non-secure distributor view exposes EnableGrp1 as bit zero").
- Per-CPU, `bcm2712_gic_init_cpu()` (:255-298):
  - Disables and clears PPIs/SGIs; PPI priority `0xa0`; IPI `0x40`; timer `0x60`; `GICC_PMR 0xff`; `GICC_BPR 0`; `GICC_CTLR 1`.
  - Records `GICD_ITARGETSR0` as the CPU target and validates state.
  - `ml_install_interrupt_handler(NULL, 0, NULL, bcm2712_gic_handle_irq, NULL)`.
  - Called for the boot CPU in `pe_arm_init_interrupts` and for every CPU from `BCM2712CPU::initCPU`.
- It does not write GICD_IGROUPR: "BL31 owns security assignment" (:112-114, :276-278).
- The handler is stored per-CPU in cpu_data (R/osfmk/arm64/machine_routines.c:965-986) and called from `sleh_irq` (R/osfmk/arm64/sleh.c:3013-3021), the non-USE_APPLEARMSMP branch.
- `bcm2712_gic_handle_irq` (:142-191): reads `GICC_IAR`.
  - 1023 → spurious.
  - 1022 or out of range → panic.
  - 27 → `getCpuDatap()->cpu_decrementer = (uint32_t)-1; rtclock_intr(TRUE);`
  - 0 → `gic_ipi_handler()`.
  - Anything else → IOKit dispatch.
  - Then `dsb sy` and `GICC_EOIR = iar`.
- Timer: PPI 27 as a plain IRQ. `diff --stat` is empty for R/osfmk/arm/{arm_timer.c,rtclock.c} and R/osfmk/arm64/{sleh.c,locore.s,machine_routines.c}. FIQ is unused; `pe_arm_init_timer` stays base code (`ml_init_timebase(args, &empty_funcs, 0, 0)`).
- IPI: `bcm2712_gic_send_ipi` (:300-315) writes `GICD_SGIR = (target << 16) | (1U << 15) | 0`. The handler is `ipi_handler` from `ml_processor_register`.
- Mapping to vectors:
  - The device tree carries `interrupts` as 16-byte records `struct bcm2712_irq_spec { uint32_t intid, type, priority, cpu; }` with `#interrupt-cells = 4`. Header comment: "Native-endian Apple DT cells, not a Linux GIC interrupt specifier."
  - Base IOKit `IODTMapOneInterrupt` (R/iokit/Kernel/IODeviceTreeSupport.cpp:617-665) turns each into an `OSData` specifier with controller name `IOInterruptController<phandle>`.
  - `decode()` (BCM2712InterruptController.cpp:54-71) requires `intid >= 16 && < gic_intids`, `intid != BCM2712_GIC_TIMER`, edge or level, `priority <= 0xe0 && (priority & 0xf) == 0`, valid `cpu`.
  - `lookup()` (:73-86): intid < 32 → per-CPU bank `sources[intids + cpu*16 + intid-16]`, allowed only on the owning CPU; SPIs → `sources[intid]`. One owner per INTID.
- Registration (:13-37): "No reset here: boot timers and CPU startup already use the GIC." `bcm2712_gic_set_dispatch(dispatch, this); getPlatform()->registerInterruptController(name, this);`
- Unowned interrupts are masked, cleared and reported via a thread call (:265-279, :306-324).

5. SERIAL

- `PL011_UART 1` (BCM2712.h:28). The polled driver is base code (R/pexpert/arm/pe_serial.c, R/pexpert/pexpert/arm/pl011.h); the port adds RX interrupt support.
- Base address: from the device tree, not hard-coded. `pl011_registers = ml_io_map(soc_base_phys + reg->block_offset, reg->block_size)` (pe_serial.c:799-815); `reg` is two u64. `0x107d001000` appears nowhere in the kernel.
- Clock and baud: not programmed and not read.
  - `pl011_uart_init` (:759-784) writes only UARTCR, UARTIMSC=0, UARTICR=0x7ff, UARTIFLS=0, UARTLCR_H (8N1, FIFO) and re-enables.
  - No IBRD/FBRD write anywhere (`rg -i ibrd|fbrd` hits only the struct fields in pl011.h:56-65, 249-250).
  - The baud divisor is inherited from firmware. Loader: "Keep the firmware's 115200 8N1 divisor/line setup" (companion `loader/Loader.swift:977`).
- Node naming: `/defaults/serial-device` phandle, or boot-args `serial-device` / `serial-device-name` (pe_serial.c:919-968).
  - The node's `compatible` must be `"arm,pl011"` (table at :894-907).
  - The loader builds `/arm-io/uart0` (`name` "uart0", `AAPL,phandle` 1, `interrupts` = <INTID, 1, 0xa0, 0>, `reg` = <offset, 0x1000>).
  - The RX INTID comes from the firmware FDT: SPI 121 on C1, SPI 120 on the D0 overlay.
- Early console: base `serial_init()` (:970-1064) during PE init; command line has `serial=3`. TX is always polled for PL011 (:1157 `fns->device != SERIAL_PL011_UART && irq_available_and_ready(fns)`).
- Port additions in pe_serial.c:
  - :208 `PL011_RX_IRQS ((1U << 4) | (1U << 6) | (0xfU << 7))`.
  - :690-738 `pl011_uart_{enable,disable,acknowledge}_irq`, `serial_rx_wait_prepare()`.
  - `has_irq` set when the node has `interrupts` (:817-821).
  - PL011 branches in `serial_irq_enable` / `serial_irq_action` / `serial_irq_filter` (:1262, :1294, :1327).
- R/iokit/Kernel/arm/BCM2712Serial.cpp:20-40: `registerInterrupt(0, ...)`, `enableInterrupt(0)`, `serial_irq_enable(SERIAL_PL011_UART)`; on failure "RX IRQ unavailable, using console polling".
- Input path changes:
  - `kminit()` calls `serial_keyboard_init()` early (R/bsd/dev/arm/km.c:57-59), with a single-start guard (R/osfmk/console/serial_general.c:81-85).
  - `serial_keyboard_poll` sleeps on the IRQ instead of a 16 ms poll (serial_general.c:125-129).
  - `TIOCSWINSZ` is allowed (km.c:198).

6. CPU AND SMP

- No MIDR table. Cortex-A76 parameters are compile-time only:
  - BCM2712.h (`__ARM_ARCH__ 8`, `__ARM_PAN_AVAILABLE__ 1`, `__ARM_IC_NOALIAS_ICACHE__ 1`, `__ARM_V8_CRYPTO_EXTENSIONS__ 1`, `NO_MONITOR`, `NO_ECORE`).
  - `-mcpu=cortex-a76` (MakeInc.def:84). arm64, not arm64e.
  - R/osfmk/arm64/proc_reg.h:254-259 `MMU_I_CLINE 6`, `MMU_CLINE 6`.
  - R/pexpert/pexpert/arm64/apple_arm64_cpu.h:40-44, 60-62: E/M/P = 0/1/2, `arm64_core_type()` returns `P_CORE`.
  - R/osfmk/arm64/start.s:37-41: empty `APPLY_TUNABLES` replaces Apple's tunables.s.
  - R/osfmk/arm/commpage/commpage_asm.s:278, 340: `casa` replaced by an `ldaxr`/`stxr` loop.
- Topology is base code `ml_parse_cpu_topology()` (R/osfmk/arm64/machine_routines.c:1144+), from `/cpus` `reg`, `cluster-type`, `l2-cache-size`.
  - The loader writes `reg` = 0x000/0x100/0x200/0x300 (core number in Affinity1) and `clock-frequency` 2.4 GHz.
- `BCM2712CPU::start` (R/iokit/Kernel/arm/BCM2712CPU.cpp:66-128):
  - Reads `reg` (4 bytes) and `psci-entry-addr` (8 bytes); `ml_get_cpu_number(physicalID)`; `setCPUNumber`.
  - `ml_processor_register(&processorInfo, &machProcessor, &ipi_handler, &pmiHandler)`.
  - The boot CPU publishes `BCM2712BootCPURegistered`. The last CPU calls `ml_cpu_init_completed(); IOService::cpusRunning(); publishResource(gIOAllCPUInitializedKey)`.
  - `kernel_bootstrap_thread` blocks in `bcm_wait_for_all_cpus()` (R/osfmk/kern/startup.c:924-926; BCM2712CPU.cpp:20-27).
- `startCPU` (:141-155): `bcm2712_psci_cpu_on(physicalID, psciEntryAddress, ml_vtophys(reset_vector_vaddr))`.
  - `PSCI_CPU_ON_64 0xc4000003`, `smc #0` (machine_routines_bcm2712.c:34, 340-359).
  - `reset_vector_vaddr = &LowResetVectorBase` (R/osfmk/arm/arm_init.c:367-369, the APPLEVIRTUALPLATFORM path).
- Secondary entry: the reset vector indexes CPU data with `and x0, x15, #0xFF00 // BCM2712 core number is in Affinity1` (start.s:153-154).
  - `const_boot_args` and `cpu_ttep` are flushed to PoC (arm_init.c:642-645); so is `ResetHandlerData` (R/osfmk/arm64/cpu.c:1224-1228).
  - `initCPU` (:130-139): IPI handler, `bcm2712_gic_init_cpu()`, self-IPI.
  - `quiesceCPU` / `haltCPU` panic (:167-177).
- Parking: none in the kernel. The loader's start.S says "Firmware holds secondary CPUs in PSCI" (:8). Its trampoline takes PSCI entry "at EL2 when EL2 is available. x0 carries XNU's physical low-reset-vector address as the PSCI context value" (:31-32). It sets `HCR_EL2.RW`, `CNTHCTL_EL2=3`, `CNTVOFF_EL2=0`, `CPTR_EL2=0`, `SPSR 0x3c5`, then `eret` to EL1h with MMU off.
- EL: the kernel is entered at EL1 ("Entering XNU at EL1.", Loader.swift:1094). The kernel has no EL2 or hypervisor code (`rg CurrentEL|HCR_EL2|CNTHCTL` in start.s: no match). PSCI is an SMC to firmware EL3.

7. NON-APPLE WORKAROUNDS

BCM-specific:
- R/pexpert/pexpert/arm64/BCM2712.h:5-7 — `NO_MONITOR`, `NO_ECORE`. No `APPLE_ARM64_ARCH_FAMILY`, PAC, HAS_IPI or CPMU defines, so base code takes generic paths.
- R/pexpert/pexpert/arm64/board_config.h:148-156 — 4 CPUs, 1 cluster, no platform error handler, no USE_APPLEARMSMP.
- R/pexpert/arm/pe_identify_machine.c:218-235, 262-266 — GIC `reg` + `cpu-reg`, skip Apple timer node, `bcm2712_gic_init`.
- R/pexpert/gen/pe_gen.c:187-195 — requires `/chosen/entropy-source == "rng200"`, else `panic("BCM2712 requires an RNG200-seeded loader")`.
- R/osfmk/arm64/bcm2712_entropy.c:53-68 — maps RNG200 at hard-coded `0x107d208000`; R/osfmk/prng/prng_random.c:331-357 mixes it into the PRNG.
- R/osfmk/arm64/machine_routines_bcm2712.c:401-402 — `ml_enable_monitor() {}`, `ml_device_is_prod_fused() { return FALSE; }`.
- R/osfmk/arm64/start.s:37-41 — no Apple tunables. :153-154 — Affinity1 CPU index.
- R/osfmk/arm/arm_init.c:367-369 — `reset_vector_vaddr` published. :642-645 — cache flush for MMU-off secondaries. :428-430 — force 4 KiB page.
- R/osfmk/arm64/cpu.c:1224-1228 — flush `ResetHandlerData`.
- R/osfmk/arm64/proc_reg.h:254-259 — cache line size.
- R/osfmk/arm/pmap/pmap.c:
  - :87-93 — no SART/UAT IOMMU (`ptep_get_iommu` returns NULL).
  - :2344 — no `sart_bootstrap()`.
  - :11066-11068 — `CleanPoC_DcacheRegion_Force` instead of the `_nopreempt_nohid` variant.
  - :12255-12268 — `pmap_cs_lockdown_pages` / `unlockdown` are no-ops (no PPL).
- R/osfmk/kern/startup.c:203-205, 924-926 — wait for all CPUs before user bootstrap.
- R/osfmk/kern/startup.c:868-877 — trust cache init only `#if CONFIG_IMG4` (absent from the config).
- R/osfmk/kern/exclaves.c:76, 3331 — exclude Tightbeam for BCM.
- R/osfmk/arm/model_dep.c:1483-1498 — `kdp_trap()` always called ("Panic/stackshot dispatch is required even without the KDP transport"). R/osfmk/arm64/loose_ends.c:1094 — removed the `!MACH_KDP` stub.
- R/osfmk/arm/commpage/commpage_asm.s:278, 340 — `casa` replaced.
- R/bsd/dev/arm/km.c:57, 198; R/osfmk/console/serial_general.c:81-85, 125 — serial keyboard.

Config-level (no AMFI, no KDP, no kperf, Darwin platform):
- CONFIG_NO_AMFI — entitlement queries denied: R/bsd/kern/ubc_subr.c:4434, R/iokit/Kernel/IOUserClient.cpp:1578, R/iokit/bsddev/IOKitBSDInit.cpp:1537-1796.
- `!MACH_KDP` — R/osfmk/kern/debug.c:1436-1468, 1810-1814; R/osfmk/kern/task.c:2071; R/bsd/kern/kern_exec.c:273-283, 2839-2869; R/bsd/kern/kern_shutdown.c:91, 276-295; R/iokit/Kernel/IOUserServer.cpp:2764.
- `!KPERF` — R/osfmk/kern/{ast.c:370, processor.c:220, sched_prim.c:3822}, R/bsd/kern/kern_ktrace.c.
- Platform Darwin, not MacOSX — `|| IOKIT` in R/osfmk/kern/kalloc.c, R/libkern/libkern/OSMalloc.h:46; `ZSECURITY_CONFIG_KT_BUDGET` in R/osfmk/kern/zalloc_internal.h:480.
- R/bsd/pthread/pthread_static.c (new) — starts the libpthread component in a monolithic kernel.
- R/bsd/vfs/vfs_init.c:426 — `hfs_static_init()`; it is not defined anywhere in this repo.
- R/iokit/Kernel/IOService.cpp:5400-5455 — tolerate a missing storage family (RAM disk root).
- R/iokit/Kernel/IOPMrootDomain.cpp:7835-7903 — `!CONFIG_SLEEP`.
- R/bsd/kern/bsd_init.c:277, 819 — BCM2711-only IRQ test.
- About 40 further `#if NETWORKING/SOCKETS/NAMEDRSRCFORK/CONFIG_FSE/CONFIG_PROTECT/CONFIG_ZLEAKS/CONFIG_JETSAM/CONFIG_DEFERRED_RECLAIM/CONFIG_DTRACE` compile guards in bsd net, vfs, kern, skywalk and security.
- Corecrypto digest and PRNG replaced by BearSSL sources: R/libkern/crypto/bearssl_*.c, R/osfmk/prng/bearssl_prng.c.

Not stubbed, only left out of the config: PPL, KTRR/CTRR, AMP, PAC, SEP, AMCC. `gPMSD` and `pe_init_iokit` are not touched. RTC: still a 30 s IORTC wait.

8. BOOT HANDOFF AND USERLAND (from the companion repo, API reads)

- Chain: Pi 5 EEPROM firmware → `loader.img` at 0x80000 (`kernel=loader.img`, `device_tree_address=0x10000000` in config.txt) → XNU. No U-Boot; "no custom `armstub`" (`loader/README.md:59-77`).
- The loader is Embedded Swift plus start.S (`loader/Loader.swift`, `Firmware.swift`). It parses the firmware FDT, loads the XNU Mach-O at physical 0x0200_0000 (Loader.swift:48) and enters at EL1.
- Device tree: Apple flattened format, synthesized, not converted ("XNU does not consume the standard flattened device tree supplied by firmware", Loader.swift:503). One 16 KiB region.
  - Nodes: `/chosen` (dram-base, dram-size, random-seed, entropy-source, `memory-map/RAMDisk`), `/cpus/cpu0-3`, `/arm-io` (`ranges`, `uart0`, `interrupt-controller` with `reg` + `cpu-reg`, `pram`, `defaults`, `psci`).
  - Custom properties: `cpu-reg`, `psci-entry-addr`, `enable-method`, 4-cell `interrupts`.
- boot_args (1152 bytes, Loader.swift:836-929; the struct is byte-identical in `X/pexpert/pexpert/arm64/boot.h:58-72`):
  - Revision 2, Version 2.
  - `virtBase` @8, `physBase` @16, `memSize` @24, `topOfKernelData` @32.
  - `deviceTreeP` @96, `deviceTreeLength` @104.
  - `CommandLine` @108 = `"debug=0xa serial=3 -noprogress rd=md0"`.
  - `memSizeActual` @1144.
- RAM: usable range clipped at the first bank boundary or reservation above 32 MiB, "just under 1 GiB on the observed 8-GiB board" (README.md:148-153).
- Root and userland:
  - An embedded HFS RAM-disk root (`rd=md0`, image "XNURoot", built by `support/console.mk`).
  - A forked launchd as PID 1, then a `darwin#` shell.
  - Forked Libc, libmalloc, dyld, Libsystem, libpthread, zsh and others as submodules.
  - Networking disabled for the BCM console kernel (commit 01630b3).
  - No `mockfs` reference exists in the kernel diff.
- The companion repo is an early bring-up project: no README at its root.

9. MY OWN ANALYSIS

Reusable as logic, independent of page size (no page constants; only `ml_io_map` and PoC cache flushes):
- GIC core and IOKit controller. 8796.141.3 has the hooks they need: `ml_install_interrupt_handler` (X/osfmk/arm64/machine_routines.c), the `cdp->interrupt_handler` branch in X/osfmk/arm64/sleh.c, `IODTInterruptControllerName` (X/iokit/Kernel/IODeviceTreeSupport.cpp), the same `IOInterruptController` virtuals (X/iokit/IOKit/IOInterruptController.h:80-91), and `_interruptSources[].vectorData/interruptController` (X/iokit/Kernel/IOService.cpp:8497, 8521).
- The `pe_identify_machine.c` hunk applies to the same structure (X/pexpert/arm/pe_identify_machine.c:536-553).
- RNG200 entropy and the pe_gen.c check: independent, but they depend on the loader having enabled the RNG.
- PL011 RX-IRQ design: independent, but 8796 has no generic PL011 driver. `X/pexpert/pexpert/arm/pl011.h` is missing and there is no compatible-string dispatch; only a hard-coded `VMAPPLE_UART` exists (X/pexpert/arm/pe_serial.c:594-680, IBRD 0x27 / FBRD 0x09 at 38400). The pl011.h, driver and `has_irq` setup must be carried down. `serial_irq_filter` / `serial_irq_enable` already exist in 8796.
- PSCI start and reset-vector changes: independent. The `and x0, x15, #0xFF00` hunk fits X/osfmk/arm64/start.s:145-149. But `reset_vector_vaddr` does not exist in 8796 (0 files); use `ml_static_vtop(&LowResetVectorBase)` as X/osfmk/arm64/cpu.c:1188 does. `ml_processor_info` has the same cluster and L2/L3 fields (X/osfmk/arm/machine_routines.h:480-504).
- The pmap guards fit 8796: `sart_bootstrap`, `ptep_get_iommu` and `pmap_cs_lockdown_pages` all exist in X/osfmk/arm/pmap/pmap.c.

Needs rework for 16 KiB pages:
- Drop or invert:
  - BCM2712.h:26 (no `__ARM_16K_PG__`).
  - arm_init.c:428-430.
  - vm_param.h:79-83 (`ARM64_USER_PAGE_SHIFT 12`) and its two consumers.
  - MakeInc.def:462-466.
- In 8796, defining `__ARM_16K_PG__` gives `ARM_PGSHIFT 14` and `PAGE_SHIFT ARM_PGSHIFT` (X/osfmk/arm64/proc_reg.h:1149-1152, X/osfmk/mach/arm/vm_param.h:67-71). Precedents: X/pexpert/pexpert/arm64/H13.h:71 and VMAPPLE.h:44.
- 8796 natively uses `SIXTEENK_PAGE_SHIFT` in commpage and mach_loader, so the port's two hunks there are not needed.
- The loader must align the root image, device tree, boot_args and `topOfKernelData` to 16 KiB. It currently uses `kernelPageSize = 0x1000` (Loader.swift:57, 1024-1092).
- The userland forks were validated at 4 KiB (commit 85978b0) and have to be rebuilt or revalidated. I did not check them.

Needs rework because of the generation gap (these do not exist in 8796):
- apple_arm64_cpu.h, PLATFORM_FOR_CONFIG / XNU_PLATFORM_Darwin, ARM64_LARGE_MEMORY, Tightbeam/exclaves, KERNEL_INTEGRITY_PV_CTRR.
- SPTM duplication in conf/files: 8796 has a single pmap and `start.s` + `arm_init.c` under `nos_arm_asm config_pmap_ppl` (X/osfmk/conf/files.arm64:41-62).

Other 8796 observations:
- X/makedefs/MakeInc.def:32, 63 already carries an upstream `BCM2837` (Pi 3) machine config, with gates at X/iokit/Kernel/IOStartIOKit.cpp:80-84 (skip the IORTC wait), X/osfmk/kern/startup.c:737-745 (skip trust cache) and X/osfmk/arm64/start.s:689-700 (BCM2837 timer FIQ routing). These are the natural places to hook BCM2712.
- 8796 still has the `#if MACH_KDP` pattern (X/osfmk/arm/model_dep.c:1260-1272) and `optional mach_kdp` KDP files. Either keep `mach_kdp` in the config or port the `!MACH_KDP` guards.

OPEN POINTS

- `hfs_static_init()` and the HFS RAM-disk root come from outside the xnu repo (companion `hfs` submodule); I did not inspect them.
- I did not read the BCM2711-only files, `bearssl_*` sources, the network/skywalk guard diffs, or the loader's `Firmware.swift`/`Makefile`/`sdimage.py`. The GIC register offsets used by the loader are unverified.
- Whether BCM2712 silicon implements the 16 KiB granule (ID_AA64MMFR0_EL1.TGran16) cannot be verified from the repos.
- I did not check whether 8796's "4 KiB hardware, 16 KiB advertised" path (X/osfmk/arm/arm_init.c:398-411) works on this SoC; the port deliberately avoids it with the arm_init.c override plus the loader's sub-1-GiB memory clip.
