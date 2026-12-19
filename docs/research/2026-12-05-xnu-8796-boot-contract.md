---
title: XNU 8796.141.3 boot contract and BCM2837 support
date: 2026-12-05
kind: research
sources: xnu-8796.141.3 (apple-oss-distributions/xnu), read-only checkout
confidence: A for every quoted line (file:line in the tag); "derived" items are analysis
---

# XNU `xnu-8796.141.3`: arm64 boot contract and in-tree BCM2837 support

A source-cited map made for the DarwinTV bootloader handoff (M1b) and the
BCM2712 patch series. `X/` is the XNU checkout at the pinned tag. Written by a
read-only analysis pass; nothing here was compiled or run.

**Result**

XNU at xnu-8796.141.3 (HEAD 1b191cb, `git status --porcelain` empty, nothing written) is entered at `_start` with x0 = physical address of `boot_args`. It builds its own bootstrap page tables, enables the MMU itself, and calls `arm_init()` with a kernel VA. The device tree comes from `boot_args->deviceTreeP`, used as-is with no address translation. BCM2837 support spans 9 files; the only in-tree GIC code is GICv3 and is not compiled for BCM2837.

Four names in the brief do not exist in this tree:
- `pexpert/pexpert/arm64/pe_boot.c`: the code is in `X/pexpert/arm/pe_init.c`.
- `osfmk/arm64/startup.c`: the code is in `X/osfmk/arm/arm_init.c` and `X/osfmk/kern/startup.c`.
- `FlattenDeviceTree` and `kernelHeaderOffset`: `rg -i` finds no such symbol.
- `__PHYS_BASE` and `ml_static_vtophys`: absent; the counterpart is `ml_static_vtop`.

`X` below = `~/dev/darwinTV/third_party/xnu`. Nothing was modified.

## 1. Entry contract (`X/osfmk/arm64/start.s`)

- **Entry**: :221-223 `_start: b EXT(start_first_cpu)`. Comment :216-218: "__start trampoline is located at a position relative to LowResetVectorBase so that iBoot can compute the reset vector position ... Reset vector = (__start & ~0xfff)".
- **x0..x3**: there is no register block. The only text is :452-453 "Cold boot init routine.  Called from __start / *   x0 - Boot args". First instructions that touch it (:459-464):
```
msr		OSLAR_EL1, xzr
msr		DAIFSet, #(DAIFSC_ALL)				// Disable all interrupts
mov		x20, x0
mov		x21, #0
```
- x1..x3 entry values are never read; their first uses are writes (:526, :527, :597).
- **Fields read in assembly** (:473-477): virtBase, physBase, memSize, bootFlags. bootFlags goes into x26 and is never used again. Offsets come from `X/osfmk/arm64/genassym.c:297-301`.
- **Pointer kind: physical.** :622 "x20 - PA of boot args"; :793-795:
```
// Set KVA of boot args as first arg
add		x0, x20, x22
sub		x0, x0, x23
```
  `ret` at :811 enters `arm_init(boot_args *args)` (`X/osfmk/arm/arm_init.c:339-340`) with PA + virtBase − physBase. :354 `const_boot_args = *args;` copies the whole struct.
- **EL**: no CurrentEL test in start.s; the tree's only read is `X/osfmk/arm64/pcb.c:472`. Before C, only EL1 registers are written: VBAR_EL1 :469, SPSel :495, TCR_EL1 :646, TTBR0 via `set_mmu_ttb` (`X/osfmk/arm64/machine_routines_asm.s:281-289`), TTBR1 :663, MAIR :683, SCTLR :745, CPACR :763. No EL2 register is touched in start.s.
- **MMU**: XNU installs its own tables and enables it. :515-517 "Set up the bootstrap page tables with a single block entry for the V=P mapping, a single block entry for the trampolined kernel address (KVA), and all else invalid." Tables are `bootstrap_pagetables` (:476; `X/osfmk/arm64/arm_vm_init.c:86`), built :596-610, enabled :743-746:
```
// Enable caches, MMU, ROP and JOP
MOV64   x0, SCTLR_EL1_DEFAULT
MSR_SCTLR_EL1_X0
```
  `SCTLR_EL1_DEFAULT` is RESERVED|UCI|nTWE|DZE|I|SED|CP15BEN|SA0|SA|C|M (`X/osfmk/arm64/proc_reg.h:646-651`). SCTLR is not read first; the `cmp/bne .` at :748-752 re-compares the same constant on the non-KTRR path.
- **Caches**: :703-705 "Invalidate the TLB and icache on systems that do not guarantee that the caches are invalidated on reset." → `tlbi vmalle1` + `ic ialuu` is a typo; the instruction is `ic iallu` (:706-707). No D-cache maintenance exists in start.s; table writes get only `dsb ish` (:613).
- **Device tree source**: boot_args, not a register. `X/pexpert/arm/pe_init.c:403-405`:
```
PE_state.bootArgs = boot_args_ptr;
PE_state.deviceTreeHead = boot_args_ptr->deviceTreeP;
PE_state.deviceTreeSize = boot_args_ptr->deviceTreeLength;
```
  :425 `SecureDTInit(PE_state.deviceTreeHead, PE_state.deviceTreeSize);` (`X/pexpert/gen/device_tree.c:234-244`), called from arm_init.c:364 `PE_init_platform(FALSE, args);`, still on the bootstrap tables.
- **Is deviceTreeP physical?** The tree does not say. It is stored and dereferenced with no conversion. Its only annotations:
  - `boot.h:67` "Base of flattened device tree".
  - `arm_vm_init.c:1600` "Device Tree (if not locked down), RAM Disk (if present), bootArgs", on the mapping of [end_kern, phystokv(topOfKernelData)).
  - `device_tree.c:255-257` "the device tree must be in front of the kernel if set up in EXTRADATA ... and after it otherwise".
  - The only relocation is `PE_slide_devicetree` (pe_init.c:385-391), called only on the XNU_MONITOR path (arm_vm_init.c:1570-1572), which BCM2837 does not take.
- **Derived, not quoted**: the identity map is dropped at arm_vm_init.c:2148-2151 (`set_mmu_ttb(invalid_ttep ...)`, "From here on out, we're off the bootstrap translation tables."). Past that point the pointer only works as a kernel VA, PA − physBase + virtBase (fallback at :382).
- **DT format**: Apple's, not ePAPR FDT. `X/pexpert/pexpert/device_tree.h:76-88` defines `{ char name[32]; uint32 length; value }` followed by `{ uint32 nProperties; uint32 nChildren; }`, stepped at device_tree.c:108-122.
- **DT content that panics if absent**:
  - `/chosen` with `dram-base` and `dram-size` (arm_init.c:623-633).
  - Each `/cpus` child needs `state` and `reg` (`X/osfmk/arm64/machine_routines.c:917-919`, :1013).
- **Asserted in DEVELOPMENT/DEBUG**: `/chosen` (arm_init.c:377-379), `/cpus` (machine_routines.c:963-964), `chosen/memory-map` (arm_vm_init.c:1286-1287).
- **Optional**: `device-tree` node with `target-type`/`model` (pe_init.c:433-451); `arm-io` with `ranges` (`X/pexpert/arm/pe_identify_machine.c:185-196`); `interrupt-controller`=`master` and `device_type`=`timer` (:536-556); `gpio` and `aux` with `reg` for the Pi UART (`X/pexpert/arm/pe_serial.c:781-788`).

## 2. `struct boot_args` (`X/pexpert/pexpert/arm64/boot.h`)

:53-56
```
#define kBootArgsRevision               1
#define kBootArgsRevision2              2       /* added boot_args.bootFlags */
#define kBootArgsVersion1               1
#define kBootArgsVersion2               2
```
:58-72
```
typedef struct boot_args {
	uint16_t                Revision;                       /* Revision of boot_args structure */
	uint16_t                Version;                        /* Version of boot_args structure */
	uint64_t                virtBase;                       /* Virtual base of memory */
	uint64_t                physBase;                       /* Physical base of memory */
	uint64_t                memSize;                        /* Size of memory */
	uint64_t                topOfKernelData;        /* Highest physical address used in kernel data area */
	Boot_Video              Video;                          /* Video Information */
	uint32_t                machineType;            /* Machine Type */
	void                    *deviceTreeP;           /* Base of flattened device tree */
	uint32_t                deviceTreeLength;       /* Length of flattened tree */
	char                    CommandLine[BOOT_LINE_LENGTH];  /* Passed in command line */
	uint64_t                bootFlags;              /* Additional flags specified by the bootloader */
	uint64_t                memSizeActual;          /* Actual size of memory */
} boot_args;
```
`BOOT_LINE_LENGTH` is 608 (:26). "Needed" means the value matters from entry to `arm_vm_init`.

| Field | Read at | Used for | Needed |
|---|---|---|---|
| Revision | `bsd/kern/bsd_init.c:1204` (CONFIG_DARKBOOT) | gates `bootFlags` | No; no Version/Revision check on arm (x86 has one, `osfmk/i386/AT386/model_dep.c:473-474`) |
| Version | no reader found | — | No |
| virtBase | start.s:473; arm_init.c:441; arm_vm_init.c:1831 | `gVirtBase` | Yes |
| physBase | start.s:474; arm_init.c:439; arm_vm_init.c:1832 | `gPhysBase` | Yes |
| memSize | start.s:475; arm_init.c:398; arm_vm_init.c:1836, :1847; `osfmk/arm/machine_routines_common.c:1172-1179` | bootstrap map length; kernel-managed size; selects 16K pages if > 1 GiB | Yes |
| topOfKernelData | arm_vm_init.c:1940 (`avail_start`), :1865, :1599-1603 | first free physical page; end of the DT/ramdisk/bootargs region | Yes |
| Video | pe_init.c:406-416; arm_vm_init.c:2261 | `PE_state.video` | No; zero falls to `kPETextMode` (pe_init.c:515-519) |
| machineType | no reader found | — | No |
| deviceTreeP | pe_init.c:404 | DT root | Yes |
| deviceTreeLength | pe_init.c:405 | DT bounds; out-of-range pointer panics (device_tree.c:61-68) | Yes |
| CommandLine | `pexpert/arm/pe_bootargs.c:11` via `PE_boot_args()` | boot-arg string | No; parser not traced |
| bootFlags | start.s:477 (unused); bsd_init.c:1205 | `kBootFlagsDarkBoot` | No |
| memSizeActual | arm_vm_init.c:1849; machine_routines_common.c:1170 | `mem_actual` | No; 0 falls back to memSize |

Computed by me, not from the tree: `sizeof(boot_args)` = 736 bytes, so the loader's struct must be that large because of the copy at arm_init.c:354.

Page size, arm_init.c:398-411: `if (args->memSize > 1ULL * 1024 * 1024 * 1024) { ... PAGE_SHIFT_CONST = PAGE_MAX_SHIFT; } else { ... PAGE_SHIFT_CONST = ARM_PGSHIFT; }` (comment :400-402 "kernel uses 16KB pages").

## 3. Physical layout

- **Kernel link address** (`X/makedefs/MakeInc.def`): `ARM64_PLKSEG_ADDR =0xfffffff004004000`, `ARM64_LINK_ADDR =0xfffffff007004000` (:327-328); with `PLATFORM=MacOSX` both move to `0xfffffe00...` (:331-335). :338 `-DVM_KERNEL_LINK_ADDRESS=$(ARM64_LINK_ADDR)`. Link flags :758-762 `-pie -static -segaddr __PRELINK_TEXT,$(ARM64_PLKSEG_ADDR) -image_base,$(ARM64_LINK_ADDR)`.
- **Header offset comment** (:730-731, :741-742): "Offset image base by page to have iBoot load kernel TEXT correctly. First page is used for various purposes : sleep token, reset vector." / "Image base (i.e. __TEXT) must be 16KB aligned since ld64 will link with 16KB alignment for ARM64."
- **Base adjustment**, start.s:565-574 "Adjust physical and virtual base addresses to account for physical memory preceeding xnu Mach-O header":
```
sub		x18, x0, x23      // x0 = &_mh_execute_header
sub		x24, x24, x18
add		x22, x22, x18
add		x23, x23, x18
```
  The bootstrap V=P map runs from the mach header only (:543-545 "we will only map the kernelcache mach header to the end of memory"). :547-549 "iBoot guarantees that the unslid kernelcache base address will begin on an L2 boundary".
- **Linear rule**, `X/osfmk/arm64/arm_vm_init.c`:
  - :1831-1832 `gVirtBase = args->virtBase; gPhysBase = args->physBase;`
  - :1494 `temp_ptov_table[ptov_index].pa = orig_va - gVirtBase + gPhysBase;`
  - :382 phystokv fallback `return pa - gPhysBase + gVirtBase;` (panics for `pa < gPhysBase`, :378-381)
  - :422 `ml_static_vtop` fallback
  - `ml_static_ptovirt` = `phystokv` (`X/osfmk/arm64/machine_routines.c:1589-1594`)
  - `kvtophys` = `mmu_kvtop` then `pmap_vtophys` (`X/osfmk/arm/pmap/pmap.c:6591-6607`)
- **memSize**:
  - :1847 `gPhysSize = mem_size = ((gPhysBase + args->memSize) & ~PAGE_MASK) - gPhysBase;`
  - :1957 `avail_end = gPhysBase + mem_size;`
  - :1940 `avail_start = args->topOfKernelData;`
  - :1857-1859 panics "Unsupported memory configuration" if `mem_size >= (VM_MAX_KERNEL_ADDRESS - VM_MIN_KERNEL_ADDRESS) / 2`. That limit is 56 GiB with VM_MIN `0xffffffe000000000` and VM_MAX `0xfffffffbffffffff` (`X/osfmk/mach/arm/vm_param.h:234-236`).
  - :1910-1912 panics if `dynamic_memory_begin > VM_MAX_KERNEL_ADDRESS`.
- **Granule**: `ARM_PGSHIFT` is 14 only under `__ARM_16K_PG__`, else 12 (proc_reg.h:1149-1155). BCM2837.h does not define it; H13.h:71 and VMAPPLE.h:44 do. L1/L2 entry sizes are 64 GiB/32 MiB (16K, :1198-1246) or 1 GiB/2 MiB (4K, :1209-1252).
- **Bootstrap table capacity**: `BOOTSTRAP_TABLE_SIZE (ARM_PGBYTES * 8)`, or `* 34` under `ARM_LARGE_MEMORY` (`X/osfmk/arm/pmap/pmap.h:108-116`). `ARM_LARGE_MEMORY` is defined only when `PLATFORM` is MacOSX (MakeInc.def:326-335). start.s:592-594 "For a 2G 4k page device, assuming the worst-case slide, we need 1xL1 and up to 3xL2 pages (1GB mapped per L1 entry), so 8 total pages". DEVELOPMENT/DEBUG check at arm_vm_init.c:1917-1927 panics "BOOTSTRAP_TABLE_SIZE too small for memory config".
- **Derived, not quoted**: with the 4K granule the 8-page table holds 3 L2 tables per mapping, about 3 GiB of span from the mach header, and the assert trips above 2 GiB. I did not compute the 34-page case.
- **PA width**: `TCR_IPS_VALUE` is `TCR_IPS_40BITS` unless `__ARM_42BIT_PA_SPACE__` (proc_reg.h:972-975).
- **Mach-O segments**: XNU takes every segment from the load-command vmaddrs (arm_vm_init.c:1993-2018). `fileoff` is never consulted at runtime. Slide, arm_init.c:265-268: "Static kernelcache: iBoot slid kernel MachO vmaddrs" / `slide = (uintptr_t)k_mh - VM_KERNEL_LINK_ADDRESS;`.
- **Above 4 GiB**: no separate path in the files read.
  - arm_vm_init.c:1849 `mem_actual = args->memSizeActual ? args->memSizeActual : mem_size;`; :185-187 calls `mem_actual` "The 'One True' physical memory size actually, it's the highest physical address + 1".
  - `max_mem_actual` feeds `machine_info.max_mem` (`X/osfmk/kern/startup.c:436-440`) and `scale_setup` (:970-983).
  - `ml_get_booter_memory_size()` returns memSizeActual − memSize (machine_routines_common.c:1165-1182), recorded as `booter_size` (`X/osfmk/vm/vm_resident.c:1216`).
  - Physical map: `physmap_base = phystokv(args->topOfKernelData)` plus a random slide under 1 GiB (arm_vm_init.c:1812-1813, :1865-1872); `ptov_table` has 8 entries (:364).
  - PA-width handling inside pmap.c was not traced.

## 4. BCM2837 support

`rg -n "BCM2837"` returns 67 lines in 9 files. Case-insensitive search adds nothing but the filename `config/MASTER.arm64.bcm2837` (its content has no such string).

| File | Lines | Purpose |
|---|---|---|
| `X/pexpert/pexpert/arm64/BCM2837.h` | 5-67 | board macros and Pi mini-UART/GPIO register macros |
| `X/pexpert/pexpert/arm64/board_config.h` | 90-98 | `#ifdef ARM64_BOARD_CONFIG_BCM2837` → includes the header; `MAX_L2_CLINE 6`, `MAX_CPUS 4`, `MAX_CPU_CLUSTERS 1`, `CORE_NCTRS 8 /* Placeholder; KPC is not enabled for this target */` |
| `X/pexpert/pexpert/arm64/Makefile` | 20 | `BCM2837.h` in `PRIVATE_KERNELFILES` |
| `X/makedefs/MakeInc.def` | 32, 63 | supported-config list; machine flags |
| `X/osfmk/arm64/start.s` | 689-700 | `#if defined(BCM2837)` "Setup timer interrupt routing; must be done before MMU is enabled": writes 0xF0 to `0x40000040 + 4*MPIDR_AFF0` "Route to Core FIQs" |
| `X/osfmk/arm64/proc_reg.h` | 208-214 | `#elif defined (BCM2837) /* Raspberry Pi 3 */` with `MMU_I_CLINE 6`, `MMU_CLINE 6` |
| `X/osfmk/kern/startup.c` | 737-745 | `#ifndef BCM2837` skips `trust_cache_runtime_init()` and `load_static_trust_cache()` |
| `X/iokit/Kernel/IOStartIOKit.cpp` | 80-84 | `// RTC is not present on this target` `#ifndef BCM2837` skips the 30 s wait for `IORTC` |
| `X/pexpert/arm/pe_serial.c` | 503-590, 780-792 | `#ifdef PI3_UART` mini-UART driver (baud 270, GPIO14/15 ALT5) and its DT mapping |

**BCM2837.h** (:1-27 verbatim, :28-59 condensed):
```
#ifndef _PEXPERT_ARM_BCM2837_H
#define _PEXPERT_ARM_BCM2837_H
#define NO_MONITOR 1
#define NO_ECORE 1
#define BCM2837
#define BCM2837_BRINGUP
#define ARM_ARCH_TIMER
#define __ARM_ARCH__              8
#define __ARM_VMSA__              8
#define __ARM_VFP__               4
#define __ARM_COHERENT_CACHE__    1
#define __ARM_DEBUG__             7
#define __ARM64_PMAP_SUBPAGE_L1__ 1
#ifndef ASSEMBLER
#define PI3_UART
#define PI3_BREAK                               asm volatile("brk #0");
```
- :28-32 GPIO at `pi3_gpio_base_vaddr +` 0x0 GPFSEL0, 0x1C GPSET0, 0x28 GPCLR0, 0x94 GPPUD, 0x98 GPPUDCLK0.
- :34-46 `FSEL_INPUT 0x0, OUTPUT 0x1, ALT0 0x4, ALT1 0x5, ALT2 0x6, ALT3 0x7, ALT4 0x3, ALT5 0x2`, `NFUNCS 54`, `FSEL_REG/OFFS/MASK`.
- :48-59 AUX at `pi3_aux_base_vaddr +` 0x4 ENABLES, 0x40 MU_IO, 0x44 IER, 0x48 IIR, 0x4C LCR, 0x50 MCR, 0x54 LSR, 0x58 MSR, 0x5C SCRATCH, 0x60 CNTL, 0x64 STAT, 0x68 BAUD.
- :60-64 `BCM2837_PUT32/GET32`, `PLATFORM_PANIC_LOG_PADDR 0x3c0fc000`, `PLATFORM_PANIC_LOG_SIZE 16384`.
- `BCM2837_BRINGUP`, `ARM_ARCH_TIMER`, `NO_ECORE` and `PI3_BREAK` have no consumer anywhere in the tree.

**MASTER.arm64.bcm2837** (`X/config/MASTER.arm64.bcm2837`): one file, no variants. Lines 1-79 are comments; the only code is :80-96:
```
machine		"arm64"						# <arm64>
makeoptions	OSFMK_MACHINE = "arm64"				# <mach>
options		COUNT_SYSCALLS
options     TRASH_VFP_ON_SAVE   # <debug,trash_vfp>
options		ALTERNATE_DEBUGGER	# <alternate_debugger>
options   CONFIG_VNODES=1024		# <xsmall>
options   CONFIG_FREEZE_SUSPENDED_MIN=4		# <xsmall>
options	  CONFIG_MACH_APPROXIMATE_TIME
options   CONFIG_KERNEL_INTEGRITY		# <kernel_integrity>
options   CONFIG_UBSAN_MINIMAL		# <ubsan_minimal>
options   CONFIG_KERNEL_TBI	# <kernel_tbi>
```
It differs from `MASTER.arm64` :80-99 only by lacking `CONFIG_RESLIDE_SHARED_CACHE` and adding `CONFIG_UBSAN_MINIMAL`.

**MakeInc.def**:
- :32 `SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2837 T6000 T8101 T8103 VMAPPLE` (NONE for `_Sim`/`_host` RC_ProjectName, :27-31).
- :63 `MACHINE_FLAGS_ARM64_BCM2837 = -DARM64_BOARD_CONFIG_BCM2837`, with no `-mcpu`/`-march`; :59-62 use `-mcpu=apple-a14` or `-march=armv8.5a`. Consumed at :555 (CFLAGS) and :607 (SFLAGS).
- :862-863: only `T6000 T8101 VMAPPLE` get `-Wl,-force_load,$(KDKROOT)/System/Library/KernelSupport/lib$(CURRENT_MACHINE_CONFIG).os.$(CURRENT_KERNEL_CONFIG).a`; BCM2837 is excluded.

## 5. Sibling BCM2712 config: what the tree shows

Shown:
1. Add the name to `SUPPORTED_ARM64_MACHINE_CONFIGS` (MakeInc.def:32), else `$(error Unsupported CURRENT_MACHINE_CONFIG ...)` (`X/makedefs/MakeInc.kernel:21-23`).
2. Add `MACHINE_FLAGS_ARM64_<NAME> = -DARM64_BOARD_CONFIG_<NAME>` (MakeInc.def:59-63).
3. Add an `#ifdef ARM64_BOARD_CONFIG_<NAME>` block in `board_config.h` (pattern :90-98): `#include <pexpert/arm64/<NAME>.h>`, `MAX_L2_CLINE`, `MAX_CPUS`, `MAX_CPU_CLUSTERS`, `CORE_NCTRS`.
4. Create `X/pexpert/pexpert/arm64/<NAME>.h` (template BCM2837.h or VMAPPLE.h) and list it in `PRIVATE_KERNELFILES` (`X/pexpert/pexpert/arm64/Makefile:11-20`, feeds `EXPORT_MD_LIST` :39 "Headers used to compile xnu"). start.s:32 includes board_config.h, so the header reaches assembly.
5. `NO_MONITOR 1` is a build requirement without an EL3 monitor: `X/osfmk/arm64/cpu.c:1187-1191` `#ifdef MONITOR ... #elif !defined(NO_MONITOR)` `#error MONITOR undefined, WFI power gating may not operate correctly`.
6. Optional `config/MASTER.arm64.<name-lower>`: `X/osfmk/conf/Makefile:20-22` adds it only `ifneq (,$(wildcard ...))`; `X/SETUP/config/doconf:176-181` picks `MASTER.${cpu}.${SOC_CONFIG}` first.

Uncertain, because the tree shows no precedent:
- A `-mcpu` for Cortex-A76.
- Whether to define `__ARM_16K_PG__` (BCM2837.h omits it).
- An interrupt controller: `pe_init_fiq()` is empty when `HAS_GIC_V3` is unset (`X/pexpert/arm/pe_fiq.c:172-177`); GICv3 is the only GIC code (:15, VMAPPLE.h:40); `rg -i "gicv2|gic-400"` over osfmk and pexpert finds nothing.
- Equivalents for the board-keyed sites in section 4 (timer FIQ routing, cache line, trust cache, IORTC, UART).
- How secondary cores are released: `ml_cpu_up(void) {}` is empty (machine_routines.c:672-675); the bring-up path was not traced.
- Whether the device map is needed: with `EMBEDDED_DEVICE_MAP` set, MakeInc.def:246-253 errors with "not found in EmbeddedDeviceMap" unless the config is in `EXTRA_TARGET_CONFIGS_<config>`, which is never defined in the tree.

## 6. Build requirements for the BCM2837 config

- **No `import` or `config` lines** exist in any `config/MASTER*` file (`rg -i "^\s*(import|config|include|files|headers)\b"` → no match). So nothing is imported that could be internal-only.
- **Internal-SDK dependencies come from the makefiles**:
  - `LD_KERNEL_LIBS = -lcc_kext` and `LD_KERNEL_ARCHIVES = $(LDFLAGS_KERNEL_SDK) -lfirehose_kernel` (MakeInc.def:859-860), searched in `$(SDKROOT)/usr/local/lib/kernel` (:645).
  - `INCFLAGS_PLATFORM = -I$(SDKROOT)/$(KPINCDIR)/platform` (:888), where `KPINCDIR` is `Kernel.framework/Versions/A/PrivateHeaders` (:1028).
  - `X/README.md:191` "The header files in framework's `PrivateHeaders` are only available for ** Apple Internal Development **."
  - No source for either library is in the tree.
- **Default arch string**: `arm64e` without the device map (MakeInc.def:257-263).
- **Output name**: `KERNEL_FILE_NAME = kernel.$(CURRENT_KERNEL_CONFIG_LC).$(CURRENT_MACHINE_CONFIG_LC)` (:1124-1125, :1139).
- **Selecting a config**:
  - `X/README.md:34` `make SDKROOT=<sdkroot> ARCH_CONFIGS=<arch> KERNEL_CONFIGS=<variant>`. It documents no machine-config variable.
  - Machine is selectable via `MACHINE_CONFIGS` (`X/makedefs/MakeInc.top:99-102` "This is typically never specified (TARGET_CONFIGS is used)"), or directly `TARGET_CONFIGS` as `"<kernel> <arch> <machine>"` (:104-116, :229-232). The default is `DEFAULT_ARM64_MACHINE_CONFIG := VMAPPLE` (:96).
  - `RC_` hooks: `RC_ProjectName` (`_Sim`, `_host`, `xnu_debug`, `xnu_kasan`, :61-64, :91-94) and `RC_ARCHS` (:46-53).
- **PLATFORM and SDK**:
  - `PLATFORM` is derived from the SDK, defaulting to `MacOSX` (`X/makedefs/MakeInc.cmd:143-151`).
  - `SDKROOT ?= macosx` (MakeInc.cmd:117); `X/Makefile:65` `SDKROOT ?= macosx.internal`; README.md:38 says it "defaults to `/
`".
  - `PLATFORM=MacOSX` selects `ARM_LARGE_MEMORY` and the `0xfffffe00...` link address (MakeInc.def:326-335).
- **doconf** is invoked with `-cpu $(ARCH_LC) -soc $(CURRENT_MACHINE_CONFIG_LC) -platform $(PLATFORM)` (`X/osfmk/conf/Makefile:26` and the other `*/conf/Makefile`s).

## Open points

- The PA-versus-VA convention iBoot uses for `deviceTreeP` cannot be determined from the tree; only the "no conversion applied" facts above are quoted.
  - **Answered on 2026-12-05 by running the kernel** (QEMU `virt`, `BCM2712` configuration, commit `b864bd2`): the pointer has to be a kernel virtual address. Handed a physical address, the kernel is silent: its first device-tree read after `arm_vm_init` (`pmap_bootstrap` → `pmap_compute_max_asids` → `SecureDTGetProperty("/defaults")`) takes a data abort, and the fault handlers recurse on the boot interrupt stack until they hit its guard page. Handed `virtBase + (PA − physBase)`, it prints its banner and IOKit reads the platform name from the tree. The convention iBoot itself uses is still not quoted from a source; what this kernel needs is settled.
- PA-width handling in `X/osfmk/arm/pmap/pmap.c` and the `PE_parse_boot_argn` parser were not read.
- Secondary CPU bring-up and the interrupt path compiled for BCM2837 were not traced.

**Files**: all under `~/dev/darwinTV/third_party/xnu/`:
- `osfmk/arm64/start.s`, `osfmk/arm64/arm_vm_init.c`, `osfmk/arm64/proc_reg.h`, `osfmk/arm64/machine_routines.c`, `osfmk/arm64/cpu.c`, `osfmk/arm64/machine_routines_asm.s`, `osfmk/arm64/genassym.c`, `osfmk/arm/arm_init.c`, `osfmk/arm/machine_routines_common.c`, `osfmk/kern/startup.c`, `osfmk/vm/vm_resident.c`, `osfmk/mach/arm/vm_param.h`, `osfmk/arm/pmap/pmap.c`, `osfmk/arm/pmap/pmap.h`, `osfmk/conf/Makefile`
- `pexpert/arm/pe_init.c`, `pexpert/arm/pe_identify_machine.c`, `pexpert/arm/pe_serial.c`, `pexpert/arm/pe_fiq.c`, `pexpert/arm/pe_bootargs.c`, `pexpert/gen/device_tree.c`, `pexpert/pexpert/device_tree.h`
- `pexpert/pexpert/arm64/boot.h`, `pexpert/pexpert/arm64/BCM2837.h`, `pexpert/pexpert/arm64/board_config.h`, `pexpert/pexpert/arm64/VMAPPLE.h`, `pexpert/pexpert/arm64/H13.h`, `pexpert/pexpert/arm64/Makefile`
- `config/MASTER.arm64.bcm2837`, `config/MASTER.arm64`, `makedefs/MakeInc.def`, `makedefs/MakeInc.top`, `makedefs/MakeInc.kernel`, `makedefs/MakeInc.cmd`, `SETUP/config/doconf`, `README.md`, `Makefile`, `bsd/kern/bsd_init.c`, `iokit/Kernel/IOStartIOKit.cpp`, `iokit/Kernel/IODeviceTreeSupport.cpp`
