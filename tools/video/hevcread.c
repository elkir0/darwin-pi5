/*
 * hevcread.c: an MP4 or MOV file of HEVC as CoreMedia sample buffers (hevcread.h).
 *
 * Everything read from the file goes through a cursor that refuses to pass the end of its box, so
 * a damaged table ends in HEVC_READ_NOT_READABLE and never in a read outside the mapping. The
 * arrays are made once, at open: a sample's offset, size, decode time and composition offset.
 *
 * SPDX-License-Identifier: MIT
 */
#include "hevcread.h"

#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { VISUAL_ENTRY = 78 }; /* bytes of a VisualSampleEntry after its header */
enum { ATOMS_MOST = 16 };   /* boxes after the sample entry's fixed part that are kept */

struct hevc_file {
	uint8_t *map;
	size_t size;
	struct hevc_track track;
	CMVideoFormatDescriptionRef format;
	int64_t origin;	  /* media time that the track's timeline counts from */
	int64_t *dts;	  /* per sample, media time */
	int64_t *cts;	  /* per sample: composition time less decode time; NULL when none */
	uint64_t *offset; /* per sample, in the mapping */
	uint32_t *length; /* per sample */
	uint8_t *sync;	  /* per sample; NULL when every sample is */
};

const char *hevc_read_text(enum hevc_read_status status)
{
	static const char *const text[] = {
	    [HEVC_READ_OK] = "read",
	    [HEVC_READ_NO_FILE] = "not a file of boxes",
	    [HEVC_READ_NOT_READABLE] = "fragmented, changing or damaged",
	    [HEVC_READ_NO_HEVC] = "no track of hvc1 or hev1",
	    [HEVC_READ_MEMORY] = "out of memory",
	    [HEVC_READ_ARGUMENT] = "no such sample",
	};
	return (unsigned)status < HEVC_READ_STATUS_COUNT ? text[status] : "unknown status";
}

/* ---- boxes ------------------------------------------------------------------------------------
 */

struct cursor {
	const uint8_t *at, *end;
	bool bad;
};

struct box {
	FourCharCode type;
	struct cursor body;
};

static bool take(struct cursor *c, size_t bytes, const uint8_t **out)
{
	if (c->bad || (size_t)(c->end - c->at) < bytes) {
		c->bad = true;
		return false;
	}
	*out = c->at;
	c->at += bytes;
	return true;
}

static bool be16(struct cursor *c, uint32_t *out)
{
	const uint8_t *p;

	if (!take(c, 2, &p))
		return false;
	*out = (uint32_t)p[0] << 8 | p[1];
	return true;
}

static bool be32(struct cursor *c, uint32_t *out)
{
	const uint8_t *p;

	if (!take(c, 4, &p))
		return false;
	*out = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
	return true;
}

static bool be64(struct cursor *c, uint64_t *out)
{
	const uint8_t *p;

	if (!take(c, 8, &p))
		return false;
	*out = (uint64_t)p[0] << 56 | (uint64_t)p[1] << 48 | (uint64_t)p[2] << 40 |
	       (uint64_t)p[3] << 32 | (uint64_t)p[4] << 24 | (uint64_t)p[5] << 16 |
	       (uint64_t)p[6] << 8 | p[7];
	return true;
}

/* The version and flags of a full box. */
static bool full(struct cursor *c, uint8_t *version)
{
	uint32_t word;

	if (!be32(c, &word))
		return false;
	*version = (uint8_t)(word >> 24);
	return true;
}

/* The next box of c: false at its end, and c->bad when what is left is not a box. */
static bool next_box(struct cursor *c, struct box *b)
{
	const uint8_t *start = c->at;
	uint32_t small;
	uint64_t whole;
	size_t header = 8;

	if (c->bad || start == c->end)
		return false;
	if (!be32(c, &small) || !be32(c, &b->type))
		return false;
	whole = small;
	if (small == 1) {
		header = 16;
		if (!be64(c, &whole))
			return false;
	} else if (small == 0)
		whole = (uint64_t)(c->end - start);
	if (whole < header || whole - header > (uint64_t)(c->end - c->at)) {
		c->bad = true;
		return false;
	}
	b->body = (struct cursor){.at = c->at, .end = c->at + (whole - header)};
	c->at = b->body.end;
	return true;
}

/* ---- what one track says ----------------------------------------------------------------------
 */

enum track_kind { TRACK_OTHER, TRACK_HEVC, TRACK_DAMAGED };

struct track {
	FourCharCode entry;
	uint32_t width, height;
	uint8_t depth;	     /* luma bits the hvcC declares */
	struct cursor atoms; /* the boxes after the fixed part of the sample entry */
	int32_t timescale;   /* of the media; 0 until read */
	int64_t origin;	     /* media time that the track's timeline counts from */
	struct cursor stts, ctts, stss, stsc, stsz, chunks;
	bool chunks64;
};

/* stsd: one VisualSampleEntry of hvc1 or hev1, whose samples have four-byte lengths. */
static enum track_kind parse_stsd(struct track *t, struct cursor c)
{
	const uint8_t *start;
	struct cursor children;
	struct box b;
	uint8_t version;
	uint32_t count, size;
	bool lengths = false;

	if (!full(&c, &version) || !be32(&c, &count) ||
	    count != 1) /* one that changes is not read */
		return TRACK_DAMAGED;
	start = c.at;
	if (!be32(&c, &size) || !be32(&c, &t->entry) || size < 8 + VISUAL_ENTRY ||
	    size - 8 > (size_t)(c.end - c.at))
		return TRACK_OTHER; /* the entry of a sound, of text, of nothing */
	c.at += 24; /* reserved, data reference index, pre-defined, reserved, pre-defined */
	if (!be16(&c, &t->width) || !be16(&c, &t->height))
		return TRACK_DAMAGED;
	children.at = c.at + VISUAL_ENTRY - 24 - 4;
	children.end = start + size;
	children.bad = false;
	if (children.end > c.end || children.at > children.end)
		return TRACK_DAMAGED;
	t->atoms = children;
	while (next_box(&children, &b))
		if (b.type == 'hvcC' && b.body.end - b.body.at >= 23) {
			lengths = (b.body.at[21] & 3) == 3;
			t->depth = (uint8_t)((b.body.at[17] & 7) + 8);
		}
	if (children.bad)
		return TRACK_DAMAGED;
	if (t->entry != 'hvc1' && t->entry != 'hev1')
		return TRACK_OTHER;
	return lengths ? TRACK_HEVC : TRACK_DAMAGED;
}

static enum track_kind parse_stbl(struct track *t, struct cursor c)
{
	struct box b;
	enum track_kind kind = TRACK_OTHER;

	while (next_box(&c, &b)) {
		if (b.type == 'stsd')
			kind = parse_stsd(t, b.body);
		else if (b.type == 'stts')
			t->stts = b.body;
		else if (b.type == 'ctts')
			t->ctts = b.body;
		else if (b.type == 'stss')
			t->stss = b.body;
		else if (b.type == 'stsc')
			t->stsc = b.body;
		else if (b.type == 'stsz')
			t->stsz = b.body;
		else if (b.type == 'stco' || b.type == 'co64') {
			t->chunks = b.body;
			t->chunks64 = b.type == 'co64';
		} else if (b.type == 'stz2')
			return TRACK_DAMAGED; /* compact sizes are not read */
	}
	if (c.bad)
		return TRACK_DAMAGED;
	if (kind != TRACK_HEVC)
		return kind;
	return t->stts.at && t->stsc.at && t->stsz.at && t->chunks.at ? TRACK_HEVC : TRACK_DAMAGED;
}

static enum track_kind parse_mdia(struct track *t, struct cursor c)
{
	struct box b;
	enum track_kind kind = TRACK_OTHER;
	bool video = false;

	while (next_box(&c, &b)) {
		if (b.type == 'mdhd') {
			uint8_t version;
			uint32_t scale;

			if (!full(&b.body, &version) || version > 1)
				return TRACK_DAMAGED;
			b.body.at += version == 1 ? 16 : 8; /* creation and modification time */
			if (!be32(&b.body, &scale) || !scale)
				return TRACK_DAMAGED;
			t->timescale = (int32_t)scale;
		} else if (b.type == 'hdlr') {
			uint8_t version;
			uint32_t handler;

			if (!full(&b.body, &version))
				return TRACK_DAMAGED;
			b.body.at += 4; /* pre_defined */
			if (!be32(&b.body, &handler))
				return TRACK_DAMAGED;
			video = handler == 'vide';
		} else if (b.type == 'minf') {
			struct cursor minf = b.body;
			struct box m;

			while (next_box(&minf, &m))
				if (m.type == 'stbl')
					kind = parse_stbl(t, m.body);
			if (minf.bad)
				return TRACK_DAMAGED;
		}
	}
	if (c.bad)
		return TRACK_DAMAGED;
	if (!video || !t->timescale)
		return TRACK_OTHER;
	return kind;
}

/* elst: the first edit that shows media puts the timeline on the media time. The edits before it
 * are empty and delay the first picture; their durations are in the movie's time scale. */
static bool parse_elst(struct track *t, struct cursor c, int32_t movie_scale)
{
	uint8_t version;
	uint32_t count, i, rate;

	if (!full(&c, &version) || version > 1 || !be32(&c, &count))
		return false;
	t->origin = 0;
	for (i = 0; i < count; i++) {
		uint64_t delay = 0;
		int64_t media = -1;

		if (version == 1) {
			uint64_t d, m;

			if (!be64(&c, &d) || !be64(&c, &m))
				return false;
			delay = d;
			media = (int64_t)m;
		} else {
			uint32_t d, m;

			if (!be32(&c, &d) || !be32(&c, &m))
				return false;
			delay = d;
			media = (int32_t)m;
		}
		if (!be32(&c, &rate))
			return false;
		if (media < 0) {
			if (movie_scale > 0)
				t->origin -= (int64_t)(delay * (uint64_t)t->timescale /
						       (uint64_t)movie_scale);
			continue;
		}
		t->origin += media;
		break;
	}
	return !c.bad;
}

static enum track_kind parse_trak(struct track *t, struct cursor c, int32_t movie_scale)
{
	struct box b;
	enum track_kind kind = TRACK_OTHER;

	while (next_box(&c, &b)) {
		if (b.type == 'edts') {
			struct cursor edts = b.body;
			struct box e;

			while (next_box(&edts, &e))
				if (e.type == 'elst' && !parse_elst(t, e.body, movie_scale))
					return TRACK_DAMAGED;
			if (edts.bad)
				return TRACK_DAMAGED;
		} else if (b.type == 'mdia') {
			kind = parse_mdia(t, b.body);
			if (kind == TRACK_DAMAGED)
				return kind;
		}
	}
	if (c.bad)
		return TRACK_DAMAGED;
	return kind;
}

/* The format description from the sample entry: the atoms as the file has them, under the
 * extension CoreMedia reads them from. */
static enum hevc_read_status describe(struct hevc_file *f, const struct track *t)
{
	struct cursor c = t->atoms;
	struct box b;
	const void *keys[ATOMS_MOST], *values[ATOMS_MOST];
	CFDictionaryRef atoms = NULL, extensions = NULL;
	CFIndex n = 0, i;
	OSStatus status;

	while (next_box(&c, &b) && n < ATOMS_MOST) {
		char name[5];
		CFStringRef key;
		CFDataRef value;

		name[0] = (char)(b.type >> 24);
		name[1] = (char)(b.type >> 16);
		name[2] = (char)(b.type >> 8);
		name[3] = (char)b.type;
		name[4] = '\0';
		key = CFStringCreateWithCString(NULL, name, kCFStringEncodingASCII);
		value = CFDataCreate(NULL, b.body.at, (CFIndex)(b.body.end - b.body.at));
		if (!key || !value) {
			if (key)
				CFRelease(key);
			if (value)
				CFRelease(value);
			break;
		}
		keys[n] = key;
		values[n] = value;
		n++;
	}
	atoms = CFDictionaryCreate(NULL, keys, values, n, &kCFTypeDictionaryKeyCallBacks,
				   &kCFTypeDictionaryValueCallBacks);
	if (atoms) {
		const void *key = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
		const void *value = atoms;

		extensions =
		    CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
				       &kCFTypeDictionaryValueCallBacks);
	}
	for (i = 0; i < n; i++) {
		CFRelease(keys[i]);
		CFRelease(values[i]);
	}
	if (!extensions) {
		if (atoms)
			CFRelease(atoms);
		return HEVC_READ_MEMORY;
	}
	status = CMVideoFormatDescriptionCreate(NULL, t->entry, (int32_t)t->width,
						(int32_t)t->height, extensions, &f->format);
	CFRelease(extensions);
	CFRelease(atoms);
	return !status && f->format ? HEVC_READ_OK : HEVC_READ_NOT_READABLE;
}

/* The sample tables into arrays, checked against each other. */
static enum hevc_read_status build(struct hevc_file *f, const struct track *t)
{
	struct cursor c;
	uint8_t version;
	uint32_t count, constant, entries, i;
	uint64_t *chunk = NULL;
	uint32_t *first = NULL, *per = NULL;
	enum hevc_read_status r = HEVC_READ_NOT_READABLE;
	bool good = false, any = false;
	int64_t time = 0;
	CMItemCount at = 0, n;

	c = t->stsz;
	if (!full(&c, &version) || !be32(&c, &constant) || !be32(&c, &count) || c.bad || !count ||
	    count > (1u << 28))
		return HEVC_READ_NOT_READABLE; /* no sample: a fragmented track */
	n = count;
	if (!(f->dts = calloc((size_t)n, sizeof *f->dts)) ||
	    !(f->offset = calloc((size_t)n, sizeof *f->offset)) ||
	    !(f->length = calloc((size_t)n, sizeof *f->length)))
		return HEVC_READ_MEMORY;
	for (i = 0; i < count; i++) {
		if (constant)
			f->length[i] = constant;
		else if (!be32(&c, &f->length[i]))
			goto out;
	}

	c = t->chunks;
	if (!full(&c, &version) || !be32(&c, &count) || c.bad || !count)
		goto out;
	if (!(chunk = malloc((size_t)count * sizeof *chunk))) {
		r = HEVC_READ_MEMORY;
		goto out;
	}
	for (i = 0; i < count; i++) {
		uint32_t low;

		if (t->chunks64) {
			if (!be64(&c, &chunk[i]))
				goto out;
		} else {
			if (!be32(&c, &low))
				goto out;
			chunk[i] = low;
		}
	}

	c = t->stsc;
	if (!full(&c, &version) || !be32(&c, &entries) || c.bad || !entries)
		goto out;
	if (!(first = malloc((size_t)entries * sizeof *first)) ||
	    !(per = malloc((size_t)entries * sizeof *per))) {
		r = HEVC_READ_MEMORY;
		goto out;
	}
	for (i = 0; i < entries; i++) {
		uint32_t description;

		if (!be32(&c, &first[i]) || !be32(&c, &per[i]) || !be32(&c, &description) ||
		    description != 1)
			goto out; /* another description from there: not read */
	}
	{
		CMItemCount sample = 0;
		uint32_t chunk_index = 0, e = 0;

		while (sample < n) {
			uint32_t last; /* 1-based, exclusive */

			if (e >= entries)
				goto out;
			last = e + 1 < entries ? first[e + 1] : count + 1;
			if (first[e] != chunk_index + 1 || last <= first[e])
				goto out;
			for (; chunk_index + 1 < last && sample < n; chunk_index++) {
				uint64_t off = chunk[chunk_index];
				uint32_t k;

				for (k = 0; k < per[e] && sample < n; k++, sample++) {
					f->offset[sample] = off;
					off += f->length[sample];
				}
			}
			e++;
		}
	}
	for (at = 0; at < n; at++)
		if (f->offset[at] > f->size || f->length[at] > f->size - f->offset[at])
			goto out; /* outside the file */

	c = t->stts;
	if (!full(&c, &version) || !be32(&c, &entries) || c.bad || !entries)
		goto out;
	f->track.frame_duration = kCMTimeInvalid;
	at = 0;
	for (i = 0; i < entries; i++) {
		uint32_t run, delta, k;

		if (!be32(&c, &run) || !be32(&c, &delta) || (CMItemCount)run > n - at)
			goto out;
		for (k = 0; k < run; k++, time += delta)
			f->dts[at++] = time;
		if (entries == 1)
			f->track.frame_duration = CMTimeMake(delta, t->timescale);
	}
	if (at != n)
		goto out;

	if (t->ctts.at) {
		c = t->ctts;
		if (!full(&c, &version) || version > 1 || !be32(&c, &entries) || c.bad || !entries)
			goto out;
		if (!(f->cts = calloc((size_t)n, sizeof *f->cts))) {
			r = HEVC_READ_MEMORY;
			goto out;
		}
		any = false;
		at = 0;
		for (i = 0; i < entries; i++) {
			uint32_t run, k;
			uint32_t offset;

			if (!be32(&c, &run) || !be32(&c, &offset) || (CMItemCount)run > n - at)
				goto out;
			for (k = 0; k < run; k++) {
				f->cts[at++] = version ? (int32_t)offset : offset;
				any = any || offset != 0;
			}
		}
		if (at != n)
			goto out;
		if (!any) { /* every offset zero: there is no composition offset */
			free(f->cts);
			f->cts = NULL;
		}
	}

	if (t->stss.at) {
		c = t->stss;
		if (!full(&c, &version) || !be32(&c, &count) || c.bad)
			goto out;
		if (!(f->sync = calloc((size_t)n, 1))) {
			r = HEVC_READ_MEMORY;
			goto out;
		}
		for (i = 0; i < count; i++) {
			uint32_t number;

			if (!be32(&c, &number) || !number || number > n)
				goto out;
			f->sync[number - 1] = 1;
		}
	}
	f->track.samples = n;
	f->track.duration = CMTimeMake(time, t->timescale);
	good = true;
out:
	free(chunk);
	free(first);
	free(per);
	return good ? HEVC_READ_OK : r;
}

static enum hevc_read_status finish(struct hevc_file *f, const struct track *t)
{
	enum hevc_read_status r = build(f, t);

	if (r)
		return r;
	r = describe(f, t);
	if (r)
		return r;
	f->track.entry = t->entry;
	f->track.timescale = t->timescale;
	f->track.width = t->width;
	f->track.depth = t->depth;
	f->track.height = t->height;
	f->origin = t->origin;
	return HEVC_READ_OK;
}

static enum hevc_read_status parse_moov(struct hevc_file *f, struct cursor moov)
{
	struct cursor c = moov;
	struct box b;
	int32_t movie_scale = 0;
	bool damaged = false;

	while (next_box(&c, &b)) {
		if (b.type == 'mvhd') {
			uint8_t version;
			uint32_t scale = 0;

			if (full(&b.body, &version) && version <= 1) {
				b.body.at +=
				    version == 1 ? 16 : 8; /* creation and modification time */
				be32(&b.body, &scale);
			}
			movie_scale = (int32_t)scale;
		}
	}
	c = moov;
	while (next_box(&c, &b)) {
		struct track t = {0};
		enum track_kind kind;

		if (b.type != 'trak')
			continue;
		kind = parse_trak(&t, b.body, movie_scale);
		if (kind == TRACK_HEVC)
			return finish(f, &t);
		damaged = damaged || kind == TRACK_DAMAGED;
	}
	return c.bad || damaged ? HEVC_READ_NOT_READABLE : HEVC_READ_NO_HEVC;
}

static enum hevc_read_status read_boxes(struct hevc_file *f)
{
	struct cursor c = {.at = f->map, .end = f->map + f->size};
	struct box b;

	while (next_box(&c, &b)) {
		if (b.type == 'moof')
			return HEVC_READ_NOT_READABLE; /* a fragmented file */
		if (b.type == 'moov')
			return parse_moov(f, b.body);
	}
	return HEVC_READ_NO_FILE; /* no moov: not a movie file */
}

/* ---- the file ----------------------------------------------------------------------------------
 */

enum hevc_read_status hevc_file_open(const char *path, struct hevc_file **out)
{
	struct stat st;
	struct hevc_file *f;
	void *map;
	int fd;

	*out = NULL;
	if (!path)
		return HEVC_READ_ARGUMENT;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return HEVC_READ_NO_FILE;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8) {
		close(fd);
		return HEVC_READ_NO_FILE;
	}
	map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_FILE | MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return HEVC_READ_NO_FILE;
	f = calloc(1, sizeof *f);
	if (!f) {
		munmap(map, (size_t)st.st_size);
		return HEVC_READ_MEMORY;
	}
	f->map = map;
	f->size = (size_t)st.st_size;
	*out = f;
	return read_boxes(f);
}

void hevc_file_close(struct hevc_file *f)
{
	if (!f)
		return;
	if (f->format)
		CFRelease(f->format);
	free(f->dts);
	free(f->cts);
	free(f->offset);
	free(f->length);
	free(f->sync);
	munmap(f->map, f->size);
	free(f);
}

const struct hevc_track *hevc_file_track(const struct hevc_file *f)
{
	return f ? &f->track : NULL;
}

CMVideoFormatDescriptionRef hevc_file_format(const struct hevc_file *f)
{
	return f ? f->format : NULL;
}

enum hevc_read_status hevc_file_sample(const struct hevc_file *f, CMItemCount at,
				       const uint8_t **data, size_t *size, CMTime *pts, CMTime *dts,
				       bool *sync)
{
	int64_t decode, compose;

	if (!f || at < 0 || at >= f->track.samples || !data || !size || !pts || !dts || !sync)
		return HEVC_READ_ARGUMENT;
	*data = f->map + f->offset[at];
	*size = f->length[at];
	decode = f->dts[at] - f->origin;
	compose = f->cts ? f->cts[at] : 0;
	*pts = CMTimeMake(decode + compose, f->track.timescale);
	*dts = compose ? CMTimeMake(decode, f->track.timescale) : kCMTimeInvalid;
	*sync = !f->sync || f->sync[at];
	return HEVC_READ_OK;
}

enum hevc_read_status hevc_file_sample_buffer(const struct hevc_file *f, CMItemCount at,
					      CFAllocatorRef allocator, CMSampleBufferRef *out)
{
	const uint8_t *data;
	size_t size;
	CMTime pts, dts;
	CMSampleTimingInfo timing;
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	bool sync;
	enum hevc_read_status r = hevc_file_sample(f, at, &data, &size, &pts, &dts, &sync);

	if (r)
		return r;
	if (CMBlockBufferCreateWithMemoryBlock(allocator, NULL, size, allocator, NULL, 0, size,
					       kCMBlockBufferAssureMemoryNowFlag, &block) ||
	    CMBlockBufferReplaceDataBytes(data, block, 0, size)) {
		r = HEVC_READ_MEMORY;
	} else {
		timing.duration = f->track.frame_duration;
		timing.presentationTimeStamp = pts;
		timing.decodeTimeStamp = dts;
		if (CMSampleBufferCreateReady(allocator, block, f->format, 1, 1, &timing, 1, &size,
					      &sample))
			r = HEVC_READ_NOT_READABLE;
	}
	if (block)
		CFRelease(block);
	if (r) {
		if (sample)
			CFRelease(sample);
		return r;
	}
	if (!sync)
		CMSetAttachment(sample, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue,
				kCMAttachmentMode_ShouldPropagate);
	*out = sample;
	return HEVC_READ_OK;
}
