/*
 * hevcprobe.c: hevc-probe, the HEVC decoder seen from a command line: which decoder served, one
 * checksum a picture, the rate and the processor time. Built as <dir>/hevc-probe by
 * scripts/build-metal-macos.sh, for the board.
 *
 *   hevc-probe FILE.mov|FILE.mp4 [--software] [--frames N] [--md5] [--rate]
 *
 *   --software   ask VideoToolbox for a decoder that is not a hardware one: Apple's software
 *                decoder, on the board as on a Mac
 *   --frames N   stop at N pictures
 *   --md5        a line a picture with its MD5. The MD5 of the run, taken over the pictures in
 *                the order they come, is printed in every case.
 *   --rate       give the samples at the pace of their decode times, as playback does, and
 *                count the pictures that came after the time they are shown at. Nothing is
 *                hashed without --md5.
 *
 * It loads Metal and asks for its device first, so that the Metal plug-in of the board, which
 * carries the user side of the decoder, is loaded before VideoToolbox is asked for anything.
 * Nothing is shown: no window, no layer, no WindowServer. The MD5 of a picture is the one of
 * ffmpeg's framemd5 for the same picture (picture_md5.h), so two runs of this program (with and
 * without --software) and a run of ffmpeg elsewhere can be compared line by line.
 *
 * Exits 0 when every picture came, 1 on a wrong command line, 2 when the file is not read, 3
 * when VideoToolbox makes no session, 4 when a picture failed.
 *
 * SPDX-License-Identifier: MIT
 */
#include "hevcread.h"
#include "picture_md5.h"

#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <objc/objc.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

extern id MTLCreateSystemDefaultDevice(void); /* Metal.h is Objective-C; this is its C entry */

struct run {
	pthread_mutex_t lock;
	struct md5 all; /* the digests of the pictures, in the order they come */
	bool lines;	/* --md5 */
	bool hashing;	/* not --rate alone */
	bool paced;	/* --rate */
	CMItemCount pictures, failed, late;
	uint32_t format; /* of the first picture */
	OSStatus first;	 /* why the first picture failed */
	size_t width, height;
	uint64_t started; /* nanoseconds, when the first sample was given */
	double origin;	  /* seconds, the presentation time of the first sample */
	double frame;	  /* seconds, a picture */
	mach_timebase_info_data_t base;
};

/* A FourCharCode as it is written: '420v', not the bytes of the word. */
static const char *fourcc(uint32_t code, char out[5])
{
	out[0] = (char)(code >> 24);
	out[1] = (char)(code >> 16);
	out[2] = (char)(code >> 8);
	out[3] = (char)code;
	out[4] = '\0';
	return out;
}

static uint64_t nanoseconds(const mach_timebase_info_data_t *base)
{
	return mach_absolute_time() * base->numer / base->denom;
}

static void decoded(void *context, void *token, OSStatus status, VTDecodeInfoFlags info,
		    CVImageBufferRef image, CMTime pts, CMTime duration)
{
	struct run *r = context;
	struct md5 one;
	uint8_t digest[16];
	char hex[33], name[5];

	(void)token;
	(void)info;
	(void)duration;
	pthread_mutex_lock(&r->lock);
	if (status != noErr || !image) {
		if (r->first == noErr)
			r->first = status ? status : kVTVideoDecoderMalfunctionErr; /* said once */
		r->failed++;
	} else {
		if (!r->format) { /* said of the first picture, hashed or not */
			r->format = CVPixelBufferGetPixelFormatType(image);
			r->width = CVPixelBufferGetWidth(image);
			r->height = CVPixelBufferGetHeight(image);
		}
		if (r->paced &&
		    nanoseconds(&r->base) - r->started >
			(uint64_t)((CMTimeGetSeconds(pts) - r->origin + r->frame) * 1e9))
			r->late++;
		md5_init(&one);
		if (!r->hashing || picture_md5(image, &one)) {
			if (r->hashing) {
				md5_final(&one, digest);
				md5_update(&r->all, digest, sizeof digest);
				if (r->lines) {
					md5_hex(digest, hex);
					printf("hevc-probe: picture %lld at %.6f s: %s %zux%zu md5 "
					       "%s\n",
					       (long long)r->pictures, CMTimeGetSeconds(pts),
					       fourcc(CVPixelBufferGetPixelFormatType(image), name),
					       CVPixelBufferGetWidth(image),
					       CVPixelBufferGetHeight(image), hex);
				}
			}
			r->pictures++;
		} else { /* a format picture_md5 does not read */
			if (!r->first)
				r->first = kVTVideoDecoderUnsupportedDataFormatErr;
			r->failed++;
		}
	}
	pthread_mutex_unlock(&r->lock);
}

/* Sleeps until the clock of nanoseconds() passes that moment: in steps, then asking again. */
static void wait_until(uint64_t moment, const mach_timebase_info_data_t *base)
{
	while ((int64_t)moment - (int64_t)nanoseconds(base) > 500000) {
		int64_t left_ns = (int64_t)moment - (int64_t)nanoseconds(base);
		struct timespec sleep;

		sleep.tv_sec = left_ns / 1000000000;
		sleep.tv_nsec = left_ns % 1000000000;
		nanosleep(&sleep, NULL);
	}
	while ((int64_t)moment - (int64_t)nanoseconds(base) > 0)
		;
}

static void usage(void)
{
	puts("usage: hevc-probe FILE.mov|FILE.mp4 [--software] [--frames N] [--md5] [--rate]");
}

int main(int argc, char **argv)
{
	const char *path = NULL;
	bool software = false;
	CMItemCount frames = 0, given = 0;
	struct hevc_file *file = NULL;
	const struct hevc_track *track;
	CMVideoFormatDescriptionRef format;
	VTDecompressionSessionRef session = NULL;
	CFDictionaryRef specification = NULL, wanted = NULL;
	CFTypeRef hardware = NULL;
	VTDecompressionOutputCallbackRecord output;
	struct rusage used;
	struct run r;
	enum hevc_read_status read;
	OSStatus status;
	uint64_t began, ended;
	int i, exit_code = 0;
	int64_t user, system;
	double seconds, video = 0.0;
	char name[5], entry[5];
	uint8_t digest[16];
	char hex[33];

	memset(&r, 0, sizeof r);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--software"))
			software = true;
		else if (!strcmp(argv[i], "--md5"))
			r.lines = true;
		else if (!strcmp(argv[i], "--rate"))
			r.paced = true;
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			char *end;
			long n = strtol(argv[++i], &end, 10);

			if (*end || n <= 0) {
				usage();
				return 1;
			}
			frames = n;
		} else if (!strcmp(argv[i], "--help")) {
			usage();
			return 0;
		} else if (argv[i][0] == '-' || path) {
			usage();
			return 1;
		} else
			path = argv[i];
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!path) {
		usage();
		return 1;
	}
	r.hashing = !r.paced || r.lines;
	pthread_mutex_init(&r.lock, NULL);
	md5_init(&r.all);
	mach_timebase_info(&r.base);

	/* The device of Metal: the plug-in of the board is loaded here, and its decoder with it. */
	{
		id device = MTLCreateSystemDefaultDevice();

		printf("hevc-probe: Metal device: %s\n",
		       device ? class_getName(object_getClass(device)) : "none");
	}

	read = hevc_file_open(path, &file);
	if (read) {
		printf("hevc-probe: %s: %s\n", path, hevc_read_text(read));
		return 2;
	}
	track = hevc_file_track(file);
	format = hevc_file_format(file);
	if (!track || !format) {
		printf("hevc-probe: %s: no format description\n", path);
		hevc_file_close(file);
		return 2;
	}
	{
		CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
		double frame = CMTimeGetSeconds(track->frame_duration);

		printf("hevc-probe: %s: %s, %ld samples, %d x %d, %.2f pictures a second, %.3f s\n",
		       path, fourcc(track->entry, entry), (long)track->samples, size.width,
		       size.height, frame > 0 ? 1.0 / frame : 0.0,
		       CMTimeGetSeconds(track->duration));
		if (frame > 0)
			r.frame = frame;
		video = CMTimeGetSeconds(track->duration);
	}

	if (software) {
		const void *key =
		    kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder;
		const void *value = kCFBooleanFalse;

		specification =
		    CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
				       &kCFTypeDictionaryValueCallBacks);
	}
	/* Pictures as our decoder gives them: at 10 bits a decoder of Apple may answer another
	 * format (p420, of which no checksum is made), so x420 or xf20 is asked for. */
	if (track->depth > 8) {
		CFBooleanRef range = CMFormatDescriptionGetExtension(
		    format, kCMFormatDescriptionExtension_FullRangeVideo);
		int pixel = range == kCFBooleanTrue
				? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
				: kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
		const void *key = kCVPixelBufferPixelFormatTypeKey;
		CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &pixel);
		const void *values = value;

		wanted = CFDictionaryCreate(NULL, &key, &values, 1, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
		CFRelease(value);
	}
	output.decompressionOutputCallback = decoded;
	output.decompressionOutputRefCon = &r;
	status = VTDecompressionSessionCreate(kCFAllocatorDefault, format, specification, wanted,
					      &output, &session);
	if (specification)
		CFRelease(specification);
	if (wanted)
		CFRelease(wanted);
	if (status || !session) {
		printf("hevc-probe: VideoToolbox makes no session: %d\n", (int)status);
		hevc_file_close(file);
		return 3;
	}
	/* Which decoder served: what the session answers of the property. */
	status = VTSessionCopyProperty(
	    session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL,
	    &hardware);
	printf("hevc-probe: decoder: UsingHardwareAcceleratedVideoDecoder = %s\n",
	       status					       ? "not answered"
	       : hardware && CFEqual(hardware, kCFBooleanTrue) ? "true"
							       : "false");
	if (status)
		printf("hevc-probe: VideoToolbox does not say: %d\n", (int)status);
	if (hardware)
		CFRelease(hardware);

	began = nanoseconds(&r.base);
	for (i = 0; (CMItemCount)i < track->samples; i++) {
		CMSampleBufferRef sample = NULL;
		CMTime pts;
		bool stop;

		pthread_mutex_lock(&r.lock);
		stop = frames && r.pictures >= frames;
		pthread_mutex_unlock(&r.lock);
		if (stop)
			break;
		read = hevc_file_sample_buffer(file, i, NULL, &sample);
		if (read || !sample) {
			printf("hevc-probe: sample %d: %s\n", i, hevc_read_text(read));
			break;
		}
		pts = CMSampleBufferGetPresentationTimeStamp(sample);
		if (r.paced) {
			/* A sample is given at its decode time, as a player does: the references of
			 * a picture come before the time it is shown at. */
			CMTime due = CMSampleBufferGetDecodeTimeStamp(sample);

			if (CMTIME_IS_INVALID(due))
				due = pts;
			if (!r.started) {
				r.started = nanoseconds(&r.base);
				r.origin = CMTimeGetSeconds(due);
			}
			wait_until(r.started + (uint64_t)((CMTimeGetSeconds(due) - r.origin) * 1e9),
				   &r.base);
		}
		status = VTDecompressionSessionDecodeFrame(
		    session, sample, r.paced ? kVTDecodeFrame_EnableAsynchronousDecompression : 0,
		    NULL, NULL);
		CFRelease(sample);
		if (status) {
			printf("hevc-probe: sample %d: VideoToolbox refuses it: %d\n", i,
			       (int)status);
			pthread_mutex_lock(&r.lock);
			r.failed++;
			pthread_mutex_unlock(&r.lock);
			break;
		}
		given++;
	}
	VTDecompressionSessionFinishDelayedFrames(session);
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	ended = nanoseconds(&r.base);
	seconds = (double)(ended - began) / 1e9;

	getrusage(RUSAGE_SELF, &used);
	user = (int64_t)used.ru_utime.tv_sec * 1000 + used.ru_utime.tv_usec / 1000;
	system = (int64_t)used.ru_stime.tv_sec * 1000 + used.ru_stime.tv_usec / 1000;
	md5_final(&r.all, digest);
	md5_hex(digest, hex);
	printf("hevc-probe: pictures %lld for %lld samples given, %lld failed: %s %zux%zu\n",
	       (long long)r.pictures, (long long)given, (long long)r.failed,
	       r.format ? fourcc(r.format, name) : "-", r.width, r.height);
	if (r.first)
		printf("hevc-probe: the first failure: %s (%d)\n",
		       r.first == kVTVideoDecoderUnsupportedDataFormatErr
			   ? "a picture of a format whose checksum is not made"
			   : "VideoToolbox's status",
		       (int)r.first);
	if (r.paced)
		printf(
		    "hevc-probe: pace: %lld pictures, %lld late (after their time by a picture)\n",
		    (long long)r.pictures, (long long)r.late);
	if (seconds > 0)
		printf("hevc-probe: %.3f s for %lld pictures: %.1f pictures a second (%.3f s of "
		       "video)\n",
		       seconds, (long long)r.pictures, r.pictures / seconds, video);
	printf("hevc-probe: processor: user %lld ms, system %lld ms, %.1f %% of the time\n",
	       (long long)user, (long long)system,
	       seconds > 0 ? (user + system) / (seconds * 10.0) : 0.0);
	if (r.hashing)
		printf("hevc-probe: md5 of the %lld pictures: %s\n", (long long)r.pictures, hex);
	if (r.failed || r.pictures < given || (frames && r.pictures < frames))
		exit_code = 4;
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
	hevc_file_close(file);
	return exit_code;
}
