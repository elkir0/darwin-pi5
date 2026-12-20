/*
 * An NVMe controller as a block device, in darwin-pi5: the core of kexts/DtvGraphics/DtvNVMe.
 *
 * See dtv_nvme.h for the contract, the sources (N/ is the NVM Express Base Specification
 * 1.4c) and what was taken from Project Malum (malum-kext/nvme_bcm2712.cpp and
 * pcie_link_wait.hpp at commit 95b707d, MIT).
 */

#include "dtv_nvme.h"

#include <stdarg.h>
#include <stddef.h>

/* ---- Register access ---------------------------------------------------------------------- */

static void wr32(struct dtv_nvme *n, uint32_t off, uint32_t val)
{
	n->ops->wr32(n->ctx, off, val);
}

static uint32_t rd32(struct dtv_nvme *n, uint32_t off)
{
	return n->ops->rd32(n->ctx, off);
}

/* A 64-bit register: the low word, then the high. */
static void wr64(struct dtv_nvme *n, uint32_t off, uint64_t val)
{
	wr32(n, off, (uint32_t)(val & 0xffffffffu));
	wr32(n, off + 4u, (uint32_t)(val >> 32));
}

static uint64_t rd64(struct dtv_nvme *n, uint32_t off)
{
	uint64_t lo = rd32(n, off);

	return lo | ((uint64_t)rd32(n, off + 4u) << 32);
}

/* ---- The little-endian fields of the queues' memory (the CPU is little-endian too) ------ */

static void put16(uint8_t *p, uint32_t off, uint16_t v)
{
	p[off] = (uint8_t)(v & 0xffu);
	p[off + 1u] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t off, uint32_t v)
{
	p[off] = (uint8_t)(v & 0xffu);
	p[off + 1u] = (uint8_t)((v >> 8) & 0xffu);
	p[off + 2u] = (uint8_t)((v >> 16) & 0xffu);
	p[off + 3u] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint32_t off, uint64_t v)
{
	put32(p, off, (uint32_t)(v & 0xffffffffu));
	put32(p, off + 4u, (uint32_t)(v >> 32));
}

static uint16_t get16(const uint8_t *p, uint32_t off)
{
	return (uint16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
}

static uint32_t get32(const uint8_t *p, uint32_t off)
{
	return (uint32_t)p[off] | ((uint32_t)p[off + 1u] << 8) | ((uint32_t)p[off + 2u] << 16) |
	       ((uint32_t)p[off + 3u] << 24);
}

static uint64_t get64(const uint8_t *p, uint32_t off)
{
	return (uint64_t)get32(p, off) | ((uint64_t)get32(p, off + 4u) << 32);
}

/* ---- The ops, by shorter names ------------------------------------------------------------- */

/* The core's log: the ops' variadic log, called as it is (a va_list cannot be forwarded). */
#define LOG(...) n->ops->log(n->ctx, __VA_ARGS__)

static void lock(struct dtv_nvme *n)
{
	n->ops->lock(n->ctx);
}

static void unlock(struct dtv_nvme *n)
{
	n->ops->unlock(n->ctx);
}

static void clean(struct dtv_nvme *n, const void *va, size_t len)
{
	n->ops->clean(n->ctx, va, len);
}

static void invalidate(struct dtv_nvme *n, const void *va, size_t len)
{
	n->ops->invalidate(n->ctx, va, len);
}

static uint64_t now_us(struct dtv_nvme *n)
{
	return n->ops->now_us(n->ctx);
}

static void wake(struct dtv_nvme *n)
{
	n->ops->wake(n->ctx);
}

static void memset0(void *va, size_t len)
{
	uint8_t *p = (uint8_t *)va;
	size_t i;

	for (i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

static void memcpy0(void *dst, const void *src, size_t len)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	size_t i;

	for (i = 0u; i < len; i++) {
		d[i] = s[i];
	}
}

/*
 * The doorbell of queue `qid': the tail of its submission queue, or the head of its
 * completion queue (N/section 4.1: the doorbells start at 0x1000, two strides per queue, the
 * submission queue's first).
 */
static uint32_t db_sq_off(const struct dtv_nvme *n, uint32_t qid)
{
	return DTV_NVME_DBS + (2u * qid) * n->db_stride;
}

static uint32_t db_cq_off(const struct dtv_nvme *n, uint32_t qid)
{
	return DTV_NVME_DBS + (2u * qid + 1u) * n->db_stride;
}

static void ring_sq(struct dtv_nvme *n, uint32_t qid, uint32_t tail)
{
	wr32(n, db_sq_off(n, qid), tail);
}

static void ring_cq(struct dtv_nvme *n, uint32_t qid, uint32_t head)
{
	wr32(n, db_cq_off(n, qid), head);
}

/*
 * The CC the core writes (Malum's value): enabled, the NVM command set, 4 KiB pages, round
 * robin arbitration, entry sizes of 64 and 16 bytes; `shn' is the shutdown notification.
 */
static uint32_t cc_value(uint32_t shn)
{
	return DTV_NVME_CC_EN | (DTV_NVME_SQES << DTV_NVME_CC_IOSQES_SHIFT) |
	       (DTV_NVME_CQES << DTV_NVME_CC_IOCQES_SHIFT) | shn;
}

/*
 * Wait for CSTS to meet a mask: the lock held, a delay of at most 1 ms at a time.  A read of
 * all ones means the controller left the bus (Malum).
 */
static bool wait_csts(struct dtv_nvme *n, uint32_t mask, uint32_t val, uint64_t timeout_us)
{
	uint64_t start = now_us(n);
	uint32_t csts;

	for (;;) {
		csts = rd32(n, DTV_NVME_CSTS);
		if (csts == DTV_NVME_CSTS_GONE) {
			LOG("dtv nvme: the controller left the bus (CSTS reads all ones)\n");
			return false;
		}
		if ((csts & mask) == val) {
			return true;
		}
		if (now_us(n) - start >= timeout_us) {
			return false;
		}
		n->ops->delay_us(n->ctx, 1000u);
	}
}

/* ---- The admin queue ----------------------------------------------------------------------- */

/* The completion entry at `head' of a completion queue. */
static uint8_t *cqe_at(const struct dtv_nvme_dma *cq, uint32_t head)
{
	return (uint8_t *)cq->va + (size_t)head * DTV_NVME_CQE_BYTES;
}

static uint32_t sqe_bytes(uint32_t entries)
{
	return entries * DTV_NVME_SQE_BYTES;
}

static uint32_t cqe_bytes(uint32_t entries)
{
	return entries * DTV_NVME_CQE_BYTES;
}

/*
 * Wait for the completion entry at the head of a queue: the lock held, `phase' the host's
 * tag (an entry is there when its phase bit equals it).  The first 50 us are spun, then the
 * waits are of at most 1 ms.  true when the entry is there.
 */
static bool wait_cqe(struct dtv_nvme *n, const struct dtv_nvme_dma *cq, uint32_t head,
		     uint32_t phase, uint64_t timeout_us)
{
	uint64_t start = now_us(n);
	uint64_t elapsed;
	uint16_t status;

	for (;;) {
		/* The entry is the controller's write: invalidated before every read of it. */
		invalidate(n, cqe_at(cq, head), DTV_NVME_CQE_BYTES);
		status = get16(cq->va, (uint32_t)((size_t)head * DTV_NVME_CQE_BYTES) +
					   DTV_NVME_CQE_STATUS);
		if ((status & DTV_NVME_CQE_PHASE) == phase) {
			return true;
		}
		elapsed = now_us(n) - start;
		if (elapsed >= timeout_us) {
			return false;
		}
		if (elapsed < DTV_NVME_SPIN_US) {
			n->ops->delay_us(n->ctx, 10u);
		} else {
			n->ops->delay_us(n->ctx, 1000u);
		}
	}
}

/*
 * The next completion entry of a queue, if one is posted: the lock held.  Returns the
 * command id in *cid and the status word in *status, the result (dw0) in *dw0, and true;
 * the head and its phase move past the entry, and the head doorbell is rung.
 */
static bool reap_one(struct dtv_nvme *n, struct dtv_nvme_dma *cq, uint32_t entries, uint32_t *head,
		     uint32_t *phase, uint16_t *cid, uint16_t *status, uint32_t *dw0)
{
	uint8_t *cqe;
	uint32_t st;

	invalidate(n, cqe_at(cq, *head), DTV_NVME_CQE_BYTES);
	cqe = cqe_at(cq, *head);
	st = get16(cqe, DTV_NVME_CQE_STATUS);
	if ((st & DTV_NVME_CQE_PHASE) != *phase) {
		return false;
	}
	/* The entry is whole once its phase bit has turned, but nothing orders this processor's
	 * read of that bit before its reads of the rest: the command id could be the previous
	 * entry's.  The barrier, then everything again. */
	invalidate(n, cqe, DTV_NVME_CQE_BYTES);
	st = get16(cqe, DTV_NVME_CQE_STATUS);
	*cid = get16(cqe, DTV_NVME_CQE_CID);
	*status = (uint16_t)st;
	*dw0 = get32(cqe, DTV_NVME_CQE_DW0);
	*head = (*head + 1u) % entries;
	if (*head == 0u) {
		*phase ^= 1u;
	}
	return true;
}

/*
 * Put one command on the admin queue and wait for it: the lock held, one at a time.
 * DTV_NVME_OK and the result in *dw0 (when dw0 is not NULL) when the command completed with
 * success; DTV_NVME_ETIMEDOUT when it did not answer in time (the admin queue is then out of
 * step: only a controller reset puts it back, Malum); DTV_NVME_EIO otherwise.
 */
static int admin_exec(struct dtv_nvme *n, const uint8_t *sqe, uint32_t *dw0)
{
	uint8_t *entry;
	uint16_t cid = (uint16_t)n->admin_cid;
	uint16_t got_cid, status;
	uint32_t got_dw0;
	bool ok;

	if (n->admin_outstanding != 0u) {
		/* A command is still outstanding: the queue is out of step. */
		return DTV_NVME_EIO;
	}
	entry = (uint8_t *)n->admin_sq.va + (size_t)n->admin_tail * DTV_NVME_SQE_BYTES;
	memcpy0(entry, sqe, DTV_NVME_SQE_BYTES);
	/* The command id: 1 and up, never 0 twice while a command is outstanding. */
	n->admin_cid = (n->admin_cid + 1u) & 0x7fffu;
	if (n->admin_cid == 0u) {
		n->admin_cid = 1u;
	}
	put16(entry, DTV_NVME_SQE_CID, cid);
	clean(n, entry, DTV_NVME_SQE_BYTES);
	n->admin_tail = (n->admin_tail + 1u) % DTV_NVME_ADMIN_ENTRIES;
	n->admin_outstanding = 1u;
	ring_sq(n, 0u, n->admin_tail);

	ok = wait_cqe(n, &n->admin_cq, n->admin_head, n->admin_phase, DTV_NVME_ADMIN_TIMEOUT_US);
	if (!ok) {
		n->cmd_timeouts++;
		return DTV_NVME_ETIMEDOUT;
	}
	got_cid = 0u;
	status = 0u;
	got_dw0 = 0u;
	(void)reap_one(n, &n->admin_cq, DTV_NVME_ADMIN_ENTRIES, &n->admin_head, &n->admin_phase,
		       &got_cid, &status, &got_dw0);
	ring_cq(n, 0u, n->admin_head);
	n->admin_outstanding = 0u;
	if (got_cid != cid) {
		n->bad_completions++;
		return DTV_NVME_EIO;
	}
	if (DTV_NVME_CQE_SC(status) != DTV_NVME_SC_SUCCESS ||
	    DTV_NVME_CQE_SCT(status) != DTV_NVME_SCT_GENERIC) {
		n->io_errors++;
		LOG("dtv nvme: an admin command (opcode 0x%02x) completed with status 0x%04x\n",
		    (unsigned)sqe[DTV_NVME_SQE_OPC], (unsigned)status);
		return DTV_NVME_EIO;
	}
	if (dw0 != NULL) {
		*dw0 = got_dw0;
	}
	return DTV_NVME_OK;
}

/* ---- Start: disable, the admin queue, enable, identify, the I/O queue pair ------------------ */

static bool controller_ready(struct dtv_nvme *n, bool want_ready)
{
	return wait_csts(n, DTV_NVME_CSTS_RDY, want_ready ? DTV_NVME_CSTS_RDY : 0u,
			 n->ready_timeout_us);
}

/* Every interrupt masked, CC.EN = 0, and a wait for not ready. */
static bool controller_disable(struct dtv_nvme *n)
{
	wr32(n, DTV_NVME_INTMS, 0xffffffffu);
	wr32(n, DTV_NVME_CC, 0u);
	return controller_ready(n, false);
}

/*
 * No buffer of ours is within the controller's reach when this returns: disabled, or, when it does
 * not stop, its bus mastering cut.  The lock held.  Before the requests it still holds are ended:
 * their buffers go back to their owners, and a read that came late would write into them.
 */
static void stop_dma(struct dtv_nvme *n)
{
	if (!controller_disable(n) && n->ops->bus_master_off != NULL) {
		n->ops->bus_master_off(n->ctx);
	}
}

/* The admin queue pair is programmed, and the controller is enabled. */
static bool admin_enable(struct dtv_nvme *n)
{
	memset0(n->admin_sq.va, sqe_bytes(DTV_NVME_ADMIN_ENTRIES));
	memset0(n->admin_cq.va, cqe_bytes(DTV_NVME_ADMIN_ENTRIES));
	n->admin_tail = 0u;
	n->admin_head = 0u;
	n->admin_phase = 1u; /* the controller's first entries carry the bit set */
	n->admin_outstanding = 0u;
	n->admin_cid = 1u;
	clean(n, n->admin_sq.va, sqe_bytes(DTV_NVME_ADMIN_ENTRIES));
	clean(n, n->admin_cq.va, cqe_bytes(DTV_NVME_ADMIN_ENTRIES));
	wr32(n, DTV_NVME_AQA, (DTV_NVME_ADMIN_ENTRIES - 1u) |
				   ((DTV_NVME_ADMIN_ENTRIES - 1u) << DTV_NVME_AQA_ACQS_SHIFT));
	wr64(n, DTV_NVME_ASQ, n->admin_sq.bus);
	wr64(n, DTV_NVME_ACQ, n->admin_cq.bus);
	wr32(n, DTV_NVME_CC, cc_value(DTV_NVME_CC_SHN_NONE));
	return controller_ready(n, true);
}

static bool alloc_one(struct dtv_nvme *n, struct dtv_nvme_dma *d, size_t bytes)
{
	void *va = n->ops->dma_alloc(n->ctx, bytes, &d->bus);

	if (va == NULL) {
		d->va = NULL;
		d->bus = 0u;
		d->size = 0u;
		return false;
	}
	d->va = va;
	d->size = bytes;
	return true;
}

/*
 * The memory of the queues: each queue its own page-aligned block, as the controller asks
 * (N/section 3.1.5: the queue bases are page aligned and the queues contiguous), one page for
 * the identify data, and one PRP list page per entry of the I/O submission queue.
 */
static bool alloc_queues(struct dtv_nvme *n)
{
	if (!alloc_one(n, &n->admin_sq, DTV_NVME_PAGE_BYTES) ||
	    !alloc_one(n, &n->admin_cq, DTV_NVME_PAGE_BYTES) ||
	    !alloc_one(n, &n->io_sq, DTV_NVME_PAGE_BYTES) ||
	    !alloc_one(n, &n->io_cq, DTV_NVME_PAGE_BYTES) ||
	    !alloc_one(n, &n->scratch, DTV_NVME_PAGE_BYTES) ||
	    !alloc_one(n, &n->prp, (size_t)DTV_NVME_IO_ENTRIES * DTV_NVME_PAGE_BYTES)) {
		return false;
	}
	return true;
}

static void free_queues(struct dtv_nvme *n)
{
	struct dtv_nvme_dma *all[6];
	uint32_t i;

	all[0] = &n->admin_sq;
	all[1] = &n->admin_cq;
	all[2] = &n->io_sq;
	all[3] = &n->io_cq;
	all[4] = &n->scratch;
	all[5] = &n->prp;
	for (i = 0u; i < 6u; i++) {
		if (all[i]->va != NULL) {
			n->ops->dma_free(n->ctx, all[i]->va, all[i]->size);
		}
		all[i]->va = NULL;
		all[i]->bus = 0u;
		all[i]->size = 0u;
	}
}

/* The PRP list page of the command at entry `slot' of the I/O submission queue. */
static uint8_t *prp_page(const struct dtv_nvme *n, uint32_t slot)
{
	return (uint8_t *)n->prp.va + (size_t)slot * DTV_NVME_PAGE_BYTES;
}

static uint64_t prp_page_bus(const struct dtv_nvme *n, uint32_t slot)
{
	return n->prp.bus + (uint64_t)slot * DTV_NVME_PAGE_BYTES;
}

/*
 * Reset the I/O queue pair's state, as the controller has it after a reset: nothing
 * outstanding, the entries free, the list pages cleared.
 */
static void io_reset(struct dtv_nvme *n)
{
	uint32_t i;

	memset0(n->io_sq.va, sqe_bytes(DTV_NVME_IO_ENTRIES));
	memset0(n->io_cq.va, cqe_bytes(DTV_NVME_IO_ENTRIES));
	memset0(n->prp.va, (size_t)DTV_NVME_IO_ENTRIES * DTV_NVME_PAGE_BYTES);
	clean(n, n->io_sq.va, sqe_bytes(DTV_NVME_IO_ENTRIES));
	clean(n, n->io_cq.va, cqe_bytes(DTV_NVME_IO_ENTRIES));
	n->io_tail = 0u;
	n->io_head = 0u;
	/* The phase tag the host holds: the controller posts its first entries with the bit
	 * set and inverts it each time its tail wraps (N/"Completion Queue Entry"), so the tag
	 * starts at 1: an entry is new when its bit equals the tag.  A cleared entry, bit 0,
	 * is not. */
	n->io_phase = 1u;
	n->io_outstanding = 0u;
	for (i = 0u; i < DTV_NVME_IO_ENTRIES; i++) {
		n->slot_used[i] = false;
		n->slot_time[i] = 0u;
		/* slot_req is left alone: the caller says what becomes of the requests. */
	}
}

/*
 * Enable the controller and create the I/O queue pair (Malum's
 * enable_controller_and_create_ioq): the lock held.  On a failure the controller is left
 * disabled and the I/O queue pair is gone: never enabled on queues that are about to be
 * freed.
 */
static int enable_and_create_ioq(struct dtv_nvme *n)
{
	uint8_t sqe[DTV_NVME_SQE_BYTES];
	int rc;

	/* Disabled FIRST: a controller that still runs walks the PRP lists of the commands it
	 * holds, and a list cleared under it sends its data to address 0. */
	if (!controller_disable(n)) {
		return DTV_NVME_ETIMEDOUT;
	}
	io_reset(n);
	if (!admin_enable(n)) {
		/* It did not come: left disabled, with no queue of ours to write to. */
		(void)controller_disable(n);
		return DTV_NVME_ETIMEDOUT;
	}

	/* The number of queues: NCQ = 0 and NSQ = 0 ask for one of each (N/section 5.17). */
	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_SET_FEATURES;
	put32(sqe, DTV_NVME_SQE_CDW10, DTV_NVME_FID_NUM_QUEUES);
	rc = admin_exec(n, sqe, NULL);
	if (rc != DTV_NVME_OK) {
		(void)controller_disable(n);
		return rc;
	}

	/* The I/O completion queue first, as its submission queue is created on it: queue 1, 64
	 * entries, physically contiguous, interrupt vector 0 (N/Create I/O Completion Queue). */
	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_CREATE_IO_CQ;
	put64(sqe, DTV_NVME_SQE_PRP1, n->io_cq.bus);
	put32(sqe, DTV_NVME_SQE_CDW10, 1u | ((DTV_NVME_IO_ENTRIES - 1u) << 16));
	put32(sqe, DTV_NVME_SQE_CDW11, 1u);
	rc = admin_exec(n, sqe, NULL);
	if (rc != DTV_NVME_OK) {
		(void)controller_disable(n);
		return rc;
	}

	/* The I/O submission queue: queue 1, 64 entries, physically contiguous, on queue 1
	 * (N/Create I/O Submission Queue: CDW11 is the queue flags, then the CQ id). */
	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_CREATE_IO_SQ;
	put64(sqe, DTV_NVME_SQE_PRP1, n->io_sq.bus);
	put32(sqe, DTV_NVME_SQE_CDW10, 1u | ((DTV_NVME_IO_ENTRIES - 1u) << 16));
	put32(sqe, DTV_NVME_SQE_CDW11, 1u | (1u << 16));
	rc = admin_exec(n, sqe, NULL);
	if (rc != DTV_NVME_OK) {
		(void)controller_disable(n);
		return rc;
	}
	return DTV_NVME_OK;
}

/* ---- Identify ------------------------------------------------------------------------------ */

/*
 * What Identify says of the controller and the namespace, into n.  The sizes and the offsets
 * are N/figure 247 (Identify Controller) and figure 249 (Identify Namespace); the block
 * sizes taken are 512 and 4096 bytes, the ones the shell is tried with.  The largest transfer
 * is MDTS in units of the memory page, and never more than one PRP list page describes.
 */
int dtv_nvme_check_identify(struct dtv_nvme *n, const uint8_t *ctrl, const uint8_t *ns)
{
	uint32_t mdts = ctrl[DTV_NVME_ID_CTRL_MDTS];
	uint8_t vwc = ctrl[DTV_NVME_ID_CTRL_VWC];
	/* the format's index: bits 3:0, and bits 6:5 above them when there are more than 16 */
	uint8_t flbas = (uint8_t)((ns[DTV_NVME_ID_NS_FLBAS] & DTV_NVME_FLBAS_MASK) |
				  (ns[DTV_NVME_ID_NS_NLBAF] > 15u
				       ? ((ns[DTV_NVME_ID_NS_FLBAS] >> 5) & 3u) << 4
				       : 0u));
	uint32_t lbaf;
	uint32_t ds;
	uint64_t nsze = get64(ns, DTV_NVME_ID_NS_NSZE);
	uint64_t transfer;

	n->nblocks = 0u;
	n->block_size = 0u;
	n->max_transfer = 0u;
	n->has_vwc = false;
	if (ns[DTV_NVME_ID_NS_NLBAF] < flbas) {
		return DTV_NVME_EINVAL; /* the formatted LBA format is not among the namespace's */
	}
	lbaf = get32(ns, DTV_NVME_ID_NS_LBAF + flbas * 4u);
	ds = DTV_NVME_LBAF_DS(lbaf);
	if (ds != 9u && ds != 12u) {
		return DTV_NVME_EINVAL;
	}
	if ((lbaf & 0xffffu) != 0u) {
		/* Metadata (MS, bits 15:0) goes with each block, in the same buffer for some
		 * formats: a transfer would then be longer than its buffer. */
		return DTV_NVME_EINVAL;
	}
	if (nsze == 0u) {
		return DTV_NVME_EINVAL;
	}
	transfer = DTV_NVME_TRANSFER_MAX;
	if (mdts != 0u) {
		if (mdts > 20u) {
			return DTV_NVME_EINVAL; /* more than a 32-bit length could say */
		}
		transfer = (uint64_t)DTV_NVME_PAGE_BYTES << mdts;
		if (transfer > DTV_NVME_TRANSFER_MAX) {
			transfer = DTV_NVME_TRANSFER_MAX;
		}
	}
	/* One command never asks for more blocks than CDW12.NLB can say. */
	if (transfer / (1u << ds) > DTV_NVME_NLB_MAX) {
		transfer = DTV_NVME_NLB_MAX << ds;
	}
	n->nblocks = nsze;
	n->block_size = 1u << ds;
	n->max_transfer = (uint32_t)transfer;
	n->has_vwc = (vwc & DTV_NVME_VWC_PRESENT) != 0u;

	/* The shutdown: RTD3E in microseconds (bytes 91:88), rounded up to milliseconds, at
	 * least a second and at most five (Malum's quiesce_policy.hpp). */
	uint32_t rtd3e = get32(ctrl, DTV_NVME_ID_CTRL_RTD3E);
	uint64_t ms = (uint64_t)rtd3e / 1000u + ((rtd3e % 1000u) != 0u ? 1u : 0u);
	if (rtd3e == 0u || ms < DTV_NVME_SHUTDOWN_TIMEOUT_MIN_US / 1000u) {
		ms = DTV_NVME_SHUTDOWN_TIMEOUT_MIN_US / 1000u;
	}
	if (ms > DTV_NVME_SHUTDOWN_TIMEOUT_US / 1000u) {
		ms = DTV_NVME_SHUTDOWN_TIMEOUT_US / 1000u;
	}
	n->shutdown_timeout_us = (uint32_t)(ms * 1000u);
	return DTV_NVME_OK;
}

/*
 * Identify Controller and Identify Namespace 1, into the core's pages: the lock held.
 * DTV_NVME_OK, or the error of the command or of what it said.
 */
static int identify(struct dtv_nvme *n)
{
	uint8_t sqe[DTV_NVME_SQE_BYTES];
	int rc;

	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_IDENTIFY;
	put32(sqe, DTV_NVME_SQE_CDW10, DTV_NVME_CNS_CTRL);
	put64(sqe, DTV_NVME_SQE_PRP1, n->scratch.bus);
	rc = admin_exec(n, sqe, NULL);
	if (rc != DTV_NVME_OK) {
		return rc;
	}
	/* The controller wrote the page: invalidated before it is read. */
	invalidate(n, n->scratch.va, DTV_NVME_PAGE_BYTES);
	memcpy0(n->id_ctrl, n->scratch.va, DTV_NVME_PAGE_BYTES);

	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_IDENTIFY;
	put32(sqe, DTV_NVME_SQE_NSID, DTV_NVME_NSID_FIRST);
	put32(sqe, DTV_NVME_SQE_CDW10, DTV_NVME_CNS_NS);
	put64(sqe, DTV_NVME_SQE_PRP1, n->scratch.bus);
	rc = admin_exec(n, sqe, NULL);
	if (rc != DTV_NVME_OK) {
		return rc;
	}
	invalidate(n, n->scratch.va, DTV_NVME_PAGE_BYTES);
	memcpy0(n->id_ns, n->scratch.va, DTV_NVME_PAGE_BYTES);
	n->nsid = DTV_NVME_NSID_FIRST;
	return dtv_nvme_check_identify(n, n->id_ctrl, n->id_ns);
}

/* ---- PRP lists (N/figure 17) --------------------------------------------------------------- */

/*
 * The PRP entries of one command over [off, off + bytes) of a request's buffer: PRP1 in the
 * command, and PRP2, a page when the rest fits in one, else the list page of the command's
 * entry (N/figure 17).  The buffer is walked page by page: the first entry may start in the
 * middle of a page, every other one is a whole page or the last part of one, and every entry
 * but the last ends on a page boundary, or the controller would read or write past it into
 * the wrong memory (Malum).  The data is cleaned before a write and invalidated before a
 * read, run by run, over the range of the command.
 * The lock held.  DTV_NVME_OK, DTV_NVME_EINVAL when the buffer ends early, when a run does
 * not start where an entry must, or when one list page cannot hold the entries.
 */
static int build_prps(struct dtv_nvme *n, struct dtv_nvme_req *req, uint64_t off, uint64_t bytes,
		      uint32_t slot, uint8_t *sqe)
{
	struct dtv_nvme_seg seg;
	uint8_t *list = prp_page(n, slot);
	uint64_t prp1 = 0u, prp2 = 0u;
	uint64_t done = 0u, at = off, run_left = 0u, seg_bus = 0u;
	uint32_t count = 0u;
	bool first = true, is_write = req->op == DTV_NVME_OP_WRITE;

	while (done < bytes) {
		uint64_t page_off, chunk;

		if (run_left == 0u) {
			/* The next run of the buffer: it starts at `at` and ends on a page
			 * boundary or at the end of the buffer (the ops promise it). */
			if (req->seg(req, at, &seg) != DTV_NVME_OK || seg.len == 0u ||
			    (at & 3u) != 0u || (seg.bus & 3u) != 0u) {
				return DTV_NVME_EINVAL;
			}
			seg_bus = seg.bus;
			run_left = seg.len;
			/* The cache operation covers the part of the run the command uses, which
			 * may be less than the whole run: the last command of a request. */
			if (run_left > bytes - done) {
				run_left = bytes - done;
			}
			if (is_write) {
				clean(n, seg.va, (size_t)run_left);
			} else {
				invalidate(n, seg.va, (size_t)run_left);
			}
		}
		page_off = seg_bus & (DTV_NVME_PAGE_BYTES - 1u);
		chunk = DTV_NVME_PAGE_BYTES - page_off;
		if (chunk > run_left) {
			chunk = run_left;
		}
		if (chunk > bytes - done) {
			chunk = bytes - done;
		}
		if (first) {
			prp1 = seg_bus;
			first = false;
		} else {
			if (page_off != 0u) {
				/* A run of the buffer ended inside a page and another follows: no
				 * entry can say that (an entry is contiguous within a page), and
				 * a command that went on would read or write the wrong memory. */
				return DTV_NVME_EINVAL;
			}
			if (count >= DTV_NVME_PRP_PER_PAGE) {
				return DTV_NVME_EINVAL; /* more entries than one list page holds */
			}
			put64(list, count * 8u, seg_bus);
			count++;
		}
		seg_bus += chunk;
		run_left -= chunk;
		at += chunk;
		done += chunk;
	}
	put64(sqe, DTV_NVME_SQE_PRP1, prp1);
	if (count == 1u) {
		prp2 = get64(list, 0u);
	} else if (count > 1u) {
		prp2 = prp_page_bus(n, slot);
		clean(n, list, (size_t)count * 8u);
	}
	put64(sqe, DTV_NVME_SQE_PRP2, prp2);
	return DTV_NVME_OK;
}

/* ---- I/O commands -------------------------------------------------------------------------- */

/* True when a request is within the namespace: the sums cannot overflow. */
static bool range_ok(const struct dtv_nvme *n, uint64_t lba, uint64_t nblocks)
{
	return nblocks != 0u && lba < n->nblocks && nblocks <= n->nblocks - lba;
}

/* The largest number of whole blocks of one command. */
static uint64_t max_blocks(const struct dtv_nvme *n)
{
	return n->max_transfer / n->block_size;
}

/*
 * Submit the next chunk of a request, at entry `slot' of the I/O submission queue: the lock
 * held, the entry free.  The request's first chunk when req->nchunk is 0, else the one after
 * the bytes req->off names.  DTV_NVME_OK, or an error that leaves the entry free.
 */
static int submit_chunk(struct dtv_nvme *n, struct dtv_nvme_req *req, uint32_t slot)
{
	uint8_t *entry = (uint8_t *)n->io_sq.va + (size_t)slot * DTV_NVME_SQE_BYTES;
	uint8_t sqe[DTV_NVME_SQE_BYTES];
	uint64_t lba, blocks, bytes;
	int rc;

	if (req->op == DTV_NVME_OP_FLUSH) {
		lba = 0u;
		blocks = 0u;
		bytes = 0u;
	} else {
		lba = req->lba + req->bytes_done / n->block_size;
		blocks = req->nblocks - req->bytes_done / n->block_size;
		if (blocks > max_blocks(n)) {
			blocks = max_blocks(n);
		}
		/* Checked again here, where the command is built: nothing past the namespace. */
		if (!range_ok(n, lba, blocks) || blocks > DTV_NVME_NLB_MAX) {
			return DTV_NVME_EINVAL;
		}
		bytes = blocks * (uint64_t)n->block_size;
	}

	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = req->op == DTV_NVME_OP_WRITE ? DTV_NVME_OPC_WRITE
				  : (req->op == DTV_NVME_OP_READ ? DTV_NVME_OPC_READ
								  : DTV_NVME_OPC_FLUSH);
	put16(sqe, DTV_NVME_SQE_CID, (uint16_t)slot);
	put32(sqe, DTV_NVME_SQE_NSID, DTV_NVME_NSID_FIRST);
	if (bytes != 0u) {
		put32(sqe, DTV_NVME_SQE_CDW10, (uint32_t)(lba & 0xffffffffu));
		put32(sqe, DTV_NVME_SQE_CDW11, (uint32_t)(lba >> 32));
		/* NLB is the block count less one. */
		put32(sqe, DTV_NVME_SQE_CDW12, (uint32_t)(blocks - 1u));
		rc = build_prps(n, req, req->bytes_done, bytes, slot, sqe);
		if (rc != DTV_NVME_OK) {
			return rc;
		}
	}
	memcpy0(entry, sqe, DTV_NVME_SQE_BYTES);
	clean(n, entry, DTV_NVME_SQE_BYTES);

	n->slot_used[slot] = true;
	n->slot_req[slot] = req;
	n->slot_time[slot] = now_us(n);
	req->slot = (uint8_t)slot;
	req->off = req->bytes_done;
	req->nchunk = (uint32_t)blocks;
	req->in_flight = true;
	n->io_tail = (n->io_tail + 1u) % DTV_NVME_IO_ENTRIES;
	n->io_outstanding++;
	n->wake_seq++;
	n->submitted++;
	ring_sq(n, 1u, n->io_tail);
	return DTV_NVME_OK;
}

/* Take the next free entry of the I/O submission queue, or DTV_NVME_IO_ENTRIES. */
static uint32_t take_slot(struct dtv_nvme *n)
{
	uint32_t slot = n->io_tail;

	if (n->slot_used[slot]) {
		return DTV_NVME_IO_ENTRIES;
	}
	return slot;
}

/* ---- Completion ---------------------------------------------------------------------------- */

/* Put a request on a list of those to call back, no lock held: newest last. */
static void list_add(struct dtv_nvme_req **head, struct dtv_nvme_req **tail,
		     struct dtv_nvme_req *req)
{
	req->next = NULL;
	if (*tail != NULL) {
		(*tail)->next = req;
	} else {
		*head = req;
	}
	*tail = req;
}

/* Call back every request of a list, once each: no lock held. */
static void call_back(struct dtv_nvme *n, struct dtv_nvme_req *head)
{
	struct dtv_nvme_req *req, *next;

	for (req = head; req != NULL; req = next) {
		void (*done)(struct dtv_nvme_req *req, int status) = req->done;
		int status = req->status;

		next = req->next;
		req->next = NULL;
		req->done = NULL;
		req->in_flight = false;
		n->completions++;
		if (done != NULL) {
			done(req, status);
		}
	}
}

/*
 * A request is over, well or badly: the lock held.  It goes on the list of those to call
 * back.  The data of a read that succeeded is invalidated once more before the caller reads
 * it: the controller wrote it after the first invalidation.
 */
static void end_request(struct dtv_nvme *n, struct dtv_nvme_req *req, int status,
			struct dtv_nvme_req **head, struct dtv_nvme_req **tail)
{
	if (status == DTV_NVME_OK && req->op == DTV_NVME_OP_READ && req->bytes_done != 0u) {
		uint64_t at = 0u;
		struct dtv_nvme_seg seg;

		while (at < req->bytes_done) {
			if (req->seg(req, at, &seg) != DTV_NVME_OK) {
				break;
			}
			if (seg.len > req->bytes_done - at) {
				seg.len = req->bytes_done - at;
			}
			invalidate(n, seg.va, (size_t)seg.len);
			at += seg.len;
		}
	}
	req->status = status;
	list_add(head, tail, req);
}

/* The opcode of a request, for the logs. */
static uint8_t opcod_of(const struct dtv_nvme_req *req)
{
	if (req->op == DTV_NVME_OP_WRITE) {
		return DTV_NVME_OPC_WRITE;
	}
	return req->op == DTV_NVME_OP_READ ? DTV_NVME_OPC_READ : DTV_NVME_OPC_FLUSH;
}

/*
 * Take what the I/O completion queue holds: the lock held.  Each entry taken frees its
 * submission entry; a request whose chunk succeeded is given its next chunk or is ended;
 * one whose chunk failed is retried once or ended.  The head doorbell is rung once, at the
 * end, for all the entries taken.
 */
static void reap_io(struct dtv_nvme *n, struct dtv_nvme_req **head, struct dtv_nvme_req **tail)
{
	uint16_t cid, status;
	uint32_t dw0;
	uint32_t taken = 0u;

	while (n->io_outstanding != 0u &&
	       reap_one(n, &n->io_cq, DTV_NVME_IO_ENTRIES, &n->io_head, &n->io_phase, &cid, &status,
			&dw0)) {
		struct dtv_nvme_req *req;
		bool success;

		taken++;
		if (cid >= DTV_NVME_IO_ENTRIES || !n->slot_used[cid]) {
			/* A completion for no command of ours: the queues are out of step. */
			n->bad_completions++;
			n->recovering = true;
			break;
		}
		req = n->slot_req[cid];
		n->slot_used[cid] = false;
		n->slot_req[cid] = NULL;
		n->io_outstanding--;
		success = (status & ~DTV_NVME_CQE_PHASE) == 0u;
		if (success) {
			if (req->op != DTV_NVME_OP_FLUSH) {
				req->bytes_done += (uint64_t)req->nchunk * n->block_size;
				if (req->bytes_done < req->nblocks * (uint64_t)n->block_size) {
					/* More to move: the request asks for an entry again. */
					list_add(&n->ready_head, &n->ready_tail, req);
					continue;
				}
			}
			end_request(n, req, DTV_NVME_OK, head, tail);
			continue;
		}
		n->io_errors++;
		if ((n->io_errors & (n->io_errors - 1u)) == 0u) {
			LOG("dtv nvme: %u commands failed (last: opcode 0x%02x at lba %llu, status "
			    "0x%04x)\n",
			    (unsigned)n->io_errors, (unsigned)opcod_of(req),
			    (unsigned long long)req->lba, (unsigned)status);
		}
		if (!req->retried) {
			/* Failed, and nothing else is known: once again. */
			req->retried = true;
			list_add(&n->ready_head, &n->ready_tail, req);
		} else {
			end_request(n, req, DTV_NVME_EIO, head, tail);
		}
	}
	if (taken != 0u) {
		ring_cq(n, 1u, n->io_head);
	}
}

/*
 * Give the requests waiting for a submission entry their entries: the lock held.  A request
 * whose chunk cannot be built is ended with that error.
 */
static void feed_ready(struct dtv_nvme *n, struct dtv_nvme_req **head, struct dtv_nvme_req **tail)
{
	while (n->ready_head != NULL && n->io_outstanding < DTV_NVME_IO_OUTSTANDING_MAX) {
		struct dtv_nvme_req *req = n->ready_head;
		uint32_t slot = take_slot(n);
		int rc;

		if (slot == DTV_NVME_IO_ENTRIES) {
			return;
		}
		n->ready_head = req->next;
		req->next = NULL;
		if (n->ready_head == NULL) {
			n->ready_tail = NULL;
		}
		rc = submit_chunk(n, req, slot);
		if (rc != DTV_NVME_OK) {
			end_request(n, req, rc, head, tail);
		}
	}
}

/* ---- Recovery: a timeout, or a controller in fatal status ------------------------------- */

/*
 * After a reset, what was in flight and waiting is tried again once, or ended: the lock
 * held.  Nothing was lost with the reset: the requests are on the list, and each starts
 * again from the first block not known to be on the medium (bytes_done).
 */
static void retry_or_end(struct dtv_nvme *n, struct dtv_nvme_req **head,
			 struct dtv_nvme_req **tail)
{
	struct dtv_nvme_req *req, *next;

	req = n->ready_head;
	n->ready_head = NULL;
	n->ready_tail = NULL;
	for (; req != NULL; req = next) {
		next = req->next;
		req->next = NULL;
		if (req->retried) {
			end_request(n, req, DTV_NVME_EIO, head, tail);
		} else {
			req->retried = true;
			list_add(&n->ready_head, &n->ready_tail, req);
		}
	}
	feed_ready(n, head, tail);
}

/*
 * Recover a controller that failed under load: the lock held.  The oldest command that
 * timed out is aborted first (N/Abort); if that does not settle it, or if the controller
 * is in fatal status, the controller is reset and the queue pair created again, and every
 * request is tried again once or ended.  After a reset that fails, the core is dead.
 */
static void recover(struct dtv_nvme *n, struct dtv_nvme_req **head, struct dtv_nvme_req **tail)
{
	uint8_t sqe[DTV_NVME_SQE_BYTES];
	uint32_t csts;
	uint32_t oldest = DTV_NVME_IO_ENTRIES;
	uint64_t oldest_time = 0u;
	uint32_t i;
	int rc;

	n->recovering = true;
	csts = rd32(n, DTV_NVME_CSTS);
	if (csts == DTV_NVME_CSTS_GONE || (csts & DTV_NVME_CSTS_CFS) != 0u) {
		goto reset;
	}

	/* The command that has waited the longest. */
	for (i = 0u; i < DTV_NVME_IO_ENTRIES; i++) {
		if (n->slot_used[i] && (oldest == DTV_NVME_IO_ENTRIES || n->slot_time[i] < oldest_time)) {
			oldest = i;
			oldest_time = n->slot_time[i];
		}
	}
	if (oldest == DTV_NVME_IO_ENTRIES) {
		n->recovering = false;
		return;
	}
	n->cmd_timeouts++;
	if ((n->cmd_timeouts & (n->cmd_timeouts - 1u)) == 0u) {
		LOG("dtv nvme: a command timed out (opcode 0x%02x at lba %llu): aborting it\n",
		    (unsigned)opcod_of(n->slot_req[oldest]),
		    (unsigned long long)n->slot_req[oldest]->lba);
	}

	/*
	 * Abort the command: its id and its queue (N/Abort: CDW10 is the command id, then the
	 * submission queue id).  The controller answers the abort on the admin queue, and the
	 * command itself, with "Command Aborted Requested", on the I/O queue.
	 */
	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = DTV_NVME_OPC_ABORT;
	put32(sqe, DTV_NVME_SQE_CDW10, (uint32_t)oldest | (1u << 16));
	rc = admin_exec(n, sqe, NULL);
	reap_io(n, head, tail);
	if (rc == DTV_NVME_OK && !n->slot_used[oldest]) {
		/* Aborted, or completed while the abort was on its way: its request was
		 * dealt with.  What waits for an entry gets it. */
		n->recovering = false;
		feed_ready(n, head, tail);
		return;
	}
reset:
	/*
	 * The abort did not settle it, or the controller failed: it is reset.  Nothing is lost:
	 * every request in flight goes back on the list before the reset, and is tried again
	 * once, or ended.
	 */
	for (i = 0u; i < DTV_NVME_IO_ENTRIES; i++) {
		if (n->slot_req[i] != NULL) {
			list_add(&n->ready_head, &n->ready_tail, n->slot_req[i]);
			n->slot_req[i] = NULL;
		}
		n->slot_used[i] = false;
	}
	n->io_outstanding = 0u;
	n->resets++;
	if ((n->resets & (n->resets - 1u)) == 0u) {
		LOG("dtv nvme: resetting the controller (%s)\n",
		    csts == DTV_NVME_CSTS_GONE ? "it left the bus"
			  : ((csts & DTV_NVME_CSTS_CFS) != 0u ? "fatal status" : "a lost command"));
	}
	rc = enable_and_create_ioq(n);
	if (rc != DTV_NVME_OK) {
		/* The controller did not come back: every request is ended with an error, once,
		 * and the core is dead. */
		struct dtv_nvme_req *req, *next;

		LOG("dtv nvme: the controller did not come back after the reset (%d): every "
		    "request is failed\n",
		    rc);
		n->dead = true;
		stop_dma(n);
		req = n->ready_head;
		n->ready_head = NULL;
		n->ready_tail = NULL;
		for (; req != NULL; req = next) {
			next = req->next;
			end_request(n, req, DTV_NVME_EIO, head, tail);
		}
		n->recovering = false;
		return;
	}
	retry_or_end(n, head, tail);
	n->recovering = false;
}

/*
 * End every request the core still has, with an error, once each: the lock held, the controller out
 * of reach of their buffers (stop_dma).
 */
static void end_all(struct dtv_nvme *n, struct dtv_nvme_req **head, struct dtv_nvme_req **tail)
{
	struct dtv_nvme_req *req, *next;
	uint32_t i;

	for (i = 0u; i < DTV_NVME_IO_ENTRIES; i++) {
		n->slot_used[i] = false;
		if (n->slot_req[i] != NULL) {
			end_request(n, n->slot_req[i], DTV_NVME_EIO, head, tail);
			n->slot_req[i] = NULL;
		}
	}
	req = n->ready_head;
	n->ready_head = NULL;
	n->ready_tail = NULL;
	for (; req != NULL; req = next) {
		next = req->next;
		end_request(n, req, DTV_NVME_EIO, head, tail);
	}
	n->io_outstanding = 0u;
}

/* The controller is given up: out of reach of memory, and every request ended. */
static void give_up(struct dtv_nvme *n)
{
	struct dtv_nvme_req *head = NULL, *tail = NULL;

	lock(n);
	LOG("dtv nvme: a request outlived every recovery: the controller is given up\n");
	n->dead = true;
	stop_dma(n);
	end_all(n, &head, &tail);
	unlock(n);
	call_back(n, head);
}

/* ---- The public functions ------------------------------------------------------------------ */

void dtv_nvme_init(struct dtv_nvme *n, const struct dtv_nvme_ops *ops, void *ctx)
{
	memset0(n, sizeof(*n));
	n->ops = ops;
	n->ctx = ctx;
	n->admin_cid = 1u;
	n->db_stride = 4u;
	n->cc = cc_value(DTV_NVME_CC_SHN_NONE);
}

int dtv_nvme_start(struct dtv_nvme *n)
{
	uint64_t cap;
	uint32_t to, mpsmin, mpsmax;
	int rc;

	if (n == NULL || n->ops == NULL) {
		return DTV_NVME_EINVAL;
	}
	lock(n);
	cap = rd64(n, DTV_NVME_CAP);
	if (cap == 0u || cap == 0xffffffffffffffffull) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	/* The memory page the core uses is 4 KiB (CC.MPS = 0): the controller must accept
	 * it (N/"Controller Capabilities": MPSMIN and MPSMAX are 2^(12+n) bytes). */
	mpsmin = DTV_NVME_CAP_MPSMIN(cap);
	mpsmax = DTV_NVME_CAP_MPSMAX(cap);
	if (mpsmin != 0u || mpsmax < mpsmin) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	/* The queues the core creates must fit what the controller takes. */
	if (DTV_NVME_CAP_MQES(cap) < DTV_NVME_IO_ENTRIES - 1u) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	/* The doorbells of the two queue pairs must fit BAR0 (16 KiB: the registers, then the
	 * doorbells). */
	n->db_stride = DTV_NVME_CAP_DSTRD(cap);
	if (db_cq_off(n, 1u) + 4u > DTV_NVME_BAR0_BYTES) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	to = DTV_NVME_CAP_TO(cap);
	n->ready_timeout_us = (uint64_t)(to != 0u ? to : DTV_NVME_READY_TIMEOUT_DEFAULT_UNITS) *
			      500000ull;
	if (n->ready_timeout_us > DTV_NVME_READY_TIMEOUT_MAX_US) {
		n->ready_timeout_us = DTV_NVME_READY_TIMEOUT_MAX_US;
	}
	if ((cap & DTV_NVME_CAP_CSS_NVM) == 0u) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	if (!alloc_queues(n)) {
		LOG("dtv nvme: the queue memory could not be allocated\n");
		free_queues(n);
		unlock(n);
		return DTV_NVME_ENOMEM;
	}
	rc = enable_and_create_ioq(n);
	if (rc != DTV_NVME_OK) {
		LOG("dtv nvme: the controller could not be enabled (%d), CAP 0x%llx\n", rc,
		    (unsigned long long)cap);
		free_queues(n);
		unlock(n);
		return rc;
	}
	rc = identify(n);
	if (rc != DTV_NVME_OK) {
		LOG("dtv nvme: the controller or its namespace could not be identified (%d): the "
		    "core does not drive it\n",
		    rc);
		(void)controller_disable(n);
		free_queues(n);
		unlock(n);
		return rc;
	}
	n->started = true;
	n->ready = true;
	n->shutting = false;
	n->dead = false;
	LOG("dtv nvme: %s, NVMe %u.%u.%u, %llu blocks of %u bytes, up to %u KiB a command, %s\n",
	    "controller ready", (unsigned)((rd32(n, DTV_NVME_VS) >> 16) & 0xffu),
	    (unsigned)((rd32(n, DTV_NVME_VS) >> 8) & 0xffu), (unsigned)(rd32(n, DTV_NVME_VS) & 0xffu),
	    (unsigned long long)n->nblocks, (unsigned)n->block_size,
	    (unsigned)(n->max_transfer / 1024u),
	    n->has_vwc ? "a volatile write cache" : "no volatile write cache");
	unlock(n);
	return DTV_NVME_OK;
}

bool dtv_nvme_ready(const struct dtv_nvme *n)
{
	return n->ready && !n->shutting && !n->dead;
}

uint64_t dtv_nvme_wake_seq(const struct dtv_nvme *n)
{
	return n->wake_seq;
}

void dtv_nvme_stop(struct dtv_nvme *n)
{
	lock(n);
	n->stop = true;
	unlock(n);
	wake(n);
}

int dtv_nvme_submit(struct dtv_nvme *n, struct dtv_nvme_req *req)
{
	struct dtv_nvme_req *head = NULL, *tail = NULL;

	if (n == NULL || req == NULL || req->done == NULL || req->seg == NULL ||
	    (req->op != DTV_NVME_OP_READ && req->op != DTV_NVME_OP_WRITE &&
	     req->op != DTV_NVME_OP_FLUSH)) {
		return DTV_NVME_EINVAL;
	}
	if (req->op != DTV_NVME_OP_FLUSH && !range_ok(n, req->lba, req->nblocks)) {
		return DTV_NVME_EINVAL;
	}
	lock(n);
	if (!dtv_nvme_ready(n) || n->stop) {
		unlock(n);
		return (n->shutting || n->dead || n->stop) ? DTV_NVME_ESHUTDOWN : DTV_NVME_ENODEV;
	}
	req->bytes_done = 0u;
	req->in_flight = true;
	req->retried = false;
	req->next = NULL;
	req->off = 0u;
	req->nchunk = 0u;
	req->status = DTV_NVME_OK;
	/* It waits for an entry like any other: feed_ready gives it one now. */
	list_add(&n->ready_head, &n->ready_tail, req);
	feed_ready(n, &head, &tail);
	unlock(n);
	wake(n);
	call_back(n, head);
	return DTV_NVME_OK;
}

/*
 * One look: the completion queue, the recovery if a command timed out or the controller
 * failed, the requests waiting for an entry; the callbacks outside the lock.  Returns true
 * while a command is in flight or a request waits for an entry.
 */
static bool look(struct dtv_nvme *n)
{
	struct dtv_nvme_req *head = NULL, *tail = NULL;
	uint64_t now;
	uint32_t i;
	bool busy;

	lock(n);
	reap_io(n, &head, &tail);
	now = now_us(n);
	if (!n->recovering) {
		uint32_t csts = rd32(n, DTV_NVME_CSTS);

		for (i = 0u; i < DTV_NVME_IO_ENTRIES; i++) {
			if (n->slot_used[i] && now - n->slot_time[i] >= DTV_NVME_CMD_TIMEOUT_US) {
				n->recovering = true;
			}
		}
		if (csts == DTV_NVME_CSTS_GONE || (csts & DTV_NVME_CSTS_CFS) != 0u) {
			n->recovering = true;
		}
	}
	if (n->recovering) {
		recover(n, &head, &tail);
	}
	feed_ready(n, &head, &tail);
	busy = n->io_outstanding != 0u || n->ready_head != NULL;
	unlock(n);
	call_back(n, head);
	return busy;
}

void dtv_nvme_pump(struct dtv_nvme *n)
{
	(void)look(n);
}

void dtv_nvme_thread(struct dtv_nvme *n)
{
	struct dtv_nvme_req *head, *tail;
	uint64_t seq, spin_start;
	bool busy, stop;

	for (;;) {
		/* The counter is read before the look: a request submitted after this point
		 * changes it, and the sleep must not outlive its wake. */
		seq = n->wake_seq;
		busy = look(n);
		lock(n);
		stop = n->stop;
		unlock(n);
		if (stop) {
			break;
		}
		if (busy) {
			/* The first 50 us of a wait are spun, ten at a time. */
			spin_start = now_us(n);
			while (busy && now_us(n) - spin_start < DTV_NVME_SPIN_US) {
				n->ops->delay_us(n->ctx, 10u);
				seq = n->wake_seq;
				busy = look(n);
			}
		}
		/* Asleep until a request comes, or a millisecond passes while one is in
		 * flight.  With interrupts, the handler would call wake() here and nothing
		 * else would change. */
		n->ops->sleep_us(n->ctx, busy ? DTV_NVME_SLEEP_MAX_US : UINT32_MAX, seq);
	}

	/* Stopped: what is in flight is ended with an error, once each, nothing is lost. */
	head = NULL;
	tail = NULL;
	lock(n);
	n->ready = false;
	n->shutting = true;
	if (n->io_outstanding != 0u && !n->dead) {
		n->dead = true;
		stop_dma(n);
	}
	end_all(n, &head, &tail);
	unlock(n);
	call_back(n, head);
}

/* What a synchronous request waits on. */
struct nvme_sync {
	volatile int done;
	int status;
};

static void sync_done(struct dtv_nvme_req *req, int status)
{
	struct nvme_sync *c = (struct nvme_sync *)req->sync;

	c->status = status;
	c->done = 1;
}

/*
 * Submit a request and wait for it, looking at the completion queue and at the controller
 * like the completion thread does.  The longest the core can take to answer is bounded: the
 * recovery's worst case, twice over.  Never from the completion thread.
 */
static int submit_and_wait(struct dtv_nvme *n, struct dtv_nvme_req *req)
{
	struct nvme_sync c;
	uint64_t start, limit;
	bool given_up = false;
	int rc;

	c.done = 0;
	c.status = DTV_NVME_EIO;
	req->sync = &c; /* not the cookie: the caller's seg() finds the buffer by it */
	req->done = sync_done;
	rc = dtv_nvme_submit(n, req);
	if (rc != DTV_NVME_OK) {
		return rc;
	}
	limit = 2u * DTV_NVME_CMD_TIMEOUT_US + DTV_NVME_ABORT_TIMEOUT_US +
		2u * DTV_NVME_READY_TIMEOUT_MAX_US + 2u * DTV_NVME_ADMIN_TIMEOUT_US;
	start = now_us(n);
	while (c.done == 0) {
		if (!given_up && now_us(n) - start > limit) {
			/* The request and c are the core's until done() came, and they are on a
			 * caller's stack: everything is ended here rather than left behind. */
			give_up(n);
			given_up = true;
		}
		n->ops->delay_us(n->ctx, 100u);
		dtv_nvme_pump(n);
	}
	return c.status;
}

int dtv_nvme_submit_sync(struct dtv_nvme *n, struct dtv_nvme_req *req)
{
	if (n == NULL || req == NULL) {
		return DTV_NVME_EINVAL;
	}
	return submit_and_wait(n, req);
}

void dtv_nvme_release(struct dtv_nvme *n)
{
	if (n == NULL) {
		return;
	}
	lock(n);
	if (n->started) {
		/* never left enabled on queues whose memory is freed */
		stop_dma(n);
		n->started = false;
	}
	free_queues(n);
	n->ready = false;
	unlock(n);
}

/*
 * One admin command on the volatile write cache: the lock held.  cdw11 is the value to set;
 * *dw0 takes what a get answers.
 */
static int write_cache_cmd(struct dtv_nvme *n, uint8_t opc, uint32_t cdw11, uint32_t *dw0)
{
	uint8_t sqe[DTV_NVME_SQE_BYTES];

	memset0(sqe, sizeof(sqe));
	sqe[DTV_NVME_SQE_OPC] = opc;
	put32(sqe, DTV_NVME_SQE_CDW10, DTV_NVME_FID_VOLATILE_WC);
	put32(sqe, DTV_NVME_SQE_CDW11, cdw11);
	return admin_exec(n, sqe, dw0);
}

int dtv_nvme_get_write_cache(struct dtv_nvme *n, bool *enabled)
{
	uint32_t dw0 = 0u;
	int rc;

	if (n == NULL || enabled == NULL) {
		return DTV_NVME_EINVAL;
	}
	*enabled = false;
	lock(n);
	if (!dtv_nvme_ready(n)) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	if (!n->has_vwc) {
		unlock(n);
		return DTV_NVME_OK;
	}
	rc = write_cache_cmd(n, DTV_NVME_OPC_GET_FEATURES, 0u, &dw0);
	unlock(n);
	if (rc == DTV_NVME_OK) {
		*enabled = (dw0 & 1u) != 0u;
	}
	return rc;
}

int dtv_nvme_set_write_cache(struct dtv_nvme *n, bool enabled)
{
	int rc;

	if (n == NULL) {
		return DTV_NVME_EINVAL;
	}
	lock(n);
	if (!dtv_nvme_ready(n)) {
		unlock(n);
		return DTV_NVME_ENODEV;
	}
	if (!n->has_vwc) {
		unlock(n);
		return DTV_NVME_EINVAL;
	}
	rc = write_cache_cmd(n, DTV_NVME_OPC_SET_FEATURES, enabled ? 1u : 0u, NULL);
	unlock(n);
	return rc;
}

void dtv_nvme_shutdown(struct dtv_nvme *n)
{
	struct dtv_nvme_req *head = NULL, *tail = NULL;
	uint64_t start;
	bool quiet;

	if (n == NULL) {
		return;
	}
	lock(n);
	if (!n->started) {
		n->ready = false;
		n->shutting = true;
		unlock(n);
		return;
	}
	/* From here nothing is submitted any more: what is in flight is reaped, once. */
	n->shutting = true;
	n->ready = false;
	unlock(n);
	wake(n);

	/*
	 * The requests in flight are waited for, the completion thread reaping them; bounded by
	 * the longest a request can take with its recovery.
	 */
	start = now_us(n);
	for (;;) {
		lock(n);
		quiet = n->io_outstanding == 0u && n->ready_head == NULL && !n->recovering;
		unlock(n);
		if (quiet) {
			break;
		}
		if (now_us(n) - start > 2u * DTV_NVME_CMD_TIMEOUT_US + DTV_NVME_ABORT_TIMEOUT_US +
					  2u * DTV_NVME_READY_TIMEOUT_MAX_US) {
			break;
		}
		n->ops->delay_us(n->ctx, 1000u);
	}

	lock(n);
	if (!n->dead) {
		/*
		 * CC.SHN = 01b, the normal notification (N/"Shutdown Notification"): the
		 * controller flushes its volatile state, the write cache included, and
		 * answers CSTS.SHST = 10b.  Waited for as long as RTD3E says, at most 5 s.
		 */
		uint32_t csts = rd32(n, DTV_NVME_CSTS);

		if (csts != DTV_NVME_CSTS_GONE && (csts & DTV_NVME_CSTS_RDY) != 0u) {
			wr32(n, DTV_NVME_CC, cc_value(DTV_NVME_CC_SHN_NORMAL));
			if (wait_csts(n, DTV_NVME_CSTS_SHST_MASK, DTV_NVME_CSTS_SHST_CMPLT,
				      n->shutdown_timeout_us)) {
				LOG("dtv nvme: the controller's shutdown notification is complete\n");
			} else {
				LOG("dtv nvme: the controller did not complete its shutdown "
				    "(CSTS 0x%08x)\n",
				    (unsigned)rd32(n, DTV_NVME_CSTS));
			}
		} else {
			LOG("dtv nvme: the controller is not ready at the shutdown (CSTS 0x%08x): "
			    "no notification\n",
			    (unsigned)csts);
		}
	}
	/* Anything still held is ended here, once, when the controller can no longer write into its
	 * buffer: after the notification, not before. */
	if (n->io_outstanding != 0u) {
		n->dead = true;
		stop_dma(n);
	}
	end_all(n, &head, &tail);
	unlock(n);
	call_back(n, head);
}
