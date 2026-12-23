/*
 * A fake V3D 7.1 with the two threads of its core apart, for the tests of the overlap
 * (dtvgpu_overlap=1): the binner and the renderer each run a job of their own, at their own
 * pace, and raise their interrupts in whatever order that gives.  Behind the register reads and
 * writes of iokit/Kernel/arm/dtv_v3d_hw.c; C and C++.
 *
 * The clock is the fake's: a register access takes 0.1 us of it, a delay and a wait what they
 * are asked for.  What a job does is written down before it is submitted (struct og_job), and
 * found again from the addresses of its lists.  What must never happen is a fault, printed
 * and counted:
 *   - a bin started with another on the binner, a render with another on the renderer;
 *   - a bin started before the render of a job it depends on has ended (og_job.after);
 *   - a render started with its tile lists not whole: no bin, or a reset since;
 *   - an overflow BO given to a bin while the lists of a job not rendered yet are in it, or
 *     left in PTB_BPOS from the job before (the lists of a job are in its BOs until the end of
 *     its render, which looks at every one of them);
 *   - the L2T flushed while it is being cleaned, or cleaned with a job on the core;
 *   - a job on the core whose memory was given back (og_job.gone).
 */
#ifndef DTV_V3D_OVERLAP_GPU_H
#define DTV_V3D_OVERLAP_GPU_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_v3d_hw.h"

#define OG_HUB ((uintptr_t)0x10000u)
#define OG_CORE ((uintptr_t)0x20000u)
#define OG_SMS ((uintptr_t)0x30000u)
#define OG_NEVER UINT64_MAX
#define OG_AFTER 4u

/* The clients of the MMU (Linux: drivers/gpu/drm/v3d/v3d_irq.c:188-198). */
#define OG_L2T 0x08u
#define OG_CLE 0x30u
#define OG_PTB 0x38u
#define OG_TLB 0x41u

/* How a stage of a job ends. */
enum og_end {
	OG_OK = 0,
	OG_HANG,     /* it does not */
	OG_VIO,	     /* it does, after an MMU violation */
	OG_VIO_HANG, /* it does not, after one */
};

struct og_job {
	/* What it does. */
	uint32_t id; /* its lists' addresses: og_args() */
	bool has_bin;
	bool eager; /* its last OUTOMEM comes with the end of the bin: it needed none */
	uint32_t bin_us;
	uint32_t render_us;
	uint32_t ooms; /* the overflow BOs its bin asks for */
	enum og_end bin_end;
	enum og_end render_end;
	uint32_t vio_client;
	uint32_t after[OG_AFTER]; /* the ids of jobs whose renders its bin needs, or 0 */
	/* What became of it. */
	bool binned; /* its tile lists are whole */
	bool rendered;
	bool gone;     /* its memory was given back */
	bool told;     /* an MMU violation that its driver may, or must, tell it */
	uint32_t bins; /* starts of its bin, and of its render */
	uint32_t renders;
	uint32_t lists;	 /* the overflow BOs its tile lists are in, a bit each */
	uint64_t bin_ns; /* when they started, and when they ended */
	uint64_t binned_ns;
	uint64_t render_ns;
	uint64_t rendered_ns;
};

/* One of the two threads of the core. */
struct og_unit {
	struct og_job *job; /* the last it was given */
	bool busy;
	bool starved;  /* the binner waits for memory */
	uint32_t left; /* what comes before the end: OUTOMEMs */
	bool vio;      /* a violation to raise at the end */
	uint64_t next; /* when something comes, or OG_NEVER */
	uint64_t step;
};

struct og_gpu {
	struct dtv_v3d_hw *hw;
	uint64_t now_ns;
	struct og_job *jobs; /* by their id, modulo njobs */
	uint32_t njobs;
	struct og_unit bin;
	struct og_unit render;
	uint32_t core_sts, core_msk, hub_sts, hub_msk;
	uint32_t vio_id, vio_addr;
	uint32_t bpoa, bpos;
	uint32_t ct0qba, ct1qba;
	struct og_job *owner[DTV_V3D_OVERFLOW_COUNT];
	uint32_t cleaning; /* reads until the clean of the caches is over */
	uint32_t writes;   /* to the core and the hub */
	uint32_t cleans;
	uint32_t mmu_flushes;
	uint32_t resets;
	uint32_t lost; /* interrupts that are not to come */
	uint32_t faults;
	bool prepared;
	uint32_t woken; /* og_wake(), from any thread */
	uint32_t sms;
	bool quiet;    /* no log */
	char log[512]; /* the last line of the driver's */
	/* Called with nothing of the driver's going on but its wait: other threads' time. */
	void (*others)(void *arg);
	void *others_arg;
	/* Whether a job that a bin needs was dropped with its connection: none waits for it. */
	bool (*dropped)(const struct og_job *job);
	uint32_t pt[16];
};

static inline uint64_t og_us(const struct og_gpu *g)
{
	return g->now_ns / 1000u;
}

static inline void __attribute__((format(printf, 2, 3))) og_fault(struct og_gpu *g,
								  const char *format, ...)
{
	va_list ap;

	g->faults++;
	printf("GPU at %llu us: ", (unsigned long long)og_us(g));
	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	printf("\n");
}

static inline struct og_job *og_job_of(struct og_gpu *g, uint32_t address)
{
	return &g->jobs[(address >> 8) % g->njobs];
}

/* The submission of a job: its lists are where its number says. */
static inline struct drm_v3d_submit_cl og_args(const struct og_job *job)
{
	struct drm_v3d_submit_cl args;

	memset(&args, 0, sizeof(args));
	args.bcl_start = job->id << 8;
	args.bcl_end = args.bcl_start + (job->has_bin ? 0x40u : 0u);
	args.rcl_start = (job->id << 8) | 0x80u;
	args.rcl_end = args.rcl_start + 0x40u;
	args.qma = 0x1000u;
	args.qms = 0x1000u;
	args.qts = 0x2000u;
	return args;
}

static inline void og_memory(struct og_gpu *g, const struct og_job *job, const char *what)
{
	if (job->gone) {
		og_fault(g, "%s of job %u, whose memory was given back", what, job->id);
	}
}

static inline void og_bin_start(struct og_gpu *g, uint32_t end)
{
	struct og_job *job = og_job_of(g, g->ct0qba);
	struct og_unit *u = &g->bin;

	if (g->ct0qba != job->id << 8 || end != g->ct0qba + 0x40u || !job->has_bin) {
		og_fault(g, "a bin list at %#x..%#x, nobody's", g->ct0qba, end);
		return;
	}
	if (u->busy) {
		og_fault(g, "job %u on the binner, which has job %u", job->id, u->job->id);
	}
	if (g->bpos != 0u) {
		og_fault(g, "job %u finds the overflow memory of the job before", job->id);
	}
	for (uint32_t i = 0u; i < OG_AFTER; i++) {
		const struct og_job *need = &g->jobs[job->after[i] % g->njobs];

		if (job->after[i] != 0u && !need->rendered &&
		    (g->dropped == NULL || !g->dropped(need))) {
			og_fault(g, "job %u is binned before the render of job %u, which it needs",
				 job->id, job->after[i]);
		}
	}
	og_memory(g, job, "the bin");
	if ((g->hub_sts & DTV_V3D_HUB_IRQ_MMU_PTI) != 0u) {
		job->told = true; /* one that nobody has read yet */
	}
	job->bins++;
	job->binned = false;
	job->lists = 0u;
	job->bin_ns = g->now_ns;
	u->job = job;
	u->busy = true;
	u->starved = false;
	u->left = job->ooms;
	u->vio = job->bin_end == OG_VIO || job->bin_end == OG_VIO_HANG;
	u->step = (uint64_t)job->bin_us * 1000u / (job->ooms + 1u) + 1u;
	u->next = g->now_ns + u->step;
}

static inline void og_render_start(struct og_gpu *g, uint32_t end)
{
	struct og_job *job = og_job_of(g, g->ct1qba);
	struct og_unit *u = &g->render;

	if (g->ct1qba != ((job->id << 8) | 0x80u) || end != g->ct1qba + 0x40u) {
		og_fault(g, "a render list at %#x..%#x, nobody's", g->ct1qba, end);
		return;
	}
	if (u->busy) {
		og_fault(g, "job %u on the renderer, which has job %u", job->id, u->job->id);
	}
	if (job->has_bin && !job->binned) {
		og_fault(g, "job %u is rendered without its tile lists", job->id);
	}
	og_memory(g, job, "the render");
	job->renders++;
	job->render_ns = g->now_ns;
	u->job = job;
	u->busy = true;
	u->vio = job->render_end == OG_VIO || job->render_end == OG_VIO_HANG;
	u->next = g->now_ns + (uint64_t)job->render_us * 1000u + 1u;
}

/* An MMU violation: the hub has room for one, and the other waits its turn. */
static inline bool og_violation(struct og_gpu *g, struct og_unit *u)
{
	const uint32_t client = u->job->vio_client;
	const bool one = client == OG_PTB || client == OG_TLB;

	if ((g->hub_sts & DTV_V3D_HUB_IRQ_MMU_PTI) != 0u) {
		u->next = g->now_ns + 500u;
		return false;
	}
	g->hub_sts |= DTV_V3D_HUB_IRQ_MMU_PTI;
	g->vio_id = client;
	g->vio_addr = u->job->id;
	u->vio = false;
	u->job->told = true;
	/* A client of both threads: the driver may tell the job of the other one too, as long
	 * as it has not read that job's end. */
	if (!one && g->bin.job != NULL &&
	    (g->bin.busy || (g->core_sts & DTV_V3D_CORE_IRQ_FLDONE) != 0u)) {
		g->bin.job->told = true;
	}
	if (!one && g->render.job != NULL &&
	    (g->render.busy || (g->core_sts & DTV_V3D_CORE_IRQ_FRDONE) != 0u)) {
		g->render.job->told = true;
	}
	return true;
}

static inline void og_bin_event(struct og_gpu *g)
{
	struct og_unit *u = &g->bin;
	struct og_job *job = u->job;

	og_memory(g, job, "the bin");
	if (u->left > 0u) {
		u->left--;
		g->core_sts |= DTV_V3D_CORE_IRQ_OUTOMEM;
		if (u->left != 0u || !job->eager) {
			u->starved = true;
			u->next = OG_NEVER;
			return;
		}
	}
	if (u->vio) {
		if (og_violation(g, u)) {
			u->next = job->bin_end == OG_VIO ? g->now_ns + 2000u : OG_NEVER;
		}
		return;
	}
	if (job->bin_end == OG_HANG) {
		u->next = OG_NEVER;
		return;
	}
	u->busy = false;
	u->next = OG_NEVER;
	job->binned = true;
	job->binned_ns = g->now_ns;
	g->core_sts |= DTV_V3D_CORE_IRQ_FLDONE;
}

static inline void og_render_event(struct og_gpu *g)
{
	struct og_unit *u = &g->render;
	struct og_job *job = u->job;

	og_memory(g, job, "the render");
	if (u->vio) {
		if (og_violation(g, u)) {
			u->next = job->render_end == OG_VIO ? g->now_ns + 2000u : OG_NEVER;
		}
		return;
	}
	if (job->render_end == OG_HANG) {
		u->next = OG_NEVER;
		return;
	}
	for (uint32_t i = 0u; i < DTV_V3D_OVERFLOW_COUNT; i++) {
		if ((job->lists & (1u << i)) != 0u) {
			if (g->owner[i] != job) {
				og_fault(g,
					 "the tile lists of job %u in overflow BO %u are job %u's",
					 job->id, i, g->owner[i] != NULL ? g->owner[i]->id : 0u);
			}
			g->owner[i] = NULL;
		}
	}
	u->busy = false;
	u->next = OG_NEVER;
	job->rendered = true;
	job->rendered_ns = g->now_ns;
	g->core_sts |= DTV_V3D_CORE_IRQ_FRDONE;
}

static inline bool og_pending(const struct og_gpu *g)
{
	return (g->core_sts & ~g->core_msk) != 0u || (g->hub_sts & ~g->hub_msk) != 0u;
}

/* The GPU runs until `until`, or until it has an interrupt to give when `stop`. */
static inline bool og_run(struct og_gpu *g, uint64_t until, bool stop)
{
	for (;;) {
		uint64_t next = until;

		if (stop && og_pending(g)) {
			return true;
		}
		next = g->bin.busy && g->bin.next < next ? g->bin.next : next;
		next = g->render.busy && g->render.next < next ? g->render.next : next;
		g->now_ns = next > g->now_ns ? next : g->now_ns;
		if (g->bin.busy && g->bin.next <= g->now_ns) {
			og_bin_event(g);
		} else if (g->render.busy && g->render.next <= g->now_ns) {
			og_render_event(g);
		} else if (g->now_ns >= until) {
			return false;
		}
	}
}

static inline void og_feed(struct og_gpu *g, uint32_t size)
{
	struct og_job *job = g->bin.job;
	uint32_t i = 0u;

	g->bpos = size;
	if (size == 0u) {
		return;
	}
	while (i < DTV_V3D_OVERFLOW_COUNT && g->hw->overflow[i].gpu_offset != g->bpoa) {
		i++;
	}
	if (i == DTV_V3D_OVERFLOW_COUNT || size != DTV_V3D_OVERFLOW_BYTES) {
		og_fault(g, "overflow memory at %#x, %u bytes: nobody's", g->bpoa, size);
		return;
	}
	if (job == NULL) {
		og_fault(g, "overflow memory without a bin");
		return;
	}
	if (g->owner[i] != NULL) {
		og_fault(g, "overflow BO %u for job %u: the tile lists of job %u are in it", i,
			 job->id, g->owner[i]->id);
	}
	g->owner[i] = job;
	job->lists |= 1u << i;
	if (g->bin.busy && g->bin.starved) {
		g->bin.starved = false;
		g->bin.next = g->now_ns + g->bin.step;
		g->bpos = 0u; /* taken */
	}
}

static inline void og_reset(struct og_gpu *g)
{
	struct og_unit *const units[] = {&g->bin, &g->render};

	g->resets++;
	for (uint32_t i = 0u; i < 2u; i++) {
		units[i]->busy = false;
		units[i]->starved = false;
		units[i]->next = OG_NEVER;
		units[i]->job = NULL;
	}
	for (uint32_t i = 0u; i < DTV_V3D_OVERFLOW_COUNT; i++) {
		g->owner[i] = NULL;
	}
	for (uint32_t i = 0u; i < g->njobs; i++) {
		g->jobs[i].binned = false; /* no list survives it */
	}
	g->core_sts = 0u;
	g->hub_sts = 0u;
	g->bpos = 0u;
	g->cleaning = 0u;
}

static inline uint32_t og_read(void *ctx, uintptr_t base, uint32_t offset)
{
	struct og_gpu *g = (struct og_gpu *)ctx;

	(void)og_run(g, g->now_ns + 100u, false);
	if (base == OG_SMS) {
		return offset == DTV_V3D_SMS_REE_CS ? g->sms : 0u;
	}
	if (base == OG_HUB) {
		switch (offset) {
		case DTV_V3D_HUB_INT_STS:
			return g->hub_sts;
		case DTV_V3D_HUB_INT_MSK_STS:
			return g->hub_msk;
		case DTV_V3D_MMU_VIO_ID:
			return g->vio_id;
		case DTV_V3D_MMU_VIO_ADDR:
			return g->vio_addr;
		default:
			return 0u; /* the MMU's flushes end at once */
		}
	}
	switch (offset) {
	case DTV_V3D_CORE_INT_STS:
		return g->core_sts;
	case DTV_V3D_CORE_INT_MSK_STS:
		return g->core_msk;
	case DTV_V3D_CORE_L2TCACTL:
		if (g->cleaning != 0u) {
			g->cleaning--;
			return DTV_V3D_L2TCACTL_FLS | DTV_V3D_L2TCACTL_TMUWCF;
		}
		return 0u;
	default:
		return 0u;
	}
}

static inline void og_write(void *ctx, uintptr_t base, uint32_t offset, uint32_t val)
{
	struct og_gpu *g = (struct og_gpu *)ctx;

	(void)og_run(g, g->now_ns + 100u, false);
	g->writes++;
	if (base == OG_SMS) {
		if (offset == DTV_V3D_SMS_REE_CS) {
			og_reset(g);
		}
		return;
	}
	if (base == OG_HUB) {
		switch (offset) {
		case DTV_V3D_HUB_INT_CLR:
			g->hub_sts &= ~val;
			break;
		case DTV_V3D_HUB_INT_MSK_SET:
			g->hub_msk |= val;
			break;
		case DTV_V3D_HUB_INT_MSK_CLR:
			g->hub_msk &= ~val;
			break;
		case DTV_V3D_MMUC_CTL:
			g->mmu_flushes += (val & DTV_V3D_MMUC_FLUSH) != 0u ? 1u : 0u;
			break;
		default:
			break;
		}
		return;
	}
	switch (offset) {
	case DTV_V3D_CORE_INT_CLR:
		g->core_sts &= ~val;
		break;
	case DTV_V3D_CORE_INT_MSK_SET:
		g->core_msk |= val;
		break;
	case DTV_V3D_CORE_INT_MSK_CLR:
		g->core_msk &= ~val;
		break;
	case DTV_V3D_CORE_L2TCACTL:
		if (g->cleaning != 0u) {
			og_fault(g, "the L2T written while it is being cleaned");
		}
		if ((val & DTV_V3D_L2TCACTL_TMUWCF) != 0u ||
		    (val & DTV_V3D_L2TCACTL_FLM_CLEAN) == DTV_V3D_L2TCACTL_FLM_CLEAN) {
			if (g->bin.busy || g->render.busy) {
				og_fault(g, "the caches cleaned with a job on the core");
			}
			g->cleaning = 2u;
			g->cleans++;
		}
		break;
	case DTV_V3D_PTB_BPOA:
		g->bpoa = val;
		break;
	case DTV_V3D_PTB_BPOS:
		og_feed(g, val);
		break;
	case DTV_V3D_CLE_CT0QBA:
		g->ct0qba = val;
		break;
	case DTV_V3D_CLE_CT0QEA:
		og_bin_start(g, val);
		break;
	case DTV_V3D_CLE_CT1QBA:
		g->ct1qba = val;
		break;
	case DTV_V3D_CLE_CT1QEA:
		og_render_start(g, val);
		break;
	default:
		break;
	}
}

static inline void og_others(struct og_gpu *g)
{
	if (g->others != NULL) {
		g->others(g->others_arg);
	}
}

static inline void og_delay_us(void *ctx, uint32_t us)
{
	struct og_gpu *g = (struct og_gpu *)ctx;

	og_others(g);
	(void)og_run(g, g->now_ns + (uint64_t)us * 1000u, false);
}

static inline uint64_t og_now_us(void *ctx)
{
	return og_us((const struct og_gpu *)ctx);
}

static inline uint64_t og_now_ticks(void *ctx)
{
	return ((const struct og_gpu *)ctx)->now_ns;
}

static inline int og_alloc(void *ctx, size_t size, size_t align, uint64_t mask, bool uncached,
			   struct dtv_v3d_contig *out)
{
	(void)ctx, (void)size, (void)align, (void)mask, (void)uncached, (void)out;
	return DTV_V3D_ERR_NOMEM;
}

static inline void og_free(void *ctx, struct dtv_v3d_contig *buf)
{
	(void)ctx, (void)buf;
}

static inline void __attribute__((format(printf, 2, 3))) og_log(void *ctx, const char *format, ...)
{
	struct og_gpu *g = (struct og_gpu *)ctx;
	va_list ap;

	va_start(ap, format);
	(void)vsnprintf(g->log, sizeof(g->log), format, ap);
	va_end(ap);
	if (!g->quiet) {
		fputs(g->log, stdout);
	}
}

static inline void og_barrier(void *ctx)
{
	(void)ctx;
}

static inline void og_wait_prepare(void *ctx, uint32_t timeout_us)
{
	struct og_gpu *g = (struct og_gpu *)ctx;

	if (g->prepared) {
		og_fault(g, "a wait prepared twice");
	}
	(void)timeout_us;
	g->prepared = true;
	/* As assert_wait(): a wake-up from here on ends the wait, one before does not. */
	__atomic_store_n(&g->woken, 0u, __ATOMIC_RELEASE);
	og_others(g);
}

static inline void og_wait_cancel(void *ctx)
{
	((struct og_gpu *)ctx)->prepared = false;
}

static inline bool og_wait_block(void *ctx)
{
	struct og_gpu *g = (struct og_gpu *)ctx;
	const uint64_t until = g->now_ns + 2000000u;

	if (!g->prepared) {
		og_fault(g, "a wait that was not prepared");
	}
	g->prepared = false;
	if (g->lost != 0u) {
		g->lost--;
		(void)og_run(g, until, false);
		return false;
	}
	while (g->now_ns < until) {
		const uint64_t slice = g->now_ns + 20000u;

		if (__atomic_load_n(&g->woken, __ATOMIC_ACQUIRE) != 0u) {
			return true;
		}
		if (og_run(g, slice < until ? slice : until, true) && dtv_v3d_hw_irq(g->hw) != 0u) {
			(void)og_run(g, g->now_ns + 3000u, false); /* from there to the thread */
			return true;
		}
		og_others(g);
	}
	return false;
}

/* What the kernel's thread_wakeup() of the interrupt's event does. */
static inline void og_wake(struct og_gpu *g)
{
	__atomic_store_n(&g->woken, 1u, __ATOMIC_RELEASE);
}

/* The driver's core over the fake, as its start leaves it, with no allocation. */
static inline void og_start(struct og_gpu *g, struct dtv_v3d_hw *hw, struct dtv_v3d_ops *ops,
			    struct og_job *jobs, uint32_t njobs, bool irq)
{
	memset(g, 0, sizeof(*g));
	g->hw = hw;
	g->now_ns = 1000000u;
	g->jobs = jobs;
	g->njobs = njobs;
	g->bin.next = OG_NEVER;
	g->render.next = OG_NEVER;
	memset(ops, 0, sizeof(*ops));
	ops->read32 = og_read;
	ops->write32 = og_write;
	ops->delay_us = og_delay_us;
	ops->now_us = og_now_us;
	ops->alloc_contig = og_alloc;
	ops->free_contig = og_free;
	ops->log = og_log;
	ops->barrier = og_barrier;
	ops->wait_prepare = og_wait_prepare;
	ops->wait_block = og_wait_block;
	ops->wait_cancel = og_wait_cancel;
	ops->now_ticks = og_now_ticks;
	memset(hw, 0, sizeof(*hw));
	hw->ops = ops;
	hw->ctx = g;
	hw->bases.hub = OG_HUB;
	hw->bases.core0 = OG_CORE;
	hw->bases.sms = OG_SMS;
	hw->started = true;
	hw->ver = 71u;
	hw->va_width = 32u;
	hw->q57_logged = true;
	hw->q57_hub_logged = true;
	hw->pt.virt = g->pt;
	for (uint32_t i = 0u; i < DTV_V3D_OVERFLOW_COUNT; i++) {
		hw->overflow[i].gpu_offset = 0x40000000u + i * DTV_V3D_OVERFLOW_BYTES;
	}
	dtv_v3d_hw_set_irq_mode(hw, irq);
}

#endif /* DTV_V3D_OVERLAP_GPU_H */
