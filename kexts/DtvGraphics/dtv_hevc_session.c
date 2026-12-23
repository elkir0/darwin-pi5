/*
 * dtv_hevc_session.c: the HEVC decoder's sessions -- the address plan and the page tables of a
 * session, the check of a job, the content of its frames, its queue and its results (dtv_hevc.h
 * for the engine, dtv_hevc_session.h for what each function is asked and what locks it).
 *
 * The pure half of Pectin's drivers/video/hevc_service.cpp (MIT, commit 83945a2).  The checks,
 * their order and the ownership rules are Pectin's, which ran them on the Pi 5: every check of
 * accept() and of the layout is here as it was.  What differs, on purpose:
 *
 *   - no lock and no thread: each step is a function the shell calls under its lock (the pure
 *     half), so the host test can play the shell step by step -- a close with jobs queued, a
 *     client that ends while its job runs, a decoder that dies under a session;
 *   - buffers are IOBufferMemoryDescriptors the shell makes for a client (BUFFER), not V3D
 *     objects: a buffer is in one session only, held from OPEN until CLOSE and the end of the
 *     last job, and given back then -- or never, when the decoder may still reach it;
 *   - the first hardware access is the first OPEN's (Pectin's too): nothing here is reached
 *     before, and the shell starts the engine under the setup lock, before the session is put
 *     in the table.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_hevc_session.h"
#include "dtv_hevc_check.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* clang-format off */
/* The two lists of the layout: what the decoder reads only, and what it writes. */
#define READ_ONLY 0u
#define WRITABLE DTV_HEVC_PTE_WRITE
/* clang-format on */

static uint64_t up(uint64_t v, uint64_t n)
{
	return (v + n - 1) / n * n;
}

/* ---- The service --------------------------------------------------------------------------- */

void dtv_hevc_service_init(struct dtv_hevc_service *svc, const struct dtv_hevc_session_ops *ops,
			   struct dtv_hevc_engine *engine)
{
	memset(svc, 0, sizeof(*svc));
	svc->ops = ops;
	svc->engine = engine;
}

static bool usable(const struct dtv_hevc_service *svc)
{
	return dtv_hevc_usable(svc->engine);
}

static void publish(struct dtv_hevc_service *svc, void *ptr, uint64_t bytes)
{
	svc->engine->ops->publish(svc->engine->ctx, ptr, (size_t)bytes);
}

static void acquire(struct dtv_hevc_service *svc, void *ptr, uint64_t bytes)
{
	svc->engine->ops->acquire(svc->engine->ctx, ptr, (size_t)bytes);
}

/* --- The shape of a call -------------------------------------------------------------------- */

static bool shape(const struct dtv_hevc_call *c, uint32_t scalars, size_t bytes, uint32_t results)
{
	const bool input =
	    bytes != 0u ? c->structure_input != NULL && c->structure_input_size == bytes &&
			      c->structure_input_descriptor == NULL
			: c->structure_input_size == 0u && c->structure_input_descriptor == NULL;

	return !c->async && c->scalar_input_count == scalars && input &&
	       c->scalar_output_count == results && c->structure_output_descriptor == NULL;
}

int dtv_hevc_call_shape(uint32_t selector, const struct dtv_hevc_call *c)
{
	if (c == NULL) {
		return DTV_HEVC_EARG;
	}
	switch (selector) {
	case MH_SEL_QUERY:
		return shape(c, 0u, 0u, 0u) && c->structure_output != NULL &&
			       c->structure_output_size == sizeof(struct mh_caps)
			   ? DTV_HEVC_OK
			   : DTV_HEVC_EARG;
	case MH_SEL_BUFFER:
		return shape(c, 1u, 0u, 1u) && c->structure_output_size == 0u ? DTV_HEVC_OK
									      : DTV_HEVC_EARG;
	case MH_SEL_FREE:
		return shape(c, 1u, 0u, 0u) && c->structure_output_size == 0u ? DTV_HEVC_OK
									      : DTV_HEVC_EARG;
	case MH_SEL_SYNC:
		return shape(c, 2u, 0u, 0u) && c->structure_output_size == 0u ? DTV_HEVC_OK
									      : DTV_HEVC_EARG;
	case MH_SEL_OPEN:
		return shape(c, 0u, sizeof(struct mh_open), 1u) && c->structure_output_size == 0u
			   ? DTV_HEVC_OK
			   : DTV_HEVC_EARG;
	case MH_SEL_SUBMIT:
		/* Inline or, over 4096 bytes, a descriptor: the shell reads either. */
		return !c->async && c->scalar_input_count == 0u && c->scalar_output_count == 1u &&
			       c->structure_output_size == 0u &&
			       c->structure_output_descriptor == NULL
			   ? DTV_HEVC_OK
			   : DTV_HEVC_EARG;
	case MH_SEL_WAIT:
		return shape(c, 3u, 0u, 2u) && c->structure_output_size == 0u ? DTV_HEVC_OK
									      : DTV_HEVC_EARG;
	case MH_SEL_CLOSE:
		return shape(c, 1u, 0u, 0u) && c->structure_output_size == 0u ? DTV_HEVC_OK
									      : DTV_HEVC_EARG;
	default:
		return DTV_HEVC_EUNSUPPORTED;
	}
}

/* --- QUERY ---------------------------------------------------------------------------------- */

void dtv_hevc_query(const struct dtv_hevc_service *svc, struct mh_caps *caps)
{
	/* Clients take 0 for a decoder that is gone for good.  Being warm or having four
	 * sessions already is answered by OPEN. */
	caps->version = MH_VERSION;
	caps->available = usable(svc) && dtv_hevc_suitable(svc->engine) ? 1u : 0u;
	caps->max_width = HFE_MAX_SIDE;
	caps->max_height = HFE_MAX_SIDE;
	caps->max_luma = HFE_MAX_LUMA;
	caps->max_depth = 10u;
	caps->max_sessions = DTV_HEVC_MAX_SESSIONS;
	caps->reserved = 0u;
}

/* ---- The address space --------------------------------------------------------------------- */

/* Buffers follow each other with at least 64 KiB of unmapped space between. */
struct plan {
	struct dtv_hevc_service *svc;
	struct dtv_hevc_session *s;
	uint64_t at;
	bool ok;
};

/* The 4 KiB leaves of [offset, offset + bytes) of a buffer, over its segments, as second level
 * entries from iova. */
static bool leaves(struct plan *p, struct dtv_hevc_buffer *buffer, uint64_t offset, uint64_t bytes,
		   uint64_t iova, uint32_t flags)
{
	struct dtv_hevc_session *s = p->s;
	uint32_t *pte = (uint32_t *)s->tables->cpu;

	for (uint64_t end = offset + bytes; offset < end;) {
		uint32_t n = 0u;
		const uint64_t pa = p->svc->ops->segment(p->svc->ops->ctx, buffer, offset, &n);

		if (pa == 0u || pa % DTV_HEVC_LEAF != 0u || n < DTV_HEVC_LEAF ||
		    pa >= DTV_HEVC_RAM_END || n > DTV_HEVC_RAM_END - pa) {
			return false;
		}
		for (uint64_t k = 0u; k + DTV_HEVC_LEAF <= n && offset < end;
		     k += DTV_HEVC_LEAF, offset += DTV_HEVC_LEAF, iova += DTV_HEVC_LEAF) {
			pte[iova / DTV_HEVC_LEAF] =
			    DTV_HEVC_PTE_VALID | flags | (uint32_t)((pa + k) / DTV_HEVC_LEAF);
		}
	}
	return true;
}

/*
 * bytes are rounded up to whole leaves.  With pad, 16 KiB of kernel zeros follow read only, so
 * reading ahead of the data cannot fault.
 */
static struct hfe_window place(struct plan *p, struct dtv_hevc_buffer *buffer, uint64_t offset,
			       uint64_t size, uint32_t flags, bool pad)
{
	struct dtv_hevc_session *s = p->s;
	const uint64_t bytes = up(size, DTV_HEVC_LEAF), start = p->at;
	struct hfe_window w = {start, size};

	p->at =
	    up(start + bytes + (pad ? DTV_HEVC_HOST_PAGE : 0u) + DTV_HEVC_GUARD, DTV_HEVC_GUARD);
	if (p->at > DTV_HEVC_SPACE_LIMIT) {
		p->ok = false;
	}
	if (p->ok && s->tables != NULL) {
		p->ok = leaves(p, buffer, offset, bytes, start, flags) &&
			(!pad ||
			 leaves(p, s->commands, (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS,
				DTV_HEVC_HOST_PAGE, start + bytes, READ_ONLY));
	}
	return w;
}

bool dtv_hevc_session_layout(struct dtv_hevc_service *svc, struct dtv_hevc_session *s,
			     const struct hfe_sizes *z, uint64_t *end)
{
	struct plan p = {svc, s, DTV_HEVC_GUARD, true};
	struct hfe_window all, f;

	for (uint32_t i = 0u; i < s->streams; ++i) {
		s->source[i] =
		    place(&p, s->stream[i].buffer, 0u, s->stream[i].bytes, READ_ONLY, true);
	}
	all = place(&p, s->commands, 0u, (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS,
		    READ_ONLY, true);
	for (uint32_t i = 0u; i < MH_MAX_BITSTREAMS; ++i) {
		s->fifo[i].iova = all.iova + i * DTV_HEVC_FIFO_BYTES;
		s->fifo[i].size = DTV_HEVC_FIFO_BYTES;
	}
	s->map.prediction = place(&p, s->prediction, 0u, z->prediction, WRITABLE, false);
	s->map.coefficients = place(&p, s->coefficients, 0u, z->coefficients, WRITABLE, false);
	s->map.luma_pitch = z->luma_pitch;
	s->map.chroma_pitch = z->luma_pitch;
	s->map.motion_pitch = z->motion_pitch;
	for (uint32_t i = 0u; i < s->frames; ++i) {
		f = place(&p, s->frame[i].buffer, 0u, z->output, WRITABLE, false);
		s->map.slot[i].luma = f;
		s->map.slot[i].chroma.iova = f.iova + z->chroma_offset;
		s->map.slot[i].chroma.size = f.size - z->chroma_offset;
		s->map.slot[i].motion = place(&p, s->motion, i * up(z->motion, DTV_HEVC_HOST_PAGE),
					      z->motion, WRITABLE, false);
	}
	*end = p.at;
	return p.ok;
}

/* Second level tables of 4 MiB each cover [0, end). */
uint32_t dtv_hevc_session_table_count(uint64_t end)
{
	return (uint32_t)(up(end, (uint64_t)DTV_HEVC_LEAF << 10) >> 22);
}

bool dtv_hevc_session_tables(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, uint64_t end)
{
	s->space.count = dtv_hevc_session_table_count(end);
	if (s->tables == NULL || s->tables->cpu == NULL ||
	    s->tables->bytes < (uint64_t)s->space.count * DTV_HEVC_LEAF) {
		return false;
	}
	for (uint32_t i = 0u; i < s->space.count; ++i) {
		uint32_t n = 0u;
		const uint64_t pa =
		    svc->ops->segment(svc->ops->ctx, s->tables, (uint64_t)i * DTV_HEVC_LEAF, &n);

		if (pa == 0u || pa % DTV_HEVC_LEAF != 0u || n < DTV_HEVC_LEAF ||
		    pa >= DTV_HEVC_RAM_END) {
			return false;
		}
		s->space.l1[i] = DTV_HEVC_PTE_VALID | (uint32_t)(pa / DTV_HEVC_LEAF);
	}
	return true;
}

void dtv_hevc_session_publish(struct dtv_hevc_service *svc, struct dtv_hevc_session *s)
{
	publish(svc, s->tables->cpu, s->tables->bytes);
	/* Frames were zeroed when they were made.  A client that mapped one may have written
	 * since, so nothing dirty may be left over. */
	for (uint32_t i = 0u; i < s->frames; ++i) {
		if (s->frame[i].buffer->mapped) {
			publish(svc, s->frame[i].buffer->cpu, s->frame[i].buffer->bytes);
		}
	}
}

/* ---- The life of a session ----------------------------------------------------------------- */

/* Everything a session holds goes back, or nothing does: with keep the decoder may still write
 * it, and everything stays until the reboot. */
static void destroy(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, bool keep)
{
	const struct dtv_hevc_session_ops *ops = svc->ops;

	for (uint32_t i = 0u; i < MH_MAX_FRAMES; ++i) {
		if (s->frame[i].buffer != NULL) {
			ops->unpin(ops->ctx, s->frame[i].buffer, keep);
		}
	}
	for (uint32_t i = 0u; i < MH_MAX_BITSTREAMS; ++i) {
		if (s->stream[i].buffer != NULL) {
			ops->unpin(ops->ctx, s->stream[i].buffer, keep);
		}
	}
	if (keep) {
		return;
	}
	if (s->tables != NULL) {
		ops->release(ops->ctx, s->tables);
	}
	if (s->motion != NULL) {
		ops->release(ops->ctx, s->motion);
	}
	if (s->coefficients != NULL) {
		ops->release(ops->ctx, s->coefficients);
	}
	if (s->prediction != NULL) {
		ops->release(ops->ctx, s->prediction);
	}
	if (s->commands != NULL) {
		ops->release(ops->ctx, s->commands);
	}
	ops->free_session(ops->ctx, s);
}

struct dtv_hevc_session *dtv_hevc_find(const struct dtv_hevc_service *svc, void *owner, uint64_t id)
{
	for (uint32_t i = 0u; i < DTV_HEVC_MAX_SESSIONS; ++i) {
		struct dtv_hevc_session *s = svc->session[i];

		if (s != NULL && s->open && s->owner == owner && s->id == id) {
			return s;
		}
	}
	return NULL;
}

struct dtv_hevc_session *dtv_hevc_find_owner(const struct dtv_hevc_service *svc, void *owner)
{
	struct dtv_hevc_session *found = NULL;

	for (uint32_t i = 0u; i < DTV_HEVC_MAX_SESSIONS; ++i) {
		if (svc->session[i] != NULL && svc->session[i]->owner == owner) {
			found = svc->session[i];
		}
	}
	return found;
}

static void finish(struct dtv_hevc_service *svc, struct dtv_hevc_session *s,
		   struct dtv_hevc_stream *b, uint32_t state, uint32_t us)
{
	struct dtv_hevc_frame *f = &s->frame[b->frame];

	for (uint32_t i = 0u; i < DTV_HEVC_HISTORY; ++i) {
		if (s->result[i].serial == b->serial) {
			s->result[i].state = state;
			s->result[i].us = us;
		}
	}
	f->actual = state == MH_DONE ? DTV_HEVC_GOOD : DTV_HEVC_FAILED;
	f->actual_motion = state == MH_DONE && b->motion;
	if (f->writer == b->serial) {
		f->accepted = f->actual;
	}
	b->busy = false;
	if (state == MH_DONE) {
		svc->done++;
	} else {
		svc->errors++;
	}
}

/* --- OPEN ----------------------------------------------------------------------------------- */

int dtv_hevc_open_check(const struct mh_open *in, struct hfe_sizes *z)
{
	if (in->version != MH_VERSION || in->frames == 0u || in->frames > MH_MAX_FRAMES ||
	    in->bitstreams == 0u || in->bitstreams > MH_MAX_BITSTREAMS ||
	    hfe_sizes(in->width, in->height, in->depth, z) != HFE_OK) {
		return DTV_HEVC_EARG;
	}
	return DTV_HEVC_OK;
}

uint32_t dtv_hevc_open_slot(const struct dtv_hevc_service *svc)
{
	uint32_t slot = 0u;

	while (slot < DTV_HEVC_MAX_SESSIONS && svc->session[slot] != NULL) {
		++slot;
	}
	return slot;
}

uint64_t dtv_hevc_open_id(uint32_t opened, uint32_t slot)
{
	return (uint64_t)((opened & 0x3fffffffu) << 2 | slot);
}

int dtv_hevc_open_commit(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, uint32_t slot,
			 uint64_t *id)
{
	if (slot >= DTV_HEVC_MAX_SESSIONS || svc->session[slot] != NULL) {
		return DTV_HEVC_ENORES;
	}
	*id = dtv_hevc_open_id(++svc->opened, slot);
	s->id = (uint32_t)*id; /* the id is 32 bits: 30 of count, 2 of slot */
	s->open = true;
	svc->session[slot] = s;
	return DTV_HEVC_OK;
}

void dtv_hevc_session_abandon(struct dtv_hevc_service *svc, struct dtv_hevc_session *s)
{
	/* Never in the table, never given to the decoder: nothing of it is reachable. */
	destroy(svc, s, false);
}

/* --- SUBMIT --------------------------------------------------------------------------------- */

int dtv_hevc_job_parse(const struct dtv_hevc_input *in, struct mh_job *j)
{
	if (in->from == NULL || in->size < sizeof(*j)) {
		return DTV_HEVC_EARG;
	}
	memcpy(j, in->from, sizeof(*j));
	if (j->version != MH_VERSION || j->fifo_entries == 0u || j->fifo_entries > MH_MAX_FIFO ||
	    in->size != sizeof(*j) + j->fifo_entries * 8ull || j->bitstream_bytes == 0u) {
		return DTV_HEVC_EARG;
	}
	return DTV_HEVC_OK;
}

int dtv_hevc_submit_begin(struct dtv_hevc_service *svc, void *owner, const struct mh_job *j,
			  struct dtv_hevc_session **s, uint32_t *slot)
{
	struct dtv_hevc_session *found;

	if (!usable(svc)) {
		return DTV_HEVC_EOFFLINE;
	}
	found = dtv_hevc_find(svc, owner, j->session);
	if (found == NULL) {
		return DTV_HEVC_ENOTOPEN;
	}
	if (j->bitstream >= found->streams ||
	    j->bitstream_bytes > found->stream[j->bitstream].bytes) {
		return DTV_HEVC_EARG;
	}
	if (found->stream[j->bitstream].busy) {
		return DTV_HEVC_EBUSY;
	}
	found->stream[j->bitstream].busy = true;
	++found->users; /* keeps the session while the copy may sleep */
	*s = found;
	*slot = j->bitstream;
	return DTV_HEVC_OK;
}

/*
 * Works only on kernel copies: the job by value and the FIFO in the stream's own buffer.  Every
 * check is Pectin's, in its order.
 */
enum dtv_hevc_accept dtv_hevc_session_accept(struct dtv_hevc_session *s, uint32_t slot,
					     const struct mh_job *j)
{
	struct dtv_hevc_stream *b = &s->stream[slot];
	struct hfe_picture p;
	struct hfe_buffers map;
	uint32_t c, merge, deep;
	bool temporal;
	uint64_t *fifo, shift;

	/* Pectin's checks, in Pectin's order; each says which one refused. */
	if (j->frame >= s->frames) {
		return DTV_HEVC_REFUSED_FRAME;
	}
	if (j->ref_count > MH_MAX_REFS) {
		return DTV_HEVC_REFUSED_REFS;
	}
	if (j->write_motion > 1u) {
		return DTV_HEVC_REFUSED_MOTION;
	}
	if (j->has_collocated > 1u) {
		return DTV_HEVC_REFUSED_COLLOCATED_FLAG;
	}
	if (j->log2_ctb < 4u || j->log2_ctb > 6u) {
		return DTV_HEVC_REFUSED_CTB;
	}
	if (j->has_collocated != 0u && j->collocated >= j->ref_count) {
		return DTV_HEVC_REFUSED_COLLOCATED_INDEX;
	}
	deep = s->depth > 8u;
	c = j->config2;
	merge = c >> 16 & 7u;
	/* Same depth twice, both deep flags, motion as stated, and no unknown bit. */
	if ((c & 0x3ffu) != (s->depth | s->depth << 4 | (deep ? 0x300u : 0u))) {
		return DTV_HEVC_REFUSED_DEPTH;
	}
	if ((c >> 10 & 7u) != j->log2_ctb) {
		return DTV_HEVC_REFUSED_CTB_FIELD;
	}
	if ((c >> 15 & 1u) != j->write_motion) {
		return DTV_HEVC_REFUSED_MOTION_BIT;
	}
	if (merge < 2u || merge > j->log2_ctb) {
		return DTV_HEVC_REFUSED_MERGE;
	}
	if ((c >> 31) != 0u) {
		return DTV_HEVC_REFUSED_UNKNOWN_BIT;
	}
	memset(&p, 0, sizeof(p));
	p.poc = j->poc;
	p.slot = j->frame;
	p.write_motion = j->write_motion;
	p.has_collocated = j->has_collocated;
	p.collocated = j->has_collocated ? j->collocated : 0u;
	p.ref_count = j->ref_count;
	p.segments = j->segments;
	p.commands = j->fifo_entries;
	/* Bit 19 makes the decoder fetch collocated motion even if every slice is intra.  Without
	 * a collocated picture that is address 0 and an IOMMU fault. */
	p.config2 = j->has_collocated ? c : c & ~(1u << 19);
	p.width = (uint16_t)s->width;
	p.height = (uint16_t)s->height;
	p.depth = (uint8_t)s->depth;
	p.log2_ctb = (uint8_t)j->log2_ctb;
	p.ctb_rows = (uint16_t)((s->height + (1u << j->log2_ctb) - 1u) >> j->log2_ctb);
	for (uint32_t i = 0u; i < MH_MAX_REFS; ++i) {
		if (i < j->ref_count) {
			if (j->ref_frame[i] >= s->frames || j->ref_frame[i] == j->frame) {
				return DTV_HEVC_REFUSED_REFERENCE;
			}
			b->ref[i] = j->ref_frame[i];
			p.ref_poc[i] = j->ref_poc[i];
		}
		/* Unused entries repeat the last reference, or the frame itself. */
		p.ref_slot[i] = i < j->ref_count ? j->ref_frame[i]
				: j->ref_count	 ? j->ref_frame[j->ref_count - 1u]
						 : j->frame;
	}
	/* The client counts from MH_BITSTREAM_BASE.  Move that to the real place, then check
	 * exactly what the hardware will read. */
	fifo = (uint64_t *)(s->commands->cpu + slot * DTV_HEVC_FIFO_BYTES);
	shift = (s->source[slot].iova - MH_BITSTREAM_BASE) >> 6;
	temporal = (c >> 19 & 1u) != 0u;
	for (uint32_t i = 0u; i < j->fifo_entries; ++i) {
		const uint32_t reg = (uint32_t)fifo[i];

		if (reg == 0x40u) {
			fifo[i] += shift << 32;
		}
		/* A P or B slice with temporal prediction reads the collocated motion. */
		if (reg == 0x4000u && temporal && !j->has_collocated &&
		    (fifo[i] >> 32 & 3u) != 1u) {
			return DTV_HEVC_REFUSED_TEMPORAL;
		}
	}
	map = s->map;
	map.bitstream.iova = s->source[slot].iova;
	map.bitstream.size = j->bitstream_bytes;
	map.fifo = s->fifo[slot];
	if (!hfe_check_fifo(&p, &map, fifo)) {
		return DTV_HEVC_REFUSED_FIFO;
	}
	if (hfe_registers(&p, &map, b->one, b->two) != HFE_OK) {
		return DTV_HEVC_REFUSED_ADDRESSES;
	}
	b->used = j->bitstream_bytes;
	b->commands = j->fifo_entries;
	b->frame = j->frame;
	b->refs = j->ref_count;
	b->collocated = j->has_collocated ? j->ref_frame[j->collocated] : 0xffu;
	b->motion = j->write_motion != 0u;
	return DTV_HEVC_ACCEPTED;
}

int dtv_hevc_submit_commit(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, uint32_t slot,
			   bool copied, uint64_t *serial)
{
	struct dtv_hevc_stream *b = &s->stream[slot];
	int r = DTV_HEVC_OK;

	--s->users;
	if (!copied) {
		r = DTV_HEVC_EARG;
	} else if (!s->open) {
		r = DTV_HEVC_ENOTOPEN;
	} else if (!usable(svc)) {
		r = DTV_HEVC_EOFFLINE;
	}
	for (uint32_t i = 0u; r == DTV_HEVC_OK && i < b->refs; ++i) {
		const struct dtv_hevc_frame *f = &s->frame[b->ref[i]];

		if (f->accepted != DTV_HEVC_GOOD && f->accepted != DTV_HEVC_WAITING) {
			r = DTV_HEVC_ENOTREADY;
		}
	}
	if (r == DTV_HEVC_OK && b->collocated != 0xffu &&
	    !s->frame[b->collocated].accepted_motion) {
		r = DTV_HEVC_ENOTREADY;
	}
	if (r != DTV_HEVC_OK) {
		b->busy = false;
		return r;
	}
	/* Jobs run strictly in this order, one at a time.  So a frame is rewritten only after
	 * its own last job and every job accepted to read it. */
	struct dtv_hevc_frame *f = &s->frame[b->frame];
	struct dtv_hevc_result *done = &s->result[s->results++ % DTV_HEVC_HISTORY];
	struct dtv_hevc_entry *e = &svc->queue[(svc->head + svc->count++) % DTV_HEVC_MAX_QUEUE];

	b->serial = *serial = ++svc->serial;
	f->writer = *serial;
	f->accepted = DTV_HEVC_WAITING;
	f->accepted_motion = b->motion;
	done->serial = *serial;
	done->state = MH_PENDING;
	done->us = 0u;
	e->s = s;
	e->slot = slot;
	return DTV_HEVC_OK;
}

/* --- WAIT ----------------------------------------------------------------------------------- */

int dtv_hevc_wait_lookup(struct dtv_hevc_service *svc, void *owner, uint64_t id, uint64_t serial,
			 uint64_t *state, uint64_t *us)
{
	struct dtv_hevc_session *s =
	    dtv_hevc_find(svc, owner, id); /* again after every sleep: it may be closed */
	const struct dtv_hevc_result *r = NULL;

	if (s == NULL) {
		return DTV_HEVC_ENOTOPEN;
	}
	for (uint32_t i = 0u; i < DTV_HEVC_HISTORY && r == NULL; ++i) {
		if (s->result[i].serial == serial) {
			r = &s->result[i];
		}
	}
	if (serial == 0u || r == NULL) {
		return DTV_HEVC_EARG;
	}
	*state = r->state;
	*us = r->us;
	return DTV_HEVC_OK;
}

/* --- CLOSE ---------------------------------------------------------------------------------- */

void dtv_hevc_close_begin(struct dtv_hevc_service *svc, struct dtv_hevc_session *s)
{
	uint32_t kept = 0u;

	s->open = false;
	for (uint32_t i = 0u; i < svc->count; ++i) {
		const struct dtv_hevc_entry e = svc->queue[(svc->head + i) % DTV_HEVC_MAX_QUEUE];

		if (e.s == s) {
			finish(svc, s, &s->stream[e.slot], MH_ERROR, 0u);
		} else {
			svc->queue[(svc->head + kept++) % DTV_HEVC_MAX_QUEUE] = e;
		}
	}
	svc->count = kept;
	++svc->closers; /* the worker starts nothing new */
}

bool dtv_hevc_close_quiet(const struct dtv_hevc_service *svc, const struct dtv_hevc_session *s)
{
	return s->users == 0u && !svc->running;
}

void dtv_hevc_close_detach(struct dtv_hevc_service *svc, struct dtv_hevc_session *s)
{
	for (uint32_t i = 0u; i < DTV_HEVC_MAX_SESSIONS; ++i) {
		if (svc->session[i] == s) {
			svc->session[i] = NULL;
		}
	}
}

void dtv_hevc_close_finish(struct dtv_hevc_service *svc, struct dtv_hevc_session *s)
{
	/* False when the decoder may still use the tables: the session is dead to us, and its
	 * memory stays until the reboot. */
	(void)dtv_hevc_isolate(svc->engine, &s->space);
	destroy(svc, s, s->space.reachable);
}

void dtv_hevc_close_done(struct dtv_hevc_service *svc)
{
	--svc->closers;
}

/* ---- The one job --------------------------------------------------------------------------- */

static bool readable(const struct dtv_hevc_session *s, const struct dtv_hevc_stream *b)
{
	for (uint32_t i = 0u; i < b->refs; ++i) {
		if (s->frame[b->ref[i]].actual != DTV_HEVC_GOOD) {
			return false;
		}
	}
	return b->collocated == 0xffu || s->frame[b->collocated].actual_motion;
}

bool dtv_hevc_worker_take(struct dtv_hevc_service *svc, struct dtv_hevc_entry *job)
{
	for (;;) {
		struct dtv_hevc_entry e;
		struct dtv_hevc_session *s;
		struct dtv_hevc_stream *b;

		if (svc->count == 0u || svc->closers != 0u) {
			return false;
		}
		e = svc->queue[svc->head];
		svc->head = (svc->head + 1u) % DTV_HEVC_MAX_QUEUE;
		--svc->count;
		s = e.s;
		b = &s->stream[e.slot];
		if (!usable(svc)) {
			finish(svc, s, b, MH_DEAD, 0u);
			continue;
		}
		/* A reference may have failed after this job was accepted. */
		if (!readable(s, b)) {
			finish(svc, s, b, MH_ERROR, 0u);
			continue;
		}
		s->frame[b->frame].actual = DTV_HEVC_WAITING;
		s->frame[b->frame].actual_motion = false;
		svc->running = true;
		++s->users;
		*job = e;
		return true;
	}
}

void dtv_hevc_worker_prepare(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job)
{
	const struct dtv_hevc_session *s = job->s;
	const struct dtv_hevc_stream *b = &s->stream[job->slot];
	const struct dtv_hevc_frame *f = &s->frame[b->frame];

	/* Nothing dirty may be written back over the new picture, and the decoder must see
	 * what the client and we wrote. */
	if (f->buffer->mapped) {
		publish(svc, f->buffer->cpu, f->buffer->bytes);
	}
	publish(svc, b->buffer->cpu, up(b->used, 64u));
	publish(svc, s->commands->cpu + job->slot * DTV_HEVC_FIFO_BYTES, b->commands * 8ull);
}

void dtv_hevc_worker_complete(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job,
			      enum dtv_hevc_ran ran)
{
	const struct dtv_hevc_session *s = job->s;
	const struct dtv_hevc_stream *b = &s->stream[job->slot];
	const struct dtv_hevc_frame *f = &s->frame[b->frame];

	/* Lines read ahead while the decoder was writing are stale. */
	if (ran == DTV_HEVC_RAN_DONE && f->buffer->mapped) {
		acquire(svc, f->buffer->cpu, f->buffer->bytes);
	}
}

void dtv_hevc_worker_give(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job,
			  enum dtv_hevc_ran ran, const struct dtv_hevc_took *t)
{
	struct dtv_hevc_session *s = job->s;

	svc->running = false;
	--s->users;
	svc->entropy_us += t->entropy;
	svc->rebuild_us += t->rebuild;
	finish(svc, s, &s->stream[job->slot],
	       ran == DTV_HEVC_RAN_DONE	  ? MH_DONE
	       : ran == DTV_HEVC_RAN_DEAD ? MH_DEAD
					  : MH_ERROR,
	       t->total);
}

void dtv_hevc_service_totals(struct dtv_hevc_service *svc, uint64_t *done, uint64_t *errors,
			     uint64_t *entropy_us, uint64_t *rebuild_us)
{
	*done = svc->done;
	*errors = svc->errors;
	*entropy_us = svc->entropy_us;
	*rebuild_us = svc->rebuild_us;
}
