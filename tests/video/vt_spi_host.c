/*
 * vt_spi_host.c: dtv_vt_spi.h against the VideoToolbox of this Mac.  A decoder of these structures
 * is registered in this process for a codec of nobody's, a session is made for it, two samples are
 * decoded and the pictures counted.  No window, no display: VideoToolbox alone.
 *
 * SPDX-License-Identifier: MIT
 */
#include "../../tools/video/hevc/spi/dtv_vt_spi.h"

#include <stdio.h>
#include <string.h>

extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode type, CFDictionaryRef info, void *factory);

#define CODEC 'dtvq'
#define WIDTH 64
#define HEIGHT 32

static struct {
	int started, decoded, finished, asked, invalidated, finalized, emitted, given;
	size_t width;
} seen;

struct decoder {
	VTVideoDecoderSession session;
};

static OSStatus start(VTVideoDecoderRef self, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage((CMBaseObjectRef)self);
	int pixel = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, w = WIDTH, h = HEIGHT;
	const void *keys[3] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey };
	const void *values[3] = { CFNumberCreate(0, kCFNumberIntType, &pixel), CFNumberCreate(0, kCFNumberIntType, &w),
				  CFNumberCreate(0, kCFNumberIntType, &h) };
	CFDictionaryRef a = CFDictionaryCreate(0, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
					       &kCFTypeDictionaryValueCallBacks);

	seen.started += CMFormatDescriptionGetMediaSubType(format) == CODEC;
	d->session = session;
	OSStatus r = VTDecoderSessionSetPixelBufferAttributes(session, a);

	CFRelease(a);
	for (int i = 0; i < 3; i++) {
		CFRelease(values[i]);
	}
	return r;
}

static OSStatus decode(VTVideoDecoderRef self, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
		       VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage((CMBaseObjectRef)self);
	CVPixelBufferRef b = NULL;

	(void)flags;
	(void)info;
	seen.decoded += CMSampleBufferGetNumSamples(sample) == 1;
	if (CVPixelBufferPoolCreatePixelBuffer(0, VTDecoderSessionGetPixelBufferPool(d->session), &b) != 0) {
		return kVTVideoDecoderMalfunctionErr;
	}
	seen.emitted += VTDecoderSessionEmitDecodedFrame(d->session, frame, noErr, 0, b) == noErr;
	CFRelease(b);
	return noErr;
}

static OSStatus finish(VTVideoDecoderRef self)
{
	(void)self;
	seen.finished++;
	return noErr;
}

static Boolean accepts(VTVideoDecoderRef self, CMVideoFormatDescriptionRef format)
{
	(void)self;
	(void)format;
	seen.asked++;
	return true;
}

static OSStatus invalidate(CMBaseObjectRef self)
{
	(void)self;
	seen.invalidated++;
	return noErr;
}

static void finalize(CMBaseObjectRef self)
{
	(void)self;
	seen.finalized++;
}

static const CMBaseClass base = { .version = kCMBaseObject_ClassVersion_1,
				  .derivedStorageSize = sizeof(struct decoder),
				  .invalidate = invalidate,
				  .finalize = finalize };
static const VTVideoDecoderClass codec = { .version = kVTVideoDecoder_ClassVersion_2,
					   .startSession = start,
					   .decodeFrame = decode,
					   .canAcceptFormatDescription = (VTVideoDecoderFunction_TBD)(void *)accepts,
					   .finishDelayedFrames = (VTVideoDecoderFunction_TBD)(void *)finish };
static const VTVideoDecoderVTable table = { { 0, &base }, &codec };

static OSStatus make(FourCharCode type, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
	return type != CODEC ? kVTVideoDecoderUnsupportedDataFormatErr :
	       CMDerivedObjectCreate(allocator, &table.base, VTVideoDecoderGetClassID(), (CMBaseObjectRef *)out);
}

static void picture(void *context, void *token, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image,
		    CMTime at, CMTime length)
{
	(void)context;
	(void)token;
	(void)info;
	(void)at;
	(void)length;
	if (status == noErr && image != NULL) {
		seen.given++;
		seen.width = CVPixelBufferGetWidth(image);
	}
}

#define MUST(x)                                                                                                        \
	do {                                                                                                           \
		if (!(x)) {                                                                                            \
			printf("FAIL line %d: %s\n", __LINE__, #x);                                                    \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

int main(void)
{
	int rating = 1000;
	CFNumberRef n = CFNumberCreate(0, kCFNumberIntType, &rating);
	const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("VTIsHardwareAccelerated"), CFSTR("VTRating") };
	const void *values[] = { CFSTR("tv.darwin.test.decoder"), kCFBooleanTrue, n };
	CFDictionaryRef d = CFDictionaryCreate(0, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
					       &kCFTypeDictionaryValueCallBacks);
	CMVideoFormatDescriptionRef format, other;
	VTDecompressionSessionRef session;
	VTDecompressionOutputCallbackRecord output = { picture, NULL };

	MUST(VTRegisterVideoDecoderWithInfo(CODEC, d, (void *)make) == noErr);
	MUST(CMVideoFormatDescriptionCreate(0, CODEC, WIDTH, HEIGHT, NULL, &format) == noErr);
	/* The same size, or VideoToolbox answers without a question to the decoder; an extension more, or
	 * it finds the two equal. */
	const void *key = kCMFormatDescriptionExtension_Depth;
	CFDictionaryRef more = CFDictionaryCreate(0, &key, (const void **)&n, 1, &kCFTypeDictionaryKeyCallBacks,
						  &kCFTypeDictionaryValueCallBacks);
	MUST(CMVideoFormatDescriptionCreate(0, CODEC, WIDTH, HEIGHT, more, &other) == noErr);
	MUST(VTDecompressionSessionCreate(0, format, NULL, NULL, &output, &session) == noErr);
	MUST(seen.started == 1);
	for (int i = 0; i < 2; i++) {
		CMBlockBufferRef block;
		CMSampleBufferRef sample;
		size_t size = 16;

		MUST(CMBlockBufferCreateWithMemoryBlock(0, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag,
							&block) == noErr);
		MUST(CMSampleBufferCreateReady(0, block, format, 1, 0, NULL, 1, &size, &sample) == noErr);
		MUST(VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, NULL) == noErr);
		CFRelease(sample);
		CFRelease(block);
	}
	MUST(VTDecompressionSessionCanAcceptFormatDescription(session, other));
	MUST(VTDecompressionSessionFinishDelayedFrames(session) == noErr);
	MUST(VTDecompressionSessionWaitForAsynchronousFrames(session) == noErr);
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
	printf("started %d decoded %d emitted %d given %d width %zu asked %d finished %d invalidated %d finalized %d\n",
	       seen.started, seen.decoded, seen.emitted, seen.given, seen.width, seen.asked, seen.finished,
	       seen.invalidated, seen.finalized);
	MUST(seen.decoded == 2 && seen.emitted == 2 && seen.given == 2 && seen.width == WIDTH);
	MUST(seen.asked >= 1 && seen.finished >= 1 && seen.invalidated + seen.finalized >= 1);
	return 0;
}
