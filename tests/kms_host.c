/*
 * A fake BCM2712 display block, both HDMI ports of it, for a test of kexts/DtvGraphics/dtv_kms.c on
 * the host.  Built and run by tests/test_dtv_kms.py with dtv_kms.c and dtv_hvs.c, under ASan and
 * UBSan.
 *
 * One port is the firmware's: it shows the console, as the bench's HDMI1 does (its list is the one
 * read there: docs/facts.md, "The HVS6 of the board").  The other is ours to light.  The fake keeps
 * the registers of both by their physical addresses, finds the block of each access through
 * dtv_kms_bank_at() as the kext does, and is strict: a VIOLATION fails the test.  It is one to:
 *   - write a block of the other port, a register of another channel, a list that is not ours, a
 * bit of a shared register that is not our port's, or a register that the reference never writes;
 *   - lower a clock, or ask for more than its largest;
 *   - clear HD's ENABLE;
 *   - write a word of a list, or of a filter, that a running channel reads or has armed;
 *   - name in LPTRS a list that is not written whole, or not behind a barrier;
 *   - go out of the reference's order (Pectin 8faf196, drivers/display/: phy_sequence.hpp,
 *     output_engine.hpp, pixel_pipeline.hpp, output_completion.hpp): the PLL before the clocks and
 *     the reset, its words while it runs, the wires before a frame's rest, the timings in the core
 *     while the pixel clock runs, the valve on before its timings, the video before the valve, the
 *     channel, the colours and the FIFO, the FIFO centred before the video is on and unblanked, and
 *     on the way back the valve or the PHY off before the video;
 *   - look at a register again and again with no delay.
 *
 * And it answers as the chip does: the PLL locks (or never), the pixel clock is what the PLL's
 * words say, frames come from the valve's timings, LPTRS goes to DL at each of them, the scheduler,
 * the packets and the FIFO follow in a few milliseconds, the monitor answers on the I2C, or does
 * not.
 *
 * What the values must be is written from the reference's literals and by hand, or was printed by
 * Pectin's own functions compiled on the host; never taken from the core.  Each check prints a line
 * when it fails; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_hvs.h"
#include "dtv_kms.h"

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

#define CHECK_EQ(got, want)                                                                        \
	do {                                                                                       \
		unsigned long long got_ = (unsigned long long)(got);                               \
		unsigned long long want_ = (unsigned long long)(want);                             \
		checks++;                                                                          \
		if (got_ != want_) {                                                               \
			failures++;                                                                \
			printf("FAIL %s:%d: %s is 0x%llx, not 0x%llx\n", __func__, __LINE__, #got, \
			       got_, want_);                                                       \
		}                                                                                  \
	} while (0)

/* ---- The blocks, as the device tree gives them ----------------------------------------------- */

enum { B_HVS, B_HD, B_CLK, B_HDMI, B_DVP, B_PHY, B_RM, B_PACKET, B_CSC, B_PV, B_DDC, B_KINDS };

static const struct {
	uint64_t at[2]; /* for port 0 and port 1; the same for a shared block */
	uint32_t bytes;
	const char *name;
} kBlocks[B_KINDS] = {
    [B_HVS] = {{0x107c580000u, 0x107c580000u}, 0x1a000u, "HVS"},
    [B_HD] = {{0x107c720000u, 0x107c720000u}, 0x100u, "HD"},
    [B_CLK] = {{0x107c700000u, 0x107c700000u}, 0x10u, "DVP_CLK"},
    [B_HDMI] = {{0x107c701400u, 0x107c706400u}, 0x300u, "HDMI"},
    [B_DVP] = {{0x107c701000u, 0x107c706000u}, 0x200u, "DVP"},
    [B_PHY] = {{0x107c701d00u, 0x107c706d00u}, 0x300u, "PHY"},
    [B_RM] = {{0x107c702000u, 0x107c707000u}, 0x80u, "RM"},
    [B_PACKET] = {{0x107c703800u, 0x107c708800u}, 0x200u, "PACKET"},
    [B_CSC] = {{0x107c700100u, 0x107c700180u}, 0x80u, "CSC"},
    [B_PV] = {{0x107c410000u, 0x107c411000u}, 0x100u, "PV"},
    [B_DDC] = {{0x107d508200u, 0x107d508280u}, 0x58u, "DDC"},
};

#define ENB (1u << 31)
#define RESET (1u << 30)
#define OURS_FIRST 0x700u /* the words that the core may use, whatever the port */
#define OURS_END 0xa00u
#define WORDS 0x1000u
#define LOG_BYTES (64u * 1024u)
#define WRITES 4096u

#define CONSOLE 0x3f400000u

/* ---- The fake ---------------------------------------------------------------------------------
 */

struct lit { /* the blocks of one port */
	uint32_t w[B_KINDS][0xc0];
	bool locked_soon; /* the PLL was let go: it locks at lock_at */
	uint64_t lock_at;
	uint64_t pll_low_at;	 /* when its reset was pulled */
	uint64_t phy_free_at;	 /* when the PHY left its reset */
	uint64_t scheduler_at;	 /* when the HDMI mode was last asked for or let go */
	uint64_t packets_at;	 /* when the packets' register was last written */
	uint32_t packets_before; /* the slots sent until then */
	uint32_t centred;	 /* how many times the FIFO was asked to centre itself */
	uint64_t centred_at;
	uint64_t video_off_at;
	uint32_t core_words, valve_words; /* the timing registers written since the reset */
	uint64_t frame_ns;		  /* the next frame's time */
	uint32_t frames;
};

struct fake {
	uint32_t layout, port; /* ours */
	uint32_t hvs[0x1a000 / 4], hd[0x40], clk[4];
	struct lit p[2];
	bool written[WORDS];	   /* the words of the list memory that the core wrote */
	bool fenced;		   /* a barrier since the last of them */
	uint32_t hz[3], max_hz[3]; /* 13, 14, 16 */
	uint32_t clock_sets;
	int clock_error;
	bool clock_stuck;

	/* What does not go as it should. */
	bool never_locks, valve_stuck, mode_stuck, runs_on, scheduler_stuck, packets_stuck;
	bool fifo_stuck, one_frame; /* our signal stops after its first frame */
	bool never_latches, frozen_clock, bus_stuck;
	uint32_t bad_word; /* this word of the list memory reads back wrong */
	bool split_ok;	   /* the other channels' line buffer may be written */
	uint32_t split_writes;

	/* The monitor on our port. */
	bool monitor;
	uint64_t leaves_us, comes_back_us; /* 0: it does not */
	uint8_t edid[8 * 128];
	uint32_t edid_blocks;
	uint32_t bad_sums[8]; /* how many readings of a block come wrong */
	uint32_t naks;	      /* how many transfers from now on are not answered */
	bool scdc, segments;
	uint32_t scdc_config, scdc_writes, scdc_naks;
	uint32_t segment, offset;
	bool bus_busy, bus_ack;
	uint64_t bus_done_us;
	uint32_t transfers;

	uint64_t now_us;
	uint32_t last_read_at, same_reads, idle_looks;
	uint32_t reads, nwrites;
	struct {
		uint64_t at;
		uint32_t val;
	} writes[WRITES];
	uint32_t violations;
	bool tolerate; /* a scenario that breaks the rules itself, to see that the fake knows */
	uint32_t other_before[B_KINDS][0xc0], hd_before[0x40];
	char log[LOG_BYTES];
	uint32_t log_lines;
};

static void violation(struct fake *f, const char *fmt, ...)
{
	va_list ap;

	f->violations++;
	if (f->tolerate) {
		return;
	}
	failures++;
	printf("FAIL violation at %llu us: ", (unsigned long long)f->now_us);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

/* ---- The registers of a channel ---------------------------------------------------------------
 */

static uint32_t r_ctrl(const struct fake *f, uint32_t ch)
{
	return f->layout == 0x54u ? 0x100u + 0x40u * ch : 0x30u + 0x20u * ch;
}

static uint32_t r_lptrs(const struct fake *f, uint32_t ch)
{
	return f->layout == 0x54u ? 0x110u + 0x40u * ch : 0x3cu + 0x20u * ch;
}

static uint32_t r_cob(const struct fake *f, uint32_t ch)
{
	return f->layout == 0x54u ? 0x114u + 0x40u * ch : 0x40u + 0x20u * ch;
}

static uint32_t r_status(const struct fake *f, uint32_t ch)
{
	return f->layout == 0x54u ? 0x118u + 0x40u * ch : 0x44u + 0x20u * ch;
}

static uint32_t r_dl(const struct fake *f, uint32_t ch)
{
	return f->layout == 0x54u ? 0x11cu + 0x40u * ch : 0x48u + 0x20u * ch;
}

static uint32_t hvs(const struct fake *f, uint32_t off)
{
	return f->hvs[off / 4u];
}

static uint32_t word(const struct fake *f, uint32_t index)
{
	return f->hvs[(0x4000u + 4u * index) / 4u];
}

static uint32_t reg(const struct fake *f, int block, uint32_t off)
{
	return f->p[f->port].w[block][off / 4u];
}

static uint32_t vid(const struct fake *f, uint32_t port)
{
	return f->hd[(0x44u + 4u * port) / 4u];
}

/* ---- What runs --------------------------------------------------------------------------------
 */

/* The pixel clock that the PLL's words give: 54 MHz times a 9.22 number, over five dividers. */
static uint64_t pixel_hz(const struct lit *p)
{
	uint32_t rate = p->w[B_RM][0x18 / 4], divider = p->w[B_PHY][0x2c / 4];

	if ((rate >> 31) == 0u || (divider & 0x400u) == 0u || (divider & 0x3ffu) == 0u ||
	    p->w[B_PHY][0x1c / 4] != 0x2036u || p->w[B_PHY][0x28 / 4] != 9u) {
		return 0u;
	}
	divider = 5u * (divider & 0x3ffu);
	return ((uint64_t)(rate & 0x7fffffffu) * 54000000u + ((uint64_t)divider << 21)) /
	       ((uint64_t)divider << 22);
}

static bool locked(const struct fake *f, const struct lit *p)
{
	return p->locked_soon && f->now_us >= p->lock_at;
}

static bool pixels_run(const struct fake *f, const struct lit *p)
{
	return locked(f, p) && p->w[B_PHY][0] == 0x4fu && p->w[B_PHY][1] == 0x1cfu &&
	       (p->w[B_DVP][0xbc / 4] & 2u) == 0u;
}

static bool video_runs(const struct fake *f, uint32_t port)
{
	const struct lit *p = &f->p[port];

	return pixels_run(f, p) && (p->w[B_PV][0] & 1u) != 0u && (p->w[B_PV][1] & 1u) != 0u &&
	       (vid(f, port) & ENB) != 0u && (hvs(f, r_ctrl(f, port)) & ENB) != 0u;
}

static bool hdmi_active(const struct fake *f, const struct lit *p)
{
	bool asked = (p->w[B_HDMI][0xe8 / 4] & 1u) != 0u;

	if (f->scheduler_stuck) {
		return !asked;
	}
	return asked ? pixels_run(f, p) && f->now_us >= p->scheduler_at + 3000u
		     : f->now_us < p->scheduler_at + 3000u;
}

static uint32_t packets_sent(const struct fake *f, const struct lit *p)
{
	uint32_t config = p->w[B_HDMI][0xc4 / 4];

	if (f->packets_stuck || f->now_us < p->packets_at + 1000u) {
		return p->packets_before;
	}
	return (config & 0x10000u) != 0u && hdmi_active(f, p) ? config & 0x3fffu : 0u;
}

static bool plugged(const struct fake *f)
{
	if (f->leaves_us != 0u && f->now_us >= f->leaves_us) {
		return f->comes_back_us != 0u && f->now_us >= f->comes_back_us;
	}
	return f->monitor;
}

/* How far a list goes, its END word included; 0 when it does not end. */
static uint32_t list_end(const struct fake *f, uint32_t at)
{
	uint32_t planes;

	for (planes = 0u; planes < 16u && at < WORDS; planes++) {
		uint32_t control = word(f, at);

		if ((control & 0xc0000000u) != 0x40000000u) {
			return at + 1u;
		}
		if (((control >> 24) & 63u) == 0u) {
			return 0u;
		}
		at += (control >> 24) & 63u;
	}
	return 0u;
}

/* The filter that a list of ours names: the last word but two; 0 for an unscaled one. */
static uint32_t list_filter(const struct fake *f, uint32_t at)
{
	uint32_t control = word(f, at);

	return (control & 0x8000u) != 0u ? 0u : word(f, at + ((control >> 24) & 63u) - 2u);
}

/* Whether a running channel reads the word now, or will at its next frame. */
static bool scanned(const struct fake *f, uint32_t index)
{
	uint32_t ch, h, at, filter;

	for (ch = 0u; ch < 3u; ch++) {
		if ((hvs(f, r_ctrl(f, ch)) & ENB) == 0u) {
			continue;
		}
		for (h = 0u; h < 2u; h++) {
			at = hvs(f, h != 0u ? r_dl(f, ch) : r_lptrs(f, ch)) & 0xfffu;
			filter = at >= OURS_FIRST && at < OURS_END ? list_filter(f, at) : 0u;
			if ((index >= at && index < list_end(f, at)) ||
			    (filter != 0u && index >= filter && index < filter + 11u)) {
				return true;
			}
		}
	}
	return false;
}

/* A list of ours, whole: every word written, one plane, its END and the list's. */
static void check_list(struct fake *f, uint32_t at)
{
	uint32_t next = (word(f, at) >> 24) & 63u, i, filter;

	if (at < OURS_FIRST || at + 20u > OURS_END) {
		violation(f, "LPTRS names 0x%03x, which is not ours", at);
		return;
	}
	for (i = 0u; i <= next; i++) {
		if (!f->written[at + i]) {
			violation(f, "LPTRS names 0x%03x, whose word %u was never written", at, i);
			return;
		}
	}
	if ((word(f, at) & 0xc0000000u) != 0x40000000u || next < 9u || next > 18u ||
	    word(f, at + next - 1u) != 0x80000000u || word(f, at + next) != 0x80000000u) {
		violation(f, "the list 0x%03x is not one plane and its two END words", at);
		return;
	}
	filter = list_filter(f, at);
	for (i = 0u; filter != 0u && i < 11u; i++) {
		if (!f->written[filter + i]) {
			violation(f, "the filter 0x%03x is not written", filter);
			return;
		}
	}
	if (!f->fenced) {
		violation(f, "LPTRS is written before a barrier");
	}
}

/* ---- Time -------------------------------------------------------------------------------------
 */

static uint64_t frame_period_ns(const struct lit *p)
{
	uint32_t a = p->w[B_PV][0x0c / 4], b = p->w[B_PV][0x10 / 4];
	uint32_t c = p->w[B_PV][0x14 / 4], d = p->w[B_PV][0x18 / 4];
	uint64_t line = (uint64_t)(a >> 16) + (a & 0xffffu) + (b >> 16) + (b & 0xffffu);
	uint64_t lines = (uint64_t)(c >> 16) + (c & 0xffffu) + (d >> 16) + (d & 0xffffu);

	return line * lines * 1000000000u / pixel_hz(p);
}

static void frame(struct fake *f, uint32_t port)
{
	uint32_t status = r_status(f, port);
	uint32_t count = ((hvs(f, status) >> 16) + 1u) & 63u;

	if (!f->never_latches || port != f->port) {
		f->hvs[r_dl(f, port) / 4u] = hvs(f, r_lptrs(f, port)) & 0xfffu;
	}
	f->hvs[status / 4u] = (2u << 13) | (count << 16);
	f->p[port].frames++;
}

static void pass(struct fake *f, uint64_t us)
{
	uint64_t until = f->now_us + us;
	uint32_t port;

	/* In steps short enough for the frames of a signal that starts within the delay. */
	while (f->now_us < until) {
		f->now_us += until - f->now_us < 500u ? until - f->now_us : 500u;
		for (port = 0u; port < 2u; port++) {
			struct lit *p = &f->p[port];

			if (!video_runs(f, port)) {
				if (f->runs_on && port == f->port) {
					f->hvs[r_status(f, port) / 4u] += 1u << 16;
				}
				p->frame_ns = 0u;
				continue;
			}
			if (p->frame_ns == 0u) {
				p->frame_ns = f->now_us * 1000u;
			}
			while (p->frame_ns <= f->now_us * 1000u) {
				if (f->one_frame && port == f->port && p->frames != 0u) {
					break;
				}
				frame(f, port);
				p->frame_ns += frame_period_ns(p);
			}
		}
	}
	f->same_reads = 0u;
	f->idle_looks = 0u;
}

/* ---- The I2C controller and the monitor behind it ----------------------------------------------
 */

static void ddc_command(struct fake *f, uint32_t val)
{
	uint32_t *w = f->p[f->port].w[B_DDC];
	uint32_t address = w[0], count = w[0x24 / 4], control = w[0x28 / 4];
	uint32_t i, at;

	if (f->bus_busy && f->now_us < f->bus_done_us && val != 0u) {
		violation(f, "an I2C command while a transfer runs");
	}
	w[0x2c / 4] = val & ~6u;
	f->bus_busy = false;
	if ((val & 1u) == 0u) {
		if ((val & 0x10u) == 0u) {
			f->segment = 0u; /* a STOP */
		}
		return;
	}
	f->transfers++;
	if ((control & 1u) != (address & 1u) || (control & 0x80u) == 0u ||
	    (control & ~0xb1u) != 0u || w[0x50 / 4] != 0x40u || count == 0u || count > 32u) {
		violation(f, "an I2C transfer that is not set right (0x%02x, %u, 0x%x)", address,
			  count, control);
	}
	f->bus_busy = true;
	f->bus_done_us = f->now_us + 93u * (count + 1u);
	f->bus_ack = plugged(f) && f->naks == 0u;
	if (f->naks != 0u) {
		f->naks--;
	}
	if (address == 0x60u) {
		f->bus_ack = f->bus_ack && f->segments;
		f->segment = f->bus_ack ? w[1] & 0xffu : f->segment;
	} else if (address == 0xa0u) {
		f->offset = w[1] & 0xffu;
	} else if (address == 0xa1u) {
		for (i = 0u; i < 32u; i += 4u) {
			w[(0x30u + i) / 4u] = 0u;
		}
		at = f->segment * 256u + f->offset;
		for (i = 0u; f->bus_ack && i < count; i++) {
			uint32_t byte = at + i < f->edid_blocks * 128u ? f->edid[at + i] : 0xffu;

			if ((at + i) % 128u == 127u && f->bad_sums[(at + i) / 128u] != 0u) {
				f->bad_sums[(at + i) / 128u]--;
				byte ^= 0x55u;
			}
			w[(0x30u + i) / 4u] |= byte << (8u * (i % 4u));
		}
		f->offset = (f->offset + count) & 0xffu;
	} else if (address == 0xa8u) {
		f->scdc_writes++;
		if (f->scdc_naks != 0u) {
			f->scdc_naks--;
			f->bus_ack = false;
		}
		f->bus_ack = f->bus_ack && f->scdc;
		if (count != 2u || (w[1] & 0xffu) != 0x20u) {
			violation(f, "an SCDC write that is not of register 0x20");
		}
		if (f->bus_ack) {
			f->scdc_config = (w[1] >> 8) & 0xffu;
		}
	} else {
		violation(f, "an I2C address that is not a monitor's: 0x%02x", address);
	}
	/* The monitor keeps its offset over a STOP, but not its segment. */
	if ((val & 0x10u) == 0u) {
		f->segment = 0u;
	}
}

static uint32_t ddc_status(const struct fake *f)
{
	uint32_t command = f->p[f->port].w[B_DDC][0x2c / 4];

	if (!f->bus_busy || f->bus_stuck || f->now_us < f->bus_done_us) {
		return command;
	}
	return command | 2u | (f->bus_ack ? 0u : 4u);
}

/* ---- The writes, judged ------------------------------------------------------------------------
 */

static bool cob_ok(const struct fake *f)
{
	uint32_t own = hvs(f, r_cob(f, f->port)), ch;
	uint32_t width = ((hvs(f, r_ctrl(f, f->port)) >> 16) & 0x1fffu) + 1u;

	/* Pectin's share for 3840 and for 4096: 15344.  Less than that is for less. */
	if ((own >> 16) < (own & 0xffffu) + (width >= 3840u ? 15344u : 4u * width - 16u)) {
		return false;
	}
	for (ch = 0u; ch < 3u; ch++) {
		uint32_t other = hvs(f, r_cob(f, ch));

		if (ch != f->port && (hvs(f, r_ctrl(f, ch)) & ENB) != 0u &&
		    (own >> 16) > (other & 0xffffu) && (other >> 16) > (own & 0xffffu)) {
			return false;
		}
	}
	return true;
}

/* The prefetch memory of our plane against those of the other channels' lists. */
static bool prefetch_ok(const struct fake *f, uint32_t at)
{
	uint32_t mine = word(f, at + ((word(f, at) & 0x8000u) != 0u ? 5u : 6u)), ch;

	for (ch = 0u; ch < 3u; ch++) {
		uint32_t list = hvs(f, r_dl(f, ch)) & 0xfffu;
		uint32_t its = word(f, list + ((word(f, list) & 0x8000u) != 0u ? 5u : 6u));

		if (ch == f->port || (hvs(f, r_ctrl(f, ch)) & ENB) == 0u ||
		    (word(f, list) & 0xc0000000u) != 0x40000000u) {
			continue;
		}
		/* 1080 lines of 7680 bytes, two lines of 256 bytes a unit: 60 units. */
		if (((mine >> 10) & 31u) == ((its >> 10) & 31u) ||
		    ((mine >> 16) < (its >> 16) + 60u && (its >> 16) < (mine >> 16) + 256u)) {
			return false;
		}
	}
	return ((mine >> 10) & 31u) != 0u && (mine >> 16) + 256u <= 1024u;
}

static void write_hvs(struct fake *f, uint32_t off, uint32_t val)
{
	uint32_t old = hvs(f, off), ch = f->port;
	bool video = (f->p[ch].w[B_PV][1] & 1u) != 0u;

	if (off >= 0x4000u && off < 0x8000u) {
		uint32_t index = (off - 0x4000u) / 4u;

		if (index < OURS_FIRST || index >= OURS_END) {
			violation(f, "the word 0x%03x of the list memory is not ours", index);
			return;
		}
		if (scanned(f, index)) {
			violation(f, "the word 0x%03x is written while the HVS reads it", index);
		}
		f->written[index] = true;
		f->fenced = false;
	} else if (off == r_ctrl(f, ch)) {
		if ((old & ENB) != 0u && video) {
			violation(f, "the channel is touched while the valve asks for lines");
		}
		if ((old & ENB) != 0u && (val & ENB) == 0u && (old & RESET) == 0u) {
			violation(f, "the channel is turned off before its reset");
		}
		if ((val & ENB) != 0u && (old & ENB) == 0u) {
			f->hvs[off / 4u] = val;
			check_list(f, hvs(f, r_lptrs(f, ch)) & 0xfffu);
			if (!cob_ok(f)) {
				violation(f, "the channel's line buffer 0x%08x is not good",
					  hvs(f, r_cob(f, ch)));
			}
			if (!prefetch_ok(f, hvs(f, r_lptrs(f, ch)) & 0xfffu)) {
				violation(f, "the plane's prefetch memory is the other channel's");
			}
		}
		/* Init until the first frame; 0 once off. */
		f->hvs[r_status(f, ch) / 4u] =
		    (hvs(f, r_status(f, ch)) & (63u << 16)) |
		    ((val & ENB) != 0u ? 1u << 13 : (f->mode_stuck || f->runs_on ? 2u << 13 : 0u));
	} else if (off == r_ctrl(f, ch) + 4u) {
		if (((old ^ val) & ~0x101u) != 0u) {
			violation(f, "bits of CTRL1 that have no name here: 0x%08x", old ^ val);
		}
	} else if (off == r_lptrs(f, ch)) {
		f->hvs[off / 4u] = val;
		check_list(f, val);
	} else if (off == r_cob(f, ch)) {
		if ((hvs(f, r_ctrl(f, ch)) & ENB) != 0u) {
			violation(f, "the line buffer's share moves under a running channel");
		}
	} else if (f->split_ok && (off == r_cob(f, ch ^ 1u) || off == r_cob(f, 2u))) {
		f->split_writes++;
	} else {
		violation(f, "the HVS register 0x%x is not ours", off);
		return;
	}
	f->hvs[off / 4u] = val;
}

static void write_hd(struct fake *f, uint32_t off, uint32_t val)
{
	const struct lit *p = &f->p[f->port];
	uint32_t old = f->hd[off / 4u];

	if (off != 0x44u + 4u * f->port) {
		violation(f, "the HD register 0x%x is not ours", off);
		return;
	}
	if ((old & ENB) != 0u && (val & ENB) == 0u) {
		violation(f, "HD's ENABLE is cleared: the SoC is locked");
	}
	if (((old ^ val) & ~0xf8850000u) != 0u) {
		violation(f, "bits of the video control that have no name here: 0x%08x", old ^ val);
	}
	if ((val & ENB) != 0u && (val & (1u << 18)) == 0u && (p->w[B_PV][1] & 1u) == 0u) {
		violation(f, "HD is on and unblanked before the valve's video");
	}
	f->hd[off / 4u] = val;
}

static void write_clk(struct fake *f, uint32_t off, uint32_t val)
{
	struct lit *p = &f->p[f->port];
	uint32_t old = f->clk[off / 4u];
	uint32_t bit = off == 4u ? 1u << (1u + f->port) : 1u << (3u + f->port);

	if ((off != 4u && off != 8u) || ((old ^ val) & ~bit) != 0u) {
		violation(f, "DVP_CLK 0x%x: bits that are not ours (0x%08x to 0x%08x)", off, old,
			  val);
		return;
	}
	f->clk[off / 4u] = val;
	if (off == 4u && (val & ~old & bit) != 0u) {
		if ((p->w[B_PV][1] & 1u) != 0u || p->w[B_PHY][1] != 0u) {
			violation(f, "the port is reset while it is lit");
		}
		p->pll_low_at = f->now_us; /* the reset's own time, until it ends */
	}
	if (off == 4u && (old & ~val & bit) != 0u) {
		uint32_t hot = p->w[B_HDMI][0x1c8 / 4];

		if (f->now_us < p->pll_low_at + 10u) {
			violation(f, "a reset of less than 10 us");
		}
		/* The blocks behind it start anew; bits that nothing explains are not all 0. */
		memset(p->w[B_HDMI], 0, sizeof(p->w[B_HDMI]));
		memset(p->w[B_DVP], 0, sizeof(p->w[B_DVP]));
		memset(p->w[B_PACKET], 0, sizeof(p->w[B_PACKET]));
		memset(p->w[B_CSC], 0, sizeof(p->w[B_CSC]));
		p->w[B_HDMI][0x1c8 / 4] = hot;
		p->w[B_HDMI][0xe8 / 4] = 0x00000100u;
		p->w[B_HDMI][0x114 / 4] = 0x0000070fu;
		p->w[B_HDMI][0x18c / 4] = 0x00f0050fu;
		p->w[B_HDMI][0x198 / 4] = 0x00123456u;
		p->core_words = 0u;
		p->valve_words = 0u;
		p->centred = 0u;
		p->packets_before = 0u;
	}
}

/* The port's registers that the reference writes; any other is a mistake. */
static bool known(int block, uint32_t off)
{
	static const uint32_t hdmi[] = {0x7cu,	0xc4u,	0xe8u,	0xecu,	0xf0u,	0xf4u,	0xf8u,
					0x100u, 0x104u, 0x114u, 0x18cu, 0x194u, 0x198u, 0x1e4u};
	static const uint32_t phy[] = {0x00u, 0x04u, 0x08u, 0x0cu, 0x10u,  0x14u, 0x1cu,
				       0x28u, 0x2cu, 0x44u, 0x54u, 0x190u, 0x194u};
	static const uint32_t pv[] = {0x00u, 0x04u, 0x08u, 0x0cu, 0x10u,
				      0x14u, 0x18u, 0x34u, 0x94u};
	static const uint32_t ddc[] = {0x00u, 0x04u, 0x24u, 0x28u, 0x2cu, 0x50u};
	uint32_t i;

	switch (block) {
	case B_HDMI:
		for (i = 0u; i < sizeof(hdmi) / 4u; i++) {
			if (hdmi[i] == off) {
				return true;
			}
		}
		return false;
	case B_PHY:
		for (i = 0u; i < sizeof(phy) / 4u; i++) {
			if (phy[i] == off) {
				return true;
			}
		}
		return off >= 0x60u && off <= 0x80u;
	case B_PV:
		for (i = 0u; i < sizeof(pv) / 4u; i++) {
			if (pv[i] == off) {
				return true;
			}
		}
		return false;
	case B_DDC:
		for (i = 0u; i < sizeof(ddc) / 4u; i++) {
			if (ddc[i] == off) {
				return true;
			}
		}
		return false;
	case B_DVP:
		return off == 0xbcu || off == 0xf0u || off == 0xf4u;
	case B_RM:
		return off == 0x18u;
	case B_PACKET:
		return off >= 0x48u && off < 0x6cu; /* the third slot, the AVI InfoFrame's */
	case B_CSC:
		return off <= 0x18u || off == 0x2cu;
	default:
		return false;
	}
}

static void write_phy(struct fake *f, struct lit *p, uint32_t off, uint32_t val)
{
	uint32_t old = p->w[B_PHY][off / 4u];
	bool video = (p->w[B_PV][1] & 1u) != 0u;

	switch (off) {
	case 0x00u:
		if (val == 0u) {
			if (p->w[B_PHY][1] != 0u) {
				violation(f, "the PHY is reset before its power is cut");
			}
			p->locked_soon = false;
		} else if (val != 0x4fu || (p->w[B_PHY][0x190 / 4] & 1u) == 0u) {
			violation(f, "the PHY leaves its reset before the PLL, or by halves");
		}
		p->phy_free_at = f->now_us;
		return;
	case 0x04u:
		if (val == 0u) {
			if (video) {
				violation(f, "the PHY's power is cut under the video");
			}
		} else if (val != 0x1cfu || p->w[B_PHY][0] != 0x4fu ||
			   f->now_us < p->phy_free_at + 16667u) {
			violation(f, "the wires are on before a frame's rest of the PLL");
		}
		return;
	case 0x190u:
		if ((old & 1u) != 0u && (val & 1u) == 0u) {
			p->pll_low_at = f->now_us;
			p->locked_soon = false;
		}
		if ((old & 1u) == 0u && (val & 1u) != 0u) {
			uint64_t hz = pixel_hz(p);

			if (p->w[B_PHY][0x194 / 4] != 1u || f->now_us < p->pll_low_at + 3u) {
				violation(f, "the PLL starts without its power or its pulse");
			}
			if (f->hz[0] < hz || (uint64_t)f->hz[1] * 2u < hz || hz == 0u) {
				violation(f, "the PLL starts before the shared clocks (%llu Hz)",
					  (unsigned long long)hz);
			}
			p->locked_soon = !f->never_locks;
			p->lock_at = f->now_us + 1000u;
		}
		return;
	default:
		if (p->locked_soon) {
			violation(f, "a word of the PLL (0x%x) while it runs", off);
		}
	}
}

/* What must stand before the valve's video goes on. */
static void check_video(struct fake *f, const struct lit *p)
{
	uint32_t ctrl = hvs(f, r_ctrl(f, f->port));
	uint32_t a = p->w[B_PV][0x0c / 4], b = p->w[B_PV][0x10 / 4];
	uint32_t c = p->w[B_PV][0x14 / 4], d = p->w[B_PV][0x18 / 4];
	const uint32_t *h = p->w[B_HDMI];

	if ((p->w[B_PV][0] & 1u) == 0u || (ctrl & ENB) == 0u) {
		violation(f, "the video before the valve or the channel");
	}
	if (p->w[B_CSC][0] != 7u || p->w[B_DVP][0xf4 / 4] != 0x354021u ||
	    (h[0x7c / 4] & 1u) == 0u) {
		violation(f, "the video before the colours or the FIFO");
	}
	/* The three blocks count the same frame. */
	if (((ctrl >> 16) & 0x1fffu) + 1u != (b & 0xffffu) ||
	    (ctrl & 0x1fffu) + 1u != (d & 0xffffu) || h[0xec / 4] % 0x4000u != (b & 0xffffu) ||
	    ((h[0xec / 4] >> 16) & 0x1fffu) != b >> 16 || h[0xf0 / 4] != a ||
	    (h[0xf4 / 4] & 0x1fffu) != (d & 0xffffu) || h[0xf4 / 4] >> 24 != (c & 0xffffu) ||
	    (h[0xf8 / 4] & 0x1ffu) != c >> 16 || h[0x100 / 4] != h[0xf4 / 4] ||
	    h[0x104 / 4] != h[0xf8 / 4]) {
		violation(f, "the channel, the valve and the core do not count the same frame");
	}
}

static void write_port(struct fake *f, int block, uint32_t off, uint32_t val)
{
	struct lit *p = &f->p[f->port];
	uint32_t old = p->w[block][off / 4u];

	if (!known(block, off)) {
		violation(f, "%s 0x%x is not written by the reference", kBlocks[block].name, off);
		return;
	}
	if (block != B_DDC && block != B_PV &&
	    ((f->clk[2] & (1u << (3u + f->port))) != 0u || (f->clk[1] & (2u << f->port)) != 0u)) {
		violation(f, "%s is written without its clock, or in reset", kBlocks[block].name);
	}
	switch (block) {
	case B_PHY:
		write_phy(f, p, off, val);
		break;
	case B_RM:
		if (p->locked_soon) {
			violation(f, "the PLL's rate while it runs");
		}
		break;
	case B_HDMI:
		if (off >= 0xecu && off <= 0x198u) {
			if (pixels_run(f, p) || (p->w[B_DVP][0xbc / 4] & 2u) == 0u) {
				violation(f, "the core's 0x%x while its pixel clock runs", off);
			}
			if (off <= 0x104u) {
				p->core_words |= 1u << ((off - 0xecu) / 4u);
			}
		}
		if (off == 0xe8u && ((old ^ val) & 1u) != 0u) {
			if ((val & 1u) != 0u &&
			    (!video_runs(f, f->port) || (vid(f, f->port) & (1u << 18)) != 0u) &&
			    !f->never_locks) {
				violation(f, "the HDMI mode before the video");
			}
			p->scheduler_at = f->now_us;
		}
		if (off == 0xc4u) {
			p->packets_before = packets_sent(f, p);
			p->packets_at = f->now_us;
		}
		if (off == 0x7cu) {
			val &= ~0x4000u;
			if ((val & 0x40u) != 0u && (old & 0x40u) == 0u) {
				/* It only centres itself on a video that runs, unblanked. */
				if (!video_runs(f, f->port) ||
				    (vid(f, f->port) & (1u << 18)) != 0u) {
					violation(f, "the FIFO is centred before the video");
				}
				p->centred++;
				p->centred_at = f->now_us;
			}
		}
		if (off == 0x1e4u && (val & 1u) != 0u && !f->scdc) {
			violation(f, "scrambled for a monitor that does not take it");
		}
		break;
	case B_DVP:
		if (off == 0xbcu && (val & 2u) == 0u && p->core_words != 0x6fu) {
			violation(f, "the pixel clock goes in before the timings (0x%x)",
				  p->core_words);
		}
		break;
	case B_PACKET:
		if (((packets_sent(f, p) | p->w[B_HDMI][0xc4 / 4]) & 4u) != 0u) {
			violation(f, "a packet is written while it is sent");
		}
		break;
	case B_PV:
		if (off >= 0x08u && off != 0x34u && (p->w[B_PV][0] & 1u) != 0u) {
			violation(f, "the valve's 0x%x while it is on", off);
		}
		if (off >= 0x0cu && off <= 0x18u) {
			p->valve_words |= 1u << ((off - 0x0cu) / 4u);
		}
		if (off == 0x00u && (val & ~old & 1u) != 0u && p->valve_words != 0xfu) {
			violation(f, "the valve is on before its timings");
		}
		if (off == 0x00u && (old & ~val & 1u) != 0u &&
		    ((p->w[B_PV][1] & 1u) != 0u || (vid(f, f->port) & (1u << 18)) == 0u ||
		     f->now_us < p->video_off_at + 20000u)) {
			violation(f, "the valve is off before its video, or without its rest");
		}
		if (off == 0x04u && (val & ~old & 1u) != 0u) {
			check_video(f, p);
		}
		if (off == 0x04u && (old & ~val & 1u) != 0u) {
			p->video_off_at = f->now_us;
			if (f->valve_stuck) {
				val |= 1u;
			}
		}
		break;
	default:
		break;
	}
	p->w[block][off / 4u] = val;
	if (block == B_DDC && off == 0x2cu) {
		ddc_command(f, val);
	}
}

/* ---- The ops -----------------------------------------------------------------------------------
 */

/* The block and the port that a bank's address falls in, found by the address alone. */
static bool locate(struct fake *f, enum dtv_kms_bank bank, uint32_t off, int *block, uint32_t *port,
		   uint32_t *at)
{
	uint64_t phys = 0u;
	uint32_t bytes = 0u, side;
	int b;

	if (!dtv_kms_bank_at(bank, f->port, &phys, &bytes) || (off & 3u) != 0u || off >= bytes) {
		violation(f, "bank %d, offset 0x%x: out of it", (int)bank, off);
		return false;
	}
	for (b = 0; b < B_KINDS; b++) {
		for (side = 0u; side < 2u; side++) {
			uint64_t base = kBlocks[b].at[side];

			if (phys + off >= base && phys + off < base + kBlocks[b].bytes) {
				*block = b;
				*port = side;
				*at = (uint32_t)(phys + off - base);
				if (base == kBlocks[b].at[f->port]) {
					*port = f->port;
				}
				return true;
			}
		}
	}
	violation(f, "0x%llx is no register of the display", (unsigned long long)(phys + off));
	return false;
}

static uint32_t f_rd32(void *ctx, enum dtv_kms_bank bank, uint32_t off)
{
	struct fake *f = ctx;
	const struct lit *p;
	uint32_t port, at, key = (uint32_t)bank << 20 | off;
	int block;

	if (!locate(f, bank, off, &block, &port, &at)) {
		return 0xffffffffu;
	}
	f->reads++;
	f->same_reads = key == f->last_read_at ? f->same_reads + 1u : 0u;
	f->last_read_at = key;
	if (f->same_reads == 4u) {
		violation(f, "%s 0x%x is read again and again with no delay", kBlocks[block].name,
			  at);
	}
	switch (block) {
	case B_HVS:
		if (at >= 0x4000u && (at - 0x4000u) / 4u == f->bad_word && f->bad_word != 0u) {
			return f->hvs[at / 4u] ^ 0x100u;
		}
		return f->hvs[at / 4u];
	case B_HD:
		return f->hd[at / 4u];
	case B_CLK:
		return f->clk[at / 4u];
	default:
		break;
	}
	if (port != f->port) {
		violation(f, "%s of the other port is read", kBlocks[block].name);
	}
	p = &f->p[port];
	if (block == B_HDMI) {
		switch (at) {
		case 0x1c8u:
			return (p->w[B_HDMI][at / 4u] & ~1u) | (plugged(f) ? 1u : 0u);
		case 0xe8u:
			return (p->w[B_HDMI][at / 4u] & ~2u) | (hdmi_active(f, p) ? 2u : 0u);
		case 0xccu:
			return packets_sent(f, p);
		case 0x7cu:
			return p->w[B_HDMI][at / 4u] |
			       (p->centred >= 2u && f->now_us >= p->centred_at + 1000u &&
					!f->fifo_stuck
				    ? 0x4000u
				    : 0u);
		default:
			break;
		}
	}
	if (block == B_DDC && at == 0x2cu) {
		return ddc_status(f);
	}
	return p->w[block][at / 4u];
}

static void f_wr32(void *ctx, enum dtv_kms_bank bank, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t port, at;
	int block;

	if (!locate(f, bank, off, &block, &port, &at)) {
		return;
	}
	if (f->nwrites < WRITES) {
		f->writes[f->nwrites].at = kBlocks[block].at[port] + at;
		f->writes[f->nwrites].val = val;
	}
	f->nwrites++;
	f->same_reads = 0u;
	f->last_read_at = 0xffffffffu;
	if (port != f->port) {
		violation(f, "%s of the other port is written", kBlocks[block].name);
		return;
	}
	switch (block) {
	case B_HVS:
		write_hvs(f, at, val);
		break;
	case B_HD:
		write_hd(f, at, val);
		break;
	case B_CLK:
		write_clk(f, at, val);
		break;
	default:
		write_port(f, block, at, val);
		break;
	}
}

static void f_barrier(void *ctx)
{
	((struct fake *)ctx)->fenced = true;
}

static void f_delay_us(void *ctx, uint32_t us)
{
	if (us == 0u || us > 200000u) {
		violation(ctx, "a delay of %u us", us);
	}
	pass(ctx, us);
}

static uint64_t f_now_us(void *ctx)
{
	struct fake *f = ctx;

	if (++f->idle_looks > 100u) {
		violation(f, "the time is looked at again and again with no delay");
		abort();
	}
	return f->frozen_clock ? 1234u : f->now_us;
}

static uint32_t clock_index(struct fake *f, uint32_t id)
{
	if (id != 13u && id != 14u && id != 16u) {
		violation(f, "the clock %u is none of the display's", id);
	}
	return id == 13u ? 0u : (id == 14u ? 1u : 2u);
}

static uint32_t f_clock_get(void *ctx, uint32_t id)
{
	return ((struct fake *)ctx)->hz[clock_index(ctx, id)];
}

static uint32_t f_clock_max(void *ctx, uint32_t id)
{
	return ((struct fake *)ctx)->max_hz[clock_index(ctx, id)];
}

static int f_clock_set(void *ctx, uint32_t id, uint32_t hz)
{
	struct fake *f = ctx;
	uint32_t i = clock_index(f, id);

	f->clock_sets++;
	if (hz < f->hz[i]) {
		violation(f, "the clock %u goes down, from %u to %u Hz", id, f->hz[i], hz);
	}
	if (f->max_hz[i] == 0u || hz > f->max_hz[i]) {
		violation(f, "the clock %u goes to %u Hz, past %u", id, hz, f->max_hz[i]);
	}
	if (f->clock_error == 0 && !f->clock_stuck) {
		f->hz[i] = hz;
	}
	return f->clock_error;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	size_t used = strlen(f->log);
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(f->log + used, sizeof(f->log) - used, fmt, ap);
	va_end(ap);
	if (n <= 0 || (size_t)n >= sizeof(f->log) - used || f->log[used + (size_t)n - 1u] != '\n' ||
	    strncmp(f->log + used, "dtvkms: ", 8u) != 0) {
		violation(f, "a log line that is too long, or is not one");
	}
	f->log_lines++;
}

static const struct dtv_kms_ops kOps = {
    .rd32 = f_rd32,
    .wr32 = f_wr32,
    .barrier = f_barrier,
    .delay_us = f_delay_us,
    .now_us = f_now_us,
    .clock_get = f_clock_get,
    .clock_max = f_clock_max,
    .clock_set = f_clock_set,
    .log = f_log,
};

/* ---- The board, as the firmware leaves it -------------------------------------------------------
 */

/* The bench's console plane, word for word (docs/facts.md, "The HVS6 of the board"): list 0x3e0 of
 * channel 1, NEXT 32, no END word after its eight words. */
static const uint32_t kConsole[8] = {0x600cc007u, 0u,	       0x0000fff0u, 0x0437077fu,
				     0x800001c2u, 0x01992000u, 0x3f400000u, 0x00001e00u};

/* A port lit by the firmware at 1080p60, on a list at `list` that shows `address`. */
static void firmware_lights(struct fake *f, uint32_t port, uint32_t list, uint32_t address,
			    uint32_t prefetch, uint32_t cob)
{
	struct lit *p = &f->p[port];
	uint32_t i;

	for (i = 0u; i < 8u; i++) {
		f->hvs[(0x4000u + 4u * (list + i)) / 4u] = kConsole[i];
	}
	f->hvs[(0x4000u + 4u * (list + 5u)) / 4u] = prefetch;
	f->hvs[(0x4000u + 4u * (list + 6u)) / 4u] = address;
	f->hvs[(0x4000u + 4u * (list + 32u)) / 4u] = 0x80000000u;
	if (f->layout == 0x53u) {
		f->hvs[(0x4000u + 4u * list) / 4u] = 0x6000c007u;
		f->hvs[(0x4000u + 4u * (list + 2u)) / 4u] = 0x4000fff0u;
	}
	f->hvs[r_ctrl(f, port) / 4u] = 0x877f0437u;
	f->hvs[r_ctrl(f, port) / 4u + 1u] = 0x00c00000u;
	f->hvs[r_lptrs(f, port) / 4u] = list;
	f->hvs[r_dl(f, port) / 4u] = list;
	f->hvs[r_cob(f, port) / 4u] = cob;
	f->hvs[r_status(f, port) / 4u] = 2u << 13;
	p->w[B_PHY][0] = 0x4fu;
	p->w[B_PHY][1] = 0x1cfu;
	p->w[B_PHY][0x1c / 4] = 0x2036u;
	p->w[B_PHY][0x28 / 4] = 9u;
	p->w[B_PHY][0x2c / 4] = 0x407u;
	p->w[B_PHY][0x190 / 4] = 1u;
	p->w[B_PHY][0x194 / 4] = 1u;
	p->w[B_RM][0x18 / 4] = 0x98100000u;
	p->locked_soon = true;
	p->w[B_PV][0x0c / 4] = 0x0094002cu;
	p->w[B_PV][0x10 / 4] = 0x00580780u;
	p->w[B_PV][0x14 / 4] = 0x00240005u;
	p->w[B_PV][0x18 / 4] = 0x00040438u;
	p->w[B_PV][1] = 0x20000003u;
	p->w[B_PV][0] = 0x177003u;
	p->w[B_HDMI][0xe8 / 4] = 0x8021u;
	p->w[B_HDMI][0x1c8 / 4] = 1u;
	p->w[B_HDMI][0x7c / 4] = 0x41u;
	p->w[B_HDMI][0xc4 / 4] = 0x10004u;
	f->hd[(0x44u + 4u * port) / 4u] = 0xe0810000u;
	f->clk[2] &= ~(1u << (3u + port));
}

/*
 * The board: `port` is ours and dark, a monitor on it; the console is on the other one.  How the
 * firmware shares the HVS's line buffer is not known yet: here its channel has the first 7664, as
 * much as four lines of 1920 less the gap, and the two others nothing.
 */
#define FW_COB 0x1df00000u

static struct fake *board(struct dtv_kms *k, uint32_t layout, uint32_t port)
{
	struct fake *f = calloc(1u, sizeof(*f));
	uint32_t i;

	if (f == NULL) {
		abort();
	}
	f->layout = layout;
	f->port = port;
	f->hvs[0] = 0x2400u | layout;
	f->hvs[0x20 / 4] = 0x802000f0u;
	f->clk[1] = 0xa0000000u; /* bits that are nobody's here */
	f->clk[2] = 0x50000018u; /* both ports' clocks off */
	f->hd[0x44 / 4] = 0x00040000u;
	f->hd[0x48 / 4] = 0x00040000u;
	f->hvs[(0x4000u + 4u * 0x3e0u) / 4u] = 0x80000000u;
	firmware_lights(f, port ^ 1u, 0x3e0u, CONSOLE, 0x01992000u, FW_COB);
	/* The dark channel and the third one: the lists that they were left with. */
	f->hvs[r_ctrl(f, port) / 4u + 1u] = 0x00c00001u;
	f->hz[0] = 149985000u;
	f->hz[1] = 75000000u;
	f->hz[2] = 500000000u;
	f->max_hz[0] = 600000000u;
	f->max_hz[1] = 300000000u;
	f->max_hz[2] = 910000000u;
	f->monitor = true;
	f->segments = true;
	f->now_us = 5000000u;
	for (i = 0u; i < B_KINDS; i++) {
		memcpy(f->other_before[i], f->p[port ^ 1u].w[i], sizeof(f->other_before[i]));
	}
	memcpy(f->hd_before, f->hd, sizeof(f->hd));
	memset(k, 0, sizeof(*k));
	pass(f, 100000u);
	return f;
}

/* The end of a scenario: the console never moved, and no rule was broken. */
static void leave(struct fake *f)
{
	uint32_t other = f->port ^ 1u, i, frames = f->p[other].frames;

	pass(f, 100000u);
	CHECK(f->p[other].frames >= frames + 5u);
	for (i = 0u; i < B_KINDS; i++) {
		CHECK(memcmp(f->other_before[i], f->p[other].w[i], sizeof(f->other_before[i])) ==
		      0);
	}
	CHECK_EQ(hvs(f, r_ctrl(f, other)), 0x877f0437u);
	CHECK_EQ(hvs(f, r_ctrl(f, other) + 4u), 0x00c00000u);
	CHECK_EQ(hvs(f, r_dl(f, other)), 0x3e0u);
	CHECK_EQ(word(f, 0x3e6u), CONSOLE);
	CHECK_EQ(hvs(f, 0x20u), 0x802000f0u);
	CHECK_EQ(hvs(f, f->layout == 0x54u ? 0x38u : 0xb8u), 0u);
	for (i = 0u; i < 0x40u; i++) {
		if (i != (0x44u + 4u * f->port) / 4u) {
			CHECK_EQ(f->hd[i], f->hd_before[i]);
		}
	}
	CHECK_EQ(f->violations, 0u);
	free(f);
}

/* ---- The signals --------------------------------------------------------------------------------
 */

/* CTA-861's 640x480, 1280x720, 1920x1080, 3840x2160 at 30 and 60; a reduced-blanking 2560x1440 at
 * 144 Hz: (2560 + 48 + 32 + 80) x (1440 + 3 + 5 + 33) x 144 = 580.08 MHz. */
static const struct dtv_timing k480p = {.id = 1,
					.clock = 25175000,
					.width = 640,
					.h_front = 16,
					.h_sync = 96,
					.h_back = 48,
					.height = 480,
					.v_front = 10,
					.v_sync = 2,
					.v_back = 33,
					.vic = 1,
					.millihertz = 59940};
static const struct dtv_timing k720p = {.id = 2,
					.clock = 74250000,
					.width = 1280,
					.h_front = 110,
					.h_sync = 40,
					.h_back = 220,
					.height = 720,
					.v_front = 5,
					.v_sync = 5,
					.v_back = 20,
					.h_positive = true,
					.v_positive = true,
					.vic = 4,
					.millihertz = 60000};
static const struct dtv_timing k1080p = {.id = 3,
					 .clock = 148500000,
					 .width = 1920,
					 .h_front = 88,
					 .h_sync = 44,
					 .h_back = 148,
					 .height = 1080,
					 .v_front = 4,
					 .v_sync = 5,
					 .v_back = 36,
					 .h_positive = true,
					 .v_positive = true,
					 .vic = 16,
					 .millihertz = 60000};
static const struct dtv_timing k4k30 = {.id = 4,
					.clock = 297000000,
					.width = 3840,
					.h_front = 176,
					.h_sync = 88,
					.h_back = 296,
					.height = 2160,
					.v_front = 8,
					.v_sync = 10,
					.v_back = 72,
					.h_positive = true,
					.v_positive = true,
					.vic = 95,
					.millihertz = 30000};
static const struct dtv_timing k4k60 = {.id = 5,
					.clock = 594000000,
					.width = 3840,
					.h_front = 176,
					.h_sync = 88,
					.h_back = 296,
					.height = 2160,
					.v_front = 8,
					.v_sync = 10,
					.v_back = 72,
					.h_positive = true,
					.v_positive = true,
					.vic = 97,
					.scrambled = true,
					.millihertz = 60000};
static const struct dtv_timing k1440p144 = {.id = 6,
					    .clock = 580080000,
					    .width = 2560,
					    .h_front = 48,
					    .h_sync = 32,
					    .h_back = 80,
					    .height = 1440,
					    .v_front = 3,
					    .v_sync = 5,
					    .v_back = 33,
					    .h_positive = true,
					    .scrambled = true,
					    .millihertz = 144000};

static const struct dtv_timings_sink kPlain = {.hdmi = true};
static const struct dtv_timings_sink kFast = {.hdmi = true, .scdc = true, .tmds_max = 600000000};
static const struct dtv_timings_sink kDvi = {.hdmi = false};

static const uint64_t kPictures[3] = {0x123456000u, 0x1a0000000u, 0x2ffff0000u};

/* Three pictures of the signal's own size. */
static int start(struct dtv_kms *k, const struct dtv_timing *t, const struct dtv_timings_sink *sink)
{
	pass(k->ctx, 1u); /* two calls are not one loop */
	return dtv_kms_start(k, t, sink, kPictures, 3u, t->width * 4u, t->width, t->height);
}

static uint32_t armed_list(const struct fake *f)
{
	return hvs(f, r_lptrs(f, f->port)) & 0xfffu;
}

static void check_dark(const struct fake *f, const struct dtv_kms *k)
{
	CHECK(!k->on);
	CHECK_EQ(hvs(f, r_ctrl(f, f->port)) & ENB, 0u);
	CHECK_EQ(reg(f, B_PV, 0x04u) & 1u, 0u);
	CHECK_EQ(reg(f, B_PV, 0x00u) & 1u, 0u);
	CHECK_EQ(reg(f, B_PHY, 0x00u), 0u);
	CHECK_EQ(reg(f, B_PHY, 0x04u), 0u);
	CHECK_EQ(vid(f, f->port) & (1u << 18), 1u << 18);
	CHECK_EQ(reg(f, B_HDMI, 0x1e4u) & 1u, 0u);
	CHECK_EQ(dtv_kms_running(k), DTV_KMS_NONE);
	CHECK_EQ(dtv_kms_free(k), DTV_KMS_NONE);
}

/* What a lit port has whatever the signal, and that its frames come at the signal's rate. */
static void check_lit(struct fake *f, const struct dtv_kms *k, const struct dtv_timing *t)
{
	uint32_t frames;

	CHECK(k->on);
	CHECK(!k->foreign);
	CHECK_EQ(hvs(f, r_ctrl(f, f->port)),
		 ENB | ((uint32_t)(t->width - 1u) << 16) | (uint32_t)(t->height - 1u));
	CHECK_EQ(hvs(f, r_ctrl(f, f->port) + 4u),
		 0x00c00100u); /* BGENB, not interlaced, the rest */
	CHECK_EQ(reg(f, B_PV, 0x00u), 0x177003u);
	CHECK_EQ(reg(f, B_PV, 0x04u), 0x20000003u);
	CHECK_EQ(reg(f, B_PV, 0x34u), 0x20u);
	CHECK_EQ(reg(f, B_PV, 0x94u), 0x111u);
	CHECK_EQ(reg(f, B_CSC, 0x04u), 0x2000u);
	CHECK_EQ(reg(f, B_CSC, 0x0cu), 0x20000000u);
	CHECK_EQ(reg(f, B_CSC, 0x18u), 0x2000u);
	CHECK_EQ(reg(f, B_CSC, 0x08u) | reg(f, B_CSC, 0x10u) | reg(f, B_CSC, 0x14u), 0u);
	CHECK_EQ(reg(f, B_PHY, 0x60u), 0x810c6000u);
	CHECK_EQ(reg(f, B_PHY, 0x64u), 0x00b8c451u);
	CHECK_EQ(reg(f, B_PHY, 0x68u), 0x46402e31u);
	CHECK_EQ(reg(f, B_PHY, 0x6cu), 0x00b8c005u);
	CHECK_EQ(reg(f, B_PHY, 0x70u), 0x42410261u);
	CHECK_EQ(reg(f, B_PHY, 0x74u), 0xcc021001u);
	CHECK_EQ(reg(f, B_PHY, 0x78u), 0xc8301c80u);
	CHECK_EQ(reg(f, B_PHY, 0x7cu), 0xb0804444u);
	CHECK_EQ(reg(f, B_PHY, 0x80u), 0xf80f8000u);
	/* The bits beside those that the reference changes are as the reset left them. */
	CHECK_EQ(reg(f, B_HDMI, 0xe8u) & ~1u, 0x8120u);
	CHECK_EQ(reg(f, B_HDMI, 0x114u), 0x700u);
	CHECK_EQ(reg(f, B_HDMI, 0x18cu), 0x00f00200u);
	CHECK_EQ(reg(f, B_HDMI, 0x198u), 0x00120010u);
	CHECK_EQ(reg(f, B_HDMI, 0x194u), 0x80000000u);
	/* ENABLE, underflow, frame count, clear RGB, blank insertion; a low sync has its bit. */
	CHECK_EQ(vid(f, f->port),
		 0xe0810000u | (t->v_positive ? 0u : 1u << 28) | (t->h_positive ? 0u : 1u << 27));
	CHECK_EQ(f->clk[1], 0xa0000000u);
	CHECK_EQ(f->clk[2] & (1u << (3u + f->port)), 0u);
	CHECK_EQ(k->timing.id, t->id);
	/* One second of it. */
	frames = f->p[f->port].frames;
	pass(f, 1000000u);
	frames = f->p[f->port].frames - frames;
	CHECK(frames + 1u >= t->millihertz / 1000u && frames <= t->millihertz / 1000u + 1u);
	CHECK_EQ(dtv_kms_running(k), 0u);
}

/* ---- The scenarios ------------------------------------------------------------------------------
 */

static void test_banks(void)
{
	uint64_t phys;
	uint32_t bytes, port;
	int b;

	for (b = 0; b < DTV_KMS_BANKS; b++) {
		for (port = 0u; port < 2u; port++) {
			CHECK(dtv_kms_bank_at((enum dtv_kms_bank)b, port, &phys, &bytes));
			/* The banks of the header are in the order of the blocks here. */
			CHECK_EQ(phys, kBlocks[b].at[port]);
			CHECK_EQ(bytes, kBlocks[b].bytes);
		}
		CHECK(!dtv_kms_bank_at((enum dtv_kms_bank)b, 2u, &phys, &bytes));
	}
	CHECK(!dtv_kms_bank_at(DTV_KMS_BANKS, 0u, &phys, &bytes));
	CHECK(!dtv_kms_bank_at(DTV_KMS_HVS, 0u, NULL, &bytes));
}

static void test_init_looks_and_writes_nothing(void)
{
	static const uint32_t layouts[2] = {0x53u, 0x54u};
	struct dtv_kms k;
	uint32_t l, port;

	for (l = 0u; l < 2u; l++) {
		for (port = 0u; port < 2u; port++) {
			struct fake *f = board(&k, layouts[l], port);

			CHECK_EQ(dtv_kms_init(&k, &kOps, f, port, CONSOLE), DTV_KMS_OK);
			CHECK_EQ(k.layout, layouts[l]);
			CHECK(!k.on && !k.foreign && !k.allow_cob_split);
			CHECK(dtv_kms_connected(&k));
			f->monitor = false;
			CHECK(!dtv_kms_connected(&k));
			CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK); /* dark already */
			CHECK_EQ(f->nwrites, 0u);
			CHECK_EQ(f->clock_sets, 0u);
			CHECK_EQ(f->log_lines, 0u);
			leave(f);
		}
	}
}

static void test_init_refuses(void)
{
	struct dtv_kms_ops half = kOps;
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(NULL, &kOps, f, 0u, CONSOLE), DTV_KMS_EINVAL);
	CHECK_EQ(dtv_kms_init(&k, NULL, f, 0u, CONSOLE), DTV_KMS_EINVAL);
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 2u, CONSOLE), DTV_KMS_EINVAL);
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, 0u), DTV_KMS_EINVAL);
	half.clock_max = NULL;
	CHECK_EQ(dtv_kms_init(&k, &half, f, 0u, CONSOLE), DTV_KMS_EINVAL);

	f->hvs[0] = 0x2452u; /* neither C0 nor D0 */
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_ENOTSUP);
	CHECK(strstr(f->log, "neither C0 nor D0") != NULL);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENOTSUP);
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_ENOTSUP);
	dtv_kms_report(&k);
	f->hvs[0] = 0x2454u;
	f->hvs[0x20 / 4] = 0u; /* the HVS is off */
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_ENOTSUP);
	f->hvs[0x20 / 4] = 0x802000f0u;
	CHECK_EQ(f->nwrites, 0u);
	leave(f);
}

/* Our port shows the console: nothing is written, ever, even when asked to start or stop. */
static void test_the_console_is_on_our_port(void)
{
	struct dtv_kms k;
	uint8_t edid[128];
	struct fake *f = board(&k, 0x54u, 0u);

	/* The core is told that the console's own port is its. */
	f->port = 1u;
	f->monitor = true;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 1u, CONSOLE), DTV_KMS_EBUSY);
	CHECK(strstr(f->log, "it shows the console") != NULL);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENOTSUP);
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_ENOTSUP);
	CHECK_EQ(dtv_kms_edid(&k, edid, 1u), DTV_KMS_ENOTSUP);
	CHECK(!dtv_kms_arm(&k, 0u));
	/* dtv_hvs.c's lists show another picture: the port is the console's all the same. */
	f->hvs[(0x4000u + 4u * 0x6a0u) / 4u] = 0x490cc007u;
	f->hvs[(0x4000u + 4u * 0x6a9u) / 4u] = 0x80000000u;
	f->hvs[r_lptrs(f, 1u) / 4u] = 0x6a0u;
	memset(&k, 0, sizeof(k));
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 1u, 0x12340000u), DTV_KMS_EBUSY);
	/* A list that does not end: it is not known what the port shows. */
	f->hvs[(0x4000u + 4u * 0x300u) / 4u] = 0x40000000u;
	f->hvs[r_lptrs(f, 1u) / 4u] = 0x300u;
	memset(&k, 0, sizeof(k));
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 1u, 0x12340000u), DTV_KMS_ENOTSUP);
	CHECK_EQ(f->nwrites, 0u);
	CHECK_EQ(f->violations, 0u);
	free(f);
}

/* The console comes to our port after the init: it is left alone. */
static void test_the_console_moves_to_our_port(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	firmware_lights(f, 0u, 0x420u, CONSOLE, 0x00001000u, 0x3bf01e00u);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_EBUSY);
	CHECK_EQ(f->nwrites, 0u);
	leave(f);
}

/*
 * The PLL's words, each worked out by hand.  With x = 5 times the pixel clock, the divider d is the
 * middle one of those that keep x * d in [4, 6) GHz, and the rate is floor(x * d / 54 MHz * 2^22),
 * with bit 31 beside it.
 *   25.175 MHz: x = 125.875 M; d from 32 (4.028 G) to 47 (5.916 G), so 32 + 7 = 39;
 *               4909.125 / 54 = 90.90972..., * 4194304 = 381303011.5: 0x16ba38e3;
 *   74.25 MHz:  x = 371.25 M; 11 (4.084 G) to 16 (5.94 G): 13; 4826.25 / 54 = 89.375 exactly,
 *               * 4194304 = 374865920: 0x16580000;
 *   148.5 MHz:  x = 742.5 M; 6 (4.455 G) to 8 (5.94 G): 7; 5197.5 / 54 = 96.25: 0x18100000;
 *   297 MHz:    x = 1485 M; 3 (4.455 G) to 4 (5.94 G): 3; 4455 / 54 = 82.5: 0x14a00000;
 *   594 MHz:    x = 2970 M; 2 alone (5.94 G): 5940 / 54 = 110: 0x1b800000.
 * Pectin's transmit_values::make_plan, compiled on the host, gives the same words, and the lanes'.
 * The bench's firmware has the third on HDMI1, and on HDMI0, for 25.2 MHz, 39 and 54 MHz times 91:
 * 0x96c00000 (dtvhdmiaudio=1).
 */
static void test_the_pll_words(void)
{
	static const struct {
		const struct dtv_timing *t;
		uint32_t divider, rate, words, data, clock;
	} want[5] = {
	    {&k480p, 0x427u, 0x96ba38e3u, 0u, 0x80828700u, 0x80828700u},
	    {&k720p, 0x40du, 0x96580000u, 0u, 0x80828700u, 0x80828700u},
	    {&k1080p, 0x407u, 0x98100000u, 0u, 0x80828700u, 0x80828700u},
	    {&k4k30, 0x403u, 0x94a00000u, 0u, 0x848f8700u, 0x849f8f00u},
	    {&k4k60, 0x402u, 0x9b800000u, 3u, 0x848f8700u, 0x849f8f00u},
	};
	struct dtv_timing odd = k1080p;
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 5u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);

		f->scdc = true;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, want[i].t, &kFast), DTV_KMS_OK);
		CHECK_EQ(reg(f, B_PHY, 0x2cu), want[i].divider);
		CHECK_EQ(reg(f, B_RM, 0x18u), want[i].rate);
		CHECK_EQ(reg(f, B_PHY, 0x54u), want[i].words);
		CHECK_EQ(reg(f, B_PHY, 0x08u), want[i].data);
		CHECK_EQ(reg(f, B_PHY, 0x0cu), want[i].data);
		CHECK_EQ(reg(f, B_PHY, 0x10u), want[i].data);
		CHECK_EQ(reg(f, B_PHY, 0x14u), want[i].clock);
		CHECK_EQ(pixel_hz(&f->p[0]), want[i].t->clock);
		leave(f);
	}
	/* The ends of the range, and of the lanes' bands: words printed by Pectin's make_plan. */
	{
		static const uint32_t edge[8][5] = {
		    /* clock, divider, rate, word select, data lanes */
		    {25200000u, 0x427u, 0x96c00000u, 0u, 0x80828700u}, /* the firmware's */
		    {25000000u, 0x427u, 0x9691c71cu, 0u, 0x80828700u},
		    {221999999u, 0x404u, 0x948e38e2u, 0u, 0x80828700u},
		    {222000000u, 0x404u, 0x948e38e3u, 0u, 0xc0870000u},
		    {296999999u, 0x403u, 0x949ffffeu, 0u, 0xc0870000u},
		    {340000000u, 0x403u, 0x979c71c7u, 3u, 0x848f8700u},
		    {340000001u, 0x403u, 0x979c71c8u, 3u, 0x848f8700u},
		    {600000000u, 0x402u, 0x9bc71c71u, 3u, 0x848f8700u},
		};

		for (i = 0u; i < 8u; i++) {
			struct fake *f = board(&k, 0x54u, 0u);

			f->scdc = true;
			odd.clock = edge[i][0];
			CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
			CHECK_EQ(start(&k, &odd, &kFast), DTV_KMS_OK);
			CHECK_EQ(reg(f, B_PHY, 0x2cu), edge[i][1]);
			CHECK_EQ(reg(f, B_RM, 0x18u), edge[i][2]);
			CHECK_EQ(reg(f, B_PHY, 0x54u), edge[i][3]);
			CHECK_EQ(reg(f, B_PHY, 0x08u), edge[i][4]);
			/* Scrambled above 340 MHz, and not at it. */
			CHECK_EQ(reg(f, B_HDMI, 0x1e4u), odd.clock > 340000000u ? 1u : 0u);
			CHECK_EQ(f->scdc_config, odd.clock > 340000000u ? 3u : 0u);
			leave(f);
		}
	}
}

static void test_start_1080p60(void)
{
	/* Pectin's scanout_image::compose, raster_image::prepare and video_plan::avi print these
	 * for 1920x1080 on port 0 of a D0; the core's front porch (4 << 16) is Malum's. */
	static const uint32_t list[10] = {0x490cc007u, 0u,	    0x0000fff0u, 0x0437077fu,
					  0xc0c0c0c0u, 0x00000401u, 0x23456000u, 0x00001e00u,
					  0x80000000u, 0x80000000u};
	struct dtv_kms k;
	uint64_t began;
	uint32_t i, at;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	began = f->now_us;
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK(f->now_us - began < 150000u);
	at = armed_list(f);
	CHECK(at >= 0x700u && at < 0x880u);
	for (i = 0u; i < 10u; i++) {
		CHECK_EQ(word(f, at + i), list[i]);
		/* The two other pictures: the same list but for the address. */
		if (i != 5u && i != 6u) {
			CHECK_EQ(word(f, at + 0x20u + i), list[i]);
			CHECK_EQ(word(f, at + 0x40u + i), list[i]);
		}
	}
	CHECK_EQ(word(f, at + 0x25u), 0x00000401u);
	CHECK_EQ(word(f, at + 0x26u), 0xa0000000u);
	CHECK_EQ(word(f, at + 0x45u), 0x00000402u);
	CHECK_EQ(word(f, at + 0x46u), 0xffff0000u);
	/* After the firmware's 7664 and a gap of 16: 7680 to 15344. */
	CHECK_EQ(hvs(f, r_cob(f, 0u)), 0x3bf01e00u);
	CHECK_EQ(k.cob_first, 7680u);
	CHECK_EQ(k.cob_last, 15344u);
	CHECK_EQ(hvs(f, r_cob(f, 1u)), FW_COB);
	CHECK_EQ(reg(f, B_HDMI, 0xecu), 0x0058c780u);
	CHECK_EQ(reg(f, B_HDMI, 0xf0u), 0x0094002cu);
	CHECK_EQ(reg(f, B_HDMI, 0xf4u), 0x05040438u);
	CHECK_EQ(reg(f, B_HDMI, 0x100u), 0x05040438u);
	CHECK_EQ(reg(f, B_HDMI, 0xf8u), 0x24u);
	CHECK_EQ(reg(f, B_HDMI, 0x104u), 0x24u);
	CHECK_EQ(reg(f, B_PV, 0x0cu), 0x0094002cu);
	CHECK_EQ(reg(f, B_PV, 0x10u), 0x00580780u);
	CHECK_EQ(reg(f, B_PV, 0x14u), 0x00240005u);
	CHECK_EQ(reg(f, B_PV, 0x18u), 0x00040438u);
	/* The InfoFrame: 16:9, full range, CTA number 16. */
	CHECK_EQ(reg(f, B_PACKET, 0x48u), 0x000d0282u);
	CHECK_EQ(reg(f, B_PACKET, 0x4cu), 0x0828002fu);
	CHECK_EQ(reg(f, B_PACKET, 0x50u), 0x10u);
	for (i = 0x54u; i < 0x6cu; i += 4u) {
		CHECK_EQ(reg(f, B_PACKET, i), 0u);
	}
	CHECK_EQ(reg(f, B_HDMI, 0xc4u), 0x10004u);
	CHECK_EQ(reg(f, B_HDMI, 0xe8u) & 1u, 1u);
	CHECK_EQ(f->scdc_writes, 0u);
	CHECK_EQ(f->transfers, 0u);
	/* 1.01 times 148.5 MHz is what the firmware has already; the HVS's own clock goes up. */
	CHECK_EQ(f->clock_sets, 1u);
	CHECK_EQ(f->hz[2], 910000000u);
	check_lit(f, &k, &k1080p);
	CHECK(strstr(f->log, "1920x1080 at 60000 mHz") != NULL);

	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	check_dark(f, &k);
	CHECK_EQ(vid(f, 0u) & ENB, ENB); /* never cleared */
	i = f->nwrites;
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	CHECK_EQ(f->nwrites, i);
	CHECK_EQ(f->clock_sets, 1u);
	leave(f);
}

static void test_start_every_signal_on_both_ports_and_chips(void)
{
	static const struct {
		const struct dtv_timing *t;
		uint32_t avi; /* the second word: the checksum, the shape, the range */
		uint32_t m2mc, bvb;
	} want[6] = {
	    {&k480p, 0x0818004eu, 149985000u, 75000000u},
	    {&k720p, 0x0828003bu, 149985000u, 75000000u},
	    {&k1080p, 0x0828002fu, 149985000u, 75000000u},
	    {&k4k30, 0x082800e0u, 299970000u, 150000000u},
	    {&k1440p144, 0x0828003fu, 585880800u, 300000000u},
	    {&k4k60, 0x082800deu, 599940000u, 300000000u},
	};
	struct dtv_kms k;
	uint32_t i, port, layout;

	for (i = 0u; i < 6u; i++) {
		for (port = 0u; port < 2u; port++) {
			for (layout = 0x53u; layout <= 0x54u; layout++) {
				struct fake *f = board(&k, layout, port);
				uint32_t at;

				f->scdc = true;
				CHECK_EQ(dtv_kms_init(&k, &kOps, f, port, CONSOLE), DTV_KMS_OK);
				CHECK_EQ(start(&k, want[i].t, &kFast), DTV_KMS_OK);
				CHECK_EQ(reg(f, B_PACKET, 0x4cu), want[i].avi);
				CHECK_EQ(reg(f, B_PACKET, 0x50u), want[i].t->vic);
				CHECK_EQ(f->hz[0], want[i].m2mc);
				CHECK_EQ(f->hz[1], want[i].bvb);
				at = armed_list(f);
				CHECK_EQ(word(f, at), layout == 0x54u ? 0x490cc007u : 0x4900c007u);
				CHECK_EQ(word(f, at + 2u),
					 layout == 0x54u ? 0x0000fff0u : 0x4000fff0u);
				CHECK_EQ(f->scdc_config, want[i].t->scrambled ? 3u : 0u);
				CHECK_EQ(reg(f, B_HDMI, 0x1e4u), want[i].t->scrambled ? 1u : 0u);
				if (!want[i].t->scrambled) {
					CHECK_EQ(f->scdc_writes, 0u);
				}
				check_lit(f, &k, want[i].t);
				CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
				check_dark(f, &k);
				CHECK_EQ(f->scdc_config, 0u); /* the monitor is told the end */
				leave(f);
			}
		}
	}
}

static void test_a_dvi_monitor(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k720p, &kDvi), DTV_KMS_OK);
	CHECK_EQ(reg(f, B_HDMI, 0xe8u) & 1u, 0u);
	CHECK_EQ(reg(f, B_HDMI, 0xc4u), 0u); /* no packet */
	CHECK_EQ(reg(f, B_PACKET, 0x48u), 0u);
	check_lit(f, &k, &k720p);
	/* A DVI monitor takes no scrambled signal, whatever else it says. */
	{
		struct dtv_timings_sink sink = {.hdmi = false, .scdc = true};

		CHECK_EQ(start(&k, &k4k60, &sink), DTV_KMS_EINVAL);
		check_dark(f, &k);
	}
	leave(f);
}

static void test_start_refuses_what_the_port_or_the_monitor_does_not_take(void)
{
	struct dtv_timings_sink slow = {.hdmi = true, .scdc = true, .tmds_max = 300000000};
	uint64_t bad[3] = {0x100000000u, 0x100000002u, 0x3f0000000u};
	struct dtv_timing t;
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k4k60, &kPlain), DTV_KMS_EINVAL); /* no SCDC */
	CHECK_EQ(start(&k, &k1440p144, &kPlain), DTV_KMS_EINVAL);
	CHECK(strstr(f->log, "does not take this pixel clock") != NULL);
	CHECK_EQ(start(&k, &k4k60, &slow), DTV_KMS_EINVAL);
	CHECK_EQ(start(&k, &k1080p, NULL), DTV_KMS_EINVAL);
	CHECK_EQ(dtv_kms_start(&k, NULL, &kPlain, kPictures, 1u, 7680u, 1920u, 1080u),
		 DTV_KMS_EINVAL);
#define REFUSED(field, value)                                                                      \
	do {                                                                                       \
		t = k1080p;                                                                        \
		t.field = (value);                                                                 \
		CHECK_EQ(start(&k, &t, &kFast), DTV_KMS_EINVAL);                                   \
	} while (0)
	REFUSED(width, 639);
	REFUSED(width, 4097);
	REFUSED(height, 479);
	REFUSED(height, 2161);
	REFUSED(clock, 24999999u);
	REFUSED(clock, 600000001u);
	REFUSED(h_sync, 0);
	REFUSED(h_sync, 2048);
	REFUSED(h_back, 0);
	REFUSED(h_back, 2048);
	REFUSED(h_front, 8192);
	REFUSED(v_sync, 0);
	REFUSED(v_sync, 32);
	REFUSED(v_back, 0);
	REFUSED(v_back, 512);
#undef REFUSED
	/* The pictures: how many, their size, their pitch, their addresses. */
#define PICTURES(address, count, pitch, w, h)                                                      \
	do {                                                                                       \
		pass(f, 1u);                                                                       \
		CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, address, count, pitch, w, h),         \
			 DTV_KMS_EINVAL);                                                          \
	} while (0)
	PICTURES(NULL, 1u, 7680u, 1920u, 1080u);
	PICTURES(kPictures, 0u, 7680u, 1920u, 1080u);
	PICTURES(kPictures, 4u, 7680u, 1920u, 1080u);
	PICTURES(kPictures, 1u, 7676u, 1920u, 1080u);
	PICTURES(kPictures, 1u, 7682u, 1920u, 1080u);
	PICTURES(kPictures, 1u, 0x20000u, 1920u, 1080u);
	PICTURES(kPictures, 1u, 7680u, 0u, 1080u);
	PICTURES(kPictures, 1u, 7680u, 1920u, 0u);
	PICTURES(kPictures, 1u, 7684u, 1921u, 1080u);
	PICTURES(kPictures, 1u, 7680u, 1920u, 1081u);
	PICTURES(bad, 2u, 7680u, 1920u, 1080u); /* the second is not on a pixel */
	bad[1] = 0u;
	PICTURES(bad, 2u, 7680u, 1920u, 1080u);
	bad[1] = 0xffffffffffu - 7680u; /* it ends past 40 bits */
	bad[1] &= ~(uint64_t)3u;
	PICTURES(bad, 2u, 7680u, 1920u, 1080u);
	bad[1] = 0x10000000000u;
	PICTURES(bad, 2u, 7680u, 1920u, 1080u);
#undef PICTURES
	CHECK_EQ(f->nwrites, 0u);
	CHECK_EQ(f->clock_sets, 0u);
	/* No monitor: nothing is written either. */
	f->monitor = false;
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENXIO);
	CHECK_EQ(f->nwrites, 0u);
	/* But a signal that is on goes dark when the next one is refused. */
	f->monitor = true;
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k4k60, &kPlain), DTV_KMS_EINVAL);
	check_dark(f, &k);
	leave(f);
}

static void test_start_again_with_another_signal(void)
{
	static const struct dtv_timing *const order[7] = {&k1080p, &k4k60, &k720p,    &k720p,
							  &k480p,  &k4k30, &k1440p144};
	struct dtv_kms k;
	uint32_t seen = 0u, before = 0u, i;
	struct fake *f = board(&k, 0x54u, 0u);

	f->scdc = true;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	for (i = 0u; i < 7u; i++) {
		uint32_t was[3] = {f->hz[0], f->hz[1], f->hz[2]};

		CHECK_EQ(start(&k, order[i], &kFast), DTV_KMS_OK);
		check_lit(f, &k, order[i]);
		CHECK_EQ(f->scdc_config, order[i]->scrambled ? 3u : 0u);
		CHECK_EQ(k.set == before && i != 0u, false); /* never the lists that were shown */
		before = k.set;
		seen |= 1u << k.set;
		CHECK(f->hz[0] >= was[0] && f->hz[1] >= was[1] && f->hz[2] >= was[2]);
		(void)dtv_kms_arm(&k, i % 3u);
	}
	CHECK_EQ(seen & 3u, 3u);
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	check_dark(f, &k);
	leave(f);
}

static void test_three_pictures_in_turn(void)
{
	struct dtv_kms k;
	uint32_t i, reads, writes, beam, turn;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK(!dtv_kms_arm(&k, 0u)); /* dark */
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	for (turn = 0u; turn < 9u; turn++) {
		i = (turn + 1u) % 3u;
		CHECK_EQ(dtv_kms_running(&k), turn % 3u);
		reads = f->reads;
		writes = f->nwrites;
		CHECK(dtv_kms_arm(&k, i));
		CHECK_EQ(f->nwrites, writes + 1u); /* one write, and no reading */
		CHECK_EQ(f->reads, reads);
		CHECK_EQ(dtv_kms_running(&k), turn % 3u);
		CHECK_EQ(dtv_kms_free(&k), (turn + 2u) % 3u);
		beam = dtv_kms_beam(&k);
		pass(f, 16667u);
		CHECK_EQ((dtv_kms_beam(&k) - beam) & 63u, 1u);
		CHECK_EQ(dtv_kms_running(&k), i);
		CHECK(dtv_kms_free(&k) != i);
	}
	CHECK(!dtv_kms_arm(&k, 3u));
	CHECK(!dtv_kms_arm(&k, DTV_KMS_NONE));
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	CHECK(!dtv_kms_arm(&k, 0u));

	/* One picture alone: none is ever free.  Two: the other one. */
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 1u, 7680u, 1920u, 1080u),
		 DTV_KMS_OK);
	CHECK_EQ(dtv_kms_free(&k), DTV_KMS_NONE);
	CHECK(!dtv_kms_arm(&k, 1u));
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 2u, 7680u, 1920u, 1080u),
		 DTV_KMS_OK);
	CHECK_EQ(dtv_kms_free(&k), 1u);
	CHECK(dtv_kms_arm(&k, 1u));
	CHECK_EQ(dtv_kms_free(&k), DTV_KMS_NONE);
	leave(f);
}

/* 20,000 steps of arms and of time: a free picture is never one that is read or will be. */
static void test_a_long_walk(void)
{
	struct dtv_kms k;
	uint32_t seed = 12345u, i, armed = 0u, wrong = 0u;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k720p, &kPlain), DTV_KMS_OK);
	for (i = 0u; i < 20000u; i++) {
		uint32_t nothing;

		seed = seed * 1103515245u + 12345u;
		if ((seed >> 16) % 3u == 0u) {
			nothing = dtv_kms_free(&k);
			if (nothing == dtv_kms_running(&k) || nothing == armed || nothing > 2u) {
				wrong++;
			}
			armed = nothing;
			wrong += dtv_kms_arm(&k, armed) ? 0u : 1u;
		} else {
			pass(f, (seed >> 20) % 9000u);
		}
	}
	CHECK_EQ(wrong, 0u);
	leave(f);
}

static void test_a_scaled_picture(void)
{
	/* Pectin's own Desktop plane for 1280x1024 on 1920x1080 at the filter 0x760, printed on the
	 * host: 1350 pixels wide, centred at 285. */
	static const uint32_t list[18] = {
	    0x520c4007u, 0x0000011du, 0x0000fff0u, 0x04370545u, 0x03ff04ffu, 0xc0c0c0c0u,
	    0x00000401u, 0x23456000u, 0x00001400u, 0x00000000u, 0x40f2b861u, 0x40f2b860u,
	    0xc0c0c0c0u, 0x00000760u, 0x00000760u, 0x00000760u, 0x00000760u, 0x80000000u};
	struct dtv_kms k;
	uint32_t i, at;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 3u, 5120u, 1280u, 1024u),
		 DTV_KMS_OK);
	at = armed_list(f);
	CHECK_EQ(at, 0x700u);
	for (i = 0u; i < 18u; i++) {
		CHECK_EQ(word(f, at + i), list[i]);
	}
	CHECK_EQ(word(f, at + 18u), 0x80000000u);
	/* The filter's middle and ends, by hand: 240 twice; its first taps are 0. */
	CHECK_EQ(word(f, 0x765u), 240u | (240u << 9));
	CHECK_EQ(word(f, 0x760u), 0u);
	CHECK_EQ(word(f, 0x764u), word(f, 0x766u));
	check_lit(f, &k, &k1080p);
	CHECK(dtv_kms_arm(&k, 2u));
	pass(f, 20000u);
	CHECK_EQ(dtv_kms_running(&k), 2u);
	/* Again, smaller, on a larger signal: other lists, another filter, none while it is read.
	 */
	CHECK_EQ(dtv_kms_start(&k, &k4k30, &kPlain, kPictures, 2u, 7680u, 1920u, 1080u),
		 DTV_KMS_OK);
	at = armed_list(f);
	CHECK_EQ(at, 0x780u);
	CHECK_EQ(word(f, at + 1u), 0u); /* the whole screen */
	CHECK_EQ(word(f, at + 3u), 0x086f0effu);
	CHECK_EQ(word(f, at + 4u), 0x0437077fu);
	CHECK_EQ(word(f, at + 13u), 0x7e0u); /* its own set's filter */
	leave(f);

	/* Port 1 has the second half of the scaler's line memory. */
	f = board(&k, 0x53u, 1u);
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 1u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 1u, 5120u, 1280u, 1024u),
		 DTV_KMS_OK);
	at = armed_list(f);
	CHECK_EQ(at, 0x880u);
	CHECK_EQ(word(f, at + 9u), 512u);
	CHECK_EQ(word(f, at + 13u), 0x8e0u);
	leave(f);
}

/* The other channel scales its picture: in its half, nothing changes; in ours, only a picture that
 * is not scaled can be shown. */
static void test_the_other_channel_scales(void)
{
	struct dtv_kms k;
	uint32_t words[DTV_HVS_SCALED_MAX], i, n;
	struct fake *f = board(&k, 0x54u, 0u);

	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	n = dtv_hvs_build_scaled(words, kConsole, 1280u, 720u, 1920u, 1080u, 512u, 0x690u);
	CHECK(n != 0u);
	for (i = 0u; i < n; i++) {
		f->hvs[(0x4000u + 4u * (0x630u + i)) / 4u] = words[i];
	}
	f->hvs[r_lptrs(f, 1u) / 4u] = 0x630u;
	pass(f, 20000u);
	CHECK_EQ(hvs(f, r_dl(f, 1u)), 0x630u);
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 1u, 5120u, 1280u, 1024u),
		 DTV_KMS_OK);
	f->hvs[(0x4000u + 4u * 0x639u) / 4u] = 256u;
	CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 1u, 5120u, 1280u, 1024u),
		 DTV_KMS_ENOTSUP);
	check_dark(f, &k);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	f->hvs[r_lptrs(f, 1u) / 4u] = 0x3e0u;
	leave(f);
}

static void test_the_prefetch_memory(void)
{
	static const struct {
		uint32_t its, ours;
	} want[6] = {
	    {0x01992000u, 0x00000400u}, /* the bench's: 409, number 8 */
	    {0x00000400u, 0x01000800u}, /* Pectin's own place and number, taken */
	    {0x00100800u, 0x02000400u}, /* 16 to 272: the first two quarters */
	    {0x03000400u, 0x00000800u}, /* the number alone */
	    {0x01000000u, 0x00000400u}, {0x00ff2000u, 0x02000400u},
	};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 6u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);

		f->hvs[(0x4000u + 4u * 0x3e5u) / 4u] = want[i].its;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
		CHECK_EQ(word(f, armed_list(f) + 5u) & ~0xffu, want[i].ours);
		leave(f);
	}
	/* A port 1 of ours beside the bench's plane: its own quarter is taken. */
	{
		struct fake *f = board(&k, 0x54u, 1u);

		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 1u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
		CHECK_EQ(word(f, armed_list(f) + 5u) & ~0xffu, 0x03000800u);
		leave(f);
	}
	/* Four planes that leave no quarter: 100, 400, 600 and 768. */
	{
		static const uint32_t at[4] = {100u, 400u, 600u, 768u};
		struct fake *f = board(&k, 0x54u, 0u);
		uint32_t j;

		for (i = 0u; i < 4u; i++) {
			for (j = 0u; j < 8u; j++) {
				f->hvs[(0x4000u + 4u * (0x100u + 9u * i + j)) / 4u] = kConsole[j];
			}
			f->hvs[(0x4000u + 4u * (0x100u + 9u * i)) / 4u] = 0x490cc007u;
			f->hvs[(0x4000u + 4u * (0x105u + 9u * i)) / 4u] = at[i] << 16 | (i + 3u)
											    << 10;
		}
		f->hvs[(0x4000u + 4u * 0x124u) / 4u] = 0x80000000u;
		f->hvs[r_lptrs(f, 1u) / 4u] = 0x100u;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENOTSUP);
		CHECK(strstr(f->log, "no prefetch memory") != NULL);
		CHECK_EQ(f->nwrites, 0u);
		f->hvs[r_lptrs(f, 1u) / 4u] = 0x3e0u;
		leave(f);
	}
}

static void test_the_line_buffer(void)
{
	static const struct {
		uint32_t
		    cob[3]; /* as the firmware leaves them; ours is channel 0, channel 1 runs */
		bool third; /* channel 2 runs too */
		const struct dtv_timing *t;
		uint32_t ours; /* 0: refused */
	} want[13] = {
	    /* Pectin's shares already: ours is kept, for any signal, and not even written. */
	    {{0x87004b10u, 0x4b000f10u, 0x0f000000u}, false, &k4k60, 0x87004b10u},
	    {{0x87004b10u, 0x4b000f10u, 0x0f000000u}, false, &k1080p, 0x87004b10u},
	    /* Too small for 4K, but good for 1080p: 0 to 7664. */
	    {{0x1df00000u, 0x4b001e00u, 0u}, false, &k1080p, 0x1df00000u},
	    /* 19200 + 16 to 34560: 15344 exactly. */
	    {{0x1df00000u, 0x4b001e00u, 0u}, false, &k4k60, 0x87004b10u},
	    /* The same, one step of 16 later: it does not fit before 34560, nor before 0x1e00. */
	    {{0u, 0x4b101e00u, 0u}, false, &k4k60, 0u},
	    /* The running channel has it all. */
	    {{0u, 0x87000000u, 0u}, false, &k1080p, 0u},
	    {{0u, 0x87000000u, 0u}, false, &k480p, 0u},
	    /* Before it, when it starts late: 0 to 7664, and the gap. */
	    {{0u, 0x87001e00u, 0u}, false, &k1080p, 0x1df00000u},
	    /* A third channel that is off gives way only when nothing else is left... */
	    {{0u, 0x3c000000u, 0x87003c10u}, false, &k1080p, 0x5a003c10u},
	    /* ... and never when it runs. */
	    {{0u, 0x3c000000u, 0x87003c10u}, true, &k1080p, 0u},
	    /* A running channel's share past 34560 shows that the buffer goes that far. */
	    {{0u, 0x70000000u, 0xad809000u}, true, &k1080p, 0x8e007010u},
	    {{0u, 0xad807000u, 0x6ff00000u}, true, &k1080p, 0u},
	    /* A running channel whose share is not understood. */
	    {{0u, 0u, 0u}, false, &k1080p, 0u},
	};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 13u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);
		uint32_t ch;

		f->scdc = true;
		for (ch = 0u; ch < 3u; ch++) {
			f->hvs[r_cob(f, ch) / 4u] = want[i].cob[ch];
		}
		if (want[i].third) {
			f->hvs[r_ctrl(f, 2u) / 4u] = ENB;
		}
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		if (want[i].ours != 0u) {
			CHECK_EQ(start(&k, want[i].t, &kFast), DTV_KMS_OK);
			CHECK_EQ(hvs(f, r_cob(f, 0u)), want[i].ours);
			CHECK_EQ(k.cob_first, want[i].ours & 0xffffu);
			CHECK_EQ(k.cob_last, want[i].ours >> 16);
		} else {
			CHECK_EQ(start(&k, want[i].t, &kFast), DTV_KMS_ENOTSUP);
			CHECK(strstr(f->log, "line buffer") != NULL);
			CHECK_EQ(f->nwrites, 0u);
			CHECK_EQ(hvs(f, r_cob(f, 0u)), want[i].cob[0]);
		}
		CHECK_EQ(hvs(f, r_cob(f, 1u)), want[i].cob[1]);
		CHECK_EQ(hvs(f, r_cob(f, 2u)), want[i].cob[2]);
		leave(f);
	}
}

/* allow_cob_split: Pectin's three shares, and only when nothing else is left. */
static void test_the_line_buffer_given_out_anew(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	k.allow_cob_split = true;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK(k.allow_cob_split); /* the init keeps it */
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(hvs(f, r_cob(f, 0u)), 0x3bf01e00u); /* there was room: nobody's share moved */
	CHECK_EQ(hvs(f, r_cob(f, 1u)), FW_COB);
	leave(f);

	f = board(&k, 0x54u, 0u);
	k.allow_cob_split = true;
	f->hvs[r_cob(f, 1u) / 4u] = 0x87000000u;
	f->split_ok = true;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(hvs(f, r_cob(f, 0u)), 0x87004b10u);
	CHECK_EQ(hvs(f, r_cob(f, 1u)), 0x4b000f10u);
	CHECK_EQ(hvs(f, r_cob(f, 2u)), 0x0f000000u);
	CHECK_EQ(f->split_writes, 2u);
	CHECK_EQ(k.cob_last, 34560u);
	/* The next signal finds its share there. */
	CHECK_EQ(start(&k, &k720p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(f->split_writes, 2u);
	leave(f);
}

/* The firmware's lists reach the words of ours: nothing is written. */
static void test_the_firmwares_lists_are_in_the_way(void)
{
	struct dtv_kms k;
	uint32_t i, where;

	for (where = 0u; where < 4u; where++) {
		/* A plane that ends at 0x700; one that begins in our words; one on the dark third
		 * channel; and a list that does not end. */
		static const uint32_t at[4] = {0x6e0u, 0x87fu, 0x7f0u, 0xffcu};
		struct fake *f = board(&k, 0x54u, 0u);
		uint32_t ch = where == 2u ? 2u : 1u;

		for (i = 0u; i < 8u && at[where] + i < WORDS; i++) {
			f->hvs[(0x4000u + 4u * (at[where] + i)) / 4u] = kConsole[i];
		}
		f->hvs[r_lptrs(f, ch) / 4u] = at[where];
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENOTSUP);
		CHECK_EQ(f->nwrites, 0u);
		f->hvs[r_lptrs(f, 1u) / 4u] = 0x3e0u;
		leave(f);
	}
}

static void test_the_shared_clocks(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	/* At their largest already: none is asked for. */
	f->scdc = true;
	memcpy(f->hz, f->max_hz, sizeof(f->hz));
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k4k60, &kFast), DTV_KMS_OK);
	CHECK_EQ(f->clock_sets, 0u);
	CHECK_EQ(start(&k, &k480p, &kFast), DTV_KMS_OK); /* a small one lowers none */
	CHECK_EQ(f->clock_sets, 0u);
	leave(f);

	/* 600 MHz wants 606 of a clock that stops at 600; a slow one is put at 120 at least. */
	{
		struct dtv_timing t = k4k60;

		f = board(&k, 0x54u, 0u);
		f->scdc = true;
		f->hz[0] = 100000000u;
		t.clock = 600000000u;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k480p, &kFast), DTV_KMS_OK);
		CHECK_EQ(f->hz[0], 120000000u);
		CHECK_EQ(start(&k, &t, &kFast), DTV_KMS_OK);
		CHECK_EQ(f->hz[0], 600000000u);
		leave(f);
	}

	/* What cannot be: refused before anything is written. */
	{
		uint32_t i;

		for (i = 0u; i < 5u; i++) {
			f = board(&k, 0x54u, 0u);
			f->scdc = true;
			switch (i) {
			case 0u:
				f->max_hz[0] = 500000000u; /* below the pixel clock */
				break;
			case 1u:
				f->max_hz[1] = 200000000u; /* below the 300 of 4K */
				break;
			case 2u:
				f->max_hz[0] = 0u; /* not known */
				break;
			case 3u:
				f->hz[1] = 0u; /* it may be lowered without knowing */
				break;
			default:
				f->hz[2] = 0u;
				break;
			}
			CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
			CHECK_EQ(start(&k, &k4k60, &kFast), DTV_KMS_ENOTSUP);
			CHECK(strstr(f->log, "refused: clock 1") != NULL);
			CHECK_EQ(f->nwrites, 0u);
			CHECK_EQ(f->clock_sets, 0u);
			leave(f);
		}
	}

	/* The HVS's own clock: left alone when its largest is not known, or not 500 MHz. */
	f = board(&k, 0x54u, 0u);
	f->max_hz[2] = 0u;
	f->hz[2] = 0u;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(f->clock_sets, 0u);
	leave(f);

	/* The firmware says no, or says yes and does nothing. */
	f = board(&k, 0x54u, 0u);
	f->clock_error = 5;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k4k30, &kPlain), DTV_KMS_EIO);
	CHECK_EQ(f->nwrites, 0u);
	f->clock_error = 0;
	f->clock_stuck = true;
	CHECK_EQ(start(&k, &k4k30, &kPlain), DTV_KMS_EIO);
	CHECK(strstr(f->log, "a clock did not rise") != NULL);
	CHECK_EQ(f->nwrites, 0u);
	leave(f);
}

/* Each step that does not end: a code, a line that says which, the port dark, in a bounded time. */
static void test_each_step_that_fails(void)
{
	static const char *const says[8] = {
	    "the pixel clock does not run",	    "the HDMI scheduler does not follow",
	    "the InfoFrame's slot does not follow", "the HDMI FIFO is not centred",
	    "the HVS does not run our list",	    "did not read back",
	    "does not answer about scrambling",	    "the HVS does not run our list"};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 8u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);
		uint64_t began = f->now_us;

		f->scdc = true;
		f->never_locks = i == 0u;
		f->scheduler_stuck = i == 1u;
		f->packets_stuck = i == 2u;
		f->p[0].packets_before = 0u;
		f->fifo_stuck = i == 3u;
		f->never_latches = i == 4u;
		f->bad_word = i == 5u ? 0x747u : 0u;
		f->scdc_naks = i == 6u ? 1000u : 0u;
		f->one_frame = i == 7u;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, i == 6u ? &k4k60 : &k1080p, &kFast), DTV_KMS_EIO);
		CHECK(strstr(f->log, says[i]) != NULL);
		CHECK(strstr(f->log, "dtvkms:  PHY") != NULL); /* the registers, as they were */
		CHECK(f->now_us - began < 700000u);
		check_dark(f, &k);
		CHECK_EQ(vid(f, 0u) & (i == 5u ? 0u : ENB), i == 5u ? 0u : ENB);
		/* And the next try, once it is mended, is good. */
		f->never_locks = f->scheduler_stuck = f->packets_stuck = f->fifo_stuck = false;
		f->never_latches = f->one_frame = false;
		f->bad_word = 0u;
		f->scdc_naks = 0u;
		CHECK_EQ(start(&k, &k1080p, &kFast), DTV_KMS_OK);
		check_lit(f, &k, &k1080p);
		leave(f);
	}
}

/* A PLL that never locks under a DVI signal, whose scheduler has nothing to say. */
static void test_no_pixel_clock_on_dvi(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	f->never_locks = true;
	f->tolerate = true; /* the FIFO is centred on a video that does not run: seen after */
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	f->p[0].centred = 2u;
	CHECK_EQ(start(&k, &k1080p, &kDvi), DTV_KMS_EIO);
	CHECK(strstr(f->log, "the HVS does not run our list") != NULL);
	check_dark(f, &k);
	CHECK_EQ(f->violations, 2u); /* the two centrings, and nothing else */
	f->violations = 0u;
	leave(f);
}

/* The monitor answers the first SCDC write late, or only once there is a clock. */
static void test_scrambling_is_said_again(void)
{
	static const uint32_t naks[5] = {0u, 2u, 3u, 8u, 9u};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 5u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);

		f->scdc = true;
		f->scdc_naks = naks[i];
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		/* Three tries before the clock, six after it: the ninth is the last. */
		CHECK_EQ(start(&k, &k4k60, &kFast), naks[i] < 9u ? DTV_KMS_OK : DTV_KMS_EIO);
		CHECK_EQ(f->scdc_writes,
			 naks[i] < 3u ? naks[i] + 2u : (naks[i] < 9u ? naks[i] + 1u : 10u));
		leave(f);
	}
}

/* The monitor is unplugged at each millisecond of the start: a plain signal, then a scrambled one.
 */
static void test_the_monitor_leaves_at_any_time(void)
{
	struct dtv_kms k;
	uint32_t ms, high;

	for (high = 0u; high < 2u; high++) {
		for (ms = 0u; ms < 90u; ms++) {
			struct fake *f = board(&k, 0x54u, 0u);
			uint64_t began = f->now_us, ended;
			int rc;

			f->scdc = true;
			CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
			f->leaves_us = f->now_us + ms * 1000u + 1u;
			rc = start(&k, high != 0u ? &k4k60 : &k1080p, &kFast);
			ended = f->now_us;
			CHECK(ended - began < 700000u);
			if (rc != DTV_KMS_OK) {
				CHECK_EQ(rc, DTV_KMS_ENXIO);
				check_dark(f, &k);
			} else {
				CHECK(ended < f->leaves_us); /* it left once all was done */
				CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
				check_dark(f, &k);
			}
			/* Another monitor comes: nothing of the old one is kept. */
			f->leaves_us = 0u;
			f->scdc_config = 0u;
			CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
			CHECK_EQ(f->scdc_config, 0u);
			leave(f);
		}
	}
	/* One that lets its line go for a tenth of a second is kept. */
	{
		struct fake *f = board(&k, 0x54u, 0u);

		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		f->leaves_us = f->now_us + 20000u;
		f->comes_back_us = f->now_us + 120000u;
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
		leave(f);
	}
}

/* ---- The EDID -----------------------------------------------------------------------------------
 */

static void fix_sum(uint8_t *block)
{
	uint32_t i, sum = 0u;

	for (i = 0u; i < 127u; i++) {
		sum += block[i];
	}
	block[127] = (uint8_t)(0u - sum);
}

static void put_edid(struct fake *f, uint32_t blocks)
{
	uint32_t b, i;

	for (b = 0u; b < blocks; b++) {
		uint8_t *block = f->edid + 128u * b;

		for (i = 0u; i < 128u; i++) {
			block[i] = (uint8_t)(17u * i + 91u * b + 3u);
		}
		block[0] = b == 0u ? 0u : (b == 1u ? 0x02u : 0x70u);
		if (b == 0u) {
			memset(block + 1u, 0xff, 6u);
			block[7] = 0u;
			block[126] = (uint8_t)(blocks - 1u);
		} else {
			block[2] = 4u; /* no data block */
		}
		fix_sum(block);
	}
	f->edid_blocks = blocks;
}

static struct fake *edid_board(struct dtv_kms *k, uint32_t blocks)
{
	struct fake *f = board(k, 0x54u, 0u);

	put_edid(f, blocks);
	CHECK_EQ(dtv_kms_init(k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	return f;
}

static void test_edid_of_1_2_4_and_8_blocks(void)
{
	static const uint32_t sizes[4] = {1u, 2u, 4u, 8u};
	struct dtv_kms k;
	uint8_t out[8 * 128 + 1];
	uint32_t i, j;

	for (i = 0u; i < 4u; i++) {
		struct fake *f = edid_board(&k, sizes[i]);

		memset(out, 0xa5, sizeof(out));
		CHECK_EQ(dtv_kms_edid(&k, out, 8u), sizes[i]);
		CHECK(memcmp(out, f->edid, sizes[i] * 128u) == 0);
		for (j = sizes[i] * 128u; j < sizeof(out); j++) {
			CHECK_EQ(out[j], 0xa5u); /* nothing past what was read */
		}
		CHECK_EQ(reg(f, B_DDC, 0x2cu), 0u); /* the bus is let go */
		/* No more than asked. */
		memset(out, 0xa5, sizeof(out));
		CHECK_EQ(dtv_kms_edid(&k, out, 1u), 1);
		CHECK_EQ(out[128], 0xa5u);
		CHECK_EQ(dtv_kms_edid(&k, out, 0u), DTV_KMS_EINVAL);
		CHECK_EQ(dtv_kms_edid(&k, NULL, 1u), DTV_KMS_EINVAL);
		leave(f);
	}
	/* The firmware's bus clock is kept, and 93 kHz put when it set none. */
	{
		struct fake *f = edid_board(&k, 1u);

		CHECK_EQ(dtv_kms_edid(&k, out, 8u), 1);
		CHECK_EQ(reg(f, B_DDC, 0x28u), 0x81u);
		f->p[0].w[B_DDC][0x28 / 4] = 0xf2u; /* 0xb0 is what of it is a clock */
		CHECK_EQ(dtv_kms_edid(&k, out, 8u), 1);
		CHECK_EQ(reg(f, B_DDC, 0x28u), 0xb1u);
		leave(f);
	}
	/* The HDMI Forum's count: one extension said, three there. */
	{
		struct fake *f = edid_board(&k, 4u);

		f->edid[126] = 1u;
		fix_sum(f->edid);
		f->edid[128 + 2] = 7u;
		f->edid[128 + 4] = 0xe2u;
		f->edid[128 + 5] = 0x78u;
		f->edid[128 + 6] = 3u;
		fix_sum(f->edid + 128);
		CHECK_EQ(dtv_kms_edid(&k, out, 8u), 4);
		CHECK(memcmp(out, f->edid, 512u) == 0);
		CHECK_EQ(dtv_kms_edid(&k, out, 3u), 3);
		leave(f);
	}
}

static void test_edid_that_comes_wrong(void)
{
	struct dtv_kms k;
	uint8_t out[4 * 128];
	uint32_t b, bad;

	/* A checksum wrong once or twice is read again; three times, the first block is refused,
	 * and an extension is given as it came, those after it too. */
	for (b = 0u; b < 4u; b++) {
		for (bad = 1u; bad <= 3u; bad++) {
			struct fake *f = edid_board(&k, 4u);
			int n;

			f->bad_sums[b] = bad;
			n = dtv_kms_edid(&k, out, 4u);
			if (bad < 3u) {
				CHECK_EQ(n, 4);
				CHECK(memcmp(out, f->edid, 512u) == 0);
			} else if (b == 0u) {
				CHECK_EQ(n, DTV_KMS_EIO);
				CHECK(strstr(f->log, "no EDID after three tries") != NULL);
			} else {
				CHECK_EQ(n, 4);
				CHECK_EQ(out[128u * b + 127u], f->edid[128u * b + 127u] ^ 0x55u);
			}
			CHECK_EQ(f->bad_sums[b], 0u);
			leave(f);
		}
	}
	/* Bytes that are no EDID. */
	{
		struct fake *f = edid_board(&k, 1u);

		f->edid[3] = 0u;
		fix_sum(f->edid);
		CHECK_EQ(dtv_kms_edid(&k, out, 4u), DTV_KMS_EIO);
		leave(f);
	}
	/* A monitor that does not know segments: the blocks that came. */
	{
		struct fake *f = edid_board(&k, 4u);

		f->segments = false;
		CHECK_EQ(dtv_kms_edid(&k, out, 4u), 2);
		CHECK_EQ(out[256], 0u);
		leave(f);
	}
}

static void test_edid_with_no_answer(void)
{
	struct dtv_kms k;
	uint8_t out[4 * 128];
	struct fake *f = edid_board(&k, 2u);
	uint64_t began = f->now_us;

	/* Not one byte: three tries, and it is known that no monitor is there. */
	f->monitor = false;
	CHECK_EQ(dtv_kms_edid(&k, out, 4u), DTV_KMS_ENXIO);
	CHECK_EQ(f->transfers, 3u);
	CHECK(f->now_us - began < 400000u);
	CHECK_EQ(reg(f, B_DDC, 0x2cu), 0u);
	leave(f);

	/* There, and deaf: twice then good, or for ever. */
	f = edid_board(&k, 2u);
	f->naks = 2u;
	CHECK_EQ(dtv_kms_edid(&k, out, 4u), 2);
	f->naks = 1000u;
	CHECK_EQ(dtv_kms_edid(&k, out, 4u), DTV_KMS_EIO);
	leave(f);

	/* A controller that never ends a transfer: 30 ms each by the clock... */
	f = edid_board(&k, 2u);
	f->bus_stuck = true;
	began = f->now_us;
	CHECK_EQ(dtv_kms_edid(&k, out, 4u), DTV_KMS_EIO);
	CHECK(f->now_us - began < 500000u);
	/* ... and 1500 looks when the clock stands still too. */
	f->frozen_clock = true;
	began = f->now_us;
	CHECK_EQ(dtv_kms_edid(&k, out, 4u), DTV_KMS_EIO);
	CHECK(f->now_us - began < 500000u);
	leave(f);
}

/* ---- Darkness -----------------------------------------------------------------------------------
 */

/* The firmware's boot screen is on our port: left until the start, then dark first. */
static void test_a_port_the_firmware_lit(void)
{
	struct dtv_kms k;
	uint32_t twice, scrambled;

	for (twice = 0u; twice < 2u; twice++) {
		for (scrambled = 0u; scrambled < 2u; scrambled++) {
			struct fake *f = board(&k, 0x54u, 0u);
			uint32_t frames;

			f->scdc = true;
			firmware_lights(f, 0u, 0x420u, 0x3e000000u, 0x00001000u, 0x3bf01e00u);
			f->p[0].w[B_HDMI][0x1e4 / 4] = scrambled;
			f->scdc_config = scrambled * 3u;
			CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
			CHECK(k.foreign && !k.on);
			frames = f->p[0].frames;
			pass(f, 100000u);
			CHECK(f->p[0].frames >= frames + 5u);
			CHECK_EQ(f->nwrites, 0u);
			CHECK(!dtv_kms_arm(&k, 0u));
			CHECK_EQ(dtv_kms_running(&k), DTV_KMS_NONE);
			if (twice != 0u) {
				/* Asked to go dark without a start: it does, once. */
				CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
				CHECK(!k.foreign);
				check_dark(f, &k);
				CHECK_EQ(f->scdc_config, 0u);
			}
			CHECK_EQ(start(&k, &k720p, &kPlain), DTV_KMS_OK);
			CHECK_EQ(f->scdc_config, 0u);
			CHECK_EQ(hvs(f, r_cob(f, 0u)), 0x3bf01e00u); /* its share is ours now */
			check_lit(f, &k, &k720p);
			leave(f);
		}
	}
}

/* The valve or the channel does not say that it stopped: the code says so, the rest is done, and
 * the next stop tries again. */
static void test_a_port_that_does_not_stop(void)
{
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 2u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);
		uint64_t began;

		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
		f->valve_stuck = i == 0u;
		f->runs_on = i == 1u;
		f->tolerate = i == 0u; /* a valve that is stuck is turned off all the same */
		began = f->now_us;
		CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_ETIMEDOUT);
		CHECK(f->now_us - began < 150000u);
		CHECK(strstr(f->log, "its pictures may still be read") != NULL);
		CHECK_EQ(hvs(f, r_ctrl(f, 0u)) & ENB, 0u);
		CHECK_EQ(reg(f, B_PHY, 0x04u), 0u);
		CHECK_EQ(dtv_kms_start(&k, &k720p, &kPlain, kPictures, 1u, 5120u, 1280u, 720u),
			 DTV_KMS_ETIMEDOUT);
		f->valve_stuck = f->runs_on = false;
		f->hvs[r_status(f, 0u) / 4u] = 0u;
		CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
		check_dark(f, &k);
		f->tolerate = false;
		f->violations = 0u;
		CHECK_EQ(start(&k, &k720p, &kPlain), DTV_KMS_OK);
		leave(f);
	}
}

/* A channel that is off, whose status keeps its mode but whose frames stopped, is idle. */
static void test_a_channel_that_keeps_its_mode(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	f->mode_stuck = true;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k720p, &kPlain), DTV_KMS_OK);
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	CHECK(strstr(f->log, "its frames stopped, and its status is 0x") != NULL);
	check_dark(f, &k);
	leave(f);
}

/*
 * The bench as its logs show it (uart_20261220-195637, dtvhvs=1; dtvhdmiaudio=1): the console on
 * HDMI1, and HDMI0, with nothing plugged in, lit all the same by the firmware: 640x480 at 25.2 MHz
 * on a list, 0x000, that is an END word alone.  A monitor is plugged in, and the port taken over.
 */
static void test_the_bench(void)
{
	static const struct dtv_timing *const order[3] = {&k1080p, &k4k30, &k1440p144};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < 3u; i++) {
		struct fake *f = board(&k, 0x54u, 0u);
		struct lit *p = &f->p[0];

		firmware_lights(f, 0u, 0x420u, 0x3e000000u, 0u, 0u);
		f->hvs[0x4000 / 4] = 0x80000000u;
		f->hvs[r_ctrl(f, 0u) / 4u] = 0x827f01dfu;
		f->hvs[r_lptrs(f, 0u) / 4u] = 0u;
		f->hvs[r_dl(f, 0u) / 4u] = 0u;
		p->w[B_PHY][0x2c / 4] = 0x427u;
		p->w[B_RM][0x18 / 4] = 0x96c00000u; /* 54 MHz times 91, over 5 times 39 */
		p->w[B_PV][0x0c / 4] = 0x00300060u;
		p->w[B_PV][0x10 / 4] = 0x00100280u;
		p->w[B_PV][0x14 / 4] = 0x00210002u;
		p->w[B_PV][0x18 / 4] = 0x000a01e0u;
		p->w[B_HDMI][0xe8 / 4] = 0x000cb008u;
		p->w[B_HDMI][0xc4 / 4] = 0u;
		CHECK_EQ(pixel_hz(p), 25200000u);
		f->monitor = false;
		f->scdc = true;
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK(k.foreign);
		CHECK(!dtv_kms_connected(&k));
		pass(f, 1000000u);
		CHECK(p->frames >= 59u);
		CHECK_EQ(f->nwrites, 0u);
		f->monitor = true;
		CHECK_EQ(start(&k, order[i], &kFast), DTV_KMS_OK);
		check_lit(f, &k, order[i]);
		CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
		check_dark(f, &k);
		leave(f);
	}
}

/* The bench again: nothing is plugged in, and the port is lit all the same because the caller says
 * so.  Without its word it is refused, and nothing is written. */
static void test_a_port_with_no_monitor(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	f->monitor = false;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_ENXIO);
	CHECK_EQ(f->nwrites, 0u);
	k.blind = true;
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	check_lit(f, &k, &k1080p);
	CHECK(!dtv_kms_connected(&k));
	CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
	check_dark(f, &k);
	leave(f);
}

/* HD's first register is for both ports: never written, and said when it is not what Pectin puts.
 */
static void test_hds_shared_register_is_left(void)
{
	struct dtv_kms k;
	struct fake *f = board(&k, 0x54u, 0u);

	f->hd[0] = f->hd_before[0] = 0x00000005u;
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
	CHECK(strstr(f->log, "HD's first register is 0x00000005, not 0: left") != NULL);
	leave(f);
}

/* dtv_hvs.c, which drives the console, reads the list memory too: its walks go through our lists,
 * and it finds its own words free, whether our port is lit, dark again, or lit anew. */
static struct fake *g_for_hvs;

static uint32_t h_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	return hvs(g_for_hvs, off);
}

static void h_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	g_for_hvs->hvs[off / 4u] = val;
}

static void h_delay_ms(void *ctx, uint32_t ms)
{
	(void)ctx;
	pass(g_for_hvs, ms * 1000u);
}

static uint32_t h_now_ms(void *ctx)
{
	(void)ctx;
	return (uint32_t)(g_for_hvs->now_us / 1000u);
}

static void h_log(void *ctx, const char *fmt, ...)
{
	(void)ctx;
	(void)fmt;
}

static void test_the_consoles_driver_goes_on(void)
{
	static const struct dtv_hvs_ops ops = {h_rd32, h_wr32, h_delay_ms, h_now_ms, h_log};
	struct dtv_hvs_scaler sc;
	struct dtv_hvs_scale out;
	struct dtv_kms k;
	uint32_t step;
	struct fake *f = board(&k, 0x54u, 0u);

	g_for_hvs = f;
	memset(&sc, 0, sizeof(sc));
	CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
	for (step = 0u; step < 5u; step++) {
		if (step == 3u) {
			CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
		} else {
			CHECK_EQ(dtv_kms_start(&k, step == 1u ? &k720p : &k1080p, &kPlain,
					       kPictures, 3u, 5120u, 1280u, 720u),
				 DTV_KMS_OK);
		}
		CHECK_EQ(dtv_hvs_scale(&out, &sc, &ops, NULL, CONSOLE, 7680u, 1600u, 900u, 100u),
			 DTV_HVS_SCALE_OK);
		CHECK_EQ(sc.channel, 1u);
		CHECK_EQ(dtv_hvs_scale(&out, &sc, &ops, NULL, CONSOLE, 7680u, 0u, 0u, 100u),
			 DTV_HVS_SCALE_OK);
	}
	leave(f);
}

static uint32_t lines_of(const char *text)
{
	uint32_t n = 0u;

	for (; *text != '\0'; text++) {
		n += *text == '\n' ? 1u : 0u;
	}
	return n;
}

static void test_the_report_in_each_state(void)
{
	static const char *const says[5] = {"port 0: off;", "port 0: on;", "port 0: off;",
					    "port 0: the firmware's;", "port 0: not ours;"};
	struct dtv_kms k;
	uint32_t i;

	memset(&k, 0, sizeof(k));
	dtv_kms_report(&k); /* before the init: nothing, and no crash */
	dtv_kms_report(NULL);
	for (i = 0u; i < 5u; i++) {
		struct fake *f = board(&k, i == 2u ? 0x53u : 0x54u, 0u);
		uint32_t writes;

		if (i == 3u) {
			firmware_lights(f, 0u, 0x420u, 0x3e000000u, 0x00001000u, 0x3bf01e00u);
		}
		if (i == 4u) {
			firmware_lights(f, 0u, 0x420u, CONSOLE, 0x00001000u, 0x3bf01e00u);
		}
		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE),
			 i == 4u ? DTV_KMS_EBUSY : DTV_KMS_OK);
		if (i == 1u || i == 2u) {
			CHECK_EQ(start(&k, &k1080p, &kPlain), DTV_KMS_OK);
		}
		if (i == 2u) {
			CHECK_EQ(dtv_kms_stop(&k), DTV_KMS_OK);
		}
		f->log[0] = '\0';
		writes = f->nwrites;
		dtv_kms_report(&k);
		CHECK_EQ(f->nwrites, writes);
		CHECK(strstr(f->log, says[i]) != NULL);
		CHECK(lines_of(f->log) >= 6u && lines_of(f->log) <= 8u);
		CHECK(strstr(f->log, "line buffer 0x") != NULL);
		if (i == 1u) {
			CHECK(strstr(f->log,
				     "line buffer 0x3bf01e00 0x1df00000 0x00000000, channels "
				     "on 110, HVS 0x802000f0") != NULL);
			CHECK(strstr(f->log, "divider 0x00000407 post 0x00000009 words 0x00000000, "
					     "rate 0x98100000") != NULL);
			CHECK(strstr(f->log, "at most 600000000 300000000 910000000") != NULL);
		}
		leave(f);
	}
}

/* The fake itself: each rule, broken on purpose through the ops, is seen. */
static void test_the_fake_sees_each_mistake(void)
{
	static const struct {
		enum dtv_kms_bank bank;
		uint32_t off, val;
	} wrong[] = {
	    {DTV_KMS_HVS, 0x140u, 0u},		      /* the console's channel */
	    {DTV_KMS_HVS, 0x150u, 0x700u},	      /* its LPTRS */
	    {DTV_KMS_HVS, 0x154u, 0x4b000f10u},	      /* its line buffer */
	    {DTV_KMS_HVS, 0x20u, 0x802000f0u},	      /* the HVS's own */
	    {DTV_KMS_HVS, 0x38u, 0xffffffffu},	      /* the priorities */
	    {DTV_KMS_HVS, 0x4000u + 4u * 0x3e6u, 0u}, /* the console's list */
	    {DTV_KMS_HVS, 0x4000u + 4u * 0x6a0u, 0u}, /* a list of dtv_hvs.c */
	    {DTV_KMS_HVS, 0x4000u + 4u * 0x700u, 0u}, /* ours, while it is read */
	    {DTV_KMS_HVS, 0x110u, 0x7c0u},	      /* a list that is not written */
	    {DTV_KMS_HVS, 0x114u, 0x87004b10u},	      /* our line buffer, under our channel */
	    {DTV_KMS_HVS, 0x100u, 0u},		      /* our channel, under the video */
	    {DTV_KMS_HVS, 0x104u, 0u},		      /* bits of CTRL1 without a name */
	    {DTV_KMS_HD, 0x44u, 0x60810000u},	      /* ENABLE cleared */
	    {DTV_KMS_HD, 0x48u, 0xe0810000u},	      /* the other port's video control */
	    {DTV_KMS_HD, 0x00u, 0u},		      /* the one for both */
	    {DTV_KMS_DVP_CLK, 0x04u, 0xa0000004u},    /* the other port's reset */
	    {DTV_KMS_DVP_CLK, 0x08u, 0x50000010u},    /* and its clock */
	    {DTV_KMS_DVP_CLK, 0x04u, 0xa0000002u},    /* our reset, lit */
	    {DTV_KMS_PHY, 0x04u, 0u},		      /* the PHY's power, under the video */
	    {DTV_KMS_PHY, 0x00u, 0u},		      /* its reset before its power */
	    {DTV_KMS_PHY, 0x2cu, 0x403u},	      /* the PLL's divider while it runs */
	    {DTV_KMS_RM, 0x18u, 0x94a00000u},	      /* and its rate */
	    {DTV_KMS_RM, 0x00u, 0u},		      /* a register that nobody writes */
	    {DTV_KMS_PV, 0x00u, 0x177002u},	      /* the valve off before its video */
	    {DTV_KMS_PV, 0x10u, 0u},		      /* a timing under the video */
	    {DTV_KMS_HDMI, 0xecu, 0u},		      /* the same, in the core */
	    {DTV_KMS_HDMI, 0x1e4u, 1u},		      /* scrambled for a monitor without SCDC */
	    {DTV_KMS_PACKET, 0x48u, 0u},	      /* a packet while it is sent */
	    {DTV_KMS_PACKET, 0x00u, 0u},	      /* another packet's place */
	    {DTV_KMS_PV, 0x102u, 0u},		      /* out of the bank */
	};
	struct dtv_kms k;
	uint32_t i;

	for (i = 0u; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		struct fake *f = board(&k, 0x54u, 0u);

		CHECK_EQ(dtv_kms_init(&k, &kOps, f, 0u, CONSOLE), DTV_KMS_OK);
		CHECK_EQ(dtv_kms_start(&k, &k1080p, &kPlain, kPictures, 2u, 7680u, 1920u, 1080u),
			 DTV_KMS_OK);
		CHECK_EQ(f->violations, 0u);
		f->tolerate = true;
		f_wr32(f, wrong[i].bank, wrong[i].off, wrong[i].val);
		CHECK(f->violations != 0u);
		if (f->violations == 0u) {
			printf("  (the mistake %u is not seen)\n", i);
		}
		free(f);
	}
	/* On a dark port: the order of the start, step by step. */
	{
		struct fake *f = board(&k, 0x54u, 0u);

		f->tolerate = true;
#define SEEN(bank, off, val)                                                                       \
	do {                                                                                       \
		f->violations = 0u;                                                                \
		f_wr32(f, bank, off, val);                                                         \
		CHECK(f->violations != 0u);                                                        \
	} while (0)
		SEEN(DTV_KMS_PHY, 0x2cu, 0x407u); /* no clock to the block yet */
		f_wr32(f, DTV_KMS_DVP_CLK, 0x08u, 0x50000000u & ~8u);
		f->clk[2] = 0u;
		f->violations = 0u;
		f_wr32(f, DTV_KMS_DVP_CLK, 0x04u, 0xa0000002u);
		CHECK_EQ(f->violations, 0u);
		SEEN(DTV_KMS_DVP_CLK, 0x04u, 0xa0000000u); /* a reset too short */
		SEEN(DTV_KMS_HDMI, 0xecu, 0x0058c780u);	   /* a timing while the clock goes in */
		f_wr32(f, DTV_KMS_DVP, 0xbcu, 2u);
		SEEN(DTV_KMS_DVP, 0xbcu, 0u);	      /* the clock before the timings */
		SEEN(DTV_KMS_PV, 0x00u, 0x177003u);   /* the valve before its timings */
		SEEN(DTV_KMS_PV, 0x04u, 0x20000003u); /* the video before all the rest */
		f->p[0].w[B_PV][1] = 0u;
		SEEN(DTV_KMS_HD, 0x44u, 0xe0810000u); /* unblanked before the video */
		SEEN(DTV_KMS_HDMI, 0x7cu, 0x41u);     /* centred before the video */
		SEEN(DTV_KMS_HDMI, 0xe8u, 1u);	      /* the HDMI mode before the video */
		SEEN(DTV_KMS_PHY, 0x00u, 0x4fu);      /* the PHY before the PLL */
		SEEN(DTV_KMS_PHY, 0x04u, 0x1cfu);     /* the wires before the rest */
		f_wr32(f, DTV_KMS_PHY, 0x1cu, 0x2036u);
		f_wr32(f, DTV_KMS_PHY, 0x28u, 9u);
		f_wr32(f, DTV_KMS_PHY, 0x2cu, 0x402u);
		f_wr32(f, DTV_KMS_RM, 0x18u, 0x9b800000u);
		f_wr32(f, DTV_KMS_PHY, 0x194u, 1u);
		SEEN(DTV_KMS_PHY, 0x190u, 1u); /* 594 MHz on the clocks of 148.5 */
#undef SEEN
		f->violations = 0u;
		(void)f_clock_set(f, 13u, 120000000u);
		CHECK_EQ(f->violations, 1u); /* lowered */
		(void)f_clock_set(f, 14u, 300000001u);
		CHECK_EQ(f->violations, 2u); /* past its largest */
		for (i = 0u; i < 6u; i++) {
			(void)f_rd32(f, DTV_KMS_HDMI, 0x1c8u);
		}
		CHECK_EQ(f->violations, 3u); /* no delay */
		free(f);
	}
}

int main(void)
{
	test_banks();
	test_init_looks_and_writes_nothing();
	test_init_refuses();
	test_the_console_is_on_our_port();
	test_the_console_moves_to_our_port();
	test_the_pll_words();
	test_start_1080p60();
	test_start_every_signal_on_both_ports_and_chips();
	test_a_dvi_monitor();
	test_start_refuses_what_the_port_or_the_monitor_does_not_take();
	test_start_again_with_another_signal();
	test_three_pictures_in_turn();
	test_a_long_walk();
	test_a_scaled_picture();
	test_the_other_channel_scales();
	test_the_prefetch_memory();
	test_the_line_buffer();
	test_the_line_buffer_given_out_anew();
	test_the_firmwares_lists_are_in_the_way();
	test_the_shared_clocks();
	test_each_step_that_fails();
	test_no_pixel_clock_on_dvi();
	test_scrambling_is_said_again();
	test_the_monitor_leaves_at_any_time();
	test_edid_of_1_2_4_and_8_blocks();
	test_edid_that_comes_wrong();
	test_edid_with_no_answer();
	test_a_port_the_firmware_lit();
	test_a_port_that_does_not_stop();
	test_a_channel_that_keeps_its_mode();
	test_the_bench();
	test_a_port_with_no_monitor();
	test_hds_shared_register_is_left();
	test_the_consoles_driver_goes_on();
	test_the_report_in_each_state();
	test_the_fake_sees_each_mistake();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
