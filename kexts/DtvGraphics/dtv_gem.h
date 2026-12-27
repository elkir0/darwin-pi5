/*
 * dtv_gem.h: the core of our driver of the Raspberry Pi 5's Ethernet, RP1's Cadence GEM and
 * the BCM54213PE PHY behind it, in darwin-pi5.
 *
 * The core stops a controller the firmware may have left running, resets the PHY, starts its
 * auto-negotiation, owns one receive ring and one transmit ring, walks both as the hardware
 * does, polls the link and reconfigures the MAC and its transmit clock when the link changes.
 * It knows nothing of the bus the controller sits on and nothing of IOKit or of the BSD stack:
 * every register access, every DMA allocation, every cache operation, every delay, the clock
 * of time, the log line and the delivery of a received frame go through struct dtv_gem_ops,
 * given by the caller, so the same file is built in the kernel and on the host against a fake
 * device.  It allocates nothing of its own, has no floating point, no recursion and no VLA,
 * and keeps its state in a struct the caller owns.
 *
 * The data path is deliberately simple: fixed receive buffers owned by the core, handed to
 * the caller through ops->input, and frames copied by the caller into one fixed transmit
 * buffer per descriptor.  Zero copy is a later step; the places it would go are marked
 * "zero copy" in dtv_gem.c.
 *
 * Sources, cited by tag in the comments:
 *   M/   Project Malum, malum-kext/eth_rp1_macb.cpp, eth_tx.hpp and link_state.hpp at commit
 *        95b707d (MIT, Copyright (c) 2026 cam396): the register values, the sequences and the
 *        quirks that were tried on the board.  Line numbers are those of that commit.
 *   L/   raspberrypi/linux rpi-6.18.y: drivers/net/ethernet/cadence/macb.h and macb_main.c,
 *        include/linux/phy.h, drivers/clk/rp1/clk-rp1.c (GPL-2.0: read for how the hardware
 *        behaves; no line of it is copied).
 *   D/   The device trees of the same tree: arch/arm64/boot/dts/broadcom/rp1.dtsi,
 *        bcm2712-rpi-5-b.dts, include/dt-bindings/mfd/rp1.h and clock/rp1.h.
 *
 * The GEM's data structures are little-endian, as are the CPUs this core runs on.
 */

#ifndef DTV_GEM_H
#define DTV_GEM_H

#include <stdarg.h> /* va_list: the one thing of the C library the ops need */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* What every line of the core's log starts with; the caller's vlog adds it. */
#define DTV_GEM_LOG_PREFIX "dtv gem: "

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_GEM_OK 0
#define DTV_GEM_EIO (-5)	 /* the device answered wrongly: a timeout, a bad identity */
#define DTV_GEM_EINVAL (-22)	 /* an argument the core refuses */
#define DTV_GEM_ENOMEM (-12)	 /* an ops allocation failed */
#define DTV_GEM_ENODEV (-19)	 /* no controller, or none this core can drive */
#define DTV_GEM_ETIMEDOUT (-60) /* a bounded wait ran out */
#define DTV_GEM_ENXIO (-6)	 /* the interface is not open: the frame was not taken */

/* clang-format off: the register tables stay aligned */
/* ---- The register file, from the base the caller maps (M/38-63, L/macb.h:82-233) -------------- */
#define DTV_GEM_NCR 0x0000u   /* Network Control */
#define DTV_GEM_NCFGR 0x0004u /* Network Config */
#define DTV_GEM_NSR 0x0008u   /* Network Status */
#define DTV_GEM_USRIO 0x000Cu /* User IO: the PHY interface */
#define DTV_GEM_DMACFG 0x0010u /* DMA Configuration */
#define DTV_GEM_TSR 0x0014u   /* Transmit Status */
#define DTV_GEM_RBQP 0x0018u  /* Receive Queue Base, low word */
#define DTV_GEM_TBQP 0x001Cu  /* Transmit Queue Base, low word */
#define DTV_GEM_RSR 0x0020u   /* Receive Status */
#define DTV_GEM_ISR 0x0024u   /* Interrupt Status */
#define DTV_GEM_IER 0x0028u   /* Interrupt Enable */
#define DTV_GEM_IDR 0x002Cu   /* Interrupt Disable */
#define DTV_GEM_IMR 0x0030u   /* Interrupt Mask: what is enabled, read only */
#define DTV_GEM_MAN 0x0034u   /* PHY Maintenance: the MDIO frame */
#define DTV_GEM_AMP 0x0054u   /* AXI Max Pipeline */
#define DTV_GEM_HRB 0x0080u   /* Hash Bottom: multicast, 31:0 */
#define DTV_GEM_HRT 0x0084u   /* Hash Top: multicast, 63:32 */
#define DTV_GEM_SA1B 0x0088u  /* Specific Address 1 Bottom: our address, 31:0 */
#define DTV_GEM_SA1T 0x008Cu  /* Specific Address 1 Top: our address, 47:32 */
#define DTV_GEM_DCFG1 0x0280u /* Design Config 1 */
#define DTV_GEM_DCFG5 0x0290u /* Design Config 5 */
#define DTV_GEM_DCFG6 0x0294u /* Design Config 6 */
#define DTV_GEM_TBQPQ(q) (0x0440u + 4u * (q)) /* Transmit Queue Base of queue (q) + 1 */
#define DTV_GEM_RBQPQ(q) (0x0480u + 4u * (q)) /* Receive Queue Base of queue (q) + 1 */
#define DTV_GEM_TBQPH 0x04C8u		     /* Transmit Queue Base, high word (queue 0) */
#define DTV_GEM_RBQPH 0x04D4u		     /* Receive Queue Base, high word (queue 0) */
#define DTV_GEM_IDRQ(q) (0x0620u + 4u * (q))  /* Interrupt Disable of queue (q) + 1 */
#define DTV_GEM_MID 0x00FCu		     /* Module ID: bits 31:16 tell this GEM */
#define DTV_GEM_REG_BYTES 0x4000u		     /* the node's size (D/rp1.dtsi:1000) */

/* NCR, Network Control (M/66-71, L/macb.h:247-266). */
#define DTV_GEM_NCR_RE (1u << 2)	   /* Receive enable */
#define DTV_GEM_NCR_TE (1u << 3)	   /* Transmit enable */
#define DTV_GEM_NCR_MPE (1u << 4)	   /* Management port enable: MDIO works */
#define DTV_GEM_NCR_CLRSTAT (1u << 5)	   /* Clear the statistics registers */
#define DTV_GEM_NCR_TSTART (1u << 9)	   /* Start transmission: the doorbell */
#define DTV_GEM_NCR_THALT (1u << 10)	   /* Transmit halt: the frame on the wire ends */
#define DTV_GEM_NCR_TXRX (DTV_GEM_NCR_RE | DTV_GEM_NCR_TE)

/* NCFGR, Network Config (M/73-86, L/macb.h:325-339). */
#define DTV_GEM_NCFGR_SPD (1u << 0)	 /* 100 Mbit/s against 10; GBE selects 1000 */
#define DTV_GEM_NCFGR_FD (1u << 1)	 /* Full duplex */
#define DTV_GEM_NCFGR_CAF (1u << 4)	 /* Copy all frames: promiscuous */
#define DTV_GEM_NCFGR_MTI (1u << 6)	 /* Multicast hash enable */
#define DTV_GEM_NCFGR_BIG (1u << 8)	 /* Receive frames up to 1536 bytes */
#define DTV_GEM_NCFGR_GBE (1u << 10)	 /* Gigabit mode enable */
#define DTV_GEM_NCFGR_PAE (1u << 13)	 /* Pause enable: 802.3x flow control */
#define DTV_GEM_NCFGR_RBOF(n) ((uint32_t)(n) << 14) /* Receive buffer offset, 15:14 */
#define DTV_GEM_NCFGR_DRFCS (1u << 17)	 /* Discard the FCS: the frame comes without it */
#define DTV_GEM_NCFGR_CLK(div) ((uint32_t)(div) << 18) /* MDC clock division, 20:18 */
#define DTV_GEM_NCFGR_DBW(w) ((uint32_t)(w) << 21)	 /* Data bus width, 22:21 */
#define DTV_GEM_NCFGR_DCPF (1u << 23)	 /* Disable copy of pause frames */
#define DTV_GEM_NCFGR_RXCOEN (1u << 24)	 /* RX checksum offload enable (unused here) */

/* NSR, Network Status (L/macb.h:393-397; M/280 polls bit 2). */
#define DTV_GEM_NSR_IDLE (1u << 2) /* the PHY management logic is idle */

/* DMACFG, DMA Configuration (M/88-94, L/macb.h:349-369). */
#define DTV_GEM_DMACFG_FBLDO(n) ((uint32_t)(n) & 0x1Fu) /* Fixed burst length, 4:0 */
#define DTV_GEM_DMACFG_RXBMS(n) ((uint32_t)(n) << 8)    /* RX packet buffer memory, 9:8 */
#define DTV_GEM_DMACFG_TXPBMS (1u << 10)		     /* TX packet buffer: full */
#define DTV_GEM_DMACFG_TXCOEN (1u << 11)		     /* TX checksum offload (unused) */
#define DTV_GEM_DMACFG_RXBS(bytes) (((uint32_t)(bytes) / 64u) << 16) /* RX buffer size */
#define DTV_GEM_DMACFG_ADDR64 (1u << 30)		     /* 64-bit addresses */

/* TSR, Transmit Status (M/eth_tx.hpp:27-37, L/macb.h:401-415). */
#define DTV_GEM_TSR_UBR (1u << 0)   /* Used bit read (RO) */
#define DTV_GEM_TSR_COL (1u << 1)   /* Collision occurred (RO) */
#define DTV_GEM_TSR_RLE (1u << 2)   /* Retry limit exceeded (RO) */
#define DTV_GEM_TSR_TGO (1u << 3)   /* Transmit go: a frame is being sent (RO) */
#define DTV_GEM_TSR_TFC (1u << 4)   /* TX frame corruption: a bus error (RO) */
#define DTV_GEM_TSR_COMP (1u << 5)  /* Transmit complete (RO) */
#define DTV_GEM_TSR_UND (1u << 6)   /* Transmit underrun (RO) */
#define DTV_GEM_TSR_HRESP (1u << 8) /* HRESP not OK (RO) */
#define DTV_GEM_TSR_ERRORS                                                                            \
	(DTV_GEM_TSR_COL | DTV_GEM_TSR_RLE | DTV_GEM_TSR_TFC | DTV_GEM_TSR_UND |                    \
	 DTV_GEM_TSR_HRESP)

/* RSR, Receive Status (L/macb.h:417-423; M/690-697 writes 0x0F back to clear). */
#define DTV_GEM_RSR_BNA (1u << 0)    /* Buffer not available: no free descriptor */
#define DTV_GEM_RSR_REC (1u << 1)    /* Frame received */
#define DTV_GEM_RSR_OVR (1u << 2)    /* Receive overrun */
#define DTV_GEM_RSR_HRESP (1u << 3)  /* HRESP not OK */
#define DTV_GEM_RSR_CLEAR 0x0Fu	    /* BNA, REC, OVR and HRESP, written back to clear */

/* ISR, IER, IDR, IMR: the same bits in the four (L/macb.h:427-449). */
#define DTV_GEM_ISR_MFD (1u << 0)    /* Management frame sent */
#define DTV_GEM_ISR_RCOMP (1u << 1)  /* Receive complete */
#define DTV_GEM_ISR_RXUBR (1u << 2)  /* RX used bit read */
#define DTV_GEM_ISR_TXUBR (1u << 3)  /* TX used bit read */
#define DTV_GEM_ISR_TUND (1u << 4)   /* TX buffer underrun */
#define DTV_GEM_ISR_RLE (1u << 5)    /* Retry limit exceeded or late collision */
#define DTV_GEM_ISR_TXERR (1u << 6)  /* TX frame corrupt */
#define DTV_GEM_ISR_TCOMP (1u << 7)  /* Transmit complete */
#define DTV_GEM_ISR_LINK (1u << 9)   /* Link pin change */
#define DTV_GEM_ISR_ROVR (1u << 10)  /* Receive overrun */
#define DTV_GEM_ISR_HRESP (1u << 11) /* HRESP not OK */
/* What the core takes as interrupts.  The link is polled, not signalled: the PHY's link pin
 * is not relied on, so ISR_LINK stays masked. */
#define DTV_GEM_IRQ_RX (DTV_GEM_ISR_RCOMP | DTV_GEM_ISR_ROVR | DTV_GEM_ISR_RXUBR)
#define DTV_GEM_IRQ_TX (DTV_GEM_ISR_TCOMP | DTV_GEM_ISR_TXUBR)
#define DTV_GEM_IRQ_ERR (DTV_GEM_ISR_TUND | DTV_GEM_ISR_RLE | DTV_GEM_ISR_TXERR |              \
			 DTV_GEM_ISR_HRESP)
#define DTV_GEM_IRQ_ALL (DTV_GEM_IRQ_RX | DTV_GEM_IRQ_TX | DTV_GEM_IRQ_ERR)
#define DTV_GEM_IRQ_NONE 0u

/* MAN, PHY Maintenance (M/292-293, M/310-311): one MDIO clause 22 frame, without preamble. */
#define DTV_GEM_MAN_DATA_MASK 0xFFFFu	  /* the 16 bits of data, 15:0 */
#define DTV_GEM_MAN_CODE (2u << 16)	  /* the code of IEEE 802.3, 10 */
#define DTV_GEM_MAN_REG(n) ((uint32_t)(n) << 18)  /* the PHY's register, 4:0 */
#define DTV_GEM_MAN_PHY(n) ((uint32_t)(n) << 23)  /* the PHY's address, 4:0 */
#define DTV_GEM_MAN_WRITE (1u << 28)	  /* opcode 01: a write */
#define DTV_GEM_MAN_READ (2u << 28)	  /* opcode 10: a read */
#define DTV_GEM_MAN_TAR (1u << 30)	  /* the frame is to be sent */

/* The design configuration registers. */
#define DTV_GEM_DCFG1_DBWDEF_SHIFT 21	   /* the default data bus width, 23:21 (M/84) */
#define DTV_GEM_DCFG1_DBWDEF_MASK (7u << DTV_GEM_DCFG1_DBWDEF_SHIFT)
#define DTV_GEM_DCFG6_ADDR64 (1u << 23)	   /* the DMA addresses 64 bits (M/1250) */
#define DTV_GEM_DCFG6_QPDC (1u << 28)	   /* queue priority (unused) */
#define DTV_GEM_MID_ARC_SHIFT 16	   /* the identity of the design, 31:16 (M/1182) */
#define DTV_GEM_MID_ARC_MASK 0xFFFFu
#define DTV_GEM_MID_GEM 0x0007u		   /* this GEM; 0x0002 is the MACB (M/1092) */
#define DTV_GEM_MID_MACB 0x0002u

/* ---- Descriptors (M/96-103, M/183-189, L/macb.h:896-900, 907-982) --------------------------------- */
/* One 64-bit descriptor is four words (L/macb.h:896-899): the address, the control, the high
 * word of the address and a word the design does not use.  The low two bits of the address
 * are not address. */
#define DTV_GEM_DESC_BYTES 16u
#define DTV_GEM_RX_USED (1u << 0)	     /* set: the descriptor is the CPU's, a frame is in */
#define DTV_GEM_RX_WRAP (1u << 1)	     /* the last descriptor of the ring */
#define DTV_GEM_RX_ADDR_MASK 0xFFFFFFFCu
#define DTV_GEM_TX_USED (1u << 31)	     /* set: the descriptor is the CPU's, free to fill */
#define DTV_GEM_TX_WRAP (1u << 30)	     /* the last descriptor of the ring */
#define DTV_GEM_TX_LAST (1u << 15)	     /* the last buffer of the frame */
#define DTV_GEM_TX_LEN_MASK 0x3FFFu	     /* the buffer's length, 13:0 */
#define DTV_GEM_RX_LEN_MASK 0x0FFFu	     /* the frame's length, 11:0 (L/macb.h:915-916) */
#define DTV_GEM_RX_SOF (1u << 14)	     /* start of frame */
#define DTV_GEM_RX_EOF (1u << 15)	     /* end of frame */
#define DTV_GEM_TX_ERR_RLE (1u << 29)	     /* retry limit exceeded, written back */
#define DTV_GEM_TX_ERR_UND (1u << 28)	     /* underrun, written back */
#define DTV_GEM_TX_ERR_EXH (1u << 27)	     /* buffers exhausted mid-frame, written back */
#define DTV_GEM_TX_ERR_LCO (1u << 26)	     /* late collision, written back */
#define DTV_GEM_TX_ERR_CSUM (7u << 20)	     /* checksum generation error, written back */
#define DTV_GEM_TX_ERRS                                                                            \
	(DTV_GEM_TX_ERR_RLE | DTV_GEM_TX_ERR_UND | DTV_GEM_TX_ERR_EXH | DTV_GEM_TX_ERR_LCO |      \
	 DTV_GEM_TX_ERR_CSUM)
/* clang-format on */

/* ---- The device, as the device tree and Malum describe it ------------------------------------ */

/* The PHY: a BCM54213PE in RGMII-ID, at MDIO address 1 on the Pi 5 and the Pi 500
 * (D/bcm2712-rpi-5-b.dts:199-210, ethernet-phy@1) and at 0 on a Compute Module 5
 * (bcm2712-rpi-cm5-cm5io.dts, ethernet-phy@0; Project Malum, pull request 51, MIT). */
#define DTV_GEM_PHY_ADDR 1u
#define DTV_GEM_PHY_ADDR_CM5 0u
/* Its reset line is RP1 GPIO 32, active low, asserted for 5 ms (the same node).  The core
 * does not touch a GPIO: ops->phy_reset does it, or does nothing. */
#define DTV_GEM_PHY_RESET_MS 5u

/* What NCFGR and DMACFG are programmed with (M/83-94, M/359-369, M/1249-1251). */
#define DTV_GEM_MDC_DIV 6u		  /* MDC = pclk / 128: 200 MHz gives 1.56 MHz (M/83) */
#define DTV_GEM_DBW_128 2u		  /* NCFGR.DBW of a 128-bit bus: DCFG1.DBWDEF is 4 (M/84) */
#define DTV_GEM_RX_OFFSET 2u		  /* NCFGR.RBOF: the frame starts 2 bytes in (M/34) */
#define DTV_GEM_AXI_PIPELINE 0x00010808u	  /* AMP: ar2r = 8, aw2w = 8, aw2b fill (M/1248) */
#define DTV_GEM_DMA_BURST_BEATS 16u	  /* DMACFG.FBLDO (M/89) */
#define DTV_GEM_DMA_RXBMS 3u		  /* DMACFG.RXBMS: the whole packet buffer (M/90) */

/*
 * Ring and buffer sizes.  One descriptor per frame on both rings.  A 2 KiB receive buffer
 * holds any frame the MAC accepts; a transmit buffer of 1536 bytes any frame of the Ethernet
 * MTU, a VLAN tag included.
 */
#define DTV_GEM_RX_DESCS 256u
#define DTV_GEM_TX_DESCS 256u
#define DTV_GEM_RX_BUFFER_BYTES 2048u
#define DTV_GEM_TX_BUFFER_BYTES 2048u
/*
 * The alignment the core asks of every DMA block: one cache line.  The GEM asks nothing of a
 * buffer's alignment (L/macb_main.c maps an sk_buff's data wherever it lies); a cache line is
 * what lets ops->clean and ops->invalidate work on a block by address and length without
 * touching a neighbour's bytes, since neither pool's buffer shares a line with the next.  A
 * power of two, as every allocator wants it: each buffer is a multiple of this, so a buffer
 * never straddles a line with its neighbour.
 */
/*
 * Ring allocation: 8 KiB size and 8 KiB alignment (power of two >= (256 + 1) * 16 = 4112
 * bytes, and a multiple of its alignment for C11 aligned_alloc), so each descriptor ring
 * plus its trailing parked descriptor stays within one 4 GiB bank and shares the single
 * RBQPH / TBQPH high word across queue 0 and parked queues 1..7 on 8 GB and 16 GB boards.
 */
#define DTV_GEM_RING_ALIGN 8192u
#define DTV_GEM_RING_ALLOC_BYTES 8192u
#define DTV_GEM_DMA_ALIGN 64u

#define DTV_GEM_ETH_HDR_BYTES 14u	/* destination, source and type */
#define DTV_GEM_MTU 1500u		/* the Ethernet's MTU: jumbo frames are refused */
/* Every length below is without the frame check sequence: NCFGR.DRFCS makes the MAC strip its
 * four bytes before it stores a received frame, and adds them to a sent one itself. */
#define DTV_GEM_MAX_FRAME_BYTES 1522u	/* 1500 + 14 + two VLAN tags: what the core sends */
#define DTV_GEM_MIN_FRAME_BYTES 14u	/* less than a header is not a frame */

/*
 * The bounds of the waits, in microseconds: each a bound of ours unless a source is named.
 * No wait runs for ever, and no busy loop turns longer than 1 ms, in start-up or out of it:
 * each wait watches at its step for the first millisecond, then sleeps in naps of its own
 * through ops->delay_us (dtv_gem.c, wait_reg).
 */
#define DTV_GEM_HALT_US 2000u	   /* the transmitter goes idle (M/1413 waits 2 ms) */
#define DTV_GEM_HALT_STEP_US 10u   /* as M/1413 polls it */
#define DTV_GEM_MDIO_US 20000u	   /* one MDIO frame: M/278-284 bounds it at 10 000 x 2 us */
#define DTV_GEM_MDIO_STEP_US 2u	   /* as M/ polls it: a frame takes a few of these */
#define DTV_GEM_PHY_RESET_US 150000u /* the PHY settles 150 ms after its reset (M/344) */

/* ---- The PHY ---------------------------------------------------------------------------------- */

/* The PHY's registers, clause 22 of IEEE 802.3 (M/1237-1239, M/371-376, link_state.hpp). */
#define DTV_GEM_PHY_BMCR 0u	  /* Basic Mode Control */
#define DTV_GEM_PHY_BMSR 1u	  /* Basic Mode Status */
#define DTV_GEM_PHY_ID1 2u	  /* Identifier 1: bits 22:4 of the Organizationally Unique ID */
#define DTV_GEM_PHY_ID2 3u	  /* Identifier 2 */
#define DTV_GEM_PHY_ANAR 4u	  /* Auto-Negotiation Advertisement */
#define DTV_GEM_PHY_ANLPAR 5u	  /* Auto-Negotiation Link Partner Ability */
#define DTV_GEM_PHY_ANER 6u	  /* Auto-Negotiation Expansion */
#define DTV_GEM_PHY_GBCR 9u	  /* 1000BASE-T Control */
#define DTV_GEM_PHY_GBSR 10u	  /* 1000BASE-T Status */
#define DTV_GEM_PHY_AUX_STATUS 0x19u /* Broadcom: Auxiliary Status Summary, the resolved link */

#define DTV_GEM_BMSR_LINK (1u << 2)     /* Link Status: 1 is up; latched low, so read twice */
#define DTV_GEM_BMSR_ANEGABLE (1u << 3) /* Auto-negotiation able */
#define DTV_GEM_BMSR_ANEGCOMPLETE (1u << 5) /* Auto-negotiation complete */
/* What M/1237-1239 writes: advertise 10/100, full and half (0x01E1), 1000 full (0x0300), then
 * restart auto-negotiation (0x1200: restart, auto-negotiation enabled). */
#define DTV_GEM_ANAR_10_100 0x01E1u
#define DTV_GEM_GBCR_1000 0x0300u
#define DTV_GEM_BMCR_RESTART 0x1200u
/* BCM54213PE Auxiliary Status Summary (register 0x19), bits 10:8: the highest common
 * denominator the auto-negotiation resolved (link_state.hpp:26-59). */
#define DTV_GEM_AUX_HCD_SHIFT 8
#define DTV_GEM_AUX_HCD_MASK 0x7u

/* The link, as the last poll read it. */
enum dtv_gem_speed {
	DTV_GEM_SPEED_NONE = 0, /* no link, or the PHY does not say */
	DTV_GEM_SPEED_10 = 10,
	DTV_GEM_SPEED_100 = 100,
	DTV_GEM_SPEED_1000 = 1000,
};

struct dtv_gem_link {
	bool up;
	enum dtv_gem_speed speed;
	bool full_duplex;
	bool fault; /* the PHY did not answer the poll */
};

/* ---- The transmit clock of RP1 ----------------------------------------------------------------- */

/*
 * The GEM's TXC comes from RP1's clock ETH (D/rp1.dtsi:1005-1009: "tx_clk" is RP1_CLK_ETH),
 * in the clock block at RP1 offset 0x18000 (D/rp1.dtsi:24-28).  RGMII runs that clock at
 * 125, 25 or 2.5 MHz for 1000, 100 or 10 Mbit/s (L/include/linux/phy.h:305-317).
 */
#define DTV_GEM_CLK_REG_BYTES 0x10038u /* the clock node's size (D/rp1.dtsi:26) */
#define DTV_GEM_CLK_ETH_CTRL 0x0064u	/* CLK_ETH_CTRL (L/clk-rp1.c:66) */
#define DTV_GEM_CLK_ETH_DIV_INT 0x0068u /* CLK_ETH_DIV_INT (L/clk-rp1.c:67) */
#define DTV_GEM_CLK_ENABLE (1u << 11)	 /* CTRL: the clock is on (L/clk-rp1.c:262) */
#define DTV_GEM_CLK_AUX_SEL 1u		 /* CTRL.SRC = 1: the parent is one of the aux list */
#define DTV_GEM_CLK_SRC_MASK 1u		 /* CTRL.SRC, the one bit clk_eth has (L/:1508) */
#define DTV_GEM_CLK_AUXSRC_SHIFT 5	 /* CTRL.AUXSRC: which aux parent, 9:5 (L/:263) */
#define DTV_GEM_CLK_AUXSRC_MASK (7u << DTV_GEM_CLK_AUXSRC_SHIFT)
#define DTV_GEM_CLK_ETH_PARENT_MHZ 125u /* the parent the firmware picks: pll_sys_sec (D/:53) */

/* ---- What the caller gives the core ------------------------------------------------------------ */

/*
 * The operations.  The offsets of the register functions are from the bases the caller
 * maps; none of them may block except delay_us, which sleeps.  What runs in a hard interrupt
 * calls only dtv_gem_interrupt().
 */
struct dtv_gem_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off);	      /* off from the GEM's base */
	void (*wr32)(void *ctx, uint32_t off, uint32_t val); /* 64-bit registers: low then high */
	uint32_t (*clk_rd32)(void *ctx, uint32_t off);	      /* off from the clock block's base */
	void (*clk_wr32)(void *ctx, uint32_t off, uint32_t val);
	/* A contiguous, zeroed block the device can reach: *bus is the address it is given. */
	void *(*dma_alloc)(void *ctx, size_t size, size_t align, uint64_t *bus);
	void (*dma_free)(void *ctx, void *va, size_t size);
	/*
	 * The cache of a block the device reads or wrote.  RAM is cached and RP1's masters are
	 * not coherent with the CPU's caches.  clean: after the CPU wrote, before the device
	 * reads; it also orders.  invalidate: before the CPU reads what the device wrote; it
	 * also orders.  A block mapped uncached needs neither, and the caller gives two empty
	 * functions.
	 */
	void (*clean)(void *ctx, const void *va, size_t len);
	void (*invalidate)(void *ctx, const void *va, size_t len);
	void (*delay_us)(void *ctx, uint32_t us); /* sleeps; never a busy loop over 1 ms */
	uint64_t (*now_us)(void *ctx);
	/* Assert the PHY's reset for DTV_GEM_PHY_RESET_US, then release it and wait for it to
	 * settle.  0 or an errno.  NULL when the caller has no hold on the line. */
	int (*phy_reset)(void *ctx);
	/*
	 * A frame the core received, FCS removed, at the start of data: the caller copies it
	 * into an mbuf and queues it to the stack.  Called from dtv_gem_poll, on the caller's
	 * thread.  The buffer is the core's until the call returns.
	 *
	 * zero copy: this is where a received buffer would be handed over for good and a fresh
	 * one asked for through a new operation, the way a zero-copy driver swaps mbuf clusters.
	 */
	void (*input)(void *ctx, const uint8_t *data, uint32_t len);
	/*
	 * One line of log, with its arguments already gathered.  The caller prints it as one
	 * line that starts with DTV_GEM_LOG_PREFIX and ends with a newline: the prefix is the
	 * caller's to add, so the core formats nothing twice and builds no buffer of its own.
	 * The core says each thing once and what repeats itself by decade.  Called from the
	 * caller's threads, never from a hard interrupt.  With no variadic log of its own, a
	 * caller gives this and its own vsnprintf-style printer; the host tests give a simple
	 * one over vprintf.
	 */
	void (*vlog)(void *ctx, const char *fmt, va_list ap)
	    __attribute__((format(printf, 2, 0)));
};

/* One DMA allocation: its CPU address, its address on the device's bus and its size. */
struct dtv_gem_dma {
	void *va;
	uint64_t bus;
	size_t size;
};

/* What the caller tells the core of the device when it attaches it. */
struct dtv_gem_config {
	uint8_t mac[6];  /* our address */
	bool promiscuous;	    /* start with every frame copied */
	/*
	 * The frequency, in hertz, of the parent of RP1's clock ETH: what the firmware's device
	 * tree assigns it, 125000000 (D/rp1.dtsi:53).  The core divides it for the RGMII rate
	 * of the link and writes nothing when it does not divide.  0 leaves the clock alone.
	 */
	uint32_t clk_parent_hz;
};

/* The counters, read with dtv_gem_stats: what a boot log and a bench look at. */
struct dtv_gem_stats {
	uint64_t rx_packets;	  /* frames handed to ops->input */
	uint64_t rx_bytes;
	uint64_t rx_dropped;	  /* no buffer, a frame too long, not one whole frame */
	uint64_t rx_overruns;	  /* RSR.OVR: the MAC had no descriptor in time */
	uint64_t rx_bna;	  /* RSR.BNA: the ring was full when a frame came */
	uint64_t tx_packets;	  /* frames the GEM reported sent */
	uint64_t tx_bytes;
	uint64_t tx_dropped;	  /* no descriptor free, the interface closed, a bad length */
	uint64_t tx_errors;	  /* the GEM refused or mangled a frame */
	uint64_t tx_restarts;	  /* TSTART re-rung after a doorbell missed while TGO was set */
	uint64_t bus_errors;	  /* HRESP: the bus did not answer a DMA transfer */
	uint64_t interrupts;	  /* the hard handler's calls */
	uint64_t polls;	  /* the thread's drains */
	uint32_t link_changes;	  /* the link came up or went down, or changed speed */
};

/* The core's state, owned by the caller and zeroed before dtv_gem_init. */
struct dtv_gem {
	const struct dtv_gem_ops *ops;
	void *ctx;

	/* What the device said of itself. */
	uint32_t module_id; /* the MID register */
	uint32_t dcfg1;
	uint32_t dcfg6;
	bool addr64;	/* the DMA addresses 64 bits */
	uint32_t phy_addr; /* where the PHY answered on MDIO: every frame goes there */

	/* The rings and their buffers. Each ring carries one extra parked descriptor at slot
	 * DTV_GEM_{RX,TX}_DESCS so secondary queues share RBQPH / TBQPH with queue 0. */
	struct dtv_gem_dma rx_ring;
	struct dtv_gem_dma tx_ring;
	struct dtv_gem_dma rx_buffers; /* DTV_GEM_RX_DESCS x DTV_GEM_RX_BUFFER_BYTES */
	struct dtv_gem_dma tx_buffers; /* DTV_GEM_TX_DESCS x DTV_GEM_TX_BUFFER_BYTES */
	/* The frequency of RP1's clock ETH as the firmware left its parent: what the divider
	 * of DTV_GEM_CLK_ETH_DIV_INT divides. */
	uint32_t clk_parent_hz;
	uint32_t rx_tail;		/* the next descriptor to look at, the CPU's */
	uint32_t rx_refill;		/* the next descriptor to give back to the GEM */
	uint32_t rx_free;		/* descriptors the GEM may fill */
	uint32_t tx_head;		/* the next descriptor to fill, the CPU's */
	uint32_t tx_tail;		/* the oldest the GEM has not returned */
	uint32_t tx_free;		/* descriptors free to fill */
	uint32_t tx_clean;		/* descriptors filled whose data is not cleaned yet */
	bool tx_kick_pending;		/* TSTART was written while TSR.TGO was set and may be lost */
	uint8_t mac[6];
	bool promiscuous; /* the stack asked for every frame: NCFGR.CAF */

	/* The link. */
	struct dtv_gem_link link;
	struct dtv_gem_link reported; /* what the caller was last told */
	bool link_dirty;		/* the link changed since the caller looked */
	uint64_t next_poll_us;

	/* The interrupt and the thread. */
	/* Written by the hard handler from any CPU and by the thread: atomics, never plain. */
	_Atomic uint32_t pending; /* the status the handler took, waiting for the poll */
	_Atomic uint32_t masked;  /* the interrupts the handler masked, 0 when none */
	bool interrupts_on;	/* the GEM's interrupts are enabled in the device */
	bool running;		/* the queues are started: dtv_gem_start was called */
	bool open;		/* the interface is open: frames may be sent */
	bool faulted;		/* a bus error stopped the queues: the next start resets */
	bool started;		/* dtv_gem_start succeeded once */

	struct dtv_gem_stats stats;
	uint64_t log_counts[8]; /* the rate limiting of what repeats */
};

/* ---- The core ---------------------------------------------------------------------------------- */

/*
 * Stop the controller and identify it.  The first thing done to a device the firmware may
 * have left running, its DMA aimed at memory that is ours now: receive and transmit off, a
 * bounded wait for the transmitter to go idle, every interrupt masked and every status bit
 * cleared, before anything else is read for its value.  May sleep: it runs on the driver's
 * thread.  0, DTV_GEM_ENODEV (nothing there, or not a GEM) or DTV_GEM_ETIMEDOUT (it would
 * not stop: nothing else is touched).
 */
int dtv_gem_quiesce(const struct dtv_gem_ops *ops, void *ctx);

/*
 * Bring the device up: the PHY reset, the identity, the descriptors and their buffers, the
 * MAC's address, the registers, and auto-negotiation started.  May sleep.  Nothing moves
 * until dtv_gem_start.  The caller zeroed *g and filled ops and ctx; cfg is read, not kept.
 */
int dtv_gem_init(struct dtv_gem *g, const struct dtv_gem_ops *ops, void *ctx,
		 const struct dtv_gem_config *cfg);

/* Start the queues and enable the interrupts; stop them.  May sleep.  0 or an errno. */
int dtv_gem_start(struct dtv_gem *g);
int dtv_gem_stop(struct dtv_gem *g);

/* Free the DMA memory of dtv_gem_init: the device is stopped first. */
void dtv_gem_release(struct dtv_gem *g);

/*
 * The hard handler, and the only function of the core that runs in one: it reads the status,
 * clears it, masks the sources and returns true when the thread must be woken.  It touches
 * registers and *g's two words of interrupt state only.  Called with the argument the
 * platform's handler receives besides the core.
 */
bool dtv_gem_interrupt(struct dtv_gem *g);

/*
 * What the thread does once woken: drains both rings with a budget, polls the link when its
 * second has come, and unmasks the interrupts.  Returns true when it did some work or when
 * something arrived meanwhile: the caller loops, and calls again.
 *
 * The thread's loop, which closes the race of a frame that arrives between the last look at
 * a ring and the unmask:
 *
 *   for (;;) {
 *       while (dtv_gem_poll(g)) { }
 *       if (dtv_gem_pending(g)) continue;   // a handler ran during or after the last poll
 *       sleep until dtv_gem_interrupt returns true or a second has passed;
 *   }
 *
 * An event is never lost because it is always in one of three places: set in the device with
 * its source unmasked (it raises the line, and the handler takes it), taken by the handler
 * into g->pending (the poll takes it from there), or already being drained.  The one window
 * left is a handler that runs after a poll's last look at g->pending and returns true just
 * as the thread decides to sleep: its bits are in g->pending with their source masked, so
 * the line stays low.  dtv_gem_pending is what the thread asks before sleeping.
 *
 * May sleep only through ops->input.
 */
bool dtv_gem_poll(struct dtv_gem *g);

/* True when a hard handler took an event the thread has not looked at yet: ask before
 * sleeping.  Safe from any thread; it reads one word atomically. */
bool dtv_gem_pending(struct dtv_gem *g);

/* Open and close the interface: frames are sent only while it is open.  0 or an errno. */
int dtv_gem_open(struct dtv_gem *g);
int dtv_gem_close(struct dtv_gem *g);

/*
 * Queue one frame.  data is the whole frame, FCS excluded, 14 to DTV_GEM_MAX_FRAME_BYTES
 * long; it is copied at once into the ring's buffer, cleaned for the device, and the GEM's
 * doorbell rung.  Called from the stack's thread, never from a hard interrupt; it does not
 * sleep.  0, or DTV_GEM_ENXIO (closed, or not running), DTV_GEM_EINVAL (a length the MAC
 * refuses), DTV_GEM_ENOMEM (the ring is full).
 *
 * zero copy: here a chain of mbufs would be described by as many descriptors, each cleaned
 * and given the address of its own segment, as eth_tx.hpp's scatter-gather path does.
 */
int dtv_gem_output(struct dtv_gem *g, const uint8_t *data, uint32_t len);

/*
 * The link as it is now: true when it changed since the last call, in which case *out is
 * filled and the caller reports it to the family.  The MAC and the transmit clock were
 * reconfigured by the poll that saw the change.
 */
bool dtv_gem_link_changed(struct dtv_gem *g, struct dtv_gem_link *out);

void dtv_gem_stats(const struct dtv_gem *g, struct dtv_gem_stats *out);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_GEM_H */
