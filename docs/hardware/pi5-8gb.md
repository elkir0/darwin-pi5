# Raspberry Pi 5 (8 GB and 16 GB)

On the 4 GB Raspberry Pi 5 all RAM sits below `0x1_0000_0000` (4 GiB), so any 32-bit
truncation, missing high-address register write, or artificial `< 4 GiB` DMA mask stays hidden.
On an 8 GB board, 4 GiB of RAM lie in `[0x1_0000_0000, 0x2_0000_0000)`; on a 16 GB board,
12 GiB lie in `[0x1_0000_0000, 0x4_0000_0000)`.

This page records the full > 4 GiB audit across loader, packer, kernel, every DMA master on
BCM2712 and RP1, memory-scaled limits, and system information, together with the exact
first-boot serial checklist for bringing up an 8 GB (or 16 GB) board.

See [Raspberry Pi 5 hardware](pi5.md) for the base BCM2712/RP1 address map and
[Canonical facts](../facts.md) for measured bench values.

## Physical memory layout (4 GB, 8 GB, 16 GB)

The Pi 5 EEPROM bootloader populates `/memory` with `#address-cells = <2>` and either
`#size-cells = <1>` (splitting RAM above 4 GiB into 2 GiB tuples) or `#size-cells = <2>`
(two tuples: low 1 GiB up to the firmware/framebuffer hole, then one contiguous bank above
`0x40000000`). Both layouts leave the same low-1 GiB firmware hole:

- Network boot (32 bpp framebuffer): hole `[0x3f400000, 0x40000000)` (12 MiB).
- SD/USB card boot (16 bpp framebuffer): hole `[0x3f800000, 0x40000000)` (8 MiB).

With the packer's default `mem-size = 0x400000000` (16 GiB, capped by the firmware FDT) and
`--upper-bank`, the loader merges adjacent upper `/memory` banks and hands XNU a single window
starting at `phys_base = 0x03000000` with **1** withheld range (the low-1 GiB hole):

| Board | Firmware `/memory` top | `boot_args.memSize` | `/chosen/dram-size` | Withheld ranges |
| --- | --- | --- | --- | --- |
| Pi 5 4 GB | `0x1_0000_0000` | `0x0fd000000` (4,048 MiB) | `0x0fd000000` | 1 (`0x3f400000+0xc00000` or `0x3f800000+0x800000`) |
| Pi 5 8 GB | `0x2_0000_0000` | `0x1fd000000` (8,144 MiB) | `0x1fd000000` | 1 (same low-1 GiB hole) |
| Pi 5 16 GB | `0x4_0000_0000` | `0x3fd000000` (16,336 MiB) | `0x3fd000000` | 1 (same low-1 GiB hole) |

A 4 GB board receives the exact same `memSize`, `/chosen/dram-size`, and `/chosen/reserved-ranges`
as with the former `0x0fe000000` default.

## Audit summary

### Subsystems (areas 1, 2, 3, 5, 6)

| Area | Component | Findings | Verdict | Host proof / source |
| --- | --- | --- | --- | --- |
| 1. Loader | `bootloader/src/fdt.c`, `bootloader/src/boot.c` | Handles up to `FDT_MAX_BANKS = 16` banks (8 GB 1-cell = 4 tuples, 16 GB 1-cell = 8 tuples), merges adjacent upper banks into one window, and keeps `FDT_MAX_WITHHELD = 8` (1 hole used). Added `uint64_t` overflow guards on `base + window` in `fdt_ram_limit()`, `fdt_withheld()`, `fdt_bootloader_log()`, and `boot.c`. | **Wrong (minor overflow edge), mended** | `tests/test_ram8.py`, `tests/test_loader_fdt.py`, `make loader BOARD=pi5` |
| 2. Packer | `tools/payload/payload.py` | Former default `mem-size = 0x0fe000000` capped every board at ~4 GiB. Raised `DEFAULT_MEM_SIZE` to `0x400000000` (16 GiB); firmware FDT still caps 4 GB boards to `0x1_0000_0000` (`memSize = 0x0fd000000`). | **Wrong, mended** | `tests/test_ram8.py`, `tests/test_payload.py`, `tests/test_upper_bank.py` |
| 3. Kernel (VM/pmap) | `osfmk/arm/pmap/`, `arm_vm_init.c`, patches `0039`, `0113`, `0126`, `vm_compressor.c` | Physical aperture, `vm_page[]`, `max_mem`, `ppnum_t` (32-bit 16 KiB PFN = 64 TiB), patch `0039` (`reserved-ranges`), patch `0113` (> 4 GiB pages), and patch `0126` (`ZONE_MAP_VA_SIZE = 16 GiB`) all fit 8 GB cleanly in the 48 GiB embedded KVA (`~38.6 GiB` claimed). On 16 GB, `vm_compressor` claimed `~17.2 GiB` and overflowed 48 GiB KVA (`m27-b16` panic at 14 GiB); capped `compressor_pool_max_size` at 6 GiB when `max_mem > 8 GiB` under `DARWIN_TV_KEXT_ABI_MACOSX && !ARM_LARGE_MEMORY`. | **8 GB: right as it is; 16 GB: wrong, mended** | `tests/test_ram8.py` (patch `0039` across 8/16 GiB), `build/scratch/ram8-xnu.diff`; 16 GB boot **needs the board** or 16 GB QEMU |
| 5. Memory limits | `dtv_v3d_quota.h`, `DtvV3D.cpp`, `gpu_memory.h`, `unix_startup.c`, jetsam | `dtvgpu_mem=auto` added in both `DtvV3D.cpp` and `tools/gpu/metal/gpu_memory.h`: 3/8 of rounded RAM clamped to `[1536, 3584]` MiB (1536 / 3072 / 3584 MiB on 4 / 8 / 16 GB); jetsam BO floor scaled to 3/64 (4.6875 %) of RAM (`192 / 384 / 768` MiB) above jetsam's 4 % critical threshold. `dtvgpu_reserve=512` stays fixed (handle count, not bytes). `unix_startup.c` fallback when `/defaults/kern.maxvnodes` is absent now scales `(sane_size / 65536) + 1024` clamped to `[132096, 263168]` (4 GB = 132096, 8 GB = 132096, 16 GB = 263168). Jetsam `memorystatus` levels in `bsd/kern/kern_memorystatus*.c` already derive from `max_mem` / `atop(max_mem)` percentages. `configs/macos-27/profiles/daily.conf` keeps explicit `dtvgpu_mem=1536` for 4 GB compatibility; override with `dtvgpu_mem=auto` on 8/16 GB. | **Wrong (hardcoded 4 GB constants), mended** | `tests/test_ram8.py`, `tests/test_metal_gpu_memory.py`, `tests/test_bootline.py` |
| 6. System Info | `dtv_sysinfo.h`, `dtv_sysinfo.c`, `DtvSysInfo.cpp` | `hw.memsize` comes automatically from `boot_args.memSizeActual`; SDRAM chip maker comes from LPDDR4 mode register MR5 (`vcgencmd readmr 5` -> `/chosen/dram-vendor`). Added `GET_BOARD_REVISION` (`0x00010002`) decode (`256 MiB << ((rev >> 20) & 7)` for installed RAM, PCB maker bits `[19:16]`, model, PCB rev), mismatch warning if `/chosen/dram-size < board_ram / 2`, and `/chosen/dram-type = "LPDDR4X"` publication. | **Incomplete, mended** | `tests/test_ram8.py`, `tests/test_dtv_sysinfo.py` |

### DMA masters on the board (area 4 — one row per master)

Every BCM2712 and RP1 bus master that receives a physical address from our code:

| Master | Driver files | Address width | Window / DMA offset | Behavior with pages > 4 GiB | Verdict |
| --- | --- | --- | --- | --- | --- |
| **V3D 7.1 GPU** (MMU, CLE, TFU, CSD) | `iokit/Kernel/arm/dtv_v3d_hw.c`, `DtvV3D.cpp` | 40-bit PA via 28-bit 4 KiB PFN PTEs (1 TiB; BCM2712 silicon `MMU_DEBUG_INFO` = 36-bit PA = 64 GiB); CLE/TFU/CSD take 32-bit GPU VAs | Direct 1:1 on `axi` (`dma-ranges` 64 GiB, `bcm2712.dtsi:498-513`); no SoC IOMMU | `MMU_PT_PA_BASE`, `MMU_ILLEGAL_ADDR`, and 32-bit PTEs shift PA by `>> 12`; BO allocations unrestricted; mailbox buffer explicitly requests `< 1 GiB` with 2 × 16 KiB pages (`page_size * 2`); patch `0226` fixed `pmap_valid_page` 16 KiB PFN shift | **Right as it is** (verified in `tests/ram8_dma_host.c` with `0x1_2345_4000`, `0x1_ffff_c000`, `0x3_ffff_c000`) |
| **VideoCore Firmware Mailbox** | `iokit/Kernel/arm/dtv_fw_mbox.c`, `DtvPlatform.cpp` | 30-bit (`< 1 GiB`, `0x3fffffff`, `bcm2712.dtsi:193`) | Direct 1:1 below `0x40000000` | `DtvPlatform.cpp` allocated `DTV_MBOX_BUF_SIZE * 2 = 8192 <= page_size` (16 KiB). On arm64 `vm_lopage_needed == 0` (`vm_page.h:1623`), so `IOKernelAllocateWithPhysicalRestrict` downgraded to `KMA_LOMEM` and silently dropped the `< 1 GiB` mask! Changed allocation size to `page_size * 2u` (32 KiB > `page_size`) so the physical mask is enforced. | **Wrong, mended** (host-verified rejection in `dtv_fw_mbox.c`; **needs the board** to verify allocation `< 0x40000000` on 8 GB) |
| **PCIe 2 Root Complex (RP1 bridge)** | `iokit/Kernel/arm/dtv_pcie_brcm.c`, `DtvPCIe.cpp` | 36-bit inbound RAM window (`SCB0_SIZE` + `RC_BAR*`) | Inbound PCIe `0x10_0000_0000` -> CPU `0x0` (64 GiB, `bcm2712.dtsi` `dma-ranges`); `dma_offset = 0x10_0000_0000` | Previously trusted whatever inbound BARs and `SCB0_SIZE` firmware left. Added `dtv_pcie_brcm_ensure_inbound_ram()` called in `DtvPCIe::start()`: no-op when firmware already leaves 64 GiB `in[bar2]` + `SCB0_SIZE >= 19`; otherwise raises `SCB0_SIZE`, ensures RC MEM + Bus Master + `SCB_ACCESS_EN`, widens a 64 GiB-aligned RAM BAR in place or replaces smaller conflicting RAM BARs with 64 GiB `RC_BAR4` @ `0x10_0000_0000 -> 0` while preserving BAR3 MSI-X. Since 2026-12-24 `RC_BAR4` is opened there in every case and is the window every RP1 driver uses: the firmware's `in[bar2]` showed the RAM at its own addresses on the bench, where RP1 cannot reach 2 to 3 GiB (`docs/facts.md`, `m27-hw-243` to `-251`). | **Incomplete, mended; needs the board** (confirm firmware's `in[bar*]` on 8 GB Pi 5) |
| **RP1 xHCI (USB 2/3)** | `iokit/Kernel/arm/dtv_xhci.c`, `DtvXHCI.cpp` | 64-bit (`HCCPARAMS1.AC64 = 1`) | Behind PCIe 2 (`bus = cpu_pa + dma_offset`) | Writes full 64-bit `DCBAAP`, `CRCR`, `ERSTBA`, `ERDP`, ERST entries, scratchpad array/buffers, TRBs, and Link TRBs; refuses `> 4 GiB` if `AC64 == 0`. Depends on PCIe 2 inbound window covering all RAM. | **Right as it is** (verified in `tests/ram8_dma_host.c`) |
| **PCIe 1 Root Complex (external M.2 / NVMe)** | `iokit/Kernel/arm/dtv_nvme_pci.c`, `DtvNVMePCI.cpp` | 36-bit inbound RAM window (64 GiB) | Programs `SCB_ACCESS_EN`, `SCB0_SIZE >= 19` (16 GiB+), and `RC_BAR4` 64 GiB @ PCIe `0x10_0000_0000 -> CPU 0x0` | Already programs a single 64 GiB hole-free inbound window covering all 4/8/16 GB RAM (ported from Project Malum `95b707d`). | **Right as it is** (verified in `tests/ram8_dma_host.c`) |
| **NVMe Controller** | `kexts/DtvGraphics/dtv_nvme.c`, `DtvNVMe.cpp` | 64-bit registers & PRPs (`48-bit` shell mask) | Behind PCIe 1 (`bus = cpu_pa + fDmaOffset`) | Writes 64-bit `ASQ`, `ACQ`, Create I/O SQ/CQ, `PRP1`, `PRP2`, and 64-bit PRP list entries. | **Right as it is** (verified in `tests/ram8_dma_host.c`) |
| **RP1 Cadence GEM Ethernet** | `kexts/DtvGraphics/dtv_gem.c`, `DtvEthernet.cpp` | 64-bit descriptors (`DCFG6.ADDR64` -> `DMACFG.ADDR64`); **shared** `RBQPH`/`TBQPH` across queues 0..7 | Behind PCIe 2 (`bus = cpu_pa + dma_offset`) | Secondary queues 1..7 share the single `RBQPH` / `TBQPH` high word with queue 0. Previously allocated a separate `park` page that could land in a different 4 GiB bank than `rx_ring` or `tx_ring`, corrupting parked queue pointers on 8/16 GB boards. Removed separate `park` allocation; allocated 8 KiB-aligned 8 KiB `rx_ring` and `tx_ring` (`DTV_GEM_RING_ALIGN = 8192`) with trailing parked descriptors at slot `256` (`+4096`), guaranteeing `hi32` matches `RBQPH`/`TBQPH`, and rejected any ring straddling a 4 GiB boundary. | **Wrong, mended** (verified with `rx_ring` in bank `0x11` and `tx_ring` in bank `0x13` in `tests/ram8_dma_host.c` and `tests/test_gem.py`) |
| **HVS6 Display Compositor** (C0 `0x53` & D0 `0x54`) | `kexts/DtvGraphics/dtv_hvs.c`, `DtvHvs.cpp`, `DtvMobileFramebuffer.cpp` | 40-bit (`PTR0[7:0] << 32 \| PTR1`, 1 TiB) on both C0 and D0 | Direct 1:1 on BCM2712 SoC (no PCIe offset) | `dtv_hvs.c` already wrote 40-bit `PTR0[7:0]:PTR1` and preserved `PTR0[31:8]` on both C0 and D0. However `DtvHvs.cpp` and `DtvMobileFramebuffer.cpp` artificially restricted allocations to `0xffffffffull` (`< 4 GiB`). Lifted both shells to 40-bit (`0x10000000000ull - 1`, 1 TiB). | **Core right; shells restricted, mended** (both C0 and D0 verified in `tests/ram8_dma_host.c` and `tests/test_dtv_hvs.py`) |
| **HDMI Audio DMA40** (channel 10) | `kexts/DtvGraphics/dtv_hdmiaudio.c`, `DtvHdmiAudio.cpp` | 40-bit source/dest (`INFO[7:0] << 32 \| ADDR`), 37-bit CB (`NEXT << 5`), no 4 GiB bank crossing inside one transfer | Direct 1:1 on BCM2712 SoC | `dtv_hdmiaudio.c` had an off-by-one 4 GiB check (`(samples + DMA_BYTES) >> 32 != samples >> 32`) rejecting rings ending flush at `0x1_0000_0000` / `0x2_0000_0000` / `0x4_0000_0000`, and `DtvHdmiAudio.cpp` restricted `makeRing()` to `0xffffffffull` without alignment preventing a 4 GiB crossing. Fixed boundary test to `(samples + DMA_BYTES - 1u) >> 32` and lifted shell mask to 36-bit (64 GiB) with 128 KiB alignment (`>= 98,336 B`), guaranteeing no ring ever straddles 4 GiB. | **Wrong, mended** (verified in `tests/ram8_dma_host.c` and `tests/test_dtv_hdmiaudio.py`) |
| **HEVC Decoder + IOMMU2** | `kexts/DtvGraphics/dtv_hevc.c`, `dtv_hevc_session.c`, `DtvHevc.cpp` | 32-bit decoder IOVA (`iova >> 6` in registers) translated through 2-level IOMMU2 (28-bit 4 KiB PFN PTEs, capped at `DTV_HEVC_RAM_END = 16 GiB`) | Direct 1:1 physical pages in IOMMU2 PTEs (matching Pectin `20293bd`) | Root table, fault page, L2 tables, and session buffers all accept any 16 KiB-aligned page below 16 GiB (`0x4_0000_0000`) and refuse `>= 16 GiB`. `DtvHevc.cpp` allocates unrestricted pages and checks `< 16 GiB`. | **Right as it is** (verified with 2-level walk at `0x1_2345_4000`, `0x1_ffff_c000`, `0x3_ffff_c000` in `tests/ram8_dma_host.c`) |
| **SDHCI microSD (`sdio1`)** | `bsd/dev/dtv_sdhci.c`, `dtv_sdhci_hw.c` | PIO only (no ADMA / SDMA) | Register reads/writes to `0x10_00fff000` | Never programs DMA descriptors or buffer physical addresses. | **Right as it is** |
| **Wi-Fi CYW43455 (`sdio2`)** | `kexts/DtvGraphics/dtv_cyw43455.c`, `DtvWiFi.cpp` | PIO only (SDIO CMD52/CMD53 via buffer data port) | Register reads/writes to `0x10_01100000` | Never programs DMA descriptors or buffer physical addresses. | **Right as it is** |
| **USB Mass Storage (`DtvUSBBlock`)** | `iokit/Kernel/arm/DtvUSBBlock.cpp` | Delegates DMA to `DtvXHCI` | Via xHCI bounce/DMA buffers | Uses xHCI 64-bit DMA ring (`AC64 = 1`). | **Right as it is** |
| **Virtio Block (`DtvVirtioBlk`)** | `iokit/Kernel/arm/DtvVirtioBlk.cpp` | 64-bit virtqueues (QEMU `virt` only) | Direct guest physical addresses | Writes full 64-bit descriptor/avail/used addresses. | **Right as it is** |

## Embedded 48 GiB KVA budget (4 GB, 8 GB, 16 GB)

On our embedded BCM2712 kernel (`!defined(ARM_LARGE_MEMORY)`), `pmap_virtual_region(3)`
(`osfmk/arm/pmap/pmap.c`) reserves `[-128 GiB, -64 GiB)`, leaving **48 GiB** of kernel virtual
address space (`[-64 GiB, -16 GiB]`) for:

| Consumer | 4 GB board | 8 GB board | 16 GB board (unpatched) | 16 GB board (capped) |
| --- | --- | --- | --- | --- |
| Physical aperture + slide + PTOV + `vm_page[]` | ~5.2 GiB | ~9.5 GiB | ~17.5 GiB | ~17.5 GiB |
| Zone map (`ZONE_MAP_VA_SIZE`, patch `0126`) | 16.0 GiB | 16.0 GiB | 16.0 GiB | 16.0 GiB |
| `vm_compressor` (`~1.06 × compressor_pool_max_size`) | ~4.3 GiB | ~8.6 GiB | ~17.2 GiB | **~6.4 GiB** (6 GiB cap) |
| `kmem_io` + `mb` + `ipc` + `bufferhdr` | ~4.5 GiB | ~4.5 GiB | ~4.5 GiB | ~4.5 GiB |
| **Total fixed claims** | **~30.0 GiB** | **~38.6 GiB** | **~55.2 GiB (PANIC)** | **~44.4 GiB** |
| **Remaining for `kmem_ptr` + `kmem_data`** | **~18.0 GiB** | **~9.4 GiB** | **< 0 (underflow)** | **~3.6 GiB** |

This explains the historical `m27-b16` panic under QEMU at 14 GiB (`kmem_range_init` wrapped
`free_size`). 8 GB boots with ~9.4 GiB of KVA headroom without changing `vm_compressor`; capping
`compressor_pool_max_size` at 6 GiB when `max_mem > 8 GiB` brings 16 GB boards back inside the
48 GiB budget while leaving 4 GB and 8 GB behavior bit-for-bit identical.

## First-boot checklist on an 8 GB (or 16 GB) Raspberry Pi 5

Capture the full serial log on UART10 (115200 8N1) from power-on. Read the lines below **in
order**; each row states what a healthy 8 GB boot prints (with 16 GB values in parentheses) and
the exact step to take if it does not match.

1. **EEPROM bootloader memory & revision**
   - **Expect:** `DDR4` / `SDRAM` size `8192 MB` (`16384 MB`), revision `d04170` or `d04171`
     (`e04171` on 16 GB), and `FB0 disp ... base 0x3f400000` (netboot) or `0x3f800000` (card).
   - **If not:** update the Pi 5 EEPROM before blaming Darwin; check `config.txt` has no stale
     `total_mem=` limit.

2. **Loader FDT memory scan (`DarwinTV loader`)**
   - **Expect:**
     - `fdt: memory 0x0000000000000000+0x000000003f400000` (or `0x3f800000`)
     - `fdt: memory 0x0000000040000000+...` reaching `0x0000000200000000` (`0x400000000` on 16 GB)
     - `fdt:     withheld 0x000000003f400000+0x0000000000c00000` (1 range, 768 pages — or 512 on card)
     - `mem: 0x00000001fd000000` (`0x00000003fd000000` on 16 GB)
     - `ram end: 0x0000000200000000` (`0x0000000400000000` on 16 GB)
   - **If `ram end` stops at `0x100000000`:** the payload was packed with an older packer or an
     explicit `--mem-size 0x0fe000000`, or without `--upper-bank`. Repack with the current
     `tools.payload` (`DEFAULT_MEM_SIZE = 0x400000000`) and `--upper-bank`.
   - **If `withheld` prints a refusal (`too close` / `too many`):** check the `fdt: reserved`
     lines right above it; a firmware update added extra `/reserved-memory` nodes above 4 GiB.

3. **XNU early VM & reserved ranges (`pmap_startup`)**
   - **Expect:**
     - `pmap_reserved_ranges_init`: 1 range matching the loader's low-1 GiB hole
     - `vm_page_bootstrap:` ~510,000+ free 16 KiB pages (~1,020,000+ on 16 GB)
     - No `kmem_range_init` panic.
   - **If panic before `DtvPCIe`:** add `maxmem=4096` to `boot-args` to bisect whether the fault
     is > 4 GiB RAM or an unrelated board revision / stepping difference.

4. **VideoCore Firmware Mailbox (`DtvPlatform`)**
   - **Expect:** `dtv mbox: ready (buf phys 0x...)` with `phys < 0x40000000` (below 1 GiB).
   - **If `DtvPlatform` logs `buf out of reach` or mailbox calls time out (`-60`):** check that
     the running kernel includes `build/scratch/ram8-xnu.diff` (`page_size * 2u` in
     `DtvPlatform.cpp`). Without it, `IOKernelAllocateWithPhysicalRestrict` drops the `< 1 GiB`
     mask on arm64.

5. **PCIe 2 Root Complex (`DtvPCIe`)**
   - **Expect:**
     - `dtv pcie: misc ...` with `SCB0_SIZE >= 19` (typically `0x15` = 64 GiB) and `SCB_ACCESS_EN=1`
     - `dtv pcie: in[bar2] ... size 0x1000000000` (what the firmware left), then
       `dtv pcie: in[bar4] pcie 0x1000000000 -> cpu 0x0 size 0x1000000000: the RAM, for RP1's drivers (0, enabled 1)`
       (`dtvpcie_high=0` keeps the firmware's: on a board of any size RP1 then cannot reach 2 to 3 GiB)
     - `dtv pcie: endpoint 1:00.0 1de4:0001` (RP1 discovered).
   - **If `in[bar*]` shows a 4 GiB window and no `inbound RAM window programmed` line:** confirm
     the running kernel carries the `dtv_pcie_brcm_ensure_inbound_ram` change.
   - **If USB or Ethernet fails DMA immediately on > 4 GiB pages:** record the exact `misc` and
     `in[bar*]` lines from this boot and test with `maxmem=4096` to confirm inbound-window fault.

6. **xHCI & root disk (`DtvXHCI` / `DtvUSBBlock` / `DtvNVMe`)**
   - **Expect:** `dtv xhci: xHCI 1.10, ...` and root volume mounts normally without `HCE` /
     `HSE` / `ETIMEDOUT`.
   - **If xHCI stalls on the first bulk read:** inspect `dtv pcie: in[bar*]` (step 5) and test
     `maxmem=4096`.

7. **GPU (`DtvV3D`)**
   - **Expect:**
     - `dtv gpu: ... V3D 7.1 ...`
     - If booting with `dtvgpu_mem=auto`: `dtv gpu: quota ... mem 3072 MiB (floor 384 MiB)` on
       8 GB (`3584 MiB (floor 768 MiB)` on 16 GB).
     - No `MMU violation` lines during WindowServer startup.
   - **If MMU violations appear at addresses `>= 0x100000000`:** confirm `MMU_DEBUG_INFO` PA width
     printed at start is `>= 36` bits (64 GiB) and that kernel patch `0226` (`pmap_valid_page`)
     is applied.

8. **Cadence GEM Ethernet (`DtvEthernet`)**
   - **Expect:** `dtv gem:` comes up, negotiates link, passes DHCP/ping with `bus_errors=0`
     (no `HRESP`).
   - **If `HRESP` bus errors appear or link hangs:** boot with `dtveth=0` to isolate; verify the
     running `DtvGraphics.kext` carries the trailing-parked-descriptor `dtv_gem.c` fix so
     `RBQPH`/`TBQPH` cannot point secondary queues at a different 4 GiB bank.

9. **Display HVS6 & ring (`DtvHvs` / `DtvMobileFramebuffer`)**
   - **Expect:** `dtvfbring=2` allocates 3 ring buffers without `could not be allocated` errors
     (even when physical addresses exceed `0x1_0000_0000`) and desktop renders cleanly.
   - **If screen stays black or tears on high ring buffer PAs:** test with `dtvfbring=0` to
     confirm whether the HVS6 `PTR0[7:0]` upper bits match the running stepping (`0x53` C0 vs
     `0x54` D0).

10. **HDMI Audio DMA40 (`DtvHdmiAudio`)**
    - **Expect:** `DtvHdmiAudio:` arms DMA40 ring without refusal (even above 4 GiB) and plays
      cleanly.
    - **If DMA40 refuses the ring or goes silent:** test with `dtvhdmiaudio=0` (or
      `dtvhdmiaudio_feed=1` CPU PIO fallback) and inspect the logged ring physical address for a
      4 GiB boundary crossing.

11. **System Information (`DtvSysInfo`) & userland checks**
    - **Expect:**
      - `DtvSysInfo: board rev 0xd04171: Raspberry Pi 5 rev 1.1, 8192 MiB, PCB Sony UK`
        (`0xe04171 ... 16384 MiB` on 16 GB) — and **no** mismatch warning against `/chosen/dram-size`.
      - `DtvSysInfo: dram-vendor ...` (JEDEC MR5 SDRAM maker, e.g. Micron / Samsung / SK Hynix)
        and `dram-type "LPDDR4X"`.
    - **In macOS Terminal once desktop opens, run:**
      ```sh
      sysctl hw.memsize kern.maxvnodes
      vm_stat
      ioreg -p IODeviceTree -n chosen -r | grep -E 'dram-|reserved-ranges'
      ```
      Verify `hw.memsize` is ~`8539602944` (`0x1fd000000` on 8 GB) or ~`17129537536`
      (`0x3fd000000` on 16 GB), About This Mac reports `8 GB` (`16 GB`) LPDDR4X, and
      `hevc-probe` decodes cleanly when frames land above 4 GiB.

## Reproducing an 8 GB macOS boot under QEMU

On a host with sufficient RAM (at least 16 GB free — do **not** run on a memory-constrained
host), an 8 GB multi-core macOS 27 boot with the updated kernel and loader is run with:

```sh
python3 -m tools.qemuboot disk m27-ram8 \
    --kernel <path/to/prelinked-kernel.macho> \
    --usb-disk <path/to/macos27-apfs.img> \
    --mem 8 --smp 4 --dtb-cpus 4 \
    --fb 1280x800 --multiuser \
    --line-append "dtvgpu_mem=auto"
```
