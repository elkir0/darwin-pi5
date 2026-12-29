/*
 * The CYW43455 Wi-Fi chip of the Raspberry Pi 5, on BCM2712's SDIO2 host, in darwin-pi5.
 *
 * This core enumerates the SDIO card, identifies the chip over its backplane, downloads its
 * firmware, NVRAM and CLM blob, and scans the 2.4 and 5 GHz bands, passively, every 30 s at
 * most while it is in no network; the results are kept in a table.  On request it joins a
 * WPA2-PSK network of that table: the handshakes are dtv_wpa2.c's, the keys go to the
 * firmware, which encrypts, and data frames pass only while they are set.  A WPA3 network (SAE) is
 * joined when the firmware has SAE and a supplicant of its own: it is given the password, and does
 * all of it, the keys and the protection of management frames included.  When macOS drives the
 * station (managed), the core does what it is asked and nothing by itself.  It is given the
 * 32-byte PMK of a WPA2 network and the password of a WPA3 one, keeps them no longer than the
 * network, and logs neither them nor a network's name.  Under that are the
 * SDPCM layer (headers, sequence numbers, credits, glomming), the CDC layer (the ioctl and iovar
 * exchanges) and the firmware's events, all tested over the fake device of
 * tests/cyw43455_host.c.
 *
 * It knows nothing of the kernel it runs in: every register access, delay, timestamp, blob
 * lookup, board fact and log line goes through struct dtv_cyw43455_ops, given by its caller,
 * so the same file is built in the kext and on the host against the fake.  It allocates
 * nothing of its own (the caller owns the buffers it names), has no floating point, no
 * recursion and no VLA, and keeps its state in a struct the caller owns.  Every wait is
 * bounded twice, by the clock and by a count of polls, should the clock not move.  All data
 * moves by programmed I/O through the host's buffer port: no memory of the core is read or
 * written by a bus master, so there is no DMA and no cache operation to do.
 *
 * Sources, cited by section below:
 *   M/   Project Malum, commit 95b707d, malum-kext/, MIT: the plain driver (wifi_bcm43455.cpp,
 *        sdio_bcm2712.cpp) and Pectin's port (cyw43455_backplane.hpp, cyw43455_control.hpp,
 *        cyw43455_firmware.cpp, cyw43455_link.cpp, cyw43455_nvram.hpp, cyw43455_scan.hpp,
 *        cyw43455_station.hpp, wifi_sdio_bcm2712.cpp, wifi_sdio_protocol.hpp,
 *        wifi_sdio_dat1.cpp; each "Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by
 *        Cosmo; used with permission", MIT), tested on the board.  The device logic comes
 *        from there; the way into the kernel (vma2_kpi.hpp, hand-made vtables, the EL2 relay)
 *        does not.
 *   P/   Pectin, github.com/Cosmo/pectin, commit 8faf196, drivers/wifi/, MIT: what macOS needs
 *        of the station (cyw43455_scan.hpp, cyw43455_link.cpp, wifi_native_boot.cpp): a scan of
 *        chosen channels, the whole record of a network, the radio, the country, the address, the
 *        level and the rate of the link.  And, read at 76cb1c7: a frame to send in one transfer,
 *        networks that hide their names, the card started again when its firmware halts.
 *   L/   Linux raspberrypi/linux rpi-6.18.y, GPL-2.0, read for how the hardware behaves and
 *        never copied: drivers/net/wireless/broadcom/brcm80211/brcmfmac/ (bcmsdh.c, chip.c,
 *        common.c, fweh.h, fwil_types.h, sdio.c), drivers/mmc/host/sdhci-brcmstb.c,
 *        include/linux/mmc/sdio.h.  And cfg80211.c, feature.c and brcmu_wifi.h of the same driver,
 *        for the names, the layouts and the values of what it calls « SAE offload »: those marked
 *        L/ (memory) were written down from memory, with no copy at hand, and no board said yet
 *        that they are right.
 *   FW/  The strings of the firmware 7.45.234 that the bench loads (its image, read as bytes).
 *   DTS  bcm2712.dtsi, bcm2712-ds.dtsi, bcm2712-rpi-5-b.dts of the same tree
 *        (third_party/refs/linux-rpi-f8b81668).
 *   SD/  SD Host Controller Simplified Specification 3.00 and the SDIO specification's
 *        commands and Card Common Control Registers (as L/include/linux/mmc/sdio.h lists
 *        them).
 */

#ifndef DTV_CYW43455_H
#define DTV_CYW43455_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dtv_wpa2.h" /* the WPA2-PSK supplicant, for the station's handshake */

#if defined(__cplusplus)
extern "C" {
#endif

/* clang-format off */
/*
 * Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h).
 */
#define DTV_CYW43455_OK 0
#define DTV_CYW43455_EIO (-5)	     /* the device answered what it should not have */
#define DTV_CYW43455_ENXIO (-6)	     /* no card answers */
#define DTV_CYW43455_ENOMEM (-12)    /* an allocation of the caller failed */
#define DTV_CYW43455_EBUSY (-16)     /* a frame had to wait for a credit, or was refused */
#define DTV_CYW43455_ENODEV (-19)    /* not a Pi 5, or no CYW43455 there */
#define DTV_CYW43455_EINVAL (-22)    /* an argument of the caller */
#define DTV_CYW43455_ETIMEDOUT (-60) /* the card, the chip or the firmware did not answer */
#define DTV_CYW43455_ENODATA (-96)   /* the payload carries no firmware: the driver stops cleanly */

/* ---- The board ------------------------------------------------------------------------------
 * DTS bcm2712.dtsi: sdio2: mmc@1100000, reg = <0x01100000 0x260>, <0x01100400 0x200>,
 * reg-names "host", "cfg"; interrupts = <GIC_SPI 274 IRQ_TYPE_LEVEL_HIGH>; pinctrl@7d504100
 * reg = <0x7d504100 0x30>; gpio@7d508500 reg = <0x7d508500 0x40>, brcm,gpio-bank-widths
 * <32 22>.  bcm2712-rpi-5-b.dts: wl-on-reg, gpio = <&gio 28 GPIO_ACTIVE_HIGH>, startup-delay-us
 * <150000>.  The CPU sees the SoC's peripherals at 0x10_00000000 (docs/hardware/pi5.md). */
#define DTV_CYW_HOST_PA 0x1001100000ull
#define DTV_CYW_HOST_SIZE 0x260u
#define DTV_CYW_CFG_PA 0x1001100400ull
#define DTV_CYW_CFG_SIZE 0x200u
#define DTV_CYW_PINCTRL_PA 0x107d504100ull
#define DTV_CYW_PINCTRL_SIZE 0x30u
#define DTV_CYW_GPIO_PA 0x107d508500ull
#define DTV_CYW_GPIO_SIZE 0x40u
#define DTV_CYW_DAT1_SPI 274u
#define DTV_CYW_WL_REG_ON 28u
#define DTV_CYW_WL_ON_DELAY_US 150000u
#define DTV_CYW_SDIO_CLOCK_HZ 200000000u /* DTS: clk_emmc2, the "sw_sdio" clock of sdio2 */

/* ---- The SDHCI host (SD/§2.2; the offsets M/wifi_sdio_bcm2712.cpp uses) --------------------- */
#define DTV_CYW_SDHCI_BLKSIZE 0x04u	   /* 16-bit: block size 11:0, block count 15:0 */
#define DTV_CYW_SDHCI_ARGUMENT 0x08u
#define DTV_CYW_SDHCI_XFER 0x0cu	   /* 16-bit: command index 13:8, type 4:0, data 5 */
#define DTV_CYW_SDHCI_RESP0 0x10u
#define DTV_CYW_SDHCI_DATA 0x20u	   /* the buffer data port, 32-bit */
#define DTV_CYW_SDHCI_PSTATE 0x24u
#define DTV_CYW_SDHCI_HOSTCTL1 0x28u	   /* 8-bit */
#define DTV_CYW_SDHCI_CLOCK 0x2cu	   /* 16-bit */
#define DTV_CYW_SDHCI_INTSTAT 0x30u	   /* RW1C */
#define DTV_CYW_SDHCI_INTSTATEN 0x34u
#define DTV_CYW_SDHCI_INTSIGEN 0x38u
#define DTV_CYW_SDHCI_HOSTCTL2 0x3eu	   /* 16-bit: bits 2:0 the timing, bit 3 the 1.8 V signalling */
#define DTV_CYW_SDHCI_CAPS 0x40u	   /* 64-bit: the low word carries the clock and the widths */
#define DTV_CYW_SDHCI_CAPS1 0x44u	   /* the high word of the capabilities: bit 2 is DDR50 (SD/§2.2.1) */
/* The Software Reset Register (SD/§2.2.21) is the high byte of the 32-bit word at 0x2c; a bit
 * clears as its reset ends.  The command and the data circuits are reset after a failed command
 * or transfer (M/wifi_sdio_bcm2712.cpp reset_lines). */
#define DTV_CYW_SDHCI_RESET_ALL (1u << 0)
#define DTV_CYW_SDHCI_RESET_CMD (1u << 1)
#define DTV_CYW_SDHCI_RESET_DAT (1u << 2)
/* The configuration block is the host's second register region (DTS: 0x01100400, "cfg"), mapped
 * apart: its offsets are from that region (M/wifi_sdio_bcm2712.cpp kCfgCtrl and the like are from
 * the host's base: 0x400, 0x444, 0x44c). */
#define DTV_CYW_SDHCI_CFG_CTRL 0x00u	    /* BCM2712 SDIO_CFG_CTRL (L/sdhci-brcmstb.c) */
#define DTV_CYW_SDHCI_CFG_PIN_SELECT 0x44u     /* BCM2712 SDIO_CFG_SD_PIN_SEL, bits 1:0 */
#define DTV_CYW_SDHCI_CFG_CQ_CAPABILITY 0x4cu /* BCM2712 SDIO_CFG_CQ_CAPABILITY */
#define DTV_CYW_SDHCI_CFG_SDCD_TEST_EN (1u << 31) /* force the card present */
#define DTV_CYW_SDHCI_CFG_SDCD_TEST_LEV (1u << 30)
#define DTV_CYW_SDHCI_CFG_PIN_SELECT_SD 2u	 /* L: SDIO_CFG_SD_PIN_SEL_SD = BIT(1) */

#define DTV_CYW_SDHCI_CMD_INHIBIT (1u << 0)
#define DTV_CYW_SDHCI_DATA_INHIBIT (1u << 1)
#define DTV_CYW_SDHCI_INT_CMD_DONE (1u << 0)
#define DTV_CYW_SDHCI_INT_TRANSFER_DONE (1u << 1)
#define DTV_CYW_SDHCI_INT_BUF_WRITE_READY (1u << 4) /* SD/§2.2.14: Buffer Write Ready */
#define DTV_CYW_SDHCI_INT_BUF_READ_READY (1u << 5) /* SD/§2.2.14: Buffer Read Ready */
#define DTV_CYW_SDHCI_INT_CARD_INT (1u << 8)
#define DTV_CYW_SDHCI_INT_ERRORS (0xffff8000u) /* SD/§2.2.14: the error bits, 15 and 23:16 */

/* The command types of the transfer register (SD/§2.2.6): 48 bits with CRC and index checks,
 * and the busy end for CMD7; CMD5's R4 has no CRC nor index (M/wifi_sdio_bcm2712.cpp). */
#define DTV_CYW_XFER_R48 (2u | (1u << 3) | (1u << 4))
#define DTV_CYW_XFER_R48_BUSY (DTV_CYW_XFER_R48 | 1u)
#define DTV_CYW_XFER_R4 2u
#define DTV_CYW_XFER_DATA_PRESENT (1u << 5)

/* ---- The card: SDIO commands, R5 status and the Card Common Control Registers (SD/) --------- */
#define DTV_CYW_CMD52_ARG_WRITE (1u << 31)
#define DTV_CYW_CMD52_ARG_RAW (1u << 27)
#define DTV_CYW_CMD53_ARG_WRITE (1u << 31)
#define DTV_CYW_CMD53_ARG_BLOCK_MODE (1u << 27)
#define DTV_CYW_CMD53_ARG_INCREMENT (1u << 26)
#define DTV_CYW_CMD53_ARG_COUNT(n) ((uint32_t)(n) & 0x1ffu)
#define DTV_CYW_R5_ERRORS 0xcb00u	/* L/sdio.h: R5_STATUS, the error bits of the R5 response */
#define DTV_CYW_CCCR_CCCR 0x00u
#define DTV_CYW_CCCR_IO_ENABLE 0x02u
#define DTV_CYW_CCCR_IO_READY 0x03u
#define DTV_CYW_CCCR_INT_ENABLE 0x04u
#define DTV_CYW_CCCR_INT_PENDING 0x05u
#define DTV_CYW_CCCR_BUS_INTERFACE 0x07u
#define DTV_CYW_CCCR_CIS_POINTER 0x09u	 /* three bytes: the common CIS pointer */
#define DTV_CYW_CCCR_BLOCK_SIZE(f) (0x10u + 0x100u * (uint32_t)(f))
#define DTV_CYW_CCCR_BUS_SPEED 0x13u
#define DTV_CYW_CCCR_BUS_SPEED_SELECT 0x0eu /* bits 3:1: the bus speed mode (SD/§4.6.2) */
#define DTV_CYW_CCCR_UHS 0x14u		   /* the UHS-I support: bit 2 is DDR50 (SD/§4.6.2) */
#define DTV_CYW_CCCR_UHS_DDR50 (1u << 2)
#define DTV_CYW_BUS_WIDTH_4BIT 0x02u
#define DTV_CYW_BUS_SPEED_HIGH 0x02u /* L/sdio.h: SDIO_SPEED_EHS, SDR25 in bits 3:1 */
/*
 * A speed mode of the link, as the card and the host both take it: 1 is high speed (SDR25),
 * 4 is DDR50.  The card has it in bits 3:1 of CCCR 0x13 (L/sdio.h: SDIO_SPEED_EHS and
 * SDIO_SPEED_DDR50), the host in bits 2:0 of HOSTCTL2 (SD/§2.2.22), with the same numbers.
 */
#define DTV_CYW_MODE_HIGH 1u
#define DTV_CYW_MODE_DDR50 4u
#define DTV_CYW_HOSTCTL2_TIMING 0x07u	 /* bits 2:0: the host's speed mode */
#define DTV_CYW_HOSTCTL2_1V8 (1u << 3)	 /* 1.8 V signalling enable */
#define DTV_CYW_HOSTCTL2_PRESET (1u << 15) /* the presets of the host: not used */
/* The bits host_timing() owns in HOSTCTL2: the speed mode, the 1.8 V signalling, and the
 * preset bit, cleared: the clock is set by hand. */
#define DTV_CYW_HOSTCTL2_OURS 0x800fu
#define DTV_CYW_CCCR_IEN_FUNC0 0x01u /* L/brcmfmac_sdio.h: SDIO_CCCR_IEN_FUNC0 */
#define DTV_CYW_CCCR_IEN_FUNC1 0x02u
#define DTV_CYW_CCCR_IEN_FUNC2 0x04u
#define DTV_CYW_CCCR_INT_FUNC1 0x02u /* the bits of CCCR INTx: the functions' pending bits */
#define DTV_CYW_CCCR_INT_FUNC2 0x04u

/* ---- The SDIO card interrupt: DAT1 ---------------------------------------------------------
 * The card asserts DAT1 while CCCR IENx has the master and function bits set and INTx names
 * a function; the host reports it as the Card Interrupt status bit, and the GIC line SPI 274
 * carries it (DTS sdio2 interrupts).  M/wifi_sdio_dat1.cpp: enable IENx | 7, mask the line at
 * the host, drain, then re-arm. */
#define DTV_CYW_SDHCI_HOSTCTL1_DTW (1u << 1) /* data bus width 4 (SD/§2.2.6) */
#define DTV_CYW_SDHCI_HOSTCTL1_HSE (1u << 2) /* high speed enable */

/* ---- Function 1's Silicon Backplane (M/wifi_bcm43455.cpp kSb*, L/brcmfmac_sdio.h) ----------- */
#define DTV_CYW_SB_WATERMARK 0x10008u	/* the F2 watermark, in units of 4 bytes */
#define DTV_CYW_SB_DEVICE_CTL 0x10009u
#define DTV_CYW_SB_ADDR_LOW 0x1000au	/* the address window: low, mid, high bytes */
#define DTV_CYW_SB_ADDR_MID 0x1000bu
#define DTV_CYW_SB_ADDR_HIGH 0x1000cu
#define DTV_CYW_SB_FRAME_CTRL 0x1000du
#define DTV_CYW_SB_CHIP_CLK_CSR 0x1000eu
#define DTV_CYW_SB_SDIO_PULLUP 0x1000fu
#define DTV_CYW_SB_MESBUSY_CTRL 0x1001du
#define DTV_CYW_SB_CLOCK_ALP_AVAIL 0x40u	/* the chip clock status bits */
#define DTV_CYW_SB_CLOCK_HT_AVAIL 0x80u
#define DTV_CYW_SB_CLOCK_HT_REQ 0x10u
#define DTV_CYW_SB_CLOCK_FORCE_HT 0x02u
#define DTV_CYW_SB_CLOCK_FORCE_HW_CLKREQ_OFF 0x20u
#define DTV_CYW_SB_CLOCK_ALP_REQ 0x08u
#define DTV_CYW_SB_CLOCK_FORCE_ALP 0x01u
#define DTV_CYW_SB_WINDOW_MASK 0xffff8000u /* the window: 32 KiB, addressed in three bytes */
#define DTV_CYW_SB_WINDOW_OFFSET_MASK 0x07fffu
#define DTV_CYW_SB_ACCESS_32BIT 0x8000u	 /* with bit 15 set, the access is 32-bit */
#define DTV_CYW_SB_F2_WATERMARK_43455 0x60u /* L/brcmfmac_sdio.c: CY_43455_F2_WATERMARK */
#define DTV_CYW_SB_MESBUSY_43455 (0x50u | 0x80u) /* L: CY_43455_MESBUSYCTRL */
#define DTV_CYW_SB_DEVCTL_F2_WATERMARK_ENABLE 0x10u /* L: SBSDIO_DEVCTL_F2WM_ENAB */
#define DTV_CYW_SB_FRAMECTRL_RF_TERM (1u << 0)	/* read frame terminate */
#define DTV_CYW_SB_FRAMECTRL_WF_TERM (1u << 1)	/* write frame terminate */

/* ---- The chip's backplane: the cores (M/cyw43455_backplane.hpp, L/chip.c) ------------------- */
#define DTV_CYW_BP_ENUM_BASE 0x18000000u /* the enumeration space starts here */
#define DTV_CYW_BP_ENUM_LIMIT 0x19000000u
#define DTV_CYW_BP_CHIP_ID 0x00u	 /* chipcommon + 0: the chip id, 15:0, revision 23:16 */
#define DTV_CYW_BP_CHIP_REV_SHIFT 16
#define DTV_CYW_BP_CHIP_REV_MASK 0xfu
#define DTV_CYW_BP_EROM_POINTER 0xfcu	 /* chipcommon + 0xfc: where the EROM is */
#define DTV_CYW_BP_EROM_WORDS_MAX 1024u /* a bound of ours, as M/ does */
#define DTV_CYW_BP_EROM_END 0x0fu	 /* L/chip.c: DMP_DESC_EOT */
#define DTV_CYW_BP_EROM_COMPONENT 0x01u
#define DTV_CYW_BP_EROM_MASTER_PORT 0x03u
#define DTV_CYW_BP_EROM_ADDRESS 0x05u
#define DTV_CYW_BP_EROM_ADDRESS_64BIT 0x08u /* L: DMP_DESC_ADDRSIZE_GT32 */
#define DTV_CYW_BP_EROM_EMPTY 0x00u
#define DTV_CYW_BP_CORE_ARM_CR4 0x83eu	 /* L/chip.c: BCMA_CORE_ARM_CR4 */
#define DTV_CYW_BP_CORE_SDIO_DEV 0x829u /* L: BCMA_CORE_SDIO_DEV */
#define DTV_CYW_BP_CORE_D11 0x812u	 /* L: BCMA_CORE_80211 */
#define DTV_CYW_BP_CORE_CHIPCOMMON 0x800u /* L: BCMA_CORE_CHIPCOMMON */
#define DTV_CYW_BP_IOCTL 0x408u		 /* the wrapper's ioctl register */
#define DTV_CYW_BP_IOCTL_CLK (1u << 0)
#define DTV_CYW_BP_IOCTL_FGC (1u << 1)
#define DTV_CYW_BP_IOCTL_CPU_HALT (1u << 5)
#define DTV_CYW_BP_RESET_CONTROL 0x800u /* the wrapper's reset control */
#define DTV_CYW_BP_RESET_BIT (1u << 0)
#define DTV_CYW_BP_D11_PHY_RESET (1u << 3)
#define DTV_CYW_BP_D11_PHY_CLOCK (1u << 2)
#define DTV_CYW_BP_CR4_CAP 0x04u	 /* the CR4's capability register: the TCM banks */
#define DTV_CYW_BP_CR4_BANK_INDEX 0x40u
#define DTV_CYW_BP_CR4_BANK_INFO 0x44u
#define DTV_CYW_BP_TCM_BASE 0x198000u /* L/chip.c: brcmf_chip_tcm_rambase, the 4345 family */
#define DTV_CYW_BP_TCM_LIMIT 0x400000u /* a bound of ours: no 43455 has more TCM than this */
#define DTV_CYW_BP_CHIP_4345 0x4345u
#define DTV_CYW_BP_CHIP_43454 0x43454u

/* ---- The SDIO device core (L/brcmfmac_sdio.h struct sdpcmd_regs; M/wifi_bcm43455.cpp) ------- */
#define DTV_CYW_SDREG_INT_STATUS 0x20u
#define DTV_CYW_SDREG_HOST_INT_MASK 0x24u
#define DTV_CYW_SDREG_TO_SB_MAILBOX 0x40u
#define DTV_CYW_SDREG_TO_HOST_MAILBOX 0x44u
#define DTV_CYW_SDREG_TO_SB_DATA 0x48u
#define DTV_CYW_SDREG_TO_HOST_DATA 0x4cu
#define DTV_CYW_SDREG_INT_SB_SW0 (1u << 0) /* the mailboxes: to SB, then to host */
#define DTV_CYW_SDREG_INT_HOST_SW0 (1u << 4) /* flow control state */
#define DTV_CYW_SDREG_INT_HOST_SW1 (1u << 5) /* flow control changed */
#define DTV_CYW_SDREG_INT_HOST_SW2 (1u << 6) /* a frame waits */
#define DTV_CYW_SDREG_INT_HOST_SW3 (1u << 7) /* a miscellaneous interrupt */
#define DTV_CYW_SDREG_INT_HOST_MASK (0xf0u | (1u << 29)) /* M/cyw43455_firmware.cpp: 0xf0 | FWHALT */
#define DTV_CYW_SDREG_INT_CHIP_ACTIVE (1u << 29)
#define DTV_CYW_SDREG_MAILBOX_ACK (1u << 1) /* to SB: the host acknowledges the data */
#define DTV_CYW_SDREG_MAILBOX_FWHALT 0x10u /* the data the firmware leaves in the mailbox */
#define DTV_CYW_SDREG_MAILBOX_DEVREADY 0x02u
#define DTV_CYW_SDREG_MAILBOX_FWREADY 0x08u
#define DTV_CYW_SDREG_MAILBOX_VERSION_SHIFT 16
#define DTV_CYW_SDREG_MAILBOX_VERSION_MASK 0xffu
#define DTV_CYW_SDPCM_VERSION 4u	  /* M/cyw43455_firmware.cpp: SDPCM protocol version 4 */
#define DTV_CYW_SDREG_INT_FRAME_IND DTV_CYW_SDREG_INT_HOST_SW2 /* M/cyw43455_link.cpp: 1 << 6 */
#define DTV_CYW_SDREG_INT_MAILBOX_IND DTV_CYW_SDREG_INT_HOST_SW3 /* M: 1 << 7 */

/* ---- The SDPCM layer (M/cyw43455_control.hpp) ------------------------------------------------ */
#define DTV_CYW_SDPCM_HEADER 12u
#define DTV_CYW_SDPCM_FIRST_READ 64u	/* M: kSdpcmFirstRead; L: BRCMF_FIRSTREAD */
#define DTV_CYW_SDPCM_RX_MAX 2048u	/* M: kSdpcmRxMaximum */
#define DTV_CYW_SDPCM_CHANNEL_CONTROL 0u
#define DTV_CYW_SDPCM_CHANNEL_EVENT 1u
#define DTV_CYW_SDPCM_CHANNEL_DATA 2u
#define DTV_CYW_SDPCM_CHANNEL_GLOM 3u
#define DTV_CYW_SDPCM_GLOM_MAX 32768u /* M: kSdpcmGlomMaximum */
#define DTV_CYW_SDPCM_GLOM_FRAMES 64u /* M: kSdpcmGlomFrames */
#define DTV_CYW_SDPCM_GLOM_DESCRIPTOR_MAX 128u /* two bytes per subframe */
#define DTV_CYW_SDPCM_CREDIT_START 4u /* L: brcmfmac starts with tx_max = 4 */

/* ---- The CDC layer: BCDC (M/cyw43455_control.hpp) ------------------------------------------- */
#define DTV_CYW_BCDC_HEADER 16u
#define DTV_CYW_CONTROL_PAYLOAD_MAX 2048u /* M: kControlPayloadMax */
#define DTV_CYW_BCDC_ERROR (1u << 0)	 /* the flags of the response: error, set */
#define DTV_CYW_BCDC_SET (1u << 1)
#define DTV_CYW_BCDC_ID_SHIFT 16
#define DTV_CYW_BCDC_ID_MASK 0xffffu
#define DTV_CYW_BCDC_FLAGS_ERROR_MASK 0xf000u /* M/match_bcdc: any of 15:12 set makes the response invalid */
/* clang-format on */

/* ---- The firmware's ioctls (M/wifi_bcm43455.cpp kWlc*), iovars and events ------------------- */
#define DTV_CYW_WLC_UP 2u /* bring the interface up */
#define DTV_CYW_WLC_GET_RATE 12u /* P/cyw43455_link.cpp read_rate: in units of 500 kb/s */
#define DTV_CYW_WLC_SET_INFRA 20u
#define DTV_CYW_WLC_GET_BSSID 23u
#define DTV_CYW_WLC_SET_SSID 26u
/* Frame retry limits (Project Malum, commit c565e2c, MIT): 15 tries instead of the firmware's
 * default 7 (short) and 6 (long). */
#define DTV_CYW_WLC_GET_SRL 31u
#define DTV_CYW_WLC_SET_SRL 32u
#define DTV_CYW_WLC_GET_LRL 33u
#define DTV_CYW_WLC_SET_LRL 34u
#define DTV_CYW_FRAME_TRIES 15u
/* The firmware's 802.11 power save (L/brcmfmac fwil.h BRCMF_C_GET_PM and BRCMF_C_SET_PM; M/
 * cyw43455_link.cpp tune_radio): 0 is off (PM_OFF), 1 and 2 let the radio sleep between beacons. */
#define DTV_CYW_WLC_GET_PM 85u
#define DTV_CYW_WLC_SET_PM 86u
#define DTV_CYW_WLC_DISASSOC 52u
#define DTV_CYW_WLC_SET_RADIO 11u /* M/cyw43455_link.cpp set_radio_power */
#define DTV_CYW_WLC_GET_RSSI 127u /* P/ read_rssi: 12 bytes, the level in the first four */
#define DTV_CYW_WLC_SET_WSEC 134u
#define DTV_CYW_WLC_GET_PHY_NOISE 135u /* P/ read_noise */
#define DTV_CYW_WLC_SET_WPA_AUTH 165u
#define DTV_CYW_WLC_GET_VAR 262u
#define DTV_CYW_WLC_SET_VAR 263u
#define DTV_CYW_WLC_SET_WSEC_PMK 268u
#define DTV_CYW_WLC_RADIO_ON 0x00010000u  /* M: WL_RADIO_SW_DISABLE mask, state 0 */
#define DTV_CYW_WLC_RADIO_OFF 0x00010001u /* M: the same mask, the radio disabled */

/* The event the firmware sends its scan results in (M/cyw43455_scan.hpp). */
#define DTV_CYW_EVENT_ESCAN_RESULT 69u
#define DTV_CYW_EVENT_STATUS_SUCCESS 0u
#define DTV_CYW_EVENT_STATUS_ABORTED 4u /* M/85ae010 kEventAborted: stopped on purpose, no retry */
#define DTV_CYW_EVENT_STATUS_PARTIAL 8u /* one result of many */
#define DTV_CYW_EVENT_HEADER 72u	/* 14 Ethernet + 10 Broadcom + 48 event message */
#define DTV_CYW_EVENT_MESSAGE 48u	/* struct brcmf_event_msg_be (L/fweh.h) */
#define DTV_CYW_EVENT_ETHERTYPE 0x886cu /* Broadcom ILP */
#define DTV_CYW_EVENT_SUBTYPE_VENDOR 0x8001u

/* ---- The station: the firmware events of the link (M/cyw43455_station.hpp; M/85ae010) ------- */
#define DTV_CYW_EVENT_SET_SSID 0u	/* association done (or failed: status != 0) */
#define DTV_CYW_EVENT_AUTH 3u		/* authentication step (M/85ae010 kAuthEvent) */
#define DTV_CYW_EVENT_DEAUTH 5u		/* the AP deauthenticated us */
#define DTV_CYW_EVENT_DEAUTH_IND 6u	/* deauthentication indication */
#define DTV_CYW_EVENT_ASSOC 7u		/* association step (M/85ae010 kAssocEvent) */
#define DTV_CYW_EVENT_DISASSOC_IND 12u	/* disassociation indication */
#define DTV_CYW_EVENT_LINK 16u		/* the link went up or down (flags bit 0: up) */
#define DTV_CYW_EVENT_PSK_SUP 46u	/* the firmware's own supplicant (absent in 7.45.265) */

/* What the events of an SAE join say.  The statuses are the firmware's (L/fweh.h BRCMF_E_STATUS_*;
 * memory).  When the status of AUTH or ASSOC is « failed », its reason is the status code that the
 * access point answered (IEEE 802.11-2020 Table 9-50). */
#define DTV_CYW_EVENT_STATUS_FAILED 1u
#define DTV_CYW_EVENT_STATUS_TIMEOUT 2u /* the access point did not answer */
#define DTV_CYW_EVENT_STATUS_NO_ACK 5u	/* it does not even acknowledge */
#define DTV_CYW_DOT11_UNSPECIFIED 1u	/* « unspecified failure » */
#define DTV_CYW_DOT11_CHALLENGE 15u	/* « challenge failure »: the SAE confirm does not check */
/* PSK_SUP's status is the state of the firmware's supplicant (L/fweh.h BRCMF_E_STATUS_FWSUP_*,
 * memory; M/wifi_bcm43455.cpp has the 6 too), its reason why it stopped (BRCMF_E_REASON_FWSUP_*). */
#define DTV_CYW_SUP_KEYED 6u	       /* every key is set */
#define DTV_CYW_SUP_TIMEOUT 7u
#define DTV_CYW_SUP_REASON_RSN 7u      /* M3's RSN element is not the beacon's */
#define DTV_CYW_SUP_REASON_DEAUTH 14u  /* the access point ended it */
#define DTV_CYW_SUP_REASON_TIMEOUT 15u /* a message of the handshake did not come */

/* ---- The station: the join request (M/cyw43455_station.hpp pack_station_join, 70 bytes) ----- */
#define DTV_CYW_JOIN_BYTES 70u
#define DTV_CYW_JOIN_SSID_LEN_OFF 0u	/* le32: the SSID's length */
#define DTV_CYW_JOIN_SSID_OFF 4u	/* 32 bytes: the SSID */
#define DTV_CYW_JOIN_SCAN_TYPE_OFF 36u	/* 0xff: the default scan type */
/* Dwell and probe parameters of the search inside the join (Project Malum, commit 85ae010, MIT):
 * stay 150 ms active on the single known channel so a 102 ms beacon is heard even if a probe is
 * lost. */
#define DTV_CYW_JOIN_NPROBES_OFF 40u	    /* le32: probes per channel (3) */
#define DTV_CYW_JOIN_ACTIVE_MS_OFF 44u	    /* le32: active dwell, ms (150) */
#define DTV_CYW_JOIN_PASSIVE_MS_OFF 48u	    /* le32: passive dwell, ms (250) */
#define DTV_CYW_JOIN_HOME_MS_OFF 52u	    /* le32: home channel dwell (0xffffffff: default) */
#define DTV_CYW_JOIN_NPROBES 3u
#define DTV_CYW_JOIN_ACTIVE_MS 150u
#define DTV_CYW_JOIN_PASSIVE_MS 250u
#define DTV_CYW_JOIN_BSSID_OFF 56u	/* 6 bytes: the BSSID */
#define DTV_CYW_JOIN_CHANSPEC_COUNT_OFF 64u /* le32: one chanspec follows */
#define DTV_CYW_JOIN_CHANSPEC_OFF 68u	/* le16: the chanspec */
/* A chanspec in its D11AC form (M/ station_join_chanspec, band_mask and width20; Linux
 * brcmutil/d11.h): the band in bits 15:14, the width in 13:11, the control channel in 7:0. */
#define DTV_CYW_CHANSPEC_2G 0x0000u
#define DTV_CYW_CHANSPEC_5G 0xc000u
#define DTV_CYW_CHANSPEC_20MHZ 0x1000u

/* ---- The station: the wsec_key iovar (M/cyw43455_station.hpp pack_ccmp_key, 164 bytes) ------ */
#define DTV_CYW_WSEC_KEY_BYTES 164u
#define DTV_CYW_WSEC_KEY_INDEX_OFF 0u	 /* le32: the key index (0 pairwise, 1-3 group) */
#define DTV_CYW_WSEC_KEY_LEN_OFF 4u	 /* le32: the key length, 16 for CCMP */
#define DTV_CYW_WSEC_KEY_DATA_OFF 8u	 /* 16 bytes: the key */
#define DTV_CYW_WSEC_KEY_ALGO_OFF 112u	 /* le32: 4 = CRYPTO_ALGO_AES_CCM */
#define DTV_CYW_WSEC_KEY_FLAGS_OFF 116u	 /* le32: 1<<1 = BRCMF_PRIMARY_KEY (group slots) */
#define DTV_CYW_WSEC_KEY_RSC_LEN_OFF 132u /* le32: 1 when an RSC follows */
#define DTV_CYW_WSEC_KEY_RSC_HI_OFF 140u	 /* le32: the RSC's high word */
#define DTV_CYW_WSEC_KEY_RSC_LO_OFF 144u	 /* le16: the RSC's low word */
#define DTV_CYW_WSEC_KEY_BSSID_OFF 156u	 /* 6 bytes: the BSSID (pairwise only) */
#define DTV_CYW_WSEC_ALGO_AES_CCM 4u	 /* CRYPTO_ALGO_AES_CCM (M/ pack_ccmp_key) */
#define DTV_CYW_WSEC_FLAG_PRIMARY (1u << 1) /* BRCMF_PRIMARY_KEY (M/ pack_ccmp_key) */

/* The iovar values of the join (M/cyw43455_link.cpp join_native lines 550-567). */
#define DTV_CYW_WSEC_AES_CCM 4u	/* wsec = 4: AES-CCMP */
#define DTV_CYW_WPA_AUTH_WPA2_PSK 0x80u /* wpa_auth = 0x80: WPA2-PSK */
#define DTV_CYW_AUTH_OPEN 0u		/* auth = 0: open system authentication */
#define DTV_CYW_MFP_NONE 0u		/* mfp = 0: no protected management frames */

/* The same for WPA3, done by the firmware (L/cfg80211.c, brcmu_wifi.h; memory), and what tells
 * whether it can: the words of its "cap" (L/feature.c; FW/ has "mfp " and "sae " among them, and no
 * "idsup "), else whether it knows the iovars that go with them. */
#define DTV_CYW_CAP_BYTES 768u		/* L: MAX_CAPS_BUFFER_SIZE */
#define DTV_CYW_STATUS_UNSUPPORTED 0xffffffe9u /* -23: a name that the firmware does not know */
#define DTV_CYW_AUTH_SAE 3u		/* auth = 3: SAE */
#define DTV_CYW_MFP_CAPABLE 1u
#define DTV_CYW_MFP_REQUIRED 2u
#define DTV_CYW_WPA_AUTH_SAE 0x40000u	/* wpa_auth: L WPA3_AUTH_SAE_PSK */
#define DTV_CYW_SAE_PASSWORD_BYTES 130u /* sae_password: the length on 16 bits, then 128 bytes */
/* WLC_SET_WSEC_PMK, by which Apple's driver gives it (read in 26B131): the length and the flags on 16
 * bits each, then 64 bytes. */
#define DTV_CYW_WSEC_PMK_BYTES 68u
#define DTV_CYW_WSEC_PMK_PASSPHRASE 1u	/* the flag: these are characters, not a key */
#define DTV_CYW_PASSWORD_MIN 8u		/* what we take: as long as a WPA2 passphrase */
#define DTV_CYW_PASSWORD_MAX 63u
#define DTV_CYW_SAE_RSN_MAX 28u		/* our RSN element, the group's management cipher named */

/* The EAPOL ethertype, for the controlled port (IEEE 802.1X-2020). */
#define DTV_CYW_ETH_TYPE_EAPOL 0x888eu

/* ---- The link states ------------------------------------------------------------------------- */
enum dtv_cyw43455_link_state {
	DTV_CYW_LINK_IDLE = 0, /* in no network, none asked for */
	DTV_CYW_LINK_JOINING,  /* asked of the firmware, the association not there yet */
	DTV_CYW_LINK_KEYS,     /* associated, the four-way handshake runs */
	DTV_CYW_LINK_UP,       /* the keys are set: the port is open */
	DTV_CYW_LINK_WAITING,  /* the link was lost: joined again after a pause */
	DTV_CYW_LINK_REFUSED,  /* the join ended without a link: the refusal says why */
};

/* Why a join, or the last link, ended.  These numbers are the user client's: they do not move. */
enum dtv_cyw43455_refusal {
	DTV_CYW_REFUSED_NONE = 0,
	DTV_CYW_REFUSED_NOT_FOUND = 1,	  /* no network of the scan table has that name */
	DTV_CYW_REFUSED_OPEN = 2,	  /* an open network */
	DTV_CYW_REFUSED_WEP = 3,	  /* a WEP network */
	DTV_CYW_REFUSED_TKIP = 4,	  /* TKIP, for us or for the group */
	DTV_CYW_REFUSED_WPA3 = 5,	  /* no WPA2-PSK, or protected management frames required, and
					   * no WPA3 either: the firmware has none, or no password */
	DTV_CYW_REFUSED_NO_ENTROPY = 6,	  /* the random source failed */
	DTV_CYW_REFUSED_FIRMWARE = 7,	  /* the firmware refused a command */
	DTV_CYW_REFUSED_TIMEOUT = 8,	  /* no association, or no first message of the handshake */
	DTV_CYW_REFUSED_DEAUTH = 9,	  /* the access point ended the link */
	DTV_CYW_REFUSED_MIC = 10,	  /* our M2 was not accepted: a wrong passphrase, most often;
					   * in WPA3, the access point refused our proof of it */
	DTV_CYW_REFUSED_RSN_MISMATCH = 11, /* M3's RSN element is not the beacon's: a downgrade */
	DTV_CYW_REFUSED_ASSOCIATION = 12,  /* the access point did not associate us */
	DTV_CYW_REFUSED_CARD = 13,	   /* the card stopped answering, or its firmware halted */
	DTV_CYW_REFUSED_NO_KEY = 14,	   /* a WPA2 network, and a password alone came, no PMK */
};

/* The escan request: version 1 is 72 bytes, version 2 is 80 (M/cyw43455_scan.hpp). */
#define DTV_CYW_ESCAN_V1_BYTES 72u
#define DTV_CYW_ESCAN_V2_BYTES 80u
#define DTV_CYW_ESCAN_ACTION_START 1u
#define DTV_CYW_ESCAN_ACTION_ABORT 3u /* M/9e7ee66 abort_escan */
#define DTV_CYW_ESCAN_BSS_TYPE_ANY 2u /* DOT11_BSSTYPE_ANY */
#define DTV_CYW_ESCAN_PASSIVE 1u      /* scan_type 0 is active, 1 passive */
#define DTV_CYW_ESCAN_SSID_BYTES 36u  /* P/ targeted_escan: a length on 32 bits, 32 bytes */

/* The scan result: struct brcmf_bss_info_le as the 7.45 firmware lays it out (L/fwil_types.h,
 * M/cyw43455_scan.hpp parse_bss_info). */
#define DTV_CYW_BSS_INFO_MIN 128u /* the fixed part, IEs excluded */
#define DTV_CYW_BSS_SSID_MAX 32u
#define DTV_CYW_ESCAN_RESULT_HEADER 12u /* buflen, version, sync_id, bss_count */

/* Information elements of a beacon or probe response (IEEE 802.11-2020 §9.4.2). */
#define DTV_CYW_IE_SSID 0u
#define DTV_CYW_IE_RSN 48u
#define DTV_CYW_IE_WPA 221u /* vendor specific, the WPA OUI 00:50:f2:01 */

/* Chanspec, the firmware's channel specification (W/wl chanspec.h): WL_CHANSPEC_BAND_5G is
 * bit 15 and WL_CHANSPEC_BAND_2G bit 14; the channel is in 7:0 for a 20 MHz BSS and the
 * result carries the control channel apart (ctl_ch), which is the one logged. */

/* The CLM download (L/common.c brcmf_c_download, M/cyw43455_firmware.cpp load_clm). */
#define DTV_CYW_CLM_HEADER 12u /* flag 2, type 2, length 4, crc 4 */
#define DTV_CYW_CLM_CHUNK 400u /* M: a chunk at a time, as the 2048-byte payload allows */
#define DTV_CYW_CLM_HANDLER_VER 1u
#define DTV_CYW_CLM_FLAG_VER_SHIFT 12
#define DTV_CYW_CLM_FLAG_BEGIN 0x0002u
#define DTV_CYW_CLM_FLAG_END 0x0004u
#define DTV_CYW_CLM_TYPE_CLM 2u

/* ---- Bounds of the waits, in microseconds ---------------------------------------------------
 * The delays the board needs come from M/ (tested there); the total bounds are of ours. */
#define DTV_CYW_RESET_US 100000u	   /* one reset of the host, or of a core */
#define DTV_CYW_CMD_US 100000u		   /* one SDIO command */
#define DTV_CYW_ENABLE_US 3000000u	   /* a function to become ready */
#define DTV_CYW_PROBE_US 3000000u	   /* the whole enumeration */
#define DTV_CYW_OCR_US 1000000u		   /* CMD5 until the card is ready */
#define DTV_CYW_ALP_US 1000000u		   /* the ALP clock to be available */
#define DTV_CYW_HT_US 1000000u		   /* the HT clock to be available */
#define DTV_CYW_MAILBOX_US 1000000u	   /* the firmware's first mailbox */
#define DTV_CYW_EXCHANGE_US 300000u	   /* one ioctl or iovar exchange */
#define DTV_CYW_SCAN_US 6000000u	   /* one escan */
#define DTV_CYW_SCAN_LINKED_US 10000000u   /* one in a network: M/9e7ee66 measured up to 6 s */
#define DTV_CYW_LEVELS_US 5000000u	   /* between two readings of the link's level and rate */
#define DTV_CYW_LEVELS_BUSY_US 15000000u   /* the same on a busy link (P/ worker) */
#define DTV_CYW_STEP_US 2u		   /* between two polls of the host */
#define DTV_CYW_SCAN_INTERVAL_US 30000000u /* between two scans, at least */
#define DTV_CYW_POLL_US 100000u		   /* the safety net under the interrupt */
#define DTV_CYW_HELD_PASSES 8u		   /* passes in a row for a card that still asserts */
#define DTV_CYW_HELD_US 1000u		   /* then one every ms (M/wifi_sdio_dat1.cpp) */
#define DTV_CYW_RESTART_MAX 3u		   /* restarts in a row of a card that stops */
#define DTV_CYW_RESTART_STEADY_US 60000000u /* one that ran that long has them all again */

/* ---- The station's bounds -------------------------------------------------------------------- */
#define DTV_CYW_JOIN_TIMEOUT_US 6000000u      /* one association attempt (matches 6 s retry window) */
#define DTV_CYW_JOIN_RETRY_MAX 3u	      /* M/85ae010: three tries in all per join */
#define DTV_CYW_JOIN_RETRY_WINDOW_US 6000000u /* M/85ae010: retries only in the first 6 s */
#define DTV_CYW_HANDSHAKE_TIMEOUT_US 5000000u /* the four-way handshake to complete */
#define DTV_CYW_RSN_READ_US 200000u	 /* the request's RSN element read back: two iovars, in all */
#define DTV_CYW_ASSOC_IES_BYTES 512u	 /* room for an association request's elements (P/ dbb7979) */
#define DTV_CYW_REJOIN_TRIES 3u	  /* a bounded rejoin: three tries, then it waits */
#define DTV_CYW_REJOIN_PAUSE_US 1000000u  /* the first pause; it doubles at each try */
#define DTV_CYW_STEADY_US 30000000u	  /* a link up for that long gives the three tries back */
#define DTV_CYW_SSID_MAX 32u		  /* IEEE 802.11-2020: an SSID is at most 32 bytes */
#define DTV_CYW_INBOX_SLOTS 8u		  /* what the card brought, kept for service(); a power of 2 */
#define DTV_CYW_INBOX_FRAME (DTV_WPA2_HDR + DTV_WPA2_EAPOL_MAX) /* the longest EAPOL frame kept */

/* ---- Buffers --------------------------------------------------------------------------------
 * The caller owns them; PIO moves bytes through the host's port, so they need no alignment
 * and no DMA reach.  Sizes: the first read and the tail of the largest frame; a control
 * frame rounded to blocks; a glommed superframe; two download chunks and the packed NVRAM. */
#define DTV_CYW_BUF_RX (DTV_CYW_SDPCM_FIRST_READ + DTV_CYW_SDPCM_RX_MAX + 512u)
#define DTV_CYW_BUF_TX 2560u /* 512 * 5: 12 + 16 + 2048 rounded to blocks */
#define DTV_CYW_BUF_GLOM DTV_CYW_SDPCM_GLOM_MAX
#define DTV_CYW_BUF_CHUNK 12288u /* 3 * 4096: a chunk, its readback, the NVRAM */
#define DTV_CYW_DATA_MAX 1514u	 /* an Ethernet frame, 802.1Q at most */
#define DTV_CYW_DATA_SLOTS 16u	 /* data frames kept for the caller, one ring */
#define DTV_CYW_BUF_DATA (DTV_CYW_DATA_MAX * DTV_CYW_DATA_SLOTS)
#define DTV_CYW_DL_CHUNK 4096u /* M/cyw43455_firmware.cpp: kChunk */
#define DTV_CYW_DDR50_TEST 2048u   /* M/cyw43455_firmware.cpp try_ddr50: one block of the test */
#define DTV_CYW_DDR50_ROUNDS 32u   /* M/: the patterns moved each way, 64 KiB in all */
#define DTV_CYW_F2_BLOCK 512u  /* the block size of function 2 */
#define DTV_CYW_F1_BLOCK 64u   /* the block size of function 1 */

/* The scan table. */
#define DTV_CYW_BSS_MAX 64u
#define DTV_CYW_LOG_MAX 160u

/* The limits of the blobs (M/wifi_bcm43455.cpp kMaxFw*, kMaxNvram*, kMaxClm*). */
#define DTV_CYW_FW_MAX (1024u * 1024u)
#define DTV_CYW_NVRAM_MAX (16u * 1024u)
#define DTV_CYW_NVRAM_PACKED_MAX 4096u /* M/cyw43455_nvram.hpp: kNvramCapacity */
#define DTV_CYW_CLM_MAX (64u * 1024u)

/* ---- What the caller supplies ------------------------------------------------------------------
 */

struct dtv_cyw43455;

/* One network as the card heard it, with all the elements of its beacon (ops->heard). */
struct dtv_cyw43455_heard {
	uint8_t bssid[6];
	uint8_t ssid_len;
	const uint8_t *ssid;
	uint16_t chanspec;	 /* D11AC, as wide as the network is */
	uint8_t control_channel; /* 0: the record does not say */
	uint8_t flags;		 /* the record's: 0x04, 0x10 (the rssi is not valid) */
	int16_t rssi, noise, snr; /* dBm, dBm (0: not known), dB */
	uint16_t beacon_interval, capability;
	const uint8_t *ies;
	uint32_t ies_len;
};

/*
 * The card interrupt (DAT1, GIC SPI 274).  The caller owns the kernel's line: irq_arm enables
 * it (the caller's handler calls dtv_cyw43455_interrupt) and answers 0 or an errno; irq_mask
 * and irq_unmask mask and unmask a level-triggered line; irq_disarm disables it for good.
 * The core masks the line once it has seen the card and unmasks it once it has drained it,
 * so that the level comes again; the host's own enables of the card interrupt, without which
 * nothing reaches the line, are the core's.  When irq_arm is NULL or fails, the core polls: it
 * asks for sleeps of at most DTV_CYW_POLL_US.
 */
struct dtv_cyw43455_ops {
	/* Device memory at the CPU physical address phys, size bytes; NULL when it cannot be
	 * mapped. */
	volatile void *(*map)(void *ctx, uint64_t phys, uint32_t size);
	uint32_t (*rd32)(void *ctx, volatile void *window, uint32_t off);
	void (*wr32)(void *ctx, volatile void *window, uint32_t off, uint32_t val);
	uint16_t (*rd16)(void *ctx, volatile void *window, uint32_t off);
	void (*wr16)(void *ctx, volatile void *window, uint32_t off, uint16_t val);
	/*
	 * count 32-bit words from or to the one register at off (the buffer data port): in order,
	 * as that many rd32 or wr32 of the same register, only faster.  rd_fifo answers the words
	 * in order into words[0..count-1]; wr_fifo takes them from there.  What is read must be
	 * what the register holds when it is read, and what is written must reach the register
	 * before anything that follows is ordered after the op: the caller puts no barrier of its
	 * own around them.  A NULL leaves the core on rd32 and wr32, a word at a time.
	 */
	void (*rd_fifo)(void *ctx, volatile void *window, uint32_t off, uint32_t *words,
			uint32_t count);
	void (*wr_fifo)(void *ctx, volatile void *window, uint32_t off, const uint32_t *words,
			uint32_t count);
	int (*irq_arm)(void *ctx);
	void (*irq_mask)(void *ctx);
	void (*irq_unmask)(void *ctx);
	void (*irq_disarm)(void *ctx);
	void (*sleep_us)(void *ctx, uint32_t us); /* sleeps; the thread is not bound */
	uint64_t (*now_us)(void *ctx);
	/*
	 * A blob of the payload, as dtv_platform_blob gives it: the bytes stay where they are for
	 * good.  0, or an errno; ENOENT and any other failure mean "none", and the driver stops
	 * cleanly once the chip is identified.
	 */
	int (*blob)(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size);
	/* The board's facts from the VideoCore firmware: 0, or an errno when unknown. */
	int (*board_revision)(void *ctx, uint32_t *revision);
	int (*board_mac)(void *ctx, uint8_t mac[6]);
	/*
	 * A line to log: the format, already behind the core's "dtv cyw43455: " prefix, and the
	 * list; the caller formats it with its formatter (IOLogv, the fake's) in one call.
	 */
	void (*log)(void *ctx, const char *fmt, va_list ap);
	/*
	 * The thread sleeps until the card interrupts, the caller has work for it (a frame to
	 * send, a request) or us have passed; false when only the time ended it.  A wake that came
	 * before the call counts.  NULL makes the core sleep for the given time instead
	 * (sleep_us), the poll safety net.
	 */
	bool (*wait_irq)(void *ctx, uint32_t us);
	/*
	 * The lock of what several threads touch: the request slot, the scan table, the link's
	 * state as it is shown.  A mutex: it is never taken from the interrupt, nor twice, and
	 * nothing waits or talks to the card while it is held.  NULL in a test with one thread.
	 */
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	/*
	 * Fills out with n unpredictable bytes, for the WPA2 supplicant's SNonce (IEEE
	 * 802.11-2020 §12.7).  0, or an errno when it cannot: the join is then refused with
	 * DTV_CYW_REFUSED_NO_ENTROPY.  The kernel's source is the shell's (read_random).
	 */
	int (*random_bytes)(void *ctx, uint8_t *out, uint32_t n);
	/*
	 * The lock of the words of the GPIO controller and the pin controller that the Bluetooth
	 * driver (dtv_bt.c) changes too: WL_ON (gpio 28) and BT_ON (gpio 29) are two bits of the
	 * same three GPIO words, and gpio30..35 and gpio24..27 two fields of the pin controller's,
	 * each written on a thread of its own.  A read-modify-write of one of those words is made
	 * under it (a mutex), so that neither driver undoes the other's bits: a Wi-Fi restarted
	 * while Bluetooth is brought up could switch its half of the chip off.  NULL when no other
	 * driver shares the blocks (a test): nothing is taken.  Never taken from the interrupt.
	 */
	void (*shared_lock)(void *ctx);
	void (*shared_unlock)(void *ctx);
	/*
	 * Each network that a scan hears, whole, as it is heard (the same one more than once): on the
	 * core's thread, inside service(), under no lock.  What it points to is gone when it returns.
	 * It may be called while a command waits for its answer: it copies, it never calls the core
	 * nor waits.  NULL: nobody listens.
	 */
	void (*heard)(void *ctx, const struct dtv_cyw43455_heard *bss);
};

/* One BSS of the scan table.  The network's name is personal data of the neighbours: it is
 * kept in the table for the station to match a join against, and never logged: only its
 * length is. */
struct dtv_cyw43455_bss {
	uint8_t bssid[6]; /* only 2:0 are ever logged */
	uint8_t ssid[DTV_CYW_BSS_SSID_MAX]; /* the name, for the join's match; never logged */
	uint8_t ssid_len;
	uint8_t channel;	  /* the control (primary) channel */
	uint8_t band_5g;	  /* 1 in the 5 GHz band */
	int16_t rssi;		  /* dBm */
	uint16_t capability;	  /* the capability information of the beacon or probe response */
	uint8_t security;	  /* bit 0 privacy (WEP), bit 1 WPA, bit 2 RSN (WPA2/WPA3) */
	uint8_t seen_scan;	  /* the scan generation that last saw it */
	uint16_t beacon_interval; /* kusec */
	uint16_t rsn_ie_len;	  /* the beacon's RSN element, for the supplicant (0: none kept) */
	uint8_t rsn_ie[DTV_WPA2_RSN_IE_MAX]; /* the beacon's RSN element, never logged */
};

/*
 * How the thread was woken and what it moved since the link last came up (since the start before
 * that): numbers alone.  A link that answers slowly shows here why: irqs at 0, the card's interrupt
 * does not come; late, frames waited for the safety net; irq_held, the card still asserted once
 * drained; credit_waits, the firmware had no room; power_save not 0, the radio sleeps.
 */
struct dtv_cyw43455_counters {
	uint32_t irqs;				    /* interrupts taken */
	uint32_t wakes_irq, wakes_work, wakes_poll; /* by the card, the caller, the safety net */
	uint32_t late;	   /* passes that found frames after a wake by the safety net */
	uint32_t irq_held; /* passes after which the card still asserted its interrupt */
	uint32_t rx_data, tx_data;
	uint32_t credit_waits, data_dropped;
	int32_t power_save;	  /* the firmware's mode, read back; -1: not known */
	int32_t power_save_found; /* what it was when it had to be set, the last time */
};

/* What dtv_cyw43455_link_state answers. */
struct dtv_cyw43455_link {
	enum dtv_cyw43455_link_state state;
	enum dtv_cyw43455_refusal refusal;
	bool scanning;	  /* a scan runs, or is asked for */
	uint32_t scans;	  /* how many ended */
	uint8_t bssid[6]; /* the access point's, joining or joined */
	uint8_t channel;  /* its control channel */
	int16_t rssi;	  /* dBm, as the scan heard it */
	uint32_t eapol_sent, eapol_received;
	uint32_t data_blocked_tx, data_blocked_rx;
	uint32_t joins, leaves, rejoins, mic_failures;
	struct dtv_cyw43455_counters counters;
	/* for macOS (managed), all of them as the last pass of service() left them */
	uint32_t scan_status;	/* of the last scan that ended: 0, the firmware's, or ~0 (timed out) */
	uint16_t end_reason;	/* the 802.11 reason of the last link's end, 0: none came */
	bool end_deauth;	/* it was a deauthentication, not a disassociation */
	uint16_t end_status;	/* the 802.11 status that refused the join, 0: none came */
	bool radio_on;		/* dtv_cyw43455_power */
	uint32_t countries;	/* how many times the country was changed */
	uint8_t address[6];	/* the station's address in use */
	int16_t rssi_now, noise_now; /* dBm, read every 5 s while the link is up; 0: not known */
	uint32_t rate_mbps, nrate;   /* the firmware's words, read at the same time; 0: not known */
	uint16_t chanspec_now;	     /* the channel in use, as wide as both sides agreed; 0: not known */
	bool sae;		     /* joining or joined by WPA3 (SAE), not WPA2 */
};

#define DTV_CYW_SCAN_CHANNELS 64u /* of dtv_cyw43455_scan_channels */
#define DTV_CYW_SCAN_NAMES 10u	  /* of dtv_cyw43455_scan_names (P/ kEscanMaxSsids) */
#define DTV_CYW_TARGET_MAX 10u	  /* of dtv_cyw43455_join_targets */
struct dtv_cyw43455_target {
	uint8_t bssid[6];
	uint8_t channel; /* its control channel; 0: any */
};

/* The name of a network to ask for; never logged. */
struct dtv_cyw43455_name {
	uint8_t len; /* 0: any network */
	uint8_t bytes[DTV_CYW_SSID_MAX];
};

/* What a network is joined with: a PMK, a password, or both.  The caller wipes its own copies. */
struct dtv_cyw43455_secret {
	const uint8_t *pmk;	 /* DTV_WPA2_PMK_BYTES, for WPA2; NULL: none */
	const uint8_t *password; /* for WPA3 (SAE); NULL: none */
	uint32_t password_len;	 /* DTV_CYW_PASSWORD_MIN to DTV_CYW_PASSWORD_MAX */
	bool sae;		 /* WPA3 is wished; without it the password is not looked at */
	bool frames_required;	 /* and with it protected management frames, not only when the access
				  * point requires them */
};

/* Statistics, for one line a boot and the decades. */
struct dtv_cyw43455_stats {
	uint32_t irqs;	    /* interrupts of the card taken */
	uint32_t polls;	    /* passes of the thread */
	uint32_t rx_frames; /* SDPCM frames received, all channels */
	uint32_t rx_bytes;
	uint32_t rx_events; /* firmware events */
	uint32_t rx_data;   /* BDC data frames received */
	uint32_t tx_frames;
	uint32_t tx_bytes;
	uint32_t tx_data;      /* data frames sent */
	uint32_t bad_header;   /* frames whose SDPCM header did not check */
	uint32_t bad_glom;     /* gloms refused */
	uint32_t truncated;    /* reads that did not complete */
	uint32_t io_errors;    /* CMD52/53 failures */
	uint32_t credit_waits; /* sends that waited for a credit */
	uint32_t firmware_halt;
	uint32_t scans;		  /* escans completed */
	uint32_t scan_invalid;	  /* escan results refused */
	uint32_t rx_events_other; /* the events that are not scan results */
	uint32_t data_dropped;	  /* data frames received while one was waiting */
	uint32_t wakes_irq, wakes_work, wakes_poll, late, irq_held; /* dtv_cyw43455_counters */
};

struct dtv_cyw43455_core { /* one core the enumeration found */
	uint32_t base;
	uint32_t wrapper;
	uint8_t revision;
};

/* The whole state; the caller allocates it and zeroes it before dtv_cyw43455_init(). */
struct dtv_cyw43455 {
	const struct dtv_cyw43455_ops *ops;
	void *ctx;
	/* Set by the caller after init, before the driver's thread runs: dtvquiet=1, read by
	 * the shell with PE_parse_boot_argn — the core never calls the kernel.  Under it a
	 * scan logs one line with the count and no bss line: a neighbour's network (its OUI,
	 * its name's length) is personal data. */
	bool quiet;
	/* Set by the caller after init too: macOS drives the station (dtvwifi=2).  The core then
	 * never scans nor joins again of its own; it reads the level and the rate of the link. */
	bool managed;
	/* Set by the caller after init too: the link is asked for DDR50 (dtvwifi_ddr=1), the one
	 * faster mode the board allows (DTS bcm2712-rpi-5-b.dts: sd-uhs-ddr50).  It is used only
	 * if the card and the host offer it and the test of the link passes; else high speed. */
	bool ddr50_asked;
	volatile void *host;
	volatile void *cfg;
	volatile void *pinctrl;
	volatile void *gpio;
	/* the buffers, given at init */
	uint8_t *rx;
	uint8_t *tx;
	uint8_t *glom;
	uint8_t *chunk;
	uint8_t *data; /* the ring of the received data frames */
	/* what was saved of the board's registers, to restore it at stop */
	uint32_t saved_cfg_ctrl, saved_cfg_pin_select, saved_cfg_cq;
	uint32_t saved_pin_mux[2], saved_pin_pull[2];
	uint32_t saved_gpio_oden, saved_gpio_dir, saved_gpio_data;
	bool pins_configured, host_configured;
	bool stepping_d0; /* the D0 pin controller has fewer registers (M/board_info.hpp) */
	/* the host's lines */
	bool enumerated;       /* the card is on the bus with its settings (host_init): from there a
				* failed command has its lines reset before anything else is sent */
	uint32_t resets_stuck; /* line resets that did not end: said once, then one a decade */
	/* the card */
	uint32_t base_clock_hz;
	uint32_t rca;
	uint16_t cis_vendor, cis_device;
	uint16_t cis_block[3]; /* the block size the CIS declares, per function */
	bool f2_enabled;
	/* the speed of the link: what the card (CCCR 0x14) and the host (CAPS1) offer, read at
	 * each enumeration, and the mode the two are in (DTV_CYW_MODE_*: 0 while unknown).
	 * ddr50_failed is a chip that failed the test or lost its data in DDR50: it is not asked
	 * again until the machine restarts.  ddr50_lost: a transfer failed in DDR50 while the
	 * firmware ran.  ddr50_1v8 is the 1.8 V signalling bit DDR50 runs with. */
	bool card_ddr50, host_ddr50, ddr50_failed, ddr50_lost;
	uint8_t bus_mode;
	uint8_t ddr50_1v8;
	bool dat1_armed; /* the interrupt line is unmasked and waiting */
	bool dat1_available;
	volatile uint32_t irq_pending; /* set by the interrupt, taken by the thread */
	uint8_t cccr_int_enable_saved;
	uint8_t irq_held; /* passes in a row that moved no frame and left the card asserting */
	uint32_t irq_frames; /* the frames moved when the last of them ended */
	/* the chip */
	uint32_t chip_id, chip_rev, tcm_bytes;
	struct dtv_cyw43455_core cr4, sdio, d11[2];
	uint8_t d11_count;
	uint32_t bp_window; /* the backplane window the three address bytes hold */
	bool bp_window_valid;
	/* the link */
	uint8_t tx_sequence; /* the next sequence number we send */
	uint8_t tx_credit;   /* the highest sequence the chip will accept */
	uint8_t last_rx_sequence;
	uint8_t priority_flow; /* the per-priority flow control of the last header */
	bool drain;	       /* the card said a frame waits */
	bool global_flow;      /* the chip asks us to stop sending */
	uint16_t request;      /* the next BCDC request id */
	bool firmware_up;
	bool gone; /* the firmware halted, or the card does not answer: it is asked nothing more */
	uint8_t restarts;    /* how often in a row the card was started again */
	uint64_t started_us; /* when its firmware last came up */
	uint32_t firmware_status;
	bool has_sae; /* the firmware does SAE and the handshakes: read once, as it comes up */
	/* what it was told of them, and forgets with its power */
	bool firmware_supplicant;  /* sup_wpa is 1 */
	uint32_t firmware_password; /* the command that gave it a password, 0: it holds none */
	/* the scan */
	uint16_t scan_id;
	uint8_t scan_generation;
	bool scan_pending;
	bool scan_ended; /* the firmware ended it: to log on the thread */
	uint32_t scan_status;
	uint64_t scan_started_us;
	uint64_t last_scan_us;
	uint32_t scan_reports;
	uint8_t bss_count;
	struct dtv_cyw43455_bss bss[DTV_CYW_BSS_MAX];
	uint32_t bss_seen[DTV_CYW_BSS_MAX]; /* when each was last heard, in records */
	uint32_t bss_records;
	bool scan_version2;	/* the escan request that the firmware takes */
	bool scan_version_known;
	bool scan_counted;	/* somebody waits for the end of the one that runs */
	bool scan_told;		/* that end is counted, and not published yet */
	uint32_t scan_limit_us; /* how long the one that runs may take */
	uint32_t scan_result;	/* struct dtv_cyw43455_link's scan_status */
	/* the data path: a ring of the received frames */
	uint8_t data_head, data_tail; /* tail: where the next goes; head: the next to take */
	uint16_t data_len[DTV_CYW_DATA_SLOTS];
	bool associated; /* the link is up: the data path checks it */
	/* the MAC and the country in use, as the firmware took them */
	uint8_t mac[6];
	char country[3];
	uint32_t countries;
	/* the frame retry limits read back from the firmware (M/c565e2c; 0 if unknown) */
	uint32_t short_tries, long_tries;
	int32_t power_save, power_save_found; /* as struct dtv_cyw43455_counters has them */
	bool stopping;
	struct dtv_cyw43455_stats stats;
	struct dtv_cyw43455_stats stats_up; /* stats when the link last came up */
	uint8_t decade_bad_header, decade_bad_glom, decade_truncated, decade_io_errors;
	uint8_t decade_credit;
	/* ---- The station: the core's thread alone, but for what the lock guards ---- */
	enum dtv_cyw43455_link_state link_state;
	enum dtv_cyw43455_refusal refusal;
	uint64_t phase_us;	  /* when link_state began */
	uint32_t rejoin_pause_us; /* WAITING: how long */
	uint8_t join_tries;	  /* how many times in a row the network was joined again */
	bool was_up;		  /* the network accepted us since the join */
	bool in_network;	  /* the firmware was asked to join, and not to leave since */
	/* the network asked for, kept for the joins again and wiped when it is given up */
	uint8_t join_ssid[DTV_CYW_SSID_MAX];
	uint8_t join_ssid_len;
	uint8_t join_pmk[DTV_WPA2_PMK_BYTES];
	bool join_has_pmk;
	uint8_t join_password[DTV_CYW_PASSWORD_MAX];
	uint8_t join_password_len; /* 0: none, WPA2 alone */
	bool join_frames_required;
	uint8_t join_bssid[6];
	uint8_t join_channel;
	int16_t join_rssi;
	struct dtv_cyw43455_target join_targets[DTV_CYW_TARGET_MAX];
	uint8_t join_target_count; /* 0: any access point of that name */
	uint16_t end_reason, end_status;
	bool end_deauth;
	/* the level and the rate of the link (managed): one is read a pass, all of them every 5 s */
	uint8_t levels_step; /* the next to read, 0: none is under way */
	uint64_t levels_next_us;
	int16_t rssi_now, noise_now;
	uint32_t rate_mbps, nrate;
	uint16_t chanspec_now;
	bool levels_reading;	/* the command under way is one of them */
	uint32_t levels_failed; /* how many failed, for the log */
	/* the join in progress, for retries without rescanning (Project Malum, commit 85ae010,
	 * MIT): up to DTV_CYW_JOIN_RETRY_MAX tries within DTV_CYW_JOIN_RETRY_WINDOW_US, never
	 * once the handshake has begun. */
	uint8_t join_request[DTV_CYW_JOIN_BYTES];
	uint8_t join_attempts;
	bool join_retry_pending;
	bool handshake_began;
	uint64_t join_began_us;
	/* the handshakes and the keys the firmware holds */
	struct dtv_wpa2 wpa2;
	bool wpa2_ready;    /* init done */
	bool assoc_rsn_read; /* the element of the request was read for the association last asked */
	bool m2_sent;	    /* M2 went out and no M3 came: the passphrase is not proved right */
	bool pairwise_key;  /* slot 0 is set */
	uint8_t group_keys; /* bit n: slot n is set, 1 to 3 */
	uint32_t eapol_ignored; /* EAPOL frames ignored by the supplicant (M/0f63300) */
	/* the association by SAE: the firmware has the handshakes and the keys, and says so */
	bool sae;	/* this one is */
	bool sae_keyed; /* the firmware's supplicant set the keys */
	enum dtv_cyw43455_refusal sae_failure; /* what AUTH and ASSOC said of this join's failure */
	uint8_t sae_rsn[DTV_CYW_SAE_RSN_MAX];  /* our RSN element */
	uint8_t sae_rsn_len;
	/* what the card brought, kept by the receive path for service(); the counts run free */
	struct dtv_cyw43455_inbox {
		uint16_t len; /* an EAPOL frame's length; 0: an event */
		uint16_t flags;
		uint32_t type, status, reason;
		uint8_t peer[6];
		uint8_t frame[DTV_CYW_INBOX_FRAME];
	} inbox[DTV_CYW_INBOX_SLOTS];
	uint8_t inbox_head, inbox_tail;
	bool inbox_lost; /* an event did not fit */
	/* under ops->lock: the request slot, and the state the other threads read */
	uint8_t request_kind, request_taken;
	uint8_t request_ssid[DTV_CYW_SSID_MAX];
	uint8_t request_ssid_len;
	uint8_t request_pmk[DTV_WPA2_PMK_BYTES];
	bool request_has_pmk;
	uint8_t request_password[DTV_CYW_PASSWORD_MAX];
	uint8_t request_password_len;
	bool request_frames_required;
	struct dtv_cyw43455_target request_targets[DTV_CYW_TARGET_MAX];
	uint8_t request_target_count;
	uint16_t request_chanspecs[DTV_CYW_SCAN_CHANNELS];
	uint8_t request_chanspec_count;
	struct dtv_cyw43455_name request_names[DTV_CYW_SCAN_NAMES];
	uint8_t request_name_count;
	bool request_counted;	/* the scan of the slot is one whose end is told */
	bool request_displaced; /* such a scan waited, and a leave took its place */
	bool scan_owed;		/* such a scan was accepted, and its end is not in shown yet */
	/* under it too, a place each: what macOS asked last of the radio, the country, the address */
	bool radio_ask_off, radio_off;
	char request_country[2]; /* [0] 0: none waits */
	uint8_t request_address[6];
	bool request_address_set;
	struct dtv_cyw43455_link shown;
	/* the counters */
	uint32_t eapol_sent, eapol_received;
	uint32_t data_blocked_tx, data_blocked_rx; /* the closed port dropped these */
	uint32_t joins, leaves, rejoins;
	uint32_t mic_failures;
};

/* ---- The API ----------------------------------------------------------------------------------
 */

/*
 * Keeps ops, ctx and the buffers.  The caller has zeroed *w.  Returns 0, or EINVAL when an
 * argument is missing.
 */
int dtv_cyw43455_init(struct dtv_cyw43455 *w, const struct dtv_cyw43455_ops *ops, void *ctx,
		      uint8_t *rx, uint8_t *tx, uint8_t *glom, uint8_t *chunk, uint8_t *data);

/* Called by the interrupt handler the caller registered through ops->irq_arm.  It only notes
 * the interrupt: the thread does the work. */
void dtv_cyw43455_interrupt(struct dtv_cyw43455 *w);

/*
 * Step 1 and 2 on the caller's thread: the host, the pins, WL_REG_ON, the card enumerated
 * (CMD5, CMD3, CMD7, four bits, 50 MHz) and the chip identified over the backplane.  Every
 * step is logged.  Returns 0, ENODEV (nothing there), ENXIO (the card does not answer),
 * ETIMEDOUT or EIO.  After a failure everything is put back and WL_REG_ON is dropped.
 */
int dtv_cyw43455_identify(struct dtv_cyw43455 *w);

/*
 * Step 3 and 4: the firmware, the packed NVRAM and the CLM blob downloaded, the chip released
 * and the firmware up: its version, the MAC and the country are logged.  Returns 0,
 * ENODATA when the payload carries no firmware (logged in one line: the driver stops there),
 * or the error of a step that failed.  The blobs are read through ops->blob.
 */
int dtv_cyw43455_download(struct dtv_cyw43455 *w, const char *country);

/*
 * One pass of the thread: sleeps until there is something to do, takes the interrupt or the
 * poll, drains the card, logs what the firmware said, keeps the scan table fresh (a scan every
 * DTV_CYW_SCAN_INTERVAL_US at most) and returns.  The sleep comes FIRST: what the pass drained
 * and the credits it brought are the caller's when it returns, and the caller takes every
 * received frame and sends what it holds before it calls again.  It never waits longer than a
 * scan needs.  Returns
 * 0, or an error when the card stopped answering or its firmware halted, whichever command found
 * it: the link and the scan have ended then, and who looks is told.  The caller has the card
 * started again (dtv_cyw43455_restart), or stops.
 */
int dtv_cyw43455_service(struct dtv_cyw43455 *w);

/*
 * After an error of dtv_cyw43455_service: the card switched off and on, its firmware loaded again
 * from the payload, the country and the address that macOS had chosen asked for again, the radio
 * off if it wants it off; the lost network is joined again as after any other loss, unless macOS
 * drives the station.  country is the caller's, as for dtv_cyw43455_download.  The interrupt's
 * handler stays registered.  It takes about a second, on the core's thread.  Returns 0, EBUSY when
 * the card has stopped DTV_CYW_RESTART_MAX times in a row, or the error of the step that failed:
 * the caller then stops.
 */
int dtv_cyw43455_restart(struct dtv_cyw43455 *w, const char *country);

/* Starts a scan now; returns 0, or EBUSY while one runs.  A scan completes inside service(). */
int dtv_cyw43455_scan_start(struct dtv_cyw43455 *w);

/* The table: at most max entries copied to out, the count answered. */
uint32_t dtv_cyw43455_scan_table(struct dtv_cyw43455 *w, struct dtv_cyw43455_bss *out,
				 uint32_t max);

/*
 * The data path, from the core's thread alone.  A frame
 * is an Ethernet frame of 14 to 1514 bytes.  send returns 0, EBUSY when there is no credit
 * or the chip asks us to wait (the caller sends it again), ENODEV when the firmware is not
 * up, EINVAL for a frame of the wrong size.  receive answers the next Ethernet frame the
 * card delivered and not yet taken: 0, or EBUSY when none waits.
 */
int dtv_cyw43455_send_data(struct dtv_cyw43455 *w, const uint8_t *frame, uint32_t len);
int dtv_cyw43455_receive_data(struct dtv_cyw43455 *w, uint8_t *frame, uint32_t max, uint32_t *len);

/*
 * Step 6: the radio off and the chip held in reset, the host stopped, the pins restored and
 * WL_REG_ON dropped.  It tries every step whatever the previous one answered and returns 0,
 * or the first error.  Idempotent.
 */
int dtv_cyw43455_stop(struct dtv_cyw43455 *w);

/* ---- The station: from any thread --------------------------------------------------------------
 *
 * Each call posts a request in the core's slot and returns at once; service() carries it out on
 * the core's thread.  0 when it is posted, EBUSY when another waits, ENODEV when the firmware
 * does not run, EINVAL for an argument.  A leave takes the place of what waits.  The caller wakes
 * the core's thread.
 */

/* Joins a WPA2 network by its name with the 32-byte PMK (the caller wipes its own copy).  It
 * leaves the network it was in.  How it ended is in dtv_cyw43455_link_state. */
int dtv_cyw43455_join(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
		      const uint8_t pmk[DTV_WPA2_PMK_BYTES]);

/* Whether the firmware joins WPA3 networks by itself: SAE, protected management frames and a
 * supplicant, all three.  Known once dtv_cyw43455_download is over. */
bool dtv_cyw43455_has_sae(const struct dtv_cyw43455 *w);

/* Leaves the network, and forgets it. */
int dtv_cyw43455_leave(struct dtv_cyw43455 *w);

/* Asks for a scan now; link_state's scanning and scans say when it is over.  (The core scans by
 * itself too, when it is in no network: dtv_cyw43455_scan_start is its own thread's.) */
int dtv_cyw43455_scan_request(struct dtv_cyw43455 *w);

/* The link's state as the last pass of service() left it, or as it was asked to become. */
int dtv_cyw43455_link_state(struct dtv_cyw43455 *w, struct dtv_cyw43455_link *out);

/* ---- For macOS, which drives the station (managed): from any thread ----------------------------
 *
 * The same rules: posted, then carried out by service(); 0, EBUSY, ENODEV or EINVAL.
 */

/* A passive scan of those 20 MHz channels (D11AC chanspecs), of all when count is 0; at most
 * DTV_CYW_SCAN_CHANNELS.  In a network too, but not while one is being joined.  EBUSY while a scan
 * runs or another request waits.  scans moves when it ended, scan_status says how. */
int dtv_cyw43455_scan_channels(struct dtv_cyw43455 *w, const uint16_t *chanspecs, uint32_t count);

/* The same, asking for those networks by their names, at most DTV_CYW_SCAN_NAMES: one that hides
 * its name answers nothing else.  The names go out on the air, but on the channels where the
 * firmware may only listen (radars).  With no name it is the passive scan above. */
int dtv_cyw43455_scan_names(struct dtv_cyw43455 *w, const uint16_t *chanspecs, uint32_t count,
			    const struct dtv_cyw43455_name *names, uint32_t name_count);

/* Joins the first of these access points that the scan table has with that name, or that hides its
 * name, and that we may join, in the order given; with count 0, the strongest of that name
 * (dtv_cyw43455_join). */
int dtv_cyw43455_join_targets(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
			      const uint8_t pmk[DTV_WPA2_PMK_BYTES],
			      const struct dtv_cyw43455_target *targets, uint32_t count);

/* The same with a password beside the PMK or in its place.  Each access point is joined by WPA3 when
 * it takes it, the firmware has it and it is wished; else by WPA2 when it takes that and there is a
 * PMK; else it is refused.  EINVAL for a password of another length than those above. */
int dtv_cyw43455_join_secret(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
			     const struct dtv_cyw43455_secret *secret,
			     const struct dtv_cyw43455_target *targets, uint32_t count);

/* The radio on or off (off ends the link and the scan), the country (two capital letters), the
 * station's address (a private one of macOS's, or the card's own again; unicast): each has a place
 * of its own and the last asked wins.  The country and the address wait until no network is being
 * joined; the address waits until the station is in none. */
int dtv_cyw43455_power(struct dtv_cyw43455 *w, bool on);
int dtv_cyw43455_country(struct dtv_cyw43455 *w, const char country[2]);
int dtv_cyw43455_address(struct dtv_cyw43455 *w, const uint8_t address[6]);

/* ---- The same, from the core's thread alone, between two calls of service() -------------------- */

/* The firmware's answers as they come: "chanspecs" (a count, then as many words; its length in
 * *length), the 12 bytes of "country", and the "per_chan_info" word of a 20 MHz chanspec. */
int dtv_cyw43455_read_chanspecs(struct dtv_cyw43455 *w, uint8_t *out, uint32_t max,
				uint32_t *length);
int dtv_cyw43455_read_country(struct dtv_cyw43455 *w, uint8_t out[12]);
int dtv_cyw43455_read_channel_info(struct dtv_cyw43455 *w, uint16_t chanspec, uint32_t *info);

/* The name of the network that is being joined or in use, *length 0 when there is none: a network
 * that hides its name is shown by it.  Never logged. */
const uint8_t *dtv_cyw43455_network_name(const struct dtv_cyw43455 *w, uint32_t *length);

/* The RSN element that we associate with, for who shows it: WPA2's but in a WPA3 association. */
const uint8_t *dtv_cyw43455_rsn_element(const struct dtv_cyw43455 *w, uint32_t *length);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_CYW43455_H */
