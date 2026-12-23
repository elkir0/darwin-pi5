/*
 * hevcread.h: an MP4 or MOV file of HEVC as CoreMedia sample buffers, with CoreMedia alone.
 *
 * A program of the board should not need AVFoundation to read a file, and a test on a Mac loads
 * no framework beyond those it needs. The reader walks the sample tables of ISO/IEC 14496-12 (moov,
 * trak, mdia, stbl: stsd with its hvcC, stts, ctts, stss, stsc, stsz, stco or co64) over a mapping
 * of the file and gives each sample its times as a player would (the first edit of the track
 * applied), its bytes, and whether it can be decoded alone.
 *
 * It does not read a fragmented file (moof), a track whose sample description changes, a stz2
 * table, or a QuickTime file whose chunk offsets count from a first atom that is not the start of
 * the file. A damaged table is refused, never read past.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HEVCREAD_H
#define HEVCREAD_H

#include <CoreMedia/CoreMedia.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct hevc_file;

enum hevc_read_status {
	HEVC_READ_OK = 0,
	HEVC_READ_NO_FILE,	/* not opened, empty, or not a file of boxes */
	HEVC_READ_NOT_READABLE, /* fragmented, changing, or with damaged or unsupported tables */
	HEVC_READ_NO_HEVC,	/* no track of hvc1 or hev1 */
	HEVC_READ_MEMORY,
	HEVC_READ_ARGUMENT, /* no such sample */
	HEVC_READ_STATUS_COUNT
};

const char *hevc_read_text(enum hevc_read_status status);

/* What the file says of its track. */
struct hevc_track {
	FourCharCode entry;	/* 'hvc1' or 'hev1' */
	int32_t timescale;	/* units of a second of the track's media time */
	uint8_t depth;		/* luma bits the hvcC declares: 8, 10, or 0 when it says nothing */
	CMItemCount samples;	/* in decode order */
	CMTime duration;	/* of the track, on its timeline */
	CMTime frame_duration;	/* of a sample, media time; invalid when they differ */
	uint32_t width, height; /* the sample description's: the muxer's word, not the decoder's */
};

enum hevc_read_status hevc_file_open(const char *path, struct hevc_file **out);
void hevc_file_close(struct hevc_file *f);

const struct hevc_track *hevc_file_track(const struct hevc_file *f);
/* Borrowed, as long as the file is open. */
CMVideoFormatDescriptionRef hevc_file_format(const struct hevc_file *f);

/* Sample at, from 0 in decode order. data and size: its bytes, NAL units with a four-byte length,
 * in the mapping of the file (valid while it is open). pts and dts: on the track's timeline, and
 * dts is invalid when it equals pts. sync: it can be decoded alone. */
enum hevc_read_status hevc_file_sample(const struct hevc_file *f, CMItemCount at,
				       const uint8_t **data, size_t *size, CMTime *pts, CMTime *dts,
				       bool *sync);

/* The same, copied into a sample buffer that VTDecompressionSessionDecodeFrame takes: the caller
 * releases it. A sample that cannot be decoded alone carries kCMSampleAttachmentKey_NotSync. */
enum hevc_read_status hevc_file_sample_buffer(const struct hevc_file *f, CMItemCount at,
					      CFAllocatorRef allocator, CMSampleBufferRef *out);

#ifdef __cplusplus
}
#endif

#endif /* HEVCREAD_H */
