/*
 * dtv_hevc_uapi.h: what a program asks of the HEVC decoder of BCM2712 (kexts/DtvGraphics/DtvHevc.cpp)
 * and what it is told.  The same file serves the kernel and tools/video/hevc.
 *
 * The connection is opened on the IOAccelerator of the Metal plug-in with the type
 * DTV_HEVC_CONNECT_TYPE: that is where Apple's Sandbox lets a program open one (ADR 0023).
 *
 * Buffers belong to the connection that made them: BUFFER makes one, whole host pages, zeroed; the
 * handle is the type given to IOConnectMapMemory64 (a cached mapping); FREE gives it back once no
 * session uses it.  A session names its frames and its bitstreams, and the kernel holds them until
 * CLOSE and the end of the last job.  Scratch memory, motion vectors, the copy of the commands and
 * the page tables are the kernel's and are never mapped into a program.
 *
 * Taken from Pectin (https://github.com/cosmo/pectin, MIT, commit 83945a2, drivers/video/hevc_uapi.h),
 * whose structures it keeps; the selectors and the buffers are ours.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_HEVC_UAPI_H
#define DTV_HEVC_UAPI_H

#include <stdint.h>

#ifdef __cplusplus
#define MH_ASSERT static_assert
extern "C" {
#else
#define MH_ASSERT _Static_assert
#endif

#define DTV_HEVC_CONNECT_TYPE 0x48455643u /* 'HEVC' */

enum {
	MH_VERSION = 1,
	MH_SEL_QUERY = 0,  /* in: -                       out: struct mh_caps */
	MH_SEL_BUFFER = 1, /* in: scalar bytes            out: scalar[0] handle, from 1 */
	MH_SEL_FREE = 2,   /* in: scalar handle */
	MH_SEL_SYNC = 3,   /* in: scalar handle, bytes    the CPU's lines go to memory */
	MH_SEL_OPEN = 4,   /* in: struct mh_open          out: scalar[0] session */
	MH_SEL_SUBMIT = 5, /* in: struct mh_job, commands out: scalar[0] serial */
	MH_SEL_WAIT = 6,   /* in: scalar session, serial, timeout_us  out: scalar[0] state, [1] us */
	MH_SEL_CLOSE = 7,  /* in: scalar session */
	MH_MAX_FRAMES = 20,
	MH_MAX_BITSTREAMS = 4,
	MH_MAX_REFS = 16,
	MH_MAX_FIFO = 8192,	     /* commands; a picture that needs more is refused */
	MH_MAX_BUFFERS = 32,	     /* of one connection */
	MH_BITSTREAM_BASE = 0x10000, /* the address the commands of a program count from */
};

enum mh_state { MH_PENDING = 0, MH_DONE = 1, MH_ERROR = 2, MH_TIMEOUT = 3, MH_DEAD = 4 };

struct mh_caps {
	uint32_t version;
	uint32_t available; /* 1: a picture can be taken now; 0 once the decoder was given up */
	uint32_t max_width, max_height, max_luma, max_depth;
	uint32_t max_sessions, reserved;
};

struct mh_open {
	uint32_t version, width, height, depth; /* the coded size, 8 or 10 bits */
	uint32_t frames, bitstreams;		/* how many of the handles below count */
	uint32_t frame_bo[MH_MAX_FRAMES];
	uint32_t bitstream_bo[MH_MAX_BITSTREAMS];
};

/* What the decoder is told of one picture, with no address and no register value. */
struct mh_job {
	uint32_t version, session;
	uint32_t bitstream, bitstream_bytes; /* an index into bitstream_bo, the bytes used */
	uint32_t fifo_entries;		     /* as many uint64_t follow this structure */
	int32_t poc;
	uint32_t config2, segments;
	uint32_t ref_long; /* a bit a reference */
	uint8_t frame, write_motion, has_collocated, collocated;
	uint8_t ref_count, log2_ctb, reserved[2];
	uint8_t ref_frame[MH_MAX_REFS];
	int32_t ref_poc[MH_MAX_REFS];
};

MH_ASSERT(sizeof(struct mh_caps) == 32, "caps");
MH_ASSERT(sizeof(struct mh_open) == 120, "open");
MH_ASSERT(sizeof(struct mh_job) == 124, "job");

#ifdef __cplusplus
}
#endif

#endif /* DTV_HEVC_UAPI_H */
