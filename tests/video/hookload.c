/*
 * hookload.c: what the plug-in costs a program, and the switch that leaves it out.
 *
 *   hookload PLUG.bundle [STREAM.mp4]
 *
 * PLUG.bundle is the user side of the decoder linked as the device bundle links it (the twelve C
 * files of tools/video/hevc, IOKit and CoreFoundation). dyld runs a bundle's constructors once,
 * so one dlopen is one measure of the constructor of hook.c: the test runs the program again and
 * again and takes the median, against a bundle without hook.o. Built with VideoToolbox
 * (-DHAS_VIDEOTOOLBOX) and given STREAM.mp4, a stream of hev1, the program says whether the
 * constructor registered the decoder: Apple has no decoder for hev1, so a session can be made
 * only through the plug-in's entry. With DTV_HEVC=0 in the environment none is registered.
 *
 * On a Mac (macOS 27 here) the closure of CoreFoundation brings VideoToolbox with it (81 images
 * before the plug-in, 390 after), so the constructor always ends in the entries; and the plug-in
 * finds no kernel service, so only the entries without hardware are made (kern_dtv.c asks IOKit
 * for DtvMetalAccelerator).
 *
 * No window, no display, no WindowServer (guard.h). Exits 0 when all was as expected, 1 when
 * not, 2 when the bundle is not loaded, 4 outside the sandbox.
 *
 * SPDX-License-Identifier: MIT
 */
#include "host.h"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAS_VIDEOTOOLBOX
#include "hevcread.h"

#include <VideoToolbox/VideoToolbox.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t pictures;

static void decoded(void *context, void *token, OSStatus status, VTDecodeInfoFlags info,
		    CVImageBufferRef image, CMTime pts, CMTime duration)
{
	(void)context;
	(void)token;
	(void)info;
	(void)pts;
	(void)duration;
	pthread_mutex_lock(&lock);
	pictures += status == noErr && image;
	pthread_mutex_unlock(&lock);
}

/* A session for the stream, and six samples: pictures only if the plug-in's entry took it. */
static bool registered(const char *path)
{
	struct hevc_file *file = NULL;
	VTDecompressionSessionRef session = NULL;
	VTDecompressionOutputCallbackRecord output = {.decompressionOutputCallback = decoded};
	OSStatus e;

	if (hevc_file_open(path, &file)) {
		printf("hookload: %s: not read\n", path);
		return false;
	}
	e = VTDecompressionSessionCreate(kCFAllocatorDefault, hevc_file_format(file), NULL, NULL,
					 &output, &session);
	if (e || !session) {
		printf("hookload: VideoToolbox makes no session for it: %d\n", (int)e);
		hevc_file_close(file);
		return false;
	}
	for (CMItemCount i = 0; i < 6 && i < hevc_file_track(file)->samples; i++) {
		CMSampleBufferRef sample = NULL;

		if (hevc_file_sample_buffer(file, i, NULL, &sample) || !sample)
			break;
		e = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, NULL);
		CFRelease(sample);
		if (e)
			break;
	}
	VTDecompressionSessionFinishDelayedFrames(session);
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
	hevc_file_close(file);
	return pictures > 0;
}
#endif

static uint64_t nanoseconds(void)
{
	mach_timebase_info_data_t base;

	mach_timebase_info(&base);
	return mach_absolute_time() * base.numer / base.denom;
}

int main(int argc, char **argv)
{
	uint64_t began, ended;
	void *handle;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2 || argc > 3)
		return 1;
	if (!windowserver_refused())
		return 4;
	began = nanoseconds();
	handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	ended = nanoseconds();
	if (!handle) {
		printf("hookload: %s: %s\n", argv[1], dlerror());
		return 2;
	}
	printf("hookload: %s: %d images loaded, the plug-in came in %.3f ms\n", argv[1],
	       _dyld_image_count(), (double)(ended - began) / 1e6);
#ifdef HAS_VIDEOTOOLBOX
	if (argc == 3) {
		const char *off = getenv("DTV_HEVC");
		bool expected = !(off && !strcmp(off, "0")), got = registered(argv[2]);

		printf("hookload: the decoder is %sregistered (%u pictures)%s\n", got ? "" : "not ",
		       pictures, got == expected ? "" : ": NOT AS EXPECTED");
		return got == expected ? 0 : 1;
	}
#endif
	return 0;
}
