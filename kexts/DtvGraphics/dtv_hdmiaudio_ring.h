/*
 * dtv_hdmiaudio_ring.h: the ring DtvHdmiAudio (dtvhdmiaudio=3, "feed") shares with the Core
 * Audio plug-in tools/audio/hdmi -- a header of five uint32 words, then `frames` stereo int16
 * frames.  The plug-in is the producer (it writes the mixed samples), the kernel's feed loop
 * is the consumer (it builds the IEC 60958 subframes and writes them to the MAI FIFO).
 *
 * Both sides reach the ring only through the static inline functions here, so the two cannot
 * drift apart; tests/dtv_hdmiaudio_host.c exercises them on the host (wrap, full, empty, the
 * float-to-int16 clamp).  Plain C11, no kernel header: the same file compiles in the kext
 * (C++, KERNEL defined), in the plug-in and in the host test.
 *
 * The indices are free-running uint32 counters, NOT positions mod `frames`: the used count is
 * write_index - read_index, which stays exact across the 2^32 wrap because `frames` is a power
 * of two (8192 = 2^13 divides 2^32, so slot = index & (frames - 1) is seamless there too), and
 * full (used == frames) never looks like empty (used == 0).  Each side writes only its own
 * index; a fence orders the samples against the index, the indices themselves being aligned
 * 32-bit words, read and written atomically on the arm64.
 *
 * The producer never moves read_index and never overruns: when the ring is full it writes
 * nothing and the caller counts the skipped frames.  The consumer feeds silence when the ring
 * is empty (write_index == read_index).
 */

#ifndef DTV_HDMIAUDIO_RING_H
#define DTV_HDMIAUDIO_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define DTV_HDMIAUDIO_RING_MAGIC 0x48444d49u /* "HDMI" */
#define DTV_HDMIAUDIO_FEED_FRAMES 8192u	     /* stereo frames, ~170 ms at 48 kHz; a power of two */
/* How far ahead of the DMA a stream starts, in frames: 20 ms, what a late plug-in may use up, and
 * so the latency the plug-in tells Core Audio. */
#define DTV_HDMIAUDIO_FEED_START 960u

struct dtv_hdmiaudio_ring_header {
	uint32_t magic;
	uint32_t frames;	       /* capacity in stereo frames, a power of two */
	volatile uint32_t write_index; /* the producer's: frames written, free-running */
	volatile uint32_t read_index;  /* the consumer's: frames taken, free-running */
	volatile uint32_t playing;     /* non-zero while the consumer feeds the MAI */
};

/* The samples follow the header immediately: frames * 2 int16 (left, right). */
#define DTV_HDMIAUDIO_RING_BYTES(frames)                                                           \
	(sizeof(struct dtv_hdmiaudio_ring_header) + (frames) * 2u * sizeof(int16_t))

static inline int16_t *dtv_hdmiaudio_ring_samples(struct dtv_hdmiaudio_ring_header *h)
{
	return (int16_t *)((unsigned char *)h + sizeof(*h));
}

static inline const int16_t *
dtv_hdmiaudio_ring_samples_read(const struct dtv_hdmiaudio_ring_header *h)
{
	return (const int16_t *)((const unsigned char *)h + sizeof(*h));
}

/* Whether the header is one this file knows: the magic and a power-of-two capacity. */
static inline bool dtv_hdmiaudio_ring_ok(const struct dtv_hdmiaudio_ring_header *h)
{
	return h->magic == DTV_HDMIAUDIO_RING_MAGIC && h->frames != 0u &&
	       (h->frames & (h->frames - 1u)) == 0u;
}

/* The kernel, once, before anyone maps the ring. */
static inline void dtv_hdmiaudio_ring_init(struct dtv_hdmiaudio_ring_header *h, uint32_t frames)
{
	h->magic = DTV_HDMIAUDIO_RING_MAGIC;
	h->frames = frames;
	h->write_index = 0u;
	h->read_index = 0u;
	h->playing = 0u;
}

/* The frames waiting: write - read, exact across the wrap. */
static inline uint32_t dtv_hdmiaudio_ring_used(const struct dtv_hdmiaudio_ring_header *h)
{
	return h->write_index - h->read_index;
}

/* The producer (the plug-in): copy up to `count` stereo frames from `src` into the ring,
 * wrapping.  Never overruns: at most the free space is written -- when the ring is full,
 * nothing is -- and the return value says how many went in, so the caller can count the
 * skipped frames. */
static inline uint32_t dtv_hdmiaudio_ring_put(struct dtv_hdmiaudio_ring_header *h,
					      const int16_t *src, uint32_t count)
{
	uint32_t frames = h->frames;
	uint32_t read, write, used, space, n, i;
	int16_t *dst;

	if (frames == 0u || (frames & (frames - 1u)) != 0u) {
		return 0u;
	}
	read = h->read_index;
	write = h->write_index;
	atomic_thread_fence(
	    memory_order_acq_rel); /* the consumer's reads of these slots are done */
	used = write - read;
	space = used < frames ? frames - used : 0u;
	n = count < space ? count : space;
	dst = dtv_hdmiaudio_ring_samples(h);
	for (i = 0u; i < n; i++) {
		uint32_t slot = (write + i) & (frames - 1u);

		dst[2u * slot] = src[2u * i];
		dst[2u * slot + 1u] = src[2u * i + 1u];
	}
	atomic_thread_fence(memory_order_release); /* the samples before the index */
	h->write_index = write + n;
	return n;
}

/* The consumer (the kernel's feed loop): take the next stereo frame into `out` and advance.
 * False when the ring is empty -- the caller feeds silence then. */
static inline bool dtv_hdmiaudio_ring_get(struct dtv_hdmiaudio_ring_header *h, uint32_t frames,
					  int16_t out[2])
{
	/* `frames` is the consumer's own capacity, never h->frames: the header is in memory the
	 * producer (a user process) can write, and a capacity read from it would let it steer the
	 * kernel's reads past the ring. */
	uint32_t write, read, slot;
	const int16_t *src;

	if (frames == 0u || (frames & (frames - 1u)) != 0u) {
		return false;
	}
	write = h->write_index;
	read = h->read_index;
	if (write == read || write - read > frames) {
		return false; /* empty, or a corrupt pair of indices: silence either way */
	}
	atomic_thread_fence(
	    memory_order_acq_rel); /* the producer's writes of the frame are visible */
	slot = read & (frames - 1u);
	src = dtv_hdmiaudio_ring_samples_read(h);
	out[0] = src[2u * slot];
	out[1] = src[2u * slot + 1u];
	atomic_thread_fence(memory_order_release); /* the frame is read before the slot is freed */
	h->read_index = read + 1u;
	return true;
}

#if !defined(KERNEL)
/* User space only: the plug-in's float sample to the ring's int16, clamped to [-1, 1] and
 * scaled by 32768.  The kernel never converts -- it reads the int16 frames the plug-in
 * wrote -- so no float is compiled into the kext.  NaN fails both comparisons and lands on
 * -32768, never on an out-of-range float-to-int cast. */
static inline int16_t dtv_hdmiaudio_ring_clip(float sample)
{
	if (sample >= 1.0f) {
		return 32767;
	}
	if (sample > -1.0f) {
		return (int16_t)(sample * 32768.0f);
	}
	return -32768;
}

/* User space only: `frames` interleaved stereo frames to int16 with the gain going from `from`
 * to `to` in a straight line over them, so a moved volume makes no click.  The last frame has
 * the whole of `to`.  A gain of 1 on both ends leaves every sample as ring_clip gives it. */
static inline void dtv_hdmiaudio_ring_mix(int16_t *pcm, const float *mix, uint32_t frames,
					  float from, float to)
{
	uint32_t i;

	for (i = 0u; i < frames; i++) {
		float gain = i + 1u == frames
				 ? to
				 : from + (to - from) * ((float)(i + 1u) / (float)frames);

		pcm[2u * i] = dtv_hdmiaudio_ring_clip(mix[2u * i] * gain);
		pcm[2u * i + 1u] = dtv_hdmiaudio_ring_clip(mix[2u * i + 1u] * gain);
	}
}
#endif /* !KERNEL */

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HDMIAUDIO_RING_H */
