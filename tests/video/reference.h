/*
 * reference.h: a stream of the test and its reference: Apple's software decoder's pictures.
 *
 * The streams are made by ffmpeg and x265 (tests/test_hevc_user.py): 320x176 and 1920x1080, 8
 * and 10 bits, B frames, slices with wavefront, tiles, a conformance window, hvc1 and hev1.
 * tools/video/hevcread.c reads one; its SPS is parsed by the front end itself, so that the test
 * knows the coded size and the place of the visible picture; Apple's software decoder decodes
 * every sample once, and its pictures are what the decoder under test must give again.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef REFERENCE_H
#define REFERENCE_H

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stdint.h>

#include "host.h"

enum { MOST_SAMPLES = 4096 };

struct stream {
	const char *name;
	struct hevc_file *file;
	const struct hevc_track *track;
	CMVideoFormatDescriptionRef format;
	uint32_t coded_width, coded_height, depth; /* the SPS, as the front end reads it */
	uint16_t left, top; /* where the visible picture sits in the coded one */
	bool reference;	    /* Apple's software decoder gave every picture */
	bool hardware;	    /* the entry of the kernel's decoder takes it */
	uint32_t count;
	CVPixelBufferRef picture[MOST_SAMPLES]; /* the reference's */
	uint8_t md5[MOST_SAMPLES][16];
	int64_t pts[MOST_SAMPLES];
	uint32_t order[MOST_SAMPLES]; /* the order Apple's software decoder gave them */
	uint64_t hash[MOST_SAMPLES];  /* of what the engine copies into a bitstream buffer */
};
/* Reads the file, and what the front end says of it. */
bool reference_load(struct stream *s, const char *path);
void reference_unload(struct stream *s);
/* Decodes the stream with Apple's software decoder: every picture's MD5 and order, and the
 * pictures the stand-in will write. False when Apple has no decoder for it. */
bool reference_decode(struct stream *s);
/* The sample shown at a time, or -1. */
int64_t reference_index_of(const struct stream *s, CMTime pts);

#endif /* REFERENCE_H */
