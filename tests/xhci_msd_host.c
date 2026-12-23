/*
 * A fake xHCI controller and a scripted USB BOT/SCSI disk, for a host test of the mass
 * storage recovery in iokit/Kernel/arm/dtv_xhci.c and dtv_usb_msd.c.  Built and run by
 * tests/test_xhci_msd.py, which compiles this file with both cores included, under ASan and
 * UBSan.  QEMU models neither the xHCI of the BCM2712 nor a disk that loses an answer.
 *
 * Two front-ends share one disk model (a BOT state machine over a byte store, with a script
 * that loses the answer of a stage):
 *   - the BOT layer alone, through struct dtv_usb_msd_ops (no xHCI): a lost answer in each
 *     stage, for a read, a write and a flush; a device that never answers; ENODEVICE; a
 *     CHECK CONDITION; UNIT ATTENTION after a reset; a retried write's data.
 *   - the whole stack (dtv_usb_msd.c over dtv_xhci.c) over a fake controller that models
 *     what a real xHCI does and refuses: endpoint states in the output device context, TDs
 *     left on a ring when the device does not answer, per-endpoint host and device sequence
 *     numbers (a mismatch means no completion), Context State Error for a Reset Endpoint on
 *     a Running endpoint and for a Stop Endpoint on a non-Running one, and babble when the
 *     device has more to send than a finished TD.
 *
 * The controller model's state rules (X/§4.6.6, §4.6.8, §4.6.9, §4.6.10, §4.8.3), as the
 * recovery relies on them: Stop Endpoint is legal only on a Running endpoint, posts a
 * Stopped transfer event for the TD it interrupts and leaves the endpoint Stopped; Reset
 * Endpoint is legal only on a Halted endpoint, leaves it Stopped and restarts the host's
 * sequence number at 0; Set TR Dequeue is legal only on a Stopped endpoint or one in Error,
 * leaves it Stopped and keeps the sequence number; a doorbell takes a Stopped endpoint to
 * Running; a Configure Endpoint wants A0 and none of A1, D0 and D1, and restarts the host's
 * sequence number of an endpoint it adds at 0; CLEAR_FEATURE(ENDPOINT_HALT) restarts the
 * device's at 0.  Stop plus Set TR Dequeue alone therefore keeps the host's sequence number
 * while CLEAR_FEATURE clears the device's: the next transfer would never complete.  A ring
 * emptied under a Running endpoint, a command on slot 0 and a write to the pointer of a
 * running Command Ring fail the test.
 *
 * Faults are injected in each step of the recovery (struct f_fault), and after each scenario
 * the disk is compared byte for byte with a model of it that only successful writes change.
 *
 * The bus addresses the cores are given are the host pointers themselves, so the fake reads
 * and writes rings, contexts and buffers directly.  Every check prints one line on failure;
 * the last line is "N checks, F failed".  Built against the HEAD cores with
 * -DDTV_MSD_HOST_LEGACY=1 (which compiles out the checks that name fields the HEAD cores do
 * not have), the same scenarios must fail: that is the proof the tests bite.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_xhci.c"
#include "dtv_usb_msd.c"

/* Local names for what the HEAD cores do not define, so this file builds against them too. */
#ifndef DTV_XHCI_TRB_STOP_EP
#define DTV_XHCI_TRB_STOP_EP 15u
#endif
#ifndef DTV_MSD_BUDGET_US /* the HEAD cores bound no request */
#define DTV_MSD_BUDGET_US 30000000u
#define DTV_MSD_XFER_MIN_US 1000000u
#endif
#ifndef DTV_MSD_RESET_US
#define DTV_MSD_RESET_US 9000000u /* the worst case of one disk recovery, in the fixed cores */
#endif
#ifndef DTV_MSD_OVERRUN_US
#define DTV_MSD_OVERRUN_US (5u * DTV_MSD_XFER_MIN_US) /* how far past its deadline a request may end */
#endif
#define F_CC_STOPPED 26u /* X/Table 6-90: Stopped */
#define F_EP_DISABLED 0u
#define F_EP_RUNNING 1u
#define F_EP_HALTED 2u
#define F_EP_STOPPED 3u
#define F_EP_ERROR 4u
#define F_PHASE_COMMAND 1u
#define F_PHASE_DATA 2u
#define F_PHASE_STATUS 3u
#define F_CC_STOPPED_LENGTH 27u /* X/Table 6-90: Stopped - Length Invalid */
#define F_CC_STOPPED_SHORT 28u	/* X/Table 6-90: Stopped - Short Packet */
#define F_CC_CMD_STOPPED 24u	/* X/Table 6-90: Command Ring Stopped */
#define F_CC_CMD_ABORTED 25u	/* X/Table 6-90: Command Aborted */
#define F_CRCR_CA (1u << 2)	/* X/§5.4.5: Command Abort */
#define F_CRCR_CRR (1u << 3)	/* X/§5.4.5: Command Ring Running */
#define F_STALL 0xffffffffu	/* the disk answers a STALL */
#define F_NO_ANSWER 0u		/* a fault: no completion at all */
#define F_DATA_STALL 1u		/* the data stage STALLs half way, the CSW says passed */
#define F_DATA_RESIDUE 2u	/* every byte is taken, half is kept, the residue says so */

#define F_OP_BASE 0x20u   /* CAPLENGTH: the operational registers */
#define F_RT_BASE 0x1000u /* RTSOFF: the runtime registers */
#define F_DB_BASE 0x2000u /* DBOFF: the doorbell array */
#define F_IR (F_RT_BASE + DTV_XHCI_IR0)
#define F_MAX_SLOTS 8u
#define F_MAX_PORTS 1u
#define F_REG_WORDS 0x1000u /* 16 KiB of register file */
#define F_MAX_CMDS 512u
#define F_MAX_REQS 512u
#define F_MAX_CONSUMED 1024u
#define F_LOG_SIZE (64u * 1024u)
#define F_RING_GUARD 64u /* a ring walk may not take more TRBs than this */
#define F_STORE_BLOCKS 256u
#define F_DATA_BYTES (64u * 1024u)

#define F_LO32(v) ((uint32_t)((v) & 0xffffffffu))
#define F_HI32(v) ((uint32_t)((v) >> 32))
#define F_TRB(bus) ((uint32_t *)(uintptr_t)(bus))

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                               \
	do {                                                                           \
		checks++;                                                              \
		if (!(condition)) {                                                    \
			failures++;                                                    \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);    \
		}                                                                      \
	} while (0)

static uint64_t fnv1a_update(uint64_t h, const uint8_t *p, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

#define F_FNV_OFFSET 1469598103934665603ULL

/* ---- The scripted BOT/SCSI disk --------------------------------------------------------- */

/*
 * One disk model, driven by byte streams: the host consumes OUT bytes (a CBW, then write
 * data) and produces IN bytes (read data, then the CSW).  The script can lose the answer of
 * one stage (the call returns 0 and the state does not move), answer a CHECK CONDITION, and
 * answer UNIT ATTENTION once after a BOT reset.
 */
struct botdisk {
	uint64_t blocks; /* 512-byte blocks */
	uint8_t *store;
	uint8_t cfg_buf[64]; /* its configuration descriptor */
	uint32_t cfg_len;

	/* BOT protocol state. */
	uint32_t stage; /* 0 idle (next OUT is a CBW), 1 data, 2 status (CSW) */
	uint32_t tag;
	uint32_t data_len;
	bool data_in;
	uint8_t cdb[16];
	uint64_t data_lba;
	uint32_t data_count;
	uint32_t data_done;
	uint32_t pending;   /* bytes left in the current stage */
	uint8_t csw_status; /* the status the CSW will carry */

	/* Sense. */
	uint8_t sense_key;
	uint8_t sense_asc;
	uint8_t sense_ascq;

	/* Script. */
	uint32_t lose_phase; /* F_PHASE_*: the stage whose answer is lost, 0 = none */
	uint32_t lose_left;  /* commands still losing it */
	bool lose_always;
	uint8_t lose_opcode;	  /* only for this command, 0 = any */
	uint32_t lose_mod;	  /* lose all but one in lose_mod */
	uint32_t lose_seq;
	uint32_t data_fault;	  /* F_DATA_*: what goes wrong in the data stage of a READ or WRITE */
	uint32_t data_fault_left; /* commands still going wrong */
	uint32_t csw_stall_left; /* CSW stages that answer a STALL instead of the CSW */
	uint32_t residue;	  /* added to the residue the CSW reports */
	uint32_t force_left;	  /* commands force_key still fails, 0 = every one */
	bool dead;		  /* answers nothing at all */
	uint32_t reset_fail_left; /* part A: BOT resets that fail */
	bool reset_owed;	  /* part A: the last reset failed */
	uint32_t early_xfers;	  /* part A: transfers asked for while a reset was owed */
	bool short_data_once; /* answer the next data IN with half the bytes */
	bool enodevice;       /* the ops-level front-end returns ENODEVICE */
	uint32_t enodevice_after; /* it does so after this many transfers, 0 = never */
	uint8_t force_key;    /* answer every non-sense command with this sense key */
	bool ua_after_reset;  /* answer the first command after a BOT reset with UA */
	bool ua_pending;

	/* Write observation: one record per completed write data stage. */
	uint64_t wr_hash;
	uint64_t wr_lba;
	uint32_t wr_count;
	uint32_t nwrites;
	uint64_t write_lba[8];
	uint32_t write_count[8];
	uint64_t write_hash[8];

	/* Ops-level observations (part A). */
	uint32_t bot_resets;
	uint32_t clear_halts;
	uint32_t xfers;
	char log[F_LOG_SIZE];
	uint64_t clock_us;
};

static uint32_t disk_phase(const struct botdisk *d)
{
	if (d->stage == 0u) {
		return F_PHASE_COMMAND;
	}
	return d->stage == 1u ? F_PHASE_DATA : F_PHASE_STATUS;
}

/* Whether this call's answer is lost by the script (and the state must not move). */
static bool disk_lose(struct botdisk *d)
{
	if (d->dead) {
		return true;
	}
	if (d->lose_phase == 0u || disk_phase(d) != d->lose_phase) {
		return false;
	}
	if (d->lose_opcode != 0u && d->cdb[0] != d->lose_opcode) {
		return false;
	}
	if (d->lose_mod != 0u) {
		return ++d->lose_seq % d->lose_mod != 0u;
	}
	if (d->lose_always) {
		return true;
	}
	if (d->lose_left == 0u) {
		return false;
	}
	d->lose_left--;
	return true;
}

static void disk_enter_status(struct botdisk *d)
{
	bool is_sense = d->cdb[0] == DTV_SCSI_REQUEST_SENSE;

	d->stage = 2u;
	d->pending = DTV_MSD_CSW_LEN;
	d->csw_status = DTV_MSD_CSW_PASSED;
	if (is_sense) {
		return; /* a sense command always passes, or there is no sense to read */
	}
	if (d->ua_pending) {
		d->csw_status = DTV_MSD_CSW_FAILED;
		d->sense_key = 0x06u; /* UNIT ATTENTION */
		d->sense_asc = 0x28u;
		d->sense_ascq = 0u;
		d->ua_pending = false;
	} else if (d->force_key != 0u) {
		d->csw_status = DTV_MSD_CSW_FAILED;
		d->sense_key = d->force_key;
		d->sense_asc = 0x11u;
		d->sense_ascq = 0u;
		if (d->force_left != 0u && --d->force_left == 0u) {
			d->force_key = 0u;
		}
	}
}

/* Whether the data stage of this READ or WRITE goes wrong the given way. */
static bool disk_data_fault(struct botdisk *d, uint32_t fault)
{
	bool rw = d->cdb[0] == DTV_SCSI_READ_10 || d->cdb[0] == DTV_SCSI_WRITE_10;

	if (!rw || d->data_fault != fault || d->data_fault_left == 0u) {
		return false;
	}
	d->data_fault_left--;
	return true;
}

/* The BOT reset class request (B/§3.1): the protocol state returns to idle. */
static void disk_bot_reset(struct botdisk *d)
{
	d->stage = 0u;
	d->pending = 0u;
	d->data_done = 0u;
	d->residue = 0u;
	if (d->ua_after_reset) {
		d->ua_pending = true; /* a device answers UNIT ATTENTION after a reset */
	}
}

static uint64_t disk_cdb_lba(const struct botdisk *d)
{
	if (d->cdb[0] == DTV_SCSI_READ_16 || d->cdb[0] == DTV_SCSI_WRITE_16) {
		return get_be64(d->cdb + 2);
	}
	return get_be32(d->cdb + 2);
}

static uint32_t disk_cdb_count(const struct botdisk *d)
{
	if (d->cdb[0] == DTV_SCSI_READ_16 || d->cdb[0] == DTV_SCSI_WRITE_16) {
		return get_be32(d->cdb + 10);
	}
	return ((uint32_t)d->cdb[7] << 8) | (uint32_t)d->cdb[8];
}

/* Consume OUT bytes from the host; returns the bytes taken (0 = no answer). */
static uint32_t disk_consume(struct botdisk *d, const uint8_t *buf, uint32_t len)
{
	uint32_t n;

	if (disk_lose(d)) {
		return 0u;
	}
	if (d->stage == 0u) {
		/* The CBW (B/§5.1). */
		if (len != DTV_MSD_CBW_LEN || get_le32(buf) != DTV_MSD_CBW_SIG) {
			return 0u;
		}
		d->tag = get_le32(buf + 4);
		d->data_len = get_le32(buf + 8);
		d->data_in = (buf[12] & DTV_MSD_CBW_FLAG_IN) != 0u;
		memset(d->cdb, 0, sizeof(d->cdb));
		memcpy(d->cdb, buf + 15, buf[14] <= 16u ? buf[14] : 16u);
		d->data_done = 0u;
		d->residue = 0u;
		d->data_lba = disk_cdb_lba(d);
		d->data_count = disk_cdb_count(d);
		if (d->data_len == 0u) {
			disk_enter_status(d);
		} else {
			d->stage = 1u;
			d->pending = d->data_len;
			if (!d->data_in) {
				d->wr_hash = F_FNV_OFFSET;
				d->wr_lba = d->data_lba;
				d->wr_count = d->data_count;
			}
		}
		return DTV_MSD_CBW_LEN;
	}
	if (d->stage == 1u && !d->data_in) {
		/* Write data. */
		n = len < d->pending ? len : d->pending;
		if (disk_data_fault(d, F_DATA_STALL)) {
			memcpy(d->store + d->wr_lba * 512u + d->data_done, buf, n / 2u);
			d->data_done += n / 2u;
			disk_enter_status(d);
			return F_STALL;
		}
		if (disk_data_fault(d, F_DATA_RESIDUE)) {
			memcpy(d->store + d->wr_lba * 512u + d->data_done, buf, n / 2u);
			d->residue = n - n / 2u;
		} else if (d->wr_lba * 512u + d->data_done + n <= d->blocks * 512u) {
			memcpy(d->store + d->wr_lba * 512u + d->data_done, buf, n);
		}
		d->wr_hash = fnv1a_update(d->wr_hash, buf, n);
		d->data_done += n;
		d->pending -= n;
		if (d->pending == 0u) {
			if (d->nwrites < 8u) {
				d->write_lba[d->nwrites] = d->wr_lba;
				d->write_count[d->nwrites] = d->wr_count;
				d->write_hash[d->nwrites] = d->wr_hash;
			}
			d->nwrites++;
			disk_enter_status(d);
		}
		return n;
	}
	return 0u; /* protocol confusion: no answer */
}

/* Fill IN bytes of the data stage from the CDB; returns the bytes produced. */
static uint32_t disk_fill_data(struct botdisk *d, uint8_t *buf, uint32_t n)
{
	uint8_t tmp[36];

	memset(tmp, 0, sizeof(tmp));
	switch (d->cdb[0]) {
	case DTV_SCSI_READ_10:
	case DTV_SCSI_READ_16:
		if (d->data_lba * 512u + d->data_done + n <= d->blocks * 512u) {
			memcpy(buf, d->store + d->data_lba * 512u + d->data_done, n);
		} else {
			memset(buf, 0, n);
		}
		return n;
	case DTV_SCSI_INQUIRY:
		tmp[4] = 31u;
		memcpy(tmp + 8, "DTv     ", 8u);
		memcpy(tmp + 16, "FakeDisk        ", 16u);
		memcpy(tmp + 32, "1.0 ", 4u);
		break;
	case DTV_SCSI_REQUEST_SENSE:
		tmp[0] = 0x70u;
		tmp[2] = d->sense_key & 0x0fu;
		tmp[7] = 10u;
		tmp[12] = d->sense_asc;
		tmp[13] = d->sense_ascq;
		break;
	case DTV_SCSI_READ_CAPACITY_10:
		put_be32(tmp + 0, (uint32_t)(d->blocks - 1u));
		put_be32(tmp + 4, 512u);
		break;
	default:
		break;
	}
	if (d->data_done >= sizeof(tmp)) {
		memset(buf, 0, n);
		return n;
	}
	{
		uint32_t avail = (uint32_t)sizeof(tmp) - d->data_done;
		uint32_t m = n < avail ? n : avail;

		memcpy(buf, tmp + d->data_done, m);
		if (m < n) {
			memset(buf + m, 0, n - m);
		}
	}
	return n;
}

/* Produce IN bytes for the host; returns the bytes sent (0 = no answer). */
static uint32_t disk_produce(struct botdisk *d, uint8_t *buf, uint32_t len)
{
	uint32_t n;
	bool shorty = false;

	if (d->stage == 0u) {
		return 0u; /* waiting for a CBW: nothing to send */
	}
	if (disk_lose(d)) {
		return 0u;
	}
	if (d->stage == 1u && disk_data_fault(d, F_DATA_STALL)) {
		disk_enter_status(d);
		return F_STALL;
	}
	if (d->stage == 1u) {
		shorty = d->short_data_once;
		if (shorty) {
			d->short_data_once = false;
		}
		n = len < d->pending ? len : d->pending;
		if (shorty) {
			n = d->pending / 2u;
			if (n == 0u) {
				n = 1u;
			}
			if (n > len) {
				n = len;
			}
		}
		disk_fill_data(d, buf, n);
		d->data_done += n;
		d->pending -= n;
		if (shorty || d->pending == 0u) {
			disk_enter_status(d);
		}
		return n;
	}
	/* The CSW (B/§5.2). */
	if (d->csw_stall_left != 0u) {
		d->csw_stall_left--; /* the status stage STALLs; the state stays, the host may retry */
		return F_STALL;
	}
	n = len < d->pending ? len : d->pending;
	{
		uint8_t csw[DTV_MSD_CSW_LEN];
		uint32_t done = DTV_MSD_CSW_LEN - d->pending;
		uint32_t left = DTV_MSD_CSW_LEN - done;
		uint32_t m = n < left ? n : left;

		memset(csw, 0, sizeof(csw));
		put_le32(csw + 0, DTV_MSD_CSW_SIG);
		put_le32(csw + 4, d->tag);
		put_le32(csw + 8, d->data_len - d->data_done + d->residue);
		csw[12] = d->csw_status;
		memcpy(buf, csw + done, m);
		d->pending -= m;
		if (d->pending == 0u) {
			d->stage = 0u;
		}
		return m;
	}
}

static void disk_init(struct botdisk *d, uint8_t *store, uint64_t blocks)
{
	uint64_t i;
	uint8_t *c = d->cfg_buf;
	uint32_t n = 0;

	memset(d, 0, sizeof(*d));
	d->blocks = blocks;
	d->store = store;
	for (i = 0; i < blocks * 512u; i++) {
		store[i] = (uint8_t)(i * 37u + 11u);
	}
	/* A SuperSpeed BOT interface: bulk OUT 0x02 and bulk IN 0x81, mps 512. */
	c[n + 0] = 9u;
	c[n + 1] = DTV_USB_DT_CONFIG;
	c[n + 2] = 44u;
	c[n + 3] = 0u;
	c[n + 4] = 1u;
	c[n + 5] = 1u;
	c[n + 6] = 0u;
	c[n + 7] = 0x80u;
	c[n + 8] = 50u;
	n += 9u;
	c[n + 0] = 9u;
	c[n + 1] = DTV_USB_DT_INTERFACE;
	c[n + 2] = 0u;
	c[n + 3] = 0u;
	c[n + 4] = 2u;
	c[n + 5] = DTV_USB_CLASS_MSD;
	c[n + 6] = DTV_USB_SUBCLASS_SCSI;
	c[n + 7] = DTV_USB_PROTO_BOT;
	c[n + 8] = 0u;
	n += 9u;
	c[n + 0] = 7u;
	c[n + 1] = DTV_USB_DT_ENDPOINT;
	c[n + 2] = 0x02u;
	c[n + 3] = 2u; /* bulk */
	c[n + 4] = 0x00u;
	c[n + 5] = 0x02u; /* 512 */
	c[n + 6] = 0u;
	n += 7u;
	c[n + 0] = 6u;
	c[n + 1] = DTV_USB_DT_SS_EP_COMP;
	c[n + 2] = 0u;
	c[n + 3] = 0u;
	c[n + 4] = 0u;
	c[n + 5] = 0u;
	n += 6u;
	c[n + 0] = 7u;
	c[n + 1] = DTV_USB_DT_ENDPOINT;
	c[n + 2] = 0x81u;
	c[n + 3] = 2u;
	c[n + 4] = 0x00u;
	c[n + 5] = 0x02u;
	c[n + 6] = 0u;
	n += 7u;
	c[n + 0] = 6u;
	c[n + 1] = DTV_USB_DT_SS_EP_COMP;
	c[n + 2] = 0u;
	c[n + 3] = 0u;
	c[n + 4] = 0u;
	c[n + 5] = 0u;
	n += 6u;
	d->cfg_len = n;
}

/* ---- Part A: the BOT layer over the disk, through dtv_usb_msd_ops ------------------------ */

static void botf_log_append(struct botdisk *d, const char *fmt, va_list ap)
{
	char buf[512];
	size_t used = strlen(d->log);
	size_t n;

	vsnprintf(buf, sizeof(buf), fmt, ap);
	n = strlen(buf);
	if (used + n + 1u < sizeof(d->log)) {
		memcpy(d->log + used, buf, n + 1u);
	}
}

static int botf_xfer(void *ctx, bool is_in, uint64_t bus_addr, uint32_t len, uint32_t *actual,
		     uint32_t timeout_us)
{
	struct botdisk *d = ctx;
	uint8_t *buf = (uint8_t *)(uintptr_t)bus_addr;
	uint32_t n;

	d->xfers++;
	if (d->reset_owed) {
		d->early_xfers++;
	}
	if (d->enodevice || (d->enodevice_after != 0u && d->xfers > d->enodevice_after)) {
		return DTV_MSD_ENODEVICE;
	}
	n = is_in ? disk_produce(d, buf, len) : disk_consume(d, buf, len);
	if (n == 0u) {
		d->clock_us += timeout_us;
		return DTV_MSD_ETIMEDOUT; /* the answer was lost */
	}
	if (n == F_STALL) {
		return DTV_MSD_ESTALL;
	}
	*actual = n;
	return DTV_MSD_OK;
}

static int botf_clear_halt(void *ctx, bool is_in)
{
	struct botdisk *d = ctx;

	(void)is_in;
	d->clear_halts++;
	return DTV_MSD_OK;
}

static int botf_bot_reset(void *ctx)
{
	struct botdisk *d = ctx;

	d->bot_resets++;
	if (d->reset_fail_left != 0u) {
		d->reset_fail_left--;
		d->reset_owed = true;
		d->clock_us += 1000000u;
		return DTV_MSD_ETIMEDOUT;
	}
	d->reset_owed = false;
	disk_bot_reset(d);
	return DTV_MSD_OK;
}

static int botf_get_max_lun(void *ctx, uint8_t *max_lun)
{
	(void)ctx;
	*max_lun = 0u;
	return DTV_MSD_OK;
}

static void botf_to_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len; /* host memory is coherent */
}

static void botf_from_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void botf_delay_us(void *ctx, uint32_t us)
{
	struct botdisk *d = ctx;

	d->clock_us += us;
}

static void botf_log(void *ctx, const char *fmt, ...)
{
	struct botdisk *d = ctx;
	va_list ap;

	va_start(ap, fmt);
	botf_log_append(d, fmt, ap);
	va_end(ap);
}

#ifndef DTV_MSD_HOST_LEGACY
static uint64_t botf_now_us(void *ctx)
{
	struct botdisk *d = ctx;

	return d->clock_us;
}
#endif

static const struct dtv_usb_msd_ops botf_ops = {
	botf_xfer,      botf_clear_halt, botf_bot_reset, botf_get_max_lun,
	botf_to_device, botf_from_device, botf_delay_us, botf_log,
#ifndef DTV_MSD_HOST_LEGACY
	botf_now_us,
#endif
};

struct apart {
	struct botdisk d;
	struct dtv_usb_msd m;
	uint8_t *store;
	uint8_t *model; /* what the disk must hold */
	uint8_t cbw[64];
	uint8_t *data;
	uint8_t *dst;
	uint8_t *src;
};

/* One read or write, checked against the model: a read reported good returns the disk's bytes,
 * a write reported good is on the disk.  After a write that failed its blocks may hold
 * anything: the model takes what the disk has. */
static int model_rw(struct dtv_usb_msd *m, uint8_t *store, uint8_t *model, bool is_write,
		    uint32_t lba, uint32_t count, uint8_t *buf)
{
	size_t at = (size_t)lba * 512u;
	size_t len = (size_t)count * 512u;
	int rc;

	if (is_write) {
		rc = dtv_usb_msd_write512(m, lba, count, buf);
		memcpy(model + at, rc == DTV_MSD_OK ? buf : store + at, len);
		CHECK(memcmp(store, model, F_STORE_BLOCKS * 512u) == 0);
	} else {
		memset(buf, 0xa5, len);
		rc = dtv_usb_msd_read512(m, lba, count, buf);
		if (rc == DTV_MSD_OK) {
			CHECK(memcmp(buf, model + at, len) == 0);
		}
	}
	return rc;
}

static void apart_init(struct apart *a)
{
	uint32_t i;

	memset(a, 0, sizeof(*a));
	a->store = malloc(F_STORE_BLOCKS * 512u);
	a->model = malloc(F_STORE_BLOCKS * 512u);
	a->data = malloc(F_DATA_BYTES);
	a->dst = malloc(F_STORE_BLOCKS * 512u);
	a->src = malloc(F_STORE_BLOCKS * 512u);
	if (a->store == NULL || a->model == NULL || a->data == NULL || a->dst == NULL || a->src == NULL) {
		printf("FAIL apart_init: out of memory\n");
		failures++;
		return;
	}
	disk_init(&a->d, a->store, F_STORE_BLOCKS);
	memcpy(a->model, a->store, F_STORE_BLOCKS * 512u);
	for (i = 0; i < F_STORE_BLOCKS * 512u; i++) {
		a->src[i] = (uint8_t)(i * 13u + 7u);
	}
	CHECK(dtv_usb_msd_init(&a->m, &botf_ops, &a->d, a->cbw, (uint64_t)(uintptr_t)a->cbw,
			       a->data, (uint64_t)(uintptr_t)a->data, F_DATA_BYTES) ==
	      DTV_MSD_OK);
	/* the counters count what the scenario does, not the attach */
	a->d.xfers = 0u;
	a->d.bot_resets = 0u;
	a->d.clear_halts = 0u;
}

static void apart_done(struct apart *a)
{
	CHECK(memcmp(a->store, a->model, F_STORE_BLOCKS * 512u) == 0);
	CHECK(a->d.early_xfers == 0u);
	free(a->model);
	free(a->store);
	free(a->data);
	free(a->dst);
	free(a->src);
}

static const char *phase_name(uint32_t phase)
{
	if (phase == F_PHASE_COMMAND) {
		return "command";
	}
	if (phase == F_PHASE_DATA) {
		return "data";
	}
	return "status";
}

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

enum a_op {
	A_READ,
	A_WRITE,
	A_FLUSH,
};

/* A lost answer in one stage, for a read, a write or a flush: success on try 2. */
static void scenario_a_lost(enum a_op op, uint32_t phase)
{
	static struct apart a;
	char expect[160];
	int rc = DTV_MSD_EIO;

	apart_init(&a);
	a.d.lose_phase = phase;
	a.d.lose_left = 1u;
	if (op == A_READ) {
		rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
		CHECK(rc == DTV_MSD_OK);
		CHECK(memcmp(a.dst, a.store + 4u * 512u, 2u * 512u) == 0);
	} else if (op == A_WRITE) {
		rc = model_rw(&a.m, a.store, a.model, true, 8u, 2u, a.src);
		CHECK(rc == DTV_MSD_OK);
		CHECK(memcmp(a.store + 8u * 512u, a.src, 2u * 512u) == 0);
	} else {
		rc = dtv_usb_msd_flush(&a.m);
		CHECK(rc == DTV_MSD_OK);
	}
	snprintf(expect, sizeof(expect), "no answer in the %s stage (rc -60), reset, try 2 of 4",
		 phase_name(phase));
	CHECK(strstr(a.d.log, expect) != NULL);
	CHECK(strstr(a.d.log, "ok on try 2") != NULL);
	CHECK(log_count(a.d.log, "reset, try") == 1u); /* exactly one retry */
	CHECK(a.d.bot_resets == 1u);
	if (op == A_WRITE && phase == F_PHASE_STATUS) {
		/* the data stage ran twice: the same bytes, at the same LBA */
		CHECK(a.d.nwrites == 2u);
		CHECK(a.d.write_lba[0] == 8u && a.d.write_lba[1] == 8u);
		CHECK(a.d.write_hash[0] == a.d.write_hash[1]);
		CHECK(a.d.write_hash[0] == fnv1a_update(F_FNV_OFFSET, a.src, 2u * 512u));
	} else if (op == A_WRITE) {
		CHECK(a.d.nwrites == 1u);
	}
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retries == 1u);
	CHECK(a.m.gave_up == 0u);
#endif
	apart_done(&a);
}

/* A device that never answers: an error after 4 tries, bounded. */
static void scenario_a_never(void)
{
	static struct apart a;
	int rc;

	apart_init(&a);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_always = true;
	rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
	CHECK(rc == DTV_MSD_ETIMEDOUT);
	CHECK(a.d.xfers == 12u); /* 4 tries x (CBW + data + CSW), nothing more */
	CHECK(a.d.bot_resets == 4u);
	CHECK(log_count(a.d.log, "reset, try") == 3u);
	CHECK(strstr(a.d.log, "gave up after 4 tries") != NULL);
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retries == 3u);
	CHECK(a.m.gave_up == 1u);
#endif
	apart_done(&a);
}

/* ENODEVICE: returned at once, no reset, no retry. */
static void scenario_a_enodevice(void)
{
	static struct apart a;
	int rc;

	apart_init(&a);
	a.d.enodevice = true;
	rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
	CHECK(rc == DTV_MSD_ENODEVICE);
	CHECK(a.d.xfers == 1u);
	CHECK(a.d.bot_resets == 0u);
	CHECK(log_count(a.d.log, "reset, try") == 0u);
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retries == 0u);
#endif
	apart_done(&a);
}

/* A CHECK CONDITION that is not UNIT ATTENTION: not retried. */
static void scenario_a_check_condition(void)
{
	static struct apart a;
	int rc;

	apart_init(&a);
	a.d.force_key = 0x04u;
	rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
	CHECK(rc == DTV_MSD_EIO);
	CHECK(strstr(a.d.log, "failed: sense 0x4") != NULL);
	CHECK(log_count(a.d.log, "reset, try") == 0u);
	CHECK(a.d.bot_resets == 0u);
	CHECK(a.d.xfers == 6u); /* the command and the REQUEST SENSE, once each */
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retries == 0u);
#endif
	apart_done(&a);
}

/* UNIT ATTENTION after the reset: retried, and the read then succeeds. */
static void scenario_a_unit_attention(void)
{
	static struct apart a;
	int rc;

	apart_init(&a);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_left = 1u;
	a.d.ua_after_reset = true;
	rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(a.dst, a.store + 4u * 512u, 2u * 512u) == 0);
	CHECK(strstr(a.d.log, "unit attention, try 3 of 4") != NULL);
	CHECK(strstr(a.d.log, "ok on try 3") != NULL);
	CHECK(a.d.bot_resets == 1u);
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retries == 2u);
#endif
	apart_done(&a);
}

/*
 * A write retried after a transport failure and a UNIT ATTENTION: every attempt sends the
 * same bytes at the same LBA, and the REQUEST SENSE in between (which uses data_va) does not
 * destroy them.
 */
static void scenario_a_write_same_bytes(void)
{
	static struct apart a;
	uint64_t want;
	int rc;
	uint32_t i;

	apart_init(&a);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_left = 1u;
	a.d.ua_after_reset = true;
	rc = model_rw(&a.m, a.store, a.model, true, 8u, 2u, a.src);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(a.store + 8u * 512u, a.src, 2u * 512u) == 0);
	want = fnv1a_update(F_FNV_OFFSET, a.src, 2u * 512u);
	CHECK(a.d.nwrites == 3u); /* try 1, try 2 (UA), try 3 */
	for (i = 0; i < a.d.nwrites && i < 8u; i++) {
		CHECK(a.d.write_lba[i] == 8u);
		CHECK(a.d.write_count[i] == 2u);
		CHECK(a.d.write_hash[i] == want);
	}
	CHECK(strstr(a.d.log, "unit attention, try 3 of 4") != NULL);
	CHECK(strstr(a.d.log, "ok on try 3") != NULL);
	apart_done(&a);
}

/* A short read: a transport failure of the data stage, reset and retried. */
static void scenario_a_short_read(void)
{
	static struct apart a;
	int rc;

	apart_init(&a);
	a.d.short_data_once = true;
	rc = model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(a.dst, a.store + 4u * 512u, 2u * 512u) == 0);
	CHECK(strstr(a.d.log, "no answer in the data stage (rc -5), reset, try 2 of 4") !=
	      NULL);
	CHECK(strstr(a.d.log, "ok on try 2") != NULL);
	CHECK(a.d.bot_resets == 1u);
	apart_done(&a);
}

/* The retry-family log is bounded: the first 32 lines of a boot, then powers of two. */
static void scenario_a_log_bound(void)
{
	static struct apart a;
	uint32_t i;
	uint32_t lines;

	apart_init(&a);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_always = true;
	for (i = 0; i < 20u; i++) {
		CHECK(model_rw(&a.m, a.store, a.model, false, 4u, 2u, a.dst) == DTV_MSD_ETIMEDOUT);
	}
	/* 20 commands x 4 candidate lines = 80; emitted: 1..32, then 64 */
	lines = log_count(a.d.log, "dtv msd: read LBA 4+2:");
	CHECK(lines == 33u);
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(a.m.retry_logs == 80u);
	CHECK(a.m.gave_up == 20u);
#endif
	apart_done(&a);
}

/* A write whose data stage STALLs, or leaves a residue, with a CSW that says passed. */
static void scenario_a_partial_write(uint32_t fault)
{
	static struct apart a;

	apart_init(&a);
	a.d.data_fault = fault;
	a.d.data_fault_left = 1u;
	CHECK(model_rw(&a.m, a.store, a.model, true, 8u, 4u, a.src) == DTV_MSD_OK);
	CHECK(strstr(a.d.log, "write LBA 8+4: no answer in the data stage (rc -5), reset, try 2") !=
	      NULL);
	CHECK(a.d.bot_resets == 1u);
	/* a device that never takes them all: an error, never a success */
	a.d.data_fault_left = 100u;
	CHECK(model_rw(&a.m, a.store, a.model, true, 16u, 4u, a.src) == DTV_MSD_EIO);
	CHECK(a.d.bot_resets == 5u);
	a.d.data_fault_left = 0u;
	CHECK(model_rw(&a.m, a.store, a.model, true, 16u, 4u, a.src) == DTV_MSD_OK);
	/* and a read that STALLs */
	a.d.data_fault = F_DATA_STALL;
	a.d.data_fault_left = 1u;
	CHECK(model_rw(&a.m, a.store, a.model, false, 8u, 4u, a.dst) == DTV_MSD_OK);
	apart_done(&a);
}

/* A reset that fails is owed: no command before one succeeds, not even the next request's. */
static void scenario_a_reset_owed(void)
{
	static struct apart a;

	apart_init(&a);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_left = 1u;
	a.d.reset_fail_left = 2u;
	CHECK(model_rw(&a.m, a.store, a.model, true, 8u, 2u, a.src) == DTV_MSD_OK);
	CHECK(strstr(a.d.log, "no answer in the reset stage (rc -60), reset, try 3 of 4") != NULL);
	CHECK(strstr(a.d.log, "ok on try 3") != NULL);
	CHECK(a.d.bot_resets == 3u);
	a.d.lose_left = 1u;
	a.d.reset_fail_left = 5u;
	a.d.bot_resets = 0u;
	a.d.xfers = 0u;
	CHECK(model_rw(&a.m, a.store, a.model, true, 8u, 2u, a.src) == DTV_MSD_ETIMEDOUT);
	CHECK(a.d.xfers == 3u); /* the first try only */
	CHECK(a.d.bot_resets == 4u);
	CHECK(model_rw(&a.m, a.store, a.model, false, 8u, 2u, a.dst) == DTV_MSD_OK);
	CHECK(a.d.bot_resets == 6u); /* one more that fails, then the one that does not */
	apart_done(&a);
}

/* The REQUEST SENSE itself gets no answer, or the disk leaves during it. */
static void scenario_a_sense_lost(void)
{
	static struct apart a;
	uint32_t phase;

	for (phase = F_PHASE_DATA; phase <= F_PHASE_STATUS; phase++) {
		apart_init(&a);
		a.d.force_key = 0x04u; /* lost with the sense: the command is tried again */
		a.d.force_left = 1u;
		a.d.lose_phase = phase;
		a.d.lose_opcode = DTV_SCSI_REQUEST_SENSE;
		a.d.lose_left = 1u;
		CHECK(model_rw(&a.m, a.store, a.model, true, 8u, 2u, a.src) == DTV_MSD_OK);
		CHECK(strstr(a.d.log, "ok on try 2") != NULL);
		CHECK(strstr(a.d.log, "failed: sense") == NULL);
		CHECK(a.d.bot_resets == 1u);
		apart_done(&a);
	}
	apart_init(&a);
	a.d.force_key = 0x04u;
	a.d.enodevice_after = 3u;
	CHECK(model_rw(&a.m, a.store, a.model, false, 8u, 2u, a.dst) == DTV_MSD_ENODEVICE);
	CHECK(a.d.bot_resets == 0u);
	apart_done(&a);
}

/* One request of many chunks, two answers in three lost: 30 s in all, one line. */
static void scenario_a_budget(bool is_write)
{
	static struct apart a;
	uint64_t start;

	apart_init(&a);
	CHECK(dtv_usb_msd_init(&a.m, &botf_ops, &a.d, a.cbw, (uint64_t)(uintptr_t)a.cbw, a.data,
			       (uint64_t)(uintptr_t)a.data, 4096u) == DTV_MSD_OK);
	a.d.lose_phase = F_PHASE_STATUS;
	a.d.lose_mod = 3u;
	a.d.lose_left = 1u;
	start = a.d.clock_us;
	CHECK(model_rw(&a.m, a.store, a.model, is_write, 0u, 64u, is_write ? a.src : a.dst) ==
	      DTV_MSD_ETIMEDOUT);
	CHECK(a.d.clock_us - start >= 25000000u && a.d.clock_us - start <= 35000000u);
	CHECK(log_count(a.d.log, "30 s spent on this request") == 1u);
	/* the next request has its own time */
	CHECK(model_rw(&a.m, a.store, a.model, is_write, 0u, 8u, is_write ? a.src : a.dst) ==
	      DTV_MSD_OK);
	apart_done(&a);
}

/* ---- Part B/C: the fake xHCI controller -------------------------------------------------- */

struct f_ep {
	bool valid;
	uint32_t type;
	uint64_t deq;   /* bus address of the next TRB to consume */
	uint32_t cycle; /* the consumer cycle state */
	uint32_t state; /* F_EP_* */
	uint32_t host_seq;
	uint32_t dev_seq;
	uint32_t mps;
	bool dev_halted;   /* the device's side of the endpoint: STALLs until CLEAR_FEATURE */
	uint64_t held;	   /* the TRB of a TD without an answer, while the endpoint runs */
	uint32_t held_ctl; /* its control word: the ring may not change under it */
};

struct f_slot {
	bool enabled;
	bool addressed;
	uint32_t port;
	uint32_t speed;
	struct botdisk *dev;
	struct f_ep ep[32];
	uint32_t *out_ctx; /* the output device context, from the DCBAA */
	uint32_t entries;
};

struct f_cmd_rec {
	uint32_t type;
	uint32_t slot;
	uint32_t dci;
	uint32_t drop;
	uint32_t add;
	uint32_t entries;
	uint32_t cc;
};

struct f_req_rec {
	uint8_t type;
	uint8_t req;
	uint16_t value;
	uint16_t index;
};

/* One step of the recovery that goes wrong, `left` times. */
struct f_fault {
	uint32_t left;
	uint32_t cc; /* the completion code answered, F_NO_ANSWER = none */
	uint32_t hits;
	bool gone; /* the disk is unplugged at this step */
};

enum f_req {
	F_REQ_RESET,
	F_REQ_CLEAR_IN,
	F_REQ_CLEAR_OUT,
	F_REQ_COUNT,
};

enum f_cmd {
	F_CMD_STOP_IN,
	F_CMD_STOP_OUT,
	F_CMD_STOP_EP0,
	F_CMD_RESET_EP,
	F_CMD_SET_DEQ,
	F_CMD_CONFIGURE,
	F_CMD_COUNT,
};

struct fake {
	uint32_t regs[F_REG_WORDS];
	struct f_slot slots[F_MAX_SLOTS + 1u];
	struct botdisk *port_dev; /* the disk on the one root port */
	uint32_t ctxw;            /* words per context: 8 (32-byte) or 16 (64-byte) */
	uint64_t dcbaa;
	/* the command ring, from CRCR */
	uint64_t cmd_deq;
	uint32_t cmd_cycle;
	uint32_t crcr_lo;
	/* the event ring, from ERSTBA */
	uint64_t event_base;
	uint32_t event_size;
	uint32_t ev_enq;
	uint32_t ev_cycle;
	uint32_t erstba_lo;
	uint64_t clock_us;
	uint32_t strict_count;
	uint32_t babbles;
	struct f_cmd_rec cmds[F_MAX_CMDS];
	uint32_t ncmds;
	struct f_req_rec reqs[F_MAX_REQS];
	uint32_t nreqs;
	/* every TRB the pump completed, to prove a stale TD never ran */
	uint64_t consumed_addr[F_MAX_CONSUMED];
	uint32_t consumed_dci[F_MAX_CONSUMED];
	uint32_t nconsumed;
	uint64_t last_lost_trb; /* the TD the device refused */
	uint32_t last_lost_dci;
	/* scripts */
	struct f_fault req_fault[F_REQ_COUNT];
	struct f_fault cmd_fault[F_CMD_COUNT];
	uint32_t stop_code;	 /* the code of the event a Stop Endpoint posts, 0 = Stopped */
	bool late_dma_once;	 /* the TD a Stop interrupts lands in memory just before */
	uint32_t foreign_error;	 /* an error for another TRB at the next bulk doorbell */
	bool foreign_null;	 /* it names no TRB at all */
	uint32_t stall_next_dci; /* halt the next TD of this dci with a STALL */
	uint32_t late_stopped_cc; /* post a Stopped event with it at the next bulk doorbell */
	uint32_t rec_step_us; /* the clock each command and each EP0 request takes, 0 = none */
	uint32_t late_ctl_stopped_cc; /* post a Stopped event on EP0 at the next EP0 doorbell */
	uint32_t late_ctl_error; /* post an error on EP0 naming a foreign TRB, or none */
	bool late_ctl_null; /* the late EP0 error names no TRB at all */
	uint32_t stall_in_at; /* STALL the TD of the Nth bulk IN doorbell, 0 = never */
	uint32_t stall_out_at; /* the same for bulk OUT */
	uint32_t in_doorbells;
	uint32_t out_doorbells;
	/* the Command Ring (X/§4.6.1.2, X/§5.4.5) */
	bool crr;
	bool cmd_stuck;		 /* the command at cmd_deq never completes */
	bool abort_completes;	 /* a command being aborted completes after all */
	bool abort_quiet;	 /* the ring stops without its event */
	uint32_t abort_deaf;	 /* aborts that change nothing */
	uint32_t aborts;
	/* the root port */
	bool unplugged;
	uint32_t port_change;
	bool late_after_loss;    /* post a late event for a lost TD at the next command */
	bool late_pending;
	uint64_t late_trb;
	uint32_t late_dci;
	uint32_t late_slot;
	bool stop_cc19_once; /* the next Stop Endpoint answers Context State Error */
	char log[F_LOG_SIZE];
};

static void fake_log_append(struct fake *f, const char *fmt, va_list ap)
{
	char buf[512];
	size_t used = strlen(f->log);
	size_t n;

	vsnprintf(buf, sizeof(buf), fmt, ap);
	n = strlen(buf);
	if (used + n + 1u < sizeof(f->log)) {
		memcpy(f->log + used, buf, n + 1u);
	}
}

/* What a real controller refuses: the test fails. */
static void fake_strict(struct fake *f, const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	checks++;
	failures++;
	f->strict_count++;
	printf("FAIL strict: %s\n", buf);
}

static void fake_post_event(struct fake *f, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
	uint64_t erdp;
	uint32_t deq;
	uint32_t next;
	uint32_t *t;

	if (f->event_base == 0u) {
		fake_strict(f, "an event before the event ring was programmed");
		return;
	}
	next = f->ev_enq + 1u;
	if (next == f->event_size) {
		next = 0u;
	}
	/* The space left is what the core acknowledged with ERDP (X/§5.5.2.3.3). */
	erdp = ((uint64_t)f->regs[(F_IR + DTV_XHCI_ERDP_HI) / 4u] << 32) |
	       (f->regs[(F_IR + DTV_XHCI_ERDP_LO) / 4u] & ~0xfu);
	if (erdp < f->event_base) {
		fake_strict(f, "ERDP below the event ring");
		return;
	}
	deq = (uint32_t)((erdp - f->event_base) / 16u) % f->event_size;
	if (next == deq) {
		fake_strict(f, "the event ring overflows");
		return;
	}
	t = F_TRB(f->event_base + 16u * f->ev_enq);
	t[0] = w0;
	t[1] = w1;
	t[2] = w2;
	t[3] = w3 | f->ev_cycle;
	f->ev_enq = next;
	if (next == 0u) {
		f->ev_cycle ^= 1u;
	}
}

static void fake_post_cmd(struct fake *f, uint64_t trb, uint32_t cc, uint32_t slot)
{
	fake_post_event(f, F_LO32(trb), F_HI32(trb), cc << 24,
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_COMMAND_EVT) | (slot << 24));
}

static void fake_post_xfer(struct fake *f, uint64_t trb, uint32_t cc, uint32_t residual,
			   uint32_t slot, uint32_t dci)
{
	fake_post_event(f, F_LO32(trb), F_HI32(trb), (cc << 24) | (residual & 0xffffffu),
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_TRANSFER_EVT) | (dci << 16) |
				(slot << 24));
}

/* Write an endpoint state into the output device context (X/§6.2.3.1: word 0 bits 5:3). */
static void fake_set_state(struct fake *f, struct f_slot *s, uint32_t dci, uint32_t state)
{
	uint32_t *e;

	s->ep[dci].state = state;
	if (s->out_ctx == NULL) {
		return;
	}
	e = s->out_ctx + f->ctxw * dci;
	e[0] = (e[0] & ~7u) | state; /* X/§6.2.3: bits 2:0 */
}

static void fake_rec_cmd(struct fake *f, uint32_t type, uint32_t slot, uint32_t dci,
			 uint32_t drop, uint32_t add, uint32_t entries, uint32_t cc)
{
	struct f_cmd_rec *r;

	if (f->ncmds < F_MAX_CMDS) {
		r = &f->cmds[f->ncmds++];
		r->type = type;
		r->slot = slot;
		r->dci = dci;
		r->drop = drop;
		r->add = add;
		r->entries = entries;
		r->cc = cc;
	}
}

static void fake_rec_req(struct fake *f, const uint8_t su[8])
{
	struct f_req_rec *r;

	if (f->nreqs < F_MAX_REQS) {
		r = &f->reqs[f->nreqs++];
		r->type = su[0];
		r->req = su[1];
		r->value = (uint16_t)(su[2] | ((uint16_t)su[3] << 8));
		r->index = (uint16_t)(su[4] | ((uint16_t)su[5] << 8));
	}
}

static void fake_rec_consumed(struct fake *f, uint64_t addr, uint32_t dci)
{
	if (f->nconsumed < F_MAX_CONSUMED) {
		f->consumed_addr[f->nconsumed] = addr;
		f->consumed_dci[f->nconsumed] = dci;
		f->nconsumed++;
	}
}

static uint32_t fake_count_cmd(struct fake *f, uint32_t type, uint32_t dci)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->ncmds; i++) {
		if (f->cmds[i].type == type && (dci == 0u || f->cmds[i].dci == dci)) {
			n++;
		}
	}
	return n;
}

static uint32_t fake_count_req(struct fake *f, uint8_t type, uint8_t req, uint16_t index)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->nreqs; i++) {
		if (f->reqs[i].type == type && f->reqs[i].req == req &&
		    (index == 0xffffu || f->reqs[i].index == index)) {
			n++;
		}
	}
	return n;
}

static uint32_t fake_count_consumed(struct fake *f, uint64_t addr)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->nconsumed; i++) {
		if (f->consumed_addr[i] == addr) {
			n++;
		}
	}
	return n;
}

/* The disk is pulled out: its port says so, and nothing is answered any more. */
static void fake_unplug(struct fake *f)
{
	f->unplugged = true;
	f->port_dev->dead = true;
	f->port_change |= DTV_XHCI_PORTSC_CSC;
	fake_post_event(f, 1u << 24, 0u, DTV_XHCI_CC_SUCCESS << 24,
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_PORT_EVT));
}

/* Take one use of a fault. */
static bool fake_fault(struct fake *f, struct f_fault *fault)
{
	if (fault->left == 0u) {
		return false;
	}
	fault->left--;
	fault->hits++;
	if (fault->gone) {
		fake_unplug(f);
	}
	return true;
}

/* The fault of a recovery request, NULL for any other request. */
static struct f_fault *fake_req_fault(struct fake *f, const uint8_t su[8])
{
	if (su[0] == 0x21u && su[1] == DTV_USB_BOT_REQ_RESET) {
		return &f->req_fault[F_REQ_RESET];
	}
	if (su[0] == 0x02u && su[1] == DTV_USB_REQ_CLEAR_FEATURE) {
		return &f->req_fault[(su[4] & 0x80u) != 0u ? F_REQ_CLEAR_IN : F_REQ_CLEAR_OUT];
	}
	return NULL;
}

/*
 * A TD without an answer stays on its ring while its endpoint runs: the controller may have
 * read it, and may still move its data.  Software may not touch it before a Stop Endpoint.
 */
static void fake_check_held(struct fake *f)
{
	uint32_t slot;
	uint32_t dci;

	for (slot = 1u; slot <= F_MAX_SLOTS; slot++) {
		for (dci = 1u; dci < 32u; dci++) {
			struct f_ep *ep = &f->slots[slot].ep[dci];

			if (ep->valid && ep->state == F_EP_RUNNING && ep->held != 0u &&
			    F_TRB(ep->held)[3] != ep->held_ctl) {
				fake_strict(f, "the ring of endpoint %u changed under a running TD",
					    dci);
				ep->held = 0u;
			}
		}
	}
}

static void fake_hold(struct f_ep *ep, uint64_t at)
{
	ep->held = at;
	ep->held_ctl = F_TRB(at)[3];
}

/* The TRB an endpoint would run next, 0 when its ring is empty. */
static uint64_t fake_next_trb(const struct f_ep *ep)
{
	uint64_t at = ep->deq;
	uint32_t cycle = ep->cycle;
	uint32_t i;

	for (i = 0; i < 2u; i++) {
		uint32_t *t = F_TRB(at);

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != cycle) {
			return 0u;
		}
		if (DTV_XHCI_TRB_GET_TYPE(t[3]) != DTV_XHCI_TRB_LINK) {
			return at;
		}
		if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
			cycle ^= 1u;
		}
		at = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
	}
	return 0u;
}

/* The scripted device's answer to one control request on EP0. */
static uint32_t fake_dev_request(struct fake *f, struct f_slot *s, const uint8_t su[8],
				 uint8_t *data, uint32_t len, uint32_t *actual)
{
	struct botdisk *d = s->dev;
	uint8_t type = su[0];
	uint8_t req = su[1];
	uint16_t value = (uint16_t)(su[2] | ((uint16_t)su[3] << 8));
	uint16_t index = (uint16_t)(su[4] | ((uint16_t)su[5] << 8));
	uint32_t n;

	*actual = 0u;
	f->clock_us += f->rec_step_us; /* an EP0 request of the recovery takes its time */
	fake_rec_req(f, su);
	if (type == 0x80u && req == DTV_USB_REQ_GET_DESCRIPTOR) {
		uint8_t dt = (uint8_t)(value >> 8);

		if (data == NULL) {
			return DTV_XHCI_CC_STALL;
		}
		if (dt == DTV_USB_DT_DEVICE) {
			uint8_t dd[18] = {18u,
					  DTV_USB_DT_DEVICE,
					  0x00u,
					  0x03u,
					  0u,
					  0u,
					  0u,
					  9u, /* bMaxPacketSize0: 2^9 = 512 */
					  0x6bu,
					  0x1du,
					  0x04u,
					  0x01u,
					  0x00u,
					  0x01u,
					  0u,
					  0u,
					  0u,
					  1u};
			n = len < 18u ? len : 18u;
			memcpy(data, dd, n);
			*actual = n;
			return DTV_XHCI_CC_SUCCESS;
		}
		if (dt == DTV_USB_DT_CONFIG) {
			n = len < d->cfg_len ? len : d->cfg_len;
			memcpy(data, d->cfg_buf, n);
			*actual = n;
			return DTV_XHCI_CC_SUCCESS;
		}
		return DTV_XHCI_CC_STALL;
	}
	if (data == NULL) {
		/* No-data requests act here, at the status stage. */
		if (type == 0x00u && req == DTV_USB_REQ_SET_CONFIGURATION) {
			return DTV_XHCI_CC_SUCCESS;
		}
		if (type == 0x21u && req == DTV_USB_BOT_REQ_RESET) {
			disk_bot_reset(d);
			return DTV_XHCI_CC_SUCCESS;
		}
		if (type == 0x02u && req == DTV_USB_REQ_CLEAR_FEATURE && value == 0u) {
			/* ENDPOINT_HALT on the endpoint named by wIndex: the device's
			 * sequence number restarts at 0. */
			uint32_t dci = 2u * (index & 0x0fu) +
				       ((index & 0x80u) != 0u ? 1u : 0u);

			if (dci < 32u) {
				s->ep[dci].dev_seq = 0u;
				s->ep[dci].dev_halted = false;
			}
			return DTV_XHCI_CC_SUCCESS;
		}
		return DTV_XHCI_CC_STALL;
	}
	if (type == 0xa1u && req == DTV_USB_BOT_REQ_GET_MAX_LUN) {
		if (len >= 1u) {
			data[0] = 0u;
			*actual = 1u;
		}
		return DTV_XHCI_CC_SUCCESS;
	}
	return DTV_XHCI_CC_STALL;
}

/* EP0 of a slot, rung: run one control transfer of the scripted device. */
static void fake_pump_ep0(struct fake *f, uint32_t slot_id)
{
	struct f_slot *s = &f->slots[slot_id];
	struct f_ep *ep = &s->ep[1];
	uint8_t su[8];
	bool have_su = false;
	bool data_done = false;
	uint32_t guard = 0u;

	if (!s->enabled) {
		fake_strict(f, "EP0 doorbell on a disabled slot %u", slot_id);
		return;
	}
	if (!s->addressed || !ep->valid) {
		fake_strict(f, "EP0 doorbell on a slot not addressed");
		return;
	}
	if (ep->state == F_EP_STOPPED) {
		fake_set_state(f, s, 1u, F_EP_RUNNING); /* X/§4.8.3 */
	}
	if (ep->state != F_EP_RUNNING) {
		fake_strict(f, "EP0 doorbell on an endpoint not running (state %u)",
			    ep->state);
		return;
	}
	ep->held = 0u;
	if (f->late_ctl_stopped_cc != 0u) {
		/* A late event for a request given up earlier, at the address this ring is
		 * about to reuse. */
		fake_post_xfer(f, ep->deq, f->late_ctl_stopped_cc, 0u, slot_id, 1u);
		f->late_ctl_stopped_cc = 0u;
	}
	if (f->late_ctl_error != 0u) {
		/* A late error naming a TRB this request does not have, or none at all. */
		fake_post_xfer(f, f->late_ctl_null ? 0u : ep->deq + 40u * DTV_XHCI_TRB_BYTES,
			       f->late_ctl_error, 0u, slot_id, 1u);
		f->late_ctl_error = 0u;
	}
	for (;;) {
		uint64_t at = ep->deq;
		uint32_t *t = F_TRB(at);
		uint32_t type;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != ep->cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			uint64_t target = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

			if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
				ep->cycle ^= 1u;
			}
			ep->deq = target;
			continue;
		}
		if (++guard > F_RING_GUARD) {
			fake_strict(f, "the EP0 ring walk does not stop");
			return;
		}
		if (type == DTV_XHCI_TRB_SETUP) {
			struct f_fault *fault;

			memcpy(su, t, 8u); /* IDT: the request is the two first words */
			fault = fake_req_fault(f, su);
			if (s->dev->dead) {
				fake_hold(ep, at);
				return;
			}
			if (fault != NULL && fake_fault(f, fault)) {
				if (fault->cc == F_NO_ANSWER || fault->gone) {
					fake_hold(ep, at);
					return;
				}
				/* The endpoint halts on the Status Stage TRB, which stays the
				 * next one until a Set TR Dequeue Pointer; a TRB Error takes it
				 * to the Error state instead (X/§4.8.3). */
				ep->deq += 16u;
				fake_post_xfer(f, ep->deq, fault->cc, 0u, slot_id, 1u);
				fake_set_state(f, s, 1u,
					       fault->cc == DTV_XHCI_CC_TRB ? F_EP_ERROR
									    : F_EP_HALTED);
				return;
			}
			have_su = true;
			data_done = false;
			ep->deq += 16u;
			continue;
		}
		if (type == DTV_XHCI_TRB_DATA) {
			uint64_t buf = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
			uint32_t len = t[2] & 0x1ffffu;
			uint32_t actual = 0u;
			uint32_t cc;

			if (!have_su) {
				fake_strict(f, "a data stage without a setup stage");
				return;
			}
			cc = fake_dev_request(f, s, su, (uint8_t *)(uintptr_t)buf, len,
					      &actual);
			ep->deq += 16u;
			if (cc == DTV_XHCI_CC_SUCCESS) {
				fake_post_xfer(f, at,
					       actual == len ? DTV_XHCI_CC_SUCCESS
							     : DTV_XHCI_CC_SHORT_PACKET,
					       len - actual, slot_id, 1u);
				data_done = true;
				continue;
			}
			fake_post_xfer(f, at, cc, 0u, slot_id, 1u);
			if (cc == DTV_XHCI_CC_STALL) {
				fake_set_state(f, s, 1u, F_EP_HALTED);
			}
			return;
		}
		if (type == DTV_XHCI_TRB_STATUS) {
			uint32_t cc = DTV_XHCI_CC_SUCCESS;

			if (!data_done) {
				uint32_t actual = 0u;

				if (!have_su) {
					fake_strict(f, "a status stage without a setup stage");
					return;
				}
				cc = fake_dev_request(f, s, su, NULL, 0u, &actual);
			}
			fake_post_xfer(f, at, cc, 0u, slot_id, 1u);
			if (cc == DTV_XHCI_CC_STALL) {
				fake_set_state(f, s, 1u, F_EP_HALTED);
			}
			ep->deq += 16u;
			return; /* one control transfer per doorbell */
		}
		fake_strict(f, "TRB type %u on EP0", type);
		return;
	}
}

/*
 * A bulk endpoint, rung: walk its ring and move the TDs the device answers.  A TD the device
 * does not answer stays on the ring with no event; a host/device sequence number mismatch
 * means no completion; a device still in its data stage when a finished TD ends babbles.
 */
static void fake_pump_bulk(struct fake *f, uint32_t slot_id, uint32_t dci)
{
	struct f_slot *s = &f->slots[slot_id];
	struct f_ep *ep;
	bool is_in;
	uint32_t guard = 0u;

	if (dci >= 32u) {
		fake_strict(f, "doorbell with dci %u", dci);
		return;
	}
	ep = &s->ep[dci];
	is_in = (dci & 1u) != 0u;
	if (!s->enabled) {
		fake_strict(f, "doorbell on a disabled slot %u", slot_id);
		return;
	}
	if (!ep->valid) {
		fake_strict(f, "doorbell on endpoint %u never configured", dci);
		return;
	}
	if (ep->state == F_EP_STOPPED) {
		fake_set_state(f, s, dci, F_EP_RUNNING); /* X/§4.8.3 */
	}
	if (ep->state != F_EP_RUNNING) {
		fake_strict(f, "doorbell on endpoint %u not running (state %u)", dci,
			    ep->state);
		return;
	}
	ep->held = 0u;
	if (is_in) {
		f->in_doorbells++;
		if (f->stall_in_at != 0u && f->in_doorbells == f->stall_in_at) {
			f->stall_next_dci = dci;
		}
	} else {
		f->out_doorbells++;
		if (f->stall_out_at != 0u && f->out_doorbells == f->stall_out_at) {
			f->stall_next_dci = dci;
		}
	}
	if (f->late_stopped_cc != 0u) {
		/* A late event for a TD given up earlier, at the address this ring
		 * is about to reuse. */
		fake_post_xfer(f, ep->deq, f->late_stopped_cc, 0u, slot_id, dci);
		f->late_stopped_cc = 0u;
	}
	if (f->foreign_error != 0u) {
		/* A late error for a TRB this transfer does not have: 40 further on the ring. */
		fake_post_xfer(f,
			       f->foreign_null ? 0u : (ep->deq & ~(uint64_t)0x3ffu) + 40u * 16u,
			       f->foreign_error, 0u, slot_id, dci);
		f->foreign_error = 0u;
	}
	if (ep->dev_halted) {
		f->stall_next_dci = dci;
	}
	if (f->stall_next_dci == dci) {
		uint64_t at = ep->deq;
		uint32_t *t = F_TRB(at);

		f->stall_next_dci = 0u;
		if ((t[3] & DTV_XHCI_TRB_CYCLE) == ep->cycle &&
		    DTV_XHCI_TRB_GET_TYPE(t[3]) == DTV_XHCI_TRB_NORMAL) {
			fake_post_xfer(f, at, DTV_XHCI_CC_STALL, 0u, slot_id, dci);
			fake_set_state(f, s, dci, F_EP_HALTED);
			ep->dev_halted = true;
			ep->deq += 16u;
			ep->host_seq++;
			ep->dev_seq++;
			fake_rec_consumed(f, at, dci);
			return;
		}
	}
	for (;;) {
		uint64_t at = ep->deq;
		uint32_t *t = F_TRB(at);
		uint32_t type;
		uint64_t buf;
		uint32_t len;
		uint32_t n;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != ep->cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			uint64_t target = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

			if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
				ep->cycle ^= 1u;
			}
			ep->deq = target;
			continue;
		}
		if (type != DTV_XHCI_TRB_NORMAL) {
			fake_strict(f, "TRB type %u on a bulk ring", type);
			return;
		}
		if (++guard > F_RING_GUARD) {
			fake_strict(f, "the bulk ring walk does not stop");
			return;
		}
		if (ep->host_seq != ep->dev_seq) {
			fake_hold(ep, at);
			break; /* sequence numbers disagree: no completion, the TD stays */
		}
		buf = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
		len = t[2] & 0x1ffffu;
		n = is_in ? disk_produce(s->dev, (uint8_t *)(uintptr_t)buf, len)
			  : disk_consume(s->dev, (const uint8_t *)(uintptr_t)buf, len);
		if (n == 0u) {
			/* No answer: the TD stays on the ring, no event. */
			fake_hold(ep, at);
			f->last_lost_trb = at;
			f->last_lost_dci = dci;
			if (f->late_after_loss && !f->late_pending) {
				f->late_pending = true;
				f->late_trb = at;
				f->late_dci = dci;
				f->late_slot = slot_id;
			}
			break;
		}
		if (n == F_STALL) {
			fake_post_xfer(f, at, DTV_XHCI_CC_STALL, len, slot_id, dci);
			fake_set_state(f, s, dci, F_EP_HALTED);
			ep->dev_halted = true;
			fake_rec_consumed(f, at, dci);
			return;
		}
		if (is_in && (t[3] & DTV_XHCI_TRB_CH) == 0u && s->dev->stage == 1u &&
		    s->dev->pending != 0u) {
			/* The device still had data to send when this TD ended. */
			f->babbles++;
			fake_post_xfer(f, at, DTV_XHCI_CC_BABBLE, 0u, slot_id, dci);
			fake_set_state(f, s, dci, F_EP_HALTED);
			ep->deq += 16u;
			ep->host_seq++;
			ep->dev_seq++;
			fake_rec_consumed(f, at, dci);
			return;
		}
		if ((t[3] & DTV_XHCI_TRB_IOC) != 0u || (n != len && (t[3] & DTV_XHCI_TRB_ISP) != 0u)) {
			fake_post_xfer(f, at,
				       n == len ? DTV_XHCI_CC_SUCCESS : DTV_XHCI_CC_SHORT_PACKET,
				       len - n, slot_id, dci);
		}
		ep->deq += 16u;
		ep->host_seq++;
		ep->dev_seq++;
		fake_rec_consumed(f, at, dci);
		if ((t[3] & DTV_XHCI_TRB_CH) == 0u) {
			break; /* one TD per doorbell is enough for these tests */
		}
	}
}

/* Address Device (X/§4.3.3): the input context carries the slot and EP0 contexts. */
static uint32_t fake_cmd_address(struct fake *f, uint32_t slot, uint64_t param)
{
	struct f_slot *s = &f->slots[slot];
	uint32_t *icc = F_TRB(param);
	uint32_t add = icc[1];
	uint32_t *slot_ctx = icc + f->ctxw;
	uint32_t *ep0 = icc + f->ctxw * 2u;
	uint32_t entries = (slot_ctx[0] >> 27) & 0x1fu;
	uint32_t port = (slot_ctx[1] >> 16) & 0xffu;
	uint32_t speed = (slot_ctx[0] >> 20) & 0xfu;
	uint64_t deq = (uint64_t)ep0[2] | ((uint64_t)ep0[3] << 32);

	if (!s->enabled) {
		fake_strict(f, "Address Device on a slot not enabled");
		return DTV_XHCI_CC_SLOT_NOT_ENABLED;
	}
	if (s->addressed) {
		fake_strict(f, "Address Device twice on slot %u", slot);
		return DTV_XHCI_CC_CONTEXT_STATE;
	}
	if ((add & 0x3u) != 0x3u) {
		fake_strict(f, "Address Device without A0 and A1");
		return DTV_XHCI_CC_PARAMETER;
	}
	if (entries < 1u) {
		fake_strict(f, "Address Device with Context Entries 0");
		return DTV_XHCI_CC_PARAMETER;
	}
	if (port < 1u || port > F_MAX_PORTS) {
		fake_strict(f, "Address Device on a bad port %u", port);
		return DTV_XHCI_CC_PARAMETER;
	}
	s->addressed = true;
	s->port = port;
	s->speed = speed;
	s->entries = entries;
	s->dev = f->port_dev;
	s->out_ctx = (uint32_t *)(uintptr_t)((uint64_t *)((uintptr_t)f->dcbaa))[slot];
	s->ep[1].valid = true;
	s->ep[1].type = DTV_XHCI_EP_TYPE_CONTROL;
	s->ep[1].deq = deq & ~(uint64_t)0xfu;
	s->ep[1].cycle = (uint32_t)(deq & 1u);
	s->ep[1].mps = (ep0[1] >> 16) & 0xffffu;
	fake_set_state(f, s, 1u, F_EP_RUNNING);
	return DTV_XHCI_CC_SUCCESS;
}

/* Configure Endpoint (X/§4.6.6), with the Drop and Add flags the recovery uses. */
static uint32_t fake_cmd_configure(struct fake *f, uint32_t slot, uint64_t param)
{
	struct f_slot *s = &f->slots[slot];
	uint32_t *icc = F_TRB(param);
	uint32_t drop = icc[0];
	uint32_t add = icc[1];
	uint32_t *slot_ctx = icc + f->ctxw;
	uint32_t entries = (add & 1u) != 0u ? (slot_ctx[0] >> 27) & 0x1fu : s->entries;
	uint32_t max_dci = 1u; /* EP0 always runs */
	uint32_t dci;

	if (!s->enabled || !s->addressed) {
		fake_strict(f, "Configure Endpoint on a slot not ready");
		fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, 0u, drop, add, entries,
			     DTV_XHCI_CC_SLOT_NOT_ENABLED);
		return DTV_XHCI_CC_SLOT_NOT_ENABLED;
	}
	/* X/§4.6.6, X/§6.2.5.1: A0 is set, A1, D0 and D1 are not. */
	if ((add & 3u) != 1u || (drop & 3u) != 0u) {
		fake_strict(f, "Configure Endpoint with drop 0x%x add 0x%x", drop, add);
		fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, 0u, drop, add, entries,
			     DTV_XHCI_CC_PARAMETER);
		return DTV_XHCI_CC_PARAMETER;
	}
	for (dci = 2u; dci < 32u; dci++) {
		if ((drop & (1u << dci)) != 0u && s->ep[dci].state == F_EP_RUNNING &&
		    s->ep[dci].held != 0u) {
			fake_strict(f, "endpoint %u dropped while it runs a TD", dci);
		}
	}
	for (dci = 2u; dci < 32u; dci++) {
		bool running = s->ep[dci].valid && (drop & (1u << dci)) == 0u;
		bool added = (add & (1u << dci)) != 0u;

		if (added && s->ep[dci].valid && (drop & (1u << dci)) == 0u) {
			fake_strict(f, "endpoint dci %u configured twice on slot %u", dci,
				    slot);
			fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, dci, drop, add,
				     entries, DTV_XHCI_CC_CONTEXT_STATE);
			return DTV_XHCI_CC_CONTEXT_STATE;
		}
		if ((running || added) && dci > max_dci) {
			max_dci = dci;
		}
	}
	if (entries < max_dci) {
		fake_strict(f, "Configure Endpoint with Context Entries %u below the running "
			   "dci %u",
			    entries, max_dci);
		fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, 0u, drop, add, entries,
			     DTV_XHCI_CC_CONTEXT_STATE);
		return DTV_XHCI_CC_CONTEXT_STATE;
	}
	for (dci = 2u; dci < 32u; dci++) {
		if ((drop & (1u << dci)) != 0u) {
			s->ep[dci].valid = false;
			fake_set_state(f, s, dci, F_EP_DISABLED);
		}
		if ((add & (1u << dci)) != 0u) {
			uint32_t *e = icc + f->ctxw * (dci + 1u);
			uint64_t deq = (uint64_t)e[2] | ((uint64_t)e[3] << 32);

			s->ep[dci].valid = true;
			s->ep[dci].type = (e[1] >> 3) & 0x7u;
			s->ep[dci].deq = deq & ~(uint64_t)0xfu;
			s->ep[dci].cycle = (uint32_t)(deq & 1u);
			s->ep[dci].mps = (e[1] >> 16) & 0xffffu;
			s->ep[dci].host_seq = 0u; /* a fresh endpoint starts at 0 */
			s->ep[dci].held = 0u;
			fake_set_state(f, s, dci, F_EP_RUNNING);
		}
	}
	s->entries = entries;
	fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, 0u, drop, add, entries,
		     DTV_XHCI_CC_SUCCESS);
	return DTV_XHCI_CC_SUCCESS;
}

/* The fault of a recovery command, NULL for any other command. */
static struct f_fault *fake_cmd_fault(struct fake *f, uint32_t type, uint32_t dci,
				      const uint32_t *t)
{
	switch (type) {
	case DTV_XHCI_TRB_STOP_EP:
		if (dci == 1u) {
			return &f->cmd_fault[F_CMD_STOP_EP0];
		}
		return &f->cmd_fault[(dci & 1u) != 0u ? F_CMD_STOP_IN : F_CMD_STOP_OUT];
	case DTV_XHCI_TRB_RESET_EP:
		return &f->cmd_fault[F_CMD_RESET_EP];
	case DTV_XHCI_TRB_SET_TR_DEQ:
		return &f->cmd_fault[F_CMD_SET_DEQ];
	case DTV_XHCI_TRB_CONFIGURE_EP:
		/* the recovery's, not the attach's: it drops endpoints */
		return F_TRB((uint64_t)t[0] | ((uint64_t)t[1] << 32))[0] != 0u
			   ? &f->cmd_fault[F_CMD_CONFIGURE]
			   : NULL;
	default:
		return NULL;
	}
}

/* Stop Endpoint on a TD in flight: its event, or its data and its completion (X/§4.6.9). */
static void fake_stop_td(struct fake *f, uint32_t slot, uint32_t dci)
{
	struct f_ep *ep = &f->slots[slot].ep[dci];
	uint64_t at = fake_next_trb(ep);
	uint32_t *t;
	uint32_t len;

	ep->held = 0u;
	if (at == 0u) {
		return;
	}
	t = F_TRB(at);
	len = t[2] & 0x1ffffu;
	if (f->late_dma_once && dci > 1u && (dci & 1u) != 0u) {
		f->late_dma_once = false;
		memset((void *)(uintptr_t)((uint64_t)t[0] | ((uint64_t)t[1] << 32)), 0xee, len);
		fake_post_xfer(f, at, DTV_XHCI_CC_SUCCESS, 0u, slot, dci);
		ep->deq = at + 16u;
		return;
	}
	fake_post_xfer(f, at, f->stop_code != 0u ? f->stop_code : F_CC_STOPPED, len, slot, dci);
}

/* Run one command; false when it never completes. */
static bool fake_exec_cmd(struct fake *f, uint64_t at, const uint32_t *t)
{
	struct f_fault *fault;
	uint32_t w3 = t[3];
	uint32_t type = DTV_XHCI_TRB_GET_TYPE(w3);
	uint32_t slot = (w3 >> 24) & 0xffu;
	uint32_t dci = (w3 >> 16) & 0x1fu;
	uint64_t param = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
	uint32_t cc = DTV_XHCI_CC_SUCCESS;
	uint32_t completion_slot = slot;
	struct f_slot *s = slot <= F_MAX_SLOTS ? &f->slots[slot] : NULL;

	f->clock_us += f->rec_step_us; /* a command of the recovery takes its time */
	if (type != DTV_XHCI_TRB_ENABLE_SLOT && type != DTV_XHCI_TRB_NOOP_CMD && slot == 0u) {
		fake_strict(f, "command type %u on slot 0", type);
	}
	fault = fake_cmd_fault(f, type, dci, t);
	if (fault != NULL && fake_fault(f, fault) && !fault->gone) {
		if (fault->cc == F_NO_ANSWER) {
			return false;
		}
		fake_rec_cmd(f, type, slot, dci, 0u, 0u, 0u, fault->cc);
		fake_post_cmd(f, at, fault->cc, slot);
		return true;
	}
	/* A late event for a TD given up earlier, posted while the recovery runs. */
	if (f->late_pending) {
		f->late_pending = false;
		fake_post_xfer(f, f->late_trb, DTV_XHCI_CC_SUCCESS, 0u, f->late_slot,
			       f->late_dci);
	}
	switch (type) {
	case DTV_XHCI_TRB_ENABLE_SLOT: {
		uint32_t id;

		for (id = 1u; id <= F_MAX_SLOTS; id++) {
			if (!f->slots[id].enabled) {
				break;
			}
		}
		if (id > F_MAX_SLOTS) {
			cc = DTV_XHCI_CC_NO_SLOTS;
			completion_slot = 0u;
		} else {
			memset(&f->slots[id], 0, sizeof(f->slots[id]));
			f->slots[id].enabled = true;
			completion_slot = id;
		}
		fake_rec_cmd(f, type, completion_slot, 0u, 0u, 0u, 0u, cc);
		break;
	}
	case DTV_XHCI_TRB_DISABLE_SLOT:
		if (s == NULL || !s->enabled) {
			fake_strict(f, "Disable Slot on a slot not enabled (%u)", slot);
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else {
			memset(s, 0, sizeof(*s));
		}
		fake_rec_cmd(f, type, slot, 0u, 0u, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_ADDRESS_DEVICE:
		cc = fake_cmd_address(f, slot, param);
		fake_rec_cmd(f, type, slot, 0u, 0u, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_CONFIGURE_EP:
		cc = fake_cmd_configure(f, slot, param);
		break;
	case DTV_XHCI_TRB_EVALUATE_CTX: {
		uint32_t *icc = F_TRB(param);

		if (s == NULL || !s->enabled || !s->addressed) {
			fake_strict(f, "Evaluate Context on a slot not ready");
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else if ((icc[1] & (1u << 1)) != 0u) {
			s->ep[1].mps = (icc[f->ctxw * 2u + 1u] >> 16) & 0xffffu;
		}
		fake_rec_cmd(f, type, slot, 0u, 0u, 0u, 0u, cc);
		break;
	}
	case DTV_XHCI_TRB_RESET_EP:
		/* Legal only on a Halted endpoint (X/§4.6.8); it then stops it and
		 * restarts the host's sequence number at 0. */
		if (s == NULL || !s->enabled) {
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else if (!s->ep[dci].valid || s->ep[dci].state != F_EP_HALTED) {
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else {
			s->ep[dci].host_seq = 0u;
			fake_set_state(f, s, dci, F_EP_STOPPED);
		}
		fake_rec_cmd(f, type, slot, dci, 0u, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_STOP_EP:
		/* Legal only on a Running endpoint (X/§4.6.9); it leaves it Stopped
		 * and keeps the sequence number. */
		if (s == NULL || !s->enabled) {
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else if (f->stop_cc19_once) {
			f->stop_cc19_once = false;
			fake_set_state(f, s, dci, F_EP_HALTED); /* it halted meanwhile */
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else if (!s->ep[dci].valid || s->ep[dci].state != F_EP_RUNNING) {
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else {
			fake_stop_td(f, slot, dci);
			fake_set_state(f, s, dci, F_EP_STOPPED);
		}
		fake_rec_cmd(f, type, slot, dci, 0u, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_SET_TR_DEQ:
		/* Legal only on a Stopped endpoint or one in Error, which it leaves Stopped
		 * (X/§4.6.10). */
		if (s == NULL || !s->enabled) {
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else if (!s->ep[dci].valid ||
			   (s->ep[dci].state != F_EP_STOPPED &&
			    s->ep[dci].state != F_EP_ERROR)) {
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else {
			s->ep[dci].deq = param & ~(uint64_t)0xfu;
			s->ep[dci].cycle = (uint32_t)(param & 1u);
			fake_set_state(f, s, dci, F_EP_STOPPED);
		}
		fake_rec_cmd(f, type, slot, dci, 0u, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_NOOP_CMD:
		fake_rec_cmd(f, type, 0u, 0u, 0u, 0u, 0u, cc);
		break;
	default:
		fake_strict(f, "unknown command type %u", type);
		cc = DTV_XHCI_CC_TRB;
		fake_rec_cmd(f, type, slot, 0u, 0u, 0u, 0u, cc);
		break;
	}
	fake_post_cmd(f, at, cc, completion_slot);
	return true;
}

static void fake_pump_cmd(struct fake *f)
{
	uint32_t guard = 0u;

	f->crr = true;
	while (!f->cmd_stuck) {
		uint32_t *t = F_TRB(f->cmd_deq);
		uint32_t type;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != f->cmd_cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			uint64_t target = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

			if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
				f->cmd_cycle ^= 1u;
			}
			f->cmd_deq = target;
			continue;
		}
		if (++guard > F_RING_GUARD) {
			fake_strict(f, "the command ring walk does not stop");
			return;
		}
		if (!fake_exec_cmd(f, f->cmd_deq, t)) {
			f->cmd_stuck = true;
			return;
		}
		f->cmd_deq += 16u;
	}
}

/*
 * Command Abort (X/§4.6.1.2): the command under way ends with Command Aborted, or completes
 * after all; the ring stops, says so with the address of its dequeue pointer, and CRR is 0.
 */
static void fake_abort(struct fake *f)
{
	f->aborts++;
	if (!f->crr) {
		return;
	}
	if (f->abort_deaf != 0u) {
		f->abort_deaf--;
		return;
	}
	if (f->cmd_stuck) {
		if (!f->abort_completes) {
			fake_post_cmd(f, f->cmd_deq, F_CC_CMD_ABORTED, 0u);
		} else if (!fake_exec_cmd(f, f->cmd_deq, F_TRB(f->cmd_deq))) {
			fake_strict(f, "a command with a fault left cannot complete");
		}
		f->cmd_stuck = false;
		f->cmd_deq += 16u;
	}
	f->crr = false;
	if (!f->abort_quiet) {
		fake_post_cmd(f, f->cmd_deq, F_CC_CMD_STOPPED, 0u);
	}
}

/* ---- Registers --------------------------------------------------------------------------- */

static uint32_t fake_portsc(struct fake *f, uint32_t port)
{
	uint32_t v = DTV_XHCI_PORTSC_PP | f->port_change;

	(void)port;
	if (f->unplugged) {
		return v;
	}
	v |= DTV_XHCI_PORTSC_CCS | DTV_XHCI_PORTSC_PED;
	v |= (DTV_XHCI_SPEED_SUPER & 0xfu) << 10;
	return v;
}

static bool fake_portsc_off(uint32_t off, uint32_t *port_out)
{
	if (off >= F_OP_BASE + 0x400u && off < F_OP_BASE + 0x400u + 0x10u * F_MAX_PORTS &&
	    (off - F_OP_BASE - 0x400u) % 0x10u == 0u) {
		*port_out = (off - F_OP_BASE - 0x400u) / 0x10u + 1u;
		return true;
	}
	return false;
}

static uint32_t fake_rd32(void *ctx, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t port;

	if (off >= F_REG_WORDS * 4u) {
		fake_strict(f, "register read beyond the file (0x%x)", off);
		return 0xffffffffu;
	}
	if (fake_portsc_off(off, &port)) {
		return fake_portsc(f, port);
	}
	if (off == F_OP_BASE + DTV_XHCI_CRCR_LO) {
		return f->crr ? F_CRCR_CRR : 0u; /* X/§5.4.5: the rest reads as 0 */
	}
	return f->regs[off / 4u];
}

static void fake_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t port;

	if (off >= F_REG_WORDS * 4u) {
		fake_strict(f, "register write beyond the file (0x%x)", off);
		return;
	}
	/* The doorbell array: slot 0 is the host's, the others name a DCI (X/§5.6). */
	if (off >= F_DB_BASE && off < F_DB_BASE + 4u * (F_MAX_SLOTS + 1u)) {
		uint32_t slot = (off - F_DB_BASE) / 4u;
		uint32_t target = val & 0xffu;

		fake_check_held(f);
		if (slot == 0u) {
			fake_pump_cmd(f);
		} else if (target == 1u) {
			fake_pump_ep0(f, slot);
		} else {
			fake_pump_bulk(f, slot, target);
		}
		return;
	}
	if (off == F_OP_BASE + DTV_XHCI_USBCMD) {
		if ((val & DTV_XHCI_CMD_HCRST) != 0u) {
			memset(f->slots, 0, sizeof(f->slots));
			f->cmd_deq = 0u;
			f->crr = false;
			f->cmd_stuck = false;
			f->event_base = 0u;
			f->regs[off / 4u] = 0u;
			f->regs[(F_OP_BASE + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
			return;
		}
		f->regs[off / 4u] = val;
		if ((val & DTV_XHCI_CMD_RS) != 0u) {
			f->regs[(F_OP_BASE + DTV_XHCI_USBSTS) / 4u] &= ~DTV_XHCI_STS_HCH;
		} else {
			f->regs[(F_OP_BASE + DTV_XHCI_USBSTS) / 4u] |= DTV_XHCI_STS_HCH;
		}
		return;
	}
	if (off == F_OP_BASE + DTV_XHCI_CRCR_LO) {
		if ((val & F_CRCR_CA) != 0u) {
			fake_abort(f);
		} else if (f->crr) {
			fake_strict(f, "CRCR written while the command ring runs");
		}
		if (!f->crr) {
			f->crcr_lo = val;
		}
		return;
	}
	if (off == F_OP_BASE + DTV_XHCI_CRCR_HI) {
		if (!f->crr) { /* X/§5.4.5: the pointer is taken only then */
			f->cmd_deq = ((uint64_t)val << 32) | (f->crcr_lo & ~0x3fu);
			f->cmd_cycle = f->crcr_lo & 1u;
		}
		return;
	}
	if (off == F_OP_BASE + DTV_XHCI_DCBAAP_LO) {
		f->dcbaa = (f->dcbaa & 0xffffffff00000000ULL) | (uint64_t)val;
		f->regs[off / 4u] = val;
		return;
	}
	if (off == F_OP_BASE + DTV_XHCI_DCBAAP_HI) {
		f->dcbaa = ((uint64_t)val << 32) | (f->dcbaa & 0xffffffffu);
		f->regs[off / 4u] = val;
		return;
	}
	if (off == F_IR + DTV_XHCI_ERSTBA_LO) {
		f->erstba_lo = val;
		f->regs[off / 4u] = val;
		return;
	}
	if (off == F_IR + DTV_XHCI_ERSTBA_HI) {
		uint64_t erst = ((uint64_t)val << 32) | (f->erstba_lo & ~0x3fu);
		uint32_t *e = F_TRB(erst);

		f->event_base = (uint64_t)e[0] | ((uint64_t)e[1] << 32);
		f->event_size = e[2];
		f->ev_enq = 0u;
		f->ev_cycle = 1u;
		f->regs[off / 4u] = val;
		return;
	}
	if (fake_portsc_off(off, &port)) {
		f->port_change &= ~val; /* the change bits are RW1C; nothing else is modelled */
		return;
	}
	f->regs[off / 4u] = val;
}

/* ---- The ops ----------------------------------------------------------------------------- */

static void *fake_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	void *p = NULL;

	(void)ctx;
	if (posix_memalign(&p, align, size) != 0) {
		return NULL;
	}
	memset(p, 0, size);
	*bus = (uint64_t)(uintptr_t)p;
	return p;
}

static void fake_dma_free(void *ctx, void *va, size_t size)
{
	(void)ctx;
	(void)size;
	free(va);
}

static void fake_to_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len; /* host memory is coherent */
}

static void fake_from_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
	struct fake *f = ctx;

	f->clock_us += us;
}

static uint64_t fake_now_us(void *ctx)
{
	struct fake *f = ctx;

	return f->clock_us;
}

static void fake_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;

	va_start(ap, fmt);
	fake_log_append(f, fmt, ap);
	va_end(ap);
}

static const struct dtv_xhci_ops fake_ops = {
	.rd32 = fake_rd32,
	.wr32 = fake_wr32,
	.dma_alloc = fake_dma_alloc,
	.dma_free = fake_dma_free,
	.dma_to_device = fake_to_device,
	.dma_from_device = fake_from_device,
	.delay_us = fake_delay_us,
	.now_us = fake_now_us,
	.log = fake_log,
};

/* ---- The whole stack: dtv_usb_msd.c over dtv_xhci.c over the fake controller -------------- */

struct stack {
	struct fake f;
	struct dtv_xhci x;
	struct dtv_usb_msd m;
	struct botdisk d;
	uint8_t *store;
	uint8_t *model; /* what the disk must hold */
	uint8_t *cbw;
	uint8_t *data;
	uint8_t *dst;
	uint8_t *src;
	uint64_t cbw_bus;
	uint64_t data_bus;
	uint32_t clear_halts; /* clear_halt calls of the request under way */
};

static int stk_xfer(void *ctx, bool is_in, uint64_t bus_addr, uint32_t len, uint32_t *actual,
		    uint32_t timeout_us)
{
	struct stack *s = ctx;

	return dtv_xhci_bulk_xfer(&s->x, is_in, bus_addr, len, actual, timeout_us);
}

static int stk_clear_halt(void *ctx, bool is_in)
{
	struct stack *s = ctx;

	s->clear_halts++;
	return dtv_xhci_msd_clear_halt(&s->x, is_in);
}

static int stk_bot_reset(void *ctx)
{
	struct stack *s = ctx;

	return dtv_xhci_msd_bot_reset(&s->x);
}

static int stk_get_max_lun(void *ctx, uint8_t *max_lun)
{
	struct stack *s = ctx;

	return dtv_xhci_msd_get_max_lun(&s->x, max_lun);
}

static void stk_delay_us(void *ctx, uint32_t us)
{
	struct stack *s = ctx;

	s->f.clock_us += us;
}

static void stk_log(void *ctx, const char *fmt, ...)
{
	struct stack *s = ctx;
	va_list ap;

	va_start(ap, fmt);
	fake_log_append(&s->f, fmt, ap);
	va_end(ap);
}

#ifndef DTV_MSD_HOST_LEGACY
static uint64_t stk_now_us(void *ctx)
{
	struct stack *s = ctx;

	return s->f.clock_us;
}
#endif

static const struct dtv_usb_msd_ops stk_ops = {
	stk_xfer,      stk_clear_halt, stk_bot_reset, stk_get_max_lun,
	fake_to_device, fake_from_device, stk_delay_us, stk_log,
#ifndef DTV_MSD_HOST_LEGACY
	stk_now_us,
#endif
};

static int stk_read(struct stack *s, uint32_t lba, uint32_t count)
{
	return model_rw(&s->m, s->store, s->model, false, lba, count, s->dst);
}

static int stk_write(struct stack *s, uint32_t lba, uint32_t count)
{
	return model_rw(&s->m, s->store, s->model, true, lba, count, s->src);
}

static void stack_init(struct stack *s, uint32_t ctx_words)
{
	uint32_t i;

	memset(s, 0, sizeof(*s));
	s->f.ctxw = ctx_words;
	s->f.regs[0x00 / 4u] = F_OP_BASE | (0x0110u << 16); /* CAPLENGTH, xHCI 1.10 */
	s->f.regs[0x04 / 4u] = (F_MAX_PORTS << 24) | F_MAX_SLOTS;
	s->f.regs[0x08 / 4u] = 0u; /* no scratchpads */
	s->f.regs[0x10 / 4u] = DTV_XHCI_HCC1_AC64 |
			       (ctx_words == 16u ? DTV_XHCI_HCC1_CSZ : 0u);
	s->f.regs[0x14 / 4u] = F_DB_BASE;
	s->f.regs[0x18 / 4u] = F_RT_BASE;
	s->f.regs[(F_OP_BASE + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
	s->f.regs[(F_OP_BASE + DTV_XHCI_PAGESIZE) / 4u] = 1u; /* 4 KiB pages */
	s->store = malloc(F_STORE_BLOCKS * 512u);
	s->model = malloc(F_STORE_BLOCKS * 512u);
	s->cbw = NULL;
	s->data = NULL;
	s->dst = malloc(F_STORE_BLOCKS * 512u);
	s->src = malloc(F_STORE_BLOCKS * 512u);
	if (posix_memalign((void **)&s->cbw, 65536u, 65536u) != 0) {
		s->cbw = NULL;
	}
	if (posix_memalign((void **)&s->data, 65536u, F_DATA_BYTES) != 0) {
		s->data = NULL;
	}
	if (s->store == NULL || s->model == NULL || s->cbw == NULL || s->data == NULL || s->dst == NULL ||
	    s->src == NULL) {
		printf("FAIL stack_init: out of memory\n");
		failures++;
		return;
	}
	memset(s->cbw, 0, 65536u);
	memset(s->data, 0, F_DATA_BYTES);
	for (i = 0; i < F_STORE_BLOCKS * 512u; i++) {
		s->src[i] = (uint8_t)(i * 13u + 7u);
	}
	s->cbw_bus = (uint64_t)(uintptr_t)s->cbw;
	s->data_bus = (uint64_t)(uintptr_t)s->data;
	disk_init(&s->d, s->store, F_STORE_BLOCKS);
	memcpy(s->model, s->store, F_STORE_BLOCKS * 512u);
	s->f.port_dev = &s->d; /* the one root port holds this disk */
	CHECK(dtv_xhci_start(&s->x, &fake_ops, &s->f, false) == DTV_XHCI_OK);
	CHECK(dtv_xhci_attach_msd(&s->x) == DTV_XHCI_OK);
	CHECK(s->x.msd_present);
	CHECK(dtv_usb_msd_init(&s->m, &stk_ops, s, s->cbw, s->cbw_bus, s->data, s->data_bus,
			       F_DATA_BYTES) == DTV_MSD_OK);
	CHECK(s->m.block_size == 512u);
}

static void stack_done(struct stack *s)
{
	CHECK(memcmp(s->store, s->model, F_STORE_BLOCKS * 512u) == 0);
	dtv_xhci_stop(&s->x);
	free(s->model);
	free(s->store);
	free(s->cbw);
	free(s->data);
	free(s->dst);
	free(s->src);
}

/* The endpoint state the core would read, straight from the output device context. */
static uint32_t stack_ep_state(struct stack *s, uint32_t dci)
{
	uint32_t *e = (uint32_t *)s->x.msd_out_ctx.va + (s->x.ctx_size / 4u) * dci;

	return e[0] & 0x7u;
}

/* Attach, init and a plain read over the whole stack. */
static void scenario_stack_plain(void)
{
	static struct stack s;
	int rc;

	stack_init(&s, 8u);
	CHECK(stack_ep_state(&s, s.x.msd_in_dci) == F_EP_RUNNING);
	CHECK(stack_ep_state(&s, s.x.msd_out_dci) == F_EP_RUNNING);
	rc = stk_read(&s, 4u, 2u);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 4u * 512u, 2u * 512u) == 0);
	/* host and device sequence numbers agree on both bulk endpoints */
	CHECK(s.f.slots[s.x.msd_slot].ep[s.x.msd_in_dci].host_seq ==
	      s.f.slots[s.x.msd_slot].ep[s.x.msd_in_dci].dev_seq);
	CHECK(s.f.slots[s.x.msd_slot].ep[s.x.msd_out_dci].host_seq ==
	      s.f.slots[s.x.msd_slot].ep[s.x.msd_out_dci].dev_seq);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* BOT reset with both endpoints Running: stop both, then one Configure Drop+Add. */
static void scenario_bot_reset_running(void)
{
	static struct stack s;
	uint32_t in_dci, out_dci;
	uint32_t ncmds_before;
	uint32_t i;
	bool found = false;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	out_dci = s.x.msd_out_dci;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	ncmds_before = s.f.ncmds;
	rc = dtv_xhci_msd_bot_reset(&s.x);
	CHECK(rc == DTV_XHCI_OK);
	/* both endpoints were Running: each got a Stop Endpoint, none a Reset */
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, in_dci) == 1u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, out_dci) == 1u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_RESET_EP, 0u) == 0u);
	/* then exactly one Configure Endpoint, Drop and Add of both plus the slot */
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_CONFIGURE_EP, 0u) == 2u);
	for (i = ncmds_before; i < s.f.ncmds; i++) {
		if (s.f.cmds[i].type == DTV_XHCI_TRB_CONFIGURE_EP) {
			found = true;
			CHECK(s.f.cmds[i].drop == ((1u << in_dci) | (1u << out_dci)));
			CHECK(s.f.cmds[i].add ==
			      ((1u << 0) | (1u << in_dci) | (1u << out_dci)));
		}
	}
	CHECK(found);
	CHECK(fake_count_req(&s.f, 0x21u, DTV_USB_BOT_REQ_RESET, 0xffffu) == 1u);
	CHECK(fake_count_req(&s.f, 0x02u, DTV_USB_REQ_CLEAR_FEATURE, 0x81u) == 1u);
	CHECK(fake_count_req(&s.f, 0x02u, DTV_USB_REQ_CLEAR_FEATURE, 0x02u) == 1u);
	/* both sequence numbers restarted at 0, both endpoints Running again */
	CHECK(s.f.slots[s.x.msd_slot].ep[in_dci].host_seq == 0u);
	CHECK(s.f.slots[s.x.msd_slot].ep[in_dci].dev_seq == 0u);
	CHECK(s.f.slots[s.x.msd_slot].ep[out_dci].host_seq == 0u);
	CHECK(s.f.slots[s.x.msd_slot].ep[out_dci].dev_seq == 0u);
	CHECK(stack_ep_state(&s, in_dci) == F_EP_RUNNING);
	CHECK(stack_ep_state(&s, out_dci) == F_EP_RUNNING);
	CHECK(strstr(s.f.log, "completion code") == NULL);
	/* and the disk works again */
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 8u * 512u, 2u * 512u) == 0);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* clear_halt on a Halted endpoint: the classic Reset EP + CLEAR_FEATURE + Set TR Deq. */
static void scenario_clear_halt_halted(void)
{
	static struct stack s;
	uint32_t in_dci;
	uint32_t actual = 0u;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	/* halt the IN endpoint with a STALL on a raw transfer */
	s.f.stall_next_dci = in_dci;
	rc = dtv_xhci_bulk_xfer(&s.x, true, s.data_bus, 64u, &actual, 1000000u);
	CHECK(rc == DTV_XHCI_ESTALL);
	CHECK(stack_ep_state(&s, in_dci) == F_EP_HALTED);
	rc = dtv_xhci_msd_clear_halt(&s.x, true);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_RESET_EP, in_dci) == 1u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, 0u) == 0u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_CONFIGURE_EP, 0u) == 1u); /* attach only */
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_SET_TR_DEQ, in_dci) == 1u);
	CHECK(fake_count_req(&s.f, 0x02u, DTV_USB_REQ_CLEAR_FEATURE, 0x81u) == 1u);
	CHECK(stack_ep_state(&s, in_dci) == F_EP_STOPPED); /* until its next doorbell */
	/* the reset restarted the host's sequence number, CLEAR_FEATURE the device's */
	CHECK(s.f.slots[s.x.msd_slot].ep[in_dci].host_seq == 0u);
	CHECK(s.f.slots[s.x.msd_slot].ep[in_dci].dev_seq == 0u);
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 8u * 512u, 2u * 512u) == 0);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* clear_halt on a Running endpoint: stop, CLEAR_FEATURE, Configure Drop+Add of that one. */
static void scenario_clear_halt_running(void)
{
	static struct stack s;
	uint32_t in_dci, out_dci;
	uint32_t in_host_before;
	uint32_t i;
	bool found = false;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	out_dci = s.x.msd_out_dci;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	in_host_before = s.f.slots[s.x.msd_slot].ep[in_dci].host_seq;
	rc = dtv_xhci_msd_clear_halt(&s.x, false);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, out_dci) == 1u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_RESET_EP, 0u) == 0u);
	/* one Configure Endpoint, Drop and Add of the OUT endpoint only */
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_CONFIGURE_EP, 0u) == 2u);
	for (i = 0; i < s.f.ncmds; i++) {
		if (s.f.cmds[i].type == DTV_XHCI_TRB_CONFIGURE_EP &&
		    s.f.cmds[i].drop != 0u) {
			found = true;
			CHECK(s.f.cmds[i].drop == (1u << out_dci));
			CHECK(s.f.cmds[i].add == ((1u << 0) | (1u << out_dci)));
		}
	}
	CHECK(found);
	CHECK(fake_count_req(&s.f, 0x02u, DTV_USB_REQ_CLEAR_FEATURE, 0x02u) == 1u);
	CHECK(stack_ep_state(&s, out_dci) == F_EP_RUNNING);
	CHECK(s.f.slots[s.x.msd_slot].ep[out_dci].host_seq == 0u);
	CHECK(s.f.slots[s.x.msd_slot].ep[out_dci].dev_seq == 0u);
	/* the IN endpoint was not touched */
	CHECK(s.f.slots[s.x.msd_slot].ep[in_dci].host_seq == in_host_before);
	CHECK(stack_ep_state(&s, in_dci) == F_EP_RUNNING);
	/* both directions work again */
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(stk_write(&s, 12u, 2u) == DTV_MSD_OK);
	CHECK(memcmp(s.store + 12u * 512u, s.src, 2u * 512u) == 0);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* BOT reset with one endpoint Halted: that one gets a Reset Endpoint, not a Stop. */
static void scenario_bot_reset_halted(void)
{
	static struct stack s;
	uint32_t in_dci, out_dci;
	uint32_t actual = 0u;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	out_dci = s.x.msd_out_dci;
	s.f.stall_next_dci = in_dci;
	rc = dtv_xhci_bulk_xfer(&s.x, true, s.data_bus, 64u, &actual, 1000000u);
	CHECK(rc == DTV_XHCI_ESTALL);
	rc = dtv_xhci_msd_bot_reset(&s.x);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_RESET_EP, in_dci) == 1u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, in_dci) == 0u);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, out_dci) == 1u);
	CHECK(stack_ep_state(&s, in_dci) == F_EP_RUNNING);
	CHECK(stack_ep_state(&s, out_dci) == F_EP_RUNNING);
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A Stop that answers Context State Error: re-read the state, act once, no error log. */
static void scenario_stop_cc19(void)
{
	static struct stack s;
	uint32_t in_dci;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	s.f.stop_cc19_once = true;
	rc = dtv_xhci_msd_bot_reset(&s.x);
	CHECK(rc == DTV_XHCI_OK);
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_STOP_EP, in_dci) == 1u);
	/* the endpoint halted meanwhile: the re-read state got a Reset Endpoint */
	CHECK(fake_count_cmd(&s.f, DTV_XHCI_TRB_RESET_EP, in_dci) == 1u);
	/* the expected answer is not logged as an error */
	CHECK(strstr(s.f.log, "stop bulk endpoint: completion code") == NULL);
	CHECK(strstr(s.f.log, "completion code") == NULL);
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* Sequence numbers that disagree: no completion, the transfer times out. */
static void scenario_seq_mismatch(void)
{
	static struct stack s;
	uint32_t in_dci;
	uint32_t actual = 0u;
	int rc;

	stack_init(&s, 8u);
	in_dci = s.x.msd_in_dci;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	/* poke the device's sequence number out of step with the host's */
	s.f.slots[s.x.msd_slot].ep[in_dci].dev_seq += 1u;
	rc = dtv_xhci_bulk_xfer(&s.x, true, s.data_bus, 64u, &actual, 200000u);
	CHECK(rc == DTV_XHCI_ETIMEDOUT);
	/* the recovery resynchronises both and the disk works again */
	CHECK(dtv_xhci_msd_bot_reset(&s.x) == DTV_XHCI_OK);
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 8u * 512u, 2u * 512u) == 0);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A late Stopped event for a TD given up earlier must not complete a newer transfer. */
static void scenario_late_stopped(uint32_t cc)
{
	static struct stack s;
	int rc;

	stack_init(&s, 8u);
	s.f.late_stopped_cc = cc;
	rc = stk_read(&s, 4u, 2u);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 4u * 512u, 2u * 512u) == 0);
	CHECK(strstr(s.f.log, "completion code") == NULL);
	CHECK(log_count(s.f.log, "reset, try") == 0u); /* not even a retry was needed */
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/*
 * The real case, replayed over the whole stack: the CSW of a read never comes, the command
 * times out, the recovery stops the endpoints and re-configures them, and the retry succeeds
 * — no babble, and the TD of the lost command is never consumed.
 */
static void scenario_replay(uint32_t ctx_words)
{
	static struct stack s;
	uint64_t lost;
	int rc;

	stack_init(&s, ctx_words);
	s.d.lose_phase = F_PHASE_STATUS;
	s.d.lose_left = 1u;
	rc = stk_read(&s, 100u, 8u);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 100u * 512u, 8u * 512u) == 0);
	CHECK(strstr(s.f.log, "no answer in the status stage (rc -60), reset, try 2 of 4") !=
	      NULL);
	CHECK(strstr(s.f.log, "ok on try 2") != NULL);
	CHECK(s.f.babbles == 0u);
	/* the TD of the lost command never ran */
	lost = s.f.last_lost_trb;
	CHECK(lost != 0u);
	CHECK(fake_count_consumed(&s.f, lost) == 0u);
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(s.m.retries == 1u);
#endif
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A write retried over the whole stack sends the same bytes once more at the same LBA. */
static void scenario_replay_write(void)
{
	static struct stack s;
	uint64_t want;
	int rc;

	stack_init(&s, 8u);
	s.d.lose_phase = F_PHASE_STATUS;
	s.d.lose_left = 1u;
	rc = stk_write(&s, 8u, 2u);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(s.store + 8u * 512u, s.src, 2u * 512u) == 0);
	want = fnv1a_update(F_FNV_OFFSET, s.src, 2u * 512u);
	CHECK(s.d.nwrites == 2u);
	CHECK(s.d.write_lba[0] == 8u && s.d.write_lba[1] == 8u);
	CHECK(s.d.write_hash[0] == want && s.d.write_hash[1] == want);
	CHECK(s.f.babbles == 0u);
	CHECK(strstr(s.f.log, "ok on try 2") != NULL);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A flush retried over the whole stack. */
static void scenario_replay_flush(void)
{
	static struct stack s;
	int rc;

	stack_init(&s, 8u);
	s.d.lose_phase = F_PHASE_STATUS;
	s.d.lose_left = 1u;
	rc = dtv_usb_msd_flush(&s.m);
	CHECK(rc == DTV_MSD_OK);
	CHECK(strstr(s.f.log, "flush: no answer in the status stage (rc -60), reset, try 2 of "
			     "4") != NULL);
	CHECK(strstr(s.f.log, "flush: ok on try 2") != NULL);
	CHECK(s.f.babbles == 0u);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A late event for the lost TD, posted while the recovery runs, changes nothing. */
static void scenario_late_event(void)
{
	static struct stack s;
	int rc;

	stack_init(&s, 8u);
	s.d.lose_phase = F_PHASE_STATUS;
	s.d.lose_left = 2u; /* two losses: the second reuses the reset ring's addresses */
	s.f.late_after_loss = true;
	rc = stk_read(&s, 100u, 8u);
	CHECK(rc == DTV_MSD_OK);
	CHECK(memcmp(s.dst, s.store + 100u * 512u, 8u * 512u) == 0);
	CHECK(strstr(s.f.log, "ok on try 3") != NULL);
	CHECK(strstr(s.f.log, "try 4") == NULL);
	CHECK(s.f.babbles == 0u);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* Forget every fault still to come. */
static void stack_heal(struct stack *s)
{
	memset(s->f.req_fault, 0, sizeof(s->f.req_fault));
	memset(s->f.cmd_fault, 0, sizeof(s->f.cmd_fault));
	s->f.stop_code = 0u;
	s->f.late_dma_once = false;
	s->f.late_after_loss = false;
	s->f.foreign_error = 0u;
	s->f.foreign_null = false;
	s->f.late_stopped_cc = 0u;
	s->f.abort_completes = false;
	s->f.abort_quiet = false;
	s->f.abort_deaf = 0u;
	s->f.rec_step_us = 0u;
	s->f.late_ctl_stopped_cc = 0u;
	s->f.late_ctl_error = 0u;
	s->f.late_ctl_null = false;
	s->f.stall_in_at = 0u;
	s->f.stall_out_at = 0u;
	s->f.in_doorbells = 0u;
	s->f.out_doorbells = 0u;
	s->d.lose_phase = 0u;
	s->d.lose_opcode = 0u;
	s->d.lose_left = 0u;
	s->d.lose_always = false;
	s->d.lose_mod = 0u;
	s->d.data_fault_left = 0u;
	s->d.csw_stall_left = 0u;
	s->d.force_key = 0u;
	s->d.force_left = 0u;
	s->d.ua_after_reset = false;
	s->d.dead = false;
}

static void stack_lose_status(struct stack *s)
{
	s->d.lose_phase = F_PHASE_STATUS;
	s->d.lose_left = 1u;
}

/* A write or a read whose data stage goes wrong while the CSW says passed. */
static void scenario_partial(uint32_t fault)
{
	static struct stack s;

	stack_init(&s, 8u);
	s.d.data_fault = fault;
	s.d.data_fault_left = 1u;
	CHECK(stk_write(&s, 8u, 100u) == DTV_MSD_OK);
	CHECK(log_count(s.f.log, "no answer in the data stage (rc -5), reset, try 2") == 1u);
	s.d.data_fault_left = 100u;
	CHECK(stk_write(&s, 40u, 2u) == DTV_MSD_EIO);
	s.d.data_fault_left = 0u;
	CHECK(stk_write(&s, 40u, 2u) == DTV_MSD_OK);
	s.d.data_fault = F_DATA_STALL;
	s.d.data_fault_left = 1u;
	CHECK(stk_read(&s, 8u, 100u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* One request of the BOT reset fails, once and then for good. */
static void scenario_request_fails(enum f_req req, uint32_t cc)
{
	static struct stack s;

	stack_init(&s, 8u);
	stack_lose_status(&s);
	s.f.req_fault[req].left = 1u;
	s.f.req_fault[req].cc = cc;
	CHECK(stk_write(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(s.f.req_fault[req].hits == 1u);
	CHECK(s.m.bot_resets == 2u); /* the one that failed, and the one owed */
	CHECK(strstr(s.f.log, "ok on try 2") != NULL);
	/* the data and CSW of try 1, then nothing before the reset: a retry was one try */
	stack_lose_status(&s);
	s.f.req_fault[req].left = 1000u;
	s.d.nwrites = 0u;
	CHECK(stk_write(&s, 20u, 2u) != DTV_MSD_OK);
	CHECK(s.d.nwrites == 1u);
	CHECK(stk_read(&s, 20u, 2u) != DTV_MSD_OK);
	CHECK(stk_write(&s, 20u, 2u) != DTV_MSD_OK);
	CHECK(s.d.nwrites == 1u);
	stack_heal(&s);
	CHECK(stk_read(&s, 20u, 2u) == DTV_MSD_OK);
	CHECK(stk_write(&s, 20u, 2u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* One xHCI command of the recovery fails, or gets no completion, once and then for good. */
static void scenario_command_fails(enum f_cmd cmd, uint32_t cc)
{
	static struct stack s;
	uint32_t i;

	stack_init(&s, 8u);
	for (i = 0; i < 2u; i++) {
		stack_lose_status(&s);
		if (cmd == F_CMD_STOP_EP0 || cmd == F_CMD_SET_DEQ || cmd == F_CMD_RESET_EP) {
			/* these only run when EP0 fails too */
			s.f.req_fault[F_REQ_RESET].left = 1u;
			s.f.req_fault[F_REQ_RESET].cc =
				cmd == F_CMD_RESET_EP ? DTV_XHCI_CC_STALL : F_NO_ANSWER;
		}
		s.f.cmd_fault[cmd].left = i == 0u ? 1u : 1000u;
		s.f.cmd_fault[cmd].cc = cc;
		s.f.cmd_fault[cmd].hits = 0u;
		if (i == 0u) {
			CHECK(stk_write(&s, 8u, 2u) == DTV_MSD_OK);
			CHECK(s.f.cmd_fault[cmd].hits == 1u);
			CHECK(strstr(s.f.log, "ok on try 2") != NULL);
		} else {
			CHECK(stk_write(&s, 20u, 2u) != DTV_MSD_OK);
			CHECK(s.f.cmd_fault[cmd].hits > 1u);
		}
	}
	stack_heal(&s);
	CHECK(stk_read(&s, 20u, 2u) == DTV_MSD_OK);
	CHECK(stk_write(&s, 20u, 2u) == DTV_MSD_OK);
	/* the Command Ring works, around its Link TRB too */
	for (i = 0; i < 2u * DTV_XHCI_CMD_TRBS; i++) {
		CHECK(dtv_xhci_noop(&s.x) == DTV_XHCI_OK);
	}
	CHECK(cc != F_NO_ANSWER || s.f.aborts != 0u);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/*
 * The Command Abort itself: the command completes after all, the ring stops without its
 * event, or it does not stop at the first abort.
 */
static void scenario_abort(uint32_t kind)
{
	static struct stack s;
	uint32_t i;

	stack_init(&s, 8u);
	stack_lose_status(&s);
	s.f.cmd_fault[F_CMD_STOP_OUT].left = 1u;
	s.f.abort_completes = kind == 0u;
	s.f.abort_quiet = kind == 1u;
	s.f.abort_deaf = kind == 2u ? 1u : 0u;
	CHECK(stk_write(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(s.f.aborts == (kind == 2u ? 2u : 1u));
	/* a Stop that completed after all is a Stop: the first reset goes on */
	CHECK(s.m.bot_resets == (kind == 0u ? 1u : 2u));
	for (i = 0; i < 2u * DTV_XHCI_CMD_TRBS; i++) {
		CHECK(dtv_xhci_noop(&s.x) == DTV_XHCI_OK);
	}
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* The disk is unplugged at one step of the recovery, and comes back later. */
static void scenario_unplug(bool at_command, uint32_t step)
{
	static struct stack s;
	uint64_t start;
	uint32_t enabled = 0u;
	uint32_t i;

	stack_init(&s, 8u);
	stack_lose_status(&s);
	if (at_command) {
		if (step == F_CMD_STOP_EP0 || step == F_CMD_SET_DEQ || step == F_CMD_RESET_EP) {
			s.f.req_fault[F_REQ_RESET].left = 1u;
			s.f.req_fault[F_REQ_RESET].cc =
				step == F_CMD_RESET_EP ? DTV_XHCI_CC_STALL : F_NO_ANSWER;
		}
		s.f.cmd_fault[step].left = 1u;
		s.f.cmd_fault[step].gone = true;
	} else {
		s.f.req_fault[step].left = 1u;
		s.f.req_fault[step].gone = true;
	}
	start = s.f.clock_us;
	CHECK(stk_write(&s, 8u, 2u) == DTV_MSD_ENODEVICE);
	CHECK(s.f.unplugged);
	CHECK(!s.x.msd_present);
	/* the CSW that was lost, the request scripted to time out when there is one, and no
	 * wait for the disk that left */
	CHECK(s.f.clock_us - start < (s.f.req_fault[F_REQ_RESET].hits != 0u && at_command &&
						      step != F_CMD_RESET_EP
					      ? 6200000u
					      : 5200000u));
	CHECK(stk_read(&s, 8u, 2u) == DTV_MSD_ENODEVICE);
	/* the same disk again: a new slot, and the old one given back */
	stack_heal(&s);
	disk_bot_reset(&s.d);
	s.f.unplugged = false;
	s.f.port_change = DTV_XHCI_PORTSC_CSC;
	CHECK(dtv_xhci_attach_msd(&s.x) == DTV_XHCI_OK);
	CHECK(dtv_usb_msd_init(&s.m, &stk_ops, &s, s.cbw, s.cbw_bus, s.data, s.data_bus,
			       F_DATA_BYTES) == DTV_MSD_OK);
	for (i = 1u; i <= F_MAX_SLOTS; i++) {
		enabled += s.f.slots[i].enabled ? 1u : 0u;
	}
	CHECK(enabled == 1u);
	CHECK(stk_write(&s, 8u, 2u) == DTV_MSD_OK);
	CHECK(stk_read(&s, 4u, 20u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* The Stopped event of the TD a Stop Endpoint interrupts, with each of its three codes. */
static void scenario_stop_code(uint32_t cc)
{
	static struct stack s;

	stack_init(&s, 8u);
	s.d.lose_phase = F_PHASE_DATA;
	s.d.lose_left = 2u;
	s.f.stop_code = cc;
	CHECK(stk_read(&s, 100u, 8u) == DTV_MSD_OK);
	CHECK(strstr(s.f.log, "ok on try 3") != NULL);
	CHECK(strstr(s.f.log, "completion code") == NULL);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* An error event for a TRB of another transfer is not ours; one that names none is. */
static void scenario_foreign_error(void)
{
	static struct stack s;

	stack_init(&s, 8u);
	s.f.foreign_error = DTV_XHCI_CC_TRANSACTION;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	CHECK(log_count(s.f.log, "reset, try") == 0u);
	s.f.foreign_error = DTV_XHCI_CC_TRANSACTION;
	s.f.foreign_null = true;
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	CHECK(log_count(s.f.log, "reset, try") == 1u);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/*
 * A read given up while its endpoint could not be stopped lands in the data buffer during
 * the next request, a write, just before the Stop that works: the write's data is not hurt.
 */
static void scenario_late_dma(void)
{
	static struct stack s;

	stack_init(&s, 8u);
	s.d.lose_phase = F_PHASE_DATA;
	s.d.lose_left = 1u;
	s.f.cmd_fault[F_CMD_STOP_IN].left = 1000u;
	s.f.cmd_fault[F_CMD_STOP_IN].cc = DTV_XHCI_CC_CONTEXT_STATE;
	CHECK(stk_read(&s, 4u, 8u) != DTV_MSD_OK);
	stack_heal(&s);
	s.f.late_dma_once = true;
	CHECK(stk_write(&s, 30u, 8u) == DTV_MSD_OK);
	CHECK(!s.f.late_dma_once);
	CHECK(stk_read(&s, 30u, 8u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* A disk that answers nothing at all, for ten requests, then works again. */
static void scenario_dead(void)
{
	static struct stack s;
	uint64_t start;
	uint32_t i;

	stack_init(&s, 8u);
	for (i = 0; i < 10u; i++) {
		s.d.dead = true;
		start = s.f.clock_us;
		CHECK(stk_write(&s, 8u, 200u) != DTV_MSD_OK);
		CHECK(s.f.clock_us - start < 32000000u);
	}
	stack_heal(&s);
	CHECK(stk_write(&s, 8u, 200u) == DTV_MSD_OK);
	CHECK(stk_read(&s, 0u, 256u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/* One upper-layer request over the whole stack; a read or a write goes through model_rw, so
 * the disk is compared with its model. */
static int stack_op(struct stack *s, enum a_op op, uint32_t lba, uint32_t count)
{
	if (op == A_READ) {
		return stk_read(s, lba, count);
	}
	if (op == A_WRITE) {
		return stk_write(s, lba, count);
	}
	return dtv_usb_msd_flush(&s->m);
}

/* The checks a request near its deadline must pass: it fails, it ends within
 * DTV_MSD_OVERRUN_US of its deadline, the recovery it called for was not begun (needs_reset
 * stays true, the disk is left mid-command), and the next request begins with that owed
 * reset — exactly one more reset — and succeeds. */
static void budget_checks(struct stack *s, enum a_op op, uint64_t start, int rc)
{
	uint32_t resets;

	CHECK(rc != DTV_MSD_OK);
	CHECK(s->f.clock_us - start <= DTV_MSD_BUDGET_US + DTV_MSD_OVERRUN_US);
	CHECK(s->f.clock_us - start > DTV_MSD_BUDGET_US - DTV_MSD_RESET_US); /* near the deadline */
#ifndef DTV_MSD_HOST_LEGACY
	CHECK(s->m.needs_reset);
#endif
	CHECK(s->d.stage != 0u); /* left mid-command: no reset ran after the last try */
	stack_heal(s);
	resets = s->m.bot_resets;
	CHECK(stack_op(s, op, 4u, 2u) == DTV_MSD_OK);
	CHECK(s->m.bot_resets == resets + 1u); /* the owed reset, before any command */
}

/*
 * A request whose last try starts near its deadline, whose CSW never comes, and whose
 * recovery steps each take 0.9 s.  The reset the failure calls for no longer fits the
 * budget: it is not begun, it stays owed, and the request ends on time.
 */
static void scenario_budget_csw_loss(enum a_op op)
{
	static struct stack s;
	uint64_t start;
	int rc;

	stack_init(&s, 8u);
	s.f.rec_step_us = 900000u; /* each recovery command and EP0 request takes 0.9 s */
	s.d.lose_phase = F_PHASE_STATUS;
	s.d.lose_always = true; /* the CSW never comes */
	s.f.req_fault[F_REQ_RESET].left = 1u; /* the first class request gets no answer */
	s.f.req_fault[F_REQ_RESET].cc = F_NO_ANSWER;
	start = s.f.clock_us;
	rc = stack_op(&s, op, 4u, 2u);
	budget_checks(&s, op, start, rc);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/*
 * The same, with a STALL in the data stage (a read, a write) or in the CSW stage (a flush,
 * which has no data stage): the clear_halt it calls for no longer fits the budget either, so
 * it is not begun — fewer clear_halts than STALLs seen.
 */
static void scenario_budget_stall(enum a_op op)
{
	static struct stack s;
	uint64_t start;
	uint32_t stalls, halts;
	int rc;

	stack_init(&s, 8u);
	s.f.rec_step_us = 900000u;
	if (op == A_FLUSH) {
		/* A flush has no data stage: its CSW stage STALLs, after two lost CSWs. */
		s.d.lose_phase = F_PHASE_STATUS;
		s.d.lose_left = 2u;
		s.d.csw_stall_left = 1u;
		s.f.req_fault[F_REQ_RESET].left = 1u; /* the first class request gets no answer */
		s.f.req_fault[F_REQ_RESET].cc = F_NO_ANSWER;
	} else {
		/* Every data stage STALLs; the CSW that follows comes back with a residue. */
		s.d.data_fault = F_DATA_STALL;
		s.d.data_fault_left = 100u;
	}
	start = s.f.clock_us;
	rc = stack_op(&s, op, 4u, 2u);
	stalls = s.m.stall_recoveries;
	halts = s.clear_halts;
	budget_checks(&s, op, start, rc);
	CHECK(halts < stalls); /* a STALL near the deadline was not cleared */
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

/*
 * Late events on EP0 while a control request is pending.  A Stopped code, or an error naming
 * a TRB of another request, must not end the request: it finishes with its own event.  An
 * error naming no TRB, or a STALL on the request's own TRB, still ends it.
 */
static void scenario_ep0_late_events(void)
{
	static struct stack s;
	uint8_t max_lun = 99u;

	stack_init(&s, 8u);
	s.f.late_ctl_stopped_cc = F_CC_STOPPED; /* at the address the ring is about to reuse */
	CHECK(dtv_xhci_msd_get_max_lun(&s.x, &max_lun) == DTV_XHCI_OK);
	CHECK(max_lun == 0u);
	s.f.late_ctl_error = DTV_XHCI_CC_TRANSACTION; /* names a TRB of another request */
	CHECK(dtv_xhci_msd_get_max_lun(&s.x, &max_lun) == DTV_XHCI_OK);
	s.f.late_ctl_error = DTV_XHCI_CC_TRANSACTION; /* names no TRB: still ends it */
	s.f.late_ctl_null = true;
	CHECK(dtv_xhci_msd_get_max_lun(&s.x, &max_lun) != DTV_XHCI_OK);
	s.f.late_ctl_null = false;
	s.f.req_fault[F_REQ_RESET].left = 1u; /* a STALL on the request's own TRB */
	s.f.req_fault[F_REQ_RESET].cc = DTV_XHCI_CC_STALL;
	CHECK(dtv_xhci_msd_bot_reset(&s.x) == DTV_XHCI_ESTALL);
	stack_heal(&s);
	CHECK(stk_read(&s, 4u, 2u) == DTV_MSD_OK);
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

static uint32_t rnd_state;

static uint32_t rnd(uint32_t n)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return rnd_state % n;
}

/*
 * Reads, writes and flushes with up to three faults each, drawn from a fixed seed: whatever
 * goes wrong, a request reported good is good, and the next one without a fault works.
 */
static void scenario_random(uint32_t seed, uint32_t rounds)
{
	static const uint32_t codes[] = {F_NO_ANSWER, DTV_XHCI_CC_STALL, DTV_XHCI_CC_TRANSACTION,
					 DTV_XHCI_CC_BABBLE, DTV_XHCI_CC_TRB};
	static const uint32_t keys[] = {0x02u, 0x04u, 0x06u};
	static struct stack s;
	uint32_t i;
	uint32_t k;

	rnd_state = seed;
	stack_init(&s, seed % 2u != 0u ? 8u : 16u);
	for (i = 0; i < rounds; i++) {
		uint32_t count = 1u + rnd(200u);
		uint32_t lba = rnd(F_STORE_BLOCKS - count + 1u);
		uint32_t op = rnd(5u);

		for (k = rnd(4u); k != 0u; k--) {
			struct f_fault *fault;

			switch (rnd(12u)) {
			case 0u:
			case 1u:
			case 2u:
				s.d.lose_phase = 1u + rnd(3u);
				s.d.lose_left = 1u + rnd(4u);
				break;
			case 3u:
				s.d.data_fault = 1u + rnd(2u);
				s.d.data_fault_left = 1u + rnd(3u);
				break;
			case 4u:
				s.d.force_key = keys[rnd(3u)];
				s.d.force_left = 1u + rnd(3u);
				break;
			case 5u:
			case 6u:
				fault = &s.f.req_fault[rnd(F_REQ_COUNT)];
				fault->left = 1u + rnd(3u);
				fault->cc = codes[rnd(5u)];
				break;
			case 7u:
			case 8u:
				fault = &s.f.cmd_fault[rnd(F_CMD_COUNT)];
				fault->left = 1u + rnd(3u);
				fault->cc = rnd(2u) != 0u ? DTV_XHCI_CC_CONTEXT_STATE : F_NO_ANSWER;
				s.f.abort_quiet = rnd(4u) == 0u;
				s.f.abort_deaf = rnd(4u) == 0u ? 1u : 0u;
				break;
			case 9u:
				s.f.late_dma_once = true;
				s.f.stop_code = F_CC_STOPPED + rnd(3u);
				break;
			case 10u:
				s.d.ua_after_reset = true;
				s.f.late_after_loss = rnd(2u) != 0u;
				break;
			default:
				s.d.dead = rnd(4u) == 0u;
				s.f.foreign_error = DTV_XHCI_CC_TRANSACTION;
				s.f.foreign_null = rnd(2u) != 0u;
				break;
			}
		}
		if (op == 0u) {
			(void)dtv_usb_msd_flush(&s.m);
		} else if (op < 3u) {
			(void)stk_write(&s, lba, count);
		} else {
			(void)stk_read(&s, lba, count);
		}
		s.src[rnd(F_STORE_BLOCKS * 512u)] ^= (uint8_t)(1u + rnd(255u));
		stack_heal(&s);
		if (rnd(2u) != 0u) {
			CHECK((rnd(2u) != 0u ? stk_read(&s, lba, count)
					     : stk_write(&s, lba, count)) == DTV_MSD_OK);
		}
	}
	stack_done(&s);
	CHECK(s.f.strict_count == 0u);
}

int main(int argc, char **argv)
{
	uint32_t i;
	uint32_t k;
	const char *mode = argc > 1 ? argv[1] : "all";

	if (strcmp(mode, "all") != 0) {
		fprintf(stderr, "unknown mode %s\n", mode);
		return 2;
	}
	printf("== bot: a lost answer in the command stage, read\n");
	scenario_a_lost(A_READ, F_PHASE_COMMAND);
	printf("== bot: a lost answer in the data stage, read\n");
	scenario_a_lost(A_READ, F_PHASE_DATA);
	printf("== bot: a lost answer in the status stage, read\n");
	scenario_a_lost(A_READ, F_PHASE_STATUS);
	printf("== bot: a lost answer in the command stage, write\n");
	scenario_a_lost(A_WRITE, F_PHASE_COMMAND);
	printf("== bot: a lost answer in the data stage, write\n");
	scenario_a_lost(A_WRITE, F_PHASE_DATA);
	printf("== bot: a lost answer in the status stage, write\n");
	scenario_a_lost(A_WRITE, F_PHASE_STATUS);
	printf("== bot: a lost answer in the command stage, flush\n");
	scenario_a_lost(A_FLUSH, F_PHASE_COMMAND);
	printf("== bot: a lost answer in the status stage, flush\n");
	scenario_a_lost(A_FLUSH, F_PHASE_STATUS);
	printf("== bot: a device that never answers gives up after 4 tries\n");
	scenario_a_never();
	printf("== bot: ENODEVICE is returned at once\n");
	scenario_a_enodevice();
	printf("== bot: a CHECK CONDITION that is not UNIT ATTENTION is not retried\n");
	scenario_a_check_condition();
	printf("== bot: UNIT ATTENTION after the reset is retried\n");
	scenario_a_unit_attention();
	printf("== bot: a retried write sends the same bytes at the same LBA\n");
	scenario_a_write_same_bytes();
	printf("== bot: a short read is reset and retried\n");
	scenario_a_short_read();
	printf("== bot: the retry log is bounded, then powers of two\n");
	scenario_a_log_bound();
	printf("== bot: a write that is not whole is no success, whatever the CSW says\n");
	scenario_a_partial_write(F_DATA_STALL);
	scenario_a_partial_write(F_DATA_RESIDUE);
	printf("== bot: a reset that fails is owed before any command\n");
	scenario_a_reset_owed();
	printf("== bot: a REQUEST SENSE without an answer, or without a disk\n");
	scenario_a_sense_lost();
	printf("== bot: one request has 30 s for all its chunks\n");
	scenario_a_budget(false);
	scenario_a_budget(true);
	printf("== stack: attach, init and a plain read\n");
	scenario_stack_plain();
	printf("== stack: BOT reset with both endpoints running\n");
	scenario_bot_reset_running();
	printf("== stack: clear_halt on a halted endpoint keeps the classic path\n");
	scenario_clear_halt_halted();
	printf("== stack: clear_halt on a running endpoint stops and re-configures it\n");
	scenario_clear_halt_running();
	printf("== stack: BOT reset with one endpoint halted resets that one\n");
	scenario_bot_reset_halted();
	printf("== stack: a Stop answering Context State Error is not an error\n");
	scenario_stop_cc19();
	printf("== stack: sequence numbers that disagree give no completion\n");
	scenario_seq_mismatch();
	printf("== stack: a late Stopped event completes nothing\n");
	scenario_late_stopped(F_CC_STOPPED);
	scenario_late_stopped(F_CC_STOPPED_LENGTH);
	scenario_late_stopped(F_CC_STOPPED_SHORT);
	printf("== stack: the real case replayed, 32-byte contexts\n");
	scenario_replay(8u);
	printf("== stack: the real case replayed, 64-byte contexts\n");
	scenario_replay(16u);
	printf("== stack: a retried write over the whole stack\n");
	scenario_replay_write();
	printf("== stack: a retried flush over the whole stack\n");
	scenario_replay_flush();
	printf("== stack: a late event during the recovery changes nothing\n");
	scenario_late_event();
	printf("== stack: a data stage that is not whole, with a CSW that says passed\n");
	scenario_partial(F_DATA_STALL);
	scenario_partial(F_DATA_RESIDUE);
	printf("== stack: a request of the BOT reset fails\n");
	for (i = 0; i < F_REQ_COUNT; i++) {
		scenario_request_fails((enum f_req)i, F_NO_ANSWER);
		scenario_request_fails((enum f_req)i, DTV_XHCI_CC_STALL);
		scenario_request_fails((enum f_req)i, DTV_XHCI_CC_TRANSACTION);
		scenario_request_fails((enum f_req)i, DTV_XHCI_CC_BABBLE);
		scenario_request_fails((enum f_req)i, DTV_XHCI_CC_TRB);
	}
	printf("== stack: a command of the recovery fails or never completes\n");
	for (i = 0; i < F_CMD_COUNT; i++) {
		scenario_command_fails((enum f_cmd)i, DTV_XHCI_CC_CONTEXT_STATE);
		scenario_command_fails((enum f_cmd)i, F_NO_ANSWER);
	}
	printf("== stack: the Command Abort, three ways\n");
	for (i = 0; i < 3u; i++) {
		scenario_abort(i);
	}
	printf("== stack: the disk is unplugged during the recovery\n");
	for (i = 0; i < F_REQ_COUNT; i++) {
		scenario_unplug(false, i);
	}
	for (i = 0; i < F_CMD_COUNT; i++) {
		scenario_unplug(true, i);
	}
	printf("== stack: the three Stopped codes\n");
	for (i = F_CC_STOPPED; i <= F_CC_STOPPED_SHORT; i++) {
		scenario_stop_code(i);
	}
	printf("== stack: an error event of another transfer\n");
	scenario_foreign_error();
	printf("== stack: an old read lands during the next write\n");
	scenario_late_dma();
	printf("== stack: a disk that answers nothing, then works again\n");
	scenario_dead();
	printf("== stack: a lost CSW near the deadline ends the request on time, read\n");
	scenario_budget_csw_loss(A_READ);
	printf("== stack: a lost CSW near the deadline ends the request on time, write\n");
	scenario_budget_csw_loss(A_WRITE);
	printf("== stack: a lost CSW near the deadline ends the request on time, flush\n");
	scenario_budget_csw_loss(A_FLUSH);
	printf("== stack: a STALL near the deadline is not recovered past it, read\n");
	scenario_budget_stall(A_READ);
	printf("== stack: a STALL near the deadline is not recovered past it, write\n");
	scenario_budget_stall(A_WRITE);
	printf("== stack: a STALL near the deadline is not recovered past it, flush\n");
	scenario_budget_stall(A_FLUSH);
	printf("== stack: a late event on EP0 does not end the request\n");
	scenario_ep0_late_events();
	printf("== stack: random faults, the disk against its model\n");
	for (k = 1u; k <= 20u; k++) {
		scenario_random(k * 2654435761u, 100u);
	}
	printf("\n%u checks, %u failed\n", checks, failures);
	return failures != 0u;
}
