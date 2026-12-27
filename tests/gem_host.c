/*
 * A fake RP1 Cadence GEM and BCM54213PE PHY, for a test of kexts/DtvGraphics/dtv_gem.c on
 * the host: QEMU models neither RP1 nor its Ethernet.  Built and run by tests/test_gem.py,
 * which compiles this file with dtv_gem.c included, under ASan and UBSan.
 *
 * The fake answers the registers the core uses with the semantics the hardware has, and
 * walks both descriptor rings itself the way the GEM does: one descriptor at a time, from
 * the base register, stopping at a descriptor whose ownership bit says it is not its own,
 * and wrapping at the one flagged WRAP.  It is strict on purpose and fails the test when the
 * core does what a real device refuses or what would be a bug on the board:
 *
 *   - a register touched before the queues were stopped (the firmware's DMA still running);
 *   - a descriptor written in the wrong order (the address that hands it over before the
 *     words it depends on), or one handed over without its data cleaned;
 *   - a receive buffer read by the CPU without being invalidated since the GEM wrote it;
 *   - a ring whose WRAP is not where the base register's walk needs it, a frame that does
 *     not start with SOF or end with EOF, a frame longer than its buffer;
 *   - an MDIO frame issued while the management logic is busy, or one for another PHY;
 *   - a wait that spins longer than 1 ms without sleeping, or any wait that runs for ever;
 *   - a log line without the prefix, or a repeated one more often than by decade;
 *   - anything but dtv_gem_interrupt run from the hard handler's context.
 *
 * The cache is modelled as two views of every DMA block: what the CPU wrote and what the
 * device would see.  ops->clean publishes CPU writes to the device's view; ops->invalidate
 * discards the CPU's view so that its next read sees the device's.  The device reads only
 * what was cleaned to it, and the CPU reads only what was invalidated for it: reading
 * neither is what the test catches.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_gem.c"

#define F_ALL_ONES 0xFFFFFFFFu
#define F_REG_WORDS (DTV_GEM_REG_BYTES / 4u)
#define F_CLK_WORDS (DTV_GEM_CLK_REG_BYTES / 4u)
#define F_IRQ_VEC 6u
#define F_LOG_MAX 64 /* the log lines the fake keeps and checks */
#define F_LOG_LEN 256
#define F_DMA_BLOCKS 8
#define F_RING_GUARD (4u * DTV_GEM_RX_DESCS) /* a walk may not take more descriptors */
/*
 * What the fake PHY answers to a read of its identifier.  Arbitrary: the BCM54213PE's exact
 * ID registers were not sourced (no datasheet read; Malum logs them and checks nothing, and
 * the core does the same), so the fake only needs values that are neither all ones nor zero,
 * which are what "no PHY" reads as.  Not a hardware fact.
 */
#define F_PHY_ID1 0x014Du /* stand-in: any value the core must accept */
#define F_PHY_ID2 0x542Du /* stand-in */

/* ---- What the test checks ---------------------------------------------------------------------- */

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/*
 * What a real device refuses, or what would be a bug: the test fails.  The last message is
 * kept, so that a scenario can check which rule bit.
 *
 * A scenario that takes a rule away from the core on purpose (the cache rules) expects the
 * device to refuse: it sets g_strict_expected, and what is refused then is counted as
 * expected, and the scenario checks that something was.  Anything refused outside that is a
 * failure.
 */
static char g_last_strict[F_LOG_LEN];
static bool g_strict_expected;
static unsigned int g_strict_caught;

static void strict(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void strict(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(g_last_strict, sizeof(g_last_strict), fmt, ap);
	va_end(ap);
	if (g_strict_expected) {
		g_strict_caught++;
		return;
	}
	failures++;
	printf("FAIL strict: %s\n", g_last_strict);
}

/* ---- A DMA block and its two views ------------------------------------------------------------- */

struct f_block {
	uint8_t *cpu;   /* what the CPU sees: the pointer the core was given */
	uint8_t *dev;   /* what the device sees: what was cleaned to it */
	bool *fresh;    /* per byte: the CPU's copy is as new as the device's */
	bool *pub;      /* per byte: the device's copy is as new as the CPU's */
	size_t size;
	bool ring_rx;   /* the receive ring: walked by the GEM */
	bool ring_tx;   /* the transmit ring: walked by the GEM */
	bool pool;      /* a buffer pool of the core's */
	int kind;       /* which allocation this is */
};

enum {
	F_BLK_NONE = 0,
	F_BLK_RX_RING,
	F_BLK_TX_RING,
	F_BLK_RX_BUF,
	F_BLK_TX_BUF,
	F_BLK_PARK,
	F_BLK_OTHER
};

/* ---- The device ------------------------------------------------------------------------------- */

struct f_pkt {
	uint8_t bytes[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t len;
	bool corrupt; /* the GEM fails to send this one: an underrun, written back */
};

struct f_gem {
	uint32_t reg[F_REG_WORDS];
	uint32_t clk[F_CLK_WORDS];
	struct f_block blocks[F_DMA_BLOCKS];
	int nblocks;

	/* The PHY. */
	uint16_t phy_reg[32];
	bool link_up;
	bool bmsr_latched;   /* the link went down and BMSR has not been read since */
	uint32_t link_speed; /* Mbit/s: 10, 100 or 1000 */
	bool link_fdx;
	bool phy_powerdown;
	uint32_t aneg_restart_writes;
	bool mdio_busy;
	bool mdio_stall; /* the management logic never goes idle again */
	bool phy_gone;   /* every MDIO read returns all ones: no PHY on the bus */
	uint32_t phy_at; /* the address the board has its PHY at: 1, or 0 on a Compute Module 5 */
	uint32_t phy_strays; /* frames for an address where there is none */

	/* What the firmware left: the device is running when the core first meets it. */
	bool firmware_running;
	uint32_t firmware_ncr;
	uint32_t firmware_rbqp;
	bool firmware_rx_in_flight; /* a frame is being DMA'd into the firmware's buffer */
	bool firmware_seen_stop;    /* the queues were seen stopped, as the core's first act */

	/* The walk of a ring, checked descriptor by descriptor. */
	uint64_t rx_cursor; /* the GEM's own place in the receive ring: a bus address */
	bool rx_cursor_valid;
	uint64_t tx_cursor; /* the same for the transmit ring */
	bool tx_cursor_valid;
	uint32_t rx_walks;
	uint32_t tx_walks;
	uint32_t rx_wraps;
	uint32_t tx_wraps;
	bool rx_ring_wrap_bad;
	bool tx_ring_wrap_bad;
	bool walk_ran; /* the device walked a ring: a doorbell or a start happened */

	/* The frames. */
	struct f_pkt tx_sent[4u * DTV_GEM_TX_DESCS];
	uint32_t tx_sent_count;
	struct f_pkt tx_failed[4u * DTV_GEM_TX_DESCS];
	uint32_t tx_failed_count;
	uint8_t rx_queue[8u * DTV_GEM_RX_DESCS][DTV_GEM_MAX_FRAME_BYTES];
	uint32_t rx_queue_len[8u * DTV_GEM_RX_DESCS];
	uint32_t rx_queue_head;
	uint32_t rx_queue_tail;
	uint32_t rx_frames_delivered;
	bool rx_fail_next; /* the next frame is written without SOF: not one whole frame */
	bool rx_overrun_pending; /* RSR.OVR is set: the MAC had no descriptor in time */
	bool tx_fail_next;	/* the next frame the GEM sends fails: an underrun */
	bool tx_busy;		/* a frame is going out on a slow link: the GEM sends nothing */
	bool tx_hold_on_wire;	/* start one frame with TSR.TGO set and wait for f_tx_complete_one */
	uint32_t tx_ignored_tstarts; /* TSTART writes ignored while TSR.TGO was set */
	bool clean_disabled;	/* the cache rules, taken away: clean does nothing */
	/* The unmask race: the next write of IER delivers this frame first. */
	bool race_on_unmask;
	uint8_t race_frame[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t race_frame_len;
	uint32_t race_deliveries;
	bool race_line_after_delivery; /* was the line high once the frame had landed? */
	bool invalidate_disabled; /* the same: invalidate does nothing */

	/* The strictness bookkeeping. */
	bool in_hard_interrupt;
	bool queues_stopped;
	bool ever_started;
	uint32_t max_spin_us; /* the longest run of now_us calls without a delay */
	uint64_t spin_since_delay_us;
	uint64_t now;
	uint64_t delay_total_us;
	uint32_t delay_calls;
	bool clock_frozen; /* now_us never advances: the waits must still end */
	bool regs_read_before_stop;
	bool log_bad_prefix;
	char log_lines[F_LOG_MAX][F_LOG_LEN];
	uint32_t log_count;
	uint32_t log_repeat_fail;
	uint32_t irq_registrations;
	uint32_t irq_rearms;
	bool irq_level;
	int phy_resets;
	int phy_reset_rc;
	bool device_absent; /* every register reads all ones */
	bool mid_override;
	uint32_t mid_value;
	bool dcfg6_override;
	uint32_t dcfg6_value;
	int alloc_fail_at; /* the allocation of this index fails: -1 for none */
	int alloc_count;
	uint64_t dma_offset; /* what an RP1 bus master adds to a CPU physical address */

	/* The core and what it was given. */
	struct dtv_gem gem;
	struct dtv_gem_ops ops;
	struct dtv_gem_config cfg;
	bool inited;
	bool input_seen;
	uint8_t input_last[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t input_last_len;
	uint32_t input_count;
	uint64_t input_bytes;
	bool input_fail; /* set when a delivered frame did not match what the wire carried */
};

static struct f_gem G;

/* ---- Time, and the rule of the 1 ms busy loop -------------------------------------------------- */

/* Forward: the spin accounting, defined below the time functions. */
static void f_spin(void);

static uint64_t f_now_us(void *ctx)
{
	struct f_gem *f = ctx;

	(void)f;
	f_spin();
	if (G.clock_frozen) {
		return G.now;
	}
	return ++G.now;
}

static void f_delay_us(void *ctx, uint32_t us)
{
	struct f_gem *f = ctx;

	(void)f;
	/* A delay is a sleep: whatever was spun before it is over. */
	if (G.spin_since_delay_us > G.max_spin_us) {
		G.max_spin_us = (uint32_t)G.spin_since_delay_us;
	}
	G.spin_since_delay_us = 0;
	G.now += us + 1u;
	G.delay_total_us += us;
	G.delay_calls++;
}

/* Every look at the clock is a spin of one microsecond: a wait that looks more than a
 * thousand times without sleeping breaks the rule. */
static void f_spin(void)
{
	G.spin_since_delay_us++;
	if (G.spin_since_delay_us > 1000u) {
		strict("a busy loop of more than 1 ms without a sleep (%llu us)",
		       (unsigned long long)G.spin_since_delay_us);
		G.spin_since_delay_us = 0;
	}
}

/* ---- DMA memory and its two views -------------------------------------------------------------- */

/*
 * A block has what the CPU wrote and what the device has seen.  pub[i]: the device's copy of
 * byte i is as new as the CPU's (the CPU cleaned it).  fresh[i]: the CPU's copy of byte i is
 * as new as the device's (the CPU invalidated it since the device's last write).  The two
 * copies are kept apart for the descriptor words, which is where a stale read matters; for
 * bulk data the CPU's pointer is the one buffer and the device writes straight into it, with
 * the flags recording who wrote last.
 */
static struct f_block *f_block_of(const void *va, size_t len, const char *who, const char *what)
{
	const uint8_t *p = (const uint8_t *)va;
	size_t i;

	for (i = 0; i < (size_t)G.nblocks; i++) {
		struct f_block *b = &G.blocks[i];

		if (b->cpu != NULL && p >= b->cpu && p + len <= b->cpu + b->size) {
			return b;
		}
	}
	strict("%s: %s of %zu bytes at %p is in no DMA block", who, what, len, va);
	return NULL;
}

static size_t f_off(const struct f_block *b, const void *va)
{
	return (size_t)((const uint8_t *)va - b->cpu);
}

static void *f_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	struct f_gem *f = ctx;
	struct f_block *b;
	int i = G.alloc_count++;

	(void)f;
	if (G.alloc_fail_at == i || G.nblocks >= F_DMA_BLOCKS) {
		return NULL;
	}
	b = &G.blocks[G.nblocks];
	memset(b, 0, sizeof(*b));
	/* As every allocator does: the alignment is a power of two, and the size a multiple of
	 * it (C11's aligned_alloc; the kernel's allocator wants no less).  A core that asks
	 * otherwise is asking what it may not get. */
	if (align == 0 || (align & (align - 1u)) != 0 || align < sizeof(void *)) {
		strict("a DMA block of %zu bytes asked an alignment of %zu: not a power of two",
		       size, align);
		return NULL;
	}
	if (size % align != 0) {
		strict("a DMA block of %zu bytes asked an alignment of %zu: the size is not a "
		       "multiple of it",
		       size, align);
		return NULL;
	}
	b->cpu = aligned_alloc(align, size);
	if (b->cpu == NULL) {
		strict("a DMA block of %zu bytes aligned to %zu could not be allocated", size, align);
		return NULL;
	}
	if (((uintptr_t)b->cpu & (uintptr_t)(align - 1u)) != 0) {
		strict("a DMA block aligned to %zu came back at %p", align, b->cpu);
		free(b->cpu);
		return NULL;
	}
	memset(b->cpu, 0, size);
	b->dev = malloc(size);
	b->fresh = malloc(size);
	b->pub = malloc(size);
	if (b->dev == NULL || b->fresh == NULL || b->pub == NULL) {
		return NULL;
	}
	memset(b->dev, 0, size);
	memset(b->fresh, 1, size); /* zeroed memory: both views agree */
	memset(b->pub, 1, size);
	b->size = size;
	/* What the block is, by what the core allocates and in its order (dtv_gem_init): the two
	 * rings, the two buffer pools, then the page the unused queues are parked on.  The
	 * walks find their ring and their buffers by these. */
	switch (i) {
	case 0:
		b->kind = F_BLK_RX_RING;
		b->ring_rx = true;
		break;
	case 1:
		b->kind = F_BLK_TX_RING;
		b->ring_tx = true;
		break;
	case 2:
		b->kind = F_BLK_RX_BUF;
		b->pool = true;
		break;
	case 3:
		b->kind = F_BLK_TX_BUF;
		b->pool = true;
		break;
	case 4:
		b->kind = F_BLK_PARK;
		break;
	default:
		b->kind = F_BLK_OTHER;
		break;
	}
	G.nblocks++;
	/* The bus address: what an RP1 master is given for this CPU address (DMA through RP1
	 * adds its offset to the CPU physical address).  The fake's "physical" address is the
	 * host pointer; the device translates back through the blocks. */
	*bus = (uint64_t)(uintptr_t)b->cpu + G.dma_offset;
	return b->cpu;
}

static void f_dma_free(void *ctx, void *va, size_t size)
{
	struct f_gem *f = ctx;
	struct f_block *b = f_block_of(va, size ? size : 1, "dma_free", "free");
	int idx;

	(void)f;
	if (b == NULL) {
		return;
	}
	idx = (int)(b - G.blocks);
	free(b->cpu);
	free(b->dev);
	free(b->fresh);
	free(b->pub);
	memset(b, 0, sizeof(*b));
	/* Keep the array dense: the blocks are looked up by range. */
	if (idx != G.nblocks - 1) {
		struct f_block last = G.blocks[G.nblocks - 1];

		G.blocks[idx] = last;
		memset(&G.blocks[G.nblocks - 1], 0, sizeof(G.blocks[G.nblocks - 1]));
	}
	G.nblocks--;
}

/* The device's view of a word of a descriptor, or of a register-like read. */
static uint32_t f_dev_read32(const struct f_block *b, size_t off)
{
	uint32_t v;

	memcpy(&v, b->dev + off, sizeof(v));
	return v;
}

/* The device writes a word: the CPU's copy is stale until it invalidates. */
static void f_dev_write32(struct f_block *b, size_t off, uint32_t v)
{
	size_t j;

	memcpy(b->dev + off, &v, sizeof(v));
	for (j = off; j < off + sizeof(v); j++) {
		b->fresh[j] = false;
		b->pub[j] = true; /* what the device holds is what it wrote: nothing of the CPU's */
	}
}

/* ---- The cache operations the core asks for ---------------------------------------------------- */

static void f_clean(void *ctx, const void *va, size_t len)
{
	struct f_gem *f = ctx;
	struct f_block *b = f_block_of(va, len, "clean", "the range");
	size_t off;
	size_t j;

	(void)f;
	if (b == NULL) {
		return;
	}
	off = f_off(b, va);
	if (G.clean_disabled) {
		return; /* the CPU's writes stay in its cache: the device never sees them */
	}
	if (!G.queues_stopped && !G.firmware_seen_stop) {
		strict("clean of DMA memory before the queues were stopped");
	}
	for (j = off; j < off + len; j++) {
		b->dev[j] = b->cpu[j];
		b->pub[j] = true;
		b->fresh[j] = true; /* what the CPU holds is what the device now holds */
	}
}

static void f_invalidate(void *ctx, const void *va, size_t len)
{
	struct f_gem *f = ctx;
	struct f_block *b = f_block_of(va, len, "invalidate", "the range");
	size_t off;
	size_t j;

	(void)f;
	if (b == NULL) {
		return;
	}
	off = f_off(b, va);
	if (G.invalidate_disabled) {
		return; /* the CPU keeps its stale copy of what the device wrote */
	}
	for (j = off; j < off + len; j++) {
		/* The CPU gives its copy up: its next read must see the device's. */
		b->cpu[j] = b->dev[j];
		b->fresh[j] = true;
	}
}

static void f_mdio_complete(void); /* defined with the PHY, below */
static uint16_t f_phy_read(uint32_t reg);
static void f_set_link(bool up, uint32_t speed, bool full_duplex);
static void f_tx_kick(struct f_gem *f); /* the transmit walk, rung by the doorbell */
static bool f_rx_deliver(struct f_gem *f, const uint8_t *frame, uint32_t len, bool whole);

/* ---- The registers ---------------------------------------------------------------------------- */

/*
 * The device is given a bus address (CPU address + the RP1 offset) and must get back the
 * block and the offset: the fake translates as RP1's inbound window does.
 */
static struct f_block *f_block_of_bus(uint64_t bus, size_t len)
{
	size_t i;

	for (i = 0; i < (size_t)G.nblocks; i++) {
		struct f_block *b = &G.blocks[i];
		uint64_t base = (uint64_t)(uintptr_t)b->cpu + G.dma_offset;

		if (b->cpu != NULL && bus >= base && bus + len <= base + b->size) {
			return b;
		}
	}
	return NULL;
}

static size_t f_bus_off(const struct f_block *b, uint64_t bus)
{
	return (size_t)(bus - ((uint64_t)(uintptr_t)b->cpu + G.dma_offset));
}

/* The interrupt mask, as the device keeps it: IER sets, IDR clears (L/macb.h:231-233). */
static uint32_t f_imr(void)
{
	return G.reg[DTV_GEM_IER / 4u] & ~G.reg[DTV_GEM_IDR / 4u];
}

static void f_set_isr(uint32_t bits)
{
	G.reg[DTV_GEM_ISR / 4u] |= bits;
}

/* Is the interrupt line high?  Level-triggered: a status bit that is both set and enabled. */
static bool f_irq_line(void)
{
	return (G.reg[DTV_GEM_ISR / 4u] & f_imr()) != 0;
}

static uint32_t f_rd32(void *ctx, uint32_t off)
{
	struct f_gem *f = ctx;
	uint32_t v;

	(void)f;
	f_spin();
	if (G.in_hard_interrupt) {
		/* A register read is allowed here. */
	}
	if (off >= DTV_GEM_REG_BYTES || (off & 3u) != 0) {
		strict("a register read at %#x, outside the file or unaligned", off);
		return F_ALL_ONES;
	}
	if (G.device_absent) {
		return F_ALL_ONES;
	}
	switch (off) {
	case DTV_GEM_MID:
		return G.mid_override ? G.mid_value : (DTV_GEM_MID_GEM << 16 | 0x0109u);
	case DTV_GEM_DCFG6:
		/* Bit 23: the DMA addresses 64 bits, as RP1's GEM does (M/1250 tests it there and
		 * sets ADDR64 on the board). */
		return G.dcfg6_override ? G.dcfg6_value : DTV_GEM_DCFG6_ADDR64;
	case DTV_GEM_IMR:
		return f_imr();
	case DTV_GEM_NSR:
		/* bit 2: the management logic is idle; MPE must be on for it to work at all.  A
		 * frame in progress ends the first time the driver asks: a poll of NSR is how the
		 * hardware is watched. */
		f_mdio_complete();
		return (G.mdio_busy || G.mdio_stall ||
			(G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_MPE) == 0)
			   ? 0u
			   : DTV_GEM_NSR_IDLE;
	case DTV_GEM_MAN:
		f_mdio_complete();
		return G.reg[DTV_GEM_MAN / 4u];
	default:
		break;
	}
	v = G.reg[off / 4u];
	if (off == DTV_GEM_RBQP || off == DTV_GEM_TBQP || off == DTV_GEM_RBQPH ||
	    off == DTV_GEM_TBQPH) {
		/* A base register is read for its value: it may only be once the queues are
		 * stopped, or by the firmware's own driver. */
		if (!G.queues_stopped && G.firmware_running) {
			G.regs_read_before_stop = true;
		}
		/* TBQP/TBQPH hold the descriptor the GEM will read next once a walk has started,
		 * while G.reg[] retains the programmed base for WRAP (L/macb_main.c). */
		if (off == DTV_GEM_TBQP && G.tx_cursor_valid) {
			return lo32(G.tx_cursor);
		}
		if (off == DTV_GEM_TBQPH && G.tx_cursor_valid) {
			return hi32(G.tx_cursor);
		}
	}
	return v;
}

static void f_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct f_gem *f = ctx;

	(void)f;
	f_spin();
	if (off >= DTV_GEM_REG_BYTES || (off & 3u) != 0) {
		strict("a register write at %#x, outside the file or unaligned", off);
		return;
	}
	if (G.device_absent) {
		return;
	}
	switch (off) {
	case DTV_GEM_ISR:
		/* Write one to clear: the bits written are cleared, the others stay. */
		G.reg[DTV_GEM_ISR / 4u] &= ~val;
		return;
	case DTV_GEM_IER:
		/* The hook of the unmask race: a frame lands just before the mask is lifted, so
		 * its status is set while its source is still masked and no interrupt can come
		 * for it.  (scenario_unmask_race.) */
		if (G.race_on_unmask) {
			G.race_on_unmask = false;
			G.race_deliveries++;
			(void)f_rx_deliver(&G, G.race_frame, G.race_frame_len, true);
			/* With the mask still in place: is the line high?  It must not be, or this
			 * would not be the race. */
			G.race_line_after_delivery = f_irq_line();
		}
		G.reg[DTV_GEM_IER / 4u] |= val;
		G.reg[DTV_GEM_IDR / 4u] &= ~val;
		return;
	case DTV_GEM_IDR:
		G.reg[DTV_GEM_IDR / 4u] |= val;
		G.reg[DTV_GEM_IER / 4u] &= ~val;
		return;
	case DTV_GEM_TSR:
	case DTV_GEM_RSR:
		/* The status registers: writing a bit clears it (L/:2259-2264, eth_rp1_macb.cpp:690). */
		G.reg[off / 4u] &= ~val;
		return;
	case DTV_GEM_IMR:
		strict("a write of the interrupt mask register, which is read only (0x%x)", val);
		return;
	case DTV_GEM_RBQP:
	case DTV_GEM_TBQP:
	case DTV_GEM_RBQPH:
	case DTV_GEM_TBQPH:
	case DTV_GEM_RBQPQ(0):
	case DTV_GEM_TBQPQ(0):
		if (!G.queues_stopped) {
			strict("the register %#x was programmed while the queues were still running",
			       off);
		}
		/* A base register written: the GEM's place in that ring is the base again. */
		if (off == DTV_GEM_RBQP || off == DTV_GEM_RBQPH) {
			G.rx_cursor_valid = false;
		}
		if (off == DTV_GEM_TBQP || off == DTV_GEM_TBQPH) {
			G.tx_cursor_valid = false;
		}
		if (off == DTV_GEM_RBQPQ(0)) {
			strict("a park base written to queue 0's register RBQPQ(0): a core mix-up");
		}
		break;
	case DTV_GEM_DMACFG:
	case DTV_GEM_USRIO:
	case DTV_GEM_SA1B:
	case DTV_GEM_SA1T:
		if (!G.queues_stopped) {
			strict("the register %#x was programmed while the queues were still running",
			       off);
		}
		break;
	case DTV_GEM_NCFGR:
		/* Two different things.  A speed or duplex change is written with the queues
		 * running, as every driver does when the link changes (L/macb_main.c:936-985,
		 * eth_rp1_macb.cpp:358-369): but never in the middle of a frame, for the MAC
		 * would send the rest of it at the new speed (L/ stops the queue first).  Any
		 * other change of NCFGR while running, the MDC divider at start-up included,
		 * is a register programmed under a running queue. */
		if (!G.queues_stopped) {
			uint32_t old = G.reg[DTV_GEM_NCFGR / 4u];
			uint32_t speed_bits = DTV_GEM_NCFGR_SPD | DTV_GEM_NCFGR_GBE |
					      DTV_GEM_NCFGR_FD | DTV_GEM_NCFGR_CAF;

			if ((old ^ val) & ~speed_bits) {
				strict("NCFGR %#x -> %#x while running: more than the link's speed and "
				       "duplex change",
				       old, val);
			} else if (G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) {
				strict("the MAC's speed changed while a frame was being sent (TSR.TGO)");
			}
		}
		break;
	default:
		break;
	}
	if (off == DTV_GEM_MAN) {
		const uint32_t phy = (val >> 23) & 0x1Fu;

		if ((val & DTV_GEM_MAN_TAR) == 0) {
			strict("a PHY maintenance frame without its TAR bit (0x%x)", val);
			return;
		}
		if (phy != G.phy_at) {
			/* Only the search for the PHY may ask elsewhere, and only its identifier. */
			if (phy > 1u || ((val >> 28) & 3u) != 2u ||
			    (((val >> 18) & 0x1Fu) != DTV_GEM_PHY_ID1 &&
			     ((val >> 18) & 0x1Fu) != DTV_GEM_PHY_ID2)) {
				strict("an MDIO frame for PHY %u, not the one on the board (address %u)",
				       phy, G.phy_at);
				return;
			}
			G.phy_strays++;
		}
		/* NSR.IDLE is computed on read (above): the model's own state is what says whether
		 * the management logic is busy.  A frame issued while it is would be lost. */
		if (G.mdio_busy || G.mdio_stall) {
			strict("an MDIO frame issued while the management logic is busy");
			return;
		}
		if ((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_MPE) == 0) {
			strict("an MDIO frame issued with the management port disabled (NCR.MPE off)");
			return;
		}
		G.mdio_busy = true;
		G.reg[DTV_GEM_MAN / 4u] = val;
		return;
	}
	if (off == DTV_GEM_NCR) {
		if ((val & DTV_GEM_NCR_THALT) != 0 && (val & DTV_GEM_NCR_TE) == 0) {
			strict("THALT written with TE off: there is nothing to halt");
		}
		if ((val & DTV_GEM_NCR_TSTART) != 0) {
			if ((val & DTV_GEM_NCR_TE) == 0) {
				strict("TSTART with the transmitter disabled");
			}
			G.walk_ran = true;
		}
		G.reg[DTV_GEM_NCR / 4u] = val;
		if ((val & DTV_GEM_NCR_TSTART) != 0) {
			/* The real GEM can ignore TSTART written while TSR.TGO is set
			 * (Pectin commit 032a981, Linux macb). */
			if ((G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) != 0) {
				G.tx_ignored_tstarts++;
			} else {
				f_tx_kick(f);
			}
			/* TSTART is a command, not a state: the device does not keep it. */
			G.reg[DTV_GEM_NCR / 4u] = val & ~DTV_GEM_NCR_TSTART;
		}
		if ((val & DTV_GEM_NCR_THALT) != 0 || (val & DTV_GEM_NCR_TE) == 0) {
			/* A halt lets the frame on the wire end, and then the transmitter idles
			 * (M/1404-1406: "THALT lets the frame on the wire finish"); so does
			 * disabling it.  The frame in progress is completed, nothing after it. */
			G.tx_busy = false;
			G.tx_hold_on_wire = false;
			G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
		}
		/* The queues are stopped once RE and TE are both off and no frame is in flight. */
		if ((val & DTV_GEM_NCR_TXRX) == 0 &&
		    (G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) == 0) {
			if (!G.queues_stopped) {
				G.queues_stopped = true;
				G.firmware_running = false;
				G.firmware_seen_stop = true;
				G.firmware_rx_in_flight = false;
			}
		} else {
			G.queues_stopped = false;
			G.ever_started = true;
		}
		return;
	}
	G.reg[off / 4u] = val;
}

/* ---- The PHY ---------------------------------------------------------------------------------- */

/*
 * The management logic completes the frame it was given the next time it is asked whether it
 * is idle: that is how a polling driver sees the hardware.  A read frame puts the PHY's
 * register in MAN's data field; a write frame sets it.  With the PHY gone, a read returns all
 * ones.
 */
static void f_mdio_complete(void)
{
	uint32_t man = G.reg[DTV_GEM_MAN / 4u];
	uint32_t reg = (man >> 18) & 0x1Fu;
	uint32_t op = (man >> 28) & 3u;

	if (!G.mdio_busy || G.mdio_stall) {
		return;
	}
	G.mdio_busy = false;
	if (G.phy_gone || ((man >> 23) & 0x1Fu) != G.phy_at) {
		if (op == 2u) {
			G.reg[DTV_GEM_MAN / 4u] = (man & ~0xFFFFu) | 0xFFFFu;
		}
		return;
	}
	if (op == 2u) {
		/* A read of a register that follows the link is computed; the others are what
		 * was written or the reset left. */
		uint16_t v = f_phy_read(reg);

		G.reg[DTV_GEM_MAN / 4u] = (man & ~0xFFFFu) | v;
	} else if (op == 1u) {
		uint16_t v = (uint16_t)(man & 0xFFFFu);

		if (reg == DTV_GEM_PHY_BMCR) {
			if ((v & 0x0200u) != 0) {
				G.aneg_restart_writes++;
				/* Restarting the negotiation takes the link down until it resolves. */
				if (G.aneg_restart_writes != 0) {
					f_set_link(false, G.link_speed, G.link_fdx);
				}
			}
			G.phy_powerdown = (v & 0x0800u) != 0;
			if (G.phy_powerdown) {
				f_set_link(false, G.link_speed, G.link_fdx);
			}
		} else {
			G.phy_reg[reg] = v;
		}
	}
}

/* Forward: the Auxiliary Status Summary, defined below. */
static uint16_t f_aux_status(void);

/*
 * What a read of the PHY's register `reg` returns.
 *   BMSR (1): the link bit latches low (IEEE 802.3; link_state.hpp:3-4).  When the link goes
 *   down the bit reads 0 until it has been read once, then reads its live level: that is why
 *   a driver reads it twice.  A PHY in power-down, or one whose link is down, says so.
 *   AUX status (0x19): the resolved speed and duplex, live.
 */
static uint16_t f_phy_read(uint32_t reg)
{
	if (reg == DTV_GEM_PHY_BMSR) {
		uint16_t v = G.phy_reg[DTV_GEM_PHY_BMSR] & ~(uint16_t)DTV_GEM_BMSR_LINK;
		bool latched = G.bmsr_latched;

		/* A read of BMSR clears the latch, whatever it shows: that is the latch-low of
		 * IEEE 802.3 (link_state.hpp:3-4).  While latched the link bit reads 0, whether
		 * the link is down or came back; the next read shows the live level. */
		G.bmsr_latched = false;
		if (!latched && G.link_up && !G.phy_powerdown) {
			v |= DTV_GEM_BMSR_LINK;
		}
		return v;
	}
	if (reg == DTV_GEM_PHY_AUX_STATUS) {
		return f_aux_status();
	}
	return G.phy_reg[reg];
}

/* The link resolves at a speed: the test sets it, as a cable and a partner would. */
static void f_set_link(bool up, uint32_t speed, bool full_duplex)
{
	if (G.link_up && !up) {
		G.bmsr_latched = true; /* the link loss latches: BMSR reads 0 once */
	}
	G.link_up = up;
	G.link_speed = speed;
	G.link_fdx = full_duplex;
	G.phy_reg[DTV_GEM_PHY_ANER] = 0x000Fu; /* auto-negotiation complete, no fault */
}

/* The Auxiliary Status Summary of the BCM54213PE (register 0x19): bits 10:8 are the
 * highest common denominator, the codes of link_state.hpp:27-59. */
static uint16_t f_aux_status(void)
{
	uint32_t hcd;

	if (!G.link_up) {
		return 0x0000u;
	}
	switch (G.link_speed) {
	case 1000:
		hcd = G.link_fdx ? 7u : 6u;
		break;
	case 100:
		hcd = G.link_fdx ? 5u : 3u;
		break;
	default:
		hcd = G.link_fdx ? 2u : 1u;
		break;
	}
	return (uint16_t)(hcd << DTV_GEM_AUX_HCD_SHIFT);
}

static int f_phy_reset(void *ctx)
{
	struct f_gem *f = ctx;

	(void)f;
	G.phy_resets++;
	/* The line is asserted for 5 ms and the PHY settles 150 ms after (bcm2712-rpi-5-b.dts
	 * :202-203; eth_rp1_macb.cpp:338-344). */
	f_delay_us(ctx, DTV_GEM_PHY_RESET_MS * 1000u);
	f_delay_us(ctx, DTV_GEM_PHY_RESET_US);
	if (G.phy_reset_rc != 0) {
		return G.phy_reset_rc;
	}
	/* Out of reset: the negotiation begins, and the link is down until it resolves. */
	G.link_up = false;
	G.phy_reg[DTV_GEM_PHY_BMCR] = 0x1140u; /* auto-negotiation on, restarted */
	return 0;
}

/* ---- The log ---------------------------------------------------------------------------------- */

static void f_vlog(void *ctx, const char *fmt, va_list ap)
{
	char format[F_LOG_LEN];
	char line[F_LOG_LEN];
	size_t prefix = strlen(DTV_GEM_LOG_PREFIX);
	size_t len;
	int n;

	(void)ctx;
	if (G.in_hard_interrupt) {
		strict("a log line from the hard handler");
	}
	/* The caller's printer adds the prefix and the newline, as the shell's does.  A format
	 * too long for the buffer is cut, never overrun. */
	if (prefix + strlen(fmt) + 1 >= sizeof(format)) {
		strict("a log format of %zu bytes: too long", strlen(fmt));
		return;
	}
	memcpy(format, DTV_GEM_LOG_PREFIX, prefix);
	memcpy(format + prefix, fmt, strlen(fmt) + 1);
	strcat(format, "\n");
	n = vsnprintf(line, sizeof(line), format, ap);
	if (n < 0 || (size_t)n >= sizeof(line)) {
		strict("a log line that overflows its %u bytes", F_LOG_LEN);
		return;
	}
	len = strlen(line);
	if (strncmp(line, DTV_GEM_LOG_PREFIX, prefix) != 0) {
		G.log_bad_prefix = true;
	}
	if (len < 2 || line[len - 1] != '\n' || memchr(line, '\n', len - 1) != NULL) {
		strict("a log line that is not exactly one line: %s", line);
	}
	if (G.log_count < F_LOG_MAX) {
		memcpy(G.log_lines[G.log_count], line, len + 1);
	}
	G.log_count++;
}

/* ---- The walk of the receive ring: the GEM's side ---------------------------------------------- */

/*
 * Deliver one frame from the wire, as the GEM's receive side does: one descriptor at a time
 * from the base register, stopping at a descriptor that is the CPU's (USED set: no buffer
 * available), wrapping where WRAP says.
 *
 * Every descriptor is checked as the hardware would refuse it:
 *   - the base is a bus address the device can reach, in a block the core allocated for it;
 *   - the walk starts where RBQP says and follows WRAP: a WRAP anywhere but on the last
 *     descriptor, or a ring walked past its end, is a ring the GEM would run off;
 *   - the descriptor is read in the DEVICE's view: a word the CPU wrote without cleaning it
 *     is not there, and the GEM sees the word before (a strict failure names it);
 *   - an address with its low bits other than USED and WRAP set, or pointing outside the
 *     receive buffers, is refused;
 *   - the frame must fit the buffer the descriptor points to.
 * The frame is written into the DEVICE's view only: the CPU sees it after it invalidates.
 * Returns true when the frame was stored; false when the ring had no buffer (BNA).
 */
static bool f_rx_deliver(struct f_gem *f, const uint8_t *frame, uint32_t len, bool whole)
{
	struct f_block *ring = NULL;
	struct f_block *bufs = NULL;
	uint64_t desc_bus;
	uint32_t i;
	uint32_t guard;

	(void)f;
	for (i = 0; i < (size_t)G.nblocks; i++) {
		if (G.blocks[i].ring_rx) {
			ring = &G.blocks[i];
		}
		if (G.blocks[i].kind == F_BLK_RX_BUF) {
			bufs = &G.blocks[i];
		}
	}
	if (ring == NULL || bufs == NULL) {
		strict("a frame received before the core allocated its rings");
		return false;
	}
	if ((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_RE) == 0) {
		return false; /* receive is off: the frame is lost on the wire, not stored */
	}
	/* Which descriptor the GEM takes next: its own cursor.  The hardware keeps its place
	 * in the ring and advances one descriptor a frame; it takes the base register again
	 * after a wrap, after a start, and after a buffer was not available (the GEM re-reads
	 * RBQP when a buffer comes back; L/macb_main.c:1888-1903 relies on the last of these
	 * to reset a corrupted queue). */
	if (!G.rx_cursor_valid) {
		G.rx_cursor = ((uint64_t)G.reg[DTV_GEM_RBQPH / 4u] << 32) |
			      G.reg[DTV_GEM_RBQP / 4u];
		G.rx_cursor_valid = true;
	}
	desc_bus = G.rx_cursor - G.dma_offset;
	if (desc_bus < (uint64_t)(uintptr_t)ring->cpu ||
	    desc_bus >= (uint64_t)(uintptr_t)ring->cpu + ring->size) {
		strict("RBQP points outside the receive ring (bus %#llx)", (unsigned long long)desc_bus);
		return false;
	}
	for (guard = 0; guard < F_RING_GUARD; guard++) {
		size_t off = (size_t)(desc_bus - (uint64_t)(uintptr_t)ring->cpu);
		uint32_t addr = f_dev_read32(ring, off);
		uint32_t addrh = f_dev_read32(ring, off + 8u);
		uint64_t buf_bus = ((uint64_t)addrh << 32) | (uint64_t)(addr & DTV_GEM_RX_ADDR_MASK);
		struct f_block *buf = f_block_of_bus(buf_bus, 4u);
		size_t buf_off;

		if ((addr & DTV_GEM_RX_USED) != 0) {
			/* The CPU's: no buffer for this frame.  The hardware sets BNA, keeps the
			 * frame in its FIFO until a buffer comes, and takes the base register
			 * again when one does. */
			f_set_isr(DTV_GEM_ISR_RXUBR);
			G.reg[DTV_GEM_RSR / 4u] |= DTV_GEM_RSR_BNA;
			G.rx_cursor_valid = false;
			return false;
		}
		if (buf == NULL || buf != bufs) {
			strict("receive descriptor at +%#zx points outside the receive buffers (bus "
			       "%#llx)",
			       off, (unsigned long long)buf_bus);
			return false;
		}
		buf_off = f_bus_off(buf, buf_bus);
		if ((buf_off % DTV_GEM_RX_BUFFER_BYTES) != 0) {
			strict("receive descriptor at +%#zx points %zu bytes into a buffer", off,
			       buf_off);
			return false;
		}
		/* The frame: the two bytes of NCFGR.RBOF in front, then the frame without its FCS
		 * (NCFGR.DRFCS).  Written to the device's view only. */
		if (len + DTV_GEM_RX_OFFSET > DTV_GEM_RX_BUFFER_BYTES) {
			strict("a frame of %u bytes does not fit the receive buffer", len);
			return false;
		}
		memcpy(buf->dev + buf_off + DTV_GEM_RX_OFFSET, frame, len);
		{
			size_t j;

			for (j = buf_off + DTV_GEM_RX_OFFSET; j < buf_off + DTV_GEM_RX_OFFSET + len;
			     j++) {
				buf->fresh[j] = false; /* the CPU's copy is stale until it invalidates */
			}
		}
		f_dev_write32(ring, off + 4u,
			      (whole ? (DTV_GEM_RX_SOF | DTV_GEM_RX_EOF) : 0u) | (len & DTV_GEM_RX_LEN_MASK));
		/* USED is written last: the CPU that sees it knows the length and the frame are
		 * there (L/macb_main.c:1668). */
		f_dev_write32(ring, off, addr | DTV_GEM_RX_USED);
		G.rx_frames_delivered++;
		f_set_isr(DTV_GEM_ISR_RCOMP);
		G.reg[DTV_GEM_RSR / 4u] |= DTV_GEM_RSR_REC;
		if ((addr & DTV_GEM_RX_WRAP) != 0) {
			if (off != (DTV_GEM_RX_DESCS - 1u) * DTV_GEM_DESC_BYTES) {
				strict("a receive ring whose WRAP is at +%#zx, not on its last descriptor",
				       off);
				G.rx_ring_wrap_bad = true;
				return true;
			}
			G.rx_wraps++;
			G.rx_cursor_valid = false; /* the next frame is taken from the base again */
			return true;
		}
		/* One frame a call: the GEM stores the frame it has and takes the next descriptor
		 * for the next frame.  Its cursor is one descriptor on. */
		G.rx_cursor += DTV_GEM_DESC_BYTES;
		return true;
	}
	strict("the receive ring was walked past its end: no descriptor carries WRAP");
	G.rx_ring_wrap_bad = true;
	return true;
}

/* ---- The walk of the transmit ring: the GEM's side --------------------------------------------- */

/*
 * Send what the GEM owns, as its transmit side does on the doorbell (TSTART): from its
 * cursor, one descriptor at a time, for as long as the descriptor is the GEM's (USED clear),
 * wrapping where WRAP says, stopping at the first that is the CPU's or when TE goes off.
 *
 * Every descriptor is checked as the hardware would refuse it:
 *   - the cursor and the buffer are bus addresses the device can reach;
 *   - the descriptor is read in the DEVICE's view: a frame copied but not cleaned, or a
 *     descriptor handed over (USED cleared) before its address and length were cleaned, is
 *     not there, and the GEM would send what was there before (a strict failure names it);
 *   - a length of 0, or more than the buffer holds, or not a multiple of one byte, and a
 *     frame without LAST: the GEM sends fragments until LAST, so a frame that never ends is
 *     a bug;
 *   - WRAP anywhere but on the last descriptor.
 * A frame flagged to fail is "sent" and reported with an error bit written back.
 */
static void f_tx_kick(struct f_gem *f)
{
	struct f_block *ring = NULL;
	struct f_block *bufs = NULL;
	uint64_t desc_bus;
	uint32_t guard;
	uint32_t i;

	(void)f;
	for (i = 0; i < (size_t)G.nblocks; i++) {
		if (G.blocks[i].ring_tx) {
			ring = &G.blocks[i];
		}
		if (G.blocks[i].kind == F_BLK_TX_BUF) {
			bufs = &G.blocks[i];
		}
	}
	if (ring == NULL || bufs == NULL) {
		strict("the transmit doorbell rung before the core allocated its rings");
		return;
	}
	if (!G.tx_cursor_valid) {
		G.tx_cursor = ((uint64_t)G.reg[DTV_GEM_TBQPH / 4u] << 32) |
			      G.reg[DTV_GEM_TBQP / 4u];
		G.tx_cursor_valid = true;
	}
	G.tx_walks++;
	for (guard = 0; guard < F_RING_GUARD; guard++) {
		size_t off;
		uint32_t addr;
		uint32_t ctrl;
		uint32_t addrh;
		uint64_t buf_bus;
		struct f_block *buf;
		size_t buf_off;
		uint32_t len;

		if ((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_TE) == 0) {
			/* Transmit is off or halted: the frame on the wire ends and the GEM goes
			 * idle.  THALT (NCR bit 10) lets it finish, so the walk takes no new
			 * descriptor but this one is complete. */
			G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
			return;
		}
		if (G.tx_busy) {
			/* A frame is still going out: TGO stays set and no descriptor is taken
			 * until the test lets it end (f_tx_unbusy). */
			G.reg[DTV_GEM_TSR / 4u] |= DTV_GEM_TSR_TGO;
			return;
		}
		/* The cursor is a bus address: back to the host pointer the fake keyed its
		 * blocks by. */
		desc_bus = G.tx_cursor - G.dma_offset;
		if (desc_bus < (uint64_t)(uintptr_t)ring->cpu ||
		    desc_bus >= (uint64_t)(uintptr_t)ring->cpu + ring->size) {
			strict("the transmit cursor is outside the ring (bus %#llx)",
			       (unsigned long long)G.tx_cursor);
			G.tx_ring_wrap_bad = true;
			G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
			return;
		}
		off = (size_t)(desc_bus - (uint64_t)(uintptr_t)ring->cpu);
		addr = f_dev_read32(ring, off);
		ctrl = f_dev_read32(ring, off + 4u);
		addrh = f_dev_read32(ring, off + 8u);
		if ((ctrl & DTV_GEM_TX_USED) != 0) {
			/* The CPU's: nothing to send, the GEM goes idle (TSR.TGO clear). */
			G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
			return;
		}
		/* The GEM is sending from here on. */
		G.reg[DTV_GEM_TSR / 4u] |= DTV_GEM_TSR_TGO;
		if (G.tx_hold_on_wire) {
			/* Hold this frame on the wire with TGO set until f_tx_complete_one(). */
			return;
		}
		buf_bus = ((uint64_t)addrh << 32) | (uint64_t)(addr & DTV_GEM_RX_ADDR_MASK);
		buf = f_block_of_bus(buf_bus, 4u);
		if (buf == NULL || buf != bufs) {
			strict("transmit descriptor at +%#zx points outside the transmit buffers (bus "
			       "%#llx)",
			       off, (unsigned long long)buf_bus);
			G.tx_ring_wrap_bad = true;
			return;
		}
		buf_off = f_bus_off(buf, buf_bus);
		len = ctrl & DTV_GEM_TX_LEN_MASK;
		if ((buf_off % DTV_GEM_TX_BUFFER_BYTES) != 0) {
			strict("transmit descriptor at +%#zx points %zu bytes into a buffer", off,
			       buf_off);
			return;
		}
		if (len == 0 || len > DTV_GEM_TX_BUFFER_BYTES) {
			strict("a transmit length of %u bytes: not a frame", len);
			return;
		}
		if ((ctrl & DTV_GEM_TX_LAST) == 0) {
			strict("a transmit descriptor of %u bytes without LAST: the frame never ends",
			       len);
			return;
		}
		/* Was every byte of the frame cleaned to the device?  The device reads its view;
		 * a byte the CPU wrote after its last clean is not what goes on the wire. */
		{
			size_t j;
			bool stale = false;

			for (j = buf_off; j < buf_off + len; j++) {
				if (!buf->pub[j]) {
					stale = true;
					break;
				}
			}
			if (stale) {
				strict("a frame of %u bytes sent with bytes the CPU did not clean", len);
			}
		}
		if (G.tx_fail_next) {
			G.tx_fail_next = false;
			if (G.tx_failed_count < 4u * DTV_GEM_TX_DESCS) {
				memcpy(G.tx_failed[G.tx_failed_count].bytes, buf->dev + buf_off, len);
				G.tx_failed[G.tx_failed_count].len = len;
				G.tx_failed_count++;
			}
			/* An underrun, written back beside USED. */
			f_dev_write32(ring, off + 4u, ctrl | DTV_GEM_TX_ERR_UND | DTV_GEM_TX_USED);
			G.reg[DTV_GEM_TSR / 4u] |= DTV_GEM_TSR_UND;
			f_set_isr(DTV_GEM_ISR_TUND);
		} else {
			if (G.tx_sent_count < 4u * DTV_GEM_TX_DESCS) {
				memcpy(G.tx_sent[G.tx_sent_count].bytes, buf->dev + buf_off, len);
				G.tx_sent[G.tx_sent_count].len = len;
				G.tx_sent_count++;
			}
			f_dev_write32(ring, off + 4u, ctrl | DTV_GEM_TX_USED);
		}
		/* The bytes it sent are the device's: the CPU's copy is stale until it cleans
		 * again (a buffer reused for the next frame is cleaned before it). */
		{
			size_t j;

			for (j = buf_off; j < buf_off + DTV_GEM_TX_BUFFER_BYTES; j++) {
				buf->fresh[j] = false;
			}
		}
		G.reg[DTV_GEM_TSR / 4u] |= DTV_GEM_TSR_COMP;
		f_set_isr(DTV_GEM_ISR_TCOMP);
		if ((ctrl & DTV_GEM_TX_WRAP) != 0) {
			if (off != (DTV_GEM_TX_DESCS - 1u) * DTV_GEM_DESC_BYTES) {
				strict("a transmit ring whose WRAP is at +%#zx, not on its last descriptor",
				       off);
				G.tx_ring_wrap_bad = true;
				G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
				return;
			}
			G.tx_wraps++;
			G.tx_cursor_valid = false;
			/* The walk is over: start again from the base, where a USED descriptor
			 * stops it. */
			G.tx_cursor = ((uint64_t)G.reg[DTV_GEM_TBQPH / 4u] << 32) |
				      G.reg[DTV_GEM_TBQP / 4u];
			G.tx_cursor_valid = true;
			continue; /* the next descriptor ends the walk, or goes on */
		}
		G.tx_cursor += DTV_GEM_DESC_BYTES;
	}
	strict("the transmit ring was walked past its end: no descriptor carries WRAP");
	G.tx_ring_wrap_bad = true;
	G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
}

/*
 * Complete exactly the one frame currently held on the wire (tx_hold_on_wire), advance TBQP
 * past it, and drop TSR.TGO without looking at any descriptor queued behind it: the exact
 * state after the GEM ignored a TSTART written while TGO was set.
 */
static void f_tx_complete_one(struct f_gem *f)
{
	struct f_block *ring = NULL;
	struct f_block *bufs = NULL;
	uint64_t desc_bus;
	size_t off;
	uint32_t addr, ctrl, addrh, len, i;
	uint64_t buf_bus;
	struct f_block *buf;
	size_t buf_off;

	(void)f;
	for (i = 0; i < (size_t)G.nblocks; i++) {
		if (G.blocks[i].ring_tx) {
			ring = &G.blocks[i];
		}
		if (G.blocks[i].kind == F_BLK_TX_BUF) {
			bufs = &G.blocks[i];
		}
	}
	if (ring == NULL || bufs == NULL || !G.tx_cursor_valid) {
		strict("f_tx_complete_one with no active transmit ring");
		return;
	}
	desc_bus = G.tx_cursor - G.dma_offset;
	off = (size_t)(desc_bus - (uint64_t)(uintptr_t)ring->cpu);
	addr = f_dev_read32(ring, off);
	ctrl = f_dev_read32(ring, off + 4u);
	addrh = f_dev_read32(ring, off + 8u);
	if ((ctrl & DTV_GEM_TX_USED) != 0) {
		G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
		return;
	}
	buf_bus = ((uint64_t)addrh << 32) | (uint64_t)(addr & DTV_GEM_RX_ADDR_MASK);
	buf = f_block_of_bus(buf_bus, 4u);
	if (buf == NULL || buf != bufs) {
		strict("transmit descriptor at +%#zx points outside the transmit buffers", off);
		return;
	}
	buf_off = f_bus_off(buf, buf_bus);
	len = ctrl & DTV_GEM_TX_LEN_MASK;
	if (G.tx_sent_count < 4u * DTV_GEM_TX_DESCS) {
		memcpy(G.tx_sent[G.tx_sent_count].bytes, buf->dev + buf_off, len);
		G.tx_sent[G.tx_sent_count].len = len;
		G.tx_sent_count++;
	}
	f_dev_write32(ring, off + 4u, ctrl | DTV_GEM_TX_USED);
	G.reg[DTV_GEM_TSR / 4u] |= DTV_GEM_TSR_COMP;
	f_set_isr(DTV_GEM_ISR_TCOMP);
	if ((ctrl & DTV_GEM_TX_WRAP) != 0) {
		G.tx_wraps++;
		G.tx_cursor = ((uint64_t)G.reg[DTV_GEM_TBQPH / 4u] << 32) |
			      G.reg[DTV_GEM_TBQP / 4u];
	} else {
		G.tx_cursor += DTV_GEM_DESC_BYTES;
	}
	G.reg[DTV_GEM_TSR / 4u] &= ~DTV_GEM_TSR_TGO;
}

/* ---- Wiring: the doorbell, the platform's interrupt, the core's input -------------------------- */

/* ---- The core's view of the platform ------------------------------------------------------------ */

/* The platform's hard handler: what dtv_platform_rp1_irq registers.  The fake runs it with
 * the hard-interrupt flag set, so that anything the core does there beyond registers and
 * its two atomic words fails the test. */
static uint32_t f_irq_fn_calls;
static void *f_irq_fn_ctx;
static uint32_t f_irq_fn_vec;

static void f_irq_handler(void *ctx, uint32_t vec)
{
	f_irq_fn_calls++;
	f_irq_fn_ctx = ctx;
	f_irq_fn_vec = vec;
	G.in_hard_interrupt = true;
	(void)dtv_gem_interrupt(&G.gem);
	G.in_hard_interrupt = false;
}

/*
 * The thread's half of the interrupt: what the shell does when the handler says it must.
 * The loop is the one dtv_gem.h documents: poll until there is nothing, then look once more.
 *
 * A poll is work, and work takes time: each round advances the clock by the time a drain of
 * a ring takes, a few microseconds on the board.  Without that, a harness that drives the
 * core synchronously looks like a spin: a thousand clock reads and no time gone by.  What
 * the 1 ms rule catches is a core that reads the clock a thousand times WITHIN one call,
 * between two of its own delays: that is a busy loop, whatever the harness does.
 */
#define F_POLL_COST_US 20u

static void f_thread_half(void)
{
	unsigned int loops = 0;

	while (dtv_gem_poll(&G.gem)) {
		if (++loops > 10000u) {
			strict("the poll loop did not end: %u rounds", loops);
			return;
		}
		G.now += F_POLL_COST_US;
		G.spin_since_delay_us = 0; /* time passed: no spin spans two polls */
	}
}

static void f_irq_rearm(void)
{
	G.irq_rearms++;
	/* The line is level-triggered: a status still set and enabled raises it again at once. */
	if (f_irq_line()) {
		f_irq_handler(f_irq_fn_ctx, f_irq_fn_vec);
	}
}

/* A frame the core hands up: the fake keeps the last one and counts the bytes.  What the
 * core hands over must be what the wire carried: compared by the scenarios. */
static void f_input(void *ctx, const uint8_t *data, uint32_t len)
{
	struct f_gem *f = ctx;

	(void)f;
	if (len > sizeof(G.input_last)) {
		strict("a frame of %u bytes handed up: more than a frame", len);
		return;
	}
	if (G.in_hard_interrupt) {
		strict("a frame handed up from the hard handler");
	}
	memcpy(G.input_last, data, len);
	G.input_last_len = len;
	G.input_count++;
	G.input_bytes += len;
	G.input_seen = true;
}

static uint32_t f_clk_rd32(void *ctx, uint32_t off)
{
	struct f_gem *f = ctx;

	(void)f;
	f_spin();
	if (off >= DTV_GEM_CLK_REG_BYTES || (off & 3u) != 0) {
		strict("a clock register read at %#x, outside the block or unaligned", off);
		return F_ALL_ONES;
	}
	if (G.device_absent) {
		return F_ALL_ONES;
	}
	return G.clk[off / 4u];
}

static void f_clk_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct f_gem *f = ctx;

	(void)f;
	f_spin();
	if (off >= DTV_GEM_CLK_REG_BYTES || (off & 3u) != 0) {
		strict("a clock register write at %#x, outside the block or unaligned", off);
		return;
	}
	if (G.device_absent) {
		return;
	}
	/* Only clk_eth's registers are the driver's: another clock's would be someone else's
	 * (the fan's PWM, an UART, ...). */
	if (off != DTV_GEM_CLK_ETH_CTRL && off != DTV_GEM_CLK_ETH_DIV_INT) {
		strict("a write at %#x in RP1's clock block: not clk_eth's, so not ours to write", off);
		return;
	}
	G.clk[off / 4u] = val;
}

/* ---- Reset: the device as the firmware leaves it ----------------------------------------------- */

/*
 * Put the fake in the state the board's boot leaves it in: the firmware booted over this
 * Ethernet, so the queues are running and its receive ring is aimed at a buffer that is the
 * kernel's memory now.  The PHY is up at gigabit.  The clock block has clk_eth at 125 MHz
 * from its parent, as the device tree assigns it (D/rp1.dtsi:53).
 */
static void f_reset(void)
{
	int i;

	/* Free what a previous scenario allocated, through the fake's own bookkeeping. */
	for (i = 0; i < G.nblocks; i++) {
		free(G.blocks[i].cpu);
		free(G.blocks[i].dev);
		free(G.blocks[i].fresh);
		free(G.blocks[i].pub);
	}
	memset(&G, 0, sizeof(G));
	memset(&G.ops, 0, sizeof(G.ops));

	G.ops.rd32 = f_rd32;
	G.ops.wr32 = f_wr32;
	G.ops.clk_rd32 = f_clk_rd32;
	G.ops.clk_wr32 = f_clk_wr32;
	G.ops.dma_alloc = f_dma_alloc;
	G.ops.dma_free = f_dma_free;
	G.ops.clean = f_clean;
	G.ops.invalidate = f_invalidate;
	G.ops.delay_us = f_delay_us;
	G.ops.now_us = f_now_us;
	G.ops.phy_reset = f_phy_reset;
	G.phy_at = DTV_GEM_PHY_ADDR;
	G.ops.input = f_input;
	G.ops.vlog = f_vlog;

	/* The firmware's GEM: queues on, management on, a ring of its own, an interrupt or
	 * two pending that its driver never took. */
	G.firmware_running = true;
	G.firmware_ncr = DTV_GEM_NCR_MPE | DTV_GEM_NCR_RE | DTV_GEM_NCR_TE;
	G.reg[DTV_GEM_NCR / 4u] = G.firmware_ncr;
	G.reg[DTV_GEM_RBQP / 4u] = 0x4D000000u; /* the firmware's ring, in memory that is ours */
	G.reg[DTV_GEM_RBQPH / 4u] = 0x1u;
	G.reg[DTV_GEM_TBQP / 4u] = 0x4D001000u;
	G.reg[DTV_GEM_ISR / 4u] = DTV_GEM_ISR_RCOMP | DTV_GEM_ISR_TCOMP;
	G.reg[DTV_GEM_IER / 4u] = DTV_GEM_IRQ_ALL;
	G.reg[DTV_GEM_IDR / 4u] = 0;
	G.queues_stopped = false;
	G.firmware_rx_in_flight = true;

	/* The PHY: out of the firmware's reset, negotiated at 1000 full. */
	G.phy_reg[DTV_GEM_PHY_ID1] = F_PHY_ID1;
	G.phy_reg[DTV_GEM_PHY_ID2] = F_PHY_ID2;
	/* BMSR's capability bits: not all ones.  A read of all ones is what a driver takes for
	 * "no PHY answered" (link_state.hpp:65, and the core with it), so a live PHY's BMSR must
	 * differ from it: bit 0 (100BASE-T4 able) and the unimplemented bits read 0 here, as on
	 * a PHY that has no T4.  The link bit itself is computed live (f_phy_read). */
	G.phy_reg[DTV_GEM_PHY_BMSR] = 0xFFFEu & ~(uint16_t)DTV_GEM_BMSR_LINK;
	f_set_link(true, 1000, true);

	/* clk_eth: enabled, aux source 0 (pll_sys_sec), divide 1: 125 MHz (L/clk-rp1.c:1459-1481). */
	G.clk[DTV_GEM_CLK_ETH_CTRL / 4u] = DTV_GEM_CLK_ENABLE | DTV_GEM_CLK_AUX_SEL;
	G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] = 1u;

	G.dma_offset = 0x1000000000ULL; /* what RP1 adds to a CPU physical address (M/1189) */
	G.alloc_fail_at = -1;

	/* What the shell gives the core. */
	memset(&G.cfg, 0, sizeof(G.cfg));
	G.cfg.mac[0] = 0xD8;
	G.cfg.mac[1] = 0x3A;
	G.cfg.mac[2] = 0xDD;
	G.cfg.mac[3] = 0x11;
	G.cfg.mac[4] = 0x22;
	G.cfg.mac[5] = 0x33;
	G.cfg.clk_parent_hz = 125000000u;
	memset(&G.gem, 0, sizeof(G.gem));
}

/* The firmware's state with the PHY still negotiating: the reset the core asks for restarts
 * auto-negotiation, which takes more than 1.5 s (eth_rp1_macb.cpp:1234-1236), and the link
 * is down until the test resolves it. */
static void f_reset_negotiating(void)
{
	f_reset();
	G.link_up = false; /* as the core's PHY reset leaves it */
}

/* ---- The harness: the core brought up the way the shell brings it ------------------------------ */

/* One Ethernet frame of `len` bytes with a payload that says which frame it is, so that
 * what comes out is told from what went in. */
static void f_frame(uint8_t *frame, uint32_t len, uint32_t seq)
{
	uint32_t i;

	if (len < DTV_GEM_ETH_HDR_BYTES) {
		len = DTV_GEM_ETH_HDR_BYTES;
	}
	for (i = 0; i < len; i++) {
		frame[i] = (uint8_t)(0xA5u ^ (seq & 0xFFu) ^ (i * 7u));
	}
	frame[0] = 0xD8u; /* the destination: ours */
	frame[1] = 0x3Au;
	frame[6] = 0x08u; /* type: IPv4 */
	frame[7] = 0x00u;
}

/*
 * The platform's and the shell's bring-up, step by step:
 *   1. dtv_platform_rp1: the device is there;
 *   2. the hard handler is registered for RP1's vector 6, level-triggered;
 *   3. dtv_gem_quiesce: the first thing done to the device;
 *   4. dtv_gem_init, then dtv_gem_start, then dtv_gem_open.
 * Returns the core's last status.
 */
static int f_bring_up(void)
{
	int rc;

	G.irq_registrations++;
	G.irq_level = true;
	rc = dtv_gem_quiesce(&G.ops, &G);
	if (rc != 0) {
		return rc;
	}
	rc = dtv_gem_init(&G.gem, &G.ops, &G, &G.cfg);
	if (rc != 0) {
		return rc;
	}
	G.inited = true;
	rc = dtv_gem_start(&G.gem);
	if (rc != 0) {
		return rc;
	}
	return dtv_gem_open(&G.gem);
}

/* Let the wire deliver a frame and raise the interrupt, without the thread polling: the
 * state between the hard handler and the thread's wake. */
static void f_wire_rx_no_poll(const uint8_t *frame, uint32_t len, bool whole)
{
	(void)f_rx_deliver(&G, frame, len, whole);
	if (f_irq_line()) {
		f_irq_handler(&G, F_IRQ_VEC);
	}
}

/* Let the wire deliver a frame and the interrupt reach the thread, as the board would. */
static void f_wire_rx(const uint8_t *frame, uint32_t len, bool whole)
{
	uint32_t line_before = G.irq_rearms;

	(void)line_before;
	(void)f_rx_deliver(&G, frame, len, whole);
	/* The status is set and its source enabled: the level-triggered line rises, the hard
	 * handler runs, and the thread polls. */
	if (f_irq_line()) {
		f_irq_handler(&G, F_IRQ_VEC);
		f_thread_half();
	}
}

/* Send a frame from the stack and let the GEM send it. */
static int f_stack_tx(const uint8_t *frame, uint32_t len)
{
	int rc = dtv_gem_output(&G.gem, frame, len);

	/* Each stack send is a separate call, not one spin loop inside the core. */
	G.spin_since_delay_us = 0;
	/* The GEM sends at once on the doorbell; its completion raises the line. */
	if (f_irq_line()) {
		f_irq_handler(&G, F_IRQ_VEC);
		f_thread_half();
	}
	return rc;
}

/* ---- The scenarios ---------------------------------------------------------------------------- */

/*
 * The bring-up from the state the firmware leaves: the queues running, the firmware's ring
 * aimed at memory that is the kernel's now.  The core's first act must be to stop them; a
 * register programmed before that is a strict failure of the fake, above.
 */
static void scenario_bring_up(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	struct dtv_gem_stats st;
	int rc;

	printf("== bring-up: the firmware's GEM stopped, identified, ringed and started\n");
	f_reset();
	CHECK(!G.queues_stopped);
	CHECK((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_TXRX) == DTV_GEM_NCR_TXRX);

	rc = f_bring_up();
	CHECK(rc == DTV_GEM_OK);
	CHECK(G.firmware_seen_stop);
	CHECK(G.firmware_rx_in_flight == false);
	CHECK((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_TXRX) == 0 ||
	      (G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_TXRX) == DTV_GEM_NCR_TXRX);
	/* Interrupts masked by the halt, enabled again by the start: all the core's sources. */
	CHECK(f_imr() == DTV_GEM_IRQ_ALL);
	/* The rings: the bases point at the core's blocks, and every descriptor was written in
	 * the device's view. */
	CHECK(G.gem.rx_free == DTV_GEM_RX_DESCS);
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
	CHECK(G.phy_resets == 1);
	CHECK(G.aneg_restart_writes == 1);
	/* The MAC's address. */
	CHECK(G.reg[DTV_GEM_SA1B / 4u] == 0x11DD3AD8u);
	CHECK(G.reg[DTV_GEM_SA1T / 4u] == 0x3322u);
	/* NCFGR: gigabit, full duplex, no checksum offload. */
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_GBE) != 0);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_FD) != 0);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_RXCOEN) == 0);
	CHECK((G.reg[DTV_GEM_DMACFG / 4u] & DTV_GEM_DMACFG_TXCOEN) == 0);
	/* clk_eth: 125 MHz for gigabit, the parent over 1. */
	CHECK(G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] == 1u);
	CHECK(G.irq_registrations == 1);
	CHECK(G.irq_level);
	CHECK(G.regs_read_before_stop == false);

	/* One frame each way. */
	f_frame(frame, 60, 1);
	CHECK(f_stack_tx(frame, 60) == DTV_GEM_OK);
	CHECK(G.tx_sent_count == 1);
	CHECK(G.tx_sent[0].len == 60);
	CHECK(memcmp(G.tx_sent[0].bytes, frame, 60) == 0);

	f_frame(frame, 64, 2);
	f_wire_rx(frame, 64, true);
	CHECK(G.input_count == 1);
	CHECK(G.input_last_len == 64);
	CHECK(memcmp(G.input_last, frame, 64) == 0);

	/* And the counters say the same. */
	dtv_gem_stats(&G.gem, &st);
	CHECK(st.tx_packets == 1);
	CHECK(st.rx_packets == 1);
	CHECK(st.rx_dropped == 0);
	CHECK(st.tx_dropped == 0);
	CHECK(st.rx_bytes == 64);
	CHECK(st.tx_bytes == 60);
}

/* Let a second pass: the link is polled once a second. */
static void f_pass_time(uint32_t us)
{
	G.now += us;
	f_delay_us(&G, 1);
	G.now += us;
	(void)dtv_gem_poll(&G.gem);
}

/*
 * The ring's end: frames are received until the GEM's cursor wraps from the last descriptor
 * to the first, and the walk must follow.  More frames than the ring holds descriptors are
 * sent, each delivered, drained and its descriptor re-armed, so the ring turns over.
 */
static void scenario_rx_wrap(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t i;

	printf("== receive: a frame across the ring's end, the walk following the wrap\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);

	/* The first frames fill the ring up to its last descriptor without a drain: the GEM
	 * must take them one after another and wrap. */
	for (i = 0; i < DTV_GEM_RX_DESCS; i++) {
		f_frame(frame, 100 + (i % 50u), i);
		(void)f_rx_deliver(&G, frame, 100 + (i % 50u), true);
	}
	CHECK(G.rx_wraps == 1);
	CHECK(G.rx_ring_wrap_bad == false);
	/* The ring is now full: every descriptor is the CPU's.  One more frame finds no buffer. */
	f_frame(frame, 60, 999);
	CHECK(f_rx_deliver(&G, frame, 60, true) == false);
	CHECK((G.reg[DTV_GEM_RSR / 4u] & DTV_GEM_RSR_BNA) != 0);
	/* The interrupt line is high: a frame is waiting. */
	CHECK(f_irq_line());

	f_irq_handler(&G, F_IRQ_VEC);
	f_thread_half();
	CHECK(G.input_count == DTV_GEM_RX_DESCS);
	CHECK(G.gem.rx_free == DTV_GEM_RX_DESCS);
	/* Every one was handed up with its length and its bytes. */
	CHECK(G.input_last_len == 100 + ((DTV_GEM_RX_DESCS - 1u) % 50u));
	f_frame(frame, G.input_last_len, DTV_GEM_RX_DESCS - 1u);
	CHECK(memcmp(G.input_last, frame, G.input_last_len) == 0);
	/* BNA was cleared by the poll, after the refill. */
	CHECK((G.reg[DTV_GEM_RSR / 4u] & DTV_GEM_RSR_BNA) == 0);

	/* The ring turns over: more frames than it holds, a few at a time. */
	for (i = 0; i < 3u * DTV_GEM_RX_DESCS; i++) {
		f_frame(frame, 64, i);
		f_wire_rx(frame, 64, true);
	}
	CHECK(G.input_count == DTV_GEM_RX_DESCS + 3u * DTV_GEM_RX_DESCS);
	CHECK(G.rx_wraps == 1 + 3u);
	CHECK(G.rx_ring_wrap_bad == false);
	/* No frame was dropped along the way: every one was handed up. */
	CHECK(G.gem.stats.rx_dropped == 0);
}

/* The ring full in both directions: no descriptor to receive into, and none to send with. */
static void scenario_rings_full(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t i;
	uint32_t before;

	printf("== both rings full: a frame received with no buffer, a frame sent with none\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);

	/* Receive: the ring fills, and the next frame has no buffer. */
	for (i = 0; i < DTV_GEM_RX_DESCS; i++) {
		f_frame(frame, 64, i);
		(void)f_rx_deliver(&G, frame, 64, true);
	}
	CHECK(G.rx_frames_delivered == DTV_GEM_RX_DESCS);
	/* The core has not looked yet, so its own count still says the ring is free: what the
	 * hardware sees is that every descriptor is the CPU's.  The 257th frame finds none. */
	CHECK(G.gem.rx_free == DTV_GEM_RX_DESCS);
	CHECK(f_rx_deliver(&G, frame, 64, true) == false);
	/* The GEM re-reads the base when a buffer comes back: the frame that found none is not
	 * lost for good, the next one lands in the descriptor the poll armed. */
	CHECK(f_irq_line());
	f_irq_handler(&G, F_IRQ_VEC);
	CHECK(dtv_gem_pending(&G.gem));
	/* The thread drains all of them, in polls of DTV_GEM_POLL_RX_BUDGET frames, and the
	 * ring is refilled by the time it is done. */
	f_thread_half();
	CHECK(G.input_count == DTV_GEM_RX_DESCS);
	CHECK(G.gem.rx_free == DTV_GEM_RX_DESCS);
	CHECK(G.gem.stats.rx_bna == 1);
	/* The BNA the one frame without a buffer raised was cleared by a poll, after the
	 * refill: the GEM takes the base register again and the next frame is stored. */
	CHECK((G.reg[DTV_GEM_RSR / 4u] & DTV_GEM_RSR_BNA) == 0);

	CHECK(f_rx_deliver(&G, frame, 64, true) == true);
	CHECK(G.rx_frames_delivered == DTV_GEM_RX_DESCS + 1u);

	/*
	 * Transmit: the ring fills too, until no descriptor is free.  It fills only while the
	 * GEM cannot send, for every send reclaims what was sent: the frame on the wire is
	 * still going out, on a slow link.  The stack keeps queueing.
	 */
	before = G.gem.stats.tx_dropped;
	G.tx_busy = true;
	for (i = 0; i < DTV_GEM_TX_DESCS - 1u; i++) {
		f_frame(frame, 64, i);
		CHECK(f_stack_tx(frame, 64) == DTV_GEM_OK);
	}
	CHECK(G.gem.tx_free == 0);
	CHECK(G.tx_sent_count == 0);
	/* Full: the next frame is refused and counted, and the doorbell is still rung on what
	 * is queued. */
	f_frame(frame, 64, i);
	CHECK(f_stack_tx(frame, 64) == DTV_GEM_ENOMEM);
	CHECK(G.gem.stats.tx_dropped == before + 1u);

	/* The link catches up: everything queued goes out, and the poll reclaims it all. */
	G.tx_busy = false;
	f_tx_kick(&G);
	CHECK(G.tx_sent_count == DTV_GEM_TX_DESCS - 1u);
	f_thread_half();
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
	CHECK(G.gem.stats.tx_packets == DTV_GEM_TX_DESCS - 1u);
	/* And the ring is usable again. */
	f_frame(frame, 64, 200);
	CHECK(f_stack_tx(frame, 64) == DTV_GEM_OK);
	CHECK(G.tx_sent_count == DTV_GEM_TX_DESCS);
}

/*
 * An overrun: the MAC had no descriptor in time and lost a frame (RSR.OVR).  The poll sees
 * it, counts it, clears it, and the ring refills.
 */
static void scenario_overrun(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];

	printf("== an overrun: seen, counted and cleared\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	/* The MAC overruns: as the hardware does when its FIFO fills with no descriptor. */
	G.reg[DTV_GEM_RSR / 4u] |= DTV_GEM_RSR_OVR;
	f_set_isr(DTV_GEM_ISR_ROVR);
	CHECK(f_irq_line());
	f_irq_handler(&G, F_IRQ_VEC);
	CHECK(dtv_gem_pending(&G.gem));
	/* One poll: the overrun is taken, counted and cleared, and its source unmasked again.
	 * It says "no more work", for nothing else is pending: the thread may sleep. */
	CHECK(dtv_gem_poll(&G.gem) == false);
	CHECK(G.gem.stats.rx_overruns == 1);
	CHECK((G.reg[DTV_GEM_RSR / 4u] & DTV_GEM_RSR_OVR) == 0);
	CHECK((G.reg[DTV_GEM_ISR / 4u] & DTV_GEM_ISR_ROVR) == 0);
	CHECK(f_imr() == DTV_GEM_IRQ_ALL);
	CHECK(!f_irq_line());
	/* The line is rearmed and stays low: nothing is left pending. */
	f_irq_rearm();
	CHECK(G.irq_rearms == 1);
	CHECK(G.gem.stats.interrupts == 1);

	/* The receive path still works. */
	f_frame(frame, 64, 7);
	f_wire_rx(frame, 64, true);
	CHECK(G.input_count == 1);
	CHECK(memcmp(G.input_last, frame, 64) == 0);
	/* The overrun was said once by decade: the first time.  (Line 0 is the bring-up's.) */
	CHECK(G.log_count == 2);
	CHECK(strstr(G.log_lines[1], "receive overrun") != NULL);
	CHECK(strstr(G.log_lines[1], "dtv gem: ") == G.log_lines[1]);
}

/*
 * A TX error: the GEM fails to send a frame and writes an error bit back.  The poll counts it,
 * the frame is not resent, and the descriptor is reclaimed.
 */
static void scenario_tx_error(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	struct dtv_gem_stats st;

	printf("== a transmit error: counted, not resent\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);

	f_frame(frame, 64, 1);
	G.tx_fail_next = true;
	CHECK(f_stack_tx(frame, 64) == DTV_GEM_OK);
	CHECK(G.tx_failed_count == 1);
	CHECK(G.tx_sent_count == 0);
	dtv_gem_stats(&G.gem, &st);
	CHECK(st.tx_errors == 1);
	CHECK(st.tx_packets == 0);
	/* The descriptor is reclaimed, and nothing was sent twice. */
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
	CHECK(G.tx_walks == 1);

	/* The next frame goes out. */
	f_frame(frame, 64, 2);
	CHECK(f_stack_tx(frame, 64) == DTV_GEM_OK);
	CHECK(G.tx_sent_count == 1);
}

/*
 * The link drops and comes back at another speed.  The PHY latches the loss (BMSR reads 0
 * once), the poll sees it, reports it, and when the link returns at 100 Mbit/s half duplex
 * the MAC is reconfigured: NCFGR's speed bits, and RP1's clock ETH at the RGMII rate.
 */
static void scenario_link_change(void)
{
	struct dtv_gem_link link;

	printf("== the link: down, then up at 100 Mbit/s half duplex, then at 10, then at 1000\n");
	f_reset();
	/* The PHY comes up negotiating: no link until it resolves. */
	f_reset_negotiating();
	CHECK(f_bring_up() == DTV_GEM_OK);
	CHECK(G.gem.link.up == false);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == false);

	/* The link resolves at gigabit: one second later the poll sees it. */
	f_set_link(true, 1000, true);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == true);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_1000);
	CHECK(G.gem.link.full_duplex == true);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
	CHECK(link.up == true && link.speed == DTV_GEM_SPEED_1000);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == false); /* said once */
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_GBE) != 0);
	CHECK(G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] == 1u); /* 125 MHz */

	/* The cable is pulled.  BMSR latches low: the first read says down. */
	f_set_link(false, 0, false);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == false);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
	CHECK(link.up == false);

	/* Back at 100 Mbit/s half duplex. */
	f_set_link(true, 100, false);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == true);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_100);
	CHECK(G.gem.link.full_duplex == false);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
	CHECK(link.speed == DTV_GEM_SPEED_100 && link.full_duplex == false);
	/* NCFGR: SPD set, GBE clear, FD clear.  clk_eth: 125 MHz / 5 = 25 MHz (RGMII). */
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_SPD) != 0);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_GBE) == 0);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_FD) == 0);
	CHECK(G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] == 5u);

	/* Back at 10 Mbit/s full duplex: 125 MHz / 50 = 2.5 MHz. */
	f_set_link(true, 10, true);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_10);
	CHECK(G.gem.link.full_duplex == true);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_SPD) == 0);
	CHECK((G.reg[DTV_GEM_NCFGR / 4u] & DTV_GEM_NCFGR_FD) != 0);
	CHECK(G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] == 50u);

	/* And at gigabit again: the full circle. */
	f_set_link(true, 1000, true);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_1000);
	CHECK(G.clk[DTV_GEM_CLK_ETH_DIV_INT / 4u] == 1u);
	CHECK(G.gem.stats.link_changes == 5);
	/* The last change is reported once, as every change is. */
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
	CHECK(link.up == true && link.speed == DTV_GEM_SPEED_1000 && link.full_duplex == true);

	/* A link that stays as it is is not reported again, and reconfigures nothing. */
	f_pass_time(DTV_GEM_LINK_POLL_US);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == false);
	CHECK(G.gem.stats.link_changes == 5);
}

/*
 * The PHY stops answering: the MDIO reads all ones.  The link goes down, the last speed is
 * kept, and the fault is said once; when the PHY answers again the link comes back.
 */
static void scenario_phy_fault(void)
{
	struct dtv_gem_link link;
	uint32_t log_before;

	printf("== the PHY falls silent and answers again\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	/* The core's PHY reset restarted the negotiation: the link is down until it resolves.
	 * It resolves at gigabit a second later. */
	CHECK(G.gem.link.up == false);
	f_set_link(true, 1000, true);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == true);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_1000);

	G.phy_gone = true;
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == false);
	CHECK(G.gem.link.fault == true);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_1000); /* kept */
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
	CHECK(link.fault == true);
	log_before = G.log_count;

	/* Still silent: nothing more is said, the link is not reported again. */
	f_pass_time(DTV_GEM_LINK_POLL_US);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.log_count == log_before);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == false);

	G.phy_gone = false;
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == true);
	CHECK(G.gem.link.fault == false);
	CHECK(dtv_gem_link_changed(&G.gem, &link) == true);
}

/*
 * The board's PHY is at MDIO address 0, as on a Compute Module 5: it is found there, and every
 * frame after the search goes there.  A Pi 5 is never asked at 0, and a board without one is said.
 */
static void scenario_phy_address(void)
{
	printf("== the PHY at address 0: a Compute Module 5\n");
	f_reset();
	G.phy_at = DTV_GEM_PHY_ADDR_CM5;
	CHECK(f_bring_up() == DTV_GEM_OK);
	CHECK(G.gem.phy_addr == DTV_GEM_PHY_ADDR_CM5);
	CHECK(G.phy_strays == 2u); /* the two identifiers at address 1, and nothing since */
	f_set_link(true, 1000, true);
	f_pass_time(DTV_GEM_LINK_POLL_US);
	CHECK(G.gem.link.up == true);
	CHECK(G.gem.link.speed == DTV_GEM_SPEED_1000);
	CHECK(G.phy_strays == 2u);

	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	CHECK(G.gem.phy_addr == DTV_GEM_PHY_ADDR);
	CHECK(G.phy_strays == 0u);

	f_reset();
	G.phy_gone = true;
	CHECK(f_bring_up() == DTV_GEM_ENODEV);
}

/*
 * The stop with packets in flight: frames are queued, one of them on the wire, when the
 * interface closes.  THALT lets the frame on the wire end, the queues go off, nothing is
 * fetched after, and what was queued is neither lost nor sent twice: a start reclaims it.
 */
static void scenario_stop_in_flight(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t i;

	printf("== stop with packets in flight\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);

	/* A frame is going out on a slow link: the GEM is busy (TGO set) and sends nothing the
	 * stack queues behind it. */
	G.tx_busy = true;
	for (i = 0; i < 8u; i++) {
		f_frame(frame, 64, i);
		CHECK(dtv_gem_output(&G.gem, frame, 64) == DTV_GEM_OK);
	}
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u - 8u);
	CHECK(G.tx_sent_count == 0);
	CHECK((G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) != 0);
	CHECK(dtv_gem_pending(&G.gem) == false);

	/* Closed: nothing more is taken. */
	CHECK(dtv_gem_close(&G.gem) == DTV_GEM_OK);
	CHECK(dtv_gem_output(&G.gem, frame, 64) == DTV_GEM_ENXIO);
	CHECK(G.tx_sent_count == 0);

	/* Stopped: the frame on the wire ends, both queues go off, the interrupts are masked. */
	CHECK(dtv_gem_stop(&G.gem) == DTV_GEM_OK);
	CHECK(G.gem.running == false);
	CHECK((G.reg[DTV_GEM_NCR / 4u] & DTV_GEM_NCR_TXRX) == 0);
	CHECK((G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) == 0);
	CHECK(f_imr() == 0);
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u - 8u); /* still queued, not reclaimed */
	/* The handler is off too: a status set now wakes nobody. */
	f_set_isr(DTV_GEM_ISR_TCOMP);
	f_irq_handler(&G, F_IRQ_VEC);
	CHECK(G.gem.stats.interrupts == 0);
	CHECK(dtv_gem_poll(&G.gem) == false);

	/* Started again with the link caught up: the transmitter was halted, so what was
	 * queued is still the GEM's to send once the doorbell is rung.  The frames are not
	 * lost and not duplicated. */
	G.tx_busy = false;
	CHECK(dtv_gem_start(&G.gem) == DTV_GEM_OK);
	CHECK(f_imr() == DTV_GEM_IRQ_ALL);
	CHECK(dtv_gem_open(&G.gem) == DTV_GEM_OK);
	f_frame(frame, 64, 99);
	CHECK(f_stack_tx(frame, 64) == DTV_GEM_OK);
	CHECK(G.tx_sent_count == 9u);
	CHECK(memcmp(G.tx_sent[0].bytes, frame, 64) != 0); /* the first out is the oldest */
	f_thread_half();
	CHECK(G.gem.stats.tx_packets == 9u);
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
}

/*
 * The cache rules.  RAM is cached and RP1's masters are not coherent with the CPU's caches,
 * so nothing is where it must be without the two operations:
 *   clean      after the CPU wrote and before the device reads: a frame to send, a descriptor
 *              handed over;
 *   invalidate before the CPU reads what the device wrote: a received frame, a descriptor
 *              returned.
 * The fake keeps two views of every byte and does exactly what the brief asks of it: the
 * device reads only what was cleaned to it, and a byte the device wrote is invisible to the
 * CPU until it is invalidated.  So the rules are shown by taking each operation away from
 * the core's real paths and watching the right thing break:
 *   1. the core as it is sends and receives whole frames (the control);
 *   2. with clean disabled, a frame the core sends goes out as the buffer's stale bytes, and
 *      the GEM's walk fails the test: it is handed a frame that was not cleaned;
 *   3. with invalidate disabled, the frame the core hands up is not what the wire carried.
 */
static void scenario_cache_rules(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	uint8_t sent[DTV_GEM_MAX_FRAME_BYTES];
	unsigned int failures_before;

	printf("== the cache rules: what is not cleaned is not sent, what is not invalidated is stale\n");

	/* 1. The control: the core as it is. */
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	f_frame(frame, 60, 1);
	CHECK(f_stack_tx(frame, 60) == DTV_GEM_OK);
	CHECK(G.tx_sent_count == 1);
	CHECK(G.tx_sent[0].len == 60);
	CHECK(memcmp(G.tx_sent[0].bytes, frame, 60) == 0);
	f_frame(frame, 300, 2);
	f_wire_rx(frame, 300, true);
	CHECK(G.input_count == 1);
	CHECK(G.input_last_len == 300);
	CHECK(memcmp(G.input_last, frame, 300) == 0);

	/* 2. Without clean, the device does not see what the CPU wrote.  The frame is copied
	 * into the buffer and the descriptor filled, and none of it reaches the device's view:
	 * the GEM reads the words as they were, an address of zero, and refuses the descriptor.
	 * That refusal is the rule working: it is expected here. */
	f_reset();
	G.clean_disabled = true;
	CHECK(f_bring_up() == DTV_GEM_OK);
	f_frame(frame, 60, 3);
	g_strict_caught = 0;
	g_strict_expected = true;
	(void)f_stack_tx(frame, 60);
	g_strict_expected = false;
	CHECK(g_strict_caught >= 1);
	CHECK(strstr(g_last_strict, "outside the transmit buffers") != NULL);
	/* Nothing went out: the device never got the frame. */
	CHECK(G.tx_sent_count == 0);
	G.clean_disabled = false;
	(void)failures_before;
	(void)sent;

	/* 3. Without invalidate, the CPU does not see what the device wrote.  The descriptor
	 * itself is not seen as the CPU's, so the core finds nothing; or if it looks at the
	 * frame, what it reads is the buffer as the CPU last left it. */
	f_reset();
	G.invalidate_disabled = true;
	CHECK(f_bring_up() == DTV_GEM_OK);
	f_frame(frame, 64, 4);
	g_strict_caught = 0;
	g_strict_expected = true;
	f_wire_rx(frame, 64, true);
	g_strict_expected = false;
	CHECK(G.rx_frames_delivered == 1);
	CHECK(G.input_count == 0 || memcmp(G.input_last, frame, 64) != 0);
	G.invalidate_disabled = false;
}

/*
 * The race of the unmask.  A frame arrives after the thread's last look at the receive ring
 * and before it lifts the interrupt mask.  Its status is set in the device, but its source is
 * masked: no interrupt comes for it, the line stays low, and nothing would ever wake the
 * thread.  The core must not lose it.
 *
 * The fake puts the frame there at exactly that moment: inside the write of IER that lifts
 * the mask, before the write lands.  Then:
 *   - the poll that was unmasking reports that there is work (it read the status again
 *     after the unmask), and the next poll hands the frame up;
 *   - no second interrupt is needed: none can come;
 *   - the interrupt sources end up all unmasked again, so the next event does interrupt.
 * The same, for a frame that lands a hair later: after the status was read, while the poll
 * is finishing.  Then the status is set and its source unmasked: the line rises by itself,
 * the handler runs, and the thread is woken.  Both ends of the window are covered.
 */
static void scenario_unmask_race(void)
{
	uint8_t frame[DTV_GEM_MAX_FRAME_BYTES];
	uint32_t interrupts_before;

	printf("== the race of the unmask: a frame in the window is not lost\n");

	/*
	 * 1. The frame lands before the unmask lands: swallowed by the mask.
	 *
	 * For the source to be masked at that moment, an interrupt must have come first: a
	 * frame arrives, the hard handler runs, clears the status and masks RCOMP, and the
	 * thread is woken.  That is the state the thread polls in.  The thread drains the
	 * frame, looks at the ring a last time (nothing), and goes to unmask.
	 */
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	f_frame(frame, 120, 0);
	f_wire_rx_no_poll(frame, 120, true); /* delivered and interrupted, not yet drained */
	CHECK(G.gem.stats.interrupts == 1);
	CHECK(dtv_gem_pending(&G.gem));
	CHECK((G.gem.masked & DTV_GEM_ISR_RCOMP) != 0); /* RCOMP is masked: the race needs it */
	f_frame(frame, 200, 1);
	G.race_on_unmask = true;
	memcpy(G.race_frame, frame, 200);
	G.race_frame_len = 200;
	interrupts_before = G.gem.stats.interrupts;

	/* The thread's poll: it drains the first frame, finds the ring empty, and unmasks. */
	bool more = dtv_gem_poll(&G.gem);
	CHECK(G.input_count == 1); /* the first frame, drained by this poll */
	CHECK(G.race_deliveries == 1);
	CHECK(G.rx_frames_delivered == 2); /* the first, and the one in the window */
	/* No interrupt came for the second: its source was masked when it landed. */
	CHECK(G.gem.stats.interrupts == interrupts_before);
	CHECK(G.race_line_after_delivery == false);
	/* And the poll said there is work: it took the status it read after the unmask. */
	CHECK(more == true);
	CHECK(dtv_gem_pending(&G.gem) == true);
	/* The next poll hands the second frame up: nothing is lost, and no interrupt was
	 * needed to find it. */
	CHECK(G.gem.stats.interrupts == interrupts_before);
	CHECK(dtv_gem_poll(&G.gem));
	CHECK(G.input_count == 2);
	CHECK(G.input_last_len == 200);
	CHECK(memcmp(G.input_last, frame, 200) == 0);
	/* The sources are all unmasked again: the device is as it was. */
	CHECK(f_imr() == DTV_GEM_IRQ_ALL);
	CHECK(dtv_gem_pending(&G.gem) == false);
	CHECK(!f_irq_line());

	/*
	 * 2. The other end of the window: the frame lands just after the thread read the
	 * status, while its source is unmasked again.  Then the line rises by itself, the
	 * handler runs, and the thread is woken: the ordinary path.  Checked so that the
	 * first case is not "proved" by a device that interrupts for everything.
	 */
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);
	f_frame(frame, 180, 3);
	interrupts_before = G.gem.stats.interrupts;
	/* Nothing masked, nothing pending: a frame lands and the line rises. */
	f_wire_rx(frame, 180, true);
	CHECK(G.gem.stats.interrupts == interrupts_before + 1);
	CHECK(G.input_count == 1);
	CHECK(memcmp(G.input_last, frame, 180) == 0);
	CHECK(f_imr() == DTV_GEM_IRQ_ALL);
	CHECK(!f_irq_line());
	(void)more;
}

/*
 * A doorbell rung while the transmitter is still sending (TSR.TGO set) is ignored by the
 * Cadence GEM.  The core must note that TSTART was written while TGO was set, wait until TGO
 * clears, compare TBQP with tx_head, and ring TSTART again if frames remain unsent -- never
 * leaving a queued frame stuck in the ring and never ringing when TBQP has caught up.
 * After Pectin, commit 032a981 (MIT).
 */
static void scenario_missed_tstart(void)
{
	uint8_t frame_a[DTV_GEM_MAX_FRAME_BYTES];
	uint8_t frame_b[DTV_GEM_MAX_FRAME_BYTES];
	uint8_t frame_c[DTV_GEM_MAX_FRAME_BYTES];
	uint8_t rx_frame[DTV_GEM_MAX_FRAME_BYTES];
	struct dtv_gem_stats st;
	uint32_t walks_before;
	uint32_t i;

	printf("== missed TSTART while TSR.TGO is set: restarted once the transmitter stops\n");
	f_reset();
	CHECK(f_bring_up() == DTV_GEM_OK);

	/* Frame A starts transmitting and stays on the wire (TSR.TGO set). */
	G.tx_hold_on_wire = true;
	f_frame(frame_a, 64, 10);
	CHECK(dtv_gem_output(&G.gem, frame_a, 64) == DTV_GEM_OK);
	CHECK((G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) != 0);
	CHECK(G.tx_sent_count == 0);
	CHECK(G.tx_ignored_tstarts == 0);
	CHECK(G.gem.tx_kick_pending == false);

	/* Frames B and C are queued while TGO is set: the GEM ignores both TSTARTs. */
	f_frame(frame_b, 80, 11);
	f_frame(frame_c, 96, 12);
	CHECK(dtv_gem_output(&G.gem, frame_b, 80) == DTV_GEM_OK);
	CHECK(dtv_gem_output(&G.gem, frame_c, 96) == DTV_GEM_OK);
	CHECK(G.tx_ignored_tstarts == 2);
	CHECK(G.gem.tx_kick_pending == true);
	CHECK(G.tx_sent_count == 0);

	/* A poll arriving while TGO is STILL set (e.g. an RX frame) must keep tx_kick_pending
	 * and must not ring a premature TSTART. */
	f_frame(rx_frame, 64, 99);
	f_wire_rx(rx_frame, 64, true);
	CHECK(G.input_count == 1);
	CHECK(G.gem.tx_kick_pending == true);
	CHECK(G.tx_sent_count == 0);
	CHECK(G.gem.stats.tx_restarts == 0);

	/* Frame A finishes on the wire and the GEM stops at descriptor 1 (TGO clears, TBQP
	 * points to descriptor 1, short of tx_head == 3).  The TCOMP poll must restart TX. */
	G.tx_hold_on_wire = false;
	f_tx_complete_one(&G);
	CHECK(G.tx_sent_count == 1);
	CHECK((G.reg[DTV_GEM_TSR / 4u] & DTV_GEM_TSR_TGO) == 0);
	CHECK(f_irq_line());
	f_irq_handler(&G, F_IRQ_VEC);
	f_thread_half();

	CHECK(G.tx_sent_count == 3);
	CHECK(G.tx_sent[0].len == 64 && memcmp(G.tx_sent[0].bytes, frame_a, 64) == 0);
	CHECK(G.tx_sent[1].len == 80 && memcmp(G.tx_sent[1].bytes, frame_b, 80) == 0);
	CHECK(G.tx_sent[2].len == 96 && memcmp(G.tx_sent[2].bytes, frame_c, 96) == 0);
	dtv_gem_stats(&G.gem, &st);
	CHECK(st.tx_packets == 3);
	CHECK(st.tx_restarts == 1);
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
	CHECK(G.gem.tx_kick_pending == false);

	/* When the GEM already caught up to tx_head before stopping, no extra TSTART is rung. */
	G.tx_busy = true;
	f_frame(frame_a, 64, 20);
	f_frame(frame_b, 64, 21);
	CHECK(dtv_gem_output(&G.gem, frame_a, 64) == DTV_GEM_OK);
	CHECK(dtv_gem_output(&G.gem, frame_b, 64) == DTV_GEM_OK);
	CHECK(G.gem.tx_kick_pending == true);
	G.tx_busy = false;
	f_tx_kick(&G); /* GEM drains both frames up to tx_head and clears TGO */
	walks_before = G.tx_walks;
	f_irq_handler(&G, F_IRQ_VEC);
	f_thread_half();
	CHECK(G.tx_walks == walks_before);
	CHECK(G.gem.stats.tx_restarts == 1);
	CHECK(G.gem.tx_kick_pending == false);

	/* Across the TX ring's WRAP boundary: Frame A at descriptor 255 (WRAP), Frame B at 0. */
	while (G.gem.tx_head != DTV_GEM_TX_DESCS - 1u) {
		f_frame(frame_a, 64, G.gem.tx_head);
		CHECK(f_stack_tx(frame_a, 64) == DTV_GEM_OK);
	}
	i = G.tx_sent_count;
	G.tx_hold_on_wire = true;
	f_frame(frame_a, 70, 30);
	CHECK(dtv_gem_output(&G.gem, frame_a, 70) == DTV_GEM_OK);
	CHECK(G.gem.tx_head == 0u);
	f_frame(frame_b, 74, 31);
	CHECK(dtv_gem_output(&G.gem, frame_b, 74) == DTV_GEM_OK);
	CHECK(G.gem.tx_head == 1u);
	CHECK(G.gem.tx_kick_pending == true);
	G.tx_hold_on_wire = false;
	f_tx_complete_one(&G); /* completes desc 255 (WRAP): TBQP wraps to ring base (desc 0) */
	CHECK(G.tx_wraps >= 1u);
	CHECK(G.tx_sent_count == i + 1u);
	f_irq_handler(&G, F_IRQ_VEC);
	f_thread_half();
	CHECK(G.tx_sent_count == i + 2u);
	CHECK(G.tx_sent[i].len == 70 && memcmp(G.tx_sent[i].bytes, frame_a, 70) == 0);
	CHECK(G.tx_sent[i + 1u].len == 74 && memcmp(G.tx_sent[i + 1u].bytes, frame_b, 74) == 0);
	CHECK(G.gem.stats.tx_restarts == 2);
	CHECK(G.gem.tx_free == DTV_GEM_TX_DESCS - 1u);
}

int main(void)
{
	scenario_bring_up();
	scenario_rx_wrap();
	scenario_rings_full();
	scenario_overrun();
	scenario_tx_error();
	scenario_link_change();
	scenario_phy_fault();
	scenario_phy_address();
	scenario_stop_in_flight();
	scenario_cache_rules();
	scenario_unmask_race();
	scenario_missed_tstart();

	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0 ? 1 : 0;
}
