/*
 * One HDMI port of BCM2712 driven by us from the pixels to the wires, in darwin-pi5: the core (see
 * dtv_kms.h).
 *
 * The device logic is that of Pectin 8faf196 (MIT, Copyright (c) 2026 pectin contributors),
 * drivers/display/ of that commit (P/ below), rewritten as plain C.  Project Malum 9e7ee66 (MIT),
 * malum-kext/ (M/ below), drives the same registers with more names in its comments, and was read
 * beside it.  Linux's vc4 driver was not copied.  Where each step comes from:
 *   - the blocks and their addresses: P/bcm2712_resources.hpp, bus_contract.hpp;
 *   - the way to dark, and the first half of the way to light: P/output_engine.hpp;
 *   - what the shared clocks must be: P/clock_demand.hpp, display_session.hpp;
 *   - the channel's registers, its line buffer, the plane: P/hvs_layout.hpp, opaque_plane.hpp;
 *   - the PLL's divider and rate: P/board_clock.hpp, link_synthesis.hpp, hdmi_clock_bcm2712.hpp;
 *   - the PHY's program: P/phy_sequence.hpp;
 *   - the timings in the HDMI core and the valve: P/board_timing.hpp, pixel_pipeline.hpp;
 *   - the second half, video, InfoFrame, FIFO: P/output_completion.hpp, avi_image.hpp;
 *   - scrambling, above 340 MHz: P/sink_handshake.hpp, tmds_link.hpp;
 *   - the port's I2C controller: P/monitor_controller.hpp, ddc_wire.hpp.
 *
 * What is NOT Pectin's: it owns both ports, and this core owns one.  Pectin gives the HVS's line
 * buffer out anew to the three channels, writes the HVS's priority maps and the HD block's first
 * register, and asks for clocks from the rates it knows of its two ports.  Here the other port runs
 * on what the firmware set, so all of that is read and gone around: see cob_pick(),
 * prefetch_pick(), clocks_look() and ungate().
 *
 * What is written of the blocks that the two ports share, and nothing else: in the HVS, the
 * registers of our channel and the words of our lists; in HD, our port's video control; in DVP_CLK,
 * our port's reset bit and our port's gate bit.
 */

#include "dtv_kms.h"

#include "dtv_hvs.h"

#include <stddef.h>

/* clang-format off */
/* ---- The HVS (P/hvs_layout.hpp, board_planes.hpp; dtv_hvs.c) --------------------------------- */
#define HVS_VERSION 0x00u
#define HVS_GLOBAL 0x20u		/* bit 31: the HVS is on */
#define HVS_GLOBAL_ON (1u << 31)
#define HVS_PRIORITY_C0 0xb8u		/* two words, for the whole HVS: only read here */
#define HVS_PRIORITY_D0 0x38u
#define HVS_CTRL0_RESET (1u << 30)
#define HVS_CTRL0_ENB (1u << 31)
#define HVS_CTRL1 0x04u			/* from the channel's CTRL0 */
#define HVS_CTRL1_INTLACE (1u << 0)
#define HVS_CTRL1_BGENB (1u << 8)	/* fill what no plane covers */
#define HVS_STATUS_MODE_SHIFT 13	/* 0 disabled, 1 init, 2 run, 3 end of frame */
#define HVS_STATUS_MODE_MASK 3u
#define HVS_STATUS_FRAME_SHIFT 16
#define HVS_STATUS_FRAME_MASK 0x3fu
#define HVS_LIST_MASK 0xfffu

/* The words of a plane (dtv_hvs.c has the same). */
#define PLANE_END (1u << 31)
#define PLANE_VALID (1u << 30)
#define PLANE_NEXT_SHIFT 24
#define PLANE_NEXT_MASK 0x3fu
#define PLANE_UNITY (1u << 15)
#define PLANE_MODE_SHIFT 5		/* the scaler's mode; 4 and 7 scale the lines alone */
#define PLANE_MODE_MASK 7u
#define PLANE_PTR0 5u			/* unscaled; a scaled plane has one word more before */
#define PLANE_LINES_SCALED 9u		/* a scaled plane's place in the scaler's line memory */
#define PLANE_CONTEXT 0xc0c0c0c0u
#define PLANE_PITCH_MAX 0x1ffffu
#define WALK_PLANES 16u

/*
 * Our lists, past those of dtv_hvs.c, which end at 0x6cf.  A set is three lists and a filter.  Each
 * port has three sets: DL and LPTRS name one each at most, so one set is always free to be written,
 * even while our channel runs or a walk of dtv_hvs.c reads the two others.
 */
#define LISTS 0x700u
#define LISTS_PORT 0x180u
#define LISTS_SETS 3u
#define LISTS_SET 0x80u
#define LISTS_LIST 0x20u		/* a list is 19 words at most (DTV_HVS_SCALED_MAX) */
#define LISTS_FILTER 0x60u		/* 11 words (DTV_HVS_FILTER_WORDS) */

#define PORT_LINES 512u			/* a port's scaler line memory (P/hvs_plane.hpp) */

/* ---- HD, DVP_CLK (P/output_engine.hpp, core_positions.hpp; M/hdmi_kms_bcm2712.cpp) ----------- */
#define HD_DVP_CTL 0x00u
#define HD_VID_CTL 0x44u		/* and 0x48 for port 1 */
#define VID_ENABLE (1u << 31)		/* once set, never cleared: that locks the SoC */
#define VID_UNDERFLOW (1u << 30)
#define VID_FRAME_RESET (1u << 29)
#define VID_V_LOW (1u << 28)
#define VID_H_LOW (1u << 27)
#define VID_CLEAR_RGB (1u << 23)
#define VID_BLANK_PIXELS (1u << 18)
#define VID_BLANK_INSERT (1u << 16)
#define CLK_RESET 0x04u			/* bit 1 + port: the port's blocks are in reset */
#define CLK_GATE 0x08u			/* bit 3 + port: the port's 108 MHz clock is off */

/* ---- The port's own blocks (P/pixel_pipeline.hpp, output_completion.hpp) --------------------- */
#define DVP_CLOCK_STOP 0xbcu
#define DVP_CLOCK_STOP_PIXEL (1u << 1)
#define DVP_VEC_CONFIG 0xf0u
#define DVP_VEC_XBAR 0xf4u

#define HDMI_FIFO 0x7cu
#define FIFO_MASTER (1u << 0)
#define FIFO_RECENTER (1u << 6)
#define FIFO_RECENTER_DONE (1u << 14)
#define FIFO_WRITABLE 0xefffu
#define HDMI_RAM_CONFIG 0xc4u		/* bit 16: the packets are on; bit n: slot n is sent */
#define RAM_ENABLE (1u << 16)
#define HDMI_RAM_STATUS 0xccu
#define HDMI_SCHEDULER 0xe8u
#define SCHED_HDMI (1u << 0)
#define SCHED_HDMI_ACTIVE (1u << 1)
#define SCHED_IGNORE_VSYNC (1u << 5)
#define SCHED_MANUAL (1u << 15)
#define HDMI_HORZA 0xecu
#define HDMI_HORZB 0xf0u
#define HDMI_VERTA0 0xf4u
#define HDMI_VERTB0 0xf8u
#define HDMI_VERTA1 0x100u
#define HDMI_VERTB1 0x104u
#define HDMI_MISC 0x114u		/* bits 3:0: pixel repetition, less one */
#define HDMI_DEEP_COLOR 0x18cu
#define HDMI_GCP_CONFIG 0x194u
#define HDMI_GCP_WORD1 0x198u
#define HDMI_HOTPLUG 0x1c8u		/* bit 0: a monitor (drivers/audio/hdmi_audio_*.cpp:148) */
#define HDMI_SCRAMBLER 0x1e4u

#define AVI_SLOT 2u			/* of the packet RAM, 9 words a slot */
#define AVI_WORDS 9u

#define PHY_RESET 0x00u
#define PHY_POWER 0x04u
#define PHY_LANE0 0x08u			/* lanes 0, 1, 2, then the clock's */
#define PHY_LANE_CLOCK 0x14u
#define PHY_REFERENCE 0x1cu
#define PHY_POST 0x28u
#define PHY_DIVIDER 0x2cu
#define PHY_CONFIG 0x44u
#define PHY_WORD_SELECT 0x54u
#define PHY_TUNING 0x60u
#define PHY_PLL_RESET 0x190u
#define PHY_PLL_POWER 0x194u
#define RM_OFFSET 0x18u

#define PV_CONTROL 0x00u
#define PV_EN (1u << 0)
#define PV_FIFO_CLEAR (1u << 1)
#define PV_VCONTROL 0x04u
#define PV_VIDEN (1u << 0)
#define PV_VSYNC_EVEN 0x08u
#define PV_HORZA 0x0cu
#define PV_HORZB 0x10u
#define PV_VERTA 0x14u
#define PV_VERTB 0x18u
#define PV_MUX 0x34u
#define PV_PIPE_INIT 0x94u

/* ---- The I2C controller (P/monitor_controller.hpp; M/hdmi_ddc.cpp has the names) ------------- */
#define DDC_ADDRESS 0x00u
#define DDC_TRANSMIT 0x04u
#define DDC_LENGTH 0x24u
#define DDC_CONTROL 0x28u
#define DDC_CONTROL_READ (1u << 0)
#define DDC_CONTROL_93K (1u << 7)	/* without it the clock bits are not to be believed */
#define DDC_CONTROL_CLOCK 0xb0u
#define DDC_COMMAND 0x2cu
#define DDC_START (1u << 0)
#define DDC_DONE (1u << 1)
#define DDC_NO_ACK (1u << 2)
#define DDC_NO_STOP (1u << 4)
#define DDC_RESTART (1u << 6)
#define DDC_RECEIVE 0x30u
#define DDC_FORMAT 0x50u
#define DDC_FORMAT_4_BYTES 0x40u
#define DDC_CHUNK 32u			/* what one read takes */
#define DDC_EDID 0xa0u			/* the addresses with their direction bit clear */
#define DDC_SEGMENT 0x60u
#define DDC_SCDC 0xa8u
#define SCDC_CONFIG 0x20u		/* bit 0: scrambling, bit 1: a clock of 1/40 */
#define SCDC_SCRAMBLED 0x03u

/* ---- The firmware's clocks ------------------------------------------------------------------- */
#define CLOCK_M2MC 13u			/* the HDMI state machine's, for both ports */
#define CLOCK_BVB 14u			/* the pixels' way to HDMI, for both ports */
#define CLOCK_DISP 16u			/* the HVS's */
/* clang-format on */

/* ---- The registers, through the ops ---------------------------------------------------------- */

static uint32_t rd(const struct dtv_kms *k, enum dtv_kms_bank bank, uint32_t off)
{
	return k->ops->rd32(k->ctx, bank, off);
}

static void wr(const struct dtv_kms *k, enum dtv_kms_bank bank, uint32_t off, uint32_t val)
{
	k->ops->wr32(k->ctx, bank, off, val);
}

static void edit(const struct dtv_kms *k, enum dtv_kms_bank bank, uint32_t off, uint32_t clear,
		 uint32_t set)
{
	wr(k, bank, off, (rd(k, bank, off) & ~clear) | set);
}

static void sleep_ms(const struct dtv_kms *k, uint32_t ms)
{
	k->ops->delay_us(k->ctx, ms * 1000u);
}

/* The bits of `mask` read as `want` within ms, looked at once a millisecond. */
static bool wait_for(const struct dtv_kms *k, enum dtv_kms_bank bank, uint32_t off, uint32_t mask,
		     uint32_t want, uint32_t ms)
{
	uint32_t left;

	for (left = ms;; left--) {
		if ((rd(k, bank, off) & mask) == want) {
			return true;
		}
		if (left == 0u) {
			return false;
		}
		sleep_ms(k, 1u);
	}
}

bool dtv_kms_bank_at(enum dtv_kms_bank bank, uint32_t port, uint64_t *phys, uint32_t *bytes)
{
	/* P/bcm2712_resources.hpp, and P/bus_contract.hpp for the I2C controllers: 0x58 bytes. */
	static const struct {
		uint64_t phys;
		uint32_t step; /* from port 0's to port 1's; 0: the block is shared */
		uint32_t bytes;
	} at[DTV_KMS_BANKS] = {
	    [DTV_KMS_HVS] = {0x107c580000u, 0u, 0x1a000u},
	    [DTV_KMS_HD] = {0x107c720000u, 0u, 0x100u},
	    [DTV_KMS_DVP_CLK] = {0x107c700000u, 0u, 0x10u},
	    [DTV_KMS_HDMI] = {0x107c701400u, 0x5000u, 0x300u},
	    [DTV_KMS_DVP] = {0x107c701000u, 0x5000u, 0x200u},
	    [DTV_KMS_PHY] = {0x107c701d00u, 0x5000u, 0x300u},
	    [DTV_KMS_RM] = {0x107c702000u, 0x5000u, 0x80u},
	    [DTV_KMS_PACKET] = {0x107c703800u, 0x5000u, 0x200u},
	    [DTV_KMS_CSC] = {0x107c700100u, 0x80u, 0x80u},
	    [DTV_KMS_PV] = {0x107c410000u, 0x1000u, 0x100u},
	    [DTV_KMS_DDC] = {0x107d508200u, 0x80u, 0x58u},
	};

	if ((uint32_t)bank >= DTV_KMS_BANKS || port > 1u || phys == NULL || bytes == NULL) {
		return false;
	}
	*phys = at[bank].phys + port * at[bank].step;
	*bytes = at[bank].bytes;
	return true;
}

/* ---- The HVS: its channels, and the lists that they run -------------------------------------- */

static uint32_t ctrl_of(const struct dtv_kms *k, uint32_t channel)
{
	return k->layout == DTV_HVS_ID_D0 ? 0x100u + channel * 0x40u : 0x30u + channel * 0x20u;
}

static uint32_t lptrs_of(const struct dtv_kms *k, uint32_t channel)
{
	return ctrl_of(k, channel) + (k->layout == DTV_HVS_ID_D0 ? 0x10u : 0x0cu);
}

/* After LPTRS come the share of the line buffer, the status, and the list run now. */
static uint32_t cob_of(const struct dtv_kms *k, uint32_t channel)
{
	return lptrs_of(k, channel) + 0x04u;
}

static uint32_t status_of(const struct dtv_kms *k, uint32_t channel)
{
	return lptrs_of(k, channel) + 0x08u;
}

static uint32_t dl_of(const struct dtv_kms *k, uint32_t channel)
{
	return lptrs_of(k, channel) + 0x0cu;
}

static uint32_t word_of(uint32_t index)
{
	return DTV_HVS_DLIST + index * 4u;
}

/* A word of a list that is not ours: one that says it goes on past the list memory reads as 0. */
static uint32_t list_word(const struct dtv_kms *k, uint32_t index)
{
	return index < DTV_HVS_DLIST_WORDS ? rd(k, DTV_KMS_HVS, word_of(index)) : 0u;
}

static bool channel_on(const struct dtv_kms *k, uint32_t channel)
{
	return (rd(k, DTV_KMS_HVS, ctrl_of(k, channel)) & HVS_CTRL0_ENB) != 0u;
}

static uint32_t mode_mask(void)
{
	return HVS_STATUS_MODE_MASK << HVS_STATUS_MODE_SHIFT;
}

/* The two lists of a channel: the one it runs, and the one armed for its next frame. */
static uint32_t head_of(const struct dtv_kms *k, uint32_t channel, uint32_t which)
{
	return rd(k, DTV_KMS_HVS, which == 0u ? dl_of(k, channel) : lptrs_of(k, channel)) &
	       HVS_LIST_MASK;
}

/* A list as it stands in the list memory: where each plane begins, and the word that ends it. */
struct walk {
	uint32_t planes;
	uint32_t at[WALK_PLANES];
	uint32_t control[WALK_PLANES];
	uint32_t end;
};

/* As dtv_hvs.c walks one (walk_list).  False when it does not end within the list memory. */
static bool walk_list(const struct dtv_kms *k, uint32_t start, struct walk *w)
{
	uint32_t word = start;

	w->planes = 0u;
	for (;;) {
		uint32_t control = rd(k, DTV_KMS_HVS, word_of(word));
		uint32_t words = (control >> PLANE_NEXT_SHIFT) & PLANE_NEXT_MASK;

		if ((control & PLANE_END) != 0u || (control & PLANE_VALID) == 0u) {
			w->end = word;
			return true;
		}
		if (words == 0u || word + words >= DTV_HVS_DLIST_WORDS ||
		    w->planes == WALK_PLANES) {
			return false;
		}
		w->at[w->planes] = word;
		w->control[w->planes] = control;
		w->planes++;
		word += words;
	}
}

static uint32_t set_of(const struct dtv_kms *k, uint32_t set)
{
	return LISTS + k->port * LISTS_PORT + set * LISTS_SET;
}

static uint32_t list_of(const struct dtv_kms *k, uint32_t set, uint32_t i)
{
	return set_of(k, set) + i * LISTS_LIST;
}

/* ---- What is on the port before us ----------------------------------------------------------- */

/*
 * Whether a list of our channel shows the frame at k->console, or is one of those that dtv_hvs.c
 * writes for the console (0x600 to 0x6cf).  DTV_KMS_OK when none does.
 */
static int console_here(const struct dtv_kms *k)
{
	struct walk w;
	uint32_t h, i;

	if (!channel_on(k, k->port)) {
		return DTV_KMS_OK;
	}
	for (h = 0u; h < 2u; h++) {
		uint32_t head = head_of(k, k->port, h);

		if (head >= 0x600u && head < LISTS) {
			return DTV_KMS_EBUSY;
		}
		if (!walk_list(k, head, &w)) {
			return DTV_KMS_ENOTSUP;
		}
		for (i = 0u; i < w.planes; i++) {
			uint32_t at = w.at[i] + PLANE_PTR0 + ((w.control[i] & PLANE_UNITY) == 0u);
			uint64_t address =
			    ((uint64_t)(list_word(k, at) & 0xffu) << 32) | list_word(k, at + 1u);

			if (address == k->console) {
				return DTV_KMS_EBUSY;
			}
		}
	}
	return DTV_KMS_OK;
}

int dtv_kms_init(struct dtv_kms *k, const struct dtv_kms_ops *ops, void *ctx, uint32_t port,
		 uint64_t console)
{
	uint32_t version;
	int rc;

	if (k == NULL || ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    ops->barrier == NULL || ops->delay_us == NULL || ops->now_us == NULL ||
	    ops->clock_get == NULL || ops->clock_max == NULL || ops->clock_set == NULL ||
	    ops->log == NULL || port > 1u || console == 0u) {
		return DTV_KMS_EINVAL;
	}
	k->ops = ops;
	k->ctx = ctx;
	k->port = port;
	k->console = console;
	k->layout = 0u;
	k->ready = false;
	k->on = false;
	k->foreign = false;
	version = rd(k, DTV_KMS_HVS, HVS_VERSION);
	if ((version & 0xffu) != DTV_HVS_ID_C0 && (version & 0xffu) != DTV_HVS_ID_D0) {
		ops->log(ctx,
			 "dtvkms: port %u: refused: the HVS (version 0x%08x) is neither C0 "
			 "nor D0\n",
			 port, version);
		return DTV_KMS_ENOTSUP;
	}
	k->layout = version & 0xffu;
	if ((rd(k, DTV_KMS_HVS, HVS_GLOBAL) & HVS_GLOBAL_ON) == 0u) {
		/* Pectin turns it on.  Here the firmware shows the console through it: it is on. */
		ops->log(ctx, "dtvkms: port %u: refused: the HVS is off (0x%08x)\n", port,
			 rd(k, DTV_KMS_HVS, HVS_GLOBAL));
		return DTV_KMS_ENOTSUP;
	}
	rc = console_here(k);
	if (rc != DTV_KMS_OK) {
		ops->log(ctx, "dtvkms: port %u: refused: %s (lists 0x%03x, 0x%03x)\n", port,
			 rc == DTV_KMS_EBUSY ? "it shows the console"
					     : "a list of its channel does not end",
			 head_of(k, port, 0u), head_of(k, port, 1u));
		return rc;
	}
	k->foreign = channel_on(k, port) || ((rd(k, DTV_KMS_PV, PV_CONTROL) & PV_EN) != 0u &&
					     (rd(k, DTV_KMS_PV, PV_VCONTROL) & PV_VIDEN) != 0u);
	/* A firmware that scrambles its signal told the monitor so: it is to be told the end too.
	 */
	k->scdc_on = k->foreign && (rd(k, DTV_KMS_HDMI, HDMI_SCRAMBLER) & 1u) != 0u;
	k->ready = true;
	return DTV_KMS_OK;
}

bool dtv_kms_connected(const struct dtv_kms *k)
{
	uint32_t word;

	if (k == NULL || k->ops == NULL) {
		return false;
	}
	word = rd(k, DTV_KMS_HDMI, HDMI_HOTPLUG);
	return word != 0xffffffffu && (word & 1u) != 0u;
}

/* ---- The I2C to the monitor (P/monitor_controller.hpp, detail::transact) --------------------- */

/* One transfer of `count` bytes, and what the bus does after it.  At most 30 ms by the clock, and
 * 1500 looks if the clock stands still. */
static bool ddc_phase(const struct dtv_kms *k, uint32_t clock, uint32_t address, uint32_t payload,
		      uint32_t count, uint32_t after)
{
	uint32_t direction = address & DDC_CONTROL_READ;
	uint64_t began;
	uint32_t left, status;

	wr(k, DTV_KMS_DDC, DDC_ADDRESS, address);
	if (direction == 0u) {
		wr(k, DTV_KMS_DDC, DDC_TRANSMIT, payload);
	}
	wr(k, DTV_KMS_DDC, DDC_LENGTH, count);
	wr(k, DTV_KMS_DDC, DDC_CONTROL, clock | direction);
	wr(k, DTV_KMS_DDC, DDC_COMMAND, DDC_START | after);
	began = k->ops->now_us(k->ctx);
	for (left = 1500u; left != 0u && k->ops->now_us(k->ctx) - began < 30000u; left--) {
		status = rd(k, DTV_KMS_DDC, DDC_COMMAND);
		if ((status & DDC_DONE) != 0u) {
			return (status & DDC_NO_ACK) == 0u;
		}
		k->ops->delay_us(k->ctx, 20u);
	}
	return false;
}

/* The bus idle and set for words of four bytes.  Returns its clock: the firmware's, or 93 kHz. */
static uint32_t ddc_open(const struct dtv_kms *k)
{
	uint32_t control = rd(k, DTV_KMS_DDC, DDC_CONTROL);

	wr(k, DTV_KMS_DDC, DDC_COMMAND, 0u);
	wr(k, DTV_KMS_DDC, DDC_FORMAT, DDC_FORMAT_4_BYTES);
	return (control & DDC_CONTROL_93K) != 0u ? control & DDC_CONTROL_CLOCK : DDC_CONTROL_93K;
}

/* 32 bytes of the EDID, from `offset` in the whole of it.  The bus is idle after, come what may. */
static bool ddc_read(const struct dtv_kms *k, uint32_t offset, uint8_t *out)
{
	uint32_t clock = ddc_open(k);
	uint32_t segment = offset / 256u;
	/* A monitor goes back to segment 0 at each STOP, and RESTART alone still lets one out. */
	uint32_t hold = segment != 0u ? DDC_RESTART | DDC_NO_STOP : DDC_RESTART;
	uint32_t i;
	bool ok = true;

	if (segment != 0u) {
		ok = ddc_phase(k, clock, DDC_SEGMENT, segment, 1u, hold);
		wr(k, DTV_KMS_DDC, DDC_COMMAND, ok ? hold : 0u);
	}
	if (ok) {
		ok = ddc_phase(k, clock, DDC_EDID, offset % 256u, 1u, hold);
	}
	if (ok) {
		wr(k, DTV_KMS_DDC, DDC_COMMAND, hold);
		ok = ddc_phase(k, clock, DDC_EDID | DDC_CONTROL_READ, 0u, DDC_CHUNK, 0u);
	}
	for (i = 0u; ok && i < DDC_CHUNK; i++) {
		uint32_t word = rd(k, DTV_KMS_DDC, DDC_RECEIVE + (i & ~3u));

		out[i] = (uint8_t)(word >> (8u * (i & 3u)));
	}
	wr(k, DTV_KMS_DDC, DDC_COMMAND, 0u);
	return ok;
}

/* The monitor's SCDC register that scrambles.  `tries` writes at most, each pause longer than the
 * one before (P/sink_handshake.hpp, transfer).  True when the monitor answered one. */
static bool scdc_write(const struct dtv_kms *k, uint32_t value, uint32_t tries, uint32_t pause_ms)
{
	uint32_t n;

	for (n = 1u;; n++) {
		uint32_t clock = ddc_open(k);
		bool ok = ddc_phase(k, clock, DDC_SCDC, SCDC_CONFIG | (value << 8), 2u, 0u);

		wr(k, DTV_KMS_DDC, DDC_COMMAND, 0u);
		if (ok || n == tries) {
			return ok;
		}
		sleep_ms(k, n * pause_ms);
	}
}

static bool edid_block(const struct dtv_kms *k, uint32_t block, uint8_t *out)
{
	uint32_t i;

	for (i = 0u; i < 128u; i += DDC_CHUNK) {
		if (!ddc_read(k, block * 128u + i, out + i)) {
			return false;
		}
	}
	return true;
}

static bool edid_sum(const uint8_t *block)
{
	uint32_t i, sum = 0u;

	for (i = 0u; i < 128u; i++) {
		sum += block[i];
	}
	return (sum & 0xffu) == 0u;
}

static bool edid_header(const uint8_t *block)
{
	uint32_t i;

	for (i = 0u; i < 8u; i++) {
		if (block[i] != (i == 0u || i == 7u ? 0x00u : 0xffu)) {
			return false;
		}
	}
	return true;
}

int dtv_kms_edid(struct dtv_kms *k, uint8_t *out, uint32_t max)
{
	uint32_t n = 0u;
	uint32_t total = 1u;
	uint32_t tries, i;

	if (k == NULL || k->ops == NULL || out == NULL || max == 0u) {
		return DTV_KMS_EINVAL;
	}
	if (!k->ready) {
		return DTV_KMS_ENOTSUP; /* the console's port: its bus is not ours */
	}
	while (n < total && n < max) {
		uint8_t *block = out + n * 128u;
		bool came = false, good = false;

		for (tries = 0u; tries < 3u && !good; tries++) {
			if (tries != 0u) {
				/* A monitor that wakes up needs the longer one (M/hdmi_ddc.cpp). */
				sleep_ms(k, n == 0u ? 150u : 10u);
			}
			if (edid_block(k, n, block)) {
				/* Type 0 past the first block: that block again, from a monitor
				 * that does not know segments (P/../platform/, M/hdmi_ddc.cpp). */
				came = n == 0u ? edid_header(block) : block[0] != 0u;
				good = came && edid_sum(block);
			}
		}
		if (!came || (n == 0u && !good)) {
			for (i = 0u; i < 128u; i++) {
				block[i] = 0u;
			}
			break;
		}
		/* An extension whose checksum stays wrong is given as it is: dtv_timings_read()
		 * skips it, and reads those after it. */
		n++;
		if (n == 1u) {
			total = 1u + block[126];
		} else if (n == 2u && good && block[0] == 0x02u && block[2] >= 7u &&
			   (block[4] >> 5) == 7u && (block[4] & 31u) >= 2u && block[5] == 0x78u &&
			   block[6] != 0u) {
			/* The HDMI Forum's count of extensions, which the first block gives as one
			 * for old readers (P/edid_extension.hpp, block_count). */
			total = 1u + block[6];
		}
	}
	if (n == 0u) {
		k->ops->log(k->ctx, "dtvkms: port %u: no EDID after three tries (hot plug %u)\n",
			    k->port, dtv_kms_connected(k) ? 1u : 0u);
		return dtv_kms_connected(k) ? DTV_KMS_EIO : DTV_KMS_ENXIO;
	}
	return (int)n;
}

/* ---- What a signal needs, before anything is written ----------------------------------------- */

/* The clocks of the firmware that we look at, in the order they are raised. */
static const uint32_t kClocks[3] = {CLOCK_M2MC, CLOCK_BVB, CLOCK_DISP};

struct plan {
	const struct dtv_timing *t;
	bool hdmi;
	bool high;	   /* above 340 MHz: scrambled, and the clock lane four times slower */
	uint32_t divider;  /* the PLL's */
	uint32_t rate;	   /* the rate manager's multiplier of 54 MHz, 9.22 */
	uint32_t clock[3]; /* what kClocks must be raised to, or 0 */
	uint32_t cob;	   /* our channel's share of the line buffer, as its register has it */
	bool split;	   /* ... and the two others' too (allow_cob_split) */
	uint32_t set;	   /* the set of lists to write */
	uint32_t base[8];  /* the plane unscaled, without its address */
	const uint64_t *address;
	uint32_t count;
	uint32_t src_w, src_h;
	struct dtv_hvs_place place;
};

static int refuse(const struct dtv_kms *k, int rc, const char *why)
{
	k->ops->log(k->ctx, "dtvkms: port %u: refused: %s\n", k->port, why);
	return rc;
}

/*
 * The PLL (P/board_clock.hpp, link_synthesis.hpp, clock_selection.hpp).  It multiplies 54 MHz by
 * the rate manager's number, 9 bits and 22 of fraction; the result, 4 to 6 GHz, is five times the
 * divider times the pixel clock.  Of the dividers that keep it there, the middle one; 6 GHz itself
 * is taken for 600 MHz alone, that no other divider gives.
 */
static void pll(uint32_t clock, uint32_t *divider, uint32_t *rate)
{
	uint64_t step = (uint64_t)clock * 5u;
	uint64_t first = (4000000000u + step - 1u) / step;
	uint64_t last = (6000000000u - 1u) / step;

	if (last < first) {
		last = first;
	}
	first += (last - first) / 2u;
	*divider = (uint32_t)first;
	*rate = (uint32_t)(((step * first) << 22) / 54000000u);
}

/* The signal and the pictures: arithmetic alone (P/raster_request.hpp, fits; board_timing.hpp,
 * fits_vertical; the widths of the fields; P/receiver_gate.hpp, permits). */
static int plan_signal(const struct dtv_kms *k, struct plan *p, const struct dtv_timing *t,
		       const struct dtv_timings_sink *sink, const uint64_t *address, uint32_t count,
		       uint32_t pitch, uint32_t picture_w, uint32_t picture_h)
{
	uint32_t i;

	if (t == NULL || sink == NULL || address == NULL) {
		return refuse(k, DTV_KMS_EINVAL, "no timing, no sink or no address");
	}
	if (t->width < DTV_TIMING_WIDTH_MIN || t->width > DTV_TIMING_WIDTH_MAX ||
	    t->height < DTV_TIMING_HEIGHT_MIN || t->height > DTV_TIMING_HEIGHT_MAX ||
	    t->clock < DTV_TIMING_CLOCK_MIN || t->clock > DTV_TIMING_CLOCK_MAX) {
		return refuse(k, DTV_KMS_EINVAL, "the signal is out of the port's bounds");
	}
	if (t->h_front > 0x1fffu || t->h_sync == 0u || t->h_sync > 0x7ffu || t->h_back == 0u ||
	    t->h_back > 0x7ffu || t->v_sync == 0u || t->v_sync > 31u || t->v_back == 0u ||
	    t->v_back > 511u) {
		return refuse(k, DTV_KMS_EINVAL, "the signal's blanking does not fit the port");
	}
	p->t = t;
	p->hdmi = sink->hdmi;
	p->high = t->clock > DTV_TIMING_TMDS_PLAIN;
	if ((p->high && !(sink->hdmi && sink->scdc)) ||
	    (sink->tmds_max != 0u && t->clock > sink->tmds_max)) {
		return refuse(k, DTV_KMS_EINVAL, "the monitor does not take this pixel clock");
	}
	if (count == 0u || count > DTV_KMS_BUFFERS || picture_w == 0u || picture_h == 0u ||
	    picture_w > t->width || picture_h > t->height || pitch < picture_w * 4u ||
	    pitch > PLANE_PITCH_MAX || (pitch & 3u) != 0u) {
		return refuse(k, DTV_KMS_EINVAL, "the pictures do not fit the signal");
	}
	for (i = 0u; i < count; i++) {
		if (address[i] == 0u || (address[i] & 3u) != 0u || address[i] >> 40 != 0u ||
		    (address[i] + (uint64_t)pitch * picture_h - 1u) >> 40 != 0u) {
			return refuse(k, DTV_KMS_EINVAL, "a picture's address is not one");
		}
	}
	p->address = address;
	p->count = count;
	p->src_w = picture_w;
	p->src_h = picture_h;
	if (!dtv_hvs_place(&p->place, picture_w, picture_h, t->width, t->height)) {
		return refuse(k, DTV_KMS_EINVAL, "the picture cannot be placed");
	}
	pll(t->clock, &p->divider, &p->rate);

	/* The plane (P/opaque_plane.hpp, board_planes.hpp): 32 bits a pixel, opaque.  D0 has the
	 * alpha's mode in word 0, C0 in word 2.  Its NEXT is dtv_hvs_build_scaled_rect's to set. */
	p->base[0] = k->layout == DTV_HVS_ID_D0 ? 0x400cc007u : 0x4000c007u;
	p->base[1] = 0u;
	p->base[2] = k->layout == DTV_HVS_ID_D0 ? 0x0000fff0u : 0x4000fff0u;
	p->base[3] = ((picture_h - 1u) << 16) | (picture_w - 1u);
	p->base[4] = PLANE_CONTEXT;
	p->base[5] = 0u;
	p->base[6] = 0u;
	p->base[7] = pitch;
	return DTV_KMS_OK;
}

/*
 * Our channel's share of the HVS's line buffer (COB), where the lines wait for the pixel valve.
 *
 * The register is first and last place, 16 bits each, in pixels: a line of the signal takes as many
 * as it is wide.  Pectin and Malum give 4 lines of 3840 to each of the two outputs, 3856 to 19200
 * and 19216 to 34560, 16 places left between two shares, and run signals of 4096 on the same
 * (P/hvs_layout.hpp; M/hdmi_kms_calc.hpp: "4 lines").  So: 4 lines of ours, less the 16, and never
 * more than theirs.  They show that the buffer reaches 34560; past it, only what a running
 * channel's share shows is known to exist.
 *
 * A share that the firmware left to our channel is kept when it is large enough.  Else a range that
 * no channel has; else one that only a channel that is off has.  A running channel's is never
 * touched.  Pectin and Malum do not show that it can be: they write the three shares once a boot,
 * at their first signal, with that signal's own port stopped and no thought for the other one.
 */
#define COB_LINES 4u
#define COB_SHARE_MAX 15344u
#define COB_KNOWN 34560u
#define COB_GAP 16u

static uint32_t cob_first(uint32_t cob)
{
	return cob & 0xffffu;
}

static uint32_t cob_last(uint32_t cob)
{
	return cob >> 16;
}

/* Whether [first, last] is clear of the shares of the other channels; of the running ones alone
 * when `running`. */
static bool cob_clear(const struct dtv_kms *k, const uint32_t cob[3], const bool on[3],
		      uint32_t first, uint32_t last, uint32_t gap, bool running)
{
	uint32_t c;

	for (c = 0u; c < 3u; c++) {
		if (c == k->port || (running && !on[c]) || cob_last(cob[c]) <= cob_first(cob[c])) {
			continue;
		}
		if (last + gap > cob_first(cob[c]) && cob_last(cob[c]) + gap > first) {
			return false;
		}
	}
	return true;
}

static int cob_pick(const struct dtv_kms *k, struct plan *p)
{
	uint32_t width = (p->t->width + 15u) & ~15u;
	uint32_t need = width * COB_LINES - COB_GAP;
	uint32_t limit = COB_KNOWN;
	uint32_t cob[3];
	bool on[3];
	uint32_t c, pass;

	if (need > COB_SHARE_MAX) {
		need = COB_SHARE_MAX;
	}
	for (c = 0u; c < 3u; c++) {
		cob[c] = rd(k, DTV_KMS_HVS, cob_of(k, c));
		on[c] = channel_on(k, c);
		if (c != k->port && on[c] && cob_last(cob[c]) <= cob_first(cob[c])) {
			k->ops->log(k->ctx,
				    "dtvkms: port %u: refused: channel %u runs on a line buffer "
				    "share that is not understood (0x%08x)\n",
				    k->port, c, cob[c]);
			return DTV_KMS_ENOTSUP;
		}
		if (on[c] && cob_last(cob[c]) > limit) {
			limit = cob_last(cob[c]);
		}
	}
	p->split = false;
	c = k->port;
	if (cob_last(cob[c]) >= cob_first(cob[c]) + need &&
	    cob_clear(k, cob, on, cob_first(cob[c]), cob_last(cob[c]), 0u, false)) {
		p->cob = cob[c];
		return DTV_KMS_OK;
	}
	for (pass = 0u; pass < 2u; pass++) {
		/* From the start of the buffer, then after each share there is. */
		for (c = 0u; c <= 3u; c++) {
			uint32_t first = c == 3u ? 0u : ((cob_last(cob[c]) + 15u) & ~15u) + COB_GAP;

			if ((c != k->port || c == 3u) && first + need <= limit &&
			    cob_clear(k, cob, on, first, first + need, COB_GAP, pass == 1u)) {
				p->cob = ((first + need) << 16) | first;
				return DTV_KMS_OK;
			}
		}
	}
	if (k->allow_cob_split) {
		p->split = true;
		p->cob = k->port == 0u ? 0x87004b10u : 0x4b000f10u;
		return DTV_KMS_OK;
	}
	k->ops->log(k->ctx,
		    "dtvkms: port %u: refused: no room in the HVS's line buffer for %u of %u: the "
		    "shares are 0x%08x 0x%08x 0x%08x, the channels on %u%u%u\n",
		    k->port, need, limit, cob[0], cob[1], cob[2], on[0], on[1], on[2]);
	return DTV_KMS_ENOTSUP;
}

/*
 * What a plane needs of the memories that all planes share, in its word 5: 1024 units where the
 * pixels are fetched ahead, from the unit in bits 28:16 on, under a number in bits 14:10.  Pectin
 * gives 256 units to a plane, and the numbers 1 and 2 to its two pictures (P/opaque_plane.hpp,
 * prefetch).  The firmware's console plane on our board starts at 409 under number 8 (its word 5 is
 * 0x01992000: docs/facts.md): so ours are chosen clear of what the other channels' lists name, each
 * counted as Pectin's 256 units.
 *
 * A picture that is scaled takes 512 units of the scaler's line memory too, of which each port has
 * its half (P/hvs_plane.hpp, port_lines; dtv_hvs.c does the same for the console).
 */
#define PREFETCH_SHARE 256u /* of 1024: four of them */

static int prefetch_pick(const struct dtv_kms *k, struct plan *p, bool scaled)
{
	uint32_t taken = 0u, handles = 1u; /* bit n: quarter n, number n; 0 is no number */
	uint32_t lines = k->port * PORT_LINES;
	uint32_t channel, h, i, quarter, handle;
	struct walk w;

	for (channel = 0u; channel < 3u; channel++) {
		if (channel == k->port || !channel_on(k, channel)) {
			continue;
		}
		for (h = 0u; h < 2u; h++) {
			if (!walk_list(k, head_of(k, channel, h), &w)) {
				return refuse(k, DTV_KMS_ENOTSUP,
					      "a list of the other channel does not end");
			}
			for (i = 0u; i < w.planes; i++) {
				bool unity = (w.control[i] & PLANE_UNITY) != 0u;
				uint32_t mode =
				    (w.control[i] >> PLANE_MODE_SHIFT) & PLANE_MODE_MASK;
				uint32_t ptr0 = list_word(k, w.at[i] + PLANE_PTR0 + !unity);
				uint32_t used = list_word(k, w.at[i] + PLANE_LINES_SCALED);
				uint32_t unit = (ptr0 >> 16) & 0x1fffu;

				handles |= 1u << ((ptr0 >> 10) & 31u);
				for (quarter = 0u; quarter < 4u; quarter++) {
					if (unit < (quarter + 1u) * PREFETCH_SHARE &&
					    unit + PREFETCH_SHARE > quarter * PREFETCH_SHARE) {
						taken |= 1u << quarter;
					}
				}
				if (scaled && !unity && mode != 4u && mode != 7u &&
				    used < lines + PORT_LINES && used + PORT_LINES > lines) {
					return refuse(k, DTV_KMS_ENOTSUP,
						      "the other channel scales in our half of the "
						      "scaler's line memory");
				}
			}
		}
	}
	/* Pectin's own place first. */
	for (i = 0u; i < 4u; i++) {
		quarter = (k->port + i) % 4u;
		if ((taken & (1u << quarter)) == 0u) {
			break;
		}
	}
	for (h = 0u; h < 31u; h++) {
		handle = 1u + (k->port + h) % 31u;
		if ((handles & (1u << handle)) == 0u) {
			break;
		}
	}
	if (i == 4u || h == 31u) {
		return refuse(k, DTV_KMS_ENOTSUP, "no prefetch memory left by the other channels");
	}
	p->base[5] = (quarter * PREFETCH_SHARE) << 16 | handle << 10;
	return DTV_KMS_OK;
}

/* A set of lists that our channel neither runs nor has armed, and that no list of the firmware's
 * reaches: every list of every channel is walked, as dtv_hvs_free_word() does. */
static int lists_pick(const struct dtv_kms *k, struct plan *p)
{
	uint32_t first = set_of(k, 0u);
	uint32_t end = set_of(k, LISTS_SETS);
	uint32_t channel, h, head;
	bool used[LISTS_SETS] = {false, false, false};
	struct walk w;

	for (channel = 0u; channel < 3u; channel++) {
		for (h = 0u; h < 2u; h++) {
			head = head_of(k, channel, h);
			if (channel == k->port && k->lists && head >= first && head < end) {
				used[(head - first) / LISTS_SET] = true;
				continue;
			}
			if (channel == k->port && !channel_on(k, channel)) {
				continue; /* what is left in the registers of a dark channel */
			}
			if (!walk_list(k, head, &w)) {
				return refuse(k, DTV_KMS_ENOTSUP, "a list of the HVS does not end");
			}
			if (head < end && w.end >= first) {
				return refuse(k, DTV_KMS_ENOTSUP,
					      "the firmware's lists reach the words of ours");
			}
		}
	}
	/* Two heads name two sets at most: one of the three is free. */
	p->set = !used[0] ? 0u : (!used[1] ? 1u : 2u);
	return DTV_KMS_OK;
}

/*
 * The clocks (P/clock_demand.hpp, display_session.hpp): the HDMI state machine at 1.01 times the
 * pixel clock and 120 MHz at least; the pixels' way at 75, 150 or 300 MHz; the HVS at its largest.
 * They are the other port's too, and what they are now is enough for it: so each one is raised when
 * it is below what we need, and else left.
 */
static int clocks_look(const struct dtv_kms *k, struct plan *p)
{
	uint32_t pixel = p->t->clock;
	uint32_t i;

	for (i = 0u; i < 3u; i++) {
		uint32_t now = k->ops->clock_get(k->ctx, kClocks[i]);
		uint32_t max = k->ops->clock_max(k->ctx, kClocks[i]);
		uint32_t need, least;

		if (kClocks[i] == CLOCK_M2MC) {
			need = (uint32_t)((uint64_t)pixel * 101u / 100u);
			need = need < 120000000u ? 120000000u : need;
			least = pixel;
			if (max != 0u && need > max) {
				need = max; /* 594 MHz asks for the last percent */
			}
		} else if (kClocks[i] == CLOCK_BVB) {
			need = pixel > 297000000u ? 300000000u
						  : (pixel > 148500000u ? 150000000u : 75000000u);
			least = need;
		} else {
			need = max >= 500000000u ? max : 0u;
			least = 0u;
		}
		p->clock[i] = 0u;
		if (need == 0u || (now != 0u && now >= need)) {
			continue;
		}
		if (now == 0u || max == 0u || need > max || need < least) {
			k->ops->log(k->ctx,
				    "dtvkms: port %u: refused: clock %u is at %u Hz, at most %u, "
				    "and must be at %u\n",
				    k->port, kClocks[i], now, max, need);
			return DTV_KMS_ENOTSUP;
		}
		p->clock[i] = need;
	}
	return DTV_KMS_OK;
}

/* ---- Dark ------------------------------------------------------------------------------------ */

/*
 * Whether our channel reads no picture any more.  Not in Pectin, which never gives a picture's
 * memory back after a stop: ours may be.  A channel that is off has mode 0 in its status, as the
 * bench's third one reads; if one that ran keeps another mode, its frames say it: none in 50 ms,
 * longer than any frame we make, and it is idle.
 */
static bool channel_idle(const struct dtv_kms *k)
{
	uint32_t frames;

	if (wait_for(k, DTV_KMS_HVS, status_of(k, k->port), mode_mask(), 0u, 20u)) {
		return true;
	}
	frames = dtv_kms_beam(k);
	sleep_ms(k, 50u);
	if (dtv_kms_beam(k) != frames || channel_on(k, k->port)) {
		return false;
	}
	k->ops->log(k->ctx,
		    "dtvkms: port %u: the channel is off, its frames stopped, and its "
		    "status is 0x%08x\n",
		    k->port, rd(k, DTV_KMS_HVS, status_of(k, k->port)));
	return true;
}

/*
 * The way to dark (P/output_engine.hpp, stop_output and quiet_output).  The whole of it is gone
 * through whatever each step says.  True when the pixel valve and the channel both say that they
 * stopped: no picture is read any more.
 */
static bool darken(struct dtv_kms *k)
{
	uint32_t ctrl0 = ctrl_of(k, k->port);
	bool stopped;

	k->on = false; /* no picture is armed from here on */
	k->ops->barrier(k->ctx);
	edit(k, DTV_KMS_PV, PV_VCONTROL, PV_VIDEN, 0u);
	stopped = wait_for(k, DTV_KMS_PV, PV_VCONTROL, PV_VIDEN, 0u, 5u);
	sleep_ms(k, 20u); /* the frame ends, and the valve's FIFO goes to the HDMI core */
	wr(k, DTV_KMS_HDMI, HDMI_RAM_CONFIG, RAM_ENABLE); /* no packet is sent */
	edit(k, DTV_KMS_HD, HD_VID_CTL + 4u * k->port, 0u, VID_CLEAR_RGB | VID_BLANK_PIXELS);
	sleep_ms(k, 2u);
	edit(k, DTV_KMS_PV, PV_CONTROL, PV_EN, 0u);
	edit(k, DTV_KMS_PV, PV_CONTROL, 0u, PV_FIFO_CLEAR);
	if (channel_on(k, k->port)) {
		edit(k, DTV_KMS_HVS, ctrl0, 0u, HVS_CTRL0_RESET);
		edit(k, DTV_KMS_HVS, ctrl0, HVS_CTRL0_ENB, 0u);
	}
	stopped = channel_idle(k) && stopped;
	wr(k, DTV_KMS_PHY, PHY_POWER, 0u);
	wr(k, DTV_KMS_PHY, PHY_RESET, 0u);
	edit(k, DTV_KMS_HDMI, HDMI_SCRAMBLER, 1u, 0u);
	if (k->scdc_on) {
		/* A monitor that is gone has forgotten it, and the next one never heard of it. */
		if (dtv_kms_connected(k)) {
			(void)scdc_write(k, 0u, 3u, 6u);
		}
		k->scdc_on = false;
	}
	k->foreign = false;
	k->touched = !stopped;
	if (!stopped) {
		k->ops->log(k->ctx,
			    "dtvkms: port %u: it did not stop: valve 0x%08x 0x%08x, channel 0x%08x "
			    "status 0x%08x: its pictures may still be read\n",
			    k->port, rd(k, DTV_KMS_PV, PV_CONTROL), rd(k, DTV_KMS_PV, PV_VCONTROL),
			    rd(k, DTV_KMS_HVS, ctrl0), rd(k, DTV_KMS_HVS, status_of(k, k->port)));
	}
	return stopped;
}

int dtv_kms_stop(struct dtv_kms *k)
{
	if (k == NULL || k->ops == NULL) {
		return DTV_KMS_EINVAL;
	}
	if (!k->ready) {
		return DTV_KMS_ENOTSUP; /* a port that is not ours to darken */
	}
	if (!k->on && !k->foreign && !k->touched) {
		return DTV_KMS_OK;
	}
	return darken(k) ? DTV_KMS_OK : DTV_KMS_ETIMEDOUT;
}

/* ---- Light ----------------------------------------------------------------------------------- */

static int failed(const struct dtv_kms *k, int rc, const char *step)
{
	k->ops->log(k->ctx, "dtvkms: port %u: start failed: %s\n", k->port, step);
	return rc;
}

static int clocks_raise(const struct dtv_kms *k, const struct plan *p)
{
	uint32_t i;

	for (i = 0u; i < 3u; i++) {
		uint32_t was, now;

		if (p->clock[i] == 0u) {
			continue;
		}
		was = k->ops->clock_get(k->ctx, kClocks[i]);
		if (was >= p->clock[i]) {
			continue; /* someone else raised it meanwhile */
		}
		if (k->ops->clock_set(k->ctx, kClocks[i], p->clock[i]) != 0) {
			return failed(k, DTV_KMS_EIO, "the firmware refused a clock");
		}
		now = k->ops->clock_get(k->ctx, kClocks[i]);
		k->ops->log(k->ctx, "dtvkms: port %u: clock %u raised from %u to %u Hz\n", k->port,
			    kClocks[i], was, now);
		/* The firmware rounds: half a percent is let go. */
		if (now < p->clock[i] - p->clock[i] / 200u) {
			return failed(k, DTV_KMS_EIO, "a clock did not rise");
		}
	}
	return DTV_KMS_OK;
}

/* The port's clock on, its blocks reset, the pixel clock kept out of the HDMI core until its
 * timings are in (P/output_engine.hpp, start_output). */
static void ungate(const struct dtv_kms *k)
{
	uint32_t reset = 1u << (1u + k->port);
	uint32_t shared;

	edit(k, DTV_KMS_DVP_CLK, CLK_GATE, 1u << (3u + k->port), 0u);
	edit(k, DTV_KMS_DVP_CLK, CLK_RESET, 0u, reset);
	k->ops->delay_us(k->ctx, 10u);
	edit(k, DTV_KMS_DVP_CLK, CLK_RESET, reset, 0u);
	k->ops->delay_us(k->ctx, 10u);
	/* Pectin writes 0 there.  The register is for both ports, and nothing names its bits: a
	 * value that the other port runs on is not ours to change. */
	shared = rd(k, DTV_KMS_HD, HD_DVP_CTL);
	if (shared != 0u) {
		k->ops->log(k->ctx, "dtvkms: port %u: HD's first register is 0x%08x, not 0: left\n",
			    k->port, shared);
	}
	edit(k, DTV_KMS_DVP, DVP_CLOCK_STOP, 0u, DVP_CLOCK_STOP_PIXEL);
}

/* One word of our lists, read back. */
static bool put_word(const struct dtv_kms *k, uint32_t index, uint32_t val)
{
	wr(k, DTV_KMS_HVS, word_of(index), val);
	return rd(k, DTV_KMS_HVS, word_of(index)) == val;
}

/* The lists, then the channel, on the first of them (P/output_engine.hpp, select_plane).  It waits
 * for the pixel valve to ask for lines. */
static int channel_start(struct dtv_kms *k, const struct plan *p)
{
	uint32_t words[DTV_HVS_SCALED_MAX];
	uint32_t base[8];
	uint32_t filter = set_of(k, p->set) + LISTS_FILTER;
	uint32_t ctrl0 = ctrl_of(k, k->port);
	uint32_t i, j, n;
	bool ok = true;

	if (p->split) {
		/* Pectin's three shares, in its order: the other port's channel runs on one. */
		wr(k, DTV_KMS_HVS, cob_of(k, 2u), 0x0f000000u);
		wr(k, DTV_KMS_HVS, cob_of(k, 1u), 0x4b000f10u);
		wr(k, DTV_KMS_HVS, cob_of(k, 0u), 0x87004b10u);
	} else if (rd(k, DTV_KMS_HVS, cob_of(k, k->port)) != p->cob) {
		wr(k, DTV_KMS_HVS, cob_of(k, k->port), p->cob);
	}
	k->cob_first = cob_first(p->cob);
	k->cob_last = cob_last(p->cob);

	for (i = 0u; i < 8u; i++) {
		base[i] = p->base[i];
	}
	for (i = 0u; i < DTV_HVS_FILTER_WORDS; i++) {
		ok = put_word(k, filter + i, dtv_hvs_filter_word(i)) && ok;
	}
	for (i = 0u; i < p->count; i++) {
		base[PLANE_PTR0] = p->base[PLANE_PTR0] | (uint32_t)(p->address[i] >> 32);
		base[PLANE_PTR0 + 1u] = (uint32_t)p->address[i];
		n = dtv_hvs_build_scaled_rect(words, base, p->src_w, p->src_h, &p->place,
					      p->t->width, p->t->height, k->port * PORT_LINES,
					      filter);
		ok = n != 0u && ok;
		for (j = 0u; j < n; j++) {
			ok = put_word(k, list_of(k, p->set, i) + j, words[j]) && ok;
		}
	}
	if (!ok) {
		return failed(k, DTV_KMS_EIO, "a word of the lists did not read back");
	}
	k->ops->barrier(k->ctx);
	k->set = p->set;
	k->lists = true;
	wr(k, DTV_KMS_HVS, lptrs_of(k, k->port), list_of(k, p->set, 0u));
	wr(k, DTV_KMS_HVS, ctrl0, HVS_CTRL0_RESET);
	edit(k, DTV_KMS_HVS, ctrl0 + HVS_CTRL1, HVS_CTRL1_INTLACE, HVS_CTRL1_BGENB);
	wr(k, DTV_KMS_HVS, ctrl0,
	   HVS_CTRL0_ENB | ((uint32_t)(p->t->width - 1u) << 16) | (uint32_t)(p->t->height - 1u));
	return DTV_KMS_OK;
}

/* The PLL and the wires' drivers (P/phy_sequence.hpp, enable): nothing says that the PLL locked, so
 * a frame is waited, as Pectin does, and the frames that must come are what tells. */
static void phy_start(const struct dtv_kms *k, const struct plan *p)
{
	static const uint32_t tuning[9] = {
	    0x810c6000u, 0x00b8c451u, 0x46402e31u, 0x00b8c005u, 0x42410261u,
	    0xcc021001u, 0xc8301c80u, 0xb0804444u, 0xf80f8000u,
	};
	/* The strength of the three data lanes and of the clock's, by the pixel clock
	 * (P/output_signal.hpp, kLaneProfiles; board_clock.hpp, ceilings). */
	static const uint32_t drive[3][2] = {
	    {0x80828700u, 0x80828700u}, /* below 222 MHz */
	    {0xc0870000u, 0xc0870800u}, /* below 297 */
	    {0x848f8700u, 0x849f8f00u},
	};
	uint32_t clock = p->t->clock;
	uint32_t band = clock < 222000000u ? 0u : (clock < 297000000u ? 1u : 2u);
	uint32_t i;

	wr(k, DTV_KMS_PHY, PHY_POWER, 0u);
	wr(k, DTV_KMS_PHY, PHY_RESET, 0u);
	wr(k, DTV_KMS_PHY, PHY_REFERENCE, 0x2036u); /* 54 MHz */
	for (i = 0u; i < 9u; i++) {
		wr(k, DTV_KMS_PHY, PHY_TUNING + 4u * i, tuning[i]);
	}
	wr(k, DTV_KMS_PHY, PHY_CONFIG, 0u);
	wr(k, DTV_KMS_PHY, PHY_POST, 9u);
	wr(k, DTV_KMS_PHY, PHY_DIVIDER, (1u << 10) | p->divider);
	wr(k, DTV_KMS_PHY, PHY_WORD_SELECT, clock < DTV_TIMING_TMDS_PLAIN ? 0u : 3u);
	for (i = 0u; i < 3u; i++) {
		wr(k, DTV_KMS_PHY, PHY_LANE0 + 4u * i, drive[band][0]);
	}
	wr(k, DTV_KMS_PHY, PHY_LANE_CLOCK, drive[band][1]);
	wr(k, DTV_KMS_RM, RM_OFFSET, (1u << 31) | p->rate);
	wr(k, DTV_KMS_PHY, PHY_PLL_POWER, 1u);
	edit(k, DTV_KMS_PHY, PHY_PLL_RESET, 1u, 0u);
	k->ops->delay_us(k->ctx, 3u);
	edit(k, DTV_KMS_PHY, PHY_PLL_RESET, 0u, 1u);
	wr(k, DTV_KMS_PHY, PHY_RESET, 0x4fu);
	sleep_ms(k, 17u);
	wr(k, DTV_KMS_PHY, PHY_POWER, 0x1cfu);
}

/* The timings, in the HDMI core (P/board_timing.hpp, progressive_timing.hpp; pixel_pipeline.hpp,
 * core), then its pixel clock let in. */
static void core_start(const struct dtv_kms *k, const struct plan *p)
{
	const struct dtv_timing *t = p->t;
	/* The front porch has 7 bits there.  Malum writes it, Pectin writes 0 for every
	 * signal: 0 is right too, and is what a longer one gets. */
	uint32_t front = t->v_front <= 127u ? t->v_front : 0u;
	uint32_t verta = ((uint32_t)t->v_sync << 24) | (front << 16) | t->height;

	edit(k, DTV_KMS_HDMI, HDMI_SCHEDULER, 0u, SCHED_MANUAL | SCHED_IGNORE_VSYNC);
	wr(k, DTV_KMS_HDMI, HDMI_HORZA,
	   ((uint32_t)t->h_front << 16) | (t->v_positive ? 1u << 15 : 0u) |
	       (t->h_positive ? 1u << 14 : 0u) | t->width);
	wr(k, DTV_KMS_HDMI, HDMI_HORZB, ((uint32_t)t->h_back << 16) | t->h_sync);
	wr(k, DTV_KMS_HDMI, HDMI_VERTA0, verta);
	wr(k, DTV_KMS_HDMI, HDMI_VERTA1, verta);
	wr(k, DTV_KMS_HDMI, HDMI_VERTB0, t->v_back);
	wr(k, DTV_KMS_HDMI, HDMI_VERTB1, t->v_back);
	edit(k, DTV_KMS_HDMI, HDMI_DEEP_COLOR, 0x70fu, 0x200u); /* 8 bits a colour */
	edit(k, DTV_KMS_HDMI, HDMI_GCP_WORD1, 0xffffu, 0x10u);	/* the sound is not muted */
	edit(k, DTV_KMS_HDMI, HDMI_GCP_CONFIG, 0u, 1u << 31);
	edit(k, DTV_KMS_HDMI, HDMI_MISC, 0xfu, 0u); /* each pixel once */
	wr(k, DTV_KMS_DVP, DVP_CLOCK_STOP, 0u);
}

/* The same timings in the pixel valve, one pixel a clock, then the valve on, its video not yet
 * (P/pixel_pipeline.hpp, valve). */
static void valve_start(const struct dtv_kms *k, const struct plan *p)
{
	const struct dtv_timing *t = p->t;

	edit(k, DTV_KMS_PV, PV_CONTROL, PV_EN, 0u);
	edit(k, DTV_KMS_PV, PV_CONTROL, 0u, PV_FIFO_CLEAR);
	wr(k, DTV_KMS_PV, PV_HORZA, ((uint32_t)t->h_back << 16) | t->h_sync);
	wr(k, DTV_KMS_PV, PV_HORZB, ((uint32_t)t->h_front << 16) | t->width);
	wr(k, DTV_KMS_PV, PV_VCONTROL, 0x20000002u); /* odd timing, continuous */
	wr(k, DTV_KMS_PV, PV_VSYNC_EVEN, 0u);
	wr(k, DTV_KMS_PV, PV_VERTA, ((uint32_t)t->v_back << 16) | t->v_sync);
	wr(k, DTV_KMS_PV, PV_VERTB, ((uint32_t)t->v_front << 16) | t->height);
	wr(k, DTV_KMS_PV, PV_MUX, 0x20u);
	wr(k, DTV_KMS_PV, PV_PIPE_INIT, 0x111u);
	wr(k, DTV_KMS_PV, PV_CONTROL, 0x177002u); /* a FIFO kept at 46 of 64 */
	wr(k, DTV_KMS_PV, PV_CONTROL, 0x177003u);
}

/* Full-range RGB as it comes (P/pixel_pipeline.hpp, colour; rgb_identity.hpp: 0x2000 is 1). */
static void colour_start(const struct dtv_kms *k)
{
	static const uint32_t same[6] = {0x2000u, 0u, 0x20000000u, 0u, 0u, 0x2000u};
	uint32_t i;

	for (i = 0u; i < 6u; i++) {
		wr(k, DTV_KMS_CSC, 0x04u + 4u * i, same[i]);
	}
	wr(k, DTV_KMS_DVP, DVP_VEC_CONFIG, 0u);
	wr(k, DTV_KMS_DVP, DVP_VEC_XBAR, 0x354021u);
	wr(k, DTV_KMS_CSC, 0x2cu, 0u);
	wr(k, DTV_KMS_CSC, 0x00u, 7u);
	wr(k, DTV_KMS_HDMI, HDMI_FIFO, FIFO_MASTER);
}

/* What the picture is, for the monitor (P/hdmi_packets.hpp, avi_frame; avi_image.hpp; the slot is
 * silent while it is written: packet_transfer.hpp, upload). */
static bool avi_send(const struct dtv_kms *k, const struct plan *p)
{
	const struct dtv_timing *t = p->t;
	uint32_t bit = 1u << AVI_SLOT;
	uint32_t at = AVI_SLOT * AVI_WORDS * 4u;
	uint32_t shape = 0x08u; /* the active part has the picture's own aspect ratio */
	uint32_t vic = t->vic <= 127u ? t->vic : 0u;
	uint32_t words[AVI_WORDS] = {0x000d0282u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
	uint32_t i, sum;

	if ((uint32_t)t->width * 3u == (uint32_t)t->height * 4u) {
		shape |= 0x10u;
	} else if ((uint32_t)t->width * 9u == (uint32_t)t->height * 16u) {
		shape |= 0x20u;
	}
	/* Bytes: the checksum, RGB, the shape, full range; then the CTA number. */
	sum = 0x82u + 0x02u + 0x0du + shape + 0x08u + vic;
	words[1] = ((0u - sum) & 0xffu) | (shape << 16) | (0x08u << 24);
	words[2] = vic;
	edit(k, DTV_KMS_HDMI, HDMI_RAM_CONFIG, 0u, RAM_ENABLE);
	edit(k, DTV_KMS_HDMI, HDMI_RAM_CONFIG, bit, 0u);
	if (!wait_for(k, DTV_KMS_HDMI, HDMI_RAM_STATUS, bit, 0u, 50u)) {
		return false;
	}
	for (i = 0u; i < AVI_WORDS; i++) {
		wr(k, DTV_KMS_PACKET, at + 4u * i, words[i]);
	}
	edit(k, DTV_KMS_HDMI, HDMI_RAM_CONFIG, 0u, bit);
	return wait_for(k, DTV_KMS_HDMI, HDMI_RAM_STATUS, bit, bit, 50u);
}

static uint32_t frame_us(const struct dtv_timing *t)
{
	uint32_t line = (uint32_t)t->width + t->h_front + t->h_sync + t->h_back;
	uint32_t lines = (uint32_t)t->height + t->v_front + t->v_sync + t->v_back;

	return (uint32_t)((uint64_t)line * lines * 1000000u / t->clock) + 1u;
}

/* The video on, and every sign that it lives (P/output_completion.hpp, complete_output). */
static int video_start(struct dtv_kms *k, const struct plan *p, bool told)
{
	uint32_t vid = HD_VID_CTL + 4u * k->port;
	uint32_t first = dtv_kms_beam(k);
	uint32_t word, i, ms;

	edit(k, DTV_KMS_PV, PV_VCONTROL, 0u, PV_VIDEN);
	word = rd(k, DTV_KMS_HD, vid) & ~(VID_V_LOW | VID_H_LOW);
	word |= VID_ENABLE | VID_UNDERFLOW | VID_FRAME_RESET | VID_CLEAR_RGB | VID_BLANK_INSERT |
		(p->t->v_positive ? 0u : VID_V_LOW) | (p->t->h_positive ? 0u : VID_H_LOW);
	wr(k, DTV_KMS_HD, vid, word);
	wr(k, DTV_KMS_HD, vid, word & ~VID_BLANK_PIXELS);

	edit(k, DTV_KMS_HDMI, HDMI_SCHEDULER, SCHED_HDMI, p->hdmi ? SCHED_HDMI : 0u);
	if (!wait_for(k, DTV_KMS_HDMI, HDMI_SCHEDULER, SCHED_HDMI_ACTIVE,
		      p->hdmi ? SCHED_HDMI_ACTIVE : 0u, 200u)) {
		return failed(k, DTV_KMS_EIO,
			      dtv_kms_beam(k) == first
				  ? "no frame and no HDMI scheduler: the pixel clock does not run"
				  : "the HDMI scheduler does not follow");
	}
	if (p->hdmi && !avi_send(k, p)) {
		return failed(k, DTV_KMS_EIO, "the InfoFrame's slot does not follow");
	}
	word = rd(k, DTV_KMS_HDMI, HDMI_FIFO) & FIFO_WRITABLE & ~FIFO_RECENTER;
	for (i = 0u; i < 2u; i++) {
		if (i != 0u) {
			sleep_ms(k, 2u);
		}
		wr(k, DTV_KMS_HDMI, HDMI_FIFO, word);
		wr(k, DTV_KMS_HDMI, HDMI_FIFO, word | FIFO_RECENTER);
	}
	if (!wait_for(k, DTV_KMS_HDMI, HDMI_FIFO, FIFO_RECENTER_DONE, FIFO_RECENTER_DONE, 10u)) {
		return failed(k, DTV_KMS_EIO, "the HDMI FIFO is not centred");
	}
	/* Some adapters forget it while there is no clock (M/hdmi_kms_bcm2712.cpp): said again. */
	if (p->high && !scdc_write(k, SCDC_SCRAMBLED, 6u, 12u) && !told) {
		return failed(k, dtv_kms_connected(k) ? DTV_KMS_EIO : DTV_KMS_ENXIO,
			      "the monitor does not answer about scrambling");
	}
	/* Not in Pectin: two frames, and the HVS on our list. */
	ms = frame_us(p->t) * 4u / 1000u + 2u;
	while (((dtv_kms_beam(k) - first) & HVS_STATUS_FRAME_MASK) < 2u ||
	       head_of(k, k->port, 0u) != list_of(k, k->set, 0u)) {
		if (ms == 0u) {
			return failed(k, DTV_KMS_EIO, "the HVS does not run our list");
		}
		ms--;
		sleep_ms(k, 1u);
	}
	/* A monitor may let its hot-plug line go for a tenth of a second and take it again. */
	if (!k->blind && !wait_for(k, DTV_KMS_HDMI, HDMI_HOTPLUG, 1u, 1u, 200u)) {
		return failed(k, DTV_KMS_ENXIO, "the monitor is gone");
	}
	return DTV_KMS_OK;
}

static int light(struct dtv_kms *k, const struct plan *p)
{
	bool told = false;
	int rc = clocks_raise(k, p);

	if (rc != DTV_KMS_OK) {
		return rc;
	}
	k->touched = true;
	ungate(k);
	rc = channel_start(k, p);
	if (rc != DTV_KMS_OK) {
		return rc;
	}
	if (p->high) {
		k->scdc_on = true;
		told = scdc_write(k, SCDC_SCRAMBLED, 3u, 6u);
		edit(k, DTV_KMS_HDMI, HDMI_SCRAMBLER, 0u, 1u);
	}
	phy_start(k, p);
	core_start(k, p);
	valve_start(k, p);
	colour_start(k);
	return video_start(k, p, told);
}

int dtv_kms_start(struct dtv_kms *k, const struct dtv_timing *timing,
		  const struct dtv_timings_sink *sink, const uint64_t *address, uint32_t count,
		  uint32_t pitch, uint32_t picture_w, uint32_t picture_h)
{
	struct plan p;
	bool lit;
	int rc;

	if (k == NULL || k->ops == NULL) {
		return DTV_KMS_EINVAL;
	}
	if (!k->ready) {
		return refuse(k, DTV_KMS_ENOTSUP, "the port is not ours (dtv_kms_init)");
	}
	rc = k->on ? DTV_KMS_OK : console_here(k);
	if (rc != DTV_KMS_OK) {
		return refuse(k, rc, "the firmware moved on this port since dtv_kms_init");
	}

	/* --- Every doubt that a reading can settle, before the first write -------------------- */

	rc = plan_signal(k, &p, timing, sink, address, count, pitch, picture_w, picture_h);
	if (rc == DTV_KMS_OK && !k->blind && !dtv_kms_connected(k)) {
		rc = refuse(k, DTV_KMS_ENXIO, "no monitor (the hot-plug line is low)");
	}
	if (rc == DTV_KMS_OK) {
		rc = cob_pick(k, &p);
	}
	if (rc == DTV_KMS_OK) {
		rc =
		    prefetch_pick(k, &p, p.place.width != picture_w || p.place.height != picture_h);
	}
	if (rc == DTV_KMS_OK) {
		rc = lists_pick(k, &p);
	}
	if (rc == DTV_KMS_OK) {
		rc = clocks_look(k, &p);
	}

	/* --- Dark, then light, and dark again if it fails ------------------------------------- */

	lit = k->on || k->foreign || k->touched;
	if (lit && !darken(k) && rc == DTV_KMS_OK) {
		return DTV_KMS_ETIMEDOUT;
	}
	if (rc != DTV_KMS_OK) {
		return rc;
	}
	k->timing = *timing;
	k->sink = *sink;
	k->buffers = count;
	k->pitch = pitch;
	k->picture_w = picture_w;
	k->picture_h = picture_h;
	rc = light(k, &p);
	if (rc != DTV_KMS_OK) {
		dtv_kms_report(k); /* the registers as the failure left them */
		if (k->touched) {
			(void)darken(k);
		}
		return rc;
	}
	k->on = true;
	k->ops->log(k->ctx,
		    "dtvkms: port %u: %ux%u at %u mHz, pixel %u Hz (divider %u, rate 0x%08x), "
		    "picture %ux%u as %ux%u at %u,%u, list 0x%03x, line buffer %u to %u, "
		    "word 5 0x%08x%s\n",
		    k->port, timing->width, timing->height, timing->millihertz, timing->clock,
		    p.divider, p.rate, picture_w, picture_h, p.place.width, p.place.height,
		    p.place.x, p.place.y, list_of(k, k->set, 0u), k->cob_first, k->cob_last,
		    p.base[5], p.high ? ", scrambled" : "");
	return DTV_KMS_OK;
}

/* ---- The pictures ---------------------------------------------------------------------------- */

bool dtv_kms_arm(struct dtv_kms *k, uint32_t i)
{
	if (k == NULL || !k->on || i >= k->buffers) {
		return false;
	}
	wr(k, DTV_KMS_HVS, lptrs_of(k, k->port), list_of(k, k->set, i));
	return true;
}

uint32_t dtv_kms_running(const struct dtv_kms *k)
{
	uint32_t head, i;

	if (k == NULL || !k->on) {
		return DTV_KMS_NONE;
	}
	head = head_of(k, k->port, 0u);
	for (i = 0u; i < k->buffers; i++) {
		if (head == list_of(k, k->set, i)) {
			return i;
		}
	}
	return DTV_KMS_NONE;
}

uint32_t dtv_kms_free(const struct dtv_kms *k)
{
	uint32_t armed, running, i;

	if (k == NULL || !k->on) {
		return DTV_KMS_NONE;
	}
	/* LPTRS first, DL second: a frame that starts between the two makes DL name the armed list,
	 * and the one before it is then really free (dtv_hvs_ring_free has the whole reason). */
	armed = head_of(k, k->port, 1u);
	running = head_of(k, k->port, 0u);
	for (i = 0u; i < k->buffers; i++) {
		if (list_of(k, k->set, i) != armed && list_of(k, k->set, i) != running) {
			return i;
		}
	}
	return DTV_KMS_NONE;
}

uint32_t dtv_kms_beam(const struct dtv_kms *k)
{
	if (k == NULL || k->ops == NULL || k->layout == 0u) {
		return 0u;
	}
	return (rd(k, DTV_KMS_HVS, status_of(k, k->port)) >> HVS_STATUS_FRAME_SHIFT) &
	       HVS_STATUS_FRAME_MASK;
}

/* ---- The report ------------------------------------------------------------------------------ */

void dtv_kms_report(const struct dtv_kms *k)
{
	uint32_t priority, hot;

	if (k == NULL || k->ops == NULL) {
		return;
	}
	if (k->layout == 0u) {
		k->ops->log(k->ctx, "dtvkms: port %u: not ours: the HVS's version is 0x%08x\n",
			    k->port, rd(k, DTV_KMS_HVS, HVS_VERSION));
		return;
	}
	k->ops->log(k->ctx,
		    "dtvkms: port %u: %s; channel 0x%08x 0x%08x status 0x%08x, runs 0x%03x, armed "
		    "0x%03x\n",
		    k->port,
		    !k->ready ? "not ours"
			      : (k->on ? "on" : (k->foreign ? "the firmware's" : "off")),
		    rd(k, DTV_KMS_HVS, ctrl_of(k, k->port)),
		    rd(k, DTV_KMS_HVS, ctrl_of(k, k->port) + HVS_CTRL1),
		    rd(k, DTV_KMS_HVS, status_of(k, k->port)), head_of(k, k->port, 0u),
		    head_of(k, k->port, 1u));
	priority = k->layout == DTV_HVS_ID_D0 ? HVS_PRIORITY_D0 : HVS_PRIORITY_C0;
	k->ops->log(k->ctx,
		    "dtvkms:  line buffer 0x%08x 0x%08x 0x%08x, channels on %u%u%u, HVS 0x%08x, "
		    "priorities 0x%08x 0x%08x\n",
		    rd(k, DTV_KMS_HVS, cob_of(k, 0u)), rd(k, DTV_KMS_HVS, cob_of(k, 1u)),
		    rd(k, DTV_KMS_HVS, cob_of(k, 2u)), channel_on(k, 0u), channel_on(k, 1u),
		    channel_on(k, 2u), rd(k, DTV_KMS_HVS, HVS_GLOBAL), rd(k, DTV_KMS_HVS, priority),
		    rd(k, DTV_KMS_HVS, priority + 4u));
	k->ops->log(k->ctx,
		    "dtvkms:  valve 0x%08x 0x%08x, lines 0x%08x 0x%08x, frames 0x%08x 0x%08x\n",
		    rd(k, DTV_KMS_PV, PV_CONTROL), rd(k, DTV_KMS_PV, PV_VCONTROL),
		    rd(k, DTV_KMS_PV, PV_HORZA), rd(k, DTV_KMS_PV, PV_HORZB),
		    rd(k, DTV_KMS_PV, PV_VERTA), rd(k, DTV_KMS_PV, PV_VERTB));
	k->ops->log(k->ctx,
		    "dtvkms:  HD 0x%08x video 0x%08x 0x%08x, DVP reset 0x%08x gate 0x%08x stop "
		    "0x%08x\n",
		    rd(k, DTV_KMS_HD, HD_DVP_CTL), rd(k, DTV_KMS_HD, HD_VID_CTL),
		    rd(k, DTV_KMS_HD, HD_VID_CTL + 4u), rd(k, DTV_KMS_DVP_CLK, CLK_RESET),
		    rd(k, DTV_KMS_DVP_CLK, CLK_GATE), rd(k, DTV_KMS_DVP, DVP_CLOCK_STOP));
	hot = rd(k, DTV_KMS_HDMI, HDMI_HOTPLUG);
	k->ops->log(k->ctx,
		    "dtvkms:  HDMI hot plug 0x%08x, scheduler 0x%08x, FIFO 0x%08x, packets 0x%08x "
		    "0x%08x, scrambler 0x%08x\n",
		    hot, rd(k, DTV_KMS_HDMI, HDMI_SCHEDULER), rd(k, DTV_KMS_HDMI, HDMI_FIFO),
		    rd(k, DTV_KMS_HDMI, HDMI_RAM_CONFIG), rd(k, DTV_KMS_HDMI, HDMI_RAM_STATUS),
		    rd(k, DTV_KMS_HDMI, HDMI_SCRAMBLER));
	k->ops->log(k->ctx,
		    "dtvkms:  PHY 0x%08x 0x%08x, divider 0x%08x post 0x%08x words 0x%08x, rate "
		    "0x%08x\n",
		    rd(k, DTV_KMS_PHY, PHY_RESET), rd(k, DTV_KMS_PHY, PHY_POWER),
		    rd(k, DTV_KMS_PHY, PHY_DIVIDER), rd(k, DTV_KMS_PHY, PHY_POST),
		    rd(k, DTV_KMS_PHY, PHY_WORD_SELECT), rd(k, DTV_KMS_RM, RM_OFFSET));
	k->ops->log(k->ctx, "dtvkms:  clocks %u %u %u Hz, at most %u %u %u\n",
		    k->ops->clock_get(k->ctx, CLOCK_M2MC), k->ops->clock_get(k->ctx, CLOCK_BVB),
		    k->ops->clock_get(k->ctx, CLOCK_DISP), k->ops->clock_max(k->ctx, CLOCK_M2MC),
		    k->ops->clock_max(k->ctx, CLOCK_BVB), k->ops->clock_max(k->ctx, CLOCK_DISP));
}
