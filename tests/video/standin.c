/*
 * standin.c: the kernel's HEVC service in a process (standin.h).
 *
 * One lock keeps the tables; one thread answers the jobs in the order they came, after a delay,
 * as the decoder would. The functions of IOKit are defined here with the declarations of the SDK,
 * so that the layer that calls them (tools/video/hevc/src/kern_dtv.c) is the one that runs: the
 * harness links no IOKit, and a wrong name is a link error, not a call to the kernel.
 *
 * SPDX-License-Identifier: MIT
 */
#include "standin.h"
#include "hevcfe.h"

#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../kexts/DtvGraphics/dtv_hevc_uapi.h"

enum { MOST_BUFFERS = 256, MOST_CONNECTIONS = 64, MOST_SESSIONS = 32 };
enum { MOST_JOBS = 8192, MOST_PICTURES = 4096, PAGE = 16384 };
enum { CONNECTION_BASE = 0x1000 }; /* what an io_connect_t is worth here: base + index */
enum { SERVICE = 0x5e21ce };	   /* and the io_service_t */
enum { MAX_WIDTH = 4096, MAX_HEIGHT = 2176, MAX_LUMA = 8912896, MAX_DEPTH = 10, MAX_SESSIONS = 16 };
enum { MOST_BYTES = 64u << 20 }; /* of one buffer */

struct buffer {
	uint8_t *map;
	size_t size;	 /* asked */
	size_t mapping;	 /* mapped: whole pages */
	size_t synced;	 /* bytes the CPU made current since a job last took them */
	uint32_t handle; /* from 1 */
	bool alive, released, mapped;
};

struct connection;

struct session {
	struct connection *owner;
	uint32_t id; /* from 1 */
	uint32_t width, height, depth, frames, bitstreams;
	uint32_t frame[MH_MAX_FRAMES], bitstream[MH_MAX_BITSTREAMS]; /* handles */
	uint64_t written[MH_MAX_FRAMES]; /* the job that decodes there: its serial, 0 when none */
	bool open;
};

struct job {
	struct mh_job request;
	uint64_t serial, began, ended; /* times in microseconds */
	uint32_t number;	       /* from 0, in order of submission */
	int64_t picture;	       /* in the table of pictures; -1 when not known */
	enum mh_state state;
	bool used, queued;
};

struct connection {
	struct buffer buffer[MOST_BUFFERS];
	bool alive;
};

struct picture {
	CVPixelBufferRef buffer;
	uint64_t hash;
	uint16_t left, top;
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	pthread_t worker;
	struct standin_setup setup;
	struct standin_counts counts;
	struct connection connection[MOST_CONNECTIONS];
	struct session session[MOST_SESSIONS];
	struct job job[MOST_JOBS];
	struct picture picture[MOST_PICTURES];
	size_t pictures;
	uint64_t serial;				/* the last one given */
	uint32_t jobs;					/* submitted, for the fault's count */
	int32_t connections, sessions, queued, buffers; /* alive */
	bool stopping, dead, hung;
	int64_t hung_job; /* the job never answered; -1: none */
} *st;

/* ---- helpers -----------------------------------------------------------------------------------
 */

static void violation(const char *what)
{
	st->counts.violations++;
	printf("stand-in: refused: %s\n", what);
}

static uint64_t now_us(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000 + (uint64_t)now.tv_nsec / 1000;
}

uint64_t standin_hash(const uint8_t *data, size_t size)
{
	uint64_t hash = 0xcbf29ce484222325;

	for (size_t i = 0; i < size; i++)
		hash = (hash ^ data[i]) * 0x100000001b3;
	return hash;
}

static struct connection *connection_of(io_connect_t connect)
{
	if (connect < CONNECTION_BASE || connect >= CONNECTION_BASE + MOST_CONNECTIONS ||
	    !st->connection[connect - CONNECTION_BASE].alive)
		return NULL;
	return &st->connection[connect - CONNECTION_BASE];
}

static struct session *session_of(struct connection *c, uint32_t id)
{
	if (!id || id > MOST_SESSIONS || !st->session[id - 1].open ||
	    st->session[id - 1].owner != c)
		return NULL;
	return &st->session[id - 1];
}

static struct buffer *buffer_of(struct connection *c, uint32_t handle)
{
	if (!handle || handle >= MOST_BUFFERS || !c->buffer[handle].alive)
		return NULL;
	return &c->buffer[handle];
}

/* Whether an open session, or a job still queued, of the connection names the buffer. The lock
 * is held. */
static bool held(struct connection *c, uint32_t handle)
{
	for (uint32_t i = 0; i < MOST_SESSIONS; i++) {
		const struct session *s = &st->session[i];

		if (!s->open || s->owner != c)
			continue;
		for (uint32_t f = 0; f < s->frames; f++)
			if (s->frame[f] == handle)
				return true;
		for (uint32_t t = 0; t < s->bitstreams; t++)
			if (s->bitstream[t] == handle)
				return true;
	}
	for (uint32_t j = 0; j < MOST_JOBS; j++) {
		const struct job *job = &st->job[j];
		const struct session *s;

		if (!job->used || !job->queued)
			continue;
		s = &st->session[job->request.session - 1];
		if (s->owner == c && (s->frame[job->request.frame] == handle ||
				      s->bitstream[job->request.bitstream] == handle))
			return true;
	}
	return false;
}

/* Gives back what FREE asked for and nothing holds any more. The lock is held. */
static void settle(struct connection *c)
{
	for (uint32_t h = 1; h < MOST_BUFFERS; h++) {
		struct buffer *b = &c->buffer[h];

		if (b->alive && b->released && !held(c, h)) {
			if (b->mapped)
				munmap(b->map, b->mapping);
			*b = (struct buffer){0};
			st->buffers--;
		}
	}
}

/* Every connection, the closed ones too: a buffer they gave back may wait for a job. */
static void settle_all(void)
{
	for (uint32_t i = 0; i < MOST_CONNECTIONS; i++)
		settle(&st->connection[i]);
}

/* Whether a job still queued was given to the session record. The lock is held. */
static bool session_busy(uint32_t id)
{
	for (uint32_t j = 0; j < MOST_JOBS; j++)
		if (st->job[j].used && st->job[j].queued && st->job[j].request.session == id)
			return true;
	return false;
}

static struct job *first_queued(void)
{
	struct job *first = NULL;

	for (uint32_t i = 0; i < MOST_JOBS; i++) {
		struct job *j = &st->job[i];

		if (j->used && j->queued && (!first || j->serial < first->serial))
			first = j;
	}
	return first;
}

/* The job's answer, and what it counts as. The lock is held. */
static void answer(struct job *j, enum mh_state state)
{
	j->state = state;
	j->queued = false;
	j->ended = now_us();
	st->counts.decode_us += j->ended - j->began;
	if (state == MH_DONE)
		st->counts.done++;
	else if (state == MH_ERROR)
		st->counts.errors++;
	else if (state == MH_DEAD)
		st->counts.dead++;
}

/* ---- the pictures ------------------------------------------------------------------------------
 */

bool standin_picture(uint64_t hash, CVPixelBufferRef picture, uint16_t left, uint16_t top)
{
	bool good;

	pthread_mutex_lock(&st->lock);
	good = st->pictures < MOST_PICTURES;
	if (good)
		st->picture[st->pictures++] =
		    (struct picture){.buffer = (CVPixelBufferRef)(void *)CFRetain(picture),
				     .hash = hash,
				     .left = left,
				     .top = top};
	else
		violation("too many pictures for the table");
	pthread_mutex_unlock(&st->lock);
	return good;
}

static int64_t picture_of(uint64_t hash)
{
	for (size_t i = 0; i < st->pictures; i++)
		if (st->picture[i].hash == hash)
			return (int64_t)i;
	return -1;
}

/* One sample of a plane: 8 bits as a byte, 10 bits in the high bits of a word. */
static uint32_t sample(const uint8_t *plane, size_t row_bytes, bool ten, uint32_t x, uint32_t y)
{
	if (ten)
		return ((const uint16_t *)(plane + (size_t)y * row_bytes))[x] >> 6;
	return plane[(size_t)y * row_bytes + x];
}

/* The decoder's columns: luma rows then chroma rows in each, 128 bytes a row (96 samples of 10
 * bits in 32 words). The picture is the visible one: it lands at (left, top) of the coded frame. */
static void sand_write(uint8_t *frame, size_t bytes, const struct session *s,
		       CVPixelBufferRef picture, uint16_t left, uint16_t top)
{
	struct hfe_sizes z;
	const uint8_t *y, *c;
	size_t y_row, c_row;
	uint32_t per, rows, width, height;
	bool ten = s->depth == 10;

	if (hfe_sizes(s->width, s->height, s->depth, &z) || z.output > bytes) {
		violation("a frame too small for its session");
		return;
	}
	if (CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly)) {
		violation("a picture that cannot be read");
		return;
	}
	y = CVPixelBufferGetBaseAddressOfPlane(picture, 0);
	c = CVPixelBufferGetBaseAddressOfPlane(picture, 1);
	y_row = CVPixelBufferGetBytesPerRowOfPlane(picture, 0);
	c_row = CVPixelBufferGetBytesPerRowOfPlane(picture, 1);
	width = (uint32_t)CVPixelBufferGetWidth(picture);
	height = (uint32_t)CVPixelBufferGetHeight(picture);
	per = ten ? 96 : 128;
	rows = z.chroma_offset / 128;
	if (!y || !c || !y_row || !c_row || (width & 1) || (height & 1)) {
		violation("a picture without two planes");
		CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
		return;
	}

	for (uint32_t column = 0; column < z.columns; column++) {
		uint8_t *base = frame + (size_t)column * z.luma_pitch;

		for (uint32_t r = 0; r < rows; r++) {
			uint8_t *line = base + (size_t)r * 128;
			uint32_t x0 = column * per;
			uint32_t word[32] = {0};

			for (uint32_t x = 0; x < per; x++) {
				uint32_t sx = x0 + x, value = 0;

				if (sx >= left && sx < left + width && r >= top && r < top + height)
					value = sample(y, y_row, ten, sx - left, r - top);
				if (ten)
					word[x / 3] |= value << (10 * (x % 3));
				else
					line[x] = (uint8_t)value;
			}
			if (ten)
				memcpy(line, word, sizeof word);
		}
		for (uint32_t r = 0; r < rows / 2; r++) {
			uint8_t *line = base + z.chroma_offset + (size_t)r * 128;
			uint32_t x0 = column * per / 2;
			uint32_t word[32] = {0};

			for (uint32_t k = 0; k < per / 2; k++) {
				uint32_t sx = x0 + k, cb = 0, cr = 0;

				if (sx >= left / 2 && sx < (left + width) / 2 && r >= top / 2 &&
				    r < (top + height) / 2) {
					cb =
					    sample(c, c_row, ten, 2 * (sx - left / 2), r - top / 2);
					cr = sample(c, c_row, ten, 2 * (sx - left / 2) + 1,
						    r - top / 2);
				}
				if (ten) {
					word[(2 * k) / 3] |= cb << (10 * ((2 * k) % 3));
					word[(2 * k + 1) / 3] |= cr << (10 * ((2 * k + 1) % 3));
				} else {
					line[2 * k] = (uint8_t)cb;
					line[2 * k + 1] = (uint8_t)cr;
				}
			}
			if (ten)
				memcpy(line, word, sizeof word);
		}
	}
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
}

/* ---- the thread --------------------------------------------------------------------------------
 */

/* What the decoder does with the job: its picture lands in its frame. The lock is held. */
static void decode(struct job *j)
{
	struct session *s = &st->session[j->request.session - 1];
	struct buffer *b = buffer_of(s->owner, s->frame[j->request.frame]);
	const struct picture *p = j->picture >= 0 ? &st->picture[j->picture] : NULL;

	if (!b || !p)
		violation("a job without a frame its session made, or with a bitstream that is not "
			  "known");
	else {
		sand_write(b->map, b->size, s, p->buffer, p->left, p->top);
	}
}

static void *decode_thread(void *argument)
{
	(void)argument;
	pthread_mutex_lock(&st->lock);
	for (;;) {
		struct job *j = first_queued();

		while (!st->stopping && (!j || st->hung)) {
			pthread_cond_wait(&st->changed, &st->lock);
			j = first_queued();
		}
		if (st->stopping)
			break;
		j->queued = false;
		st->queued--;
		pthread_mutex_unlock(&st->lock);
		if (st->setup.delay_us)
			usleep(st->setup.delay_us);
		pthread_mutex_lock(&st->lock);
		if (st->setup.fault == ST_DEAD && j->number >= st->setup.fault_job) {
			/* The decoder is gone: this job, all behind it, and every one to come. */
			st->dead = true;
			for (uint32_t i = 0; i < MOST_JOBS; i++)
				if (st->job[i].used && st->job[i].queued) {
					answer(&st->job[i], MH_DEAD);
					st->queued--;
				}
		}
		if (st->dead)
			answer(j, MH_DEAD);
		else if (st->setup.fault == ST_ERROR && j->number == st->setup.fault_job)
			answer(j, MH_ERROR);
		else {
			decode(j);
			answer(j, MH_DONE);
		}
		settle_all();
		pthread_cond_broadcast(&st->changed);
	}
	pthread_mutex_unlock(&st->lock);
	return 0;
}

/* ---- IOKit -------------------------------------------------------------------------------------
 */

CFMutableDictionaryRef IOServiceMatching(const char *name)
{
	if (!name || strcmp(name, "DtvMetalAccelerator")) {
		violation("a matching for another service than DtvMetalAccelerator");
		return NULL;
	}
	return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
					 &kCFTypeDictionaryValueCallBacks);
}

io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching)
{
	io_service_t service = 0;

	(void)mainPort;
	if (!matching)
		return 0;
	CFRelease(matching); /* the call consumes it */
	if (!st)
		return 0;
	pthread_mutex_lock(&st->lock);
	st->counts.matches++; /* looked for: the count of it is asked for */
	if (st->setup.present)
		service = SERVICE;
	pthread_mutex_unlock(&st->lock);
	return service;
}

kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type,
			    io_connect_t *connect)
{
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	if (!connect || service != SERVICE) {
		violation("an open of what is not the service");
		r = kIOReturnBadArgument;
	} else if (owningTask != mach_task_self()) {
		violation("an open for another task");
		r = kIOReturnNotPermitted;
	} else if (type != DTV_HEVC_CONNECT_TYPE) {
		violation("an open with another type than DTV_HEVC_CONNECT_TYPE");
		r = kIOReturnUnsupported;
	} else if (st->setup.refuse_open) {
		st->counts.refused++; /* what a Sandbox does: nothing is said */
		r = kIOReturnNotPermitted;
	} else {
		uint32_t index;

		for (index = 0; index < MOST_CONNECTIONS && st->connection[index].alive; index++)
			;
		if (index == MOST_CONNECTIONS)
			r = kIOReturnNoResources;
		else {
			memset(&st->connection[index], 0, sizeof st->connection[index]);
			st->connection[index].alive = true;
			st->connections++;
			st->counts.opens++;
			*connect = CONNECTION_BASE + index;
		}
	}
	pthread_mutex_unlock(&st->lock);
	return r;
}

kern_return_t IOServiceClose(io_connect_t connect)
{
	struct connection *c;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	if (!c) {
		violation("a close of a connection that is not open");
		r = kIOReturnBadArgument;
	} else {
		for (uint32_t i = 0; i < MOST_SESSIONS; i++) {
			struct session *s = &st->session[i];

			if (s->open && s->owner == c) {
				violation("a connection closed with a session open");
				s->open = false;
				st->sessions--;
			}
		}
		settle(c);
		for (uint32_t h = 1; h < MOST_BUFFERS; h++)
			if (c->buffer[h].alive && !c->buffer[h].released) {
				violation("a connection closed with a buffer it did not give back");
				if (c->buffer[h].mapped)
					munmap(c->buffer[h].map, c->buffer[h].mapping);
				c->buffer[h] = (struct buffer){0};
				st->buffers--;
			}
		/* The others were given back, and a job that never ended holds them: they go when
		 * it does, as the kernel does. */
		c->alive = false;
		st->connections--;
	}
	pthread_mutex_unlock(&st->lock);
	return r;
}

kern_return_t IOObjectRelease(io_object_t object)
{
	if (object != SERVICE)
		violation("a release of what the service did not give");
	return kIOReturnSuccess;
}

kern_return_t IOConnectCallStructMethod(io_connect_t connect, uint32_t selector,
					const void *inputStruct, size_t inputStructCnt,
					void *outputStruct, size_t *outputStructCnt)
{
	struct connection *c;
	struct mh_caps *caps;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	if (!c) {
		violation("a call on a connection that is not open");
		r = kIOReturnBadArgument;
	} else if (selector != MH_SEL_QUERY || inputStruct || inputStructCnt || !outputStruct ||
		   !outputStructCnt || *outputStructCnt < sizeof(struct mh_caps)) {
		violation("MH_SEL_QUERY is the only selector with a structure out");
		r = kIOReturnBadArgument;
	} else {
		caps = outputStruct;
		*caps = (struct mh_caps){.version = MH_VERSION,
					 .available = !st->dead,
					 .max_width = MAX_WIDTH,
					 .max_height = MAX_HEIGHT,
					 .max_luma = MAX_LUMA,
					 .max_depth = MAX_DEPTH,
					 .max_sessions = MAX_SESSIONS};
		*outputStructCnt = sizeof *caps;
	}
	pthread_mutex_unlock(&st->lock);
	return r;
}

kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
				   mach_vm_address_t *atAddress, mach_vm_size_t *ofSize,
				   IOOptionBits options)
{
	struct connection *c;
	struct buffer *b;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	b = c ? buffer_of(c, memoryType) : NULL;
	if (!b) {
		violation("a mapping of a buffer that is not the connection's");
		r = kIOReturnBadArgument;
	} else if (intoTask != mach_task_self() || options != kIOMapAnywhere) {
		violation("a mapping into another task, or not anywhere");
		r = kIOReturnBadArgument;
	} else if (b->mapped || b->released) {
		violation("a buffer mapped twice, or mapped after FREE");
		r = kIOReturnBadArgument;
	} else {
		size_t bytes = (b->size + PAGE - 1) / PAGE * PAGE; /* whole host pages, zeroed */

		b->map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if (b->map == MAP_FAILED) {
			b->map = NULL;
			r = kIOReturnNoResources;
		} else {
			b->mapping = bytes;
			b->mapped = true;
			*atAddress = (mach_vm_address_t)b->map;
			*ofSize = bytes;
		}
	}
	pthread_mutex_unlock(&st->lock);
	return r;
}

kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType,
				     task_port_t fromTask, mach_vm_address_t atAddress)
{
	struct connection *c;
	struct buffer *b;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	b = c ? buffer_of(c, memoryType) : NULL;
	if (!b) {
		violation("an unmapping of a buffer that is not the connection's");
		r = kIOReturnBadArgument;
	} else if (fromTask != mach_task_self() || !b->mapped ||
		   (mach_vm_address_t)b->map != atAddress) {
		violation("an unmapping of what was not mapped there");
		r = kIOReturnBadArgument;
	} else {
		munmap(b->map, b->mapping);
		b->map = NULL;
		b->mapping = 0;
		b->mapped = false;
	}
	pthread_mutex_unlock(&st->lock);
	return r;
}

/* Whether one of the connection's open sessions names the handle as a bitstream. The lock is
 * held. */
static bool is_bitstream(struct connection *c, uint32_t handle)
{
	for (uint32_t i = 0; i < MOST_SESSIONS; i++) {
		const struct session *s = &st->session[i];

		if (!s->open || s->owner != c)
			continue;
		for (uint32_t t = 0; t < s->bitstreams; t++)
			if (s->bitstream[t] == handle)
				return true;
	}
	return false;
}

kern_return_t IOConnectCallScalarMethod(io_connect_t connect, uint32_t selector,
					const uint64_t *input, uint32_t inputCnt, uint64_t *output,
					uint32_t *outputCnt)
{
	struct connection *c;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	if (!c) {
		violation("a call on a connection that is not open");
		r = kIOReturnBadArgument;
		goto out;
	}
	switch (selector) {
	case MH_SEL_BUFFER: {
		uint32_t h, alive = 0;

		for (h = 1; h < MOST_BUFFERS; h++)
			alive += c->buffer[h].alive;
		if (inputCnt != 1 || !input || !output || !outputCnt || *outputCnt < 1) {
			violation("MH_SEL_BUFFER: one scalar in, one out");
			r = kIOReturnBadArgument;
			break;
		}
		if (!input[0] || input[0] > MOST_BYTES) {
			violation("MH_SEL_BUFFER: a size the service does not give");
			r = kIOReturnNoResources;
			break;
		}
		if (alive >= MH_MAX_BUFFERS) {
			violation("more buffers of one connection than MH_MAX_BUFFERS");
			r = kIOReturnNoResources;
			break;
		}
		for (h = 1; h < MOST_BUFFERS && c->buffer[h].alive; h++)
			;
		c->buffer[h] =
		    (struct buffer){.handle = h, .size = (size_t)input[0], .alive = true};
		st->buffers++;
		st->counts.buffers++;
		output[0] = h;
		*outputCnt = 1;
		break;
	}
	case MH_SEL_FREE: {
		struct buffer *b = inputCnt == 1 && input ? buffer_of(c, (uint32_t)input[0]) : NULL;

		if (!b || b->released) {
			violation("MH_SEL_FREE: a buffer that is not alive");
			r = kIOReturnBadArgument;
			break;
		}
		b->released = true; /* given back once no session uses it */
		st->counts.frees++;
		settle(c);
		break;
	}
	case MH_SEL_SYNC: {
		struct buffer *b = inputCnt == 2 && input ? buffer_of(c, (uint32_t)input[0]) : NULL;

		if (!b || b->released || input[1] > b->size) {
			violation("MH_SEL_SYNC: not the handle and the bytes of an alive buffer");
			r = kIOReturnBadArgument;
			break;
		}
		b->synced = (size_t)input[1];
		st->counts.syncs++;
		st->counts.sync_bytes += input[1];
		if (is_bitstream(c, b->handle))
			st->counts.bitstream_bytes += input[1];
		else
			st->counts.frame_bytes += input[1];
		break;
	}
	case MH_SEL_CLOSE: {
		struct session *s =
		    inputCnt == 1 && input ? session_of(c, (uint32_t)input[0]) : NULL;

		if (!s) {
			violation("MH_SEL_CLOSE: a session that is not the connection's");
			r = kIOReturnBadArgument;
			break;
		}
		s->open = false;
		st->sessions--;
		st->counts.closes++;
		settle(c);
		break;
	}
	case MH_SEL_WAIT: {
		struct session *s = inputCnt == 3 && input && output && outputCnt && *outputCnt >= 2
					? session_of(c, (uint32_t)input[0])
					: NULL;
		struct job *j = NULL;
		struct timespec deadline;

		if (!s) {
			violation(
			    "MH_SEL_WAIT: session, serial and timeout in; state and time out");
			r = kIOReturnBadArgument;
			break;
		}
		for (uint32_t i = 0; i < MOST_JOBS && !j; i++)
			if (st->job[i].used && st->job[i].serial == input[1] &&
			    st->job[i].request.session == s->id)
				j = &st->job[i];
		if (!j) {
			violation("MH_SEL_WAIT: a job that was not submitted to the session");
			r = kIOReturnBadArgument;
			break;
		}
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += (time_t)(input[2] / 1000000);
		deadline.tv_nsec += (long)(input[2] % 1000000) * 1000;
		if (deadline.tv_nsec >= 1000000000) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000;
		}
		st->counts.waits++;
		while (j->state == MH_PENDING &&
		       !pthread_cond_timedwait(&st->changed, &st->lock, &deadline))
			;
		if (j->state == MH_PENDING) {
			r = kIOReturnTimeout;
			break;
		}
		output[0] = (uint64_t)j->state;
		output[1] = j->ended - j->began;
		*outputCnt = 2;
		break;
	}
	default:
		violation("a scalar selector the interface does not have");
		r = kIOReturnBadArgument;
	}
out:
	pthread_mutex_unlock(&st->lock);
	return r;
}

kern_return_t IOConnectCallMethod(io_connect_t connect, uint32_t selector,
				  const uint64_t *inputScalar, uint32_t inputScalarCnt,
				  const void *inputStruct, size_t inputStructCnt,
				  uint64_t *outputScalar, uint32_t *outputScalarCnt,
				  void *outputStruct, size_t *outputStructCnt)
{
	struct connection *c;
	kern_return_t r = kIOReturnSuccess;

	pthread_mutex_lock(&st->lock);
	c = connection_of(connect);
	if (!c) {
		violation("a call on a connection that is not open");
		r = kIOReturnBadArgument;
		goto out;
	}
	if (inputScalarCnt || inputScalar || outputStruct || outputStructCnt || !inputStruct ||
	    !outputScalar || !outputScalarCnt || *outputScalarCnt < 1) {
		violation("a structure selector: a structure in, one scalar out");
		r = kIOReturnBadArgument;
		goto out;
	}
	switch (selector) {
	case MH_SEL_OPEN: {
		struct mh_open open;
		struct hfe_sizes z;
		struct session *s;
		uint32_t i, f, t;

		if (inputStructCnt != sizeof open) {
			violation("MH_SEL_OPEN: struct mh_open in");
			r = kIOReturnBadArgument;
			break;
		}
		memcpy(&open, inputStruct, sizeof open);
		if (open.version != MH_VERSION || open.width < 16 || open.height < 16 ||
		    open.width > MAX_WIDTH || open.height > MAX_HEIGHT ||
		    (uint64_t)open.width * open.height > MAX_LUMA ||
		    (open.depth != 8 && open.depth != 10) || !open.frames ||
		    open.frames > MH_MAX_FRAMES || !open.bitstreams ||
		    open.bitstreams > MH_MAX_BITSTREAMS ||
		    hfe_sizes(open.width, open.height, open.depth, &z)) {
			violation("MH_SEL_OPEN: a version, size, depth or count the interface does "
				  "not have");
			r = kIOReturnBadArgument;
			break;
		}
		/* Every frame and bitstream: a free buffer of the connection, large enough, named
		 * once. */
		for (f = 0; f < open.frames + open.bitstreams && !r; f++) {
			bool frame = f < open.frames;
			uint32_t handle =
			    frame ? open.frame_bo[f] : open.bitstream_bo[f - open.frames];
			uint32_t before = frame ? f : f - open.frames;
			const uint32_t *all = frame ? open.frame_bo : open.bitstream_bo;
			struct buffer *b = buffer_of(c, handle);

			if (!b || b->released || b->size < (frame ? z.output : z.bitstream) ||
			    held(c, handle)) {
				violation("MH_SEL_OPEN: a handle that is not a free buffer of the "
					  "connection, or a "
					  "small one");
				r = kIOReturnBadArgument;
			}
			for (t = 0; t < before; t++)
				if (all[t] == handle) {
					violation("MH_SEL_OPEN: a buffer named twice");
					r = kIOReturnBadArgument;
				}
		}
		if (r)
			break;
		for (i = 0; i < MOST_SESSIONS && (st->session[i].open || session_busy(i + 1)); i++)
			;
		if (i == MOST_SESSIONS) {
			r = kIOReturnNoResources;
			break;
		}
		s = &st->session[i];
		memset(s, 0, sizeof *s);
		s->owner = c;
		s->id = i + 1;
		s->width = open.width;
		s->height = open.height;
		s->depth = open.depth;
		s->frames = open.frames;
		s->bitstreams = open.bitstreams;
		memcpy(s->frame, open.frame_bo, sizeof s->frame);
		memcpy(s->bitstream, open.bitstream_bo, sizeof s->bitstream);
		s->open = true;
		st->sessions++;
		outputScalar[0] = s->id;
		*outputScalarCnt = 1;
		break;
	}
	case MH_SEL_SUBMIT: {
		struct mh_job request;
		struct session *s;
		struct buffer *bit;
		struct job *j = NULL;
		uint32_t i;

		if (inputStructCnt < sizeof request) {
			violation("MH_SEL_SUBMIT: struct mh_job in");
			r = kIOReturnBadArgument;
			break;
		}
		memcpy(&request, inputStruct, sizeof request);
		if (request.version != MH_VERSION || request.fifo_entries > MH_MAX_FIFO ||
		    inputStructCnt !=
			sizeof request + (size_t)request.fifo_entries * sizeof(uint64_t)) {
			violation("MH_SEL_SUBMIT: the job and its entries");
			r = kIOReturnBadArgument;
			break;
		}
		s = session_of(c, request.session);
		if (!s) {
			violation("MH_SEL_SUBMIT: a session that is not the connection's");
			r = kIOReturnBadArgument;
			break;
		}
		if (st->dead) {
			r = kIOReturnNotReady; /* the decoder was given up */
			break;
		}
		bit = buffer_of(c, s->bitstream[request.bitstream]);
		if (request.bitstream >= s->bitstreams || request.frame >= s->frames ||
		    request.ref_count > MH_MAX_REFS || request.log2_ctb < 4 ||
		    request.log2_ctb > 6 || (request.config2 & 15) != s->depth ||
		    (request.config2 >> 10 & 7) != request.log2_ctb || !request.segments ||
		    (request.has_collocated && request.collocated >= request.ref_count) || !bit ||
		    !buffer_of(c, s->frame[request.frame])) {
			violation("MH_SEL_SUBMIT: a job outside dtv_hevc_uapi.h");
			r = kIOReturnBadArgument;
			break;
		}
		for (i = 0; i < MH_MAX_REFS && !r; i++) {
			if (request.ref_frame[i] >= s->frames) {
				violation(
				    "MH_SEL_SUBMIT: a reference outside the session's frames");
				r = kIOReturnBadArgument;
			} else if (i < request.ref_count &&
				   (request.ref_frame[i] == request.frame ||
				    !s->written[request.ref_frame[i]])) {
				/* A job that came before decodes it: it may still be pending. */
				violation("MH_SEL_SUBMIT: a reference no job of the session "
					  "decodes, or the "
					  "job's own frame");
				r = kIOReturnBadArgument;
			}
		}
		if (!r && (!request.bitstream_bytes || request.bitstream_bytes > bit->synced)) {
			violation("MH_SEL_SUBMIT: a bitstream the CPU did not make current");
			r = kIOReturnBadArgument;
		}
		/* The frame is nobody's: no job pending writes it, and none reads it. */
		for (i = 0; i < MOST_JOBS && !r; i++) {
			const struct job *q = &st->job[i];
			uint32_t k;

			if (!q->used || !q->queued || q->request.session != request.session)
				continue;
			if (q->request.frame == request.frame) {
				violation("MH_SEL_SUBMIT: a frame that a pending job writes");
				r = kIOReturnBadArgument;
			}
			for (k = 0; k < q->request.ref_count && !r; k++)
				if (q->request.ref_frame[k] == request.frame) {
					violation(
					    "MH_SEL_SUBMIT: a frame that a pending job reads");
					r = kIOReturnBadArgument;
				}
		}
		if (r)
			break;
		for (i = 0; i < MOST_JOBS && st->job[i].used; i++)
			;
		if (i == MOST_JOBS) {
			r = kIOReturnBusy; /* the queue is full */
			break;
		}
		j = &st->job[i];
		*j = (struct job){.request = request,
				  .serial = ++st->serial,
				  .began = now_us(),
				  .number = st->jobs++,
				  .used = true,
				  .state = MH_PENDING};
		s->written[request.frame] = j->serial;
		j->picture = picture_of(standin_hash(bit->map, request.bitstream_bytes));
		if (j->picture < 0)
			violation(
			    "MH_SEL_SUBMIT: a bitstream that is not a sample the harness gave");
		bit->synced = 0;
		if (st->setup.fault == ST_HANG && j->number == st->setup.fault_job) {
			st->hung = true; /* the decoder takes it and never answers */
			st->hung_job = i;
			st->counts.hung++;
		} else {
			j->queued = true;
			st->queued++;
		}
		outputScalar[0] = j->serial;
		*outputScalarCnt = 1;
		st->counts.submits++;
		pthread_cond_broadcast(&st->changed);
		break;
	}
	default:
		violation("a structure selector the interface does not have");
		r = kIOReturnBadArgument;
	}
out:
	pthread_mutex_unlock(&st->lock);
	return r;
}

/* ---- the harness -------------------------------------------------------------------------------
 */

void standin_setup(const struct standin_setup *setup)
{
	if (st)
		return;
	st = calloc(1, sizeof *st);
	if (!st) {
		fprintf(stderr, "stand-in: out of memory\n");
		exit(2);
	}
	st->setup = *setup;
	st->hung_job = -1;
	pthread_mutex_init(&st->lock, NULL);
	pthread_cond_init(&st->changed, NULL);
	if (pthread_create(&st->worker, NULL, decode_thread, NULL)) {
		fprintf(stderr, "stand-in: no thread\n");
		exit(2);
	}
}

void standin_finish_hangs(void)
{
	pthread_mutex_lock(&st->lock);
	if (st->hung_job >= 0) {
		answer(&st->job[st->hung_job], MH_ERROR);
		st->hung_job = -1;
	}
	for (uint32_t i = 0; i < MOST_JOBS; i++)
		if (st->job[i].used && st->job[i].queued) {
			answer(&st->job[i], MH_ERROR);
			st->queued--;
		}
	st->hung = false;
	settle_all();
	pthread_cond_broadcast(&st->changed);
	pthread_mutex_unlock(&st->lock);
}

struct standin_counts standin_counts(void)
{
	struct standin_counts counts;

	pthread_mutex_lock(&st->lock);
	counts = st->counts;
	counts.jobs = st->jobs;
	counts.pending = (uint32_t)st->queued;
	pthread_mutex_unlock(&st->lock);
	return counts;
}

bool standin_quiet(void)
{
	int alive = 0, open = 0, queued = 0;
	bool hung;

	pthread_mutex_lock(&st->lock);
	for (uint32_t i = 0; i < MOST_CONNECTIONS; i++)
		alive += st->connection[i].alive;
	for (uint32_t i = 0; i < MOST_SESSIONS; i++)
		open += st->session[i].open;
	queued = st->queued;
	hung = st->hung_job >= 0;
	if (alive || st->buffers || open || queued || hung)
		printf(
		    "stand-in: left: %d connections, %d buffers, %d sessions, %d jobs pending%s\n",
		    alive, st->buffers, open, queued, hung ? ", a job never answered" : "");
	pthread_mutex_unlock(&st->lock);
	return !alive && !st->buffers && !open && !queued && !hung;
}

void standin_stop(void)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->lock);
	st->stopping = true;
	pthread_cond_broadcast(&st->changed);
	pthread_mutex_unlock(&st->lock);
	pthread_join(st->worker, NULL);
	for (size_t i = 0; i < st->pictures; i++)
		CFRelease(st->picture[i].buffer);
	free(st);
	st = NULL;
}
