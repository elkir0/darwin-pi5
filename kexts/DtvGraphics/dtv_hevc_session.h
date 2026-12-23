/*
 * dtv_hevc_session.h: the HEVC decoder's sessions -- what a program owns of the decoder: the
 * address plan of a session and its page tables, the check of a job, the content of its frames,
 * the queue of its jobs and their results (see dtv_hevc_session.c for the rules).
 *
 * The pure half of Pectin's drivers/video/hevc_service.cpp (MIT, commit 83945a2), as the other
 * dtv_*.c cores are: C11 with no kernel header, no lock and no thread of its own.  The shell
 * (DtvHevc.cpp) holds its IOLock around each function marked LOCKED, sleeps and wakes between
 * them, allocates the memory and gives it back through struct dtv_hevc_session_ops, and talks to
 * the board only through the engine (dtv_hevc.h).  The same functions run on the host over the
 * model of tests/dtv_hevc_host.c, one step at a time.
 *
 * SAFE BY DESIGN: a buffer or a kernel memory the decoder can still reach is never given back;
 * the same buffer is never in two sessions nor twice in one; a job is checked on the kernel's
 * private copy of its commands, never on a program's memory; and a session that closes is out
 * of the table at once, its queued jobs failed, and its memory freed only once the decoder has
 * been proved unable to reach it.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_HEVC_SESSION_H
#define DTV_HEVC_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dtv_hevc.h"
#include "dtv_hevc_uapi.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DTV_HEVC_MAX_SESSIONS 4u
#define DTV_HEVC_HISTORY 16u /* results kept a session */
#define DTV_HEVC_MAX_QUEUE (DTV_HEVC_MAX_SESSIONS * MH_MAX_BITSTREAMS)
#define DTV_HEVC_FIFO_BYTES                                                                        \
	(MH_MAX_FIFO * 8u)		/* one bitstream slot's copy of the commands: 64 KiB */
#define DTV_HEVC_MAX_STREAM (16u << 20) /* bytes of a bitstream buffer a session uses at most */
#define DTV_HEVC_RAM_END (16ull << 30)	/* the decoder's addresses reach 16 GiB: nothing above */

/* What the selectors answer; the shell maps them to IOKit's. */
enum dtv_hevc_rc {
	DTV_HEVC_OK = 0,
	DTV_HEVC_EARG,	    /* a malformed call */
	DTV_HEVC_EOFFLINE,  /* the decoder is dead until the reboot */
	DTV_HEVC_ENORES,    /* no session free */
	DTV_HEVC_ENOTREADY, /* too hot, or a reference is not good yet */
	DTV_HEVC_ENOMEM,
	DTV_HEVC_EPERM, /* a buffer that is not the caller's, or is already in a session */
	DTV_HEVC_ENOTOPEN,
	DTV_HEVC_EBUSY, /* the bitstream already has a job */
	DTV_HEVC_EABORTED,
	DTV_HEVC_EUNSUPPORTED,
	DTV_HEVC_ENOTFOUND /* no such buffer handle */
};

/*
 * One buffer the shell made.  Every buffer the session core names is one: the kernel's own
 * (the copy of the commands, the scratch, the motion vectors, the tables) and a program's
 * (frames and bitstreams), which the core reaches only through this view.  The shell's object
 * has this view first.
 */
struct dtv_hevc_buffer {
	uint8_t *cpu;	/* the kernel's address of it */
	uint64_t bytes; /* its size: a multiple of the host page */
	bool mapped;	/* a program has or had a CPU mapping of it: its lines may be dirty */
};

/* What one buffer of a session is: the view, and what the shell does with it at the end. */
enum dtv_hevc_content {
	DTV_HEVC_NONE = 0, /* never written by a job */
	DTV_HEVC_WAITING,  /* a job accepted to write it has not run yet */
	DTV_HEVC_GOOD,	   /* written by a job that ended well */
	DTV_HEVC_FAILED	   /* a job accepted to write it ended ill */
};

struct dtv_hevc_frame {
	struct dtv_hevc_buffer *buffer;
	uint64_t writer;			/* last accepted job that writes it */
	enum dtv_hevc_content accepted, actual; /* after all accepted jobs, and right now */
	bool accepted_motion, actual_motion;
};

/* A bitstream buffer and its one job. */
struct dtv_hevc_stream {
	struct dtv_hevc_buffer *buffer;
	uint32_t bytes; /* of the buffer a job may use */
	bool busy;
	uint32_t used, commands;
	uint64_t serial;
	uint8_t frame, refs, collocated; /* collocated is a frame, or 0xff */
	bool motion;
	uint8_t ref[MH_MAX_REFS];
	struct hfe_write one[HFE_PHASE1_WRITES], two[HFE_PHASE2_WRITES];
};

struct dtv_hevc_result {
	uint64_t serial;
	uint32_t state, us;
};

struct dtv_hevc_session {
	void *owner; /* the client that opened it, opaque here */
	uint32_t id, width, height, depth, frames, streams;
	bool open;
	uint32_t users; /* calls and the job that use it unlocked */
	uint32_t results;
	struct dtv_hevc_result result[DTV_HEVC_HISTORY];
	struct dtv_hevc_space space;
	struct hfe_buffers map;
	struct hfe_window source[MH_MAX_BITSTREAMS], fifo[MH_MAX_BITSTREAMS];
	struct dtv_hevc_buffer *commands, *prediction, *coefficients, *motion, *tables;
	struct dtv_hevc_frame frame[MH_MAX_FRAMES];
	struct dtv_hevc_stream stream[MH_MAX_BITSTREAMS];
};

/* One queued job. */
struct dtv_hevc_entry {
	struct dtv_hevc_session *s;
	uint32_t slot;
};

struct dtv_hevc_service {
	const struct dtv_hevc_session_ops *ops;
	struct dtv_hevc_engine *engine;
	struct dtv_hevc_session *session[DTV_HEVC_MAX_SESSIONS];
	struct dtv_hevc_entry queue[DTV_HEVC_MAX_QUEUE];
	uint32_t head, count;  /* the queue, in order: entries head .. head + count - 1, modulo */
	uint32_t closers;      /* closes under way: the worker starts nothing new */
	uint32_t opened;       /* sessions ever opened: a session id is made of it */
	bool running;	       /* the worker is running a job */
	uint64_t serial;       /* the last job's */
	uint64_t done, errors; /* pictures */
	uint64_t entropy_us, rebuild_us;
};

/*
 * What the core needs of the shell: none of it sleeps.
 *
 * segment answers the CPU physical address of the segment of `buffer` that holds byte `offset`,
 * and how many bytes that segment has from there (0, with the address 0, when there is none):
 * the 4 KiB leaves of a buffer are mapped over them.
 *
 * At the end of a session, in this order: unpin for each of its frames and bitstreams -- with
 * abandon set when the decoder may still reach the session: that buffer is then never given
 * back --, then, unless abandon was set, release for each of its five kernel memories and
 * free_session for the session itself.  With abandon set the kernel memories and the session
 * stay until the reboot, on purpose: the decoder may still write them.
 */
struct dtv_hevc_session_ops;

struct dtv_hevc_session_ops {
	void *ctx;
	uint64_t (*segment)(void *ctx, struct dtv_hevc_buffer *buffer, uint64_t offset,
			    uint32_t *bytes);
	void (*unpin)(void *ctx, struct dtv_hevc_buffer *buffer, bool abandon);
	void (*release)(void *ctx, struct dtv_hevc_buffer *buffer);
	void (*free_session)(void *ctx, struct dtv_hevc_session *s);
};

/*
 * A call as IOKit handed it over, with what the core checks of its shape: an async call is
 * refused everywhere; the structure came inline (structure_input, structure_input_size) or as a
 * descriptor (structure_input_descriptor, over 4096 bytes), never both; an output structure was
 * asked for a descriptor and is refused.
 */
struct dtv_hevc_call {
	bool async;
	uint32_t scalar_input_count;
	uint64_t scalar_input[3]; /* the first three: what any selector reads */
	uint32_t scalar_output_count;
	const void *structure_input;
	uint32_t structure_input_size;
	const void *structure_input_descriptor; /* non-NULL: the input is a descriptor */
	void *structure_output;
	uint32_t structure_output_size;
	const void *structure_output_descriptor; /* non-NULL: refused */
};

/* The input of SUBMIT as the shell made it readable: inline, or a kernel mapping of the
 * descriptor; each byte is read once, and only this copy is ever validated. */
struct dtv_hevc_input {
	const uint8_t *from;
	uint64_t size;
	bool by_descriptor;
};

void dtv_hevc_service_init(struct dtv_hevc_service *svc, const struct dtv_hevc_session_ops *ops,
			   struct dtv_hevc_engine *engine);

/* --- The calls ------------------------------------------------------------------------------ */

/* Every selector's shape, as Pectin's call(): OK, or EARG; a selector unknown: EUNSUPPORTED. */
int dtv_hevc_call_shape(uint32_t selector, const struct dtv_hevc_call *call);

/* QUERY. */
void dtv_hevc_query(const struct dtv_hevc_service *svc, struct mh_caps *caps);

/*
 * OPEN, in this order.  The caller holds the setup lock (one open or close at a time).
 * open_check validates the structure; open_slot answers a free slot, DTV_HEVC_MAX_SESSIONS
 * when none; the caller then fills the session (zeroed) -- owner, width, height, depth, frames,
 * streams, each frame's and bitstream's buffer (pinned, the same one never twice) and each
 * bitstream's bytes, and its five kernel memories (commands of FIFO_BYTES * MH_MAX_BITSTREAMS +
 * a host page, prediction, coefficients, motion: frames * up(z.motion, host page), tables: NULL
 * -- and calls, in order: session_layout (measures), allocates the tables with
 * table_count(end) leaves, session_tables, session_layout again (writes the tables),
 * session_publish.  open_commit, LOCKED, puts it in the table; session_abandon gives
 * everything back when the open fails before that (the decoder was never told of it).
 */
int dtv_hevc_open_check(const struct mh_open *in, struct hfe_sizes *z);
uint32_t dtv_hevc_open_slot(const struct dtv_hevc_service *svc);
uint64_t dtv_hevc_open_id(uint32_t opened, uint32_t slot);
int dtv_hevc_open_commit(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, uint32_t slot,
			 uint64_t *id);
void dtv_hevc_session_abandon(struct dtv_hevc_service *svc, struct dtv_hevc_session *s);

/* The address plan, the tables and the cache. */
bool dtv_hevc_session_layout(struct dtv_hevc_service *svc, struct dtv_hevc_session *s,
			     const struct hfe_sizes *z, uint64_t *end);
uint32_t dtv_hevc_session_table_count(uint64_t end);
bool dtv_hevc_session_tables(struct dtv_hevc_service *svc, struct dtv_hevc_session *s,
			     uint64_t end);
void dtv_hevc_session_publish(struct dtv_hevc_service *svc, struct dtv_hevc_session *s);

/*
 * SUBMIT, in this order.  job_parse reads the job's structure (OK or EARG).  submit_begin,
 * LOCKED, finds the session and reserves the bitstream (users keeps the session while the copy
 * may sleep); the caller then copies fifo_entries * 8 bytes of the input, from offset
 * sizeof(struct mh_job), into the kernel's copy -- commands->cpu + bitstream * FIFO_BYTES --
 * and calls session_accept on that copy; submit_commit, LOCKED, queues the job or refuses it
 * and lifts the reservation.
 */
int dtv_hevc_job_parse(const struct dtv_hevc_input *in, struct mh_job *j);
int dtv_hevc_submit_begin(struct dtv_hevc_service *svc, void *owner, const struct mh_job *j,
			  struct dtv_hevc_session **s, uint32_t *slot);
/* Why dtv_hevc_session_accept() refused a job: which check, by name (the caller may say it). */
enum dtv_hevc_accept {
	DTV_HEVC_ACCEPTED = 0,
	DTV_HEVC_REFUSED_FRAME,		   /* the frame the picture writes is not the session's */
	DTV_HEVC_REFUSED_REFS,		   /* more references than the hardware has */
	DTV_HEVC_REFUSED_MOTION,	   /* write_motion is neither 0 nor 1 */
	DTV_HEVC_REFUSED_COLLOCATED_FLAG,  /* has_collocated is neither 0 nor 1 */
	DTV_HEVC_REFUSED_CTB,		   /* the coding tree block is not 16, 32 or 64 */
	DTV_HEVC_REFUSED_COLLOCATED_INDEX, /* a collocated index no reference has */
	DTV_HEVC_REFUSED_DEPTH,		   /* the depths or the deep flags are not the session's */
	DTV_HEVC_REFUSED_CTB_FIELD,	   /* the CTB size field is not the job's */
	DTV_HEVC_REFUSED_MOTION_BIT,	   /* the motion bit is not as the job states */
	DTV_HEVC_REFUSED_MERGE,		   /* the merge candidates are not 2..the CTB size */
	DTV_HEVC_REFUSED_UNKNOWN_BIT,	   /* bit 31 */
	DTV_HEVC_REFUSED_REFERENCE,	   /* a reference that is not the session's, or the picture
					    * itself */
	DTV_HEVC_REFUSED_TEMPORAL,	   /* temporal prediction without a collocated picture */
	DTV_HEVC_REFUSED_FIFO,		   /* the command FIFO is not as the checker requires */
	DTV_HEVC_REFUSED_ADDRESSES,	   /* the register lists' address rules */
};
/* Works only on the kernel's copies.  Every check is Pectin's, in its order; the answer
 * names the first that refused. */
enum dtv_hevc_accept dtv_hevc_session_accept(struct dtv_hevc_session *s, uint32_t slot,
					     const struct mh_job *j);
int dtv_hevc_submit_commit(struct dtv_hevc_service *svc, struct dtv_hevc_session *s, uint32_t slot,
			   bool copied, uint64_t *serial);

/* WAIT, LOCKED: the state and the microseconds of a job of an open session of this owner. */
int dtv_hevc_wait_lookup(struct dtv_hevc_service *svc, void *owner, uint64_t id, uint64_t serial,
			 uint64_t *state, uint64_t *us);

/*
 * CLOSE, in this order, the caller holding the setup lock.  close_begin, LOCKED: the session
 * is closed, its queued jobs fail, and the worker starts nothing new while closers is nonzero;
 * the caller then sleeps (LOCKED between sleeps) until close_quiet; close_detach, LOCKED, takes
 * it out of the table; close_finish, unlocked, flushes its tables out of the decoder and gives
 * its memory back or keeps it; close_done, LOCKED, lets the worker go again.
 */
void dtv_hevc_close_begin(struct dtv_hevc_service *svc, struct dtv_hevc_session *s);
bool dtv_hevc_close_quiet(const struct dtv_hevc_service *svc, const struct dtv_hevc_session *s);
void dtv_hevc_close_detach(struct dtv_hevc_service *svc, struct dtv_hevc_session *s);
void dtv_hevc_close_finish(struct dtv_hevc_service *svc, struct dtv_hevc_session *s);
void dtv_hevc_close_done(struct dtv_hevc_service *svc);

struct dtv_hevc_session *dtv_hevc_find(const struct dtv_hevc_service *svc, void *owner,
				       uint64_t id);
/* The last session of an owner still in the table, or NULL: close_owner repeats until NULL. */
struct dtv_hevc_session *dtv_hevc_find_owner(const struct dtv_hevc_service *svc, void *owner);

/*
 * The one worker, in this order.  worker_take, LOCKED: answers whether there is a job to run;
 * if there is, the session is kept by users and `running` is set, and the job must be given
 * back.  A job that needs no hardware (the decoder is dead, or a reference failed since) is
 * finished inside, and the answer is "nothing to run": the caller looks again.  The caller then,
 * unlocked: worker_prepare (the cache), dtv_hevc_engine_run, worker_complete (the cache), and
 * worker_give, LOCKED.
 */
bool dtv_hevc_worker_take(struct dtv_hevc_service *svc, struct dtv_hevc_entry *job);
void dtv_hevc_worker_prepare(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job);
void dtv_hevc_worker_complete(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job,
			      enum dtv_hevc_ran ran);
void dtv_hevc_worker_give(struct dtv_hevc_service *svc, const struct dtv_hevc_entry *job,
			  enum dtv_hevc_ran ran, const struct dtv_hevc_took *t);

/* What the registry publishes; LOCKED. */
void dtv_hevc_service_totals(struct dtv_hevc_service *svc, uint64_t *done, uint64_t *errors,
			     uint64_t *entropy_us, uint64_t *rebuild_us);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HEVC_SESSION_H */
