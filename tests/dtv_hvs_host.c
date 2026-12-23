/*
 * A fake HVS (the BCM2712's display compositor) and its display-list memory, for a test of the
 * core kexts/DtvGraphics/dtv_hvs.c on the host.  Built and run by tests/test_dtv_hvs.py, which
 * compiles this file with dtv_hvs.c under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what would be a bug in the driver -- a
 * write to any register but a channel's LPTRS (and, in the scenarios of a picture with bars, the
 * background bit of its CTRL1), a write to a word of the list memory that a list of the
 * firmware's reaches or that a list of ours the HVS runs or has armed is made of (a scaled one,
 * or one of the ring's), an address out of the block or unaligned, a log that grows past what a
 * boot may carry.
 *
 * The firmware's list is not invented here: its words are those Pectin writes for such a plane
 * (Pectin 3c57ff2, MIT, drivers/display/hdmi_kms_bcm2712.cpp:459-476), and the check the fake
 * makes of a plane is Pectin's walk (display_bcm2712.cpp:2995-3012).  The expected decodings in
 * the scenarios are worked out from those literals by hand, never from the core's own macros.
 *
 * The HVS is modelled as Pectin describes it (display_bcm2712.cpp:2563-2571): the list pointer
 * register LPTRS is the writable head; at the start of each frame the HVS latches it into DL
 * and runs that list; the frame counter FRCNT steps once a frame.  Every check prints one line
 * on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_hvs.c"

/* The fake's register file: the whole block of the DTS, 0x1a000 bytes. */
#define F_BLOCK (DTV_HVS_LEN / 4u)
#define F_LOG_SIZE (32u * 1024u)
#define F_LOG_LINES 128u
#define F_WRITES 256u
#define F_FRAME_MS 16u	   /* a frame every 16 ms of fake time: 60 Hz */
#define F_FRAME_MASK 0x3fu /* FRCNT is six bits */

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

/* ---- The firmware's list, from Pectin's literals --------------------------------------------- */

/*
 * The words Pectin writes for a list of one linear, unscaled RGBA8888 plane on the C0 layout
 * (hdmi_kms_bcm2712.cpp:459-476), for a 1920x1080 output whose pixels are at 0x3f400000 with a
 * pitch of 7680: the frame the bootloader sets (docs/facts.md).
 *
 * A list is ten words.  Word 0 says NEXT = 9, which counts the plane's eight words and its own
 * END word (hvs_plane.hpp:102-105, finish(): the END word is appended, then NEXT is set to the
 * size).  The HVS resumes at the word NEXT names and reads it as the next plane's control, so
 * the list's END word stands there too (hdmi_kms_bcm2712.cpp:474-475: "plane END", "list END").
 */
#define FW_W 1919u
#define FW_H 1079u
#define FW_ADDR 0x3f400000ull
#define FW_PITCH 7680u
#define FW_END 0x80000000u
#define FW_WORDS 10u /* the whole list: see above */

static const uint32_t kFirmwareList[FW_WORDS] = {
    0x4900c007u,		  /* VALID | NEXT=9 | UNITY | ORDERRGBA=2 | RGBA8888 */
    0u,				  /* x=0, y=0 */
    0x4000fff0u,		  /* ALPHA_MODE_FIXED | ALPHA=0xfff */
    (FW_H << 16) | FW_W,	  /* the size */
    0xc0c0c0c0u,		  /* the context */
    (0u << 16) | (1u << 10) | 0u, /* UPM base 0, handle 1, address bits 39:32 */
    (uint32_t)FW_ADDR,		  /* the address's bits 31:0 */
    FW_PITCH & 0x1ffffu,	  /* the pitch */
    FW_END,			  /* word 8: the plane's END word, which NEXT counts */
    FW_END,			  /* word 9: the list's END word, where the HVS resumes */
};

/* Where the firmware's list sits in the list memory: a word index of the fake's choosing. */
#define FW_SLOT 0x40u
#define FW_FREE (FW_SLOT + FW_WORDS) /* the first word no list of the firmware's reaches */

/* ---- The fake ------------------------------------------------------------------------------- */

struct fake {
	uint32_t regs[F_BLOCK];
	bool present; /* false: every read answers 0xffffffff, as an absent block does */

	/*
	 * The channels, as the HVS keeps them.  LPTRS is what was last written; at a frame start it
	 * is latched into DL -- unless a scenario took latching away (never_latches), or lets
	 * only a few more frame starts latch (latches_left).
	 */
	uint32_t frcnt[DTV_HVS_CHANNELS];
	bool running[DTV_HVS_CHANNELS]; /* false: the channel is disabled, its counter still */
	bool never_latches;		/* LPTRS is written, and never taken */
	uint32_t latches_left;		/* how many more frame starts latch, then none */

	/*
	 * Two hooks, for what the real HVS does between two of the core's readings.  Each
	 * fires on the n-th read of a channel 0 register, then disarms (0: never).
	 */
	uint32_t dl_reads;	   /* how many times DL of channel 0 was read */
	uint32_t move_dl_on_read;  /* n: on the n-th read of DL, another list is latched first */
	uint32_t move_dl_to;	   /* ... to this list */
	bool frame_on_lptrs_write; /* a frame starts just before a write of LPTRS lands */

	/*
	 * Two hooks more, for the ring (0: never).  A frame starts just AFTER the n-th read of
	 * LPTRS or DL of channel frame_ch: between two of the core's readings, whichever it reads
	 * first, as a frame that starts between them would.  And a read of the word bad_word of the
	 * list memory answers another value than the one written.
	 */
	uint32_t frame_ch;	   /* the channel whose head registers are watched */
	uint32_t head_reads;	   /* the reads of its LPTRS or DL since the hook was armed */
	uint32_t frame_after_read; /* n: a frame starts just after the n-th of them */
	uint32_t bad_word;	   /* a read of this word of the list memory differs */

	/* The words of the list memory that are the firmware's, [fw_first, fw_end): the fake
	 * is told them when it is set up, and a write to one of them fails the test. */
	uint32_t fw_first, fw_end;
	uint32_t fw2_first, fw2_end; /* a second extent a scenario adds; empty by default */
	bool bars_allowed;	     /* the background bit of CTRL1 may be written */

	/* The writes, in order: what the driver did. */
	struct {
		uint32_t off, val;
	} writes[F_WRITES];
	uint32_t nwrites;

	uint32_t now_ms;
	uint32_t next_frame_ms; /* when the next frame starts */
	uint32_t delays;	/* the delay_ms calls */
	uint32_t slept_ms;	/* the milliseconds slept in all */

	char log[F_LOG_SIZE];
	uint32_t log_lines;
	char *log_line[F_LOG_LINES];
};

/* The register of each channel, by the layout the fake was given. */
static uint32_t f_ctrl(const struct fake *f, uint32_t channel)
{
	return ctrl_of(f->regs[DTV_HVS_VERSION / 4u], channel);
}

static uint32_t f_lptrs(const struct fake *f, uint32_t channel)
{
	return lptrs_of(f->regs[DTV_HVS_VERSION / 4u], channel);
}

static uint32_t f_dl(const struct fake *f, uint32_t channel)
{
	return dl_of(f->regs[DTV_HVS_VERSION / 4u], channel);
}

static uint32_t f_status(const struct fake *f, uint32_t channel)
{
	return status_of(f->regs[DTV_HVS_VERSION / 4u], channel);
}

/* The word of a channel's STATUS as the fake composes it: MODE and FRCNT. */
#define F_MODE_RUN (2u << 13)

static uint32_t f_status_word(const struct fake *f, uint32_t channel)
{
	return (f->running[channel] ? F_MODE_RUN : 0u) |
	       ((f->frcnt[channel] & F_FRAME_MASK) << DTV_HVS_STATUS_FRCNT_SHIFT);
}

static uint32_t lptrs_word(const struct fake *f, uint32_t channel)
{
	return f->regs[f_lptrs(f, channel) / 4u] & DTV_HVS_LIST_MASK;
}

/* One frame start: the head is latched, the counter steps (P/: 2569-2570). */
static void f_frame(struct fake *f)
{
	uint32_t channel;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (!f->running[channel]) {
			continue;
		}
		/* A frame start latches the head unless the scenario took latching away: with
		 * never_latches nothing is ever taken; with latches_left set to n, n more frame
		 * starts latch and then none does. */
		if (!f->never_latches && f->latches_left != 0u) {
			f->regs[f_dl(f, channel) / 4u] = lptrs_word(f, channel);
		}
		if (f->latches_left != 0u) {
			f->latches_left--;
		}
		f->frcnt[channel] = (f->frcnt[channel] + 1u) & F_FRAME_MASK;
	}
}

static uint32_t f_rd32(void *ctx, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t channel;

	if (off >= DTV_HVS_LEN || (off & 3u) != 0u) {
		printf("FAIL %s:%d: read at 0x%x: out of the block, or unaligned\n", __func__,
		       __LINE__, off);
		failures++;
		return 0xffffffffu;
	}
	if (!f->present) {
		return 0xffffffffu; /* an absent block reads as ones */
	}
	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (off == f_status(f, channel)) {
			return f_status_word(f, channel); /* composed: it lives in the fake */
		}
	}
	/* The hooks: the firmware's doing, between two of the core's readings. */
	if (off == f_dl(f, 0u)) {
		f->dl_reads++;
		if (f->move_dl_on_read != 0u && f->dl_reads == f->move_dl_on_read) {
			f->regs[f_dl(f, 0u) / 4u] = f->move_dl_to;
			f->move_dl_on_read = 0u; /* once */
		}
	}
	if (off == dlist_of(f->bad_word) && f->bad_word != 0u) {
		return f->regs[off / 4u] ^ 0x10000u; /* written, and not read back */
	}
	if (f->frame_after_read != 0u &&
	    (off == f_dl(f, f->frame_ch) || off == f_lptrs(f, f->frame_ch))) {
		uint32_t val = f->regs[off / 4u]; /* read before the frame starts */

		f->head_reads++;
		if (f->head_reads == f->frame_after_read) {
			f_frame(f);
			f->frame_after_read = 0u; /* once */
		}
		return val;
	}
	return f->regs[off / 4u];
}

/* What the firmware has latched or armed on a channel: the fake keeps its own record of
 * which words of the list memory are the firmware's, so that the check of a write does not
 * depend on the walk the core under test uses. */
static bool f_firmware_word(const struct fake *f, uint32_t word)
{
	return (word >= f->fw_first && word < f->fw_end) ||
	       (word >= f->fw2_first && word < f->fw2_end);
}

/* A word of a list of ours that a channel runs or has armed: a scaled one (at most 19 words from
 * 0x630 or 0x660), or one of the ring's (10 words from 0x6a0, 0x6b0 or 0x6c0).  The HVS may be
 * reading it. */
static bool f_ours_word_in_use(const struct fake *f, uint32_t word)
{
	static const uint32_t starts[5] = {0x630u, 0x660u, 0x6a0u, 0x6b0u, 0x6c0u};
	uint32_t channel, h, i;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		uint32_t heads[2] = {f->regs[f_dl(f, channel) / 4u] & DTV_HVS_LIST_MASK,
				     lptrs_word(f, channel)};

		for (h = 0u; h < 2u; h++) {
			for (i = 0u; i < 5u; i++) {
				if (heads[h] == starts[i] && word >= heads[h] &&
				    word < heads[h] + (i < 2u ? 19u : 10u)) {
					return true;
				}
			}
		}
	}
	return false;
}

/* What the driver may write: a channel's LPTRS alone, and a word of the list memory that no
 * list of the firmware's reaches.  Anything else is a bug, and fails the test. */
static bool f_write_allowed(const struct fake *f, uint32_t off, uint32_t val)
{
	uint32_t channel;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (off == f_lptrs(f, channel)) {
			return (val & ~DTV_HVS_LIST_MASK) == 0u;
		}
		if (f->bars_allowed && off == f_ctrl(f, channel) + 4u) {
			return (val ^ f->regs[off / 4u]) == 0x100u; /* bit 8, and no other */
		}
	}
	if (off < DTV_HVS_DLIST || off >= DTV_HVS_LEN || (off & 3u) != 0u) {
		return false;
	}
	return !f_firmware_word(f, (off - DTV_HVS_DLIST) / 4u) &&
	       !f_ours_word_in_use(f, (off - DTV_HVS_DLIST) / 4u);
}

static void f_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;

	if (off >= DTV_HVS_LEN || (off & 3u) != 0u) {
		printf("FAIL %s:%d: write at 0x%x: out of the block, or unaligned\n", __func__,
		       __LINE__, off);
		failures++;
		return;
	}
	if (!f->present) {
		return; /* nothing there to write */
	}
	/* A hook: a frame starts just before the write lands -- after whatever the core
	 * read to compose it. */
	if (off == f_lptrs(f, 0u) && f->frame_on_lptrs_write) {
		f_frame(f);
	}
	if (!f_write_allowed(f, off, val)) {
		printf("FAIL %s:%d: write 0x%x at 0x%x: not a channel's LPTRS, nor a free "
		       "word of the list memory\n",
		       __func__, __LINE__, val, off);
		failures++;
		return;
	}
	if (f->nwrites < F_WRITES) {
		f->writes[f->nwrites].off = off;
		f->writes[f->nwrites].val = val;
		f->nwrites++;
	}
	f->regs[off / 4u] = val;
}

/* Sleep: the fake time advances, and a frame starts every 16 ms of it. */
static void f_delay_ms(void *ctx, uint32_t ms)
{
	struct fake *f = ctx;

	f->delays++;
	f->slept_ms += ms;
	f->now_ms += ms;
	while (f->now_ms >= f->next_frame_ms) {
		f_frame(f);
		f->next_frame_ms += F_FRAME_MS;
	}
}

static uint32_t f_now_ms(void *ctx)
{
	return ((struct fake *)ctx)->now_ms;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (f->log_lines >= F_LOG_LINES) {
		printf("FAIL %s:%d: %u log lines: a boot would be flooded\n", __func__, __LINE__,
		       f->log_lines);
		failures++;
		f->log_lines = 0; /* say it once per batch */
		return;
	}
	if (at + 512u >= F_LOG_SIZE) {
		printf("FAIL %s:%d: the log grew past %u bytes\n", __func__, __LINE__, F_LOG_SIZE);
		failures++;
		return;
	}
	f->log_line[f->log_lines] = f->log + at;
	va_start(ap, fmt);
	vsnprintf(f->log + at, 480u, fmt, ap);
	va_end(ap);
	f->log_lines++;
}

static const struct dtv_hvs_ops kOps = {f_rd32, f_wr32, f_delay_ms, f_now_ms, f_log};

/* ---- Set-up and helpers --------------------------------------------------------------------- */

/*
 * A new fake of the given layout.  The firmware's list sits at FW_SLOT and channel 0 runs it:
 * HDMI0 is channel 0 on BCM2712 (P/ display_bcm2712.cpp:2040).  The counter starts at 37.
 */
#define F_FRCNT0 37u

static void fake_reset(struct fake *f, uint32_t id)
{
	uint32_t i;

	memset(f, 0, sizeof(*f));
	f->present = true;
	f->regs[DTV_HVS_VERSION / 4u] = id;
	f->latches_left = 0xffffffffu; /* every frame start latches, unless a scene says else */
	/* The firmware's list, as the bootloader leaves it. */
	for (i = 0u; i < FW_WORDS; i++) {
		f->regs[(DTV_HVS_DLIST + (FW_SLOT + i) * 4u) / 4u] = kFirmwareList[i];
	}
	f->fw_first = FW_SLOT;
	f->fw_end = FW_FREE;
	/* Channel 0: enabled, running the list, 1920x1080. */
	f->regs[f_ctrl(f, 0) / 4u] = DTV_HVS_CTRL_ENB | (FW_W << 16) | FW_H;
	f->regs[f_lptrs(f, 0) / 4u] = FW_SLOT;
	f->regs[f_dl(f, 0) / 4u] = FW_SLOT;
	f->running[0] = true;
	f->frcnt[0] = F_FRCNT0;
	f->now_ms = 1000u;
	f->next_frame_ms = f->now_ms + F_FRAME_MS;
}

/* A word of the list memory. */
static uint32_t dl_word(const struct fake *f, uint32_t word)
{
	return f->regs[(DTV_HVS_DLIST + word * 4u) / 4u];
}

static void set_dl_word(struct fake *f, uint32_t word, uint32_t val)
{
	f->regs[(DTV_HVS_DLIST + word * 4u) / 4u] = val;
}

/* What a channel has armed (LPTRS) and what it runs (DL). */
static uint32_t armed(const struct fake *f, uint32_t channel)
{
	return lptrs_word(f, channel);
}

static uint32_t latched(const struct fake *f, uint32_t channel)
{
	return f->regs[f_dl(f, channel) / 4u] & DTV_HVS_LIST_MASK;
}

/* That the log holds a text. */
static bool log_has(const struct fake *f, const char *needle)
{
	return strstr(f->log, needle) != NULL;
}

/* That the log holds a text in what was logged since offset `from`: a line is checked on its
 * own, and cannot be found by matching an earlier one. */
static bool log_after(const struct fake *f, size_t from, const char *needle)
{
	return from <= strlen(f->log) && strstr(f->log + from, needle) != NULL;
}

/*
 * That the firmware's list did not move, word for word.  The reference is the list as it stood
 * just before what is being checked, kept by keep_firmware_list(): a scenario may alter a word
 * on purpose (an odd format, a missing END word), and the list must then still be left alone.
 */
static uint32_t g_firmware_kept[FW_WORDS];
static uint32_t g_firmware_kept_from;

static void keep_firmware_list(const struct fake *f)
{
	uint32_t i;

	for (i = 0u; i < FW_WORDS; i++) {
		g_firmware_kept[i] = dl_word(f, f->fw_first + i);
	}
	g_firmware_kept_from = f->fw_first;
}

static void check_firmware_untouched(const struct fake *f)
{
	uint32_t i;

	for (i = 0u; i < FW_WORDS; i++) {
		CHECK(dl_word(f, g_firmware_kept_from + i) == g_firmware_kept[i]);
	}
}

/* How many of the writes went to a channel's LPTRS, and to which values. */
static uint32_t lptrs_writes(const struct fake *f, uint32_t values[8], uint32_t channel)
{
	uint32_t n = 0u;
	uint32_t i;

	for (i = 0u; i < f->nwrites && n < 8u; i++) {
		if (f->writes[i].off == f_lptrs(f, channel)) {
			values[n] = f->writes[i].val;
			n++;
		}
	}
	return n;
}

/* ---- The scenarios: identify and snapshot ---------------------------------------------------- */

static struct fake g; /* the one fake: the ops take its address, the checks read it */

static void test_identify(void)
{
	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(dtv_hvs_identify(&kOps, &g) == DTV_HVS_ID_C0);
	fake_reset(&g, DTV_HVS_ID_D0);
	CHECK(dtv_hvs_identify(&kOps, &g) == DTV_HVS_ID_D0);
	/* Neither layout: nothing is to be believed of the channel registers. */
	fake_reset(&g, 0x52u);
	CHECK(dtv_hvs_identify(&kOps, &g) == 0u);
	fake_reset(&g, 0x53u);
	g.regs[DTV_HVS_VERSION / 4u] = 0xffffff00u; /* no identifier at all */
	CHECK(dtv_hvs_identify(&kOps, &g) == 0u);
	g.present = false;
	CHECK(dtv_hvs_identify(&kOps, &g) == 0u);
	CHECK(g.nwrites == 0u);
}

static void test_snapshot_decodes_pectins_words(void)
{
	struct dtv_hvs_snapshot s = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	/* The channel.  The counter was 37; a frame may have started since, so it is 37 or
	 * 38, never anything else: nothing was slept. */
	CHECK(s.ch.enabled);
	CHECK(s.ch.readable);
	CHECK(s.ch.mode == 2u); /* running */
	CHECK(s.ch.frcnt == 37u || s.ch.frcnt == 38u);
	CHECK(s.ch.list == FW_SLOT);
	CHECK(s.ch.head == FW_SLOT);
	CHECK(s.ch.width == 1920u);
	CHECK(s.ch.height == 1080u);
	CHECK((s.ch.ctrl & DTV_HVS_CTRL_ENB) != 0u);
	/* The plane, worked out from Pectin's eight words by hand:
	 *   0x4900c007: VALID (30), NEXT = 9 (bits 29:24), UNITY (15), format 7;
	 *   word 3 = 1079 << 16 | 1919: 1080 high, 1920 wide;
	 *   word 5 = 1 << 10: the address's high byte is 0, and the UPM handle is kept;
	 *   word 6 = 0x3f400000; word 7 = 7680. */
	CHECK(s.plane.ok);
	CHECK(s.plane.control == 0x4900c007u);
	CHECK(s.plane.next == 9u); /* the eight words, and the plane's END word */
	CHECK(s.plane.x == 0u && s.plane.y == 0u);
	CHECK(s.plane.width == 1920u);
	CHECK(s.plane.height == 1080u);
	CHECK(s.plane.pointer0 == 0x400u);
	CHECK(s.plane.pointer1 == 0x3f400000u);
	CHECK(s.plane.pitch == 7680u);
	CHECK(s.plane.address == 0x3f400000ull);
	CHECK(g.nwrites == 0u);
}

/* Pectin's word for the D0 layout carries the fixed-alpha bits (3 << 18), and both layouts
 * carry ORDERRGBA (2 << 16): a decoder that demanded every other bit clear would refuse every
 * real plane.  The address is 40 bits, split over words 5 and 6. */
static void test_snapshot_pectins_d0_word_and_a_wide_address(void)
{
	struct dtv_hvs_snapshot s = {};

	fake_reset(&g, DTV_HVS_ID_D0);
	set_dl_word(&g, FW_SLOT + 0u, 0x490cc007u);
	set_dl_word(&g, FW_SLOT + 3u, (1439u << 16) | 2559u);
	set_dl_word(&g, FW_SLOT + 5u, (256u << 16) | (2u << 10) | 0x12u);
	set_dl_word(&g, FW_SLOT + 6u, 0xabc00000u);
	set_dl_word(&g, FW_SLOT + 7u, 10240u);
	/* The registers move with the layout: channel 0 is at 0x100, not 0x30. */
	g.regs[f_ctrl(&g, 0) / 4u] = DTV_HVS_CTRL_ENB | (2559u << 16) | 1439u;
	g.regs[f_lptrs(&g, 0) / 4u] = FW_SLOT;
	g.regs[f_dl(&g, 0) / 4u] = FW_SLOT;
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_D0, 0u));
	CHECK(s.plane.ok);
	CHECK(s.plane.control == 0x490cc007u);
	CHECK(s.plane.width == 2560u);
	CHECK(s.plane.height == 1440u);
	CHECK(s.plane.pitch == 10240u);
	CHECK(s.plane.address == 0x12abc00000ull);
	CHECK(s.ch.width == 2560u && s.ch.height == 1440u);
	/* Read through the C0 offsets, the same registers are not there. */
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.ch.enabled);
}

static void test_snapshot_a_disabled_channel(void)
{
	struct dtv_hvs_snapshot s = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.regs[f_ctrl(&g, 0) / 4u] = 0u; /* ENB off, as the firmware leaves an unused output */
	g.running[0] = false;
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.ch.enabled);
	CHECK(s.ch.readable); /* the registers answered: the channel is merely off */
	CHECK(s.ch.mode == 0u);
	CHECK(s.ch.width == 0u && s.ch.height == 0u);
	CHECK(!s.plane.ok); /* and its list is not decoded */
	/* The other channels, which the firmware never ran. */
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 1u));
	CHECK(!s.ch.enabled);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 2u));
	CHECK(!s.ch.enabled);
	CHECK(g.nwrites == 0u);
}

static void test_snapshot_refuses_what_it_must(void)
{
	struct dtv_hvs_snapshot s = {};
	uint32_t saved[9];
	uint32_t i;

	for (i = 0u; i < 9u; i++) {
		saved[i] = kFirmwareList[i];
	}
	(void)saved;

	/* A plane of another pixel format: the low five bits of word 0. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x4900c004u);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	/* A scaled plane: UNITY clear.  0x4900c007 without bit 15 (0x8000) is 0x49004007:
	 * the decoder must refuse it, since the words that follow are not a linear plane's. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x49004007u);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	/* A tiled or sandboxed buffer: the address mode is not 0. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x4910c007u);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	/* Not a plane at all: an END word, or a word without VALID. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, FW_END);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x0900c007u);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	/* No channel of that number. */
	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(!dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, DTV_HVS_CHANNELS));
	CHECK(g.nwrites == 0u);
}

/*
 * A channel that is on, running an empty list: its first word is a bare END word, and no
 * plane is decoded.  The channel is still read whole -- enabled, its size, its counter -- so
 * that the log can say what it found; only the plane is absent.  (A list that moves under the
 * read is the scenario test_snapshot_a_list_that_moved_under_the_read, below.)
 */
static void test_snapshot_an_empty_list(void)
{
	struct dtv_hvs_snapshot s = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 0x20u, FW_END);
	g.regs[f_dl(&g, 0) / 4u] = FW_SLOT + 0x20u;
	g.regs[f_lptrs(&g, 0) / 4u] = FW_SLOT + 0x20u;
	g.fw2_first = FW_SLOT + 0x20u;
	g.fw2_end = FW_SLOT + 0x21u;
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(s.ch.enabled);
	CHECK(s.ch.readable);
	CHECK(s.ch.width == 1920u && s.ch.height == 1080u);
	CHECK(s.ch.list == FW_SLOT + 0x20u);
	CHECK(!s.plane.ok);
	CHECK(s.plane.control == FW_END); /* the word that was judged, for the log */
	CHECK(g.nwrites == 0u);
}

/* ---- The scenarios: the free region --------------------------------------------------------- */

/*
 * The rule, Pectin's (display_bcm2712.cpp:2995-3012): from a list's first word, step by each
 * plane's NEXT; the first word that is a terminator (END set, or VALID clear) ends the list.
 * That word is the firmware's still, for the HVS reads it; the first free word follows it.
 */
static void test_free_word_after_the_firmware_list(void)
{
	uint32_t free_word = 0xffffu;

	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	/* Ten words at 0x40: the list's END word is 0x49, so 0x4a is the first free one. */
	CHECK(free_word == 0x4au);
	CHECK(free_word == FW_FREE);
	CHECK(g.nwrites == 0u); /* a walk writes nothing */

	/* The D0 layout: the registers move, the list memory does not. */
	fake_reset(&g, DTV_HVS_ID_D0);
	g.regs[f_ctrl(&g, 0) / 4u] = DTV_HVS_CTRL_ENB | (FW_W << 16) | FW_H;
	g.regs[f_lptrs(&g, 0) / 4u] = FW_SLOT;
	g.regs[f_dl(&g, 0) / 4u] = FW_SLOT;
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_D0));
	CHECK(free_word == FW_FREE);
	CHECK(g.nwrites == 0u);
}

/* Every list of every channel counts: the one it runs (DL), the one it has armed (LPTRS),
 * and those of the other channels.  The free region begins after the one that ends last. */
static void test_free_word_is_past_every_list(void)
{
	uint32_t free_word = 0xffffu;

	fake_reset(&g, DTV_HVS_ID_C0);
	/* A list of the same ten words, armed on channel 0 for the next frame, further on. */
	set_dl_word(&g, 0x180u, 0x4900c007u);
	set_dl_word(&g, 0x180u + 8u, FW_END);
	set_dl_word(&g, 0x180u + 9u, FW_END);
	g.regs[f_lptrs(&g, 0) / 4u] = 0x180u;
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == 0x180u + FW_WORDS);

	/* A list on channel 2, which the firmware runs for its own reasons. */
	set_dl_word(&g, 0x300u, 0x4900c007u);
	set_dl_word(&g, 0x300u + 8u, FW_END);
	set_dl_word(&g, 0x300u + 9u, FW_END);
	g.regs[f_dl(&g, 2) / 4u] = 0x300u;
	g.regs[f_lptrs(&g, 2) / 4u] = 0x300u;
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == 0x300u + FW_WORDS);

	/* A list nearer than the furthest does not move the answer. */
	set_dl_word(&g, 0x200u, 0x4900c007u);
	set_dl_word(&g, 0x200u + 8u, FW_END);
	set_dl_word(&g, 0x200u + 9u, FW_END);
	g.regs[f_dl(&g, 1) / 4u] = 0x200u;
	g.regs[f_lptrs(&g, 1) / 4u] = 0x200u;
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == 0x300u + FW_WORDS);
	CHECK(g.nwrites == 0u);
}

/* A list of two planes: the walk follows each plane's NEXT, whatever its length.  A cursor
 * plane Pectin composes over a desktop is scaled, and longer (hvs_plane.hpp: a scaled plane
 * has a second size before its pointers); the walk does not decode it, it steps over it. */
static void test_free_word_walks_each_plane(void)
{
	uint32_t free_word = 0xffffu;

	/* The second plane is the same nine (eight words and its END word): 0x49, 0x50. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 9u, 0x490cc007u);
	set_dl_word(&g, FW_SLOT + 9u + 8u, FW_END);
	set_dl_word(&g, FW_SLOT + 9u + 9u, FW_END);
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == FW_SLOT + 19u);

	/* A plane of 18 words, the longest Pectin composes (hvs_plane.hpp: Plane::limit).
	 * Its word 0 is 0x4900c007 with NEXT = 18: 0x49 is 0x40 | 9 in the top byte, so
	 * 0x40 | 18 is 0x52.  NEXT counts the plane's own END word, so the plane is its words
	 * 0 to 17, word 17 being that END word; the list's END word is word 18, and the walk
	 * ends there. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 9u, 0x5200c007u);
	set_dl_word(&g, FW_SLOT + 9u + 17u, FW_END); /* the plane's END word */
	set_dl_word(&g, FW_SLOT + 9u + 18u, FW_END); /* the list's END word */
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == FW_SLOT + 9u + 19u); /* after the list's END word */
}

/* A word without VALID ends a list too, for Pectin's walk: untouched list memory reads zero,
 * and a zero word is where a list of the firmware's runs out into free memory. */
static void test_free_word_a_zero_word_ends_a_list(void)
{
	uint32_t free_word = 0xffffu;

	fake_reset(&g, DTV_HVS_ID_C0);
	/* The list's END word is replaced by a zero: the plane's own END word is still at
	 * word 8, and word 9 -- where the HVS resumes -- reads zero. */
	set_dl_word(&g, FW_SLOT + 9u, 0u);
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == FW_SLOT + FW_WORDS);
}

/* A list that does not end where it should makes everything after it unknown: the free
 * region is not known, and the answer is false. */
static void test_free_word_is_unknown_when_a_list_does_not_end(void)
{
	uint32_t free_word = 0xffffu;

	/* The list's END word is another plane instead, and that one's is too: the walk
	 * follows NEXT for DTV_HVS_WALK_PLANES planes and never finds a terminator.  (A
	 * single extra plane followed by zero would be a list that ends, as the HVS reads it:
	 * a zero word terminates as well.) */
	fake_reset(&g, DTV_HVS_ID_C0);
	for (uint32_t i = 1u; i <= DTV_HVS_WALK_PLANES + 1u; i++) {
		set_dl_word(&g, FW_SLOT + 9u * i, 0x4900c007u);
	}
	CHECK(!dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));

	/* A plane whose NEXT is zero: the walk would not move.  (NEXT below 8 cannot be a
	 * linear plane; the walk refuses it all the same.) */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x4000c007u);
	CHECK(!dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));

	/* A plane that runs off the end of the list memory: NEXT carries it past word 4095. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.regs[f_dl(&g, 0) / 4u] = 0xffau;
	g.regs[f_lptrs(&g, 0) / 4u] = 0xffau;
	g.fw_first = 0xffau;
	g.fw_end = DTV_HVS_DLIST_WORDS;
	set_dl_word(&g, 0xffau, 0x4900c007u);
	CHECK(!dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));

	/* A list that loops: planes of one word, each pointing at the next, never a
	 * terminator.  The walk gives up after DTV_HVS_WALK_PLANES planes. */
	fake_reset(&g, DTV_HVS_ID_C0);
	for (uint32_t i = 0u; i < 24u; i++) {
		set_dl_word(&g, FW_SLOT + i, (1u << 24) | 0x4000c007u);
	}
	CHECK(!dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));

	/* A list address out of the list memory cannot be: the mask keeps it to 12 bits.  But
	 * a list whose first word is past the end of the memory is refused by the walk. */
	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(!walk_list(&free_word, &kOps, &g, DTV_HVS_DLIST_WORDS));
	CHECK(g.nwrites == 0u);
}

/* The copy needs ten words.  A list of the firmware's that ends too near the end of the list
 * memory leaves no room: the answer is false, and nothing may be written. */
static void test_free_word_no_room_for_a_copy(void)
{
	uint32_t free_word = 0xffffu;

	/* The list ends at word 4095: no word is free after it. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.regs[f_dl(&g, 0) / 4u] = DTV_HVS_DLIST_WORDS - FW_WORDS;
	g.regs[f_lptrs(&g, 0) / 4u] = DTV_HVS_DLIST_WORDS - FW_WORDS;
	g.fw_first = DTV_HVS_DLIST_WORDS - FW_WORDS;
	g.fw_end = DTV_HVS_DLIST_WORDS;
	for (uint32_t i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, DTV_HVS_DLIST_WORDS - FW_WORDS + i, kFirmwareList[i]);
	}
	CHECK(!dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));

	/* Ten words free at the end: exactly room for one copy.  The list ends at word
	 * 4085, so the copy is words 4086 to 4095, the last of the list memory. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.regs[f_dl(&g, 0) / 4u] = DTV_HVS_DLIST_WORDS - FW_WORDS - FW_WORDS;
	g.regs[f_lptrs(&g, 0) / 4u] = DTV_HVS_DLIST_WORDS - FW_WORDS - FW_WORDS;
	for (uint32_t i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, DTV_HVS_DLIST_WORDS - FW_WORDS - FW_WORDS + i, kFirmwareList[i]);
	}
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == DTV_HVS_DLIST_WORDS - FW_WORDS);
	CHECK(free_word + FW_WORDS == DTV_HVS_DLIST_WORDS);
	CHECK(g.nwrites == 0u);
}

/* With no list of the firmware's anywhere, the whole list memory is free. */
static void test_free_word_with_no_firmware_list(void)
{
	uint32_t free_word = 0xffffu;

	fake_reset(&g, DTV_HVS_ID_C0);
	for (uint32_t i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, FW_SLOT + i, 0u);
	}
	/* Every channel points at word 0, which is an END word: three empty lists. */
	for (uint32_t channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		g.regs[f_dl(&g, channel) / 4u] = 0u;
		g.regs[f_lptrs(&g, channel) / 4u] = 0u;
	}
	set_dl_word(&g, 0u, FW_END);
	CHECK(dtv_hvs_free_word(&free_word, &kOps, &g, DTV_HVS_ID_C0));
	CHECK(free_word == 1u);
}

/* ---- The scenarios: the flip --------------------------------------------------------------- */

/* The address of ours: a buffer below 4 GiB, where the shell keeps it. */
#define OURS_ADDR 0x2f000000ull
#define F_WAIT_MS 100u /* the brief: at most this long for each arm */

/* That no word outside [FW_FREE, FW_FREE + the copy) and no register but LPTRS was written. */
static void check_only_the_copy_was_written(const struct fake *f, uint32_t slot)
{
	uint32_t i;

	for (i = 0u; i < f->nwrites; i++) {
		uint32_t off = f->writes[i].off;
		bool is_lptrs = off == f_lptrs(f, 0u);
		bool in_copy = off >= dlist_of(slot) && off < dlist_of(slot + FW_WORDS);

		CHECK(is_lptrs || in_copy);
		if (!is_lptrs) {
			CHECK(!f_firmware_word(f, (off - DTV_HVS_DLIST) / 4u));
		}
	}
}

/* The copy is the firmware's list word for word, but for its two pointer words. */
/*
 * The copy is the firmware's list word for word, but for its two pointer words.  Its shape is
 * stated here from Pectin's format and NOT taken from the core: a list of one linear plane is
 * ten words -- the plane's eight, the plane's END word (word 8), and the list's END word where
 * the HVS resumes (word 9).  A copy of nine would let the HVS run on into free memory, and a
 * check that borrowed the core's own word count could not see it.
 */
#define FW_PLANE_END 8u /* the plane's END word */
#define FW_LIST_END 9u	/* the list's END word */
#define FW_LIST_WORDS 10u

static void check_copy_matches(const struct fake *f, uint32_t slot, uint64_t address)
{
	uint32_t i;

	/* Word 5 keeps everything above its low byte (the UPM base and handle of the firmware's
	 * plane) and takes the address's bits 39:32 in that byte. */
	CHECK(dl_word(f, slot + DTV_HVS_W_PTR0) ==
	      ((kFirmwareList[DTV_HVS_W_PTR0] & ~0xffu) | (uint32_t)(address >> 32)));
	CHECK(dl_word(f, slot + DTV_HVS_W_PTR1) == (uint32_t)address);
	for (i = 0u; i < FW_WORDS; i++) {
		if (i == DTV_HVS_W_PTR0 || i == DTV_HVS_W_PTR1) {
			continue;
		}
		CHECK(dl_word(f, slot + i) == kFirmwareList[i]);
	}
	/* Both END words are where the HVS looks for them. */
	CHECK(dl_word(f, slot + FW_PLANE_END) == FW_END);
	CHECK(dl_word(f, slot + FW_LIST_END) == FW_END);
	/* The list ends there: the word after it was not touched. */
	CHECK(dl_word(f, slot + FW_LIST_WORDS) == 0u);
}

/*
 * The proof itself: the firmware's list is copied after it, the copy alone points at the
 * buffer of ours, it is armed and taken, the buffer is held, and the firmware's list is armed
 * and taken again.
 */
static void test_flip_to_ours_and_back(void)
{
	struct dtv_hvs_flip fl = {};
	struct dtv_hvs_snapshot s = {};
	uint32_t values[8] = {};
	uint32_t n;

	fake_reset(&g, DTV_HVS_ID_C0);
	n = 0u;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
	CHECK(fl.why[0] == '\0');
	/* The copy went to the first free word, and is ten words. */
	CHECK(fl.slot == FW_FREE);
	/* Ten words: the plane's eight, its END word and the list's.  FW_WORDS is the
	 * test's own count, from Pectin's format, not the core's. */
	CHECK(FW_WORDS == 10u);
	CHECK(fl.words == FW_WORDS);
	CHECK(fl.words == 10u);
	CHECK(fl.address == OURS_ADDR);
	CHECK(fl.original == FW_SLOT);
	/* Ours was armed, the counter stepped twice, and DL named it. */
	CHECK(fl.ours.list == FW_FREE);
	CHECK(fl.ours.stepped);
	CHECK(fl.ours.latched);
	CHECK(fl.ours.taken);
	CHECK(fl.ours.steps >= 2u);
	/* Then the firmware's list again, the same way. */
	CHECK(fl.back.list == FW_SLOT);
	CHECK(fl.back.stepped);
	CHECK(fl.back.latched);
	CHECK(fl.back.taken);
	/* The channel ended on the firmware's list, armed and running. */
	CHECK(armed(&g, 0u) == FW_SLOT);
	CHECK(latched(&g, 0u) == FW_SLOT);
	check_firmware_untouched(&g);
	/* Exactly two writes to LPTRS: ours, then the firmware's. */
	n = lptrs_writes(&g, values, 0u);
	CHECK(n == 2u);
	CHECK(values[0] == FW_FREE);
	CHECK(values[1] == FW_SLOT);
	/* Every other write is a word of the copy, and none is the firmware's. */
	CHECK(g.nwrites == FW_WORDS + 2u);
	check_only_the_copy_was_written(&g, FW_FREE);
	check_copy_matches(&g, FW_FREE, OURS_ADDR);
	/* The counter moved on while the two lists were waited for: a frame each. */
	CHECK(g.slept_ms >= 2u * F_FRAME_MS - 2u);
	CHECK(g.slept_ms <= 2u * F_WAIT_MS);
	/* The list the channel runs decodes again, unchanged. */
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(s.plane.address == FW_ADDR);
}

/*
 * The firmware's own list, as the board's read it (m27-hw-72, channel 1, list 0x3e0): one
 * unscaled plane whose word 0 says NEXT = 32, then filler (0xb0b0b0b0) where the END word would
 * be, and a terminator at word 32.  The flip does not copy it: it builds Pectin's list from the
 * eight words at Pectin's list base, 0x600 -- word 0 with NEXT 9, word 4 the context word, the
 * pointer words ours, then two END words -- and the firmware's words stay as they were.
 */
static void test_flip_builds_pectins_list_from_the_firmwares_plane(void)
{
	static const uint32_t board[8] = {0x600cc007u, 0x00000000u, 0x0000fff0u, 0x0437077fu,
					  0x800001c2u, 0x00000000u, 0x3f400000u, 0x00001e00u};
	struct dtv_hvs_flip fl = {};
	uint32_t values[8] = {};
	uint32_t i;

	fake_reset(&g, DTV_HVS_ID_C0);
	for (i = 0u; i < 8u; i++) {
		set_dl_word(&g, FW_SLOT + i, board[i]);
	}
	for (i = 8u; i < 32u; i++) {
		set_dl_word(&g, FW_SLOT + i, 0xb0b0b0b0u);
	}
	set_dl_word(&g, FW_SLOT + 32u, FW_END);
	g.fw_end = FW_SLOT + 33u;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
	CHECK(fl.slot == 0x600u);
	CHECK(fl.words == 10u);
	CHECK(fl.ours.taken && fl.back.taken);
	CHECK(dl_word(&g, 0x600u) == 0x490cc007u); /* NEXT 9, the rest of the control kept */
	CHECK(dl_word(&g, 0x601u) == board[1]);
	CHECK(dl_word(&g, 0x602u) == board[2]);
	CHECK(dl_word(&g, 0x603u) == board[3]);
	CHECK(dl_word(&g, 0x604u) == 0xc0c0c0c0u); /* the context word */
	CHECK((dl_word(&g, 0x605u) & 0xffu) == (uint32_t)(OURS_ADDR >> 32));
	CHECK(dl_word(&g, 0x606u) == (uint32_t)OURS_ADDR);
	CHECK(dl_word(&g, 0x607u) == board[7]);
	CHECK(dl_word(&g, 0x608u) == FW_END);
	CHECK(dl_word(&g, 0x609u) == FW_END);
	/* The firmware's eight words are untouched, and LPTRS went 0x600 then back. */
	for (i = 0u; i < 8u; i++) {
		CHECK(dl_word(&g, FW_SLOT + i) == board[i]);
	}
	CHECK(lptrs_writes(&g, values, 0u) == 2u);
	CHECK(values[0] == 0x600u);
	CHECK(values[1] == FW_SLOT);
	CHECK(g.nwrites == 12u);
}

/* The same on the D0 layout: the registers are elsewhere, the list memory the same. */
static void test_flip_on_the_d0_layout(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_D0);
	g.regs[f_ctrl(&g, 0) / 4u] = DTV_HVS_CTRL_ENB | (FW_W << 16) | FW_H;
	g.regs[f_lptrs(&g, 0) / 4u] = FW_SLOT;
	g.regs[f_dl(&g, 0) / 4u] = FW_SLOT;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_D0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
	CHECK(fl.ours.taken && fl.back.taken);
	CHECK(fl.slot == FW_FREE);
	CHECK(armed(&g, 0u) == FW_SLOT);
	CHECK(latched(&g, 0u) == FW_SLOT);
	/* Every write went to the D0 register of LPTRS (0x110), never the C0 one (0x3c). */
	for (uint32_t i = 0u; i < g.nwrites; i++) {
		CHECK(g.writes[i].off != 0x3cu);
	}
	check_only_the_copy_was_written(&g, FW_FREE);
	check_firmware_untouched(&g);
}

/* The hold: called once, between the two arms, while the copy is what the HVS runs. */
static uint32_t g_holds;
static uint32_t g_hold_latched;
static uint32_t g_hold_armed;

static void count_hold(void *ctx)
{
	struct fake *f = ctx;

	g_holds++;
	g_hold_latched = latched(f, 0u);
	g_hold_armed = armed(f, 0u);
}

static void test_flip_holds_ours_between_the_arms(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g_holds = 0u;
	g_hold_latched = 0xffffu;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, count_hold,
				F_WAIT_MS) == DTV_HVS_FLIP_OK);
	CHECK(g_holds == 1u);
	/* When held, the HVS ran the copy and nothing else was armed. */
	CHECK(g_hold_latched == FW_FREE);
	CHECK(g_hold_armed == FW_FREE);
	CHECK(latched(&g, 0u) == FW_SLOT); /* and the firmware's again afterwards */
}

/* ---- The scenarios: every doubt writes nothing ---------------------------------------------- */

/*
 * Run the flip expecting a refusal, and check the refusal whole: the reason is named, and not
 * one register or word was written -- so the fake keeps what every channel had armed and was
 * running, and the firmware's list as it stands, BEFORE the flip, and compares after.
 */
static uint32_t g_dl_may_become; /* 0: DL must not move; else where a scenario's hook moves it */

static void expect_refused(uint32_t layout, uint32_t channel, uint64_t address, const char *why)
{
	struct dtv_hvs_flip fl = {};
	uint32_t armed_before[DTV_HVS_CHANNELS];
	uint32_t latched_before[DTV_HVS_CHANNELS];
	uint32_t c;
	enum dtv_hvs_flip_result result;

	for (c = 0u; c < DTV_HVS_CHANNELS; c++) {
		armed_before[c] = armed(&g, c);
		latched_before[c] = latched(&g, c);
	}
	keep_firmware_list(&g);
	result = dtv_hvs_flip_test(&fl, &kOps, &g, layout, channel, address, NULL, F_WAIT_MS);
	CHECK(result == DTV_HVS_FLIP_REFUSED);
	CHECK(fl.result == DTV_HVS_FLIP_REFUSED);
	if (why[0] != '\0') {
		CHECK(strstr(fl.why, why) != NULL);
	}
	CHECK(g.nwrites == 0u);				 /* nothing at all */
	CHECK(fl.ours.list == 0u && fl.back.list == 0u); /* nothing was armed */
	CHECK(fl.slot == 0u);
	for (c = 0u; c < DTV_HVS_CHANNELS; c++) {
		CHECK(armed(&g, c) == armed_before[c]);
		if (c == 0u && g_dl_may_become != 0u) {
			CHECK(latched(&g, c) == g_dl_may_become); /* where the hook put it */
		} else {
			CHECK(latched(&g, c) == latched_before[c]); /* nowhere else */
		}
	}
	g_dl_may_become = 0u; /* one scenario's expectation is not the next one's */
	check_firmware_untouched(&g);
}

/* Run the flip expecting the proof, on channel 0. */
static void expect_ok(uint32_t layout, uint64_t address, void (*hold)(void *),
		      struct dtv_hvs_flip *fl)
{
	keep_firmware_list(&g);
	CHECK(dtv_hvs_flip_test(fl, &kOps, &g, layout, 0u, address, hold, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
}

static void test_flip_refuses_a_disabled_channel(void)
{
	/* ENB clear: the firmware left this output off. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.regs[f_ctrl(&g, 0) / 4u] = 0u;
	g.running[0] = false;
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "disabled");

	/* Enabled but not running (DPMS off, a mode change): STATUS MODE is 0. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.running[0] = false;
	CHECK((g.regs[f_ctrl(&g, 0) / 4u] & DTV_HVS_CTRL_ENB) != 0u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "running");

	/* The other channels, which the firmware never ran. */
	fake_reset(&g, DTV_HVS_ID_C0);
	expect_refused(DTV_HVS_ID_C0, 1u, OURS_ADDR, "disabled");
	/* No channel of that number. */
	fake_reset(&g, DTV_HVS_ID_C0);
	expect_refused(DTV_HVS_ID_C0, DTV_HVS_CHANNELS, OURS_ADDR, "did not answer");
	/* An HVS of neither layout: no register is where the core expects. */
	fake_reset(&g, 0x52u);
	expect_refused(0x52u, 0u, OURS_ADDR, "");
	/* A block that does not answer. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.present = false;
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "");
}

/* A format other than a 32-bit RGB one, a scaled or a tiled plane: the words that follow are
 * not a linear plane's, and nothing is written. */
static void test_flip_refuses_an_odd_plane(void)
{
	uint32_t word0;

	/* Every pixel format but RGBA8888 (7): 0 to 31, each refused. */
	for (word0 = 0u; word0 < 32u; word0++) {
		uint32_t control = 0x4900c000u | word0; /* NEXT 9, UNITY, the format */

		if (word0 == 7u) {
			continue;
		}
		fake_reset(&g, DTV_HVS_ID_C0);
		set_dl_word(&g, FW_SLOT, control);
		expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "RGBA8888");
	}
	/* Scaled: UNITY clear. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x49004007u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "RGBA8888");
	/* Each other address mode: 1 to 7. */
	for (word0 = 1u; word0 < 8u; word0++) {
		fake_reset(&g, DTV_HVS_ID_C0);
		set_dl_word(&g, FW_SLOT, 0x4900c007u | (word0 << 20));
		expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "RGBA8888");
	}
	/* An END word where the plane should be, or a word that is no plane. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, FW_END);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "RGBA8888");
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "RGBA8888");
	/* NEXT below 9: the eight words the decoder reads are not all the plane's. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT, 0x4800c007u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "");
}

/* A plane larger than 4096x4096.  The size fields are 13 bits, so 8192 is the most they say:
 * 4096 is the last size taken, 4097 the first refused. */
static void test_flip_refuses_a_plane_too_large(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 3u, (4095u << 16) | 4095u);
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK); /* 4096x4096 is the limit, and is taken */

	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 3u, (4096u << 16) | 1919u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "4096");

	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 3u, (1079u << 16) | 4096u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "4096");

	/* The most a size field says: 8192. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 3u, (8191u << 16) | 8191u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "4096");
}

/* A list that does not end where its first word says: a second plane where the END word
 * should be, or no END word at all there.  A copy would cut the list short, and the HVS would
 * run on into whatever follows it. */
static void test_flip_refuses_a_list_that_does_not_end_there(void)
{
	/* A second plane after the first: the list is two planes long. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 9u, 0x490cc007u);
	set_dl_word(&g, FW_SLOT + 9u + 8u, FW_END);
	set_dl_word(&g, FW_SLOT + 9u + 9u, FW_END);
	g.fw_end = FW_SLOT + 19u;
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "not one plane");

	/* The plane's own END word is missing: word 8 is not one. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 8u, 0u);
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "");

	/* The list's END word is not one, but another plane: word 9. */
	fake_reset(&g, DTV_HVS_ID_C0);
	set_dl_word(&g, FW_SLOT + 9u, 0x4900c007u);
	g.fw_end = FW_SLOT + 19u;
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "not one plane");

	/* No END word anywhere: the walk never ends, so no word is known to be free. */
	fake_reset(&g, DTV_HVS_ID_C0);
	for (uint32_t i = 1u; i <= DTV_HVS_WALK_PLANES + 1u; i++) {
		set_dl_word(&g, FW_SLOT + 9u * i, 0x4900c007u);
	}
	g.fw_end = DTV_HVS_DLIST_WORDS;
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "");
}

/* An address of more than 40 bits cannot be written into the two pointer words.  The last
 * that can is 0xff_ffff_ffff. */
static void test_flip_refuses_an_address_too_wide(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	expect_ok(DTV_HVS_ID_C0, 0xffull << 32 | 0xffffffffull, NULL, &fl);
	/* The whole address is in the two words: 0xff above, 0xffffffff below. */
	check_copy_matches(&g, FW_FREE, 0xffull << 32 | 0xffffffffull);
	CHECK((dl_word(&g, FW_FREE + DTV_HVS_W_PTR0) & 0xffu) == 0xffu);
	CHECK(dl_word(&g, FW_FREE + DTV_HVS_W_PTR1) == 0xffffffffu);
	check_firmware_untouched(&g); /* against the reference expect_ok kept */

	fake_reset(&g, DTV_HVS_ID_C0);
	expect_refused(DTV_HVS_ID_C0, 0u, 0x100ull << 32, "40 bits");

	/* An address of zero is a buffer that is not there. */
	fake_reset(&g, DTV_HVS_ID_C0);
	expect_refused(DTV_HVS_ID_C0, 0u, 0u, "zero");
}

/*
 * The channel changes lists under the test: the snapshot reads one list of the firmware's, and
 * before the walk that finds the free words, the firmware latches ANOTHER.  The walk then goes
 * past the second only; a copy placed there could land on the first, the list the snapshot
 * decoded.  So the list of the snapshot must still be the one the channel runs when the walk is
 * done, or nothing is written.
 *
 * The fake moves DL on its n-th reading.  A flip reads DL four times: in the snapshot, again
 * for its stability check, in the walk, and in the check that follows it.  A move on the third
 * reading is the window: after the snapshot, before the walk's result is trusted.
 */
static void test_flip_refuses_when_the_channel_changed_lists(void)
{
	/* A second list of the firmware's, a good plane, further on. */
	static const uint32_t second = 0x300u;
	uint32_t i;

	fake_reset(&g, DTV_HVS_ID_C0);
	for (i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, second + i, kFirmwareList[i]);
	}
	g.fw2_first = second;
	g.fw2_end = second + FW_WORDS;
	g.move_dl_on_read = 3u;
	g.move_dl_to = second;
	g_dl_may_become = second; /* the hook moves DL: that, and nothing else */
	expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "changed lists");

	/* With the list standing still, the same channel flips. */
	fake_reset(&g, DTV_HVS_ID_C0);
	for (i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, second + i, kFirmwareList[i]);
	}
	g.fw2_first = second;
	g.fw2_end = second + FW_WORDS;
	expect_ok(DTV_HVS_ID_C0, OURS_ADDR, NULL, &(struct dtv_hvs_flip){0});

	/* A move on the FIRST reading is no window at all: the snapshot reads the second list
	 * to begin with, and it is the one decoded, walked and copied. */
	fake_reset(&g, DTV_HVS_ID_C0);
	for (i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, second + i, kFirmwareList[i]);
	}
	g.fw2_first = second;
	g.fw2_end = second + FW_WORDS;
	g.move_dl_on_read = 1u;
	g.move_dl_to = second;
	expect_ok(DTV_HVS_ID_C0, OURS_ADDR, NULL, &(struct dtv_hvs_flip){0});
}

/* ---- The scenarios: the wait ---------------------------------------------------------------- */

/*
 * The HVS takes nothing: LPTRS is written, and DL never follows.  The counter goes on stepping,
 * for the channel runs its old list.  The wait gives up after its time, says the list was not
 * taken, and the firmware's list is armed again all the same: the channel must not be left
 * with a list of this test's.
 */
static void test_flip_gives_up_when_nothing_is_taken(void)
{
	struct dtv_hvs_flip fl = {};
	uint32_t values[8] = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.never_latches = true;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_NOT_TAKEN);
	/* Ours: the counter stepped, twice and more, and DL never named it. */
	CHECK(fl.ours.list == FW_FREE);
	CHECK(fl.ours.stepped);
	CHECK(fl.ours.steps >= 2u);
	CHECK(!fl.ours.latched);
	CHECK(!fl.ours.taken); /* a stepping counter is not a taken list */
	CHECK(fl.ours.lact == FW_SLOT);
	/* The firmware's list was armed again, and is what the channel runs. */
	CHECK(fl.back.list == FW_SLOT);
	CHECK(fl.back.latched);
	CHECK(latched(&g, 0u) == FW_SLOT);
	CHECK(armed(&g, 0u) == FW_SLOT);
	/* Both waits ran to their end: not more than 100 ms each. */
	CHECK(g.slept_ms <= 2u * F_WAIT_MS);
	/* Two writes to LPTRS: ours, then the firmware's. */
	CHECK(lptrs_writes(&g, values, 0u) == 2u);
	CHECK(values[0] == FW_FREE && values[1] == FW_SLOT);
	check_firmware_untouched(&g);
}

/* The counter never moves at all (a channel in init, or one that stalled): the wait gives up
 * after exactly its time, and no longer than the brief's cap. */
static void test_flip_gives_up_when_the_counter_never_moves(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.never_latches = true;
	g.next_frame_ms = 0x7fffffffu; /* no frame ever again */
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_NOT_TAKEN);
	CHECK(!fl.ours.stepped);
	CHECK(fl.ours.steps == 0u);
	CHECK(fl.ours.frcnt1 == fl.ours.frcnt0);
	CHECK(!fl.ours.taken);
	CHECK(!fl.back.taken);
	/* Slept the whole of both waits: a hundred polls of a millisecond, twice. */
	CHECK(g.slept_ms == 2u * F_WAIT_MS);
	CHECK(g.delays == 2u * F_WAIT_MS);

	/* A shorter bound is honoured. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.never_latches = true;
	g.next_frame_ms = 0x7fffffffu;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, 20u) ==
	      DTV_HVS_FLIP_NOT_TAKEN);
	CHECK(g.slept_ms == 2u * 20u);

	/* No bound above 100 ms is taken: the cap is the brief's. */
	fake_reset(&g, DTV_HVS_ID_C0);
	g.never_latches = true;
	g.next_frame_ms = 0x7fffffffu;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, 10000u) ==
	      DTV_HVS_FLIP_NOT_TAKEN);
	CHECK(g.slept_ms == 2u * F_WAIT_MS);
	CHECK(armed(&g, 0u) == FW_SLOT);
}

/* The counter wraps: it is six bits.  From 62, two frames make 0, which is a difference of two,
 * not of minus 62: the list is taken. */
static void test_flip_across_the_wrap_of_the_counter(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.frcnt[0] = 62u;
	g.next_frame_ms = g.now_ms; /* a frame at once, then every 16 ms */
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
	CHECK(fl.ours.taken);
	CHECK(fl.ours.frcnt1 < fl.ours.frcnt0 || fl.ours.frcnt0 < 62u); /* it went round */
	CHECK(fl.ours.steps >= 2u && fl.ours.steps < 8u);		/* and not by 60-odd */
}

/* Ours is taken, and the firmware's list is not taken back: the HVS latched once, then stopped.
 * That is NOT_RESTORED, and the firmware's list is left armed for the frame it does take. */
static void test_flip_ours_taken_and_the_firmware_s_not_taken_back(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.latches_left = 1u; /* the next frame start latches; none after it does */
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_NOT_RESTORED);
	CHECK(fl.result == DTV_HVS_FLIP_NOT_RESTORED);
	CHECK(fl.ours.taken);
	CHECK(fl.ours.latched);
	CHECK(fl.ours.lact == FW_FREE);
	CHECK(!fl.back.taken);
	CHECK(fl.back.stepped); /* the counter went on: only the latch stopped */
	CHECK(!fl.back.latched);
	CHECK(fl.back.list == FW_SLOT);
	/* LPTRS names the firmware's list, though the HVS has not taken it yet. */
	CHECK(armed(&g, 0u) == FW_SLOT);
	CHECK(latched(&g, 0u) == FW_FREE);
	check_firmware_untouched(&g);
}

/* The firmware moves on while ours is on screen: it arms and latches another list of its own.
 * The list armed again is that one -- what DL names after the hold -- and never the list
 * remembered from before, which the firmware has left. */
static void latch_other(void *ctx)
{
	struct fake *f = ctx;

	/* The firmware's own doing, between the two arms. */
	f->regs[f_lptrs(f, 0) / 4u] = 0x200u;
	f->regs[f_dl(f, 0) / 4u] = 0x200u;
}

static void test_flip_the_firmware_moved_on_during_the_hold(void)
{
	struct dtv_hvs_flip fl = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	/* A second list of the firmware's, further on: the same ten words. */
	for (uint32_t i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, 0x200u + i, kFirmwareList[i]);
	}
	g.fw2_first = 0x200u;
	g.fw2_end = 0x200u + FW_WORDS;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, latch_other,
				F_WAIT_MS) == DTV_HVS_FLIP_OK);
	CHECK(fl.ours.taken);
	/* Not the list of the snapshot: the one the firmware went on to. */
	CHECK(fl.back.list == 0x200u);
	CHECK(fl.back.taken);
	CHECK(latched(&g, 0u) == 0x200u);
	CHECK(armed(&g, 0u) == 0x200u);
	/* And neither list of the firmware's was written. */
	for (uint32_t i = 0u; i < FW_WORDS; i++) {
		CHECK(dl_word(&g, FW_SLOT + i) == kFirmwareList[i]);
		CHECK(dl_word(&g, 0x200u + i) == kFirmwareList[i]);
	}
}

/* ---- The scenarios: between two readings ----------------------------------------------------- */

/*
 * A plane is as long as its word 0 says, and the decoder reads eight words of it.  Below eight
 * (Pectin's kFirstPlaneWords, display_bcm2712.cpp:2005) the words are not all the plane's: no
 * plane is decoded, and nothing is said of one -- not a size read from words that are not there.
 * The word that was judged is kept, for the log.
 */
static void test_snapshot_a_plane_shorter_than_eight_words(void)
{
	struct dtv_hvs_snapshot s = {};
	uint32_t next;

	for (next = 0u; next < 8u; next++) {
		fake_reset(&g, DTV_HVS_ID_C0);
		/* Pectin's word with NEXT set to `next`: the top byte is 0x40 | next. */
		set_dl_word(&g, FW_SLOT, ((0x40u | next) << 24) | 0x00c007u);
		CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
		CHECK(!s.plane.ok);
		CHECK(s.plane.width == 0u && s.plane.height == 0u); /* and nothing else */
		CHECK(s.plane.address == 0u);
		CHECK(g.nwrites == 0u);
	}

	/*
	 * Eight and more: the decoder reads its eight words and reports a plane, as Pectin's
	 * read_c0_linear_plane does -- it tests only that eight words are there to read.  But
	 * only NINE is the linear plane of Pectin's format, its END word counted (hvs_plane.hpp
	 * :102-105, finish()).  Eight is a plane with no END word counted; eighteen is a scaled
	 * plane, with a second size before its pointers (hvs_plane.hpp:74-77), whose words are
	 * not where this decoder looks.  The snapshot says what it reads; the FLIP refuses
	 * both, for the copy it makes is of a nine-word plane.
	 */
	for (next = 8u; next <= 18u; next++) {
		fake_reset(&g, DTV_HVS_ID_C0);
		set_dl_word(&g, FW_SLOT, ((0x40u | next) << 24) | 0x00c007u);
		CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
		CHECK(s.plane.ok);
		CHECK(s.plane.next == next);
		CHECK(s.plane.width == 1920u && s.plane.height == 1080u);
		CHECK(s.plane.address == FW_ADDR);
		if (next != 9u) {
			expect_refused(DTV_HVS_ID_C0, 0u, OURS_ADDR, "not one plane");
		} else {
			expect_ok(DTV_HVS_ID_C0, OURS_ADDR, NULL, &(struct dtv_hvs_flip){0});
			fake_reset(&g, DTV_HVS_ID_C0);
			set_dl_word(&g, FW_SLOT, ((0x40u | next) << 24) | 0x00c007u);
		}
	}
}

/*
 * The firmware latches another list while the snapshot is being read: after the core read DL
 * and before it reads it again to be sure.  The plane it decoded belongs to a list the channel
 * no longer runs: ok says so (Pectin's check, display_bcm2712.cpp:2011).
 */
static void test_snapshot_a_list_that_moved_under_the_read(void)
{
	struct dtv_hvs_snapshot s = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	/* A second list of the firmware's, which is no plane at its first word. */
	set_dl_word(&g, 0x200u, 0u);
	g.fw2_first = 0x200u;
	g.fw2_end = 0x201u;
	/* The first read of DL names the plane's list; the second, after the decode, finds
	 * the channel gone on to the other. */
	g.move_dl_on_read = 2u;
	g.move_dl_to = 0x200u;
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(s.ch.list == FW_SLOT);	/* what was read first */
	CHECK(!s.plane.ok);		/* and it is not trusted */
	CHECK(g.move_dl_on_read == 0u); /* the hook fired */
	CHECK(g.nwrites == 0u);
}

/*
 * A frame starts between the arm and the reading of the counter.  The counter must be read AFTER
 * the arm: read before it, a frame that starts in between is counted as the list's own, and one
 * real frame then passes for two -- a list the HVS never took would be called taken.  Pectin arms
 * first, then records the counter (display_bcm2712.cpp:229, 2627).
 *
 * The fake latches nothing, so the counter alone decides.  A frame starts just before the arm
 * lands; the fake's own tick starts one more, 16 ms into the 20 ms wait.  From a counter read
 * AFTER the arm (37, then the frame, then 38 is read), the wait sees ONE step, 39: not taken.
 * From a reading BEFORE the arm (37 is read, then the frame), it sees TWO, 38 and 39: which
 * would be called taken, wrongly.
 */
static void test_flip_a_frame_between_a_counter_reading_and_the_arm(void)
{
	struct dtv_hvs_flip fl = {};
	uint32_t values[8] = {};

	fake_reset(&g, DTV_HVS_ID_C0);
	g.next_frame_ms = g.now_ms + 16u; /* the fake's tick: one frame in the wait */
	g.never_latches = true;		  /* the counter alone decides */
	g.frame_on_lptrs_write = true;	  /* a frame as the arm lands */

	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, 20u) ==
	      DTV_HVS_FLIP_NOT_TAKEN);
	/* Ours: the frame of the arm was spent before the counter was read, so it is not
	 * counted; the tick's frame is the only step since.  One step is not two. */
	CHECK(fl.ours.frcnt0 == F_FRCNT0 + 1u);
	CHECK(fl.ours.frcnt1 == F_FRCNT0 + 2u);
	CHECK(fl.ours.steps == 1u);
	CHECK(!fl.ours.taken);
	CHECK(fl.result == DTV_HVS_FLIP_NOT_TAKEN);
	/* The firmware's list is armed again all the same. */
	CHECK(lptrs_writes(&g, values, 0u) == 2u);
	CHECK(values[0] == FW_FREE && values[1] == FW_SLOT);
}

/*
 * A second list of the firmware's sits right after the channel's own.  The copy must go past
 * BOTH: one placed just after the list it is copied from would be written over the other list
 * of the firmware's, which the HVS may be about to run.
 */
static void test_flip_the_copy_goes_past_a_second_firmware_list(void)
{
	struct dtv_hvs_flip fl = {};
	uint32_t i;

	fake_reset(&g, DTV_HVS_ID_C0);
	/* The firmware's other list, immediately after the first: words 0x4a to 0x53. */
	for (i = 0u; i < FW_WORDS; i++) {
		set_dl_word(&g, FW_FREE + i, kFirmwareList[i]);
	}
	g.fw2_first = FW_FREE;
	g.fw2_end = FW_FREE + FW_WORDS;
	/* The channel has it armed for its next frame. */
	g.regs[f_lptrs(&g, 0) / 4u] = FW_FREE;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_C0, 0u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_OK);
	/* Past the second list, not between the two. */
	CHECK(fl.slot == FW_FREE + FW_WORDS);
	/* The second list of the firmware's is word for word what it was. */
	for (i = 0u; i < FW_WORDS; i++) {
		CHECK(dl_word(&g, FW_FREE + i) == kFirmwareList[i]);
	}
}

/* ---- The scenarios: the scaled picture ------------------------------------------------------- */

/* The firmware's plane as the board's list holds it (m27-hw-72: channel 1, list 0x3e0, 32 words
 * by its NEXT, no END word in it), and the same on C0, where the fixed alpha is in word 2. */
#define BOARD_LIST 0x3e0u
#define BOARD_CH 1u
#define BOARD_PITCH 7680u

static const uint32_t kBoardD0[8] = {0x600cc007u, 0x00000000u, 0x0000fff0u, 0x0437077fu,
				     0x800001c2u, 0x01992000u, 0x3f400000u, 0x00001e00u};
static const uint32_t kBoardC0[8] = {0x6000c007u, 0x00000000u, 0x4000fff0u, 0x0437077fu,
				     0x800001c2u, 0x01992000u, 0x3f400000u, 0x00001e00u};

/*
 * What the lists must be, word for word: a 1920x1080 output, the console's pitch, the filter at
 * 0x690.  These literals are not this core's: they were printed once by Pectin's own
 * hvs_plane.hpp (3c57ff2, MIT), hvs::Desktop compiled on the host over the words above, and the
 * list's END word added.  By hand, for 1280x720: 0x520c4007 is 0x600cc007 with UNITY cleared and
 * NEXT 18; 0x40aaaa60 is bit 30, the step (1280 << 16) / 1920 = 43690 = 0xaaaa, and the phase
 * -32 modulo 128 = 0x60; 0x200 is the second port's line buffer.  For 1024x768 the picture is
 * 1440x1080 (0x0437059f) at x = 240 (0xf0).
 */
static const struct {
	uint32_t layout, channel, w, h;
	uint32_t words[19];
} kScaled[] = {
    {DTV_HVS_ID_D0,
     1u,
     1280u,
     720u,
     {0x520c4007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0x02cf04ffu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40aaaa60u, 0x40aaaa60u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_D0,
     1u,
     1600u,
     900u,
     {0x520c4007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0x0383063fu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40d55461u, 0x40d55460u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_D0,
     1u,
     1024u,
     768u,
     {0x520c4007u, 0x000000f0u, 0x0000fff0u, 0x0437059fu, 0x02ff03ffu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40b60a60u, 0x40b60a60u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_C0,
     1u,
     1280u,
     720u,
     {0x52004007u, 0x00000000u, 0x4000fff0u, 0x0437077fu, 0x02cf04ffu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40aaaa60u, 0x40aaaa60u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_C0,
     1u,
     1600u,
     900u,
     {0x52004007u, 0x00000000u, 0x4000fff0u, 0x0437077fu, 0x0383063fu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40d55461u, 0x40d55460u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_C0,
     1u,
     1024u,
     768u,
     {0x52004007u, 0x000000f0u, 0x4000fff0u, 0x0437059fu, 0x02ff03ffu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000200u, 0x40b60a60u, 0x40b60a60u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
    {DTV_HVS_ID_D0,
     0u,
     1280u,
     720u,
     {0x520c4007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0x02cf04ffu, 0xc0c0c0c0u, 0x01992000u,
      0x3f400000u, 0x00001e00u, 0x00000000u, 0x40aaaa60u, 0x40aaaa60u, 0xc0c0c0c0u, 0x00000690u,
      0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u}},
};

/* The filter: Pectin's coefficient_word(0..10), printed the same way. */
static const uint32_t kFilter[11] = {0x00000000u, 0x00000000u, 0x00400000u, 0x01c0a030u,
				     0x03416090u, 0x0001e0f0u, 0x03416090u, 0x01c0a030u,
				     0x00400000u, 0x00000000u, 0x00000000u};

/* The board, as the firmware leaves it: channel 1 scans the console, channel 0 runs an empty
 * list (640x480 and no plane), channel 2 is off. */
static void board_reset(struct fake *f, uint32_t id)
{
	const uint32_t *base = id == DTV_HVS_ID_D0 ? kBoardD0 : kBoardC0;
	uint32_t i;

	memset(f, 0, sizeof(*f));
	f->present = true;
	f->regs[DTV_HVS_VERSION / 4u] = id;
	f->latches_left = 0xffffffffu;
	for (i = 0u; i < DTV_HVS_DLIST_WORDS; i++) {
		set_dl_word(f, i, 0xb0b0b0b0u);
	}
	for (i = 0u; i < 8u; i++) {
		set_dl_word(f, BOARD_LIST + i, base[i]);
	}
	f->fw_first = BOARD_LIST;
	f->fw_end = BOARD_LIST + 33u;
	f->fw2_first = 0x100u;
	f->fw2_end = 0x101u;
	f->regs[f_ctrl(f, 1) / 4u] = 0x80000000u | (1919u << 16) | 1079u;
	f->regs[f_lptrs(f, 1) / 4u] = BOARD_LIST;
	f->regs[f_dl(f, 1) / 4u] = BOARD_LIST;
	f->running[1] = true;
	f->regs[f_ctrl(f, 0) / 4u] = 0x80000000u | (639u << 16) | 479u;
	f->regs[f_lptrs(f, 0) / 4u] = 0x100u;
	f->regs[f_dl(f, 0) / 4u] = 0x100u;
	f->running[0] = true;
	f->frcnt[1] = 62u; /* the counter wraps under the first arm */
	f->now_ms = 1000u;
	f->next_frame_ms = f->now_ms + F_FRAME_MS;
}

static uint32_t f_ctrl1(const struct fake *f)
{
	return f->regs[(f_ctrl(f, BOARD_CH) + 4u) / 4u];
}

/* The firmware's plane is as it left it, on the board's fake. */
static void check_board_list(const struct fake *f, const uint32_t base[8])
{
	uint32_t i;

	for (i = 0u; i < 33u; i++) {
		CHECK(dl_word(f, BOARD_LIST + i) == (i < 8u ? base[i] : 0xb0b0b0b0u));
	}
}

/* dtv_hvs_scale() with the board's frame, on the one fake. */
static enum dtv_hvs_scale_result scale(struct dtv_hvs_scale *r, struct dtv_hvs_scaler *sc,
				       uint32_t w, uint32_t h)
{
	return dtv_hvs_scale(r, sc, &kOps, &g, 0x3f400000ull, BOARD_PITCH, w, h, F_WAIT_MS);
}

static void test_scaled_words_are_pectins(void)
{
	uint32_t c, i;

	for (c = 0u; c < sizeof(kScaled) / sizeof(kScaled[0]); c++) {
		const uint32_t *base = kScaled[c].layout == DTV_HVS_ID_D0 ? kBoardD0 : kBoardC0;
		uint32_t words[DTV_HVS_SCALED_MAX] = {};

		CHECK(dtv_hvs_build_scaled(words, base, kScaled[c].w, kScaled[c].h, 1920u, 1080u,
					   kScaled[c].channel * 512u, 0x690u) == 19u);
		for (i = 0u; i < 19u; i++) {
			CHECK(words[i] == kScaled[c].words[i]);
		}
	}
	for (i = 0u; i < 11u; i++) {
		CHECK(dtv_hvs_filter_word(i) == kFilter[i]);
	}
	CHECK(dtv_hvs_filter_word(11u) == 0u);
}

/* One axis alone: 1440x1080 is shown as it is, between two bars, and needs no scaler: Pectin's
 * words are the eight of an unscaled plane, 0x490cc007 0xf0 0xfff0 0x0437059f ... */
static void test_scaled_words_of_an_unscaled_picture(void)
{
	static const uint32_t want[10] = {0x490cc007u, 0x000000f0u, 0x0000fff0u, 0x0437059fu,
					  0xc0c0c0c0u, 0x01992000u, 0x3f400000u, 0x00001e00u,
					  0x80000000u, 0x80000000u};
	uint32_t words[DTV_HVS_SCALED_MAX] = {};
	uint32_t i;

	CHECK(dtv_hvs_build_scaled(words, kBoardD0, 1440u, 1080u, 1920u, 1080u, 512u, 0x690u) ==
	      10u);
	for (i = 0u; i < 10u; i++) {
		CHECK(words[i] == want[i]);
	}
}

static void test_scaled_place(void)
{
	struct dtv_hvs_place p;
	uint32_t words[DTV_HVS_SCALED_MAX] = {};

	CHECK(dtv_hvs_place(&p, 1280u, 720u, 1920u, 1080u));
	CHECK(p.x == 0u && p.y == 0u && p.width == 1920u && p.height == 1080u);
	CHECK(dtv_hvs_place(&p, 1440u, 900u, 1920u, 1080u)); /* 16:10: bars of 96 */
	CHECK(p.x == 96u && p.y == 0u && p.width == 1728u && p.height == 1080u);
	CHECK(dtv_hvs_place(&p, 1024u, 768u, 1920u, 1080u)); /* 4:3: bars of 240 */
	CHECK(p.x == 240u && p.y == 0u && p.width == 1440u && p.height == 1080u);
	CHECK(dtv_hvs_place(&p, 1280u, 720u, 1920u, 1200u)); /* bars above and below */
	CHECK(p.x == 0u && p.y == 60u && p.width == 1920u && p.height == 1080u);
	/* Larger than the output in one direction, or empty: refused, and no list is built. */
	CHECK(!dtv_hvs_place(&p, 2560u, 1080u, 1920u, 1080u));
	CHECK(!dtv_hvs_place(&p, 1280u, 1081u, 1920u, 1080u));
	CHECK(!dtv_hvs_place(&p, 0u, 720u, 1920u, 1080u));
	CHECK(!dtv_hvs_place(&p, 1280u, 0u, 1920u, 1080u));
	CHECK(!dtv_hvs_place(&p, 1280u, 720u, 4097u, 1080u));
	CHECK(dtv_hvs_build_scaled(words, kBoardD0, 2560u, 1440u, 1920u, 1080u, 512u, 0x690u) ==
	      0u);
	CHECK(words[0] == 0u);
}

/* From the firmware's list to 1280x720 and back, on both steppings: the list and the filter in
 * the list memory, LPTRS, and nothing else written. */
static void test_scale_to_a_mode_and_back(void)
{
	static const uint32_t layouts[2] = {DTV_HVS_ID_D0, DTV_HVS_ID_C0};
	uint32_t l, i;

	for (l = 0u; l < 2u; l++) {
		const uint32_t *base = l == 0u ? kBoardD0 : kBoardC0;
		const uint32_t *want = l == 0u ? kScaled[0].words : kScaled[3].words;
		struct dtv_hvs_scaler sc = {};
		struct dtv_hvs_scale r = {};
		uint32_t values[8] = {};
		uint32_t before;

		board_reset(&g, layouts[l]);
		CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_OK);
		CHECK(r.channel == 1u && r.from == 0x3e0u && r.arm.list == 0x630u);
		CHECK(r.arm.taken && r.arm.lact == 0x630u && !r.rolled_back);
		CHECK(r.frcnt == 62u && r.arm.frcnt1 == 0u); /* two frames, over the wrap */
		CHECK(latched(&g, 1u) == 0x630u && armed(&g, 1u) == 0x630u);
		for (i = 0u; i < 19u; i++) {
			CHECK(dl_word(&g, 0x630u + i) == want[i]);
		}
		for (i = 0u; i < 11u; i++) {
			CHECK(dl_word(&g, 0x690u + i) == kFilter[i]);
		}
		CHECK(g.nwrites == 19u + 11u + 1u); /* the list, the filter, one arm */
		CHECK(g.writes[g.nwrites - 1u].off == f_lptrs(&g, 1u)); /* the arm comes last */
		CHECK(f_ctrl1(&g) == 0u); /* no bars: the background is left alone */
		check_board_list(&g, base);
		before = g.nwrites;

		CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
		CHECK(r.from == 0x630u && r.arm.list == 0x3e0u && r.arm.taken);
		CHECK(r.place.width == 1920u && r.place.height == 1080u);
		CHECK(latched(&g, 1u) == 0x3e0u);
		CHECK(g.nwrites == before + 1u); /* LPTRS alone */
		CHECK(lptrs_writes(&g, values, 1u) == 2u);
		CHECK(lptrs_writes(&g, values, 0u) == 0u); /* the other output is not touched */
		check_board_list(&g, base);
	}
}

/* The console's own size, by its numbers, is the firmware's list too. */
static void test_scale_the_output_s_size_is_the_firmware_s_list(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale(&r, &sc, 1920u, 1080u) == DTV_HVS_SCALE_OK);
	CHECK(r.arm.list == 0x3e0u && g.nwrites == 1u && armed(&g, 1u) == 0x3e0u);
}

/* From one scaled mode to the next: the other list, the filter not written again.  The fake
 * fails the test on a write to a list the HVS runs. */
static void test_scale_between_two_modes(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t i, before;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_OK);
	before = g.nwrites;
	CHECK(scale(&r, &sc, 1600u, 900u) == DTV_HVS_SCALE_OK);
	CHECK(r.from == 0x630u && r.arm.list == 0x660u && r.arm.taken);
	for (i = 0u; i < 19u; i++) {
		CHECK(dl_word(&g, 0x660u + i) == kScaled[1].words[i]);
		CHECK(dl_word(&g, 0x630u + i) == kScaled[0].words[i]);
	}
	CHECK(g.nwrites == before + 19u + 1u);
	/* And back to the first list, which is free again: only the words that differ. */
	before = g.nwrites;
	CHECK(scale(&r, &sc, 1600u, 900u) == DTV_HVS_SCALE_OK);
	CHECK(r.arm.list == 0x630u);
	CHECK(g.nwrites == before + 3u + 1u); /* the source's size, the two steps, and the arm */
}

/* A picture with bars needs the background bit, before the arm; it goes when the bars go, after
 * the arm, and never when the firmware had set it. */
static void test_scale_bars_set_the_background_and_clear_it(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t i, ctrl1, bit_at = 0u;

	board_reset(&g, DTV_HVS_ID_D0);
	g.bars_allowed = true;
	ctrl1 = f_ctrl(&g, 1u) + 4u;
	CHECK(ctrl1 == 0x144u);	    /* D0: 0x100 + 0x40 + 4 (P/hdmi_kms_bcm2712.cpp:144-148) */
	g.regs[ctrl1 / 4u] = 0x21u; /* bits that are not ours, kept */
	CHECK(scale(&r, &sc, 1024u, 768u) == DTV_HVS_SCALE_OK);
	CHECK(f_ctrl1(&g) == 0x121u && r.ctrl1_was == 0x21u && r.ctrl1 == 0x121u);
	for (i = 0u; i < g.nwrites; i++) {
		if (g.writes[i].off == ctrl1) {
			bit_at = i;
		}
	}
	CHECK(bit_at == g.nwrites - 2u); /* just before the arm */
	for (i = 0u; i < 19u; i++) {
		CHECK(dl_word(&g, 0x630u + i) == kScaled[2].words[i]);
	}
	/* Another picture with bars: the bit stays. */
	CHECK(scale(&r, &sc, 1280u, 800u) == DTV_HVS_SCALE_OK);
	CHECK(f_ctrl1(&g) == 0x121u);
	/* None: the bit goes, after the arm. */
	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
	CHECK(f_ctrl1(&g) == 0x21u);
	CHECK(g.writes[g.nwrites - 1u].off == ctrl1);

	/* The firmware's own bit is neither written nor cleared. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	g.regs[ctrl1 / 4u] = 0x100u;
	CHECK(scale(&r, &sc, 1024u, 768u) == DTV_HVS_SCALE_OK);
	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
	CHECK(f_ctrl1(&g) == 0x100u);
}

/* The list is armed and never taken: the firmware's is armed again, the bit of the bars goes,
 * and the caller is told. */
static void test_scale_not_taken_rolls_back(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t values[8] = {};

	board_reset(&g, DTV_HVS_ID_D0);
	g.bars_allowed = true;
	g.never_latches = true;
	CHECK(scale(&r, &sc, 1024u, 768u) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(r.arm.stepped && !r.arm.latched && !r.arm.taken && r.arm.lact == 0x3e0u);
	CHECK(r.rolled_back && r.back.list == 0x3e0u && r.back.taken);
	CHECK(lptrs_writes(&g, values, 1u) == 2u);
	CHECK(values[0] == 0x630u && values[1] == 0x3e0u);
	CHECK(armed(&g, 1u) == 0x3e0u && latched(&g, 1u) == 0x3e0u);
	CHECK(f_ctrl1(&g) == 0u);
	CHECK(g.slept_ms <= 2u * F_WAIT_MS);
	check_board_list(&g, kBoardD0);

	/* A counter that never moves: both waits run to their bound, and end. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	g.next_frame_ms = 0xffffffffu;
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(!r.arm.stepped && !r.back.stepped && r.rolled_back);
	CHECK(armed(&g, 1u) == 0x3e0u);
	CHECK(g.slept_ms == 2u * F_WAIT_MS);
}

/* Not taken while a scaled mode is on: that mode's list is what is armed again, for it is the
 * mode the caller stays in; the firmware's list, once asked, stays armed. */
static void test_scale_not_taken_from_a_scaled_mode(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};

	board_reset(&g, DTV_HVS_ID_D0);
	g.bars_allowed = true;
	CHECK(scale(&r, &sc, 1024u, 768u) == DTV_HVS_SCALE_OK);
	g.never_latches = true;
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(r.rolled_back && r.back.list == 0x630u && r.back.taken);
	CHECK(armed(&g, 1u) == 0x630u && latched(&g, 1u) == 0x630u);
	CHECK(f_ctrl1(&g) == 0x100u); /* its bars are still on screen */

	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(!r.rolled_back && armed(&g, 1u) == 0x3e0u);
	CHECK(f_ctrl1(&g) == 0x100u); /* the bars may still be there */
	/* The HVS takes lists again: asked once more, it is done, and the bit goes. */
	g.never_latches = false;
	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
	CHECK(latched(&g, 1u) == 0x3e0u && f_ctrl1(&g) == 0u);
}

/* Every doubt writes nothing. */
static void test_scale_refuses_and_writes_nothing(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t i;

#define REFUSED(w, h, text)                                                                        \
	do {                                                                                       \
		CHECK(scale(&r, &sc, (w), (h)) == DTV_HVS_SCALE_REFUSED);                          \
		CHECK(r.why != NULL && strstr(r.why, (text)) != NULL);                             \
		CHECK(g.nwrites == 0u);                                                            \
		memset(&sc, 0, sizeof(sc));                                                        \
		board_reset(&g, DTV_HVS_ID_D0);                                                    \
	} while (0)

	board_reset(&g, DTV_HVS_ID_D0);
	REFUSED(2560u, 1440u, "larger than the output");
	REFUSED(1280u, 1200u, "larger than the output");
	REFUSED(1280u, 0u, "empty");
	g.regs[DTV_HVS_VERSION / 4u] = 0x52u;
	REFUSED(1280u, 720u, "neither layout");
	g.present = false;
	REFUSED(1280u, 720u, "neither layout");
	g.regs[f_ctrl(&g, 1u) / 4u] &= 0x7fffffffu; /* the channel is off */
	REFUSED(1280u, 720u, "no running channel");
	set_dl_word(&g, BOARD_LIST + 6u, 0x3f000000u); /* another frame */
	REFUSED(1280u, 720u, "no running channel");
	set_dl_word(&g, BOARD_LIST, 0x600c4007u); /* a scaled plane of the firmware's */
	REFUSED(1280u, 720u, "no running channel");
	set_dl_word(&g, BOARD_LIST + 7u, 8192u);
	REFUSED(1280u, 720u, "pitch");
	set_dl_word(&g, BOARD_LIST + 3u, 0x02cf04ffu); /* a plane smaller than the output */
	REFUSED(1280u, 720u, "whole output");
	set_dl_word(&g, BOARD_LIST + 1u, 0x00000010u); /* or not at its corner */
	REFUSED(1280u, 720u, "whole output");
	/* The list memory: another channel's list runs over our words, or never ends. */
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x668u;
	REFUSED(1280u, 720u, "free");
	set_dl_word(&g, 0x618u, 0x600cc007u); /* 32 words from 0x618: over 0x630 */
	g.regs[f_dl(&g, 0u) / 4u] = 0x618u;
	REFUSED(1280u, 720u, "free");
	set_dl_word(&g, 0x100u, 0x40000007u); /* NEXT 0 */
	REFUSED(1280u, 720u, "free");
	/* The third output, whose part of the line buffer no source gives. */
	for (i = 0u; i < 8u; i++) {
		set_dl_word(&g, 0x200u + i, kBoardD0[i]);
	}
	g.regs[f_ctrl(&g, 2u) / 4u] = g.regs[f_ctrl(&g, 1u) / 4u];
	g.regs[f_ctrl(&g, 1u) / 4u] = 0u;
	g.regs[f_dl(&g, 2u) / 4u] = g.regs[f_lptrs(&g, 2u) / 4u] = 0x200u;
	g.running[2] = true;
	REFUSED(1280u, 720u, "line buffer");
#undef REFUSED
}

/* The firmware moved to another list between two calls: it is found again, and it is the one
 * the native mode goes back to. */
static void test_scale_the_firmware_moved_on(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t i;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_OK);
	for (i = 0u; i < 8u; i++) {
		set_dl_word(&g, 0x200u + i, kBoardD0[i]);
	}
	g.regs[f_dl(&g, 1u) / 4u] = g.regs[f_lptrs(&g, 1u) / 4u] = 0x200u;
	CHECK(scale(&r, &sc, 1600u, 900u) == DTV_HVS_SCALE_OK);
	CHECK(r.from == 0x200u);
	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
	CHECK(r.arm.list == 0x200u && latched(&g, 1u) == 0x200u);
}

/* The flip of dtvhvs=2 and a scaled mode: the flip refuses a list that is not plain. */
static void test_flip_refuses_while_a_scaled_mode_is_on(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	struct dtv_hvs_flip fl = {};
	uint32_t before;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_OK);
	before = g.nwrites;
	CHECK(dtv_hvs_flip_test(&fl, &kOps, &g, DTV_HVS_ID_D0, 1u, OURS_ADDR, NULL, F_WAIT_MS) ==
	      DTV_HVS_FLIP_REFUSED);
	CHECK(g.nwrites == before);
}

/* ---- The scenarios: the ring of screen buffers ----------------------------------------------- */

/* The ring's lists: list i at 0x6a0 + 16 * i, ten words each. */
#define RING_LIST(i) (0x6a0u + 16u * (i))

/* The buffers of ours: each a page at least, the first two above 4 GiB, so that the address's
 * bits 39:32 are written. */
static const uint64_t kRingAddr[3] = {0x140000000ull, 0x2c0000000ull, 0x3c000000ull};

/*
 * What the ring's lists must be, word for word: the firmware's plane unscaled, as Pectin composes
 * it from the same eight words (hvs_plane.hpp, Desktop: word 4 the context word, NEXT 9, the
 * plane's END word, then the list's), with the pointer words naming the buffer.  Worked out by
 * hand for the buffers at 0x1_40000000, 0x2_c0000000 and 0x3c000000: word 5 is 0x01992000, the
 * firmware's, above its low byte, which is the address's bits 39:32 (1, 2, 0); word 6 is the bits
 * 31:0 (0x40000000, 0xc0000000, 0x3c000000).  Word 0 keeps what each layout carries in it (on D0,
 * the fixed-alpha bits), and the alpha is where each layout has it.
 */
static const uint32_t kRingD0[3][10] = {
    {0x490cc007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992001u, 0x40000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
    {0x490cc007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992002u, 0xc0000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
    {0x490cc007u, 0x00000000u, 0x0000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992000u, 0x3c000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
};
static const uint32_t kRingC0[3][10] = {
    {0x4900c007u, 0x00000000u, 0x4000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992001u, 0x40000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
    {0x4900c007u, 0x00000000u, 0x4000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992002u, 0xc0000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
    {0x4900c007u, 0x00000000u, 0x4000fff0u, 0x0437077fu, 0xc0c0c0c0u, 0x01992000u, 0x3c000000u,
     0x00001e00u, 0x80000000u, 0x80000000u},
};

/* The ring's calls, with the board's frame, on the one fake. */
static const char *ring_set(struct dtv_hvs_scaler *sc, const uint64_t *address, uint32_t count)
{
	return dtv_hvs_ring_set(sc, &kOps, &g, 0x3f400000ull, BOARD_PITCH, address, count);
}

static uint32_t ring_free(const struct dtv_hvs_scaler *sc)
{
	return dtv_hvs_ring_free(sc, &kOps, &g);
}

static bool ring_arm(const struct dtv_hvs_scaler *sc, uint32_t i)
{
	return dtv_hvs_ring_arm(sc, &kOps, &g, i);
}

static uint32_t ring_running(const struct dtv_hvs_scaler *sc)
{
	return dtv_hvs_ring_running(sc, &kOps, &g);
}

/* That the first `count` lists are those wanted and nothing else was written: the six spare
 * words of every stride, the lists past the count, and what follows are the board's filler. */
static void check_ring_words(const struct fake *f, const uint32_t want[3][10], uint32_t count)
{
	uint32_t i, j;

	for (i = 0u; i < 3u; i++) {
		for (j = 0u; j < 16u; j++) {
			CHECK(dl_word(f, RING_LIST(i) + j) ==
			      (i < count && j < 10u ? want[i][j] : 0xb0b0b0b0u));
		}
	}
	for (j = 0u; j < 16u; j++) {
		CHECK(dl_word(f, 0x6d0u + j) == 0xb0b0b0b0u);
	}
}

/* The lists of three buffers, on both layouts: thirty words, no register, no wait; and those of
 * two, the third's place left as it was. */
static void test_ring_set_writes_three_lists(void)
{
	static const uint32_t layouts[2] = {DTV_HVS_ID_D0, DTV_HVS_ID_C0};
	struct dtv_hvs_scaler sc = {};
	uint32_t values[8] = {};
	uint32_t l;

	for (l = 0u; l < 2u; l++) {
		const uint32_t (*want)[10] = l == 0u ? kRingD0 : kRingC0;

		board_reset(&g, layouts[l]);
		CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
		CHECK(sc.ready && sc.ring == 3u);
		CHECK(sc.channel == BOARD_CH && sc.original == BOARD_LIST);
		check_ring_words(&g, want, 3u);
		CHECK(g.nwrites == 30u); /* ten words a list, and nothing else */
		CHECK(lptrs_writes(&g, values, BOARD_CH) == 0u);
		CHECK(g.delays == 0u && g.slept_ms == 0u); /* no wait */
		/* The channel is as the firmware left it. */
		CHECK(latched(&g, BOARD_CH) == BOARD_LIST && armed(&g, BOARD_CH) == BOARD_LIST);
		check_board_list(&g, l == 0u ? kBoardD0 : kBoardC0);
		/* At rest, no buffer of the ring runs, and the first is free. */
		CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
		CHECK(ring_free(&sc) == 0u);
		memset(&sc, 0, sizeof(sc));

		board_reset(&g, layouts[l]);
		CHECK(ring_set(&sc, kRingAddr, 2u) == NULL);
		CHECK(sc.ring == 2u);
		check_ring_words(&g, want, 2u);
		CHECK(g.nwrites == 20u);
	}
}

/* Every doubt writes nothing, and leaves no ring. */
static void test_ring_set_refuses_and_writes_nothing(void)
{
	static const uint64_t two[2] = {kRingAddr[0], kRingAddr[1]};
	struct dtv_hvs_scaler sc = {};
	const char *why;
	uint64_t bad[3];
	uint32_t before;

#define RING_REFUSED(addresses, n, text)                                                           \
	do {                                                                                       \
		const char *why_ = ring_set(&sc, (addresses), (n));                                \
		CHECK(why_ != NULL && strstr(why_, (text)) != NULL);                               \
		CHECK(g.nwrites == 0u);                                                            \
		CHECK(sc.ring == 0u);                                                              \
		memset(&sc, 0, sizeof(sc));                                                        \
		board_reset(&g, DTV_HVS_ID_D0);                                                    \
	} while (0)

	board_reset(&g, DTV_HVS_ID_D0);
	RING_REFUSED(two, 0u, "2 to 3");
	RING_REFUSED(two, 1u, "2 to 3");
	RING_REFUSED(kRingAddr, DTV_HVS_RING_MAX + 1u, "2 to 3");
	RING_REFUSED(kRingAddr, 0xffffffffu, "2 to 3");
	RING_REFUSED(NULL, 3u, "no address");
	bad[0] = 0u;
	bad[1] = kRingAddr[1];
	bad[2] = kRingAddr[2];
	RING_REFUSED(bad, 3u, "zero");
	bad[0] = kRingAddr[0];
	bad[2] = 0x100ull << 32;
	RING_REFUSED(bad, 3u, "40 bits");
	bad[2] = kRingAddr[2] + 4u;
	RING_REFUSED(bad, 3u, "aligned");
	bad[2] = kRingAddr[2] + 4095u;
	RING_REFUSED(bad, 3u, "aligned");
	bad[2] = kRingAddr[0];
	RING_REFUSED(bad, 3u, "twice");
	bad[1] = bad[0];
	RING_REFUSED(bad, 2u, "twice");
	bad[1] = kRingAddr[1];
	bad[2] = 0x3f400000ull; /* the console's frame */
	RING_REFUSED(bad, 3u, "console's frame");
	/* The channel, as dtv_hvs_scale() finds it. */
	g.regs[DTV_HVS_VERSION / 4u] = 0x52u;
	RING_REFUSED(two, 2u, "neither layout");
	g.present = false;
	RING_REFUSED(two, 2u, "neither layout");
	g.regs[f_ctrl(&g, BOARD_CH) / 4u] &= 0x7fffffffu;
	RING_REFUSED(two, 2u, "no running channel");
	set_dl_word(&g, BOARD_LIST + 7u, 8192u);
	RING_REFUSED(two, 2u, "pitch");
	/* The list memory: a list of another channel reaches the ring's words -- from within
	 * them, or from before them -- or never ends. */
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x6a8u;
	RING_REFUSED(two, 2u, "free");
	set_dl_word(&g, 0x698u, 0x600cc007u); /* NEXT 32, from 0x698: it reaches 0x6b8 */
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x698u;
	RING_REFUSED(two, 2u, "free");
	set_dl_word(&g, 0x100u, 0x40000007u); /* the other output's list: NEXT 0, no end */
	RING_REFUSED(two, 2u, "free");
	/* One that ends before the ring does not stand in its way, and it is kept. */
	set_dl_word(&g, 0x698u, 0x41000007u); /* NEXT 1: the next word ends it, at 0x699 */
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x698u;
	CHECK(ring_set(&sc, two, 2u) == NULL);
	CHECK(sc.ring == 2u);
	CHECK(dl_word(&g, 0x698u) == 0x41000007u && dl_word(&g, 0x699u) == 0xb0b0b0b0u);
	memset(&sc, 0, sizeof(sc));
	/* A list where the third buffer's would be is inside a ring of three, and past a ring of
	 * two: the ring is then written, and the list kept. */
	board_reset(&g, DTV_HVS_ID_D0);
	set_dl_word(&g, 0x6c0u, 0x41000007u);
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x6c0u;
	RING_REFUSED(kRingAddr, 3u, "free");
	set_dl_word(&g, 0x6c0u, 0x41000007u);
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x6c0u;
	CHECK(ring_set(&sc, two, 2u) == NULL);
	CHECK(g.nwrites == 20u);
	CHECK(dl_word(&g, 0x6c0u) == 0x41000007u);
	memset(&sc, 0, sizeof(sc));
	/* A ring written already: refused, and its lists are not written again. */
	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	before = g.nwrites;
	why = ring_set(&sc, kRingAddr, 3u);
	CHECK(why != NULL && strstr(why, "already") != NULL);
	CHECK(g.nwrites == before && sc.ring == 3u);
#undef RING_REFUSED
}

/* A word that does not read back: a reason, no ring, and nothing comes of the lists that were
 * written -- until the word answers, and the ring is written from where it stopped. */
static void test_ring_set_a_word_that_does_not_read_back(void)
{
	struct dtv_hvs_scaler sc = {};
	const char *why;
	uint32_t before, i, j, values[8] = {};

	board_reset(&g, DTV_HVS_ID_D0);
	g.bad_word = RING_LIST(1) + 5u; /* the second list's address, bits 39:32 */
	why = ring_set(&sc, kRingAddr, 3u);
	CHECK(why != NULL && strstr(why, "read back") != NULL);
	CHECK(sc.ring == 0u);
	/* Two lists were written, as far as the readback went; the third was not. */
	CHECK(g.nwrites == 20u);
	for (i = 0u; i < 2u; i++) {
		for (j = 0u; j < 10u; j++) {
			CHECK(dl_word(&g, RING_LIST(i) + j) == kRingD0[i][j]);
		}
	}
	for (j = 0u; j < 16u; j++) {
		CHECK(dl_word(&g, RING_LIST(2) + j) == 0xb0b0b0b0u);
	}
	CHECK(lptrs_writes(&g, values, BOARD_CH) == 0u);
	/* No ring came of it. */
	before = g.nwrites;
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(!ring_arm(&sc, 0u));
	dtv_hvs_ring_home(&sc, &kOps, &g);
	CHECK(g.nwrites == before);
	/* The word answers again: the ring is written, and only the third list needed a write. */
	g.bad_word = 0u;
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(sc.ring == 3u && g.nwrites == before + 10u);
	check_ring_words(&g, kRingD0, 3u);
}

/* An arm is one write, of the console's channel's LPTRS alone, and no wait; the next frame
 * takes it.  Out of the ring, or without one: false, and nothing. */
static void test_ring_arm_writes_lptrs_once(void)
{
	static const uint32_t layouts[2] = {DTV_HVS_ID_D0, DTV_HVS_ID_C0};
	struct dtv_hvs_scaler sc = {};
	uint32_t before, delays, l;

	for (l = 0u; l < 2u; l++) {
		board_reset(&g, layouts[l]);
		CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
		before = g.nwrites;
		delays = g.delays;
		CHECK(ring_arm(&sc, 0u));
		CHECK(g.nwrites == before + 1u);
		CHECK(g.writes[before].off == f_lptrs(&g, BOARD_CH));
		CHECK(g.writes[before].val == RING_LIST(0));
		CHECK(g.delays == delays && g.slept_ms == 0u);
		CHECK(armed(&g, BOARD_CH) == RING_LIST(0));
		CHECK(latched(&g, BOARD_CH) == BOARD_LIST); /* the frame has not started */
		CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
		CHECK(ring_free(&sc) == 1u);
		CHECK(g.nwrites == before + 1u); /* the readings wrote nothing */
		/* The next frame takes it: buffer 0 runs, and the third armed leaves the second. */
		f_frame(&g);
		CHECK(latched(&g, BOARD_CH) == RING_LIST(0));
		CHECK(ring_running(&sc) == 0u);
		CHECK(ring_arm(&sc, 2u));
		CHECK(g.nwrites == before + 2u && g.writes[before + 1u].val == RING_LIST(2));
		CHECK(ring_free(&sc) == 1u);
		f_frame(&g);
		CHECK(ring_running(&sc) == 2u);
		/* Out of the ring: false, and nothing written. */
		CHECK(!ring_arm(&sc, 3u));
		CHECK(!ring_arm(&sc, 0xffffffffu));
		CHECK(g.nwrites == before + 2u);
		check_board_list(&g, l == 0u ? kBoardD0 : kBoardC0);
		/* Two buffers: the third is out of it. */
		board_reset(&g, layouts[l]);
		memset(&sc, 0, sizeof(sc));
		CHECK(ring_set(&sc, kRingAddr, 2u) == NULL);
		before = g.nwrites;
		CHECK(!ring_arm(&sc, 2u));
		CHECK(g.nwrites == before);
		CHECK(ring_arm(&sc, 1u));
		CHECK(g.nwrites == before + 1u);
		/* No ring, or no channel: nothing. */
		memset(&sc, 0, sizeof(sc));
		CHECK(!ring_arm(&sc, 0u));
		sc.ring = 3u; /* a count without a channel found is no ring */
		CHECK(!ring_arm(&sc, 0u));
		CHECK(g.nwrites == before + 1u);
	}
}

/* What is free: at rest every buffer is, and the first is named; one armed; one running and
 * another armed, which leaves exactly the third; the firmware's list armed while a buffer runs;
 * both busy with two buffers: none.  The readings write nothing. */
static void test_ring_free_at_rest_armed_and_running(void)
{
	struct dtv_hvs_scaler sc = {};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_free(&sc) == 0u); /* the firmware's list runs and is armed */
	CHECK(ring_arm(&sc, 1u));
	CHECK(ring_free(&sc) == 0u); /* one armed */
	CHECK(ring_arm(&sc, 0u));
	CHECK(ring_free(&sc) == 1u);
	CHECK(ring_arm(&sc, 2u));
	CHECK(ring_free(&sc) == 0u); /* the armed one alone is busy */
	f_frame(&g);
	CHECK(ring_running(&sc) == 2u);
	CHECK(ring_free(&sc) == 0u); /* one running, the same one armed */
	CHECK(ring_arm(&sc, 0u));
	CHECK(ring_free(&sc) == 1u); /* one running, another armed: exactly the third */
	CHECK(ring_arm(&sc, 1u));
	CHECK(ring_free(&sc) == 0u);
	/* The firmware's list armed, a buffer running. */
	g.regs[f_lptrs(&g, BOARD_CH) / 4u] = BOARD_LIST;
	CHECK(ring_free(&sc) == 0u);
	/* Another list of the firmware's armed: no buffer of the ring is the busier for it. */
	g.regs[f_lptrs(&g, BOARD_CH) / 4u] = 0x200u;
	CHECK(ring_free(&sc) == 0u);
	/* The firmware runs another list: the ring is not that channel's any more. */
	g.regs[f_dl(&g, BOARD_CH) / 4u] = 0x200u;
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
	/* Thirty words, five arms: the readings wrote nothing. */
	CHECK(g.nwrites == 30u + 5u);
	/* Two buffers, both busy: none. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	CHECK(ring_set(&sc, kRingAddr, 2u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	f_frame(&g);
	CHECK(ring_arm(&sc, 1u));
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	/* Without a ring: none. */
	memset(&sc, 0, sizeof(sc));
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
}

/*
 * A frame starts between the two readings of a free.  LPTRS is read first: the frame makes DL
 * name the armed list, the HVS has left the buffer that ran, and that buffer is returned, for it
 * is really free.  Read the other way round, DL would still name it, and the answer would be the
 * third -- none, with two buffers: the buffer believed busy a call longer.  The hook fires after
 * the first reading of LPTRS or DL, whichever the core reads first.
 */
static void test_ring_free_a_frame_start_between_the_reads(void)
{
	struct dtv_hvs_scaler sc = {};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	f_frame(&g);
	CHECK(ring_arm(&sc, 1u));
	/* Without the frame, 0 runs and 1 is armed: the third. */
	CHECK(ring_free(&sc) == 2u);
	g.frame_ch = BOARD_CH;
	g.head_reads = 0u;
	g.frame_after_read = 1u;
	CHECK(ring_free(&sc) == 0u);
	CHECK(g.frame_after_read == 0u); /* the frame started */
	CHECK(latched(&g, BOARD_CH) == RING_LIST(1) && armed(&g, BOARD_CH) == RING_LIST(1));
	/* The firmware's list running, a buffer armed: the frame takes it within the call, and
	 * the two others are free as before. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 1u));
	g.frame_ch = BOARD_CH;
	g.head_reads = 0u;
	g.frame_after_read = 1u;
	CHECK(ring_free(&sc) == 0u);
	CHECK(g.frame_after_read == 0u);
	CHECK(latched(&g, BOARD_CH) == RING_LIST(1));
	/* Two buffers: the one that ran is the only free one, and it is named. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	CHECK(ring_set(&sc, kRingAddr, 2u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	f_frame(&g);
	CHECK(ring_arm(&sc, 1u));
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE); /* without the frame: none */
	g.frame_ch = BOARD_CH;
	g.head_reads = 0u;
	g.frame_after_read = 1u;
	CHECK(ring_free(&sc) == 0u);
	CHECK(g.frame_after_read == 0u);
	CHECK(latched(&g, BOARD_CH) == RING_LIST(1));
}

/* Two arms before the frame starts: the first buffer is never shown, and is free as soon as the
 * second is armed. */
static void test_ring_two_arms_in_a_frame_free_the_first(void)
{
	struct dtv_hvs_scaler sc = {};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	CHECK(ring_arm(&sc, 1u));
	CHECK(armed(&g, BOARD_CH) == RING_LIST(1));
	CHECK(ring_free(&sc) == 0u);
	f_frame(&g);
	CHECK(latched(&g, BOARD_CH) == RING_LIST(1));
	CHECK(ring_running(&sc) == 1u);
	CHECK(ring_free(&sc) == 0u);
}

/* From a ring list to a scaled mode, to the native one and back to the ring, on both layouts:
 * the list that runs is known for ours, so the channel is not looked for again, and the ring
 * stays. */
static void test_ring_to_a_scaled_mode_and_back(void)
{
	static const uint32_t layouts[2] = {DTV_HVS_ID_D0, DTV_HVS_ID_C0};
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t l;

	for (l = 0u; l < 2u; l++) {
		board_reset(&g, layouts[l]);
		CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
		CHECK(ring_arm(&sc, 0u));
		f_frame(&g);
		CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_OK);
		CHECK(r.from == RING_LIST(0) && r.arm.list == 0x630u && r.arm.taken);
		CHECK(sc.ring == 3u && sc.original == BOARD_LIST);
		CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
		CHECK(r.from == 0x630u && r.arm.list == BOARD_LIST && r.arm.taken);
		CHECK(ring_arm(&sc, 1u));
		f_frame(&g);
		CHECK(ring_running(&sc) == 1u);
		CHECK(scale(&r, &sc, 1600u, 900u) == DTV_HVS_SCALE_OK);
		CHECK(r.from == RING_LIST(1) && r.arm.list == 0x630u);
		CHECK(ring_arm(&sc, 2u)); /* straight from a scaled list */
		f_frame(&g);
		CHECK(latched(&g, BOARD_CH) == RING_LIST(2));
		CHECK(sc.ring == 3u);
		check_ring_words(&g, l == 0u ? kRingD0 : kRingC0, 3u);
		check_board_list(&g, l == 0u ? kBoardD0 : kBoardC0);
	}
}

/* A scaled list armed from a ring list, and never taken: the ring list is armed again, for it is
 * the mode the caller stays in. */
static void test_ring_not_taken_rolls_back_to_the_ring_list(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t values[8] = {};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	f_frame(&g);
	g.never_latches = true;
	CHECK(scale(&r, &sc, 1280u, 720u) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(r.from == RING_LIST(0) && r.rolled_back && r.back.list == RING_LIST(0));
	CHECK(lptrs_writes(&g, values, BOARD_CH) == 3u);
	CHECK(values[0] == RING_LIST(0) && values[1] == 0x630u && values[2] == RING_LIST(0));
	/* The HVS latches nothing: the ring list still runs, and is armed. */
	CHECK(latched(&g, BOARD_CH) == RING_LIST(0) && armed(&g, BOARD_CH) == RING_LIST(0));
	CHECK(sc.ring == 3u);
}

/*
 * The firmware moved to another list: the ring's lists were built from the former one, so
 * nothing of the ring is armed, none is free, none runs; a later scale() finds the channel again
 * and the ring is dropped.  The same when the firmware's list sits where a third buffer's would
 * be, past a ring of two: that place is not ours below the count.
 */
static void test_ring_the_firmware_moved_on(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	uint32_t before, i;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	for (i = 0u; i < 8u; i++) {
		set_dl_word(&g, 0x200u + i, kBoardD0[i]);
	}
	g.regs[f_lptrs(&g, BOARD_CH) / 4u] = 0x200u;
	g.regs[f_dl(&g, BOARD_CH) / 4u] = 0x200u;
	before = g.nwrites;
	CHECK(!ring_arm(&sc, 1u));
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
	CHECK(g.nwrites == before);
	CHECK(scale(&r, &sc, 1600u, 900u) == DTV_HVS_SCALE_OK);
	CHECK(sc.ready && sc.original == 0x200u && sc.ring == 0u);
	CHECK(r.from == 0x200u);
	/* Without the ring: nothing, not even home. */
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(!ring_arm(&sc, 0u));
	before = g.nwrites;
	dtv_hvs_ring_home(&sc, &kOps, &g);
	CHECK(g.nwrites == before);
	/* The ring is set again from the new list: the words are the same, and are left alone. */
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(sc.ring == 3u && g.nwrites == before);
	CHECK(ring_arm(&sc, 2u));
	f_frame(&g);
	CHECK(latched(&g, BOARD_CH) == RING_LIST(2));

	/* Past a ring of two: the firmware's list where the third buffer's would be. */
	board_reset(&g, DTV_HVS_ID_D0);
	memset(&sc, 0, sizeof(sc));
	CHECK(ring_set(&sc, kRingAddr, 2u) == NULL);
	for (i = 0u; i < 8u; i++) {
		set_dl_word(&g, RING_LIST(2) + i, kBoardD0[i]);
	}
	g.fw2_first = RING_LIST(2);
	g.fw2_end = RING_LIST(2) + 8u;
	g.regs[f_lptrs(&g, BOARD_CH) / 4u] = RING_LIST(2);
	g.regs[f_dl(&g, BOARD_CH) / 4u] = RING_LIST(2);
	before = g.nwrites;
	CHECK(!ring_arm(&sc, 2u));
	CHECK(ring_free(&sc) == DTV_HVS_RING_NONE);
	CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
	CHECK(g.nwrites == before);
	CHECK(scale(&r, &sc, 0u, 0u) == DTV_HVS_SCALE_OK);
	CHECK(sc.original == RING_LIST(2) && sc.ring == 0u);
	CHECK(r.from == RING_LIST(2) && r.arm.list == RING_LIST(2));
}

/* The firmware's own list armed again: one write, no wait, no log. */
static void test_ring_home(void)
{
	struct dtv_hvs_scaler sc = {};
	uint32_t before, delays;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 1u));
	f_frame(&g);
	CHECK(latched(&g, BOARD_CH) == RING_LIST(1));
	before = g.nwrites;
	delays = g.delays;
	dtv_hvs_ring_home(&sc, &kOps, &g);
	CHECK(g.nwrites == before + 1u);
	CHECK(g.writes[before].off == f_lptrs(&g, BOARD_CH));
	CHECK(g.writes[before].val == BOARD_LIST);
	CHECK(armed(&g, BOARD_CH) == BOARD_LIST);
	CHECK(g.delays == delays && g.log_lines == 0u);
	f_frame(&g);
	CHECK(latched(&g, BOARD_CH) == BOARD_LIST);
	CHECK(ring_running(&sc) == DTV_HVS_RING_NONE);
	/* At rest, it is the same one write. */
	before = g.nwrites;
	dtv_hvs_ring_home(&sc, &kOps, &g);
	CHECK(g.nwrites == before + 1u && g.writes[before].val == BOARD_LIST);
	/* Without a ring: nothing. */
	memset(&sc, 0, sizeof(sc));
	dtv_hvs_ring_home(&sc, &kOps, &g);
	CHECK(g.nwrites == before + 1u);
}

/*
 * A walk of 20,000 steps -- an arm, a frame start, a free -- with a fixed seed, against a small
 * model of what runs and what is armed.  By the fake's hook, a frame also starts between the two
 * readings of one free in four.  A free names the first buffer the model has neither running nor
 * armed once the call is done -- with a frame between the readings, the armed one is the only one
 * busy, for the HVS has left the other -- and there always is one: three buffers, two at most
 * busy.
 */
static uint32_t g_seed = 0x2545f491u; /* fixed: a run is like the last */

static uint32_t rnd(uint32_t n)
{
	g_seed = g_seed * 1664525u + 1013904223u;
	return (g_seed >> 13u) % n;
}

static void test_ring_random_walk(void)
{
	struct dtv_hvs_scaler sc = {};
	uint32_t model_running = DTV_HVS_RING_NONE; /* the firmware's list runs ... */
	uint32_t model_armed = DTV_HVS_RING_NONE;   /* ... and is armed */
	uint32_t step, i, free, want, bad = 0u;
	uint32_t frees = 0u, between = 0u;
	bool hook;

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	g.frame_ch = BOARD_CH;
	for (step = 0u; step < 20000u; step++) {
		g.nwrites = 0u;
		switch (rnd(3u)) {
		case 0u:
			i = rnd(DTV_HVS_RING_MAX + 1u); /* the last is out of the ring */
			if (i < DTV_HVS_RING_MAX) {
				CHECK(ring_arm(&sc, i));
				model_armed = i;
				CHECK(g.nwrites == 1u);
			} else {
				CHECK(!ring_arm(&sc, i));
				CHECK(g.nwrites == 0u);
			}
			break;
		case 1u:
			f_frame(&g);
			model_running = model_armed;
			break;
		default:
			/* The buffer the model says is free: neither running nor armed, the running
			 * one excepted when a frame starts between the readings. */
			hook = rnd(4u) == 0u;
			want = DTV_HVS_RING_NONE;
			for (i = 0u; i < DTV_HVS_RING_MAX; i++) {
				if (i != model_armed && (hook || i != model_running)) {
					want = i;
					break;
				}
			}
			g.head_reads = 0u;
			g.frame_after_read = hook ? 1u : 0u;
			free = ring_free(&sc);
			CHECK(g.nwrites == 0u);
			frees++;
			if (hook) {
				between++;
				model_running = model_armed; /* the frame started in the call */
			}
			if (free != want) {
				bad++;
			}
			break;
		}
		/* The model is what the HVS has. */
		CHECK(latched(&g, BOARD_CH) ==
		      (model_running == DTV_HVS_RING_NONE ? BOARD_LIST : RING_LIST(model_running)));
		CHECK(armed(&g, BOARD_CH) ==
		      (model_armed == DTV_HVS_RING_NONE ? BOARD_LIST : RING_LIST(model_armed)));
	}
	CHECK(bad == 0u);
	/* Every case came up: frees, and frees with a frame between the readings. */
	CHECK(frees > 5000u);
	CHECK(between > 500u);
}

/* ---- The scenarios: the log ---------------------------------------------------------------- */

/* One line for a snapshot, with all the brief asks of it: enabled, mode, frame counter, list
 * head, and the first plane's format, position, size, pitch and address.  It begins with
 * "dtvhvs:", so that a serial log can be grepped for it, and it ends in a newline. */
static void test_format_one_line_per_channel(void)
{
	struct dtv_hvs_snapshot s = {};
	size_t before;

	fake_reset(&g, DTV_HVS_ID_C0);
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	dtv_hvs_format(&kOps, &g, &s);
	CHECK(g.log_lines == 1u);
	CHECK(strncmp(g.log, "dtvhvs: ch0: ", 13u) == 0);
	CHECK(log_has(&g, "1920x1080")); /* the output, and the plane */
	CHECK(log_has(&g, "mode 2"));
	CHECK(log_has(&g, "frcnt 37"));
	CHECK(log_has(&g, "head 0x040"));
	CHECK(log_has(&g, "list 0x040"));
	CHECK(log_has(&g, "plane 1920x1080 at 0,0"));
	CHECK(log_has(&g, "pitch 7680"));
	CHECK(log_has(&g, "addr 0x3f400000"));
	CHECK(log_has(&g, "format 7")); /* RGBA8888, by the HVS's number */
	CHECK(log_has(&g, "ctl 0x4900c007"));
	CHECK(g.log[strlen(g.log) - 1u] == '\n');
	before = strlen(g.log);

	/* A disabled channel: one line, and it says so. */
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 1u));
	dtv_hvs_format(&kOps, &g, &s);
	CHECK(g.log_lines == 2u);
	CHECK(log_after(&g, before, "dtvhvs: ch1: disabled"));
	before = strlen(g.log);

	/* A channel that is on, but whose list's first plane is not one this core decodes: one
	 * line, it says so, and it names the word that was judged -- never a made-up plane. */
	set_dl_word(&g, FW_SLOT, 0x4900c004u); /* another pixel format */
	CHECK(dtv_hvs_snapshot(&s, &kOps, &g, DTV_HVS_ID_C0, 0u));
	CHECK(!s.plane.ok);
	dtv_hvs_format(&kOps, &g, &s);
	CHECK(g.log_lines == 3u);
	CHECK(log_after(&g, before, "dtvhvs: ch0: 1920x1080"));
	CHECK(log_after(&g, before, "no linear unscaled RGBA8888 plane decoded"));
	CHECK(log_after(&g, before, "word 0 0x4900c004"));
	CHECK(!log_after(&g, before, "plane 1920x1080 at")); /* no invented plane */
	CHECK(!log_after(&g, before, "addr 0x"));

	/* Nothing is written by a log line. */
	CHECK(g.nwrites == 0u);
}

/* ---- The scenarios: underscan destination rectangle ----------------------------------------- */

/*
 * Words of a scaled plane placed in an explicit destination rectangle, worked out by hand for a
 * 1920x1080 output (filter at 0x690, port 1 line buffer 0x200):
 *   90 % ({96, 54, 1728, 972}, D0): pos 0x00360060, dst 0x03cb06bf, src 0x0437077f,
 *     HPPF 1920->1728: step 0x11c70, lost 1 -> 0x411c7061;
 *     VPPF 1080->972:  step 0x11c70, lost 0 -> 0x411c7060.
 *   75 % ({240, 135, 1440, 810}, C0): pos 0x008700f0, dst 0x0329059f, src 0x0437077f,
 *     HPPF/VPPF 4/3: step 0x15554, lost 0 -> 0x41555460.
 *   97 % ({29, 16, 1862, 1048}, D0): pos 0x0010001d, dst 0x04170745,
 *     HPPF 1920->1862: step 0x107f8, lost 1 -> 0x4107f861;
 *     VPPF 1080->1048: step 0x107d0, lost 0 -> 0x4107d060.
 */
static const uint32_t kUnderscan90D0[19] = {
    0x520c4007u, 0x00360060u, 0x0000fff0u, 0x03cb06bfu, 0x0437077fu, 0xc0c0c0c0u, 0x01992000u,
    0x3f400000u, 0x00001e00u, 0x00000200u, 0x411c7061u, 0x411c7060u, 0xc0c0c0c0u, 0x00000690u,
    0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u};
static const uint32_t kUnderscan75C0[19] = {
    0x52004007u, 0x008700f0u, 0x4000fff0u, 0x0329059fu, 0x0437077fu, 0xc0c0c0c0u, 0x01992000u,
    0x3f400000u, 0x00001e00u, 0x00000200u, 0x41555460u, 0x41555460u, 0xc0c0c0c0u, 0x00000690u,
    0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u};
static const uint32_t kUnderscan97D0[19] = {
    0x520c4007u, 0x0010001du, 0x0000fff0u, 0x04170745u, 0x0437077fu, 0xc0c0c0c0u, 0x01992000u,
    0x3f400000u, 0x00001e00u, 0x00000200u, 0x4107f861u, 0x4107d060u, 0xc0c0c0c0u, 0x00000690u,
    0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u};
/* Horizontal-only shrink (16 words, mode 4 = HPPF) and vertical-only shrink (18 words, mode 5). */
static const uint32_t kUnderscanHD0[16] = {0x4f0c4487u, 0x00000060u, 0x0000fff0u, 0x043706bfu,
					   0x0437077fu, 0xc0c0c0c0u, 0x01992000u, 0x3f400000u,
					   0x00001e00u, 0x411c7061u, 0x00000690u, 0x00000690u,
					   0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u};
static const uint32_t kUnderscanVD0[18] = {
    0x510c45a7u, 0x00360000u, 0x0000fff0u, 0x03cb077fu, 0x0437077fu, 0xc0c0c0c0u,
    0x01992000u, 0x3f400000u, 0x00001e00u, 0x00000200u, 0x411c7060u, 0xc0c0c0c0u,
    0x00000690u, 0x00000690u, 0x00000690u, 0x00000690u, 0x80000000u, 0x80000000u};

static enum dtv_hvs_scale_result scale_rect(struct dtv_hvs_scale *r, struct dtv_hvs_scaler *sc,
					    uint32_t w, uint32_t h, const struct dtv_hvs_place *dst)
{
	return dtv_hvs_scale_rect(r, sc, &kOps, &g, 0x3f400000ull, BOARD_PITCH, w, h, dst,
				  F_WAIT_MS);
}

static void test_scaled_rect_words(void)
{
	struct dtv_hvs_place d90 = {96u, 54u, 1728u, 972u};
	struct dtv_hvs_place d75 = {240u, 135u, 1440u, 810u};
	struct dtv_hvs_place d97 = {29u, 16u, 1862u, 1048u};
	struct dtv_hvs_place dh = {96u, 0u, 1728u, 1080u};
	struct dtv_hvs_place dv = {0u, 54u, 1920u, 972u};
	struct dtv_hvs_place bad;
	uint32_t words[DTV_HVS_SCALED_MAX] = {};
	uint32_t i;

	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &d90, 1920u, 1080u, 512u,
					0x690u) == 19u);
	for (i = 0u; i < 19u; i++) {
		CHECK(words[i] == kUnderscan90D0[i]);
	}
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardC0, 1920u, 1080u, &d75, 1920u, 1080u, 512u,
					0x690u) == 19u);
	for (i = 0u; i < 19u; i++) {
		CHECK(words[i] == kUnderscan75C0[i]);
	}
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &d97, 1920u, 1080u, 512u,
					0x690u) == 19u);
	for (i = 0u; i < 19u; i++) {
		CHECK(words[i] == kUnderscan97D0[i]);
	}
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &dh, 1920u, 1080u, 512u,
					0x690u) == 16u);
	for (i = 0u; i < 16u; i++) {
		CHECK(words[i] == kUnderscanHD0[i]);
	}
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &dv, 1920u, 1080u, 512u,
					0x690u) == 18u);
	for (i = 0u; i < 18u; i++) {
		CHECK(words[i] == kUnderscanVD0[i]);
	}
	/* A smaller mode (1280x720) upscaled into a 90 % underscan rectangle. */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1280u, 720u, &d90, 1920u, 1080u, 512u,
					0x690u) == 19u);
	CHECK(words[1] == 0x00360060u && words[3] == 0x03cb06bfu && words[4] == 0x02cf04ffu);
	/* Limits: NULL, empty, out of output, overflow on x + w, shrink > 1/3, bad filter. */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, NULL, 1920u, 1080u, 512u,
					0x690u) == 0u);
	bad = (struct dtv_hvs_place){96u, 54u, 0u, 972u};
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 0u);
	bad = (struct dtv_hvs_place){200u, 54u, 1728u, 972u}; /* 200 + 1728 > 1920 */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 0u);
	bad = (struct dtv_hvs_place){0xffffffffu, 0u, 1728u, 972u};
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 0u);
	bad = (struct dtv_hvs_place){321u, 180u, 1279u, 720u}; /* 1920 * 2 > 1279 * 3 */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 0u);
	bad = (struct dtv_hvs_place){320u, 180u, 1280u, 719u}; /* 1080 * 2 > 719 * 3 */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 0u);
	/* Exactly 2/3 (shrunk by one third) is the polyphase bound and passes. */
	bad = (struct dtv_hvs_place){320u, 180u, 1280u, 720u};
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &bad, 1920u, 1080u, 512u,
					0x690u) == 19u);
	/* Filter past the end of list memory. */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &d90, 1920u, 1080u, 512u,
					DTV_HVS_DLIST_WORDS - 5u) == 0u);
	/* Source or output past 4096. */
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1920u, 1080u, &d90, 4097u, 1080u, 512u,
					0x690u) == 0u);
	CHECK(dtv_hvs_build_scaled_rect(words, kBoardD0, 1921u, 1080u, &d90, 1920u, 1080u, 512u,
					0x690u) == 0u);
}

/* Arm 90 %, drag through 97 % and 75 % (alternating slots without overwriting the running list),
 * return to full native (firmware's list again, BGENB cleared), and verify ring handover. */
static void test_scale_rect_underscan_and_back(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	struct dtv_hvs_place d90 = {96u, 54u, 1728u, 972u};
	struct dtv_hvs_place d97 = {29u, 16u, 1862u, 1048u};
	struct dtv_hvs_place d75 = {240u, 135u, 1440u, 810u};
	struct dtv_hvs_place dfull = {0u, 0u, 1920u, 1080u};
	uint32_t i;

	board_reset(&g, DTV_HVS_ID_D0);
	g.bars_allowed = true;
	CHECK(ring_set(&sc, kRingAddr, 3u) == NULL);
	CHECK(ring_arm(&sc, 0u));
	f_frame(&g);
	CHECK(ring_running(&sc) == 0u);

	/* Ring -> 90 % underscan: list at 0x630, BGENB set, firmware's list untouched. */
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &d90) == DTV_HVS_SCALE_OK);
	CHECK(r.arm.list == 0x630u && latched(&g, BOARD_CH) == 0x630u);
	CHECK(f_ctrl1(&g) == 0x100u && ring_running(&sc) == DTV_HVS_RING_NONE);
	for (i = 0u; i < 19u; i++) {
		CHECK(dl_word(&g, 0x630u + i) == kUnderscan90D0[i]);
	}
	/* Drag to 97 %: alternates to 0x660 while 0x630 runs; BGENB stays set. */
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &d97) == DTV_HVS_SCALE_OK);
	CHECK(r.from == 0x630u && r.arm.list == 0x660u && f_ctrl1(&g) == 0x100u);
	for (i = 0u; i < 19u; i++) {
		CHECK(dl_word(&g, 0x660u + i) == kUnderscan97D0[i]);
	}
	/* Drag to 75 %: back to 0x630. */
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &d75) == DTV_HVS_SCALE_OK);
	CHECK(r.from == 0x660u && r.arm.list == 0x630u && f_ctrl1(&g) == 0x100u);
	/* Slider back to "Off" (full rectangle): firmware's list again, BGENB cleared. */
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &dfull) == DTV_HVS_SCALE_OK);
	CHECK(r.arm.list == BOARD_LIST && latched(&g, BOARD_CH) == BOARD_LIST);
	CHECK(f_ctrl1(&g) == 0u);
	/* Ring works again immediately. */
	CHECK(ring_arm(&sc, 1u));
	f_frame(&g);
	CHECK(ring_running(&sc) == 1u);
	check_board_list(&g, kBoardD0);
}

/* Refusals write nothing; not-taken rolls back and restores BGENB. */
static void test_scale_rect_refuses_and_not_taken(void)
{
	struct dtv_hvs_scaler sc = {};
	struct dtv_hvs_scale r = {};
	struct dtv_hvs_place d90 = {96u, 54u, 1728u, 972u};
	struct dtv_hvs_place bad_scale = {350u, 200u, 1220u, 680u};
	struct dtv_hvs_place bad_outside = {200u, 54u, 1728u, 972u};
	struct dtv_hvs_place bad_empty = {96u, 54u, 0u, 972u};

	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &bad_scale) == DTV_HVS_SCALE_REFUSED);
	CHECK(strstr(r.why, "scale factor") != NULL && g.nwrites == 0u);
	memset(&sc, 0, sizeof(sc));
	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &bad_outside) == DTV_HVS_SCALE_REFUSED);
	CHECK(strstr(r.why, "outside") != NULL && g.nwrites == 0u);
	memset(&sc, 0, sizeof(sc));
	board_reset(&g, DTV_HVS_ID_D0);
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &bad_empty) == DTV_HVS_SCALE_REFUSED);
	CHECK(strstr(r.why, "empty") != NULL && g.nwrites == 0u);
	memset(&sc, 0, sizeof(sc));
	board_reset(&g, DTV_HVS_ID_D0);
	g.regs[f_lptrs(&g, 0u) / 4u] = 0x668u;
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &d90) == DTV_HVS_SCALE_REFUSED);
	CHECK(strstr(r.why, "free") != NULL && g.nwrites == 0u);

	/* Not taken: rolls back to the firmware's list and clears BGENB. */
	memset(&sc, 0, sizeof(sc));
	board_reset(&g, DTV_HVS_ID_D0);
	g.bars_allowed = true;
	g.never_latches = true;
	CHECK(scale_rect(&r, &sc, 1920u, 1080u, &d90) == DTV_HVS_SCALE_NOT_TAKEN);
	CHECK(r.rolled_back && r.back.list == BOARD_LIST && armed(&g, BOARD_CH) == BOARD_LIST);
	CHECK(f_ctrl1(&g) == 0u);
}

/* ---- main ----------------------------------------------------------------------------------- */

int main(void)
{
	test_identify();
	test_snapshot_decodes_pectins_words();
	test_snapshot_pectins_d0_word_and_a_wide_address();
	test_snapshot_a_disabled_channel();
	test_snapshot_refuses_what_it_must();
	test_snapshot_an_empty_list();
	test_free_word_after_the_firmware_list();
	test_free_word_is_past_every_list();
	test_free_word_walks_each_plane();
	test_free_word_a_zero_word_ends_a_list();
	test_free_word_is_unknown_when_a_list_does_not_end();
	test_free_word_no_room_for_a_copy();
	test_free_word_with_no_firmware_list();
	test_flip_to_ours_and_back();
	test_flip_on_the_d0_layout();
	test_flip_holds_ours_between_the_arms();
	test_flip_refuses_a_disabled_channel();
	test_flip_refuses_an_odd_plane();
	test_flip_refuses_a_plane_too_large();
	test_flip_refuses_a_list_that_does_not_end_there();
	test_flip_builds_pectins_list_from_the_firmwares_plane();
	test_flip_refuses_an_address_too_wide();
	test_flip_refuses_when_the_channel_changed_lists();
	test_flip_gives_up_when_nothing_is_taken();
	test_flip_gives_up_when_the_counter_never_moves();
	test_flip_across_the_wrap_of_the_counter();
	test_flip_ours_taken_and_the_firmware_s_not_taken_back();
	test_flip_the_firmware_moved_on_during_the_hold();
	test_snapshot_a_plane_shorter_than_eight_words();
	test_snapshot_a_list_that_moved_under_the_read();
	test_flip_a_frame_between_a_counter_reading_and_the_arm();
	test_flip_the_copy_goes_past_a_second_firmware_list();
	test_format_one_line_per_channel();
	test_scaled_words_are_pectins();
	test_scaled_words_of_an_unscaled_picture();
	test_scaled_place();
	test_scale_to_a_mode_and_back();
	test_scale_the_output_s_size_is_the_firmware_s_list();
	test_scale_between_two_modes();
	test_scale_bars_set_the_background_and_clear_it();
	test_scale_not_taken_rolls_back();
	test_scale_not_taken_from_a_scaled_mode();
	test_scale_refuses_and_writes_nothing();
	test_scale_the_firmware_moved_on();
	test_flip_refuses_while_a_scaled_mode_is_on();
	test_ring_set_writes_three_lists();
	test_ring_set_refuses_and_writes_nothing();
	test_ring_set_a_word_that_does_not_read_back();
	test_ring_arm_writes_lptrs_once();
	test_ring_free_at_rest_armed_and_running();
	test_ring_free_a_frame_start_between_the_reads();
	test_ring_two_arms_in_a_frame_free_the_first();
	test_ring_to_a_scaled_mode_and_back();
	test_ring_not_taken_rolls_back_to_the_ring_list();
	test_ring_the_firmware_moved_on();
	test_ring_home();
	test_ring_random_walk();
	test_scaled_rect_words();
	test_scale_rect_underscan_and_back();
	test_scale_rect_refuses_and_not_taken();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
