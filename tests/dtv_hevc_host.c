/*
 * A model of the HEVC decoder of BCM2712, of IOMMU2 (which translates its addresses) and of its
 * interrupt block, for a test of the cores kexts/DtvGraphics/dtv_hevc.c and dtv_hevc_session.c on
 * the host.  Built and run by tests/test_dtv_hevc.py, which compiles this file with the two cores
 * and Pectin's three pure files under ASan and UBSan.
 *
 * The model is strict on purpose.  IOMMU2's page tables are really walked -- the first level
 * table the root register names, read from the page the engine was given, and the second level
 * tables it names, read from the session's own memory -- for every 4 KiB leaf of every access of
 * both phases: the commands, the bitstream, the scratch the entropy stage writes, the prediction
 * units and the coefficients the reconstruction reads, the output frame's luma and chroma, its
 * motion vectors, the sixteen reference entries and the collocated motion.  Every access must
 * translate, with the write permission where the hardware writes, and land at the physical
 * address of the right buffer -- the buffers are scattered in a fake RAM, so a wrong leaf or a
 * wrong offset is caught --; what the tables name takes effect only at a flush that ends, as on
 * the hardware; and an access that does not translate is redirected to the fault page, where a
 * write leaves a mark the engine must find.  The decoder answers its version, and runs a phase
 * only when the interrupt block's sources were enabled first; the block has its C0 startup word,
 * its two latches and its mask, and the GIC line is masked before the handler and given back
 * only by it.  The firmware answers the clock, the temperature and the throttle word, or refuses.
 * A CPU line that was written and not cleaned is stale for the decoder; a line the decoder wrote
 * and nobody invalidated is not seen by the CPU: the model fails the test on both, and on a clean
 * over what the decoder wrote.
 *
 * Every register access is traced, so a start can be compared with the exact order of Pectin's
 * writes; and after the engine says it is dead, any access fails the test.
 *
 * The shell (DtvHevc.cpp) is not compiled here: the harness plays it, one step at a time, with
 * the same sequence of the cores' functions -- a job runs inside the call that arms it (the
 * interrupt is delivered as the arm's critical section ends, or during the sleep), so a close
 * with jobs queued and a client that ends while its job runs are played out step by step.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_hevc.h"
#include "dtv_hevc_check.h"
#include "dtv_hevc_fifo.h"
#include "dtv_hevc_session.h"

/* ---- Checks -------------------------------------------------------------------------------- */

static unsigned checks;
static unsigned failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

static void __attribute__((format(printf, 1, 2))) fail(const char *fmt, ...);
static void fail(const char *fmt, ...)
{
	va_list ap;

	failures++;
	printf("FAIL: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

static uint64_t up(uint64_t v, uint64_t n);

/* ---- The constants the model expects: Pectin's hevc_engine.cpp, its own copy ---------------- */

#define HOST_PAGE 16384u
#define LEAF 4096u
#define GUARD 65536u
#define RAM_LEAVES (256u << 10) /* 1 GiB of fake RAM, in 4 KiB leaves */
#define PTE_VALID (1u << 28)
#define PTE_WRITE (1u << 29)
#define PAGE_MASK 0x0fffffffu

#define M_OPERATING ((1u << 26) | (1u << 19) | (1u << 16) | (1u << 11) | 3u)
#define M_CLEAR_TLB 4u
#define M_CLEARING 128u
#define M_SHARED_BUSY 4u
#define M_C0_DISABLED 0x80000000u
#define M_C0_ENABLED 0x80000001u
#define M_SINGLE (1u << 31)
#define M_CAP 0x8000000fu
#define M_DEBUG_C0 0x20804774u
#define M_MISC_C0 0x80003ffcu
#define M_ENABLED_HEVC 0x44u
#define M_LATCH 0x11u
#define M_STARTUP 0x444444u

/* IOMMU2's registers, by offset in the IOMMU window (the IOMMU one). */
#define R_CONTROL 0x1100u
#define R_ROOT 0x1104u
#define R_CAP 0x1114u
#define R_SHOOT 0x1118u
#define R_START 0x111cu
#define R_END 0x1120u
#define R_MISC 0x1124u
#define R_ILLEGAL 0x1130u
#define R_VIOLATION 0x1134u
#define R_DEBUG 0x1138u
#define R_CONTROL4 0x1200u
#define R_CONTROL5 0x1280u
#define R_SHARED 0x1b00u

/* The decoder's words, by byte offset in the decoder window. */
#define D_BITS_BASE 0x40u
#define D_BITS_COUNT 0x44u
#define D_BITS_CONTROL 0x48u
#define D_PU_BASE 0x50u
#define D_COEFF_BASE 0x58u
#define D_FIFO_BASE 0x6cu
#define D_FIFO_COUNT 0x70u
#define D_WAIT 0x38u
#define D_STATUS 56u
#define D_VERSION 60u
#define D_COUNT 112u
#define D_CONSUMED 116u
#define D_R2_PU 0x8000u
#define D_R2_ROWS 0x8010u
#define D_R2_CONFIG 0x8014u
#define D_R2_LUMA 0x8018u
#define D_R2_CHROMA 0x8020u
#define D_R2_SIZE 0x802cu
#define D_R2_MV 0x8030u
#define D_R2_COL 0x8038u
#define D_R2_REFERENCE 0x9000u

/* The firmware's tags. */
#define T_GET_CLOCK_STATE 0x00030001u
#define T_SET_CLOCK_STATE 0x00038001u
#define T_GET_CLOCK_RATE 0x00030002u
#define T_GET_MAX_CLOCK_RATE 0x00030004u
#define T_SET_CLOCK_RATE 0x00038002u
#define T_GET_TEMPERATURE 0x00030006u
#define T_GET_THROTTLED 0x00030046u
#define T_BOARD_REVISION 0x00010002u

#define PI5_REVISION 0x00d04170u /* new style (bit 23), processor 4 */
#define PI4_REVISION 0x00a03111u /* new style, processor 3 */
#define EIO 5
#define EBUSY 16

#define PHASE1_US 1200u /* how long the model's entropy stage takes */
#define PHASE2_US 2500u /* how long its reconstruction takes */
#define FLUSH_US                                                                                   \
	3u /* how long a flush of the model takes: busy at the first reading, done at the second   \
	    */
#define TRACE_MAX 65536u
#define DEC_WORDS (0x10000u / 4u)

/* ---- The sessions, as the harness plays the shell ------------------------------------------- */

struct expect {
	uint64_t end;
	uint64_t source[MH_MAX_BITSTREAMS], fifo[MH_MAX_BITSTREAMS], prediction, coefficients;
	struct {
		uint64_t luma, motion;
	} frame[MH_MAX_FRAMES];
};

/* What a program submitted for one bitstream slot: what the hardware will be told. */
struct hjob {
	uint32_t frame, ref_count, config2, segments;
	uint8_t ref[MH_MAX_REFS];
	bool has_collocated;
	uint8_t collocated;
};

struct hbuf;

struct hsession {
	struct dtv_hevc_session *s;
	uint32_t slot;
	uint64_t id;
	uint32_t owner;
	struct hfe_sizes z;
	struct hbuf *frame[MH_MAX_FRAMES], *stream[MH_MAX_BITSTREAMS];
	struct hbuf *commands, *prediction, *coefficients, *motion, *tables;
	struct expect x;
	struct hjob job[MH_MAX_BITSTREAMS];
	bool open;
};

/* ---- The fake RAM -------------------------------------------------------------------------- */

struct leaf {
	uint8_t *cpu;	/* the CPU's address of the leaf, or NULL */
	uint32_t owner; /* the buffer it belongs to, 0 for none */
	bool ram_dirty; /* the decoder wrote it and nobody invalidated: RAM is ahead of the CPU */
	bool cpu_dirty; /* the CPU wrote it and nobody cleaned: the CPU is ahead of RAM */
	uint8_t *shadow;
};

static struct leaf *leaves;
static uint64_t next_phys;		/* the allocator's bump, in bytes */
static bool next_buffer_unaligned;	/* the next page made is not on a host page */
static uint32_t engine_pages_unaligned; /* 1: the root page, 2: the fault page */
static bool bad_segment;  /* the next buffer made answers a physical address no leaf starts at */
static bool tables_short; /* the session's tables are said to hold no leaf at all */

struct segment {
	uint64_t offset, phys, bytes;
};

struct hbuf {
	struct dtv_hevc_buffer view; /* what the cores see, first */
	uint32_t id;
	uint64_t bytes;
	uint32_t segments;
	struct segment seg[4];
	bool held;	/* a session holds it */
	bool given_up;	/* its client freed it, or is gone */
	bool abandoned; /* the decoder may still reach it: never given back */
	bool alive;
	bool bad_segment; /* its segments answer a physical address no leaf starts at */
};

static struct hbuf *bufs[1024];
static uint32_t nbufs;
static uint32_t live_buffers, released_buffers, abandoned_buffers;
static uint32_t live_sessions, freed_sessions;
static struct hsession sessions[32];
static uint32_t nsessions;

/* ---- The trace ----------------------------------------------------------------------------- */

struct access {
	uint8_t op; /* r, w, y (a barrier), f (the firmware), b (the interrupt taken) */
	uint8_t window;
	uint32_t off;
	uint32_t value;
};

/* ---- The board ----------------------------------------------------------------------------- */

struct board {
	/* Time. */
	uint64_t now_us;

	/* What a test may make wrong before the start. */
	uint32_t debug, misc0, control0, shoot0, root0, start0, illegal0, cap0, end0, shared0,
	    control4, control5;
	uint32_t version;
	uint32_t irq_startup;
	bool irq_write_stuck;
	uint32_t irq_extra;	/* a latch that is not ours and never clears */
	bool flush_never_ends;	/* IOMMU2's own flush */
	bool shared_never_ends; /* the shared cache's */
	uint32_t flush_fault;	/* bits a flush of IOMMU2 leaves in the control word */
	uint32_t shared_fault;	/* bits the shared cache's flush leaves */
	uint32_t drop_write;	/* an IOMMU offset whose writes do not take */
	bool root_drifts;	/* the root register changes after the first reading of it */
	bool control_late;	/* the control word changes after the flush, before translating() */
	bool shared_late;	/* the shared word changes after the flush, before translating() */
	bool control4_late;	/* IOMMU4's control reads nonzero only at the second peaceful() */
	bool bind_fails;
	bool hang_phase;	     /* a phase that never ends */
	bool hang_second;	     /* the second phase never ends */
	bool wrong_latch;	     /* a phase ends with the other latch */
	bool double_irq;	     /* a phase's interrupt comes twice */
	bool complete_in_sleep;	     /* a phase ends while the thread sleeps */
	bool foreign_in_phase;	     /* a latch that is not ours appears once a phase was armed */
	uint32_t faults_to_come;     /* accesses a test made untranslatable on purpose */
	bool foreign_after_precheck; /* ... or right after the engine's first look, before its
					writes */
	bool irq_mask_stuck;	     /* the sources' enable does not take, from the start */
	bool irq_mask_stuck_late;    /* ... or only at the first job */
	int consumed_delta;	     /* what the decoder says it consumed, off the count */
	bool consumed_over;	     /* it says it consumed more than the count */
	int count_off;		     /* what it says the count is, off what the job gave */
	uint32_t fault_bits;	     /* what a fault leaves in the control word */
	uint32_t drift_off; /* an IOMMU register that changes right after it was first read */
	uint32_t reads[16384u / 4u];
	bool bad_segment; /* the next buffer made answers a physical address no leaf starts at */
	uint32_t set_rate_asks; /* what SET_CLOCK_RATE was asked, the largest */

	/* The firmware. */
	uint32_t fw_calls, health_calls;
	uint32_t board_rev;
	int board_rc;
	uint32_t clock_state, clock_rate, clock_max;
	int clock_rc;		   /* what the refused tag answers */
	uint32_t clock_refuse_tag; /* 0: none refuses */
	bool clock_state_stuck;	   /* SET_CLOCK_STATE is answered, the state stays off */
	uint32_t
	    clock_rate_answer; /* what GET_CLOCK_RATE answers once the rate was set: 0, the rate */
	uint32_t temp_millic;
	int temp_rc, throttled_rc;
	uint32_t throttled;

	/* IOMMU2. */
	uint32_t control, root, cap, shoot, start, end, misc, illegal, violation;
	uint32_t debug_r, misc_r, control4_r, control5_r, shared;
	bool control_flushing, shared_flushing;
	bool control_flushed, shared_flushed;
	bool control_late_pending, shared_late_pending;
	uint32_t root_reads;
	uint64_t control_busy_until, shared_busy_until;
	uint32_t flushes;
	bool control4_read, shared_read_once;

	/* The decoder. */
	uint32_t dec[DEC_WORDS];
	bool phase_armed;
	bool phase_running;
	uint32_t phase;
	uint32_t phases;

	/* The interrupt block and its line. */
	bool irq_written;
	uint32_t irq_mask;
	bool latch0, latch4;
	bool gic_registered, gic_unmasked;
	uint32_t handler_calls, bind_calls;
	uint32_t storms, doubled;

	/* The walks. */
	uint32_t walks, faults, writes;
	uint32_t tlb_l1[256];
	uint32_t tlb_l2[256][1024];
	bool tlb_valid[256];

	/* The job and the session the decoder works for. */
	struct hsession *active;
	struct hsession *job_session;
	struct hjob job;
	bool job_set;

	/* The cache ops, in order. */
	struct {
		void *ptr;
		uint64_t bytes;
		bool publish;
	} cache[4096];
	uint32_t ncache;

	/* The log. */
	char log[64][192];
	uint32_t nlog;
	uint32_t refusals;
	bool dead;

	/* The trace. */
	struct access trace[TRACE_MAX];
	uint32_t ntrace;
	uint32_t dead_accesses;
};

static struct board B;
static struct dtv_hevc_engine E;
static struct dtv_hevc_service S;
static struct hbuf *root_buf, *fault_buf;
static int lock_depth;
static bool in_handler;

static struct hsession *session_of(struct dtv_hevc_session *s);
static void deliver(void);
static void phase_ends(void);
static void phase_ends(void);
static void flush_tlb(void);

static uint64_t up(uint64_t v, uint64_t n)
{
	return (v + n - 1u) / n * n;
}

/* ---- The trace ----------------------------------------------------------------------------- */

static void trace(uint8_t op, uint8_t window, uint32_t off, uint32_t value)
{
	if (B.dead) {
		/* die() reads the fault registers before it says so; nothing may follow. */
		B.dead_accesses++;
	}
	if (B.ntrace < TRACE_MAX) {
		B.trace[B.ntrace].op = op;
		B.trace[B.ntrace].window = window;
		B.trace[B.ntrace].off = off;
		B.trace[B.ntrace].value = value;
	}
	B.ntrace++;
}

static uint32_t count_op(uint8_t op, uint32_t from)
{
	uint32_t n = 0;

	for (uint32_t i = from; i < B.ntrace && i < TRACE_MAX; ++i) {
		if (B.trace[i].op == op) {
			n++;
		}
	}
	return n;
}

#define ANY 0x7edadb01u /* a trace entry whose value is not looked at */

static bool same(const struct access *a, uint8_t op, uint8_t window, uint32_t off, uint32_t value)
{
	return a != NULL && a->op == op && a->window == window && a->off == off &&
	       (value == ANY || a->value == value);
}

#define TR(op, window, off, value) ((struct access){(op), (window), (off), (value)})

/* ---- The buffers --------------------------------------------------------------------------- */

static uint64_t ram_alloc(uint64_t bytes, uint64_t align)
{
	next_phys = up(next_phys, align);
	if (next_phys + bytes > (uint64_t)RAM_LEAVES * LEAF) {
		fail("the fake RAM is full");
		return 0u;
	}
	const uint64_t at = next_phys;

	next_phys += bytes;
	return at;
}

/* mode 0: one segment; 1: two, the first half rounded to three leaves; 2: two, the first of
 * one leaf only, so that whatever a session maps first straddles the boundary. */
static struct hbuf *hbuf_new(uint64_t bytes, uint32_t mode)
{
	struct hbuf *b = calloc(1u, sizeof(*b));

	if (b == NULL || nbufs >= sizeof bufs / sizeof bufs[0]) {
		fail("no buffer");
		free(b);
		return NULL;
	}
	bytes = up(bytes, HOST_PAGE);
	b->view.cpu = aligned_alloc(HOST_PAGE, bytes);
	if (b->view.cpu == NULL) {
		fail("no memory for a buffer");
		free(b);
		return NULL;
	}
	memset(b->view.cpu, 0, bytes);
	b->view.bytes = bytes;
	b->bytes = bytes;
	b->id = ++nbufs;
	b->alive = true;
	b->bad_segment = bad_segment;
	bad_segment = false;
	live_buffers++;
	bufs[b->id - 1u] = b;
	if ((mode == 1u && bytes >= 8u * LEAF) || (mode == 2u && bytes >= 2u * LEAF)) {
		const uint64_t n0 = mode == 1u ? (bytes / 2u) & ~(uint64_t)(3u * LEAF) : LEAF;

		b->segments = 2u;
		b->seg[0] = (struct segment){0u, ram_alloc(n0, LEAF), n0};
		(void)ram_alloc(3u * LEAF, LEAF); /* a gap: the segments are two places */
		b->seg[1] = (struct segment){n0, ram_alloc(bytes - n0, LEAF), bytes - n0};
	} else {
		const bool off = next_buffer_unaligned && bytes == HOST_PAGE;

		b->segments = 1u;
		if (off) {
			next_phys =
			    up(next_phys, HOST_PAGE) + LEAF; /* a page that is not a host page */
		}
		b->seg[0] = (struct segment){0u, ram_alloc(bytes, off ? LEAF : HOST_PAGE), bytes};
		if (off) {
			next_buffer_unaligned = false; /* asked for one page only */
		}
	}
	for (uint32_t s = 0u; s < b->segments; ++s) {
		const uint64_t first = b->seg[s].phys / LEAF;

		for (uint64_t i = 0u; i < b->seg[s].bytes / LEAF; ++i) {
			leaves[first + i].cpu = b->view.cpu + b->seg[s].offset + i * LEAF;
			leaves[first + i].owner = b->id;
		}
	}
	return b;
}

static struct hbuf *hbuf_of(struct dtv_hevc_buffer *view)
{
	for (uint32_t i = 0u; i < nbufs; ++i) {
		if (&bufs[i]->view == view) {
			return bufs[i];
		}
	}
	fail("a buffer the harness did not make");
	return NULL;
}

/* The CPU physical address of a byte of a buffer. */
static uint64_t phys_of(const struct hbuf *b, uint64_t offset)
{
	for (uint32_t i = 0u; i < b->segments; ++i) {
		if (offset >= b->seg[i].offset && offset - b->seg[i].offset < b->seg[i].bytes) {
			return b->seg[i].phys + (offset - b->seg[i].offset);
		}
	}
	fail("offset %llu outside a buffer", (unsigned long long)offset);
	return 0u;
}

static void hbuf_release(struct hbuf *b)
{
	if (!b->alive) {
		fail("a buffer given back twice");
		return;
	}
	b->alive = false;
	live_buffers--;
	released_buffers++;
	free(b->view.cpu);
	b->view.cpu = NULL;
}

/* The leaf a CPU address is in: the harness' buffers are few. */
static uint64_t leaf_of_cpu(const void *ptr)
{
	const uintptr_t at = (uintptr_t)ptr;

	for (uint32_t i = 0u; i < nbufs; ++i) {
		const struct hbuf *b = bufs[i];

		if (b->alive && at >= (uintptr_t)b->view.cpu &&
		    at < (uintptr_t)b->view.cpu + b->bytes) {
			return phys_of(b, at - (uintptr_t)b->view.cpu) / LEAF;
		}
	}
	fail("a CPU address in no buffer");
	return 0u;
}

/* What a program wrote through its mapping, or the kernel copied: the CPU is ahead of RAM. */
static void cpu_writes(struct hbuf *b, uint64_t offset, uint64_t bytes)
{
	for (uint64_t at = offset & ~(uint64_t)(LEAF - 1u); at < offset + bytes; at += LEAF) {
		leaves[phys_of(b, at) / LEAF].cpu_dirty = true;
	}
}

/* ---- The walks ----------------------------------------------------------------------------- */

struct translation {
	bool ok, write;
	uint64_t leaf;
};

static struct translation walk(uint64_t iova)
{
	struct translation t = {false, false, 0u};
	uint32_t l2;

	B.walks++;
	if ((B.control & M_OPERATING) != M_OPERATING || iova >> 22 >= 256u ||
	    !B.tlb_valid[iova >> 22]) {
		return t;
	}
	const uint32_t l1 = B.tlb_l1[iova >> 22];

	if (!(l1 & PTE_VALID)) {
		return t;
	}
	l2 = B.tlb_l2[iova >> 22][(iova >> 12) & 1023u];
	if (!(l2 & PTE_VALID)) {
		return t;
	}
	t.ok = true;
	t.write = (l2 & PTE_WRITE) != 0u;
	t.leaf = (l2 & PAGE_MASK) % RAM_LEAVES;
	return t;
}

/* What the tables name takes effect when a flush of IOMMU2 ends: the first level is read from
 * the page the root register names, the second level from the pages it names. */
static void flush_tlb(void)
{
	const uint32_t *l1;

	B.flushes++;
	B.active = NULL;
	if (B.root >= RAM_LEAVES || leaves[B.root].cpu == NULL) {
		fail("the root register names no page: 0x%x", B.root);
		return;
	}
	l1 = (const uint32_t *)leaves[B.root].cpu;
	for (uint32_t i = 0u; i < 256u; ++i) {
		B.tlb_l1[i] = l1[i];
		B.tlb_valid[i] = true;
		if (!(l1[i] & PTE_VALID)) {
			continue;
		}
		const uint64_t page = (l1[i] & PAGE_MASK) % RAM_LEAVES;

		if (page >= RAM_LEAVES || leaves[page].cpu == NULL) {
			fail("a first level entry names no page: 0x%x", l1[i]);
			B.tlb_valid[i] = false;
			continue;
		}
		if (B.root < RAM_LEAVES && leaves[B.root].cpu_dirty) {
			fail("the decoder read a root table the CPU had not cleaned");
		}
		if (leaves[page].cpu_dirty) {
			fail("the decoder read a second level table the CPU had not cleaned");
		}
		memcpy(B.tlb_l2[i], leaves[page].cpu, LEAF);
		for (uint32_t s = 0u; s < nsessions; ++s) {
			if (sessions[s].tables != NULL &&
			    sessions[s].tables->id == leaves[page].owner) {
				B.active = &sessions[s];
			}
		}
	}
}

/* The decoder writes a leaf: RAM is ahead of the CPU until somebody invalidates. */
static void decoder_writes_leaf(uint64_t leaf)
{
	if (leaf >= RAM_LEAVES || leaves[leaf].cpu == NULL) {
		fail("a write to a leaf that is not RAM");
		return;
	}
	if (leaves[leaf].cpu_dirty) {
		fail("the decoder wrote a leaf whose CPU lines were not cleaned: they would come "
		     "back over its picture");
	}
	if (!leaves[leaf].ram_dirty) {
		leaves[leaf].shadow = malloc(LEAF);
		if (leaves[leaf].shadow == NULL) {
			fail("no memory");
			return;
		}
		memcpy(leaves[leaf].shadow, leaves[leaf].cpu, LEAF);
		leaves[leaf].ram_dirty = true;
	}
	for (uint32_t i = 0u; i < LEAF; ++i) {
		leaves[leaf].shadow[i] ^= 0xa5u;
	}
	B.writes++;
}

/* An access that does not translate is redirected to the fault page: a write leaves a mark. */
static void fault(uint64_t iova, bool write)
{
	B.faults++;
	B.violation = (uint32_t)iova;
	B.control |= B.fault_bits;
	if (write) {
		decoder_writes_leaf((B.illegal & ~M_SINGLE) % RAM_LEAVES);
	}
}

/*
 * The decoder accesses [iova, iova + bytes): every leaf must translate, with the write
 * permission where it writes, and be the leaf of `object` that holds `offset` at iova.
 */
static void access(uint64_t iova, uint64_t bytes, bool write, const struct hbuf *object,
		   uint64_t offset, const char *what)
{
	const uint64_t first = iova & ~(uint64_t)(LEAF - 1u);

	if (B.job_set && B.active != B.job_session) {
		fail("%s: the tables in use are not the job's session's", what);
		return;
	}
	for (uint64_t at = first; at < iova + bytes; at += LEAF) {
		const struct translation t = walk(at);
		const int64_t object_at = (int64_t)offset + (int64_t)at - (int64_t)iova;

		if (object_at < 0) {
			fail("%s: the access starts before its buffer", what);
			return;
		}
		const uint64_t expected =
		    phys_of(object, (uint64_t)object_at) & ~(uint64_t)(LEAF - 1u);

		if (!t.ok || (write && !t.write)) {
			if (B.faults_to_come == 0u) {
				fail("%s: an access at 0x%llx did not translate%s", what,
				     (unsigned long long)at,
				     write ? ", or without the permission" : "");
			}
			B.faults_to_come = B.faults_to_come > 0u ? B.faults_to_come - 1u : 0u;
			fault(at, write);
			return;
		}
		if (t.leaf * LEAF != expected || leaves[t.leaf].owner != object->id) {
			fail("%s: the access at 0x%llx landed in leaf 0x%llx, not the buffer's "
			     "0x%llx",
			     what, (unsigned long long)at, (unsigned long long)t.leaf,
			     (unsigned long long)(expected / LEAF));
			return;
		}
		if (!write && leaves[t.leaf].cpu_dirty) {
			fail("%s: the decoder read at 0x%llx what the CPU had not cleaned", what,
			     (unsigned long long)at);
		}
		if (write) {
			decoder_writes_leaf(t.leaf);
		}
	}
}

/* ---- The decoder's phases ------------------------------------------------------------------ */

static void phase_ends(void)
{
	const uint32_t count = B.dec[D_FIFO_COUNT / 4u];

	B.phase_running = false;
	B.now_us += B.phase == 1u ? PHASE1_US : PHASE2_US;
	if (B.phase == 1u) {
		B.dec[D_COUNT / 4u] = (uint32_t)((int32_t)count + B.count_off);
		B.dec[D_CONSUMED / 4u] = (uint32_t)((int32_t)count + (B.consumed_over ? 1 : 0) -
						    (int32_t)B.consumed_delta);
		B.dec[D_STATUS / 4u] = 0x1234u;
	}
	const bool first = B.phase == 1u;

	if (first != B.wrong_latch) {
		B.latch0 = true;
	} else {
		B.latch4 = true;
	}
}

static bool phase_hangs(void)
{
	return B.phase == 1u ? B.hang_phase : B.hang_second;
}

/* Which bitstream slot the commands lie in: the session's own copy has four. */
static uint32_t slot_of_commands(const struct hsession *hs, uint64_t iova)
{
	for (uint32_t i = 0u; i < MH_MAX_BITSTREAMS; ++i) {
		if (iova >= hs->x.fifo[i] && iova < hs->x.fifo[i] + DTV_HEVC_FIFO_BYTES) {
			return i;
		}
	}
	return MH_MAX_BITSTREAMS;
}

/* The command FIFO the hardware executes, and the scratch the entropy stage writes. */
static void phase1_starts(void)
{
	const uint64_t fifo = (uint64_t)B.dec[D_FIFO_BASE / 4u] << 6;
	const uint32_t count = B.dec[D_FIFO_COUNT / 4u];
	const struct hsession *hs = B.active;
	uint32_t slot;
	uint32_t slices_ended = 0u;

	if (!B.phase_armed) {
		fail("phase one started with the interrupt's sources not enabled");
	}
	if (hs == NULL || !B.job_set || hs != B.job_session) {
		fail("phase one started with no job's tables in use");
		return;
	}
	slot = slot_of_commands(hs, fifo);
	B.phase_armed = false;
	B.phase_running = true;
	B.phase = 1u;
	B.phases++;
	if (B.foreign_in_phase) {
		B.irq_extra = 0x100u;
	}
	if (slot == MH_MAX_BITSTREAMS) {
		fail("the commands are at no slot of the session");
		return;
	}
	access(fifo, (uint64_t)count * 8u, false, hs->commands, fifo - hs->x.fifo[0],
	       "the commands");
	for (uint32_t i = 0u; i < count; ++i) {
		const uint64_t at = fifo + (uint64_t)i * 8u;
		const struct translation t = walk(at);
		uint64_t entry;
		uint32_t reg, value;

		if (!t.ok) {
			return; /* access() above said it */
		}
		if (leaves[t.leaf].ram_dirty) {
			memcpy(&entry, leaves[t.leaf].shadow + (at % LEAF), 8u);
		} else {
			memcpy(&entry, leaves[t.leaf].cpu + (at % LEAF), 8u);
		}
		reg = (uint32_t)entry;
		value = (uint32_t)(entry >> 32);
		if (reg >= D_R2_PU) {
			fail("a phase two register written through the command FIFO: 0x%x", reg);
			return;
		}
		if (reg == D_FIFO_BASE || reg == D_FIFO_COUNT) {
			fail("the command FIFO armed through itself: 0x%x", reg);
			return;
		}
		if (reg == D_BITS_CONTROL && (value & 0x80u) != 0u) {
			/* The bitstream: from the base, at the offset the control word carries, the
			 * count. */
			const uint64_t from =
			    ((uint64_t)B.dec[D_BITS_BASE / 4u] << 6) + (value & 63u);
			const uint32_t n = B.dec[D_BITS_COUNT / 4u];
			const uint64_t used = hs->s->stream[slot].used;

			if (from < hs->x.source[slot] || from - hs->x.source[slot] > used ||
			    n > used || from - hs->x.source[slot] > used - n) {
				fail("a bitstream read outside the bytes the job gave: 0x%llx + %u",
				     (unsigned long long)from, n);
				return;
			}
			access(from, n, false, hs->stream[slot], from - hs->x.source[slot],
			       "the bitstream");
		}
		if (reg == D_WAIT && (value & 31u) == 1u) {
			slices_ended++;
		}
		B.dec[reg / 4u] = value;
	}
	if (slices_ended != hs->job[slot].segments) {
		fail("the command FIFO does not end as the job said: %u slices for %u",
		     slices_ended, hs->job[slot].segments);
	}
	if ((B.dec[D_PU_BASE / 4u] << 6) != hs->x.prediction ||
	    (B.dec[D_COEFF_BASE / 4u] << 6) != hs->x.coefficients) {
		fail("the entropy stage's scratch is not the session's");
	}
	access(hs->x.prediction, hs->z.prediction, true, hs->prediction, 0u,
	       "the prediction units");
	access(hs->x.coefficients, hs->z.coefficients, true, hs->coefficients, 0u,
	       "the coefficients");
	if (!phase_hangs() && !B.complete_in_sleep) {
		phase_ends();
	}
}

/* The reconstruction: what it reads and what it writes, from the words phase two wrote. */
static void phase2_starts(void)
{
	const struct hsession *hs = B.active;
	const struct hjob *job = &B.job;
	const uint32_t columns = hs->z.columns;
	const uint64_t luma_span =
	    (uint64_t)hs->z.luma_pitch * (columns - 1u) + (uint64_t)hs->s->height * 128u;
	const uint64_t chroma_span =
	    (uint64_t)hs->z.luma_pitch * (columns - 1u) + (uint64_t)hs->s->height * 64u;
	const uint64_t luma = (uint64_t)B.dec[D_R2_LUMA / 4u] << 6;
	const uint64_t chroma = (uint64_t)B.dec[D_R2_CHROMA / 4u] << 6;
	const uint32_t config = B.dec[D_R2_CONFIG / 4u];

	if (!B.phase_armed) {
		fail("phase two started with the interrupt's sources not enabled");
	}
	if (hs == NULL || !B.job_set || hs != B.job_session) {
		fail("phase two started with no job's tables in use");
		return;
	}
	if (B.phase != 1u || B.phase_running) {
		fail("phase two started while phase one runs, or before it ran");
	}
	B.phase_armed = false;
	B.phase_running = true;
	B.phase = 2u;
	B.phases++;
	access(hs->x.prediction, hs->z.prediction, false, hs->prediction, 0u,
	       "the prediction units");
	access(hs->x.coefficients, hs->z.coefficients, false, hs->coefficients, 0u,
	       "the coefficients");
	if ((B.dec[D_R2_SIZE / 4u] & 0xffffu) != hs->s->width ||
	    (B.dec[D_R2_SIZE / 4u] >> 16) != hs->s->height) {
		fail("phase two's size is not the session's");
	}
	if (config != job->config2) {
		fail("phase two's config is not the job's: 0x%x for 0x%x", config, job->config2);
	}
	access(luma, luma_span, true, hs->frame[job->frame], 0u, "the output luma");
	access(chroma, chroma_span, true, hs->frame[job->frame], hs->z.chroma_offset,
	       "the output chroma");
	for (uint32_t i = 0u; i < MH_MAX_REFS; ++i) {
		const uint32_t slot = job->ref[i];
		const uint64_t ref_luma = (uint64_t)B.dec[(D_R2_REFERENCE + 16u * i) / 4u] << 6;
		const uint64_t ref_chroma = (uint64_t)B.dec[(D_R2_REFERENCE + 16u * i + 8u) / 4u]
					    << 6;

		access(ref_luma, luma_span, false, hs->frame[slot], 0u, "a reference luma");
		access(ref_chroma, chroma_span, false, hs->frame[slot], hs->z.chroma_offset,
		       "a reference chroma");
	}
	if ((config >> 15 & 1u) != 0u) {
		const uint64_t mv = (uint64_t)B.dec[D_R2_MV / 4u] << 6;

		access(mv, hs->z.motion, true, hs->motion,
		       (uint64_t)job->frame * up(hs->z.motion, HOST_PAGE), "the output motion");
	} else if (B.dec[D_R2_MV / 4u] != 0u) {
		fail("a motion address without motion to write");
	}
	if (job->has_collocated) {
		const uint64_t col = (uint64_t)B.dec[D_R2_COL / 4u] << 6;

		access(col, hs->z.motion, false, hs->motion,
		       (uint64_t)job->collocated * up(hs->z.motion, HOST_PAGE),
		       "the collocated motion");
	} else if (B.dec[D_R2_COL / 4u] != 0u) {
		fail("a collocated address without a collocated picture");
	}
	if (!phase_hangs() && !B.complete_in_sleep) {
		phase_ends();
	}
}

/* ---- IOMMU2, the decoder and the interrupt block -------------------------------------------- */

/* A flush of the model ends when a read finds the time passed: the tables take effect then. */
static uint32_t iommu_rd(uint32_t off)
{
	uint32_t v = 0u;

	switch (off) {
	case R_CONTROL:
		if (B.control_flushing && !B.flush_never_ends && B.now_us >= B.control_busy_until) {
			B.control_flushing = false;
			B.control &= ~M_CLEAR_TLB; /* the request bit goes when the flush is done */
			flush_tlb();
			B.control |= B.flush_fault;
			B.control_flushed = true;
			B.control_late_pending = true;
		} else if (B.control_late_pending) {
			/* The reading that made the flush end was a good one; the next sees the
			 * word the test made drift. */
			B.control_late_pending = false;
			B.control |= B.control_late ? 1u << 8 : 0u;
		}
		v = B.control | (B.control_flushing ? M_CLEARING : 0u);
		break;
	case R_SHARED:
		if (B.shared_flushing && !B.shared_never_ends && B.now_us >= B.shared_busy_until) {
			B.shared_flushing = false;
			B.shared &= ~2u;
			B.shared |= B.shared_fault;
			B.shared_late_pending = true;
		} else if (B.shared_late_pending) {
			B.shared_late_pending = false;
			B.shared |= B.shared_late ? 1u << 3 : 0u;
		}
		v = B.shared | (B.shared_flushing ? M_SHARED_BUSY : 0u);
		break;
	case R_ROOT:
		/* The third reading is inside translate(): the root moved since it was written. */
		v = B.root + (B.root_drifts && ++B.root_reads >= 3u ? 1u : 0u);
		break;
	case R_CAP:
		v = B.cap;
		break;
	case R_SHOOT:
		v = B.shoot;
		break;
	case R_START:
		v = B.start;
		break;
	case R_END:
		v = B.end;
		break;
	case R_MISC:
		v = B.misc;
		break;
	case R_ILLEGAL:
		v = B.illegal;
		break;
	case R_VIOLATION:
		v = B.violation;
		break;
	case R_DEBUG:
		v = B.debug_r;
		break;
	case R_CONTROL4:
		v = B.control4_r;
		if (B.control4_late) {
			v = B.control4_read ? 1u : 0u;
			B.control4_read = true;
		}
		break;
	case R_CONTROL5:
		v = B.control5_r;
		break;
	default:
		fail("a read of IOMMU2 at 0x%x, which the model does not know", off);
		v = 0xffffffffu;
		break;
	}
	if (off / 4u < sizeof B.reads / sizeof B.reads[0]) {
		B.reads[off / 4u]++;
		if (off == B.drift_off && B.reads[off / 4u] == 2u) {
			v ^= 1u; /* the second reading, the one of programmed(): it moved */
		}
	}
	return v;
}

static void iommu_wr(uint32_t off, uint32_t v)
{
	if (off == B.drop_write) {
		return; /* a write that does not take */
	}
	switch (off) {
	case R_CONTROL:
		if ((v & ~(M_OPERATING | M_CLEAR_TLB)) != 0u) {
			fail("a write of unknown bits to IOMMU2's control: 0x%x", v);
		}
		B.control = v;
		if (v & M_CLEAR_TLB) {
			B.control_flushing = true;
			B.control_busy_until = B.now_us + FLUSH_US;
		}
		break;
	case R_SHARED:
		B.shared = (B.shared & 0xff000000u) | (v & 0xffu);
		if (v & 2u) {
			B.shared_flushing = true;
			B.shared_busy_until = B.now_us + FLUSH_US;
		}
		break;
	case R_ROOT:
		B.root = v;
		break;
	case R_CAP:
		B.cap = v;
		break;
	case R_START:
		B.start = v;
		break;
	case R_END:
		B.end = v;
		break;
	case R_MISC:
		B.misc = v;
		break;
	case R_ILLEGAL:
		B.illegal = v;
		break;
	default:
		fail("a write to IOMMU2 at 0x%x: only its configuration registers are written",
		     off);
		break;
	}
}

static uint32_t irq_rd(void)
{
	if (!B.irq_written) {
		return B.irq_startup; /* the C0 startup word, until the first write */
	}
	return B.irq_mask | (B.latch0 ? 1u : 0u) | (B.latch4 ? 0x10u : 0u) | B.irq_extra;
}

static void irq_wr(uint32_t v)
{
	B.irq_written = true;
	if (B.irq_write_stuck) {
		return;
	}
	if (v & 0x01u) {
		B.latch0 = false; /* acknowledged */
	}
	if (v & 0x10u) {
		B.latch4 = false;
	}
	B.irq_mask = v & ~M_LATCH;
	if ((B.irq_mask_stuck || B.irq_mask_stuck_late) && (v & M_ENABLED_HEVC) == M_ENABLED_HEVC) {
		B.irq_mask = 0u; /* the write of the enable does not take */
	}
	B.phase_armed = (B.irq_mask & M_ENABLED_HEVC) == M_ENABLED_HEVC;
}

/* The block's output line, to the GIC. */
static bool line_asserted(void)
{
	return (B.latch0 && (B.irq_mask & 0x04u) != 0u) ||
	       (B.latch4 && (B.irq_mask & 0x40u) != 0u) || B.irq_extra != 0u;
}

/*
 * The GIC delivers the line: masked by the platform, the handler runs, and it alone gives the
 * line back.  A line still asserted after the handler gave it back is a storm.
 */
/* Whether the handler, after what it read of the block, read the decoder: it must not when
 * the interrupt was not the awaited one. */
static bool handler_read_decoder(void)
{
	uint32_t at = B.ntrace;

	while (at > 1u &&
	       !(B.trace[at - 1u].op == 'w' && B.trace[at - 1u].window == DTV_HEVC_WIN_IRQ &&
		 B.trace[at - 1u].value != M_ENABLED_HEVC)) {
		if (B.trace[at - 1u].op == 'r' && B.trace[at - 1u].window == DTV_HEVC_WIN_DECODER) {
			return true;
		}
		at--;
	}
	return false;
}

/* What the handler last read of the block: right before its acknowledgement. */
static uint32_t last_irq_read(void)
{
	for (uint32_t i = B.ntrace; i > 1u; --i) {
		if (B.trace[i - 1u].op == 'w' && B.trace[i - 1u].window == DTV_HEVC_WIN_IRQ &&
		    B.trace[i - 1u].value != M_ENABLED_HEVC) {
			return B.trace[i - 2u].value;
		}
	}
	fail("no acknowledgement of the block");
	return 0u;
}

static void deliver(void)
{
	if (in_handler) {
		B.storms++;
		return;
	}
	if (!B.gic_registered) {
		fail("an interrupt before the handler was registered");
		return;
	}
	if (!B.gic_unmasked) {
		return; /* masked: the GIC keeps it pending */
	}
	B.gic_unmasked = false;
	B.handler_calls++;
	in_handler = true;
	const bool again = dtv_hevc_interrupt(&E);

	in_handler = false;
	if (again) {
		B.gic_unmasked = true;
	}
	if (B.double_irq && B.doubled == 0u) {
		/* The block raises the same latch again, sources and all. */
		B.doubled++;
		B.irq_mask = M_ENABLED_HEVC;
		B.latch0 = true;
	} else if (B.gic_unmasked && line_asserted()) {
		B.storms++;
	}
}

static uint32_t op_rd32(void *ctx, uint32_t window, uint32_t off)
{
	uint32_t v = 0u;

	(void)ctx;
	if ((off & 3u) != 0u) {
		fail("an unaligned read at 0x%x", off);
	}
	switch (window) {
	case DTV_HEVC_WIN_IOMMU:
		v = iommu_rd(off);
		break;
	case DTV_HEVC_WIN_DECODER:
		if (off >= 0x10000u) {
			fail("a read outside the decoder's window");
			v = 0xffffffffu;
		} else {
			v = off == D_VERSION ? B.version : B.dec[off / 4u];
		}
		break;
	case DTV_HEVC_WIN_IRQ:
		if (off != 0u) {
			fail("a read of the interrupt block at 0x%x: it has one register", off);
		}
		v = irq_rd();
		break;
	default:
		fail("a read of window %u", window);
		break;
	}
	trace('r', (uint8_t)window, off, v);
	return v;
}

static void op_wr32(void *ctx, uint32_t window, uint32_t off, uint32_t val)
{
	(void)ctx;
	if ((off & 3u) != 0u) {
		fail("an unaligned write at 0x%x", off);
	}
	switch (window) {
	case DTV_HEVC_WIN_IOMMU:
		iommu_wr(off, val);
		break;
	case DTV_HEVC_WIN_DECODER:
		if (off >= 0x10000u) {
			fail("a write outside the decoder's window: 0x%x", off);
			break;
		}
		B.dec[off / 4u] = val;
		if (off == D_FIFO_BASE) {
			trace('w', window, off, val);
			phase1_starts();
			return;
		}
		if (off == D_R2_ROWS) {
			trace('w', window, off, val);
			phase2_starts();
			return;
		}
		break;
	case DTV_HEVC_WIN_IRQ:
		if (off != 0u) {
			fail("a write to the interrupt block at 0x%x: it has one register", off);
		}
		irq_wr(val);
		break;
	default:
		fail("a write to window %u", window);
		break;
	}
	trace('w', (uint8_t)window, off, val);
}

static uint64_t op_usec(void *ctx)
{
	(void)ctx;
	B.now_us++;
	if (B.now_us > 1000000000u) {
		/* A thousand seconds of the model's time: a wait that has no end. */
		fail("the model's clock ran away: a wait with no end");
		printf("%u checks, %u failed\n", checks, failures);
		exit(1);
	}
	return B.now_us;
}

static void op_barrier(void *ctx)
{
	(void)ctx;
	trace('y', 0u, 0u, 0u);
}

/* ---- The cache: the CPU's lines against the decoder's RAM ------------------------------------ */

static void op_publish(void *ctx, void *ptr, size_t bytes)
{
	(void)ctx;
	B.cache[B.ncache % 4096u].ptr = ptr;
	B.cache[B.ncache % 4096u].bytes = bytes;
	B.cache[B.ncache % 4096u].publish = true;
	B.ncache++;
	for (uintptr_t at = (uintptr_t)ptr; at < (uintptr_t)ptr + bytes;
	     at = (at | (LEAF - 1u)) + 1u) {
		const uint64_t leaf = leaf_of_cpu((const void *)at);

		if (leaves[leaf].ram_dirty) {
			fail("a clean over what the decoder wrote and nobody invalidated");
		}
		leaves[leaf].cpu_dirty = false;
	}
}

static void op_acquire(void *ctx, void *ptr, size_t bytes)
{
	(void)ctx;
	B.cache[B.ncache % 4096u].ptr = ptr;
	B.cache[B.ncache % 4096u].bytes = bytes;
	B.cache[B.ncache % 4096u].publish = false;
	B.ncache++;
	for (uintptr_t at = (uintptr_t)ptr; at < (uintptr_t)ptr + bytes;
	     at = (at | (LEAF - 1u)) + 1u) {
		const uint64_t leaf = leaf_of_cpu((const void *)at);

		if (leaves[leaf].ram_dirty) {
			memcpy(leaves[leaf].cpu, leaves[leaf].shadow, LEAF);
			free(leaves[leaf].shadow);
			leaves[leaf].shadow = NULL;
			leaves[leaf].ram_dirty = false;
		}
	}
}

/* ---- The firmware -------------------------------------------------------------------------- */

static int op_fw(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	uint32_t *w = value;

	(void)ctx;
	B.fw_calls++;
	trace('f', 0u, tag, bytes);
	if (tag == T_BOARD_REVISION) {
		CHECK(bytes == 4u);
		if (B.board_rc != 0) {
			return B.board_rc;
		}
		w[0] = B.board_rev;
		return 0;
	}
	if (tag == T_GET_TEMPERATURE) {
		CHECK(bytes == 8u);
		B.health_calls++;
		if (B.temp_rc != 0) {
			return B.temp_rc;
		}
		w[1] = B.temp_millic;
		return 0;
	}
	if (tag == T_GET_THROTTLED) {
		CHECK(bytes == 4u);
		B.health_calls++;
		if (B.throttled_rc != 0) {
			return B.throttled_rc;
		}
		w[0] = B.throttled;
		return 0;
	}
	if (tag == B.clock_refuse_tag) {
		return B.clock_rc;
	}
	switch (tag) {
	case T_GET_CLOCK_STATE:
		CHECK(bytes == 8u && w[0] == 11u);
		w[1] = B.clock_state;
		return 0;
	case T_GET_MAX_CLOCK_RATE:
		CHECK(bytes == 8u && w[0] == 11u);
		w[1] = B.clock_max;
		return 0;
	case T_GET_CLOCK_RATE:
		CHECK(bytes == 8u && w[0] == 11u);
		w[1] = B.clock_rate_answer != 0u ? B.clock_rate_answer : B.clock_rate;
		return 0;
	case T_SET_CLOCK_RATE:
		CHECK(bytes == 12u && w[0] == 11u && w[2] == 0u);
		CHECK(w[1] <= B.clock_max); /* never above what the firmware gives */
		if (w[1] > B.set_rate_asks) {
			B.set_rate_asks = w[1];
		}
		B.clock_rate = w[1];
		w[1] = B.clock_rate;
		return 0;
	case T_SET_CLOCK_STATE:
		CHECK(bytes == 8u && w[0] == 11u);
		if (!B.clock_state_stuck) {
			B.clock_state = w[1];
		}
		return 0;
	default:
		fail("a tag the model does not know: 0x%x", tag);
		return EIO;
	}
}

static int op_bind(void *ctx)
{
	(void)ctx;
	B.bind_calls++;
	trace('b', 0u, 0u, 0u);
	if (B.bind_fails) {
		return EBUSY;
	}
	if (B.gic_registered) {
		fail("the interrupt registered twice");
	}
	B.gic_registered = true;
	B.gic_unmasked = true; /* registered and enabled, as the platform does */
	return 0;
}

/* ---- The interrupt state's lock, the sleep, the wake ----------------------------------------- */

static bool op_lock(void *ctx)
{
	(void)ctx;
	lock_depth++;
	return false;
}

static void op_unlock(void *ctx, bool on)
{
	(void)ctx;
	(void)on;
	lock_depth--;
	if (lock_depth < 0) {
		fail("the interrupt lock released when not held");
		lock_depth = 0;
	}
	if (lock_depth == 0 && B.foreign_after_precheck) {
		B.foreign_after_precheck = false;
		B.irq_extra = 0x100u; /* a foreign latch, as the first look of a phase ends */
	}
	if (lock_depth == 0 && !in_handler && B.gic_unmasked && line_asserted()) {
		deliver(); /* the line was asserted under the lock: it is delivered now */
	}
}

static void op_sleep(void *ctx, bool *pending, uint64_t limit)
{
	(void)ctx;
	if (*pending) {
		return;
	}
	if (B.complete_in_sleep && B.phase_running) {
		phase_ends();
		if (B.gic_unmasked && line_asserted()) {
			deliver();
		}
	}
	if (!*pending) {
		B.now_us = limit + 1u; /* the limit passes with no interrupt */
	}
}

static void op_wake(void *ctx, bool *pending)
{
	(void)ctx;
	if (!in_handler) {
		fail("a wake from outside the handler");
	}
	(void)pending;
}

static void op_log(void *ctx, const char *fmt, ...)
{
	va_list ap;

	(void)ctx;
	if (B.nlog < sizeof B.log / sizeof B.log[0]) {
		va_start(ap, fmt);
		const int n = vsnprintf(B.log[B.nlog], sizeof B.log[0], fmt, ap);

		va_end(ap);
		(void)n;
		if (strstr(B.log[B.nlog], "stopped until the reboot") != NULL) {
			if (B.dead) {
				fail("the engine died twice");
			}
			B.dead = true;
		}
		if (strstr(B.log[B.nlog], "after death") != NULL) {
			B.refusals++;
		}
		B.nlog++;
	}
}

/* ---- The sessions' ops --------------------------------------------------------------------- */

static uint64_t op_segment(void *ctx, struct dtv_hevc_buffer *buffer, uint64_t offset,
			   uint32_t *bytes)
{
	const struct hbuf *b = hbuf_of(buffer);

	(void)ctx;
	for (uint32_t i = 0u; i < b->segments; ++i) {
		if (offset >= b->seg[i].offset && offset - b->seg[i].offset < b->seg[i].bytes) {
			*bytes = (uint32_t)(b->seg[i].bytes - (offset - b->seg[i].offset));
			return b->seg[i].phys + (offset - b->seg[i].offset) +
			       (b->bad_segment ? 64u : 0u);
		}
	}
	*bytes = 0u;
	return 0u;
}

static void op_unpin(void *ctx, struct dtv_hevc_buffer *buffer, bool abandon)
{
	struct hbuf *b = hbuf_of(buffer);

	(void)ctx;
	if (!b->held) {
		fail("a buffer unpinned that no session held");
	}
	b->held = false;
	if (abandon) {
		b->abandoned = true;
		abandoned_buffers++;
	}
	if (b->given_up && !b->abandoned) {
		hbuf_release(b); /* the last holder is gone and the client freed it */
	}
}

static void op_release(void *ctx, struct dtv_hevc_buffer *buffer)
{
	(void)ctx;
	hbuf_release(hbuf_of(buffer));
}

static void op_free_session(void *ctx, struct dtv_hevc_session *s)
{
	struct hsession *hs = session_of(s);

	(void)ctx;
	if (hs != NULL) {
		hs->s = NULL;
	}
	free(s);
	live_sessions--;
	freed_sessions++;
}

static const struct dtv_hevc_ops kOps = {
    op_rd32, op_wr32, op_usec,	 op_barrier, op_publish, op_acquire, op_fw,
    op_bind, op_lock, op_unlock, op_sleep,   op_wake,	 op_log,
};
static const struct dtv_hevc_session_ops kSessionOps = {
    NULL, op_segment, op_unpin, op_release, op_free_session,
};

static struct hsession *session_of(struct dtv_hevc_session *s)
{
	for (uint32_t i = 0u; i < nsessions; ++i) {
		if (sessions[i].s == s && s != NULL) {
			return &sessions[i];
		}
	}
	return NULL;
}

/* ---- The board, reset ---------------------------------------------------------------------- */

/* What a test set wrong is what the registers hold when the first OPEN comes. */
static void knobs_apply(void)
{
	B.debug_r = B.debug;
	B.misc = B.misc0;
	B.control = B.control0;
	B.shoot = B.shoot0;
	B.root = B.root0;
	B.start = B.start0;
	B.illegal = B.illegal0;
	B.cap = B.cap0;
	B.end = B.end0;
	B.shared = B.shared0;
	B.control4_r = B.control4;
	B.control5_r = B.control5;
}

static void board_reset(void)
{
	for (uint32_t i = 0u; i < nbufs; ++i) {
		free(bufs[i]->view.cpu);
		free(bufs[i]);
	}
	for (uint32_t i = 0u; i < nsessions; ++i) {
		free(sessions[i].s);
	}
	memset(bufs, 0, sizeof bufs);
	memset(sessions, 0, sizeof sessions);
	for (uint64_t l = 0u; l < RAM_LEAVES; ++l) {
		free(leaves[l].shadow);
		memset(&leaves[l], 0, sizeof leaves[l]);
	}
	nbufs = 0u;
	nsessions = 0u;
	next_phys = 0x10000000u;
	next_buffer_unaligned = false;
	engine_pages_unaligned = 0u;
	bad_segment = false;
	tables_short = false;
	live_buffers = released_buffers = abandoned_buffers = 0u;
	live_sessions = freed_sessions = 0u;
	memset(&B, 0, sizeof B);
	root_buf = fault_buf = NULL;
	lock_depth = 0;
	in_handler = false;
	B.now_us = 1000000u;
	B.debug = M_DEBUG_C0;
	B.misc0 = M_MISC_C0;
	B.cap0 = 0xfffu;
	B.end0 = 0xfffu;
	B.shared0 = M_C0_DISABLED;
	B.version = 0x202u;
	B.irq_startup = M_STARTUP;
	B.board_rev = PI5_REVISION;
	B.clock_state = 0u;
	B.clock_rate = 500000000u;
	B.clock_max = 910000000u;
	B.clock_rc = EIO;
	B.temp_millic = 45000u;
	knobs_apply();
	dtv_hevc_init(&E, &kOps, NULL, NULL, 0u, NULL, 0u);
	dtv_hevc_service_init(&S, &kSessionOps, &E);
}

/* The engine's two pages, as the shell makes them at the first OPEN. */
static void give_pages(void)
{
	const bool fresh = root_buf == NULL || fault_buf == NULL;

	if (!fresh) {
		return;
	}
	next_buffer_unaligned = engine_pages_unaligned == 1u;
	if (root_buf == NULL) {
		root_buf = hbuf_new(HOST_PAGE, false);
	}
	next_buffer_unaligned = engine_pages_unaligned == 2u;
	if (fault_buf == NULL) {
		fault_buf = hbuf_new(HOST_PAGE, false);
	}
	next_buffer_unaligned = false;
	if (root_buf == NULL || fault_buf == NULL) {
		fail("no pages for the engine");
		return;
	}
	dtv_hevc_init(&E, &kOps, NULL, (uint32_t *)root_buf->view.cpu,
		      (uint32_t)(phys_of(root_buf, 0u) / LEAF), (uint32_t *)fault_buf->view.cpu,
		      (uint32_t)(phys_of(fault_buf, 0u) / LEAF));
}

/* ---- The harness plays the shell ----------------------------------------------------------- */

static enum dtv_hevc_refusal last_refusal;
static enum dtv_hevc_accept last_accept; /* what session_accept last answered */
static bool open_may_fail; /* the next OPEN is expected to be refused: no check of it */
static enum dtv_hevc_ran last_ran;
static struct dtv_hevc_took last_took;

/* What the address plan must be: worked out here from the sizes, as Pectin's Plan has it
 * (hevc_service.cpp): whole leaves, 16 KiB of zeros after a padded buffer, 64 KiB of unmapped
 * space after each, everything 64 KiB aligned. */
struct placer {
	uint64_t at;
};

static uint64_t place(struct placer *p, uint64_t size, bool pad)
{
	const uint64_t start = p->at;

	p->at = up(start + up(size, LEAF) + (pad ? HOST_PAGE : 0u) + GUARD, GUARD);
	return start;
}

static void expect_plan(struct hsession *hs)
{
	const struct hfe_sizes *z = &hs->z;
	const struct dtv_hevc_session *s = hs->s;
	struct placer p = {GUARD};
	uint64_t all;

	for (uint32_t i = 0u; i < s->streams; ++i) {
		hs->x.source[i] = place(&p, s->stream[i].bytes, true);
	}
	all = place(&p, (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS, true);
	for (uint32_t i = 0u; i < MH_MAX_BITSTREAMS; ++i) {
		hs->x.fifo[i] = all + (uint64_t)i * DTV_HEVC_FIFO_BYTES;
	}
	hs->x.prediction = place(&p, z->prediction, false);
	hs->x.coefficients = place(&p, z->coefficients, false);
	for (uint32_t i = 0u; i < s->frames; ++i) {
		hs->x.frame[i].luma = place(&p, z->output, false);
		hs->x.frame[i].motion = place(&p, z->motion, false);
	}
	hs->x.end = p.at;

	/* What the core wrote must be that. */
	for (uint32_t i = 0u; i < s->streams; ++i) {
		CHECK(s->source[i].iova == hs->x.source[i]);
		CHECK(s->source[i].size == s->stream[i].bytes);
	}
	for (uint32_t i = 0u; i < MH_MAX_BITSTREAMS; ++i) {
		CHECK(s->fifo[i].iova == hs->x.fifo[i]);
		CHECK(s->fifo[i].size == DTV_HEVC_FIFO_BYTES);
	}
	CHECK(s->map.prediction.iova == hs->x.prediction &&
	      s->map.prediction.size == z->prediction);
	CHECK(s->map.coefficients.iova == hs->x.coefficients &&
	      s->map.coefficients.size == z->coefficients);
	CHECK(s->map.luma_pitch == z->luma_pitch && s->map.chroma_pitch == z->luma_pitch);
	CHECK(s->map.motion_pitch == z->motion_pitch);
	for (uint32_t i = 0u; i < s->frames; ++i) {
		CHECK(s->map.slot[i].luma.iova == hs->x.frame[i].luma &&
		      s->map.slot[i].luma.size == z->output);
		CHECK(s->map.slot[i].chroma.iova == hs->x.frame[i].luma + z->chroma_offset);
		CHECK(s->map.slot[i].chroma.size == z->output - z->chroma_offset);
		CHECK(s->map.slot[i].motion.iova == hs->x.frame[i].motion &&
		      s->map.slot[i].motion.size == z->motion);
	}
	CHECK(hs->x.end <= DTV_HEVC_SPACE_LIMIT);
	CHECK(s->space.count == dtv_hevc_session_table_count(hs->x.end));
	for (uint32_t i = 0u; i < s->space.count; ++i) {
		const uint64_t pa = phys_of(hs->tables, (uint64_t)i * LEAF);
		CHECK((s->space.l1[i] & ~PAGE_MASK) == PTE_VALID);
		CHECK((s->space.l1[i] & PAGE_MASK) * LEAF == pa);
	}
	for (uint32_t i = s->space.count; i < DTV_HEVC_TABLE_COUNT; ++i) {
		CHECK(s->space.l1[i] == 0u);
	}
	CHECK(!s->space.reachable);
}

/*
 * What a program asks with OPEN, and what the shell does with it (DtvHevc::open): the buffers
 * pinned -- a second use refused --, the kernel's memory made, the plan written twice around the
 * tables, the tables published, and the engine started before the session is in the table.
 */
static int hopen(struct hsession **out, uint32_t owner, uint32_t width, uint32_t height,
		 uint32_t depth, uint32_t frames, uint32_t streams, struct hbuf **frame_bufs,
		 struct hbuf **stream_bufs, uint32_t mode)
{
	struct hfe_sizes z = {0};
	struct mh_open in = {0};
	struct dtv_hevc_session *s = NULL;
	struct hsession *hs = NULL;
	enum dtv_hevc_refusal refusal = DTV_HEVC_REFUSAL_NONE;
	enum dtv_hevc_start started;
	uint64_t end = 0u, id = 0u;
	uint32_t slot;
	int rc = DTV_HEVC_OK;

	*out = NULL;
	last_refusal = DTV_HEVC_REFUSAL_NONE;
	in.version = MH_VERSION;
	in.width = width;
	in.height = height;
	in.depth = depth;
	in.frames = frames;
	in.bitstreams = streams;
	for (uint32_t i = 0u; i < frames; ++i) {
		in.frame_bo[i] = i;
	}
	for (uint32_t i = 0u; i < streams; ++i) {
		in.bitstream_bo[i] = i;
	}
	rc = dtv_hevc_open_check(&in, &z);
	if (rc != DTV_HEVC_OK) {
		return rc;
	}
	slot = dtv_hevc_open_slot(&S);
	if (!dtv_hevc_usable(&E)) {
		return DTV_HEVC_EOFFLINE;
	}
	if (slot == DTV_HEVC_MAX_SESSIONS) {
		if (getenv("DTV_HEVC_HOST_DEBUG") != NULL) {
			printf("  no slot: %u sessions live\n", live_sessions);
		}
		return DTV_HEVC_ENORES;
	}
	s = calloc(1u, sizeof(*s));
	if (s == NULL || nsessions >= sizeof sessions / sizeof sessions[0]) {
		free(s);
		return DTV_HEVC_ENOMEM;
	}
	live_sessions++;
	hs = &sessions[nsessions++];
	memset(hs, 0, sizeof(*hs));
	hs->s = s;
	hs->owner = owner;
	hs->z = z;
	hs->slot = slot;
	s->owner = (void *)(uintptr_t)(owner + 1u);
	s->width = width;
	s->height = height;
	s->depth = depth;
	s->frames = frames;
	s->streams = streams;
	for (uint32_t i = 0u; i < frames && rc == DTV_HEVC_OK; ++i) {
		struct hbuf *b = frame_bufs[i];

		if (b == NULL || !b->alive || b->held || b->abandoned || b->view.bytes < z.output) {
			rc = DTV_HEVC_EPERM;
			break;
		}
		b->held = true;
		hs->frame[i] = b;
		s->frame[i].buffer = &b->view;
	}
	for (uint32_t i = 0u; i < streams && rc == DTV_HEVC_OK; ++i) {
		struct hbuf *b = stream_bufs[i];

		if (b == NULL || !b->alive || b->held || b->abandoned || b->view.bytes < LEAF) {
			rc = DTV_HEVC_EPERM;
			break;
		}
		b->held = true;
		hs->stream[i] = b;
		s->stream[i].buffer = &b->view;
		s->stream[i].bytes = b->view.bytes < DTV_HEVC_MAX_STREAM ? (uint32_t)b->view.bytes
									 : DTV_HEVC_MAX_STREAM;
	}
	if (rc == DTV_HEVC_OK) {
		hs->commands =
		    hbuf_new((uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS + HOST_PAGE, mode);
		hs->prediction = hbuf_new(z.prediction, mode);
		hs->coefficients = hbuf_new(z.coefficients, mode);
		hs->motion = hbuf_new((uint64_t)frames * up(z.motion, HOST_PAGE), mode);
		if (hs->commands == NULL || hs->prediction == NULL || hs->coefficients == NULL ||
		    hs->motion == NULL) {
			rc = DTV_HEVC_ENOMEM;
		} else {
			s->commands = &hs->commands->view;
			s->prediction = &hs->prediction->view;
			s->coefficients = &hs->coefficients->view;
			s->motion = &hs->motion->view;
		}
	}
	if (rc == DTV_HEVC_OK && !dtv_hevc_session_layout(&S, s, &z, &end)) {
		rc = DTV_HEVC_ENORES;
		if (getenv("DTV_HEVC_HOST_DEBUG") != NULL) {
			printf("  the layout refused: slot %u, frames %u, output %u\n", slot,
			       s->frames, z.output);
		}
	}
	if (rc == DTV_HEVC_OK) {
		hs->tables = hbuf_new((uint64_t)dtv_hevc_session_table_count(end) * LEAF, mode);
		if (hs->tables == NULL) {
			rc = DTV_HEVC_ENOMEM;
		} else {
			s->tables = &hs->tables->view;
			if (tables_short) {
				hs->tables->view.bytes =
				    0u; /* no leaf of tables: the core must see it */
			}
		}
	}
	if (rc == DTV_HEVC_OK &&
	    (!dtv_hevc_session_tables(&S, s, end) || !dtv_hevc_session_layout(&S, s, &z, &end))) {
		rc = DTV_HEVC_ENOMEM;
	}
	if (rc == DTV_HEVC_OK) {
		/* The kernel wrote the tables: their lines are dirty until the session publishes
		 * them. */
		cpu_writes(hs->tables, 0u, (uint64_t)s->space.count * LEAF);
	}
	if (rc == DTV_HEVC_OK) {
		dtv_hevc_session_publish(&S, s);
		give_pages();
		if (dtv_hevc_life(&E) == DTV_HEVC_COLD) {
			knobs_apply(); /* what the board holds when it is first asked; never again
					*/
		}
		started = dtv_hevc_start(&E, &refusal);
		last_refusal = refusal;
		if (started == DTV_HEVC_STARTED) {
			rc = dtv_hevc_open_commit(&S, s, slot, &id);
		} else if (started == DTV_HEVC_START_REFUSED) {
			rc = DTV_HEVC_ENOTREADY;
		} else {
			rc = DTV_HEVC_EOFFLINE;
		}
	}
	if (rc != DTV_HEVC_OK) {
		/* What the shell does when an OPEN fails: nothing of it was given to the decoder.
		 */
		dtv_hevc_session_abandon(&S, s);
		nsessions--;
		return rc;
	}
	hs->id = id;
	hs->open = true;
	CHECK(s->id == (uint32_t)id);
	CHECK(id == dtv_hevc_open_id(S.opened, slot));
	CHECK(S.session[slot] == s);
	CHECK(s->open);
	expect_plan(hs);
	*out = hs;
	return DTV_HEVC_OK;
}

/* A job as a program submits it, from a vector: the frame it writes and what it refers to. */
static void job_from_vector(struct mh_job *j, uint64_t session, uint32_t bitstream,
			    const struct dtv_hevc_fifo_vector *v, uint32_t frame,
			    uint32_t ref_count, const uint8_t *ref)
{
	memset(j, 0, sizeof(*j));
	j->version = MH_VERSION;
	j->session = session;
	j->bitstream = bitstream;
	j->bitstream_bytes = v->bitstream_bytes;
	j->fifo_entries = v->count;
	j->poc = v->poc;
	j->config2 = v->config2;
	j->segments = v->segments;
	j->frame = (uint8_t)frame;
	j->write_motion = v->write_motion;
	j->has_collocated = v->has_collocated;
	j->collocated = v->collocated;
	j->ref_count = (uint8_t)ref_count;
	j->log2_ctb = (uint8_t)v->log2_ctb;
	for (uint32_t i = 0u; i < MH_MAX_REFS; ++i) {
		j->ref_frame[i] = i < ref_count ? ref[i] : 0u;
		j->ref_poc[i] = i < ref_count ? (int32_t)ref[i] : 0;
	}
}

/* SUBMIT as the shell does it: the job read once, the bitstream reserved, the commands copied
 * into the kernel's copy, checked there, and the job queued or refused. */
static int hsubmit(struct hsession *hs, uint32_t slot, const struct mh_job *j, const uint64_t *fifo,
		   uint64_t *serial)
{
	struct dtv_hevc_input in;
	struct dtv_hevc_session *s = NULL;
	struct mh_job parsed = {0};
	uint8_t *input = malloc(sizeof(*j) + (size_t)j->fifo_entries * 8u);
	uint32_t reserved = 0u;
	bool copied;
	int rc;

	*serial = 0u;
	if (input == NULL) {
		fail("no memory");
		return DTV_HEVC_ENOMEM;
	}
	memcpy(input, j, sizeof(*j));
	memcpy(input + sizeof(*j), fifo, (size_t)j->fifo_entries * 8u);
	in.from = input;
	in.size = sizeof(*j) + (uint64_t)j->fifo_entries * 8u;
	in.by_descriptor = false;
	rc = dtv_hevc_job_parse(&in, &parsed);
	if (rc != DTV_HEVC_OK) {
		goto out;
	}
	rc = dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &s, &reserved);
	if (rc != DTV_HEVC_OK) {
		goto out;
	}
	CHECK(s == hs->s && reserved == slot);
	CHECK(s->users == 1u && s->stream[slot].busy);
	memcpy(hs->s->commands->cpu + (size_t)slot * DTV_HEVC_FIFO_BYTES, input + sizeof(*j),
	       (size_t)j->fifo_entries * 8u);
	cpu_writes(hs->commands, (size_t)slot * DTV_HEVC_FIFO_BYTES, (size_t)j->fifo_entries * 8u);
	last_accept = dtv_hevc_session_accept(hs->s, slot, &parsed);
	copied = last_accept == DTV_HEVC_ACCEPTED;
	rc = dtv_hevc_submit_commit(&S, hs->s, slot, copied, serial);
	CHECK(s->users == 0u);
	if (rc == DTV_HEVC_OK) {
		/* What the hardware will be told, from the program's own words. */
		struct hjob *job = &hs->job[slot];

		job->frame = j->frame;
		job->ref_count = j->ref_count;
		job->config2 = j->has_collocated ? j->config2 : j->config2 & ~(1u << 19);
		job->has_collocated = j->has_collocated != 0u;
		job->collocated = j->has_collocated ? j->ref_frame[j->collocated] : 0u;
		job->segments = j->segments;
		for (uint32_t i = 0u; i < MH_MAX_REFS; ++i) {
			job->ref[i] = i < j->ref_count ? j->ref_frame[i]
				      : j->ref_count   ? j->ref_frame[j->ref_count - 1u]
						       : j->frame;
		}
	}
out:
	free(input);
	return rc;
}

/*
 * One turn of the worker, as DtvHevc::worker does it: a job taken under the lock, run without
 * it, given back under it.  False when there was nothing to run (a job that needs no hardware
 * is finished inside the taking).
 */
static bool hrun_one(void)
{
	struct dtv_hevc_entry job = {NULL, 0u};
	struct dtv_hevc_session *s = NULL;
	struct dtv_hevc_took t = {0};
	struct hsession *hs = NULL;
	enum dtv_hevc_ran ran;

	if (!dtv_hevc_worker_take(&S, &job)) {
		return false;
	}
	s = job.s;
	hs = session_of(s);
	if (hs == NULL) {
		fail("a job of a session the harness does not know");
		return false;
	}
	CHECK(S.running);
	CHECK(s->users == 1u);
	B.job = hs->job[job.slot];
	B.job_session = hs;
	B.job_set = true;
	B.ncache = 0u;
	dtv_hevc_worker_prepare(&S, &job);
	ran = dtv_hevc_engine_run(&E, &s->space, s->stream[job.slot].one, s->stream[job.slot].two,
				  s->stream[job.slot].commands, &t);
	dtv_hevc_worker_complete(&S, &job, ran);
	B.job_set = false;
	dtv_hevc_worker_give(&S, &job, ran, &t);
	CHECK(!S.running);
	CHECK(s->users == 0u);
	CHECK(!s->stream[job.slot].busy);
	last_ran = ran;
	last_took = t;
	return true;
}

/* CLOSE as the shell does it (DtvHevc::closeSession): the steps of the core, in its order. */
static void hclose(struct hsession *hs)
{
	dtv_hevc_close_begin(&S, hs->s);
	dtv_hevc_close_detach(&S, hs->s);
	dtv_hevc_close_finish(&S, hs->s);
	dtv_hevc_close_done(&S);
	hs->open = false;
}

static void hclose_owner(uint32_t owner)
{
	for (;;) {
		struct dtv_hevc_session *s =
		    dtv_hevc_find_owner(&S, (void *)(uintptr_t)(owner + 1u));
		struct hsession *hs = session_of(s);

		if (s == NULL) {
			return;
		}
		hclose(hs);
	}
}

static int hresult(struct hsession *hs, uint64_t serial, uint64_t *state, uint64_t *us)
{
	return dtv_hevc_wait_lookup(&S, hs->s->owner, hs->id, serial, state, us);
}

/*
 * Every leaf of a session's address space, through the tables the decoder uses: the buffers'
 * leaves translate, with their permission, to the physical leaf of the right buffer; the guards
 * between them do not translate.  Run while the tables in use are the session's.
 */
static void check_tables(struct hsession *hs)
{
	const struct hfe_sizes *z = &hs->z;
	const struct dtv_hevc_session *s = hs->s;
	uint64_t mapped = 0u, guards = 0u;

	CHECK(B.active == hs);
	for (uint64_t iova = MH_BITSTREAM_BASE; iova < hs->x.end; iova += LEAF) {
		const struct hbuf *object = NULL;
		uint64_t offset = 0u;
		bool write = false;

		for (uint32_t i = 0u; i < s->streams && object == NULL; ++i) {
			const uint64_t bytes = up(s->stream[i].bytes, LEAF);

			if (iova >= hs->x.source[i] && iova < hs->x.source[i] + bytes) {
				object = hs->stream[i];
				offset = iova - hs->x.source[i];
			} else if (iova >= hs->x.source[i] + bytes &&
				   iova < hs->x.source[i] + bytes + HOST_PAGE) {
				object = hs->commands;
				offset = (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS +
					 (iova - hs->x.source[i] - bytes);
			}
		}
		if (object == NULL && iova >= hs->x.fifo[0] &&
		    iova < hs->x.fifo[0] + (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS) {
			object = hs->commands;
			offset = iova - hs->x.fifo[0];
		}
		if (object == NULL &&
		    iova >= hs->x.fifo[0] + (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS &&
		    iova < hs->x.fifo[0] + (uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS +
			       HOST_PAGE) {
			object = hs->commands; /* the 16 KiB of zeros after the commands */
			offset = iova - hs->x.fifo[0];
		}
		if (object == NULL && iova >= hs->x.prediction &&
		    iova < hs->x.prediction + up(z->prediction, LEAF)) {
			object = hs->prediction;
			offset = iova - hs->x.prediction;
			write = true;
		}
		if (object == NULL && iova >= hs->x.coefficients &&
		    iova < hs->x.coefficients + up(z->coefficients, LEAF)) {
			object = hs->coefficients;
			offset = iova - hs->x.coefficients;
			write = true;
		}
		for (uint32_t i = 0u; i < s->frames && object == NULL; ++i) {
			if (iova >= hs->x.frame[i].luma &&
			    iova < hs->x.frame[i].luma + up(z->output, LEAF)) {
				object = hs->frame[i];
				offset = iova - hs->x.frame[i].luma;
				write = true;
			} else if (iova >= hs->x.frame[i].motion &&
				   iova < hs->x.frame[i].motion + up(z->motion, LEAF)) {
				object = hs->motion;
				offset = (uint64_t)i * up(z->motion, HOST_PAGE) +
					 (iova - hs->x.frame[i].motion);
				write = true;
			}
		}
		if (object != NULL) {
			const struct translation t = walk(iova);

			mapped++;
			CHECK(t.ok);
			CHECK(t.write == write);
			if (t.ok) {
				CHECK(t.leaf * LEAF ==
				      (phys_of(object, offset) & ~(uint64_t)(LEAF - 1u)));
				CHECK(leaves[t.leaf].owner == object->id);
			}
		} else {
			guards++;
			CHECK(!walk(iova).ok);
		}
	}
	CHECK(mapped != 0u);
	CHECK(guards >= (uint64_t)(s->frames * 2u + s->streams * 2u + 4u));
	CHECK(walk(0u).ok == false);
	CHECK(walk(hs->x.end).ok == false);
	CHECK(walk(hs->x.end + GUARD).ok == false);
}

/* A client frees a buffer: the handle dies; the memory when the last holder is gone. */
static void hfree(struct hbuf *b)
{
	b->given_up = true;
	if (!b->held && !b->abandoned) {
		hbuf_release(b);
	}
}

/* ---- Helpers of the scenarios -------------------------------------------------------------- */

/* A session the usual way: the engine started by its OPEN, six frames of 256 KiB and two
 * bitstreams of 128 KiB, whole pages. */
static struct hsession *open_session(uint32_t owner, uint32_t width, uint32_t height,
				     uint32_t depth, uint32_t mode)
{
	struct hbuf *frames[MH_MAX_FRAMES] = {0};
	struct hbuf *streams[MH_MAX_BITSTREAMS] = {0};
	struct hsession *hs = NULL;

	for (uint32_t i = 0u; i < 6u; ++i) {
		frames[i] = hbuf_new(256u << 10, mode);
	}
	for (uint32_t i = 0u; i < 2u; ++i) {
		streams[i] = hbuf_new(128u << 10, mode);
	}
	const int rc = hopen(&hs, owner, width, height, depth, 6u, 2u, frames, streams, mode);

	if (open_may_fail) {
		open_may_fail = false;
		return rc == DTV_HEVC_OK ? hs : NULL; /* the test looks at what was refused */
	}
	if (rc != DTV_HEVC_OK && getenv("DTV_HEVC_HOST_DEBUG") != NULL) {
		printf("  (slot %u of %u taken, sessions live %u)\n", dtv_hevc_open_slot(&S),
		       DTV_HEVC_MAX_SESSIONS, live_sessions);
		printf("open of owner %u: rc %d, life %u, refusal %u: %s", owner, rc,
		       dtv_hevc_life(&E), last_refusal, B.nlog != 0u ? B.log[0] : "(no line)\n");
		for (uint32_t i = 0u; i < B.ntrace && i < 40u; ++i) {
			printf("  %c %u 0x%x 0x%x\n", B.trace[i].op, B.trace[i].window,
			       B.trace[i].off, B.trace[i].value);
		}
	}
	CHECK(rc == DTV_HEVC_OK);
	if (hs != NULL) {
		CHECK(hs->frame[0]->held && hs->stream[0]->held);
	}
	return hs;
}

static void run_all(void)
{
	while (hrun_one()) {
	}
}

/* SUBMIT of one of the vectors, its bitstream filled by the program first. */
static int submit_vector(struct hsession *hs, uint32_t slot, uint32_t index, uint32_t frame,
			 uint32_t ref_count, const uint8_t *ref, uint64_t *serial)
{
	struct mh_job j;

	job_from_vector(&j, hs->id, slot, &kHevcVectors[index], frame, ref_count, ref);
	cpu_writes(hs->stream[slot], 0u, LEAF);
	return hsubmit(hs, slot, &j, kHevcVectors[index].fifo, serial);
}

static bool expect_trace(uint32_t from, const struct access *k, uint32_t n)
{
	bool ok = B.ntrace - from == n;

	if (!ok) {
		fail("a trace of %u accesses from %u, expected %u", B.ntrace - from, from, n);
		for (uint32_t i = from; i < B.ntrace && i - from < n; ++i) {
			const struct access *got = &B.trace[i];

			if (got->op != k[i - from].op || got->window != k[i - from].window ||
			    got->off != k[i - from].off ||
			    (k[i - from].value != ANY && got->value != k[i - from].value)) {
				printf("  first difference at %u: got %c %u 0x%x 0x%x, expected %c "
				       "%u 0x%x 0x%x\n",
				       i, got->op, got->window, got->off, got->value,
				       k[i - from].op, k[i - from].window, k[i - from].off,
				       k[i - from].value);
				break;
			}
		}
		if (getenv("DTV_HEVC_HOST_TRACE") != NULL) {
			for (uint32_t i = from; i < B.ntrace; ++i) {
				printf("    %3u: %c %u 0x%-6x 0x%x\n", i, B.trace[i].op,
				       B.trace[i].window, B.trace[i].off, B.trace[i].value);
			}
		}
	}
	checks++;
	for (uint32_t i = 0u; ok && i < n; ++i) {
		const struct access *got = &B.trace[from + i];

		if (got->op != k[i].op || got->window != k[i].window || got->off != k[i].off ||
		    (k[i].value != ANY && got->value != k[i].value)) {
			fail("trace %u: got %c %u 0x%x 0x%x, expected %c %u 0x%x 0x%x", from + i,
			     got->op, got->window, got->off, got->value, k[i].op, k[i].window,
			     k[i].off, k[i].value);
			ok = false;
		}
	}
	return ok;
}

#define WI DTV_HEVC_WIN_IOMMU
#define WD DTV_HEVC_WIN_DECODER
#define WQ DTV_HEVC_WIN_IRQ
#define RD(off, val) TR('r', WI, (off), (val))
#define WR(off, val) TR('w', WI, (off), (val))
#define FW(tag, bytes) TR('f', 0, (tag), (bytes))
#define BAR TR('y', 0, 0, 0)
#define BIND TR('b', 0, 0, 0)
#define P8                                                                                         \
	RD(R_DEBUG, ANY), RD(R_MISC, ANY), RD(R_SHOOT, ANY), RD(R_ROOT, ANY), RD(R_ILLEGAL, ANY),  \
	    RD(R_CAP, ANY), RD(R_START, ANY), RD(R_END, ANY)
#define P8_VALUES                                                                                  \
	RD(R_DEBUG, M_DEBUG_C0), RD(R_MISC, M_MISC_C0 & ~M_SINGLE), RD(R_SHOOT, 0),                \
	    RD(R_ROOT, rp), RD(R_ILLEGAL, M_SINGLE | fp), RD(R_CAP, M_CAP), RD(R_START, 0),        \
	    RD(R_END, 0)

/* What a start writes and reads, in Pectin's order. */
static uint32_t k_start_trace(struct access *k, uint32_t rp, uint32_t fp)
{
	uint32_t n = 0u;
	const struct access head[] = {
	    FW(T_BOARD_REVISION, 4),
	    FW(T_GET_TEMPERATURE, 8),
	    FW(T_GET_THROTTLED, 4),
	    FW(T_GET_CLOCK_STATE, 8),
	    FW(T_GET_MAX_CLOCK_RATE, 8),
	    FW(T_GET_CLOCK_RATE, 8),
	    FW(T_SET_CLOCK_RATE, 12),
	    FW(T_SET_CLOCK_STATE, 8),
	    FW(T_GET_CLOCK_STATE, 8),
	    FW(T_GET_CLOCK_RATE, 8),
	    RD(R_DEBUG, M_DEBUG_C0),
	    RD(R_MISC, M_MISC_C0),
	    RD(R_CONTROL, 0),
	    RD(R_SHOOT, 0),
	    RD(R_ROOT, 0),
	    RD(R_ILLEGAL, 0),
	    RD(R_START, 0),
	    RD(R_CAP, 0xfff),
	    RD(R_END, 0xfff),
	    RD(R_SHARED, M_C0_DISABLED),
	    TR('r', WD, D_VERSION, 0x202),
	    BAR,
	    TR('r', WQ, 0, M_STARTUP),
	    TR('r', WQ, 0, M_STARTUP),
	    TR('w', WQ, 0, 0),
	    TR('r', WQ, 0, 0),
	    TR('r', WQ, 0, 0),
	    TR('w', WQ, 0, M_ENABLED_HEVC),
	    TR('r', WQ, 0, M_ENABLED_HEVC),
	    TR('w', WQ, 0, 0),
	    TR('r', WQ, 0, 0),
	    BIND,
	    WR(R_MISC, M_MISC_C0 & ~M_SINGLE),
	    WR(R_CAP, M_CAP),
	    WR(R_ROOT, rp),
	    WR(R_START, 0),
	    WR(R_END, 0),
	    WR(R_ILLEGAL, M_SINGLE | fp),
	    BAR,
	    P8_VALUES,
	    RD(R_CONTROL, 0),
	    RD(R_SHARED, M_C0_DISABLED),
	    RD(R_CONTROL4, 0),
	    RD(R_CONTROL5, 0),
	    WR(R_SHARED, 3),
	    BAR,
	    RD(R_SHARED, M_C0_ENABLED | 2u | M_SHARED_BUSY),
	    RD(R_SHARED, M_C0_ENABLED),
	    P8_VALUES,
	    RD(R_CONTROL4, 0),
	    RD(R_CONTROL5, 0),
	    WR(R_CONTROL, M_OPERATING | M_CLEAR_TLB),
	    BAR,
	    RD(R_CONTROL, M_OPERATING | M_CLEAR_TLB | M_CLEARING),
	    RD(R_CONTROL, M_OPERATING),
	    RD(R_CONTROL, M_OPERATING),
	    RD(R_SHARED, M_C0_ENABLED),
	};
	const struct access tail[] = {P8_VALUES};

	for (uint32_t i = 0u; i < sizeof head / sizeof head[0]; ++i) {
		k[n++] = head[i];
	}
	for (uint32_t i = 0u; i < sizeof tail / sizeof tail[0]; ++i) {
		k[n++] = tail[i];
	}
	return n;
}

/* The start's trace, compared word for word. */
static void check_start_trace(uint32_t from)
{
	struct access k[128];
	const uint32_t n = k_start_trace(k, (uint32_t)(phys_of(root_buf, 0u) / LEAF),
					 (uint32_t)(phys_of(fault_buf, 0u) / LEAF));

	(void)expect_trace(from, k, n);
}

/* ---- The scenarios ------------------------------------------------------------------------- */

static void test_query_before_any_open(void)
{
	struct mh_caps caps;

	board_reset();
	memset(&caps, 0xaa, sizeof caps);
	dtv_hevc_query(&S, &caps);
	CHECK(caps.version == MH_VERSION);
	CHECK(caps.available == 1u); /* the board is read once, and it is the one */
	CHECK(caps.max_width == 4096u && caps.max_height == 4096u && caps.max_luma == 8912896u);
	CHECK(caps.max_depth == 10u && caps.max_sessions == 4u && caps.reserved == 0u);
	CHECK(B.fw_calls == 1u && B.ntrace == 1u && B.trace[0].op == 'f' &&
	      B.trace[0].off == T_BOARD_REVISION);
	dtv_hevc_query(&S, &caps);
	CHECK(B.fw_calls == 1u); /* kept */
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_COLD);
	CHECK(dtv_hevc_reason(&E) == DTV_HEVC_WHY_NONE);
	/* Another board, or a firmware that does not answer: 0, and never a start. */
	E.board_known = false;
	B.board_rev = PI4_REVISION;
	dtv_hevc_query(&S, &caps);
	CHECK(caps.available == 0u);
	E.board_known = false;
	B.board_rc = EIO;
	dtv_hevc_query(&S, &caps);
	CHECK(caps.available == 0u && B.fw_calls == 3u);
	CHECK(B.ntrace == 3u); /* nothing but the firmware was asked */
}

static void test_start_exact_order(void)
{
	struct hsession *a = NULL, *b = NULL;

	board_reset();
	a = open_session(1u, 128u, 64u, 8u, 0u);
	CHECK(a != NULL);
	if (a == NULL) {
		return;
	}
	check_start_trace(0u);
	CHECK(B.nlog == 1u);
	CHECK(strstr(B.log[0], "started") != NULL && strstr(B.log[0], "0x202") != NULL);
	CHECK(strstr(B.log[0], "910000000") != NULL);
	CHECK(B.cache[0].publish); /* the engine's two pages, published once each */
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
	CHECK(E.version == 0x202u && E.clock_hz == 910000000u);
	CHECK(B.clock_state == 1u && B.clock_rate == 910000000u); /* on, at the maximum it gave */
	CHECK(B.set_rate_asks == 910000000u);
	CHECK(B.clock_rate <= B.clock_max);
	CHECK(B.bind_calls == 1u && B.gic_registered && B.gic_unmasked);
	CHECK(B.handler_calls == 0u && B.storms == 0u);
	CHECK(B.flushes == 1u);
	CHECK(B.irq_mask == 0u && !B.latch0 && !B.latch4); /* left masked, nothing latched */
	CHECK(E.current == NULL);
	/* The root table is empty: nothing is reachable. */
	for (uint32_t i = 0u; i < DTV_HEVC_TABLE_COUNT; ++i) {
		CHECK(root_buf->view.cpu[i] == 0u);
	}
	CHECK(!walk(a->x.fifo[0]).ok && !walk(a->x.frame[0].luma).ok);
	CHECK(B.refusals == 0u);

	/* A second OPEN starts nothing again: not one access more. */
	const uint32_t trace = B.ntrace;

	b = open_session(2u, 128u, 64u, 8u, 0u);
	CHECK(b != NULL && B.ntrace == trace && B.nlog == 1u);
	CHECK(a->id != b->id);
	CHECK(a->slot != b->slot);
	CHECK(dtv_hevc_find(&S, a->s->owner, a->id) == a->s);
	CHECK(dtv_hevc_find(&S, b->s->owner, a->id) == NULL); /* another client's session */
	CHECK(dtv_hevc_find(&S, a->s->owner, b->id) == NULL);
	CHECK(dtv_hevc_start(&E, &(enum dtv_hevc_refusal){DTV_HEVC_REFUSAL_CLOCK}) ==
	      DTV_HEVC_STARTED);
	CHECK(B.ntrace == trace);
}

static void set_knob(uint32_t i)
{
	switch (i) {
	case 0u:
		B.debug = M_DEBUG_C0 ^ 1u;
		break;
	case 1u:
		B.misc0 = 0u;
		break;
	case 2u:
		B.control0 = 1u;
		break;
	case 3u:
		B.shoot0 = 1u;
		break;
	case 4u:
		B.root0 = 7u;
		break;
	case 5u:
		B.illegal0 = 7u;
		break;
	case 6u:
		B.start0 = 7u;
		break;
	case 7u:
		B.cap0 = 0u;
		break;
	case 8u:
		B.end0 = 0u;
		break;
	case 9u:
		B.shared0 = 0u;
		break;
	case 10u:
		B.version = 0x203u;
		break;
	case 11u:
		B.irq_startup = 0x444445u;
		break;
	case 12u:
		B.irq_write_stuck = true;
		break;
	case 13u:
		B.irq_extra = 0x100u;
		break;
	case 14u:
		B.bind_fails = true;
		break;
	case 15u:
		B.drop_write = R_MISC;
		break;
	case 16u:
		B.drop_write = R_ILLEGAL;
		break;
	case 17u:
		B.drop_write = R_ROOT;
		break;
	case 18u:
		B.shared_never_ends = true;
		break;
	case 19u:
		B.shared_fault = 1u << 8;
		break;
	case 20u:
		B.flush_never_ends = true;
		break;
	case 21u:
		B.flush_fault = 1u << 8;
		break;
	case 22u:
		B.control4 = 1u;
		break;
	case 23u:
		B.control5 = 1u;
		break;
	case 24u:
		B.control4_late = true;
		break;
	case 25u:
		B.root_drifts = true;
		break;
	case 26u:
		B.control_late = true;
		break;
	case 27u:
		B.shared_late = true;
		break;
	case 28u + 0u:
		B.drift_off = R_CAP;
		break;
	case 29u:
		B.drift_off = R_END;
		break;
	case 30u:
		B.drift_off = R_SHOOT;
		break;
	case 31u:
		B.drift_off = R_START;
		break;
	case 32u:
		B.drift_off = R_DEBUG;
		break;
	case 33u:
		B.drift_off = R_MISC;
		break;
	case 34u:
		B.irq_mask_stuck = true;
		break;
	default:
		fail("no knob %u", i);
		break;
	}
}

static const struct {
	const char *name;
	enum dtv_hevc_why why;
} k_wrong[] = {
    {"debug", DTV_HEVC_WHY_NOT_C0},
    {"misc", DTV_HEVC_WHY_NOT_C0},
    {"control", DTV_HEVC_WHY_NOT_C0},
    {"shoot", DTV_HEVC_WHY_NOT_C0},
    {"root", DTV_HEVC_WHY_DIRTY},
    {"illegal", DTV_HEVC_WHY_DIRTY},
    {"start", DTV_HEVC_WHY_DIRTY},
    {"cap", DTV_HEVC_WHY_RESET_WORD},
    {"end", DTV_HEVC_WHY_RESET_WORD},
    {"shared", DTV_HEVC_WHY_RESET_WORD},
    {"version", DTV_HEVC_WHY_VERSION},
    {"irq startup", DTV_HEVC_WHY_IRQ_BLOCK},
    {"irq write", DTV_HEVC_WHY_IRQ_BLOCK},
    {"irq extra", DTV_HEVC_WHY_IRQ_BLOCK},
    {"bind", DTV_HEVC_WHY_IRQ_BIND},
    {"misc write", DTV_HEVC_WHY_PROGRAMMED},
    {"illegal write", DTV_HEVC_WHY_PROGRAMMED},
    {"root write", DTV_HEVC_WHY_PROGRAMMED},
    {"shared flush", DTV_HEVC_WHY_SHARED_FLUSH},
    {"shared fault", DTV_HEVC_WHY_SHARED_FLUSH},
    {"iommu flush", DTV_HEVC_WHY_IOMMU_FLUSH},
    {"iommu fault", DTV_HEVC_WHY_IOMMU_FLUSH},
    {"iommu4", DTV_HEVC_WHY_PEACE},
    {"iommu5", DTV_HEVC_WHY_PEACE},
    {"iommu4 late", DTV_HEVC_WHY_PEACE},
    {"root drift", DTV_HEVC_WHY_PROGRAMMED},
    {"control late", DTV_HEVC_WHY_TRANSLATING},
    {"shared late", DTV_HEVC_WHY_TRANSLATING},
    {"cap drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"end drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"shoot drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"start drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"debug drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"misc drifts", DTV_HEVC_WHY_PROGRAMMED},
    {"the sources' enable does not take", DTV_HEVC_WHY_IRQ_BLOCK},
};

/* After a death: the two reads of the fault registers, the line, and nothing ever again. */
static void check_dead(enum dtv_hevc_why why)
{
	struct hfe_write one[HFE_PHASE1_WRITES] = {{0}};
	struct hfe_write two[HFE_PHASE2_WRITES] = {{0}};
	struct dtv_hevc_space space = {0};
	struct dtv_hevc_took t = {0};
	const uint32_t trace = B.ntrace;

	if (dtv_hevc_reason(&E) != why || dtv_hevc_life(&E) != DTV_HEVC_DEAD) {
		fail("dead with reason %u (%s), wanted %u (%s); %u log lines; life %u; %u handler "
		     "calls, %u phases",
		     dtv_hevc_reason(&E), dtv_hevc_reason_name(dtv_hevc_reason(&E)), why,
		     dtv_hevc_reason_name(why), B.nlog, dtv_hevc_life(&E), B.handler_calls,
		     B.phases);
		for (uint32_t i = B.ntrace > 14u ? B.ntrace - 14u : 0u; i < B.ntrace; ++i) {
			printf("    %3u: %c %u 0x%-6x 0x%x\n", i, B.trace[i].op, B.trace[i].window,
			       B.trace[i].off, B.trace[i].value);
		}
	}
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_DEAD);
	CHECK(dtv_hevc_reason(&E) == why);
	CHECK(B.dead);
	CHECK(B.nlog >= 1u);
	CHECK(strstr(B.log[B.nlog - 1u], dtv_hevc_reason_name(why)) !=
	      NULL); /* the last line said it */
	CHECK(strstr(B.log[B.nlog - 1u], "stopped until the reboot") != NULL);
	for (uint32_t i = 0u; i + 1u < B.nlog; ++i) {
		CHECK(strstr(B.log[i], "stopped until the reboot") == NULL); /* once */
	}
	CHECK(B.ntrace >= 2u);
	if (!same(&B.trace[B.ntrace - 2u], 'r', WI, R_CONTROL, ANY) &&
	    getenv("DTV_HEVC_HOST_DEBUG") != NULL) {
		for (uint32_t i = B.ntrace > 5u ? B.ntrace - 5u : 0u; i < B.ntrace; ++i) {
			printf("  dead: %c %u 0x%x 0x%x\n", B.trace[i].op, B.trace[i].window,
			       B.trace[i].off, B.trace[i].value);
		}
	}
	CHECK(
	    same(&B.trace[B.ntrace - 2u], 'r', WI, R_CONTROL, ANY)); /* the fault registers, once */
	CHECK(same(&B.trace[B.ntrace - 1u], 'r', WI, R_VIOLATION, ANY));
	CHECK(B.dead_accesses == 0u);
	CHECK(B.refusals == 0u); /* the core never had to refuse an access of its own */
	CHECK(dtv_hevc_start(&E, &(enum dtv_hevc_refusal){DTV_HEVC_REFUSAL_CLOCK}) ==
	      DTV_HEVC_START_DEAD);
	CHECK(dtv_hevc_engine_run(&E, &space, one, two, 0u, &t) == DTV_HEVC_RAN_DEAD);
	space.reachable = true;
	CHECK(dtv_hevc_isolate(&E, &space) == false);
	CHECK(space.reachable); /* and it stays: the memory is never given back */
	CHECK(dtv_hevc_interrupt(&E) == false);
	struct mh_caps caps;
	dtv_hevc_query(&S, &caps);
	CHECK(caps.available == 0u);
	CHECK(B.ntrace == trace);
	CHECK(B.dead_accesses == 0u);
	CHECK(B.bind_calls <= 1u);
}

/* Every check of the start wrong in turn: dead, with the reason, and no register touched. */
static void test_start_checks_wrong_in_turn(void)
{
	struct hsession *hs = NULL;
	struct hbuf *frames[MH_MAX_FRAMES] = {0};
	struct hbuf *streams[MH_MAX_BITSTREAMS] = {0};

	for (uint32_t k = 0u; k < sizeof k_wrong / sizeof k_wrong[0]; ++k) {
		board_reset();
		set_knob(k);
		for (uint32_t i = 0u; i < 6u; ++i) {
			frames[i] = hbuf_new(256u << 10, false);
		}
		for (uint32_t i = 0u; i < 2u; ++i) {
			streams[i] = hbuf_new(128u << 10, false);
		}
		const int rc = hopen(&hs, 1u, 128u, 64u, 8u, 6u, 2u, frames, streams, 0u);

		if ((rc != DTV_HEVC_EOFFLINE || hs != NULL ||
		     dtv_hevc_reason(&E) != k_wrong[k].why) &&
		    getenv("DTV_HEVC_HOST_DEBUG") != NULL) {
			printf("knob %u (%s): rc %d, life %u, reason %u (%s), log %u\n", k,
			       k_wrong[k].name, rc, dtv_hevc_life(&E), dtv_hevc_reason(&E),
			       dtv_hevc_reason_name(dtv_hevc_reason(&E)), B.nlog);
			for (uint32_t i = B.ntrace > 6u ? B.ntrace - 6u : 0u; i < B.ntrace; ++i) {
				printf("  %c %u 0x%x 0x%x\n", B.trace[i].op, B.trace[i].window,
				       B.trace[i].off, B.trace[i].value);
			}
		}
		CHECK(rc == DTV_HEVC_EOFFLINE);
		CHECK(hs == NULL);
		check_dead(k_wrong[k].why);
		/* The OPEN failed as on a board whose decoder is gone: everything given back but
		 * the client's buffers and the engine's pages. */
		CHECK(live_sessions == 0u && freed_sessions == 1u);
		CHECK(live_buffers == 10u);
		for (uint32_t i = 0u; i < 6u; ++i) {
			CHECK(frames[i] != NULL && !frames[i]->held && frames[i]->alive);
		}
		CHECK(S.opened == 0u);
	}
}

/* A clock that does not answer "on", at its maximum: a refusal, nothing touched, and the next
 * OPEN asks again. */
static void test_clock_refuses(void)
{
	static const struct {
		const char *name;
		uint32_t tag;
		bool stuck;
		uint32_t max, rate, answer;
	} k_clock[] = {
	    {"GET_CLOCK_STATE", T_GET_CLOCK_STATE, false, 910000000u, 500000000u, 0u},
	    {"GET_MAX_CLOCK_RATE", T_GET_MAX_CLOCK_RATE, false, 910000000u, 500000000u, 0u},
	    {"GET_CLOCK_RATE", T_GET_CLOCK_RATE, false, 910000000u, 500000000u, 0u},
	    {"SET_CLOCK_RATE", T_SET_CLOCK_RATE, false, 910000000u, 500000000u, 0u},
	    {"SET_CLOCK_STATE", T_SET_CLOCK_STATE, false, 910000000u, 500000000u, 0u},
	    {"state stuck off", 0u, true, 910000000u, 500000000u, 0u},
	    {"no maximum", 0u, false, 0u, 500000000u, 0u},
	    {"above the maximum", 0u, false, 910000000u, 910000001u, 0u},
	    {"another rate back", 0u, false, 910000000u, 500000000u, 500000000u},
	};

	for (uint32_t k = 0u; k < sizeof k_clock / sizeof k_clock[0]; ++k) {
		board_reset();
		B.clock_refuse_tag = k_clock[k].tag;
		B.clock_state_stuck = k_clock[k].stuck;
		B.clock_max = k_clock[k].max;
		B.clock_rate = k_clock[k].rate;
		B.clock_rate_answer = k_clock[k].answer;
		open_may_fail = true;
		struct hsession *hs = open_session(1u, 128u, 64u, 8u, 0u);

		CHECK(hs == NULL);
		CHECK(last_refusal == DTV_HEVC_REFUSAL_CLOCK);
		CHECK(dtv_hevc_life(&E) == DTV_HEVC_COLD);
		CHECK(dtv_hevc_reason(&E) == DTV_HEVC_WHY_NONE);
		CHECK(B.ntrace > 0u);
		CHECK(count_op('r', 0u) == 0u && count_op('w', 0u) == 0u &&
		      count_op('b', 0u) == 0u);
		CHECK(count_op('f', 0u) >= 4u); /* the board, the heat, and the clock asked */
		CHECK(B.nlog == 0u && !B.dead);
		CHECK(live_sessions == 0u && freed_sessions == 1u);
		CHECK(live_buffers == 10u);
		CHECK(dtv_hevc_usable(&E));

		/* The firmware answers again: the same board starts, and the clock is asked again.
		 */
		const uint32_t asked = count_op('f', 0u);

		B.clock_refuse_tag = 0u;
		B.clock_state_stuck = false;
		B.clock_max = 910000000u;
		B.clock_rate = 500000000u;
		B.clock_rate_answer = 0u;
		hs = open_session(1u, 128u, 64u, 8u, 0u);
		CHECK(hs != NULL);
		CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
		CHECK(count_op('f', 0u) - asked >= 5u);
		CHECK(count_op('r', 0u) > 0u);
		(void)asked;
	}
}

/* A job's trace, word for word: the health if it was asked, the quiet state, the session's
 * tables selected if they were not in use, and the two phases with their interrupts. */
static void check_job_trace(struct hsession *hs, uint32_t slot, uint32_t from, bool health,
			    bool select)
{
	const uint32_t rp = (uint32_t)(phys_of(root_buf, 0u) / LEAF);
	const uint32_t fp = (uint32_t)(phys_of(fault_buf, 0u) / LEAF);
	const struct dtv_hevc_stream *b = &hs->s->stream[slot];
	const uint32_t count = b->commands;
	struct access k[512];
	uint32_t n = 0u;

#define PUT(...)                                                                                   \
	do {                                                                                       \
		const struct access list[] = {__VA_ARGS__};                                        \
		for (uint32_t q = 0u; q < sizeof list / sizeof list[0]; ++q) {                     \
			if (n < 512u) {                                                            \
				k[n] = list[q];                                                    \
			}                                                                          \
			n++;                                                                       \
		}                                                                                  \
	} while (0)

	if (health) {
		PUT(FW(T_GET_TEMPERATURE, 8), FW(T_GET_THROTTLED, 4));
	}
	PUT(RD(R_CONTROL4, 0), RD(R_CONTROL5, 0), RD(R_CONTROL, M_OPERATING),
	    RD(R_SHARED, M_C0_ENABLED), P8_VALUES);
	if (select) {
		PUT(BAR, RD(R_CONTROL4, 0), RD(R_CONTROL5, 0), WR(R_SHARED, 3), BAR,
		    RD(R_SHARED, M_C0_ENABLED | 2u | M_SHARED_BUSY), RD(R_SHARED, M_C0_ENABLED),
		    P8_VALUES, RD(R_CONTROL4, 0), RD(R_CONTROL5, 0),
		    WR(R_CONTROL, M_OPERATING | M_CLEAR_TLB), BAR,
		    RD(R_CONTROL, M_OPERATING | M_CLEAR_TLB | M_CLEARING),
		    RD(R_CONTROL, M_OPERATING), RD(R_CONTROL, M_OPERATING),
		    RD(R_SHARED, M_C0_ENABLED), P8_VALUES);
	}
	PUT(TR('r', WD, D_VERSION, 0x202), BAR, TR('r', WQ, 0, 0));
	for (uint32_t i = 0u; i < HFE_PHASE1_WRITES - 1u; ++i) {
		PUT(BAR, TR('w', WD, b->one[i].reg, b->one[i].value), BAR);
	}
	PUT(TR('r', WQ, 0, 0), TR('w', WQ, 0, M_ENABLED_HEVC), TR('r', WQ, 0, M_ENABLED_HEVC), BAR,
	    TR('w', WD, b->one[HFE_PHASE1_WRITES - 1u].reg, b->one[HFE_PHASE1_WRITES - 1u].value),
	    BAR);
	PUT(TR('r', WQ, 0, 0x45), TR('w', WQ, 0, 0x01), TR('r', WQ, 0, 0),
	    TR('r', WD, D_CONSUMED, count), BAR, TR('r', WD, D_COUNT, count), BAR,
	    TR('r', WD, D_STATUS, 0x1234), BAR);
	PUT(RD(R_CONTROL4, 0), RD(R_CONTROL5, 0), RD(R_CONTROL, M_OPERATING),
	    RD(R_SHARED, M_C0_ENABLED), P8_VALUES, TR('r', WQ, 0, 0));
	for (uint32_t i = 0u; i < HFE_PHASE2_WRITES - 1u; ++i) {
		PUT(BAR, TR('w', WD, b->two[i].reg, b->two[i].value), BAR);
	}
	PUT(TR('r', WQ, 0, 0), TR('w', WQ, 0, M_ENABLED_HEVC), TR('r', WQ, 0, M_ENABLED_HEVC), BAR,
	    TR('w', WD, b->two[HFE_PHASE2_WRITES - 1u].reg, b->two[HFE_PHASE2_WRITES - 1u].value),
	    BAR);
	PUT(TR('r', WQ, 0, 0x54), TR('w', WQ, 0, 0x10), TR('r', WQ, 0, 0));
	PUT(RD(R_CONTROL4, 0), RD(R_CONTROL5, 0), RD(R_CONTROL, M_OPERATING),
	    RD(R_SHARED, M_C0_ENABLED), P8_VALUES);
#undef PUT
	CHECK(n <= 512u);
	(void)expect_trace(from, k, n);
}

/* The heat, the throttle word and the board refuse a START: nothing is touched, and it may be
 * asked again. */
static void test_health_refuses_the_start(void)
{
	static const uint8_t none[16] = {0};

	(void)none;
	for (uint32_t k = 0u; k < 6u; ++k) {
		board_reset();
		enum dtv_hevc_refusal want = DTV_HEVC_REFUSAL_HEALTH;

		if (k == 0u) {
			B.temp_millic = 80000u; /* at the limit */
		} else if (k == 1u) {
			B.temp_rc = EIO; /* not read */
		} else if (k == 2u) {
			B.throttled = 4u; /* throttled now */
		} else if (k == 3u) {
			B.throttled_rc = EIO;
		} else if (k == 4u) {
			B.board_rev = PI4_REVISION;
			want = DTV_HEVC_REFUSAL_BOARD;
		} else {
			B.temp_millic = 0u; /* zero is no reading */
		}
		open_may_fail = true;
		struct hsession *hs = open_session(1u, 128u, 64u, 8u, 0u);

		CHECK(hs == NULL);
		CHECK(last_refusal == want);
		CHECK(dtv_hevc_life(&E) == DTV_HEVC_COLD);
		CHECK(count_op('r', 0u) == 0u && count_op('w', 0u) == 0u &&
		      count_op('b', 0u) == 0u);
		CHECK(B.nlog == 0u && !B.dead);
		CHECK(B.clock_state == 0u); /* the clock was not even asked */
	}

	/* Just under the limit, and with a throttle word that is only history: the start goes. */
	board_reset();
	B.temp_millic = 79999u;
	B.throttled = 1u << 16u;
	struct hsession *hs = open_session(1u, 128u, 64u, 8u, 0u);

	CHECK(hs != NULL && dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
}

/* The engine's two pages must be whole host pages below 16 GiB: else no register is touched. */
static void test_tables_refused(void)
{
	for (uint32_t k = 0u; k < 2u; ++k) {
		board_reset();
		if (k == 1u) {
			root_buf = hbuf_new(HOST_PAGE, false); /* a good root page... */
			dtv_hevc_init(&E, &kOps, NULL, (uint32_t *)root_buf->view.cpu,
				      (uint32_t)(phys_of(root_buf, 0u) / LEAF), NULL, 0u);
		}
		engine_pages_unaligned =
		    k + 1u; /* ...and a fault page (the root one, the first time) at 4 KiB */
		open_may_fail = true;
		struct hsession *hs = open_session(1u, 128u, 64u, 8u, 0u);

		CHECK(hs == NULL);
		CHECK(last_refusal == DTV_HEVC_REFUSAL_TABLES);
		CHECK(dtv_hevc_life(&E) == DTV_HEVC_COLD);
		CHECK(count_op('r', 0u) == 0u && count_op('w', 0u) == 0u);
		CHECK(phys_of(k == 0u ? root_buf : fault_buf, 0u) % HOST_PAGE != 0u);
		CHECK(B.clock_state == 0u); /* the pages are looked at before the clock is asked */
	}
}

/* An intra picture and a predicted one with a collocated picture: every access of both phases
 * walked, the interrupt word for word, the frame's content, the cache ops. */
static void test_pictures(void)
{
	static const uint8_t none[16] = {0};
	static const uint8_t ref1[16] = {1};
	struct hsession *hs = NULL;
	uint64_t serial = 0u, state = 99u, us = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	const uint32_t first = B.ntrace;
	CHECK(B.nlog == 1u && B.ntrace > 0u);

	/* An intra picture into a frame a program mapped and wrote through its mapping. */
	hs->frame[1]->view.mapped = true;
	cpu_writes(hs->frame[1], 0u, LEAF);
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(serial == 1u && S.count == 1u && S.serial == 1u && S.queue[0].s == hs->s &&
	      S.queue[0].slot == 0u);
	CHECK(hs->s->frame[1].accepted == DTV_HEVC_WAITING &&
	      hs->s->frame[1].actual == DTV_HEVC_NONE);
	CHECK(hs->s->frame[1].writer == 1u && hs->s->frame[1].accepted_motion);
	CHECK(hs->s->result[0].serial == 1u && hs->s->result[0].state == MH_PENDING);
	CHECK(hresult(hs, 1u, &state, &us) == DTV_HEVC_OK && state == MH_PENDING && us == 0u);
	CHECK(B.ntrace == first); /* nothing ran: one worker, in order */
	/* The same bitstream has one job at a time. */
	CHECK(submit_vector(hs, 0u, 1u, 2u, 0u, none, &serial) == DTV_HEVC_EBUSY);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DONE);
	check_job_trace(hs, 0u, first, true, true);
	CHECK(hs->s->frame[1].actual == DTV_HEVC_GOOD && hs->s->frame[1].accepted == DTV_HEVC_GOOD);
	CHECK(hs->s->frame[1].actual_motion && hs->s->frame[1].accepted_motion);
	CHECK(last_took.entropy == PHASE1_US + 1u && last_took.rebuild == PHASE2_US + 1u);
	CHECK(last_took.total == PHASE1_US + PHASE2_US + 3u && last_took.status == 0x1234u);
	CHECK(S.done == 1u && S.errors == 0u && S.entropy_us == PHASE1_US + 1u &&
	      S.rebuild_us == PHASE2_US + 1u);
	CHECK(hresult(hs, 1u, &state, &us) == DTV_HEVC_OK && state == MH_DONE &&
	      us == last_took.total);
	CHECK(B.handler_calls == 2u && B.phases == 2u && B.faults == 0u && B.storms == 0u);
	CHECK(B.gic_unmasked && B.irq_mask == 0u && !B.latch0 && !B.latch4);
	CHECK(B.active == hs);
	CHECK(hs->frame[1]->view.cpu[0] ==
	      0xa5u); /* what the decoder wrote, after the invalidate */
	CHECK(!leaves[phys_of(hs->frame[1], 0u) / LEAF].ram_dirty);
	CHECK(!leaves[phys_of(hs->frame[1], 0u) / LEAF].cpu_dirty);
	/* The cache ops of the job, in order: the frame (mapped), the bitstream and the commands
	 * cleaned before; the fault page looked at after each phase; the frame invalidated after.
	 */
	if (B.ncache != 7u) {
		for (uint32_t i = 0u; i < B.ncache; ++i) {
			printf("  cache %u: %s %llu bytes at %p\n", i,
			       B.cache[i].publish ? "publish" : "acquire",
			       (unsigned long long)B.cache[i].bytes, B.cache[i].ptr);
		}
	}
	CHECK(B.ncache == 7u);
	CHECK(B.cache[3].publish && B.cache[3].ptr == (void *)root_buf->view.cpu &&
	      B.cache[3].bytes == HOST_PAGE);
	CHECK(!B.cache[4].publish && B.cache[4].ptr == (void *)fault_buf->view.cpu &&
	      B.cache[4].bytes == HOST_PAGE);
	CHECK(!B.cache[5].publish && B.cache[5].ptr == (void *)fault_buf->view.cpu &&
	      B.cache[5].bytes == HOST_PAGE);
	CHECK(B.cache[0].publish && B.cache[0].ptr == hs->frame[1]->view.cpu &&
	      B.cache[0].bytes == hs->frame[1]->bytes);
	CHECK(B.cache[1].publish && B.cache[1].ptr == hs->stream[0]->view.cpu &&
	      B.cache[1].bytes == 4096u);
	CHECK(B.cache[2].publish && B.cache[2].ptr == hs->s->commands->cpu &&
	      B.cache[2].bytes == kHevcVectors[1].count * 8u);
	CHECK(!B.cache[6].publish && B.cache[6].ptr == hs->frame[1]->view.cpu &&
	      B.cache[6].bytes == hs->frame[1]->bytes);
	check_tables(hs);
	CHECK(S.count == 0u);
	CHECK(!hrun_one()); /* nothing left: the worker would sleep */

	/* A predicted picture whose collocated picture is the first one, into a frame nobody
	 * mapped. */
	cpu_writes(hs->stream[1], 0u, LEAF);
	CHECK(submit_vector(hs, 1u, 3u, 3u, 1u, ref1, &serial) == DTV_HEVC_OK);
	CHECK(serial == 2u);
	CHECK(hs->s->stream[1].collocated == 1u && hs->s->stream[1].refs == 1u &&
	      hs->s->stream[1].ref[0] == 1u);
	CHECK(hs->s->stream[1].motion && hs->s->stream[1].used == 4096u &&
	      hs->s->stream[1].commands == 78u);
	const uint32_t second = B.ntrace;

	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DONE);
	check_job_trace(hs, 1u, second, false, false);
	CHECK(B.active == hs && B.phases == 4u && B.faults == 0u);
	CHECK(S.done == 2u);
	CHECK(hs->s->frame[3].actual == DTV_HEVC_GOOD && hs->s->frame[3].actual_motion);
	CHECK(hs->frame[3]->view.cpu[0] ==
	      0u); /* not mapped: nobody invalidated, the CPU sees nothing */
	CHECK(leaves[phys_of(hs->frame[3], 0u) / LEAF].ram_dirty);
	CHECK(
	    B.ncache ==
	    4u); /* no frame of the program's: the bitstream, the commands, the fault page twice */
	CHECK(hresult(hs, 2u, &state, &us) == DTV_HEVC_OK && state == MH_DONE);

	/* The 10 bit picture, in a 10 bit session. */
	struct hsession *ten = open_session(2u, 64u, 64u, 10u, 0u);

	CHECK(ten != NULL);
	if (ten != NULL) {
		const uint32_t at = B.ntrace;

		CHECK(submit_vector(ten, 0u, 4u, 0u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
		check_job_trace(ten, 0u, at, false, true);
		CHECK(B.active == ten);
		check_tables(ten);
	}
}

/* Two sessions in turn: the tables switch at each flush, and the one not in use cannot be
 * reached by the decoder. */
static void test_two_sessions_in_turn(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *a = NULL, *b = NULL;
	uint64_t serial = 0u, at = 0u;

	board_reset();
	a = open_session(1u, 128u, 64u, 8u, 0u);
	b = open_session(2u, 128u, 64u, 8u, 0u);
	if (a == NULL || b == NULL) {
		return;
	}
	CHECK(B.flushes == 1u);
	CHECK(submit_vector(a, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(submit_vector(b, 1u, 2u, 2u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	check_job_trace(a, 0u, (uint32_t)at, true, true);
	CHECK(B.active == a && a->s->space.reachable && !b->s->space.reachable);
	check_tables(a);
	at = B.ntrace;
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	check_job_trace(b, 1u, (uint32_t)at, false, true);
	CHECK(B.active == b && b->s->space.reachable && !a->s->space.reachable);
	check_tables(b);
	/* The plans are the same: at the first session's addresses, the second session's buffers.
	 */
	CHECK(walk(a->x.frame[0].luma).ok);
	CHECK(walk(a->x.frame[0].luma).leaf == phys_of(b->frame[0], 0u) / LEAF);
	CHECK(walk(a->x.frame[0].luma).leaf != phys_of(a->frame[0], 0u) / LEAF);
	CHECK(walk(a->x.fifo[0]).leaf == phys_of(b->commands, 0u) / LEAF);
	CHECK(walk(a->x.source[0]).leaf == phys_of(b->stream[0], 0u) / LEAF);
	/* Back to the first. */
	CHECK(submit_vector(a, 1u, 2u, 2u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	check_job_trace(a, 1u, (uint32_t)at, false, true);
	CHECK(B.active == a && !b->s->space.reachable);
	check_tables(a);
	CHECK(walk(b->x.frame[2].luma).leaf == phys_of(a->frame[2], 0u) / LEAF);
	CHECK(B.flushes == 4u); /* the start, and a flush for each of the three selections */

	/* The one not in use closes: no register is touched, and its memory is given back. */
	uint32_t trace = B.ntrace;

	hclose(b);
	CHECK(B.ntrace == trace);
	CHECK(b->s == NULL && freed_sessions == 1u && !b->tables->alive && !b->commands->alive);
	CHECK(!b->frame[0]->held &&
	      b->frame[0]->alive); /* the client's buffers are its own again */

	/* The one in use closes: its tables are flushed out of the decoder, which can reach
	 * nothing of it any more. */
	const uint32_t rp = (uint32_t)(phys_of(root_buf, 0u) / LEAF);
	const uint32_t fp = (uint32_t)(phys_of(fault_buf, 0u) / LEAF);
	const struct access out[] = {
	    BAR,
	    RD(R_CONTROL4, 0),
	    RD(R_CONTROL5, 0),
	    WR(R_SHARED, 3),
	    BAR,
	    RD(R_SHARED, M_C0_ENABLED | 2u | M_SHARED_BUSY),
	    RD(R_SHARED, M_C0_ENABLED),
	    P8_VALUES,
	    RD(R_CONTROL4, 0),
	    RD(R_CONTROL5, 0),
	    WR(R_CONTROL, M_OPERATING | M_CLEAR_TLB),
	    BAR,
	    RD(R_CONTROL, M_OPERATING | M_CLEAR_TLB | M_CLEARING),
	    RD(R_CONTROL, M_OPERATING),
	    RD(R_CONTROL, M_OPERATING),
	    RD(R_SHARED, M_C0_ENABLED),
	    P8_VALUES,
	};

	trace = B.ntrace;
	hclose(a);
	(void)expect_trace(trace, out, sizeof out / sizeof out[0]);
	CHECK(B.active == NULL && B.flushes == 5u && E.current == NULL);
	for (uint32_t i = 0u; i < DTV_HEVC_TABLE_COUNT; ++i) {
		CHECK(root_buf->view.cpu[i] == 0u);
	}
	CHECK(!walk(a->x.frame[1].luma).ok && !walk(a->x.fifo[0]).ok);
	CHECK(live_sessions == 0u);
	CHECK(live_buffers == 2u + 12u + 4u); /* the engine's pages, and the clients' buffers */
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
}

/* The entropy stage stopped early with its normal interrupt: a stream error on a decoder that
 * is fine; more commands consumed than given: dead. */
static void test_stream_error_early_end(void)
{
	static const uint8_t ref1[16] = {1};
	struct hsession *hs = NULL;
	uint64_t serial = 0u, state = 0u, us = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	B.consumed_delta = 7;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, ref1, &serial) == DTV_HEVC_OK);
	uint32_t at = B.ntrace;

	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_STREAM);
	CHECK(B.phases == 1u && B.handler_calls == 1u);
	CHECK(count_op('w', at) > 0u);
	for (uint32_t i = at; i < B.ntrace; ++i) {
		CHECK(!(B.trace[i].op == 'w' && B.trace[i].window == WD &&
			B.trace[i].off == D_R2_ROWS));
	}
	CHECK(hresult(hs, serial, &state, &us) == DTV_HEVC_OK && state == MH_ERROR);
	CHECK(hs->s->frame[1].actual == DTV_HEVC_FAILED &&
	      hs->s->frame[1].accepted == DTV_HEVC_FAILED);
	CHECK(hs->s->frame[1].accepted_motion &&
	      !hs->s->frame[1].actual_motion); /* said so at SUBMIT, and has none: caught at run */
	CHECK(S.errors == 1u && S.done == 0u);
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING && dtv_hevc_usable(&E));
	CHECK(B.gic_unmasked && B.irq_mask == 0u);
	/* A picture that failed is no reference. */
	CHECK(submit_vector(hs, 1u, 3u, 3u, 1u, ref1, &serial) == DTV_HEVC_ENOTREADY);

	/* The decoder is fine: the next picture is decoded. */
	B.consumed_delta = 0;
	CHECK(submit_vector(hs, 1u, 2u, 2u, 0u, ref1, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(S.done == 1u && B.phases == 3u);

	/* More commands consumed than the job gave: not a stream error.  A job queued behind
	 * the one that kills the decoder is finished without the hardware. */
	B.consumed_over = true;
	CHECK(submit_vector(hs, 0u, 1u, 3u, 0u, ref1, &serial) == DTV_HEVC_OK);
	CHECK(submit_vector(hs, 1u, 2u, 4u, 0u, ref1, &serial) == DTV_HEVC_OK);
	CHECK(serial == 4u);
	at = B.ntrace;
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD);
	CHECK(E.line.count == 76u &&
	      E.line.consumed == 77u); /* the count is right, more was consumed */
	CHECK(B.phases == 4u);	       /* phase two never started */
	for (uint32_t i = at; i < B.ntrace; ++i) {
		CHECK(!(B.trace[i].op == 'w' && B.trace[i].window == WD &&
			B.trace[i].off == D_R2_ROWS));
	}
	CHECK(S.count == 1u); /* the job behind is still queued */
	CHECK(!hrun_one());   /* it needed no hardware: finished inside the taking */
	CHECK(S.count == 0u && hs->s->result[3].serial == 4u);
	CHECK(hs->s->result[3].state == MH_DEAD);
	CHECK(!hs->s->stream[1].busy);
	CHECK(B.phases == 4u);
	check_dead(DTV_HEVC_WHY_COMMANDS);

	/* The count alone is wrong, and nothing more was consumed: dead as well. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.count_off = 1;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, ref1, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.phases == 1u);
	CHECK(E.line.count == 77u && E.line.consumed == 76u);
	check_dead(DTV_HEVC_WHY_COMMANDS);
}

/* A wrong, a missing, a double and a foreign interrupt: dead, and the line is never given back
 * to what is not the awaited interrupt. */
static void test_interrupt_wrong_missing_double_foreign(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u;

	/* Missing: phase one never ends. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	B.hang_phase = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	uint32_t at = B.ntrace;

	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD);
	CHECK(B.handler_calls == 0u && B.phases == 1u);
	CHECK(same(&B.trace[B.ntrace - 3u], 'w', WQ, 0, 0)); /* the sources masked before dying */
	CHECK(E.line.broken && !E.line.pending);
	check_dead(DTV_HEVC_WHY_PHASE1_MISSING);
	/* The interrupt comes late: the handler, invoked, touches nothing and keeps the line. */
	B.phase_running = false;
	B.latch0 = true;
	B.irq_mask = M_ENABLED_HEVC;
	B.now_us += PHASE1_US;
	CHECK(B.gic_unmasked);
	deliver();
	CHECK(B.handler_calls == 1u);
	CHECK(!B.gic_unmasked);
	CHECK(B.dead_accesses == 0u);

	/* Missing: phase two never ends. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.hang_second = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.phases == 2u && B.handler_calls == 1u);
	check_dead(DTV_HEVC_WHY_PHASE2_MISSING);

	/* Wrong: phase one ends with the other latch. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.wrong_latch = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.handler_calls == 1u);
	CHECK(!B.gic_unmasked);
	CHECK(last_irq_read() == 0x54u); /* the other latch */
	CHECK(!handler_read_decoder());	 /* and nothing of the decoder was read for it */
	check_dead(DTV_HEVC_WHY_PHASE1);

	/* Double: phase one's interrupt comes twice. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.double_irq = true;
	const uint32_t before_double = B.ntrace;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.handler_calls == 2u && B.phases == 1u);
	CHECK(!B.gic_unmasked && B.storms == 0u);
	for (uint32_t i = before_double; i < B.ntrace; ++i) {
		CHECK(!(B.trace[i].op == 'w' && B.trace[i].window == WD &&
			B.trace[i].off >= D_R2_PU));
	}
	check_dead(DTV_HEVC_WHY_LEFTOVER); /* seen before the next arm: phase two wrote nothing */

	/* Foreign: a latch that is not ours once phase one was armed. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.foreign_in_phase = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.handler_calls == 1u);
	CHECK(!B.gic_unmasked && B.storms == 0u);
	CHECK((last_irq_read() & 0x100u) != 0u &&
	      (last_irq_read() & M_LATCH) == 1u); /* ours, and one more */
	CHECK(!handler_read_decoder());
	check_dead(DTV_HEVC_WHY_PHASE1);

	/* The sources' enable does not take at the first job: dead, and the phase never starts. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.irq_mask_stuck_late = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.phases == 0u && B.handler_calls == 0u);
	CHECK(same(&B.trace[B.ntrace - 3u], 'w', WQ, 0, 0)); /* the sources masked again */
	CHECK(same(&B.trace[B.ntrace - 5u], 'w', WQ, 0, M_ENABLED_HEVC)); /* asked, and not had */
	CHECK(same(&B.trace[B.ntrace - 4u], 'r', WQ, 0, 0));
	check_dead(DTV_HEVC_WHY_LEFTOVER);

	/* A foreign latch right after the engine's first look: the five writes of the phase are
	 * made, the one that starts it is not. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.foreign_after_precheck = true;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD && B.phases == 0u && B.handler_calls == 1u);
	for (uint32_t i = at; i < B.ntrace; ++i) {
		CHECK(!(B.trace[i].op == 'w' && B.trace[i].window == WD &&
			B.trace[i].off == D_FIFO_BASE));
	}
	CHECK(B.storms == 0u);
	check_dead(DTV_HEVC_WHY_LEFTOVER);

	/* The block not at 0 before an arm: dead before a register of the decoder is written. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	B.irq_extra = 0x100u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD);
	CHECK(B.phases == 0u);
	for (uint32_t i = at; i < B.ntrace; ++i) {
		CHECK(B.trace[i].window != WD || B.trace[i].op == 'r');
	}
	check_dead(DTV_HEVC_WHY_LEFTOVER);

	/* Unasked: an interrupt with nothing armed is final for the next job. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.handler_calls == 2u && B.storms == 0u);
	deliver(); /* the GIC line, for no reason of ours */
	CHECK(B.handler_calls == 3u && B.storms == 0u);
	CHECK(dtv_hevc_usable(&E)); /* said at the next job, as Pectin does */
	CHECK(submit_vector(hs, 1u, 2u, 2u, 0u, none, &serial) == DTV_HEVC_OK);
	at = B.ntrace;
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD);
	for (uint32_t i = at; i < B.ntrace; ++i) {
		CHECK(B.trace[i].window != WD || B.trace[i].op == 'r');
	}
	check_dead(DTV_HEVC_WHY_LEFTOVER);
}

/* The second level table page of an address of a session, as the kernel wrote it. */
static uint32_t *l2_of(struct hsession *hs, uint64_t iova)
{
	const uint32_t l1 = hs->s->space.l1[iova >> 22];

	CHECK((l1 & PTE_VALID) != 0u);
	return (uint32_t *)leaves[(l1 & PAGE_MASK) % RAM_LEAVES].cpu;
}

/* An access the decoder makes that does not translate is redirected to the fault page: a
 * write leaves a mark there, and the engine finds it after the phase. */
static void test_fault_page_written(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u;

	for (uint32_t k = 0u; k < 4u; ++k) {
		board_reset();
		hs = open_session(1u, 128u, 64u, 8u, 0u);
		if (hs == NULL) {
			return;
		}
		CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
		CHECK(B.faults == 0u && fault_buf->view.cpu[0] == 0u);
		/* The tables as the decoder would read them after a flush are corrupted: the
		 * job's tables are selected again by another session's job in between. */
		struct hsession *other = open_session(2u, 128u, 64u, 8u, 0u);

		CHECK(other != NULL);
		uint32_t *l2 = NULL;
		uint32_t index = 0u;
		bool write = true;
		const enum dtv_hevc_why why[] = {DTV_HEVC_WHY_FAULT1, DTV_HEVC_WHY_FAULT2,
						 DTV_HEVC_WHY_TRANSLATING,
						 DTV_HEVC_WHY_TRANSLATING};

		if (k == 0u) { /* the scratch the entropy stage writes */
			l2 = l2_of(hs, hs->x.coefficients);
			index = (uint32_t)((hs->x.coefficients >> 12) & 1023u);
		} else if (k == 1u) { /* the output frame */
			l2 = l2_of(hs, hs->x.frame[2].luma);
			index = (uint32_t)((hs->x.frame[2].luma >> 12) & 1023u);
		} else if (k == 2u) { /* the output frame, with a fault bit in the control word */
			B.fault_bits = 1u << 8;
			l2 = l2_of(hs, hs->x.frame[2].luma);
			index = (uint32_t)((hs->x.frame[2].luma >> 12) & 1023u);
		} else { /* a reference: a read */
			l2 = l2_of(hs, hs->x.frame[1].luma);
			index = (uint32_t)((hs->x.frame[1].luma >> 12) & 1023u);
			write = false;
			B.fault_bits = 1u << 8;
		}
		CHECK(l2 != NULL && (l2[index] & PTE_VALID) != 0u);
		if (write) {
			l2[index] &= ~PTE_WRITE;
		} else {
			l2[index] &= ~PTE_VALID;
		}
		dtv_hevc_session_publish(&S, hs->s);
		B.faults_to_come = 100u;

		/* The job needs the collocated picture: the first frame, which is good. */
		static const uint8_t ref1[16] = {1};

		CHECK(submit_vector(other, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(submit_vector(hs, 1u, 3u, 2u, 1u, ref1, &serial) == DTV_HEVC_OK);
		CHECK(hrun_one() &&
		      last_ran == DTV_HEVC_RAN_DONE); /* the other session's job, first */
		CHECK(B.active == other);
		CHECK(hrun_one());
		CHECK(last_ran == DTV_HEVC_RAN_DEAD);
		if (B.faults != (k == 3u ? 16u : 1u) || dtv_hevc_reason(&E) != why[k]) {
			printf("  fault case %u: ran %d, reason %u (%s), faults %u, phases %u\n", k,
			       last_ran, dtv_hevc_reason(&E),
			       dtv_hevc_reason_name(dtv_hevc_reason(&E)), B.faults, B.phases);
		}
		CHECK(B.faults ==
		      (k == 3u ? 16u : 1u)); /* sixteen reference entries, all the same frame */
		CHECK(B.phases == (k == 0u ? 5u : 6u));
		CHECK(B.violation != 0u);
		check_dead(why[k]);
		/* The mark, once the engine invalidated the page to look. */
		CHECK(fault_buf->view.cpu[0] == ((write && k < 2u) ? 0xa5u : 0u));
	}
}

/* A reference that failed: refused at SUBMIT, and finished without the decoder if it failed
 * after the job was accepted. */
static void test_reference_to_failed_frame(void)
{
	static const uint8_t ref0[16] = {0};
	static const uint8_t ref1[16] = {1};
	static const uint8_t ref2[16] = {2};
	static const uint8_t ref4[16] = {4};
	struct hsession *hs = NULL;
	uint64_t serial = 0u, state = 0u, us = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	/* A first picture with its motion vectors, for the collocated picture. */
	CHECK(submit_vector(hs, 0u, 1u, 0u, 0u, ref0, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(hs->s->frame[0].accepted_motion && hs->s->frame[0].actual_motion);
	/* Two pictures in the queue: the first fails, the second refers to it. */
	B.consumed_delta = 3;
	CHECK(submit_vector(hs, 0u, 3u, 2u, 1u, ref0, &serial) == DTV_HEVC_OK);
	CHECK(hs->s->frame[2].accepted == DTV_HEVC_WAITING);
	CHECK(submit_vector(hs, 1u, 3u, 3u, 1u, ref2, &serial) ==
	      DTV_HEVC_OK); /* accepted: waiting is fine */
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_STREAM);
	const uint32_t phases = B.phases;

	CHECK(!hrun_one()); /* the second needed no hardware: finished inside the taking */
	CHECK(B.phases == phases && B.handler_calls == 3u);
	CHECK(hs->s->frame[3].actual == DTV_HEVC_FAILED &&
	      hs->s->frame[3].accepted == DTV_HEVC_FAILED);
	CHECK(hresult(hs, serial, &state, &us) == DTV_HEVC_OK && state == MH_ERROR);
	CHECK(S.errors == 2u && S.done == 1u);
	/* The failed frame is no reference now. */
	B.consumed_delta = 0;
	CHECK(submit_vector(hs, 0u, 3u, 4u, 1u, ref2, &serial) == DTV_HEVC_ENOTREADY);
	/* A collocated picture must have its motion vectors: a picture decoded without them is
	 * good, and no collocated picture. */
	struct mh_job j;

	job_from_vector(&j, hs->id, 0u, &kHevcVectors[3], 1u, 1u, ref0);
	j.write_motion = 0u;
	j.config2 &= ~(1u << 15);
	cpu_writes(hs->stream[0], 0u, LEAF);
	CHECK(hsubmit(hs, 0u, &j, kHevcVectors[3].fifo, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(hs->s->frame[1].actual == DTV_HEVC_GOOD && !hs->s->frame[1].accepted_motion);
	CHECK(!leaves[phys_of(hs->motion, up(hs->z.motion, HOST_PAGE) + LEAF) / LEAF].ram_dirty);
	CHECK(submit_vector(hs, 0u, 3u, 4u, 1u, ref1, &serial) ==
	      DTV_HEVC_ENOTREADY); /* its collocated */
	/* Waiting is good enough: two pictures in the queue, the second referring to the first. */
	CHECK(submit_vector(hs, 0u, 3u, 4u, 1u, ref0, &serial) == DTV_HEVC_OK);
	CHECK(submit_vector(hs, 1u, 3u, 5u, 1u, ref4, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(S.done == 4u && S.errors == 2u);
}

/* The heat refuses a job, not the decoder; the firmware is asked at most once a second. */
static void test_heat_refuses_job(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u, state = 0u, us = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	B.temp_millic = 80000u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_REFUSED);
	CHECK(B.phases == 0u && B.handler_calls == 0u);
	CHECK(hresult(hs, serial, &state, &us) == DTV_HEVC_OK && state == MH_ERROR);
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
	/* Zero, not read, or throttled now: refused too. */
	B.temp_millic = 0u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_REFUSED);
	CHECK(B.phases == 0u);
	B.temp_rc = EIO;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_REFUSED);
	B.temp_rc = 0;
	B.throttled = 4u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_REFUSED);
	CHECK(B.phases == 0u);
	/* Cool again: decoded. */
	B.temp_millic = 45000u;
	B.throttled = 0u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	const uint32_t health = B.health_calls;

	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.health_calls == health + 2u); /* asked: the temperature and the throttle word */
	/* Ten jobs in one second: asked once. */
	for (uint32_t i = 0u; i < 10u; ++i) {
		CHECK(submit_vector(hs, i & 1u, (i & 1u) ? 2u : 1u, 1u + (i & 1u), 0u, none,
				    &serial) == DTV_HEVC_OK);
		CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	}
	CHECK(B.health_calls == health + 2u);
	CHECK(B.now_us < 2000000u);
	/* A second later: asked again. */
	B.now_us += 1000001u;
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.health_calls == health + 4u);
}

/* Buffers in two segments, the first of one leaf: every window of the session straddles a
 * boundary, and every leaf must still be the right one. */
static void test_scattered_buffers(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 2u);
	if (hs == NULL) {
		return;
	}
	CHECK(hs->frame[0]->segments == 2u && hs->stream[0]->segments == 2u &&
	      hs->commands->segments == 2u);
	CHECK(hs->prediction->segments == 2u);
	CHECK(hs->frame[0]->seg[1].phys - hs->frame[0]->seg[0].phys > LEAF); /* really two places */
	CHECK((hs->frame[0]->seg[0].phys ^ hs->frame[0]->seg[1].phys) &
	      ~(uint64_t)(HOST_PAGE - 1u)); /* not one host page */
	CHECK(hs->x.frame[0].luma > LEAF);  /* the frame's window crosses the boundary at 4096 */
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.faults == 0u && B.phases == 2u);
	check_tables(hs);
	CHECK(hs->frame[1]->view.cpu[0] == 0u);
}

/* A close with jobs queued: they fail, the worker starts nothing while the close is under
 * way, and the session's memory is given back. */
static void test_close_with_queued_jobs(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *a = NULL, *b = NULL;
	struct dtv_hevc_entry job = {NULL, 0u};
	uint64_t serial = 0u;

	board_reset();
	a = open_session(1u, 128u, 64u, 8u, 0u);
	b = open_session(2u, 128u, 64u, 8u, 0u);
	if (a == NULL || b == NULL) {
		return;
	}
	CHECK(submit_vector(a, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(submit_vector(a, 1u, 2u, 2u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(submit_vector(b, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	struct dtv_hevc_session *sa = a->s;
	const uint32_t at = B.ntrace;

	dtv_hevc_close_begin(&S, sa);
	CHECK(!sa->open && S.count == 1u && S.closers == 1u);
	CHECK(S.queue[S.head].s == b->s); /* the other client's job is what is left */
	CHECK(sa->result[0].state == MH_ERROR && sa->result[1].state == MH_ERROR);
	CHECK(sa->frame[1].accepted == DTV_HEVC_FAILED && sa->frame[2].accepted == DTV_HEVC_FAILED);
	CHECK(S.errors == 2u && S.done == 0u);
	CHECK(dtv_hevc_close_quiet(&S, sa));
	CHECK(!dtv_hevc_worker_take(&S, &job) && S.count == 1u); /* nothing starts under a close */
	CHECK(dtv_hevc_find(&S, sa->owner, a->id) ==
	      NULL); /* closed: not found while it is in the table */
	CHECK(S.session[a->slot] == sa);
	CHECK(dtv_hevc_wait_lookup(&S, sa->owner, a->id, 1u, &serial, &serial) ==
	      DTV_HEVC_ENOTOPEN);
	void *owner = sa->owner;

	dtv_hevc_close_detach(&S, sa);
	CHECK(dtv_hevc_find(&S, owner, a->id) == NULL);
	CHECK(dtv_hevc_wait_lookup(&S, owner, a->id, 1u, &serial, &serial) == DTV_HEVC_ENOTOPEN);
	dtv_hevc_close_finish(&S, sa);
	dtv_hevc_close_done(&S);
	(void)at;
	CHECK(S.closers == 0u);
	CHECK(a->s == NULL && freed_sessions == 1u && live_sessions == 1u);
	CHECK(!a->commands->alive && !a->prediction->alive && !a->coefficients->alive &&
	      !a->motion->alive);
	CHECK(!a->tables->alive);
	for (uint32_t i = 0u; i < 6u; ++i) {
		CHECK(!a->frame[i]->held && a->frame[i]->alive); /* the client's again */
	}
	CHECK(!a->stream[0]->held && !a->stream[1]->held);
	CHECK(B.ntrace == at); /* a session the decoder never saw: no register touched */
	CHECK(!dtv_hevc_find_owner(&S, owner));
	CHECK(dtv_hevc_find_owner(&S, b->s->owner) == b->s);
	run_all();
	CHECK(last_ran == DTV_HEVC_RAN_DONE && S.done == 1u);
}

/* The job in hand, run as the worker does once it has taken a job. */
static void run_job(const struct dtv_hevc_entry *job)
{
	struct dtv_hevc_session *s = job->s;
	struct hsession *hs = session_of(s);
	struct dtv_hevc_took t = {0};
	enum dtv_hevc_ran ran;

	if (hs == NULL) {
		fail("a job of a session the harness does not know");
		return;
	}
	B.job = hs->job[job->slot];
	B.job_session = hs;
	B.job_set = true;
	B.ncache = 0u;
	dtv_hevc_worker_prepare(&S, job);
	ran = dtv_hevc_engine_run(&E, &s->space, s->stream[job->slot].one, s->stream[job->slot].two,
				  s->stream[job->slot].commands, &t);
	dtv_hevc_worker_complete(&S, job, ran);
	B.job_set = false;
	dtv_hevc_worker_give(&S, job, ran, &t);
	last_ran = ran;
	last_took = t;
}

/*
 * A client ends while its job runs: its session is closed at once, its queued jobs fail, the
 * job in hand ends, and only then is the memory given back -- or kept, when the decoder died
 * under it and may still write there.  A submit in flight ends first too.
 */
static void test_client_ends_while_its_job_runs(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *a = NULL, *b = NULL;
	struct dtv_hevc_entry job = {NULL, 0u};
	uint64_t serial = 0u;

	for (uint32_t variant = 0u; variant < 4u; ++variant) {
		board_reset();
		a = open_session(1u, 128u, 64u, 8u, 0u);
		b = open_session(2u, 128u, 64u, 8u, 0u);
		if (a == NULL || b == NULL) {
			return;
		}
		struct dtv_hevc_session *sa = a->s;

		if (variant >= 2u) {
			CHECK(submit_vector(b, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
			/* A submit of this client is in flight: its copy reserved a bitstream. */
			struct mh_job j;
			struct mh_job parsed = {0};
			struct dtv_hevc_input in;
			struct dtv_hevc_session *s = NULL;
			uint32_t slot = 9u;

			job_from_vector(&j, a->id, 1u, &kHevcVectors[1], 3u, 0u, none);
			in.from = (const uint8_t *)&j;
			in.size = sizeof j + kHevcVectors[1].count * 8u;
			CHECK(dtv_hevc_job_parse(&in, &parsed) == DTV_HEVC_OK);
			CHECK(dtv_hevc_submit_begin(&S, sa->owner, &parsed, &s, &slot) ==
			      DTV_HEVC_OK);
			CHECK(s == sa && slot == 1u && sa->users == 1u && sa->stream[1].busy);
			/* The client ends before the copy is done. */
			dtv_hevc_close_begin(&S, sa);
			CHECK(!sa->open && S.closers == 1u);
			CHECK(
			    !dtv_hevc_close_quiet(&S, sa)); /* the reservation keeps the session */
			CHECK(B.ntrace > 0u);
			const uint32_t at = B.ntrace;

			/* The copy ends, ill (variant 2) or well (variant 3): a closed session
			 * takes no job, and says the copy was bad first, as Pectin does. */
			CHECK(dtv_hevc_submit_commit(&S, sa, 1u, variant == 3u, &serial) ==
			      (variant == 3u ? DTV_HEVC_ENOTOPEN : DTV_HEVC_EARG));
			CHECK(sa->users == 0u && !sa->stream[1].busy &&
			      S.count == 1u); /* the other client's job */
			CHECK(dtv_hevc_close_quiet(&S, sa));
			CHECK(B.ntrace == at);
			dtv_hevc_close_detach(&S, sa);
			dtv_hevc_close_finish(&S, sa);
			dtv_hevc_close_done(&S);
			CHECK(a->s == NULL && freed_sessions == 1u && S.closers == 0u);
			CHECK(!a->commands->alive && !a->frame[0]->held);
			run_all();
			CHECK(last_ran == DTV_HEVC_RAN_DONE && S.done == 1u);
			hclose_owner(2u);
			CHECK(live_sessions == 0u);
			continue;
		}

		CHECK(submit_vector(a, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(submit_vector(b, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(submit_vector(a, 1u, 2u, 2u, 0u, none, &serial) == DTV_HEVC_OK);
		CHECK(dtv_hevc_worker_take(&S, &job));
		CHECK(S.running && job.s == sa && sa->users == 1u);
		/* Another session, with no call and no job of its own, is not quiet either: its
		 * tables must not be flushed while the decoder works. */
		CHECK(dtv_hevc_close_quiet(&S, b->s) == false);
		const uint32_t at = B.ntrace;

		if (variant == 1u) {
			B.hang_phase = true; /* the decoder dies under the job */
		}
		/* The client is gone: its session is closed, as clientClose and clientDied do. */
		dtv_hevc_close_begin(&S, sa);
		CHECK(!sa->open && S.closers == 1u && S.count == 1u);
		CHECK(sa->result[1].state == MH_ERROR && sa->frame[2].accepted == DTV_HEVC_FAILED);
		CHECK(!dtv_hevc_close_quiet(&S, sa)); /* its job is running */
		CHECK(!dtv_hevc_worker_take(&S, &job) &&
		      S.count == 1u); /* and nothing else starts */
		CHECK(B.ntrace == at);
		run_job(&(struct dtv_hevc_entry){sa, 0u});
		CHECK(B.ntrace > at);
		CHECK(dtv_hevc_close_quiet(&S, sa) && sa->users == 0u && !S.running);
		CHECK(sa->result[0].state == (variant == 1u ? MH_DEAD : MH_DONE));
		dtv_hevc_close_detach(&S, sa);
		dtv_hevc_close_finish(&S, sa);
		dtv_hevc_close_done(&S);
		CHECK(S.closers == 0u);
		if (variant == 0u) {
			CHECK(last_ran == DTV_HEVC_RAN_DONE);
			CHECK(a->s == NULL && freed_sessions == 1u && live_sessions == 1u);
			CHECK(!a->commands->alive && !a->frame[0]->held && a->frame[0]->alive);
			CHECK(abandoned_buffers == 0u);
			CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
			run_all();
			if (!(last_ran == DTV_HEVC_RAN_DONE && S.done == 1u && S.errors == 1u)) {
				printf("  client ends %u: ran %d, done %llu, errors %llu, log %u\n",
				       variant, last_ran, (unsigned long long)S.done,
				       (unsigned long long)S.errors, B.nlog);
			}
			CHECK(last_ran == DTV_HEVC_RAN_DONE && S.done == 2u &&
			      S.errors == 1u); /* its job in hand, and the other's */
			hclose_owner(2u);
			CHECK(live_sessions == 0u);
		} else {
			CHECK(last_ran == DTV_HEVC_RAN_DEAD);
			check_dead(DTV_HEVC_WHY_PHASE1_MISSING);
			/* The decoder may still write: everything of the session stays. */
			CHECK(a->s == sa && freed_sessions == 0u && live_sessions == 2u);
			CHECK(a->commands->alive && a->prediction->alive && a->tables->alive);
			CHECK(abandoned_buffers == 8u); /* six frames, two bitstreams */
			for (uint32_t i = 0u; i < 6u; ++i) {
				CHECK(!a->frame[i]->held && a->frame[i]->abandoned &&
				      a->frame[i]->alive);
			}
			hfree(a->frame[0]); /* the client frees one: it is never given back */
			CHECK(a->frame[0]->alive);
			CHECK(sa->space.reachable && B.active == a);
			/* The other client's session closes too: the decoder cannot be told. */
			/* The other client's session, which the decoder never saw, is given back as
			 * usual. */
			hclose(b);
			CHECK(b->s == NULL && freed_sessions == 1u);
			CHECK(!b->tables->alive && !b->commands->alive);
			CHECK(abandoned_buffers == 8u);
			hclose_owner(1u);
			CHECK(freed_sessions == 1u);
		}
	}
}

/* Every check of accept(), each with the one field that makes it fail. */
static void test_accept_refuses_every_bad_field(void)
{
	static const uint8_t none[16] = {0};
	static const uint8_t ref1[16] = {1};
	struct hsession *hs = NULL, *ten = NULL;
	uint64_t serial = 0u;

	/* What each bad job has wrong: one check of accept() each. */
	enum {
		FRAME_OUT,
		REF_COUNT,
		WRITE_MOTION,
		HAS_COL,
		CTB_SMALL,
		CTB_LARGE,
		COLLOCATED,
		DEPTH,
		CHROMA_DEPTH,
		DEEP_FLAGS,
		CTB_FIELD,
		MOTION_BIT,
		MERGE_LOW,
		MERGE_HIGH,
		BIT31,
		REF_OUT,
		REF_SELF,
		TEMPORAL_NO_PICTURE,
		FIFO_CHANGED,
		FIFO_SAME,
		CASES
	};
	static const struct {
		uint32_t vector; /* the FIFO the job carries */
		uint8_t frame;
		uint32_t refs;
		enum dtv_hevc_accept why; /* the check that must refuse it */
	} kBad[CASES] = {
	    [FRAME_OUT] = {1u, 6u, 0u, DTV_HEVC_REFUSED_FRAME},
	    [REF_COUNT] = {1u, 2u, 0u, DTV_HEVC_REFUSED_REFS},
	    [WRITE_MOTION] = {1u, 2u, 0u, DTV_HEVC_REFUSED_MOTION},
	    [HAS_COL] = {1u, 2u, 0u, DTV_HEVC_REFUSED_COLLOCATED_FLAG},
	    [CTB_SMALL] = {1u, 2u, 0u, DTV_HEVC_REFUSED_CTB},
	    [CTB_LARGE] = {1u, 2u, 0u, DTV_HEVC_REFUSED_CTB},
	    [COLLOCATED] = {1u, 2u, 0u, DTV_HEVC_REFUSED_COLLOCATED_INDEX},
	    [DEPTH] = {1u, 2u, 0u, DTV_HEVC_REFUSED_DEPTH},
	    [CHROMA_DEPTH] = {1u, 2u, 0u, DTV_HEVC_REFUSED_DEPTH},
	    [DEEP_FLAGS] = {1u, 2u, 0u, DTV_HEVC_REFUSED_DEPTH},
	    [CTB_FIELD] = {1u, 2u, 0u, DTV_HEVC_REFUSED_CTB_FIELD},
	    [MOTION_BIT] = {1u, 2u, 0u, DTV_HEVC_REFUSED_MOTION_BIT},
	    [MERGE_LOW] = {1u, 2u, 0u, DTV_HEVC_REFUSED_MERGE},
	    [MERGE_HIGH] = {1u, 2u, 0u, DTV_HEVC_REFUSED_MERGE},
	    [BIT31] = {1u, 2u, 0u, DTV_HEVC_REFUSED_UNKNOWN_BIT},
	    [REF_OUT] = {3u, 3u, 1u, DTV_HEVC_REFUSED_REFERENCE},
	    [REF_SELF] = {3u, 3u, 1u, DTV_HEVC_REFUSED_REFERENCE},
	    [TEMPORAL_NO_PICTURE] = {3u, 3u, 1u, DTV_HEVC_REFUSED_TEMPORAL},
	    [FIFO_CHANGED] = {1u, 2u, 0u, DTV_HEVC_REFUSED_FIFO},
	    [FIFO_SAME] = {1u, 2u, 0u, DTV_HEVC_ACCEPTED},
	};

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	ten = open_session(2u, 64u, 64u, 10u, 0u);
	if (hs == NULL || ten == NULL) {
		return;
	}
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE); /* a collocated picture, with motion */

	for (uint32_t k = 0u; k < CASES; ++k) {
		const struct dtv_hevc_fifo_vector *v = &kHevcVectors[kBad[k].vector];
		const uint32_t c = v->config2;
		struct mh_job j;
		uint64_t *fifo = malloc((size_t)v->count * 8u);

		CHECK(fifo != NULL);
		if (fifo == NULL) {
			return;
		}
		job_from_vector(&j, hs->id, 1u, v, kBad[k].frame, kBad[k].refs, ref1);
		memcpy(fifo, v->fifo, (size_t)v->count * 8u);
		switch (k) {
		case FRAME_OUT:
			break; /* the frame is out of the session, as the row says */
		case REF_COUNT:
			j.ref_count = 17u;
			break;
		case WRITE_MOTION:
			j.write_motion = 2u;
			break;
		case HAS_COL:
			j.has_collocated = 2u;
			break;
		case CTB_SMALL:
			j.log2_ctb = 3u;
			break;
		case CTB_LARGE:
			j.log2_ctb = 7u;
			break;
		case COLLOCATED:
			j.has_collocated = 1u;
			j.collocated = 0u; /* and no reference */
			j.ref_count = 0u;
			break;
		case DEPTH:
			j.config2 = c ^ 1u;
			break;
		case CHROMA_DEPTH:
			j.config2 = c ^ 0x10u;
			break;
		case DEEP_FLAGS:
			j.config2 = c ^ 0x100u;
			break;
		case CTB_FIELD:
			j.config2 = c ^ (1u << 10);
			break;
		case MOTION_BIT:
			j.config2 = c ^ (1u << 15);
			break;
		case MERGE_LOW:
			j.config2 = (c & ~(7u << 16)) | (1u << 16);
			break;
		case MERGE_HIGH:
			j.config2 = (c & ~(7u << 16)) | (7u << 16);
			break;
		case BIT31:
			j.config2 = c ^ (1u << 31);
			break;
		case REF_OUT:
			j.ref_frame[0] = 6u;
			break;
		case REF_SELF:
			j.ref_frame[0] = 3u;
			break;
		case TEMPORAL_NO_PICTURE:
			j.has_collocated = 0u; /* the config still says temporal prediction */
			break;
		case FIFO_CHANGED:
			fifo[2] ^= 1ull << 32; /* the register of the third command */
			break;
		default:
			break;
		}
		const bool control = k == FIFO_SAME;
		const int rc = hsubmit(hs, 1u, &j, fifo, &serial);
		const int want = control ? DTV_HEVC_OK : DTV_HEVC_EARG;

		if (rc != want || last_accept != kBad[k].why) {
			fail("accept, case %u: rc %d (wanted %d), refused by %u (wanted %u)", k, rc,
			     want, last_accept, kBad[k].why);
		}
		checks++;
		CHECK(S.count == (control ? 1u : 0u));
		CHECK(hs->s->stream[1].busy == control);
		CHECK(hs->s->users == 0u);
		if (control) {
			CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
		}
		free(fifo);
	}

	/* The deep flags of a 10 bit session, cleared: refused; as they are: decoded. */
	struct mh_job j;

	job_from_vector(&j, ten->id, 0u, &kHevcVectors[4], 0u, 0u, none);
	j.config2 = kHevcVectors[4].config2 & ~0x300u;
	CHECK(hsubmit(ten, 0u, &j, kHevcVectors[4].fifo, &serial) == DTV_HEVC_EARG);
	CHECK(last_accept == DTV_HEVC_REFUSED_DEPTH);
	job_from_vector(&j, ten->id, 0u, &kHevcVectors[4], 0u, 0u, none);
	CHECK(hsubmit(ten, 0u, &j, kHevcVectors[4].fifo, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.faults == 0u);
}

/* Every selector's shape, as Pectin's call() checks it. */
static int shape(uint32_t selector, uint32_t in, uint32_t out, uint32_t bytes, bool descriptor,
		 bool async, uint32_t out_bytes, bool out_descriptor)
{
	static uint8_t buffer[256];
	struct dtv_hevc_call c = {0};

	c.async = async;
	c.scalar_input_count = in;
	c.scalar_output_count = out;
	c.structure_input = bytes != 0u ? buffer : NULL;
	c.structure_input_size = bytes;
	c.structure_input_descriptor = descriptor ? (const void *)buffer : NULL;
	c.structure_output = out_bytes != 0u ? buffer : NULL;
	c.structure_output_size = out_bytes;
	c.structure_output_descriptor = out_descriptor ? (const void *)buffer : NULL;
	return dtv_hevc_call_shape(selector, &c);
}

static void test_call_shapes(void)
{
	static const struct {
		uint32_t selector;
		const char *name;
		uint32_t in, out, bytes;
		bool descriptor;
		uint32_t out_bytes;
	} kGood[] = {
	    {MH_SEL_QUERY, "QUERY", 0u, 0u, 0u, false, sizeof(struct mh_caps)},
	    {MH_SEL_BUFFER, "BUFFER", 1u, 1u, 0u, false, 0u},
	    {MH_SEL_FREE, "FREE", 1u, 0u, 0u, false, 0u},
	    {MH_SEL_SYNC, "SYNC", 2u, 0u, 0u, false, 0u},
	    {MH_SEL_OPEN, "OPEN", 0u, 1u, sizeof(struct mh_open), false, 0u},
	    {MH_SEL_SUBMIT, "SUBMIT", 0u, 1u, 200u, false, 0u},
	    {MH_SEL_SUBMIT, "SUBMIT by descriptor", 0u, 1u, 0u, true, 0u},
	    {MH_SEL_WAIT, "WAIT", 3u, 2u, 0u, false, 0u},
	    {MH_SEL_CLOSE, "CLOSE", 1u, 0u, 0u, false, 0u},
	};

	(void)shape;
	for (uint32_t k = 0u; k < sizeof kGood / sizeof kGood[0]; ++k) {
		const uint32_t s = kGood[k].selector;

		const int good = shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes,
				       kGood[k].descriptor, false, kGood[k].out_bytes, false);

		if (good != DTV_HEVC_OK) {
			printf("  shape of %s: %d\n", kGood[k].name, good);
		}
		CHECK(good == DTV_HEVC_OK);
		CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes, kGood[k].descriptor, true,
			    kGood[k].out_bytes, false) == DTV_HEVC_EARG); /* an async call */
		CHECK(shape(s, kGood[k].in + 1u, kGood[k].out, kGood[k].bytes, kGood[k].descriptor,
			    false, kGood[k].out_bytes,
			    false) == DTV_HEVC_EARG); /* one scalar too many */
		CHECK(shape(s, kGood[k].in ? kGood[k].in - 1u : 1u, kGood[k].out, kGood[k].bytes,
			    kGood[k].descriptor, false, kGood[k].out_bytes,
			    false) == DTV_HEVC_EARG); /* one too few */
		CHECK(shape(s, kGood[k].in, kGood[k].out ? kGood[k].out - 1u : 1u, kGood[k].bytes,
			    kGood[k].descriptor, false, kGood[k].out_bytes,
			    false) == DTV_HEVC_EARG); /* the outputs' count */
		if (s != MH_SEL_SUBMIT) { /* SUBMIT's structure may be anything, inline or by
					     descriptor */
			CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes + 4u,
				    kGood[k].descriptor, false, kGood[k].out_bytes,
				    false) == DTV_HEVC_EARG); /* four bytes too many, or a structure
								 where none may be */
			CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes,
				    !kGood[k].descriptor || kGood[k].bytes != 0u, false,
				    kGood[k].out_bytes, false) ==
			      DTV_HEVC_EARG); /* inline and descriptor, or the other way */
		}
		CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes, kGood[k].descriptor,
			    false, kGood[k].out_bytes ? kGood[k].out_bytes - 1u : 4u,
			    false) == DTV_HEVC_EARG); /* the output's size */
		CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes, kGood[k].descriptor,
			    false, kGood[k].out_bytes,
			    true) == DTV_HEVC_EARG); /* an output by descriptor */
		if (kGood[k].out_bytes != 0u) {
			CHECK(shape(s, kGood[k].in, kGood[k].out, kGood[k].bytes,
				    kGood[k].descriptor, false, kGood[k].out_bytes,
				    false) == DTV_HEVC_OK);
		}
	}
	/* SUBMIT's structure may be any size, inline or by descriptor: the shape is the shell's to
	 * read (a descriptor with an inline size is answered "try again" there, as Pectin does). */
	CHECK(shape(MH_SEL_SUBMIT, 0u, 1u, 65548u, false, false, 0u, false) == DTV_HEVC_OK);
	CHECK(shape(MH_SEL_SUBMIT, 0u, 1u, 65548u, true, false, 0u, false) == DTV_HEVC_OK);
	CHECK(shape(MH_SEL_SUBMIT, 0u, 1u, 0u, true, false, 0u, false) == DTV_HEVC_OK);
	CHECK(shape(MH_SEL_SUBMIT, 1u, 1u, 0u, false, false, 0u, false) == DTV_HEVC_EARG);
	/* OPEN's structure is exactly struct mh_open. */
	CHECK(shape(MH_SEL_OPEN, 0u, 1u, sizeof(struct mh_open) - 1u, false, false, 0u, false) ==
	      DTV_HEVC_EARG);
	CHECK(shape(MH_SEL_OPEN, 0u, 1u, 0u, true, false, 0u, false) == DTV_HEVC_EARG);
	CHECK(shape(MH_SEL_OPEN, 0u, 1u, sizeof(struct mh_open), false, false, 0u, false) ==
	      DTV_HEVC_OK);
	CHECK(dtv_hevc_call_shape(8u, &(struct dtv_hevc_call){0}) == DTV_HEVC_EUNSUPPORTED);
	CHECK(dtv_hevc_call_shape(0xffffffffu, &(struct dtv_hevc_call){0}) ==
	      DTV_HEVC_EUNSUPPORTED);
	CHECK(dtv_hevc_call_shape(MH_SEL_QUERY, NULL) == DTV_HEVC_EARG);
}

static void test_open_check_and_submit_checks(void)
{
	static const uint8_t none[16] = {0};
	struct hfe_sizes z;
	struct mh_open in;
	const struct mh_open good = {MH_VERSION, 128u, 64u, 8u, 4u, 2u, {0}, {0}};
	struct hsession *hs = NULL, *other = NULL;

	board_reset();
	memset(&z, 0, sizeof z);
	CHECK(dtv_hevc_open_check(&good, &z) == DTV_HEVC_OK);
	CHECK(z.output == 12288u && z.columns == 1u && z.luma_pitch == 12288u &&
	      z.chroma_offset == 8192u);
	CHECK(z.prediction == 16384u && z.coefficients == 16384u && z.motion_pitch == 128u &&
	      z.motion == 512u);
	static const struct {
		const char *name;
		uint32_t field;
		uint32_t value;
	} kBad[] = {
	    {"version", 0u, 2u},    {"width", 1u, 4097u},   {"height", 2u, 15u},
	    {"depth", 3u, 9u},	    {"frames", 4u, 0u},	    {"frames", 4u, 21u},
	    {"bitstreams", 5u, 0u}, {"bitstreams", 5u, 5u}, {"width", 1u, 0u},
	    {"width", 1u, 15u},
	};
	for (uint32_t k = 0u; k < sizeof kBad / sizeof kBad[0]; ++k) {
		in = good;
		(&in.version)[kBad[k].field] = kBad[k].value;
		CHECK(dtv_hevc_open_check(&in, &z) == DTV_HEVC_EARG);
	}
	in = good;
	in.width = 4096u;
	in.height = 4096u;
	CHECK(dtv_hevc_open_check(&in, &z) == DTV_HEVC_EARG); /* above the largest picture */
	CHECK(dtv_hevc_open_check(&good, NULL) == DTV_HEVC_EARG);

	/* Four sessions, then no more. */
	for (uint32_t i = 0u; i < DTV_HEVC_MAX_SESSIONS; ++i) {
		CHECK(open_session(i, 128u, 64u, 8u, 0u) != NULL);
	}
	open_may_fail = true;
	CHECK(open_session(9u, 128u, 64u, 8u, 0u) == NULL);
	CHECK(dtv_hevc_open_slot(&S) == DTV_HEVC_MAX_SESSIONS && S.opened == 4u);

	/* A buffer that is already in a session, twice in one OPEN, or too small (a 256x128 frame
	 * is 48 KiB: one page is too small). */
	board_reset();
	CHECK(hfe_sizes(256u, 128u, 8u, &z) == HFE_OK && z.output == 49152u);
	struct hbuf *f[8] = {0};
	struct hbuf *s[4] = {0};

	for (uint32_t i = 0u; i < 7u; ++i) {
		f[i] = hbuf_new(256u << 10, 0u);
	}
	for (uint32_t i = 0u; i < 4u; ++i) {
		s[i] = hbuf_new(128u << 10, 0u);
	}
	f[7] = hbuf_new(8192u, 0u); /* one page too small for a 128x64 frame */
	CHECK(f[7]->view.bytes < z.output);
	struct hbuf *frames[MH_MAX_FRAMES] = {f[0], f[1], f[2], f[3]};
	struct hbuf *streams[MH_MAX_BITSTREAMS] = {s[0], s[1]};

	CHECK(hopen(&other, 1u, 256u, 128u, 8u, 4u, 2u, frames, streams, 0u) == DTV_HEVC_OK);
	CHECK(f[0]->held && f[3]->held && s[1]->held && live_sessions == 1u);
	struct hbuf *again[MH_MAX_FRAMES] = {f[0], f[4], f[5], f[6]};
	struct hbuf *more[MH_MAX_BITSTREAMS] = {s[2], s[3]};

	CHECK(hopen(&other, 2u, 256u, 128u, 8u, 4u, 2u, again, more, 0u) ==
	      DTV_HEVC_EPERM); /* in a session already */
	CHECK(!f[4]->held && !s[2]->held && other == NULL && live_sessions == 1u);
	again[1] = again[0] = f[4];
	again[2] = f[5];
	again[3] = f[6];
	CHECK(hopen(&other, 2u, 256u, 128u, 8u, 4u, 2u, again, more, 0u) ==
	      DTV_HEVC_EPERM); /* twice in one OPEN */
	again[1] = f[6];
	again[3] = f[7];
	CHECK(hopen(&other, 2u, 256u, 128u, 8u, 4u, 2u, again, more, 0u) ==
	      DTV_HEVC_EPERM); /* too small */
	CHECK(!f[4]->held && !f[5]->held && !f[6]->held && !f[7]->held && live_sessions == 1u);
	hbuf_release(f[7]);
	f[7] = hbuf_new(256u << 10, 0u);
	again[3] = f[7];
	const int last = hopen(&other, 2u, 256u, 128u, 8u, 4u, 2u, again, more, 0u);

	if (last != DTV_HEVC_OK) {
		printf("  the last open: %d\n", last);
	}
	CHECK(last == DTV_HEVC_OK);
	CHECK(f[4]->held && f[7]->held && s[3]->held && live_sessions == 2u);
	CHECK(B.nlog == 1u); /* started once */

	/* SUBMIT's job, as the shell reads it. */
	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	struct mh_job j;
	struct dtv_hevc_input input;
	struct mh_job parsed;
	struct dtv_hevc_session *found = NULL;
	uint32_t slot = 0u;
	uint64_t serial = 0u;

	job_from_vector(&j, hs->id, 0u, &kHevcVectors[1], 1u, 0u, none);
	input.from = (const uint8_t *)&j;
	input.size = sizeof j + kHevcVectors[1].count * 8u;
	input.by_descriptor = false;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_OK);
	CHECK(memcmp(&parsed, &j, sizeof j) == 0u);
	input.from = NULL;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	input.from = (const uint8_t *)&j;
	input.size = sizeof j - 1u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	input.size = sizeof j + kHevcVectors[1].count * 8u - 8u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG); /* a command missing */
	input.size += 8u;
	j.version = 2u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	j.version = MH_VERSION;
	j.fifo_entries = 0u;
	input.size = sizeof j;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	j.fifo_entries = MH_MAX_FIFO + 1u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	j.fifo_entries = kHevcVectors[1].count;
	input.size = sizeof j + kHevcVectors[1].count * 8u;
	j.bitstream_bytes = 0u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_EARG);
	j.bitstream_bytes = 4096u;
	j.session = 12345u;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_OK);
	CHECK(dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &found, &slot) == DTV_HEVC_ENOTOPEN);
	j.session = hs->id;
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_OK);
	parsed.bitstream = 2u;
	CHECK(dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &found, &slot) == DTV_HEVC_EARG);
	parsed.bitstream = 7u; /* past the session's streams, and past the array: never read */
	CHECK(dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &found, &slot) == DTV_HEVC_EARG);
	parsed.bitstream = 0u;
	parsed.bitstream_bytes = DTV_HEVC_MAX_STREAM + 1u;
	CHECK(dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &found, &slot) == DTV_HEVC_EARG);
	CHECK(dtv_hevc_wait_lookup(&S, hs->s->owner, hs->id, 0u, &serial, &serial) ==
	      DTV_HEVC_EARG);
	CHECK(dtv_hevc_wait_lookup(&S, hs->s->owner, hs->id, 77u, &serial, &serial) ==
	      DTV_HEVC_EARG);
	CHECK(dtv_hevc_wait_lookup(&S, NULL, hs->id, 1u, &serial, &serial) == DTV_HEVC_ENOTOPEN);
	CHECK(hs->s->users == 0u && !hs->s->stream[0].busy);

	/* A dead decoder: every job is refused. */
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	B.hang_phase = true;
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DEAD);
	CHECK(submit_vector(hs, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_EOFFLINE);
	CHECK(dtv_hevc_job_parse(&input, &parsed) == DTV_HEVC_OK);
	CHECK(dtv_hevc_submit_begin(&S, hs->s->owner, &parsed, &found, &slot) == DTV_HEVC_EOFFLINE);
	struct hbuf *frames2[MH_MAX_FRAMES] = {f[0], f[1], f[2], f[3]};
	struct hbuf *streams2[MH_MAX_BITSTREAMS] = {s[0], s[1]};

	CHECK(hopen(&other, 2u, 128u, 64u, 8u, 4u, 2u, frames2, streams2, 0u) == DTV_HEVC_EOFFLINE);
}

/* One word of a real FIFO changed, at every position: a changed register is always refused; a
 * changed value is refused, or the job runs in the model without one wrong access. */
static void test_fifo_one_word_changed(void)
{
	static const uint8_t none[16] = {0};
	static const uint8_t ref0[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u;

	for (uint32_t v = 0u; v < sizeof kHevcVectors / sizeof kHevcVectors[0]; ++v) {
		const struct dtv_hevc_fifo_vector *vec = &kHevcVectors[v];
		const uint32_t count = vec->count;
		uint64_t *fifo = malloc((size_t)count * 8u);
		uint32_t refused = 0u, ran = 0u;

		board_reset();
		hs = vec->width == 64u ? open_session(1u, 64u, 64u, vec->depth, 0u)
				       : open_session(1u, 128u, 64u, vec->depth, 0u);
		CHECK(hs != NULL && fifo != NULL);
		if (hs == NULL || fifo == NULL) {
			return;
		}
		if (v == 3u) {
			CHECK(submit_vector(hs, 1u, 1u, 0u, 0u, none, &serial) == DTV_HEVC_OK);
			CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
		}
		struct mh_job j;

		job_from_vector(&j, hs->id, 0u, vec, v == 3u ? 3u : 1u, v == 3u ? 1u : 0u, ref0);
		const uint32_t faults = B.faults;
		const uint32_t phases = B.phases;

		/* The register half (the low 32 bits): any bit of it. */
		for (uint32_t i = 0u; i < count; ++i) {
			for (uint32_t bit = 0u; bit < 32u; ++bit) {
				memcpy(fifo, vec->fifo, (size_t)count * 8u);
				fifo[i] ^= 1ull << bit;
				CHECK(hsubmit(hs, 0u, &j, fifo, &serial) == DTV_HEVC_EARG);
				CHECK(S.count == 0u && !hs->s->stream[0].busy);
				refused++;
			}
		}
		/* The value half, all ones. */
		for (uint32_t i = 0u; i < count; ++i) {
			memcpy(fifo, vec->fifo, (size_t)count * 8u);
			fifo[i] = (fifo[i] & 0xffffffffu) | 0xffffffff00000000ull;
			CHECK(hsubmit(hs, 0u, &j, fifo, &serial) == DTV_HEVC_EARG);
			CHECK(S.count == 0u);
			refused++;
		}
		/* The value half (the high 32 bits), one bit at a time: refused, or run and right.
		 */
		for (uint32_t i = 0u; i < count; ++i) {
			for (uint32_t bit = 0u; bit < 32u; ++bit) {
				memcpy(fifo, vec->fifo, (size_t)count * 8u);
				fifo[i] ^= 1ull << (32u + bit);
				cpu_writes(hs->stream[0], 0u, LEAF);
				const int rc = hsubmit(hs, 0u, &j, fifo, &serial);

				if (rc == DTV_HEVC_OK) {
					CHECK(hrun_one());
					CHECK(last_ran == DTV_HEVC_RAN_DONE);
					CHECK(B.faults == faults);
					ran++;
				} else {
					CHECK(rc == DTV_HEVC_EARG);
					CHECK(S.count == 0u && !hs->s->stream[0].busy);
					refused++;
				}
			}
		}
		/* The register half and all ones were refused above; of the value half's single
		 * changes, those not refused ran right. */
		printf("fifo \"%s\": %u commands; %u of %u changes refused, %u run\n", vec->name,
		       count, refused, count * 65u, ran);
		CHECK(refused + ran == count * 65u);
		CHECK(ran > 0u);
		CHECK(B.faults == faults);
		CHECK(B.phases > phases);
		CHECK(dtv_hevc_life(&E) == DTV_HEVC_RUNNING);
		free(fifo);
	}
}

/* Sixteen results are kept a session, the latest ones. */
static void test_results_history(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *hs = NULL;
	uint64_t serial = 0u, state = 0u, us = 0u;

	board_reset();
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	if (hs == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < DTV_HEVC_HISTORY + 4u; ++i) {
		CHECK(submit_vector(hs, i & 1u, 1u + (i & 1u), 1u + i % 5u, 0u, none, &serial) ==
		      DTV_HEVC_OK);
		CHECK(serial == i + 1u);
		CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
		CHECK(hresult(hs, serial, &state, &us) == DTV_HEVC_OK && state == MH_DONE);
	}
	CHECK(S.done == DTV_HEVC_HISTORY + 4u && S.serial == DTV_HEVC_HISTORY + 4u);
	CHECK(hs->s->results == DTV_HEVC_HISTORY + 4u);
	for (uint64_t i = 1u; i <= 4u; ++i) {
		CHECK(hresult(hs, i, &state, &us) == DTV_HEVC_EARG); /* gone */
	}
	for (uint64_t i = 5u; i <= DTV_HEVC_HISTORY + 4u; ++i) {
		CHECK(hresult(hs, i, &state, &us) == DTV_HEVC_OK && state == MH_DONE);
	}
}

/* The decoder dies while a second session's tables are selected: the first session's are still
 * in use, the second's are half in: both stay, buffers and kernel memory, until the reboot. */
static void test_death_under_a_select_keeps_both(void)
{
	static const uint8_t none[16] = {0};
	struct hsession *a = NULL, *b = NULL;
	uint64_t serial = 0u;

	board_reset();
	a = open_session(1u, 128u, 64u, 8u, 0u);
	b = open_session(2u, 128u, 64u, 8u, 0u);
	if (a == NULL || b == NULL) {
		return;
	}
	CHECK(submit_vector(a, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one() && last_ran == DTV_HEVC_RAN_DONE);
	CHECK(B.active == a && a->s->space.reachable && !b->s->space.reachable);
	/* The shared cache's flush never ends once the second session's tables are published. */
	B.shared_never_ends = true;
	CHECK(submit_vector(b, 0u, 1u, 1u, 0u, none, &serial) == DTV_HEVC_OK);
	CHECK(hrun_one());
	CHECK(last_ran == DTV_HEVC_RAN_DEAD);
	check_dead(DTV_HEVC_WHY_SHARED_FLUSH);
	CHECK(a->s->space.reachable && b->s->space.reachable); /* both may be the decoder's */
	CHECK(E.current == &a->s->space);
	CHECK(B.phases == 2u); /* the second job's phase one never started */
	/* Both close: nothing is given back. */
	hclose(a);
	hclose(b);
	CHECK(a->s != NULL && b->s != NULL && freed_sessions == 0u);
	CHECK(a->commands->alive && b->commands->alive && a->tables->alive && b->tables->alive);
	CHECK(abandoned_buffers == 16u);
	CHECK(live_sessions == 2u);
	CHECK(B.dead_accesses == 0u);
}

/* A buffer whose segments answer no leaf address: the session is refused, nothing is started. */
static void test_a_buffer_no_leaf_starts_at(void)
{
	struct hbuf *frames[MH_MAX_FRAMES] = {0};
	struct hbuf *streams[MH_MAX_BITSTREAMS] = {0};
	struct hsession *hs = NULL;

	board_reset();
	for (uint32_t i = 0u; i < 6u; ++i) {
		frames[i] = hbuf_new(256u << 10, 0u);
	}
	streams[0] = hbuf_new(128u << 10, 0u);
	bad_segment = true; /* the next buffer made: the second bitstream */
	streams[1] = hbuf_new(128u << 10, 0u);
	CHECK(streams[1]->bad_segment);
	CHECK(hopen(&hs, 1u, 128u, 64u, 8u, 6u, 2u, frames, streams, 0u) ==
	      DTV_HEVC_ENOMEM); /* the second layout, as Pectin */
	CHECK(hs == NULL && dtv_hevc_life(&E) == DTV_HEVC_COLD);
	CHECK(count_op('r', 0u) == 0u && count_op('w', 0u) == 0u && B.nlog == 0u);
	CHECK(live_sessions == 0u);
	for (uint32_t i = 0u; i < 6u; ++i) {
		CHECK(!frames[i]->held);
	}
}

/* Second level tables shorter than the address space needs: the session is refused. */
static void test_short_tables_are_refused(void)
{
	struct hsession *hs = NULL;

	board_reset();
	tables_short = true;
	open_may_fail = true;
	hs = open_session(1u, 128u, 64u, 8u, 0u);
	CHECK(hs == NULL);
	CHECK(dtv_hevc_life(&E) == DTV_HEVC_COLD);
	CHECK(count_op('r', 0u) == 0u && count_op('w', 0u) == 0u && B.nlog == 0u);
	CHECK(live_sessions == 0u && live_buffers == 8u);
	CHECK(dtv_hevc_session_table_count(0x90000u) == 1u); /* what a 128x64 session needs: one */
}

int main(void)
{
	leaves = calloc(RAM_LEAVES, sizeof *leaves);
	if (leaves == NULL) {
		printf("no memory for the fake RAM\n");
		return 2;
	}
	test_query_before_any_open();
	test_start_exact_order();
	test_start_checks_wrong_in_turn();
	test_clock_refuses();
	test_health_refuses_the_start();
	test_tables_refused();
	test_pictures();
	test_two_sessions_in_turn();
	test_stream_error_early_end();
	test_interrupt_wrong_missing_double_foreign();
	test_fault_page_written();
	test_reference_to_failed_frame();
	test_heat_refuses_job();
	test_scattered_buffers();
	test_close_with_queued_jobs();
	test_client_ends_while_its_job_runs();
	test_accept_refuses_every_bad_field();
	test_call_shapes();
	test_open_check_and_submit_checks();
	test_fifo_one_word_changed();
	test_results_history();
	test_death_under_a_select_keeps_both();
	test_a_buffer_no_leaf_starts_at();
	test_short_tables_are_refused();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
