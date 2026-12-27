/*
 * HDMI audio out of the BCM2712, in darwin-pi5: a core that puts a test tone on the HDMI port
 * whose link is up, and reaches the registers only through struct dtv_hdmiaudio_ops.
 *
 * See dtv_hdmiaudio.c for the hardware sequence and every citation.  The core is C11 with no
 * kernel header: the same file is built in the kext (by DtvHdmiAudio.cpp) and on the host over
 * a fake register file (tests/dtv_hdmiaudio_host.c).  It allocates nothing of its own, has no
 * floating point, no recursion and no VLA, and keeps its state in a struct the caller owns.
 *
 * SAFE BY DESIGN: the driver is off without the boot argument dtvhdmiaudio= (the shell reads
 * it); the port is picked by the link checks and both ports' checks are logged; every wait is
 * bounded; and every failure of a start step is logged and undone by dtv_hdmiaudio_stop(),
 * which restores what the firmware had -- its 9 InfoFrame words, its slot-4 enable and the DVP
 * clock gate.
 */

#ifndef DTV_HDMIAUDIO_H
#define DTV_HDMIAUDIO_H

#include <stdbool.h>
#include <stdint.h>

#include "dtv_hdmiaudio_ring.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* The blocks the core reaches, one mapping each per port in the shell; the DVP clock and the
 * DMA channel are shared by the two ports.  The blocks' physical addresses are the shell's. */
enum dtv_hdmiaudio_blk {
	DTV_HDMIAUDIO_BLK_HDMI = 0, /* the HDMI core of the port */
	DTV_HDMIAUDIO_BLK_PHY,	    /* its TMDS PHY */
	DTV_HDMIAUDIO_BLK_RM,	    /* its rate manager */
	DTV_HDMIAUDIO_BLK_PACKET,   /* its packet RAM */
	DTV_HDMIAUDIO_BLK_MAI,	    /* its audio MAI block */
	DTV_HDMIAUDIO_BLK_DVP,	    /* the DVP clock gate, shared */
	DTV_HDMIAUDIO_BLK_DMA,	    /* DMA40 channel 10, shared */
	DTV_HDMIAUDIO_BLK_COUNT
};

/* The ring: 64 IEC 60958 blocks of 192 frames, stereo, one 32-bit subframe a channel (Pectin
 * hdmi_audio_format.hpp:8-11).  48 samples -- one period of the 1 kHz tone at 48 kHz -- divide
 * the ring exactly (256 periods), and so do the 192-frame channel-status blocks (64). */
#define DTV_HDMIAUDIO_BLOCK_FRAMES 192u
#define DTV_HDMIAUDIO_RING_FRAMES (64u * DTV_HDMIAUDIO_BLOCK_FRAMES)
#define DTV_HDMIAUDIO_CHANNELS 2u
#define DTV_HDMIAUDIO_DMA_BYTES (DTV_HDMIAUDIO_RING_FRAMES * DTV_HDMIAUDIO_CHANNELS * 4u)
#define DTV_HDMIAUDIO_INFO_WORDS 9u /* the audio InfoFrame: slot 4 is 9 words (stride 0x24) */

/* The registers the shell reads itself while the tone plays (all the others are private to
 * dtv_hdmiaudio.c): the DMA channel's live source address and the MAI control word. */
#define DTV_HDMIAUDIO_DMA_SRC 0x14u
#define DTV_HDMIAUDIO_DMA_SRCINFO 0x18u
#define DTV_HDMIAUDIO_MAI_CTL 0x00u
/* The MAI FIFO, for the feed mode (dtvhdmiaudio=3) only: one 32-bit IEC 60958 subframe a
 * write to MAI+0x0c, and MAI_CTL's bit 11 = FIFO full, bit 10 = empty (m27-hw-95/96: the
 * processor fed the FIFO at 0x0c whenever bit 11 was clear and the PiKVM recorded the tone). */
#define DTV_HDMIAUDIO_MAI_DATA 0x0cu
#define DTV_HDMIAUDIO_MAI_EMPTY (1u << 10)
#define DTV_HDMIAUDIO_MAI_FULL (1u << 11)

/*
 * What the core needs of the board.  rd32 and wr32 take the port (0 = HDMI0, 1 = HDMI1; the
 * shared blocks ignore it), a block of enum dtv_hdmiaudio_blk and a byte offset in it.
 * delay_us blocks at least that long.  None of them is called from a hard interrupt.  The log
 * lines the core writes already begin with "DtvHdmiAudio: ".
 */
struct dtv_hdmiaudio_ops {
	uint32_t (*rd32)(void *ctx, uint32_t port, uint32_t blk, uint32_t off);
	void (*wr32)(void *ctx, uint32_t port, uint32_t blk, uint32_t off, uint32_t val);
	void (*delay_us)(void *ctx, uint32_t us);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* One sample rate of the short table: 48 kHz is what the driver uses; 44.1 and 32 kHz are
 * Pectin's other integer-N rates (hdmi_audio_format.hpp:26-34). */
struct dtv_hdmiaudio_rate {
	uint32_t hz;
	uint32_t n;	      /* the ACR N of HDMI */
	uint32_t mai_divider; /* MAI+0x10, from the 108 MHz MAI clock */
	uint8_t mai_code;     /* MAI+0x08 bits 15:8 */
	uint8_t iec_code;     /* IEC 60958 channel-status byte 3 */
};

/* What the shell hands the core once, for the port it picked. */
#define DTV_HDMIAUDIO_CFG_FEED 1u /* dtvhdmiaudio=3 with dtvhdmiaudio_feed=1: start() brings the
				     audio block up as usual but never arms the DMA channel, and
				     the processor feeds the MAI FIFO from the shared ring */
struct dtv_hdmiaudio_config {
	uint32_t dmas;	      /* the port's dmas word in the firmware's device tree */
	uint32_t hvs_version; /* the HVS revision byte, 0x53 or 0x54: the MAI thresholds */
	uint64_t ring_phys;   /* the CPU physical address of the ring; the 32-byte control block
				  follows it at +DTV_HDMIAUDIO_DMA_BYTES.  Unused, and may be 0,
				  under DTV_HDMIAUDIO_CFG_FEED */
	uint32_t flags;	      /* DTV_HDMIAUDIO_CFG_* */
};

/* The DMA40 control block, 32 bytes (Pectin hdmi_audio_format.hpp:127-149). */
struct dtv_hdmiaudio_dma_cb {
	uint32_t transfer_info, source, source_info, dest, dest_info, length, next, reserved;
};

struct dtv_hdmiaudio_state {
	const struct dtv_hdmiaudio_ops *ops;
	void *ctx;
	struct dtv_hdmiaudio_config cfg;
	uint32_t port;	     /* the port start() ran on */
	uint32_t dma_config; /* the CS flags derived from cfg.dmas */
	const struct dtv_hdmiaudio_rate *rate;
	uint32_t tmds_hz;
	uint32_t cts;
	bool running;
	bool ungated;	       /* start() cleared the DVP gate bit */
	bool slot_taken;       /* slot 4 was parked and the firmware's 9 words saved */
	bool slot_was_enabled; /* the firmware had slot 4 enabled */
	bool mai_configured;   /* the MAI and the HDMI audio packet were configured */
	bool dma_armed;	       /* the DMA channel was armed */
	bool dma_stuck;	       /* the DMA reset timed out: the ring must stay pinned */
	uint32_t fw_info[DTV_HDMIAUDIO_INFO_WORDS];
};

/* ---- Pure functions, each tested on the host ------------------------------------------------- */

/* The TMDS clock from the PHY/RM register values, or 0 when Pectin refuses them
 * (hdmi_audio_format.hpp:43-53); the arguments are the raw register words. */
uint32_t dtv_hdmiaudio_tmds_hz(uint32_t rm_offset, uint32_t phy_vco, uint32_t phy_ref,
			       uint32_t phy_post);

/* The rate of the table, or NULL. */
const struct dtv_hdmiaudio_rate *dtv_hdmiaudio_rate(uint32_t hz);

/* CTS = floor((tmds_hz * N + 64 * fs) / (128 * fs)) (hdmi_audio_format.hpp:55-58). */
uint32_t dtv_hdmiaudio_cts(uint32_t tmds_hz, const struct dtv_hdmiaudio_rate *rate);

/* One IEC 60958 subframe word for a 16-bit sample: the preamble B/M/W, the channel-status bit
 * of the 192-frame block, even parity over bits 31:4 (hdmi_audio_format.hpp:101-116). */
uint32_t dtv_hdmiaudio_subframe(int16_t sample, uint32_t frame, uint32_t channel, uint8_t iec_code);

/* The 9 words of the stereo audio InfoFrame (hdmi_audio_format.hpp:122-125). */
void dtv_hdmiaudio_info_frame(uint32_t words[DTV_HDMIAUDIO_INFO_WORDS]);

/* The dmas word of a port (0 or 1) on the chip an HVS revision byte names, 0 for any other.  The
 * stepping moved the DREQs: 10 and 17 on C0/C1 (0x53), 12 and 13 on D0 (0x54), as
 * bcm2712-rpi.dtsi and bcm2712d0-rpi-5-b.dts of the Raspberry Pi kernel state. */
uint32_t dtv_hdmiaudio_dmas(uint32_t port, uint32_t hvs_version);

/* The DREQ of a port, the low 5 bits of its dmas word. */
uint32_t dtv_hdmiaudio_dreq(uint32_t dmas);

/* The self-looping DMA40 control block; false when the addresses or the DREQ are refused
 * (hdmi_audio_format.hpp:132-149).  samples is the ring, block the control block itself. */
bool dtv_hdmiaudio_dma_cb(struct dtv_hdmiaudio_dma_cb *cb, uint64_t samples, uint64_t block,
			  uint64_t fifo, uint32_t dreq);

/* The frame index in the ring the DMA is at, from the channel's SRC and SRC_INFO register
 * values; -1 when the address is outside the ring. */
int dtv_hdmiaudio_position(uint64_t ring_phys, uint32_t src, uint32_t src_info);

/* ---- The feed through the DMA (dtvhdmiaudio=3) ------------------------------------------------ */

/*
 * The DMA loops over its ring for as long as the audio block is up; what the ring holds is
 * silence but for the frames between the DMA and a write cursor ahead of it.  One step, every few
 * milliseconds, clears what the DMA has read and copies what the plug-in wrote, so a step that
 * comes late leaves silence and never plays old sound again.  The leads are in frames: a stream
 * starts, or starts again after a gap, DTV_HDMIAUDIO_FEED_START ahead of the DMA (the ring's
 * header has it); MIN is the least a frame is written ahead, more than the DMA reads in advance (64
 * frames, m27-hw-93); LEAD is the most.
 */
#define DTV_HDMIAUDIO_FEED_MIN 240u
#define DTV_HDMIAUDIO_FEED_LEAD 4096u
#define DTV_HDMIAUDIO_FEED_KEEP 64u /* frames behind the DMA not cleared yet */
/* A position this little behind the last one is held, not taken for a whole turn of the ring: a
 * precaution, none was seen in 40 s of sound (m27-hw-108). */
#define DTV_HDMIAUDIO_FEED_BACK 512u

/* The counters are frames since the ring's slot 0, never wrapped: slot = counter mod the ring,
 * whose 64 blocks of 192 keep the channel status right at any slot. */
struct dtv_hdmiaudio_feed {
	uint64_t played;  /* where the DMA is */
	uint64_t written; /* the next frame to write */
	uint64_t cleared; /* the next frame to make silent again */
	bool dry;	  /* no sound is queued: the next one starts a stream */
};

struct dtv_hdmiaudio_feed_step {
	uint32_t advance; /* frames the DMA read since the last step */
	uint32_t fed;	  /* frames taken from the shared ring */
	uint32_t silence; /* frames skipped by the cursor: silence between two sounds */
	bool underrun;	  /* the sound queued ran out in this step */
	bool back;	  /* the position was behind the last one: held */
};

/* The whole ring silent: before the DMA starts, and when a feed stops. */
void dtv_hdmiaudio_feed_silence(uint32_t *ring, uint8_t iec_code);

/* A feed begins with the DMA at frame `position` of a silent ring. */
void dtv_hdmiaudio_feed_begin(struct dtv_hdmiaudio_feed *f, uint32_t position);

/* One step, the DMA at `position` (dtv_hdmiaudio_position); less than a turn of the
 * ring may pass between two.  `frames` is the shared ring's own capacity (dtv_hdmiaudio_ring_get). */
void dtv_hdmiaudio_feed_step(struct dtv_hdmiaudio_feed *f, struct dtv_hdmiaudio_feed_step *out,
			     uint32_t *ring, struct dtv_hdmiaudio_ring_header *share,
			     uint32_t frames, uint32_t position, uint8_t iec_code);

/* ---- The sequence -----------------------------------------------------------------------------
 */

/* Both ports' link checks and register state, logged; nothing is written.  Returns the port
 * whose link checks pass (the hot-plug and scheduler bits), or -1 when neither does.  When both
 * do, `console`, the port that shows the console's frame, or the first one when that is not
 * known (-1). */
int dtv_hdmiaudio_probe(const struct dtv_hdmiaudio_ops *ops, void *ctx, uint32_t rate_hz,
			int console);

/* Wire the state to the ops and validate the config; 0 or the negative of an errno. */
int dtv_hdmiaudio_init(struct dtv_hdmiaudio_state *s, const struct dtv_hdmiaudio_ops *ops,
		       void *ctx, const struct dtv_hdmiaudio_config *cfg);

/* The start sequence on a port; every failure is logged and undone by stop().  Under
 * DTV_HDMIAUDIO_CFG_FEED the sequence is the same but stops before the DMA arm: the channel
 * stays idle and the shell feeds the MAI FIFO itself. */
int dtv_hdmiaudio_start(struct dtv_hdmiaudio_state *s, uint32_t port, uint32_t rate_hz);

/* The reverse: halt the DMA, restore the firmware's InfoFrame words and slot enable, re-gate
 * the DVP clock.  Idempotent; safe after a failed start and safe to call twice. */
int dtv_hdmiaudio_stop(struct dtv_hdmiaudio_state *s);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HDMIAUDIO_H */
