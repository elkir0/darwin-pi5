/*
 * standin.h: the kernel's HEVC service, in the process of a test.
 *
 * kern_dtv.c asks ten functions of IOKit. Here they are ours: the harness links no IOKit, so the
 * layer that talks to the kernel runs against this table instead of the kernel, as it will
 * against kexts/DtvGraphics/DtvHevc.cpp on the board. Every argument is checked against
 * kexts/DtvGraphics/dtv_hevc_uapi.h, a submitted job must name frames its session made and a
 * bitstream the CPU made current, and a job "decodes" by writing the picture Apple's software
 * decoder gave for the same sample into its frame, in the SAND columns of the decoder.
 *
 * Faults come as the kernel would give them: MH_ERROR on one job, a job that is never answered,
 * a decoder that dies (MH_DEAD).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef STANDIN_H
#define STANDIN_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum standin_fault { ST_NONE, ST_ERROR, ST_HANG, ST_DEAD };

struct standin_setup {
	bool present;	  /* the service is published: without it IOServiceMatching finds nothing */
	bool refuse_open; /* published, and the open is refused: what a Sandbox does */
	enum standin_fault fault;
	uint32_t fault_job; /* the first job the fault meets, from 0 */
	uint32_t delay_us;  /* a job's time before its picture is written */
};

/* Before the first connection. */
void standin_setup(const struct standin_setup *setup);

uint64_t standin_hash(const uint8_t *data, size_t size);
/* A sample's picture: what a job whose bitstream hashes to hash will write into its frame, at
 * (left, top) of the coded picture. The buffer is kept. */
bool standin_picture(uint64_t hash, CVPixelBufferRef picture, uint16_t left, uint16_t top);

/* Answers the jobs that were never answered (MH_ERROR), as a decoder that recovers would. */
void standin_finish_hangs(void);

struct standin_counts {
	uint32_t matches, opens, refused, buffers, frees, syncs, submits, waits, closes;
	uint64_t sync_bytes; /* the CPU cache asked to be made current, over the syncs */
	uint64_t bitstream_bytes, frame_bytes; /* of them: of bitstreams, of frames */
	uint32_t done, errors, dead, pending, hung;
	uint32_t violations; /* an argument the interface does not allow, or a frame a job may not
				name */
	uint32_t jobs;	     /* submitted, for the fault's count */
	uint64_t decode_us;  /* the jobs' time, from submit to answer */
};
struct standin_counts standin_counts(void);

/* Every argument was allowed, nothing is left: no buffer, no session, no job, no picture held
 * by the kernel. False, and a line, otherwise. */
bool standin_quiet(void);

/* Lets the thread go and frees everything: at the very end. */
void standin_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* STANDIN_H */
