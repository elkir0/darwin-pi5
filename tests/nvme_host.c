/*
 * A fake NVMe controller and a strict model of the memory it sees, for a test of
 * kexts/DtvGraphics/dtv_nvme.c on the host.  Built and run by tests/test_nvme.py, which
 * compiles this file with dtv_nvme.c included, under ASan and UBSan.
 *
 * The controller answers the registers the core uses, with the semantics the NVM Express Base
 * Specification gives them, and it is strict on purpose: what a real controller refuses, or
 * what would be a bug in a driver, fails the test.
 *   - the doorbells: rung only for a queue that exists and while the controller is enabled,
 *     with a tail that moved by exactly the number of entries written since the last ring and
 *     never so far that the queue is full;
 *   - an entry of a submission queue is rewritten only after the controller acknowledged its
 *     previous command's completion (a command is never reused before its completion);
 *   - memory: the CPU's view and the device's view of every buffer are separate.  The device
 *     reads only what the CPU cleaned, and a read of memory the CPU had written and not
 *     cleaned fails the test; what the device writes spoils the CPU's view until it is
 *     invalidated, so the CPU sees garbage if it reads too early;
 *   - the PRP lists are walked exactly as the specification says: PRP1, then PRP2, a page or
 *     a list that does not cross a page boundary, of page-aligned entries naming real memory;
 *   - the completion queue: its phase bit, one entry per command, never more than the queue
 *     holds, and the head doorbell moved only past entries the controller posted;
 *   - a command past the end of the namespace or over MDTS is refused as the specification
 *     says, and fails the test too: the core must not have sent it;
 *   - the configuration and the queue bases are written only while the controller is
 *     disabled.
 *
 * The bus addresses the core is given are offsets into a flat bus space of the fake's, from
 * which each buffer is found again: a PRP out of every buffer is refused.
 *
 * The clock is the fake's: every delay moves it, and the commands due complete then.  Every
 * check prints one line on failure; the last line is "N checks, F failed".
 */

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dtv_nvme.c"

#define FAKE_REG_BYTES 0x4000u	 /* BAR0: the registers, then the doorbells */
#define FAKE_MAX_BUFS 160u
#define FAKE_MAX_CMDS 256u	 /* what the controller holds at once, all queues */
#define FAKE_SPOIL 0xa5u	 /* what spoils the CPU's view of a device write */
#define FAKE_LOG_SIZE (64u * 1024u)
#define FAKE_IO_ENTRIES 64u
#define FAKE_NO_CID 0xffffu
#define FAKE_DISK_BLOCKS 65536u /* 32 MiB in 512-byte blocks */
#define F_PAGE 4096u

#define F_LO32(v) ((uint32_t)((v) & 0xffffffffu))
#define F_HI32(v) ((uint32_t)((v) >> 32))

static unsigned int checks;
static unsigned int failures;

/* ONCS of a common controller: Write Zeroes and Dataset Management; it says nothing of Flush, which
 * every controller has. */
#define FAKE_ONCS 0x000cu

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

static void fake_strict(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void fake_strict(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	failures++;
	printf("FAIL (strict) ");
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
}

/* ---- The memory the bus reaches -------------------------------------------------------------- */

/*
 * One buffer on the bus: the CPU's view (`cpu`) and the device's (`ram').  The core owns some
 * (allocated through dma_alloc) and the tests own others (the buffers of requests).
 */
struct fake_buf {
	uint8_t *cpu;
	uint8_t *ram;
	uint64_t bus;
	uint64_t len;
	bool owned;    /* allocated through dma_alloc */
	bool request;  /* the buffer of a request */
	char name[24];
};

/* One command the controller holds. */
struct fake_cmd {
	bool used;
	uint8_t opc;
	uint16_t cid;
	uint32_t qid;
	uint32_t nsid;
	uint64_t prp1, prp2;
	uint32_t cdw10, cdw11, cdw12;
	uint64_t due;		/* the fake time of its completion */
	bool never;		/* it never completes, whatever is done to it */
	bool fails;		/* it completes with an error */
	uint32_t fail_status;	/* the status word it completes with instead of success */
	uint64_t latency;	/* its own latency, when scripted */
	bool has_latency;
	uint32_t sq_slot;	/* the submission entry it was fetched from */
	uint32_t dw0;		/* the result its completion carries */
};

struct fake {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	uint32_t regs[FAKE_REG_BYTES / 4u];
	struct fake_buf bufs[FAKE_MAX_BUFS];
	uint32_t nbufs;
	uint64_t next_bus;

	/* What the controller is. */
	uint64_t cap;
	uint32_t version;
	bool no_nvm_css;
	uint32_t mdts;
	uint8_t vwc;
	uint16_t oncs;
	bool wce; /* the state of the volatile write cache, as a feature */
	uint32_t rtd3e;
	uint64_t nsze;
	uint32_t dstrd_code; /* CAP.DSTRD: the doorbell stride is 4 << this */
	uint32_t cap_mqes;   /* CAP.MQES */
	uint8_t cap_mpsmin;  /* CAP.MPSMIN and MPSMAX: the page sizes the controller takes */
	uint8_t cap_mpsmax;
	bool cap_no_css;	   /* CAP.CSS without the NVM command set */
	uint8_t flbas_bad;	/* a FLBAS past the namespace's formats, when not 0 */
	uint8_t id_ctrl[F_PAGE];
	uint8_t id_ns[F_PAGE];

	/* The queues, as the controller has them. */
	bool enabled;
	uint32_t cc;
	uint32_t csts;
	uint32_t intmask;
	uint32_t aqa_sq, aqa_cq;
	uint64_t asq, acq;
	uint64_t io_sq, io_cq;
	bool io_cq_created, io_sq_created;
	uint32_t sq_tail[2]; /* the doorbells' values */
	uint32_t cq_head[2];
	uint32_t sq_head[2]; /* what the controller consumed */
	uint32_t cq_tail[2]; /* what the controller posted */
	uint32_t phase[2];   /* the phase bit of the entries posted next */
	uint32_t posted[2];  /* entries posted and not acknowledged */
	bool entry_busy[2][FAKE_IO_ENTRIES]; /* fetched, its completion not acknowledged */
	/* Each completion entry posted on a queue remembers the submission entry of its
	 * command: acknowledging the entry frees that submission entry. */
	uint32_t cqe_sq_slot[2][FAKE_IO_ENTRIES]; /* the admin CQ holds fewer */
	uint32_t sq_head_ack[2]; /* the controller's head as of the last acknowledgement */
	/* The entries of each submission queue made visible (cleaned) since its last ring:
	 * what the tail doorbell must move by. */
	uint32_t visible[2];
	bool entry_visible[2][FAKE_IO_ENTRIES];

	/* Scripting the controller's health. */
	bool never_ready;   /* RDY never comes when the controller is enabled */
	bool never_unready; /* RDY never goes when it is disabled */
	uint64_t ready_at;  /* the fake time RDY comes */
	uint64_t unready_at; /* the fake time RDY goes */
	uint64_t ready_delay_us;
	bool gone;
	uint64_t fatal_at; /* the fake time it goes to fatal status */
	bool fatal_armed;
	bool refuse_aborts;
	bool fail_reset;    /* a reset leaves it disabled for good */
	bool no_feature_vwc;
	bool admin_hangs;   /* every admin command hangs */
	bool master_off;    /* its bus mastering was cut: it reaches no memory */
	uint32_t masters_off;

	/* Scripting the commands. */
	uint32_t latency_us;
	bool out_of_order;
	uint64_t stuck_lba; /* the command at this lba never completes: 0xffff... is none */
	bool stuck_armed;
	bool stuck_always_lba;	 /* every command at this lba is stuck, not the first alone */
	bool stuck_survives_abort; /* an abort does not reach the stuck command */
	uint64_t fail_lba;  /* the command at this lba completes with an error, once */
	bool fail_armed;
	bool fail_always;
	uint32_t fail_status;

	struct fake_cmd cmds[FAKE_MAX_CMDS];

	/* What happened. */
	uint64_t clock_us;
	bool clock_stands; /* no time passes, however long this machine takes */
	uint64_t commands, commands_before;
	uint64_t reads, writes, flushes, aborts, identifies, features;
	uint64_t create_cq, create_sq, bad;
	uint64_t max_bytes;
	uint64_t dirty_reads;
	uint64_t flush_count;

	/* The medium and the volatile write cache. */
	uint8_t *disk;
	uint8_t *cache;
	bool *cache_dirty;

	/* What the thread did. */
	uint64_t sleeps, idle_sleeps, max_sleep_busy, spins, wakes, wakes_lost;
	bool asleep;
	uint64_t seq_at_sleep;
	int core_lock_depth;
	pthread_t core_lock_owner;
	uint64_t sleeps_with_lock, delays_with_lock_over, sleeps_not_busy;
	uint64_t stale_sleeps; /* sleeps entered with a request come since the look */
	bool asleep_wake_pending;
	bool trace_regs;
	uint64_t clean_bytes, invalidate_bytes;
	char log_text[FAKE_LOG_SIZE];
	bool stop_thread;
	pthread_t thread;
	int thread_running;
	struct dtv_nvme_req thread_reqs[FAKE_IO_ENTRIES];

	/* Scripting the sleep gate: pause the completion thread at the top of sleep_us, after
	 * its look and before its sleep, and note when its reads of the core's state are done. */
	bool gate_armed;
	bool gate_held;
	bool gate_open;
	pthread_cond_t gate_cond;
	bool post_read_armed;
	bool post_read_done;
	pthread_cond_t post_read_cond;
};

static struct fake g;

/* ---- Helpers ------------------------------------------------------------------------------- */

static struct fake_buf *buf_of_bus(uint64_t bus)
{
	uint32_t i;

	for (i = 0u; i < g.nbufs; i++) {
		if (bus >= g.bufs[i].bus && bus < g.bufs[i].bus + g.bufs[i].len) {
			return &g.bufs[i];
		}
	}
	return NULL;
}

/* The buffer a bus address is in and the offset in it. */
static bool buf_at(uint64_t bus, struct fake_buf **buf, uint64_t *off)
{
	struct fake_buf *b = buf_of_bus(bus);

	if (b == NULL) {
		return false;
	}
	*buf = b;
	*off = bus - b->bus;
	return true;
}

static struct fake_buf *buf_of_va(const void *va)
{
	uint32_t i;

	for (i = 0u; i < g.nbufs; i++) {
		struct fake_buf *b = &g.bufs[i];

		if ((const uint8_t *)va >= b->cpu && (const uint8_t *)va < b->cpu + b->len) {
			return b;
		}
	}
	return NULL;
}

static struct fake_buf *fake_add_buf(const char *name, uint64_t len, bool owned, bool request)
{
	struct fake_buf *b;

	if (g.nbufs >= FAKE_MAX_BUFS) {
		fake_strict("too many buffers on the bus");
		return NULL;
	}
	b = &g.bufs[g.nbufs];
	memset(b, 0, sizeof(*b));
	b->cpu = (uint8_t *)calloc(1, len);
	b->ram = (uint8_t *)calloc(1, len);
	if (b->cpu == NULL || b->ram == NULL) {
		fake_strict("out of memory");
		exit(2);
	}
	b->len = len;
	b->bus = g.next_bus;
	g.next_bus += (len + F_PAGE - 1u) & ~(uint64_t)(F_PAGE - 1u);
	b->owned = owned;
	b->request = request;
	snprintf(b->name, sizeof(b->name), "%s", name);
	g.nbufs++;
	return b;
}

static void fake_remove_buf(struct fake_buf *b)
{
	uint32_t i;

	for (i = 0u; i < g.nbufs; i++) {
		if (&g.bufs[i] == b) {
			free(b->cpu);
			free(b->ram);
			memset(b, 0, sizeof(*b));
			for (; i + 1u < g.nbufs; i++) {
				g.bufs[i] = g.bufs[i + 1u];
			}
			g.nbufs--;
			return;
		}
	}
}

static uint32_t queue_entries(uint32_t qid)
{
	if (qid == 0u) {
		return g.aqa_sq + 1u;
	}
	return FAKE_IO_ENTRIES;
}

/* The stride of the doorbells, in bytes. */
static uint32_t db_stride(void)
{
	return 4u << (int)((g.cap >> 32) & 0xfu);
}

/*
 * A doorbell offset: 1 for the tail of the submission queue *qid, 2 for the head of the
 * completion queue *qid, 0 for no doorbell.
 */
static int db_of(uint32_t off, uint32_t *qid)
{
	uint32_t s = db_stride();
	uint32_t i;

	for (i = 0u; i < 2u; i++) {
		if (off == 0x1000u + (2u * i) * s) {
			*qid = i;
			return 1;
		}
		if (off == 0x1000u + (2u * i + 1u) * s) {
			*qid = i;
			return 2;
		}
	}
	return 0;
}

/* The submission entry `slot' of a queue, in the device's view. */
static uint8_t *sqe_of(uint32_t qid, uint32_t slot)
{
	struct fake_buf *b = buf_of_bus(qid == 0u ? g.asq : g.io_sq);
	uint8_t *e;

	if (b == NULL) {
		fake_strict("no submission queue %u", qid);
		return NULL;
	}
	e = b->ram + (uint64_t)slot * DTV_NVME_SQE_BYTES;
	/* The CPU's view of the entry is spoiled once the controller read it: the CPU must clean
	 * an entry again before the next command is put in it. */
	memset(b->cpu + (uint64_t)slot * DTV_NVME_SQE_BYTES, FAKE_SPOIL, DTV_NVME_SQE_BYTES);
	return e;
}

static uint8_t *cqe_of(uint32_t qid, uint32_t slot)
{
	struct fake_buf *b = buf_of_bus(qid == 0u ? g.acq : g.io_cq);

	if (b == NULL) {
		fake_strict("no completion queue %u", qid);
		return NULL;
	}
	return b->ram + (uint64_t)slot * DTV_NVME_CQE_BYTES;
}

/* The CPU's view of a completion entry is spoiled with the entry. */
static void spoil_cqe(uint32_t qid, uint32_t slot)
{
	struct fake_buf *b = buf_of_bus(qid == 0u ? g.acq : g.io_cq);

	if (b == NULL) {
		return;
	}
	memset(b->cpu + (uint64_t)slot * DTV_NVME_CQE_BYTES, FAKE_SPOIL, DTV_NVME_CQE_BYTES);
}

static uint64_t get64_(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
	       ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static void fake_flush_cache(void)
{
	uint64_t i;

	for (i = 0u; i < FAKE_DISK_BLOCKS; i++) {
		if (g.cache_dirty[i]) {
			memcpy(g.disk + i * 512u, g.cache + i * 512u, 512u);
			g.cache_dirty[i] = false;
		}
	}
	g.flush_count++;
}

/* ---- The PRP walk (N/figure 17), as strict as the specification ---------------------------- */

/*
 * Walk the PRPs of a command of `bytes' and move its data: the device reads the data of a
 * write, writes the data of a read.  Every entry is checked as a controller checks it, and
 * what the device reads must have been cleaned by the CPU since its last write.
 * Returns false when something was refused (the command then fails, as it would on the
 * controller, and the test is failed too).
 */
static bool prp_move(struct fake_cmd *c, uint64_t bytes, uint64_t byte_at, bool is_write)
{
	struct fake_buf *b;
	uint64_t off;
	uint64_t left = bytes;
	const uint8_t *list = NULL; /* the list page, in the device's view */
	struct fake_buf *lb = NULL;
	uint32_t list_i = 0u;
	uint32_t list_in_page = 0u;
	uint64_t entry_addr = c->prp1;
	bool in_list = false;

	if (bytes == 0u) {
		return true;
	}
	if ((c->prp1 & 3u) != 0u) {
		fake_strict("PRP1 0x%llx is not 4-byte aligned", (unsigned long long)c->prp1);
		return false;
	}
	for (;;) {
		uint64_t page_left, take;

		/* Find the entry: the page it is in, and where in it. */
		if (!buf_at(entry_addr, &b, &off)) {
			fake_strict("a PRP entry 0x%llx names no memory on the bus",
				    (unsigned long long)entry_addr);
			return false;
		}
		if ((entry_addr & 3u) != 0u) {
			fake_strict("a PRP entry 0x%llx is not 4-byte aligned",
				(unsigned long long)entry_addr);
			return false;
		}
		if (in_list && (entry_addr & (F_PAGE - 1u)) != 0u) {
			fake_strict("a PRP list entry 0x%llx is not page aligned",
				(unsigned long long)entry_addr);
			return false;
		}
		/* What the entry may cover: to the end of its page, no more. */
		page_left = F_PAGE - (entry_addr & (F_PAGE - 1u));
		take = page_left < left ? page_left : left;
		if (take > b->len - off) {
			/* The entry's page runs past the end of its buffer: the specification's
			 * entries are whole pages of memory, so this is a wrong address. */
			fake_strict("a PRP entry's page runs past its buffer (%s + 0x%llx of 0x%llx, "
				    "entry 0x%llx, %llu bytes into the command)",
				    b->name, (unsigned long long)off, (unsigned long long)b->len,
				    (unsigned long long)entry_addr,
				    (unsigned long long)(bytes - left));
			return false;
		}
		if (is_write) {
			/* The device reads: only what the CPU cleaned is in its view.  A byte
			 * that differs was written and not cleaned. */
			uint64_t j, run = 0u;

			for (j = 0u; j < take; j++) {
				if (b->cpu[off + j] != b->ram[off + j]) {
					g.dirty_reads++;
					run++;
				}
			}
			if (run != 0u) {
				fake_strict("the controller read %llu bytes the CPU had not cleaned "
					    "(%s + 0x%llx, %llu bytes into a write at lba %llu)",
					    (unsigned long long)run, b->name,
					    (unsigned long long)off, (unsigned long long)(bytes - left),
					    (unsigned long long)(byte_at / 512u));
				return false;
			}
			memcpy(g.cache + byte_at, b->ram + off, take);
			{
				uint64_t blk;

				for (blk = byte_at / 512u; blk < (byte_at + take + 511u) / 512u; blk++) {
					if (blk >= FAKE_DISK_BLOCKS) {
						continue;
					}
					if (g.wce) {
						/* The volatile write cache is on: the data waits there for a
						 * flush or the shutdown. */
						g.cache_dirty[blk] = true;
					} else {
						/* Off: every write reaches the medium before it completes. */
						memcpy(g.disk + blk * 512u, g.cache + blk * 512u, 512u);
						g.cache_dirty[blk] = false;
					}
				}
			}
		} else {
			/* The device writes its view, and the CPU's view is spoiled until the CPU
			 * invalidates it. */
			memcpy(b->ram + off, g.cache + byte_at, take);
			memset(b->cpu + off, FAKE_SPOIL, take);
		}
		left -= take;
		byte_at += take;
		if (left == 0u) {
			return true;
		}
		/* The next entry. */
		if (!in_list) {
			if (c->prp2 == 0u) {
				fake_strict("PRP2 is 0 with %llu bytes still to move",
					    (unsigned long long)left);
				return false;
			}
			/* The rest fits in PRP2's page: PRP2 is a page of data.  Else PRP2 is a
			 * list.  A list is page aligned; a data page need not be (it ends on a
			 * page boundary, as the first entry made the offset even). */
			if (left <= F_PAGE - (c->prp2 & (F_PAGE - 1u))) {
				entry_addr = c->prp2;
				continue;
			}
			if (!buf_at(c->prp2, &lb, &off)) {
				fake_strict("PRP2 0x%llx names no memory on the bus",
					    (unsigned long long)c->prp2);
				return false;
			}
			if ((c->prp2 & 7u) != 0u) {
				fake_strict("the PRP list at 0x%llx is not 8-byte aligned",
					    (unsigned long long)c->prp2);
				return false;
			}
			/* A list does not cross a page boundary: its entries all fit in its page.
			 * The list needs one entry per page still to move, at most. */
			if (off % F_PAGE + ((left + F_PAGE - 1u) / F_PAGE) * 8u > F_PAGE) {
				fake_strict("the PRP list at 0x%llx crosses a page boundary",
					    (unsigned long long)c->prp2);
				return false;
			}
			list = lb->ram + off;
			/* The list is the CPU's writing: cleaned before the doorbell, like the rest. */
			{
				uint64_t need = ((left + F_PAGE - 1u) / F_PAGE) * 8u;
				uint64_t j, dirty = 0u;

				for (j = 0u; j < need; j++) {
					if (lb->cpu[off + j] != lb->ram[off + j]) {
						dirty++;
					}
				}
				if (dirty != 0u) {
					g.dirty_reads++;
					fake_strict("the controller read a PRP list the CPU had not "
						    "cleaned (%s + 0x%llx)",
					    lb->name, (unsigned long long)off);
					return false;
				}
			}
			in_list = true;
			list_i = 0u;
			/* The list lives in one page: as many entries as fit from its offset. */
			list_in_page = (uint32_t)((F_PAGE - (c->prp2 & (F_PAGE - 1u))) / 8u);
		}
		if (list_i >= list_in_page) {
			fake_strict("the PRP list ran out of entries with %llu bytes to move",
				    (unsigned long long)left);
			return false;
		}
		entry_addr = get64_(list + (uint64_t)list_i * 8u);
		if (entry_addr == 0u) {
			fake_strict("a PRP list entry is 0");
			return false;
		}
		list_i++;
	}
}

/* ---- Commands ------------------------------------------------------------------------------ */

/* A command is done with: post its completion on its queue. */
static void finish_cmd(struct fake_cmd *c, uint32_t status, uint32_t dw0)
{
	uint32_t q = c->qid;
	uint32_t cq_entries = q == 0u ? g.aqa_cq + 1u : FAKE_IO_ENTRIES;
	uint8_t *cqe;
	uint32_t slot;

	if (g.posted[q] + 1u > cq_entries - 1u) {
		fake_strict("the completion queue %u would overflow", q);
		return;
	}
	/* The submission head the entry carries: what the controller consumed. */
	slot = g.cq_tail[q] % cq_entries;
	cqe = cqe_of(q, slot);
	if (cqe == NULL) {
		return;
	}
	memset(cqe, 0, DTV_NVME_CQE_BYTES);
	cqe[0] = (uint8_t)dw0;
	cqe[1] = (uint8_t)(dw0 >> 8);
	cqe[2] = (uint8_t)(dw0 >> 16);
	cqe[3] = (uint8_t)(dw0 >> 24);
	cqe[DTV_NVME_CQE_SQ_HEAD] = (uint8_t)(g.sq_head[q] & 0xffu);
	cqe[DTV_NVME_CQE_SQ_HEAD + 1u] = (uint8_t)(g.sq_head[q] >> 8);
	cqe[DTV_NVME_CQE_SQ_ID] = (uint8_t)(q & 0xffu);
	cqe[DTV_NVME_CQE_SQ_ID + 1u] = (uint8_t)(q >> 8);
	cqe[DTV_NVME_CQE_CID] = (uint8_t)(c->cid & 0xffu);
	cqe[DTV_NVME_CQE_CID + 1u] = (uint8_t)(c->cid >> 8);
	cqe[DTV_NVME_CQE_STATUS] = (uint8_t)(status & 0xffu);
	cqe[DTV_NVME_CQE_STATUS + 1u] = (uint8_t)(status >> 8);
	if (g.phase[q] != 0u) {
		cqe[DTV_NVME_CQE_STATUS] |= 1u;
	}
	/* The device wrote the entry: the CPU's view of it is spoiled until invalidated. */
	spoil_cqe(q, slot);
	g.cqe_sq_slot[q][slot] = c->sq_slot;
	g.cq_tail[q]++;
	g.posted[q]++;
	if (g.cq_tail[q] % cq_entries == 0u) {
		g.phase[q] ^= 1u;
	}
	c->used = false;
}

static struct fake_cmd *cmd_alloc(void)
{
	uint32_t i;

	for (i = 0u; i < FAKE_MAX_CMDS; i++) {
		if (!g.cmds[i].used) {
			memset(&g.cmds[i], 0, sizeof(g.cmds[i]));
			return &g.cmds[i];
		}
	}
	fake_strict("the controller holds too many commands");
	return NULL;
}

/* Execute a command now, as a controller does when it fetches an entry. */
static void execute_cmd(struct fake_cmd *c)
{
	uint32_t status = 0u;
	uint32_t dw0 = 0u;
	bool now = true;
	uint64_t latency = g.latency_us;

	if (c->qid == 0u) {
		switch (c->opc) {
	case DTV_NVME_OPC_IDENTIFY: {
		const uint8_t *page;
		uint64_t bytes = 0u;

		g.identifies++;
		if (c->cdw10 == DTV_NVME_CNS_CTRL) {
			page = g.id_ctrl;
			bytes = F_PAGE;
		} else if (c->cdw10 == DTV_NVME_CNS_NS && c->nsid == 1u) {
			page = g.id_ns;
			bytes = F_PAGE;
		} else {
			status = (0x2au << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* invalid CNS or nsid */
			break;
		}
		/* The device writes the page: the CPU's view is spoiled until invalidated. */
		{
			struct fake_buf *b;
			uint64_t off;

			if (!buf_at(c->prp1, &b, &off)) {
				fake_strict("the identify page 0x%llx names no memory",
					    (unsigned long long)c->prp1);
				status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
				break;
			}
			if (off + bytes > b->len) {
				fake_strict("the identify page runs past its buffer");
				status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
				break;
			}
			memcpy(b->ram + off, page, bytes);
			memset(b->cpu + off, FAKE_SPOIL, bytes);
		}
		break;
	}
	case DTV_NVME_OPC_CREATE_IO_CQ:
		g.create_cq++;
		if (g.io_cq_created || (c->cdw10 & 0xffffu) == 0u) {
			status = (0x01u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* invalid qid */
		} else if ((c->cdw10 >> 16) + 1u > FAKE_IO_ENTRIES) {
			status = (0x41u << 1); /* invalid queue size */
		} else if ((c->prp1 & (F_PAGE - 1u)) != 0u) {
			fake_strict("the I/O completion queue base is not page aligned");
			status = (0x41u << 1);
		} else {
			g.io_cq = c->prp1;
			g.io_cq_created = true;
			g.cq_tail[1] = 0u;
			g.cq_head[1] = 0u;
			g.posted[1] = 0u;
			g.phase[1] = 1u;
		}
		break;
	case DTV_NVME_OPC_CREATE_IO_SQ:
		g.create_sq++;
		if (g.io_sq_created || (c->cdw10 & 0xffffu) == 0u || (c->cdw10 >> 16) + 1u > FAKE_IO_ENTRIES) {
			status = (0x01u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
		} else if (!g.io_cq_created || ((c->cdw11 >> 16) & 0xffffu) != 1u) {
			status = (0x0bu << 1); /* the completion queue is not there */
		} else if ((c->prp1 & (F_PAGE - 1u)) != 0u) {
			fake_strict("the I/O submission queue base is not page aligned");
			status = (0x41u << 1);
		} else {
			g.io_sq = c->prp1;
			g.io_sq_created = true;
			g.sq_tail[1] = 0u;
			g.sq_head[1] = 0u;
			for (uint32_t i = 0u; i < FAKE_IO_ENTRIES; i++) {
				g.entry_busy[1][i] = false;
			}
		}
		break;
	case DTV_NVME_OPC_ABORT:
		g.aborts++;
		/* The command it names, on the queue it names: aborted, or not found. */
		{
			uint32_t sqid = (c->cdw10 >> 16) & 0xffffu;
			uint16_t cid = (uint16_t)(c->cdw10 & 0xffffu);
			uint32_t i;
			struct fake_cmd *victim = NULL;

			if (g.refuse_aborts) {
				status = (0x0fu << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* abort failed */
			} else {
				for (i = 0u; i < FAKE_MAX_CMDS; i++) {
					if (g.cmds[i].used && g.cmds[i].qid == sqid && g.cmds[i].cid == cid) {
						victim = &g.cmds[i];
					}
				}
				if (victim == NULL) {
					dw0 = 1u; /* the command id was not found */
				} else if (g.stuck_survives_abort && victim->never) {
					/* The abort does not reach it: "Abort Failed" is not a status of
					 * the admin command here; the command simply stays. */
					dw0 = 0u; /* aborted, the controller says */
				} else {
					/* It is aborted: its data did not land, and it completes with the
					 * status the specification gives it. */
					victim->never = false;
					finish_cmd(victim, DTV_NVME_SC_CMD_ABORTED << 1, 0u);
					dw0 = 0u; /* aborted */
				}
			}
		}
		break;
	case DTV_NVME_OPC_SET_FEATURES:
		g.features++;
		if ((c->cdw10 & 0xffu) == DTV_NVME_FID_VOLATILE_WC) {
			if ((g.vwc & 1u) == 0u || g.no_feature_vwc) {
				status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			} else {
				g.wce = (c->cdw11 & 1u) != 0u;
				dw0 = g.wce ? 1u : 0u;
			}
		} else if ((c->cdw10 & 0xffu) == DTV_NVME_FID_NUM_QUEUES) {
			dw0 = 0u; /* NCQ = 0, NSQ = 0: one queue pair */
		} else {
			status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
		}
		break;
	case DTV_NVME_OPC_GET_FEATURES:
		g.features++;
		if ((c->cdw10 & 0xffu) == DTV_NVME_FID_VOLATILE_WC) {
			if ((g.vwc & 1u) == 0u || g.no_feature_vwc) {
				status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			} else {
				dw0 = g.wce ? 1u : 0u;
			}
		} else {
			status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
		}
		break;
		default:
			fake_strict("an NVM opcode 0x%02x on the admin queue", c->opc);
			status = (0x01u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			break;
		}
	} else {
		switch (c->opc) {
	case DTV_NVME_OPC_READ:
	case DTV_NVME_OPC_WRITE: {
		uint64_t n = (uint64_t)(c->cdw12 & 0xffffu) + 1u;
		uint64_t lba = (uint64_t)c->cdw10 | ((uint64_t)c->cdw11 << 32);
		uint64_t bytes;

		if (c->opc == DTV_NVME_OPC_READ) {
			g.reads++;
		} else {
			g.writes++;
		}
		if (c->nsid != 1u || lba >= g.nsze || n > g.nsze - lba) {
			/* LBA out of range: what the specification says the controller answers. */
			fake_strict("a command past the namespace: nsid %u, lba %llu + %llu of %llu",
				    c->nsid, (unsigned long long)lba, (unsigned long long)n,
				    (unsigned long long)g.nsze);
			status = (0x80u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			break;
		}
		/* The namespace's block size: DS (a power of two) of its formatted LBA format. */
		bytes = n * (uint64_t)(1u << g.id_ns[DTV_NVME_ID_NS_LBAF + 2u]);
		if (bytes > g.max_bytes) {
			g.max_bytes = bytes;
		}
		if (g.mdts != 0u && bytes > ((uint64_t)F_PAGE << g.mdts)) {
			fake_strict("a command of %llu bytes over MDTS of %u pages",
				    (unsigned long long)bytes, g.mdts);
			status = (0x11u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* invalid field */
			break;
		}
		if (lba * (bytes / n) + bytes > FAKE_DISK_BLOCKS * 512u) {
			fake_strict("a command past the medium");
			status = (0x80u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			break;
		}
		if (!prp_move(c, bytes, lba * (bytes / n), c->opc == DTV_NVME_OPC_WRITE)) {
			status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* invalid field in PRP */
			break;
		}
		/* The script: a command that never completes (the first at its lba, or every one
		 * of them), one that fails. */
		if ((g.stuck_armed || g.stuck_always_lba) && lba == g.stuck_lba) {
			g.stuck_armed = false;
			c->never = true;
			now = false;
			latency = 0u;
			break;
		}
		if ((g.fail_armed || g.fail_always) && lba == g.fail_lba) {
			g.fail_armed = false;
			status = g.fail_status;
			/* The data moved: a failed write may have landed, a failed read is not
			 * to be trusted.  The medium is left as it is: the caller cannot use
			 * the data of a failed read anyway. */
			break;
		}
		break;
	}
	case DTV_NVME_OPC_FLUSH:
		g.flushes++;
		if (!prp_move(c, 0u, 0u, false)) {
			status = (0x02u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
		} else {
			fake_flush_cache();
		}
		break;
		default:
			fake_strict("an admin opcode 0x%02x on an I/O queue", c->opc);
			status = (0x01u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9);
			break;
		}
	}
	if (now) {
		if (status != 0u) {
			/* What was refused is refused at once. */
			latency = 0u;
		}
		if (g.admin_hangs && c->qid == 0u) {
			c->never = true;
			return;
		}
		if (latency != 0u) {
			c->due = g.clock_us + latency;
			c->dw0 = dw0; /* it completes with this when the clock comes there */
			return;
		}
		finish_cmd(c, status, dw0);
	}
}

/* ---- The clock and the controller's own work ------------------------------------------------- */

static void fake_tick(void)
{
	uint32_t i, pass;
	bool again;

	/* Ready transitions, a fatal status, a device that leaves. */
	if ((g.cc & DTV_NVME_CC_EN) != 0u && (g.csts & DTV_NVME_CSTS_RDY) == 0u && !g.never_ready) {
		if (g.clock_us >= g.ready_at) {
			g.csts |= DTV_NVME_CSTS_RDY;
		}
	}
	if ((g.cc & DTV_NVME_CC_EN) == 0u && (g.csts & DTV_NVME_CSTS_RDY) != 0u && !g.never_unready) {
		if (g.clock_us >= g.unready_at) {
			g.csts &= ~DTV_NVME_CSTS_RDY;
		}
	}
	if (g.fatal_armed && g.fatal_at != 0u && g.clock_us >= g.fatal_at && !g.gone) {
		g.csts |= DTV_NVME_CSTS_CFS;
	}
	/* The commands due: out of order when scripted, by passes. */
	for (pass = 0u; pass < FAKE_MAX_CMDS; pass++) {
		again = false;
		for (i = 0u; i < FAKE_MAX_CMDS; i++) {
			struct fake_cmd *c = &g.cmds[i];

			if (!c->used || c->never || c->due > g.clock_us || c->due == 0u) {
				continue;
			}
			if ((g.csts & DTV_NVME_CSTS_CFS) != 0u) {
				continue; /* nothing completes in fatal status */
			}
			if (g.out_of_order && (i & 1u) != (pass & 1u)) {
				continue; /* the odd ones first, then the even ones */
			}
			finish_cmd(c, c->fails ? c->fail_status : 0u, c->dw0);
			again = true;
		}
		if (g.out_of_order && pass < 2u) {
			/* two passes: the odd indexes, then the even ones */
			continue;
		}
		if (!again) {
			break;
		}
	}
}

static void advance(uint32_t us)
{
	if (!g.clock_stands) {
		g.clock_us += us;
	}
	fake_tick();
}

/*
 * Fetch what the submission queue `qid` holds beyond what was consumed: one entry at a
 * time, in order, with every check a controller makes.
 */
static void fetch_queue(uint32_t qid)
{
	uint32_t entries = queue_entries(qid);
	uint32_t guard = 0u;

	while (g.sq_head[qid] != g.sq_tail[qid] && guard++ < 2u * entries) {
		uint32_t slot = g.sq_head[qid];
		uint8_t *e;
		struct fake_cmd *c;
		uint16_t cid;
		uint8_t opc;

		/* An entry is read from the device's view: it must be clean, and it must not be
		 * the previous command of this entry (which the controller may still hold). */
		if (g.entry_busy[qid][slot]) {
			fake_strict("the submission entry %u of queue %u was reused before its "
				    "completion was acknowledged",
				    slot, qid);
		}
		{
			struct fake_buf *b = buf_of_bus(qid == 0u ? g.asq : g.io_sq);
			uint64_t off = (uint64_t)slot * DTV_NVME_SQE_BYTES;
			uint64_t j, dirty = 0u;

			for (j = 0u; j < DTV_NVME_SQE_BYTES; j++) {
				if (b->cpu[off + j] != b->ram[off + j]) {
					dirty++;
				}
			}
			if (dirty != 0u) {
				g.dirty_reads++;
				fake_strict("the controller read a submission entry the CPU had not "
					    "cleaned (queue %u, entry %u)",
					    qid, slot);
			}
		}
		e = sqe_of(qid, slot);
		if (e == NULL) {
			return;
		}
		opc = e[DTV_NVME_SQE_OPC];
		cid = (uint16_t)(e[DTV_NVME_SQE_CID] | ((uint16_t)e[DTV_NVME_SQE_CID + 1u] << 8));
		g.commands++;
		g.entry_busy[qid][slot] = true;
		if (g.entry_visible[qid][slot]) {
			g.entry_visible[qid][slot] = false;
			if (g.visible[qid] > 0u) {
				g.visible[qid]--;
			}
		}
		g.sq_head[qid] = (g.sq_head[qid] + 1u) % entries;

		c = cmd_alloc();
		if (c == NULL) {
			return;
		}
		c->used = true;
		c->opc = opc;
		c->cid = cid;
		c->qid = qid;
		c->sq_slot = slot;
		c->nsid = (uint32_t)e[DTV_NVME_SQE_NSID] | ((uint32_t)e[DTV_NVME_SQE_NSID + 1u] << 8) |
			 ((uint32_t)e[DTV_NVME_SQE_NSID + 2u] << 16) |
			 ((uint32_t)e[DTV_NVME_SQE_NSID + 3u] << 24);
		c->prp1 = get64_(e + DTV_NVME_SQE_PRP1);
		c->prp2 = get64_(e + DTV_NVME_SQE_PRP2);
		c->cdw10 = (uint32_t)e[DTV_NVME_SQE_CDW10] | ((uint32_t)e[DTV_NVME_SQE_CDW10 + 1u] << 8) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW10 + 2u] << 16) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW10 + 3u] << 24);
		c->cdw11 = (uint32_t)e[DTV_NVME_SQE_CDW11] | ((uint32_t)e[DTV_NVME_SQE_CDW11 + 1u] << 8) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW11 + 2u] << 16) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW11 + 3u] << 24);
		c->cdw12 = (uint32_t)e[DTV_NVME_SQE_CDW12] | ((uint32_t)e[DTV_NVME_SQE_CDW12 + 1u] << 8) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW12 + 2u] << 16) |
			   ((uint32_t)e[DTV_NVME_SQE_CDW12 + 3u] << 24);
		if (qid == 1u && opc == DTV_NVME_OPC_READ + 100u) {
			fake_strict("an admin opcode on an I/O queue");
		}
		execute_cmd(c);
	}
}

/* ---- The ops -------------------------------------------------------------------------------- */

/*
 * The core's lock: its own mutex, as in the shell, separate from the fake's.  Held, it is
 * noted under the fake's mutex, so the ops that must not be called under it can tell.
 */
static pthread_mutex_t g_core_lock = PTHREAD_MUTEX_INITIALIZER;

static void fake_lock(void *ctx)
{
	pthread_mutex_lock(&g_core_lock);
	pthread_mutex_lock(&g.mutex);
	g.core_lock_owner = pthread_self();
	g.core_lock_depth++;
	pthread_mutex_unlock(&g.mutex);
	(void)ctx;
}

static void fake_unlock(void *ctx)
{
	pthread_mutex_lock(&g.mutex);
	if (g.core_lock_depth == 0 || !pthread_equal(g.core_lock_owner, pthread_self())) {
		fake_strict("the core's lock unlocked by a thread that holds it not");
	} else {
		g.core_lock_depth--;
	}
	pthread_mutex_unlock(&g.mutex);
	pthread_mutex_unlock(&g_core_lock);
	(void)ctx;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	if (us > 1000u) {
		fake_strict("a delay of %u us: more than a millisecond at a time", us);
	}
	if (us > 1000u && g.core_lock_depth != 0) {
		g.delays_with_lock_over++;
	}
	advance(us);
	pthread_mutex_unlock(&g.mutex);
}

static uint64_t fake_now_us(void *ctx)
{
	uint64_t t;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	t = g.clock_us;
	fake_tick();
	pthread_mutex_unlock(&g.mutex);
	return t;
}

static uint32_t fake_rd32(void *ctx, uint32_t off)
{
	uint32_t val = 0u;
	uint32_t qid;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	advance(1u);
	if (g.gone) {
		pthread_mutex_unlock(&g.mutex);
		return 0xffffffffu;
	}
	if ((off & 3u) != 0u || off >= FAKE_REG_BYTES) {
		fake_strict("register read at 0x%x: not aligned or out of BAR0", off);
		pthread_mutex_unlock(&g.mutex);
		return 0u;
	}
	if (off == DTV_NVME_CAP) {
		val = F_LO32(g.cap);
	} else if (off == DTV_NVME_CAP + 4u) {
		val = F_HI32(g.cap);
	} else if (off == DTV_NVME_VS) {
		val = g.version;
	} else if (off == DTV_NVME_CSTS) {
		val = g.csts;
	} else if (off == DTV_NVME_CC) {
		val = g.cc;
	} else if (off == DTV_NVME_INTMS) {
		val = g.intmask;
	} else if (off >= DTV_NVME_DBS) {
		(void)db_of(off, &qid);
		fake_strict("a read of the doorbells at 0x%x", off);
	} else {
		val = g.regs[off / 4u];
	}
	pthread_mutex_unlock(&g.mutex);
	return val;
}


/* ---- The doorbells and the registers' writes ---------------------------------------------- */

/* What the controller was given and did not consume yet, on queue `qid'. */
static uint32_t unfetched(uint32_t qid)
{
	return (g.sq_tail[qid] + queue_entries(qid) - g.sq_head[qid]) % queue_entries(qid);
}

/*
 * The head doorbell of a completion queue: the CPU took the entries up to `val'.  Each
 * entry taken frees the submission entry of the command it was posted for, so that the entry
 * can be written again; the fake fails the test if it was rewritten before.
 */
static void cq_doorbell(uint32_t qid, uint32_t val)
{
	uint32_t cq_entries = qid == 0u ? g.aqa_cq + 1u : FAKE_IO_ENTRIES;
	uint32_t taken = (val + cq_entries - g.cq_head[qid]) % cq_entries;
	uint32_t i;

	if (taken > g.posted[qid]) {
		fake_strict("the head doorbell of queue %u moves past what the controller posted: "
			    "%u taken, %u posted",
			    qid, taken, g.posted[qid]);
		return;
	}
	for (i = 0u; i < taken; i++) {
		uint32_t slot = (g.cq_head[qid] + i) % cq_entries;
		uint32_t sq_slot = g.cqe_sq_slot[qid][slot];

		if (sq_slot < FAKE_IO_ENTRIES) {
			g.entry_busy[qid][sq_slot] = false;
		}
		g.cqe_sq_slot[qid][slot] = FAKE_IO_ENTRIES;
	}
	g.posted[qid] -= taken;
	g.cq_head[qid] = val % cq_entries;
}

/* The tail doorbell of a submission queue: `val' entries are there to fetch. */
static void sq_doorbell(uint32_t qid, uint32_t val)
{
	uint32_t entries = queue_entries(qid);
	uint32_t moved;

	if (qid == 1u && !g.io_sq_created) {
		fake_strict("the tail doorbell of a submission queue that was not created");
		return;
	}
	moved = (val + entries - g.sq_tail[qid]) % entries;
	if (moved != g.visible[qid]) {
		fake_strict("the tail doorbell of queue %u jumps: %u after %u, with %u entries made "
			    "visible since the last ring",
			    qid, val, g.sq_tail[qid], g.visible[qid]);
	}
	if (moved != 0u && !g.entry_visible[qid][g.sq_tail[qid]]) {
		fake_strict("the tail doorbell of queue %u rings an entry the CPU did not make "
			    "visible (entry %u)",
			    qid, g.sq_tail[qid]);
	}
	/* One entry stays empty: full and empty are told apart (N/section 4.1).  What the
	 * controller has not consumed, plus what the ring adds, stays under the size. */
	if (unfetched(qid) + moved > entries - 1u) {
		fake_strict("the tail doorbell of queue %u passes the head: the queue would be full "
			    "(%u unfetched, %u more, %u entries)",
			    qid, unfetched(qid), moved, entries);
		return;
	}
	g.sq_tail[qid] = val % entries;
	/* The new entries are fetched, one at a time, in order. */
	fetch_queue(qid);
}

/*
 * A write of CC: the shutdown notification, then the enable bit.  The controller is strict
 * about what is written while it is enabled, and about what a reset clears.
 */
static void cc_write(uint32_t val)
{
	bool was = (g.cc & DTV_NVME_CC_EN) != 0u;
	bool now = (val & DTV_NVME_CC_EN) != 0u;
	uint32_t shn = (val & DTV_NVME_CC_SHN_MASK) >> DTV_NVME_CC_SHN_SHIFT;
	uint32_t i;

	/* While enabled, only EN and SHN may change (N/"Controller Configuration": the rest
	 * is defined only while EN is 0). */
	if (was && now &&
	    (val & ~(DTV_NVME_CC_EN | DTV_NVME_CC_SHN_MASK)) !=
		(g.cc & ~(DTV_NVME_CC_EN | DTV_NVME_CC_SHN_MASK))) {
		fake_strict("CC changed in more than EN and SHN while the controller is enabled");
	}
	if (!was && !now && shn != 0u) {
		fake_strict("a shutdown notification with the controller disabled");
	}
	if (was && shn == 1u) {
		/* The normal shutdown notification: the controller flushes its volatile state and
		 * answers SHST = 10b (N/"Shutdown Notification"). */
		fake_flush_cache();
		g.csts = (g.csts & ~DTV_NVME_CSTS_SHST_MASK) | DTV_NVME_CSTS_SHST_CMPLT;
		g.cc = val;
		return;
	}
	if (was == now) {
		g.cc = val;
		return;
	}
	if (!was && now) {
		/* Enabled: the admin pair must be programmed, and the controller comes ready. */
		if ((g.asq & (F_PAGE - 1u)) != 0u || (g.acq & (F_PAGE - 1u)) != 0u || g.asq == 0u ||
		    g.acq == 0u) {
			fake_strict("the controller enabled before its admin queues were programmed, or "
				    "not page aligned");
		}
		if (g.aqa_cq + 1u > 32u || g.aqa_sq + 1u > 32u) {
			fake_strict("the admin queues are larger than this controller's");
		}
		for (i = 0u; i < FAKE_MAX_CMDS; i++) {
			g.cmds[i].used = false;
		}
		g.sq_head[0] = g.sq_tail[0] = 0u;
		g.cq_head[0] = g.cq_tail[0] = 0u;
		g.posted[0] = 0u;
		g.phase[0] = 1u;
		g.sq_head_ack[0] = 0u;
		for (i = 0u; i < FAKE_IO_ENTRIES; i++) {
			g.entry_busy[0][i] = false;
			g.cqe_sq_slot[0][i] = FAKE_IO_ENTRIES;
		}
		g.csts &= ~DTV_NVME_CSTS_SHST_MASK;
		g.csts &= ~DTV_NVME_CSTS_CFS;
		g.ready_at = g.clock_us + g.ready_delay_us;
		if (g.fail_reset) {
			/* Scripted: it never comes ready again. */
			g.never_ready = true;
		}
	} else {
		/* Disabled: a reset.  The I/O queues are gone, and every command it held -- unless it
		 * does not stop (never_unready): then it still has them, and their buffers.  Until
		 * now it was walking their entries and their PRP lists: nobody may have cleared them. */
		for (i = 0u; i < FAKE_MAX_CMDS; i++) {
			struct fake_cmd *c = &g.cmds[i];

			if (c->used && c->qid == 1u && c->opc != DTV_NVME_OPC_FLUSH) {
				struct fake_buf *q = buf_of_bus(g.io_sq);

				if (q != NULL &&
				    get64_(q->ram + (uint64_t)c->sq_slot * DTV_NVME_SQE_BYTES +
					   DTV_NVME_SQE_PRP1) != c->prp1) {
					fake_strict("an entry was cleared while the controller held "
						    "its command");
				}
			}
			if (!g.never_unready) {
				c->used = false;
			}
		}
		g.io_cq_created = false;
		g.io_sq_created = false;
		g.visible[0] = g.visible[1] = 0u;
		memset(g.entry_visible, 0, sizeof(g.entry_visible));
		for (i = 0u; i < FAKE_IO_ENTRIES; i++) {
			g.entry_busy[1][i] = false;
		}
		g.cq_head[1] = g.cq_tail[1] = 0u;
		g.sq_head[1] = g.sq_tail[1] = 0u;
		g.sq_head_ack[1] = 0u;
		g.posted[1] = 0u;
		g.unready_at = g.clock_us + g.ready_delay_us;
	}
	g.cc = val;
}

static void fake_wr32(void *ctx, uint32_t off, uint32_t val)
{
	uint32_t qid;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	advance(1u);
	if (g.trace_regs && off < 0x1004u) {
		printf("   wr 0x%04x <- 0x%08x  (cc=%08x csts=%08x posted0=%u)\n", off, val, g.cc,
		       g.csts, g.posted[0]);
	}
	if (g.gone) {
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	if ((off & 3u) != 0u || off >= FAKE_REG_BYTES) {
		fake_strict("register write at 0x%x: not aligned or out of BAR0", off);
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	if (off >= DTV_NVME_DBS) {
		int kind = db_of(off, &qid);

		if (kind == 0) {
			fake_strict("a write at 0x%x: past the doorbells of the two queues", off);
		} else if ((g.cc & DTV_NVME_CC_EN) == 0u || (g.csts & DTV_NVME_CSTS_RDY) == 0u) {
			fake_strict("the doorbell at 0x%x rung while the controller is not ready", off);
		} else if (kind == 1) {
			sq_doorbell(qid, val);
		} else {
			cq_doorbell(qid, val);
		}
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	if (off == DTV_NVME_INTMS) {
		g.intmask |= val;
	} else if (off == DTV_NVME_CC) {
		cc_write(val);
	} else if (off == DTV_NVME_AQA) {
		if ((g.cc & DTV_NVME_CC_EN) != 0u) {
			fake_strict("AQA written while the controller is enabled");
		}
		g.aqa_sq = val & 0xffffu;
		g.aqa_cq = (val >> 16) & 0xffffu;
	} else if (off == DTV_NVME_ASQ || off == DTV_NVME_ASQ + 4u || off == DTV_NVME_ACQ ||
		   off == DTV_NVME_ACQ + 4u) {
		if ((g.cc & DTV_NVME_CC_EN) != 0u) {
			fake_strict("a queue base written while the controller is enabled");
		}
		/* A 64-bit base: the low word, then the high; the base is taken when the high
		 * word comes. */
		g.regs[off / 4u] = val;
		if (off == DTV_NVME_ASQ + 4u) {
			g.asq = (uint64_t)g.regs[DTV_NVME_ASQ / 4u] | ((uint64_t)val << 32);
			if (buf_of_bus(g.asq) == NULL) {
				fake_strict("the admin submission queue base 0x%llx names no memory",
					    (unsigned long long)g.asq);
			}
		} else if (off == DTV_NVME_ACQ + 4u) {
			g.acq = (uint64_t)g.regs[DTV_NVME_ACQ / 4u] | ((uint64_t)val << 32);
			if (buf_of_bus(g.acq) == NULL) {
				fake_strict("the admin completion queue base 0x%llx names no memory",
					    (unsigned long long)g.acq);
			}
		}
	} else {
		fake_strict("a write at 0x%x: a register this controller does not have", off);
	}
	pthread_mutex_unlock(&g.mutex);
}

/* ---- The memory ops ------------------------------------------------------------------------- */

static void *fake_dma_alloc(void *ctx, size_t size, uint64_t *bus)
{
	struct fake_buf *b;
	char name[24];

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	snprintf(name, sizeof(name), "dma%u", g.nbufs);
	b = fake_add_buf(name, size, true, false);
	if (b != NULL && bus != NULL) {
		*bus = b->bus;
	}
	pthread_mutex_unlock(&g.mutex);
	return b != NULL ? b->cpu : NULL;
}

static void fake_dma_free(void *ctx, void *va, size_t size)
{
	struct fake_buf *b;

	(void)ctx;
	(void)size;
	pthread_mutex_lock(&g.mutex);
	b = buf_of_va(va);
	if (b == NULL || !b->owned) {
		fake_strict("dma_free of memory dma_alloc did not give");
	} else {
		fake_remove_buf(b);
	}
	pthread_mutex_unlock(&g.mutex);
}

/*
 * clean: the CPU's writes of the range reach the device's view.  A submission entry made
 * visible counts for its doorbell.
 */
static void fake_clean(void *ctx, const void *va, size_t len)
{
	struct fake_buf *b;
	uint64_t off;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	b = buf_of_va(va);
	if (b == NULL || (const uint8_t *)va + len > b->cpu + b->len) {
		fake_strict("clean of memory that is not a whole buffer's range (%p, %zu)", va, len);
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	off = (uint64_t)((const uint8_t *)va - b->cpu);
	memcpy(b->ram + off, b->cpu + off, len);
	g.clean_bytes += len;
	/* A submission entry made visible: for the doorbell's count. */
	{
		uint32_t q;

		for (q = 0u; q < 2u; q++) {
			uint64_t base = q == 0u ? g.asq : g.io_sq;

			if (base != 0u && b->bus == base && len == DTV_NVME_SQE_BYTES &&
			    off % DTV_NVME_SQE_BYTES == 0u) {
				uint64_t i = off / DTV_NVME_SQE_BYTES;

				/* One entry made visible: a submission.  (A whole queue cleaned at
				 * once is the core starting the queue over, not a command.) */
				if (i < FAKE_IO_ENTRIES && !g.entry_visible[q][i]) {
					g.entry_visible[q][i] = true;
					g.visible[q]++;
				}
			}
		}
	}
	pthread_mutex_unlock(&g.mutex);
}

/*
 * invalidate: the device's writes of the range reach the CPU's view.  The controller's
 * completion entries are meant: an entry read before this shows the spoil pattern.
 */
static void fake_invalidate(void *ctx, const void *va, size_t len)
{
	struct fake_buf *b;
	uint64_t off;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	b = buf_of_va(va);
	if (b == NULL || (const uint8_t *)va + len > b->cpu + b->len) {
		fake_strict("invalidate of memory that is not a whole buffer's range (%p, %zu)", va,
			    len);
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	off = (uint64_t)((const uint8_t *)va - b->cpu);
	memcpy(b->cpu + off, b->ram + off, len);
	g.invalidate_bytes += len;
	pthread_mutex_unlock(&g.mutex);
}

/* ---- The thread's sleep and wake ----------------------------------------------------------- */

/* The core the fake serves: for its request counter, read under the mutex. */
static struct dtv_nvme *g_core;

/*
 * sleep_us: the completion thread's sleep.  us is UINT32_MAX when nothing is in flight (a
 * sleep only wake() ends) and at most a millisecond otherwise.  `seq` is the counter the
 * thread read before its last look: if a request came since, the thread must not sleep (its
 * wake is gone).  The fake fails the test on a sleep with the core's lock held, on a sleep
 * longer than a millisecond while a command is in flight, and on a sleep that outlives a
 * request submitted after the thread's look.  The fake clock moves by the sleep.
 */
static void fake_sleep_us(void *ctx, uint32_t us, uint64_t seq)
{
	bool fresh;
	bool in_flight;
	bool held;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	if (g.gate_armed) {
		/* A test pauses the thread here: after its look at the queues, before its
		 * sleep, holding no lock. */
		g.gate_armed = false;
		g.gate_held = true;
		pthread_cond_signal(&g.gate_cond);
		while (!g.gate_open) {
			pthread_cond_wait(&g.gate_cond, &g.mutex);
		}
		g.gate_held = false;
	}
	held = g.core_lock_depth != 0 && pthread_equal(g.core_lock_owner, pthread_self());
	if (held) {
		g.sleeps_with_lock++;
		fake_strict("sleep_us called with the core's lock held");
	}
	pthread_mutex_unlock(&g.mutex);
	/*
	 * The core moves its queue counters and its wake counter together, inside its own
	 * lock: a submit queues the request, then marks the command in flight, then bumps
	 * the counter, all under that lock.  Read them under the same lock.  Without it the
	 * checks below can see a submit half done -- a request queued with the counter not
	 * yet bumped -- and report a wake-up lost that cannot happen: the submitter still
	 * holds the lock, so its wake has not been sent yet, and the thread's own look,
	 * which takes the lock after `seq` was read, cannot have seen the queue empty while
	 * this submit held it.
	 */
	if (!held) {
		pthread_mutex_lock(&g_core_lock);
	}
	pthread_mutex_lock(&g.mutex);
	in_flight = g_core != NULL && (g_core->io_outstanding != 0u || g_core->ready_head != NULL);
	/* Fresh: no request was submitted since the thread's last look.  Then its wake, if
	 * any, is still to come, and the sleep is a real one. */
	fresh = g_core == NULL || g_core->wake_seq == seq;
	pthread_mutex_unlock(&g.mutex);
	if (!held) {
		pthread_mutex_unlock(&g_core_lock);
	}
	pthread_mutex_lock(&g.mutex);
	if (g.post_read_armed) {
		/* A test waits here for the reads above to have happened. */
		g.post_read_armed = false;
		g.post_read_done = true;
		pthread_cond_signal(&g.post_read_cond);
	}
	g.sleeps++;
	if (!fresh) {
		/* A request came since the look: its wake may be gone.  sleep_us() is told so
		 * by `seq` and must not wait for another: the clock barely moves. */
		g.stale_sleeps++;
		advance(1u);
		pthread_mutex_unlock(&g.mutex);
		return;
	}
	if (us == UINT32_MAX) {
		g.idle_sleeps++;
		if (in_flight) {
			/* Nothing would wake the thread before the caller's own period: a command
			 * in flight would wait for it. */
			fake_strict("the thread went to sleep indefinitely while a command is in "
				    "flight");
		}
		/* An idle sleep ends with a wake: the caller's period is not modelled, so the
		 * clock moves by a millisecond, as the caller's shortest period would. */
		advance(1000u);
	} else {
		if (us > DTV_NVME_SLEEP_MAX_US) {
			fake_strict("the thread asked to sleep %u us while a command is in flight", us);
		}
		if (us > g.max_sleep_busy) {
			g.max_sleep_busy = us;
		}
		advance(us);
	}
	pthread_mutex_unlock(&g.mutex);
}

/*
 * wake: ends the thread's sleep.  While the thread is not asleep, the wake is kept: a sleep
 * that follows it, with a counter older than the one the wake was given for, is a lost wake.
 */
static void fake_wake(void *ctx)
{
	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	g.wakes++;
	if (g.asleep) {
		/* The sleep ends at once: the clock barely moves. */
		g.clock_us += 1u;
	}
	pthread_mutex_unlock(&g.mutex);
}

static void fake_log(void *ctx, const char *fmt, ...)
{
	va_list ap;
	size_t used;

	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	used = strlen(g.log_text);
	if (used + 2u < sizeof(g.log_text)) {
		va_start(ap, fmt);
		vsnprintf(g.log_text + used, sizeof(g.log_text) - used - 1u, fmt, ap);
		va_end(ap);
	}
	pthread_mutex_unlock(&g.mutex);
}

static void fake_bus_master_off(void *ctx)
{
	(void)ctx;
	pthread_mutex_lock(&g.mutex);
	g.master_off = true;
	g.masters_off++;
	pthread_mutex_unlock(&g.mutex);
}

static const struct dtv_nvme_ops fake_ops = {
    fake_rd32,	fake_wr32, fake_dma_alloc, fake_dma_free, fake_clean, fake_invalidate,
    fake_delay_us, fake_now_us, fake_lock, fake_unlock, fake_sleep_us, fake_wake,
    fake_bus_master_off, fake_log,
};


/* ---- The buffer of a request --------------------------------------------------------------- */

/*
 * A request's buffer: a block of bus memory the test owns, whose data starts `align' bytes
 * into it, cut into runs that end at page boundaries (as the physical memory of a real
 * request is cut).  The CPU's view is what the caller of the core reads and writes; the
 * device's view is what the controller sees.
 */
struct host_buf {
	struct fake_buf *b;
	uint64_t align;  /* where the data starts in the block */
	uint64_t len;	   /* the data's length */
	uint64_t *cut;   /* the byte offsets, in the data, where the runs end */
	uint32_t ncuts;
};

/*
 * Make a buffer of `bytes' for a request, its data at `align' bytes into its first page, cut
 * at `runs' page boundaries spread over it.
 */
static void host_buf_make(struct host_buf *hb, uint64_t bytes, uint32_t runs, uint32_t align)
{
	uint64_t total = ((bytes + align + F_PAGE - 1u) & ~(uint64_t)(F_PAGE - 1u));
	uint32_t i;

	memset(hb, 0, sizeof(*hb));
	pthread_mutex_lock(&g.mutex);
	hb->b = fake_add_buf("request", total, false, true);
	pthread_mutex_unlock(&g.mutex);
	if (hb->b == NULL) {
		exit(2);
	}
	hb->align = align;
	hb->len = bytes;
	hb->cut = (uint64_t *)calloc((size_t)runs + 2u, sizeof(uint64_t));
	if (hb->cut == NULL) {
		exit(2);
	}
	/* As the physical segments of an IOMemoryDescriptor: every run but the first starts
	 * at a page boundary of the buffer's first page, so every run but the last ends on
	 * one. */
	for (i = 1u; i <= runs; i++) {
		uint64_t first_page = F_PAGE - align;
		uint64_t pages = (bytes > first_page ? bytes - first_page : 0u) / F_PAGE;
		uint64_t page = (pages * i) / (runs + 1u);
		uint64_t at = first_page + page * F_PAGE;

		if (at == 0u || at >= bytes) {
			continue;
		}
		if (hb->ncuts == 0u || at > hb->cut[hb->ncuts - 1u]) {
			hb->cut[hb->ncuts++] = at;
		}
	}
}

static void host_buf_free(struct host_buf *hb)
{
	if (hb->b != NULL) {
		pthread_mutex_lock(&g.mutex);
		fake_remove_buf(hb->b);
		pthread_mutex_unlock(&g.mutex);
		hb->b = NULL;
	}
	free(hb->cut);
	hb->cut = NULL;
}

/* The CPU's view of the data, to read and write as the core's caller does. */
static uint8_t *host_data(const struct host_buf *hb)
{
	return hb->b->cpu + hb->align;
}


/* ---- What a completed request tells the test -------------------------------------------------- */

struct host_req {
	struct host_buf *buf;
	struct dtv_nvme_req req;
	pthread_mutex_t mutex;
	uint32_t calls; /* how many times done() came: one, exactly */
	int status;
	uint64_t done_at; /* the fake time of the callback */
	bool done;
};

static void host_done(struct dtv_nvme_req *req, int status)
{
	struct host_req *h = (struct host_req *)req->cookie;
	uint32_t i;

	/* The buffer is its owner's again from here: no command of the controller may name it. */
	pthread_mutex_lock(&g.mutex);
	for (i = 0u; i < FAKE_MAX_CMDS && req->op != DTV_NVME_OP_FLUSH; i++) {
		const struct fake_cmd *c = &g.cmds[i];
		const struct fake_buf *b = h->buf->b;

		if (c->used && c->qid == 1u && c->opc != DTV_NVME_OPC_FLUSH && !g.master_off &&
		    c->prp1 >= b->bus && c->prp1 < b->bus + b->len) {
			fake_strict("a buffer was given back while the controller can reach it");
		}
	}
	pthread_mutex_unlock(&g.mutex);
	pthread_mutex_lock(&h->mutex);
	h->calls++;
	h->status = status;
	h->done = true;
	pthread_mutex_lock(&g.mutex);
	h->done_at = g.clock_us;
	pthread_mutex_unlock(&g.mutex);
	pthread_mutex_unlock(&h->mutex);
}

/* The run of the buffer at byte offset `off' of the data. */
static int host_seg(struct dtv_nvme_req *req, uint64_t off, struct dtv_nvme_seg *seg)
{
	struct host_buf *hb = ((struct host_req *)req->cookie)->buf;
	uint32_t i;
	uint64_t end = hb->len;

	if (off >= hb->len) {
		return DTV_NVME_EINVAL;
	}
	for (i = 0u; i < hb->ncuts; i++) {
		if (hb->cut[i] > off) {
			end = hb->cut[i];
			break;
		}
	}
	seg->bus = hb->b->bus + hb->align + off;
	seg->va = hb->b->cpu + hb->align + off;
	seg->len = end - off;
	return DTV_NVME_OK;
}

/* Fill a request for a buffer. */
static void host_req_fill(struct host_req *h, struct host_buf *hb, uint32_t op, uint64_t lba,
			  uint64_t nblocks)
{
	memset(&h->req, 0, sizeof(h->req));
	h->buf = hb;
	h->req.cookie = h;
	h->req.seg = host_seg;
	h->req.done = host_done;
	h->req.op = op;
	h->req.lba = lba;
	h->req.nblocks = nblocks;
}

/* ---- The fake's setup ------------------------------------------------------------------------ */

static uint32_t put32_(uint8_t *p, uint32_t off, uint32_t v)
{
	p[off] = (uint8_t)v;
	p[off + 1u] = (uint8_t)(v >> 8);
	p[off + 2u] = (uint8_t)(v >> 16);
	p[off + 3u] = (uint8_t)(v >> 24);
	return v;
}

/*
 * A fresh controller: the identify pages say what the test asked with g's scripting fields,
 * set by the test before this.  Every queue and every command is gone.
 */
static void fake_reset(uint32_t mdts, uint8_t vwc, uint16_t oncs, uint64_t nsze, uint8_t lbads)
{
	uint32_t i;

	pthread_mutex_lock(&g.mutex);
	for (i = 0u; i < FAKE_MAX_CMDS; i++) {
		g.cmds[i].used = false;
	}
	/* CAP: MQES, TO = 5 (2.5 s), the doorbell stride, the NVM command set, the page
	 * sizes (2^(12+n) bytes), as the test scripted them. */
	g.cap = (uint64_t)g.cap_mqes | ((uint64_t)g.dstrd_code << 32) | ((uint64_t)5u << 24) |
		(g.cap_no_css ? 0u : (1ull << 37)) | ((uint64_t)g.cap_mpsmin << 48) |
		((uint64_t)g.cap_mpsmax << 52);
	g.version = 0x00010400u;
	g.mdts = mdts;
	g.vwc = vwc;
	g.oncs = oncs;
	g.nsze = nsze;
	g.wce = (vwc & 1u) != 0u;
	memset(g.id_ctrl, 0, sizeof(g.id_ctrl));
	memset(g.id_ns, 0, sizeof(g.id_ns));
	g.id_ctrl[DTV_NVME_ID_CTRL_MDTS] = (uint8_t)g.mdts;
	put32_(g.id_ctrl, DTV_NVME_ID_CTRL_RTD3E, g.rtd3e);
	g.id_ctrl[DTV_NVME_ID_CTRL_SQES] = 0x66u;
	g.id_ctrl[DTV_NVME_ID_CTRL_CQES] = 0x54u;
	put32_(g.id_ctrl, DTV_NVME_ID_CTRL_NN, 1u);
	g.id_ctrl[DTV_NVME_ID_CTRL_VWC] = g.vwc;
	put32_(g.id_ctrl, DTV_NVME_ID_CTRL_ONCS, g.oncs);
	g.id_ns[DTV_NVME_ID_NS_NLBAF] = 0u;
	g.id_ns[DTV_NVME_ID_NS_FLBAS] = g.flbas_bad;
	g.id_ns[DTV_NVME_ID_NS_LBAF + 2u] = lbads;
	{
		uint64_t v = g.nsze;

		g.id_ns[0] = (uint8_t)v;
		g.id_ns[1] = (uint8_t)(v >> 8);
		g.id_ns[2] = (uint8_t)(v >> 16);
		g.id_ns[3] = (uint8_t)(v >> 24);
		g.id_ns[4] = (uint8_t)(v >> 32);
		g.id_ns[5] = (uint8_t)(v >> 40);
		g.id_ns[6] = (uint8_t)(v >> 48);
		g.id_ns[7] = (uint8_t)(v >> 56);
	}
	/* The queues, the health, the script. */
	g.asq = g.acq = g.io_sq = g.io_cq = 0u;
	g.aqa_sq = g.aqa_cq = 0u;
	g.cc = 0u;
	g.csts = 0u;
	g.intmask = 0u;
	g.enabled = false;
	g.io_cq_created = g.io_sq_created = false;
	memset(g.entry_busy, 0, sizeof(g.entry_busy));
	memset(g.entry_visible, 0, sizeof(g.entry_visible));
	memset(g.cqe_sq_slot, 0, sizeof(g.cqe_sq_slot));
	for (i = 0u; i < 2u; i++) {
		g.sq_tail[i] = g.sq_head[i] = g.sq_head_ack[i] = 0u;
		g.cq_head[i] = g.cq_tail[i] = g.posted[i] = 0u;
		g.phase[i] = 1u;
		g.visible[i] = 0u;
		for (uint32_t j = 0u; j < FAKE_IO_ENTRIES; j++) {
			g.cqe_sq_slot[i][j] = FAKE_IO_ENTRIES;
		}
	}
	g.never_ready = g.never_unready = false;
	g.master_off = false;
	g.gone = false;
	g.fatal_armed = false;
	g.fatal_at = 0u;
	g.refuse_aborts = false;
	g.fail_reset = false;
	g.no_feature_vwc = false;
	g.admin_hangs = false;
	g.out_of_order = false;
	g.stuck_armed = false;
	g.stuck_always_lba = false;
	g.stuck_survives_abort = false;
	g.fail_armed = false;
	g.fail_always = false;
	g.fail_status = 0u;
	g.latency_us = 20u;
	g.ready_delay_us = 2000u;
	/* The counters: every test counts from its own start. */
	g.commands = g.commands_before = 0u;
	g.reads = g.writes = g.flushes = g.aborts = g.identifies = g.features = 0u;
	g.create_cq = g.create_sq = 0u;
	g.max_bytes = 0u;
	g.dirty_reads = 0u;
	g.flush_count = 0u;
	g.sleeps = g.idle_sleeps = g.max_sleep_busy = 0u;
	g.spins = g.wakes = g.wakes_lost = g.stale_sleeps = 0u;
	g.sleeps_with_lock = g.delays_with_lock_over = g.sleeps_not_busy = 0u;
	g.gate_armed = false;
	g.gate_held = false;
	g.gate_open = false;
	g.post_read_armed = false;
	g.post_read_done = false;
	g.log_text[0] = '\0';
	pthread_mutex_unlock(&g.mutex);
}

/* ---- The scaffolding of the tests ----------------------------------------------------------- */

/* The core under test and its memory. */
static struct dtv_nvme g_n;
static struct host_req g_reqs[96];
static uint32_t g_nreqs;

/* Start the core over the fake: what a bring-up does. */
static int start_core(void)
{
	dtv_nvme_init(&g_n, &fake_ops, NULL);
	pthread_mutex_lock(&g.mutex);
	g_core = &g_n;
	pthread_mutex_unlock(&g.mutex);
	return dtv_nvme_start(&g_n);
}

static void *thread_main(void *arg)
{
	(void)arg;
	dtv_nvme_thread(&g_n);
	return NULL;
}

static void thread_start(void)
{
	pthread_mutex_lock(&g.mutex);
	g.stop_thread = false;
	pthread_mutex_unlock(&g.mutex);
	pthread_create(&g.thread, NULL, thread_main, NULL);
	g.thread_running = 1;
}

/* Stop the thread and wait for it: every request in flight is called back first. */
static void thread_join(void)
{
	dtv_nvme_stop(&g_n);
	pthread_join(g.thread, NULL);
	g.thread_running = 0;
}

/*
 * One turn of a wait of the test.  While the completion thread runs, the fake's clock is ITS clock: it
 * moves by the thread's own delays and sleeps.  A test that moved it too would spend a command's five
 * seconds before the thread was given the processor, and a busy machine failed two runs in three.
 */
static void wait_turn(void)
{
	if (g.thread_running) {
		usleep(50u);
	} else {
		fake_delay_us(NULL, 100u);
	}
}

/* Seconds of the real clock: what bounds a wait whatever the fake's clock does. */
static double wall(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Let the fake's clock run until `cond' holds, the thread reaping meanwhile. */
#define RUN_UNTIL(cond)                                                                            \
	do {                                                                                       \
		uint64_t t0 = fake_now_us(NULL);                                                   \
		double w0 = wall();                                                                \
		while (!(cond)) {                                                                  \
			wait_turn();                                                               \
			if (wall() - w0 > 60.0 ||                                                  \
			    (!g.thread_running && fake_now_us(NULL) - t0 > 60000000ull)) {          \
				pthread_mutex_lock(&g.mutex);                                        \
				printf("   a wait reached no end: clock %llu, recovering %d, dead %d, " \
				       "stop %d, io_outstanding %u, ready %d, used", \
				       (unsigned long long)g.clock_us, (int)g_n.recovering, \
				       (int)g_n.dead, (int)g_n.stop, g_n.io_outstanding, \
				       (int)(g_n.ready_head != NULL));                           \
				{                                                                  \
					uint32_t sl;                                                   \
					for (sl = 0u; sl < DTV_NVME_IO_ENTRIES; sl++) {             \
						if (g_n.slot_used[sl]) {                               \
							printf(" %u(req %d lba %llu retries %d)", sl, \
							       g_n.slot_req[sl]->op,                   \
							       (unsigned long long)g_n.slot_req[sl]->lba, \
							       (int)g_n.slot_req[sl]->retried);         \
						}                                                      \
					}                                                                  \
				}                                                                  \
				printf("; admin outstanding %u; csts 0x%x; the core's log: %s\n", \
				       g_n.admin_outstanding, g.csts, g.log_text);                \
				pthread_mutex_unlock(&g.mutex);                                      \
				if (getenv("NVME_HANG")) {                                         \
					for (;;) {                                                  \
						fake_delay_us(NULL, 1000u);                         \
					}                                                              \
				}                                                                  \
				break;                                                             \
			}                                                                          \
		}                                                                                  \
	} while (0)

/*
 * Submit a request and wait for the completion thread to complete it: the test's thread
 * moves the fake clock meanwhile, as the passing of time does.  Returns the request's status,
 * or the error of the submission.
 */
static int do_io(int op, uint64_t lba, uint64_t nblocks, struct host_buf *hb)
{
	struct host_req *h = &g_reqs[g_nreqs % 96u];
	int rc;

	pthread_mutex_lock(&g.mutex);
	h->calls = 0u;
	h->status = -999;
	h->done = false;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(h, hb, op, lba, nblocks);
	g_nreqs++;
	rc = dtv_nvme_submit(&g_n, &h->req);
	if (rc != DTV_NVME_OK || getenv("NVME_TRACE")) {
		printf("   submit(op %u, lba %llu, %llu blocks) answered %d; ready %d, "
		       "nblocks %llu, bs %u; the core's log: %s",
		       op, (unsigned long long)lba, (unsigned long long)nblocks, rc,
		       (int)dtv_nvme_ready(&g_n), (unsigned long long)g_n.nblocks, g_n.block_size,
		       g.log_text);
		if (rc != DTV_NVME_OK) {
			return rc;
		}
	}
	RUN_UNTIL(h->done);
	/* Called back once, exactly. */
	pthread_mutex_lock(&g.mutex);
	CHECK(h->calls == 1u);
	rc = h->status;
	pthread_mutex_unlock(&g.mutex);
	return rc;
}

/*
 * A fresh controller and a started core, for a test: the doorbell stride code, MDTS, the
 * volatile write cache byte, ONCS, the size of the namespace in blocks and DS of its format.
 * What a test scripts of the controller's health, it scripts after this.
 */
static void begin(uint32_t dstrd_code, uint32_t mdts, uint8_t vwc, uint16_t oncs, uint64_t nsze,
		  uint8_t lbads)
{
	pthread_mutex_lock(&g.mutex);
	g.dstrd_code = dstrd_code;
	g.rtd3e = 0u;
	g.flbas_bad = 0u;
	pthread_mutex_unlock(&g.mutex);
	fake_reset(mdts, vwc, oncs, nsze, lbads);
	CHECK(start_core() == DTV_NVME_OK);
}

/* ---- 1. The bring-up ------------------------------------------------------------------------ */

static void test_bringup(void)
{
	unsigned int f0 = failures;
	int rc;

	printf("== the bring-up: reset, admin queue, enable, identify, the I/O queue pair\n");
	/* CAP with a doorbell stride of 16 bytes (DSTRD = 2): the doorbells are not where a
	 * driver that forgot the stride would ring. */
	pthread_mutex_lock(&g.mutex);
	g.dstrd_code = 2u;
	g.rtd3e = 0u;
	g.flbas_bad = 0u;
	pthread_mutex_unlock(&g.mutex);
	fake_reset(5u /* MDTS: 128 KiB */, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	rc = start_core();
	if (rc != DTV_NVME_OK) {
		printf("   bring-up answered %d; the core's log:\n%s", rc, g.log_text);
	}
	CHECK(rc == DTV_NVME_OK);
	/* The controller is enabled with the NVM command set, 4 KiB pages, 64- and 16-byte
	 * entries, every interrupt masked. */
	pthread_mutex_lock(&g.mutex);
	CHECK(g.cc == (DTV_NVME_CC_EN | (6u << 16) | (4u << 20)));
	CHECK(g.intmask == 0xffffffffu);
	CHECK((g.csts & DTV_NVME_CSTS_RDY) != 0u);
	CHECK(g.asq != 0u && g.acq != 0u && g.io_sq_created && g.io_cq_created);
	CHECK((g.asq & 0xfffu) == 0u && (g.acq & 0xfffu) == 0u);
	CHECK(g.aqa_sq == 31u && g.aqa_cq == 31u);
	CHECK(g.io_cq != g.acq && g.io_sq != g.asq && g.io_cq != g.io_sq);
	CHECK(g.create_cq == 1u && g.create_sq == 1u && g.identifies == 2u);
	pthread_mutex_unlock(&g.mutex);
	CHECK(g_n.nblocks == 16384u && g_n.block_size == 512u && g_n.max_transfer == 131072u);
	CHECK(g_n.has_vwc);
	/* The doorbells the core rings are those of queue 0 and queue 1, at the stride. */
	CHECK(db_cq_off(&g_n, 1u) == 0x1000u + 3u * 16u);
	CHECK(db_sq_off(&g_n, 1u) == 0x1000u + 2u * 16u);
	CHECK(failures == f0);
}


/* ---- The model of the medium ---------------------------------------------------------------- */

/*
 * The model the disk is compared with: a pattern that depends on the block, so that a read
 * of the wrong block, or a write at the wrong place, is seen.
 */
static uint8_t model_byte(uint64_t lba, uint32_t off)
{
	return (uint8_t)((lba * 2654435761u + off * 131u + 17u) >> ((lba & 3u) * 2u));
}

/* Fill a buffer with the data the model says a write of its blocks carries. */
static void fill_write(struct host_buf *hb, uint64_t lba, uint64_t nblocks, uint32_t block_size)
{
	uint64_t i;
	uint32_t j;

	for (i = 0u; i < nblocks; i++) {
		for (j = 0u; j < block_size; j++) {
			host_data(hb)[i * block_size + j] = model_byte(lba + i, j);
		}
	}
}

/* Check that a buffer holds what the model says the blocks carry. */
static bool check_read(struct host_buf *hb, uint64_t lba, uint64_t nblocks, uint32_t block_size,
		       const char *what)
{
	uint64_t i;
	uint32_t j;

	for (i = 0u; i < nblocks; i++) {
		for (j = 0u; j < block_size; j++) {
			uint8_t got = host_data(hb)[i * block_size + j];

			if (got != model_byte(lba + i, j)) {
				fake_strict("%s: block %llu byte %u is 0x%02x, the model says 0x%02x",
					    what, (unsigned long long)(lba + i), j, got,
					    model_byte(lba + i, j));
				return false;
			}
		}
	}
	return true;
}

/* Fill a buffer with data of its own, unlike the model's: a write carries something new. */
static void fill_fresh(struct host_buf *hb, uint64_t lba, uint64_t nblocks, uint32_t block_size)
{
	uint64_t i;
	uint32_t j;

	for (i = 0u; i < nblocks; i++) {
		for (j = 0u; j < block_size; j++) {
			host_data(hb)[i * block_size + j] =
				(uint8_t)(model_byte(lba + i, j) ^ (0x40u + i * 3u + (j & 0x1fu)));
		}
	}
}

/* Put the model on the medium (the cache and the disk): a fresh, known disk. */
static void disk_seed(uint32_t block_size)
{
	uint64_t i;
	uint32_t j;

	pthread_mutex_lock(&g.mutex);
	for (i = 0u; i < FAKE_DISK_BLOCKS; i++) {
		for (j = 0u; j < 512u; j++) {
			g.disk[i * 512u + j] = model_byte(i * 512u / block_size, j % block_size);
			g.cache[i * 512u + j] = g.disk[i * 512u + j];
			g.cache_dirty[i] = false;
		}
	}
	pthread_mutex_unlock(&g.mutex);
}

/* ---- 2. Reads and writes over the thread, the data checked against a model ---------------- */

static void test_read_write(void)
{
	unsigned int f0 = failures;
	struct host_buf hb;
	int rc;

	printf("== reads and writes over the completion thread, checked against a model\n");
	begin(0u /* DSTRD */, 5u /* MDTS: 128 KiB */, DTV_NVME_VWC_PRESENT, FAKE_ONCS,
	      16384u, 9u);
	disk_seed(512u);
	thread_start();
	host_buf_make(&hb, 64u * 512u, 3u, 0u);

	/* A read of 64 blocks: the buffer is spoiled by the device and must be made whole by
	 * the core before the caller sees it. */
	memset(host_data(&hb), 0xee, 64u * 512u);
	rc = do_io(DTV_NVME_OP_READ, 100u, 64u, &hb);
	CHECK(rc == DTV_NVME_OK);
	CHECK(check_read(&hb, 100u, 64u, 512u, "a read of 64 blocks"));

	/* A write of 64 blocks, then the same blocks read back elsewhere-written. */
	fill_write(&hb, 200u, 64u, 512u);
	rc = do_io(DTV_NVME_OP_WRITE, 200u, 64u, &hb);
	CHECK(rc == DTV_NVME_OK);
	memset(host_data(&hb), 0xee, 64u * 512u);
	rc = do_io(DTV_NVME_OP_READ, 200u, 64u, &hb);
	CHECK(rc == DTV_NVME_OK);
	CHECK(check_read(&hb, 200u, 64u, 512u, "the 64 blocks written, read back"));

	/* A buffer not on a page boundary (1000 bytes in, a multiple of four as a PRP entry
	 * must be): the first PRP entry of each command starts inside a page.  The request is
	 * over MDTS (128 KiB): it goes in two commands, 256 blocks then 44. */
	host_buf_free(&hb);
	host_buf_make(&hb, 300u * 512u, 5u, 1000u);
	fill_write(&hb, 300u, 300u, 512u);
	rc = do_io(DTV_NVME_OP_WRITE, 300u, 300u, &hb);
	CHECK(rc == DTV_NVME_OK);
	memset(host_data(&hb), 0, 300u * 512u);
	rc = do_io(DTV_NVME_OP_READ, 300u, 300u, &hb);
	CHECK(rc == DTV_NVME_OK);
	CHECK(check_read(&hb, 300u, 300u, 512u, "an unaligned read of 300 blocks"));

	pthread_mutex_lock(&g.mutex);
	CHECK(g.dirty_reads == 0u);
	/* Three commands of two for the reads (the last request is split), two and two for
	 * the writes. */
	CHECK(g.reads == 4u && g.writes == 3u);
	CHECK(g.max_bytes == 131072u);
	/* The thread slept, and was woken: it did not spin for ever. */
	CHECK(g.sleeps > 0u && g.wakes >= 3u);
	CHECK(g.sleeps_with_lock == 0u);
	pthread_mutex_unlock(&g.mutex);
	host_buf_free(&hb);
	thread_join();
	CHECK(failures == f0);
}


/* ---- 3. Thousands of random reads and writes, many in flight, out of order ----------------- */

static uint32_t g_rng;

static uint32_t rng(uint32_t bound)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (g_rng >> 8u) % bound;
}

static void test_random(void)
{
	static struct host_buf bufs[24];
	static struct host_req reqs[24];
	uint8_t *model; /* what the medium must hold: the model of every block written */
	unsigned int f0 = failures;
	uint32_t i, round;
	uint32_t block_size = 512u;
	uint64_t nsze = 16384u;
	uint64_t ios = 0u;

	printf("== thousands of random reads and writes, many in flight, completions out of order\n");
	begin(1u /* DSTRD: 8-byte doorbells */, 7u /* MDTS: 512 KiB */, DTV_NVME_VWC_PRESENT,
	      FAKE_ONCS, nsze, 9u);
	disk_seed(block_size);
	g_rng = 12345u;
	model = (uint8_t *)calloc(FAKE_DISK_BLOCKS * 512u, 1u);
	if (model == NULL) {
		exit(2);
	}
	pthread_mutex_lock(&g.mutex);
	for (i = 0u; i < FAKE_DISK_BLOCKS; i++) {
		uint32_t j;

		for (j = 0u; j < 512u; j++) {
			model[i * 512u + j] = model_byte(i, j);
		}
	}
	/* The controller completes out of order and with a latency that varies. */
	g.out_of_order = true;
	pthread_mutex_unlock(&g.mutex);

	for (i = 0u; i < 24u; i++) {
		host_buf_make(&bufs[i], 256u * 512u, 3u, (i & 1u) != 0u ? 1000u : 0u);
		pthread_mutex_init(&reqs[i].mutex, NULL);
	}

	thread_start();
	/* 3000 requests: reads and writes of 1 to 256 blocks at random blocks, up to 20 in
	 * flight at once. */
	for (round = 0u; round < 3000u; round++) {
		uint32_t slot = round % 20u;
		struct host_req *h = &reqs[slot];
		uint64_t nblocks = 1u + rng(256u);
		uint64_t lba = rng((uint32_t)(nsze - nblocks));
		bool is_write = (rng(2u) != 0u);
		int rc;

		/* The slot's previous request must be over: wait for it. */
		if (round >= 20u) {
			RUN_UNTIL(h->done);
			pthread_mutex_lock(&h->mutex);
			CHECK(h->calls == 1u);
			rc = h->status;
			pthread_mutex_unlock(&h->mutex);
			CHECK(rc == DTV_NVME_OK);
		}
		pthread_mutex_lock(&h->mutex);
		h->calls = 0u;
		h->status = -999;
		h->done = false;
		pthread_mutex_unlock(&h->mutex);
		host_req_fill(h, &bufs[slot], is_write ? DTV_NVME_OP_WRITE : DTV_NVME_OP_READ, lba,
			      nblocks);
		if (is_write) {
			/* A pattern of this round: not the model's, so the medium follows the
			 * writes. */
			uint64_t k;
			uint32_t j;

			for (k = 0u; k < nblocks; k++) {
				for (j = 0u; j < block_size; j++) {
					host_data(&bufs[slot])[k * block_size + j] =
						(uint8_t)(round * 7u + k * 13u + j);
				}
			}
			pthread_mutex_lock(&g.mutex);
			for (k = 0u; k < nblocks; k++) {
				memcpy(model + (lba + k) * 512u,
				       host_data(&bufs[slot]) + k * block_size, block_size);
			}
			pthread_mutex_unlock(&g.mutex);
		}
		rc = dtv_nvme_submit(&g_n, &h->req);
		CHECK(rc == DTV_NVME_OK);
		ios++;
		/* Let time pass a little, so the queue fills. */
		fake_delay_us(NULL, 1u + rng(30u));
	}
	/* Every request in flight completes. */
	for (i = 0u; i < 20u && i < ios; i++) {
		RUN_UNTIL(reqs[i].done);
	}
	/* A last pass: everything written is read back and compared with the model, with a
	 * flush now and then. */
	for (i = 0u; i < 20u; i++) {
		struct host_req *h = &reqs[i];

		pthread_mutex_lock(&h->mutex);
		CHECK(h->calls == 1u && h->status == DTV_NVME_OK);
		pthread_mutex_unlock(&h->mutex);
	}
	host_req_fill(&reqs[0], &bufs[0], DTV_NVME_OP_FLUSH, 0u, 0u);
	pthread_mutex_lock(&reqs[0].mutex);
	reqs[0].calls = 0u;
	reqs[0].status = -999;
	reqs[0].done = false;
	pthread_mutex_unlock(&reqs[0].mutex);
	CHECK(dtv_nvme_submit(&g_n, &reqs[0].req) == DTV_NVME_OK);
	RUN_UNTIL(reqs[0].done);
	CHECK(reqs[0].status == DTV_NVME_OK);

	pthread_mutex_lock(&g.mutex);
	CHECK(g.dirty_reads == 0u);
	/* Every request was one command: 3000 of data, the flush, and the 5 admin commands
	 * of the bring-up. */
	CHECK(g.reads + g.writes == 3000u);
	CHECK(g.commands == 3000u + 1u + 5u);
	CHECK(g_n.submitted == 3000u + 1u);
	CHECK(g_n.completions == 3000u + 1u);
	CHECK(g.max_bytes <= 524288u);
	CHECK(g_n.io_errors == 0u && g_n.bad_completions == 0u);
	CHECK(g_n.resets == 0u && g_n.cmd_timeouts == 0u);
	CHECK(g.sleeps_with_lock == 0u);
	CHECK(g.max_sleep_busy <= 1000u);
	/* The medium against the model: every block. */
	{
		uint64_t b;
		uint32_t bad = 0u;

		for (b = 0u; b < FAKE_DISK_BLOCKS; b++) {
			if (memcmp(g.disk + b * 512u, model + b * 512u, 512u) != 0) {
				if (bad < 5u) {
					fake_strict("block %llu of the medium differs from the model",
						    (unsigned long long)b);
				}
				bad++;
			}
		}
		CHECK(bad == 0u);
	}
	pthread_mutex_unlock(&g.mutex);
	thread_join();
	for (i = 0u; i < 24u; i++) {
		host_buf_free(&bufs[i]);
	}
	free(model);
	CHECK(failures == f0);
}

/* ---- 4. A command that never completes, a controller in fatal status ------------------------ */

static void req_prepare(struct host_req *h)
{
	pthread_mutex_lock(&h->mutex);
	h->calls = 0u;
	h->status = -999;
	h->done = false;
	pthread_mutex_unlock(&h->mutex);
}

/* Wait for a request and say how it ended: its status. */
static int req_wait(struct host_req *h)
{
	RUN_UNTIL(h->done);
	pthread_mutex_lock(&h->mutex);
	CHECK(h->calls == 1u);
	pthread_mutex_unlock(&h->mutex);
	return h->status;
}

static void test_stuck(void)
{
	static struct host_buf bufs[8];
	static struct host_req reqs[8];
	unsigned int f0 = failures;
	uint32_t i;
	int rc;

	printf("== a command that never completes: aborted first, and when the abort does not "
	       "reach it the controller is reset and the request tried once more\n");
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	disk_seed(512u);
	for (i = 0u; i < 8u; i++) {
		host_buf_make(&bufs[i], 8u * 512u, 1u, 0u);
		pthread_mutex_init(&reqs[i].mutex, NULL);
	}
	thread_start();

	/* First case: the abort reaches the command.  It completes as aborted, and the
	 * request is tried again once: the second command is not the stuck one. */
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 500u;
	g.stuck_survives_abort = false;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&reqs[0], &bufs[0], DTV_NVME_OP_READ, 500u, 4u);
	req_prepare(&reqs[0]);
	rc = dtv_nvme_submit(&g_n, &reqs[0].req);
	CHECK(rc == DTV_NVME_OK);
	rc = req_wait(&reqs[0]);
	CHECK(rc == DTV_NVME_OK);
	CHECK(check_read(&bufs[0], 500u, 4u, 512u, "the request after its abort and retry"));
	CHECK(g_n.cmd_timeouts == 1u);
	CHECK(g_n.resets == 0u);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.aborts == 1u);
	CHECK(g.reads == 2u); /* the stuck command, then its retry */
	pthread_mutex_unlock(&g.mutex);

	/* Second case: the abort does not reach the command.  The controller is reset, and
	 * the request is tried once more from the start: it ends well, once. */
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 600u;
	g.stuck_survives_abort = true;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&reqs[1], &bufs[1], DTV_NVME_OP_READ, 600u, 4u);
	req_prepare(&reqs[1]);
	rc = dtv_nvme_submit(&g_n, &reqs[1].req);
	CHECK(rc == DTV_NVME_OK);
	rc = req_wait(&reqs[1]);
	CHECK(rc == DTV_NVME_OK);
	CHECK(check_read(&bufs[1], 600u, 4u, 512u, "the request after the reset"));
	CHECK(g_n.cmd_timeouts == 2u);
	CHECK(g_n.resets == 1u);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.aborts == 2u);
	CHECK(g.reads == 4u);
	pthread_mutex_unlock(&g.mutex);

	/* Third case: the command is stuck again on its retry.  Then the request is failed,
	 * once, and nothing is left in the queues. */
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 700u;
	g.stuck_survives_abort = true;
	/* Every command at this lba is stuck, the retry too. */
	g.stuck_always_lba = true;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&reqs[2], &bufs[2], DTV_NVME_OP_READ, 700u, 4u);
	req_prepare(&reqs[2]);
	rc = dtv_nvme_submit(&g_n, &reqs[2].req);
	CHECK(rc == DTV_NVME_OK);
	rc = req_wait(&reqs[2]);
	CHECK(rc != DTV_NVME_OK);
	CHECK(g_n.resets == 2u || g_n.resets == 3u);
	/* The core goes on: a good request after it. */
	pthread_mutex_lock(&g.mutex);
	g.stuck_always_lba = false;
	g.stuck_armed = false;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&reqs[3], &bufs[3], DTV_NVME_OP_READ, 10u, 4u);
	req_prepare(&reqs[3]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[3].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[3]) == DTV_NVME_OK);
	CHECK(check_read(&bufs[3], 10u, 4u, 512u, "a read after the failed request"));
	pthread_mutex_lock(&g.mutex);
	CHECK(g_n.io_outstanding == 0u && g_n.ready_head == NULL);
	pthread_mutex_unlock(&g.mutex);

	thread_join();
	for (i = 0u; i < 8u; i++) {
		host_buf_free(&bufs[i]);
	}
	CHECK(failures == f0);
}

/* ---- 5. A controller in fatal status, a failed command, a controller that does not return ----- */

static void test_fatal(void)
{
	static struct host_buf bufs[16];
	static struct host_req reqs[16];
	unsigned int f0 = failures;
	uint32_t i;
	int rc;

	printf("== a controller that goes to fatal status under load: reset, every request tried "
	       "once more\n");
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	disk_seed(512u);
	for (i = 0u; i < 16u; i++) {
		host_buf_make(&bufs[i], 4u * 512u, 1u, 0u);
		pthread_mutex_init(&reqs[i].mutex, NULL);
	}
	thread_start();

	/* Twelve reads in flight; then the controller fails. */
	pthread_mutex_lock(&g.mutex);
	g.latency_us = 40000u;
	g.clock_stands = true; /* until all twelve are in flight */
	pthread_mutex_unlock(&g.mutex);
	for (i = 0u; i < 12u; i++) {
		host_req_fill(&reqs[i], &bufs[i], DTV_NVME_OP_READ, 1000u + 4u * i, 4u);
		req_prepare(&reqs[i]);
		CHECK(dtv_nvme_submit(&g_n, &reqs[i].req) == DTV_NVME_OK);
	}
	pthread_mutex_lock(&g.mutex);
	CHECK(g.reads == 12u);
	g.csts |= DTV_NVME_CSTS_CFS;
	g.clock_stands = false;
	pthread_mutex_unlock(&g.mutex);
	/* Every request completes once, well: the controller is reset and they are tried again. */
	for (i = 0u; i < 12u; i++) {
		rc = req_wait(&reqs[i]);
		CHECK(rc == DTV_NVME_OK);
		CHECK(check_read(&bufs[i], 1000u + 4u * i, 4u, 512u, "a read after the fatal status"));
	}
	pthread_mutex_lock(&g.mutex);
	g.latency_us = 20u;
	CHECK((g.csts & DTV_NVME_CSTS_CFS) == 0u); /* the reset cleared it */
	CHECK(g.reads == 24u);
	pthread_mutex_unlock(&g.mutex);
	CHECK(g_n.resets == 1u);

	/* A command that fails once with a media error: tried again once, and it ends well. */
	pthread_mutex_lock(&g.mutex);
	g.fail_armed = true;
	g.fail_lba = 2000u;
	g.fail_status = (0x81u << 1) | (DTV_NVME_SCT_CMD_SPEC << 9); /* write fault */
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&reqs[12], &bufs[12], DTV_NVME_OP_WRITE, 2000u, 4u);
	req_prepare(&reqs[12]);
	fill_write(&bufs[12], 2000u, 4u, 512u);
	CHECK(dtv_nvme_submit(&g_n, &reqs[12].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[12]) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.writes == 2u);
	/* The controller comes back with nothing in fatal status. */
	CHECK(g.csts == 1u);
	pthread_mutex_unlock(&g.mutex);

	/* A controller that fails for good: every request in flight is failed, once. */
	pthread_mutex_lock(&g.mutex);
	g.fail_reset = true;
	g.latency_us = 40000u;
	g.clock_stands = true;
	pthread_mutex_unlock(&g.mutex);
	for (i = 0u; i < 4u; i++) {
		host_req_fill(&reqs[13], &bufs[13], DTV_NVME_OP_READ, 3000u + 4u * i, 4u);
		req_prepare(&reqs[13]);
		if (i == 0u) {
			CHECK(dtv_nvme_submit(&g_n, &reqs[13].req) == DTV_NVME_OK);
		}
	}
	pthread_mutex_lock(&g.mutex);
	g.csts |= DTV_NVME_CSTS_CFS;
	g.clock_stands = false;
	pthread_mutex_unlock(&g.mutex);
	rc = req_wait(&reqs[13]);
	if (rc == DTV_NVME_OK || !g_n.dead) {
		printf("   the controller was to fail for good: rc %d, dead %d, resets %llu; the "
		       "core's log: %s\n",
		       rc, (int)g_n.dead, (unsigned long long)g_n.resets, g.log_text);
	}
	CHECK(rc != DTV_NVME_OK);
	CHECK(g_n.dead);
	/* Nothing more is taken, and nothing is left. */
	host_req_fill(&reqs[14], &bufs[14], DTV_NVME_OP_READ, 10u, 4u);
	req_prepare(&reqs[14]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[14].req) != DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g_n.io_outstanding == 0u && g_n.ready_head == NULL);
	pthread_mutex_unlock(&g.mutex);
	CHECK(!dtv_nvme_ready(&g_n));
	thread_join();
	for (i = 0u; i < 16u; i++) {
		host_buf_free(&bufs[i]);
	}
	CHECK(failures == f0);
}

/* ---- 6. 4096-byte blocks, a short namespace, the depth of the queue ------------------------- */

static void test_block_sizes(void)
{
	static struct host_buf bufs[80];
	static struct host_req reqs[80];
	unsigned int f0 = failures;
	uint64_t cq_tail0, sq_tail0, commands0;
	uint32_t i;

	printf("== 4096-byte blocks, a short namespace, and the 64 entries of the queue\n");
	/* A namespace of 8192 blocks of 4096 bytes (32 MiB), MDTS 0: unlimited by the
	 * controller, 2 MiB by the core. */
	begin(0u, 0u, 0u /* no volatile write cache */, 0u, 8192u, 12u);
	CHECK(g_n.block_size == 4096u);
	CHECK(g_n.nblocks == 8192u);
	CHECK(g_n.max_transfer == 2u * 1024u * 1024u);
	CHECK(!g_n.has_vwc);
	disk_seed(4096u);
	for (i = 0u; i < 80u; i++) {
		pthread_mutex_init(&reqs[i].mutex, NULL);
	}
	thread_start();

	/* One write of 512 blocks (2 MiB: one command, 512 PRP entries: PRP1 and a list of
	 * 511), then the same read back. */
	host_buf_make(&bufs[0], 512u * 4096u, 40u, 0u);
	host_req_fill(&reqs[0], &bufs[0], DTV_NVME_OP_WRITE, 100u, 512u);
	for (i = 0u; i < 512u * 4096u; i++) {
		host_data(&bufs[0])[i] = (uint8_t)(i * 3u + 1u);
	}
	req_prepare(&reqs[0]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[0].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[0]) == DTV_NVME_OK);
	host_buf_make(&bufs[1], 512u * 4096u, 40u, 0u);
	memset(host_data(&bufs[1]), 0, 512u * 4096u);
	host_req_fill(&reqs[1], &bufs[1], DTV_NVME_OP_READ, 100u, 512u);
	req_prepare(&reqs[1]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[1].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[1]) == DTV_NVME_OK);
	CHECK(memcmp(host_data(&bufs[0]), host_data(&bufs[1]), 512u * 4096u) == 0);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.writes == 1u && g.reads == 1u);
	CHECK(g.max_bytes == 2u * 1024u * 1024u);
	pthread_mutex_unlock(&g.mutex);

	host_buf_free(&bufs[0]);
	host_buf_free(&bufs[1]);

	/* One block more than a command takes: two commands, 512 blocks then one. */
	host_buf_make(&bufs[2], 513u * 4096u, 40u, 0u);
	memset(host_data(&bufs[2]), 0x5a, 513u * 4096u);
	host_req_fill(&reqs[2], &bufs[2], DTV_NVME_OP_WRITE, 1000u, 513u);
	req_prepare(&reqs[2]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[2].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[2]) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.writes == 3u);
	pthread_mutex_unlock(&g.mutex);
	host_buf_free(&bufs[2]);

	/* A short namespace: past its last block nothing is sent. */
	host_buf_make(&bufs[2], 4u * 4096u, 0u, 0u);
	host_req_fill(&reqs[3], &bufs[2], DTV_NVME_OP_READ, 8190u, 4u);
	req_prepare(&reqs[3]);
	pthread_mutex_lock(&g.mutex);
	g.commands_before = g.commands;
	pthread_mutex_unlock(&g.mutex);
	CHECK(dtv_nvme_submit(&g_n, &reqs[3].req) == DTV_NVME_EINVAL);
	host_req_fill(&reqs[4], &bufs[2], DTV_NVME_OP_WRITE, 8192u, 1u);
	CHECK(dtv_nvme_submit(&g_n, &reqs[4].req) == DTV_NVME_EINVAL);
	host_req_fill(&reqs[5], &bufs[2], DTV_NVME_OP_READ, 0u, 8193u);
	CHECK(dtv_nvme_submit(&g_n, &reqs[5].req) == DTV_NVME_EINVAL);
	host_req_fill(&reqs[6], &bufs[2], DTV_NVME_OP_READ, 0u, 0u);
	CHECK(dtv_nvme_submit(&g_n, &reqs[6].req) == DTV_NVME_EINVAL);
	/* The last block is within reach. */
	host_req_fill(&reqs[7], &bufs[2], DTV_NVME_OP_READ, 8191u, 1u);
	req_prepare(&reqs[7]);
	CHECK(dtv_nvme_submit(&g_n, &reqs[7].req) == DTV_NVME_OK);
	CHECK(req_wait(&reqs[7]) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.commands == g.commands_before + 1u);
	pthread_mutex_unlock(&g.mutex);
	host_buf_free(&bufs[2]);

	/* The depth: 63 commands in flight, the 64th entry stays empty; the 64th request
	 * waits for an entry and is not lost. */
	pthread_mutex_lock(&g.mutex);
	g.latency_us = 3000000u;
	g.clock_stands = true;
	cq_tail0 = g.cq_tail[1];
	sq_tail0 = g.sq_tail[1];
	commands0 = g.commands;
	pthread_mutex_unlock(&g.mutex);
	for (i = 0u; i < 76u; i++) {
		host_buf_make(&bufs[i], 4096u, 0u, 0u);
		host_req_fill(&reqs[i], &bufs[i], DTV_NVME_OP_READ, 2000u + i, 1u);
		req_prepare(&reqs[i]);
		CHECK(dtv_nvme_submit(&g_n, &reqs[i].req) == DTV_NVME_OK);
	}
	pthread_mutex_lock(&g.mutex);
	CHECK(g_n.io_outstanding == 63u);
	/* Nothing completed in the long latency: the queue is full to one entry, the 64th
	 * stays empty, and the other 13 requests wait for an entry. */
	CHECK(g.cq_tail[1] == cq_tail0);
	CHECK(g.sq_tail[1] == (sq_tail0 + 63u) % 64u);
	CHECK(g.commands == commands0 + 63u);
	CHECK(g_n.ready_head != NULL);
	pthread_mutex_unlock(&g.mutex);
	/* Let them complete: all 76 end well, once each. */
	pthread_mutex_lock(&g.mutex);
	g.latency_us = 20u;
	g.clock_stands = false;
	pthread_mutex_unlock(&g.mutex);
	for (i = 0u; i < 76u; i++) {
		CHECK(req_wait(&reqs[i]) == DTV_NVME_OK);
	}
	for (i = 0u; i < 76u; i++) {
		host_buf_free(&bufs[i]);
	}
	pthread_mutex_lock(&g.mutex);
	CHECK(g_n.io_outstanding == 0u);
	CHECK(g.max_sleep_busy <= 1000u);
	CHECK(g.sleeps_with_lock == 0u);
	pthread_mutex_unlock(&g.mutex);
	thread_join();
	CHECK(failures == f0);
}

/* ---- 7. Flush and the volatile write cache; the shutdown notification ------------------------ */

static void test_flush_shutdown(void)
{
	static struct host_buf hb;
	static struct host_req r;
	unsigned int f0 = failures;
	bool enabled;
	int rc;

	printf("== the volatile write cache: a flush reaches the medium; the shutdown "
	       "notification\n");
	/* A controller with a volatile write cache, enabled, that supports Flush. */
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	CHECK(g_n.has_vwc);
	disk_seed(512u);
	pthread_mutex_init(&r.mutex, NULL);
	host_buf_make(&hb, 16u * 512u, 1u, 0u);
	thread_start();

	rc = dtv_nvme_get_write_cache(&g_n, &enabled);
	if (rc != DTV_NVME_OK || !enabled) {
		printf("   get_write_cache answered %d, enabled %d; the core's log: %s", rc,
		       (int)enabled, g.log_text);
	}
	CHECK(rc == DTV_NVME_OK && enabled);
	/* A write lands in the volatile cache, not on the medium. */
	fill_fresh(&hb, 4000u, 16u, 512u);
	host_req_fill(&r, &hb, DTV_NVME_OP_WRITE, 4000u, 16u);
	req_prepare(&r);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_OK);
	CHECK(req_wait(&r) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	{
		uint8_t save[16u * 512u];

		memcpy(save, g.disk + 4000u * 512u, sizeof(save));
		CHECK(memcmp(g.disk + 4000u * 512u, host_data(&hb), sizeof(save)) != 0u);
		CHECK(memcmp(g.cache + 4000u * 512u, host_data(&hb), sizeof(save)) == 0u);
		CHECK(g.flushes == 0u);
		(void)save;
	}
	pthread_mutex_unlock(&g.mutex);
	/* A flush of the queue: the request reaches the medium. */
	host_req_fill(&r, &hb, DTV_NVME_OP_FLUSH, 0u, 0u);
	req_prepare(&r);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_OK);
	CHECK(req_wait(&r) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.flushes == 1u);
	CHECK(memcmp(g.disk + 4000u * 512u, host_data(&hb), 16u * 512u) == 0);
	pthread_mutex_unlock(&g.mutex);

	/* The cache can be turned off: a write then reaches the medium at once. */
	CHECK(dtv_nvme_set_write_cache(&g_n, false) == DTV_NVME_OK);
	rc = dtv_nvme_get_write_cache(&g_n, &enabled);
	CHECK(rc == DTV_NVME_OK && !enabled);
	fill_fresh(&hb, 5000u, 16u, 512u);
	host_req_fill(&r, &hb, DTV_NVME_OP_WRITE, 5000u, 16u);
	req_prepare(&r);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_OK);
	CHECK(req_wait(&r) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(memcmp(g.disk + 5000u * 512u, host_data(&hb), 16u * 512u) == 0);
	pthread_mutex_unlock(&g.mutex);
	CHECK(dtv_nvme_set_write_cache(&g_n, true) == DTV_NVME_OK);

	/* The shutdown notification: what the cache holds reaches the medium, CC.SHN is 01b,
	 * and the core waits for CSTS.SHST = 10b. */
	fill_fresh(&hb, 6000u, 16u, 512u);
	host_req_fill(&r, &hb, DTV_NVME_OP_WRITE, 6000u, 16u);
	req_prepare(&r);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_OK);
	CHECK(req_wait(&r) == DTV_NVME_OK);
	thread_join();
	dtv_nvme_shutdown(&g_n);
	pthread_mutex_lock(&g.mutex);
	CHECK((g.cc & DTV_NVME_CC_SHN_MASK) == DTV_NVME_CC_SHN_NORMAL);
	CHECK((g.cc & DTV_NVME_CC_EN) != 0u); /* still enabled: the notification keeps it */
	CHECK((g.csts & DTV_NVME_CSTS_SHST_MASK) == DTV_NVME_CSTS_SHST_CMPLT);
	CHECK(memcmp(g.disk + 6000u * 512u, host_data(&hb), 16u * 512u) == 0);
	pthread_mutex_unlock(&g.mutex);
	CHECK(!dtv_nvme_ready(&g_n));
	/* After the shutdown nothing is taken. */
	host_req_fill(&r, &hb, DTV_NVME_OP_READ, 10u, 1u);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_ESHUTDOWN);
	host_buf_free(&hb);
	CHECK(failures == f0);
}

/* Without a volatile write cache: no flush is needed, and none is sent. */
static void test_no_cache(void)
{
	static struct host_buf hb;
	static struct host_req r;
	unsigned int f0 = failures;
	bool enabled;

	printf("== a controller without a volatile write cache: no flush, the cache feature "
	       "refused\n");
	begin(0u, 7u, 6u /* no volatile write cache: bits 2:1 alone */, FAKE_ONCS, 16384u, 9u);
	CHECK(!g_n.has_vwc);
	disk_seed(512u);
	pthread_mutex_init(&r.mutex, NULL);
	host_buf_make(&hb, 16u * 512u, 1u, 0u);
	thread_start();
	/* Get Features answers success and false; Set Features is not attempted. */
	CHECK(dtv_nvme_get_write_cache(&g_n, &enabled) == DTV_NVME_OK && !enabled);
	CHECK(dtv_nvme_set_write_cache(&g_n, true) == DTV_NVME_EINVAL);
	fill_fresh(&hb, 4000u, 16u, 512u);
	host_req_fill(&r, &hb, DTV_NVME_OP_WRITE, 4000u, 16u);
	req_prepare(&r);
	CHECK(dtv_nvme_submit(&g_n, &r.req) == DTV_NVME_OK);
	CHECK(req_wait(&r) == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(memcmp(g.disk + 4000u * 512u, host_data(&hb), 16u * 512u) == 0);
	CHECK(g.features == 1u); /* the one Get Features, and no Set */
	pthread_mutex_unlock(&g.mutex);
	thread_join();
	host_buf_free(&hb);
	CHECK(failures == f0);
}

/* ---- 9. Controllers the core refuses --------------------------------------------------------- */

/* Start over a controller whose identify pages say what `fix' made them say. */
static void test_refusals(void)
{
	int rc;

	printf("== controllers the core refuses: formats, sizes, a namespace that is not there\n");
	/* A namespace formatted with 520-byte blocks (DS is a power of two only: use 10, 1024
	 * bytes, which the core does not take) . */
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	CHECK(g_n.block_size == 512u);
	dtv_nvme_release(&g_n);
	g.id_ns[DTV_NVME_ID_NS_LBAF + 2u] = 10u;
	rc = start_core();
	CHECK(rc == DTV_NVME_EINVAL);
	CHECK(!dtv_nvme_ready(&g_n));
	dtv_nvme_release(&g_n);

	/* No namespace: nsze is 0. */
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 0u, 9u);
	rc = start_core();
	CHECK(rc == DTV_NVME_EINVAL);
	dtv_nvme_release(&g_n);

	/* A formatted LBA format the namespace does not have. */
	pthread_mutex_lock(&g.mutex);
	g.flbas_bad = 5u;
	pthread_mutex_unlock(&g.mutex);
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	pthread_mutex_lock(&g.mutex);
	g.flbas_bad = 0u;
	g.id_ns[DTV_NVME_ID_NS_FLBAS] = 5u;
	g.id_ns[DTV_NVME_ID_NS_NLBAF] = 0u;
	pthread_mutex_unlock(&g.mutex);
	rc = start_core();
	CHECK(rc == DTV_NVME_EINVAL);
	dtv_nvme_release(&g_n);

	/* What CAP says: no NVM command set, pages the core does not use, a doorbell stride
	 * past BAR0, queues too small.  The controller is not enabled for any of them. */
	pthread_mutex_lock(&g.mutex);
	g.cap_no_css = true;
	pthread_mutex_unlock(&g.mutex);
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	rc = start_core();
	CHECK(rc == DTV_NVME_ENODEV);
	dtv_nvme_release(&g_n);
	pthread_mutex_lock(&g.mutex);
	g.cap_no_css = false;
	g.cap_mpsmin = 1u;
	pthread_mutex_unlock(&g.mutex);
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	rc = start_core();
	CHECK(rc == DTV_NVME_ENODEV);
	dtv_nvme_release(&g_n);
	pthread_mutex_lock(&g.mutex);
	g.cap_mpsmin = 0u;
	g.cap_mpsmax = 0u;
	g.dstrd_code = 12u; /* a stride of 16 KiB: the doorbells leave BAR0 */
	pthread_mutex_unlock(&g.mutex);
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	rc = start_core();
	CHECK(rc == DTV_NVME_ENODEV);
	dtv_nvme_release(&g_n);
	pthread_mutex_lock(&g.mutex);
	g.dstrd_code = 0u;
	g.cap_mqes = 31u; /* smaller than the I/O queue the core creates */
	pthread_mutex_unlock(&g.mutex);
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	rc = start_core();
	CHECK(rc == DTV_NVME_ENODEV);
	dtv_nvme_release(&g_n);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.cc == 0u); /* none of them was left enabled */
	g.cap_mqes = 0x7fffu;
	pthread_mutex_unlock(&g.mutex);

	/* A controller that never comes ready: the wait is bounded, and nothing is left. */
	fake_reset(7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	pthread_mutex_lock(&g.mutex);
	g.never_ready = true;
	g.clock_us = 0u;
	pthread_mutex_unlock(&g.mutex);
	rc = start_core();
	CHECK(rc == DTV_NVME_ETIMEDOUT);
	pthread_mutex_lock(&g.mutex);
	/* CAP.TO is 5: the core waits 2.5 s for ready, with the register reads around it. */
	CHECK(g.clock_us < 4000000u);
	/* It asked, the controller did not come, and it left the controller disabled: never
	 * enabled on queues whose memory it frees. */
	CHECK((g.cc & DTV_NVME_CC_EN) == 0u);
	pthread_mutex_unlock(&g.mutex);
	dtv_nvme_release(&g_n);
}

/* ---- 10. What Identify says, from the specification ------------------------------------------- */

static void test_identify_bits(void)
{
	static uint8_t ctrl[F_PAGE], ns[F_PAGE];
	struct dtv_nvme n;
	uint32_t vwc;

	printf("== Identify: the write cache is bit 0, metadata is refused, formats past the 16th\n");
	memset(ctrl, 0, sizeof(ctrl));
	memset(ns, 0, sizeof(ns));
	ns[1] = 0x40u; /* NSZE: 16384 blocks */
	ns[128 + 2] = 9u;
	for (vwc = 0u; vwc < 8u; vwc++) {
		memset(&n, 0, sizeof(n));
		ctrl[525] = (uint8_t)vwc;
		CHECK(dtv_nvme_check_identify(&n, ctrl, ns) == DTV_NVME_OK);
		CHECK(n.has_vwc == ((vwc & 1u) != 0u));
	}
	ns[128] = 8u; /* MS: 8 bytes of metadata with each block */
	CHECK(dtv_nvme_check_identify(&n, ctrl, ns) == DTV_NVME_EINVAL);
	ns[128] = 0u;
	/* 20 formats, the 18th in use: bits 3:0 are 1 and bits 6:5 are 1 */
	ns[25] = 19u;
	ns[26] = 0x21u;
	ns[128 + 17 * 4 + 2] = 12u;
	CHECK(dtv_nvme_check_identify(&n, ctrl, ns) == DTV_NVME_OK && n.block_size == 4096u);
}

/* ---- 11. Buffers given back only when nobody writes into them ---------------------------------- */

static void test_buffers_given_back(void)
{
	static struct host_buf hb[4];
	static struct host_req r[4];
	uint32_t i;

	printf("== a lost command at a shutdown, a controller that does not stop: the buffers go "
	       "back only then\n");
	for (i = 0u; i < 4u; i++) {
		pthread_mutex_init(&r[i].mutex, NULL);
	}
	/* No completion thread: the shutdown waits, then ends what is left by itself. */
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	disk_seed(512u);
	host_buf_make(&hb[0], 8u * 512u, 1u, 0u);
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 300u;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&r[0], &hb[0], DTV_NVME_OP_READ, 300u, 8u);
	req_prepare(&r[0]);
	CHECK(dtv_nvme_submit(&g_n, &r[0].req) == DTV_NVME_OK);
	dtv_nvme_shutdown(&g_n);
	CHECK(r[0].calls == 1u && r[0].status == DTV_NVME_EIO);
	dtv_nvme_release(&g_n);
	host_buf_free(&hb[0]);

	/* A lost command, and a controller that does not stop when it is disabled: its bus
	 * mastering is cut before the request is ended. */
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	disk_seed(512u);
	host_buf_make(&hb[1], 8u * 512u, 1u, 0u);
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 310u;
	g.stuck_survives_abort = true;
	g.never_unready = true;
	g.masters_off = 0u;
	pthread_mutex_unlock(&g.mutex);
	thread_start();
	host_req_fill(&r[1], &hb[1], DTV_NVME_OP_READ, 310u, 8u);
	req_prepare(&r[1]);
	CHECK(dtv_nvme_submit(&g_n, &r[1].req) == DTV_NVME_OK);
	CHECK(req_wait(&r[1]) == DTV_NVME_EIO);
	CHECK(r[1].calls == 1u);
	CHECK(g.masters_off >= 1u);
	CHECK(!dtv_nvme_ready(&g_n));
	thread_join();
	dtv_nvme_release(&g_n);
	host_buf_free(&hb[1]);
	pthread_mutex_lock(&g.mutex);
	g.never_unready = false;
	g.stuck_survives_abort = false;
	g.stuck_armed = false;
	pthread_mutex_unlock(&g.mutex);

	/* The synchronous request never leaves before its end: its memory is the caller's stack. */
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	disk_seed(512u);
	host_buf_make(&hb[2], 8u * 512u, 1u, 0u);
	pthread_mutex_lock(&g.mutex);
	g.stuck_armed = true;
	g.stuck_lba = 320u;
	g.stuck_always_lba = true;
	g.stuck_survives_abort = true;
	pthread_mutex_unlock(&g.mutex);
	host_req_fill(&r[2], &hb[2], DTV_NVME_OP_READ, 320u, 8u);
	CHECK(dtv_nvme_submit_sync(&g_n, &r[2].req) != DTV_NVME_OK);
	CHECK(!r[2].req.in_flight);
	CHECK(g_n.io_outstanding == 0u && g_n.ready_head == NULL);
	pthread_mutex_lock(&g.mutex);
	g.stuck_always_lba = false;
	g.stuck_survives_abort = false;
	g.stuck_armed = false;
	pthread_mutex_unlock(&g.mutex);
	dtv_nvme_release(&g_n);
	pthread_mutex_lock(&g.mutex);
	CHECK((g.cc & DTV_NVME_CC_EN) == 0u); /* not left enabled on freed queues */
	pthread_mutex_unlock(&g.mutex);
	host_buf_free(&hb[2]);
}

/* ---- 12. The sleep state is read under the core's lock -------------------------------------- */

/*
 * The window the intermittent CI failure lived in.  A submit queues its request (list_add)
 * and bumps the wake counter only at the end of submit_chunk, all under the core's lock, so
 * between the two the core's state says "a request is waiting" while the counter still says
 * "nothing submitted since the thread's look".  A reader that does not take the core's lock
 * can see that half-done submit and report a wake-up lost that cannot happen: the submitter
 * still holds the lock, so its wake has not been sent, and the thread's own look, which
 * takes the lock after `seq` was read, cannot have seen the queue empty while this submit
 * held it.
 *
 * This scenario forces exactly that interleaving.  The completion thread is paused at the
 * gate at the top of sleep_us -- after its look (the queue is idle, so the sleep is the idle
 * one, us == UINT32_MAX) and after it read `seq`, holding no lock.  The main thread then
 * holds the core's lock with a request queued by the real list_add of dtv_nvme_submit and
 * the counter not yet bumped, and only then lets the thread read.  With the read under the
 * core's lock the thread blocks until the submit below completes and sees the bumped
 * counter (a stale sleep, not an idle one); without it, the thread reads the half-done
 * submit and the strict check fires.
 */
static void test_wakeup_window(void)
{
	static struct host_buf hb;
	static struct host_req h;
	struct dtv_nvme_req *head = NULL, *tail = NULL;
	struct timespec deadline;
	unsigned int f0 = failures;
	int rc;

	printf("== the sleep state is read under the core's lock: a submit paused between queueing its request and bumping the wake counter\n");
	begin(0u, 7u, DTV_NVME_VWC_PRESENT, FAKE_ONCS, 16384u, 9u);
	pthread_mutex_init(&h.mutex, NULL);
	host_buf_make(&hb, 4u * 512u, 1u, 0u);
	host_req_fill(&h, &hb, DTV_NVME_OP_READ, 100u, 4u);
	req_prepare(&h);
	thread_start();

	/* Pause the completion thread at the gate of its next sleep_us. */
	pthread_mutex_lock(&g.mutex);
	g.gate_open = false;
	g.gate_held = false;
	g.gate_armed = true;
	while (!g.gate_held) {
		pthread_cond_wait(&g.gate_cond, &g.mutex);
	}
	pthread_mutex_unlock(&g.mutex);

	/* The submit, paused between queueing the request and bumping the counter: the real
	 * lock and the real list_add of dtv_nvme_submit. */
	fake_lock(NULL);
	list_add(&g_n.ready_head, &g_n.ready_tail, &h.req);

	/* Let the thread read, and wait for its reads to be done.  Without the read under the
	 * core's lock it sees the half-done submit at once and the strict check fires; with
	 * it, the thread blocks on the lock until the submit below completes, so the wait
	 * times out and the submit is completed here. */
	pthread_mutex_lock(&g.mutex);
	g.post_read_done = false;
	g.post_read_armed = true;
	g.gate_open = true;
	pthread_cond_signal(&g.gate_cond);
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_nsec += 500000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec += 1;
		deadline.tv_nsec -= 1000000000L;
	}
	while (!g.post_read_done) {
		if (pthread_cond_timedwait(&g.post_read_cond, &g.mutex, &deadline) == ETIMEDOUT) {
			break;
		}
	}
	pthread_mutex_unlock(&g.mutex);

	/* Complete the submit: the real feed_ready of dtv_nvme_submit, which bumps the counter
	 * and rings the doorbell, then the real unlock, wake and call_back, in the submit's
	 * order. */
	feed_ready(&g_n, &head, &tail);
	fake_unlock(NULL);
	wake(&g_n);
	call_back(&g_n, head);

	/* The request completes once, well, and the thread saw the bumped counter: its sleep
	 * was stale, not an idle sleep with a command in flight. */
	rc = req_wait(&h);
	CHECK(rc == DTV_NVME_OK);
	pthread_mutex_lock(&g.mutex);
	CHECK(g.stale_sleeps >= 1u);
	pthread_mutex_unlock(&g.mutex);
	thread_join();
	host_buf_free(&hb);
	CHECK(failures == f0);
}

/* ---- The scenarios, in order ----------------------------------------------------------------- */

int main(void)
{
	uint32_t i;

	memset(&g, 0, sizeof(g));
	pthread_mutex_init(&g.mutex, NULL);
	pthread_cond_init(&g.gate_cond, NULL);
	pthread_cond_init(&g.post_read_cond, NULL);
	g.next_bus = 0x100000ull;
	g.cap_mqes = 0x7fffu;
	g.disk = (uint8_t *)calloc(1, FAKE_DISK_BLOCKS * 512u);
	g.cache = (uint8_t *)calloc(1, FAKE_DISK_BLOCKS * 512u);
	g.cache_dirty = (bool *)calloc(FAKE_DISK_BLOCKS, sizeof(bool));
	if (g.disk == NULL || g.cache == NULL || g.cache_dirty == NULL) {
		return 2;
	}
	test_bringup();
	test_read_write();
	test_random();
	test_stuck();
	test_fatal();
	test_block_sizes();
	test_flush_shutdown();
	test_no_cache();
	test_refusals();
	test_identify_bits();
	test_buffers_given_back();
	test_wakeup_window();
	printf("%u checks, %u failed\n", checks, failures);
	/* What the fake holds is given back: the leak check at exit has nothing to find. */
	dtv_nvme_release(&g_n);
	for (i = 0u; i < g.nbufs; i++) {
		free(g.bufs[i].cpu);
		free(g.bufs[i].ram);
	}
	free(g.disk);
	free(g.cache);
	free(g.cache_dirty);
	return failures != 0u ? 1 : 0;
}
