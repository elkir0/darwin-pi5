/* clang-format off */
/*
 * dtv_hdmiaudio.c: the core (see dtv_hdmiaudio.h).
 *
 * HDMI audio after Pectin drivers/audio/ (MIT, Copyright (c) 2026 pectin contributors, commit 3c57ff2).
 * The register map, the start/stop sequence, the TMDS/N/CTS derivations, the IEC 60958 subframe,
 * the audio InfoFrame and the DMA40 control block are Pectin's hardware knowledge
 * (drivers/audio/hdmi_audio_bcm2712.cpp and hdmi_audio_format.hpp), rewritten as plain C in our
 * two layers; none of its hooks of Apple's kernel binary is ported.  The board facts -- the
 * blocks' CPU physical addresses, the dmas words of the two HDMI ports, DMA40 channel 10 -- come
 * from the firmware's device tree bcm2712-rpi-5-b.dtb, as the shell's table records them.
 *
 * The sequence is the study's sections 1.1-1.9 (build/scratch/study/2026-12-21-hdmi-audio.md).
 * Every wait is bounded; every failure of a start step is logged and undone by
 * dtv_hdmiaudio_stop(), which restores what the firmware had.  Nothing here runs unless the
 * shell was started with dtvhdmiaudio= non-zero.
 */
/* clang-format on */

#include "dtv_hdmiaudio.h"

#include <string.h>

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_HDMIAUDIO_OK 0
#define DTV_HDMIAUDIO_EIO (-5)
#define DTV_HDMIAUDIO_EBUSY (-16)
#define DTV_HDMIAUDIO_ENODEV (-19)
#define DTV_HDMIAUDIO_EINVAL (-22)

/* clang-format off */
/* ---- The registers, per block (Pectin hdmi_audio_bcm2712.cpp:22-44) ------------------------- */
#define DTV_HDMI_CHANNEL_MAP 0xa4u
#define DTV_HDMI_MAI_CONFIG 0xa8u
#define DTV_HDMI_AUDIO_PACKET 0xc0u
#define DTV_HDMI_PACKET_CONFIG 0xc4u
#define DTV_HDMI_PACKET_STATUS 0xccu
#define DTV_HDMI_CRP 0xd0u
#define DTV_HDMI_CTS0 0xd4u
#define DTV_HDMI_CTS1 0xd8u
#define DTV_HDMI_SCHEDULER 0xe8u
#define DTV_HDMI_HOTPLUG 0x1c8u
#define DTV_PHY_REF 0x1cu
#define DTV_PHY_POST 0x28u
#define DTV_PHY_VCO 0x2cu
#define DTV_PHY_PLLCFG 0x44u
#define DTV_PHY_WORDSEL 0x54u
#define DTV_RM_CONTROL 0x00u
#define DTV_RM_OFFSET 0x18u
#define DTV_RM_FORMAT 0x1cu
#define DTV_PACKET_SLOT4 0x90u /* slot 4 of the packet RAM: 4 * the 0x24 stride */
#define DTV_MAI_THR 0x04u
#define DTV_MAI_FMT 0x08u
#define DTV_MAI_SMP 0x10u
#define DTV_DVP_GATE 0x08u
#define DTV_DMA_CS 0x00u
#define DTV_DMA_CB 0x04u
#define DTV_DMA_DEBUG 0x0cu
/* ---- The bits and the words written ---------------------------------------------------------- */
#define DTV_HDMI_PACKET_ENABLE (1u << 16) /* the packet RAM is on */
#define DTV_HDMI_AUDIO_SLOT (1u << 4)	   /* slot 4, the audio InfoFrame */
#define DTV_MAI_ENABLE (1u << 3)
#define DTV_MAI_RESET_FLUSH_ERRORS 0x8207u /* reset | flush | the error clears */
#define DTV_MAI_ENABLE_STEREO 0x3028u	     /* (2 << 4) | (1 << 12) | (1 << 13) | enable */
#define DTV_DMA_ACTIVE (1u << 0)
#define DTV_DMA_ERROR (1u << 10)
#define DTV_DMA_RESET (1u << 23)
#define DTV_DMA_OUTSTANDING (1u << 25)
/* ---- The waits, all bounded (Pectin's wait_bits calls) --------------------------------------- */
#define DTV_WAIT_SLOT_TRIES 100u
#define DTV_WAIT_SLOT_US 1000u /* 100 ms for the packet slot */
#define DTV_WAIT_DMA_TRIES 100u
#define DTV_WAIT_DMA_US 10u /* 1 ms for the DMA channel */
/* clang-format on */

/* The short rate table (Pectin hdmi_audio_format.hpp:26-34): hz, N, the MAI divider from the
 * 108 MHz MAI clock, the MAI format code, the IEC 60958 channel-status rate code. */
static const struct dtv_hdmiaudio_rate kRates[] = {
    {48000u, 6144u, 2250u << 8, 9u, 2u},
    {44100u, 6272u, (120000u << 8) | 48u, 8u, 0u},
    {32000u, 4096u, 3375u << 8, 7u, 3u},
};

/* ---- The board, through the ops -------------------------------------------------------------- */

static uint32_t rd(const struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t blk, uint32_t off)
{
	return s->ops->rd32(s->ctx, port, blk, off);
}

static void wr(const struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t blk, uint32_t off,
	       uint32_t val)
{
	s->ops->wr32(s->ctx, port, blk, off, val);
}

/* A bounded wait for (reg & mask) == expected: tries checks, delay_us between them (Pectin's
 * wait_bits). */
static bool wait_bits(const struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t blk,
		      uint32_t off, uint32_t mask, uint32_t expected, uint32_t tries,
		      uint32_t delay_us)
{
	uint32_t i;

	for (i = 0u; i < tries; i++) {
		if ((rd(s, port, blk, off) & mask) == expected) {
			return true;
		}
		s->ops->delay_us(s->ctx, delay_us);
	}
	return false;
}

/* The CS flags of the DMA channel from the port's dmas word (Pectin hdmi_audio_bcm2712.cpp:47-48):
 * the protection bits and the request's own flags, without ACTIVE. */
static uint32_t dma_cs_config(uint32_t dmas)
{
	return (3u << 8) | (dmas & ((0xffu << 16) | (3u << 28)));
}

/* ---- The pure functions ---------------------------------------------------------------------- */

uint32_t dtv_hdmiaudio_tmds_hz(uint32_t rm_offset, uint32_t phy_vco, uint32_t phy_ref,
			       uint32_t phy_post)
{
	uint64_t scaled, divisor, hz;

	/* Pectin hdmi_audio_format.hpp:43-53, refusal for refusal.  The RM offset is VCO / (2 *
	 * 54 MHz) in 9.22 fixed point, and the VCO is the TMDS clock * 10 * the divider. */
	if ((phy_ref & 0x23ffu) != 0x2036u || (phy_post & 31u) != 9u || (phy_vco & 0x400u) == 0u ||
	    (phy_vco & 0x3ffu) == 0u || (rm_offset & 0x80000000u) == 0u) {
		return 0u;
	}
	scaled = (uint64_t)(rm_offset & 0x7fffffffu) * 108000000ull;
	if (scaled < (7999999900ull << 22) || scaled > (12000000100ull << 22)) {
		return 0u; /* a VCO outside ~8-12 GHz */
	}
	divisor = ((uint64_t)(phy_vco & 0x3ffu) * 10u) << 22;
	hz = (scaled + divisor / 2u) / divisor;
	return (hz >= 25000000ull && hz <= 600000000ull) ? (uint32_t)hz : 0u;
}

const struct dtv_hdmiaudio_rate *dtv_hdmiaudio_rate(uint32_t hz)
{
	uint32_t i;

	for (i = 0u; i < sizeof(kRates) / sizeof(kRates[0]); i++) {
		if (kRates[i].hz == hz) {
			return &kRates[i];
		}
	}
	return NULL;
}

uint32_t dtv_hdmiaudio_cts(uint32_t tmds_hz, const struct dtv_hdmiaudio_rate *rate)
{
	uint64_t divisor = 128ull * rate->hz;

	/* floor((tmds * N + 64 * fs) / (128 * fs)): half the divisor is 64 * fs. */
	return (uint32_t)(((uint64_t)tmds_hz * rate->n + divisor / 2u) / divisor);
}

uint32_t dtv_hdmiaudio_subframe(int16_t sample, uint32_t frame, uint32_t channel, uint8_t iec_code)
{
	uint8_t status[5] = {0x04u, 0x00u, 0x00u, iec_code, 0x02u}; /* consumer LPCM, 16 bits */
	uint32_t block_frame = frame % DTV_HDMIAUDIO_BLOCK_FRAMES;
	uint32_t word;
	uint32_t parity;

	word = (uint32_t)(uint16_t)sample << 12;
	if (block_frame < 40u && ((status[block_frame / 8u] >> (block_frame % 8u)) & 1u) != 0u) {
		word |= 1u << 30; /* the channel-status bit of this frame of the block */
	}
	/* Even parity over bits 30:4, folded to one bit; the preamble, added below, is outside
	 * it (Pectin hdmi_audio_format.hpp:104-115). */
	parity = word;
	parity ^= parity >> 16;
	parity ^= parity >> 8;
	parity ^= parity >> 4;
	parity ^= parity >> 2;
	parity ^= parity >> 1;
	word |= (parity & 1u) << 31;
	/* The preamble: B on channel 0 at the block's first frame, M on its others, W on
	 * channel 1. */
	return word | (channel != 0u ? 4u : (block_frame == 0u ? 8u : 2u));
}

void dtv_hdmiaudio_info_frame(uint32_t words[DTV_HDMIAUDIO_INFO_WORDS])
{
	uint32_t i;

	words[0] = 0x000a0184u; /* type 0x84 (audio InfoFrame), version 1, length 10 */
	words[1] = 0x00000170u; /* checksum 0x70, PB1 0x01: two channels, refer to stream */
	for (i = 2u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		words[i] = 0u;
	}
}

uint32_t dtv_hdmiaudio_dmas(uint32_t port, uint32_t hvs_version)
{
	static const uint32_t c0[2] = {0x41fa000au, 0x41fa0011u};
	static const uint32_t d0[2] = {0x41fa000cu, 0x41fa000du};

	if (port > 1u) {
		return 0u;
	}
	return hvs_version == 0x54u ? d0[port] : hvs_version == 0x53u ? c0[port] : 0u;
}

uint32_t dtv_hdmiaudio_dreq(uint32_t dmas)
{
	return dmas & 31u;
}

bool dtv_hdmiaudio_dma_cb(struct dtv_hdmiaudio_dma_cb *cb, uint64_t samples, uint64_t block,
			  uint64_t fifo, uint32_t dreq)
{
	const uint64_t ram_limit = 0x1000000000ull; /* 64 GiB: the DMA40's 40-bit addresses */

	/* Pectin hdmi_audio_format.hpp:132-142, refusal for refusal (using end - 1 so a ring
	 * ending flush on a 4 GiB boundary, such as 0x1_0000_0000 or 0x2_0000_0000, is allowed). */
	if (cb == NULL || samples == 0u || block == 0u || fifo == 0u || (fifo & 3u) != 0u ||
	    fifo >= (1ull << 40) || dreq == 0u || dreq > 31u || (samples & 15u) != 0u ||
	    (block & 31u) != 0u || samples > ram_limit - DTV_HDMIAUDIO_DMA_BYTES ||
	    block > ram_limit - sizeof(*cb) ||
	    ((samples + DTV_HDMIAUDIO_DMA_BYTES - 1u) >> 32) != (samples >> 32) ||
	    (block < samples + DTV_HDMIAUDIO_DMA_BYTES && block + sizeof(*cb) > samples)) {
		return false;
	}
	cb->transfer_info = (1u << 2) | (dreq << 9) | (1u << 15); /* wait response, DREQ-paced */
	cb->source = (uint32_t)samples;
	cb->source_info = (uint32_t)(samples >> 32) | (1u << 12) | (2u << 13); /* increment, 128-bit */
	cb->dest = (uint32_t)fifo;
	cb->dest_info = (uint32_t)(fifo >> 32); /* fixed, 32-bit writes */
	cb->length = DTV_HDMIAUDIO_DMA_BYTES;
	cb->next = (uint32_t)(block >> 5); /* itself: the channel loops without interrupts */
	cb->reserved = 0u;
	return true;
}

int dtv_hdmiaudio_position(uint64_t ring_phys, uint32_t src, uint32_t src_info)
{
	uint64_t addr = (uint64_t)src | ((uint64_t)(src_info & 0xffu) << 32);
	uint64_t index;

	if (addr < ring_phys || addr > ring_phys + DTV_HDMIAUDIO_DMA_BYTES) {
		return -1;
	}
	index = (addr - ring_phys) / (DTV_HDMIAUDIO_CHANNELS * 4u);
	/* A read at the very end, before the channel reloads, still belongs to the old loop. */
	if (index == DTV_HDMIAUDIO_RING_FRAMES) {
		index = DTV_HDMIAUDIO_RING_FRAMES - 1u;
	}
	return (int)index;
}

/* ---- The feed through the DMA ------------------------------------------------------------------
 */

static void feed_put(uint32_t *ring, uint64_t frame, int16_t left, int16_t right,
		     uint8_t iec_code)
{
	uint32_t slot = (uint32_t)(frame % DTV_HDMIAUDIO_RING_FRAMES);

	ring[2u * slot] = dtv_hdmiaudio_subframe(left, slot, 0u, iec_code);
	ring[2u * slot + 1u] = dtv_hdmiaudio_subframe(right, slot, 1u, iec_code);
}

void dtv_hdmiaudio_feed_silence(uint32_t *ring, uint8_t iec_code)
{
	uint32_t i;

	for (i = 0u; i < DTV_HDMIAUDIO_RING_FRAMES; i++) {
		feed_put(ring, i, 0, 0, iec_code);
	}
}

void dtv_hdmiaudio_feed_begin(struct dtv_hdmiaudio_feed *f, uint32_t position)
{
	f->played = position;
	f->written = (uint64_t)position + DTV_HDMIAUDIO_FEED_MIN;
	f->cleared = position;
	f->dry = true;
}

void dtv_hdmiaudio_feed_step(struct dtv_hdmiaudio_feed *f, struct dtv_hdmiaudio_feed_step *out,
			     uint32_t *ring, struct dtv_hdmiaudio_ring_header *share,
			     uint32_t frames, uint32_t position, uint8_t iec_code)
{
	uint32_t was = (uint32_t)(f->played % DTV_HDMIAUDIO_RING_FRAMES);
	int16_t frame[2];
	uint64_t floor;

	memset(out, 0, sizeof(*out));
	out->advance = position >= was ? position - was : DTV_HDMIAUDIO_RING_FRAMES - was + position;
	if (out->advance > DTV_HDMIAUDIO_RING_FRAMES - DTV_HDMIAUDIO_FEED_BACK) {
		out->advance = 0u;
		out->back = true;
	}
	f->played += out->advance;
	/* Cleared before anything is written, so that a step nearly a turn late cannot clear what
	 * it has just queued. */
	for (; f->cleared + DTV_HDMIAUDIO_FEED_KEEP < f->played; f->cleared++) {
		feed_put(ring, f->cleared, 0, 0, iec_code);
	}
	floor = f->played + DTV_HDMIAUDIO_FEED_MIN;
	if (f->written < floor) {
		out->underrun = !f->dry;
		out->silence = (uint32_t)(floor - f->written);
		f->written = floor;
		f->dry = true;
	}
	while (f->written < f->played + DTV_HDMIAUDIO_FEED_LEAD &&
	       dtv_hdmiaudio_ring_get(share, frames, frame)) {
		if (f->dry) {
			/* A stream begins: further ahead, for the plug-in's next write may be late. */
			uint64_t start = f->played + DTV_HDMIAUDIO_FEED_START;

			if (f->written < start) {
				out->silence += (uint32_t)(start - f->written);
				f->written = start;
			}
			f->dry = false;
		}
		feed_put(ring, f->written, frame[0], frame[1], iec_code);
		f->written++;
		out->fed++;
	}
}

/* ---- The probe --------------------------------------------------------------------------------
 */

int dtv_hdmiaudio_probe(const struct dtv_hdmiaudio_ops *ops, void *ctx, uint32_t rate_hz,
			int console)
{
	const struct dtv_hdmiaudio_rate *rate = dtv_hdmiaudio_rate(rate_hz);
	int picked = -1;
	uint32_t port;

	for (port = 0u; port < 2u; port++) {
		uint32_t hpd = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG);
		uint32_t sched = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_SCHEDULER);
		uint32_t pcfg =
		    ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG);
		uint32_t ref = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_REF);
		uint32_t post = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_POST);
		uint32_t vco = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_VCO);
		uint32_t pllcfg = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_PLLCFG);
		uint32_t wordsel = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_WORDSEL);
		uint32_t rmctl = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_CONTROL);
		uint32_t rmoff = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_OFFSET);
		uint32_t rmfmt = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_FORMAT);
		uint32_t tmds = dtv_hdmiaudio_tmds_hz(rmoff, vco, ref, post);
		uint32_t mai_ctl =
		    ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL);
		uint32_t mai_thr = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_THR);
		uint32_t mai_fmt = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_FMT);
		uint32_t mai_smp = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_SMP);
		uint32_t dma_cs = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS);
		uint32_t dma_cb = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB);
		uint32_t dma_dbg = ops->rd32(ctx, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_DEBUG);
		bool up = (hpd & 1u) != 0u && (sched & 2u) != 0u;

		ops->log(ctx,
			 "DtvHdmiAudio: HDMI%u link: hotplug=0x%08x scheduler=0x%08x "
			 "packet_config=0x%08x: %s\n",
			 port, hpd, sched, pcfg, up ? "up" : "down");
		ops->log(ctx,
			 "DtvHdmiAudio: HDMI%u PHY ref=0x%08x post=0x%08x vco=0x%08x "
			 "pllcfg=0x%08x wordsel=0x%08x RM control=0x%08x offset=0x%08x "
			 "format=0x%08x\n",
			 port, ref, post, vco, pllcfg, wordsel, rmctl, rmoff, rmfmt);
		if (tmds != 0u && rate != NULL) {
			ops->log(ctx,
				 "DtvHdmiAudio: HDMI%u TMDS %u Hz: %u Hz would use N=%u CTS=%u\n",
				 port, tmds, rate->hz, rate->n, dtv_hdmiaudio_cts(tmds, rate));
		} else {
			ops->log(ctx,
				 "DtvHdmiAudio: HDMI%u TMDS clock not derivable from these PHY/RM "
				 "values\n",
				 port);
		}
		ops->log(ctx,
			 "DtvHdmiAudio: HDMI%u MAI ctl=0x%08x thr=0x%08x fmt=0x%08x smp=0x%08x "
			 "DMA10 cs=0x%08x cb=0x%08x debug=0x%08x\n",
			 port, mai_ctl, mai_thr, mai_fmt, mai_smp, dma_cs, dma_cb, dma_dbg);
		if (up && (picked < 0 || (int)port == console)) {
			picked = (int)port;
		}
	}
	if (picked >= 0) {
		ops->log(ctx, "DtvHdmiAudio: HDMI%u carries the picture\n", (uint32_t)picked);
	} else {
		ops->log(ctx, "DtvHdmiAudio: no port's link checks pass\n");
	}
	return picked;
}

/* ---- The start and the stop -------------------------------------------------------------------
 */

int dtv_hdmiaudio_init(struct dtv_hdmiaudio_state *s, const struct dtv_hdmiaudio_ops *ops,
		       void *ctx, const struct dtv_hdmiaudio_config *cfg)
{
	uint32_t dreq;

	if (s == NULL || ops == NULL || ctx == NULL || cfg == NULL) {
		return DTV_HDMIAUDIO_EINVAL;
	}
	memset(s, 0, sizeof(*s));
	dreq = dtv_hdmiaudio_dreq(cfg->dmas);
	if (cfg->hvs_version != 0x53u && cfg->hvs_version != 0x54u) {
		ops->log(ctx, "DtvHdmiAudio: HVS revision 0x%02x is neither 0x53 nor 0x54\n",
			 cfg->hvs_version);
		return DTV_HDMIAUDIO_EINVAL;
	}
	if (dreq == 0u || dreq > 31u) {
		ops->log(ctx, "DtvHdmiAudio: dmas 0x%08x gives DREQ %u, outside 1..31\n", cfg->dmas,
			 dreq);
		return DTV_HDMIAUDIO_EINVAL;
	}
	if ((cfg->flags & ~DTV_HDMIAUDIO_CFG_FEED) != 0u) {
		ops->log(ctx, "DtvHdmiAudio: config flags 0x%08x are not known\n", cfg->flags);
		return DTV_HDMIAUDIO_EINVAL;
	}
	if ((cfg->flags & DTV_HDMIAUDIO_CFG_FEED) == 0u &&
	    (cfg->ring_phys == 0u || (cfg->ring_phys & 31u) != 0u)) {
		ops->log(ctx, "DtvHdmiAudio: the ring address is not 32-byte aligned\n");
		return DTV_HDMIAUDIO_EINVAL;
	}
	s->ops = ops;
	s->ctx = ctx;
	s->cfg = *cfg;
	s->dma_config = dma_cs_config(cfg->dmas);
	return DTV_HDMIAUDIO_OK;
}

int dtv_hdmiaudio_start(struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t rate_hz)
{
	const struct dtv_hdmiaudio_rate *rate;
	uint32_t hpd, sched, pcfg, cs, cb, mai, gate, mask;
	uint32_t ref, post, vco, pllcfg, wordsel, rmctl, rmoff, rmfmt;
	uint32_t tmds, cts, words[DTV_HDMIAUDIO_INFO_WORDS];
	uint32_t i;
	int rc = DTV_HDMIAUDIO_OK;

	if (s->running) {
		s->ops->log(s->ctx, "DtvHdmiAudio: start: already running\n");
		return DTV_HDMIAUDIO_EBUSY;
	}
	if (s->dma_stuck) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: the DMA channel is still stuck from a previous "
			    "stop\n");
		return DTV_HDMIAUDIO_EIO;
	}
	if (port > 1u) {
		return DTV_HDMIAUDIO_EINVAL;
	}
	rate = dtv_hdmiaudio_rate(rate_hz);
	if (rate == NULL) {
		s->ops->log(s->ctx, "DtvHdmiAudio: start: %u Hz is not in the rate table\n",
			    rate_hz);
		return DTV_HDMIAUDIO_EINVAL;
	}
	s->port = port;

	/* The link checks (study 1.2): the hot-plug and scheduler bits, the packet RAM on. */
	hpd = rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_HOTPLUG);
	sched = rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_SCHEDULER);
	if ((hpd & 1u) == 0u || (sched & 2u) == 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u link down (hotplug=0x%08x "
			    "scheduler=0x%08x): nothing written\n",
			    port, hpd, sched);
		return DTV_HDMIAUDIO_ENODEV;
	}
	pcfg = rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG);
	if ((pcfg & DTV_HDMI_PACKET_ENABLE) == 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u packet RAM disabled "
			    "(packet_config=0x%08x): nothing written\n",
			    port, pcfg);
		return DTV_HDMIAUDIO_ENODEV;
	}
	/* The DMA channel idle (study 1.8). */
	cs = rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS);
	cb = rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB);
	if (cb != 0u || (cs & (DTV_DMA_ACTIVE | DTV_DMA_OUTSTANDING | DTV_DMA_ERROR)) != 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: DMA10 busy (cs=0x%08x cb=0x%08x): nothing "
			    "written\n",
			    cs, cb);
		return DTV_HDMIAUDIO_EBUSY;
	}
	/* The TMDS clock from the live PHY/RM words (study 1.6). */
	rmctl = rd(s, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_CONTROL);
	rmoff = rd(s, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_OFFSET);
	rmfmt = rd(s, port, DTV_HDMIAUDIO_BLK_RM, DTV_RM_FORMAT);
	ref = rd(s, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_REF);
	post = rd(s, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_POST);
	vco = rd(s, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_VCO);
	pllcfg = rd(s, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_PLLCFG);
	wordsel = rd(s, port, DTV_HDMIAUDIO_BLK_PHY, DTV_PHY_WORDSEL);
	tmds = dtv_hdmiaudio_tmds_hz(rmoff, vco, ref, post);
	s->ops->log(s->ctx,
		    "DtvHdmiAudio: start: HDMI%u PHY ref=0x%08x post=0x%08x vco=0x%08x "
		    "pllcfg=0x%08x wordsel=0x%08x RM control=0x%08x offset=0x%08x "
		    "format=0x%08x TMDS %u Hz\n",
		    port, ref, post, vco, pllcfg, wordsel, rmctl, rmoff, rmfmt, tmds);
	if (tmds == 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u PHY/RM values refused: nothing "
			    "written\n",
			    port);
		return DTV_HDMIAUDIO_ENODEV;
	}
	cts = dtv_hdmiaudio_cts(tmds, rate);
	s->rate = rate;
	s->tmds_hz = tmds;
	s->cts = cts;

	/* The DVP audio clock ungate, active low (study 1.2). */
	gate = rd(s, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE);
	mask = 1u << (3u + port);
	s->ungated = (gate & mask) != 0u;
	if (s->ungated) {
		wr(s, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE, gate & ~mask);
	}
	/* The MAI idle guard (study 1.2). */
	mai = rd(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL);
	if ((mai & DTV_MAI_ENABLE) != 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u MAI already enabled (ctl=0x%08x)\n", port,
			    mai);
		rc = DTV_HDMIAUDIO_EBUSY;
		goto fail;
	}
	/* Take the audio InfoFrame slot 4, keeping the firmware's 9 words (study 1.5). */
	pcfg = rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG);
	if ((pcfg & DTV_HDMI_PACKET_ENABLE) == 0u) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u packet RAM disabled at the takeover\n",
			    port);
		rc = DTV_HDMIAUDIO_ENODEV;
		goto fail;
	}
	s->slot_was_enabled = (pcfg & DTV_HDMI_AUDIO_SLOT) != 0u;
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG, pcfg & ~DTV_HDMI_AUDIO_SLOT);
	if (!wait_bits(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS, DTV_HDMI_AUDIO_SLOT,
		       0u, DTV_WAIT_SLOT_TRIES, DTV_WAIT_SLOT_US)) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u audio InfoFrame slot did not go idle "
			    "(status=0x%08x)\n",
			    port, rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS));
		if (s->slot_was_enabled) {
			wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
			   rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) |
			       DTV_HDMI_AUDIO_SLOT);
		}
		rc = DTV_HDMIAUDIO_EIO;
		goto fail;
	}
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		s->fw_info[i] = rd(s, port, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u);
	}
	s->slot_taken = true;

	/* Configure the MAI and the HDMI audio packet, in Pectin's order (study 1.3). */
	wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_SMP, rate->mai_divider);
	wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, DTV_MAI_RESET_FLUSH_ERRORS);
	wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL, DTV_MAI_ENABLE_STEREO);
	wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_FMT,
	   (2u << 16) | ((uint32_t)rate->mai_code << 8));
	wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_MAI_THR,
	   s->cfg.hvs_version == 0x54u ? 0x08080e1cu : 0x10101c1cu);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_MAI_CONFIG, 0x0c000003u);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CHANNEL_MAP, 0x10u);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_AUDIO_PACKET, 0x21002003u);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, (1u << 24) | rate->n);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS0, cts);
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CTS1, cts);
	s->mai_configured = true;

	/* Our audio InfoFrame into the slot (study 1.5). */
	if (!wait_bits(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS, DTV_HDMI_AUDIO_SLOT,
		       0u, DTV_WAIT_SLOT_TRIES, DTV_WAIT_SLOT_US)) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u slot not idle before the InfoFrame\n",
			    port);
		rc = DTV_HDMIAUDIO_EIO;
		goto fail;
	}
	dtv_hdmiaudio_info_frame(words);
	for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
		wr(s, port, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u, words[i]);
	}
	wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
	   rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) | DTV_HDMI_AUDIO_SLOT);
	if (!wait_bits(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS, DTV_HDMI_AUDIO_SLOT,
		       DTV_HDMI_AUDIO_SLOT, DTV_WAIT_SLOT_TRIES, DTV_WAIT_SLOT_US)) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u audio InfoFrame did not start "
			    "(status=0x%08x)\n",
			    port, rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS));
		rc = DTV_HDMIAUDIO_EIO;
		goto fail;
	}

	/* DTV_HDMIAUDIO_CFG_FEED: the audio block is up exactly as above -- link checks,
	 * InfoFrame, N/CTS -- but the DMA channel is never armed, and the processor feeds the MAI
	 * FIFO from the shared ring instead (m27-hw-95). */
	if ((s->cfg.flags & DTV_HDMIAUDIO_CFG_FEED) != 0u) {
		s->running = true;
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: HDMI%u ready %u Hz stereo: TMDS %u Hz, N=%u CTS=%u; "
			    "the DMA stays idle, the processor feeds the MAI FIFO\n",
			    port, rate->hz, tmds, rate->n, cts);
		return DTV_HDMIAUDIO_OK;
	}

	/* Arm the DMA channel on the self-looping control block (study 1.7, 1.8). */
	wr(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB,
	   (uint32_t)((s->cfg.ring_phys + DTV_HDMIAUDIO_DMA_BYTES) >> 5));
	wr(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, s->dma_config | DTV_DMA_ACTIVE);
	s->dma_armed = true;
	if (!wait_bits(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, DTV_DMA_ERROR | DTV_DMA_ACTIVE,
		       DTV_DMA_ACTIVE, DTV_WAIT_DMA_TRIES, DTV_WAIT_DMA_US)) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: start: DMA10 did not go active (cs=0x%08x cb=0x%08x "
			    "debug=0x%08x)\n",
			    rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS),
			    rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB),
			    rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_DEBUG));
		rc = DTV_HDMIAUDIO_EIO;
		goto fail;
	}
	s->running = true;
	s->ops->log(s->ctx,
		    "DtvHdmiAudio: start: HDMI%u playing %u Hz stereo: TMDS %u Hz, N=%u CTS=%u\n",
		    port, rate->hz, tmds, rate->n, cts);
	return DTV_HDMIAUDIO_OK;

fail:
	s->ops->log(s->ctx, "DtvHdmiAudio: start: failed, undone\n");
	(void)dtv_hdmiaudio_stop(s);
	return rc;
}

int dtv_hdmiaudio_stop(struct dtv_hdmiaudio_state *s)
{
	uint32_t port = s->port;
	uint32_t i;
	int rc = DTV_HDMIAUDIO_OK;

	if (s->ops == NULL) {
		return DTV_HDMIAUDIO_OK;
	}
	/* Halt the DMA channel (study 1.8's stop). */
	if (s->dma_armed) {
		wr(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, s->dma_config); /* ACTIVE cleared */
		(void)wait_bits(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, DTV_DMA_OUTSTANDING, 0u,
				DTV_WAIT_DMA_TRIES, DTV_WAIT_DMA_US);
		wr(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CS, 3u << 8);
		wr(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_DEBUG,
		   rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_DEBUG) | DTV_DMA_RESET);
		if (!wait_bits(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB, 0xffffffffu, 0u,
			       DTV_WAIT_DMA_TRIES, DTV_WAIT_DMA_US)) {
			s->dma_stuck = true;
			s->ops->log(s->ctx,
				    "DtvHdmiAudio: stop: DMA10 did not reset (cb=0x%08x): the ring "
				    "stays pinned\n",
				    rd(s, port, DTV_HDMIAUDIO_BLK_DMA, DTV_DMA_CB));
			rc = DTV_HDMIAUDIO_EIO;
		}
		s->dma_armed = false;
	}
	/* The slot and the MAI, back to what the firmware had. */
	if (s->slot_taken) {
		wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
		   rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) &
		       ~DTV_HDMI_AUDIO_SLOT);
		if (s->mai_configured) {
			wr(s, port, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL,
			   DTV_MAI_RESET_FLUSH_ERRORS);
			wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_CRP, 1u << 25); /* ACR off */
			s->mai_configured = false;
		}
		if (wait_bits(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS,
			      DTV_HDMI_AUDIO_SLOT, 0u, DTV_WAIT_SLOT_TRIES, DTV_WAIT_SLOT_US)) {
			for (i = 0u; i < DTV_HDMIAUDIO_INFO_WORDS; i++) {
				wr(s, port, DTV_HDMIAUDIO_BLK_PACKET, DTV_PACKET_SLOT4 + i * 4u,
				   s->fw_info[i]);
			}
			if (s->slot_was_enabled) {
				wr(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG,
				   rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_CONFIG) |
				       DTV_HDMI_AUDIO_SLOT);
			}
		} else {
			s->ops->log(s->ctx,
				    "DtvHdmiAudio: stop: HDMI%u firmware InfoFrame not restored "
				    "(status=0x%08x)\n",
				    port,
				    rd(s, port, DTV_HDMIAUDIO_BLK_HDMI, DTV_HDMI_PACKET_STATUS));
			rc = DTV_HDMIAUDIO_EIO;
		}
		s->slot_taken = false;
	}
	/* The DVP gate, back as it was. */
	if (s->ungated) {
		wr(s, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE,
		   rd(s, port, DTV_HDMIAUDIO_BLK_DVP, DTV_DVP_GATE) | (1u << (3u + port)));
		s->ungated = false;
	}
	if (s->running) {
		s->ops->log(s->ctx,
			    "DtvHdmiAudio: stop: HDMI%u audio stopped, the firmware's words and "
			    "the DVP gate restored\n",
			    port);
	}
	s->running = false;
	return rc;
}
