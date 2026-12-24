/*
 * Host verification of > 4 GiB physical addressing (8 GB and 16 GB Raspberry Pi 5)
 * across every DMA-capable driver core, quota scaler, and board-revision decoder.
 *
 * Built and run by tests/test_ram8.py under AddressSanitizer and UndefinedBehaviorSanitizer.
 * Each driver core is fed physical addresses above 4 GiB — including 0x1_2345_4000,
 * 0x1_ffff_c000 and 0x3_ffff_c000 (with the BCM2712 PCIe inbound offset 0x10_0000_0000
 * for PCIe masters) — and an independent hardware decoder reads back the raw register
 * words, descriptor words, page table entries, display list words, control block fields,
 * or PRP entries that the silicon would fetch.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_fw_mbox.h"
#include "dtv_gem.h"
#include "dtv_hdmiaudio.h"
#include "dtv_hevc.h"
#include "dtv_hevc_session.h"
#include "dtv_hvs.h"
#include "dtv_nvme.h"
#include "dtv_nvme_pci.h"
#include "dtv_pcie_brcm.h"
#include "dtv_sysinfo.h"
#include "dtv_v3d_hw.h"
#include "dtv_v3d_quota.h"
#include "dtv_xhci.h"
#include "gpu_memory.h"

/* Representative > 4 GiB physical addresses (16 KiB aligned, spanning 4..8 and 12..16 GiB). */
#define PA_A 0x123454000ULL
#define PA_B 0x1ffffc000ULL
#define PA_C 0x3ffffc000ULL
#define PCIE_DMA_OFF 0x1000000000ULL

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

static void noop_log(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void noop_log(void *ctx, const char *fmt, ...)
{
	(void)ctx;
	(void)fmt;
}

static void noop_vlog(void *ctx, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
static void noop_vlog(void *ctx, const char *fmt, va_list ap)
{
	(void)ctx;
	(void)fmt;
	(void)ap;
}

/* ============================================================================
 * 1. V3D 7.1 GPU MMU (iokit/Kernel/arm/dtv_v3d_hw.c)
 * ============================================================================ */

#define V3D_B_HUB ((uintptr_t)0x10000u)
#define V3D_B_CORE0 ((uintptr_t)0x20000u)
#define V3D_B_SMS ((uintptr_t)0x30000u)
#define V3D_B_PM ((uintptr_t)0x40000u)
#define V3D_B_MBOX ((uintptr_t)0x50000u)
#define V3D_B_GICD ((uintptr_t)0x60000u)

struct fake_v3d {
	uint32_t hub[0x1400u / 4u];
	uint32_t core0[0x1000u / 4u];
	uint64_t now_us;
	volatile uint32_t *mbox_buf;
	uint64_t mbox_phys;
	uint32_t mbox_reply;
	bool mbox_has_reply;
	bool saw_mbox_under_1g;
	uint32_t high_alloc_idx;
};

static uint32_t v3d_rd32(void *ctx, uintptr_t base, uint32_t off)
{
	struct fake_v3d *f = ctx;

	if (base == V3D_B_PM) {
		if (off == DTV_PM_GRAFX) {
			return DTV_PM_POWUP | DTV_PM_ISPOW | DTV_PM_MEMREP | DTV_PM_ISFUNC;
		}
		if (off == DTV_PM_GRAFX_2712) {
			return DTV_PM_V3DRSTN;
		}
		return 0u;
	}
	if (base == V3D_B_MBOX) {
		if (off == DTV_MBOX_WRT_STA) {
			return 0u;
		}
		if (off == DTV_MBOX_RD_STA) {
			return f->mbox_has_reply ? 0u : DTV_MBOX_STA_EMPTY;
		}
		if (off == DTV_MBOX_RD) {
			f->mbox_has_reply = false;
			return f->mbox_reply;
		}
		return 0u;
	}
	if (base == V3D_B_SMS) {
		return 0u; /* state IDLE */
	}
	if (base == V3D_B_HUB) {
		if (off == DTV_V3D_HUB_UIFCFG) {
			return 0x45u;
		}
		if (off == DTV_V3D_HUB_IDENT0) {
			return 0x42554856u;
		}
		if (off == DTV_V3D_HUB_IDENT1) {
			return 0x00081117u; /* V3D 7.1, 1 core, TFU */
		}
		if (off == DTV_V3D_HUB_IDENT2) {
			return 0x00001900u; /* WITH_MMU */
		}
		if (off == DTV_V3D_HUB_IDENT3) {
			return 0x00020a10u; /* IPREV=10 */
		}
		if (off == DTV_V3D_MMU_DEBUG_INFO) {
			return 0x20804664u; /* BCM2712 silicon: 36-bit PA/VA */
		}
		if (off < sizeof(f->hub)) {
			return f->hub[off / 4u];
		}
		return 0u;
	}
	if (base == V3D_B_CORE0) {
		if (off == DTV_V3D_CORE_IDENT0) {
			return 0x07443356u;
		}
		if (off == DTV_V3D_CORE_IDENT1) {
			return 0x81001431u;
		}
		if (off == DTV_V3D_CORE_IDENT2) {
			return 0xc0078101u;
		}
		if (off < sizeof(f->core0)) {
			return f->core0[off / 4u];
		}
		return 0u;
	}
	return 0u;
}

static void v3d_wr32(void *ctx, uintptr_t base, uint32_t off, uint32_t val)
{
	struct fake_v3d *f = ctx;

	if (base == V3D_B_MBOX && off == DTV_MBOX_WRT && f->mbox_buf != NULL) {
		uint32_t tag = f->mbox_buf[2];

		f->mbox_buf[1] = DTV_FW_STATUS_OK;
		if (tag == DTV_FW_TAG_GET_CLK_STATE || tag == DTV_FW_TAG_SET_CLK_STATE) {
			f->mbox_buf[6] = DTV_FW_CLK_STATE_ON;
		} else if (tag == DTV_FW_TAG_GET_CLK_RATE) {
			f->mbox_buf[6] = 500000000u;
		} else if (tag == DTV_FW_TAG_GET_CLK_MEASURED) {
			f->mbox_buf[6] = 1150000000u;
		}
		f->mbox_reply = val;
		f->mbox_has_reply = true;
		return;
	}
	if (base == V3D_B_HUB && off < sizeof(f->hub)) {
		if (off == DTV_V3D_MMUC_CTL) {
			val &= ~(DTV_V3D_MMUC_FLUSH | DTV_V3D_MMUC_FLUSHING);
		} else if (off == DTV_V3D_MMU_CTL) {
			val &= ~(DTV_V3D_MMU_CTL_TLB_CLR | DTV_V3D_MMU_CTL_TLB_CLRING);
		}
		f->hub[off / 4u] = val;
		return;
	}
	if (base == V3D_B_CORE0 && off < sizeof(f->core0)) {
		f->core0[off / 4u] = val;
	}
}

static void v3d_delay_us(void *ctx, uint32_t us)
{
	struct fake_v3d *f = ctx;
	f->now_us += us;
}

static uint64_t v3d_now_us(void *ctx)
{
	struct fake_v3d *f = ctx;
	return f->now_us;
}

static void v3d_barrier(void *ctx)
{
	(void)ctx;
}

static int v3d_alloc_contig(void *ctx, size_t size, size_t align, uint64_t phys_mask, bool uncached,
			    struct dtv_v3d_contig *out)
{
	struct fake_v3d *f = ctx;
	void *p;
	uint64_t phys;

	(void)align;
	(void)uncached;
	p = calloc(1u, size);
	if (p == NULL) {
		return DTV_V3D_ERR_NOMEM;
	}
	if (phys_mask != 0u && phys_mask <= 0x3fffffffULL) {
		phys = 0x03800000ULL;
		f->mbox_buf = (volatile uint32_t *)p;
		f->mbox_phys = phys;
		f->saw_mbox_under_1g = true;
	} else {
		uint32_t idx = f->high_alloc_idx++;

		if (idx == 0u) {
			phys = PA_A; /* 4 MiB page table */
		} else if (idx == 1u) {
			phys = PA_B; /* 4 KiB scratch/illegal page */
		} else {
			phys = 0x3f0000000ULL + (uint64_t)(idx - 2u) * 0x40000ULL;
		}
	}
	out->virt = p;
	out->phys = phys;
	out->size = size;
	out->opaque = p;
	return DTV_V3D_OK;
}

static void v3d_free_contig(void *ctx, struct dtv_v3d_contig *buf)
{
	struct fake_v3d *f = ctx;

	if (buf->virt == (void *)f->mbox_buf) {
		f->mbox_buf = NULL;
	}
	free(buf->virt);
	memset(buf, 0, sizeof(*buf));
}

static void test_v3d_mmu_above_4g(void)
{
	struct fake_v3d f;
	struct dtv_v3d_hw *hw = calloc(1u, sizeof(*hw));
	struct dtv_v3d_ops ops;
	struct dtv_v3d_bases bases;
	const uint64_t test_pas[3] = {PA_A, PA_B, PA_C};
	uint32_t pfns[3];
	uint32_t gpu_off = 0u;
	uint32_t bad_pfn = 1u << 28;
	uint32_t raw_pt_base;
	uint32_t raw_illegal;
	uint32_t *pt;
	uint32_t i;

	CHECK(hw != NULL);
	if (hw == NULL) {
		return;
	}
	memset(&f, 0, sizeof(f));
	memset(&ops, 0, sizeof(ops));
	ops.read32 = v3d_rd32;
	ops.write32 = v3d_wr32;
	ops.delay_us = v3d_delay_us;
	ops.now_us = v3d_now_us;
	ops.alloc_contig = v3d_alloc_contig;
	ops.free_contig = v3d_free_contig;
	ops.log = noop_log;
	ops.barrier = v3d_barrier;

	bases.hub = V3D_B_HUB;
	bases.core0 = V3D_B_CORE0;
	bases.sms = V3D_B_SMS;
	bases.pm = V3D_B_PM;
	bases.mbox = V3D_B_MBOX;
	bases.gicd = V3D_B_GICD;

	CHECK(dtv_v3d_hw_start(hw, &ops, &f, &bases) == DTV_V3D_OK);
	CHECK(f.saw_mbox_under_1g);

	/* Independent V3D 7.1 MMU register decoder: PT_PA_BASE (0x1204) and ILLEGAL_ADDR (0x1230)
	 * store 4 KiB page frame numbers (PA >> 12); ILLEGAL_ADDR bit 31 enables redirection. */
	raw_pt_base = f.hub[0x1204u / 4u];
	CHECK(((uint64_t)raw_pt_base << 12) == PA_A);
	raw_illegal = f.hub[0x1230u / 4u];
	CHECK((raw_illegal & (1u << 31)) != 0u);
	CHECK(((uint64_t)(raw_illegal & 0x7fffffffu) << 12) == PA_B);

	for (i = 0u; i < 3u; i++) {
		pfns[i] = (uint32_t)(test_pas[i] >> 12);
	}
	CHECK(dtv_v3d_hw_map_bo(hw, pfns, 3u, &gpu_off) == DTV_V3D_OK);
	CHECK(gpu_off != 0u && (gpu_off & 0xfffu) == 0u);

	/* Independent V3D 7.1 PTE decoder: bits [27:0] = 4 KiB PFN, bit 28 = VALID, bit 29 = WR. */
	pt = (uint32_t *)hw->pt.virt;
	for (i = 0u; i < 3u; i++) {
		uint32_t pte = pt[(gpu_off >> 12) + i];
		uint64_t decoded_pa = ((uint64_t)(pte & 0x0fffffffu)) << 12;

		CHECK((pte & (1u << 28)) != 0u);
		CHECK((pte & (1u << 29)) != 0u);
		CHECK(decoded_pa == test_pas[i]);
	}

	/* PFN at 1 TiB (2^28) exceeds the 28-bit PTE PFN field and must be refused. */
	CHECK(dtv_v3d_hw_map_bo(hw, &bad_pfn, 1u, &gpu_off) != DTV_V3D_OK);

	CHECK(dtv_v3d_hw_unmap_bo(hw, gpu_off, 3u) == DTV_V3D_OK);
	dtv_v3d_hw_stop(hw);
	free(hw);
}

/* ============================================================================
 * 2. BCM2712 PCIe 2 RC Inbound Windows (iokit/Kernel/arm/dtv_pcie_brcm.c)
 * ============================================================================ */

struct fake_rc {
	uint32_t regs[0x10000u / 4u];
	uint32_t writes;
};

static uint32_t rc_rd32(void *ctx, uint32_t off)
{
	struct fake_rc *r = ctx;
	return off < sizeof(r->regs) ? r->regs[off / 4u] : 0u;
}

static void rc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_rc *r = ctx;
	r->writes++;
	if (off < sizeof(r->regs)) {
		r->regs[off / 4u] = val;
	}
}

/* Independent BCM2712 RC inbound-BAR decoder (raw register offsets from R/pcie-brcmstb.c). */
static bool indep_rc_translate(const uint32_t *regs, uint64_t cpu_pa, uint64_t *pcie_out)
{
	uint32_t misc = regs[0x4008u / 4u];
	uint32_t scb0_code = (misc >> 27) & 0x1fu;
	uint64_t scb0_bytes;
	uint32_t bar;

	if ((misc & (1u << 12)) == 0u || scb0_code == 0u || scb0_code > 0x15u) {
		return false;
	}
	scb0_bytes = 1ULL << (scb0_code + 15u);
	if (cpu_pa >= scb0_bytes) {
		return false;
	}
	for (bar = 1u; bar <= 10u; bar++) {
		uint32_t cfg_off = bar <= 3u ? (0x402cu + 8u * (bar - 1u))
					     : (0x40d4u + 8u * (bar - 4u));
		uint32_t rmp_off = bar <= 3u ? (0x40acu + 8u * (bar - 1u))
					     : (0x410cu + 8u * (bar - 4u));
		uint32_t blo = regs[cfg_off / 4u];
		uint32_t bhi = regs[(cfg_off + 4u) / 4u];
		uint32_t rlo = regs[rmp_off / 4u];
		uint32_t rhi = regs[(rmp_off + 4u) / 4u];
		uint8_t code = (uint8_t)(blo & 0x1fu);
		uint64_t size = 0u;
		uint64_t pcie_base;
		uint64_t cpu_base;

		if (code >= 0x1cu && code <= 0x1fu) {
			size = 1ULL << ((code - 0x1cu) + 12u);
		} else if (code >= 0x01u && code <= 0x15u) {
			size = 1ULL << (code + 15u);
		}
		if (size == 0u || (rlo & 1u) == 0u) {
			continue;
		}
		pcie_base = ((uint64_t)bhi << 32) | (uint64_t)(blo & ~0xfffu);
		cpu_base = ((uint64_t)rhi << 32) | (uint64_t)(rlo & ~0xfffu);
		if (cpu_pa >= cpu_base && cpu_pa - cpu_base < size) {
			*pcie_out = pcie_base + (cpu_pa - cpu_base);
			return true;
		}
	}
	return false;
}

static void test_pcie2_inbound_above_4g(void)
{
	struct fake_rc rc;
	struct dtv_pcie_brcm_ops ops = {rc_rd32, rc_wr32};
	struct dtv_pcie_brcm_in_win wins[DTV_BRCM_NUM_IN_WINS];
	bool changed = false;
	uint64_t pcie_addr = 0u;

	/* Scenario A: firmware already left 64 GiB RC_BAR2 (0x15) + SCB0_SIZE=0x15 + BAR3 MSI-X. */
	memset(&rc, 0, sizeof(rc));
	rc.regs[0x0004u / 4u] = 0x00100006u; /* MEM + Bus Master */
	rc.regs[0x4008u / 4u] = (0x15u << 27) | (1u << 12);
	/* BAR2: 64 GiB @ PCIe 0x10_0000_0000 -> CPU 0x0 */
	rc.regs[0x4034u / 4u] = 0x00000015u;
	rc.regs[0x4038u / 4u] = 0x00000010u;
	rc.regs[0x40b4u / 4u] = 0x00000001u;
	rc.regs[0x40b8u / 4u] = 0x00000000u;
	/* BAR3: 4 KiB MSI-X @ PCIe 0xff_fffff000 -> CPU 0x10_00130000 */
	rc.regs[0x403cu / 4u] = 0xfffff01cu;
	rc.regs[0x4040u / 4u] = 0x000000ffu;
	rc.regs[0x40bcu / 4u] = 0x00130001u;
	rc.regs[0x40c0u / 4u] = 0x00000010u;
	rc.writes = 0u;

	CHECK(dtv_pcie_brcm_read_inbound_wins(&ops, &rc, wins) == DTV_PCIE_BRCM_OK);
	CHECK(dtv_pcie_brcm_ensure_inbound_ram(&ops, &rc, 0x400000000ULL, wins, &changed) ==
	      DTV_PCIE_BRCM_OK);
	CHECK(!changed);
	CHECK(rc.writes == 0u);
	CHECK(indep_rc_translate(rc.regs, PA_A, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_A);
	CHECK(indep_rc_translate(rc.regs, PA_B, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_B);
	CHECK(indep_rc_translate(rc.regs, PA_C, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_C);

	/* Scenario B: firmware left a 4 GiB RC_BAR2 (code 0x11) and SCB0_SIZE=0x11 (4 GiB). */
	rc.regs[0x4008u / 4u] = (0x11u << 27) | (1u << 12);
	rc.regs[0x4034u / 4u] = 0x00000011u;
	rc.writes = 0u;
	CHECK(dtv_pcie_brcm_read_inbound_wins(&ops, &rc, wins) == DTV_PCIE_BRCM_OK);
	CHECK(dtv_pcie_brcm_ensure_inbound_ram(&ops, &rc, 0x200000000ULL, wins, &changed) ==
	      DTV_PCIE_BRCM_OK);
	CHECK(changed);
	CHECK((rc.regs[0x4034u / 4u] & 0x1fu) == 0x15u); /* widened in place to 64 GiB */
	CHECK(((rc.regs[0x4008u / 4u] >> 27) & 0x1fu) >= 19u);
	/* BAR3 MSI-X untouched. */
	CHECK(rc.regs[0x403cu / 4u] == 0xfffff01cu && rc.regs[0x40c0u / 4u] == 0x00000010u);
	CHECK(indep_rc_translate(rc.regs, PA_A, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_A);
	CHECK(indep_rc_translate(rc.regs, PA_B, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_B);
	CHECK(indep_rc_translate(rc.regs, PA_C, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_C);

	/* Scenario C: conflicting split RAM BARs (BAR1 & BAR2 with different offsets) + BAR3 MSI-X.
	 * ensure_inbound_ram must replace the split RAM BARs with BAR4 64 GiB @ 0x10_0000_0000
	 * and leave BAR3 MSI-X untouched. */
	memset(&rc, 0, sizeof(rc));
	rc.regs[0x4008u / 4u] = (0x11u << 27); /* SCB_ACCESS_EN initially off */
	/* BAR1: 4 GiB @ 0x10_0000_0000 -> CPU 0 */
	rc.regs[0x402cu / 4u] = 0x00000011u;
	rc.regs[0x4030u / 4u] = 0x00000010u;
	rc.regs[0x40acu / 4u] = 0x00000001u;
	/* BAR2: 4 GiB @ 0x20_0000_0000 -> CPU 0x1_0000_0000 */
	rc.regs[0x4034u / 4u] = 0x00000011u;
	rc.regs[0x4038u / 4u] = 0x00000020u;
	rc.regs[0x40b4u / 4u] = 0x00000001u;
	rc.regs[0x40b8u / 4u] = 0x00000001u;
	/* BAR3: MSI-X */
	rc.regs[0x403cu / 4u] = 0xfffff01cu;
	rc.regs[0x4040u / 4u] = 0x000000ffu;
	rc.regs[0x40bcu / 4u] = 0x00130001u;
	rc.regs[0x40c0u / 4u] = 0x00000010u;

	CHECK(dtv_pcie_brcm_read_inbound_wins(&ops, &rc, wins) == DTV_PCIE_BRCM_OK);
	CHECK(dtv_pcie_brcm_ensure_inbound_ram(&ops, &rc, 0x400000000ULL, wins, &changed) ==
	      DTV_PCIE_BRCM_OK);
	CHECK(changed);
	CHECK((rc.regs[0x0004u / 4u] & 6u) == 6u);
	CHECK((rc.regs[0x402cu / 4u] & 0x1fu) == 0u); /* BAR1 cleared */
	CHECK((rc.regs[0x4034u / 4u] & 0x1fu) == 0u); /* BAR2 cleared */
	CHECK(rc.regs[0x403cu / 4u] == 0xfffff01cu);  /* BAR3 MSI-X kept */
	CHECK(rc.regs[0x40d4u / 4u] == 0x00000015u && rc.regs[0x40d8u / 4u] == 0x00000010u);
	CHECK(rc.regs[0x410cu / 4u] == 0x00000001u && rc.regs[0x4110u / 4u] == 0x00000000u);
	CHECK(indep_rc_translate(rc.regs, PA_A, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_A);
	CHECK(indep_rc_translate(rc.regs, PA_B, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_B);
	CHECK(indep_rc_translate(rc.regs, PA_C, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_C);
}

/* ============================================================================
 * 3. BCM2712 PCIe 1 RC Inbound Window (iokit/Kernel/arm/dtv_nvme_pci.c)
 * ============================================================================ */

struct fake_pcie1 {
	uint32_t rc[0x10000u / 4u];
	uint64_t now_us;
	bool perst_released;
	uint64_t ep_bar0;
	bool ep_sizing;
	uint32_t ep_cmd;
};

static uint32_t p1_rc_rd32(void *ctx, uint32_t off)
{
	struct fake_pcie1 *f = ctx;

	if (off >= DTV_BRCM_EXT_CFG_DATA && off < DTV_BRCM_EXT_CFG_DATA + 0x1000u) {
		uint32_t reg = off - DTV_BRCM_EXT_CFG_DATA;

		if (reg == DTV_PCI_CFG_ID) {
			return 0xa808144du;
		}
		if (reg == DTV_PCI_CFG_CLASS_REV) {
			return DTV_NVME_PCI_CLASS_NVME << 8;
		}
		if (reg == DTV_PCI_CFG_CMD_STS) {
			return f->ep_cmd;
		}
		if (reg == DTV_PCI_CFG_BAR0) {
			uint64_t v = f->ep_sizing ? ~0x3fffULL : f->ep_bar0;
			return (uint32_t)v | 4u; /* 64-bit BAR */
		}
		if (reg == DTV_PCI_CFG_BAR0 + 4u) {
			uint64_t v = f->ep_sizing ? (~0x3fffULL >> 32) : (f->ep_bar0 >> 32);
			return (uint32_t)v;
		}
		return 0u;
	}
	if (off == DTV_NVME_PCI_MDIO_WR_DATA) {
		return f->rc[off / 4u] & ~0x80000000u;
	}
	return off < sizeof(f->rc) ? f->rc[off / 4u] : 0u;
}

static void p1_rc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_pcie1 *f = ctx;

	if (off >= DTV_BRCM_EXT_CFG_DATA && off < DTV_BRCM_EXT_CFG_DATA + 0x1000u) {
		uint32_t reg = off - DTV_BRCM_EXT_CFG_DATA;

		if (reg == DTV_PCI_CFG_CMD_STS) {
			f->ep_cmd = val & 0xffffu;
		} else if (reg == DTV_PCI_CFG_BAR0) {
			if (val == 0xffffffffu) {
				f->ep_sizing = true;
			} else {
				f->ep_sizing = false;
				f->ep_bar0 = (f->ep_bar0 & 0xffffffff00000000ULL) | (val & ~0xfu);
			}
		} else if (reg == DTV_PCI_CFG_BAR0 + 4u) {
			if (val == 0xffffffffu) {
				f->ep_sizing = true;
			} else {
				f->ep_sizing = false;
				f->ep_bar0 = (f->ep_bar0 & 0xffffffffULL) | ((uint64_t)val << 32);
			}
		}
		return;
	}
	if (off == DTV_BRCM_PCIE_CTRL && (val & DTV_NVME_PCI_CTRL_PERSTB) != 0u) {
		f->perst_released = true;
		f->rc[DTV_BRCM_PCIE_STATUS / 4u] |=
		    DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP;
		f->rc[(DTV_NVME_PCI_CAP_REGS + 0x10u) / 4u] |= 0x00120000u; /* gen 2 x1 */
	}
	if (off < sizeof(f->rc)) {
		f->rc[off / 4u] = val;
	}
}

static uint16_t p1_rc_rd16(void *ctx, uint32_t off)
{
	uint32_t w = p1_rc_rd32(ctx, off & ~3u);
	return (uint16_t)((off & 2u) != 0u ? (w >> 16) : w);
}

static void p1_rc_wr16(void *ctx, uint32_t off, uint16_t val)
{
	uint32_t aligned = off & ~3u;
	uint32_t w = p1_rc_rd32(ctx, aligned);

	if ((off & 2u) != 0u) {
		w = (w & 0x0000ffffu) | ((uint32_t)val << 16);
	} else {
		w = (w & 0xffff0000u) | val;
	}
	p1_rc_wr32(ctx, aligned, w);
}

static void p1_rst_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	(void)off;
	(void)val;
}

static uint32_t p1_rescal_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	(void)off;
	return 0x100u;
}

static void p1_rescal_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	(void)off;
	(void)val;
}

static uint32_t p1_rc2_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	(void)off;
	return DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP;
}

static void p1_delay_us(void *ctx, uint32_t us)
{
	struct fake_pcie1 *f = ctx;
	f->now_us += us;
}

static void p1_sleep_ms(void *ctx, uint32_t ms)
{
	struct fake_pcie1 *f = ctx;
	f->now_us += (uint64_t)ms * 1000u;
}

static uint64_t p1_now_us(void *ctx)
{
	struct fake_pcie1 *f = ctx;
	return f->now_us;
}

static void test_pcie1_nvme_inbound_above_4g(void)
{
	struct fake_pcie1 f;
	struct dtv_nvme_pci_ops ops;
	struct dtv_nvme_pci_dev dev;
	uint64_t pcie_addr = 0u;

	memset(&f, 0, sizeof(f));
	memset(&ops, 0, sizeof(ops));
	memset(&dev, 0, sizeof(dev));
	f.rc[DTV_BRCM_PCIE_STATUS / 4u] = DTV_NVME_PCI_STATUS_RC_MODE;

	ops.rc_rd32 = p1_rc_rd32;
	ops.rc_wr32 = p1_rc_wr32;
	ops.rc_rd16 = p1_rc_rd16;
	ops.rc_wr16 = p1_rc_wr16;
	ops.rst_wr32 = p1_rst_wr32;
	ops.rescal_rd32 = p1_rescal_rd32;
	ops.rescal_wr32 = p1_rescal_wr32;
	ops.rc2_rd32 = p1_rc2_rd32;
	ops.delay_us = p1_delay_us;
	ops.sleep_ms = p1_sleep_ms;
	ops.now_us = p1_now_us;
	ops.log = noop_log;

	CHECK(dtv_nvme_pci_brcm(&ops, &f, &dev) == DTV_NVME_PCI_OK);
	CHECK(dev.dma_offset == PCIE_DMA_OFF);

	/* Independent decoder checks SCB0_SIZE >= 16 GiB and BAR4 64 GiB @ 0x10_0000_0000 -> 0. */
	CHECK(((f.rc[0x4008u / 4u] >> 27) & 0x1fu) >= 19u);
	CHECK(indep_rc_translate(f.rc, PA_A, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_A);
	CHECK(indep_rc_translate(f.rc, PA_B, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_B);
	CHECK(indep_rc_translate(f.rc, PA_C, &pcie_addr) && pcie_addr == PCIE_DMA_OFF + PA_C);
}

/* ============================================================================
 * 4. xHCI Controller (iokit/Kernel/arm/dtv_xhci.c)
 * ============================================================================ */

#define XHCI_OP 0x20u
#define XHCI_RT 0x1000u
#define XHCI_DB 0x2000u

struct fake_xhci_buf {
	void *va;
	uint64_t bus;
	size_t size;
};

struct fake_xhci {
	uint32_t regs[0x3000u / 4u];
	bool ac64;
	uint64_t now_us;
	struct fake_xhci_buf bufs[16];
	uint32_t nbufs;
	uint32_t alloc_idx;
	bool saw_noop;
	uint64_t noop_cmd_bus;
};

static void *xhci_find_va(const struct fake_xhci *f, uint64_t bus)
{
	uint32_t i;

	for (i = 0u; i < f->nbufs; i++) {
		if (f->bufs[i].va != NULL && bus >= f->bufs[i].bus &&
		    bus < f->bufs[i].bus + f->bufs[i].size) {
			return (uint8_t *)f->bufs[i].va + (bus - f->bufs[i].bus);
		}
	}
	return NULL;
}

static uint32_t xhci_rd32(void *ctx, uint32_t off)
{
	struct fake_xhci *f = ctx;

	if (off == DTV_XHCI_CAPLENGTH) {
		return (0x0110u << 16) | XHCI_OP;
	}
	if (off == DTV_XHCI_HCSPARAMS1) {
		return (4u << 24) | 32u;
	}
	if (off == DTV_XHCI_HCSPARAMS2) {
		return 2u << 27; /* 2 scratchpad buffers */
	}
	if (off == DTV_XHCI_HCCPARAMS1) {
		return (f->ac64 ? DTV_XHCI_HCC1_AC64 : 0u) | DTV_XHCI_HCC1_CSZ;
	}
	if (off == DTV_XHCI_DBOFF) {
		return XHCI_DB;
	}
	if (off == DTV_XHCI_RTSOFF) {
		return XHCI_RT;
	}
	if (off == XHCI_OP + DTV_XHCI_PAGESIZE) {
		return 1u; /* 4 KiB */
	}
	if (off < sizeof(f->regs)) {
		return f->regs[off / 4u];
	}
	return 0u;
}

static void xhci_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_xhci *f = ctx;

	if (off == XHCI_OP + DTV_XHCI_USBCMD) {
		if ((val & DTV_XHCI_CMD_HCRST) != 0u) {
			val &= ~DTV_XHCI_CMD_HCRST;
			f->regs[(XHCI_OP + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
		}
		if ((val & DTV_XHCI_CMD_RS) != 0u) {
			f->regs[(XHCI_OP + DTV_XHCI_USBSTS) / 4u] &= ~DTV_XHCI_STS_HCH;
		} else {
			f->regs[(XHCI_OP + DTV_XHCI_USBSTS) / 4u] |= DTV_XHCI_STS_HCH;
		}
		f->regs[off / 4u] = val;
		return;
	}
	if (off == XHCI_DB) {
		/* Host controller doorbell 0: fetch Command Ring TRB 0 via 64-bit CRCR and post
		 * a Command Completion Event via 64-bit ERSTBA -> ERST[0].base. */
		uint64_t crcr =
		    ((uint64_t)f->regs[(XHCI_OP + DTV_XHCI_CRCR_HI) / 4u] << 32) |
		    (uint64_t)(f->regs[(XHCI_OP + DTV_XHCI_CRCR_LO) / 4u] & ~0x3fu);
		uint64_t erstba =
		    ((uint64_t)f->regs[(XHCI_RT + DTV_XHCI_IR0 + DTV_XHCI_ERSTBA_HI) / 4u] << 32) |
		    (uint64_t)f->regs[(XHCI_RT + DTV_XHCI_IR0 + DTV_XHCI_ERSTBA_LO) / 4u];
		uint32_t *cmd = xhci_find_va(f, crcr);
		uint64_t *erst = xhci_find_va(f, erstba);

		if (cmd != NULL && erst != NULL && ((cmd[3] >> 10) & 0x3fu) == 23u) {
			uint32_t *evt = xhci_find_va(f, erst[0]);

			f->saw_noop = true;
			f->noop_cmd_bus = crcr;
			if (evt != NULL) {
				evt[0] = (uint32_t)(crcr & 0xffffffffu);
				evt[1] = (uint32_t)(crcr >> 32);
				evt[2] = 1u << 24; /* CC = Success */
				evt[3] = (33u << 10) | 1u; /* Command Completion, cycle=1 */
			}
		}
		return;
	}
	if (off < sizeof(f->regs)) {
		f->regs[off / 4u] = val;
	}
}

static void *xhci_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	/* Order matches alloc_all() in dtv_xhci.c: dcbaa, sp_array, sp_bufs, event, erst,
	 * cmd, in_ctx, out_ctx, ep0, ctrl. */
	static const uint64_t addrs[10] = {
	    PCIE_DMA_OFF + PA_A,	     /* 0: DCBAA */
	    PCIE_DMA_OFF + PA_A + 0x4000ULL, /* 1: scratchpad array */
	    PCIE_DMA_OFF + PA_B,	     /* 2: scratchpad buffers (2 * 4 KiB) */
	    PCIE_DMA_OFF + PA_C,	     /* 3: event ring */
	    PCIE_DMA_OFF + 0x3ffff4000ULL,   /* 4: ERST */
	    PCIE_DMA_OFF + 0x3ffff0000ULL,   /* 5: command ring */
	    PCIE_DMA_OFF + 0x180000000ULL,   /* 6: in_ctx */
	    PCIE_DMA_OFF + 0x180004000ULL,   /* 7: out_ctx */
	    PCIE_DMA_OFF + 0x280000000ULL,   /* 8: ep0 */
	    PCIE_DMA_OFF + 0x280004000ULL,   /* 9: ctrl */
	};
	struct fake_xhci *f = ctx;
	void *va;
	uint64_t b;

	(void)align;
	if (f->nbufs >= 16u || f->alloc_idx >= 10u) {
		return NULL;
	}
	va = calloc(1u, size);
	if (va == NULL) {
		return NULL;
	}
	b = addrs[f->alloc_idx++];
	f->bufs[f->nbufs].va = va;
	f->bufs[f->nbufs].bus = b;
	f->bufs[f->nbufs].size = size;
	f->nbufs++;
	*bus = b;
	return va;
}

static void xhci_dma_free(void *ctx, void *va, size_t size)
{
	struct fake_xhci *f = ctx;
	uint32_t i;

	(void)size;
	for (i = 0u; i < f->nbufs; i++) {
		if (f->bufs[i].va == va) {
			f->bufs[i].va = NULL;
			break;
		}
	}
	free(va);
}

static void xhci_dma_sync(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void xhci_delay_us(void *ctx, uint32_t us)
{
	struct fake_xhci *f = ctx;
	f->now_us += us;
}

static uint64_t xhci_now_us(void *ctx)
{
	struct fake_xhci *f = ctx;
	return f->now_us;
}

static void test_xhci_above_4g(void)
{
	struct fake_xhci f;
	struct dtv_xhci *x = calloc(1u, sizeof(*x));
	struct dtv_xhci_ops ops;
	uint64_t dcbaap;
	uint64_t crcr;
	uint64_t erstba;
	uint64_t erdp;
	uint64_t *dcbaa_raw;
	uint64_t *sp_arr_raw;
	uint64_t *erst_raw;
	uint32_t *link_trb;

	CHECK(x != NULL);
	if (x == NULL) {
		return;
	}
	memset(&f, 0, sizeof(f));
	memset(&ops, 0, sizeof(ops));
	f.ac64 = true;
	f.regs[(XHCI_OP + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;

	ops.rd32 = xhci_rd32;
	ops.wr32 = xhci_wr32;
	ops.dma_alloc = xhci_dma_alloc;
	ops.dma_free = xhci_dma_free;
	ops.dma_to_device = xhci_dma_sync;
	ops.dma_from_device = xhci_dma_sync;
	ops.delay_us = xhci_delay_us;
	ops.now_us = xhci_now_us;
	ops.log = noop_log;

	CHECK(dtv_xhci_start(x, &ops, &f, false) == DTV_XHCI_OK);
	CHECK(dtv_xhci_noop(x) == DTV_XHCI_OK);
	CHECK(f.saw_noop);

	/* Independent xHCI 64-bit register and descriptor decoder (xHCI 1.2 §5.4-5.5, §6.4-6.5). */
	dcbaap = ((uint64_t)f.regs[(XHCI_OP + 0x34u) / 4u] << 32) |
		 (uint64_t)f.regs[(XHCI_OP + 0x30u) / 4u];
	CHECK(dcbaap == PCIE_DMA_OFF + PA_A);

	dcbaa_raw = xhci_find_va(&f, dcbaap);
	CHECK(dcbaa_raw != NULL && dcbaa_raw[0] == PCIE_DMA_OFF + PA_A + 0x4000ULL);
	sp_arr_raw = dcbaa_raw != NULL ? xhci_find_va(&f, dcbaa_raw[0]) : NULL;
	CHECK(sp_arr_raw != NULL && sp_arr_raw[0] == PCIE_DMA_OFF + PA_B);
	CHECK(sp_arr_raw != NULL && sp_arr_raw[1] == PCIE_DMA_OFF + PA_B + 0x1000ULL);

	crcr = ((uint64_t)f.regs[(XHCI_OP + 0x1cu) / 4u] << 32) |
	       (uint64_t)(f.regs[(XHCI_OP + 0x18u) / 4u] & ~0x3fu);
	CHECK(crcr == PCIE_DMA_OFF + 0x3ffff0000ULL);
	link_trb = xhci_find_va(&f, crcr);
	CHECK(link_trb != NULL &&
	      ((((uint64_t)link_trb[4u * (DTV_XHCI_CMD_TRBS - 1u) + 1u] << 32) |
		link_trb[4u * (DTV_XHCI_CMD_TRBS - 1u)]) == crcr));

	erstba = ((uint64_t)f.regs[(XHCI_RT + 0x20u + 0x14u) / 4u] << 32) |
		 (uint64_t)f.regs[(XHCI_RT + 0x20u + 0x10u) / 4u];
	CHECK(erstba == PCIE_DMA_OFF + 0x3ffff4000ULL);
	erst_raw = xhci_find_va(&f, erstba);
	CHECK(erst_raw != NULL && erst_raw[0] == PCIE_DMA_OFF + PA_C);

	erdp = ((uint64_t)f.regs[(XHCI_RT + 0x20u + 0x1cu) / 4u] << 32) |
	       (uint64_t)(f.regs[(XHCI_RT + 0x20u + 0x18u) / 4u] & ~0xfu);
	CHECK(erdp == PCIE_DMA_OFF + PA_C + 16u);

	dtv_xhci_stop(x);

	/* Without AC64, xHCI must reject any > 4 GiB bus address. */
	memset(&f, 0, sizeof(f));
	memset(x, 0, sizeof(*x));
	f.ac64 = false;
	f.regs[(XHCI_OP + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
	CHECK(dtv_xhci_start(x, &ops, &f, false) == DTV_XHCI_ENOMEM);
	free(x);
}

/* ============================================================================
 * 5. NVMe Controller Core (kexts/DtvGraphics/dtv_nvme.c)
 * ============================================================================ */

struct fake_nvme_buf {
	void *va;
	uint64_t bus;
	size_t size;
};

struct fake_nvme {
	uint32_t regs[0x4000u / 4u];
	uint64_t now_us;
	struct fake_nvme_buf bufs[16];
	uint32_t nbufs;
	uint32_t alloc_idx;
	uint32_t admin_sq_head;
	uint32_t admin_cq_tail;
	uint32_t admin_cq_phase;
	uint32_t io_sq_head;
	uint32_t io_cq_tail;
	uint32_t io_cq_phase;
	uint64_t io_sq_bus;
	uint64_t io_cq_bus;
	uint64_t id_ctrl_prp1;
	uint64_t id_ns_prp1;
	uint64_t read_prp1;
	uint64_t read_prp2;
	uint64_t read_prp_list[2];
};

static void *nvme_find_va(const struct fake_nvme *f, uint64_t bus)
{
	uint32_t i;

	for (i = 0u; i < f->nbufs; i++) {
		if (f->bufs[i].va != NULL && bus >= f->bufs[i].bus &&
		    bus < f->bufs[i].bus + f->bufs[i].size) {
			return (uint8_t *)f->bufs[i].va + (bus - f->bufs[i].bus);
		}
	}
	return NULL;
}

static uint64_t rd_le64(const uint8_t *p)
{
	uint64_t v = 0u;
	uint32_t i;

	for (i = 0u; i < 8u; i++) {
		v |= (uint64_t)p[i] << (8u * i);
	}
	return v;
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static void wr_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)(v >> 24);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
	wr_le32(p, (uint32_t)(v & 0xffffffffu));
	wr_le32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t nvme_rd32(void *ctx, uint32_t off)
{
	struct fake_nvme *f = ctx;

	if (off == DTV_NVME_CAP) {
		return 63u | (10u << 24); /* MQES=63, TO=10 */
	}
	if (off == DTV_NVME_CAP + 4u) {
		return 1u << 5; /* CSS_NVM (bit 37) */
	}
	if (off == DTV_NVME_VS) {
		return 0x00010400u; /* NVMe 1.4 */
	}
	return off < sizeof(f->regs) ? f->regs[off / 4u] : 0u;
}

static void nvme_post_cqe(uint8_t *cq_base, uint32_t *tail, uint32_t *phase, uint32_t entries,
			  uint16_t sq_head, uint16_t sq_id, uint16_t cid)
{
	uint8_t *cqe = cq_base + (*tail) * 16u;

	memset(cqe, 0, 16u);
	wr_le16(cqe + 8u, sq_head);
	wr_le16(cqe + 10u, sq_id);
	wr_le16(cqe + 12u, cid);
	wr_le16(cqe + 14u, (uint16_t)(*phase & 1u)); /* SC=0, SCT=0, phase */
	(*tail)++;
	if (*tail >= entries) {
		*tail = 0u;
		*phase ^= 1u;
	}
}

static void nvme_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_nvme *f = ctx;

	if (off == DTV_NVME_CC) {
		f->regs[off / 4u] = val;
		if ((val & DTV_NVME_CC_EN) != 0u) {
			f->regs[DTV_NVME_CSTS / 4u] = DTV_NVME_CSTS_RDY;
		} else {
			f->regs[DTV_NVME_CSTS / 4u] = 0u;
		}
		return;
	}
	if (off == DTV_NVME_DBS) {
		/* Admin SQ tail doorbell. */
		uint64_t asq = ((uint64_t)f->regs[(DTV_NVME_ASQ + 4u) / 4u] << 32) |
			       f->regs[DTV_NVME_ASQ / 4u];
		uint64_t acq = ((uint64_t)f->regs[(DTV_NVME_ACQ + 4u) / 4u] << 32) |
			       f->regs[DTV_NVME_ACQ / 4u];
		uint8_t *asq_va = nvme_find_va(f, asq);
		uint8_t *acq_va = nvme_find_va(f, acq);

		while (f->admin_sq_head != val && asq_va != NULL && acq_va != NULL) {
			const uint8_t *sqe = asq_va + f->admin_sq_head * 64u;
			uint8_t opc = sqe[0];
			uint16_t cid = rd_le16(sqe + 2u);
			uint64_t prp1 = rd_le64(sqe + 24u);
			uint32_t cdw10 = rd_le32(sqe + 40u);

			if (opc == DTV_NVME_OPC_IDENTIFY) {
				uint8_t *dst = nvme_find_va(f, prp1);

				if (dst != NULL) {
					memset(dst, 0, 4096u);
					if ((cdw10 & 0xffu) == DTV_NVME_CNS_CTRL) {
						f->id_ctrl_prp1 = prp1;
						dst[DTV_NVME_ID_CTRL_MDTS] = 5u;
						dst[DTV_NVME_ID_CTRL_SQES] = 0x66u;
						dst[DTV_NVME_ID_CTRL_CQES] = 0x44u;
						wr_le32(dst + DTV_NVME_ID_CTRL_NN, 1u);
					} else {
						f->id_ns_prp1 = prp1;
						wr_le64(dst + DTV_NVME_ID_NS_NSZE, 65536u);
						wr_le32(dst + DTV_NVME_ID_NS_LBAF, 9u << 16);
					}
				}
			} else if (opc == DTV_NVME_OPC_CREATE_IO_CQ) {
				f->io_cq_bus = prp1;
			} else if (opc == DTV_NVME_OPC_CREATE_IO_SQ) {
				f->io_sq_bus = prp1;
			}
			f->admin_sq_head = (f->admin_sq_head + 1u) % DTV_NVME_ADMIN_ENTRIES;
			nvme_post_cqe(acq_va, &f->admin_cq_tail, &f->admin_cq_phase,
				      DTV_NVME_ADMIN_ENTRIES, (uint16_t)f->admin_sq_head, 0u, cid);
		}
		return;
	}
	if (off == DTV_NVME_DBS + 8u) {
		/* I/O SQ 1 tail doorbell (stride = 4 -> SQ1 is at +8). */
		uint8_t *sq_va = nvme_find_va(f, f->io_sq_bus);
		uint8_t *cq_va = nvme_find_va(f, f->io_cq_bus);

		while (f->io_sq_head != val && sq_va != NULL && cq_va != NULL) {
			const uint8_t *sqe = sq_va + f->io_sq_head * 64u;
			uint16_t cid = rd_le16(sqe + 2u);
			uint64_t prp1 = rd_le64(sqe + 24u);
			uint64_t prp2 = rd_le64(sqe + 32u);
			const uint8_t *plist = nvme_find_va(f, prp2);

			f->read_prp1 = prp1;
			f->read_prp2 = prp2;
			if (plist != NULL) {
				f->read_prp_list[0] = rd_le64(plist);
				f->read_prp_list[1] = rd_le64(plist + 8u);
			}
			f->io_sq_head = (f->io_sq_head + 1u) % DTV_NVME_IO_ENTRIES;
			nvme_post_cqe(cq_va, &f->io_cq_tail, &f->io_cq_phase, DTV_NVME_IO_ENTRIES,
				      (uint16_t)f->io_sq_head, 1u, cid);
		}
		return;
	}
	if (off < sizeof(f->regs)) {
		f->regs[off / 4u] = val;
	}
}

static void *nvme_dma_alloc(void *ctx, size_t size, uint64_t *bus)
{
	static const uint64_t addrs[8] = {
	    PCIE_DMA_OFF + PA_A,	     /* 0: admin_sq */
	    PCIE_DMA_OFF + PA_A + 0x4000ULL, /* 1: admin_cq */
	    PCIE_DMA_OFF + 0x1ffff8000ULL,   /* 2: io_sq */
	    PCIE_DMA_OFF + PA_B,	     /* 3: io_cq */
	    PCIE_DMA_OFF + 0x3ffff0000ULL,   /* 4: scratch (Identify) */
	    PCIE_DMA_OFF + PA_C,	     /* 5: prp list page */
	    PCIE_DMA_OFF + 0x200000000ULL,   /* 6: spare */
	    PCIE_DMA_OFF + 0x200004000ULL,   /* 7: spare */
	};
	struct fake_nvme *f = ctx;
	void *va;
	uint64_t b;

	if (f->nbufs >= 16u || f->alloc_idx >= 8u) {
		return NULL;
	}
	va = calloc(1u, size);
	if (va == NULL) {
		return NULL;
	}
	b = addrs[f->alloc_idx++];
	f->bufs[f->nbufs].va = va;
	f->bufs[f->nbufs].bus = b;
	f->bufs[f->nbufs].size = size;
	f->nbufs++;
	*bus = b;
	return va;
}

static void nvme_dma_free(void *ctx, void *va, size_t size)
{
	struct fake_nvme *f = ctx;
	uint32_t i;

	(void)size;
	for (i = 0u; i < f->nbufs; i++) {
		if (f->bufs[i].va == va) {
			f->bufs[i].va = NULL;
			break;
		}
	}
	free(va);
}

static void nvme_dma_sync(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void nvme_delay_us(void *ctx, uint32_t us)
{
	struct fake_nvme *f = ctx;
	f->now_us += us;
}

static uint64_t nvme_now_us(void *ctx)
{
	struct fake_nvme *f = ctx;
	return f->now_us;
}

static void nvme_lock(void *ctx)
{
	(void)ctx;
}

static void nvme_sleep(void *ctx, uint32_t us, uint64_t seq)
{
	struct fake_nvme *f = ctx;
	(void)seq;
	f->now_us += us;
}

struct nvme_req_ctx {
	bool done;
	int status;
	uint8_t pages[3][4096];
};

static int nvme_req_seg(struct dtv_nvme_req *req, uint64_t off, struct dtv_nvme_seg *seg)
{
	static const uint64_t page_bus[3] = {
	    PCIE_DMA_OFF + PA_A,
	    PCIE_DMA_OFF + PA_B,
	    PCIE_DMA_OFF + PA_C,
	};
	struct nvme_req_ctx *rc = req->cookie;
	uint64_t idx = off / 4096u;
	uint64_t rem = off % 4096u;

	if (idx >= 3u) {
		return DTV_NVME_EINVAL;
	}
	seg->bus = page_bus[idx] + rem;
	seg->va = rc->pages[idx] + rem;
	seg->len = 4096u - rem;
	return DTV_NVME_OK;
}

static void nvme_req_done(struct dtv_nvme_req *req, int status)
{
	struct nvme_req_ctx *rc = req->cookie;
	rc->done = true;
	rc->status = status;
}

static void test_nvme_above_4g(void)
{
	struct fake_nvme f;
	struct dtv_nvme *n = calloc(1u, sizeof(*n));
	struct dtv_nvme_ops ops;
	struct dtv_nvme_req req;
	struct nvme_req_ctx rc;
	uint64_t asq;
	uint64_t acq;

	CHECK(n != NULL);
	if (n == NULL) {
		return;
	}
	memset(&f, 0, sizeof(f));
	memset(&ops, 0, sizeof(ops));
	f.admin_cq_phase = 1u;
	f.io_cq_phase = 1u;

	ops.rd32 = nvme_rd32;
	ops.wr32 = nvme_wr32;
	ops.dma_alloc = nvme_dma_alloc;
	ops.dma_free = nvme_dma_free;
	ops.clean = nvme_dma_sync;
	ops.invalidate = nvme_dma_sync;
	ops.delay_us = nvme_delay_us;
	ops.now_us = nvme_now_us;
	ops.lock = nvme_lock;
	ops.unlock = nvme_lock;
	ops.sleep_us = nvme_sleep;
	ops.wake = nvme_lock;
	ops.log = noop_log;

	dtv_nvme_init(n, &ops, &f);
	CHECK(dtv_nvme_start(n) == DTV_NVME_OK);

	/* Independent NVMe 64-bit register & admin SQE PRP decoder. */
	asq = ((uint64_t)f.regs[(0x28u + 4u) / 4u] << 32) | f.regs[0x28u / 4u];
	acq = ((uint64_t)f.regs[(0x30u + 4u) / 4u] << 32) | f.regs[0x30u / 4u];
	CHECK(asq == PCIE_DMA_OFF + PA_A);
	CHECK(acq == PCIE_DMA_OFF + PA_A + 0x4000ULL);
	CHECK(f.id_ctrl_prp1 == PCIE_DMA_OFF + 0x3ffff0000ULL);
	CHECK(f.id_ns_prp1 == PCIE_DMA_OFF + 0x3ffff0000ULL);
	CHECK(f.io_sq_bus == PCIE_DMA_OFF + 0x1ffff8000ULL);
	CHECK(f.io_cq_bus == PCIE_DMA_OFF + PA_B);

	/* 3-page (12 KiB = 24 blocks) read spanning PA_A, PA_B, PA_C -> PRP1 + PRP list! */
	memset(&req, 0, sizeof(req));
	memset(&rc, 0, sizeof(rc));
	req.done = nvme_req_done;
	req.cookie = &rc;
	req.lba = 0u;
	req.nblocks = 24u;
	req.op = DTV_NVME_OP_READ;
	req.seg = nvme_req_seg;

	CHECK(dtv_nvme_submit(n, &req) == DTV_NVME_OK);
	dtv_nvme_pump(n);
	CHECK(rc.done && rc.status == DTV_NVME_OK);
	CHECK(f.read_prp1 == PCIE_DMA_OFF + PA_A);
	CHECK(f.read_prp2 == PCIE_DMA_OFF + PA_C); /* PRP list page at 0x13_ffff_c000 */
	CHECK(f.read_prp_list[0] == PCIE_DMA_OFF + PA_B);
	CHECK(f.read_prp_list[1] == PCIE_DMA_OFF + PA_C);

	dtv_nvme_stop(n);
	dtv_nvme_release(n);
	free(n);
}

/* ============================================================================
 * 6. Cadence GEM Ethernet (kexts/DtvGraphics/dtv_gem.c)
 * ============================================================================ */

struct fake_gem {
	uint32_t regs[0x1000u / 4u];
	uint32_t clk_regs[0x100u / 4u];
	uint64_t now_us;
	uint32_t alloc_idx;
	bool inject_straddle;
	void *rx_ring_va;
	void *tx_ring_va;
	uint64_t rx_ring_bus;
	uint64_t tx_ring_bus;
};

static uint32_t gem_rd32(void *ctx, uint32_t off)
{
	struct fake_gem *f = ctx;

	if (off == DTV_GEM_MID) {
		return 0x00070109u; /* GEM */
	}
	if (off == DTV_GEM_DCFG1) {
		return 4u << DTV_GEM_DCFG1_DBWDEF_SHIFT;
	}
	if (off == DTV_GEM_DCFG6) {
		return DTV_GEM_DCFG6_ADDR64 | 0x06u; /* 64-bit + secondary queues 1 and 2 */
	}
	if (off == DTV_GEM_NSR) {
		return DTV_GEM_NSR_IDLE;
	}
	return off < sizeof(f->regs) ? f->regs[off / 4u] : 0u;
}

static void gem_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_gem *f = ctx;

	if (off == DTV_GEM_MAN && (val & DTV_GEM_MAN_READ) != 0u) {
		uint32_t reg = (val >> 18) & 0x1fu;
		uint16_t ans = 0u;

		if (reg == DTV_GEM_PHY_BMSR) {
			ans = 0x782du;
		} else if (reg == DTV_GEM_PHY_AUX_STATUS) {
			ans = 0x0700u; /* 1000 full */
		} else if (reg == DTV_GEM_PHY_ID1) {
			ans = 0x600du;
		} else if (reg == DTV_GEM_PHY_ID2) {
			ans = 0x84a2u;
		}
		f->regs[off / 4u] = (val & ~0xffffu) | ans;
		return;
	}
	if (off < sizeof(f->regs)) {
		f->regs[off / 4u] = val;
	}
}

static uint32_t gem_clk_rd32(void *ctx, uint32_t off)
{
	struct fake_gem *f = ctx;
	return off < sizeof(f->clk_regs) ? f->clk_regs[off / 4u] : 0u;
}

static void gem_clk_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_gem *f = ctx;
	if (off < sizeof(f->clk_regs)) {
		f->clk_regs[off / 4u] = val;
	}
}

static void *gem_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	/* Place RX ring in 4..8 GiB bank (hi32 = 0x11) and TX ring in 12..16 GiB bank
	 * (hi32 = 0x13) — intentionally different 4 GiB banks — while buffer pools include
	 * PA_B and PA_C at buffer index 248 (0x11_fff8_0000 + 248*2048 = 0x11_ffff_c000). */
	static const uint64_t addrs[4] = {
	    PCIE_DMA_OFF + PA_A,	   /* 0: rx_ring (bank 0x11) */
	    PCIE_DMA_OFF + PA_C,	   /* 1: tx_ring (bank 0x13) */
	    PCIE_DMA_OFF + 0x1fff80000ULL, /* 2: rx_buffers (slot 248 == PA_B) */
	    PCIE_DMA_OFF + 0x3fff80000ULL, /* 3: tx_buffers (slot 248 == PA_C) */
	};
	struct fake_gem *f = ctx;
	void *va;
	uint64_t b;

	(void)align;
	if (f->alloc_idx >= 4u) {
		return NULL;
	}
	va = calloc(1u, size);
	if (va == NULL) {
		return NULL;
	}
	b = (f->inject_straddle && f->alloc_idx == 0u) ? (PCIE_DMA_OFF + 0x1fffff000ULL)
						       : addrs[f->alloc_idx];
	if (f->alloc_idx == 0u) {
		f->rx_ring_va = va;
		f->rx_ring_bus = b;
	} else if (f->alloc_idx == 1u) {
		f->tx_ring_va = va;
		f->tx_ring_bus = b;
	}
	f->alloc_idx++;
	*bus = b;
	return va;
}

static void gem_dma_free(void *ctx, void *va, size_t size)
{
	(void)ctx;
	(void)size;
	free(va);
}

static void gem_dma_sync(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void gem_delay_us(void *ctx, uint32_t us)
{
	struct fake_gem *f = ctx;
	f->now_us += us;
}

static uint64_t gem_now_us(void *ctx)
{
	struct fake_gem *f = ctx;
	return f->now_us;
}

static void gem_input(void *ctx, const uint8_t *data, uint32_t len)
{
	(void)ctx;
	(void)data;
	(void)len;
}

static void test_gem_above_4g(void)
{
	struct fake_gem f;
	struct dtv_gem g;
	struct dtv_gem_ops ops;
	struct dtv_gem_config cfg;
	uint8_t frame[64];
	uint64_t rbqp;
	uint64_t tbqp;
	uint64_t rbqpq1;
	uint64_t tbqpq1;
	uint32_t *rx_descs;
	uint32_t *tx_descs;

	memset(&f, 0, sizeof(f));
	memset(&g, 0, sizeof(g));
	memset(&ops, 0, sizeof(ops));
	memset(&cfg, 0, sizeof(cfg));
	cfg.mac[0] = 0x2cu;
	cfg.mac[1] = 0xcfu;
	cfg.mac[2] = 0x67u;
	cfg.mac[3] = 0x11u;
	cfg.mac[4] = 0x22u;
	cfg.mac[5] = 0x33u;
	cfg.clk_parent_hz = 125000000u;

	ops.rd32 = gem_rd32;
	ops.wr32 = gem_wr32;
	ops.clk_rd32 = gem_clk_rd32;
	ops.clk_wr32 = gem_clk_wr32;
	ops.dma_alloc = gem_dma_alloc;
	ops.dma_free = gem_dma_free;
	ops.clean = gem_dma_sync;
	ops.invalidate = gem_dma_sync;
	ops.delay_us = gem_delay_us;
	ops.now_us = gem_now_us;
	ops.input = gem_input;
	ops.vlog = noop_vlog;

	CHECK(dtv_gem_init(&g, &ops, &f, &cfg) == DTV_GEM_OK);
	CHECK(dtv_gem_start(&g) == DTV_GEM_OK);
	CHECK(dtv_gem_open(&g) == DTV_GEM_OK);
	memset(frame, 0x5au, sizeof(frame));
	CHECK(dtv_gem_output(&g, frame, sizeof(frame)) == DTV_GEM_OK);

	/* Independent Cadence GEM 64-bit register & descriptor decoder. */
	CHECK((f.regs[0x0010u / 4u] & (1u << 30)) != 0u); /* DMACFG.ADDR64 */

	rbqp = ((uint64_t)f.regs[0x04d4u / 4u] << 32) | f.regs[0x0018u / 4u];
	tbqp = ((uint64_t)f.regs[0x04c8u / 4u] << 32) | f.regs[0x001cu / 4u];
	CHECK(rbqp == PCIE_DMA_OFF + PA_A);
	CHECK(tbqp == PCIE_DMA_OFF + PA_C);

	/* Secondary queues share RBQPH / TBQPH with queue 0: verify parked addresses land on
	 * the trailing parked descriptors inside rx_ring (+4096) and tx_ring (+4096) even when
	 * rx_ring and tx_ring sit in different 4 GiB banks. */
	rbqpq1 = ((uint64_t)f.regs[0x04d4u / 4u] << 32) | f.regs[0x0480u / 4u];
	tbqpq1 = ((uint64_t)f.regs[0x04c8u / 4u] << 32) | f.regs[0x0440u / 4u];
	CHECK(rbqpq1 == PCIE_DMA_OFF + PA_A + 4096u);
	CHECK(tbqpq1 == PCIE_DMA_OFF + PA_C + 4096u);
	CHECK((((uint64_t)f.regs[0x04d4u / 4u] << 32) | f.regs[0x0484u / 4u]) == rbqpq1);
	CHECK((((uint64_t)f.regs[0x04c8u / 4u] << 32) | f.regs[0x0444u / 4u]) == tbqpq1);

	rx_descs = (uint32_t *)f.rx_ring_va;
	tx_descs = (uint32_t *)f.tx_ring_va;
	/* Parked RX descriptor at slot 256: USED | WRAP. */
	CHECK(rx_descs[256u * 4u + 0u] == 0x00000003u);
	/* Parked TX descriptor at slot 256: TX_USED | TX_WRAP. */
	CHECK(tx_descs[256u * 4u + 1u] == 0xc0000000u);

	/* RX descriptor 248 -> PA_B + PCIE_DMA_OFF; TX descriptor 0 -> 0x13_fff8_0000. */
	CHECK((((uint64_t)rx_descs[248u * 4u + 2u] << 32) |
	       (rx_descs[248u * 4u + 0u] & 0xfffffffcu)) == PCIE_DMA_OFF + PA_B);
	CHECK((((uint64_t)tx_descs[0u * 4u + 2u] << 32) | tx_descs[0u * 4u + 0u]) ==
	      PCIE_DMA_OFF + 0x3fff80000ULL);

	dtv_gem_release(&g);

	/* A ring straddling a 4 GiB boundary must be rejected by dtv_gem_init. */
	memset(&f, 0, sizeof(f));
	memset(&g, 0, sizeof(g));
	f.inject_straddle = true;
	CHECK(dtv_gem_init(&g, &ops, &f, &cfg) == DTV_GEM_ENOMEM);
}

/* ============================================================================
 * 7. HVS6 Display Lists, C0 and D0 (kexts/DtvGraphics/dtv_hvs.c)
 * ============================================================================ */

struct fake_hvs {
	uint32_t regs[DTV_HVS_LEN / 4u];
	uint32_t layout;
	uint32_t frcnt;
	uint32_t now_ms;
};

static uint32_t hvs_ch_ctrl_off(uint32_t layout, uint32_t ch)
{
	return layout == DTV_HVS_ID_D0 ? (0x100u + ch * 0x40u) : (0x30u + ch * 0x20u);
}

static uint32_t hvs_ch_lptrs_off(uint32_t layout, uint32_t ch)
{
	return hvs_ch_ctrl_off(layout, ch) + (layout == DTV_HVS_ID_D0 ? 0x10u : 0x0cu);
}

static uint32_t hvs_ch_status_off(uint32_t layout, uint32_t ch)
{
	return hvs_ch_ctrl_off(layout, ch) + (layout == DTV_HVS_ID_D0 ? 0x18u : 0x14u);
}

static uint32_t hvs_ch_dl_off(uint32_t layout, uint32_t ch)
{
	return hvs_ch_ctrl_off(layout, ch) + (layout == DTV_HVS_ID_D0 ? 0x1cu : 0x18u);
}

static uint32_t hvs_rd32(void *ctx, uint32_t off)
{
	struct fake_hvs *f = ctx;

	if (off == hvs_ch_status_off(f->layout, 0u)) {
		return (2u << 13) | ((f->frcnt & 0x3fu) << 16); /* RUN + frame counter */
	}
	return off < DTV_HVS_LEN ? f->regs[off / 4u] : 0xffffffffu;
}

static void hvs_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_hvs *f = ctx;

	if (off < DTV_HVS_LEN) {
		f->regs[off / 4u] = val;
	}
}

static void hvs_delay_ms(void *ctx, uint32_t ms)
{
	struct fake_hvs *f = ctx;

	f->now_ms += ms;
	f->frcnt = (f->frcnt + 1u) & 0x3fu;
	/* Latch LPTRS into DL at frame boundary. */
	f->regs[hvs_ch_dl_off(f->layout, 0u) / 4u] =
	    f->regs[hvs_ch_lptrs_off(f->layout, 0u) / 4u] & 0xfffu;
}

static uint32_t hvs_now_ms(void *ctx)
{
	struct fake_hvs *f = ctx;
	return f->now_ms;
}

static void hvs_setup_layout(struct fake_hvs *f, uint32_t layout)
{
	static const uint32_t fw_plane[10] = {
	    0x4900c007u, /* VALID | NEXT=9 | UNITY | RGBA8888 */
	    0u,
	    0x4000fff0u,
	    (1079u << 16) | 1919u,
	    0xc0c0c0c0u,
	    (1u << 10) | 0u, /* handle=1, ptr[39:32]=0 */
	    0x3f400000u,
	    7680u,
	    0x80000000u,
	    0x80000000u,
	};
	uint32_t i;

	memset(f, 0, sizeof(*f));
	f->layout = layout;
	f->regs[0] = layout;
	f->regs[hvs_ch_ctrl_off(layout, 0u) / 4u] = (1u << 31) | (1919u << 16) | 1079u;
	f->regs[hvs_ch_lptrs_off(layout, 0u) / 4u] = 0x40u;
	f->regs[hvs_ch_dl_off(layout, 0u) / 4u] = 0x40u;
	for (i = 0u; i < 10u; i++) {
		f->regs[(DTV_HVS_DLIST / 4u) + 0x40u + i] = fw_plane[i];
	}
}

static void test_hvs_above_4g(void)
{
	static const uint32_t layouts[2] = {DTV_HVS_ID_C0, DTV_HVS_ID_D0};
	static const uint64_t addrs[4] = {PA_A, PA_B, PA_C, 0xffffffc000ULL};
	struct dtv_hvs_ops ops = {hvs_rd32, hvs_wr32, hvs_delay_ms, hvs_now_ms, noop_log};
	uint32_t li;

	for (li = 0u; li < 2u; li++) {
		struct fake_hvs f;
		struct dtv_hvs_scaler sc;
		uint32_t ai;
		uint64_t ring_addrs[3] = {PA_A, PA_B, PA_C};
		uint64_t bad_addrs[2] = {PA_A, 0x10000000000ULL};

		hvs_setup_layout(&f, layouts[li]);
		for (ai = 0u; ai < 4u; ai++) {
			struct dtv_hvs_flip fl;
			uint32_t ptr0;
			uint32_t ptr1;
			uint64_t decoded;

			CHECK(dtv_hvs_flip_test(&fl, &ops, &f, layouts[li], 0u, addrs[ai], NULL,
						50u) == DTV_HVS_FLIP_OK);
			/* Independent HVS6 DLIST pointer decoder: word 5 [7:0] = PA[39:32],
			 * word 6 = PA[31:0]; upper bits of word 5 (UPM handle) preserved. */
			ptr0 = f.regs[(DTV_HVS_DLIST / 4u) + fl.slot + 5u];
			ptr1 = f.regs[(DTV_HVS_DLIST / 4u) + fl.slot + 6u];
			decoded = (((uint64_t)(ptr0 & 0xffu)) << 32) | ptr1;
			CHECK((ptr0 & ~0xffu) == (1u << 10));
			CHECK(decoded == addrs[ai]);
		}

		/* 41-bit address must be refused cleanly. */
		{
			struct dtv_hvs_flip fl;

			CHECK(dtv_hvs_flip_test(&fl, &ops, &f, layouts[li], 0u, 0x10000000000ULL,
						NULL, 50u) == DTV_HVS_FLIP_REFUSED);
		}

		/* Ring of 3 buffers at PA_A, PA_B, PA_C. */
		memset(&sc, 0, sizeof(sc));
		CHECK(dtv_hvs_ring_set(&sc, &ops, &f, 0x3f400000ULL, 7680u, ring_addrs, 3u) ==
		      NULL);
		for (ai = 0u; ai < 3u; ai++) {
			uint32_t slot = DTV_HVS_RING_LIST0 + ai * DTV_HVS_RING_STRIDE;
			uint32_t ptr0 = f.regs[(DTV_HVS_DLIST / 4u) + slot + 5u];
			uint32_t ptr1 = f.regs[(DTV_HVS_DLIST / 4u) + slot + 6u];
			uint64_t decoded = (((uint64_t)(ptr0 & 0xffu)) << 32) | ptr1;

			CHECK((ptr0 & ~0xffu) == (1u << 10));
			CHECK(decoded == ring_addrs[ai]);
		}

		/* Ring refuses 41-bit address. */
		memset(&sc, 0, sizeof(sc));
		CHECK(dtv_hvs_ring_set(&sc, &ops, &f, 0x3f400000ULL, 7680u, bad_addrs, 2u) != NULL);
	}
}

/* ============================================================================
 * 8. HDMI Audio DMA40 Control Blocks (kexts/DtvGraphics/dtv_hdmiaudio.c)
 * ============================================================================ */

static void test_hdmiaudio_dma40_above_4g(void)
{
	/* Note: ring size is 98,304 bytes (0x18000). A ring at PA_B (0x1_ffff_c000) straddles
	 * 0x2_0000_0000 and MUST be refused; rings at PA_A, 0x1_ffe0_0000, 0x3_ffe0_0000, and
	 * flush against 4/8/16 GiB boundaries (0xN_0000_0000 - 0x18000) MUST succeed. */
	static const uint64_t good_samples[6] = {
	    PA_A,
	    0x1ffe00000ULL,
	    0x3ffe00000ULL,
	    0x100000000ULL - DTV_HDMIAUDIO_DMA_BYTES,
	    0x200000000ULL - DTV_HDMIAUDIO_DMA_BYTES,
	    0x400000000ULL - DTV_HDMIAUDIO_DMA_BYTES,
	};
	const uint64_t fifo = 0x107c70200cULL;
	struct dtv_hdmiaudio_dma_cb cb;
	uint32_t i;

	for (i = 0u; i < 6u; i++) {
		uint64_t s = good_samples[i];
		uint64_t b = s + DTV_HDMIAUDIO_DMA_BYTES;
		uint64_t dec_src;
		uint64_t dec_dst;
		uint64_t dec_next;
		uint64_t live;

		CHECK(dtv_hdmiaudio_dma_cb(&cb, s, b, fifo, 12u));
		/* Independent DMA40 CB decoder: SRC = (SRC_INFO[7:0]<<32)|SRC,
		 * DST = (DEST_INFO[7:0]<<32)|DEST, NEXT = NEXT_CB << 5. */
		dec_src = (((uint64_t)(cb.source_info & 0xffu)) << 32) | cb.source;
		dec_dst = (((uint64_t)(cb.dest_info & 0xffu)) << 32) | cb.dest;
		dec_next = ((uint64_t)cb.next) << 5;
		CHECK(dec_src == s);
		CHECK(dec_dst == fifo);
		CHECK(dec_next == b);
		CHECK(cb.length == DTV_HDMIAUDIO_DMA_BYTES);

		/* Live position readback 1,000 stereo frames (8,000 bytes) into the ring. */
		live = s + 8000u;
		CHECK(dtv_hdmiaudio_position(s, (uint32_t)live, (uint32_t)(live >> 32) & 0xffu) ==
		      1000);
	}

	/* Straddling a 4 GiB boundary (PA_B + 98,304 > 0x2_0000_0000) must be refused. */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, PA_B, PA_B + DTV_HDMIAUDIO_DMA_BYTES, fifo, 12u));
	/* Straddling 16 GiB (PA_C + 98,304 > 0x4_0000_0000) must be refused. */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, PA_C, PA_C + DTV_HDMIAUDIO_DMA_BYTES, fifo, 12u));
	/* Above 40-bit samples or 37-bit CB must be refused. */
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, 0x10000000000ULL, 0x10000000000ULL + 0x18000u, fifo, 12u));
	CHECK(!dtv_hdmiaudio_dma_cb(&cb, PA_A, 0x2000000000ULL, fifo, 12u));
}

/* ============================================================================
 * 9. HEVC IOMMU2 Page Tables (kexts/DtvGraphics/dtv_hevc.c, dtv_hevc_session.c)
 * ============================================================================ */

struct fake_hevc {
	uint32_t iommu[0x2000u / 4u];
	uint32_t irq_reg;
	uint32_t clk_state;
	uint32_t clk_rate;
	uint64_t now_us;
};

static uint32_t hevc_rd32(void *ctx, uint32_t window, uint32_t off)
{
	struct fake_hevc *f = ctx;

	if (window == DTV_HEVC_WIN_IOMMU && off < sizeof(f->iommu)) {
		return f->iommu[off / 4u];
	}
	if (window == DTV_HEVC_WIN_DECODER && off == 60u) {
		return 0x202u; /* APB version */
	}
	if (window == DTV_HEVC_WIN_IRQ) {
		return f->irq_reg;
	}
	return 0u;
}

static void hevc_wr32(void *ctx, uint32_t window, uint32_t off, uint32_t val)
{
	struct fake_hevc *f = ctx;

	if (window == DTV_HEVC_WIN_IOMMU && off < sizeof(f->iommu)) {
		if (off == 0x1b00u && val == 3u) {
			f->iommu[off / 4u] = 0x80000001u; /* shared flush complete */
			return;
		}
		if (off == 0x1100u && (val & 4u) != 0u) {
			f->iommu[off / 4u] = val & ~4u; /* TLB clear complete */
			return;
		}
		f->iommu[off / 4u] = val;
		return;
	}
	if (window == DTV_HEVC_WIN_IRQ) {
		f->irq_reg = val;
	}
}

static uint64_t hevc_usec(void *ctx)
{
	struct fake_hevc *f = ctx;
	return f->now_us++;
}

static void hevc_barrier(void *ctx)
{
	(void)ctx;
}

static void hevc_cache(void *ctx, void *ptr, size_t bytes)
{
	(void)ctx;
	(void)ptr;
	(void)bytes;
}

static int hevc_fw(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake_hevc *f = ctx;
	uint32_t *w = value;

	(void)bytes;
	if (tag == 0x00010002u) {
		w[0] = 0x00d04170u; /* 8 GB Pi 5, BCM2712 */
		return 0;
	}
	if (tag == 0x00030006u) {
		w[1] = 45000u; /* 45 C */
		return 0;
	}
	if (tag == 0x00030046u) {
		w[0] = 0u; /* not throttled */
		return 0;
	}
	if (tag == 0x00030001u) {
		w[1] = f->clk_state;
		return 0;
	}
	if (tag == 0x00038001u) {
		f->clk_state = w[1];
		return 0;
	}
	if (tag == 0x00030004u) {
		w[1] = 910000000u;
		return 0;
	}
	if (tag == 0x00030002u) {
		w[1] = f->clk_rate;
		return 0;
	}
	if (tag == 0x00038002u) {
		f->clk_rate = w[1];
		return 0;
	}
	return -5;
}

static int hevc_bind_irq(void *ctx)
{
	(void)ctx;
	return 0;
}

static bool hevc_lock(void *ctx)
{
	(void)ctx;
	return true;
}

static void hevc_unlock(void *ctx, bool on)
{
	(void)ctx;
	(void)on;
}

static void hevc_sleep(void *ctx, bool *pending, uint64_t limit_usec)
{
	(void)ctx;
	(void)pending;
	(void)limit_usec;
}

static void hevc_wake(void *ctx, bool *pending)
{
	(void)ctx;
	(void)pending;
}

struct hevc_phys_buf {
	struct dtv_hevc_buffer base;
	uint64_t phys;
};

static uint64_t hevc_seg(void *ctx, struct dtv_hevc_buffer *buffer, uint64_t offset,
			 uint32_t *bytes)
{
	struct hevc_phys_buf *pb = (struct hevc_phys_buf *)buffer;

	(void)ctx;
	if (offset >= buffer->bytes) {
		*bytes = 0u;
		return 0u;
	}
	*bytes = (uint32_t)(buffer->bytes - offset);
	return pb->phys + offset;
}

static void hevc_unpin(void *ctx, struct dtv_hevc_buffer *buffer, bool abandon)
{
	(void)ctx;
	(void)buffer;
	(void)abandon;
}

static void hevc_release(void *ctx, struct dtv_hevc_buffer *buffer)
{
	(void)ctx;
	(void)buffer;
}

static void hevc_free_session(void *ctx, struct dtv_hevc_session *s)
{
	(void)ctx;
	(void)s;
}

static void hevc_init_fake_regs(struct fake_hevc *f)
{
	memset(f, 0, sizeof(*f));
	f->iommu[0x1138u / 4u] = 0x20804774u; /* DEBUG_C0 */
	f->iommu[0x1124u / 4u] = 0x80003ffcu; /* MISC_C0 */
	f->iommu[0x1114u / 4u] = 0xfffu;      /* CAP reset */
	f->iommu[0x1120u / 4u] = 0xfffu;      /* END reset */
	f->iommu[0x1b00u / 4u] = 0x80000000u; /* SHARED disabled C0 */
	f->irq_reg = 0x444444u;
	f->clk_rate = 500000000u;
}

static void test_hevc_iommu2_above_4g(void)
{
	struct fake_hevc f;
	struct dtv_hevc_engine eng;
	struct dtv_hevc_service svc;
	struct dtv_hevc_session sess;
	struct dtv_hevc_ops ops;
	struct dtv_hevc_session_ops sops;
	struct mh_open open_in;
	struct hfe_sizes z;
	enum dtv_hevc_refusal refusal = DTV_HEVC_REFUSAL_NONE;
	uint32_t *root_pg = calloc(1u, DTV_HEVC_HOST_PAGE);
	uint32_t *fault_pg = calloc(1u, DTV_HEVC_HOST_PAGE);
	struct hevc_phys_buf b_cmds;
	struct hevc_phys_buf b_pred;
	struct hevc_phys_buf b_coeff;
	struct hevc_phys_buf b_mv;
	struct hevc_phys_buf b_tables;
	struct hevc_phys_buf b_frame;
	struct hevc_phys_buf b_stream;
	uint64_t end = 0u;
	uint32_t ntables;
	uint32_t l1_idx;
	uint32_t l2_idx;
	uint32_t l1_pte;
	uint32_t l2_pte;
	uint32_t *l2_cpu;

	CHECK(root_pg != NULL && fault_pg != NULL);
	if (root_pg == NULL || fault_pg == NULL) {
		free(root_pg);
		free(fault_pg);
		return;
	}
	hevc_init_fake_regs(&f);
	memset(&ops, 0, sizeof(ops));
	ops.rd32 = hevc_rd32;
	ops.wr32 = hevc_wr32;
	ops.usec = hevc_usec;
	ops.barrier = hevc_barrier;
	ops.publish = hevc_cache;
	ops.acquire = hevc_cache;
	ops.fw = hevc_fw;
	ops.bind_irq = hevc_bind_irq;
	ops.lock = hevc_lock;
	ops.unlock = hevc_unlock;
	ops.sleep_until_irq = hevc_sleep;
	ops.wake = hevc_wake;
	ops.log = noop_log;

	/* Start IOMMU2 with root table at PA_A and fault page at PA_B. */
	dtv_hevc_init(&eng, &ops, &f, root_pg, (uint32_t)(PA_A >> 12), fault_pg,
		      (uint32_t)(PA_B >> 12));
	CHECK(dtv_hevc_start(&eng, &refusal) == DTV_HEVC_STARTED);

	/* Independent IOMMU2 register decoder: R_ROOT (0x1104) = PA >> 12,
	 * R_ILLEGAL (0x1130) = bit 31 | (PA >> 12). */
	CHECK(((uint64_t)f.iommu[0x1104u / 4u] << 12) == PA_A);
	CHECK((f.iommu[0x1130u / 4u] & (1u << 31)) != 0u);
	CHECK(((uint64_t)(f.iommu[0x1130u / 4u] & 0x7fffffffu) << 12) == PA_B);

	/* Open a minimal 64x64 8-bit 1-frame 1-stream session with buffers at PA_A, PA_B, PA_C. */
	memset(&sops, 0, sizeof(sops));
	sops.segment = hevc_seg;
	sops.unpin = hevc_unpin;
	sops.release = hevc_release;
	sops.free_session = hevc_free_session;
	dtv_hevc_service_init(&svc, &sops, &eng);

	memset(&open_in, 0, sizeof(open_in));
	open_in.version = MH_VERSION;
	open_in.width = 64u;
	open_in.height = 64u;
	open_in.depth = 8u;
	open_in.frames = 1u;
	open_in.bitstreams = 1u;
	CHECK(dtv_hevc_open_check(&open_in, &z) == DTV_HEVC_OK);

	memset(&sess, 0, sizeof(sess));
	sess.width = 64u;
	sess.height = 64u;
	sess.depth = 8u;
	sess.frames = 1u;
	sess.streams = 1u;

	memset(&b_cmds, 0, sizeof(b_cmds));
	b_cmds.base.bytes = DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS + DTV_HEVC_HOST_PAGE;
	b_cmds.base.cpu = calloc(1u, b_cmds.base.bytes);
	b_cmds.phys = 0x180000000ULL;

	memset(&b_pred, 0, sizeof(b_pred));
	b_pred.base.bytes = (z.prediction + DTV_HEVC_HOST_PAGE - 1u) & ~(uint64_t)(DTV_HEVC_HOST_PAGE - 1u);
	b_pred.base.cpu = calloc(1u, b_pred.base.bytes);
	b_pred.phys = 0x190000000ULL;

	memset(&b_coeff, 0, sizeof(b_coeff));
	b_coeff.base.bytes = (z.coefficients + DTV_HEVC_HOST_PAGE - 1u) & ~(uint64_t)(DTV_HEVC_HOST_PAGE - 1u);
	b_coeff.base.cpu = calloc(1u, b_coeff.base.bytes);
	b_coeff.phys = 0x1a0000000ULL;

	memset(&b_mv, 0, sizeof(b_mv));
	b_mv.base.bytes = (z.motion + DTV_HEVC_HOST_PAGE - 1u) & ~(uint64_t)(DTV_HEVC_HOST_PAGE - 1u);
	b_mv.base.cpu = calloc(1u, b_mv.base.bytes);
	b_mv.phys = PA_A;

	memset(&b_frame, 0, sizeof(b_frame));
	b_frame.base.bytes = (z.output + DTV_HEVC_HOST_PAGE - 1u) & ~(uint64_t)(DTV_HEVC_HOST_PAGE - 1u);
	b_frame.base.cpu = calloc(1u, b_frame.base.bytes);
	b_frame.phys = PA_B - b_frame.base.bytes + DTV_HEVC_HOST_PAGE; /* last host page == PA_B */

	memset(&b_stream, 0, sizeof(b_stream));
	b_stream.base.bytes = DTV_HEVC_HOST_PAGE;
	b_stream.base.cpu = calloc(1u, b_stream.base.bytes);
	b_stream.phys = PA_C;

	sess.commands = &b_cmds.base;
	sess.prediction = &b_pred.base;
	sess.coefficients = &b_coeff.base;
	sess.motion = &b_mv.base;
	sess.frame[0].buffer = &b_frame.base;
	sess.stream[0].buffer = &b_stream.base;
	sess.stream[0].bytes = DTV_HEVC_HOST_PAGE;

	CHECK(dtv_hevc_session_layout(&svc, &sess, &z, &end));
	ntables = dtv_hevc_session_table_count(end);
	CHECK(ntables >= 1u);

	memset(&b_tables, 0, sizeof(b_tables));
	b_tables.base.bytes = (uint64_t)ntables * DTV_HEVC_LEAF;
	b_tables.base.cpu = calloc(1u, b_tables.base.bytes);
	b_tables.phys = 0x3ffe00000ULL; /* L2 tables near 16 GiB */
	sess.tables = &b_tables.base;

	CHECK(dtv_hevc_session_tables(&svc, &sess, end));
	CHECK(dtv_hevc_session_layout(&svc, &sess, &z, &end));

	/* Independent 2-level IOMMU2 page table walk for the bitstream at PA_C and motion at PA_A.
	 * Each L1 entry covers 4 MiB (1024 x 4 KiB leaves); PTE[27:0] = 4 KiB PFN, bit 28 = VALID,
	 * bit 29 = WRITE. */
	{
		uint64_t stream_iova = sess.source[0].iova;

		l1_idx = (uint32_t)(stream_iova >> 22);
		l2_idx = (uint32_t)((stream_iova >> 12) & 0x3ffu);
		l1_pte = sess.space.l1[l1_idx];
		CHECK((l1_pte & (1u << 28)) != 0u);
		CHECK((((uint64_t)(l1_pte & 0x0fffffffu)) << 12) ==
		      b_tables.phys + (uint64_t)l1_idx * 4096u);
		l2_cpu = (uint32_t *)(b_tables.base.cpu + (uint64_t)l1_idx * 4096u);
		l2_pte = l2_cpu[l2_idx];
		CHECK((l2_pte & (1u << 28)) != 0u);
		CHECK((((uint64_t)(l2_pte & 0x0fffffffu)) << 12) == PA_C);
	}
	{
		uint64_t mv_iova = sess.map.slot[0].motion.iova;

		l1_idx = (uint32_t)(mv_iova >> 22);
		l2_idx = (uint32_t)((mv_iova >> 12) & 0x3ffu);
		l1_pte = sess.space.l1[l1_idx];
		l2_cpu = (uint32_t *)(b_tables.base.cpu + (uint64_t)l1_idx * 4096u);
		l2_pte = l2_cpu[l2_idx];
		CHECK((l2_pte & (1u << 28)) != 0u && (l2_pte & (1u << 29)) != 0u);
		CHECK((((uint64_t)(l2_pte & 0x0fffffffu)) << 12) == PA_A);
	}
	{
		uint64_t fr_last_iova =
		    sess.map.slot[0].luma.iova + (b_frame.base.bytes - DTV_HEVC_HOST_PAGE);

		l1_idx = (uint32_t)(fr_last_iova >> 22);
		l2_idx = (uint32_t)((fr_last_iova >> 12) & 0x3ffu);
		l2_cpu = (uint32_t *)(b_tables.base.cpu + (uint64_t)l1_idx * 4096u);
		l2_pte = l2_cpu[l2_idx];
		CHECK((l2_pte & (1u << 28)) != 0u && (l2_pte & (1u << 29)) != 0u);
		CHECK((((uint64_t)(l2_pte & 0x0fffffffu)) << 12) == PA_B);
	}

	/* Addresses at 16 GiB (RAM_END) must be rejected by both start and session layout. */
	b_stream.phys = 0x400000000ULL;
	CHECK(!dtv_hevc_session_layout(&svc, &sess, &z, &end));

	hevc_init_fake_regs(&f);
	dtv_hevc_init(&eng, &ops, &f, root_pg, (uint32_t)(0x400000000ULL >> 12), fault_pg,
		      (uint32_t)(PA_B >> 12));
	CHECK(dtv_hevc_start(&eng, &refusal) == DTV_HEVC_START_REFUSED);
	CHECK(refusal == DTV_HEVC_REFUSAL_TABLES);

	free(b_cmds.base.cpu);
	free(b_pred.base.cpu);
	free(b_coeff.base.cpu);
	free(b_mv.base.cpu);
	free(b_tables.base.cpu);
	free(b_frame.base.cpu);
	free(b_stream.base.cpu);
	free(root_pg);
	free(fault_pg);
}

/* ============================================================================
 * 10. VideoCore Property Mailbox (< 1 GiB) (iokit/Kernel/arm/dtv_fw_mbox.c)
 * ============================================================================ */

struct fake_mbox_guard {
	uint32_t touched;
};

static uint32_t mbox_guard_rd32(void *ctx, uint32_t off)
{
	struct fake_mbox_guard *g = ctx;
	(void)off;
	g->touched++;
	return 0u;
}

static void mbox_guard_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_mbox_guard *g = ctx;
	(void)off;
	(void)val;
	g->touched++;
}

static void mbox_guard_delay(void *ctx, uint32_t us)
{
	(void)ctx;
	(void)us;
}

static uint64_t mbox_guard_now(void *ctx)
{
	(void)ctx;
	return 0u;
}

static void mbox_guard_barrier(void *ctx)
{
	(void)ctx;
}

static void test_fw_mbox_under_1g(void)
{
	static const uint64_t bad_pas[4] = {0x40000000ULL, PA_A, PA_B, PA_C};
	uint32_t buf[DTV_MBOX_BUF_SIZE / 4u];
	struct fake_mbox_guard guard = {0u};
	struct dtv_fw_mbox_ops ops = {mbox_guard_rd32, mbox_guard_wr32, mbox_guard_delay,
				      mbox_guard_now,  mbox_guard_barrier, NULL,
				      NULL,	       noop_log};
	struct dtv_fw_mbox mb;
	uint32_t val = 0u;
	uint32_t i;

	memset(&mb, 0, sizeof(mb));
	mb.ops = &ops;
	mb.ctx = &guard;
	mb.buf = buf;
	mb.buf_words = DTV_MBOX_BUF_SIZE / 4u;

	mb.buf_phys = 0x3f000000ULL;
	CHECK(dtv_fw_mbox_check_buf(&mb) == DTV_FW_MBOX_OK);
	mb.buf_phys = 0x3ffff000ULL;
	CHECK(dtv_fw_mbox_check_buf(&mb) == DTV_FW_MBOX_OK);

	for (i = 0u; i < 4u; i++) {
		mb.buf_phys = bad_pas[i];
		CHECK(dtv_fw_mbox_check_buf(&mb) == DTV_FW_MBOX_ENODEV);
		CHECK(dtv_fw_mbox_property(&mb, 0x00010002u, &val, sizeof(val)) ==
		      DTV_FW_MBOX_ENODEV);
	}
	CHECK(guard.touched == 0u);
}

/* ============================================================================
 * 11. GPU Quota & Metal Memory Scaling (dtv_v3d_quota.h, gpu_memory.h)
 * ============================================================================ */

static void test_quota_and_metal_scaling(void)
{
	const uint64_t ram4 = 0x0fd000000ULL;
	const uint64_t ram8 = 0x1fd000000ULL;
	const uint64_t ram16 = 0x3fd000000ULL;
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client c;

	/* dtvgpu_mem=auto: 1536 / 3072 / 3584 MiB on 4 / 8 / 16 GB. */
	CHECK(dtv_v3d_quota_scaled_mem_mib(ram4) == 1536u);
	CHECK(dtv_v3d_quota_scaled_mem_mib(4ULL << 30) == 1536u);
	CHECK(dtv_v3d_quota_scaled_mem_mib(ram8) == 3072u);
	CHECK(dtv_v3d_quota_scaled_mem_mib(8ULL << 30) == 3072u);
	CHECK(dtv_v3d_quota_scaled_mem_mib(ram16) == 3584u);
	CHECK(dtv_v3d_quota_scaled_mem_mib(16ULL << 30) == 3584u);

	/* Jetsam floor: 192 / 384 / 768 MiB on 4 / 8 / 16 GB. */
	CHECK(dtv_v3d_quota_floor_bytes(ram4) == (192ULL << 20));
	CHECK(dtv_v3d_quota_floor_bytes(ram8) == (384ULL << 20));
	CHECK(dtv_v3d_quota_floor_bytes(ram16) == (768ULL << 20));

	/* Metal gpu_memory.h matches XNU quota scaling identically. */
	CHECK(rw_gpu_memory_is_auto("dtvgpu_mem=auto"));
	CHECK(!rw_gpu_memory_is_auto("dtvgpu_mem=1536"));
	CHECK(rw_gpu_memory_bytes("dtvgpu_mem=auto", ram4) == (1536ULL << 20));
	CHECK(rw_gpu_memory_bytes("dtvgpu_mem=auto", ram8) == (3072ULL << 20));
	CHECK(rw_gpu_memory_bytes("dtvgpu_mem=auto", ram16) == (3584ULL << 20));
	CHECK(rw_gpu_memory_bytes("dtvgpu_mem=1536", ram4) == (1536ULL << 20));
	CHECK(rw_gpu_memory_bytes("dtvgpu_mem=1536", ram8) == (1536ULL << 20));
	CHECK(rw_gpu_memory_bytes("", ram4) == (512ULL << 20));
	CHECK(rw_gpu_memory_bytes("", ram8) == (1018ULL << 20)); /* 0x1fd000000 / 8 */
	CHECK(rw_gpu_memory_bytes("", 8ULL << 30) == (1024ULL << 20));
	CHECK(rw_gpu_memory_bytes("", 16ULL << 30) == (2048ULL << 20));

	/* Admission enforces the 8 GB 384 MiB floor. */
	dtv_v3d_quota_init(&q, 8190u, 512u, dtv_v3d_quota_scaled_mem_mib(ram8));
	dtv_v3d_quota_set_ram(&q, ram8);
	memset(&c, 0, sizeof(c));
	CHECK(dtv_v3d_quota_admit(&q, &c, 64ULL << 20, 400ULL << 20) == DTV_V3D_QUOTA_FLOOR);
	CHECK(dtv_v3d_quota_admit(&q, &c, 64ULL << 20, 448ULL << 20) == DTV_V3D_QUOTA_OK);
}

/* ============================================================================
 * 12. Board Revision & Memory Size / Maker (kexts/DtvGraphics/dtv_sysinfo.c)
 * ============================================================================ */

struct fake_sysinfo_fw {
	uint32_t rev;
	uint32_t last_tag;
	uint32_t last_bytes;
};

static int sysinfo_fw_prop(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake_sysinfo_fw *f = ctx;

	f->last_tag = tag;
	f->last_bytes = bytes;
	if (tag == DTV_SYSINFO_BOARD_REV_TAG && bytes == 4u) {
		*(uint32_t *)value = f->rev;
		return 0;
	}
	return -5;
}

static void test_sysinfo_board_rev(void)
{
	struct dtv_sysinfo_board b;
	struct fake_sysinfo_fw fw = {0x00d04171u, 0u, 0u};
	struct dtv_sysinfo_ops ops = {sysinfo_fw_prop, noop_log};
	struct dtv_sysinfo_state st;

	/* Pi 5 4 GB rev 1.0 (Sony UK) */
	CHECK(dtv_sysinfo_decode_board_rev(0x00c04170u, &b));
	CHECK(b.mem_mib == 4096u && b.type == 0x17u && b.processor == 4u && b.pcb_rev == 0u);
	CHECK(b.model != NULL && strcmp(b.model, "Raspberry Pi 5") == 0);
	CHECK(b.maker != NULL && strcmp(b.maker, "Sony UK") == 0);

	/* Pi 5 8 GB rev 1.1 (Sony UK) */
	CHECK(dtv_sysinfo_decode_board_rev(0x00d04171u, &b));
	CHECK(b.mem_mib == 8192u && b.type == 0x17u && b.processor == 4u && b.pcb_rev == 1u);

	/* Pi 5 16 GB rev 1.1 (Sony UK) */
	CHECK(dtv_sysinfo_decode_board_rev(0x00e04171u, &b));
	CHECK(b.mem_mib == 16384u && b.type == 0x17u && b.processor == 4u && b.pcb_rev == 1u);

	/* CM5 8 GB (Egoman), Pi 500 8 GB, CM5 Lite 8 GB */
	CHECK(dtv_sysinfo_decode_board_rev(0x00d14180u, &b));
	CHECK(b.mem_mib == 8192u && b.model != NULL && strcmp(b.model, "Compute Module 5") == 0);
	CHECK(b.maker != NULL && strcmp(b.maker, "Egoman") == 0);

	CHECK(dtv_sysinfo_decode_board_rev(0x00d04190u, &b));
	CHECK(b.mem_mib == 8192u && b.model != NULL && strcmp(b.model, "Raspberry Pi 500") == 0);

	CHECK(dtv_sysinfo_decode_board_rev(0x00d041a0u, &b));
	CHECK(b.mem_mib == 8192u && b.model != NULL &&
	      strcmp(b.model, "Compute Module 5 Lite") == 0);

	/* Reject invalid/old-style/reserved codes. */
	CHECK(!dtv_sysinfo_decode_board_rev(0u, &b));
	CHECK(!dtv_sysinfo_decode_board_rev(0x0000000fu, &b));
	CHECK(!dtv_sysinfo_decode_board_rev(0x00f04171u, &b)); /* memory code 7 reserved */

	/* Property query path. */
	dtv_sysinfo_init(&st, &ops, &fw);
	CHECK(dtv_sysinfo_read_board_rev(&st, &b));
	CHECK(fw.last_tag == DTV_SYSINFO_BOARD_REV_TAG && fw.last_bytes == 4u);
	CHECK(b.raw == 0x00d04171u && b.mem_mib == 8192u);
}

int main(void)
{
	test_v3d_mmu_above_4g();
	test_pcie2_inbound_above_4g();
	test_pcie1_nvme_inbound_above_4g();
	test_xhci_above_4g();
	test_nvme_above_4g();
	test_gem_above_4g();
	test_hvs_above_4g();
	test_hdmiaudio_dma40_above_4g();
	test_hevc_iommu2_above_4g();
	test_fw_mbox_under_1g();
	test_quota_and_metal_scaling();
	test_sysinfo_board_rev();

	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
