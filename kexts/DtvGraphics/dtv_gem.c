/*
 * dtv_gem.c: the core of our driver of the Raspberry Pi 5's Ethernet, RP1's Cadence GEM and
 * the BCM54213PE PHY behind it.  See dtv_gem.h for the contract, the register map and the
 * sources (M/ is Malum's eth_rp1_macb.cpp, eth_tx.hpp and link_state.hpp at 95b707d, MIT,
 * Copyright (c) 2026 cam396; L/ is raspberrypi/linux rpi-6.18.y, GPL-2.0, read for how the
 * hardware behaves and never copied; D/ is its device tree).
 *
 * This file takes from Malum: the register values and the sequences of its bring-up
 * (eth_rp1_macb.cpp:1212-1261, 1212-1219 for the halt, 1234-1240 for the negotiation,
 * 1247-1273 for the DMA and the queues, 1275-1278 for the address and the hash), its
 * descriptor discipline (eth_rp1_macb.cpp:431-442: ctrl first, a barrier, then the address
 * that clears USED, 551-586: the receive walk, 220-257: the transmit reclaim) and its link
 * state machine (link_state.hpp:26-88).  What was changed: no ifnet, no zero copy, no
 * checksum offload, no polling thread; the state machine of the interrupt and the unmask is
 * ours, and the transmitter's clock is RP1's.
 *
 * Ported from Project Malum, malum-kext/eth_rp1_macb.cpp, eth_tx.hpp and link_state.hpp,
 * commit 95b707d, MIT License, Copyright (c) 2026 cam396.
 */

#include "dtv_gem.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "dtv_gem: the GEM's data structures are little-endian, and this core writes them as such"
#endif

/* clang-format off */
/* The budgets of one drain: what one call to dtv_gem_poll looks at at the very most. */
#define DTV_GEM_POLL_RX_BUDGET 64u	/* frames taken from the receive ring */
#define DTV_GEM_POLL_TX_BUDGET 64u	/* frames returned by the transmit ring */
#define DTV_GEM_LINK_POLL_US 1000000u	/* the link is polled once a second */
#define DTV_GEM_ALL_ONES 0xFFFFFFFFu	/* what an absent controller reads */

/* The slots of the log's rate limiting. */
enum {
	DTV_GEM_LOG_TX_ERR = 0,	/* a frame the GEM could not send */
	DTV_GEM_LOG_RX_DROP,	/* a frame dropped for want of a buffer */
	DTV_GEM_LOG_BUS_ERR,	/* an HRESP: the bus did not answer */
	DTV_GEM_LOG_OVERRUN,	/* a receive overrun */
	DTV_GEM_LOG_NO_BUFFER,	/* no descriptor to send with */
	DTV_GEM_LOG_RESTART,	/* the queues restarted after a fault */
	DTV_GEM_LOG_BAD_FRAME,	/* a frame that is not one whole frame */
	DTV_GEM_LOG_COUNT
};

/* clang-format on */
_Static_assert(DTV_GEM_LOG_COUNT <= 8u, "the rate limiting has eight slots");

static inline uint32_t lo32(uint64_t v)
{
	return (uint32_t)(v & 0xffffffffu);
}

static inline uint32_t hi32(uint64_t v)
{
	return (uint32_t)(v >> 32);
}

static inline uint32_t rd(const struct dtv_gem *g, uint32_t off)
{
	return g->ops->rd32(g->ctx, off);
}

static inline void wr(const struct dtv_gem *g, uint32_t off, uint32_t val)
{
	g->ops->wr32(g->ctx, off, val);
}

/*
 * The log goes to ops->vlog, which prints one line carrying DTV_GEM_LOG_PREFIX: the core
 * builds no string of its own and calls nothing of the C library to format one.
 */

/* Say a thing every time it happens: what happens once. */
static void say(struct dtv_gem *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void say(struct dtv_gem *g, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	g->ops->vlog(g->ctx, fmt, ap);
	va_end(ap);
}

/* True of the 1st, 10th, 100th... occurrence of a thing. */
static bool is_decade(uint64_t n)
{
	if (n == 0) {
		return false;
	}
	while (n >= 10 && n % 10 == 0) {
		n /= 10;
	}
	return n == 1;
}

/*
 * Say a thing the first time, then by decade (its 10th, 100th, 1000th occurrence): a boot
 * under load is not flooded.  `slot` names the thing.
 */
static void say_decade(struct dtv_gem *g, unsigned int slot, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void say_decade(struct dtv_gem *g, unsigned int slot, const char *fmt, ...)
{
	va_list ap;

	if (slot >= DTV_GEM_LOG_COUNT || !is_decade(++g->log_counts[slot])) {
		return;
	}
	va_start(ap, fmt);
	g->ops->vlog(g->ctx, fmt, ap);
	va_end(ap);
}

/* ---- Bounded waits ----------------------------------------------------------------------------- */

static inline uint64_t now_us(const struct dtv_gem *g)
{
	return g->ops->now_us(g->ctx);
}

/*
 * Wait until (register & mask) == want.  Bounded twice: by the clock, and by the number of
 * polls that delays of step_us fit in the bound, should the clock not move.  The delays go
 * through ops->delay_us, which sleeps.  A register that reads all ones says the controller is
 * gone from the bus: RP1 behind a link that dropped.
 *
 * No busy loop turns longer than a millisecond, anywhere: the first millisecond is watched
 * at the step the device asks for (2 us for an MDIO frame, which takes a few), and the rest
 * of the bound sleeps in DTV_GEM_WAIT_SLEEP_US naps.  A device that answers does so in the
 * first phase, as the bounds of ours assume; a device that does not costs the thread a
 * sleep and not a spin.
 */
#define DTV_GEM_WAIT_SPIN_US 1000u	/* watched at step_us: the time a device takes to answer */
#define DTV_GEM_WAIT_SLEEP_US 1000u /* then slept in naps of: a fault costs a sleep, not a spin */

static int wait_reg(const struct dtv_gem *g, uint32_t off, uint32_t mask, uint32_t want,
		    uint32_t timeout_us, uint32_t step_us)
{
	uint64_t start = now_us(g);
	uint32_t polls = timeout_us / step_us + 1u;
	uint32_t i;

	if (step_us == 0) {
		return DTV_GEM_EINVAL;
	}
	for (i = 0;; i++) {
		uint32_t v = rd(g, off);
		uint64_t elapsed = now_us(g) - start;

		if (v == DTV_GEM_ALL_ONES) {
			return DTV_GEM_ENODEV;
		}
		if ((v & mask) == want) {
			return DTV_GEM_OK;
		}
		if (i >= polls || elapsed >= timeout_us) {
			return DTV_GEM_ETIMEDOUT;
		}
		g->ops->delay_us(g->ctx, elapsed < DTV_GEM_WAIT_SPIN_US ? step_us : DTV_GEM_WAIT_SLEEP_US);
	}
}

/* The PHY management logic is idle (M/278-284: NSR bit 2, polled every 2 us). */
static int wait_mdio(struct dtv_gem *g)
{
	return wait_reg(g, DTV_GEM_NSR, DTV_GEM_NSR_IDLE, DTV_GEM_NSR_IDLE, DTV_GEM_MDIO_US,
			DTV_GEM_MDIO_STEP_US);
}

/* The transmitter is idle: no frame is being sent (M/1413: TSR.TGO, polled for 2 ms).  As
 * wait_mdio, it answers DTV_GEM_OK or an errno: every wait of the core answers that way, so
 * that no test of one can be read the wrong way round. */
static int wait_tx_idle(struct dtv_gem *g)
{
	return wait_reg(g, DTV_GEM_TSR, DTV_GEM_TSR_TGO, 0, DTV_GEM_HALT_US, DTV_GEM_HALT_STEP_US);
}

/* ---- MDIO: the PHY's registers (M/278-316) ------------------------------------------------------ */

static int mdio_xfer(struct dtv_gem *g, uint32_t frame, uint32_t *data)
{
	int rc;

	/* wait_mdio answers DTV_GEM_OK (0) or an errno: it is the errno that is the failure. */
	rc = wait_mdio(g);
	if (rc != DTV_GEM_OK) {
		return rc;
	}
	wr(g, DTV_GEM_MAN, frame | DTV_GEM_MAN_CODE | DTV_GEM_MAN_PHY(g->phy_addr) |
		     DTV_GEM_MAN_TAR);
	rc = wait_mdio(g);
	if (rc != DTV_GEM_OK) {
		return rc;
	}
	*data = rd(g, DTV_GEM_MAN) & DTV_GEM_MAN_DATA_MASK;
	return DTV_GEM_OK;
}

/* Read the PHY's register `reg`: its 16 bits, or -1 when it did not answer. */
static int mdio_read(struct dtv_gem *g, uint32_t reg)
{
	uint32_t data = 0;

	if (mdio_xfer(g, DTV_GEM_MAN_READ | DTV_GEM_MAN_REG(reg), &data) != DTV_GEM_OK) {
		return -1;
	}
	return (int)data;
}

/*
 * What an MDIO read answered, as a 16-bit word: -1 is a read that did not happen, and is
 * told from a value by mdio_ok().  Every read of a PHY register goes through these two, so
 * that a signed answer is never masked with an unsigned bit unchecked.
 */
static bool mdio_ok(int read)
{
	return read >= 0;
}

static uint16_t mdio_value(int read)
{
	return mdio_ok(read) ? (uint16_t)((uint32_t)read & 0xFFFFu) : 0u;
}

/* Write the PHY's register `reg`.  0 or DTV_GEM_ETIMEDOUT. */
static int mdio_write(struct dtv_gem *g, uint32_t reg, uint16_t val)
{
	uint32_t data = 0;

	return mdio_xfer(g, DTV_GEM_MAN_WRITE | DTV_GEM_MAN_REG(reg) | (uint32_t)val, &data);
}

/* ---- The halt: the first thing done to the device (M/1212-1219, M/1404-1420, L/:1248-1257) ------- */

/* The identity of the design, in bits 31:16 of the module ID (M/1182, M/1092). */
static uint32_t module_arc(uint32_t module_id)
{
	return (module_id >> DTV_GEM_MID_ARC_SHIFT) & DTV_GEM_MID_ARC_MASK;
}

/*
 * Stop a controller that may be running, the firmware's: the board booted over this Ethernet
 * and its DMA may still be aimed at memory that is ours now.  Nothing is programmed before
 * the queues are off, and the first write of all masks every interrupt:
 *   1. IDR = all: nothing of ours is woken by a status the firmware's driver left pending;
 *   2. RE off at once: the receive side fetches no descriptor of the firmware's ring again.
 *      Receive first, for it writes into memory: a frame in flight is cut, which is wanted;
 *   3. THALT: the transmitter stops after the frame on the wire, and a bounded wait for TGO
 *      to clear lets that frame end (M/1412-1414);
 *   4. TE off: the transmit side fetches no descriptor again either;
 *   5. the status registers written back to clear them, the interrupt status read away, and
 *      NCR read back: a write posted through PCIe is not delivered until a read of the same
 *      path has completed (M/541-545, M/1417).
 * MPE, the management port, keeps the value the firmware left: the PHY's MDIO does no DMA.
 *
 * Returns 0 when the queues are off; DTV_GEM_ETIMEDOUT when the transmitter did not go idle
 * in DTV_GEM_HALT_US: the queues are turned off all the same, for a firmware's DMA left
 * running is the worse evil, but the caller is told.
 */
int dtv_gem_quiesce(const struct dtv_gem_ops *ops, void *ctx)
{
	struct dtv_gem probe;
	uint32_t ncr;
	int rc;

	memset(&probe, 0, sizeof(probe));
	probe.ops = ops;
	probe.ctx = ctx;

	wr(&probe, DTV_GEM_IDR, 0xFFFFFFFFu);
	/* The identity is a read: harmless, and it says whether there is a GEM to stop.  A
	 * controller that is not there reads all ones; one that is not a GEM is not driven. */
	probe.module_id = rd(&probe, DTV_GEM_MID);
	if (module_arc(probe.module_id) != DTV_GEM_MID_GEM &&
	    module_arc(probe.module_id) != DTV_GEM_MID_MACB) {
		return DTV_GEM_ENODEV;
	}

	/* TSTART is a command and not a state: a write never carries it. */
	ncr = rd(&probe, DTV_GEM_NCR) & ~(DTV_GEM_NCR_RE | DTV_GEM_NCR_TSTART);
	wr(&probe, DTV_GEM_NCR, ncr);
	rc = DTV_GEM_OK;
	if ((ncr & DTV_GEM_NCR_TE) != 0) {
		wr(&probe, DTV_GEM_NCR, ncr | DTV_GEM_NCR_THALT);
		rc = wait_tx_idle(&probe);
	}
	wr(&probe, DTV_GEM_NCR, ncr & ~(DTV_GEM_NCR_TE | DTV_GEM_NCR_THALT));
	(void)rd(&probe, DTV_GEM_ISR);
	wr(&probe, DTV_GEM_TSR, DTV_GEM_TSR_UBR | DTV_GEM_TSR_COL | DTV_GEM_TSR_RLE |
				 DTV_GEM_TSR_TFC | DTV_GEM_TSR_COMP | DTV_GEM_TSR_UND |
				 DTV_GEM_TSR_HRESP);
	wr(&probe, DTV_GEM_RSR, DTV_GEM_RSR_CLEAR);
	(void)rd(&probe, DTV_GEM_NCR);
	return rc;
}
/* ---- The link (link_state.hpp:26-88) ----------------------------------------------------------- */

/*
 * Decode the BCM54213PE's Auxiliary Status Summary (register 0x19): bits 10:8 hold the
 * highest common denominator the auto-negotiation resolved.  The table is Malum's
 * (link_state.hpp:27-59), which notes it from the PHY's binding; the codes the table leaves
 * out (0 and 4) are no resolved link, and are refused here where Malum kept the last speed.
 */
static bool aux_decode(int aux, enum dtv_gem_speed *speed, bool *full_duplex)
{
	uint32_t hcd;

	if (!mdio_ok(aux)) {
		return false;
	}
	hcd = ((uint32_t)mdio_value(aux) >> DTV_GEM_AUX_HCD_SHIFT) & DTV_GEM_AUX_HCD_MASK;
	switch (hcd) {
	case 7:
		*speed = DTV_GEM_SPEED_1000;
		*full_duplex = true;
		return true;
	case 6:
		*speed = DTV_GEM_SPEED_1000;
		*full_duplex = false;
		return true;
	case 5:
		*speed = DTV_GEM_SPEED_100;
		*full_duplex = true;
		return true;
	case 3:
		*speed = DTV_GEM_SPEED_100;
		*full_duplex = false;
		return true;
	case 2:
		*speed = DTV_GEM_SPEED_10;
		*full_duplex = true;
		return true;
	case 1:
		*speed = DTV_GEM_SPEED_10;
		*full_duplex = false;
		return true;
	default:
		return false;
	}
}

/* What one poll of the PHY decided. */
enum dtv_gem_link_step {
	DTV_GEM_LINK_SAME = 0, /* as before: nothing to commit, nothing to reconfigure */
	DTV_GEM_LINK_CHANGED,  /* *next is the link now: commit it and reconfigure the MAC */
	DTV_GEM_LINK_UNSETTLED, /* the link is up and its speed is not resolved: keep the old
				 * state and ask again at the next poll */
};

/*
 * One poll of the PHY, as a pure step (link_state.hpp:64-88).  BMSR is read for its link bit
 * by the caller: twice, for the bit latches low (IEEE 802.3, link_state.hpp:3-4).  A PHY
 * that did not answer (phy_gone) is a fault: the link goes down and the last speed and
 * duplex are kept, so nothing is reconfigured on noise.  *next is always filled.
 */
static enum dtv_gem_link_step link_step(const struct dtv_gem_link *prev, int bmsr, int aux,
					bool phy_gone, struct dtv_gem_link *next)
{
	struct dtv_gem_link n = *prev;
	enum dtv_gem_speed speed = DTV_GEM_SPEED_NONE;
	bool full_duplex = false;
	bool up;

	if (bmsr < 0 || phy_gone) {
		n.up = false;
		n.fault = true;
		*next = n;
		return n.up == prev->up && n.fault == prev->fault ? DTV_GEM_LINK_SAME
								 : DTV_GEM_LINK_CHANGED;
	}
	n.fault = false;
	up = (mdio_value(bmsr) & DTV_GEM_BMSR_LINK) != 0;
	if (up && !aux_decode(aux, &speed, &full_duplex)) {
		/* The link bit is up and the PHY does not say at what speed: ask again at the
		 * next poll rather than guess a speed and reconfigure the MAC wrongly. */
		*next = *prev;
		return DTV_GEM_LINK_UNSETTLED;
	}
	if (up) {
		n.speed = speed;
		n.full_duplex = full_duplex;
	}
	n.up = up;
	*next = n;
	return n.up == prev->up && n.speed == prev->speed &&
		       n.full_duplex == prev->full_duplex && n.fault == prev->fault
		   ? DTV_GEM_LINK_SAME
		   : DTV_GEM_LINK_CHANGED;
}

/*
 * Whether the PHY is gone from the bus: its reads answer all ones.  One register alone does
 * not prove it, for a BMSR with every capability bit set is a live PHY's answer too; so a
 * read of all ones is confirmed on the identifier, which no PHY has as all ones (M/1228-1231
 * refuses a PHY whose two identifiers are).
 */
static bool phy_gone(struct dtv_gem *g, int bmsr)
{
	int id1;
	int id2;

	if (mdio_ok(bmsr) && mdio_value(bmsr) != 0xFFFFu) {
		return false;
	}
	id1 = mdio_read(g, DTV_GEM_PHY_ID1);
	id2 = mdio_read(g, DTV_GEM_PHY_ID2);
	return !mdio_ok(id1) || !mdio_ok(id2) || mdio_value(id1) == 0xFFFFu;
}

/* ---- The MAC for a link, and RP1's transmit clock ---------------------------------------------- */

/*
 * The frequency of the RGMII transmit clock for a link speed: 125, 25 or 2.5 MHz
 * (L/include/linux/phy.h:305-317, rgmii_clock).  0 for a speed RGMII does not have.
 */
static uint32_t rgmii_clock_hz(enum dtv_gem_speed speed)
{
	switch (speed) {
	case DTV_GEM_SPEED_10:
		return 2500000u;
	case DTV_GEM_SPEED_100:
		return 25000000u;
	case DTV_GEM_SPEED_1000:
		return 125000000u;
	default:
		return 0;
	}
}

/*
 * Divide RP1's clock ETH for a link speed.  The clock is the parent over DIV_INT, an integer
 * of 8 bits (L/clk-rp1.c:1465-1481: div_int_max is DIV_INT_8BIT_MAX, and clk_eth has no
 * fractional register).  Its parent as the device tree assigns it is 125 MHz
 * (D/rp1.dtsi:35,53: RP1_CLK_ETH's parent pll_sys_sec is assigned 125000000), and the three
 * RGMII rates divide it exactly: 125, 5 and 50.  What the parent really is read from the
 * clock's own registers at bring-up, and a parent that does not divide is not written.
 * Returns the divider, or 0 when this parent cannot make the rate.
 */
static uint32_t eth_clock_div(uint32_t parent_hz, enum dtv_gem_speed speed)
{
	uint32_t rate = rgmii_clock_hz(speed);

	if (rate == 0 || parent_hz == 0 || parent_hz % rate != 0) {
		return 0;
	}
	return parent_hz / rate;
}

/* ---- The rings and their descriptors ----------------------------------------------------------- */

/* One 64-bit descriptor: four words, the third the high word of the address (L/macb.h:896). */
struct dtv_gem_desc {
	volatile uint32_t addr;
	volatile uint32_t ctrl;
	volatile uint32_t addrh;
	volatile uint32_t resvd;
};

_Static_assert(sizeof(struct dtv_gem_desc) == DTV_GEM_DESC_BYTES, "a GEM descriptor is 16 bytes");
_Static_assert((DTV_GEM_RX_DESCS & (DTV_GEM_RX_DESCS - 1u)) == 0u, "a power of two");
_Static_assert((DTV_GEM_TX_DESCS & (DTV_GEM_TX_DESCS - 1u)) == 0u, "a power of two");
/* The largest frame the stack hands over is the MTU, the header and one VLAN tag: the FCS is
 * the MAC's to add and is never in the buffer. */
_Static_assert(DTV_GEM_MAX_FRAME_BYTES <= DTV_GEM_TX_BUFFER_BYTES, "a transmit buffer holds a frame");
/* A received frame is stored without its FCS (NCFGR.DRFCS), behind the two bytes of NCFGR.RBOF. */
_Static_assert(DTV_GEM_MAX_FRAME_BYTES + DTV_GEM_RX_OFFSET <= DTV_GEM_RX_BUFFER_BYTES,
	       "a receive buffer holds a frame");
_Static_assert(DTV_GEM_MAX_FRAME_BYTES <= DTV_GEM_RX_LEN_MASK, "the length fits its field");
_Static_assert((DTV_GEM_DMA_ALIGN & (DTV_GEM_DMA_ALIGN - 1u)) == 0u, "a power of two");
/* A buffer never shares a cache line with the next: clean and invalidate stay inside it. */
_Static_assert(DTV_GEM_RX_BUFFER_BYTES % DTV_GEM_DMA_ALIGN == 0u, "receive buffers on cache lines");
_Static_assert(DTV_GEM_TX_BUFFER_BYTES % DTV_GEM_DMA_ALIGN == 0u, "transmit buffers on cache lines");

static inline struct dtv_gem_desc *rx_desc(const struct dtv_gem *g, uint32_t i)
{
	return &((struct dtv_gem_desc *)g->rx_ring.va)[i & (DTV_GEM_RX_DESCS - 1u)];
}

static inline struct dtv_gem_desc *tx_desc(const struct dtv_gem *g, uint32_t i)
{
	return &((struct dtv_gem_desc *)g->tx_ring.va)[i & (DTV_GEM_TX_DESCS - 1u)];
}

static inline uint8_t *rx_buffer(const struct dtv_gem *g, uint32_t i)
{
	return (uint8_t *)g->rx_buffers.va + (size_t)(i & (DTV_GEM_RX_DESCS - 1u)) *
						 DTV_GEM_RX_BUFFER_BYTES;
}

static inline uint8_t *tx_buffer(const struct dtv_gem *g, uint32_t i)
{
	return (uint8_t *)g->tx_buffers.va + (size_t)(i & (DTV_GEM_TX_DESCS - 1u)) *
						 DTV_GEM_TX_BUFFER_BYTES;
}

static inline uint64_t rx_buffer_bus(const struct dtv_gem *g, uint32_t i)
{
	return g->rx_buffers.bus + (uint64_t)(i & (DTV_GEM_RX_DESCS - 1u)) * DTV_GEM_RX_BUFFER_BYTES;
}

static inline uint64_t tx_buffer_bus(const struct dtv_gem *g, uint32_t i)
{
	return g->tx_buffers.bus + (uint64_t)(i & (DTV_GEM_TX_DESCS - 1u)) * DTV_GEM_TX_BUFFER_BYTES;
}

/* The address the GEM is given for a buffer of ours: the bus address, the low bits clear. */
static inline uint32_t desc_addr_lo(uint64_t bus, uint32_t flags)
{
	return lo32(bus) | flags;
}

/*
 * Give receive descriptor i back to the GEM (eth_rp1_macb.cpp:431-442, L/macb_main.c:1588-1597).
 * The order is the device's requirement and not a preference: ctrl is zeroed first, then a
 * barrier, then the address word whose clearing of USED is what lets the GEM take the
 * descriptor.  Written the other way round, the GEM could take a descriptor whose ctrl still
 * holds the frame before.  With 64-bit descriptors the high word of the address goes first for
 * the same reason (L/macb_main.c:1277-1283).
 *
 * The buffer is the core's and the CPU never read it before the GEM writes: what the CPU's
 * cache holds for it is stale by definition once the GEM owns it, and it is invalidated before
 * the CPU reads a frame (rx_walk).  Nothing is cleaned here: the GEM only writes this buffer.
 */
static void rx_arm(struct dtv_gem *g, uint32_t i)
{
	struct dtv_gem_desc *d = rx_desc(g, i);
	uint64_t bus = rx_buffer_bus(g, i);
	uint32_t wrap = (i & (DTV_GEM_RX_DESCS - 1u)) == DTV_GEM_RX_DESCS - 1u ? DTV_GEM_RX_WRAP : 0u;

	d->ctrl = 0;
	d->addrh = hi32(bus);
	g->ops->clean(g->ctx, d, sizeof(*d)); /* orders ctrl and addrh before addr */
	d->addr = desc_addr_lo(bus, wrap);
	g->ops->clean(g->ctx, d, sizeof(*d));
	g->rx_free++;
}

/*
 * Mark transmit descriptor i as the CPU's and free (L/macb_main.c:1410-1413): USED set, and
 * WRAP on the last of the ring.  The GEM stops at a descriptor it does not own.
 */
static void tx_own(struct dtv_gem *g, uint32_t i)
{
	struct dtv_gem_desc *d = tx_desc(g, i);
	uint32_t wrap = (i & (DTV_GEM_TX_DESCS - 1u)) == DTV_GEM_TX_DESCS - 1u ? DTV_GEM_TX_WRAP : 0u;

	d->ctrl = DTV_GEM_TX_USED | wrap;
	g->ops->clean(g->ctx, d, sizeof(*d));
}

/*
 * Walk the receive ring, at most budget frames (L/macb_main.c:1640-1728, eth_rp1_macb.cpp:611-687).
 * Each descriptor is looked at as the hardware demands:
 *   - the address word is read after ops->invalidate: the GEM wrote USED into it, and the
 *     CPU's cache may hold the word without it;
 *   - a USED clear means the descriptor is still the GEM's: the ring is drained, stop;
 *   - a USED set means a frame is there, and ctrl is read after a second invalidate, for the
 *     GEM writes the frame's length and its SOF and EOF after it writes USED (L/:1668);
 *   - the frame's bytes are read only after the buffer is invalidated over its length.
 * A descriptor that is not one whole frame (no SOF and EOF together), or whose length is not
 * that of a frame, is dropped and given back: what the GEM wrote is not handed on.
 * Each frame is handed to ops->input, then its descriptor is armed again at once, so the
 * ring refills as it drains and never sits empty while the stack is slow.
 */
static uint32_t rx_walk(struct dtv_gem *g, uint32_t budget)
{
	uint32_t taken = 0;

	while (taken < budget) {
		uint32_t i = g->rx_tail;
		struct dtv_gem_desc *d = rx_desc(g, i);
		uint8_t *buffer = rx_buffer(g, i);
		uint32_t addr;
		uint32_t ctrl;
		uint32_t len;

		g->ops->invalidate(g->ctx, d, sizeof(*d));
		addr = d->addr;
		if ((addr & DTV_GEM_RX_USED) == 0) {
			break; /* the GEM's: nothing more has come */
		}
		g->ops->invalidate(g->ctx, d, sizeof(*d));
		ctrl = d->ctrl;
		g->rx_tail = (i + 1u) & (DTV_GEM_RX_DESCS - 1u);
		taken++;
		g->rx_free--;

		/*
		 * The length the GEM reports is the frame's without its FCS: NCFGR.DRFCS makes
		 * the MAC strip the four check bytes before it stores the frame (M/82, M/359, and
		 * M/632-663, which hands flen on as it is).  The frame sits DTV_GEM_RX_OFFSET
		 * bytes into the buffer, the RBOF of NCFGR (M/34, M/660).
		 */
		len = ctrl & DTV_GEM_RX_LEN_MASK;
		if ((ctrl & (DTV_GEM_RX_SOF | DTV_GEM_RX_EOF)) != (DTV_GEM_RX_SOF | DTV_GEM_RX_EOF) ||
		    len < DTV_GEM_ETH_HDR_BYTES || len > DTV_GEM_MAX_FRAME_BYTES ||
		    len > DTV_GEM_RX_BUFFER_BYTES - DTV_GEM_RX_OFFSET) {
			/* Not a frame to hand on.  Its bytes are not read: nothing to invalidate. */
			g->stats.rx_dropped++;
			say_decade(g, DTV_GEM_LOG_BAD_FRAME,
				   "a receive descriptor is not one whole frame (ctrl %#x), %llu dropped "
				   "in all",
				   ctrl, (unsigned long long)g->stats.rx_dropped);
			rx_arm(g, i);
			continue;
		}
		/* What the GEM wrote, from the frame's first byte to its last: read after this. */
		g->ops->invalidate(g->ctx, buffer + DTV_GEM_RX_OFFSET, len);
		g->ops->input(g->ctx, buffer + DTV_GEM_RX_OFFSET, len);
		g->stats.rx_packets++;
		g->stats.rx_bytes += len;
		rx_arm(g, i);
	}
	return taken;
}

/*
 * After a TSTART written while TSR.TGO was set, the Cadence GEM can ignore the doorbell and
 * stop at the descriptor before a newly queued frame.  Once the transmitter has stopped
 * (TSR.TGO clear), read TBQP (the descriptor it will read next) and ring TSTART again if it
 * is short of tx_head.  After Pectin, drivers/ethernet/eth_rp1_macb.cpp, commit 032a981
 * (MIT; originally Project Malum / Linux drivers/net/ethernet/cadence/macb_main.c).
 */
static void tx_restart(struct dtv_gem *g)
{
	uint32_t off;
	uint32_t next;

	if (!g->tx_kick_pending || (rd(g, DTV_GEM_TSR) & DTV_GEM_TSR_TGO) != 0u) {
		return;
	}
	g->tx_kick_pending = false;
	if (g->tx_head == g->tx_tail) {
		return;
	}
	off = rd(g, DTV_GEM_TBQP) - lo32(g->tx_ring.bus);
	next = (off / DTV_GEM_DESC_BYTES) & (DTV_GEM_TX_DESCS - 1u);
	if (next != g->tx_head) {
		wr(g, DTV_GEM_NCR, (rd(g, DTV_GEM_NCR) | DTV_GEM_NCR_TSTART) & ~DTV_GEM_NCR_THALT);
		(void)rd(g, DTV_GEM_NCR);
		g->stats.tx_restarts++;
	}
}

/*
 * Reclaim what the transmitter returned, at most budget frames (eth_tx.hpp:168-177,
 * eth_rp1_macb.cpp:551-586, L/macb_main.c:1360-1383).  A transmit descriptor the GEM owns
 * has USED clear; the GEM sets it when the frame is sent, or when it gave the frame up, and
 * writes the error bits beside it.  The order is the hardware's: the control word is read
 * after ops->invalidate, for the GEM wrote it.
 * A descriptor whose frame failed is counted, not resent: the stack's own retries are the
 * ones that count, and a frame the GEM refused is not its to send twice.
 */
static uint32_t tx_walk(struct dtv_gem *g, uint32_t budget)
{
	uint32_t reclaimed = 0;

	while (reclaimed < budget && g->tx_tail != g->tx_head) {
		uint32_t i = g->tx_tail;
		struct dtv_gem_desc *d = tx_desc(g, i);
		uint32_t ctrl;

		g->ops->invalidate(g->ctx, d, sizeof(*d));
		ctrl = d->ctrl;
		if ((ctrl & DTV_GEM_TX_USED) == 0) {
			break; /* still the GEM's */
		}
		if ((ctrl & DTV_GEM_TX_ERRS) != 0) {
			g->stats.tx_errors++;
			say_decade(g, DTV_GEM_LOG_TX_ERR,
				   "the GEM could not send a frame (ctrl %#x), %llu failed in all",
				   ctrl, (unsigned long long)g->stats.tx_errors);
		} else {
			g->stats.tx_packets++;
		}
		if ((ctrl & DTV_GEM_TX_ERRS) == 0) {
			g->stats.tx_bytes += ctrl & DTV_GEM_TX_LEN_MASK;
		}
		g->tx_tail = (i + 1u) & (DTV_GEM_TX_DESCS - 1u);
		g->tx_free++;
		reclaimed++;
	}
	return reclaimed;
}

/* ---- Bring-up (eth_rp1_macb.cpp:1146-1286) ------------------------------------------------------ */

/* Free everything dtv_gem_init allocated.  The device is stopped by the caller first. */
static void free_all(struct dtv_gem *g)
{
	if (g->tx_buffers.va != NULL) {
		g->ops->dma_free(g->ctx, g->tx_buffers.va, g->tx_buffers.size);
	}
	if (g->rx_buffers.va != NULL) {
		g->ops->dma_free(g->ctx, g->rx_buffers.va, g->rx_buffers.size);
	}
	if (g->tx_ring.va != NULL) {
		g->ops->dma_free(g->ctx, g->tx_ring.va, g->tx_ring.size);
	}
	if (g->rx_ring.va != NULL) {
		g->ops->dma_free(g->ctx, g->rx_ring.va, g->rx_ring.size);
	}
	memset(&g->rx_ring, 0, sizeof(g->rx_ring));
	memset(&g->tx_ring, 0, sizeof(g->tx_ring));
	memset(&g->rx_buffers, 0, sizeof(g->rx_buffers));
	memset(&g->tx_buffers, 0, sizeof(g->tx_buffers));
}

/* The value NCFGR takes for a link: Malum's apply_mac_link_config (M/358-369). */
static uint32_t ncfgr_for(const struct dtv_gem *g, const struct dtv_gem_link *link)
{
	uint32_t ncfgr = DTV_GEM_NCFGR_PAE | DTV_GEM_NCFGR_DRFCS | DTV_GEM_NCFGR_CLK(DTV_GEM_MDC_DIV) |
			 DTV_GEM_NCFGR_DBW(DTV_GEM_DBW_128) | DTV_GEM_NCFGR_DCPF |
			 DTV_GEM_NCFGR_RBOF(DTV_GEM_RX_OFFSET) | DTV_GEM_NCFGR_MTI |
			 DTV_GEM_NCFGR_BIG;

	/* No checksum offload on this route: NCFGR.RXCOEN stays clear, on purpose. */
	switch (link->speed) {
	case DTV_GEM_SPEED_1000:
		ncfgr |= DTV_GEM_NCFGR_GBE;
		break;
	case DTV_GEM_SPEED_100:
		ncfgr |= DTV_GEM_NCFGR_SPD;
		break;
	default:
		break; /* 10 Mbit/s, or no link: neither bit */
	}
	if (link->full_duplex) {
		ncfgr |= DTV_GEM_NCFGR_FD;
	}
	/* Copy all frames when the stack asked for promiscuous mode (M/366-367). */
	if (g->promiscuous) {
		ncfgr |= DTV_GEM_NCFGR_CAF;
	}
	return ncfgr;
}

/*
 * Program the MAC for a link: NCFGR, and RP1's clock ETH at the RGMII rate of its speed.
 * The clock is written only when its parent divides: an unwritable rate leaves the clock as
 * the firmware set it, which is 125 MHz, right for gigabit and wrong below (and said so).
 */
static void mac_config(struct dtv_gem *g, const struct dtv_gem_link *link)
{
	uint32_t rate;

	/* With the queues running, the MAC's speed is changed between two frames and never
	 * in the middle of one: the frame being sent would finish at the new speed (L/
	 * macb_main.c stops the transmit queue around its change, :936-985).  The wait is
	 * bounded, and a transmitter that will not go idle is changed all the same. */
	if (g->running && wait_tx_idle(g) != DTV_GEM_OK) {
		say(g, "the transmitter did not go idle for the link change: changed all the same");
	}
	wr(g, DTV_GEM_NCFGR, ncfgr_for(g, link));
	if (link->speed == DTV_GEM_SPEED_NONE) {
		return;
	}
	rate = eth_clock_div(g->clk_parent_hz, link->speed);
	if (rate != 0 && rate <= 0xFFu) {
		g->ops->clk_wr32(g->ctx, DTV_GEM_CLK_ETH_DIV_INT, rate);
	} else {
		say_decade(g, DTV_GEM_LOG_NO_BUFFER,
			   "RP1's clock ETH (%u Hz) cannot make the RGMII rate of %u Mbit/s: left as it "
			   "was",
			   g->clk_parent_hz, (unsigned int)link->speed);
	}
}

/*
 * The queues: the registers that make the rings live (M/1247-1273).  DMACFG is written
 * before the ring bases, as Malum does and as the order demands: ADDR64 decides how the GEM
 * reads a base address, so it must be in place first.
 */
static void program_queues(struct dtv_gem *g)
{
	uint32_t dmacfg = DTV_GEM_DMACFG_FBLDO(DTV_GEM_DMA_BURST_BEATS) |
			  DTV_GEM_DMACFG_RXBMS(DTV_GEM_DMA_RXBMS) | DTV_GEM_DMACFG_TXPBMS |
			  DTV_GEM_DMACFG_RXBS(DTV_GEM_RX_BUFFER_BYTES);

	/* ADDR64: the descriptors are the 16-byte ones, with a high word for the address
	 * (M/1250; L/macb.h:368).  dtv_gem_init made sure the design has it. */
	dmacfg |= DTV_GEM_DMACFG_ADDR64;
	/* No checksum offload: DMACFG.TXCOEN stays clear. */
	g->ops->wr32(g->ctx, DTV_GEM_AMP, DTV_GEM_AXI_PIPELINE);
	wr(g, DTV_GEM_DMACFG, dmacfg);
	/* All four base words, always (M/1256-1259): the high ones too, for the firmware left
	 * its own there and a 32-bit address has a high word of zero to write. */
	wr(g, DTV_GEM_RBQP, lo32(g->rx_ring.bus));
	wr(g, DTV_GEM_TBQP, lo32(g->tx_ring.bus));
	wr(g, DTV_GEM_RBQPH, hi32(g->rx_ring.bus));
	wr(g, DTV_GEM_TBQPH, hi32(g->tx_ring.bus));
}

static void poll_link(struct dtv_gem *g); /* the link poll of dtv_gem_poll, defined below */

/*
 * Park the queues the core does not use (M/1263-1273).  A GEM has up to three receive and as
 * many transmit queues; DCFG6 says in bits 2:0 and its queue bits which it has.  An unused
 * queue is given a ring of one descriptor of its own, never a share of queue 0's: a receive
 * one that is USED and WRAP (the GEM finds nothing to fill and stops) and a transmit one
 * that is USED and WRAP (it finds nothing to send).  Its interrupts are masked.
 *
 * Cadence GEM has ONE RBQPH shared by all RX queues and ONE TBQPH shared by all TX queues:
 * the parked RX descriptor sits at the tail of rx_ring (slot DTV_GEM_RX_DESCS) and the parked
 * TX descriptor at the tail of tx_ring (slot DTV_GEM_TX_DESCS), so each parked queue is
 * guaranteed to share its 32-bit high word with queue 0 even when rx_ring and tx_ring land in
 * different 4 GiB banks on 8 GB and 16 GB boards.
 */
static void park_queues(struct dtv_gem *g)
{
	struct dtv_gem_desc *rx_park;
	struct dtv_gem_desc *tx_park;
	uint64_t rx_park_bus = g->rx_ring.bus + (uint64_t)DTV_GEM_RX_DESCS * DTV_GEM_DESC_BYTES;
	uint64_t tx_park_bus = g->tx_ring.bus + (uint64_t)DTV_GEM_TX_DESCS * DTV_GEM_DESC_BYTES;
	uint32_t queues = g->dcfg6 & 0xFEu;
	uint32_t q;

	if (g->rx_ring.va == NULL || g->tx_ring.va == NULL) {
		return;
	}
	rx_park = &((struct dtv_gem_desc *)g->rx_ring.va)[DTV_GEM_RX_DESCS];
	tx_park = &((struct dtv_gem_desc *)g->tx_ring.va)[DTV_GEM_TX_DESCS];
	rx_park->ctrl = 0;
	rx_park->addrh = 0;
	rx_park->resvd = 0;
	rx_park->addr = DTV_GEM_RX_USED | DTV_GEM_RX_WRAP;
	g->ops->clean(g->ctx, rx_park, sizeof(*rx_park));

	tx_park->addr = 0;
	tx_park->addrh = 0;
	tx_park->resvd = 0;
	tx_park->ctrl = DTV_GEM_TX_USED | DTV_GEM_TX_WRAP;
	g->ops->clean(g->ctx, tx_park, sizeof(*tx_park));

	for (q = 1; q < 8; q++) {
		if ((queues & (1u << q)) != 0) {
			wr(g, DTV_GEM_RBQPQ(q - 1u), lo32(rx_park_bus));
			wr(g, DTV_GEM_TBQPQ(q - 1u), lo32(tx_park_bus));
			wr(g, DTV_GEM_IDRQ(q - 1u), 0xFFFFFFFFu);
		}
	}
}

void dtv_gem_release(struct dtv_gem *g)
{
	free_all(g);
}

/*
 * The PHY, at the address where one answers: the Pi 5's first, so that a Pi 5 makes the accesses
 * it always made (Project Malum, pull request 51).  An address without a PHY reads as all ones.
 */
static bool find_phy(struct dtv_gem *g, int *id1, int *id2)
{
	static const uint32_t addresses[] = {DTV_GEM_PHY_ADDR, DTV_GEM_PHY_ADDR_CM5};
	uint32_t i;

	for (i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
		g->phy_addr = addresses[i];
		*id1 = mdio_read(g, DTV_GEM_PHY_ID1);
		*id2 = mdio_read(g, DTV_GEM_PHY_ID2);
		if (mdio_ok(*id1) && mdio_ok(*id2) && (*id1 != 0xFFFF || *id2 != 0xFFFF)) {
			return true;
		}
	}
	return false;
}

int dtv_gem_init(struct dtv_gem *g, const struct dtv_gem_ops *ops, void *ctx,
		 const struct dtv_gem_config *cfg)
{
	int phy_id1;
	int phy_id2;
	int rc;
	uint32_t i;

	if (g == NULL || ops == NULL || cfg == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    ops->clk_rd32 == NULL || ops->clk_wr32 == NULL || ops->dma_alloc == NULL ||
	    ops->dma_free == NULL || ops->clean == NULL || ops->invalidate == NULL ||
	    ops->delay_us == NULL || ops->now_us == NULL || ops->input == NULL ||
	    ops->vlog == NULL) {
		return DTV_GEM_EINVAL;
	}
	g->ops = ops;
	g->ctx = ctx;

	/* The identity and the design: what this core needs to know before it programs. */
	g->module_id = rd(g, DTV_GEM_MID);
	if (module_arc(g->module_id) != DTV_GEM_MID_GEM &&
	    module_arc(g->module_id) != DTV_GEM_MID_MACB) {
		say(g, "no GEM here: the module ID reads %#x", g->module_id);
		return DTV_GEM_ENODEV;
	}
	g->dcfg1 = rd(g, DTV_GEM_DCFG1);
	g->dcfg6 = rd(g, DTV_GEM_DCFG6);
	/* The DMA addresses 64 bits: DCFG6 bit 23 (M/1250).  The core's descriptors are the
	 * 16-byte ones, with the high word of each address, so a design without it could not
	 * walk them: it is refused, not driven wrong. */
	g->addr64 = (g->dcfg6 & DTV_GEM_DCFG6_ADDR64) != 0;
	if (!g->addr64) {
		say(g, "this GEM addresses %u bits of DMA and its descriptors need 64: not driven",
		    32);
		return DTV_GEM_ENODEV;
	}
	g->clk_parent_hz = cfg->clk_parent_hz;
	memcpy(g->mac, cfg->mac, sizeof(g->mac));
	g->promiscuous = cfg->promiscuous; /* read by ncfgr_for, at the first mac_config below */

	/* The PHY: out of the reset the firmware may have left it in, and answering. */
	if (ops->phy_reset != NULL) {
		rc = ops->phy_reset(g->ctx);
		if (rc != 0) {
			say(g, "the PHY's reset failed (%d)", rc);
			return rc;
		}
	}
	/* MDIO needs the management port: the firmware left MPE on, and it is made sure of. */
	wr(g, DTV_GEM_NCR, DTV_GEM_NCR_MPE);
	wr(g, DTV_GEM_NCFGR, DTV_GEM_NCFGR_CLK(DTV_GEM_MDC_DIV) | DTV_GEM_NCFGR_DBW(DTV_GEM_DBW_128));
	if (!find_phy(g, &phy_id1, &phy_id2)) {
		say(g, "no PHY answers at MDIO %u nor %u (ID %#x:%#x)", DTV_GEM_PHY_ADDR,
		    DTV_GEM_PHY_ADDR_CM5, phy_id1 < 0 ? 0xFFFFu : (uint32_t)phy_id1,
		    phy_id2 < 0 ? 0xFFFFu : (uint32_t)phy_id2);
		return DTV_GEM_ENODEV;
	}

	/* The memory: four contiguous blocks. Each descriptor ring holds one extra parked
	 * descriptor at slot DTV_GEM_{RX,TX}_DESCS so secondary queues share RBQPH / TBQPH with
	 * queue 0; DTV_GEM_RING_ALLOC_BYTES / DTV_GEM_RING_ALIGN (8 KiB) prevents a ring from
	 * straddling a 4 GiB boundary and keeps size a multiple of align for aligned_alloc. */
	g->rx_ring.size = DTV_GEM_RING_ALLOC_BYTES;
	g->tx_ring.size = DTV_GEM_RING_ALLOC_BYTES;
	g->rx_buffers.size = DTV_GEM_RX_DESCS * DTV_GEM_RX_BUFFER_BYTES;
	g->tx_buffers.size = DTV_GEM_TX_DESCS * DTV_GEM_TX_BUFFER_BYTES;
	g->rx_ring.va = ops->dma_alloc(ctx, g->rx_ring.size, DTV_GEM_RING_ALIGN, &g->rx_ring.bus);
	g->tx_ring.va = ops->dma_alloc(ctx, g->tx_ring.size, DTV_GEM_RING_ALIGN, &g->tx_ring.bus);
	g->rx_buffers.va =
	    ops->dma_alloc(ctx, g->rx_buffers.size, DTV_GEM_DMA_ALIGN, &g->rx_buffers.bus);
	g->tx_buffers.va =
	    ops->dma_alloc(ctx, g->tx_buffers.size, DTV_GEM_DMA_ALIGN, &g->tx_buffers.bus);
	if (g->rx_ring.va == NULL || g->tx_ring.va == NULL || g->rx_buffers.va == NULL ||
	    g->tx_buffers.va == NULL) {
		say(g, "a DMA block could not be allocated");
		dtv_gem_release(g);
		return DTV_GEM_ENOMEM;
	}
	/* RBQPH and TBQPH hold one high 32-bit word per ring: a ring must not cross 4 GiB. */
	if (hi32(g->rx_ring.bus) != hi32(g->rx_ring.bus + g->rx_ring.size - 1u) ||
	    hi32(g->tx_ring.bus) != hi32(g->tx_ring.bus + g->tx_ring.size - 1u)) {
		say(g, "a descriptor ring crosses a 4 GiB boundary");
		dtv_gem_release(g);
		return DTV_GEM_ENOMEM;
	}

	/* Every descriptor is the CPU's to begin with: the receive ones are armed, which hands
	 * them to the GEM, and the transmit ones are marked free. */
	for (i = 0; i < DTV_GEM_RX_DESCS; i++) {
		rx_desc(g, i)->resvd = 0;
		rx_arm(g, i);
	}
	for (i = 0; i < DTV_GEM_TX_DESCS; i++) {
		tx_desc(g, i)->addr = 0;
		tx_desc(g, i)->addrh = 0;
		tx_desc(g, i)->resvd = 0;
		tx_own(g, i);
	}
	g->rx_tail = 0;
	g->rx_refill = 0;
	g->rx_free = DTV_GEM_RX_DESCS;
	g->tx_head = 0;
	g->tx_tail = 0;
	g->tx_free = DTV_GEM_TX_DESCS - 1u; /* one kept empty: full and empty told apart */

	program_queues(g);
	park_queues(g);

	/* Our address and the multicast hash: every hash bit set, so every multicast frame is
	 * copied and the stack's own filter decides (M/1275-1278). */
	wr(g, DTV_GEM_SA1B, (uint32_t)g->mac[0] | ((uint32_t)g->mac[1] << 8) |
				((uint32_t)g->mac[2] << 16) | ((uint32_t)g->mac[3] << 24));
	wr(g, DTV_GEM_SA1T, (uint32_t)g->mac[4] | ((uint32_t)g->mac[5] << 8));
	wr(g, DTV_GEM_HRB, 0xFFFFFFFFu);
	wr(g, DTV_GEM_HRT, 0xFFFFFFFFu);
	/* The PHY interface: RGMII (M/1218 writes USRIO = 1). */
	wr(g, DTV_GEM_USRIO, 1u);

	/* Advertise 10/100 both ways and 1000 full, and restart the negotiation: it takes more
	 * than 1.5 s after a reset, and the link poll follows it (M/1234-1239). */
	(void)mdio_write(g, DTV_GEM_PHY_ANAR, DTV_GEM_ANAR_10_100);
	(void)mdio_write(g, DTV_GEM_PHY_GBCR, DTV_GEM_GBCR_1000);
	(void)mdio_write(g, DTV_GEM_PHY_BMCR, DTV_GEM_BMCR_RESTART);

	/* No link known yet: the MAC is set for the gigabit default until the poll says. */
	g->link.up = false;
	g->link.speed = DTV_GEM_SPEED_1000;
	g->link.full_duplex = true;
	g->link.fault = false;
	g->reported = g->link;
	g->link_dirty = false;
	g->next_poll_us = now_us(g);
	mac_config(g, &g->link);
	(void)rd(g, DTV_GEM_NCR);

	say(g, "RP1 GEM %#x, DCFG1 %#x, DCFG6 %#x, PHY@%u ID %#x:%#x, %u x %u receive, %u x %u "
	       "transmit, 64-bit DMA",
	    g->module_id, g->dcfg1, g->dcfg6, g->phy_addr, (uint32_t)phy_id1, (uint32_t)phy_id2,
	    DTV_GEM_RX_DESCS, DTV_GEM_RX_BUFFER_BYTES, DTV_GEM_TX_DESCS, DTV_GEM_TX_BUFFER_BYTES);
	return DTV_GEM_OK;
}

/* ---- Start and stop --------------------------------------------------------------------------- */

/* Enable the interrupts the core takes (L/macb_main.c:976-978: IER last, after the rings). */
static void irq_enable(struct dtv_gem *g)
{
	wr(g, DTV_GEM_IER, DTV_GEM_IRQ_ALL);
	g->interrupts_on = true;
}

static void irq_disable(struct dtv_gem *g)
{
	wr(g, DTV_GEM_IDR, DTV_GEM_IRQ_ALL);
	g->interrupts_on = false;
}

/*
 * Start the queues (M/1347-1349: NCR = MPE | RE | TE).  A fault that stopped them is cleared
 * by stopping first: the rings are reprogrammed from where they stand.  Returns 0 or an errno.
 */
int dtv_gem_start(struct dtv_gem *g)
{
	if (g->ops == NULL) {
		return DTV_GEM_EINVAL;
	}
	if (g->faulted) {
		(void)dtv_gem_stop(g);
		/* The rings start over empty: every descriptor is the GEM's on receive and the
		 * CPU's on transmit, and the bases are written again. */
		g->rx_tail = 0;
		g->rx_refill = 0;
		g->tx_head = 0;
		g->tx_tail = 0;
		g->tx_free = DTV_GEM_TX_DESCS - 1u;
		g->tx_kick_pending = false;
		for (uint32_t i = 0; i < DTV_GEM_RX_DESCS; i++) {
			struct dtv_gem_desc *d = rx_desc(g, i);

			d->resvd = 0;
			d->ctrl = 0;
			d->addrh = hi32(rx_buffer_bus(g, i));
			g->ops->clean(g->ctx, d, sizeof(*d));
			d->addr = desc_addr_lo(rx_buffer_bus(g, i),
					       i == DTV_GEM_RX_DESCS - 1u ? DTV_GEM_RX_WRAP : 0u);
			g->ops->clean(g->ctx, d, sizeof(*d));
		}
		g->rx_free = DTV_GEM_RX_DESCS;
		for (uint32_t i = 0; i < DTV_GEM_TX_DESCS; i++) {
			tx_own(g, i);
		}
		program_queues(g);
		g->faulted = false;
		say_decade(g, DTV_GEM_LOG_RESTART, "the queues restarted after a fault: %llu times",
			   (unsigned long long)g->stats.link_changes);
	}
	wr(g, DTV_GEM_TSR, DTV_GEM_TSR_UBR | DTV_GEM_TSR_COL | DTV_GEM_TSR_RLE | DTV_GEM_TSR_TFC |
				 DTV_GEM_TSR_COMP | DTV_GEM_TSR_UND | DTV_GEM_TSR_HRESP);
	wr(g, DTV_GEM_RSR, DTV_GEM_RSR_CLEAR);
	(void)rd(g, DTV_GEM_ISR);
	wr(g, DTV_GEM_NCR, DTV_GEM_NCR_MPE | DTV_GEM_NCR_TXRX);
	g->running = true;
	g->started = true;
	irq_enable(g);
	return DTV_GEM_OK;
}

/* Stop the queues: the halt of dtv_gem_quiesce, without the identity (M/1404-1420). */
int dtv_gem_stop(struct dtv_gem *g)
{
	uint32_t ncr;

	if (g->ops == NULL) {
		return DTV_GEM_EINVAL;
	}
	irq_disable(g);
	ncr = rd(g, DTV_GEM_NCR) & ~(DTV_GEM_NCR_RE | DTV_GEM_NCR_TSTART);
	wr(g, DTV_GEM_NCR, ncr);
	if ((ncr & DTV_GEM_NCR_TE) != 0) {
		wr(g, DTV_GEM_NCR, ncr | DTV_GEM_NCR_THALT);
		if (wait_tx_idle(g) != DTV_GEM_OK) {
			say(g, "the transmitter did not go idle in %u us: stopped all the same",
			    DTV_GEM_HALT_US);
		}
	}
	wr(g, DTV_GEM_NCR, ncr & ~(DTV_GEM_NCR_TE | DTV_GEM_NCR_THALT));
	(void)rd(g, DTV_GEM_NCR);
	g->running = false;
	g->tx_kick_pending = false;
	atomic_store_explicit(&g->pending, 0u, memory_order_release);
	atomic_store_explicit(&g->masked, 0u, memory_order_release);
	return DTV_GEM_OK;
}

int dtv_gem_open(struct dtv_gem *g)
{
	if (g->ops == NULL || !g->started) {
		return DTV_GEM_ENXIO;
	}
	g->open = true;
	return DTV_GEM_OK;
}

int dtv_gem_close(struct dtv_gem *g)
{
	if (g->ops == NULL) {
		return DTV_GEM_EINVAL;
	}
	g->open = false;
	return DTV_GEM_OK;
}

/* ---- The interrupt and the poll ---------------------------------------------------------------- */

/*
 * The hard handler, and the only code of the core that runs in one.  It reads the status,
 * writes it back to clear it, masks the sources it took, and ORs them into g->pending with
 * one atomic instruction.  It touches registers, g->pending and g->masked and nothing else:
 * no log, no walk, no allocation.
 *
 * The line is level-triggered and the device's status is cleared here, so the line drops
 * and the handler is not re-entered for the same event; the sources stay masked until the
 * thread's poll lifts the mask.  Returns true when the thread must run dtv_gem_poll.
 *
 * g->pending is _Atomic because two contexts write it: this handler, from any CPU, and the
 * thread that takes it.  A plain read-then-clear would lose the bits of an interrupt that
 * lands between the two; atomic_exchange takes them without that window.
 */
bool dtv_gem_interrupt(struct dtv_gem *g)
{
	uint32_t status;

	if (g == NULL || g->ops == NULL || !g->interrupts_on) {
		return false;
	}
	status = rd(g, DTV_GEM_ISR) & DTV_GEM_IRQ_ALL;
	if (status == 0) {
		return false; /* not ours: a source the core does not take, or a stale line */
	}
	wr(g, DTV_GEM_ISR, status);
	wr(g, DTV_GEM_IDR, status);
	atomic_fetch_or_explicit(&g->pending, status, memory_order_acq_rel);
	atomic_fetch_or_explicit(&g->masked, status, memory_order_acq_rel);
	g->stats.interrupts++;
	return true;
}

/* What the thread has not looked at yet: the bits the handler took since the last poll. */
static uint32_t take_pending(struct dtv_gem *g)
{
	return atomic_exchange_explicit(&g->pending, 0u, memory_order_acq_rel);
}

/*
 * Lift the mask the hard handler laid.  An event that lands after the thread's last look at
 * a ring and before this unmask has no interrupt to wake anyone: the handler masked its
 * source, or it ran and its bits were taken already.  So the device's status is read once
 * more, after the mask is lifted, and anything set there is taken as if it had interrupted.
 *
 * Why no event is lost.  Every event is in exactly one of three places at any instant:
 *   1. set in the device's ISR, its source unmasked: it raises the line and the handler
 *      runs, putting it in g->pending;
 *   2. set in the device's ISR, its source masked: the handler put it in g->pending when
 *      it masked it, and the thread takes it;
 *   3. in g->pending: the thread takes it.
 * The order below is unmask, then read the status, then look at g->pending: an event of case
 * 2 that the handler took is in g->pending by the time the handler's fetch_or has completed,
 * which the atomic load below observes.  The caller is told there is work when either holds.
 *
 * Returns the status bits taken now; *more is set when g->pending holds bits too.
 */
static uint32_t unmask_and_take(struct dtv_gem *g, uint32_t *more)
{
	uint32_t status;

	atomic_store_explicit(&g->masked, 0u, memory_order_release);
	wr(g, DTV_GEM_IER, DTV_GEM_IRQ_ALL);
	status = rd(g, DTV_GEM_ISR) & DTV_GEM_IRQ_ALL;
	if (status != 0) {
		wr(g, DTV_GEM_ISR, status);
	}
	*more = atomic_load_explicit(&g->pending, memory_order_acquire);
	return status;
}

bool dtv_gem_poll(struct dtv_gem *g)
{
	uint32_t status;
	uint32_t did = 0;

	if (g == NULL || g->ops == NULL || !g->running) {
		return false;
	}
	g->stats.polls++;
	status = take_pending(g);
	if (status & DTV_GEM_IRQ_ERR) {
		/* A bus error: the GEM could not complete a DMA transfer.  The queues are
		 * stopped and started again by the next dtv_gem_start, for a descriptor the
		 * GEM stumbled on is not to be trusted. */
		if (status & DTV_GEM_ISR_HRESP) {
			g->faulted = true;
			g->stats.bus_errors++;
			say_decade(g, DTV_GEM_LOG_BUS_ERR,
				   "the bus did not answer a DMA transfer (HRESP): the queues stopped, "
				   "%llu times",
				   (unsigned long long)g->stats.bus_errors);
			(void)dtv_gem_stop(g);
			return true; /* the queues are stopped: the caller decides to restart */
		}
	}
	did += rx_walk(g, DTV_GEM_POLL_RX_BUDGET);
	did += tx_walk(g, DTV_GEM_POLL_TX_BUDGET);
	tx_restart(g);

	/* The receive side's troubles: cleared here, after the refill, so the GEM resumes at
	 * once (eth_rp1_macb.cpp:689-697). */
	status = rd(g, DTV_GEM_RSR);
	if ((status & DTV_GEM_RSR_CLEAR) != 0) {
		wr(g, DTV_GEM_RSR, status & DTV_GEM_RSR_CLEAR);
		g->stats.rx_overruns += (status & DTV_GEM_RSR_OVR) != 0 ? 1u : 0u;
		g->stats.rx_bna += (status & DTV_GEM_RSR_BNA) != 0 ? 1u : 0u;
		if ((status & DTV_GEM_RSR_OVR) != 0) {
			say_decade(g, DTV_GEM_LOG_OVERRUN, "a receive overrun: %llu in all",
				   (unsigned long long)g->stats.rx_overruns);
		}
	}

	/* The link, once a second. */
	if (now_us(g) >= g->next_poll_us) {
		g->next_poll_us = now_us(g) + DTV_GEM_LINK_POLL_US;
		poll_link(g);
	}

	/* Unmask, and take what came while masked.  The status read after the unmask is the
	 * second look the race needs; the pending word is looked at last, so that a handler
	 * that ran during this poll leaves its bits for the caller's next one. */
	{
		uint32_t more = 0;

		status = unmask_and_take(g, &more);
		if (status != 0) {
			/* Taken here as if it had interrupted: masked again so the line drops, and
			 * left for the next poll in g->pending. */
			wr(g, DTV_GEM_IDR, status);
			atomic_fetch_or_explicit(&g->pending, status, memory_order_acq_rel);
			atomic_fetch_or_explicit(&g->masked, status, memory_order_acq_rel);
			did++;
		}
		if (more != 0) {
			did++;
		}
	}
	return did != 0;
}

/*
 * Poll the PHY once (eth_rp1_macb.cpp:371-404).  BMSR is read twice: its link bit latches
 * low, and the first read clears the latch (link_state.hpp:3-4).  The auxiliary status is
 * read only when the link is up, for it says what the negotiation resolved.
 */
static void poll_link(struct dtv_gem *g)
{
	struct dtv_gem_link next;
	enum dtv_gem_link_step step;
	int bmsr;
	int aux = -1;

	(void)mdio_read(g, DTV_GEM_PHY_BMSR);
	bmsr = mdio_read(g, DTV_GEM_PHY_BMSR);
	if (mdio_ok(bmsr) && (mdio_value(bmsr) & DTV_GEM_BMSR_LINK) != 0) {
		aux = mdio_read(g, DTV_GEM_PHY_AUX_STATUS);
	}
	/* The link is committed whenever the step says it changed, fault included: a fault
	 * that begins while the link is already down changes no up/speed/duplex bit, and must
	 * still be recorded and said. */
	step = link_step(&g->link, bmsr, aux, phy_gone(g, bmsr), &next);
	if (step != DTV_GEM_LINK_CHANGED) {
		return;
	}
	mac_config(g, &next);
	g->link = next;
	g->link_dirty = true;
	g->stats.link_changes++;
	if (next.fault) {
		say(g, "the PHY does not answer: link down");
	} else if (next.up) {
		say(g, "link up: %u Mbit/s %s duplex", (unsigned int)next.speed,
		    next.full_duplex ? "full" : "half");
	} else {
		say(g, "link down");
	}
}

/* ---- Output ------------------------------------------------------------------------------------ */

/*
 * Queue one frame.  The caller is the stack's output path, on its own thread and never in a
 * hard interrupt.  The frame is copied into the descriptor's buffer at once, the copy cleaned
 * for the device, and the doorbell rung: the GEM starts when it sees a descriptor it owns,
 * and TSTART is what tells it to look (eth_rp1_macb.cpp:854-910).
 *
 * zero copy: here the mbuf chain's segments would each take a descriptor, cleaned in place,
 * the last one flagged LAST, as eth_tx.hpp's scatter-gather path does.
 */
int dtv_gem_output(struct dtv_gem *g, const uint8_t *data, uint32_t len)
{
	struct dtv_gem_desc *d;
	uint8_t *buffer;
	uint32_t i;
	uint32_t wrap;

	if (g == NULL || g->ops == NULL) {
		return DTV_GEM_EINVAL;
	}
	if (!g->open || !g->running) {
		g->stats.tx_dropped++;
		return DTV_GEM_ENXIO;
	}
	if (data == NULL || len < DTV_GEM_ETH_HDR_BYTES || len > DTV_GEM_MAX_FRAME_BYTES) {
		g->stats.tx_dropped++;
		return DTV_GEM_EINVAL;
	}
	/* Reclaim in the output path too: a ring that fills between two polls is drained
	 * here, where the stack is waiting for room (eth_rp1_macb.cpp:790-791). */
	(void)tx_walk(g, DTV_GEM_POLL_TX_BUDGET);
	if (g->tx_free == 0) {
		tx_restart(g);
		g->stats.tx_dropped++;
		say_decade(g, DTV_GEM_LOG_NO_BUFFER, "the transmit ring is full: %llu frames dropped",
			   (unsigned long long)g->stats.tx_dropped);
		return DTV_GEM_ENOMEM;
	}

	i = g->tx_head;
	d = tx_desc(g, i);
	buffer = tx_buffer(g, i);
	wrap = (i & (DTV_GEM_TX_DESCS - 1u)) == DTV_GEM_TX_DESCS - 1u ? DTV_GEM_TX_WRAP : 0u;

	/* The buffer first, then the descriptor that gives it to the GEM: the clean of the
	 * buffer orders its bytes before the clean of the descriptor's own words. */
	memcpy(buffer, data, len);
	g->ops->clean(g->ctx, buffer, len);
	d->addr = desc_addr_lo(tx_buffer_bus(g, i), 0u);
	d->addrh = hi32(tx_buffer_bus(g, i));
	d->resvd = 0;
	g->ops->clean(g->ctx, d, sizeof(*d));
	/* USED clear hands the descriptor to the GEM: written last, after everything it reads. */
	d->ctrl = (len & DTV_GEM_TX_LEN_MASK) | DTV_GEM_TX_LAST | wrap;
	g->ops->clean(g->ctx, d, sizeof(*d));

	g->tx_head = (i + 1u) & (DTV_GEM_TX_DESCS - 1u);
	g->tx_free--;

	/* The doorbell: TSTART is a command, and the write is read back so that it is delivered
	 * before the function returns (eth_rp1_macb.cpp:541-547).  The GEM can ignore TSTART
	 * written while TSR.TGO is set; note it so tx_restart can ring again once the
	 * transmitter stops (Pectin, commit 032a981, MIT). */
	if ((rd(g, DTV_GEM_TSR) & DTV_GEM_TSR_TGO) != 0u) {
		g->tx_kick_pending = true;
	}
	wr(g, DTV_GEM_NCR, (rd(g, DTV_GEM_NCR) | DTV_GEM_NCR_TSTART) & ~DTV_GEM_NCR_THALT);
	(void)rd(g, DTV_GEM_NCR);
	return DTV_GEM_OK;
}

bool dtv_gem_pending(struct dtv_gem *g)
{
	if (g == NULL) {
		return false;
	}
	return atomic_load_explicit(&g->pending, memory_order_acquire) != 0;
}

bool dtv_gem_link_changed(struct dtv_gem *g, struct dtv_gem_link *out)
{
	if (g == NULL || out == NULL) {
		return false;
	}
	if (!g->link_dirty) {
		return false;
	}
	g->reported = g->link;
	g->link_dirty = false;
	*out = g->reported;
	return true;
}

void dtv_gem_stats(const struct dtv_gem *g, struct dtv_gem_stats *out)
{
	if (g == NULL || out == NULL) {
		return;
	}
	*out = g->stats;
}
