/*
 * engine_host.c: the engine under a client of the test, in an arm64e process of a Mac.
 *
 * There the decoder of the plug-in cannot be asked for: arm64e CoreMedia authenticates the
 * function pointers of a decoder's table with discriminators of its own, which dtv_vt_spi.h does
 * not carry (EXC_ARM_PAC_FAIL in CMDerivedObjectCreate), and on the board the kernel turns the
 * authentication into plain moves (ADR 0023). Everything below the provider is the same code for
 * both architectures, so this program gives the engine what the provider gives it: a client that
 * copies a picture out of the decoder's columns (sand.c) and hashes it, and Apple's software
 * decoder through software.c when the hardware cannot go on. The kernel's service is standin.c,
 * the streams and the reference are reference.h.
 *
 * Every sample decoded by the hardware or by the software decoder must come back once, with the
 * MD5 of the reference picture, in the reference's order.
 *
 *   engine_host [--fault E|H|D JOB] [--delay US] STREAM.mp4...
 *
 * No window, no display, no WindowServer (guard.h). Exits 1 when something failed, 4 outside the
 * sandbox, 0 when all was as expected.
 *
 * SPDX-License-Identifier: MIT
 */
#include "engine.h"
#include "hevcfe.h"
#include "hevcread.h"
#include "kept.h"
#include "picture_md5.h"
#include "reference.h"
#include "sand.h"
#include "software.h"
#include "standin.h"

#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct client {
	struct stream *s;
	/* the hvcC, as the engine is given it */
	const uint8_t *hvcc;
	size_t bytes;
	pthread_mutex_t lock;
	bool emitted[MOST_SAMPLES];
	uint8_t md5[MOST_SAMPLES][16];
	uint32_t order[MOST_SAMPLES], count;
	uint32_t failed;
};

static void note(const char *what, int value)
{
	(void)what;
	(void)value;
}

/* The picture out of the decoder's columns and into a CVPixelBuffer of the client's: what the
 * provider's take does, ending in the same hash. */
static void *take(void *context, void *token, const struct sand_picture *picture,
		  uint32_t full_range)
{
	CVPixelBufferRef buffer = NULL;
	struct sand_planes planes;
	int32_t pixel = picture->depth == 8
			    ? (full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
					  : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
			    : (full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
					  : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

	(void)context;
	(void)token;
	if (CVPixelBufferCreate(NULL, (size_t)picture->width, (size_t)picture->height, pixel, NULL,
				&buffer))
		return NULL;
	if (CVPixelBufferLockBaseAddress(buffer, 0)) {
		CFRelease(buffer);
		return NULL;
	}
	planes.plane[0] = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
	planes.plane[1] = CVPixelBufferGetBaseAddressOfPlane(buffer, 1);
	planes.stride[0] = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
	planes.stride[1] = CVPixelBufferGetBytesPerRowOfPlane(buffer, 1);
	if (!sand_convert(picture, &planes, 0, picture->height)) {
		CVPixelBufferUnlockBaseAddress(buffer, 0);
		CFRelease(buffer);
		return NULL;
	}
	CVPixelBufferUnlockBaseAddress(buffer, 0);
	return (void *)(uintptr_t)buffer;
}

static void emit(void *context, void *token, enum mhe_status status, void *taken, bool asynchronous)
{
	struct client *c = context;
	uint64_t at = (uint64_t)(uintptr_t)token;
	struct md5 one;
	bool good = false;

	(void)asynchronous;
	pthread_mutex_lock(&c->lock);
	if (taken) {
		CVPixelBufferRef buffer = (CVPixelBufferRef)(uintptr_t)taken;

		md5_init(&one);
		good = picture_md5(buffer, &one);
		if (good)
			md5_final(&one, c->md5[at]);
		CFRelease(buffer);
	}
	/* Once, with its picture, and with the one status a decoded picture has. */
	if (at >= c->s->count || c->emitted[at] || !good || status != MHE_OK ||
	    c->count >= MOST_SAMPLES)
		c->failed++;
	else {
		c->emitted[at] = true;
		c->order[c->count++] = (uint32_t)at;
	}
	pthread_mutex_unlock(&c->lock);
}

/* Apple's software decoder, as the provider uses it. */
static void *software_open(void *context, const struct kept *first)
{
	struct client *c = context;
	CFDictionaryRef wanted = NULL;
	void *s;

	(void)c;
	if (first->depth == 10) {
		const void *key = kCVPixelBufferPixelFormatTypeKey;
		int pixel = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &pixel);
		const void *value = number;

		wanted = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
		CFRelease(number);
	}
	s = mhs_open(first, wanted);
	if (wanted)
		CFRelease(wanted);
	return s;
}
static void software_give(void *s, struct kept *k, bool hidden, bool reset)
{
	mhs_give(s, k, hidden, reset);
}
static void software_close(void *s)
{
	mhs_close(s);
}

static void *software_take(void *context, void *s, struct kept *k, enum mhe_status *status)
{
	int32_t r;
	CVPixelBufferRef buffer = mhs_take(s, k, &r);

	(void)context;
	*status = !r					    ? MHE_OK
		  : r == kVTVideoDecoderReferenceMissingErr ? MHE_NO_REFERENCE
		  : r == kVTVideoDecoderMalfunctionErr || r == kVTInvalidSessionErr ? MHE_DEAD
										    : MHE_DAMAGED;
	return (void *)(uintptr_t)buffer;
}

/* The hvcC of the stream, for mhe_create. */
static bool atoms_of(struct stream *s, const uint8_t **data, size_t *bytes)
{
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(
	    s->format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef hvcc = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID()
			     ? CFDictionaryGetValue(atoms, CFSTR("hvcC"))
			     : NULL;

	if (!hvcc || CFGetTypeID(hvcc) != CFDataGetTypeID())
		return false;
	*data = CFDataGetBytePtr(hvcc);
	*bytes = (size_t)CFDataGetLength(hvcc);
	return true;
}

static bool run(struct stream *s)
{
	struct mhe_client engine_client;
	struct mhe *engine = NULL;
	const uint8_t *hvcc;
	size_t bytes;
	bool good;
	uint32_t missing = 0;
	enum mhe_status r;

	if (!atoms_of(s, &hvcc, &bytes)) {
		printf("engine_host: %s: no hvcC\n", s->name);
		return false;
	}
	struct client *c = calloc(1, sizeof *c);

	if (!c)
		return false;
	c->s = s;
	pthread_mutex_init(&c->lock, NULL);
	engine_client = (struct mhe_client){.context = c,
					    .take = take,
					    .emit = emit,
					    .software_open = software_open,
					    .software_give = software_give,
					    .software_take = software_take,
					    .software_close = software_close,
					    .note = note};
	r = mhe_create(hvcc, bytes, &engine_client, &engine);
	if (r) {
		/* A stream of none of ours is refused; and after the decoder died every one is,
		 * until the machine starts again: VideoToolbox then asks another decoder. */
		bool dead = standin_counts().dead > 0;

		printf("engine_host: %s: the engine refuses the stream: %d%s\n", s->name, (int)r,
		       dead ? " (the decoder is dead)" : "");
		pthread_mutex_destroy(&c->lock);
		free(c);
		return !s->reference || (dead && r == MHE_UNSUPPORTED);
	}
	for (uint32_t i = 0; i < s->count; i++) {
		const uint8_t *data;
		size_t size;
		CMTime pts, dts;
		bool sync;

		if (hevc_file_sample(s->file, (CMItemCount)i, &data, &size, &pts, &dts, &sync))
			break;
		r = mhe_decode(engine, data, size, (void *)(uintptr_t)i, i ? 0 : MHE_RESET);
		if (r) {
			printf("engine_host: %s: sample %u: %d\n", s->name, i, (int)r);
			c->failed++;
			break;
		}
	}
	mhe_finish(engine);
	mhe_destroy(engine);
	good = c->failed == 0 && c->count == s->count;
	for (uint32_t i = 0; i < s->count; i++)
		missing += !c->emitted[i];
	for (uint32_t i = 0; good && i < s->count; i++)
		good = !memcmp(c->md5[i], s->md5[i], 16) && c->order[i] == s->order[i];
	printf("engine_host: %s: %u pictures, %u missing, %u failed, %s\n", s->name, c->count,
	       missing, c->failed,
	       good ? "every one the reference's, in its order" : "NOT the reference's");
	pthread_mutex_destroy(&c->lock);
	free(c);
	return good && missing == 0;
}

int main(int argc, char **argv)
{
	struct standin_setup setup = {.present = true, .delay_us = 500};
	struct standin_counts counts;
	struct stream stream[8];
	uint32_t streams = 0;
	int exit_code = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fault") && i + 2 < argc) {
			setup.fault = argv[i + 1][0] == 'E'   ? ST_ERROR
				      : argv[i + 1][0] == 'H' ? ST_HANG
				      : argv[i + 1][0] == 'D' ? ST_DEAD
							      : ST_NONE;
			setup.fault_job = (uint32_t)strtoul(argv[i + 2], NULL, 10);
			i += 2;
		} else if (!strcmp(argv[i], "--delay") && i + 1 < argc)
			setup.delay_us = (uint32_t)strtoul(argv[++i], NULL, 10);
		else if (argv[i][0] == '-' || streams == 8)
			return 1;
		else if (!reference_load(&stream[streams], argv[i]))
			return 1;
		else
			streams++;
	}
	if (!windowserver_refused())
		return 4;
	if (!streams)
		return 1;
	standin_setup(&setup);
	/* What the constructor does for the provider's tables: VideoToolbox's functions by dlsym.
	 */
	if (!mhs_resolve()) {
		printf("engine_host: VideoToolbox's functions are not found\n");
		return 1;
	}
	for (uint32_t f = 0; f < streams; f++)
		(void)reference_decode(&stream[f]);
	for (uint32_t f = 0; f < streams; f++)
		if (!run(&stream[f]))
			exit_code = 1;
	standin_finish_hangs();
	if (!standin_quiet())
		exit_code = 1;
	counts = standin_counts();
	if (counts.violations) {
		printf("FAIL: %u arguments the interface does not allow\n", counts.violations);
		exit_code = 1;
	}
	printf("engine_host: stand-in: %u opens, %u buffers, %u frees; %u jobs: %u done, %u in "
	       "error, %u dead; "
	       "%u syncs of %.1f MiB; a job %.0f us\n",
	       counts.opens, counts.buffers, counts.frees, counts.jobs, counts.done, counts.errors,
	       counts.dead, counts.syncs, counts.sync_bytes / 1048576.0,
	       counts.done ? (double)counts.decode_us / counts.done : 0.0);
	for (uint32_t f = 0; f < streams; f++)
		reference_unload(&stream[f]);
	standin_stop();
	printf("engine_host: failures %d\n", exit_code);
	return exit_code;
}
