/*
 * GPU (V3D 7.1, VideoCore VII) probe of the test payload, for open question
 * Q56 on the Raspberry Pi 5. The stub calls gpuprobe_run() when built with
 * -DPROBE_GPU (scripts/mktestpayload.sh, VARIANT=gpu or VARIANT=gpu-power).
 *
 * Without -DPROBE_GPU_POWER (VARIANT=gpu), the probe reads the PM domain
 * registers, queries the firmware mailbox with GET property tags only, and
 * reads V3D identification registers only if power, reset, and clock all
 * read up. With -DPROBE_GPU_POWER (VARIANT=gpu-power), when the GPU is not
 * already up, it brings it up following Linux's order (GRAFX power domain,
 * V3D reset deassert, clock 5 enable, SMS clear-power-off and reset) before
 * reading the identification registers. It never sends SET_CLOCK_RATE or any
 * SET tag other than SET_CLOCK_STATE {5, 1}.
 *
 * Discipline, following bootloader/test/probe.c:
 * - Every register read or write prints its label before touching MMIO, so
 *   a bus hang names the offending register on the serial line.
 * - Least risky blocks come first: PM, then mailbox, then SMS, then hub and
 *   core0. Every poll is bounded by CNTVCT_EL0 / CNTFRQ_EL0.
 * - The stub runs at EL1 with MMU and caches off (-mstrict-align,
 *   -mgeneral-regs-only): all MMIO and mailbox buffer accesses are aligned
 *   32-bit volatile accesses, with no memcpy or memset.
 * - The stub is linked at 0xfffffff007004000 but runs from physical RAM, so
 *   the mailbox buffer's address is taken at run time (PC-relative adrp/add),
 *   never in a static initializer, and refused unless 16-byte aligned below
 *   0x40000000.
 *
 * Hardware sources: Raspberry Pi Linux branch rpi-6.18.y at commit
 * f8b8166895782b81d2e3fb5cc08ee0320298bd98, cited as `L/...` below, and
 * docs/hardware/pi5.md ("Address map") / docs/facts.md. Offsets and bit
 * positions are architectural facts; all code here is original.
 */

#include "gpuprobe.h"
#include "board.h"
#include "pl011.h"

#include <stdint.h>

#if !defined(BOARD_RASPBERRY_PI_5)
#error "gpuprobe.c: V3D 7.1 probe is only supported for BOARD_RASPBERRY_PI_5"
#endif

/*
 * CPU physical addresses of the BCM2712 blocks touched by this probe.
 * The `soc` bus maps bus 0x00000000 to CPU 0x10_00000000
 * (L/arch/arm64/boot/dts/broadcom/bcm2712.dtsi:197-199; docs/facts.md:25-26;
 * docs/hardware/pi5.md:26-27).
 */
#define GPU_PM_BASE 0x107D200000UL	  /* watchdog@7d200000, size 0x604, dtsi:254-261 */
#define GPU_MBOX_BASE 0x107C013880UL	  /* mailbox@7c013880, dtsi:237-242 */
#define GPU_V3D_HUB_BASE 0x1002000000UL	  /* gpu@1002000000 hub, size 0x4000, dtsi:650-655 */
#define GPU_V3D_CORE0_BASE 0x1002008000UL /* gpu@1002000000 core0, size 0x6000, dtsi:650-655 */
#define GPU_V3D_SMS_BASE 0x1002030800UL	  /* gpu@1002000000 sms, size 0x700, dtsi:650-655 */

/*
 * PM block (L/drivers/pmdomain/bcm/bcm2835-power.c:80-112).
 * Reads have no side effect; every write must OR PM_PASSWORD into bits 31:24.
 */
enum {
	PM_IMAGE = 0x108U,	/* :80 */
	PM_GRAFX = 0x10CU,	/* :81 */
	PM_GRAFX_2712 = 0x304U, /* :83 */
};

#define PM_POWUP (1U << 0)	  /* :84 */
#define PM_POWOK (1U << 1)	  /* :85 */
#define PM_ISPOW (1U << 2)	  /* :86 */
#define PM_MEMREP (1U << 3)	  /* :87 */
#define PM_MRDONE (1U << 4)	  /* :88 */
#define PM_ISFUNC (1U << 5)	  /* :89 */
#define PM_V3DRSTN (1U << 6)	  /* :90, active-low reset: 1 = deasserted */
#define PM_ENAB (1U << 12)	  /* :96 */
#define PM_INRUSH_SHIFT 13U	  /* :97 */
#define PM_INRUSH_MASK (3U << 13) /* :98, inrush 0 (3.5 mA) .. 3 (20 mA) */
#define PM_PASSWORD 0x5A000000U	  /* :102, :112 */

/*
 * A domain is up when POWUP, ISPOW and ISFUNC are set. Linux takes POWUP
 * alone for "already powered on by the fw" (bcm2835-power.c:227-229), and
 * ISPOW and ISFUNC are the last two steps of its sequence. POWOK is not part
 * of it: on the board (2026-12-08, logs/uart_20261208-020143.log) the
 * firmware leaves PM_GRAFX at 0x706d, POWUP ISPOW ISFUNC set and POWOK clear.
 */
#define PM_GRAFX_UP_MASK (PM_POWUP | PM_ISPOW | PM_ISFUNC)

/*
 * Firmware mailbox (L/drivers/mailbox/bcm2835-mailbox.c:30-53;
 * L/drivers/firmware/raspberrypi.c:21,24,95-121;
 * L/include/soc/bcm2835/raspberrypi-firmware.h:15-16,21-34,38-86,165-170;
 * L/drivers/clk/bcm/clk-raspberrypi.c:40-41,187-189).
 */
enum {
	MBOX_MAIL0_RD = 0x00U,	/* firmware answers */
	MBOX_MAIL0_STA = 0x18U, /* receive FIFO status */
	MBOX_MAIL1_WRT = 0x20U, /* host requests */
	MBOX_MAIL1_STA = 0x38U, /* transmit FIFO status */
};

#define MBOX_STA_FULL (1U << 31)
#define MBOX_STA_EMPTY (1U << 30)
#define MBOX_CH_PROP 8U

#define MBOX_REQ_CODE 0x00000000U
#define MBOX_RESP_OK 0x80000000U
#define MBOX_TAG_RESP_BIT (1U << 31)
#define MBOX_TAG_END 0x00000000U

#define MBOX_PHYS_LIMIT 0x40000000UL
#define MBOX_BUF_WORDS 16U

enum {
	TAG_GET_FIRMWARE_REV = 0x00000001U,
	TAG_GET_BOARD_MODEL = 0x00010001U,
	TAG_GET_CLOCK_STATE = 0x00030001U,
	TAG_GET_CLOCK_RATE = 0x00030002U,
	TAG_GET_MAX_CLOCK_RATE = 0x00030004U,
	TAG_GET_MIN_CLOCK_RATE = 0x00030007U,
	TAG_GET_CLOCK_MEASURED = 0x00030047U,
#ifdef PROBE_GPU_POWER
	/*
	 * The only SET tag ever permitted in this probe: enable clock 5 when
	 * it reads disabled. SET_CLOCK_RATE (0x00038002) is deliberately absent:
	 * the GPU stays at the firmware's rate.
	 */
	TAG_SET_CLOCK_STATE = 0x00038001U,
#endif
};

/*
 * RPI_FIRMWARE_V3D_CLK_ID = 5 (raspberrypi-firmware.h:165-170;
 * L/arch/arm64/boot/dts/broadcom/bcm2712-ds.dtsi:396-398).
 */
#define V3D_CLK_ID 5U
#define CLK_STATE_ON (1U << 0)	    /* clk-raspberrypi.c:40 */
#define CLK_STATE_MISSING (1U << 1) /* clk-raspberrypi.c:41: clock does not exist */

/*
 * V3D 7.1 registers (L/drivers/gpu/drm/v3d/v3d_regs.h:31-60,209-238,518-542;
 * v3d_drv.h:297-301; v3d_power.c:11-27,76-95; v3d_gem.c:114-127).
 */
enum {
	/* Hub (GPU_V3D_HUB_BASE) */
	V3D_HUB_AXICFG = 0x0000U,
	V3D_HUB_UIFCFG = 0x0004U,
	V3D_HUB_IDENT0 = 0x0008U,
	V3D_HUB_IDENT1 = 0x000CU,
	V3D_HUB_IDENT2 = 0x0010U,
	V3D_HUB_IDENT3 = 0x0014U,
	V3D_MMU_DEBUG_INFO = 0x1238U,

	/* Core 0 (GPU_V3D_CORE0_BASE) */
	V3D_CTL_IDENT0 = 0x0000U,
	V3D_CTL_IDENT1 = 0x0004U,
	V3D_CTL_IDENT2 = 0x0008U,

	/* SMS (GPU_V3D_SMS_BASE) */
	V3D_SMS_REE_CS = 0x000U,
	V3D_SMS_TEE_CS = 0x400U,
};

#define V3D_SMS_STATE_MASK 0xFU
#define V3D_SMS_TEE_CLEAR_POWER_OFF (1U << 29)
#define V3D_SMS_TEE_POWER_OFF (1U << 30)

#define V3D_SMS_IDLE 0x0U
#define V3D_SMS_RESET_CMD 0x4U
#define V3D_SMS_ISOLATING_FOR_RESET 0xAU
#define V3D_SMS_RESETTING 0xBU
#define V3D_SMS_ISOLATING_FOR_POWER_OFF 0xCU
#define V3D_SMS_POWER_OFF_STATE 0xDU

/* Poll timeouts in microseconds. */
#define TIMEOUT_MBOX_US 1000000ULL /* 1 s; Linux allows seconds */
#define TIMEOUT_POWOK_US 3ULL	   /* bcm2835-power.c:232 */
#define TIMEOUT_MRDONE_US 100ULL   /* Linux allows 1 us; we allow 100 us */
#define TIMEOUT_SMS_US 100000ULL   /* 100 ms; v3d_power.c:11-27 */

#ifndef GPUPROBE_HOST
static inline uint32_t gpu_read32(uintptr_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void gpu_write32(uintptr_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

static inline uint64_t gpu_counter(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
	return value;
}

static inline uint64_t gpu_counter_hz(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
	return value;
}

static inline void gpu_dsb(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uintptr_t gpu_mbox_phys(volatile uint32_t *buf)
{
	return (uintptr_t)buf;
}
#endif /* !GPUPROBE_HOST */

/*
 * Property mailbox message buffer, 16-byte aligned. Its address is computed at
 * run time via gpu_mbox_phys(mbox_buf) (PC-relative adrp/add under -fno-pic)
 * and never stored in a static initializer.
 *
 * Non-zero initialized so it lives in .data rather than .bss: stub.S clears
 * .bss using linked virtual addresses (`ldr x1, =__bss_start`) while the MMU
 * is off, which is only a no-op when .bss is empty, and objcopy -O binary
 * includes .data inside stub.bin's loaded RAM image.
 */
static uint32_t mbox_buf[MBOX_BUF_WORDS] __attribute__((aligned(16))) = {1U};

/* --- UART formatting helpers (pl011_puts and pl011_put_hex only) --- */

static void put_block(const char *block, uintptr_t base)
{
	pl011_puts(PL011_BASE, block);
	pl011_put_hex(PL011_BASE, base);
	pl011_puts(PL011_BASE, "\n");
}

static void put_start(const char *name)
{
	pl011_puts(PL011_BASE, name);
	pl011_puts(PL011_BASE, ": ");
}

static void put_hex_nl(uint64_t value)
{
	pl011_put_hex(PL011_BASE, (uintptr_t)value);
	pl011_puts(PL011_BASE, "\n");
}

static void put_u64_dec(uint64_t n)
{
	char buf[24];
	unsigned int i = sizeof(buf) - 1U;

	buf[i] = '\0';
	do {
		i--;
		buf[i] = (char)('0' + (n % 10ULL));
		n /= 10ULL;
	} while (n != 0ULL);
	pl011_puts(PL011_BASE, &buf[i]);
}

/* Print label before the 32-bit read so a hang names the register. */
static uint32_t read_and_print(const char *label, uintptr_t addr)
{
	uint32_t val;

	put_start(label);
	val = gpu_read32(addr);
	put_hex_nl(val);
	return val;
}

/* --- Timer conversion helpers --- */

static uint64_t ticks_for_us(uint64_t us)
{
	uint64_t hz = gpu_counter_hz();
	uint64_t ticks;

	if (hz == 0ULL) {
		return us > 0ULL ? us : 1ULL;
	}
	if (us > UINT64_MAX / hz) {
		ticks = (us / 1000000ULL) * hz;
	} else {
		ticks = (hz * us + 999999ULL) / 1000000ULL;
	}
	return ticks > 0ULL ? ticks : 1ULL;
}

#ifdef PROBE_GPU_POWER
static uint64_t elapsed_us(uint64_t start, uint64_t now)
{
	uint64_t delta = now - start;
	uint64_t hz = gpu_counter_hz();

	if (hz == 0ULL) {
		return delta;
	}
	if (delta > UINT64_MAX / 1000000ULL) {
		return (delta / hz) * 1000000ULL;
	}
	return (delta * 1000000ULL) / hz;
}
#endif

/* --- Step 1: PM block --- */

static void decode_pm(uint32_t grafx, uint32_t grafx_2712)
{
	int any = 0;

	pl011_puts(PL011_BASE, "PM_GRAFX bits:");
	if ((grafx & PM_POWUP) != 0U) {
		pl011_puts(PL011_BASE, " POWUP");
		any = 1;
	}
	if ((grafx & PM_POWOK) != 0U) {
		pl011_puts(PL011_BASE, " POWOK");
		any = 1;
	}
	if ((grafx & PM_ISPOW) != 0U) {
		pl011_puts(PL011_BASE, " ISPOW");
		any = 1;
	}
	if ((grafx & PM_ISFUNC) != 0U) {
		pl011_puts(PL011_BASE, " ISFUNC");
		any = 1;
	}
	if (!any) {
		pl011_puts(PL011_BASE, " none");
	}
	pl011_puts(PL011_BASE, "\n");

	pl011_puts(PL011_BASE, "PM_GRAFX_2712 bits:");
	if ((grafx_2712 & PM_V3DRSTN) != 0U) {
		pl011_puts(PL011_BASE, " V3DRSTN");
	} else {
		pl011_puts(PL011_BASE, " none");
	}
	pl011_puts(PL011_BASE, "\n");
}

static void probe_pm(uint32_t *grafx_out, uint32_t *grafx_2712_out)
{
	uint32_t grafx;
	uint32_t grafx_2712;

	put_block("gpu: pm ", GPU_PM_BASE);
	grafx = read_and_print("PM_GRAFX", GPU_PM_BASE + PM_GRAFX);
	grafx_2712 = read_and_print("PM_GRAFX_2712", GPU_PM_BASE + PM_GRAFX_2712);
	(void)read_and_print("PM_IMAGE", GPU_PM_BASE + PM_IMAGE);
	decode_pm(grafx, grafx_2712);

	*grafx_out = grafx;
	*grafx_2712_out = grafx_2712;
}

/* --- Step 2: Firmware mailbox (property channel 8) --- */

/*
 * Send one property tag in mbox_buf and wait for the firmware answer.
 * Returns 1 if the mailbox answered with a matching channel-8 word (caller
 * still checks resp_status == MBOX_RESP_OK), or 0 on timeout/mismatch.
 */
static int mbox_property(const char *label, uintptr_t buf_addr, uint32_t tag, uint32_t nwords,
			 const uint32_t *req, uint32_t *resp_status, uint32_t *tag_resp,
			 uint32_t *out, int print_hz)
{
	volatile uint32_t *buf = mbox_buf;
	uint32_t i;
	uint32_t msg;
	uint32_t sta;
	uint32_t reply;
	uint64_t start;
	uint64_t limit = ticks_for_us(TIMEOUT_MBOX_US);

	put_start(label);

	/*
	 * Buffer layout (L/drivers/firmware/raspberrypi.c:95-121,
	 * raspberrypi-firmware.h:15-16,21-34):
	 *   [0] total size in bytes, [1] request code 0,
	 *   [2] tag id, [3] value-buffer size in bytes, [4] 0 on request,
	 *   [5 .. 5+nwords-1] value words, [5+nwords] end tag 0.
	 * Word-by-word volatile stores avoid memcpy/memset under -mstrict-align.
	 */
	buf[0] = (6U + nwords) * 4U;
	buf[1] = MBOX_REQ_CODE;
	buf[2] = tag;
	buf[3] = nwords * 4U;
	buf[4] = 0U;
	for (i = 0; i < nwords; i++) {
		buf[5U + i] = req[i];
	}
	buf[5U + nwords] = MBOX_TAG_END;

	/* Wait for space in MAIL1 TX FIFO. */
	start = gpu_counter();
	for (;;) {
		sta = gpu_read32(GPU_MBOX_BASE + MBOX_MAIL1_STA);
		if ((sta & MBOX_STA_FULL) == 0U) {
			break;
		}
		if ((gpu_counter() - start) >= limit) {
			pl011_puts(PL011_BASE, "timeout tx MAIL1_STA=");
			put_hex_nl(sta);
			return 0;
		}
	}

	msg = (uint32_t)((buf_addr & ~0xFU) | MBOX_CH_PROP);
	gpu_dsb();
	gpu_write32(GPU_MBOX_BASE + MBOX_MAIL1_WRT, msg);

	/* Wait for the firmware's answer in MAIL0 RX FIFO. */
	start = gpu_counter();
	for (;;) {
		sta = gpu_read32(GPU_MBOX_BASE + MBOX_MAIL0_STA);
		if ((sta & MBOX_STA_EMPTY) == 0U) {
			break;
		}
		if ((gpu_counter() - start) >= limit) {
			pl011_puts(PL011_BASE, "timeout rx MAIL0_STA=");
			put_hex_nl(sta);
			return 0;
		}
	}

	reply = gpu_read32(GPU_MBOX_BASE + MBOX_MAIL0_RD);
	gpu_dsb();

	if (reply != msg) {
		pl011_puts(PL011_BASE, "mismatch MAIL0_RD=");
		pl011_put_hex(PL011_BASE, reply);
		pl011_puts(PL011_BASE, " expected=");
		put_hex_nl(msg);
		return 0;
	}

	*resp_status = buf[1];
	*tag_resp = buf[4];
	for (i = 0; i < nwords; i++) {
		out[i] = buf[5U + i];
	}

	pl011_puts(PL011_BASE, "status ");
	pl011_put_hex(PL011_BASE, *resp_status);
	pl011_puts(PL011_BASE, " tag ");
	pl011_put_hex(PL011_BASE, *tag_resp);
	for (i = 0; i < nwords; i++) {
		pl011_puts(PL011_BASE, " val");
		put_u64_dec(i);
		pl011_puts(PL011_BASE, " ");
		pl011_put_hex(PL011_BASE, out[i]);
	}
	if (print_hz && nwords >= 2U) {
		pl011_puts(PL011_BASE, " (");
		put_u64_dec(out[1]);
		pl011_puts(PL011_BASE, " Hz)");
	}
	pl011_puts(PL011_BASE, "\n");
	return 1;
}

static int query_clock_state(uintptr_t buf_addr, int *clk_known, int *clk_enabled)
{
	uint32_t req[2] = {V3D_CLK_ID, 0U};
	uint32_t out[2] = {0U, 0U};
	uint32_t status = 0U;
	uint32_t tag_resp = 0U;

	if (!mbox_property("GET_CLOCK_STATE", buf_addr, TAG_GET_CLOCK_STATE, 2U, req, &status,
			   &tag_resp, out, 0)) {
		*clk_known = 0;
		*clk_enabled = 0;
		return 0;
	}
	if (status == MBOX_RESP_OK && (tag_resp & MBOX_TAG_RESP_BIT) != 0U &&
	    (tag_resp & ~MBOX_TAG_RESP_BIT) >= 8U) {
		*clk_known = 1;
		*clk_enabled =
		    ((out[1] & CLK_STATE_ON) != 0U && (out[1] & CLK_STATE_MISSING) == 0U) ? 1 : 0;
	} else {
		*clk_known = 0;
		*clk_enabled = 0;
	}
	return 1;
}

/*
 * The rate in Hz of the last answer of query_clock_rate_tag(), 0 when none.
 * In .data, like mbox_buf: stub.S clears .bss at its link address with the
 * MMU off, which faults unless .bss is empty (logs/uart_20261208-020445.log).
 */
#ifdef GPUPROBE_HOST
static uint32_t last_clock_hz;
#else
static uint32_t last_clock_hz __attribute__((section(".data")));
#endif

static int query_clock_rate_tag(const char *label, uintptr_t buf_addr, uint32_t tag)
{
	uint32_t req[2] = {V3D_CLK_ID, 0U};
	uint32_t out[2] = {0U, 0U};
	uint32_t status = 0U;
	uint32_t tag_resp = 0U;
	int ok;

	ok = mbox_property(label, buf_addr, tag, 2U, req, &status, &tag_resp, out, 1);
	last_clock_hz = (ok && status == MBOX_RESP_OK) ? out[1] : 0U;
	return ok;
}

static void probe_mailbox(uintptr_t *buf_addr_out, int *mbox_ok, int *clk_known, int *clk_enabled)
{
	uintptr_t buf_addr = gpu_mbox_phys(mbox_buf);
	uint32_t req1[1] = {0U};
	uint32_t out1[1] = {0U};
	uint32_t status = 0U;
	uint32_t tag_resp = 0U;

	*buf_addr_out = buf_addr;
	*mbox_ok = 0;
	*clk_known = 0;
	*clk_enabled = 0;

	put_block("gpu: mailbox ", GPU_MBOX_BASE);
	pl011_puts(PL011_BASE, "mbox_buf: ");
	put_hex_nl(buf_addr);

	if ((buf_addr & 0xFU) != 0U || buf_addr >= MBOX_PHYS_LIMIT) {
		pl011_puts(PL011_BASE,
			   "gpu: mailbox skipped: buffer not 16-byte aligned below 0x40000000\n");
		return;
	}

	if (!mbox_property("GET_FIRMWARE_REVISION", buf_addr, TAG_GET_FIRMWARE_REV, 1U, req1,
			   &status, &tag_resp, out1, 0)) {
		pl011_puts(PL011_BASE, "gpu: mailbox not answering (no clock state)\n");
		return;
	}
	if (!mbox_property("GET_BOARD_MODEL", buf_addr, TAG_GET_BOARD_MODEL, 1U, req1, &status,
			   &tag_resp, out1, 0)) {
		pl011_puts(PL011_BASE, "gpu: mailbox stopped answering (no clock state)\n");
		return;
	}
	if (!query_clock_state(buf_addr, clk_known, clk_enabled)) {
		pl011_puts(PL011_BASE, "gpu: mailbox stopped answering (no clock state)\n");
		return;
	}
	if (!query_clock_rate_tag("GET_CLOCK_RATE", buf_addr, TAG_GET_CLOCK_RATE)) {
		return;
	}
	if (!query_clock_rate_tag("GET_MAX_CLOCK_RATE", buf_addr, TAG_GET_MAX_CLOCK_RATE)) {
		return;
	}
	if (!query_clock_rate_tag("GET_MIN_CLOCK_RATE", buf_addr, TAG_GET_MIN_CLOCK_RATE)) {
		return;
	}
	if (!query_clock_rate_tag("GET_CLOCK_MEASURED", buf_addr, TAG_GET_CLOCK_MEASURED)) {
		return;
	}
	*mbox_ok = 1;
}

#ifdef PROBE_GPU_POWER
/* --- Step 3 (gpu-power variant only): Linux bring-up sequence --- */

static void write_and_print(const char *name, uintptr_t addr, uint32_t val)
{
	pl011_puts(PL011_BASE, "write ");
	pl011_puts(PL011_BASE, name);
	pl011_puts(PL011_BASE, " ");
	put_hex_nl(val);
	gpu_write32(addr, val);
}

static void pm_write(const char *name, uint32_t offset, uint32_t val)
{
	write_and_print(name, GPU_PM_BASE + offset, val | PM_PASSWORD);
}

static void print_poll_result(const char *label, int ok, uint32_t val, uint64_t us)
{
	pl011_puts(PL011_BASE, "poll ");
	pl011_puts(PL011_BASE, label);
	pl011_puts(PL011_BASE, ok ? ": ok " : ": timeout ");
	pl011_put_hex(PL011_BASE, val);
	pl011_puts(PL011_BASE, " (");
	put_u64_dec(us);
	pl011_puts(PL011_BASE, " us)\n");
}

static int poll_pm_bit(const char *label, uint32_t offset, uint32_t mask, uint64_t timeout_us,
		       uint32_t *last_out)
{
	uint64_t start = gpu_counter();
	uint64_t limit = ticks_for_us(timeout_us);
	uint32_t val;

	for (;;) {
		val = gpu_read32(GPU_PM_BASE + offset);
		if ((val & mask) != 0U) {
			print_poll_result(label, 1, val, elapsed_us(start, gpu_counter()));
			*last_out = val;
			return 1;
		}
		if ((gpu_counter() - start) >= limit) {
			print_poll_result(label, 0, val, elapsed_us(start, gpu_counter()));
			*last_out = val;
			return 0;
		}
	}
}

/*
 * Power on GRAFX (L/drivers/pmdomain/bcm/bcm2835-power.c:214-276, :377-378).
 * Linux continues raising the inrush limit through step 3 even after POWOK is
 * asserted; we stop at the first inrush step that achieves POWOK (gentler).
 */
static int power_on_grafx(uint32_t *grafx_io)
{
	uint32_t val = *grafx_io;
	uint32_t polled = 0U;
	uint32_t inrush;
	int powok = 0;

	if ((val & PM_POWUP) != 0U) {
		pl011_puts(PL011_BASE, "PM_GRAFX: POWUP already set, leaving domain as-is\n");
		return 1;
	}

	for (inrush = 0U; inrush <= 3U; inrush++) {
		val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		val = (val & ~PM_INRUSH_MASK) | (inrush << PM_INRUSH_SHIFT) | PM_POWUP;
		pm_write("PM_GRAFX", PM_GRAFX, val);
		if (poll_pm_bit("PM_GRAFX.POWOK", PM_GRAFX, PM_POWOK, TIMEOUT_POWOK_US, &polled)) {
			powok = 1;
			break;
		}
	}

	if (!powok) {
		val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		pm_write("PM_GRAFX", PM_GRAFX, val & ~(PM_POWUP | PM_INRUSH_MASK));
		*grafx_io = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		pl011_puts(PL011_BASE, "gpu: power failed: PM_GRAFX POWOK timeout (undone)\n");
		return 0;
	}

	val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
	pm_write("PM_GRAFX", PM_GRAFX, val | PM_ISPOW);

	val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
	pm_write("PM_GRAFX", PM_GRAFX, val | PM_MEMREP);

	/* Linux allows 1 us for MRDONE; we allow 100 us and log elapsed time. */
	if (!poll_pm_bit("PM_GRAFX.MRDONE", PM_GRAFX, PM_MRDONE, TIMEOUT_MRDONE_US, &polled)) {
		val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		pm_write("PM_GRAFX", PM_GRAFX, val & ~PM_ISPOW);
		val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		pm_write("PM_GRAFX", PM_GRAFX, val & ~(PM_POWUP | PM_INRUSH_MASK));
		*grafx_io = gpu_read32(GPU_PM_BASE + PM_GRAFX);
		pl011_puts(PL011_BASE, "gpu: power failed: PM_GRAFX MRDONE timeout (undone)\n");
		return 0;
	}

	val = gpu_read32(GPU_PM_BASE + PM_GRAFX);
	pm_write("PM_GRAFX", PM_GRAFX, val | PM_ISFUNC);

	*grafx_io = gpu_read32(GPU_PM_BASE + PM_GRAFX);
	return 1;
}

/*
 * SMS bring-up (L/drivers/gpu/drm/v3d/v3d_power.c:11-27,76-95;
 * v3d_gem.c:114-127): clear power-off in TEE_CS and wait for IDLE, then
 * issue reset (0x4) in REE_CS and wait until neither isolating nor resetting.
 */
static int bring_up_sms(void)
{
	uint64_t start;
	uint64_t limit = ticks_for_us(TIMEOUT_SMS_US);
	uint32_t val;

	write_and_print("V3D_SMS_TEE_CS", GPU_V3D_SMS_BASE + V3D_SMS_TEE_CS,
			V3D_SMS_TEE_CLEAR_POWER_OFF);
	start = gpu_counter();
	for (;;) {
		val = gpu_read32(GPU_V3D_SMS_BASE + V3D_SMS_TEE_CS);
		if ((val & V3D_SMS_STATE_MASK) == V3D_SMS_IDLE) {
			print_poll_result("V3D_SMS_TEE_CS.IDLE", 1, val,
					  elapsed_us(start, gpu_counter()));
			break;
		}
		if ((gpu_counter() - start) >= limit) {
			print_poll_result("V3D_SMS_TEE_CS.IDLE", 0, val,
					  elapsed_us(start, gpu_counter()));
			pl011_puts(PL011_BASE, "gpu: power failed: TEE_CS did not reach IDLE\n");
			return 0;
		}
	}

	write_and_print("V3D_SMS_REE_CS", GPU_V3D_SMS_BASE + V3D_SMS_REE_CS, V3D_SMS_RESET_CMD);
	start = gpu_counter();
	for (;;) {
		uint32_t st;

		val = gpu_read32(GPU_V3D_SMS_BASE + V3D_SMS_REE_CS);
		st = val & V3D_SMS_STATE_MASK;
		if (st != V3D_SMS_ISOLATING_FOR_RESET && st != V3D_SMS_RESETTING) {
			print_poll_result("V3D_SMS_REE_CS.RESET", 1, val,
					  elapsed_us(start, gpu_counter()));
			break;
		}
		if ((gpu_counter() - start) >= limit) {
			print_poll_result("V3D_SMS_REE_CS.RESET", 0, val,
					  elapsed_us(start, gpu_counter()));
			pl011_puts(PL011_BASE, "gpu: power failed: REE_CS reset timeout\n");
			return 0;
		}
	}
	return 1;
}

static void probe_power(uint32_t *grafx_io, uint32_t *grafx_2712_io, uintptr_t buf_addr,
			int mbox_ok, int *clk_known, int *clk_enabled)
{
	int pm_up = ((*grafx_io & PM_GRAFX_UP_MASK) == PM_GRAFX_UP_MASK);
	int rst_up = ((*grafx_2712_io & PM_V3DRSTN) != 0U);

	pl011_puts(PL011_BASE, "gpu: power\n");

	/*
	 * If PM, reset and clock are all already up, check SMS TEE_CS: if it is
	 * already IDLE, do no PM write, no SET mailbox tag, and no SMS write.
	 */
	if (pm_up && rst_up && *clk_known && *clk_enabled) {
		uint32_t tee = read_and_print("V3D_SMS_TEE_CS", GPU_V3D_SMS_BASE + V3D_SMS_TEE_CS);

		if ((tee & V3D_SMS_STATE_MASK) == V3D_SMS_IDLE) {
			pl011_puts(PL011_BASE, "gpu: power already up\n");
			return;
		}
	}

	/* 1. GRAFX power domain. */
	if (!power_on_grafx(grafx_io)) {
		return;
	}

	/*
	 * 2. GRAFX_V3D child domain on BCM2712 (no ASB, no PM clock):
	 * deassert reset by setting PM_V3DRSTN in PM_GRAFX_2712
	 * (bcm2835-power.c:284-330, :380-384, :512).
	 */
	if ((*grafx_2712_io & PM_V3DRSTN) == 0U) {
		uint32_t val = gpu_read32(GPU_PM_BASE + PM_GRAFX_2712);

		pm_write("PM_GRAFX_2712", PM_GRAFX_2712, val | PM_V3DRSTN);
		*grafx_2712_io = gpu_read32(GPU_PM_BASE + PM_GRAFX_2712);
	}

	if ((*grafx_io & PM_GRAFX_UP_MASK) != PM_GRAFX_UP_MASK ||
	    (*grafx_2712_io & PM_V3DRSTN) == 0U) {
		pl011_puts(PL011_BASE, "gpu: power failed: PM domain or reset still not up\n");
		return;
	}

	/*
	 * 3. Enable V3D clock 5 if it reads disabled. Never send SET_CLOCK_RATE:
	 * the GPU stays at the firmware's rate.
	 */
	if (!mbox_ok || !(*clk_known)) {
		pl011_puts(PL011_BASE, "gpu: power failed: mailbox unavailable for clock\n");
		return;
	}
	if (!(*clk_enabled)) {
		uint32_t req[2] = {V3D_CLK_ID, 1U};
		uint32_t out[2] = {0U, 0U};
		uint32_t status = 0U;
		uint32_t tag_resp = 0U;

		pl011_puts(PL011_BASE,
			   "write SET_CLOCK_STATE 0x0000000000000005 0x0000000000000001\n");
		if (!mbox_property("SET_CLOCK_STATE", buf_addr, TAG_SET_CLOCK_STATE, 2U, req,
				   &status, &tag_resp, out, 0)) {
			pl011_puts(PL011_BASE, "gpu: power failed: SET_CLOCK_STATE timeout\n");
			return;
		}
		if (status != MBOX_RESP_OK || (tag_resp & MBOX_TAG_RESP_BIT) == 0U) {
			pl011_puts(PL011_BASE, "gpu: power failed: SET_CLOCK_STATE rejected\n");
			return;
		}
		if (!query_clock_state(buf_addr, clk_known, clk_enabled)) {
			return;
		}
		(void)query_clock_rate_tag("GET_CLOCK_RATE", buf_addr, TAG_GET_CLOCK_RATE);
		(void)query_clock_rate_tag("GET_CLOCK_MEASURED", buf_addr, TAG_GET_CLOCK_MEASURED);
		/*
		 * On the board (2026-12-08, logs/uart_20261208-020324.log) the firmware
		 * accepts SET_CLOCK_STATE {5, 1} and echoes it, but GET_CLOCK_STATE
		 * still answers 0, while GET_CLOCK_MEASURED gives about 1.15 GHz
		 * before and after: the state bit of clock 5 says nothing there.
		 * Once the SET was accepted, a measured rate that is not zero is
		 * taken as a running clock. A read of an unclocked block may hang
		 * the bus: here, in the loader, that costs one power cycle.
		 */
		if (*clk_known && !(*clk_enabled) && last_clock_hz != 0U) {
			pl011_puts(PL011_BASE,
				   "gpu: clock 5 state bit still 0 after SET_CLOCK_STATE, "
				   "measured rate not zero: taken as running\n");
			*clk_enabled = 1;
		}
		if (!(*clk_known) || !(*clk_enabled)) {
			pl011_puts(PL011_BASE, "gpu: power failed: clock 5 still disabled\n");
			return;
		}
	}

	/* 4. SMS clear power-off and reset. */
	(void)bring_up_sms();
}
#endif /* PROBE_GPU_POWER */

/* --- Step 4: V3D gated read and identification --- */

static void probe_v3d(uint32_t grafx, uint32_t grafx_2712, int clk_known, int clk_enabled)
{
	uint32_t tee_cs;
	uint32_t ident1;
	uint32_t ident2;
	uint32_t ident3;
	uint32_t mmu_dbg;
	uint32_t tver;
	uint32_t rev;
	uint32_t ncores;
	uint32_t with_mmu;
	uint32_t va_bits;
	uint32_t pa_bits;
	uint32_t iprev;

	pl011_puts(PL011_BASE, "gpu: v3d\n");

	if ((grafx & PM_POWUP) == 0U) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: PM_GRAFX POWUP clear\n");
		return;
	}
	if ((grafx & PM_ISPOW) == 0U) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: PM_GRAFX ISPOW clear\n");
		return;
	}
	if ((grafx & PM_ISFUNC) == 0U) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: PM_GRAFX ISFUNC clear\n");
		return;
	}
	if ((grafx_2712 & PM_V3DRSTN) == 0U) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: PM_GRAFX_2712 V3DRSTN clear\n");
		return;
	}
	if (!clk_known) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: no clock state\n");
		return;
	}
	if (!clk_enabled) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: clock disabled\n");
		return;
	}

	/* Gate open: read SMS first, then hub and core0 only if TEE_CS is IDLE. */
	put_block("gpu: v3d sms ", GPU_V3D_SMS_BASE);
	(void)read_and_print("V3D_SMS_REE_CS", GPU_V3D_SMS_BASE + V3D_SMS_REE_CS);
	tee_cs = read_and_print("V3D_SMS_TEE_CS", GPU_V3D_SMS_BASE + V3D_SMS_TEE_CS);

	if ((tee_cs & V3D_SMS_STATE_MASK) != V3D_SMS_IDLE) {
		pl011_puts(PL011_BASE, "gpu: v3d not read: TEE_CS state ");
		put_hex_nl(tee_cs & V3D_SMS_STATE_MASK);
		return;
	}

	put_block("gpu: v3d hub ", GPU_V3D_HUB_BASE);
	(void)read_and_print("V3D_HUB_AXICFG", GPU_V3D_HUB_BASE + V3D_HUB_AXICFG);
	(void)read_and_print("V3D_HUB_UIFCFG", GPU_V3D_HUB_BASE + V3D_HUB_UIFCFG);
	(void)read_and_print("V3D_HUB_IDENT0", GPU_V3D_HUB_BASE + V3D_HUB_IDENT0);
	ident1 = read_and_print("V3D_HUB_IDENT1", GPU_V3D_HUB_BASE + V3D_HUB_IDENT1);
	ident2 = read_and_print("V3D_HUB_IDENT2", GPU_V3D_HUB_BASE + V3D_HUB_IDENT2);
	ident3 = read_and_print("V3D_HUB_IDENT3", GPU_V3D_HUB_BASE + V3D_HUB_IDENT3);
	mmu_dbg = read_and_print("V3D_MMU_DEBUG_INFO", GPU_V3D_HUB_BASE + V3D_MMU_DEBUG_INFO);

	put_block("gpu: v3d core0 ", GPU_V3D_CORE0_BASE);
	(void)read_and_print("V3D_CTL_IDENT0", GPU_V3D_CORE0_BASE + V3D_CTL_IDENT0);
	(void)read_and_print("V3D_CTL_IDENT1", GPU_V3D_CORE0_BASE + V3D_CTL_IDENT1);
	(void)read_and_print("V3D_CTL_IDENT2", GPU_V3D_CORE0_BASE + V3D_CTL_IDENT2);

	/*
	 * Decode V3D identification fields (v3d_regs.h:31-60, :209-213;
	 * v3d_drv.c:395-438 expects TVER*10 + REV == 71 on BCM2712).
	 */
	tver = ident1 & 0xFU;
	rev = (ident1 >> 4) & 0xFU;
	ncores = (ident1 >> 8) & 0xFU;
	with_mmu = (ident2 >> 8) & 1U;
	va_bits = 30U + ((mmu_dbg >> 4) & 0xFU);
	pa_bits = 30U + ((mmu_dbg >> 8) & 0xFU);
	iprev = (ident3 >> 8) & 0xFFU;

	pl011_puts(PL011_BASE, "v3d: ver ");
	put_u64_dec((uint64_t)(tver * 10U + rev));
	pl011_puts(PL011_BASE, " cores ");
	put_u64_dec(ncores);
	pl011_puts(PL011_BASE, " mmu ");
	put_u64_dec(with_mmu);
	pl011_puts(PL011_BASE, " va ");
	put_u64_dec(va_bits);
	pl011_puts(PL011_BASE, " pa ");
	put_u64_dec(pa_bits);
	pl011_puts(PL011_BASE, " iprev ");
	put_u64_dec(iprev);
	pl011_puts(PL011_BASE, "\n");
}

void gpuprobe_run(void)
{
	uint32_t grafx = 0U;
	uint32_t grafx_2712 = 0U;
	uintptr_t buf_addr = 0U;
	int mbox_ok = 0;
	int clk_known = 0;
	int clk_enabled = 0;

	probe_pm(&grafx, &grafx_2712);
	probe_mailbox(&buf_addr, &mbox_ok, &clk_known, &clk_enabled);
#ifdef PROBE_GPU_POWER
	probe_power(&grafx, &grafx_2712, buf_addr, mbox_ok, &clk_known, &clk_enabled);
#else
	(void)buf_addr;
	(void)mbox_ok;
#endif
	probe_v3d(grafx, grafx_2712, clk_known, clk_enabled);
	pl011_puts(PL011_BASE, "gpu: done\n");
}
