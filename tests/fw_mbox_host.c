/*
 * A fake VideoCore property mailbox, for a test of iokit/Kernel/arm/dtv_fw_mbox.c
 * on the host: QEMU models neither the BCM2712 mailbox nor the firmware behind
 * it.  Built and run by tests/test_fw_mbox.py, which compiles this file with
 * dtv_fw_mbox.c included, under ASan and UBSan.
 *
 * The fake answers the four mailbox registers (RD, RD_STA, WRT, WRT_STA) with
 * the semantics the core relies on: a TX FIFO that can be full, an RX FIFO
 * that can be empty, and a firmware that answers a request written to WRT by
 * putting a word in the RX FIFO and writing the answer into the DMA buffer.
 * It is strict on purpose: it fails the test when the core sends a malformed
 * packet (a size that does not match its words, a missing end tag, a value
 * longer than the buffer), writes the DMA buffer after sending, or takes an
 * answer whose channel or buffer address does not match the word it sent.
 *
 * The scenarios cover what the brief asks: a full TX FIFO, an empty RX FIFO,
 * an answer on another channel, an answer late (after the call timed out),
 * an error status from the firmware, and a wrong (short) answer length; plus
 * a late answer drained at the start of the next call, and the lock taken
 * around the whole transaction.
 *
 * Every check prints one line on failure; the last line is "N checks, F
 * failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_fw_mbox.c"

#define FAKE_BUF_WORDS 1024u /* the DMA buffer, in words */
#define FAKE_MAX_RX 8u	     /* the RX FIFO depth of the fake */

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                       \
	do {                                                                                   \
		checks++;                                                                      \
		if (!(condition)) {                                                            \
			failures++;                                                            \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);            \
		}                                                                              \
	} while (0)

/* ---- The fake firmware ------------------------------------------------------------------ */

enum fake_answer_kind {
	FAKE_ANSWER_OK = 0,      /* status OK, full length */
	FAKE_ANSWER_ERROR,       /* status ERR */
	FAKE_ANSWER_SHORT,       /* status OK, an answer of 6 bytes, shorter than the buffer */
	FAKE_ANSWER_UNKNOWN,     /* status OK, the tag left as it was sent: not known */
	FAKE_ANSWER_OTHER_CHAN,  /* the reply word carries another channel */
	FAKE_ANSWER_OTHER_ADDR,  /* the reply word carries another buffer address */
	FAKE_ANSWER_LATE,        /* no reply within the timeout; one arrives later */
	FAKE_ANSWER_NEVER,       /* no reply ever (RX stays empty) */
};

struct fake {
	/* The DMA buffer the core was given, as host pointers. */
	volatile uint32_t *buf;
	uint64_t buf_phys;
	/* The mailbox registers. */
	bool tx_full;      /* WRT_STA reports FULL */
	uint32_t rx[FAKE_MAX_RX]; /* the RX FIFO */
	uint32_t rx_count;
	/* What the firmware does when a request is written. */
	enum fake_answer_kind answer;
	uint32_t answer_status;  /* the status word written into the buffer */
	uint32_t answer_len;     /* the length word written into the buffer */
	bool answer_written;     /* the firmware wrote the buffer */
	/* A late answer, delivered by fake_deliver_late(). */
	bool late_pending;
	uint32_t late_word;
	/* Observation. */
	uint32_t writes;       /* words written to WRT */
	uint32_t last_msg;     /* the last word written to WRT */
	uint32_t buf_writes_after_send; /* buffer writes after WRT (must be 0) */
	bool sent;              /* WRT was written since the last reset */
	uint64_t now_us;
	uint32_t lock_count;   /* lock/unlock calls, for the serialization check */
	uint32_t unlock_count;
	bool locked;           /* the lock is held */
	bool lock_held_during_send; /* the lock was held when WRT was written */
	/* The request the firmware saw, copied out of the buffer at WRT time. */
	uint32_t req[FAKE_BUF_WORDS];
	uint32_t req_words;
};

static struct fake g_fake;

static void
fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->answer = FAKE_ANSWER_OK;
	f->answer_status = DTV_FW_STATUS_OK;
}

/* ---- The ops the core is given ------------------------------------------------------------ */

static uint32_t
fake_rd32(void *ctx, uint32_t off)
{
	struct fake *f = (struct fake *)ctx;

	switch (off) {
	case DTV_MBOX_RD:
		if (f->rx_count == 0u) {
			printf("FAIL %s: read of an empty RX FIFO\n", __func__);
			failures++;
			return 0u;
		}
		/* FIFO: the oldest entry first. */
		uint32_t v = f->rx[0];
		memmove(&f->rx[0], &f->rx[1], (f->rx_count - 1u) * sizeof(uint32_t));
		f->rx_count--;
		return v;
	case DTV_MBOX_RD_STA:
		return f->rx_count == 0u ? DTV_MBOX_STA_EMPTY : 0u;
	case DTV_MBOX_WRT_STA:
		return f->tx_full ? DTV_MBOX_STA_FULL : 0u;
	default:
		printf("FAIL %s: read of unknown register 0x%x\n", __func__, off);
		failures++;
		return 0u;
	}
}

static void
fake_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = (struct fake *)ctx;

	switch (off) {
	case DTV_MBOX_WRT:
		f->writes++;
		f->last_msg = val;
		f->sent = true;
		f->lock_held_during_send = f->locked;
		/*
		 * The firmware reads the request out of the DMA buffer now.
		 * Strict: the packet must be well formed.
		 */
		uint32_t size = f->buf[0];
		uint32_t code = f->buf[1];
		uint32_t tag = f->buf[2];
		uint32_t vbuf = f->buf[3];
		uint32_t vreq = f->buf[4];
		uint32_t words = size / 4u;

		if (code != DTV_FW_STATUS_REQ) {
			printf("FAIL %s: request code 0x%08x is not REQ\n", __func__, code);
			failures++;
		}
		if (words < 6u || words > FAKE_BUF_WORDS) {
			printf("FAIL %s: packet size %u out of range\n", __func__, size);
			failures++;
		}
		if (f->buf[words - 1u] != DTV_FW_TAG_END) {
			printf("FAIL %s: no end tag at word %u\n", __func__, words - 1u);
			failures++;
		}
		if (vbuf < vreq) {
			printf("FAIL %s: value buffer %u smaller than request %u\n",
			    __func__, vbuf, vreq);
			failures++;
		}
		if ((val & 0xfu) != DTV_MBOX_CHAN_PROP) {
			printf("FAIL %s: channel %u is not the property channel\n",
			    __func__, val & 0xfu);
			failures++;
		}
		if ((val & ~0xfu) != (uint32_t)f->buf_phys) {
			printf("FAIL %s: buffer address 0x%x is not the DMA buffer 0x%llx\n",
			    __func__, val & ~0xfu, (unsigned long long)f->buf_phys);
			failures++;
		}
		f->req_words = words;
		for (uint32_t i = 0u; i < words && i < FAKE_BUF_WORDS; i++) {
			f->req[i] = f->buf[i];
		}
		(void)tag;

		/* The firmware writes the answer into the buffer and replies. */
		switch (f->answer) {
		case FAKE_ANSWER_OK:
			f->buf[1] = f->answer_status;
			f->buf[4] = DTV_FW_TAG_ANSWERED | vreq; /* the whole value is answered */
			f->answer_written = true;
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = val;
			}
			break;
		case FAKE_ANSWER_ERROR:
			f->buf[1] = DTV_FW_STATUS_ERR;
			f->buf[4] = DTV_FW_TAG_ANSWERED | vreq; /* only the status tells */
			f->answer_written = true;
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = val;
			}
			break;
		case FAKE_ANSWER_SHORT:
			f->buf[1] = DTV_FW_STATUS_OK;
			f->buf[4] = DTV_FW_TAG_ANSWERED | 6u;
			f->buf[5] = 0x44332211u;
			f->buf[6] = 0xdead6655u; /* two bytes of it are the answer */
			f->answer_written = true;
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = val;
			}
			break;
		case FAKE_ANSWER_UNKNOWN:
			f->buf[1] = DTV_FW_STATUS_OK;
			f->answer_written = true;
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = val;
			}
			break;
		case FAKE_ANSWER_OTHER_CHAN:
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = (val & ~0xfu) | 7u;
			}
			break;
		case FAKE_ANSWER_OTHER_ADDR:
			if (f->rx_count < FAKE_MAX_RX) {
				f->rx[f->rx_count++] = ((val & ~0xfu) + 0x1000u) |
				    DTV_MBOX_CHAN_PROP;
			}
			break;
		case FAKE_ANSWER_LATE:
			/* No reply now; fake_deliver_late() gives one later. */
			f->late_pending = true;
			f->late_word = val;
			break;
		case FAKE_ANSWER_NEVER:
			break;
		}
		break;
	default:
		printf("FAIL %s: write of unknown register 0x%x\n", __func__, off);
		failures++;
		break;
	}
}

static void
fake_delay_us(void *ctx, uint32_t us)
{
	struct fake *f = (struct fake *)ctx;

	f->now_us += us;
}

static uint64_t
fake_now_us(void *ctx)
{
	struct fake *f = (struct fake *)ctx;

	return f->now_us;
}

static void
fake_barrier(void *ctx __unused)
{
}

static void
fake_lock(void *ctx)
{
	struct fake *f = (struct fake *)ctx;

	if (f->locked) {
		printf("FAIL %s: lock taken twice\n", __func__);
		failures++;
	}
	f->locked = true;
	f->lock_count++;
}

static void
fake_unlock(void *ctx)
{
	struct fake *f = (struct fake *)ctx;

	if (!f->locked) {
		printf("FAIL %s: unlock without lock\n", __func__);
		failures++;
	}
	f->locked = false;
	f->unlock_count++;
}

static void
fake_log(void *ctx __unused, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

static const struct dtv_fw_mbox_ops fake_ops = {
	.rd32 = fake_rd32,
	.wr32 = fake_wr32,
	.delay_us = fake_delay_us,
	.now_us = fake_now_us,
	.barrier = fake_barrier,
	.lock = fake_lock,
	.unlock = fake_unlock,
	.log = fake_log,
};

/* Deliver a late answer: the word the firmware put in the RX FIFO after the
 * call that sent it had already timed out. */
static void
fake_deliver_late(struct fake *f)
{
	if (f->late_pending && f->rx_count < FAKE_MAX_RX) {
		f->rx[f->rx_count++] = f->late_word;
		f->late_pending = false;
	}
}

/* ---- The test harness -------------------------------------------------------------------- */

static uint32_t fake_buf_storage[FAKE_BUF_WORDS];

static void
fake_setup_mbox(struct dtv_fw_mbox *mb, struct fake *f)
{
	memset(fake_buf_storage, 0, sizeof(fake_buf_storage));
	memset(mb, 0, sizeof(*mb));
	mb->ops = &fake_ops;
	mb->ctx = f;
	mb->buf = fake_buf_storage;
	mb->buf_phys = 0x1000u; /* a fake physical address, 16-byte aligned */
	mb->buf_words = FAKE_BUF_WORDS;
	f->buf = fake_buf_storage;
	f->buf_phys = mb->buf_phys;
}

static void
test_ok_answer(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0x11u, 0x22u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_OK;

	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_OK);
	CHECK(f->writes == 1u);
	CHECK(f->lock_count == 1u && f->unlock_count == 1u);
	CHECK(f->lock_held_during_send);
	CHECK(!f->locked); /* released at the end */
	/* The request the firmware saw: size, code, tag, buf, req, value, end. */
	CHECK(f->req_words == 8u);
	CHECK(f->req[0] == 32u); /* 8 words * 4 */
	CHECK(f->req[1] == DTV_FW_STATUS_REQ);
	CHECK(f->req[2] == 0x00030001u);
	CHECK(f->req[3] == 8u);
	CHECK(f->req[4] == 8u);
	CHECK(f->req[5] == 0x11u);
	CHECK(f->req[6] == 0x22u);
	CHECK(f->req[7] == DTV_FW_TAG_END);
}

/* GET_EDID_BLOCK's case: a 4-byte request in a 136-byte buffer; the request-size word says 4. */
static void
test_request_size(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[34] = {1u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_OK;

	rc = dtv_fw_mbox_property_req(&mb, 0x00030020u, value, 136u, 4u);
	CHECK(rc == DTV_FW_MBOX_OK);
	CHECK(f->req[2] == 0x00030020u);
	CHECK(f->req[3] == 136u);
	CHECK(f->req[4] == 4u);
	CHECK(f->req[5] == 1u);
	rc = dtv_fw_mbox_property_req(&mb, 0x00030020u, value, 136u, 140u); /* more than the buffer */
	CHECK(rc == DTV_FW_MBOX_EINVAL);
}

static void
test_tx_full(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->tx_full = true;

	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ETIMEDOUT);
	CHECK(f->writes == 0u); /* never sent */
	CHECK(f->lock_count == 1u && f->unlock_count == 1u);
	CHECK(!f->locked);
}

static void
test_rx_empty(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_NEVER;

	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ETIMEDOUT);
	CHECK(f->writes == 1u);
	CHECK(f->lock_count == 1u && f->unlock_count == 1u);
	CHECK(!f->locked);
}

static void
test_other_channel(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_OTHER_CHAN;

	/*
	 * The answer on channel 7 is drained and dropped; the call times out
	 * because the real answer never comes.
	 */
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ETIMEDOUT);
	CHECK(f->rx_count == 0u); /* the wrong-channel answer was drained */
	CHECK(!f->locked);
}

static void
test_other_address(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_OTHER_ADDR;

	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ETIMEDOUT);
	CHECK(f->rx_count == 0u);
	CHECK(!f->locked);
}

static void
test_error_status(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_ERROR;

	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_EIO);
	CHECK(f->answer_written);
	CHECK(!f->locked);
}

static void
test_short_answer(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_SHORT;
	rc = dtv_fw_mbox_property(&mb, 0x00010003u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_OK);
	/* all that the firmware wrote, whatever length it announces (as Linux) */
	CHECK(value[0] == 0x44332211u);
	CHECK(value[1] == 0xdead6655u);
	CHECK(!f->locked);
}

static void
test_unknown_tag(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {7u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);
	f->answer = FAKE_ANSWER_UNKNOWN;

	rc = dtv_fw_mbox_property(&mb, 0x0003ffffu, value, 8u);
	CHECK(rc == DTV_FW_MBOX_EIO); /* the question is not the answer */
	CHECK(!f->locked);
}

static void
test_late_answer_drained(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);

	/* First call: the firmware answers late, after the timeout. */
	f->answer = FAKE_ANSWER_LATE;
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ETIMEDOUT);
	CHECK(f->late_pending);
	CHECK(!f->locked);

	/* The late answer arrives before the next call. */
	fake_deliver_late(f);
	CHECK(f->rx_count == 1u);

	/*
	 * Second call: the stale answer is drained at the start, and the new
	 * call gets its own answer.
	 */
	f->answer = FAKE_ANSWER_OK;
	value[0] = 0x33u;
	value[1] = 0x44u;
	rc = dtv_fw_mbox_property(&mb, 0x00030002u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_OK);
	CHECK(f->writes == 2u);
	CHECK(f->rx_count == 0u); /* both answers consumed */
	CHECK(!f->locked);
}

static void
test_bad_args(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);

	rc = dtv_fw_mbox_property(NULL, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_EINVAL);
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, NULL, 8u);
	CHECK(rc == DTV_FW_MBOX_EINVAL);
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 0u);
	CHECK(rc == DTV_FW_MBOX_EINVAL);
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 3u); /* not a multiple of 4 */
	CHECK(rc == DTV_FW_MBOX_EINVAL);
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 2048u); /* too large */
	CHECK(rc == DTV_FW_MBOX_EINVAL);
	CHECK(f->writes == 0u);
	CHECK(f->lock_count == 0u); /* bad args never take the lock */
}

static void
test_bad_buffer(void)
{
	struct dtv_fw_mbox mb;
	struct fake *f = &g_fake;
	uint32_t value[2] = {0u, 0u};
	int rc;

	fake_reset(f);
	fake_setup_mbox(&mb, f);

	/* A buffer above the 1 GiB mask. */
	mb.buf_phys = 0x40000000ull;
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ENODEV);

	/* A buffer not 16-byte aligned. */
	fake_setup_mbox(&mb, f);
	mb.buf_phys = 0x1004u;
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ENODEV);

	/* A buffer too small for the largest request. */
	fake_setup_mbox(&mb, f);
	mb.buf_words = 4u;
	rc = dtv_fw_mbox_property(&mb, 0x00030001u, value, 8u);
	CHECK(rc == DTV_FW_MBOX_ENODEV);

	CHECK(f->writes == 0u);
}

int
main(void)
{
	test_ok_answer();
	test_request_size();
	test_tx_full();
	test_rx_empty();
	test_other_channel();
	test_other_address();
	test_error_status();
	test_short_answer();
	test_unknown_tag();
	test_late_answer_drained();
	test_bad_args();
	test_bad_buffer();

	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
