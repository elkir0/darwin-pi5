/*
 * A fake xHCI controller on a simulated clock, for a host test of the sleeps of the waits in
 * iokit/Kernel/arm/dtv_xhci.c: wait_flag, can_sleep and irq_was_late.  Built and run by
 * tests/test_xhci_sleep.py, which compiles this file with the core included, under ASan and
 * UBSan.  QEMU models neither the BCM2712's xHCI nor an interrupt that does not come.
 *
 * The core gets a struct dtv_xhci set up by hand: an event ring in memory, a register file in
 * an array, and a command or a bulk transfer pending, as handle_event needs it to end the
 * wait.  A script says what happens when, in microseconds since the wait began: the wait's own
 * event lands on the ring, an interrupt is taken, another event lands (a port change, a HID
 * report, a completion that is not the wait's), the port an attach call works on loses its
 * device, or an interrupt comes every so many microseconds with nothing on the ring.  The
 * clock moves only in delay_us, by its argument, and in irq_wait, to the next interrupt or to
 * the end of a nap of S_NAP_US; both apply the script on the way.  A step can also be set to
 * land between a look at the ring and what follows it, at the first op the wait calls once the
 * look is over: that is the window the count behind irq_seen is read for.
 *
 * What the ops answer is checked as much as what the core does: every irq_wait gets the count
 * read before the last look at the ring, WOKEN is answered only when an interrupt was taken
 * after that count and OVER only when none was, and an event that is not the wait's never ends
 * the wait.  Every check prints one line on failure, under the name of its case; the last line
 * is "N checks, F failed".  tests/test_xhci_sleep.py builds the same file against copies of
 * the core with one line broken, which must fail: that is the proof the tests bite.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_xhci.c"

#define S_OP_BASE 0x20u	    /* CAPLENGTH: the operational registers */
#define S_RT_BASE 0x1000u   /* RTSOFF: the runtime registers */
#define S_DB_BASE 0x2000u   /* DBOFF: the doorbell array */
#define S_REG_WORDS 0x1000u /* 16 KiB of register file */

#define S_NAP_US 2000u			      /* the nap of irq_wait */
#define S_QUICK_US (10u * DTV_XHCI_QUICK_IRQ) /* the quick polls before a wait may sleep */
#define S_RANDOM_RUNS 5000u
#define S_MAX_STEPS 256u
#define S_MAX_LOOKS 16u
#define S_MAX_DELAYS 512u
#define S_LOG_SIZE (16u * 1024u)

/* The root ports: the disk's, the one an attach call works on, the HID device's, another's. */
#define S_PORT_MSD 1u
#define S_PORT_ATTACH 2u
#define S_PORT_HID 3u
#define S_PORT_OTHER 4u
#define S_PORTS S_PORT_OTHER

#define S_SLOT_MSD 1u
#define S_SLOT_HID 2u
#define S_SLOT_OTHER 7u
#define S_BULK_DCI 9u /* the disk's Bulk IN endpoint, endpoint 5: 2 x 5 - 1 (X/§4.8.2) */
#define S_HID_DCI 3u  /* the HID unit's interrupt IN endpoint, endpoint 1 */
#define S_CMD_TRB 0x9000ull
#define S_BULK_TRB 0xa000ull
#define S_FOREIGN_TRB 0xb000ull
#define S_NO_INDEX 0xffffffffu

#define S_PORTSC(n) (S_OP_BASE + DTV_XHCI_PORTSC(n))
#define S_PORTSC_WORD(n) (S_PORTSC(n) / 4u)
#define S_PORTSC_ON (DTV_XHCI_PORTSC_CCS | DTV_XHCI_PORTSC_PED | DTV_XHCI_PORTSC_PP)

static unsigned int checks;
static unsigned int failures;
static const char *case_name = "";

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s %s:%d: %s\n", case_name, __func__, __LINE__, #condition);  \
		}                                                                                  \
	} while (0)

#define CASE(name)                                                                                 \
	do {                                                                                       \
		case_name = (name);                                                                \
		printf("== sleep: %s\n", case_name);                                               \
	} while (0)

static uint32_t log_count(const char *log, const char *needle)
{
	uint32_t n = 0u;
	const char *p = log;
	size_t len = strlen(needle);

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += len;
	}
	return n;
}

/* ---- The script ------------------------------------------------------------------------ */

enum step_kind {
	SK_COMPLETION,	 /* the wait's own event lands on the ring */
	SK_IRQ,		 /* an interrupt of the controller is taken */
	SK_PORT,	 /* a Port Status Change event for S_PORT_OTHER: a device was plugged */
	SK_HID,		 /* a HID report on the interrupt IN endpoint of the HID unit */
	SK_FOREIGN_CMD,	 /* a Command Completion Event for a TRB that is not the wait's */
	SK_FOREIGN_XFER, /* a Transfer Event of another slot */
	SK_GONE,	 /* the port an attach call works on loses its device, and says so */
};

struct step {
	uint64_t at; /* microseconds since the wait began; for a step of a look: no earlier */
	uint32_t kind;
	bool on_look; /* it lands between a look at the ring and what follows it */
	bool second;  /* and not before the second look since irq_count: the one before a sleep */
	bool applied;
	uint64_t done;	/* when it landed, in microseconds since the wait began */
	uint64_t until; /* when the delay or the nap it landed in ended: the next look */
	uint32_t adv;	/* the delays and the naps the wait had made when it landed */
	uint32_t index; /* the TRB of the event ring it landed in; S_NO_INDEX for an interrupt */
};

/* ---- The fake controller --------------------------------------------------------------- */

struct fake {
	/* The controller's registers, then its event ring. */
	uint32_t regs[S_REG_WORDS];
	uint32_t ring[DTV_XHCI_EVENT_TRBS][4];
	uint32_t ev_enq;
	uint32_t ev_cycle;
	/* The HID unit's interrupt IN ring and its report buffers. */
	uint32_t hid_ring[DTV_XHCI_HID_TRBS][4];
	uint8_t hid_reports[DTV_XHCI_HID_TRBS][DTV_XHCI_HID_REPORT_MAX];

	/* The clock, and the interrupts taken: what irq_count answers. */
	uint64_t clock;
	uint64_t origin; /* the clock when the wait began: the script is timed from here */
	uint64_t target; /* where the clock is going: where the delay or the nap in hand ends */
	uint32_t irqs;
	uint32_t
	    nap_us; /* how long irq_wait sleeps at most: S_NAP_US unless a script says shorter */
	bool naps;  /* irq_wait sleeps; else it answers POLL and the clock does not move */
	uint32_t storm_us; /* an interrupt every so many microseconds, 0: none */
	bool frozen;	   /* the clock the core reads stands still */
	/* X/§4.17.2: with `flags`, taking an interrupt raises Event Handler Busy, no other one is
	 * taken until the core has written the flag down with the dequeue pointer. */
	bool flags;
	bool busy;

	/* The script: its steps, and two lists of them, sorted by time: on the clock, and at the
	 * end of a look. */
	struct step pool[S_MAX_STEPS];
	uint32_t npool;
	struct step *steps[S_MAX_STEPS];
	uint32_t nsteps;
	uint32_t next; /* the first of the clock's steps not applied yet */
	struct step *looks[S_MAX_LOOKS];
	uint32_t nlooks;

	/* What the wait did. */
	uint32_t delays;
	uint32_t delay_len[S_MAX_DELAYS];
	uint32_t waits; /* the calls of irq_wait */
	uint32_t woken;
	uint32_t overs;
	uint32_t poll_answers;
	uint32_t at_once; /* WOKEN without moving the clock */
	uint32_t count_reads;
	uint32_t count_value;	   /* what the last irq_count answered */
	uint32_t looks_since_read; /* the looks at the ring since */
	uint32_t last_seen;	   /* the count the last irq_wait was given */
	uint32_t seen_faults;	   /* an irq_wait given another count, or called after no look */
	uint32_t nap_faults;	   /* an answer the script does not back */
	uint32_t strict;	   /* what no wait may do */
	bool in_look;
	uint32_t hid_seq; /* the HID reports landed so far: which of its TRBs they name */

	/* The log of the core, and the HID reports handed over. */
	char log[S_LOG_SIZE];
	uint32_t log_lines;
	uint32_t reports;
};

/* ---- The bench: the core over the fake ------------------------------------------------- */

struct bench {
	struct fake f;
	struct dtv_xhci x;
	bool bulk;	  /* the wait is for a bulk transfer, else for a command */
	uint32_t timeout; /* its bound */
	int rc;		  /* what wait_flag answered */
	uint64_t end;	  /* the clock when it returned, in microseconds since it began */
};

static struct bench b;

static void script_full(void)
{
	printf("FAIL %s: the script is full\n", case_name);
	exit(2);
}

static void *fake_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	struct fake *f = ctx;

	(void)size;
	(void)align;
	(void)bus;
	f->strict++; /* a wait allocates nothing */
	return NULL;
}

static void fake_dma_free(void *ctx, void *va, size_t size)
{
	struct fake *f = ctx;

	(void)va;
	(void)size;
	f->strict++;
}

static void fake_to_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len; /* host memory is coherent */
}

static void fake_from_device(void *ctx, const void *va, size_t len)
{
	struct fake *f = ctx;
	uintptr_t at = (uintptr_t)va;
	uintptr_t ring = (uintptr_t)f->ring;

	(void)len;
	if (at >= ring && at < ring + sizeof(f->ring)) {
		f->in_look = true; /* the core is looking at its event ring */
		f->looks_since_read++;
	}
}

static uint32_t fake_rd32(void *ctx, uint32_t off)
{
	struct fake *f = ctx;

	if ((off & 3u) != 0u || off / 4u >= S_REG_WORDS) {
		f->strict++;
		return DTV_XHCI_ALL_ONES;
	}
	return f->regs[off / 4u];
}

static void fake_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t word = off / 4u;

	if ((off & 3u) != 0u || word >= S_REG_WORDS) {
		f->strict++;
		return;
	}
	if (off >= S_PORTSC(1u) && off <= S_PORTSC(S_PORTS)) {
		uint32_t old = f->regs[word];

		/* X/§5.4.8: PED and the change bits are cleared by a 1 and kept by a 0; the rest of
		 * what is written is what the read carried of the read-only and RWS bits. */
		f->regs[word] = (val & DTV_XHCI_PORTSC_PRESERVE) |
				(old & DTV_XHCI_PORTSC_PED & ~val) |
				(old & DTV_XHCI_PORTSC_CHANGE & ~val);
		return;
	}
	if (off == S_RT_BASE + DTV_XHCI_IR0 + DTV_XHCI_ERDP_LO && (val & DTV_XHCI_ERDP_EHB) != 0u) {
		f->busy = false;
	}
	f->regs[word] = val;
}

static void fake_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	char buf[512];
	va_list ap;
	size_t used = strlen(f->log);
	size_t n;
	const char *p;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	n = strlen(buf);
	for (p = buf; *p != '\0'; p++) {
		if (*p == '\n') {
			f->log_lines++;
		}
	}
	if (used + n + 1u < sizeof(f->log)) {
		memcpy(f->log + used, buf, n + 1u);
	}
}

static void bench_hid_report(void *ctx, uint32_t unit, const uint8_t *report, uint32_t len)
{
	struct fake *f = ctx;

	(void)unit;
	(void)report;
	if (len != 8u) {
		f->strict++;
	}
	f->reports++;
}

/* The controller writes one event TRB at its enqueue pointer, with its cycle state. */
static uint32_t ring_put(struct fake *f, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
	uint32_t index = f->ev_enq;

	f->ring[index][0] = w0;
	f->ring[index][1] = w1;
	f->ring[index][2] = w2;
	f->ring[index][3] = w3 | f->ev_cycle;
	f->ev_enq++;
	if (f->ev_enq == DTV_XHCI_EVENT_TRBS) {
		f->ev_enq = 0;
		f->ev_cycle ^= 1u;
	}
	return index;
}

static void step_apply(struct fake *f, struct step *s)
{
	uint32_t index;
	uint64_t ptr;

	s->applied = true;
	s->done = f->clock - f->origin;
	s->until = f->target - f->origin;
	s->adv = f->delays + f->woken + f->overs;
	s->index = S_NO_INDEX;
	switch (s->kind) {
	case SK_IRQ:
		if (f->flags && f->busy) {
			break; /* the controller holds it back */
		}
		f->irqs++;
		f->busy = true;
		break;
	case SK_COMPLETION:
		if (b.bulk) {
			s->index = ring_put(
			    f, lo32(S_BULK_TRB), hi32(S_BULK_TRB), DTV_XHCI_CC_SUCCESS << 24,
			    DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_TRANSFER_EVT) |
				DTV_XHCI_TRB_SLOT(S_SLOT_MSD) | DTV_XHCI_TRB_EP(S_BULK_DCI));
		} else {
			s->index =
			    ring_put(f, lo32(S_CMD_TRB), hi32(S_CMD_TRB), DTV_XHCI_CC_SUCCESS << 24,
				     DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_COMMAND_EVT) |
					 DTV_XHCI_TRB_SLOT(S_SLOT_MSD));
		}
		break;
	case SK_PORT:
		f->regs[S_PORTSC_WORD(S_PORT_OTHER)] |= DTV_XHCI_PORTSC_CSC;
		s->index = ring_put(f, S_PORT_OTHER << 24, 0u, 0u,
				    DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_PORT_EVT));
		break;
	case SK_HID:
		index = f->hid_seq % (DTV_XHCI_HID_TRBS - 1u);
		memset(f->hid_reports[index], 0x5au, 8u); /* the device fills the buffer */
		f->hid_seq++;
		ptr = (uint64_t)(uintptr_t)f->hid_ring + DTV_XHCI_TRB_BYTES * index;
		s->index = ring_put(f, lo32(ptr), hi32(ptr), DTV_XHCI_CC_SUCCESS << 24,
				    DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_TRANSFER_EVT) |
					DTV_XHCI_TRB_SLOT(S_SLOT_HID) | DTV_XHCI_TRB_EP(S_HID_DCI));
		break;
	case SK_FOREIGN_CMD:
		s->index = ring_put(
		    f, lo32(S_FOREIGN_TRB), hi32(S_FOREIGN_TRB), DTV_XHCI_CC_SUCCESS << 24,
		    DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_COMMAND_EVT) | DTV_XHCI_TRB_SLOT(S_SLOT_OTHER));
		break;
	case SK_FOREIGN_XFER:
		s->index =
		    ring_put(f, lo32(S_FOREIGN_TRB), hi32(S_FOREIGN_TRB), DTV_XHCI_CC_SUCCESS << 24,
			     DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_TRANSFER_EVT) |
				 DTV_XHCI_TRB_SLOT(S_SLOT_OTHER) | DTV_XHCI_TRB_EP(S_BULK_DCI));
		break;
	case SK_GONE:
		f->regs[S_PORTSC_WORD(S_PORT_ATTACH)] =
		    (f->regs[S_PORTSC_WORD(S_PORT_ATTACH)] &
		     ~(DTV_XHCI_PORTSC_CCS | DTV_XHCI_PORTSC_PED)) |
		    DTV_XHCI_PORTSC_CSC;
		s->index = ring_put(f, S_PORT_ATTACH << 24, 0u, 0u,
				    DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_PORT_EVT));
		break;
	}
}

/* The next interrupt of the storm: after the clock, never on it. */
static uint64_t storm_next(const struct fake *f)
{
	uint64_t since = f->clock - f->origin;

	return f->origin + ((since / f->storm_us) + 1u) * f->storm_us;
}

/* Move the clock to `to`, the steps whose time is reached landing on the way, in order; a
 * step and an interrupt of the storm at the same time: the step first.  The caller says where
 * the delay or the nap in hand ends (f->target). */
static void fake_advance(struct fake *f, uint64_t to)
{
	for (;;) {
		struct step *s = NULL;
		uint64_t at = 0u;
		bool tick = false;

		if (f->next < f->nsteps && f->origin + f->steps[f->next]->at <= to) {
			s = f->steps[f->next];
			at = f->origin + s->at;
		}
		if (f->storm_us != 0u) {
			uint64_t t = storm_next(f);

			if (t <= to && (s == NULL || t < at)) {
				s = NULL;
				at = t;
				tick = true;
			}
		}
		if (s == NULL && !tick) {
			break;
		}
		f->clock = at;
		if (tick) {
			f->irqs++;
		} else {
			step_apply(f, s);
			f->next++;
		}
	}
	f->clock = to;
}

/* The clock's steps up to `to`, the interrupts of the storm left out. */
static void steps_to(struct fake *f, uint64_t to)
{
	while (f->next < f->nsteps && f->origin + f->steps[f->next]->at <= to) {
		f->clock = f->origin + f->steps[f->next]->at;
		step_apply(f, f->steps[f->next]);
		f->next++;
	}
}

/* A look at the ring ended: what was set to land between it and what follows it lands now. */
static void look_over(struct fake *f)
{
	uint32_t i;

	if (!f->in_look) {
		return;
	}
	f->in_look = false;
	f->target = f->clock; /* what lands now is seen by the next look, at the same time */
	for (i = 0u; i < f->nlooks; i++) {
		if (!f->looks[i]->applied && f->origin + f->looks[i]->at <= f->clock &&
		    (!f->looks[i]->second || f->looks_since_read >= 2u)) {
			step_apply(f, f->looks[i]);
		}
	}
}

/* The first interrupt after the clock: a step's, or the storm's; a step's at equal times. */
static bool next_irq(struct fake *f, uint64_t *at, bool *tick)
{
	uint64_t best = 0u;
	uint32_t i;
	bool found = false;

	*tick = false;
	if (f->flags && f->busy) {
		return false; /* held back */
	}
	for (i = f->next; i < f->nsteps; i++) {
		if (f->steps[i]->kind == SK_IRQ) {
			best = f->origin + f->steps[i]->at;
			found = true;
			break;
		}
	}
	if (f->storm_us != 0u) {
		uint64_t t = storm_next(f);

		if (!found || t < best) {
			best = t;
			found = true;
			*tick = true;
		}
	}
	*at = best;
	return found;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
	struct fake *f = ctx;

	look_over(f);
	if (f->delays < S_MAX_DELAYS) {
		f->delay_len[f->delays] = us;
	}
	f->delays++;
	f->target = f->clock + us;
	fake_advance(f, f->clock + us);
}

static uint64_t fake_now_us(void *ctx)
{
	struct fake *f = ctx;

	look_over(f);
	return f->frozen ? f->origin : f->clock;
}

static uint32_t fake_irq_count(void *ctx)
{
	struct fake *f = ctx;

	look_over(f);
	f->count_reads++;
	f->count_value = f->irqs;
	f->looks_since_read = 0u;
	return f->irqs;
}

/*
 * Sleep until an interrupt was taken after the count `seen`, for a nap at most.  An interrupt
 * that came after that count was read ends the sleep at once: the caller's look at the ring
 * is over, and what the interrupt announced may be on the ring already.
 */
static enum dtv_xhci_nap fake_irq_wait(void *ctx, uint32_t seen)
{
	struct fake *f = ctx;
	uint64_t at = 0u;
	bool tick = false;
	bool found;

	look_over(f);
	f->waits++;
	f->last_seen = seen;
	if (seen != f->count_value || f->looks_since_read == 0u) {
		f->seen_faults++; /* not the count read before the last look at the ring */
	}
	if (!f->naps) {
		f->poll_answers++;
		return DTV_XHCI_NAP_POLL;
	}
	if (f->irqs != seen) {
		f->woken++;
		f->at_once++;
		return DTV_XHCI_NAP_WOKEN;
	}
	found = next_irq(f, &at, &tick);
	if (found && at <= f->clock + f->nap_us) {
		f->target = at;
		if (tick) {
			/* What comes before the interrupt, then what lands with it: it is last. */
			fake_advance(f, at - 1u);
			steps_to(f, at);
			f->clock = at;
			f->irqs++;
		} else {
			fake_advance(f, at);
		}
		f->woken++;
		if (f->irqs == seen) {
			f->nap_faults++;
		}
		return DTV_XHCI_NAP_WOKEN;
	}
	f->target = f->clock + f->nap_us;
	fake_advance(f, f->clock + f->nap_us);
	f->overs++;
	if (f->irqs != seen) {
		f->nap_faults++;
	}
	return DTV_XHCI_NAP_OVER;
}

/* The ops of a caller whose wait can sleep until the controller's interrupt. */
static const struct dtv_xhci_ops sleep_ops = {
    fake_rd32,	   fake_wr32,	fake_dma_alloc, fake_dma_free,	fake_to_device, fake_from_device,
    fake_delay_us, fake_now_us, fake_log,	fake_irq_count, fake_irq_wait,
};

/* The ops of a caller without interrupts to wait for: the core must poll as it always did. */
static const struct dtv_xhci_ops poll_ops = {
    fake_rd32,	   fake_wr32,	fake_dma_alloc, fake_dma_free, fake_to_device, fake_from_device,
    fake_delay_us, fake_now_us, fake_log,	NULL,	       NULL,
};

/* Add a step to the script; the step it returns does not move. */
static struct step *step_add(struct fake *f, uint64_t at, uint32_t kind, bool on_look)
{
	struct step **list = on_look ? f->looks : f->steps;
	uint32_t count = on_look ? f->nlooks : f->nsteps;
	struct step *s;
	uint32_t i;

	if (f->npool >= S_MAX_STEPS || count >= (on_look ? S_MAX_LOOKS : S_MAX_STEPS)) {
		script_full();
	}
	s = &f->pool[f->npool++];
	*s = (struct step){
	    .at = at,
	    .kind = kind,
	    .on_look = on_look,
	    .index = S_NO_INDEX,
	};
	/* Sorted by time, the step added first at equal times: the event, then its interrupt. */
	for (i = count; i > 0u && list[i - 1u]->at > at; i--) {
		list[i] = list[i - 1u];
	}
	list[i] = s;
	if (on_look) {
		f->nlooks++;
	} else {
		f->nsteps++;
	}
	return s;
}

static void bench_reset(void)
{
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct dtv_xhci_hid *h = &x->hid[0];
	uint32_t port;

	memset(&b, 0, sizeof(b));
	x->ops = &sleep_ops;
	x->ctx = f;
	x->op = S_OP_BASE;
	x->rt = S_RT_BASE;
	x->db = S_DB_BASE;
	x->max_ports = S_PORTS;

	/* The event ring: empty, the consumer cycle state 1 (X/§4.9.2). */
	x->event.va = f->ring;
	x->event.bus = (uint64_t)(uintptr_t)f->ring;
	x->event.size = sizeof(f->ring);
	x->event_cycle = 1u;
	f->ev_cycle = 1u;

	/* Every port has its device, enabled; another one was just plugged. */
	for (port = 1u; port <= S_PORTS; port++) {
		f->regs[S_PORTSC_WORD(port)] = S_PORTSC_ON;
	}
	f->regs[S_PORTSC_WORD(S_PORT_OTHER)] |= DTV_XHCI_PORTSC_CSC;

	/* The HID unit: bound on its port, one interrupt IN ring and its report buffers. */
	h->present = true;
	h->slot = S_SLOT_HID;
	h->port = S_PORT_HID;
	h->dci = S_HID_DCI;
	h->report_len = 8u;
	h->intr.mem.va = f->hid_ring;
	h->intr.mem.bus = (uint64_t)(uintptr_t)f->hid_ring;
	h->intr.mem.size = sizeof(f->hid_ring);
	h->intr.ntrbs = DTV_XHCI_HID_TRBS;
	h->intr.cycle = 1u;
	h->reports.va = f->hid_reports;
	h->reports.bus = (uint64_t)(uintptr_t)f->hid_reports;
	h->reports.size = sizeof(f->hid_reports);
	x->hid_report = bench_hid_report;
	x->hid_report_ctx = f;

	/* The disk, on its port, and a nap of the full length. */
	x->msd_present = true;
	x->msd_slot = S_SLOT_MSD;
	x->msd_port = S_PORT_MSD;
	f->nap_us = S_NAP_US;
	f->naps = true;
}

/* A new wait over a new script: the ring, the log and the counters of the core go on. */
static void fake_new_wait(struct fake *f)
{
	memset(f->pool, 0, sizeof(f->pool));
	f->npool = 0u;
	f->nsteps = 0u;
	f->next = 0u;
	f->nlooks = 0u;
	f->storm_us = 0u;
	f->in_look = false;
	f->delays = 0u;
	memset(f->delay_len, 0, sizeof(f->delay_len));
	f->waits = 0u;
	f->woken = 0u;
	f->overs = 0u;
	f->poll_answers = 0u;
	f->at_once = 0u;
	f->count_reads = 0u;
	f->count_value = 0u;
	f->looks_since_read = 0u;
	f->last_seen = 0u;
	f->seen_faults = 0u;
	f->nap_faults = 0u;
	f->reports = 0u;
}

static const bool *bench_arm(bool bulk)
{
	struct dtv_xhci *x = &b.x;

	b.bulk = bulk;
	if (bulk) {
		x->bulk_pending = true;
		x->bulk_done = false;
		x->bulk_trb_count = 1u;
		x->bulk_trbs[0] = S_BULK_TRB;
		x->bulk_trb_off[0] = 0u;
		x->bulk_trb_len[0] = 512u;
		x->bulk_dci = S_BULK_DCI;
		return &x->bulk_done;
	}
	x->cmd_pending = true;
	x->cmd_done = false;
	x->cmd_trb = S_CMD_TRB;
	return &x->cmd_done;
}

/* One wait over the script: the clock it begins at is the origin of the script's times. */
static int bench_wait(bool bulk, uint32_t timeout_us)
{
	const bool *flag = bench_arm(bulk);

	b.f.origin = b.f.clock;
	b.timeout = timeout_us;
	b.rc = wait_flag(&b.x, flag, timeout_us);
	b.end = b.f.clock - b.f.origin;
	look_over(&b.f); /* what waited for the end of the last look lands now */
	return b.rc;
}

/* How many times the wait moved the clock. */
static uint32_t advances(void)
{
	return b.f.delays + b.f.woken + b.f.overs;
}

/* The turns a wait makes when the clock stands still: those that delays of DTV_XHCI_STEP_US
 * fit in its timeout, the quick polls, and the last one. */
static uint32_t polls_of(uint32_t timeout_us)
{
	return timeout_us / DTV_XHCI_STEP_US + DTV_XHCI_QUICK_POLLS + 1u;
}

/* The core took the event off the ring: its dequeue pointer went past it. */
static bool step_consumed(const struct step *s)
{
	return s->applied && s->index < DTV_XHCI_EVENT_TRBS && b.x.event_deq > s->index;
}

/* The delays of a wait that polls: the first DTV_XHCI_QUICK_POLLS 10 us, the rest 100 us. */
static bool delays_poll(void)
{
	uint32_t i;

	for (i = 0u; i < b.f.delays && i < S_MAX_DELAYS; i++) {
		if (b.f.delay_len[i] != (i < DTV_XHCI_QUICK_POLLS ? 10u : DTV_XHCI_STEP_US)) {
			return false;
		}
	}
	return true;
}

static void check_no_fault(void)
{
	CHECK(b.f.seen_faults == 0u); /* irq_seen: the count read before the last look */
	CHECK(b.f.nap_faults == 0u);
	CHECK(b.f.strict == 0u);
}

/* ---- The cases ------------------------------------------------------------------------- */

/* 1. Ops without irq_count and irq_wait: the same number and lengths of delays as before. */
static void case_poll_ops(bool success)
{
	struct fake *f = &b.f;
	struct step *s = NULL;
	int rc;

	bench_reset();
	b.x.ops = &poll_ops;
	if (success) {
		s = step_add(f, 650u, SK_COMPLETION, false);
	}
	rc = bench_wait(false, 3000u);
	CHECK(rc == (success ? DTV_XHCI_OK : DTV_XHCI_ETIMEDOUT));
	CHECK(f->count_reads == 0u && f->waits == 0u);
	CHECK(delays_poll());
	if (success) {
		CHECK(f->delays == DTV_XHCI_QUICK_POLLS + 5u); /* 20 of 10 us, 5 of 100: 700 us */
		CHECK(b.end == 700u);
		CHECK(step_consumed(s));
	} else {
		CHECK(f->delays == DTV_XHCI_QUICK_POLLS + 28u); /* 20 of 10 us, 28 of 100: 3 ms */
		CHECK(b.end == 3000u);
		CHECK(s == NULL);
	}
	CHECK(b.x.irq_late == 0u && b.x.irq_late_run == 0u && !b.x.attach_lost);
	CHECK(b.x.other_events == 0u);
	check_no_fault();
}

/* 2. The event and its interrupt at 500 us: three delays, one nap, success. */
static void case_nap(bool bulk)
{
	struct fake *f = &b.f;
	struct step *s;
	int rc;

	bench_reset();
	s = step_add(f, 500u, SK_COMPLETION, false);
	step_add(f, 500u, SK_IRQ, false);
	rc = bench_wait(bulk, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(f->delays == DTV_XHCI_QUICK_IRQ); /* at most three, then the sleep */
	CHECK(f->delay_len[0] == 10u && f->delay_len[1] == 10u && f->delay_len[2] == 10u);
	CHECK(f->waits == 1u && f->woken == 1u && f->overs == 0u && f->at_once == 0u);
	CHECK(b.end <= 510u);
	CHECK(b.end == 500u);
	CHECK(step_consumed(s));
	CHECK(b.x.irq_late == 0u && b.x.irq_late_run == 0u);
	CHECK(b.x.irq_seen == 1u);
	CHECK(f->count_reads == DTV_XHCI_QUICK_IRQ + 2u); /* one per turn, the last included */
	CHECK(f->last_seen == 0u);
	check_no_fault();
}

/* 3. The event and its interrupt land between the look at the ring and the sleep. */
static void case_between(void)
{
	struct fake *f = &b.f;
	struct step *s;
	int rc;

	/* After the look of the drain: the look before the sleep finds it, and there is no sleep. */
	bench_reset();
	s = step_add(f, 30u, SK_COMPLETION, true);
	step_add(f, 30u, SK_IRQ, true);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(f->delays == 3u && f->waits == 0u);
	CHECK(b.end == 30u);
	CHECK(step_consumed(s));
	CHECK(b.x.irq_late == 0u && b.x.irq_late_run == 0u);
	check_no_fault();

	/* After that one: irq_wait gets the count read before both, finds the interrupt taken
	 * since, and answers WOKEN without moving the clock. */
	bench_reset();
	s = step_add(f, 30u, SK_COMPLETION, true);
	s->second = true;
	step_add(f, 30u, SK_IRQ, true)->second = true;
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(f->delays == 3u);
	CHECK(f->waits == 1u && f->woken == 1u && f->at_once == 1u && f->overs == 0u);
	CHECK(b.end == 30u);
	CHECK(f->last_seen == 0u); /* the count read before the look */
	CHECK(s->done == 30u);
	CHECK(step_consumed(s));
	CHECK(b.x.irq_late == 0u && b.x.irq_late_run == 0u);
	CHECK(b.x.irq_seen == 1u);
	CHECK(f->count_reads == 5u);
	check_no_fault();

	/* The same after the very first look, during the quick polls: found by the next one. */
	bench_reset();
	s = step_add(f, 0u, SK_COMPLETION, true);
	step_add(f, 0u, SK_IRQ, true);
	rc = bench_wait(true, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 10u);
	CHECK(f->delays == 1u && f->waits == 0u);
	CHECK(step_consumed(s));
	CHECK(b.x.irq_late == 0u);
	check_no_fault();
}

/* An event is found by a quick poll before its interrupt, whose flag goes up after the poll took
 * it down: without the write before the sleep, the wait's own interrupt would be held back. */
static void case_flag(void)
{
	struct fake *f = &b.f;
	struct step *s;
	int rc;

	bench_reset();
	f->flags = true;
	step_add(f, 5u, SK_PORT, false);
	step_add(f, 12u, SK_IRQ, false);
	s = step_add(f, 500u, SK_COMPLETION, false);
	step_add(f, 500u, SK_IRQ, false);
	rc = bench_wait(true, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 500u);
	CHECK(f->waits == 1u && f->woken == 1u && f->overs == 0u);
	CHECK(b.x.irq_late == 0u);
	CHECK(step_consumed(s));
	check_no_fault();
}

/* The clock stands still: the count of the turns ends the wait. */
static void case_frozen(void)
{
	bench_reset();
	b.f.frozen = true;
	CHECK(bench_wait(false, 5000u) == DTV_XHCI_ETIMEDOUT);
	CHECK(advances() == polls_of(5000u) - 1u);
	check_no_fault();
}

/* 4. An event without its interrupt: found after one nap, and counted late. */
static void case_late(void)
{
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct step *s;
	struct step *p;
	int rc;

	bench_reset();
	s = step_add(f, 500u, SK_COMPLETION, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(f->delays == 3u && f->waits == 1u && f->overs == 1u && f->woken == 0u);
	CHECK(b.end == S_QUICK_US + S_NAP_US); /* one nap */
	CHECK(x->irq_late == 1u && x->irq_late_run == 1u);
	CHECK(f->log_lines == 1u);
	CHECK(log_count(f->log, "an event without its interrupt (1 so far)") == 1u);
	CHECK(step_consumed(s));
	CHECK(x->irq_seen == 0u);
	check_no_fault();

	/* An interrupt taken after that puts the run back to 0: the next wait's nap is woken. */
	fake_new_wait(f);
	s = step_add(f, 500u, SK_COMPLETION, false);
	step_add(f, 500u, SK_IRQ, false);
	rc = bench_wait(true, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(f->waits == 1u && f->woken == 1u && f->at_once == 0u);
	CHECK(b.end == 500u);
	CHECK(step_consumed(s));
	CHECK(x->irq_late == 1u && x->irq_late_run == 0u);
	CHECK(f->log_lines == 1u);
	check_no_fault();

	/* The same within one wait: another event without its interrupt, then the wait's own
	 * with it. */
	bench_reset();
	p = step_add(f, 100u, SK_PORT, false);
	s = step_add(f, 2500u, SK_COMPLETION, false);
	step_add(f, 2500u, SK_IRQ, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 2500u);
	CHECK(f->waits == 2u && f->overs == 1u && f->woken == 1u);
	CHECK(step_consumed(p) && step_consumed(s));
	CHECK(x->irq_late == 1u && x->irq_late_run == 0u);
	CHECK(f->log_lines == 1u);
	CHECK(x->other_events == 1u);
	check_no_fault();
}

/* 5. Three interrupts missing in a row: the log says so, and the later waits poll. */
static void case_run(void)
{
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct step *s;
	uint32_t k;
	int rc;

	bench_reset();
	for (k = 1u; k <= DTV_XHCI_LATE_RUN; k++) {
		fake_new_wait(f);
		s = step_add(f, 500u, SK_COMPLETION, false);
		rc = bench_wait(k == 2u, 10000u);
		CHECK(rc == DTV_XHCI_OK);
		CHECK(b.end == S_QUICK_US + S_NAP_US);
		CHECK(f->delays == 3u && f->waits == 1u && f->overs == 1u);
		CHECK(step_consumed(s));
		CHECK(x->irq_late == k && x->irq_late_run == k);
		CHECK(f->log_lines == k);
	}
	CHECK(log_count(f->log, "an event without its interrupt") == DTV_XHCI_LATE_RUN - 1u);
	CHECK(strstr(f->log, "3 interrupts missing in a row, the waits poll") != NULL);

	/* The waits that follow never call irq_wait: they poll as without the ops. */
	for (k = 0u; k < 2u; k++) {
		fake_new_wait(f);
		s = step_add(f, 500u, SK_COMPLETION, false);
		if (k == 0u) {
			step_add(f, 500u, SK_IRQ,
				 false); /* even an interrupt changes nothing now */
		}
		rc = bench_wait(k == 1u, 10000u);
		CHECK(rc == DTV_XHCI_OK);
		CHECK(b.end == 500u);
		CHECK(f->waits == 0u);
		CHECK(delays_poll());
		CHECK(f->delays == DTV_XHCI_QUICK_POLLS + 3u); /* 20 of 10 us, 3 of 100 */
		CHECK(step_consumed(s));
		CHECK(x->irq_late == DTV_XHCI_LATE_RUN && x->irq_late_run == DTV_XHCI_LATE_RUN);
		CHECK(f->log_lines == DTV_XHCI_LATE_RUN);
	}
	fake_new_wait(f);
	rc = bench_wait(false, 1500u);
	CHECK(rc == DTV_XHCI_ETIMEDOUT);
	CHECK(b.end == 1500u);
	CHECK(f->waits == 0u);
	CHECK(delays_poll());
	CHECK(f->log_lines == DTV_XHCI_LATE_RUN);
	check_no_fault();
}

/* 6. Interrupts for other events while the wait goes on: counted, and not an end. */
static void case_other(void)
{
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct step *p;
	struct step *h;
	struct step *s;
	uint32_t k;
	int rc;

	/* A port change and a HID report, each with its interrupt, then the wait's event. */
	bench_reset();
	p = step_add(f, 100u, SK_PORT, false);
	step_add(f, 100u, SK_IRQ, false);
	h = step_add(f, 300u, SK_HID, false);
	step_add(f, 300u, SK_IRQ, false);
	s = step_add(f, 900u, SK_COMPLETION, false);
	step_add(f, 900u, SK_IRQ, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 900u);
	CHECK(x->other_events == 2u);
	CHECK(x->port_events == 1u && x->port_changed[0] == (1u << (S_PORT_OTHER - 1u)));
	CHECK(f->reports == 1u && x->hid[0].reports_seen == 1u);
	CHECK(step_consumed(p) && step_consumed(h) && step_consumed(s));
	CHECK(f->delays == 3u && f->waits == 3u && f->woken == 3u && f->overs == 0u);
	CHECK(x->irq_late == 0u && x->irq_late_run == 0u);
	check_no_fault();

	/* Without their interrupts: found with the wait's event, and not late. */
	bench_reset();
	p = step_add(f, 100u, SK_PORT, false);
	h = step_add(f, 300u, SK_HID, false);
	s = step_add(f, 900u, SK_COMPLETION, false);
	step_add(f, 900u, SK_IRQ, false);
	rc = bench_wait(true, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 900u);
	CHECK(x->other_events == 2u && f->reports == 1u);
	CHECK(f->waits == 1u && f->woken == 1u);
	CHECK(step_consumed(p) && step_consumed(h) && step_consumed(s));
	CHECK(x->irq_late == 0u && x->irq_late_run == 0u);
	check_no_fault();

	/* Sixty of them, one every ten microseconds: each wakes the wait, which goes on. */
	bench_reset();
	for (k = 0u; k < 60u; k++) {
		step_add(f, 100u + 10u * k, (k & 1u) != 0u ? SK_HID : SK_PORT, false);
		step_add(f, 100u + 10u * k, SK_IRQ, false);
	}
	s = step_add(f, 2000u, SK_COMPLETION, false);
	step_add(f, 2000u, SK_IRQ, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(b.end == 2000u);
	CHECK(x->other_events == 60u && f->reports == 30u && x->port_events == 30u);
	CHECK(f->waits == 61u && f->woken == 61u && f->overs == 0u);
	CHECK(step_consumed(s));
	CHECK(x->irq_late == 0u && x->irq_late_run == 0u);
	check_no_fault();
}

enum nap_mode { NAP_SLEEP, NAP_POLL, NAP_NONE };

static void set_nap_mode(enum nap_mode mode)
{
	b.x.ops = mode == NAP_NONE ? &poll_ops : &sleep_ops;
	b.f.naps = mode != NAP_POLL;
}

/* 7. No event ever: ETIMEDOUT no sooner than the timeout, no later than a nap more. */
static void case_never(void)
{
	static const uint32_t timeouts[] = {50u, 250u, 1000u, 3300u, 10000u};
	struct fake *f = &b.f;
	uint64_t end_none;
	uint32_t delays_none;
	uint32_t k;
	int rc;

	for (k = 0u; k < sizeof(timeouts) / sizeof(timeouts[0]); k++) {
		uint32_t timeout = timeouts[k];

		bench_reset();
		set_nap_mode(NAP_SLEEP);
		rc = bench_wait((k & 1u) != 0u, timeout);
		CHECK(rc == DTV_XHCI_ETIMEDOUT);
		CHECK(b.end >= timeout && b.end <= timeout + S_NAP_US);
		CHECK(f->woken == 0u && f->overs >= 1u);
		if (timeout == 10000u) {
			CHECK(b.end == 10030u); /* 30 us of quick polls, five naps */
			CHECK(f->overs == 5u && f->delays == 3u);
		}
		check_no_fault();

		bench_reset();
		set_nap_mode(NAP_NONE);
		rc = bench_wait((k & 1u) != 0u, timeout);
		CHECK(rc == DTV_XHCI_ETIMEDOUT);
		CHECK(b.end >= timeout && b.end <= timeout + DTV_XHCI_STEP_US);
		CHECK(delays_poll());
		CHECK(f->waits == 0u);
		end_none = b.end;
		delays_none = f->delays;

		/* The same when irq_wait always answers POLL. */
		bench_reset();
		set_nap_mode(NAP_POLL);
		rc = bench_wait((k & 1u) != 0u, timeout);
		CHECK(rc == DTV_XHCI_ETIMEDOUT);
		CHECK(b.end == end_none);
		CHECK(delays_poll() && f->delays == delays_none);
		CHECK(f->waits == f->poll_answers && f->woken == 0u && f->overs == 0u);
		CHECK(b.x.irq_seen == 0u);
		check_no_fault();
	}
}

/* 8. A storm of interrupts with nothing on the ring: the wait still ends, and not before its
 * time, however many times it was woken. */
static void case_storm(void)
{
	static const uint32_t periods[] = {1u, 50u, 200u};
	struct fake *f = &b.f;
	uint32_t k;
	int rc;

	for (k = 0u; k < sizeof(periods) / sizeof(periods[0]); k++) {
		bench_reset();
		f->storm_us = periods[k];
		rc = bench_wait(k == 1u, 5000u);
		CHECK(rc == DTV_XHCI_ETIMEDOUT);
		CHECK(b.end >= 5000u && b.end <= 5000u + periods[k]);
		CHECK(f->overs == 0u && f->at_once == 0u);
		CHECK(b.x.irq_late == 0u && b.x.irq_late_run == 0u);
		check_no_fault();
	}
}

/* 9. The attach port loses its device during a sleep: ENODEVICE at once. */
static void case_gone(void)
{
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct step *g;
	struct step *s;
	int rc;

	/* With its interrupt: the nap is cut short, and nothing follows the look. */
	bench_reset();
	x->attach_port = S_PORT_ATTACH;
	g = step_add(f, 500u, SK_GONE, false);
	step_add(f, 500u, SK_IRQ, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_ENODEVICE);
	CHECK(b.end == 500u && g->done == 500u);
	CHECK(f->delays == 3u && f->waits == 1u && f->woken == 1u && f->overs == 0u);
	CHECK(step_consumed(g) && x->attach_lost);
	CHECK(x->port_events == 1u);
	CHECK(x->irq_late == 0u);
	check_no_fault();

	/* Without its interrupt: at the end of the nap, and nothing follows the look. */
	bench_reset();
	x->attach_port = S_PORT_ATTACH;
	g = step_add(f, 500u, SK_GONE, false);
	rc = bench_wait(true, 10000u);
	CHECK(rc == DTV_XHCI_ENODEVICE);
	CHECK(b.end == S_QUICK_US + S_NAP_US);
	CHECK(f->delays == 3u && f->waits == 1u && f->overs == 1u);
	CHECK(step_consumed(g) && x->attach_lost);
	CHECK(x->irq_late == 1u && x->irq_late_run == 1u);
	check_no_fault();

	/* By polling: at the look that follows. */
	bench_reset();
	x->attach_port = S_PORT_ATTACH;
	x->ops = &poll_ops;
	g = step_add(f, 650u, SK_GONE, false);
	rc = bench_wait(false, 3000u);
	CHECK(rc == DTV_XHCI_ENODEVICE);
	CHECK(b.end == 700u);
	CHECK(delays_poll() && f->delays == DTV_XHCI_QUICK_POLLS + 5u);
	CHECK(step_consumed(g) && x->attach_lost);
	check_no_fault();

	/* The wait's own event in the same look wins. */
	bench_reset();
	x->attach_port = S_PORT_ATTACH;
	s = step_add(f, 500u, SK_COMPLETION, false);
	g = step_add(f, 500u, SK_GONE, false);
	step_add(f, 500u, SK_IRQ, false);
	rc = bench_wait(false, 10000u);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(step_consumed(s) && step_consumed(g) && x->attach_lost);
	CHECK(b.end == 500u);
	check_no_fault();
}

/* 10. Random scripts from fixed seeds: what must hold, holds. */
static uint64_t rng;

static uint32_t rnd(uint32_t n)
{
	uint64_t z = (rng += 0x9e3779b97f4a7c15ull); /* splitmix64 */

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return (uint32_t)((z ^ (z >> 31)) % n);
}

static uint32_t random_ok;
static uint32_t random_timeout;
static uint32_t random_gone;
static uint32_t random_late_ok; /* a success found by a look, after a nap that ran out */

static void random_run(uint32_t seed)
{
	static const uint32_t kinds[4] = {SK_PORT, SK_HID, SK_FOREIGN_CMD, SK_FOREIGN_XFER};
	static const char *const modes[] = {"irq_wait sleeps", "irq_wait answers POLL",
					    "no irq ops"};
	struct fake *f = &b.f;
	struct dtv_xhci *x = &b.x;
	struct step *s = NULL;
	struct step *g = NULL;
	struct step *o[8];
	char desc[512];
	char event_desc[64];
	char gone_desc[64];
	uint32_t kind[8];
	uint64_t t_bare[4];
	uint64_t t_other[8];
	bool other_look[8];
	bool other_irq[8];
	enum nap_mode mode;
	uint32_t r;
	uint32_t timeout;
	uint32_t handled = 0u;
	uint32_t hid_handled = 0u;
	uint32_t n;
	uint32_t k;
	uint32_t before;
	uint32_t bare;
	uint32_t storm;
	uint32_t nap;
	bool bulk;
	bool has_event;
	bool event_look;
	bool event_irq;
	bool has_gone;
	bool gone_look;
	bool gone_irq;
	uint64_t at;
	uint64_t t_gone;
	bool consumed;
	bool gone;
	int rc;

	rng = seed;
	bulk = rnd(2u) != 0u;
	r = rnd(10u);
	mode = r < 7u ? NAP_SLEEP : (r < 8u ? NAP_POLL : NAP_NONE);
	timeout = 100u * (10u + rnd(191u)); /* 1 to 20 ms */
	has_event = rnd(10u) != 0u;	    /* one in ten never comes */
	at = rnd(timeout + 1500u);	    /* and may come after the timeout */
	event_look = rnd(10u) == 0u;	    /* one in ten lands between a look and what follows */
	event_irq = rnd(10u) >= 3u;	    /* three in ten lose their interrupt */
	has_gone = rnd(10u) == 0u;
	t_gone = rnd(timeout);
	gone_look = rnd(10u) == 0u;
	gone_irq = rnd(10u) >= 3u;
	bare = rnd(4u); /* bare interrupts: nothing on the ring with them */
	for (k = 0u; k < bare; k++) {
		t_bare[k] = rnd(timeout + 1500u);
	}
	storm = mode == NAP_SLEEP && rnd(20u) == 0u ? 1u << rnd(8u) : 0u;
	nap = 100u * (1u + rnd(20u)); /* the nap: 0.1 to 2 ms, in ten scripts of ten */
	if (rnd(10u) != 0u) {
		nap = S_NAP_US;
	}
	n = rnd(8u); /* other events */
	for (k = 0u; k < n; k++) {
		kind[k] = kinds[rnd(4u)];
		t_other[k] = rnd(timeout + 1500u);
		other_look[k] = rnd(10u) == 0u;
		other_irq[k] = rnd(10u) < 7u;
	}

	bench_reset();
	set_nap_mode(mode);
	x->attach_port = has_gone ? S_PORT_ATTACH : 0u;
	f->storm_us = storm;
	f->nap_us = nap;
	if (has_event) {
		s = step_add(f, at, SK_COMPLETION, event_look);
		if (event_irq) {
			step_add(f, at, SK_IRQ, event_look);
		}
	}
	if (has_gone) {
		g = step_add(f, t_gone, SK_GONE, gone_look);
		if (gone_irq) {
			step_add(f, t_gone, SK_IRQ, gone_look);
		}
	}
	for (k = 0u; k < bare; k++) {
		step_add(f, t_bare[k], SK_IRQ, false);
	}
	for (k = 0u; k < n; k++) {
		o[k] = step_add(f, t_other[k], kind[k], other_look[k]);
		if (other_irq[k]) {
			step_add(f, t_other[k], SK_IRQ, other_look[k]);
		}
	}
	if (has_event) {
		(void)snprintf(event_desc, sizeof(event_desc), "at %llu us%s, its interrupt %s",
			       (unsigned long long)at, event_look ? ", at a look" : "",
			       event_irq ? "kept" : "lost");
	} else {
		(void)snprintf(event_desc, sizeof(event_desc), "never comes");
	}
	if (has_gone) {
		(void)snprintf(gone_desc, sizeof(gone_desc), "at %llu us%s, its interrupt %s",
			       (unsigned long long)t_gone, gone_look ? ", at a look" : "",
			       gone_irq ? "kept" : "lost");
	} else {
		(void)snprintf(gone_desc, sizeof(gone_desc), "never");
	}
	(void)snprintf(desc, sizeof(desc),
		       "seed %u: a %s wait, %s, timeout %u us; the event %s; the port lost %s; "
		       "a storm of %u us; a nap of %u us; %u bare interrupts, %u other events",
		       seed, bulk ? "bulk" : "command", modes[mode], timeout, event_desc, gone_desc,
		       storm, nap, bare, n);

	rc = bench_wait(bulk, timeout);
	before = failures;
	consumed = s != NULL && step_consumed(s);
	gone = g != NULL && step_consumed(g);
	for (k = 0u; k < n; k++) {
		if (step_consumed(o[k])) {
			/* The core counts a port change and a HID report as other events; a
			 * completion that is not the wait's is dropped before that. */
			handled += kind[k] == SK_PORT || kind[k] == SK_HID;
			hid_handled += kind[k] == SK_HID;
		}
	}
	handled += gone; /* so is the port event that says the device left */
	/* Never a success without the event, never the event taken without the success. */
	CHECK((rc == DTV_XHCI_OK) == consumed);
	CHECK(rc == DTV_XHCI_OK || rc == DTV_XHCI_ETIMEDOUT || rc == DTV_XHCI_ENODEVICE);
	if (rc == DTV_XHCI_OK) {
		/* Never later than the event, a nap and a poll: at the first look after it, when it
		 * landed on the clock. */
		CHECK(b.end <= s->done + S_NAP_US + DTV_XHCI_STEP_US);
		CHECK(b.end >= s->done && (s->on_look || b.end == s->until));
	} else if (rc == DTV_XHCI_ENODEVICE) {
		/* At once: no delay and no nap after the one that carried the event. */
		CHECK(gone && !consumed);
		CHECK(advances() - g->adv <= 1u);
	} else {
		CHECK(!consumed && !gone);
		/* The timeout at soonest; a nap and a poll more at latest. */
		CHECK(b.end >= timeout);
		CHECK(b.end <= timeout + S_NAP_US + DTV_XHCI_STEP_US);
	}
	check_no_fault();
	CHECK(mode == NAP_NONE || x->irq_seen == f->count_value);
	CHECK(x->other_events == handled);
	CHECK(f->reports == hid_handled);
	CHECK(f->ev_enq < DTV_XHCI_EVENT_TRBS); /* no wrap: step_consumed holds */
	if (failures != before) {
		printf("   %s: %s, at %llu us\n", desc,
		       rc == DTV_XHCI_OK	  ? "OK"
		       : rc == DTV_XHCI_ENODEVICE ? "ENODEVICE"
						  : "ETIMEDOUT",
		       (unsigned long long)b.end);
	}
	if (rc == DTV_XHCI_OK) {
		random_ok++;
		random_late_ok += f->overs != 0u;
	} else if (rc == DTV_XHCI_ETIMEDOUT) {
		random_timeout++;
	} else {
		random_gone++;
	}
}

static void case_random(void)
{
	uint32_t run;

	for (run = 0u; run < S_RANDOM_RUNS; run++) {
		random_run(run * 2654435761u + 1u);
	}
	printf("   %u scripts: %u successes (%u after a nap that ran out), %u timeouts, "
	       "%u devices lost\n",
	       S_RANDOM_RUNS, random_ok, random_late_ok, random_timeout, random_gone);
	CHECK(random_ok > 0u && random_timeout > 0u && random_gone > 0u);
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";

	if (strcmp(mode, "all") != 0) {
		fprintf(stderr, "unknown mode %s\n", mode);
		return 2;
	}
	CASE("ops without irq_count and irq_wait poll as before");
	case_poll_ops(true);
	case_poll_ops(false);
	CASE("the event and its interrupt at 500 us end the wait in one nap");
	case_nap(false);
	case_nap(true);
	CASE("an event between the look at the ring and the sleep wakes it at once");
	case_between();
	CASE("the busy flag is taken down before a sleep");
	case_flag();
	CASE("a clock that stands still ends the wait by the count of its turns");
	case_frozen();
	CASE("an event without its interrupt costs one nap");
	case_late();
	CASE("three interrupts missing in a row turn the later waits to polling");
	case_run();
	CASE("interrupts for other events do not end the wait");
	case_other();
	CASE("no event ever: ETIMEDOUT no sooner than the timeout, no later than a nap more");
	case_never();
	CASE("a storm of interrupts with nothing on the ring still ends");
	case_storm();
	CASE("the attach port losing its device ends the wait at once");
	case_gone();
	CASE("5,000 random scripts from fixed seeds");
	case_random();
	printf("\n%u checks, %u failed\n", checks, failures);
	return failures != 0u;
}
