/*
 * dtv_hevc.h: the HEVC decoder of BCM2712, the engine -- the one owner of the decoder, of its
 * interrupt and of IOMMU2, which translates the decoder's addresses (see dtv_hevc.c for the
 * register sequences, their sources and the rules).
 *
 * A port of Pectin's drivers/video/hevc_engine.cpp, hevc_bus.cpp and hevc_irq_bus.cpp (MIT,
 * commit 83945a2), as the other dtv_*.c cores are: C11 with no kernel header, reaching the
 * board only through struct dtv_hevc_ops, built in the kext (by DtvHevc.cpp) and on the host
 * over a model of the hardware (tests/dtv_hevc_host.c).  It allocates nothing, has no floating
 * point, no recursion and no VLA, and keeps its state in a struct the caller owns.
 *
 * SAFE BY DESIGN: the first thing that does not match makes the engine DEAD until the reboot,
 * with the reason kept, and nothing touches a register of the decoder, of IOMMU2 or of the
 * interrupt block any more -- except the two reads of IOMMU2's fault registers, made once, at
 * the moment of death, for the log.  A memory the decoder can still reach is never given back
 * (the caller keeps it: dtv_hevc_session.c).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_HEVC_H
#define DTV_HEVC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dtv_hevcfe.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* The pages and the address space, as Pectin's hevc_engine.hpp names them. */
#define DTV_HEVC_HOST_PAGE 16384u /* the kernel's page: a table is one */
#define DTV_HEVC_LEAF 4096u	  /* what one entry of the second level maps */
#define DTV_HEVC_GUARD 65536u	  /* unmapped space between two buffers */
#define DTV_HEVC_TABLE_COUNT 256u /* first level entries; each names 4 MiB */
#define DTV_HEVC_SPACE_LIMIT                                                                       \
	(((uint64_t)DTV_HEVC_TABLE_COUNT) << 22) /* 1 GiB of decoder addresses */
#define DTV_HEVC_PTE_VALID (1u << 28)
#define DTV_HEVC_PTE_WRITE (1u << 29)

/*
 * Address space of one session: the first level table and everything it names belong to it
 * (dtv_hevc_session.c fills it).  `reachable` is true from just before the decoder can see the
 * tables until a checked flush has removed them: the memory of a reachable space is never freed.
 */
struct dtv_hevc_space {
	uint32_t count; /* first level entries in use */
	uint32_t l1[DTV_HEVC_TABLE_COUNT];
	bool reachable;
};

enum dtv_hevc_ran {
	DTV_HEVC_RAN_DONE = 0, /* reconstruction interrupt seen, all state as expected */
	DTV_HEVC_RAN_REFUSED,  /* nothing new was started, the decoder is idle and fine */
	DTV_HEVC_RAN_STREAM,   /* entropy stage stopped early with its normal interrupt */
	DTV_HEVC_RAN_DEAD      /* anything else: permanent until the reboot */
};

enum dtv_hevc_life {
	DTV_HEVC_COLD = 0, /* never started, or refused without a register access: may be started */
	DTV_HEVC_RUNNING,  /* started: jobs may run */
	DTV_HEVC_DEAD	   /* stopped until the reboot; dtv_hevc_reason() says why */
};

enum dtv_hevc_start {
	DTV_HEVC_STARTED = 0,	/* running now (or already) */
	DTV_HEVC_START_REFUSED, /* not started and not dead: no register was touched; may be
				 * asked again, and *refusal says why */
	DTV_HEVC_START_DEAD	/* a mismatch: dead until the reboot */
};

/* Why a start was refused: for the caller's one line. */
enum dtv_hevc_refusal {
	DTV_HEVC_REFUSAL_NONE = 0,
	DTV_HEVC_REFUSAL_BOARD,	 /* not the board this was proven on */
	DTV_HEVC_REFUSAL_HEALTH, /* too hot, throttled now, or the temperature was not read */
	DTV_HEVC_REFUSAL_TABLES, /* a page the caller gave is no whole host page below 16 GiB */
	DTV_HEVC_REFUSAL_CLOCK	 /* the decoder's clock did not answer "on", at its maximum */
};

/* Why an engine died: the first mismatch, by name for the log and the registry. */
enum dtv_hevc_why {
	DTV_HEVC_WHY_NONE = 0,
	DTV_HEVC_WHY_NOT_C0, /* the disabled C0 state was not found: somebody else set IOMMU2 up */
	DTV_HEVC_WHY_DIRTY,  /* the root, the illegal or the start register is not zero */
	DTV_HEVC_WHY_RESET_WORD, /* cap, end or the shared cache does not read its reset word */
	DTV_HEVC_WHY_VERSION,	 /* the decoder's APB version is not 0x202 */
	DTV_HEVC_WHY_IRQ_BLOCK,	 /* the interrupt block's startup word or its two-way mask test */
	DTV_HEVC_WHY_IRQ_BIND,	 /* the interrupt could not be taken (or is taken by another driver)
				  */
	DTV_HEVC_WHY_PROGRAMMED, /* after the six writes, IOMMU2 does not read what was written */
	DTV_HEVC_WHY_PEACE,	 /* IOMMU4's or IOMMU5's control is not zero: a peer is there */
	DTV_HEVC_WHY_SHARED_FLUSH,   /* the shared translation cache's flush did not end as expected
				      */
	DTV_HEVC_WHY_IOMMU_FLUSH,    /* IOMMU2's own flush did not end as expected */
	DTV_HEVC_WHY_TRANSLATING,    /* after the flushes, translation is not on as expected */
	DTV_HEVC_WHY_SELECT,	     /* a session's tables could not be made the decoder's */
	DTV_HEVC_WHY_PHASE1,	     /* phase one's interrupt was not the awaited one */
	DTV_HEVC_WHY_PHASE1_MISSING, /* phase one's interrupt never came within 500 ms */
	DTV_HEVC_WHY_PHASE2,	     /* phase two's interrupt was not the awaited one */
	DTV_HEVC_WHY_PHASE2_MISSING, /* phase two's interrupt never came within 500 ms */
	DTV_HEVC_WHY_COMMANDS,	     /* the decoder's command count is not what was given */
	DTV_HEVC_WHY_LEFTOVER, /* the block was not quiet when a phase was to be armed: an interrupt
				* of before is left over, or the sources' mask did not take */
	DTV_HEVC_WHY_FAULT1,   /* the fault page was written during phase one */
	DTV_HEVC_WHY_FAULT2,   /* the fault page was written during phase two */
	DTV_HEVC_WHY_ISOLATE,  /* a closed session's tables could not be flushed out */
	DTV_HEVC_WHY_LIMIT     /* one past the last: how many names there are */
};

/* Microseconds, and the decoder's status word, of one job. */
struct dtv_hevc_took {
	uint32_t entropy, rebuild, total, status;
};

enum dtv_hevc_window {
	DTV_HEVC_WIN_IOMMU = 0,	  /* IOMMU2 and its neighbours: the 16 KiB page at 0x1000004000 */
	DTV_HEVC_WIN_DECODER = 1, /* the decoder: 0x1000800000, 64 KiB */
	DTV_HEVC_WIN_IRQ = 2,	  /* the interrupt block: 0x1000840000 */
};

/*
 * What the engine needs of the board.  None of it is called from a hard interrupt but wake()
 * (and lock(), unlock() and usec() around it).  rd32 and wr32 answer for one window (enum
 * dtv_hevc_window) by byte offset in it.  fw is one property call of the firmware
 * (DtvPlatform.h: value holds the request's bytes and receives the answer; 0 or an errno).
 * publish makes the CPU's writes of a range reach memory (clean and invalidate, by 64-byte
 * lines); acquire drops the CPU's cached lines of a range the decoder has written (invalidate
 * only: never clean stale bytes over what the decoder wrote).  bind_irq registers the
 * handler once and enables the GIC line: 0, or an errno.
 *
 * lock and unlock guard the interrupt state: interrupts off on this CPU and the simple lock
 * held; lock answers whether interrupts were on, which unlock restores.  sleep_until_irq
 * sleeps until wake() was called on *pending or the engine's usec() clock reaches limit_usec
 * (a late wake-up is not a timeout: the engine looks at *pending itself).  No op formats a
 * line: log receives the core's format and its arguments.
 */
struct dtv_hevc_ops {
	uint32_t (*rd32)(void *ctx, uint32_t window, uint32_t off);
	void (*wr32)(void *ctx, uint32_t window, uint32_t off, uint32_t val);
	uint64_t (*usec)(void *ctx);
	void (*barrier)(void *ctx);
	void (*publish)(void *ctx, void *ptr, size_t bytes);
	void (*acquire)(void *ctx, void *ptr, size_t bytes);
	int (*fw)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	int (*bind_irq)(void *ctx);
	bool (*lock)(void *ctx);
	void (*unlock)(void *ctx, bool on);
	void (*sleep_until_irq)(void *ctx, bool *pending, uint64_t limit_usec);
	void (*wake)(void *ctx, bool *pending);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

struct dtv_hevc_engine {
	const struct dtv_hevc_ops *ops;
	void *ctx;

	/* The two host pages the caller allocated, zeroed and published before dtv_hevc_init():
	 * the root table (first level) and the page every abandoned access is redirected to. */
	uint32_t *root;
	uint32_t *fault;
	uint32_t root_page;    /* root's physical address / DTV_HEVC_LEAF */
	uint32_t illegal_page; /* fault's physical address / DTV_HEVC_LEAF */

	struct dtv_hevc_space *current; /* the session whose tables the decoder may be using */
	uint32_t version;		/* the decoder's APB version word once started */
	uint32_t clock_hz;		/* the rate the firmware answered at the start */
	uint64_t asked;			/* usec() of the last query of health while jobs run */

	/* Written by the engine alone, read by other threads without a lock: through the
	 * functions below only (they are atomics inside the core). */
	uint32_t life; /* enum dtv_hevc_life */
	uint32_t why;  /* enum dtv_hevc_why: the first mismatch */

	/* What was read at the moment of death, for the registry: IOMMU2's control and the last
	 * violation address. */
	uint32_t dead_control;
	uint32_t dead_violation;

	/* The board, read once from the firmware and kept: its revision word, and whether it is
	 * the one this was proven on. */
	uint32_t board_rev;
	bool board_known;
	bool suitable;

	/* The interrupt state: under ops->lock.  `pending` is also the event the sleeper waits on.
	 */
	struct {
		bool triggered; /* a phase was armed and its interrupt not yet seen */
		bool pending;	/* the handler ran: value, consumed, count, status are new */
		bool broken;	/* an interrupt that was not the awaited one: final */
		uint32_t
		    wanted; /* the exact word the block will read for the running phase, 0 idle */
		uint32_t value, consumed, count, status;
		uint64_t began, ended; /* usec() at the arm and at the interrupt */
	} line;
};

/*
 * Zero the engine and give it its ops and its two pages with their page numbers, zeroed and
 * published here.  The pages may be absent (NULL) at first: the engine then answers QUERY and
 * refuses to start; the caller calls this again with them.  They must be whole host pages below
 * 16 GiB; start refuses (and nothing is touched) otherwise.
 */
void dtv_hevc_init(struct dtv_hevc_engine *e, const struct dtv_hevc_ops *ops, void *ctx,
		   uint32_t *root, uint32_t root_page, uint32_t *fault, uint32_t illegal_page);

enum dtv_hevc_life dtv_hevc_life(const struct dtv_hevc_engine *e);
enum dtv_hevc_why dtv_hevc_reason(const struct dtv_hevc_engine *e);
const char *dtv_hevc_reason_name(enum dtv_hevc_why why);

/*
 * Not dead.  A job may be asked for; the heat, asked by dtv_hevc_engine_run, may still refuse
 * it.
 */
bool dtv_hevc_usable(const struct dtv_hevc_engine *e);

/*
 * The board this was proven on: a BCM2712 with the C0 stepping's decoder (the firmware's
 * revision word, tag 0x00010002: bit 23 set, processor 4).  Read from the firmware at most
 * once; before that, false.  A firmware call may block: not from a hard interrupt.
 */
bool dtv_hevc_suitable(struct dtv_hevc_engine *e);

/*
 * Start once per boot: the board and the heat, then the clock on and at its maximum -- a clock
 * that does not answer is a refusal, and no register was touched --, then the decoder's state
 * checked against the disabled C0 state, IOMMU2 programmed with an empty root table and
 * translation enabled.  From the first register read on, every failure is final.  Serialized by
 * the caller with run and isolate.
 */
enum dtv_hevc_start dtv_hevc_start(struct dtv_hevc_engine *e, enum dtv_hevc_refusal *refusal);

/*
 * Take a closed session's tables away from the decoder: the root table emptied, a checked
 * flush, and the space unreachable.  True when the decoder cannot use the tables any more;
 * false when it may still be able to (the engine is dead, or died doing this): the session's
 * memory then stays until the reboot.
 */
bool dtv_hevc_isolate(struct dtv_hevc_engine *e, struct dtv_hevc_space *s);

/*
 * One picture: phase one (entropy, started by the last of `one`) and phase two (reconstruction,
 * started by the last of `two`), each ended by its interrupt.  one and two are what
 * hfe_registers() wrote; `commands` is what the job said it gives the hardware.  On DONE the
 * decoder is idle; on REFUSED nothing was started; on STREAM phase one stopped early with its
 * normal interrupt and phase two was not started; on DEAD see dtv_hevc_reason().
 */
enum dtv_hevc_ran dtv_hevc_engine_run(struct dtv_hevc_engine *e, struct dtv_hevc_space *s,
				      const struct hfe_write one[HFE_PHASE1_WRITES],
				      const struct hfe_write two[HFE_PHASE2_WRITES],
				      uint32_t commands, struct dtv_hevc_took *t);

/*
 * The decoder's interrupt: called in hard-interrupt context, after the kernel masked the GIC
 * line.  Acknowledges only our own latches and leaves the block's register at 0.  Answers
 * whether the line may be unmasked: only when the interrupt was the awaited one and the block
 * reads 0 -- otherwise the line stays masked for good and the engine dies at its next step.
 * Nothing at all is touched once the engine is dead.
 */
bool dtv_hevc_interrupt(struct dtv_hevc_engine *e);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HEVC_H */
