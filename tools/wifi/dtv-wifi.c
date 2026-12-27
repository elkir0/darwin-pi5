/*
 * dtv-wifi: the command of the darwin-pi5 Wi-Fi driver (kexts/DtvGraphics/DtvWiFi.cpp):
 *
 *   dtv-wifi scan         scan, then print the networks
 *   dtv-wifi join NAME    join a WPA2-PSK network; the passphrase is asked for
 *   dtv-wifi leave        leave the network
 *   dtv-wifi status       the link's state and its counters
 *
 * The passphrase is read from the terminal without echo, or from standard input when that is no
 * terminal: never from the command line or the environment, which other programs can read.  It
 * becomes the PMK here (PBKDF2 with HMAC-SHA1, 4096 rounds over the name: IEEE 802.11-2020
 * J.4.1) and goes no further; 64 hexadecimal digits are the PMK itself.  The driver keeps the PMK
 * in memory for as long as the network is wanted, and nothing keeps it across a boot.
 *
 * Root alone opens the driver.  Built by scripts/build-wifi-tool.sh.
 */
#include <CommonCrypto/CommonCrypto.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "DtvWiFiUserClient.h"

#define PASSPHRASE_MIN 8
#define PASSPHRASE_MAX 63
#define PMK_DIGITS 64
#define PBKDF2_ROUNDS 4096
#define ANSWER_TENTHS 150 /* a scan, or a join with its three tries: 15 s */

/* enum dtv_cyw43455_link_state and enum dtv_cyw43455_refusal, in words. */
static const char *const k_states[] = {"idle", "joining", "joining: the keys", "up",
				       "lost, joined again soon", "refused"};
static const char *const k_refusals[] = {
    "nothing",
    "no network of that name was heard (dtv-wifi scan)",
    "an open network: only WPA2 with a passphrase is supported",
    "a WEP network: only WPA2 with a passphrase is supported",
    "a network with TKIP: only CCMP is supported",
    "a network without WPA2 (WPA3 alone), or that requires protected management frames",
    "the kernel has no random bytes",
    "the firmware refused a command",
    "the access point did not answer",
    "the access point ended the link",
    "the access point does not accept the passphrase",
    "the access point signs other ciphers than it announces: not safe",
    "the access point refused the association",
    "the card stopped answering, or its firmware halted",
};
enum { STATE_UP = 3, STATE_REFUSED = 5 };

static io_connect_t g_driver = IO_OBJECT_NULL;

static const char *
word(const char *const *words, size_t count, uint32_t n)
{
	return n < count ? words[n] : "?";
}
#define STATE(n) word(k_states, sizeof(k_states) / sizeof(k_states[0]), n)
#define REFUSAL(n) word(k_refusals, sizeof(k_refusals) / sizeof(k_refusals[0]), n)

static int
fail(const char *what, kern_return_t kr)
{
	const char *why = kr == kIOReturnBusy		   ? "another request waits"
			  : kr == kIOReturnNotReady	   ? "its firmware does not run"
			  : kr == kIOReturnExclusiveAccess ? "macOS drives it (dtvwifi=2): "
							     "use the Wi-Fi menu"
							   : "see the kernel's log";

	fprintf(stderr, "dtv-wifi: %s: %s (0x%x)\n", what, why, kr);
	return 1;
}

static kern_return_t
call(uint32_t method, const void *in, size_t in_size, void *out, size_t out_size)
{
	size_t got = out_size;
	kern_return_t kr = IOConnectCallStructMethod(g_driver, method, in, in_size, out,
	    out != NULL ? &got : NULL);

	return kr == KERN_SUCCESS && got != out_size ? kIOReturnUnderrun : kr;
}

static bool
status(struct dtv_wifi_uc_status *st)
{
	kern_return_t kr = call(DTV_WIFI_UC_STATUS, NULL, 0, st, sizeof(*st));

	if (kr != KERN_SUCCESS) {
		(void)fail("the driver does not say its state", kr);
	}
	return kr == KERN_SUCCESS;
}

/* A name is whatever a neighbour chose: what is not plain text is printed as \xNN, or it could
 * drive the terminal. */
static void
print_name(const uint8_t *name, uint8_t len)
{
	if (len == 0) {
		printf("(hidden)");
	}
	for (uint8_t i = 0; i < len && i < DTV_WIFI_UC_SSID_MAX; i++) {
		if (name[i] >= 0x20 && name[i] < 0x7f && name[i] != '\\') {
			putchar(name[i]);
		} else {
			printf("\\x%02x", name[i]);
		}
	}
}

static int
do_scan(void)
{
	struct dtv_wifi_uc_status st;
	struct dtv_wifi_uc_table table;
	kern_return_t kr;
	uint32_t before;

	if (!status(&st)) {
		return 1;
	}
	before = st.scans;
	if (!st.scanning && (kr = call(DTV_WIFI_UC_SCAN, NULL, 0, NULL, 0)) != KERN_SUCCESS) {
		return fail("no scan", kr);
	}
	for (int n = 0; n < ANSWER_TENTHS && st.scans == before; n++) {
		usleep(100000);
		if (!status(&st)) {
			return 1;
		}
	}
	if (st.scans == before) {
		fprintf(stderr, "dtv-wifi: the scan does not end; what was heard before:\n");
	}
	kr = call(DTV_WIFI_UC_TABLE, NULL, 0, &table, sizeof(table));
	if (kr != KERN_SUCCESS) {
		return fail("no table", kr);
	}
	printf("%u networks\n", table.total);
	for (uint32_t i = 0; i < table.count && i < DTV_WIFI_UC_SCAN_MAX; i++) {
		const struct dtv_wifi_uc_bss *b = &table.bss[i];

		printf("%4d dBm  channel %3u  %-4s  ", b->rssi, b->channel,
		    (b->security & 4u) != 0   ? "WPA2"
			: (b->security & 2u) != 0 ? "WPA"
			: b->security != 0	  ? "WEP"
						  : "open");
		print_name(b->ssid, b->ssid_len);
		putchar('\n');
	}
	return 0;
}

/* One line from the terminal without echo, or from standard input.  -1 when there is none, when
 * it is too long, or at an interrupt. */
static int
read_secret(char *out, size_t size)
{
	struct termios before, quiet;
	const bool terminal = tcgetattr(STDIN_FILENO, &before) == 0;
	size_t len = 0;
	ssize_t n;
	char c = 0;
	bool good = true;

	if (terminal) {
		quiet = before;
		/* ISIG too: an interrupt must come back here, and the echo with it */
		quiet.c_lflag &= ~(tcflag_t)(ECHO | ISIG);
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) != 0) {
			return -1;
		}
		fprintf(stderr, "passphrase: ");
	}
	while ((n = read(STDIN_FILENO, &c, 1)) == 1 && c != '\n') {
		if (terminal && (cc_t)c == before.c_cc[VINTR]) {
			good = false;
			break;
		}
		if (len + 1 < size) {
			out[len++] = c;
		} else {
			good = false;
		}
	}
	out[len] = '\0';
	if (terminal) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &before);
		fputc('\n', stderr);
	}
	(void)memset_s(&c, sizeof(c), 0, sizeof(c));
	return good && n >= 0 ? (int)len : -1;
}

static int
digit(char c)
{
	return c >= '0' && c <= '9'   ? c - '0'
	       : c >= 'a' && c <= 'f' ? c - 'a' + 10
	       : c >= 'A' && c <= 'F' ? c - 'A' + 10
				      : -1;
}

static bool
make_pmk(const char *secret, size_t len, struct dtv_wifi_uc_join *join)
{
	if (len == PMK_DIGITS) {
		for (size_t i = 0; i < DTV_WIFI_UC_PMK_BYTES; i++) {
			const int high = digit(secret[2 * i]), low = digit(secret[2 * i + 1]);

			if (high < 0 || low < 0) {
				return false;
			}
			join->pmk[i] = (uint8_t)(high << 4 | low);
		}
		return true;
	}
	return len >= PASSPHRASE_MIN && len <= PASSPHRASE_MAX &&
	       CCKeyDerivationPBKDF(kCCPBKDF2, secret, len, join->ssid, join->ssid_len,
		   kCCPRFHmacAlgSHA1, PBKDF2_ROUNDS, join->pmk, sizeof(join->pmk)) == kCCSuccess;
}

static int
do_join(const char *name)
{
	struct dtv_wifi_uc_join join = {.ssid_len = 0};
	struct dtv_wifi_uc_status st;
	char secret[PMK_DIGITS + 2];
	const size_t name_len = strlen(name);
	kern_return_t kr;
	bool good;
	int len;

	if (name_len == 0 || name_len > DTV_WIFI_UC_SSID_MAX) {
		fprintf(stderr, "dtv-wifi: a network's name has 1 to %u bytes\n", DTV_WIFI_UC_SSID_MAX);
		return 2;
	}
	memcpy(join.ssid, name, name_len);
	join.ssid_len = (uint8_t)name_len;
	len = read_secret(secret, sizeof(secret));
	good = len >= 0 && make_pmk(secret, (size_t)len, &join);
	(void)memset_s(secret, sizeof(secret), 0, sizeof(secret));
	if (!good) {
		(void)memset_s(&join, sizeof(join), 0, sizeof(join));
		fprintf(stderr, "dtv-wifi: a passphrase has %d to %d characters, a key %d hexadecimal digits\n",
		    PASSPHRASE_MIN, PASSPHRASE_MAX, PMK_DIGITS);
		return 2;
	}
	kr = call(DTV_WIFI_UC_JOIN, &join, sizeof(join), NULL, 0);
	(void)memset_s(&join, sizeof(join), 0, sizeof(join));
	if (kr != KERN_SUCCESS) {
		return fail("not joined", kr);
	}
	for (int n = 0; n < ANSWER_TENTHS; n++) {
		usleep(100000);
		if (!status(&st)) {
			return 1;
		}
		if (st.state == STATE_UP) {
			printf("joined: channel %u, %d dBm\n", st.channel, st.rssi);
			return 0;
		}
		if (st.state == STATE_REFUSED) {
			fprintf(stderr, "dtv-wifi: not joined: %s\n", REFUSAL(st.refusal));
			return 1;
		}
	}
	fprintf(stderr, "dtv-wifi: not joined yet: %s\n", STATE(st.state));
	return 1;
}

static int
do_status(void)
{
	struct dtv_wifi_uc_status st;
	struct dtv_wifi_uc_counters n;

	if (!status(&st)) {
		return 1;
	}
	printf("link:       %s\n", STATE(st.state));
	if (st.refusal != 0) {
		printf("last end:   %s\n", REFUSAL(st.refusal));
	}
	if (st.channel != 0) {
		printf("channel:    %u, %d dBm at the last scan\n", st.channel, st.rssi);
	}
	printf("scans:      %u%s\n", st.scans, st.scanning ? ", one runs" : "");
	printf("handshake:  %u frames sent, %u received, %u with a bad signature\n", st.eapol_sent,
	    st.eapol_received, st.mic_failures);
	printf("closed port: %u frames not sent, %u not taken\n", st.data_blocked_tx,
	    st.data_blocked_rx);
	printf("joins:      %u, %u of them again; %u leaves\n", st.joins, st.rejoins, st.leaves);
	/* an older driver does not have them */
	if (call(DTV_WIFI_UC_COUNTERS, NULL, 0, &n, sizeof(n)) != KERN_SUCCESS) {
		return 0;
	}
	printf("since the link last came up:\n");
	printf("interrupts: %u, %u passes with the card still asserting after\n", n.irqs, n.irq_held);
	printf("wakes:      %u by the card, %u by something to send or do, %u by the 100 ms poll\n",
	    n.wakes_irq, n.wakes_work, n.wakes_poll);
	printf("late:       %u polls that found frames the interrupt had not announced\n", n.late);
	printf("frames:     %u in, %u out; %u waits for a credit, %u received and dropped\n", n.rx_data,
	    n.tx_data, n.credit_waits, n.data_dropped);
	printf("power save: %d, the firmware had %d (0: off; -1: not known)\n", n.power_save,
	    n.power_save_found);
	return 0;
}

static int
usage(void)
{
	fprintf(stderr, "usage: dtv-wifi scan | join NAME | leave | status\n");
	return 2;
}

int
main(int argc, char **argv)
{
	io_service_t service;
	kern_return_t kr;
	int rc;

	if (argc < 2 || argc != (strcmp(argv[1], "join") == 0 ? 3 : 2)) {
		return usage();
	}
	service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("DtvWiFi"));
	if (service == IO_OBJECT_NULL) {
		fprintf(stderr, "dtv-wifi: there is no Wi-Fi driver (the boot argument dtvwifi=1)\n");
		return 1;
	}
	kr = IOServiceOpen(service, mach_task_self(), 0, &g_driver);
	IOObjectRelease(service);
	if (kr != KERN_SUCCESS) {
		if (geteuid() != 0) {
			fprintf(stderr, "dtv-wifi: root alone opens the driver\n");
			return 1;
		}
		return fail("the driver does not open", kr);
	}
	if (strcmp(argv[1], "scan") == 0) {
		rc = do_scan();
	} else if (strcmp(argv[1], "join") == 0) {
		rc = do_join(argv[2]);
	} else if (strcmp(argv[1], "status") == 0) {
		rc = do_status();
	} else if (strcmp(argv[1], "leave") == 0) {
		kr = call(DTV_WIFI_UC_LEAVE, NULL, 0, NULL, 0);
		rc = kr == KERN_SUCCESS ? 0 : fail("not left", kr);
	} else {
		rc = usage();
	}
	IOServiceClose(g_driver);
	return rc;
}
