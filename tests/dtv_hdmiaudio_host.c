/*
 * A fake of the BCM2712's HDMI audio blocks -- both ports' HDMI core, PHY, RM, packet RAM and
 * MAI, and the shared DVP clock and DMA40 channel 10 -- for a test of the core
 * kexts/DtvGraphics/dtv_hdmiaudio.c on the host.  Built and run by
 * tests/test_dtv_hdmiaudio.py, which compiles this file with dtv_hdmiaudio.c under ASan and
 * UBSan.
 *
 * The fake is strict on purpose: it fails the test on a read or write outside a block, on an
 * unaligned offset, or on a block that is not present.  It models what the real hardware does
 * behind the registers the core polls: the packet slot's status bit follows the config bit
 * after a configurable number of status reads (never, to test the bounded waits), and the DMA
 * channel goes active only when the fake allows it, and clears its control block only on a
 * reset the fake allows.  The DVP clock and the DMA channel are shared: whichever port asks,
 * one register file answers.  Every check prints one line on failure; the last line is
 * "N checks, F failed".
 */

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_hdmiaudio.c"
#include "dtv_hdmiaudio_ring.h"

#define F_WORDS 0x100u /* each block: 1 KiB of register file */
#define F_WRITES 4096u
#define F_LOG_SIZE (64u * 1024u)
#define F_LOG_LINES 512u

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

#define EXPECT_WRITE(fptr, idx, p, b, o, v)                                                        \
	do {                                                                                       \
		checks++;                                                                          \
		if ((idx) >= (fptr)->nwrites || (fptr)->writes[idx].port != (p) ||                 \
		    (fptr)->writes[idx].blk != (b) || (fptr)->writes[idx].off != (o) ||            \
		    (fptr)->writes[idx].val != (v)) {                                              \
			failures++;                                                                \
			printf("FAIL %s:%d: write %u: got (%u, %u, 0x%x, 0x%08x), want (%u, %u, "  \
			       "0x%x, 0x%08x)\n",                                                  \
			       __func__, __LINE__, (uint32_t)(idx),                                \
			       (idx) < (fptr)->nwrites ? (fptr)->writes[idx].port : 0u,            \
			       (idx) < (fptr)->nwrites ? (fptr)->writes[idx].blk : 0u,             \
			       (idx) < (fptr)->nwrites ? (fptr)->writes[idx].off : 0u,             \
			       (idx) < (fptr)->nwrites ? (fptr)->writes[idx].val : 0u,             \
			       (uint32_t)(p), (uint32_t)(b), (uint32_t)(o), (uint32_t)(v));        \
		}                                                                                  \
	} while (0)

/* ---- The fake board ------------------------------------------------------------------------- */

struct fake {
	uint32_t regs[2][DTV_HDMIAUDIO_BLK_COUNT][F_WORDS];
	bool present[2][DTV_HDMIAUDIO_BLK_COUNT];
	struct {
		uint32_t port, blk, off, val;
	} writes[F_WRITES];
	uint32_t nwrites;

	/* The packet slot: the status bit 4 follows the config bit 4 after this many status
	 * reads; ~0u means never (the bounded-wait tests). */
	uint32_t slot_idle_delay;
	uint32_t slot_active_delay;
	int slot_pending; /* -1 none, 0 clearing, 1 setting */
	uint32_t slot_reads;

	/* The DMA channel. */
	bool dma_go_active;	  /* a CS write with ACTIVE starts the channel */
	bool dma_reset_clears_cb; /* a DEBUG write with the reset bit clears CB */
	uint32_t dma_halt_delay;  /* CS reads before OUTSTANDING clears once ACTIVE is cleared */
	bool dma_halt_pending;
	uint32_t dma_halt_reads;

	uint64_t delay_us_total;
	uint32_t delay_calls;

	char log[F_LOG_SIZE];
	uint32_t log_lines;
	char *log_line[F_LOG_LINES];
};

/* The shared blocks answer from port 0's file, whichever port asks. */
static uint32_t file_port(uint32_t port, uint32_t blk)
{
	return (blk == DTV_HDMIAUDIO_BLK_DVP || blk == DTV_HDMIAUDIO_BLK_DMA) ? 0u : port;
}

static uint32_t f_rd32(void *ctx, uint32_t port, uint32_t blk, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t fp;

	if (port > 1u || blk >= DTV_HDMIAUDIO_BLK_COUNT) {
		printf("FAIL %s:%d: read of port %u block %u, which do not exist\n", __func__,
		       __LINE__, port, blk);
		failures++;
		return 0xffffffffu;
	}
	if ((off & 3u) != 0u || off >= F_WORDS * 4u) {
		printf("FAIL %s:%d: read of block %u at 0x%x: unaligned or out of it\n", __func__,
		       __LINE__, blk, off);
		failures++;
		return 0xffffffffu;
	}
	fp = file_port(port, blk);
	if (!f->present[fp][blk]) {
		return 0xffffffffu; /* an absent block reads as ones */
	}
	if (blk == DTV_HDMIAUDIO_BLK_HDMI && off == DTV_HDMI_PACKET_STATUS &&
	    f->slot_pending >= 0) {
		uint32_t delay = f->slot_pending == 1 ? f->slot_active_delay : f->slot_idle_delay;

		f->slot_reads++;
		if (f->slot_reads > delay) {
			uint32_t v = f->regs[fp][blk][off / 4u];

			v = (v & ~DTV_HDMI_AUDIO_SLOT) |
			    (f->slot_pending == 1 ? DTV_HDMI_AUDIO_SLOT : 0u);
			f->regs[fp][blk][off / 4u] = v;
			f->slot_pending = -1;
		}
	}
	if (blk == DTV_HDMIAUDIO_BLK_DMA && off == DTV_DMA_CS && f->dma_halt_pending) {
		f->dma_halt_reads++;
		if (f->dma_halt_reads > f->dma_halt_delay) {
			f->regs[fp][blk][off / 4u] &= ~DTV_DMA_OUTSTANDING;
			f->dma_halt_pending = false;
		}
	}
	return f->regs[fp][blk][off / 4u];
}

static void f_wr32(void *ctx, uint32_t port, uint32_t blk, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t fp;
	uint32_t old;
	uint32_t hw = val; /* what the register file holds: the hardware may refuse parts */

	if (port > 1u || blk >= DTV_HDMIAUDIO_BLK_COUNT) {
		printf("FAIL %s:%d: write to port %u block %u, which do not exist\n", __func__,
		       __LINE__, port, blk);
		failures++;
		return;
	}
	if ((off & 3u) != 0u || off >= F_WORDS * 4u) {
		printf("FAIL %s:%d: write to block %u at 0x%x: unaligned or out of it\n", __func__,
		       __LINE__, blk, off);
		failures++;
		return;
	}
	fp = file_port(port, blk);
	if (!f->present[fp][blk]) {
		return; /* nothing there to write */
	}
	old = f->regs[fp][blk][off / 4u];
	if (blk == DTV_HDMIAUDIO_BLK_HDMI && off == DTV_HDMI_PACKET_CONFIG &&
	    (val & DTV_HDMI_AUDIO_SLOT) != (old & DTV_HDMI_AUDIO_SLOT)) {
		f->slot_pending = (val & DTV_HDMI_AUDIO_SLOT) != 0u ? 1 : 0;
		f->slot_reads = 0u;
	}
	if (blk == DTV_HDMIAUDIO_BLK_DMA && off == DTV_DMA_CS) {
		if ((val & DTV_DMA_ACTIVE) != 0u) {
			/* The channel starts only when the fake allows it. */
			if (!f->dma_go_active) {
				hw &= ~DTV_DMA_ACTIVE;
			}
			f->dma_halt_pending = false;
		} else if ((old & DTV_DMA_ACTIVE) != 0u) {
			f->dma_halt_pending = true;
			f->dma_halt_reads = 0u;
			hw |= DTV_DMA_OUTSTANDING; /* drains after dma_halt_delay reads */
		}
	}
	if (blk == DTV_HDMIAUDIO_BLK_DMA && off == DTV_DMA_DEBUG && (val & DTV_DMA_RESET) != 0u &&
	    f->dma_reset_clears_cb) {
		f->regs[fp][blk][DTV_DMA_CB / 4u] = 0u;
	}
	if (f->nwrites < F_WRITES) {
		f->writes[f->nwrites].port = port; /* as the core wrote it */
		f->writes[f->nwrites].blk = blk;
		f->writes[f->nwrites].off = off;
		f->writes[f->nwrites].val = val;
		f->nwrites++;
	}
	f->regs[fp][blk][off / 4u] = hw;
}

static void f_delay_us(void *ctx, uint32_t us)
{
	struct fake *f = ctx;

	f->delay_us_total += us;
	f->delay_calls++;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (f->log_lines >= F_LOG_LINES) {
		printf("FAIL %s:%d: %u log lines: a boot would be flooded\n", __func__, __LINE__,
		       f->log_lines);
		failures++;
		f->log_lines = 0; /* say it once per batch */
		return;
	}
	if (at + 512u >= F_LOG_SIZE) {
		printf("FAIL %s:%d: the log grew past %u bytes\n", __func__, __LINE__, F_LOG_SIZE);
		failures++;
		return;
	}
	f->log_line[f->log_lines] = f->log + at;
	va_start(ap, fmt);
	vsnprintf(f->log + at, 480u, fmt, ap);
	va_end(ap);
	f->log_lines++;
}

static const struct dtv_hdmiaudio_ops kOps = {f_rd32, f_wr32, f_delay_us, f_log};

/* The healthy board: nothing on HDMI0; the monitor on HDMI1, whose PHY/RM words give exactly
 * 74.25 MHz through the study's formula; the packet RAM on with the firmware's slot 4 enabled
 * and transmitting; both DVP gates closed; the MAI and the DMA idle. */
static void fake_reset(struct fake *f)
{
	uint32_t port, blk, i;

	memset(f, 0, sizeof(*f));
	for (port = 0u; port < 2u; port++) {
		for (blk = 0u; blk < DTV_HDMIAUDIO_BLK_COUNT; blk++) {
			f->present[port][blk] = true;
		}
	}
	f->slot_idle_delay = 0u;
	f->slot_active_delay = 0u;
	f->slot_pending = -1;
	f->dma_go_active = true;
	f->dma_reset_clears_cb = true;
	f->dma_halt_delay = 0u;
	for (port = 0u; port < 2u; port++) {
		f->regs[port][DTV_HDMIAUDIO_BLK_HDMI][DTV_HDMI_PACKET_CONFIG / 4u] =
		    (1u << 16) | DTV_HDMI_AUDIO_SLOT;
		f->regs[port][DTV_HDMIAUDIO_BLK_HDMI][DTV_HDMI_PACKET_STATUS / 4u] =
		    DTV_HDMI_AUDIO_SLOT;
		for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
			f->regs[port][DTV_HDMIAUDIO_BLK_PACKET][(DTV_PACKET_SLOT4 + i * 4u) / 4u] =
			    0xf0000000u | (port << 8) | i; /* the firmware's words */
		}
		f->regs[port][DTV_HDMIAUDIO_BLK_DVP][DTV_DVP_GATE / 4u] = 0x18u; /* both gated */
	}
	f->regs[1][DTV_HDMIAUDIO_BLK_HDMI][DTV_HDMI_HOTPLUG / 4u] = 1u;
	f->regs[1][DTV_HDMIAUDIO_BLK_HDMI][DTV_HDMI_SCHEDULER / 4u] = 2u;
	f->regs[1][DTV_HDMIAUDIO_BLK_PHY][DTV_PHY_REF / 4u] = 0x2036u;
	f->regs[1][DTV_HDMIAUDIO_BLK_PHY][DTV_PHY_POST / 4u] = 9u;
	f->regs[1][DTV_HDMIAUDIO_BLK_PHY][DTV_PHY_VCO / 4u] = 0x40cu;
	f->regs[1][DTV_HDMIAUDIO_BLK_PHY][DTV_PHY_PLLCFG / 4u] = 0x11u;
	f->regs[1][DTV_HDMIAUDIO_BLK_PHY][DTV_PHY_WORDSEL / 4u] = 0x22u;
	f->regs[1][DTV_HDMIAUDIO_BLK_RM][DTV_RM_CONTROL / 4u] = 0x33u;
	f->regs[1][DTV_HDMIAUDIO_BLK_RM][DTV_RM_OFFSET / 4u] = 0x94a00000u;
	f->regs[1][DTV_HDMIAUDIO_BLK_RM][DTV_RM_FORMAT / 4u] = 0x44u;
}

/* ---- The helpers of the scenarios ----------------------------------------------------------- */

static uint32_t reg(struct fake *f, uint32_t port, uint32_t blk, uint32_t off)
{
	return f->regs[file_port(port, blk)][blk][off / 4u];
}

static void set_reg(struct fake *f, uint32_t port, uint32_t blk, uint32_t off, uint32_t val)
{
	f->regs[file_port(port, blk)][blk][off / 4u] = val;
}

/* Whether one of the log lines holds needle. */
static uint32_t log_has(struct fake *f, const char *needle)
{
	uint32_t i;
	size_t n = strlen(needle);

	for (i = 0u; i < f->log_lines; i++) {
		const char *line = f->log_line[i];
		size_t len = strcspn(line, "\n");
		size_t j;

		for (j = 0u; j + n <= len; j++) {
			if (memcmp(line + j, needle, n) == 0) {
				return 1u;
			}
		}
	}
	return 0u;
}

/* Init the core on the fake and start it; the config the shell would build for the port. */
static int start_on(struct fake *f, struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t dmas,
		    uint32_t hvs, uint64_t ring)
{
	struct dtv_hdmiaudio_config cfg = {dmas, hvs, ring, 0u};
	int rc = dtv_hdmiaudio_init(s, &kOps, f, &cfg);

	CHECK(rc == 0);
	if (rc != 0) {
		return rc;
	}
	return dtv_hdmiaudio_start(s, port, 48000u);
}

/* The writes of a healthy start on a port (ring and dmas as the shell would build them),
 * against the study's table; with armed false, only up to the InfoFrame enable (a start that
 * failed before the DMA arm). */
static void expect_start_writes(struct fake *f, uint32_t base, uint32_t port, uint32_t gate_out,
				uint32_t thr, uint32_t cb_addr, bool armed)
{
	uint32_t i;

	EXPECT_WRITE(f, base + 0u, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, gate_out);
	EXPECT_WRITE(f, base + 1u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
		     0x00010000u);
	EXPECT_WRITE(f, base + 2u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_SMP, 0x0008ca00u);
	EXPECT_WRITE(f, base + 3u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x8207u);
	EXPECT_WRITE(f, base + 4u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x3028u);
	EXPECT_WRITE(f, base + 5u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_FMT, 0x00020900u);
	EXPECT_WRITE(f, base + 6u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_THR, thr);
	EXPECT_WRITE(f, base + 7u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_MAI_CONFIG, 0x0c000003u);
	EXPECT_WRITE(f, base + 8u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CHANNEL_MAP, 0x10u);
	EXPECT_WRITE(f, base + 9u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_AUDIO_PACKET,
		     0x21002003u);
	EXPECT_WRITE(f, base + 10u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, 0x01001800u);
	EXPECT_WRITE(f, base + 11u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS0, 0x1220au);
	EXPECT_WRITE(f, base + 12u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS1, 0x1220au);
	EXPECT_WRITE(f, base + 13u, port, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4, 0x000a0184u);
	EXPECT_WRITE(f, base + 14u, port, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + 4u,
		     0x00000170u);
	for (i = 0u; i < 7u; i++) {
		EXPECT_WRITE(f, base + 15u + i, port, DTV_HDMIAUDIO_BLK_PACKET,
			     DTV_PACKET_SLOT4 + 8u + i * 4u, 0u);
	}
	EXPECT_WRITE(f, base + 22u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
		     0x00010010u);
	if (armed) {
		EXPECT_WRITE(f, base + 23u, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB, cb_addr);
		EXPECT_WRITE(f, base + 24u, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, 0x00fa0301u);
	}
}

/* The 17 writes of a healthy stop on port 1, after a start of 25 writes. */
static void expect_stop_writes(struct fake *f, uint32_t base, uint32_t port, uint32_t fw_base)
{
	uint32_t i;

	EXPECT_WRITE(f, base + 0u, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, 0x00fa0300u);
	EXPECT_WRITE(f, base + 1u, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, 0x00000300u);
	EXPECT_WRITE(f, base + 2u, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_DEBUG, 0x00800000u);
	EXPECT_WRITE(f, base + 3u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
		     0x00010000u);
	EXPECT_WRITE(f, base + 4u, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x8207u);
	EXPECT_WRITE(f, base + 5u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, 0x02000000u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		EXPECT_WRITE(f, base + 6u + i, port, DTV_HDMIAUDIO_BLK_PACKET,
			     DTV_PACKET_SLOT4 + i * 4u, fw_base | i);
	}
	EXPECT_WRITE(f, base + 15u, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
		     0x00010010u);
	EXPECT_WRITE(f, base + 16u, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x18u);
}

/* ---- The pure functions --------------------------------------------------------------------- */

static void test_tmds_hz(void)
{
	/* The fixtures give exactly 74.25 and 148.5 MHz through Pectin's formula. */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x40cu, 0x2036u, 9u) == 74250000u);
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x406u, 0x2036u, 9u) == 148500000u);
	CHECK(dtv_hdmiaudio_tmds_hz(0x92e80000u, 0x40bu, 0x2036u, 9u) == 74250000u);
	/* The ref check is a mask: the bits outside 0x23ff are ignored. */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x40cu, 0x6036u, 9u) == 74250000u);
	/* Every refusal of Pectin's. */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x40cu, 0x2037u, 9u) == 0u); /* ref */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x40cu, 0x2036u, 8u) == 0u); /* post */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x00cu, 0x2036u, 9u) == 0u); /* vco bit 10 */
	CHECK(dtv_hdmiaudio_tmds_hz(0x94a00000u, 0x400u, 0x2036u, 9u) == 0u); /* divider 0 */
	CHECK(dtv_hdmiaudio_tmds_hz(0x14a00000u, 0x40cu, 0x2036u, 9u) == 0u); /* rm bit 31 */
	CHECK(dtv_hdmiaudio_tmds_hz(0x80000000u | 1000u, 0x40cu, 0x2036u, 9u) == 0u); /* VCO low */
	CHECK(dtv_hdmiaudio_tmds_hz(0x93ad097bu, 0x7ffu, 0x2036u, 9u) == 0u); /* TMDS < 25 MHz */
	CHECK(dtv_hdmiaudio_tmds_hz(0x9bc71c72u, 0x401u, 0x2036u, 9u) == 0u); /* TMDS > 600 MHz */
}

static void test_rate_table_and_dreq(void)
{
	const struct dtv_hdmiaudio_rate *r;

	r = dtv_hdmiaudio_rate(48000u);
	CHECK(r != NULL && r->n == 6144u && r->mai_divider == (2250u << 8) && r->mai_code == 9u &&
	      r->iec_code == 2u);
	r = dtv_hdmiaudio_rate(44100u);
	CHECK(r != NULL && r->n == 6272u && r->mai_divider == ((120000u << 8) | 48u) &&
	      r->mai_code == 8u && r->iec_code == 0u);
	r = dtv_hdmiaudio_rate(32000u);
	CHECK(r != NULL && r->n == 4096u && r->mai_divider == (3375u << 8) && r->mai_code == 7u &&
	      r->iec_code == 3u);
	CHECK(dtv_hdmiaudio_rate(96000u) == NULL);
	CHECK(dtv_hdmiaudio_rate(0u) == NULL);
	CHECK(dtv_hdmiaudio_dreq(0x41fa000au) == 10u);
	CHECK(dtv_hdmiaudio_dreq(0x41fa0011u) == 17u);
	CHECK(dtv_hdmiaudio_dreq(0u) == 0u);
	/* The stepping moves the DREQs: C0/C1 (HVS 0x53) 10 and 17, D0 (0x54) 12 and 13. */
	CHECK(dtv_hdmiaudio_dmas(0u, 0x53u) == 0x41fa000au);
	CHECK(dtv_hdmiaudio_dmas(1u, 0x53u) == 0x41fa0011u);
	CHECK(dtv_hdmiaudio_dmas(0u, 0x54u) == 0x41fa000cu);
	CHECK(dtv_hdmiaudio_dmas(1u, 0x54u) == 0x41fa000du);
	CHECK(dtv_hdmiaudio_dreq(dtv_hdmiaudio_dmas(1u, 0x54u)) == 13u);
	CHECK(dtv_hdmiaudio_dmas(2u, 0x54u) == 0u);
	CHECK(dtv_hdmiaudio_dmas(0u, 0x55u) == 0u);
}

static void test_cts(void)
{
	/* The study's table, all three rates at the four pixel clocks. */
	static const uint32_t tmds[4] = {74250000u, 148500000u, 297000000u, 594000000u};
	static const uint32_t want[3][4] = {
	    {74250u, 148500u, 297000u, 594000u}, /* 32 kHz */
	    {82500u, 165000u, 330000u, 660000u}, /* 44.1 kHz */
	    {74250u, 148500u, 297000u, 594000u}, /* 48 kHz */
	};
	static const uint32_t hz[3] = {32000u, 44100u, 48000u};
	uint32_t r, t;

	for (r = 0u; r < 3u; r++) {
		for (t = 0u; t < 4u; t++) {
			CHECK(dtv_hdmiaudio_cts(tmds[t], dtv_hdmiaudio_rate(hz[r])) == want[r][t]);
		}
	}
	/* The rounding: half the divisor is added before the divide, so a .5 goes up. */
	CHECK(dtv_hdmiaudio_cts(74250500u, dtv_hdmiaudio_rate(48000u)) == 74251u);
	CHECK(dtv_hdmiaudio_cts(74250499u, dtv_hdmiaudio_rate(48000u)) == 74250u);
}

/* A naive, bit-by-bit subframe, to cross-check the core's fold. */
static uint32_t naive_subframe(int16_t sample, uint32_t frame, uint32_t channel, uint8_t iec_code)
{
	uint8_t status[5] = {0x04u, 0x00u, 0x00u, iec_code, 0x02u};
	uint32_t bf = frame % 192u;
	uint32_t word = (uint32_t)(uint16_t)sample << 12;
	uint32_t ones = 0u;
	uint32_t i;

	if (bf < 40u && ((status[bf / 8u] >> (bf % 8u)) & 1u) != 0u) {
		word |= 1u << 30;
	}
	for (i = 4u; i <= 30u; i++) {
		if ((word >> i) & 1u) {
			ones++;
		}
	}
	if ((ones & 1u) != 0u) {
		word |= 1u << 31; /* even parity over bits 31:4 */
	}
	return word | (channel != 0u ? 4u : (bf == 0u ? 8u : 2u));
}

static void test_subframe(void)
{
	static const int16_t samples[9] = {0, 1, -1, 3277, -3277, 32767, -32768, 12345, -12345};
	static const uint8_t iecs[3] = {0u, 2u, 3u};
	uint32_t frame, ch, s, e;
	uint32_t w;

	/* The preambles: B on channel 0 at the block's first frame, M on its others, W on
	 * channel 1. */
	w = dtv_hdmiaudio_subframe(0, 0u, 0u, 2u);
	CHECK((w & 0xfu) == 8u);
	CHECK(dtv_hdmiaudio_subframe(0, 1u, 0u, 2u) % 16u == 2u);
	CHECK(dtv_hdmiaudio_subframe(0, 191u, 0u, 2u) % 16u == 2u);
	CHECK(dtv_hdmiaudio_subframe(0, 192u, 0u, 2u) % 16u == 8u); /* the next block's B */
	CHECK(dtv_hdmiaudio_subframe(0, 0u, 1u, 2u) % 16u == 4u);
	CHECK(dtv_hdmiaudio_subframe(0, 5u, 1u, 2u) % 16u == 4u);
	/* The sample sits in bits 27:12. */
	CHECK(((dtv_hdmiaudio_subframe(0x1234, 7u, 0u, 2u) >> 12) & 0xffffu) == 0x1234u);
	CHECK(((dtv_hdmiaudio_subframe(-1, 7u, 0u, 2u) >> 12) & 0xffffu) == 0xffffu);
	CHECK(((dtv_hdmiaudio_subframe(-32768, 7u, 0u, 2u) >> 12) & 0xffffu) == 0x8000u);
	/* The channel-status bits: byte 0 is 0x04 (bit 2), byte 3 the rate code, byte 4 0x02
	 * (bit 1); frame 0's own bit is 0. */
	CHECK(((dtv_hdmiaudio_subframe(0, 0u, 0u, 2u) >> 30) & 1u) == 0u);
	CHECK(((dtv_hdmiaudio_subframe(0, 2u, 0u, 2u) >> 30) & 1u) == 1u);
	CHECK(((dtv_hdmiaudio_subframe(0, 25u, 0u, 2u) >> 30) & 1u) == 1u); /* rate code 2, bit 1 */
	CHECK(((dtv_hdmiaudio_subframe(0, 24u, 0u, 2u) >> 30) & 1u) == 0u);
	CHECK(((dtv_hdmiaudio_subframe(0, 33u, 0u, 2u) >> 30) & 1u) == 1u); /* 0x02, bit 1 */
	CHECK(((dtv_hdmiaudio_subframe(0, 40u, 0u, 2u) >> 30) & 1u) == 0u); /* past byte 4 */
	CHECK(((dtv_hdmiaudio_subframe(0, 25u, 0u, 0u) >> 30) & 1u) == 0u); /* rate code 0 */
	/* Even parity over bits 31:4, everywhere, and equal to the naive word. */
	for (frame = 0u; frame < DTV_HDMIAUDIO_RING_FRAMES; frame++) {
		for (ch = 0u; ch < 2u; ch++) {
			for (s = 0u; s < 9u; s++) {
				for (e = 0u; e < 3u; e++) {
					w = dtv_hdmiaudio_subframe(samples[s], frame, ch, iecs[e]);
					CHECK((__builtin_popcount(w & 0xfffffff0u) & 1u) == 0u);
					CHECK(w == naive_subframe(samples[s], frame, ch, iecs[e]));
				}
			}
		}
	}
}

static void test_info_frame(void)
{
	uint32_t words[DTV_HDMIAUDIO_INFO_WORDS];
	uint32_t i;

	dtv_hdmiaudio_info_frame(words);
	CHECK(words[0] == 0x000a0184u);
	CHECK(words[1] == 0x00000170u);
	for (i = 2u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		CHECK(words[i] == 0u);
	}
}

static void test_dma_cb(void)
{
	struct dtv_hdmiaudio_dma_cb cb;
	uint64_t samples = 0x10000000ull;
	uint64_t block = samples + DTV_HDMIAUDIO_DMA_BYTES;

	/* HDMI0: DREQ 10, the FIFO at 0x107c72001c. */
	CHECK(dtv_hdmiaudio_dma_cb(&cb, samples, block, 0x107c72001cull, 10u));
	CHECK(cb.transfer_info == 0x9404u);
	CHECK(cb.source == 0x10000000u);
	CHECK(cb.source_info == 0x5000u);
	CHECK(cb.dest == 0x7c72001cu);
	CHECK(cb.dest_info == 0x10u);
	CHECK(cb.length == DTV_HDMIAUDIO_DMA_BYTES);
	CHECK(cb.next == 0x800c00u); /* the block itself, >> 5 */
	CHECK(cb.reserved == 0u);
	/* HDMI1: DREQ 17, the FIFO at 0x107c72003c; a ring above 4 GiB sets the high word. */
	CHECK(dtv_hdmiaudio_dma_cb(&cb, 0x100000000ull, 0x100000000ull + DTV_HDMIAUDIO_DMA_BYTES,
				   0x107c72003cull, 17u));
	CHECK(cb.transfer_info == 0xa204u);
	CHECK(cb.source == 0u);
	CHECK(cb.source_info == (1u | 0x5000u));
	CHECK(cb.dest == 0x7c72003cu);
	CHECK(cb.next == ((0x100000000ull + DTV_HDMIAUDIO_DMA_BYTES) >> 5));
	/* Every refusal of Pectin's. */
	CHECK(!dtv_hdmiaudio_dma_cb(NULL, samples, block, 0x107c72001cull, 10u));
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, 0u, block, 0x107c72001cull, 10u));
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, 0u, 0x107c72001cull, 10u));
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block, 0u, 10u));
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block, 0x107c72001dull, 10u));  /* fifo & 3 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block, 0x10000000000ull, 10u)); /* fifo >= 2^40 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block, 0x107c72001cull, 0u));	  /* dreq 0 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block, 0x107c72001cull, 32u));  /* dreq 32 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples + 4u, block, 0x107c72001cull, 10u));  /* & 15 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, block + 16u, 0x107c72001cull, 10u)); /* & 31 */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, 0xffff0000ull, 0xffff0000ull + DTV_HDMIAUDIO_DMA_BYTES,
				    0x107c72001cull, 10u)); /* crosses 4 GiB */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, samples, samples + 0x100u, 0x107c72001cull,
				    10u)); /* the block inside the ring */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, 0x1000000000ull - DTV_HDMIAUDIO_DMA_BYTES + 0x1000ull,
				    block, 0x107c72001cull, 10u)); /* past 64 GiB */
}

static void test_position(void)
{
	uint64_t ring = 0x10000000ull;

	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u, 0u) == 0);
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u + 8u * 100u, 0u) == 100);
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u + 8u * 12287u, 0u) == 12287);
	/* A read at the very end, before the reload, is the last frame. */
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u + DTV_HDMIAUDIO_DMA_BYTES, 0u) == 12287);
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u + DTV_HDMIAUDIO_DMA_BYTES + 8u, 0u) == -1);
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u - 8u, 0u) == -1);
	/* The high 8 bits of the address come from SRC_INFO's low byte. */
	CHECK(dtv_hdmiaudio_position(0x100000000ull, 0u, 1u) == 0);
	CHECK(dtv_hdmiaudio_position(0x100000000ull, 8u * 5u, 1u) == 5);
	CHECK(dtv_hdmiaudio_position(ring, 0x10000000u, 0x100u) == 0); /* bits above 8 ignored */
	CHECK(dtv_hdmiaudio_position(0x100000000ull, 0u, 2u) == -1);   /* another 4 GiB bank */
}

/* ---- The probe ------------------------------------------------------------------------------ */

static void test_probe(void)
{
	struct fake f;

	fake_reset(&f);
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, -1) == 1); /* HDMI1 is up, HDMI0 is not */
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, 0) == 1);	/* the console's port is down */
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, 1) == 1);
	CHECK(f.nwrites == 0u); /* the probe touches nothing */
	CHECK(log_has(&f, "HDMI0 link: hotplug=0x00000000 scheduler=0x00000000"));
	CHECK(log_has(&f, "HDMI1 link: hotplug=0x00000001 scheduler=0x00000002"));
	CHECK(log_has(&f, "HDMI1 TMDS 74250000 Hz: 48000 Hz would use N=6144 CTS=74250"));
	CHECK(log_has(&f, "HDMI0 TMDS clock not derivable"));
	CHECK(log_has(&f, "HDMI1 MAI ctl=0x00000000"));
	CHECK(log_has(&f, "HDMI1 carries the picture"));
	/* Neither port up: -1, and said. */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG, 0u);
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, -1) == -1);
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, 1) == -1);
	CHECK(f.nwrites == 0u);
	CHECK(log_has(&f, "no port's link checks pass"));
	/* Both up: the first is picked, or the one that shows the console's frame. */
	fake_reset(&f);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG, 1u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_SCHEDULER, 2u);
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, -1) == 0);
	CHECK(log_has(&f, "HDMI0 carries the picture"));
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, 0) == 0);
	CHECK(!log_has(&f, "HDMI1 carries the picture"));
	CHECK(dtv_hdmiaudio_probe(&kOps, &f, 48000u, 1) == 1);
	CHECK(log_has(&f, "HDMI1 carries the picture"));
}

/* ---- The start and the stop ----------------------------------------------------------------- */

static void test_start_sequence(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	uint32_t i;

	fake_reset(&f);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == 0);
	CHECK(s.running);
	CHECK(s.tmds_hz == 74250000u);
	CHECK(s.cts == 74250u);
	CHECK(s.rate != NULL && s.rate->hz == 48000u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		CHECK(s.fw_info[i] == (0xf0000100u | i)); /* the firmware's words, saved */
	}
	CHECK(f.nwrites == 25u);
	expect_start_writes(&f, 0u, 1u, 0x08u, 0x08080e1cu, 0x800c00u, true);
	/* Every wait took its first read: no delay at all on a healthy board. */
	CHECK(f.delay_calls == 0u);
	CHECK(log_has(&f, "playing 48000 Hz stereo: TMDS 74250000 Hz, N=6144 CTS=74250"));
	/* A second start while running is refused, and writes nothing. */
	CHECK(dtv_hdmiaudio_start(&s, 1u, 48000u) == DTV_HDMIAUDIO_EBUSY);
	CHECK(f.nwrites == 25u);
}

static void test_start_port0_hvs53(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;

	/* The monitor on HDMI0 instead, and the HVS of revision 0x53: the other gate bit and
	 * the other MAI thresholds. */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG, 0u);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_SCHEDULER, 0u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG, 1u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_SCHEDULER, 2u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_REF, 0x2036u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_POST, 9u);
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_VCO, 0x406u); /* 148.5 MHz */
	set_reg(&f, 0u, DTV_HDMIAUDIO_BLK_RM, DTV_RM_OFFSET, 0x94a00000u);
	CHECK(start_on(&f, &s, 0u, 0x41fa000au, 0x53u, 0x20000000ull) == 0);
	CHECK(s.running);
	CHECK(s.tmds_hz == 148500000u);
	CHECK(s.cts == 148500u);
	CHECK(f.nwrites == 25u);
	/* The gate bit of port 0, the 0x53 thresholds, the CTS of 148.5 MHz, the ring's CB. */
	EXPECT_WRITE(&f, 0u, 0u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x10u);
	EXPECT_WRITE(&f, 6u, 0u, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_THR, 0x10101c1cu);
	EXPECT_WRITE(&f, 11u, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS0, 0x24414u);
	EXPECT_WRITE(&f, 12u, 0u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS1, 0x24414u);
	EXPECT_WRITE(&f, 23u, 0u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB, 0x1000c00u);
	EXPECT_WRITE(&f, 24u, 0u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, 0x00fa0301u);
	CHECK(f.delay_calls == 0u);
}

static void test_stop_restores(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	uint32_t i;

	fake_reset(&f);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == 0);
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	CHECK(!s.running);
	CHECK(f.nwrites == 42u);
	expect_stop_writes(&f, 25u, 1u, 0xf0000100u);
	CHECK(f.delay_calls == 0u);
	/* The hardware is back to what the firmware had. */
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) == 0x18u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS) == 0x300u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u) ==
		      (0xf0000100u | i));
	}
	CHECK(log_has(&f, "audio stopped, the firmware's words and the DVP gate restored"));
	/* Idempotent: a second stop writes nothing. */
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	CHECK(f.nwrites == 42u);
}

static void test_refusals_write_nothing(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;

	/* The link down: before any write. */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG, 0u);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_ENODEV);
	CHECK(f.nwrites == 0u);
	CHECK(!s.running);
	CHECK(log_has(&f, "link down"));
	/* The packet RAM disabled: before any write. */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, DTV_HDMI_AUDIO_SLOT);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_ENODEV);
	CHECK(f.nwrites == 0u);
	CHECK(log_has(&f, "packet RAM disabled"));
	/* The DMA busy: before any write. */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, DTV_DMA_ACTIVE);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_EBUSY);
	CHECK(f.nwrites == 0u);
	CHECK(log_has(&f, "DMA10 busy"));
	/* The PHY/RM words refused: before any write (the DVP ungate comes after). */
	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_REF, 0x2037u);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_ENODEV);
	CHECK(f.nwrites == 0u);
	CHECK(log_has(&f, "PHY/RM values refused"));
	/* A rate outside the table, and a port that does not exist. */
	fake_reset(&f);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == 0);
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	fake_reset(&f);
	{
		struct dtv_hdmiaudio_config cfg = {0x41fa0011u, 0x54u, 0x10000000ull, 0u};

		CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == 0);
		CHECK(dtv_hdmiaudio_start(&s, 1u, 12345u) == DTV_HDMIAUDIO_EINVAL);
		CHECK(dtv_hdmiaudio_start(&s, 2u, 48000u) == DTV_HDMIAUDIO_EINVAL);
		CHECK(f.nwrites == 0u);
	}
}

static void test_dma_never_active(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	uint32_t i;

	fake_reset(&f);
	f.dma_go_active = false; /* the channel never starts */
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_EIO);
	CHECK(!s.running);
	CHECK(!s.dma_stuck);
	/* The wait was bounded: 100 tries of 10 us, and not one more. */
	CHECK(f.delay_calls == 100u);
	CHECK(f.delay_us_total == 1000u);
	CHECK(log_has(&f, "DMA10 did not go active"));
	CHECK(log_has(&f, "start: failed, undone"));
	/* The whole start was undone: the halt, the firmware's words, the gate. */
	CHECK(f.nwrites == 42u);
	expect_start_writes(&f, 0u, 1u, 0x08u, 0x08080e1cu, 0x800c00u, true);
	expect_stop_writes(&f, 25u, 1u, 0xf0000100u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) == 0x18u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u) ==
		      (0xf0000100u | i));
	}
}

static void test_slot_never_idle(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;

	fake_reset(&f);
	f.slot_idle_delay = 0xffffffffu; /* the slot never goes idle */
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_EIO);
	CHECK(!s.running);
	CHECK(!s.slot_taken);
	/* Bounded: 100 tries of 1 ms. */
	CHECK(f.delay_calls == 100u);
	CHECK(f.delay_us_total == 100000u);
	CHECK(log_has(&f, "audio InfoFrame slot did not go idle"));
	/* Only the ungate, the park, the re-enable of the firmware's slot, and the re-gate. */
	CHECK(f.nwrites == 4u);
	EXPECT_WRITE(&f, 0u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x08u);
	EXPECT_WRITE(&f, 1u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010000u);
	EXPECT_WRITE(&f, 2u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010010u);
	EXPECT_WRITE(&f, 3u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x18u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
	/* The MAI, the packet RAM and the DMA were never touched. */
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4) == 0xf0000100u);
}

static void test_infoframe_never_starts(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	uint32_t i;

	fake_reset(&f);
	f.slot_active_delay = 0xffffffffu; /* our InfoFrame never starts transmitting */
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_EIO);
	CHECK(!s.running);
	CHECK(f.delay_calls == 100u);
	CHECK(f.delay_us_total == 100000u);
	CHECK(log_has(&f, "audio InfoFrame did not start"));
	/* Everything up to the enable was written, and all of it undone; the DMA never armed. */
	CHECK(f.nwrites == 37u);
	expect_start_writes(&f, 0u, 1u, 0x08u, 0x08080e1cu, 0x800c00u, false);
	EXPECT_WRITE(&f, 23u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010000u);
	EXPECT_WRITE(&f, 24u, 1u, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x8207u);
	EXPECT_WRITE(&f, 25u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, 0x02000000u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		EXPECT_WRITE(&f, 26u + i, 1u, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u,
			     0xf0000100u | i);
	}
	EXPECT_WRITE(&f, 35u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010010u);
	EXPECT_WRITE(&f, 36u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x18u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) == 0x18u);
}

static void test_mai_busy(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;

	fake_reset(&f);
	set_reg(&f, 1u, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x3028u); /* already on */
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == DTV_HDMIAUDIO_EBUSY);
	CHECK(!s.running);
	CHECK(log_has(&f, "MAI already enabled"));
	/* The ungate happened before the guard, and was undone; nothing else was touched. */
	CHECK(f.nwrites == 2u);
	EXPECT_WRITE(&f, 0u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x08u);
	EXPECT_WRITE(&f, 1u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x18u);
	CHECK(f.delay_calls == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
}

static void test_dma_stuck(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;

	fake_reset(&f);
	CHECK(start_on(&f, &s, 1u, 0x41fa0011u, 0x54u, 0x10000000ull) == 0);
	f.dma_reset_clears_cb = false; /* the reset does not clear the control block */
	CHECK(dtv_hdmiaudio_stop(&s) == DTV_HDMIAUDIO_EIO);
	CHECK(s.dma_stuck);
	CHECK(!s.running);
	/* The CB wait was bounded: 100 tries of 10 us. */
	CHECK(f.delay_calls == 100u);
	CHECK(f.delay_us_total == 1000u);
	CHECK(log_has(&f, "DMA10 did not reset"));
	CHECK(log_has(&f, "the ring stays pinned"));
	/* The rest of the stop still ran: the firmware's words and the gate are restored. */
	CHECK(f.nwrites == 42u);
	expect_stop_writes(&f, 25u, 1u, 0xf0000100u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) == 0x18u);
	/* A stuck channel refuses every later start, and writes nothing. */
	CHECK(dtv_hdmiaudio_start(&s, 1u, 48000u) == DTV_HDMIAUDIO_EIO);
	CHECK(f.nwrites == 42u);
	CHECK(log_has(&f, "still stuck"));
}

static void test_config_refused(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	struct dtv_hdmiaudio_config cfg = {0x41fa0011u, 0x54u, 0x10000000ull, 0u};

	fake_reset(&f);
	cfg.hvs_version = 0x99u;
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	cfg.hvs_version = 0x54u;
	cfg.dmas = 0x41fa0000u; /* DREQ 0 */
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	cfg.dmas = 0x41fa0011u;
	cfg.ring_phys = 0x10000010ull; /* not 32-byte aligned */
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	cfg.ring_phys = 0u;
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	cfg.flags = 0x2u; /* an unknown flag */
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	cfg.flags = 0u;
	CHECK(dtv_hdmiaudio_init(NULL, &kOps, &f, &cfg) == DTV_HDMIAUDIO_EINVAL);
	CHECK(f.nwrites == 0u);
	/* A stop on a state that never started writes nothing. */
	memset(&s, 0, sizeof(s));
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	CHECK(f.nwrites == 0u);
}

/* ---- The feed mode (dtvhdmiaudio=3) ---------------------------------------------------------- */

static void test_start_feed(void)
{
	struct fake f;
	struct dtv_hdmiaudio_state s;
	struct dtv_hdmiaudio_config cfg = {0x41fa0011u, 0x54u, 0u, DTV_HDMIAUDIO_CFG_FEED};
	uint32_t i;

	/* The FEED flag takes a zero ring address (there is no DMA ring); without it, zero is
	 * still refused (test_config_refused). */
	fake_reset(&f);
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == 0);
	CHECK(f.nwrites == 0u);

	/* The start: every write of the mode-2 sequence but the two DMA-arm writes. */
	fake_reset(&f);
	CHECK(dtv_hdmiaudio_init(&s, &kOps, &f, &cfg) == 0);
	CHECK(dtv_hdmiaudio_start(&s, 1u, 48000u) == 0);
	CHECK(s.running);
	CHECK(!s.dma_armed);
	CHECK(f.nwrites == 23u);
	expect_start_writes(&f, 0u, 1u, 0x08u, 0x08080e1cu, 0x800c00u, false);
	/* The DMA channel was never touched. */
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS) == 0u);
	CHECK(log_has(&f, "the DMA stays idle, the processor feeds the MAI FIFO"));
	CHECK(f.delay_calls == 0u);

	/* The stop: the firmware's words and the gate restored, and no DMA halt either (the
	 * channel was never armed). */
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	CHECK(!s.running);
	CHECK(f.nwrites == 37u);
	EXPECT_WRITE(&f, 23u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010000u);
	EXPECT_WRITE(&f, 24u, 1u, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, 0x8207u);
	EXPECT_WRITE(&f, 25u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, 0x02000000u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		EXPECT_WRITE(&f, 26u + i, 1u, DTV_HDMIAUDIO_BLK_PACKET,
			     DTV_PACKET_SLOT4 + i * 4u, 0xf0000100u | i);
	}
	EXPECT_WRITE(&f, 35u, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, 0x00010010u);
	EXPECT_WRITE(&f, 36u, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, 0x18u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB) == 0u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) == 0x00010010u);
	CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) == 0x18u);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		CHECK(reg(&f, 1u, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u) ==
		      (0xf0000100u | i));
	}
	/* Idempotent: a second stop writes nothing. */
	CHECK(dtv_hdmiaudio_stop(&s) == 0);
	CHECK(f.nwrites == 37u);
}

/* ---- The shared ring (dtv_hdmiaudio_ring.h) --------------------------------------------------- */

/* A ring over one fixed buffer, as the kernel's makeSharedRing() and the plug-in's mapping see
 * it: the header, then the frames.  R_FRAMES is a small power of two so the wrap comes quickly
 * (8192, the real ring, is a power of two too). */
#define R_FRAMES 8u
struct ring_fixture {
	struct dtv_hdmiaudio_ring_header h;
	int16_t samples[R_FRAMES * 2u];
};

static void ring_reset(struct ring_fixture *r)
{
	memset(r, 0, sizeof(*r));
	dtv_hdmiaudio_ring_init(&r->h, R_FRAMES);
}

static void test_ring(void)
{
	struct ring_fixture r;
	int16_t in[R_FRAMES * 2u];
	int16_t out[2];
	uint32_t i;

	for (i = 0u; i < R_FRAMES * 2u; i++) {
		in[i] = (int16_t)(100 + i);
	}
	/* The header: the magic, a power-of-two capacity, the samples right after it. */
	ring_reset(&r);
	CHECK(dtv_hdmiaudio_ring_ok(&r.h));
	CHECK(r.h.frames == R_FRAMES && r.h.write_index == 0u && r.h.read_index == 0u &&
	      r.h.playing == 0u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 0u);
	CHECK(dtv_hdmiaudio_ring_samples(&r.h) == r.samples);
	r.h.magic = 0u;
	CHECK(!dtv_hdmiaudio_ring_ok(&r.h));
	ring_reset(&r);
	r.h.frames = 3u; /* not a power of two */
	CHECK(!dtv_hdmiaudio_ring_ok(&r.h));

	/* Empty: the consumer gets false. */
	ring_reset(&r);
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));

	/* Put three frames, get them back in order, then empty again. */
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 3u) == 3u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 3u);
	for (i = 0u; i < 3u; i++) {
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
		CHECK(out[0] == (int16_t)(100 + 2u * i) && out[1] == (int16_t)(101 + 2u * i));
	}
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 0u);

	/* Full: the ring takes exactly `frames` frames and never overruns -- a write to a full
	 * ring writes nothing, so the producer can count the skipped frames. */
	ring_reset(&r);
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, R_FRAMES) == R_FRAMES);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == R_FRAMES);
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 1u) == 0u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == R_FRAMES);
	for (i = 0u; i < R_FRAMES; i++) {
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
		CHECK(out[0] == (int16_t)(100 + 2u * i) && out[1] == (int16_t)(101 + 2u * i));
	}
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));

	/* Wrap: six in, six out, then four more -- the last two land in slots 0 and 1. */
	ring_reset(&r);
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, R_FRAMES - 2u) == R_FRAMES - 2u);
	for (i = 0u; i < R_FRAMES - 2u; i++) {
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
	}
	for (i = 0u; i < R_FRAMES * 2u; i++) {
		in[i] = (int16_t)(200 + i);
	}
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 4u) == 4u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 4u);
	CHECK(r.samples[2u * 6u] == 200 && r.samples[2u * 7u] == 202 &&
	      r.samples[2u * 0u] == 204 && r.samples[2u * 1u] == 206);
	for (i = 0u; i < 4u; i++) {
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
		CHECK(out[0] == (int16_t)(200 + 2u * i) && out[1] == (int16_t)(201 + 2u * i));
	}
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));

	/* The free-running indices across the 2^32 wrap: a power-of-two capacity divides 2^32,
	 * so the slots stay consecutive through it and write - read stays exact. */
	ring_reset(&r);
	r.h.write_index = 0xfffffffeu; /* slot 6: four frames from here cross the wrap */
	r.h.read_index = 0xfffffffeu;
	for (i = 0u; i < R_FRAMES * 2u; i++) {
		in[i] = (int16_t)(300 + i);
	}
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 4u) == 4u);
	CHECK(r.h.write_index == 2u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 4u);
	CHECK(r.samples[2u * 6u] == 300 && r.samples[2u * 7u] == 302 &&
	      r.samples[2u * 0u] == 304 && r.samples[2u * 1u] == 306);
	for (i = 0u; i < 4u; i++) {
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
		CHECK(out[0] == (int16_t)(300 + 2u * i) && out[1] == (int16_t)(301 + 2u * i));
	}
	CHECK(r.h.read_index == 2u);
	CHECK(dtv_hdmiaudio_ring_used(&r.h) == 0u);
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));

	/* A corrupt pair of indices (used > frames) reads as empty and writes nothing; a header
	 * without a capacity does neither. */
	ring_reset(&r);
	r.h.write_index = 0u;
	r.h.read_index = 0xfffffff7u; /* used would be 9, more than the 8 frames */
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 1u) == 0u);
	ring_reset(&r);
	r.h.frames = 0u;
	CHECK(!dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
	/* a producer that rewrites the shared capacity cannot steer the consumer past the ring:
	 * the consumer masks with its own R_FRAMES, whatever h.frames says */
	{
		int16_t one[2] = {7, -7};
		__typeof__(r) saved = r;

		(void)dtv_hdmiaudio_ring_put(&r.h, one, 1u);
		r.h.frames = 0x80000000u;
		r.h.read_index += 0x40000000u;
		r.h.write_index = r.h.read_index + 1u;
		CHECK(dtv_hdmiaudio_ring_get(&r.h, R_FRAMES, out));
		CHECK(r.h.read_index == r.h.write_index);
		r = saved;
	}
	CHECK(dtv_hdmiaudio_ring_put(&r.h, in, 1u) == 0u);

	/* The plug-in's float-to-int16 clamp: [-1, 1] scaled by 32768, anything outside clamped,
	 * NaN to -32768 rather than an out-of-range cast. */
	CHECK(dtv_hdmiaudio_ring_clip(0.0f) == 0);
	CHECK(dtv_hdmiaudio_ring_clip(1.0f) == 32767);
	CHECK(dtv_hdmiaudio_ring_clip(-1.0f) == -32768);
	CHECK(dtv_hdmiaudio_ring_clip(2.5f) == 32767);
	CHECK(dtv_hdmiaudio_ring_clip(-2.5f) == -32768);
	CHECK(dtv_hdmiaudio_ring_clip(0.5f) == 16384);
	CHECK(dtv_hdmiaudio_ring_clip(-0.5f) == -16384);
	CHECK(dtv_hdmiaudio_ring_clip(0.25f) == 8192);
	CHECK(dtv_hdmiaudio_ring_clip(-0.25f) == -8192);
	CHECK(dtv_hdmiaudio_ring_clip(0.99999f) == 32767);
	CHECK(dtv_hdmiaudio_ring_clip(NAN) == -32768); /* NaN */

	/* The volume: a steady gain, a ramp that ends on its target, silence, and a gain of 1 that
	 * changes nothing. */
	{
		const float in[8] = {0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f};
		int16_t out[8];
		uint32_t i;

		dtv_hdmiaudio_ring_mix(out, in, 4u, 1.0f, 1.0f);
		for (i = 0u; i < 8u; i++) {
			CHECK(out[i] == dtv_hdmiaudio_ring_clip(in[i]));
		}
		dtv_hdmiaudio_ring_mix(out, in, 4u, 0.5f, 0.5f);
		for (i = 0u; i < 8u; i++) {
			CHECK(out[i] == ((i & 1u) != 0u ? -8192 : 8192));
		}
		dtv_hdmiaudio_ring_mix(out, in, 4u, 0.0f, 1.0f);
		CHECK(out[0] == 4096 && out[2] == 8192 && out[4] == 12288 && out[6] == 16384);
		CHECK(out[1] == -4096 && out[7] == -16384);
		dtv_hdmiaudio_ring_mix(out, in, 4u, 1.0f, 0.0f);
		CHECK(out[0] == 12288 && out[6] == 0 && out[7] == 0);
		dtv_hdmiaudio_ring_mix(out, in, 4u, 0.0f, 0.0f);
		for (i = 0u; i < 8u; i++) {
			CHECK(out[i] == 0);
		}
	}
}

/* A DMA that loops over the ring, a plug-in that writes 512 frames at a time: what the DMA reads
 * is what the plug-in wrote, once and in order, with silence only where nothing was queued. */
static int16_t feed_sample(uint32_t subframe) /* the 16-bit sample back out of a subframe */
{
	return (int16_t)(subframe >> 12);
}

static void test_dma_feed(void)
{
	static uint32_t ring[DTV_HDMIAUDIO_RING_FRAMES * 2u];
	static uint32_t share_words[DTV_HDMIAUDIO_RING_BYTES(DTV_HDMIAUDIO_FEED_FRAMES) / 4u];
	struct dtv_hdmiaudio_ring_header *share = (struct dtv_hdmiaudio_ring_header *)share_words;
	struct dtv_hdmiaudio_feed f;
	struct dtv_hdmiaudio_feed_step st;
	uint32_t pos = 5000u, i, t, wrong = 0u, status = 0u, heard = 0u, underruns = 0u, gaps = 0u;
	uint32_t next = 1u;    /* the next value the plug-in writes, 1..30000 */
	uint32_t expect = 1u;  /* the next value the DMA should read */
	bool sounding = false; /* the DMA is inside a sound */

	CHECK(feed_sample(dtv_hdmiaudio_subframe(-1234, 7u, 1u, 2u)) == -1234);
	dtv_hdmiaudio_ring_init(share, DTV_HDMIAUDIO_FEED_FRAMES);
	dtv_hdmiaudio_feed_silence(ring, 2u);
	for (i = 0u; i < DTV_HDMIAUDIO_RING_FRAMES; i++) {
		wrong += ring[2u * i] != dtv_hdmiaudio_subframe(0, i, 0u, 2u) ||
			 ring[2u * i + 1u] != dtv_hdmiaudio_subframe(0, i, 1u, 2u);
	}
	CHECK(wrong == 0u);
	dtv_hdmiaudio_feed_begin(&f, pos);
	/* 4 ms steps of 192 frames, uneven: 60 s of them.  The plug-in writes 512 frames when
	 * 512 were played, stops for 0.1 s twice, and one step comes 6000 frames late. */
	uint64_t clock = 0u, asked = 0u;
	for (t = 0u; t < 15000u; t++) {
		uint32_t n = t == 9000u ? 6000u : 96u + (t * 37u) % 193u;

		for (i = 0u; i < n; i++) {
			int16_t l = feed_sample(ring[2u * pos]), r = feed_sample(ring[2u * pos + 1u]);

			status += ring[2u * pos] != dtv_hdmiaudio_subframe(l, pos, 0u, 2u);
			if (l != 0) {
				wrong += (uint32_t)l != expect || r != -l;
				expect = expect % 30000u + 1u;
				heard++;
				sounding = true;
			} else if (sounding) {
				sounding = false;
				gaps++;
			}
			pos = (pos + 1u) % DTV_HDMIAUDIO_RING_FRAMES;
		}
		clock += n;
		dtv_hdmiaudio_feed_step(&f, &st, ring, share, DTV_HDMIAUDIO_FEED_FRAMES, pos, 2u);
		CHECK(st.advance == n && !st.back);
		if (t % 500u == 250u) { /* a position a little behind: held, nothing moves */
			uint64_t played = f.played, written = f.written;

			dtv_hdmiaudio_feed_step(
			    &f, &st, ring, share, DTV_HDMIAUDIO_FEED_FRAMES,
			    (pos + DTV_HDMIAUDIO_RING_FRAMES - 16u) % DTV_HDMIAUDIO_RING_FRAMES, 2u);
			CHECK(st.back && st.advance == 0u && f.played == played && f.written == written);
		}
		CHECK(f.written >= f.played + DTV_HDMIAUDIO_FEED_MIN);
		CHECK(f.written <= f.played + DTV_HDMIAUDIO_FEED_LEAD);
		underruns += st.underrun;
		for (; asked + 512u <= clock; asked += 512u) {
			int16_t pcm[1024];

			if ((t >= 3000u && t < 3025u) || (t >= 6000u && t < 6025u)) {
				continue; /* the plug-in's client stops */
			}
			for (i = 0u; i < 512u; i++) {
				pcm[2u * i] = (int16_t)(next + i > 30000u ? next + i - 30000u : next + i);
				pcm[2u * i + 1u] = (int16_t)-pcm[2u * i];
			}
			next = (next + 511u) % 30000u + 1u;
			CHECK(dtv_hdmiaudio_ring_put(share, pcm, 512u) == 512u);
		}
	}
	CHECK(wrong == 0u);
	CHECK(status == 0u);
	CHECK(heard > 2700000u);
	CHECK(underruns == 3u); /* the two stops and the late step, each heard once */
	CHECK(gaps == 3u);
	/* Two full turns with nothing written: nothing but silence is left to read. */
	for (t = 0u; t < 128u; t++) {
		pos = (pos + 192u) % DTV_HDMIAUDIO_RING_FRAMES;
		dtv_hdmiaudio_feed_step(&f, &st, ring, share, DTV_HDMIAUDIO_FEED_FRAMES, pos, 2u);
	}
	for (i = 0u, wrong = 0u; i < DTV_HDMIAUDIO_RING_FRAMES; i++) {
		wrong += feed_sample(ring[2u * i]) != 0;
	}
	CHECK(wrong <= DTV_HDMIAUDIO_FEED_KEEP);
	CHECK(st.silence == 192u && !st.underrun && st.fed == 0u);
	/* Corrupt indices of the plug-in's: silence, and no read outside. */
	share->write_index = share->read_index + DTV_HDMIAUDIO_FEED_FRAMES + 1u;
	dtv_hdmiaudio_feed_step(&f, &st, ring, share, DTV_HDMIAUDIO_FEED_FRAMES, pos, 2u);
	CHECK(st.fed == 0u && st.advance == 0u);
}

int main(void)
{
	test_dma_feed();
	test_tmds_hz();
	test_rate_table_and_dreq();
	test_cts();
	test_subframe();
	test_info_frame();
	test_dma_cb();
	test_position();
	test_probe();
	test_start_sequence();
	test_start_port0_hvs53();
	test_stop_restores();
	test_refusals_write_nothing();
	test_dma_never_active();
	test_slot_never_idle();
	test_infoframe_never_starts();
	test_mai_busy();
	test_dma_stuck();
	test_config_refused();
	test_start_feed();
	test_ring();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
