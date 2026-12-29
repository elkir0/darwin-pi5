/*
 * tests/bt_host.c: the Bluetooth core of kexts/DtvGraphics (dtv_bt.c) over a strict fake.
 *
 * This file includes dtv_bt.c itself and runs it over a fake of what the board gives it:
 *   - a 16550A UART with its registers four bytes apart (a brcm,bcm7271-uart): the divisor latch,
 *     the FIFOs of the depth the scenario picks, the line status and its error bits, the modem
 *     lines, the internal loopback, automatic flow control, and its interrupt as the kernel gives
 *     it (a level-triggered GIC SPI, masked before the handler runs);
 *   - a fake CYW43455: an H4 peer on the line that answers the commands of the bring-up as the
 *     chip does, with a latency and the silence after Launch_RAM, that refuses what the scenario
 *     asks, that can be absent or keep CTS low, that drops the voice route on a reset, and that
 *     sends what each scenario wants in pieces, in storms, or past the receive ring;
 *   - the pin controller and the GPIO controller as plain words, the board's revision and MAC,
 *     the firmware as a .hcd of bytes of its own.
 *
 * The fake's clock moves only in the delays, as the Wi-Fi's does, and a delay is cut in slices of
 * 50 us while bytes are on the line: the interrupt is taken in them, as it would be on another
 * processor while the thread sleeps.
 *
 * The fake is strict on purpose and fails the test on what the real device refuses or on a use
 * that would be a bug: a register access out of its window or misaligned, the receive register
 * read with an empty FIFO, a log line under the UART's lock, a write of a GPIO or pin-controller
 * word without the shared lock, a lock taken twice or released unheld, the interrupt line
 * unmasked while it is not masked, a command that is not H4, two million register accesses
 * without a delay (a busy loop).  Every check prints one line on failure; the last line is
 * "N checks, F failed".
 *
 * Nothing proprietary enters the tests: the firmware the fake serves is a .hcd of its own.
 */

#include "dtv_bt.c"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- The checks ------------------------------------------------------------------------------ */

static unsigned checks, failed;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		if (!(condition)) {                                                                \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                \
			failed++;                                                                  \
		} else {                                                                           \
			checks++;                                                                  \
		}                                                                                  \
	} while (0)

/* What the real device refuses, or a use that would be a bug: the run stops here. */
static void strict(const char *fmt, ...)
{
	va_list ap;

	printf("FAIL strict: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	(void)fflush(stdout);
	abort();
}

static void case_begin(const char *name)
{
	printf("== %s\n", name);
}

/* ---- The log of the fake ----------------------------------------------------------------------
 */

static char log_text[256 * 1024];
static size_t log_len;
static unsigned log_lines;
static bool log_under_lock;

static void fake_log(void *ctx, const char *fmt, va_list ap)
{
	char line[256];
	int n;

	(void)ctx;
	if (log_under_lock) {
		strict("a log line under the UART's lock");
	}
	n = vsnprintf(line, sizeof(line), fmt, ap);
	if (n < 0 || (size_t)n >= sizeof(line)) {
		strict("a log line of %d bytes, over what the caller's buffer takes", n);
	}
	if (log_len + (size_t)n + 2u > sizeof(log_text)) {
		strict("the log of the fake is full: a line per packet?");
	}
	memcpy(log_text + log_len, line, (size_t)n);
	log_len += (size_t)n;
	log_text[log_len++] = '\n';
	log_text[log_len] = '\0';
	log_lines++;
}

static bool log_has(const char *needle)
{
	return strstr(log_text, needle) != NULL;
}

static unsigned log_count(const char *needle)
{
	unsigned n = 0;
	const char *p = log_text;

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p++;
	}
	return n;
}

static void log_reset(void)
{
	log_text[0] = '\0';
	log_len = 0;
	log_lines = 0;
}

/* ---- The knobs of a scenario ------------------------------------------------------------------
 */

static struct {
	uint32_t
	    revision;	/* the firmware's board revision word: 0xd04171 is a Pi 5 rev 1.1, a D0 */
	uint8_t mac[6]; /* the Ethernet port's, most significant byte first */
	const uint8_t *hcd; /* the firmware blob, or NULL for none */
	uint32_t hcd_size;
	bool blob_refused;	/* dtv_platform_blob answers an errno, not ENOENT */
	bool irq_refused;	/* dtv_platform_spi_irq fails */
	bool no_interrupt;	/* the line is armed and never fires */
	bool freeze_clock;	/* the fake's clock does not move: the waits end by their counts */
	int uart_depth;		/* the UART's FIFO: 16, 32 or 64 */
	bool loopback;		/* the UART loops its transmitter to its receiver */
	bool require_shared;	/* a GPIO or pin-controller word is written under the shared lock */
	uint32_t interleave_at; /* the Wi-Fi driver changes WL_ON right after this unlocked read of
				   the GPIO data word */
	bool wifi_wl_on;
	uint32_t accesses; /* register accesses since the last delay */
	bool chip_present;
	bool chip_cts_low;	/* the chip keeps CTS low: the transmitter waits */
	bool chip_ignores_rts;	/* the chip goes on sending with RTS low: the receive FIFO overflows
				 */
	bool chip_refuses_baud; /* the ROM refuses 3 Mbaud: the download goes at 115200 */
	bool chip_drops_sco;	/* an HCI_Reset drops the voice route */
	bool chip_ram_silent;	/* once the firmware is in RAM, an HCI_Reset is never answered */
	uint32_t chip_refused_opcode; /* the one command the chip refuses */
	uint8_t chip_refused_status;
	bool chip_refuses_sco_write;
	bool chip_never_answers_sco; /* the voice route is written and never acknowledged */
	uint64_t chip_latency_us;    /* between a command and its event */
	uint8_t chip_id;	     /* what 0xfc79 answers before the rewrite */
	bool chip_fails_chip_query;  /* 0xfc79 answers an error */
	uint32_t abort_at_tx; /* the port's client is gone when this many bytes more were sent */
	atomic_uint progress; /* moved by every slice of the delays: the clock of another thread */
	atomic_uint bt_on_writes; /* mirrored for another thread: the power cycle of a reload */
	atomic_bool power_cycle_waits; /* the power cycle stands still until this is false */
} g;

/* ---- The fake UART ----------------------------------------------------------------------------
 */

#define UART_BYTES 0x20u
#define PIN_BYTES 0x30u
#define GPIO_BYTES 0x40u
#define FIFO_MAX 64u
#define SLICE_US 50u /* a delay is cut in slices of this while bytes are on the line */
#define WL_ON_BIT (1u << 28)
#define BT_ON_BIT (1u << DTV_BT_ON)

static struct {
	uint32_t uart[UART_BYTES / 4];
	uint32_t pin[PIN_BYTES / 4];
	uint32_t gpio[GPIO_BYTES / 4];
	/* the registers of the line */
	uint8_t ier, lcr, mcr, fcr, dll, dlh;
	bool fifo_on;
	bool oe; /* a byte was lost in the receive FIFO: said by the next read of the line status */
	/* the transmit FIFO and the line */
	uint8_t tx[FIFO_MAX];
	uint32_t tx_count;
	uint64_t next_tx_ns; /* when the next byte leaves the transmitter */
	/* the receive FIFO, with the rank of each byte on the line: nothing may skip or repeat */
	uint8_t rx[FIFO_MAX];
	uint64_t rx_rank[FIFO_MAX];
	uint32_t rx_head, rx_count;
	uint64_t line_rank, popped_rank;
	bool line_lost;
	uint64_t rx_timeout_ns; /* when the receive timeout is due for what is below the trigger */
	bool rts_low;		/* automatic flow control dropped RTS at the receive trigger */
	uint32_t flow_slack; /* the bytes the chip still sends after RTS drops, before it pauses */
	uint32_t held;	     /* bytes the line held while RTS was low */
	/* what the chip sends, at the rate of the line */
	struct {
		uint64_t at_ns;
		uint8_t byte;
	} line[65536];
	uint32_t line_head, line_count;
	/* the clock: nanoseconds, moved by the delays */
	uint64_t now_ns;
	uint64_t
	    line_last_ns; /* when the line is free again: the last byte queued will have passed */
	/* the interrupt, as the kernel gives it */
	bool armed, masked, to_deliver;
	uint32_t delivered, unmasked, unmasked_asserting, wakes;
	/* what the scenarios look at */
	uint32_t bt_on_writes, data_reads;
	bool bt_on_driven, wifi_pending;
	uint64_t bt_on_low_ns, bt_on_high_ns;
	bool interleaved;
} u;

static uint8_t line_log[1u << 20]; /* every byte the line gave the FIFO, by rank */
static pthread_mutex_t hw_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t shared_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned hw_held, shared_held;

static struct dtv_bt core;

static uint64_t fake_clock_us(void)
{
	return u.now_ns / 1000u;
}

static bool cts_asserted(void)
{
	return g.chip_present && !g.chip_cts_low;
}

/* A start bit, eight, a stop bit: at the rate of the divisor. */
static uint64_t byte_time_ns(void)
{
	uint32_t div = (uint32_t)u.dll | ((uint32_t)u.dlh << 8);

	if (div == 0u) {
		return 1000000000ull; /* the line is not set: nothing moves */
	}
	return 1000000000ull * 10ull / (DTV_BT_CLOCK_HZ / (16ull * div));
}

/* ---- The fake chip --------------------------------------------------------------------------- */

#define CHIP_PARAMS_MAX 255u

static struct {
	/* the stream from the host, parsed as H4 */
	uint8_t at, plen, got;
	uint16_t opcode;
	uint8_t params[CHIP_PARAMS_MAX];
	uint32_t data_at, data_left; /* inside a packet of ACL data */
	/* its state */
	uint8_t bdaddr[6];
	uint8_t sco_route[5];
	bool ram;		  /* the firmware runs in RAM */
	bool minidriver;	  /* the download mode */
	uint64_t silent_until_ns; /* after Launch_RAM: no answer meanwhile */
	/* what it was told, for the checks */
	struct {
		uint16_t opcode;
		uint8_t plen;
	} records[DTV_BT_HCD_RECORDS_MAX];
	uint32_t record_count;
	uint32_t resets, launches, baud_writes, address_writes, sco_writes, unknown, commands;
	uint8_t stream[1 << 17]; /* everything the host sent, in order */
	uint32_t stream_len;
} chip;

static void chip_event(const uint8_t *bytes, uint32_t n, uint64_t latency_us);

static void chip_complete(uint16_t opcode, uint8_t status, const uint8_t *params, uint8_t n)
{
	uint8_t event[7 + CHIP_PARAMS_MAX];

	event[0] = DTV_BT_H4_EVENT;
	event[1] = DTV_BT_HCI_EVENT_COMPLETE;
	event[2] = (uint8_t)(4u + n);
	event[3] = 1u; /* one more command may be sent */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = status;
	memcpy(event + 7, params, n);
	chip_event(event, 7u + n, g.chip_latency_us);
}

static void chip_command(uint16_t opcode, const uint8_t *params, uint8_t plen)
{
	uint8_t p[8];

	chip.commands++;
	if (u.now_ns < chip.silent_until_ns) {
		return; /* the RAM firmware boots: nothing answers */
	}
	/* the one command the scenario refuses */
	if (g.chip_refused_opcode == opcode && g.chip_refused_opcode != 0u) {
		chip_complete(opcode, g.chip_refused_status, NULL, 0u);
		return;
	}
	/* the download mode takes any record and acknowledges it */
	if (chip.minidriver && opcode != DTV_BT_HCI_VSC_LAUNCH_RAM) {
		if (chip.record_count >= DTV_BT_HCD_RECORDS_MAX) {
			strict("the fake chip was given more records than a .hcd may have");
		}
		chip.records[chip.record_count].opcode = opcode;
		chip.records[chip.record_count].plen = plen;
		chip.record_count++;
		chip_complete(opcode, 0u, NULL, 0u);
		return;
	}
	switch (opcode) {
	case DTV_BT_HCI_RESET:
		chip.resets++;
		if (g.chip_ram_silent && chip.ram) {
			return; /* the firmware in RAM went silent */
		}
		if (g.chip_drops_sco) {
			chip.sco_route[0] = 0u;
		}
		chip_complete(opcode, 0u, NULL, 0u);
		break;
	case DTV_BT_HCI_READ_LOCAL_VERSION:
		p[0] = 0x0cu; /* HCI 4.1, in the fake */
		p[1] = 0x11u;
		p[2] = 0x22u; /* HCI revision 0x2211 */
		p[3] = 0x0cu; /* LMP 4.1 */
		p[4] = 0x0fu;
		p[5] = 0x00u; /* the manufacturer, 0x000f */
		p[6] = 0x07u;
		p[7] = 0x42u; /* LMP subversion 0x4207 */
		chip_complete(opcode, 0u, p, 8u);
		break;
	case DTV_BT_HCI_READ_BUFFER_SIZE:
		p[0] = 0x0bu;
		p[1] = 0x02u; /* 523 bytes of ACL */
		p[2] = 0x3cu; /* 60 of SCO */
		p[3] = 0x08u;
		p[4] = 0x00u; /* 8 ACL packets */
		p[5] = 0x04u;
		p[6] = 0x00u; /* 4 SCO packets */
		chip_complete(opcode, 0u, p, 7u);
		break;
	case DTV_BT_HCI_READ_BD_ADDR:
		chip_complete(opcode, 0u, chip.bdaddr, 6u);
		break;
	case DTV_BT_HCI_LE_READ_LOCAL_FEATURES:
		memset(p, 0, 8);
		p[1] = 0x09u; /* the 2 M PHY (bit 8) and the coded PHY (bit 11) */
		chip_complete(opcode, 0u, p, 8u);
		break;
	case DTV_BT_HCI_LE_CREATE_CONNECTION_CANCEL:
		/* the connection complete after it is the scenario's */
		chip_complete(opcode, 0u, NULL, 0u);
		break;
	case DTV_BT_HCI_VSC_UPDATE_BAUD_RATE:
		if (g.chip_refuses_baud && !chip.ram) {
			chip_complete(opcode, 0x01u, NULL,
				      0u); /* unknown HCI command, in the ROM only */
			break;
		}
		chip.baud_writes++;
		chip_complete(opcode, 0u, NULL, 0u);
		break;
	case DTV_BT_HCI_VSC_WRITE_BD_ADDR:
		chip.address_writes++;
		for (uint32_t i = 0; i < 6u; i++) {
			/* taken least significant byte first, kept most significant first */
			chip.bdaddr[5u - i] = params[i];
		}
		chip_complete(opcode, 0u, NULL, 0u);
		break;
	case DTV_BT_HCI_VSC_READ_SCO_ROUTE:
		chip_complete(opcode, 0u, chip.sco_route, 5u);
		break;
	case DTV_BT_HCI_VSC_WRITE_SCO_ROUTE:
		chip.sco_writes++;
		if (g.chip_refuses_sco_write) {
			chip_complete(opcode, 0x12u, NULL, 0u); /* invalid command parameters */
			break;
		}
		memcpy(chip.sco_route, params, 5u);
		if (!g.chip_never_answers_sco) {
			chip_complete(opcode, 0u, NULL, 0u);
		}
		break;
	case DTV_BT_HCI_VSC_DOWNLOAD_MINIDRIVER:
		chip.minidriver = true;
		chip_complete(opcode, 0u, NULL, 0u);
		break;
	case DTV_BT_HCI_VSC_LAUNCH_RAM:
		chip.launches++;
		chip_complete(opcode, 0u, NULL, 0u);
		chip.minidriver = false;
		chip.ram = true;
		chip.silent_until_ns = u.now_ns + 200000000ull; /* 200 ms of boot */
		break;
	case DTV_BT_HCI_VSC_READ_CHIP_ID:
		if (g.chip_fails_chip_query) {
			chip_complete(opcode, 0x01u, NULL, 0u);
			break;
		}
		p[0] = g.chip_id;
		p[1] = 0x10u; /* a build */
		p[2] = 0x02u;
		memset(p + 3, 0, 4);
		chip_complete(opcode, 0u, p, 7u);
		break;
	default:
		chip.unknown++;
		chip_complete(opcode, 0x01u, NULL, 0u); /* unknown HCI command */
		break;
	}
}

/* A byte from the host on the line: the H4 stream of its commands. */
static void chip_byte(uint8_t byte)
{
	if (chip.stream_len >= sizeof(chip.stream)) {
		strict("the fake chip's record of the host's stream is full");
	}
	chip.stream[chip.stream_len++] = byte;
	if (!g.chip_present) {
		return; /* nothing is there to hear it */
	}
	if (chip.data_at != 0u) { /* handle, length, then as many bytes */
		if (chip.data_at < 5u) {
			chip.data_left = chip.data_at == 3u ? byte
					 : chip.data_at == 4u
					     ? chip.data_left | ((uint32_t)byte << 8)
					     : 0u;
			chip.data_at++;
		} else {
			chip.data_left--;
		}
		if (chip.data_at == 5u && chip.data_left == 0u) {
			chip.data_at = 0u;
		}
		return;
	}
	if (chip.at == 0u && byte == DTV_BT_H4_ACL) {
		chip.data_at = 1u;
		return;
	}
	if (chip.at == 0u) {
		if (byte != DTV_BT_H4_COMMAND) {
			strict(
			    "the host sent 0x%02x at a boundary, which is not an H4 command type",
			    byte);
		}
		chip.at = 1u;
		return;
	}
	if (chip.at < 4u) { /* the header: type, opcode, length */
		chip.at++;
		if (chip.at == 2u) {
			chip.opcode = byte;
		} else if (chip.at == 3u) {
			chip.opcode = (uint16_t)(chip.opcode | ((uint16_t)byte << 8));
		} else {
			chip.plen = byte;
			chip.got = 0u;
			if (byte == 0u) {
				chip.at = 0u;
				chip_command(chip.opcode, chip.params, 0u);
			}
		}
		return;
	}
	chip.params[chip.got++] = byte;
	if (chip.got == chip.plen) {
		chip.at = 0u;
		chip_command(chip.opcode, chip.params, chip.plen);
	}
}

/* What the chip sends: on the line at its rate, after the latency, behind what it is still
 * sending: the line is serial, and two events queued at once do not interleave. */
static void chip_event(const uint8_t *bytes, uint32_t n, uint64_t latency_us)
{
	uint64_t at = u.now_ns + latency_us * 1000ull;

	if (at < u.line_last_ns) {
		at = u.line_last_ns;
	}

	for (uint32_t i = 0; i < n; i++) {
		uint32_t slot;

		if (u.line_count >= sizeof(u.line) / sizeof(u.line[0])) {
			strict("the line of the fake is full: %u bytes waiting", u.line_count);
		}
		slot = (u.line_head + u.line_count) % (sizeof(u.line) / sizeof(u.line[0]));
		u.line[slot].at_ns = at;
		u.line[slot].byte = bytes[i];
		u.line_count++;
		at += byte_time_ns();
	}
	u.line_last_ns = at;
}

/* ---- The line, between the chip and the UART --------------------------------------------------
 */

static void interrupt_deliver(void);

static void rx_push(uint8_t byte)
{
	if (u.rx_count >= (uint32_t)g.uart_depth) {
		/* the new byte is lost, as a 16550A does: the status says so at its next read */
		u.line_rank++;
		u.line_lost = true;
		u.oe = true;
		return;
	}
	{
		uint32_t slot = (u.rx_head + u.rx_count) % FIFO_MAX;

		u.rx[slot] = byte;
		if (u.line_rank < sizeof(line_log)) {
			line_log[u.line_rank] = byte;
		}
		u.rx_rank[slot] = u.line_rank++;
	}
	u.rx_count++;
	u.rx_timeout_ns = u.now_ns + 4ull * byte_time_ns();
	if ((u.mcr & DTV_BT_MCR_AFE) != 0u && u.rx_count >= (uint32_t)g.uart_depth / 2u &&
	    !u.rts_low) {
		u.rts_low = true;
		u.flow_slack = 4u;
	}
}

/* Moves what the clock allows: the transmitter's out, the chip's in. */
static void line_pump(void)
{
	while (u.tx_count != 0u && cts_asserted() && u.next_tx_ns <= u.now_ns) {
		uint8_t byte = u.tx[0];

		memmove(u.tx, u.tx + 1, --u.tx_count);
		u.next_tx_ns += byte_time_ns();
		if ((u.mcr & DTV_BT_MCR_LOOP) != 0u) {
			if (g.loopback) {
				rx_push(byte);
			}
		} else {
			chip_byte(byte);
		}
	}
	if (u.tx_count == 0u) {
		u.next_tx_ns = u.now_ns + byte_time_ns();
	}
	while (u.line_count != 0u) {
		uint32_t slot = u.line_head % (sizeof(u.line) / sizeof(u.line[0]));

		if (u.line[slot].at_ns > u.now_ns) {
			break;
		}
		/* Automatic flow control: with RTS low at the receive trigger, the chip pauses
		 * within a few bytes (one that ignores it goes on, and the FIFO overflows). */
		if (u.rts_low && !g.chip_ignores_rts) {
			if (u.flow_slack == 0u) {
				u.held++;
				break;
			}
			u.flow_slack--;
		}
		rx_push(u.line[slot].byte);
		u.line_head++;
		u.line_count--;
	}
}

/* Whether the UART asserts its interrupt: a condition pending and enabled. */
static bool uart_asserting(void)
{
	bool rx_pending = u.rx_count != 0u && (u.rx_count >= (uint32_t)g.uart_depth / 2u ||
					       u.now_ns >= u.rx_timeout_ns);

	if ((u.ier & DTV_BT_IER_LINE) != 0u && u.oe) {
		return true;
	}
	if ((u.ier & DTV_BT_IER_RX) != 0u && rx_pending) {
		return true;
	}
	return (u.ier & DTV_BT_IER_TX) != 0u && u.tx_count == 0u;
}

/* The kernel's line: armed, level-triggered, masked before the handler runs. */
static void line_eval(void)
{
	if (u.armed && !u.masked && uart_asserting()) {
		u.masked = true;
		u.to_deliver = true;
	}
}

static void fake_handler(void *ctx, uint32_t spi)
{
	bool wake;

	(void)ctx;
	(void)spi;
	pthread_mutex_lock(&hw_mutex);
	hw_held++;
	log_under_lock = true;
	wake = dtv_bt_interrupt_locked(&core);
	log_under_lock = false;
	hw_held--;
	pthread_mutex_unlock(&hw_mutex);
	u.delivered++;
	if (wake) {
		u.wakes++; /* the shell's thread is woken */
	}
}

/* The handler runs when the thread does not hold the UART's lock, as on another processor. */
static void interrupt_deliver(void)
{
	if (u.to_deliver && !g.no_interrupt) {
		u.to_deliver = false;
		fake_handler(NULL, DTV_BT_SPI);
	}
}

static uint32_t lsr_read(void)
{
	uint32_t value = 0u;

	if (u.rx_count != 0u) {
		value |= DTV_BT_LSR_DATA;
	}
	if (u.oe) {
		value |= DTV_BT_LSR_OVERRUN;
		u.oe = false;
	}
	if (u.tx_count == 0u) {
		value |= DTV_BT_LSR_THRE | DTV_BT_LSR_IDLE;
	}
	return value;
}

static uint32_t iir_read(void)
{
	uint32_t fifo = (u.fcr & 1u) != 0u ? 0xc0u : 0u; /* the FIFOs are on */

	if (!uart_asserting()) {
		return fifo | DTV_BT_IIR_PENDING;
	}
	if ((u.ier & DTV_BT_IER_LINE) != 0u && u.oe) {
		return fifo | 0x06u; /* the receiver line status */
	}
	if ((u.ier & DTV_BT_IER_RX) != 0u && u.rx_count != 0u) {
		return fifo | (u.rx_count >= (uint32_t)g.uart_depth / 2u
				   ? 0x08u
				   : 0x0cu); /* data, or its timeout */
	}
	return fifo | 0x04u; /* the transmitter empty */
}

static void thr_write(uint8_t byte)
{
	if (g.abort_at_tx != 0u && --g.abort_at_tx == 0u) {
		dtv_bt_abort(&core);
	}
	if (u.tx_count >= (uint32_t)g.uart_depth) {
		/* the transmitter's last byte is overwritten: what a too deep guess of the probe
		 * loses */
		u.tx[u.tx_count - 1u] = byte;
		return;
	}
	u.tx[u.tx_count++] = byte;
	if (u.tx_count == 1u) {
		u.next_tx_ns = u.now_ns + byte_time_ns();
	}
}

static void gpio_write(uint32_t idx, uint32_t val)
{
	uint32_t before = u.gpio[idx];

	if (g.require_shared && shared_held == 0u) {
		strict("a GPIO word is written without the lock the Wi-Fi driver shares");
	}
	u.gpio[idx] = val;
	if (idx == 1u) { /* the data register */
		u.bt_on_writes++;
		(void)atomic_fetch_add(&g.bt_on_writes, 1u);
		while (atomic_load(&g.power_cycle_waits)) {
			(void)0;
		}
		if ((val & BT_ON_BIT) == 0u && !u.bt_on_driven) {
			u.bt_on_low_ns = u.now_ns; /* driven for the first time, low */
		}
		if ((before & BT_ON_BIT) == 0u && (val & BT_ON_BIT) != 0u) {
			u.bt_on_high_ns = u.now_ns;
			/* the half leaves reset: what the ROM starts with, nothing of the firmware
			 */
			chip.at = 0u;
			chip.ram = false;
			chip.minidriver = false;
			chip.silent_until_ns = 0u;
			chip.sco_route[0] = 0u;
			chip.stream_len = 0u;
		}
		u.bt_on_driven = true;
	}
}

static uint32_t uart_read(uint32_t idx)
{
	uint8_t byte;

	switch (idx) {
	case 0u: /* RBR, or the divisor's low byte */
		if ((u.lcr & DTV_BT_LCR_DLAB) != 0u) {
			return u.dll;
		}
		if (u.rx_count == 0u) {
			strict("the receive register is read with an empty FIFO");
		}
		uint64_t rank = u.rx_rank[u.rx_head];

		byte = u.rx[u.rx_head];
		if (rank < u.popped_rank) {
			strict("the receive FIFO gives the byte of rank %llu again, after %llu: "
			       "the fake's "
			       "line repeats",
			       (unsigned long long)rank, (unsigned long long)u.popped_rank - 1u);
		}
		u.popped_rank = rank + 1u;
		if (u.rts_low && u.rx_count <= (uint32_t)g.uart_depth / 2u) {
			u.rts_low = false; /* below the trigger: RTS rises, and the chip goes on */
		}
		u.rx_head = (u.rx_head + 1u) % FIFO_MAX;
		u.rx_count--;
		return byte;
	case 1u: /* IER, or the divisor's high byte */
		return (u.lcr & DTV_BT_LCR_DLAB) != 0u ? u.dlh : u.ier;
	case 2u: /* IIR */
		return iir_read();
	case 3u:
		return u.lcr;
	case 4u:
		return u.mcr;
	case 5u:
		return lsr_read();
	case 6u:
		return cts_asserted() ? DTV_BT_MSR_CTS : 0u;
	default:
		strict("a read of the UART at %#x, which it does not have", idx * 4u);
		return 0u;
	}
}

static void uart_write(uint32_t idx, uint32_t val)
{
	val &= 0xffu;
	switch (idx) {
	case 0u:
		if ((u.lcr & DTV_BT_LCR_DLAB) != 0u) {
			u.dll = (uint8_t)val;
		} else {
			thr_write((uint8_t)val);
		}
		break;
	case 1u:
		if ((u.lcr & DTV_BT_LCR_DLAB) != 0u) {
			u.dlh = (uint8_t)val;
		} else {
			u.ier = (uint8_t)(val & 0x07u);
		}
		break;
	case 2u: /* FCR */
		u.fcr = (uint8_t)val;
		if ((val & 2u) != 0u) {
			/* the receive FIFO is cleared: what it held is dropped, as the core means
			 * it */
			u.rx_count = 0u;
			u.line_lost = true;
		}
		if ((val & 4u) != 0u) {
			u.tx_count = 0u;
		}
		break;
	case 3u:
		u.lcr = (uint8_t)val;
		break;
	case 4u:
		u.mcr = (uint8_t)(val & 0x3fu);
		break;
	default:
		strict("a write of the UART at %#x, which it does not have", idx * 4u);
	}
	line_eval();
}

/* ---- The ops of the fake --------------------------------------------------------------------- */

static void access_tick(void)
{
	if (++g.accesses > 2000000u) {
		strict("two million register accesses without a delay: a busy loop");
	}
}

static volatile void *fake_map(void *ctx, uint64_t phys, uint32_t size)
{
	(void)ctx;
	switch (phys) {
	case DTV_BT_UART_PA:
		if (size != DTV_BT_UART_SIZE) {
			strict("the UART is mapped for %u bytes, not %u", size, DTV_BT_UART_SIZE);
		}
		return u.uart;
	case DTV_BT_PINCTRL_PA:
		if (size != DTV_BT_PINCTRL_SIZE) {
			strict("the pin controller is mapped for %u bytes", size);
		}
		return u.pin;
	case DTV_BT_GPIO_PA:
		if (size != DTV_BT_GPIO_SIZE) {
			strict("the GPIO controller is mapped for %u bytes", size);
		}
		return u.gpio;
	default:
		strict("a window at %llx, which the board does not have", (unsigned long long)phys);
		return NULL;
	}
}

static uint32_t index_in(volatile void *win, uint32_t off, uint32_t bytes)
{
	(void)win;
	if ((off & 3u) != 0u || off >= bytes) {
		strict("a register at %#x in a window of %u bytes, or misaligned", off, bytes);
	}
	access_tick();
	return off / 4u;
}

/* The Wi-Fi driver's change of WL_ON, at the read the scenario names: between the read and the
 * write of a word Bluetooth changes without the shared lock, it is undone by that write. */
/* Called at every access of the GPIO words: the change a read armed lands before the access
 * goes on -- unless the access is under the shared lock, when the Wi-Fi driver would be waiting
 * for it: the change then waits for the next access that is not. */
static void wifi_interleave(void)
{
	if (u.wifi_pending && shared_held == 0u) {
		u.wifi_pending = false;
		u.interleaved = true;
		u.gpio[1] = (u.gpio[1] & ~WL_ON_BIT) | (g.wifi_wl_on ? WL_ON_BIT : 0u);
	}
}

static uint32_t fake_rd32(void *ctx, volatile void *win, uint32_t off)
{
	uint32_t idx;

	(void)ctx;
	if (win == u.uart) {
		idx = index_in(win, off, UART_BYTES);
		return uart_read(idx);
	}
	if (win == u.gpio) {
		idx = index_in(win, off, GPIO_BYTES);
		wifi_interleave();
		if (idx == 1u && shared_held == 0u && ++u.data_reads == g.interleave_at) {
			u.wifi_pending = true;
		}
	} else if (win == u.pin) {
		idx = index_in(win, off, PIN_BYTES);
	} else {
		strict("a read of a window the fake did not map");
		return 0u;
	}
	return ((const uint32_t *)win)[idx];
}

static void fake_wr32(void *ctx, volatile void *win, uint32_t off, uint32_t val)
{
	uint32_t idx;

	(void)ctx;
	if (win == u.uart) {
		idx = index_in(win, off, UART_BYTES);
		uart_write(idx, val);
	} else if (win == u.gpio) {
		idx = index_in(win, off, GPIO_BYTES);
		wifi_interleave();
		gpio_write(idx, val);
	} else if (win == u.pin) {
		idx = index_in(win, off, PIN_BYTES);
		if (g.require_shared && shared_held == 0u) {
			strict("a pin-controller word is written without the lock the Wi-Fi driver "
			       "shares");
		}
		((uint32_t *)win)[idx] = val;
	} else {
		strict("a write of a window the fake did not map");
	}
}

static void fake_shared_lock(void *ctx)
{
	(void)ctx;
	if (shared_held++ != 0u) {
		strict("the shared lock is taken twice");
	}
	pthread_mutex_lock(&shared_mutex);
}

static void fake_shared_unlock(void *ctx)
{
	(void)ctx;
	if (shared_held == 0u) {
		strict("the shared lock is released unheld");
	}
	shared_held--;
	pthread_mutex_unlock(&shared_mutex);
}

static void fake_hw_lock(void *ctx)
{
	(void)ctx;
	if (hw_held++ != 0u) {
		strict("the UART's lock is taken twice");
	}
	pthread_mutex_lock(&hw_mutex);
	log_under_lock = true;
}

static void fake_hw_unlock(void *ctx)
{
	(void)ctx;
	if (hw_held == 0u) {
		strict("the UART's lock is released unheld");
	}
	hw_held--;
	log_under_lock = hw_held != 0u;
	pthread_mutex_unlock(&hw_mutex);
	/* the interrupt that waited for the lock: taken now, as on another processor */
	if (hw_held == 0u) {
		interrupt_deliver();
	}
}

static int fake_irq_arm(void *ctx)
{
	(void)ctx;
	if (g.irq_refused) {
		return ENODEV;
	}
	u.armed = true;
	u.masked = false;
	return 0;
}

static void fake_irq_unmask(void *ctx)
{
	(void)ctx;
	if (!u.armed || !u.masked) {
		strict("the interrupt line is unmasked while it is not masked");
	}
	u.masked = false;
	u.unmasked++;
	if (uart_asserting()) {
		/* what the hardware does: the interrupt comes back at once */
		u.unmasked_asserting++;
		line_eval();
	}
}

static int fake_blob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size)
{
	(void)ctx;
	if (strcmp(name, DTV_BT_BLOB_NAME) != 0) {
		strict("a blob is asked for as \"%s\", not as " DTV_BT_BLOB_NAME, name);
	}
	if (g.blob_refused) {
		return EIO;
	}
	if (g.hcd == NULL) {
		return ENOENT;
	}
	*bytes = g.hcd;
	*size = g.hcd_size;
	return 0;
}

static int fake_board_revision(void *ctx, uint32_t *revision)
{
	(void)ctx;
	*revision = g.revision;
	return 0;
}

static int fake_board_mac(void *ctx, uint8_t mac[6])
{
	(void)ctx;
	memcpy(mac, g.mac, 6u);
	return 0;
}

static void fake_sleep(void *ctx, uint32_t us)
{
	uint64_t left = us;

	(void)ctx;
	g.accesses = 0;
	/* an interrupt that waits is taken before the delay, as a thread of its own would */
	interrupt_deliver();
	while (left != 0u) {
		uint32_t step;
		/* bytes on the line or in the transmitter: slices, that the interrupt may be taken
		 * between them; nothing to move: the whole of what is left, a second at the most */
		if (u.line_count != 0u || u.tx_count != 0u) {
			step = left > SLICE_US ? SLICE_US : (uint32_t)left;
		} else {
			step = left > 1000000u ? 1000000u : (uint32_t)left;
		}
		if (!g.freeze_clock) {
			u.now_ns += (uint64_t)step * 1000ull;
		}
		left -= step;
		line_pump();
		line_eval();
		interrupt_deliver();
		(void)atomic_fetch_add(&g.progress, 1u);
	}
}

static uint64_t fake_now(void *ctx)
{
	(void)ctx;
	return fake_clock_us();
}

static struct dtv_bt_ops fake_ops = {
    .map = fake_map,
    .rd32 = fake_rd32,
    .wr32 = fake_wr32,
    .shared_lock = fake_shared_lock,
    .shared_unlock = fake_shared_unlock,
    .hw_lock = fake_hw_lock,
    .hw_unlock = fake_hw_unlock,
    .irq_arm = fake_irq_arm,
    .irq_unmask = fake_irq_unmask,
    .blob = fake_blob,
    .board_revision = fake_board_revision,
    .board_mac = fake_board_mac,
    .sleep_us = fake_sleep,
    .now_us = fake_now,
    .log = fake_log,
};

/* ---- What the thread of the shell does: the passes ---------------------------------------------
 */

/* The stream as the client gets it. */
static struct {
	uint8_t bytes[4u << 20];
	uint32_t len;
} client;

static void client_take(void)
{
	uint8_t out[4096];

	for (;;) {
		uint32_t n = dtv_bt_take_rx(&core, out, sizeof(out));

		if (n == 0u) {
			break;
		}
		if (client.len + n > sizeof(client.bytes)) {
			strict("the client's stream of the fake is full");
		}
		memcpy(client.bytes + client.len, out, n);
		client.len += n;
		if (n + 2u * DTV_BT_PACKET_MAX < sizeof(out)) {
			break; /* the ring is empty: the next pass will bring the rest */
		}
	}
}

/* One pass, as the shell's: the UART and the core's rings, then the stream to the client. */
static bool worker_pass(bool timed_out)
{
	bool moved = dtv_bt_service(&core, timed_out);

	client_take();
	return moved;
}

/* The thread's loop for `us` of the fake's clock: a pass, then the wait the core asks for --
 * cut short by an interrupt, as the shell's thread is woken by every one of them. */
static void worker_run(uint64_t us)
{
	uint64_t end = fake_clock_us() + us;

	do {
		uint32_t wakes = u.wakes;
		uint64_t until = fake_clock_us() + dtv_bt_wait_us(&core);

		worker_pass(false);
		while (fake_clock_us() < until) {
			fake_sleep(NULL, 200u);
			if (u.wakes != wakes) {
				break; /* woken by the interrupt, as the shell's thread is */
			}
		}
	} while (fake_clock_us() < end);
	/* what the last pass queued (a command of the core's own) gets its answer */
	for (uint32_t i = 0; i < 8u; i++) {
		worker_pass(false);
		fake_sleep(NULL, 2000u);
	}
	worker_pass(false);
}

/* ---- The firmware of the fake -----------------------------------------------------------------
 */

static uint8_t hcd[64 * 1024];
static uint32_t hcd_size, hcd_records;

/* A .hcd of bytes of its own: `records` records whose opcodes and lengths the checks know, the
 * last one Launch_RAM. */
static void hcd_make(uint32_t records)
{
	uint32_t at = 0u;

	for (uint32_t i = 0; i < records - 1u; i++) {
		uint8_t plen = (uint8_t)(3u + (i * 7u) % 29u);
		uint16_t opcode = (uint16_t)(0xfc01u + (i % 5u) * 4u);

		hcd[at++] = (uint8_t)opcode;
		hcd[at++] = (uint8_t)(opcode >> 8);
		hcd[at++] = plen;
		for (uint32_t j = 0; j < plen; j++) {
			hcd[at++] = (uint8_t)(i * 31u + j);
		}
	}
	hcd[at++] = 0x4eu; /* Launch_RAM, without parameters */
	hcd[at++] = 0xfcu;
	hcd[at++] = 0u;
	hcd_size = at;
	hcd_records = records;
}

/* ---- The board, as the scenario wants it -------------------------------------------------------
 */

static void reset_all(void)
{
	memset(&u, 0, sizeof(u));
	memset(&chip, 0, sizeof(chip));
	memset(&core, 0, sizeof(core));
	client.len = 0;
	log_reset();
	u.gpio[2] = 0xffffffffu; /* every pin an input */
	u.gpio[1] = 0x80000008u; /* other lines of the data word, which must stay */
	memset(&g, 0, sizeof(g));
	g.revision = 0xd04171u; /* a Pi 5 rev 1.1: the stepping D0 of the bench */
	g.mac[0] = 0xdcu;
	g.mac[1] = 0xa6u;
	g.mac[2] = 0x32u;
	g.mac[3] = 0x12u;
	g.mac[4] = 0x34u;
	g.mac[5] = 0x56u;
	g.uart_depth = 64;
	g.loopback = true;
	g.require_shared = true;
	g.chip_present = true;
	g.chip_latency_us = 1000u;
	g.chip_id = 0x43u;
	hcd_make(300u);
	g.hcd = hcd;
	g.hcd_size = hcd_size;
	if (dtv_bt_init(&core, &fake_ops, NULL) != DTV_BT_OK) {
		strict("dtv_bt_init refused the fake's ops");
	}
}

/* The core initialised again for the board's revision, which dtv_bt_init reads. */
static void reinit(void)
{
	memset(&core, 0, sizeof(core));
	if (dtv_bt_init(&core, &fake_ops, NULL) != DTV_BT_OK) {
		strict("dtv_bt_init refused the fake's ops");
	}
}

/* The bring-up as the bench's board does it. */
static void start_ok(void)
{
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	CHECK(core.started && core.loaded && core.run == DTV_BT_RUNNING);
	CHECK(core.interrupts == !g.irq_refused);
}

/* The open, as the shell's thread does it, and the close. */
static void port_open(void)
{
	CHECK(dtv_bt_open(&core) == DTV_BT_OK);
	CHECK(core.run == DTV_BT_RUNNING);
	client.len = 0;
	chip.stream_len = 0u;
}

static void port_close(void)
{
	dtv_bt_close(&core);
	CHECK(core.run == DTV_BT_IDLE);
}

static uint32_t rng_next(uint32_t *state)
{
	*state = *state * 1664525u + 1013904223u;
	return *state;
}

/* A stream of mixed packets: events, ACL, SCO and ISO, some of them empty; `long_packets`
 * says whether the data packets may be as long as the spec allows. */
static uint32_t stream_make(uint8_t *out, uint32_t max, uint32_t *state, bool long_packets)
{
	uint32_t at = 0u;

	while (at + 1029u < max) {
		uint32_t kind = rng_next(state) % 4u;
		uint32_t len, bound = long_packets ? 1021u : 64u;

		switch (kind) {
		case 0u: /* an event */
			len = rng_next(state) % (long_packets ? 256u : 40u);
			out[at++] = DTV_BT_H4_EVENT;
			out[at++] = (uint8_t)(1u + rng_next(state) % 0x40u);
			out[at++] = (uint8_t)len;
			break;
		case 1u: /* ACL */
			len = rng_next(state) % bound;
			out[at++] = DTV_BT_H4_ACL;
			out[at++] = (uint8_t)rng_next(state);
			out[at++] = (uint8_t)(rng_next(state) & 0x0fu);
			out[at++] = (uint8_t)len;
			out[at++] = (uint8_t)(len >> 8);
			break;
		case 2u: /* SCO */
			len = rng_next(state) % (long_packets ? 241u : 40u);
			out[at++] = DTV_BT_H4_SCO;
			out[at++] = (uint8_t)rng_next(state);
			out[at++] = (uint8_t)(rng_next(state) & 0x0fu);
			out[at++] = (uint8_t)len;
			break;
		default: /* ISO */
			len = rng_next(state) % bound;
			out[at++] = DTV_BT_H4_ISO;
			out[at++] = (uint8_t)rng_next(state);
			out[at++] = (uint8_t)(rng_next(state) & 0x0fu);
			out[at++] = (uint8_t)len;
			out[at++] = (uint8_t)(len >> 8);
			break;
		}
		for (uint32_t i = 0; i < len; i++) {
			out[at++] = (uint8_t)rng_next(state);
		}
	}
	return at;
}

/* ---- The scenarios --------------------------------------------------------------------------- */

static void case_bring_up(void)
{
	reset_all();
	start_ok();
	CHECK(core.stepping_d0);
	/* the pins of the D0 stepping: gpio24..27 in uart0, gpio29 left a gpio; the pads */
	CHECK(u.pin[2] == 0x00004444u);
	CHECK((u.pin[5] & 0x000ff000u) == ((2u << 14) | (2u << 18)));
	/* BT_ON's power cycle: low, 50 ms, high; an output; high at the end: the half is on;
	 * WL_ON and the other lines of the three words as they were */
	CHECK(u.bt_on_driven && u.bt_on_high_ns - u.bt_on_low_ns == 50000000ull);
	CHECK(u.bt_on_writes == 2u); /* low, then high: the stop writes a third */
	CHECK((u.gpio[2] & BT_ON_BIT) == 0u);
	CHECK((u.gpio[1] & BT_ON_BIT) != 0u);
	CHECK((u.gpio[1] & ~BT_ON_BIT) == 0x80000008u);
	CHECK((u.gpio[2] & ~BT_ON_BIT) == (0xffffffffu & ~BT_ON_BIT));
	/* the link at the end: 3 Mbaud, 8N1, the FIFOs on, RTS and automatic flow control, the
	 * interrupts of the line on; the loopback is off */
	CHECK(u.dll == 2u && u.dlh == 0u);
	CHECK(u.lcr == DTV_BT_LCR_8N1);
	CHECK(u.fcr == DTV_BT_FCR_ENABLE_CLEAR);
	CHECK(u.mcr == DTV_BT_MCR_RUN);
	CHECK(u.ier == (DTV_BT_IER_RX | DTV_BT_IER_LINE));
	/* the FIFO measured in the loopback */
	CHECK(core.fifo == 64u);
	/* the firmware: every record as a command, in order, and Launch_RAM once */
	CHECK(chip.record_count == hcd_records - 1u);
	CHECK(chip.launches == 1u);
	for (uint32_t i = 0; i < chip.record_count; i++) {
		CHECK(chip.records[i].plen == (3u + (i * 7u) % 29u));
		CHECK(chip.records[i].opcode == (uint16_t)(0xfc01u + (i % 5u) * 4u));
	}
	CHECK(chip.unknown ==
	      0u); /* nothing but the firmware's records and the bring-up's commands */
	/* the address: the Ethernet port's, its last 24 bits plus two, sent least significant
	 * byte first; the vendor part is what the log shows */
	CHECK(chip.address_writes == 1u);
	CHECK(chip.bdaddr[0] == 0xdcu && chip.bdaddr[1] == 0xa6u && chip.bdaddr[2] == 0x32u);
	CHECK(chip.bdaddr[3] == 0x12u && chip.bdaddr[4] == 0x34u && chip.bdaddr[5] == 0x58u);
	CHECK(core.address[5] == 0x58u && core.address_source == DTV_BT_ADDRESS_BOARD);
	/* what was learned of the firmware */
	CHECK(core.version.hci_version == 0x0cu && core.version.hci_revision == 0x2211u);
	CHECK(core.version.lmp_version == 0x0cu && core.version.manufacturer == 0x000fu);
	CHECK(core.version.lmp_subversion == 0x4207u);
	CHECK(core.version.le_features == 0x900u);
	CHECK(core.version.hcd_records == hcd_records && core.version.hcd_bytes == hcd_size);
	CHECK(core.version.sco_route == 1u && !core.sco_keep);
	/* the lines of the log: one per step; nothing of the board's address but its vendor part */
	CHECK(log_has("gpio24..27 muxed to uart0"));
	CHECK(log_has("D0 pin table"));
	CHECK(log_has("the download at 3000000 baud"));
	CHECK(log_has("firmware live (300 records"));
	CHECK(log_has("address taken (the Ethernet port's, plus two): vendor dc:a6:32"));
	CHECK(log_has("voice route: HCI, kept over a reset"));
	CHECK(log_has("the link at 3000000 baud 8N1"));
	CHECK(!log_has("12:34"));
	CHECK(!log_has("34:58"));
	/* the stop: the UART's interrupts off, BT_ON's pin as it was found, the pins back */
	CHECK(dtv_bt_stop(&core) == DTV_BT_OK);
	CHECK(core.run == DTV_BT_IDLE && !core.started && !core.loaded);
	CHECK(u.ier == 0u);
	CHECK((u.gpio[1] & BT_ON_BIT) == 0u);
	CHECK((u.gpio[2] & BT_ON_BIT) != 0u); /* an input again */
	CHECK(u.pin[2] == 0u && u.pin[5] == 0u);
	CHECK(dtv_bt_stop(&core) == DTV_BT_OK); /* idempotent */
	/* and what was not: no second log line for the end of the chip */
	CHECK(log_count("stopped") <= 1u);
}

static void case_c0_fifo(void)
{
	reset_all();
	g.revision = 0xc04170u; /* a Pi 5 rev 1.0: the C0 stepping */
	reinit();
	g.uart_depth = 32;
	start_ok();
	CHECK(!core.stepping_d0);
	CHECK(u.pin[3] == 0x00004443u);
	CHECK((u.pin[9] & 0x000003fcu) == ((2u << 4) | (2u << 8)));
	CHECK(core.fifo == 32u);
	CHECK(log_has("C0 pin table"));
	(void)dtv_bt_stop(&core);

	reset_all();
	g.revision = 0xc04170u;
	reinit();
	g.uart_depth = 16;
	start_ok();
	CHECK(core.fifo == 16u);
	(void)dtv_bt_stop(&core);

	/* a UART that does not loop back is taken as a plain 16550A */
	reset_all();
	g.loopback = false;
	start_ok();
	CHECK(core.fifo == DTV_BT_FIFO_DEFAULT);
	(void)dtv_bt_stop(&core);

	/* the ROM refuses 3 Mbaud: the download goes at 115200, the link still ends at 3 Mbaud */
	reset_all();
	g.chip_refuses_baud = true;
	start_ok();
	CHECK(log_has("the ROM keeps 115200 baud for the download"));
	CHECK(chip.baud_writes == 1u); /* the ROM's refusal is not counted: the operational one */
	CHECK(u.dll == 2u);
	CHECK(chip.record_count == hcd_records - 1u);
	(void)dtv_bt_stop(&core);
}

static void case_no_firmware(void)
{
	reset_all();
	g.hcd = NULL;
	CHECK(dtv_bt_start(&core) == DTV_BT_ENODATA);
	CHECK(log_count("no firmware in the payload") == 1u);
	CHECK(log_lines == 1u);
	/* nothing was touched: no window mapped, no pin, no BT_ON, no time lost */
	CHECK(u.bt_on_writes == 0u && u.gpio[2] == 0xffffffffu && u.pin[2] == 0u);
	CHECK(!core.started && core.run == DTV_BT_IDLE);
	CHECK(u.now_ns == 0u);

	/* the blob refused for another reason: said once, the same end */
	reset_all();
	g.blob_refused = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_ENODATA);
	CHECK(log_lines == 1u && log_has("dtv_platform_blob: 5"));
	CHECK(u.bt_on_writes == 0u);
}

static void case_bad_firmware(void)
{
	static const uint8_t k_no_launch[] = {0x01u, 0xfcu, 0x02u, 0xaau, 0xbbu};
	static const uint8_t k_truncated[] = {0x4eu, 0xfcu, 0x00u, 0x01u, 0xfcu, 0x05u, 1u};
	static const uint8_t k_launch_only[] = {0x4eu, 0xfcu, 0x00u};
	static const uint8_t k_two[] = {0x01u, 0xfcu, 0x01u, 0xaau, 0x4eu, 0xfcu, 0x00u};
	static uint8_t empty[3u * DTV_BT_HCD_RECORDS_MAX];

	/* a file whose last record is not Launch_RAM */
	reset_all();
	g.hcd = k_no_launch;
	g.hcd_size = sizeof(k_no_launch);
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	CHECK(log_has("is not a .hcd"));
	/* a record that runs past the end of the file */
	reset_all();
	g.hcd = k_truncated;
	g.hcd_size = sizeof(k_truncated);
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	/* a header without its three bytes */
	reset_all();
	g.hcd = k_launch_only;
	g.hcd_size = 2u;
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	/* nothing */
	reset_all();
	g.hcd_size = 0u;
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	/* more records than a .hcd may have */
	reset_all();
	memset(empty, 0, sizeof(empty));
	for (uint32_t i = 0; i < DTV_BT_HCD_RECORDS_MAX; i++) {
		empty[3u * i] = 0x01u;
		empty[3u * i + 1u] = 0xfcu;
	}
	g.hcd = empty;
	g.hcd_size = sizeof(empty);
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	/* over the size a .hcd may have */
	reset_all();
	g.hcd_size = DTV_BT_HCD_MAX + 1u;
	CHECK(dtv_bt_start(&core) == DTV_BT_EINVAL);
	CHECK(u.bt_on_writes == 0u); /* none of them powered the chip */
	/* one of each is a file: Launch_RAM alone, a record and Launch_RAM */
	reset_all();
	g.hcd = k_launch_only;
	g.hcd_size = sizeof(k_launch_only);
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	CHECK(chip.record_count == 0u && chip.launches == 1u);
	(void)dtv_bt_stop(&core);
	reset_all();
	g.hcd = k_two;
	g.hcd_size = sizeof(k_two);
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	CHECK(chip.record_count == 1u && chip.records[0].opcode == 0xfc01u);
	CHECK(chip.records[0].plen == 1u);
	(void)dtv_bt_stop(&core);
	/* a chip gone between the two attempts: two attempts' worth of time, no more */
	CHECK(fake_clock_us() < 3000000u);
}

static void case_chip_silent(void)
{
	/* no chip: HCI_Reset is not answered, twice, and the driver says it once */
	reset_all();
	g.chip_present = false;
	CHECK(dtv_bt_start(&core) == DTV_BT_ETIMEDOUT);
	CHECK(log_count("the chip does not answer") == 1u);
	if (log_count("start failed (attempt") != 1u) {
		printf("diagnostic: the log of the absent chip:\n%s\n", log_text);
	}
	CHECK(log_count("start failed (attempt") == 1u); /* once between the two attempts */
	CHECK(fake_clock_us() < 6000000u); /* bounded: under six seconds of the board's time */
	CHECK(!core.started && !core.loaded && core.run == DTV_BT_IDLE);
	CHECK((u.gpio[1] & BT_ON_BIT) == 0u);
	CHECK(core.version.hcd_records == 0u);

	/* a chip that answers the ROM and is silent once its firmware is in RAM: the same end */
	reset_all();
	g.chip_ram_silent = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_ETIMEDOUT);
	CHECK(log_has("the firmware in RAM does not answer HCI_Reset at 115200 baud"));
	CHECK(log_count("the chip does not answer") == 1u);
	CHECK(log_count("start failed (attempt") ==
	      0u); /* the chip took its minidriver: no second try */
	CHECK(chip.launches == 1u);
	CHECK(fake_clock_us() < 8000000u);
	(void)dtv_bt_stop(&core);

	/* a record the chip refuses in the middle of the load: that record, and the same end */
	reset_all();
	g.chip_refused_opcode = 0xfc05u;
	g.chip_refused_status = 0x12u;
	CHECK(dtv_bt_start(&core) == DTV_BT_EIO);
	CHECK(log_has("record 1 of the firmware (opcode fc05, 10 bytes) is not answered (-5)"));
	CHECK(log_count("the chip does not answer") == 1u);
	CHECK(chip.launches == 0u);
	(void)dtv_bt_stop(&core);
}

static void case_clock_frozen(void)
{
	/* The fake's clock does not move: every wait then ends by its count of polls, and the
	 * bring-up fails in a bounded number of register accesses instead of hanging. */
	reset_all();
	g.chip_present = false;
	g.freeze_clock = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_ETIMEDOUT);
	CHECK(log_count("the chip does not answer") == 1u);
	CHECK(core.run == DTV_BT_IDLE);
	CHECK(u.now_ns == 0u);
}

static void case_cts_low(void)
{
	/* CTS held low from the start: the transmitter waits, and gives up byte by byte in bound */
	reset_all();
	g.chip_cts_low = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_ETIMEDOUT);
	CHECK(fake_clock_us() < 8000000u);
	CHECK(log_count("the chip does not answer") == 1u);
	CHECK(chip.stream_len == 0u);
	CHECK(log_has("MSR=00"));

	/* CTS drops while the port runs: the ring fills, the room never comes back, and the
	 * transmitter is said stalled once its wait is past the bound; nothing spins. */
	reset_all();
	start_ok();
	port_open();
	g.chip_cts_low = true;
	{
		uint8_t command[4] = {DTV_BT_H4_COMMAND, 0x03u, 0x0cu, 0x00u};
		uint32_t sent = 0;

		for (;;) {
			uint32_t n = dtv_bt_put_tx(&core, command, 4u);

			if (n == 0u) {
				break;
			}
			sent += n;
		}
		/* the FIFO took the first four and holds them (CTS is low): the ring holds the rest
		 */
		CHECK(sent == DTV_BT_TX_RING - 1u + 4u);
		CHECK(dtv_bt_tx_room(&core) == 0u);
		CHECK(!dtv_bt_tx_stalled(&core));
		worker_run(1000000u);
		CHECK(core.stats.stalls == 1u);	    /* counted once for the wait */
		CHECK(dtv_bt_tx_stalled(&core));    /* and said once by the shell */
		CHECK(dtv_bt_tx_room(&core) == 0u); /* nothing left the ring, nor the FIFO */
		CHECK(chip.stream_len == 0u);	    /* nothing reached the chip: its CTS is low */
	}
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_interrupt_never_comes(void)
{
	/* The line is armed and never fires: the thread's own clock brings the bytes, and after
	 * DTV_BT_LATE_MAX passes that a wake should have spared, the core polls (Malum f32c378). */
	uint8_t event[16];

	reset_all();
	g.no_interrupt = true;
	start_ok();
	port_open();
	CHECK(core.interrupts); /* armed: the core trusts the line until it is proved late */
	memset(event, 0, sizeof(event));
	event[0] = DTV_BT_H4_EVENT;
	event[1] =
	    0x1cu; /* a Hardware Error of 13 bytes of parameters: a quiet packet to pass on */
	event[2] = 13u;
	for (uint32_t round = 0; round < DTV_BT_LATE_MAX + 2u; round++) {
		event[3] = (uint8_t)round;
		chip_event(event, sizeof(event), 500u);
		fake_sleep(NULL, dtv_bt_wait_us(&core)); /* the wait ends by its clock */
		worker_pass(true);
	}
	CHECK(client.len == (DTV_BT_LATE_MAX + 2u) * sizeof(event));
	CHECK(client.bytes[client.len - 13u] == DTV_BT_LATE_MAX + 1u); /* the last, in order */
	CHECK(!core.interrupts);				       /* the line is left alone */
	CHECK(log_count("no interrupt comes from the UART") == 1u);
	CHECK(dtv_bt_wait_us(&core) <= 4000u); /* polling: a short wait, bounded */
	CHECK(core.stats.late >= DTV_BT_LATE_MAX);
	CHECK(u.delivered == 0u);
	port_close();
	(void)dtv_bt_stop(&core);

	/* the line refused at the start: polled from the first pass, without a line of its own */
	reset_all();
	g.irq_refused = true;
	start_ok();
	CHECK(!core.interrupts);
	port_open();
	chip_event(event, sizeof(event), 500u);
	worker_run(3000u);
	CHECK(client.len == sizeof(event));
	CHECK(!log_has("no interrupt comes from the UART"));
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_event_in_pieces(void)
{
	uint8_t event[64];

	reset_all();
	start_ok();
	port_open();
	memset(event, 0x5au, sizeof(event));
	event[0] = DTV_BT_H4_EVENT;
	event[1] = 0x1cu;
	event[2] = 61u;
	event[3] = 0x03u;
	/* a byte every 2 ms: each below the receive trigger, each its own interrupt by timeout */
	for (uint32_t i = 0; i < sizeof(event); i++) {
		uint32_t before = client.len;

		chip_event(event + i, 1u, 100u);
		worker_run(2000u);
		if (i + 1u < sizeof(event)) {
			CHECK(client.len == before); /* nothing of an event before it is whole */
		}
	}
	CHECK(client.len == sizeof(event));
	CHECK(memcmp(client.bytes, event, sizeof(event)) == 0);
	CHECK(core.stats.packets == 1u);
	CHECK(u.delivered >= sizeof(event) / 2u); /* the timeout interrupt of each byte */
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_lost_byte(void)
{
	/* More than the receive ring holds while nobody reads it: the ring fills, the FIFO
	 * overflows behind it, and a byte is lost.  The line status says so to the thread that
	 * drains the FIFO; the stream is followed again from that break: what comes next is whole
	 * and aligned, though the packet that was being received is not. */
	static uint8_t tail[40u * 60u];
	uint8_t event[40];

	reset_all();
	g.chip_ignores_rts = true; /* the chip goes on sending with the ring full and RTS low */
	start_ok();
	port_open();
	memset(event, 0, sizeof(event));
	event[0] = DTV_BT_H4_EVENT;
	event[1] = 0x0fu;
	event[2] = 37u;
	for (uint32_t i = 0; i < 500u; i++) { /* 20,000 bytes: past the ring of 16 KiB */
		event[3] = (uint8_t)i;
		chip_event(event, sizeof(event), 100u);
	}
	fake_sleep(NULL, 100000u);	   /* the interrupt fills the ring; nobody takes from it */
	CHECK(core.stats.rx_paused >= 1u); /* the ring is full: the core stopped the UART */
	CHECK(u.ier == 0u);
	worker_run(100000u); /* the thread comes: the FIFO's leftovers, then the overrun said */
	CHECK(core.stats.overruns >= 1u);
	CHECK(core.rx_break == 0u);		  /* and followed at its place in the stream */
	CHECK(client.len < 500u * sizeof(event)); /* some was lost */
	/* what comes next: whole and in order, the tail of the client's stream to the byte */
	memset(tail, 0, sizeof(tail));
	for (uint32_t i = 0; i < 60u; i++) {
		memcpy(tail + i * 40u, event, sizeof(event));
		tail[i * 40u + 3] = (uint8_t)(0xe0u + i / 4u);
		tail[i * 40u + 4] = (uint8_t)i;
	}
	chip_event(tail, sizeof(tail), 1000u);
	worker_run(100000u);
	CHECK(client.len >= 40u * 59u); /* the first may fall to the hunt, the rest are whole */
	CHECK(memcmp(client.bytes + client.len - 40u * 59u, tail + 40u, 40u * 59u) == 0);
	CHECK(log_lines < 40u); /* no line per overrun */
	port_close();
	/* the next open resynchronises the chip */
	port_open();
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_storm(void)
{
	static uint8_t expected[256 * 1024];
	uint32_t total, state = 0x12345u, at = 0u;

	/* 200,000 bytes and more of mixed packets, by the interrupt, in bursts of random lengths:
	 * everything comes, in order, and no line is logged per packet. */
	reset_all();
	start_ok();
	port_open();
	total = stream_make(expected, 200000u, &state, true);
	while (at < total) {
		uint32_t burst = 1u + rng_next(&state) % 2000u;
		uint64_t line_us;

		if (burst > total - at) {
			burst = total - at;
		}
		chip_event(expected + at, burst, 100u);
		/* the line takes its time over the burst: a pass each wait meanwhile */
		line_us = (uint64_t)burst * 4u / 1000u + 3u;
		worker_run(line_us);
		if (client.len > at + burst || memcmp(client.bytes, expected, client.len) != 0) {
			uint32_t same = 0u;
			uint64_t offset = 0u;

			while (same < client.len && client.bytes[same] == expected[same]) {
				same++;
			}
			/* what the line carried where the client and the stream part */
			while (offset < u.line_rank &&
			       memcmp(line_log + offset, expected, 64u) != 0) {
				offset++;
			}
			printf("diagnostic: after the burst ending at %u the client has %u bytes, "
			       "the same "
			       "up to %u; the line has %u waiting; the storm starts at the line's "
			       "rank %llu\n",
			       at + burst, client.len, same, u.line_count,
			       (unsigned long long)offset);
			printf("diagnostic: wanted:");
			for (uint32_t i = same - 4u; i < same + 12u; i++) {
				printf(" %02x", expected[i]);
			}
			printf("\ndiagnostic: the line:");
			for (uint32_t i = same - 4u; i < same + 12u && offset + i < u.line_rank;
			     i++) {
				printf(" %02x", line_log[offset + i]);
			}
			printf("\ndiagnostic: the client:");
			for (uint32_t i = same - 4u; i < same + 12u && i < client.len; i++) {
				printf(" %02x", client.bytes[i]);
			}
			printf("\ndiagnostic: event_used %u, its head %02x %02x %02x; h4 type %u "
			       "at %u left %u; "
			       "ring head %u tail %u\n",
			       core.event_used, core.event[0], core.event[1], core.event[2],
			       core.h4.type, core.h4.at, core.h4.left, core.rx_head, core.rx_tail);
			CHECK(false);
			return;
		}
		at += burst;
	}
	worker_run(50000u);
	CHECK(client.len == total);
	CHECK(memcmp(client.bytes, expected, total) == 0);
	CHECK(core.stats.overruns == 0u);
	CHECK(core.stats.rx_paused == 0u);
	CHECK(core.stats.bad_type == 0u);
	CHECK(u.delivered != 0u);
	CHECK(u.wakes < u.delivered); /* a wake a packet, not a FIFO load (M/8525462) */
	CHECK(core.interrupts);
	CHECK(log_lines < 40u);
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_sco_route(void)
{
	static const uint8_t k_reset[4] = {DTV_BT_H4_COMMAND, 0x03u, 0x0cu, 0x00u};
	static const uint8_t k_route[9] = {0x01u, 0x1cu, 0xfcu, 0x05u, 0x01u,
					   0x00u, 0x00u, 0x00u, 0x00u};
	static const uint8_t k_complete_reset[7] = {0x04u, 0x0eu, 0x04u, 0x01u,
						    0x03u, 0x0cu, 0x00u};

	/* the chip keeps the route over a reset: nothing is ever written behind one */
	reset_all();
	start_ok();
	CHECK(!core.sco_keep);
	CHECK(chip.sco_route[0] == 1u);
	CHECK(core.version.sco_route == 1u);
	port_open();
	CHECK(dtv_bt_put_tx(&core, k_reset, 4u) == 4u);
	worker_run(10000u);
	CHECK(client.len == sizeof(k_complete_reset));
	CHECK(memcmp(client.bytes, k_complete_reset, 7u) == 0);
	CHECK(core.stats.sco_rewrites == 0u);
	port_close();
	(void)dtv_bt_stop(&core);

	/* the chip drops the route on a reset: behind macOS's own HCI_Reset the route goes out
	 * first, its answer is kept from macOS, and the reset's answer follows it (Malum f32c378)
	 */
	reset_all();
	g.chip_drops_sco = true;
	start_ok();
	CHECK(core.sco_keep);
	CHECK(chip.sco_route[0] == 1u);
	CHECK(chip.sco_writes >= 2u);
	port_open();
	CHECK(dtv_bt_put_tx(&core, k_reset, 4u) == 4u);
	worker_run(10000u);
	CHECK(chip.sco_route[0] == 1u); /* written again */
	CHECK(core.stats.sco_rewrites == 1u && core.stats.sco_failures == 0u);
	CHECK(client.len == sizeof(k_complete_reset));
	CHECK(memcmp(client.bytes, k_complete_reset, 7u) == 0); /* the route's answer never shows */
	/* what left on the line: the reset, then the nine bytes of the route command */
	CHECK(chip.stream_len == 13u);
	CHECK(memcmp(chip.stream, k_reset, 4u) == 0);
	CHECK(memcmp(chip.stream + 4, k_route, 9u) == 0);
	/* the chip does not answer the route: the reset's answer is delivered after the bound */
	client.len = 0;
	g.chip_never_answers_sco = true;
	CHECK(dtv_bt_put_tx(&core, k_reset, 4u) == 4u);
	worker_run(400000u);
	CHECK(core.stats.sco_rewrites == 2u && core.stats.sco_failures == 1u);
	CHECK(client.len == sizeof(k_complete_reset));
	CHECK(memcmp(client.bytes, k_complete_reset, 7u) == 0);
	g.chip_never_answers_sco = false;
	/* macOS writes the route itself: from then on its resets are delivered as they come */
	client.len = 0;
	CHECK(dtv_bt_put_tx(&core, k_route, 9u) == 9u);
	worker_run(10000u);
	CHECK(core.sco_host_wrote);
	client.len = 0;
	CHECK(dtv_bt_put_tx(&core, k_reset, 4u) == 4u);
	worker_run(10000u);
	CHECK(client.len == sizeof(k_complete_reset));
	CHECK(core.stats.sco_rewrites == 2u); /* nothing more was written */
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_chip_query(void)
{
	static const uint8_t k_query[4] = {DTV_BT_H4_COMMAND, 0x79u, 0xfcu, 0x00u};

	/* BlueTool's 0xfc79: the chip's own answer with the chip number it takes (0x5c) */
	reset_all();
	start_ok();
	port_open();
	CHECK(dtv_bt_put_tx(&core, k_query, 4u) == 4u);
	worker_run(10000u);
	CHECK(core.stats.chip_queries == 1u);
	CHECK(client.len == 14u);
	CHECK(client.bytes[0] == 0x04u && client.bytes[1] == 0x0eu && client.bytes[2] == 11u);
	CHECK(client.bytes[4] == 0x79u && client.bytes[5] == 0xfcu && client.bytes[6] == 0u);
	CHECK(client.bytes[7] == 0x5cu); /* not the 0x43 the chip said */
	CHECK(client.bytes[8] == 0x10u); /* the rest is the chip's */
	port_close();
	(void)dtv_bt_stop(&core);

	/* a failed probe: the complete answer of the chip BlueTool takes, and no refusal counted */
	reset_all();
	g.chip_fails_chip_query = true;
	start_ok();
	port_open();
	CHECK(dtv_bt_put_tx(&core, k_query, 4u) == 4u);
	worker_run(10000u);
	CHECK(core.stats.chip_queries == 1u);
	CHECK(client.len == 13u);
	CHECK(client.bytes[2] == 10u && client.bytes[6] == 0u && client.bytes[7] == 0x5cu);
	CHECK(core.stats.refused == 0u);
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_refused_and_errors(void)
{
	static const uint8_t k_command[4] = {DTV_BT_H4_COMMAND, 0x14u, 0x0cu, 0x00u};
	static const uint8_t k_hardware_error[4] = {0x04u, 0x10u, 0x01u, 0x07u};

	reset_all();
	g.chip_refused_opcode = 0x0c14u;
	g.chip_refused_status = 0x12u;
	start_ok();
	port_open();
	/* a command the chip refuses: counted with its status, delivered as it came */
	CHECK(dtv_bt_put_tx(&core, k_command, 4u) == 4u);
	worker_run(10000u);
	CHECK(core.stats.refused == 1u && core.last_status == 0x12u);
	CHECK(client.len == 7u && client.bytes[1] == 0x0eu && client.bytes[6] == 0x12u);
	/* a Hardware Error event: counted, its code kept, delivered */
	client.len = 0;
	chip_event(k_hardware_error, sizeof(k_hardware_error), 500u);
	worker_run(10000u);
	CHECK(core.stats.hardware_errors == 1u && core.stats.last_hardware_error == 0x07u);
	CHECK(client.len == 4u);
	port_close();
	(void)dtv_bt_stop(&core);
}

struct open_result {
	int rc;
};

static void *open_thread(void *argument)
{
	((struct open_result *)argument)->rc = dtv_bt_open(&core);
	return NULL;
}

static void case_port_closed_while_opening(void)
{
	/* The chip went silent: an open reloads it, which takes time.  The client is gone
	 * meanwhile: the open ends at its next wait with EINTR, the UART is off until an open
	 * succeeds, and the next client's open starts over and succeeds -- never two owners of one
	 * UART (Malum 92cb449). */
	pthread_t thread;
	struct open_result result = {-1};
	unsigned writes;

	reset_all();
	start_ok();
	port_open();
	g.chip_ram_silent = true;			 /* the firmware in RAM no longer answers */
	chip.silent_until_ns = u.now_ns + 1000000000ull; /* and its reload is silent for a second */
	writes = atomic_load(&g.bt_on_writes);
	/* the clock is the fake's: a slow machine must not let the open end before the abort */
	atomic_store(&g.power_cycle_waits, true);
	CHECK(pthread_create(&thread, NULL, open_thread, &result) == 0);
	/* the open runs on its thread until the reload's power cycle begins */
	while (atomic_load(&g.bt_on_writes) == writes) {
		(void)0;
	}
	dtv_bt_abort(&core); /* the shell's client thread, seeing its client gone */
	atomic_store(&g.power_cycle_waits, false);
	CHECK(pthread_join(thread, NULL) == 0);
	CHECK(result.rc == DTV_BT_EINTR);
	CHECK(core.run == DTV_BT_IDLE && !core.loaded && core.started);
	CHECK(u.ier == 0u);
	/* the chip is back: the next open loads the firmware again and succeeds */
	g.chip_ram_silent = false;
	{
		int rc = dtv_bt_open(&core);

		if (rc != DTV_BT_OK) {
			printf("diagnostic: the second open answered %d; the log ends:\n%s\n", rc,
			       log_text + (log_len > 600 ? log_len - 600 : 0u));
		}
		CHECK(rc == DTV_BT_OK);
	}
	CHECK(core.run == DTV_BT_RUNNING && core.loaded);
	CHECK(chip.launches == 2u);
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_shared_lock(void)
{
	/* With the lock, a change of WL_ON by the Wi-Fi driver cannot fall between the read and the
	 * write of a word Bluetooth changes: it waits, and both bits stand.  The first read of the
	 * word (before the lock is taken) is where the Wi-Fi driver's change lands. */
	reset_all();
	g.interleave_at = 1u;
	g.wifi_wl_on = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	CHECK(u.interleaved);
	CHECK((u.gpio[1] & WL_ON_BIT) != 0u); /* the Wi-Fi's change survived the bring-up */
	CHECK((u.gpio[1] & BT_ON_BIT) != 0u);
	(void)dtv_bt_stop(&core);

	reset_all();
	g.interleave_at = 2u;
	g.wifi_wl_on = true;
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	CHECK(!u.interleaved); /* the second read was under the lock: the other driver waited */
	(void)dtv_bt_stop(&core);

	/* Without the lock (a core that forgot it): the change falls between the read and the write
	 * of BT_ON's update, and that write puts the old word back: WL_ON is switched off. */
	reset_all();
	g.interleave_at = 2u;
	g.wifi_wl_on = true;
	g.require_shared = false;
	fake_ops.shared_lock = NULL;
	fake_ops.shared_unlock = NULL;
	CHECK(dtv_bt_init(&core, &fake_ops, NULL) == DTV_BT_OK);
	CHECK(dtv_bt_start(&core) == DTV_BT_OK);
	fake_ops.shared_lock = fake_shared_lock;
	fake_ops.shared_unlock = fake_shared_unlock;
	CHECK(u.interleaved);
	CHECK((u.gpio[1] & WL_ON_BIT) == 0u); /* undone by Bluetooth's write */
	(void)dtv_bt_stop(&core);
}

static void case_stream_tx(void)
{
	/* The client's commands reach the chip as they were written, whole and in order, through
	 * the core's ring, whatever their sizes: one of 259 bytes, ten of four. */
	static uint8_t command[259];
	uint32_t put = 0, resets;

	reset_all();
	start_ok();
	port_open();
	resets = chip.resets;
	memset(command, 0, sizeof(command));
	command[0] = DTV_BT_H4_COMMAND;
	command[1] = 0x01u;
	command[2] = 0xfcu;
	command[3] = 0xffu;
	/* more than the FIFO and than a pass moves: taken in pieces */
	put += dtv_bt_put_tx(&core, command, sizeof(command));
	CHECK(put == sizeof(command));
	for (uint32_t i = 0; i < 10u; i++) {
		static const uint8_t k_reset[4] = {DTV_BT_H4_COMMAND, 0x03u, 0x0cu, 0x00u};

		put += dtv_bt_put_tx(&core, k_reset, 4u);
		worker_run(3000u);
	}
	worker_run(20000u);
	CHECK(put == sizeof(command) + 40u);
	CHECK(chip.stream_len == put);
	CHECK(memcmp(chip.stream, command, sizeof(command)) == 0);
	CHECK(chip.resets == resets + 10u);
	CHECK(chip.address_writes == 2u); /* the bring-up's, and this one of 255 bytes */
	CHECK(dtv_bt_tx_room(&core) == DTV_BT_TX_RING - 1u); /* the room is all back */
	port_close();
	/* after the close the rings are empty and the port takes nothing */
	CHECK(dtv_bt_put_tx(&core, command, 4u) == 0u);
	CHECK(dtv_bt_tx_room(&core) == DTV_BT_TX_RING - 1u);
	(void)dtv_bt_stop(&core);
}

static void put_whole(const uint8_t *bytes, uint32_t n)
{
	CHECK(dtv_bt_put_tx(&core, bytes, n) == n);
}

static void case_guard(void)
{
	static const uint8_t k_reset[4] = {1u, 0x03u, 0x0cu, 0u};
	static const uint8_t k_chip[4] = {1u, 0x79u, 0xfcu, 0u};
	static const uint8_t k_version[4] = {1u, 0x01u, 0x10u, 0u};
	static const uint8_t k_minidriver[4] = {1u, 0x2eu, 0xfcu, 0u};
	static const uint8_t k_write[4 + 9] = {1u, 0x4cu, 0xfcu, 9u, 1u, 2u, 3u,
					       4u, 1u,	  1u,	 1u, 1u, 1u};
	static const uint8_t k_launch[4 + 4] = {1u, 0x4eu, 0xfcu, 4u, 0xffu, 0xffu, 0xffu, 0xffu};
	static const uint8_t k_acl[5 + 3] = {2u, 0x40u, 0x00u, 3u, 0u, 1u, 0x4cu, 0xfcu};
	static const uint8_t k_no_update[7 + 13 + 15] = {
	    4u,	   0x0eu, 4u,	 1u, 0x03u, 0x0cu, 0u, 4u,    0x0eu, 10u,   1u,	 0x79u,
	    0xfcu, 0u,	  0x5cu, 0u, 0u,    0u,	   0u, 0u,    4u,    0x0eu, 12u, 1u,
	    0x01u, 0x10u, 0u,	 8u, 0u,    0u,	   8u, 0x0fu, 0u,    0x86u, 0u};
	static const uint8_t k_disallowed[7] = {4u, 0x0eu, 4u, 1u, 0x4cu, 0xfcu, 0x0cu};
	static uint8_t many[4096];
	uint32_t records, launches, given = 0, state = 0x1234567u;

	/* BlueTool: its three questions answered here, the update it would write refused, a stray
	 * byte and a packet of data dropped; the chip gets nothing at all */
	reset_all();
	start_ok();
	dtv_bt_client(&core, true);
	port_open();
	records = chip.record_count;
	launches = chip.launches;
	chip.stream_len = 0u;
	put_whole(k_reset, 4u);
	put_whole(k_chip, 4u);
	put_whole(k_version, 4u);
	worker_run(10000u);
	CHECK(client.len == sizeof(k_no_update));
	CHECK(memcmp(client.bytes, k_no_update, sizeof(k_no_update)) == 0);
	client.len = 0u;
	put_whole(k_minidriver, 4u);
	put_whole((const uint8_t *)"\x77", 1u);
	put_whole(k_acl, sizeof(k_acl));
	put_whole(k_write, sizeof(k_write));
	put_whole(k_launch, sizeof(k_launch));
	worker_run(10000u);
	CHECK(client.len == 21u);
	CHECK(memcmp(client.bytes + 7, k_disallowed, sizeof(k_disallowed)) == 0);
	CHECK(chip.stream_len == 0u && chip.record_count == records && chip.launches == launches);
	CHECK(core.stats.updater_answers == 6u && core.stats.guarded == 3u);
	CHECK(core.stats.last_guarded == 0xfc4eu);
	CHECK(log_has("BlueTool's command fc2e refused"));
	port_close();

	/* bluetoothd after it: its own commands and data pass, whole and in order, given a byte at
	 * a time; the ones that load code do not, and data that looks like one does */
	dtv_bt_client(&core, false);
	port_open();
	chip.stream_len = 0u;
	client.len = 0u;
	for (uint32_t i = 0; i < 4u; i++) {
		put_whole(k_version + i, 1u);
	}
	for (uint32_t i = 0; i < sizeof(k_write); i++) {
		put_whole(k_write + i, 1u);
	}
	put_whole(k_acl, sizeof(k_acl));
	put_whole(k_launch, sizeof(k_launch));
	put_whole(k_minidriver, 4u);
	put_whole(k_reset, 4u);
	worker_run(20000u);
	CHECK(chip.stream_len == 4u + sizeof(k_acl) + 4u);
	CHECK(memcmp(chip.stream, k_version, 4u) == 0);
	CHECK(memcmp(chip.stream + 4, k_acl, sizeof(k_acl)) == 0);
	CHECK(memcmp(chip.stream + 4 + sizeof(k_acl), k_reset, 4u) == 0);
	CHECK(chip.record_count == records && chip.launches == launches);
	CHECK(core.stats.guarded == 6u);

	/* a client that insists: every refusal is answered, none is lost, the room holds, and the
	 * log does not fill */
	client.len = 0u;
	chip.stream_len = 0u;
	for (uint32_t i = 0; i < sizeof(many); i++) {
		many[i] = k_minidriver[i & 3u];
	}
	while (given < sizeof(many)) {
		uint32_t n = dtv_bt_tx_room(&core), most = 1u + rng_next(&state) % 700u;

		n = n < most ? n : most;
		n = n < sizeof(many) - given ? n : (uint32_t)sizeof(many) - given;
		put_whole(many + given, n);
		given += n;
		worker_pass(false);
	}
	worker_run(5000u);
	CHECK(client.len == 1024u * 7u && chip.stream_len == 0u);
	CHECK(log_count("refused: it did not reach the chip") <= DTV_BT_GUARD_LINES);
	CHECK(dtv_bt_tx_room(&core) == DTV_BT_TX_RING - 1u);
	port_close();
	(void)dtv_bt_stop(&core);
}

/* ---- The chip's answer to a cancel nobody sent (Pectin a1ce291) ----------------------------- */

/* LE Create Connection Cancel; the reply the Core has the chip send (Vol 4 Part E §7.8.13); an
 * HCI_Reset of macOS's and its answer; and a Command Status for the cancel, pending or failing,
 * which the Core never has the chip send for it. */
static const uint8_t k_le_cancel[4] = {DTV_BT_H4_COMMAND, 0x0eu, 0x20u, 0u};
static const uint8_t k_cancel_done[7] = {0x04u, 0x0eu, 4u, 1u, 0x0eu, 0x20u, 0u};
static const uint8_t k_macos_reset[4] = {DTV_BT_H4_COMMAND, 0x03u, 0x0cu, 0u};
static const uint8_t k_macos_reset_done[7] = {0x04u, 0x0eu, 4u, 1u, 0x03u, 0x0cu, 0u};
static const uint8_t k_cancel_pending[7] = {0x04u, 0x0fu, 4u, 0x00u, 1u, 0x0eu, 0x20u};
static const uint8_t k_cancel_failed[7] = {0x04u, 0x0fu, 4u, 0x0cu, 1u, 0x0eu, 0x20u};

/* An LE Connection Complete (subevent 0x01) or an Enhanced one (0x0a) with `status`: 19 or 31
 * parameter bytes, as the Core has them (Vol 4 Part E §7.7.65), the rest zeros.  Answers the
 * length of the event. */
static uint32_t le_complete_make(uint8_t subevent, uint8_t status, uint8_t *out)
{
	uint32_t n = 3u + (subevent == DTV_BT_HCI_LE_CONNECTION_COMPLETE ? 19u : 31u);

	memset(out, 0, n);
	out[0] = DTV_BT_H4_EVENT;
	out[1] = DTV_BT_HCI_EVENT_LE_META;
	out[2] = (uint8_t)(n - 3u);
	out[3] = subevent;
	out[4] = status;
	return n;
}

/* The chip sends an event and the thread passes: how many bytes the client got. */
static uint32_t chip_sends(const uint8_t *event, uint32_t n)
{
	client.len = 0u;
	chip_event(event, n, 100u);
	worker_run(5000u);
	return client.len;
}

/* The client got the event as it came, or nothing of it. */
static bool client_gets(const uint8_t *event, uint32_t n)
{
	return chip_sends(event, n) == n && memcmp(client.bytes, event, n) == 0;
}

static bool client_gets_nothing(const uint8_t *event, uint32_t n)
{
	return chip_sends(event, n) == 0u;
}

static void case_cancel_unasked(void)
{
	static const uint8_t k_report[15] = {0x04u, 0x3eu, 12u,	  0x02u, 1u,	0u, 0u,	  0xdcu,
					     0xa6u, 0x32u, 0x12u, 0x34u, 0x58u, 0u, 0xc0u};
	static const uint8_t k_phy[9] = {0x04u, 0x3eu, 6u, 0x0bu, 0x02u, 0x40u, 0u, 1u, 2u};
	static const uint8_t k_acl[7] = {DTV_BT_H4_ACL, 0x40u, 0u, 2u, 0u, 0x11u, 0x22u};
	static const uint8_t k_vendor[5] = {0x04u, 0xffu, 2u, 0x5au, 0x5au};
	static const uint8_t k_short_done[6] = {0x04u, 0x0eu, 3u, 1u, 0x0eu, 0x20u};
	static const uint8_t k_short_status[6] = {0x04u, 0x0fu, 3u, 0x0cu, 1u, 0x0eu};
	static const uint8_t k_meta_bare[3] = {0x04u, 0x3eu, 0u};
	static const uint8_t k_meta_no_status[4] = {0x04u, 0x3eu, 1u, 1u};
	static const uint8_t kinds[2] = {DTV_BT_HCI_LE_CONNECTION_COMPLETE,
					 DTV_BT_HCI_LE_ENHANCED_CONNECTION_COMPLETE};
	uint8_t failed_ev[34], timed_out_ev[34], connected_ev[34];
	uint32_t failed_bytes, timed_out_bytes, connected_bytes;

	/* Each of the two connection complete events takes the same road. */
	for (uint32_t kind = 0u; kind < 2u; kind++) {
		failed_bytes =
		    le_complete_make(kinds[kind], DTV_BT_HCI_STATUS_UNKNOWN_CONNECTION, failed_ev);
		timed_out_bytes = le_complete_make(kinds[kind], 0x08u, timed_out_ev);
		connected_bytes = le_complete_make(kinds[kind], 0u, connected_ev);

		/* A cancel of macOS's: its reply passes, and the failed connection that ends the
		 * attempt it cancelled; a connection made passes */
		reset_all();
		start_ok();
		port_open();
		put_whole(k_le_cancel, 4u);
		CHECK(core.open_cancels == 1u && core.stats.le_cancels == 1u);
		worker_run(10000u);
		CHECK(client.len == sizeof(k_cancel_done) &&
		      memcmp(client.bytes, k_cancel_done, sizeof(k_cancel_done)) == 0);
		CHECK(core.open_cancels == 0u && !core.completion_due);
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(client_gets(connected_ev, connected_bytes));
		CHECK(core.stats.unasked_answers == 0u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* The reply to a cancel nobody sent, right after a connection: kept, and the
		 * failed connection after it, once.  Meanwhile everything else passes and leaves
		 * the wait on. */
		reset_all();
		start_ok();
		port_open();
		CHECK(client_gets(connected_ev, connected_bytes));
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(core.completion_due && core.open_cancels == 0u);
		CHECK(core.stats.unasked_answers == 1u && core.stats.le_cancels == 0u);
		/* an advertising report; another LE event, with 0x02 where no status is */
		CHECK(client_gets(k_report, sizeof(k_report)));
		CHECK(client_gets(k_phy, sizeof(k_phy)));
		CHECK(client_gets(k_acl, sizeof(k_acl)));
		CHECK(client_gets(k_vendor, sizeof(k_vendor)));
		CHECK(core.completion_due);
		CHECK(client_gets_nothing(failed_ev, failed_bytes));
		CHECK(!core.completion_due && core.stats.unasked_answers == 2u);
		/* the wait ended: a failure is news again */
		CHECK(client_gets(failed_ev, failed_bytes));
		/* Any other connection complete ends the wait: a connection made, or one that
		 * failed for another reason. */
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(client_gets(connected_ev, connected_bytes));
		CHECK(!core.completion_due);
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(client_gets(timed_out_ev, timed_out_bytes));
		CHECK(!core.completion_due && core.stats.unasked_answers == 4u);
		CHECK(client_gets(failed_ev, failed_bytes));
		port_close();
		(void)dtv_bt_stop(&core);

		/* macOS sends a cancel between the two: the failed connection may be its own, and
		 * passes whether the reply has come or not */
		reset_all();
		start_ok();
		port_open();
		g.chip_latency_us = 50000u; /* the chip is slow to answer the cancel */
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		put_whole(k_le_cancel, 4u);
		CHECK(core.open_cancels == 1u && core.completion_due);
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(core.open_cancels == 1u && !core.completion_due); /* no reply yet */
		client.len = 0u;
		worker_run(80000u);
		CHECK(core.open_cancels == 0u && !core.completion_due);
		CHECK(client.len == sizeof(k_cancel_done) &&
		      memcmp(client.bytes, k_cancel_done, sizeof(k_cancel_done)) == 0);
		CHECK(core.stats.unasked_answers == 1u);
		port_close();
		(void)dtv_bt_stop(&core);

		reset_all();
		start_ok();
		port_open();
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		put_whole(k_le_cancel, 4u);
		worker_run(10000u);
		CHECK(client.len == sizeof(k_cancel_done) &&
		      memcmp(client.bytes, k_cancel_done, sizeof(k_cancel_done)) == 0);
		CHECK(core.open_cancels == 0u && !core.completion_due);
		/* its reply came: the failure is its own */
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 1u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* Two cancels in flight: both replies pass, a connection complete closes neither
		 * of them, and a reply one too many is kept, with its failed connection */
		reset_all();
		start_ok();
		port_open();
		put_whole(k_le_cancel, 4u);
		put_whole(k_le_cancel, 4u);
		CHECK(core.open_cancels == 2u && core.stats.le_cancels == 2u);
		client.len = 0u;
		chip_event(connected_ev, connected_bytes, 100u); /* before either reply */
		worker_run(10000u);
		CHECK(client.len == connected_bytes + 2u * sizeof(k_cancel_done));
		CHECK(memcmp(client.bytes, connected_ev, connected_bytes) == 0);
		CHECK(memcmp(client.bytes + connected_bytes, k_cancel_done,
			     sizeof(k_cancel_done)) == 0);
		CHECK(memcmp(client.bytes + connected_bytes + sizeof(k_cancel_done), k_cancel_done,
			     sizeof(k_cancel_done)) == 0);
		CHECK(core.open_cancels == 0u && !core.completion_due);
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(client_gets_nothing(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 2u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* A reset of macOS's ends the wait: the failed connection after it passes */
		reset_all();
		start_ok();
		port_open();
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(core.completion_due);
		put_whole(k_macos_reset, 4u);
		CHECK(!core.completion_due && core.open_cancels == 0u);
		worker_run(10000u);
		CHECK(client.len == sizeof(k_macos_reset_done));
		CHECK(memcmp(client.bytes, k_macos_reset_done, sizeof(k_macos_reset_done)) == 0);
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 1u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* A reset forgets a cancel still open: the reply that was on its way is nobody's
		 * when it comes, and the reset's own passes */
		reset_all();
		start_ok();
		port_open();
		put_whole(k_le_cancel, 4u);
		put_whole(k_macos_reset, 4u);
		CHECK(core.open_cancels == 0u);
		worker_run(10000u); /* the chip answers in order: the cancel's, then the reset's */
		CHECK(client.len == sizeof(k_macos_reset_done));
		CHECK(memcmp(client.bytes, k_macos_reset_done, sizeof(k_macos_reset_done)) == 0);
		CHECK(core.stats.unasked_answers == 1u && core.completion_due);
		port_close();
		(void)dtv_bt_stop(&core);

		/* A reset while the failed connection is still coming: the event is looked at when
		 * it is whole, and by then the wait is over */
		reset_all();
		start_ok();
		port_open();
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		client.len = 0u;
		chip_event(failed_ev, 9u, 100u); /* its first nine bytes */
		worker_run(3000u);
		CHECK(client.len == 0u);
		put_whole(k_macos_reset, 4u);
		chip_event(failed_ev + 9u, failed_bytes - 9u, 100u);
		worker_run(10000u);
		CHECK(client.len == failed_bytes + sizeof(k_macos_reset_done));
		CHECK(memcmp(client.bytes, failed_ev, failed_bytes) == 0);
		CHECK(memcmp(client.bytes + failed_bytes, k_macos_reset_done,
			     sizeof(k_macos_reset_done)) == 0);
		CHECK(core.stats.unasked_answers == 1u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* Short and malformed: passed on as they came, looked into no further than their
		 * length allows, and the wait stays as it was */
		reset_all();
		start_ok();
		port_open();
		/* a reply without its status */
		CHECK(client_gets(k_short_done, sizeof(k_short_done)));
		CHECK(client_gets(k_short_status, sizeof(k_short_status)));
		CHECK(!core.completion_due && core.open_cancels == 0u); /* neither was an answer */
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(client_gets_nothing(k_cancel_done, sizeof(k_cancel_done)));
		CHECK(client_gets(k_meta_bare, sizeof(k_meta_bare)));
		CHECK(client_gets(k_meta_no_status, sizeof(k_meta_no_status)));
		CHECK(core.completion_due);
		CHECK(client_gets_nothing(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 2u);
		port_close();
		(void)dtv_bt_stop(&core);

		/* A Command Status for the cancel: it passes, and is counted as before.  With no
		 * cancel open it arms nothing; pending, it leaves the cancel open for the reply;
		 * failing, it says that no reply will follow, and closes the cancel. */
		reset_all();
		start_ok();
		port_open();
		CHECK(client_gets(k_cancel_failed, sizeof(k_cancel_failed)));
		CHECK(!core.completion_due && core.open_cancels == 0u);
		CHECK(core.stats.refused == 1u && core.last_status == 0x0cu);
		CHECK(client_gets(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 0u);
		port_close();
		(void)dtv_bt_stop(&core);

		reset_all();
		start_ok();
		port_open();
		g.chip_latency_us = 50000u;
		put_whole(k_le_cancel, 4u);
		CHECK(client_gets(k_cancel_pending, sizeof(k_cancel_pending)));
		CHECK(core.open_cancels == 1u && !core.completion_due);
		client.len = 0u;
		worker_run(80000u);
		CHECK(client.len == sizeof(k_cancel_done) &&
		      memcmp(client.bytes, k_cancel_done, sizeof(k_cancel_done)) == 0);
		CHECK(core.open_cancels == 0u && core.stats.unasked_answers == 0u);
		port_close();
		(void)dtv_bt_stop(&core);

		reset_all();
		start_ok();
		port_open();
		g.chip_latency_us = 50000u;
		put_whole(k_le_cancel, 4u);
		CHECK(client_gets(k_cancel_failed, sizeof(k_cancel_failed)));
		CHECK(core.open_cancels == 0u && !core.completion_due);
		client.len = 0u;
		worker_run(80000u); /* the reply the chip sends all the same: nobody's now */
		CHECK(client.len == 0u);
		CHECK(core.completion_due);
		CHECK(client_gets_nothing(failed_ev, failed_bytes));
		CHECK(core.stats.unasked_answers == 2u);
		port_close();
		(void)dtv_bt_stop(&core);
	}
}

/* The shell's passes for `us`, without the settling that worker_run adds at its end. */
static void pass_for(uint32_t us)
{
	for (uint32_t at = 0; at < us; at += SLICE_US) {
		worker_pass(false);
		fake_sleep(NULL, SLICE_US);
	}
}

/* The next client after a cut: one reset answered, no load of the firmware, and the chip query it
 * begins with has its answer whole and alone.  Answers how long its open took. */
static uint64_t open_after_cut(uint32_t resets, uint32_t launches)
{
	static const uint8_t k_query[4] = {DTV_BT_H4_COMMAND, 0x79u, 0xfcu, 0x00u};
	uint64_t start = fake_clock_us(), took;

	port_open();
	took = fake_clock_us() - start;
	CHECK(chip.resets == resets + 1u && chip.launches == launches);
	CHECK(dtv_bt_put_tx(&core, k_query, 4u) == 4u);
	worker_run(10000u);
	CHECK(client.len == 14u && client.bytes[0] == 0x04u && client.bytes[1] == 0x0eu);
	CHECK(client.bytes[4] == 0x79u && client.bytes[7] == DTV_BT_CHIP_FOR_BLUETOOL);
	return took;
}

static void case_cut_received(void)
{
	/* The port closes while the chip sends: RTS holds it in the middle of a packet, and the
	 * rest comes when the port opens again.  Its bytes all read as the start of an event of 4
	 * bytes and more, which would swallow the answer to the reset (Pectin 9339450). */
	static uint8_t packet[1005];
	uint32_t resets, stale;

	reset_all();
	start_ok();
	port_open();
	memset(packet, 0x04, sizeof(packet));
	packet[0] = DTV_BT_H4_ACL;
	packet[3] = 0xe8u; /* 1000 bytes */
	packet[4] = 0x03u;
	for (uint32_t i = 0; i < 3u; i++) {
		chip_event(packet, sizeof(packet), 100u);
	}
	pass_for(1000u);
	CHECK(client.len != 0u && client.len < sizeof(packet)); /* inside the first one */
	resets = chip.resets;
	port_close();
	fake_sleep(NULL, 5000u);
	CHECK(u.rts_low && u.line_count != 0u);
	CHECK(open_after_cut(resets, 1u) < 20000u);
	CHECK(core.stats.rx_stale > 2000u && u.line_count == 0u);
	CHECK(log_count("of the chip's for the last client read away") == 1u);

	/* nothing to read away: the open costs its silence and the reset, no more */
	stale = core.stats.rx_stale;
	port_close();
	CHECK(open_after_cut(chip.resets, 1u) < 5000u);
	CHECK(core.stats.rx_stale == stale);
	port_close();

	/* a chip that does not stop talking: the reading ends by its bound, and the reset goes out
	 */
	memset(packet, 0, sizeof(packet));
	for (uint32_t i = 0; i < 40u; i++) { /* 134 ms of the line */
		chip_event(packet, sizeof(packet), 100u);
	}
	CHECK(open_after_cut(chip.resets, 1u) < 200000u);
	port_close();
	(void)dtv_bt_stop(&core);
}

static void case_cut_sent(void)
{
	/* The port closes with a command on the wire and another behind it in the ring: the chip
	 * gets the end of the first and nothing of the second.  Cut there, it would take the
	 * HCI_Reset of the next open for the missing parameters (Pectin 9339450). */
	static uint8_t command[259 + 4] = {DTV_BT_H4_COMMAND, 0x14u, 0x0cu, 0xffu};
	uint32_t resets, commands;
	uint64_t start;

	reset_all();
	start_ok();
	port_open();
	command[259] = DTV_BT_H4_COMMAND;
	command[260] = 0x14u;
	command[261] = 0x0cu;
	CHECK(dtv_bt_put_tx(&core, command, sizeof(command)) == sizeof(command));
	fake_sleep(NULL, 100u);
	CHECK(chip.at == 4u && chip.got < 100u);
	resets = chip.resets;
	commands = chip.commands;
	port_close();
	CHECK(core.stats.tx_finished == 259u - 64u); /* the FIFO had the first 64 */
	CHECK(log_has("the port closed inside a packet: 195 of the 195 bytes left of it sent"));
	fake_sleep(NULL, 1000u);
	CHECK(chip.stream_len == 259u && chip.commands == commands + 1u && chip.at == 0u);
	CHECK(open_after_cut(resets, 1u) < 20000u);

	/* closed between two packets: nothing is added */
	port_close();
	CHECK(core.stats.tx_finished == 259u - 64u);

	/* the chip keeps CTS low: the close gives up within its bound, and nothing spins */
	port_open();
	g.chip_cts_low = true;
	CHECK(dtv_bt_put_tx(&core, command, 259u) == 259u);
	start = fake_clock_us();
	port_close();
	CHECK(fake_clock_us() - start <= DTV_BT_FINISH_US + SLICE_US);
	g.chip_cts_low = false;
	fake_sleep(NULL, 1000u);

	/* the client never gave the end of it: the open still ends well, by the firmware */
	log_reset();
	CHECK(chip.at != 0u);
	port_open();
	CHECK(chip.launches == 2u && log_has("the firmware is loaded again"));
	port_close();
	(void)dtv_bt_stop(&core);

	/* The client goes away while the open's own HCI_Reset leaves, after each of its bytes: the
	 * command is sent whole, and the next open finds a chip that listens. */
	for (uint32_t byte = 1u; byte <= 4u; byte++) {
		reset_all();
		start_ok();
		resets = chip.resets;
		g.abort_at_tx = byte;
		CHECK(dtv_bt_open(&core) == DTV_BT_EINTR);
		CHECK(core.run == DTV_BT_IDLE && core.loaded);
		fake_sleep(NULL, 5000u);
		CHECK(chip.at == 0u && chip.resets == resets + 1u);
		CHECK(open_after_cut(resets + 1u, 1u) < 5000u);
		port_close();
		(void)dtv_bt_stop(&core);
	}
}

static void case_rest_of_a_packet(void)
{
	/* The follower the shell cuts its rings with: over a stream of every kind of packet, in a
	 * ring that wraps, the rest of the packet at each byte is the distance to the next one. */
	static uint8_t stream[8192], ring[8192];
	static uint32_t ends[8192];
	struct dtv_bt_h4 at = {0u, 0u, 0u, 0u};
	uint32_t state = 77u, n = stream_make(stream, 6000u, &state, true), wrong = 0u, end = 0u;
	const uint32_t head = 8192u * 3u - 1000u;

	for (uint32_t i = 0; i + 300u < 1200u; i += 300u) { /* commands among them, one empty */
		static const uint8_t k_command[7] = {
		    DTV_BT_H4_COMMAND, 0x03u, 0x0cu, 3u, 1u, 4u, 2u};

		memcpy(stream + n, k_command, sizeof(k_command));
		n += (uint32_t)sizeof(k_command);
		memcpy(stream + n, k_command, 3u);
		stream[n + 3u] = 0u;
		n += 4u;
	}
	for (uint32_t i = 0; i < n; i++) { /* where the packet of each byte ends, by its header */
		uint32_t length;

		if (i < end) {
			ends[i] = end;
			continue;
		}
		switch (stream[i]) {
		case DTV_BT_H4_EVENT:
			length = 3u + stream[i + 2u];
			break;
		case DTV_BT_H4_COMMAND:
		case DTV_BT_H4_SCO:
			length = 4u + stream[i + 3u];
			break;
		default:
			length = 5u + le16(stream + i + 3u);
			break;
		}
		end = i + length;
		ends[i] = end;
	}
	CHECK(end == n);
	for (uint32_t i = 0; i < n; i++) {
		ring[(head + i) & (sizeof(ring) - 1u)] = stream[i];
	}
	for (uint32_t i = 0; i < n; i++) {
		bool between = dtv_bt_follow(&at, stream[i]);
		uint32_t left = ends[i] - (i + 1u), given = n - (i + 1u);

		wrong += between != (left == 0u);
		wrong += dtv_bt_rest(&at, ring, sizeof(ring), head + i + 1u, given) != left;
		if (left !=
		    0u) { /* the ring does not have the end: all of it belongs to the packet */
			wrong += dtv_bt_rest(&at, ring, sizeof(ring), head + i + 1u, left - 1u) !=
				 left - 1u;
		}
	}
	CHECK(wrong == 0u);
	/* a byte that starts nothing leaves the stream between two packets */
	CHECK(dtv_bt_follow(&at, 0x77u) && dtv_bt_follow(&at, 0u));
}

/* The padding that ends whatever packet a mutated stream leaves open: at a boundary a zero
 * cannot start one, and inside one it is payload.  A flipped length may ask for 64 KiB. */
static uint8_t k_pad[65536u + 300u];

static void case_stream_fuzz(void)
{
	/* 20,000 mutated H4 streams through the receive path under the sanitizers: bytes lost,
	 * flipped, inserted.  What must hold after each: nothing is invented (every byte the client
	 * has is one the chip sent, in their order), the parsers end at a boundary once the padding
	 * has passed, and a clean event that follows is delivered whole and alone. */
	static uint8_t seed[4096];
	static const uint8_t k_clean[16] = {0x04u, 0x0eu, 13u, 1u, 0x79u, 0xfcu, 0u, 0x5cu,
					    0u,	   0u,	  0u,  0u, 0u,	  0u,	 0u, 0u};
	uint32_t state = 0x9e3779b9u;
	unsigned long delivered = 0;
	uint32_t overruns_at = 0u;
	const char *rounds_text = getenv("BT_FUZZ_ROUNDS");
	uint32_t rounds = rounds_text != NULL ? (uint32_t)strtoul(rounds_text, NULL, 10) : 20000u;

	reset_all();
	start_ok();
	port_open();
	for (uint32_t round = 0; round < rounds; round++) {
		uint32_t n = stream_make(seed, 600u + rng_next(&state) % 600u, &state, false);
		uint32_t mutations = 1u + rng_next(&state) % 6u;
		uint32_t in_order = 0u;

		for (uint32_t i = 0; i < mutations && n > 8u; i++) {
			uint32_t at = rng_next(&state) % n;
			uint32_t kind = rng_next(&state) % 3u;

			if (kind == 0u) { /* a byte lost */
				memmove(seed + at, seed + at + 1u, n - at - 1u);
				n--;
			} else if (kind == 1u) { /* a byte flipped */
				seed[at] ^= (uint8_t)(1u << (rng_next(&state) % 8u));
			} else if (n < sizeof(seed)) { /* a byte inserted */
				memmove(seed + at + 1u, seed + at, n - at);
				seed[at] = (uint8_t)rng_next(&state);
				n++;
			}
		}
		/* the mutated stream, then the padding, at the rate of the line, the passes under
		 * them */
		client.len = 0;
		chip_event(seed, n, 100u);
		worker_run((uint64_t)n * 10u / 3u + 3000u); /* 3.33 us a byte on the line */
		{
			/* what the parsers still wait for: the packet's payload, or the event's end
			 */
			uint32_t pad;

			pthread_mutex_lock(&hw_mutex);
			pad = core.h4.left;
			if (core.event_used != 0u && 3u + core.event[2] - core.event_used > pad) {
				pad = 3u + core.event[2] - core.event_used;
			}
			pthread_mutex_unlock(&hw_mutex);
			pad += 16u;
			chip_event(k_pad, pad, 100u);
			worker_run((uint64_t)pad * 10u / 3u + 3000u);
		}
		/* nothing invented: every byte the client has is one the chip sent, in their order
		 * -- the stream's bytes, then the padding's zeros (an event the stream left open
		 * ends with them) */
		for (uint32_t at = 0; at < n && in_order < client.len; at++) {
			if (seed[at] == client.bytes[in_order]) {
				in_order++;
			}
		}
		while (in_order < client.len && client.bytes[in_order] == 0u) {
			in_order++;
		}
		if (in_order != client.len) {
			printf("FAIL round %u: of %u bytes delivered after the stream and the "
			       "padding, %u are "
			       "the chip's\n",
			       round, client.len, in_order);
			failed++;
			return;
		}
		delivered += client.len;
		if (core.stats.overruns != 0u && overruns_at == 0u) {
			overruns_at = round + 1u;
			printf("  the first overrun in round %u: stream %u bytes, bad type %u, "
			       "interrupts %u, "
			       "unmasked %u (%u while asserting), late %u, polling %u, ring %u, "
			       "fifo %u, ier "
			       "%u/%u, masked %u\n",
			       round, n, core.stats.bad_type, core.stats.interrupts, u.unmasked,
			       u.unmasked_asserting, core.stats.late, core.interrupts ? 0u : 1u,
			       core.rx_tail - core.rx_head, u.rx_count, u.ier, core.ier, u.masked);
		}
		/* the parsers end at a boundary: the next event is whole, alone and exact */
		client.len = 0;
		chip_event(k_clean, sizeof(k_clean), 500u);
		worker_run(5000u);
		if (client.len != sizeof(k_clean) ||
		    memcmp(client.bytes, k_clean, sizeof(k_clean)) != 0) {
			printf("FAIL round %u: after a mutated stream the clean event came as %u "
			       "bytes, "
			       "not %zu\n",
			       round, client.len, sizeof(k_clean));
			failed++;
			return;
		}
	}
	printf(
	    "  %lu bytes of %u mutated streams came through the parsers, %lu of them refused at a "
	    "boundary\n",
	    delivered, rounds, (unsigned long)core.stats.bad_type);
	CHECK(delivered > (unsigned long)rounds * 50u);
	CHECK(core.stats.overruns ==
	      0u); /* no byte was lost: what was refused was refused by the H4 rule */
	port_close();
	(void)dtv_bt_stop(&core);
}

/* ---- main -------------------------------------------------------------------------------------
 */

int main(void)
{
	case_begin("bring-up: the pins, the power cycle, the firmware, the address, the baud");
	case_bring_up();
	case_begin(
	    "the C0 stepping, the FIFO's depth, a UART without loopback, a ROM that keeps 115200");
	case_c0_fifo();
	case_begin("no firmware in the payload: the driver stops cleanly");
	case_no_firmware();
	case_begin("a firmware blob that is not a .hcd");
	case_bad_firmware();
	case_begin("a chip that does not answer: bounded, said once");
	case_chip_silent();
	case_begin("the clock does not move: the waits end by their counts");
	case_clock_frozen();
	case_begin("CTS held low: the transmitter waits, bounded");
	case_cts_low();
	case_begin("an interrupt that never comes: the slow poll rescues");
	case_interrupt_never_comes();
	case_begin("an event in pieces: nothing before it is whole");
	case_event_in_pieces();
	case_begin("a lost byte: the stream is followed again from the break");
	case_lost_byte();
	case_begin("a storm of bytes: everything, in order, no line per packet");
	case_storm();
	case_begin("the voice route behind a reset of macOS's");
	case_sco_route();
	case_begin("BlueTool's probe of the chip: the chip number it takes");
	case_chip_query();
	case_begin("a refused command and a hardware error: counted, delivered");
	case_refused_and_errors();
	case_begin("a port closed while it opens");
	case_port_closed_while_opening();
	case_begin("the lock the Wi-Fi driver shares: with it, and without");
	case_shared_lock();
	case_begin("the client's commands to the chip: whole, in order");
	case_stream_tx();
	case_begin("the guard: BlueTool never reaches the chip, and no client loads code");
	case_guard();
	case_begin("the chip's answer to a cancel nobody sent: kept, with its failed connection");
	case_cancel_unasked();
	case_begin(
	    "a port closed in the middle of what the chip sends: read away, not read as new");
	case_cut_received();
	case_begin("a port closed in the middle of a command: the chip gets its end");
	case_cut_sent();
	case_begin("the rest of a packet, at every byte of a stream");
	case_rest_of_a_packet();
	case_begin("20,000 mutated H4 streams");
	case_stream_fuzz();
	printf("%u checks, %u failed\n", checks, failed);
	return failed == 0u ? 0 : 1;
}
