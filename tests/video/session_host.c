/*
 * session_host.c: the user side of the HEVC decoder behind whole sessions of VideoToolbox, on a
 * Mac, with the kernel's service played by standin.c.
 *
 * The plug-in is linked into this program (tools/video/hevc: the front end, the engine and the
 * provider on kern_dtv.c), the stand-in answers kern_dtv.c in place of IOKit, and the program
 * links no IOKit. VideoToolbox is in the process from the start, so the constructor's work is
 * done by hand: mhp_install() registers the decoder as the plug-in does when VideoToolbox
 * appears in a program.
 *
 * The reference of each stream is Apple's software decoder's (reference.h). The stand-in finds
 * the sample a job decodes by the hash of its bitstream and writes the reference's picture into
 * the decoder's columns. Every picture that comes out must have the MD5 of the reference picture
 * with the same time, each decoded sample must give one picture, and they must come in the order
 * Apple's software decoder gives them (the decode order: VideoToolbox hands a decoder's pictures
 * over as they come). After a jump the leading pictures of the random access point are skipped,
 * by the rule, with the code and the flag Apple's decoders give.
 *
 *   session_host [options] STREAM.mp4...
 *     --no-service        the service is not published
 *     --refuse-open       published, and the open refused: what a Sandbox does
 *     --fault E|H|D JOB   from job JOB (from 0): MH_ERROR, never answered, MH_DEAD. It meets
 *                         the first stream only: give it with --only fault
 *     --delay US          a job's time in the stand-in (500)
 *     --only NAME,...     only these scenarios (below)
 *     --md5               a line a picture
 *
 * The scenarios, for each stream: plain, async, seek (the first samples asynchronously, then a
 * jump at a key picture), invalidate (the session closed while jobs run), fault; ten sessions at
 * once on the first stream. A stream of hev1 goes through the entry of the kernel's decoder; a
 * stream our decoder refuses must be taken by another (12 bits: Apple's software decoder).
 *
 * No window, no display, no WindowServer (guard.h). Exits 1 when something failed, 4 outside the
 * sandbox, 0 when all was as expected.
 *
 * SPDX-License-Identifier: MIT
 */
#include "engine.h"
#include "hevcread.h"
#include "picture_md5.h"
#include "provider.h"
#include "reference.h"
#include "standin.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
enum { MOST_NOTES = 8192, TEN = 10 };
enum { PLAY_ASYNCHRONOUS = 1 };

static bool lines; /* --md5 */

/* ---- what the plug-in says ---------------------------------------------------------------------
 */

static struct {
	pthread_mutex_t lock;
	size_t count;
	char text[MOST_NOTES][48];
	int value[MOST_NOTES];
} notes;

static void note(const char *what, int value)
{
	pthread_mutex_lock(&notes.lock);
	if (notes.count < MOST_NOTES) {
		snprintf(notes.text[notes.count], sizeof notes.text[0], "%s", what);
		notes.value[notes.count] = value;
		notes.count++;
	}
	pthread_mutex_unlock(&notes.lock);
}

enum { NOTES_ANY, NOTES_FAILED, NOTES_SUCCEEDED };

/* The notes between two marks that say `what`: any, those of a value that is not 0, or of 0. */
static size_t notes_saying(size_t from, size_t to, const char *what, int kind)
{
	size_t n = 0;

	for (size_t i = from; i < to && i < notes.count; i++)
		if (!strcmp(notes.text[i], what) &&
		    (kind == NOTES_ANY || (kind == NOTES_FAILED) != (notes.value[i] == 0)))
			n++;
	return n;
}

static void notes_print(size_t from, size_t to)
{
	for (size_t i = from; i < to && i < notes.count; i++)
		printf("session_host: note: %s %d\n", notes.text[i], notes.value[i]);
}

static int failures;

static void expect(bool condition, const char *what)
{
	if (!condition) {
		printf("FAIL: %s\n", what);
		failures++;
	}
}

/* ---- ours ---------------------------------------------------------------------------------------
 */

struct watching {
	struct stream *s;
	pthread_mutex_t lock;
	uint8_t seen[MOST_SAMPLES],
	    leading[MOST_SAMPLES]; /* a picture came; it was skipped as leading */
	uint32_t order[MOST_SAMPLES], count;
	uint32_t wrong, duplicated, unknown, dropped, failed, unhashed;
	uint32_t format; /* of the pictures that could not be hashed: a stream of no reference */
	bool lines;
};

static void decoded(void *context, void *token, OSStatus status, VTDecodeInfoFlags info,
		    CVImageBufferRef image, CMTime pts, CMTime duration)
{
	struct watching *w = context;
	struct md5 one;
	uint8_t digest[16];
	char got[33];

	(void)token;
	(void)info;
	(void)duration;
	pthread_mutex_lock(&w->lock);
	if (status == noErr && !image) {
		w->dropped++;
	} else if (status == kVTVideoDecoderReferenceMissingErr &&
		   (info & kVTDecodeInfo_SkippedLeadingFrameDropped)) {
		/* A leading picture after a random access point, dropped by the standard: the same
		 * code and flag as Apple's decoders give. */
		int64_t i = reference_index_of(w->s, pts);

		if (i < 0 || w->leading[i]) {
			w->unknown++;
			printf("FAIL: %s: a skipped leading picture at the time of no sample\n",
			       w->s->name);
		} else
			w->leading[i] = 1;
	} else if (status != noErr || !image) {
		if (w->failed < 8)
			printf("FAIL: %s: sample %lld comes with the status %d and the flags %x\n",
			       w->s->name, (long long)reference_index_of(w->s, pts), (int)status,
			       (unsigned)info);
		w->failed++;
	} else {
		int64_t i = reference_index_of(w->s, pts);
		bool hashed, good = true;

		md5_init(&one);
		hashed = picture_md5(image, &one);

		if (!hashed && w->s->reference) {
			w->wrong++;
			printf("FAIL: %s: a picture of a format without a checksum\n", w->s->name);
		} else {
			if (!hashed) { /* no reference: a stream of ours that is refused, and
					  another takes */
				w->unhashed++;
				if (!w->format)
					w->format = CVPixelBufferGetPixelFormatType(image);
			} else {
				md5_final(&one, digest);
				md5_hex(digest, got);
			}
			if (i < 0) {
				w->unknown++;
				printf("FAIL: %s: a picture at the time of no sample: %s\n",
				       w->s->name, hashed ? got : "-");
				good = false;
			} else if (w->seen[i]) {
				w->duplicated++;
				printf("FAIL: %s: sample %lld comes twice\n", w->s->name,
				       (long long)i);
				good = false;
			} else if (hashed && memcmp(digest, w->s->md5[i], 16)) {
				char want[33];

				md5_hex(w->s->md5[i], want);
				w->wrong++;
				printf("FAIL: %s: sample %lld comes with md5 %s, not %s\n",
				       w->s->name, (long long)i, got, want);
				good = false;
			} else if (w->lines)
				printf("session_host: %s: sample %lld at %.6f s: md5 %s\n",
				       w->s->name, (long long)i, CMTimeGetSeconds(pts),
				       hashed ? got : "-");
			if (good) {
				w->seen[i] = 1;
				if (w->count < MOST_SAMPLES)
					w->order[w->count++] = (uint32_t)i;
			}
		}
	}
	pthread_mutex_unlock(&w->lock);
}

/* Decodes samples [first, last) in a session of ours. With `invalidate` samples given, the
 * session is invalidated at once, jobs still running. `reset`: the sample there starts after a
 * jump. */
static bool play(struct stream *s, const char *scenario, uint32_t first, uint32_t last,
		 unsigned flags, uint32_t invalidate_after, int64_t reset, bool quiet)
{
	VTDecompressionSessionRef session = NULL;
	VTDecompressionOutputCallbackRecord output = {.decompressionOutputCallback = decoded};
	struct watching *w = calloc(1, sizeof *w);
	CFTypeRef property = NULL;
	CFDictionaryRef wanted = NULL;
	bool good = true, hardware = false, order = true;
	uint32_t missing = 0, outside = 0;
	uint64_t began = now_ms();
	size_t marks = notes.count;
	OSStatus e;

	if (!w)
		return false;
	w->s = s;
	w->lines = !quiet && lines;
	pthread_mutex_init(&w->lock, NULL);
	output.decompressionOutputRefCon = w;
	/* At 10 bits x420 is asked for: a decoder of Apple answers p420, of which there is no
	 * checksum, and ours gives x420 anyway. */
	if (s->depth > 8) {
		const void *key = kCVPixelBufferPixelFormatTypeKey;
		int pixel = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &pixel);
		const void *value = number;

		wanted = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
		CFRelease(number);
	}
	e = VTDecompressionSessionCreate(kCFAllocatorDefault, s->format, NULL, wanted, &output,
					 &session);
	if (wanted)
		CFRelease(wanted);
	if (e || !session) {
		printf("session_host: %s %s: VideoToolbox makes no session: %d\n", s->name,
		       scenario, (int)e);
		free(w);
		return !s->reference; /* a stream nobody decodes is one VideoToolbox refuses */
	}
	if (!VTSessionCopyProperty(session,
				   kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
				   NULL, &property)) {
		hardware = property == kCFBooleanTrue;
		if (property)
			CFRelease(property);
	}
	for (uint32_t i = first; i < last; i++) {
		CMSampleBufferRef sample = NULL;

		if (hevc_file_sample_buffer(s->file, (CMItemCount)i, NULL, &sample) || !sample) {
			printf("FAIL: %s %s: sample %u is not read\n", s->name, scenario, i);
			good = false;
			break;
		}
		if ((int64_t)i == reset)
			CMSetAttachment(sample,
					kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding,
					kCFBooleanTrue, kCMAttachmentMode_ShouldPropagate);
		e = VTDecompressionSessionDecodeFrame(
		    session, sample,
		    flags & PLAY_ASYNCHRONOUS ? kVTDecodeFrame_EnableAsynchronousDecompression : 0,
		    NULL, NULL);
		CFRelease(sample);
		if (e) {
			printf("FAIL: %s %s: sample %u is refused: %d\n", s->name, scenario, i,
			       (int)e);
			good = false;
			break;
		}
		if (invalidate_after && i + 1 - first == invalidate_after)
			break;
	}
	if (invalidate_after) {
		VTDecompressionSessionInvalidate(session);
	} else {
		VTDecompressionSessionFinishDelayedFrames(session);
		VTDecompressionSessionWaitForAsynchronousFrames(session);
	}
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
	pthread_mutex_lock(&w->lock);
	if (invalidate_after) {
		good = good && !w->wrong && !w->duplicated && !w->unknown;
	} else {
		uint32_t expected = 0; /* the pictures that must come */

		for (uint32_t i = 0; i < s->count; i++) {
			/* After a jump, the leading pictures of the random access point (those
			 * shown before it) are skipped: the rule, not a loss. */
			bool skip = reset >= 0 && i >= (uint32_t)reset && s->pts[i] < s->pts[reset];

			if (i >= first && i < last && !skip) {
				missing += !w->seen[i];
				expected++;
				if (w->leading[i]) {
					outside++;
					printf("FAIL: %s: sample %u is skipped as leading, and is "
					       "not one\n",
					       s->name, i);
				}
			} else if (skip) {
				if (w->seen[i]) {
					outside++;
					printf("FAIL: %s: the leading sample %u is shown after a "
					       "jump\n",
					       s->name, i);
				}
				missing += !w->leading[i];
			} else {
				outside += w->seen[i] + w->leading[i];
			}
		}
		/* The order is the reference's: every picture of a decoded sample, as it came. With
		 * no reference there is none to compare with. */
		order = w->count <= expected;
		for (uint32_t i = 0, n = 0; order && s->reference && i < s->count; i++) {
			uint32_t k = s->order[i];
			bool skip = reset >= 0 && k >= (uint32_t)reset && s->pts[k] < s->pts[reset];

			if (k >= first && k < last && !skip)
				order = n >= w->count || w->order[n++] == k;
		}
		good = good && !w->wrong && !w->duplicated && !w->unknown && !w->dropped &&
		       !w->failed && !missing && !outside && order && w->count == expected;
	}
	if (!quiet || !good || w->unhashed) {
		char form[5], extra[12] = "";

		if (w->format)
			snprintf(extra, sizeof extra, " (%s)", fourcc(w->format, form));
		printf("session_host: %s %s: %s, %u pictures in %.3f s, %s, %u wrong, %u twice, %u "
		       "missing, "
		       "%u outside, %u unknown, %u dropped, %u failed, %u unhashed%s\n",
		       s->name, scenario, hardware ? "an entry with hardware" : "a software entry",
		       w->count, (double)(now_ms() - began) / 1e3,
		       !s->reference ? "of no reference"
		       : order	     ? "in the reference's order"
				     : "OUT OF ORDER",
		       w->wrong, w->duplicated, missing, outside, w->unknown, w->dropped, w->failed,
		       w->unhashed, extra);
	}
	pthread_mutex_unlock(&w->lock);
	pthread_mutex_destroy(&w->lock);
	if (!quiet)
		notes_print(marks, notes.count);
	free(w);
	return good;
}

struct one {
	struct stream *s;
	pthread_t thread;
	bool good;
};

static void *one_of_ten(void *argument)
{
	struct one *o = argument;

	o->good = play(o->s, "ten", 0, o->s->count, 0, 0, -1, true);
	return 0;
}

/* ---- main ---------------------------------------------------------------------------------------
 */

static bool wanted(const char *only, const char *scenario)
{
	return !only || strstr(only, scenario);
}

int main(int argc, char **argv)
{
	struct standin_setup setup = {.present = true, .delay_us = 500};
	struct standin_counts counts;
	struct stream stream[16], *first = NULL;
	const char *only = NULL;
	uint32_t streams = 0, fault_job = 0;
	int exit_code = 0;
	bool service = true, refused = false, faulted = false;
	int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--no-service"))
			setup.present = service = false;
		else if (!strcmp(argv[i], "--refuse-open"))
			setup.refuse_open = refused = true;
		else if (!strcmp(argv[i], "--fault") && i + 2 < argc) {
			setup.fault = argv[i + 1][0] == 'E'   ? ST_ERROR
				      : argv[i + 1][0] == 'H' ? ST_HANG
				      : argv[i + 1][0] == 'D' ? ST_DEAD
							      : ST_NONE;
			fault_job = (uint32_t)strtoul(argv[i + 2], NULL, 10);
			setup.fault_job = fault_job;
			i += 2;
		} else if (!strcmp(argv[i], "--delay") && i + 1 < argc)
			setup.delay_us = (uint32_t)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--only") && i + 1 < argc)
			only = argv[++i];
		else if (!strcmp(argv[i], "--md5"))
			lines = true;
		else if (argv[i][0] == '-' || streams == 16)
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
	pthread_mutex_init(&notes.lock, NULL);
	mhp_note = note;
	mhp_install(); /* VideoToolbox is here: the entries are made now, or not */
	printf("session_host: %s\n",
	       service ? (refused ? "the service is published and refuses the open"
				  : "the service is published")
		       : "the service is not published");

	/* The reference of every stream, and what the stand-in will write. */
	for (uint32_t f = 0; f < streams; f++)
		(void)reference_decode(&stream[f]);
	for (uint32_t f = 0; f < streams && !first; f++)
		if (stream[f].reference && stream[f].hardware)
			first = &stream[f];

	for (uint32_t f = 0; f < streams; f++) {
		struct stream *s = &stream[f];
		size_t marks;

		if (!s->reference) {
			/* Ours refuses it (start), and VideoToolbox finds nobody: there is no
			 * decoder. */
			if (!wanted(only, "plain"))
				continue;
			marks = notes.count;
			if (play(s, "refused", 0, s->count, 0, 0, -1, false))
				printf("session_host: %s: refused as it must be\n", s->name);
			else
				failures++;
			if (service && !refused)
				expect(notes_saying(marks, notes.count, "start", NOTES_FAILED) >= 1,
				       "our decoder was asked and refused");
			expect(notes_saying(marks, notes.count, "start", NOTES_SUCCEEDED) == 0,
			       "our decoder does not take it");
			continue;
		}
		if (!s->hardware) { /* hev1: the entry that has no hardware */
			if (!wanted(only, "hev1"))
				continue;
			marks = notes.count;
			if (!play(s, "hev1", 0, s->count, 0, 0, -1, false))
				failures++;
			if (service && !refused) /* the hardware entries take hev1 too */
				expect(notes_saying(marks, notes.count, "start", NOTES_SUCCEEDED) >=
					   1,
				       "our hardware entry takes hev1");
			else
				expect(notes_saying(marks, notes.count, "start in software",
						    NOTES_SUCCEEDED) >= 1,
				       "the entry without hardware takes hev1");
			continue;
		}
		if (wanted(only, "plain")) {
			size_t m = notes.count;

			if (!play(s, "plain", 0, s->count, 0, 0, -1, false))
				failures++;
			if (service && !refused) {
				expect(notes_saying(m, notes.count, "start", NOTES_SUCCEEDED) >= 1,
				       "our decoder starts");
				expect(notes_saying(m, notes.count,
						    "software decoder for now, reason",
						    NOTES_ANY) == 0,
				       "nothing goes to the software decoder");
			} else
				expect(notes_saying(m, notes.count, "start", NOTES_ANY) == 0,
				       "without the service our decoder is not asked");
		}
		if (wanted(only, "async") &&
		    !play(s, "async", 0, s->count, PLAY_ASYNCHRONOUS, 0, -1, false))
			failures++;
		if (wanted(only, "seek")) {
			uint32_t key = 0;
			bool sync;

			/* the first key picture after a third of the stream */
			for (uint32_t k = s->count / 3; k < s->count && !key; k++) {
				const uint8_t *data;
				size_t size;
				CMTime pts, dts;

				if (!hevc_file_sample(s->file, (CMItemCount)k, &data, &size, &pts,
						      &dts, &sync) &&
				    sync)
					key = k;
			}
			if (!key || !play(s, "seek", 0, s->count, PLAY_ASYNCHRONOUS, 0, key, false))
				failures++;
		}
		if (wanted(only, "invalidate") &&
		    !play(s, "invalidate", 0, s->count, PLAY_ASYNCHRONOUS, 6, -1, false))
			failures++;
		/* The fault is the stand-in's, by the number of a job: it meets the first stream
		 * only. */
		if (wanted(only, "fault") && setup.fault != ST_NONE && !faulted &&
		    fault_job < s->count) {
			size_t m = notes.count;
			bool good = play(s, "fault", 0, s->count, 0, 0, -1, false);

			if (!good)
				failures++;
			faulted = true;
			expect(notes_saying(m, notes.count, "software decoder for now, reason",
					    NOTES_ANY) +
				       notes_saying(m, notes.count,
						    "software decoder from now on, reason",
						    NOTES_ANY) >=
				   1,
			       "the software decoder takes over");
			if (setup.fault == ST_ERROR)
				expect(notes_saying(m, notes.count, "hardware again", NOTES_ANY) >=
					   1,
				       "the hardware comes back at the next key picture");
			else
				expect(notes_saying(m, notes.count, "hardware again", NOTES_ANY) ==
					   0,
				       "the hardware never comes back");
		}
		standin_finish_hangs();
	}
	if (first && wanted(only, "ten")) {
		struct one ones[TEN];
		uint64_t began = now_ms();
		uint32_t good = 0;

		for (i = 0; i < TEN; i++) {
			ones[i].s = first;
			ones[i].good = false;
			pthread_create(&ones[i].thread, NULL, one_of_ten, &ones[i]);
		}
		for (i = 0; i < TEN; i++) {
			pthread_join(ones[i].thread, NULL);
			good += ones[i].good;
		}
		printf("session_host: %s ten: %d of %d sessions right in %.3f s\n", first->name,
		       good, TEN, (double)(now_ms() - began) / 1e3);
		if (good != TEN)
			failures++;
	}
	standin_finish_hangs();
	if (!standin_quiet())
		failures++;
	counts = standin_counts();
	if (counts.violations) {
		printf("FAIL: %u arguments the interface does not allow\n", counts.violations);
		failures++;
	}
	if (service && !refused) {
		expect(counts.opens >= 1 && counts.submits >= 1,
		       "the decoder opened the service and gave jobs");
	} else {
		expect(counts.opens == 0 && counts.submits == 0, "no open, no job");
		expect(counts.matches >= 1, "the service was looked for");
		if (refused)
			expect(counts.refused >= 1, "the open was refused");
	}
	printf("session_host: stand-in: %u matches, %u opens (%u refused), %u buffers, %u frees, "
	       "%u sessions closed; "
	       "%u syncs of %.1f MiB (bitstreams %.1f, frames %.1f); %u jobs: %u done, %u in "
	       "error, %u dead, "
	       "%u never answered; %u waits; a job %.0f us\n",
	       counts.matches, counts.opens, counts.refused, counts.buffers, counts.frees,
	       counts.closes, counts.syncs, counts.sync_bytes / 1048576.0,
	       counts.bitstream_bytes / 1048576.0, counts.frame_bytes / 1048576.0, counts.jobs,
	       counts.done, counts.errors, counts.dead, counts.hung, counts.waits,
	       counts.done ? (double)counts.decode_us / counts.done : 0.0);
	{
		size_t registered = notes_saying(0, notes.count, "registered", 0),
		       without = notes_saying(0, notes.count, "registered without hardware", 0);

		printf("session_host: notes: %zu registered, %zu registered without hardware, %zu "
		       "starts\n",
		       registered, without,
		       notes_saying(0, notes.count, "start", 0) +
			   notes_saying(0, notes.count, "start in software", 0));
		expect(registered == (service && !refused ? 3 : 0),
		       "the hardware entries follow the service");
		expect(without == 2, "the entries without hardware are always made");
	}
	for (uint32_t f = 0; f < streams; f++)
		reference_unload(&stream[f]);
	standin_stop();
	printf("session_host: failures %d\n", failures);
	exit_code = failures ? 1 : 0;
	return exit_code;
}
