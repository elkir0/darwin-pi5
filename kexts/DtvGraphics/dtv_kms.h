/*
 * dtv_kms.h: an HDMI port of BCM2712 driven by us from the pixels to the wires, for a second
 * screen: the port that the firmware left dark.  The other port, its HVS channel, its pixel valve
 * and its signal are the firmware's and dtv_hvs.c's: NOTHING of theirs is ever written here.
 *
 * C11 with no kernel header, no allocation, no floating point; the registers are reached through
 * struct dtv_kms_ops alone: built in the kext (DtvScreen.cpp) and on the host over a fake chip
 * (tests/kms_host.c).  The caller serializes the calls, from a thread that may sleep, but for
 * dtv_kms_arm, _running, _free and _beam, which only read or write a register or two.
 *
 * After Pectin (MIT, Copyright (c) 2026 pectin contributors), read at 8faf196: drivers/display/.
 * See dtv_kms.c for the sources of each step.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_KMS_H
#define DTV_KMS_H

#include "dtv_timings.h"

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Return codes: 0, or the negative of a Darwin errno. */
#define DTV_KMS_OK 0
#define DTV_KMS_EIO (-5)	/* a step did not end as it must; the port was put back dark */
#define DTV_KMS_ENXIO (-6)	/* no monitor */
#define DTV_KMS_EBUSY (-16)	/* the port is lit already, and not by us */
#define DTV_KMS_EINVAL (-22)
#define DTV_KMS_ENOTSUP (-45)	/* not the chip, or not the state of it, that this core knows */
#define DTV_KMS_ETIMEDOUT (-60)

/* The register blocks, that the shell maps.  Those of a port are the ones of dtv_kms.port. */
enum dtv_kms_bank {
	DTV_KMS_HVS,	  /* 0x10_7c580000, 0x1a000: shared */
	DTV_KMS_HD,	  /* 0x10_7c720000, 0x100: shared */
	DTV_KMS_DVP_CLK,  /* 0x10_7c700000, 0x10: shared */
	DTV_KMS_HDMI,	  /* 0x10_7c701400 or 0x10_7c706400, 0x300 */
	DTV_KMS_DVP,	  /* 0x10_7c701000 or 0x10_7c706000, 0x200 */
	DTV_KMS_PHY,	  /* 0x10_7c701d00 or 0x10_7c706d00, 0x300 */
	DTV_KMS_RM,	  /* 0x10_7c702000 or 0x10_7c707000, 0x80 */
	DTV_KMS_PACKET,	  /* 0x10_7c703800 or 0x10_7c708800, 0x200 */
	DTV_KMS_CSC,	  /* 0x10_7c700100 or 0x10_7c700180, 0x80 */
	DTV_KMS_PV,	  /* 0x10_7c410000 or 0x10_7c411000, 0x100 */
	DTV_KMS_DDC,	  /* the port's I2C controller: see dtv_kms.c */
	DTV_KMS_BANKS,
};
/* The physical address and the size of a bank for a port; false when there is none. */
bool dtv_kms_bank_at(enum dtv_kms_bank bank, uint32_t port, uint64_t *phys, uint32_t *bytes);

struct dtv_kms_ops {
	uint32_t (*rd32)(void *ctx, enum dtv_kms_bank bank, uint32_t off);
	void (*wr32)(void *ctx, enum dtv_kms_bank bank, uint32_t off, uint32_t val);
	/* What was written to memory and to registers so far is seen before what follows. */
	void (*barrier)(void *ctx);
	void (*delay_us)(void *ctx, uint32_t us); /* at least; may sleep above 100 */
	uint64_t (*now_us)(void *ctx);
	/* The VideoCore firmware's clocks (13 M2MC, 14 pixel BVB, 16 DISP): the rate in use and the
	 * largest, in Hz, 0 when unknown; and set: 0 or an errno.  They are shared with the other
	 * port: this core only ever raises them, never above the largest. */
	uint32_t (*clock_get)(void *ctx, uint32_t id);
	uint32_t (*clock_max)(void *ctx, uint32_t id);
	int (*clock_set)(void *ctx, uint32_t id, uint32_t hz);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

#define DTV_KMS_BUFFERS 3u
#define DTV_KMS_NONE 0xffffffffu

/* What is kept between the calls; zeroed by the caller before dtv_kms_init. */
struct dtv_kms {
	const struct dtv_kms_ops *ops;
	void *ctx;
	uint32_t port;	   /* 0 or 1; its HVS channel and its pixel valve have the same number */
	uint32_t layout;   /* DTV_HVS_ID_C0 or DTV_HVS_ID_D0 (dtv_hvs.h) */
	bool on;	   /* the signal is ours and runs */
	bool foreign;	   /* the firmware lit it, and we have not darkened it yet */
	struct dtv_timing timing;
	struct dtv_timings_sink sink;
	uint32_t buffers;  /* how many lists are written */
	uint32_t pitch;
	uint32_t picture_w, picture_h; /* smaller than the signal: scaled to it by the HVS */
	uint32_t cob_first, cob_last;  /* our share of the HVS's line buffer */
	/*
	 * What to do when no range of the HVS's line buffer is left beside the shares of the
	 * channels that run.  False: dtv_kms_start refuses (ENOTSUP).  True: the buffer is given
	 * out anew to the three channels, as Pectin does at its first signal, UNDER the other
	 * port's running channel: its picture may break up.  The caller's to set, before or after
	 * dtv_kms_init.
	 */
	bool allow_cob_split;
	/* The caller's too: light the port with no monitor on it (the bench); the hot-plug line is
	 * then not asked, at the start nor at its end. */
	bool blind;

	/* The core's own. */
	bool ready;	  /* dtv_kms_init said yes */
	bool touched;	  /* blocks of the port were written, and it was not darkened since */
	bool scdc_on;	  /* the monitor may have been told to unscramble */
	bool lists;	  /* our lists were written: a head that names one is ours */
	uint32_t set;	  /* which of the three sets of lists is shown */
	uint64_t console; /* the frame that is never ours to touch */
};

/*
 * Looks, and writes nothing: the chip's layout, and that the frame at the physical address `console`,
 * which the firmware shows and dtv_hvs.c drives, is not on this port.  EBUSY when it is, ENOTSUP
 * for a chip or a state that this core does not know, with one line that says why.  A port that the
 * firmware lit with something else (its boot screen on a second monitor) is taken over: dark first,
 * at dtv_kms_start; it stays as it is until then.
 */
int dtv_kms_init(struct dtv_kms *k, const struct dtv_kms_ops *ops, void *ctx, uint32_t port,
		 uint64_t console);

/* Whether a monitor is there (the hot-plug line, as the port reads it). */
bool dtv_kms_connected(const struct dtv_kms *k);

/* The monitor's EDID over the port's own I2C (address 0x50, its segments too): how many blocks of
 * 128 bytes were read into out, at most max; a negative code when the first one does not come after
 * three tries.  A block whose checksum is wrong is read again, twice. */
int dtv_kms_edid(struct dtv_kms *k, uint8_t *out, uint32_t max);

/*
 * The signal on, showing buffer 0 of `count` (1 to DTV_KMS_BUFFERS) pictures of picture_w x picture_h,
 * pitch bytes a line, 32 bits a pixel (B, G, R, X in memory), at 40-bit physical addresses.  A
 * picture smaller than the signal is scaled to it, its aspect ratio kept, black around.  When the
 * port is on already the signal changes: dark first, then this.  Anything that fails leaves the
 * port dark (dtv_kms_stop) and says which step it was.
 *
 * ENXIO: the hot-plug line is low, before (nothing is lit) or at the end.  EINVAL: the port or the
 * monitor does not take the signal or the pictures.  ENOTSUP: the state of what the two ports share
 * leaves no room for this one (the line says what).  ETIMEDOUT: the port did not go dark, and its
 * former pictures may still be read.
 */
int dtv_kms_start(struct dtv_kms *k, const struct dtv_timing *timing,
		  const struct dtv_timings_sink *sink, const uint64_t *address, uint32_t count,
		  uint32_t pitch, uint32_t picture_w, uint32_t picture_h);

/* Dark, by the order that does not hang the chip (HD's enable bit is never cleared).  Idempotent.
 * A port that the firmware lit goes dark too.  Not 0: the pictures may still be read, their memory
 * must be kept. */
int dtv_kms_stop(struct dtv_kms *k);

/* Buffer i at the next frame: one write.  False when the signal is off or i is not one.  The caller
 * keeps it from running across a start or a stop: it would arm a list of the former signal. */
bool dtv_kms_arm(struct dtv_kms *k, uint32_t i);
uint32_t dtv_kms_running(const struct dtv_kms *k); /* the one scanned now, or DTV_KMS_NONE */
uint32_t dtv_kms_free(const struct dtv_kms *k);	   /* one neither scanned nor armed, or NONE */
/* The frames counted by the channel, modulo 64: it moves while the signal is alive. */
uint32_t dtv_kms_beam(const struct dtv_kms *k);

/* A few lines: the registers that say what the port does; whatever its state. */
void dtv_kms_report(const struct dtv_kms *k);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_KMS_H */
