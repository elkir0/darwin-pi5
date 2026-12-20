/*
 * A fake ECAM bus and a fake BCM2712 PCIe 1 root complex, for the host test of
 * iokit/Kernel/arm/dtv_nvme_pci.c.  Built and run by tests/test_nvme.py, which compiles
 * this file with dtv_nvme_pci.c, dtv_pcie_ecam.c and dtv_pcie_brcm.c under ASan and UBSan.
 *
 * The fakes are strict on purpose: what the real hardware refuses, or what would be a bug
 * in the core, fails the test.
 *   - the ECAM fake holds a bus 0 with a host bridge, an xHCI and an NVMe controller, with
 *     the BAR sizing semantics of P/§6.2.5.1 (all ones written, the mask read back); it
 *     checks that the core assigned the NVMe BAR0 at the TOP of the mem32 window, that the
 *     xHCI's bottom-up assignment (made first, as DtvXHCI.cpp's glue does) was not
 *     disturbed, and that the command register ends with memory space and bus master;
 *   - the BCM2712 fake holds the root complex's registers, the SW_INIT reset controller,
 *     the RESCAL block and PCIe 2's status (read only: the fake has no write path for it),
 *     and an endpoint behind the RC's indirect configuration access (EXT_CFG_INDEX 0x9000 /
 *     EXT_CFG_DATA 0x8000).  An endpoint configuration access while the link is down fails
 *     the test (on the real RC it aborts the CPU: R/pcie-brcmstb.c:919-921); the link
 *     trains when the fake's clock reaches the scripted time after PERST# is released, or
 *     never (the empty connector); the MDIO busy bit clears when scripted, or never; RESCAL
 *     finishes when scripted, or never.  The test checks the register values the core
 *     wrote against Malum's (pcie_bcm2712.cpp, malum_platform.hpp at 95b707d), the reset
 *     sequence, the bounded time of an empty connector, and the coordinates the core
 *     returns.
 *
 * The clock is the fake's: every delay and sleep moves it.  Every check prints one line on
 * failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_nvme_pci.h"
#include "dtv_pcie_brcm.h"
#include "dtv_pcie_ecam.h"

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                           \
	do {                                                                       \
		checks++;                                                          \
		if (!(condition)) {                                                \
			failures++;                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
		}                                                                  \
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

/* ---- The fake ECAM bus (QEMU `virt`) -------------------------------------------------------- */

#define F_ECAM_BYTES 0x100000u /* bus 0: 32 devices of 32 KiB */
#define F_CFG_BYTES 0x1000u	/* one function's configuration space */
#define F_NVME_BAR_BYTES 0x4000u  /* the fake NVMe controller's BAR0: 16 KiB */
#define F_XHCI_BAR_BYTES 0x2000u  /* the fake xHCI's BAR0: 8 KiB */
#define F_MEM32_BASE 0x10000000ull
#define F_MEM32_SIZE 0x2eff0000ull

struct f_func {
	bool present;
	uint16_t vendor;
	uint16_t device;
	uint32_t class_code; /* 24 bits */
	uint32_t cmd;	     /* the command register, low half */
	uint64_t bar0;	     /* what the driver last wrote, without the type bits */
	uint64_t bar0_mask;  /* the readback when all ones are written */
	bool bar0_64;
	bool sizing;	     /* all ones were written: reads return the mask */
};

struct f_ecam {
	uint8_t cfg[F_ECAM_BYTES];
	struct f_func fn[32][8];
	uint64_t mem32_base;
	uint64_t mem32_size;
};

static struct f_ecam g_ecam;

static void f_ecam_func(struct f_ecam *e, uint32_t dev, uint32_t fn, uint16_t vendor,
			uint16_t device, uint32_t class_code, uint64_t bar_size, bool bar64)
{
	struct f_func *f = &e->fn[dev][fn];
	uint32_t off = (dev << 15) | (fn << 12);

	memset(f, 0, sizeof(*f));
	f->present = true;
	f->vendor = vendor;
	f->device = device;
	f->class_code = class_code;
	f->bar0_64 = bar64;
	f->bar0_mask = ~(bar_size - 1u);
	/* The header as a function reads it. */
	e->cfg[off + 0x00] = (uint8_t)vendor;
	e->cfg[off + 0x01] = (uint8_t)(vendor >> 8);
	e->cfg[off + 0x02] = (uint8_t)device;
	e->cfg[off + 0x03] = (uint8_t)(device >> 8);
	e->cfg[off + 0x08] = 0u; /* revision */
	e->cfg[off + 0x09] = (uint8_t)(class_code & 0xffu);
	e->cfg[off + 0x0a] = (uint8_t)((class_code >> 8) & 0xffu);
	e->cfg[off + 0x0b] = (uint8_t)((class_code >> 16) & 0xffu);
	e->cfg[off + 0x0e] = 0u; /* header type: single function */
}

static void f_ecam_init(void)
{
	memset(&g_ecam, 0, sizeof(g_ecam));
	g_ecam.mem32_base = F_MEM32_BASE;
	g_ecam.mem32_size = F_MEM32_SIZE;
	/* The host bridge, an xHCI (as QEMU's -device qemu-xhci) and the NVMe controller. */
	f_ecam_func(&g_ecam, 0u, 0u, 0x1b36u, 0x0008u, 0x060400u, 0u, false);
	f_ecam_func(&g_ecam, 2u, 0u, 0x1b36u, 0x000du, 0x0c0330u, F_XHCI_BAR_BYTES, true);
	f_ecam_func(&g_ecam, 3u, 0u, 0x1b36u, 0x0010u, DTV_NVME_PCI_CLASS_NVME,
		    F_NVME_BAR_BYTES, true);
}

static struct f_func *f_ecam_of(uint32_t off, uint32_t *reg)
{
	uint32_t dev = (off >> 15) & 0x1fu;
	uint32_t fn = (off >> 12) & 0x7u;

	*reg = off & 0xfffu;
	if (off >= F_ECAM_BYTES || !g_ecam.fn[dev][fn].present) {
		return NULL;
	}
	return &g_ecam.fn[dev][fn];
}

static uint32_t f_ecam_rd32(void *ctx, uint32_t off)
{
	uint32_t reg = 0u;
	struct f_func *f = f_ecam_of(off, &reg);
	uint32_t base = off & ~0xfffu;

	(void)ctx;
	if (f == NULL) {
		return 0xffffffffu; /* an absent function reads all ones (P/§6.2.1) */
	}
	if (reg == DTV_PCIE_ID) {
		return (uint32_t)f->vendor | ((uint32_t)f->device << 16);
	}
	if (reg == DTV_PCIE_CLASS) {
		return f->class_code << 8;
	}
	if (reg == DTV_PCIE_COMMAND) {
		return f->cmd;
	}
	if (reg == DTV_PCIE_HEADER) {
		return 0u;
	}
	if (reg == DTV_PCIE_BAR0) {
		uint64_t v = f->sizing ? f->bar0_mask : f->bar0;

		return (uint32_t)v | (f->bar0_64 ? DTV_PCIE_BAR_TYPE_64 : 0u);
	}
	if (reg == DTV_PCIE_BAR1 && f->bar0_64) {
		uint64_t v = f->sizing ? (f->bar0_mask >> 32) : (f->bar0 >> 32);

		return (uint32_t)v;
	}
	(void)base;
	return 0u;
}

static void f_ecam_wr32(void *ctx, uint32_t off, uint32_t val)
{
	uint32_t reg = 0u;
	struct f_func *f = f_ecam_of(off, &reg);

	(void)ctx;
	if (f == NULL) {
		fake_strict("a configuration write to an absent function at 0x%x", off);
		return;
	}
	if (reg == DTV_PCIE_COMMAND) {
		f->cmd = val & 0xffffu; /* the status half is read only here */
		return;
	}
	if (reg == DTV_PCIE_BAR0) {
		if (val == 0xffffffffu) {
			f->sizing = true;
		} else {
			f->sizing = false;
			f->bar0 = (f->bar0 & 0xffffffff00000000ull) |
				  (uint64_t)(val & DTV_PCIE_BAR_MEM_MASK);
		}
		return;
	}
	if (reg == DTV_PCIE_BAR1 && f->bar0_64) {
		if (val == 0xffffffffu) {
			f->sizing = true;
		} else {
			f->sizing = false;
			f->bar0 = (f->bar0 & 0xffffffffull) | ((uint64_t)val << 32);
		}
		return;
	}
	fake_strict("a configuration write at 0x%x (reg 0x%x) the fake does not model", off,
		    reg);
}

/* ---- The fake BCM2712 PCIe 1 (the Pi 5) ----------------------------------------------------- */

#define F_RC_BYTES 0x10000u
#define F_RST_BYTES 0x30u
#define F_RESCAL_BYTES 0x10u
#define F_EP_BYTES 0x1000u
#define F_TRAIN_NEVER 0xffffffffu

struct f_brcm {
	uint32_t rc[F_RC_BYTES / 4u];
	uint32_t rst[F_RST_BYTES / 4u];
	uint32_t rescal[F_RESCAL_BYTES / 4u];
	uint32_t rc2_status; /* PCIe 2's status word, READ ONLY */
	uint8_t ep[F_EP_BYTES]; /* the endpoint's configuration space */
	uint64_t clock_us;
	/* The script. */
	uint64_t train_at_us; /* when the link comes up after PERST# release; F_TRAIN_NEVER */
	bool perst_released;
	uint64_t perst_at_us;
	bool mdio_ok;	/* the MDIO busy bit clears */
	uint32_t mdio_polls; /* reads of MDIO_WR_DATA since the write */
	bool rescal_ok;	/* the RESCAL status bit sets */
	uint32_t rescal_polls;
	uint16_t ep_bar0_size;
	bool ep_bar0_64;
	uint32_t ep_cmd;
	uint64_t ep_bar0;	/* what the driver wrote */
	bool ep_sizing;
	/* What happened. */
	uint32_t rst_writes[8];
	uint32_t rst_write_off[8];
	uint32_t nrst_writes;
	uint32_t ep_accesses;	/* endpoint configuration accesses */
	bool ep_access_while_down;
	uint32_t last_index;
	uint32_t mdio_writes;
	uint8_t mdio_reg[16];
	uint16_t mdio_data[16];
	char log_text[4096];
};

static struct f_brcm g_brcm;

static void f_brcm_init(void)
{
	memset(&g_brcm, 0, sizeof(g_brcm));
	g_brcm.train_at_us = 30000u; /* the link trains 30 ms after PERST# release */
	g_brcm.mdio_ok = true;
	g_brcm.rescal_ok = true;
	g_brcm.ep_bar0_size = F_NVME_BAR_BYTES;
	g_brcm.ep_bar0_64 = true;
	/* The RC is strapped as a root complex; the link starts down. */
	g_brcm.rc[DTV_BRCM_PCIE_STATUS / 4u] = DTV_NVME_PCI_STATUS_RC_MODE;
	/* PCIe 2 (RP1) is up: the system runs from the USB disk behind it. */
	g_brcm.rc2_status = DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP;
	/* The endpoint: an NVMe controller. */
	g_brcm.ep[0x00] = 0x4du; /* vendor 0x144d */
	g_brcm.ep[0x01] = 0x14u;
	g_brcm.ep[0x02] = 0x08u; /* device 0xa808 */
	g_brcm.ep[0x03] = 0xa8u;
	g_brcm.ep[0x09] = (uint8_t)(DTV_NVME_PCI_CLASS_NVME & 0xffu);
	g_brcm.ep[0x0a] = (uint8_t)((DTV_NVME_PCI_CLASS_NVME >> 8) & 0xffu);
	g_brcm.ep[0x0b] = (uint8_t)((DTV_NVME_PCI_CLASS_NVME >> 16) & 0xffu);
}

static bool f_brcm_link_up(void)
{
	uint32_t st = g_brcm.rc[DTV_BRCM_PCIE_STATUS / 4u];

	return (st & (DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP)) ==
	       (DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP);
}

static void f_brcm_tick(uint32_t us)
{
	g_brcm.clock_us += us;
	if (g_brcm.perst_released && g_brcm.train_at_us != F_TRAIN_NEVER &&
	    g_brcm.clock_us - g_brcm.perst_at_us >= g_brcm.train_at_us) {
		g_brcm.rc[DTV_BRCM_PCIE_STATUS / 4u] |=
		    DTV_BRCM_PCIE_STATUS_DL_ACTIVE | DTV_BRCM_PCIE_STATUS_PHYLINKUP;
		/* LNKSTA (the high half of the dword at CAP_REGS + 0x10): gen 2, x1. */
		g_brcm.rc[(DTV_NVME_PCI_CAP_REGS + 0x10u) / 4u] |= 0x00120000u;
	}
}

/* The endpoint's configuration space, through the RC's indirect access. */
static uint32_t f_ep_rd32(uint32_t reg)
{
	uint32_t v;

	g_brcm.ep_accesses++;
	if (!f_brcm_link_up()) {
		g_brcm.ep_access_while_down = true;
		fake_strict("an endpoint configuration read at 0x%x while the link is down", reg);
		return 0xffffffffu;
	}
	if (reg == DTV_PCI_CFG_ID) {
		return (uint32_t)g_brcm.ep[0] | ((uint32_t)g_brcm.ep[1] << 8) |
		       ((uint32_t)g_brcm.ep[2] << 16) | ((uint32_t)g_brcm.ep[3] << 24);
	}
	if (reg == DTV_PCI_CFG_CLASS_REV) {
		return (uint32_t)g_brcm.ep[8] | ((uint32_t)g_brcm.ep[9] << 8) |
		       ((uint32_t)g_brcm.ep[10] << 16) | ((uint32_t)g_brcm.ep[11] << 24);
	}
	if (reg == DTV_PCI_CFG_CMD_STS) {
		return g_brcm.ep_cmd;
	}
	if (reg == DTV_PCI_CFG_BAR0) {
		uint64_t v = g_brcm.ep_sizing ? ~(uint64_t)(g_brcm.ep_bar0_size - 1u)
					      : g_brcm.ep_bar0;

		return (uint32_t)v | (g_brcm.ep_bar0_64 ? DTV_PCIE_BAR_TYPE_64 : 0u);
	}
	if (reg == DTV_PCI_CFG_BAR0 + 4u && g_brcm.ep_bar0_64) {
		uint64_t v = g_brcm.ep_sizing ? (~(uint64_t)(g_brcm.ep_bar0_size - 1u) >> 32)
					      : (g_brcm.ep_bar0 >> 32);

		return (uint32_t)v;
	}
	memcpy(&v, g_brcm.ep + reg, 4u);
	return v;
}

static void f_ep_wr32(uint32_t reg, uint32_t val)
{
	g_brcm.ep_accesses++;
	if (!f_brcm_link_up()) {
		g_brcm.ep_access_while_down = true;
		fake_strict("an endpoint configuration write at 0x%x while the link is down",
			    reg);
		return;
	}
	if (reg == DTV_PCI_CFG_CMD_STS) {
		g_brcm.ep_cmd = val & 0xffffu;
		return;
	}
	if (reg == DTV_PCI_CFG_BAR0) {
		if (val == 0xffffffffu) {
			g_brcm.ep_sizing = true;
		} else {
			g_brcm.ep_sizing = false;
			g_brcm.ep_bar0 = (g_brcm.ep_bar0 & 0xffffffff00000000ull) |
					 (uint64_t)(val & DTV_PCIE_BAR_MEM_MASK);
		}
		return;
	}
	if (reg == DTV_PCI_CFG_BAR0 + 4u && g_brcm.ep_bar0_64) {
		if (val == 0xffffffffu) {
			g_brcm.ep_sizing = true;
		} else {
			g_brcm.ep_sizing = false;
			g_brcm.ep_bar0 = (g_brcm.ep_bar0 & 0xffffffffull) |
					 ((uint64_t)val << 32);
		}
		return;
	}
	memcpy(g_brcm.ep + reg, &val, 4u);
}

static uint32_t f_brcm_rc_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	if (off >= F_RC_BYTES || (off & 3u) != 0u) {
		fake_strict("an RC read at 0x%x", off);
		return 0u;
	}
	if (off == DTV_BRCM_EXT_CFG_DATA ||
	    (off > DTV_BRCM_EXT_CFG_DATA && off < DTV_BRCM_EXT_CFG_DATA + 0x1000u)) {
		return f_ep_rd32(off - DTV_BRCM_EXT_CFG_DATA);
	}
	if (off == DTV_NVME_PCI_MDIO_WR_DATA && g_brcm.mdio_ok &&
	    (g_brcm.rc[off / 4u] & 0x80000000u) != 0u) {
		/* The busy bit clears after two polls. */
		if (++g_brcm.mdio_polls >= 2u) {
			g_brcm.rc[off / 4u] &= ~0x80000000u;
		}
	}
	return g_brcm.rc[off / 4u];
}

static void f_brcm_rc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	if (off >= F_RC_BYTES || (off & 3u) != 0u) {
		fake_strict("an RC write at 0x%x", off);
		return;
	}
	if (off == DTV_BRCM_EXT_CFG_INDEX) {
		g_brcm.last_index = val;
		g_brcm.rc[off / 4u] = val;
		return;
	}
	if (off >= DTV_BRCM_EXT_CFG_DATA && off < DTV_BRCM_EXT_CFG_DATA + 0x1000u) {
		f_ep_wr32(off - DTV_BRCM_EXT_CFG_DATA, val);
		return;
	}
	if (off == DTV_BRCM_PCIE_CTRL) {
		bool was = (g_brcm.rc[off / 4u] & DTV_NVME_PCI_CTRL_PERSTB) != 0u;
		bool now = (val & DTV_NVME_PCI_CTRL_PERSTB) != 0u;

		if (!was && now) {
			g_brcm.perst_released = true;
			g_brcm.perst_at_us = g_brcm.clock_us;
		}
		if (was && !now) {
			g_brcm.perst_released = false;
			/* A reset link: the training script starts over. */
			g_brcm.rc[DTV_BRCM_PCIE_STATUS / 4u] &=
			    ~(DTV_BRCM_PCIE_STATUS_DL_ACTIVE |
			      DTV_BRCM_PCIE_STATUS_PHYLINKUP);
		}
	}
	if (off == DTV_NVME_PCI_MDIO_WR_DATA && (val & 0x80000000u) != 0u) {
		g_brcm.mdio_polls = 0u;
		if (g_brcm.mdio_writes < 16u) {
			g_brcm.mdio_reg[g_brcm.mdio_writes] =
			    (uint8_t)g_brcm.rc[DTV_NVME_PCI_MDIO_ADDR / 4u];
			g_brcm.mdio_data[g_brcm.mdio_writes] = (uint16_t)val;
			g_brcm.mdio_writes++;
		}
	}
	g_brcm.rc[off / 4u] = val;
	f_brcm_tick(1u); /* a register write takes a moment */
}

static uint16_t f_brcm_rc_rd16(void *ctx, uint32_t off)
{
	uint32_t v = f_brcm_rc_rd32(ctx, off & ~3u);

	return (uint16_t)(v >> ((off & 2u) * 8u));
}

static void f_brcm_rc_wr16(void *ctx, uint32_t off, uint16_t val)
{
	uint32_t word = f_brcm_rc_rd32(ctx, off & ~3u);
	uint32_t shift = (off & 2u) * 8u;

	word = (word & ~(0xffffu << shift)) | ((uint32_t)val << shift);
	f_brcm_rc_wr32(ctx, off & ~3u, word);
}

static void f_brcm_rst_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	if (off >= F_RST_BYTES || (off & 3u) != 0u) {
		fake_strict("a reset-controller write at 0x%x", off);
		return;
	}
	if (g_brcm.nrst_writes < 8u) {
		g_brcm.rst_write_off[g_brcm.nrst_writes] = off;
		g_brcm.rst_writes[g_brcm.nrst_writes] = val;
		g_brcm.nrst_writes++;
	}
	g_brcm.rst[off / 4u] = val;
	f_brcm_tick(1u);
}

static uint32_t f_brcm_rescal_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	if (off >= F_RESCAL_BYTES || (off & 3u) != 0u) {
		fake_strict("a RESCAL read at 0x%x", off);
		return 0u;
	}
	if (off == 0x8u && g_brcm.rescal_ok && (g_brcm.rescal[0] & 1u) != 0u) {
		if (++g_brcm.rescal_polls >= 2u) {
			g_brcm.rescal[off / 4u] |= 1u;
		}
	}
	return g_brcm.rescal[off / 4u];
}

static void f_brcm_rescal_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	if (off >= F_RESCAL_BYTES || (off & 3u) != 0u) {
		fake_strict("a RESCAL write at 0x%x", off);
		return;
	}
	if (off == 0x0u && (val & 1u) != 0u) {
		g_brcm.rescal_polls = 0u;
		g_brcm.rescal[0x8u / 4u] &= ~1u;
	}
	g_brcm.rescal[off / 4u] = val;
	f_brcm_tick(1u);
}

static uint32_t f_brcm_rc2_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	if (off != DTV_BRCM_PCIE_STATUS) {
		fake_strict("a PCIe 2 read at 0x%x: only the status may be read", off);
		return 0u;
	}
	f_brcm_tick(1u);
	return g_brcm.rc2_status;
}

static void f_brcm_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us > 1000u) {
		fake_strict("a delay of %u us: more than a millisecond at a time", us);
	}
	f_brcm_tick(us);
}

static void f_brcm_sleep_ms(void *ctx, uint32_t ms)
{
	(void)ctx;
	f_brcm_tick((uint64_t)ms * 1000u);
}

static uint64_t f_brcm_now_us(void *ctx)
{
	(void)ctx;
	return g_brcm.clock_us;
}

static void f_brcm_log(void *ctx, const char *fmt, ...)
{
	va_list ap;
	size_t used;

	(void)ctx;
	used = strlen(g_brcm.log_text);
	if (used + 2u < sizeof(g_brcm.log_text)) {
		va_start(ap, fmt);
		vsnprintf(g_brcm.log_text + used, sizeof(g_brcm.log_text) - used - 1u, fmt, ap);
		va_end(ap);
	}
}

/* The ECAM fake's own clock ops (the QEMU path has no waits, but the ops must exist). */
static uint32_t f_ecam_cfg_rd32(void *ctx, uint32_t off)
{
	return f_ecam_rd32(ctx, off);
}

static void f_ecam_cfg_wr32(void *ctx, uint32_t off, uint32_t val)
{
	f_ecam_wr32(ctx, off, val);
}

static void f_null_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	(void)us;
}

static void f_null_sleep_ms(void *ctx, uint32_t ms)
{
	(void)ctx;
	(void)ms;
}

static uint64_t f_null_now_us(void *ctx)
{
	(void)ctx;
	return 0u;
}

static void f_null_log(void *ctx, const char *fmt, ...)
{
	(void)ctx;
	(void)fmt;
}

static const struct dtv_nvme_pci_ops f_ecam_ops = {
	f_ecam_cfg_rd32, f_ecam_cfg_wr32,
	NULL, NULL, NULL, NULL, /* no RC on QEMU */
	NULL, NULL, NULL, NULL,
	f_null_delay_us, f_null_sleep_ms, f_null_now_us, f_null_log,
};

static const struct dtv_nvme_pci_ops f_brcm_ops = {
	NULL, NULL, /* no ECAM on the Pi */
	f_brcm_rc_rd32, f_brcm_rc_wr32, f_brcm_rc_rd16, f_brcm_rc_wr16,
	f_brcm_rst_wr32, f_brcm_rescal_rd32, f_brcm_rescal_wr32, f_brcm_rc2_rd32,
	f_brcm_delay_us, f_brcm_sleep_ms, f_brcm_now_us, f_brcm_log,
};

/* ---- 1. QEMU: the NVMe controller on the ECAM bus ------------------------------------------ */

static void test_ecam_find_and_assign(void)
{
	struct dtv_nvme_pci_dev dev;
	struct dtv_pcie_ops ecam_ops = { f_ecam_cfg_rd32, f_ecam_cfg_wr32 };
	struct dtv_pcie_func xhci;
	struct dtv_pcie_bar xhci_bar;
	uint64_t xhci_addr = 0u;
	uint64_t expect;
	int rc;

	printf("== QEMU: the NVMe controller found, its BAR0 at the top of the mem32 window\n");
	f_ecam_init();
	memset(&dev, 0, sizeof(dev));

	/* The xHCI glue runs first, as DtvXHCI.cpp does: bottom-up from mem32_base. */
	rc = dtv_pcie_find_class(&ecam_ops, NULL, 0x0c0330u, &xhci);
	CHECK(rc == DTV_PCIE_OK);
	rc = dtv_pcie_bar0_size(&ecam_ops, NULL, &xhci, &xhci_bar);
	CHECK(rc == DTV_PCIE_OK);
	rc = dtv_pcie_bar0_assign(&ecam_ops, NULL, &xhci, &xhci_bar, F_MEM32_BASE, F_MEM32_SIZE,
				  &xhci_addr);
	CHECK(rc == DTV_PCIE_OK);
	CHECK(xhci_addr == F_MEM32_BASE);

	rc = dtv_nvme_pci_ecam(&f_ecam_ops, NULL, F_MEM32_BASE, F_MEM32_SIZE, &dev);
	if (rc != DTV_NVME_PCI_OK) {
		printf("   ecam answered %d\n", rc);
	}
	CHECK(rc == DTV_NVME_PCI_OK);
	CHECK(dev.vendor == 0x1b36u && dev.device == 0x0010u);
	CHECK(dev.bus == 0u && dev.dev == 3u && dev.fn == 0u);
	CHECK(dev.regs_size == F_NVME_BAR_BYTES);
	CHECK(dev.dma_offset == 0u);
	/* The top of the window, aligned down to the BAR's size. */
	expect = (F_MEM32_BASE + F_MEM32_SIZE) & ~(uint64_t)(F_NVME_BAR_BYTES - 1u);
	expect -= F_NVME_BAR_BYTES;
	CHECK(dev.regs_phys == expect);
	/* The xHCI's assignment is untouched, and the two do not collide. */
	CHECK(g_ecam.fn[2][0].bar0 == xhci_addr);
	CHECK(dev.regs_phys != xhci_addr);
	CHECK(dev.regs_phys >= xhci_addr + F_XHCI_BAR_BYTES);
	/* The NVMe function holds the assigned BAR and is enabled. */
	CHECK(g_ecam.fn[3][0].bar0 == dev.regs_phys);
	CHECK((g_ecam.fn[3][0].cmd & 0x6u) == 0x6u);
	/* Cut off: no bus master, its registers still there, the xHCI as it was. */
	{
		uint32_t xhci_cmd = g_ecam.fn[2][0].cmd;

		dtv_nvme_pci_master_off(&f_ecam_ops, NULL, &dev, true);
		CHECK((g_ecam.fn[3][0].cmd & 0x6u) == 0x2u);
		CHECK(g_ecam.fn[2][0].cmd == xhci_cmd);
	}
	/* The host bridge was never touched. */
	CHECK(g_ecam.fn[0][0].cmd == 0u && g_ecam.fn[0][0].bar0 == 0u);
}

static void test_ecam_refusals(void)
{
	struct dtv_nvme_pci_dev dev;
	int rc;

	printf("== QEMU: no NVMe function, and a window too small\n");
	f_ecam_init();
	g_ecam.fn[3][0].class_code = 0x028000u; /* a network controller, not NVMe */
	g_ecam.cfg[(3u << 15) + 0x0b] = 0x02u;
	rc = dtv_nvme_pci_ecam(&f_ecam_ops, NULL, F_MEM32_BASE, F_MEM32_SIZE, &dev);
	CHECK(rc == DTV_NVME_PCI_ENODEV);

	f_ecam_init();
	rc = dtv_nvme_pci_ecam(&f_ecam_ops, NULL, F_MEM32_BASE, F_NVME_BAR_BYTES / 2u, &dev);
	CHECK(rc == DTV_NVME_PCI_ENOSPC);
	/* The BAR was not left half-assigned. */
	CHECK(g_ecam.fn[3][0].bar0 == 0u);
}

/* ---- 2. The Pi 5: the PCIe 1 bring-up -------------------------------------------------------- */

static void test_brcm_bringup(void)
{
	struct dtv_nvme_pci_dev dev;
	uint32_t misc;
	int rc;

	printf("== the Pi 5: PCIe 1 brought up from reset, the endpoint configured, the\n"
	       "   inbound window for all of RAM\n");
	f_brcm_init();
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	if (rc != DTV_NVME_PCI_OK) {
		printf("   brcm answered %d; the log:\n%s", rc, g_brcm.log_text);
	}
	CHECK(rc == DTV_NVME_PCI_OK);
	CHECK(dev.regs_phys == DTV_NVME_PCI_BRCM_OUT_CPU);
	CHECK(dev.regs_size == F_NVME_BAR_BYTES);
	CHECK(dev.dma_offset == DTV_NVME_PCI_BRCM_IN_PCIE);
	CHECK(dev.vendor == 0x144du && dev.device == 0xa808u);
	CHECK(dev.link_gen == 2u && dev.link_width == 1u);
	/* The whole bring-up stayed well under the second the export may take. */
	CHECK(g_brcm.clock_us < 1000000ull);

	/* The reset sequence: deassert, then assert, then deassert (M/ bring_up_pcie1). */
	CHECK(g_brcm.nrst_writes == 3u);
	CHECK(g_brcm.rst_write_off[0] == 0x1cu && g_brcm.rst_writes[0] == (1u << 11));
	CHECK(g_brcm.rst_write_off[1] == 0x18u && g_brcm.rst_writes[1] == (1u << 11));
	CHECK(g_brcm.rst_write_off[2] == 0x1cu && g_brcm.rst_writes[2] == (1u << 11));
	/* RESCAL was skipped: PCIe 2's link is up (M/). */
	CHECK((g_brcm.rescal[0] & 1u) == 0u);
	/* The indirect configuration access used bus 1 (M/ ep_rd32: 1 << 20). */
	CHECK(g_brcm.last_index == (1u << 20));
	CHECK(g_brcm.ep_accesses > 0u);
	CHECK(!g_brcm.ep_access_while_down);

	/* The RC's setup values, as Malum writes them. */
	CHECK((g_brcm.rc[DTV_BRCM_PCIE_CTRL / 4u] & DTV_NVME_PCI_CTRL_PERSTB) != 0u);
	misc = g_brcm.rc[DTV_BRCM_MISC_CTRL / 4u];
	CHECK((misc & (1u << 12)) != 0u); /* SCB_ACCESS_EN */
	CHECK(((misc >> 27) & 0x1fu) >= 19u); /* the SCB size (M/ configure_bcm2712_inbound_dma) */
	CHECK((misc & (1u << 13)) != 0u && (misc & (1u << 10)) != 0u &&
	      (misc & (1u << 7)) != 0u); /* M/ brcm_pcie_setup */
	CHECK(((misc >> 20) & 3u) == 2u); /* MAX_BURST_SIZE 512 B */
	/* The inbound windows (M/ malum_platform.hpp configure_bcm2712_inbound_dma, and
	 * dtv_pcie_brcm_set_inbound_win writes the same values). */
	CHECK(g_brcm.rc[0x402cu / 4u] == 0x15u); /* RC_BAR1: 64 GiB */
	CHECK(g_brcm.rc[0x4030u / 4u] == 0x10u);
	CHECK(g_brcm.rc[0x40acu / 4u] == 1u); /* UBUS_BAR1_REMAP: CPU 0, ACCESS_EN */
	CHECK(g_brcm.rc[0x40b0u / 4u] == 0u);
	CHECK(g_brcm.rc[0x4034u / 4u] == 0x10u); /* RC_BAR2: 2 GiB at PCIe 0 */
	CHECK(g_brcm.rc[0x4038u / 4u] == 0u);
	CHECK(g_brcm.rc[0x40b4u / 4u] == 1u);
	CHECK(g_brcm.rc[0x40d4u / 4u] == 0x15u); /* RC_BAR4: 64 GiB at PCIe 0x10_00000000 */
	CHECK(g_brcm.rc[0x40d8u / 4u] == 0x10u);
	CHECK(g_brcm.rc[0x410cu / 4u] == 1u);
	CHECK(g_brcm.rc[0x4110u / 4u] == 0u);
	CHECK(g_brcm.rc[0x40dcu / 4u] == 0x11u); /* RC_BAR5: 4 GiB */
	CHECK(g_brcm.rc[0x40e0u / 4u] == 1u);
	CHECK(g_brcm.rc[0x4114u / 4u] == 1u);
	CHECK(g_brcm.rc[0x4118u / 4u] == 1u);
	CHECK(g_brcm.rc[0x40e4u / 4u] == 0xc000000fu); /* RC_BAR6: 1 GiB */
	CHECK(g_brcm.rc[0x40e8u / 4u] == 0u);
	CHECK(g_brcm.rc[0x411cu / 4u] == 0xc0000001u);
	CHECK(g_brcm.rc[0x4120u / 4u] == 0u);
	/* Outbound window 0: CPU 0x1b_00000000 -> PCIe 0 (M/ set_outbound_win0).  The
	 * encoding is 1 MiB-granular: base 0x1b000 MiB, limit 0x1bfff MiB, which decodes
	 * back to CPU 0x1b00000000 with a 4 GiB window. */
	CHECK(g_brcm.rc[DTV_NVME_PCI_MEM_WIN0_LO / 4u] == 0u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_MEM_WIN0_HI / 4u] == 0u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_MEM_WIN0_BASE_LIMIT / 4u] == 0xfff00000u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_MEM_WIN0_BASE_HI / 4u] == 0x1bu);
	CHECK(g_brcm.rc[DTV_NVME_PCI_MEM_WIN0_LIMIT_HI / 4u] == 0x1bu);
	/* The PHY setup: the page select and the seven MDIO writes (M/ post_setup_bcm2712). */
	CHECK(g_brcm.mdio_writes == 8u);
	CHECK(g_brcm.mdio_reg[0] == 0x1fu && g_brcm.mdio_data[0] == 0x1600u);
	CHECK(g_brcm.mdio_reg[1] == 0x16u && g_brcm.mdio_data[1] == 0x50b9u);
	CHECK(g_brcm.mdio_reg[7] == 0x1eu && g_brcm.mdio_data[7] == 0x0007u);
	CHECK((g_brcm.rc[DTV_NVME_PCI_PL_PHY_CTL15 / 4u] & 0xffu) == 0x12u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_UBUS_TIMEOUT / 4u] == 0x0b2d0000u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_RC_CONFIG_RETRY_TIMEOUT / 4u] == 0x0aba0000u);
	CHECK(g_brcm.rc[DTV_NVME_PCI_AXI_READ_ERROR_DATA / 4u] == 0xffffffffu);
	/* The link-training values (M/ brcm_pcie_start_link). */
	CHECK((g_brcm.rc[DTV_NVME_PCI_PRIV1_LINK_CAP / 4u] & 0xfu) == DTV_NVME_PCI_BRCM_GEN);
	CHECK((g_brcm.rc[DTV_BRCM_HARD_DEBUG / 4u] & DTV_NVME_PCI_HD_SERDES_IDDQ) == 0u);
	CHECK((g_brcm.rc[DTV_BRCM_HARD_DEBUG / 4u] &
	       (DTV_NVME_PCI_HD_REFCLK_OVRD_OUT | DTV_NVME_PCI_HD_REFCLK_OVRD_EN)) ==
	      (DTV_NVME_PCI_HD_REFCLK_OVRD_OUT | DTV_NVME_PCI_HD_REFCLK_OVRD_EN));
	CHECK((g_brcm.rc[DTV_NVME_PCI_PRIV1_ID_VAL3 / 4u] & 0xffffffu) == 0x060400u);
	/* The endpoint: BAR0 at PCIe 0, memory space and bus master on (M/). */
	CHECK(g_brcm.ep_bar0 == 0u);
	CHECK((g_brcm.ep_cmd & 0x6u) == 0x6u);
	/* The RC's type 1 header: bus numbers 0/1/1, the memory window forwarding BAR0. */
	CHECK(g_brcm.rc[DTV_PCI_CFG_BUS_NUM / 4u] == 0x00010100u);
	CHECK(g_brcm.rc[0x24u / 4u] == 0x0000fff0u);
	CHECK(g_brcm.rc[0x1cu / 4u] == 0x000000f0u);
	CHECK((g_brcm.rc[DTV_PCI_CFG_CMD_STS / 4u] & 0x6u) == 0x6u);
	/* Cut off: the endpoint masters the bus no more, the root complex is left as it was. */
	dtv_nvme_pci_master_off(&f_brcm_ops, NULL, &dev, false);
	CHECK((g_brcm.ep_cmd & 0x6u) == 0x2u);
	CHECK((g_brcm.rc[DTV_PCI_CFG_CMD_STS / 4u] & 0x6u) == 0x6u);
}

static void test_brcm_empty_connector(void)
{
	struct dtv_nvme_pci_dev dev;
	uint64_t spent;
	int rc;

	printf("== the Pi 5: an empty connector ends quietly, in bounded time, with no\n"
	       "   endpoint access\n");
	f_brcm_init();
	g_brcm.train_at_us = F_TRAIN_NEVER; /* nothing in the connector */
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	CHECK(rc == DTV_NVME_PCI_ETIMEDOUT);
	spent = g_brcm.clock_us;
	/* Bounded: the settle, the link timeout and the register moments, far under 1 s. */
	CHECK(spent < 1000000ull);
	CHECK(spent >= (uint64_t)DTV_NVME_PCI_LINK_TIMEOUT_MS * 1000u);
	/* No endpoint configuration access was made while the link was down. */
	CHECK(g_brcm.ep_accesses == 0u);
	CHECK(!g_brcm.ep_access_while_down);
	/* PERST# was released: the core did try to train the link. */
	CHECK(g_brcm.perst_released);
}

static void test_brcm_refusals(void)
{
	struct dtv_nvme_pci_dev dev;
	int rc;

	printf("== the Pi 5: a link that is already up is not reset; an endpoint that is not\n"
	       "   NVMe; an MDIO that never finishes; a RESCAL that never finishes\n");
	/* The link already up (a previous bring-up): no reset, no PERST# toggle, and the
	 * endpoint is still configured. */
	f_brcm_init();
	g_brcm.rc[DTV_BRCM_PCIE_STATUS / 4u] |= DTV_BRCM_PCIE_STATUS_DL_ACTIVE |
						 DTV_BRCM_PCIE_STATUS_PHYLINKUP;
	/* LNKSTA (the high half of the dword at CAP_REGS + 0x10): gen 2, x1. */
	g_brcm.rc[(DTV_NVME_PCI_CAP_REGS + 0x10u) / 4u] = 0x00120000u;
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	CHECK(rc == DTV_NVME_PCI_OK);
	CHECK(g_brcm.nrst_writes == 0u); /* no bridge reset */
	CHECK(dev.regs_phys == DTV_NVME_PCI_BRCM_OUT_CPU);
	CHECK(dev.link_gen == 2u && dev.link_width == 1u);

	/* An endpoint that is not an NVMe controller. */
	f_brcm_init();
	g_brcm.ep[0x0b] = 0x02u; /* class 0x020000: ethernet */
	g_brcm.ep[0x0a] = 0x00u;
	g_brcm.ep[0x09] = 0x00u;
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	CHECK(rc == DTV_NVME_PCI_ENODEV);
	/* The endpoint was not left enabled. */
	CHECK((g_brcm.ep_cmd & 0x6u) != 0x6u);

	/* The MDIO busy bit never clears. */
	f_brcm_init();
	g_brcm.mdio_ok = false;
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	CHECK(rc == DTV_NVME_PCI_ETIMEDOUT);
	CHECK(g_brcm.clock_us < 1000000ull);

	/* PCIe 2 down and RESCAL never finishing. */
	f_brcm_init();
	g_brcm.rc2_status = 0u;
	g_brcm.rescal_ok = false;
	memset(&dev, 0, sizeof(dev));
	rc = dtv_nvme_pci_brcm(&f_brcm_ops, NULL, &dev);
	CHECK(rc == DTV_NVME_PCI_ETIMEDOUT);
	CHECK((g_brcm.rescal[0] & 1u) == 0u); /* the start bit was cleared again */
	CHECK(g_brcm.clock_us < 1000000ull);
}

/* ---- The scenarios, in order ----------------------------------------------------------------- */

int main(void)
{
	test_ecam_find_and_assign();
	test_ecam_refusals();
	test_brcm_bringup();
	test_brcm_empty_connector();
	test_brcm_refusals();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
