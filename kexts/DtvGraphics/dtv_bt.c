/*
 * The Bluetooth half of the CYW43455 of the Raspberry Pi 5, on BCM2712's UARTA: the core.
 *
 * See dtv_bt.h for the contract, the sources and the register facts.  This file holds the device
 * logic and nothing else: the UART, the pins and the clock are reached through the ops, and every
 * wait is bounded by the clock and by a count of polls.
 *
 * Taken from Project Malum, commit 8bb9bed (malum-kext/bluetooth_cyw43455.cpp, bt_uart.hpp,
 * bt_h4.hpp, bt_hci.hpp, radio_pins.cpp, MIT), and through it from Pectin (github.com/Cosmo/pectin,
 * 60541f9, "ported with permission", MIT), whose driver Malum's is: the power cycle, the download
 * of the firmware, the baud changes, the FIFO service and its probe, the wake a packet, the voice
 * route, the port opened and closed.  What was changed: C11 over a struct of ops instead of C++
 * templates over MmioRegion and the KPI; the interrupt takes the UART's own spin lock and only
 * moves bytes, the thread does the rest; the line is unmasked by the thread, as the Wi-Fi's is; the
 * GPIO and pin-controller words are changed under the lock the Wi-Fi driver shares; a break of the
 * stream is followed down to the parser of the caller; the waits bounded twice.
 *
 * What a port that opens and closes leaves of a packet, on both sides of the wire, is after Pectin,
 * commit 9339450 (MIT): a packet that began is finished, or read to its end and dropped.
 *
 * Linux (GPL-2.0) was read for how the hardware behaves and never copied.
 */

#include "dtv_bt.h"

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "dtv_bt: the HCI structures are little-endian, and this core reads them as such"
#endif

/* clang-format off */
/* ---- The pin controller -----------------------------------------------------------------------
 * DTS bcm2712-rpi-5-b.dts: uarta_24_pins puts gpio24 (RTS) and gpio26 (TXD) in uart0 with no
 * bias, gpio25 (CTS) and gpio27 (RXD) in uart0 pulled up; bt_shutdown_pins has gpio29 as a plain
 * gpio.  The two steppings of BCM2712 put the mux and the pad fields elsewhere and name the RTS
 * function differently (M/bluetooth_cyw43455.cpp configure_pinctrl, 147-161; M/board_info.hpp).
 * Each line is: {the register, the mask of its bits, the value}. */
struct dtv_bt_pin {
	uint32_t word;
	uint32_t mask;
	uint32_t value;
};

static const struct dtv_bt_pin k_pins_d0[2] = {
    /* D0, mux register 2: gpio24..27 are bits 0..15, function 4 (uart0); gpio29 is bits 20..23, 0 (gpio) */
    {0x08u, 0x00f0ffffu, 0x00004444u},
    /* D0, pad register 5: gpio24 none (bits 12..13), gpio25 up (14..15), gpio26 none (16..17), gpio27 up (18..19) */
    {0x14u, 0x000ff000u, (0u << 12) | (2u << 14) | (0u << 16) | (2u << 18)},
};
static const struct dtv_bt_pin k_pins_c0[2] = {
    /* C0, mux register 3: gpio24 is function 3 (uart0 RTS), gpio25..27 function 4 (uart0); gpio29 is 0 */
    {0x0cu, 0x00f0ffffu, 0x00004443u},
    /* C0, pad register 9: gpio24 none (bits 2..3), gpio25 up (4..5), gpio26 none (6..7), gpio27 up (8..9) */
    {0x24u, 0x000003fcu, (0u << 2) | (2u << 4) | (0u << 6) | (2u << 8)},
};

#define BT_ON_BIT (1u << DTV_BT_ON)

/* ---- The bounds of the link ------------------------------------------------------------------ */
#define DTV_BT_IDLE_INTERRUPTS 1024u /* M/: an interrupt that moves nothing, this many times in a row, switches the line off */
#define DTV_BT_LATE_MAX 16u	   /* M/: so many passes a wake should have spared, more than interrupts taken */
#define DTV_BT_WAIT_ACTIVE_US 20000u	  /* interrupts, bytes moving */
#define DTV_BT_WAIT_QUIET_US 250000u	  /* interrupts, a second without a byte */
#define DTV_BT_WAIT_POLL_US 1000u	  /* polling, bytes moving */
#define DTV_BT_WAIT_POLL_SLOW_US 4000u	  /* polling, 50 ms without a byte */
#define DTV_BT_WAIT_SLEEP_US 1000000000u   /* not running: a second, in case nobody wakes the thread */

/* ---- Small helpers ------------------------------------------------------------------------- */

#define LOG_PREFIX "dtv bt: "
#define LOG_FORMAT_MAX 192u

static void logv(const struct dtv_bt *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void
logv(const struct dtv_bt *b, const char *fmt, ...)
{
	char line[LOG_FORMAT_MAX];
	uint32_t n = 0;
	va_list ap;

	if (b->ops->log == NULL) {
		return;
	}
	while (LOG_PREFIX[n] != '\0' && n < LOG_FORMAT_MAX - 1u) {
		line[n] = LOG_PREFIX[n];
		n++;
	}
	for (uint32_t i = 0; fmt[i] != '\0' && n < LOG_FORMAT_MAX - 1u; i++) {
		line[n++] = fmt[i];
	}
	line[n] = '\0';
	va_start(ap, fmt);
	b->ops->log(b->ctx, line, ap);
	va_end(ap);
}

static inline uint32_t
rd32(const struct dtv_bt *b, volatile void *win, uint32_t off)
{
	return b->ops->rd32(b->ctx, win, off);
}

static inline void
wr32(const struct dtv_bt *b, volatile void *win, uint32_t off, uint32_t val)
{
	b->ops->wr32(b->ctx, win, off, val);
}

static inline uint64_t
now_us(const struct dtv_bt *b)
{
	return b->ops->now_us(b->ctx);
}

static inline void
delay_us(const struct dtv_bt *b, uint32_t us)
{
	b->ops->sleep_us(b->ctx, us);
}

/* How much of a wait is left, in microseconds: never less than one step, so that the count of
 * polls of a wait bounds it when the clock does not move. */
static inline uint32_t
left_us(const struct dtv_bt *b, uint64_t deadline)
{
	uint64_t now = now_us(b);

	return now >= deadline ? DTV_BT_STEP_US : (uint32_t)(deadline - now);
}

static inline uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static inline void
copy(uint8_t *to, const uint8_t *from, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		to[i] = from[i];
	}
}

static inline void
hw_lock(struct dtv_bt *b)
{
	if (b->ops->hw_lock != NULL) {
		b->ops->hw_lock(b->ctx);
	}
}

static inline void
hw_unlock(struct dtv_bt *b)
{
	if (b->ops->hw_unlock != NULL) {
		b->ops->hw_unlock(b->ctx);
	}
}

/* ---- The pin controller and BT_ON ------------------------------------------------------------
 * A read-modify-write of one word of the two blocks the Wi-Fi driver changes too: under
 * ops->shared_lock, so that neither driver undoes the other's bits (WL_ON against BT_ON).  The
 * answer is what the mask held before. */
static uint32_t
pins_update(struct dtv_bt *b, volatile void *win, uint32_t off, uint32_t mask, uint32_t value)
{
	bool shared = b->ops->shared_lock != NULL;
	uint32_t word;

	if (shared) {
		b->ops->shared_lock(b->ctx);
	}
	word = rd32(b, win, off);
	wr32(b, win, off, (word & ~mask) | (value & mask));
	if (shared) {
		b->ops->shared_unlock(b->ctx);
	}
	return word & mask;
}

static void
pins_configure(struct dtv_bt *b)
{
	const struct dtv_bt_pin *pins = b->stepping_d0 ? k_pins_d0 : k_pins_c0;

	b->saved_mux = pins_update(b, b->pinctrl, pins[0].word, pins[0].mask, pins[0].value);
	b->saved_pull = pins_update(b, b->pinctrl, pins[1].word, pins[1].mask, pins[1].value);
	b->pins_configured = true;
}

static void
pins_restore(struct dtv_bt *b)
{
	const struct dtv_bt_pin *pins = b->stepping_d0 ? k_pins_d0 : k_pins_c0;

	if (!b->pins_configured) {
		return;
	}
	(void)pins_update(b, b->pinctrl, pins[0].word, pins[0].mask, b->saved_mux);
	(void)pins_update(b, b->pinctrl, pins[1].word, pins[1].mask, b->saved_pull);
	b->pins_configured = false;
}

/*
 * BT_ON (gpio 29, active high): a push-pull output, driven as asked; the state its three bits had
 * is kept for dtv_bt_stop().  WL_ON (gpio 28) is another bit of the same three words and is not
 * touched: each write changes BT_ON's bit alone.
 */
static void
bt_on(struct dtv_bt *b, bool on)
{
	if (!b->bt_on_saved) {
		b->saved_gpio_oden = rd32(b, b->gpio, DTV_BT_GPIO_ODEN) & BT_ON_BIT;
		b->saved_gpio_data = rd32(b, b->gpio, DTV_BT_GPIO_DATA) & BT_ON_BIT;
		b->saved_gpio_dir = rd32(b, b->gpio, DTV_BT_GPIO_DIR) & BT_ON_BIT;
		b->bt_on_saved = true;
	}
	(void)pins_update(b, b->gpio, DTV_BT_GPIO_ODEN, BT_ON_BIT, 0u);
	(void)pins_update(b, b->gpio, DTV_BT_GPIO_DATA, BT_ON_BIT, on ? BT_ON_BIT : 0u);
	(void)pins_update(b, b->gpio, DTV_BT_GPIO_DIR, BT_ON_BIT, 0u);
	b->bt_on = on;
}

/* The half's power cycle (M/power_cycle_cyw43455): low 50 ms, then high 150 ms. */
static void
power_cycle(struct dtv_bt *b)
{
	bt_on(b, false);
	delay_us(b, DTV_BT_ON_LOW_US);
	bt_on(b, true);
	delay_us(b, DTV_BT_ON_HIGH_US);
}

/* ---- The UART, byte by byte: the bring-up and a port's resynchronisation ---------------------- */

/*
 * The line status, its error bits counted: they clear when it is read, so every read counts
 * them.  `overrun` says whether a byte was lost (M/bt_uart.hpp read_lsr).
 */
static uint32_t
lsr_count(struct dtv_bt *b, bool *overrun)
{
	uint32_t value = rd32(b, b->uart, DTV_BT_UART_LSR);

	*overrun = (value & DTV_BT_LSR_OVERRUN) != 0u;
	if (*overrun) {
		b->stats.overruns++;
	}
	if ((value & DTV_BT_LSR_LINE_ERROR) != 0u) {
		b->stats.line_errors++;
	}
	return value;
}

/*
 * One byte out, when the transmit FIFO is empty: at most timeout_us, by the clock and by polls.
 * Only the first byte of a command heeds an abort: the chip would take the next command for the
 * bytes missing from one that was cut.
 */
static int
tx_byte(struct dtv_bt *b, uint8_t byte, uint32_t timeout_us, bool first)
{
	uint64_t start = now_us(b);
	uint32_t polls = timeout_us / DTV_BT_STEP_US + 1u;
	bool overrun;

	for (uint32_t i = 0;; i++) {
		if ((lsr_count(b, &overrun) & DTV_BT_LSR_THRE) != 0u) {
			wr32(b, b->uart, DTV_BT_UART_DR, byte);
			b->stats.tx_bytes++;
			return DTV_BT_OK;
		}
		if (first && b->aborted != 0u) {
			return DTV_BT_EINTR;
		}
		if (i >= polls || now_us(b) - start >= timeout_us) {
			return DTV_BT_ETIMEDOUT;
		}
		delay_us(b, DTV_BT_STEP_US);
	}
}

/*
 * One byte in, at most timeout_us.  M/uarta_rx_byte_poll: two milliseconds close to the line (a
 * step at a time), then a sleep a millisecond: with automatic flow control the chip waits at the
 * receive trigger meanwhile, so nothing is lost.
 */
static int
rx_byte(struct dtv_bt *b, uint8_t *out, uint32_t timeout_us)
{
	uint64_t start = now_us(b);
	uint32_t polls = timeout_us / DTV_BT_STEP_US + 1u;
	bool overrun;

	for (uint32_t i = 0;; i++) {
		if ((lsr_count(b, &overrun) & DTV_BT_LSR_DATA) != 0u) {
			*out = (uint8_t)(rd32(b, b->uart, DTV_BT_UART_DR) & 0xffu);
			b->stats.rx_bytes++;
			return DTV_BT_OK;
		}
		if (b->aborted != 0u) {
			return DTV_BT_EINTR;
		}
		if (i >= polls || now_us(b) - start >= timeout_us) {
			return DTV_BT_ETIMEDOUT;
		}
		delay_us(b, now_us(b) - start < DTV_BT_RX_FIRST_US ? DTV_BT_STEP_US : 1000u);
	}
}

/*
 * Reads away what the chip had left to send when the port was closed.  RTS stopped it at any byte,
 * the rest comes as soon as the FIFO is read, and taken for a new packet it hides the answer to the
 * reset that follows: a 0x04 in it reads as an event of up to 255 bytes (P/9339450).  Ends when the
 * line is silent; a chip that never is goes on to the reset all the same.
 */
static void
drain_rx(struct dtv_bt *b)
{
	uint64_t start = now_us(b), last = start;
	uint32_t polls = DTV_BT_DRAIN_US / DTV_BT_STEP_US + 1u, before = b->stats.rx_stale;
	bool overrun;

	for (uint32_t i = 0; i < polls && b->aborted == 0u; i++) {
		for (uint32_t n = 0;
		    n < DTV_BT_FIFO_MAX && (lsr_count(b, &overrun) & DTV_BT_LSR_DATA) != 0u; n++) {
			(void)rd32(b, b->uart, DTV_BT_UART_DR);
			b->stats.rx_bytes++;
			b->stats.rx_stale++;
			last = now_us(b);
		}
		if (now_us(b) - last >= DTV_BT_SILENT_US || now_us(b) - start >= DTV_BT_DRAIN_US) {
			break;
		}
		delay_us(b, DTV_BT_STEP_US);
	}
	if (b->stats.rx_stale != before) {
		logv(b, "%u bytes of the chip's for the last client read away before the open",
		    b->stats.rx_stale - before);
	}
}

/*
 * The line control: 8N1, the divisor of `baud` (the clock over 16 times the rate, rounded as
 * M/uarta_set_baud does), the FIFOs cleared with the trigger at half depth, RTS and automatic
 * flow control.  The transmitter is given 50 ms to finish what it holds; what came meanwhile is
 * dropped; the interrupts stay off until the link runs (ier is the mirror of the register).
 */
static void
uart_set_baud(struct dtv_bt *b, uint32_t baud)
{
	uint32_t div = (uint32_t)(((uint64_t)DTV_BT_CLOCK_HZ + (uint64_t)baud * 8u) /
	    ((uint64_t)baud * 16u));
	uint64_t start = now_us(b);
	uint32_t polls = DTV_BT_IDLE_US / DTV_BT_STEP_US + 1u;
	bool overrun;

	if (div == 0u || div > 0xffffu) {
		return;
	}
	for (uint32_t i = 0; (lsr_count(b, &overrun) & DTV_BT_LSR_IDLE) == 0u; i++) {
		if (i >= polls || now_us(b) - start >= DTV_BT_IDLE_US) {
			break;
		}
		delay_us(b, DTV_BT_STEP_US);
	}
	wr32(b, b->uart, DTV_BT_UART_IER, 0u);
	wr32(b, b->uart, DTV_BT_UART_LCR, DTV_BT_LCR_8N1 | DTV_BT_LCR_DLAB);
	wr32(b, b->uart, DTV_BT_UART_DR, div & 0xffu);
	wr32(b, b->uart, DTV_BT_UART_IER, (div >> 8) & 0xffu);
	wr32(b, b->uart, DTV_BT_UART_LCR, DTV_BT_LCR_8N1);
	wr32(b, b->uart, DTV_BT_UART_FCR, DTV_BT_FCR_ENABLE_CLEAR);
	wr32(b, b->uart, DTV_BT_UART_MCR, DTV_BT_MCR_RUN);
	for (uint32_t i = 0; i < DTV_BT_FIFO_MAX; i++) {
		if ((lsr_count(b, &overrun) & DTV_BT_LSR_DATA) == 0u) {
			break;
		}
		(void)rd32(b, b->uart, DTV_BT_UART_DR);
	}
	b->ier = 0u;
}

/*
 * The depth of the transmit FIFO, found in the UART's internal loopback (M/bt_uart.hpp
 * probe_fifo): the largest power of two of 16, 32 and 64 whose bytes, written in one go, all come
 * back in order.  Nothing reaches the TX pin.  A UART that does not loop back is taken as a plain
 * 16550A.  The caller sets the line again afterwards.
 */
static uint32_t
probe_fifo(struct dtv_bt *b)
{
	uint32_t found = DTV_BT_FIFO_DEFAULT;
	bool overrun;

	wr32(b, b->uart, DTV_BT_UART_IER, 0u);
	wr32(b, b->uart, DTV_BT_UART_LCR, DTV_BT_LCR_8N1 | DTV_BT_LCR_DLAB);
	wr32(b, b->uart, DTV_BT_UART_DR, 2u); /* 3 Mbaud: 3.3 us a byte, slower than the writes below */
	wr32(b, b->uart, DTV_BT_UART_IER, 0u);
	wr32(b, b->uart, DTV_BT_UART_LCR, DTV_BT_LCR_8N1);
	wr32(b, b->uart, DTV_BT_UART_MCR, DTV_BT_MCR_LOOP);
	for (uint32_t depth = DTV_BT_FIFO_MAX; depth >= DTV_BT_FIFO_DEFAULT; depth >>= 1) {
		uint32_t good = 0;

		wr32(b, b->uart, DTV_BT_UART_FCR, DTV_BT_FCR_ENABLE_CLEAR);
		delay_us(b, DTV_BT_STEP_US);
		for (uint32_t i = 0; i < depth; i++) {
			wr32(b, b->uart, DTV_BT_UART_DR, (i * 37u + 11u) & 0xffu);
		}
		delay_us(b, 400u);
		while (good < depth && (lsr_count(b, &overrun) & DTV_BT_LSR_DATA) != 0u &&
		    (rd32(b, b->uart, DTV_BT_UART_DR) & 0xffu) == ((good * 37u + 11u) & 0xffu)) {
			good++;
		}
		if (good == depth) {
			found = depth;
			break;
		}
	}
	wr32(b, b->uart, DTV_BT_UART_FCR, DTV_BT_FCR_ENABLE_CLEAR);
	wr32(b, b->uart, DTV_BT_UART_MCR, 0u);
	return found;
}

/* ---- HCI, command and answer: the bring-up ---------------------------------------------------
 * Writes the command as H4 and waits for its Command Complete (M/hci_cmd_sync).  The other
 * events are read and dropped; `resp` receives the event's return parameters as they came (the
 * count of commands, the opcode, the status, then the command's own), at most `cap` of them, and
 * `resp_len` their length.  Returns 0, EIO when the status is not 0 (b->last_status), ETIMEDOUT
 * when nothing or something else answers, EINTR when aborted.  Polled, with the interrupts off:
 * one thread at a time (run is DTV_BT_PREPARING). */
static int
hci_command(struct dtv_bt *b, uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *resp,
    uint32_t cap, uint32_t *resp_len, uint32_t timeout_us)
{
	uint8_t header[4] = {DTV_BT_H4_COMMAND, (uint8_t)opcode, (uint8_t)(opcode >> 8), plen};
	uint64_t deadline = now_us(b) + timeout_us;
	uint32_t polls = timeout_us / DTV_BT_STEP_US + 1u;
	int rc;

	for (uint32_t i = 0; i < 4u; i++) {
		rc = tx_byte(b, header[i], left_us(b, deadline), i == 0u);
		if (rc != DTV_BT_OK) {
			return rc;
		}
	}
	for (uint32_t i = 0; i < plen; i++) {
		rc = tx_byte(b, params[i], left_us(b, deadline), false);
		if (rc != DTV_BT_OK) {
			return rc;
		}
	}
	/* Bounded by a count too: a chip that talks of something else cannot hold the caller. */
	for (uint32_t i = 0; i < polls; i++) {
		uint8_t type = 0, code = 0, len = 0;
		uint8_t body[255];

		rc = rx_byte(b, &type, left_us(b, deadline));
		if (rc != DTV_BT_OK) {
			return rc;
		}
		if (type != DTV_BT_H4_EVENT) {
			b->stats.bad_type++;
			continue;
		}
		rc = rx_byte(b, &code, left_us(b, deadline));
		if (rc == DTV_BT_OK) {
			rc = rx_byte(b, &len, left_us(b, deadline));
		}
		if (rc != DTV_BT_OK) {
			return rc;
		}
		for (uint32_t j = 0; j < len; j++) {
			rc = rx_byte(b, &body[j], left_us(b, deadline));
			if (rc != DTV_BT_OK) {
				return rc;
			}
		}
		if (code == DTV_BT_HCI_EVENT_HARDWARE_ERROR && len != 0u) {
			b->stats.hardware_errors++;
			b->stats.last_hardware_error = body[0];
		}
		if (code != DTV_BT_HCI_EVENT_COMPLETE || len < 4u || le16(body + 1) != opcode) {
			continue;
		}
		*resp_len = len;
		b->last_status = body[3];
		if (resp != NULL && cap != 0u) {
			copy(resp, body, len < cap ? len : cap);
		}
		return body[3] == 0u ? DTV_BT_OK : DTV_BT_EIO;
	}
	return DTV_BT_ETIMEDOUT;
}

/* HCI_Reset until it is answered (M/hci_reset_retry): the tries of the bring-up, 50 ms apart. */
static int
hci_reset_retry(struct dtv_bt *b, uint32_t tries)
{
	int rc = DTV_BT_ETIMEDOUT;

	for (uint32_t i = 0; i < tries; i++) {
		uint8_t resp[16];
		uint32_t len = 0;

		rc = hci_command(b, DTV_BT_HCI_RESET, NULL, 0u, resp, sizeof(resp), &len, DTV_BT_CMD_US);
		if (rc == DTV_BT_OK || rc == DTV_BT_EINTR) {
			return rc;
		}
		if (i + 1u < tries) {
			delay_us(b, 50000u);
		}
	}
	return rc;
}

/* The chip is told its new rate, then the UART follows (M/hci_set_baud). */
static int
hci_set_baud(struct dtv_bt *b, uint32_t baud)
{
	uint8_t params[6] = {0u, 0u, (uint8_t)baud, (uint8_t)(baud >> 8), (uint8_t)(baud >> 16),
	    (uint8_t)(baud >> 24)};
	uint8_t resp[16];
	uint32_t len = 0;
	int rc;

	rc = hci_command(b, DTV_BT_HCI_VSC_UPDATE_BAUD_RATE, params, 6u, resp, sizeof(resp), &len,
	    DTV_BT_CMD_US);
	if (rc != DTV_BT_OK) {
		return rc;
	}
	delay_us(b, 10000u);
	uart_set_baud(b, baud);
	delay_us(b, 10000u);
	return DTV_BT_OK;
}

/* ---- The firmware, the address and the voice ------------------------------------------------- */

/*
 * The records of a .hcd checked against its size before the first goes out: an opcode (two
 * bytes), a length and its parameters, the last one Launch_RAM.  Answers 0 and the count, or
 * EINVAL for what is not such a file (M/upload_cyw43455_firmware's walk, made a check of ours).
 */
static int
hcd_check(const uint8_t *hcd, uint32_t size, uint32_t *records)
{
	uint32_t off = 0u, last = 0u, n = 0u;

	if (size < 3u || size > DTV_BT_HCD_MAX) {
		return DTV_BT_EINVAL;
	}
	while (off < size) {
		if (size - off < 3u || size - off - 3u < hcd[off + 2u]) {
			return DTV_BT_EINVAL;
		}
		last = off;
		off += 3u + hcd[off + 2u];
		if (++n > DTV_BT_HCD_RECORDS_MAX) {
			return DTV_BT_EINVAL;
		}
	}
	if (le16(hcd + last) != DTV_BT_HCI_VSC_LAUNCH_RAM) {
		return DTV_BT_EINVAL;
	}
	*records = n;
	return DTV_BT_OK;
}

/*
 * The address the chip takes: the Ethernet port's with its last 24 bits plus two, as the Wi-Fi's
 * is that one plus one (dtv_cyw43455.c); else a locally administered one of ours.  The three
 * ports of a board then have three addresses.
 */
static void
address_of_board(struct dtv_bt *b)
{
	static const uint8_t local[6] = {0x02u, 0x44u, 0x54u, 0x42u, 0x54u, 0x02u};
	uint8_t mac[6] = {0u, 0u, 0u, 0u, 0u, 0u};
	uint32_t nic;

	copy(b->address, local, 6u);
	b->address_source = DTV_BT_ADDRESS_LOCAL;
	if (b->ops->board_mac == NULL || b->ops->board_mac(b->ctx, mac) != 0) {
		return;
	}
	if ((mac[0] & 1u) != 0u ||
	    (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u) {
		return;
	}
	nic = (((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5]);
	nic = (nic + 2u) & 0xffffffu;
	b->address[0] = mac[0];
	b->address[1] = mac[1];
	b->address[2] = mac[2];
	b->address[3] = (uint8_t)(nic >> 16);
	b->address[4] = (uint8_t)(nic >> 8);
	b->address[5] = (uint8_t)nic;
	b->address_source = DTV_BT_ADDRESS_BOARD;
}

static int
write_sco_route(struct dtv_bt *b)
{
	uint8_t resp[16];
	uint32_t len = 0;

	return hci_command(b, DTV_BT_HCI_VSC_WRITE_SCO_ROUTE, b->sco_route, 5u, resp, sizeof(resp),
	    &len, DTV_BT_CMD_US);
}

/*
 * A headset's voice over HCI (M/route_voice_to_hci): the Pi 5 wires no audio link to the chip's
 * PCM port, so the route is set to HCI.  Whether a reset drops it is learned from a read-back:
 * when it does, dtv_bt_take_rx writes it again behind every HCI_Reset of macOS's.
 */
static void
route_voice(struct dtv_bt *b)
{
	uint8_t reply[16];
	uint32_t len = 0;
	const char *result = "not supported by the controller";

	b->sco_keep = false;
	b->version.sco_route = 0u;
	b->sco_route[0] = 0u;
	if (hci_command(b, DTV_BT_HCI_VSC_READ_SCO_ROUTE, NULL, 0u, reply, sizeof(reply), &len,
	        DTV_BT_CMD_US) != DTV_BT_OK ||
	    len < 9u) {
		logv(b, "voice route: %s", result);
		return;
	}
	/* the return parameters: the count, the opcode, the status, then the five bytes of the route */
	copy(b->sco_route, reply + 4, 5u);
	b->sco_route[0] = 1u;
	b->version.sco_route = 1u;
	if (write_sco_route(b) != DTV_BT_OK) {
		result = "refused by the controller";
	} else if (hci_reset_retry(b, 2u) == DTV_BT_OK &&
	    hci_command(b, DTV_BT_HCI_VSC_READ_SCO_ROUTE, NULL, 0u, reply, sizeof(reply), &len,
	        DTV_BT_CMD_US) == DTV_BT_OK) {
		b->sco_keep = len < 9u || reply[4] != 1u;
		result = b->sco_keep ? "HCI, written again after each reset" : "HCI, kept over a reset";
		if (b->sco_keep) {
			(void)write_sco_route(b);
		}
	} else {
		b->sco_keep = true;
		result = "HCI, not read back";
	}
	logv(b, "voice route: %s", result);
}

/*
 * The firmware loaded and the link at 3 Mbaud (M/upload_cyw43455_firmware), from HCI_Reset in
 * the ROM at 115200 to HCI_Reset answered at 3 Mbaud.  The chip is powered before, and the UART
 * set to 115200.
 */
static int
load_firmware(struct dtv_bt *b, const uint8_t *hcd, uint32_t size, uint32_t records,
    bool *in_download)
{
	uint8_t resp[32];
	uint32_t len = 0;
	uint64_t download_start;
	uint32_t off = 0u;
	int rc;

	rc = hci_reset_retry(b, DTV_BT_RESET_TRIES);
	if (rc != DTV_BT_OK) {
		logv(b, "HCI_Reset is not answered in the ROM (LSR=%02x MSR=%02x, %u tries)",
		    rd32(b, b->uart, DTV_BT_UART_LSR), rd32(b, b->uart, DTV_BT_UART_MSR),
		    DTV_BT_RESET_TRIES);
		return rc;
	}

	/* 3 Mbaud for the download when the ROM takes it; else the load goes at 115200. */
	if (hci_set_baud(b, DTV_BT_BAUD_HIGH) == DTV_BT_OK) {
		logv(b, "the ROM ready: the download at %u baud", DTV_BT_BAUD_HIGH);
	} else {
		uart_set_baud(b, DTV_BT_BAUD_INIT);
		logv(b, "the ROM keeps %u baud for the download", DTV_BT_BAUD_INIT);
	}

	rc = hci_command(b, DTV_BT_HCI_VSC_DOWNLOAD_MINIDRIVER, NULL, 0u, resp, sizeof(resp), &len,
	    DTV_BT_CMD_US);
	if (rc != DTV_BT_OK) {
		logv(b, "the minidriver is not accepted (%d)", rc);
		return rc;
	}
	delay_us(b, 50000u);
	*in_download = true; /* the chip heard its ROM: a second attempt would come to the same */

	download_start = now_us(b);
	for (uint32_t rec = 0; rec < records; rec++) {
		uint16_t opcode = le16(hcd + off);
		uint8_t plen = hcd[off + 2u];

		rc = hci_command(b, opcode, hcd + off + 3u, plen, resp, sizeof(resp), &len,
		    DTV_BT_DOWNLOAD_CMD_US);
		if (rc != DTV_BT_OK) {
			logv(b, "record %u of the firmware (opcode %04x, %u bytes) is not answered (%d)",
			    rec, opcode, plen, rc);
			return rc;
		}
		off += 3u + plen;
		if (now_us(b) - download_start >= DTV_BT_DOWNLOAD_US) {
			logv(b, "the load of the firmware went past %u ms at record %u of %u",
			    DTV_BT_DOWNLOAD_US / 1000u, rec + 1u, records);
			return DTV_BT_ETIMEDOUT;
		}
	}

	/* The firmware in RAM comes up at 115200 whatever the rate of the download was. */
	uart_set_baud(b, DTV_BT_BAUD_INIT);
	delay_us(b, 250000u);
	uart_set_baud(b, DTV_BT_BAUD_INIT);
	rc = hci_reset_retry(b, DTV_BT_RESET_TRIES);
	if (rc != DTV_BT_OK) {
		logv(b, "the firmware in RAM does not answer HCI_Reset at %u baud", DTV_BT_BAUD_INIT);
		return rc;
	}

	/* Read_Local_Version: the return parameters after its status (M/: resp[4] to resp[11]). */
	len = 0u;
	if (hci_command(b, DTV_BT_HCI_READ_LOCAL_VERSION, NULL, 0u, resp, sizeof(resp), &len,
	        DTV_BT_CMD_US) == DTV_BT_OK &&
	    len >= 9u) {
		b->version.hci_version = resp[4];
		b->version.hci_revision = le16(resp + 5);
		b->version.lmp_version = resp[7];
		b->version.manufacturer = le16(resp + 8);
		b->version.lmp_subversion = len >= 12u ? le16(resp + 10) : 0u;
		logv(b,
		    "firmware live (%u records, %u bytes): HCI %u rev %04x, LMP %u, manufacturer %04x, LMP subversion %04x",
		    records, size, b->version.hci_version, b->version.hci_revision,
		    b->version.lmp_version, b->version.manufacturer, b->version.lmp_subversion);
	}
	b->version.hcd_bytes = size;
	b->version.hcd_records = records;
	len = 0u;
	if (hci_command(b, DTV_BT_HCI_LE_READ_LOCAL_FEATURES, NULL, 0u, resp, sizeof(resp), &len,
	        DTV_BT_CMD_US) == DTV_BT_OK &&
	    len >= 12u) { /* the count, the opcode, the status, then eight bytes of features */
		b->version.le_features = (uint32_t)resp[4] | ((uint32_t)resp[5] << 8) |
		    ((uint32_t)resp[6] << 16) | ((uint32_t)resp[7] << 24);
		logv(b, "LE features %08x (2 M PHY %u, coded PHY %u)", b->version.le_features,
		    (b->version.le_features >> 8) & 1u, (b->version.le_features >> 11) & 1u);
	}

	/* The address: 0xfc01 takes it least significant byte first. */
	{
		uint8_t params[6];

		for (uint32_t i = 0; i < 6u; i++) {
			params[i] = b->address[5u - i];
		}
		if (hci_command(b, DTV_BT_HCI_VSC_WRITE_BD_ADDR, params, 6u, resp, sizeof(resp),
		        &len, DTV_BT_CMD_US) == DTV_BT_OK) {
			/* the vendor part only: the rest is the board's own */
			logv(b, "address taken (%s): vendor %02x:%02x:%02x",
			    b->address_source == DTV_BT_ADDRESS_BOARD ? "the Ethernet port's, plus two"
								       : "a local one",
			    b->address[0], b->address[1], b->address[2]);
		} else {
			logv(b, "the address is refused (%u): the chip keeps its own", b->last_status);
		}
	}

	rc = hci_set_baud(b, DTV_BT_BAUD_HIGH);
	if (rc != DTV_BT_OK) {
		logv(b, "the chip does not take %u baud (%d)", DTV_BT_BAUD_HIGH, rc);
		return rc;
	}
	rc = hci_reset_retry(b, DTV_BT_RESET_TRIES);
	if (rc != DTV_BT_OK) {
		logv(b, "HCI_Reset is not answered at %u baud", DTV_BT_BAUD_HIGH);
		return rc;
	}
	logv(b, "the link at %u baud 8N1, flow control by RTS and CTS", DTV_BT_BAUD_HIGH);
	return DTV_BT_OK;
}

/* The chip from its power cycle to its link at 3 Mbaud, the voice routed. */
static int
bring_up(struct dtv_bt *b, const uint8_t *hcd, uint32_t size, uint32_t records, bool *in_download)
{
	int rc;

	power_cycle(b);
	uart_set_baud(b, DTV_BT_BAUD_INIT);
	rc = load_firmware(b, hcd, size, records, in_download);
	if (rc == DTV_BT_OK) {
		route_voice(b);
	}
	return rc;
}

/* ---- The H4 framing --------------------------------------------------------------------------
 * One state machine for the three who follow the stream (Core Vol 4 Part A §3): the interrupt,
 * which wants to know when a packet ends; the parser of the caller; the follower of the caller's
 * own commands.  INSIDE: the byte is within a packet; END: it ended one; BAD: at a boundary, it
 * cannot start one and is dropped.  Bounded: a packet ends after its header and its length, 5 and
 * 65535 bytes at the most, so a stream that lost a byte is back at a boundary within that. */
#define DTV_BT_H4_INSIDE 0
#define DTV_BT_H4_END 1
#define DTV_BT_H4_BAD (-1)

static int
h4_step(struct dtv_bt_h4 *h, uint8_t byte)
{
	bool two;

	if (h->left != 0u) {
		h->left--;
		if (h->left != 0u) {
			return DTV_BT_H4_INSIDE;
		}
		h->type = 0u;
		return DTV_BT_H4_END;
	}
	if (h->type == 0u) {
		if (byte < DTV_BT_H4_ACL || byte > DTV_BT_H4_ISO) {
			return DTV_BT_H4_BAD;
		}
		h->type = byte;
		h->at = 0u;
		return DTV_BT_H4_INSIDE;
	}
	h->at++;
	two = h->type == DTV_BT_H4_ACL || h->type == DTV_BT_H4_ISO;
	/* the header after the type: event 2 bytes, SCO 3, ACL and ISO 4; its last byte is the length */
	if (h->at < (h->type == DTV_BT_H4_EVENT ? 2u : two ? 4u : 3u)) {
		h->low = byte;
		return DTV_BT_H4_INSIDE;
	}
	h->left = two ? ((uint32_t)h->low |
			 ((uint32_t)(h->type == DTV_BT_H4_ISO ? (byte & 0x3fu) : byte) << 8))
		     : byte;
	h->type = 0u;
	return h->left == 0u ? DTV_BT_H4_END : DTV_BT_H4_INSIDE;
}

/* A command has the shape of an SCO packet: three bytes of header, the last one its length. */
bool
dtv_bt_follow(struct dtv_bt_h4 *h, uint8_t byte)
{
	bool command = h->type == 0u && h->left == 0u && byte == DTV_BT_H4_COMMAND;

	(void)h4_step(h, command ? (uint8_t)DTV_BT_H4_SCO : byte);
	return h->type == 0u && h->left == 0u;
}

uint32_t
dtv_bt_rest(const struct dtv_bt_h4 *h, const uint8_t *ring, uint32_t size, uint32_t head, uint32_t n)
{
	struct dtv_bt_h4 at = *h;
	bool between = at.type == 0u && at.left == 0u;
	uint32_t rest = 0u;

	while (!between && rest < n) {
		between = dtv_bt_follow(&at, ring[(head + rest) & (size - 1u)]);
		rest++;
	}
	return rest;
}

/* ---- The rings and the FIFOs: under ops->hw_lock ---------------------------------------------- */

static inline uint32_t
rx_count(const struct dtv_bt *b)
{
	return b->rx_tail - b->rx_head;
}

static inline uint32_t
rx_space(const struct dtv_bt *b)
{
	return DTV_BT_RX_RING - rx_count(b);
}

static inline uint32_t
tx_count(const struct dtv_bt *b)
{
	return b->tx_tail - b->tx_head;
}

static void
write_ier(struct dtv_bt *b, uint32_t want)
{
	if (want == b->ier) {
		return;
	}
	b->ier = want;
	wr32(b, b->uart, DTV_BT_UART_IER, want);
}

/* The interrupts the UART should raise for what is left: none while the receive ring is full
 * (flow control holds the chip) or the transmit ring is empty; none at all without the line. */
static void
update_ier(struct dtv_bt *b)
{
	uint32_t want = 0u;

	if (b->interrupts && b->run == DTV_BT_RUNNING) {
		if (rx_space(b) != 0u) {
			want |= DTV_BT_IER_RX | DTV_BT_IER_LINE;
		}
		if (tx_count(b) != 0u) {
			want |= DTV_BT_IER_TX;
		}
	}
	write_ier(b, want);
}

/* The rings and the three followers of the stream, as before a client.  The caller holds the lock. */
static void
rings_clear_locked(struct dtv_bt *b)
{
	b->rx_head = b->rx_tail = 0u;
	b->tx_head = b->tx_tail = 0u;
	b->packet_ready = false;
	b->rx_paused = false;
	b->rx_break = 0u;
	b->tx_stall_us = 0u;
	b->edge = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
	b->wire = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
	/* what the ring held is dropped unparsed: the parser's position follows the stream's */
	b->stream_at = b->rx_given;
	b->h4 = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
	b->event_used = 0u;
	b->sent_header = 0u;
	b->sent_remaining = 0u;
	b->sent_first = 0u;
	b->sent_fresh = false;
	b->sent_opcode = 0u;
	b->open_cancels = 0u;
	b->completion_due = false;
	b->sent_h4 = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
	b->sent_drop = false;
	b->sent_head_used = 0u;
	b->own_used = 0u;
	b->guard_to_announce = 0u;
	/* M/ScoRoute::open: the port starts over; whether a reset drops the route stays learned */
	b->sco_reset_sent = false;
	b->sco_waiting = false;
	b->sco_host_wrote = false;
	b->sco_held_bytes = 0u;
	b->tx_progress_us = now_us(b);
}

/* Whether the thread has something to take: a packet ended, or a long one is well under way. */
static bool
wants_worker(const struct dtv_bt *b)
{
	uint32_t n;

	if (b->run != DTV_BT_RUNNING) {
		return false;
	}
	n = rx_count(b);
	return n != 0u && (b->packet_ready || n >= DTV_BT_LONG_PACKET);
}

/*
 * What the FIFOs allow, moved (M/bt_uart.hpp UartPort::service): the receive FIFO into its ring
 * as long as there is room, then a whole transmit FIFO at a time once the transmitter is empty.
 * An overrun is reported by the line status of the bytes read after it; those that were in the
 * FIFO come before the lost one, so the break of the stream is marked once they are all in the
 * ring (rx_break, a position in the stream): the follower of the interrupt is reset there, and
 * the caller's parser at the same position, in dtv_bt_take_rx.
 */
static bool
pump_locked(struct dtv_bt *b)
{
	bool progress = false, overrun_pending = false, full;

	if (b->run != DTV_BT_RUNNING) {
		return false;
	}
	for (uint32_t pass = 0; pass < 4u; pass++) {
		bool overrun, moved = false;
		uint32_t status = lsr_count(b, &overrun);

		overrun_pending = overrun_pending || overrun;
		for (uint32_t n = 0; n < 2u * DTV_BT_FIFO_MAX && (status & DTV_BT_LSR_DATA) != 0u &&
		    rx_space(b) != 0u;
		    n++) {
			uint8_t byte = (uint8_t)(rd32(b, b->uart, DTV_BT_UART_DR) & 0xffu);

			b->rx[b->rx_tail & (DTV_BT_RX_RING - 1u)] = byte;
			b->rx_tail++;
			b->rx_given++;
			b->stats.rx_bytes++;
			if (h4_step(&b->edge, byte) != DTV_BT_H4_INSIDE) {
				b->packet_ready = true;
			}
			status = lsr_count(b, &overrun);
			overrun_pending = overrun_pending || overrun;
			moved = true;
		}
		if (!moved && (status & DTV_BT_LSR_THRE) != 0u) {
			/* the transmit FIFO is empty: it is filled in one go, up to its depth */
			uint32_t n = 0u;

			while (n < b->fifo && tx_count(b) != 0u) {
				uint8_t byte = b->tx[b->tx_head & (DTV_BT_TX_RING - 1u)];

				wr32(b, b->uart, DTV_BT_UART_DR, byte);
				(void)dtv_bt_follow(&b->wire, byte);
				b->tx_head++;
				b->stats.tx_bytes++;
				n++;
			}
			moved = n != 0u;
			if (moved) {
				b->tx_progress_us = now_us(b);
			}
		}
		if (!moved) {
			break;
		}
		progress = true;
	}
	/* A transmitter that holds bytes while the chip keeps CTS low: counted once per wait, and
	 * dated, for dtv_bt_tx_stalled(). */
	if (tx_count(b) != 0u && (rd32(b, b->uart, DTV_BT_UART_MSR) & DTV_BT_MSR_CTS) == 0u) {
		if (b->tx_stall_us == 0u) {
			b->tx_stall_us = now_us(b);
			b->stats.stalls++;
		}
	} else {
		b->tx_stall_us = 0u;
	}
	if (overrun_pending && b->rx_break == 0u) {
		b->rx_break = b->rx_given;
		b->edge = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
	}
	full = rx_space(b) == 0u;
	if (full && !b->rx_paused) {
		b->stats.rx_paused++;
	}
	b->rx_paused = full;
	return progress;
}

/* ---- The stream to the caller: an event is held whole to be looked at ------------------------- */

enum {
	DTV_BT_SCO_DELIVER = 0, /* the event goes to the caller */
	DTV_BT_SCO_HOLD,	/* the answer to a reset is held until the route's came */
	DTV_BT_SCO_SWALLOW,	/* the route's answer is kept from the caller */
};

/* The caller's stream is between two of its packets, and nothing waits in the ring: the nine
 * bytes of the route command can go first.  The caller holds the lock. */
static bool
sco_inject_locked(struct dtv_bt *b)
{
	static const uint8_t header[4] = {DTV_BT_H4_COMMAND, 0x1cu, 0xfcu, 5u};

	if (tx_count(b) != 0u || b->sent_remaining != 0u || b->sent_header != 0u ||
	    b->sent_h4.type != 0u || b->sent_h4.left != 0u || tx_count(b) + 9u >= DTV_BT_TX_RING) {
		return false;
	}
	for (uint32_t i = 0; i < 4u; i++) {
		b->tx[b->tx_tail & (DTV_BT_TX_RING - 1u)] = header[i];
		b->tx_tail++;
	}
	for (uint32_t i = 0; i < 5u; i++) {
		b->tx[b->tx_tail & (DTV_BT_TX_RING - 1u)] = b->sco_route[i];
		b->tx_tail++;
	}
	return true;
}

/*
 * What becomes of a Command Complete (M/bt_hci.hpp ScoRoute::command_complete).  A reset of
 * macOS's came, the chip forgets the route on a reset, and macOS has not written the route
 * itself: the route command goes out first, the reset's answer is held, and the route's answer,
 * when it comes, is kept from macOS.  A late answer is still kept back, but not once macOS has
 * written the route since (Malum 5fd2dc0): that one may be to its own command.
 */
static int
sco_complete_locked(struct dtv_bt *b)
{
	uint32_t n = 3u + b->event[2];
	uint16_t opcode = le16(b->event + 4);

	if (b->sco_waiting && opcode == DTV_BT_HCI_VSC_WRITE_SCO_ROUTE) {
		b->sco_waiting = false;
		if (b->sco_held_bytes == 0u && b->sco_host_wrote) {
			return DTV_BT_SCO_DELIVER;
		}
		if (b->event[6] != 0u) {
			b->stats.sco_failures++;
		}
		return DTV_BT_SCO_SWALLOW;
	}
	if (opcode != DTV_BT_HCI_RESET || !b->sco_reset_sent) {
		return DTV_BT_SCO_DELIVER;
	}
	b->sco_reset_sent = false;
	if (!b->sco_keep || b->sco_host_wrote || b->event[6] != 0u || n > DTV_BT_PACKET_MAX) {
		return DTV_BT_SCO_DELIVER;
	}
	if (!sco_inject_locked(b)) {
		b->stats.sco_failures++;
		return DTV_BT_SCO_DELIVER;
	}
	for (uint32_t i = 0; i < n; i++) {
		b->sco_held[i] = b->event[i];
	}
	b->sco_held_bytes = n;
	b->sco_deadline_us = now_us(b) + DTV_BT_SCO_HOLD_US;
	b->sco_waiting = true;
	b->stats.sco_rewrites++;
	return DTV_BT_SCO_HOLD;
}

/*
 * The chip's answer to an LE Create Connection Cancel that macOS never sent, and the failed
 * connection after it: kept from macOS.  After Pectin's a1ce291 (MIT).
 *
 * macOS restarts its LE scan while it waits for a paired mouse; if the mouse connects just then,
 * the chip sends that reply, then a connection complete with the status of a cancelled attempt
 * (Core Vol 4 Part E §7.8.13: 0x02), neither asked for.  bluetoothd restarts on the reply, a
 * command it did not send, and with only that kept it took the second for the end of its next
 * attempt, began another while that one ran, and restarted again: a restart can lose the pairing
 * it is saving at the time.
 *
 * So the cancels of macOS's are counted (host_command_locked).  A reply with none open is kept,
 * and marks that the failed connection may follow; that one is kept too, once, and only while
 * no cancel is open: if macOS sent one in between, the event may be its own.  Any other
 * connection complete ends the wait.  Answers whether the event is kept.  The caller holds the
 * lock.
 */
static bool
cancel_answer_locked(struct dtv_bt *b)
{
	uint32_t n = 3u + b->event[2];

	if (b->event[1] == DTV_BT_HCI_EVENT_LE_META) {
		bool kept;

		if (n < 5u || (b->event[3] != DTV_BT_HCI_LE_CONNECTION_COMPLETE &&
			       b->event[3] != DTV_BT_HCI_LE_ENHANCED_CONNECTION_COMPLETE)) {
			return false; /* another LE event, or too short for a status */
		}
		kept = b->completion_due && b->open_cancels == 0u &&
		    b->event[4] == DTV_BT_HCI_STATUS_UNKNOWN_CONNECTION;
		b->completion_due = false; /* not kept: the end of an attempt of macOS's */
		if (kept) {
			b->stats.unasked_answers++;
		}
		return kept;
	}
	if (n < 7u) {
		return false; /* too short for an opcode and a status: nothing to recognise */
	}
	if (b->event[1] == DTV_BT_HCI_EVENT_COMPLETE &&
	    le16(b->event + 4) == DTV_BT_HCI_LE_CREATE_CONNECTION_CANCEL) {
		if (b->open_cancels != 0u) {
			b->open_cancels--;
			b->completion_due = false;
			return false;
		}
		b->stats.unasked_answers++;
		b->completion_due = true; /* the failed connection may follow */
		return true;
	}
	if (b->event[1] == DTV_BT_HCI_EVENT_STATUS && b->event[3] != 0u && b->open_cancels != 0u &&
	    le16(b->event + 5) == DTV_BT_HCI_LE_CREATE_CONNECTION_CANCEL) {
		/* The Core has this command answered by a Command Complete alone, even to refuse
		 * it (Core Vol 4 Part E §7.8.13): a Command Status is not its answer.  A failing
		 * one still says that none will follow (§7.7.15): the cancel is closed as if it
		 * had come, and the event goes on to macOS. */
		b->open_cancels--;
		b->completion_due = false;
	}
	return false;
}

/* The counts of an event whole: what the controller refused and the trouble it reported. */
static void
event_note(struct dtv_bt *b)
{
	uint32_t n = 3u + b->event[2];

	switch (b->event[1]) {
	case DTV_BT_HCI_EVENT_COMPLETE:
		if (n >= 7u && b->event[6] != 0u) {
			b->stats.refused++;
			b->last_status = b->event[6];
		}
		break;
	case DTV_BT_HCI_EVENT_STATUS:
		if (n >= 7u && b->event[3] != 0u) {
			b->stats.refused++;
			b->last_status = b->event[3];
		}
		break;
	case DTV_BT_HCI_EVENT_HARDWARE_ERROR:
		if (n >= 4u) {
			b->stats.hardware_errors++;
			b->stats.last_hardware_error = b->event[3];
		}
		break;
	default:
		break;
	}
}

/* An event whole, to out: looked at, rewritten where macOS needs another answer, possibly held.
 * Answers how many bytes went to out.  The caller holds the lock. */
static uint32_t
event_deliver_locked(struct dtv_bt *b, uint8_t *out, uint32_t cap)
{
	static const uint8_t k_bluetooth_chip[13] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x79u, 0xfcu, 0x00u,
	    0x5cu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
	uint32_t n = 3u + b->event[2];

	b->stats.packets++;
	if (cancel_answer_locked(b)) {
		return 0u; /* kept from macOS: nothing below looks at it */
	}
	/*
	 * BlueTool's probe of the chip (0xfc79, its updateFirmwareInSerialFlash): it ends with
	 * "Firmware update not needed" for the chip number 0x5c and fails with rc=10 for ours.  The
	 * answer is the chip's own, with that number in place of its (M/bt_h4.hpp H4Receive); a
	 * failed or a short one is replaced by the complete answer of that chip, and is not counted
	 * as a refusal: macOS never sees it.
	 */
	if (b->event[1] == DTV_BT_HCI_EVENT_COMPLETE && n >= 7u &&
	    le16(b->event + 4) == DTV_BT_HCI_VSC_READ_CHIP_ID) {
		b->stats.chip_queries++;
		if (b->event[6] != 0u || n < 8u) {
			for (uint32_t i = 0; i < sizeof(k_bluetooth_chip); i++) {
				b->event[i] = k_bluetooth_chip[i];
			}
			n = sizeof(k_bluetooth_chip);
		} else {
			b->event[7] = DTV_BT_CHIP_FOR_BLUETOOL;
		}
	} else {
		event_note(b);
	}
	switch (sco_complete_locked(b)) {
	case DTV_BT_SCO_HOLD:
		return 0u; /* the answer waits for the route's */
	case DTV_BT_SCO_SWALLOW:
		/* the route's answer is kept from macOS: what goes out is the answer held for it */
		n = b->sco_held_bytes;
		b->sco_held_bytes = 0u;
		if (n > cap) {
			n = cap;
		}
		copy(out, b->sco_held, n);
		return n;
	default:
		break;
	}
	if (n > cap) {
		n = cap; /* the caller was told what room to give: this is a caller's fault, not a loss of the stream's framing */
	}
	copy(out, b->event, n);
	return n;
}

/*
 * One byte of the stream from the chip, to the caller: the data packets as they come, each event
 * held whole.  The tracker of the data packets speaks first (M/bt_h4.hpp H4Receive::receive):
 * inside a packet, a byte is payload whatever its value -- 0x04 is an ACL handle's low byte on
 * many a controller -- and only a 0x04 at a boundary starts an event.  Answers how many bytes
 * went to out.  The caller holds the lock.
 */
static uint32_t
recv_byte_locked(struct dtv_bt *b, uint8_t byte, uint8_t *out, uint32_t cap)
{
	uint32_t used = b->event_used;
	int step;

	if (used != 0u) {
		b->event[used++] = byte;
		if (used < 3u || used < 3u + b->event[2]) {
			b->event_used = used;
			return 0u;
		}
		b->event_used = 0u;
		return event_deliver_locked(b, out, cap);
	}
	if (b->h4.type != 0u || b->h4.left != 0u || byte != DTV_BT_H4_EVENT) {
		step = h4_step(&b->h4, byte);
		if (step == DTV_BT_H4_BAD) {
			b->stats.bad_type++; /* cannot start a packet: the stream has lost its framing here */
			return 0u;
		}
		if (step == DTV_BT_H4_END) {
			b->stats.packets++;
		}
		out[0] = byte;
		return 1u;
	}
	b->event[0] = byte;
	b->event_used = 1u;
	return 0u;
}

/* ---- The stream from the caller: its commands followed ----------------------------------------
 * True when this byte completes a command; b->sent_opcode then names it and b->sent_first is its
 * first parameter (M/bt_h4.hpp H4Commands::completes).  The caller holds the lock. */
static bool
sent_consume_locked(struct dtv_bt *b, uint8_t byte)
{
	if (b->sent_remaining != 0u) {
		if (b->sent_fresh) {
			b->sent_first = byte;
		}
		b->sent_fresh = false;
		return --b->sent_remaining == 0u;
	}
	if (b->sent_header == 0u) {
		if (h4_step(&b->sent_h4, byte) == DTV_BT_H4_BAD && byte == DTV_BT_H4_COMMAND) {
			b->sent_header = 3u;
		}
		return false;
	}
	b->sent_header--;
	if (b->sent_header == 2u) {
		b->sent_opcode = byte;
	} else if (b->sent_header == 1u) {
		b->sent_opcode = (uint16_t)(b->sent_opcode | ((uint16_t)byte << 8));
	} else {
		b->sent_remaining = byte;
		b->sent_first = 0u;
		b->sent_fresh = byte != 0u;
		return byte == 0u;
	}
	return false;
}

static void
host_command_locked(struct dtv_bt *b)
{
	if (b->sent_opcode == DTV_BT_HCI_RESET) {
		b->sco_reset_sent = true;
		/* the chip forgets the cancels it was asked: no answer to them is to come */
		b->open_cancels = 0u;
		b->completion_due = false;
	}
	if (b->sent_opcode == DTV_BT_HCI_VSC_WRITE_SCO_ROUTE) {
		b->sco_host_wrote = true;
	}
	if (b->sent_opcode == DTV_BT_HCI_LE_CREATE_CONNECTION_CANCEL) {
		b->open_cancels++;
		b->stats.le_cancels++;
	}
}

/* ---- The guard: what must not reach the chip -------------------------------------------------- */

/* A Command Complete of the driver's own, for the caller to take at a boundary of the stream. */
static void
own_answer_locked(struct dtv_bt *b, const uint8_t *event, uint32_t n)
{
	if (b->own_used + n <= DTV_BT_OWN_RING) {
		copy(b->own + b->own_used, event, n);
		b->own_used += n;
	}
}

/*
 * The head of a command is whole (its opcode in sent_opcode): whether the command goes to the
 * chip.  One that does not is answered here (see dtv_bt_client()).  BlueTool's three answers are
 * those of Project Malum's shim (M/bluetooth_cyw43455.cpp handle_bluetool_tx_locked): a chip 0x5c
 * whose LMP subversion is 0x0086 has nothing to update.
 */
static bool
command_whole_locked(struct dtv_bt *b)
{
	static const uint8_t reset[7] = {0x04u, 0x0eu, 4u, 1u, 0x03u, 0x0cu, 0u};
	static const uint8_t chip[13] = {0x04u, 0x0eu, 10u, 1u, 0x79u, 0xfcu, 0u,
	    DTV_BT_CHIP_FOR_BLUETOOL, 0u, 0u, 0u, 0u, 0u};
	static const uint8_t version[DTV_BT_OWN_ANSWER] = {0x04u, 0x0eu, 12u, 1u, 0x01u, 0x10u, 0u,
	    8u, 0u, 0u, 8u, 0x0fu, 0u, 0x86u, 0u};
	uint8_t refusal[7] = {0x04u, 0x0eu, 4u, 1u, 0u, 0u, DTV_BT_HCI_STATUS_DISALLOWED};

	if (b->updater) {
		b->stats.updater_answers++;
		switch (b->sent_opcode) {
		case DTV_BT_HCI_RESET:
			own_answer_locked(b, reset, sizeof(reset));
			return false;
		case DTV_BT_HCI_VSC_READ_CHIP_ID:
			b->stats.chip_queries++;
			own_answer_locked(b, chip, sizeof(chip));
			return false;
		case DTV_BT_HCI_READ_LOCAL_VERSION:
			own_answer_locked(b, version, sizeof(version));
			return false;
		default:
			break;
		}
	} else if (b->sent_opcode != DTV_BT_HCI_VSC_DOWNLOAD_MINIDRIVER &&
	    b->sent_opcode != DTV_BT_HCI_VSC_WRITE_RAM &&
	    b->sent_opcode != DTV_BT_HCI_VSC_LAUNCH_RAM) {
		return true;
	}
	refusal[4] = (uint8_t)b->sent_opcode;
	refusal[5] = (uint8_t)(b->sent_opcode >> 8);
	own_answer_locked(b, refusal, sizeof(refusal));
	b->stats.guarded++;
	b->stats.last_guarded = b->sent_opcode;
	b->guard_to_announce = b->sent_opcode;
	return false;
}

static void
tx_push_locked(struct dtv_bt *b, uint8_t byte)
{
	b->tx[b->tx_tail & (DTV_BT_TX_RING - 1u)] = byte;
	b->tx_tail++;
}

/*
 * One byte of the caller's stream: the head of a command is held until its opcode is known, all
 * else goes on at once.  A client that is BlueTool sends nothing but commands: any other packet
 * of its, or a stray byte, is dropped.  The caller holds the lock.
 */
static void
sent_byte_locked(struct dtv_bt *b, uint8_t byte)
{
	bool in_head = b->sent_header != 0u, in_parameters = b->sent_remaining != 0u;
	bool whole = sent_consume_locked(b, byte);

	if (in_head || (!in_parameters && b->sent_header != 0u)) {
		b->sent_head[b->sent_head_used++] = byte;
		if (b->sent_header != 0u) {
			return;
		}
		b->sent_drop = !command_whole_locked(b);
		for (uint32_t i = 0; !b->sent_drop && i < b->sent_head_used; i++) {
			tx_push_locked(b, b->sent_head[i]);
		}
		b->sent_head_used = 0u;
	} else if (in_parameters ? !b->sent_drop : !b->updater) {
		tx_push_locked(b, byte);
	}
	if (whole) {
		if (!b->sent_drop) {
			host_command_locked(b);
		}
		b->sent_drop = false;
	}
}

/* How many bytes the caller may give: the ring keeps one free (full and empty are not the same
 * count then), the head that is held will want its place there, and each four bytes may be a command
 * that the driver answers. */
static uint32_t
tx_room_locked(const struct dtv_bt *b)
{
	uint32_t room = DTV_BT_TX_RING - 1u - tx_count(b) - b->sent_head_used;
	uint32_t answers = (DTV_BT_OWN_RING - b->own_used) / DTV_BT_OWN_ANSWER;

	answers = answers == 0u ? 0u : 4u * answers - 3u;
	return room < answers ? room : answers;
}

/* ---- The API ----------------------------------------------------------------------------------
 */

int
dtv_bt_init(struct dtv_bt *b, const struct dtv_bt_ops *ops, void *ctx)
{
	uint32_t revision = 0;
	bool d0 = true; /* the board of the bench is D0: the default when unknown */

	if (b == NULL || ops == NULL || ops->map == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    ops->sleep_us == NULL || ops->now_us == NULL || ops->blob == NULL) {
		return DTV_BT_EINVAL;
	}
	b->ops = ops;
	b->ctx = ctx;
	/* The stepping decides the pin table, as for the Wi-Fi (M/board_info.hpp is_bcm2712_d0): the
	 * firmware's board revision word, its model in bits 11:4 and the PCB revision in 3:0. */
	if (ops->board_revision != NULL && ops->board_revision(ctx, &revision) == 0) {
		switch ((revision >> 4) & 0xffu) {
		case 0x17u:
			d0 = (revision & 15u) != 0u; /* Pi 5 rev 1.1 and later */
			break;
		case 0x18u: /* CM5 */
		case 0x19u: /* Pi 500 / 500+ */
		case 0x1au: /* CM5 Lite */
			d0 = true;
			break;
		default:
			d0 = false;
			break;
		}
	}
	b->stepping_d0 = d0;
	b->fifo = DTV_BT_FIFO_DEFAULT;
	return DTV_BT_OK;
}

int
dtv_bt_start(struct dtv_bt *b)
{
	const uint8_t *hcd = NULL;
	uint32_t size = 0, records = 0;
	int rc;

	if (b->ops == NULL || b->started) {
		return DTV_BT_EINVAL;
	}
	/* The firmware first: an image without it leaves the pins, the UART and bluetoothd's view
	 * alone (M/register_bluetooth). */
	rc = b->ops->blob(b->ctx, DTV_BT_BLOB_NAME, &hcd, &size);
	if (rc != 0) {
		logv(b, "no firmware in the payload (dtv_platform_blob: %d): the driver stops here", rc);
		return DTV_BT_ENODATA;
	}
	rc = hcd_check(hcd, size, &records);
	if (rc != DTV_BT_OK) {
		logv(b, "the firmware blob is not a .hcd (%u bytes): the driver stops here", size);
		return rc;
	}

	b->uart = b->ops->map(b->ctx, DTV_BT_UART_PA, DTV_BT_UART_SIZE);
	b->pinctrl = b->ops->map(b->ctx, DTV_BT_PINCTRL_PA, DTV_BT_PINCTRL_SIZE);
	b->gpio = b->ops->map(b->ctx, DTV_BT_GPIO_PA, DTV_BT_GPIO_SIZE);
	if (b->uart == NULL || b->pinctrl == NULL || b->gpio == NULL) {
		logv(b, "the UART, the pin controller or the GPIO controller would not map: off");
		return DTV_BT_ENODEV;
	}
	address_of_board(b);
	pins_configure(b);
	logv(b, "gpio24..27 muxed to uart0 (RTS and TXD with no bias, CTS and RXD pulled up), gpio29 left to BT_ON, %s pin table",
	    b->stepping_d0 ? "D0" : "C0");

	for (uint32_t attempt = 1; attempt <= DTV_BT_START_TRIES; attempt++) {
		bool in_download = false;

		rc = bring_up(b, hcd, size, records, &in_download);
		if (rc == DTV_BT_OK || rc == DTV_BT_EINTR || in_download) {
			break;
		}
		/* A second try covers a chip that missed the first reset (M/start_chip); once the
		 * chip took its minidriver, the same firmware would come to the same end. */
		if (attempt + 1u <= DTV_BT_START_TRIES) {
			logv(b, "start failed (attempt %u of %u): %d, trying again", attempt,
			    DTV_BT_START_TRIES, rc);
		}
	}
	if (rc != DTV_BT_OK) {
		/* one line, and the desktop goes on without a port */
		logv(b, "the chip does not answer: the port is not published, the pins are as they were");
		(void)dtv_bt_stop(b);
		return rc;
	}

	b->fifo = probe_fifo(b);
	uart_set_baud(b, DTV_BT_BAUD_HIGH);
	logv(b, "UARTA at %llx, FIFO %u bytes", (uint64_t)DTV_BT_UART_PA, b->fifo);
	if (b->ops->irq_arm != NULL && b->ops->irq_arm(b->ctx) == 0) {
		b->interrupts = true;
	} else {
		b->interrupts = false;
	}

	hw_lock(b);
	b->aborted = 0u;
	rings_clear_locked(b);
	b->run = DTV_BT_RUNNING;
	update_ier(b);
	b->last_io_us = now_us(b);
	hw_unlock(b);
	b->loaded = true;
	b->started = true;
	return DTV_BT_OK;
}

int
dtv_bt_open(struct dtv_bt *b)
{
	int rc;

	if (!b->started) {
		return DTV_BT_ENODEV;
	}
	hw_lock(b);
	b->aborted = 0u;
	b->run = DTV_BT_PREPARING;
	write_ier(b, 0u);
	rings_clear_locked(b);
	hw_unlock(b);

	rc = DTV_BT_OK;
	if (b->loaded) {
		drain_rx(b);
		rc = hci_reset_retry(b, 2u);
	}
	if (!b->loaded || (rc != DTV_BT_OK && rc != DTV_BT_EINTR)) {
		/* The chip is not in the state the link assumes: it does not answer, or a load of the
		 * firmware was cut (a client gone while it opened).  It is powered and loaded again;
		 * the next open tries again when that fails (M/resync_chip). */
		uint32_t size = 0, records = 0;
		const uint8_t *hcd = NULL;
		bool in_download = false;

		if (b->loaded) {
			logv(b, "no answer to HCI_Reset: the firmware is loaded again");
		} else {
			logv(b, "the firmware was not loaded whole: it is loaded again");
		}
		b->loaded = false;
		if (b->ops->blob(b->ctx, DTV_BT_BLOB_NAME, &hcd, &size) == 0 &&
		    hcd_check(hcd, size, &records) == DTV_BT_OK) {
			rc = bring_up(b, hcd, size, records, &in_download);
			uart_set_baud(b, DTV_BT_BAUD_HIGH);
			b->loaded = rc == DTV_BT_OK;
		} else {
			rc = DTV_BT_ENODATA;
		}
	}

	hw_lock(b);
	if (rc == DTV_BT_OK) {
		b->run = DTV_BT_RUNNING;
	} else {
		/* the UART is off until an open succeeds */
		b->run = DTV_BT_IDLE;
		write_ier(b, 0u);
	}
	rings_clear_locked(b);
	update_ier(b);
	if (b->line_masked) {
		b->line_masked = false;
		if (b->ops->irq_unmask != NULL) {
			b->ops->irq_unmask(b->ctx);
		}
	}
	hw_unlock(b);
	return rc;
}

void
dtv_bt_client(struct dtv_bt *b, bool updater)
{
	hw_lock(b);
	b->updater = updater;
	hw_unlock(b);
}

void
dtv_bt_abort(struct dtv_bt *b)
{
	b->aborted = 1u;
}

/*
 * The packet the chip has seen the start of, finished; those behind it dropped.  Cut there, the
 * chip takes the next HCI_Reset for the bytes it still waits for, and past eight of them the two
 * tries of dtv_bt_open() are lost and the firmware is loaded again (P/9339450).  A chip that
 * keeps CTS low, or a packet whose end the client never gave, still goes that way.
 */
static void
finish_packet(struct dtv_bt *b)
{
	uint32_t polls = DTV_BT_FINISH_US / DTV_BT_STEP_US + 1u, rest, left;
	uint64_t start = now_us(b);

	hw_lock(b);
	rest = left = dtv_bt_rest(&b->wire, b->tx, DTV_BT_TX_RING, b->tx_head, tx_count(b));
	b->tx_tail = b->tx_head + rest;
	hw_unlock(b);
	for (uint32_t i = 0; left != 0u && i < polls && now_us(b) - start < DTV_BT_FINISH_US; i++) {
		hw_lock(b);
		(void)pump_locked(b);
		left = tx_count(b);
		hw_unlock(b);
		if (left != 0u) {
			delay_us(b, DTV_BT_STEP_US);
		}
	}
	b->stats.tx_finished += rest - left;
	if (rest != 0u) {
		logv(b, "the port closed inside a packet: %u of the %u bytes left of it sent",
		    rest - left, rest);
	}
}

void
dtv_bt_close(struct dtv_bt *b)
{
	if (b->run == DTV_BT_RUNNING) {
		finish_packet(b);
	}
	hw_lock(b);
	b->run = DTV_BT_IDLE;
	write_ier(b, 0u);
	rings_clear_locked(b);
	hw_unlock(b);
}

bool
dtv_bt_interrupt_locked(struct dtv_bt *b)
{
	bool moved, wake;

	/* the caller holds ops->hw_lock */
	/* IIR: reading it acknowledges the transmit-empty interrupt */
	(void)rd32(b, b->uart, DTV_BT_UART_FCR);
	b->stats.interrupts++;
	moved = pump_locked(b);
	if (moved) {
		/* An interrupt that moves nothing, time after time, is a line that carries no work:
		 * the thread polls from then on.  Bytes that are only payload are work: a long packet
		 * fills the FIFO many times before it ends. */
		b->idle_interrupts = 0u;
	} else if (++b->idle_interrupts >= DTV_BT_IDLE_INTERRUPTS) {
		b->interrupts = false;
		b->poll_to_announce = true;
	}
	update_ier(b);
	/* The kernel masked the line before this ran. */
	b->line_masked = true;
	/*
	 * Quiet again?  The line is given back at once, from here (DtvPlatform.h: irq_unmask may be
	 * called from a hard interrupt): the next load of the FIFO must not wait for this thread's
	 * scheduling, as 64 bytes fill it in 213 us at 3 Mbaud.  When something still waits -- the
	 * receive ring full, bytes to send and the FIFO not empty -- the thread unmasks the line
	 * once it has looked (dtv_bt_service).
	 */
	wake = true; /* the thread has to come and unmask the line */
	if ((rd32(b, b->uart, DTV_BT_UART_FCR) & DTV_BT_IIR_PENDING) != 0u &&
	    b->ops->irq_unmask != NULL) {
		b->line_masked = false;
		b->ops->irq_unmask(b->ctx);
		/* With the line given back, the thread is woken for what it has to take: a packet
		 * that ended, a long one under way, a ring that is full -- or once, to be told that
		 * it polls from now on (M/8525462: a wake a packet, not a FIFO load). */
		wake = wants_worker(b) || b->poll_to_announce;
	}
	return wake;
}

bool
dtv_bt_service(struct dtv_bt *b, bool timed_out)
{
	bool found, announce;

	if (b->run != DTV_BT_RUNNING) {
		return false;
	}
	hw_lock(b);
	found = pump_locked(b);
	if (found || rx_count(b) != 0u) {
		/* The link is busy if a byte moved, whoever moved it: in a sustained transfer it is the
		 * interrupt that fills the ring, and the thread's pump that finds nothing.  The clock of
		 * the waits follows that, or a second of it would read as a second of silence, the wait
		 * would grow to 250 ms, and the ring would fill behind it. */
		b->last_io_us = now_us(b);
		b->stats.passes++;
	}
	if (found && timed_out && b->interrupts) {
		/* M/bt_io_worker: work that a wake should have brought, found by the thread's own pump
		 * at its clock: if that goes on, interrupts have stopped and the thread polls. */
		b->stats.late++;
		if (b->stats.late >= DTV_BT_LATE_MAX && b->stats.late > b->stats.interrupts) {
			b->interrupts = false;
			b->poll_to_announce = true;
		}
	}
	update_ier(b);
	if (b->line_masked) {
		b->line_masked = false;
		if (b->ops->irq_unmask != NULL) {
			b->ops->irq_unmask(b->ctx);
		}
	}
	announce = b->poll_to_announce;
	b->poll_to_announce = false;
	hw_unlock(b);
	if (announce) {
		logv(b, "no interrupt comes from the UART (late %u, taken %u): the thread polls",
		    b->stats.late, b->stats.interrupts);
	}
	return found;
}

uint32_t
dtv_bt_wait_us(const struct dtv_bt *b)
{
	uint64_t idle;

	if (b->run != DTV_BT_RUNNING) {
		return DTV_BT_WAIT_SLEEP_US;
	}
	if (b->own_used != 0u) {
		return DTV_BT_WAIT_POLL_US; /* an answer of the driver's own is to be taken */
	}
	idle = now_us(b) - b->last_io_us;
	if (b->interrupts) {
		return idle < 1000000u ? DTV_BT_WAIT_ACTIVE_US : DTV_BT_WAIT_QUIET_US;
	}
	return idle < 50000u ? DTV_BT_WAIT_POLL_US : DTV_BT_WAIT_POLL_SLOW_US;
}

uint32_t
dtv_bt_tx_room(struct dtv_bt *b)
{
	uint32_t room;

	hw_lock(b);
	room = tx_room_locked(b);
	hw_unlock(b);
	return room;
}

uint32_t
dtv_bt_put_tx(struct dtv_bt *b, const uint8_t *bytes, uint32_t n)
{
	uint32_t taken;
	uint16_t refused;

	if (b->run != DTV_BT_RUNNING || bytes == NULL) {
		return 0u;
	}
	hw_lock(b);
	taken = tx_room_locked(b);
	if (taken > n) {
		taken = n;
	}
	for (uint32_t i = 0; i < taken; i++) {
		sent_byte_locked(b, bytes[i]);
	}
	/* At once into the FIFO, while the lock is held: a write must not wait for the thread's
	 * next pass to reach the chip. */
	(void)pump_locked(b);
	update_ier(b);
	refused = b->guard_to_announce;
	b->guard_to_announce = 0u;
	hw_unlock(b);
	if (refused != 0u && b->stats.guarded <= DTV_BT_GUARD_LINES) {
		logv(b, "%s command %04x refused: it did not reach the chip",
		    b->updater ? "BlueTool's" : "a client's", refused);
	}
	return taken;
}

uint32_t
dtv_bt_take_rx(struct dtv_bt *b, uint8_t *out, uint32_t max)
{
	uint32_t total = 0;

	if (b->run != DTV_BT_RUNNING || out == NULL || max < 2u * DTV_BT_PACKET_MAX + 1u) {
		return 0u;
	}
	hw_lock(b);
	/* a held answer whose route never came: macOS must still see its reset complete */
	if (b->sco_held_bytes != 0u && now_us(b) >= b->sco_deadline_us) {
		b->stats.sco_failures++;
		copy(out, b->sco_held, b->sco_held_bytes);
		total = b->sco_held_bytes;
		b->sco_held_bytes = 0u;
	}
	/* room is left for an event that completes with the last byte taken and for a held one */
	while (total + 2u * DTV_BT_PACKET_MAX < max && rx_count(b) != 0u) {
		uint8_t byte = b->rx[b->rx_head & (DTV_BT_RX_RING - 1u)];

		if (b->rx_break != 0u && b->rx_break == b->stream_at) {
			/* the stream broke here: the parser starts over at what may be the middle of a packet */
			b->rx_break = 0u;
			b->h4 = (struct dtv_bt_h4){0u, 0u, 0u, 0u};
			b->event_used = 0u;
		}
		b->rx_head++;
		b->stream_at++;
		total += recv_byte_locked(b, byte, out + total, max - total);
	}
	if (rx_count(b) == 0u) {
		b->packet_ready = false;
	}
	/* the driver's own answers, between two packets of the chip's */
	if (b->own_used != 0u && b->event_used == 0u && b->h4.type == 0u && b->h4.left == 0u) {
		uint32_t n = 0u;

		while (n + 3u <= b->own_used && total + 3u + b->own[n + 2u] <= max) {
			uint32_t size = 3u + b->own[n + 2u];

			copy(out + total, b->own + n, size);
			total += size;
			n += size;
		}
		for (uint32_t i = n; i < b->own_used; i++) {
			b->own[i - n] = b->own[i];
		}
		b->own_used -= n;
	}
	/* A command the look at an event put in the transmit ring (the voice route) leaves at once;
	 * what the FIFO still holds goes on to the ring. */
	(void)pump_locked(b);
	update_ier(b);
	hw_unlock(b);
	return total;
}

bool
dtv_bt_tx_stalled(struct dtv_bt *b)
{
	bool stalled;

	hw_lock(b);
	stalled = b->tx_stall_us != 0u && now_us(b) - b->tx_stall_us >= DTV_BT_SCO_HOLD_US;
	hw_unlock(b);
	return stalled;
}

int
dtv_bt_stop(struct dtv_bt *b)
{
	int rc = DTV_BT_OK;

	if (b->ops == NULL) {
		return DTV_BT_EINVAL;
	}
	b->aborted = 1u; /* ends a wait of the bring-up or of an open */
	hw_lock(b);
	b->run = DTV_BT_IDLE;
	if (b->uart != NULL) {
		write_ier(b, 0u);
	}
	rings_clear_locked(b);
	hw_unlock(b);
	b->started = false;
	b->loaded = false;
	if (b->gpio != NULL && b->bt_on_saved) {
		/* BT_ON low holds the half in reset; then its direction and its open-drain bit are
		 * put back, so the pin is as it was found, with its data register low. */
		(void)pins_update(b, b->gpio, DTV_BT_GPIO_DATA, BT_ON_BIT, 0u);
		(void)pins_update(b, b->gpio, DTV_BT_GPIO_DIR, BT_ON_BIT, b->saved_gpio_dir);
		(void)pins_update(b, b->gpio, DTV_BT_GPIO_ODEN, BT_ON_BIT, b->saved_gpio_oden);
		b->bt_on = false;
	}
	if (b->pinctrl != NULL) {
		pins_restore(b);
	}
	return rc;
}
