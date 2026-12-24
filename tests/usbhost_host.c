/*
 * The cores of the way from the Pi 5's xHCI controllers to Apple's USB stack, on the host:
 *   dtv_pci_bridge.c    the configuration space of two functions that are not on a PCI bus,
 *   dtv_xhci_handoff.c  a controller the firmware left running, over a fake one,
 *   dtv_dma_window.c    the bus window of RP1 and the cache lines at the ends of a buffer,
 *   dtv_dwc3.c          what the Pi 5's device tree asks of the controllers' global registers.
 * Built and run by tests/test_usbhost.py under ASan and UBSan, and against copies with one line
 * broken, which must fail.  Every failed check prints one line under the name of its case; the last
 * line is "N checks, F failed".
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_dma_window.c"
#include "dtv_dwc3.c"
#include "dtv_pci_bridge.c"
#include "dtv_xhci_handoff.c"

static unsigned checks, failed;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failed++;                                                                  \
			printf("FAILED line %d: %s\n", __LINE__, #cond);                           \
		}                                                                                  \
	} while (0)

/* --- The bridge ------------------------------------------------------------------------------ */

#define HC0 0x1c00200000ull
#define HC1 0x1c00300000ull

static uint32_t r(const struct dtv_pci_bridge *b, uint32_t dev, uint32_t reg, uint32_t width)
{
	return dtv_pci_bridge_read(b, 0u, dev, 0u, reg, width);
}

static void w(struct dtv_pci_bridge *b, uint32_t dev, uint32_t reg, uint32_t width, uint32_t value)
{
	dtv_pci_bridge_write(b, 0u, dev, 0u, reg, width, value);
}

static void bridge_identity(void)
{
	const uint64_t cpu[2] = {HC0, HC1};
	struct dtv_pci_bridge b;

	printf("== bridge: what a scan of the bus finds\n");
	dtv_pci_bridge_init(&b, cpu);
	for (uint32_t dev = 0; dev < 2u; dev++) {
		CHECK(r(&b, dev, 0x00u, 4u) == 0x00011de4u);
		CHECK(r(&b, dev, 0x08u, 4u) == 0x0c033000u);
		CHECK(r(&b, dev, 0x0au, 2u) == 0x0c03u);
		CHECK(r(&b, dev, 0x0eu, 1u) == 0u); /* type 0, one function */
		CHECK((r(&b, dev, 0x06u, 2u) & 0x10u) == 0u && r(&b, dev, 0x34u, 1u) == 0u);
		CHECK(r(&b, dev, 0x3du, 1u) == 1u);
		CHECK(r(&b, dev, 0x60u, 1u) == 0x30u);
		CHECK(r(&b, dev, 0x100u, 4u) == 0u); /* no extended capability */
	}
	CHECK(r(&b, 2u, 0u, 4u) == 0xffffffffu && r(&b, 31u, 0u, 2u) == 0xffffu);
	CHECK(dtv_pci_bridge_read(&b, 0u, 0u, 1u, 0u, 4u) == 0xffffffffu);
	CHECK(dtv_pci_bridge_read(&b, 1u, 0u, 0u, 0u, 4u) == 0xffffffffu);
	CHECK(r(&b, 0u, 0x01u, 2u) == 0xffffffffu); /* misaligned */
	CHECK(r(&b, 0u, 0x00u, 3u) == 0xffffffffu);
}

static void bridge_bars(void)
{
	const uint64_t cpu[2] = {HC0, HC1};
	const uint64_t second[2] = {0, HC1};
	struct dtv_pci_bridge b;
	uint64_t phys = 0;

	printf("== bridge: the BARs are sized, placed in either order, and lead to their own "
	       "registers\n");
	dtv_pci_bridge_init(&b, cpu);
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0u, 4u, &phys)); /* not placed yet */
	w(&b, 0u, 0x10u, 4u, 0xffffffffu);
	CHECK(r(&b, 0u, 0x10u, 4u) == 0xfff00000u); /* 1 MiB, 32 bits, not prefetchable */
	for (uint32_t reg = 0x14u; reg < 0x28u; reg += 4u) {
		w(&b, 0u, reg, 4u, 0xffffffffu);
		CHECK(r(&b, 0u, reg, 4u) == 0u);
	}
	w(&b, 0u, 0x30u, 4u, 0xffffffffu);
	CHECK(r(&b, 0u, 0x30u, 4u) == 0u);

	w(&b, 0u, 0x10u, 4u, 0x40100000u); /* the first function above the second */
	w(&b, 1u, 0x10u, 4u, 0x40000000u);
	CHECK(dtv_pci_bridge_cpu(&b, 0u, 0x40100000u, 0x100000u, &phys) && phys == HC0);
	CHECK(dtv_pci_bridge_cpu(&b, 1u, 0x40000000u, 0x100000u, &phys) && phys == HC1);
	CHECK(dtv_pci_bridge_cpu(&b, 1u, 0x4000c120u, 4u, &phys) && phys == HC1 + 0xc120u);
	phys = 0x5a;
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x40000000u, 4u, &phys)); /* the other one's */
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x40100000u, 0x100001u, &phys));
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x401ffffcu, 8u, &phys));
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x40200000u, 4u, &phys));
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x40100000u, 0u, &phys));
	CHECK(!dtv_pci_bridge_cpu(&b, 2u, 0x40100000u, 4u, &phys));
	CHECK(phys == 0x5a);
	w(&b, 0u, 0x10u, 4u, 0x80000000u); /* placed outside the window: nothing is there */
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x80000000u, 4u, &phys));

	dtv_pci_bridge_init(&b, second); /* the first controller was not handed over */
	CHECK(r(&b, 0u, 0x00u, 4u) == 0xffffffffu);
	CHECK(r(&b, 1u, 0x00u, 4u) == 0x00011de4u);
	w(&b, 0u, 0x10u, 4u, 0x40000000u);
	CHECK(!dtv_pci_bridge_cpu(&b, 0u, 0x40000000u, 4u, &phys));
	w(&b, 1u, 0x10u, 4u, 0x40000000u); /* the first place, and still controller 1 */
	CHECK(dtv_pci_bridge_cpu(&b, 1u, 0x40000000u, 4u, &phys) && phys == HC1);
}

static void bridge_writes(void)
{
	const uint64_t cpu[2] = {HC0, HC1};
	struct dtv_pci_bridge b, before;

	printf("== bridge: only the writable bits change, whatever the width\n");
	dtv_pci_bridge_init(&b, cpu);
	w(&b, 0u, 0x04u, 2u, 0xffffu);
	CHECK(r(&b, 0u, 0x04u, 2u) == 0x0546u);
	CHECK(r(&b, 1u, 0x04u, 2u) == 0u);
	w(&b, 0u, 0x04u, 1u, 0u);
	CHECK(r(&b, 0u, 0x04u, 2u) == 0x0500u);
	w(&b, 0u, 0x3cu, 4u, 0xffffffffu);
	CHECK(r(&b, 0u, 0x3cu, 4u) == 0x000001ffu);
	w(&b, 0u, 0x60u, 2u, 0xffffu);
	CHECK(r(&b, 0u, 0x60u, 2u) == 0x3f30u);
	before = b;
	for (uint32_t reg = 0; reg < 0x1000u; reg += 4u) {
		dtv_pci_bridge_write(&b, 1u, 0u, 0u, reg, 4u, 0xffffffffu);
		dtv_pci_bridge_write(&b, 0u, 0u, 1u, reg, 4u, 0xffffffffu);
		dtv_pci_bridge_write(&b, 0u, 2u, 0u, reg, 4u, 0xffffffffu);
	}
	w(&b, 0u, 0x100u, 4u, 0xffffffffu);
	w(&b, 0u, 0x05u, 2u, 0xffffu); /* misaligned */
	CHECK(memcmp(&b, &before, sizeof(b)) == 0);
	w(&b, 0u, 0x00u, 4u, 0u);
	w(&b, 0u, 0x08u, 4u, 0u);
	CHECK(r(&b, 0u, 0x00u, 4u) == 0x00011de4u && r(&b, 0u, 0x08u, 4u) == 0x0c033000u);
}

/* --- A fake controller ------------------------------------------------------------------------ */

#define F_OP 0x20u
#define F_RT 0x2000u
#define F_DB 0x3000u

struct fake {
	uint32_t cap, hcs1, hcc1, rtsoff;
	uint32_t cmd, sts, iman;
	uint32_t halt_us;  /* from Run/Stop cleared to HCHalted; UINT32_MAX never */
	uint32_t reset_us; /* from HCRST written to the end of the reset; UINT32_MAX never */
	bool dies;	   /* the bus answers all ones once the reset is written */
	uint64_t now, halted_at, reset_at;
	bool halting, resetting, dead;
	unsigned writes;
	bool reset_while_running;
};

static void f_step(struct fake *f)
{
	if (f->halting && f->now >= f->halted_at) {
		f->halting = false;
		f->sts |= 1u;
	}
	if (f->resetting && f->now >= f->reset_at) {
		f->resetting = false;
		f->cmd = 0u;
		f->sts = 1u;
	}
}

static uint32_t f_rd(void *ctx, uint32_t off)
{
	struct fake *f = ctx;

	f_step(f);
	if (f->dead) {
		return 0xffffffffu;
	}
	switch (off) {
	case 0x00u:
		return f->cap;
	case 0x04u:
		return f->hcs1;
	case 0x10u:
		return f->hcc1;
	case 0x14u:
		return F_DB;
	case 0x18u:
		return f->rtsoff;
	case F_OP:
		return f->cmd;
	case F_OP + 4u:
		return f->sts;
	case F_RT + 0x20u:
		return f->iman;
	default:
		return 0u;
	}
}

static void f_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;

	f_step(f);
	f->writes++;
	if (off != F_OP) {
		return;
	}
	if ((val & 2u) != 0u) {
		if ((f->sts & 1u) == 0u) {
			f->reset_while_running = true;
		}
		f->cmd = val;
		f->sts |= 0x800u;
		f->resetting = f->reset_us != UINT32_MAX;
		f->reset_at = f->now + f->reset_us;
		f->dead = f->dies;
		return;
	}
	if ((f->cmd & 1u) != 0u && (val & 1u) == 0u) {
		f->halting = f->halt_us != UINT32_MAX;
		f->halted_at = f->now + f->halt_us;
	}
	f->cmd = val;
}

static void f_delay(void *ctx, uint32_t us)
{
	((struct fake *)ctx)->now += us;
}

static const struct dtv_xhci_handoff_ops f_ops = {{f_rd, f_wr}, f_delay};

/* RP1's controller as the firmware leaves it running: xHCI 1.10, 3 ports, 4 interrupters. */
static struct fake f_new(void)
{
	struct fake f;

	memset(&f, 0, sizeof(f));
	f.cap = 0x01100020u;
	f.hcs1 = 0x03000440u;
	f.hcc1 = 0x0238ffcdu;
	f.rtsoff = F_RT;
	f.cmd = 0x5u;
	f.sts = 0x18u;
	f.halt_us = 200u;
	f.reset_us = 2000u;
	return f;
}

static void handoff_good(void)
{
	struct fake f = f_new();
	struct dtv_xhci_handoff h;

	printf("== handoff: a controller left running is halted, then reset\n");
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_OK);
	CHECK(h.op == F_OP && h.rt == F_RT && h.db == F_DB && h.version == 0x0110u);
	CHECK(h.ports == 3u && h.interrupters == 4u && h.ac64);
	CHECK(h.sts_before == 0x18u && h.sts_after == 1u);
	CHECK(!f.reset_while_running && f.cmd == 0u && f.writes == 2u);

	f = f_new(); /* one that never ran */
	f.cmd = 0u;
	f.sts = 1u;
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_OK);
	CHECK(!f.reset_while_running && f.now < 5000u);
}

static void handoff_bad(void)
{
	struct fake f;
	struct dtv_xhci_handoff h;

	printf("== handoff: one that does not come back is refused, in bounded time\n");
	f = f_new();
	f.halt_us = UINT32_MAX;
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_ETIMEDOUT);
	CHECK(f.now >= 16000u && f.now <= 21000u); /* xHCI 5.4.1.1: 16 ms to halt */
	CHECK(f.writes == 1u);			   /* never reset while it runs */
	f = f_new();
	f.reset_us = UINT32_MAX;
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_ETIMEDOUT);
	CHECK(f.now >= 500000u && f.now <= 530000u);
	f = f_new();
	f.dies = true;
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_ETIMEDOUT);
	CHECK(f.now <= 530000u);

	printf("== handoff: what is not a usable controller is not written to\n");
	for (unsigned c = 0; c < 9u; c++) {
		int want = DTV_XHCI_HANDOFF_ENODEV;
		uint32_t map = 0x10000u;

		f = f_new();
		switch (c) {
		case 0u:
			f.dead = true;
			break;
		case 1u:
			f.cap = 0u;
			break;
		case 2u:
			f.cap = 0x01100010u; /* CAPLENGTH too short */
			break;
		case 3u:
			f.hcc1 &= ~1u; /* 32-bit addresses under a window above 4 GiB */
			break;
		case 4u:
			f.rtsoff = 0xffe0u; /* interrupter 0 past the mapping */
			break;
		case 5u:
			f.hcs1 = 0x00000440u; /* no port */
			break;
		case 6u:
			f.hcs1 = 0x03000040u; /* no interrupter */
			break;
		case 7u:
			f.cmd |= 2u; /* a reset under way */
			want = DTV_XHCI_HANDOFF_EBUSY;
			break;
		default:
			f.sts |= 0x800u; /* not ready */
			want = DTV_XHCI_HANDOFF_EBUSY;
			break;
		}
		CHECK(dtv_xhci_handoff_run(&f_ops, &f, map, true, &h) == want);
		CHECK(f.writes == 0u);
	}
	f = f_new();
	f.hcc1 &= ~1u;
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, false, &h) == DTV_XHCI_HANDOFF_OK);
}

static void handoff_pending(void)
{
	struct fake f = f_new();
	struct dtv_xhci_handoff h;

	printf("== handoff: an event that waits is told by IMAN, not by EINT\n");
	CHECK(dtv_xhci_handoff_run(&f_ops, &f, 0x10000u, true, &h) == DTV_XHCI_HANDOFF_OK);
	f.cmd = 0x5u;
	f.iman = 3u;
	CHECK(dtv_xhci_handoff_pending(&f_ops, &f, &h));
	f.iman = 2u; /* taken, though EINT stays */
	f.sts = 0x8u;
	CHECK(!dtv_xhci_handoff_pending(&f_ops, &f, &h));
	f.iman = 1u; /* masked */
	CHECK(!dtv_xhci_handoff_pending(&f_ops, &f, &h));
	f.iman = 3u;
	f.cmd = 0x1u; /* INTE off */
	CHECK(!dtv_xhci_handoff_pending(&f_ops, &f, &h));
	f.dead = true;
	CHECK(!dtv_xhci_handoff_pending(&f_ops, &f, &h));
}

/* --- The window ------------------------------------------------------------------------------- */

static void window_rp1(void)
{
	struct dtv_pcie_brcm_in_win wins[DTV_BRCM_NUM_IN_WINS];
	struct dtv_dma_window win = {7u, 7u, 7u, 7u};
	uint64_t bus = 0x77;

	printf("== window: RP1's, from the inbound windows of the root complex\n");
	memset(wins, 0, sizeof(wins));
	CHECK(!dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0u, 1u << 30, 64u));
	CHECK(win.size == 7u);	/* unchanged */
	wins[2].enabled = true; /* the 4 KiB of mip0 (RC_BAR3) */
	wins[2].pcie_addr = 0xfffffff000ull;
	wins[2].cpu_addr = 0x1000130000ull;
	wins[2].size = 0x1000u;
	wins[3].enabled = true; /* RC_BAR4: all of the memory at 64 GiB */
	wins[3].pcie_addr = 0x1000000000ull;
	wins[3].cpu_addr = 0u;
	wins[3].size = 0x1000000000ull;
	CHECK(dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0x80000u,
				       0x200000000ull - 0x80000u, 64u)); /* a board of 8 GiB */
	CHECK(dtv_dma_window_translate(&win, 0x3fb00000u, 0x4000u, &bus) && bus == 0x103fb00000ull);
	CHECK(dtv_dma_window_translate(&win, 0x1ffffc000ull, 0x4000u, &bus) &&
	      bus == 0x11ffffc000ull); /* above 4 GiB */
	CHECK(dtv_dma_window_last_bus(&win) == 0x1fffffffffull);
	CHECK((dtv_dma_window_last_bus(&win) >> 32) != 0u); /* a device of 32 lines cannot use it */
	bus = 0x77;
	CHECK(!dtv_dma_window_translate(&win, 0x1000000000ull, 1u, &bus));
	CHECK(!dtv_dma_window_translate(&win, 0xffffff000ull, 0x1001u, &bus));
	CHECK(!dtv_dma_window_translate(&win, UINT64_MAX, 2u, &bus));
	CHECK(!dtv_dma_window_translate(&win, 0x1000u, 0u, &bus));
	CHECK(bus == 0x77);

	/* The firmware's window at bus = cpu, beside or alone: the one above 4 GiB is taken first,
	 * wherever it stands, for the root port hides 0x80000000 to 0xbfffffff of the other. */
	wins[1].enabled = true;
	wins[1].size = 0x1000000000ull;
	CHECK(
	    dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0x80000u, 0xff000000u, 64u));
	CHECK(win.bus_base == 0x1000000000ull);
	wins[4] = wins[1];
	CHECK(
	    dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0x80000u, 0xff000000u, 64u));
	CHECK(win.bus_base == 0x1000000000ull);
	wins[3].enabled = false;
	CHECK(
	    dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0x80000u, 0xff000000u, 64u));
	CHECK(win.bus_base == 0u && win.size == 0x1000000000ull);
	wins[3].enabled = true;
	wins[1].enabled = false;

	/* Two windows that cover the memory only together are no window. */
	wins[3].size = 0x100000000ull;
	wins[4] = wins[3];
	wins[4].cpu_addr = 0x100000000ull;
	wins[4].pcie_addr = 0x1100000000ull;
	CHECK(!dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0u, 0x200000000ull, 64u));
	CHECK(dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0u, 0x100000000ull, 64u));
	CHECK(!dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0u, 1u << 30, 48u));
	CHECK(!dtv_dma_window_from_brcm(&win, wins, DTV_BRCM_NUM_IN_WINS, 0u, 1u << 30, 0u));

	dtv_dma_window_identity(&win);
	CHECK(dtv_dma_window_translate(&win, 0x140001234ull, 0x10u, &bus) && bus == 0x140001234ull);
	CHECK(!dtv_dma_window_shares_line(&win, 0x140001234ull, 3u)); /* coherent: no matter */
}

/*
 * What the predicate is for: memory with write-back lines, a device that writes [at, at + len) and
 * a processor that writes the bytes around it meanwhile.  prepare() cleans the segment, complete()
 * cleans and invalidates it, as IODMACommand does; the lines dirtied in between are written back
 * whole.
 */
#define M_BYTES 1024u
#define M_LINE 64u

static bool transfer_survives(uint32_t at, uint32_t len)
{
	uint8_t ram[M_BYTES], cache[M_BYTES];
	bool dirty[M_BYTES / M_LINE];
	uint32_t i;

	memset(ram, 0x11, sizeof(ram));
	memcpy(cache, ram, sizeof(ram));
	memset(dirty, 0, sizeof(dirty));
	for (i = 0; i < len; i++) { /* the device writes memory */
		ram[at + i] = 0xdd;
	}
	if (at > 0u) { /* the processor writes its neighbours in the cache */
		cache[at - 1u] = 0xcc;
		dirty[(at - 1u) / M_LINE] = true;
	}
	if (at + len < M_BYTES) {
		cache[at + len] = 0xcc;
		dirty[(at + len) / M_LINE] = true;
	}
	for (i = at / M_LINE; i <= (at + len - 1u) / M_LINE; i++) { /* clean and invalidate */
		if (dirty[i]) {
			memcpy(ram + i * M_LINE, cache + i * M_LINE, M_LINE);
			dirty[i] = false;
		}
		memcpy(cache + i * M_LINE, ram + i * M_LINE, M_LINE);
	}
	for (i = 0; i < len; i++) {
		if (cache[at + i] != 0xdd) {
			return false;
		}
	}
	return true;
}

static void window_lines(void)
{
	struct dtv_dma_window win = {0u, 0u, UINT64_MAX, M_LINE};
	unsigned lost = 0, kept = 0;

	printf(
	    "== window: a buffer that loses bytes to a shared cache line is one that is copied\n");
	for (uint32_t at = 0; at < 3u * M_LINE; at++) {
		for (uint32_t len = 1u; len <= 5u * M_LINE; len++) {
			bool shares = dtv_dma_window_shares_line(&win, 0x80000000ull + at, len);

			if (!transfer_survives(at, len)) {
				lost++;
				CHECK(shares);
			} else if (!shares) {
				kept++;
			}
			CHECK(shares == (at % M_LINE != 0u || (at + len) % M_LINE != 0u));
		}
	}
	CHECK(lost != 0u && kept == 15u);
	CHECK(!dtv_dma_window_shares_line(&win, 0x4000u, 0x4000u));
	CHECK(dtv_dma_window_shares_line(&win, 0x4000u, 8u)); /* a keyboard's report */
	CHECK(dtv_dma_window_shares_line(&win, 0x4008u, 0x4000u));
}

static void window_root_port(void)
{
	const struct dtv_dma_window flat = {0u, 0u, 0x1000000000ull, 64u};
	const struct dtv_dma_window high = {0u, 0x1000000000ull, 0x1000000000ull, 64u};
	const uint64_t gib = 1ull << 30;

	printf("== window: the memory a root port keeps from its devices\n");
	CHECK(dtv_dma_window_crosses(&flat, 0u, 4u * gib, 2u * gib, gib)); /* a 4 GiB board */
	CHECK(dtv_dma_window_crosses(&flat, 0u, 2u * gib + 1u, 2u * gib, gib));
	CHECK(!dtv_dma_window_crosses(&flat, 0u, 2u * gib, 2u * gib, gib));  /* it ends below */
	CHECK(!dtv_dma_window_crosses(&flat, 3u * gib, gib, 2u * gib, gib)); /* it begins above */
	CHECK(dtv_dma_window_crosses(&flat, 3u * gib - 1u, gib, 2u * gib, gib));
	CHECK(!dtv_dma_window_crosses(&high, 0u, 16u * gib, 2u * gib, gib)); /* the device tree's */
	CHECK(!dtv_dma_window_crosses(&flat, 0u, 4u * gib, 2u * gib, 0u));
	CHECK(!dtv_dma_window_crosses(&flat, 0u, 0u, 0u, gib));
}

/* --- The global registers -------------------------------------------------------------------- */

static uint32_t dwc[0x700 / 4]; /* 0xc100 to 0xc7ff */
static unsigned dwc_writes;

static uint32_t dwc_rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	return dwc[(off - 0xc100u) / 4u];
}

static void dwc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	dwc_writes++;
	dwc[(off - 0xc100u) / 4u] = val;
}

static const struct dtv_dwc3_ops dwc_ops = {dwc_rd32, dwc_wr32};

static void dwc_reset(uint32_t id, uint32_t fill)
{
	for (size_t i = 0; i < sizeof(dwc) / sizeof(dwc[0]); i++) {
		dwc[i] = fill;
	}
	dwc[(DTV_DWC3_GSNPSID - 0xc100u) / 4u] = id;
	dwc_writes = 0;
}

static void dwc3_bursts(void)
{
	struct dtv_dwc3_info info;

	printf("== dwc3: bursts out, and the limit of the AXI port\n");
	dwc_reset(0x5533330bu, 0u); /* RP1's */
	CHECK(dtv_dwc3_configure_bursts(&dwc_ops, NULL, &info) == DTV_DWC3_OK);
	CHECK(info.gtxthrcfg == 0x22080000u); /* by the packet, 2 of them, bursts of 8 */
	CHECK(info.gsbuscfg1 == 0x00000700u); /* 8 transfers, counted from 0 */
	CHECK(dwc_writes == 2u);
	CHECK(dtv_dwc3_configure_bursts(&dwc_ops, NULL, NULL) == DTV_DWC3_OK && dwc_writes == 2u);

	dwc_reset(0x5533330bu, 0xffffffffu); /* the other bits stay */
	CHECK(dtv_dwc3_configure_bursts(&dwc_ops, NULL, &info) == DTV_DWC3_OK);
	CHECK(info.gtxthrcfg == 0xf208ffffu && info.gsbuscfg1 == 0xfffff7ffu);

	dwc_reset(0x33313130u, 0u); /* a DWC_usb31 has other fields there */
	CHECK(dtv_dwc3_configure_bursts(&dwc_ops, NULL, NULL) == DTV_DWC3_OK && dwc_writes == 0u);
	dwc_reset(0u, 0u);
	CHECK(dtv_dwc3_configure_bursts(&dwc_ops, NULL, NULL) != DTV_DWC3_OK && dwc_writes == 0u);

	/* Our own stack's function writes what it always did, and nothing of the above. */
	dwc_reset(0x5533330bu, 0u);
	CHECK(dtv_dwc3_configure_host(&dwc_ops, NULL, &info) == DTV_DWC3_OK);
	CHECK(info.gtxthrcfg == 0u && info.gsbuscfg1 == 0x00000800u);
	CHECK(info.guctl1 == 0x000a8000u && info.gusb3pipectl0 == 0x10000000u);
}

int main(void)
{
	bridge_identity();
	bridge_bars();
	bridge_writes();
	handoff_good();
	handoff_bad();
	handoff_pending();
	window_rp1();
	window_lines();
	window_root_port();
	dwc3_bursts();
	printf("%u checks, %u failed\n", checks, failed);
	return failed == 0u ? EXIT_SUCCESS : EXIT_FAILURE;
}
