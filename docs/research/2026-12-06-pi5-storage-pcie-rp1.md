---
title: Pi 5 storage, PCIe and RP1 from the Linux sources
date: 2026-12-06
kind: research
sources: raspberrypi/linux at commit c9052a63bb0e133439573d6eb78cfa98c36f19bf (rpi-6.18.y, 2026-12-03), torvalds/linux at tag v7.3 (c03c1a14507dfaf8b856c2608f9ac216021fc222), raspberrypi/firmware at commit d38af811ee125d19492fc0666a29477619b2bc07 (DTB blob 8a2e69fd, decompiled with dtc)
confidence: A for every quoted line (path and line at the pinned commit, or a line of the decompiled DTB); rows marked B are inferences from A facts; no kernel code was built or run and nothing was measured on hardware
---

# Pi 5 storage, PCIe and RP1: the firmware's device tree and the Linux drivers

A source-cited map for two lines of work in [docs/patches.md](../patches.md): 0037 (SDHCI, the microSD block device, then HFS+) and the later RP1 work (USB, Ethernet, the 40-pin header).
It was written by a read-only pass: the Linux sources were read at the commit that built the firmware's device tree, that device tree was decompiled, and the match between the two was proved by rebuilding it.
The BCM2712 datasheet was not available: the Linux sources do not say why most of the registers below are written, and this note says so where it is the case.

`R/` is a path of `raspberrypi/linux` at commit `c9052a63bb0e133439573d6eb78cfa98c36f19bf`; `R/path:123` is line 123 of that file, and the first mention of each file is a link.
`V/` is the same path at mainline tag `v7.3` (`c03c1a14507dfaf8b856c2608f9ac216021fc222`).
`DTB:n` is line n of the decompiled firmware DTB, the blob `8a2e69fd91eb54b5f742a4e0fef22975812cf37f` that `scripts/fetch-dtb.sh` pins.
Confidence letters follow the legend in `STATUS.md`: A, primary source read; B, strong inference from an A fact; C, unverified.

**Result**

On this firmware the microSD slot is not behind the RP1.
It is the SoC's own SDHCI controller, `sdio1`, at `0x10_00fff000` with a `cfg` block at `0x10_00fff400`, on GIC SPI 273, with a fixed 200 MHz clock and no reset line in the device tree.
Patch 0037 therefore needs driver interrupts (0034) and nothing from PCIe.

RP1 is the only endpoint enabled on the PCIe side: the third root complex, `pcie2` at `0x10_00120000`, four lanes, generation 2.
Its peripherals are addressed at CPU `0x1f_00000000` and upwards, once the root complex's outbound window is programmed.
Its interrupts are MSI-X writes that the root complex routes to a SoC block, `mip0` at `0x10_00130000`, which raises edge-triggered GIC SPIs 128 to 191.

What this pass found against what was assumed before it (the research brief of the day for most of them, `docs/open-questions.md` for the first and the last):

- `pcie-brcm.c`: the host driver is [`R/drivers/pci/controller/pcie-brcmstb.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/pci/controller/pcie-brcmstb.c), 2,612 lines.
- `pcie-rp1.c`: in neither tree. RP1 is bound by [`R/drivers/mfd/rp1.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mfd/rp1.c) on the Raspberry Pi tree and by [`R/drivers/misc/rp1/rp1_pci.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/misc/rp1/rp1_pci.c) on mainline.
- "microSD behind the RP1 south bridge, so a driver for the card needs PCIe first": the device tree puts the card on the SoC (DTB:335-355) and leaves RP1's two SDHCI controllers disabled (DTB:2259-2286).
- The GIC SPI number in a property such as `interrupts = <0 273 4>`: it is the second cell; the third is the trigger type.
- An EEPROM node for card detect: there is none. Card detect is `cd-gpios` on an always-on GPIO of the SoC (DTB:352).
- "Reset of RP1 through a GPIO expander": the device tree has a hog of the SoC's AON GPIO 2 named "RP1 RUN pin" (DTB:622-627), and the RP1 driver finds no reset to perform on this tree (section 5.1).
- `cfg`, `busisol`, `lcpll`: `reg-names` of the SD node on the `rpi-6.6.y` branch. Only `cfg` remains on the branch that built this DTB.

## 1. Summary

1. microSD: SoC SDHCI `sdio1`, host registers `0x10_00fff000` (0x260), `cfg` registers `0x10_00fff400` (0x200), GIC SPI 273 (INTID 305), level-triggered.
2. Around it: card power on AON GPIO 4, IO voltage on AON GPIO 3, card detect on AON GPIO 5, all in the SoC block at `0x10_7d517c00`; clock fixed at 200 MHz.
3. The firmware's device tree enables `sdio1` and names it `mmc0`; RP1's own SDHCI controllers are disabled.
4. RP1: root complex `pcie2` at `0x10_00120000`, registers `0x9310` bytes long; reset lines "rescal" (`0x10_00119500`) and "bridge" (line 44 at `0x10_01504318`).
5. RP1 peripherals: PCIe address 0, CPU `0x1f_00000000` to `0x1f_00410000`; GPIO, two USB 3 controllers, Ethernet, mailbox, clocks, PIO, DMA and ADC are enabled.
6. RP1 interrupts: 61 MSI-X vectors, written to `0xff_fffff000` and routed to `mip0` (`0x10_00130000`), which raises GIC SPIs 128 to 191, edge-triggered.
7. Linux needs, in order, two reset controllers, the MSI-X controller, the host controller, PCI enumeration, and the RP1 PCI driver that enables each interrupt at BAR1 + `0x108000`.
8. Size, measured with `wc -l`: 3,540 lines in those five RP1-path drivers, to which the generic PCI and MSI code must be added (not measured) and the 2,463 lines of the RP1 clock driver.
9. Size, measured with `wc -l`: 6,161 lines on the SD host path (`sdhci.c`, `sdhci-brcmstb.c`, `sdhci-pltfm.c`), 4,342 in the MMC core before a block device.
10. Nothing above was run on hardware; section 8 lists what the sources do not say.

## 2. Where the device tree comes from

| Item | Value | Source | Conf. |
|---|---|---|---|
| Firmware commit pinned by the repository | `d38af811ee125d19492fc0666a29477619b2bc07`, committed 2026-12-03T20:54:07Z | `scripts/fetch-dtb.sh:9` | A |
| DTB at that commit | [`boot/bcm2712-rpi-5-b.dtb`](https://github.com/raspberrypi/firmware/blob/d38af811ee125d19492fc0666a29477619b2bc07/boot/bcm2712-rpi-5-b.dtb), git blob `8a2e69fd91eb54b5f742a4e0fef22975812cf37f`, 79,532 bytes | `scripts/fetch-dtb.sh:10-11`; SHA-256 `5dc2627ac581eb9f82366bc28011e1e70a7da41a63a10ecca908ab2719766945` of the local copy | A |
| Kernel commit that built it | `c9052a63bb0e133439573d6eb78cfa98c36f19bf` | [`extra/git_hash`](https://github.com/raspberrypi/firmware/blob/d38af811ee125d19492fc0666a29477619b2bc07/extra/git_hash) | A |
| Kernel version | 6.18.66-v8-16k+, built 2026-12-03 20:43:10 GMT | [`extra/uname_string_2712`](https://github.com/raspberrypi/firmware/blob/d38af811ee125d19492fc0666a29477619b2bc07/extra/uname_string_2712) | A |
| The DTB is the one built at that commit | `bcm2712-rpi-5-b.dts` at that commit, preprocessed with the host C preprocessor and compiled with `dtc -@ -I dts -O dtb` (DTC 1.8.1): 79,532 bytes, same blob hash, `cmp` reports no difference | rebuilt twice on 2026-12-06; the decompiled text is 3,331 lines | A |

Consequence: at this commit the decompiled DTB shows nothing that the sources do not.
It differs from the sources the repository cites elsewhere: the links in [docs/facts.md](../facts.md) and [docs/hardware/pi5.md](../hardware/pi5.md) point at the `rpi-6.6.y` branch, and section 6.6 shows one difference that matters.
It differs from mainline in the layout of the RP1 nodes and in the drivers of the chain (sections 4.9 and 6.7).

What the decompiled DTB shows that deserves a correction: it does contain `/reserved-memory` (DTB:280-318: `atf@0` of 0x80000 bytes with `no-map`, a 64 MiB `linux,cma` pool, two disabled `nvram` nodes) and `/chosen` (DTB:2826-2830, with `stdout-path = "serial10:115200n8"`).
The row "Firmware base DTB" in [docs/facts.md](../facts.md) says it contains neither.

## 3. The device tree as the firmware gives it

### 3.1 Nodes on the chain

| Node | `compatible` | `reg`, CPU physical | Source | Conf. |
|---|---|---|---|---|
| `/clocks/clk-emmc2` | `fixed-clock` | none; `clock-frequency` 200 MHz | DTB:40-43; [`bcm2712.dtsi:36-41`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L36-L41) | A |
| `/soc@107c000000/mmc@fff000` (`sdio1`, alias `mmc0`) | `brcm,bcm2712-sdhci`, `brcm,sdhci-brcmstb` | `host` `0x10_00fff000` (0x260), `cfg` `0x10_00fff400` (0x200) | DTB:335-355, 2857 | A |
| `/soc@107c000000/reset-controller@119500` (`pcie_rescal`) | `brcm,bcm7216-pcie-sata-rescal` | `0x10_00119500` (0x10); `#reset-cells` 0 | DTB:328-333 | A |
| `/soc@107c000000/reset-controller@1504318` (`bcm_reset`) | `brcm,brcmstb-reset` | `0x10_01504318` (0x30); `#reset-cells` 1 | DTB:357-362 | A |
| `/soc@107c000000/gpio@7d517c00` (`gio_aon`) | `brcm,brcmstb-gpio` | `0x10_7d517c00` (0x40) | DTB:612-628 | A |
| `/axi/pcie@1000120000` (`pcie2`, `rp1_target`, `pciex4`) | `brcm,bcm2712-pcie` | `0x10_00120000` (0x9310) | DTB:1096-1120 | A |
| `/axi/pcie@1000120000/rp1` (`rp1`) | `simple-bus` | none; `ranges` only | DTB:1122-1131 | A |
| `/axi/msi-controller@1000130000` (`mip0`) | `brcm,bcm2712-mip` | `0x10_00130000` (0xc0), and `0xff_fffff000` (0x1000) as the MSI address | DTB:2419-2426 | A |
| `/axi/pcie@1000100000` (`pcie0`), `/axi/pcie@1000110000` (`pcie1`) | `brcm,bcm2712-pcie` | `0x10_00100000`, `0x10_00110000` (0x9310 each) | DTB:1034-1094, both `status = "disabled"` | A |

How to read the addresses: a child of `/soc@107c000000` at offset X is at CPU `0x10_00000000 + X` (DTB:321-325, `ranges = <0x00 0x10 0x00 0x80000000>`).
`/axi` maps its children one to one (DTB:1026-1032).
The two reset controllers are under `/soc`: `0x119500` gives `0x10_00119500`, which the `rpi-6.6.y` sources, written with absolute addresses, confirm ([`bcm2712.dtsi:1069-1073` and `1216-1220`](https://github.com/raspberrypi/linux/blob/bba53a117a4a5c29da892962332ff1605990e17a/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L1216-L1220)).

### 3.2 The properties of `pcie2`

All from DTB:1096-1120 and [`bcm2712.dtsi:591-630`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L591-L630); confidence A.

| Property | Value | Decoded |
|---|---|---|
| `reg` | `<0x10 0x120000 0x00 0x9310>` | `0x10_00120000`, 0x9310 bytes |
| `linux,pci-domain` | `2` | the third host bridge |
| `max-link-speed`, `num-lanes` | `2`, `4` | generation 2, four lanes |
| `interrupts` | `<0 233 4>`, `<0 234 4>`; `interrupt-names = "pcie", "msi"` | GIC SPI 233 and 234, active-high level |
| `interrupt-map-mask`, `interrupt-map` | `<0 0 0 7>`; INTA, INTB, INTC, INTD | GIC SPI 229, 230, 231, 232, active-high level |
| `resets`, `reset-names` | `<&pcie_rescal>`, `<&bcm_reset 44>`; `"rescal"`, `"bridge"` | RESCAL reset at `0x10_00119500`; line 44 of the SW_INIT controller at `0x10_01504318` |
| `msi-controller`, `msi-parent` | present; `<&mip0>` | the node declares an internal MSI controller but hands MSI to `mip0` |
| `ranges` | `<0x02000000 0x00 0x00000000 0x1f 0x00000000 0x00 0xfffffffc>`, `<0x43000000 0x04 0x00000000 0x1c 0x00000000 0x03 0x00000000>` | outbound: PCIe `0x0_00000000` to CPU `0x1f_00000000` for `0xffff_fffc` bytes; PCIe `0x4_00000000` to CPU `0x1c_00000000` for 12 GiB |
| `dma-ranges` | `<0x02000000 0x00 0x00000000 0x1f 0x00000000 0x00 0x00400000>`, `<0x43000000 0x10 0x00000000 0x00 0x00000000 0x10 0x00000000>`, `<0x03000000 0xff 0xfffff000 0x10 0x00130000 0x00 0x00001000>` | inbound: PCIe `0x0` to CPU `0x1f_00000000` for 4 MiB; PCIe `0x10_00000000` to CPU `0x0` for 64 GiB; PCIe `0xff_fffff000` to CPU `0x10_00130000` for 4 KiB |
| `status` | `"okay"` | set by the board: [`bcm2712-rpi-5-b.dts:131-135`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts#L131-L135) and `:795-797` |
| `brcm,vdm-qos-map` | `<8 8 8 9 10 10 11 11>` | eight priorities for the QoS mechanism (section 4.3) |
| `aspm-no-l0s` | present | L0s is removed from the link capability |
| absent | `clocks`, `bus-range`, `vpcie3v3-supply`, `brcm,clkreq-mode`, `msi-map`, `iommus`, `interrupt-controller` | no clock and no power switch to drive; the CLKREQ mode defaults to `"default"`; no `msi-map` because RP1 is described by its own node |

The source comments name the windows: "~4GiB, 32-bit, non-prefetchable at PCIe 00_0000_0000", "12GiB, 64-bit, prefetchable at PCIe 04_0000_0000", and for the inbound side "4MiB, 32-bit, non-prefetchable", "64GiB, 64-bit, prefetchable at PCIe 10_0000_0000", "4KiB, 64-bit, non-prefetchable at PCIe ff_ffff_f000 MIP0" (`R/arch/arm64/boot/dts/broadcom/bcm2712.dtsi:615-627`).

### 3.3 The `rp1` node and its addresses

[`rp1.dtsi:5-14`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/rp1.dtsi#L5-L14) declares it under `&rp1_target`, which is `pcie2` (`bcm2712-rpi-5-b.dts:131`); the board supplies `ranges` and `dma-ranges` ([`bcm2712-rpi-5-b.dts:164-191`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts#L164-L191)).
Confidence A.

| Property | Value (DTB:1123-1130) | Decoded |
|---|---|---|
| `compatible`, cells | `"simple-bus"`; `#address-cells 2`, `#size-cells 2`, `#interrupt-cells 2` | children are described in RP1's own address space |
| `interrupt-controller`, `interrupt-parent` | present; `<&rp1>` | an RP1 interrupt is `<number flags>`; the number is defined in [`rp1.h:106-167`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/include/dt-bindings/mfd/rp1.h#L106-L167), 0 to 60 |
| `ranges` | `<0xc0 0x40000000 0x2000000 0x00 0x00 0x00 0x410000>` | RP1 `0xc0_40000000`, 32 MiB, is PCIe `0x0`, 0x410000 bytes wide |
| `dma-ranges` | three entries | RP1 `0x10_00000000` (64 GiB) and RP1 `0x0` (64 GiB) are PCIe `0x10_00000000`, the RAM window; RP1 `0xc0_40000000` (32 MiB) is PCIe `0x0`, "This allows the RP1 DMA controller to address RP1 hardware" (`bcm2712-rpi-5-b.dts:181-182`) |

Derived (B): an RP1 register at offset X in that space is reached at CPU `0x1f_00000000 + X` once the first outbound window is programmed as Linux programs it.
The board source says the same in a comment: "outbound access aimed at PCIe 0_00xxxxxx -> RP1 c0_40xxxxxx" (`bcm2712-rpi-5-b.dts:169-170`).
RP1's own address map is in [`rp1.h:10-101`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/include/dt-bindings/mfd/rp1.h#L10-L101): SYSCFG `0x8000`, RESETS `0x14000`, CLOCKS `0x18000`, ETH_IP `0x100000`, ETH_CFG `0x104000`, PCIE_APBS `0x108000`, PIO `0x178000`, SDIO0 and SDIO1 `0x180000` and `0x184000`, DMA `0x188000`, RAM `0x1c0000`, USBHOST0 `0x200000`, USBHOST1 `0x300000`.

### 3.4 Interrupts, decoded

The GIC binding gives the three cells: type (0 is SPI, 1 is PPI), number, flags (1 is rising edge, 4 is active-high level) ([`arm,gic.yaml:72-90`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/Documentation/devicetree/bindings/interrupt-controller/arm,gic.yaml#L72-L90)).
A GIC interrupt number is the SPI number plus 32 ([`irq-gic.c:1092-1104`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/irqchip/irq-gic.c#L1092-L1104)).
Confidence A for every row.

| Interrupt | Device tree | GIC SPI | GIC INTID | Trigger | Who uses it in Linux |
|---|---|---|---|---|---|
| SDHCI | `sdio1`: `<0 273 4>` (DTB:339) | 273 | 305 | level high | `sdhci-brcmstb`, requested at `R/drivers/mmc/host/sdhci.c:4934-4935` |
| PCIe host, "pcie" | `pcie2`: `<0 233 4>` (DTB:1107) | 233 | 265 | level high | nobody: the only mapping in the driver is index 1, and only for the internal MSI controller (`pcie-brcmstb.c:844`) |
| PCIe host, "msi" | `pcie2`: `<0 234 4>` | 234 | 266 | level high | the internal MSI controller only, which `pcie2` does not use |
| Legacy INTA to INTD | `pcie2`: `interrupt-map` (DTB:1110) | 229 to 232 | 261 to 264 | level high | a device with an interrupt pin, through `of_irq_parse_and_map_pci` (`R/drivers/pci/of.c:577-588`); RP1 uses MSI-X instead |
| MSI through `mip0` | `msi-ranges = <&gicv2 GIC_SPI 128 IRQ_TYPE_EDGE_RISING 64>` (DTB:2423) | 128 to 191 | 160 to 223 | rising edge | `irq-bcm2712-mip` (section 4.7) |

### 3.5 The microSD slot's regulators, GPIO and pin control

| Item | Value | Source | Conf. |
|---|---|---|---|
| Card power, `sd_vcc_reg` | `regulator-fixed`, "vcc-sd", 3.3 V, `regulator-boot-on`, `enable-active-high`, `gpios = <&gio_aon 4 GPIO_ACTIVE_HIGH>` | DTB:2726-2735; [`bcm2712-rpi-5-b.dts:54-62`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts#L54-L62) | A |
| IO voltage, `sd_io_1v8_reg` | `regulator-gpio`, "vdd-sd-io", 1.8 to 3.3 V, `regulator-boot-on`, `regulator-always-on`, settling 5000 us, `gpios = <&gio_aon 3 GPIO_ACTIVE_HIGH>`, `states = <1800000 1>, <3300000 0>` | DTB:2713-2724; `bcm2712-rpi-5-b.dts:41-52` | A |
| Supplies of the slot | `vmmc-supply = <&sd_vcc_reg>`, `vqmmc-supply = <&sd_io_1v8_reg>` | DTB:345-346 | A |
| Card detect | `cd-gpios = <&gio_aon 5 GPIO_ACTIVE_LOW>`; pin "SD_CDET_N" | DTB:352; `bcm2712-rpi-5-b.dts:632` | A |
| The GPIO block | `brcm,brcmstb-gpio`, `0x10_7d517c00` (0x40), `brcm,gpio-bank-widths = <17 6>`, `brcm,gpio-direct`; no `interrupt-controller` | DTB:612-621; the board deletes it with the comment "Don't use GIO_AON as an interrupt controller because it will clash with the firmware monitoring the PMIC interrupt via the VPU" (`bcm2712-rpi-5-b.dts:507-513`) | A |
| GPIO registers | per bank of 0x20 bytes: output-disable `+0x00`, data `+0x04`, direction `+0x08`, then event control, event interrupt, mask, level, status | [`gpio-brcmstb.c:16-37`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/gpio/gpio-brcmstb.c#L16-L37) | A |
| Meaning of `brcm,gpio-direct` | sets the flag whose comment is "ignore shadow registers" | `gpio-brcmstb.c:634-635`; `R/include/linux/gpio/generic.h:21` | A |
| Pin pulls | `emmc_sd_pulls`: `emmc_cmd`, `emmc_dat0` to `emmc_dat3`, `bias-pull-up`, in `/soc@107c000000/pinctrl@7d504100` | DTB:401, 475-479 | A |
| Card-detect pin | `emmc_aon_cd_pins`: function `sd_card_g`, pin `aon_gpio5`, `bias-pull-up`, in `/soc@107c000000/pinctrl@7d510700` | DTB:540, 589-594 | A |
| RP1 run line | `rp1_run_hog`: `gpios = <2 GPIO_ACTIVE_HIGH>`, `output-high`, "RP1 RUN pin" | DTB:622-627; `bcm2712-rpi-5-b.dts:655-660` | A |

The meaning of the voltage control follows from the two properties: AON GPIO 3 high selects 1.8 V on the IO lines, low selects 3.3 V; AON GPIO 4 high powers the card (B, read from `states` and `enable-active-high`).
The direction register is active for inputs: "direction bits have 0 = output and 1 = input" ([`gpio-brcmstb.c:671-673`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/gpio/gpio-brcmstb.c#L671-L673)).

### 3.6 RP1's peripherals

Offsets are in the RP1 space of section 3.3; every row is from the DTB (lines given) and the driver's match line in the Raspberry Pi tree; confidence A.
The parent oscillator is `clk_xosc`, fixed at 50 MHz (DTB:64-69).

Enabled, or without a `status` property:

| Node | DTB | Offset (size) | `compatible` | RP1 interrupt | Linux driver |
|---|---|---|---|---|---|
| `rp1_mbox` | 1133 | `0x8000` (0x4000) | `raspberrypi,rp1-mbox` | 58 | [`rp1-mailbox.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mailbox/rp1-mailbox.c#L26-L39), match at :178 |
| `rp1_clocks` | 1142 | `0x18000` (0x10038) | `raspberrypi,rp1-clocks` | none | [`clk-rp1.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/clk/clk-rp1.c#L18-L74), match at :2445 |
| `rp1_adc` | 1611 | `0xc8000` (0x4000) | `raspberrypi,rp1-adc` | none | `R/drivers/hwmon/rp1-adc.c:284` |
| `rp1_gpio` | 1622 | `0xd0000`, `0xe0000`, `0xf0000` (0xc000 each) | `raspberrypi,rp1-gpio` | 0, 1, 2 | [`pinctrl-rp1.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/pinctrl/pinctrl-rp1.c#L40-L49), match at :1544 |
| `rp1_eth` | 2193 | `0x100000` (0x4000) | `raspberrypi,rp1-gem`, `cdns,macb` | 6 | [`macb_main.c:5845`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/net/ethernet/cadence/macb_main.c#L5845) |
| `rp1_pio` | 2248 | `0x178000` (0x20) | `raspberrypi,rp1-pio` | 50, 51, rising edge | `R/drivers/misc/rp1-pio.c:2544` |
| `rp1_dma` | 2287 | `0x188000` (0x1000) | `snps,axi-dma-1.01a` | 40 | `R/drivers/dma/dw-axi-dmac/dw-axi-dmac-platform.c:1959` |
| `rp1_usb0` | 2306 | `0x200000` (0x100000) | `snps,dwc3` | 31, rising edge | `R/drivers/usb/dwc3/core.c:2889` |
| `rp1_usb1` | 2326 | `0x300000` (0x100000) | `snps,dwc3` | 36, rising edge | same |
| `sram@400000` and `rp1_fw_shmem` | 2396, 2404 | `0x400000` (0x10000); `0x40ff00` (0x100) | `mmio-sram`; `raspberrypi,rp1-shmem` | none | shared buffer of `rp1_firmware` (`R/drivers/firmware/rp1-fw.c:236`) |
| `gpiomem@d0000` | 2411 | `0xd0000` (0x30000) | `raspberrypi,gpiomem` | none | `R/drivers/char/raspberrypi-gpiomem.c:252` |

Disabled in this device tree:

| Nodes | DTB | `compatible` | RP1 interrupt | Linux driver |
|---|---|---|---|---|
| UART0 to UART5, `0x30000` to `0x44000` (0x100 each) | 1152-1242 | `arm,pl011-axi` | 25, 42 to 46 | [`amba-pl011.c:3267`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/tty/serial/amba-pl011.c#L3267) |
| SPI8, SPI0 to SPI7 (0x130 each) | 1243-1418 | `snps,dw-apb-ssi` | 56; 19 to 24; 54, 55 | `R/drivers/spi/spi-dw-mmio.c:414` |
| I2C0 to I2C6 (0x1000 each) | 1419-1513 | `snps,designware-i2c` | 7 to 13 | `R/drivers/i2c/busses/i2c-designware-platdrv.c:348` |
| `audio_out@94000`, PWM0, PWM1, I2S0 to I2S2 | 1514-1590 | `raspberrypi,rp1-audio-out`, `raspberrypi,rp1-pwm`, `snps,designware-i2s` | none | `R/drivers/pwm/pwm-rp1.c:153`; the audio and I2S drivers were not read |
| `sdio_clk0`, `sdio_clk1` | 1591-1601 | `raspberrypi,rp1-sdio-clk` | none | `R/drivers/clk/clk-rp1-sdio.c:582` |
| `mmc@180000`, `mmc@184000` | 2259-2286 | `raspberrypi,rp1-dwcmshc` | 17, 18 | [`sdhci-of-dwcmshc.c:1231-1238`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mmc/host/sdhci-of-dwcmshc.c#L1231-L1238), match at :1365-1366 |
| CSI0, CSI1, DSI0, DSI1, `vec`, `dpi` | 2220-2247, 2344-2395 | `raspberrypi,rp1-cfe`, `raspberrypi,rp1dsi`, `raspberrypi,rp1vec`, `raspberrypi,rp1dpi` | 47, 48, 49 | `R/drivers/media/platform/raspberrypi/rp1_cfe/cfe.c:2634`, `R/drivers/gpu/drm/rp1/` |

Three details of the enabled nodes:

- Ethernet: `phy-mode = "rgmii-id"`, PHY at address 1 reset through RP1 GPIO 32, active low, for 5 ms (DTB:2201-2216); the driver asserts it, sleeps that many milliseconds and releases it (`R/drivers/net/ethernet/cadence/macb_main.c:497-506`, `:6054-6055`).
- The clock node carries `assigned-clock-rates`: 1 GHz, 1.536 GHz, 200 MHz, 125 MHz, 125 MHz, 61.44 MHz, 153.6 MHz, 200 MHz, 100 MHz, 50 MHz, 1 MHz, 200 MHz, 50 MHz (DTB:1147-1148), applied by the clock driver when it probes (B: `clk-rp1.c` is 2,463 lines and was not read beyond its register offsets).
- The 40-pin header's SDHCI options are the pin groups `rp1_sdio0_22_27` and `rp1_sdio1_28_33` (DTB:1795, 1823), and they are disabled.

## 4. What the SoC does before the link comes up

All line numbers in this section are in [`R/drivers/pci/controller/pcie-brcmstb.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/pci/controller/pcie-brcmstb.c) unless another file is named.
Offsets are from `0x10_00120000`.

### 4.1 Which driver binds, and with what configuration

- Match: `"brcm,bcm2712-pcie"` gets `bcm2712_cfg` (:2316, :2255-2263): register offsets of the BCM7712 family (:2231-2237), PERST handled like BCM7278, the generic bridge reset, a BCM2712-specific `post_setup`, the quirks `CFG_QUIRK_AVOID_BRIDGE_SHUTDOWN` and `CFG_QUIRK_NO_SSC`, and ten inbound windows.
- Offsets (:2231-2237): `RGR1_SW_INIT_1` `0x9210`, `EXT_CFG_INDEX` `0x9000`, `EXT_CFG_DATA` `0x8000`, `PCIE_HARD_DEBUG` `0x4304`, `PCIE_INTR2_CPU_BASE` `0x4400`.
- The module is ordered after the MSI-X controller: `MODULE_SOFTDEP("pre: irq_bcm2712_mip")` (:2612).
- The two disabled controllers use the same driver: `pcie0` on SPI 213 and 214 with reset line 42 and its own MSI controller, `pcie1` on SPI 223 and 224 with reset line 43 and `mip1` (DTB:1034-1094).

### 4.2 Probe order

`brcm_pcie_probe` (:2436-2589), in order:

1. Map resource 0 (:2472).
2. Get the optional clock `"sw_pcie"` (:2476): the node has no `clocks` property, so there is none to enable.
3. Read `max-link-speed` (:2480): generation 2. Spread spectrum stays off because of `CFG_QUIRK_NO_SSC` (:2483-2484).
4. Get four optional reset controls (:2488-2502): `"rescal"` shared, present; `"perst"`, absent; `"bridge"` exclusive, present; `"swinit"`, absent.
5. Release the bridge reset (:2508), which is a write to the SW_INIT controller (section 4.6).
6. Reset RESCAL (:2529, section 4.6).
7. `brcm_phy_start` (:2535) returns 0 at once for this configuration (:2011).
8. `brcm_pcie_setup` (:2542, section 4.3).
9. Read `PCIE_MISC_REVISION` `0x406c` (:2546).
10. The internal MSI controller is enabled only if `msi-parent` is the node itself (:2554-2566): false for `pcie2`.
11. `pci_host_probe` (:2574) enumerates the bus; the link is started during that, from `brcm_pcie_add_bus` (section 4.4).
12. If the link is still down after the probe, the probe fails (:2575-2576).

### 4.3 Register writes, in order

"Does not say" means the source gives no reason.

| When | Register | What is written | Lines | Why, according to the source |
|---|---|---|---|---|
| probe, step 5 | SW_INIT controller, not the root complex | bridge reset released | :950-967 | does not say |
| probe, step 6 | RESCAL, not the root complex | reset sequence | :2529 | does not say |
| setup | bridge reset: the SW_INIT controller, because the `"bridge"` reset control exists; the register `PCIE_RGR1_SW_INIT_1` `0x9210` is used only when it does not | asserted, 100 to 200 us, released | :1379-1398, :950-974 | "Reset the bridge" |
| setup | `PCIE_HARD_DEBUG` `0x4304` | bit `0x08000000` (SERDES_IDDQ) cleared, then 100 to 200 us | :1400-1407 | "Wait for SerDes to be stable" |
| setup | `PCIE_MISC_MISC_CTRL` `0x4008` | SCB_ACCESS_EN, CFG_READ_UR_MODE, RCB_MPS_MODE and RCB_64B_MODE set to 1; MAX_BURST_SIZE set to 2 | :1409-1433 | the comment lists the fields only; the burst value 2 is "512 bytes" for this family |
| setup | inbound windows | three windows, see below | :1435-1439, :1165-1366 | "7712 and newer chips may have many BARs, with each offering a non-overlapping viewport to system memory" |
| setup | `PCIE_MISC_PCIE_STATUS` `0x4068` | read: bit `0x80` must be 1, else "PCIe RC controller misconfigured as Endpoint" | :1441-1444, :890-897 | does not say |
| setup | `PCIE_RC_CFG_PRIV1_LINK_CAPABILITY` `0x04dc` | L0s cleared because `aspm-no-l0s` is present | :1473-1477 | "Don't advertise L0s capability if 'aspm-no-l0s'" |
| setup | `0x04dc`, `PCIE_RC_PL_REG_PHY_CTL_1` `0x1804` | link width 4 if the capability differs; bit `0x8` of PHY_CTL_1 set | :1483-1498 | the "num-lanes" property "assume[s] that the chip's default link width capability information is incorrect/undesired" |
| setup | `PCIE_RC_CFG_PRIV1_ID_VAL3` `0x043c` | class `0x060400` | :1500-1507 | "show the right class for a PCIe-PCIe bridge (the default setting is to be EP mode)" |
| setup | `PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO` `0x400c`, `_HI` `0x4010`, `_BASE_LIMIT` `0x4070`, `_BASE_HI` `0x4080`, `_LIMIT_HI` `0x4084` | one outbound window per `ranges` entry; the second window's registers are 8, 8, 4, 8 and 8 bytes further | :1509-1538, :620-661, :107-164 | does not say |
| setup | `PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1` `0x0188` | little-endian mode | :1540-1544 | "PCIe->SCB endian mode for inbound window" |
| post-setup | `PCIE_RC_DL_MDIO_ADDR` `0x1100`, `PCIE_RC_DL_MDIO_WR_DATA` `0x1104` | address `0x1600`, then registers `0x16 0x17 0x18 0x19 0x1b 0x1c 0x1e` get `0x50b9 0xbda1 0x0094 0x97b4 0x5030 0x5030 0x0007` | :1031-1049, :552-566 | "Allow a 54MHz (xosc) refclk source"; the values themselves are not explained |
| post-setup | `PCIE_RC_PL_PHY_CTL_15` `0x184c` | clock period `0x12` | :1051-1058 | "PM clock period is 18.52ns (1/54MHz, round down)" |
| post-setup | `PCIE_MISC_UBUS_CTRL` `0x40a4` | bits 13 and 19 set; `PCIE_MISC_AXI_READ_ERROR_DATA` `0x4170` gets `0xffffffff` | :1060-1068 | "BCM7712/2712 uses a UBUS-AXI bridge. Suppress AXI error responses and return 1s for read failures." |
| post-setup | `PCIE_MISC_UBUS_TIMEOUT` `0x40a8`, `PCIE_MISC_RC_CONFIG_RETRY_TIMEOUT` `0x405c` | `0xb2d0000`, `0xaba0000` | :1070-1082 | 250 ms and about 240 ms "in clocks of 750MHz" |
| post-setup | `PCIE_MISC_AXI_INTF_CTRL` `0x416c` | one bit cleared, three set; on a "2712C1 chip, or a single-lane RC" the maximum of outstanding requests becomes 15 | :1091-1109 | "Set chicken bits for 2712D0", then a work-around for "spurious QoS=0 assignments to inbound traffic" |
| post-setup | `PCIE_MISC_CTRL_1` `0x40a0` | vendor-defined-message reception enabled because `brcm,vdm-qos-map` is present | :1111-1114, :1132-1136 | "Enable VDM reception" |
| post-setup | `PCIE_MISC_VDM_PRIORITY_TO_QOS_MAP_LO` `0x4168`, `_HI` `0x4164`, `PCIE_RC_TL_VDM_CTL1` `0x0a0c`, `PCIE_RC_TL_VDM_CTL0` `0x0a20` | `0xbbaa9888` in both map registers (the eight nibbles of the property, lowest first); CTL1 gets 0; CTL0 gets three bits set | :1138-1159 | "Match Vendor ID of 0", "Forward VDMs to priority interface anyway" |
| link start | `0x04dc`, LNKCTL2 | target and maximum speed 2 | :1781-1783, :607-618 | "Limit the generation if specified" |
| link start | `PCIE_HARD_DEBUG` `0x4304` | CLKREQ bits cleared | :1787-1790 | "Disable CLKREQ# input prior to link-up" |
| link start | `PCIE_MISC_PCIE_CTRL` `0x4064` | bit `0x4` (`PCIE_MISC_PCIE_CTRL_PCIE_PERSTB_MASK`, :138) set to 1: reset released | :1792, :1810, :1006-1016 | "Unassert the fundamental reset"; "Perst bit has moved and assert value is 0" |
| link start | `PCIE_HARD_DEBUG` `0x4304` | bit `0x200000` (L1SS enable) set, the other CLKREQ bits left clear | :1836, :1574-1640 | mode `"default"`: "Provides L0s, L1, and L1SS, but not compliant to provide Clock Power Management" |

The inbound windows, with the register contents derived from the code and the three `dma-ranges` entries in device-tree order (B: the order of the list was not traced to the end).
`brcm_bar_reg_offset` and `brcm_ubus_reg_offset` give the addresses (:1312-1326), the size is encoded by `brcm_pcie_encode_ibar_size` (:509-521), and the bus remap registers get the CPU address plus their enable bit (:1356-1363).

| Window | PCIe address to CPU address | Size | BAR registers, `PCIE_MISC_RC_BAR1_CONFIG_LO` `0x402c` plus 8 x (n - 1), and the next word | Bus remap, `PCIE_MISC_UBUS_BAR1_CONFIG_REMAP` `0x40ac` plus 8 x (n - 1), and the next word |
|---|---|---|---|---|
| 1 | `0x0` to `0x1f_00000000` | 4 MiB | `0x402c`: `0x00000007`; `0x4030`: `0x00000000` | `0x40ac`: `0x00000001`; `0x40b0`: `0x0000001f` |
| 2 | `0x10_00000000` to `0x0` | 64 GiB | `0x4034`: `0x00000015`; `0x4038`: `0x00000010` | `0x40b4`: `0x00000001`; `0x40b8`: `0x00000000` |
| 3 | `0xff_fffff000` to `0x10_00130000` | 4 KiB | `0x403c`: `0xfffff01c`; `0x4040`: `0x000000ff` | `0x40bc`: `0x00013001`; `0x40c0`: `0x00000010` |

Window 3 is the one that turns an RP1 interrupt into a GIC interrupt: the MSI address `0xff_fffff000` lands on `mip0`.
A Linux Pi 5 can confirm these twelve words with read-only `devmem` on `0x100012402c` to `0x10001240c0`.

### 4.4 Link start

`brcm_pcie_start_link` (:1772-1868) is called from two places only: `brcm_pcie_add_bus` (:1893-1930) and resume (:2164).

- `brcm_pcie_add_bus` returns at once unless the new bus's parent is the root bus (:1900-1901); the PCI core calls it for every bus it registers, the root bus included (`R/drivers/pci/probe.c:1044-1048`).
- So the link is started when a first child bus appears, which happens when the enumeration sees a bridge at `00:00.0`; the driver made the root complex look like one when it wrote the class code (section 4.3). The source shows the flow; it does not explain it (B).
- Then: limit the speed to generation 2, clear the CLKREQ bits, release PERST# (:1781-1813).
- "Wait for 100ms after PERST# deassertion; see PCIe CEM specification sections 2.2, PCIe r5.0, 6.6.1." (:1817-1821); `PCIE_RESET_CONFIG_WAIT_MS` is 100 (`R/drivers/pci/pci.h:60`).
- Then poll the link up to 100 ms more (:1823-1834): `brcm_pcie_link_up` reads `PCIE_MISC_PCIE_STATUS` `0x4068` and wants bit `0x20` (data link active) and bit `0x10` (PHY link up) both 1 (:899-906).
- If the link is down, the function fails with "link down" (:1831-1834) and so does the probe (:2575-2576).
- If it is up: CLKREQ mode, then the link status is read and printed as "link up, <speed> x<width>" (:1846-1851).

### 4.5 Config-space access

`brcm_pcie_map_bus` (:908-927):

- The root complex's own registers are at its base plus the config offset, for device 0, function 0 of the root bus only (:915-917).
- For anything else, "An access to our HW w/o link-up will cause a CPU Abort" (:919), so the driver tests the link first and returns a null pointer when it is down (:920-921).
- A device is reached by writing an index built from bus, device, function to `EXT_CFG_INDEX` `0x9000` and reading or writing `EXT_CFG_DATA` `0x8000` (:923-926).

### 4.6 The two reset controllers

- SW_INIT ([`reset-brcmstb.c:22-32`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/reset/reset-brcmstb.c#L22-L32), `:51-62`): per bank of 0x18 bytes, set `+0x00`, clear `+0x04`, status `+0x08`; line 44 is bank 1, bit 12, at `0x10_01504330`, `0x10_01504334` and `0x10_01504338`. A release is followed by 100 to 200 us: "typically 14us for the worst case".
- RESCAL ([`reset-brcmstb-rescal.c:11-15`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/reset/reset-brcmstb-rescal.c#L11-L15), `:24-54`): bit 0 of START `+0x00` set and read back, bit 0 of STATUS `+0x08` polled every 100 us for at most 1000 us, START bit 0 cleared. Base `0x10_00119500`.
- "rescal" is shared: `pcie0`, `pcie1` and `pcie2` name the same controller (DTB:1049, 1074, 1111).

### 4.7 MSI: the `mip0` block

The node is at DTB:2419-2426; the driver is [`R/drivers/irqchip/irq-bcm2712-mip.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/irqchip/irq-bcm2712-mip.c), 306 lines; its binding calls it the "external MSI-X controller for PCIe root complex" ([`brcm,bcm2712-msix.yaml:12-27`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/Documentation/devicetree/bindings/interrupt-controller/brcm,bcm2712-msix.yaml#L12-L27)).
Confidence A.

| Register, offset from `0x10_00130000` | Name | Set at init to |
|---|---|---|
| `0x00`, `0x10` | `MIP_INT_RAISE`, `MIP_INT_CLEAR` | not written |
| `0x20`, `0x30` | `MIP_INT_CFGL_HOST`, `MIP_INT_CFGH_HOST` | all ones |
| `0x40`, `0x50` | `MIP_INT_MASKL_HOST`, `MIP_INT_MASKH_HOST` | 0 |
| `0x60`, `0x70` | `MIP_INT_MASKL_VPU`, `MIP_INT_MASKH_VPU` | all ones |
| `0x80`, `0x90`, `0xa0`, `0xb0` | `MIP_INT_STATUSL_HOST`, `MIP_INT_STATUSH_HOST`, `MIP_INT_STATUSL_VPU`, `MIP_INT_STATUSH_VPU` | not written |

- Offsets: :17-28. Initial values: :174-185, "All MSI-X unmasked for the host, masked for the VPU, and edge-triggered."
- The driver takes the message address from the second `reg` entry, `0xff_fffff000`, and the number of lines and their base from `msi-ranges`: 64 lines from SPI 128 (:206-239).
- An allocated MSI is composed as: address `0xff_fffff000`, data = its index (:54-61).
- The same index selects the GIC line of its parent interrupt: SPI 128 + index, rising edge (:86-132, the fwspec at :101-105).
- The sources do not say how the block turns a write into a line; the driver is written as if the data value were the line index (B).

### 4.8 Clocks, power, interrupts: what `pcie2` does without

- No clock: the node has no `clocks` property and the driver only looks for an optional one (:2476).
- No power switch: `vpcie3v3-supply` is absent; only `pcie1` has one, `pcie1_3v3` (DTB:1082).
- No interrupt of its own requested: see section 3.4.
- Quirks: `CFG_QUIRK_AVOID_BRIDGE_SHUTDOWN` and `CFG_QUIRK_NO_SSC`; `PCI_VENDOR_ID_RPI` devices get a device-tree node made for them by `of_pci_make_dev_node` (`R/drivers/pci/quirks.c:6386`).

### 4.9 What mainline v7.3 does differently

In [`V/drivers/pci/controller/pcie-brcmstb.c`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/pci/controller/pcie-brcmstb.c), 2,216 lines:

- The post-setup stops after the PHY clock period: none of the UBUS control, timeouts, AXI interface and QoS writes is there (:895-923).
- `bcm2712_cfg` has only `CFG_QUIRK_AVOID_BRIDGE_SHUTDOWN` (:1955-1961).
- The link is started from the same two places (:1474-1511, :1747).

## 5. RP1

### 5.1 The driver that binds `1de4:0001`

[`R/drivers/mfd/rp1.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mfd/rp1.c), 381 lines, built in (`CONFIG_MFD_RP1=y` at [`bcm2712_defconfig:872`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/configs/bcm2712_defconfig#L872)).
The device is `PCI_DEVICE(0x1de4, 0x0001)` (:365-367; `R/include/linux/pci_ids.h:2627-2628`).
`rp1_probe` (:257-354), in order; confidence A.

1. Ask for an optional reset control (:266-269). The device-tree node Linux makes for a PCI device has only the standard properties (`R/drivers/pci/of_property.c:356-411`), so nothing is reset on this tree (B).
2. Give up if BAR1 is 0x10000 bytes long or less: "Not initialised - is the firmware running?" (:274-278).
3. Enable the device and bus mastering (:281-288).
4. Allocate exactly 61 MSI-X vectors (:290-295).
5. Read the chip id at BAR1 + 0 and the platform at BAR1 + 4 (:309-311); the id must be `0x20001927` (:314-317, `R/include/linux/rp1_platform.h:12-16`).
6. Find the node named `rp1` in the device tree (:319-323) and add a linear interrupt domain of 61 lines on it (:326-327).
7. Map BAR1 + `0x108000` for the interrupt control registers (:332, `RP1_PCIE_APBS_BASE` in `rp1.h:68`).
8. For each line 0 to 60: create the mapping, install the chip, and chain the handler on that MSI-X vector (:334-347).
9. Create a platform device for every child of `rp1` (:350).

The interrupt registers (:52-65): per line, `0x8 + 4 x n` with set and clear aliases at `+0x800` and `+0xc00`; bit 0 enables the line, bit 2 acknowledges, bit 3 enables automatic acknowledgement for level-triggered lines (:120-141, :206-215).

BARs: Linux does not size them. BAR1's start is the base of every RP1 register access (:306), and the binding says "The peripherals are accessed by addressing the PCI BAR1 region" ([`pci1de4,1.yaml:12-34`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/Documentation/devicetree/bindings/misc/pci1de4,1.yaml#L12-L34)).

Why Linux has to create the RP1 devices itself: the default population stops at `pcie2`, because the node does not match the `simple-bus` table it uses (`R/drivers/of/platform.c:370-372`, `:476-480`).

The second driver, [`R/drivers/misc/rp1/rp1_pci.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/misc/rp1/rp1_pci.c), is not selected by the Raspberry Pi configuration (`CONFIG_MISC_RP1` is absent from the defconfig). It does the same with a node named `rp1_nexus` (:201-204) and, failing that, an overlay (:284).

### 5.2 How an RP1 interrupt reaches the GIC

Steps 1, 2, 4 and 5 are in the sources (A); step 3 is the inference of section 4.7 (B).

1. A peripheral is described with `interrupts = <n flags>` in the `rp1` node; its driver asks the RP1 domain, which takes `n` as the hardware interrupt number and as the index of the MSI-X vector (:185-204).
2. When the interrupt is enabled, the driver sets the enable bit of line `n` at BAR1 + `0x108000` (:206-215).
3. RP1 sends the MSI-X write: address `0xff_fffff000`, data = the index `mip0` gave that vector. For RP1 interrupt `n`, `mip0` index `n`, so GIC SPI 128 + `n`, INTID 160 + `n`.
4. The root complex's third inbound window routes the write to `mip0` at `0x10_00130000`.
5. Linux handles that SPI with `rp1_chained_handle_irq`, chained on every vector (:345-346); it takes its hardware interrupt number modulo 64 to find the RP1 line again (:166-183).

So, on the inference: USB0 is SPI 159, USB1 SPI 164, Ethernet SPI 134, the three GPIO banks SPI 128 to 130, the mailbox SPI 186.

### 5.3 The RP1 firmware

- No loader was found in the files read. [`R/drivers/firmware/rp1-fw.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/firmware/rp1-fw.c), 315 lines, is a client of RP1's mailbox: it sends two messages, `GET_FIRMWARE_VERSION` (0x0001) and `GET_FEATURE` (0x0002), to the firmware that already runs on RP1 (:19-48).
- The mailbox is the `rp1_mbox` node, whose driver documents the registers: `SYSCFG_PROC_EVENTS` `0x08`, `HOST_EVENTS` `0x0c`, `HOST_EVENT_IRQ_EN` `0x10`, `HOST_EVENT_IRQ` `0x14`, with set and clear aliases ([`rp1-mailbox.c:26-39`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mailbox/rp1-mailbox.c#L26-L39)).
- The root of the device tree declares `rp1_firmware` with that mailbox on channel 0 and the shared buffer (DTB:2810-2815).
- Both drivers are modules in the firmware's kernel (`CONFIG_FIRMWARE_RP1=m`, `CONFIG_MBOX_RP1=m`: defconfig :463, :1572).
- Where that firmware comes from, and in what state RP1 is when the kernel gets control, is not in the sources read (section 8).

### 5.4 RP1 GPIO

From [`pinctrl-rp1.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/pinctrl/pinctrl-rp1.c#L1602-L1623), 1,731 lines; confidence A.

- 54 GPIO lines in three banks (:40-41); per pin a status register at `0x00` and a control register at `0x04` (:48-49), the function in bits 0 to 4 of the control register (:66-67).
- Each bank has four views 0x1000 apart: read-write, XOR, set, clear (:43-46).
- The probe carries a warning: "If the link to RP1 is in L1, then the BRCMSTB RC will buffer many outbound writes - and generate write responses for them, despite the fact that the link is not yet active", which "destroy[s] any pacing that an application may require in the 1-10us range" (:1602-1609).
- The driver paces its writes through a root complex register at its base + `0xc0` (:1610-1623, :1654), unless the module parameter `pace_pin_updates` is cleared (:582-584).

## 6. The microSD controller

### 6.1 Node and driver

- The node is DTB:335-355, the board part is [`bcm2712-rpi-5-b.dts:341-355`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts#L341-L355), under the comment "SDIO1 is used to drive the SD card".
- The driver that binds `brcm,bcm2712-sdhci` is [`R/drivers/mmc/host/sdhci-brcmstb.c`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mmc/host/sdhci-brcmstb.c), 837 lines, match at :509-510.
- `sdhci-of-dwcmshc.c` is not in this path: on this SoC it binds only RP1's two disabled controllers (section 3.6).
- Built in by default with `ARCH_BRCMSTB` ([`drivers/mmc/host/Kconfig:1084-1090`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mmc/host/Kconfig#L1084-L1090)); it is absent from the firmware's module tree.
- The host registers are the standard SDHCI set ([`sdhci.h:30-251`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/mmc/host/sdhci.h#L30-L251)): argument `0x08`, command `0x0e`, present state `0x24`, host control `0x28`, power `0x29`, clock control `0x2c`, software reset `0x2f`, interrupt status, enable and signal `0x30`, `0x34`, `0x38`, host control 2 `0x3e`, capabilities `0x40`.

### 6.2 What Linux applies for BCM2712

`match_priv_2712` (:479-484): the card-busy flag, an enhanced-strobe callback, `sdhci_brcmstb_cfginit_2712`, and `sdhci_brcmstb_ops_2712` (:455-463): the BCM2712 clock and power callbacks, the generic reset and bus width, and a minimum clock of 400 kHz.
No `quirks` or `quirks2` are set by this driver for this SoC.

The `cfg` registers (:35-51), all in the block at `0x10_00fff400`:

| Register | Offset | Written by | When | Source |
|---|---|---|---|---|
| `SDIO_CFG_CTRL` | `0x00` | bit 30 cleared, bit 31 set: card presence forced | the slot is not removable or is polled (:284-291) | `sdhci-brcmstb.c` |
| `SDIO_CFG_SD_PIN_SEL` | `0x44` | bit 0 for eMMC timings, bit 1 otherwise | every `set_clock` (:177-183) | same |
| `SDIO_CFG_CQ_CAPABILITY` | `0x4c` | `(3 << 12)` plus the base clock in MHz, 200 here (:293-296) | init, always | same |
| `SDIO_CFG_MAX_50MHZ_MODE` | `0x1ac` | bit 0 cleared, bit 31 set (:275-279) | init, when SDR50, SDR104 or an eMMC HS mode is wanted: "select the delay line PHY as the clock source" | same |

- The device tree asks for SDR50, DDR50 and SDR104 (DTB:348-350), so on this board the PHY selection and the command-queue write both happen.
- Probe order (:578-754): clock, `sdhci_pltfm_init`, command queue if `supports-cqe` (present, DTB:351), map resource 1 as `cfg` (:628), `sdhci_get_of_property`, `mmc_of_parse`, `cfginit` (:696-697), read the capabilities and clear the UHS bits (:704-708) so that only the device-tree UHS modes remain.
- No `clock-frequency` property in the node, so the controller's own base clock value stays as its capabilities register reports it.
- Minimum clock: "At card clock frequencies lower than 400kHz, register writes may be dropped by the host bus interface." (:397-404).

### 6.3 Clocks and power

- Clock: `clk_emmc2`, a `fixed-clock` of 200 MHz whose node has only a frequency (DTB:40-43); the driver gets it and enables it (:598), with nothing to program.
- `sdhci_bcm2712_set_clock` (:156-190): stops the clock, selects SD or eMMC pins in `cfg`, computes the divisor, and enables the clock through `sdhci_enable_clk` (`sdhci.c:2014-2065`): internal clock on, wait up to 150 ms for it to stabilise, card clock on.
- `sdhci_brcmstb_set_power` (:207-216): `mmc_regulator_set_ocr` on `vmmc` (`R/drivers/mmc/core/regulator.c:107`), then `sdhci_set_power_noreg` (`sdhci.c:2127`), which writes the voltage bits to the power register and then the power-on bit.
- The regulators: the device tree ties `vmmc` to AON GPIO 4 and `vqmmc` to AON GPIO 3 (section 3.5), and the MMC core sets the IO voltage through `mmc_set_signal_voltage` (`R/drivers/mmc/core/core.c:1173`) and the regulator's setter (`regulator.c:183`). That these calls move the GPIO lines is B: `R/drivers/regulator/fixed.c` and `R/drivers/regulator/gpio-regulator.c` were not read line by line.

### 6.4 Card detection

- The slot is removable and declared with `cd-gpios` on AON GPIO 5, active low (DTB:352).
- Linux asks for an interrupt on that GPIO (`R/drivers/mmc/core/slot-gpio.c:105-138`); when it cannot get one it sets `MMC_CAP_NEEDS_POLL` (:136-137).
- The GPIO block is not an interrupt controller in this device tree, and its driver only creates an interrupt chip when the property is present ([`gpio-brcmstb.c:612-617`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/drivers/gpio/gpio-brcmstb.c#L612-L617)).
- So on this board Linux polls the card-detect line, the MMC core rescans every second (`core.c:2348-2349`), and the driver forces card presence in the controller (section 6.2). The first two facts are A; the link between them, that `gpiod_to_irq` fails here, is B.
- Test on a Linux Pi 5: no line of `/proc/interrupts` names the card-detect GPIO for `mmc0`.

### 6.5 The path to CMD0

In order, at the commit; confidence A for each line.

1. `sdhci_setup_host` (`sdhci.c:4304`) ends with `sdhci_init(host, 0)` (:4932): reset of the host, bit 0 of `SDHCI_SOFTWARE_RESET` `0x2f` (`SDHCI_RESET_ALL`, `sdhci.h:159`), polled for at most 100 ms (:204-235, :253-262), then the default interrupt set written to `0x34` and `0x38` (:300-314).
2. The host's interrupt is requested (:4934-4935).
3. `mmc_start_host` (`core.c:2352-2368`) sets the first identification frequency to `max(min(400 kHz, f_max), f_min)` (:2357, `freqs` at :53); this driver's minimum is also 400 kHz (`sdhci.c:4499-4500`). It powers the slot up once, then asks for the card-detect interrupt and triggers a detect (:2366-2367).
4. `mmc_rescan` (:2265-2350) gives up if no card is present (:2297-2302), then calls `mmc_rescan_try_freq` for 400 kHz, 300 kHz, 200 kHz and 100 kHz (:2322-2333).
5. `mmc_rescan_try_freq` (:2112) calls `mmc_power_up` (:2119).
6. `mmc_power_up` (:1350-1382): sets the voltage and power state, delays, sets the clock to the identification frequency, sets power on and calls `set_ios`, which reaches the driver's `set_clock` and `set_power` (`sdhci.c:2403`, `:2420`); the last delay "must be at least 74 clock sizes, or 1 ms" (:1377-1381).
7. `mmc_sd_get_cid` (`R/drivers/mmc/core/sd.c:834`) sends CMD0 through `mmc_go_idle` (:853), then CMD8 (:861), then ACMD41 (:884).

### 6.6 `cfg`, `busisol`, `lcpll`

- On `rpi-6.6.y` ([`bcm2712.dtsi:1188-1200`](https://github.com/raspberrypi/linux/blob/bba53a117a4a5c29da892962332ff1605990e17a/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L1188-L1200)) the node has four regions: `host` `0x10_00fff000`, `cfg` `0x10_00fff400`, `busisol` `0x10_015040b0` with the comment "Bus isolation control", and `lcpll` `0x10_015200f0` with "LCPLL control misc0-8"; and a `sdhci-caps-mask`.
- On `rpi-6.12.y` ([`bcm2712.dtsi:201-211`](https://github.com/raspberrypi/linux/blob/75fdb7c4ce1c70a8febfb4ecded4067b2786bebc/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L201-L211)) and on the branch that built this DTB ([`bcm2712.dtsi:209-219`](https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712.dtsi#L209-L219)), only `host` and `cfg` remain, with `clock-names = "sw_sdio"` and `mmc-ddr-3_3v`.
- The word `busisol` appears nowhere in the drivers of the commit that built this DTB.
- `lcpll` remains only in the SD Express path, `bcm2712_init_sd_express` (:299-395), which needs a `sde-pcie` phandle, a third and a fourth register, a `sd-express` pin state and a `sde-1v8` regulator (:622-674). None is in the Pi 5 device tree, so that path is never taken on this board.
- The three words in the question Q16 of [docs/open-questions.md](../open-questions.md) are therefore answered for this firmware: `cfg` is the second region and section 6.2 lists its four registers; `busisol` is gone; `lcpll` is unreachable.

### 6.7 What mainline v7.3 does differently

In [`V/drivers/mmc/host/sdhci-brcmstb.c`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/mmc/host/sdhci-brcmstb.c), 697 lines:

- `sdhci_brcmstb_cfginit_2712` (:269) selects the delay-line PHY and forces presence; it does not write the command-queue register.
- `sdhci_brcmstb_ops_2712` (:343-349) uses the generic `set_clock` and `sdhci_set_power_and_bus_voltage`; there is no 400 kHz minimum and no SD Express entry point.
- `match_priv_2712` (:372-375) sets no flags; there is no SD Express code.
- Mainline describes RP1 as a PCI device instead of a flat bus: `&pcie2 { pci@0,0 { dev@0,0 { compatible = "pci1de4,1"; #include "rp1-common.dtsi" } } }` ([`V/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts:21-42`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts#L21-L42)), with clocks, I2C0 to I2C6, GPIO, Ethernet, CSI and USB only ([`rp1-common.dtsi`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/arch/arm64/boot/dts/broadcom/rp1-common.dtsi), 14 nodes, lines 14 to 178).
- The SD node is the same, comment included ([`bcm2712-rpi-5-b-base.dtsi:186-197`](https://github.com/torvalds/linux/blob/c03c1a14507dfaf8b856c2608f9ac216021fc222/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b-base.dtsi#L186-L197)).

Which of the two behaviours the hardware needs, the Raspberry Pi one or the mainline one, is not said by the sources.

## 7. What this means for DarwinTV

An ordered list of pieces, each with the Linux file to start from; it is not a schedule.
The first line of each part is the same work that [docs/patches.md](../patches.md) already names: SPIs for drivers (0034), without which neither path can take an interrupt.

**A. microSD block device (patch 0037)**

1. SPI 273 delivered to a driver, as INTID 305. Start from `R/drivers/irqchip/irq-gic.c:1092-1104` for the numbering and `R/drivers/mmc/host/sdhci.c:4934-4935` for the request.
2. The host registers at `0x10_00fff000`: `R/drivers/mmc/host/sdhci.c` (reset :204-235, default interrupts :300-314, clock :2014-2065, `sdhci_setup_host` :4304) and `R/drivers/mmc/host/sdhci.h:30-251` for the offsets.
3. The `cfg` block at `0x10_00fff400`: `R/drivers/mmc/host/sdhci-brcmstb.c` (:35-51, :156-190, :261-297).
4. Nothing to program for the clock, a fixed 200 MHz; the base clock reported by the capabilities register is a hardware read (section 8).
5. Card power and IO voltage on AON GPIO 4 and 3, card detect on AON GPIO 5, at `0x10_7d517c00`: `R/drivers/gpio/gpio-brcmstb.c:16-37`; the regulators seen from the MMC side: `R/drivers/mmc/core/regulator.c:107`, `:183`, and `R/drivers/mmc/host/sdhci-brcmstb.c:207-216`.
6. The pull-ups of the CMD and DAT lines and of the card-detect pin: `R/drivers/pinctrl/bcm/pinctrl-brcmstb-bcm2712.c` (match at :713; the pin registers were not read here).
7. Card detect by polling, with presence forced in the controller: `R/drivers/mmc/core/slot-gpio.c:105-138`, `R/drivers/mmc/core/core.c:2265-2368`, `R/drivers/mmc/host/sdhci-brcmstb.c:284-291`.
8. The card protocol and the block layer: `R/drivers/mmc/core/core.c:1350-1382`, `R/drivers/mmc/core/sd.c:834-884`, then `R/drivers/mmc/core/block.c` (3,532 lines, not read here).

**B. RP1: USB, Ethernet, the 40-pin header**

1. SPIs 128 to 191, edge-triggered, on top of the SPI work of part A.
2. The two reset controllers: `R/drivers/reset/reset-brcmstb.c:22-62` and `R/drivers/reset/reset-brcmstb-rescal.c:11-54`.
3. MSI-X: `R/drivers/irqchip/irq-bcm2712-mip.c` (306 lines), with `R/drivers/irqchip/irq-msi-lib.c` and `R/drivers/pci/msi/` (not read); the host module declares it as a prerequisite (`pcie-brcmstb.c:2612`).
4. The host controller: `R/drivers/pci/controller/pcie-brcmstb.c` (:2436-2589, :1368-1553, :1029-1163, :1772-1868, :908-927).
5. PCI enumeration and the device-tree node for the endpoint: `R/drivers/pci/probe.c`, `R/drivers/pci/host-bridge.c`, `R/drivers/pci/of.c:666-736`, `R/drivers/pci/of_property.c:356-411`, `R/drivers/pci/quirks.c:6386`.
6. The RP1 bridge: `R/drivers/mfd/rp1.c:166-231` and `:257-354`.
7. RP1 clocks and the firmware channel: `R/drivers/clk/clk-rp1.c` (2,463 lines), `R/drivers/firmware/rp1-fw.c:19-48`, `R/drivers/mailbox/rp1-mailbox.c:26-39`.
8. GPIO: `R/drivers/pinctrl/pinctrl-rp1.c` (1,731 lines).
9. Ethernet: `R/drivers/net/ethernet/cadence/macb_main.c` (6,451 lines, match at :5845), plus a PHY driver that was not read.
10. USB: `R/drivers/usb/dwc3/core.c` (2,926 lines), `R/drivers/usb/dwc3/host.c` (241 lines), `R/drivers/usb/host/xhci-plat.c` (not read).

Two rules follow from the sources for anyone who writes part B without them:

- Read the link status (`0x10_00124068`, bits `0x20` and `0x10`) before any access to RP1; the host driver warns that a config access without link aborts the CPU.
- Do not trust the order of writes that reach RP1 while the link is in L1; the pin driver works around it.

Neither path was tested under QEMU here, and the plan already says SDHCI is hardware-only.

## 8. Open points

Everything below is not in the sources read.

| Point | What is missing | A concrete test |
|---|---|---|
| Register meanings of BCM2712 | Why the MDIO values, the AXI interface bits, the timeouts and the UBUS control are what they are; what the status bits mean beyond the two the driver tests | the datasheet, not available to this pass |
| The MSI block's decoding | How a write at `0xff_fffff000` with a data value becomes a GIC line; the driver is written as if data were the line index | on a Linux Pi 5, `lspci -vv` for the MSI-X table of the RP1 function, and `/proc/interrupts` for the SPI numbers in use |
| RP1 interrupt to SPI | "SPI 128 + n" rests on the order of allocation in `mip0` | `/proc/interrupts` on a Linux Pi 5, which names each GIC line 32 above its SPI: RP1's Ethernet, USB and GPIO lines should read 160 to 220; the allocator is `R/drivers/irqchip/irq-bcm2712-mip.c:73-77` |
| Inbound and outbound window values | The twelve words of section 4.3 are computed, not read | `devmem` on `0x100012402c` to `0x10001240c0` and `0x100012400c` to `0x100012408c`, read-only, on a Linux Pi 5 |
| RP1 on the PCI bus | Bus and device numbers, BAR sizes, MSI-X table location, negotiated width and speed | `sudo lspci -vv` and `dmesg` on a Linux Pi 5: the host driver prints "link up, <speed> x<width>" (`pcie-brcmstb.c:1849-1851`) |
| RP1's firmware | Where it comes from and what it has configured when the kernel gets control | none in the sources; `lspci` is the nearest: a BAR1 longer than 0x10000 is what the driver requires |
| The link at hand-off | Whether the boot firmware leaves the link up, and what a reset of the bridge does to RP1 | read `0x10_00124068` from the loader before any driver runs |
| The root-port flow | That `brcm_pcie_add_bus` starts the link only because a bridge appears at `00:00.0` before the link is up | trace the enumeration on a Linux Pi 5, or read the header at `0x10_00120000` with the link down, from the loader |
| SDHCI capabilities | Base clock, voltage and UHS support, version, and which DMA mode Linux uses on this slot | read `0x10_00fff040` and the version register from the loader; `dmesg` on a Linux Pi 5 for the DMA mode |
| Card detect | That `gpiod_to_irq` fails on the AON GPIO block | no card-detect line for `mmc0` in `/proc/interrupts` on a Linux Pi 5 |
| Which driver behaviour the hardware needs | The Raspberry Pi clock callback and command-queue write, or the mainline set | run mainline v7.3 on a Pi 5: the SD slot works there with less code |
| The GIC as left by the firmware | Which SPIs are enabled and how they are configured at hand-off | dump `GICD_ISENABLER` and `GICD_ICFGR` from the loader |
| The device tree at run time | The static DTB has a 640 MiB `memory@0` "Will be filled by the bootloader" (`bcm2712-rpi-5-b.dts:17-20`) and boot arguments for a Linux kernel (DTB:2827); what the firmware passes is Q4 | dump the DTB from the running loader and compare with the static one |
| Overlays | Whether the firmware's configuration enables other nodes at boot, `pcie1` for instance | the serial log of the first boot, and Q30 |
