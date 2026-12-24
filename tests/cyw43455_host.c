/*
 * A fake CYW43455 on a fake BCM2712 SDIO2 host, for a test of kexts/DtvGraphics/dtv_cyw43455.c
 * on the host: QEMU models neither the host nor the chip.  Built and run by
 * tests/test_cyw43455.py, which compiles this file with dtv_cyw43455.c included, under ASan
 * and UBSan.
 *
 * The fake answers the four register windows the core maps (the SDHCI host, its
 * configuration block, the pin controller, the GPIO controller), executes every SDIO command
 * the core issues against a card (CMD0, CMD5, CMD3, CMD7, CMD52, CMD53: byte and block
 * modes, fixed and incrementing), and behind the card's function 1 a backplane: chipcommon,
 * an EROM, the CR4, SDIO and D11 cores with their wrappers, the CR4's TCM.  Function 2 is
 * the SDPCM peer: it speaks BCDC, answers the ioctls and iovars of the bring-up, keeps the
 * sequence numbers and the credit window, and sends what the scenarios ask: escan events, a
 * glommed superframe, data frames, a truncated frame, a frame whose header does not check.
 *
 * It is strict on purpose, and fails the test on what the real device refuses or on a use
 * that would be a bug: a CMD53 whose block size is not the function's, a byte count of 0,
 * more than 511 blocks, a write to a function that is not enabled, an access to the TCM
 * before the CR4 is halted, a frame sent with no credit or a stale sequence number, a
 * download that is not read back, a wait that is not bounded (the clock of the fake does not
 * move on its own: a spin without a delay ends), a busy loop longer than 1 ms outside
 * start-up, and a log line that carries the text of a network's name.  Every check prints
 * one line on failure; the last line is "N checks, F failed".
 *
 * Nothing here is Apple's or Broadcom's: the firmware, the NVRAM and the CLM the tests load
 * are bytes of the fake's own.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>

#include "dtv_cyw43455.c"
#include "wpa2_crypto.h" /* the test's own SHA-1, HMAC-SHA1, AES-128 encrypt, key wrap */

/* ---- The fake's bounds ---------------------------------------------------------------------- */

#define F_HOST_WORDS 0x100u		 /* the SDHCI host window: 0x260 bytes */
#define F_CFG_WORDS 0x80u			 /* the configuration block: 0x200 bytes */
#define F_PIN_WORDS 0xcu			 /* the pin controller: 0x30 bytes */
#define F_GPIO_WORDS 0x10u			 /* the GPIO controller: 0x40 bytes */
#define F_F0_SIZE 0x2000u			 /* function 0: the CCCR, the FBRs, the CIS */
#define F_F1_SIZE 0x20000u			 /* function 1: the misc registers and the backplane */
#define F_BP_SIZE 0x8000000u			 /* the backplane: 0x18000000 to 0x20000000 */
#define F_TCM_BASE 0x198000u
#define F_TCM_BANKS 4u
#define F_TCM_BANK_BLOCKS 28u			 /* blocks of 8 KiB per bank */
#define F_TCM_BYTES (F_TCM_BANKS * F_TCM_BANK_BLOCKS * 8192u) /* the TCM the fake declares: 896 KiB */
#define F_LOG_SIZE (256u * 1024u)
#define F_LOG_LINES 512u
#define F_FW_BYTES (300u * 1024u + 7u)	 /* a firmware of the fake: more than 64 chunks */
#define F_CLM_BYTES 2676u			 /* the 7.45.265 CLM's size (M/cyw43455_firmware.cpp) */
#define F_RX_QUEUE 256u
#define F_STARTUP_US 12000000u			 /* what the whole bring-up may take */
#define F_WIRE_MAX 128u
#define F_TIMED_MAX 32u
#define F_OUTCOMES_MAX 8u

enum wire_kind {
	WIRE_M2 = 1,
	WIRE_M4 = 2,
	WIRE_G2 = 3,
	WIRE_KEY_PTK = 4,
	WIRE_KEY_GTK = 5,
	WIRE_JOIN = 6,
	WIRE_DISASSOC = 7,
};

struct wire_event {
	enum wire_kind kind;
	uint64_t at_us;
	uint8_t detail;
};

struct fake_timed {
	bool active;
	uint64_t at_us;
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len;
};

struct fake_join_outcome {
	uint32_t status;
	uint32_t delay_ms;
	uint32_t step_type;
	uint32_t step_status;
	uint32_t step_reason;
	bool send_early_m1;
};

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

/* ---- The card ------------------------------------------------------------------------------- */

struct fake_cis {
	uint8_t bytes[512];
	uint32_t len;
};

struct fake_core {
	uint32_t base;
	uint32_t wrapper;
	uint32_t ioctl;
	uint32_t reset;
};

struct fake {
	/* the register windows */
	/* byte-addressed: the core writes 32-bit words to some registers and 16-bit halves to
	 * others, as the SDHCI specification has them */
	uint8_t host[0x260];
	uint8_t cfg[0x200];
	uint8_t pin[0x30];
	uint8_t gpio[0x40];
	/* the clock and the budget */
	uint64_t now;
	uint64_t started;
	uint64_t last_delay_at;
	uint64_t idle_since; /* since when no delay was asked: a spin detector */
	bool started_up;
	/* the card */
	bool card_present;
	bool selected;
	uint32_t rca;
	uint32_t ocr;
	uint8_t f0[F_F0_SIZE];
	uint8_t f1[F_F1_SIZE];
	uint8_t *bp; /* the enumeration space: F_BP_SIZE bytes */
	uint8_t *tcm; /* the CR4's TCM: F_TCM_BYTES bytes */
	uint32_t f2_len; /* how much of the head frame the host has read */
	uint64_t wl_on_at; /* when WL_REG_ON rose */
	bool wl_on;
	bool f2_enabled, f1_enabled;
	uint32_t bp_window;
	/* the command in progress */
	uint32_t xfer_arg;
	uint32_t xfer_index;
	uint32_t xfer_flags;
	uint16_t xfer_mode;
	uint32_t blksize, blkcount;
	/* the command in flight */
	uint32_t pending_index, pending_arg, pending_flags;
	/* the CIS */
	struct fake_cis cis[3];
	/* the cores */
	struct fake_core cr4, sdio, d11[2];
	uint32_t chipid;
	uint32_t erom[64];
	uint32_t erom_len;
	bool cr4_halted;
	bool d11_in_reset[2];
	uint32_t cr4_cap, cr4_bankidx, cr4_bankinfo[8];
	uint32_t to_sb_data;
	uint32_t vector_written; /* the reset vector written at the backplane's address 0 */
	uint8_t event_msgs[16];
	uint32_t radio_value;
	uint32_t retry_srl, retry_lrl; /* firmware short/long retry limits (defaults 7 and 6) */
	bool scenario_refuse_retries;
	bool scenario_refuse_retries_get;
	/* the peer's counters */
	uint32_t escans_started, clm_bytes_seen, clm_chunks;
	uint32_t data_frames_rx;
	uint8_t last_data[1514];
	uint32_t last_data_len;
	uint16_t scan_sync_id;
	/* the SDPCM peer */
	uint8_t queue[F_RX_QUEUE][DTV_CYW_BUF_RX];
	uint32_t queue_len[F_RX_QUEUE];
	uint32_t queue_head, queue_tail;
	uint8_t tx_sequence_expected; /* the next sequence number the peer takes */
	uint8_t credit;		       /* the highest sequence the peer accepts */
	uint8_t last_credit_sent;
	uint32_t int_status, int_mask;
	uint32_t to_host_data;
	bool firmware_up;
	bool fw_ready_sent;
	uint32_t iovar_refuse; /* a bit per name: the iovars the scenario refuses */
	uint32_t status_refuse; /* the status the refused iovar answers */
	/* what the scenarios ask */
	bool scenario_truncate;   /* the next frame is cut after its first block */
	bool scenario_bad_header; /* the next frame's header does not check */
	bool scenario_glom;	   /* send a glommed superframe */
	bool scenario_halt;	   /* the firmware says it halted */
	bool scenario_dead;	   /* the card stops answering */
	bool scenario_irq_refused; /* the kernel gives no interrupt line */
	bool scenario_crc;	   /* the SDIO data of the next CMD53 has a CRC error */
	bool scenario_lose_credit; /* the peer never grants more credits */
	uint32_t scenario_data_frames;
	bool scenario_irq_storm; /* the card keeps DAT1 asserted after the drain */
	bool scenario_scan_timeout;
	/* ---- The access point (stage 2) --------------------------------------------------------- */
	bool ap_present;	   /* the AP answers the join */
	uint8_t ap_bssid[6];
	uint8_t ap_pmk[32];
	uint8_t ap_anonce[32];
	uint8_t ap_gtk[16];
	uint8_t ap_ptk[48];	   /* derived after M2 */
	bool ap_have_ptk;
	uint64_t ap_replay;
	uint8_t ap_rsn_ie[64];	   /* the BEACON's RSN element: M3 must repeat it */
	uint32_t ap_rsn_ie_len;
	uint8_t ap_wpaie[64];	   /* the wpaie the core sent (OURS, not the beacon's) */
	uint32_t ap_wpaie_len;
	bool ap_m3_rsn_override;	   /* the scenario: M3 carries a different RSN element */
	bool ap_ignore_m2;	   /* the attack scenarios: M2 is dropped, not answered */
	uint8_t ap_m3_rsn[64];	   /* the RSN element M3 carries when the override is on */
	uint32_t ap_m3_rsn_len;
	uint8_t ap_ssid[32];
	uint8_t ap_ssid_len;
	bool ap_joined;		   /* the join iovar was taken */
	bool ap_associated;	   /* the SET_SSID event was sent */
	bool ap_handshake_done; /* M4 was verified */
	uint32_t ap_m1_sent, ap_m3_sent, ap_g1_sent;
	uint32_t ap_m2_received, ap_m4_received, ap_g2_received, ap_mic_refused;
	uint32_t ap_keys_installed; /* the wsec_key iovars with a key */
	uint32_t ap_deauth_sent;
	bool ap_m3_without_gtk;	   /* M3 brings no group key: a G1 will */
	bool ap_early;		   /* the events and M1 come before the answer to the join */
	bool ap_deauth_on_mic;	   /* a wrong M2 is answered by a deauthentication */
	uint32_t ap_assoc_status;  /* SET_SSID's status; 0xffffffff: no event at all */
	uint32_t ap_disassoc;	   /* WLC_DISASSOC taken */
	uint8_t ap_last_m3[DTV_CYW_BUF_RX], ap_last_g1[DTV_CYW_BUF_RX];
	uint32_t ap_last_m3_len, ap_last_g1_len;
	bool key_set[4];	   /* the firmware's key slots */
	uint8_t key[4][16];
	uint32_t key_refuse;	   /* the n-th wsec_key that sets one is refused */
	bool control_pending;	   /* a command whose answer the host did not read yet */
	bool hold_flow;		   /* every frame of the peer stops the flow */
	bool ap_send_m3_twice;	   /* the scenario: M3 is retransmitted */
	bool ap_expect_mic_refusal; /* the wrong-PMK scenario: the MIC refusal is expected */
	bool ap_delay_m1;	   /* the scenario: M1 is sent only when the test asks */
	/* the EAPOL frames the AP exchanges, kept for the scenarios */
	uint8_t ap_last_m2[512];
	uint32_t ap_last_m2_len;
	uint8_t ap_last_m4[512];
	uint32_t ap_last_m4_len;
	/* wire timeline, timed events and scripted join outcomes */
	struct wire_event wire[F_WIRE_MAX];
	uint32_t wire_count;
	struct fake_timed timed[F_TIMED_MAX];
	struct fake_join_outcome join_outcomes[F_OUTCOMES_MAX];
	uint32_t join_outcome_head, join_outcome_tail;
	uint32_t ap_join_cmds;
	bool ap_join_failed;
	uint8_t ap_last_join_req[DTV_CYW_JOIN_BYTES];
	/* the statistics the test checks */
	uint32_t cmds, cmd52, cmd53, block_transfers, byte_transfers;
	uint32_t tcm_writes, tcm_reads;
	bool f2_watermark_set, mesbusy_set, devctl_set;
	uint32_t reads_before_halt;
	uint32_t credits_granted;
	uint32_t log_lines;
	char log_text[F_LOG_SIZE];
	char *log_line[F_LOG_LINES];
	uint32_t strict_count;
	bool in_startup;
	uint32_t frames_sent;
	uint32_t escan_events;
	uint32_t irq_pending;
	uint32_t irqs_delivered;
	bool mailbox_pending;
	uint8_t rx_sequence; /* the peer's own sequence on what it sends */
};

static struct fake g;
static uint32_t g_accesses;

/* ---- Checks and logging --------------------------------------------------------------------- */

/* What a real device refuses: the test fails. */
static void strict(const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	checks++;
	failures++;
	g.strict_count++;
	printf("FAIL strict: %s\n", buf);
}

static void fake_log(void *ctx, const char *fmt, va_list ap)
{
	size_t used = strlen(g.log_text);
	int n;

	(void)ctx;
	if (g.log_lines < F_LOG_LINES) {
		g.log_line[g.log_lines] = g.log_text + used;
	}
	g.log_lines++;
	n = vsnprintf(g.log_text + used, sizeof(g.log_text) - used, fmt, ap);
	if (n > 0 && used + (size_t)n + 1u < sizeof(g.log_text)) {
		g.log_text[used + (size_t)n] = '\n';
		g.log_text[used + (size_t)n + 1u] = '\0';
	}
}

/* How many log lines carry the text (a line is matched on its own, not on what follows it). */
static uint32_t log_count(const char *text)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < g.log_lines && i < F_LOG_LINES; i++) {
		const char *line = g.log_line[i];
		size_t len = strcspn(line, "\n");

		if (strlen(text) <= len && strstr(line, text) != NULL && strstr(line, text) < line + len) {
			n++;
		}
	}
	return n;
}

/* Whether the log carries the text anywhere (the name of a network must never appear). */
static bool log_has(const char *text)
{
	return strstr(g.log_text, text) != NULL;
}

/* ---- The ops of the fake -------------------------------------------------------------------- */

static volatile void *fake_map(void *ctx, uint64_t phys, uint32_t size)
{
	(void)ctx;
	(void)size;
	switch (phys) {
	case DTV_CYW_HOST_PA:
		return g.host;
	case DTV_CYW_CFG_PA:
		return g.cfg;
	case DTV_CYW_PINCTRL_PA:
		return g.pin;
	case DTV_CYW_GPIO_PA:
		return g.gpio;
	default:
		strict("a window at %llx the board does not have", (unsigned long long)phys);
		return NULL;
	}
}

static bool fake_irq_masked = true;
static uint32_t fake_irq_armed;

/* The kernel's line, enabled on registration: the card does not assert DAT1 yet, but the
 * line is live from here, and the core masks it itself. */
static int fake_irq_arm(void *ctx)
{
	(void)ctx;
	fake_irq_armed++;
	if (g.scenario_irq_refused) {
		return ENODEV;
	}
	fake_irq_masked = false;
	return 0;
}

static void fake_irq_mask(void *ctx)
{
	(void)ctx;
	if (fake_irq_masked) {
		strict("the interrupt line masked twice");
	}
	fake_irq_masked = true;
}

static void fake_irq_unmask(void *ctx)
{
	(void)ctx;
	if (!fake_irq_masked) {
		strict("the interrupt line unmasked twice");
	}
	if ((g.f0[DTV_CYW_CCCR_INT_PENDING] & 7u) != 0u && !g.scenario_irq_storm) {
		strict("the interrupt line unmasked while the card still asserts it (INTx=%02x)",
		       g.f0[DTV_CYW_CCCR_INT_PENDING]);
	}
	fake_irq_masked = false;
}

static void fake_irq_disarm(void *ctx)
{
	(void)ctx;
	fake_irq_masked = true;
	fake_irq_armed = 0;
}

static void card_appear(void);
static void timed_events_deliver(void);

static void wire_record(enum wire_kind kind, uint8_t detail)
{
	if (g.wire_count < F_WIRE_MAX) {
		g.wire[g.wire_count].kind = kind;
		g.wire[g.wire_count].at_us = g.now;
		g.wire[g.wire_count].detail = detail;
		g.wire_count++;
	}
}

static void fake_sleep(void *ctx, uint32_t us)
{
	(void)ctx;
	/* The clock moves only when the core delays: a wait that spins without a delay never ends. */
	g.now += us;
	g.idle_since = g.now;
	g_accesses = 0;
	card_appear();
	timed_events_deliver();
}

static uint64_t fake_now(void *ctx)
{
	(void)ctx;
	return g.now;
}

static int fake_blob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size)
{
	static uint8_t fw[F_FW_BYTES];
	static uint8_t nvram[] = "# The NVRAM of the fake, in the Raspberry Pi single-board format\n"
				 "manfid=0x2d0\n"
				 "prodid=0x4345\n"
				 "nocrc=1\n"
				 "boardtype=0x6e\n"
				 "boardrev=0x1301\n"
				 "# the placeholder the board's address replaces\n"
				 "macaddr=00:00:00:00:00:00\n"
				 "ccode=DE\n"
				 "rev=0\n"
				 "sromrev=11\n"
				 "vendid=0x14e4\n"
				 "devid=0x43e2\n"
				 "xtalfreq=37400\n"
				 "# a comment with a = sign\n"
				 "wme_ac_sta=15 15 3 7 1 15 32 8 0 1 15 2 0 1 15 2 0\n"
				 "\n";
	static uint8_t clm[F_CLM_BYTES];

	(void)ctx;
	if (strcmp(name, "cyw43455-fw") == 0) {
		if (fw[0] == 0u) {
			/* A reset vector in its first word, then a pattern: the download is compared
			 * byte by byte. */
			fw[0] = 0x00u;
			fw[1] = 0x20u;
			fw[2] = 0x00u;
			fw[3] = 0x00u;
			for (uint32_t i = 4; i < sizeof(fw); i++) {
				fw[i] = (uint8_t)(i * 7u + (i >> 8));
			}
		}
		*bytes = fw;
		*size = sizeof(fw);
		return 0;
	}
	if (strcmp(name, "cyw43455-nvram") == 0) {
		*bytes = nvram;
		*size = sizeof(nvram) - 1u;
		return 0;
	}
	if (strcmp(name, "cyw43455-clm") == 0) {
		if (clm[0] == 0u) {
			for (uint32_t i = 0; i < sizeof(clm); i++) {
				clm[i] = (uint8_t)(i * 13u + 5u);
			}
		}
		*bytes = clm;
		*size = sizeof(clm);
		return 0;
	}
	return ENOENT;
}

static int fake_blob_missing(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size)
{
	(void)ctx;
	(void)name;
	(void)bytes;
	(void)size;
	return ENOENT;
}

static int fake_board_revision(void *ctx, uint32_t *revision)
{
	(void)ctx;
	*revision = 0xc04171u; /* the board of the bench: Pi 5 rev 1.1, D0 */
	return 0;
}

static int fake_board_mac(void *ctx, uint8_t mac[6])
{
	(void)ctx;
	mac[0] = 0xd8u;
	mac[1] = 0x3au;
	mac[2] = 0xddu;
	mac[3] = 0x11u;
	mac[4] = 0x22u;
	mac[5] = 0x33u;
	return 0;
}

/* The wait of the thread: the card's interrupt, or the timeout (or the next scheduled event). */
static void fake_wait_irq(void *ctx, uint32_t us)
{
	(void)ctx;
	if (!g.irq_pending) {
		uint64_t target = g.now + us;

		for (uint32_t i = 0; i < F_TIMED_MAX; i++) {
			if (g.timed[i].active && g.timed[i].at_us < target) {
				target = g.timed[i].at_us;
			}
		}
		if (target > g.now) {
			g.now = target;
		}
		card_appear();
		timed_events_deliver();
	}
	g.irq_pending = 0;
	g.idle_since = g.now;
	g_accesses = 0;
}

/* ---- The register windows ------------------------------------------------------------------- */

static struct dtv_cyw43455 g_w; /* the core's state, shared with the interrupt */

static void host_status_or(uint32_t bits);
static void peer_frame(const uint8_t *frame, uint32_t len);
static void firmware_start(void);
static void dat1_update(void);

static uint32_t g_xfer_function, g_xfer_address, g_xfer_size, g_xfer_done, g_xfer_block;
static bool g_xfer_write, g_xfer_increment, g_xfer_active;
static uint8_t g_xfer[65536];
static uint32_t g_accesses; /* register accesses since the last delay: the spin detector */

static void access_tick(void)
{
	g_accesses++;
	if (g_accesses > 2000000u) {
		strict("two million register accesses without a delay: a busy loop");
		g_accesses = 0;
	}
}

static void card_interrupt(bool assert);

static uint8_t *win_bytes(volatile void *win, uint32_t off, uint32_t size)
{
	uint8_t *base;
	uint32_t limit;

	if (win == (volatile void *)g.host) {
		base = g.host;
		limit = sizeof(g.host);
	} else if (win == (volatile void *)g.cfg) {
		base = g.cfg;
		limit = sizeof(g.cfg);
	} else if (win == (volatile void *)g.pin) {
		base = g.pin;
		limit = sizeof(g.pin);
	} else if (win == (volatile void *)g.gpio) {
		base = g.gpio;
		limit = sizeof(g.gpio);
	} else {
		strict("a register window of nowhere");
		return NULL;
	}
	if (off + size > limit) {
		strict("a register access past its window (offset %x, size %u)", off, size);
		return NULL;
	}
	if ((off & (size - 1u)) != 0u) {
		strict("a register access of %u bytes at %x is not aligned", size, off);
		return NULL;
	}
	return base + off;
}

static uint32_t rd_le(const uint8_t *p, uint32_t size)
{
	uint32_t v = 0;

	for (uint32_t i = 0; i < size; i++) {
		v |= (uint32_t)p[i] << (8u * i);
	}
	return v;
}

static void wr_le(uint8_t *p, uint32_t size, uint32_t v)
{
	for (uint32_t i = 0; i < size; i++) {
		p[i] = (uint8_t)(v >> (8u * i));
	}
}

static uint32_t host_rd(uint32_t off)
{
	return rd_le(g.host + off, 4u);
}

static void host_wr(uint32_t off, uint32_t v)
{
	wr_le(g.host + off, 4u, v);
}

static void host_status_or(uint32_t bits)
{
	host_wr(DTV_CYW_SDHCI_INTSTAT, host_rd(DTV_CYW_SDHCI_INTSTAT) | bits);
}

/* The core must not spin: the clock of the fake moves only on a delay, so a poll loop without
 * one is caught here. */
static void access_tick(void);

/* ---- The card's function spaces ------------------------------------------------------------ */

static uint8_t *f0_at(uint32_t address)
{
	static bool warned;

	if (address >= F_F0_SIZE) {
		if (!warned) {
			strict("F0 address %05x is out of range", address);
			warned = true;
		}
		return NULL;
	}
	return g.f0 + address;
}

/* The block size a function was given through its FBR (0 at power-on: the default). */
static uint32_t f_block_size(uint32_t function)
{
	return (uint32_t)g.f0[0x100u * function + 0x10u] |
	       ((uint32_t)g.f0[0x100u * function + 0x11u] << 8);
}

/* The backplane address an F1 address maps to; the function's own registers answer 0. */
static uint32_t f1_to_backplane(uint32_t address)
{
	if ((address & 0x1f000u) == 0x10000u && (address & 0x7fffu) <= 0x1fu) {
		return 0u;
	}
	return g.bp_window | (address & 0x7fffu);
}

/*
 * The chip's address space, as the 43455 maps it: the TCM of the CR4 at 0x198000 (L/chip.c
 * brcmf_chip_tcm_rambase: 0x198000 for the 4345 family; M/cyw43455_firmware.cpp kTcmBase), a
 * region of its own below the enumeration base; the cores and their wrappers in the
 * enumeration space from 0x18000000; and address 0, where the reset vector goes, reached
 * through the window too.  The fake keeps two images.
 */
static uint8_t *bp_bytes(uint32_t address, uint32_t size)
{
	if (address >= F_TCM_BASE && address < F_TCM_BASE + F_TCM_BYTES &&
	    address + size <= F_TCM_BASE + F_TCM_BYTES) {
		if (!g.cr4_halted) {
			strict("a TCM access at %08x while the CR4 is not halted", address);
			return NULL;
		}
		return g.tcm + (address - F_TCM_BASE);
	}
	if (address >= DTV_CYW_BP_ENUM_BASE &&
	    address - DTV_CYW_BP_ENUM_BASE + size <= F_BP_SIZE) {
		return g.bp + (address - DTV_CYW_BP_ENUM_BASE);
	}
	strict("a backplane access at %08x, outside the chip", address);
	return NULL;
}

/* ---- The backplane -------------------------------------------------------------------------- */

static uint32_t *core_word(struct fake_core *c, uint32_t address)
{
	if (address == c->wrapper + DTV_CYW_BP_IOCTL) {
		return &c->ioctl;
	}
	if (address == c->wrapper + DTV_CYW_BP_RESET_CONTROL) {
		return &c->reset;
	}
	if (c == &g.cr4) {
		if (address == c->base + DTV_CYW_BP_CR4_CAP) {
			return &g.cr4_cap;
		}
		if (address == c->base + DTV_CYW_BP_CR4_BANK_INDEX) {
			return &g.cr4_bankidx;
		}
		if (address == c->base + DTV_CYW_BP_CR4_BANK_INFO) {
			return &g.cr4_bankinfo[g.cr4_bankidx & 7u];
		}
	}
	if (c == &g.sdio) {
		if (address == c->base + DTV_CYW_SDREG_INT_STATUS) {
			return &g.int_status;
		}
		if (address == c->base + DTV_CYW_SDREG_HOST_INT_MASK) {
			return &g.int_mask;
		}
		if (address == c->base + DTV_CYW_SDREG_TO_HOST_DATA) {
			return &g.to_host_data;
		}
	}
	return NULL;
}

static uint32_t fake_bp_read32(uint32_t address)
{
	uint32_t *w, i;
	uint8_t *m;

	if (g.scenario_dead) {
		return 0xffffffffu;
	}
	if (address == DTV_CYW_BP_ENUM_BASE + DTV_CYW_BP_CHIP_ID) {
		return g.chipid;
	}
	if (address == DTV_CYW_BP_ENUM_BASE + DTV_CYW_BP_EROM_POINTER) {
		return DTV_CYW_BP_ENUM_BASE + 0x1000u;
	}
	i = address - (DTV_CYW_BP_ENUM_BASE + 0x1000u);
	if ((address & 3u) == 0u && i < g.erom_len * 4u) {
		return g.erom[i / 4u];
	}
	w = core_word(&g.cr4, address);
	if (w == NULL) {
		w = core_word(&g.sdio, address);
	}
	if (w == NULL) {
		w = core_word(&g.d11[0], address);
	}
	if (w == NULL) {
		w = core_word(&g.d11[1], address);
	}
	if (w != NULL) {
		return *w;
	}
	if (address == 0u) {
		return g.vector_written;
	}
	m = bp_bytes(address, 4u);
	if (m == NULL) {
		return 0u;
	}
	if (address >= F_TCM_BASE) {
		g.tcm_reads++;
	}
	return rd_le(m, 4u);
}

static void cr4_update(void)
{
	/* Halted: in reset, or released with the clock on and the halt bit set.  A running
	 * CR4 whose halt bit is set stops the firmware. */
	bool halted = (g.cr4.reset & 1u) != 0u ||
		      ((g.cr4.ioctl & (DTV_CYW_BP_IOCTL_CPU_HALT | DTV_CYW_BP_IOCTL_CLK)) ==
		       (DTV_CYW_BP_IOCTL_CPU_HALT | DTV_CYW_BP_IOCTL_CLK));

	if (g.firmware_up && halted) {
		g.firmware_up = false;
	}
	g.cr4_halted = halted;
}

static void fake_bp_write32(uint32_t address, uint32_t value)
{
	uint32_t *w;
	uint8_t *m;

	if (g.scenario_dead) {
		return;
	}
	if (address == g.sdio.base + DTV_CYW_SDREG_TO_SB_MAILBOX) {
		if (value != DTV_CYW_SDREG_MAILBOX_ACK) {
			strict("the to-SB mailbox written %08x, not the acknowledge", value);
		}
		g.int_status &= ~DTV_CYW_SDREG_INT_MAILBOX_IND;
		return;
	}
	if (address == g.sdio.base + DTV_CYW_SDREG_TO_SB_DATA) {
		if ((value >> 16) != DTV_CYW_SDPCM_VERSION) {
			strict("the SDPCM version %u offered to the firmware, not %u", value >> 16,
			       DTV_CYW_SDPCM_VERSION);
		}
		g.to_sb_data = value;
		return;
	}
	if (address == g.sdio.base + DTV_CYW_SDREG_INT_STATUS) {
		/* The bring-up clears everything with all ones (M/cyw43455_firmware.cpp start_radio);
		 * after the firmware is up, an acknowledge names bits of the host mask only. */
		if (g.fw_ready_sent && (value & ~DTV_CYW_SDREG_INT_HOST_MASK) != 0u) {
			strict("an interrupt status write %08x outside the host mask", value);
		}
		g.int_status &= ~value;
		return;
	}
	struct fake_core *c = &g.cr4;

	w = core_word(&g.cr4, address);
	if (w == NULL) {
		c = &g.sdio;
		w = core_word(&g.sdio, address);
	}
	if (w == NULL) {
		c = &g.d11[0];
		w = core_word(&g.d11[0], address);
	}
	if (w == NULL) {
		c = &g.d11[1];
		w = core_word(&g.d11[1], address);
	}
	if (w != NULL) {
		bool was_halted = g.cr4_halted;

		*w = value;
		cr4_update();
		for (unsigned d = 0; d < 2u; d++) {
			g.d11_in_reset[d] = (g.d11[d].reset & 1u) != 0u;
		}
		if (c == &g.cr4 && was_halted && !g.cr4_halted) {
			firmware_start(); /* released from halt into running: the firmware boots */
		}
		return;
	}
	if (address == 0u) {
		/* The reset vector's home, below every region the chip maps. */
		g.vector_written = value;
		return;
	}
	m = bp_bytes(address, 4u);
	if (m == NULL) {
		return;
	}
	wr_le(m, 4u, value);
	if (address >= F_TCM_BASE) {
		g.tcm_writes++;
	}
}

/* ---- F1: the function's own registers ------------------------------------------------------ */

static uint8_t f1_read8(uint32_t address)
{
	if (g.scenario_dead) {
		return 0xffu;
	}
	if (address >= DTV_CYW_SB_ADDR_LOW && address <= DTV_CYW_SB_ADDR_HIGH) {
		return (uint8_t)(g.bp_window >> (8u + 8u * (address - DTV_CYW_SB_ADDR_LOW)));
	}
	if (address == DTV_CYW_SB_CHIP_CLK_CSR) {
		/* The clocks are available as soon as they are asked for; the status bits follow. */
		uint8_t v = g.f1[address];

		if ((v & DTV_CYW_SB_CLOCK_ALP_REQ) != 0u) {
			v |= DTV_CYW_SB_CLOCK_ALP_AVAIL;
		}
		if ((v & DTV_CYW_SB_CLOCK_HT_REQ) != 0u) {
			v |= DTV_CYW_SB_CLOCK_HT_AVAIL;
		}
		return v;
	}
	if (address == 0x1001fu) {
		return g.f1[address] | 1u; /* the sleep CSR: KSO reads back set once written */
	}
	return g.f1[address];
}

static void f1_write8(uint32_t address, uint8_t value)
{
	if (g.scenario_dead) {
		return;
	}
	if (address >= DTV_CYW_SB_ADDR_LOW && address <= DTV_CYW_SB_ADDR_HIGH) {
		uint32_t shift = 8u + 8u * (address - DTV_CYW_SB_ADDR_LOW);

		g.bp_window = (g.bp_window & ~(0xffu << shift)) | ((uint32_t)value << shift);
		if (g.bp_window >= DTV_CYW_BP_ENUM_BASE + F_BP_SIZE ||
		    (g.bp_window & 0x7fffu) != 0u) {
			strict("the backplane window at %08x is not a 32 KiB boundary of the chip",
			       g.bp_window);
		}
		return;
	}
	if (address == DTV_CYW_SB_WATERMARK && value == DTV_CYW_SB_F2_WATERMARK_43455) {
		g.f2_watermark_set = true;
	}
	if (address == DTV_CYW_SB_MESBUSY_CTRL && value == DTV_CYW_SB_MESBUSY_43455) {
		g.mesbusy_set = true;
	}
	if (address == DTV_CYW_SB_DEVICE_CTL && (value & DTV_CYW_SB_DEVCTL_F2_WATERMARK_ENABLE) != 0u) {
		g.devctl_set = true;
	}
	if (address == DTV_CYW_SB_FRAME_CTRL && value != 0u) {
		/* A read frame terminated: the rest of the head frame is dropped. */
		if (g.queue_head != g.queue_tail) {
			g.queue_head = (g.queue_head + 1u) % F_RX_QUEUE;
		}
		g.f2_len = 0u;
		g_xfer_active = false;
	}
	g.f1[address] = value;
}

/* ---- F2: the frames ------------------------------------------------------------------------- */

/*
 * n bytes of the head frame.  Past its end the card gives zeros: the "nothing more" indication
 * the core reads as the end of its drain.  The scenarios spoil one frame: a cut one raises
 * the data CRC error, a bad header is written wrong on purpose.
 */
static void f2_read(uint8_t *to, uint32_t n)
{
	uint32_t left;

	if (!g.f2_enabled) {
		strict("a read of F2 before the function is enabled");
		memset(to, 0, n);
		return;
	}
	if (g.queue_head == g.queue_tail) {
		memset(to, 0, n);
		return;
	}
	left = g.queue_len[g.queue_head] - g.f2_len;
	if (left == 0u) {
		memset(to, 0, n);
		g.queue_head = (g.queue_head + 1u) % F_RX_QUEUE;
		g.f2_len = 0u;
		return;
	}
	if (n > left) {
		memset(to + left, 0, n - left);
		n = left;
	}
	memcpy(to, g.queue[g.queue_head] + g.f2_len, n);
	g.f2_len += n;
	if (g.f2_len >= g.queue_len[g.queue_head]) {
		if ((g.queue[g.queue_head][5] & 15u) == DTV_CYW_SDPCM_CHANNEL_CONTROL) {
			g.control_pending = false;
		}
		/* The frame is consumed to its padded end: the next read starts the next one. */
		g.queue_head = (g.queue_head + 1u) % F_RX_QUEUE;
		g.f2_len = 0u;
		dat1_update();
	}
	if (g.scenario_truncate) {
		/* The frame's end never comes cleanly: a CRC error ends the transfer. */
		g.scenario_truncate = false;
		host_status_or(1u << 21); /* Data CRC Error */
	}
}

/* The host's frames land in a staging buffer of their own: the queue is the card's. */
static uint8_t g_tx[DTV_CYW_BUF_TX];
static uint32_t g_tx_len;

static void f2_write(const uint8_t *from, uint32_t n)
{
	if (!g.f2_enabled) {
		strict("a write to F2 before the function is enabled");
		return;
	}
	if (g_tx_len + n > sizeof(g_tx)) {
		strict("a frame of F2 longer than %u bytes", (uint32_t)sizeof(g_tx));
		g_tx_len = 0;
		return;
	}
	memcpy(g_tx + g_tx_len, from, n);
	g_tx_len += n;
}

/* ---- The commands --------------------------------------------------------------------------- */

/* The card's answers to the enumeration commands. */
static bool card_cmd(uint32_t index, uint32_t arg, uint32_t *response)
{
	*response = 0;
	g.cmds++;
	if (!g.card_present) {
		return false; /* no card: no answer */
	}
	switch (index) {
	case 0u:
		g.selected = false;
		return true;
	case 5u: {
		uint32_t functions = 2u;

		/* R4: the ready bit (31) once powered, the functions counted from F1 (30:28), no
		 * memory present (27 clear: a pure IO card), the voltages in 23:0. */
		if (arg == 0u) {
			*response = (functions << 28) | 0x00300000u;
		} else {
			*response = (1u << 31) | (functions << 28) | (arg & 0x00300000u);
		}
		return true;
	}
	case 3u:
		/* R6: the RCA, then the card status (13 bits, as R1's 12:0): ready for data (8), the
		 * state stand-by (12:9 = 3). */
		g.rca = 1u << 16;
		*response = g.rca | 0x0700u;
		return true;
	case 7u:
		/* R1 (SD Physical Layer Simplified Specification §4.10.1): 32 bits of card status,
		 * the RCA not echoed: ready for data (bit 8), CURRENT_STATE tran (bits 12:9 = 4),
		 * the rest clear.  The core refuses M/wifi_sdio_bcm2712.cpp's mask 0xfdffe008: every
		 * error bit, CSD_OVERWRITE, bits 15:13 and AKE_SEQ_ERROR. */
		if (arg != g.rca) {
			return false;
		}
		g.selected = true;
		*response = 0x00000900u;
		return true;
	default:
		strict("CMD%u is not one the core should send", index);
		return false;
	}
}

/* A CMD52 to F0 or F1: answers the byte read, or value after a write; *ok is the R5. */
static uint8_t card_rw8(bool write, uint32_t function, uint32_t address, uint8_t value, bool *ok)
{
	uint8_t *p;

	*ok = true;
	g.cmd52++;
	if (!g.selected) {
		*ok = false;
		return 0u;
	}
	if (function == 0u) {
		p = f0_at(address);
		if (p == NULL) {
			*ok = false;
			return 0u;
		}
		if (address == DTV_CYW_CCCR_IO_ENABLE && write) {
			uint8_t mask = (uint8_t)(value & 6u);

			if ((mask & 4u) != 0u && !g.fw_ready_sent) {
				strict("F2 enabled before the firmware said it is ready");
				mask &= ~4u;
			}
			g.f0[DTV_CYW_CCCR_IO_READY] = (uint8_t)((g.f0[DTV_CYW_CCCR_IO_READY] & ~6u) | mask);
			g.f1_enabled = (mask & 2u) != 0u;
			g.f2_enabled = (mask & 4u) != 0u;
		}
		if (write) {
			*p = value;
		}
		return *p;
	}
	if (function == 1u) {
		if (!g.f1_enabled) {
			strict("a CMD52 to F1 before the function is enabled");
			*ok = false;
			return 0u;
		}
		if (write) {
			f1_write8(address, value);
			return value;
		}
		return f1_read8(address);
	}
	strict("a CMD52 to function %u", function);
	*ok = false;
	return 0u;
}

/*
 * A CMD53: the argument is decoded and the function's state checked; the bytes are prepared
 * in one buffer and move through the data port word by word.  Block mode must use the block
 * size the function was given; byte mode is one block of the byte count, at most 512.
 */
static bool card_cmd53(uint32_t arg, uint32_t blksize, uint32_t blkcount)
{
	bool write = (arg & DTV_CYW_CMD53_ARG_WRITE) != 0u;
	uint32_t function = (arg >> 28) & 7u;
	bool blocks = (arg & DTV_CYW_CMD53_ARG_BLOCK_MODE) != 0u;
	uint32_t address = (arg >> 9) & 0x1ffffu;
	uint32_t count = arg & 0x1ffu;
	uint32_t block_size = blksize & 0xfffu, size = block_size * blkcount, set;

	g.cmd53++;
	if (!g.selected) {
		return false;
	}
	if (blkcount == 0u || blkcount > 511u) {
		strict("a CMD53 with a block count of %u", blkcount);
		return false;
	}
	if (blocks) {
		set = f_block_size(function);
		if (set == 0u) {
			set = function == 1u ? 64u : DTV_CYW_F2_BLOCK;
		}
		if (count != blkcount) {
			strict("a block-mode CMD53 whose count (%u) is not the block count (%u)", count, blkcount);
			return false;
		}
		if (block_size != set) {
			strict("a block-mode CMD53 of %u-byte blocks where F%u takes %u", block_size, function,
			       set);
			return false;
		}
		g.block_transfers++;
	} else {
		if (count != size || count == 0u || count > 512u) {
			strict("a byte-mode CMD53 of count %u with block size %u and %u blocks", count, block_size,
			       blkcount);
			return false;
		}
		g.byte_transfers++;
	}
	if (size > sizeof(g_xfer)) {
		strict("a CMD53 of %u bytes, more than the fake holds", size);
		return false;
	}
	if (function == 2u) {
		if (!g.f2_enabled) {
			strict("a CMD53 to F2 before the function is enabled");
			return false;
		}
	} else if (function == 1u) {
		if (!g.f1_enabled) {
			strict("a CMD53 to F1 before the function is enabled");
			return false;
		}
	} else {
		strict("a CMD53 to function %u", function);
		return false;
	}
	g_xfer_function = function;
	g_xfer_address = address;
	g_xfer_write = write;
	g_xfer_increment = (arg & DTV_CYW_CMD53_ARG_INCREMENT) != 0u;
	g_xfer_size = size;
	g_xfer_done = 0u;
	g_xfer_block = 0u;
	g_xfer_active = true;
	memset(g_xfer, 0, size);

	if (!write && function == 1u) {
		/* The bytes come from the backplane, a word at a time. */
		uint32_t a = f1_to_backplane(address);

		for (uint32_t i = 0; i < size; i += 4u) {
			uint32_t word = fake_bp_read32(a + i);

			wr_le(g_xfer + i, 4u, word);
		}
		if (getenv("FAKE_TRACE")) {
			printf("  f1 read: address %05x -> backplane %08x, %u bytes, first %08x\n", address,
			       f1_to_backplane(address), size, rd_le(g_xfer, 4u));
		}
	}
	return true;
}

/* The data port, one word at a time.  A read answers the next word (F2: from the queue); a
 * write takes it.  The last word of each block sets the next Buffer Ready; the last of all
 * sets Transfer Complete and ends the frame. */
static uint32_t data_port_read(void)
{
	uint32_t word, block_size = host_rd(DTV_CYW_SDHCI_BLKSIZE) & 0xfffu;

	if (!g_xfer_active || g_xfer_done >= g_xfer_size) {
		strict("a read of the data port with no transfer, or past its end");
		return 0u;
	}
	if (g_xfer_function == 2u) {
		f2_read((uint8_t *)&word, 4u);
	} else {
		word = rd_le(g_xfer + g_xfer_done, 4u);
	}
	g_xfer_done += 4u;
	if ((g_xfer_done % block_size) == 0u && g_xfer_done < g_xfer_size) {
		host_status_or(g_xfer_write ? DTV_CYW_SDHCI_INT_BUF_WRITE_READY
					    : DTV_CYW_SDHCI_INT_BUF_READ_READY);
	} else if (g_xfer_done >= g_xfer_size) {
		host_status_or(DTV_CYW_SDHCI_INT_TRANSFER_DONE);
		g_xfer_active = false;
	}
	return word;
}

static void data_port_write(uint32_t word)
{
	uint32_t block_size = host_rd(DTV_CYW_SDHCI_BLKSIZE) & 0xfffu;

	if (!g_xfer_active || g_xfer_done >= g_xfer_size) {
		strict("a write of the data port with no transfer, or past its end");
		return;
	}
	wr_le(g_xfer + g_xfer_done, 4u, word);
	g_xfer_done += 4u;
	if (g_xfer_function == 2u) {
		f2_write(g_xfer + g_xfer_done - 4u, 4u);
	}
	if ((g_xfer_done % block_size) == 0u && g_xfer_done < g_xfer_size) {
		host_status_or(DTV_CYW_SDHCI_INT_BUF_WRITE_READY);
	} else if (g_xfer_done >= g_xfer_size) {
		if (g_xfer_function == 1u) {
			/* An F1 write reaches the backplane now, a word at a time. */
			uint32_t a = f1_to_backplane(g_xfer_address);

			if (getenv("FAKE_TRACE")) {
				printf("  f1 write: address %05x -> backplane %08x, %u bytes, first %08x\n",
				       g_xfer_address, a, g_xfer_size, rd_le(g_xfer, 4u));
			}
			for (uint32_t i = 0; i < g_xfer_size; i += 4u) {
				fake_bp_write32(a + i, rd_le(g_xfer + i, 4u));
			}
		} else {
			peer_frame(g_tx, g_tx_len);
			g_tx_len = 0u;
		}
		host_status_or(DTV_CYW_SDHCI_INT_TRANSFER_DONE);
		g_xfer_active = false;
	}
}

/* ---- The register entry points -------------------------------------------------------------- */

static _Thread_local unsigned fake_held; /* how many times this thread holds the lock */
/* the lock of the GPIO and pin-controller words the Bluetooth driver shares (DtvRadioPins.h):
 * how many times this thread holds it, and the writes of those words made under it */
static _Thread_local unsigned fake_shared_held;
static unsigned fake_shared_writes;

static uint32_t fake_rdN(void *ctx, volatile void *win, uint32_t off, uint32_t size)
{
	if (fake_held != 0u) {
		strict("a register read under the lock");
	}
	uint8_t *p;

	(void)ctx;
	access_tick();
	p = win_bytes(win, off, size);
	if (p == NULL) {
		return size == 4u ? 0xffffffffu : 0xffffu;
	}
	if (win == (volatile void *)g.host && off == DTV_CYW_SDHCI_DATA) {
		return data_port_read();
	}
	if (win == (volatile void *)g.host && off == DTV_CYW_SDHCI_INTSTAT) {
		/* The card interrupt bit: set while the card asserts DAT1 and the line is not masked. */
		uint32_t v = rd_le(p, size);
		bool asserted = (g.f0[DTV_CYW_CCCR_INT_PENDING] & 7u) != 0u &&
				(g.f0[DTV_CYW_CCCR_INT_ENABLE] & 7u) != 0u && !fake_irq_masked;

		return asserted ? (v | DTV_CYW_SDHCI_INT_CARD_INT) : (v & ~DTV_CYW_SDHCI_INT_CARD_INT);
	}
	return rd_le(p, size);
}

static uint32_t fake_rd32(void *ctx, volatile void *win, uint32_t off)
{
	return fake_rdN(ctx, win, off, 4u);
}

static uint16_t fake_rd16(void *ctx, volatile void *win, uint32_t off)
{
	return (uint16_t)fake_rdN(ctx, win, off, 2u);
}

static void card_interrupt(bool assert)
{
	if (assert) {
		g.irq_pending = 1u;
		g.irqs_delivered++;
		dtv_cyw43455_interrupt(&g_w);
	}
}

/* What the card has pending decides DAT1: the fake asserts it when a frame is queued and the
 * card's interrupt is enabled, and the core's thread is woken when the line is not masked. */
static void dat1_update(void)
{
	bool pending = (g.queue_head != g.queue_tail || g.mailbox_pending) &&
		       (g.f0[DTV_CYW_CCCR_INT_ENABLE] & 7u) != 0u && g.firmware_up;

	g.f0[DTV_CYW_CCCR_INT_PENDING] = pending ? DTV_CYW_CCCR_INT_FUNC1 : 0u;
	if (pending && !fake_irq_masked) {
		card_interrupt(true);
	}
}

/* The clock register: the reset bits read 0 as soon as they are written (the reset is done),
 * the stable bit follows the enable. */
static void clock_written(uint32_t val)
{
	uint32_t v = val & ~0xff000000u;

	if ((val & 0xff000000u) != 0u) {
		/* a reset of the host: the card keeps its state, the host forgets its command */
		g_xfer_active = false;
	}
	if ((v & 1u) != 0u) {
		v |= 2u; /* the internal clock is stable at once */
	}
	wr_le(g.host + DTV_CYW_SDHCI_CLOCK, 4u, v);
}

static void fake_wrN(void *ctx, volatile void *win, uint32_t off, uint32_t val, uint32_t size)
{
	uint8_t *p;
	uint32_t index, arg, response;
	bool ok, write;

	(void)ctx;
	access_tick();
	p = win_bytes(win, off, size);
	if (p == NULL) {
		return;
	}
	if (win == (volatile void *)g.host) {
		if (off == DTV_CYW_SDHCI_DATA) {
			data_port_write(val);
			return;
		}
		if (off == DTV_CYW_SDHCI_INTSTAT) {
			/* RW1C; the card interrupt bit is cleared by the card, not by the host. */
			wr_le(p, 4u, rd_le(p, 4u) & ~(val & ~DTV_CYW_SDHCI_INT_CARD_INT));
			return;
		}
		if (off == DTV_CYW_SDHCI_CLOCK) {
			clock_written(val);
			return;
		}
		if (off == DTV_CYW_SDHCI_XFER) {
			index = val >> 24;
			arg = rd_le(g.host + DTV_CYW_SDHCI_ARGUMENT, 4u);
			wr_le(p, 4u, val);
			ok = true;
			response = 0;
			if (index == 52u) {
				uint32_t function = (arg >> 28) & 7u, address = (arg >> 9) & 0x1ffffu;
				uint8_t value;

				write = (arg & DTV_CYW_CMD52_ARG_WRITE) != 0u;
				value = card_rw8(write, function, address, (uint8_t)arg, &ok);
				response = ok ? (uint32_t)value : DTV_CYW_R5_ERRORS;
			} else if (index == 53u) {
				ok = card_cmd53(arg, rd_le(g.host + DTV_CYW_SDHCI_BLKSIZE, 4u) & 0xfffu,
						rd_le(g.host + DTV_CYW_SDHCI_BLKSIZE, 4u) >> 16);
				response = ok ? 0u : DTV_CYW_R5_ERRORS;
			} else {
				ok = card_cmd(index, arg, &response);
			}
			wr_le(g.host + DTV_CYW_SDHCI_RESP0, 4u, response);
			if (!ok) {
				host_status_or(1u << 16); /* Command Timeout Error */
				return;
			}
			host_status_or(DTV_CYW_SDHCI_INT_CMD_DONE);
			if (index == 7u) {
				host_status_or(DTV_CYW_SDHCI_INT_TRANSFER_DONE);
			}
			if (index == 53u && g_xfer_active) {
				host_status_or(g_xfer_write ? DTV_CYW_SDHCI_INT_BUF_WRITE_READY
							    : DTV_CYW_SDHCI_INT_BUF_READ_READY);
			}
			return;
		}
		if (off == DTV_CYW_SDHCI_INTSIGEN) {
			/* The signal enable of the card interrupt is the line: masked means 0. */
			if ((val & DTV_CYW_SDHCI_INT_CARD_INT) != 0u && !fake_irq_masked) {
				strict("the card interrupt signalled while the line is masked");
			}
		}
		wr_le(p, size, val);
		return;
	}
	if (win == (volatile void *)g.gpio || win == (volatile void *)g.pin) {
		/* the words the Bluetooth driver changes too (BT_ON against WL_ON): one lock for
		 * both */
		if (fake_shared_held == 0u) {
			strict("a GPIO or pin-controller word is written without the shared lock");
		}
		fake_shared_writes++;
	}
	if (win == (volatile void *)g.gpio && off == GPIO_DATA) {
		wr_le(p, size, val);
		if ((val & WL_ON_BIT) != 0u && !g.wl_on) {
			g.wl_on = true;
			g.wl_on_at = g.now;
		} else if ((val & WL_ON_BIT) == 0u && g.wl_on) {
			g.wl_on = false;
			g.card_present = false;
			g.selected = false;
			g.f1_enabled = g.f2_enabled = false;
			g.firmware_up = false;
			g.fw_ready_sent = false;
			g.queue_head = g.queue_tail = 0u;
			g.mailbox_pending = false;
		}
		return;
	}
	wr_le(p, size, val);
}

static void fake_wr32(void *ctx, volatile void *win, uint32_t off, uint32_t val)
{
	fake_wrN(ctx, win, off, val, 4u);
}

static void fake_wr16(void *ctx, volatile void *win, uint32_t off, uint16_t val)
{
	fake_wrN(ctx, win, off, val, 2u);
}

/* ---- The SDPCM peer ------------------------------------------------------------------------- */

/* The card appears once WL_REG_ON has been high for its 150 ms: checked on every delay. */
static void card_appear(void)
{
	if (g.wl_on && !g.card_present && g.now - g.wl_on_at >= DTV_CYW_WL_ON_DELAY_US) {
		g.card_present = true;
	}
}

/*
 * A frame is queued for the host: DAT1 asserts once the card's interrupt is enabled.  The
 * dongle pads what it sends, so that the host's 64-byte first read never crosses into the
 * next frame: a frame of at most 64 bytes is padded to 64, a longer one to a word (M/
 * cyw43455_control.hpp sdpcm_remaining: a frame of at most kSdpcmFirstRead has no tail, a
 * longer one a tail rounded to blocks or to words).
 */
static void queue_push_padded(const uint8_t *frame, uint32_t len, uint32_t padded)
{
	uint32_t next = (g.queue_tail + 1u) % F_RX_QUEUE;

	if (next == g.queue_head || padded > sizeof(g.queue[0])) {
		strict("the fake's receive queue overflows");
		return;
	}
	memset(g.queue[g.queue_tail], 0, sizeof(g.queue[0]));
	memcpy(g.queue[g.queue_tail], frame, len);
	g.queue_len[g.queue_tail] = padded;
	g.queue_tail = next;
	g.frames_sent++;
	g.int_status |= DTV_CYW_SDREG_INT_FRAME_IND;
	dat1_update();
}

static void queue_push(const uint8_t *frame, uint32_t len)
{
	uint32_t padded = len <= DTV_CYW_SDPCM_FIRST_READ ? DTV_CYW_SDPCM_FIRST_READ : (len + 3u) & ~3u;

	queue_push_padded(frame, len, padded);
}

static void timed_push(uint64_t at_us, const uint8_t *frame, uint32_t len)
{
	if (at_us <= g.now) {
		queue_push(frame, len);
		return;
	}
	for (uint32_t i = 0; i < F_TIMED_MAX; i++) {
		if (!g.timed[i].active) {
			g.timed[i].active = true;
			g.timed[i].at_us = at_us;
			memcpy(g.timed[i].frame, frame, len);
			g.timed[i].len = len;
			return;
		}
	}
	strict("the fake's timed event queue overflows");
}

static void timed_events_deliver(void)
{
	for (uint32_t i = 0; i < F_TIMED_MAX; i++) {
		if (g.timed[i].active && g.timed[i].at_us <= g.now) {
			g.timed[i].active = false;
			/* Stamp current dongle credit/flow at actual transmit time. */
			if (g.timed[i].len >= DTV_CYW_SDPCM_HEADER) {
				g.timed[i].frame[8] = g.hold_flow ? 1u << 2 : 0u;
				g.timed[i].frame[9] = g.credit;
			}
			queue_push(g.timed[i].frame, g.timed[i].len);
		}
	}
}

/* Builds an SDPCM frame of a channel: header, payload; the credit and the flow are the peer's. */
static uint32_t sdpcm_frame(uint8_t *out, uint8_t channel, const uint8_t *payload, uint32_t len)
{
	uint32_t size = DTV_CYW_SDPCM_HEADER + len;
	uint8_t sequence = g.rx_sequence++;

	store_le16(out, (uint16_t)size);
	store_le16(out + 2, (uint16_t)~(uint16_t)size);
	for (unsigned i = 4; i < DTV_CYW_SDPCM_HEADER; i++) {
		out[i] = 0;
	}
	out[4] = sequence;
	out[5] = channel;
	out[7] = DTV_CYW_SDPCM_HEADER;
	out[8] = g.hold_flow ? 1u << 2 : 0u; /* the per-priority flow control: best effort held, or none */
	out[9] = g.credit; /* the host's credit: the highest sequence we take */
	memcpy(out + DTV_CYW_SDPCM_HEADER, payload, len);
	return size;
}

/* A BCDC response on the control channel. */
static void send_response(uint32_t command, uint16_t id, const uint8_t *data, uint32_t len)
{
	uint8_t payload[DTV_CYW_BCDC_HEADER + DTV_CYW_CONTROL_PAYLOAD_MAX];
	uint8_t frame[DTV_CYW_SDPCM_HEADER + DTV_CYW_BCDC_HEADER + DTV_CYW_CONTROL_PAYLOAD_MAX];
	uint32_t size;

	store_le32(payload, command);
	store_le32(payload + 4, len);
	store_le32(payload + 8, ((uint32_t)id << 16) | (g.status_refuse != 0u ? DTV_CYW_BCDC_ERROR : 0u));
	store_le32(payload + 12, g.status_refuse);
	g.status_refuse = 0;
	if (len != 0u) {
		memcpy(payload + DTV_CYW_BCDC_HEADER, data, len);
	}
	size = sdpcm_frame(frame, DTV_CYW_SDPCM_CHANNEL_CONTROL, payload,
			   len == 0u ? DTV_CYW_BCDC_HEADER : DTV_CYW_BCDC_HEADER + len);
	queue_push(frame, size);
}

/* The iovars the bring-up asks for; the values of the fake. */
static const char k_version[] = "7.45.265 (fake) wl0: Feb 27 2027 00:00:00\n";
static uint8_t k_mac[6] = { 0xd8, 0x3a, 0xdd, 0x11, 0x22, 0x34 };

static bool iovar_get(const char *name, uint8_t *data, uint32_t bytes, uint32_t *len)
{
	*len = 0;
	(void)bytes;
	if (strcmp(name, "ver") == 0) {
		*len = (uint32_t)strlen(k_version);
		memcpy(data, k_version, *len);
		return true;
	}
	if (strcmp(name, "cur_etheraddr") == 0) {
		memcpy(data, k_mac, 6);
		*len = 6;
		return true;
	}
	if (strcmp(name, "event_msgs") == 0) {
		memset(data, 0, 16);
		*len = 16;
		return true;
	}
	if (strcmp(name, "scan_ver") == 0) {
		store_le32(data, 2u);
		*len = 4;
		return true;
	}
	if (strcmp(name, "country") == 0) {
		memset(data, 0, 12);
		data[0] = 'D';
		data[1] = 'E';
		*len = 12;
		return true;
	}
	if (strcmp(name, "clmload_status") == 0) {
		store_le32(data, 0u);
		*len = 4;
		return true;
	}
	return false;
}

/* The scan the fake answers: three networks, one glommed with the second, an event each. */
static uint8_t scan_bss[3][160];
static uint32_t scan_bss_len[3];

static void scan_bss_build(void)
{
	/* an RSN IE: id 48, 20 bytes (version, group cipher, one pairwise, one AKM, caps) */
	static const uint8_t rsnie[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
	/* a WPA IE: the vendor id 221, 22 bytes (the OUI 00:50:f2, type 1, then the suites) */
	static const uint8_t wpaie[] = {221, 22, 0, 0x50, 0xf2, 1, 1, 0, 0, 0x50, 0xf2, 2, 1, 0, 0, 0x50, 0xf2, 4, 1, 0, 0, 0x50, 0xf2, 2};
	const uint8_t *ies[3] = {rsnie, NULL, wpaie};
	const uint8_t ie_len[3] = {sizeof(rsnie), 0, sizeof(wpaie)};
	const uint8_t oui[3][3] = {{0xd8, 0x3a, 0xdd}, {0x00, 0x1a, 0x11}, {0xf0, 0x9f, 0xc2}};
	const uint8_t ssid_len[3] = {13, 0, 32};
	const uint8_t channel[3] = {6, 44, 11};

	for (unsigned n = 0; n < 3u; n++) {
		uint8_t *b = scan_bss[n];
		uint32_t len = DTV_CYW_BSS_INFO_MIN + ie_len[n];

		memset(b, 0, len);
		store_le32(b, 109);
		store_le32(b + 4, len);
		memcpy(b + 8, oui[n], 3);
		b[11] = 0x22;
		b[12] = 0x33;
		b[13] = (uint8_t)(0x40u + n);
		store_le16(b + 14, 100);
		store_le16(b + 16, n == 1u ? 0x0001u : 0x0021u); /* ESS; the privacy bit stays clear */
		b[18] = ssid_len[n];
		memset(b + 19, 'N', ssid_len[n]); /* a name of the fake: must never be logged */
		store_le16(b + 72, (uint16_t)(n == 1u ? (0xc100u | 44u) : 0x0100u | channel[n]));
		store_le16(b + 78, (uint16_t)(int16_t)(-45 - (int16_t)(n * 10)));
		b[88] = channel[n];
		store_le16(b + 116, DTV_CYW_BSS_INFO_MIN);
		store_le32(b + 120, ie_len[n]);
		if (ie_len[n] != 0u) {
			memcpy(b + DTV_CYW_BSS_INFO_MIN, ies[n], ie_len[n]);
		}
		scan_bss_len[n] = len;
	}
}

static void store_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void store_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/*
 * One ESCAN_RESULT event as the firmware sends it: the Ethernet header (14), the Broadcom
 * header (10), the event message (48, big-endian), then the data: the escan result (12) and
 * the BSS record.  On the event channel behind a BDC header (4).
 */
static uint32_t escan_event(uint8_t *out, uint16_t sync_id, uint32_t status, uint32_t n)
{
	uint8_t *m = out + 24;
	uint8_t *d = out + DTV_CYW_EVENT_HEADER;
	uint32_t result_len, total;

	memset(out, 0, DTV_CYW_EVENT_HEADER);
	/* The Broadcom header at 14 (L/fweh.h struct brcm_ethhdr): the subtype (2), the length
	 * (2), the version (1), the OUI 00:10:18 (3), the user subtype (2). */
	store_be16(out + 14, DTV_CYW_EVENT_SUBTYPE_VENDOR);
	out[18] = 1;
	out[19] = 0x00;
	out[20] = 0x10;
	out[21] = 0x18;
	store_be16(out + 22, 1);
	/* the event message (L/fweh.h struct brcmf_event_msg_be) */
	store_be16(m, 1); /* version */
	store_be16(m + 2, status == DTV_CYW_EVENT_STATUS_PARTIAL ? 2u : 0u);
	store_be32(m + 4, DTV_CYW_EVENT_ESCAN_RESULT);
	store_be32(m + 8, status);
	store_be32(m + 12, 0); /* reason */
	store_be32(m + 16, 0); /* auth type */
	result_len = DTV_CYW_ESCAN_RESULT_HEADER +
		     (status == DTV_CYW_EVENT_STATUS_PARTIAL ? scan_bss_len[n] : 0u);
	store_be32(m + 20, result_len); /* datalen */
	m[46] = 0; /* ifidx */
	m[47] = 0; /* bsscfgidx */
	/* the data: the escan result */
	store_le32(d, result_len);
	store_le32(d + 4, 109);
	store_le16(d + 8, sync_id);
	store_le16(d + 10, status == DTV_CYW_EVENT_STATUS_PARTIAL ? 1u : 0u);
	if (status == DTV_CYW_EVENT_STATUS_PARTIAL) {
		memcpy(d + DTV_CYW_ESCAN_RESULT_HEADER, scan_bss[n], scan_bss_len[n]);
	}
	total = DTV_CYW_EVENT_HEADER + result_len;
	/* the Ethernet header: a BDC frame carries it; the type is the Broadcom ILP. */
	store_be16(out + 12, DTV_CYW_EVENT_ETHERTYPE);
	return total;
}

/* An event frame on the event channel, behind its BDC header. */
static uint32_t event_frame(uint8_t *out, uint16_t sync_id, uint32_t status, uint32_t n)
{
	uint8_t eth[DTV_CYW_EVENT_HEADER + 256];
	uint32_t len = escan_event(eth, sync_id, status, n);
	uint8_t bdc[4] = { 0x20, 0, 0, 0 };
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + sizeof(eth)];

	memcpy(frame + DTV_CYW_SDPCM_HEADER, bdc, 4);
	memcpy(frame + DTV_CYW_SDPCM_HEADER + 4, eth, len);
	return sdpcm_frame(out, DTV_CYW_SDPCM_CHANNEL_EVENT, frame + DTV_CYW_SDPCM_HEADER, 4u + len);
}

/* A data frame on the data channel, behind its BDC header: an Ethernet frame of the fake. */
static uint32_t data_frame(uint8_t *out, uint32_t n)
{
	uint8_t payload[4 + 60];
	uint8_t bdc[4] = { 0x20, 0, 0, 0 };

	memcpy(payload, bdc, 4);
	memset(payload + 4, 0, 60);
	/* the Ethernet frame: a destination, a source, the type IPv4, then the marker */
	payload[4] = 0x01;
	payload[5] = 0x02;
	payload[6] = 0x03;
	payload[7] = 0x04;
	payload[8] = 0x05;
	payload[9] = 0x06;
	store_be16(payload + 16, 0x0800);
	payload[18] = (uint8_t)n; /* the Ethernet frame's byte 14: the first after its header */
	return sdpcm_frame(out, DTV_CYW_SDPCM_CHANNEL_DATA, payload, sizeof(payload));
}

/*
 * A glommed superframe (M/cyw43455_link.cpp receive_glom, M/cyw43455_control.hpp
 * validate_sdpcm_glom).  The dongle sends a descriptor frame first: on the glom channel, its
 * descriptor bit set, two bytes per subframe giving a length -- the first one counts the
 * superframe's own header.  Then the superframe: its header on the glom channel, its size
 * the whole of it (header and subframes), the subframes back to back each with its own
 * header, padded to a block.  The host reads round_block(sum) bytes for it.
 */
static void glom_push(uint16_t sync_id, uint32_t n)
{
	uint8_t sub[2][DTV_CYW_SDPCM_HEADER + 4u + DTV_CYW_EVENT_HEADER + 256];
	uint32_t len[2], total;
	uint8_t descriptor[DTV_CYW_SDPCM_HEADER + 4u];
	static uint8_t superframe[2u * (DTV_CYW_SDPCM_HEADER + 4u + DTV_CYW_EVENT_HEADER + 256) + 512u];

	len[0] = event_frame(sub[0], sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, n);
	len[1] = data_frame(sub[1], n);
	total = DTV_CYW_SDPCM_HEADER + len[0] + len[1];
	/* the descriptor frame: the lengths, the first with the superframe's header */
	store_le16(descriptor, (uint16_t)(DTV_CYW_SDPCM_HEADER + 4u));
	store_le16(descriptor + 2, (uint16_t)~(uint16_t)(DTV_CYW_SDPCM_HEADER + 4u));
	memset(descriptor + 4, 0, 8);
	descriptor[4] = g.rx_sequence++;
	descriptor[5] = 0x80u | DTV_CYW_SDPCM_CHANNEL_GLOM;
	descriptor[7] = DTV_CYW_SDPCM_HEADER;
	descriptor[9] = g.credit;
	store_le16(descriptor + 12, (uint16_t)(DTV_CYW_SDPCM_HEADER + len[0]));
	store_le16(descriptor + 14, (uint16_t)len[1]);
	queue_push(descriptor, DTV_CYW_SDPCM_HEADER + 4u);
	/* the superframe */
	memset(superframe, 0, sizeof(superframe));
	store_le16(superframe, (uint16_t)total);
	store_le16(superframe + 2, (uint16_t)~(uint16_t)total);
	superframe[4] = g.rx_sequence++;
	superframe[5] = DTV_CYW_SDPCM_CHANNEL_GLOM;
	superframe[7] = DTV_CYW_SDPCM_HEADER;
	superframe[9] = g.credit;
	memcpy(superframe + DTV_CYW_SDPCM_HEADER, sub[0], len[0]);
	memcpy(superframe + DTV_CYW_SDPCM_HEADER + len[0], sub[1], len[1]);
	queue_push_padded(superframe, total, (total + DTV_CYW_F2_BLOCK - 1u) & ~(DTV_CYW_F2_BLOCK - 1u));
}

/* ---- What the peer does with the host's frames ---------------------------------------------- */


/* The firmware starts when the CR4 is released running with the firmware in its TCM: its
 * mailbox says it is ready, then it answers. */
static void firmware_start(void)
{
	uint32_t vector;

	if (g.fw_ready_sent) {
		return;
	}
	/* The firmware is in the TCM when its reset vector (the first word of the image) is also
	 * written at the backplane's address 0, and the image's first bytes are there. */
	vector = rd_le(g.tcm, 4u);
	if (vector == 0u || !g.vector_written || g.vector_written != vector) {
		strict("the CR4 released with no firmware in the TCM (vector %08x at the TCM base, %08x at 0)",
		       vector, g.vector_written);
		return;
	}
	g.firmware_up = true;
	g.fw_ready_sent = true;
	g.to_host_data = DTV_CYW_SDREG_MAILBOX_DEVREADY | DTV_CYW_SDREG_MAILBOX_FWREADY |
			 (DTV_CYW_SDPCM_VERSION << 16);
	g.int_status |= DTV_CYW_SDREG_INT_MAILBOX_IND;
	g.mailbox_pending = true;
	/* The peer starts with credit 4: the host may send sequences 0..3 before an answer. */
	g.credit = DTV_CYW_SDPCM_CREDIT_START;
	g.tx_sequence_expected = 0;
	dat1_update();
}


/* The escan: the firmware sends its results, the last event ends the scan. */
static void escan_run(void)
{
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + DTV_CYW_EVENT_HEADER + 256];
	uint32_t len;

	g.escans_started++;
	if (g.scenario_scan_timeout) {
		return; /* the firmware never answers: the host must time the scan out */
	}
	if (g.scenario_glom) {
		/* The second result arrives glommed with a data frame. */
		len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, 0);
		queue_push(frame, len);
		glom_push(g.scan_sync_id, 1);
		len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, 2);
		queue_push(frame, len);
		len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_SUCCESS, 0);
		queue_push(frame, len);
		g.escan_events += 4u;
		return;
	}
	for (uint32_t n = 0; n < 3u; n++) {
		len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, n);
		queue_push(frame, len);
		g.escan_events++;
	}
	len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_SUCCESS, 0);
	queue_push(frame, len);
	g.escan_events++;
}

/* ---- The access point (stage 2) -------------------------------------------------------------
 *
 * The AP of the fake runs the authenticator's side of the four-way and group handshakes with
 * the test's own crypto (tests/wpa2_crypto.h), not the core's: its PTK is derived with its own
 * PRF, its MICs are its own HMAC-SHA1, its GTK is wrapped with its own AES-128 encrypt.  It
 * answers the join iovar, sends the SET_SSID event and M1, takes M2, sends M3, takes M4, sends
 * G1, takes G2, and records the wsec_key installations.
 */

/* Initialises the AP with its PMK, BSSID, SSID and RSN element. */
static void ap_init(const uint8_t pmk[32], const uint8_t bssid[6], const uint8_t *ssid,
		    uint8_t ssid_len, const uint8_t *rsn_ie, uint32_t rsn_ie_len)
{
	g.ap_present = true;
	memcpy(g.ap_pmk, pmk, 32);
	memcpy(g.ap_bssid, bssid, 6);
	memcpy(g.ap_ssid, ssid, ssid_len);
	g.ap_ssid_len = ssid_len;
	memcpy(g.ap_rsn_ie, rsn_ie, rsn_ie_len);
	g.ap_rsn_ie_len = rsn_ie_len;
	for (unsigned i = 0; i < 32u; i++) g.ap_anonce[i] = (uint8_t)(0xa0u + i);
	for (unsigned i = 0; i < 16u; i++) g.ap_gtk[i] = (uint8_t)(0x50u + i * 3u);
	g.ap_replay = 1;
}

/* Derives the AP's PTK from the SNonce of an M2 (the test's own PRF, not the core's). */
static void ap_derive_ptk(const uint8_t snonce[32], const uint8_t spa[6])
{
	static const uint8_t label[] = "Pairwise key expansion";
	uint8_t msg[23u + 76u + 1u];
	uint8_t block[20];
	const uint8_t *first = memcmp(g.ap_bssid, spa, 6) < 0 ? g.ap_bssid : spa;
	const uint8_t *second = memcmp(g.ap_bssid, spa, 6) < 0 ? spa : g.ap_bssid;
	const uint8_t *nfirst = memcmp(g.ap_anonce, snonce, 32) < 0 ? g.ap_anonce : snonce;
	const uint8_t *nsecond = memcmp(g.ap_anonce, snonce, 32) < 0 ? snonce : g.ap_anonce;

	memcpy(msg, label, 23u);
	memcpy(msg + 23u, first, 6u);
	memcpy(msg + 29u, second, 6u);
	memcpy(msg + 35u, nfirst, 32u);
	memcpy(msg + 67u, nsecond, 32u);
	for (uint8_t i = 0; i < 3u; i++) {
		uint32_t take = i == 2u ? 8u : 20u;

		msg[99] = i;
		t_hmac_sha1(g.ap_pmk, 32, msg, sizeof(msg), block);
		memcpy(g.ap_ptk + (uint32_t)i * 20u, block, take);
	}
	g.ap_have_ptk = true;
}

/* Builds an EAPOL-Key frame from the AP, on the data channel behind a BDC header. */
static uint32_t ap_eapol_frame(uint8_t *out, uint16_t key_info, const uint8_t *nonce,
			       const uint8_t *key_data, uint32_t key_data_len, bool mic,
			       const uint8_t spa[6])
{
	uint8_t eth[14 + 4 + 95 + 256];
	uint32_t body_len = 95u + key_data_len;
	uint32_t total = 14u + 4u + body_len;
	uint8_t bdc[4] = {0x20, 0, 0, 0};
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + sizeof(eth)];

	memset(eth, 0, total);
	memcpy(eth + 0, spa, 6u);	/* to the supplicant */
	memcpy(eth + 6, g.ap_bssid, 6u); /* from the AP */
	eth[12] = 0x88u; eth[13] = 0x8eu;
	eth[14] = 2u; eth[15] = 3u;
	eth[16] = (uint8_t)(body_len >> 8); eth[17] = (uint8_t)body_len;
	eth[18] = 2u;
	eth[19] = (uint8_t)(key_info >> 8); eth[20] = (uint8_t)key_info;
	for (unsigned i = 0; i < 8u; i++) {
		eth[23u + i] = (uint8_t)(g.ap_replay >> (56u - i * 8u));
	}
	if (nonce != NULL) memcpy(eth + 31, nonce, 32u);
	eth[111] = (uint8_t)(key_data_len >> 8); eth[112] = (uint8_t)key_data_len;
	if (key_data != NULL && key_data_len != 0u) memcpy(eth + 113, key_data, key_data_len);
	if (mic && g.ap_have_ptk) {
		uint8_t mac[20];

		t_hmac_sha1(g.ap_ptk, 16, eth + 14, 4u + body_len, mac);
		memcpy(eth + 95, mac, 16u);
	}
	memcpy(frame + DTV_CYW_SDPCM_HEADER, bdc, 4);
	memcpy(frame + DTV_CYW_SDPCM_HEADER + 4, eth, total);
	return sdpcm_frame(out, DTV_CYW_SDPCM_CHANNEL_DATA, frame + DTV_CYW_SDPCM_HEADER,
			   4u + total);
}

/* Sends M1 (pairwise, ack, no mic, no install). */
static void ap_send_m1(const uint8_t spa[6])
{
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len = ap_eapol_frame(frame, 0x008au, g.ap_anonce, NULL, 0u, false, spa);

	queue_push(frame, len);
	g.ap_m1_sent++;
}

/* Sends M3 (pairwise, ack, mic, install, secure, encrypted; the GTK KDE wrapped with the
 * KEK). */
static void ap_send_m3(const uint8_t spa[6])
{
	/* M3's key data, before the wrap: the beacon's RSN element in the clear (the
	 * supplicant compares it byte for byte with the beacon's: DTV_WPA2_RSN_MISMATCH
	 * otherwise), then the GTK KDE.  Both are wrapped together with the KEK.
	 * With ap_m3_rsn_override the RSN element is a different one (the downgrade
	 * scenario). */
	uint8_t kde[24] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x01, 0x00};
	uint8_t plain[64 + 24];
	uint32_t plain_len = 0;
	uint8_t wrapped[64 + 24 + 8];
	uint32_t wrapped_len;
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len;
	const uint8_t *rsn = g.ap_m3_rsn_override ? g.ap_m3_rsn : g.ap_rsn_ie;
	uint32_t rsn_len = g.ap_m3_rsn_override ? g.ap_m3_rsn_len : g.ap_rsn_ie_len;

	if (rsn_len == 0u || rsn_len > 64u) return;
	memcpy(plain, rsn, rsn_len);
	plain_len = rsn_len;
	if (!g.ap_m3_without_gtk) {
		memcpy(kde + 8, g.ap_gtk, 16u);
		memcpy(plain + plain_len, kde, 24u);
		plain_len += 24u;
	}
	/* RFC 3394 wraps a multiple of 8 bytes: pad with the 0xdd 0x00 sentinel (the
	 * supplicant's KDE walk stops there) and zeros to the next multiple of 8. */
	if (plain_len + 2u <= sizeof(plain)) {
		plain[plain_len++] = 0xddu;
		plain[plain_len++] = 0u;
	}
	while (plain_len % 8u != 0u && plain_len < sizeof(plain)) {
		plain[plain_len++] = 0u;
	}
	wrapped_len = t_key_wrap(g.ap_ptk + 16, plain, plain_len, wrapped, sizeof(wrapped));
	if (wrapped_len == 0u) return;
	g.ap_replay++;
	len = ap_eapol_frame(frame, 0x13cau, g.ap_anonce, wrapped, wrapped_len, true, spa);
	queue_push(frame, len);
	memcpy(g.ap_last_m3, frame, len);
	g.ap_last_m3_len = len;
	g.ap_m3_sent++;
}

/* Sends G1 (no pairwise, ack, mic, secure, encrypted; a fresh GTK wrapped with the KEK). */
static void ap_send_g1(const uint8_t spa[6], uint8_t key_id)
{
	uint8_t kde[24] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x00, 0x00};
	uint8_t wrapped[32];
	uint32_t wrapped_len;
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len;

	kde[6] = key_id;
	for (unsigned i = 0; i < 16u; i++) g.ap_gtk[i] = (uint8_t)(g.ap_gtk[i] + 0x11u);
	memcpy(kde + 8, g.ap_gtk, 16u);
	wrapped_len = t_key_wrap(g.ap_ptk + 16, kde, 24, wrapped, sizeof(wrapped));
	if (wrapped_len == 0u) return;
	g.ap_replay++;
	len = ap_eapol_frame(frame, 0x13c2u, NULL, wrapped, wrapped_len, true, spa);
	queue_push(frame, len);
	memcpy(g.ap_last_g1, frame, len);
	g.ap_last_g1_len = len;
	g.ap_g1_sent++;
}

/* Verifies the MIC of a frame from the supplicant (M2, M4, G2) with the test's own HMAC. */
static bool ap_verify_mic(const uint8_t *frame, uint32_t len)
{
	uint8_t buf[512];
	uint8_t mac[20];
	uint32_t body_len, eapol_bytes;

	if (!g.ap_have_ptk || len < 14u + 4u + 95u || len - 14u > sizeof(buf)) return false;
	body_len = ((uint32_t)frame[16] << 8) | frame[17];
	eapol_bytes = 4u + body_len;
	if (eapol_bytes > len - 14u || eapol_bytes > sizeof(buf)) return false;
	memcpy(buf, frame + 14, eapol_bytes);
	memset(buf + (95u - 14u), 0, 16u);
	t_hmac_sha1(g.ap_ptk, 16, buf, eapol_bytes, mac);
	return memcmp(mac, frame + 95, 16) == 0;
}

/* Builds a firmware event (SET_SSID, DEAUTH, LINK) on the event channel. */
static uint32_t ap_event_frame(uint8_t *out, uint32_t type, uint32_t status, uint32_t reason,
			       uint16_t eflags)
{
	uint8_t eth[DTV_CYW_EVENT_HEADER];
	uint8_t bdc[4] = {0x20, 0, 0, 0};
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + sizeof(eth)];
	uint8_t *m = eth + 24;

	memset(eth, 0, sizeof(eth));
	store_be16(eth + 12, DTV_CYW_EVENT_ETHERTYPE);
	store_be16(eth + 14, DTV_CYW_EVENT_SUBTYPE_VENDOR);
	eth[18] = 1; eth[19] = 0x00; eth[20] = 0x10; eth[21] = 0x18;
	store_be16(eth + 22, 1);
	store_be16(m, 1); /* version */
	store_be16(m + 2, eflags);
	store_be32(m + 4, type);
	store_be32(m + 8, status);
	store_be32(m + 12, reason);
	store_be32(m + 20, 0); /* datalen */
	memcpy(m + 24, g.ap_bssid, 6u); /* the peer */
	m[46] = 0; m[47] = 0;
	memcpy(frame + DTV_CYW_SDPCM_HEADER, bdc, 4);
	memcpy(frame + DTV_CYW_SDPCM_HEADER + 4, eth, sizeof(eth));
	return sdpcm_frame(out, DTV_CYW_SDPCM_CHANNEL_EVENT, frame + DTV_CYW_SDPCM_HEADER,
			   4u + sizeof(eth));
}

/* Sends the SET_SSID event (association done) and then M1. */
static void ap_send_associated(const uint8_t spa[6])
{
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len = ap_event_frame(frame, DTV_CYW_EVENT_SET_SSID, g.ap_assoc_status, 0u, 0u);

	if (g.ap_assoc_status == 0xffffffffu) return;
	queue_push(frame, len);
	if (g.ap_assoc_status != DTV_CYW_EVENT_STATUS_SUCCESS) return;
	len = ap_event_frame(frame, DTV_CYW_EVENT_LINK, 0u, 0u, 1u); /* the link is up */
	queue_push(frame, len);
	g.ap_associated = true;
	if (!g.ap_delay_m1) {
		ap_send_m1(spa);
	}
	/* With ap_delay_m1 the test sends M1 itself, to catch the JOINING state. */
}

static void ap_send_link_up(void)
{
	uint8_t frame[DTV_CYW_BUF_RX];

	queue_push(frame, ap_event_frame(frame, DTV_CYW_EVENT_LINK, 0u, 0u, 1u));
}

/* The firmware says that the link went down. */
static void ap_send_link_down(void)
{
	uint8_t frame[DTV_CYW_BUF_RX];

	queue_push(frame, ap_event_frame(frame, DTV_CYW_EVENT_LINK, 0u, 2u, 0u));
}

/* Sends a DEAUTH event (the AP drops the station). */
static void ap_send_deauth(void)
{
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len = ap_event_frame(frame, DTV_CYW_EVENT_DEAUTH_IND, 0u, 7u, 0u);

	queue_push(frame, len);
	g.ap_deauth_sent++;
	g.ap_associated = false;
	g.ap_handshake_done = false;
}

/*
 * Takes a data frame from the supplicant (on the data channel): an EAPOL frame is M2, M4 or
 * G2; the AP verifies its MIC and answers.  Returns true when the frame was an EAPOL frame
 * the AP took.
 */
static bool ap_take_data(const uint8_t *payload, uint32_t len)
{
	const uint8_t *eth;
	uint32_t eth_len;
	uint16_t key_info;

	/* The BDC header (4) then the Ethernet frame. */
	if (len < 4u + 14u || (payload[0] >> 4) != 2u) return false;
	eth = payload + 4u;
	eth_len = len - 4u;
	if (eth_len < 14u || ((uint32_t)eth[12] << 8 | eth[13]) != 0x888eu) return false;
	if (eth_len < 14u + 4u + 95u) return false;
	key_info = (uint16_t)((eth[19] << 8) | eth[20]);

	/* M2: desc_v2, pairwise, mic; no ack, no install, no secure, no encrypted.
	 * The mask 0x13cf covers every bit that identifies the message (IEEE 802.11-2020
	 * §12.7.2 Table 12-7); a mask that omits SECURE would let M4 through (KRACK). */
	if ((key_info & 0x13cfu) == 0x010au) {
		g.ap_m2_received++;
		wire_record(WIRE_M2, eth[30]);
		if (g.ap_ignore_m2) {
			return true; /* the attack scenarios: the AP does not answer */
		}
		memcpy(g.ap_last_m2, eth, eth_len < sizeof(g.ap_last_m2) ? eth_len
							     : sizeof(g.ap_last_m2));
		g.ap_last_m2_len = eth_len;
		/* The PTK is derived from the SNonce of M2 first, then the MIC is
		 * verified with it: the SNonce is not authenticated until the MIC
		 * checks (IEEE 802.11-2020 §12.7). */
		ap_derive_ptk(eth + 31, eth + 6);
		if (!ap_verify_mic(eth, eth_len)) {
			if (!g.ap_expect_mic_refusal) {
				strict("the AP refused M2's MIC");
			}
			g.ap_mic_refused++;
			if (g.ap_deauth_on_mic) {
				ap_send_deauth();
				ap_send_link_down();
			}
			return true; /* the AP answers nothing: the core will time out */
		}
		ap_send_m3(eth + 6);
		if (g.ap_send_m3_twice) {
			ap_send_m3(eth + 6); /* the KRACK scenario: M3 retransmitted */
		}
		return true;
	}
	/* M4: desc_v2, pairwise, mic, secure; no ack, no install, no encrypted. */
	if ((key_info & 0x13cfu) == 0x030au) {
		g.ap_m4_received++;
		wire_record(WIRE_M4, eth[30]);
		memcpy(g.ap_last_m4, eth, eth_len < sizeof(g.ap_last_m4) ? eth_len
							     : sizeof(g.ap_last_m4));
		g.ap_last_m4_len = eth_len;
		if (!ap_verify_mic(eth, eth_len)) {
			strict("the AP refused M4's MIC");
			return true;
		}
		g.ap_handshake_done = true;
		return true;
	}
	/* G2: desc_v2, mic, secure; no pairwise, no ack, no install, no encrypted. */
	if ((key_info & 0x13cfu) == 0x0302u) {
		g.ap_g2_received++;
		wire_record(WIRE_G2, eth[30]);
		if (!ap_verify_mic(eth, eth_len)) {
			strict("the AP refused G2's MIC");
		}
		return true;
	}
	return true; /* an EAPOL frame the AP does not know: taken, not answered */
}

/* ---- The BCDC peer ------------------------------------------------------------------------- */

static void bcdc_request(const uint8_t *bcdc, uint32_t len)
{
	uint32_t command = load_le32(bcdc), bytes = load_le32(bcdc + 4), flags = load_le32(bcdc + 8);
	uint16_t id = (uint16_t)(flags >> 16);
	bool set = (flags & DTV_CYW_BCDC_SET) != 0u;
	const uint8_t *data = bcdc + DTV_CYW_BCDC_HEADER;
	uint32_t data_len = len - DTV_CYW_BCDC_HEADER;
	char name[64];
	uint32_t name_len = 0, value_len;
	uint8_t value[DTV_CYW_CONTROL_PAYLOAD_MAX];
	uint32_t got = 0;

	if (g.control_pending) {
		strict("the command %u while another waits for its answer", command);
	}
	g.control_pending = true;
	if (data_len < bytes) {
		strict("a BCDC request whose length (%u) is more than its frame (%u)", bytes, data_len);
		g.status_refuse = 1;
		send_response(command, id, NULL, 0);
		return;
	}
	if (command == DTV_CYW_WLC_GET_VAR || command == DTV_CYW_WLC_SET_VAR) {
		/* an iovar: the name, NUL-terminated, then the value */
		while (name_len < bytes && name_len < sizeof(name) - 1u && data[name_len] != 0u) {
			name[name_len] = (char)data[name_len];
			name_len++;
		}
		name[name_len] = '\0';
		if (name_len == bytes) {
			strict("an iovar request with no NUL after its name");
			g.status_refuse = 2;
			send_response(command, id, NULL, 0);
			return;
		}
		value_len = bytes - name_len - 1u;
		memcpy(value, data + name_len + 1u, value_len);
		if (g.iovar_refuse != 0u && strcmp(name, "mpc") == 0) {
			g.iovar_refuse = 0;
			g.status_refuse = 0xfffffff3u; /* -13: a firmware refusal */
			send_response(command, id, NULL, 0);
			return;
		}
		if (strcmp(name, "clmload") == 0) {
			/* the CLM chunk: flags, type, length, crc, data */
			uint16_t fl = load_le16(value);
			uint32_t chunk = load_le32(value + 4);

			if (load_le16(value + 2) != DTV_CYW_CLM_TYPE_CLM ||
			    ((fl >> DTV_CYW_CLM_FLAG_VER_SHIFT) != DTV_CYW_CLM_HANDLER_VER) ||
			    chunk != value_len - DTV_CYW_CLM_HEADER ||
			    (g.clm_chunks == 0u && (fl & DTV_CYW_CLM_FLAG_BEGIN) == 0u) ||
			    (g.clm_chunks != 0u && (fl & DTV_CYW_CLM_FLAG_BEGIN) != 0u)) {
				strict("a malformed CLM chunk (flags=%04x type=%u len=%u of %u)", fl,
				       load_le16(value + 2), chunk, value_len);
			}
			g.clm_chunks++;
			g.clm_bytes_seen += chunk;
			if ((fl & DTV_CYW_CLM_FLAG_END) != 0u && g.clm_bytes_seen != F_CLM_BYTES) {
				strict("the CLM ended at %u bytes, not %u", g.clm_bytes_seen, F_CLM_BYTES);
			}
			for (uint32_t i = 0; i < chunk; i++) {
				if (value[DTV_CYW_CLM_HEADER + i] != (uint8_t)(((g.clm_bytes_seen - chunk + i) * 13u + 5u) & 0xffu)) {
					strict("the CLM chunk's byte %u is wrong", g.clm_bytes_seen - chunk + i);
					break;
				}
			}
			send_response(command, id, NULL, 0);
			return;
		}
		if (strcmp(name, "event_msgs") == 0) {
			if (set) {
				if (value_len != 16u) {
					strict("event_msgs set with %u bytes", value_len);
				}
				memcpy(g.event_msgs, value, 16);
				send_response(command, id, NULL, 0);
			} else if (data_len >= 20u) {
				/* a get: the request carries the name and the buffer size; the answer is 16 bytes */
				send_response(command, id, g.event_msgs, 16);
			} else {
				strict("an event_msgs get with a buffer of %u bytes", data_len);
				g.status_refuse = 3;
				send_response(command, id, NULL, 0);
			}
			return;
		}
		if (strcmp(name, "escan") == 0) {
			uint32_t version = load_le32(value);
			uint16_t action = load_le16(value + 4);

			g.scan_sync_id = load_le16(value + 6);
			if (action != DTV_CYW_ESCAN_ACTION_START || (version != 1u && version != 2u)) {
				strict("an escan request of version %u and action %u", version, action);
			}
			{
				/* scan_type passive: at 43 (v1) or 44 (v2) after the parameters' start */
				uint32_t at = (version == 2u ? 12u : 8u) + (version == 2u ? 44u : 43u);
				uint8_t type = at < value_len ? value[at] : 0xffu;

				if (type != DTV_CYW_ESCAN_PASSIVE) {
					strict("the escan is not passive (scan_type=%u)", type);
				}
				/* the channel list: empty (all channels, both bands) */
				/* channel_num: v1 at 60 of the parameters, v2 at 64 (its version and
				 * length take the first four bytes, and scan_type is a word) */
				at = (version == 2u ? 12u : 8u) + (version == 2u ? 64u : 60u);
				if (at < value_len && load_le32(value + at) != 0u) {
					strict("the escan names channels or SSIDs (%08x)", load_le32(value + at));
				}
				/* the BSSID: the wildcard */
				at = (version == 2u ? 12u : 8u) + 36u;
				for (unsigned i = 0; i < 6u; i++) {
					if (at + i < value_len && value[at + i] != 0xffu) {
						strict("the escan targets a BSSID, not the wildcard");
						break;
					}
				}
			}
			send_response(command, id, NULL, 0);
			escan_run();
			return;
		}
		if (set) {
			if (strcmp(name, "mpc") == 0 || strcmp(name, "country") == 0) {
				send_response(command, id, NULL, 0);
				return;
			}
			/* ---- The station's iovars (stage 2) ------------------------------------ */
			if (strcmp(name, "roam_off") == 0 || strcmp(name, "auth") == 0 ||
			    strcmp(name, "wsec") == 0 || strcmp(name, "mfp") == 0 ||
			    strcmp(name, "wpa_auth") == 0) {
				send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "wpaie") == 0) {
				/* The RSN element of the association request: OURS, not the
				 * beacon's (g.ap_rsn_ie).  The two are kept apart since the
				 * supplicant compares M3's with the beacon's. */
				if (value_len > sizeof(g.ap_wpaie)) {
					strict("a wpaie of %u bytes", value_len);
				}
				memcpy(g.ap_wpaie, value,
				       value_len < sizeof(g.ap_wpaie) ? value_len
								      : sizeof(g.ap_wpaie));
				g.ap_wpaie_len = value_len;
				send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "join") == 0) {
				/* The join request (70 bytes): the SSID and the BSSID. */
				uint32_t ssid_len = load_le32(value);
				const uint8_t *bssid = value + DTV_CYW_JOIN_BSSID_OFF;

				if (value_len < DTV_CYW_JOIN_BYTES) {
					strict("a join of %u bytes", value_len);
				}
				if (ssid_len > 32u) {
					strict("a join with an SSID of %u bytes", ssid_len);
				}
				if (!g.ap_present) {
					/* No AP: the firmware refuses the join. */
					g.status_refuse = 0xfffffff3u;
					send_response(command, id, NULL, 0);
					return;
				}
				if (ssid_len != g.ap_ssid_len ||
				    memcmp(value + DTV_CYW_JOIN_SSID_OFF, g.ap_ssid,
					   ssid_len) != 0) {
					/* Another SSID: the firmware refuses. */
					g.status_refuse = 0xfffffff3u;
					send_response(command, id, NULL, 0);
					return;
				}
				if (memcmp(bssid, g.ap_bssid, 6u) != 0) {
					strict("a join to another BSSID");
				}
				if (load_le32(value + 64) != 1u || load_le16(value + 68) != 0x1006u) {
					strict("a join on the chanspec %04x", load_le16(value + 68));
				}
				if (load_le32(value + 40) != DTV_CYW_JOIN_NPROBES ||
				    load_le32(value + 44) != DTV_CYW_JOIN_ACTIVE_MS ||
				    load_le32(value + 48) != DTV_CYW_JOIN_PASSIVE_MS ||
				    load_le32(value + 52) != 0xffffffffu) {
					strict("a join with unexpected dwell parameters (%u, %u, %u, %08x)",
					       load_le32(value + 40), load_le32(value + 44),
					       load_le32(value + 48), load_le32(value + 52));
				}
				if (g.ap_joined && !g.ap_join_failed) {
					strict("a join while the firmware is in a network");
				}
				g.ap_join_cmds++;
				memcpy(g.ap_last_join_req, value, DTV_CYW_JOIN_BYTES);
				wire_record(WIRE_JOIN, (uint8_t)g.ap_join_cmds);
				g.ap_joined = true;
				g.ap_join_failed = false;
				g.ap_have_ptk = false;
				g.ap_anonce[0]++;
				if (g.join_outcome_head != g.join_outcome_tail) {
					struct fake_join_outcome o =
					    g.join_outcomes[g.join_outcome_head % F_OUTCOMES_MAX];
					uint8_t ev[DTV_CYW_BUF_RX];
					uint64_t at = g.now + (uint64_t)o.delay_ms * 1000u;

					g.join_outcome_head++;
					send_response(command, id, NULL, 0);
					if (o.send_early_m1) {
						uint32_t m1l = ap_eapol_frame(
						    ev, 0x008au, g.ap_anonce, NULL, 0u, false,
						    g_w.mac);

						timed_push(g.now + 1000u, ev, m1l);
						g.ap_m1_sent++;
					}
					if (o.step_type != 0u) {
						uint64_t step_at =
						    at > g.now + 1000u ? at - 1000u : g.now;
						uint32_t sl = ap_event_frame(
						    ev, o.step_type, o.step_status, o.step_reason,
						    0u);

						timed_push(step_at, ev, sl);
					}
					if (o.status == DTV_CYW_EVENT_STATUS_SUCCESS) {
						uint32_t l = ap_event_frame(
						    ev, DTV_CYW_EVENT_SET_SSID, 0u, 0u, 0u);

						timed_push(at, ev, l);
						l = ap_event_frame(ev, DTV_CYW_EVENT_LINK, 0u, 0u,
								   1u);
						timed_push(at, ev, l);
						g.ap_associated = true;
						if (!g.ap_delay_m1) {
							l = ap_eapol_frame(ev, 0x008au,
									   g.ap_anonce, NULL, 0u,
									   false, g_w.mac);
							timed_push(at, ev, l);
							g.ap_m1_sent++;
						}
					} else {
						uint32_t l = ap_event_frame(
						    ev, DTV_CYW_EVENT_SET_SSID, o.status, 0u, 0u);

						g.ap_join_failed = true;
						timed_push(at, ev, l);
					}
					return;
				}
				if (g.ap_assoc_status != DTV_CYW_EVENT_STATUS_SUCCESS &&
				    g.ap_assoc_status != 0xffffffffu) {
					g.ap_join_failed = true;
				}
				if (!g.ap_early) send_response(command, id, NULL, 0);
				/* The association completes: SET_SSID then M1.  The
				 * supplicant's address is the core's MAC, which the
				 * fake knows from the NVRAM. */
				ap_send_associated(g_w.mac);
				if (g.ap_early) send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "wsec_key") == 0) {
				/* A key installation (164 bytes). */
				uint32_t index = load_le32(value);
				uint32_t key_len = load_le32(value + 4);

				const uint8_t *ea = value + 156;
				static const uint8_t none[6];

				if (value_len != 164u || index > 3u || (key_len != 0u && key_len != 16u)) {
					strict("a wsec_key of %u bytes, slot %u, key of %u", value_len, index, key_len);
					index &= 3u;
				}
				if (index == 0u ? memcmp(ea, g.ap_bssid, 6) != 0 || load_le32(value + 116) != 0u
						: memcmp(ea, none, 6) != 0 || load_le32(value + 116) != 2u) {
					strict("a wsec_key of slot %u with the wrong address or flags", index);
				}
				if (key_len == 0u) {
					g.key_set[index] = false;
				} else {
					if (g.key_refuse != 0u && --g.key_refuse == 0u) {
						g.status_refuse = 0xfffffff3u;
						send_response(command, id, NULL, 0);
						return;
					}
					if (load_le32(value + 112) != 4u) {
						strict("a key that is not a CCMP one");
					}
					if (!g.ap_handshake_done) {
						strict("a key set before the access point has M4");
					}
					if (g.key_set[index] && memcmp(g.key[index], value + 8, 16) == 0) {
						strict("the key of slot %u set again (KRACK)", index);
					}
					g.ap_keys_installed++;
					g.key_set[index] = true;
					memcpy(g.key[index], value + 8, 16u);
					wire_record(index == 0u ? WIRE_KEY_PTK : WIRE_KEY_GTK,
						    (uint8_t)index);
				}
				send_response(command, id, NULL, 0);
				return;
			}
			strict("an iovar set the fake does not know: %s", name);
			g.status_refuse = 4;
			send_response(command, id, NULL, 0);
			return;
		}
		if (iovar_get(name, value, sizeof(value), &got)) {
			send_response(command, id, value, got);
			return;
		}
		strict("an iovar get the fake does not know: %s", name);
		g.status_refuse = 5;
		send_response(command, id, NULL, 0);
		return;
	}
	if (command == DTV_CYW_WLC_SET_SRL || command == DTV_CYW_WLC_SET_LRL) {
		if (g.scenario_refuse_retries) {
			g.status_refuse = 0xffffffe9u; /* -23: ENOTSUP */
			send_response(command, id, NULL, 0);
			return;
		}
		if (set && data_len >= 4u) {
			if (command == DTV_CYW_WLC_SET_SRL) {
				g.retry_srl = load_le32(data);
			} else {
				g.retry_lrl = load_le32(data);
			}
		}
		send_response(command, id, NULL, 0);
		return;
	}
	if (command == DTV_CYW_WLC_GET_SRL || command == DTV_CYW_WLC_GET_LRL) {
		if (g.scenario_refuse_retries_get) {
			g.status_refuse = 0xffffffe9u;
			send_response(command, id, NULL, 0);
			return;
		}
		store_le32(value, command == DTV_CYW_WLC_GET_SRL ? g.retry_srl : g.retry_lrl);
		send_response(command, id, value, 4u);
		return;
	}
	if (command == DTV_CYW_WLC_UP || command == DTV_CYW_WLC_SET_RADIO ||
	    command == DTV_CYW_WLC_SET_INFRA) {
		if (set && data_len >= 4u && command == DTV_CYW_WLC_SET_RADIO) {
			g.radio_value = load_le32(data);
		}
		send_response(command, id, NULL, 0);
		return;
	}
	if (command == DTV_CYW_WLC_DISASSOC) {
		/* The leave: the AP drops the association, and the firmware says so, later. */
		if (!g.ap_joined) {
			strict("a disassociation from no network");
		}
		g.ap_disassoc++;
		wire_record(WIRE_DISASSOC, 0u);
		g.ap_joined = false;
		g.ap_join_failed = false;
		g.ap_associated = false;
		g.ap_handshake_done = false;
		send_response(command, id, NULL, 0);
		ap_send_link_down();
		return;
	}
	strict("an ioctl the fake does not know: %u", command);
	g.status_refuse = 6;
	send_response(command, id, NULL, 0);
}

/* The host's frame: the SDPCM header, then its channel. */
static void peer_frame(const uint8_t *frame, uint32_t len)
{
	uint16_t size = load_le16(frame), inverse = load_le16(frame + 2);
	uint8_t sequence = frame[4], channel = frame[5] & 15u, offset = frame[7];
	int32_t credit;

	(void)inverse;
	if ((uint16_t)~size != inverse || size < DTV_CYW_SDPCM_HEADER || size > len ||
	    offset < DTV_CYW_SDPCM_HEADER || offset > size) {
		strict("the host sent a malformed SDPCM frame (size=%u of %u, offset=%u)", size, len, offset);
		if (getenv("FAKE_TRACE")) {
			for (uint32_t i = 0; i < len && i < 64u; i += 4u) {
				printf("    %04x: %02x %02x %02x %02x\n", i, frame[i], frame[i + 1], frame[i + 2], frame[i + 3]);
			}
		}
		return;
	}
	/* The sequence: the next one we expect; a frame beyond our credit is refused. */
	credit = (int32_t)(int8_t)(uint8_t)(g.credit - sequence);
	if (sequence != g.tx_sequence_expected) {
		strict("the host's sequence %u where %u was expected", sequence, g.tx_sequence_expected);
	}
	if (credit < 0) {
		strict("the host sent sequence %u with no credit (credit %u)", sequence, g.credit);
	}
	g.tx_sequence_expected = (uint8_t)(sequence + 1u);
	if (!g.scenario_lose_credit) {
		/* The window slides: the firmware's next header carries the new tx_max. */
		g.credit = (uint8_t)(g.tx_sequence_expected + 3u);
	}
	/* The frames are padded to blocks: what follows the frame must be zero. */
	for (uint32_t i = size; i < len; i++) {
		if (frame[i] != 0u) {
			strict("the padding of a frame to the block is not zero (byte %u = %02x)", i, frame[i]);
			break;
		}
	}
	if ((len & 3u) != 0u) {
		strict("a frame of %u bytes: not a multiple of a word", len);
	}
	switch (channel) {
	case DTV_CYW_SDPCM_CHANNEL_CONTROL:
		if (size - offset < DTV_CYW_BCDC_HEADER) {
			strict("a control frame shorter than a BCDC header");
			return;
		}
		bcdc_request(frame + offset, size - offset);
		break;
	case DTV_CYW_SDPCM_CHANNEL_DATA:
		if (size - offset < 4u + 14u || (frame[offset] >> 4) != 2u) {
			strict("a data frame without its BDC header");
			return;
		}
		/* The access point takes the EAPOL frames of the handshake (stage 2). */
		if (g.ap_present && ap_take_data(frame + offset, size - offset)) {
			break;
		}
		g.last_data_len = size - offset - 4u;
		memcpy(g.last_data, frame + offset + 4u, g.last_data_len);
		g.data_frames_rx++;
		/* Data takes a credit; the firmware grants one back with its next header. */
		break;
	default:
		strict("the host sent on channel %u", channel);
	}
}

/* ---- The fake's setup ----------------------------------------------------------------------- */

/*
 * The CIS of a function, in F0's space (SDIO specification; L/sdio.c sdio_read_cis): a MANFID
 * tuple (0x20: the vendor and the device, 6 bytes), a FUNCE tuple (0x22) whose body carries
 * the block size -- at offset 1 of a 4-byte body of type 0 (the common CIS), at offset 12 of
 * a 28-byte body of type 1 (a function's CIS) --, an unknown tuple the reader skips, and the
 * end marker (0xff).  M/wifi_sdio_protocol.hpp read_cis reads exactly these.
 */
static void cis_build(uint32_t at, uint16_t vendor, uint16_t device, uint16_t block_size, bool common)
{
	uint8_t *c = g.f0 + at;
	uint32_t n = 0;

	if (vendor != 0u || device != 0u) {
		c[n++] = 0x20;
		c[n++] = 6;
		store_le16(c + n, vendor);
		store_le16(c + n + 2, device);
		n += 4;
	}
	if (block_size != 0u) {
		uint32_t body = common ? 4u : 28u;

		c[n++] = 0x22;
		c[n++] = (uint8_t)body;
		memset(c + n, 0, body);
		c[n] = common ? 0u : 1u; /* the type: 0 for the common CIS, 1 for a function */
		store_le16(c + n + (common ? 1u : 12u), block_size);
		n += body;
	}
	c[n++] = 0x15; /* an unknown tuple: skipped */
	c[n++] = 2;
	c[n++] = 1;
	c[n++] = 0;
	c[n++] = 0xff; /* the end marker */
}

/* The EROM: the descriptors of the CR4, the SDIO device and two D11 cores, as M/cyw43455_backplane.hpp
 * reads them.  Each: a component (id, then revision and its ports), address descriptors (type 0
 * the registers, type 2 the slave wrapper), then the end. */
static uint32_t erom_add(uint32_t at, uint32_t id, uint32_t base, uint32_t wrapper)
{
	uint32_t n = at;

	/* component: valid, type 1, the id in 19:8 */
	g.erom[n++] = 1u | (1u << 0) | (id << 8);
	/* the second word: valid, type 1, revision 0x17 in 31:24, one slave wrapper (nsw = 1 in 23:19) */
	g.erom[n++] = 1u | (1u << 0) | (0x17u << 24) | (1u << 19);
	/* the registers: valid, type 5 (address), size type 0 (4K), type 0 (slave) */
	g.erom[n++] = 1u | 5u | (0u << 4) | (0u << 6) | (base & 0xfffff000u);
	/* the wrapper: type 2 (slave wrapper) */
	g.erom[n++] = 1u | 5u | (0u << 4) | (2u << 6) | (wrapper & 0xfffff000u);
	return n;
}

static void fake_reset(void)
{
	free(g.bp);
	free(g.tcm);
	memset(&g, 0, sizeof(g));
	fake_irq_masked = true;
	fake_irq_armed = 0;
	g.bp = calloc(1, F_BP_SIZE);
	g.tcm = calloc(1, F_TCM_BYTES);
	if (g.bp == NULL || g.tcm == NULL) {
		printf("FAIL the fake's backplane could not be allocated\n");
		exit(2);
	}
	/* the board: everything idle */
	g.bp_window = DTV_CYW_BP_ENUM_BASE;
	g.retry_srl = 7u; /* CYW43455 firmware defaults (Project Malum, commit c565e2c) */
	g.retry_lrl = 6u;
	/* the cores, at the addresses the 43455 has them (M/wifi_bcm43455.cpp logs them) */
	g.cr4.base = 0x18408000u;
	g.cr4.wrapper = 0x18409000u;
	g.sdio.base = 0x18402000u;
	g.sdio.wrapper = 0x18403000u;
	g.d11[0].base = 0x18001000u;
	g.d11[0].wrapper = 0x18101000u;
	g.d11[1].base = 0x18005000u;
	g.d11[1].wrapper = 0x18105000u;
	g.chipid = 0x4345u | (0x6u << 16) | (1u << 20); /* the 4345, revision 6, an AXI SoC */
	g.cr4.reset = 0; /* running */
	g.cr4.ioctl = DTV_CYW_BP_IOCTL_CLK;
	/* The capability register (L/chip.c): nab = banks A in 3:0, nbb = banks B in 7:4; each bank's
	 * information gives its size in blocks of 8 KiB, less one, in 6:0. */
	g.cr4_cap = F_TCM_BANKS;
	for (uint32_t b = 0; b < F_TCM_BANKS; b++) {
		g.cr4_bankinfo[b] = F_TCM_BANK_BLOCKS - 1u;
	}
	{
		uint32_t n = 0;

		n = erom_add(n, DTV_CYW_BP_CORE_D11, g.d11[0].base, g.d11[0].wrapper);
		n = erom_add(n, DTV_CYW_BP_CORE_SDIO_DEV, g.sdio.base, g.sdio.wrapper);
		n = erom_add(n, DTV_CYW_BP_CORE_ARM_CR4, g.cr4.base, g.cr4.wrapper);
		n = erom_add(n, DTV_CYW_BP_CORE_D11, g.d11[1].base, g.d11[1].wrapper);
		g.erom[n++] = 0x0fu; /* the end */
		g.erom_len = n;
	}
	/* the CR4 runs: the chip is not halted until the host halts it */
	g.cr4_halted = false;
	/* the card's function 0: the CIS pointers and the CIS themselves */
	g.f0[DTV_CYW_CCCR_CCCR] = 0x32u; /* CCCR 3.00, SDIO 2.00 */
	g.f0[DTV_CYW_CCCR_BUS_SPEED] = 0x01u; /* high speed supported */
	g.f0[DTV_CYW_CCCR_CIS_POINTER] = 0x1000u & 0xffu;
	g.f0[DTV_CYW_CCCR_CIS_POINTER + 1u] = 0x10u;
	g.f0[DTV_CYW_CCCR_CIS_POINTER + 2u] = 0x00u;
	g.f0[0x109] = 0x20u;
	g.f0[0x10a] = 0x10u;
	g.f0[0x209] = 0x40u;
	g.f0[0x209 + 1u] = 0x10u;
	cis_build(0x1000, 0x02d0, 0x4345, 0, true); /* the common CIS: the identity */
	cis_build(0x1020, 0, 0, 64, false);	 /* F1: 64-byte blocks */
	cis_build(0x1040, 0, 0, 512, false);	 /* F2: 512-byte blocks */
	/* the host's capabilities: a 200 MHz base clock and 4-bit buses (SD/§2.2.1... the layout as M/
	 * wifi_sdio_bcm2712.cpp reads it: the clock in 15:8, the bus widths in 21 and 20) */
	g.host[DTV_CYW_SDHCI_CAPS + 1u] = 200u; /* the timeout clock: 200 MHz */
	g.host[DTV_CYW_SDHCI_CAPS + 2u] = 0x20u; /* bit 21: the 4-bit bus */
	{
		uint32_t caps = (200u << 8) | (1u << 21) | (1u << 22);

		wr_le(g.host + DTV_CYW_SDHCI_CAPS, 4u, caps);
	}
	/* the pin controller and the GPIO as the firmware leaves them */
	wr_le(g.gpio + GPIO_DIR, 4u, 0xffffffffu);
	g.host[DTV_CYW_SDHCI_PSTATE] = 0;
	scan_bss_build();
	g_accesses = 0;
	g.in_startup = true;
	g.started = 0;
	g.now = 0;
}

/* The random source of the WPA2 supplicant, for the fake: a fixed pattern (deterministic
 * tests), and a mode that fails (the no-entropy scenario). */
static uint8_t fake_random_next = 0x42u;
static bool fake_random_fails = false;

static int fake_random_bytes(void *ctx, uint8_t *out, uint32_t n)
{
	(void)ctx;
	if (fake_random_fails) {
		return -1;
	}
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (uint8_t)(fake_random_next + i * 13u);
	}
	fake_random_next += (uint8_t)n;
	return 0;
}

/* The shell's mutex: taken once, and never with the card in hand. */
static pthread_mutex_t fake_mutex = PTHREAD_MUTEX_INITIALIZER;

static void fake_lock(void *ctx)
{
	(void)ctx;
	if (fake_held++ != 0u) {
		printf("FAIL strict: the lock is taken twice\n");
		abort();
	}
	pthread_mutex_lock(&fake_mutex);
}

static void fake_unlock(void *ctx)
{
	(void)ctx;
	fake_held--;
	pthread_mutex_unlock(&fake_mutex);
}

/*
 * The lock of the GPIO and pin-controller words that the Bluetooth driver shares (DtvRadioPins.h):
 * the fake refuses a write of one of those words without it, and the lock taken under the
 * station's, which would be a mutex inside a mutex.
 */
static void fake_shared_lock(void *ctx)
{
	(void)ctx;
	if (fake_held != 0u) {
		strict("the shared GPIO lock is taken under the station's lock");
	}
	if (fake_shared_held++ != 0u) {
		strict("the shared GPIO lock is taken twice");
	}
}

static void fake_shared_unlock(void *ctx)
{
	(void)ctx;
	if (fake_shared_held == 0u) {
		strict("the shared GPIO lock is released unheld");
	}
	fake_shared_held--;
}

static struct dtv_cyw43455_ops fake_ops = {
	.map = fake_map,
	.rd32 = fake_rd32,
	.wr32 = fake_wr32,
	.rd16 = fake_rd16,
	.wr16 = fake_wr16,
	.irq_arm = fake_irq_arm,
	.irq_mask = fake_irq_mask,
	.irq_unmask = fake_irq_unmask,
	.irq_disarm = fake_irq_disarm,
	.sleep_us = fake_sleep,
	.now_us = fake_now,
	.blob = fake_blob,
	.board_revision = fake_board_revision,
	.board_mac = fake_board_mac,
	.log = fake_log,
	.wait_irq = fake_wait_irq,
	.lock = fake_lock,
	.unlock = fake_unlock,
	.random_bytes = fake_random_bytes,
	.shared_lock = fake_shared_lock,
	.shared_unlock = fake_shared_unlock,
};

static uint8_t buf_rx[DTV_CYW_BUF_RX], buf_tx[DTV_CYW_BUF_TX], buf_glom[DTV_CYW_BUF_GLOM];
static uint8_t buf_chunk[DTV_CYW_BUF_CHUNK], buf_data[DTV_CYW_BUF_DATA];

static void core_init(void)
{
	int rc;

	memset(&g_w, 0, sizeof(g_w)); /* the caller zeroes the state before init */
	rc = dtv_cyw43455_init(&g_w, &fake_ops, NULL, buf_rx, buf_tx, buf_glom, buf_chunk, buf_data);

	CHECK(rc == DTV_CYW43455_OK);
}


/* ---- The thread of the tests ---------------------------------------------------------------- */

/* Runs service() until the predicate holds or the bound passes; the bound is the test's, so
 * that a core that never ends fails instead of hanging. */
static bool run_until(bool (*predicate)(void), uint32_t passes)
{
	for (uint32_t i = 0; i < passes; i++) {
		int rc = dtv_cyw43455_service(&g_w);

		if (getenv("FAKE_TRACE")) {
			printf("  service pass %u: rc=%d now=%llu drain=%d pending=%d irqs=%u bad_hdr=%u "
			       "trunc=%u io=%u glom=%u rxf=%u queue=%u..%u\n",
			       i, rc, (unsigned long long)g.now, g_w.drain, g_w.scan_pending, g_w.stats.irqs,
			       g_w.stats.bad_header, g_w.stats.truncated, g_w.stats.io_errors,
			       g_w.stats.bad_glom, g_w.stats.rx_frames, g.queue_head, g.queue_tail);
			printf("    rx: ");
			for (uint32_t b = 0; b < 20u; b++) {
				printf("%02x ", buf_rx[b]);
			}
			printf("\n");
			for (uint32_t q = g.queue_head; q != g.queue_tail; q = (q + 1u) % F_RX_QUEUE) {
				const uint8_t *f = g.queue[q];

				printf("    [%u] %u bytes: %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x "
				       "%02x\n",
				       q, g.queue_len[q], f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9],
				       f[10], f[11]);
			}
		}
		if (rc != DTV_CYW43455_OK && rc != DTV_CYW43455_EBUSY) {
			return false;
		}
		if (predicate()) {
			return true;
		}
	}
	return predicate();
}

static bool never(void)
{
	return false;
}

static bool scan_done(void)
{
	return !g_w.scan_pending && g_w.stats.scans > 0u;
}

static bool scans_at_least_2(void)
{
	return g_w.stats.scans >= 2u;
}

/* The data path alone, without a network: the port is opened by hand. */
static void port_open(void)
{
	g_w.associated = true;
}

/* Brings the whole thing up: identify, download, the first scan done. */
static void bring_up(const char *country)
{
	int rc = dtv_cyw43455_identify(&g_w);

	CHECK(rc == DTV_CYW43455_OK);
	rc = dtv_cyw43455_download(&g_w, country);
	CHECK(rc == DTV_CYW43455_OK);
	g.in_startup = false;
	CHECK(run_until(scan_done, 2000u));
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void scenario_identify(void)
{
	int rc;

	fake_reset();
	core_init();
	rc = dtv_cyw43455_identify(&g_w);
	CHECK(rc == DTV_CYW43455_OK);
	/* step 1: the host, the pins, WL_REG_ON, the card */
	CHECK(g.wl_on);
	CHECK(g.now >= DTV_CYW_WL_ON_DELAY_US); /* the regulator's delay was waited */
	CHECK(fake_shared_writes >= 3u); /* under the lock Bluetooth shares */
	CHECK(g.card_present && g.selected);
	CHECK(g_w.rca == (1u << 16));
	CHECK(g_w.base_clock_hz == 200000000u);
	/* the pins: the six lines to the sd2 function, D0's table (the board is D0) */
	{
		uint32_t m0 = rd_le(g.pin + 0x08u, 4u), m1 = rd_le(g.pin + 0x0cu, 4u);

		CHECK((m0 & 0xff0f0000u) == 0x11000000u);
		CHECK((m1 & 0x0000ffffu) == 0x1111u); /* function 1 on D0, the four data lines */
	}
	{
		uint32_t p0 = rd_le(g.pin + 0x14u, 4u), p1 = rd_le(g.pin + 0x18u, 4u);

		CHECK((p0 & 0x3f000000u) == 0x28000000u); /* the clock with no pull, the rest up */
		CHECK((p1 & 0x0000003fu) == 0x2au);
	}
	/* the host: four bits and high speed, the card at 50 MHz */
	CHECK((rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL1, 2u) & 0x06u) == 0x06u);
	CHECK(rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL2, 2u) == 1u);
	{
		uint32_t clk = host_rd(DTV_CYW_SDHCI_CLOCK);

		CHECK((clk & 4u) != 0u); /* the card clock on */
		CHECK(((clk >> 8) & 0xffu) == 2u); /* the divisor 2: 200 / 4 = 50 MHz */
	}
	CHECK(g.f1_enabled && !g.f2_enabled);
	CHECK(f_block_size(1) == 64u && f_block_size(2) == 512u);
	/* step 2: the chip over the backplane */
	CHECK(g_w.chip_id == 0x4345u && g_w.chip_rev == 6u);
	CHECK(g_w.cr4.base == 0x18408000u && g_w.sdio.base == 0x18402000u);
	CHECK(g_w.d11_count == 2u);
	CHECK(g_w.tcm_bytes == F_TCM_BYTES);
	CHECK(g.cr4_halted && g.d11_in_reset[0] && g.d11_in_reset[1]);
	/* the lines of a boot, in order */
	{
		const char *order[] = {
			"mapped", "muxed to sd2", "WL_REG_ON (gpio28) high", "CMD5 R4", "card enumerated",
			"four bits, high speed 50 MHz",
			"F0 CIS", "F1 CIS", "F2 CIS", "card ready", "chip 4345 rev 6", "TCM", "CR4 halted",
		};
		uint32_t at = 0;

		for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
			uint32_t found = 0;
			bool seen = false;

			for (uint32_t l = at; l < g.log_lines && l < F_LOG_LINES; l++) {
				if (strstr(g.log_line[l], order[i]) != NULL) {
					found = l;
					seen = true;
					break;
				}
			}
			if (!seen) {
				printf("FAIL %s: the line \"%s\" is missing or out of order\n", __func__, order[i]);
				failures++;
				checks++;
				break;
			}
			at = found + 1u;
		}
	}
	if (getenv("FAKE_LOG")) {
		fputs(g.log_text, stdout);
	}
	if (getenv("FAKE_TRACE")) {
		printf("  identify: cmds=%u cmd52=%u cmd53=%u blocks=%u bytes=%u now=%llu\n", g.cmds, g.cmd52,
		       g.cmd53, g.block_transfers, g.byte_transfers, (unsigned long long)g.now);
	}
	CHECK(g.cmd52 > 40u && g.cmd52 < 400u);
	CHECK(g.byte_transfers > 0u);
	/* the whole bring-up stayed inside its bound */
	CHECK(g.now < F_STARTUP_US);
	rc = dtv_cyw43455_stop(&g_w);
	CHECK(rc == DTV_CYW43455_OK);
	CHECK(!g.wl_on);
	CHECK(!g_w.host_configured);
	/* the pins and the configuration block as they were */
	CHECK(rd_le(g.pin + 0x08u, 4u) == 0u);
	CHECK(rd_le(g.cfg + DTV_CYW_SDHCI_CFG_CTRL, 4u) == 0u);
}

static void scenario_no_firmware(void)
{
	int rc;

	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	g.in_startup = false;
	fake_ops.blob = fake_blob_missing;
	rc = dtv_cyw43455_download(&g_w, NULL);
	fake_ops.blob = fake_blob;
	CHECK(rc == DTV_CYW43455_ENODATA);
	CHECK(log_count("no firmware in the payload") == 1u);
	/* the radio stays off: the chip is held in reset, WL_REG_ON dropped */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(!g.wl_on);
	CHECK(!g.f2_enabled);
	/* nothing was downloaded, no firmware started */
	CHECK(g.tcm_writes == 0u);
	CHECK(!g.fw_ready_sent);
}

static void scenario_firmware(void)
{
	const uint8_t *fw;
	uint32_t fw_bytes, n;

	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(fake_blob(NULL, "cyw43455-fw", &fw, &fw_bytes) == 0);
	CHECK(dtv_cyw43455_download(&g_w, "FR") == DTV_CYW43455_OK);
	g.in_startup = false;
	/* step 3: the firmware, the NVRAM and the CLM loaded; the firmware compared byte by byte */
	CHECK(g.fw_ready_sent && g.firmware_up);
	n = 0;
	for (uint32_t i = 0; i < fw_bytes; i++) {
		if (g.tcm[i] != fw[i]) {
			if (n++ == 0u) {
				printf("FAIL %s: the TCM differs from the firmware at byte %u (%02x != %02x)\n",
				       __func__, i, g.tcm[i], fw[i]);
			}
		}
	}
	CHECK(n == 0u);
	checks++;
	if (n != 0u) {
		failures++;
	}
	CHECK(g.vector_written == load_le32(fw));
	CHECK(g.clm_bytes_seen == F_CLM_BYTES);
	/* the NVRAM at the end of the TCM: "manfid=0x2d0\0" first, the board's MAC + 1, the token last */
	{
		const uint8_t *nv = g.tcm + F_TCM_BYTES - 64u;
		uint32_t at = 0, strings = 0, words;
		char mac_line[32];
		bool found_mac = false, found_ccode = false;

		/* walk back from the end: the token is the last word before the TCM's end */
		while (at < 64u && nv[at] != 0u) {
			at++;
		}
		(void)strings;
		/* find the macaddr line: the board MAC d8:3a:dd:11:22:33 + 1 on the NIC part */
		snprintf(mac_line, sizeof(mac_line), "macaddr=d8:3a:dd:11:22:34");
		for (uint32_t i = 0; i + strlen(mac_line) < 4096u; i++) {
			if (memcmp(g.tcm + F_TCM_BYTES - 4096u + i, mac_line, strlen(mac_line)) == 0 &&
			    g.tcm[F_TCM_BYTES - 4096u + i + strlen(mac_line)] == 0u) {
				found_mac = true;
				break;
			}
		}
		(void)at;
		(void)words;
		(void)found_ccode;
		CHECK(found_mac);
	}
	/* step 4: the lines */
	CHECK(log_count("firmware ready") == 1u);
	CHECK(log_count("version 7.45.265") == 1u);
	CHECK(log_count("MAC d8:3a:dd:11:22:34") == 1u);
	CHECK(log_count("country FR (dtvwifi_country)") == 1u);
	CHECK(log_count("CLM loaded") == 1u);
	CHECK(g.retry_srl == DTV_CYW_FRAME_TRIES && g.retry_lrl == DTV_CYW_FRAME_TRIES);
	CHECK(g_w.short_tries == DTV_CYW_FRAME_TRIES && g_w.long_tries == DTV_CYW_FRAME_TRIES);
	CHECK(log_count("frame retry limits: short=15 long=15") == 1u);
	/* the 43455's flow control was set before F2 carried frames */
	CHECK(g.f2_watermark_set && g.mesbusy_set && g.devctl_set);
	CHECK(fake_irq_armed == 1u && !fake_irq_masked);
	/* step 5: the scan */
	CHECK(run_until(scan_done, 2000u));
	CHECK(g_w.bss_count == 3u);
	CHECK(g.escans_started == 1u);
	{
		/* the table: the channels, the bands, the security, the names' lengths */
		struct dtv_cyw43455_bss table[DTV_CYW_BSS_MAX];
		uint32_t count = dtv_cyw43455_scan_table(&g_w, table, DTV_CYW_BSS_MAX);
		int seen44 = -1, seen6 = -1;

		CHECK(count == 3u);
		for (uint32_t i = 0; i < count; i++) {
			if (table[i].channel == 44u) {
				seen44 = (int)i;
			}
			if (table[i].channel == 6u) {
				seen6 = (int)i;
			}
		}
		CHECK(seen44 >= 0 && table[seen44].band_5g == 1u && table[seen44].security == 0u);
		CHECK(seen6 >= 0 && table[seen6].band_5g == 0u && table[seen6].security == 4u);
		CHECK(table[2].channel == 11u && table[2].band_5g == 0u && table[2].security == 2u);
	}
	/* the lines of the results: an OUI's three bytes, never a name */
	CHECK(log_count("bss d8:3a:dd ch 6") == 1u);
	CHECK(log_count("bss 00:1a:11 ch 44") == 1u);
	CHECK(log_count("rssi -45") == 1u && log_count("rssi -55") == 1u && log_count("rssi -65") == 1u);
	CHECK(log_count("name 13") == 1u && log_count("name 0") == 1u && log_count("name 32") == 1u);
	CHECK(log_count("WPA2/WPA3") == 1u && log_count(" rssi -55 open") == 1u && log_count(" rssi -65 WPA ") == 1u);
	CHECK(!log_has("NNNN")); /* the name of the fake never in the log */
	CHECK(log_count("scan 1: 3 networks (1 in 5 GHz, 1 open)") == 1u);
	/* the second scan comes 30 s later at the earliest */
	CHECK(g.now - g_w.scan_started_us < DTV_CYW_SCAN_INTERVAL_US + 1000000u);
	/* the lines of the results are printed once per scan */
	CHECK(log_count("escan complete") == 1u);
	if (getenv("FAKE_LOG")) {
		fputs(g.log_text, stdout);
		printf("  bss_count=%u scan_reports=%u scan_invalid=%u rx_events=%u lines=%u/%u\n",
		       g_w.bss_count, g_w.scan_reports, g_w.stats.scan_invalid, g_w.stats.rx_events,
		       g.log_lines, F_LOG_LINES);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(g.radio_value == DTV_CYW_WLC_RADIO_OFF);
	CHECK(!g.firmware_up);
	CHECK(!g.wl_on);
}

/* A scan under dtvquiet=1 (w->quiet, set by the shell after init, as DtvWiFi::start does):
 * one line per scan with the count, and no bss line at all — the OUI and the name's length
 * of a neighbour's network are personal data.  The table is kept all the same. */
static void scenario_scan_quiet(void)
{
	fake_reset();
	core_init();
	g_w.quiet = true; /* dtvquiet=1 */
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	CHECK(run_until(scan_done, 2000u));
	CHECK(g_w.bss_count == 3u);
	/* one line per scan with the count, which scan_log_table already prints */
	CHECK(log_count("scan 1: 3 networks (1 in 5 GHz, 1 open)") == 1u);
	/* no bss line, no "escan complete" line, and no network's name anywhere */
	CHECK(log_count("bss ") == 0u);
	CHECK(log_count("escan complete") == 0u);
	CHECK(!log_has("NNNN"));
	/* the table is kept all the same: the station matches a join against it */
	{
		struct dtv_cyw43455_bss table[DTV_CYW_BSS_MAX];

		CHECK(dtv_cyw43455_scan_table(&g_w, table, DTV_CYW_BSS_MAX) == 3u);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(!g.wl_on);
}

static void scenario_data_path(void)
{
	uint8_t frame[DTV_CYW_DATA_MAX];
	uint32_t len = 0, sent = 0, i, refused = 0, pushed = 0;
	uint8_t f[DTV_CYW_BUF_RX];

	fake_reset();
	core_init();
	bring_up(NULL);
	port_open();
	g.in_startup = false;
	/*
	 * Twenty frames in a row.  The peer starts with a window of four credits and slides it
	 * with every frame it takes; the core learns the window from the credit byte of the
	 * frames the peer sends (the dongle's tx_max in every SDPCM header).  So when the core
	 * answers EBUSY the test pushes a frame of the peer's -- which carries the new window --
	 * and runs the thread's pass: the sender must then go on.  Nothing is dropped and the
	 * sequences stay consecutive.
	 */
	for (i = 0; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)i;
	}
	store_be16(frame + 12, 0x0800);
	for (i = 0; i < 200u && sent < 20u; i++) {
		int rc = dtv_cyw43455_send_data(&g_w, frame, 60u);

		if (rc == DTV_CYW43455_EBUSY) {
			refused++;
			queue_push(f, data_frame(f, (uint8_t)(0x80u + pushed)));
			pushed++;
			CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
			CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
			if (getenv("FAKE_TRACE")) {
				printf("  after push %u: rx_data=%u dropped=%u head=%u tail=%u queue=%u..%u "
				       "pending=%02x masked=%d\n",
				       pushed, g_w.stats.rx_data, g_w.stats.data_dropped, g_w.data_head,
				       g_w.data_tail, g.queue_head, g.queue_tail, g.f0[DTV_CYW_CCCR_INT_PENDING],
				       fake_irq_masked);
			}
			continue;
		}
		CHECK(rc == DTV_CYW43455_OK);
		sent++;
	}
	CHECK(sent == 20u);
	CHECK(refused >= 1u && refused <= 8u); /* the window closes, and opens again */
	CHECK(g.data_frames_rx == 20u);
	CHECK(g.last_data_len == 60u && memcmp(g.last_data, frame, 60u) == 0);
	CHECK(g_w.stats.tx_data == 20u);
	/* a frame of the wrong size is refused before it reaches the card */
	CHECK(dtv_cyw43455_send_data(&g_w, frame, 10u) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_send_data(&g_w, frame, 2000u) == DTV_CYW43455_EINVAL);
	/* the frames the peer pushed meanwhile are in the ring, in order */
	for (i = 0; i < pushed; i++) {
		uint8_t got[DTV_CYW_DATA_MAX];

		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_OK);
		CHECK(len == 60u && got[14] == 0x80u + i);
	}
	/* three more data frames: received in order */
	for (i = 0; i < 3u; i++) {
		queue_push(f, data_frame(f, (uint8_t)i));
	}
	CHECK(run_until(never, 4u) || true);
	for (i = 0; i < 3u; i++) {
		uint8_t got[DTV_CYW_DATA_MAX];

		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_OK);
		CHECK(len == 60u && got[14] == i);
	}
	CHECK(dtv_cyw43455_receive_data(&g_w, frame, sizeof(frame), &len) == DTV_CYW43455_EBUSY);
	CHECK(g_w.stats.rx_data == pushed + 3u);
	CHECK(g_w.stats.credit_waits == refused);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_glom(void)
{
	fake_reset();
	g.scenario_glom = true;
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	port_open();
	g.in_startup = false;
	CHECK(run_until(scan_done, 2000u));
	/* the glommed event and data frame were both taken: the BSS of the event is in the table,
	 * the data frame of the glom is in the ring */
	CHECK(g_w.bss_count == 3u);
	CHECK(g_w.stats.rx_data == 1u);
	CHECK(g_w.stats.bad_glom == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_truncated(void)
{
	uint8_t f[DTV_CYW_BUF_RX];
	uint32_t l;

	fake_reset();
	core_init();
	bring_up(NULL);
	/* a frame is cut after its first block: the card raises a CRC error */
	l = data_frame(f, 7);
	CHECK(l == DTV_CYW_SDPCM_HEADER + 64u);
	g.scenario_truncate = true;
	queue_push(f, l);
	g.in_startup = false;
	{
		int rc = 0;

		for (uint32_t i = 0; i < 100u && g.scenario_truncate; i++) {
			rc = dtv_cyw43455_service(&g_w);
		}
		/* the frame is dropped, counted, and the driver goes on: the card still answers */
		CHECK(rc == DTV_CYW43455_OK || rc == DTV_CYW43455_EIO);
		CHECK(g_w.stats.bad_header + g_w.stats.truncated >= 1u);
		CHECK(run_until(scans_at_least_2, 4000u));
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_bad_header(void)
{
	fake_reset();
	core_init();
	bring_up(NULL);
	g.in_startup = false;
	/* a frame whose size and complement disagree: the read is terminated */
	{
		uint8_t f[DTV_CYW_BUF_RX];

		memset(f, 0, 64);
		store_le16(f, 40u);
		store_le16(f + 2, 0x1234u); /* not the complement */
		f[5] = DTV_CYW_SDPCM_CHANNEL_DATA;
		f[7] = DTV_CYW_SDPCM_HEADER;
		queue_push(f, 64u);
	}
	{
		int rc;

		for (uint32_t i = 0; i < 100u; i++) {
			rc = dtv_cyw43455_service(&g_w);
			if (g_w.stats.bad_header > 0u) {
				break;
			}
		}
		/* a bad frame is refused, counted and the pass goes on: the driver is not ended */
		CHECK(rc == DTV_CYW43455_OK);
	}
	CHECK(g_w.stats.bad_header == 1u);
	CHECK(log_count("bad SDPCM header") == 1u);
	/* the read frame was terminated */
	CHECK(g.f1[DTV_CYW_SB_FRAME_CTRL] == DTV_CYW_SB_FRAMECTRL_RF_TERM);
	/* the driver goes on: the next scan completes */
	g.in_startup = false;
	CHECK(run_until(scans_at_least_2, 4000u));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_dead_card(void)
{
	fake_reset();
	core_init();
	bring_up(NULL);
	g.in_startup = false;
	/* the card stops answering: the service ends with an error, never a hang */
	g.scenario_dead = true;
	{
		int rc = dtv_cyw43455_service(&g_w);

		CHECK(rc != DTV_CYW43455_OK);
		CHECK(rc == DTV_CYW43455_EIO || rc == DTV_CYW43455_ETIMEDOUT);
	}
	CHECK(g.now - g_w.scan_started_us < 60000000u); /* no wait was unbounded */
	/* stop still puts everything back */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(!g.wl_on);
}

static void scenario_credits(void)
{
	uint8_t frame[64];
	uint32_t i, credit_before = 0;

	fake_reset();
	core_init();
	bring_up(NULL);
	port_open();
	g.scenario_lose_credit = true;
	g.in_startup = false;
	credit_before = g_w.tx_credit;
	/* the chip grants no credit: the frames go while the window is open, then EBUSY */
	for (i = 0; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)i;
	}
	{
		int rc = DTV_CYW43455_OK;
		uint32_t sent = 0, refused = 0;

		while (rc == DTV_CYW43455_OK) {
			rc = dtv_cyw43455_send_data(&g_w, frame, 60u);
			if (rc == DTV_CYW43455_OK) {
				sent++;
			} else if (rc == DTV_CYW43455_EBUSY) {
				refused++;
			}
			if (sent + refused > 10u) {
				break;
			}
			/* the chip does not grant: the thread's pass must not send either */
			(void)dtv_cyw43455_service(&g_w);
		}
		CHECK(sent >= 1u && sent <= 4u);
		CHECK(refused == 1u);
		CHECK(g.data_frames_rx == sent);
		/* The window never moved: the credit stayed what it was when the chip fell silent. */
		CHECK(g.credit == credit_before);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_irq_storm(void)
{
	fake_reset();
	core_init();
	bring_up(NULL);
	g.in_startup = false;
	/* the card keeps DAT1 asserted after the drain: the line must stay masked */
	g.scenario_irq_storm = true;
	g.f0[DTV_CYW_CCCR_INT_PENDING] = DTV_CYW_CCCR_INT_FUNC1;
	{
		int rc = DTV_CYW43455_OK;

		for (uint32_t i = 0; i < 20u; i++) {
			rc = dtv_cyw43455_service(&g_w);
		}
		CHECK(rc == DTV_CYW43455_OK);
	}
	CHECK(fake_irq_masked);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_scan_timeout(void)
{
	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	g.scenario_scan_timeout = true;
	/* the firmware never answers the scan: it is timed out, logged, and the next one runs */
	{
		int rc = DTV_CYW43455_OK;

		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK); /* the pass that starts the scan */
		CHECK(g_w.scan_pending);
		for (uint32_t i = 0; i < 200u && g_w.scan_pending; i++) {
			rc = dtv_cyw43455_service(&g_w);
			CHECK(rc == DTV_CYW43455_OK);
		}
		CHECK(!g_w.scan_pending);
		CHECK(rc == DTV_CYW43455_OK);
		/* six seconds at most, and the pass after the timeout is clean */
		CHECK(g.now - g_w.scan_started_us < DTV_CYW_SCAN_US + 2u * DTV_CYW_POLL_US);
	}
	g.scenario_scan_timeout = false;
	CHECK(log_count("escan timed out") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_poll_only(void)
{
	fake_reset();
	core_init();
	/* no interrupt from the kernel: the core polls, and everything still works */
	fake_ops.irq_arm = NULL;
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	CHECK(run_until(scan_done, 2000u));
	CHECK(log_count("card interrupt unavailable: polling") == 1u);
	fake_ops.irq_arm = fake_irq_arm;
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_country_default(void)
{
	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	/* the NVRAM's country, read back from the firmware */
	CHECK(log_count("country DE") == 1u);
	CHECK(log_count("dtvwifi_country") == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* ---- The station scenarios (stage 2) --------------------------------------------------------- */

/* The fake's WPA2 network (scan_bss[0]): its name is 13 bytes of 'N', its channel 6. */
static const uint8_t k_ap_ssid[13] = {'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N', 'N'};
static const uint8_t k_ap_bssid[6] = {0xd8, 0x3a, 0xdd, 0x22, 0x33, 0x40};
static uint8_t k_pmk[32];

/* The core up, its table filled, the access point ready. */
static void station_bring_up(void)
{
	fake_reset();
	core_init();
	bring_up(NULL);
	for (unsigned i = 0; i < 32u; i++) k_pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(k_pmk, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), g_w.bss[0].rsn_ie, g_w.bss[0].rsn_ie_len);
}

static struct dtv_cyw43455_link link_now(void)
{
	struct dtv_cyw43455_link st;

	memset(&st, 0, sizeof(st));
	CHECK(dtv_cyw43455_link_state(&g_w, &st) == 0);
	return st;
}

/* Runs passes until the link is in a state; answers whether it came. */
static bool station_until(enum dtv_cyw43455_link_state want, unsigned passes)
{
	for (unsigned i = 0; i < passes; i++) {
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
		if (link_now().state == want) {
			return true;
		}
	}
	return false;
}

static void station_passes(unsigned passes)
{
	while (passes-- != 0u) CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
}

static bool station_up(void)
{
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(link_now().state == DTV_CYW_LINK_JOINING); /* at once: not what was before */
	return station_until(DTV_CYW_LINK_UP, 500u);
}

/* Nothing is left of a network that was given up: the port closed, the firmware out of it, no
 * key in it, no secret in the core. */
static void check_out(void)
{
	static const uint8_t zeros[64];

	CHECK(!g_w.associated);
	CHECK(!g.ap_joined);
	CHECK(!g.key_set[0] && !g.key_set[1] && !g.key_set[2] && !g.key_set[3]);
	CHECK(memcmp(g_w.join_pmk, zeros, 32) == 0);
	CHECK(memcmp(g_w.request_pmk, zeros, 32) == 0);
	CHECK(memcmp(g_w.wpa2.pmk, zeros, 32) == 0);
	CHECK(memcmp(g_w.wpa2.ptk, zeros, 48) == 0);
	CHECK(memcmp(g_w.join_ssid, zeros, 32) == 0);
}

static void scenario_join_works(void)
{
	uint8_t frame[60] = {0}, got[DTV_CYW_DATA_MAX], f[DTV_CYW_BUF_RX];
	struct dtv_cyw43455_link st;
	uint32_t len = 0;

	for (unsigned early = 0; early < 2u; early++) {
		station_bring_up();
		/* the second time the association and M1 come before the answer to the command */
		g.ap_early = early != 0u;
		frame[12] = 0x08;
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
		queue_push(f, data_frame(f, 1));
		station_passes(2u);
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
		CHECK(g_w.data_blocked_tx == 1u && g_w.data_blocked_rx == 1u); /* in no network: closed */

		CHECK(station_up());
		st = link_now();
		CHECK(st.refusal == DTV_CYW_REFUSED_NONE && st.channel == 6u && st.rssi == -45);
		CHECK(memcmp(st.bssid, k_ap_bssid, 6) == 0);
		CHECK(st.joins == 1u && st.eapol_received == 2u && st.eapol_sent == 2u);
		CHECK(g.ap_handshake_done && g.ap_m2_received == 1u && g.ap_m4_received == 1u);
		CHECK(g.ap_keys_installed == 2u && g.key_set[0] && g.key_set[1]);
		CHECK(memcmp(g.key[0], g.ap_ptk + 32, 16) == 0 && memcmp(g.key[1], g.ap_gtk, 16) == 0);
		/* what we asked for: CCMP and PSK alone */
		CHECK(g.ap_wpaie_len == sizeof(k_rsn_ie) && memcmp(g.ap_wpaie, k_rsn_ie, sizeof(k_rsn_ie)) == 0);
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_OK);
		queue_push(f, data_frame(f, 2));
		station_passes(2u);
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_OK && got[14] == 2u);
		/* a frame that nobody took before the leave is not given after it */
		queue_push(f, data_frame(f, 3));
		station_passes(2u);
		CHECK(dtv_cyw43455_leave(&g_w) == 0);
		CHECK(station_until(DTV_CYW_LINK_IDLE, 5u));
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
		check_out();
		CHECK(g.ap_disassoc == 1u && link_now().leaves == 1u);
		/* and again, the firmware's late "link down" of the first one notwithstanding */
		CHECK(station_up());
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		check_out();
	}
}

static void scenario_join_refused(void)
{
	static const uint8_t other[4] = {'X', 'Y', 'Z', '1'};
	uint8_t wrong[32], long_name[32];
	struct dtv_cyw43455_link st;

	/* a wrong passphrase: the access point does not answer M2, and does not say why */
	station_bring_up();
	memset(wrong, 0x77, sizeof(wrong));
	g.ap_expect_mic_refusal = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), wrong) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 500u));
	st = link_now();
	CHECK(st.refusal == DTV_CYW_REFUSED_MIC && st.rejoins == 0u && g.ap_m2_received == 1u);
	CHECK(g.ap_keys_installed == 0u);
	check_out();
	/* the right one after it */
	g.ap_expect_mic_refusal = false;
	CHECK(station_up());

	/* the same, from an access point that says so by a deauthentication */
	station_bring_up();
	g.ap_expect_mic_refusal = true;
	g.ap_deauth_on_mic = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), wrong) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_MIC && link_now().rejoins == 0u);
	check_out();

	/* associated, and no M1 */
	station_bring_up();
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 20u));
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 500u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TIMEOUT);
	check_out();

	/* the association fails, then never comes */
	station_bring_up();
	g.ap_assoc_status = 3u;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_ASSOCIATION);
	check_out();
	g.ap_assoc_status = 0xffffffffu;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 500u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TIMEOUT);
	check_out();

	/* no such name; a WPA network with TKIP */
	CHECK(dtv_cyw43455_join(&g_w, other, sizeof(other), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_NOT_FOUND);
	memset(long_name, 'N', sizeof(long_name));
	CHECK(dtv_cyw43455_join(&g_w, long_name, sizeof(long_name), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TKIP);
	check_out();

	/* no random bytes */
	fake_random_fails = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_NO_ENTROPY);
	fake_random_fails = false;
	check_out();

	/* arguments */
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, 0u, k_pmk) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_join(&g_w, long_name, 33u, k_pmk) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_join(&g_w, NULL, 4u, k_pmk) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == DTV_CYW43455_ENODEV);
}

/* What the beacon's RSN element lets us join, or not. */
static void scenario_networks(void)
{
#define OUI 0x00, 0x0f, 0xac
	static const struct {
		uint8_t security, len;
		uint8_t ie[64];
		enum dtv_cyw43455_refusal want;
	} t[] = {
		{0, 0, {0}, DTV_CYW_REFUSED_OPEN},
		{1, 0, {0}, DTV_CYW_REFUSED_WEP},
		{3, 0, {0}, DTV_CYW_REFUSED_TKIP}, /* WPA has the privacy bit too: not WEP */
		{5, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_NONE},
		{5, 20, {48, 18, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 2}, DTV_CYW_REFUSED_NONE},
		/* CCMP beside TKIP for us, PSK beside SAE, protected frames possible */
		{7, 30, {48, 28, 1, 0, OUI, 4, 2, 0, OUI, 2, OUI, 4, 2, 0, OUI, 8, OUI, 2, 0x80, 0}, DTV_CYW_REFUSED_NONE},
		{5, 22, {48, 20, 1, 0, OUI, 2, 1, 0, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_TKIP}, /* the group */
		{5, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 2, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_TKIP},
		{5, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 8, 0xc0, 0}, DTV_CYW_REFUSED_WPA3},
		{5, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 2, 0xc0, 0}, DTV_CYW_REFUSED_WPA3}, /* PMF required */
		{5, 22, {48, 20, 2, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_WPA3},
		/* lists that do not fit, an element that does not say its length, one that was not kept */
		{5, 22, {48, 20, 1, 0, OUI, 4, 9, 0, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_WPA3},
		{5, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 4, 3, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_WPA3},
		{5, 22, {48, 20, 1, 0, OUI, 4, 0xff, 0xff, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_WPA3},
		{5, 22, {48, 21, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 2, 0, 0}, DTV_CYW_REFUSED_WPA3},
		{5, 20, {48, 18, 1, 0, OUI, 4, 3, 0, OUI, 4, OUI, 4, OUI, 4}, DTV_CYW_REFUSED_WPA3},
		{5, 0, {0}, DTV_CYW_REFUSED_WPA3},
	};
#undef OUI
	uint8_t request[DTV_CYW_JOIN_BYTES];
	struct dtv_cyw43455_bss b;

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&b, 0xee, sizeof(b));
		b.security = t[i].security;
		b.rsn_ie_len = t[i].len;
		memcpy(b.rsn_ie, t[i].ie, t[i].len);
		if (station_network(&b) != t[i].want) {
			printf("    network %u: %d\n", i, station_network(&b));
		}
		CHECK(station_network(&b) == t[i].want);
	}
	/* the chanspec in the 5 GHz band and dwell parameters (Project Malum, commit 85ae010) */
	b.band_5g = 1;
	b.channel = 44;
	station_pack_join(&g_w, request, &b);
	CHECK(load_le16(request + 68) == (0xc000u | 0x1000u | 44u));
	CHECK(load_le32(request + 40) == DTV_CYW_JOIN_NPROBES);
	CHECK(load_le32(request + 44) == DTV_CYW_JOIN_ACTIVE_MS);
	CHECK(load_le32(request + 48) == DTV_CYW_JOIN_PASSIVE_MS);
	CHECK(load_le32(request + 52) == 0xffffffffu);
}

static void scenario_handshake_attacks(void)
{
	static const uint8_t tkip_rsn[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 2, 1, 0, 0, 0x0f, 0xac, 2, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
	uint8_t frame[DTV_CYW_BUF_RX], old_m3[DTV_CYW_BUF_RX], anonce[32];
	uint32_t len, old_m3_len;

	/* M3 twice: answered twice, each key set once (the fake refuses a key set again) */
	station_bring_up();
	g.ap_send_m3_twice = true;
	CHECK(station_up());
	station_passes(20u);
	CHECK(g.ap_m3_sent == 2u && g.ap_m4_received == 2u && g.ap_keys_installed == 2u);
	CHECK(link_now().state == DTV_CYW_LINK_UP);

	/* the whole handshake played back, then an M1 of somebody's: no key moves */
	old_m3_len = g.ap_last_m3_len;
	memcpy(old_m3, g.ap_last_m3, old_m3_len);
	g.ap_ignore_m2 = true;
	len = ap_eapol_frame(frame, 0x008au, g.ap_anonce, NULL, 0u, false, g_w.mac);
	queue_push(frame, len);
	station_passes(5u);
	queue_push(old_m3, old_m3_len);
	station_passes(5u);
	memset(anonce, 0x5a, sizeof(anonce));
	len = ap_eapol_frame(frame, 0x008au, anonce, NULL, 0u, false, g_w.mac);
	queue_push(frame, len);
	station_passes(80u); /* longer than a handshake may take: the link stays */
	CHECK(link_now().state == DTV_CYW_LINK_UP && g.ap_keys_installed == 2u && g.ap_disassoc == 0u);

	/* twenty of them in a row, and the end of the link behind them: it is not lost */
	for (unsigned i = 0; i < 20u; i++) queue_push(frame, len);
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 40u));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* M3 signs other ciphers than the beacon's: out, and not again */
	station_bring_up();
	g.ap_m3_rsn_override = true;
	memcpy(g.ap_m3_rsn, tkip_rsn, sizeof(tkip_rsn));
	g.ap_m3_rsn_len = sizeof(tkip_rsn);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 100u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_RSN_MISMATCH);
	station_passes(100u);
	CHECK(link_now().state == DTV_CYW_LINK_REFUSED && link_now().rejoins == 0u);
	CHECK(g.ap_keys_installed == 0u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_data_before_keys(void)
{
	uint8_t frame[60] = {0}, got[DTV_CYW_DATA_MAX], f[DTV_CYW_BUF_RX];
	uint32_t len = 0;

	station_bring_up();
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 50u));
	frame[12] = 0x08;
	CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
	queue_push(f, data_frame(f, 9));
	station_passes(2u);
	CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
	CHECK(link_now().data_blocked_tx == 1u && link_now().data_blocked_rx == 1u);
	ap_send_m1(g_w.mac);
	CHECK(station_until(DTV_CYW_LINK_UP, 100u));
	/* what came before the keys does not come out after them */
	CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
	CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_rejoin(void)
{
	uint64_t t0;

	/* the access point ends the link: a deauthentication, then the firmware's "link down" */
	station_bring_up();
	CHECK(station_up());
	ap_send_deauth();
	ap_send_link_down();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_DEAUTH && !g_w.associated);
	CHECK(!g.key_set[0] && !g.key_set[1]);
	t0 = g.now;
	CHECK(station_until(DTV_CYW_LINK_UP, 100u));
	CHECK(g.now - t0 >= 900000u && g.now - t0 < 3000000u);
	CHECK(link_now().rejoins == 1u && link_now().joins == 2u && g.ap_keys_installed == 4u);

	/* it goes away for good: three tries, 2 s and 4 s apart now, then nothing of it is kept */
	g.ap_assoc_status = 0xffffffffu;
	ap_send_link_down();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 2000u));
	CHECK(link_now().rejoins == 3u && link_now().joins == 4u);
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TIMEOUT);
	check_out();

	/* nor does an access point that is silent after M2 end it at once: the passphrase was right
	 * a moment ago */
	g.ap_assoc_status = 0u;
	CHECK(station_up());
	g.ap_ignore_m2 = true;
	ap_send_link_down();
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 2000u));
	CHECK(link_now().rejoins == 6u && link_now().refusal == DTV_CYW_REFUSED_MIC);
	check_out();
	g.ap_ignore_m2 = false;

	/* a link that was steady has its three tries back; a leave ends the wait at once */
	g.ap_assoc_status = 0u;
	CHECK(station_up());
	for (unsigned n = 0; n < 5u; n++) {
		station_passes(310u); /* 31 s */
		CHECK(link_now().state == DTV_CYW_LINK_UP);
		ap_send_deauth();
		CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
		CHECK(g_w.join_tries == 1u);
		if (n < 4u) CHECK(station_until(DTV_CYW_LINK_UP, 100u));
	}
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(station_until(DTV_CYW_LINK_IDLE, 3u));
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_group_keys(void)
{
	/* the group key changes slot, then the same message comes again */
	station_bring_up();
	CHECK(station_up());
	ap_send_g1(g_w.mac, 2u);
	station_passes(5u);
	CHECK(g.ap_g2_received == 1u && g.ap_keys_installed == 3u && g.key_set[2]);
	CHECK(memcmp(g.key[2], g.ap_gtk, 16) == 0);
	queue_push(g.ap_last_g1, g.ap_last_g1_len);
	station_passes(5u);
	CHECK(g.ap_keys_installed == 3u && link_now().state == DTV_CYW_LINK_UP);
	/* a group key for the pairwise key's slot: out */
	ap_send_g1(g_w.mac, 0u);
	CHECK(station_until(DTV_CYW_LINK_WAITING, 10u) || link_now().state == DTV_CYW_LINK_UP);
	CHECK(memcmp(g.key[0], g.ap_gtk, 16) != 0);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* an M3 without a group key: the port waits for one */
	station_bring_up();
	g.ap_m3_without_gtk = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(!station_until(DTV_CYW_LINK_UP, 10u) && !g_w.associated);
	if (g.key_set[0]) {
		ap_send_g1(g_w.mac, 1u);
		CHECK(station_until(DTV_CYW_LINK_UP, 10u) && g.key_set[1]);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* the firmware refuses a key: no half-open link */
	for (unsigned n = 1; n <= 2u; n++) {
		station_bring_up();
		g.key_refuse = n;
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 100u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_FIRMWARE);
		check_out();
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}
}

static void scenario_requests(void)
{
	struct dtv_cyw43455_bss table[DTV_CYW_BSS_MAX];
	uint32_t scans;

	station_bring_up();
	/* one slot: a second join waits, a leave takes its place and wipes it */
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == DTV_CYW43455_EBUSY);
	CHECK(dtv_cyw43455_scan_request(&g_w) == DTV_CYW43455_EBUSY);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	station_passes(3u);
	CHECK(link_now().state == DTV_CYW_LINK_IDLE && link_now().joins == 0u);
	check_out();
	/* a leave in the middle of a join */
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	station_passes(1u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(station_until(DTV_CYW_LINK_IDLE, 5u));
	station_passes(20u);
	CHECK(link_now().state == DTV_CYW_LINK_IDLE);
	check_out();
	/* a scan on request, its end seen from outside; a join asked during it waits for its end */
	scans = link_now().scans;
	CHECK(dtv_cyw43455_scan_request(&g_w) == 0);
	CHECK(link_now().scanning);
	CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	CHECK(station_up());
	CHECK(link_now().scans == scans + 1u && !link_now().scanning);
	CHECK(dtv_cyw43455_scan_table(&g_w, table, DTV_CYW_BSS_MAX) == 3u);
	/* none by itself while the link is up, however long; one when it is asked for */
	station_passes(700u);
	CHECK(link_now().scans == scans + 1u && link_now().state == DTV_CYW_LINK_UP);
	CHECK(dtv_cyw43455_scan_request(&g_w) == 0);
	station_passes(50u);
	CHECK(link_now().scans == scans + 2u && link_now().state == DTV_CYW_LINK_UP);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* no credit: the answer to M1 waits for one, and nothing is lost */
	station_bring_up();
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 50u));
	g.hold_flow = true;
	ap_send_m1(g_w.mac);
	station_passes(5u);
	CHECK(g.ap_m2_received == 0u && link_now().state == DTV_CYW_LINK_KEYS);
	g.hold_flow = false;
	ap_send_link_up(); /* any frame carries the flow control */
	CHECK(station_until(DTV_CYW_LINK_UP, 50u));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* The shell's other threads against the core's own: run under the thread sanitizer too. */
static bool others_stop, others_torn;

static void *other_thread(void *arg)
{
	struct dtv_cyw43455_bss table[DTV_CYW_BSS_MAX];
	unsigned which = (unsigned)(uintptr_t)arg, n = 0;

	while (!__atomic_load_n(&others_stop, __ATOMIC_RELAXED)) {
		struct dtv_cyw43455_link st;

		/* one thread reads the table and nothing else: the lock of another call would order it */
		if (which == 1u) {
			uint32_t count = dtv_cyw43455_scan_table(&g_w, table, DTV_CYW_BSS_MAX);

			/* each entry whole: the name is as long as it says (and the copy is used, or the
			 * compiler drops the read that this thread is here to make) */
			for (uint32_t i = 0; i < count && i < DTV_CYW_BSS_MAX; i++) {
				for (uint32_t k = 0; k < DTV_CYW_SSID_MAX; k++) {
					if (table[i].ssid[k] != (k < table[i].ssid_len ? 'N' : 0)) {
						__atomic_store_n(&others_torn, true, __ATOMIC_RELAXED);
					}
				}
			}
		} else {
			(void)dtv_cyw43455_link_state(&g_w, &st);
			/* a scan, a join, a leave once it ended; each posted once the one before is taken */
			switch (n % 3u) {
			case 0: n += dtv_cyw43455_scan_request(&g_w) == 0 ? 1u : 0u; break;
			case 1: n += dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0 ? 1u : 0u; break;
			default: n += st.state == DTV_CYW_LINK_UP && dtv_cyw43455_leave(&g_w) == 0 ? 1u : 0u; break;
			}
		}
		usleep(50);
	}
	return NULL;
}

static void scenario_threads(void)
{
	pthread_t t[2];

	station_bring_up();
	__atomic_store_n(&others_stop, false, __ATOMIC_RELAXED);
	for (uintptr_t i = 0; i < 2u; i++) CHECK(pthread_create(&t[i], NULL, other_thread, (void *)i) == 0);
	/* 3000 passes at least, then as many as the other threads need: on a loaded machine the
	 * scheduler may give them little of the first ones.  Bounded, so a thread that does nothing
	 * still fails the counts below. */
	for (unsigned round = 0; round < 40u; round++) {
		station_passes(3000u);
		if (link_now().joins > 5u && link_now().scans > 5u && link_now().leaves > 5u) break;
	}
	__atomic_store_n(&others_stop, true, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < 2u; i++) pthread_join(t[i], NULL);
	CHECK(!__atomic_load_n(&others_torn, __ATOMIC_RELAXED));
	CHECK(link_now().joins > 5u && link_now().scans > 5u && link_now().leaves > 5u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(station_until(DTV_CYW_LINK_IDLE, 500u));
	CHECK(station_up());
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	check_out();
}

/*
 * Repair 2 (Project Malum, commit c565e2c, MIT): 15 frame retries (short and long) set after
 * the firmware starts; a firmware that refuses is logged and not fatal.
 */
static void scenario_retry_limits(void)
{
	/* Normal boot: short and long retry limits raised from 7/6 to 15/15. */
	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g.retry_srl == 15u && g.retry_lrl == 15u);
	CHECK(g_w.short_tries == 15u && g_w.long_tries == 15u);
	CHECK(log_count("frame retry limits: short=15 long=15") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* Firmware refuses SET_SRL and SET_LRL: logged, not fatal, defaults 7 and 6 remain. */
	fake_reset();
	g.scenario_refuse_retries = true;
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g.retry_srl == 7u && g.retry_lrl == 6u);
	CHECK(g_w.short_tries == 7u && g_w.long_tries == 6u);
	CHECK(log_count("short retry limit 15 refused") == 1u);
	CHECK(log_count("long retry limit 15 refused") == 1u);
	CHECK(log_count("frame retry limits: short=7 long=6") == 1u);
	g.in_startup = false;
	CHECK(run_until(scan_done, 2000u));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* Firmware refuses both SET and GET: still not fatal, limits recorded as 0 (-1 logged). */
	fake_reset();
	g.scenario_refuse_retries = true;
	g.scenario_refuse_retries_get = true;
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g_w.short_tries == 0u && g_w.long_tries == 0u);
	CHECK(log_count("frame retry limits: short=-1 long=-1") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* Helper: builds a fresh M3 with the current AP PTK and incremented replay counter, queued at
 * at_us (or immediately if at_us <= g.now). */
static void ap_schedule_m3_repeat(uint64_t at_us, bool new_replay)
{
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len;

	if (!new_replay) {
		timed_push(at_us, g.ap_last_m3, g.ap_last_m3_len);
		g.ap_m3_sent++;
		return;
	}
	/* Rebuild M3 with incremented replay counter (same PTK, same GTK). */
	{
		uint8_t kde[24] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x01, 0x00};
		uint8_t plain[64 + 24];
		uint32_t plain_len = 0;
		uint8_t wrapped[64 + 24 + 8];
		uint32_t wrapped_len;

		memcpy(plain, g.ap_rsn_ie, g.ap_rsn_ie_len);
		plain_len = g.ap_rsn_ie_len;
		memcpy(kde + 8, g.ap_gtk, 16u);
		memcpy(plain + plain_len, kde, 24u);
		plain_len += 24u;
		plain[plain_len++] = 0xddu;
		plain[plain_len++] = 0u;
		while (plain_len % 8u != 0u) plain[plain_len++] = 0u;
		wrapped_len = t_key_wrap(g.ap_ptk + 16, plain, plain_len, wrapped, sizeof(wrapped));
		g.ap_replay++;
		len = ap_eapol_frame(frame, 0x13cau, g.ap_anonce, wrapped, wrapped_len, true,
				     g_w.mac);
		memcpy(g.ap_last_m3, frame, len);
		g.ap_last_m3_len = len;
		timed_push(at_us, frame, len);
		g.ap_m3_sent++;
	}
}

/*
 * Repair 1 (Project Malum, commit 0f63300, MIT): M4 leaves before keys are installed, keys
 * wait 150 ms, M3 repeated 1/3/10 times during and after the wait (with same and higher replay
 * counters) sends M4 again, starts the wait over and never reinstalls
 * keys, and a disconnect or new join during the wait forgets the keys.
 */
static void scenario_key_delay(void)
{
	static const unsigned counts[] = {1u, 3u, 10u};

	/* 0. M3 arriving before M1 (before the wait): ignored, logged, zero keys installed. */
	station_bring_up();
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 50u));
	{
		uint8_t dummy_snonce[32];

		memset(dummy_snonce, 0x33, sizeof(dummy_snonce));
		ap_derive_ptk(dummy_snonce, g_w.mac);
		ap_send_m3(g_w.mac);
		station_passes(5u);
		CHECK(g.ap_m4_received == 0u && g.ap_keys_installed == 0u);
		CHECK(!dtv_wpa2_keys_pending(&g_w.wpa2));
		CHECK(log_count("EAPOL frame ignored") == 1u);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 1. Exact order on the wire (M4 -> 150 ms -> PTK -> GTK) and exact timestamp. */
	station_bring_up();
	g.wire_count = 0u;
	CHECK(station_up());
	{
		int m4_idx = -1, ptk_idx = -1, gtk_idx = -1;

		for (uint32_t i = 0; i < g.wire_count; i++) {
			if (g.wire[i].kind == WIRE_M4 && m4_idx < 0) m4_idx = (int)i;
			if (g.wire[i].kind == WIRE_KEY_PTK && ptk_idx < 0) ptk_idx = (int)i;
			if (g.wire[i].kind == WIRE_KEY_GTK && gtk_idx < 0) gtk_idx = (int)i;
		}
		CHECK(m4_idx >= 0 && ptk_idx > m4_idx && gtk_idx > ptk_idx);
		CHECK(g.wire[ptk_idx].at_us - g.wire[m4_idx].at_us == DTV_WPA2_KEY_DELAY_US);
		CHECK(g.wire[gtk_idx].at_us >= g.wire[ptk_idx].at_us);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 2. M3 repeated 1, 3, and 10 times during AND after the 150 ms wait, with incrementing
	 * replay counters: every repeat gets M4, and the keys install once, 150 ms after the
	 * last. */
	for (unsigned ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
		unsigned rep = counts[ci];

		station_bring_up();
		g.wire_count = 0u;
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		/* Run until M4 #1 is sent; keys must NOT be installed yet. */
		for (unsigned p = 0; p < 50u && g.ap_m4_received == 0u; p++) {
			CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
		}
		CHECK(g.ap_m4_received == 1u && g.ap_keys_installed == 0u);
		CHECK(link_now().state == DTV_CYW_LINK_KEYS && !g_w.associated);
		CHECK(dtv_wpa2_keys_pending(&g_w.wpa2));

		/* Schedule rep repeats of M3 during the remaining 150 ms wait (each spaced 4 ms
		 * apart so every repeat arrives on its own wake before t_m4 + 150 ms). */
		for (unsigned i = 0; i < rep; i++) {
			ap_schedule_m3_repeat(g.now + (uint64_t)(i + 1u) * 4000u, (i & 1u) != 0u);
		}
		CHECK(station_until(DTV_CYW_LINK_UP, 100u));
		CHECK(g.ap_m4_received == 1u + rep);
		CHECK(g.ap_keys_installed == 2u);
		/* The first PTK installation came AFTER all in-wait M4s, and 150 ms after the last. */
		{
			uint64_t ptk_at = 0u, m4_at = 0u;
			unsigned m4_before_ptk = 0u;

			for (uint32_t i = 0; i < g.wire_count; i++) {
				if (g.wire[i].kind == WIRE_KEY_PTK) {
					ptk_at = g.wire[i].at_us;
					break;
				}
				if (g.wire[i].kind == WIRE_M4) {
					m4_before_ptk++;
					m4_at = g.wire[i].at_us;
				}
			}
			CHECK(ptk_at == m4_at + DTV_WPA2_KEY_DELAY_US);
			CHECK(m4_before_ptk == 1u + rep);
		}

		/* Now repeat M3 rep times AFTER the wait with higher replay counters: all
		 * answered with M4, ZERO additional key installations (KRACK). */
		for (unsigned i = 0; i < rep; i++) {
			ap_schedule_m3_repeat(g.now, true);
			station_passes(2u);
		}
		CHECK(g.ap_m4_received == 1u + 2u * rep);
		CHECK(g.ap_keys_installed == 2u);
		CHECK(link_now().state == DTV_CYW_LINK_UP);
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	/* 3. Disconnect (leave) during the 150 ms wait forgets the keys. */
	station_bring_up();
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	for (unsigned p = 0; p < 50u && g.ap_m4_received == 0u; p++) {
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	}
	CHECK(g.ap_m4_received == 1u && g.ap_keys_installed == 0u);
	CHECK(dtv_wpa2_keys_pending(&g_w.wpa2));
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(station_until(DTV_CYW_LINK_IDLE, 10u));
	station_passes(10u); /* well past 150 ms */
	CHECK(g.ap_keys_installed == 0u);
	CHECK(!dtv_wpa2_keys_pending(&g_w.wpa2));
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 4. AP deauth during the 150 ms wait forgets the keys. */
	station_bring_up();
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	for (unsigned p = 0; p < 50u && g.ap_m4_received == 0u; p++) {
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	}
	CHECK(g.ap_m4_received == 1u && g.ap_keys_installed == 0u);
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 10u));
	station_passes(10u);
	CHECK(g.ap_keys_installed == 0u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 5. New join during the 150 ms wait forgets the old keys and installs only the new
	 * association's keys after its own 150 ms wait. */
	station_bring_up();
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	for (unsigned p = 0; p < 50u && g.ap_m4_received == 0u; p++) {
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	}
	CHECK(g.ap_m4_received == 1u && g.ap_keys_installed == 0u);
	{
		uint8_t first_tk[16];

		memcpy(first_tk, g.ap_ptk + 32, 16);
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		CHECK(station_until(DTV_CYW_LINK_UP, 100u));
		CHECK(g.ap_keys_installed == 2u); /* only the second join's keys installed */
		CHECK(memcmp(g.key[0], first_tk, 16) != 0);
		CHECK(memcmp(g.key[0], g.ap_ptk + 32, 16) == 0);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void push_outcome(uint32_t status, uint32_t delay_ms, uint32_t step_type,
			 uint32_t step_status, uint32_t step_reason, bool early_m1)
{
	struct fake_join_outcome *o = &g.join_outcomes[g.join_outcome_tail % F_OUTCOMES_MAX];

	o->status = status;
	o->delay_ms = delay_ms;
	o->step_type = step_type;
	o->step_status = step_status;
	o->step_reason = step_reason;
	o->send_early_m1 = early_m1;
	g.join_outcome_tail++;
}

/*
 * Repair 3 (Project Malum, commit 85ae010, MIT): failed join retried without rescanning up to
 * 3 tries in all and only in the first 6 seconds; password/security refusal (handshake began)
 * and aborted join are NOT retried; failed step, status and elapsed ms are logged; join dwell
 * stays 150 ms active on the channel.
 */
static void scenario_join_retry(void)
{
	uint32_t scans_before;

	/* 1. Not found (100 ms), then auth failed + assoc failed (5300 ms, total 5400 ms < 6 s),
	 * then succeeds (200 ms): 3 tries, 0 extra scans, AUTH and SET_SSID steps logged. */
	station_bring_up();
	scans_before = g.escans_started;
	push_outcome(3u, 100u, 0u, 0u, 0u, false);
	push_outcome(1u, 5300u, DTV_CYW_EVENT_AUTH, 5u, 0u, false);
	push_outcome(0u, 200u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_UP, 200u));
	CHECK(g.ap_join_cmds == 3u);
	CHECK(g.escans_started == scans_before); /* retried without rescanning */
	/* AUTH and ASSOC bits were enabled in event_msgs. */
	CHECK((g.event_msgs[DTV_CYW_EVENT_AUTH / 8u] & (1u << (DTV_CYW_EVENT_AUTH % 8u))) != 0u);
	CHECK((g.event_msgs[DTV_CYW_EVENT_ASSOC / 8u] & (1u << (DTV_CYW_EVENT_ASSOC % 8u))) != 0u);
	/* Dwell parameters in the join request: 3 probes, 150 ms active, 250 ms passive. */
	CHECK(load_le32(g.ap_last_join_req + 40) == 3u);
	CHECK(load_le32(g.ap_last_join_req + 44) == 150u);
	CHECK(load_le32(g.ap_last_join_req + 48) == 250u);
	CHECK(load_le32(g.ap_last_join_req + 52) == 0xffffffffu);
	/* Log says which step failed, with status and ms since join began. */
	CHECK(log_count("join step auth (status=5 reason=0 try=2 ms=") == 1u);
	CHECK(log_count("join step set_ssid failed (status=3 reason=0 try=1 ms=") == 1u);
	CHECK(log_count("join step set_ssid failed (status=1 reason=0 try=2 ms=") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 2. Stops at 3 tries even when a 4th would succeed, and logs ASSOC step failure. */
	station_bring_up();
	scans_before = g.escans_started;
	push_outcome(3u, 100u, 0u, 0u, 0u, false);
	push_outcome(1u, 100u, DTV_CYW_EVENT_ASSOC, 2u, 12u, false);
	push_outcome(3u, 100u, 0u, 0u, 0u, false);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 100u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_ASSOCIATION);
	CHECK(g.ap_join_cmds == 3u);
	CHECK(g.escans_started == scans_before);
	CHECK(log_count("join step assoc (status=2 reason=12 try=2 ms=") == 1u);
	CHECK(log_count("again=0)") == 1u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 3. Stops at 6 seconds: try 1 fails at 3500 ms (< 6 s -> retries), try 2 fails at
	 * +3000 ms (6500 ms >= 6 s -> stops at 2 tries, does NOT send try 3). */
	station_bring_up();
	scans_before = g.escans_started;
	push_outcome(1u, 3500u, 0u, 0u, 0u, false);
	push_outcome(1u, 3000u, 0u, 0u, 0u, false);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 200u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_ASSOCIATION);
	CHECK(g.ap_join_cmds == 2u);
	CHECK(g.escans_started == scans_before);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 4. Exact 6000 ms boundary: try 1 fails at 6000 ms (>= 6000 ms -> no retry). */
	station_bring_up();
	push_outcome(3u, 6000u, 0u, 0u, 0u, false);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 200u));
	CHECK(g.ap_join_cmds == 1u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 5. Aborted join (status=4): not retried. */
	station_bring_up();
	push_outcome(DTV_CYW_EVENT_STATUS_ABORTED, 100u, 0u, 0u, 0u, false);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 50u));
	CHECK(g.ap_join_cmds == 1u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* 6. No retry after a handshake began:
	 * (a) early M1 arrived before SET_SSID failure -> handshake_began blocks retry;
	 * (b) wrong password (M2 sent, AP deauths) -> 1 join only, no retry;
	 * (c) other ciphers in M3 than in the beacon -> no retry. */
	station_bring_up();
	push_outcome(1u, 100u, 0u, 0u, 0u, true);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 50u));
	CHECK(g.ap_join_cmds == 1u);
	CHECK(g.ap_m2_received == 1u);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	{
		uint8_t wrong[32];

		memset(wrong, 0x77, sizeof(wrong));
		station_bring_up();
		g.ap_expect_mic_refusal = true;
		g.ap_deauth_on_mic = true;
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), wrong) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 50u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_MIC);
		CHECK(g.ap_join_cmds == 1u && link_now().rejoins == 0u);
		check_out();
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	/* (c) RSN downgrade mismatch during handshake -> 1 join only, no retry. */
	{
		static const uint8_t tkip_rsn[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 2, 1, 0, 0,
						   0x0f, 0xac, 2, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};

		station_bring_up();
		g.ap_m3_rsn_override = true;
		memcpy(g.ap_m3_rsn, tkip_rsn, sizeof(tkip_rsn));
		g.ap_m3_rsn_len = sizeof(tkip_rsn);
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 50u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_RSN_MISMATCH);
		CHECK(g.ap_join_cmds == 1u && link_now().rejoins == 0u);
		check_out();
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	/* 7. Leave during a failing join cancels retry cleanly. */
	station_bring_up();
	push_outcome(3u, 500u, 0u, 0u, 0u, false);
	push_outcome(0u, 100u, 0u, 0u, 0u, false);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	station_passes(2u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(station_until(DTV_CYW_LINK_IDLE, 10u));
	station_passes(20u);
	CHECK(g.ap_join_cmds == 1u && link_now().state == DTV_CYW_LINK_IDLE);
	check_out();
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

int main(void)
{
	printf("== identify: the host, the pins, the card and the chip\n");
	scenario_identify();
	printf("== no firmware in the payload: the driver stops cleanly\n");
	scenario_no_firmware();
	printf("== the firmware up, a scan, the table and the lines\n");
	scenario_firmware();
	printf("== a scan under dtvquiet: one line with the count, no bss line\n");
	scenario_scan_quiet();
	printf("== the data path: twenty frames out, three in\n");
	scenario_data_path();
	printf("== a glommed superframe\n");
	scenario_glom();
	printf("== a truncated frame\n");
	scenario_truncated();
	printf("== a frame whose header does not check\n");
	scenario_bad_header();
	printf("== the card stops answering\n");
	scenario_dead_card();
	printf("== no credit: the sender waits\n");
	scenario_credits();
	printf("== the card keeps DAT1 asserted\n");
	scenario_irq_storm();
	printf("== a scan the firmware never ends\n");
	scenario_scan_timeout();
	printf("== no interrupt line: the poll alone\n");
	scenario_poll_only();
	printf("== the country of the NVRAM\n");
	scenario_country_default();
	printf("== the station: a join, the port, a leave\n");
	scenario_join_works();
	printf("== the station: the joins that are refused\n");
	scenario_join_refused();
	printf("== the station: which networks it takes\n");
	scenario_networks();
	printf("== the station: messages played back, forged, flooded, a downgrade\n");
	scenario_handshake_attacks();
	printf("== the station: data before the keys\n");
	scenario_data_before_keys();
	printf("== the station: the link lost and joined again\n");
	scenario_rejoin();
	printf("== the station: the group keys, a key the firmware refuses\n");
	scenario_group_keys();
	printf("== the station: the requests, the scans, no credit\n");
	scenario_requests();
	printf("== the station: other threads\n");
	scenario_threads();
	printf("== frame retry limits: 15 tries, and firmware refusal is not fatal\n");
	scenario_retry_limits();
	printf("== the station: M4 leaves 150 ms before keys, repeats, and disconnect during wait\n");
	scenario_key_delay();
	printf("== the station: failed join retried up to 3 tries in 6 s, never after handshake\n");
	scenario_join_retry();
	free(g.bp);
	free(g.tcm);
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
