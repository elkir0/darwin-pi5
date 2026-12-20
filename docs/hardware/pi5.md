# Raspberry Pi 5 hardware

The Pi 5 uses a **BCM2712** SoC: 4× Cortex-A76 (ARMv8.2-A, 2.4 GHz), 4/8/16 GB LPDDR4X,
a GIC-400 (GICv2) interrupt controller, and an **RP1** southbridge for USB, Ethernet and the
40-pin header. The debug UART, HDMI, microSD and Wi-Fi/Bluetooth are on BCM2712.

## Address map

In the tree that built the firmware's device tree (`c9052a63`), a child of `soc@107c000000`
at offset X is at CPU `0x10_00000000 + X`: the `ranges` of that node is
`<0x00 0x10 0x00 0x80000000>`. The `rpi-6.6.y` sources write the same addresses out in full.

| Block | Physical address | Notes |
|---|---|---|
| RAM | `0x0` … (from firmware FDT) | parse `/memory` |
| `soc` base | `0x10_7c000000` | `arm-io/ranges` parent base; the `soc` node spans `0x10_00000000` to `0x10_80000000` |
| **Debug UART (UART10 / `_uart0`)** | **`0x10_7d001000`** | PL011, 0x200, IRQ SPI 121 in the trees; SPI 120 on the board of the bench (`docs/facts.md`, the bench unit) |
| **GIC-400 GICD** | **`0x10_7fff9000`** | 0x1000 |
| **GIC-400 GICC** | **`0x10_7fffa000`** | 0x2000 |
| GIC-400 GICH | `0x10_7fffc000` | 0x2000 |
| GIC-400 GICV | `0x10_7fffe000` | 0x2000 |
| ARM generic timer | `CNTFRQ_EL0`, `CNTV_*` | GIC **INTID 27** (DT PPI 11), virtual timer |
| **SDHCI `sdio1` (microSD)** | **`0x10_00fff000`** | 0x260 host, IRQ SPI 273 (GIC INTID 305, level); second region `cfg` at `0x10_00fff400` (0x200); fixed clock 200 MHz; Linux driver `sdhci-brcmstb.c` |
| Wi-Fi `sdio2` | `0x10_01100000` | SDHCI, IRQ SPI 274 |
| GPIO `gio` | `0x10_7d508500`, 0x40 bytes | bank 0: DATA `+0x04`, IODIR `+0x08` (1 = input); line 20 is the power button, active low, line 28 the Wi-Fi's WL_REG_ON; parent interrupt on GIC SPI 244 |
| Bluetooth `uarta` | `0x10_7d50c000` | `brcm,bcm7271-uart`, IRQ SPI 276 |
| Firmware mailbox | `0x10_7c013880` | property tags / framebuffer |
| **GPU (VideoCore VII, V3D 7.1)** | **`hub` `0x10_02000000`** (0x4000), `core0` `0x10_02008000` (0x6000), `sms` `0x10_02030800` (0x700) | `gpu@1002000000`, `brcm,2712-v3d`; IRQs SPI 250 and 249, level; power domain and reset in the PM block `0x10_7d200000`; clock from the firmware (`firmware_clocks` 5, over the mailbox), so nothing is known of it without `start4.elf` (Q56); read on the board before a driver trusts it (`docs/research/2026-12-06-gpu-through-mesa.md`) |
| IOMMU | `0x10_00000510` | 0x80; `brcm,bcm2712-iommu`; aperture of 4 GiB (Q58) |
| HDMI0 | `0x10_7c701400` | first of nine `hdmi@7ef00700` ranges; firmware framebuffer is simpler |
| HDMI1 | `0x10_7c706400` | first of nine `hdmi@7ef05700` ranges |
| Bootloader framebuffer | the end of the first RAM bank: `0x3f400000` over the network at 32 bpp, `0x3f800000` from the card and over the network at 16 bpp | 1920×1080; set by the EEPROM bootloader, which alone runs (no `start4.elf`), and live on HDMI after the handoff (2026-12-06); in no node of the device tree, stated in the log of the bootloader (`/chosen/log`), which the loader reads for `boot_args.Video` (`docs/facts.md`, "The framebuffer the bootloader sets", "The log of the bootloader") |
| **RP1** | `0x1f_00000000` + RP1 offset, 0x410000 wide, once the outbound window is programmed | USB0 `+0x200000`, USB1 `+0x300000`, Ethernet `+0x100000`, GPIO `+0xd0000`, interrupt control `+0x108000`; PCI device `1de4:0001` on `pcie2` |
| SD `cfg` block of `sdio1` | `0x10_00fff400` | 0x200; `SDIO_CFG_CTRL` +0x00, `SD_PIN_SEL` +0x44, `CQ_CAPABILITY` +0x4c, `MAX_50MHZ_MODE` +0x1ac |
| SD card power (`sd_vcc_reg`) | AON GPIO 4 | `regulator-fixed` "vcc-sd", 3.3 V, active high |
| SD IO voltage (`sd_io_1v8_reg`) | AON GPIO 3 | `regulator-gpio` "vdd-sd-io": high is 1.8 V, low is 3.3 V, settling 5000 us |
| SD card detect | AON GPIO 5 ("SD_CDET_N") | `cd-gpios`, active low; the GPIO block is not an interrupt controller |
| Always-on GPIO (`gio_aon`) | `0x10_7d517c00` | 0x40; banks of 17 and 6 lines; `brcm,gpio-direct` |
| SD pin control | `0x10_7d504100`, `0x10_7d510700` | pull-ups on `emmc_cmd`, `emmc_dat0` to `emmc_dat3`, `aon_gpio5` |
| PCIe root complex 2 (`pcie2`, to RP1) | `0x10_00120000` | 0x9310; 4 lanes, generation 2; SPI 233 and 234; INTA to INTD on SPI 229 to 232 |
| PCIe root complex 1 (`pcie1`) | `0x10_00110000` | 0x9310; **1 lane, generation 2**; SPI 223 and 224, INTA to INTD on SPI 219 to 222; resets `rescal` and SW_INIT line **43**; `msi-parent = <&mip1>`; disabled in the firmware's device tree (`dtparam=pciex1` or a HAT+ enables it) — this is the FFC connector an NVMe disk plugs into |
| PCIe root complex 0 (`pcie0`) | `0x10_00100000` | 0x9310; disabled in the firmware's device tree |
| PCIe RESCAL reset | `0x10_00119500` | 0x10; START +0x00 bit 0, STATUS +0x08 bit 0 |
| SW_INIT reset controller | `0x10_01504318` | 0x30; banks of 0x18 bytes; line 44 (the PCIe 2 bridge) is bank 1 bit 12 |
| MSI-X block (`mip0`) | `0x10_00130000` | 0xc0; raises GIC SPIs 128 to 191, edge-triggered; MSI address `0xff_fffff000` |
| PCIe 2 windows | outbound CPU `0x1f_00000000` to PCIe `0x0`; inbound PCIe `0x10_00000000` to CPU `0x0` (64 GiB), PCIe `0x0` to CPU `0x1f_00000000` (4 MiB), PCIe `0xff_fffff000` to CPU `0x10_00130000` (4 KiB) | from `ranges` and `dma-ranges` |
| PCIe 1 windows | outbound PCIe `0x0` to CPU `0x1b_00000000` (0xffff_fffc bytes, ~4 GiB) and PCIe `0x4_00000000` to CPU `0x18_00000000` (12 GiB); inbound PCIe `0x10_00000000` to CPU `0x0` (**64 GiB**: a bus master addresses RAM at cpu-phys + `0x10_00000000`) and PCIe `0xff_fffff000` to CPU `0x10_00131000` (4 KiB, MIP1) | from `ranges` and `dma-ranges` (`bcm2712.dtsi:576-586`); the inbound window is what `dtv_nvme_pci.c` programs for an NVMe disk |

!!! note "RP1 is not needed for the first boot"
    The **debug UART, HDMI, microSD, Wi-Fi and Bluetooth are on BCM2712**. The **USB-A ports,
    Ethernet and 40-pin header are on RP1**, behind PCIe. The serial/HDMI/SD milestones do not
    need an RP1 driver. A USB keyboard or Ethernet does; that is M6 work.

## Serial console

The Pi 5 primary debug UART is **UART10**, a PL011 at `0x107d001000`, exposed on the **3-pin
JST-SH connector** between the microHDMI ports. It is **3.3 V only**.

| Pin | Signal | Adapter |
|---|---|---|
| 1 | RX / SC (into the Pi) | adapter **TX** |
| 2 | GND | adapter **GND** |
| 3 | TX / SD (out of the Pi) | adapter **RX** |

- **Do not connect VCC/3.3 V/5 V.**
- **115200 baud, 8 data bits, 1 stop bit, no parity, no flow control.**
- `picocom -b 115200 /dev/ttyACM0` or `minicom -b 115200 -D /dev/ttyACM0`.
- The debug connector has **no RTS/CTS**, so high-speed transfers must use a protocol with
  per-block acknowledgement (XMODEM/YMODEM), not hardware flow control.

### UART clock and maximum baud

The BCM2712 DTS gives the debug UART a **9.216 MHz** reference clock (`clk_uart`). The DTS does
not give the ARM generic timer frequency, so the loader must read `CNTFRQ_EL0`. The PL011
uses 16× oversampling, so:

```text
max baud = 9_216_000 / 16 = 576_000
```

| Baud | Divisor (`IBRD`/`FBRD`) | Note |
|---|---|---|
| 115200 | 5 / 0 | firmware default |
| 230400 | 2 / 32 | |
| 460800 | 1 / 16 | good practical target |
| 576000 | 1 / 0 | hardware maximum |

There is no 921600 or 3 Mbaud mode on this UART. The loader must program `IBRD`/`FBRD` before
using a higher rate; the M1 loader leaves the firmware's 115200 in place.

To see firmware logs:

```sh
sudo rpi-eeprom-config --edit     # add BOOT_UART=1
```

`config.txt` sets `uart_2ndstage=1`.

The 40-pin header UART (`UART0`, GPIO 14/15) is on **RP1** and is not the debug UART. Do not use
it for the bare-metal loader.

## Boot configuration

The Pi 5 firmware lives in the SPI EEPROM and loads `kernel_2712.img` (or `kernel8.img`) from the
FAT boot partition. It passes the firmware DTB address in `x0` and enters at EL2 via TF-A.

`config.txt`:

```ini
kernel=loader8.img
kernel_address=0x200000
uart_2ndstage=1
framebuffer_width=1920
framebuffer_height=1080
framebuffer_depth=32
```

`kernel_address=0x200000` is the documented 64-bit load address. If the loader starts at
`0x80000` instead, the Pi 5 EEPROM is old (pre-2023-10-30 firmware used that address): update the
EEPROM rather than changing the loader. The loader prints a clear error if its runtime address
does not match `LOAD_ADDR`. The QEMU `raspi4b` target intentionally uses `0x80000`.

`arm_64bit=1` is unnecessary on the Pi 5: the firmware supports only 64-bit kernels and ignores
the flag.

## Troubleshooting

| Symptom | Check |
|---|---|
| Nothing on the UART | adapter is 3.3 V; TX/RX crossed; GND connected; 115200 8N1 |
| Nothing at all | `kernel=loader8.img`, `kernel_address=0x200000`, file on the FAT partition |
| Firmware log missing | `BOOT_UART=1` in the EEPROM config, `uart_2ndstage=1` in `config.txt` |
| Garbage characters | baud rate or adapter voltage |
| Pi boots Linux instead | `kernel=` filename or the boot partition was not updated |

## Sources

- BCM2712 device tree (`uart0`, `gic-400`, `sdio1`, `sdio2`, `uarta`, HDMI, mailbox):
  <https://github.com/raspberrypi/linux/blob/rpi-6.6.y/arch/arm64/boot/dts/broadcom/bcm2712.dtsi>
- Raspberry Pi 5 board tree (`uart10` alias, Wi-Fi on `sdio2`, BT on `uarta`):
  <https://github.com/raspberrypi/linux/blob/rpi-6.6.y/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts>
- RP1 I/O controller: <https://www.raspberrypi.com/documentation/computers/io-controllers/rp1.html>
- The same two trees at the commit that built the firmware's device tree (`c9052a63`, `rpi-6.18.y`): <https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712.dtsi> and <https://github.com/raspberrypi/linux/blob/c9052a63bb0e133439573d6eb78cfa98c36f19bf/arch/arm64/boot/dts/broadcom/bcm2712-rpi-5-b.dts>;
- The microSD slot, PCIe and RP1, register by register: [the research note of 2026-12-06](../research/2026-12-06-pi5-storage-pcie-rp1.md)
- UART configuration and the Pi 5 debug connector:
  <https://www.raspberrypi.com/documentation/computers/configuration.html#configure-uarts>
- 3-pin debug connector specification:
  <https://pip.raspberrypi.com/documents/RP-008189-DS-debug-connector-specification.pdf>
- `config.txt` boot options:
  <https://www.raspberrypi.com/documentation/computers/config_txt.html>
- Revision codes: <https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#raspberry-pi-revision-codes>
- 16K `kernel_2712.img`: <https://www.raspberrypi.com/documentation/computers/config_txt.html#kernel>
- Kernel load address: <https://www.raspberrypi.com/documentation/computers/legacy_config_txt.html#kernel-address>
