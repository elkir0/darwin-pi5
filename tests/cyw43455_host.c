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
 * glommed superframe, data frames, a truncated frame, a frame whose header does not check.  It
 * lets its association request be read as the scenario says, and holds the command and data
 * lines after an error of the bus until they are reset, as the host does.
 *
 * It knows the speed of the link, as a board has it.  The card says in CCCR 0x14 whether it
 * offers DDR50 and takes its mode in bits 3:1 of CCCR 0x13; the host says it in CAPS1 and takes
 * its own in bits 2:0 of HOSTCTL2.  A CMD53 sent with the two in different modes ends in a data
 * CRC error; in DDR50 the card refuses an odd size.  The scenarios give a card that does not
 * offer the mode, one that takes the write and does not keep it, a host without it, patterns
 * that come back changed in DDR50, an upload that fails there, a CRC error later.  The buffer
 * data port has ops of its own in the core (rd_fifo, wr_fifo), and the fake's move a block the
 * same way, word by word: what crosses the port is hashed, so that the two ways are compared.
 *
 * It is strict on purpose, and fails the test on what the real device refuses or on a use
 * that would be a bug: a CMD53 whose block size is not the function's, a byte count of 0,
 * more than 511 blocks, a write to a function that is not enabled, an access to the TCM
 * before the CR4 is halted, a frame sent with no credit or a stale sequence number, a
 * download that is not read back, a CMD53 of an odd size in DDR50, a write of a register of the
 * card's make (CCCR 0x14), a wait that is not bounded (the clock of the fake does not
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
#define F_BSS_MAX 80u				 /* the networks of a scan */

enum wire_kind {
	WIRE_M2 = 1,
	WIRE_M4 = 2,
	WIRE_G2 = 3,
	WIRE_KEY_PTK = 4,
	WIRE_KEY_GTK = 5,
	WIRE_JOIN = 6,
	WIRE_DISASSOC = 7,
	WIRE_CRC = 8,	     /* a CMD53's data ends in a CRC error */
	WIRE_LINE_RESET = 9, /* the command and data lines reset */
};

/* How the firmware answers the read of its association request. */
enum assoc_answer_kind {
	ASSOC_ANSWERS = 0, /* what it sent */
	ASSOC_REFUSES,	   /* a status that is not 0 */
	ASSOC_SHORT,	   /* one byte less of the request than it announced */
	ASSOC_SILENT,	   /* nothing at all */
};

struct wire_event {
	enum wire_kind kind;
	uint64_t at_us;
	uint8_t detail;
};

struct fake_timed {
	bool active;
	bool escan; /* a result of the scan that runs: gone when it is stopped */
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

/* An event of a scripted SAE join, so long after the command. */
struct fake_step {
	uint32_t type, status, reason;
	uint16_t flags;
	uint32_t delay_ms;
};
#define F_STEPS_MAX 8u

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
	bool scenario_crc;	   /* the next read from F2 ends in a CRC error */
	bool lines_held;	   /* since an error of the bus: the lines stay busy until they are reset */
	bool reset_stuck;	   /* a reset of the lines never ends: its bit stays set */
	uint32_t full_resets;	   /* resets of the whole host written (bit 0) */
	uint32_t line_resets;	   /* resets of the command and data lines written (bits 1 and 2) */
	uint32_t resets_unclean;  /* of those, written while an error bit still stood */
	bool card_silent;	   /* the card answers no CMD5: none is there */
	bool scenario_lose_credit; /* the peer never grants more credits */
	uint32_t scenario_data_frames;
	bool scenario_irq_storm; /* the card keeps DAT1 asserted after the drain */
	bool scenario_scan_timeout;
	/* ---- The speed of the link: DDR50
	 * -------------------------------------------------------- */
	/* What the card and the host offer (CCCR 0x14 bit 2, CAPS1 bit 2).  Both offer it unless
	 * a scenario says else. */
	bool no_ddr50_card, no_ddr50_host;
	/* The mode each side is in, as its own register says: 1 high speed, 4 DDR50.  A CMD53 sent
	 * while they differ ends in a data CRC error, as on a board. */
	uint8_t card_mode, host_mode;
	uint8_t host_1v8; /* HOSTCTL2 bit 3, as last written */
	/* The scenario's faults.  The patterns come back wrong in DDR50: with the 1.8 V bit at 0
	 * alone, or at 0 and at 1.  The upload's read-back fails in DDR50.  A data CRC error
	 * comes at the n-th CMD53 from now. */
	bool ddr_corrupt_0, ddr_corrupt_1, ddr_upload_fails;
	uint32_t ddr_upload_crcs; /* the upload's transfers that ended so */
	/* The scenario's error of the bus: the n-th CMD53 from now ends in a data CRC error,
	 * after its bytes moved.  0: none is scripted. */
	uint32_t crc_at, cmd53_seen;	/* armed together, by crc_arm() alone */
	uint32_t ddr_writes, ddr_reads; /* the CMD53 done in DDR50, each way */
	uint32_t mode_mismatch; /* the CMD53 sent while the card and the host were not alike */
	uint32_t odd_ddr;	/* an odd-sized CMD53 sent in DDR50: refused, and said */
	uint32_t ddr_refused_by_card; /* the core asked a card for DDR50 it does not offer */
	bool ddr_card_drops_mode;     /* the card takes the write and keeps its mode: only the
				       * read-back tells */
	uint32_t ddr_dropped_by_card; /* the writes of DDR50 that card undid */
	uint32_t padding_sent;	      /* the bits the host sent past an odd count, gathered */
	bool odd_asked; /* the scenario asks for odd sizes in DDR50 on purpose: the fake counts
			 * them and does not fail the test for them */
	uint32_t stream_rd, stream_wr; /* the running hashes of the port's two streams */
	uint32_t stream_rd_words, stream_wr_words;
	uint32_t crcs_late;	      /* the CRC errors of crc_at that came */
	uint32_t ddr_before_upload;   /* the CMD53 in DDR50 before the upload's first */
	uint32_t ddr_upload_power_up; /* the power-up whose upload began; the first is 1 */
	/* Each write of HOSTCTL2: whether the card clock was off.  Each write of CCCR 0x13:
	 * whether the card clock ran. */
	uint32_t hostctl2_writes, hostctl2_clock_off;
	uint32_t cccr_written_clock_on, cccr_written_clock_off;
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
	uint32_t allmulti; /* the frames for a group are given to us */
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
	/* The association request as the firmware sent it, and how it lets it be read (Pectin,
	 * commit dbb7979).  The request holds the name, then our RSN element: the one the scenario
	 * puts there, else the "wpaie" the core gave, untouched. */
	uint8_t assoc_req[512];
	uint32_t assoc_req_len;
	uint8_t assoc_rsn[64]; /* the scenario's element; 0 bytes: the wpaie as it came */
	uint32_t assoc_rsn_len;
	enum assoc_answer_kind assoc_answer;
	uint32_t assoc_late_us;	   /* the answer comes that long after; 0: at once */
	uint32_t assoc_info_reads; /* the times the request's lengths were asked for */
	bool ap_strict_rsn;	   /* the router refuses an M2 that is not the request's, bit for bit */
	uint32_t ap_rsn_refused;   /* the M2 it refused for that */
	bool m1_one_credit;	   /* the scenario: M1's header says one credit is left */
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
	/* DAT1: the host latches the card's level, its line to the GIC follows its two enables, and
	 * the kernel masks that line before it runs the handler */
	bool dat1_latched, gic_masked;
	uint8_t intx_read;    /* CCCR INTx as the core last read it */
	uint32_t irq_pending; /* the shell's fWake */
	uint32_t irqs_delivered;
	/* the data path's timing */
	bool scenario_no_poll;	 /* the safety net is 10 s away */
	uint32_t echo_us;	 /* the peer answers each data frame after that long; 0: never */
	uint64_t work_at;	 /* when the interface gives the shell a frame to send; 0: none */
	bool push_at_arm;	 /* a frame comes as the core turns the host's enables on */
	bool data_behind_answer; /* a data frame right behind the answer to the escan */
	uint32_t pm;		 /* the firmware's power save mode */
	bool scenario_refuse_pm;
	uint8_t rx_sequence; /* the peer's own sequence on what it sends */
	/* ---- What macOS asks through the core (managed) ------------------------------------------ */
	bool scan_lists;	    /* a scan may name its channels */
	bool scan_v1;		    /* the firmware takes the first version of the request alone */
	uint16_t escan_channels[DTV_CYW_SCAN_CHANNELS]; /* the last request's */
	uint32_t escan_count, escan_aborts;
	uint32_t escan_refuse;	    /* the status that refuses the next escan */
	bool escan_mute;	    /* the next escan has no answer at all */
	uint32_t escan_status;	    /* what the end of a scan says */
	uint32_t escan_step_us;	    /* between two results, and before the end; 0: all at once */
	uint64_t escan_ends_at;	    /* the firmware scans until then */
	uint8_t escan_mac[6];	    /* the address in use when the last one started */
	uint8_t cur_mac[6];	    /* cur_etheraddr */
	uint32_t address_sets;
	bool address_refuse;
	uint8_t country[12];	    /* the iovar's, as it was set last */
	uint32_t country_sets, country_refuse; /* taken; how many more are refused */
	bool radio_off;
	uint32_t mpc, ups;	    /* the iovar's value, the WLC_UP taken */
	bool radio_refuse;
	void (*on_radio_off)(void); /* what another thread does as the radio goes off */
	uint16_t ap_chanspec;	    /* the access point's channel; 0: 6 at 2.4 GHz */
	uint8_t key_peer[6];	    /* whose key the slot 0 has */
	uint32_t level[5];	    /* rssi, noise, rate, nrate, chanspec */
	uint32_t level_reads[5];
	uint32_t level_refuse;	    /* a bit each: refused */
	bool level_mute;	    /* no answer to any of them */
	uint32_t level_pass;	    /* the pass of the last one */
	/* ---- Names asked for, a card that stops ------------------------------------------------- */
	uint8_t escan_type;	    /* the last request's */
	uint32_t escan_name_count;
	struct dtv_cyw43455_name escan_names[DTV_CYW_SCAN_NAMES];
	uint32_t f2_writes;	    /* the CMD53 that wrote to function 2 */
	uint32_t frames_at_look;    /* so many frames come, each as the core looks at INTx */
	bool powered;		    /* WL_REG_ON was high once: what follows is another power-up */
	uint32_t power_ups;
	uint32_t halt_in;	    /* the firmware halts at the n-th command from now, unanswered */
	bool halted;
	bool dead_for_good;	    /* a card that does not answer stays so, whatever is done */
	/* ---- WPA3 by the firmware ---------------------------------------------------------------- */
	const char *cap;	    /* what "cap" answers; NULL: refused */
	bool fw_sup;		    /* the firmware has a supplicant, whether it says it or not */
	const char *known;	    /* the iovars of WPA3 that it answers for, between spaces */
	uint32_t cap_reads;
	char asked[128];	    /* those that it was asked for */
	uint32_t sup_wpa, auth, wsec, mfp, wpa_auth; /* as they were set last */
	uint8_t sae_password[128];
	uint32_t sae_password_len, sae_password_sets; /* with a password; without one it is not counted */
	uint32_t password_by;	    /* the command that gave it */
	const char *set_refuse;	    /* the iovar whose set is refused */
	bool pmk_refuse;	    /* WLC_SET_WSEC_PMK is */
	uint8_t ap_password[64];
	uint32_t ap_password_len;
	bool ap_mfpr, ap_bip;	    /* its beacon requires protected frames, names BIP-CMAC-128 */
	uint32_t ap_sae_reason;	    /* how it refuses a wrong password */
	uint32_t ap_sae_joins;	    /* the associations by SAE that it took */
	struct fake_step script[F_STEPS_MAX]; /* what the next joins by SAE bring, instead of that */
	uint32_t script_steps, script_joins;
	bool tracing;		    /* each command goes to the trace, in the order it came */
	char trace[4096];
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
	g.gic_masked = false;
	return 0;
}

static void dat1_update(void);
static void card_powered_up(void);

/* The core's mask: as in the shell, a note alone.  The GIC's line is masked by the handler, and
 * the core has the host stop signalling first. */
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
	/* a card that asserts after that read is no fault: the level comes through at once */
	if ((g.intx_read & 7u) != 0u) {
		strict("the interrupt line unmasked while the card still asserts it (INTx=%02x)",
		       g.intx_read);
	}
	fake_irq_masked = false;
	g.gic_masked = false;
	dat1_update();
}

static void fake_irq_disarm(void *ctx)
{
	(void)ctx;
	fake_irq_masked = true;
	g.gic_masked = true;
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

/* The wait of the thread: the card's interrupt or the shell's work, or the timeout.  What the card
 * does meanwhile happens in its time, and ends the wait only if it interrupts. */
static bool fake_wait_irq(void *ctx, uint32_t us)
{
	uint64_t end = g.now + (g.scenario_no_poll && us == DTV_CYW_POLL_US ? 10000000u : us);
	bool woken;

	(void)ctx;
	while (!g.irq_pending && g.now < end) {
		uint64_t target = g.work_at != 0u && g.work_at < end ? g.work_at : end;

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
	woken = g.irq_pending != 0u;
	g.irq_pending = 0;
	g.idle_since = g.now;
	g_accesses = 0;
	return woken;
}

/* ---- The register windows ------------------------------------------------------------------- */

static struct dtv_cyw43455 g_w; /* the core's state, shared with the interrupt */
static struct dtv_cyw43455_ops fake_ops;

static void host_status_or(uint32_t bits);
static void xfer_end(void);
static bool ap_by_sae(void);
static void peer_frame(const uint8_t *frame, uint32_t len);
static void queue_push(const uint8_t *frame, uint32_t len);
static uint32_t data_frame(uint8_t *out, uint32_t n);
static void firmware_start(void);
static uint32_t g_xfer_function, g_xfer_address, g_xfer_size, g_xfer_done, g_xfer_block;
static bool g_xfer_write, g_xfer_increment, g_xfer_active;
static bool g_xfer_mismatch; /* the transfer goes with the card and the host in two modes */
static bool g_xfer_crc;	     /* the scenario's: this one ends in a data CRC error */
/* the words that went through the data port by the FIFO ops (a whole block at a time), and
 * by rd32 and wr32 alone (the tail of one to three bytes); and the calls of each FIFO op */
static uint32_t g_fifo_rd_words, g_fifo_wr_words, g_fifo_rd_calls, g_fifo_wr_calls;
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

/* An error of the bus, as the host raises one (a CRC error, a command that timed out).  Until the
 * command and data lines are reset, they stay inhibited: a command sent meanwhile is refused. */
static void host_error(uint32_t bits)
{
	g.lines_held = true;
	host_status_or(bits);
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
		g.to_host_data = 0u; /* it is said once */
		dat1_update();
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
		dat1_update();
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
		dat1_update(); /* the host interrupt mask is one of them */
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

/* Whether a backplane address is in the chip's RAM, above the 16 KiB the proof of DDR50 walks:
 * where the upload's NVRAM goes, and nowhere the proof writes.  The bound is on both sides, so
 * that a register of the enumeration space (0x18000000 and above) is not taken for the RAM. */
static bool tcm_write_above_proof(uint32_t backplane)
{
	return backplane >= F_TCM_BASE + 8u * DTV_CYW_DDR50_TEST &&
	       backplane < F_TCM_BASE + F_TCM_BYTES;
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
		host_error(1u << 21); /* Data CRC Error */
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

		if (g.card_silent) {
			return false; /* no card is there: the command times out */
		}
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
		if (address == DTV_CYW_CCCR_BUS_SPEED && write) {
			/* The mode of the card changes through an ordinary CMD52, at the clock in
			 * use. A card takes a mode it offers (SD/§4.6.2: the bits of 0x14 name
			 * them) and keeps its own when asked for one it does not: the write is
			 * refused in R5. */
			g.cccr_written_clock_on += (host_rd(DTV_CYW_SDHCI_CLOCK) & 4u) != 0u;
			g.cccr_written_clock_off += (host_rd(DTV_CYW_SDHCI_CLOCK) & 4u) == 0u;
			if (((value >> 1) & 7u) == DTV_CYW_MODE_DDR50 && g.no_ddr50_card) {
				g.ddr_refused_by_card++;
				*ok = false;
				return *p;
			}
		}
		if (address == DTV_CYW_CCCR_BUS_SPEED && write &&
		    ((value >> 1) & 7u) == DTV_CYW_MODE_DDR50 && g.ddr_card_drops_mode) {
			/* The other kind of card that does not do DDR50: one that takes the write
			 * and answers it well, then keeps the mode it was in.  Nothing is refused,
			 * and only a read of the register tells: the host's read-back of CCCR 0x13.
			 */
			g.ddr_dropped_by_card++;
			return *p;
		}
		if (address == DTV_CYW_CCCR_UHS) {
			/* What the card offers of UHS-I (SD/§4.6.2): DDR50, bit 2, unless the
			 * scenario takes it away.  A register of the card's make: the host reads it
			 * and writes nothing there. */
			if (write) {
				strict("CCCR 0x14 written: the card's UHS-I support is read-only");
				*ok = false;
				return 0u;
			}
			return g.no_ddr50_card ? 0u : (uint8_t)DTV_CYW_CCCR_UHS_DDR50;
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
			dat1_update();
		} else if (address == DTV_CYW_CCCR_INT_PENDING) {
			if (g.frames_at_look != 0u) {
				uint8_t f[DTV_CYW_BUF_RX];

				g.frames_at_look--;
				queue_push(f, data_frame(f, 0));
			}
			g.intx_read = *p;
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
/* Whether the card takes a CMD53 of size bytes in the mode the link is in: DDR50 takes no odd
 * size (M/docs/WIFI_PERF.md; docs/research/2026-12-28-pectin-and-malum.md).  The rule of the
 * card, apart from the count of it, so that a scenario can ask what the card would say. */
static bool odd_in_ddr50(uint32_t size)
{
	return g.host_mode == DTV_CYW_MODE_DDR50 && (size & 3u) != 0u;
}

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
		g.f2_writes += write ? 1u : 0u;
	} else if (function == 1u) {
		if (!g.f1_enabled) {
			strict("a CMD53 to F1 before the function is enabled");
			return false;
		}
	} else {
		strict("a CMD53 to function %u", function);
		return false;
	}
	/* The speed of the link, as a board has it.  The card sends its data at the timing its
	 * CCCR says and the host samples it at the timing HOSTCTL2 says: when the two modes
	 * differ, the CRC of the data does not check once the block has moved (xfer_end), and the
	 * host holds the lines.  DDR50 takes no odd size: the card refuses the command in its
	 * R5, as it refuses a block size that is not the function's. */
	{
		uint8_t card =
		    (uint8_t)((g.f0[DTV_CYW_CCCR_BUS_SPEED] & DTV_CYW_CCCR_BUS_SPEED_SELECT) >> 1);
		uint16_t hostctl2 = rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL2, 2u);

		g.card_mode = card;
		g.host_mode = (uint8_t)(hostctl2 & DTV_CYW_HOSTCTL2_TIMING);
		g.host_1v8 = (uint8_t)((hostctl2 & DTV_CYW_HOSTCTL2_1V8) != 0u);
		if (odd_in_ddr50(size)) {
			/* The one place the card refuses what the core sends: every scenario but
			 * one must keep g.odd_ddr at 0, and that one (scenario_ddr50_odd_tail)
			 * asks for odd sizes on purpose, with the fake told so. */
			g.odd_ddr++;
			if (!g.odd_asked) {
				strict("a CMD53 of %u bytes in DDR50: an odd size, which it does "
				       "not take",
				       size);
			}
			return false;
		}
		g_xfer_mismatch = card != g.host_mode;
		if (card != g.host_mode) {
			g.mode_mismatch++;
		} else if (g.host_mode == DTV_CYW_MODE_DDR50) {
			g.ddr_writes += write ? 1u : 0u;
			g.ddr_reads += write ? 0u : 1u;
		}
	}
	if (function == 1u && write && tcm_write_above_proof(f1_to_backplane(address)) &&
	    g.ddr_upload_power_up != g.power_ups) {
		/* The upload begins with its NVRAM, at the end of the TCM: above the 16 KiB that
		 * the proof of DDR50 walks (M/ try_ddr50: eight blocks of the test, at the base of
		 * the chip's RAM).  So its first write is told from the proof's, which goes to the
		 * same addresses as the firmware's first chunks.  All the CMD53 in DDR50 that came
		 * before it are the proof's.  The scenario's fault is here too: the upload's first
		 * transfer in DDR50 ends in a CRC error, once -- a link that carried 64 KiB and
		 * fails on the first of 1.3 MB. */
		g.ddr_upload_power_up = g.power_ups;
		/* The count above already holds this transfer when it is in DDR50: those
		 * before it are what is asked for. */
		g.ddr_before_upload =
		    g.ddr_writes + g.ddr_reads - (g.host_mode == DTV_CYW_MODE_DDR50 ? 1u : 0u);
		if (g.ddr_upload_fails && g.host_mode == DTV_CYW_MODE_DDR50) {
			g.ddr_upload_fails = false;
			g.ddr_upload_crcs++;
			g_xfer_crc = true;
		}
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

/*
 * What a word is once it has crossed the wire from the card to the host.  Two faults are
 * modelled, each known from the backplane address the transfer reaches, so that only the
 * test's patterns are touched and never a core register:
 *   - the card and the host in two modes (and word_written, the other way): every word is
 *     not what it was, and the transfer ends in a CRC error (xfer_end);
 *   - the board's own fault, at the 1.8 V bit 0 alone (ddr_corrupt_0) or at 0 and at 1
 *     (ddr_corrupt_1): in DDR50 a word read from the chip's RAM comes back with some bits
 *     changed, while the bus says all is well -- no CRC error.  Only on the way back: the
 *     chip keeps what was written to it, as a real chip does.  One word in 16 (the first of
 *     each 64 bytes), a few bits, at a place that moves with the address.
 */
static uint32_t word_read_back(uint32_t word, uint32_t backplane)
{
	if (g_xfer_mismatch) {
		return word ^ 0x00010000u;
	}
	if (backplane >= F_TCM_BASE && backplane < F_TCM_BASE + F_TCM_BYTES &&
	    (g_xfer_done & 63u) == 0u && g.host_mode == DTV_CYW_MODE_DDR50 &&
	    (g.ddr_corrupt_1 || (g.ddr_corrupt_0 && g.host_1v8 == 0u))) {
		return word ^ (0x00000003u << (backplane & 30u));
	}
	return word;
}

/* What a word the host wrote becomes on its way to the card: only when the card and the host
 * are in two modes, which then do not take what the host sends. */
static uint32_t word_written(uint32_t word)
{
	return g_xfer_mismatch ? word ^ 0x00010000u : word;
}

/* The data port, one word at a time.  A read answers the next word (F2: from the queue); a
 * write takes it.  The last word of each block sets the next Buffer Ready; the last of all
 * sets Transfer Complete and ends the frame. */
/* Every word the host reads from the buffer data port, and every word it writes there, in
 * order: a running hash of each stream, so that two runs of one scenario -- one a word at a
 * time, one by the FIFO ops -- can be told apart or proved the same.  FNV-1a. */
static uint32_t stream_hash(uint32_t hash, uint32_t word)
{
	for (uint32_t i = 0; i < 4u; i++) {
		hash = (hash ^ ((word >> (8u * i)) & 0xffu)) * 0x01000193u;
	}
	return hash;
}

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
		word = word_read_back(word, f1_to_backplane(g_xfer_address) + g_xfer_done);
	}
	g_xfer_done += 4u;
	g.stream_rd = stream_hash(g.stream_rd, word);
	g.stream_rd_words++;
	if ((g_xfer_done % block_size) == 0u && g_xfer_done < g_xfer_size) {
		host_status_or(g_xfer_write ? DTV_CYW_SDHCI_INT_BUF_WRITE_READY
					    : DTV_CYW_SDHCI_INT_BUF_READ_READY);
	} else if (g_xfer_done >= g_xfer_size) {
		xfer_end();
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
	g.stream_wr = stream_hash(g.stream_wr, word);
	g.stream_wr_words++;
	if (g_xfer_function == 1u) {
		word = word_written(word);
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
				uint32_t left = g_xfer_size - i;

				if (left >= 4u) {
					fake_bp_write32(a + i, rd_le(g_xfer + i, 4u));
					continue;
				}
				/* A CMD53 of a count that is not a whole word changes the bytes it
				 * names and no more: the rest of the last word is padding, and the
				 * chip keeps there what it had. */
				/* What the host put past the count is kept for the scenarios: the
				 * core has always sent zeros there. */
				if ((g_xfer_size & 3u) != 0u && i + 4u >= g_xfer_size) {
					uint32_t last = rd_le(g_xfer + i, 4u);

					g.padding_sent |=
					    last & ~(0xffffffffu >> (8u * (4u - left)));
				}
				for (uint32_t b = 0; b < left; b++) {
					uint32_t word = fake_bp_read32(a + i);

					word = (word & ~(0xffu << (8u * b))) |
					       ((uint32_t)g_xfer[i + b] << (8u * b));
					fake_bp_write32(a + i, word);
				}
			}
		} else {
			peer_frame(g_tx, g_tx_len);
			g_tx_len = 0u;
		}
		xfer_end();
	}
}

/* Arms the scenario's error of the bus: the n-th CMD53 from now ends in a data CRC error,
 * once its bytes have moved.  A start uploads with more CMD53 than one, and traffic is made
 * of them: n is counted from here. */
static void crc_arm(uint32_t n)
{
	g.crc_at = n;
	g.cmd53_seen = 0u;
}

/* Whether the CMD53 that ends now is one the scenario spoils: the upload's first transfer in
 * DDR50 (ddr_upload_fails), the n-th from when crc_at was armed, or a read from F2 whose data
 * has a CRC error, as a frame's has when the link is poor. */
static bool crc_due(void)
{
	if (g_xfer_crc) {
		g_xfer_crc = false;
		wire_record(WIRE_CRC, 2u);
		return true;
	}
	if (g.crc_at != 0u && ++g.cmd53_seen >= g.crc_at) {
		g.crc_at = 0u;
		g.crcs_late++;
		wire_record(WIRE_CRC, 1u);
		return true;
	}
	if (!g.scenario_crc || g_xfer_function != 2u || g_xfer_write) {
		return false;
	}
	g.scenario_crc = false;
	wire_record(WIRE_CRC, 0u);
	return true;
}

/* The last word of a CMD53: the transfer ends, or the scenario's read fails.  A transfer sent
 * with the card and the host in two modes ends in a CRC error too: the data moved, at the
 * wrong timing, and what it carried is not what it was (word_read_back, word_written). */
static void xfer_end(void)
{
	g_xfer_active = false;
	if (g_xfer_mismatch) {
		g_xfer_mismatch = false;
		host_error(1u << 21); /* Data CRC Error */
		return;
	}
	if (crc_due()) {
		host_error(1u << 21); /* Data CRC Error */
		return;
	}
	host_status_or(DTV_CYW_SDHCI_INT_TRANSFER_DONE);
}

/* ---- The register entry points -------------------------------------------------------------- */

static _Thread_local unsigned fake_held; /* how many times this thread holds the lock */
/* the lock of the GPIO and pin-controller words the Bluetooth driver shares (DtvRadioPins.h):
 * how many times this thread holds it, and the writes of those words made under it */
static _Thread_local unsigned fake_shared_held;
static unsigned fake_shared_writes;

/* What the host offers of DDR50 (CAPS1 bit 2): the scenario's switch, read live. */
static uint32_t host_caps1(void)
{
	return g.no_ddr50_host ? 0u : (uint32_t)DTV_CYW_CCCR_UHS_DDR50;
}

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
	if (win == (volatile void *)g.host && off == DTV_CYW_SDHCI_CAPS1) {
		return host_caps1();
	}
	if (win == (volatile void *)g.host && off == DTV_CYW_SDHCI_INTSTAT) {
		uint32_t v = rd_le(p, size);

		return g.dat1_latched ? (v | DTV_CYW_SDHCI_INT_CARD_INT)
				      : (v & ~DTV_CYW_SDHCI_INT_CARD_INT);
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

/*
 * The way of the card's interrupt, a level from end to end.  The SDIO core's status, through the
 * host's mask, is function 1's bit of INTx: the acknowledge clears it, whatever still waits in the
 * FIFO.  The CCCR's enables let it out on DAT1.  The SDHCI host samples DAT1 while its status
 * enable is on and keeps the bit until that enable is dropped; its signal enable lets the bit out
 * to the GIC, where the kernel masks the line, then runs the handler.
 */
static void dat1_update(void)
{
	const uint8_t enables = DTV_CYW_CCCR_IEN_FUNC0 | DTV_CYW_CCCR_IEN_FUNC1;
	bool pending = g.firmware_up && ((g.int_status & g.int_mask) != 0u || g.scenario_irq_storm);

	g.f0[DTV_CYW_CCCR_INT_PENDING] = pending ? DTV_CYW_CCCR_INT_FUNC1 : 0u;
	if ((host_rd(DTV_CYW_SDHCI_INTSTATEN) & DTV_CYW_SDHCI_INT_CARD_INT) == 0u) {
		g.dat1_latched = false;
	} else if (pending && (g.f0[DTV_CYW_CCCR_INT_ENABLE] & enables) == enables) {
		g.dat1_latched = true;
	}
	if (g.dat1_latched && !g.gic_masked &&
	    (host_rd(DTV_CYW_SDHCI_INTSIGEN) & DTV_CYW_SDHCI_INT_CARD_INT) != 0u) {
		if (!g_w.dat1_armed) {
			strict("an interrupt between the core's take and its re-arm");
		}
		g.gic_masked = true;
		g.irq_pending = 1u;
		g.irqs_delivered++;
		dtv_cyw43455_interrupt(&g_w);
	}
}

/* The clock register: the reset bits read 0 as soon as they are written (the reset is done),
 * the stable bit follows the enable.  A reset frees the lines an error held, and one of the
 * command and data lines is counted; a stuck one (the scenario) keeps its bit set all the same. */
static void clock_written(uint32_t val)
{
	uint32_t v = val & ~0xff000000u;

	if ((val & 0x01000000u) != 0u) {
		g.full_resets++;
		g.lines_held = false;
	}
	if ((val & 0x06000000u) != 0u) {
		g.line_resets++;
		g.lines_held = false;
		wire_record(WIRE_LINE_RESET, 0u);
		g.resets_unclean += (host_rd(DTV_CYW_SDHCI_INTSTAT) & DTV_CYW_SDHCI_INT_ERRORS) != 0u;
		if (g.reset_stuck) {
			v |= val & 0x06000000u;
		}
	}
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
		if (off == DTV_CYW_SDHCI_HOSTCTL2) {
			/* The timing of the host changes with the card clock off (SD/§2.2.22; M/
			 * wifi_sdio_bcm2712.cpp as the research note of 2026-12-28 read it): the
			 * order the brief of the DDR50 gives, CCCR 0x13, the clock off, HOSTCTL2,
			 * the clock again.  Counted here, and judged in scenario_ddr50().  The
			 * enumeration is as it was: it writes high speed with the clock of the
			 * identification running. */
			g.hostctl2_writes++;
			g.hostctl2_clock_off += (host_rd(DTV_CYW_SDHCI_CLOCK) & 4u) == 0u;
			wr_le(p, size, val);
			return;
		}
		if (off == DTV_CYW_SDHCI_XFER) {
			index = val >> 24;
			arg = rd_le(g.host + DTV_CYW_SDHCI_ARGUMENT, 4u);
			wr_le(p, 4u, val);
			if (g.lines_held) {
				/* what a real host does: the lines are inhibited until they are reset */
				strict("CMD%u sent while the lines are still held by the error before it",
				       index);
			}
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
				host_error(1u << 16); /* Command Timeout Error */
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
		if (off == DTV_CYW_SDHCI_INTSIGEN && (val & ~DTV_CYW_SDHCI_INT_CARD_INT) != 0u) {
			strict("a signal enable %08x: the commands are polled", val);
		}
		wr_le(p, size, val);
		if (off == DTV_CYW_SDHCI_INTSTATEN && g.push_at_arm &&
		    (val & DTV_CYW_SDHCI_INT_CARD_INT) != 0u) {
			uint8_t f[DTV_CYW_BUF_RX];

			g.push_at_arm = false;
			queue_push(f, data_frame(f, 0));
		}
		if (off == DTV_CYW_SDHCI_INTSTATEN || off == DTV_CYW_SDHCI_INTSIGEN) {
			dat1_update();
		}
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
			card_powered_up();
		} else if ((val & WL_ON_BIT) == 0u && g.wl_on) {
			g.wl_on = false;
			g.card_present = false;
			g.selected = false;
			g.f1_enabled = g.f2_enabled = false;
			g.firmware_up = false;
			g.fw_ready_sent = false;
			g.queue_head = g.queue_tail = 0u;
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

/*
 * The ops of the buffer data port, as the shell's are: a plain access to the one register, in
 * order, for each word.  They go through the same fake_rdN and fake_wrN as a word at a time,
 * so every check of the port holds for them too -- a word read past the end of a transfer, a
 * register access under the lock.  What they add is the count: a scenario checks that the
 * whole words of a block went this way and the tail of one to three bytes the other.
 */
static void fake_rd_fifo(void *ctx, volatile void *win, uint32_t off, uint32_t *words,
			 uint32_t count)
{
	if (off != DTV_CYW_SDHCI_DATA) {
		strict("rd_fifo at %x: the buffer data port alone is read by words", off);
	}
	g_fifo_rd_calls++;
	g_fifo_rd_words += count;
	for (uint32_t i = 0; i < count; i++) {
		words[i] = fake_rdN(ctx, win, off, 4u);
	}
}

static void fake_wr_fifo(void *ctx, volatile void *win, uint32_t off, const uint32_t *words,
			 uint32_t count)
{
	if (off != DTV_CYW_SDHCI_DATA) {
		strict("wr_fifo at %x: the buffer data port alone is written by words", off);
	}
	g_fifo_wr_calls++;
	g_fifo_wr_words += count;
	for (uint32_t i = 0; i < count; i++) {
		fake_wrN(ctx, win, off, words[i], 4u);
	}
}

/* ---- The SDPCM peer ------------------------------------------------------------------------- */

static const uint8_t k_mac[6] = { 0xd8, 0x3a, 0xdd, 0x11, 0x22, 0x34 }; /* the card's own */

/* The firmware halts, and says so once, in its mailbox. */
static void firmware_halts(void)
{
	g.halted = true;
	g.to_host_data = DTV_CYW_SDREG_MAILBOX_FWHALT;
	g.int_status |= DTV_CYW_SDREG_INT_MAILBOX_IND;
	dat1_update();
}

/* The card appears once WL_REG_ON has been high for its 150 ms: checked on every delay. */
static void card_appear(void)
{
	if (g.wl_on && !g.card_present && g.now - g.wl_on_at >= DTV_CYW_WL_ON_DELAY_US) {
		g.card_present = true;
	}
}

/*
 * The chip's power comes: it is as fake_reset() left it, whatever it was told before.  Its memory
 * holds nothing, the firmware has its defaults, and what the core set there it must set again.
 */
static void card_powered_up(void)
{
	g.power_ups++;
	if (!g.powered) {
		g.powered = true;
		return; /* the first time: fake_reset() did it, and the scenario chose the rest */
	}
	g.scenario_dead = g.dead_for_good;
	g.halted = false;
	memset(g.tcm, 0xa5, F_TCM_BYTES);
	g.vector_written = 0u;
	memset(g.f1, 0, sizeof(g.f1));
	g.bp_window = DTV_CYW_BP_ENUM_BASE;
	g.cr4.reset = 0u;
	g.cr4.ioctl = DTV_CYW_BP_IOCTL_CLK;
	g.cr4_halted = false;
	g.sdio.reset = g.sdio.ioctl = 0u;
	g.int_status = g.int_mask = g.to_host_data = g.to_sb_data = 0u;
	g.f0[DTV_CYW_CCCR_IO_ENABLE] = g.f0[DTV_CYW_CCCR_IO_READY] = 0u;
	g.f0[DTV_CYW_CCCR_INT_ENABLE] = g.f0[DTV_CYW_CCCR_INT_PENDING] = 0u;
	g.intx_read = 0u; /* what was read before the card went off says nothing of it now */
	g.f0[DTV_CYW_CCCR_BUS_INTERFACE] = 0u;
	g.f0[DTV_CYW_CCCR_BUS_SPEED] = 0x01u;
	g.f2_watermark_set = g.mesbusy_set = g.devctl_set = false;
	g.clm_chunks = g.clm_bytes_seen = 0u;
	g.f2_len = g_tx_len = 0u;
	g.rx_sequence = 0u;
	g.control_pending = false;
	memset(g.timed, 0, sizeof(g.timed));
	memset(g.event_msgs, 0, sizeof(g.event_msgs));
	memset(g.country, 0, sizeof(g.country));
	memcpy(g.cur_mac, k_mac, 6);
	g.retry_srl = 7u;
	g.retry_lrl = 6u;
	g.pm = 2u;
	g.mpc = 1u;
	g.radio_off = false;
	g.escan_ends_at = 0u;
	g.ap_joined = g.ap_join_failed = g.ap_associated = g.ap_handshake_done = false;
	memset(g.key_set, 0, sizeof(g.key_set));
	g.sup_wpa = g.auth = g.wsec = g.mfp = g.wpa_auth = 0u;
	memset(g.sae_password, 0, sizeof(g.sae_password));
	g.sae_password_len = 0u;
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

static void timed_push_as(uint64_t at_us, const uint8_t *frame, uint32_t len, bool escan)
{
	if (at_us <= g.now) {
		queue_push(frame, len);
		return;
	}
	for (uint32_t i = 0; i < F_TIMED_MAX; i++) {
		if (!g.timed[i].active) {
			g.timed[i].active = true;
			g.timed[i].escan = escan;
			g.timed[i].at_us = at_us;
			memcpy(g.timed[i].frame, frame, len);
			g.timed[i].len = len;
			return;
		}
	}
	strict("the fake's timed event queue overflows");
}

static void timed_push(uint64_t at_us, const uint8_t *frame, uint32_t len)
{
	timed_push_as(at_us, frame, len, false);
}

/* The shell's side of the data path: what the interface gave it, what it got. */
static struct fake_shell {
	uint32_t queued, got;
	bool held; /* a frame waits for a credit */
	uint64_t sent_at, got_at;
} g_shell;

static void timed_events_deliver(void)
{
	if (g.work_at != 0u && g.work_at <= g.now) {
		g.work_at = 0u;
		g_shell.queued++;
		g.irq_pending = 1u; /* interfaceWake */
	}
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

/* A BCDC response on the control channel: the frame is built here, and goes out now or later. */
static uint32_t response_frame(uint8_t *frame, uint32_t command, uint16_t id, const uint8_t *data,
			       uint32_t len)
{
	uint8_t payload[DTV_CYW_BCDC_HEADER + DTV_CYW_CONTROL_PAYLOAD_MAX];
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
	return size;
}

static void send_response(uint32_t command, uint16_t id, const uint8_t *data, uint32_t len)
{
	uint8_t frame[DTV_CYW_SDPCM_HEADER + DTV_CYW_BCDC_HEADER + DTV_CYW_CONTROL_PAYLOAD_MAX];

	queue_push(frame, response_frame(frame, command, id, data, len));
}

/* The iovars the bring-up asks for; the values of the fake. */
static const char k_version[] = "7.45.265 (fake) wl0: Feb 27 2027 00:00:00\n";

/*
 * The association request as the firmware sent it (Pectin, commit dbb7979): "assoc_info" gives
 * the lengths of the request's elements and of the response's, "assoc_req_ies" the request's.
 * The scenario chooses what the firmware answers: of all that comes, the core keeps its own
 * element unless the request's is its own to the capabilities.
 */
static void assoc_answer(uint32_t command, uint16_t id, const char *name, uint32_t room)
{
	uint8_t data[DTV_CYW_CONTROL_PAYLOAD_MAX];
	uint8_t frame[DTV_CYW_SDPCM_HEADER + DTV_CYW_BCDC_HEADER + DTV_CYW_CONTROL_PAYLOAD_MAX];
	bool info = strcmp(name, "assoc_info") == 0;
	uint32_t len = 0;

	if (ap_by_sae()) {
		strict("the request's element asked for in an association by SAE");
	}
	if (!g.ap_joined || g.assoc_req_len == 0u) {
		strict("the request's element asked for outside an association");
	}
	if (info) {
		g.assoc_info_reads++;
		if (room < 8u) {
			strict("assoc_info asked for in %u bytes", room);
		}
	} else if (room < g.assoc_req_len) {
		strict("assoc_req_ies asked for in %u bytes, the request has %u", room,
		       g.assoc_req_len);
	}
	if (g.assoc_answer == ASSOC_SILENT) {
		g.control_pending = false;
		return;
	}
	if (g.assoc_answer == ASSOC_REFUSES) {
		g.status_refuse = 0xfffffff3u;
		send_response(command, id, NULL, 0u);
		return;
	}
	if (info) {
		store_le32(data, g.assoc_req_len);
		store_le32(data + 4u, 96u); /* the response's: nothing may depend on it */
		len = 8u;
	} else {
		len = g.assoc_req_len - (g.assoc_answer == ASSOC_SHORT ? 1u : 0u);
		memcpy(data, g.assoc_req, len);
	}
	if (g.assoc_late_us == 0u) {
		send_response(command, id, data, len);
	} else {
		timed_push(g.now + g.assoc_late_us, frame, response_frame(frame, command, id, data, len));
	}
}
/* What "cap" says: a firmware without SAE, and 7.45.234, whose words are those of its image. */
static const char k_cap_plain[] = "ap sta wme 802.11d 802.11h rm cqa cac dualband ampdu ampdu_tx ampdu_rx "
				  "amsdurx p2p proptxstatus mchan stbc-tx stbc-rx-1ss wnm bsstrans mfp ";
static const char k_cap_sae[] = "ap sta wme 802.11d 802.11h rm cqa cac dualband ampdu ampdu_tx ampdu_rx "
				"amsdurx p2p proptxstatus mchan stbc-tx stbc-rx-1ss wnm bsstrans mfp sae "
				"idauth ";

/* data: what came behind the name (bytes of it), then the answer. */
static bool iovar_get(const char *name, uint8_t *data, uint32_t bytes, uint32_t *len)
{
	*len = 0;
	if (strcmp(name, "ver") == 0) {
		*len = (uint32_t)strlen(k_version);
		memcpy(data, k_version, *len);
		return true;
	}
	if (strcmp(name, "cur_etheraddr") == 0) {
		memcpy(data, g.cur_mac, 6);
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
		if (g.country[0] != 0u) {
			memcpy(data, g.country, 12);
		}
		*len = 12;
		return true;
	}
	if (strcmp(name, "chanspecs") == 0) {
		/* a count, then as many words: 6, 44, and the 80 MHz one that 44 is in */
		static const uint32_t list[4] = {3u, 0x1006u, 0xd02cu, 0xe22au};

		*len = bytes < sizeof(list) ? bytes : (uint32_t)sizeof(list);
		memcpy(data, list, *len);
		return true;
	}
	if (strcmp(name, "per_chan_info") == 0) {
		uint32_t spec = load_le32(data);

		if (bytes != 4u || (spec != 0x1006u && spec != 0xd02cu)) {
			strict("per_chan_info of the chanspec %08x, in %u bytes", spec, bytes);
		}
		store_le32(data, spec == 0x1006u ? 0x03u : 0x0bu); /* 44: a radar channel, here */
		*len = 4;
		return true;
	}
	if (strcmp(name, "clmload_status") == 0) {
		store_le32(data, 0u);
		*len = 4;
		return true;
	}
	return false;
}

/* The scan the fake answers: three networks, one glommed with the second, an event each.  The
 * scenarios may change them, and add others (bss_put). */
static uint8_t scan_bss[F_BSS_MAX][240];
static uint32_t scan_bss_len[F_BSS_MAX];
static uint32_t scan_bss_count;
/* The name that a network hides (len 0: it hides none): its record has zeros or nothing there, and
 * the name only when the scan asks for it by it. */
static struct dtv_cyw43455_name scan_hides[F_BSS_MAX];

/* an RSN IE: id 48, 20 bytes (version, group cipher, one pairwise, one AKM, caps) */
static const uint8_t rsnie[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};

/* the same with SAE beside the PSK, protected frames possible */
static const uint8_t rsnie_both[] = {48, 24, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 8, 0x80, 0};

static void bss_put(uint32_t n, const uint8_t bssid[6], const uint8_t *ssid, uint8_t ssid_len,
		    uint16_t chanspec, uint8_t channel, int16_t rssi, const uint8_t *ies,
		    uint32_t ie_len)
{
	uint8_t *b = scan_bss[n];

	memset(b, 0, sizeof(scan_bss[n]));
	store_le32(b, 109);
	store_le32(b + 4, DTV_CYW_BSS_INFO_MIN + ie_len);
	memcpy(b + 8, bssid, 6);
	store_le16(b + 14, 100);
	store_le16(b + 16, 0x0011u);
	b[18] = ssid_len;
	memcpy(b + 19, ssid, ssid_len);
	store_le16(b + 72, chanspec);
	store_le16(b + 78, (uint16_t)rssi);
	b[80] = (uint8_t)-92;
	b[88] = channel;
	store_le16(b + 116, DTV_CYW_BSS_INFO_MIN);
	store_le32(b + 120, ie_len);
	store_le16(b + 124, 40u);
	memcpy(b + DTV_CYW_BSS_INFO_MIN, ies, ie_len);
	scan_bss_len[n] = DTV_CYW_BSS_INFO_MIN + ie_len;
	if (n >= scan_bss_count) scan_bss_count = n + 1u;
}

static void scan_bss_build(void)
{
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
	scan_bss_count = 3u;
	memset(scan_hides, 0, sizeof(scan_hides));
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
	/* The peer starts with credit 4: the host may send sequences 0..3 before an answer. */
	g.credit = DTV_CYW_SDPCM_CREDIT_START;
	g.tx_sequence_expected = 0;
	dat1_update();
}


/* Whether the firmware is still scanning. */
static bool escan_runs(void)
{
	return g.now < g.escan_ends_at;
}

/* Whether the last request's channels, if it named some, have that network's. */
static bool escan_visits(uint32_t n)
{
	for (uint32_t i = 0; i < g.escan_count; i++) {
		if ((g.escan_channels[i] & 0xffu) == scan_bss[n][88]) return true;
	}
	return g.escan_count == 0u;
}

/* Whether the last request asks for the network that hides that name. */
static bool escan_asks(const struct dtv_cyw43455_name *hidden)
{
	for (uint32_t i = 0; i < g.escan_name_count && hidden->len != 0u; i++) {
		if (g.escan_names[i].len == hidden->len &&
		    memcmp(g.escan_names[i].bytes, hidden->bytes, hidden->len) == 0) {
			return true;
		}
	}
	return false;
}

/* The scan is stopped on purpose: what was to come does not, but for one result that was on its way
 * and the end that says so, both with the token of the scan that was. */
static void escan_stop(void)
{
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + DTV_CYW_EVENT_HEADER + 256];

	g.escan_aborts++;
	for (uint32_t i = 0; i < F_TIMED_MAX; i++) {
		if (g.timed[i].active && g.timed[i].escan) g.timed[i].active = false;
	}
	if (escan_runs()) {
		queue_push(frame, event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, 0));
		queue_push(frame, event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_ABORTED, 0));
	}
	g.escan_ends_at = 0u;
}

/* The escan: the firmware sends its results, the last event ends the scan. */
static void escan_run(void)
{
	uint8_t frame[DTV_CYW_SDPCM_HEADER + 4u + DTV_CYW_EVENT_HEADER + 256];
	uint64_t at = g.now;
	uint32_t len;

	g.escans_started++;
	memcpy(g.escan_mac, g.cur_mac, 6);
	if (g.scenario_scan_timeout) {
		g.escan_ends_at = UINT64_MAX;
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
	for (uint32_t n = 0; n < scan_bss_count; n++) {
		if (!escan_visits(n)) continue;
		at += g.escan_step_us;
		if (escan_asks(&scan_hides[n])) {
			/* the answer to the question first, then a beacon, which does not say it */
			uint8_t *b = scan_bss[n], beacon[1u + DTV_CYW_SSID_MAX];

			memcpy(beacon, b + 18, sizeof(beacon));
			b[18] = scan_hides[n].len;
			memcpy(b + 19, scan_hides[n].bytes, scan_hides[n].len);
			len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, n);
			timed_push_as(at, frame, len, true);
			memcpy(b + 18, beacon, sizeof(beacon));
			g.escan_events++;
		}
		len = event_frame(frame, g.scan_sync_id, DTV_CYW_EVENT_STATUS_PARTIAL, n);
		timed_push_as(at, frame, len, true);
		g.escan_events++;
	}
	at += g.escan_step_us;
	len = event_frame(frame, g.scan_sync_id, g.escan_status, 0);
	timed_push_as(at, frame, len, true);
	g.escan_ends_at = at;
	g.escan_events++;
}

/* The channels and the names of an escan request (P/cyw43455_scan.hpp targeted_escan): how many
 * channels in the low half of the fixed part's last word, how many names in the high one, then the
 * channels, padded to a word, then the names, a length and 32 bytes each. */
static void escan_take_list(const uint8_t *value, uint32_t value_len, uint32_t version)
{
	uint32_t fixed = version == 2u ? 80u : 72u, word, count, names, end, at;

	g.escan_count = 0u;
	g.escan_name_count = 0u;
	if (value_len < fixed) {
		strict("an escan of version %u in %u bytes", version, value_len);
		return;
	}
	word = load_le32(value + fixed - 4u);
	count = word & 0xffffu;
	names = word >> 16;
	end = fixed + 2u * count;
	at = (end + 3u) & ~3u;
	if (names > DTV_CYW_SCAN_NAMES || count > DTV_CYW_SCAN_CHANNELS ||
	    (word != 0u && !g.scan_lists)) {
		strict("the escan names channels or SSIDs (%08x)", word);
		return;
	}
	if (value_len != at + 36u * names) {
		strict("an escan of %u channels and %u names in %u bytes", count, names, value_len);
		return;
	}
	for (uint32_t i = 0; i < names; i++, at += 36u) {
		uint32_t len = load_le32(value + at);

		if (len > 32u) {
			strict("the escan names a network of %u bytes", len);
			return;
		}
		for (uint32_t k = len; k < 32u; k++) {
			if (value[at + 4u + k] != 0u) {
				strict("bytes behind a name of the escan");
				break;
			}
		}
		g.escan_names[i].len = (uint8_t)len;
		memcpy(g.escan_names[i].bytes, value + at + 4u, 32);
	}
	g.escan_name_count = names;
	if (version == 2u && (load_le16(value + 8) != 2u || load_le16(value + 10) != value_len - 8u)) {
		strict("the parameters of an escan say version %u and %u bytes, of %u",
		       load_le16(value + 8), load_le16(value + 10), value_len - 8u);
	}
	if ((count & 1u) != 0u && load_le16(value + end) != 0u) {
		strict("the padding of the channel list is not zero");
	}
	for (uint32_t i = 0; i < count; i++) {
		uint16_t spec = load_le16(value + fixed + 2u * i);
		uint32_t channel = spec & 0xffu;

		if (!((spec & 0xff00u) == 0x1000u && channel >= 1u && channel <= 14u) &&
		    !((spec & 0xff00u) == 0xd000u && channel >= 34u && channel <= 196u)) {
			strict("the escan names the chanspec %04x, not a 20 MHz channel", spec);
		}
		g.escan_channels[i] = spec;
	}
	g.escan_count = count;
}

/* One of the link's values, asked for by the core: only when macOS drives the station, in a network,
 * with the radio at home, and one a pass. */
static bool level_take(uint32_t n, uint32_t *word)
{
	if (!g_w.managed || !g.ap_associated || escan_runs()) {
		strict("the link's value %u is asked for (managed=%d associated=%d scan=%d)", n,
		       g_w.managed, g.ap_associated, escan_runs());
	}
	if (g.level_pass == g_w.stats.polls) {
		strict("two of the link's values in one pass");
	}
	g.level_pass = g_w.stats.polls;
	g.level_reads[n]++;
	if (g.scenario_halt) {
		g.scenario_halt = false;
		firmware_halts();
	}
	*word = g.level[n];
	return (g.level_refuse & (1u << n)) == 0u;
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

	if (g.m1_one_credit) {
		frame[9] = (uint8_t)(g.tx_sequence_expected + 1u);
	}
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

/* An association by SAE is the firmware's own affair: nothing of it passes through the host. */
static bool ap_by_sae(void)
{
	return g.wpa_auth == DTV_CYW_WPA_AUTH_SAE;
}

/*
 * What a join finds set, whichever it is.  WPA2 is as it was before the firmware's supplicant was
 * ever used: it is off, it has no password, its event is not asked for.
 */
static void ap_check_settings(void)
{
	uint8_t want[28] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
			    1,	0,  0, 0x0f, 0xac, 2, 0, 0, 0, 0, 0, 0x0f, 0xac, 6};
	uint32_t want_len = 22u;
	bool sae = ap_by_sae();
	bool told = (g.event_msgs[46u / 8u] & (1u << (46u % 8u))) != 0u;

	if (sae) {
		want[19] = 8u;	  /* SAE alone */
		want[20] = 0xc0u; /* protected frames, possible and required */
		if (g.ap_bip) {
			want[1] = 26u;
			want_len = 28u;
		}
	} else if (g.wpa_auth != 0x80u) {
		strict("a join with wpa_auth %x", g.wpa_auth);
	}
	if (g.wsec != 4u || g.auth != (sae ? 3u : 0u) || g.sup_wpa != (sae ? 1u : 0u) ||
	    g.mfp != (!sae ? 0u : g.ap_mfpr ? 2u : 1u) || told != sae) {
		strict("a join by %s with wsec %u, auth %u, sup_wpa %u, mfp %u, its event %d",
		       sae ? "SAE" : "WPA2", g.wsec, g.auth, g.sup_wpa, g.mfp, told);
	}
	if (sae != (g.sae_password_len != 0u)) {
		strict("a join by %s with a password of %u bytes in the firmware", sae ? "SAE" : "WPA2",
		       g.sae_password_len);
	}
	if (g.ap_wpaie_len != want_len || memcmp(g.ap_wpaie, want, want_len) != 0) {
		strict("a join by %s with another RSN element", sae ? "SAE" : "WPA2");
	}
}

/*
 * The events of a join by SAE: the script's, or those of an access point that judges the password.
 * With the right one the firmware authenticates, associates, says that the link is up, then that its
 * supplicant has set the keys; and an M1 comes up to the host all the same, which must stay without
 * an answer.
 */
static void ap_sae_join(void)
{
	static const struct fake_step good[] = {{DTV_CYW_EVENT_AUTH, 0u, 0u, 0u, 20u},
						{DTV_CYW_EVENT_ASSOC, 0u, 0u, 0u, 30u},
						{DTV_CYW_EVENT_LINK, 0u, 0u, 1u, 30u},
						{DTV_CYW_EVENT_SET_SSID, 0u, 0u, 0u, 30u},
						{DTV_CYW_EVENT_PSK_SUP, 6u, 0u, 0u, 300u}};
	const struct fake_step wrong[] = {{DTV_CYW_EVENT_AUTH, 1u, g.ap_sae_reason, 0u, 20u},
					  {DTV_CYW_EVENT_SET_SSID, 1u, 0u, 0u, 30u}};
	bool right = g.sae_password_len == g.ap_password_len &&
		     memcmp(g.sae_password, g.ap_password, g.ap_password_len) == 0;
	const struct fake_step *steps = right ? good : wrong;
	uint32_t count = right ? 5u : 2u, len;
	uint8_t frame[DTV_CYW_BUF_RX];

	if (g.script_joins != 0u) {
		g.script_joins--;
		steps = g.script;
		count = g.script_steps;
	}
	g.ap_associated = false;
	for (uint32_t i = 0; i < count; i++) {
		if (steps[i].type == DTV_CYW_EVENT_SET_SSID) {
			g.ap_associated = steps[i].status == 0u;
			g.ap_join_failed = steps[i].status != 0u;
			g.ap_sae_joins += g.ap_associated ? 1u : 0u;
		}
		len = ap_event_frame(frame, steps[i].type, steps[i].status, steps[i].reason,
				     steps[i].flags);
		timed_push(g.now + (uint64_t)steps[i].delay_ms * 1000u, frame, len);
	}
	if (g.ap_associated) {
		len = ap_eapol_frame(frame, 0x008au, g.ap_anonce, NULL, 0u, false, g_w.mac);
		timed_push(g.now + 100000u, frame, len);
	}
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

/* An association by SAE that ends before it was whole: the events to come do not. */
static void ap_sae_cut(void)
{
	for (uint32_t i = 0; i < F_TIMED_MAX && ap_by_sae(); i++) {
		g.timed[i].active = g.timed[i].active && g.timed[i].escan;
	}
}

/* Sends a DEAUTH event (the AP drops the station). */
static void ap_send_deauth(void)
{
	uint8_t frame[DTV_CYW_BUF_RX];
	uint32_t len = ap_event_frame(frame, DTV_CYW_EVENT_DEAUTH_IND, 0u, 7u, 0u);

	ap_sae_cut();
	queue_push(frame, len);
	g.ap_deauth_sent++;
	g.ap_associated = false;
	g.ap_handshake_done = false;
}

/* Whether M2's key data holds the RSN element of the association request, bit for bit: what a
 * router that checks asks of it, and refuses it for (Pectin, commit dbb7979). */
static bool ap_m2_repeats_request(const uint8_t *eth, uint32_t eth_len)
{
	uint32_t key_data = ((uint32_t)eth[111] << 8) | eth[112];
	uint32_t rsn_len = 0u, request_len = 0u;
	const uint8_t *rsn, *request;

	if (eth_len < 113u + key_data) {
		return false;
	}
	rsn = ie_find(eth + 113, key_data, 48u, &rsn_len);
	request = ie_find(g.assoc_req, g.assoc_req_len, 48u, &request_len);
	return rsn != NULL && request != NULL && rsn_len == request_len &&
	       memcmp(rsn, request, rsn_len) == 0;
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
	if (memcmp(eth + 6, g.cur_mac, 6) != 0) {
		strict("a handshake from another address than the station's");
	}
	if (ap_by_sae()) {
		strict("an EAPOL frame of the host's in an association by SAE");
	}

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
		if (g.ap_strict_rsn && !ap_m2_repeats_request(eth, eth_len)) {
			/* The router that checks is silent, as before a wrong passphrase: the
			 * supplicant's M2 is not answered. */
			g.ap_rsn_refused++;
			return true;
		}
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

/* Writes a command to the trace: an iovar's name, or !n, then what it sets; ?name, ?!n: a get.  Of a
 * key its slot alone, and of the password its length: they are looked at elsewhere. */
static void trace_command(const uint8_t *bcdc, uint32_t len)
{
	uint32_t command = load_le32(bcdc), bytes = load_le32(bcdc + 4);
	bool set = (load_le32(bcdc + 8) & DTV_CYW_BCDC_SET) != 0u;
	const uint8_t *data = bcdc + DTV_CYW_BCDC_HEADER;
	size_t used = strlen(g.trace), room = sizeof(g.trace) - used;
	uint32_t at = 0;

	if (len < DTV_CYW_BCDC_HEADER + bytes || room < 2u * bytes + 80u) {
		strict("a command too long for the trace");
		return;
	}
	if (command == DTV_CYW_WLC_GET_VAR || command == DTV_CYW_WLC_SET_VAR) {
		at = (uint32_t)strnlen((const char *)data, bytes) + 1u;
		used += (size_t)snprintf(g.trace + used, room, "%s%s", set ? "" : "?", (const char *)data);
	} else {
		used += (size_t)snprintf(g.trace + used, room, "%s!%u", set ? "" : "?", command);
	}
	if (set && at < bytes) {
		uint32_t shown = command == DTV_CYW_WLC_SET_WSEC_PMK		   ? 4u
				 : at == 0u					   ? bytes
				 : strcmp((const char *)data, "wsec_key") == 0	   ? 1u
				 : strcmp((const char *)data, "sae_password") == 0 ? 2u
										   : bytes - at;

		used += (size_t)snprintf(g.trace + used, sizeof(g.trace) - used, "=");
		for (uint32_t i = 0; i < shown; i++) {
			used += (size_t)snprintf(g.trace + used, sizeof(g.trace) - used, "%02x",
						 data[at + i]);
		}
	}
	(void)snprintf(g.trace + used, sizeof(g.trace) - used, " ");
}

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

	if (g.halted) {
		strict("the command %u asked of a firmware that halted", command);
		return;
	}
	if (g.control_pending) {
		strict("the command %u while another waits for its answer", command);
	}
	g.control_pending = true;
	if (g.halt_in != 0u && --g.halt_in == 0u) {
		firmware_halts();
		return;
	}
	if (g.tracing) {
		trace_command(bcdc, len);
	}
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
		if (set && g.set_refuse != NULL && strcmp(name, g.set_refuse) == 0) {
			g.status_refuse = 0xfffffffeu;
			send_response(command, id, value, value_len);
			return;
		}
		if (!set && strcmp(name, "cap") == 0) {
			/* the whole room that was asked for, whatever is behind the words */
			g.cap_reads++;
			if (g.cap == NULL || value_len < strlen(g.cap) + 1u) {
				g.status_refuse = 0xffffffe9u;
				send_response(command, id, NULL, 0);
				return;
			}
			memset(value, 0, value_len);
			memcpy(value, g.cap, strlen(g.cap));
			memcpy(value + value_len - 15u, " idsup mfp sae ", 15u);
			send_response(command, id, value, value_len);
			return;
		}
		if (!set && (strcmp(name, "sup_wpa") == 0 || strcmp(name, "mfp") == 0 ||
			     strncmp(name, "sae_", 4u) == 0)) {
			char word[80];
			bool known;

			snprintf(word, sizeof(word), " %s ", name);
			known = g.known != NULL && strstr(g.known, word) != NULL;
			if (g.sae_password_len != 0u) {
				strict("%s asked for when a password is there to be shown", name);
			}
			snprintf(g.asked + strlen(g.asked), sizeof(g.asked) - strlen(g.asked), "%s ", name);
			/* a password does not fit in four bytes: -14, and the name is known all the same */
			g.status_refuse = !known ? 0xffffffe9u
					  : strcmp(name, "sae_password") == 0 ? 0xfffffff2u
									      : 0u;
			store_le32(value, 0u);
			send_response(command, id, value, g.status_refuse == 0u ? 4u : 0u);
			return;
		}
		if (!set && (strcmp(name, "assoc_info") == 0 || strcmp(name, "assoc_req_ies") == 0)) {
			assoc_answer(command, id, name, value_len);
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
		if (strcmp(name, "scan_ver") == 0 && g.scan_v1) {
			g.status_refuse = 0xffffffe9u; /* -23: this firmware does not know the name */
			send_response(command, id, NULL, 0);
			return;
		}
		if (strcmp(name, "escan") == 0) {
			uint32_t version = load_le32(value);
			uint16_t action = load_le16(value + 4);

			if ((action != DTV_CYW_ESCAN_ACTION_START &&
			     action != DTV_CYW_ESCAN_ACTION_ABORT) ||
			    version != (g.scan_v1 ? 1u : 2u)) {
				strict("an escan request of version %u and action %u", version, action);
			}
			escan_take_list(value, value_len, version);
			if (action == DTV_CYW_ESCAN_ACTION_ABORT) {
				if (g.escan_count != 0u || g.escan_name_count != 0u) {
					strict("the end of a scan names channels or networks");
				}
				escan_stop();
				send_response(command, id, NULL, 0);
				return;
			}
			if (g.radio_off || g.mpc != 0u ||
			    (g.event_msgs[69u / 8u] & (1u << (69u % 8u))) == 0u) {
				strict("a scan with the radio off, asleep, or its event masked (%d, %u)",
				       g.radio_off, g.mpc);
			}
			if (g_w.managed && escan_runs()) {
				strict("a scan while the firmware scans");
			}
			if (g.escan_mute) {
				g.escan_mute = false;
				g.control_pending = false;
				return;
			}
			if (g.escan_refuse != 0u) {
				g.status_refuse = g.escan_refuse;
				g.escan_refuse = 0u;
				send_response(command, id, NULL, 0);
				return;
			}
			g.scan_sync_id = load_le16(value + 6);
			{
				/* scan_type passive: at 43 (v1) or 44 (v2) after the parameters' start */
				uint32_t at = (version == 2u ? 12u : 8u) + (version == 2u ? 44u : 43u);
				uint8_t type = at < value_len ? value[at] : 0xffu;

				/* it speaks only to ask for a network by its name */
				if (type != (g.escan_name_count == 0u ? DTV_CYW_ESCAN_PASSIVE : 0u)) {
					strict("an escan with %u names of the scan_type %u",
					       g.escan_name_count, type);
				}
				g.escan_type = type;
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
			if (g.data_behind_answer) {
				uint8_t f[DTV_CYW_BUF_RX];

				g.data_behind_answer = false;
				queue_push(f, data_frame(f, 0));
			}
			escan_run();
			return;
		}
		if (set) {
			if (strcmp(name, "mpc") == 0) {
				g.mpc = load_le32(value);
				send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "country") == 0) {
				/* the abbreviation, the revision (none, or -1), the code */
				uint32_t revision = load_le32(value + 4);

				if (value_len != 12u || memcmp(value, value + 8, 4) != 0 ||
				    value[2] != 0u || value[3] != 0u || value[0] < 'A' ||
				    value[1] < 'A' || (revision != 0u && revision != 0xffffffffu)) {
					strict("a country of %u bytes, revision %08x", value_len, revision);
				}
				if (g_w.managed &&
				    (escan_runs() || g_w.link_state == DTV_CYW_LINK_JOINING ||
				     g_w.link_state == DTV_CYW_LINK_KEYS)) {
					strict("the country changed under a scan or a join");
				}
				if (g.country_refuse != 0u) {
					g.country_refuse--;
					g.status_refuse = 0xfffffffeu;
				} else {
					memcpy(g.country, value, 12);
					g.country_sets++;
				}
				send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "cur_etheraddr") == 0) {
				if (value_len != 6u || (value[0] & 1u) != 0u || g.ap_joined ||
				    escan_runs()) {
					strict("an address of %u bytes set (joined=%d scan=%d)", value_len,
					       g.ap_joined, escan_runs());
				}
				if (g.address_refuse) {
					g.status_refuse = 0xfffffffeu;
				} else {
					memcpy(g.cur_mac, value, 6);
					g.address_sets++;
				}
				send_response(command, id, NULL, 0);
				return;
			}
			/* ---- The station's iovars (stage 2) ------------------------------------ */
			if (strcmp(name, "roam_off") == 0 || strcmp(name, "auth") == 0 ||
			    strcmp(name, "wsec") == 0 || strcmp(name, "mfp") == 0 ||
			    strcmp(name, "wpa_auth") == 0 || strcmp(name, "sup_wpa") == 0) {
				uint32_t word = load_le32(value);

				if (value_len != 4u || (g.ap_joined && !g.ap_join_failed)) {
					strict("%s set in %u bytes, or in a network", name, value_len);
				}
				if (strcmp(name, "auth") == 0) g.auth = word;
				if (strcmp(name, "wsec") == 0) g.wsec = word;
				if (strcmp(name, "mfp") == 0) g.mfp = word;
				if (strcmp(name, "wpa_auth") == 0) g.wpa_auth = word;
				if (strcmp(name, "sup_wpa") == 0) {
					if (!g.fw_sup || word > 1u) {
						strict("sup_wpa set to %u, of a firmware that has%s one",
						       word, g.fw_sup ? "" : " not");
					}
					g.sup_wpa = word;
				}
				send_response(command, id, NULL, 0);
				return;
			}
			if (strcmp(name, "sae_password") == 0) {
				uint32_t bytes_in = load_le16(value);
				bool clean = value_len == 130u && bytes_in <= 128u;

				for (uint32_t i = bytes_in; clean && i < 128u; i++) {
					clean = value[2u + i] == 0u;
				}
				if (!clean || !g.fw_sup || (bytes_in != 0u && g.sup_wpa != 1u)) {
					strict("a sae_password of %u bytes, %u of them the password's",
					       value_len, bytes_in);
				}
				memcpy(g.sae_password, value + 2, sizeof(g.sae_password));
				g.password_by = command;
				g.sae_password_len = bytes_in;
				g.sae_password_sets += bytes_in != 0u ? 1u : 0u;
				/* the worst of firmwares: its answer repeats what it was given */
				send_response(command, id, value, value_len);
				return;
			}
			if (strcmp(name, "allmulti") == 0) {
				g.allmulti = load_le32(value);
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
				if (g.radio_off || g.mpc != 0u || (g_w.managed && escan_runs())) {
					strict("a join with the radio off, asleep, or away in a scan");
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
				if (load_le32(value + 64) != 1u ||
				    load_le16(value + 68) !=
					(g.ap_chanspec != 0u ? g.ap_chanspec : 0x1006u)) {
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
				ap_check_settings();
				/* the request the firmware sends: the name, then our element as it
				 * came or as the scenario rewrote it */
				g.assoc_req_len = 0u;
				g.assoc_req[g.assoc_req_len++] = 0u;
				g.assoc_req[g.assoc_req_len++] = g.ap_ssid_len;
				memcpy(g.assoc_req + g.assoc_req_len, g.ap_ssid, g.ap_ssid_len);
				g.assoc_req_len += g.ap_ssid_len;
				{
					const uint8_t *rsn = g.assoc_rsn_len != 0u ? g.assoc_rsn : g.ap_wpaie;
					uint32_t rsn_len = g.assoc_rsn_len != 0u ? g.assoc_rsn_len
									    : g.ap_wpaie_len;

					memcpy(g.assoc_req + g.assoc_req_len, rsn, rsn_len);
					g.assoc_req_len += rsn_len;
				}
				g.ap_join_cmds++;
				memcpy(g.ap_last_join_req, value, DTV_CYW_JOIN_BYTES);
				wire_record(WIRE_JOIN, (uint8_t)g.ap_join_cmds);
				g.ap_joined = true;
				g.ap_join_failed = false;
				g.ap_have_ptk = false;
				g.ap_anonce[0]++;
				if (ap_by_sae()) {
					send_response(command, id, NULL, 0);
					ap_sae_join();
					return;
				}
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

				if (ap_by_sae()) {
					strict("a wsec_key in an association by SAE");
				}
				if (value_len != 164u || index > 3u || (key_len != 0u && key_len != 16u)) {
					strict("a wsec_key of %u bytes, slot %u, key of %u", value_len, index, key_len);
					index &= 3u;
				}
				if (index == 0u ? memcmp(ea, key_len == 0u ? g.key_peer : g.ap_bssid, 6) != 0 ||
							  load_le32(value + 116) != 0u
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
					if (index == 0u) memcpy(g.key_peer, ea, 6);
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
		if (strcmp(name, "nrate") == 0 || strcmp(name, "chanspec") == 0) {
			uint32_t word;
			bool taken = level_take(name[0] == 'n' ? 3u : 4u, &word);

			if (value_len != 4u) {
				strict("%s asked for in %u bytes", name, value_len);
			}
			if (g.level_mute) {
				g.control_pending = false;
				return;
			}
			g.status_refuse = taken ? 0u : 0xffffffe9u;
			store_le32(value, word);
			send_response(command, id, value, taken ? 4u : 0u);
			return;
		}
		if (iovar_get(name, value, value_len, &got)) {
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
	if (command == DTV_CYW_WLC_GET_PM || command == DTV_CYW_WLC_SET_PM) {
		if (g.scenario_refuse_pm) {
			g.status_refuse = 0xffffffe9u;
		} else if (set) {
			g.pm = load_le32(data);
		}
		store_le32(value, g.pm);
		send_response(command, id, value, set || g.scenario_refuse_pm ? 0u : 4u);
		return;
	}
	if (command == DTV_CYW_WLC_GET_RSSI || command == DTV_CYW_WLC_GET_PHY_NOISE ||
	    command == DTV_CYW_WLC_GET_RATE) {
		uint32_t n = command == DTV_CYW_WLC_GET_RSSI ? 0u : command == DTV_CYW_WLC_GET_RATE ? 2u : 1u;
		uint32_t word;
		bool taken = level_take(n, &word);

		if (set || bytes != (n == 0u ? 12u : 4u)) {
			strict("the command %u with %u bytes", command, bytes);
		}
		if (g.level_mute) {
			g.control_pending = false;
			return;
		}
		g.status_refuse = taken ? 0u : 0xffffffe9u;
		memset(value, 0, 12);
		store_le32(value, word);
		send_response(command, id, value, taken ? bytes : 0u);
		return;
	}
	if (command == DTV_CYW_WLC_UP || command == DTV_CYW_WLC_SET_RADIO ||
	    command == DTV_CYW_WLC_SET_INFRA) {
		g.ups += command == DTV_CYW_WLC_UP ? 1u : 0u;
		if (set && data_len >= 4u && command == DTV_CYW_WLC_SET_RADIO) {
			uint32_t word = load_le32(data);

			if (word != DTV_CYW_WLC_RADIO_ON && word != DTV_CYW_WLC_RADIO_OFF) {
				strict("the radio's switch set to %08x", word);
			}
			if (word == DTV_CYW_WLC_RADIO_OFF && (g.ap_joined || (g_w.managed && escan_runs()))) {
				strict("the radio off in a network, or under a scan");
			}
			if (g.radio_refuse) {
				g.status_refuse = 0xfffffffeu;
				send_response(command, id, NULL, 0);
				return;
			}
			g.radio_value = word;
			g.radio_off = word == DTV_CYW_WLC_RADIO_OFF;
			if (g.radio_off) {
				/* the test's choice: what the core must set again, whatever is kept */
				memset(g.event_msgs, 0, sizeof(g.event_msgs));
				g.pm = 2u;
				if (g.on_radio_off != NULL) {
					g.on_radio_off();
					g.on_radio_off = NULL;
				}
			}
		}
		send_response(command, id, NULL, 0);
		return;
	}
	if (command == DTV_CYW_WLC_SET_WSEC_PMK) {
		/* the other way: the length, a flag that says characters, 64 bytes */
		uint32_t bytes_in = load_le16(data), flags_in = load_le16(data + 2);
		bool clean = set && bytes == 68u && bytes_in <= 64u && flags_in == (bytes_in != 0u ? 1u : 0u);

		for (uint32_t i = bytes_in; clean && i < 64u; i++) {
			clean = data[4u + i] == 0u;
		}
		if (!clean || !g.fw_sup || (bytes_in != 0u && g.sup_wpa != 1u) || !ap_by_sae()) {
			strict("a WLC_SET_WSEC_PMK of %u bytes, %u of them the password's", bytes, bytes_in);
		}
		memcpy(value, data, 68);
		if (g.pmk_refuse) {
			g.status_refuse = 0xfffffffeu;
		} else {
			memset(g.sae_password, 0, sizeof(g.sae_password));
			memcpy(g.sae_password, data + 4, 64);
			g.password_by = command;
			g.sae_password_len = bytes_in;
			g.sae_password_sets += bytes_in != 0u ? 1u : 0u;
		}
		send_response(command, id, value, 68u);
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
		if (ap_by_sae()) { /* its supplicant stops, and says so as late as the link does */
			uint8_t frame[DTV_CYW_BUF_RX];

			ap_sae_cut();
			queue_push(frame, ap_event_frame(frame, DTV_CYW_EVENT_PSK_SUP, 0u, 14u, 0u));
		}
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
		if (g.echo_us != 0u) {
			uint8_t f[DTV_CYW_BUF_RX];
			uint32_t n = data_frame(f, g.data_frames_rx);

			/* a radio that sleeps takes its answer behind the next beacon */
			timed_push(g.now + g.echo_us + (g.pm != 0u ? 102400u : 0u), f, n);
		}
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
	g.pm = 2u; /* the test's choice: a firmware that saves power until it is told not to */
	g.cap = k_cap_plain;
	g.ap_sae_reason = 15u;
	memcpy(g.cur_mac, k_mac, 6);
	g.level_pass = UINT32_MAX;
	g.gic_masked = true;
	fake_ops.heard = NULL;
	memset(&g_shell, 0, sizeof(g_shell));
	g_fifo_rd_words = g_fifo_wr_words = g_fifo_rd_calls = g_fifo_wr_calls = 0u;
	g.stream_rd = g.stream_wr = 0x811c9dc5u; /* the basis of FNV-1a */
	g.ddr_upload_power_up = UINT32_MAX;	 /* no upload began: no power-up is this many */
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
	/* CCCR 0x14 (UHS-I: bit 2 is DDR50) is answered by card_rw8(), from the scenario's switch
	 */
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
	/* The high word of the same (CAPS1, bit 2: DDR50) is answered by host_caps1(), read live:
	 * the scenarios take it away after fake_reset(). */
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
    .map = fake_map, /* .heard is the managed scenarios' */
    .rd32 = fake_rd32,
    .wr32 = fake_wr32,
    .rd16 = fake_rd16,
    .wr16 = fake_wr16,
    .rd_fifo = fake_rd_fifo, /* core_init() takes them away unless a scenario gives them */
    .wr_fifo = fake_wr_fifo,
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

/* Whether the core is given the ops of the buffer data port (the shell's way of moving a
 * block) or goes a word at a time through rd32 and wr32 (the core's before).  Set before
 * core_init(): every scenario runs the old way unless it says else. */
static bool g_fifo_on;

static void core_init(void)
{
	int rc;

	memset(&g_w, 0, sizeof(g_w)); /* the caller zeroes the state before init */
	/* A scenario restores the ops it changed; a default that depended on the one before
	 * would hide a path.  Off by default; g_fifo_on gives the port's ops (the shell's). */
	fake_ops.rd_fifo = g_fifo_on ? fake_rd_fifo : NULL;
	fake_ops.wr_fifo = g_fifo_on ? fake_wr_fifo : NULL;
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

static bool scans_at_least_3(void)
{
	return g_w.stats.scans >= 3u;
}

static bool scans_at_least_4(void)
{
	return g_w.stats.scans >= 4u;
}

/* The data path alone, without a network: the port is opened by hand. */
static void port_open(void)
{
	g_w.associated = true;
}

static void station_passes(unsigned passes);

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

/* A frame goes to the card in one transfer, whatever its length, and nothing follows it but zeros
 * (the fake's word). */
static void scenario_one_transfer(void)
{
	static const uint32_t length[] = {14u, 60u, 495u, 496u, 497u, 700u, 1008u, 1009u, DTV_CYW_DATA_MAX};
	uint8_t frame[DTV_CYW_DATA_MAX], f[DTV_CYW_BUF_RX];

	fake_reset();
	core_init();
	bring_up(NULL);
	port_open();
	memset(frame, 0xe7, sizeof(frame));
	store_be16(frame + 12, 0x0800);
	for (unsigned i = 0; i < sizeof(length) / sizeof(length[0]); i++) {
		uint32_t writes;

		queue_push(f, data_frame(f, i)); /* it brings a credit */
		station_passes(1u);
		writes = g.f2_writes;
		CHECK(dtv_cyw43455_send_data(&g_w, frame, length[i]) == DTV_CYW43455_OK);
		CHECK(g.f2_writes - writes == 1u);
		CHECK(g.data_frames_rx == i + 1u && g.last_data_len == length[i]);
		CHECK(memcmp(g.last_data, frame, length[i]) == 0);
	}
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
		/* a command failed: the pass says so, once, and the card is started again */
		CHECK(rc == DTV_CYW43455_EIO && g_w.stats.truncated == 1u);
		CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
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

static void station_bring_up(void);
static bool station_up(void);
static void shell_pass(void);

static void scenario_irq_storm(void)
{
	fake_reset();
	core_init();
	bring_up(NULL);
	g.in_startup = false;
	/* the card keeps DAT1 asserted after the drain: the line must stay masked */
	g.scenario_irq_storm = true;
	dat1_update();
	{
		uint64_t began = g.now;
		int rc = DTV_CYW43455_OK;

		for (uint32_t i = 0; i < 20u; i++) {
			rc = dtv_cyw43455_service(&g_w);
		}
		CHECK(rc == DTV_CYW43455_OK);
		/* it goes on looking, every ms and not without a rest */
		CHECK(g.now - began >= 5u * DTV_CYW_HELD_US &&
		      g.now - began <= 20u * DTV_CYW_HELD_US);
	}
	CHECK(fake_irq_masked);
	CHECK(g.irqs_delivered <= 1u + g_w.stats.wakes_irq && g_w.stats.irq_held >= 19u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* it asserts because the next frame is there already, and again after that one: a transfer.
	 * No pass rests as long as frames move; once they stop, it does */
	station_bring_up();
	CHECK(station_up());
	g.frames_at_look = 200u;
	{
		uint64_t began = g.now;
		uint32_t got = g_shell.got;

		for (uint32_t i = 0; i < 400u && g_shell.got - got < 200u; i++) {
			shell_pass();
		}
		CHECK(g_shell.got - got == 200u && g_w.stats.irq_held >= 199u);
		CHECK(g.now - began < DTV_CYW_POLL_US + 10u * DTV_CYW_HELD_US);
		g.scenario_irq_storm = true;
		dat1_update();
		station_passes(DTV_CYW_HELD_PASSES + 1u);
		began = g.now;
		station_passes(10u);
		CHECK(g.now - began >= 10u * DTV_CYW_HELD_US);
	}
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
	CHECK(memcmp(g_w.join_password, zeros, sizeof(g_w.join_password)) == 0);
	CHECK(memcmp(g_w.request_password, zeros, sizeof(g_w.request_password)) == 0);
	CHECK(g_w.join_password_len == 0u && g_w.request_password_len == 0u && !g_w.sae);
	CHECK(!g_w.join_has_pmk && !g_w.request_has_pmk);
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
		CHECK(g.allmulti == 1u); /* Bonjour, IPv6's router advertisements */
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
	/* the same with what we have: a PMK (1), a password (2), a firmware with SAE (4) */
	static const struct {
		uint8_t have, len;
		uint8_t ie[64];
		enum dtv_cyw43455_refusal want;
		bool sae, required, bip;
	} n[] = {
/* the group and us in CCMP, one key management or two, the capabilities */
#define ONE(akm, caps) 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, akm, caps, 0
#define TWO(caps) 1, 0, OUI, 4, 1, 0, OUI, 4, 2, 0, OUI, 2, OUI, 8, caps, 0
#define PMKID 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
#define NO DTV_CYW_REFUSED_WPA3
#define YES DTV_CYW_REFUSED_NONE
#define KEY DTV_CYW_REFUSED_NO_KEY
		/* WPA3 alone: the password and the firmware, both, and nothing else will do */
		{7, 22, {48, 20, ONE(8, 0xc0)}, YES, true, true, false},
		{6, 22, {48, 20, ONE(8, 0xc0)}, YES, true, true, false},
		{6, 22, {48, 20, ONE(8, 0x80)}, YES, true, false, false},
		{6, 20, {48, 18, 1, 0, OUI, 4, 1, 0, OUI, 4, 1, 0, OUI, 8}, YES, true, false, false},
		{5, 22, {48, 20, ONE(8, 0xc0)}, NO, false, true, false},
		{3, 22, {48, 20, ONE(8, 0xc0)}, NO, false, true, false},
		{2, 22, {48, 20, ONE(8, 0x80)}, NO, false, false, false},
		/* both: WPA3 when it can be, else WPA2 with a PMK */
		{7, 26, {48, 24, TWO(0x80)}, YES, true, false, false},
		{6, 26, {48, 24, TWO(0x80)}, YES, true, false, false},
		{5, 26, {48, 24, TWO(0x80)}, YES, false, false, false},
		{3, 26, {48, 24, TWO(0x80)}, YES, false, false, false},
		{2, 26, {48, 24, TWO(0x80)}, KEY, false, false, false},
		/* both, protected frames required: WPA2 has none here */
		{7, 26, {48, 24, TWO(0xc0)}, YES, true, true, false},
		{5, 26, {48, 24, TWO(0xc0)}, NO, false, true, false},
		/* WPA2 alone, whatever the firmware has */
		{7, 22, {48, 20, ONE(2, 0)}, YES, false, false, false},
		{6, 22, {48, 20, ONE(2, 0)}, KEY, false, false, false},
		{7, 22, {48, 20, ONE(2, 0xc0)}, NO, false, true, false},
		/* SAE with fast transition alone, with a group's own hash, a company's: none is ours */
		{7, 22, {48, 20, ONE(9, 0xc0)}, NO, false, true, false},
		{7, 22, {48, 20, ONE(24, 0xc0)}, NO, false, true, false},
		{7, 22, {48, 20, ONE(1, 0x80)}, NO, false, false, false},
		/* the cipher of the group's management frames: behind no PMKID, behind one; another; a
		 * count of PMKIDs that does not fit; one that stops before the cipher */
		{7, 28, {48, 26, ONE(8, 0xc0), 0, 0, OUI, 6}, YES, true, true, true},
		{7, 44, {48, 42, ONE(8, 0xc0), 1, 0, PMKID, OUI, 6}, YES, true, true, true},
		{7, 40, {48, 38, ONE(8, 0xc0), 1, 0, PMKID}, YES, true, true, false},
		{7, 28, {48, 26, ONE(8, 0xc0), 0, 0, OUI, 12}, NO, false, true, false},
		{7, 28, {48, 26, ONE(8, 0xc0), 1, 0, OUI, 6}, NO, false, true, false},
		{7, 24, {48, 22, ONE(8, 0xc0), 0, 0}, YES, true, true, false},
		{7, 32, {48, 30, TWO(0x80), 0, 0, OUI, 12}, YES, false, false, false},
		{7, 32, {48, 30, TWO(0x80), 0, 0, OUI, 6}, YES, true, false, true},
		{5, 32, {48, 30, TWO(0x80), 9, 0, OUI, 6}, YES, false, false, false},
		/* CCMP is asked of WPA3 too */
		{7, 22, {48, 20, 1, 0, OUI, 2, 1, 0, OUI, 4, 1, 0, OUI, 8, 0xc0, 0}, DTV_CYW_REFUSED_TKIP,
		 false, false, false},
		{7, 22, {48, 20, 1, 0, OUI, 4, 1, 0, OUI, 8, 1, 0, OUI, 8, 0xc0, 0}, DTV_CYW_REFUSED_TKIP,
		 false, false, false},
	};
#undef ONE
#undef TWO
#undef PMKID
#undef NO
#undef YES
#undef KEY
#undef OUI
	uint8_t request[DTV_CYW_JOIN_BYTES];
	struct dtv_cyw43455_bss b;
	struct station_way way;

	memset(&g_w, 0, sizeof(g_w));
	for (unsigned i = 0; i < sizeof(n) / sizeof(n[0]); i++) {
		g_w.join_has_pmk = (n[i].have & 1u) != 0u;
		g_w.join_password_len = (n[i].have & 2u) != 0u ? 8u : 0u;
		g_w.has_sae = (n[i].have & 4u) != 0u;
		memset(&b, 0xee, sizeof(b));
		b.security = 5u;
		b.rsn_ie_len = n[i].len;
		memcpy(b.rsn_ie, n[i].ie, n[i].len);
		CHECK(station_network(&g_w, &b, &way) == n[i].want);
		CHECK(way.sae == n[i].sae && way.frames_required == n[i].required && way.bip == n[i].bip);
		if (station_network(&g_w, &b, &way) != n[i].want || way.sae != n[i].sae ||
		    way.frames_required != n[i].required || way.bip != n[i].bip) {
			printf("    network %u of the second list: %d, %d %d %d\n", i,
			       station_network(&g_w, &b, &way), way.sae, way.frames_required, way.bip);
		}
	}
	/* and the list above as it was before: a PMK, and a firmware without SAE */
	memset(&g_w, 0, sizeof(g_w));
	g_w.join_has_pmk = true;
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		memset(&b, 0xee, sizeof(b));
		b.security = t[i].security;
		b.rsn_ie_len = t[i].len;
		memcpy(b.rsn_ie, t[i].ie, t[i].len);
		if (station_network(&g_w, &b, &way) != t[i].want) {
			printf("    network %u: %d\n", i, station_network(&g_w, &b, &way));
		}
		CHECK(station_network(&g_w, &b, &way) == t[i].want && !way.sae);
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

/* ---- The timing of the data path ------------------------------------------------------------- */

/* One turn of the shell's loop (DtvWiFi.cpp, run()). */
static void shell_pass(void)
{
	static const uint8_t frame[60] = {[12] = 0x08};
	uint8_t in[DTV_CYW_DATA_MAX];
	uint32_t len;

	CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	while (g_shell.held || g_shell.queued != 0u) {
		if (!g_shell.held) {
			g_shell.queued--;
		}
		g_shell.held =
		    dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY &&
		    g_w.associated;
		if (g_shell.held) {
			break;
		}
		g_shell.sent_at = g.now;
	}
	while (dtv_cyw43455_receive_data(&g_w, in, sizeof(in), &len) == DTV_CYW43455_OK) {
		g_shell.got++;
		g_shell.got_at = g.now;
	}
}

/* The interface gives a frame while the thread sleeps, in_us from now; how long after that n more
 * frames have reached the stack. */
static uint64_t shell_answer_us(uint32_t in_us, uint32_t n)
{
	uint64_t at = g.now + in_us;
	uint32_t want = g_shell.got + n;

	g.work_at = at;
	for (unsigned i = 0; i < 200u && g_shell.got < want; i++) {
		shell_pass();
	}
	return g_shell.got < want ? UINT64_MAX : g_shell.got_at - at;
}

/* No safety net: what follows is answered because the thread was woken, or not at all. */
static void scenario_latency(void)
{
	struct dtv_cyw43455_counters n;
	uint64_t began;
	uint32_t polls;

	station_bring_up();
	g.scenario_no_poll = true;
	CHECK(station_up());
	g.echo_us = 2000u;
	for (unsigned i = 0; i < 20u; i++) {
		CHECK(shell_answer_us(200000u, 1u) < 5000u);
	}
	station_passes(1u);
	n = link_now().counters;
	CHECK(n.tx_data == 20u && n.rx_data == 20u);
	CHECK(n.irqs >= 20u && n.wakes_irq >= 20u && n.wakes_work == 20u);
	CHECK(n.late == 0u && n.irq_held == 0u && n.data_dropped == 0u);
	CHECK(log_count("frames found by the poll") == 0u);

	/* more frames than the window: each goes out with the credit it waited for */
	g_shell.queued = 11u;
	CHECK(shell_answer_us(1000u, 12u) < 15000u);
	CHECK(g_w.stats.credit_waits != 0u);

	/* a frame that comes once the card was found quiet, before the thread sleeps */
	g.echo_us = 0u;
	g.push_at_arm = true;
	CHECK(shell_answer_us(1000u, 1u) < 5000u);

	/* a frame behind the answer to a command: its interrupt went with the answer's */
	g.scenario_scan_timeout = true;
	g.data_behind_answer = true;
	CHECK(dtv_cyw43455_scan_request(&g_w) == 0);
	CHECK(shell_answer_us(1000u, 1u) < 5000u);

	/* a frame behind one that does not check: one interrupt for the two */
	{
		uint8_t bad[128] = {128u, 0, 0x34, 0x12}, f[DTV_CYW_BUF_RX];
		uint32_t got = g_shell.got;

		began = g.now;
		queue_push(bad, sizeof(bad));
		queue_push(f, data_frame(f, 0));
		shell_pass();
		CHECK(g_shell.got == got + 1u && g.now - began < 5000u);
		CHECK(g_w.stats.bad_header == 1u);
	}

	/* more frames at once than the ring holds: none is dropped */
	for (unsigned i = 0; i < 40u; i++) {
		uint8_t f[DTV_CYW_BUF_RX];

		queue_push(f, data_frame(f, i));
	}
	began = g_shell.got;
	for (unsigned i = 0; i < 4u && g_shell.got - began < 40u; i++) {
		shell_pass();
	}
	CHECK(g_shell.got - began == 40u && g_w.stats.data_dropped == 0u);

	/* the level stays up after the drain (the chip asks us to stop sending): frames still come,
	 * the thread rests between its looks, and the interrupt works again after */
	g.int_status |= 1u << 4;
	dat1_update();
	began = g.now;
	polls = g_w.stats.polls;
	{
		uint8_t f[DTV_CYW_BUF_RX];
		uint32_t got = g_shell.got;

		timed_push(g.now + 20000u, f, data_frame(f, 0));
		while (g_shell.got == got && g.now - began < 1000000u) {
			shell_pass();
		}
		CHECK(g_shell.got == got + 1u && g_shell.got_at - began < 25000u);
	}
	CHECK(g_w.stats.polls - polls < 40u && g_w.stats.irq_held != 0u);
	g.int_status &= ~(1u << 4);
	dat1_update();
	g.echo_us = 2000u;
	CHECK(shell_answer_us(200000u, 1u) < 5000u);
	CHECK(shell_answer_us(200000u, 1u) < 5000u);

	/* the end of the link says it in one line */
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	g.scenario_no_poll = false;
	CHECK(station_until(DTV_CYW_LINK_IDLE, 5u));
	CHECK(log_count("the link was up: ") == 1u);
	CHECK(log_count("frames: 78 in, 36 out; power save 0") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* The interrupt is lost: the safety net alone.  A frame still leaves at once, its answer waits for
 * one poll and not for two, and the counters and one line say why. */
static void scenario_latency_poll(void)
{
	for (unsigned lost = 0; lost < 2u; lost++) {
		uint64_t took;

		station_bring_up();
		CHECK(station_up());
		if (lost != 0u) {
			g.int_mask = 0u; /* the card does not say any more that a frame waits */
		} else {
			CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
			fake_reset();
			core_init();
			g.scenario_irq_refused = true; /* the kernel gives no line */
			bring_up(NULL);
			ap_init(k_pmk, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), g_w.bss[0].rsn_ie,
				g_w.bss[0].rsn_ie_len);
			CHECK(station_up());
		}
		g.echo_us = 2000u;
		for (unsigned i = 0; i < 3u; i++) {
			uint64_t at = g.now + 30000u;

			took = shell_answer_us(30000u, 1u);
			CHECK(g_shell.sent_at == at);
			CHECK(took >= 5000u && took <= DTV_CYW_POLL_US + 1000u);
		}
		station_passes(1u);
		CHECK(link_now().counters.late >= 3u && link_now().counters.wakes_work == 3u);
		CHECK((log_count("frames found by the poll, not by the interrupt") != 0u) ==
		      (lost != 0u));
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}
}

static void scenario_power_save(void)
{
	/* off before the first join, and still off once the link is up */
	station_bring_up();
	CHECK(g.pm == 0u && log_count("power save: 0 (the firmware had 2)") == 1u);
	CHECK(station_up());
	CHECK(log_count("power save: 0 (the firmware had 0)") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	/* a firmware that turned it on again with the join */
	station_bring_up();
	g.pm = 1u;
	CHECK(station_up());
	station_passes(1u);
	CHECK(g.pm == 0u && link_now().counters.power_save == 0 &&
	      link_now().counters.power_save_found == 1);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	/* one that refuses the commands: said, and no obstacle */
	fake_reset();
	g.scenario_refuse_pm = true;
	core_init();
	bring_up(NULL);
	CHECK(log_count("power save: -1 (the firmware had -1)") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* ---- macOS drives the station (managed) ------------------------------------------------------ */

/* What ops->heard was given, copied as the shell does. */
static struct heard_copy {
	struct dtv_cyw43455_heard bss;
	uint8_t ssid[DTV_CYW_SSID_MAX], ies[256];
} g_heard[2u * F_BSS_MAX];
static uint32_t g_heard_count;

static void fake_heard(void *ctx, const struct dtv_cyw43455_heard *bss)
{
	struct heard_copy *h = &g_heard[g_heard_count % (2u * F_BSS_MAX)];

	(void)ctx;
	if (fake_held != 0u || fake_shared_held != 0u) {
		strict("a network is given under a lock");
	}
	if (bss->ssid_len > sizeof(h->ssid) || bss->ies_len > sizeof(h->ies)) {
		strict("a network with a name of %u bytes and %u of elements", bss->ssid_len,
		       bss->ies_len);
		return;
	}
	h->bss = *bss;
	memcpy(h->ssid, bss->ssid, bss->ssid_len);
	memcpy(h->ies, bss->ies, bss->ies_len);
	g_heard_count++;
}

/* The core up for macOS, its table empty, the access point ready. */
static void managed_bring_up(void)
{
	fake_reset();
	core_init();
	g_w.managed = true;
	g.scan_lists = true;
	fake_ops.heard = fake_heard;
	g_heard_count = 0u;
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_power(&g_w, true) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	for (unsigned i = 0; i < 32u; i++) k_pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(k_pmk, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), rsnie, sizeof(rsnie));
}

/* Runs until the scan that was accepted ends: until then it is said to run and scans does not move,
 * then both change at once, with the status. */
static void scan_ends(uint32_t status, unsigned passes)
{
	struct dtv_cyw43455_link st = link_now();
	uint32_t before = st.scans;

	CHECK(st.scanning);
	for (unsigned i = 0; i < passes && st.scans == before; i++) {
		CHECK(st.scanning);
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
		st = link_now();
	}
	CHECK(st.scans == before + 1u && !st.scanning && st.scan_status == status);
	if (st.scan_status != status) printf("    the scan's status: %08x\n", st.scan_status);
}

/* The table filled by a scan of macOS's, then the link up. */
static bool managed_up(void)
{
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	return station_up();
}

static void scenario_macos_heard(void)
{
	static const uint8_t two[] = {48, 2, 1, 0, 221, 3, 1, 2, 3, 7, 6, 'F', 'R', ' ', 1, 13, 20};
	struct dtv_cyw43455_link st;

	/* nothing by itself, however long; what is shown from the start */
	managed_bring_up();
	st = link_now();
	CHECK(st.radio_on && memcmp(st.address, k_mac, 6) == 0 && st.countries == 0u);
	station_passes(700u);
	st = link_now();
	CHECK(g.escans_started == 0u && st.scans == 0u && !st.scanning && g_heard_count == 0u);
	CHECK(st.radio_on && memcmp(st.address, k_mac, 6) == 0);

	/* every field and every element of each record */
	bss_put(1u, scan_bss[1] + 8, (const uint8_t *)"NNN", 3u, 0xe22au, 44u, -71, two, sizeof(two));
	scan_bss[1][80] = (uint8_t)-97;
	store_le16(scan_bss[1] + 124, 26u);
	scan_bss[1][96] = 0x14u;
	store_le16(scan_bss[1] + 14, 300u);
	store_le16(scan_bss[1] + 16, 0x1511u);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	CHECK(g.escans_started == 1u && g.escan_count == 0u && g_heard_count == 3u);
	for (uint32_t n = 0; n < 3u; n++) {
		const struct heard_copy *h = &g_heard[n];
		const uint8_t *b = scan_bss[n];

		CHECK(memcmp(h->bss.bssid, b + 8, 6) == 0);
		CHECK(h->bss.ssid_len == b[18] && memcmp(h->ssid, b + 19, b[18]) == 0);
		CHECK(h->bss.chanspec == load_le16(b + 72) && h->bss.control_channel == b[88]);
		CHECK(h->bss.rssi == (int16_t)load_le16(b + 78));
		CHECK(h->bss.beacon_interval == load_le16(b + 14));
		CHECK(h->bss.capability == load_le16(b + 16));
		CHECK(h->bss.ies_len == load_le32(b + 120));
		CHECK(memcmp(h->ies, b + 128, h->bss.ies_len) == 0);
	}
	CHECK(g_heard[1].bss.noise == -97 && g_heard[1].bss.snr == 26 && g_heard[1].bss.flags == 0x14u);
	CHECK(g_heard[1].bss.ies_len == sizeof(two) && g_heard[1].bss.chanspec == 0xe22au);
	CHECK(g_heard[0].bss.noise == 0 && g_heard[0].bss.flags == 0u);
	CHECK(dtv_cyw43455_scan_table(&g_w, NULL, 0u) == 3u && !log_has("NNN"));

	/* a record that does not check is not given: an element longer than the list */
	scan_bss[1][129] = 200u;
	g_heard_count = 0u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	CHECK(g_heard_count == 2u && g_w.stats.scan_invalid == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_macos_scan(void)
{
	static const uint16_t three[] = {0x1006u, 0xd02cu, 0x100bu};
	static const uint16_t bad[] = {0x1000u, 0x100fu, 0xd021u, 0xd0c5u, 0x1806u, 0xe22au, 0x002cu, 0x5006u};
	uint16_t many[DTV_CYW_SCAN_CHANNELS + 1u];
	uint64_t began;

	managed_bring_up();
	/* what is no list of 20 MHz channels */
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(dtv_cyw43455_scan_channels(&g_w, &bad[i], 1u) == DTV_CYW43455_EINVAL);
	}
	for (unsigned i = 0; i < DTV_CYW_SCAN_CHANNELS + 1u; i++) many[i] = (uint16_t)(0xd022u + i);
	CHECK(dtv_cyw43455_scan_channels(&g_w, many, DTV_CYW_SCAN_CHANNELS + 1u) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 1u) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_scan_channels(NULL, three, 3u) == DTV_CYW43455_EINVAL);
	CHECK(!link_now().scanning);

	/* three channels, in both forms of the request; one scan at a time, waiting or running */
	for (unsigned v = 0; v < 2u; v++) {
		g.scan_v1 = v != 0u;
		g_w.scan_version_known = false; /* another firmware: it is asked once, not at each scan */
		g.escan_step_us = 300000u;
		g_heard_count = 0u;
		CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
		CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
		CHECK(dtv_cyw43455_scan_request(&g_w) == DTV_CYW43455_EBUSY);
		station_passes(2u);
		CHECK(link_now().scanning && link_now().scans == 2u * v);
		CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
		scan_ends(0u, 50u);
		CHECK(g.escan_count == 3u && memcmp(g.escan_channels, three, sizeof(three)) == 0);
		CHECK(g_heard_count == 3u && log_count("3 channels)") == 1u + v);
		/* one channel: its network alone */
		CHECK(dtv_cyw43455_scan_channels(&g_w, three + 1, 1u) == 0);
		scan_ends(0u, 50u);
		CHECK(g_heard_count == 4u && g_heard[3].bss.control_channel == 44u);
		CHECK(log_count("refused scan_ver") == v);
	}
	g.scan_v1 = false;
	g_w.scan_version_known = false;
	g.escan_step_us = 0u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, many, DTV_CYW_SCAN_CHANNELS) == 0);
	scan_ends(0u, 50u);
	CHECK(g.escan_count == DTV_CYW_SCAN_CHANNELS && g.escan_channels[63] == many[63]);
	/* the other way to ask gives an end too */
	CHECK(dtv_cyw43455_scan_request(&g_w) == 0);
	scan_ends(0u, 50u);

	/* it ends whatever happens.  The firmware refuses it, refuses what comes before it, ends it
	 * with an error, does not answer at all */
	g.escan_refuse = 0xfffffff0u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0xfffffff0u, 3u);
	g.iovar_refuse = 1u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0xfffffff3u, 3u);
	g.escan_status = 11u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(11u, 50u);
	g.escan_status = 0u;
	g.escan_mute = true;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0xffffffffu, 3u);
	/* it starts it and never ends it: 6 s, then the firmware is told to stop, or it would refuse
	 * the next; what it still had to say of it is not heard */
	g.scenario_scan_timeout = true;
	g_heard_count = 0u;
	began = g.now;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0xffffffffu, 200u);
	CHECK(g.now - began >= DTV_CYW_SCAN_US && g.now - began < DTV_CYW_SCAN_US + 400000u);
	CHECK(g.escan_aborts == 1u && log_count("escan timed out") == 1u);
	g.scenario_scan_timeout = false;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 1u) == 0);
	scan_ends(0u, 50u);
	CHECK(g_heard_count == 1u);
	/* a leave takes its place before it began */
	{
		uint32_t started = g.escans_started, scans = link_now().scans;

		CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
		CHECK(dtv_cyw43455_leave(&g_w) == 0);
		CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
		scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 3u);
		CHECK(link_now().leaves == 1u && g.escans_started == started);
		station_passes(100u);
		CHECK(link_now().scans == scans + 1u); /* once */
	}
	/* not while a network is being joined, nor under the keys */
	g.ap_assoc_status = 0xffffffffu;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
	station_passes(2u);
	CHECK(link_now().state == DTV_CYW_LINK_JOINING);
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
	g.ap_assoc_status = 0u;
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 20u));
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_EBUSY);
	CHECK(!link_now().scanning);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	station_passes(2u);
	/* the driver stops with a scan that waits */
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	{
		uint32_t scans = link_now().scans;

		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		CHECK(link_now().scans == scans + 1u && !link_now().scanning && !link_now().radio_on);
		CHECK(link_now().scan_status == DTV_CYW_EVENT_STATUS_ABORTED);
	}
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == DTV_CYW43455_ENODEV);

	/* macOS does not drive the station: the same request has its end too, beside our own scans */
	station_bring_up();
	station_passes(1u); /* the end of our own is seen a pass later, as ever */
	g.scan_lists = true;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0u, 50u);
	CHECK(g.escan_count == 3u);
	g.escan_refuse = 0xfffffff0u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, three, 3u) == 0);
	scan_ends(0xfffffff0u, 3u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_macos_scan_linked(void)
{
	uint32_t scans, got;
	uint64_t began;

	managed_bring_up();
	CHECK(managed_up());
	scans = link_now().scans;
	g.echo_us = 2000u;
	/* eight seconds of it, as the radio comes home between two channels: more than a scan alone may
	 * take.  Frames go and come all along, and the link's level is let alone (the fake's word). */
	g.escan_step_us = 2000000u;
	began = g.now;
	got = g_shell.got;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	while (link_now().scans == scans && g.now - began < 12000000u) {
		CHECK(link_now().scanning && link_now().state == DTV_CYW_LINK_UP);
		CHECK(shell_answer_us(100000u, 1u) < 5000u);
	}
	CHECK(link_now().scans == scans + 1u && link_now().scan_status == 0u);
	CHECK(g.now - began >= 8000000u && g.now - began < 8300000u && g_shell.got - got >= 70u);
	/* one that has no end: ten seconds, and the link is not touched */
	g.scenario_scan_timeout = true;
	began = g.now;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0xffffffffu, 300u);
	CHECK(g.now - began >= DTV_CYW_SCAN_LINKED_US &&
	      g.now - began < DTV_CYW_SCAN_LINKED_US + 400000u);
	CHECK(shell_answer_us(100000u, 1u) < 5000u);
	/* a leave under a scan, and the link lost under one: the scan still has its end */
	g.scenario_scan_timeout = false;
	g.escan_step_us = 100000u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(2u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	scan_ends(0u, 50u);
	CHECK(link_now().state == DTV_CYW_LINK_IDLE);
	CHECK(station_up());
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(2u);
	ap_send_deauth();
	scan_ends(0u, 50u);
	CHECK(link_now().state == DTV_CYW_LINK_REFUSED && link_now().scans == scans + 4u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* The access point that answers is another of the networks. */
static void ap_move(const uint8_t bssid[6], uint16_t chanspec)
{
	memcpy(g.ap_bssid, bssid, 6);
	g.ap_chanspec = chanspec;
}

static void scenario_macos_targets(void)
{
	static const uint8_t sae[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0};
	static const uint8_t zeros[sizeof(g_w.join_targets)];
	static const struct dtv_cyw43455_target near = {{0xd8, 0x3a, 0xdd, 0x22, 0x33, 0x40}, 6},
						far = {{2, 0, 0, 0, 0, 1}, 0}, wpa3 = {{2, 0, 0, 0, 0, 2}, 36},
						other = {{2, 0, 0, 0, 0, 3}, 6}, gone = {{2, 0, 0, 0, 0, 9}, 0};
	struct dtv_cyw43455_target list[DTV_CYW_TARGET_MAX + 1u];
	uint32_t joins;

	managed_bring_up();
	bss_put(3u, far.bssid, k_ap_ssid, sizeof(k_ap_ssid), 0xd095u, 149u, -80, rsnie, sizeof(rsnie));
	bss_put(4u, wpa3.bssid, k_ap_ssid, sizeof(k_ap_ssid), 0xd024u, 36u, -30, sae, sizeof(sae));
	bss_put(5u, other.bssid, (const uint8_t *)"MMMM", 4u, 0x1006u, 6u, -20, rsnie, sizeof(rsnie));
	/* none is named: the strongest that we may join, as ever */
	CHECK(managed_up());
	CHECK(memcmp(link_now().bssid, near.bssid, 6) == 0);

#define JOIN(...)                                                                                  \
	dtv_cyw43455_join_targets(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk,                       \
				  (const struct dtv_cyw43455_target[]){__VA_ARGS__},               \
				  sizeof((const struct dtv_cyw43455_target[]){__VA_ARGS__}) /      \
				      sizeof(struct dtv_cyw43455_target))
	/* the first of the list, not the strongest; from one network straight to the next */
	ap_move(far.bssid, 0xd095u);
	CHECK(JOIN(far, near) == 0);
	CHECK(station_until(DTV_CYW_LINK_UP, 50u));
	CHECK(memcmp(link_now().bssid, far.bssid, 6) == 0 && link_now().channel == 149u);
	/* past one that the table does not have, one of another name, one that is WPA3 only */
	ap_move(near.bssid, 0x1006u);
	CHECK(JOIN(gone, other, wpa3, near, far) == 0);
	CHECK(station_until(DTV_CYW_LINK_UP, 50u));
	CHECK(memcmp(link_now().bssid, near.bssid, 6) == 0 && link_now().rssi == -45);
	/* none left: why the first that is there is refused, and nothing else is joined instead */
	joins = link_now().joins;
	CHECK(JOIN(gone, wpa3) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u) && link_now().refusal == DTV_CYW_REFUSED_WPA3);
	CHECK(JOIN(gone, other) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_NOT_FOUND);
	CHECK(JOIN({{0xd8, 0x3a, 0xdd, 0x22, 0x33, 0x40}, 11}) == 0); /* it is on the channel 6 */
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_NOT_FOUND && link_now().joins == joins);
	check_out();
	CHECK(memcmp(g_w.join_targets, zeros, sizeof(zeros)) == 0);
	CHECK(memcmp(g_w.request_targets, zeros, sizeof(zeros)) == 0 && !log_has("MMMM"));
	/* and the list does not outlive its join */
	CHECK(station_up());
#undef JOIN

	/* a join asked during a scan waits for its end */
	g.escan_step_us = 500000u;
	joins = g.ap_join_cmds;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(1u);
	for (unsigned i = 0; i < DTV_CYW_TARGET_MAX + 1u; i++) list[i] = near;
	CHECK(dtv_cyw43455_join_targets(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk, list,
					DTV_CYW_TARGET_MAX) == 0);
	while (link_now().scanning) {
		CHECK(g.ap_join_cmds == joins && link_now().state == DTV_CYW_LINK_JOINING);
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	}
	CHECK(station_until(DTV_CYW_LINK_UP, 50u) && g.ap_join_cmds == joins + 1u);

	CHECK(dtv_cyw43455_join_targets(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk, list,
					DTV_CYW_TARGET_MAX + 1u) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_join_targets(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk, NULL, 1u) ==
	      DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void ap_send_end(uint32_t type, uint32_t reason)
{
	uint8_t frame[DTV_CYW_BUF_RX];

	queue_push(frame, ap_event_frame(frame, type, 0u, reason, 0u));
	g.ap_associated = false;
	g.ap_handshake_done = false;
}

static void scenario_macos_link_lost(void)
{
	static const struct {
		uint32_t type, reason;
		uint16_t want;
		bool deauth;
	} t[] = {
		{DTV_CYW_EVENT_DEAUTH_IND, 7u, 7u, true},
		{DTV_CYW_EVENT_DEAUTH, 3u, 3u, true},
		{DTV_CYW_EVENT_DISASSOC_IND, 8u, 8u, false},
		{DTV_CYW_EVENT_LINK, 1u, 0u, false}, /* the beacons lost: no 802.11 reason */
	};
	struct dtv_cyw43455_link st;

	managed_bring_up();
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		CHECK(i == 0u ? managed_up() : station_up());
		st = link_now();
		CHECK(st.end_reason == 0u && !st.end_deauth); /* the join forgot the one before */
		ap_send_end(t[i].type, t[i].reason);
		ap_send_end(DTV_CYW_EVENT_LINK, 2u); /* what comes after the end says nothing more */
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
		station_passes(200u); /* 20 s: longer than the three tries take when they are ours */
		st = link_now();
		CHECK(st.state == DTV_CYW_LINK_REFUSED && st.refusal == DTV_CYW_REFUSED_DEAUTH);
		CHECK(st.end_reason == t[i].want && st.end_deauth == t[i].deauth);
		CHECK(st.rejoins == 0u && st.joins == i + 1u && g.ap_join_cmds == i + 1u);
		CHECK(g.escans_started == 1u);
		check_out();
	}
	/* a join that finds nothing forgets it too */
	ap_send_end(DTV_CYW_EVENT_DEAUTH_IND, 7u);
	CHECK(station_up());
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u) && link_now().end_reason == 7u);
	CHECK(dtv_cyw43455_join(&g_w, (const uint8_t *)"XY", 2u, k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
	st = link_now();
	CHECK(st.refusal == DTV_CYW_REFUSED_NOT_FOUND && st.end_reason == 0u && !st.end_deauth);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	/* the core on its own joins again, as ever, and says the reason meanwhile */
	station_bring_up();
	CHECK(station_up());
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 5u) && link_now().end_reason == 7u);
	CHECK(station_until(DTV_CYW_LINK_UP, 100u) && link_now().end_reason == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* The radio is off, for the firmware and for who looks; nothing is accepted but its return. */
static void check_radio_off(void)
{
	static const uint16_t one = 0x1006u;
	uint32_t cmds = g.escans_started + g.ap_join_cmds;

	CHECK(!link_now().radio_on && !link_now().scanning);
	CHECK(link_now().state == DTV_CYW_LINK_IDLE && link_now().refusal == DTV_CYW_REFUSED_NONE);
	CHECK(g.radio_off && g.mpc == 1u);
	check_out();
	CHECK(dtv_cyw43455_scan_channels(&g_w, &one, 1u) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_scan_request(&g_w) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_scan_start(&g_w) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == DTV_CYW43455_ENODEV);
	station_passes(400u);
	CHECK(g.escans_started + g.ap_join_cmds == cmds && !link_now().radio_on);
}

/* On again: in one pass, as the bring-up left it, and what is asked with it is carried out. */
static void radio_returns(void)
{
	uint32_t ups = g.ups, sets = g.country_sets;
	char country[2] = {g_w.country[0], g_w.country[1]};

	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	CHECK(!link_now().radio_on);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
	CHECK(link_now().radio_on && !g.radio_off && g.radio_value == DTV_CYW_WLC_RADIO_ON);
	CHECK(g.mpc == 0u && g.pm == 0u && g.ups > ups && g.country_sets == sets);
	CHECK((g.event_msgs[69u / 8u] & (1u << (69u % 8u))) != 0u);
	CHECK(memcmp(country, g_w.country, 2) == 0);
	scan_ends(0u, 50u);
	CHECK(station_up());
}

/* Another thread, while the core's is in the command that switches the radio off. */
static void on_again_and_join(void)
{
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
}

static void on_again_and_scan(void)
{
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
}

static void scenario_macos_radio(void)
{
	uint32_t scans, heard;

	managed_bring_up();
	CHECK(managed_up());
	/* off in a network: out of it first; twice changes nothing more */
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == DTV_CYW43455_ENODEV);
	CHECK(link_now().radio_on && link_now().state == DTV_CYW_LINK_UP); /* not yet */
	station_passes(1u);
	CHECK(g.ap_disassoc == 1u && link_now().leaves == 0u && link_now().rssi_now == 0);
	check_radio_off();
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	station_passes(1u);
	CHECK(link_now().leaves == 1u);
	check_radio_off();
	radio_returns();

	/* off, then on before the thread looked: the last word counts, and the link stays */
	CHECK(dtv_cyw43455_power(&g_w, false) == 0 && dtv_cyw43455_power(&g_w, true) == 0);
	station_passes(3u);
	CHECK(link_now().state == DTV_CYW_LINK_UP && link_now().radio_on && g.ap_disassoc == 1u);

	/* asked on again while it goes off, and a join or a scan behind it: they wait for it */
	g.on_radio_off = on_again_and_join;
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(1u);
	CHECK(!link_now().radio_on && link_now().state == DTV_CYW_LINK_JOINING);
	CHECK(station_until(DTV_CYW_LINK_UP, 50u) && link_now().radio_on && g.ap_disassoc == 2u);
	g.on_radio_off = on_again_and_scan;
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(1u);
	CHECK(!link_now().radio_on);
	scan_ends(0u, 50u);
	CHECK(link_now().radio_on && station_up());

	/* off during a scan, in a network then in none: it ends, once, and is not heard any more */
	for (unsigned i = 0; i < 2u; i++) {
		g.escan_step_us = 500000u;
		CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
		station_passes(8u);
		scans = link_now().scans;
		heard = g_heard_count;
		CHECK(link_now().scanning && dtv_cyw43455_power(&g_w, false) == 0);
		scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 1u);
		check_radio_off();
		CHECK(link_now().scans == scans + 1u && g.escan_aborts == i + 1u);
		CHECK(g_heard_count == heard);
		g.escan_step_us = 0u;
		radio_returns();
		if (i == 0u) {
			CHECK(dtv_cyw43455_leave(&g_w) == 0);
			station_passes(2u);
		}
	}
	/* with a scan that waits its turn, with a join that waits for the end of a scan */
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 1u);
	check_radio_off();
	radio_returns();
	g.escan_step_us = 500000u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(1u);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 1u);
	check_radio_off();
	g.escan_step_us = 0u;
	radio_returns();
	/* during a join, then under the keys */
	for (unsigned i = 0; i < 2u; i++) {
		g.ap_assoc_status = i == 0u ? 0xffffffffu : 0u;
		g.ap_delay_m1 = true;
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		CHECK(station_until(i == 0u ? DTV_CYW_LINK_JOINING : DTV_CYW_LINK_KEYS, 5u));
		station_passes(2u);
		CHECK(dtv_cyw43455_power(&g_w, false) == 0);
		station_passes(1u);
		check_radio_off();
		g.ap_assoc_status = 0u;
		g.ap_delay_m1 = false;
		radio_returns();
	}
	/* a firmware that does not take the switch: mpc and the interface decide */
	g.radio_refuse = true;
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(1u);
	CHECK(!link_now().radio_on && g.mpc == 1u && link_now().state == DTV_CYW_LINK_IDLE);
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	station_passes(1u);
	CHECK(link_now().radio_on && g.mpc == 0u);
	g.radio_refuse = false;
	/* one whose interface does not come up: still off, and what was accepted with it ends */
	for (unsigned i = 0; i < 2u; i++) {
		CHECK(dtv_cyw43455_power(&g_w, false) == 0);
		station_passes(1u);
		CHECK(dtv_cyw43455_power(&g_w, true) == 0);
		g.iovar_refuse = 1u;
		if (i == 0u) {
			CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
			scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 1u);
		} else {
			CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
			station_passes(1u);
			CHECK(link_now().state == DTV_CYW_LINK_REFUSED &&
			      link_now().refusal == DTV_CYW_REFUSED_FIRMWARE);
		}
		CHECK(!link_now().radio_on);
		CHECK(dtv_cyw43455_scan_request(&g_w) == DTV_CYW43455_ENODEV);
		radio_returns();
	}
	/* stopped with the radio off */
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_power(&g_w, true) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_power(NULL, true) == DTV_CYW43455_EINVAL);

	/* the core on its own does not scan either while it is off, and does again after */
	station_bring_up();
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(1u);
	check_radio_off();
	scans = g.escans_started;
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	station_passes(3u);
	CHECK(g.escans_started == scans + 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

static void scenario_macos_country_address(void)
{
	static const uint8_t mine[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, second[6] = {0x06, 1, 2, 3, 4, 5};
	static const uint8_t many[6] = {0x03, 0x11, 0x22, 0x33, 0x44, 0x55}, none[6];
	static const uint8_t fr[12] = {'F', 'R', 0, 0, 0xff, 0xff, 0xff, 0xff, 'F', 'R', 0, 0};
	uint8_t list[DTV_CYW_CONTROL_PAYLOAD_MAX + 64u], answer[12];
	uint32_t length = 0, info = 0;
	const uint8_t *element;

	managed_bring_up();
	/* ---- the country */
	CHECK(dtv_cyw43455_country(&g_w, "fr") == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_country(&g_w, "F") == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_country(&g_w, NULL) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_country(&g_w, "US") == 0 && dtv_cyw43455_country(&g_w, "FR") == 0);
	CHECK(link_now().countries == 0u);
	station_passes(1u);
	CHECK(link_now().countries == 1u && g.country_sets == 1u); /* the last asked, alone */
	CHECK(memcmp(g.country, fr, 12) == 0);
	CHECK(dtv_cyw43455_read_country(&g_w, answer) == 0 && memcmp(answer, fr, 12) == 0);
	station_passes(20u);
	CHECK(g.country_sets == 1u);
	/* refused with the revision -1: 0 is tried; refused with both: the one in use is kept */
	g.country_refuse = 1u;
	CHECK(dtv_cyw43455_country(&g_w, "GP") == 0);
	station_passes(1u);
	CHECK(link_now().countries == 2u && g.country[0] == 'G' && load_le32(g.country + 4) == 0u);
	g.country_refuse = 2u;
	CHECK(dtv_cyw43455_country(&g_w, "US") == 0);
	station_passes(2u);
	CHECK(link_now().countries == 2u && g.country_refuse == 0u && g_w.country[0] == 'G');
	CHECK(log_count("country US refused") == 1u);
	/* not under a scan (the fake's word), at its end; not while a network is being joined; but in
	 * one */
	g.escan_step_us = 200000u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(1u);
	CHECK(dtv_cyw43455_country(&g_w, "DE") == 0 && dtv_cyw43455_address(&g_w, second) == 0);
	station_passes(3u);
	CHECK(link_now().countries == 2u && g.address_sets == 0u);
	scan_ends(0u, 50u);
	CHECK(link_now().countries == 3u && memcmp(link_now().address, second, 6) == 0);
	g.escan_step_us = 0u;
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 20u));
	CHECK(dtv_cyw43455_country(&g_w, "FR") == 0);
	station_passes(5u);
	CHECK(link_now().countries == 3u);
	ap_send_m1(g.cur_mac);
	CHECK(station_until(DTV_CYW_LINK_UP, 50u));
	station_passes(2u);
	CHECK(link_now().countries == 4u && link_now().state == DTV_CYW_LINK_UP);
	g.ap_delay_m1 = false;

	/* ---- the address: the handshake is this one's (the fake refuses any other in M2 and M4, and
	 * its keys come from it) */
	CHECK(dtv_cyw43455_address(&g_w, many) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_address(&g_w, none) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_address(&g_w, NULL) == DTV_CYW43455_EINVAL);
	/* it waits for the end of the link; with a join that follows, it is that join's */
	CHECK(dtv_cyw43455_address(&g_w, mine) == 0);
	station_passes(30u);
	CHECK(g.address_sets == 1u && memcmp(link_now().address, second, 6) == 0);
	CHECK(station_up());
	CHECK(g.address_sets == 2u && memcmp(g.cur_mac, mine, 6) == 0);
	CHECK(memcmp(link_now().address, mine, 6) == 0 && memcmp(g.ap_last_m2 + 6, mine, 6) == 0);
	/* a scan asked with a new one goes out under it */
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	station_passes(2u);
	CHECK(dtv_cyw43455_address(&g_w, second) == 0);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	CHECK(memcmp(g.escan_mac, second, 6) == 0);
	/* refused: the one in use stays, in the handshake too; the same again is not a change */
	g.address_refuse = true;
	CHECK(dtv_cyw43455_address(&g_w, mine) == 0);
	station_passes(1u);
	CHECK(memcmp(link_now().address, second, 6) == 0);
	CHECK(station_up() && memcmp(g.ap_last_m2 + 6, second, 6) == 0);
	g.address_refuse = false;
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && dtv_cyw43455_address(&g_w, second) == 0);
	station_passes(3u);
	CHECK(g.address_sets == 3u);
	/* the card's own again */
	CHECK(dtv_cyw43455_address(&g_w, k_mac) == 0);
	CHECK(station_up());
	CHECK(memcmp(link_now().address, k_mac, 6) == 0 && memcmp(g.ap_last_m2 + 6, k_mac, 6) == 0);
	CHECK(!log_has("02:11:22") && !log_has("06:01:02"));

	/* ---- what the firmware says of its channels */
	CHECK(dtv_cyw43455_read_chanspecs(&g_w, list, sizeof(list), &length) == 0 && length == 16u);
	CHECK(load_le32(list) == 3u && load_le32(list + 12) == 0xe22au);
	CHECK(dtv_cyw43455_read_chanspecs(&g_w, list, 8u, &length) == 0 && length == 8u);
	CHECK(dtv_cyw43455_read_chanspecs(&g_w, list, 3u, &length) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_read_chanspecs(&g_w, NULL, 8u, &length) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_read_channel_info(&g_w, 0xd02cu, &info) == 0 && info == 0x0bu);
	CHECK(dtv_cyw43455_read_channel_info(&g_w, 0x1006u, &info) == 0 && info == 0x03u);
	element = dtv_cyw43455_rsn_element(&g_w, &length);
	CHECK(length == g.ap_wpaie_len && memcmp(element, g.ap_wpaie, length) == 0);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_read_chanspecs(&g_w, list, sizeof(list), &length) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_read_country(&g_w, answer) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_read_channel_info(&g_w, 0x1006u, &info) == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_country(&g_w, "FR") == DTV_CYW43455_ENODEV);
	CHECK(dtv_cyw43455_address(&g_w, mine) == DTV_CYW43455_ENODEV);
}

static bool levels_are(int16_t rssi, int16_t noise, uint32_t rate, uint32_t nrate, uint16_t chanspec)
{
	struct dtv_cyw43455_link st = link_now();

	return st.rssi_now == rssi && st.noise_now == noise && st.rate_mbps == rate &&
	       st.nrate == nrate && st.chanspec_now == chanspec;
}

static void levels_set(void)
{
	static const uint32_t words[5] = {(uint32_t)-52, (uint32_t)-91, 1733u, 0xc2420009u, 0xe22au};

	memcpy(g.level, words, sizeof(words));
}

/* That long of the shell's loop; with a frame of the peer's every 10 ms, or none. */
static void shell_run_us(uint64_t us, bool frames)
{
	uint64_t end = g.now + us;

	while (g.now < end) {
		if (frames) {
			uint8_t f[DTV_CYW_BUF_RX];

			timed_push(g.now + 10000u, f, data_frame(f, 0));
		}
		shell_pass();
	}
}

static void scenario_macos_levels(void)
{
	uint32_t before[5], pushed;

	managed_bring_up();
	levels_set();
	CHECK(managed_up());
	/* at once, then every 5 s: one a pass (the fake's word) */
	station_passes(6u);
	CHECK(levels_are(-52, -91, 867u, 0xc2420009u, 0xe22au));
	memcpy(before, g.level_reads, sizeof(before));
	shell_run_us(100000000u, false);
	for (unsigned i = 0; i < 5u; i++) {
		CHECK(g.level_reads[i] - before[i] >= 18u && g.level_reads[i] - before[i] <= 20u);
	}
	g.level[0] = (uint32_t)-60;
	shell_run_us(5300000u, false);
	CHECK(levels_are(-60, -91, 867u, 0xc2420009u, 0xe22au));
	/* what is no level, no rate */
	g.level[0] = 5u;
	g.level[1] = (uint32_t)-300;
	g.level[2] = 0xffffffffu;
	shell_run_us(5300000u, false);
	CHECK(levels_are(0, 0, 0u, 0xc2420009u, 0xe22au));
	levels_set();
	/* refused, one then all: 0, the others as they are, the link up, and the log not filled */
	g.level_refuse = 1u << 3;
	shell_run_us(5300000u, false);
	CHECK(levels_are(-52, -91, 867u, 0u, 0xe22au));
	g.level_refuse = 0x1fu;
	shell_run_us(60000000u, false);
	CHECK(levels_are(0, 0, 0u, 0u, 0u) && link_now().state == DTV_CYW_LINK_UP);
	CHECK(log_count("the firmware refused") <= 4u);
	g.level_refuse = 0u;
	shell_run_us(5300000u, false);
	CHECK(levels_are(-52, -91, 867u, 0xc2420009u, 0xe22au));
	/* no answer at all: a third of a second lost each time, not more, and the link stays (the
	 * frames bring the credits that the answers do not) */
	g.level_mute = true;
	memcpy(before, g.level_reads, sizeof(before));
	shell_run_us(50000000u, true);
	CHECK(g.level_reads[0] - before[0] >= 6u && g.level_reads[0] - before[0] <= 10u);
	CHECK(g.level_reads[1] - before[1] <= 1u);
	CHECK(levels_are(0, 0, 0u, 0u, 0u) && link_now().state == DTV_CYW_LINK_UP);
	g.level_mute = false;
	shell_run_us(10500000u, false);
	CHECK(levels_are(-52, -91, 867u, 0xc2420009u, 0xe22au));

	/* a busy link: more frames wait than the ring holds, and none is lost for a level */
	memcpy(before, g.level_reads, sizeof(before));
	pushed = g_w.stats.rx_data;
	shell_run_us(15000000u, false);
	for (unsigned i = 0; i < 600u; i++) {
		for (unsigned k = 0; k < (i % 6u == 0u ? 45u : 0u); k++) {
			uint8_t f[DTV_CYW_BUF_RX];

			queue_push(f, data_frame(f, k));
		}
		shell_pass();
	}
	CHECK(g_w.stats.data_dropped == 0u && g_w.stats.rx_data == pushed + 4500u);
	CHECK(g.level_reads[4] - before[4] >= 5u);
	/* one that never leaves half the ring free: read all the same, after 15 s and not before */
	shell_run_us(10000000u, false);
	while (g_w.levels_step != 0u || g_w.levels_next_us < g.now + 4500000u) station_passes(1u);
	for (unsigned k = 0; k < 10u; k++) {
		uint8_t f[DTV_CYW_BUF_RX];

		queue_push(f, data_frame(f, k));
	}
	memcpy(before, g.level_reads, sizeof(before));
	station_passes(140u); /* nobody takes them */
	CHECK(g.level_reads[0] == before[0]);
	station_passes(20u);
	CHECK(g.level_reads[4] - before[4] == 1u && g_w.stats.data_dropped == 0u);

	/* the end of the link: none of it is left */
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
	CHECK(levels_are(0, 0, 0u, 0u, 0u));
	station_passes(50u); /* nor asked for (the fake's word) */
	/* the firmware halts, and says so to such a command: the pass ends with it, as it does
	 * otherwise */
	CHECK(station_up());
	g.scenario_halt = true;
	{
		int rc = DTV_CYW43455_OK;

		for (unsigned i = 0; i < 20u && rc == DTV_CYW43455_OK; i++) {
			rc = dtv_cyw43455_service(&g_w);
		}
		CHECK(rc == DTV_CYW43455_EIO && g_w.stats.firmware_halt == 1u);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* the core on its own asks for none */
	station_bring_up();
	levels_set();
	CHECK(station_up());
	station_passes(50u);
	CHECK(levels_are(0, 0, 0u, 0u, 0u) && g.level_reads[0] == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* Where a network is in the table, or -1. */
static int table_has(const uint8_t bssid[6])
{
	static struct dtv_cyw43455_bss table[DTV_CYW_BSS_MAX];
	uint32_t count = dtv_cyw43455_scan_table(&g_w, table, DTV_CYW_BSS_MAX);

	CHECK(count <= DTV_CYW_BSS_MAX);
	for (uint32_t i = 0; i < count; i++) {
		if (memcmp(table[i].bssid, bssid, 6) == 0) return (int)i;
	}
	return -1;
}

static void crowd_put(uint32_t n, uint8_t id)
{
	const uint8_t bssid[6] = {0x02, 0xaa, 0, 0, 0, id};

	bss_put(n, bssid, (const uint8_t *)"MMMM", 4u, 0x1001u, 1u, -60, rsnie, sizeof(rsnie));
}

static void scenario_macos_table_full(void)
{
	uint8_t id[6] = {0x02, 0xaa, 0, 0, 0, 0};

	managed_bring_up();
	g_w.quiet = true;
	/* the access point first, then 63 others: full */
	for (uint32_t n = 1; n < DTV_CYW_BSS_MAX; n++) crowd_put(n, (uint8_t)n);
	CHECK(managed_up());
	CHECK(g_w.bss_count == DTV_CYW_BSS_MAX && g_heard_count == DTV_CYW_BSS_MAX);
	/* all heard again but the access point, the longest unheard now, and the numbers 5 and 9 */
	scan_bss[0][88] = scan_bss[5][88] = scan_bss[9][88] = 13u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, (const uint16_t[]){0x1001u}, 1u) == 0);
	scan_ends(0u, 50u);
	/* two new ones take the places of 5 and 9, never that of the network in use */
	scan_bss_count = 0u;
	crowd_put(0u, 100u);
	crowd_put(1u, 101u);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	for (unsigned n = 1; n < 102u; n++) {
		bool there = (n < DTV_CYW_BSS_MAX && n != 5u && n != 9u) || n >= 100u;

		id[5] = (uint8_t)n;
		CHECK((table_has(id) >= 0) == there);
	}
	CHECK(table_has(k_ap_bssid) == 0 && g_w.bss_count == DTV_CYW_BSS_MAX);
	CHECK(g_w.stats.scan_invalid == 0u);
	/* out of it, its place is one like the others: it is the next to go */
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	station_passes(2u);
	scan_bss_count = 0u;
	crowd_put(0u, 102u);
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	scan_ends(0u, 50u);
	id[5] = 102u;
	CHECK(table_has(k_ap_bssid) == -1 && table_has(id) == 0);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* the core on its own refuses the 65th, as ever; who listens hears it */
	fake_reset();
	core_init();
	g_w.quiet = true;
	fake_ops.heard = fake_heard;
	g_heard_count = 0u;
	for (uint32_t n = 0; n < DTV_CYW_BSS_MAX + 1u; n++) crowd_put(n, (uint8_t)n);
	bring_up(NULL);
	id[5] = DTV_CYW_BSS_MAX;
	CHECK(g_w.bss_count == DTV_CYW_BSS_MAX && g_w.stats.scan_invalid == 1u && table_has(id) == -1);
	CHECK(g_heard_count == DTV_CYW_BSS_MAX + 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* ---- Networks that hide their names --------------------------------------------------------------- */

static struct dtv_cyw43455_name name_of(const char *text)
{
	struct dtv_cyw43455_name name = {.len = (uint8_t)strlen(text)};

	memcpy(name.bytes, text, name.len);
	return name;
}

/* The last network that ops->heard gave with that address. */
static const struct heard_copy *heard_last(const uint8_t bssid[6])
{
	for (uint32_t i = g_heard_count; i-- != 0u;) {
		if (memcmp(g_heard[i].bss.bssid, bssid, 6) == 0) return &g_heard[i];
	}
	return NULL;
}

static void scenario_macos_names(void)
{
	/* a passive scan of everything, in both forms, byte for byte as it always was */
	static const uint8_t v1[72] = {1, 0, 0, 0, 1, 0, 7, 0, [44] = 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 1,
				       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
				       0xff, 0xff, 0xff, 0xff};
	static const uint8_t v2[80] = {2, 0, 0, 0, 1, 0, 7, 0, 2, 0, 72, 0, [48] = 0xff, 0xff, 0xff, 0xff, 0xff,
				       0xff, 2, 0, 1, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
				       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	static const struct scan_what everything = {NULL, 0u, NULL, 0u};
	static const uint16_t three[] = {0x1006u, 0xd02cu, 0x100bu};
	static const uint8_t zeros[DTV_CYW_SSID_MAX], secret[] = {'S', 'E', 'C', 'R', 'E', 'T'};
	static const uint8_t none[sizeof(g_w.request_names)];
	static const struct dtv_cyw43455_target target = {{0xd8, 0x3a, 0xdd, 0x22, 0x33, 0x40}, 6};
	struct dtv_cyw43455_name names[DTV_CYW_SCAN_NAMES + 1u];
	uint8_t request[ESCAN_BYTES_MAX];
	uint32_t length = 99u;

	CHECK(escan_pack(request, false, 1u, 7u, &everything) == 72u && memcmp(request, v1, 72) == 0);
	CHECK(escan_pack(request, true, 1u, 7u, &everything) == 80u && memcmp(request, v2, 80) == 0);

	/* the access point hides its name: nothing in the beacon's place for it, then zeros there */
	for (unsigned z = 0; z < 2u; z++) {
		managed_bring_up();
		memcpy(g.ap_ssid, secret, sizeof(secret));
		g.ap_ssid_len = sizeof(secret);
		scan_hides[0] = name_of("SECRET");
		bss_put(0u, k_ap_bssid, zeros, z == 0u ? 0u : sizeof(secret), 0x1006u, 6u, -45, rsnie,
			sizeof(rsnie));
		/* a scan that names nobody listens, and hears a network without a name */
		CHECK(dtv_cyw43455_scan_names(&g_w, three, 3u, NULL, 0u) == 0);
		scan_ends(0u, 50u);
		CHECK(g.escan_type == DTV_CYW_ESCAN_PASSIVE && g.escan_name_count == 0u);
		CHECK(heard_last(k_ap_bssid)->bss.ssid_len == (z == 0u ? 0u : sizeof(secret)));
		CHECK(z == 0u || heard_last(k_ap_bssid)->ssid[0] == 0u);
		/* asked for by its name, in both forms of the request, it says it; its beacon of the
		 * same scan, which comes after, does not take it back */
		for (unsigned v = 0; v < 2u; v++) {
			g.scan_v1 = v != 0u;
			g_w.scan_version_known = false;
			names[0] = name_of("other");
			names[1] = name_of("SECRET");
			names[2] = name_of("");
			CHECK(dtv_cyw43455_scan_names(&g_w, three, v == 0u ? 3u : 2u, names, 3u) == 0);
			memset(names, 0xee, sizeof(names)); /* they were copied */
			scan_ends(0u, 50u);
			CHECK(g.escan_name_count == 3u && g.escan_count == (v == 0u ? 3u : 2u));
			CHECK(g.escan_names[0].len == 5u && g.escan_names[2].len == 0u);
			CHECK(memcmp(g.escan_channels, three, 4) == 0);
			CHECK(heard_last(k_ap_bssid)->bss.ssid_len == sizeof(secret));
			CHECK(memcmp(heard_last(k_ap_bssid)->ssid, secret, sizeof(secret)) == 0);
			CHECK(memcmp(g_w.request_names, none, sizeof(none)) == 0);
		}
		g.scan_v1 = false;
		g_w.scan_version_known = false;
		/* a later scan that only listens forgets it: macOS joins the access point that it chose,
		 * and the join says the name */
		CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
		scan_ends(0u, 50u);
		CHECK(heard_last(k_ap_bssid)->bss.ssid_len == (z == 0u ? 0u : sizeof(secret)));
		CHECK(z == 0u || heard_last(k_ap_bssid)->ssid[0] == 0u);
		(void)dtv_cyw43455_network_name(&g_w, &length);
		CHECK(length == 0u);
		CHECK(dtv_cyw43455_join_targets(&g_w, secret, sizeof(secret), k_pmk, &target, 1u) == 0);
		CHECK(station_until(DTV_CYW_LINK_UP, 50u));
		CHECK(load_le32(g.ap_last_join_req) == sizeof(secret));
		CHECK(memcmp(g.ap_last_join_req + 4, secret, sizeof(secret)) == 0);
		CHECK(memcmp(dtv_cyw43455_network_name(&g_w, &length), secret, sizeof(secret)) == 0);
		CHECK(length == sizeof(secret));
		/* without an access point that macOS chose, no network without a name is taken for it */
		CHECK(dtv_cyw43455_join(&g_w, secret, sizeof(secret), k_pmk) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_NOT_FOUND);
		(void)dtv_cyw43455_network_name(&g_w, &length);
		CHECK(length == 0u);
		check_out();
		CHECK(!log_has("SECRET") && !log_has("other"));
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	/* the longest request there is: 64 channels and ten names of 32 bytes */
	managed_bring_up();
	{
		uint16_t many[DTV_CYW_SCAN_CHANNELS];

		for (unsigned i = 0; i < DTV_CYW_SCAN_CHANNELS; i++) many[i] = (uint16_t)(0xd022u + i);
		for (unsigned i = 0; i < DTV_CYW_SCAN_NAMES + 1u; i++) {
			names[i].len = DTV_CYW_SSID_MAX;
			memset(names[i].bytes, 'a' + (int)i, DTV_CYW_SSID_MAX);
		}
		CHECK(dtv_cyw43455_scan_names(&g_w, many, DTV_CYW_SCAN_CHANNELS, names,
					      DTV_CYW_SCAN_NAMES) == 0);
		scan_ends(0u, 50u);
		CHECK(g.escan_count == DTV_CYW_SCAN_CHANNELS && g.escan_channels[63] == many[63]);
		CHECK(g.escan_name_count == DTV_CYW_SCAN_NAMES);
		CHECK(memcmp(g.escan_names, names, sizeof(g.escan_names)) == 0);
	}
	/* one that waits and is given up leaves no name behind */
	CHECK(dtv_cyw43455_scan_names(&g_w, NULL, 0u, names, 1u) == 0);
	CHECK(dtv_cyw43455_leave(&g_w) == 0);
	CHECK(memcmp(g_w.request_names, none, sizeof(none)) == 0);
	scan_ends(DTV_CYW_EVENT_STATUS_ABORTED, 3u);
	/* arguments */
	CHECK(dtv_cyw43455_scan_names(&g_w, NULL, 0u, names, DTV_CYW_SCAN_NAMES + 1u) ==
	      DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_scan_names(&g_w, NULL, 0u, NULL, 1u) == DTV_CYW43455_EINVAL);
	names[1].len = DTV_CYW_SSID_MAX + 1u;
	CHECK(dtv_cyw43455_scan_names(&g_w, NULL, 0u, names, 2u) == DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_scan_names(NULL, NULL, 0u, names, 1u) == DTV_CYW43455_EINVAL);
	CHECK(!link_now().scanning);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* ---- The card stops, and is started again -------------------------------------------------------- */

/* Runs until a pass says that the card is gone; answers in how many. */
static unsigned card_stops(unsigned passes)
{
	unsigned n = 0;

	while (n < passes) {
		n++;
		if (dtv_cyw43455_service(&g_w) != DTV_CYW43455_OK) break;
	}
	CHECK(g_w.gone && !g_w.associated && !g_w.scan_pending);
	return n;
}

/* The same words as the shell's: the pass failed, the card is started again. */
static void card_again(void)
{
	uint32_t ups = g.power_ups, halts = g_w.stats.firmware_halt;
	uint64_t began = g.now;

	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g.power_ups == ups + 1u && g.firmware_up && !g_w.gone);
	/* off for 50 ms, then the 150 ms that the chip takes; and the handler is not registered again */
	CHECK(g.now - began >= 200000u && g.now - began < 2000000u);
	CHECK(fake_irq_armed == 1u && g_w.dat1_available);
	/* all that the firmware must be told again */
	CHECK(g.clm_bytes_seen == F_CLM_BYTES && g.retry_srl == 15u && g.retry_lrl == 15u);
	CHECK(g.pm == 0u && g.mpc == 0u && g_w.stats.firmware_halt == halts);
	CHECK((g.event_msgs[69u / 8u] & (1u << (69u % 8u))) != 0u);
}

static void scenario_card_stops(void)
{
	uint8_t frame[60] = {[12] = 0x08};
	struct dtv_cyw43455_link st;

	/* not asked for when the card runs, nor before it does */
	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_EINVAL);
	station_bring_up();
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_EINVAL);

	/* in a network, twice: the firmware halts, then no command is answered.  The port closes, the
	 * link is lost and said to be, and once the card runs the network is joined again by itself */
	CHECK(station_up());
	for (unsigned i = 0; i < 2u; i++) {
		if (i == 0u) {
			firmware_halts();
		} else {
			g.selected = false;
		}
		CHECK(card_stops(3u) == 1u);
		st = link_now();
		CHECK(st.state == DTV_CYW_LINK_WAITING && st.refusal == DTV_CYW_REFUSED_CARD);
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
		CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_EIO); /* it is remembered */
		card_again();
		CHECK(station_until(DTV_CYW_LINK_UP, 100u));
		CHECK(link_now().rejoins == i + 1u && g_w.restarts == i + 1u);
		/* the interrupt works: no frame waits for the poll */
		g.scenario_no_poll = true;
		g.echo_us = 2000u;
		CHECK(shell_answer_us(200000u, 1u) < 5000u && shell_answer_us(200000u, 1u) < 5000u);
		g.scenario_no_poll = false;
		g.echo_us = 0u;
	}
	CHECK(log_count("firmware halted") == 1u && log_count("the card runs again") == 2u);
	/* a third time in a row, and not a fourth: the driver stops, and nothing is left behind */
	firmware_halts();
	(void)card_stops(3u);
	card_again();
	CHECK(station_until(DTV_CYW_LINK_UP, 100u));
	firmware_halts();
	(void)card_stops(3u);
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_EBUSY);
	CHECK(log_count("the card stopped again after 3 restarts: it stays off") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(link_now().state == DTV_CYW_LINK_IDLE && !link_now().radio_on && !g.wl_on);
	g.ap_joined = false; /* the network went with the power */
	memset(g.key_set, 0, sizeof(g.key_set));
	check_out();
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_EINVAL);

	/* one that ran for a minute has its three restarts again */
	station_bring_up();
	for (unsigned i = 0; i < 5u; i++) {
		firmware_halts();
		(void)card_stops(3u);
		CHECK(link_now().state == DTV_CYW_LINK_IDLE); /* in no network: none was lost */
		card_again();
		CHECK(g_w.restarts == 1u);
		station_passes(DTV_CYW_RESTART_STEADY_US / DTV_CYW_POLL_US + 20u);
	}
	CHECK(station_up());
	/* a card that does not come back: the step that failed is said, and the driver stops */
	g.scenario_dead = g.dead_for_good = true;
	(void)card_stops(3u);
	CHECK(dtv_cyw43455_restart(&g_w, NULL) != DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	CHECK(!g.wl_on && link_now().state == DTV_CYW_LINK_IDLE);
	g.ap_joined = false;
	memset(g.key_set, 0, sizeof(g.key_set));
	check_out();

	/* a firmware that halts while it is started again, wherever that is */
	for (uint32_t n = 1u; n <= 12u; n++) {
		station_bring_up();
		firmware_halts();
		(void)card_stops(3u);
		g.halt_in = n;
		CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_EIO);
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK && !g.wl_on);
	}
}

/* What macOS asks of a card in a while: a scan with a name, a country, an address, a join, the level,
 * the radio off and on.  Each step waits for its end, or for the card to stop. */
static bool macos_does(unsigned step)
{
	static const uint8_t mine[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
	struct dtv_cyw43455_name name = name_of("MMMM");

	switch (step) {
	case 0:
		return dtv_cyw43455_scan_names(&g_w, NULL, 0u, &name, 1u) == 0;
	case 1:
		return dtv_cyw43455_country(&g_w, "FR") == 0 && dtv_cyw43455_address(&g_w, mine) == 0;
	case 2:
		return dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0;
	case 3:
		return dtv_cyw43455_power(&g_w, false) == 0;
	default:
		return dtv_cyw43455_power(&g_w, true) == 0;
	}
}

static void scenario_macos_card_stops(void)
{
	static const uint8_t mine[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
	struct dtv_cyw43455_link st;
	uint32_t halted = 0, scans;

	/* in a network and under a scan, with a country and an address of macOS's: both end, once and at
	 * once, and what macOS chose is there again; it joins, not the core */
	managed_bring_up();
	levels_set();
	CHECK(macos_does(1u));
	CHECK(managed_up());
	station_passes(8u);
	CHECK(link_now().rssi_now == -52 && link_now().countries == 1u);
	g.escan_step_us = 500000u;
	CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
	station_passes(2u);
	scans = link_now().scans;
	firmware_halts();
	CHECK(card_stops(3u) == 1u);
	st = link_now();
	CHECK(st.state == DTV_CYW_LINK_REFUSED && st.refusal == DTV_CYW_REFUSED_CARD);
	CHECK(st.scans == scans + 1u && !st.scanning && st.scan_status == 0xffffffffu);
	CHECK(st.rssi_now == 0 && st.end_reason == 0u);
	card_again();
	CHECK(memcmp(g.cur_mac, k_mac, 6) == 0 && g.country[0] == 0u);
	g.escan_step_us = 0u;
	station_passes(1u);
	CHECK(memcmp(g.cur_mac, mine, 6) == 0 && memcmp(link_now().address, mine, 6) == 0);
	CHECK(g.country[0] == 'F' && link_now().countries == 2u);
	station_passes(300u);
	CHECK(link_now().state == DTV_CYW_LINK_REFUSED && link_now().joins == 1u);
	CHECK(link_now().scans == scans + 1u);
	CHECK(managed_up());
	/* what macOS chooses while the card is away counts, not what was before; the radio too */
	g.scenario_dead = true;
	(void)card_stops(3u);
	CHECK(dtv_cyw43455_country(&g_w, "GP") == 0 && dtv_cyw43455_address(&g_w, k_mac) == 0);
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	card_again();
	station_passes(1u);
	CHECK(!link_now().radio_on && g.radio_off && g.country[0] == 'G');
	CHECK(memcmp(g.cur_mac, k_mac, 6) == 0);
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	station_passes(1u);
	CHECK(managed_up());
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* what waits in the slot ends too: a scan, a join */
	for (unsigned i = 0; i < 2u; i++) {
		managed_bring_up();
		station_passes(1u);
		CHECK(macos_does(i == 0u ? 0u : 2u));
		firmware_halts();
		CHECK(card_stops(3u) == 1u);
		st = link_now();
		CHECK(!st.scanning && st.scans == (i == 0u ? 1u : 0u));
		CHECK(st.state == (i == 0u ? DTV_CYW_LINK_IDLE : DTV_CYW_LINK_REFUSED));
		CHECK(st.refusal == (i == 0u ? DTV_CYW_REFUSED_NONE : DTV_CYW_REFUSED_CARD));
		check_out();
		card_again();
		CHECK(managed_up());
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	/* the firmware halts at any of the commands of all that: the pass that asked it ends, nothing
	 * more is asked of it (the fake's word), and the card does all it is asked after */
	for (uint32_t n = 1u;; n++) {
		bool stopped = false;

		managed_bring_up();
		levels_set();
		g_w.quiet = true;
		g.halt_in = n;
		for (unsigned step = 0; step < 6u && !stopped; step++) {
			CHECK(macos_does(step == 5u ? 2u : step));
			for (unsigned i = 0; i < 30u && !stopped; i++) {
				stopped = dtv_cyw43455_service(&g_w) != DTV_CYW43455_OK;
			}
		}
		if (!stopped) {
			CHECK(g.halt_in != 0u);
			CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
			break; /* it did all of it with fewer commands */
		}
		halted++;
		CHECK(g_w.gone && g_w.stats.firmware_halt == 1u);
		st = link_now();
		CHECK(!st.scanning && st.state != DTV_CYW_LINK_UP && st.state != DTV_CYW_LINK_JOINING &&
		      st.state != DTV_CYW_LINK_KEYS && st.state != DTV_CYW_LINK_WAITING);
		card_again();
		CHECK(dtv_cyw43455_power(&g_w, true) == 0);
		station_passes(3u);
		CHECK(managed_up());
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		check_out();
	}
	CHECK(halted > 50u);
}

/* What macOS may ask, in any order: each scan accepted ends once, and nothing that the fake refuses
 * is sent.  Answers whether a scan was accepted. */
static bool macos_asks(uint32_t draw)
{
	static const uint8_t mine[2][6] = {{2, 1, 1, 1, 1, 1}, {2, 2, 2, 2, 2, 2}};
	static const struct dtv_cyw43455_target target = {{0xd8, 0x3a, 0xdd, 0x22, 0x33, 0x40}, 6};
	static const uint16_t two[2] = {0x1006u, 0xd02cu};
	static const struct dtv_cyw43455_name name = {4u, "MMMM"};

	switch (draw % 16u) {
	case 0: case 1:
		return dtv_cyw43455_scan_channels(&g_w, two, draw % 3u) == 0;
	case 2:
		return dtv_cyw43455_scan_names(&g_w, two, draw % 3u, &name, 1u) == 0;
	case 3:
		return dtv_cyw43455_scan_request(&g_w) == 0;
	case 4: case 5: case 6:
		if (g.fw_sup && (draw & 48u) != 0u) { /* by SAE, but one time of four */
			const struct dtv_cyw43455_secret both = {
			    .pmk = k_pmk, .password = g.ap_password, .password_len = 8u, .sae = true};

			(void)dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &both, NULL, 0u);
			return false;
		}
		(void)dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk);
		return false;
	case 7:
		(void)dtv_cyw43455_join_targets(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk, &target, 1u);
		return false;
	case 8: case 9:
		(void)dtv_cyw43455_leave(&g_w);
		return false;
	case 10:
		(void)dtv_cyw43455_power(&g_w, false);
		return false;
	case 11: case 12:
		(void)dtv_cyw43455_power(&g_w, true);
		return false;
	case 13:
		(void)dtv_cyw43455_country(&g_w, (draw & 16u) != 0u ? "FR" : "GP");
		return false;
	default:
		(void)dtv_cyw43455_address(&g_w, mine[(draw >> 4) & 1u]);
		return false;
	}
}

static uint32_t draw_next(uint32_t *seed)
{
	*seed = *seed * 1103515245u + 12345u;
	return *seed >> 8;
}

/* After any of it, the station still does what it is asked. */
static void check_still_good(void)
{
	g.escan_step_us = 0u;
	g.escan_refuse = 0u;
	g.scenario_scan_timeout = false;
	g.iovar_refuse = 0u;
	CHECK(dtv_cyw43455_power(&g_w, true) == 0 && dtv_cyw43455_leave(&g_w) == 0);
	for (unsigned i = 0; i < 200u && (link_now().scanning || i < 3u); i++) station_passes(1u);
	CHECK(link_now().radio_on && link_now().state == DTV_CYW_LINK_IDLE);
	CHECK(managed_up());
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	check_out();
}

static void scenario_macos_any_order(void)
{
	for (uint32_t run = 0; run < 12u; run++) {
		uint32_t seed = run * 7919u + 1u, accepted = 0, restarts = 0;

		managed_bring_up();
		if (run % 4u >= 2u) { /* SAE beside WPA2, whichever comes */
			g.fw_sup = g_w.has_sae = true;
			g.cap = k_cap_sae;
			g.known = " sup_wpa ";
			bss_put(0u, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), 0x1006u, 6u, -45, rsnie_both,
				sizeof(rsnie_both));
			ap_init(k_pmk, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), rsnie_both,
				sizeof(rsnie_both));
			memcpy(g.ap_password, "password", 8u);
			g.ap_password_len = 8u;
		}
		g_w.quiet = true;
		levels_set();
		g.ap_expect_mic_refusal = true; /* a handshake cut short may leave an M1 behind */
		for (unsigned i = 0; i < 1500u; i++) {
			struct dtv_cyw43455_link st;
			uint32_t draw = draw_next(&seed);

			g.escan_step_us = (draw % 5u) * 70000u;
			g.scenario_scan_timeout = draw % 41u == 0u;
			if (draw % 37u == 0u) g.escan_refuse = 0xfffffff0u;
			if (draw % 53u == 0u) g.iovar_refuse = 1u;
			if (draw % 29u == 0u && g.ap_associated) ap_send_deauth();
			/* one run of two on a card that stops now and then, at any command or at none */
			if (run % 2u != 0u && draw % 101u == 0u) g.halt_in = 1u + draw % 13u;
			if (run % 2u != 0u && draw % 211u == 0u) firmware_halts();
			if (draw % 4u == 0u) accepted += macos_asks(draw_next(&seed)) ? 1u : 0u;
			if (dtv_cyw43455_service(&g_w) != DTV_CYW43455_OK) {
				CHECK(run % 2u != 0u && !g_w.associated);
				g.halt_in = g.iovar_refuse = 0u; /* the bring-up is not refused */
				g_w.restarts = 0u;		 /* as many as it takes */
				CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
				restarts++;
			}
			st = link_now();
			CHECK(accepted - st.scans <= 1u && st.scanning == (accepted != st.scans));
			CHECK(st.radio_on == !g.radio_off && memcmp(st.address, g.cur_mac, 6) == 0);
			CHECK(st.state != DTV_CYW_LINK_UP || g_w.associated);
			CHECK(st.rejoins == 0u);
		}
		CHECK(accepted > 20u && link_now().joins > 5u);
		CHECK(run % 2u == 0u ? restarts == 0u : restarts > 10u);
		CHECK(run % 4u >= 2u ? g.ap_sae_joins > 2u && g.ap_m2_received > 0u : g.ap_sae_joins == 0u);
		g.halt_in = 0u;
		check_still_good();
	}
}

/* The same from another thread, as the shell does: it sees each scan that it asked for end, once. */
static uint32_t macos_scans;
static bool macos_torn;

static void *macos_thread(void *arg)
{
	uint32_t seed = 4242u, accepted = 0;

	(void)arg;
	while (!__atomic_load_n(&others_stop, __ATOMIC_RELAXED)) {
		struct dtv_cyw43455_link st;

		(void)dtv_cyw43455_link_state(&g_w, &st);
		if (accepted - st.scans > 1u || st.scanning != (accepted != st.scans)) {
			__atomic_store_n(&macos_torn, true, __ATOMIC_RELAXED);
		}
		accepted += macos_asks(draw_next(&seed)) ? 1u : 0u;
		__atomic_store_n(&macos_scans, accepted, __ATOMIC_RELAXED);
		usleep(50);
	}
	return NULL;
}

static void scenario_macos_threads(void)
{
	pthread_t t;

	managed_bring_up();
	g_w.quiet = true;
	levels_set();
	g.ap_expect_mic_refusal = true;
	g.escan_step_us = 20000u;
	__atomic_store_n(&others_stop, false, __ATOMIC_RELAXED);
	__atomic_store_n(&macos_scans, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&macos_torn, false, __ATOMIC_RELAXED);
	CHECK(pthread_create(&t, NULL, macos_thread, NULL) == 0);
	for (unsigned round = 0; round < 40u; round++) {
		station_passes(2000u);
		if (link_now().joins > 5u && link_now().scans > 10u) break;
	}
	__atomic_store_n(&others_stop, true, __ATOMIC_RELAXED);
	pthread_join(t, NULL);
	CHECK(!__atomic_load_n(&macos_torn, __ATOMIC_RELAXED));
	CHECK(link_now().joins > 5u && link_now().scans > 10u);
	g.escan_step_us = 0u;
	CHECK(dtv_cyw43455_power(&g_w, true) == 0 && dtv_cyw43455_leave(&g_w) == 0);
	for (unsigned i = 0; i < 200u && (link_now().scanning || i < 3u); i++) station_passes(1u);
	CHECK(link_now().scans == __atomic_load_n(&macos_scans, __ATOMIC_RELAXED));
	check_still_good();
}

/* ---- WPA3 by the firmware -------------------------------------------------------------------- */

static const uint8_t k_password[] = "correct horse battery staple, sixty-three bytes of it: 12345678";
#define PASSWORD_LEN 63u

/* The secrets that a join may come with. */
static struct dtv_cyw43455_secret secret_of(bool pmk, const uint8_t *password, uint32_t len)
{
	struct dtv_cyw43455_secret secret = {.pmk = pmk ? k_pmk : NULL,
					     .password = password,
					     .password_len = len,
					     .sae = password != NULL};

	return secret;
}

static int sae_ask(bool pmk, const uint8_t *password, uint32_t len)
{
	struct dtv_cyw43455_secret secret = secret_of(pmk, password, len);

	return dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &secret, NULL, 0u);
}

/* The access point's RSN element: those key managements of 00-0F-AC, those capabilities. */
static uint32_t sae_beacon(uint8_t *ie, const char *akms, uint8_t caps, bool bip)
{
	static const uint8_t head[] = {48, 0, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4};
	uint32_t at = sizeof(head), count = (uint32_t)strlen(akms);

	memcpy(ie, head, sizeof(head));
	ie[at++] = (uint8_t)count;
	ie[at++] = 0u;
	for (uint32_t i = 0; i < count; i++) {
		memcpy(ie + at, head + 4, 3u);
		ie[at + 3u] = (uint8_t)(akms[i] - '0');
		at += 4u;
	}
	ie[at++] = caps;
	ie[at++] = 0u;
	if (bip) {
		ie[at++] = 0u;
		ie[at++] = 0u;
		memcpy(ie + at, head + 4, 3u);
		ie[at + 3u] = 6u;
		at += 4u;
	}
	ie[1] = (uint8_t)(at - 2u);
	return at;
}

/* The core up beside an access point that takes "8" (WPA3 alone), "28" (both) or "2", with a firmware
 * that does SAE or not. */
static void sae_bring_up(bool firmware, bool managed, const char *akms, uint8_t caps, bool bip)
{
	uint8_t ie[64];
	uint32_t len = sae_beacon(ie, akms, caps, bip);

	fake_reset();
	bss_put(0u, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), 0x1006u, 6u, -45, ie, len);
	if (firmware) {
		g.fw_sup = true;
		g.cap = k_cap_sae;
		g.known = " sup_wpa ";
	}
	for (unsigned i = 0; i < 32u; i++) k_pmk[i] = (uint8_t)(i * 5u + 1u);
	core_init();
	g_w.managed = managed;
	g.scan_lists = managed;
	if (managed) {
		CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
		CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
		g.in_startup = false;
		CHECK(dtv_cyw43455_scan_channels(&g_w, NULL, 0u) == 0);
		scan_ends(0u, 50u);
	} else {
		bring_up(NULL);
	}
	ap_init(k_pmk, k_ap_bssid, k_ap_ssid, sizeof(k_ap_ssid), ie, len);
	memcpy(g.ap_password, k_password, PASSWORD_LEN);
	g.ap_password_len = PASSWORD_LEN;
	g.ap_mfpr = (caps & 0x40u) != 0u;
	g.ap_bip = bip;
	CHECK(dtv_cyw43455_has_sae(&g_w) == firmware);
}

/* How often a part of the password is in some bytes: eight in a row of it. */
static uint32_t password_in(const void *bytes, size_t len)
{
	const uint8_t *p = bytes;
	uint32_t n = 0;

	for (size_t i = 0; i + 8u <= len; i++) {
		for (uint32_t from = 0; from + 8u <= PASSWORD_LEN; from += 8u) {
			n += memcmp(p + i, k_password + from, 8u) == 0 ? 1u : 0u;
		}
	}
	return n;
}

/* The buffers and the log never keep it. */
static void password_unseen(void)
{
	CHECK(password_in(buf_rx, sizeof(buf_rx)) == 0u && password_in(buf_tx, sizeof(buf_tx)) == 0u);
	CHECK(password_in(buf_glom, sizeof(buf_glom)) == 0u);
	CHECK(password_in(buf_chunk, sizeof(buf_chunk)) == 0u);
	CHECK(password_in(buf_data, sizeof(buf_data)) == 0u);
	CHECK(password_in(g.log_text, strlen(g.log_text)) == 0u && !log_has("NNNN"));
}

/* And once the network is given up, nothing of ours does, nor the firmware. */
static void password_gone(void)
{
	password_unseen();
	CHECK(password_in(&g_w, sizeof(g_w)) == 0u);
	CHECK(g.sae_password_len == 0u && password_in(g.sae_password, sizeof(g.sae_password)) == 0u);
	check_out();
}

static bool sae_up(bool pmk)
{
	CHECK(sae_ask(pmk, k_password, PASSWORD_LEN) == 0);
	CHECK(link_now().state == DTV_CYW_LINK_JOINING);
	return station_until(DTV_CYW_LINK_UP, 100u);
}

/* What the firmware's words, or its answers in their place, let us do. */
static void scenario_sae_capability(void)
{
#define SAE_NAMES "sae_pmk_expiry_timeout sae_password "
	static const struct {
		const char *cap, *known;
		bool want;
		const char *asked;
	} t[] = {
		{k_cap_plain, NULL, false, "sup_wpa "},			 /* 7.45.265: one question */
		{k_cap_sae, " sup_wpa ", true, "sup_wpa "},		 /* 7.45.234 */
		{k_cap_sae, NULL, false, "sup_wpa "},			 /* SAE for another's supplicant */
		{k_cap_plain, " sup_wpa ", false, "sup_wpa " SAE_NAMES}, /* a supplicant, no SAE */
		/* the three words, none to ask for */
		{"mfp idsup sae", NULL, true, ""},
		{"sae idsup\n", NULL, false, "mfp "},
		{"sae idsup\n", " mfp ", true, "mfp "},
		/* no word at all: each by its iovar; the last answers that four bytes are too few */
		{"", " sup_wpa mfp sae_pmk_expiry_timeout ", true, "sup_wpa mfp sae_pmk_expiry_timeout "},
		{"ap sta", " sup_wpa mfp sae_password ", true, "sup_wpa mfp " SAE_NAMES},
		{NULL, " sup_wpa mfp sae_password ", true, "sup_wpa mfp " SAE_NAMES},
		{NULL, " sup_wpa mfp ", false, "sup_wpa mfp " SAE_NAMES},
		{NULL, NULL, false, "sup_wpa "},
		/* words that are others' */
		{"mfpx idsup2 sae_ext xsae saes sa ", NULL, false, "sup_wpa "},
		{"idsup mfp sae_ext xsae saes sa ", NULL, false, SAE_NAMES},
	};
#undef SAE_NAMES

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		fake_reset();
		g.cap = t[i].cap;
		g.known = t[i].known;
		core_init();
		bring_up(NULL);
		station_passes(20u);
		CHECK(dtv_cyw43455_has_sae(&g_w) == t[i].want);
		CHECK(g.cap_reads == 1u && strcmp(g.asked, t[i].asked) == 0);
		CHECK(log_count("WPA3 (SAE) by the firmware: ") == 1u);
		CHECK(log_count(t[i].want ? "firmware: yes" : "firmware: no") == 1u);
		if (dtv_cyw43455_has_sae(&g_w) != t[i].want || strcmp(g.asked, t[i].asked) != 0) {
			printf("    firmware %u: asked %s\n", i, g.asked);
		}
		CHECK(log_count("the firmware's words: ") == 1u);
		if (t[i].cap == k_cap_sae) CHECK(log_count(k_cap_sae) == 1u); /* whole, on one line */
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}
	CHECK(!dtv_cyw43455_has_sae(NULL));

	/* words that end where the answer does, each in as many bytes as it has */
	for (uint32_t len = 0; len <= 8u; len++) {
		uint8_t *words = malloc(len != 0u ? len : 1u);

		CHECK(words != NULL);
		memcpy(words, "xs sae q", len);
		CHECK(cap_has(words, len, "sae") == (len >= 6u));
		CHECK(cap_has(words, len, "xs") == (len >= 2u));
		CHECK(cap_has(words, len, "q") == (len >= 8u));
		free(words);
	}
}

/* The commands of a WPA2 join, as the core sent them before it knew of SAE (recorded then), with,
 * since Pectin's commit dbb7979, the request's element read before the first M2. */
#define TRACE_JOIN                                                                                 \
	"join=0d0000004e4e4e4e4e4e4e4e4e4e4e4e4e00000000000000000000000000000000000000ff000000"     \
	"0300000096000000fa000000ffffffffd83add2233400000010000000610 "
#define TRACE_RSN_READ "?assoc_info ?assoc_req_ies "
static const char k_wpa2_trace[] =
	"!2=00000000 ?event_msgs allmulti=01000000 event_msgs=e9100100000000002000000000000000 "
	"!20=01000000 mpc=00000000 roam_off=01000000 "
	"wpaie=30140100000fac040100000fac040100000fac020000 auth=00000000 wsec=04000000 "
	"mfp=00000000 wpa_auth=80000000 " TRACE_JOIN TRACE_RSN_READ
	"wsec_key=00 wsec_key=01 ?!85 ";
static const char k_leave_trace[] = "!52 wsec_key=00 wsec_key=01 ";
/* Those of an SAE one: the event 46 is asked for, the values are others, the password is last. */
#define TRACE_SAE_BY(ie, mfp, password)                                                            \
	"sup_wpa=01000000 !2=00000000 ?event_msgs allmulti=01000000 "                              \
	"event_msgs=e9100100004000002000000000000000 !20=01000000 mpc=00000000 roam_off=01000000 " \
	"wpaie=" ie " auth=03000000 wsec=04000000 mfp=" mfp " wpa_auth=00000400 " password " "     \
	TRACE_JOIN "?!85 "
#define TRACE_SAE(ie, mfp) TRACE_SAE_BY(ie, mfp, "sae_password=3f00")
#define RSN_SAE "0100000fac040100000fac040100000fac08c000"

static void trace_is(const char *want)
{
	CHECK(strcmp(g.trace, want) == 0);
	if (strcmp(g.trace, want) != 0) {
		printf("    the commands: %s\n    expected:     %s\n", g.trace, want);
	}
	g.trace[0] = '\0';
}

static void scenario_sae_join(void)
{
	static const struct {
		const char *akms;
		uint8_t caps;
		bool bip;
		const char *trace;
	} t[] = {
		{"8", 0xc0u, true, TRACE_SAE("301a" RSN_SAE "0000000fac06", "02000000")},
		{"8", 0xc0u, false, TRACE_SAE("3014" RSN_SAE, "02000000")},
		{"28", 0x80u, true, TRACE_SAE("301a" RSN_SAE "0000000fac06", "01000000")},
		{"28", 0x80u, false, TRACE_SAE("3014" RSN_SAE, "01000000")},
	};
	uint8_t frame[60] = {[12] = 0x08}, eapol[120] = {[12] = 0x88, [13] = 0x8e}, f[DTV_CYW_BUF_RX];
	uint8_t got[DTV_CYW_DATA_MAX];
	char want[sizeof(g.trace)];
	const uint8_t *element;
	struct dtv_cyw43455_secret secret;
	struct dtv_cyw43455_link st;
	uint32_t len = 0;

	/* WPA2, with either firmware: the very commands of before, join after join */
	for (unsigned i = 0; i < 2u; i++) {
		sae_bring_up(i != 0u, false, i == 0u ? "2" : "28", i == 0u ? 0u : 0x80u, false);
		g.tracing = true;
		CHECK(station_up() && !link_now().sae);
		trace_is(k_wpa2_trace);
		CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
		trace_is(k_leave_trace);
		CHECK(station_up());
		trace_is(k_wpa2_trace);
		CHECK(log_count("join asked: WPA2, channel 6, -45 dBm") == 2u);
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		sae_bring_up(true, false, t[i].akms, t[i].caps, t[i].bip);
		g.tracing = true;
		CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
		CHECK(link_now().state == DTV_CYW_LINK_JOINING);
		/* associated, and no key yet: the port is closed both ways */
		CHECK(station_until(DTV_CYW_LINK_KEYS, 20u));
		CHECK(link_now().sae && !g_w.associated && !dtv_wpa2_armed(&g_w.wpa2));
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
		queue_push(f, data_frame(f, 1));
		station_passes(1u);
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
		CHECK(station_until(DTV_CYW_LINK_UP, 20u));
		trace_is(t[i].trace);
		CHECK(g.sae_password_len == PASSWORD_LEN);
		CHECK(memcmp(g.sae_password, k_password, PASSWORD_LEN) == 0);
		st = link_now();
		CHECK(st.sae && st.refusal == DTV_CYW_REFUSED_NONE && st.joins == 1u && st.channel == 6u);
		CHECK(g.ap_sae_joins == 1u && memcmp(st.bssid, k_ap_bssid, 6) == 0);
		CHECK(log_count("join asked: WPA3 (SAE), channel 6, -45 dBm") == 1u);
		CHECK(log_count("the firmware has the password, by sae_password") == 1u);
		element = dtv_cyw43455_rsn_element(&g_w, &len);
		CHECK(len == g.ap_wpaie_len && memcmp(element, g.ap_wpaie, len) == 0);
		/* the M1 that came up had no answer (the fake's word), and is nobody's frame */
		CHECK(st.eapol_received == 0u && st.eapol_sent == 0u && st.data_blocked_rx == 2u);
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_EBUSY);
		/* one of the caller's is refused for good: held, it would stop those behind it */
		CHECK(dtv_cyw43455_send_data(&g_w, eapol, sizeof(eapol)) == DTV_CYW43455_EINVAL);
		CHECK(link_now().state == DTV_CYW_LINK_UP && g_w.data_blocked_tx == 2u);
		CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_OK);
		queue_push(f, data_frame(f, 7));
		station_passes(1u);
		CHECK(dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_OK);
		CHECK(got[14] == 7u);
		/* the password is kept once, for a join again, and nowhere else */
		password_unseen();
		CHECK(password_in(&g_w, sizeof(g_w)) == password_in(k_password, PASSWORD_LEN));

		/* a leave: the firmware forgets it too */
		CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
		trace_is("!52 sae_password=0000 ");
		CHECK(!link_now().sae && g.ap_disassoc == 1u);
		password_gone();
		element = dtv_cyw43455_rsn_element(&g_w, &len);
		CHECK(len == sizeof(k_rsn_ie) && memcmp(element, k_rsn_ie, len) == 0);

		/* again, then straight to WPA2 where it is taken: the firmware's supplicant goes off
		 * first, once, and the rest is WPA2's */
		CHECK(sae_up(false));
		trace_is(t[i].trace);
		if (strcmp(t[i].akms, "28") == 0) {
			CHECK(station_up() && !link_now().sae && g.ap_handshake_done);
			snprintf(want, sizeof(want), "!52 sae_password=0000 sup_wpa=00000000 %s",
				 k_wpa2_trace);
			trace_is(want);
			CHECK(password_in(&g_w, sizeof(g_w)) == 0u && g.sae_password_len == 0u);
			password_unseen();
			CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
			trace_is(k_leave_trace);
			CHECK(station_up());
			trace_is(k_wpa2_trace);
		}
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		password_gone();
	}

	/* protected frames that the caller requires, and the beacon does not */
	sae_bring_up(true, false, "28", 0x80u, false);
	g.ap_mfpr = true; /* so the fake expects them */
	g.tracing = true;
	secret = secret_of(true, k_password, PASSWORD_LEN);
	secret.frames_required = true;
	CHECK(dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &secret, NULL, 0u) == 0);
	CHECK(station_until(DTV_CYW_LINK_UP, 100u) && link_now().sae);
	trace_is(TRACE_SAE("3014" RSN_SAE, "02000000"));
	g.ap_mfpr = false; /* and the next join does not inherit it */
	CHECK(sae_up(true));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* a firmware that refuses "sae_password": Apple's command in its place, both ways */
	sae_bring_up(true, false, "28", 0x80u, false);
	g.set_refuse = "sae_password";
	g.tracing = true;
	CHECK(sae_up(false) && link_now().sae && g.password_by == DTV_CYW_WLC_SET_WSEC_PMK);
	trace_is(TRACE_SAE_BY("3014" RSN_SAE, "01000000", "sae_password=3f00 !268=3f000100"));
	CHECK(log_count("the firmware has the password, by WLC_SET_WSEC_PMK") == 1u);
	password_unseen();
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
	trace_is("!52 !268=00000000 ");
	password_gone();
	CHECK(sae_up(false) && station_up() && !link_now().sae);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	password_gone();
}

/* Which of the two a network is joined by, and why not. */
static void scenario_sae_choice(void)
{
	static const struct {
		bool firmware;
		const char *akms;
		uint8_t caps;
		bool pmk, password, wished;
		bool sae; /* else WPA2 */
		enum dtv_cyw43455_refusal want;
	} t[] = {
		/* both kinds in one network: WPA3 with a password, WPA2 with a PMK alone */
		{true, "28", 0x80u, true, true, true, true, DTV_CYW_REFUSED_NONE},
		{true, "82", 0x80u, true, true, true, true, DTV_CYW_REFUSED_NONE},
		{true, "28", 0x80u, true, false, false, false, DTV_CYW_REFUSED_NONE},
		{true, "28", 0x80u, true, true, false, false, DTV_CYW_REFUSED_NONE}, /* not wished */
		{true, "28", 0xc0u, true, true, true, true, DTV_CYW_REFUSED_NONE},
		{true, "28", 0xc0u, true, false, false, false, DTV_CYW_REFUSED_WPA3},
		{false, "28", 0x80u, true, true, true, false, DTV_CYW_REFUSED_NONE},
		{false, "28", 0x80u, false, true, true, false, DTV_CYW_REFUSED_NO_KEY},
		/* WPA3 alone: as today without SAE in the firmware, or without a password */
		{false, "8", 0xc0u, true, false, false, false, DTV_CYW_REFUSED_WPA3},
		{false, "8", 0xc0u, true, true, true, false, DTV_CYW_REFUSED_WPA3},
		{true, "8", 0xc0u, true, false, false, false, DTV_CYW_REFUSED_WPA3},
		{true, "8", 0xc0u, false, true, true, true, DTV_CYW_REFUSED_NONE},
		/* WPA2 alone, and beside it the PSK with SHA-256, which macOS prefers and we do not do */
		{true, "2", 0u, true, true, true, false, DTV_CYW_REFUSED_NONE},
		{true, "26", 0x80u, true, false, false, false, DTV_CYW_REFUSED_NONE},
		{true, "2", 0u, false, true, true, false, DTV_CYW_REFUSED_NO_KEY},
	};
	static const uint8_t other[6] = {2, 0, 0, 0, 0, 7};
	uint8_t ie[64];
	uint32_t len;

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		struct dtv_cyw43455_secret secret;

		sae_bring_up(t[i].firmware, false, t[i].akms, t[i].caps, false);
		secret = secret_of(t[i].pmk, t[i].password ? k_password : NULL,
				   t[i].password ? PASSWORD_LEN : 0u);
		secret.sae = t[i].wished;
		CHECK(dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &secret, NULL, 0u) == 0);
		if (t[i].want == DTV_CYW_REFUSED_NONE) {
			CHECK(station_until(DTV_CYW_LINK_UP, 100u));
			CHECK(link_now().sae == t[i].sae && g.ap_sae_joins == (t[i].sae ? 1u : 0u));
			CHECK(t[i].wished || password_in(&g_w, sizeof(g_w)) == 0u); /* not even looked at */
		} else {
			CHECK(station_until(DTV_CYW_LINK_REFUSED, 10u));
			CHECK(link_now().refusal == t[i].want && g.ap_join_cmds == 0u && g.sup_wpa == 0u);
			/* WPA3 is named when it is the obstacle, and only then */
			CHECK(log_count("nor a WPA3") == (t[i].want == DTV_CYW_REFUSED_WPA3 ? 1u : 0u));
			CHECK(log_count("no PMK was given") ==
			      (t[i].want == DTV_CYW_REFUSED_NO_KEY ? 1u : 0u));
			password_gone();
		}
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		password_gone();
	}

	/* two access points of one name, as some boxes have: the louder is WPA2's, the other WPA3's.  A
	 * password alone goes to the second; a PMK alone, or both, to the louder */
	for (unsigned i = 0; i < 3u; i++) {
		sae_bring_up(true, false, "2", 0u, false);
		len = sae_beacon(ie, "8", 0xc0u, false);
		bss_put(3u, other, k_ap_ssid, sizeof(k_ap_ssid), 0x1006u, 6u, -60, ie, len);
		station_passes(400u);
		CHECK(g_w.bss_count == 4u);
		if (i == 0u) {
			ap_move(other, 0x1006u);
			g.ap_mfpr = true;
		}
		CHECK(sae_ask(i != 0u, i != 1u ? k_password : NULL, i != 1u ? PASSWORD_LEN : 0u) == 0);
		CHECK(station_until(DTV_CYW_LINK_UP, 100u));
		CHECK(link_now().sae == (i == 0u) && link_now().rssi == (i == 0u ? -60 : -45));
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		password_gone();
	}
}

/* The next `joins` joins by SAE bring these events, and none when there is none. */
static void sae_script(uint32_t joins, const struct fake_step *steps, uint32_t count)
{
	memset(g.script, 0, sizeof(g.script));
	for (uint32_t i = 0; i < count; i++) g.script[i] = steps[i];
	g.script_steps = count;
	g.script_joins = joins;
}

static void scenario_sae_refused(void)
{
#define AUTH(status, reason) {DTV_CYW_EVENT_AUTH, status, reason, 0u, 20u}
#define ASSOC(status, reason) {DTV_CYW_EVENT_ASSOC, status, reason, 0u, 25u}
#define NAME(status) {DTV_CYW_EVENT_SET_SSID, status, 0u, 0u, 30u}
#define SUP(status, reason, ms) {DTV_CYW_EVENT_PSK_SUP, status, reason, 0u, ms}
#define END(type, reason, ms) {type, 0u, reason, 0u, ms}
	static const struct {
		uint32_t joins; /* how many follow the script; the next ones are good */
		struct fake_step steps[5];
		uint32_t count;
		enum dtv_cyw43455_refusal want; /* NONE: the link comes up */
		uint32_t tries;
		uint16_t said; /* the access point's status code */
		uint32_t least_ms, most_ms;
	} t[] = {
		/* the password: 15 says it, and it is not tried again; 1 may be anything, and is.  When
		 * SET_SSID does not come behind it, the time ends the join, and the reason stays */
		{9u, {AUTH(1u, 15u), NAME(1u)}, 2u, DTV_CYW_REFUSED_MIC, 1u, 15u, 0u, 1000u},
		{9u, {AUTH(1u, 1u), NAME(1u)}, 2u, DTV_CYW_REFUSED_MIC, 3u, 1u, 0u, 2000u},
		{1u, {AUTH(1u, 1u), NAME(1u)}, 2u, DTV_CYW_REFUSED_NONE, 2u, 0u, 0u, 2000u},
		{9u, {AUTH(1u, 15u)}, 1u, DTV_CYW_REFUSED_MIC, 1u, 15u, 5900u, 6500u},
		/* nobody answers: said by the firmware, or by its silence */
		{9u, {AUTH(2u, 0u), NAME(2u)}, 2u, DTV_CYW_REFUSED_TIMEOUT, 3u, 0u, 0u, 2000u},
		{9u, {AUTH(5u, 0u), NAME(5u)}, 2u, DTV_CYW_REFUSED_TIMEOUT, 3u, 0u, 0u, 2000u},
		{9u, {AUTH(0u, 0u), ASSOC(2u, 0u), NAME(1u)}, 3u, DTV_CYW_REFUSED_TIMEOUT, 3u, 0u, 0u, 2000u},
		{9u, {{0u}}, 0u, DTV_CYW_REFUSED_TIMEOUT, 1u, 0u, 5900u, 6500u},
		{2u, {AUTH(2u, 0u), NAME(2u)}, 2u, DTV_CYW_REFUSED_NONE, 3u, 0u, 0u, 2000u},
		/* it answers no, for something else: too many stations, a key management, nothing said.  A
		 * 15 is about the password in AUTH alone, and there as the access point's answer */
		{9u, {AUTH(1u, 17u), NAME(1u)}, 2u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 17u, 0u, 2000u},
		{9u, {AUTH(0u, 0u), ASSOC(1u, 43u), NAME(1u)}, 3u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 43u, 0u, 2000u},
		{9u, {ASSOC(1u, 15u), NAME(1u)}, 2u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 15u, 0u, 2000u},
		{9u, {AUTH(6u, 15u), NAME(1u)}, 2u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 0u, 0u, 2000u},
		{9u, {NAME(3u)}, 1u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 0u, 0u, 2000u},
		/* stopped on purpose: no other try, as in WPA2 */
		{9u, {NAME(4u)}, 1u, DTV_CYW_REFUSED_ASSOCIATION, 1u, 0u, 0u, 1000u},
		/* a refused password, then silence: the password is still the reason; not when the access
		 * point took it meanwhile */
		{9u, {AUTH(1u, 1u), AUTH(2u, 0u), NAME(2u)}, 3u, DTV_CYW_REFUSED_MIC, 3u, 0u, 0u, 2000u},
		{9u, {AUTH(1u, 1u), AUTH(0u, 0u), NAME(1u)}, 3u, DTV_CYW_REFUSED_ASSOCIATION, 3u, 0u, 0u, 2000u},
		/* associated: the keys do not come, or the firmware says why */
		{9u, {NAME(0u)}, 1u, DTV_CYW_REFUSED_TIMEOUT, 1u, 0u, 4900u, 5500u},
		{9u, {NAME(0u), SUP(8u, 15u, 900u)}, 2u, DTV_CYW_REFUSED_TIMEOUT, 1u, 0u, 800u, 1500u},
		{9u, {NAME(0u), SUP(7u, 0u, 900u)}, 2u, DTV_CYW_REFUSED_TIMEOUT, 1u, 0u, 800u, 1500u},
		{9u, {NAME(0u), SUP(8u, 7u, 60u)}, 2u, DTV_CYW_REFUSED_RSN_MISMATCH, 1u, 0u, 0u, 1000u},
		{9u, {NAME(0u), SUP(0u, 14u, 60u)}, 2u, DTV_CYW_REFUSED_DEAUTH, 1u, 0u, 0u, 1000u},
		{9u, {NAME(0u), SUP(5u, 1u, 60u)}, 2u, DTV_CYW_REFUSED_ASSOCIATION, 1u, 0u, 0u, 1000u},
		{9u, {NAME(0u), END(DTV_CYW_EVENT_DEAUTH_IND, 2u, 60u)}, 2u, DTV_CYW_REFUSED_DEAUTH, 1u, 0u, 0u, 1000u},
		{9u, {NAME(0u), END(DTV_CYW_EVENT_LINK, 2u, 60u)}, 2u, DTV_CYW_REFUSED_DEAUTH, 1u, 0u, 0u, 1000u},
		/* the keys said before the association: kept for it; not when they were taken back */
		{9u, {SUP(6u, 0u, 20u), NAME(0u)}, 2u, DTV_CYW_REFUSED_NONE, 1u, 0u, 0u, 1000u},
		{9u, {SUP(6u, 0u, 20u), SUP(8u, 15u, 25u), NAME(0u)}, 3u, DTV_CYW_REFUSED_TIMEOUT, 1u, 0u, 4900u, 5500u},
		/* the end of the association before, late: it is not this one's */
		{9u, {SUP(0u, 14u, 5u), END(DTV_CYW_EVENT_LINK, 2u, 5u), NAME(0u), SUP(6u, 0u, 300u)}, 4u,
		 DTV_CYW_REFUSED_NONE, 1u, 0u, 0u, 1000u},
	};
	static const struct fake_step keyed_and_lost[] = {SUP(6u, 0u, 20u), NAME(1u)};
	static const struct fake_step no_keys[] = {NAME(0u)};
#undef AUTH
#undef ASSOC
#undef NAME
#undef SUP
#undef END
	static const char *const refused[] = {"sup_wpa", "wpaie", "auth", "wsec", "mfp", "wpa_auth", "sae_password"};
	uint8_t wrong[PASSWORD_LEN];
	uint64_t t0;

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		unsigned before = failures;
		struct dtv_cyw43455_link st;
		uint64_t ms;

		sae_bring_up(true, false, "8", 0xc0u, false);
		sae_script(t[i].joins, t[i].steps, t[i].count);
		CHECK(sae_ask(true, k_password, PASSWORD_LEN) == 0);
		station_passes(1u); /* the join is asked in it */
		t0 = g.now;
		CHECK(station_until(t[i].want == DTV_CYW_REFUSED_NONE ? DTV_CYW_LINK_UP : DTV_CYW_LINK_REFUSED,
				    200u));
		ms = (g.now - t0) / 1000u;
		st = link_now();
		CHECK(st.refusal == t[i].want && st.rejoins == 0u && st.end_status == t[i].said);
		CHECK(g.ap_join_cmds == t[i].tries && ms >= t[i].least_ms && ms <= t[i].most_ms);
		if (failures != before) {
			printf("    script %u: state %d, refusal %d, status %u, %u tries, %llu ms\n", i, st.state,
			       st.refusal, st.end_status, g.ap_join_cmds, (unsigned long long)ms);
		}
		if (t[i].want == DTV_CYW_REFUSED_NONE) {
			CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
		}
		password_gone();
		/* and the right join after it, which forgets why */
		g.script_joins = 0u;
		CHECK(sae_up(false) && link_now().end_status == 0u);
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		password_gone();
	}

	/* what one try was told of its keys is not the next one's */
	sae_bring_up(true, false, "8", 0xc0u, false);
	sae_script(1u, keyed_and_lost, 2u);
	CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
	for (unsigned i = 0; i < 20u && g.ap_join_cmds < 1u; i++) station_passes(1u);
	sae_script(1u, no_keys, 1u);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 200u) && g.ap_join_cmds == 2u);
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TIMEOUT);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* a wrong password, to an access point that judges it: told at once, and not kept */
	sae_bring_up(true, false, "28", 0x80u, true);
	memcpy(wrong, k_password, sizeof(wrong));
	wrong[PASSWORD_LEN - 1u] ^= 1u;
	CHECK(sae_ask(true, wrong, sizeof(wrong)) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 10u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_MIC && g.ap_join_cmds == 1u && g.ap_sae_joins == 0u);
	password_gone();
	/* the PMK does not take its place behind our back; asked for, it does */
	station_passes(50u);
	CHECK(link_now().state == DTV_CYW_LINK_REFUSED && g.ap_m1_sent == 0u);
	CHECK(link_now().end_status == 15u);
	CHECK(station_up() && !link_now().sae && link_now().end_status == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* a firmware that refuses one of the settings, and both ways to take the password for the last: no
	 * join is asked, and nothing stays */
	for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		sae_bring_up(true, false, "28", 0x80u, false);
		g.set_refuse = refused[i];
		g.pmk_refuse = true;
		CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 10u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_FIRMWARE && g.ap_join_cmds == 0u);
		CHECK(log_count("the firmware has the password") == 0u);
		password_gone();
		g.set_refuse = NULL;
		CHECK(station_up() && !link_now().sae); /* its supplicant is off again (the fake's word) */
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}
	/* one that does not switch its supplicant off: no WPA2 join beside it */
	sae_bring_up(true, false, "28", 0x80u, false);
	CHECK(sae_up(false));
	g.set_refuse = "sup_wpa";
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 10u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_FIRMWARE && g.ap_join_cmds == 1u);
	g.set_refuse = NULL;
	CHECK(station_up());
	/* one that keeps the password: said, and ours are wiped all the same */
	CHECK(sae_up(false));
	g.set_refuse = "sae_password";
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
	CHECK(log_count("the firmware did not give the password back") == 1u);
	CHECK(password_in(&g_w, sizeof(g_w)) == 0u);
	password_unseen();
	check_out();
	g.set_refuse = NULL;
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* An event of the firmware's supplicant, now. */
static void sup_says(uint32_t status, uint32_t reason)
{
	uint8_t frame[DTV_CYW_BUF_RX];

	queue_push(frame, ap_event_frame(frame, DTV_CYW_EVENT_PSK_SUP, status, reason, 0u));
}

static void scenario_sae_again(void)
{
	struct dtv_cyw43455_link st;
	uint8_t frame[60] = {[12] = 0x08};
	uint32_t halted = 0;

	/* new keys, then a supplicant that stops, in a link that is up: its end is another event */
	sae_bring_up(true, false, "8", 0xc0u, true);
	CHECK(sae_up(false));
	sup_says(6u, 0u);
	sup_says(10u, 11u);
	station_passes(80u);
	CHECK(link_now().state == DTV_CYW_LINK_UP && link_now().joins == 1u);
	/* the link lost: joined again with the password that was kept, given again */
	ap_send_deauth();
	ap_send_link_down();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_DEAUTH && !g_w.associated);
	CHECK(dtv_cyw43455_send_data(&g_w, frame, sizeof(frame)) == DTV_CYW43455_EBUSY);
	password_unseen();
	CHECK(station_until(DTV_CYW_LINK_UP, 100u));
	CHECK(link_now().sae && link_now().rejoins == 1u && g.sae_password_sets == 2u);
	/* gone for good: three tries, then nothing of it is kept */
	sae_script(9u, NULL, 0u);
	ap_send_link_down();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 2000u));
	CHECK(link_now().refusal == DTV_CYW_REFUSED_TIMEOUT && link_now().joins == 4u);
	password_gone();
	g.script_joins = 0u;
	/* a leave while it waits */
	CHECK(sae_up(false));
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_WAITING, 20u));
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 3u));
	password_gone();

	/* the card halts, or stops answering: started again, it is told all of it again */
	CHECK(sae_up(false));
	for (unsigned i = 0; i < 2u; i++) {
		uint32_t sets = g.sae_password_sets;

		if (i == 0u) {
			firmware_halts();
		} else {
			g.selected = false;
		}
		CHECK(card_stops(3u) == 1u);
		st = link_now();
		CHECK(st.state == DTV_CYW_LINK_WAITING && st.refusal == DTV_CYW_REFUSED_CARD);
		password_unseen();
		card_again();
		CHECK(dtv_cyw43455_has_sae(&g_w) && g.sup_wpa == 0u && g.sae_password_len == 0u);
		CHECK(g.cap_reads == i + 2u);
		CHECK(station_until(DTV_CYW_LINK_UP, 100u));
		CHECK(link_now().sae && g.sae_password_sets == sets + 1u);
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	password_gone();

	/* WPA2 on a card started again after SAE is WPA2 on a card that never heard of the other */
	sae_bring_up(true, false, "28", 0x80u, false);
	CHECK(sae_up(false));
	firmware_halts();
	(void)card_stops(3u);
	card_again();
	g.tracing = true;
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 3u));
	trace_is(""); /* it is in no network and holds no password: nothing to ask of it */
	password_gone();
	CHECK(station_up());
	trace_is(k_wpa2_trace);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* a card that does not come back: nothing is asked of it, and nothing stays */
	sae_bring_up(true, false, "8", 0xc0u, false);
	CHECK(sae_up(false));
	g.scenario_dead = g.dead_for_good = true;
	(void)card_stops(3u);
	CHECK(dtv_cyw43455_restart(&g_w, NULL) != DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	g.ap_joined = false; /* the network, and what the firmware held, went with the power */
	memset(g.sae_password, 0, sizeof(g.sae_password));
	g.sae_password_len = 0u;
	password_gone();

	/* macOS drives: a link lost is not joined again, and the password goes with it */
	sae_bring_up(true, true, "8", 0xc0u, false);
	CHECK(sae_up(false));
	ap_send_deauth();
	CHECK(station_until(DTV_CYW_LINK_REFUSED, 5u));
	st = link_now();
	CHECK(st.refusal == DTV_CYW_REFUSED_DEAUTH && st.end_reason == 7u && st.end_deauth && !st.sae);
	password_gone();
	/* the radio off in the middle of it, and on */
	CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 20u));
	CHECK(dtv_cyw43455_power(&g_w, false) == 0);
	station_passes(2u);
	CHECK(g.radio_off && link_now().state == DTV_CYW_LINK_IDLE);
	password_gone();
	CHECK(dtv_cyw43455_power(&g_w, true) == 0);
	station_passes(2u);
	CHECK(sae_up(false));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	password_gone();

	/* the firmware halts at any command of a join by SAE, a leave, one of WPA2 and SAE again: with the
	 * first way to give the password, then with the second */
	for (uint32_t n = 1u, way = 0u; way < 2u; n++) {
		bool stopped = false;

		sae_bring_up(true, true, "28", 0x80u, true);
		g_w.quiet = true;
		g.set_refuse = way == 0u ? NULL : "sae_password";
		g.halt_in = n;
		for (unsigned step = 0; step < 4u && !stopped; step++) {
			if (step == 1u) {
				CHECK(dtv_cyw43455_leave(&g_w) == 0);
			} else {
				CHECK(sae_ask(true, step == 2u ? NULL : k_password,
					      step == 2u ? 0u : PASSWORD_LEN) == 0);
			}
			for (unsigned i = 0; i < 20u && !stopped; i++) {
				stopped = dtv_cyw43455_service(&g_w) != DTV_CYW43455_OK;
			}
		}
		if (!stopped) {
			CHECK(link_now().state == DTV_CYW_LINK_UP && link_now().sae && g.halt_in != 0u);
			g.halt_in = 0u; /* the stop is not what is looked at */
			CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
			password_gone();
			way++; /* it did all of it with fewer commands */
			n = 0u;
			continue;
		}
		halted++;
		CHECK(!station_linked(&g_w) && password_in(&g_w, sizeof(g_w)) == 0u);
		card_again();
		password_gone();
		CHECK(sae_up(true));
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		password_gone();
	}
	CHECK(halted > 80u);
}

static void scenario_sae_password(void)
{
	static const uint32_t lengths[] = {8u, 9u, 32u, 62u, 63u};
	static const uint32_t bad[] = {0u, 1u, 7u, 64u, 128u, 256u + 8u, 0xffffffffu};
	uint8_t password[64], bytes[DTV_CYW_SAE_PASSWORD_BYTES];
	struct dtv_cyw43455_secret secret;

	sae_bring_up(true, false, "28", 0x80u, false);
	for (unsigned way = 0; way < 2u; way++) {
		g.set_refuse = way == 0u ? NULL : "sae_password";
		for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
			for (uint32_t b = 0; b < sizeof(password); b++) {
				password[b] = (uint8_t)(b * 37u + lengths[i]);
			}
			memcpy(g.ap_password, password, lengths[i]);
			g.ap_password_len = lengths[i];
			CHECK(sae_ask(false, password, lengths[i]) == 0);
			memset(password, 0xeeu, sizeof(password)); /* the caller's copy is the caller's */
			CHECK(station_until(DTV_CYW_LINK_UP, 100u) && link_now().sae);
			CHECK(g_w.join_password_len == lengths[i] && g.sae_password_len == lengths[i]);
		}
		CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
	}
	g.set_refuse = NULL;
	/* no other length, and nothing is asked */
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(sae_ask(true, password, bad[i]) == DTV_CYW43455_EINVAL);
		CHECK(g_w.request_kind == STATION_REQUEST_NONE);
	}
	/* nothing to join with; a password that is not wished is not looked at */
	CHECK(sae_ask(false, NULL, 0u) == DTV_CYW43455_EINVAL);
	secret = secret_of(false, password, 8u);
	secret.sae = false;
	CHECK(dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &secret, NULL, 0u) ==
	      DTV_CYW43455_EINVAL);
	secret = secret_of(true, password, 3u);
	secret.sae = false;
	CHECK(dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), &secret, NULL, 0u) == 0);
	CHECK(g_w.request_password_len == 0u);
	CHECK(station_until(DTV_CYW_LINK_UP, 100u) && !link_now().sae);
	CHECK(dtv_cyw43455_join_secret(&g_w, k_ap_ssid, sizeof(k_ap_ssid), NULL, NULL, 0u) ==
	      DTV_CYW43455_EINVAL);
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), NULL) == DTV_CYW43455_EINVAL);
	/* one that waits in the slot is wiped by what takes its place, and by the stop */
	CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
	CHECK(password_in(&g_w, sizeof(g_w)) != 0u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && password_in(&g_w, sizeof(g_w)) == 0u);
	station_passes(2u);
	CHECK(sae_ask(false, k_password, PASSWORD_LEN) == 0);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	password_gone();

	/* the two commands, whose answers repeat the password: neither buffer has it after, whatever the
	 * firmware said.  The first one is sent by hand to see that they had it */
	sae_bring_up(true, false, "8", 0xc0u, false);
	CHECK(iovar_u32(&g_w, "sup_wpa", 1u) == DTV_CYW43455_OK);
	CHECK(iovar_u32(&g_w, "wpa_auth", DTV_CYW_WPA_AUTH_SAE) == DTV_CYW43455_OK);
	memset(bytes, 0, sizeof(bytes));
	bytes[0] = PASSWORD_LEN;
	memcpy(bytes + 2, k_password, PASSWORD_LEN);
	CHECK(iovar(&g_w, DTV_CYW_WLC_SET_VAR, "sae_password", bytes, sizeof(bytes), false) ==
	      DTV_CYW43455_OK);
	CHECK(password_in(buf_rx, sizeof(buf_rx)) != 0u && password_in(buf_tx, sizeof(buf_tx)) != 0u);
	for (unsigned i = 0; i < 4u; i++) {
		int rc;

		g.set_refuse = i == 1u ? "sae_password" : NULL;
		g.pmk_refuse = i == 3u;
		rc = station_password_by(&g_w, i < 2u ? DTV_CYW_WLC_SET_VAR : DTV_CYW_WLC_SET_WSEC_PMK,
					 k_password, PASSWORD_LEN);
		CHECK(rc == (i % 2u == 0u ? DTV_CYW43455_OK : DTV_CYW43455_EIO));
		CHECK(g.sae_password_len == PASSWORD_LEN);
		password_unseen();
	}
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* The place of the last record of a kind in the timeline, or UINT32_MAX. */
static uint32_t wire_last(enum wire_kind kind)
{
	for (uint32_t i = g.wire_count; i != 0u; i--) {
		if (g.wire[i - 1u].kind == kind) {
			return i - 1u;
		}
	}
	return UINT32_MAX;
}

/*
 * Message 2 repeats the RSN element of the association request as the firmware sent it (Pectin,
 * commit dbb7979): in its first request after a start the firmware announces 16 replay counters
 * (000c), and a router that checks refuses an M2 that repeats what we asked for -- the user
 * reads "wrong password".  The fake's firmware puts the element the scenario gives in its
 * request, answers the read as it says, and its access point, when strict, refuses an M2 that
 * is not its request's.
 */
static void scenario_rsn_sent(void)
{
	static const uint8_t k_sent[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
					 1,	0,  0, 0x0f, 0xac, 2, 0x0c, 0};
	static const uint8_t k_tkip[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2,
					 1,	0,  0, 0x0f, 0xac, 2, 0, 0};
	uint64_t t0;

	/* what the firmware sent is repeated, its MIC is right, and the router takes it */
	station_bring_up();
	memcpy(g.assoc_rsn, k_sent, sizeof(k_sent));
	g.assoc_rsn_len = sizeof(k_sent);
	g.ap_strict_rsn = true;
	CHECK(station_up());
	CHECK(g.ap_handshake_done && g.ap_m2_received == 1u && g.ap_m4_received == 1u);
	CHECK(g.ap_rsn_refused == 0u && g.ap_mic_refused == 0u && g.ap_keys_installed == 2u);
	CHECK(g.ap_last_m2_len == 113u + sizeof(k_sent));
	CHECK(memcmp(g.ap_last_m2 + 113, k_sent, sizeof(k_sent)) == 0);
	CHECK(g.assoc_info_reads == 1u);
	CHECK(log_count("the RSN element that was sent has capabilities 000c, message 2 repeats it") ==
	      1u);

	/* the next association is asked again: there the firmware passed ours unchanged */
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
	g.assoc_rsn_len = 0u;
	CHECK(station_up());
	CHECK(g.ap_handshake_done && g.assoc_info_reads == 2u && g.ap_rsn_refused == 0u);
	CHECK(log_count("the RSN element that was sent has capabilities 0000, message 2 repeats it") ==
	      1u);
	CHECK(log_count("the RSN element that was sent has capabilities 000c, message 2 repeats it") ==
	      1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	check_out();

	/* the firmware refuses the read: ours, as before, and the router takes it */
	station_bring_up();
	g.ap_strict_rsn = true;
	g.assoc_answer = ASSOC_REFUSES;
	CHECK(station_up() && g.ap_handshake_done && g.ap_rsn_refused == 0u);
	CHECK(memcmp(g.ap_last_m2 + 113, k_rsn_ie, sizeof(k_rsn_ie)) == 0);
	CHECK(log_count("the firmware refused assoc_info") == 1u);
	CHECK(log_count("the RSN element that was sent") == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* a short answer, then another cipher in the element: ours stays, and the router that
	 * checks refuses M2 as it did before the read was made */
	for (unsigned k = 0u; k < 2u; k++) {
		station_bring_up();
		g.ap_strict_rsn = true;
		memcpy(g.assoc_rsn, k == 0u ? k_sent : k_tkip, sizeof(k_sent));
		g.assoc_rsn_len = sizeof(k_sent);
		g.assoc_answer = k == 0u ? ASSOC_SHORT : ASSOC_ANSWERS;
		CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
		CHECK(station_until(DTV_CYW_LINK_REFUSED, 2000u));
		CHECK(link_now().refusal == DTV_CYW_REFUSED_MIC); /* what the user reads: the password */
		CHECK(g.ap_rsn_refused == 1u && g.ap_mic_refused == 0u);
		CHECK(memcmp(g.ap_last_m2 + 113, k_rsn_ie, sizeof(k_rsn_ie)) == 0);
		CHECK(log_count("the RSN element that was sent") == 0u);
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
		check_out();
	}

	/* never by SAE, whose handshakes are the firmware's; by the WPA2 association after it */
	sae_bring_up(true, false, "28", 0x80u, false);
	CHECK(sae_up(false) && g.assoc_info_reads == 0u);
	CHECK(dtv_cyw43455_leave(&g_w) == 0 && station_until(DTV_CYW_LINK_IDLE, 5u));
	CHECK(station_up() && !link_now().sae && g.ap_handshake_done);
	CHECK(g.assoc_info_reads == 1u);
	CHECK(log_count("the RSN element that was sent has capabilities 0000, message 2 repeats it") ==
	      1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	password_gone();

	/* the read has 200 ms in all.  A firmware that is silent holds M2 up by that and no
	 * more; one that is slow spends it on the first answer, and the second comes too late */
	station_bring_up();
	g.ap_strict_rsn = true;
	g.assoc_answer = ASSOC_SILENT;
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 50u));
	ap_send_m1(g_w.mac);
	t0 = g.now;
	station_passes(1u);
	CHECK(g.ap_m2_received == 1u && g.assoc_info_reads == 1u);
	CHECK(g.now - t0 >= DTV_CYW_RSN_READ_US && g.now - t0 < DTV_CYW_RSN_READ_US + 20000u);
	CHECK(log_count("no answer to assoc_info") == 1u);
	CHECK(log_count("the RSN element that was sent") == 0u);
	CHECK(station_until(DTV_CYW_LINK_UP, 100u) && g.ap_handshake_done && g.ap_rsn_refused == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	station_bring_up();
	memcpy(g.assoc_rsn, k_sent, sizeof(k_sent));
	g.assoc_rsn_len = sizeof(k_sent);
	g.assoc_late_us = 150000u;
	g.ap_delay_m1 = true;
	CHECK(dtv_cyw43455_join(&g_w, k_ap_ssid, sizeof(k_ap_ssid), k_pmk) == 0);
	CHECK(station_until(DTV_CYW_LINK_KEYS, 50u));
	ap_send_m1(g_w.mac);
	t0 = g.now;
	station_passes(1u);
	CHECK(g.ap_m2_received == 1u && g.assoc_info_reads == 1u);
	CHECK(g.now - t0 >= DTV_CYW_RSN_READ_US && g.now - t0 < DTV_CYW_RSN_READ_US + 20000u);
	CHECK(log_count("no answer to assoc_req_ies") == 1u);
	CHECK(memcmp(g.ap_last_m2 + 113, k_rsn_ie, sizeof(k_rsn_ie)) == 0);
	CHECK(log_count("the RSN element that was sent") == 0u);
	/* the answer that came too late is nobody's: no command is refused for it */
	CHECK(station_until(DTV_CYW_LINK_UP, 100u) && g.ap_handshake_done && g.ap_rsn_refused == 0u);
	CHECK(log_count("the firmware refused") == log_count("the firmware refused sup_wpa"));
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* one credit left, as M1 says: it is M2's, and the firmware is not asked */
	station_bring_up();
	memcpy(g.assoc_rsn, k_sent, sizeof(k_sent));
	g.assoc_rsn_len = sizeof(k_sent);
	g.m1_one_credit = true;
	CHECK(station_up() && g.ap_handshake_done);
	CHECK(g.assoc_info_reads == 0u);
	CHECK(memcmp(g.ap_last_m2 + 113, k_rsn_ie, sizeof(k_rsn_ie)) == 0);
	CHECK(log_count("the RSN element that was sent") == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * An error of the bus ends a command or a transfer with the lines held: the host's command and
 * data circuits stay inhibited until they are reset, and the next command finds them busy
 * (M/wifi_sdio_bcm2712.cpp reset_lines).  The fake holds them after an error and refuses a
 * command sent meanwhile; what is done above a failed command is as before.
 */
static void scenario_line_reset(void)
{
	uint8_t f[DTV_CYW_BUF_RX];
	uint64_t t0;
	int rc;

	/* a good path: the whole host was reset once, at the start, and the lines never */
	fake_reset();
	core_init();
	bring_up(NULL);
	CHECK(run_until(scans_at_least_2, 4000u));
	CHECK(g.full_resets == 1u && g.line_resets == 0u);

	/* the data of a frame fails: the lines are reset before anything else is sent, and the
	 * command that follows, the end of that frame, goes through */
	g.scenario_crc = true;
	queue_push(f, data_frame(f, 1));
	t0 = g.now;
	rc = dtv_cyw43455_service(&g_w);
	CHECK(rc == DTV_CYW43455_EIO && g_w.stats.truncated == 1u);
	CHECK(g.line_resets == 1u && g.resets_unclean == 0u && g.now - t0 < 10000u);
	CHECK(wire_last(WIRE_CRC) + 1u == wire_last(WIRE_LINE_RESET)); /* the error, the reset */
	CHECK((host_rd(DTV_CYW_SDHCI_INTSTAT) & DTV_CYW_SDHCI_INT_ERRORS) == 0u);
	CHECK(g.f1[DTV_CYW_SB_FRAME_CTRL] == DTV_CYW_SB_FRAMECTRL_RF_TERM);
	CHECK(log_count("did not end") == 0u);
	/* the recovery above it is the same: the pass said so, and the card is started again */
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(run_until(scans_at_least_3, 4000u));
	CHECK(g.line_resets == 1u && g.full_resets == 3u);

	/* a reset that never ends: said once, waited for as long as it may, and the rest is as
	 * before */
	g.reset_stuck = true;
	g.scenario_crc = true;
	queue_push(f, data_frame(f, 2));
	t0 = g.now;
	rc = dtv_cyw43455_service(&g_w);
	CHECK(rc == DTV_CYW43455_EIO && g_w.stats.truncated == 2u);
	CHECK(g.line_resets == 2u);
	CHECK(g.now - t0 >= DTV_CYW_RESET_US && g.now - t0 < DTV_CYW_RESET_US + 20000u);
	CHECK(g.f1[DTV_CYW_SB_FRAME_CTRL] == DTV_CYW_SB_FRAMECTRL_RF_TERM);
	CHECK(log_count("SDIO2: the reset of the command and data lines did not end") == 1u);
	/* a second is not said again: the first, then one a decade */
	g.reset_stuck = false;
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(run_until(scans_at_least_4, 4000u));
	g.reset_stuck = true;
	g.scenario_crc = true;
	queue_push(f, data_frame(f, 3));
	CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_EIO);
	CHECK(g.line_resets == 3u);
	CHECK(log_count("SDIO2: the reset of the command and data lines did not end") == 1u);
	g.reset_stuck = false;
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* the enumeration is not reset: with no card there, CMD5's timeout is the answer, and it
	 * ends the start */
	fake_reset();
	core_init();
	g.card_silent = true;
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_ENXIO);
	CHECK(g.line_resets == 0u && g.full_resets == 2u);
	CHECK(log_count("no SDIO card answered CMD5") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/* ---- The speed of the link: DDR50 -------------------------------------------------------------
 */

/*
 * The mode the link is in, read from the board: the card's CCCR and the host's register, not
 * from what the core believes.  1 is high speed, 4 DDR50; 0 while the two disagree, which no
 * CMD53 can use.
 */
static uint8_t link_mode(void)
{
	uint8_t card =
	    (uint8_t)((g.f0[DTV_CYW_CCCR_BUS_SPEED] & DTV_CYW_CCCR_BUS_SPEED_SELECT) >> 1);
	uint8_t host =
	    (uint8_t)(rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL2, 2u) & DTV_CYW_HOSTCTL2_TIMING);

	return card == host ? card : 0u;
}

static bool link_clock_is_50mhz(void)
{
	return ((host_rd(DTV_CYW_SDHCI_CLOCK) >> 8) & 0xffu) == 2u &&
	       (host_rd(DTV_CYW_SDHCI_CLOCK) & 4u) != 0u;
}

/* High speed as the enumeration leaves it: the mode, the clock, and no 1.8 V bit. */
static bool link_is_high_speed(void)
{
	return link_mode() == DTV_CYW_MODE_HIGH && link_clock_is_50mhz() &&
	       (rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL2, 2u) & DTV_CYW_HOSTCTL2_1V8) == 0u;
}

/* DDR50 at 50 MHz, with the 1.8 V bit as given. */
static bool link_is_ddr50(unsigned one_8_v)
{
	return link_mode() == DTV_CYW_MODE_DDR50 && link_clock_is_50mhz() &&
	       ((rd_le(g.host + DTV_CYW_SDHCI_HOSTCTL2, 2u) & DTV_CYW_HOSTCTL2_1V8) != 0u) ==
		   (one_8_v != 0u);
}

/*
 * The card brought up as the shell does it: the chip identified, the firmware downloaded, the
 * config the shell gives the core after its init (dtvwifi_ddr).  These scenarios are of the
 * start: the scan is left alone.  Answers the download's code.
 */
static int ddr_start(bool asked)
{
	int rc;

	core_init();
	g_w.ddr50_asked = asked; /* the shell's: set after init, before the thread runs */
	rc = dtv_cyw43455_identify(&g_w);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	g.in_startup = false;
	return dtv_cyw43455_download(&g_w, NULL);
}

/* How many lines of the log say the mode of the link: one a start. */
static uint32_t link_lines(void)
{
	return log_count("dtv cyw43455: link: ");
}

/* The core's log since fake_reset(), when FAKE_LOG is set: what the board would say. */
static void log_dump(void)
{
	if (getenv("FAKE_LOG")) {
		fputs(g.log_text, stdout);
	}
}

/*
 * The buffer data port by the FIFO ops, as the shell moves a block (opRdFifo, opWrFifo),
 * against the core as it was, a word at a time through rd32 and wr32.  The same traffic is
 * run twice on the same fake -- the download, a scan, twenty frames out and frames in -- and
 * what crosses the port is hashed word by word, in order, each way.  The two runs must be the
 * same to the card: the same words, in the same order, and as many.
 *
 * What must be true: the whole words of a block go through the ops, in order, and the ops are
 * asked for nothing but the port.  Should the core miscount a block (a word too many, one
 * too few), read a block twice, or write one it read again, the hashes differ here or the
 * fake refuses at the port.
 */
static void scenario_ddr50_fifo(void)
{
	uint32_t rd[2], wr[2], rd_n[2], wr_n[2], sent[2];
	uint8_t frame[DTV_CYW_DATA_MAX], f[DTV_CYW_BUF_RX], got[DTV_CYW_DATA_MAX];
	uint32_t len = 0u;

	for (uint32_t run = 0; run < 2u; run++) {
		uint32_t sent_n = 0u;

		g_fifo_on = run != 0u; /* core_init() gives the ops or not */
		fake_reset();
		CHECK(ddr_start(true) == DTV_CYW43455_OK); /* in DDR50: where the block is widest */
		CHECK(run == 0u || g_fifo_rd_calls + g_fifo_wr_calls > 0u);
		g.in_startup = false;
		port_open();
		CHECK(run_until(scan_done, 2000u));
		for (uint32_t i = 0; i < sizeof(frame); i++) {
			frame[i] = (uint8_t)i;
		}
		store_be16(frame + 12, 0x0800);
		for (uint32_t i = 0; i < 200u && sent_n < 20u; i++) {
			if (dtv_cyw43455_send_data(&g_w, frame, 60u) == DTV_CYW43455_EBUSY) {
				queue_push(f, data_frame(f, 0x80u));
				CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
				CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_OK);
				continue;
			}
			sent_n++;
		}
		for (uint32_t i = 0; i < 3u; i++) {
			queue_push(f, data_frame(f, (uint8_t)i));
		}
		CHECK(run_until(never, 1u) || true);
		/* the frames in: all that wait, in order */
		while (dtv_cyw43455_receive_data(&g_w, got, sizeof(got), &len) == DTV_CYW43455_OK) {
			/* taken: the ring is drained */
		}
		rd[run] = g.stream_rd;
		wr[run] = g.stream_wr;
		rd_n[run] = g.stream_rd_words;
		wr_n[run] = g.stream_wr_words;
		sent[run] = sent_n;
		CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	}
	g_fifo_on = false;

	/* the same traffic went out both times */
	CHECK(sent[0] == 20u && sent[1] == 20u);
	/* the same words crossed the port, each way, as many and in the same order */
	CHECK(rd_n[0] == rd_n[1] && wr_n[0] == wr_n[1]);
	CHECK(rd[0] == rd[1] && wr[0] == wr[1]);
	/* and it is the traffic that is meant: the firmware (F_FW_BYTES) written once and read
	 * back once is most of it, each way, and the frames are the rest */
	CHECK(rd_n[0] > F_FW_BYTES / 4u && wr_n[0] > F_FW_BYTES / 4u);
	/* by the ops: whole words, in calls of a block's worth -- 128 words of a 512-byte block,
	 * 16 of a 64-byte one -- and hardly any left to rd32 and wr32 alone */
	CHECK(g_fifo_rd_calls > 0u && g_fifo_wr_calls > 0u);
	CHECK(g_fifo_rd_words + g_fifo_wr_words > rd_n[1] + wr_n[1] - 2000u);
	/* and by the ops the second time: whole words, the tail of a frame by rd32 alone */
	CHECK(g_fifo_rd_words + g_fifo_wr_words > 0u);
	CHECK(g.strict_count == 0u);
}

/*
 * The tail of one to three bytes of a transfer (sdio_transfer).  No caller of the core makes
 * one today -- every frame and every block of the download is padded to a word -- and DDR50
 * refuses it.  It is kept as it was, and it is proved here: the core's own transfer is asked,
 * for every byte count from 1 to 513, from a buffer that starts on each of the four bytes of a
 * word, to the chip's RAM at the one time the core goes there -- the chip identified, its CR4
 * halted, no firmware in it -- at high speed, where an odd size is legal.
 *
 * What must be true on a board: a CMD53 moves the bytes its count names, in their order and
 * no other.  A write changes those bytes of the chip and no more -- the card does not take
 * the rest of the last word the host clocks in -- and a read leaves in the caller's buffer
 * every byte the count does not name.  And, as the core always did, the host sends zeros in
 * the padding of a written word.  Should the tail be dropped or misplaced, the last bytes of
 * the block are wrong here.
 */
#define DDR_ODD_AT 0x1000u /* where the DDR50 half writes, in the window: the place it looks at */

static void scenario_ddr50_odd_tail(void)
{
	/* Four buffers, each starting on another byte of a word, each with four bytes of margin
	 * before it (they are watched: nothing the transfer does may touch them). */
	static uint8_t room[4u + 4u * 600u];
	uint32_t good = 0u, strict_before, refused = 0u;
	int rc;

	fake_reset();
	core_init();
	g_w.ddr50_asked = false;
	CHECK(dtv_cyw43455_identify(&g_w) ==
	      DTV_CYW43455_OK); /* identified, CR4 halted, no firmware */
	CHECK(g.cr4_halted && !g.firmware_up);
	CHECK(link_is_high_speed());
	strict_before = g.strict_count;
	/* the chip's RAM, where the proof walks: a mark in every byte */
	memset(g.tcm, 0x5a, 64u * 1024u);
	g.tcm_reads = 0u;
	g.tcm_writes = 0u;
	/* The window of function 1 on the RAM, as the core's own bp_transfer puts it before
	 * each of its transfers: the address a transfer takes is within that window. */
	CHECK(bp_select(&g_w, DTV_CYW_BP_TCM_BASE) == DTV_CYW43455_OK);

	/* Byte mode carries at most 511 bytes: a count of 512 has no code of its own (the 9 bits
	 * of the count are then all clear, which is the block mode's flag).  The core never asks
	 * that -- f2_fifo sends its tail once the whole blocks are taken, bp_transfer goes to the
	 * block mode at 64 bytes -- and neither does this. */
	for (uint32_t n = 1u; n <= 511u; n++) {
		for (uint32_t shift = 0u; shift < 4u; shift++) {
			uint8_t *buf = room + 4u + 600u * shift + shift; /* 4, 605, 1206, 1807 */
			/* a place that moves, on words, with room for the block and the mark past
			 * it, inside the window the core selected (a raw transfer's address is
			 * within it: bp_transfer splits at the window's edge) */
			uint32_t at = 64u * ((n * 7u + shift) % 470u);
			uint32_t bad = 0u;

			/* ---- the write: the bytes named go to the chip, in their order, and no
			 * other byte of the chip changes */
			memset(buf - 4u, 0xee, 4u);
			memset(buf, 0xee, 520u);
			for (uint32_t i = 0; i < n; i++) {
				buf[i] = (uint8_t)(i * 13u + n + shift);
			}
			memset(g.tcm + at, 0x5a, 528u); /* the place as it was before this write */
			g.padding_sent = 0u;
			rc = sdio_transfer(&g_w, true, 1u, DTV_CYW_SB_ACCESS_32BIT | (at & 0x7fffu),
					   true, false, 0u, buf, n);
			if (rc != DTV_CYW43455_OK) {
				printf("  tail: the write of %u bytes answered %d\n", n, rc);
				CHECK(rc == DTV_CYW43455_OK);
				return;
			}
			for (uint32_t i = 0u; i < n; i++) {
				bad += g.tcm[at + i] != (uint8_t)(i * 13u + n + shift);
			}
			for (uint32_t i = n; i < 8u; i++) {
				bad += g.tcm[at + i] !=
				       0x5au; /* past the count: the chip keeps its own */
			}
			if (bad != 0u) {
				printf("  tail: the write of %u bytes from shift %u: %u bytes of "
				       "the chip "
				       "wrong\n",
				       n, shift, bad);
				CHECK(bad == 0u);
				return;
			}
			if (g.padding_sent != 0u) {
				printf(
				    "  tail: the write of %u bytes from shift %u sent %x past the "
				    "count\n",
				    n, shift, g.padding_sent);
				CHECK(g.padding_sent == 0u); /* zeros in the padding, as it was */
				return;
			}
			good++;

			/* ---- the read: the bytes named come back in their order, and no other
			 * byte of the buffer is touched */
			memset(buf - 4u, 0xee, 524u);
			rc =
			    sdio_transfer(&g_w, false, 1u, DTV_CYW_SB_ACCESS_32BIT | (at & 0x7fffu),
					  true, false, 0u, buf, n);
			if (rc != DTV_CYW43455_OK) {
				printf("  tail: the read of %u bytes answered %d\n", n, rc);
				CHECK(rc == DTV_CYW43455_OK);
				return;
			}
			for (uint32_t i = 0; i < n; i++) {
				bad += buf[i] != (uint8_t)(i * 13u + n + shift);
			}
			for (uint32_t i = n; i < 8u; i++) {
				bad += buf[i] != 0xeeu; /* not named: not touched */
			}
			for (uint32_t i = 4u; i != 0u; i--) {
				bad +=
				    buf[(int)i - 5] != 0xeeu; /* the margin before: not touched */
			}
			if (bad != 0u) {
				printf(
				    "  tail: the read of %u bytes from shift %u: %u bytes of the "
				    "buffer wrong\n",
				    n, shift, bad);
				CHECK(bad == 0u);
				return;
			}
			good++;
		}
	}
	CHECK(good == 2u * 511u * 4u);
	CHECK(g.strict_count == strict_before); /* the fake refused none of them */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* In DDR50 the same sizes are refused by the card.  The link is put there as the core
	 * puts it, by host_timing, at the same point of the start (the chip identified, its CR4
	 * halted); then the odd sizes are asked of the transfer.  DDR50 takes no odd size, and
	 * the fake says so each time: nothing may reach the chip. */
	fake_reset();
	core_init();
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(g.cr4_halted && g_w.card_ddr50 && g_w.host_ddr50);
	CHECK(host_timing(&g_w, DTV_CYW_MODE_DDR50, DTV_CYW_MODE_DDR50, false) == DTV_CYW43455_OK);
	CHECK(link_is_ddr50(0u));
	strict_before = g.strict_count;
	memset(g.tcm, 0x5a, 64u * 1024u); /* the whole of the window the address is in */
	CHECK(bp_select(&g_w, DTV_CYW_BP_TCM_BASE) == DTV_CYW43455_OK);
	g.odd_asked = true; /* they are asked for here on purpose: counted, not a fault */
	{
		uint8_t buf[16]; /* room for the largest count asked: 15 bytes and its padding */

		for (uint32_t i = 0u; i < sizeof(buf); i++) {
			buf[i] = (uint8_t)(i + 1u);
		}
		for (uint32_t n = 1u; n < 16u; n++) {
			uint32_t odd_before = g.odd_ddr;

			rc = sdio_transfer(&g_w, true, 1u, DTV_CYW_SB_ACCESS_32BIT | DDR_ODD_AT,
					   true, false, 0u, buf, n);
			if ((n & 3u) != 0u) {
				/* odd: the card refuses it, the command fails, and nothing moved */
				/* nothing moved: the place is the mark still, all of it */
				bool right = rc != DTV_CYW43455_OK && g.odd_ddr == odd_before + 1u;

				for (uint32_t i = 0; i < 16u; i++) {
					right &= g.tcm[DDR_ODD_AT + i] == 0x5au;
				}
				if (!right) {
					printf(
					    "  tail: %u bytes in DDR50: rc %d, odd %u (were %u)\n",
					    n, rc, g.odd_ddr, odd_before);
				}
				refused += right;
			} else {
				/* whole words: taken, as any transfer is; the first byte is the
				 * buffer's, and the bytes past the count are the mark still */
				bool right = rc == DTV_CYW43455_OK && g.odd_ddr == odd_before;

				for (uint32_t i = 0; i < n; i++) {
					right &= g.tcm[DDR_ODD_AT + i] == (uint8_t)(i + 1u);
				}
				for (uint32_t i = n; i < 16u; i++) {
					right &= g.tcm[DDR_ODD_AT + i] == 0x5au;
				}
				if (!right) {
					printf(
					    "  tail: %u bytes in DDR50: rc %d, odd %u (were %u)\n",
					    n, rc, g.odd_ddr, odd_before);
				}
				refused += right;
				memset(g.tcm + DDR_ODD_AT, 0x5a, 16u); /* the place as it was */
			}
		}
	}
	CHECK(refused == 15u);
	CHECK(g.odd_ddr == 12u);		/* 1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15 */
	CHECK(g.strict_count == strict_before); /* nothing else the fake refuses */
	g.odd_asked = false;
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * DDR50 is asked for, offered and proved: the link runs in it, and the whole start went that
 * way.  Each check is of one part of the core, and fails when it is taken out:
 *   - both offers were read, CCCR 0x14 and CAPS1 (w->card_ddr50, w->host_ddr50);
 *   - the order of the registers: the card's, the clock stopped, the host's, the clock again
 *     (host_timing);
 *   - the proof moved 64 KiB each way through the RAM before the firmware went there, and no
 *     odd size was ever sent (ddr50_link_clean; the fake refuses one);
 *   - the upload and the rest of the start ran in DDR50: they follow in the mode that is left;
 *   - one line says so.
 */
static void scenario_ddr50(void)
{
	const uint8_t *fw;
	uint32_t fw_bytes, n = 0;
	int rc;

	fake_reset();
	rc = ddr_start(true);
	log_dump();
	CHECK(rc == DTV_CYW43455_OK); /* the start succeeds */
	CHECK(g.firmware_up && g_w.firmware_up);
	/* the offers, read at the enumeration */
	CHECK(g_w.card_ddr50 && g_w.host_ddr50 && !g_w.ddr50_failed);
	/* the mode that is left: DDR50 at 50 MHz, the 1.8 V bit at 0 (the first tried) */
	CHECK(link_is_ddr50(0u));
	CHECK(g_w.bus_mode == DTV_CYW_MODE_DDR50 && g_w.ddr50_1v8 == 0u);
	/* the log line, once, and no other */
	CHECK(log_count("link: DDR50, 400 Mbit/s before overhead (I/O signalling 0)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(log_count("DDR50 failed") == 0u && log_count("DDR50 not offered") == 0u);
	CHECK(log_count("DDR50 link check") == 0u); /* no fault was met */
	CHECK(g.strict_count == 0u);		    /* and nothing the fake refuses */

	/* the order of the registers.  The enumeration writes HOSTCTL2 twice -- 0, before the
	 * identification clock starts, then 1 under it -- and CCCR 0x13 once; DDR50 is the next
	 * of each.  The one that enters DDR50 found the clock off. */
	CHECK(g.hostctl2_writes == 3u);
	CHECK(g.hostctl2_clock_off == 2u);
	CHECK(g.cccr_written_clock_on == 2u); /* high speed, then DDR50: at the clock in use */
	CHECK(g.cccr_written_clock_off == 0u);
	CHECK(g.mode_mismatch == 0u); /* never a transfer with the card and the host apart */
	CHECK(g.ddr_refused_by_card == 0u);
	/* the proof: 32 blocks written and as many read back, in DDR50, all before the firmware */
	CHECK(g.ddr_upload_power_up == g.power_ups); /* the upload was seen to begin */
	CHECK(g.ddr_before_upload == 2u * DTV_CYW_DDR50_ROUNDS);
	CHECK(g.ddr_writes > DTV_CYW_DDR50_ROUNDS && g.ddr_reads > DTV_CYW_DDR50_ROUNDS);
	/* DDR50 takes no odd size: none was sent */
	CHECK(g.odd_ddr == 0u);

	/* the firmware is there, byte for byte: the upload was right in DDR50 */
	CHECK(fake_blob(NULL, "cyw43455-fw", &fw, &fw_bytes) == 0);
	for (uint32_t i = 0; i < fw_bytes; i++) {
		n += g.tcm[i] != fw[i];
	}
	CHECK(n == 0u);
	CHECK(g.vector_written == load_le32(fw));
	/* the 1.8 V bit at 1 was never needed */
	CHECK(log_count("I/O signalling 1") == 0u);

	/* A start begins in high speed whatever came before: HOSTCTL2 is cleared before the
	 * identification clock, so DDR50 never reaches a CMD5; and the card, switched off and
	 * on, is back in the default mode.  The state is the driver's, made anew as a driver
	 * is at each start of the machine: nothing of the link before is kept. */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
	rc = ddr_start(true);
	CHECK(rc == DTV_CYW43455_OK);
	CHECK(link_is_ddr50(0u)); /* and the download goes to DDR50 again */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * dtvwifi_ddr=0: DDR50 is not asked for (w->ddr50_asked).  The link stays in high speed, the
 * card is never asked for DDR50, and one line says the mode.  Should the core ask whatever the
 * argument, the card would be asked here and the mode would be DDR50.
 */
static void scenario_ddr50_off(void)
{
	fake_reset();
	CHECK(ddr_start(false) == DTV_CYW43455_OK);
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(link_is_high_speed());
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH);
	/* the mode was never changed: the enumeration's two writes of HOSTCTL2 and one of CCCR
	 * 0x13, and no more */
	CHECK(g.hostctl2_writes == 2u && g.hostctl2_clock_off == 1u);
	CHECK(g.cccr_written_clock_on == 1u && g.cccr_written_clock_off == 0u);
	CHECK(g.ddr_writes == 0u && g.ddr_reads == 0u);
	CHECK(g.ddr_refused_by_card == 0u);
	CHECK(log_count("link: high speed (DDR50 off)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The card does not offer DDR50 (CCCR 0x14 bit 2 clear): it is not asked, the link stays in
 * high speed, and the line names the card.  Should the offer not be read (w->card_ddr50), the
 * core would ask: the fake's card refuses DDR50, and the count says so.
 */
static void scenario_ddr50_not_card(void)
{
	fake_reset();
	g.no_ddr50_card = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK);
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(!g_w.card_ddr50 && g_w.host_ddr50 && !g_w.ddr50_failed);
	CHECK(link_is_high_speed());
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH);
	/* the card was never asked */
	CHECK(g.ddr_refused_by_card == 0u);
	CHECK(g.hostctl2_writes == 2u && g.hostctl2_clock_off == 1u); /* the enumeration's alone */
	CHECK(g.cccr_written_clock_on == 1u && g.cccr_written_clock_off == 0u);
	CHECK(g.ddr_writes == 0u && g.ddr_reads == 0u && g.mode_mismatch == 0u);
	CHECK(log_count("link: high speed (DDR50 not offered: the card)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(g.strict_count == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The host does not offer DDR50 (CAPS1 bit 2 clear): the same, and the line names the host.
 * Should the offer not be read (w->host_ddr50), the core would put its host in DDR50 while the
 * card, which offers it, had not been told: every CMD53 would end in a CRC error.
 */
static void scenario_ddr50_not_host(void)
{
	fake_reset();
	g.no_ddr50_host = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK);
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(g_w.card_ddr50 && !g_w.host_ddr50 && !g_w.ddr50_failed);
	CHECK(link_is_high_speed());
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH);
	CHECK(g.hostctl2_writes == 2u && g.hostctl2_clock_off == 1u); /* the enumeration's alone */
	CHECK(g.cccr_written_clock_on == 1u && g.cccr_written_clock_off == 0u);
	CHECK(g.ddr_writes == 0u && g.ddr_reads == 0u && g.mode_mismatch == 0u);
	CHECK(log_count("link: high speed (DDR50 not offered: the host)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(g.strict_count == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The card offers DDR50, takes the write of it, and keeps high speed: nothing is refused, and
 * only the read-back of CCCR 0x13 tells (host_timing reads the register again).  The link
 * goes back to high speed, the other signalling is tried and comes to the same, and the start
 * succeeds at high speed.  Should the read-back be taken out, the host would run in DDR50
 * with its card in high speed: every CMD53 of the proof would end in a CRC error.
 */
static void scenario_ddr50_card_drops(void)
{
	fake_reset();
	g.ddr_card_drops_mode = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK); /* the start succeeds */
	log_dump();
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(g_w.card_ddr50 && g_w.host_ddr50 && g_w.ddr50_failed);
	CHECK(link_is_high_speed());
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH && g_w.ddr50_1v8 == 0u);
	/* asked twice, at both signallings, and both writes undone by the card */
	CHECK(g.ddr_dropped_by_card == 2u && g.ddr_refused_by_card == 0u);
	/* the card's register said it each time */
	CHECK(log_count("the card did not keep bus speed 4") == 2u);
	CHECK(log_count("DDR50 link check") == 0u); /* the patterns were never moved */
	CHECK(g.ddr_writes == 0u && g.ddr_reads == 0u);
	/* HOSTCTL2: the enumeration's two, DDR50 at 0, high speed, DDR50 at 1, high speed */
	CHECK(g.hostctl2_writes == 6u && g.hostctl2_clock_off == 5u);
	CHECK(g.cccr_written_clock_on == 5u && g.cccr_written_clock_off == 0u);
	CHECK(log_count("link: high speed (DDR50 failed: the card took no DDR50)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(g.strict_count == 0u && g.mode_mismatch == 0u && g.odd_ddr == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The patterns come back changed in DDR50 with the 1.8 V bit at 0, and right with it at 1 (M/
 * try_ddr50: the bit is tried at 0, then at 1; the board's I/O rail is fixed).  The first
 * fault resets the command and data lines, puts the link back to high speed, and the second
 * signalling is tried: the start runs in DDR50 after all, and the line says 1.
 *
 * The proof is what finds the fault: without it (ddr50_link_clean taken out, or its
 * comparison) the link would stay at 0, the upload would read its firmware back changed, and
 * the start would end at high speed with the chip marked -- not at 1, and the 64 blocks that
 * the proof moves before the upload would be missing.
 */
static void scenario_ddr50_1v8(void)
{
	fake_reset();
	g.ddr_corrupt_0 = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK);
	log_dump();
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(!g_w.ddr50_failed); /* it passed at 1: the chip is not marked */
	CHECK(link_is_ddr50(1u));
	CHECK(g_w.bus_mode == DTV_CYW_MODE_DDR50 && g_w.ddr50_1v8 == 1u);
	/* the fault was met at 0, once, and said */
	CHECK(log_count("DDR50 link check: the data came back changed (round=0 ") == 1u);
	/* the lines were reset on the way back: once, since that is the only fault there was */
	CHECK(g.line_resets == 1u);
	CHECK(g.resets_unclean == 0u); /* the error bits were cleared first */
	/* and the way back was made in high speed.  HOSTCTL2: the enumeration's two, then DDR50
	 * at 0, high speed, DDR50 at 1 -- the last three with the clock just stopped.  CCCR 0x13:
	 * high speed, and those three again, each at the clock in use. */
	CHECK(g.hostctl2_writes == 5u && g.hostctl2_clock_off == 4u);
	CHECK(g.cccr_written_clock_on == 4u && g.cccr_written_clock_off == 0u);
	/* The proof stopped at its first fault at 0 -- one block written, one read back, the
	 * one that came changed -- and ran whole at 1: 2 + 64 transfers in DDR50 before the
	 * firmware.  A proof that went to its end at 0 would count 64 more. */
	CHECK(g.ddr_before_upload == 2u + 2u * DTV_CYW_DDR50_ROUNDS);
	CHECK(log_count("link: DDR50, 400 Mbit/s before overhead (I/O signalling 1)") == 1u);
	CHECK(link_lines() == 1u);
	CHECK(g.strict_count == 0u && g.mode_mismatch == 0u && g.odd_ddr == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The patterns come back changed at both signallings: DDR50 is given up.  The link is back in
 * high speed, and a CCCR read has said that the card answers there; the start succeeds all the
 * same, and the line says what failed.  Should the way back be taken out
 * (host_high_speed_again), the host and the card would be left in DDR50 with the patterns
 * wrong: the upload would fail, and the start with it.
 */
static void scenario_ddr50_failed(void)
{
	uint32_t hostctl2, cccr13, writes, reads;

	fake_reset();
	g.ddr_corrupt_1 = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK); /* the start succeeds */
	log_dump();
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(g_w.card_ddr50 && g_w.host_ddr50 && g_w.ddr50_failed); /* the chip is marked */
	CHECK(link_is_high_speed());				     /* the mode that is left */
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH && g_w.ddr50_1v8 == 0u);
	/* both signallings were tried, and both failed at the first block */
	CHECK(log_count("DDR50 link check: the data came back changed (round=0 ") == 2u);
	CHECK(g.line_resets == 2u && g.resets_unclean == 0u);
	/* HOSTCTL2: the enumeration's two, then DDR50 at 0, high speed, DDR50 at 1, high speed:
	 * all but the enumeration's second with the clock off */
	CHECK(g.hostctl2_writes == 6u && g.hostctl2_clock_off == 5u);
	CHECK(g.cccr_written_clock_on == 5u && g.cccr_written_clock_off == 0u);
	/* Each proof stopped at its first fault: one block written and read back at 0, the
	 * same at 1, and no transfer in DDR50 after them. */
	CHECK(g.ddr_before_upload == 4u);
	CHECK(
	    log_count("link: high speed (DDR50 failed: the patterns came back wrong at 0 and 1)") ==
	    1u);
	CHECK(link_lines() == 1u);
	CHECK(g.strict_count == 0u && g.mode_mismatch == 0u && g.odd_ddr == 0u);
	hostctl2 = g.hostctl2_writes;
	cccr13 = g.cccr_written_clock_on + g.cccr_written_clock_off;
	writes = g.ddr_writes;
	reads = g.ddr_reads;

	/* A chip that failed once is not asked again until the machine restarts: the card stops,
	 * it is started again, and the mark is still there (dtv_cyw43455_restart).  Should the
	 * mark be cleared with the rest of the link (link_forget), the second start would ask,
	 * fail the same way, and count a change of mode and a proof more. */
	firmware_halts();
	CHECK(card_stops(3u) <= 3u);
	CHECK(g_w.gone);
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g.firmware_up && g_w.firmware_up && !g_w.gone);
	CHECK(g_w.ddr50_failed);
	CHECK(link_is_high_speed());
	CHECK(g.hostctl2_writes == hostctl2 + 2u); /* the enumeration's alone */
	CHECK(g.cccr_written_clock_on + g.cccr_written_clock_off == cccr13 + 1u);
	CHECK(g.ddr_writes == writes && g.ddr_reads == reads); /* no proof, no upload in DDR50 */
	CHECK(log_count("link: high speed (DDR50 failed earlier in this boot)") == 1u);
	CHECK(link_lines() == 2u); /* one a start */
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);

	/* and after the machine restarts (the state is made anew), it is asked again */
	fake_reset();
	CHECK(ddr_start(true) == DTV_CYW43455_OK);
	CHECK(!g_w.ddr50_failed);
	CHECK(link_is_ddr50(0u));
	CHECK(log_count("link: DDR50, 400 Mbit/s before overhead (I/O signalling 0)") == 1u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * The proof passes and the upload fails in DDR50: its first transfer ends in a CRC error (M/
 * cyw43455_firmware.cpp start_radio: "firmware upload failed in DDR50; retrying at high
 * speed").  The chip is marked, the link goes back to high speed, and the upload is done once
 * more: the start succeeds, with the firmware byte for byte.  Should the second try be taken
 * out of dtv_cyw43455_download, the start would fail here with EIO: a start that fails
 * because of DDR50, which there must never be.
 */
static void scenario_ddr50_upload(void)
{
	const uint8_t *fw;
	uint32_t fw_bytes, n = 0;

	fake_reset();
	g.ddr_upload_fails = true;
	CHECK(ddr_start(true) == DTV_CYW43455_OK); /* the start succeeds */
	log_dump();
	CHECK(g.firmware_up && g_w.firmware_up);
	CHECK(g_w.ddr50_failed);			       /* the chip is marked */
	CHECK(!g.ddr_upload_fails && g.ddr_upload_crcs == 1u); /* the fault came, once */
	CHECK(link_is_high_speed());
	CHECK(g_w.bus_mode == DTV_CYW_MODE_HIGH);
	/* The lines are reset twice, as the brief of the DDR50 asks: by the transfer that
	 * failed, before anything else is sent, and again on the way back to high speed -- that
	 * one whatever went before, for the fault may have been data that came changed with the
	 * lines left busy.  Each after the error bits were cleared, and the error came first. */
	CHECK(g.line_resets == 2u && g.resets_unclean == 0u);
	CHECK(wire_last(WIRE_CRC) < wire_last(WIRE_LINE_RESET));
	CHECK(g.hostctl2_writes == 4u && g.hostctl2_clock_off == 3u);
	CHECK(g.cccr_written_clock_on == 3u && g.cccr_written_clock_off == 0u);
	/* the proof was whole before the upload: 32 blocks each way, then the one that failed */
	CHECK(g.ddr_before_upload == 2u * DTV_CYW_DDR50_ROUNDS);
	CHECK(log_count("link: DDR50, 400 Mbit/s before overhead (I/O signalling 0)") == 1u);
	CHECK(log_count("link: high speed (DDR50 failed: the upload's read-back)") == 1u);
	CHECK(log_count("TCM write or readback failed") == 1u); /* the upload said it too */
	CHECK(log_count("DDR50 link check") == 0u);		/* the proof itself was clean */
	/* the firmware is there, byte for byte: it went in at high speed */
	CHECK(fake_blob(NULL, "cyw43455-fw", &fw, &fw_bytes) == 0);
	for (uint32_t i = 0; i < fw_bytes; i++) {
		n += g.tcm[i] != fw[i];
	}
	CHECK(n == 0u);
	CHECK(g.vector_written == load_le32(fw));
	CHECK(g.strict_count == 0u && g.mode_mismatch == 0u && g.odd_ddr == 0u);
	/* the mode is high speed to the end: nothing of the start ran in DDR50 again */
	CHECK(log_count("I/O signalling 1") == 0u);
	CHECK(dtv_cyw43455_stop(&g_w) == DTV_CYW43455_OK);
}

/*
 * A data CRC error while the link runs in DDR50, though it had passed its test: the card is
 * started again, at high speed, and stays there (dtv_cyw43455_restart).  Were DDR50 asked for
 * again, a board whose link is just good enough for the test would fail three times in a row
 * and be left without Wi-Fi, which high speed gives it.
 */
static void scenario_ddr50_crc_late(void)
{
	uint8_t f[DTV_CYW_BUF_RX];
	uint32_t crc_at_line, uploads;

	fake_reset();
	core_init();
	g_w.ddr50_asked = true;
	CHECK(dtv_cyw43455_identify(&g_w) == DTV_CYW43455_OK);
	CHECK(dtv_cyw43455_download(&g_w, NULL) == DTV_CYW43455_OK);
	g.in_startup = false;
	CHECK(link_is_ddr50(0u));
	CHECK(run_until(scan_done, 2000u));
	CHECK(g_w.stats.scans >= 1u);
	uploads = g.power_ups;

	/* traffic, then the error: the n-th CMD53 from now ends in a CRC error.  The scan's
	 * frames are read through F2; a data frame is a CMD53 of its own. */
	crc_arm(1u);
	queue_push(f, data_frame(f, 1));
	crc_at_line = g.line_resets;
	CHECK(dtv_cyw43455_service(&g_w) == DTV_CYW43455_EIO);
	CHECK(g.crcs_late == 1u && g.crc_at == 0u);
	CHECK(g.line_resets == crc_at_line + 1u && g.resets_unclean == 0u);
	CHECK(log_count("did not end") == 0u);
	CHECK(link_is_ddr50(0u)); /* until the card is started again */
	CHECK(g_w.ddr50_lost && !g_w.ddr50_failed);
	CHECK(wire_last(WIRE_CRC) < wire_last(WIRE_LINE_RESET)); /* the error, then the reset */

	/* the card is started again as the shell does it: at high speed, and it says why */
	CHECK(dtv_cyw43455_restart(&g_w, NULL) == DTV_CYW43455_OK);
	CHECK(g.power_ups == uploads + 1u && g.firmware_up && !g_w.gone);
	CHECK(g_w.ddr50_failed && !g_w.ddr50_lost);
	CHECK(link_is_high_speed());
	CHECK(log_count("link: DDR50, 400 Mbit/s before overhead (I/O signalling 0)") == 1u);
	CHECK(log_count("link: high speed (DDR50 failed earlier in this boot)") == 1u);
	CHECK(link_lines() == 2u);
	CHECK(run_until(scans_at_least_2, 4000u));
	CHECK(link_is_high_speed());
	CHECK(g.strict_count == 0u && g.mode_mismatch == 0u && g.odd_ddr == 0u);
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
	printf("== a frame goes to the card in one transfer\n");
	scenario_one_transfer();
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
	printf("== the data path answers without the safety net\n");
	scenario_latency();
	printf("== the interrupt is lost: one poll, not two, and it is said\n");
	scenario_latency_poll();
	printf("== the firmware's power save is turned off\n");
	scenario_power_save();
	printf("== macOS: every network heard whole, and nothing by itself\n");
	scenario_macos_heard();
	printf("== macOS: a scan of chosen channels, and its one end whatever happens\n");
	scenario_macos_scan();
	printf("== macOS: a scan in a network, with traffic\n");
	scenario_macos_scan_linked();
	printf("== macOS: the access points asked for, in their order\n");
	scenario_macos_targets();
	printf("== macOS: a link lost is not joined again, and says why\n");
	scenario_macos_link_lost();
	printf("== macOS: the radio off in any state, and on again\n");
	scenario_macos_radio();
	printf("== macOS: the country, a private address, the channels\n");
	scenario_macos_country_address();
	printf("== macOS: the level and the rate, every 5 s\n");
	scenario_macos_levels();
	printf("== macOS: a full table keeps the network in use\n");
	scenario_macos_table_full();
	printf("== macOS: networks that hide their names\n");
	scenario_macos_names();
	printf("== the card stops, and is started again\n");
	scenario_card_stops();
	printf("== macOS: the card stops at any command, and is started again\n");
	scenario_macos_card_stops();
	printf("== macOS: requests in any order\n");
	scenario_macos_any_order();
	printf("== macOS: requests from another thread\n");
	scenario_macos_threads();
	printf("== WPA3 by the firmware: whether it can\n");
	scenario_sae_capability();
	printf("== WPA3 by the firmware: a join, a leave, WPA2 after it\n");
	scenario_sae_join();
	printf("== WPA3 by the firmware: WPA3 or WPA2, and which network\n");
	scenario_sae_choice();
	printf("== WPA3 by the firmware: the joins that fail\n");
	scenario_sae_refused();
	printf("== WPA3 by the firmware: a link lost, a card started again\n");
	scenario_sae_again();
	printf("== WPA3 by the firmware: the password\n");
	scenario_sae_password();
	printf("== the station: M2 repeats the RSN element the firmware sent\n");
	scenario_rsn_sent();
	printf("== a transfer error: the command and data lines are reset\n");
	scenario_line_reset();
	printf("== DDR50: the link proved, and used\n");
	scenario_ddr50();
	printf("== DDR50 off: dtvwifi_ddr=0\n");
	scenario_ddr50_off();
	printf("== DDR50: not offered by the card\n");
	scenario_ddr50_not_card();
	printf("== DDR50: not offered by the host\n");
	scenario_ddr50_not_host();
	printf("== DDR50: the card takes it and does not keep it\n");
	scenario_ddr50_card_drops();
	printf("== the tail of one to three bytes of a transfer\n");
	scenario_ddr50_odd_tail();
	printf("== the buffer data port by the FIFO ops, and a word at a time\n");
	scenario_ddr50_fifo();
	printf("== DDR50: wrong at 1.8 V signalling 0, right at 1\n");
	scenario_ddr50_1v8();
	printf("== DDR50: wrong at both, and not asked again\n");
	scenario_ddr50_failed();
	printf("== DDR50: the upload fails there, and is done again at high speed\n");
	scenario_ddr50_upload();
	printf("== DDR50: a CRC error later, the card started again\n");
	scenario_ddr50_crc_late();
	free(g.bp);
	free(g.tcm);
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
