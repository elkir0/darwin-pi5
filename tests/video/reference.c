/*
 * reference.c: a stream of the test and its reference (reference.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "reference.h"
#include "hevcfe.h"
#include "hevcread.h"
#include "picture_md5.h"
#include "standin.h"

#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The first SPS that a PPS refers to, as the front end parses the hvcC of the file: what its
 * decoder is opened for, and where the visible picture sits. */
static bool describe(struct stream *s)
{
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(
	    s->format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef hvcc = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID()
			     ? CFDictionaryGetValue(atoms, CFSTR("hvcC"))
			     : NULL;
	struct hfe_decoder *fe = calloc(1, sizeof *fe);
	const uint8_t *data;
	size_t size, at = 23;
	unsigned arrays;
	bool good = false;

	if (!fe || !hvcc || CFGetTypeID(hvcc) != CFDataGetTypeID())
		goto out;
	data = CFDataGetBytePtr(hvcc);
	size = (size_t)CFDataGetLength(hvcc);
	if (size < 23 || data[0] != 1)
		goto out;
	arrays = data[22];
	hfe_init(fe, &(struct hfe_config){.slots = 1, .max_level_idc = 186});
	while (arrays--) {
		unsigned left;

		if (size - at < 3)
			goto out;
		left = (unsigned)data[at + 1] << 8 | data[at + 2];
		at += 3;
		while (left--) {
			size_t n;

			if (size - at < 2)
				goto out;
			n = (size_t)data[at] << 8 | data[at + 1];
			at += 2;
			if (n > size - at)
				goto out;
			if (n >= 2) {
				unsigned type = data[at] >> 1 & 63;

				if (type >= 32 && type <= 34 &&
				    hfe_nal(fe, data + at, n, 0, 0) > HFE_SKIPPED)
					goto out;
			}
			at += n;
		}
	}
	for (unsigned p = 0; p < 64 && !good; p++) {
		const struct hfe_pps *pps = &fe->pps[p];
		const struct hfe_sps *sps = &fe->sps[pps->sps_id];

		if (!pps->valid || !sps->valid)
			continue;
		s->coded_width = sps->width;
		s->coded_height = sps->height;
		s->depth = sps->depth_luma;
		s->left = (uint16_t)sps->crop[0];
		s->top = (uint16_t)sps->crop[2];
		good = true;
	}
out:
	free(fe);
	return good;
}

/* What the engine copies into a bitstream buffer: the VCL NAL units of a sample without their
 * lengths (engine.c, slice()). Its hash tells the stand-in which picture a job decodes. */
static uint64_t sample_hash(const uint8_t *data, size_t size, unsigned length, bool *whole)
{
	uint64_t hash = 0xcbf29ce484222325;
	size_t at = 0;

	*whole = true;
	while (at < size) {
		size_t n = 0;

		if (size - at < length) {
			*whole = false;
			break;
		}
		for (unsigned i = 0; i < length; i++)
			n = n << 8 | data[at++];
		if (n < 2 || n > size - at) {
			*whole = false;
			break;
		}
		if ((data[at] >> 1 & 63) < 32)
			for (size_t i = 0; i < n; i++)
				hash = (hash ^ data[at + i]) * 0x100000001b3;
		at += n;
	}
	return hash;
}

bool reference_load(struct stream *s, const char *path)
{
	enum hevc_read_status r;

	memset(s, 0, sizeof *s);
	s->name = path;
	r = hevc_file_open(path, &s->file);
	if (r) {
		printf("session_host: %s: %s\n", path, hevc_read_text(r));
		return false;
	}
	s->track = hevc_file_track(s->file);
	s->format = hevc_file_format(s->file);
	if (!s->track || !s->format || s->track->samples > MOST_SAMPLES) {
		printf("session_host: %s: no track\n", path);
		return false;
	}
	/* A stream the front end refuses (12 bits, 4:4:4) has no SPS of ours: the decoder must
	 * refuse it too. */
	if (!describe(s))
		printf("session_host: %s: the front end refuses its SPS\n", path);
	s->count = (uint32_t)s->track->samples;
	s->hardware = s->track->entry == 'hvc1';
	for (uint32_t i = 0; i < s->count; i++) {
		const uint8_t *data;
		size_t size;
		CMTime pts, dts;
		bool sync, whole;

		if (hevc_file_sample(s->file, (CMItemCount)i, &data, &size, &pts, &dts, &sync))
			return false;
		s->pts[i] = pts.value;
		s->hash[i] = sample_hash(data, size, 4, &whole);
		if (!whole) {
			printf("session_host: %s: sample %u is not whole NAL units\n", path, i);
			return false;
		}
	}
	{
		char entry[5];

		printf("session_host: %s: %s, %u samples, coded %ux%u of %u bits, visible from "
		       "%u,%u\n",
		       path, fourcc(s->track->entry, entry), s->count, s->coded_width,
		       s->coded_height, s->depth, s->left, s->top);
	}
	return true;
}

void reference_unload(struct stream *s)
{
	for (uint32_t i = 0; i < s->count; i++)
		if (s->picture[i])
			CFRelease(s->picture[i]);
	if (s->file)
		hevc_file_close(s->file);
}
/* ---- the reference ------------------------------------------------------------------------------
 */

struct referencing {
	struct stream *s;
	pthread_mutex_t lock;
	uint32_t count, failed;
};

int64_t reference_index_of(const struct stream *s, CMTime pts)
{
	for (uint32_t i = 0; i < s->count; i++)
		if (s->pts[i] == pts.value && pts.timescale == s->track->timescale)
			return i;
	return -1;
}

static void referenced(void *context, void *token, OSStatus status, VTDecodeInfoFlags info,
		       CVImageBufferRef image, CMTime pts, CMTime duration)
{
	struct referencing *r = context;
	struct md5 one;

	(void)token;
	(void)info;
	(void)duration;
	pthread_mutex_lock(&r->lock);
	if (status == noErr && image) {
		int64_t i = reference_index_of(r->s, pts);

		md5_init(&one);
		if (i >= 0 && !r->s->picture[i] && picture_md5(image, &one)) {
			md5_final(&one, r->s->md5[i]);
			r->s->picture[i] = (CVPixelBufferRef)(void *)CFRetain(image);
			r->s->order[r->count++] = (uint32_t)i;
		} else if (status == noErr) {
			r->failed++;
			printf("session_host: %s: the reference cannot take a picture\n",
			       r->s->name);
		}
	} else {
		r->failed++;
		printf("session_host: %s: the reference fails a picture: %d\n", r->s->name,
		       (int)status);
	}
	pthread_mutex_unlock(&r->lock);
}

/* A sample of the file as a buffer of another format description (the reference asks hvc1 of a
 * stream of hev1: Apple's decoder has no entry for hev1). */
static OSStatus sample_of(struct hevc_file *file, CMItemCount i, CMVideoFormatDescriptionRef format,
			  CMSampleBufferRef *sample)
{
	const uint8_t *data;
	size_t size;
	CMTime pts, dts;
	CMSampleTimingInfo timing;
	CMBlockBufferRef block = NULL;
	OSStatus e;
	bool sync;

	*sample = NULL;
	e = hevc_file_sample(file, i, &data, &size, &pts, &dts, &sync);
	if (e)
		return memFullErr;
	if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, kCFAllocatorDefault, NULL, 0, size,
					       kCMBlockBufferAssureMemoryNowFlag, &block) ||
	    CMBlockBufferReplaceDataBytes(data, block, 0, size)) {
		if (block)
			CFRelease(block);
		return memFullErr;
	}
	timing = (CMSampleTimingInfo){.duration = hevc_file_track(file)->frame_duration,
				      .presentationTimeStamp = pts,
				      .decodeTimeStamp = dts};
	e = CMSampleBufferCreateReady(NULL, block, format, 1, 1, &timing, 1, &size, sample);
	CFRelease(block);
	return e;
}

bool reference_decode(struct stream *s)
{
	CMVideoFormatDescriptionRef hvc1 = NULL;
	VTDecompressionSessionRef session = NULL;
	VTDecompressionOutputCallbackRecord output = {.decompressionOutputCallback = referenced};
	CFDictionaryRef specification, wanted = NULL;
	const void *value = kCFBooleanFalse;
	CMVideoDimensions size;
	struct referencing r;
	OSStatus e;

	const void *no_key = kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder;

	specification = CFDictionaryCreate(NULL, &no_key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
					   &kCFTypeDictionaryValueCallBacks);
	if (s->depth > 8) { /* as our decoder gives 10 bits */
		const void *key = kCVPixelBufferPixelFormatTypeKey;
		int pixel = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &pixel);
		const void *v = number;

		wanted = CFDictionaryCreate(NULL, &key, &v, 1, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
		CFRelease(number);
	}
	size = CMVideoFormatDescriptionGetDimensions(s->format);
	e = CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_HEVC, size.width, size.height,
					   CMFormatDescriptionGetExtensions(s->format), &hvc1);
	memset(&r, 0, sizeof r);
	r.s = s;
	pthread_mutex_init(&r.lock, NULL);
	output.decompressionOutputRefCon = &r;
	if (!e)
		e = VTDecompressionSessionCreate(NULL, hvc1, specification, wanted, &output,
						 &session);
	CFRelease(specification);
	if (wanted)
		CFRelease(wanted);
	if (!e && session) {
		for (uint32_t i = 0; i < s->count && e == noErr; i++) {
			CMSampleBufferRef sample = NULL;

			e = sample_of(s->file, (CMItemCount)i, hvc1, &sample);
			if (!e && sample) {
				e = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL,
								      NULL);
				CFRelease(sample);
			}
		}
		VTDecompressionSessionFinishDelayedFrames(session);
		VTDecompressionSessionWaitForAsynchronousFrames(session);
		VTDecompressionSessionInvalidate(session);
		CFRelease(session);
	}
	if (hvc1)
		CFRelease(hvc1);
	pthread_mutex_lock(&r.lock);
	s->reference = !e && r.count == s->count && !r.failed;
	if (s->reference)
		for (uint32_t i = 0; i < s->count; i++)
			if (!s->picture[i] ||
			    !standin_picture(s->hash[i], s->picture[i], s->left, s->top))
				s->reference = false;
	pthread_mutex_unlock(&r.lock);
	pthread_mutex_destroy(&r.lock);
	printf("session_host: %s: the reference%s (%u pictures)\n", s->name,
	       s->reference ? " is Apple's software decoder's" : ": Apple has no decoder for it",
	       r.count);
	return s->reference;
}
