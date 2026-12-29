/*
 * The CYW43455 Wi-Fi chip of the Raspberry Pi 5, on BCM2712's SDIO2 host: the core.
 *
 * See dtv_cyw43455.h for the contract, the sources and the register facts.  This file holds
 * the device logic and nothing else: the host is reached through the ops, and every wait is
 * bounded by the clock and by a count of polls.
 *
 * Taken from Project Malum, commit 95b707d (malum-kext/, MIT), and through it from Pectin
 * (github.com/Cosmo/pectin, 60541f9, "ported with permission", MIT), whose port the device
 * logic follows: wifi_sdio_bcm2712.cpp (the host), wifi_sdio_protocol.hpp (the commands and
 * the CIS), cyw43455_backplane.hpp (the enumeration), cyw43455_firmware.cpp (the download),
 * cyw43455_control.hpp, cyw43455_link.cpp (the link), cyw43455_scan.hpp (the scan) and
 * cyw43455_nvram.hpp (the NVRAM).  The plain driver's wifi_bcm43455.cpp gave the F2 watermark
 * and MESBUSYCTRL values the board needs (CY_43455_*, as Linux's brcmfmac names them) and
 * sdio_bcm2712.cpp the SDHCI offsets.  What was changed: C11 over a struct of ops instead of
 * C++ classes over MmioRegion and the KPI; the waits bounded twice; one thread and a poll
 * safety net around the DAT1 interrupt instead of Malum's probe-time IRQ object; the scan
 * table of ours, which logs an OUI's three bytes and the length of a name, never its text.
 *
 * What macOS asks of the station when it drives it (P/ below) follows Pectin, commit 8faf196
 * (drivers/wifi/, MIT): cyw43455_scan.hpp (a scan of chosen channels, the whole record),
 * cyw43455_link.cpp (the radio, the country, the address, the level and the rate) and
 * wifi_native_boot.cpp (when each is done).  From its commit 76cb1c7 come, each cited at its
 * place: a frame to send padded to blocks, a rest only when no frame moves, the level read less
 * often, a halt remembered and the card started again, a network that hides its name found by its
 * address and asked for by its name.
 *
 * Linux (GPL-2.0) was read for how the hardware behaves and never copied.
 */

#include "dtv_cyw43455.h"

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "dtv_cyw43455: the protocol structures are little-endian, and this core writes them as such"
#endif

/* clang-format off */
/* ---- Bounds, in polls ------------------------------------------------------------------------ */
/* A wait is bounded twice: by the clock, and by the polls that DTV_CYW_STEP_US fit in the bound. */

/* ---- The pin controller (M/wifi_sdio_bcm2712.cpp kMux, kPull; DTS bcm2712-ds.dtsi) -----------
 * gpio30..35 take the sd2 function: the clock with no pull, the command and the four data
 * lines pulled up (sdio2_30_pins).  The two steppings of BCM2712 differ: the D0 pin controller
 * has fewer registers, and its fields sit elsewhere (M/board_info.hpp, kMux[is_d0]).  Each
 * line is: {the word, the mask, the value}. */
#define PIN_MUX_COUNT 2u
#define PIN_PULL_COUNT 2u
/* clang-format on */

struct pin_bits {
	uint32_t word;
	uint32_t mask;
	uint32_t value;
};

static const struct pin_bits k_mux_d0[PIN_MUX_COUNT] = {
    {0x08u, 0xff0f0000u, 0x11000000u},
    {0x0cu, 0x0000ffffu, 0x00001111u},
};
static const struct pin_bits k_mux_c0[PIN_MUX_COUNT] = {
    {0x0cu, 0xff0f0000u, 0x44000000u},
    {0x10u, 0x0000ffffu, 0x00003434u},
};
/* D0 has one pull word for the six lines; C0 has two.  A mask of 0 means "none". */
static const struct pin_bits k_pull_d0[PIN_PULL_COUNT] = {
    {0x14u, 0x3f000000u, 0x28000000u},
    {0x18u, 0x0000003fu, 0x0000002au},
};
static const struct pin_bits k_pull_c0[PIN_PULL_COUNT] = {
    {0x24u, 0x03ffc000u, 0x02aa0000u},
    {0x00u, 0x00000000u, 0x00000000u},
};

/* The GPIO controller of BCM2712 (M/sdio_bcm2712.cpp kGio*, from Linux gpio-brcmstb.c): bank
 * 0, 32 pins, three registers.  WL_REG_ON is pin 28, driven high after the pins are muxed
 * and held 150 ms (DTS wl-on-reg). */
#define GPIO_ODEN 0x00u /* open drain enable */
#define GPIO_DATA 0x04u
#define GPIO_DIR 0x08u /* 1 = input */

#define WL_ON_BIT (1u << DTV_CYW_WL_REG_ON)

/* ---- Small helpers ------------------------------------------------------------------------- */

static inline uint32_t rd32(const struct dtv_cyw43455 *w, volatile void *win, uint32_t off)
{
	return w->ops->rd32(w->ctx, win, off);
}

static inline void wr32(const struct dtv_cyw43455 *w, volatile void *win, uint32_t off,
			uint32_t val)
{
	w->ops->wr32(w->ctx, win, off, val);
}

static inline void wr16(const struct dtv_cyw43455 *w, volatile void *win, uint32_t off,
			uint16_t val)
{
	w->ops->wr16(w->ctx, win, off, val);
}

static inline uint16_t rd16(const struct dtv_cyw43455 *w, volatile void *win, uint32_t off)
{
	return w->ops->rd16(w->ctx, win, off);
}

/* The ops of the buffer data port, when the caller has them; else a word at a time. */
static inline void rd_fifo(const struct dtv_cyw43455 *w, uint32_t *words, uint32_t count)
{
	if (w->ops->rd_fifo != NULL) {
		w->ops->rd_fifo(w->ctx, w->host, DTV_CYW_SDHCI_DATA, words, count);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		words[i] = rd32(w, w->host, DTV_CYW_SDHCI_DATA);
	}
}

static inline void wr_fifo(const struct dtv_cyw43455 *w, const uint32_t *words, uint32_t count)
{
	if (w->ops->wr_fifo != NULL) {
		w->ops->wr_fifo(w->ctx, w->host, DTV_CYW_SDHCI_DATA, words, count);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		wr32(w, w->host, DTV_CYW_SDHCI_DATA, words[i]);
	}
}

static inline uint64_t now_us(const struct dtv_cyw43455 *w)
{
	return w->ops->now_us(w->ctx);
}

static inline void delay_us(const struct dtv_cyw43455 *w, uint32_t us)
{
	w->ops->sleep_us(w->ctx, us);
}

/*
 * One line to the caller's log, with the prefix of the core.  The format is one of the core's
 * own literals: it is copied behind the prefix, bounded, and handed to the op with the list,
 * so that the caller formats one line in one call (no line of another thread slips in between).
 */
#define LOG_PREFIX "dtv cyw43455: "
#define LOG_FORMAT_MAX 192u

static void logv(const struct dtv_cyw43455 *w, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void logv(const struct dtv_cyw43455 *w, const char *fmt, ...)
{
	char line[LOG_FORMAT_MAX];
	uint32_t n = 0;
	va_list ap;

	if (w->ops->log == NULL) {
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
	w->ops->log(w->ctx, line, ap);
	va_end(ap);
}

static inline uint32_t load_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static inline uint16_t load_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint16_t net_u16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t net_u32(const uint8_t *p)
{
	return ((uint32_t)net_u16(p) << 16) | (uint32_t)net_u16(p + 2);
}

static inline void store_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static inline void store_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static bool same_bytes(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static void zero(uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		p[i] = 0;
	}
}

static void copy(uint8_t *to, const uint8_t *from, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		to[i] = from[i];
	}
}

/*
 * Whether the n-th occurrence of an event deserves a line: the first, then one per decade
 * (10, 100, 1000, ...).  The counter is incremented before the call.
 */
static bool log_nth(uint32_t n)
{
	if (n == 1u) {
		return true;
	}
	while (n >= 10u) {
		if (n % 10u != 0u) {
			return false;
		}
		n /= 10u;
	}
	return n == 1u;
}

/* Round up to a multiple of the F2 block: a frame goes out as whole blocks (M/, L/). */
static uint32_t round_block(uint32_t bytes)
{
	return (bytes + DTV_CYW_F2_BLOCK - 1u) & ~(DTV_CYW_F2_BLOCK - 1u);
}

/*
 * What a frame of ours takes on F2: whole blocks when it is longer than one, so that a single
 * transfer carries it, else words.  A data frame rounded to words went in two, its blocks and then
 * its tail in byte mode, each with its command and its wait (P/cyw43455_link.cpp send_data, commit
 * e46f20b).
 */
static uint32_t frame_padded(uint32_t bytes)
{
	return bytes > DTV_CYW_F2_BLOCK ? round_block(bytes) : (bytes + 3u) & ~3u;
}

/* ---- The SDIO host -------------------------------------------------------------------------- */

/*
 * Writes the bits of mask with value, keeping the others; answers what the mask held before.
 * In the GPIO controller and the pin controller, whose words the Bluetooth driver changes too
 * (BT_ON against WL_ON, gpio24..27 against gpio30..35), the read and the write are one under
 * ops->shared_lock: without it a Wi-Fi restarted while Bluetooth is brought up could put back
 * a word read before the other's change, and switch its half of the chip off (Project Malum,
 * commit 08416d8, MIT: one lock for the shared GPIO registers).
 */
static uint32_t replace_bits(const struct dtv_cyw43455 *w, volatile void *win, uint32_t off,
			     uint32_t mask, uint32_t value)
{
	bool shared = w->ops->shared_lock != NULL && (win == w->gpio || win == w->pinctrl);
	uint32_t original;

	if (shared) {
		w->ops->shared_lock(w->ctx);
	}
	original = rd32(w, win, off);
	wr32(w, win, off, (original & ~mask) | (value & mask));
	if (shared) {
		w->ops->shared_unlock(w->ctx);
	}
	return original & mask;
}

static int host_reset(const struct dtv_cyw43455 *w, uint32_t mask)
{
	uint32_t bits =
	    mask << 24; /* the reset bits are the high byte of the 32-bit clock register */
	uint64_t start;
	uint32_t polls = DTV_CYW_RESET_US / DTV_CYW_STEP_US + 1u;

	wr32(w, w->host, DTV_CYW_SDHCI_CLOCK,
	     (rd32(w, w->host, DTV_CYW_SDHCI_CLOCK) & 0x00ffffffu) | bits);
	start = now_us(w);
	for (uint32_t i = 0;; i++) {
		if ((rd32(w, w->host, DTV_CYW_SDHCI_CLOCK) & bits) == 0u) {
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_RESET_US) {
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, DTV_CYW_STEP_US);
	}
}

/*
 * The lines after a command or a transfer that failed (M/wifi_sdio_bcm2712.cpp reset_lines): the
 * error bits go, then the command and the data circuits are reset, so that the next command does
 * not find them inhibited -- after a CRC error they stay busy until they are.  The reset has the
 * bound of host_reset; one that does not end is said and changes nothing else: the command fails
 * as it would have, and what is done of it above is the same.
 *
 * Not during the enumeration (host_init): there a failure ends the start -- an absent card's
 * CMD5 above all -- and a start begins with a reset of the whole host.  Nor after an R5 that
 * refuses a command: the card answered, and the lines are clean.
 */
static void host_lines_reset(struct dtv_cyw43455 *w)
{
	if (!w->enumerated) {
		return;
	}
	if (w->firmware_up && w->bus_mode == DTV_CYW_MODE_DDR50) {
		w->ddr50_lost = true; /* what failed was at the faster speed: dtv_cyw43455_restart() */
	}
	wr32(w, w->host, DTV_CYW_SDHCI_INTSTAT, DTV_CYW_SDHCI_INT_ERRORS);
	if (host_reset(w, DTV_CYW_SDHCI_RESET_CMD | DTV_CYW_SDHCI_RESET_DAT) != DTV_CYW43455_OK &&
	    log_nth(++w->resets_stuck)) {
		logv(w, "SDIO2: the reset of the command and data lines did not end");
	}
}

/*
 * The card clock (M/wifi_sdio_bcm2712.cpp clock): the divisor is base / (2 * hz), the
 * internal clock is started, and the stable bit turns the card clock on.  The 16-bit clock
 * register: 0 = enable, 1 = stable, 2 = card clock on, 8..15 = the divisor's low 8 bits, and
 * its bits 8..9 at 6..7 (SD/§2.2.2).
 */
static int host_clock(const struct dtv_cyw43455 *w, uint32_t hz)
{
	uint32_t divisor;
	uint32_t settings;
	uint64_t start;
	uint32_t polls;

	wr32(w, w->host, DTV_CYW_SDHCI_CLOCK, 0);
	divisor = w->base_clock_hz <= hz ? 0u : (w->base_clock_hz + 2u * hz - 1u) / (2u * hz);
	if (divisor > 1023u) {
		return DTV_CYW43455_EINVAL;
	}
	settings = (14u << 16) | ((divisor & 0xffu) << 8) | ((divisor & 0x300u) >> 2) | 1u;
	wr32(w, w->host, DTV_CYW_SDHCI_CLOCK, settings);
	start = now_us(w);
	polls = DTV_CYW_CMD_US / DTV_CYW_STEP_US + 1u;
	for (uint32_t i = 0;; i++) {
		if (rd32(w, w->host, DTV_CYW_SDHCI_CLOCK) & 2u) {
			wr32(w, w->host, DTV_CYW_SDHCI_CLOCK, settings | 4u);
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_CMD_US) {
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, DTV_CYW_STEP_US);
	}
}

/* Waits for a status bit, refusing any error bit; the bit is acknowledged when it comes. */
static int host_wait_irq(const struct dtv_cyw43455 *w, uint32_t completion, uint32_t timeout_us)
{
	uint64_t start = now_us(w);
	uint32_t polls = timeout_us / DTV_CYW_STEP_US + 1u;

	for (uint32_t i = 0;; i++) {
		uint32_t status = rd32(w, w->host, DTV_CYW_SDHCI_INTSTAT);

		if ((status & DTV_CYW_SDHCI_INT_ERRORS) != 0u) {
			wr32(w, w->host, DTV_CYW_SDHCI_INTSTAT, status & DTV_CYW_SDHCI_INT_ERRORS);
			return DTV_CYW43455_EIO;
		}
		if ((status & completion) != 0u) {
			wr32(w, w->host, DTV_CYW_SDHCI_INTSTAT, completion);
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= timeout_us) {
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, DTV_CYW_STEP_US);
	}
}

/*
 * One SDIO command (M/wifi_sdio_bcm2712.cpp command): the inhibit bits of the present state
 * must clear, the status bits are acknowledged, then the argument and the command go out and
 * the Command Complete bit ends it.  CMD7's busy end waits for Transfer Complete as well.  A
 * CMD52 or CMD53 whose R5 carries an error bit is refused: the card did not take it.
 */
static int host_command(struct dtv_cyw43455 *w, unsigned index, uint32_t argument, unsigned flags,
			uint32_t *response, uint16_t transfer_flags)
{
	uint32_t inhibit =
	    (flags == DTV_CYW_XFER_R48_BUSY || (flags & DTV_CYW_XFER_DATA_PRESENT) != 0u) ? 3u : 1u;
	uint64_t start;
	uint32_t polls;

	start = now_us(w);
	polls = DTV_CYW_CMD_US / DTV_CYW_STEP_US + 1u;
	for (uint32_t i = 0;; i++) {
		if ((rd32(w, w->host, DTV_CYW_SDHCI_PSTATE) & inhibit) == 0u) {
			break;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_CMD_US) {
			logv(w, "CMD%u inhibited (PSTATE=%08x)", index,
			     rd32(w, w->host, DTV_CYW_SDHCI_PSTATE));
			host_lines_reset(w); /* they stayed busy: only their reset frees them */
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, DTV_CYW_STEP_US);
	}
	wr32(w, w->host, DTV_CYW_SDHCI_INTSTAT,
	     DTV_CYW_SDHCI_INT_ERRORS | DTV_CYW_SDHCI_INT_CMD_DONE |
		 DTV_CYW_SDHCI_INT_TRANSFER_DONE | DTV_CYW_SDHCI_INT_BUF_READ_READY |
		 DTV_CYW_SDHCI_INT_BUF_WRITE_READY);
	wr32(w, w->host, DTV_CYW_SDHCI_ARGUMENT, argument);
	wr32(w, w->host, DTV_CYW_SDHCI_XFER,
	     ((uint32_t)index << 24) | (flags << 16) | transfer_flags);
	if (host_wait_irq(w, DTV_CYW_SDHCI_INT_CMD_DONE, DTV_CYW_CMD_US) != DTV_CYW43455_OK ||
	    (flags == DTV_CYW_XFER_R48_BUSY && host_wait_irq(w, DTV_CYW_SDHCI_INT_TRANSFER_DONE,
							     DTV_CYW_CMD_US) != DTV_CYW43455_OK)) {
		logv(w, "CMD%u failed (ARG=%08x INT=%08x)", index, argument,
		     rd32(w, w->host, DTV_CYW_SDHCI_INTSTAT));
		host_lines_reset(w);
		return DTV_CYW43455_EIO;
	}
	*response = flags != 0u ? rd32(w, w->host, DTV_CYW_SDHCI_RESP0) : 0u;
	if ((index == 52u || index == 53u) && (*response & DTV_CYW_R5_ERRORS) != 0u) {
		logv(w, "CMD%u rejected (ARG=%08x R5=%08x)", index, argument, *response);
		return DTV_CYW43455_EIO;
	}
	return DTV_CYW43455_OK;
}

/* The argument of CMD52 (SD/: R/W, function, raw, address, data). */
static bool cmd52_arg(bool write, unsigned function, uint32_t address, uint8_t value, uint32_t *out)
{
	if (function > 7u || address > 0x1ffffu) {
		return false;
	}
	*out = (write ? DTV_CYW_CMD52_ARG_WRITE : 0u) | ((uint32_t)function << 28) |
	       (address << 9) | (write ? (uint32_t)value : 0u);
	return true;
}

/* The argument of CMD53 (SD/: R/W, function, block mode, increment, address, count). */
static bool cmd53_arg(bool write, unsigned function, uint32_t address, bool increment, bool blocks,
		      unsigned count, unsigned block_size, uint32_t *out)
{
	uint32_t bytes;

	if (function > 7u || address > 0x1ffffu || count == 0u || count > 512u ||
	    (blocks && (count == 512u || block_size == 0u || block_size > 2048u))) {
		return false;
	}
	bytes = blocks ? count * block_size : count;
	if (increment && bytes - 1u > 0x1ffffu - address) {
		return false;
	}
	*out = (write ? DTV_CYW_CMD53_ARG_WRITE : 0u) | ((uint32_t)function << 28) |
	       (blocks ? DTV_CYW_CMD53_ARG_BLOCK_MODE : 0u) |
	       (increment ? DTV_CYW_CMD53_ARG_INCREMENT : 0u) | (address << 9) | (count & 0x1ffu);
	return true;
}

static int sdio_read8(struct dtv_cyw43455 *w, unsigned function, uint32_t address, uint8_t *value)
{
	uint32_t arg, r5;

	if (!cmd52_arg(false, function, address, 0u, &arg) ||
	    host_command(w, 52u, arg, DTV_CYW_XFER_R48, &r5, 0u) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	*value = (uint8_t)r5;
	return DTV_CYW43455_OK;
}

static int sdio_write8(struct dtv_cyw43455 *w, unsigned function, uint32_t address, uint8_t value)
{
	uint32_t arg, r5;

	if (!cmd52_arg(true, function, address, value, &arg) ||
	    host_command(w, 52u, arg, DTV_CYW_XFER_R48, &r5, 0u) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	return DTV_CYW43455_OK;
}

/*
 * The speed of the link (SD/§4.6.2 and §2.2.22; P/sdio_bcm2712.cpp bring_up and M/
 * wifi_sdio_bcm2712.cpp enter_ddr50 as docs/research/2026-12-28-pectin-and-malum.md read
 * them): the card takes card_mode in bits 3:1 of CCCR 0x13, the host host_mode in bits 2:0
 * of HOSTCTL2 (the same numbers, DTV_CYW_MODE_*), and the clock starts again at 50 MHz: the
 * same in both modes, DDR50 carrying on both edges.  one_8_v sets HOSTCTL2 bit 3, the 1.8 V
 * signalling: the board has no switch and its I/O rail is fixed (DTS, no vqmmc-supply), so
 * the bit is tried at 0 and at 1 (M/cyw43455_firmware.cpp try_ddr50).  No CMD11: the card is
 * told nothing of a voltage.
 *
 * The order: the card's register, with the clock still on and the host still in the mode the
 * card is in; then the clock off, the host's register, and the clock again; the card's
 * register is read back at the end, since a card that did not take its mode would answer at
 * another timing than the host's.  Once the card was written to and its mode is not known,
 * w->bus_mode says so (0): the caller does not trust it.
 */
static int host_timing(struct dtv_cyw43455 *w, uint8_t card_mode, uint8_t host_mode, bool one_8_v)
{
	uint8_t speed = 0, found = 0;
	uint16_t control;
	int rc;

	if (sdio_read8(w, 0u, DTV_CYW_CCCR_BUS_SPEED, &speed) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	w->bus_mode = 0u;
	if (sdio_write8(w, 0u, DTV_CYW_CCCR_BUS_SPEED,
			(uint8_t)((speed & ~DTV_CYW_CCCR_BUS_SPEED_SELECT) |
				  ((uint32_t)card_mode << 1))) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	wr32(w, w->host, DTV_CYW_SDHCI_CLOCK, 0);
	control = (uint16_t)((rd16(w, w->host, DTV_CYW_SDHCI_HOSTCTL2) & ~DTV_CYW_HOSTCTL2_OURS) |
			     (uint32_t)host_mode | (one_8_v ? DTV_CYW_HOSTCTL2_1V8 : 0u));
	wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL2, control);
	rc = host_clock(w, 50000000u);
	if (rc == DTV_CYW43455_OK) {
		rc = sdio_read8(w, 0u, DTV_CYW_CCCR_BUS_SPEED, &found) != DTV_CYW43455_OK
			 ? DTV_CYW43455_EIO
			 : DTV_CYW43455_OK;
	}
	if (rc != DTV_CYW43455_OK) {
		logv(w, "bus speed %u not taken (CCCR 0x13=%02x, %d)", card_mode, found, rc);
		return rc;
	}
	if ((found & DTV_CYW_CCCR_BUS_SPEED_SELECT) != (uint8_t)((uint32_t)card_mode << 1)) {
		logv(w, "the card did not keep bus speed %u (CCCR 0x13=%02x)", card_mode, found);
		return DTV_CYW43455_EIO;
	}
	w->bus_mode = card_mode;
	w->ddr50_1v8 = one_8_v ? 1u : 0u;
	return DTV_CYW43455_OK;
}

/* A block-size register of the FBR: two bytes, low then high (SD/). */
static int sdio_set_block_size(struct dtv_cyw43455 *w, unsigned function, unsigned size)
{
	uint32_t reg = DTV_CYW_CCCR_BLOCK_SIZE(function);

	return (sdio_write8(w, 0u, reg, (uint8_t)size) == DTV_CYW43455_OK &&
		sdio_write8(w, 0u, reg + 1u, (uint8_t)(size >> 8)) == DTV_CYW43455_OK)
		   ? DTV_CYW43455_OK
		   : DTV_CYW43455_EIO;
}

/*
 * One CMD53 (M/wifi_sdio_bcm2712.cpp transfer): the block size and count go to their register,
 * the command carries the transfer flags (bit 0 of the low byte = multi block, bit 4 = a
 * write), then each block waits for its Buffer Ready bit and is moved through the buffer
 * data port: its whole words by the caller's ops, in order, the tail of one to three bytes a
 * word at a time.  A block that does not start on a word of its buffer goes through an aligned
 * one on the stack.  Byte mode takes count for a byte count and reads at most 512 bytes.
 */
static int sdio_transfer(struct dtv_cyw43455 *w, bool write, unsigned function, uint32_t address,
			 bool increment, bool blocks, unsigned block_size, uint8_t *data,
			 uint32_t size)
{
	uint32_t arg, r5, blocks_n, words_n;
	uint16_t mode;
	int rc;

	if (data == NULL || size == 0u) {
		return DTV_CYW43455_EINVAL;
	}
	if (!blocks) {
		if (size > 512u) {
			return DTV_CYW43455_EINVAL;
		}
		block_size = size;
	}
	if (block_size == 0u || size % block_size != 0u || size / block_size > 511u ||
	    block_size > DTV_CYW_F2_BLOCK) {
		/* the bounce of an unaligned block is one of DTV_CYW_F2_BLOCK bytes */
		return DTV_CYW43455_EINVAL;
	}
	blocks_n = size / block_size;
	if (!cmd53_arg(write, function, address, increment, blocks, blocks ? blocks_n : block_size,
		       block_size, &arg)) {
		return DTV_CYW43455_EINVAL;
	}
	wr32(w, w->host, DTV_CYW_SDHCI_BLKSIZE, (blocks_n << 16) | block_size);
	mode = (uint16_t)((write ? 0u : 0x10u) | (blocks_n > 1u ? 0x22u : 0u));
	rc = host_command(w, 53u, arg, DTV_CYW_XFER_R48 | DTV_CYW_XFER_DATA_PRESENT, &r5, mode);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	for (uint32_t block = 0; block < blocks_n; block++) {
		rc = host_wait_irq(
		    w, write ? DTV_CYW_SDHCI_INT_BUF_WRITE_READY : DTV_CYW_SDHCI_INT_BUF_READ_READY,
		    DTV_CYW_CMD_US);
		if (rc != DTV_CYW43455_OK) {
			logv(w, "CMD53 buffer timeout or error (block=%u INT=%08x)", block,
			     rd32(w, w->host, DTV_CYW_SDHCI_INTSTAT));
			host_lines_reset(w);
			return rc;
		}
		words_n = block_size >> 2;
		if (((uintptr_t)data & 3u) == 0u) {
			/* the block's words: straight from or to the caller's buffer */
			if (write) {
				wr_fifo(w, (const uint32_t *)(const void *)data, words_n);
			} else {
				rd_fifo(w, (uint32_t *)(void *)data, words_n);
			}
		} else {
			/* the block starts between two words: an aligned one goes in its place */
			uint32_t bounce[DTV_CYW_F2_BLOCK / 4u];

			if (write) {
				copy((uint8_t *)bounce, data, words_n << 2);
				wr_fifo(w, bounce, words_n);
			} else {
				rd_fifo(w, bounce, words_n);
				copy(data, (const uint8_t *)bounce, words_n << 2);
			}
		}
		{
			uint32_t tail = block_size & 3u;

			if (tail != 0u) {
				uint32_t word = write ? 0u : rd32(w, w->host, DTV_CYW_SDHCI_DATA);

				for (uint32_t i = 0; i < tail; i++) {
					if (write) {
						word |= (uint32_t)data[(words_n << 2) + i]
							<< (8u * i);
					} else {
						data[(words_n << 2) + i] =
						    (uint8_t)(word >> (8u * i));
					}
				}
				if (write) {
					wr32(w, w->host, DTV_CYW_SDHCI_DATA, word);
				}
			}
		}
		data += block_size;
	}
	rc = host_wait_irq(w, DTV_CYW_SDHCI_INT_TRANSFER_DONE, DTV_CYW_CMD_US);
	if (rc != DTV_CYW43455_OK) {
		logv(w, "CMD53 completion timeout or error (INT=%08x)",
		     rd32(w, w->host, DTV_CYW_SDHCI_INTSTAT));
		host_lines_reset(w);
	}
	return rc;
}

/* ---- The CIS: the card's identity (M/wifi_sdio_protocol.hpp read_cis) -------------------------
 */

struct cis_info {
	uint16_t vendor;
	uint16_t device;
	uint16_t block_size;
	bool has_identity;
};

/*
 * Reads the CIS of one function through the common CIS pointer of the CCCR: the tuples are
 * walked until their end marker, MANFID (0x20) gives the vendor and the device, FUNCE (0x22)
 * the block size the function accepts.  The walk is bounded by 1 KiB, as M/ does.  A CIS
 * that is not well formed is refused.
 */
static int read_cis(struct dtv_cyw43455 *w, uint32_t address, unsigned function,
		    struct cis_info *out)
{
	uint32_t remaining, end;
	struct cis_info info = {0, 0, 0, false};

	if (address == 0u || address > 0x1ffffu) {
		return DTV_CYW43455_EIO;
	}
	remaining = 0x1ffffu - address + 1u;
	end = address + (remaining < 1024u ? remaining : 1024u);
	while (address < end) {
		uint8_t code = 0, length = 0;

		if (sdio_read8(w, 0u, address, &code) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		address++;
		if (code == 0xffu) { /* the end marker */
			*out = info;
			return DTV_CYW43455_OK;
		}
		if (code == 0u) { /* a null tuple: skip */
			continue;
		}
		if (address == end || sdio_read8(w, 0u, address, &length) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		address++;
		if (length == 0xffu) {
			*out = info;
			return DTV_CYW43455_OK;
		}
		if (length > end - address) {
			return DTV_CYW43455_EIO;
		}
		if (code == 0x20u) { /* CISTPL_MANFID */
			uint8_t bytes[4];

			if (length < sizeof(bytes)) {
				return DTV_CYW43455_EIO;
			}
			for (unsigned i = 0; i < sizeof(bytes); i++) {
				if (sdio_read8(w, 0u, address + i, &bytes[i]) != DTV_CYW43455_OK) {
					return DTV_CYW43455_EIO;
				}
			}
			info.vendor = load_le16(bytes);
			info.device = load_le16(bytes + 2);
			info.has_identity = true;
		} else if (code == 0x22u) { /* CISTPL_FUNCE */
			uint8_t type = 0;

			if (length == 0u || sdio_read8(w, 0u, address, &type) != DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
			if ((function == 0u && type == 0u) || (function != 0u && type == 1u)) {
				uint32_t field = function == 0u ? 1u : 12u;
				uint8_t bytes[2];

				if (length < (function == 0u ? 4u : 28u) ||
				    sdio_read8(w, 0u, address + field, &bytes[0]) !=
					DTV_CYW43455_OK ||
				    sdio_read8(w, 0u, address + field + 1u, &bytes[1]) !=
					DTV_CYW43455_OK) {
					return DTV_CYW43455_EIO;
				}
				info.block_size = load_le16(bytes);
				if (info.block_size == 0u) {
					return DTV_CYW43455_EIO;
				}
			}
		}
		address += length;
	}
	return DTV_CYW43455_EIO;
}

/*
 * The identity the Pi 5's card must give (M/wifi_sdio_protocol.hpp cyw43455_cis_matches): the
 * Broadcom vendor 0x02d0 and the device 0x4345 (or 0xa9bf, the other id of the chip), in F2's
 * CIS or in the common one; F1 accepts 64-byte blocks and F2 512-byte ones.
 */
static bool cis_is_cyw43455(const struct cis_info *common, const struct cis_info *f1,
			    const struct cis_info *f2)
{
	const struct cis_info *wlan = f2->has_identity ? f2 : common;

	return wlan->has_identity && wlan->vendor == 0x02d0u &&
	       (wlan->device == 0x4345u || wlan->device == 0xa9bfu) && f1->block_size >= 64u &&
	       f2->block_size >= 512u;
}

/* Enables a function and waits for its ready bit (SD/: IOEx then IORx, up to 3 s). */
static int sdio_enable_function(struct dtv_cyw43455 *w, unsigned function)
{
	uint8_t enable = 0, ready = 0;
	uint64_t start;
	uint32_t polls;

	if (function == 0u || function > 7u) {
		return DTV_CYW43455_EINVAL;
	}
	if (sdio_read8(w, 0u, DTV_CYW_CCCR_IO_ENABLE, &enable) != DTV_CYW43455_OK ||
	    sdio_write8(w, 0u, DTV_CYW_CCCR_IO_ENABLE, (uint8_t)(enable | (1u << function))) !=
		DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	start = now_us(w);
	polls = DTV_CYW_ENABLE_US / 1000u + 1u;
	for (uint32_t i = 0;; i++) {
		if (sdio_read8(w, 0u, DTV_CYW_CCCR_IO_READY, &ready) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if ((ready & (1u << function)) != 0u) {
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_ENABLE_US) {
			logv(w, "F%u did not become ready (IOR=%02x)", function, ready);
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, 1000u);
	}
}

/* The pin controller: the six lines to the sd2 function and their pulls, the saved state kept. */
static void pins_configure(struct dtv_cyw43455 *w)
{
	const struct pin_bits *mux = w->stepping_d0 ? k_mux_d0 : k_mux_c0;
	const struct pin_bits *pull = w->stepping_d0 ? k_pull_d0 : k_pull_c0;

	for (unsigned i = 0; i < PIN_MUX_COUNT; i++) {
		w->saved_pin_mux[i] =
		    replace_bits(w, w->pinctrl, mux[i].word, mux[i].mask, mux[i].value);
	}
	for (unsigned i = 0; i < PIN_PULL_COUNT; i++) {
		if (pull[i].mask != 0u) {
			w->saved_pin_pull[i] =
			    replace_bits(w, w->pinctrl, pull[i].word, pull[i].mask, pull[i].value);
		}
	}
	w->pins_configured = true;
}

static void pins_restore(struct dtv_cyw43455 *w)
{
	const struct pin_bits *mux = w->stepping_d0 ? k_mux_d0 : k_mux_c0;
	const struct pin_bits *pull = w->stepping_d0 ? k_pull_d0 : k_pull_c0;

	if (!w->pins_configured) {
		return;
	}
	for (unsigned i = 0; i < PIN_MUX_COUNT; i++) {
		(void)replace_bits(w, w->pinctrl, mux[i].word, mux[i].mask, w->saved_pin_mux[i]);
	}
	for (unsigned i = 0; i < PIN_PULL_COUNT; i++) {
		if (pull[i].mask != 0u) {
			(void)replace_bits(w, w->pinctrl, pull[i].word, pull[i].mask,
					   w->saved_pin_pull[i]);
		}
	}
	w->pins_configured = false;
}

/* WL_REG_ON high: the chip's regulator starts, and its 150 ms delay follows. */
static void wl_reg_on(const struct dtv_cyw43455 *w, bool on)
{
	(void)replace_bits(w, w->gpio, GPIO_DIR, WL_ON_BIT, 0u); /* an output */
	(void)replace_bits(w, w->gpio, GPIO_DATA, WL_ON_BIT, on ? WL_ON_BIT : 0u);
}

/*
 * The host, the pins and the card (step 1): everything M/wifi_sdio_bcm2712.cpp initialize
 * does, logged step by step.  The card is not removable, so the card-detect line is forced
 * present (L/sdhci-brcmstb.c cfginit_2712).  At 400 kHz the card is enumerated, then at
 * 50 MHz in high-speed mode with four bits.
 */
static int host_init(struct dtv_cyw43455 *w)
{
	uint32_t cap, response, voltage, ocr = 0;
	uint8_t speed = 0, width = 0, uhs = 0;
	struct cis_info info[3];

	/* The configuration block and the pins, as Linux leaves them. */
	w->saved_cfg_ctrl = rd32(w, w->cfg, DTV_CYW_SDHCI_CFG_CTRL);
	w->saved_cfg_pin_select = rd32(w, w->cfg, DTV_CYW_SDHCI_CFG_PIN_SELECT);
	w->saved_cfg_cq = rd32(w, w->cfg, DTV_CYW_SDHCI_CFG_CQ_CAPABILITY);
	w->host_configured = true;
	w->enumerated =
	    false; /* until the card is: a failure here ends the start (host_lines_reset) */

	/* WL_REG_ON: an output driven high before the first command; the saved state first. */
	w->saved_gpio_oden = replace_bits(w, w->gpio, GPIO_ODEN, WL_ON_BIT, 0u);
	w->saved_gpio_data = replace_bits(w, w->gpio, GPIO_DATA, WL_ON_BIT, WL_ON_BIT);
	w->saved_gpio_dir = replace_bits(w, w->gpio, GPIO_DIR, WL_ON_BIT, 0u);
	wl_reg_on(w, true);

	pins_configure(w);
	logv(w,
	     "gpio30..35 muxed to sd2 (the clock with no pull, the command and the four data "
	     "lines pulled up), %s pin table",
	     w->stepping_d0 ? "D0" : "C0");
	delay_us(w, DTV_CYW_WL_ON_DELAY_US);
	logv(w, "WL_REG_ON (gpio%u) high, its %u ms startup delay waited", DTV_CYW_WL_REG_ON,
	     DTV_CYW_WL_ON_DELAY_US / 1000u);

	if (host_reset(w, 1u) != DTV_CYW43455_OK) {
		logv(w, "SDIO2 reset timed out");
		return DTV_CYW43455_ETIMEDOUT;
	}

	cap = rd32(w, w->host, DTV_CYW_SDHCI_CAPS);
	{
		unsigned cap_mhz = (cap >> 8) & 0xffu;
		unsigned base_mhz =
		    cap_mhz != 0u ? cap_mhz : (unsigned)(DTV_CYW_SDIO_CLOCK_HZ / 1000000u);

		w->base_clock_hz = base_mhz * 1000000u;
	}
	/* What the host offers of the faster modes (SD/§2.2.1): DDR50 alone is tried. */
	w->host_ddr50 = (rd32(w, w->host, DTV_CYW_SDHCI_CAPS1) & DTV_CYW_CCCR_UHS_DDR50) != 0u;
	w->bus_mode = 0u; /* the card comes up in the default mode: unknown until it is set */
	/* The card is soldered: force it present, and the SD (not MMC) pin select. */
	wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_CTRL,
	     (w->saved_cfg_ctrl & ~DTV_CYW_SDHCI_CFG_SDCD_TEST_LEV) |
		 DTV_CYW_SDHCI_CFG_SDCD_TEST_EN);
	wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_PIN_SELECT,
	     (w->saved_cfg_pin_select & ~3u) | DTV_CYW_SDHCI_CFG_PIN_SELECT_SD);
	wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_CQ_CAPABILITY,
	     (3u << 12) | (w->base_clock_hz / 1000000u));
	wr32(w, w->host, DTV_CYW_SDHCI_INTSIGEN, 0);
	wr32(w, w->host, DTV_CYW_SDHCI_INTSTATEN,
	     DTV_CYW_SDHCI_INT_ERRORS | DTV_CYW_SDHCI_INT_CMD_DONE |
		 DTV_CYW_SDHCI_INT_TRANSFER_DONE | DTV_CYW_SDHCI_INT_BUF_READ_READY |
		 DTV_CYW_SDHCI_INT_BUF_WRITE_READY);
	wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL1, 0x0f00u); /* 3.3 V, one bit */
	wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL2, 0);
	if (host_clock(w, 400000u) != DTV_CYW43455_OK) {
		logv(w, "SDIO2 identification clock unstable (base=%u MHz)",
		     w->base_clock_hz / 1000000u);
		return DTV_CYW43455_ETIMEDOUT;
	}
	delay_us(w, 200u); /* 74 clocks at least before the first command (SD/) */

	/* CMD0 then CMD5: the card answers R4 with its functions and the voltages it takes. */
	if (host_command(w, 0u, 0u, 0u, &response, 0u) != DTV_CYW43455_OK ||
	    host_command(w, 5u, 0u, DTV_CYW_XFER_R4, &response, 0u) != DTV_CYW43455_OK) {
		logv(w, "no SDIO card answered CMD5");
		return DTV_CYW43455_ENXIO;
	}
	/* R4 counts functions from F1; F1 and F2 are needed, and the 3.2-3.4 V window. */
	if ((response & (1u << 27)) != 0u || ((response >> 28) & 7u) < 2u) {
		logv(w, "unexpected SDIO OCR=%08x", response);
		return DTV_CYW43455_ENODEV;
	}
	voltage = response & 0x00300000u;
	logv(w, "CMD5 R4=%08x (functions=%u voltage=%08x)", response, (response >> 28) & 7u,
	     voltage);

	/* CMD5 again until the card's power-up is done (R4 bit 31), at most 1 s. */
	{
		uint64_t start = now_us(w);
		uint32_t polls = DTV_CYW_OCR_US / 10000u + 1u;

		for (uint32_t i = 0;; i++) {
			if (host_command(w, 5u, voltage, DTV_CYW_XFER_R4, &response, 0u) !=
			    DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
			if ((response & (1u << 31)) != 0u) {
				break;
			}
			if (i >= polls || now_us(w) - start >= DTV_CYW_OCR_US) {
				logv(w, "CMD5 OCR busy timeout (R4=%08x)", response);
				return DTV_CYW43455_ETIMEDOUT;
			}
			delay_us(w, 10000u);
		}
	}
	ocr = response;
	/* CMD3: the card takes its address; CMD7: it is selected. */
	if (host_command(w, 3u, 0u, DTV_CYW_XFER_R48, &response, 0u) != DTV_CYW43455_OK ||
	    (response & 0xe000u) != 0u || (response >> 16) == 0u) {
		logv(w, "CMD3 refused (R6=%08x)", response);
		return DTV_CYW43455_EIO;
	}
	w->rca = response & 0xffff0000u;
	if (host_command(w, 7u, w->rca, DTV_CYW_XFER_R48_BUSY, &response, 0u) != DTV_CYW43455_OK ||
	    (response & 0xfdffe008u) != 0u) {
		logv(w, "CMD7 refused (R1=%08x)", response);
		return DTV_CYW43455_EIO;
	}
	logv(w, "card enumerated: CMD5 OCR=%08x, CMD3 RCA=%04x, CMD7 selected", ocr, w->rca >> 16);

	/* High speed and four bits: the CCCR says what the card takes, the host follows.  What the
	 * card says of the faster modes (CCCR 0x14) is kept for the DDR50 of the download. */
	if (sdio_read8(w, 0u, DTV_CYW_CCCR_BUS_SPEED, &speed) != DTV_CYW43455_OK ||
	    sdio_read8(w, 0u, DTV_CYW_CCCR_UHS, &uhs) != DTV_CYW43455_OK ||
	    sdio_read8(w, 0u, DTV_CYW_CCCR_BUS_INTERFACE, &width) != DTV_CYW43455_OK ||
	    (speed & 1u) == 0u || (cap & (1u << 21)) == 0u) {
		logv(w, "high-speed capability unavailable (CCCR SPEED=%02x CAP=%08x)", speed, cap);
		return DTV_CYW43455_ENODEV;
	}
	w->card_ddr50 = (uhs & DTV_CYW_CCCR_UHS_DDR50) != 0u;
	if (sdio_write8(w, 0u, DTV_CYW_CCCR_BUS_INTERFACE, (uint8_t)((width & ~3u) | 2u)) !=
		DTV_CYW43455_OK ||
	    sdio_write8(w, 0u, DTV_CYW_CCCR_BUS_SPEED, (uint8_t)((speed & ~0x0eu) | 2u)) !=
		DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL1, 0x0f06u); /* four bits, high speed */
	wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL2, 1u);	   /* SDR25 timing, no 1.8 V switch */
	if (host_clock(w, 50000000u) != DTV_CYW43455_OK) {
		logv(w, "SDIO2 high-speed clock unstable");
		return DTV_CYW43455_ETIMEDOUT;
	}
	w->bus_mode = DTV_CYW_MODE_HIGH;
	logv(w, "four bits, high speed 50 MHz");

	/* The CIS of the three functions: the identity of the chip. */
	for (unsigned function = 0; function < 3u; function++) {
		uint8_t pointer[3];
		uint32_t address = 0;

		for (unsigned i = 0; i < 3u; i++) {
			if (sdio_read8(w, 0u, 0x100u * function + DTV_CYW_CCCR_CIS_POINTER + i,
				       &pointer[i]) != DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
		}
		address = (uint32_t)pointer[0] | ((uint32_t)pointer[1] << 8) |
			  ((uint32_t)pointer[2] << 16);
		if (read_cis(w, address, function, &info[function]) != DTV_CYW43455_OK) {
			logv(w, "F%u CIS unreadable (address=%05x)", function, address);
			return DTV_CYW43455_EIO;
		}
		w->cis_block[function] = info[function].block_size;
		if (info[function].has_identity) {
			logv(w, "F%u CIS: manfid %04x:%04x, max block %u", function,
			     info[function].vendor, info[function].device,
			     info[function].block_size);
		} else {
			logv(w, "F%u CIS: max block %u", function, info[function].block_size);
		}
	}
	if (!cis_is_cyw43455(&info[0], &info[1], &info[2])) {
		logv(w, "not a CYW43455 (manfid %04x:%04x)", info[0].vendor, info[0].device);
		return DTV_CYW43455_ENODEV;
	}
	{
		const struct cis_info *wlan = info[2].has_identity ? &info[2] : &info[0];

		w->cis_vendor = wlan->vendor;
		w->cis_device = wlan->device;
	}
	/* F1 at 64-byte blocks and enabled; F2's block size is set now, F2 is enabled after the
	 * firmware is downloaded. */
	if (sdio_set_block_size(w, 1u, DTV_CYW_F1_BLOCK) != DTV_CYW43455_OK ||
	    sdio_set_block_size(w, 2u, DTV_CYW_F2_BLOCK) != DTV_CYW43455_OK ||
	    sdio_enable_function(w, 1u) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	logv(w, "card ready: F1 enabled (block %u), F2 block %u set", DTV_CYW_F1_BLOCK,
	     DTV_CYW_F2_BLOCK);
	w->enumerated = true;
	return DTV_CYW43455_OK;
}

/* ---- The backplane ---------------------------------------------------------------------------
 * Function 1 reaches the chip's whole address space through a 32 KiB window whose base is
 * written in three bytes (M/cyw43455_firmware.cpp Backplane::select, L/bcmsdh.c
 * brcmf_sdiod_set_backplane_window); the access is 32-bit when bit 15 of the offset is set.
 * The window is cached: a read of a core's register would otherwise cost three CMD52s more. */

static int bp_select(struct dtv_cyw43455 *w, uint32_t address)
{
	uint32_t window = address & DTV_CYW_SB_WINDOW_MASK;

	if (w->bp_window_valid && w->bp_window == window) {
		return DTV_CYW43455_OK;
	}
	w->bp_window_valid = false;
	for (unsigned i = 0; i < 3u; i++) {
		if (sdio_write8(w, 1u, DTV_CYW_SB_ADDR_LOW + i,
				(uint8_t)(window >> (8u + 8u * i))) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
	}
	w->bp_window = window;
	w->bp_window_valid = true;
	return DTV_CYW43455_OK;
}

/*
 * A block of bytes to or from the backplane (M/cyw43455_firmware.cpp Backplane::transfer):
 * word aligned, split at the window's edge; 64 bytes or more go in block mode of 64, the rest
 * in byte mode.
 */
static int bp_transfer(struct dtv_cyw43455 *w, bool write, uint32_t address, uint8_t *data,
		       uint32_t size)
{
	if ((address & 3u) != 0u || (size & 3u) != 0u) {
		return DTV_CYW43455_EINVAL;
	}
	while (size != 0u) {
		uint32_t offset = address & (DTV_CYW_SB_WINDOW_OFFSET_MASK + 1u - 1u);
		uint32_t room = 0x8000u - offset;
		uint32_t count = size < room ? size : room;
		bool blocks = count >= 64u;

		if (blocks) {
			count &= ~63u;
		}
		if (bp_select(w, address) != DTV_CYW43455_OK ||
		    sdio_transfer(w, write, 1u, DTV_CYW_SB_ACCESS_32BIT | offset, true, blocks, 64u,
				  data, count) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		data += count;
		address += count;
		size -= count;
	}
	return DTV_CYW43455_OK;
}

static int bp_read32(struct dtv_cyw43455 *w, uint32_t address, uint32_t *value)
{
	uint8_t bytes[4];

	if (bp_transfer(w, false, address, bytes, sizeof(bytes)) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	*value = load_le32(bytes);
	return DTV_CYW43455_OK;
}

static int bp_write32(struct dtv_cyw43455 *w, uint32_t address, uint32_t value)
{
	uint8_t bytes[4];

	store_le32(bytes, value);
	return bp_transfer(w, true, address, bytes, sizeof(bytes));
}

/* The whole window cache is dropped: a failed access leaves the window unknown. */
static void bp_invalidate(struct dtv_cyw43455 *w)
{
	w->bp_window_valid = false;
}

/*
 * A frame to or from function 2 (M/cyw43455_firmware.cpp Backplane::fifo): the whole blocks in
 * block mode at a fixed address (the read) or an increasing one (the write), the tail in byte
 * mode.  The address is the enumeration base through the window.
 */
static int f2_fifo(struct dtv_cyw43455 *w, bool write, uint8_t *data, uint32_t size)
{
	bool increment = write;
	uint32_t tail_address = DTV_CYW_SB_ACCESS_32BIT;

	if (bp_select(w, DTV_CYW_BP_ENUM_BASE) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	if (size >= DTV_CYW_F2_BLOCK) {
		uint32_t block_bytes = size & ~(DTV_CYW_F2_BLOCK - 1u);

		if (sdio_transfer(w, write, 2u, DTV_CYW_SB_ACCESS_32BIT, increment, true,
				  DTV_CYW_F2_BLOCK, data, block_bytes) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		size -= block_bytes;
		data += block_bytes;
		if (increment) {
			tail_address += block_bytes;
		}
	}
	if (size == 0u) {
		return DTV_CYW43455_OK;
	}
	return sdio_transfer(w, write, 2u, tail_address, increment, false, 0u, data, size);
}

/* ---- The chip: the clock, the cores, the reset ---------------------------------------------- */

/*
 * The chip's clocks (M/wifi_bcm43455.cpp request_alp_clock_locked, request_ht_clock_locked;
 * L/brcmfmac_sdio.c brcmf_sdio_buscoreprep): the ALP (the slow always-on clock) is asked for
 * and then forced on, which the backplane needs; the HT (the fast clock) is asked for and
 * forced on before F2 carries frames.
 */
static int chip_alp(struct dtv_cyw43455 *w)
{
	uint8_t value = 0;
	uint64_t start;
	uint32_t polls;

	if (sdio_write8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR,
			DTV_CYW_SB_CLOCK_FORCE_HW_CLKREQ_OFF | DTV_CYW_SB_CLOCK_ALP_REQ) !=
	    DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	start = now_us(w);
	polls = DTV_CYW_ALP_US / 1000u + 1u;
	for (uint32_t i = 0;; i++) {
		if (sdio_read8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR, &value) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if ((value & DTV_CYW_SB_CLOCK_ALP_AVAIL) != 0u) {
			if (sdio_write8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR,
					DTV_CYW_SB_CLOCK_FORCE_HW_CLKREQ_OFF |
					    DTV_CYW_SB_CLOCK_FORCE_ALP) != DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
			delay_us(w, 65u);
			/* The extra pull-ups of the SDIO lines are not needed once the card is up
			 * (L/). */
			(void)sdio_write8(w, 1u, DTV_CYW_SB_SDIO_PULLUP, 0u);
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_ALP_US) {
			logv(w, "ALP clock not available (CSR=%02x)", value);
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, 1000u);
	}
}

static int chip_ht(struct dtv_cyw43455 *w)
{
	uint8_t value = 0;
	uint64_t start;
	uint32_t polls;

	if (sdio_write8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR, DTV_CYW_SB_CLOCK_HT_REQ) !=
	    DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	start = now_us(w);
	polls = DTV_CYW_HT_US / 1000u + 1u;
	for (uint32_t i = 0;; i++) {
		if (sdio_read8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR, &value) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if ((value & DTV_CYW_SB_CLOCK_HT_AVAIL) != 0u) {
			return sdio_write8(w, 1u, DTV_CYW_SB_CHIP_CLK_CSR,
					   DTV_CYW_SB_CLOCK_FORCE_HT);
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_HT_US) {
			logv(w, "HT clock not available (CSR=%02x)", value);
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, 1000u);
	}
}

/*
 * Puts a core in reset and configures it (L/chip.c brcmf_chip_ai_coredisable): if it is not
 * already held, its clock and force-gap are set, it is put in reset, and the reset is waited
 * for; then the in-reset configuration is written.
 */
static int core_disable(struct dtv_cyw43455 *w, uint32_t wrapper, uint32_t before, uint32_t during)
{
	const uint32_t forced = DTV_CYW_BP_IOCTL_CLK | DTV_CYW_BP_IOCTL_FGC;
	uint32_t value = 0;
	uint64_t start;
	uint32_t polls;

	if (bp_read32(w, wrapper + DTV_CYW_BP_RESET_CONTROL, &value) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	if ((value & DTV_CYW_BP_RESET_BIT) == 0u) {
		if (bp_write32(w, wrapper + DTV_CYW_BP_IOCTL, forced | before) != DTV_CYW43455_OK ||
		    bp_read32(w, wrapper + DTV_CYW_BP_IOCTL, &value) != DTV_CYW43455_OK ||
		    bp_write32(w, wrapper + DTV_CYW_BP_RESET_CONTROL, DTV_CYW_BP_RESET_BIT) !=
			DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		delay_us(w, 15u);
		start = now_us(w);
		polls = 300u / DTV_CYW_STEP_US + 1u; /* 300 us, as M/ waits */
		for (uint32_t i = 0;; i++) {
			if (bp_read32(w, wrapper + DTV_CYW_BP_RESET_CONTROL, &value) !=
			    DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
			if ((value & DTV_CYW_BP_RESET_BIT) != 0u) {
				break;
			}
			if (i >= polls || now_us(w) - start >= 300u) {
				return DTV_CYW43455_ETIMEDOUT;
			}
			delay_us(w, 10u);
		}
	}
	if (bp_write32(w, wrapper + DTV_CYW_BP_IOCTL, forced | during) != DTV_CYW43455_OK ||
	    bp_read32(w, wrapper + DTV_CYW_BP_IOCTL, &value) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	return DTV_CYW43455_OK;
}

/* Releases a core from reset into `running` (L/chip.c brcmf_chip_ai_resetcore). */
static int core_reset(struct dtv_cyw43455 *w, uint32_t wrapper, uint32_t before, uint32_t halt,
		      uint32_t running)
{
	uint32_t value = 0;

	if (core_disable(w, wrapper, before, halt) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	for (unsigned i = 0; i < 50u; i++) {
		if (bp_read32(w, wrapper + DTV_CYW_BP_RESET_CONTROL, &value) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if ((value & DTV_CYW_BP_RESET_BIT) == 0u) {
			return (bp_write32(w, wrapper + DTV_CYW_BP_IOCTL,
					   DTV_CYW_BP_IOCTL_CLK | running) == DTV_CYW43455_OK &&
				bp_read32(w, wrapper + DTV_CYW_BP_IOCTL, &value) ==
				    DTV_CYW43455_OK &&
				(value & (DTV_CYW_BP_IOCTL_CLK | DTV_CYW_BP_IOCTL_CPU_HALT)) ==
				    (DTV_CYW_BP_IOCTL_CLK | running))
				   ? DTV_CYW43455_OK
				   : DTV_CYW43455_EIO;
		}
		if (bp_write32(w, wrapper + DTV_CYW_BP_RESET_CONTROL, 0u) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		delay_us(w, 50u);
	}
	return DTV_CYW43455_ETIMEDOUT;
}

/*
 * The cores the enumeration describes (M/cyw43455_backplane.hpp read_wlan_cores): the EROM,
 * whose address chipcommon gives, is a list of descriptors: a component (its id and revision)
 * followed by its port and address descriptors.  The walk stops at the end marker and is
 * bounded by 1024 words.  Only the CR4, the SDIO device and the D11 cores are kept, with
 * their register base and their wrapper base.
 */
static int erom_cores(struct dtv_cyw43455 *w, uint32_t erom)
{
	uint32_t remaining = DTV_CYW_BP_EROM_WORDS_MAX;
	struct dtv_cyw43455_core *core = NULL;
	struct dtv_cyw43455_core found_cr4 = {0, 0, 0}, found_sdio = {0, 0, 0};
	struct dtv_cyw43455_core found_d11[2] = {{0, 0, 0}, {0, 0, 0}};
	uint8_t found_d11_count = 0;
	unsigned wrapper_type = 2u; /* a slave wrapper until a master port descriptor says else */
	bool done = false;

	if ((erom & 3u) != 0u || erom < DTV_CYW_BP_ENUM_BASE ||
	    erom > DTV_CYW_BP_ENUM_LIMIT - DTV_CYW_BP_EROM_WORDS_MAX * 4u) {
		return DTV_CYW43455_EIO;
	}
	while (!done && remaining != 0u) {
		uint32_t word = 0;
		unsigned tag;

		remaining--;
		if (bp_read32(w, erom, &word) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		erom += 4u;
		if ((word & 1u) == 0u) {
			continue; /* not valid: skip */
		}
		tag = word & 0x0fu;
		if (tag == DTV_CYW_BP_EROM_END) {
			done = true;
			break;
		}
		if (tag == DTV_CYW_BP_EROM_COMPONENT) {
			unsigned id = (word >> 8) & 0xfffu;

			if (remaining == 0u || bp_read32(w, erom, &word) != DTV_CYW43455_OK) {
				return DTV_CYW43455_EIO;
			}
			remaining--;
			erom += 4u;
			if ((word & 0x0fu) != DTV_CYW_BP_EROM_COMPONENT) {
				return DTV_CYW43455_EIO;
			}
			core = NULL;
			if (id == DTV_CYW_BP_CORE_ARM_CR4) {
				core = &found_cr4;
			} else if (id == DTV_CYW_BP_CORE_SDIO_DEV) {
				core = &found_sdio;
			} else if (id == DTV_CYW_BP_CORE_D11) {
				if (found_d11_count == 2u) {
					return DTV_CYW43455_EIO;
				}
				core = &found_d11[found_d11_count++];
			}
			wrapper_type = 2u;
			if (core != NULL) {
				if (core->base != 0u || core->wrapper != 0u) {
					return DTV_CYW43455_EIO; /* twice: not a chip we know */
				}
				core->revision = (uint8_t)(word >> 24);
			}
			continue;
		}
		if (tag == DTV_CYW_BP_EROM_MASTER_PORT) {
			wrapper_type = 3u;
			continue;
		}
		if ((tag & 7u) != DTV_CYW_BP_EROM_ADDRESS) {
			continue;
		}
		/* An address descriptor: type, size, base; a 64-bit address or a size descriptor
		 * adds words. */
		{
			unsigned type = (word >> 6) & 3u;
			unsigned size_type = (word >> 4) & 3u;
			uint32_t base = word & 0xfffff000u;
			uint32_t upper = 0, size = 0;

			if (((tag & DTV_CYW_BP_EROM_ADDRESS_64BIT) != 0u) && remaining != 0u) {
				remaining--;
				if (bp_read32(w, erom, &upper) != DTV_CYW43455_OK) {
					return DTV_CYW43455_EIO;
				}
				erom += 4u;
			}
			if (size_type == 3u && remaining != 0u) {
				remaining--;
				if (bp_read32(w, erom, &size) != DTV_CYW43455_OK) {
					return DTV_CYW43455_EIO;
				}
				erom += 4u;
				if ((size & 8u) != 0u && remaining != 0u) {
					remaining--;
					if (bp_read32(w, erom, &size) != DTV_CYW43455_OK) {
						return DTV_CYW43455_EIO;
					}
					erom += 4u;
				}
			}
			if (core == NULL || upper != 0u || size_type > 1u ||
			    base < DTV_CYW_BP_ENUM_BASE || base >= DTV_CYW_BP_ENUM_LIMIT) {
				continue;
			}
			if (type == 0u && core->base == 0u) {
				core->base = base; /* the registers */
			}
			if (type == wrapper_type && core->wrapper == 0u) {
				core->wrapper = base; /* the wrapper */
			}
		}
	}
	if (!done || found_cr4.base == 0u || found_cr4.wrapper == 0u || found_sdio.base == 0u ||
	    found_sdio.wrapper == 0u) {
		return DTV_CYW43455_EIO;
	}
	w->cr4 = found_cr4;
	w->sdio = found_sdio;
	w->d11[0] = found_d11[0];
	w->d11[1] = found_d11[1];
	w->d11_count = found_d11_count;
	return DTV_CYW43455_OK;
}

/*
 * The TCM, the CR4's code and data memory (L/chip.c brcmf_chip_tcm_ramsize): the capability
 * register says how many banks there are, each bank's information its size in blocks of 8 KiB
 * (1 KiB when the bit is set).
 */
static int tcm_size(struct dtv_cyw43455 *w, uint32_t *bytes)
{
	uint32_t cap = 0, total = 0;
	unsigned banks;

	*bytes = 0;
	if (bp_read32(w, w->cr4.base + DTV_CYW_BP_CR4_CAP, &cap) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	banks = (cap & 15u) + ((cap >> 4) & 15u);
	for (unsigned bank = 0; bank < banks; bank++) {
		uint32_t info = 0;

		if (bp_write32(w, w->cr4.base + DTV_CYW_BP_CR4_BANK_INDEX, bank) !=
			DTV_CYW43455_OK ||
		    bp_read32(w, w->cr4.base + DTV_CYW_BP_CR4_BANK_INFO, &info) !=
			DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		total += ((info & 0x7fu) + 1u) * ((info & 0x200u) != 0u ? 1024u : 8192u);
	}
	if (total == 0u || total > DTV_CYW_BP_TCM_LIMIT) {
		return DTV_CYW43455_EIO;
	}
	*bytes = total;
	return DTV_CYW43455_OK;
}

/*
 * Step 2: the chip identified over the backplane (M/wifi_bcm43455.cpp register_wifi,
 * M/cyw43455_firmware.cpp start_radio).  The ALP clock is forced, chipcommon names the chip,
 * the EROM its cores, the CR4 its TCM; then the CR4 is held halted in reset and the D11 cores
 * are held in reset, which is the state the download needs (L/chip.c brcmf_chip_cr4_set_passive).
 * The CCCR is set so that a card reset resets the WLAN backplane too (L/brcmfmac_sdio.c
 * probe_attach, SDIO_CCCR_BRCM_CARDCTRL 0xf1 bit 1).
 */
static int chip_identify(struct dtv_cyw43455 *w)
{
	uint32_t chipid = 0, erom = 0, io = 0;

	if (chip_alp(w) != DTV_CYW43455_OK) {
		return DTV_CYW43455_ETIMEDOUT;
	}
	(void)sdio_write8(w, 0u, 0xf0u,
			  0x0au); /* SDIO_CCCR_BRCM_CARDCAP: CMD14 and its extension */
	(void)sdio_write8(w, 0u, 0xf1u, 0x02u); /* SDIO_CCCR_BRCM_CARDCTRL: WLANRESET */

	if (bp_read32(w, DTV_CYW_BP_ENUM_BASE + DTV_CYW_BP_CHIP_ID, &chipid) != DTV_CYW43455_OK) {
		logv(w, "chipcommon did not answer");
		return DTV_CYW43455_EIO;
	}
	w->chip_id = chipid & 0xffffu;
	w->chip_rev = (chipid >> DTV_CYW_BP_CHIP_REV_SHIFT) & DTV_CYW_BP_CHIP_REV_MASK;
	if (w->chip_id != DTV_CYW_BP_CHIP_4345 && w->chip_id != DTV_CYW_BP_CHIP_43454) {
		logv(w, "not a 4345 family chip (id=%04x rev=%u)", w->chip_id, w->chip_rev);
		return DTV_CYW43455_ENODEV;
	}
	if (bp_read32(w, DTV_CYW_BP_ENUM_BASE + DTV_CYW_BP_EROM_POINTER, &erom) !=
		DTV_CYW43455_OK ||
	    erom_cores(w, erom) != DTV_CYW43455_OK) {
		logv(w, "EROM core scan failed");
		return DTV_CYW43455_EIO;
	}
	logv(w, "chip %04x rev %u: CR4 %08x/%08x, SDIO %08x/%08x, %u D11 core%s", w->chip_id,
	     w->chip_rev, w->cr4.base, w->cr4.wrapper, w->sdio.base, w->sdio.wrapper, w->d11_count,
	     w->d11_count == 1u ? "" : "s");
	if (w->d11_count == 0u) {
		logv(w, "no D11 core: not a WLAN chip we know");
		return DTV_CYW43455_ENODEV;
	}
	if (tcm_size(w, &w->tcm_bytes) != DTV_CYW43455_OK) {
		logv(w, "TCM size unreadable");
		return DTV_CYW43455_EIO;
	}
	logv(w, "TCM %u KiB at %08x", w->tcm_bytes / 1024u, DTV_CYW_BP_TCM_BASE);

	/* The sleep CSR: keep the chip awake (KSO), so that the backplane answers at once. */
	{
		uint8_t sleep = 0;

		if (sdio_read8(w, 1u, 0x1001fu, &sleep) != DTV_CYW43455_OK ||
		    ((sleep & 1u) == 0u &&
		     sdio_write8(w, 1u, 0x1001fu, (uint8_t)(sleep | 1u)) != DTV_CYW43455_OK)) {
			return DTV_CYW43455_EIO;
		}
	}
	if (bp_read32(w, w->cr4.wrapper + DTV_CYW_BP_IOCTL, &io) != DTV_CYW43455_OK ||
	    core_reset(w, w->cr4.wrapper, io & DTV_CYW_BP_IOCTL_CPU_HALT, DTV_CYW_BP_IOCTL_CPU_HALT,
		       DTV_CYW_BP_IOCTL_CPU_HALT) != DTV_CYW43455_OK) {
		logv(w, "CR4 could not be halted");
		return DTV_CYW43455_EIO;
	}
	for (unsigned i = 0; i < w->d11_count; i++) {
		if (w->d11[i].wrapper == 0u ||
		    core_disable(w, w->d11[i].wrapper,
				 DTV_CYW_BP_D11_PHY_RESET | DTV_CYW_BP_D11_PHY_CLOCK,
				 DTV_CYW_BP_D11_PHY_CLOCK) != DTV_CYW43455_OK) {
			logv(w, "D11%u reset failed", i);
			return DTV_CYW43455_EIO;
		}
	}
	logv(w, "CR4 halted, D11 in reset: the chip is identified");
	return DTV_CYW43455_OK;
}

/* ---- The NVRAM --------------------------------------------------------------------------------
 * The chip's boot ROM reads its NVRAM as "name=value" strings, each NUL-terminated, a double
 * NUL, padding to a word, and a last word holding the count of words and its complement
 * (M/cyw43455_nvram.hpp pack_nvram, M/tools/malum-wifi.c pack_nvram_txt).  The text we are
 * given is the Raspberry Pi single-board format: comments with #, blank lines, the
 * macaddr= line a placeholder that the board's address replaces.  Ordered calibration
 * entries (manfid, prodid, nocrc ...) keep their order.  A text that is not printable, a key
 * with a space, or one with no '=' is refused. */

/*
 * Packs the NVRAM text into out (at most DTV_CYW_NVRAM_PACKED_MAX bytes), the MAC in its
 * macaddr line.  Answers the packed size, or 0 when the text is refused or does not fit.
 */
static uint32_t nvram_pack(uint8_t *out, uint32_t cap, const uint8_t *input, uint32_t length,
			   const uint8_t mac[6])
{
	static const char key[] = "macaddr=";
	static const char hexdigits[] = "0123456789abcdef";
	uint32_t cursor = 0, used = 0;
	bool replaced = false;

	if (out == NULL || input == NULL || cap < 8u || cap > DTV_CYW_NVRAM_PACKED_MAX ||
	    length > DTV_CYW_NVRAM_PACKED_MAX) {
		return 0;
	}
	if ((mac[0] & 1u) != 0u || (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u) {
		return 0; /* multicast or all zeros: not an address */
	}
	while (cursor < length) {
		uint32_t start, end, equals;
		bool is_mac;

		while (cursor < length && (input[cursor] == ' ' || input[cursor] == '\t')) {
			cursor++;
		}
		start = cursor;
		while (cursor < length && input[cursor] != '\n' && input[cursor] != '\r' &&
		       input[cursor] != '#') {
			if (input[cursor] < ' ' || input[cursor] > '~') {
				return 0;
			}
			cursor++;
		}
		end = cursor;
		if (cursor < length &&
		    input[cursor] == '#') { /* a comment runs to the end of the line */
			while (cursor < length && input[cursor] != '\r' && input[cursor] != '\n') {
				cursor++;
			}
		}
		while (cursor < length && (input[cursor] == '\r' || input[cursor] == '\n')) {
			cursor++;
		}
		if (start == end) {
			continue; /* blank */
		}
		equals = start;
		while (equals < end && input[equals] != '=') {
			if (input[equals] == ' ') {
				return 0;
			}
			equals++;
		}
		if (equals == start || equals == end) {
			return 0; /* no key, or no '=' */
		}
		is_mac = equals - start == sizeof(key) - 2u;
		for (unsigned i = 0; is_mac && i < sizeof(key) - 1u; i++) {
			is_mac = input[start + i] == (uint8_t)key[i];
		}
		if (is_mac) {
			if (replaced || cap - used < sizeof(key) + 17u) {
				return 0;
			}
			for (unsigned i = 0; i < sizeof(key) - 1u; i++) {
				out[used++] = (uint8_t)key[i];
			}
			for (unsigned i = 0; i < 6u; i++) {
				if (i != 0u) {
					out[used++] = ':';
				}
				out[used++] = (uint8_t)hexdigits[mac[i] >> 4];
				out[used++] = (uint8_t)hexdigits[mac[i] & 15u];
			}
			replaced = true;
		} else {
			if (cap - used <= end - start) {
				return 0;
			}
			for (uint32_t i = start; i < end; i++) {
				out[used++] = input[i];
			}
		}
		out[used++] = 0;
	}
	{
		uint32_t aligned = (used + 4u) & ~3u; /* the end marker and its padding */
		uint32_t words;

		if (!replaced || aligned + 4u > cap) {
			return 0;
		}
		while (used < aligned) {
			out[used++] = 0;
		}
		words = aligned / 4u;
		store_le32(out + aligned, (~words << 16) | words);
		return aligned + 4u;
	}
}

/* ---- The download ------------------------------------------------------------------------------
 */

/* Writes a block to the TCM and reads it back: the two must be equal (M/cyw43455_firmware.cpp
 * write_verify).  scratch is the caller's chunk buffer: the second half is the readback. */
static bool tcm_write_verify(struct dtv_cyw43455 *w, uint32_t address, const uint8_t *data,
			     uint32_t bytes)
{
	uint8_t *readback = w->chunk + DTV_CYW_DL_CHUNK;

	if (bp_transfer(w, true, address, (uint8_t *)data, bytes) != DTV_CYW43455_OK ||
	    bp_transfer(w, false, address, readback, bytes) != DTV_CYW43455_OK ||
	    !same_bytes(data, readback, bytes)) {
		logv(w, "TCM write or readback failed (address=%08x bytes=%u)", address, bytes);
		return false;
	}
	return true;
}

/*
 * Back to high speed after DDR50 failed (M/cyw43455_firmware.cpp try_ddr50 leaves it with
 * leave_ddr50; docs/research/2026-12-28-pectin-and-malum.md): the command and data lines are
 * reset, the card and the host go to high speed at 50 MHz with the 1.8 V bit off -- what the
 * enumeration does (host_init) -- and a CCCR read proves that the card answers in that mode
 * again.  The reset is not only for a transfer that failed, which reset them already: the
 * fault may have been data that came back changed, with the lines left busy.
 *
 * A way back that fails is tried once more, after another reset: a card left in DDR50 with
 * its host in high speed would answer nothing.  Answers 0, or the error of the last try, and
 * then the mode is not known (w->bus_mode is 0).
 */
static int host_high_speed_again(struct dtv_cyw43455 *w)
{
	uint8_t speed = 0;
	int rc = DTV_CYW43455_OK;

	for (unsigned attempt = 0; attempt < 2u; attempt++) {
		host_lines_reset(w);
		rc = host_timing(w, DTV_CYW_MODE_HIGH, DTV_CYW_MODE_HIGH, false);
		if (rc == DTV_CYW43455_OK) {
			/* The CCCR answers once more, after the mode is in use: the first command
			 * of the upload is sent on the strength of this. */
			rc = sdio_read8(w, 0u, DTV_CYW_CCCR_BUS_SPEED, &speed) != DTV_CYW43455_OK
				 ? DTV_CYW43455_EIO
				 : DTV_CYW43455_OK;
		}
		if (rc == DTV_CYW43455_OK) {
			return rc;
		}
		w->bus_mode = 0u;
		if (attempt == 0u) {
			logv(w, "high speed could not be restored (%d): tried again", rc);
		}
	}
	return rc;
}

/*
 * One word of the test pattern, from its round and its place in the block (M/
 * cyw43455_firmware.cpp link_is_clean asks link_pattern for each; the arithmetic here is
 * ours).  Two kinds, by turns of four words: a hash of the place, so that neighbours differ,
 * and one bit set of the 32, then its complement, so that every line of the bus carries a 0
 * and a 1 whatever its place: a line stuck at a level, or shorted to its neighbour, cannot
 * pass both.  The round is in the hash: the same address is written differently each time it
 * comes again, so a word left from the round before is told from one just read.
 */
static uint32_t ddr50_pattern(uint32_t round, uint32_t word)
{
	uint32_t x, bit = (word >> 2) % 32u;

	if ((word & 3u) == 1u) {
		return 1u << bit;
	}
	if ((word & 3u) == 3u) {
		return ~(1u << bit);
	}
	x = (round + 1u) * 0x9e3779b9u ^ (word + 1u) * 0x85ebca6bu;
	x ^= x >> 15;
	x *= 0x2545f491u;
	x ^= x >> 13;
	return x;
}

/*
 * Moves the test patterns through the chip's RAM each way, in the mode the link is in: 32
 * blocks of DTV_CYW_DDR50_TEST bytes, written to the TCM and read back, every byte compared
 * (M/cyw43455_firmware.cpp link_is_clean).  The CR4 is halted and its firmware not loaded
 * yet, so the RAM is free.  The block is the first of the chunk buffer, the readback the
 * second: the upload's scratch is the same place, and is written after; its packed NVRAM,
 * the second 4 KiB, is not touched.  The size is a whole number of words, as every transfer
 * of ours is (M/: DDR50 refuses odd sizes).  Answers false at the first fault, said in a line.
 */
static bool ddr50_link_clean(struct dtv_cyw43455 *w)
{
	uint8_t *out = w->chunk;
	uint8_t *in = w->chunk + DTV_CYW_DDR50_TEST;
	uint32_t address = 0;

	for (uint32_t round = 0; round < DTV_CYW_DDR50_ROUNDS; round++) {
		for (uint32_t i = 0; i < DTV_CYW_DDR50_TEST / 4u; i++) {
			store_le32(out + 4u * i, ddr50_pattern(round, i));
		}
		address = DTV_CYW_BP_TCM_BASE + (round % 8u) * DTV_CYW_DDR50_TEST;
		if (bp_transfer(w, true, address, out, DTV_CYW_DDR50_TEST) != DTV_CYW43455_OK) {
			logv(w, "DDR50 link check: the write failed (round=%u address=%08x)", round,
			     address);
			return false;
		}
		/* The readback is marked first: a read that moved nothing must not compare equal
		 * to what the buffer held from the round before. */
		for (uint32_t i = 0; i < DTV_CYW_DDR50_TEST; i++) {
			in[i] = 0xa5u;
		}
		if (bp_transfer(w, false, address, in, DTV_CYW_DDR50_TEST) != DTV_CYW43455_OK) {
			logv(w, "DDR50 link check: the read failed (round=%u address=%08x)", round,
			     address);
			return false;
		}
		if (!same_bytes(out, in, DTV_CYW_DDR50_TEST)) {
			logv(w,
			     "DDR50 link check: the data came back changed (round=%u address=%08x)",
			     round, address);
			return false;
		}
	}
	return true;
}

/*
 * DDR50, the one faster mode the board allows (DTS bcm2712-rpi-5-b.dts: sd-uhs-ddr50), proved
 * before it is used (M/cyw43455_firmware.cpp try_ddr50, the order of Project Malum, MIT).
 * Called from the download with the CR4 halted and its RAM free, before the firmware goes
 * there: the link is put in DDR50, and 64 KiB of patterns are moved each way through the RAM.
 * The 1.8 V bit of HOSTCTL2 is tried at 0, then at 1: the board's I/O rail is fixed and no
 * CMD11 is sent.  At the first fault the command and data lines are reset, the link goes back
 * to high speed, and the other signalling is tried.
 *
 * It answers whether the upload that follows runs in DDR50, and leaves the link there when it
 * does.  Else the link is in high speed again, a CCCR read has said that it answers there,
 * and the chip is marked (w->ddr50_failed: not asked again until the machine restarts).
 * Should the way back itself fail twice, the link is in no known mode: the chip is marked,
 * and the upload goes on from where the link is, its read-back the judge of it.
 *
 * One line says the mode that is left, whatever happened:
 *   link: DDR50, 400 Mbit/s before overhead (I/O signalling 0|1)
 *   link: high speed (DDR50 not offered: WHO)        the card, the host, or both
 *   link: high speed (DDR50 failed: WHAT)            it was tried and refused
 * and, for a start that did not try:
 *   link: high speed (DDR50 off)                     dtvwifi_ddr=0
 *   link: high speed (DDR50 failed earlier in this boot)
 */
static bool ddr50_try(struct dtv_cyw43455 *w)
{
	const char *what;
	int rc;

	if (w->ddr50_failed) {
		logv(w, "link: high speed (DDR50 failed earlier in this boot)");
		return false;
	}
	if (!w->ddr50_asked) {
		logv(w, "link: high speed (DDR50 off)");
		return false;
	}
	if (!w->card_ddr50 || !w->host_ddr50) {
		logv(w, "link: high speed (DDR50 not offered: %s)",
		     !w->card_ddr50 && !w->host_ddr50 ? "the card and the host"
		     : !w->card_ddr50			     ? "the card"
						     : "the host");
		return false;
	}
	what = NULL;
	for (unsigned one_8_v = 0; one_8_v < 2u; one_8_v++) {
		rc = host_timing(w, DTV_CYW_MODE_DDR50, DTV_CYW_MODE_DDR50, one_8_v != 0u);
		if (rc != DTV_CYW43455_OK) {
			/* The card was written to: which mode it is in is not known.  The window
			 * of the backplane is dropped too: a command that did not go through
			 * may have been the one that moved it. */
			what = "the card took no DDR50";
			bp_invalidate(w);
		} else if (ddr50_link_clean(w)) {
			logv(w, "link: DDR50, 400 Mbit/s before overhead (I/O signalling %u)",
			     one_8_v);
			return true;
		} else {
			what = one_8_v == 0u ? "the patterns came back wrong"
					    : "the patterns came back wrong at 0 and 1";
		}
		rc = host_high_speed_again(w);
		if (rc != DTV_CYW43455_OK) {
			w->ddr50_failed = true;
			logv(w,
			     "link: high speed (DDR50 failed: %s; and the way back did not "
				"answer, %d)",
			     what, rc);
			return false;
		}
	}
	w->ddr50_failed = true;
	logv(w, "link: high speed (DDR50 failed: %s)", what);
	return false;
}

/*
 * The firmware at the base of the TCM and the packed NVRAM at its end (M/cyw43455_firmware.cpp
 * upload, L/brcmfmac_sdio.c brcmf_sdio_download_*), 4 KiB at a time and verified by readback.
 * The NVRAM is padded to a word, and the end-of-RAM token follows it without a gap: so the
 * code's last word is padded too, and the two must not meet.
 */
static int firmware_upload(struct dtv_cyw43455 *w, const uint8_t *binary, uint32_t binary_bytes,
			   const uint8_t *nvram_text, uint32_t nvram_text_bytes,
			   const uint8_t mac[6])
{
	uint8_t *scratch = w->chunk;
	uint8_t *packed = w->chunk + DTV_CYW_DL_CHUNK;
	uint32_t vars, code_end;
	int rc = DTV_CYW43455_OK;

	vars = nvram_pack(packed, DTV_CYW_DL_CHUNK, nvram_text, nvram_text_bytes, mac);
	code_end = (binary_bytes + 3u) & ~3u;
	if (vars == 0u || vars > w->tcm_bytes || code_end > w->tcm_bytes - vars) {
		logv(w, "NVRAM refused or image exceeds TCM (bin=%u packed=%u ram=%u)",
		     binary_bytes, vars, w->tcm_bytes);
		return DTV_CYW43455_EINVAL;
	}
	if (!tcm_write_verify(w, DTV_CYW_BP_TCM_BASE + w->tcm_bytes - vars, packed, vars)) {
		return DTV_CYW43455_EIO;
	}
	for (uint32_t offset = 0; offset < binary_bytes && rc == DTV_CYW43455_OK;
	     offset += DTV_CYW_DL_CHUNK) {
		uint32_t remaining = binary_bytes - offset;
		uint32_t part = remaining < DTV_CYW_DL_CHUNK ? remaining : DTV_CYW_DL_CHUNK;
		uint32_t padded = (part + 3u) & ~3u;

		copy(scratch, binary + offset, part);
		for (uint32_t i = part; i < padded; i++) {
			scratch[i] = 0;
		}
		if (!tcm_write_verify(w, DTV_CYW_BP_TCM_BASE + offset, scratch, padded)) {
			rc = DTV_CYW43455_EIO;
		}
	}
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	logv(w, "TCM written and verified: firmware %u bytes, NVRAM %u bytes at %08x", binary_bytes,
	     vars, DTV_CYW_BP_TCM_BASE + w->tcm_bytes - vars);
	return DTV_CYW43455_OK;
}

/*
 * The CLM blob, the regulatory data (M/cyw43455_firmware.cpp load_clm, L/common.c
 * brcmf_c_download): chunks of 400 bytes behind a 12-byte header (flags with the handler
 * version, the type, the length, no CRC), the first flagged BEGIN, the last END, each set as
 * the "clmload" iovar.  A refused chunk asks the firmware for "clmload_status".
 */
static int clm_load(struct dtv_cyw43455 *w, const uint8_t *clm, uint32_t clm_bytes);

/*
 * Releases the CR4 with the firmware's reset vector (M/cyw43455_firmware.cpp start_radio):
 * the SDIO core's interrupts are cleared, the vector (the first word of the firmware) goes to
 * address 0 of the backplane, is read back, and the CR4 is released running.  Then the HT
 * clock, the SDPCM version in the mailbox, F2 enabled with the 43455 watermarks, the host
 * interrupt mask.
 */
static int firmware_release(struct dtv_cyw43455 *w, const uint8_t *binary)
{
	uint32_t vector = load_le32(binary), readback = 0;
	uint8_t devctl = 0;

	if (bp_write32(w, w->sdio.base + DTV_CYW_SDREG_INT_STATUS, 0xffffffffu) !=
		DTV_CYW43455_OK ||
	    bp_write32(w, 0u, vector) != DTV_CYW43455_OK ||
	    bp_read32(w, 0u, &readback) != DTV_CYW43455_OK || readback != vector) {
		logv(w, "reset vector not taken (%08x)", vector);
		return DTV_CYW43455_EIO;
	}
	if (core_reset(w, w->cr4.wrapper, DTV_CYW_BP_IOCTL_CPU_HALT, 0u, 0u) != DTV_CYW43455_OK) {
		logv(w, "CR4 could not be released");
		return DTV_CYW43455_EIO;
	}
	logv(w, "CR4 released (reset vector %08x)", vector);
	if (chip_ht(w) != DTV_CYW43455_OK) {
		return DTV_CYW43455_ETIMEDOUT;
	}
	if (bp_write32(w, w->sdio.base + DTV_CYW_SDREG_TO_SB_DATA, DTV_CYW_SDPCM_VERSION << 16) !=
		DTV_CYW43455_OK ||
	    sdio_enable_function(w, 2u) != DTV_CYW43455_OK) {
		logv(w, "F2 could not be enabled");
		return DTV_CYW43455_EIO;
	}
	w->f2_enabled = true;
	if (bp_write32(w, w->sdio.base + DTV_CYW_SDREG_HOST_INT_MASK,
		       DTV_CYW_SDREG_INT_HOST_MASK) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	/* The 43455's own flow control: the F2 watermark and the busy control (M/wifi_bcm43455.cpp
	 * boot_firmware, L/brcmfmac_sdio.c firmware_callback). */
	if (sdio_write8(w, 1u, DTV_CYW_SB_WATERMARK, DTV_CYW_SB_F2_WATERMARK_43455) !=
		DTV_CYW43455_OK ||
	    sdio_read8(w, 1u, DTV_CYW_SB_DEVICE_CTL, &devctl) != DTV_CYW43455_OK ||
	    sdio_write8(w, 1u, DTV_CYW_SB_DEVICE_CTL,
			(uint8_t)(devctl | DTV_CYW_SB_DEVCTL_F2_WATERMARK_ENABLE)) !=
		DTV_CYW43455_OK ||
	    sdio_write8(w, 1u, DTV_CYW_SB_MESBUSY_CTRL, DTV_CYW_SB_MESBUSY_43455) !=
		DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	logv(w, "F2 ready (watermark %02x): waiting for the firmware's mailbox",
	     DTV_CYW_SB_F2_WATERMARK_43455);
	return DTV_CYW43455_OK;
}

/* ---- The link: SDPCM and BCDC ---------------------------------------------------------------
 * Every frame on F2 is an SDPCM frame: 12 bytes of header (the size and its complement, the
 * sequence number, the channel, the data offset) and a payload.  The control channel (0)
 * carries BCDC: 16 bytes (the ioctl, its length, the request id and the flags, the status)
 * and the data, an iovar being its NUL-terminated name then its value.  The event channel (1)
 * carries the firmware's events, the data channel (2) its BDC frames, the glom channel (3)
 * several frames in one (M/cyw43455_control.hpp, M/cyw43455_link.cpp).
 *
 * Credits: the receiver's header says the highest sequence number it will take (its credit
 * window); a sender goes only while its next sequence is inside that window, 2 at least in
 * brcmfmac's reading of a jump that is too large (M/cyw43455_link.cpp update_credits). */

struct sdpcm_header {
	uint16_t size; /* the whole frame, header included */
	uint8_t channel;
	uint8_t offset;	 /* where the payload starts, 12 at least */
	uint8_t credit;	 /* the receiver's highest acceptable sequence */
	uint8_t flow;	 /* the per-priority flow control */
	bool descriptor; /* a glom descriptor, on the glom channel */
};

static bool sdpcm_parse_header(const uint8_t *frame, uint32_t available, struct sdpcm_header *out,
			       uint32_t limit)
{
	uint32_t tag;
	uint16_t size, inverse;

	if (frame == NULL || available < DTV_CYW_SDPCM_HEADER) {
		return false;
	}
	tag = load_le32(frame);
	size = (uint16_t)tag;
	inverse = (uint16_t)(tag >> 16);
	if ((uint16_t)~size != inverse || size < DTV_CYW_SDPCM_HEADER || size > limit ||
	    frame[7] < DTV_CYW_SDPCM_HEADER || frame[7] > size) {
		return false;
	}
	out->size = size;
	out->channel = frame[5] & 15u;
	out->offset = frame[7];
	out->credit = frame[9];
	out->flow = frame[8];
	out->descriptor = (frame[5] & 0x80u) != 0u;
	return true;
}

/* How many bytes follow the first 64: the tail rounded to blocks when it is worth it, else to
 * words (M/cyw43455_control.hpp sdpcm_remaining). */
static uint32_t sdpcm_tail(uint32_t bytes, uint32_t capacity)
{
	uint32_t tail, padded;

	if (bytes <= DTV_CYW_SDPCM_FIRST_READ) {
		return 0u;
	}
	tail = bytes - DTV_CYW_SDPCM_FIRST_READ;
	padded = (tail + DTV_CYW_F2_BLOCK - 1u) & ~(DTV_CYW_F2_BLOCK - 1u);
	if (tail > DTV_CYW_F2_BLOCK && padded + DTV_CYW_SDPCM_FIRST_READ <= capacity) {
		return padded;
	}
	return (tail + 3u) & ~3u;
}

static void sdpcm_pack(uint8_t *frame, uint16_t size, uint8_t sequence, uint8_t channel)
{
	store_le16(frame, size);
	store_le16(frame + 2, (uint16_t)~size);
	for (unsigned i = 4; i < DTV_CYW_SDPCM_HEADER; i++) {
		frame[i] = 0;
	}
	frame[4] = sequence;
	frame[5] = channel;
	frame[7] = DTV_CYW_SDPCM_HEADER;
}

static void bcdc_pack(uint8_t *header, uint32_t command, uint32_t bytes, uint16_t id, bool set)
{
	store_le32(header, command);
	store_le32(header + 4, bytes);
	store_le32(header + 8, ((uint32_t)id << 16) | (set ? DTV_CYW_BCDC_SET : 0u));
	store_le32(header + 12, 0);
}

/* Whether a BCDC response is the one waited for and it succeeded (M/match_bcdc). */
static bool bcdc_match(const uint8_t *message, uint32_t length, uint32_t command, uint16_t id,
		       uint32_t *status)
{
	uint32_t flags;

	if (message == NULL || length < DTV_CYW_BCDC_HEADER || load_le32(message) != command) {
		return false;
	}
	flags = load_le32(message + 8);
	if ((flags >> 16) != id || (flags & DTV_CYW_BCDC_FLAGS_ERROR_MASK) != 0u) {
		return false;
	}
	*status = (flags & DTV_CYW_BCDC_ERROR) != 0u ? load_le32(message + 12) : 0u;
	return (flags & DTV_CYW_BCDC_ERROR) == 0u || *status != 0u;
}

/* The BDC header of a data or event frame: version 2, the priority, the interface, and the
 * data offset in words (M/cyw43455_scan.hpp parse_bdc). */
static bool bdc_parse(const uint8_t *frame, uint32_t length, const uint8_t **payload,
		      uint32_t *bytes, uint8_t *interface)
{
	uint32_t offset;

	if (frame == NULL || length < 4u || (frame[0] >> 4) != 2u) {
		return false;
	}
	offset = 4u + 4u * frame[3];
	if (offset > length || length - offset < 14u) {
		return false;
	}
	*payload = frame + offset;
	*bytes = length - offset;
	if (interface != NULL) {
		*interface = frame[2] & 15u;
	}
	return true;
}

/*
 * The card's interrupt status and mailbox (M/cyw43455_link.cpp poll): the SDIO core's status
 * is read, the bits of the host mask acknowledged, the frame indication remembered, and a
 * mailbox data read and acknowledged; the firmware says there it is ready (the version), or
 * that it halted.  It says that once, and to whatever command reads it: it is remembered, or each
 * command after that one would wait for an answer that does not come (P/cyw43455_link.cpp poll,
 * commit 0a64020).
 */
static int link_poll(struct dtv_cyw43455 *w, uint32_t *signals, uint32_t *mailbox)
{
	uint32_t ack;

	*mailbox = 0;
	if (w->gone) {
		return DTV_CYW43455_EIO;
	}
	if (bp_read32(w, w->sdio.base + DTV_CYW_SDREG_INT_STATUS, signals) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	ack = *signals & (DTV_CYW_SDREG_INT_HOST_MASK & ~(1u << 4)); /* flow control is read-only */
	if (ack != 0u &&
	    bp_write32(w, w->sdio.base + DTV_CYW_SDREG_INT_STATUS, ack) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	w->global_flow = (*signals & (1u << 4)) != 0u;
	w->drain = w->drain || (*signals & DTV_CYW_SDREG_INT_FRAME_IND) != 0u;
	if ((*signals & DTV_CYW_SDREG_INT_MAILBOX_IND) != 0u &&
	    (bp_read32(w, w->sdio.base + DTV_CYW_SDREG_TO_HOST_DATA, mailbox) != DTV_CYW43455_OK ||
	     bp_write32(w, w->sdio.base + DTV_CYW_SDREG_TO_SB_MAILBOX, DTV_CYW_SDREG_MAILBOX_ACK) !=
		 DTV_CYW43455_OK)) {
		return DTV_CYW43455_EIO;
	}
	if ((*mailbox & DTV_CYW_SDREG_MAILBOX_FWHALT) != 0u) {
		logv(w, "firmware halted (mailbox=%08x)", *mailbox);
		w->stats.firmware_halt++;
		w->gone = true;
		return DTV_CYW43455_EIO;
	}
	return DTV_CYW43455_OK;
}

/* Takes the receiver's credit and flow control from a header (M/update_credits). */
static void link_credits(struct dtv_cyw43455 *w, const struct sdpcm_header *header)
{
	uint8_t advance = (uint8_t)(header->credit - w->tx_sequence);

	w->tx_credit = advance > 0x40u ? (uint8_t)(w->tx_sequence + 2u) : header->credit;
	w->priority_flow = header->flow;
}

/* Whether n frames may still go out: as many credits left, and the chip not asking us to stop. */
static bool link_credit_for(const struct dtv_cyw43455 *w, uint8_t n)
{
	uint8_t credit = (uint8_t)(w->tx_credit - w->tx_sequence);

	return credit >= n && credit < 0x80u && !w->global_flow;
}

/* Whether a frame may go out: a credit left, and the chip not asking us to stop. */
static bool link_may_send(const struct dtv_cyw43455 *w)
{
	return link_credit_for(w, 1u);
}

/* The station's, defined below: what the receive path keeps for it, and its lock. */
static bool station_is_eapol(const uint8_t *frame, uint32_t len);
static void station_keep_eapol(struct dtv_cyw43455 *w, const uint8_t *frame, uint32_t len);
static void station_keep_event(struct dtv_cyw43455 *w, uint32_t type, uint32_t status,
			       uint32_t reason, uint16_t flags, const uint8_t *peer);
static void station_lock(const struct dtv_cyw43455 *w);
static void station_unlock(const struct dtv_cyw43455 *w);
static bool station_linked(const struct dtv_cyw43455 *w);
static void station_service(struct dtv_cyw43455 *w);
static void station_end(struct dtv_cyw43455 *w, enum dtv_cyw43455_refusal refusal, bool again);

/* A BDC data frame of the data channel.  An EAPOL frame is the station's, never the caller's.
 * Any other goes to the ring that dtv_cyw43455_receive_data empties, and only when the port is
 * open: before the keys are set, or in no network, it is dropped and counted.  The frame is
 * copied out of the receive scratch at once: the next read uses it again.  A full ring drops the
 * frame and counts it. */
static void link_data(struct dtv_cyw43455 *w, const uint8_t *body, uint32_t bytes)
{
	const uint8_t *ethernet;
	uint32_t count;
	uint8_t interface, next;

	if (!bdc_parse(body, bytes, &ethernet, &count, &interface) || interface != 0u ||
	    count > DTV_CYW_DATA_MAX) {
		logv(w, "invalid BDC data frame (%u bytes)", bytes);
		return;
	}
	w->stats.rx_data++;
	if (station_is_eapol(ethernet, count)) {
		station_keep_eapol(w, ethernet, count);
		return;
	}
	if (!w->associated) {
		w->data_blocked_rx++;
		return;
	}
	next = (uint8_t)((w->data_tail + 1u) % DTV_CYW_DATA_SLOTS);
	if (next == w->data_head) {
		w->stats.data_dropped++;
		return;
	}
	copy(w->data + (uint32_t)w->data_tail * DTV_CYW_DATA_MAX, ethernet, count);
	w->data_len[w->data_tail] = (uint16_t)count;
	w->data_tail = next;
}

static void scan_event(struct dtv_cyw43455 *w, const uint8_t *payload, uint32_t bytes,
		       uint32_t status);

/* One firmware event (M/cyw43455_link.cpp receive_event, M/cyw43455_scan.hpp
 * parse_firmware_event): Ethernet, the Broadcom header, then the event message in network
 * order: version, flags, type, status, reason, auth type, data length, the address, the
 * interface name and indices.  Only the primary interface is ours. */
static void link_event(struct dtv_cyw43455 *w, const uint8_t *body, uint32_t bytes)
{
	const uint8_t *ethernet, *m;
	uint32_t count, data_bytes;
	uint8_t interface;

	if (!bdc_parse(body, bytes, &ethernet, &count, &interface) || interface != 0u) {
		return;
	}
	if (count < DTV_CYW_EVENT_HEADER || net_u16(ethernet + 12) != DTV_CYW_EVENT_ETHERTYPE ||
	    net_u16(ethernet + 14) != DTV_CYW_EVENT_SUBTYPE_VENDOR || ethernet[19] != 0u ||
	    ethernet[20] != 0x10u || ethernet[21] != 0x18u || net_u16(ethernet + 22) != 1u) {
		logv(w, "malformed firmware event (%u bytes)", count);
		return;
	}
	m = ethernet + 24u;
	data_bytes = net_u32(m + 20);
	if (data_bytes > count - DTV_CYW_EVENT_HEADER) {
		return;
	}
	w->stats.rx_events++;
	{
		uint32_t type = net_u32(m + 4), status = net_u32(m + 8);
		uint16_t eflags = net_u16(m + 2);
		uint8_t event_interface = m[46], bsscfg = m[47];

		if (event_interface != 0u || bsscfg != 0u) {
			return;
		}
		if (type != DTV_CYW_EVENT_ESCAN_RESULT) {
			/* The station's events (SET_SSID, AUTH, ASSOC, LINK, DEAUTH, DISASSOC) go
			 * to the station; AUTH and ASSOC log which join step failed (Project
			 * Malum, commit 85ae010, MIT).  The rest is logged once per decade. */
			switch (type) {
			case DTV_CYW_EVENT_SET_SSID:
			case DTV_CYW_EVENT_AUTH:
			case DTV_CYW_EVENT_ASSOC:
			case DTV_CYW_EVENT_LINK:
			case DTV_CYW_EVENT_DEAUTH:
			case DTV_CYW_EVENT_DEAUTH_IND:
			case DTV_CYW_EVENT_DISASSOC_IND:
				station_keep_event(w, type, status, net_u32(m + 12), eflags,
						   m + 24); /* the peer's address */
				return;
			case DTV_CYW_EVENT_PSK_SUP:
				if (w->sae) { /* else our supplicant is the one that counts */
					station_keep_event(w, type, status, net_u32(m + 12), eflags,
							   m + 24);
					return;
				}
				break;
			default:
				break;
			}
			w->stats.rx_events_other++;
			if (log_nth(w->stats.rx_events_other)) {
				logv(w, "firmware event type=%u status=%u reason=%u flags=%04x",
				     type, status, net_u32(m + 12), eflags);
			}
			return;
		}
		scan_event(w, ethernet + DTV_CYW_EVENT_HEADER, data_bytes, status);
	}
}

/* ---- The scan ---------------------------------------------------------------------------------
 */

/* Whether a list of information elements is well formed: every element has its length inside
 * the list (M/cyw43455_scan.hpp valid_ies). */
static bool ies_valid(const uint8_t *ies, uint32_t count)
{
	while (count != 0u) {
		uint32_t next;

		if (count < 2u) {
			return false;
		}
		next = 2u + (uint32_t)ies[1];
		if (next > count) {
			return false;
		}
		ies += next;
		count -= next;
	}
	return true;
}

/* The first information element of an id in a list, or NULL. */
static const uint8_t *ie_find(const uint8_t *ies, uint32_t count, uint8_t id, uint32_t *length)
{
	*length = 0;
	while (count >= 2u) {
		uint32_t next = 2u + (uint32_t)ies[1];

		if (next > count) {
			return NULL;
		}
		if (ies[0] == id) {
			*length = (uint32_t)ies[1];
			return ies + 2;
		}
		ies += next;
		count -= next;
	}
	return NULL;
}

/*
 * The place in the table of a network that a scan heard: its own, or a free one, or NULL when
 * there is none.  When macOS drives the station its scans alone fill the table, for as long as the
 * driver runs: a full one gives the place of the network heard the longest ago, but never that of
 * the one in use.  Called under the lock.
 */
static struct dtv_cyw43455_bss *scan_slot(struct dtv_cyw43455 *w, const uint8_t bssid[6])
{
	uint32_t slot, oldest = DTV_CYW_BSS_MAX, age = 0;

	for (slot = 0; slot < w->bss_count; slot++) {
		if (same_bytes(w->bss[slot].bssid, bssid, 6)) {
			break;
		}
		if (w->bss_records - w->bss_seen[slot] >= age &&
		    !(station_linked(w) && same_bytes(w->bss[slot].bssid, w->join_bssid, 6))) {
			age = w->bss_records - w->bss_seen[slot];
			oldest = slot;
		}
	}
	if (slot >= DTV_CYW_BSS_MAX) {
		slot = w->managed ? oldest : DTV_CYW_BSS_MAX;
		if (slot >= DTV_CYW_BSS_MAX) {
			return NULL;
		}
	} else if (slot == w->bss_count) {
		w->bss_count++;
	}
	w->bss_seen[slot] = ++w->bss_records;
	return &w->bss[slot];
}

/* Whether a network hides its name: its beacons have none, or zeros in its place
 * (P/cyw43455_station.hpp hidden_ssid, commit 7b9528a). */
static bool name_hidden(const uint8_t *ssid, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		if (ssid[i] != 0u) {
			return false;
		}
	}
	return true;
}

/* Gives the caller the whole record, which was checked (P/cyw43455_scan.hpp parse_bss_info: the
 * noise is a signed byte, the SNR at 124 and the flags at 96), with the name that is known.  Under
 * no lock. */
static void scan_heard(const struct dtv_cyw43455 *w, const uint8_t *record, const uint8_t *ssid,
		       uint8_t ssid_len)
{
	struct dtv_cyw43455_heard bss;

	if (w->ops->heard == NULL) {
		return;
	}
	copy(bss.bssid, record + 8, 6);
	bss.ssid_len = ssid_len;
	bss.ssid = ssid;
	bss.chanspec = load_le16(record + 72);
	bss.control_channel = record[88];
	bss.flags = record[96];
	bss.rssi = (int16_t)load_le16(record + 78);
	bss.noise = (int8_t)record[80];
	bss.snr = (int16_t)load_le16(record + 124);
	bss.beacon_interval = load_le16(record + 14);
	bss.capability = load_le16(record + 16);
	bss.ies = record + load_le16(record + 116);
	bss.ies_len = load_le32(record + 120);
	w->ops->heard(w->ctx, &bss);
}

/*
 * One BSS record of an escan result (M/cyw43455_scan.hpp parse_bss_info; the layout is
 * struct brcmf_bss_info_le, L/fwil_types.h): version and length, the BSSID, the beacon
 * period and the capability, the SSID's length and 32 bytes, the rate set, the chanspec, the
 * RSSI, the control channel, then the information elements' offset and length.  The record
 * enters the scan table, keyed by its BSS.  The network's name is not logged: its length is.
 *
 * A network that hides its name says it when it is asked by it, and not in its beacons: one of
 * them heard after that answer, in the same scan, does not take the name back.
 */
static bool scan_record(struct dtv_cyw43455 *w, const uint8_t *record, uint32_t count)
{
	uint32_t bss_size, ie_offset, ie_size, length;
	const uint8_t *ie;
	struct dtv_cyw43455_bss *entry;
	bool named;

	if (record == NULL || count < DTV_CYW_BSS_INFO_MIN) {
		return false;
	}
	bss_size = load_le32(record + 4);
	if (load_le32(record) != 109u || bss_size < DTV_CYW_BSS_INFO_MIN || bss_size > count ||
	    record[18] > DTV_CYW_BSS_SSID_MAX || load_le32(record + 52) > 16u) {
		return false;
	}
	ie_offset = load_le16(record + 116);
	ie_size = load_le32(record + 120);
	if (ie_offset > bss_size || ie_size > bss_size - ie_offset ||
	    (ie_size != 0u && ie_offset < DTV_CYW_BSS_INFO_MIN) ||
	    !ies_valid(record + ie_offset, ie_size)) {
		return false;
	}
	/* The entry: an existing one with this BSSID, or a free one.  Under the lock from here on:
	 * another thread may be reading the table. */
	station_lock(w);
	entry = scan_slot(w, record + 8);
	if (entry == NULL) {
		station_unlock(w);
		scan_heard(w, record, record + 19, record[18]);
		return false; /* the table is full: the result is counted as refused */
	}
	named = entry->seen_scan == w->scan_generation && same_bytes(entry->bssid, record + 8, 6) &&
		!name_hidden(entry->ssid, entry->ssid_len) && name_hidden(record + 19, record[18]);
	copy(entry->bssid, record + 8, 6);
	/* The SSID's bytes (record + 19, record[18] of them) are kept for the station to match
	 * a join against; they are never logged: only the length is. */
	if (!named) {
		entry->ssid_len = record[18];
		zero(entry->ssid, sizeof(entry->ssid));
		copy(entry->ssid, record + 19, entry->ssid_len);
	}
	entry->capability = load_le16(record + 16);
	entry->beacon_interval = load_le16(record + 14);
	entry->rssi = (int16_t)load_le16(record + 78);
	entry->channel = record[88];
	entry->band_5g = (load_le16(record + 72) & (1u << 15)) != 0u;
	if (entry->channel == 0u) {
		entry->channel = (uint8_t)(load_le16(record + 72) & 0xffu);
	}
	entry->security = 0u;
	if ((entry->capability & 0x0010u) != 0u) {
		entry->security |= 1u; /* privacy */
	}
	/* The RSN element is kept whole for the supplicant: the M3 check compares the
	 * association's element with the beacon's (the downgrade rule). */
	entry->rsn_ie_len = 0;
	ie = ie_find(record + ie_offset, ie_size, DTV_CYW_IE_RSN, &length);
	if (ie != NULL) {
		entry->security |= 4u;
		if (length + 2u <= sizeof(entry->rsn_ie)) {
			/* ie_find answers the body; the element with its id and length is
			 * what the supplicant arms with and M2 carries. */
			entry->rsn_ie[0] = DTV_CYW_IE_RSN;
			entry->rsn_ie[1] = (uint8_t)length;
			copy(entry->rsn_ie + 2, ie, length);
			entry->rsn_ie_len = (uint16_t)(length + 2u);
		}
	}
	/* The WPA IE is vendor specific with the WPA OUI 00:50:f2 and the type 1. */
	ie = ie_find(record + ie_offset, ie_size, DTV_CYW_IE_WPA, &length);
	if (ie != NULL && length >= 4u && ie[0] == 0x00u && ie[1] == 0x50u && ie[2] == 0xf2u &&
	    ie[3] == 0x01u) {
		entry->security |= 2u;
	}
	entry->seen_scan = w->scan_generation;
	station_unlock(w);
	w->scan_reports++;
	scan_heard(w, record, entry->ssid, entry->ssid_len); /* this thread alone writes them */
	return true;
}

/*
 * An ESCAN_RESULT event (M/cyw43455_link.cpp receive_event): status PARTIAL (8) carries one
 * BSS, behind a 12-byte header whose sync id must be ours and whose count is 1; any other
 * status ends the scan with that status.  The sync id is checked when the payload has one.
 */
static void scan_event(struct dtv_cyw43455 *w, const uint8_t *payload, uint32_t bytes,
		       uint32_t status)
{
	const uint8_t *bss;
	uint32_t length;

	if (!w->scan_pending) {
		return;
	}
	if (bytes >= 12u && load_le16(payload + 8) != w->scan_id) {
		return; /* another scan's result */
	}
	if (status != DTV_CYW_EVENT_STATUS_PARTIAL) {
		w->scan_status = status;
		w->scan_pending = false;
		w->scan_ended = true;
		return;
	}
	if (bytes < 12u) {
		w->stats.scan_invalid++;
		return;
	}
	length = load_le32(payload);
	bss = payload + 12u;
	if (length < 20u || length > bytes || load_le32(bss + 4) != length - 12u ||
	    !scan_record(w, bss, length - 12u)) {
		w->stats.scan_invalid++;
		return;
	}
}

/*
 * A glommed superframe (M/cyw43455_link.cpp receive_glom, M/cyw43455_control.hpp
 * parse_sdpcm_glom_descriptor, validate_sdpcm_glom): the glom channel's frame carries a
 * descriptor, two bytes per subframe (its length), then the subframes follow in the TCM's
 * frame buffer, rounded to blocks.  Each subframe is an SDPCM frame of the event or data
 * channel.  Anything that does not check is refused and counted.
 */
static int receive_glom(struct dtv_cyw43455 *w, const uint8_t *descriptor, uint32_t count)
{
	uint16_t segments[DTV_CYW_SDPCM_GLOM_FRAMES];
	uint32_t glom_count = 0, glom_bytes = 0, offset;
	struct sdpcm_header outer;
	uint32_t read;

	if (descriptor == NULL || count == 0u || (count & 1u) != 0u ||
	    count > 2u * DTV_CYW_SDPCM_GLOM_FRAMES) {
		w->stats.bad_glom++;
		return DTV_CYW43455_OK;
	}
	for (uint32_t i = 0; i < count; i += 2u) {
		uint32_t length = (uint32_t)descriptor[i] | ((uint32_t)descriptor[i + 1] << 8);

		if (length < (i != 0u ? DTV_CYW_SDPCM_HEADER : 2u * DTV_CYW_SDPCM_HEADER) ||
		    length > DTV_CYW_SDPCM_RX_MAX || length > DTV_CYW_SDPCM_GLOM_MAX - glom_bytes) {
			w->stats.bad_glom++;
			return DTV_CYW43455_OK;
		}
		segments[glom_count++] = (uint16_t)length;
		glom_bytes += length;
	}
	read = round_block(glom_bytes);
	if (f2_fifo(w, false, w->glom, read) != DTV_CYW43455_OK) {
		w->stats.truncated++;
		return DTV_CYW43455_EIO;
	}
	if (glom_count == 0u ||
	    !sdpcm_parse_header(w->glom, glom_bytes, &outer, DTV_CYW_SDPCM_GLOM_MAX) ||
	    outer.channel != DTV_CYW_SDPCM_CHANNEL_GLOM || outer.descriptor ||
	    round_block(outer.size) != read ||
	    outer.offset > (uint32_t)segments[0] - DTV_CYW_SDPCM_HEADER) {
		w->stats.bad_glom++;
		return DTV_CYW43455_OK;
	}
	link_credits(w, &outer);
	offset = outer.offset;
	for (uint32_t index = 0; index < glom_count; index++) {
		uint32_t segment = segments[index] - (index != 0u ? 0u : outer.offset);
		struct sdpcm_header frame;

		if (!sdpcm_parse_header(w->glom + offset, segment, &frame, DTV_CYW_SDPCM_RX_MAX) ||
		    frame.size > segment || frame.descriptor ||
		    (frame.channel != DTV_CYW_SDPCM_CHANNEL_EVENT &&
		     frame.channel != DTV_CYW_SDPCM_CHANNEL_DATA) ||
		    offset + frame.size > outer.size) {
			w->stats.bad_glom++;
			return DTV_CYW43455_OK;
		}
		{
			const uint8_t *body = w->glom + offset + frame.offset;
			uint32_t bytes = frame.size - frame.offset;

			if (frame.channel == DTV_CYW_SDPCM_CHANNEL_EVENT) {
				link_event(w, body, bytes);
			} else {
				link_data(w, body, bytes);
			}
		}
		offset += segment;
	}
	return DTV_CYW43455_OK;
}

#define RX_REFUSED 1 /* a frame the core refused: not an errno, and not the card's fault */

static int receive(struct dtv_cyw43455 *w, struct sdpcm_header *header);

/* Where the payload of a frame goes by its channel. */
static void dispatch(struct dtv_cyw43455 *w, const uint8_t *body, uint32_t bytes, uint8_t channel)
{
	if (channel == DTV_CYW_SDPCM_CHANNEL_EVENT) {
		link_event(w, body, bytes);
	} else if (channel == DTV_CYW_SDPCM_CHANNEL_DATA) {
		link_data(w, body, bytes);
	}
}

/*
 * One frame from F2 (M/cyw43455_link.cpp receive): 64 bytes are read first; all zeros means
 * the card has nothing more.  The header is checked (size and complement, data offset), the
 * tail follows when there is one, and the frame goes to its channel.  A header that does not
 * check is a frame to terminate: the read is abandoned with SFC_RF_TERM and the count kept.
 */
static int receive(struct dtv_cyw43455 *w, struct sdpcm_header *header)
{
	uint32_t limit, tail;

	if (f2_fifo(w, false, w->rx, DTV_CYW_SDPCM_FIRST_READ) != DTV_CYW43455_OK) {
		w->stats.truncated++;
		(void)sdio_write8(w, 1u, DTV_CYW_SB_FRAME_CTRL, DTV_CYW_SB_FRAMECTRL_RF_TERM);
		return DTV_CYW43455_EIO;
	}
	header->size = 0;
	header->channel = 0;
	header->offset = 0;
	header->credit = 0;
	header->flow = 0;
	header->descriptor = false;
	if (load_le32(w->rx) == 0u) {
		return DTV_CYW43455_OK; /* empty: nothing more to read */
	}
	limit = (w->rx[5] & 15u) == DTV_CYW_SDPCM_CHANNEL_CONTROL
		    ? DTV_CYW_SDPCM_FIRST_READ +
			  round_block(DTV_CYW_SDPCM_HEADER + DTV_CYW_BCDC_HEADER +
				      DTV_CYW_CONTROL_PAYLOAD_MAX - DTV_CYW_SDPCM_FIRST_READ)
		    : DTV_CYW_SDPCM_RX_MAX;
	if (!sdpcm_parse_header(w->rx, DTV_CYW_SDPCM_FIRST_READ, header, limit) ||
	    header->channel > DTV_CYW_SDPCM_CHANNEL_GLOM ||
	    (header->channel == DTV_CYW_SDPCM_CHANNEL_GLOM && !header->descriptor)) {
		w->stats.bad_header++;
		if (log_nth(w->stats.bad_header)) {
			logv(w, "bad SDPCM header (tag=%08x sw=%08x)", load_le32(w->rx),
			     load_le32(w->rx + 4));
		}
		(void)sdio_write8(w, 1u, DTV_CYW_SB_FRAME_CTRL, DTV_CYW_SB_FRAMECTRL_RF_TERM);
		return RX_REFUSED; /* the card is fine: the frame is not */
	}
	tail = sdpcm_tail(header->size, limit);
	if (tail != 0u &&
	    f2_fifo(w, false, w->rx + DTV_CYW_SDPCM_FIRST_READ, tail) != DTV_CYW43455_OK) {
		w->stats.truncated++;
		(void)sdio_write8(w, 1u, DTV_CYW_SB_FRAME_CTRL, DTV_CYW_SB_FRAMECTRL_RF_TERM);
		return DTV_CYW43455_EIO;
	}
	w->stats.rx_frames++;
	w->stats.rx_bytes += header->size;
	w->last_rx_sequence = w->rx[4];
	link_credits(w, header);
	if (header->channel == DTV_CYW_SDPCM_CHANNEL_GLOM) {
		return receive_glom(w, w->rx + DTV_CYW_SDPCM_HEADER,
				    header->size - DTV_CYW_SDPCM_HEADER);
	}
	dispatch(w, w->rx + header->offset, header->size - header->offset, header->channel);
	return DTV_CYW43455_OK;
}

/*
 * Drains what the card has, at most 32 frames a pass.  A frame that does not check is
 * terminated, counted and logged once a decade (receive does it): the card is left clean and
 * the pass goes on, as brcmfmac's rxfail does -- one bad frame does not end the driver, nor
 * leaves the good ones behind it, whose interrupt was acknowledged already.  32 bad ones do end
 * the pass.  What ends the driver is the card gone: a command that fails (EIO), which receive
 * tells apart.  A full ring ends the pass too, w->drain still set: the caller empties it and the
 * next pass comes at once.
 */
static int drain(struct dtv_cyw43455 *w)
{
	unsigned refused = 0;

	for (unsigned n = 0;
	     n < 32u && w->drain && (w->data_tail + 1u) % DTV_CYW_DATA_SLOTS != w->data_head; n++) {
		struct sdpcm_header header;
		int rc = receive(w, &header);

		if (rc == RX_REFUSED) {
			w->drain = ++refused < 32u;
			continue;
		}
		if (rc != DTV_CYW43455_OK) {
			w->drain = false;
			return rc; /* a command failed: the card is gone */
		}
		w->drain = header.size != 0u;
	}
	return DTV_CYW43455_OK;
}

/* Whether a command that failed is logged: always, but for the readings of the link's level, which
 * come every few seconds: those once a decade. */
static bool exchange_logs(struct dtv_cyw43455 *w)
{
	return !w->levels_reading || log_nth(++w->levels_failed);
}

/*
 * One ioctl or iovar exchange (M/cyw43455_link.cpp exchange): the request goes out on the
 * control channel when a credit allows, then the frames that come are read until the response
 * with our request id is there.  An iovar is "name\0" then the value: for a set the value
 * follows the name in the request, for a get the request carries the name and the buffer
 * size, and the response's data is copied back.  limit_us is the most the answer may take.
 * Returns 0, or EIO when the firmware refused (its status is kept in w->firmware_status), or
 * ETIMEDOUT.
 */
static int exchange_within(struct dtv_cyw43455 *w, uint32_t command, bool set, const char *name,
			   uint8_t *data, uint32_t bytes, bool allow_short, const uint8_t *selector,
			   uint32_t selector_bytes, uint32_t *read_bytes, uint32_t limit_us)
{
	uint32_t payload_offset = DTV_CYW_SDPCM_HEADER + DTV_CYW_BCDC_HEADER;
	uint32_t name_bytes = 0, size, padded, copied;
	uint64_t start;
	uint32_t polls;
	const char *label = name != NULL ? name : "ioctl";
	uint16_t request = ++w->request;
	bool sent = false;

	if (name != NULL) {
		while (name[name_bytes] != '\0') {
			name_bytes++;
			if (name_bytes > DTV_CYW_CONTROL_PAYLOAD_MAX) {
				return DTV_CYW43455_EINVAL;
			}
		}
		name_bytes++; /* the NUL */
	}
	if (bytes > DTV_CYW_CONTROL_PAYLOAD_MAX ||
	    name_bytes > DTV_CYW_CONTROL_PAYLOAD_MAX - bytes || selector_bytes > bytes) {
		return DTV_CYW43455_EINVAL;
	}
	w->firmware_status = 0;
	start = now_us(w);
	polls = limit_us / 1000u + 1u;
	for (uint32_t i = 0;; i++) {
		uint32_t signals = 0, mailbox = 0;

		if (link_poll(w, &signals, &mailbox) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if (w->drain) {
			struct sdpcm_header rx;
			int got = receive(w, &rx);

			if (got != DTV_CYW43455_OK && got != RX_REFUSED) {
				logv(w, "the card failed a read while waiting for %s", label);
				return got;
			}
			/* behind a bad frame the response may wait: it is read on */
			w->drain = got == RX_REFUSED || rx.size != 0u;
			if (got == DTV_CYW43455_OK && w->drain &&
			    rx.channel == DTV_CYW_SDPCM_CHANNEL_CONTROL && sent) {
				uint32_t available = rx.size - rx.offset;
				const uint8_t *bcdc = w->rx + rx.offset;

				if (!bcdc_match(bcdc, available, command, request,
						&w->firmware_status) ||
				    w->firmware_status != 0u) {
					if (exchange_logs(w)) {
						logv(w,
						     "the firmware refused %s (cmd=%u id=%u "
						     "status=%08x)",
						     label, command, request, w->firmware_status);
					}
					return DTV_CYW43455_EIO;
				}
				if (!set) {
					uint32_t body = available - DTV_CYW_BCDC_HEADER;

					if (body == 0u || (body < bytes && !allow_short)) {
						return DTV_CYW43455_EIO;
					}
					copied = body < bytes ? body : bytes;
					copy(data, bcdc + DTV_CYW_BCDC_HEADER, copied);
					if (body < bytes) {
						data[body] = 0;
					}
					if (read_bytes != NULL) {
						*read_bytes = copied;
					}
				}
				return DTV_CYW43455_OK;
			}
		}
		if (!sent && link_may_send(w)) {
			size = payload_offset + name_bytes + bytes;
			padded = frame_padded(size);
			if (padded > DTV_CYW_BUF_TX) {
				return DTV_CYW43455_EINVAL;
			}
			zero(w->tx, padded);
			sdpcm_pack(w->tx, (uint16_t)size, w->tx_sequence,
				   DTV_CYW_SDPCM_CHANNEL_CONTROL);
			bcdc_pack(w->tx + DTV_CYW_SDPCM_HEADER, command, name_bytes + bytes,
				  request, set);
			if (name_bytes != 0u) {
				copy(w->tx + payload_offset, (const uint8_t *)name, name_bytes);
			}
			if (set && bytes != 0u) {
				copy(w->tx + payload_offset + name_bytes, data, bytes);
			}
			if (!set && selector_bytes != 0u) {
				copy(w->tx + payload_offset + name_bytes, selector, selector_bytes);
			}
			if (f2_fifo(w, true, w->tx, padded) != DTV_CYW43455_OK) {
				w->stats.io_errors++;
				return DTV_CYW43455_EIO;
			}
			w->stats.tx_frames++;
			w->stats.tx_bytes += size;
			w->tx_sequence++;
			sent = true;
		}
		if (!w->drain) {
			delay_us(w, 1000u);
		}
		if (i >= polls || now_us(w) - start >= limit_us) {
			if (exchange_logs(w)) {
				logv(w, "no answer to %s (cmd=%u id=%u sent=%u)", label, command,
				     request, sent ? 1u : 0u);
			}
			return DTV_CYW43455_ETIMEDOUT;
		}
	}
}

/* The same, under the bound of every exchange. */
static int exchange(struct dtv_cyw43455 *w, uint32_t command, bool set, const char *name,
		    uint8_t *data, uint32_t bytes, bool allow_short, const uint8_t *selector,
		    uint32_t selector_bytes, uint32_t *read_bytes)
{
	return exchange_within(w, command, set, name, data, bytes, allow_short, selector,
			       selector_bytes, read_bytes, DTV_CYW_EXCHANGE_US);
}

static int iovar(struct dtv_cyw43455 *w, uint32_t command, const char *name, uint8_t *data,
		 uint32_t bytes, bool allow_short)
{
	return exchange(w, command, command == DTV_CYW_WLC_SET_VAR, name, data, bytes, allow_short,
			NULL, 0u, NULL);
}

static int iovar_u32(struct dtv_cyw43455 *w, const char *name, uint32_t value)
{
	uint8_t payload[4];

	store_le32(payload, value);
	return iovar(w, DTV_CYW_WLC_SET_VAR, name, payload, sizeof(payload), false);
}

/*
 * The CLM blob: chunks of 400 bytes behind the 12-byte header, each the "clmload" iovar.  A
 * refused chunk asks for "clmload_status" and is logged.
 */
static int clm_load(struct dtv_cyw43455 *w, const uint8_t *clm, uint32_t clm_bytes)
{
	uint8_t *buffer = w->chunk; /* the header and a chunk */
	uint32_t status;

	for (uint32_t position = 0; position < clm_bytes; position += DTV_CYW_CLM_CHUNK) {
		uint32_t remaining = clm_bytes - position;
		uint32_t size = remaining < DTV_CYW_CLM_CHUNK ? remaining : DTV_CYW_CLM_CHUNK;

		/* The flags: the handler version in 15:12, BEGIN on the first chunk, END on the
		 * last. */
		store_le16(buffer,
			   (uint16_t)((DTV_CYW_CLM_HANDLER_VER << DTV_CYW_CLM_FLAG_VER_SHIFT) |
				      (position == 0u ? DTV_CYW_CLM_FLAG_BEGIN : 0u) |
				      (size == remaining ? DTV_CYW_CLM_FLAG_END : 0u)));
		store_le16(buffer + 2, DTV_CYW_CLM_TYPE_CLM);
		store_le32(buffer + 4, size);
		store_le32(buffer + 8, 0); /* no CRC: handler version 1 does not require one */
		copy(buffer + DTV_CYW_CLM_HEADER, clm + position, size);
		if (iovar(w, DTV_CYW_WLC_SET_VAR, "clmload", buffer, size + DTV_CYW_CLM_HEADER,
			  false) != DTV_CYW43455_OK) {
			uint8_t status_bytes[4] = {0, 0, 0, 0};

			status = 0;
			if (iovar(w, DTV_CYW_WLC_GET_VAR, "clmload_status", status_bytes,
				  sizeof(status_bytes), false) == DTV_CYW43455_OK) {
				status = load_le32(status_bytes);
			}
			logv(w, "CLM refused at %u (status=%u)", position, status);
			return DTV_CYW43455_EIO;
		}
	}
	logv(w, "CLM loaded (%u bytes)", clm_bytes);
	return DTV_CYW43455_OK;
}

/*
 * The host's half of the card interrupt (M/wifi_sdio_bcm2712.cpp enable_dat1, first Pectin's).
 * Two enables, and both are needed: the status enable makes the host sample DAT1 and latch the
 * bit, the signal enable puts the latched bit on the host's interrupt line, GIC SPI 274
 * (L/sdhci.c sdhci_enable_sdio_irq_nolock writes both).  The bit is not cleared by a write to the
 * status: dropping its status enable does it, so off then on is what takes one interrupt and
 * waits for the next.  Commands stay polled: no other signal is enabled.
 */
static void host_card_irq(const struct dtv_cyw43455 *w, bool on)
{
	uint32_t status = rd32(w, w->host, DTV_CYW_SDHCI_INTSTATEN) & ~DTV_CYW_SDHCI_INT_CARD_INT;

	if (on) {
		wr32(w, w->host, DTV_CYW_SDHCI_INTSTATEN, status | DTV_CYW_SDHCI_INT_CARD_INT);
		wr32(w, w->host, DTV_CYW_SDHCI_INTSIGEN, DTV_CYW_SDHCI_INT_CARD_INT);
	} else {
		wr32(w, w->host, DTV_CYW_SDHCI_INTSIGEN, 0);
		wr32(w, w->host, DTV_CYW_SDHCI_INTSTATEN, status);
	}
}

/* Enables the card's interrupt generation: the CCCR's master and function bits
 * (M/wifi_sdio_dat1.cpp start). */
static int dat1_enable(struct dtv_cyw43455 *w)
{
	uint8_t enable = 0;

	if (sdio_read8(w, 0u, DTV_CYW_CCCR_INT_ENABLE, &enable) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	w->cccr_int_enable_saved = enable;
	if (sdio_write8(w, 0u, DTV_CYW_CCCR_INT_ENABLE,
			(uint8_t)(enable | DTV_CYW_CCCR_IEN_FUNC0 | DTV_CYW_CCCR_IEN_FUNC1 |
				  DTV_CYW_CCCR_IEN_FUNC2)) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	return DTV_CYW43455_OK;
}

/* ---- The firmware up (step 4) -------------------------------------------------------------- */

/*
 * The firmware's first mailbox (M/cyw43455_link.cpp ready): after its release it writes a
 * data word to the host saying it is ready and which SDPCM version it speaks; it must be
 * ours.  At most 1 s.
 */
static int firmware_ready(struct dtv_cyw43455 *w)
{
	uint64_t start = now_us(w);
	uint32_t polls = DTV_CYW_MAILBOX_US / 1000u + 1u;

	for (uint32_t i = 0;; i++) {
		uint32_t signals = 0, mailbox = 0;

		if (link_poll(w, &signals, &mailbox) != DTV_CYW43455_OK) {
			return DTV_CYW43455_EIO;
		}
		if ((mailbox & 0x0au) != 0u) { /* DEVREADY or FWREADY */
			unsigned version = (mailbox >> 16) & 0xffu;

			logv(w, "firmware ready (mailbox=%08x, SDPCM version %u)", mailbox,
			     version);
			if (version != DTV_CYW_SDPCM_VERSION) {
				logv(w, "SDPCM version %u is not %u: not a firmware we speak to",
				     version, DTV_CYW_SDPCM_VERSION);
				return DTV_CYW43455_ENODEV;
			}
			w->firmware_up = true;
			return DTV_CYW43455_OK;
		}
		if (i >= polls || now_us(w) - start >= DTV_CYW_MAILBOX_US) {
			logv(w, "no mailbox from the firmware");
			return DTV_CYW43455_ETIMEDOUT;
		}
		delay_us(w, 1000u);
	}
}

/* The version string is cut at its first control character and kept to its first line. */
static void version_clean(uint8_t *version, uint32_t cap)
{
	for (uint32_t i = 0; i < cap; i++) {
		if (version[i] < ' ' || version[i] > '~') {
			version[i] = 0;
			return;
		}
	}
	version[cap - 1u] = 0;
}

/* A country code "XX" of two capital letters, as the firmware's iovar takes it. */
static bool country_code_valid(const char *country)
{
	return country != NULL && country[0] >= 'A' && country[0] <= 'Z' && country[1] >= 'A' &&
	       country[1] <= 'Z';
}

static int hex_digit(uint8_t c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

/* The NVRAM text's "macaddr=xx:xx:xx:xx:xx:xx", when it is a unicast address that is not all
 * zeros: the placeholder of the Raspberry Pi's NVRAM is 00:00:00:00:00:00 and is skipped. */
static bool nvram_macaddr(const uint8_t *text, uint32_t bytes, uint8_t mac[6])
{
	static const char key[] = "macaddr=";
	uint32_t i = 0;

	while (i + sizeof(key) - 1u + 17u <= bytes) {
		bool is_key = true;

		for (unsigned k = 0; k < sizeof(key) - 1u && is_key; k++) {
			is_key = text[i + k] == (uint8_t)key[k];
		}
		if (is_key) {
			uint32_t at = i + sizeof(key) - 1u;
			bool ok = true;
			uint8_t parsed[6];

			for (unsigned b = 0; b < 6u && ok; b++) {
				int hi = hex_digit(text[at]), lo = hex_digit(text[at + 1u]);

				ok = hi >= 0 && lo >= 0;
				parsed[b] = (uint8_t)((hi << 4) | (ok ? lo : 0));
				at += 2u;
				if (b < 5u && ok) {
					ok = text[at] == ':';
					at++;
				}
			}
			if (ok && (parsed[0] & 1u) == 0u &&
			    (parsed[0] | parsed[1] | parsed[2] | parsed[3] | parsed[4] |
			     parsed[5]) != 0u) {
				copy(mac, parsed, 6);
				return true;
			}
			return false;
		}
		i++;
	}
	return false;
}

/*
 * Raises the firmware's short and long frame retry limits from its defaults (7 and 6) to
 * DTV_CYW_FRAME_TRIES (15) (Project Malum, commit c565e2c, MIT: on a Pi 5 in a busy home
 * 1 to 3% of pings were lost at 7 tries, 0 of 800 at 15).  A firmware that refuses either
 * command is logged and not fatal.  ampdu_retry_limit is not asked: the firmware refuses it.
 */
static void firmware_set_retries(struct dtv_cyw43455 *w)
{
	uint8_t value[4];
	int brief = -1, extended = -1;

	store_le32(value, DTV_CYW_FRAME_TRIES);
	if (exchange(w, DTV_CYW_WLC_SET_SRL, true, NULL, value, sizeof(value), false, NULL, 0u,
		     NULL) != DTV_CYW43455_OK) {
		logv(w, "short retry limit %u refused by the firmware (status=%08x)",
		     DTV_CYW_FRAME_TRIES, w->firmware_status);
	}
	store_le32(value, DTV_CYW_FRAME_TRIES);
	if (exchange(w, DTV_CYW_WLC_SET_LRL, true, NULL, value, sizeof(value), false, NULL, 0u,
		     NULL) != DTV_CYW43455_OK) {
		logv(w, "long retry limit %u refused by the firmware (status=%08x)",
		     DTV_CYW_FRAME_TRIES, w->firmware_status);
	}
	zero(value, sizeof(value));
	if (exchange(w, DTV_CYW_WLC_GET_SRL, false, NULL, value, sizeof(value), false, NULL, 0u,
		     NULL) == DTV_CYW43455_OK) {
		brief = (int)load_le32(value);
	}
	zero(value, sizeof(value));
	if (exchange(w, DTV_CYW_WLC_GET_LRL, false, NULL, value, sizeof(value), false, NULL, 0u,
		     NULL) == DTV_CYW43455_OK) {
		extended = (int)load_le32(value);
	}
	w->short_tries = brief > 0 ? (uint32_t)brief : 0u;
	w->long_tries = extended > 0 ? (uint32_t)extended : 0u;
	logv(w, "frame retry limits: short=%d long=%d", brief, extended);
}

static int32_t power_save_read(struct dtv_cyw43455 *w)
{
	uint8_t value[4] = {0, 0, 0, 0};

	return exchange(w, DTV_CYW_WLC_GET_PM, false, NULL, value, sizeof(value), false, NULL, 0u,
			NULL) == DTV_CYW43455_OK
		   ? (int32_t)load_le32(value)
		   : -1;
}

/*
 * The firmware's 802.11 power save off: with it the access point keeps our frames until the
 * radio wakes for a beacon, 102.4 ms or more apart, and this is a desktop's interface.  Set when
 * the interface comes up and before any join, as L/cfg80211.c brcmf_config_dongle and
 * M/cyw43455_link.cpp tune_radio do, and looked at again when a link is up.  What the firmware
 * had is logged; one that refuses is not an error.
 */
static void firmware_power_save_off(struct dtv_cyw43455 *w)
{
	uint8_t off[4] = {0, 0, 0, 0};
	int32_t found = power_save_read(w);

	w->power_save = found;
	if (found != 0) {
		w->power_save_found = found;
		(void)exchange(w, DTV_CYW_WLC_SET_PM, true, NULL, off, sizeof(off), false, NULL, 0u,
			       NULL);
		w->power_save = power_save_read(w);
	}
	logv(w, "power save: %d (the firmware had %d)", w->power_save, found);
}

/* Whether the firmware's « cap », words between spaces, has this one, whole. */
static bool cap_has(const uint8_t *caps, uint32_t bytes, const char *word)
{
	uint32_t at = 0;

	while (at < bytes && caps[at] != 0u) {
		uint32_t n = 0;

		while (at + n < bytes && caps[at + n] > ' ' && word[n] != '\0' &&
		       caps[at + n] == (uint8_t)word[n]) {
			n++;
		}
		if (word[n] == '\0' && (at + n == bytes || caps[at + n] <= ' ')) {
			return true;
		}
		while (at < bytes && caps[at] > ' ') {
			at++;
		}
		while (at < bytes && caps[at] != 0u && caps[at] <= ' ') {
			at++;
		}
	}
	return false;
}

/* Whether the firmware knows an iovar: it answers, or refuses for another reason than the name. */
static bool firmware_knows(struct dtv_cyw43455 *w, const char *name)
{
	uint8_t value[4] = {0, 0, 0, 0};

	return iovar(w, DTV_CYW_WLC_GET_VAR, name, value, sizeof(value), true) == DTV_CYW43455_OK ||
	       (w->firmware_status != 0u && w->firmware_status != DTV_CYW_STATUS_UNSUPPORTED);
}

/*
 * Whether this firmware does WPA3 by itself, which takes three things: a supplicant, protected
 * management frames, SAE.  Each is a word of its "cap" (L/feature.c, memory), or an iovar that only
 * a firmware with it knows.  7.45.234 has the last two among its words and does not name the first
 * (FW/); the 7.45.265 of Raspberry Pi OS knows no "sup_wpa", and is asked nothing more.  No
 * password was given yet: asking for it shows none.
 *
 * The words are logged whole: they say what a firmware can do, and nothing of anybody.
 */
static void firmware_read_sae(struct dtv_cyw43455 *w)
{
	uint8_t *caps = w->chunk;
	uint32_t length = 0;

	if (exchange(w, DTV_CYW_WLC_GET_VAR, false, "cap", caps, DTV_CYW_CAP_BYTES, true, NULL, 0u,
		     &length) != DTV_CYW43455_OK) {
		length = 0;
	}
	for (uint32_t i = 0; i < length && caps[i] != 0u; i++) {
		if (caps[i] < ' ' || caps[i] > '~') {
			caps[i] = ' ';
		}
	}
	caps[length] = 0;
	logv(w, "the firmware's words: %s", (const char *)caps);
	w->has_sae =
	    (cap_has(caps, length, "idsup") || firmware_knows(w, "sup_wpa")) &&
	    (cap_has(caps, length, "mfp") || firmware_knows(w, "mfp")) &&
	    (cap_has(caps, length, "sae") || firmware_knows(w, "sae_pmk_expiry_timeout") ||
	     firmware_knows(w, "sae_password"));
	logv(w, "WPA3 (SAE) by the firmware: %s", w->has_sae ? "yes" : "no");
}

/* The event mask (the escan result bit), no power saving, and up: at the bring-up, and again when
 * the radio is switched on. */
static bool firmware_interface_up(struct dtv_cyw43455 *w)
{
	uint8_t events[16];

	zero(events, sizeof(events));
	if (iovar(w, DTV_CYW_WLC_GET_VAR, "event_msgs", events, sizeof(events), false) !=
	    DTV_CYW43455_OK) {
		return false;
	}
	events[DTV_CYW_EVENT_ESCAN_RESULT / 8u] |=
	    (uint8_t)(1u << (DTV_CYW_EVENT_ESCAN_RESULT % 8u));
	if (iovar(w, DTV_CYW_WLC_SET_VAR, "event_msgs", events, sizeof(events), false) !=
		DTV_CYW43455_OK ||
	    iovar_u32(w, "mpc", 0u) != DTV_CYW43455_OK ||
	    exchange(w, DTV_CYW_WLC_UP, true, NULL, NULL, 0u, false, NULL, 0u, NULL) !=
		DTV_CYW43455_OK) {
		logv(w, "the firmware could not be brought up");
		return false;
	}
	return true;
}

/* The "country" iovar (M/cyw43455_link.cpp set_country): the abbreviation, a revision of its
 * rules, the code.  The second revision is tried when the firmware refuses the first. */
static bool firmware_set_country(struct dtv_cyw43455 *w, const char code[2], uint32_t revision,
				 uint32_t second)
{
	uint8_t payload[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

	payload[0] = (uint8_t)code[0];
	payload[1] = (uint8_t)code[1];
	store_le32(payload + 4, revision);
	payload[8] = (uint8_t)code[0];
	payload[9] = (uint8_t)code[1];
	if (iovar(w, DTV_CYW_WLC_SET_VAR, "country", payload, sizeof(payload), false) !=
	    DTV_CYW43455_OK) {
		store_le32(payload + 4, second);
		if (iovar(w, DTV_CYW_WLC_SET_VAR, "country", payload, sizeof(payload), false) !=
		    DTV_CYW43455_OK) {
			return false;
		}
	}
	w->country[0] = code[0];
	w->country[1] = code[1];
	return true;
}

#define COUNTRY_REVISION_NONE 0u
#define COUNTRY_REVISION_DEFAULT 0xffffffffu /* -1: the one that the firmware's rules prefer */

/*
 * Step 3 and 4 (M/cyw43455_firmware.cpp start_radio, M/wifi_bcm43455.cpp boot_firmware): the
 * three blobs are asked for, the firmware and the NVRAM downloaded and verified, the chip
 * released, F2 brought up, the firmware waited for; then its version, the MAC and the
 * country are read and set.  The country: dtvwifi_country's, else the NVRAM's (the firmware
 * takes the NVRAM's ccode by default).  The MAC: the board's, the Wi-Fi's being the Ethernet
 * port's plus one (M/wifi_bcm43455.cpp), else the NVRAM's placeholder.
 */
int dtv_cyw43455_download(struct dtv_cyw43455 *w, const char *country)
{
	const uint8_t *binary, *nvram_text, *clm;
	uint32_t binary_bytes, nvram_text_bytes, clm_bytes;
	uint8_t mac[6] = {0, 0, 0, 0, 0, 0};
	uint8_t board[6];
	uint8_t version[128];
	bool have_mac = false;
	bool ddr50; /* the upload runs in DDR50 */
	int rc;

	if (!w->host_configured || w->chip_id == 0u) {
		return DTV_CYW43455_EINVAL;
	}
	rc = w->ops->blob(w->ctx, "cyw43455-fw", &binary, &binary_bytes);
	if (rc != 0 || binary == NULL || binary_bytes < 64u || binary_bytes > DTV_CYW_FW_MAX ||
	    binary_bytes > w->tcm_bytes) {
		logv(w,
		     "no firmware in the payload (dtv_platform_blob: %d): the driver stops here, "
		     "the radio stays off",
		     rc);
		return DTV_CYW43455_ENODATA;
	}
	rc = w->ops->blob(w->ctx, "cyw43455-nvram", &nvram_text, &nvram_text_bytes);
	if (rc != 0 || nvram_text == NULL || nvram_text_bytes < 8u ||
	    nvram_text_bytes > DTV_CYW_NVRAM_MAX) {
		logv(w, "no NVRAM in the payload (dtv_platform_blob: %d): the radio stays off", rc);
		return DTV_CYW43455_ENODATA;
	}
	rc = w->ops->blob(w->ctx, "cyw43455-clm", &clm, &clm_bytes);
	if (rc != 0 || clm == NULL || clm_bytes == 0u || clm_bytes > DTV_CYW_CLM_MAX) {
		logv(w, "no CLM in the payload (dtv_platform_blob: %d): the radio stays off", rc);
		return DTV_CYW43455_ENODATA;
	}
	/* The board's MAC, the Wi-Fi's being the Ethernet port's plus one. */
	if (w->ops->board_mac != NULL && w->ops->board_mac(w->ctx, board) == 0 && board[0] != 0u) {
		uint32_t nic = ((uint32_t)board[3] << 16) | ((uint32_t)board[4] << 8) | board[5];

		nic = (nic + 1u) & 0xffffffu;
		mac[0] = board[0];
		mac[1] = board[1];
		mac[2] = board[2];
		mac[3] = (uint8_t)(nic >> 16);
		mac[4] = (uint8_t)(nic >> 8);
		mac[5] = (uint8_t)nic;
		have_mac = (mac[0] & 1u) == 0u;
	}
	if (!have_mac && nvram_macaddr(nvram_text, nvram_text_bytes, mac)) {
		have_mac = true;
	}
	if (!have_mac) {
		/* Nothing gave an address: a locally administered one of ours, so that the
		 * firmware has a valid MAC to start with. */
		mac[0] = 0x02u;
		mac[1] = 0x44u;
		mac[2] = 0x54u;
		mac[3] = 0x56u;
		mac[4] = 0x00u;
		mac[5] = 0x02u;
		logv(
		    w,
		    "no board MAC from the firmware and no NVRAM macaddr: a local address is used");
	}
	copy(w->mac, mac, 6);

	/* The link's speed, now that the chip's CPU is halted and its RAM is free (M/
	 * cyw43455_firmware.cpp start_radio).  The upload follows in the mode that is left. */
	ddr50 = ddr50_try(w);
	rc = firmware_upload(w, binary, binary_bytes, nvram_text, nvram_text_bytes, mac);
	if (ddr50 && (rc == DTV_CYW43455_EIO || rc == DTV_CYW43455_ETIMEDOUT)) {
		/* The upload failed in DDR50: its read-back, or a transfer that did not end (M/:
		 * "firmware upload failed in DDR50; retrying at high speed").  A refused NVRAM or
		 * an image too large is not the link's fault, and gets no second try.  The chip is
		 * marked, the link goes back, and the upload is done once more: a start never
		 * fails because of DDR50 alone. */
		w->ddr50_failed = true;
		bp_invalidate(w);
		if (host_high_speed_again(w) != DTV_CYW43455_OK) {
			/* Said in host_high_speed_again: the link is in no known mode, and the
			 * upload could not have gone on from there either way. */
			return rc;
		}
		logv(w, "link: high speed (DDR50 failed: the upload's read-back)");
		rc = firmware_upload(w, binary, binary_bytes, nvram_text, nvram_text_bytes, mac);
	}
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	rc = firmware_release(w, binary);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	rc = firmware_ready(w);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}

	/* The version, the MAC as the firmware took it. */
	zero(version, sizeof(version));
	if (iovar(w, DTV_CYW_WLC_GET_VAR, "ver", version, sizeof(version) - 1u, true) !=
	    DTV_CYW43455_OK) {
		logv(w, "the firmware gave no version");
		return DTV_CYW43455_EIO;
	}
	version_clean(version, sizeof(version));
	logv(w, "firmware up: version %s", (const char *)version);
	{
		uint8_t address[6];

		if (iovar(w, DTV_CYW_WLC_GET_VAR, "cur_etheraddr", address, sizeof(address),
			  false) == DTV_CYW43455_OK) {
			logv(w, "MAC %02x:%02x:%02x:%02x:%02x:%02x (cur_etheraddr)", address[0],
			     address[1], address[2], address[3], address[4], address[5]);
			copy(w->mac, address, 6);
		} else {
			logv(w, "MAC %02x:%02x:%02x:%02x:%02x:%02x (the one written to the NVRAM)",
			     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
	}
	firmware_read_sae(w);

	/* The country: ours when it is given, else read back what the firmware took from its
	 * NVRAM (M/cyw43455_link.cpp set_country). */
	w->country[0] = 0;
	w->country[1] = 0;
	w->country[2] = 0;
	if (country_code_valid(country) &&
	    !firmware_set_country(w, country, COUNTRY_REVISION_NONE, COUNTRY_REVISION_DEFAULT)) {
		logv(w, "country %c%c refused: the NVRAM's is kept", country[0], country[1]);
	}
	if (w->country[0] == 0) {
		uint8_t payload[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

		if (iovar(w, DTV_CYW_WLC_GET_VAR, "country", payload, sizeof(payload), true) ==
		    DTV_CYW43455_OK) {
			w->country[0] =
			    payload[0] >= 'A' && payload[0] <= 'Z' ? (char)payload[0] : 0;
			w->country[1] =
			    payload[1] >= 'A' && payload[1] <= 'Z' ? (char)payload[1] : 0;
		}
	}
	logv(w, "country %c%c%s", w->country[0] != 0 ? w->country[0] : '?',
	     w->country[1] != 0 ? w->country[1] : '?',
	     country_code_valid(country) && w->country[0] == country[0] ? " (dtvwifi_country)"
									: "");

	/* The CLM, then the event mask (the escan result bit), no power saving, and up. */
	rc = clm_load(w, clm, clm_bytes);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	if (!firmware_interface_up(w)) {
		return DTV_CYW43455_EIO;
	}
	firmware_set_retries(w);
	firmware_power_save_off(w);
	logv(w, "the interface is up: ready to scan");
	if (dat1_enable(w) != DTV_CYW43455_OK) {
		logv(w, "the card's interrupt could not be enabled: polling");
		w->dat1_available = false;
	} else if (w->dat1_available && w->ops->irq_unmask != NULL) {
		w->dat1_armed = true;
		host_card_irq(w, true);
		w->ops->irq_unmask(w->ctx);
		logv(w, "card interrupt enabled (DAT1, SPI %u)", (uint32_t)DTV_CYW_DAT1_SPI);
	} else {
		logv(w, "card interrupt unavailable: polling every %u ms", DTV_CYW_POLL_US / 1000u);
	}
	w->started_us = now_us(w);
	station_lock(w);
	w->shown.radio_on = true;
	copy(w->shown.address, w->mac, 6);
	station_unlock(w);
	return DTV_CYW43455_OK;
}

/* ---- The scan (step 5) ---------------------------------------------------------------------- */

/* The longest escan request: version 2 with its lists of channels and of names. */
#define ESCAN_BYTES_MAX                                                                            \
	(DTV_CYW_ESCAN_V2_BYTES + 2u * DTV_CYW_SCAN_CHANNELS +                                     \
	 DTV_CYW_SCAN_NAMES * DTV_CYW_ESCAN_SSID_BYTES)

/* What a scan looks for: those channels (none: all of them), and those names (none: it listens). */
struct scan_what {
	const uint16_t *chanspecs;
	uint32_t count;
	const struct dtv_cyw43455_name *names;
	uint32_t name_count;
};

/*
 * The escan request (M/cyw43455_scan.hpp passive_escan): a header of version, action and
 * our sync id, then the scan parameters: no SSID (a broadcast), the wildcard BSSID, any BSS
 * type, passive, the dwell times left to the firmware (-1), and the channels (P/ targeted_escan):
 * how many in the low half of the last word, then the list, padded to a word; none means all the
 * channels of both bands.  Version 2's parameters carry their own version and length.
 *
 * With names the scan is an active one: how many in the high half of that word, and behind the
 * channels 36 bytes each, the length then the name.
 */
static uint32_t escan_pack(uint8_t *request, bool version2, uint16_t action, uint16_t sync_id,
			   const struct scan_what *what)
{
	uint32_t fixed = version2 ? DTV_CYW_ESCAN_V2_BYTES : DTV_CYW_ESCAN_V1_BYTES;
	uint32_t names = fixed + ((2u * what->count + 3u) & ~3u);
	uint32_t bytes = names + what->name_count * DTV_CYW_ESCAN_SSID_BYTES;
	uint8_t *scan;

	zero(request, bytes);
	store_le32(request, version2 ? 2u : 1u);
	store_le16(request + 4, action);
	store_le16(request + 6, sync_id);
	scan = request + 8;
	if (version2) {
		store_le16(scan, 2u);
		store_le16(scan + 2, (uint16_t)(bytes - 8u));
		scan += 4;
	}
	for (unsigned i = 36; i < 42; i++) {
		scan[i] = 0xffu; /* the wildcard BSSID */
	}
	scan[42] = DTV_CYW_ESCAN_BSS_TYPE_ANY;
	scan[version2 ? 44u : 43u] = what->name_count == 0u ? DTV_CYW_ESCAN_PASSIVE : 0u;
	{
		uint32_t times = version2 ? 48u : 44u;

		for (unsigned i = 0; i < 16u; i++) {
			scan[times + i] =
			    0xffu; /* nprobes, active, passive and home times: the defaults */
		}
	}
	store_le32(request + fixed - 4u, (what->name_count << 16) | what->count);
	for (uint32_t i = 0; i < what->count; i++) {
		store_le16(request + fixed + 2u * i, what->chanspecs[i]);
	}
	for (uint32_t i = 0; i < what->name_count; i++) {
		uint8_t *entry = request + names + i * DTV_CYW_ESCAN_SSID_BYTES;

		store_le32(entry, what->names[i].len);
		copy(entry + 4, what->names[i].bytes, what->names[i].len);
	}
	return bytes;
}

static int scan_begin(struct dtv_cyw43455 *w, const struct scan_what *what)
{
	uint8_t request[ESCAN_BYTES_MAX];
	uint8_t value[4] = {0, 0, 0, 0};
	uint32_t bytes;
	bool version2;
	int rc;

	if (!w->firmware_up || w->radio_off) {
		return DTV_CYW43455_ENODEV;
	}
	if (w->scan_pending) {
		return DTV_CYW43455_EBUSY;
	}
	/* Asked once: macOS scans every few seconds while its Wi-Fi settings are open. */
	if (!w->scan_version_known) {
		zero(value, sizeof(value));
		rc = iovar(w, DTV_CYW_WLC_GET_VAR, "scan_ver", value, sizeof(value), false);
		if (rc != DTV_CYW43455_OK &&
		    w->firmware_status != 0xffffffe9u) { /* -23, ENOTSUP: the iovar is unknown */
			return rc;
		}
		w->scan_version2 = rc == DTV_CYW43455_OK;
		w->scan_version_known = true;
	}
	version2 = w->scan_version2;
	zero(value, sizeof(value));
	/* The interface stays up, and no power saving while the scan runs. */
	if (exchange(w, DTV_CYW_WLC_UP, true, NULL, value, sizeof(value), false, NULL, 0u, NULL) !=
		DTV_CYW43455_OK ||
	    iovar_u32(w, "mpc", 0u) != DTV_CYW43455_OK) {
		return DTV_CYW43455_EIO;
	}
	w->scan_id++;
	w->scan_generation++;
	w->scan_reports = 0;
	w->scan_pending = true;
	w->scan_status = 0xffffffffu;
	/* in a network the radio comes back to its channel between two others: it takes longer */
	w->scan_limit_us =
	    w->scan_counted && w->associated ? DTV_CYW_SCAN_LINKED_US : DTV_CYW_SCAN_US;
	bytes = escan_pack(request, version2, DTV_CYW_ESCAN_ACTION_START, w->scan_id, what);
	rc = iovar(w, DTV_CYW_WLC_SET_VAR, "escan", request, bytes, false);
	if (rc != DTV_CYW43455_OK) {
		w->scan_pending = false;
		return rc;
	}
	w->scan_started_us = now_us(w);
	if (w->managed && w->quiet) {
		/* the shell says one line for each of macOS's */
	} else if (what->count == 0u) {
		logv(w, "%s escan started (ABI=%u, token=%04x, 2.4 and 5 GHz)",
		     what->name_count == 0u ? "passive" : "active", version2 ? 2u : 1u, w->scan_id);
	} else {
		logv(w, "%s escan started (ABI=%u, token=%04x, %u channels)",
		     what->name_count == 0u ? "passive" : "active", version2 ? 2u : 1u, w->scan_id,
		     what->count);
	}
	return DTV_CYW43455_OK;
}

int dtv_cyw43455_scan_start(struct dtv_cyw43455 *w)
{
	const struct scan_what everything = {NULL, 0u, NULL, 0u};

	return scan_begin(w, &everything);
}

/* Whether a scan is due: none running, 30 s since the last started.  Never one of ours when macOS
 * drives the station, nor with the radio off. */
static bool scan_due(const struct dtv_cyw43455 *w)
{
	if (!w->firmware_up || w->scan_pending || w->managed || w->radio_off) {
		return false;
	}
	/* Not while the station is in a network or on its way to one: a scan leaves the channel. */
	if (w->link_state != DTV_CYW_LINK_IDLE && w->link_state != DTV_CYW_LINK_REFUSED) {
		return false;
	}
	return w->scan_started_us == 0u ||
	       now_us(w) - w->scan_started_us >= DTV_CYW_SCAN_INTERVAL_US;
}

/* One line per scan: how many results, and the table's summary. */
static void scan_log_table(struct dtv_cyw43455 *w)
{
	unsigned seen = 0, band5 = 0, open = 0;

	for (unsigned i = 0; i < w->bss_count; i++) {
		if (w->bss[i].seen_scan != w->scan_generation) {
			continue;
		}
		seen++;
		if (w->bss[i].band_5g) {
			band5++;
		}
		if (w->bss[i].security == 0u) {
			open++;
		}
	}
	logv(w, "scan %u: %u networks (%u in 5 GHz, %u open)", w->stats.scans, seen, band5, open);
}

/* Logs the results of a scan that just ended: each BSS on one line, its OUI's three bytes, its
 * channel, its RSSI and its security; the network's name by its length only.  Under dtvquiet=1
 * (w->quiet, set by the shell) none of that is printed: one line per scan with the count
 * remains, which scan_log_table already prints — the OUI and the name's length of a
 * neighbour's network are personal data. */
static void scan_log_results(struct dtv_cyw43455 *w)
{
	static const char *const security_names[] = {
	    "open", "WEP", "WPA", "WEP+WPA", "WPA2/WPA3", "WEP+RSN", "WPA+RSN", "WEP+WPA+RSN"};

	if (w->quiet) {
		if (!w->managed) {
			scan_log_table(w);
		}
		return;
	}
	logv(w, "escan complete (status=%u, reports=%u, refused=%u)", w->scan_status,
	     w->scan_reports, w->stats.scan_invalid);
	scan_log_table(w);
	for (unsigned i = 0; i < w->bss_count; i++) {
		const struct dtv_cyw43455_bss *b = &w->bss[i];

		if (b->seen_scan != w->scan_generation) {
			continue; /* not seen this time: stale */
		}
		logv(w, "  bss %02x:%02x:%02x ch %u %s rssi %d %s name %u", b->bssid[0],
		     b->bssid[1], b->bssid[2], b->channel, b->band_5g ? "5g" : "2g", b->rssi,
		     security_names[b->security & 7u], b->ssid_len);
	}
}

/*
 * The end of a scan that somebody waits for (scan_counted), whatever ended it, even if it never
 * began: scans moves once, with its status, at the next station_publish().
 */
static void scan_over(struct dtv_cyw43455 *w, uint32_t status)
{
	w->scan_counted = false;
	w->scan_result = status;
	w->stats.scans++;
	w->scan_told = true;
}

/* Has the firmware stop a scan that we do not wait for any more: it would go on with it, and refuse
 * the next (M/9e7ee66 stop_scan).  What it still sends of it has another token. */
static void scan_abort(struct dtv_cyw43455 *w)
{
	const struct scan_what nothing = {NULL, 0u, NULL, 0u};
	uint8_t request[ESCAN_BYTES_MAX];
	uint32_t bytes;

	w->scan_pending = false;
	w->scan_ended = false;
	bytes = escan_pack(request, w->scan_version2, DTV_CYW_ESCAN_ACTION_ABORT, ++w->scan_id,
			   &nothing);
	(void)iovar(w, DTV_CYW_WLC_SET_VAR, "escan", request, bytes, false);
}

/* Ends a scan that the firmware did not end. */
static void scan_timeout(struct dtv_cyw43455 *w)
{
	w->scan_pending = false;
	w->scan_result = 0xffffffffu;
	logv(w, "escan timed out (reports=%u, refused=%u)", w->scan_reports, w->stats.scan_invalid);
	if (w->scan_counted) {
		scan_abort(w);
		scan_over(w, 0xffffffffu);
	}
}

/* Ends the scan that ran when the firmware said its end, or when its time is over. */
static void scan_finish(struct dtv_cyw43455 *w)
{
	if (w->scan_pending && now_us(w) - w->scan_started_us >= w->scan_limit_us) {
		scan_timeout(w);
	}
	if (!w->scan_pending && w->scan_ended) {
		w->scan_ended = false;
		if (w->scan_counted) {
			scan_over(w, w->scan_status);
		} else {
			w->scan_result = w->scan_status;
			w->stats.scans++;
		}
		scan_log_results(w);
	}
}

/* ---- The station ------------------------------------------------------------------------------
 *
 * The station joins a WPA2-PSK network of the scan table, runs the four-way handshake with the
 * supplicant of dtv_wpa2.c, sets the keys in the firmware (wsec_key) and opens the controlled
 * port.
 *
 * Who does what, and when:
 *   - another thread only posts a request (scan, join, leave) in the slot, under ops->lock;
 *   - what the card brings (the events of the link, the EAPOL frames) is only KEPT by the
 *     receive path, in an inbox: the receive path also runs inside exchange(), while a command
 *     waits for its answer, and an answer to it there would be a command within a command;
 *   - service() takes both, in order, on the core's thread, with no exchange under way.  It
 *     alone moves the state, talks to the firmware and opens or closes the port.
 *
 * Everything that ends an association goes through station_end(): the port is closed first,
 * then the firmware leaves the network, then the keys go, whatever the reason.
 *
 * A WPA3 network (SAE) is joined by a firmware that can do it (firmware_read_sae): it has the
 * password, authenticates by SAE, runs the four-way and the group handshakes, sets the keys and
 * protects the management frames.  Of all that we have the settings, the same join, and events:
 * PSK_SUP says that the keys are set, or why they are not.  Our supplicant is not armed then, and
 * no EAPOL frame is ours.  The rest is WPA2's: the retries, the times, the joins again, the wipes.
 *
 * When macOS drives the station (managed), it is told the end of every scan it asked for, once:
 * scan_owed is set as the scan is accepted and falls as its end is published (scan_over).  The
 * radio, the country and the address have a place each beside the slot, and go before it.
 *
 * Sources: M/cyw43455_link.cpp (prepare_station, join_native, station_event, set_ccmp_key,
 * disconnect), M/cyw43455_station.hpp (pack_station_join, station_join_chanspec, pack_ccmp_key,
 * rsn_personal, the event numbers), M/wifi_native_boot.cpp (flush_pending_eapol: M4 is sent,
 * then the pairwise key is set, then the group key, then the port opens).  For SAE, the names, the
 * layouts and the values of L/cfg80211.c, from memory.
 */

#define STATION_REQUEST_NONE 0u
#define STATION_REQUEST_JOIN 1u
#define STATION_REQUEST_LEAVE 2u
#define STATION_REQUEST_SCAN 3u

/* The lock, when the caller gives one. */
static void station_lock(const struct dtv_cyw43455 *w)
{
	if (w->ops->lock != NULL) {
		w->ops->lock(w->ctx);
	}
}

static void station_unlock(const struct dtv_cyw43455 *w)
{
	if (w->ops->unlock != NULL) {
		w->ops->unlock(w->ctx);
	}
}

/* Wipes a secret: through a volatile pointer, so that the compiler keeps it. */
static void wipe(void *bytes, uint32_t n)
{
	volatile uint8_t *p = bytes;

	while (n-- != 0u) {
		*p++ = 0;
	}
}

/* The random source of the supplicant, through the core's ops. */
static int station_random(void *ctx, uint8_t *out, uint32_t n)
{
	struct dtv_cyw43455 *w = ctx;

	if (w->ops->random_bytes == NULL) {
		return DTV_CYW43455_ENODEV;
	}
	return w->ops->random_bytes(w->ctx, out, n);
}

/* Whether a frame is an EAPOL one (the ethertype 0x888e, IEEE 802.1X-2020). */
static bool station_is_eapol(const uint8_t *frame, uint32_t len)
{
	return len >= 14u && net_u16(frame + 12) == DTV_CYW_ETH_TYPE_EAPOL;
}

/* Whether the firmware may be in a network: its events and its EAPOL frames are taken. */
static bool station_linked(const struct dtv_cyw43455 *w)
{
	return w->link_state == DTV_CYW_LINK_JOINING || w->link_state == DTV_CYW_LINK_KEYS ||
	       w->link_state == DTV_CYW_LINK_UP;
}

/* ---- The inbox ------------------------------------------------------------------------------ */

/*
 * The next free slot of the inbox, or NULL.  EAPOL frames leave the last two slots to the
 * events: anyone can send such frames, and none may hide the end of the link.
 */
static struct dtv_cyw43455_inbox *inbox_slot(struct dtv_cyw43455 *w, bool eapol)
{
	uint32_t used = (uint32_t)(w->inbox_tail - w->inbox_head) & 0xffu;

	if (used >= DTV_CYW_INBOX_SLOTS - (eapol ? 2u : 0u)) {
		return NULL;
	}
	return &w->inbox[w->inbox_tail % DTV_CYW_INBOX_SLOTS];
}

/* An event of the link, from the receive path. */
static void station_keep_event(struct dtv_cyw43455 *w, uint32_t type, uint32_t status,
			       uint32_t reason, uint16_t flags, const uint8_t *peer)
{
	struct dtv_cyw43455_inbox *in;

	if (!station_linked(w)) {
		return; /* the end of a link that is over already */
	}
	in = inbox_slot(w, false);
	if (in == NULL) {
		w->inbox_lost = true; /* the link's state is not known any more: service() ends it */
		return;
	}
	in->len = 0u;
	in->type = type;
	in->status = status;
	in->reason = reason;
	in->flags = flags;
	copy(in->peer, peer, 6u);
	w->inbox_tail++;
}

/* An EAPOL frame, from the receive path.  One that does not fit is lost: the access point sends
 * again.  In an SAE association they are the firmware's, and one that comes up all the same goes
 * nowhere. */
static void station_keep_eapol(struct dtv_cyw43455 *w, const uint8_t *frame, uint32_t len)
{
	struct dtv_cyw43455_inbox *in;

	if (!station_linked(w) || w->sae || len > DTV_CYW_INBOX_FRAME) {
		w->data_blocked_rx++;
		return;
	}
	in = inbox_slot(w, true);
	if (in == NULL) {
		w->data_blocked_rx++;
		return;
	}
	in->len = (uint16_t)len;
	copy(in->frame, frame, len);
	w->inbox_tail++;
}

static void inbox_flush(struct dtv_cyw43455 *w)
{
	w->inbox_head = w->inbox_tail;
	w->inbox_lost = false;
}

/* ---- The network ---------------------------------------------------------------------------- */

/* A cipher or key management suite of IEEE 802.11 (00-0f-ac) of that type. */
static bool rsn_suite(const uint8_t *p, uint8_t type)
{
	return p[0] == 0x00u && p[1] == 0x0fu && p[2] == 0xacu && p[3] == type;
}

/* Whether the list of suites at *at (a 16-bit count, then 4 bytes each) holds one; *at moves
 * past it.  *good falls when the list does not fit. */
static bool rsn_list_has(const uint8_t *ie, uint32_t len, uint32_t *at, uint8_t type, bool *good)
{
	uint32_t count;
	bool found = false;

	if (len - *at < 2u) {
		*good = false;
		return false;
	}
	count = load_le16(ie + *at);
	if (count == 0u || count > (len - *at - 2u) / 4u) {
		*good = false;
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		found = found || rsn_suite(ie + *at + 2u + i * 4u, type);
	}
	*at += 2u + count * 4u;
	return found;
}

/* How a network is joined. */
struct station_way {
	bool sae;	      /* by the firmware's SAE; else by WPA2 and our supplicant */
	bool frames_required; /* protected management frames are, by the access point */
	bool bip;	      /* it names the cipher of the group's: BIP-CMAC-128 */
};

/*
 * What follows the key managements in an RSN element, each part there or not (IEEE 802.11-2020
 * §9.4.2.24): the capabilities, a count of PMKIDs and 16 bytes for each, the cipher of the group's
 * management frames.  False when that does not fit, or when the cipher is not BIP-CMAC-128
 * (00-0f-ac:6), the only one that we ask for.
 */
static bool rsn_tail(const uint8_t *ie, uint32_t len, uint32_t at, struct station_way *way)
{
	uint32_t pmkids;

	way->frames_required = len - at >= 2u && (load_le16(ie + at) & (1u << 6)) != 0u;
	if (len - at < 4u) {
		return true;
	}
	pmkids = load_le16(ie + at + 2u);
	at += 4u;
	if (pmkids > (len - at) / 16u) {
		return false;
	}
	at += pmkids * 16u;
	if (len - at < 4u) {
		return true;
	}
	way->bip = rsn_suite(ie + at, 6u);
	return way->bip;
}

/*
 * How to join a network, from its beacon, or why not.  CCMP for the group as for us, then
 * (M/ rsn_personal) WPA2 with a pre-shared key and protected management frames not required, if we
 * have the PMK.  WPA3 (SAE, 00-0f-ac:8) goes first, frames required or not, when the firmware does
 * it and we have the password.  A network is refused for its WPA3 when it leaves us nothing else
 * and that cannot be done.
 */
static enum dtv_cyw43455_refusal station_network(const struct dtv_cyw43455 *w,
						 const struct dtv_cyw43455_bss *b,
						 struct station_way *way)
{
	const uint8_t *ie = b->rsn_ie;
	uint32_t len = b->rsn_ie_len, at = 8u, akms;
	bool good = true, ccmp, psk, sae;

	way->sae = way->frames_required = way->bip = false;
	if ((b->security & 4u) == 0u) {
		return (b->security & 2u) != 0u ? DTV_CYW_REFUSED_TKIP
		       : b->security != 0u	? DTV_CYW_REFUSED_WEP
						: DTV_CYW_REFUSED_OPEN;
	}
	if (len < 20u || (uint32_t)ie[1] + 2u != len || load_le16(ie + 2) != 1u) {
		return DTV_CYW_REFUSED_WPA3;
	}
	if (!rsn_suite(ie + 4, 4u)) {
		return DTV_CYW_REFUSED_TKIP; /* the group's cipher */
	}
	ccmp = rsn_list_has(ie, len, &at, 4u, &good);
	if (good && !ccmp) {
		return DTV_CYW_REFUSED_TKIP;
	}
	akms = at;
	psk = good && rsn_list_has(ie, len, &at, 2u, &good);
	sae = good && rsn_list_has(ie, len, &akms, 8u, &good);
	if (!good) {
		return DTV_CYW_REFUSED_WPA3;
	}
	way->sae = rsn_tail(ie, len, at, way) && sae && w->has_sae && w->join_password_len != 0u;
	if (way->sae) {
		return DTV_CYW_REFUSED_NONE;
	}
	if (!psk || way->frames_required) {
		return DTV_CYW_REFUSED_WPA3;
	}
	return w->join_has_pmk ? DTV_CYW_REFUSED_NONE : DTV_CYW_REFUSED_NO_KEY;
}

/* The refusal of a network, for the log. */
static const char *refusal_text(enum dtv_cyw43455_refusal refusal)
{
	switch (refusal) {
	case DTV_CYW_REFUSED_NOT_FOUND:
		return "no network of the table has that name";
	case DTV_CYW_REFUSED_OPEN:
		return "the network is open";
	case DTV_CYW_REFUSED_WEP:
		return "the network has WEP";
	case DTV_CYW_REFUSED_TKIP:
		return "the network has TKIP, not CCMP alone";
	case DTV_CYW_REFUSED_NO_KEY:
		return "the network takes WPA2, and no PMK was given";
	default:
		return "the network takes no WPA2-PSK that we can do, nor a WPA3 that this "
		       "firmware can do with what was given";
	}
}

/* Whether a BSS of the table has the name of the network asked for: compared, never logged. */
static bool station_named(const struct dtv_cyw43455 *w, const struct dtv_cyw43455_bss *b)
{
	return b->ssid_len == w->join_ssid_len && same_bytes(b->ssid, w->join_ssid, b->ssid_len);
}

/*
 * The first of the access points asked for that the table has with that name and that we may join
 * (P/wifi_native_wcl_join.cpp candidate_rank); when there is none, why the first one that it has is
 * refused.  One that hides its name is taken too: macOS chose that very access point for this
 * network, and the join says the name (P/cyw43455_link.cpp select_personal_bss, commit 7b9528a).
 */
static enum dtv_cyw43455_refusal station_find_target(const struct dtv_cyw43455 *w,
						     const struct dtv_cyw43455_bss **out,
						     struct station_way *way)
{
	enum dtv_cyw43455_refusal refusal = DTV_CYW_REFUSED_NOT_FOUND;

	for (uint32_t n = 0; n < w->join_target_count; n++) {
		const struct dtv_cyw43455_target *target = &w->join_targets[n];

		for (uint32_t i = 0; i < w->bss_count; i++) {
			const struct dtv_cyw43455_bss *b = &w->bss[i];
			enum dtv_cyw43455_refusal why;

			if (!same_bytes(b->bssid, target->bssid, 6u) ||
			    !(station_named(w, b) || name_hidden(b->ssid, b->ssid_len)) ||
			    (target->channel != 0u && target->channel != b->channel)) {
				continue;
			}
			why = station_network(w, b, way);
			if (why == DTV_CYW_REFUSED_NONE) {
				*out = b;
				return DTV_CYW_REFUSED_NONE;
			}
			if (refusal == DTV_CYW_REFUSED_NOT_FOUND) {
				refusal = why;
			}
		}
	}
	*out = NULL;
	return refusal;
}

/*
 * The BSS to join, and how: one of the access points asked for, or, when none was named, the
 * strongest BSS of the table with that name that we may join; when there is none, why the strongest
 * one with that name is refused.
 */
static enum dtv_cyw43455_refusal station_find(const struct dtv_cyw43455 *w,
					      const struct dtv_cyw43455_bss **out,
					      struct station_way *way)
{
	const struct dtv_cyw43455_bss *best = NULL, *refused = NULL;

	if (w->join_target_count != 0u) {
		return station_find_target(w, out, way);
	}
	for (uint32_t i = 0; i < w->bss_count; i++) {
		const struct dtv_cyw43455_bss *b = &w->bss[i];

		if (!station_named(w, b)) {
			continue;
		}
		if (station_network(w, b, way) == DTV_CYW_REFUSED_NONE) {
			if (best == NULL || b->rssi > best->rssi) {
				best = b;
			}
		} else if (refused == NULL || b->rssi > refused->rssi) {
			refused = b;
		}
	}
	*out = best;
	if (best == NULL && refused == NULL) {
		return DTV_CYW_REFUSED_NOT_FOUND;
	}
	return station_network(w, best != NULL ? best : refused, way); /* its way, not the last's */
}

/*
 * OUR RSN element, of the association request ("wpaie") and of M2: one pairwise cipher and the
 * group's, CCMP (00-0f-ac:4), one key management, PSK (00-0f-ac:2), no capability (M/
 * join_native, kDefaultWpa2Rsn).  Whatever else the beacon lists, we ask for nothing weaker.
 */
static const uint8_t k_rsn_ie[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00,
				   0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};

/*
 * The same for WPA3: SAE alone (00-0f-ac:8), protected management frames possible and required
 * (bits 7 and 6 of the capabilities).  Behind them, for an access point that names the cipher of
 * the group's management frames, no PMKID and that cipher, BIP-CMAC-128 (00-0f-ac:6).
 */
static const uint8_t k_sae_rsn_ie[DTV_CYW_SAE_RSN_MAX] = {
    48, 26, 1, 0, 0x00, 0x0f, 0xac, 4,	  1, 0, 0x00, 0x0f, 0xac, 4,
    1,	0,  0, 0x0f, 0xac, 8, 0xc0, 0x00, 0, 0, 0x00, 0x0f, 0xac, 6};

static void station_sae_rsn(struct dtv_cyw43455 *w, const struct station_way *way)
{
	copy(w->sae_rsn, k_sae_rsn_ie, sizeof(k_sae_rsn_ie));
	w->sae_rsn_len = way->bip ? (uint8_t)sizeof(k_sae_rsn_ie) : (uint8_t)sizeof(k_rsn_ie);
	w->sae_rsn[1] = (uint8_t)(w->sae_rsn_len - 2u);
}

/*
 * The join request (M/ pack_station_join; Project Malum, commit 85ae010, MIT): the name, the
 * default scan type, explicit dwell and probe parameters on the single known channel (3 probes,
 * 150 ms active so a 102 ms beacon is heard, 250 ms passive, default home), one BSSID, one
 * channel.  The chanspec is the D11AC form: the band in bits 15:14 (0 at 2.4 GHz, 3 at 5 GHz),
 * the width of 20 MHz (2 in bits 13:11), the control channel (M/ station_join_chanspec; Linux
 * brcmutil d11.h, BRCMU_CHSPEC_D11AC_BND_*).
 */
static void station_pack_join(const struct dtv_cyw43455 *w, uint8_t *request,
			      const struct dtv_cyw43455_bss *bss)
{
	zero(request, DTV_CYW_JOIN_BYTES);
	store_le32(request + DTV_CYW_JOIN_SSID_LEN_OFF, w->join_ssid_len);
	copy(request + DTV_CYW_JOIN_SSID_OFF, w->join_ssid, w->join_ssid_len);
	request[DTV_CYW_JOIN_SCAN_TYPE_OFF] = 0xffu;
	store_le32(request + DTV_CYW_JOIN_NPROBES_OFF, DTV_CYW_JOIN_NPROBES);
	store_le32(request + DTV_CYW_JOIN_ACTIVE_MS_OFF, DTV_CYW_JOIN_ACTIVE_MS);
	store_le32(request + DTV_CYW_JOIN_PASSIVE_MS_OFF, DTV_CYW_JOIN_PASSIVE_MS);
	store_le32(request + DTV_CYW_JOIN_HOME_MS_OFF, 0xffffffffu);
	copy(request + DTV_CYW_JOIN_BSSID_OFF, bss->bssid, 6u);
	store_le32(request + DTV_CYW_JOIN_CHANSPEC_COUNT_OFF, 1u);
	store_le16(request + DTV_CYW_JOIN_CHANSPEC_OFF,
		   (uint16_t)((bss->band_5g ? DTV_CYW_CHANSPEC_5G : DTV_CYW_CHANSPEC_2G) |
			      DTV_CYW_CHANSPEC_20MHZ | bss->channel));
}

/* ---- The keys ------------------------------------------------------------------------------- */

/*
 * Sets a CCMP key in the firmware, or clears its slot when key is NULL (M/ set_ccmp_key and
 * pack_ccmp_key: the 164 bytes of wsec_key).  The pairwise key is in slot 0 and names the
 * access point; a group key is in the slot of its key id, 1 to 3, and is the default one.
 */
static int station_set_key(struct dtv_cyw43455 *w, bool pairwise, uint8_t slot, const uint8_t *key,
			   const uint8_t *rsc)
{
	uint8_t data[DTV_CYW_WSEC_KEY_BYTES];
	int rc;

	zero(data, sizeof(data));
	store_le32(data + DTV_CYW_WSEC_KEY_INDEX_OFF, slot);
	if (key != NULL) {
		store_le32(data + DTV_CYW_WSEC_KEY_LEN_OFF, 16u);
		copy(data + DTV_CYW_WSEC_KEY_DATA_OFF, key, 16u);
		store_le32(data + DTV_CYW_WSEC_KEY_ALGO_OFF, DTV_CYW_WSEC_ALGO_AES_CCM);
	}
	if (rsc != NULL) {
		store_le32(data + DTV_CYW_WSEC_KEY_RSC_LEN_OFF, 1u);
		store_le32(data + DTV_CYW_WSEC_KEY_RSC_HI_OFF, load_le32(rsc + 2));
		store_le16(data + DTV_CYW_WSEC_KEY_RSC_LO_OFF, load_le16(rsc));
	}
	if (pairwise) {
		copy(data + DTV_CYW_WSEC_KEY_BSSID_OFF, w->join_bssid, 6u);
	} else {
		store_le32(data + DTV_CYW_WSEC_KEY_FLAGS_OFF, DTV_CYW_WSEC_FLAG_PRIMARY);
	}
	rc = iovar(w, DTV_CYW_WLC_SET_VAR, "wsec_key", data, sizeof(data), false);
	wipe(data, sizeof(data));
	wipe(w->tx, DTV_CYW_BUF_TX); /* the command went out through it */
	return rc;
}

/* One of the two commands that give the firmware a password, zeros behind it.  The command, and an
 * answer that repeats it, went through our two buffers. */
static int station_password_by(struct dtv_cyw43455 *w, uint32_t command, const uint8_t *password,
			       uint32_t len)
{
	uint8_t data[DTV_CYW_SAE_PASSWORD_BYTES];
	int rc;

	zero(data, sizeof(data));
	store_le16(data, (uint16_t)len);
	if (command == DTV_CYW_WLC_SET_VAR) {
		copy(data + 2, password, len);
		rc = iovar(w, command, "sae_password", data, sizeof(data), false);
	} else {
		store_le16(data + 2, len != 0u ? DTV_CYW_WSEC_PMK_PASSPHRASE : 0u);
		copy(data + 4, password, len);
		rc = exchange(w, command, true, NULL, data, DTV_CYW_WSEC_PMK_BYTES, false, NULL, 0u,
			      NULL);
	}
	wipe(data, sizeof(data));
	wipe(w->tx, DTV_CYW_BUF_TX);
	wipe(w->rx, DTV_CYW_BUF_RX);
	return rc;
}

/*
 * Gives the firmware the password that it does SAE with: "sae_password" (L/cfg80211.c, struct
 * brcmf_wsec_sae_pwd_le; memory), whose name our firmware has (FW/), or WLC_SET_WSEC_PMK, Apple's
 * way, if it refuses that one.
 */
static bool station_give_password(struct dtv_cyw43455 *w)
{
	uint32_t command = DTV_CYW_WLC_SET_VAR;
	int rc = station_password_by(w, command, w->join_password, w->join_password_len);

	if (rc == DTV_CYW43455_EIO) {
		command = DTV_CYW_WLC_SET_WSEC_PMK;
		rc = station_password_by(w, command, w->join_password, w->join_password_len);
	}
	/* one that did not answer may have it */
	w->firmware_password = rc != DTV_CYW43455_EIO ? command : 0u;
	if (rc == DTV_CYW43455_OK) {
		logv(w, "the firmware has the password, by %s",
		     command == DTV_CYW_WLC_SET_VAR ? "sae_password" : "WLC_SET_WSEC_PMK");
	}
	return rc == DTV_CYW43455_OK;
}

/* Takes the password back from the firmware, by an empty one in its place. */
static void station_take_password(struct dtv_cyw43455 *w)
{
	uint32_t command = w->firmware_password;

	if (command == 0u || !w->firmware_up || w->gone) {
		return; /* it holds none; or it is gone, and forgets with its power */
	}
	w->firmware_password = 0u;
	if (station_password_by(w, command, NULL, 0u) != DTV_CYW43455_OK) {
		logv(w, "the firmware did not give the password back: it keeps it until the "
			"next one");
	}
}

/* A group key of the access point.  The key id 0 is the pairwise key's slot: refused. */
static bool station_set_group(struct dtv_cyw43455 *w, uint8_t id, const uint8_t *key,
			      const uint8_t *rsc)
{
	if (id == 0u || id > 3u) {
		logv(w, "a group key with the id %u: refused", id);
		return false;
	}
	if (station_set_key(w, false, id, key, rsc) != DTV_CYW43455_OK) {
		return false;
	}
	w->group_keys |= (uint8_t)(1u << id);
	return true;
}

/* ---- The end of an association -------------------------------------------------------------- */

/* The counters since the link last came up. */
static void station_counters(const struct dtv_cyw43455 *w, struct dtv_cyw43455_counters *out)
{
	const struct dtv_cyw43455_stats *now = &w->stats, *up = &w->stats_up;

	out->irqs = now->irqs - up->irqs;
	out->wakes_irq = now->wakes_irq - up->wakes_irq;
	out->wakes_work = now->wakes_work - up->wakes_work;
	out->wakes_poll = now->wakes_poll - up->wakes_poll;
	out->late = now->late - up->late;
	out->irq_held = now->irq_held - up->irq_held;
	out->rx_data = now->rx_data - up->rx_data;
	out->tx_data = now->tx_data - up->tx_data;
	out->credit_waits = now->credit_waits - up->credit_waits;
	out->data_dropped = now->data_dropped - up->data_dropped;
	out->power_save = w->power_save;
	out->power_save_found = w->power_save_found;
}

/* The level and the rate are those of a link: gone with it. */
static void levels_forget(struct dtv_cyw43455 *w)
{
	w->levels_step = 0u;
	w->rssi_now = 0;
	w->noise_now = 0;
	w->rate_mbps = 0u;
	w->nrate = 0u;
	w->chanspec_now = 0u;
}

/*
 * Ends whatever association there is.  The port is closed and what it let in is dropped, the
 * firmware leaves the network, the keys are cleared, the supplicant forgets its own.
 *
 * again: the network is to be joined again when it had accepted us (the link was up in this
 * join), three times at most, after a pause that doubles; a link that was steady for a while
 * gives the three tries back.  Not when macOS drives the station: it decides.  Otherwise the name,
 * the PMK and the password are wiped, the firmware's copy too, and the link stays refused, or idle
 * when there is no refusal (a leave).
 */
static void station_end(struct dtv_cyw43455 *w, enum dtv_cyw43455_refusal refusal, bool again)
{
	uint64_t now = now_us(w);
	bool answers = true;

	if (w->link_state == DTV_CYW_LINK_UP) {
		struct dtv_cyw43455_counters n;

		station_counters(w, &n);
		logv(w,
		     "the link was up: %u interrupts; wakes: %u interrupt, %u work, %u poll (%u "
		     "late); frames: %u in, %u out; power save %d",
		     n.irqs, n.wakes_irq, n.wakes_work, n.wakes_poll, n.late, n.rx_data, n.tx_data,
		     n.power_save);
	}
	w->associated = false;
	w->data_head = w->data_tail;
	levels_forget(w);
	if (w->in_network) {
		w->in_network = false;
		answers = exchange(w, DTV_CYW_WLC_DISASSOC, true, NULL, NULL, 0u, false, NULL, 0u,
				   NULL) == DTV_CYW43455_OK;
		if (!answers) {
			logv(w, "the firmware did not take the disassociation");
		}
	}
	/* a card that does not answer is stopped by the caller; its keys go with its power */
	if (w->pairwise_key && answers) {
		(void)station_set_key(w, true, 0u, NULL, NULL);
	}
	for (uint8_t id = 1u; id <= 3u && answers; id++) {
		if ((w->group_keys & (1u << id)) != 0u) {
			(void)station_set_key(w, false, id, NULL, NULL);
		}
	}
	w->pairwise_key = false;
	w->group_keys = 0u;
	w->m2_sent = false;
	w->handshake_began = false;
	w->sae = false;
	w->sae_keyed = false;
	w->sae_failure = DTV_CYW_REFUSED_NONE;
	w->join_attempts = 0u;
	w->join_retry_pending = false;
	w->join_began_us = 0u;
	wipe(w->join_request, sizeof(w->join_request));
	if (w->wpa2_ready) {
		dtv_wpa2_reset(&w->wpa2);
	}
	inbox_flush(w);
	w->refusal = refusal;
	if (w->link_state == DTV_CYW_LINK_UP && now - w->phase_us >= DTV_CYW_STEADY_US) {
		w->join_tries = 0u;
	}
	if (again && !w->managed && w->was_up && w->join_tries < DTV_CYW_REJOIN_TRIES) {
		w->phase_us = now;
		w->rejoin_pause_us = DTV_CYW_REJOIN_PAUSE_US << w->join_tries;
		w->join_tries++;
		w->rejoins++;
		w->link_state = DTV_CYW_LINK_WAITING;
		logv(w, "the network is joined again in %u s (try %u of %u)",
		     w->rejoin_pause_us / 1000000u, w->join_tries, DTV_CYW_REJOIN_TRIES);
		return;
	}
	if (answers) {
		station_take_password(w);
	}
	wipe(w->join_ssid, sizeof(w->join_ssid));
	wipe(w->join_pmk, sizeof(w->join_pmk));
	w->join_has_pmk = false;
	wipe(w->join_password, sizeof(w->join_password));
	w->join_password_len = 0u;
	w->join_frames_required = false;
	wipe(w->join_targets, sizeof(w->join_targets));
	w->join_ssid_len = 0u;
	w->join_target_count = 0u;
	w->join_tries = 0u;
	w->was_up = false;
	w->link_state = refusal == DTV_CYW_REFUSED_NONE ? DTV_CYW_LINK_IDLE : DTV_CYW_LINK_REFUSED;
}

/* ---- The join ------------------------------------------------------------------------------- */

/*
 * Whose supplicant makes the keys.  The firmware's is off as it starts: a WPA2 join asks nothing of
 * it, but behind an SAE one, which had switched it on.
 */
static bool station_supplicant(struct dtv_cyw43455 *w)
{
	if (w->sae) {
		w->firmware_supplicant = true; /* whatever the answer is */
		return iovar_u32(w, "sup_wpa", 1u) == DTV_CYW43455_OK;
	}
	if (w->firmware_supplicant) {
		if (iovar_u32(w, "sup_wpa", 0u) != DTV_CYW43455_OK) {
			return false;
		}
		w->firmware_supplicant = false;
	}
	return true;
}

/*
 * The firmware's settings for a station (M/ prepare_station, then join_native's for WPA2;
 * AUTH and ASSOC added from Project Malum, commit 85ae010, MIT).  For SAE (L/cfg80211.c
 * brcmf_cfg80211_connect, memory) the values are others, the supplicant's event is asked for, and
 * the password goes last.  L/ empties "wpaie" there and leaves the element to the firmware; we give
 * ours, so that what we ask for is known.
 */
static bool station_settings(struct dtv_cyw43455 *w, const struct station_way *way)
{
	static const uint8_t selected[] = {DTV_CYW_EVENT_SET_SSID,     DTV_CYW_EVENT_AUTH,
					   DTV_CYW_EVENT_DEAUTH,       DTV_CYW_EVENT_DEAUTH_IND,
					   DTV_CYW_EVENT_ASSOC,	       DTV_CYW_EVENT_DISASSOC_IND,
					   DTV_CYW_EVENT_LINK};
	const uint32_t auth = w->sae ? DTV_CYW_AUTH_SAE : DTV_CYW_AUTH_OPEN;
	const uint32_t wpa_auth = w->sae ? DTV_CYW_WPA_AUTH_SAE : DTV_CYW_WPA_AUTH_WPA2_PSK;
	const bool required = way->frames_required || w->join_frames_required;
	const uint32_t mfp = !w->sae	? DTV_CYW_MFP_NONE
			     : required ? DTV_CYW_MFP_REQUIRED
					: DTV_CYW_MFP_CAPABLE;
	const uint8_t sup_bit = (uint8_t)(1u << (DTV_CYW_EVENT_PSK_SUP % 8u));
	const bool was_supplicant = w->firmware_supplicant;
	uint8_t value[4], events[16], ie[DTV_CYW_SAE_RSN_MAX];
	uint32_t ie_len = 0;
	const uint8_t *ours = dtv_cyw43455_rsn_element(w, &ie_len);

	zero(value, sizeof(value));
	zero(events, sizeof(events));
	if (!station_supplicant(w)) {
		return false;
	}
	if (exchange(w, DTV_CYW_WLC_UP, true, NULL, value, sizeof(value), false, NULL, 0u, NULL) !=
		    DTV_CYW43455_OK ||
	    iovar(w, DTV_CYW_WLC_GET_VAR, "event_msgs", events, sizeof(events), false) !=
		    DTV_CYW43455_OK) {
		return false;
	}
	for (uint32_t i = 0; i < sizeof(selected); i++) {
		events[selected[i] / 8u] |= (uint8_t)(1u << (selected[i] % 8u));
	}
	if (w->sae) {
		events[DTV_CYW_EVENT_PSK_SUP / 8u] |= sup_bit;
	} else if (was_supplicant) {
		events[DTV_CYW_EVENT_PSK_SUP / 8u] &= (uint8_t)~sup_bit;
	}
	/* The frames for a group are ours to sort: the firmware drops those of a list that it was not
	 * given, and with them IPv6's router advertisements and Bonjour, by which printers and
	 * speakers are found (P/cyw43455_link.cpp prepare_station).  A refusal costs those only. */
	(void)iovar_u32(w, "allmulti", 1u);
	store_le32(value, 1u);
	copy(ie, ours, ie_len);
	return iovar(w, DTV_CYW_WLC_SET_VAR, "event_msgs", events, sizeof(events), false) ==
		       DTV_CYW43455_OK &&
	       exchange(w, DTV_CYW_WLC_SET_INFRA, true, NULL, value, sizeof(value), false, NULL, 0u,
			NULL) == DTV_CYW43455_OK &&
	       iovar_u32(w, "mpc", 0u) == DTV_CYW43455_OK &&
	       iovar_u32(w, "roam_off", 1u) == DTV_CYW43455_OK &&
	       iovar(w, DTV_CYW_WLC_SET_VAR, "wpaie", ie, ie_len, false) == DTV_CYW43455_OK &&
	       iovar_u32(w, "auth", auth) == DTV_CYW43455_OK &&
	       iovar_u32(w, "wsec", DTV_CYW_WSEC_AES_CCM) == DTV_CYW43455_OK &&
	       iovar_u32(w, "mfp", mfp) == DTV_CYW43455_OK &&
	       iovar_u32(w, "wpa_auth", wpa_auth) == DTV_CYW43455_OK &&
	       (!w->sae || station_give_password(w));
}

/*
 * Sends the saved join request to the firmware (Project Malum, commit 85ae010, MIT): copies it
 * into a local buffer because the iovar exchange may overwrite its payload, clears the retry
 * flag, increments join_attempts, and resets phase_us for this attempt's timeout.
 */
static bool station_send_join(struct dtv_cyw43455 *w)
{
	uint8_t request[DTV_CYW_JOIN_BYTES];

	copy(request, w->join_request, sizeof(request));
	w->sae_keyed = false;
	w->join_retry_pending = false;
	w->assoc_rsn_read = false; /* a request goes out: its element is the one to repeat */
	w->join_attempts++;
	w->phase_us = now_us(w);
	return iovar(w, DTV_CYW_WLC_SET_VAR, "join", request, sizeof(request), false) ==
	       DTV_CYW43455_OK;
}

/*
 * Whether a failed join may be sent again without a scan (Project Malum, commit 85ae010, MIT):
 * at most DTV_CYW_JOIN_RETRY_MAX (3) tries in all, only within DTV_CYW_JOIN_RETRY_WINDOW_US
 * (6 s) of the first try, never if aborted on purpose, and never once the handshake has begun.
 */
static bool station_join_can_retry(const struct dtv_cyw43455 *w, uint32_t status)
{
	return w->link_state == DTV_CYW_LINK_JOINING && !w->handshake_began &&
	       status != DTV_CYW_EVENT_STATUS_ABORTED &&
	       w->join_attempts < DTV_CYW_JOIN_RETRY_MAX &&
	       now_us(w) - w->join_began_us < DTV_CYW_JOIN_RETRY_WINDOW_US;
}

/* Arms our supplicant for a WPA2 join.  Two RSN elements: ours, which M2 repeats, and the beacon's,
 * which M3 must repeat byte for byte: that is how a beacon rewritten to have a weaker cipher chosen
 * is found.  What the firmware made of ours is read back before the first M2 (station_confirm_rsn).
 */
static bool station_arm(struct dtv_cyw43455 *w, const struct dtv_cyw43455_bss *bss)
{
	static const struct dtv_wpa2_ops wpa2_ops = {station_random};

	if (!w->wpa2_ready) {
		w->wpa2_ready = dtv_wpa2_init(&w->wpa2, &wpa2_ops, w) == 0;
	}
	return w->wpa2_ready &&
	       dtv_wpa2_arm(&w->wpa2, w->join_pmk, w->join_bssid, w->mac, k_rsn_ie,
			    sizeof(k_rsn_ie), bss->rsn_ie, bss->rsn_ie_len) == 0;
}

/*
 * Whether the request's element is to be read now: once an association, before any M2 (the
 * handshake has not begun), never by SAE, whose handshakes are the firmware's, and with a
 * credit to stay for M2.
 */
static bool station_rsn_due(const struct dtv_cyw43455 *w)
{
	return !w->sae && !w->assoc_rsn_read && !w->handshake_began && link_credit_for(w, 2u);
}

/*
 * The RSN element that the firmware really sent in the association request (Pectin, commit
 * dbb7979, MIT).  A router refuses an M2 whose element is not that one, bit for bit, and in its
 * first request after a start the firmware writes its own capabilities (16 replay counters,
 * 000c): the user then reads "wrong password".  The firmware is asked the length of the request
 * (assoc_info: two little-endian words, the request's and the response's), then its elements
 * (assoc_req_ies); element 48 replaces ours if it is ours but for the two bytes of the
 * capabilities.  In every other case ours stays: that is what M2 repeated so far, so nothing
 * is worse, and an element with another cipher is not one to want.
 *
 * The two reads have DTV_CYW_RSN_READ_US in all, so that M2 is not late for a firmware that is
 * slow or silent, and a credit always stays for it: one that answers nothing leaves the
 * handshake as it was.  Called by station_rsn_due, with M2's frame still waiting: an exchange
 * brings frames behind it.
 */
static void station_confirm_rsn(struct dtv_cyw43455 *w)
{
	const uint32_t body = sizeof(k_rsn_ie) - 2u; /* the element without its id and its length */
	const uint32_t same = body - 2u; /* all of it but the two bytes of the capabilities */
	uint64_t start = now_us(w), spent;
	uint8_t *ies = w->chunk;
	const uint8_t *sent;
	uint32_t request, length = 0, got = 0, left;
	int rc;

	if (exchange_within(w, DTV_CYW_WLC_GET_VAR, false, "assoc_info", ies, 8u, false, NULL, 0u,
			    &got, DTV_CYW_RSN_READ_US) != DTV_CYW43455_OK) {
		return;
	}
	request = load_le32(ies);
	spent = now_us(w) - start;
	left = spent < DTV_CYW_RSN_READ_US ? (uint32_t)(DTV_CYW_RSN_READ_US - spent) : 0u;
	if (request == 0u || request > DTV_CYW_ASSOC_IES_BYTES || left == 0u ||
	    !link_credit_for(w, 2u)) {
		return;
	}
	rc = exchange_within(w, DTV_CYW_WLC_GET_VAR, false, "assoc_req_ies", ies,
			     DTV_CYW_ASSOC_IES_BYTES, true, NULL, 0u, &got, left);
	if (rc != DTV_CYW43455_OK || got < request) {
		return; /* short as well: less came than the request holds */
	}
	sent = ie_find(ies, request, DTV_CYW_IE_RSN, &length);
	if (sent == NULL || length != body || !same_bytes(sent, k_rsn_ie + 2u, same)) {
		return;
	}
	if (dtv_wpa2_set_rsn(&w->wpa2, sent - 2, length + 2u) == 0) {
		logv(w, "the RSN element that was sent has capabilities %04x, message 2 repeats it",
		     load_le16(sent + same));
	}
}

/* Joins the network of join_ssid with join_pmk or join_password: the first time, or again. */
static void station_join(struct dtv_cyw43455 *w)
{
	const struct dtv_cyw43455_bss *bss = NULL;
	struct station_way way = {false, false, false};
	enum dtv_cyw43455_refusal refusal = station_find(w, &bss, &way);

	w->end_reason = 0u;
	w->end_status = 0u;
	w->end_deauth = false;
	if (refusal != DTV_CYW_REFUSED_NONE) {
		logv(w, "join refused (%u): %s", (unsigned)refusal, refusal_text(refusal));
		station_end(w, refusal, false);
		return;
	}
	copy(w->join_bssid, bss->bssid, 6u);
	w->join_channel = bss->channel;
	w->join_rssi = bss->rssi;
	w->m2_sent = false;
	w->handshake_began = false;
	w->sae = way.sae;
	w->sae_failure = DTV_CYW_REFUSED_NONE;
	if (w->sae) {
		station_sae_rsn(w, &way); /* the firmware does the rest */
	} else if (!station_arm(w, bss)) {
		logv(w, "join refused: no random bytes for the handshake");
		station_end(w, DTV_CYW_REFUSED_NO_ENTROPY, false);
		return;
	}
	if (!station_settings(w, &way)) {
		logv(w, "join refused: the firmware does not take the station's settings");
		station_end(w, DTV_CYW_REFUSED_FIRMWARE, true);
		return;
	}
	/* From here on events and EAPOL frames are this association's, and they can come before
	 * the answer to the command. */
	inbox_flush(w);
	w->link_state = DTV_CYW_LINK_JOINING;
	w->join_attempts = 0u;
	w->join_retry_pending = false;
	w->join_began_us = now_us(w);
	w->in_network = true;
	w->joins++;
	station_pack_join(w, w->join_request, bss);
	if (!station_send_join(w)) {
		logv(w, "join refused by the firmware");
		station_end(w, DTV_CYW_REFUSED_FIRMWARE, true);
		return;
	}
	logv(w, "join asked: %s, channel %u, %d dBm", w->sae ? "WPA3 (SAE)" : "WPA2",
	     w->join_channel, w->join_rssi);
}

/* ---- What the card brought ------------------------------------------------------------------ */

/* Whether an event says the end of a link. */
static bool station_ends(const struct dtv_cyw43455_inbox *in)
{
	return in->len == 0u && in->type != DTV_CYW_EVENT_SET_SSID &&
	       in->type != DTV_CYW_EVENT_AUTH && in->type != DTV_CYW_EVENT_ASSOC &&
	       in->type != DTV_CYW_EVENT_PSK_SUP &&
	       !(in->type == DTV_CYW_EVENT_LINK && (in->flags & 1u) != 0u);
}

static void station_open_port(struct dtv_cyw43455 *w);

/*
 * What AUTH and ASSOC say of an SAE join.  The access point refuses our proof of the password by a
 * status code: 15 says that, and as in WPA2 a password that was judged is not tried again; 1 says
 * nothing, some give it for that all the same, and it is tried again.  One that does not answer has
 * the firmware's own status.  A refused password stays the reason, whatever silence follows, until
 * the access point takes us.  The end itself comes with SET_SSID, or with the time.
 */
static void station_sae_step(struct dtv_cyw43455 *w, const struct dtv_cyw43455_inbox *in)
{
	enum dtv_cyw43455_refusal failure = DTV_CYW_REFUSED_ASSOCIATION;

	if (in->status == DTV_CYW_EVENT_STATUS_SUCCESS) {
		w->sae_failure = DTV_CYW_REFUSED_NONE;
		return;
	}
	if (in->status == DTV_CYW_EVENT_STATUS_TIMEOUT ||
	    in->status == DTV_CYW_EVENT_STATUS_NO_ACK) {
		failure = DTV_CYW_REFUSED_TIMEOUT;
	} else if (in->type == DTV_CYW_EVENT_AUTH && in->status == DTV_CYW_EVENT_STATUS_FAILED &&
		   (in->reason == DTV_CYW_DOT11_CHALLENGE ||
		    in->reason == DTV_CYW_DOT11_UNSPECIFIED)) {
		failure = DTV_CYW_REFUSED_MIC;
		w->handshake_began =
		    w->handshake_began || in->reason == DTV_CYW_DOT11_CHALLENGE;
	}
	if (w->sae_failure != DTV_CYW_REFUSED_MIC) {
		w->sae_failure = failure;
	}
}

/*
 * What the firmware's supplicant says (PSK_SUP) in an SAE association: the keys are set, or it
 * stopped.  It may say the first before SET_SSID, which is kept for then; the second, while we
 * join, may be of the association before.  Once the link is up it speaks of new keys, and an end comes
 * with the events of an end (L/cfg80211.c, memory, does not look at it either).
 *
 * A password that is wrong does not come this far: SAE proved it.
 */
static void station_supplicant_event(struct dtv_cyw43455 *w, const struct dtv_cyw43455_inbox *in)
{
	enum dtv_cyw43455_refusal refusal = DTV_CYW_REFUSED_ASSOCIATION;

	if (in->status == DTV_CYW_SUP_KEYED) {
		w->sae_keyed = true;
		if (w->link_state == DTV_CYW_LINK_KEYS) {
			station_open_port(w);
		}
		return;
	}
	logv(w, "the firmware's supplicant stopped (status=%u reason=%u)", in->status, in->reason);
	if (w->link_state == DTV_CYW_LINK_JOINING) {
		w->sae_keyed = false;
	}
	if (w->link_state != DTV_CYW_LINK_KEYS) {
		return;
	}
	if (in->reason == DTV_CYW_SUP_REASON_RSN) {
		refusal = DTV_CYW_REFUSED_RSN_MISMATCH;
	} else if (in->reason == DTV_CYW_SUP_REASON_DEAUTH) {
		refusal = DTV_CYW_REFUSED_DEAUTH;
	} else if (in->status == DTV_CYW_SUP_TIMEOUT || in->reason == DTV_CYW_SUP_REASON_TIMEOUT) {
		refusal = DTV_CYW_REFUSED_TIMEOUT;
	}
	station_end(w, refusal, refusal != DTV_CYW_REFUSED_RSN_MISMATCH);
}

/* An event of the link (M/ station_event; AUTH, ASSOC and join retries from Project Malum,
 * commit 85ae010, MIT). */
static void station_event(struct dtv_cyw43455 *w, const struct dtv_cyw43455_inbox *in)
{
	if (in->type == DTV_CYW_EVENT_AUTH || in->type == DTV_CYW_EVENT_ASSOC) {
		if (w->link_state == DTV_CYW_LINK_JOINING) {
			uint32_t ms = (uint32_t)((now_us(w) - w->join_began_us) / 1000u);

			logv(w, "join step %s (status=%u reason=%u try=%u ms=%u)",
			     in->type == DTV_CYW_EVENT_AUTH ? "auth" : "assoc", in->status,
			     in->reason, w->join_attempts, ms);
			w->end_status = in->status == DTV_CYW_EVENT_STATUS_FAILED
					    ? (uint16_t)in->reason
					    : (uint16_t)0u;
			if (w->sae) {
				station_sae_step(w, in);
			}
		}
		return;
	}
	if (in->type == DTV_CYW_EVENT_PSK_SUP) {
		station_supplicant_event(w, in);
		return;
	}
	if (in->type == DTV_CYW_EVENT_SET_SSID) {
		if (w->link_state != DTV_CYW_LINK_JOINING) {
			return;
		}
		if (in->status != DTV_CYW_EVENT_STATUS_SUCCESS) {
			uint32_t ms = (uint32_t)((now_us(w) - w->join_began_us) / 1000u);
			bool retry = station_join_can_retry(w, in->status);

			logv(w, "join step set_ssid failed (status=%u reason=%u try=%u ms=%u "
				"again=%u)",
			     in->status, in->reason, w->join_attempts, ms, retry ? 1u : 0u);
			if (retry) {
				w->join_retry_pending = true;
				return;
			}
			station_end(w,
				    w->sae_failure != DTV_CYW_REFUSED_NONE
					? w->sae_failure
					: DTV_CYW_REFUSED_ASSOCIATION,
				    true);
		} else if (same_bytes(in->peer, w->join_bssid, 6u)) {
			w->link_state = DTV_CYW_LINK_KEYS;
			w->phase_us = now_us(w);
			logv(w, "associated: %s",
			     w->sae ? "the firmware makes the keys" : "the handshake starts");
			if (w->sae) {
				station_open_port(w); /* it may have them already */
			}
		}
		return;
	}
	/* While we join, the end of a link is the one before's: this one's failure comes with its
	 * SET_SSID, or not at all and the time runs out. */
	if (!station_ends(in) || w->link_state == DTV_CYW_LINK_JOINING) {
		return;
	}
	logv(w, "the access point ended the link (event=%u reason=%u)", in->type, in->reason);
	/* The reason of a LINK event is a number of the firmware's own (L/fweh.h
	 * BRCMF_E_REASON_LINK_BSSCFG_DIS), not an 802.11 one: none came. */
	w->end_reason = in->type == DTV_CYW_EVENT_LINK ? 0u : (uint16_t)in->reason;
	w->end_deauth = in->type == DTV_CYW_EVENT_DEAUTH || in->type == DTV_CYW_EVENT_DEAUTH_IND;
	station_end(w, w->m2_sent ? DTV_CYW_REFUSED_MIC : DTV_CYW_REFUSED_DEAUTH, true);
}

/* The port opens when the pairwise key and a group key are set, and not before: we set them, or the
 * firmware says that it did. */
static void station_open_port(struct dtv_cyw43455 *w)
{
	bool keyed = w->sae ? w->sae_keyed : w->pairwise_key && w->group_keys != 0u;

	if (w->associated || !keyed) {
		return;
	}
	w->associated = true;
	w->was_up = true;
	w->refusal = DTV_CYW_REFUSED_NONE;
	w->link_state = DTV_CYW_LINK_UP;
	w->phase_us = now_us(w);
	w->stats_up = w->stats;
	w->levels_next_us = w->phase_us;
	logv(w, "link up: the keys are set, the port is open");
	firmware_power_save_off(w);
}

/*
 * Installs keys whose 150 ms wait after M4 has elapsed (Project Malum, commit 0f63300, MIT).
 * Called by station_service() on each tick, never from the receive path and never sleeping.
 */
static void station_keys_tick(struct dtv_cyw43455 *w)
{
	struct dtv_wpa2_keys keys;
	bool good = true;

	if (!station_linked(w) || !w->wpa2_ready ||
	    !dtv_wpa2_keys_tick(&w->wpa2, now_us(w), &keys)) {
		return;
	}
	if (keys.have_tk) {
		good = station_set_key(w, true, 0u, keys.tk, NULL) == DTV_CYW43455_OK;
		w->pairwise_key = w->pairwise_key || good;
	}
	if (good && keys.have_gtk) {
		good = station_set_group(w, keys.gtk_id, keys.gtk, keys.rsc);
	}
	dtv_wpa2_keys_wipe(&keys);
	if (!good) {
		logv(w, "handshake ended: a delayed key did not reach the firmware");
		station_end(w, DTV_CYW_REFUSED_FIRMWARE, true);
	} else {
		station_open_port(w);
	}
}

/*
 * An EAPOL frame: the supplicant says what to answer and which keys to set.  The answer goes
 * out first (the access point waits for M4 in the clear), and for M3 the keys wait 150 ms
 * before being installed so M4 leaves the radio unencrypted (Project Malum, commit 0f63300,
 * MIT).  A key comes with an index of the supplicant's; 0 is a key that is set already, and it
 * is NOT set again (the KRACK rule).  What cannot be sent or set ends the association: half a
 * handshake is no link.
 */
static void station_eapol(struct dtv_cyw43455 *w, const struct dtv_cyw43455_inbox *in)
{
	struct dtv_wpa2_result r;
	bool good = true;

	if (!dtv_wpa2_armed(&w->wpa2) || dtv_wpa2_process(&w->wpa2, in->frame, in->len, &r) != 0) {
		return;
	}
	w->eapol_received++;
	if (r.action != DTV_WPA2_NONE) {
		w->handshake_began = true;
	}
	if (r.reply_len != 0u) {
		good = dtv_cyw43455_send_data(w, r.reply, r.reply_len) == DTV_CYW43455_OK;
		w->eapol_sent += good ? 1u : 0u;
	}
	switch (r.action) {
	case DTV_WPA2_SEND_M2:
		/* when a key is in use already, the handshake is a new one of a link that is up */
		w->m2_sent = good && !w->pairwise_key;
		break;
	case DTV_WPA2_INSTALL_PAIRWISE:
		w->m2_sent = false;
		if (good && r.key_index != 0u) {
			/* Stage keys to wait 150 ms so M4 leaves unencrypted (M/0f63300). */
			(void)dtv_wpa2_schedule_keys(&w->wpa2, &r, now_us(w));
		}
		break;
	case DTV_WPA2_INSTALL_GROUP:
		if (good && r.key_index != 0u) {
			good = station_set_group(w, r.key_id, r.key, r.rsc);
			if (good) {
				dtv_wpa2_note_gtk_installed(&w->wpa2, r.key);
			}
		}
		break;
	case DTV_WPA2_MIC_FAILURE:
		w->mic_failures++;
		logv(w, "handshake refused: its MIC does not check");
		station_end(w, DTV_CYW_REFUSED_MIC, false);
		goto out;
	case DTV_WPA2_RSN_MISMATCH:
		logv(w, "handshake refused: the access point signs other ciphers than its beacon's");
		station_end(w, DTV_CYW_REFUSED_RSN_MISMATCH, false);
		goto out;
	case DTV_WPA2_NO_ENTROPY:
		logv(w, "handshake refused: no random bytes");
		station_end(w, DTV_CYW_REFUSED_NO_ENTROPY, false);
		goto out;
	case DTV_WPA2_NONE:
		/* Log ignored handshake frames (Project Malum, commit 0f63300, MIT). */
		w->eapol_ignored++;
		if (log_nth(w->eapol_ignored)) {
			logv(w, "EAPOL frame ignored (info=%02x%02x bytes=%u)",
			     in->len > 20u ? in->frame[19] : 0u,
			     in->len > 20u ? in->frame[20] : 0u, (unsigned)in->len);
		}
		break;
	case DTV_WPA2_REPLY_ONLY:
		if (good) {
			dtv_wpa2_keys_again(&w->wpa2, now_us(w));
		}
		break;
	default:
		break;
	}
	if (!good) {
		logv(w, "handshake ended: an answer or a key did not reach the firmware");
		station_end(w, DTV_CYW_REFUSED_FIRMWARE, true);
	} else {
		station_open_port(w);
	}
out:
	dtv_wpa2_result_wipe(&r);
}

/* ---- The pass of service() ------------------------------------------------------------------ */

/* Wipes what a join or a scan left in the slot.  Under the lock. */
static void request_wipe(struct dtv_cyw43455 *w)
{
	wipe(w->request_ssid, sizeof(w->request_ssid));
	wipe(w->request_pmk, sizeof(w->request_pmk));
	w->request_has_pmk = false;
	wipe(w->request_password, sizeof(w->request_password));
	w->request_password_len = 0u;
	w->request_frames_required = false;
	wipe(w->request_targets, sizeof(w->request_targets));
	w->request_target_count = 0u;
	wipe(w->request_names, sizeof(w->request_names));
	w->request_name_count = 0u;
}

/* Gives up the join or the scan that waits in the slot, and answers which it was.  A leave stays:
 * it is carried out whatever happens. */
static uint8_t request_drop(struct dtv_cyw43455 *w)
{
	uint8_t kind;
	bool counted;

	station_lock(w);
	kind = w->request_kind;
	counted = kind == STATION_REQUEST_SCAN && w->request_counted;
	if (kind == STATION_REQUEST_JOIN || kind == STATION_REQUEST_SCAN) {
		request_wipe(w);
		w->request_kind = STATION_REQUEST_NONE;
	}
	station_unlock(w);
	if (counted) {
		scan_over(w, DTV_CYW_EVENT_STATUS_ABORTED);
	}
	return kind;
}

/* The firmware's radio switch (P/ set_radio_power).  One that refuses is said, and no obstacle: on
 * the way down mpc makes it sleep, on the way up the interface's own commands decide. */
static void radio_switch(struct dtv_cyw43455 *w, uint32_t word)
{
	uint8_t value[4];

	store_le32(value, word);
	if (exchange(w, DTV_CYW_WLC_SET_RADIO, true, NULL, value, sizeof(value), false, NULL, 0u,
		     NULL) != DTV_CYW43455_OK) {
		logv(w, "the firmware did not take the radio's switch (%08x)", word);
	}
}

/* The firmware's side of a radio that is off (P/ set_radio_power: mpc, then the switch). */
static void radio_sleep(struct dtv_cyw43455 *w)
{
	(void)iovar_u32(w, "mpc", 1u);
	radio_switch(w, DTV_CYW_WLC_RADIO_OFF);
}

/* The radio off, once the link and the scan ended. */
static void radio_down(struct dtv_cyw43455 *w)
{
	(void)request_drop(w);
	station_end(w, DTV_CYW_REFUSED_NONE, false);
	if (w->scan_pending) {
		bool counted = w->scan_counted;

		scan_abort(w);
		if (counted) {
			scan_over(w, DTV_CYW_EVENT_STATUS_ABORTED);
		}
	}
	radio_sleep(w);
	w->radio_off = true;
	logv(w, "radio off: asked for");
}

/* The radio on, and the interface as the bring-up left it.  The firmware ran all along: it kept the
 * country, the address and the retry limits. */
static void radio_up(struct dtv_cyw43455 *w)
{
	radio_switch(w, DTV_CYW_WLC_RADIO_ON);
	if (!firmware_interface_up(w)) {
		/* it stays off until it is asked for again, and what was accepted meanwhile ends */
		radio_sleep(w);
		station_lock(w);
		w->radio_ask_off = true;
		station_unlock(w);
		if (request_drop(w) == STATION_REQUEST_JOIN) {
			w->refusal = DTV_CYW_REFUSED_FIRMWARE;
			w->link_state = DTV_CYW_LINK_REFUSED;
		}
		return;
	}
	firmware_power_save_off(w);
	w->radio_off = false;
	logv(w, "radio on: asked for");
}

/* The country that was asked for (P/wifi_native_boot.cpp service_country): not while a network is
 * being joined, nor under a scan, which it would end. */
static void station_country(struct dtv_cyw43455 *w)
{
	char code[2];

	if (w->scan_pending || w->link_state == DTV_CYW_LINK_JOINING ||
	    w->link_state == DTV_CYW_LINK_KEYS) {
		return;
	}
	station_lock(w);
	code[0] = w->request_country[0];
	code[1] = w->request_country[1];
	w->request_country[0] = 0;
	station_unlock(w);
	if (code[0] == 0) {
		return;
	}
	if (!firmware_set_country(w, code, COUNTRY_REVISION_DEFAULT, COUNTRY_REVISION_NONE)) {
		logv(w, "country %c%c refused: the one in use is kept", code[0], code[1]);
		return;
	}
	w->countries++;
	logv(w, "country %c%c (asked for)", code[0], code[1]);
}

/* The address that was asked for (P/ service_mac_address, set_cur_etheraddr): in no network, for
 * the handshake is bound to it, nor under a scan.  A private address is not logged. */
static void station_address(struct dtv_cyw43455 *w)
{
	uint8_t address[6];
	bool asked;

	if (w->scan_pending || station_linked(w)) {
		return;
	}
	station_lock(w);
	asked = w->request_address_set;
	copy(address, w->request_address, sizeof(address));
	w->request_address_set = false;
	station_unlock(w);
	if (!asked || same_bytes(address, w->mac, sizeof(address))) {
		return;
	}
	if (iovar(w, DTV_CYW_WLC_SET_VAR, "cur_etheraddr", address, sizeof(address), false) !=
	    DTV_CYW43455_OK) {
		logv(w, "the station's new address was refused: the one in use is kept");
		return;
	}
	copy(w->mac, address, sizeof(address));
	logv(w, "the station's address was changed");
}

/* What was asked of the radio, the country and the address: before the slot, so that a scan or a
 * join asked after them finds them done. */
static void station_radio(struct dtv_cyw43455 *w)
{
	bool off;

	station_lock(w);
	off = w->radio_ask_off;
	station_unlock(w);
	if (off && !w->radio_off) {
		radio_down(w);
	} else if (!off && w->radio_off) {
		radio_up(w);
	}
	station_country(w);
	station_address(w);
}

/* Starts the scan that was asked for.  One that somebody waits for has an end even when it does not
 * begin: the firmware's refusal, or ~0 when it did not answer. */
static void station_scan(struct dtv_cyw43455 *w, const struct scan_what *what, bool counted)
{
	w->scan_counted = counted;
	if (scan_begin(w, what) != DTV_CYW43455_OK && counted) {
		w->scan_ended = false;
		scan_over(w, w->firmware_status != 0u ? w->firmware_status : 0xffffffffu);
	}
}

/* Takes the posted request, when the station can carry it out now. */
static void station_request(struct dtv_cyw43455 *w)
{
	uint8_t kind, ssid[DTV_CYW_SSID_MAX], ssid_len = 0, pmk[DTV_WPA2_PMK_BYTES];
	uint8_t password[DTV_CYW_PASSWORD_MAX], password_len = 0;
	struct dtv_cyw43455_target targets[DTV_CYW_TARGET_MAX];
	uint16_t chanspecs[DTV_CYW_SCAN_CHANNELS];
	struct dtv_cyw43455_name names[DTV_CYW_SCAN_NAMES];
	struct scan_what what = {chanspecs, 0u, names, 0u};
	uint8_t target_count = 0;
	bool counted = false, has_pmk = false, frames_required = false, displaced;

	station_lock(w);
	kind = w->request_kind;
	/* The firmware takes no join and no other scan during a scan, which has an end; and none
	 * with the radio off: it was asked on again, and this behind it, while it went off. */
	if ((kind != STATION_REQUEST_LEAVE && w->radio_off) ||
	    (kind == STATION_REQUEST_JOIN && w->scan_pending) ||
	    (kind == STATION_REQUEST_SCAN &&
	     (w->scan_pending || w->link_state == DTV_CYW_LINK_JOINING ||
	      w->link_state == DTV_CYW_LINK_KEYS))) {
		kind = STATION_REQUEST_NONE;
	}
	if (kind == STATION_REQUEST_JOIN) {
		ssid_len = w->request_ssid_len;
		copy(ssid, w->request_ssid, sizeof(ssid));
		copy(pmk, w->request_pmk, sizeof(pmk));
		has_pmk = w->request_has_pmk;
		copy(password, w->request_password, sizeof(password));
		password_len = w->request_password_len;
		frames_required = w->request_frames_required;
		target_count = w->request_target_count;
		for (uint32_t i = 0; i < target_count; i++) {
			targets[i] = w->request_targets[i];
		}
		request_wipe(w);
	} else if (kind == STATION_REQUEST_SCAN) {
		counted = w->request_counted;
		what.count = w->request_chanspec_count;
		for (uint32_t i = 0; i < what.count; i++) {
			chanspecs[i] = w->request_chanspecs[i];
		}
		what.name_count = w->request_name_count;
		for (uint32_t i = 0; i < what.name_count; i++) {
			names[i] = w->request_names[i];
		}
		request_wipe(w);
	}
	if (kind != STATION_REQUEST_NONE) {
		w->request_kind = STATION_REQUEST_NONE;
		/* until the pass is over, a reader is told what was asked, not what was before */
		w->request_taken = kind;
	}
	displaced = w->request_displaced;
	w->request_displaced = false;
	station_unlock(w);

	if (displaced) {
		scan_over(w, DTV_CYW_EVENT_STATUS_ABORTED);
	}
	switch (kind) {
	case STATION_REQUEST_JOIN:
		station_end(w, DTV_CYW_REFUSED_NONE, false);
		/* in no network now: an address asked for with this join is this join's */
		station_address(w);
		copy(w->join_ssid, ssid, sizeof(w->join_ssid));
		w->join_ssid_len = ssid_len;
		copy(w->join_pmk, pmk, sizeof(w->join_pmk));
		w->join_has_pmk = has_pmk;
		copy(w->join_password, password, sizeof(w->join_password));
		w->join_password_len = password_len;
		w->join_frames_required = frames_required;
		for (uint32_t i = 0; i < target_count; i++) {
			w->join_targets[i] = targets[i];
		}
		w->join_target_count = target_count;
		wipe(ssid, sizeof(ssid));
		wipe(pmk, sizeof(pmk));
		wipe(password, sizeof(password));
		wipe(targets, sizeof(targets));
		station_join(w);
		break;
	case STATION_REQUEST_LEAVE:
		station_end(w, DTV_CYW_REFUSED_NONE, false);
		w->leaves++;
		logv(w, "left: the link is idle");
		break;
	case STATION_REQUEST_SCAN:
		station_scan(w, &what, counted);
		wipe(names, sizeof(names));
		break;
	default:
		break;
	}
}

/* Copies, under the lock, what the other threads read. */
static void station_publish(struct dtv_cyw43455 *w)
{
	struct dtv_cyw43455_link *out = &w->shown;

	station_lock(w);
	out->state = w->link_state;
	out->refusal = w->refusal;
	out->scanning = w->scan_pending;
	out->scans = w->stats.scans;
	zero(out->bssid, sizeof(out->bssid));
	out->channel = 0u;
	out->rssi = 0;
	if (station_linked(w)) {
		copy(out->bssid, w->join_bssid, 6u);
		out->channel = w->join_channel;
		out->rssi = w->join_rssi;
	}
	out->eapol_sent = w->eapol_sent;
	out->eapol_received = w->eapol_received;
	out->data_blocked_tx = w->data_blocked_tx;
	out->data_blocked_rx = w->data_blocked_rx;
	out->joins = w->joins;
	out->leaves = w->leaves;
	out->rejoins = w->rejoins;
	out->mic_failures = w->mic_failures;
	station_counters(w, &out->counters);
	out->scan_status = w->scan_result;
	out->end_reason = w->end_reason;
	out->end_deauth = w->end_deauth;
	out->end_status = w->end_status;
	out->radio_on = !w->radio_off && !w->stopping;
	out->countries = w->countries;
	copy(out->address, w->mac, 6u);
	out->rssi_now = w->rssi_now;
	out->noise_now = w->noise_now;
	out->rate_mbps = w->rate_mbps;
	out->nrate = w->nrate;
	out->chanspec_now = w->chanspec_now;
	out->sae = w->sae;
	if (w->scan_told) {
		w->scan_told = false;
		w->scan_owed = false;
	}
	w->request_taken = STATION_REQUEST_NONE;
	station_unlock(w);
}

/*
 * Whether one of the link's values is to be read now: every 5 s, one a pass, when macOS drives the
 * station.  Not during a scan (the radio is elsewhere), nor when the command would wait for a
 * credit.  Each of the five holds the thread until its answer comes, a millisecond at least, and
 * the frames that come before it go to the ring, which the caller empties between two passes: so it
 * is read once the card was found empty and half the ring is free, or else some would be lost.  A
 * link too busy for that has it read all the same after 15 s: without the level macOS leaves the
 * network after a minute.  (P/wifi_native_boot.cpp worker, commit e46f20b: the same two times,
 * where every second was too much for a transfer.)
 */
static bool levels_due(const struct dtv_cyw43455 *w)
{
	uint32_t held = (w->data_tail + DTV_CYW_DATA_SLOTS - w->data_head) % DTV_CYW_DATA_SLOTS;
	uint64_t now = now_us(w);

	if (!w->managed || w->link_state != DTV_CYW_LINK_UP || w->scan_pending ||
	    !link_may_send(w) || (w->levels_step == 0u && now < w->levels_next_us)) {
		return false;
	}
	return (!w->drain && held < DTV_CYW_DATA_SLOTS / 2u) ||
	       now >= w->levels_next_us + (DTV_CYW_LEVELS_BUSY_US - DTV_CYW_LEVELS_US);
}

/* A level as the firmware gives it, or 0 when it is none (P/ read_rssi). */
static int16_t levels_dbm(uint32_t word)
{
	int32_t dbm = (int32_t)word;

	return dbm < 0 && dbm >= -127 ? (int16_t)dbm : (int16_t)0;
}

/*
 * Reads one of the link's values (P/ read_rssi, read_noise, read_rate, read_nrate, read_chanspec).
 * One that the firmware refuses is 0, and the link goes on; when it does not answer at all, all of
 * them are, and it is left alone until the next time.
 */
static void station_levels(struct dtv_cyw43455 *w)
{
	uint32_t word;
	uint8_t value[12];
	int rc;

	if (!levels_due(w)) {
		return;
	}
	zero(value, sizeof(value));
	w->levels_reading = true;
	switch (w->levels_step) {
	case 0u:
		rc = exchange(w, DTV_CYW_WLC_GET_RSSI, false, NULL, value, 12u, true, NULL, 0u,
			      NULL);
		break;
	case 1u:
		rc = exchange(w, DTV_CYW_WLC_GET_PHY_NOISE, false, NULL, value, 4u, true, NULL, 0u,
			      NULL);
		break;
	case 2u:
		rc =
		    exchange(w, DTV_CYW_WLC_GET_RATE, false, NULL, value, 4u, true, NULL, 0u, NULL);
		break;
	case 3u:
		rc = iovar(w, DTV_CYW_WLC_GET_VAR, "nrate", value, 4u, false);
		break;
	default:
		rc = iovar(w, DTV_CYW_WLC_GET_VAR, "chanspec", value, 4u, false);
		break;
	}
	w->levels_reading = false;
	if (w->gone) {
		return; /* the pass ends with it */
	}
	if (rc == DTV_CYW43455_ETIMEDOUT) {
		levels_forget(w);
		w->levels_next_us = now_us(w) + DTV_CYW_LEVELS_US;
		station_publish(w);
		return;
	}
	word = rc == DTV_CYW43455_OK ? load_le32(value) : 0u;
	switch (w->levels_step) {
	case 0u:
		w->rssi_now = levels_dbm(word);
		break;
	case 1u:
		w->noise_now = levels_dbm(word);
		break;
	case 2u:
		w->rate_mbps = (word + 1u) / 2u; /* it counts by 500 kb/s; ~0 is none */
		break;
	case 3u:
		w->nrate = word;
		break;
	default:
		w->chanspec_now = (uint16_t)word;
		break;
	}
	w->levels_step = w->levels_step < 4u ? (uint8_t)(w->levels_step + 1u) : 0u;
	if (w->levels_step == 0u) {
		/* from the last one: on a busy link too, the others follow the first at once */
		w->levels_next_us = now_us(w) + DTV_CYW_LEVELS_US;
	}
	station_publish(w);
}

/* Whether the end of the link waits in the inbox. */
static bool inbox_has_end(const struct dtv_cyw43455 *w)
{
	for (uint8_t i = w->inbox_head; i != w->inbox_tail; i++) {
		if (station_ends(&w->inbox[i % DTV_CYW_INBOX_SLOTS])) {
			return true;
		}
	}
	return false;
}

/* The station's part of one pass of service(): no exchange is under way. */
static void station_service(struct dtv_cyw43455 *w)
{
	uint64_t spent;

	station_radio(w);
	station_request(w);
	while (w->inbox_head != w->inbox_tail && station_linked(w)) {
		const struct dtv_cyw43455_inbox *in = &w->inbox[w->inbox_head % DTV_CYW_INBOX_SLOTS];

		if (in->len == 0u) {
			w->inbox_head++;
			station_event(w, in);
			continue;
		}
		if (station_rsn_due(w)) {
			/* Before the frame is taken: the exchange brings frames behind it, and
			 * moves the credits and the flow its answer needs. */
			w->assoc_rsn_read = true;
			station_confirm_rsn(w);
		}
		if (!link_may_send(w) || (w->priority_flow & (1u << 2)) != 0u) {
			/* Its answer could not go out: the next pass, when a credit came.  But none
			 * may come any more when the link is over, and that is behind it. */
			if (!inbox_has_end(w)) {
				break;
			}
			w->inbox_head++;
			continue;
		}
		w->inbox_head++;
		station_eapol(w, in);
	}
	if (w->inbox_lost && station_linked(w)) {
		logv(w, "more events than the station keeps: the link is started again");
		station_end(w, DTV_CYW_REFUSED_DEAUTH, true);
	}
	/* Retry a failed join outside the receive path (Project Malum, commit 85ae010, MIT). */
	if (w->join_retry_pending && w->link_state == DTV_CYW_LINK_JOINING) {
		if (!station_send_join(w)) {
			logv(w, "join retry %u refused by the firmware (ms=%u)", w->join_attempts,
			     (unsigned)((now_us(w) - w->join_began_us) / 1000u));
			station_end(w, DTV_CYW_REFUSED_FIRMWARE, true);
		}
	}
	/* Release delayed keys once their 150 ms wait has elapsed (M/0f63300). */
	station_keys_tick(w);
	spent = now_us(w) - w->phase_us;
	if (w->link_state == DTV_CYW_LINK_JOINING && spent >= DTV_CYW_JOIN_TIMEOUT_US) {
		logv(w, "the association did not come in %u s", DTV_CYW_JOIN_TIMEOUT_US / 1000000u);
		station_end(w,
			    w->sae_failure != DTV_CYW_REFUSED_NONE ? w->sae_failure
								   : DTV_CYW_REFUSED_TIMEOUT,
			    true);
	} else if (w->link_state == DTV_CYW_LINK_KEYS && !dtv_wpa2_keys_pending(&w->wpa2) &&
		   spent >= DTV_CYW_HANDSHAKE_TIMEOUT_US) {
		/* An access point that does not accept our M2 does not say so: it is silent. */
		logv(w, "the handshake did not end in %u s%s", DTV_CYW_HANDSHAKE_TIMEOUT_US / 1000000u,
		     w->m2_sent ? " (no answer to M2: a wrong passphrase, most often)" : "");
		station_end(w, w->m2_sent ? DTV_CYW_REFUSED_MIC : DTV_CYW_REFUSED_TIMEOUT, true);
	} else if (w->link_state == DTV_CYW_LINK_WAITING && !w->scan_pending &&
		   spent >= w->rejoin_pause_us) {
		station_join(w);
	}
	station_publish(w);
}

/*
 * How long service() asks the shell to sleep before the next tick (Project Malum, commit
 * 0f63300, MIT): at most DTV_CYW_POLL_US, shortened when pending keys need an earlier wake so
 * they are installed at the exact deadline without sleeping inside the core.  Not at all while
 * the card is known to hold frames (a command's own loop acknowledges their interrupt with its
 * answer's, and it does not come again) or still asserts its interrupt, whose line is then
 * masked: nothing would end the sleep.
 */
static uint32_t station_wait_us(const struct dtv_cyw43455 *w)
{
	uint32_t wait = DTV_CYW_POLL_US;
	uint64_t now = now_us(w);

	if (w->gone || w->drain ||
	    (w->join_retry_pending && w->link_state == DTV_CYW_LINK_JOINING)) {
		return 0u;
	}
	if (w->irq_held != 0u) {
		return w->irq_held <= DTV_CYW_HELD_PASSES ? 0u : DTV_CYW_HELD_US;
	}
	if (w->inbox_head != w->inbox_tail && station_linked(w) && link_may_send(w) &&
	    (w->priority_flow & (1u << 2)) == 0u) {
		return 0u;
	}
	if (levels_due(w)) {
		return 0u;
	}
	if (w->wpa2_ready && dtv_wpa2_keys_pending(&w->wpa2)) {
		uint64_t deadline = dtv_wpa2_keys_deadline(&w->wpa2);

		if (now >= deadline) {
			return 0u;
		}
		if (deadline - now < wait) {
			wait = (uint32_t)(deadline - now);
		}
	}
	return wait;
}

/* ---- The public API of the station: from any thread ----------------------------------------- */

/* What a caller asks for, checked. */
struct station_ask {
	uint8_t kind;
	bool counted; /* a scan whose end is told, whatever happens */
	uint8_t ssid_len;
	const uint8_t *ssid;
	const uint8_t *pmk;	 /* NULL: none */
	const uint8_t *password; /* NULL: none, or WPA3 is not wished */
	uint8_t password_len;
	bool frames_required;
	const struct dtv_cyw43455_target *targets;
	uint32_t count;	       /* of the targets */
	struct scan_what what; /* of a scan */
};

/* Whether a scan whose end is told cannot be accepted: there is one at a time, and none while a
 * network is being joined.  Under the lock. */
static bool station_scan_busy(const struct dtv_cyw43455 *w)
{
	return w->scan_owed || w->shown.scanning || w->request_taken == STATION_REQUEST_SCAN ||
	       w->request_taken == STATION_REQUEST_JOIN || w->shown.state == DTV_CYW_LINK_JOINING ||
	       w->shown.state == DTV_CYW_LINK_KEYS;
}

/* Posts a request.  A leave takes the place of what waits; nothing else does. */
static int station_post(struct dtv_cyw43455 *w, const struct station_ask *ask)
{
	bool leave = ask->kind == STATION_REQUEST_LEAVE;
	int rc = DTV_CYW43455_OK;

	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	station_lock(w);
	if (!leave && w->radio_ask_off) {
		rc = DTV_CYW43455_ENODEV;
	} else if ((!leave && w->request_kind != STATION_REQUEST_NONE) ||
		   (ask->counted && station_scan_busy(w))) {
		rc = DTV_CYW43455_EBUSY;
	} else {
		if (w->request_kind == STATION_REQUEST_SCAN && w->request_counted) {
			w->request_displaced = true; /* its end is told all the same */
		}
		request_wipe(w);
		if (ask->kind == STATION_REQUEST_JOIN) {
			copy(w->request_ssid, ask->ssid, ask->ssid_len);
			w->request_ssid_len = ask->ssid_len;
			w->request_has_pmk = ask->pmk != NULL;
			if (ask->pmk != NULL) {
				copy(w->request_pmk, ask->pmk, DTV_WPA2_PMK_BYTES);
			}
			w->request_password_len = ask->password_len;
			copy(w->request_password, ask->password, ask->password_len);
			w->request_frames_required = ask->frames_required;
			for (uint32_t i = 0; i < ask->count; i++) {
				w->request_targets[i] = ask->targets[i];
			}
			w->request_target_count = (uint8_t)ask->count;
		} else if (ask->kind == STATION_REQUEST_SCAN) {
			for (uint32_t i = 0; i < ask->what.count; i++) {
				w->request_chanspecs[i] = ask->what.chanspecs[i];
			}
			w->request_chanspec_count = (uint8_t)ask->what.count;
			for (uint32_t i = 0; i < ask->what.name_count; i++) {
				w->request_names[i] = ask->what.names[i];
			}
			w->request_name_count = (uint8_t)ask->what.name_count;
			w->request_counted = ask->counted;
			w->scan_owed = w->scan_owed || ask->counted;
		}
		w->request_kind = ask->kind;
	}
	station_unlock(w);
	return rc;
}

int dtv_cyw43455_join_secret(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
			     const struct dtv_cyw43455_secret *secret,
			     const struct dtv_cyw43455_target *targets, uint32_t count)
{
	struct station_ask ask = {.kind = STATION_REQUEST_JOIN};
	bool sae;

	if (w == NULL || ssid == NULL || secret == NULL || ssid_len == 0u ||
	    ssid_len > DTV_CYW_SSID_MAX || count > DTV_CYW_TARGET_MAX ||
	    (count != 0u && targets == NULL)) {
		return DTV_CYW43455_EINVAL;
	}
	sae = secret->sae && secret->password != NULL;
	if ((secret->pmk == NULL && !sae) ||
	    (sae && (secret->password_len < DTV_CYW_PASSWORD_MIN ||
		     secret->password_len > DTV_CYW_PASSWORD_MAX))) {
		return DTV_CYW43455_EINVAL;
	}
	ask.ssid = ssid;
	ask.ssid_len = ssid_len;
	ask.pmk = secret->pmk;
	ask.password = sae ? secret->password : NULL;
	ask.password_len = sae ? (uint8_t)secret->password_len : 0u;
	ask.frames_required = sae && secret->frames_required;
	ask.targets = targets;
	ask.count = count;
	return station_post(w, &ask);
}

int dtv_cyw43455_join_targets(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
			      const uint8_t pmk[DTV_WPA2_PMK_BYTES],
			      const struct dtv_cyw43455_target *targets, uint32_t count)
{
	const struct dtv_cyw43455_secret secret = {.pmk = pmk};

	return dtv_cyw43455_join_secret(w, ssid, ssid_len, &secret, targets, count);
}

int dtv_cyw43455_join(struct dtv_cyw43455 *w, const uint8_t *ssid, uint8_t ssid_len,
		      const uint8_t pmk[DTV_WPA2_PMK_BYTES])
{
	return dtv_cyw43455_join_targets(w, ssid, ssid_len, pmk, NULL, 0u);
}

bool dtv_cyw43455_has_sae(const struct dtv_cyw43455 *w)
{
	return w != NULL && w->has_sae;
}

int dtv_cyw43455_leave(struct dtv_cyw43455 *w)
{
	const struct station_ask ask = {.kind = STATION_REQUEST_LEAVE};

	return w == NULL ? DTV_CYW43455_EINVAL : station_post(w, &ask);
}

int dtv_cyw43455_scan_request(struct dtv_cyw43455 *w)
{
	struct station_ask ask = {.kind = STATION_REQUEST_SCAN};

	if (w == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	ask.counted = w->managed;
	return station_post(w, &ask);
}

/* A 20 MHz channel in its D11AC form (P/wifi_native_channels.hpp primary_scan_chanspec). */
static bool chanspec_scannable(uint16_t chanspec)
{
	uint32_t channel = chanspec & 0xffu, rest = chanspec & 0xff00u;

	return (rest == (DTV_CYW_CHANSPEC_2G | DTV_CYW_CHANSPEC_20MHZ) && channel >= 1u &&
		channel <= 14u) ||
	       (rest == (DTV_CYW_CHANSPEC_5G | DTV_CYW_CHANSPEC_20MHZ) && channel >= 34u &&
		channel <= 196u);
}

int dtv_cyw43455_scan_names(struct dtv_cyw43455 *w, const uint16_t *chanspecs, uint32_t count,
			    const struct dtv_cyw43455_name *names, uint32_t name_count)
{
	const struct station_ask ask = {.kind = STATION_REQUEST_SCAN,
					.counted = true,
					.what = {chanspecs, count, names, name_count}};

	if (w == NULL || count > DTV_CYW_SCAN_CHANNELS || (count != 0u && chanspecs == NULL) ||
	    name_count > DTV_CYW_SCAN_NAMES || (name_count != 0u && names == NULL)) {
		return DTV_CYW43455_EINVAL;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (!chanspec_scannable(chanspecs[i])) {
			return DTV_CYW43455_EINVAL;
		}
	}
	for (uint32_t i = 0; i < name_count; i++) {
		if (names[i].len > DTV_CYW_SSID_MAX) {
			return DTV_CYW43455_EINVAL;
		}
	}
	return station_post(w, &ask);
}

int dtv_cyw43455_scan_channels(struct dtv_cyw43455 *w, const uint16_t *chanspecs, uint32_t count)
{
	return dtv_cyw43455_scan_names(w, chanspecs, count, NULL, 0u);
}

int dtv_cyw43455_power(struct dtv_cyw43455 *w, bool on)
{
	if (w == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	station_lock(w);
	w->radio_ask_off = !on;
	station_unlock(w);
	return DTV_CYW43455_OK;
}

int dtv_cyw43455_country(struct dtv_cyw43455 *w, const char country[2])
{
	if (w == NULL || !country_code_valid(country)) {
		return DTV_CYW43455_EINVAL;
	}
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	station_lock(w);
	w->request_country[0] = country[0];
	w->request_country[1] = country[1];
	station_unlock(w);
	return DTV_CYW43455_OK;
}

int dtv_cyw43455_address(struct dtv_cyw43455 *w, const uint8_t address[6])
{
	static const uint8_t none[6];

	if (w == NULL || address == NULL || (address[0] & 1u) != 0u ||
	    same_bytes(address, none, sizeof(none))) {
		return DTV_CYW43455_EINVAL;
	}
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	station_lock(w);
	copy(w->request_address, address, sizeof(w->request_address));
	w->request_address_set = true;
	station_unlock(w);
	return DTV_CYW43455_OK;
}

/* ---- The same, from the core's thread between two passes: no exchange is under way ---------- */

int dtv_cyw43455_read_chanspecs(struct dtv_cyw43455 *w, uint8_t *out, uint32_t max,
				uint32_t *length)
{
	static const char name[] = "chanspecs";
	uint32_t room = DTV_CYW_CONTROL_PAYLOAD_MAX - sizeof(name);

	if (w == NULL || out == NULL || length == NULL || max < 4u) {
		return DTV_CYW43455_EINVAL;
	}
	*length = 0u;
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	return exchange(w, DTV_CYW_WLC_GET_VAR, false, name, out, max < room ? max : room, true,
			NULL, 0u, length);
}

int dtv_cyw43455_read_country(struct dtv_cyw43455 *w, uint8_t out[12])
{
	if (w == NULL || out == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	return iovar(w, DTV_CYW_WLC_GET_VAR, "country", out, 12u, false);
}

int dtv_cyw43455_read_channel_info(struct dtv_cyw43455 *w, uint16_t chanspec, uint32_t *info)
{
	uint8_t asked[4], value[4] = {0, 0, 0, 0};
	int rc;

	if (w == NULL || info == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	store_le32(asked, chanspec);
	rc = exchange(w, DTV_CYW_WLC_GET_VAR, false, "per_chan_info", value, sizeof(value), false,
		      asked, sizeof(asked), NULL);
	if (rc == DTV_CYW43455_OK) {
		*info = load_le32(value);
	}
	return rc;
}

const uint8_t *dtv_cyw43455_network_name(const struct dtv_cyw43455 *w, uint32_t *length)
{
	*length = station_linked(w) ? w->join_ssid_len : 0u;
	return w->join_ssid;
}

const uint8_t *dtv_cyw43455_rsn_element(const struct dtv_cyw43455 *w, uint32_t *length)
{
	if (length != NULL) {
		*length = w->sae ? w->sae_rsn_len : (uint32_t)sizeof(k_rsn_ie);
	}
	return w->sae ? w->sae_rsn : k_rsn_ie;
}

int dtv_cyw43455_link_state(struct dtv_cyw43455 *w, struct dtv_cyw43455_link *out)
{
	uint8_t asked;

	if (w == NULL || out == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	station_lock(w);
	*out = w->shown;
	asked = w->request_kind != STATION_REQUEST_NONE ? w->request_kind : w->request_taken;
	if (asked == STATION_REQUEST_JOIN) {
		out->state = DTV_CYW_LINK_JOINING; /* not the refusal of the join before */
		out->refusal = DTV_CYW_REFUSED_NONE;
	} else if (asked == STATION_REQUEST_SCAN) {
		out->scanning = true;
	}
	out->scanning = out->scanning || w->scan_owed; /* until its end is in scans */
	station_unlock(w);
	return DTV_CYW43455_OK;
}

/* ---- The interrupt and the thread ----------------------------------------------------------- */

void dtv_cyw43455_interrupt(struct dtv_cyw43455 *w)
{
	w->irq_pending = 1;
	w->stats.irqs++;
}

/*
 * The DAT1 line (M/wifi_sdio_dat1.cpp): the card's interrupt is level-triggered, so the host
 * masks it once seen and the core unmasks it when the card has been drained and has nothing
 * more pending; re-arming while the card still asserts would storm.  The re-arm reads CCCR
 * INTx: a function still pending keeps the line masked and the passes going (station_wait_us).
 * A card that asserts after that read is seen as soon as the enables are on: it is a level.
 *
 * The passes take a rest when the card asserts for long and brings nothing.  One that asserts
 * because the next frame is there already does bring something: as long as frames move, in or
 * out, the count starts again, or a long transfer would sleep a millisecond in every pass
 * (P/sdio_bcm2712_dat1.cpp note_progress, commit e46f20b).
 */
static void dat1_rearm(struct dtv_cyw43455 *w)
{
	uint32_t frames = w->stats.rx_frames + w->stats.tx_data;
	uint8_t pending = 0;

	if (!w->dat1_available || w->drain) {
		return; /* no line, or frames that wait: the next pass comes at once */
	}
	if (sdio_read8(w, 0u, DTV_CYW_CCCR_INT_PENDING, &pending) != DTV_CYW43455_OK) {
		return;
	}
	if ((pending & (DTV_CYW_CCCR_INT_FUNC1 | DTV_CYW_CCCR_INT_FUNC2)) != 0u) {
		/* the card still has work: look again before re-arming */
		if (frames != w->irq_frames) {
			w->irq_held = 0u;
		}
		w->irq_frames = frames;
		w->irq_held += w->irq_held <= DTV_CYW_HELD_PASSES ? 1u : 0u;
		w->stats.irq_held++;
		return;
	}
	w->irq_held = 0u;
	if (!w->dat1_armed) {
		w->dat1_armed = true;
		host_card_irq(w, true);
		w->ops->irq_unmask(w->ctx);
	}
}

static void dat1_take(struct dtv_cyw43455 *w)
{
	if (w->dat1_available && w->dat1_armed) {
		w->dat1_armed = false;
		host_card_irq(w, false);
		w->ops->irq_mask(w->ctx);
	}
	w->irq_pending = 0;
}

/* Sleeps until there is something to do, and counts what ended the sleep; true when the safety
 * net did.  ops->wait_irq serves without the card's interrupt too: the caller's work wakes it. */
static bool service_wait(struct dtv_cyw43455 *w)
{
	uint32_t wait_us = station_wait_us(w);
	bool woken = false;

	if (wait_us == 0u) {
		return false;
	}
	if (w->ops->wait_irq != NULL) {
		woken = w->ops->wait_irq(w->ctx, wait_us);
	} else {
		delay_us(w, wait_us);
	}
	if (w->irq_pending != 0u) {
		w->stats.wakes_irq++;
	} else if (woken) {
		w->stats.wakes_work++;
	} else if (wait_us == DTV_CYW_POLL_US) {
		w->stats.wakes_poll++;
		return true;
	}
	return false;
}

/*
 * One pass of the thread.  The interrupt, the caller's work or the poll wakes it; the status is
 * polled (the SDIO core's interrupt status, the mailbox), what waits is drained, a scan is
 * started when one is due, and one that runs is ended by its event or by its timeout.  The card
 * is asked for nothing when it has not interrupted and nothing is due: a poll reads two words.
 * Nothing sleeps after the drain: a frame received, or one that waited for the credit it
 * brought, would wait for the next wake with it.
 */
static int service_pass(struct dtv_cyw43455 *w)
{
	uint32_t signals = 0, mailbox = 0, frames, latched = 0, signalled = 0;
	bool polled;
	int rc;

	polled = service_wait(w);
	if (polled) {
		latched = rd32(w, w->host, DTV_CYW_SDHCI_INTSTAT);
		signalled = rd32(w, w->host, DTV_CYW_SDHCI_INTSIGEN);
	}
	w->stats.polls++;
	dat1_take(w);
	rc = link_poll(w, &signals, &mailbox);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	frames = w->stats.rx_frames;
	rc = drain(w);
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	if (polled && w->stats.rx_frames != frames) {
		w->stats.late++;
		if (w->dat1_available && log_nth(w->stats.late)) {
			/* where the interrupt was lost: the card, the host, or the line after it */
			logv(w,
			     "frames found by the poll, not by the interrupt: %u times (card %08x, "
			     "host %08x, signal %08x)",
			     w->stats.late, signals, latched, signalled);
		}
	}
	/* the end of a scan that somebody waits for goes with this pass's state */
	if (w->scan_counted) {
		scan_finish(w);
	}
	/* what was asked and what the card brought, now that no exchange is under way */
	station_service(w);
	scan_finish(w);
	if (w->scan_told) {
		station_publish(w); /* it ended under a command of the station's */
	}
	station_levels(w);
	if (scan_due(w)) {
		rc = dtv_cyw43455_scan_start(w);
		if (rc == DTV_CYW43455_EBUSY) {
			rc = DTV_CYW43455_OK;
		}
	}
	if (w->gone) {
		return DTV_CYW43455_EIO; /* it halted, and a command of this pass was told */
	}
	dat1_rearm(w);
	return rc;
}

/*
 * The card is gone: what depended on it ends now, so that who looks is told at once, and nothing
 * more is asked of it (link_poll).  The link is lost as when the access point ends it; the join or
 * the scan that waits in the slot, and the scan that runs, end too.
 */
static void card_lost(struct dtv_cyw43455 *w)
{
	bool scanned = w->scan_pending && w->scan_counted;

	w->gone = true;
	w->scan_pending = false;
	w->scan_ended = false;
	if (scanned) {
		scan_over(w, 0xffffffffu);
	}
	if (request_drop(w) == STATION_REQUEST_JOIN) {
		station_end(w, DTV_CYW_REFUSED_CARD, false);
	} else if (station_linked(w)) {
		station_end(w, DTV_CYW_REFUSED_CARD, true);
	}
	station_publish(w);
}

int dtv_cyw43455_service(struct dtv_cyw43455 *w)
{
	int rc;

	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	rc = service_pass(w);
	if (rc != DTV_CYW43455_OK) {
		card_lost(w);
	}
	return rc;
}

/* ---- The data path -------------------------------------------------------------------------- */

static const uint8_t k_bdc_data_header[4] = {0x20, 0, 0,
					     0}; /* BDC version 2, priority 0, interface 0 */

/*
 * An Ethernet frame to the firmware (M/cyw43455_link.cpp send_data, M/cyw43455_station.hpp
 * pack_station_data): an SDPCM header on the data channel and a BDC header before the frame,
 * padded (frame_padded), when a credit allows and the chip does not ask us to wait.
 *
 * The controlled port: a frame goes out only once the keys are set; before that the handshake's
 * EAPOL frames alone do.  Any other is refused and counted.  In an SAE association no EAPOL frame
 * goes out, the handshakes being the firmware's; not by EBUSY, for which the caller would hold the
 * frame, and those behind it, as long as the link is up.
 */
int dtv_cyw43455_send_data(struct dtv_cyw43455 *w, const uint8_t *frame, uint32_t len)
{
	uint32_t size, padded;

	if (!w->firmware_up || w->stopping) {
		return DTV_CYW43455_ENODEV;
	}
	if (frame == NULL || len < 14u || len > DTV_CYW_DATA_MAX) {
		return DTV_CYW43455_EINVAL;
	}
	if (w->sae && station_is_eapol(frame, len)) {
		w->data_blocked_tx++;
		return DTV_CYW43455_EINVAL;
	}
	if (!(station_is_eapol(frame, len) ? station_linked(w) : w->associated)) {
		w->data_blocked_tx++;
		return DTV_CYW43455_EBUSY;
	}
	if (!link_may_send(w) || (w->priority_flow & (1u << 2)) != 0u) {
		w->stats.credit_waits++;
		return DTV_CYW43455_EBUSY;
	}
	size = DTV_CYW_SDPCM_HEADER + 4u + len;
	padded = frame_padded(size);
	if (padded > DTV_CYW_BUF_TX) {
		return DTV_CYW43455_EINVAL;
	}
	sdpcm_pack(w->tx, (uint16_t)size, w->tx_sequence, DTV_CYW_SDPCM_CHANNEL_DATA);
	copy(w->tx + DTV_CYW_SDPCM_HEADER, k_bdc_data_header, 4u);
	copy(w->tx + DTV_CYW_SDPCM_HEADER + 4u, frame, len);
	zero(w->tx + size, padded - size);
	if (f2_fifo(w, true, w->tx, padded) != DTV_CYW43455_OK) {
		w->stats.io_errors++;
		return DTV_CYW43455_EIO;
	}
	w->tx_sequence++;
	w->stats.tx_frames++;
	w->stats.tx_bytes += size;
	w->stats.tx_data++;
	return DTV_CYW43455_OK;
}

int dtv_cyw43455_receive_data(struct dtv_cyw43455 *w, uint8_t *frame, uint32_t max, uint32_t *len)
{
	uint16_t count;

	if (w->data_head == w->data_tail) {
		return DTV_CYW43455_EBUSY;
	}
	count = w->data_len[w->data_head];
	if (frame == NULL || len == NULL || max < count) {
		return DTV_CYW43455_EINVAL;
	}
	copy(frame, w->data + (uint32_t)w->data_head * DTV_CYW_DATA_MAX, count);
	*len = count;
	w->data_head = (uint8_t)((w->data_head + 1u) % DTV_CYW_DATA_SLOTS);
	return DTV_CYW43455_OK;
}

uint32_t dtv_cyw43455_scan_table(struct dtv_cyw43455 *w, struct dtv_cyw43455_bss *out, uint32_t max)
{
	uint32_t count, all;

	station_lock(w);
	all = w->bss_count;
	count = all < max ? all : max;
	for (uint32_t i = 0; i < count; i++) {
		out[i] = w->bss[i];
	}
	station_unlock(w);
	return all;
}

/* ---- Stop (step 6) -------------------------------------------------------------------------- */

/*
 * The host stopped, the pins as they were and WL_REG_ON low: the chip is held in reset, and what
 * it had loaded goes with its power.  Every step is tried; the first error is answered.
 */
static int card_off(struct dtv_cyw43455 *w)
{
	int first = DTV_CYW43455_OK;

	if (w->host_configured) {
		/* As M/wifi_sdio_bcm2712.cpp ~Bcm2712Host does: the signal and status enables off,
		 * the clock stopped, the host control cleared, then the command and data lines
		 * reset. */
		wr32(w, w->host, DTV_CYW_SDHCI_INTSIGEN, 0);
		wr32(w, w->host, DTV_CYW_SDHCI_INTSTATEN, 0);
		wr32(w, w->host, DTV_CYW_SDHCI_CLOCK, 0);
		wr16(w, w->host, DTV_CYW_SDHCI_HOSTCTL1, 0);
		if (host_reset(w, 1u) != DTV_CYW43455_OK) {
			logv(w, "SDIO2 reset failed while stopping");
			first = DTV_CYW43455_EIO;
		}
		wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_CTRL, w->saved_cfg_ctrl);
		wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_PIN_SELECT, w->saved_cfg_pin_select);
		wr32(w, w->cfg, DTV_CYW_SDHCI_CFG_CQ_CAPABILITY, w->saved_cfg_cq);
		w->host_configured = false;
	}
	/* WL_REG_ON low, 50 ms, then the pins as they were: the firmware could be running. */
	(void)replace_bits(w, w->gpio, GPIO_DATA, WL_ON_BIT, 0u);
	delay_us(w, 50000u);
	pins_restore(w);
	(void)replace_bits(w, w->gpio, GPIO_ODEN, WL_ON_BIT, w->saved_gpio_oden);
	(void)replace_bits(w, w->gpio, GPIO_DIR, WL_ON_BIT, w->saved_gpio_dir);
	(void)replace_bits(w, w->gpio, GPIO_DATA, WL_ON_BIT, 0u);
	bp_invalidate(w);
	w->f2_enabled = false;
	return first;
}

/*
 * The radio off, the chip held in reset, the host stopped, the pins restored and WL_REG_ON
 * dropped (M/wifi_sdio_bcm2712.cpp ~Bcm2712Host, M/cyw43455_link.cpp set_radio_power).  Every
 * step is tried; the first error is answered.  The firmware is told to disable its radio
 * (WLC_SET_RADIO with the disable mask), then mpc (the firmware's own power control) is
 * allowed again: the chip sleeps.  WL_REG_ON low is what holds the chip in reset: it is
 * dropped last, and left low.
 */
int dtv_cyw43455_stop(struct dtv_cyw43455 *w)
{
	int first = DTV_CYW43455_OK, rc;
	bool owed;

	if (w->stopping && !w->host_configured && !w->pins_configured) {
		return DTV_CYW43455_OK; /* already stopped */
	}
	w->stopping = true;
	/* out of the network before the radio goes off, and no secret left behind: also after a
	 * restart that failed, when a network waits to be joined again and no firmware runs */
	station_end(w, DTV_CYW_REFUSED_NONE, false);
	station_lock(w);
	request_wipe(w);
	w->request_kind = STATION_REQUEST_NONE;
	owed = w->scan_owed;
	station_unlock(w);
	if (owed && !w->scan_told) {
		scan_over(w, DTV_CYW_EVENT_STATUS_ABORTED);
	}
	station_publish(w);
	if (w->firmware_up) {
		uint8_t value[4];

		store_le32(value, DTV_CYW_WLC_RADIO_OFF);
		rc = exchange(w, DTV_CYW_WLC_SET_RADIO, true, NULL, value, sizeof(value), false,
			      NULL, 0u, NULL);
		/* A firmware that no longer answers (EIO, ETIMEDOUT) is already down: the radio
		 * is off whatever it said, and WL_REG_ON low below holds the chip in reset. */
		if (rc != DTV_CYW43455_OK) {
			logv(w, "the firmware did not take the radio-off (%d): WL_REG_ON ends it",
			     rc);
			rc = DTV_CYW43455_OK;
		}
		(void)iovar_u32(w, "mpc", 1u);
		if (rc != DTV_CYW43455_OK && first == DTV_CYW43455_OK) {
			first = rc;
		}
		w->firmware_up = false;
		logv(w, "radio off");
	}
	if (w->dat1_available && w->ops->irq_disarm != NULL) {
		w->ops->irq_disarm(w->ctx);
		w->dat1_available = false;
		w->dat1_armed = false;
	}
	if (w->cccr_int_enable_saved != 0u || w->dat1_available) {
		(void)sdio_write8(w, 0u, DTV_CYW_CCCR_INT_ENABLE, w->cccr_int_enable_saved);
	}
	rc = card_off(w);
	if (rc != DTV_CYW43455_OK && first == DTV_CYW43455_OK) {
		first = rc;
	}
	logv(w, "stopped: the chip is held in reset (WL_REG_ON low)");
	return first;
}

/* ---- The card started again ----------------------------------------------------------------- */

/* What the link remembers of a firmware that no longer runs. */
static void link_forget(struct dtv_cyw43455 *w)
{
	w->firmware_up = false;
	w->gone = false;
	w->tx_sequence = 0u;
	w->tx_credit = DTV_CYW_SDPCM_CREDIT_START;
	w->last_rx_sequence = 0u;
	w->priority_flow = 0u;
	w->global_flow = false;
	w->drain = false;
	w->irq_held = 0u;
	w->scan_version_known = false;
	w->firmware_supplicant = false;
	w->firmware_password = 0u;
	w->radio_off = false; /* it starts with the radio on: station_radio puts it off again */
}

/*
 * The card off and on, its firmware loaded again (P/wifi_native_boot.cpp restart_firmware and
 * sdio_bcm2712.cpp restart, commit 0a64020).  card_lost told already what ended.  The interrupt's
 * handler was registered once, by dtv_cyw43455_identify, and the kernel takes no second one for
 * the line: the pass that failed left it masked, and it is unmasked when the firmware is up.
 * Bluetooth's half of the chip has an enable of its own (BT_ON) and is not touched.
 *
 * Pectin starts it again however often it stops.  A firmware that halts each time it runs would
 * have the radio come and go for ever: three times in a row are enough here.
 */
int dtv_cyw43455_restart(struct dtv_cyw43455 *w, const char *country)
{
	uint8_t address[6];
	char chosen[2] = {w->country[0], w->country[1]};
	int rc;

	if (!w->firmware_up || w->stopping || !w->gone) {
		return DTV_CYW43455_EINVAL;
	}
	if (now_us(w) - w->started_us >= DTV_CYW_RESTART_STEADY_US) {
		w->restarts = 0u;
	}
	if (w->restarts >= DTV_CYW_RESTART_MAX) {
		logv(w, "the card stopped again after %u restarts: it stays off", w->restarts);
		return DTV_CYW43455_EBUSY;
	}
	w->restarts++;
	logv(w, "the card is started again (%u of %u)", w->restarts, DTV_CYW_RESTART_MAX);
	copy(address, w->mac, sizeof(address));
	(void)card_off(w);
	link_forget(w);
	/* A link that failed in traffic, though it had passed its test: at high speed from here to
	 * the restart of the machine, as Project Malum's driver.  Three failures in a row would
	 * leave a board without Wi-Fi that high speed serves. */
	w->ddr50_failed = w->ddr50_failed || w->ddr50_lost;
	w->ddr50_lost = false;
	rc = host_init(w);
	if (rc == DTV_CYW43455_OK) {
		rc = chip_identify(w);
	}
	if (rc == DTV_CYW43455_OK) {
		rc = dtv_cyw43455_download(w, country);
	}
	if (rc != DTV_CYW43455_OK) {
		return rc;
	}
	/* What macOS had chosen, unless it chose again meanwhile: the next pass asks for it. */
	station_lock(w);
	if (w->countries != 0u && w->request_country[0] == 0) {
		w->request_country[0] = chosen[0];
		w->request_country[1] = chosen[1];
	}
	if (!w->request_address_set && !same_bytes(address, w->mac, sizeof(address))) {
		copy(w->request_address, address, sizeof(address));
		w->request_address_set = true;
	}
	station_unlock(w);
	logv(w, "the card runs again");
	return DTV_CYW43455_OK;
}

/* ---- Init, identify ------------------------------------------------------------------------- */

int dtv_cyw43455_init(struct dtv_cyw43455 *w, const struct dtv_cyw43455_ops *ops, void *ctx,
		      uint8_t *rx, uint8_t *tx, uint8_t *glom, uint8_t *chunk, uint8_t *data)
{
	uint32_t revision = 0;

	if (w == NULL || ops == NULL || rx == NULL || tx == NULL || glom == NULL || chunk == NULL ||
	    data == NULL || ops->map == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    ops->rd16 == NULL || ops->wr16 == NULL || ops->sleep_us == NULL ||
	    ops->now_us == NULL || ops->blob == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	w->ops = ops;
	w->ctx = ctx;
	w->rx = rx;
	w->tx = tx;
	w->glom = glom;
	w->chunk = chunk;
	w->data = data;
	/* The BCM2712 stepping decides the pin table (M/board_info.hpp is_bcm2712_d0): the
	 * firmware's board revision word, its model in bits 11:4 and the PCB revision in 3:0. */
	w->stepping_d0 = true; /* the board of the bench is D0: the default when unknown */
	if (ops->board_revision != NULL && ops->board_revision(w->ctx, &revision) == 0) {
		bool d0;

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
		w->stepping_d0 = d0;
	}
	w->tx_credit = DTV_CYW_SDPCM_CREDIT_START;
	w->bp_window_valid = false;
	return DTV_CYW43455_OK;
}

int dtv_cyw43455_identify(struct dtv_cyw43455 *w)
{
	int rc;

	if (w->ops == NULL) {
		return DTV_CYW43455_EINVAL;
	}
	w->host = w->ops->map(w->ctx, DTV_CYW_HOST_PA, DTV_CYW_HOST_SIZE);
	w->cfg = w->ops->map(w->ctx, DTV_CYW_CFG_PA, DTV_CYW_CFG_SIZE);
	w->pinctrl = w->ops->map(w->ctx, DTV_CYW_PINCTRL_PA, DTV_CYW_PINCTRL_SIZE);
	w->gpio = w->ops->map(w->ctx, DTV_CYW_GPIO_PA, DTV_CYW_GPIO_SIZE);
	if (w->host == NULL || w->cfg == NULL || w->pinctrl == NULL || w->gpio == NULL) {
		logv(w, "SDIO2, its pins or its GPIO could not be mapped: not a Pi 5");
		return DTV_CYW43455_ENODEV;
	}
	logv(w, "SDIO2 host %llx, pins %llx, GPIO %llx: mapped", DTV_CYW_HOST_PA,
	     DTV_CYW_PINCTRL_PA, DTV_CYW_GPIO_PA);
	rc = host_init(w);
	if (rc != DTV_CYW43455_OK) {
		(void)dtv_cyw43455_stop(w);
		return rc;
	}
	rc = chip_identify(w);
	if (rc != DTV_CYW43455_OK) {
		(void)dtv_cyw43455_stop(w);
		return rc;
	}
	/* The card interrupt: the kernel's line, if it gives one; the card's side is enabled
	 * once the firmware is up (the firmware asserts it). */
	if (w->ops->irq_arm != NULL) {
		w->dat1_available = w->ops->irq_arm(w->ctx) == 0;
		if (w->dat1_available && w->ops->irq_mask != NULL) {
			w->dat1_armed = false;
			w->ops->irq_mask(w->ctx); /* masked until the firmware is up */
		}
	}
	return DTV_CYW43455_OK;
}
