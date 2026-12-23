/*
 * The overlap of two CL jobs (the boot argument dtvgpu_overlap=1) on a fake GPU: a job is binned
 * while the one before renders.  iokit/Kernel/arm/dtv_v3d_hw.c and dtv_v3d_queue.c as the patches
 * leave them, over tests/dtv_v3d_overlap_gpu.h, in one thread and on its clock:
 *   - by itself, the hardware core: each way a bin beside a render can go, with the statuses
 *     of both jobs, behind the interrupt waits and by polling;
 *   - with the queue, many random jobs of several connections, run by a worker written here
 *     after the one of DtvV3DQueue.cpp and DtvV3D.cpp (dtv_v3d_overlap_threads.cpp runs those).
 *
 * Usage: dtv_v3d_overlap_host [SEEDS [FIRST]].  The last line is "N checks, F failed".
 */
#include "dtv_v3d_overlap_gpu.h"
#include "dtv_v3d_queue.h"

static unsigned long checks, failures;

#define CHECK(condition, ...)                                                                      \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s: ", __func__, __LINE__, #condition);                \
			printf(__VA_ARGS__);                                                       \
			printf("\n");                                                              \
		}                                                                                  \
	} while (0)

/* ---- The hardware core by itself ------------------------------------------------------------- */

struct rig {
	struct og_gpu gpu;
	struct dtv_v3d_hw hw;
	struct dtv_v3d_ops ops;
	struct og_job job[8];
	struct drm_v3d_submit_cl args[8];
	uint32_t next;	  /* the job binned beside the render, or 0: none is there */
	uint32_t late;	  /* the one that comes later, ... */
	uint64_t late_ns; /* ... at this time, or 0 */
	uint32_t asked;
	int beside_rc;
	const char *how;
};

static void rig_bin_next(void *arg)
{
	struct rig *r = arg;

	r->asked++;
	if (r->next != 0u) {
		r->beside_rc = dtv_v3d_hw_bin_beside(&r->hw, &r->args[r->next]);
		r->next = 0u;
	}
}

static void rig_others(void *arg)
{
	struct rig *r = arg;

	if (r->late != 0u && r->gpu.now_ns >= r->late_ns) {
		r->next = r->late;
		r->late = 0u;
		dtv_v3d_hw_nudge(&r->hw);
		og_wake(&r->gpu);
	}
}

/* Two jobs, 1 and 2, of 100 us of bin and 1000 of render each, and a third. */
static void rig_start(struct rig *r, bool irq)
{
	memset(r, 0, sizeof(*r));
	og_start(&r->gpu, &r->hw, &r->ops, r->job, 8u, irq);
	r->gpu.quiet = true;
	r->gpu.others = rig_others;
	r->gpu.others_arg = r;
	r->how = irq ? "interrupts" : "polling";
	for (uint32_t i = 1u; i < 8u; i++) {
		r->job[i].id = i;
		r->job[i].has_bin = true;
		r->job[i].bin_us = 100u;
		r->job[i].render_us = 1000u;
	}
	dtv_v3d_hw_set_overlap(&r->hw, rig_bin_next, r);
}

/* Job `id` by the way its submission takes: finished when it was binned early. */
static int rig_run(struct rig *r, uint32_t id)
{
	if (dtv_v3d_hw_is_early(&r->hw, &r->args[id])) {
		return dtv_v3d_hw_finish_cl(&r->hw, &r->args[id]);
	}
	return dtv_v3d_hw_submit_cl(&r->hw, &r->args[id]);
}

static void rig_args(struct rig *r)
{
	for (uint32_t i = 1u; i < 8u; i++) {
		r->args[i] = og_args(&r->job[i]);
	}
}

/* The two jobs, the second binned beside the first; the reset one of them wants in between. */
static void rig_pair(struct rig *r, int *first, int *second)
{
	rig_args(r);
	r->next = 2u;
	*first = rig_run(r, 1u);
	if (r->hw.reset_wanted) {
		CHECK(dtv_v3d_hw_reset(&r->hw) == DTV_V3D_OK, "%s", r->how);
	}
	*second = rig_run(r, 2u);
	if (r->hw.reset_wanted) {
		CHECK(dtv_v3d_hw_reset(&r->hw) == DTV_V3D_OK, "%s", r->how);
	}
}

/* After whatever came before: the GPU does a job as ever, and no overflow BO is lost. */
static void rig_end(struct rig *r)
{
	r->next = 0u;
	r->job[3].ooms = DTV_V3D_OVERFLOW_COUNT;
	CHECK(r->hw.early == NULL && r->hw.front == NULL, "%s", r->how);
	CHECK(rig_run(r, 3u) == DTV_V3D_OK && r->job[3].rendered, "%s: a job after it", r->how);
	CHECK(r->hw.overflow_used == DTV_V3D_OVERFLOW_COUNT, "%s: with the whole pool", r->how);
	CHECK(!r->hw.reset_wanted, "%s", r->how);
	CHECK(r->gpu.faults == 0u, "%s: %u faults of the GPU", r->how, r->gpu.faults);
}

static void test_beside(bool irq)
{
	struct rig r;
	int a, b;

	rig_start(&r, irq);
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_OK && b == DTV_V3D_OK && r.beside_rc == DTV_V3D_OK, "%d %d", a, b);
	CHECK(r.asked == 2u, "%s: asked once a render: %u", r.how, r.asked);
	CHECK(r.job[2].bin_ns > r.job[1].render_ns && r.job[2].binned_ns < r.job[1].rendered_ns,
	      "%s: the bin is under the render", r.how);
	CHECK(r.job[2].render_ns > r.job[1].rendered_ns, "%s: one render after the other", r.how);
	/* Two bins and two renders are 2200 us; the second bin takes none of its own. */
	CHECK(r.job[2].rendered_ns - r.job[1].bin_ns < 2150000u, "%s: %llu ns", r.how,
	      (unsigned long long)(r.job[2].rendered_ns - r.job[1].bin_ns));
	CHECK(r.job[1].bins == 1u && r.job[2].bins == 1u && r.job[2].renders == 1u, "%s", r.how);
	/* The times of each are its own. */
	CHECK(r.hw.last_bin_us >= 100u && r.hw.last_bin_us < 160u, "%s: %llu us", r.how,
	      (unsigned long long)r.hw.last_bin_us);
	CHECK(r.hw.last_render_us >= 1000u && r.hw.last_render_us < 1100u, "%s: %llu us", r.how,
	      (unsigned long long)r.hw.last_render_us);
	rig_end(&r);
}

/* What the first job had beside it, by the end of its render. */
static void test_account(bool irq)
{
	struct rig r;

	rig_start(&r, irq);
	rig_args(&r);
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && r.hw.beside.jobs == 0u, "%s: alone", r.how);
	r.next = 2u;
	CHECK(rig_run(&r, 3u) == DTV_V3D_OK, "%s", r.how);
	CHECK(r.hw.beside.jobs == 1u && r.hw.beside.us >= 100u && r.hw.beside.us < 160u &&
		  r.hw.beside.starved == 0u && !dtv_v3d_hw_bin_runs(&r.hw),
	      "%s: %llu us", r.how, (unsigned long long)r.hw.beside.us);
	/* A bin of 3 ms under a render of 1: the first of them, and it runs still. */
	r.job[4].bin_us = 3000u;
	r.next = 4u;
	CHECK(rig_run(&r, 2u) == DTV_V3D_OK, "%s", r.how);
	CHECK(r.hw.beside.jobs == 1u && r.hw.beside.us >= 950u && r.hw.beside.us < 1100u &&
		  dtv_v3d_hw_bin_runs(&r.hw),
	      "%s: %llu us", r.how, (unsigned long long)r.hw.beside.us);
	CHECK(dtv_v3d_hw_is_early(&r.hw, &r.args[4]) && !dtv_v3d_hw_is_early(&r.hw, &r.args[2]),
	      "%s", r.how);
	/* Another job is refused meanwhile, and leaves no mark. */
	CHECK(dtv_v3d_hw_submit_cl(&r.hw, &r.args[5]) == DTV_V3D_ERR_BUSY && r.job[5].bins == 0u &&
		  r.hw.beside.jobs == 0u,
	      "%s", r.how);
	/* The bin alone, for a present that waits: then the GPU is idle. */
	dtv_v3d_hw_finish_bin(&r.hw);
	CHECK(!dtv_v3d_hw_bin_runs(&r.hw) && !r.gpu.bin.busy && !r.gpu.render.busy &&
		  r.job[4].renders == 0u,
	      "%s", r.how);
	og_delay_us(&r.gpu, 700u);
	CHECK(rig_run(&r, 4u) == DTV_V3D_OK && r.job[4].bins == 1u && r.job[4].rendered, "%s",
	      r.how);
	CHECK(r.hw.last_render_us >= 1000u && r.hw.last_render_us < 1100u,
	      "%s: the present between is not its render's time: %llu us", r.how,
	      (unsigned long long)r.hw.last_render_us);
	rig_end(&r);
}

/* A job that comes in the middle of the render, or is not there: asked for once a nudge. */
static void test_nudge(bool irq)
{
	struct rig r;

	rig_start(&r, irq);
	rig_args(&r);
	r.late = 2u;
	r.late_ns = r.gpu.now_ns + 600000u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK, "%s", r.how);
	CHECK(r.asked == 2u && r.job[2].bin_ns > r.job[1].render_ns + 400000u &&
		  r.job[2].bin_ns < r.job[1].rendered_ns - 300000u,
	      "%s: asked %u times", r.how, r.asked);
	CHECK(rig_run(&r, 2u) == DTV_V3D_OK && r.job[2].bins == 1u, "%s", r.how);
	/* One that came before the render, in the bin: the first question finds it. */
	r.asked = 0u;
	r.late = 5u;
	r.late_ns = r.gpu.now_ns + 50000u;
	CHECK(rig_run(&r, 4u) == DTV_V3D_OK && r.asked == 1u, "%s: %u", r.how, r.asked);
	CHECK(rig_run(&r, 5u) == DTV_V3D_OK && r.job[5].bins == 1u, "%s", r.how);
	/* The overlap off: nobody is asked. */
	dtv_v3d_hw_set_overlap(&r.hw, NULL, NULL);
	r.asked = 0u;
	r.late = 7u;
	r.late_ns = r.gpu.now_ns + 200000u;
	CHECK(rig_run(&r, 6u) == DTV_V3D_OK && r.asked == 0u && r.hw.early == NULL, "%s", r.how);
	rig_end(&r);
}

/* Memory: the BOs of the bin beside a render are none of that render's. */
static void test_overflow(bool irq)
{
	struct rig r;
	int a, b;

	/* Room for both: 20 and 12. */
	rig_start(&r, irq);
	r.job[1].ooms = 20u;
	r.job[2].ooms = 12u;
	rig_args(&r);
	r.next = 2u;
	a = rig_run(&r, 1u);
	CHECK(a == DTV_V3D_OK && r.hw.overflow_used == 20u && r.hw.beside.starved == 0u,
	      "%s: %d, %u BOs", r.how, a, r.hw.overflow_used);
	CHECK(r.job[1].lists == 0xfffffu && r.job[2].lists == 0xfff00000u, "%s: %#x %#x", r.how,
	      r.job[1].lists, r.job[2].lists);
	b = rig_run(&r, 2u);
	CHECK(b == DTV_V3D_OK && r.hw.overflow_used == 12u, "%s: %d", r.how, b);
	rig_end(&r);

	/* None left for the second: it waits for the end of the render, and goes on. */
	rig_start(&r, irq);
	r.job[1].ooms = 25u;
	r.job[2].ooms = 10u;
	rig_args(&r);
	r.next = 2u;
	a = rig_run(&r, 1u);
	CHECK(a == DTV_V3D_OK && r.hw.beside.starved == 1u && dtv_v3d_hw_bin_runs(&r.hw), "%s: %d",
	      r.how, a);
	CHECK(r.job[2].lists == 0xfe000001u, "%s: fed at the end of the render: %#x", r.how,
	      r.job[2].lists);
	b = rig_run(&r, 2u);
	CHECK(b == DTV_V3D_OK && r.hw.overflow_used == 10u && r.job[2].bins == 1u, "%s: %d, %u",
	      r.how, b, r.hw.overflow_used);
	CHECK(r.gpu.resets == 0u, "%s", r.how);
	rig_end(&r);

	/* The binner may ask before it needs it, and end without: nothing is waited for. */
	rig_start(&r, irq);
	r.job[1].ooms = DTV_V3D_OVERFLOW_COUNT;
	r.job[2].ooms = 1u;
	r.job[2].eager = true;
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_OK && b == DTV_V3D_OK && r.job[2].lists == 0u && r.gpu.resets == 0u,
	      "%s: %d %d", r.how, a, b);
	rig_end(&r);

	/* More than there is, for one job alone: it fails, beside a render as by itself. */
	for (uint32_t used = 0u; used < 2u; used++) {
		rig_start(&r, irq);
		r.job[1].ooms = used * 5u;
		r.job[2].ooms = DTV_V3D_OVERFLOW_COUNT + 1u;
		rig_pair(&r, &a, &b);
		CHECK(a == DTV_V3D_OK && b == DTV_V3D_ERR_NOMEM && r.gpu.resets == 1u &&
			  r.job[2].bins == 1u,
		      "%s: %d %d, %u resets", r.how, a, b, r.gpu.resets);
		rig_end(&r);
	}
}

/* A job whose render another's bin may not run beside. */
static void test_not_beside(bool irq)
{
	struct rig r;

	/* The caches are cleaned at the end of the first. */
	rig_start(&r, irq);
	rig_args(&r);
	r.args[1].flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
	r.next = 2u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && r.asked == 0u && r.gpu.cleans == 2u &&
		  r.hw.early == NULL,
	      "%s: asked %u times", r.how, r.asked);
	r.next = 0u;

	/* The first met a violation: in its bin, then in its render, before a job came. */
	r.job[4].bin_end = OG_VIO;
	r.job[4].vio_client = OG_PTB;
	r.next = 2u;
	r.asked = 0u;
	CHECK(rig_run(&r, 4u) == DTV_V3D_ERR_IO && r.asked == 0u, "%s: %u", r.how, r.asked);

	/* Nothing to bin, or what the core refuses: nothing is written. */
	r.next = 0u;
	CHECK(dtv_v3d_hw_bin_beside(&r.hw, &r.args[2]) == DTV_V3D_ERR_INVAL &&
		  dtv_v3d_hw_finish_cl(&r.hw, &r.args[2]) == DTV_V3D_ERR_INVAL &&
		  r.job[2].bins == 0u,
	      "%s: no render is there", r.how);
	r.args[5].bcl_end = r.args[5].bcl_start;
	r.next = 5u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK, "%s", r.how);
	r.args[1].flags = 0u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && r.beside_rc == DTV_V3D_ERR_INVAL &&
		  r.hw.early == NULL,
	      "%s: no bin list", r.how);
	r.args[6].perfmon_id = 1u;
	r.next = 6u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && r.beside_rc == DTV_V3D_ERR_UNSUPPORTED &&
		  r.hw.early == NULL && r.job[6].bins == 0u,
	      "%s: refused", r.how);
	CHECK(rig_run(&r, 6u) == DTV_V3D_ERR_UNSUPPORTED && r.hw.beside.jobs == 0u, "%s", r.how);
	rig_end(&r);
}

/* An MMU violation in one of the two stages: whose it is, by the client that made it. */
static void test_violations(bool irq)
{
	static const struct {
		uint32_t client;
		bool of_bin; /* made by the second job's bin, else by the first one's render */
		int first;
		int second;
	} cases[] = {
	    {OG_PTB, true, DTV_V3D_OK, DTV_V3D_ERR_IO},
	    {OG_TLB, false, DTV_V3D_ERR_IO, DTV_V3D_OK},
	    {OG_CLE, true, DTV_V3D_ERR_IO, DTV_V3D_ERR_IO},
	    {OG_CLE, false, DTV_V3D_ERR_IO, DTV_V3D_ERR_IO},
	    {OG_L2T, true, DTV_V3D_ERR_IO, DTV_V3D_ERR_IO},
	    {OG_L2T, false, DTV_V3D_ERR_IO, DTV_V3D_ERR_IO},
	};
	struct rig r;
	int a, b;

	for (uint32_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
		/* The render's comes at its end: the bin is there still. */
		rig_start(&r, irq);
		r.job[2].bin_us = cases[i].of_bin ? 100u : 1500u;
		r.job[cases[i].of_bin ? 2u : 1u].vio_client = cases[i].client;
		if (cases[i].of_bin) {
			r.job[2].bin_end = OG_VIO;
		} else {
			r.job[1].render_end = OG_VIO;
		}
		rig_args(&r);
		r.next = 2u;
		a = rig_run(&r, 1u);
		CHECK(a == cases[i].first && r.hw.job_vios == (a != DTV_V3D_OK ? 1u : 0u),
		      "%s, "
		      "case %u: %d, %u violations",
		      r.how, i, a, r.hw.job_vios);
		CHECK(a == DTV_V3D_OK || (r.hw.job_vio_id == cases[i].client &&
					  r.hw.job_vio_addr == (cases[i].of_bin ? 2u : 1u)),
		      "%s, case %u", r.how, i);
		b = rig_run(&r, 2u);
		CHECK(b == cases[i].second && r.hw.job_vios == (b != DTV_V3D_OK ? 1u : 0u),
		      "%s, "
		      "case %u: %d, %u violations",
		      r.how, i, b, r.hw.job_vios);
		CHECK(r.gpu.resets == 0u && !r.hw.reset_wanted && r.job[2].bins == 1u, "%s", r.how);
		rig_end(&r);
	}

	/* The bin is over: the violation of the render is the first job's alone. */
	rig_start(&r, irq);
	r.job[1].render_end = OG_VIO;
	r.job[1].vio_client = OG_CLE;
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_ERR_IO && b == DTV_V3D_OK, "%s: %d %d", r.how, a, b);
	rig_end(&r);
}

/* A stage that does not end: whose the timeout is, and what becomes of the other job. */
static void test_hangs(bool irq)
{
	struct rig r;
	int a, b;

	/* The first one's render: the second was binned, or is being: once more after the reset. */
	for (uint32_t i = 0u; i < 2u; i++) {
		rig_start(&r, irq);
		r.job[1].render_end = OG_HANG;
		if (i == 1u) {
			/* It waits for memory of the render that does not end. */
			r.job[1].ooms = DTV_V3D_OVERFLOW_COUNT;
			r.job[2].ooms = 1u;
		}
		rig_pair(&r, &a, &b);
		CHECK(a == DTV_V3D_ERR_TIMEOUT && b == DTV_V3D_OK, "%s: %d %d", r.how, a, b);
		CHECK(r.gpu.resets == 1u && r.job[2].bins == 2u && r.job[2].renders == 1u &&
			  r.job[2].rendered,
		      "%s: binned %u times", r.how, r.job[2].bins);
		rig_end(&r);
	}

	/* The second one's bin: the first ends well, and the second has its own time. */
	rig_start(&r, irq);
	r.job[2].bin_end = OG_HANG;
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_OK && b == DTV_V3D_ERR_TIMEOUT, "%s: %d %d", r.how, a, b);
	CHECK(r.gpu.resets == 1u && r.job[2].bins == 1u && r.job[2].renders == 0u, "%s", r.how);
	rig_end(&r);

	/* The same, a present waiting: the bin's timeout is its job's, told in its turn. */
	rig_start(&r, irq);
	r.job[2].bin_end = OG_HANG;
	rig_args(&r);
	r.next = 2u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && dtv_v3d_hw_bin_runs(&r.hw), "%s", r.how);
	dtv_v3d_hw_finish_bin(&r.hw);
	CHECK(r.hw.reset_wanted && !dtv_v3d_hw_bin_runs(&r.hw), "%s", r.how);
	CHECK(dtv_v3d_hw_reset(&r.hw) == DTV_V3D_OK, "%s", r.how);
	CHECK(dtv_v3d_hw_is_early(&r.hw, &r.args[2]) && rig_run(&r, 2u) == DTV_V3D_ERR_TIMEOUT &&
		  r.job[2].bins == 1u,
	      "%s", r.how);
	rig_end(&r);

	/* The second one's render, long after the first. */
	rig_start(&r, irq);
	r.job[2].render_end = OG_HANG;
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_OK && b == DTV_V3D_ERR_TIMEOUT && r.gpu.resets == 1u, "%s: %d %d", r.how,
	      a, b);
	rig_end(&r);

	/*
	 * A violation holds the bin of the second for good: it has 500 ms, and the render of the
	 * first, of 800, goes on to its end; the reset is after it.
	 */
	rig_start(&r, irq);
	r.job[1].render_us = 800000u;
	r.job[2].bin_end = OG_VIO_HANG;
	r.job[2].vio_client = OG_PTB;
	rig_args(&r);
	r.next = 2u;
	a = rig_run(&r, 1u);
	CHECK(a == DTV_V3D_OK && r.hw.reset_wanted && r.job[1].rendered && r.gpu.resets == 0u,
	      "%s: %d", r.how, a);
	CHECK(!dtv_v3d_hw_bin_runs(&r.hw), "%s: nothing to wait for", r.how);
	CHECK(dtv_v3d_hw_reset(&r.hw) == DTV_V3D_OK, "%s", r.how);
	b = rig_run(&r, 2u);
	CHECK(b == DTV_V3D_ERR_TIMEOUT && r.hw.job_vios == 1u && r.job[2].bins == 1u &&
		  !r.hw.reset_wanted,
	      "%s: %d", r.how, b);
	rig_end(&r);

	/* The first hangs, and the bin of the second is at fault too: it is not done again. */
	rig_start(&r, irq);
	r.job[1].render_end = OG_HANG;
	r.job[2].bin_end = OG_VIO;
	r.job[2].vio_client = OG_PTB;
	rig_pair(&r, &a, &b);
	CHECK(a == DTV_V3D_ERR_TIMEOUT && b == DTV_V3D_ERR_IO && r.job[2].bins == 1u,
	      "%s: %d %d, binned %u times", r.how, a, b, r.job[2].bins);
	rig_end(&r);
}

/* A reset that a present does between the two (the TFU stuck): the second begins again. */
static void test_reset_between(bool irq)
{
	struct rig r;

	rig_start(&r, irq);
	rig_args(&r);
	r.next = 2u;
	CHECK(rig_run(&r, 1u) == DTV_V3D_OK && dtv_v3d_hw_is_early(&r.hw, &r.args[2]), "%s", r.how);
	CHECK(dtv_v3d_hw_reset(&r.hw) == DTV_V3D_OK, "%s", r.how);
	CHECK(!dtv_v3d_hw_is_early(&r.hw, &r.args[2]), "%s", r.how);
	CHECK(rig_run(&r, 2u) == DTV_V3D_OK && r.job[2].bins == 2u && r.job[2].rendered, "%s",
	      r.how);
	rig_end(&r);
}

/* An interrupt that does not come: the wait's own end, 2 ms later, finds the bits. */
static void test_lost_interrupts(void)
{
	struct rig r;
	int a, b;

	for (uint32_t lost = 1u; lost < 6u; lost++) {
		rig_start(&r, true);
		r.job[2].ooms = 1u;
		r.gpu.lost = lost;
		rig_pair(&r, &a, &b);
		CHECK(a == DTV_V3D_OK && b == DTV_V3D_OK && r.gpu.resets == 0u, "%u lost: %d %d",
		      lost, a, b);
		rig_end(&r);
	}
}

/* The writes of a pair of jobs, one after the other: the same, in the same order, with the
 * overlap off and with nothing to bin; and with one binned, its bin's under the render. */
#define WRITES 64u
struct write_log {
	uint32_t n;
	uint32_t offset[WRITES];
	uint32_t val[WRITES];
};
static struct write_log *writes;

static void logged_write(void *ctx, uintptr_t base, uint32_t offset, uint32_t val)
{
	const bool mask = base == OG_CORE && (offset == DTV_V3D_CORE_INT_MSK_SET ||
					      offset == DTV_V3D_CORE_INT_MSK_CLR);

	if (writes != NULL && writes->n < WRITES && !mask) {
		writes->offset[writes->n] = offset;
		writes->val[writes->n++] = val;
	}
	og_write(ctx, base, offset, val);
}

static void test_writes(void)
{
	static const uint32_t beside[] = {
	    /* the first job's bin, then its render */
	    DTV_V3D_PTB_BPOS,
	    DTV_V3D_CORE_L2TCACTL,
	    DTV_V3D_CORE_SLCACTL,
	    DTV_V3D_CLE_CT0QMA,
	    DTV_V3D_CLE_CT0QMS,
	    DTV_V3D_CLE_CT0QTS,
	    DTV_V3D_CLE_CT0QBA,
	    DTV_V3D_CLE_CT0QEA,
	    DTV_V3D_CORE_INT_CLR,
	    DTV_V3D_CORE_L2TCACTL,
	    DTV_V3D_CORE_SLCACTL,
	    DTV_V3D_CLE_CT1QBA,
	    DTV_V3D_CLE_CT1QEA,
	    /* the second's bin, as Linux starts one (v3d_sched.c:223-275), and its end */
	    DTV_V3D_PTB_BPOS,
	    DTV_V3D_CORE_L2TCACTL,
	    DTV_V3D_CORE_SLCACTL,
	    DTV_V3D_CLE_CT0QMA,
	    DTV_V3D_CLE_CT0QMS,
	    DTV_V3D_CLE_CT0QTS,
	    DTV_V3D_CLE_CT0QBA,
	    DTV_V3D_CLE_CT0QEA,
	    DTV_V3D_CORE_INT_CLR,
	    /* the first's end, and the second's render */
	    DTV_V3D_CORE_INT_CLR,
	    DTV_V3D_CORE_L2TCACTL,
	    DTV_V3D_CORE_SLCACTL,
	    DTV_V3D_CLE_CT1QBA,
	    DTV_V3D_CLE_CT1QEA,
	    DTV_V3D_CORE_INT_CLR,
	};
	static struct write_log log[3];
	struct rig r;

	for (uint32_t i = 0u; i < 3u; i++) {
		rig_start(&r, true);
		r.ops.write32 = logged_write;
		if (i == 0u) {
			dtv_v3d_hw_set_overlap(&r.hw, NULL, NULL);
		}
		rig_args(&r);
		r.next = i == 2u ? 2u : 0u;
		writes = &log[i];
		CHECK(rig_run(&r, 1u) == DTV_V3D_OK && rig_run(&r, 2u) == DTV_V3D_OK, "%u", i);
		writes = NULL;
		CHECK(r.gpu.faults == 0u, "%u", i);
	}
	CHECK(log[0].n == 28u && memcmp(&log[0], &log[1], sizeof(log[0])) == 0,
	      "off and with nothing to bin: %u and %u writes", log[0].n, log[1].n);
	CHECK(log[2].n == sizeof(beside) / sizeof(beside[0]) &&
		  memcmp(log[2].offset, beside, sizeof(beside)) == 0,
	      "beside: %u writes", log[2].n);
	CHECK(log[2].val[13] == 0u, "PTB_BPOS is 0 before the bin");
}

/* The profile (dtvgpu_prof=1) with two jobs at once: the steps of a job still make up its time,
 * and a bin that runs under another's render is in none of them. */
static void test_profile(bool irq)
{
	const uint64_t us50 = 50000u;
	struct dtv_v3d_prof prof;
	struct dtv_v3d_prof_job job;
	struct rig r;
	uint64_t sum;

	for (uint32_t i = 0u; i < 3u; i++) {
		rig_start(&r, irq);
		dtv_v3d_hw_set_prof(&r.hw, true);
		r.job[1].ooms = i == 2u ? DTV_V3D_OVERFLOW_COUNT : 0u;
		r.job[2].ooms = i == 2u ? 1u : 0u;
		r.job[2].bin_us = i == 1u ? 1400u : 300u; /* past the render, or under it */
		rig_args(&r);
		memset(&prof, 0, sizeof(prof));
		r.next = 2u;
		for (uint32_t id = 1u; id < 3u; id++) {
			memset(&job, 0, sizeof(job));
			job.entry = r.gpu.now_ns;
			job.copied = job.entry + 100u;
			job.locked = job.entry + 200u;
			job.cleaned = job.entry + 300u;
			r.gpu.now_ns = job.cleaned;
			CHECK(rig_run(&r, id) == DTV_V3D_OK, "%s", r.how);
			job.hw = r.hw.prof;
			job.after = r.gpu.now_ns + 50u;
			job.exit = job.after + 50u;
			r.gpu.now_ns = job.exit;
			(void)dtv_v3d_prof_add(&prof, &job, us50);
		}
		sum = 0u;
		for (uint32_t step = 0u; step < DTV_V3D_PROF_STEPS; step++) {
			sum += prof.ticks[step];
		}
		CHECK(sum == prof.last_exit - prof.since, "%s, case %u: %llu ns of steps in %llu",
		      r.how, i, (unsigned long long)sum,
		      (unsigned long long)(prof.last_exit - prof.since));
		CHECK(prof.cl == 2u && prof.beside == 1u && prof.starved == (i == 2u ? 1u : 0u) &&
			  prof.no_bin == 0u,
		      "%s, case %u", r.how, i);
		/* 100 us are the first job's (more, fed 32 times); of the second's 1400, some
		 * 400 are left. */
		CHECK(prof.ticks[DTV_V3D_PROF_BIN] >= (i == 1u ? 450000u : 99000u) &&
			  prof.ticks[DTV_V3D_PROF_BIN] < (i == 0u ? 130000u : 560000u),
		      "%s, case %u: %llu ns", r.how, i,
		      (unsigned long long)prof.ticks[DTV_V3D_PROF_BIN]);
		CHECK(prof.under_ticks >= (i == 0u ? 300000u : 900000u) &&
			  prof.under_ticks < (i == 0u ? 330000u : 1100000u),
		      "%s, case %u: %llu ns", r.how, i, (unsigned long long)prof.under_ticks);
		CHECK(prof.ticks[DTV_V3D_PROF_RENDER] >= 2000000u &&
			  prof.ticks[DTV_V3D_PROF_RENDER] < 2100000u,
		      "%s, case %u", r.how, i);
		rig_end(&r);
	}
}

/* ---- With the queue ---------------------------------------------------------------------------
 */

#define CONNS 4u
#define SURFACES 5u
#define RING 512u /* of plans: more than there are between a job and one it depends on */
#define LIVE 24u  /* jobs submitted and not over */
#define NAMED 8u  /* BOs of a connection */

struct tjob {
	struct dtv_v3d_queue_job q; /* first */
	struct drm_v3d_submit_cl cl;
	struct og_job *plan;
	uint32_t conn;
	uint32_t bo;
	bool csd;
};

struct tconn {
	struct dtv_v3d_queue_conn q; /* first */
	bool open;
	bool closing;
	uint32_t last;	     /* the ids of its last job, ... */
	uint32_t last_flush; /* ... and of the last whose shaders write to memory */
};

struct tbo {
	struct dtv_v3d_queue_bo q; /* first */
	uint32_t uses[LIVE + 1u];  /* the ids of the jobs that name it, the last ones */
	uint32_t nuses;
	bool freed;
};

struct world {
	struct og_gpu gpu;
	struct dtv_v3d_hw hw;
	struct dtv_v3d_ops ops;
	struct dtv_v3d_queue q;
	struct og_job plan[RING];
	int status[RING];
	struct tconn conn[CONNS];
	struct tbo bo[CONNS][NAMED];
	uint32_t surface[SURFACES]; /* the id of the last job that names each */
	uint32_t rng;
	uint32_t seed;
	uint32_t next_id;
	uint32_t to_submit;
	uint32_t live;
	bool overlap;
	bool kept; /* fJobLock, from one job to the next */
	bool presents;
	bool waiting; /* a present that holds the queue */
	bool calm;    /* no failure, no close, no free, no present */
	uint32_t ended, dropped, early, reruns, failed, resets_by_presents;
	uint32_t order[RING]; /* the renders, in the order they start */
	uint32_t norder;
};

static uint32_t rnd(struct world *w, uint32_t below)
{
	w->rng = w->rng * 1664525u + 1013904223u;
	return (w->rng >> 8) % below;
}

/* A job on the CPU's side and on the GPU's: what it names, and what its bin reads. */
static struct tjob *make_job(struct world *w, uint32_t c)
{
	struct tjob *job = calloc(1u, sizeof(*job));
	struct tconn *conn = &w->conn[c];
	const uint32_t id = w->next_id++;
	struct og_job *plan = &w->plan[id % RING];
	const uint32_t bad = w->calm ? 100u : rnd(w, 100u);
	uint32_t after = 0u;
	bool flush;

	if (job == NULL) {
		abort();
	}
	CHECK(id < RING || plan->id == id - RING, "%u", id);
	memset(plan, 0, sizeof(*plan));
	plan->id = id;
	plan->has_bin = rnd(w, 10u) != 0u;
	plan->bin_us = 5u + rnd(w, 300u);
	plan->render_us = 5u + rnd(w, rnd(w, 4u) == 0u ? 2000u : 300u);
	plan->ooms = rnd(w, 3u) == 0u ? rnd(w, 24u) : 0u;
	plan->eager = rnd(w, 4u) == 0u;
	plan->vio_client = (const uint32_t[]){OG_L2T, OG_CLE, OG_PTB, OG_TLB}[rnd(w, 4u)];
	if (bad < 6u) {
		const enum og_end end = (enum og_end)(1u + rnd(w, 3u));

		if (plan->has_bin && rnd(w, 2u) == 0u) {
			plan->bin_end = end;
			plan->vio_client = plan->vio_client == OG_TLB ? OG_PTB : plan->vio_client;
		} else {
			plan->render_end = end;
			plan->vio_client = plan->vio_client == OG_PTB ? OG_TLB : plan->vio_client;
		}
	} else if (bad == 6u && plan->has_bin) {
		plan->ooms = DTV_V3D_OVERFLOW_COUNT + 1u;
		plan->eager = false;
	}

	dtv_v3d_queue_job_init(&job->q, false);
	job->plan = plan;
	job->conn = c;
	job->cl = og_args(plan);
	job->csd = rnd(w, 12u) == 0u;
	if (job->csd) {
		plan->has_bin = false;
		plan->bin_end = OG_OK;
		plan->render_end = OG_OK;
		plan->ooms = 0u;
	}

	/* What the job before of the connection drew, read by this one's bin: Mesa says so. */
	if (rnd(w, 5u) == 0u) {
		job->cl.in_sync_bcl = 7u;
		plan->after[after++] = conn->last;
	}
	/* What a job's shaders wrote to memory: a later bin may read it, and nobody says so. */
	flush = rnd(w, 7u) == 0u;
	if (flush) {
		job->cl.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
	}
	plan->after[after++] = conn->last_flush;
	/* A surface that others name: read or drawn to. */
	if (rnd(w, 4u) == 0u) {
		const uint32_t s = rnd(w, SURFACES);

		dtv_v3d_queue_job_key(&job->q, 100u + s);
		plan->after[after++] = w->surface[s];
		w->surface[s] = id;
	}
	for (uint32_t i = 0u; i < OG_AFTER; i++) {
		if (plan->after[i] != 0u && plan->after[i] + RING <= id) {
			plan->after[i] = 0u; /* long over, and its plan is another's */
		}
	}
	conn->last = id;
	if (flush || job->csd) {
		conn->last_flush = id;
	}
	if (!job->csd) {
		dtv_v3d_queue_job_cl(&job->q, &job->cl);
	}
	return job;
}

static bool idle(const struct world *w)
{
	return !w->gpu.bin.busy && !w->gpu.render.busy;
}

/* The memory of a BO is anybody's from here on. */
static void give_back(struct world *w, struct tbo *bo)
{
	CHECK(idle(w), "a BO unmapped with a job on the core");
	for (uint32_t i = 0u; i < bo->nuses && i < LIVE + 1u; i++) {
		struct og_job *plan = &w->plan[bo->uses[i] % RING];

		if (plan->id == bo->uses[i]) {
			plan->gone = true;
		}
	}
	memset(bo, 0, sizeof(*bo));
}

static void use_bo(struct tbo *bo, uint32_t id)
{
	bo->uses[bo->nuses++ % (LIVE + 1u)] = id;
}

static void nudge(struct world *w)
{
	if (w->overlap && dtv_v3d_queue_early(&w->q) != NULL) {
		dtv_v3d_hw_nudge(&w->hw);
		og_wake(&w->gpu);
	}
}

static void submit_one(struct world *w)
{
	const uint32_t c = rnd(w, CONNS);
	struct tconn *conn = &w->conn[c];
	struct tjob *job;
	uint32_t bo;

	if (!conn->open || w->to_submit == 0u || w->live >= LIVE) {
		return;
	}
	job = make_job(w, c);
	bo = rnd(w, NAMED);
	if (!w->bo[c][bo].freed) { /* else a name that is nobody's */
		use_bo(&w->bo[c][bo], job->plan->id);
	}
	CHECK(dtv_v3d_queue_submit(&w->q, &conn->q, &job->q, w->gpu.now_ns) != 0u, "a place");
	w->to_submit--;
	w->live++;
	nudge(w);
}

static void drop(struct world *w, struct dtv_v3d_queue_job *list)
{
	while (list != NULL) {
		struct tjob *job = (struct tjob *)list;

		list = list->next;
		job->plan->rendered = true; /* nothing waits for it any more */
		w->live--;
		w->dropped++;
		free(job);
	}
}

/* What other threads do while the worker waits, or between two jobs. */
static void others(void *arg)
{
	struct world *w = arg;

	if (w->calm) {
		return;
	}
	for (uint32_t c = 0u; c < CONNS; c++) {
		struct tconn *conn = &w->conn[c];

		if (conn->closing && conn->q.head == NULL) {
			/* Its jobs are over: the close gives all its memory back.  As
			 * DtvV3D::giveBack() does, once the worker lets go of the GPU. */
			if (w->q.running == NULL && !w->kept) {
				for (uint32_t i = 0u; i < NAMED; i++) {
					give_back(w, &w->bo[c][i]);
				}
				dtv_v3d_queue_leave(&w->q, &conn->q);
				memset(conn, 0, sizeof(*conn));
			}
		}
		if (!conn->open && !conn->closing && rnd(w, 200u) == 0u) {
			dtv_v3d_queue_open(&w->q, &conn->q);
			conn->open = true;
		}
	}
	switch (rnd(w, 64u)) {
	case 0:
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
		submit_one(w);
		break;
	case 8: {
		const uint32_t c = rnd(w, CONNS);
		struct tbo *bo = &w->bo[c][rnd(w, NAMED)];

		if (w->conn[c].open && !bo->freed) {
			bo->freed = true;
			(void)dtv_v3d_queue_free_bo(&w->conn[c].q, &bo->q);
		}
		break;
	}
	case 9: {
		const uint32_t c = rnd(w, CONNS);

		if (w->conn[c].open && rnd(w, 60u) == 0u) {
			w->conn[c].open = false;
			w->conn[c].closing = true;
			drop(w, dtv_v3d_queue_cancel(&w->q, &w->conn[c].q));
		}
		break;
	}
	case 10:
		if (!w->waiting && rnd(w, 4u) == 0u) {
			w->waiting = true;
			dtv_v3d_queue_hold(&w->q);
		}
		break;
	default:
		break;
	}
}

/* DtvV3D::binBeside() */
static void bin_beside(void *arg)
{
	struct world *w = arg;
	struct tjob *job = (struct tjob *)dtv_v3d_queue_take_early(&w->q);

	if (job != NULL) {
		CHECK(!job->csd && !w->waiting, "job %u", job->plan->id);
		const int rc = dtv_v3d_hw_bin_beside(&w->hw, &job->cl);

		/* Not beside a render that has just met a violation. */
		CHECK(rc == DTV_V3D_OK || (rc == DTV_V3D_ERR_IO && job->plan->bins == 0u &&
					   w->gpu.render.job->told),
		      "job %u: %d", job->plan->id, rc);
		w->early += rc == DTV_V3D_OK ? 1u : 0u;
	}
}

static void reset(struct world *w)
{
	if (w->hw.reset_wanted) {
		CHECK(dtv_v3d_hw_reset(&w->hw) == DTV_V3D_OK, "%u", w->gpu.resets);
	}
}

/* DtvV3D::runCL(), runCSD() and keepForNext() */
static int run_job(struct world *w, struct tjob *job)
{
	struct og_job *plan = job->plan;
	int rc;

	if (job->csd) {
		CHECK(idle(w) && !w->kept, "a dispatch beside job");
		og_delay_us(&w->gpu, plan->render_us);
		plan->rendered = true;
		w->order[w->norder++ % RING] = plan->id;
		return DTV_V3D_OK;
	}
	w->order[w->norder++ % RING] = plan->id;
	rc = dtv_v3d_hw_is_early(&w->hw, &job->cl) ? dtv_v3d_hw_finish_cl(&w->hw, &job->cl)
						   : dtv_v3d_hw_submit_cl(&w->hw, &job->cl);
	reset(w);
	w->kept = false;
	if (w->hw.beside.jobs != 0u) {
		w->kept = dtv_v3d_hw_bin_runs(&w->hw) && dtv_v3d_queue_keep_early(&w->q);
		if (!w->kept) {
			dtv_v3d_hw_finish_bin(&w->hw);
			reset(w);
		}
	}
	CHECK(w->kept || idle(w), "the GPU let go of with a job on it");
	return rc;
}

/* Whether the job ended as what it did asks for. */
static void judge(struct world *w, const struct tjob *job, int rc)
{
	const struct og_job *plan = job->plan;
	const enum og_end end = plan->bin_end != OG_OK ? plan->bin_end : plan->render_end;
	bool ok;

	switch (end) {
	case OG_HANG:
		ok = rc == DTV_V3D_ERR_TIMEOUT;
		break;
	case OG_VIO_HANG:
		ok = rc == DTV_V3D_ERR_TIMEOUT || rc == DTV_V3D_ERR_IO;
		break;
	case OG_VIO:
		ok = rc == DTV_V3D_ERR_IO;
		break;
	default:
		ok = plan->ooms > DTV_V3D_OVERFLOW_COUNT
			 ? rc == DTV_V3D_ERR_NOMEM
			 : rc == DTV_V3D_OK || (rc == DTV_V3D_ERR_IO && plan->told);
		break;
	}
	CHECK(ok, "seed %u, job %u: %d (ends %d/%d, client %#x, %u BOs, told %d)", w->seed,
	      plan->id, rc, plan->bin_end, plan->render_end, plan->vio_client, plan->ooms,
	      plan->told);
	CHECK(rc != DTV_V3D_OK || plan->rendered, "job %u: over, not rendered", plan->id);
	CHECK(plan->renders <= 1u && plan->bins <= 2u + w->resets_by_presents,
	      "job %u: %u bins, %u "
	      "renders",
	      plan->id, plan->bins, plan->renders);
	CHECK(plan->bins <= 1u || (job->cl.flags & DRM_V3D_SUBMIT_CL_FLUSH_CACHE) == 0u,
	      "job %u writes to memory, and was binned %u times", plan->id, plan->bins);
	w->reruns += plan->bins > 1u ? 1u : 0u;
	w->failed += rc != DTV_V3D_OK ? 1u : 0u;
}

/* dtv_v3d_kq_worker(), until every job is over. */
static void work(struct world *w)
{
	uint32_t starve = 0u;

	while (w->to_submit != 0u || w->live != 0u) {
		struct dtv_v3d_queue_bo *bo;
		struct tjob *job;
		int rc;

		others(w);
		while ((bo = dtv_v3d_queue_freed_bo(&w->q)) != NULL) {
			CHECK(!w->kept, "%u", w->next_id);
			give_back(w, (struct tbo *)bo);
		}
		job = (struct tjob *)dtv_v3d_queue_pick(&w->q, w->gpu.now_ns);
		CHECK(job != NULL || !w->kept, "the job whose bin runs is the next");
		if (job == NULL) {
			if (w->waiting) {
				/* The present: the core is idle, and is let go of the same. */
				CHECK(idle(w), "a present beside a job it did not ask for");
				og_delay_us(&w->gpu, 50u);
				if (rnd(w, 8u) == 0u) {
					w->hw.reset_wanted = true;
					w->resets_by_presents++;
					reset(w);
				}
				w->waiting = false;
				dtv_v3d_queue_let_go(&w->q);
			}
			og_delay_us(&w->gpu, 5u);
			if (++starve > 2000000u) {
				CHECK(false, "stuck: %u jobs live", w->live);
				return;
			}
			continue;
		}
		rc = run_job(w, job);
		judge(w, job, rc);
		job->plan->rendered = true; /* or failed: over, for those that need it */
		w->status[job->plan->id % RING] = rc;
		CHECK(dtv_v3d_queue_complete(&w->q, rc, w->gpu.now_ns) == &job->q, "%u",
		      job->plan->id);
		w->live--;
		w->ended++;
		free(job);
	}
}

static void world_start(struct world *w, uint32_t seed, bool irq, bool overlap, uint32_t jobs,
			bool calm)
{
	memset(w, 0, sizeof(*w));
	og_start(&w->gpu, &w->hw, &w->ops, w->plan, RING, irq);
	w->gpu.quiet = true;
	w->gpu.others = others;
	w->gpu.others_arg = w;
	w->seed = seed;
	w->rng = seed * 2654435761u + 12345u;
	w->next_id = 1u;
	w->to_submit = jobs;
	w->overlap = overlap;
	w->calm = calm;
	dtv_v3d_queue_init(&w->q);
	if (overlap) {
		dtv_v3d_hw_set_overlap(&w->hw, bin_beside, w);
	}
	for (uint32_t c = 0u; c < CONNS; c++) {
		dtv_v3d_queue_open(&w->q, &w->conn[c].q);
		w->conn[c].open = true;
	}
}

static void world_end(struct world *w, uint32_t seed)
{
	for (uint32_t c = 0u; c < CONNS; c++) {
		if (w->conn[c].open || w->conn[c].closing) {
			drop(w, dtv_v3d_queue_cancel(&w->q, &w->conn[c].q));
			dtv_v3d_queue_leave(&w->q, &w->conn[c].q);
		}
	}
	CHECK(w->q.jobs == 0u && w->live == 0u && w->q.running == NULL && w->q.early == NULL &&
		  w->hw.early == NULL && !w->kept,
	      "seed %u", seed);
	CHECK(w->gpu.faults == 0u, "seed %u: %u faults of the GPU", seed, w->gpu.faults);
	for (uint32_t i = 0u; i < DTV_V3D_OVERFLOW_COUNT; i++) {
		CHECK(w->hw.overflow[i].user == 0u || w->hw.overflow[i].user <= 2u, "%u", i);
	}
}

static uint32_t all_early, all_reruns, all_failed, all_dropped, all_starved;

static void test_random(uint32_t seed)
{
	static struct world w;
	const uint32_t jobs = 400u;

	world_start(&w, seed, seed % 4u != 0u, true, jobs, false);
	work(&w);
	CHECK(w.ended + w.dropped == jobs, "seed %u: %u ended, %u dropped", seed, w.ended,
	      w.dropped);
	all_early += w.early;
	all_reruns += w.reruns;
	all_failed += w.failed;
	all_dropped += w.dropped;
	world_end(&w, seed);
}

/* The same jobs, all there from the start, without the overlap and with it: the same renders in
 * the same order, the same answers, in less time. */
static void test_same_order(uint32_t seed)
{
	static struct world w[2];
	uint64_t ns[2];

	for (uint32_t i = 0u; i < 2u; i++) {
		world_start(&w[i], seed, seed % 4u != 0u, i == 1u, LIVE, true);
		while (w[i].to_submit != 0u) {
			submit_one(&w[i]);
		}
		ns[i] = w[i].gpu.now_ns;
		work(&w[i]);
		ns[i] = w[i].gpu.now_ns - ns[i];
		world_end(&w[i], seed);
	}
	CHECK(w[0].norder == LIVE && memcmp(w[0].order, w[1].order, sizeof(w[0].order)) == 0,
	      "seed %u: the renders are in another order", seed);
	CHECK(memcmp(w[0].status, w[1].status, sizeof(w[0].status)) == 0, "seed %u", seed);
	CHECK(w[0].early == 0u && w[1].early < LIVE, "seed %u", seed);
	CHECK(w[1].early == 0u || ns[1] < ns[0], "seed %u: %llu ns with %u early, %llu without",
	      seed, (unsigned long long)ns[1], w[1].early, (unsigned long long)ns[0]);
	all_starved += w[1].early;
}

int main(int argc, char **argv)
{
	const uint32_t seeds = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 100u;
	const uint32_t first = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 1u;

	for (uint32_t irq = 0u; irq < 2u; irq++) {
		test_beside(irq == 1u);
		test_account(irq == 1u);
		test_nudge(irq == 1u);
		test_overflow(irq == 1u);
		test_not_beside(irq == 1u);
		test_violations(irq == 1u);
		test_hangs(irq == 1u);
		test_reset_between(irq == 1u);
		test_profile(irq == 1u);
	}
	test_lost_interrupts();
	test_writes();
	for (uint32_t seed = first; seed < first + seeds; seed++) {
		test_same_order(seed);
		test_random(seed);
	}
	printf(
	    "random: %u jobs binned early, %u binned again after a reset, %u failed, %u dropped; "
	    "in order: %u early\n",
	    all_early, all_reruns, all_failed, all_dropped, all_starved);
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0u;
}
