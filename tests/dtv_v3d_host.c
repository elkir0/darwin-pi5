/*
 * Host test harness and fake BCM2712 V3D 7.1 GPU for iokit/Kernel/arm/dtv_v3d_hw.c.
 *
 * Exercises power bring-up, firmware mailbox clock handling, SMS state machine,
 * hardware identification, 4 MiB MMU page tables and VA allocator, synchronous
 * bin+render / render-only / OOM / hang / MMU-fault jobs, GET_PARAM, and Q57
 * GIC pending-bit logging; in the macOS variant, the wait for a faulted job, the
 * reset, and compute dispatches (CSD) behind dtv_v3d_hw_set_csd(); a job of them in slices
 * (dtvgpu_slice=N), which choose their part of the grid; and, asked "csd-trace", every register
 * a dispatch writes, for two builds of the core to be compared.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_v3d_hw.h"

/* Synthetic region bases handed to dtv_v3d_hw_start(). */
#define FAKE_BASE_HUB    ((uintptr_t)0x10000u)
#define FAKE_BASE_CORE0  ((uintptr_t)0x20000u)
#define FAKE_BASE_SMS    ((uintptr_t)0x30000u)
#define FAKE_BASE_PM     ((uintptr_t)0x40000u)
#define FAKE_BASE_MBOX   ((uintptr_t)0x50000u)
#define FAKE_BASE_GICD   ((uintptr_t)0x60000u)

/* Default realistic V3D 7.1 (BCM2712) identification register values. */
#define FAKE_UIFCFG          0x00000043u
#define FAKE_HUB_IDENT0      0x00000001u
#define FAKE_HUB_IDENT1_V71  0x000e1117u /* TVER=7, REV=1 -> ver 71, NCORES=1 */
#define FAKE_HUB_IDENT1_V42  0x000e1124u /* TVER=4, REV=2 -> ver 42 */
#define FAKE_HUB_IDENT2      0x00000100u /* WITH_MMU=1 */
#define FAKE_HUB_IDENT3      0x00000200u /* IPREV=2 */
#define FAKE_MMU_DEBUG_INFO  0x00000aa2u /* PA=40 (10+30), VA=40 (10+30), ver=2 */
#define FAKE_CORE0_IDENT0    0x07443356u /* VER=7, "V3D" */
#define FAKE_CORE0_IDENT1    0x41040311u /* REV=1, NSLC=1, QUPS=3, VPM=4 */
#define FAKE_CORE0_IDENT2    0x10000000u

/* Test counters. */
static int g_checks = 0;
static int g_failed = 0;

static void
check(bool cond, const char *fmt, ...)
{
	va_list ap;
	g_checks++;
	if (cond) {
		printf("PASS: ");
	} else {
		g_failed++;
		printf("FAIL: ");
	}
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

/* Tracked host contiguous allocations (simulates physical addresses). */
/* (the page table and its like, and the pool of binner overflow BOs) */
#define MAX_ALLOCS (DTV_V3D_OVERFLOW_COUNT + 32u)

struct fake_alloc {
	bool     active;
	void    *virt;
	uint64_t phys;
	size_t   size;
	size_t   align;
	bool     uncached;
};

/* Recorded register/mailbox event for ordering assertions. */
#define MAX_EVENTS 1024u

enum fake_evt_kind {
	EVT_PM_WR = 1,
	EVT_MBOX_TAG,
	EVT_SMS_WR,
	EVT_HUB_WR,
	EVT_CORE_WR,
};

struct fake_event {
	enum fake_evt_kind kind;
	uint32_t           reg_or_tag;
	uint32_t           val;
};

struct fake_mbox_rec {
	uint32_t tag;
	uint32_t clk_id;
	uint32_t in_val;
};

struct fake_gpu {
	/* Simulated monotonic clock in microseconds. */
	uint64_t now_us;
	uint32_t wake_us;    /* from the interrupt handler to the thread it wakes */
	uint32_t lose_irqs;  /* interrupts that never come: the safety timeout ends the wait */
	uint32_t tick_reads; /* reads of the profile's clock */

	/* Log capture buffer. */
	char   log_buf[32768];
	size_t log_len;

	/* Allocations. */
	struct fake_alloc allocs[MAX_ALLOCS];
	uint64_t          next_low_phys;   /* < 1 GiB pool */
	uint64_t          next_high_phys;  /* >= 1 GiB pool */
	uint32_t          live_allocs;

	/* Event trace. */
	struct fake_event events[MAX_EVENTS];
	uint32_t          event_count;

	/* --- PM state --- */
	uint32_t pm_grafx;
	uint32_t pm_grafx_2712;
	int      pm_powok_step;       /* inrush step (0..3) that grants POWOK, or -1 never */
	uint32_t pm_powok_delay;      /* reads before POWOK sets on matching step */
	uint32_t pm_powok_polls;
	int      pm_mrdone_delay;     /* reads before MRDONE sets, or -1 never */
	uint32_t pm_mrdone_polls;
	uint32_t pm_write_count;
	uint32_t pm_bad_password_writes;
	uint32_t pm_max_inrush_written;

	/* --- Mailbox / firmware state --- */
	bool     mbox_silent;         /* true: firmware never responds */
	uint32_t mbox_delay_polls;
	uint32_t mbox_rx_polls;
	bool     mbox_reply_pending;
	uint32_t mbox_reply_word;
	uint32_t fw_clk_state;
	uint32_t fw_clk_rate;
	uint32_t fw_clk_measured;
	struct fake_mbox_rec mbox_tags[32];
	uint32_t mbox_tag_count;
	uint32_t mbox_illegal_set_tags;
	uint32_t mbox_access_count;

	/* --- SMS state --- */
	uint32_t sms_tee_cs;
	uint32_t sms_ree_cs;
	int      sms_wake_delay;      /* polls to IDLE after CLEAR_POWER_OFF, -1 never */
	uint32_t sms_wake_polls;
	bool     sms_waking;
	int      sms_reset_delay;     /* polls to exit RESETTING after REE=4, -1 never */
	uint32_t sms_reset_polls;
	bool     sms_resetting;
	uint32_t sms_access_count;

	/* --- Identification --- */
	uint32_t hub_uifcfg;
	uint32_t hub_ident0;
	uint32_t hub_ident1;
	uint32_t hub_ident2;
	uint32_t hub_ident3;
	uint32_t mmu_debug_info;
	uint32_t core0_ident0;
	uint32_t core0_ident1;
	uint32_t core0_ident2;
	uint32_t v3d_access_count;

	/* --- MMU state --- */
	uint32_t mmu_pt_pa_base;
	uint32_t mmu_ctl;
	uint32_t mmu_illegal_addr;
	uint32_t mmuc_ctl;
	uint32_t mmuc_flush_polls;
	uint32_t mmu_tlb_polls;
	uint32_t mmuc_flush_count;
	bool     mmuc_stuck; /* a flush never ends */
	uint32_t mmu_tlb_clear_count;
	uint32_t mmu_vio_id;
	uint32_t mmu_vio_addr;
	uint32_t mmu_ctl_ack_count;
	uint32_t gmp_vio_addr;

	/* --- Cache state --- */
	uint32_t l2tflsta;
	uint32_t l2tflend;
	uint32_t slcactl;
	uint32_t l2tcactl;
	uint32_t tmuwcf_polls;
	uint32_t l2t_clean_polls;
	uint32_t l2t_flush_count;
	uint32_t slca_inval_count;
	uint32_t tmuwcf_count;
	uint32_t l2t_clean_count;
	uint32_t tmuwcf_delay;      /* polls the TMUWCF clean needs (1 as ever) */
	uint32_t l2t_clean_delay;   /* polls the L2T clean needs (1 as ever) */
	uint32_t delay_log[64];     /* the delays asked for, in order */
	uint32_t delay_count;       /* how many delay_us calls, also past the log */

	/* --- Interrupts & GIC --- */
	uint32_t core_int_sts;
	uint32_t core_int_msk;
	uint32_t hub_int_sts;
	uint32_t hub_int_msk;
	uint32_t gicd_ispendr[16]; /* ISPENDR[8] covers INTIDs 256..287 */

	/* --- CLE & job scenarios --- */
	uint32_t ct0qma, ct0qms, ct0qts, ct0qba, ct0qea;
	uint32_t ct1qba, ct1qea;
	uint32_t ct0cs, ct0ca, ct0ea, ct0ra;
	uint32_t ct1cs, ct1ca, ct1ea, ct1ra;
	uint32_t pcs, bfc, rfc, err_stat;
	uint32_t ptb_bpoa, ptb_bpos;
	uint32_t bpoa_log[DTV_V3D_OVERFLOW_COUNT + 2u];
	uint32_t bpos_log[DTV_V3D_OVERFLOW_COUNT + 2u];
	uint32_t overflow_supply_count;

	bool     bin_running;
	uint32_t bin_polls_left;
	uint32_t bin_delay_polls;
	bool     bin_hang;
	uint32_t bin_oom_remaining;
	uint32_t bin_oom_delay_polls;
	bool     bin_waiting_oom;
	bool     bin_mmu_fault;
	uint32_t fault_hub_bits;
	uint32_t fault_vio_id;
	uint32_t fault_vio_addr_raw;

	bool     render_running;
	uint32_t render_polls_left;
	uint32_t render_delay_polls;
	bool     render_hang;
	bool     render_mmu_fault;
	bool     fault_continues; /* the fault fires once and the job still finishes */

	/* --- TFU state --- */
	uint32_t tfu_cs;
	uint32_t tfu_su;
	uint32_t tfu_icfg;
	uint32_t tfu_iia;
	uint32_t tfu_ica;
	uint32_t tfu_iis;
	uint32_t tfu_iua;
	uint32_t tfu_ioc;
	uint32_t tfu_ioa;
	uint32_t tfu_ios;
	uint32_t tfu_coef[4];
	bool     tfu_running;
	uint32_t tfu_polls_left;
	uint32_t tfu_delay_polls;
	bool     tfu_hang;
	uint32_t tfu_rst_polls;
	uint32_t tfu_rst_count;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	/* The TFU's job of a present: the fake does the blit through the page table when the
	 * job ends, into g_fake_ram, and a texel whose page is not mapped (or, for the
	 * destination, not writable) is an MMU violation, as on the device. */
	bool     tfu_blit;         /* do the blit at the job's end */
	uint32_t tfu_blits;        /* blits the fake completed */
	uint32_t tfu_faults;       /* MMU violations the fake raised on a blit */
	bool     tfu_reset_stuck;  /* TFURST never clears */
	bool     tfu_core_in_flight; /* the fake raises a core interrupt beside the TFU */
	uint32_t tfu_busy_refused; /* a present asked for while the TFU was busy */
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

	/* --- CSD state (the macOS variant's compute dispatches) --- */
	uint32_t csd_cfg[8];        /* QUEUED_CFG0..7 as last written */
	uint32_t csd_status;        /* CSD_STATUS: completed count, current dispatch */
	uint32_t csd_cur_cfg4;      /* CURRENT_CFG4: counts down while the job runs */
	bool     csd_running;
	uint32_t csd_polls_left;
	uint32_t csd_delay_polls;
	bool     csd_hang;
	bool     csd_mmu_fault;     /* with fault_continues, as the render's */
	uint32_t csd_jobs;          /* dispatches the fake finished */
	bool     cache_clean_stuck; /* TMUWCF never clears */

	/* --- IRQ wait simulation --- */
	struct dtv_v3d_hw *hw;
	bool     wait_prepared;
	uint32_t wait_timeout_us;
	uint32_t wait_prepare_count;
	uint32_t wait_block_count;
	uint32_t wait_cancel_count;
	uint32_t wait_protocol_errors;
	uint32_t wait_block_core_unmasked[16];
	uint32_t wait_block_hub_unmasked[16];
	uint32_t wait_block_recorded;
};

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
/*
 * The RAM the presents copy from and to: FAKE_RAM_PAGES pages of 4 KiB from PFN
 * FAKE_RAM_PFN, a word array the tests fill and check.  The console's frame of the board
 * is at 0x3f400000 (dtv gpu: fb BO handle=1 ... phys=0x3f400000 1920x1080 stride=7680).
 */
#define FAKE_RAM_PFN     0x80000u
#define FAKE_RAM_PAGES   8192u
#define FAKE_FB_PFN      0x3f400u   /* 0x3f400000 >> 12 */
#define FAKE_FB_PAGES    2025u      /* 1920 * 1080 * 4 = 8294400 bytes, in 4 KiB pages */
#define PRESENT_WIDTH    1920u
#define PRESENT_HEIGHT   1080u
#define PRESENT_STRIDE   7680u
#define PRESENT_BYTES    8294400u
static uint32_t g_fake_ram[FAKE_RAM_PAGES][DTV_V3D_PAGE_SIZE / 4u];

/* The cache model of a present's source.  The processor writes a surface's words through
 * a cached mapping: what it wrote is in the cache, and RAM has the lines the cache wrote
 * back.  g_fake_stale holds RAM's copy while the test holds the written one in g_fake_ram:
 * a line (64 bytes, the Cortex-A76's) that is dirty is read by the GPU as it was before
 * the write, until the core cleans it.  The fake's clean op clears the dirty lines over
 * exactly the bytes it is asked for; a dirty line outside them stays dirty. */
#define FAKE_CLINE         64u
#define FAKE_CLINES        ((uint64_t)FAKE_RAM_PAGES * DTV_V3D_PAGE_SIZE / FAKE_CLINE)
static uint8_t g_fake_dirty[FAKE_CLINES];    /* 1: the cache's copy is newer than RAM's */
static uint32_t *g_fake_stale;               /* RAM's copy of the window, word for word */
static uint64_t g_fake_cleans;               /* clean calls */
static uint64_t g_fake_clean_bytes;          /* bytes the core asked to clean */
static uint64_t g_fake_stale_reads;          /* texels the GPU read from a dirty line */

static uint32_t
fake_ram_word(uint32_t pfn, uint32_t off)
{
	uint32_t idx = pfn - FAKE_RAM_PFN;
	uint64_t byte = (uint64_t)idx * DTV_V3D_PAGE_SIZE + (off & ~3u);
	uint64_t line = byte / FAKE_CLINE;

	if (idx >= FAKE_RAM_PAGES || g_fake_stale == NULL) {
		return 0u;
	}
	if (g_fake_dirty[line] != 0u) {
		/* What the GPU would read: RAM's, not the cache's. */
		g_fake_stale_reads++;
		return g_fake_stale[byte / 4u];
	}
	return g_fake_ram[idx][off / 4u];
}

/* The page of RAM at pfn, or NULL when pfn is outside the window. */
static uint32_t *
fake_ram_page(uint32_t pfn)
{
	if (pfn < FAKE_RAM_PFN || pfn >= FAKE_RAM_PFN + FAKE_RAM_PAGES) {
		return NULL;
	}
	return g_fake_ram[pfn - FAKE_RAM_PFN];
}

/*
 * The TFU's blit of a present, done through the page table as the unit does it: each
 * texel is read through the PTE of its address and written through the PTE of the
 * destination's.  A source page that is not mapped, or a destination page that is not
 * mapped or not writable, is what the MMU refuses on the device: the job stops there with
 * a violation (PTI for an invalid entry, WRV for a write through a read-only one), and
 * the destination keeps what it had.  The ICFG must be one the fake knows.
 */
static void
fake_tfu_blit(struct fake_gpu *fg)
{
	const struct dtv_v3d_hw *hw = fg->hw;
	uint32_t *pt;
	uint32_t width = fg->tfu_ios & 0xffffu;
	uint32_t height = fg->tfu_ios >> 16;
	uint32_t src_px = fg->tfu_iis;
	uint32_t dst_px = (fg->tfu_ioc >> DTV_V3D_TFU_IOC_STRIDE_SHIFT) & 0xffffu;
	uint32_t otype = (fg->tfu_icfg >> DTV_V3D_TFU_ICFG_OTYPE_SHIFT) & 0xffu;

	if (hw == NULL || hw->pt.virt == NULL) {
		return;
	}
	pt = (uint32_t *)hw->pt.virt;
	/* Only the two encodings this driver writes: a blit of a present (the one Project
	 * Malum's uses on the board) and the R32F copy of dtv_v3d_hw_tfu_copy().  Anything
	 * else is refused as an unsupported job would be. */
	if ((fg->tfu_icfg & DTV_V3D_TFU_ICFG_IOC) == 0u ||
	    (otype != DTV_V3D_TFU_BLIT_OTYPE && otype != DTV_V3D_TEX_FMT_R32F)) {
		check(false, "TFU blit: ICFG 0x%08x is not an encoding this driver writes",
		    fg->tfu_icfg);
		fg->tfu_faults++;
		fg->hub_int_sts |= DTV_V3D_HUB_IRQ_MMU_PTI;
		return;
	}
	for (uint32_t y = 0u; y < height; y++) {
		for (uint32_t x = 0u; x < width; x++) {
			uint32_t sva = fg->tfu_iia + 4u * (y * src_px + x);
			uint32_t dva = fg->tfu_ioa + 4u * (y * dst_px + x);
			uint32_t spte = pt[sva >> DTV_V3D_PAGE_SHIFT];
			uint32_t dpte = pt[dva >> DTV_V3D_PAGE_SHIFT];
			uint32_t *sp, *dp;

			if ((spte & DTV_V3D_PTE_VALID) == 0u) {
				fg->mmu_vio_id = 0x7cu; /* TFU, L/drivers/gpu/drm/v3d/v3d_irq.c:196 */
				fg->mmu_vio_addr = sva >> ((hw->va_width > 32u) ? (hw->va_width - 32u) : 0u);
				fg->hub_int_sts |= DTV_V3D_HUB_IRQ_MMU_PTI;
				fg->tfu_faults++;
				return;
			}
			if ((dpte & DTV_V3D_PTE_VALID) == 0u || (dpte & DTV_V3D_PTE_WRITEABLE) == 0u) {
				fg->mmu_vio_id = 0x7cu;
				fg->mmu_vio_addr = dva >> ((hw->va_width > 32u) ? (hw->va_width - 32u) : 0u);
				fg->hub_int_sts |= (dpte & DTV_V3D_PTE_VALID) == 0u ?
				    DTV_V3D_HUB_IRQ_MMU_PTI : DTV_V3D_HUB_IRQ_MMU_WRV;
				fg->tfu_faults++;
				return;
			}
			sp = fake_ram_page((spte & 0x0fffffffu));
			dp = fake_ram_page((dpte & 0x0fffffffu));
			if (sp == NULL || dp == NULL) {
				/* A page the fake holds no RAM for: not the device's answer, but a test
				 * that mapped something it did not mean to. */
				check(false, "TFU blit: PTE names a page outside the fake's RAM (sva 0x%x dva 0x%x)",
				    sva, dva);
				fg->tfu_faults++;
				return;
			}
			/* The source through the cache model, the destination in RAM: the console's
			 * frame is not cached (the processor draws the cursor on it right after). */
			dp[(dva & 0xfffu) / 4u] = fake_ram_word((spte & 0x0fffffffu), sva & 0xfffu);
		}
	}
	fg->tfu_blits++;
}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

static void
fake_record_event(struct fake_gpu *fg, enum fake_evt_kind kind, uint32_t reg_or_tag, uint32_t val)
{
	if (fg->event_count < MAX_EVENTS) {
		fg->events[fg->event_count].kind = kind;
		fg->events[fg->event_count].reg_or_tag = reg_or_tag;
		fg->events[fg->event_count].val = val;
		fg->event_count++;
	}
}

static void
fake_update_gic(struct fake_gpu *fg)
{
	/* Core0 IRQ -> SPI 249 -> INTID 281 -> ISPENDR[8] bit 25. */
	if ((fg->core_int_sts & ~fg->core_int_msk) != 0u) {
		fg->gicd_ispendr[281u / 32u] |= (1u << (281u % 32u));
	} else {
		fg->gicd_ispendr[281u / 32u] &= ~(1u << (281u % 32u));
	}

	/* Hub IRQ -> SPI 250 -> INTID 282 -> ISPENDR[8] bit 26. */
	if ((fg->hub_int_sts & ~fg->hub_int_msk) != 0u) {
		fg->gicd_ispendr[282u / 32u] |= (1u << (282u % 32u));
	} else {
		fg->gicd_ispendr[282u / 32u] &= ~(1u << (282u % 32u));
	}
}

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
/* One step of a running CSD job: its MMU fault (once), or one poll less, or its end
 * (to_end: at once, as an interrupt wait sees it). */
static void
fake_csd_step(struct fake_gpu *fg, bool to_end)
{
	if (fg->csd_mmu_fault) {
		fg->csd_running = fg->fault_continues;
		fg->csd_mmu_fault = !fg->fault_continues;
		fg->hub_int_sts |= fg->fault_hub_bits;
		fg->mmu_vio_id = fg->fault_vio_id;
		fg->mmu_vio_addr = fg->fault_vio_addr_raw;
		fake_update_gic(fg);
		return;
	}
	if (fg->csd_hang) {
		return;
	}
	if (!to_end && fg->csd_polls_left > 0u) {
		fg->csd_polls_left--;
		if (fg->csd_cur_cfg4 > 0u) {
			fg->csd_cur_cfg4--;
		}
		return;
	}
	fg->csd_running = false;
	fg->csd_polls_left = 0u;
	fg->csd_cur_cfg4 = 0u;
	fg->csd_jobs++;
	/* NUM_COMPLETED (bits 11..4) one more, no current or queued dispatch */
	fg->csd_status = ((((fg->csd_status >> 4) & 0xffu) + 1u) & 0xffu) << 4;
	fg->core_int_sts |= DTV_V3D_CORE_IRQ_CSDDONE71;
	fake_update_gic(fg);
}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

static void
fake_gpu_init(struct fake_gpu *fg)
{
	memset(fg, 0, sizeof(*fg));
	fg->now_us = 1000ULL;
	fg->next_low_phys = 0x10000000ULL;   /* 256 MiB (< 1 GiB) */
	fg->next_high_phys = 0x100000000ULL; /* 4 GiB (tests 40-bit PA too) */

	/* Cold defaults. */
	fg->pm_grafx = 0u;
	fg->pm_grafx_2712 = 0u;
	fg->pm_powok_step = 1;       /* POWOK asserts at inrush step 1 */
	fg->pm_powok_delay = 2u;
	fg->pm_mrdone_delay = 2;

	fg->mbox_delay_polls = 2u;
	fg->fw_clk_state = 0u;       /* V3D clock initially off */
	fg->fw_clk_rate = 500000000u;
	fg->fw_clk_measured = 499998000u;

	fg->sms_tee_cs = DTV_V3D_SMS_STATE_POWER_OFF;
	fg->sms_ree_cs = DTV_V3D_SMS_STATE_IDLE;
	fg->sms_wake_delay = 2;
	fg->sms_reset_delay = 2;

	fg->hub_uifcfg = FAKE_UIFCFG;
	fg->hub_ident0 = FAKE_HUB_IDENT0;
	fg->hub_ident1 = FAKE_HUB_IDENT1_V71;
	fg->hub_ident2 = FAKE_HUB_IDENT2;
	fg->hub_ident3 = FAKE_HUB_IDENT3;
	fg->mmu_debug_info = FAKE_MMU_DEBUG_INFO;
	fg->core0_ident0 = FAKE_CORE0_IDENT0;
	fg->core0_ident1 = FAKE_CORE0_IDENT1;
	fg->core0_ident2 = FAKE_CORE0_IDENT2;

	fg->core_int_msk = ~0u;
	fg->hub_int_msk = ~0u;

	fg->bin_delay_polls = 3u;
	fg->render_delay_polls = 3u;
	fg->tfu_delay_polls = 2u;
	fg->csd_delay_polls = 3u;
	fg->tmuwcf_delay = 1u;
	fg->l2t_clean_delay = 1u;
}

static struct fake_alloc *
fake_find_alloc_by_phys(struct fake_gpu *fg, uint64_t phys)
{
	for (uint32_t i = 0u; i < MAX_ALLOCS; i++) {
		if (fg->allocs[i].active &&
		    phys >= fg->allocs[i].phys &&
		    phys < fg->allocs[i].phys + fg->allocs[i].size) {
			return &fg->allocs[i];
		}
	}
	return NULL;
}

static void
fake_mbox_handle_write(struct fake_gpu *fg, uint32_t msg)
{
	uint32_t chan = msg & 0xfu;
	uint32_t addr = msg & ~0xfu;
	struct fake_alloc *al = fake_find_alloc_by_phys(fg, (uint64_t)addr);

	fg->mbox_access_count++;
	/* The buffer is write-combined (not cached), as Linux's coherent DMA buffer. */
	if (chan != DTV_MBOX_CHAN_PROP || al == NULL || al->uncached ||
	    al->phys > DTV_MBOX_DMA_MASK) {
		check(false, "mailbox write invalid msg=0x%08x (chan=%u al=%p)",
		    msg, chan, (void *)al);
		return;
	}

	uint32_t *words = (uint32_t *)((uint8_t *)al->virt + (addr - al->phys));
	uint32_t tag = words[2];
	uint32_t clk_id = words[5];
	uint32_t in_val = words[6];

	fake_record_event(fg, EVT_MBOX_TAG, tag, in_val);
	if (fg->mbox_tag_count < 32u) {
		fg->mbox_tags[fg->mbox_tag_count].tag = tag;
		fg->mbox_tags[fg->mbox_tag_count].clk_id = clk_id;
		fg->mbox_tags[fg->mbox_tag_count].in_val = in_val;
		fg->mbox_tag_count++;
	}

	/* Any SET tag (bit 15 set) other than SET_CLOCK_STATE {5, 1} is forbidden. */
	if ((tag & 0x00008000u) != 0u) {
		if (!(tag == DTV_FW_TAG_SET_CLK_STATE &&
		      clk_id == DTV_FW_CLK_V3D &&
		      in_val == DTV_FW_CLK_STATE_ON)) {
			fg->mbox_illegal_set_tags++;
			check(false, "illegal firmware SET tag 0x%08x {%u, %u}",
			    tag, clk_id, in_val);
		}
	}

	if (fg->mbox_silent) {
		fg->mbox_reply_pending = false;
		return;
	}

	words[1] = DTV_FW_STATUS_OK;
	words[4] = 0x80000008u;
	switch (tag) {
	case DTV_FW_TAG_GET_CLK_STATE:
		words[5] = clk_id;
		words[6] = fg->fw_clk_state;
		break;
	case DTV_FW_TAG_SET_CLK_STATE:
		fg->fw_clk_state = in_val;
		words[5] = clk_id;
		words[6] = fg->fw_clk_state;
		break;
	case DTV_FW_TAG_GET_CLK_RATE:
		words[5] = clk_id;
		words[6] = fg->fw_clk_rate;
		break;
	case DTV_FW_TAG_GET_CLK_MEASURED:
		words[5] = clk_id;
		words[6] = fg->fw_clk_measured;
		break;
	default:
		words[1] = 0x80000001u;
		break;
	}

	fg->mbox_reply_pending = true;
	fg->mbox_reply_word = msg;
	fg->mbox_rx_polls = 0u;
}

static uint32_t
fake_read32(void *ctx, uintptr_t base, uint32_t off)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;

	if (base == FAKE_BASE_PM) {
		if (off == DTV_PM_GRAFX) {
			if ((fg->pm_grafx & DTV_PM_POWUP) != 0u &&
			    (fg->pm_grafx & DTV_PM_POWOK) == 0u &&
			    fg->pm_powok_step >= 0) {
				uint32_t step = (fg->pm_grafx & DTV_PM_INRUSH_MASK) >>
				    DTV_PM_INRUSH_SHIFT;
				if ((int)step >= fg->pm_powok_step) {
					if (fg->pm_powok_polls >= fg->pm_powok_delay) {
						fg->pm_grafx |= DTV_PM_POWOK;
					} else {
						fg->pm_powok_polls++;
					}
				}
			}
			if ((fg->pm_grafx & DTV_PM_MEMREP) != 0u &&
			    (fg->pm_grafx & DTV_PM_MRDONE) == 0u &&
			    fg->pm_mrdone_delay >= 0) {
				if ((int)fg->pm_mrdone_polls >= fg->pm_mrdone_delay) {
					fg->pm_grafx |= DTV_PM_MRDONE;
				} else {
					fg->pm_mrdone_polls++;
				}
			}
			return fg->pm_grafx;
		}
		if (off == DTV_PM_GRAFX_2712) {
			return fg->pm_grafx_2712;
		}
		return 0u;
	}

	if (base == FAKE_BASE_MBOX) {
		fg->mbox_access_count++;
		if (off == DTV_MBOX_WRT_STA) {
			return 0u; /* TX FIFO ready */
		}
		if (off == DTV_MBOX_RD_STA) {
			if (!fg->mbox_reply_pending) {
				return DTV_MBOX_STA_EMPTY;
			}
			if (fg->mbox_rx_polls < fg->mbox_delay_polls) {
				fg->mbox_rx_polls++;
				return DTV_MBOX_STA_EMPTY;
			}
			return 0u;
		}
		if (off == DTV_MBOX_RD) {
			uint32_t w = fg->mbox_reply_word;
			fg->mbox_reply_pending = false;
			return w;
		}
		return 0u;
	}

	if (base == FAKE_BASE_SMS) {
		fg->sms_access_count++;
		if (off == DTV_V3D_SMS_TEE_CS) {
			if (fg->sms_waking && fg->sms_wake_delay >= 0) {
				if ((int)fg->sms_wake_polls >= fg->sms_wake_delay) {
					fg->sms_tee_cs = DTV_V3D_SMS_STATE_IDLE;
					fg->sms_waking = false;
				} else {
					fg->sms_wake_polls++;
				}
			}
			return fg->sms_tee_cs;
		}
		if (off == DTV_V3D_SMS_REE_CS) {
			if (fg->sms_resetting) {
				if (fg->sms_reset_delay < 0) {
					fg->sms_ree_cs = DTV_V3D_SMS_STATE_RESETTING;
				} else if ((int)fg->sms_reset_polls == 0) {
					fg->sms_ree_cs = DTV_V3D_SMS_STATE_ISO_RST;
					fg->sms_reset_polls++;
				} else if ((int)fg->sms_reset_polls < fg->sms_reset_delay) {
					fg->sms_ree_cs = DTV_V3D_SMS_STATE_RESETTING;
					fg->sms_reset_polls++;
				} else {
					fg->sms_ree_cs = DTV_V3D_SMS_STATE_IDLE;
					fg->sms_resetting = false;
				}
			}
			return fg->sms_ree_cs;
		}
		return 0u;
	}

	if (base == FAKE_BASE_HUB) {
		fg->v3d_access_count++;
		switch (off) {
		case DTV_V3D_HUB_UIFCFG:      return fg->hub_uifcfg;
		case DTV_V3D_HUB_IDENT0:      return fg->hub_ident0;
		case DTV_V3D_HUB_IDENT1:      return fg->hub_ident1;
		case DTV_V3D_HUB_IDENT2:      return fg->hub_ident2;
		case DTV_V3D_HUB_IDENT3:      return fg->hub_ident3;
		case DTV_V3D_HUB_INT_STS:     return fg->hub_int_sts;
		case DTV_V3D_HUB_INT_MSK_STS: return fg->hub_int_msk;
		case DTV_V3D_GMP_VIO_ADDR_V71:return fg->gmp_vio_addr;
		case DTV_V3D_MMU_PT_PA_BASE:  return fg->mmu_pt_pa_base;
		case DTV_V3D_MMU_ILLEGAL_ADDR:return fg->mmu_illegal_addr;
		case DTV_V3D_MMU_VIO_ID:      return fg->mmu_vio_id;
		case DTV_V3D_MMU_VIO_ADDR:    return fg->mmu_vio_addr;
		case DTV_V3D_MMU_DEBUG_INFO:  return fg->mmu_debug_info;
		case DTV_V3D_MMUC_CTL:
			if ((fg->mmuc_ctl & DTV_V3D_MMUC_FLUSHING) != 0u) {
				if (fg->mmuc_stuck) {
					return fg->mmuc_ctl;
				}
				if (fg->mmuc_flush_polls > 0u) {
					fg->mmuc_flush_polls--;
				} else {
					fg->mmuc_ctl &= ~DTV_V3D_MMUC_FLUSHING;
				}
			}
			return fg->mmuc_ctl;
		case DTV_V3D_MMU_CTL:
			if ((fg->mmu_ctl & DTV_V3D_MMU_CTL_TLB_CLRING) != 0u) {
				if (fg->mmu_tlb_polls > 0u) {
					fg->mmu_tlb_polls--;
				} else {
					fg->mmu_ctl &= ~DTV_V3D_MMU_CTL_TLB_CLRING;
				}
			}
			return fg->mmu_ctl;
		case DTV_V3D_TFU_CS:
			if ((fg->tfu_cs & DTV_V3D_TFU_CS_TFURST) != 0u) {
				if (fg->tfu_rst_polls > 0u) {
					fg->tfu_rst_polls--;
				} else {
					fg->tfu_cs &= ~DTV_V3D_TFU_CS_TFURST;
				}
			}
			if (fg->tfu_running && !fg->tfu_hang) {
				if (fg->tfu_polls_left > 0u) {
					fg->tfu_polls_left--;
				} else {
					uint32_t cvtct = (fg->tfu_cs & DTV_V3D_TFU_CS_CVTCT_MASK) >>
					    DTV_V3D_TFU_CS_CVTCT_SHIFT;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
					uint32_t faults = fg->tfu_faults;

					if (fg->tfu_blit) {
						fake_tfu_blit(fg);
					}
					if (fg->tfu_faults != faults) {
						/* A violation aborts the job: it never completes, and the unit
						 * stays busy until its reset. */
						break;
					}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
					cvtct = (cvtct + 1u) & 0xffu;
					fg->tfu_cs = (fg->tfu_cs &
					    ~(DTV_V3D_TFU_CS_CVTCT_MASK | DTV_V3D_TFU_CS_BUSY)) |
					    (cvtct << DTV_V3D_TFU_CS_CVTCT_SHIFT);
					fg->tfu_running = false;
					if ((fg->tfu_icfg & DTV_V3D_TFU_ICFG_IOC) != 0u) {
						fg->hub_int_sts |= DTV_V3D_HUB_IRQ_TFUC;
						fake_update_gic(fg);
					}
				}
			}
			return fg->tfu_cs;
		case DTV_V3D_TFU_SU:          return fg->tfu_su;
		case DTV_V3D_TFU_ICFG:        return fg->tfu_icfg;
		case DTV_V3D_TFU_IIA:         return fg->tfu_iia;
		case DTV_V3D_TFU_ICA:         return fg->tfu_ica;
		case DTV_V3D_TFU_IIS:         return fg->tfu_iis;
		case DTV_V3D_TFU_IUA:         return fg->tfu_iua;
		case DTV_V3D_TFU_IOC:         return fg->tfu_ioc;
		case DTV_V3D_TFU_IOA:         return fg->tfu_ioa;
		case DTV_V3D_TFU_IOS:         return fg->tfu_ios;
		case DTV_V3D_TFU_COEF0:       return fg->tfu_coef[0];
		case DTV_V3D_TFU_COEF1:       return fg->tfu_coef[1];
		case DTV_V3D_TFU_COEF2:       return fg->tfu_coef[2];
		case DTV_V3D_TFU_COEF3:       return fg->tfu_coef[3];
		default:
			return 0u;
		}
	}

	if (base == FAKE_BASE_CORE0) {
		fg->v3d_access_count++;
		switch (off) {
		case DTV_V3D_CORE_IDENT0:     return fg->core0_ident0;
		case DTV_V3D_CORE_IDENT1:     return fg->core0_ident1;
		case DTV_V3D_CORE_IDENT2:     return fg->core0_ident2;
		case DTV_V3D_CORE_INT_MSK_STS:return fg->core_int_msk;
		case DTV_V3D_CORE_L2TCACTL:
			if ((fg->l2tcactl & DTV_V3D_L2TCACTL_TMUWCF) != 0u && !fg->cache_clean_stuck) {
				if (fg->tmuwcf_polls > 0u) {
					fg->tmuwcf_polls--;
				} else {
					fg->l2tcactl &= ~DTV_V3D_L2TCACTL_TMUWCF;
				}
			}
			if ((fg->l2tcactl & DTV_V3D_L2TCACTL_FLS) != 0u) {
				if (fg->l2t_clean_polls > 0u) {
					fg->l2t_clean_polls--;
				} else {
					fg->l2tcactl &= ~DTV_V3D_L2TCACTL_FLS;
				}
			}
			return fg->l2tcactl;
		case DTV_V3D_CORE_INT_STS:
			if (fg->bin_running) {
				if (fg->bin_mmu_fault) {
					fg->bin_running = fg->fault_continues;
					fg->bin_mmu_fault = !fg->fault_continues;
					fg->hub_int_sts |= fg->fault_hub_bits;
					fg->mmu_vio_id = fg->fault_vio_id;
					fg->mmu_vio_addr = fg->fault_vio_addr_raw;
					fake_update_gic(fg);
				} else if (!fg->bin_hang && !fg->bin_waiting_oom) {
					if (fg->bin_oom_remaining > 0u) {
						if (fg->bin_oom_delay_polls > 0u) {
							fg->bin_oom_delay_polls--;
						} else {
							fg->bin_oom_remaining--;
							fg->bin_waiting_oom = true;
							fg->core_int_sts |= DTV_V3D_CORE_IRQ_OUTOMEM;
							fake_update_gic(fg);
						}
					} else if (fg->bin_polls_left > 0u) {
						fg->bin_polls_left--;
					} else {
						fg->bin_running = false;
						fg->ct0ca = fg->ct0ea;
						fg->bfc++;
						fg->core_int_sts |= DTV_V3D_CORE_IRQ_FLDONE;
						fake_update_gic(fg);
					}
				}
			}
			if (fg->render_running) {
				if (fg->render_mmu_fault) {
					fg->render_running = fg->fault_continues;
					fg->render_mmu_fault = !fg->fault_continues;
					fg->hub_int_sts |= fg->fault_hub_bits;
					fg->mmu_vio_id = fg->fault_vio_id;
					fg->mmu_vio_addr = fg->fault_vio_addr_raw;
					fake_update_gic(fg);
				} else if (!fg->render_hang) {
					if (fg->render_polls_left > 0u) {
						fg->render_polls_left--;
					} else {
						fg->render_running = false;
						fg->ct1ca = fg->ct1ea;
						fg->rfc++;
						fg->core_int_sts |= DTV_V3D_CORE_IRQ_FRDONE;
						fake_update_gic(fg);
					}
				}
			}
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
			if (fg->csd_running) {
				fake_csd_step(fg, false);
			}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
			return fg->core_int_sts;
		case DTV_V3D_CLE_CT0CS: return fg->ct0cs;
		case DTV_V3D_CLE_CT1CS: return fg->ct1cs;
		case DTV_V3D_CLE_CT0EA: return fg->ct0ea;
		case DTV_V3D_CLE_CT1EA: return fg->ct1ea;
		case DTV_V3D_CLE_CT0CA: return fg->ct0ca;
		case DTV_V3D_CLE_CT1CA: return fg->ct1ca;
		case DTV_V3D_CLE_CT0RA: return fg->ct0ra;
		case DTV_V3D_CLE_CT1RA: return fg->ct1ra;
		case DTV_V3D_CLE_PCS:   return fg->pcs;
		case DTV_V3D_CLE_BFC:   return fg->bfc;
		case DTV_V3D_CLE_RFC:   return fg->rfc;
		case DTV_V3D_ERR_STAT:  return fg->err_stat;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
		case DTV_V3D_CSD_STATUS:       return fg->csd_status;
		case DTV_V3D_CSD_CURRENT_CFG4: return fg->csd_cur_cfg4;
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
		default:
			return 0u;
		}
	}

	if (base == FAKE_BASE_GICD) {
		if (off >= DTV_GICD_ISPENDR_BASE && off < DTV_GICD_ISPENDR_BASE + 64u) {
			uint32_t idx = (off - DTV_GICD_ISPENDR_BASE) / 4u;
			return fg->gicd_ispendr[idx];
		}
		return 0u;
	}

	return 0u;
}

static void
fake_write32(void *ctx, uintptr_t base, uint32_t off, uint32_t val)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;

	if (base == FAKE_BASE_PM) {
		fg->pm_write_count++;
		fake_record_event(fg, EVT_PM_WR, off, val);
		if ((val & 0xff000000u) != DTV_PM_PASSWORD) {
			fg->pm_bad_password_writes++;
			check(false, "PM write without password 0x5a000000: off=0x%x val=0x%08x",
			    off, val);
			return;
		}
		uint32_t payload = val & 0x00ffffffu;
		if (off == DTV_PM_GRAFX) {
			/* Keep RO hardware bits POWOK/MRDONE unless POWUP is cleared. */
			uint32_t ro = fg->pm_grafx & (DTV_PM_POWOK | DTV_PM_MRDONE);
			if ((payload & DTV_PM_POWUP) == 0u) {
				ro = 0u;
			}
			uint32_t step = (payload & DTV_PM_INRUSH_MASK) >> DTV_PM_INRUSH_SHIFT;
			if ((payload & DTV_PM_POWUP) != 0u && step > fg->pm_max_inrush_written) {
				fg->pm_max_inrush_written = step;
			}
			fg->pm_grafx = (payload & ~(DTV_PM_POWOK | DTV_PM_MRDONE)) | ro;
			if ((payload & DTV_PM_POWUP) != 0u && (ro & DTV_PM_POWOK) == 0u) {
				fg->pm_powok_polls = 0u;
			}
		} else if (off == DTV_PM_GRAFX_2712) {
			fg->pm_grafx_2712 = payload;
		}
		return;
	}

	if (base == FAKE_BASE_MBOX) {
		if (off == DTV_MBOX_WRT) {
			fake_mbox_handle_write(fg, val);
		}
		return;
	}

	if (base == FAKE_BASE_SMS) {
		fg->sms_access_count++;
		fake_record_event(fg, EVT_SMS_WR, off, val);
		if (off == DTV_V3D_SMS_TEE_CS) {
			if ((val & DTV_V3D_SMS_CLR_POWER_OFF) != 0u) {
				fg->sms_waking = true;
				fg->sms_wake_polls = 0u;
			}
		} else if (off == DTV_V3D_SMS_REE_CS) {
			if ((val & DTV_V3D_SMS_STATE_MASK) == DTV_V3D_SMS_STATE_RESET_CMD) {
				fg->sms_resetting = true;
				fg->sms_reset_polls = 0u;
				fg->sms_ree_cs = DTV_V3D_SMS_STATE_ISO_RST;
			}
		}
		return;
	}

	if (base == FAKE_BASE_HUB) {
		fg->v3d_access_count++;
		fake_record_event(fg, EVT_HUB_WR, off, val);
		switch (off) {
		case DTV_V3D_HUB_INT_CLR:
			fg->hub_int_sts &= ~val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_HUB_INT_MSK_SET:
			fg->hub_int_msk |= val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_HUB_INT_MSK_CLR:
			fg->hub_int_msk &= ~val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_MMU_PT_PA_BASE:
			fg->mmu_pt_pa_base = val;
			break;
		case DTV_V3D_MMU_ILLEGAL_ADDR:
			fg->mmu_illegal_addr = val;
			break;
		case DTV_V3D_MMUC_CTL:
			fg->mmuc_ctl = val & ~DTV_V3D_MMUC_FLUSH;
			if ((val & DTV_V3D_MMUC_FLUSH) != 0u) {
				fg->mmuc_ctl |= DTV_V3D_MMUC_FLUSHING;
				fg->mmuc_flush_polls = 1u;
				fg->mmuc_flush_count++;
			}
			break;
		case DTV_V3D_MMU_CTL:
			if ((val & DTV_V3D_MMU_CTL_TLB_CLR) != 0u) {
				fg->mmu_ctl = (val & ~DTV_V3D_MMU_CTL_TLB_CLR) |
				    DTV_V3D_MMU_CTL_TLB_CLRING;
				fg->mmu_tlb_polls = 1u;
				fg->mmu_tlb_clear_count++;
			} else {
				if (fg->mmu_ctl == val && val != 0u) {
					fg->mmu_ctl_ack_count++;
				}
				fg->mmu_ctl = val;
			}
			break;
		case DTV_V3D_TFU_CS:
			if ((val & DTV_V3D_TFU_CS_TFURST) != 0u) {
				fg->tfu_cs = (fg->tfu_cs & ~DTV_V3D_TFU_CS_BUSY) |
				    DTV_V3D_TFU_CS_TFURST;
				fg->tfu_running = false;
				fg->tfu_rst_polls = 1u;
				fg->tfu_rst_count++;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
				if (fg->tfu_reset_stuck) {
					/* The unit never comes out of its reset. */
					fg->tfu_rst_polls = 0xffffffffu;
				}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
			}
			break;
		case DTV_V3D_TFU_SU:    fg->tfu_su = val; break;
		case DTV_V3D_TFU_IIA:   fg->tfu_iia = val; break;
		case DTV_V3D_TFU_ICA:   fg->tfu_ica = val; break;
		case DTV_V3D_TFU_IIS:   fg->tfu_iis = val; break;
		case DTV_V3D_TFU_IUA:   fg->tfu_iua = val; break;
		case DTV_V3D_TFU_IOC:   fg->tfu_ioc = val; break;
		case DTV_V3D_TFU_IOA:   fg->tfu_ioa = val; break;
		case DTV_V3D_TFU_IOS:   fg->tfu_ios = val; break;
		case DTV_V3D_TFU_COEF0: fg->tfu_coef[0] = val; break;
		case DTV_V3D_TFU_COEF1: fg->tfu_coef[1] = val; break;
		case DTV_V3D_TFU_COEF2: fg->tfu_coef[2] = val; break;
		case DTV_V3D_TFU_COEF3: fg->tfu_coef[3] = val; break;
		case DTV_V3D_TFU_ICFG:
			fg->tfu_icfg = val;
			fg->tfu_running = true;
			fg->tfu_polls_left = fg->tfu_delay_polls;
			fg->tfu_cs |= DTV_V3D_TFU_CS_BUSY;
			break;
		default:
			break;
		}
		return;
	}

	if (base == FAKE_BASE_CORE0) {
		fg->v3d_access_count++;
		fake_record_event(fg, EVT_CORE_WR, off, val);
		switch (off) {
		case DTV_V3D_CORE_L2TFLSTA:
			fg->l2tflsta = val;
			break;
		case DTV_V3D_CORE_L2TFLEND:
			fg->l2tflend = val;
			break;
		case DTV_V3D_CORE_SLCACTL:
			fg->slcactl = val;
			fg->slca_inval_count++;
			break;
		case DTV_V3D_CORE_L2TCACTL:
			fg->l2tcactl = val;
			if ((val & DTV_V3D_L2TCACTL_TMUWCF) != 0u) {
				fg->tmuwcf_polls = fg->tmuwcf_delay;
				fg->tmuwcf_count++;
			} else if ((val & DTV_V3D_L2TCACTL_FLS) != 0u) {
				uint32_t flm = val & (3u << 1);
				if (flm == DTV_V3D_L2TCACTL_FLM_CLEAN) {
					fg->l2t_clean_polls = fg->l2t_clean_delay;
					fg->l2t_clean_count++;
				} else if (flm == DTV_V3D_L2TCACTL_FLM_FLUSH) {
					fg->l2tcactl &= ~DTV_V3D_L2TCACTL_FLS;
					fg->l2t_flush_count++;
				}
			}
			break;
		case DTV_V3D_CORE_INT_CLR:
			fg->core_int_sts &= ~val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_CORE_INT_MSK_SET:
			fg->core_int_msk |= val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_CORE_INT_MSK_CLR:
			fg->core_int_msk &= ~val;
			fake_update_gic(fg);
			break;
		case DTV_V3D_PTB_BPOA:
			fg->ptb_bpoa = val;
			break;
		case DTV_V3D_PTB_BPOS:
			fg->ptb_bpos = val;
			if (val != 0u && fg->bin_waiting_oom) {
				if (fg->overflow_supply_count < DTV_V3D_OVERFLOW_COUNT + 2u) {
					fg->bpoa_log[fg->overflow_supply_count] = fg->ptb_bpoa;
					fg->bpos_log[fg->overflow_supply_count] = val;
				}
				fg->overflow_supply_count++;
				fg->bin_waiting_oom = false;
			}
			break;
		case DTV_V3D_CLE_CT0QMA: fg->ct0qma = val; break;
		case DTV_V3D_CLE_CT0QMS: fg->ct0qms = val; break;
		case DTV_V3D_CLE_CT0QTS: fg->ct0qts = val; break;
		case DTV_V3D_CLE_CT0QBA:
			fg->ct0qba = val;
			fg->ct0ca = val;
			break;
		case DTV_V3D_CLE_CT0QEA:
			fg->ct0qea = val;
			fg->ct0ea = val;
			fg->ct0cs = 0x20u; /* RUN */
			fg->bin_running = true;
			fg->bin_waiting_oom = false;
			fg->bin_polls_left = fg->bin_delay_polls;
			break;
		case DTV_V3D_CLE_CT1QBA:
			fg->ct1qba = val;
			fg->ct1ca = val;
			break;
		case DTV_V3D_CLE_CT1QEA:
			fg->ct1qea = val;
			fg->ct1ea = val;
			fg->ct1cs = 0x20u; /* RUN */
			fg->render_running = true;
			fg->render_polls_left = fg->render_delay_polls;
			break;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
		case DTV_V3D_CSD_QUEUED_CFG1:
		case DTV_V3D_CSD_QUEUED_CFG2:
		case DTV_V3D_CSD_QUEUED_CFG3:
		case DTV_V3D_CSD_QUEUED_CFG4:
		case DTV_V3D_CSD_QUEUED_CFG5:
		case DTV_V3D_CSD_QUEUED_CFG6:
		case DTV_V3D_CSD_QUEUED_CFG7:
			fg->csd_cfg[(off - DTV_V3D_CSD_QUEUED_CFG0) / 4u] = val;
			break;
		case DTV_V3D_CSD_QUEUED_CFG0:
			/* the write that starts the job */
			fg->csd_cfg[0] = val;
			fg->csd_running = true;
			fg->csd_polls_left = fg->csd_delay_polls;
			fg->csd_cur_cfg4 = fg->csd_cfg[4];
			fg->csd_status = (fg->csd_status & ~3u) | 2u; /* HAVE_CURRENT_DISPATCH */
			break;
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
		default:
			break;
		}
		return;
	}
}

static void
fake_delay_us(void *ctx, uint32_t us)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	if (fg->delay_count < 64u) {
		fg->delay_log[fg->delay_count] = us;
	}
	fg->delay_count++;
	fg->now_us += (uint64_t)us;
}

static uint64_t
fake_now_us(void *ctx)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	return fg->now_us;
}

static int
fake_alloc_contig(void *ctx, size_t size, size_t align, uint64_t phys_mask,
    bool uncached, struct dtv_v3d_contig *out)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	uint32_t slot = MAX_ALLOCS;

	for (uint32_t i = 0u; i < MAX_ALLOCS; i++) {
		if (!fg->allocs[i].active) {
			slot = i;
			break;
		}
	}
	if (slot == MAX_ALLOCS) {
		return DTV_V3D_ERR_NOMEM;
	}

	void *mem = calloc(1u, size);
	if (mem == NULL) {
		return DTV_V3D_ERR_NOMEM;
	}

	size_t eff_align = (align > DTV_V3D_PAGE_SIZE) ? align : DTV_V3D_PAGE_SIZE;
	uint64_t phys;
	if (phys_mask != 0ULL && phys_mask <= DTV_MBOX_DMA_MASK) {
		phys = (fg->next_low_phys + eff_align - 1u) & ~(uint64_t)(eff_align - 1u);
		fg->next_low_phys = phys + size;
	} else {
		phys = (fg->next_high_phys + eff_align - 1u) & ~(uint64_t)(eff_align - 1u);
		fg->next_high_phys = phys + size;
	}

	if (phys_mask != 0ULL && (phys + size - 1ULL) > phys_mask) {
		free(mem);
		return DTV_V3D_ERR_NOMEM;
	}

	fg->allocs[slot].active = true;
	fg->allocs[slot].virt = mem;
	fg->allocs[slot].phys = phys;
	fg->allocs[slot].size = size;
	fg->allocs[slot].align = align;
	fg->allocs[slot].uncached = uncached;
	fg->live_allocs++;

	out->virt = mem;
	out->phys = phys;
	out->size = size;
	out->opaque = &fg->allocs[slot];
	return DTV_V3D_OK;
}

static void
fake_free_contig(void *ctx, struct dtv_v3d_contig *buf)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	struct fake_alloc *al = (struct fake_alloc *)buf->opaque;

	if (al != NULL && al->active) {
		free(al->virt);
		memset(al, 0, sizeof(*al));
		fg->live_allocs--;
	}
	memset(buf, 0, sizeof(*buf));
}

static void __attribute__((format(printf, 2, 3)))
fake_log(void *ctx, const char *fmt, ...)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	va_list ap;

	if (fg->log_len + 1u >= sizeof(fg->log_buf)) {
		return;
	}
	va_start(ap, fmt);
	int n = vsnprintf(fg->log_buf + fg->log_len,
	    sizeof(fg->log_buf) - fg->log_len, fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t avail = sizeof(fg->log_buf) - 1u - fg->log_len;
		fg->log_len += ((size_t)n < avail) ? (size_t)n : avail;
	}
}

static void
fake_barrier(void *ctx)
{
	(void)ctx;
}

static void
fake_wait_prepare(void *ctx, uint32_t timeout_us)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	if (fg->wait_prepared) {
		fg->wait_protocol_errors++;
	}
	fg->wait_prepared = true;
	fg->wait_timeout_us = timeout_us;
	fg->wait_prepare_count++;
}

static void
fake_wait_cancel(void *ctx)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	if (!fg->wait_prepared) {
		fg->wait_protocol_errors++;
	}
	fg->wait_prepared = false;
	fg->wait_cancel_count++;
}

static bool
fake_wait_block(void *ctx)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;
	uint32_t core_unmasked = ~fg->core_int_msk;
	uint32_t hub_unmasked = ~fg->hub_int_msk;

	if (!fg->wait_prepared) {
		fg->wait_protocol_errors++;
	}
	fg->wait_prepared = false;
	fg->wait_block_count++;
	if (fg->wait_block_recorded < 16u) {
		fg->wait_block_core_unmasked[fg->wait_block_recorded] = core_unmasked;
		fg->wait_block_hub_unmasked[fg->wait_block_recorded] = hub_unmasked;
		fg->wait_block_recorded++;
	}

	/* Advance active non-hanging GPU work so it raises its status bit. */
	if (fg->bin_running) {
		if (fg->bin_mmu_fault) {
			fg->bin_running = false;
			fg->hub_int_sts |= fg->fault_hub_bits;
			fg->mmu_vio_id = fg->fault_vio_id;
			fg->mmu_vio_addr = fg->fault_vio_addr_raw;
			fake_update_gic(fg);
		} else if (!fg->bin_hang && !fg->bin_waiting_oom) {
			if (fg->bin_oom_remaining > 0u) {
				fg->bin_oom_remaining--;
				fg->bin_oom_delay_polls = 0u;
				fg->bin_waiting_oom = true;
				fg->core_int_sts |= DTV_V3D_CORE_IRQ_OUTOMEM;
				fake_update_gic(fg);
			} else {
				fg->bin_running = false;
				fg->bin_polls_left = 0u;
				fg->ct0ca = fg->ct0ea;
				fg->bfc++;
				fg->core_int_sts |= DTV_V3D_CORE_IRQ_FLDONE;
				fake_update_gic(fg);
			}
		}
	}
	if (fg->render_running) {
		if (fg->render_mmu_fault) {
			fg->render_running = false;
			fg->hub_int_sts |= fg->fault_hub_bits;
			fg->mmu_vio_id = fg->fault_vio_id;
			fg->mmu_vio_addr = fg->fault_vio_addr_raw;
			fake_update_gic(fg);
		} else if (!fg->render_hang) {
			fg->render_running = false;
			fg->render_polls_left = 0u;
			fg->ct1ca = fg->ct1ea;
			fg->rfc++;
			fg->core_int_sts |= DTV_V3D_CORE_IRQ_FRDONE;
			fake_update_gic(fg);
		}
	}
	if (fg->tfu_running && !fg->tfu_hang) {
		uint32_t cvtct = (fg->tfu_cs & DTV_V3D_TFU_CS_CVTCT_MASK) >>
		    DTV_V3D_TFU_CS_CVTCT_SHIFT;
		cvtct = (cvtct + 1u) & 0xffu;
		fg->tfu_cs = (fg->tfu_cs &
		    ~(DTV_V3D_TFU_CS_CVTCT_MASK | DTV_V3D_TFU_CS_BUSY)) |
		    (cvtct << DTV_V3D_TFU_CS_CVTCT_SHIFT);
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
		uint32_t faults = fg->tfu_faults;

		if (fg->tfu_blit) {
			fake_tfu_blit(fg);
		}
		if (fg->tfu_faults != faults) {
			/* A violation aborts the job: it never completes. */
			return true;
		}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
		fg->tfu_running = false;
		fg->tfu_polls_left = 0u;
		if ((fg->tfu_icfg & DTV_V3D_TFU_ICFG_IOC) != 0u) {
			fg->hub_int_sts |= DTV_V3D_HUB_IRQ_TFUC;
			fake_update_gic(fg);
		}
	}

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	if (fg->csd_running) {
		fake_csd_step(fg, true);
	}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

	/* Deliver the interrupt if an unmasked status bit is now pending. */
	if (fg->lose_irqs > 0u) {
		fg->lose_irqs--;
	} else if ((((fg->core_int_sts & ~fg->core_int_msk) != 0u) ||
	     ((fg->hub_int_sts & ~fg->hub_int_msk) != 0u)) &&
	    fg->hw != NULL) {
		fg->now_us += 50ULL;
		if (dtv_v3d_hw_irq(fg->hw) != 0u) {
			fg->now_us += (uint64_t)fg->wake_us;
			return true;
		}
	}

	/* Otherwise the safety timeout expired. */
	fg->now_us += (uint64_t)fg->wait_timeout_us;
	return false;
}

static const struct dtv_v3d_ops g_fake_ops = {
	.read32       = fake_read32,
	.write32      = fake_write32,
	.delay_us     = fake_delay_us,
	.now_us       = fake_now_us,
	.alloc_contig = fake_alloc_contig,
	.free_contig  = fake_free_contig,
	.log          = fake_log,
	.barrier      = fake_barrier,
	.wait_prepare = NULL,
	.wait_block   = NULL,
	.wait_cancel  = NULL,
};

static const struct dtv_v3d_ops g_fake_irq_ops = {
	.read32       = fake_read32,
	.write32      = fake_write32,
	.delay_us     = fake_delay_us,
	.now_us       = fake_now_us,
	.alloc_contig = fake_alloc_contig,
	.free_contig  = fake_free_contig,
	.log          = fake_log,
	.barrier      = fake_barrier,
	.wait_prepare = fake_wait_prepare,
	.wait_block   = fake_wait_block,
	.wait_cancel  = fake_wait_cancel,
};

static const struct dtv_v3d_bases g_fake_bases = {
	.hub   = FAKE_BASE_HUB,
	.core0 = FAKE_BASE_CORE0,
	.sms   = FAKE_BASE_SMS,
	.pm    = FAKE_BASE_PM,
	.mbox  = FAKE_BASE_MBOX,
	.gicd  = FAKE_BASE_GICD,
};

static int
find_event(const struct fake_gpu *fg, uint32_t start, enum fake_evt_kind kind, uint32_t reg_or_tag)
{
	for (uint32_t i = start; i < fg->event_count; i++) {
		if (fg->events[i].kind == kind && fg->events[i].reg_or_tag == reg_or_tag) {
			return (int)i;
		}
	}
	return -1;
}

static int
count_substr(const char *haystack, const char *needle)
{
	int count = 0;
	const char *p = haystack;
	size_t nlen = strlen(needle);
	while ((p = strstr(p, needle)) != NULL) {
		count++;
		p += nlen;
	}
	return count;
}

/* --------------------------------------------------------------------------
 * Scenario 0: ABI / DRM struct layout checks
 * -------------------------------------------------------------------------- */
static void
test_abi_layouts(void)
{
	check(sizeof(struct drm_v3d_submit_cl) == 72u, "sizeof(drm_v3d_submit_cl) == 72");
	check(sizeof(struct drm_v3d_wait_bo) == 16u, "sizeof(drm_v3d_wait_bo) == 16");
	check(sizeof(struct drm_v3d_create_bo) == 16u, "sizeof(drm_v3d_create_bo) == 16");
	check(sizeof(struct drm_v3d_get_param) == 16u, "sizeof(drm_v3d_get_param) == 16");
	check(sizeof(struct drm_v3d_get_bo_offset) == 8u, "sizeof(drm_v3d_get_bo_offset) == 8");
	check(sizeof(struct dtv_v3d_fb) == 32u, "sizeof(dtv_v3d_fb) == 32");
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	/* Mesa's include/drm-uapi/v3d_drm.h layout (tests/dtvdrm_host.c checks the same
	 * numbers on Mesa's own structure). */
	check(sizeof(struct drm_v3d_submit_csd) == 88u &&
	    offsetof(struct drm_v3d_submit_csd, coef) == 28u &&
	    offsetof(struct drm_v3d_submit_csd, bo_handles) == 48u &&
	    offsetof(struct drm_v3d_submit_csd, bo_handle_count) == 56u &&
	    offsetof(struct drm_v3d_submit_csd, perfmon_id) == 68u &&
	    offsetof(struct drm_v3d_submit_csd, extensions) == 72u &&
	    offsetof(struct drm_v3d_submit_csd, flags) == 80u &&
	    offsetof(struct drm_v3d_submit_csd, pad) == 84u,
	    "drm_v3d_submit_csd: 88 bytes, Mesa's offsets (macOS)");
	check(DTV_V3D_SEL_SUBMIT_CSD == 9 && DTV_V3D_SEL_COUNT >= 13,
	    "DTV_V3D_SEL_SUBMIT_CSD is selector 9 (macOS)");
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
}

/* --------------------------------------------------------------------------
 * Scenario 1: Start from cold
 * -------------------------------------------------------------------------- */
static void
test_start_cold(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	fake_gpu_init(&fg);

	int rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "cold start succeeds");
	check(fg.pm_bad_password_writes == 0u, "cold start: all PM writes carry password 0x5a000000");
	check(fg.pm_write_count > 0u, "cold start: PM writes issued");
	check(fg.pm_max_inrush_written == 1u, "cold start: PM stopped at first inrush step granting POWOK (step 1)");
	check((fg.pm_grafx & (DTV_PM_POWUP | DTV_PM_POWOK | DTV_PM_ISPOW |
	    DTV_PM_MEMREP | DTV_PM_MRDONE | DTV_PM_ISFUNC)) ==
	    (DTV_PM_POWUP | DTV_PM_POWOK | DTV_PM_ISPOW |
	    DTV_PM_MEMREP | DTV_PM_MRDONE | DTV_PM_ISFUNC),
	    "cold start: PM_GRAFX fully powered and unisolated");
	check((fg.pm_grafx_2712 & DTV_PM_V3DRSTN) != 0u, "cold start: PM_V3DRSTN deasserted");

	check(fg.mbox_illegal_set_tags == 0u, "cold start: no forbidden SET firmware tags");
	check(fg.mbox_tag_count == 4u, "cold start: exactly 4 mailbox tags sent");
	check(fg.mbox_tags[0].tag == DTV_FW_TAG_GET_CLK_STATE && fg.mbox_tags[0].clk_id == 5u,
	    "cold start: mbox[0] is GET_CLOCK_STATE clk 5");
	check(fg.mbox_tags[1].tag == DTV_FW_TAG_SET_CLK_STATE && fg.mbox_tags[1].clk_id == 5u &&
	    fg.mbox_tags[1].in_val == 1u,
	    "cold start: mbox[1] is SET_CLOCK_STATE {5, 1}");
	check(fg.mbox_tags[2].tag == DTV_FW_TAG_GET_CLK_RATE && fg.mbox_tags[2].clk_id == 5u,
	    "cold start: mbox[2] is GET_CLOCK_RATE clk 5");
	check(fg.mbox_tags[3].tag == DTV_FW_TAG_GET_CLK_MEASURED && fg.mbox_tags[3].clk_id == 5u,
	    "cold start: mbox[3] is GET_CLOCK_MEASURED clk 5");

	/* Verify strict ordering: PM < MBOX < SMS < V3D MMU/CORE. */
	int idx_pm_rst = find_event(&fg, 0u, EVT_PM_WR, DTV_PM_GRAFX_2712);
	int idx_mbox0 = find_event(&fg, 0u, EVT_MBOX_TAG, DTV_FW_TAG_GET_CLK_STATE);
	int idx_sms_tee = find_event(&fg, 0u, EVT_SMS_WR, DTV_V3D_SMS_TEE_CS);
	int idx_sms_ree = find_event(&fg, 0u, EVT_SMS_WR, DTV_V3D_SMS_REE_CS);
	int idx_mmu_pt = find_event(&fg, 0u, EVT_HUB_WR, DTV_V3D_MMU_PT_PA_BASE);
	check(idx_pm_rst >= 0 && idx_mbox0 > idx_pm_rst, "cold start: PM reset precedes mailbox");
	check(idx_sms_tee > idx_mbox0 && idx_sms_ree > idx_sms_tee,
	    "cold start: mailbox precedes SMS TEE then SMS REE");
	check(idx_mmu_pt > idx_sms_ree, "cold start: SMS reset precedes MMU setup");

	/* Hardware state, MMU, overflow, IRQ masks, logs. */
	check(hw.ver == 71u, "cold start: detected V3D version 71");
	check(hw.pa_width == 40u && hw.va_width == 40u, "cold start: parsed PA=40 VA=40");
	check(fg.l2tflsta == 0u && fg.l2tflend == ~0u, "cold start: L2TFLSTA=0 L2TFLEND=~0");
	check(fg.mmu_pt_pa_base == (uint32_t)(hw.pt.phys >> 12), "cold start: MMU_PT_PA_BASE set");
	check((fg.mmu_ctl & DTV_V3D_MMU_CTL_EN) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_PTI_EN) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_PTI_ABORT) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_PTI_INT) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_WRV_ABORT) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_WRV_INT) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_CAP_ABORT) != 0u &&
	    (fg.mmu_ctl & DTV_V3D_MMU_CTL_CAP_INT) != 0u,
	    "cold start: MMU_CTL has enable + abort + interrupt bits");
	check(fg.mmu_illegal_addr == ((uint32_t)(hw.scratch.phys >> 12) | DTV_V3D_MMU_ILLEGAL_EN),
	    "cold start: MMU_ILLEGAL_ADDR points to scratch page with enable bit");
	check((fg.mmuc_ctl & DTV_V3D_MMUC_ENABLE) != 0u, "cold start: MMUC enabled");
	check(fg.mmuc_flush_count >= 1u + DTV_V3D_OVERFLOW_COUNT &&
	    fg.mmu_tlb_clear_count >= 1u + DTV_V3D_OVERFLOW_COUNT,
	    "cold start: MMU flushed for init and overflow BOs");
	check(fg.core_int_msk == ~DTV_V3D_CORE_IRQS_V71, "cold start: core0 IRQ mask unmasked V71 sources");
	check(fg.hub_int_msk == ~DTV_V3D_HUB_IRQS_V71, "cold start: hub IRQ mask unmasked V71 sources");

	check(strstr(fg.log_buf, "dtv gpu: pm ") != NULL, "cold start: logged PM line");
	check(strstr(fg.log_buf, "dtv gpu: clock ") != NULL, "cold start: logged clock line");
	check(strstr(fg.log_buf, "dtv gpu: sms ") != NULL, "cold start: logged SMS line");
	check(strstr(fg.log_buf, "dtv gpu: v3d ver 71 ") != NULL, "cold start: logged v3d ver 71 line");
	check(strstr(fg.log_buf, "dtv gpu: mmu ") != NULL, "cold start: logged MMU line");
	check(strstr(fg.log_buf, "dtv gpu: ready") != NULL, "cold start: logged ready line");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "cold start: stop frees all contiguous allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 2: Firmware left everything already on
 * -------------------------------------------------------------------------- */
static void
test_start_warm(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	fake_gpu_init(&fg);

	fg.pm_grafx = DTV_PM_POWUP | DTV_PM_POWOK | DTV_PM_ISPOW |
	    DTV_PM_MEMREP | DTV_PM_MRDONE | DTV_PM_ISFUNC;
	fg.pm_grafx_2712 = DTV_PM_V3DRSTN;
	fg.fw_clk_state = DTV_FW_CLK_STATE_ON;

	int rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "warm start succeeds");
	check(fg.pm_write_count == 0u, "warm start: zero PM writes");
	check(fg.mbox_illegal_set_tags == 0u, "warm start: zero forbidden SET tags");
	check(fg.mbox_tag_count == 3u, "warm start: only 3 GET mailbox tags sent (no SET_CLOCK_STATE)");
	check(fg.mbox_tags[0].tag == DTV_FW_TAG_GET_CLK_STATE &&
	    fg.mbox_tags[1].tag == DTV_FW_TAG_GET_CLK_RATE &&
	    fg.mbox_tags[2].tag == DTV_FW_TAG_GET_CLK_MEASURED,
	    "warm start: mailbox tags are GET_STATE, GET_RATE, GET_MEASURED");
	check(strstr(fg.log_buf, "already on") != NULL, "warm start: logs already on");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "warm start: stop frees all allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 3: Start timeouts & wrong version (bounded, nothing touched after)
 * -------------------------------------------------------------------------- */
static void
test_start_failures(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	int rc;

	/* 3a: POWOK never comes. */
	fake_gpu_init(&fg);
	fg.pm_powok_step = -1;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_TIMEOUT, "POWOK timeout returns TIMEOUT");
	check(fg.pm_bad_password_writes == 0u, "POWOK timeout: PM password always valid");
	check(fg.mbox_access_count == 0u && fg.sms_access_count == 0u && fg.v3d_access_count == 0u,
	    "POWOK timeout: nothing of mailbox, SMS, or GPU touched");
	check(strstr(fg.log_buf, "timeout") != NULL, "POWOK timeout: logged timeout");
	check((fg.pm_grafx & DTV_PM_POWUP) == 0u, "POWOK timeout: rolled back POWUP");

	/* 3b: MRDONE never comes. */
	fake_gpu_init(&fg);
	fg.pm_mrdone_delay = -1;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_TIMEOUT, "MRDONE timeout returns TIMEOUT");
	check(fg.mbox_access_count == 0u && fg.sms_access_count == 0u && fg.v3d_access_count == 0u,
	    "MRDONE timeout: nothing of mailbox, SMS, or GPU touched");
	check((fg.pm_grafx & (DTV_PM_POWUP | DTV_PM_ISPOW)) == 0u,
	    "MRDONE timeout: rolled back ISPOW and POWUP");

	/* 3c: Mailbox never answers. */
	fake_gpu_init(&fg);
	fg.mbox_silent = true;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_TIMEOUT, "mailbox silent returns TIMEOUT");
	check(fg.sms_access_count == 0u && fg.v3d_access_count == 0u,
	    "mailbox silent: nothing of SMS or GPU touched");
	check(fg.live_allocs == 0u, "mailbox silent: mailbox buffer freed on failure");
	check(strstr(fg.log_buf, "timeout") != NULL, "mailbox silent: logged timeout");

	/* 3d: SMS TEE_CS never reaches IDLE. */
	fake_gpu_init(&fg);
	fg.sms_wake_delay = -1;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_TIMEOUT, "SMS wake timeout returns TIMEOUT");
	check(fg.v3d_access_count == 0u, "SMS wake timeout: nothing of V3D hub/core touched");
	check(strstr(fg.log_buf, "timeout") != NULL, "SMS wake timeout: logged timeout");

	/* 3e: SMS REE_CS stuck in RESETTING. */
	fake_gpu_init(&fg);
	fg.sms_reset_delay = -1;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_TIMEOUT, "SMS reset timeout returns TIMEOUT");
	check(fg.v3d_access_count == 0u, "SMS reset timeout: nothing of V3D hub/core touched");

	/* 3f: Wrong V3D hardware version (42 instead of 71). */
	fake_gpu_init(&fg);
	fg.hub_ident1 = FAKE_HUB_IDENT1_V42;
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_ERR_UNSUPPORTED, "wrong version (42) returns UNSUPPORTED");
	check(fg.mmu_ctl == 0u && fg.live_allocs == 0u,
	    "wrong version: MMU not configured and no allocations leaked");
	check(strstr(fg.log_buf, "unsupported v3d version 42") != NULL,
	    "wrong version: logged reason");
}

/* --------------------------------------------------------------------------
 * Scenario 4: BO create/free, PTEs, MMU flush, reuse, exhaustion
 * -------------------------------------------------------------------------- */
static void
test_bo_mmu(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	fake_gpu_init(&fg);

	int rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "BO test: start succeeds");

	uint32_t *pt = (uint32_t *)hw.pt.virt;
	check(pt[0] == 0u, "BO test: GPU page 0 is unmapped");

	uint32_t flushes_before = fg.mmuc_flush_count;
	uint32_t tlbs_before = fg.mmu_tlb_clear_count;

	uint32_t pfns_a[3] = { 0x12345u, 0x20001u, 0x3ffffu };
	uint32_t off_a = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, pfns_a, 3u, &off_a);
	check(rc == DTV_V3D_OK, "BO A map succeeds");
	check(off_a >= DTV_V3D_PAGE_SIZE && (off_a & 0xfffu) == 0u,
	    "BO A offset is page-aligned and non-zero (never page 0)");
	uint32_t pg_a = off_a >> 12;
	check(pt[pg_a + 0] == (pfns_a[0] | DTV_V3D_PTE_VALID | DTV_V3D_PTE_WRITEABLE) &&
	    pt[pg_a + 1] == (pfns_a[1] | DTV_V3D_PTE_VALID | DTV_V3D_PTE_WRITEABLE) &&
	    pt[pg_a + 2] == (pfns_a[2] | DTV_V3D_PTE_VALID | DTV_V3D_PTE_WRITEABLE),
	    "BO A PTEs equal pfn | VALID | WRITEABLE (4 KiB only, no big/super bits)");
	const uint32_t guard = (uint32_t)(hw.scratch.phys >> 12) | DTV_V3D_PTE_VALID;
	check(pt[pg_a + 3] == guard, "the page behind BO A is the scratch page, to read only");
	check(fg.mmuc_flush_count == flushes_before + 1u &&
	    fg.mmu_tlb_clear_count == tlbs_before + 1u,
	    "BO A map flushed MMUC and cleared TLB");

	uint32_t pfns_b[5] = { 0x40000u, 0x40001u, 0x40002u, 0x40003u, 0x40004u };
	uint32_t off_b = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, pfns_b, 5u, &off_b);
	check(rc == DTV_V3D_OK && off_b == off_a + 4u * DTV_V3D_PAGE_SIZE && pt[pg_a + 3] == guard &&
	    pt[(off_b >> 12) + 5u] == guard, "BO B placed behind BO A and the page behind it");

	/* Unmap BO A and check zeroing + flush. */
	flushes_before = fg.mmuc_flush_count;
	tlbs_before = fg.mmu_tlb_clear_count;
	rc = dtv_v3d_hw_unmap_bo(&hw, off_a, 3u);
	check(rc == DTV_V3D_OK, "BO A unmap succeeds");
	check(pt[pg_a + 0] == 0u && pt[pg_a + 1] == 0u && pt[pg_a + 2] == 0u && pt[pg_a + 3] == 0u &&
	    pt[pg_a + 4] == (pfns_b[0] | DTV_V3D_PTE_VALID | DTV_V3D_PTE_WRITEABLE),
	    "BO A PTEs zeroed after unmap, the one behind it too, and BO B's left alone");
	check(fg.mmuc_flush_count == flushes_before + 1u &&
	    fg.mmu_tlb_clear_count == tlbs_before + 1u,
	    "BO A unmap flushed MMUC and cleared TLB");

	/* Freed pages reused via first-fit. */
	uint32_t pfns_c[2] = { 0x50000u, 0x50001u };
	uint32_t off_c = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, pfns_c, 2u, &off_c);
	check(rc == DTV_V3D_OK && off_c == off_a, "BO C reuses BO A's freed first-fit page");

	/* Coalescing test: free B and C, then map 8 pages -> must land at off_a. */
	check(dtv_v3d_hw_unmap_bo(&hw, off_b, 5u) == DTV_V3D_OK, "BO B unmap succeeds");
	check(dtv_v3d_hw_unmap_bo(&hw, off_c, 2u) == DTV_V3D_OK, "BO C unmap succeeds");
	uint32_t pfns_d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	uint32_t off_d = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, pfns_d, 8u, &off_d);
	check(rc == DTV_V3D_OK && off_d == off_a, "BO D reuses coalesced 8-page span at off_a");
	check(dtv_v3d_hw_unmap_bo(&hw, off_d, 8u) == DTV_V3D_OK, "BO D unmap succeeds");

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	/* With the job queue the flush waits for the next job: one for them all. */
	flushes_before = fg.mmuc_flush_count;
	check(dtv_v3d_hw_flush_pending(&hw) == DTV_V3D_OK &&
	    fg.mmuc_flush_count == flushes_before, "nothing to flush after a map that flushed");
	hw.defer_flush = true;
	check(dtv_v3d_hw_map_bo(&hw, pfns_a, 3u, &off_a) == DTV_V3D_OK &&
	    dtv_v3d_hw_map_bo(&hw, pfns_b, 5u, &off_b) == DTV_V3D_OK &&
	    dtv_v3d_hw_unmap_bo(&hw, off_a, 3u) == DTV_V3D_OK &&
	    fg.mmuc_flush_count == flushes_before && hw.flush_wanted,
	    "deferred: two maps and an unmap flush nothing");
	check(dtv_v3d_hw_flush_pending(&hw) == DTV_V3D_OK && !hw.flush_wanted &&
	    fg.mmuc_flush_count == flushes_before + 1u, "deferred: one flush before the job");
	check(dtv_v3d_hw_unmap_bo(&hw, off_b, 5u) == DTV_V3D_OK && hw.flush_wanted &&
	    dtv_v3d_hw_reset(&hw) == DTV_V3D_OK && !hw.flush_wanted,
	    "deferred: a reset flushes too");
	hw.defer_flush = false;
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

	/* Invalid PFN rejected. */
	uint32_t bad_pfn[1] = { DTV_V3D_PTE_PFN_LIMIT };
	uint32_t bad_off = 0u;
	check(dtv_v3d_hw_map_bo(&hw, bad_pfn, 1u, &bad_off) == DTV_V3D_ERR_INVAL,
	    "PFN >= 2^28 rejected with INVAL");

	/* Exhaust the entire 4 GiB GPU VA space (using 256K-page chunks + remainder). */
	uint32_t chunk_pages = 262144u; /* 1 GiB of GPU VA; PFN array is 1 MiB on host */
	uint32_t *big_pfns = (uint32_t *)malloc(chunk_pages * sizeof(uint32_t));
	check(big_pfns != NULL, "host PFN scratch allocated for exhaustion test");
	for (uint32_t i = 0u; i < chunk_pages; i++) {
		big_pfns[i] = 0x1000u + (i & 0xffffu);
	}

	/* each buffer takes one page more, the one behind it */
	uint32_t used_by_overflow = DTV_V3D_OVERFLOW_COUNT * (DTV_V3D_OVERFLOW_PAGES + 1u);
	uint32_t total_free = (DTV_V3D_PT_ENTRIES - 1u) - used_by_overflow;
	uint32_t chunk_offs[5];
	uint32_t chunk_lens[5];
	uint32_t nchunks = 0u;
	while (total_free > 1u) {
		uint32_t n = (total_free - 1u > chunk_pages) ? chunk_pages : total_free - 1u;
		rc = dtv_v3d_hw_map_bo(&hw, big_pfns, n, &chunk_offs[nchunks]);
		if (rc != DTV_V3D_OK) {
			break;
		}
		chunk_lens[nchunks] = n;
		nchunks++;
		total_free -= n + 1u;
	}
	check(total_free == 0u && nchunks == 4u, "exhausted entire remaining 4 GiB GPU VA space");
	check(pt[0] == 0u, "page 0 still unmapped even at full VA exhaustion");

	uint32_t extra_off = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, big_pfns, 1u, &extra_off);
	check(rc == DTV_V3D_ERR_NOMEM, "mapping 1 more page after VA exhaustion returns NOMEM");

	/* Free one chunk and verify allocation succeeds again. */
	check(dtv_v3d_hw_unmap_bo(&hw, chunk_offs[1], chunk_lens[1]) == DTV_V3D_OK,
	    "unmap chunk[1] succeeds");
	rc = dtv_v3d_hw_map_bo(&hw, big_pfns, 16u, &extra_off);
	check(rc == DTV_V3D_OK && extra_off == chunk_offs[1],
	    "mapping after freeing chunk[1] succeeds at freed offset");
	check(dtv_v3d_hw_unmap_bo(&hw, extra_off, 16u) == DTV_V3D_OK, "unmap extra BO");

	for (uint32_t i = 0u; i < nchunks; i++) {
		if (i != 1u) {
			dtv_v3d_hw_unmap_bo(&hw, chunk_offs[i], chunk_lens[i]);
		}
	}
	free(big_pfns);
	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "BO test: stop frees all allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 5: Bin+render, render-only, OOM, hang, MMU violation, bad args
 * -------------------------------------------------------------------------- */
static void
test_jobs(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;
	int rc;

	fake_gpu_init(&fg);
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "jobs test: start succeeds");

	/* 5a: Bin + Render + FLUSH_CACHE with write-order check. */
	fg.event_count = 0u;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00200000u;
	sub.bcl_end   = 0x00200100u;
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201200u;
	sub.qma       = 0x00300000u;
	sub.qms       = 0x00040000u;
	sub.qts       = 0x00340000u;
	sub.flags     = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;

	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "bin+render+flush job succeeds");
	check(fg.ct0qma == sub.qma && fg.ct0qms == sub.qms, "bin+render: QMA/QMS written");
	check(fg.ct0qts == (sub.qts | DTV_V3D_CLE_CT0QTS_EN), "bin+render: QTS written with ENABLE bit");
	check(fg.ct0qba == sub.bcl_start && fg.ct0qea == sub.bcl_end, "bin+render: CT0QBA/CT0QEA written");
	check(fg.ct1qba == sub.rcl_start && fg.ct1qea == sub.rcl_end, "bin+render: CT1QBA/CT1QEA written");
	check(fg.core_int_sts == 0u, "bin+render: core done bits cleared");
	check(fg.bfc == 1u && fg.rfc == 1u, "bin+render: 1 bin and 1 render completed");
	check(fg.l2t_flush_count == 2u && fg.slca_inval_count == 2u,
	    "bin+render: caches invalidated before bin and before render");
	check(fg.tmuwcf_count == 1u && fg.l2t_clean_count == 1u,
	    "bin+render: TMUWCF and L2T clean executed for FLUSH_CACHE");

	/* Verify Linux's exact register write order. */
	int e_bpos0  = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_PTB_BPOS);
	int e_inv1   = find_event(&fg, (uint32_t)(e_bpos0 + 1), EVT_CORE_WR, DTV_V3D_CORE_SLCACTL);
	int e_qma    = find_event(&fg, (uint32_t)(e_inv1 + 1), EVT_CORE_WR, DTV_V3D_CLE_CT0QMA);
	int e_qms    = find_event(&fg, (uint32_t)(e_qma + 1), EVT_CORE_WR, DTV_V3D_CLE_CT0QMS);
	int e_qts    = find_event(&fg, (uint32_t)(e_qms + 1), EVT_CORE_WR, DTV_V3D_CLE_CT0QTS);
	int e_ct0ba  = find_event(&fg, (uint32_t)(e_qts + 1), EVT_CORE_WR, DTV_V3D_CLE_CT0QBA);
	int e_ct0ea  = find_event(&fg, (uint32_t)(e_ct0ba + 1), EVT_CORE_WR, DTV_V3D_CLE_CT0QEA);
	int e_flclr  = find_event(&fg, (uint32_t)(e_ct0ea + 1), EVT_CORE_WR, DTV_V3D_CORE_INT_CLR);
	int e_inv2   = find_event(&fg, (uint32_t)(e_flclr + 1), EVT_CORE_WR, DTV_V3D_CORE_SLCACTL);
	int e_ct1ba  = find_event(&fg, (uint32_t)(e_inv2 + 1), EVT_CORE_WR, DTV_V3D_CLE_CT1QBA);
	int e_ct1ea  = find_event(&fg, (uint32_t)(e_ct1ba + 1), EVT_CORE_WR, DTV_V3D_CLE_CT1QEA);
	int e_frclr  = find_event(&fg, (uint32_t)(e_ct1ea + 1), EVT_CORE_WR, DTV_V3D_CORE_INT_CLR);
	int e_clean  = find_event(&fg, (uint32_t)(e_frclr + 1), EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL);
	check(e_bpos0 >= 0 && e_inv1 > e_bpos0 && e_qma > e_inv1 && e_qms > e_qma &&
	    e_qts > e_qms && e_ct0ba > e_qts && e_ct0ea > e_ct0ba && e_flclr > e_ct0ea &&
	    e_inv2 > e_flclr && e_ct1ba > e_inv2 && e_ct1ea > e_ct1ba &&
	    e_frclr > e_ct1ea && e_clean > e_frclr,
	    "bin+render: register writes follow Linux's exact order");

	/* 5b: Render-only job (bcl_start == bcl_end, no FLUSH_CACHE). */
	fg.event_count = 0u;
	uint32_t prev_bfc = fg.bfc;
	uint32_t prev_rfc = fg.rfc;
	uint32_t prev_clean = fg.l2t_clean_count;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00200000u;
	sub.bcl_end   = 0x00200000u;
	sub.rcl_start = 0x00202000u;
	sub.rcl_end   = 0x00202100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "render-only job succeeds");
	check(fg.bfc == prev_bfc && fg.rfc == prev_rfc + 1u,
	    "render-only: bin skipped, render completed");
	check(find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CLE_CT0QEA) < 0,
	    "render-only: CT0QEA never written");
	check(fg.l2t_clean_count == prev_clean, "render-only: no cache clean when flag unset");

	/* 5c: Binner out-of-memory served with 2 overflow BOs. */
	fg.bin_oom_remaining = 2u;
	fg.overflow_supply_count = 0u;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00203000u;
	sub.bcl_end   = 0x00203100u;
	sub.rcl_start = 0x00204000u;
	sub.rcl_end   = 0x00204100u;
	sub.qma       = 0x00300000u;
	sub.qms       = 0x00040000u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "OOM job (2 overflows) succeeds");
	check(fg.overflow_supply_count == 2u, "OOM job: 2 overflow BOs supplied");
	check(fg.bpoa_log[0] == hw.overflow[0].gpu_offset &&
	    fg.bpoa_log[1] == hw.overflow[1].gpu_offset &&
	    fg.bpoa_log[0] != fg.bpoa_log[1],
	    "OOM job: distinct pre-allocated overflow BO addresses written to PTB_BPOA");
	check(fg.bpos_log[0] == DTV_V3D_OVERFLOW_BYTES &&
	    fg.bpos_log[1] == DTV_V3D_OVERFLOW_BYTES,
	    "OOM job: 256 KiB written to PTB_BPOS each time");

	/* 5d: Binner OOM exhaustion (one more than the pool holds). */
	fg.bin_oom_remaining = DTV_V3D_OVERFLOW_COUNT + 1u;
	fg.overflow_supply_count = 0u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_NOMEM, "OOM pool exhaustion returns NOMEM");
	check(strstr(fg.log_buf, "binner OOM pool exhausted") != NULL,
	    "OOM pool exhaustion logged");
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	check(hw.reset_wanted, "OOM pool exhaustion asks for a reset (macOS)");
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK && !hw.reset_wanted,
	    "OOM pool exhaustion: the reset succeeds and clears the request (macOS)");
#endif
	fg.bin_oom_remaining = 0u;
	fg.bin_running = false;
	fg.bin_waiting_oom = false;

	/* 5e: Bin hang scenario -> timeout + CLE state log. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.bin_hang = true;
	uint64_t t_before = fg.now_us;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	uint64_t elapsed = fg.now_us - t_before;
	check(rc == DTV_V3D_ERR_TIMEOUT, "bin hang returns TIMEOUT");
	check(elapsed >= (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "bin hang waited at least DTV_V3D_SUBMIT_TIMEOUT_MS");
	check(strstr(fg.log_buf, "bin timeout") != NULL &&
	    strstr(fg.log_buf, "ct0(") != NULL && strstr(fg.log_buf, "ct1(") != NULL,
	    "bin hang logged CLE state registers");
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	check(hw.reset_wanted, "bin hang asks for a reset (macOS)");
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK, "bin hang: the reset succeeds (macOS)");
#endif
	fg.bin_hang = false;
	fg.bin_running = false;

	/* 5f: Render hang scenario -> timeout + CLE state log. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.render_hang = true;
	sub.bcl_end = sub.bcl_start; /* render-only */
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_TIMEOUT, "render hang returns TIMEOUT");
	check(strstr(fg.log_buf, "render timeout") != NULL &&
	    strstr(fg.log_buf, "ct1(") != NULL,
	    "render hang logged CLE state registers");
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	check(hw.reset_wanted, "render hang asks for a reset (macOS)");
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK, "render hang: the reset succeeds (macOS)");
#endif
	fg.render_hang = false;
	fg.render_running = false;

	/* 5g: MMU violation during bin (PTI, client CLE 0x32). */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.mmu_ctl_ack_count = 0u;
	fg.bin_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.fault_vio_id = 0x32u;         /* CLE */
	fg.fault_vio_addr_raw = 0x00dead00u; /* << (40-32) = 0xdead0000 */
	sub.bcl_start = 0x00205000u;
	sub.bcl_end   = 0x00205100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	/* the fake's job stops at the fault and never finishes: waited for, then a reset */
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted,
	    "bin MMU PTI violation, job never done: TIMEOUT and a reset asked (macOS)");
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK, "bin MMU violation: the reset succeeds (macOS)");
#else
	check(rc == DTV_V3D_ERR_IO, "bin MMU PTI violation returns IO error");
#endif
	check(fg.hub_int_sts == 0u, "bin MMU violation: hub status cleared");
	check(fg.mmu_ctl_ack_count >= 1u, "bin MMU violation: MMU_CTL written back");
	check(strstr(fg.log_buf, "mmu violation") != NULL &&
	    strstr(fg.log_buf, "CLE") != NULL &&
	    strstr(fg.log_buf, "dead0000") != NULL,
	    "bin MMU violation logged client CLE and shifted addr 0xdead0000");
	fg.bin_mmu_fault = false;

	/* 5h: MMU violation during render (WRV, client L2T 0x05). */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.render_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_WRV;
	fg.fault_vio_id = 0x05u;         /* L2T */
	fg.fault_vio_addr_raw = 0x00beef00u; /* << 8 = 0xbeef0000 */
	sub.bcl_end = sub.bcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted,
	    "render MMU WRV violation, job never done: TIMEOUT and a reset asked (macOS)");
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK,
	    "render MMU violation: the reset succeeds (macOS)");
#else
	check(rc == DTV_V3D_ERR_IO, "render MMU WRV violation returns IO error");
#endif
	check(strstr(fg.log_buf, "L2T") != NULL &&
	    strstr(fg.log_buf, "beef0000") != NULL &&
	    strstr(fg.log_buf, "wrv") != NULL,
	    "render MMU violation logged client L2T, wrv, and addr 0xbeef0000");
	fg.render_mmu_fault = false;

#if defined(DTV_V3D_JOB_TIME)
	/*
	 * 5j: The times of a job (hw->last_bin_us, hw->last_render_us; DtvV3D.cpp's
	 * dtvgpu_jobtime).  The fake's clock stands still: it advances by the delays of
	 * the polls only.  A job of bin_delay_polls polls ends at the (n + 1)'th read of
	 * the status, so after n delays of 10 us.  The bin's first read raises OUTOMEM,
	 * and the overflow it is given takes a delay like any other poll: the bin takes
	 * 40 us, of which the overflow's stall is 10, and the render 70.
	 */
	uint64_t t_job = fg.now_us;
	check(hw.last_bin_us == 0u, "job time: no job yet, 0 (polling)");
	fg.bin_delay_polls = 3u;
	fg.render_delay_polls = 7u;
	fg.bin_oom_remaining = 1u;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00206000u;
	sub.bcl_end   = 0x00206100u;
	sub.rcl_start = 0x00207000u;
	sub.rcl_end   = 0x00207100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.overflow_used == 1u,
	    "job time: a bin+render job with one overflow succeeds (polling)");
	check(hw.last_bin_us == 40u, "job time: the bin took 40 us to FLDONE, overflow stall "
	    "included (polling): %llu", (unsigned long long)hw.last_bin_us);
	check(hw.last_render_us == 70u,
	    "job time: the render took 70 us, to FRDONE (polling): %llu",
	    (unsigned long long)hw.last_render_us);
	check(fg.now_us - t_job == hw.last_bin_us + hw.last_render_us,
	    "job time: the two cover the whole job, from its start (polling)");
	/* A job without a bin list: measured from the start, and no bin time left over. */
	t_job = fg.now_us;
	fg.render_delay_polls = 2u;
	sub.bcl_end = sub.bcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.last_bin_us == 0u,
	    "job time: a job without a bin list has last_bin_us 0 (polling)");
	check(hw.last_render_us == 20u && fg.now_us - t_job == 20u,
	    "job time: its render is timed from the start: %llu (polling)",
	    (unsigned long long)hw.last_render_us);
	/* A job that is not started leaves the times of the job before. */
	sub.rcl_end = sub.rcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_INVAL && hw.last_bin_us == 0u && hw.last_render_us == 20u,
	    "job time: a job refused before it starts leaves the last times (polling)");
	fg.bin_oom_remaining = 0u;
	fg.bin_delay_polls = 3u;
	fg.render_delay_polls = 3u;
#endif /* DTV_V3D_JOB_TIME */

	/* 5i: Invalid arguments rejected. */
	memset(&sub, 0, sizeof(sub));
	sub.rcl_start = 0x1000u;
	sub.rcl_end   = 0x2000u;
	sub.pad       = 1u;
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_ERR_INVAL, "submit_cl non-zero pad -> INVAL");

	sub.pad = 0u;
	sub.flags = DRM_V3D_SUBMIT_EXTENSION;
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_ERR_INVAL, "submit_cl unknown flag -> INVAL");

	sub.flags = 0u;
	sub.perfmon_id = 1u;
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_ERR_UNSUPPORTED,
	    "submit_cl perfmon_id != 0 -> UNSUPPORTED");

	sub.perfmon_id = 0u;
	sub.rcl_end = sub.rcl_start;
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_ERR_INVAL,
	    "submit_cl empty RCL -> INVAL");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "jobs test: stop frees all allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 6: GET_PARAM
 * -------------------------------------------------------------------------- */
static void
test_get_param(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_get_param p;

	fake_gpu_init(&fg);
	check(dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases) == DTV_V3D_OK,
	    "GET_PARAM test: start succeeds");

	const struct {
		uint32_t param;
		uint64_t expected;
		const char *name;
	} expected_ok[] = {
		{ DRM_V3D_PARAM_V3D_UIFCFG,             FAKE_UIFCFG,         "UIFCFG" },
		{ DRM_V3D_PARAM_V3D_HUB_IDENT1,         FAKE_HUB_IDENT1_V71, "HUB_IDENT1" },
		{ DRM_V3D_PARAM_V3D_HUB_IDENT2,         FAKE_HUB_IDENT2,     "HUB_IDENT2" },
		{ DRM_V3D_PARAM_V3D_HUB_IDENT3,         FAKE_HUB_IDENT3,     "HUB_IDENT3" },
		{ DRM_V3D_PARAM_V3D_CORE0_IDENT0,       FAKE_CORE0_IDENT0,   "CORE0_IDENT0" },
		{ DRM_V3D_PARAM_V3D_CORE0_IDENT1,       FAKE_CORE0_IDENT1,   "CORE0_IDENT1" },
		{ DRM_V3D_PARAM_V3D_CORE0_IDENT2,       FAKE_CORE0_IDENT2,   "CORE0_IDENT2" },
		{ DRM_V3D_PARAM_SUPPORTS_TFU,           0u,                  "SUPPORTS_TFU=0" },
		{ DRM_V3D_PARAM_SUPPORTS_CSD,           0u,                  "SUPPORTS_CSD=0" },
		{ DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH,   1u,                  "SUPPORTS_CACHE_FLUSH=1" },
		{ DRM_V3D_PARAM_SUPPORTS_PERFMON,       0u,                  "SUPPORTS_PERFMON=0" },
		{ DRM_V3D_PARAM_SUPPORTS_MULTISYNC_EXT, 0u,                  "SUPPORTS_MULTISYNC_EXT=0" },
		{ DRM_V3D_PARAM_SUPPORTS_CPU_QUEUE,     0u,                  "SUPPORTS_CPU_QUEUE=0" },
	};

	for (size_t i = 0u; i < sizeof(expected_ok) / sizeof(expected_ok[0]); i++) {
		memset(&p, 0, sizeof(p));
		p.param = expected_ok[i].param;
		int rc = dtv_v3d_hw_get_param(&hw, &p);
		check(rc == DTV_V3D_OK && p.value == expected_ok[i].expected,
		    "GET_PARAM %s -> 0x%llx", expected_ok[i].name,
		    (unsigned long long)p.value);
	}

	const uint32_t unsupported[] = {
		DRM_V3D_PARAM_MAX_PERF_COUNTERS,
		DRM_V3D_PARAM_SUPPORTS_SUPER_PAGES,
		DRM_V3D_PARAM_GLOBAL_RESET_COUNTER,
		DRM_V3D_PARAM_CONTEXT_RESET_COUNTER,
		DRM_V3D_PARAM_SUPPORTS_TFU_CCOL,
		999u,
	};
	for (size_t i = 0u; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
		memset(&p, 0, sizeof(p));
		p.param = unsupported[i];
		check(dtv_v3d_hw_get_param(&hw, &p) == DTV_V3D_ERR_UNSUPPORTED,
		    "GET_PARAM unsupported param %u returns UNSUPPORTED", unsupported[i]);
	}

	memset(&p, 0, sizeof(p));
	p.param = DRM_V3D_PARAM_V3D_CORE0_IDENT0;
	p.pad = 1u;
	check(dtv_v3d_hw_get_param(&hw, &p) == DTV_V3D_ERR_INVAL,
	    "GET_PARAM non-zero pad returns INVAL");

	dtv_v3d_hw_stop(&hw);
}

/* --------------------------------------------------------------------------
 * Scenario 7: Q57 logging once after the first job with fake GIC pending bits
 * -------------------------------------------------------------------------- */
static void
test_q57(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;

	fake_gpu_init(&fg);
	check(dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases) == DTV_V3D_OK,
	    "Q57 test: start succeeds");
	check(count_substr(fg.log_buf, "dtv gpu: Q57") == 0,
	    "Q57 test: not logged before first job");

	/* Run first job (render-only). When FRDONE asserts, fake GIC raises INTID 281. */
	memset(&sub, 0, sizeof(sub));
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201100u;
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_OK, "Q57 test: first job succeeds");

	check(count_substr(fg.log_buf, "dtv gpu: Q57") == 1,
	    "Q57 test: logged once after first job");
	check(strstr(fg.log_buf, "dtv gpu: Q57 core_sts=0x00000001 hub_sts=0x00000000 "
	    "gicd_ispendr 280=0 281=1 282=0 283=0 284=0") != NULL,
	    "Q57 test: captured pre-clear core_sts=0x1 and GIC INTID 281 pending bit=1");
	check((fg.gicd_ispendr[281u / 32u] & (1u << (281u % 32u))) == 0u,
	    "Q57 test: GIC INTID 281 dropped after CTL_INT_CLR cleared FRDONE");

	/* Run second job: Q57 must NOT be logged again. */
	check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_OK, "Q57 test: second job succeeds");
	check(count_substr(fg.log_buf, "dtv gpu: Q57") == 1,
	    "Q57 test: still logged only once after second job");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "Q57 test: stop frees all allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 8: TFU raster-to-raster copy (order, encodings, wrap, timeout, bad args)
 * -------------------------------------------------------------------------- */
static void
test_tfu(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	int rc;

	fake_gpu_init(&fg);
	rc = dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "TFU test: start succeeds");

	/* 8a: Happy path 1920x1080 copy, stride 7680, 0x00100000 -> 0x00900000. */
	fg.event_count = 0u;
	rc = dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u);
	check(rc == DTV_V3D_OK, "TFU 1920x1080 copy returns OK");
	check(fg.tfu_iia == 0x00100000u, "TFU IIA == 0x00100000");
	check(fg.tfu_iis == 1920u, "TFU IIS == 1920");
	check(fg.tfu_ica == 0u, "TFU ICA == 0");
	check(fg.tfu_iua == 0u, "TFU IUA == 0");
	check(fg.tfu_ioa == 0x00900000u, "TFU IOA == 0x00900000");
	check(fg.tfu_ioc == 0x07800000u, "TFU IOC == 0x07800000");
	check(fg.tfu_ios == 0x04380780u, "TFU IOS == 0x04380780");
	check(fg.tfu_coef[0] == 0u && fg.tfu_coef[1] == 0u &&
	    fg.tfu_coef[2] == 0u && fg.tfu_coef[3] == 0u,
	    "TFU COEF0..3 == 0");
	check(fg.tfu_icfg == 0x001d0001u, "TFU ICFG == 0x001d0001");
	check((fg.hub_int_sts & DTV_V3D_HUB_IRQ_TFUC) == 0u, "TFU TFUC cleared after copy");
	check(((fg.tfu_cs & DTV_V3D_TFU_CS_CVTCT_MASK) >> DTV_V3D_TFU_CS_CVTCT_SHIFT) == 1u,
	    "TFU CVTCT advanced to 1");

	/* Verify exact Linux write order: IIA, IIS, ICA, IUA, IOA, IOC, IOS, COEF0..3, ICFG, INT_CLR. */
	const struct {
		uint32_t reg;
		uint32_t val;
	} expected_seq[] = {
		{ DTV_V3D_TFU_IIA,     0x00100000u },
		{ DTV_V3D_TFU_IIS,     1920u },
		{ DTV_V3D_TFU_ICA,     0u },
		{ DTV_V3D_TFU_IUA,     0u },
		{ DTV_V3D_TFU_IOA,     0x00900000u },
		{ DTV_V3D_TFU_IOC,     0x07800000u },
		{ DTV_V3D_TFU_IOS,     0x04380780u },
		{ DTV_V3D_TFU_COEF0,   0u },
		{ DTV_V3D_TFU_COEF1,   0u },
		{ DTV_V3D_TFU_COEF2,   0u },
		{ DTV_V3D_TFU_COEF3,   0u },
		{ DTV_V3D_TFU_ICFG,    0x001d0001u },
		{ DTV_V3D_HUB_INT_CLR, DTV_V3D_HUB_IRQ_TFUC },
	};
	bool order_ok = (fg.event_count == sizeof(expected_seq) / sizeof(expected_seq[0]));
	for (uint32_t i = 0u; order_ok && i < fg.event_count; i++) {
		if (fg.events[i].kind != EVT_HUB_WR ||
		    fg.events[i].reg_or_tag != expected_seq[i].reg ||
		    fg.events[i].val != expected_seq[i].val) {
			order_ok = false;
		}
	}
	check(order_ok, "TFU registers written in Linux's exact order with expected values");

	/* 8b: CVTCT modulo-256 wraparound (255 -> 0). */
	fg.tfu_cs = (fg.tfu_cs & ~DTV_V3D_TFU_CS_CVTCT_MASK) | (0xffu << DTV_V3D_TFU_CS_CVTCT_SHIFT);
	rc = dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u);
	check(rc == DTV_V3D_OK &&
	    ((fg.tfu_cs & DTV_V3D_TFU_CS_CVTCT_MASK) >> DTV_V3D_TFU_CS_CVTCT_SHIFT) == 0u,
	    "TFU CVTCT wraps modulo 256 (255 -> 0)");

	/* 8c: Timeout path returns TIMEOUT, pulses TFURST, and waits for it to clear. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.tfu_hang = true;
	fg.tfu_rst_count = 0u;
	uint64_t t_before = fg.now_us;
	rc = dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u);
	uint64_t elapsed = fg.now_us - t_before;
	check(rc == DTV_V3D_ERR_TIMEOUT, "TFU hang returns TIMEOUT");
	check(elapsed >= 100000ULL, "TFU hang waited at least 100 ms");
	check(fg.tfu_rst_count == 1u, "TFU timeout pulsed TFURST");
	check((fg.tfu_cs & DTV_V3D_TFU_CS_TFURST) == 0u, "TFU timeout waited for TFURST to clear");
	check(strstr(fg.log_buf, "tfu timeout") != NULL, "TFU timeout logged");
	fg.tfu_hang = false;

	/* 8d: Bad arguments refused without any register access. */
	fg.event_count = 0u;
	uint32_t accesses_before = fg.v3d_access_count;

	check(dtv_v3d_hw_tfu_copy(NULL, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU NULL hw -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU src_gpu == 0 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU dst_gpu == 0 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 0u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU width == 0 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 0u) ==
	    DTV_V3D_ERR_INVAL, "TFU height == 0 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 65600u, 0x00900000u, 65600u, 16385u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU width > 16384 (14-bit IOS field) -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 16385u) ==
	    DTV_V3D_ERR_INVAL, "TFU height > 16384 (14-bit IOS field) -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7676u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU src_stride < width*4 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7676u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU dst_stride < width*4 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7682u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU src_stride not multiple of 4 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7682u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU dst_stride not multiple of 4 -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100020u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU src_gpu not 64-byte aligned -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900004u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU dst_gpu not 64-byte aligned -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 65536u * 4u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU src_stride > 65535 pixels -> INVAL");
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 65536u * 4u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU dst_stride > 65535 pixels -> INVAL");

	hw.ver = 42u;
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_UNSUPPORTED, "TFU on V3D < 7.1 -> UNSUPPORTED");
	hw.ver = 71u;

	hw.started = false;
	check(dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL, "TFU when not started -> INVAL");
	hw.started = true;

	check(fg.event_count == 0u && fg.v3d_access_count == accesses_before,
	    "TFU bad arguments touched zero GPU registers");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "TFU test: stop frees all allocations");
}

/* --------------------------------------------------------------------------
 * Scenario 9: Interrupt-driven waits vs polling equivalence
 * -------------------------------------------------------------------------- */
static void
test_irq_mode(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;
	int rc;

	/* 9a: Start in IRQ mode masks every core and hub interrupt source. */
	fake_gpu_init(&fg);
	fg.core_int_msk = 0u; /* pre-clear masks to verify start explicitly sets them */
	fg.hub_int_msk = 0u;
	fg.hw = &hw;
	rc = dtv_v3d_hw_start(&hw, &g_fake_irq_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "IRQ test: start succeeds");
	check(hw.irq_mode, "IRQ test: irq_mode is true when wait_* ops are present");
	check((fg.core_int_msk & DTV_V3D_CORE_IRQS_V71) == DTV_V3D_CORE_IRQS_V71 &&
	    fg.core_int_msk == ~0u,
	    "IRQ test: start masks every core interrupt source");
	check((fg.hub_int_msk & DTV_V3D_HUB_IRQS_V71) == DTV_V3D_HUB_IRQS_V71 &&
	    fg.hub_int_msk == ~0u,
	    "IRQ test: start masks every hub interrupt source");

	/* 9b: dtv_v3d_hw_irq() masks only pending unmasked bits and leaves status. */
	fg.core_int_sts = DTV_V3D_CORE_IRQ_FRDONE | DTV_V3D_CORE_IRQ_FLDONE;
	fg.core_int_msk = ~(DTV_V3D_CORE_IRQ_FRDONE | DTV_V3D_CORE_IRQ_OUTOMEM);
	fg.hub_int_sts = DTV_V3D_HUB_IRQ_TFUC | DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.hub_int_msk = ~DTV_V3D_HUB_IRQ_TFUC;
	fake_update_gic(&fg);
	uint32_t handled = dtv_v3d_hw_irq(&hw);
	check(handled == (DTV_V3D_CORE_IRQ_FRDONE | DTV_V3D_HUB_IRQ_TFUC),
	    "dtv_v3d_hw_irq returns pending unmasked bits");
	check(fg.core_int_msk == ~DTV_V3D_CORE_IRQ_OUTOMEM,
	    "dtv_v3d_hw_irq masks only pending unmasked core bit (FRDONE), leaving OUTOMEM unmasked");
	check(fg.core_int_sts == (DTV_V3D_CORE_IRQ_FRDONE | DTV_V3D_CORE_IRQ_FLDONE),
	    "dtv_v3d_hw_irq leaves core INT_STS untouched for the waiter");
	check(fg.hub_int_msk == ~0u,
	    "dtv_v3d_hw_irq masks pending unmasked hub bit (TFUC)");
	check(fg.hub_int_sts == (DTV_V3D_HUB_IRQ_TFUC | DTV_V3D_HUB_IRQ_MMU_PTI),
	    "dtv_v3d_hw_irq leaves hub INT_STS untouched for the waiter");
	check(((fg.gicd_ispendr[281u / 32u] >> (281u % 32u)) & 1u) == 0u &&
	    ((fg.gicd_ispendr[282u / 32u] >> (282u % 32u)) & 1u) == 0u,
	    "dtv_v3d_hw_irq drops both level-sensitive GIC lines");
	check(hw.irq_count == 1u, "dtv_v3d_hw_irq increments irq_count");
	check(dtv_v3d_hw_irq(&hw) == 0u && hw.irq_count == 1u,
	    "dtv_v3d_hw_irq returns 0 and does not count when nothing pending is unmasked");

	/* Restore clean interrupt state before job runs. */
	fg.core_int_sts = 0u;
	fg.core_int_msk = ~0u;
	fg.hub_int_sts = 0u;
	fg.hub_int_msk = ~0u;
	fake_update_gic(&fg);
	hw.irq_count = 0u;

	/* 9c: Render-only job unmasks exactly FRDONE before blocking. */
	fg.wait_prepare_count = 0u;
	fg.wait_block_count = 0u;
	fg.wait_cancel_count = 0u;
	fg.wait_block_recorded = 0u;
	fg.render_delay_polls = 3u;
	memset(&sub, 0, sizeof(sub));
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "IRQ render-only job succeeds");
	check(fg.wait_block_count == 1u && fg.wait_cancel_count == 0u,
	    "IRQ render: blocked once, cancelled 0 times");
	check(fg.wait_block_recorded == 1u &&
	    fg.wait_block_core_unmasked[0] == DTV_V3D_CORE_IRQ_FRDONE &&
	    fg.wait_block_hub_unmasked[0] == 0u,
	    "IRQ render: unmasked exactly core FRDONE before blocking");
	check(fg.core_int_msk == ~0u && fg.hub_int_msk == ~0u,
	    "IRQ render: all interrupt sources masked again after completion");
	check(hw.irq_count == 1u && hw.wait_woken == 1u && hw.wait_timeout == 0u,
	    "IRQ render: counters record 1 irq, 1 woken, 0 timeout");

	/* 9d: Bin with 1 OUTOMEM + render unmasks FLDONE|OUTOMEM for bin, FRDONE for render. */
	fg.wait_prepare_count = 0u;
	fg.wait_block_count = 0u;
	fg.wait_cancel_count = 0u;
	fg.wait_block_recorded = 0u;
	fg.overflow_supply_count = 0u;
	fg.bin_oom_remaining = 1u;
	fg.bin_oom_delay_polls = 2u;
	fg.bin_delay_polls = 2u;
	fg.render_delay_polls = 3u;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00202000u;
	sub.bcl_end   = 0x00202100u;
	sub.rcl_start = 0x00203000u;
	sub.rcl_end   = 0x00203100u;
	sub.qma       = 0x00300000u;
	sub.qms       = 0x00040000u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "IRQ bin(1 OOM)+render job succeeds");
	check(fg.overflow_supply_count == 1u, "IRQ bin(1 OOM): supplied 1 overflow BO");
	check(fg.wait_block_count == 3u && fg.wait_block_recorded == 3u,
	    "IRQ bin(1 OOM)+render: 3 waits (OOM, FLDONE, FRDONE)");
	check(fg.wait_block_core_unmasked[0] == (DTV_V3D_CORE_IRQ_FLDONE | DTV_V3D_CORE_IRQ_OUTOMEM) &&
	    fg.wait_block_hub_unmasked[0] == 0u &&
	    fg.wait_block_core_unmasked[1] == (DTV_V3D_CORE_IRQ_FLDONE | DTV_V3D_CORE_IRQ_OUTOMEM) &&
	    fg.wait_block_hub_unmasked[1] == 0u,
	    "IRQ bin: unmasked exactly FLDONE|OUTOMEM before both bin waits");
	check(fg.wait_block_core_unmasked[2] == DTV_V3D_CORE_IRQ_FRDONE &&
	    fg.wait_block_hub_unmasked[2] == 0u,
	    "IRQ bin+render: unmasked exactly FRDONE before render wait");
	check(hw.irq_count == 4u && hw.wait_woken == 4u && hw.wait_timeout == 0u,
	    "IRQ bin(1 OOM)+render: counters advanced to 4 irqs, 4 woken, 0 timeout");

	/* 9e: TFU copy unmasks exactly hub TFUC before blocking. */
	fg.wait_prepare_count = 0u;
	fg.wait_block_count = 0u;
	fg.wait_cancel_count = 0u;
	fg.wait_block_recorded = 0u;
	fg.tfu_delay_polls = 2u;
	rc = dtv_v3d_hw_tfu_copy(&hw, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u);
	check(rc == DTV_V3D_OK, "IRQ TFU copy succeeds");
	check(fg.wait_block_count == 1u && fg.wait_block_recorded == 1u,
	    "IRQ TFU: blocked once");
	check(fg.wait_block_core_unmasked[0] == 0u &&
	    fg.wait_block_hub_unmasked[0] == DTV_V3D_HUB_IRQ_TFUC,
	    "IRQ TFU: unmasked exactly hub TFUC before blocking");
	check(fg.core_int_msk == ~0u && fg.hub_int_msk == ~0u,
	    "IRQ TFU: all interrupt sources masked again after completion");
	check(hw.irq_count == 5u && hw.wait_woken == 5u && hw.wait_timeout == 0u,
	    "IRQ TFU: counters advanced to 5 irqs, 5 woken, 0 timeout");

	/* 9f: Wait whose bit arrives before wait_block is cancelled rather than blocked. */
	fg.wait_prepare_count = 0u;
	fg.wait_block_count = 0u;
	fg.wait_cancel_count = 0u;
	fg.render_delay_polls = 1u; /* initial read sees 0, re-read inside wait helper sees FRDONE */
	memset(&sub, 0, sizeof(sub));
	sub.rcl_start = 0x00204000u;
	sub.rcl_end   = 0x00204100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK, "IRQ already-set render succeeds");
	check(fg.wait_prepare_count == 1u && fg.wait_cancel_count == 1u && fg.wait_block_count == 0u,
	    "IRQ already-set: wait was prepared and cancelled rather than blocked");
	check(fg.core_int_msk == ~0u && fg.hub_int_msk == ~0u,
	    "IRQ already-set: interrupt sources masked again after cancel");
	check(hw.irq_count == 5u && hw.wait_woken == 5u && hw.wait_timeout == 0u,
	    "IRQ already-set: cancelled wait did not increment irq/woken/timeout");

	/* 9g: Safety timeout counter increments on a hanging render. */
	fg.render_hang = true;
	uint64_t t_before = fg.now_us;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	uint64_t elapsed = fg.now_us - t_before;
	check(rc == DTV_V3D_ERR_TIMEOUT, "IRQ render hang returns TIMEOUT");
	check(elapsed >= (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "IRQ render hang waited full submit deadline");
	check(hw.wait_timeout > 0u && hw.wait_woken == 5u && hw.irq_count == 5u,
	    "IRQ render hang counted safety timeouts without spurious wakeups");
	check(fg.core_int_msk == ~0u && fg.hub_int_msk == ~0u,
	    "IRQ render hang: all interrupt sources masked after timeout");
	check(fg.wait_protocol_errors == 0u, "IRQ test: zero wait prepare/block/cancel protocol errors");
	fg.render_hang = false;
	fg.render_running = false;

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "IRQ test: stop frees all allocations");

	/* 9h: Polling mode writes the exact same register sequence as before. */
	struct fake_gpu fg_poll_a;
	struct dtv_v3d_hw hw_poll_a;
	fake_gpu_init(&fg_poll_a);
	check(dtv_v3d_hw_start(&hw_poll_a, &g_fake_ops, &fg_poll_a, &g_fake_bases) == DTV_V3D_OK,
	    "polling equivalence: NULL-ops start succeeds");
	check(!hw_poll_a.irq_mode, "polling equivalence: NULL wait ops leaves irq_mode false");

	/* Also start with IRQ ops and fall back to polling via dtv_v3d_hw_set_irq_mode(false). */
	struct fake_gpu fg_poll_b;
	struct dtv_v3d_hw hw_poll_b;
	fake_gpu_init(&fg_poll_b);
	fg_poll_b.hw = &hw_poll_b;
	check(dtv_v3d_hw_start(&hw_poll_b, &g_fake_irq_ops, &fg_poll_b, &g_fake_bases) == DTV_V3D_OK,
	    "polling equivalence: IRQ-ops start succeeds");
	dtv_v3d_hw_set_irq_mode(&hw_poll_b, false);
	check(!hw_poll_b.irq_mode &&
	    fg_poll_b.core_int_msk == ~DTV_V3D_CORE_IRQS_V71 &&
	    fg_poll_b.hub_int_msk == ~DTV_V3D_HUB_IRQS_V71,
	    "polling equivalence: fallback to polling restores V71 unmask state");

	/* Record bin(1 OOM)+render(FLUSH_CACHE) + TFU in both polling setups. */
	fg_poll_a.event_count = 0u;
	fg_poll_b.event_count = 0u;
	fg_poll_a.bin_oom_remaining = 1u;
	fg_poll_b.bin_oom_remaining = 1u;
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00200000u;
	sub.bcl_end   = 0x00200100u;
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201200u;
	sub.qma       = 0x00300000u;
	sub.qms       = 0x00040000u;
	sub.qts       = 0x00340000u;
	sub.flags     = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;

	check(dtv_v3d_hw_submit_cl(&hw_poll_a, &sub) == DTV_V3D_OK &&
	    dtv_v3d_hw_tfu_copy(&hw_poll_a, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) == DTV_V3D_OK,
	    "polling equivalence: NULL-ops bin+render+TFU succeeds");
	check(dtv_v3d_hw_submit_cl(&hw_poll_b, &sub) == DTV_V3D_OK &&
	    dtv_v3d_hw_tfu_copy(&hw_poll_b, 0x00100000u, 7680u, 0x00900000u, 7680u, 1920u, 1080u) == DTV_V3D_OK,
	    "polling equivalence: fallback-to-polling bin+render+TFU succeeds");
	check(fg_poll_b.wait_prepare_count == 0u && fg_poll_b.wait_block_count == 0u,
	    "polling equivalence: fallback polling never calls wait_* callbacks");

	/* Compare against the exact expected pre-IRQ polling register write sequence. */
	const struct fake_event expected_poll_seq[] = {
		{ EVT_CORE_WR, DTV_V3D_PTB_BPOS,        0u },
		{ EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL,   DTV_V3D_L2TCACTL_FLS | DTV_V3D_L2TCACTL_FLM_FLUSH },
		{ EVT_CORE_WR, DTV_V3D_CORE_SLCACTL,    DTV_V3D_CORE_SLCACTL_ALL },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT0QMA,      0x00300000u },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT0QMS,      0x00040000u },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT0QTS,      DTV_V3D_CLE_CT0QTS_EN | 0x00340000u },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT0QBA,      0x00200000u },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT0QEA,      0x00200100u },
		{ EVT_CORE_WR, DTV_V3D_CORE_INT_CLR,    DTV_V3D_CORE_IRQ_OUTOMEM },
		{ EVT_CORE_WR, DTV_V3D_PTB_BPOA,        hw_poll_a.overflow[0].gpu_offset },
		{ EVT_CORE_WR, DTV_V3D_PTB_BPOS,        DTV_V3D_OVERFLOW_BYTES },
		{ EVT_CORE_WR, DTV_V3D_CORE_INT_CLR,    DTV_V3D_CORE_IRQ_FLDONE },
		{ EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL,   DTV_V3D_L2TCACTL_FLS | DTV_V3D_L2TCACTL_FLM_FLUSH },
		{ EVT_CORE_WR, DTV_V3D_CORE_SLCACTL,    DTV_V3D_CORE_SLCACTL_ALL },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT1QBA,      0x00201000u },
		{ EVT_CORE_WR, DTV_V3D_CLE_CT1QEA,      0x00201200u },
		{ EVT_CORE_WR, DTV_V3D_CORE_INT_CLR,    DTV_V3D_CORE_IRQ_FRDONE },
		{ EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL,   DTV_V3D_L2TCACTL_TMUWCF },
		{ EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL,   DTV_V3D_L2TCACTL_FLS | DTV_V3D_L2TCACTL_FLM_CLEAN },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IIA,         0x00100000u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IIS,         1920u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_ICA,         0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IUA,         0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IOA,         0x00900000u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IOC,         0x07800000u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_IOS,         0x04380780u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_COEF0,       0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_COEF1,       0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_COEF2,       0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_COEF3,       0u },
		{ EVT_HUB_WR,  DTV_V3D_TFU_ICFG,        0x001d0001u },
		{ EVT_HUB_WR,  DTV_V3D_HUB_INT_CLR,     DTV_V3D_HUB_IRQ_TFUC },
	};
	const uint32_t expected_poll_len =
	    (uint32_t)(sizeof(expected_poll_seq) / sizeof(expected_poll_seq[0]));
	bool seq_a_ok = (fg_poll_a.event_count == expected_poll_len);
	for (uint32_t i = 0u; seq_a_ok && i < expected_poll_len; i++) {
		if (fg_poll_a.events[i].kind != expected_poll_seq[i].kind ||
		    fg_poll_a.events[i].reg_or_tag != expected_poll_seq[i].reg_or_tag ||
		    fg_poll_a.events[i].val != expected_poll_seq[i].val) {
			seq_a_ok = false;
		}
	}
	check(seq_a_ok, "polling equivalence: NULL-ops writes exact pre-IRQ register sequence");

	bool seq_b_ok = (fg_poll_b.event_count == fg_poll_a.event_count);
	for (uint32_t i = 0u; seq_b_ok && i < fg_poll_a.event_count; i++) {
		if (fg_poll_b.events[i].kind != fg_poll_a.events[i].kind ||
		    fg_poll_b.events[i].reg_or_tag != fg_poll_a.events[i].reg_or_tag ||
		    fg_poll_b.events[i].val != fg_poll_a.events[i].val) {
			seq_b_ok = false;
		}
	}
	check(seq_b_ok, "polling equivalence: fallback polling writes identical register sequence");

	dtv_v3d_hw_stop(&hw_poll_a);
	dtv_v3d_hw_stop(&hw_poll_b);
	check(fg_poll_a.live_allocs == 0u && fg_poll_b.live_allocs == 0u,
	    "polling equivalence: stop frees all allocations");
}

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
/* --------------------------------------------------------------------------
 * Scenario 11 (macOS variant): a job that meets an MMU violation is waited for,
 * and one the GPU does not finish is followed by a reset of the GPU.
 * -------------------------------------------------------------------------- */
static void
test_fault_wait_and_reset(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;
	uint64_t t0;
	int rc;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "fault/reset (%s): start succeeds", mode);

	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00205000u;
	sub.bcl_end   = 0x00205100u;
	sub.rcl_start = 0x00206000u;
	sub.rcl_end   = 0x00206100u;

	/* A clean job: no violation recorded, no reset asked. */
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.job_vios == 0u && !hw.reset_wanted,
	    "fault/reset (%s): a clean job records no violation and asks no reset", mode);

	/* A render that faults once and still finishes: waited for, ERR_IO, no reset. */
	uint32_t rfc0 = fg.rfc;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.fault_continues = true;
	fg.render_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.fault_vio_id = 0x21u;             /* L2T, as m27-desk-5 */
	fg.fault_vio_addr_raw = 0x0066359au; /* << (40-32) */
	t0 = fg.now_us;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_IO, "fault/reset (%s): a render that faulted and finished answers IO",
	    mode);
	check(fg.rfc == rfc0 + 1u && !fg.render_running,
	    "fault/reset (%s): ... after the render finished, not at the fault", mode);
	check(!hw.reset_wanted, "fault/reset (%s): ... and asks no reset", mode);
	check(hw.job_vios == 1u && hw.job_vio_id == 0x21u &&
	    hw.job_vio_addr == ((uint64_t)0x0066359au << 8),
	    "fault/reset (%s): ... the violation is kept for the caller (1, L2T, 0x%llx)", mode,
	    (unsigned long long)hw.job_vio_addr);
	check(fg.now_us - t0 < (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "fault/reset (%s): ... without waiting for the timeout", mode);
	check(strstr(fg.log_buf, "mmu violation") != NULL && strstr(fg.log_buf, "L2T") != NULL,
	    "fault/reset (%s): ... and the violation is logged", mode);
	sub.pad = 1u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	sub.pad = 0u;
	check(rc == DTV_V3D_ERR_INVAL && hw.job_vios == 0u && hw.job_vio_addr == 0u,
	    "fault/reset (%s): ... and a job refused next is not told of it", mode);

	/* A bin that faults once and still finishes: the render runs too. */
	uint32_t bfc0 = fg.bfc;
	rfc0 = fg.rfc;
	fg.bin_mmu_fault = true;
	fg.fault_vio_id = 0x32u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_IO && fg.bfc == bfc0 + 1u && fg.rfc == rfc0 + 1u && !hw.reset_wanted,
	    "fault/reset (%s): a bin that faulted and finished: bin and render done, IO, no reset",
	    mode);
	fg.fault_continues = false;

	/* A render that faults and never finishes: the grace, not the whole timeout, then
	 * a reset asked. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.render_mmu_fault = true;
	fg.fault_vio_id = 0x21u;
	sub.bcl_end = sub.bcl_start;
	t0 = fg.now_us;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	uint64_t waited = fg.now_us - t0;
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted,
	    "fault/reset (%s): a render that faulted and never finished: TIMEOUT, reset asked", mode);
	check(waited >= 500000ULL && waited < (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "fault/reset (%s): ... after the 500 ms grace, not the 2 s timeout (%llu us)", mode,
	    (unsigned long long)waited);
	check(strstr(fg.log_buf, "render timeout after an mmu violation") != NULL,
	    "fault/reset (%s): ... and the timeout says it came after a violation", mode);
	fg.render_mmu_fault = false;

	/* The reset: SMS reset command, then the L2T bounds, the MMU and the masks again. */
	fg.event_count = 0u;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.mmu_pt_pa_base = 0u;
	fg.mmu_ctl = 0u;
	fg.mmu_illegal_addr = 0u;
	fg.mmuc_ctl = 0u;
	fg.l2tflsta = 0xdeadu;
	fg.l2tflend = 0u;
	fg.core_int_msk = 0u;
	fg.hub_int_msk = 0u;
	uint32_t flushes0 = fg.mmuc_flush_count;
	rc = dtv_v3d_hw_reset(&hw);
	check(rc == DTV_V3D_OK && !hw.reset_wanted && hw.reset_count == 1u,
	    "fault/reset (%s): the reset succeeds, clears the request and counts 1", mode);
	int e_sms = find_event(&fg, 0u, EVT_SMS_WR, DTV_V3D_SMS_REE_CS);
	int e_pt = find_event(&fg, 0u, EVT_HUB_WR, DTV_V3D_MMU_PT_PA_BASE);
	check(e_sms >= 0 && fg.events[e_sms].val == DTV_V3D_SMS_STATE_RESET_CMD &&
	    e_pt > e_sms, "fault/reset (%s): SMS reset command first, then the MMU", mode);
	check(fg.mmu_pt_pa_base == (uint32_t)(hw.pt.phys >> DTV_V3D_PAGE_SHIFT),
	    "fault/reset (%s): the page table base is the one of start", mode);
	check((fg.mmu_ctl & (DTV_V3D_MMU_CTL_EN | DTV_V3D_MMU_CTL_PTI_EN | DTV_V3D_MMU_CTL_PTI_INT |
	    DTV_V3D_MMU_CTL_WRV_INT | DTV_V3D_MMU_CTL_CAP_INT)) ==
	    (DTV_V3D_MMU_CTL_EN | DTV_V3D_MMU_CTL_PTI_EN | DTV_V3D_MMU_CTL_PTI_INT |
	    DTV_V3D_MMU_CTL_WRV_INT | DTV_V3D_MMU_CTL_CAP_INT),
	    "fault/reset (%s): the MMU is enabled with its fault interrupts", mode);
	check(fg.mmu_illegal_addr ==
	    ((uint32_t)(hw.scratch.phys >> DTV_V3D_PAGE_SHIFT) | DTV_V3D_MMU_ILLEGAL_EN),
	    "fault/reset (%s): illegal accesses go to the scratch page again", mode);
	check((fg.mmuc_ctl & DTV_V3D_MMUC_ENABLE) != 0u && fg.mmuc_flush_count > flushes0,
	    "fault/reset (%s): the MMU cache is enabled and flushed", mode);
	check(fg.l2tflsta == 0u && fg.l2tflend == ~0u,
	    "fault/reset (%s): the L2T flush bounds cover everything again", mode);
	if (ops->wait_prepare != NULL) {
		check(fg.core_int_msk == ~0u && fg.hub_int_msk == ~0u,
		    "fault/reset (%s): every interrupt masked (the waits unmask theirs)", mode);
	} else {
		check(fg.core_int_msk == ~DTV_V3D_CORE_IRQS_V71 &&
		    fg.hub_int_msk == ~DTV_V3D_HUB_IRQS_V71,
		    "fault/reset (%s): the driver's interrupts unmasked, as start leaves them", mode);
	}
	check(strstr(fg.log_buf, "dtv gpu: reset #1 after a job the GPU did not finish") != NULL,
	    "fault/reset (%s): the reset is logged", mode);

	/* And the GPU takes the next job. */
	rfc0 = fg.rfc;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && fg.rfc == rfc0 + 1u && hw.job_vios == 0u,
	    "fault/reset (%s): the next job runs and finds no violation of the last", mode);

	/* An SMS that never leaves its reset: refused by name. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.sms_reset_delay = -1;
	hw.reset_wanted = true;
	rc = dtv_v3d_hw_reset(&hw);
	check(rc == DTV_V3D_ERR_TIMEOUT && strstr(fg.log_buf, "reset #2: sms reset timeout") != NULL,
	    "fault/reset (%s): an SMS stuck in reset: TIMEOUT, logged", mode);
	fg.sms_reset_delay = 2;
	fg.sms_resetting = false;
	fg.sms_ree_cs = DTV_V3D_SMS_STATE_IDLE;

	dtv_v3d_hw_stop(&hw);
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_ERR_INVAL,
	    "fault/reset (%s): no reset of a stopped GPU", mode);
	check(fg.live_allocs == 0u, "fault/reset (%s): stop frees all allocations", mode);
}

/* --------------------------------------------------------------------------
 * Scenario 12 (macOS variant): compute dispatches (CSD), off unless
 * dtv_v3d_hw_set_csd() turns them on; Linux's register order and cache
 * maintenance; the IP revision's batch count; the fault wait and the reset.
 * -------------------------------------------------------------------------- */

/* The board's HUB_IDENT3 (m27-desk, logs/uart_20261218-122916.log: "hub=…/00020a10"):
 * IPREV 10, IPIDX 0x10. */
#define FAKE_HUB_IDENT3_PI5  0x00020a10u

static void
csd_args(struct drm_v3d_submit_csd *a)
{
	memset(a, 0, sizeof(*a));
	a->cfg[0] = 8u << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;  /* 8 workgroups in x */
	a->cfg[1] = 1u << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;
	a->cfg[2] = 1u << DTV_V3D_CSD_CFG012_WG_COUNT_SHIFT;
	a->cfg[3] = (4u << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT) | (15u << 12) |
	    (64u << DTV_V3D_CSD_CFG3_WG_SIZE_SHIFT);         /* 4 a supergroup, 16 batches, 64 */
	a->cfg[4] = 32u;                                     /* 8 x 64 / 16 batches, iprev >= 6 */
	a->cfg[5] = 0x00400000u | 0x1u;                      /* shader, threading */
	a->cfg[6] = 0x00410000u;                             /* uniforms */
}

static void
test_csd(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a;
	struct drm_v3d_get_param p;
	uint64_t t0;
	int rc;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	fg.hub_ident3 = FAKE_HUB_IDENT3_PI5;
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "csd (%s): start succeeds", mode);

	/* Off after start: SUPPORTS_CSD 0, every dispatch refused, the CSD untouched. */
	memset(&p, 0, sizeof(p));
	p.param = DRM_V3D_PARAM_SUPPORTS_CSD;
	check(dtv_v3d_hw_get_param(&hw, &p) == DTV_V3D_OK && p.value == 0u && !hw.csd_enabled,
	    "csd (%s): off after start, SUPPORTS_CSD answers 0", mode);
	csd_args(&a);
	fg.event_count = 0u;
	check(dtv_v3d_hw_submit_csd(&hw, &a) == DTV_V3D_ERR_UNSUPPORTED &&
	    find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG0) < 0 && fg.csd_jobs == 0u,
	    "csd (%s): off: a dispatch answers UNSUPPORTED and writes no CSD register", mode);
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	dtv_v3d_hw_set_csd(&hw, false);
	check(!hw.csd_enabled && strstr(fg.log_buf, "dtv gpu: csd off") != NULL &&
	    dtv_v3d_hw_get_param(&hw, &p) == DTV_V3D_OK && p.value == 0u,
	    "csd (%s): turned off (no dtvgpu_csd): logged, SUPPORTS_CSD still 0", mode);

	/* On, on the board's revision: IPREV 10, cfg[4] is the batch count. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	dtv_v3d_hw_set_csd(&hw, true);
	check(hw.csd_enabled && hw.csd_iprev == 10u &&
	    dtv_v3d_hw_get_param(&hw, &p) == DTV_V3D_OK && p.value == 1u,
	    "csd (%s): on (dtvgpu_csd=1): SUPPORTS_CSD answers 1, iprev 10", mode);
	check(strstr(fg.log_buf, "dtv gpu: csd on (dtvgpu_csd=1)") != NULL &&
	    strstr(fg.log_buf, "iprev 10 (hub ident3 0x00020a10)") != NULL &&
	    strstr(fg.log_buf, "counts the batches (revision 6 and later)") != NULL,
	    "csd (%s): ... logged with the revision and its batch convention", mode);
	check(dtv_v3d_hw_csd_batches(&hw, 32u) == 32u,
	    "csd (%s): revision 10: cfg[4] 32 is 32 batches", mode);
	fg.hub_ident3 = FAKE_HUB_IDENT3; /* IPREV 2, as a 7.1 before revision 6 */
	dtv_v3d_hw_set_csd(&hw, true);
	check(hw.csd_iprev == 2u && dtv_v3d_hw_csd_batches(&hw, 31u) == 32u &&
	    strstr(fg.log_buf, "the batches minus 1 (before revision 6)") != NULL,
	    "csd (%s): revision 2: cfg[4] 31 is 32 batches, logged so", mode);
	fg.hub_ident3 = FAKE_HUB_IDENT3_PI5;
	dtv_v3d_hw_set_csd(&hw, true);

	/* A clean dispatch, in Linux's order. */
	fg.event_count = 0u;
	uint32_t flush0 = fg.l2t_flush_count, slca0 = fg.slca_inval_count;
	uint32_t wcf0 = fg.tmuwcf_count, clean0 = fg.l2t_clean_count;
	csd_args(&a);
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.csd_jobs == 1u && !fg.csd_running,
	    "csd (%s): a dispatch runs to its end and answers OK", mode);
	check(fg.csd_cfg[0] == a.cfg[0] && fg.csd_cfg[1] == a.cfg[1] && fg.csd_cfg[2] == a.cfg[2] &&
	    fg.csd_cfg[3] == a.cfg[3] && fg.csd_cfg[4] == a.cfg[4] && fg.csd_cfg[5] == a.cfg[5] &&
	    fg.csd_cfg[6] == a.cfg[6] && fg.csd_cfg[7] == 0u,
	    "csd (%s): ... QUEUED_CFG0..6 hold cfg[0..6], CFG7 is 0", mode);
	int e_l2t = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL);
	int e_slc = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CORE_SLCACTL);
	int e_clr = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CORE_INT_CLR);
	int e_c1 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG1);
	int e_c2 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG2);
	int e_c3 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG3);
	int e_c4 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG4);
	int e_c5 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG5);
	int e_c6 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG6);
	int e_c7 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG7);
	int e_c0 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG0);
	int e_done = e_c0 >= 0 ? find_event(&fg, (uint32_t)e_c0, EVT_CORE_WR, DTV_V3D_CORE_INT_CLR) : -1;
	int e_wcf = e_c0 >= 0 ? find_event(&fg, (uint32_t)e_c0, EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL) : -1;
	check(e_l2t >= 0 && e_slc > e_l2t && e_clr > e_slc &&
	    fg.events[e_clr].val == DTV_V3D_CORE_IRQ_CSDDONE71 && e_c1 > e_clr && e_c2 > e_c1 &&
	    e_c3 > e_c2 && e_c4 > e_c3 && e_c5 > e_c4 && e_c6 > e_c5 && e_c7 > e_c6 && e_c0 > e_c7,
	    "csd (%s): ... caches invalidated, CSD_DONE cleared, CFG1..6, CFG7, then CFG0 last", mode);
	check(e_done > e_c0 && fg.events[e_done].val == DTV_V3D_CORE_IRQ_CSDDONE71 &&
	    e_wcf > e_done && fg.events[e_wcf].val == DTV_V3D_L2TCACTL_TMUWCF &&
	    (fg.core_int_sts & DTV_V3D_CORE_IRQ_CSDDONE71) == 0u,
	    "csd (%s): ... CSD_DONE ends the wait and is cleared, then the TMU write combiner", mode);
	check(fg.l2t_flush_count == flush0 + 1u && fg.slca_inval_count == slca0 + 1u &&
	    fg.tmuwcf_count == wcf0 + 1u && fg.l2t_clean_count == clean0 + 1u,
	    "csd (%s): ... one invalidation before, one TMUWCF flush and L2T clean after", mode);
	check(hw.job_vios == 0u && !hw.reset_wanted && hw.csd_last_us > 0u,
	    "csd (%s): ... no violation, no reset, its time kept (%llu us)", mode,
	    (unsigned long long)hw.csd_last_us);
	check(((fg.csd_status >> 4) & 0xffu) == 1u && (fg.csd_status & 3u) == 0u,
	    "csd (%s): ... the fake counts 1 completed, none current", mode);
	if (ops->wait_prepare != NULL) {
		check(fg.wait_block_recorded >= 1u &&
		    fg.wait_block_core_unmasked[fg.wait_block_recorded - 1u] ==
		    DTV_V3D_CORE_IRQ_CSDDONE71 && fg.core_int_msk == ~0u,
		    "csd (%s): ... waits with exactly CSD_DONE unmasked, all masked again after", mode);
	}

	/* A CSD_DONE left over does not end the next job's wait. */
	fg.event_count = 0u;
	fg.core_int_sts |= DTV_V3D_CORE_IRQ_CSDDONE71;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.csd_jobs == 2u && !fg.csd_running,
	    "csd (%s): a stale CSD_DONE is cleared first: the job still runs to its end", mode);

	/* No workgroup in a dimension: not started, as Linux. */
	fg.event_count = 0u;
	a.cfg[1] = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.csd_jobs == 2u &&
	    find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG0) < 0 &&
	    find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CORE_L2TCACTL) < 0,
	    "csd (%s): 0 workgroups in y: OK, nothing written, nothing run", mode);
	csd_args(&a);

	/* Refused arguments. */
	a.pad = 1u;
	check(dtv_v3d_hw_submit_csd(&hw, &a) == DTV_V3D_ERR_INVAL, "csd (%s): pad != 0 -> INVAL", mode);
	a.pad = 0u;
	a.flags = DRM_V3D_SUBMIT_EXTENSION;
	check(dtv_v3d_hw_submit_csd(&hw, &a) == DTV_V3D_ERR_INVAL,
	    "csd (%s): the extension flag (none taken) -> INVAL", mode);
	a.flags = 0u;
	a.perfmon_id = 3u;
	check(dtv_v3d_hw_submit_csd(&hw, &a) == DTV_V3D_ERR_UNSUPPORTED,
	    "csd (%s): perfmon_id != 0 -> UNSUPPORTED", mode);
	a.perfmon_id = 0u;
	check(dtv_v3d_hw_submit_csd(&hw, NULL) == DTV_V3D_ERR_INVAL, "csd (%s): NULL -> INVAL", mode);
	check(fg.csd_jobs == 2u, "csd (%s): ... and none of them ran", mode);

	/* A dispatch that faults once (client CSD) and still finishes: waited for, IO. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.fault_continues = true;
	fg.csd_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.fault_vio_id = 0x3au;              /* CSD */
	fg.fault_vio_addr_raw = 0x00123400u;  /* << (40-32) */
	clean0 = fg.l2t_clean_count;
	t0 = fg.now_us;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_ERR_IO && fg.csd_jobs == 3u && !fg.csd_running && !hw.reset_wanted,
	    "csd (%s): a dispatch that faulted and finished: IO, after its end, no reset", mode);
	check(hw.job_vios == 1u && hw.job_vio_id == 0x3au &&
	    hw.job_vio_addr == ((uint64_t)0x00123400u << 8) &&
	    fg.now_us - t0 < (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "csd (%s): ... the violation kept for the caller (1, CSD), no timeout waited", mode);
	check(fg.l2t_clean_count == clean0 + 1u && strstr(fg.log_buf, "client=CSD (0x3a)") != NULL,
	    "csd (%s): ... the caches cleaned all the same, the violation logged as CSD's", mode);
	a.pad = 1u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	a.pad = 0u;
	check(rc == DTV_V3D_ERR_INVAL && hw.job_vios == 0u && hw.job_vio_addr == 0u &&
	    hw.csd_last_us == 0u, "csd (%s): ... and a dispatch refused next is not told of it", mode);
	fg.fault_continues = false;

	/* A dispatch that faults and never finishes: the grace, then a reset asked. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.csd_mmu_fault = true;
	t0 = fg.now_us;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	uint64_t waited = fg.now_us - t0;
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted,
	    "csd (%s): a dispatch that faulted and never finished: TIMEOUT, reset asked", mode);
	check(waited >= 500000ULL && waited < (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "csd (%s): ... after the 500 ms grace, not the 2 s timeout (%llu us)", mode,
	    (unsigned long long)waited);
	check(strstr(fg.log_buf, "dtv gpu: csd timeout after an mmu violation: status=") != NULL &&
	    strstr(fg.log_buf, "cfg4 32, 32 batches") != NULL,
	    "csd (%s): ... logged with the CSD's state", mode);
	fg.csd_mmu_fault = false;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK && !hw.reset_wanted && hw.csd_enabled,
	    "csd (%s): ... the reset succeeds and leaves the CSD on", mode);
	fg.csd_running = false;

	/* A dispatch that hangs: the whole timeout, then a reset asked. */
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.csd_hang = true;
	t0 = fg.now_us;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted &&
	    fg.now_us - t0 >= (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL &&
	    strstr(fg.log_buf, "dtv gpu: csd timeout: status=0x00000032") != NULL,
	    "csd (%s): a hung dispatch: TIMEOUT after 2 s, reset asked, CSD state logged", mode);
	fg.csd_hang = false;
	fg.csd_running = false;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK, "csd (%s): ... the reset succeeds", mode);

	/* A cache clean that does not finish after the job: a reset asked. */
	fg.cache_clean_stuck = true;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted && fg.csd_jobs == 4u,
	    "csd (%s): the job ran but the TMU flush never ends: TIMEOUT, reset asked", mode);
	fg.cache_clean_stuck = false;
	fg.l2tcactl = 0u;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK, "csd (%s): ... the reset succeeds", mode);

	/* And the GPU takes the next dispatch, and a render after it. */
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.csd_jobs == 5u && hw.job_vios == 0u && !hw.reset_wanted,
	    "csd (%s): after the resets the next dispatch runs", mode);
	{
		struct drm_v3d_submit_cl sub;
		uint32_t rfc0 = fg.rfc;
		memset(&sub, 0, sizeof(sub));
		sub.rcl_start = 0x00206000u;
		sub.rcl_end   = 0x00206100u;
		check(dtv_v3d_hw_submit_cl(&hw, &sub) == DTV_V3D_OK && fg.rfc == rfc0 + 1u,
		    "csd (%s): ... and so does a render", mode);
	}

	dtv_v3d_hw_stop(&hw);
	check(dtv_v3d_hw_submit_csd(&hw, &a) == DTV_V3D_ERR_INVAL,
	    "csd (%s): no dispatch on a stopped GPU", mode);
	check(fg.live_allocs == 0u, "csd (%s): stop frees all allocations", mode);
}

/* --------------------------------------------------------------------------
 * Scenario 12b (macOS variant): the fine poll of the cache clean (dtvgpu_quick=1,
 * bit 1, dtv_v3d_hw_set_quick_poll()).  A CSD job whose clean needs 3 polls asks
 * 10 us a poll as ever without it, 1 us with it; the 21st poll waits 10 us again;
 * the second wait of the clean starts its fine polls again; a stuck clean still
 * ends with the same timeout (the same time of the fake's clock, on and off) and
 * the same log line; and the setting survives a reset.
 * -------------------------------------------------------------------------- */

/* Whether the delays [from, to) of the log are all `us` (to capped at the log). */
static bool
delays_are(const struct fake_gpu *fg, uint32_t from, uint32_t to, uint32_t us)
{
	if (fg->delay_count < to) {
		return false;
	}
	for (uint32_t i = from; i < to && i < 64u; i++) {
		if (fg->delay_log[i] != us) {
			return false;
		}
	}
	return true;
}

static void
test_csd_quick_poll(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a;
	uint64_t t_on, t_off;
	int rc;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	fg.hub_ident3 = FAKE_HUB_IDENT3_PI5;
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "quick poll (%s): start succeeds", mode);
	dtv_v3d_hw_set_csd(&hw, true);
	csd_args(&a);
	fg.csd_delay_polls = 0u; /* the dispatch ends at its first read: only the clean delays */

	/* Without the setting: a clean of 3 polls asks 10 us each, as ever. */
	fg.tmuwcf_delay = 3u;
	fg.l2t_clean_delay = 3u;
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 6u && delays_are(&fg, 0u, 6u, 10u),
	    "quick poll (%s): off: a clean of 3 polls asks 6 delays of 10 us, as ever", mode);

	/* With it: 1 us a poll, in both of the clean's waits. */
	dtv_v3d_hw_set_quick_poll(&hw, true);
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 6u && delays_are(&fg, 0u, 6u, 1u),
	    "quick poll (%s): on: the same clean asks 6 delays of 1 us", mode);

	/* The 21st poll waits 10 us again. */
	fg.tmuwcf_delay = 25u;
	fg.l2t_clean_delay = 0u;
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 25u && delays_are(&fg, 0u, 20u, 1u) &&
	    delays_are(&fg, 20u, 25u, 10u),
	    "quick poll (%s): on: 20 polls of 1 us, the 21st waits 10 us again", mode);

	/* The count of fine polls starts again for the second wait of the clean: a first
	 * wait of 25 polls (20 of 1 us, then 10 us) and a second of 3 polls, all of 1 us. */
	fg.tmuwcf_delay = 25u;
	fg.l2t_clean_delay = 3u;
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 28u && delays_are(&fg, 0u, 20u, 1u) &&
	    delays_are(&fg, 20u, 25u, 10u) && delays_are(&fg, 25u, 28u, 1u),
	    "quick poll (%s): on: the second wait starts its fine polls again (25 then 3)", mode);

	/* A stuck clean still ends with the same timeout and the same line; t_on is the time
	 * it takes on the fake's clock, for the comparison with the setting off below. */
	fg.cache_clean_stuck = true;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.delay_count = 0u;
	t_on = fg.now_us;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	t_on = fg.now_us - t_on;
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted &&
	    strstr(fg.log_buf, "dtv gpu: cache clean TMUWCF timeout (l2tcactl=0x") != NULL,
	    "quick poll (%s): on: a stuck clean still ends in TIMEOUT with the same line", mode);
	check(fg.delay_count > 21u && delays_are(&fg, 0u, 20u, 1u) && fg.delay_log[20] == 10u,
	    "quick poll (%s): on: ... 20 fine polls, then 10 us a poll until the timeout", mode);
	fg.cache_clean_stuck = false;
	fg.l2tcactl = 0u;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK,
	    "quick poll (%s): ... the reset succeeds", mode);

	/* The setting survives the reset, and the fine poll still applies after it. */
	check(hw.quick_poll, "quick poll (%s): on: the setting survives the reset", mode);
	fg.tmuwcf_delay = 3u;
	fg.l2t_clean_delay = 3u;
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 6u && delays_are(&fg, 0u, 6u, 1u),
	    "quick poll (%s): on: the fine poll still applies after the reset", mode);

	/* Off, the same stuck clean ends at the same time of the fake's clock: the timeout
	 * is the same with the setting on and off, only the polls are coarser. */
	dtv_v3d_hw_set_quick_poll(&hw, false);
	fg.cache_clean_stuck = true;
	fg.delay_count = 0u;
	t_off = fg.now_us;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	t_off = fg.now_us - t_off;
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted && delays_are(&fg, 0u, 64u, 10u),
	    "quick poll (%s): off: a stuck clean still ends in TIMEOUT, 10 us a poll", mode);
	check(t_off == t_on,
	    "quick poll (%s): the timeout is the same on and off (%llu us of the fake's clock)",
	    mode, (unsigned long long)t_on);
	fg.cache_clean_stuck = false;
	fg.l2tcactl = 0u;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK,
	    "quick poll (%s): off: ... the reset succeeds", mode);

	/* And off again is as ever. */
	fg.tmuwcf_delay = 3u;
	fg.l2t_clean_delay = 3u;
	fg.delay_count = 0u;
	rc = dtv_v3d_hw_submit_csd(&hw, &a);
	check(rc == DTV_V3D_OK && fg.delay_count == 6u && delays_are(&fg, 0u, 6u, 10u),
	    "quick poll (%s): off again: 10 us a poll, as ever", mode);

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "quick poll (%s): stop frees all allocations", mode);
}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

#if defined(DTV_V3D_CSD_SLICE)
/* --------------------------------------------------------------------------
 * Scenario 12b (macOS variant): a compute job in slices (dtvgpu_slice=N): the two functions
 * that choose the next slice and touch no register, dtv_v3d_csd_slice_first() and
 * dtv_v3d_csd_slice_next().  The slices of many random grids cover every workgroup once and
 * none twice; each is one box of the grid (whole planes, whole rows of a plane, a part of a row
 * in whole supergroups); none says a count of 0; each costs what Mesa counts for its own
 * workgroups; and each is sized as the argument says.  Then through the fake GPU: a slice is a
 * dispatch in Linux's order, with its own wait and its own timeout.
 * -------------------------------------------------------------------------- */

static uint32_t
slice_rnd(uint64_t *seed)
{
	*seed ^= *seed << 13;
	*seed ^= *seed >> 7;
	*seed ^= *seed << 17;
	return (uint32_t)(*seed >> 11);
}

/* Mesa's count of the batches of n workgroups (M/src/gallium/drivers/v3d/v3dx_draw.c:1512-1516):
 * the whole supergroups, then the rest. */
static uint64_t
mesa_batches(uint64_t n, uint32_t wps, uint32_t ws)
{
	const uint32_t per = (wps * ws + 15u) / 16u;
	const uint64_t rest = n % wps;

	return n / wps * per + (rest != 0u ? (rest * ws + 15u) / 16u : 0u);
}

/* What the slice after one of `batches` batches that took spent_us may have, as the header says:
 * by its time towards the target, at most four times it, a supergroup at least. */
static uint64_t
budget_after(uint64_t batches, uint32_t bps, uint32_t target_ms, uint64_t spent_us)
{
	uint64_t budget = batches * target_ms * 1000u / (spent_us != 0u ? spent_us : 1u);

	if (budget > batches * DTV_V3D_CSD_SLICE_GROW) {
		budget = batches * DTV_V3D_CSD_SLICE_GROW;
	}
	return budget > bps ? budget : bps;
}

/* A grid as Mesa submits it: the counts in cfg[0..2], the supergroup in cfg[3] as Mesa writes
 * it, cfg[4] by the IP revision's convention; the batches of the whole grid come back. */
static uint64_t
mesa_job(struct drm_v3d_submit_csd *a, uint32_t nx, uint32_t ny, uint32_t nz, uint32_t wps,
    uint32_t ws, bool exact)
{
	const uint32_t per = (wps * ws + 15u) / 16u;
	const uint64_t batches = mesa_batches((uint64_t)nx * ny * nz, wps, ws);

	memset(a, 0, sizeof(*a));
	a->cfg[0] = nx << 16;
	a->cfg[1] = ny << 16;
	a->cfg[2] = nz << 16;
	a->cfg[3] = ((wps & 0xfu) << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT) |
	    ((per - 1u) << DTV_V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT) | (ws & 0xffu);
	a->cfg[4] = exact ? (uint32_t)batches : (uint32_t)(batches - 1u);
	a->cfg[5] = 0x00400001u;
	a->cfg[6] = 0x00410000u;
	return batches;
}

#define SLICE_SMALL 24000u /* workgroups: a grid no larger is checked workgroup by workgroup */
#define SLICE_BIG   (1ULL << 24) /* workgroups: a grid large in every way, few slices long */
#define SLICE_GRIDS 2400u

static void
test_csd_slice_grids(void)
{
	static uint8_t seen[SLICE_SMALL]; /* in how many slices a workgroup is */
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a, piece;
	struct dtv_v3d_csd_slice s;
	uint64_t seed = 0x243f6a8885a308d3ULL;
	uint32_t cut = 0, slices = 0, planes = 0, rows = 0, parts = 0, whole = 0, several = 0;

	memset(&hw, 0, sizeof(hw));
	hw.ver = 71;
	for (uint32_t round = 0; round < SLICE_GRIDS; round++) {
		const bool small = round % 5u != 0u;
		const bool exact = (round & 1u) != 0;
		const uint64_t room0 = round % 5u == 1u ? 64u : small ? SLICE_SMALL : SLICE_BIG;
		uint32_t d[3], ws, wps, bps, target, px, py, pz, n = 0;
		uint64_t room = room0, total, batches, at = 0, sum = 0, rest_sum = 0, rest_cost = 0;
		uint64_t steady = 0, low = 0, high = 0;
		uint64_t prev_batches = 0, prev_spent = 0;
		uint32_t worst = 0u, sb[9] = {0};
		const struct drm_v3d_submit_csd *run;

		/* 1 to 65,535 workgroups in each direction, within the room; a workgroup of 1 to 256
		 * invocations (256 is 0 in cfg[3]); a supergroup of 1 to 16 workgroups (16 is 0). */
		for (uint32_t i = 0; i < 3; i++) {
			uint64_t most = room < 65535u ? room : 65535u;

			if (slice_rnd(&seed) % 2u != 0u && most > 400u) {
				most = 400u; /* now and then a small side, for shapes of every kind */
			}
			d[i] = 1u + slice_rnd(&seed) % (uint32_t)most;
			room /= d[i];
		}
		ws = 1u + slice_rnd(&seed) % 256u;
		wps = 1u + slice_rnd(&seed) % 16u;
		bps = (wps * ws + 15u) / 16u;
		batches = mesa_job(&a, d[0], d[1], d[2], wps, ws, exact);
		total = (uint64_t)d[0] * d[1] * d[2];
		/* The pace of this grid: a batch takes the time that makes a slice of `steady`
		 * batches last the target, so that the slices settle at that size; steady is
		 * anywhere from a supergroup (the most slices) to the whole grid. */
		low = bps > batches / 400u + 1u ? bps : batches / 400u + 1u;
		high = batches;
		steady = low;
		while (steady < high && slice_rnd(&seed) % 2u != 0u) {
			steady *= 2u;
		}
		if (steady > high) {
			steady = high;
		}
		hw.csd_iprev = exact ? 10u : 2u;
		target = 1u + slice_rnd(&seed) % DTV_V3D_CSD_SLICE_MAX_MS;
		if (small) {
			memset(seen, 0, (size_t)total);
		}
		px = py = pz = 0;

		run = dtv_v3d_csd_slice_first(&s, &hw, &a, target, &piece);
		if (batches <= DTV_V3D_CSD_SLICE_FIRST) {
			whole++;
			check(run == &a && !s.cut && s.count == 0u && !dtv_v3d_csd_slice_next(&s, 1u),
			    "slices: a grid of %u workgroups of %u, %llu batches: whole, the job's own dispatch",
			    (unsigned)total, ws, (unsigned long long)batches);
			continue;
		}
		cut++;
		check(run == &piece && s.cut && s.count == 1u && s.budget == DTV_V3D_CSD_SLICE_FIRST &&
		      memcmp(piece.cfg, s.cfg, sizeof(piece.cfg)) == 0 &&
		      memcmp(&piece.pad, &a.pad, sizeof(piece) - offsetof(struct drm_v3d_submit_csd, pad))
			  == 0,
		    "slices: grid %ux%ux%u of %u, %u a supergroup, %llu batches: cut, the first slice "
		    "in a copy of the job", d[0], d[1], d[2], ws, wps, (unsigned long long)batches);
		for (;; n++) {
			const uint32_t bx = s.cfg[0] >> 16, ox = s.cfg[0] & 0xffffu;
			const uint32_t by = s.cfg[1] >> 16, oy = s.cfg[1] & 0xffffu;
			const uint32_t bz = s.cfg[2] >> 16, oz = s.cfg[2] & 0xffffu;
			const uint64_t box = (uint64_t)bx * by * bz;
			const uint64_t rest = box % wps;
			uint32_t bad = 0u;

			/* What one slice must be; `bad` says, bit by bit, what it is not. */
			bad |= (bx == 0u || by == 0u || bz == 0u) << 0;           /* a count of 0 */
			bad |= (ox != px || oy != py || oz != pz) << 1;           /* not where the last ended */
			bad |= ((uint64_t)ox + bx > d[0] || (uint64_t)oy + by > d[1] ||
				(uint64_t)oz + bz > d[2]) << 2;                   /* out of the grid */
			bad |= (s.cfg[3] != a.cfg[3] || s.cfg[5] != a.cfg[5] ||
				s.cfg[6] != a.cfg[6]) << 3;                      /* the job's cfg[3], [5], [6] */
			bad |= (dtv_v3d_hw_csd_batches(&hw, s.cfg[4]) != mesa_batches(box, wps, ws) ||
				s.batches != mesa_batches(box, wps, ws)) << 4;   /* not Mesa's count */
			bad |= (s.batches == 0u || s.batches > s.budget) << 5; /* empty, or past its budget */
			bad |= !((bx == d[0] && by == d[1]) || (bx == d[0] && bz == 1u) ||
				 (by == 1u && bz == 1u)) << 6;                  /* not one box of the grid */
			bad |= (bx != d[0] - ox && bx % wps != 0u) << 7;         /* cut inside a supergroup */
			bad |= ((uint64_t)oz * d[0] * d[1] + (uint64_t)oy * d[0] + ox != at) << 8;
			bad |= (n != 0u && s.budget != budget_after(prev_batches, bps, target, prev_spent))
			    << 9;                                              /* not sized as asked */
			if (bad != 0u && worst == 0u) {
				worst = bad;
				/* What the first slice that is not what it must be is. */
				sb[0] = n, sb[1] = bx, sb[2] = by, sb[3] = bz, sb[4] = ox, sb[5] = oy, sb[6] = oz;
				sb[7] = s.batches, sb[8] = (uint32_t)s.budget;
			}
			at += box;
			sum += s.batches;
			rest_sum += rest;
			rest_cost += rest != 0u ? (rest * ws + 15u) / 16u : 0u;
			planes += bz > 1u;
			rows += bx == d[0] && by > 1u && bz == 1u;
			parts += bx < d[0];
			/* Every workgroup once: a small grid workgroup by workgroup. */
			if (small) {
				for (uint64_t z = oz; z < oz + bz; z++) {
					for (uint64_t y = oy; y < oy + by; y++) {
						for (uint64_t x = ox; x < ox + bx; x++) {
							seen[z * d[0] * d[1] + y * d[0] + x]++;
						}
					}
				}
			}
			px = s.x;
			py = s.y;
			pz = s.z;
			prev_batches = s.batches;
			/* The time it took: at its grid's pace, within a factor of two either way; now
			 * and then none at all on the clock. */
			prev_spent = slice_rnd(&seed) % 16u == 0u ? 0u :
			    (uint64_t)s.batches * target * 10u * (50u + slice_rnd(&seed) % 151u) / steady;
			if (!dtv_v3d_csd_slice_next(&s, prev_spent)) {
				break;
			}
		}
		slices += n + 1u;
		several += n != 0u;
		check(worst == 0u,
		    "slices: grid %ux%ux%u of %u, %u a supergroup, towards %u ms: every slice one box of "
		    "the grid, where the last ended, Mesa's count, no count of 0, within its budget, sized "
		    "as asked%s", d[0], d[1], d[2], ws, wps, target, worst != 0u ? "" : "");
		if (worst != 0u) {
			printf("  (slice %u: %ux%ux%u at %u,%u,%u, %u batches of a budget of %u: not: %#x)\n",
			    sb[0], sb[1], sb[2], sb[3], sb[4], sb[5], sb[6], sb[7], sb[8], worst);
		}
		check(at == total && s.x == 0u && s.y == 0u && s.z == d[2] && s.count == n + 1u,
		    "slices: grid %ux%ux%u of %u: %u slices cover the %llu workgroups and end at the grid's "
		    "end", d[0], d[1], d[2], ws, n + 1u, (unsigned long long)total);
		/* Together they differ from the whole by the last, partial supergroup of each: what
		 * the workgroups left over of each slice cost, against the whole's. */
		{
			const uint64_t rest = total % wps;
			const int64_t left = (int64_t)(16u * wps * (sum - batches)) -
			    (int64_t)(16u * wps * ((int64_t)rest_cost - (int64_t)(rest != 0u ?
				(rest * ws + 15u) / 16u : 0u)));

			check(left == (int64_t)16 * ((int64_t)rest - (int64_t)rest_sum) * bps,
			    "slices: grid %ux%ux%u of %u, %u a supergroup: %llu batches in the slices for "
			    "%llu in the whole, the difference the partial supergroups' alone",
			    d[0], d[1], d[2], ws, wps, (unsigned long long)sum,
			    (unsigned long long)batches);
		}
		if (small) {
			uint32_t twice = 0u;

			for (uint64_t i = 0; i < total; i++) {
				twice += seen[i] != 1u;
			}
			check(twice == 0u,
			    "slices: grid %ux%ux%u of %u: every workgroup in one slice alone", d[0], d[1],
			    d[2], ws);
		}
	}
	check(cut > SLICE_GRIDS / 4u && slices > 4u * cut && several > cut / 2u,
	    "slices: %u grids cut into %u slices, %u of them in more than one (of %u grids)", cut,
	    slices, several, SLICE_GRIDS);
	check(planes > 0u && rows > 0u && parts > 0u && whole > 0u,
	    "slices: %u slices of whole planes, %u of whole rows, %u of parts of rows; %u grids whole",
	    planes, rows, parts, whole);
}

/* What is not cut, and how the next slice is sized: said once, with numbers. */
static void
test_csd_slice_rules(void)
{
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a, piece;
	struct dtv_v3d_csd_slice s;
	const struct drm_v3d_submit_csd *run;

	memset(&hw, 0, sizeof(hw));
	hw.ver = 71;
	hw.csd_iprev = 10;

	/* Not cut: the job's own dispatch is given back, and no slice follows. */
	(void)mesa_job(&a, 60, 1, 1, 1, 256, true);
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
	check(run == &a && !s.cut && s.count == 0u && !dtv_v3d_csd_slice_next(&s, 1u),
	    "slices: 60 workgroups, 960 batches: whole, no more than 1,024");
	(void)mesa_job(&a, 64, 1, 1, 1, 256, true);
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
	check(run == &a && !s.cut && !dtv_v3d_csd_slice_next(&s, 1u),
	    "slices: 64 workgroups, exactly 1,024 batches: whole");
	for (int what = 0; what < 10; what++) {
		const char *why = "";

		(void)mesa_job(&a, 60, 68, 1, 1, 256, true);
		switch (what) {
		case 0:
			a.cfg[4]++;
			why = "cfg[4] is not the batches of the grid";
			break;
		case 1:
			a.cfg[0] |= 3u;
			why = "it starts at an offset in x";
			break;
		case 2:
			a.cfg[1] |= 5u;
			why = "it starts at an offset in y";
			break;
		case 3:
			a.cfg[3] |= 1u << DTV_V3D_CSD_CFG3_MAX_SG_ID_SHIFT;
			why = "a greatest supergroup ID";
			break;
		case 4:
			a.cfg[3] |= DTV_V3D_CSD_CFG3_OVERLAP_WITH_PREV;
			why = "the overlap with the dispatch before";
			break;
		case 5:
			a.cfg[3] = (a.cfg[3] & ~(0xffu << DTV_V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT)) |
			    14u << DTV_V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT;
			why = "another count a supergroup";
			break;
		case 6:
			a.cfg[3] = (a.cfg[3] & ~(0xfu << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT)) |
			    2u << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT;
			why = "two workgroups a supergroup, the count for one";
			break;
		case 7:
			a.cfg[1] = 0u;
			why = "no workgroup in y";
			break;
		case 8:
			why = "dtvgpu_slice absent";
			break;
		case 9:
			why = "dtvgpu_slice out of 1 to 100";
			break;
		default:
			break;
		}
		run = dtv_v3d_csd_slice_first(&s, &hw, &a, what == 8 ? 0u : what == 9 ? 101u : 16u,
		    &piece);
		check(run == &a && !s.cut && s.count == 0u && !dtv_v3d_csd_slice_next(&s, 1u),
		    "slices: the wallpaper's job, %s: whole, the job's own dispatch", why);
	}
	/* The same before IP revision 6, where cfg[4] says the batches less one: 65,280 is not
	 * Mesa's count there. */
	(void)mesa_job(&a, 60, 68, 1, 1, 256, true);
	hw.csd_iprev = 2u;
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
	check(run == &a && !s.cut, "slices: before IP revision 6, cfg[4] 65,280 is not the count: whole");

	/* The wallpaper's job towards 16 ms, a microsecond a batch: the first slice at most 1,024
	 * batches (a row of 60 workgroups is 960); each next one what took 16 ms at the last one's
	 * pace, and at most four times the last one; the grid once.  On both revisions. */
	static const uint32_t rows[] = {1, 4, 16, 16, 16, 15};
	static const uint32_t at[] = {0, 1, 5, 21, 37, 53};
	static const uint32_t cfg4[][6] = {{960, 3840, 15360, 15360, 15360, 14400},
	    {959, 3839, 15359, 15359, 15359, 14399}};
	for (int rev = 0; rev < 2; rev++) {
		hw.csd_iprev = rev == 0 ? 10u : 2u;
		(void)mesa_job(&a, 60, 68, 1, 1, 256, rev == 0);
		run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
		check(run == &piece && s.cut && s.cfg[0] == 60u << 16 && s.cfg[1] == 1u << 16 &&
		      s.cfg[2] == 1u << 16 && s.cfg[4] == cfg4[rev][0] && s.cfg[3] == a.cfg[3] &&
		      s.cfg[5] == a.cfg[5] && s.cfg[6] == a.cfg[6] && s.count == 1u &&
		      s.budget == DTV_V3D_CSD_SLICE_FIRST,
		    "slices: the wallpaper's job%s: the first slice a row, %u batches of a budget of 1,024",
		    rev == 0 ? "" : " before IP revision 6", cfg4[rev][0]);
		for (uint32_t i = 1; i < 6; i++) {
			check(dtv_v3d_csd_slice_next(&s, s.batches) && s.cfg[0] == 60u << 16 &&
			      s.cfg[1] == ((rows[i] << 16) | at[i]) && s.cfg[2] == 1u << 16 &&
			      s.cfg[4] == cfg4[rev][i] &&
			      s.budget == budget_after(cfg4[0][i - 1], 16u, 16u, cfg4[0][i - 1]),
			    "slices: ... slice %u: %u rows from %u, %u batches", i + 1u, rows[i], at[i],
			    cfg4[rev][i]);
		}
		check(!dtv_v3d_csd_slice_next(&s, s.batches) && s.count == 6u && s.z == 1u && s.y == 0u &&
		      s.x == 0u,
		    "slices: ... the sixth is the last: 15 rows from 53 end the grid");
	}

	/* One workgroup over 1,024 batches: a row of 64, then the one left, at 64. */
	hw.csd_iprev = 10u;
	(void)mesa_job(&a, 65, 1, 1, 1, 256, true);
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
	check(run == &piece && s.cfg[0] == 64u << 16 && s.cfg[4] == 1024u,
	    "slices: 65 workgroups: the first slice 64 of them, 1,024 batches");
	check(dtv_v3d_csd_slice_next(&s, 1024u) && s.cfg[0] == ((1u << 16) | 64u) && s.cfg[4] == 16u,
	    "slices: ... the second the one left, at 64");
	check(!dtv_v3d_csd_slice_next(&s, 16u), "slices: ... and no third");

	/* The size of the next slice, on a row of 65,535 workgroups (a supergroup of one). */
	(void)mesa_job(&a, 65535, 1, 1, 1, 256, true);
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece);
	check(run == &piece && s.cfg[0] == 64u << 16 && s.cfg[4] == 1024u,
	    "slices: a row of 65,535: the first slice 64 workgroups, 1,024 batches");
	check(dtv_v3d_csd_slice_next(&s, 1024u) && s.budget == 4096u && s.cfg[4] == 4096u &&
	      s.cfg[0] == ((256u << 16) | 64u),
	    "slices: ... 1,024 batches in 1,024 us towards 16 ms would be 16,000: four times it at "
	    "most, 4,096");
	check(dtv_v3d_csd_slice_next(&s, 4096u) && s.budget == 16000u && s.cfg[4] == 16000u &&
	      s.cfg[0] == ((1000u << 16) | 320u),
	    "slices: ... 4,096 in 4,096 us: 16,000 batches, what took 16 ms at that pace");
	check(dtv_v3d_csd_slice_next(&s, 1u) && s.budget == 64000u && s.cfg[4] == 64000u,
	    "slices: ... which took 1 us: four times it, 64,000");
	check(dtv_v3d_csd_slice_next(&s, 0u) && s.budget == 256000u && s.cfg[4] == 256000u,
	    "slices: ... which took no time on the clock: four times it too");
	check(dtv_v3d_csd_slice_next(&s, 1600000u) && s.budget == 2560u && s.cfg[4] == 2560u,
	    "slices: ... which took ten times the target: a tenth of it");
	check(dtv_v3d_csd_slice_next(&s, 10000000000u) && s.budget == 16u && s.cfg[4] == 16u,
	    "slices: ... which took for ever: one supergroup at least, one workgroup here");

	/* A supergroup of 16 workgroups of 256 is 256 batches: never less than one, and a part of a
	 * row in whole supergroups.  The grid is 65,535 by 1,000. */
	(void)mesa_job(&a, 65535, 1000, 1, 16, 256, true);
	run = dtv_v3d_csd_slice_first(&s, &hw, &a, 1, &piece);
	check(run == &piece && s.cfg[0] == 64u << 16 && s.cfg[4] == 1024u && s.cfg[1] == 1u << 16,
	    "slices: 16 workgroups a supergroup: the first slice 64 workgroups, 4 supergroups");
	check(dtv_v3d_csd_slice_next(&s, 1024u) && s.budget == 1000u && s.cfg[0] == ((48u << 16) | 64u) &&
	      s.cfg[4] == 768u,
	    "slices: ... towards 1 ms in 1,024 us: 3 whole supergroups of the 1,000 batches");
	check(dtv_v3d_csd_slice_next(&s, 100000000u) && s.budget == 256u &&
	      s.cfg[0] == ((16u << 16) | 112u) && s.cfg[4] == 256u,
	    "slices: ... which took for ever: one supergroup, 16 workgroups of the row");
	check(dtv_v3d_csd_slice_next(&s, 256u) && s.budget == 1000u && s.cfg[4] == 768u &&
	      s.cfg[0] == ((48u << 16) | 128u),
	    "slices: ... 256 batches in 256 us towards 1 ms: as much again, 3 supergroups");
	check(dtv_v3d_csd_slice_next(&s, 256u) && s.budget == 3000u && s.cfg[4] == 2816u &&
	      s.cfg[0] == ((176u << 16) | 176u),
	    "slices: ... 768 in 256 us towards 1 ms: 3,000 batches would be 11 supergroups and 11 "
	    "workgroups of a twelfth: 11 whole ones, 176 workgroups");
}

/* Through the fake GPU: each slice is a dispatch of its own, in Linux's order, with the slice's
 * cfg in QUEUED_CFG0..6; the grid once; a slice that the GPU does not finish times out on its
 * own two seconds, and one that meets an MMU violation ends with it. */
static void
test_csd_slice_dispatches(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a, piece;
	struct dtv_v3d_csd_slice s;
	uint32_t flush0, slca0, wcf0, clean0;
	uint32_t jobs = 0, slices = 0;
	uint64_t t0;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	fg.hub_ident3 = FAKE_HUB_IDENT3_PI5;
	check(dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases) == DTV_V3D_OK,
	    "slices (%s): start succeeds", mode);
	dtv_v3d_hw_set_csd(&hw, true);
	(void)mesa_job(&a, 60, 68, 1, 1, 256, true);
	check(dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece) == &piece && s.cut,
	    "slices (%s): the wallpaper's job is cut", mode);
	flush0 = fg.l2t_flush_count;
	slca0 = fg.slca_inval_count;
	wcf0 = fg.tmuwcf_count;
	clean0 = fg.l2t_clean_count;
	for (;;) {
		/* The dispatch of the slice, as the service makes it: the job's, with the slice's
		 * cfg. */
		piece = a;
		memcpy(piece.cfg, s.cfg, sizeof(piece.cfg));
		fg.event_count = 0u;
		t0 = fg.now_us;
		check(dtv_v3d_hw_submit_csd(&hw, &piece) == DTV_V3D_OK && fg.csd_jobs == jobs + 1u &&
		      !fg.csd_running && !hw.reset_wanted && hw.job_vios == 0u,
		    "slices (%s): slice %u runs to its end and answers OK, in %llu us", mode, slices,
		    (unsigned long long)(fg.now_us - t0));
		check(memcmp(fg.csd_cfg, piece.cfg, 7u * sizeof(uint32_t)) == 0 && fg.csd_cfg[7] == 0u,
		    "slices (%s): ... QUEUED_CFG0..6 hold its cfg[0..6], CFG7 is 0", mode);
		{
			int e_clr = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CORE_INT_CLR);
			int e_c1 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG1);
			int e_c6 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG6);
			int e_c7 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG7);
			int e_c0 = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CSD_QUEUED_CFG0);

			check(e_clr >= 0 && e_c1 > e_clr && e_c6 > e_c1 && e_c7 > e_c6 && e_c0 > e_c7 &&
			      fg.events[e_c0].val == piece.cfg[0] && fg.events[e_c1].val == piece.cfg[1] &&
			      fg.events[e_c6].val == piece.cfg[6],
			    "slices (%s): ... CSD_DONE cleared, CFG1..6, CFG7, then CFG0 last: the slice's",
			    mode);
		}
		jobs++;
		slices++;
		if (!dtv_v3d_csd_slice_next(&s, hw.csd_last_us)) {
			break;
		}
	}
	check(slices >= 2u && s.x == 0u && s.y == 0u && s.z == 1u && s.count == slices,
	    "slices (%s): %u dispatches cover the grid once", mode, slices);
	check(fg.l2t_flush_count == flush0 + slices && fg.slca_inval_count == slca0 + slices &&
	      fg.tmuwcf_count == wcf0 + slices && fg.l2t_clean_count == clean0 + slices,
	    "slices (%s): each slice its own invalidation before and cache clean after", mode);
	check(((fg.csd_status >> 4) & 0xffu) == slices % 256u,
	    "slices (%s): the fake counts %u completed dispatches", mode, slices % 256u);

	/* A slice the GPU never finishes: two seconds from its own start, then a reset asked.  The
	 * service ends the job with that: it asks for no next slice. */
	(void)mesa_job(&a, 60, 68, 1, 1, 256, true);
	check(dtv_v3d_csd_slice_first(&s, &hw, &a, 16, &piece) == &piece && s.cut,
	    "slices (%s): again, the first slice to run", mode);
	piece = a;
	memcpy(piece.cfg, s.cfg, sizeof(piece.cfg));
	check(dtv_v3d_hw_submit_csd(&hw, &piece) == DTV_V3D_OK, "slices (%s): the first ends well", mode);
	check(dtv_v3d_csd_slice_next(&s, hw.csd_last_us), "slices (%s): a second to run", mode);
	piece = a;
	memcpy(piece.cfg, s.cfg, sizeof(piece.cfg));
	fg.csd_hang = true;
	t0 = fg.now_us;
	check(dtv_v3d_hw_submit_csd(&hw, &piece) == DTV_V3D_ERR_TIMEOUT && hw.reset_wanted &&
	      fg.now_us - t0 >= (uint64_t)DTV_V3D_SUBMIT_TIMEOUT_MS * 1000ULL,
	    "slices (%s): a slice the GPU never finishes: TIMEOUT after its own two seconds, reset asked",
	    mode);
	fg.csd_hang = false;
	fg.csd_running = false;
	check(dtv_v3d_hw_reset(&hw) == DTV_V3D_OK && hw.csd_enabled,
	    "slices (%s): ... the reset succeeds and leaves the CSD on", mode);

	/* A slice that meets an MMU violation and finishes: IO; the service ends the job with it. */
	fg.fault_continues = true;
	fg.csd_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.fault_vio_id = 0x3au;
	fg.fault_vio_addr_raw = 0x00123400u;
	piece = a;
	memcpy(piece.cfg, s.cfg, sizeof(piece.cfg));
	check(dtv_v3d_hw_submit_csd(&hw, &piece) == DTV_V3D_ERR_IO && hw.job_vios == 1u &&
	      hw.job_vio_id == 0x3au && !hw.reset_wanted,
	    "slices (%s): a slice that faulted and finished: IO, the violation kept, no reset", mode);
	fg.fault_continues = false;

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "slices (%s): stop frees all allocations", mode);
}

#endif /* DTV_V3D_CSD_SLICE */

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
/* A grid as Mesa submits it, for the trace: the counts in cfg[0..2]; the supergroup in cfg[3]
 * (bits 11..8 its workgroups, bits 19..12 its batches less one, bits 7..0 their size); cfg[4]
 * the batches, on a revision that counts them. */
static void
trace_job(struct drm_v3d_submit_csd *a, uint32_t nx, uint32_t ny, uint32_t nz, uint32_t wps,
    uint32_t ws)
{
	const uint32_t per = (wps * ws + 15u) / 16u;
	const uint64_t n = (uint64_t)nx * ny * nz;
	const uint64_t rest = n % wps;

	memset(a, 0, sizeof(*a));
	a->cfg[0] = nx << 16;
	a->cfg[1] = ny << 16;
	a->cfg[2] = nz << 16;
	a->cfg[3] = ((wps & 0xfu) << 8) | ((per - 1u) << 12) | (ws & 0xffu);
	a->cfg[4] = (uint32_t)(n / wps * per + (rest != 0u ? (rest * ws + 15u) / 16u : 0u));
	a->cfg[5] = 0x00400001u;
	a->cfg[6] = 0x00410000u;
}

/* csd-trace: every register the core writes for a few dispatches, in order, with its logs and its
 * counters, one line each: for a test that compares two builds of the core byte for byte.  Nothing
 * here is of the slices; it is what a dispatch costs either way. */
static void
csd_trace(const struct dtv_v3d_ops *ops, const char *mode)
{
	static const struct {
		uint32_t nx, ny, nz, wps, ws;
	} jobs[] = {
		{8, 1, 1, 4, 64},    /* test_csd()'s */
		{64, 1, 1, 1, 256},  /* exactly 1,024 batches */
		{60, 68, 1, 1, 256}, /* the wallpaper's: 65,280 */
		{65, 1, 1, 16, 256}, /* a supergroup of 16 */
		{1023, 3, 2, 8, 100},
		{65535, 1, 1, 1, 16},
		{60, 0, 1, 1, 256},  /* no workgroup in y */
	};
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_csd a;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	fg.hub_ident3 = FAKE_HUB_IDENT3_PI5;
	(void)dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	dtv_v3d_hw_set_csd(&hw, true);
	for (size_t i = 0; i < sizeof(jobs) / sizeof(jobs[0]); i++) {
		int rc;

		(void)trace_job(&a, jobs[i].nx, jobs[i].ny, jobs[i].nz, jobs[i].wps, jobs[i].ws);
		fg.event_count = 0u;
		fg.log_len = 0u;
		fg.log_buf[0] = '\0';
		rc = dtv_v3d_hw_submit_csd(&hw, &a);
		printf("dispatch %zu: rc %d, %llu us, %u jobs\n", i, rc,
		    (unsigned long long)hw.csd_last_us, fg.csd_jobs);
		for (uint32_t e = 0; e < fg.event_count; e++) {
			printf("ev %u %#x %#x\n", (unsigned)fg.events[e].kind, fg.events[e].reg_or_tag,
			    fg.events[e].val);
		}
		printf("log: %s", fg.log_buf);
	}
	/* Refused, faulted, never finished, then after a reset. */
	(void)trace_job(&a, 8, 1, 1, 4, 64);
	a.pad = 1u;
	printf("dispatch refused: rc %d\n", dtv_v3d_hw_submit_csd(&hw, &a));
	a.pad = 0u;
	fg.fault_continues = true;
	fg.csd_mmu_fault = true;
	fg.fault_hub_bits = DTV_V3D_HUB_IRQ_MMU_PTI;
	fg.fault_vio_id = 0x3au;
	fg.fault_vio_addr_raw = 0x00123400u;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.event_count = 0u;
	printf("dispatch faulted: rc %d, vios %u, id %#x, addr %llx\n",
	    dtv_v3d_hw_submit_csd(&hw, &a), hw.job_vios, hw.job_vio_id,
	    (unsigned long long)hw.job_vio_addr);
	for (uint32_t e = 0; e < fg.event_count; e++) {
		printf("ev %u %#x %#x\n", (unsigned)fg.events[e].kind, fg.events[e].reg_or_tag,
		    fg.events[e].val);
	}
	printf("log: %s", fg.log_buf);
	fg.fault_continues = false;
	fg.csd_hang = true;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	printf("dispatch hung: rc %d, reset wanted %d\n", dtv_v3d_hw_submit_csd(&hw, &a),
	    hw.reset_wanted != 0);
	printf("log: %s", fg.log_buf);
	fg.csd_hang = false;
	fg.csd_running = false;
	printf("reset: rc %d\n", dtv_v3d_hw_reset(&hw));
	fg.event_count = 0u;
	printf("dispatch after: rc %d, %u jobs\n", dtv_v3d_hw_submit_csd(&hw, &a), fg.csd_jobs);
	for (uint32_t e = 0; e < fg.event_count; e++) {
		printf("ev %u %#x %#x\n", (unsigned)fg.events[e].kind, fg.events[e].reg_or_tag,
		    fg.events[e].val);
	}
	printf("%s: flushes %u, invalidations %u, combiners %u, cleans %u, waits %u woken %u "
	    "timed out %u, irqs %llu, polls %u, clock %llu\n", mode, fg.l2t_flush_count,
	    fg.slca_inval_count,
	    fg.tmuwcf_count, fg.l2t_clean_count, fg.wait_prepare_count, (unsigned)hw.wait_woken,
	    (unsigned)hw.wait_timeout, (unsigned long long)hw.irq_count, fg.delay_count,
	    (unsigned long long)fg.now_us);
	dtv_v3d_hw_stop(&hw);
}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

#if defined(DARWIN_TV_KEXT_ABI_MACOSX) && defined(DTV_V3D_JOB_TIME)

/* --------------------------------------------------------------------------
 * Scenario 11b: The times of a job behind the interrupt waits (dtvgpu_jobtime)
 *
 * A job that is not done at its first read of the status is waited for once: the
 * fake's clock stands still except in that wait, which the interrupt ends after
 * 50 us.  So each stage takes 50 us up to its done bit, where a stamp taken at
 * the submit instead would read 0.
 * -------------------------------------------------------------------------- */
static void
test_job_time_irq(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;
	uint64_t t_job;
	int rc;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	rc = dtv_v3d_hw_start(&hw, &g_fake_irq_ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "job time (irq): start succeeds");

	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00200000u;
	sub.bcl_end   = 0x00200100u;
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201100u;
	t_job = fg.now_us;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.last_bin_us == 50u && hw.last_render_us == 50u,
	    "job time (irq): the bin and the render each took the 50 us of their wait: %llu, %llu",
	    (unsigned long long)hw.last_bin_us, (unsigned long long)hw.last_render_us);
	check(fg.now_us - t_job == 100u && hw.wait_woken == 2u,
	    "job time (irq): two waits woke the job, and nothing else took time");

	/* Without a bin list, the render's wait is the whole job. */
	t_job = fg.now_us;
	sub.bcl_end = sub.bcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.last_bin_us == 0u && hw.last_render_us == 50u &&
	    fg.now_us - t_job == 50u,
	    "job time (irq): no bin list, the render timed from the start");

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "job time (irq): stop frees all allocations");
}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX && DTV_V3D_JOB_TIME */

#if defined(DTV_V3D_JOB_PROF)

/* --------------------------------------------------------------------------
 * Scenario 11c: Where the time of a job goes (dtvgpu_prof=1)
 *
 * The clock of the profile is the fake's, ten ticks a microsecond.  Behind the interrupt
 * waits a stage takes 50 us to its interrupt, and the thread runs 7 us later.
 * -------------------------------------------------------------------------- */
#define PROF_50US 500u

static uint64_t
fake_now_ticks(void *ctx)
{
	struct fake_gpu *fg = (struct fake_gpu *)ctx;

	fg->tick_reads++;
	return fg->now_us * 10u;
}

/* A stage of the last job, in microseconds: to its interrupt, and from there to the thread. */
static bool
prof_stage(const struct dtv_v3d_stage *s, uint64_t gpu_us, uint64_t wake_us)
{
	uint64_t end = s->irq != 0u ? s->irq : s->done;

	return s->start != 0u && s->done != 0u && end - s->start == gpu_us * 10u &&
	    s->done - end == wake_us * 10u;
}

static void
test_job_prof_core(void)
{
	struct dtv_v3d_ops ops = g_fake_irq_ops;
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct drm_v3d_submit_cl sub;
	struct drm_v3d_submit_csd csd;
	int rc;

	ops.now_ticks = fake_now_ticks;
	fake_gpu_init(&fg);
	fg.hw = &hw;
	fg.wake_us = 7u;
	rc = dtv_v3d_hw_start(&hw, &ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "job prof: start succeeds");
	memset(&sub, 0, sizeof(sub));
	sub.bcl_start = 0x00200000u;
	sub.bcl_end   = 0x00200100u;
	sub.rcl_start = 0x00201000u;
	sub.rcl_end   = 0x00201100u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && fg.tick_reads == 0u && hw.prof.render.done == 0u,
	    "job prof: off, its clock is never read");

	dtv_v3d_hw_set_prof(&hw, true);
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && prof_stage(&hw.prof.bin, 50u, 7u) &&
	    prof_stage(&hw.prof.render, 50u, 7u) && !hw.prof.csd && hw.prof.no_irq == 0u,
	    "job prof: bin and render 50 us each to their interrupt, the thread 7 us later");

	/* The binner's overflow: its own interrupt does not end the bin. */
	fg.bin_oom_remaining = 1u;
	fg.bin_oom_delay_polls = 2u;
	fg.bin_delay_polls = 2u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.overflow_used == 1u && prof_stage(&hw.prof.bin, 107u, 7u),
	    "job prof: a bin with an overflow lasts to the interrupt of its end");

	/* An interrupt that never comes: the safety timeout ends the wait, no stamp. */
	fg.lose_irqs = 1u;
	sub.bcl_end = sub.bcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.prof.no_irq == 1u && hw.prof.bin.start == 0u &&
	    hw.prof.render.irq == 0u && prof_stage(&hw.prof.render, 2000u, 0u),
	    "job prof: a lost interrupt is counted, and the render lasts to the timeout");

	/* The profile off: nothing is counted. */
	hw.prof_on = false;
	hw.prof.no_irq = 0u;
	fg.lose_irqs = 1u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && fg.lose_irqs == 0u && hw.prof.no_irq == 0u,
	    "job prof: off, a lost interrupt is not counted");
	hw.prof_on = true;

	/* An interrupt stamped after the thread saw the end: it ends no run. */
	hw.irq_mode = false;
	hw.irq_ticks = UINT64_MAX;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_OK && hw.prof.render.done != 0u && hw.prof.render.irq == 0u,
	    "job prof: an interrupt later than the end is not the end's");
	hw.irq_mode = true;

	/* The interrupt of a TFU job beside the core's (dtvfbgpu=2) is not the core's. */
	hw.irq_ticks = 1u;
	fg.hub_int_sts |= DTV_V3D_HUB_IRQ_TFUC;
	fg.hub_int_msk &= ~DTV_V3D_HUB_IRQ_TFUC;
	check(dtv_v3d_hw_irq(&hw) == DTV_V3D_HUB_IRQ_TFUC && hw.irq_ticks == 1u,
	    "job prof: the TFU's interrupt does not stamp the core's job");
	fg.hub_int_sts &= ~DTV_V3D_HUB_IRQ_TFUC;

	/* A refused submission has no times, not those of the job before. */
	sub.rcl_end = sub.rcl_start;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub);
	check(rc == DTV_V3D_ERR_INVAL && hw.prof.render.done == 0u,
	    "job prof: a submission refused has no times");

	dtv_v3d_hw_set_csd(&hw, true);
	csd_args(&csd);
	rc = dtv_v3d_hw_submit_csd(&hw, &csd);
	check(rc == DTV_V3D_OK && hw.prof.csd && hw.prof.bin.start == 0u &&
	    prof_stage(&hw.prof.render, 50u, 7u), "job prof: a dispatch is timed as a render");

	ops.now_ticks = NULL;
	dtv_v3d_hw_set_prof(&hw, true);
	check(!hw.prof_on, "job prof: stays off without a clock");
	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "job prof: stop frees all allocations");
}

/* A submission entered at `entry` (us), each step one more microsecond than the one before:
 * copyin 1, lock 2, before 3, kick 4 + 7, bin gpu_us, binwake 6, render 8, renderwake 9,
 * after 10, ret 11. */
static struct dtv_v3d_prof_job
prof_job(uint64_t entry, uint64_t gpu_us)
{
	struct dtv_v3d_prof_job j;

	memset(&j, 0, sizeof(j));
	j.entry = entry * 10u;
	j.copied = j.entry + 10u;
	j.locked = j.copied + 20u;
	j.cleaned = j.locked + 30u;
	j.hw.bin.start = j.cleaned + 40u;
	j.hw.bin.irq = j.hw.bin.start + gpu_us * 10u;
	j.hw.bin.done = j.hw.bin.irq + 60u;
	j.hw.render.start = j.hw.bin.done + 70u;
	j.hw.render.irq = j.hw.render.start + 80u;
	j.hw.render.done = j.hw.render.irq + 90u;
	j.after = j.hw.render.done + 100u;
	j.exit = j.after + 110u;
	j.before_bytes = 4096u;
	j.after_bytes = 8192u;
	return j;
}

static void
test_job_prof_add(void)
{
	static const uint64_t want[DTV_V3D_PROF_STEPS] = {0, 1, 2, 3, 11, 20, 6, 8, 9, 10, 11};
	static const uint32_t gpu_us[] = {41, 42, 91, 92, 3191, 3192, 9000};
	static const uint32_t class[] = {0, 1, 1, 2, 6, 7, 7};
	struct dtv_v3d_prof p, out;
	struct dtv_v3d_prof_job j;
	uint64_t sum = 0;
	bool ok = true;

	memset(&p, 0, sizeof(p));
	j = prof_job(1000u, 20u);
	check(!dtv_v3d_prof_add(&p, &j, PROF_50US) && p.cl == 1u && p.no_bin == 0u,
	    "job prof: one job is no report");
	for (uint32_t i = 0; i < DTV_V3D_PROF_STEPS; i++) {
		ok = ok && p.ticks[i] == want[i] * 10u;
		sum += p.ticks[i];
	}
	check(ok, "job prof: each step has its time, both kicks in one");
	check(sum == j.exit - j.entry, "job prof: the steps add up to the submission");

	/* The next: 40 us in the program, no bin list; then one from a second thread. */
	j = prof_job(j.exit / 10u + 40u, 20u);
	memset(&j.hw.bin, 0, sizeof(j.hw.bin));
	(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
	check(p.ticks[DTV_V3D_PROF_GAP] == 400u && p.no_bin == 1u && p.cl == 2u,
	    "job prof: the gap is the program's own time");
	check(p.before_bytes == 8192u && p.after_bytes == 16384u, "job prof: the bytes cleaned");
	sum = 0;
	for (uint32_t i = 0; i < DTV_V3D_PROF_STEPS; i++) {
		sum += p.ticks[i];
	}
	check(sum == p.last_exit - p.since, "job prof: the steps add up to the time since the first");
	j = prof_job(j.entry / 10u, 20u);
	(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
	check(p.ticks[DTV_V3D_PROF_GAP] == 400u, "job prof: two threads at once: no gap");

	/* A job that did not finish only moves the start of the next gap. */
	uint32_t cl = p.cl;
	j = prof_job(5000u, 20u);
	j.hw.render.done = 0u;
	(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
	check(p.cl == cl && p.last_exit == j.exit && p.ticks[DTV_V3D_PROF_GAP] == 400u,
	    "job prof: a job that did not finish is not counted");

	/* The same from two threads, the later return added first: the last stays the last. */
	uint64_t last_exit = p.last_exit;
	j = prof_job(4900u, 20u);
	(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
	check(j.exit < last_exit && p.last_exit == last_exit,
	    "job prof: a return added late does not take the last one back");
	dtv_v3d_prof_take(&p, &out);
	for (uint32_t i = 0; i < DTV_V3D_PROF_JOBS; i++) {
		ok = dtv_v3d_prof_add(&p, &j, PROF_50US);
	}
	check(!ok && p.cl == DTV_V3D_PROF_JOBS && p.last_exit == p.since,
	    "job prof: ... nor makes a report due");

	/* The first job of all did not finish: the time begins at its end, not at the boot. */
	memset(&p, 0, sizeof(p));
	j = prof_job(100000000u, 20u);
	j.hw.render.done = 0u;
	check(!dtv_v3d_prof_add(&p, &j, PROF_50US) && p.since == j.exit && p.last_exit == j.exit,
	    "job prof: a first job that did not finish begins the time");
	for (uint32_t i = 0; i < DTV_V3D_PROF_JOBS; i++) {
		j = prof_job(j.exit / 10u + 5u, 20u);
		ok = dtv_v3d_prof_add(&p, &j, PROF_50US);
	}
	sum = 0;
	for (uint32_t i = 0; i < DTV_V3D_PROF_STEPS; i++) {
		sum += p.ticks[i];
	}
	check(!ok && sum == p.last_exit - p.since, "job prof: ... and 1,000 jobs still wait for the 5 s");

	/* bin + render (8 us) at the edges of the classes. */
	for (uint32_t i = 0; i < sizeof(gpu_us) / sizeof(gpu_us[0]); i++) {
		memset(&p, 0, sizeof(p));
		j = prof_job(1000u, gpu_us[i]);
		(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
		check(p.hist[class[i]] == 1u, "job prof: %u us are in class %u", gpu_us[i] + 8u,
		    class[i]);
	}

	/* Due with 1,000 jobs and 5 s: whichever comes last. */
	memset(&p, 0, sizeof(p));
	uint32_t n = 0;
	do {
		j = prof_job(1000u + 1000u * n, 20u);
		j.hw.csd = (n & 1u) != 0u;
		n++;
	} while (!dtv_v3d_prof_add(&p, &j, PROF_50US) && n < 10000u);
	check(n == 5001u, "job prof: 1,000 jobs a second wait for the 5 s: %u", n);
	dtv_v3d_prof_take(&p, &out);
	check(out.cl == 2501u && out.csd == 2500u && p.cl == 0u && p.csd == 0u &&
	    p.ticks[DTV_V3D_PROF_BIN] == 0u && p.last_exit == j.exit && p.since == j.exit,
	    "job prof: a report empties the profile, and the next begins where it ended");
	for (n = 1u, ok = false; !ok && n < 10000u; n++) {
		j = prof_job(j.exit / 10u + 10000u, 20u);
		ok = dtv_v3d_prof_add(&p, &j, PROF_50US);
	}
	check(ok && p.cl == 1000u, "job prof: 100 jobs a second wait for the 1,000: %u", p.cl);
}
#endif /* DTV_V3D_JOB_PROF */

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)

/* --------------------------------------------------------------------------
 * Scenario 12: The TFU job of a present (dtvfbgpu=1) and the table of its sources
 *
 * A source is a fake descriptor: a run of page numbers in the fake's RAM, which a test
 * can move or reuse, with a reference count the table must balance.  The fake does the
 * blit through the page table at the job's end (fake_tfu_blit), so a wrong address, a
 * wrong stride or a wrong size is a wrong frame or a violation, and a blit whose source
 * was not cleaned is caught by the fake's cache model (fake_tfu_blit reads only what was
 * cleaned: see 12f).
 * -------------------------------------------------------------------------- */

/* A fake IOSurface: npages pages from base_pfn and a reference count.  Its lines in the
 * cache model (g_fake_dirty) are shared with the fake's RAM, like the pages themselves. */
struct fake_surface {
	uint32_t base_pfn;
	uint32_t npages;
	uint32_t refs;
	bool     bad_pages;
	bool     freed;        /* the descriptor was freed: its address may be reused */
};

static uint64_t
fake_surface_phys(void *ctx, void *source, uint64_t offset, uint64_t *seg_len)
{
	struct fake_surface *fs = (struct fake_surface *)source;

	(void)ctx;
	if (fs->bad_pages || fs->freed) {
		*seg_len = 0u;
		return 0u;
	}
	*seg_len = (uint64_t)fs->npages * DTV_V3D_PAGE_SIZE - offset;
	return ((uint64_t)fs->base_pfn << DTV_V3D_PAGE_SHIFT) + offset;
}

static bool
fake_surface_pfns(void *ctx, void *source, uint32_t npages, uint32_t *pfns)
{
	struct fake_surface *fs = (struct fake_surface *)source;

	(void)ctx;
	if (npages != fs->npages || fs->bad_pages || fs->freed) {
		return false;
	}
	for (uint32_t i = 0u; i < npages; i++) {
		if (fs->base_pfn + i >= DTV_V3D_PTE_PFN_LIMIT) {
			return false;
		}
		pfns[i] = fs->base_pfn + i;
	}
	return true;
}

static void
fake_surface_retain(void *ctx, void *source)
{
	(void)ctx;
	((struct fake_surface *)source)->refs++;
}

#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
/* The sources released while the MMU of this one may still know their pages. */
static const struct dtv_v3d_hw *g_fake_source_hw;
static uint32_t g_fake_released_early;
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

static void
fake_surface_release(void *ctx, void *source)
{
	(void)ctx;
	((struct fake_surface *)source)->refs--;
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	if (g_fake_source_hw != NULL && g_fake_source_hw->flush_wanted) {
		g_fake_released_early++;
	}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
}

static uint32_t *g_fake_pages;     /* the page list the table is filling */
static uint32_t g_fake_pages_live; /* how many the table holds at once */

static uint32_t *
fake_surface_alloc_pages(void *ctx, uint32_t npages)
{
	(void)ctx;
	if (g_fake_pages != NULL) {
		check(false, "source table: a second page list while one is held");
		return NULL;
	}
	g_fake_pages_live++;
	g_fake_pages = (uint32_t *)calloc(npages, sizeof(uint32_t));
	return g_fake_pages;
}

static void
fake_surface_free_pages(void *ctx, uint32_t *pages, uint32_t npages)
{
	(void)ctx;
	(void)npages;
	if (pages != NULL) {
		if (pages != g_fake_pages) {
			check(false, "source table: a page list freed that it did not allocate");
		}
		free(pages);
		g_fake_pages = NULL;
		g_fake_pages_live--;
	}
}

/* The core's clean op, as the kernel's clean_dcache64 does: every 64-byte line over
 * [offset, offset + size) reaches RAM (the written words are already there: the test put
 * them in place; the stale copy is forgotten) and nothing else does.  Returns the bytes. */
static uint64_t
fake_surface_clean(void *ctx, void *source, uint64_t offset, uint64_t size)
{
	struct fake_surface *fs = (struct fake_surface *)source;
	uint64_t from = (uint64_t)(fs->base_pfn - FAKE_RAM_PFN) * DTV_V3D_PAGE_SIZE + offset;
	uint64_t to = from + size;

	(void)ctx;
	g_fake_cleans++;
	g_fake_clean_bytes += size;
	if (offset + size > (uint64_t)fs->npages * DTV_V3D_PAGE_SIZE) {
		check(false, "source table: a clean past the source (%llu + %llu > %llu)",
		    (unsigned long long)offset, (unsigned long long)size,
		    (unsigned long long)((uint64_t)fs->npages * DTV_V3D_PAGE_SIZE));
		return 0u;
	}
	for (uint64_t line = from / FAKE_CLINE; line * FAKE_CLINE < to; line++) {
		/* RAM now has what the cache wrote (g_fake_ram holds it): the stale copy is
		 * forgotten.  A line outside [from, to) stays dirty. */
		g_fake_dirty[line] = 0u;
	}
	return size;
}

static const struct dtv_v3d_source_ops g_fake_surface_ops = {
	fake_surface_phys,
	fake_surface_clean,
	fake_surface_pfns,
	fake_surface_retain,
	fake_surface_release,
	fake_surface_alloc_pages,
	fake_surface_free_pages,
};

/* What WindowServer writing a frame does: RAM keeps the old frame (g_fake_stale), the
 * new one is the cache's (g_fake_ram), and every line of the surface is dirty.  The GPU
 * will read the old frame from a dirty line until the core cleans it. */
static void
fake_surface_write(struct fake_surface *fs, uint32_t frame)
{
	uint64_t base = (uint64_t)(fs->base_pfn - FAKE_RAM_PFN) * DTV_V3D_PAGE_SIZE;

	for (uint32_t p = 0u; p < fs->npages; p++) {
		uint32_t *page = fake_ram_page(fs->base_pfn + p);

		if (page == NULL) {
			check(false, "test: surface page %u outside the fake's RAM", fs->base_pfn + p);
			return;
		}
		for (uint32_t i = 0u; i < DTV_V3D_PAGE_SIZE / 4u; i++) {
			g_fake_stale[(base + (uint64_t)p * DTV_V3D_PAGE_SIZE) / 4u + i] = page[i];
			page[i] = frame ^ (p << 16) ^ i;
		}
	}
	for (uint64_t line = base / FAKE_CLINE;
	    line * FAKE_CLINE < base + (uint64_t)fs->npages * DTV_V3D_PAGE_SIZE; line++) {
		g_fake_dirty[line] = 1u;
	}
}

/* What the processor's copy reads: the cache's copy (it shares the CPU's caches). */
static uint32_t
fake_cpu_word(struct fake_surface *fs, uint64_t off)
{
	return fake_ram_page(fs->base_pfn + (uint32_t)(off / DTV_V3D_PAGE_SIZE))
	    [(off % DTV_V3D_PAGE_SIZE) / 4u];
}

/* The frame in the console against a surface's, texel for texel (what the CPU wrote):
 * the surface's rows are src_stride bytes apart, the console's PRESENT_STRIDE. */
static uint32_t
fake_frame_mismatches_stride(struct fake_surface *fs, uint32_t fb_pfn, uint32_t src_stride)
{
	uint32_t bad = 0u;

	for (uint32_t y = 0u; y < PRESENT_HEIGHT; y++) {
		for (uint32_t x = 0u; x < PRESENT_WIDTH; x++) {
			uint64_t soff = (uint64_t)y * src_stride + 4u * x;
			uint64_t doff = (uint64_t)y * PRESENT_STRIDE + 4u * x;
			uint32_t *dp = fake_ram_page(fb_pfn + (uint32_t)(doff / DTV_V3D_PAGE_SIZE));

			if (dp[(doff % DTV_V3D_PAGE_SIZE) / 4u] != fake_cpu_word(fs, soff)) {
				bad++;
			}
		}
	}
	return bad;
}

static uint32_t
fake_frame_mismatches(struct fake_surface *fs, uint32_t fb_pfn)
{
	return fake_frame_mismatches_stride(fs, fb_pfn, PRESENT_STRIDE);
}

/* One present through the core, as DtvV3D::present() does it (without the locks: the
 * host has one thread): the source table, the clean, the blit. */
static int
fake_present(struct dtv_v3d_hw *hw, struct fake_surface *fs, uint32_t fb_gpu, bool *hit)
{
	return dtv_v3d_hw_present(hw, &g_fake_surface_ops, NULL, fs,
	    (uint64_t)fs->npages * DTV_V3D_PAGE_SIZE, 0u, PRESENT_STRIDE, PRESENT_WIDTH,
	    PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, hit, NULL, NULL, NULL);
}

static void
test_present_blit(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct fake_surface fb, s[5];
	uint32_t fb_gpu = 0u;
	bool hit = false;
	int rc;

	g_fake_stale = (uint32_t *)calloc((size_t)FAKE_RAM_PAGES * DTV_V3D_PAGE_SIZE / 4u,
	    sizeof(uint32_t));
	g_fake_cleans = 0u;
	g_fake_clean_bytes = 0u;
	g_fake_stale_reads = 0u;
	memset(g_fake_dirty, 0, sizeof(g_fake_dirty));
	memset(g_fake_ram, 0, sizeof(g_fake_ram));

	fake_gpu_init(&fg);
	fg.hw = &hw; /* the fake's blit reads the page table */
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "present (%s): start succeeds", mode);

	/* The console's frame: mapped once, as DtvV3D::start() maps it (the framebuffer BO). */
	memset(&fb, 0, sizeof(fb));
	/* At the top of the fake's window of RAM; its real address is 0x3f400000 on the board. */
	fb.base_pfn = FAKE_RAM_PFN + FAKE_RAM_PAGES - FAKE_FB_PAGES;
	fb.npages = FAKE_FB_PAGES;
	{
		uint32_t npages = 0u;

		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb, PRESENT_BYTES,
		    &fb_gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit && npages == FAKE_FB_PAGES && fb.refs == 1,
		    "present (%s): the console's frame is in the table, retained by it", mode);
	}
	check(hw.present_maps == 1u && hw.present_hits == 0u && hw.sources[0].in_use &&
	    hw.sources[0].source == &fb,
	    "present (%s): ... the table's first entry, one map and no hit", mode);

	/* --- 12a: One frame by the TFU: the registers, in order, with the blit's ICFG. --- */
	memset(s, 0, sizeof(s));
	s[0].base_pfn = FAKE_RAM_PFN;
	s[0].npages = FAKE_FB_PAGES;
	fake_surface_write(&s[0], 0x11111111u);
	fg.event_count = 0u;
	fg.tfu_blit = true;
	rc = fake_present(&hw, &s[0], fb_gpu, &hit);
	check(rc == DTV_V3D_OK && !hit, "present (%s): a frame copied by the TFU", mode);
	check(fg.tfu_blits == 1u && fg.tfu_faults == 0u, "present (%s): the blit ran, no violation",
	    mode);
	check(fg.tfu_iia != 0u && (fg.tfu_iia & 63u) == 0u && fg.tfu_iis == PRESENT_WIDTH,
	    "present (%s): IIA is the source's mapping, IIS its stride in texels (%u)", mode,
	    PRESENT_WIDTH);
	check(fg.tfu_ioa == fb_gpu && (fg.tfu_ioc >> DTV_V3D_TFU_IOC_STRIDE_SHIFT) == PRESENT_WIDTH,
	    "present (%s): IOA the console's frame, IOC its stride", mode);
	check(fg.tfu_ios == ((PRESENT_HEIGHT << 16) | PRESENT_WIDTH),
	    "present (%s): IOS is (height << 16) | width: 0x%08x", mode, fg.tfu_ios);
	check(fg.tfu_icfg == ((DTV_V3D_TFU_BLIT_OTYPE << DTV_V3D_TFU_ICFG_OTYPE_SHIFT) |
	    DTV_V3D_TFU_ICFG_IOC),
	    "present (%s): ICFG is the blit's (otype %u, IOC): 0x%08x", mode, DTV_V3D_TFU_BLIT_OTYPE,
	    fg.tfu_icfg);
	check(fg.tfu_ica == 0u && fg.tfu_iua == 0u && fg.tfu_coef[0] == 0u && fg.tfu_coef[1] == 0u &&
	    fg.tfu_coef[2] == 0u && fg.tfu_coef[3] == 0u,
	    "present (%s): ICA, IUA and the four coefficients are 0", mode);
	/* Linux's order (L/drivers/gpu/drm/v3d/v3d_sched.c:360-375), which is Malum's. */
	{
		const uint32_t order[] = {
			DTV_V3D_TFU_IIA, DTV_V3D_TFU_IIS, DTV_V3D_TFU_ICA, DTV_V3D_TFU_IUA,
			DTV_V3D_TFU_IOA, DTV_V3D_TFU_IOC, DTV_V3D_TFU_IOS, DTV_V3D_TFU_COEF0,
			DTV_V3D_TFU_COEF1, DTV_V3D_TFU_COEF2, DTV_V3D_TFU_COEF3, DTV_V3D_TFU_ICFG,
		};
		bool ok = true;
		int first = find_event(&fg, 0u, EVT_HUB_WR, DTV_V3D_TFU_IIA);

		/* From the job's first register (the map wrote the MMU's before it). */
		for (uint32_t i = 0u; i < sizeof(order) / sizeof(order[0]); i++) {
			ok = ok && first >= 0 && (uint32_t)first + i < fg.event_count &&
			    fg.events[first + i].kind == EVT_HUB_WR &&
			    fg.events[first + i].reg_or_tag == order[i];
		}
		check(ok, "present (%s): the registers written in Linux's order, ICFG last", mode);
	}
	check((fg.hub_int_sts & DTV_V3D_HUB_IRQ_TFUC) == 0u,
	    "present (%s): TFUC cleared after the job", mode);
	check(fake_frame_mismatches(&s[0], fb.base_pfn) == 0u,
	    "present (%s): the console holds the frame, texel for texel", mode);
	check(g_fake_stale_reads == 0u, "present (%s): the GPU read nothing stale", mode);

	/* --- 12b: The clean: the rows copied, from the first texel to the last, no more. --- */
	check(g_fake_cleans == 1u && g_fake_clean_bytes == PRESENT_BYTES,
	    "present (%s): one clean of the rows copied (%llu bytes)", mode,
	    (unsigned long long)g_fake_clean_bytes);
	for (uint64_t line = 0u; line < PRESENT_BYTES / FAKE_CLINE; line++) {
		if (g_fake_dirty[line] != 0u) {
			check(false, "present (%s): line %llu still dirty after the clean", mode,
			    (unsigned long long)line);
			break;
		}
	}
	/* A source wider than the frame (1920 texels in a 1984-texel row, as IOSurface aligns
	 * its rows): the padding of each row is neither read nor cleaned. */
	{
		uint32_t wide = 1984u * 4u;
		uint64_t need = (uint64_t)(PRESENT_HEIGHT - 1u) * wide + (uint64_t)PRESENT_WIDTH * 4u;
		uint64_t wide_bytes = 2093u * DTV_V3D_PAGE_SIZE; /* 1080 rows of 7936 bytes, in pages */
		uint64_t base = (uint64_t)FAKE_FB_PAGES * DTV_V3D_PAGE_SIZE;
		uint64_t dirty_lines = 0u;

		memset(&s[1], 0, sizeof(s[1]));
		s[1].base_pfn = FAKE_RAM_PFN + FAKE_FB_PAGES; /* right after the first surface */
		s[1].npages = 2093u;
		fake_surface_write(&s[1], 0x22222222u);
		g_fake_cleans = 0u;
		g_fake_clean_bytes = 0u;
		g_fake_stale_reads = 0u;
		fg.tfu_blits = 0u;
		rc = dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, &s[1], wide_bytes, 0u, wide,
		    PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL, NULL, NULL);
		check(rc == DTV_V3D_OK && !hit, "present (%s): a wider source copied", mode);
		check(g_fake_cleans == 1u && g_fake_clean_bytes == need,
		    "present (%s): the clean covers the rows copied and no padding (%llu bytes)", mode,
		    (unsigned long long)g_fake_clean_bytes);
		/* The clean is one range, from the first texel to the last: the rows' padding
		 * between them goes with it (a cache line cannot be skipped in a range), but
		 * nothing past the last texel of the last row is touched. */
		for (uint64_t line = base / FAKE_CLINE; line * FAKE_CLINE < base + wide_bytes;
		    line++) {
			dirty_lines += g_fake_dirty[line] != 0u;
		}
		check(dirty_lines == (wide_bytes - need) / FAKE_CLINE,
		    "present (%s): ... and only what lies past the last texel is still dirty (%llu)",
		    mode, (unsigned long long)dirty_lines);
		check(g_fake_stale_reads == 0u && fg.tfu_blits == 1u &&
		    fake_frame_mismatches_stride(&s[1], fb.base_pfn, wide) == 0u,
		    "present (%s): ... and the GPU read nothing stale", mode);
		/* A stride that runs past the source: refused before anything is cleaned. */
		fake_surface_write(&s[1], 0x24242424u);
		g_fake_cleans = 0u;
		fg.tfu_blits = 0u;
		rc = dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, &s[0], PRESENT_BYTES, 0u,
		    wide, PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL, NULL,
		    NULL);
		check(rc == DTV_V3D_ERR_INVAL && g_fake_cleans == 0u && fg.tfu_blits == 0u,
		    "present (%s): a stride past the source's end: INVAL, nothing cleaned or copied",
		    mode);
	}

	/* --- 12c: A timeout: the TFU's own reset, the GPU's state kept, the next job runs. --- */
	fake_surface_write(&s[0], 0x33333333u);
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	fg.tfu_hang = true;
	fg.tfu_rst_count = 0u;
	{
		uint64_t t0 = fg.now_us;
		uint32_t resets = (uint32_t)hw.reset_count;

		rc = fake_present(&hw, &s[0], fb_gpu, &hit);
		check(rc == DTV_V3D_ERR_TIMEOUT && fg.now_us - t0 >= 100000ULL,
		    "present (%s): a hung TFU: TIMEOUT after 100 ms", mode);
		check(fg.tfu_rst_count == 1u && (fg.tfu_cs & DTV_V3D_TFU_CS_TFURST) == 0u,
		    "present (%s): ... stopped by TFURST, which cleared", mode);
		check(hw.reset_count == resets && !hw.tfu_stuck && !hw.reset_wanted,
		    "present (%s): ... the GPU was not reset: the core's jobs are not disturbed",
		    mode);
		check(strstr(fg.log_buf, "present tfu timeout") != NULL,
		    "present (%s): ... logged", mode);
	}
	fg.tfu_hang = false;
	fg.tfu_blits = 0u;
	fake_surface_write(&s[0], 0x44444444u);
	rc = fake_present(&hw, &s[0], fb_gpu, &hit);
	check(rc == DTV_V3D_OK && hit && fg.tfu_blits == 1u &&
	    fake_frame_mismatches(&s[0], fb.base_pfn) == 0u,
	    "present (%s): ... and the next frame goes through", mode);

	/* --- 12d: An MMU violation on the TFU: stopped, placed, ERR_IO, no GPU reset. --- */
	fake_surface_write(&s[0], 0x55555555u);
	{
		uint32_t *pt = (uint32_t *)hw.pt.virt;
		uint32_t s0_page = 0u;
		uint32_t saved;

		for (uint32_t i = 0u; i < DTV_V3D_PRESENT_SOURCES; i++) {
			if (hw.sources[i].in_use && hw.sources[i].source == &s[0]) {
				s0_page = (hw.sources[i].gpu_offset >> DTV_V3D_PAGE_SHIFT) + FAKE_FB_PAGES / 2u;
			}
		}
		saved = pt[s0_page];
		/* The source's page in the middle of the frame loses its mapping: the TFU's read
		 * of it is a page-table-invalid violation. */
		pt[s0_page] = 0u;
		fg.log_len = 0u;
		fg.log_buf[0] = '\0';
		fg.tfu_blits = 0u;
		rc = fake_present(&hw, &s[0], fb_gpu, &hit);
		check(rc == DTV_V3D_ERR_IO && fg.tfu_faults == 1u && hw.tfu_vios == 1u,
		    "present (%s): a source page unmapped: IO, one violation counted", mode);
		check(strstr(fg.log_buf, "a present's TFU job") != NULL,
		    "present (%s): ... logged as the present's", mode);
		check(!hw.tfu_stuck && !hw.reset_wanted,
		    "present (%s): ... stopped by the TFU's reset, the GPU not reset", mode);
		check(fg.tfu_rst_count == 2u, "present (%s): ... by TFURST", mode);
		pt[s0_page] = saved;
	}
	dtv_v3d_hw_stop(&hw);
	free(g_fake_stale);
	g_fake_stale = NULL;
	check(fg.live_allocs == 0u, "present (%s): stop frees all allocations", mode);
}


/* The table of the sources: hit, miss, eviction, a descriptor freed and its address
 * reused with another length, a page that changed, pages the GPU cannot map.  The
 * console's frame takes one entry, as in the kernel, three surfaces three more, and one-page
 * surfaces, found once, what is left of it. */
static void
test_present_table(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	enum { FILLERS = DTV_V3D_PRESENT_SOURCES - 4u, SURFACES = DTV_V3D_PRESENT_SOURCES + 1u };
	struct fake_surface fb, s[4], filler[FILLERS];
	uint32_t fb_gpu = 0u, gpu = 0u, npages = 0u;
	bool hit = false;
	int rc;

	memset(g_fake_dirty, 0, sizeof(g_fake_dirty));
	memset(g_fake_ram, 0, sizeof(g_fake_ram));
	g_fake_stale = NULL;

	fake_gpu_init(&fg);
	fg.hw = &hw; /* the fake's blit reads the page table */
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "table (%s): start succeeds", mode);

	memset(&fb, 0, sizeof(fb));
	fb.base_pfn = FAKE_RAM_PFN;
	fb.npages = 16u;
	memset(s, 0, sizeof(s));
	for (uint32_t i = 0u; i < 4u; i++) {
		s[i].base_pfn = FAKE_RAM_PFN + 16u + 64u * i;
		s[i].npages = 64u;
	}
	memset(filler, 0, sizeof(filler));
	for (uint32_t i = 0u; i < FILLERS; i++) {
		filler[i].base_pfn = FAKE_RAM_PFN + 280u + 2u * i;
		filler[i].npages = 1u;
	}
#define SURFACE_BYTES(n) ((uint64_t)(n) * DTV_V3D_PAGE_SIZE)

	/* --- 12f: The frame, then three surfaces in turn: each mapped once, then hits. --- */
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb, SURFACE_BYTES(16u),
	    &fb_gpu, &npages, &hit);
	check(rc == DTV_V3D_OK && !hit && npages == 16u && fb.refs == 1 && fb_gpu != 0u,
	    "table (%s): the console's frame mapped, entry 0", mode);
	for (uint32_t round = 0u; round < 3u; round++) {
		for (uint32_t i = 0u; i < 3u; i++) {
			rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[i],
			    SURFACE_BYTES(64u), &gpu, &npages, &hit);
			check(rc == DTV_V3D_OK && hit == (round != 0u) && s[i].refs == 1u &&
			    npages == 64u,
			    "table (%s): round %u, surface %u: %s, held once", mode, round, i,
			    round == 0u ? "mapped" : "a hit");
			check(gpu == (uint32_t)hw.sources[i + 1u].gpu_offset,
			    "table (%s): ... entry %u", mode, i + 1u);
		}
	}
	check(hw.present_hits == 6u && hw.present_maps == 4u && hw.present_evictions == 0u &&
	    hw.present_changed == 0u && hw.present_refused == 0u,
	    "table (%s): 4 maps, 6 hits, nothing thrown out, moved or refused", mode);
	for (uint32_t i = 0u; i < FILLERS; i++) {
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &filler[i],
		    SURFACE_BYTES(1u), &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit && filler[i].refs == 1u && hw.present_evictions == 0u,
		    "table (%s): one page more, in entry %u", mode, i + 4u);
	}
	{
		uint32_t *pt = (uint32_t *)hw.pt.virt;
		uint32_t mapped = 0u;

		/* The table is full: 16 + 3 x 64 pages of PTEs and one a filler, the page behind each,
		 * and nothing else (the overflow BOs are elsewhere). */
		for (uint32_t p = 0u; p < DTV_V3D_PT_ENTRIES; p++) {
			mapped += (pt[p] & DTV_V3D_PTE_VALID) != 0u;
		}
		check(mapped == 16u + 3u * 64u + 4u + 2u * FILLERS +
		    DTV_V3D_OVERFLOW_COUNT * (DTV_V3D_OVERFLOW_PAGES + 1u),
		    "table (%s): the page table holds the table's pages and the overflow pool's",
		    mode);
	}

	/* --- 12g: A fourth surface: the table is full, the least recently found goes: the
	 * frame, found at clock 1 where the surfaces were found at 7, 8, 9 or later. --- */
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[3],
	    SURFACE_BYTES(64u), &gpu, &npages, &hit);
	check(rc == DTV_V3D_OK && !hit && s[3].refs == 1u, "table (%s): a fourth surface mapped",
	    mode);
	check(hw.present_evictions == 1u && fb.refs == 0u && s[3].refs == 1u,
	    "table (%s): the frame, the least recently found, is thrown out and released", mode);
	{
		uint32_t entries = 0u;
		bool frame_in = false, s3_in = false;

		for (uint32_t i = 0u; i < DTV_V3D_PRESENT_SOURCES; i++) {
			entries += hw.sources[i].in_use;
			frame_in = frame_in || (hw.sources[i].in_use && hw.sources[i].source == &fb);
			s3_in = s3_in || (hw.sources[i].in_use && hw.sources[i].source == &s[3]);
		}
		check(entries == DTV_V3D_PRESENT_SOURCES && !frame_in && s3_in,
		    "table (%s): ... the table is full again, with s[3] and without the frame", mode);
	}
	{
		uint32_t *pt = (uint32_t *)hw.pt.virt;
		uint32_t mapped = 0u;

		for (uint32_t p = 0u; p < DTV_V3D_PT_ENTRIES; p++) {
			mapped += (pt[p] & DTV_V3D_PTE_VALID) != 0u;
		}
		check(mapped == 4u * 65u + 2u * FILLERS +
		    DTV_V3D_OVERFLOW_COUNT * (DTV_V3D_OVERFLOW_PAGES + 1u),
		    "table (%s): ... its 16 pages are out of the page table", mode);
	}
	/* The frame again: mapped anew, and now s[0] (found at clock 7, the surfaces 8 and 9
	 * after it) is the least recently found. */
	{
		uint32_t frame_gpu = 0u;
		bool s0_in = false;

		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb,
		    SURFACE_BYTES(16u), &frame_gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit && fb.refs == 1u && hw.present_evictions == 2u,
		    "table (%s): the frame back in", mode);
		for (uint32_t i = 0u; i < DTV_V3D_PRESENT_SOURCES; i++) {
			s0_in = s0_in || (hw.sources[i].in_use && hw.sources[i].source == &s[0]);
		}
		check(s[0].refs == 0u && !s0_in && s[1].refs == 1u && s[2].refs == 1u &&
		    s[3].refs == 1u,
		    "table (%s): ... and s[0], the oldest of the three, out; the others kept", mode);
		fb_gpu = frame_gpu; /* the first-fit allocator hands the freed range back */
	}

	/* --- 12h: A descriptor freed and its address reused for another length.  Found by
	 * source AND length: the old entry is not the new memory's. --- */
	/* --- 12i: A page that changed under the same descriptor and length: mapped again. */
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[2],
	    SURFACE_BYTES(64u), &gpu, &npages, &hit);
	check(rc == DTV_V3D_OK && hit, "table (%s): s[2] found before its pages move", mode);
	s[2].base_pfn += 8u;
	{
		uint32_t moved = gpu;

		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[2],
		    SURFACE_BYTES(64u), &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit && hw.present_changed == 1u && s[2].refs == 1u,
		    "table (%s): its first page number changed: mapped again, counted, held once",
		    mode);
		{
			uint32_t *pt = (uint32_t *)hw.pt.virt;
			uint32_t pte = pt[(gpu >> DTV_V3D_PAGE_SHIFT)];

			check((pte & ~DTV_V3D_PTE_WRITEABLE) == (s[2].base_pfn | DTV_V3D_PTE_VALID),
			    "table (%s): ... the new mapping's first page is the new one", mode);
			check((pt[(moved >> DTV_V3D_PAGE_SHIFT)] & DTV_V3D_PTE_VALID) == 0u,
			    "table (%s): ... and the old one is gone", mode);
		}
		s[2].base_pfn -= 8u; /* put the surface back: it is mapped for the old pages */
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[2],
		    SURFACE_BYTES(64u), &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit && hw.present_changed == 2u && s[2].refs == 1u,
		    "table (%s): ... and back again the same way", mode);
	}

	/* --- 12h: A descriptor freed and its address reused for another length.  The key is
	 * the descriptor AND the length, and the entry under the old length is released: a
	 * table keyed by the pointer alone would take the new memory for the old. */
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[1],
	    SURFACE_BYTES(64u), &gpu, &npages, &hit);
	check(rc == DTV_V3D_OK && hit && s[1].refs == 1u, "table (%s): s[1] still in the table",
	    mode);
	s[1].npages = 32u; /* the same address, another memory */
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[1], SURFACE_BYTES(32u),
	    &gpu, &npages, &hit);
	check(rc == DTV_V3D_OK && !hit && npages == 32u && s[1].refs == 1u &&
	    hw.present_changed == 3u,
	    "table (%s): the same descriptor, another length: the old entry released, the new "
	    "mapped, held once", mode);
	{
		uint32_t entries = 0u;

		for (uint32_t i = 0u; i < DTV_V3D_PRESENT_SOURCES; i++) {
			entries += hw.sources[i].in_use;
			if (hw.sources[i].in_use && hw.sources[i].source == &s[1]) {
				check(hw.sources[i].npages == 32u,
				    "table (%s): ... its entry is the 32-page one", mode);
			}
		}
		check(entries == DTV_V3D_PRESENT_SOURCES, "table (%s): ... the table is still full",
		    mode);
	}

	/* --- 12j: Pages the GPU cannot map: refused, nothing retained, the table keeps the
	 * others. */
	{
		struct fake_surface bad;
		uint32_t maps = (uint32_t)hw.present_maps;

		memset(&bad, 0, sizeof(bad));
		bad.base_pfn = FAKE_RAM_PFN + 400u;
		bad.npages = 64u;
		bad.bad_pages = true;
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &bad, SURFACE_BYTES(64u),
		    &gpu, &npages, &hit);
		check(rc == DTV_V3D_ERR_NOMEM && bad.refs == 0u && hw.present_maps == maps &&
		    hw.present_refused == 1u,
		    "table (%s): a source the GPU cannot map: NOMEM, nothing retained", mode);
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &bad, 4000u, &gpu,
		    &npages, &hit);
		check(rc == DTV_V3D_ERR_INVAL, "table (%s): a length not in whole pages: INVAL", mode);
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb, SURFACE_BYTES(16u),
		    &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && hit, "table (%s): the frame is still found after it", mode);
	}
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	/* --- 12k: With the job queue an unmap leaves the flush to later; a source is released
	 * after it all the same: thrown out, with another length, or its pages moved. --- */
	{
		struct fake_surface *all[SURFACES] = {&fb, &s[0], &s[1], &s[2], &s[3]};
		uint32_t held = 0u;

		check(dtv_v3d_hw_flush_pending(&hw) == DTV_V3D_OK, "table (%s): nothing pending", mode);
		hw.defer_flush = true;
		g_fake_source_hw = &hw;
		g_fake_released_early = 0u;
		s[0].npages = 64u;
		for (uint32_t i = 0u; i < FILLERS; i++) {
			all[5u + i] = &filler[i];
		}
		for (uint32_t i = 0u; i < 2u * SURFACES; i++) {
			struct fake_surface *f = all[i % SURFACES];

			rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, f,
			    SURFACE_BYTES(f->npages), &gpu, &npages, &hit);
			check(rc == DTV_V3D_OK, "table (%s): deferred: source %u mapped", mode, i);
		}
		check(hw.present_evictions >= 2u + SURFACES, "table (%s): deferred: one goes for each", mode);
		s[3].npages = 32u;
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[3], SURFACE_BYTES(32u),
		    &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit, "table (%s): deferred: another length", mode);
		s[3].base_pfn += 8u;
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &s[3], SURFACE_BYTES(32u),
		    &gpu, &npages, &hit);
		check(rc == DTV_V3D_OK && !hit, "table (%s): deferred: its pages moved", mode);
		check(g_fake_released_early == 0u,
		    "table (%s): deferred: no source released before the flush (%u were)", mode,
		    g_fake_released_early);

		/* The MMU does not answer: the source thrown out stays held, and goes once it
		 * does. */
		fg.mmuc_stuck = true;
		for (uint32_t i = 0u; i < SURFACES; i++) {
			held += all[i]->refs;
		}
		rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb,
		    SURFACE_BYTES(16u), &gpu, &npages, &hit);
		for (uint32_t i = 0u; i < SURFACES; i++) {
			held -= all[i]->refs;
		}
		check(rc == DTV_V3D_ERR_TIMEOUT && held == 0u,
		    "table (%s): deferred: no flush, no release", mode);
		fg.mmuc_stuck = false;
		for (uint32_t i = 0u; i < SURFACES; i++) {
			rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, all[i],
			    SURFACE_BYTES(all[i]->npages), &gpu, &npages, &hit);
			check(rc == DTV_V3D_OK, "table (%s): ... source %u, once it answers", mode, i);
		}
		check(g_fake_released_early == 0u,
		    "table (%s): ... each released after the flush", mode);
	}
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
	dtv_v3d_hw_sources_release(&hw, &g_fake_surface_ops, NULL);
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	check(g_fake_released_early == 0u, "table (%s): release: after the flush", mode);
	g_fake_source_hw = NULL;
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */
	check(fb.refs == 0u && s[0].refs == 0u && s[1].refs == 0u && s[2].refs == 0u &&
	    s[3].refs == 0u,
	    "table (%s): release: every reference the table holds is given back", mode);
	check(!hw.sources[0].in_use && !hw.sources[1].in_use && !hw.sources[2].in_use &&
	    !hw.sources[3].in_use, "table (%s): ... and the table is empty", mode);

	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "table (%s): stop frees all allocations", mode);
}


/* The TFU beside a job of the core (dtvfbgpu=2), a TFU that does not come back from its
 * reset, and what a present refuses. */
static void
test_present_beside(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	struct fake_surface fb, s;
	struct dtv_v3d_tfu_blit blit;
	struct drm_v3d_submit_cl sub;
	uint32_t fb_gpu = 0u, npages = 0u;
	bool hit = false;
	bool may = false;
	int rc;

	memset(g_fake_dirty, 0, sizeof(g_fake_dirty));
	memset(g_fake_ram, 0, sizeof(g_fake_ram));
	g_fake_stale = (uint32_t *)calloc((size_t)FAKE_RAM_PAGES * DTV_V3D_PAGE_SIZE / 4u,
	    sizeof(uint32_t));
	g_fake_stale_reads = 0u;
	g_fake_cleans = 0u;

	fake_gpu_init(&fg);
	fg.hw = &hw; /* the fake's blit reads the page table */
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "beside (%s): start succeeds", mode);
	fg.tfu_blit = true;

	memset(&fb, 0, sizeof(fb));
	fb.base_pfn = FAKE_RAM_PFN + FAKE_RAM_PAGES - FAKE_FB_PAGES;
	fb.npages = FAKE_FB_PAGES;
	memset(&s, 0, sizeof(s));
	s.base_pfn = FAKE_RAM_PFN;
	s.npages = FAKE_FB_PAGES;
	rc = dtv_v3d_hw_present_source(&hw, &g_fake_surface_ops, NULL, &fb, PRESENT_BYTES, &fb_gpu,
	    &npages, &hit);
	check(rc == DTV_V3D_OK, "beside (%s): the console's frame mapped", mode);

	/* --- 12k: The MMU is as this driver left it: the TFU may run beside the core. --- */
	may = dtv_v3d_hw_tfu_may_run_beside_core(&hw);
	check(may, "beside (%s): the MMU programmed as this driver does: the TFU may run", mode);
	fg.mmu_pt_pa_base ^= 1u;
	check(!dtv_v3d_hw_tfu_may_run_beside_core(&hw),
	    "beside (%s): another page-table base: not now", mode);
	fg.mmu_pt_pa_base ^= 1u;
	fg.mmu_ctl &= ~DTV_V3D_MMU_CTL_PTI_ABORT;
	check(!dtv_v3d_hw_tfu_may_run_beside_core(&hw),
	    "beside (%s): the MMU answering a violation without an abort: not now", mode);
	fg.mmu_ctl |= DTV_V3D_MMU_CTL_PTI_ABORT;
	check(!dtv_v3d_hw_tfu_may_run_beside_core(NULL), "beside (%s): no hw answers no", mode);

	/* --- 12l: A render on the core, then the TFU's job while it runs: the frame is
	 * copied, the render ends as it would have, and the core's registers are not written
	 * by the present. --- */
	fake_surface_write(&s, 0x60606060u);
	memset(&sub, 0, sizeof(sub));
	sub.rcl_start = 0x00206000u;
	sub.rcl_end = 0x00206100u;
	fg.render_delay_polls = 2000u; /* long enough to be on the core through the present */
	fg.event_count = 0u;
	{
		uint32_t accesses = fg.v3d_access_count;
		uint32_t rfc = fg.rfc;
		uint32_t bfc = fg.bfc;
		size_t ev;

		/* Start the render as the core does, without waiting for it: the write of CT1QEA
		 * starts the job (L/drivers/gpu/drm/v3d/v3d_sched.c:325-326). */
		fake_write32(&fg, FAKE_BASE_CORE0, DTV_V3D_CLE_CT1QBA, sub.rcl_start);
		fake_write32(&fg, FAKE_BASE_CORE0, DTV_V3D_CLE_CT1QEA, sub.rcl_end);
		check(fg.render_running, "beside (%s): a render job is on the core", mode);

		fg.event_count = 0u;
		rc = fake_present(&hw, &s, fb_gpu, &hit);
		check(rc == DTV_V3D_OK && !hit && fg.tfu_blits == 1u,
		    "beside (%s): the TFU copied the frame while the render runs", mode);
		check(fake_frame_mismatches(&s, fb.base_pfn) == 0u && g_fake_stale_reads == 0u,
		    "beside (%s): ... the console holds the frame", mode);
		/* In the irq mode the fake ends every running job when the present's wait sleeps
		 * (its one-thread model of an interrupt): the render may then be done, correctly
		 * (one frame more, its status bit raised) -- never disturbed. */
		check(fg.rfc == rfc + (fg.render_running ? 0u : 1u) && fg.bfc == bfc,
		    "beside (%s): ... and the render untouched (%s)", mode,
		    fg.render_running ? "still on the core" : "ended by itself");
		/* Every register the present wrote is the hub's: none of the core's. */
		for (ev = 0u; ev < fg.event_count; ev++) {
			if (fg.events[ev].kind != EVT_HUB_WR) {
				check(false, "beside (%s): the present wrote a register outside the hub",
				    mode);
				break;
			}
		}
		check(ev == fg.event_count, "beside (%s): ... the present wrote the hub's registers only",
		    mode);
		check(fg.v3d_access_count > accesses, "beside (%s): ... and it did touch the GPU", mode);
		/* The render ends by itself, as it would have without the present. */
		fg.render_delay_polls = 0u;
		while (fg.render_running) {
			fake_read32(&fg, FAKE_BASE_CORE0, DTV_V3D_CORE_INT_STS);
		}
		check(fg.rfc == rfc + 1u, "beside (%s): the render then ends", mode);
	}

	/* --- 12m: A present asked for while the TFU is busy: refused, nothing written. --- */
	{
		uint32_t accesses = fg.v3d_access_count;

		fg.tfu_cs |= DTV_V3D_TFU_CS_BUSY;
		memset(&blit, 0, sizeof(blit));
		blit.src_gpu = fb_gpu;
		blit.src_stride_bytes = PRESENT_STRIDE;
		blit.dst_gpu = fb_gpu;
		blit.dst_stride_bytes = PRESENT_STRIDE;
		blit.width = 16u;
		blit.height = 16u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_IO &&
		    fg.v3d_access_count == accesses + 1u,
		    "beside (%s): the TFU busy: IO, and only TFU_CS read", mode);
		fg.tfu_cs &= ~DTV_V3D_TFU_CS_BUSY;
	}

	/* --- 12n: A TFU that does not come back from its reset: tfu_stuck, for the caller's
	 * reset of the GPU; the reset brings it back. --- */
	fg.tfu_hang = true;
	fg.tfu_reset_stuck = true;
	fg.log_len = 0u;
	fg.log_buf[0] = '\0';
	rc = fake_present(&hw, &s, fb_gpu, &hit);
	check(rc == DTV_V3D_ERR_TIMEOUT && hw.tfu_stuck,
	    "beside (%s): a TFU stuck in its reset: TIMEOUT, tfu_stuck for the caller", mode);
	check(strstr(fg.log_buf, "present tfu timeout") != NULL,
	    "beside (%s): ... logged", mode);
	fg.tfu_hang = false;
	fg.tfu_reset_stuck = false;
	fg.tfu_cs &= ~(DTV_V3D_TFU_CS_TFURST | DTV_V3D_TFU_CS_BUSY);
	fg.tfu_running = false;
	hw.tfu_stuck = false; /* the caller's dtv_v3d_hw_reset() is DtvV3D's to call */

	/* --- 12o: Bad arguments: refused before any register is touched. --- */
	{
		uint32_t accesses = fg.v3d_access_count;
		struct fake_surface small;

		memset(&blit, 0, sizeof(blit));
		blit.src_gpu = fb_gpu;
		blit.src_stride_bytes = PRESENT_STRIDE;
		blit.dst_gpu = fb_gpu;
		blit.dst_stride_bytes = PRESENT_STRIDE;
		blit.width = PRESENT_WIDTH;
		blit.height = PRESENT_HEIGHT;
		check(dtv_v3d_hw_tfu_present(NULL, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a blit with no hw: INVAL", mode);
		check(dtv_v3d_hw_tfu_present(&hw, NULL) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a blit of nothing: INVAL", mode);
		blit.src_gpu = 0u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a source at 0: INVAL", mode);
		blit.src_gpu = fb_gpu + 4u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a source not 64-byte aligned: INVAL", mode);
		blit.src_gpu = fb_gpu;
		blit.src_stride_bytes = PRESENT_STRIDE - 4u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a stride under the width: INVAL", mode);
		blit.src_stride_bytes = PRESENT_STRIDE + 1u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a stride not a multiple of 4: INVAL", mode);
		blit.src_stride_bytes = PRESENT_STRIDE;
		blit.width = 0u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a width of 0: INVAL", mode);
		blit.width = PRESENT_WIDTH;
		blit.height = DTV_V3D_TFU_MAX_DIM + 1u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a height past the TFU's 14 bits: INVAL", mode);
		blit.height = PRESENT_HEIGHT;
		hw.ver = 42u;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_UNSUPPORTED,
		    "beside (%s): a TFU of V3D 4.2: UNSUPPORTED", mode);
		hw.ver = 71u;
		hw.started = false;
		check(dtv_v3d_hw_tfu_present(&hw, &blit) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a GPU not started: INVAL", mode);
		hw.started = true;
		/* The whole present: an offset past the source, one not aligned, a NULL source. */
		check(dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, &s, PRESENT_BYTES, 64u,
		    PRESENT_STRIDE, PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL,
		    NULL, NULL) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a frame that runs past its source: INVAL", mode);
		check(dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, &s, PRESENT_BYTES, 4u,
		    PRESENT_STRIDE, PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL,
		    NULL, NULL) == DTV_V3D_ERR_INVAL,
		    "beside (%s): an offset not 64-byte aligned: INVAL", mode);
		check(dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, NULL, PRESENT_BYTES, 0u,
		    PRESENT_STRIDE, PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL,
		    NULL, NULL) == DTV_V3D_ERR_INVAL,
		    "beside (%s): no source: INVAL", mode);
		memset(&small, 0, sizeof(small));
		small.base_pfn = FAKE_RAM_PFN;
		small.npages = 4u;
		check(dtv_v3d_hw_present(&hw, &g_fake_surface_ops, NULL, &small, 4u * 4096u, 0u,
		    PRESENT_STRIDE, PRESENT_WIDTH, PRESENT_HEIGHT, fb_gpu, PRESENT_STRIDE, &hit, NULL,
		    NULL, NULL) == DTV_V3D_ERR_INVAL,
		    "beside (%s): a source smaller than the frame: INVAL", mode);
		check(fg.v3d_access_count == accesses, "beside (%s): ... no register touched", mode);
	}

	dtv_v3d_hw_sources_release(&hw, &g_fake_surface_ops, NULL);
	dtv_v3d_hw_stop(&hw);
	check(s.refs == 0u && fb.refs == 0u, "beside (%s): the table's references given back",
	    mode);
	free(g_fake_stale);
	g_fake_stale = NULL;
	check(fg.live_allocs == 0u, "beside (%s): stop frees all allocations", mode);
}

/* pmap_valid_page() of a machine with 4 GiB of RAM: pages of 16 KiB, then of 4 KiB. */
static bool
ram_of_4_gib(uint32_t page)
{
	return page < 0x40000u;
}

static bool
ram_of_4_gib_4k(uint32_t page)
{
	return page < 0x100000u;
}

/*
 * The decisions of an imported Apple IOSurface (dtvgpu_import=1): the bounds of
 * its geometry, the clean-before machine (first use, a seed moved by us, a seed
 * moved by somebody else), and the book of the surface ops (a call in progress,
 * a hold outstanding, ops taken back while one is held).
 */
static void
test_import_decisions(void)
{
	struct dtv_v3d_import imp;
	struct dtv_v3d_surface_book book;

	/* --- The bounds of a surface's geometry (dtv_v3d_surface_check) --- */
	check(dtv_v3d_surface_check(8294400u, 0u, 7680u, 1920u, 1080u) == DTV_V3D_OK,
	    "surface check: a 1920x1080 BGRA surface fits");
	check(dtv_v3d_surface_check(0u, 0u, 7680u, 1920u, 1080u) == DTV_V3D_ERR_NOMEM,
	    "surface check: an empty memory is refused");
	check(dtv_v3d_surface_check(DTV_V3D_SURFACE_MAX_BYTES, 0u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_OK,
	    "surface check: 256 MiB exactly is allowed");
	check(dtv_v3d_surface_check(DTV_V3D_SURFACE_MAX_BYTES + 4096u, 0u, 7680u, 1920u,
	    1080u) == DTV_V3D_ERR_NOMEM,
	    "surface check: past 256 MiB is refused");
	check(dtv_v3d_surface_check(8294400u, 0u, 7680u, 0u, 1080u) == DTV_V3D_ERR_INVAL,
	    "surface check: a zero width is refused");
	check(dtv_v3d_surface_check(8294400u, 0u, 7680u, 1920u, 0u) == DTV_V3D_ERR_INVAL,
	    "surface check: a zero height is refused");
	check(dtv_v3d_surface_check(8294400u, 0u, 0u, 1920u, 1080u) == DTV_V3D_ERR_INVAL,
	    "surface check: a zero stride is refused");
	check(dtv_v3d_surface_check(8294400u, 0u, 4u, 1920u, 1080u) == DTV_V3D_ERR_INVAL,
	    "surface check: a stride narrower than the row is refused");
	check(dtv_v3d_surface_check(8294400u, 64u, 7680u, 1920u, 1080u) == DTV_V3D_ERR_INVAL,
	    "surface check: a span past the memory is refused");
	check(dtv_v3d_surface_check(8294400u, UINT64_MAX - 100u, 7680u, 1920u, 1080u) ==
	    DTV_V3D_ERR_INVAL,
	    "surface check: offset + stride * height overflowing is refused");
	check(dtv_v3d_surface_check(UINT64_MAX, UINT64_MAX, 4u, 1u, 1u) == DTV_V3D_ERR_NOMEM,
	    "surface check: a huge length is refused before the span is computed");

	/* --- Whether the processor caches a surface: 4 GiB of RAM in the kernel's pages of
	 * 16 KiB, asked for the GPU's pages of 4 KiB --- */
	{
		uint32_t low[] = { 0x00010u, 0x00011u, 0x00012u, 0x00013u };
		uint32_t high[] = { 0xffffcu, 0xffffdu, 0xffffeu, 0xfffffu };
		uint32_t past[] = { 0xfffffu, 0x100000u };

		check(dtv_v3d_import_cached(low, 4u, 14u, ram_of_4_gib),
		    "import: memory in the first GiB is cached");
		check(dtv_v3d_import_cached(high, 4u, 14u, ram_of_4_gib),
		    "import: memory in the fourth GiB is cached too");
		check(!dtv_v3d_import_cached(past, 2u, 14u, ram_of_4_gib),
		    "import: one page that is no RAM, and the surface is not cached");
		check(dtv_v3d_import_cached(high, 4u, 12u, ram_of_4_gib_4k),
		    "import: with a kernel of 4 KiB pages the numbers are the same");
	}

	/* --- The clean-before machine (dtv_v3d_import_*) --- */
	dtv_v3d_import_open(&imp, 5u);
	check(dtv_v3d_import_clean_before(&imp), "import: the first use is cleaned before");
	dtv_v3d_import_cleaned(&imp);
	check(!dtv_v3d_import_clean_before(&imp), "import: cleaned once, not cleaned again");
	dtv_v3d_import_again(&imp, 5u);
	check(!dtv_v3d_import_clean_before(&imp), "import: a repeat import, same seed, no clean");
	dtv_v3d_import_job_ran(&imp);
	dtv_v3d_import_again(&imp, 6u);
	check(!dtv_v3d_import_clean_before(&imp),
	    "import: a seed moved after our own job is not cleaned (by us)");
	dtv_v3d_import_again(&imp, 7u);
	check(dtv_v3d_import_clean_before(&imp),
	    "import: a seed moved with no job since is cleaned (by them)");
	dtv_v3d_import_cleaned(&imp);
	dtv_v3d_import_job_ran(&imp);
	dtv_v3d_import_again(&imp, 7u);
	check(!dtv_v3d_import_clean_before(&imp), "import: an unmoved seed stays clean");
	dtv_v3d_import_open(&imp, 9u);
	check(dtv_v3d_import_clean_before(&imp), "import: a new hold starts dirty again");

	/* --- The book of the surface ops (dtv_v3d_surface_book_*) --- */
	memset(&book, 0, sizeof(book));
	check(dtv_v3d_surface_book_idle(&book), "book: idle with nothing held");
	dtv_v3d_surface_book_enter(&book);
	check(!dtv_v3d_surface_book_idle(&book), "book: a call in progress is not idle");
	dtv_v3d_surface_book_copy_done(&book, true);
	check(!dtv_v3d_surface_book_idle(&book), "book: a held surface is not idle");
	dtv_v3d_surface_book_drop_done(&book);
	check(dtv_v3d_surface_book_idle(&book), "book: dropped, idle again");
	dtv_v3d_surface_book_enter(&book);
	dtv_v3d_surface_book_copy_done(&book, false);
	check(dtv_v3d_surface_book_idle(&book), "book: a failed copy leaves no hold");
	/* Imported twice: two holds, each dropped exactly once. */
	dtv_v3d_surface_book_enter(&book);
	dtv_v3d_surface_book_copy_done(&book, true);
	dtv_v3d_surface_book_enter(&book);
	dtv_v3d_surface_book_copy_done(&book, true);
	check(!dtv_v3d_surface_book_idle(&book) && book.holds == 2u,
	    "book: imported twice, two holds outstanding");
	dtv_v3d_surface_book_drop_done(&book);
	check(!dtv_v3d_surface_book_idle(&book), "book: one drop, one hold still outstanding");
	dtv_v3d_surface_book_drop_done(&book);
	check(dtv_v3d_surface_book_idle(&book), "book: both dropped, the ops may be taken back");
}

/* --------------------------------------------------------------------------
 * As many mappings as there can be at once (0190): every handle of the BO table
 * and every source of the presents, then one mapping in two freed, which is the
 * most free ranges they can leave.
 * -------------------------------------------------------------------------- */
static void
test_bo_limits(void)
{
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	/* handle 0 is none; 1 is the framebuffer */
	const uint32_t count = DTV_V3D_MAX_BOS - 1u + DTV_V3D_PRESENT_SOURCES;
	uint32_t *offs = (uint32_t *)calloc(count, sizeof(uint32_t));
	uint32_t mapped = 0u, unmapped = 0u, reused = 0u, ranges;

	fake_gpu_init(&fg);
	check(offs != NULL, "BO limits: host scratch allocated");
	check(dtv_v3d_hw_start(&hw, &g_fake_ops, &fg, &g_fake_bases) == DTV_V3D_OK,
	    "BO limits: start succeeds");
	ranges = hw.va_range_count;

	for (uint32_t i = 0u; i < count; i++) {
		uint32_t pfn = 0x1000u + i;
		mapped += dtv_v3d_hw_map_bo(&hw, &pfn, 1u, &offs[i]) == DTV_V3D_OK;
	}
	check(mapped == count, "BO limits: every handle and every present source is mapped");

	for (uint32_t i = 0u; i < count; i += 2u) {
		unmapped += dtv_v3d_hw_unmap_bo(&hw, offs[i], 1u) == DTV_V3D_OK;
	}
	check(unmapped == (count + 1u) / 2u, "BO limits: one in two unmapped");
	check(hw.va_range_count > 1024u && hw.va_range_count <= DTV_V3D_VA_MAX_RANGES,
	    "BO limits: more free ranges than the old table held, all of them kept");
	check(strstr(fg.log_buf, "free-list full") == NULL, "BO limits: no range dropped");

	/* Every hole is found again, lowest first. */
	for (uint32_t i = 0u; i < count; i += 2u) {
		uint32_t pfn = 0x1000u + i, off = 0u;
		reused += dtv_v3d_hw_map_bo(&hw, &pfn, 1u, &off) == DTV_V3D_OK && off == offs[i];
	}
	check(reused == unmapped, "BO limits: every hole is reused, lowest first");

	for (uint32_t i = 0u; i < count; i++) {
		(void)dtv_v3d_hw_unmap_bo(&hw, offs[i], 1u);
	}
	check(hw.va_range_count == ranges, "BO limits: the address space is whole again");
	free(offs);
	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "BO limits: stop frees all allocations");
}

#if defined(DTV_V3D_OVERLAP)

/* --------------------------------------------------------------------------
 * Scenario 17: The bin of a job beside the render of the one before (dtvgpu_overlap=1)
 *
 * The registers here, and the sums of the profile; what two jobs at once may meet is
 * tests/dtv_v3d_overlap_host.c's, whose fake GPU has two threads.
 * -------------------------------------------------------------------------- */
struct overlap_next {
	struct dtv_v3d_hw *hw;
	const struct drm_v3d_submit_cl *args; /* NULL: there is none */
	uint32_t asked;
	int rc;
};

static void
overlap_bin_next(void *ctx)
{
	struct overlap_next *next = (struct overlap_next *)ctx;

	next->asked++;
	if (next->args != NULL) {
		next->rc = dtv_v3d_hw_bin_beside(next->hw, next->args);
		next->args = NULL;
	}
}

static void
test_overlap_core(const struct dtv_v3d_ops *ops, const char *mode)
{
	struct overlap_next next;
	struct drm_v3d_submit_cl sub[2];
	struct fake_gpu fg;
	struct dtv_v3d_hw hw;
	int rc;

	fake_gpu_init(&fg);
	fg.hw = &hw;
	rc = dtv_v3d_hw_start(&hw, ops, &fg, &g_fake_bases);
	check(rc == DTV_V3D_OK, "overlap (%s): start succeeds", mode);
	memset(sub, 0, sizeof(sub));
	for (uint32_t i = 0u; i < 2u; i++) {
		sub[i].bcl_start = 0x00200000u + (i << 16);
		sub[i].bcl_end   = sub[i].bcl_start + 0x100u;
		sub[i].rcl_start = sub[i].bcl_start + 0x1000u;
		sub[i].rcl_end   = sub[i].rcl_start + 0x100u;
		sub[i].qma       = 0x00300000u + (i << 16);
		sub[i].qms       = 0x00040000u;
		sub[i].qts       = 0x00340000u + (i << 16);
	}
	memset(&next, 0, sizeof(next));
	next.hw = &hw;
	next.args = &sub[1];
	dtv_v3d_hw_set_overlap(&hw, overlap_bin_next, &next);

	fg.event_count = 0u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub[0]);
	check(rc == DTV_V3D_OK && next.rc == DTV_V3D_OK && next.asked == 1u && fg.rfc == 1u &&
	    fg.ct1qba == sub[0].rcl_start && fg.ct0qba == sub[1].bcl_start,
	    "overlap (%s): the first job ends, the second's bin beside it", mode);

	/* The bin's registers are Linux's, after the start of the render. */
	const uint32_t bin[] = {
		DTV_V3D_PTB_BPOS, DTV_V3D_CORE_L2TCACTL, DTV_V3D_CORE_SLCACTL, DTV_V3D_CLE_CT0QMA,
		DTV_V3D_CLE_CT0QMS, DTV_V3D_CLE_CT0QTS, DTV_V3D_CLE_CT0QBA, DTV_V3D_CLE_CT0QEA,
	};
	int at = find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CLE_CT1QEA);
	bool ordered = at >= 0;
	for (uint32_t i = 0u; ordered && i < sizeof(bin) / sizeof(bin[0]); i++) {
		at = find_event(&fg, (uint32_t)(at + 1), EVT_CORE_WR, bin[i]);
		ordered = at >= 0;
	}
	check(ordered, "overlap (%s): the bin starts in Linux's order after the render", mode);
	check(find_event(&fg, (uint32_t)(at + 1), EVT_CORE_WR, DTV_V3D_CLE_CT1QEA) < 0,
	    "overlap (%s): and no other render before its own submission", mode);

	/* No other job comes between; its own submission starts nothing again but its render. */
	rc = dtv_v3d_hw_submit_cl(&hw, &sub[0]);
	check(rc == DTV_V3D_ERR_BUSY && fg.rfc == 1u, "overlap (%s): it is the next one", mode);
	fg.event_count = 0u;
	rc = dtv_v3d_hw_finish_cl(&hw, &sub[1]);
	check(rc == DTV_V3D_OK && fg.bfc == 2u && fg.rfc == 2u && fg.ct1qba == sub[1].rcl_start &&
	    find_event(&fg, 0u, EVT_CORE_WR, DTV_V3D_CLE_CT0QEA) < 0,
	    "overlap (%s): then its render, and one bin each", mode);

	dtv_v3d_hw_set_overlap(&hw, NULL, NULL);
	next.args = &sub[1];
	next.asked = 0u;
	rc = dtv_v3d_hw_submit_cl(&hw, &sub[0]);
	check(rc == DTV_V3D_OK && next.asked == 0u, "overlap (%s): off, nobody is asked", mode);
	dtv_v3d_hw_stop(&hw);
	check(fg.live_allocs == 0u, "overlap (%s): stop frees all allocations", mode);
}

/* The profile of a job whose bin began under the render of the one before: only what it had to
 * wait for is in its steps, and they still add up to its time. */
static void
test_overlap_prof_add(void)
{
	/* How long before the end of `before` the bin ends, or after it, in ticks. */
	static const int64_t ends[] = {-500, 0, 700};
	struct dtv_v3d_prof p;
	struct dtv_v3d_prof_job j;

	for (uint32_t i = 0u; i < 3u; i++) {
		uint64_t sum = 0u;

		memset(&p, 0, sizeof(p));
		j = prof_job(1000u, 20u);
		j.hw.beside = true;
		j.hw.starved = i == 2u;
		j.hw.under = 1300u;
		j.hw.bin.irq = (uint64_t)((int64_t)j.cleaned + ends[i]);
		j.hw.bin.start = j.hw.bin.irq - 2000u;
		j.hw.bin.done = j.hw.bin.irq + 60u;
		j.hw.render.start = j.cleaned + 1000u;
		j.hw.render.irq = j.hw.render.start + 80u;
		j.hw.render.done = j.hw.render.irq + 90u;
		j.after = j.hw.render.done + 100u;
		j.exit = j.after + 110u;
		(void)dtv_v3d_prof_add(&p, &j, PROF_50US);
		for (uint32_t step = 0u; step < DTV_V3D_PROF_STEPS; step++) {
			sum += p.ticks[step];
		}
		check(sum == j.exit - j.entry, "overlap: the steps add up, case %u", i);
		check(p.ticks[DTV_V3D_PROF_BIN] == (ends[i] > 0 ? (uint64_t)ends[i] : 0u) &&
		    p.beside == 1u && p.under_ticks == 1300u && p.starved == (i == 2u ? 1u : 0u),
		    "overlap: only the bin waited for is the job's, case %u", i);
	}
}
#endif /* DTV_V3D_OVERLAP */

#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "csd-trace") == 0) {
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
		csd_trace(&g_fake_ops, "polling");
		csd_trace(&g_fake_irq_ops, "irq");
		printf("%d checks, %d failed\n", g_checks, g_failed);
		return g_failed == 0 ? 0 : 1;
#else
		(void)argv;
		return 1;
#endif
	}
	test_abi_layouts();
	test_start_cold();
	test_start_warm();
	test_start_failures();
	test_bo_mmu();
	test_jobs();
	test_get_param();
	test_q57();
	test_tfu();
	test_irq_mode();
#if defined(DARWIN_TV_KEXT_ABI_MACOSX)
	test_fault_wait_and_reset(&g_fake_ops, "polling");
	test_fault_wait_and_reset(&g_fake_irq_ops, "irq");
	test_csd(&g_fake_ops, "polling");
	test_csd(&g_fake_irq_ops, "irq");
	test_csd_quick_poll(&g_fake_ops, "polling");
	test_csd_quick_poll(&g_fake_irq_ops, "irq");
#if defined(DTV_V3D_CSD_SLICE)
	test_csd_slice_rules();
	test_csd_slice_grids();
	test_csd_slice_dispatches(&g_fake_ops, "polling");
	test_csd_slice_dispatches(&g_fake_irq_ops, "irq");
#endif
#if defined(DTV_V3D_JOB_TIME)
	test_job_time_irq();
#if defined(DTV_V3D_JOB_PROF)
	test_job_prof_core();
	test_job_prof_add();
#endif /* DTV_V3D_JOB_PROF */
#endif
	test_present_blit(&g_fake_ops, "polling");
	test_present_blit(&g_fake_irq_ops, "irq");
	test_present_table(&g_fake_ops, "polling");
	test_present_beside(&g_fake_ops, "polling");
	test_present_beside(&g_fake_irq_ops, "irq");
	test_import_decisions();
	test_bo_limits();
#if defined(DTV_V3D_OVERLAP)
	test_overlap_core(&g_fake_ops, "polling");
	test_overlap_core(&g_fake_irq_ops, "irq");
	test_overlap_prof_add();
#endif
#endif

	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
