/*
 * An NVMe controller as a block device, in darwin-pi5: the core of kexts/DtvGraphics/DtvNVMe.
 *
 * It resets and enables the controller, identifies it and its first namespace, creates one
 * I/O queue pair, and moves blocks over it: admin queue, PRP lists, read, write and flush,
 * with the maximum transfer size (MDTS) and requests split to fit it.  It knows nothing of
 * the bus the controller sits on: every register access, DMA allocation, cache operation,
 * delay, timestamp, lock, sleep and log line goes through struct dtv_nvme_ops, given by the
 * caller, so the same file is built in the kext and on the host against a fake controller
 * (tests/nvme_host.c).  It allocates nothing of its own, has no floating point, no recursion
 * and no VLA, and keeps its state in a struct the caller owns.
 *
 * Completions are polled: the thread that runs dtv_nvme_thread() looks at the completion
 * queue, spins for the first 50 us of a wait and then sleeps, woken by a request, never for
 * more than 1 ms while a command is in flight.  No interrupt is taken; the place it would be
 * taken is marked below.
 *
 * This path writes a disk, so every length and offset is checked before a command is built,
 * each with a subtraction or a division that cannot overflow, and again where the command is
 * handed to the controller.
 *
 * Ported from Project Malum's malum-kext/nvme_bcm2712.cpp at commit 95b707d (MIT): the
 * enable sequence, the CC value, the identify layout, the PRP walk, the rule that a command
 * which times out leaves the queues out of step, so that only a reset resynchronizes, and the
 * shutdown notification.  Their IOKit plumbing (vma2_kpi, hand-made vtables) is not ported.
 * pcie_link_wait.hpp (MIT) gave the wait after PERST# that the kernel half ports.
 * nvme_host_memory.hpp and storage_props.hpp (MIT, "Ported from Pectin (github.com/Cosmo/pectin)
 * by Cosmo; used with permission") were read and are not used: no host memory buffer is
 * offered, and the properties are published by the shell.
 *
 * Sources, cited by the name of the part of the specification:
 *   N/   NVM Express Base Specification, Revision 1.4c, NVM Express, 2020: "Controller
 *        Registers" and "Identify Controller data structure" (section 3.1 and figure 247),
 *        "PRP" (figure 17), "Submission Queues" and "Completion Queues" (section 4.1 and 4.2,
 *        the doorbell offsets and the phase bit), "Identify" (section 5.15), "Abort"
 *        (section 5.14), "Set Features" and "Get Features" (section 5.17), "Flush" (the NVM
 *        command set), "Shutdown Notification" (section 7.6).
 *
 * The controller's structures are little-endian (N/§3.1), as are the CPUs this core runs on.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_NVME_H
#define DTV_NVME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* clang-format off: the register tables stay aligned */
/*
 * Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h).
 */
#define DTV_NVME_OK 0
#define DTV_NVME_EIO (-5)	   /* a command completed with any other status */
#define DTV_NVME_ENXIO (-6)	   /* the queue is full: the request was not taken */
#define DTV_NVME_ENODEV (-19)	   /* no controller, or one this core cannot drive */
#define DTV_NVME_EINVAL (-22)	   /* a request past the namespace, a bad identify */
#define DTV_NVME_ENOMEM (-12)	   /* a DMA allocation failed */
#define DTV_NVME_ETIMEDOUT (-60)  /* the controller or a command did not answer in time */
#define DTV_NVME_ESHUTDOWN (-64)  /* EHOSTDOWN: the controller is told to shut down */

/* Controller registers, from BAR0 (N/"Controller Registers"). */
#define DTV_NVME_CAP 0x0000u	 /* capabilities, 64 bits: two 32-bit words, low first */
#define DTV_NVME_VS 0x0008u	 /* version */
#define DTV_NVME_INTMS 0x000cu /* interrupt mask set */
#define DTV_NVME_CC 0x0014u	 /* controller configuration */
#define DTV_NVME_CSTS 0x001cu	 /* controller status */
#define DTV_NVME_AQA 0x0024u	 /* admin queue attributes */
#define DTV_NVME_ASQ 0x0028u	 /* admin submission queue base, 64 bits */
#define DTV_NVME_ACQ 0x0030u	 /* admin completion queue base, 64 bits */
#define DTV_NVME_DBS 0x1000u	 /* the doorbells: SQ 0 tail, CQ 0 head, SQ 1 tail, CQ 1 head */

/* CAP (N/"Controller Capabilities"). */
#define DTV_NVME_CAP_MQES(cap) ((cap) & 0xffffu)			 /* MQES 15:0 */
#define DTV_NVME_CAP_TO(cap) (((cap) >> 24) & 0xffu)			 /* TO 31:24, in 500 ms */
#define DTV_NVME_CAP_DSTRD(cap) (4u << (((cap) >> 32) & 0xfu))		 /* doorbell stride, bytes */
#define DTV_NVME_CAP_MPSMIN(cap) (((cap) >> 48) & 0xfu)			 /* 2^(12+n) bytes */
#define DTV_NVME_CAP_MPSMAX(cap) (((cap) >> 52) & 0xfu)			 /* 2^(12+n) bytes */
#define DTV_NVME_CAP_CSS_NVM (1ull << 37)					 /* bit 0: the NVM command set */
/*
 * BAR0 of an NVMe controller is 16 KiB: the registers below 4 KiB, the doorbells from 4 KiB
 * (N/"Controller Registers").  The doorbells of the two queue pairs must fit in it.
 */
#define DTV_NVME_BAR0_BYTES 16384u

/* CC (N/"Controller Configuration"). */
#define DTV_NVME_CC_EN (1u << 0)
#define DTV_NVME_CC_CSS_SHIFT 4
#define DTV_NVME_CC_MPS_SHIFT 7
#define DTV_NVME_CC_AMS_SHIFT 11
#define DTV_NVME_CC_SHN_SHIFT 14
#define DTV_NVME_CC_SHN_MASK (3u << DTV_NVME_CC_SHN_SHIFT)
#define DTV_NVME_CC_SHN_NONE (0u << DTV_NVME_CC_SHN_SHIFT)
#define DTV_NVME_CC_SHN_NORMAL (1u << DTV_NVME_CC_SHN_SHIFT) /* 01b: the normal notification */
#define DTV_NVME_CC_IOSQES_SHIFT 16
#define DTV_NVME_CC_IOCQES_SHIFT 20

/* CSTS (N/"Controller Status"). */
#define DTV_NVME_CSTS_RDY (1u << 0)
#define DTV_NVME_CSTS_CFS (1u << 1) /* controller fatal status */
#define DTV_NVME_CSTS_SHST_SHIFT 2
#define DTV_NVME_CSTS_SHST_MASK (3u << DTV_NVME_CSTS_SHST_SHIFT)
#define DTV_NVME_CSTS_SHST_CMPLT (2u << DTV_NVME_CSTS_SHST_SHIFT) /* 10b: the shutdown is complete */
#define DTV_NVME_CSTS_GONE 0xffffffffu /* what a controller that left the bus reads (Malum) */

/* AQA: each size is the number of entries less one. */
#define DTV_NVME_AQA_ACQS_SHIFT 16

/* Opcodes (N: the admin command set of section 5, the NVM command set of section 6). */
#define DTV_NVME_OPC_FLUSH 0x00u
#define DTV_NVME_OPC_WRITE 0x01u
#define DTV_NVME_OPC_READ 0x02u
#define DTV_NVME_OPC_CREATE_IO_SQ 0x01u
#define DTV_NVME_OPC_CREATE_IO_CQ 0x05u
#define DTV_NVME_OPC_IDENTIFY 0x06u
#define DTV_NVME_OPC_ABORT 0x08u
#define DTV_NVME_OPC_SET_FEATURES 0x09u
#define DTV_NVME_OPC_GET_FEATURES 0x0au
#define DTV_NVME_CNS_CTRL 0x01u /* Identify: the controller */
#define DTV_NVME_CNS_NS 0x00u	 /* Identify: a namespace */
#define DTV_NVME_FID_NUM_QUEUES 0x07u
#define DTV_NVME_FID_VOLATILE_WC 0x06u
#define DTV_NVME_NSID_FIRST 1u /* the namespace driven: the first */

/* The status of a completion (N/"Completion Queue Entry"): the phase bit, then 8 bits of
 * status code (SC) and 3 of status code type (SCT). */
#define DTV_NVME_CQE_PHASE (1u << 0)
#define DTV_NVME_CQE_SC(status) (((status) >> 1) & 0xffu)
#define DTV_NVME_CQE_SCT(status) (((status) >> 9) & 0x7u)
#define DTV_NVME_SC_SUCCESS 0x00u
#define DTV_NVME_SC_CMD_ABORTED 0x07u /* generic: "Command Aborted Requested" */
#define DTV_NVME_SCT_GENERIC 0x0u
#define DTV_NVME_SCT_CMD_SPEC 0x1u

/* The completion queue entry, 16 bytes (N/"Completion Queue Entry"). */
#define DTV_NVME_CQE_DW0 0u
#define DTV_NVME_CQE_SQ_HEAD 8u
#define DTV_NVME_CQE_SQ_ID 10u
#define DTV_NVME_CQE_CID 12u
#define DTV_NVME_CQE_STATUS 14u
#define DTV_NVME_CQE_BYTES 16u

/* The submission queue entry, 64 bytes (N/"Submission Queue Entry"). */
#define DTV_NVME_SQE_OPC 0u
#define DTV_NVME_SQE_CID 2u
#define DTV_NVME_SQE_NSID 4u
#define DTV_NVME_SQE_PRP1 24u
#define DTV_NVME_SQE_PRP2 32u
#define DTV_NVME_SQE_CDW10 40u
#define DTV_NVME_SQE_CDW11 44u
#define DTV_NVME_SQE_CDW12 48u
#define DTV_NVME_SQE_BYTES 64u

/* The entry sizes the controller is told of, as powers of two: 64 and 16 bytes. */
#define DTV_NVME_SQES 6u
#define DTV_NVME_CQES 4u

/* Identify Controller (N/figure 247): the bytes the core reads. */
#define DTV_NVME_ID_CTRL_MDTS 77u
#define DTV_NVME_ID_CTRL_RTD3E 88u
#define DTV_NVME_ID_CTRL_SQES 512u
#define DTV_NVME_ID_CTRL_CQES 513u
#define DTV_NVME_ID_CTRL_NN 516u
#define DTV_NVME_ID_CTRL_ONCS 520u
#define DTV_NVME_ID_CTRL_VWC 525u
#define DTV_NVME_VWC_PRESENT 1u	  /* bit 0: a volatile write cache is present; bits 2:1 speak of a
				   * flush sent to every namespace */

/* Identify Namespace (N/figure 249): the bytes the core reads. */
#define DTV_NVME_ID_NS_NSZE 0u
#define DTV_NVME_ID_NS_NLBAF 25u
#define DTV_NVME_ID_NS_FLBAS 26u
#define DTV_NVME_ID_NS_LBAF 128u /* LBAF 0; four bytes each: MS, DS (byte 2), RP */
#define DTV_NVME_LBAF_DS(lbaf) (((lbaf) >> 16) & 0xffu)
#define DTV_NVME_FLBAS_MASK 0xfu

#define DTV_NVME_PAGE_BYTES 4096u			 /* CC.MPS = 0: the memory page of the PRPs */
#define DTV_NVME_PRP_PER_PAGE (DTV_NVME_PAGE_BYTES / 8u) /* 512 entries in one list page */
#define DTV_NVME_ADMIN_ENTRIES 32u			 /* the admin queue pair */
#define DTV_NVME_IO_ENTRIES 64u				 /* the one I/O queue pair */
/*
 * One entry of the I/O submission queue stays empty, so that a full queue and an empty one
 * are told apart (N/section 4.1: the queue is full when the tail is one behind the head).
 */
#define DTV_NVME_IO_OUTSTANDING_MAX (DTV_NVME_IO_ENTRIES - 1u)
/*
 * The largest transfer of one command: MDTS, and never more than one list page describes,
 * 512 pages of 4 KiB (2 MiB).  A controller without MDTS is not given more either.
 */
#define DTV_NVME_TRANSFER_MAX (DTV_NVME_PRP_PER_PAGE * DTV_NVME_PAGE_BYTES)
#define DTV_NVME_NLB_MAX 65536u /* CDW12.NLB is 16 bits and 0's based */

/* Timeouts, in microseconds (Malum's: 5 s per command and per admin command; an abort gets
 * 1 s; a shutdown waits for RTD3E, or 5 s, at least 1 s). */
#define DTV_NVME_ADMIN_TIMEOUT_US 5000000ull
#define DTV_NVME_CMD_TIMEOUT_US 5000000ull
#define DTV_NVME_ABORT_TIMEOUT_US 1000000ull
#define DTV_NVME_SHUTDOWN_TIMEOUT_US 5000000ull
#define DTV_NVME_SHUTDOWN_TIMEOUT_MIN_US 1000000ull
/* CAP.TO is honoured up to this for a reset or an enable: a boot cannot wait on a controller
 * that reports the maximum. */
#define DTV_NVME_READY_TIMEOUT_MAX_US 10000000ull
#define DTV_NVME_READY_TIMEOUT_DEFAULT_UNITS 10u /* CAP.TO = 0 is taken as 5 s (Malum) */

/* The completion thread: it spins for this long before its first sleep, then never sleeps
 * longer than this while a command is in flight. */
#define DTV_NVME_SPIN_US 50u
#define DTV_NVME_SLEEP_MAX_US 1000u
/* clang-format on */

struct dtv_nvme_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off);		 /* off from BAR0 */
	void (*wr32)(void *ctx, uint32_t off, uint32_t val);	 /* 64-bit registers: low then high */
	/* Zeroed, page aligned and contiguous; *bus is the address the controller is given. */
	void *(*dma_alloc)(void *ctx, size_t size, uint64_t *bus);
	void (*dma_free)(void *ctx, void *va, size_t size);
	/*
	 * After CPU writes, before the controller reads (a submission entry, a PRP list, the
	 * data of a write).  It also orders: CPU writes made before it reach memory before CPU
	 * writes made after it, and a doorbell written after it is seen by the controller after
	 * them.
	 */
	void (*clean)(void *ctx, const void *va, size_t len);
	/*
	 * Before CPU reads of what the controller wrote (a completion entry, the data of a
	 * read).  It also orders: CPU reads made after it do not see memory older than it.
	 */
	void (*invalidate)(void *ctx, const void *va, size_t len);
	/* A delay of at most 1000 us, busy or asleep: the core holds the lock across some. */
	void (*delay_us)(void *ctx, uint32_t us);
	uint64_t (*now_us)(void *ctx);
	/*
	 * The core's lock, not recursive: held around every access to the core's state and to
	 * the queues.  The core calls sleep_us() and wake() without it.
	 */
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	/*
	 * The completion thread goes to sleep.  `seq` is the value dtv_nvme_wake_seq() had
	 * before the thread's last look at the queues: a request submitted since then changed
	 * it, and the wake of that request may already have come and gone, so the thread must
	 * not sleep then.  us is DTV_NVME_SLEEP_MAX_US while a command is in flight, and
	 * UINT32_MAX when nothing is: a sleep that only wake() ends, which the caller may bound
	 * by any period of its own.
	 */
	void (*sleep_us)(void *ctx, uint32_t us, uint64_t seq);
	/*
	 * End the completion thread's sleep: any thread, any context.  An interrupt handler
	 * would call it too: the interrupt, when one is taken, changes nothing else here, the
	 * thread looks at the same completion queue.
	 */
	void (*wake)(void *ctx);
	/*
	 * Cut the controller's bus mastering (PCI command register, bit 2): for one that does not
	 * stop when it is disabled, before the buffers it was given go back to their owners.  May
	 * be NULL.
	 */
	void (*bus_master_off)(void *ctx);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* One DMA allocation: its CPU address, its bus address and its size. */
struct dtv_nvme_dma {
	void *va;
	uint64_t bus;
	size_t size;
};

/* A run of physically contiguous memory of a request's buffer. */
struct dtv_nvme_seg {
	uint64_t bus;	   /* its bus address */
	const void *va;	   /* its kernel virtual address, for clean and invalidate */
	uint64_t len;	   /* its length in bytes */
};

/* What a request is. */
enum dtv_nvme_op {
	DTV_NVME_OP_READ = 1,
	DTV_NVME_OP_WRITE,
	DTV_NVME_OP_FLUSH,
};

/*
 * One request, the caller's: filled before dtv_nvme_submit() and left alone until done() is
 * called with it, once, from the completion thread and with no lock held.  A request that
 * dtv_nvme_submit() refuses at once is never called back.
 */
struct dtv_nvme_req {
	void (*done)(struct dtv_nvme_req *req, int status);
	void *cookie;
	uint64_t lba;	     /* the first block, in blocks of the block size */
	uint64_t nblocks;     /* the block count; 0 for a flush */
	uint32_t op;	     /* enum dtv_nvme_op */
	/*
	 * The runs of the request's buffer: *seg fills one that starts at byte offset `off` of
	 * the buffer (DTV_NVME_OK), or answers DTV_NVME_EINVAL past its end.  A run ends on a
	 * memory page boundary or at the end of the buffer.
	 */
	int (*seg)(struct dtv_nvme_req *req, uint64_t off, struct dtv_nvme_seg *seg);
	uint64_t bytes_done; /* what completed, for the caller's actual byte count */

	/* The core's own, from the submission: not to be read before done(). */
	struct dtv_nvme_req *next; /* the queue of the requests waiting for an entry */
	bool in_flight;	    /* the core owns it: done() will be called */
	bool retried;	    /* tried again once already, after a reset or an abort */
	uint8_t slot;	    /* the submission queue entry it holds */
	uint64_t off;	    /* where the chunk in flight starts, in the buffer */
	uint32_t nchunk;    /* the blocks of the chunk in flight */
	int status;	    /* what done() will be called with */
	void *sync;	    /* what dtv_nvme_submit_sync() waits on */
};

struct dtv_nvme {
	const struct dtv_nvme_ops *ops;
	void *ctx;
	bool started;  /* enabled, identified, the I/O queue pair created */
	bool ready;    /* dtv_nvme_start() succeeded */
	bool dead;	   /* the controller did not come back: nothing more will be tried */
	bool shutting; /* the shutdown notification was asked for: nothing more is submitted */
	bool stop;	   /* dtv_nvme_stop() was called: the thread ends */
	bool recovering; /* inside the timeout recovery */
	uint32_t db_stride;	  /* CAP.DSTRD, in bytes */
	uint64_t ready_timeout_us; /* what CAP.TO asks of a reset or an enable, capped */
	uint32_t cc;		  /* the controller configuration the core writes */

	/* What Identify says. */
	uint32_t nsid;	  /* the namespace driven: the first */
	uint64_t nblocks; /* of the namespace */
	uint32_t block_size;
	uint32_t max_transfer; /* bytes, of one command */
	bool has_vwc;	   /* a volatile write cache is present */
	uint32_t shutdown_timeout_us;
	uint8_t id_ctrl[DTV_NVME_PAGE_BYTES]; /* Identify Controller, as it came */
	uint8_t id_ns[DTV_NVME_PAGE_BYTES];	  /* Identify Namespace, as it came */

	/* The queues.  The admin pair is driven by whoever holds the lock, one command at a
	 * time; the I/O pair is reaped by the completion thread. */
	struct dtv_nvme_dma admin_sq, admin_cq, io_sq, io_cq, scratch, prp;
	uint32_t admin_tail, admin_head, admin_phase, admin_outstanding, admin_cid;
	uint32_t io_tail, io_head, io_phase, io_outstanding;
	uint64_t wake_seq; /* bumped by every I/O submission: the thread's sleep depends on it */
	struct dtv_nvme_req *ready_head, *ready_tail; /* waiting for an entry */
	bool slot_used[DTV_NVME_IO_ENTRIES];
	struct dtv_nvme_req *slot_req[DTV_NVME_IO_ENTRIES];
	uint64_t slot_time[DTV_NVME_IO_ENTRIES]; /* when the entry was submitted */

	/* For the log by decade. */
	uint64_t submitted, cmd_timeouts, resets, completions;
	uint32_t io_errors;
	uint32_t bad_completions;
};

/*
 * Allocate nothing, but reset the core: the caller's struct may hold anything.  Call it
 * before dtv_nvme_start().
 */
void dtv_nvme_init(struct dtv_nvme *n, const struct dtv_nvme_ops *ops, void *ctx);

/*
 * Allocate the queue memory, reset and start the controller: disable, wait for not ready, the
 * admin queue, enable, wait for ready, Identify Controller and Identify Namespace 1, the I/O
 * queue pair.  Blocking, every wait bounded: DTV_NVME_READY_TIMEOUT_MAX_US twice at most,
 * plus the admin commands.  Every interrupt is left masked: completions are polled.  On an
 * error the memory is freed and the controller is left disabled.
 */
int dtv_nvme_start(struct dtv_nvme *n);

/* True once dtv_nvme_start() returned DTV_NVME_OK and the core is not shut down or dead. */
bool dtv_nvme_ready(const struct dtv_nvme *n);

/*
 * Queue a request.  lba and nblocks are in blocks of n->block_size; a flush carries none.  A
 * request past the namespace, an empty one or one whose buffer is short answers
 * DTV_NVME_EINVAL and is never called back; DTV_NVME_OK means done() will be called exactly
 * once, from the completion thread or from dtv_nvme_pump(), with no lock held.  Takes the
 * core's lock.  After dtv_nvme_shutdown() or dtv_nvme_stop() every request answers
 * DTV_NVME_ESHUTDOWN.
 */
int dtv_nvme_submit(struct dtv_nvme *n, struct dtv_nvme_req *req);

/*
 * Queue a request and wait for it (its done() is the core's, its cookie stays the caller's),
 * looking at the completion queue like the completion
 * thread does.  When the time in which the recovery of a lost command is over has passed, the
 * controller is given up: the request is ended before this returns, for it and what it waits on
 * are often on the caller's stack.  Never from the completion thread.
 */
int dtv_nvme_submit_sync(struct dtv_nvme *n, struct dtv_nvme_req *req);

/*
 * One look at the completion queue, without sleeping: what completed is called back.  What
 * the completion thread does between its sleeps; a synchronous submitter may call it too.
 * Takes the core's lock.
 */
void dtv_nvme_pump(struct dtv_nvme *n);

/*
 * The completion thread: reaps the I/O queue, recovers what timed out or what a controller
 * in fatal status left, and sleeps between looks.  Returns when dtv_nvme_stop() was called
 * and every request in flight was called back (with DTV_NVME_EIO).
 */
void dtv_nvme_thread(struct dtv_nvme *n);

/* Ask the completion thread to return: any thread, any context, before the core's memory is
 * freed.  The requests in flight are called back with DTV_NVME_EIO before it returns. */
void dtv_nvme_stop(struct dtv_nvme *n);

/* The counter the completion thread reads before each look: see sleep_us() above. */
uint64_t dtv_nvme_wake_seq(const struct dtv_nvme *n);

/* The state of the volatile write cache, as Get Features answers it; false when the
 * controller has none.  Takes the core's lock; blocking, bounded. */
int dtv_nvme_get_write_cache(struct dtv_nvme *n, bool *enabled);

/* Set Features of the volatile write cache; DTV_NVME_EINVAL when the controller has none.
 * Takes the core's lock; blocking, bounded. */
int dtv_nvme_set_write_cache(struct dtv_nvme *n, bool enabled);

/*
 * The normal shutdown notification (N/"Shutdown Notification"): wait for the requests in
 * flight, flush if the controller has a volatile write cache, CC.SHN = 01b, and a bounded
 * wait for CSTS.SHST = 10b.  After it nothing is submitted.  Any thread but the completion
 * thread; blocking, bounded.
 */
void dtv_nvme_shutdown(struct dtv_nvme *n);

/* Disable the controller, then free the queue memory through the ops: stop the thread first. */
void dtv_nvme_release(struct dtv_nvme *n);

/*
 * What Identify says of the controller and the namespace, into n: DTV_NVME_OK when the core
 * can drive them, else DTV_NVME_EINVAL.  Pure, except for n: the tests check it on its own.
 */
int dtv_nvme_check_identify(struct dtv_nvme *n, const uint8_t *ctrl, const uint8_t *ns);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_NVME_H */
