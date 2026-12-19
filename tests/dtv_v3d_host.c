/*
 * Host test harness and fake BCM2712 V3D 7.1 GPU for iokit/Kernel/arm/dtv_v3d_hw.c.
 *
 * Exercises power bring-up, firmware mailbox clock handling, SMS state machine,
 * hardware identification, 4 MiB MMU page tables and VA allocator, synchronous
 * bin+render / render-only / OOM / hang / MMU-fault jobs, GET_PARAM, and Q57
 * GIC pending-bit logging; in the macOS variant, the wait for a faulted job, the
 * reset, and compute dispatches (CSD) behind dtv_v3d_hw_set_csd().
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
#define MAX_ALLOCS 32u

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
	uint32_t bpoa_log[16];
	uint32_t bpos_log[16];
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
				fg->tmuwcf_polls = 1u;
				fg->tmuwcf_count++;
			} else if ((val & DTV_V3D_L2TCACTL_FLS) != 0u) {
				uint32_t flm = val & (3u << 1);
				if (flm == DTV_V3D_L2TCACTL_FLM_CLEAN) {
					fg->l2t_clean_polls = 1u;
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
				if (fg->overflow_supply_count < 16u) {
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
	if ((((fg->core_int_sts & ~fg->core_int_msk) != 0u) ||
	     ((fg->hub_int_sts & ~fg->hub_int_msk) != 0u)) &&
	    fg->hw != NULL) {
		fg->now_us += 50ULL;
		if (dtv_v3d_hw_irq(fg->hw) != 0u) {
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
	check(DTV_V3D_SEL_SUBMIT_CSD == 9 && DTV_V3D_SEL_COUNT == 10,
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
	check(fg.mmuc_flush_count == flushes_before + 1u &&
	    fg.mmu_tlb_clear_count == tlbs_before + 1u,
	    "BO A map flushed MMUC and cleared TLB");

	uint32_t pfns_b[5] = { 0x40000u, 0x40001u, 0x40002u, 0x40003u, 0x40004u };
	uint32_t off_b = 0u;
	rc = dtv_v3d_hw_map_bo(&hw, pfns_b, 5u, &off_b);
	check(rc == DTV_V3D_OK && off_b == off_a + 3u * DTV_V3D_PAGE_SIZE,
	    "BO B placed immediately after BO A");

	/* Unmap BO A and check zeroing + flush. */
	flushes_before = fg.mmuc_flush_count;
	tlbs_before = fg.mmu_tlb_clear_count;
	rc = dtv_v3d_hw_unmap_bo(&hw, off_a, 3u);
	check(rc == DTV_V3D_OK, "BO A unmap succeeds");
	check(pt[pg_a + 0] == 0u && pt[pg_a + 1] == 0u && pt[pg_a + 2] == 0u,
	    "BO A PTEs zeroed after unmap");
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

	uint32_t used_by_overflow = DTV_V3D_OVERFLOW_COUNT * DTV_V3D_OVERFLOW_PAGES;
	uint32_t total_free = (DTV_V3D_PT_ENTRIES - 1u) - used_by_overflow;
	uint32_t chunk_offs[5];
	uint32_t chunk_lens[5];
	uint32_t nchunks = 0u;
	while (total_free > 0u) {
		uint32_t n = (total_free > chunk_pages) ? chunk_pages : total_free;
		rc = dtv_v3d_hw_map_bo(&hw, big_pfns, n, &chunk_offs[nchunks]);
		if (rc != DTV_V3D_OK) {
			break;
		}
		chunk_lens[nchunks] = n;
		nchunks++;
		total_free -= n;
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

	/* 5d: Binner OOM exhaustion (5 > 4 overflow BOs). */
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
#endif /* DARWIN_TV_KEXT_ABI_MACOSX */

int
main(void)
{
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
#endif

	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
