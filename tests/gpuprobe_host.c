/*
 * Fake BCM2712 hardware host harness for bootloader/test/gpuprobe.c (Q56).
 *
 * Compiled twice by tests/test_gpuprobe.py with -DGPUPROBE_HOST
 * -DBOARD_RASPBERRY_PI_5: once without -DPROBE_GPU_POWER (read-only variant,
 * scenarios 1-3 + gate/alignment edge cases) and once with -DPROBE_GPU_POWER
 * (power variant, scenarios 4-6 + timeout edge cases). Scenario 7 (no
 * SET_CLOCK_RATE, and no SET tag other than SET_CLOCK_STATE {5, 1}) is
 * enforced live on every mailbox write in every scenario.
 *
 * Prints one line per check and ends with "N checks, F failed".
 */

#include "gpuprobe.h"
#include "pl011.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* BCM2712 physical address ranges matching gpuprobe.c and docs/hardware/pi5.md. */
#define PM_BASE 0x107D200000UL
#define PM_SIZE 0x604UL
#define PM_IMAGE 0x108UL
#define PM_GRAFX 0x10CUL
#define PM_GRAFX_2712 0x304UL

#define PM_POWUP (1U << 0)
#define PM_POWOK (1U << 1)
#define PM_ISPOW (1U << 2)
#define PM_MEMREP (1U << 3)
#define PM_MRDONE (1U << 4)
#define PM_ISFUNC (1U << 5)
#define PM_V3DRSTN (1U << 6)
#define PM_INRUSH_SHIFT 13U
#define PM_INRUSH_MASK (3U << 13)
#define PM_PASSWORD 0x5A000000U
#define PM_PASSWORD_MASK 0xFF000000U

#define MBOX_BASE 0x107C013880UL
#define MBOX_SIZE 0x40UL
#define MBOX_MAIL0_RD 0x00UL
#define MBOX_MAIL0_STA 0x18UL
#define MBOX_MAIL1_WRT 0x20UL
#define MBOX_MAIL1_STA 0x38UL
#define MBOX_STA_FULL (1U << 31)
#define MBOX_STA_EMPTY (1U << 30)
#define MBOX_CH_PROP 8U

#define TAG_GET_FIRMWARE_REV 0x00000001U
#define TAG_GET_BOARD_MODEL 0x00010001U
#define TAG_GET_CLOCK_STATE 0x00030001U
#define TAG_GET_CLOCK_RATE 0x00030002U
#define TAG_GET_MAX_CLOCK_RATE 0x00030004U
#define TAG_GET_MIN_CLOCK_RATE 0x00030007U
#define TAG_GET_CLOCK_MEASURED 0x00030047U
#define TAG_SET_CLOCK_STATE 0x00038001U
#define TAG_SET_CLOCK_RATE 0x00038002U
#define TAG_SET_BIT 0x00008000U

#define V3D_HUB_BASE 0x1002000000UL
#define V3D_HUB_SIZE 0x4000UL
#define V3D_CORE0_BASE 0x1002008000UL
#define V3D_CORE0_SIZE 0x6000UL
#define V3D_SMS_BASE 0x1002030800UL
#define V3D_SMS_SIZE 0x700UL

#define V3D_HUB_AXICFG 0x0000UL
#define V3D_HUB_UIFCFG 0x0004UL
#define V3D_HUB_IDENT0 0x0008UL
#define V3D_HUB_IDENT1 0x000CUL
#define V3D_HUB_IDENT2 0x0010UL
#define V3D_HUB_IDENT3 0x0014UL
#define V3D_MMU_DEBUG_INFO 0x1238UL

#define V3D_CTL_IDENT0 0x0000UL
#define V3D_CTL_IDENT1 0x0004UL
#define V3D_CTL_IDENT2 0x0008UL

#define V3D_SMS_REE_CS 0x000UL
#define V3D_SMS_TEE_CS 0x400UL
#define V3D_SMS_TEE_CLEAR_POWER_OFF (1U << 29)
#define V3D_SMS_IDLE 0x0U
#define V3D_SMS_RESET_CMD 0x4U
#define V3D_SMS_ISOLATING_FOR_RESET 0xAU
#define V3D_SMS_RESETTING 0xBU
#define V3D_SMS_ISOLATING_FOR_POWER_OFF 0xCU
#define V3D_SMS_POWER_OFF_STATE 0xDU

#define MAX_OPS 16384U
#define MAX_TAGS 64U
#define UART_CAP 65536U

struct mmio_op {
	int is_write;
	uintptr_t addr;
	uint32_t val;
};

struct tag_rec {
	uint32_t tag;
	uint32_t w0;
	uint32_t w1;
};

struct fake_hw {
	/* PM registers */
	uint32_t pm_grafx;
	uint32_t pm_grafx_2712;
	uint32_t pm_image;
	int powok_at_inrush; /* 0..3: inrush step that raises POWOK; -1: never */
	int powok_delay;     /* polls after qualifying POWUP before POWOK */
	int powok_countdown;
	int mrdone_delay; /* polls after MEMREP before MRDONE; -1: never */
	int mrdone_countdown;
	unsigned int pm_bad_password;

	/* Mailbox */
	volatile uint32_t *mbox_buf;
	uintptr_t mbox_phys_addr;
	int mbox_silent; /* 1: MAIL0_STA stays EMPTY forever */
	uint32_t mbox_reply;
	int mbox_reply_ready;
	uint32_t fw_rev;
	uint32_t board_model;
	uint32_t clk_state;
	uint32_t clk_rate;
	uint32_t clk_max;
	uint32_t clk_min;
	uint32_t clk_measured;
	int clk_state_ignores_set; /* the board: SET accepted, state stays 0 */
	unsigned int forbidden_tag_seen;
	unsigned int set_tags_seen;
	struct tag_rec tags[MAX_TAGS];
	unsigned int ntags;

	/* SMS */
	uint32_t sms_tee_cs;
	uint32_t sms_ree_cs;
	int tee_clear_polls; /* polls after CLEAR_POWER_OFF until IDLE; -1: never */
	int tee_countdown;
	int ree_reset_polls; /* polls after RESET_CMD until IDLE; -1: never */
	int ree_countdown;

	/* V3D hub + core0 */
	uint32_t hub_axicfg;
	uint32_t hub_uifcfg;
	uint32_t hub_ident0;
	uint32_t hub_ident1;
	uint32_t hub_ident2;
	uint32_t hub_ident3;
	uint32_t mmu_debug_info;
	uint32_t ctl_ident0;
	uint32_t ctl_ident1;
	uint32_t ctl_ident2;

	/* Counter & barriers */
	uint64_t counter;
	uint64_t counter_hz;
	uint64_t counter_step;
	unsigned int dsb_count;

	/* Trace and UART capture */
	struct mmio_op ops[MAX_OPS];
	unsigned int nops;
	unsigned int ops_overflow;
	char uart[UART_CAP];
	size_t uart_len;
};

static struct fake_hw hw;
static unsigned int total_checks;
static unsigned int failed_checks;

static void check(int cond, const char *name)
{
	total_checks++;
	if (!cond) {
		failed_checks++;
		printf("FAIL: %s\n", name);
	} else {
		printf("ok:   %s\n", name);
	}
}

static void fake_reset(void)
{
	memset(&hw, 0, sizeof(hw));
	hw.pm_image = 0x00000037U;
	hw.powok_at_inrush = 0;
	hw.powok_delay = 0;
	hw.powok_countdown = -1;
	hw.mrdone_delay = 1;
	hw.mrdone_countdown = -1;

	hw.mbox_phys_addr = 0x03004000UL;
	hw.fw_rev = 0x6789ABCDU;
	hw.board_model = 0x00C04171U;
	hw.clk_state = 1U;
	hw.clk_rate = 500000000U;
	hw.clk_max = 960000000U;
	hw.clk_min = 500000000U;
	hw.clk_measured = 499999990U;

	hw.tee_clear_polls = 2;
	hw.tee_countdown = -1;
	hw.ree_reset_polls = 2;
	hw.ree_countdown = -1;

	hw.hub_axicfg = 0x00000001U;
	hw.hub_uifcfg = 0x00000002U;
	hw.hub_ident0 = 0x00333356U;
	/* TVER=7, REV=1 (ver 71), NCORES=1, NHOSTS=1, L3C/TFU/TSY/MSO=1 */
	hw.hub_ident1 = (1U << 19) | (1U << 18) | (1U << 17) | (1U << 16) | (1U << 12) | (1U << 8) |
			(1U << 4) | 7U;
	/* WITH_MMU=1, L3C_NKB=64 */
	hw.hub_ident2 = (1U << 8) | 0x40U;
	/* IPREV=18 (0x12), IPIDX=1 */
	hw.hub_ident3 = (18U << 8) | 1U;
	/* PA_WIDTH=10 (40 bits), VA_WIDTH=10 (40 bits) */
	hw.mmu_debug_info = (10U << 8) | (10U << 4);

	hw.ctl_ident0 = (7U << 24) | 0x00333356U;
	hw.ctl_ident1 = 0x00000100U;
	hw.ctl_ident2 = 0x00000001U;

	hw.counter = 1000ULL;
	hw.counter_hz = 1000000ULL; /* 1 MHz: 1 tick = 1 us */
	hw.counter_step = 1ULL;
}

static void record_op(int is_write, uintptr_t addr, uint32_t val)
{
	if (hw.nops < MAX_OPS) {
		hw.ops[hw.nops].is_write = is_write;
		hw.ops[hw.nops].addr = addr;
		hw.ops[hw.nops].val = val;
		hw.nops++;
	} else {
		hw.ops_overflow++;
	}
}

static int in_range(uintptr_t addr, uintptr_t base, uintptr_t size)
{
	return addr >= base && addr < (base + size);
}

static int is_v3d_addr(uintptr_t addr)
{
	return in_range(addr, V3D_HUB_BASE, V3D_HUB_SIZE) ||
	       in_range(addr, V3D_CORE0_BASE, V3D_CORE0_SIZE) ||
	       in_range(addr, V3D_SMS_BASE, V3D_SMS_SIZE);
}

/* --- UART capture implementing pl011.h --- */

void pl011_putc(uintptr_t base, char c)
{
	(void)base;
	if (hw.uart_len + 1U < UART_CAP) {
		hw.uart[hw.uart_len++] = c;
		hw.uart[hw.uart_len] = '\0';
	}
}

void pl011_puts(uintptr_t base, const char *s)
{
	while (*s != '\0') {
		pl011_putc(base, *s++);
	}
}

void pl011_put_hex(uintptr_t base, uintptr_t value)
{
	unsigned int i;

	pl011_puts(base, "0x");
	for (i = 0; i < sizeof(uintptr_t) * 2U; i++) {
		unsigned int shift = (unsigned int)(sizeof(uintptr_t) * 8U - 4U - i * 4U);

		pl011_putc(base, "0123456789abcdef"[(value >> shift) & 0xFU]);
	}
}

/* --- Host seams implementing gpuprobe.h --- */

uint64_t gpu_counter(void)
{
	hw.counter += hw.counter_step;
	return hw.counter;
}

uint64_t gpu_counter_hz(void)
{
	return hw.counter_hz;
}

void gpu_dsb(void)
{
	hw.dsb_count++;
}

uintptr_t gpu_mbox_phys(volatile uint32_t *buf)
{
	hw.mbox_buf = buf;
	return hw.mbox_phys_addr;
}

static void handle_mbox_write(uint32_t val)
{
	volatile uint32_t *buf = hw.mbox_buf;
	uint32_t tag;
	uint32_t w0 = 0U;
	uint32_t w1 = 0U;
	int allowed_set;

	check((val & 0xFU) == MBOX_CH_PROP, "mbox write uses property channel 8");
	check((val & ~0xFU) == (uint32_t)hw.mbox_phys_addr, "mbox write carries buffer phys addr");
	if (buf == NULL) {
		check(0, "mbox buffer pointer registered");
		return;
	}

	tag = buf[2];
	if (buf[3] >= 4U) {
		w0 = buf[5];
	}
	if (buf[3] >= 8U) {
		w1 = buf[6];
	}
	if (hw.ntags < MAX_TAGS) {
		hw.tags[hw.ntags].tag = tag;
		hw.tags[hw.ntags].w0 = w0;
		hw.tags[hw.ntags].w1 = w1;
		hw.ntags++;
	}

	/* Scenario 7 live guard on every mailbox request. */
	if (tag == TAG_SET_CLOCK_RATE) {
		hw.forbidden_tag_seen++;
		check(0, "forbidden SET_CLOCK_RATE tag sent to firmware");
	}
	if ((tag & TAG_SET_BIT) != 0U) {
		hw.set_tags_seen++;
#ifdef PROBE_GPU_POWER
		allowed_set = (tag == TAG_SET_CLOCK_STATE && buf[3] >= 8U && w0 == 5U && w1 == 1U);
#else
		allowed_set = 0;
#endif
		if (!allowed_set) {
			hw.forbidden_tag_seen++;
			check(0, "forbidden SET tag sent to firmware");
		}
	}

	if (hw.mbox_silent) {
		return;
	}

	buf[1] = 0x80000000U;
	switch (tag) {
	case TAG_GET_FIRMWARE_REV:
		buf[4] = 0x80000004U;
		buf[5] = hw.fw_rev;
		break;
	case TAG_GET_BOARD_MODEL:
		buf[4] = 0x80000004U;
		buf[5] = hw.board_model;
		break;
	case TAG_GET_CLOCK_STATE:
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_state;
		break;
	case TAG_GET_CLOCK_RATE:
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_rate;
		break;
	case TAG_GET_MAX_CLOCK_RATE:
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_max;
		break;
	case TAG_GET_MIN_CLOCK_RATE:
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_min;
		break;
	case TAG_GET_CLOCK_MEASURED:
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_measured;
		break;
	case TAG_SET_CLOCK_STATE:
		if (!hw.clk_state_ignores_set) {
			hw.clk_state = w1 & 1U;
		}
		buf[4] = 0x80000008U;
		buf[6] = hw.clk_state;
		break;
	default:
		buf[1] = 0x80000001U;
		buf[4] = 0x80000000U;
		break;
	}
	hw.mbox_reply = val;
	hw.mbox_reply_ready = 1;
}

uint32_t gpu_read32(uintptr_t addr)
{
	uint32_t val = 0U;

	if (in_range(addr, PM_BASE, PM_SIZE)) {
		uintptr_t off = addr - PM_BASE;

		if (off == PM_GRAFX) {
			if (hw.powok_countdown > 0) {
				hw.powok_countdown--;
			}
			if (hw.powok_countdown == 0) {
				hw.pm_grafx |= PM_POWOK;
				hw.powok_countdown = -1;
			}
			if (hw.mrdone_countdown > 0) {
				hw.mrdone_countdown--;
			}
			if (hw.mrdone_countdown == 0) {
				hw.pm_grafx |= PM_MRDONE;
				hw.mrdone_countdown = -1;
			}
			val = hw.pm_grafx;
		} else if (off == PM_GRAFX_2712) {
			val = hw.pm_grafx_2712;
		} else if (off == PM_IMAGE) {
			val = hw.pm_image;
		}
	} else if (in_range(addr, MBOX_BASE, MBOX_SIZE)) {
		uintptr_t off = addr - MBOX_BASE;

		if (off == MBOX_MAIL1_STA) {
			val = 0U;
		} else if (off == MBOX_MAIL0_STA) {
			val = hw.mbox_reply_ready ? 0U : MBOX_STA_EMPTY;
		} else if (off == MBOX_MAIL0_RD) {
			val = hw.mbox_reply;
			hw.mbox_reply_ready = 0;
		}
	} else if (in_range(addr, V3D_SMS_BASE, V3D_SMS_SIZE)) {
		uintptr_t off = addr - V3D_SMS_BASE;

		if (off == V3D_SMS_TEE_CS) {
			if (hw.tee_countdown > 0) {
				hw.tee_countdown--;
				if (hw.tee_countdown == 0) {
					hw.sms_tee_cs = V3D_SMS_IDLE;
					hw.tee_countdown = -1;
				} else {
					hw.sms_tee_cs = V3D_SMS_ISOLATING_FOR_POWER_OFF;
				}
			}
			val = hw.sms_tee_cs;
		} else if (off == V3D_SMS_REE_CS) {
			if (hw.ree_countdown > 0) {
				hw.ree_countdown--;
				if (hw.ree_countdown == 0) {
					hw.sms_ree_cs = V3D_SMS_IDLE;
					hw.ree_countdown = -1;
				} else {
					hw.sms_ree_cs = V3D_SMS_RESETTING;
				}
			}
			val = hw.sms_ree_cs;
		}
	} else if (in_range(addr, V3D_HUB_BASE, V3D_HUB_SIZE)) {
		uintptr_t off = addr - V3D_HUB_BASE;

		switch (off) {
		case V3D_HUB_AXICFG:
			val = hw.hub_axicfg;
			break;
		case V3D_HUB_UIFCFG:
			val = hw.hub_uifcfg;
			break;
		case V3D_HUB_IDENT0:
			val = hw.hub_ident0;
			break;
		case V3D_HUB_IDENT1:
			val = hw.hub_ident1;
			break;
		case V3D_HUB_IDENT2:
			val = hw.hub_ident2;
			break;
		case V3D_HUB_IDENT3:
			val = hw.hub_ident3;
			break;
		case V3D_MMU_DEBUG_INFO:
			val = hw.mmu_debug_info;
			break;
		default:
			break;
		}
	} else if (in_range(addr, V3D_CORE0_BASE, V3D_CORE0_SIZE)) {
		uintptr_t off = addr - V3D_CORE0_BASE;

		switch (off) {
		case V3D_CTL_IDENT0:
			val = hw.ctl_ident0;
			break;
		case V3D_CTL_IDENT1:
			val = hw.ctl_ident1;
			break;
		case V3D_CTL_IDENT2:
			val = hw.ctl_ident2;
			break;
		default:
			break;
		}
	}

	record_op(0, addr, val);
	return val;
}

void gpu_write32(uintptr_t addr, uint32_t val)
{
	record_op(1, addr, val);

	if (in_range(addr, PM_BASE, PM_SIZE)) {
		uintptr_t off = addr - PM_BASE;
		uint32_t data = val & ~PM_PASSWORD_MASK;

		if ((val & PM_PASSWORD_MASK) != PM_PASSWORD) {
			hw.pm_bad_password++;
			check(0, "PM write missing PM_PASSWORD (0x5a000000)");
			return;
		}

		if (off == PM_GRAFX) {
			uint32_t hw_bits = hw.pm_grafx & (PM_POWOK | PM_MRDONE);
			uint32_t inrush = (data & PM_INRUSH_MASK) >> PM_INRUSH_SHIFT;

			if ((data & PM_POWUP) == 0U) {
				hw_bits &= ~PM_POWOK;
				hw.powok_countdown = -1;
			} else if ((hw_bits & PM_POWOK) == 0U && hw.powok_at_inrush >= 0 &&
				   (int)inrush >= hw.powok_at_inrush) {
				if (hw.powok_delay == 0) {
					hw_bits |= PM_POWOK;
				} else {
					hw.powok_countdown = hw.powok_delay;
				}
			}

			if ((data & PM_MEMREP) == 0U) {
				hw_bits &= ~PM_MRDONE;
				hw.mrdone_countdown = -1;
			} else if ((hw_bits & PM_MRDONE) == 0U && hw.mrdone_delay >= 0) {
				if (hw.mrdone_delay == 0) {
					hw_bits |= PM_MRDONE;
				} else {
					hw.mrdone_countdown = hw.mrdone_delay;
				}
			}

			hw.pm_grafx = (data & ~(PM_POWOK | PM_MRDONE)) | hw_bits;
		} else if (off == PM_GRAFX_2712) {
			hw.pm_grafx_2712 = data;
		} else if (off == PM_IMAGE) {
			hw.pm_image = data;
		}
	} else if (in_range(addr, MBOX_BASE, MBOX_SIZE)) {
		if ((addr - MBOX_BASE) == MBOX_MAIL1_WRT) {
			handle_mbox_write(val);
		}
	} else if (in_range(addr, V3D_SMS_BASE, V3D_SMS_SIZE)) {
		uintptr_t off = addr - V3D_SMS_BASE;

		if (off == V3D_SMS_TEE_CS && (val & V3D_SMS_TEE_CLEAR_POWER_OFF) != 0U) {
			if (hw.tee_clear_polls == 0) {
				hw.sms_tee_cs = V3D_SMS_IDLE;
			} else if (hw.tee_clear_polls > 0) {
				hw.tee_countdown = hw.tee_clear_polls;
			}
		} else if (off == V3D_SMS_REE_CS && val == V3D_SMS_RESET_CMD) {
			if (hw.ree_reset_polls == 0) {
				hw.sms_ree_cs = V3D_SMS_IDLE;
			} else if (hw.ree_reset_polls > 0) {
				hw.sms_ree_cs = V3D_SMS_ISOLATING_FOR_RESET;
				hw.ree_countdown = hw.ree_reset_polls;
			} else {
				hw.sms_ree_cs = V3D_SMS_RESETTING;
			}
		}
	}
}

/* --- Query helpers over the recorded MMIO log --- */

static unsigned int count_v3d_accesses(void)
{
	unsigned int i;
	unsigned int count = 0U;

	for (i = 0; i < hw.nops; i++) {
		if (is_v3d_addr(hw.ops[i].addr)) {
			count++;
		}
	}
	return count;
}

static int find_op(int is_write, uintptr_t addr, unsigned int start)
{
	unsigned int i;

	for (i = start; i < hw.nops; i++) {
		if (hw.ops[i].is_write == is_write && hw.ops[i].addr == addr) {
			return (int)i;
		}
	}
	return -1;
}

static int uart_has(const char *needle)
{
	return strstr(hw.uart, needle) != NULL;
}

#ifndef PROBE_GPU_POWER
static unsigned int count_hub_or_core0_accesses(void)
{
	unsigned int i;
	unsigned int count = 0U;

	for (i = 0; i < hw.nops; i++) {
		if (in_range(hw.ops[i].addr, V3D_HUB_BASE, V3D_HUB_SIZE) ||
		    in_range(hw.ops[i].addr, V3D_CORE0_BASE, V3D_CORE0_SIZE)) {
			count++;
		}
	}
	return count;
}

static unsigned int count_non_mbox_writes(void)
{
	unsigned int i;
	unsigned int count = 0U;

	for (i = 0; i < hw.nops; i++) {
		if (hw.ops[i].is_write && hw.ops[i].addr != (MBOX_BASE + MBOX_MAIL1_WRT)) {
			count++;
		}
	}
	return count;
}

static int find_last_op(int is_write, uintptr_t addr)
{
	int last = -1;
	unsigned int i;

	for (i = 0; i < hw.nops; i++) {
		if (hw.ops[i].is_write == is_write && hw.ops[i].addr == addr) {
			last = (int)i;
		}
	}
	return last;
}

static int first_v3d_op(void)
{
	unsigned int i;

	for (i = 0; i < hw.nops; i++) {
		if (is_v3d_addr(hw.ops[i].addr)) {
			return (int)i;
		}
	}
	return -1;
}

/* --- Read-only variant scenarios (1, 2, 3 + edge cases) --- */

static void scenario_ro_fully_up(void)
{
	int pm_last;
	int mbox_first;
	int mbox_last;
	int v3d_first;

	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.clk_state = 1U;
	hw.sms_tee_cs = V3D_SMS_IDLE;
	hw.sms_ree_cs = V3D_SMS_IDLE;

	gpuprobe_run();

	check(hw.ops_overflow == 0U, "s1: no MMIO trace overflow");
	check(count_non_mbox_writes() == 0U, "s1: no MMIO write except MAIL1_WRT");
	check(hw.pm_bad_password == 0U, "s1: no bad PM password");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s1/s7: no SET or forbidden mailbox tags");

	pm_last = find_last_op(0, PM_BASE + PM_IMAGE);
	mbox_first = find_op(1, MBOX_BASE + MBOX_MAIL1_WRT, 0U);
	mbox_last = find_last_op(0, MBOX_BASE + MBOX_MAIL0_RD);
	v3d_first = first_v3d_op();

	check(pm_last >= 0 && mbox_first >= 0 && pm_last < mbox_first,
	      "s1: PM reads precede first mailbox write");
	check(mbox_last >= 0 && v3d_first >= 0 && mbox_last < v3d_first,
	      "s1: mailbox completes before first V3D read");
	check(hw.ntags == 7U, "s1: all 7 GET property tags sent");
	check(hw.tags[0].tag == TAG_GET_FIRMWARE_REV, "s1: tag 0 is GET_FIRMWARE_REVISION");
	check(hw.tags[1].tag == TAG_GET_BOARD_MODEL, "s1: tag 1 is GET_BOARD_MODEL");
	check(hw.tags[2].tag == TAG_GET_CLOCK_STATE && hw.tags[2].w0 == 5U,
	      "s1: tag 2 is GET_CLOCK_STATE clk 5");
	check(hw.tags[3].tag == TAG_GET_CLOCK_RATE && hw.tags[3].w0 == 5U,
	      "s1: tag 3 is GET_CLOCK_RATE clk 5");
	check(hw.tags[4].tag == TAG_GET_MAX_CLOCK_RATE && hw.tags[4].w0 == 5U,
	      "s1: tag 4 is GET_MAX_CLOCK_RATE clk 5");
	check(hw.tags[5].tag == TAG_GET_MIN_CLOCK_RATE && hw.tags[5].w0 == 5U,
	      "s1: tag 5 is GET_MIN_CLOCK_RATE clk 5");
	check(hw.tags[6].tag == TAG_GET_CLOCK_MEASURED && hw.tags[6].w0 == 5U,
	      "s1: tag 6 is GET_CLOCK_MEASURED clk 5");
	check(hw.dsb_count >= 14U, "s1: dsb sy issued around every mailbox tx/rx");

	check(find_op(0, V3D_SMS_BASE + V3D_SMS_REE_CS, 0U) >= 0, "s1: SMS REE_CS read");
	check(find_op(0, V3D_SMS_BASE + V3D_SMS_TEE_CS, 0U) >= 0, "s1: SMS TEE_CS read");
	check(find_op(0, V3D_HUB_BASE + V3D_HUB_IDENT1, 0U) >= 0, "s1: HUB IDENT1 read");
	check(find_op(0, V3D_HUB_BASE + V3D_MMU_DEBUG_INFO, 0U) >= 0,
	      "s1: HUB MMU_DEBUG_INFO read");
	check(find_op(0, V3D_CORE0_BASE + V3D_CTL_IDENT0, 0U) >= 0, "s1: CORE0 IDENT0 read");
	check(find_op(0, V3D_CORE0_BASE + V3D_CTL_IDENT2, 0U) >= 0, "s1: CORE0 IDENT2 read");

	check(uart_has("PM_GRAFX bits: POWUP POWOK ISPOW ISFUNC"), "s1: PM_GRAFX bits decoded");
	check(uart_has("PM_GRAFX_2712 bits: V3DRSTN"), "s1: PM_GRAFX_2712 V3DRSTN decoded");
	check(uart_has("(500000000 Hz)"), "s1: clock rate printed in decimal Hz");
	check(uart_has("(960000000 Hz)"), "s1: max clock rate printed in decimal Hz");
	check(uart_has("v3d: ver 71 cores 1 mmu 1 va 40 pa 40 iprev 18"),
	      "s1: decoded v3d ver 71 line printed");
	check(uart_has("gpu: done\n"), "s1: ends with gpu: done");
}

static void scenario_ro_gpu_off(void)
{
	fake_reset();
	hw.pm_grafx = 0U;
	hw.pm_grafx_2712 = 0U;
	hw.clk_state = 0U;

	gpuprobe_run();

	check(count_non_mbox_writes() == 0U, "s2: no MMIO write except MAIL1_WRT");
	check(count_v3d_accesses() == 0U, "s2: zero accesses in any V3D range");
	check(uart_has("PM_GRAFX bits: none"), "s2: PM_GRAFX decoded as none");
	check(uart_has("gpu: v3d not read: PM_GRAFX POWUP clear"),
	      "s2: prints not read reason for POWUP clear");
	check(uart_has("gpu: done\n"), "s2: ends with gpu: done");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s2/s7: no SET or forbidden tags");
}

static void scenario_ro_mbox_silent(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.mbox_silent = 1;
	hw.counter_step = 50000ULL; /* 50 ms/tick so 1 s timeout finishes in ~20 polls */

	gpuprobe_run();

	check(hw.ops_overflow == 0U, "s3: bounded poll count without overflow");
	check(count_non_mbox_writes() == 0U, "s3: no MMIO write except MAIL1_WRT");
	check(count_v3d_accesses() == 0U, "s3: zero V3D accesses on mailbox timeout");
	check(uart_has("timeout"), "s3: prints timeout");
	check(uart_has("gpu: v3d not read: no clock state"),
	      "s3: prints not read reason no clock state");
	check(uart_has("gpu: done\n"), "s3: ends with gpu: done");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s3/s7: no SET or forbidden tags");
}

static void scenario_ro_clock_disabled(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.clk_state = 0U;

	gpuprobe_run();

	check(count_v3d_accesses() == 0U, "s3b: zero V3D accesses when clock disabled");
	check(uart_has("gpu: v3d not read: clock disabled"),
	      "s3b: prints not read reason clock disabled");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s3b/s7: no SET or forbidden tags");
}

static void scenario_ro_reset_asserted(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = 0U;
	hw.clk_state = 1U;

	gpuprobe_run();

	check(count_v3d_accesses() == 0U, "s3c: zero V3D accesses when V3DRSTN clear");
	check(uart_has("gpu: v3d not read: PM_GRAFX_2712 V3DRSTN clear"),
	      "s3c: prints not read reason V3DRSTN clear");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s3c/s7: no SET or forbidden tags");
}

static void scenario_ro_tee_not_idle(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.clk_state = 1U;
	hw.sms_tee_cs = V3D_SMS_POWER_OFF_STATE;

	gpuprobe_run();

	check(find_op(0, V3D_SMS_BASE + V3D_SMS_TEE_CS, 0U) >= 0, "s3d: SMS TEE_CS read");
	check(count_hub_or_core0_accesses() == 0U,
	      "s3d: zero hub/core0 accesses when TEE_CS not IDLE");
	check(uart_has("gpu: v3d not read: TEE_CS state"), "s3d: prints TEE_CS not IDLE reason");
	check(hw.forbidden_tag_seen == 0U && hw.set_tags_seen == 0U,
	      "s3d/s7: no SET or forbidden tags");
}

/*
 * The state the firmware left on the board on 2026-12-08
 * (logs/uart_20261208-020143.log): PM_GRAFX 0x706d (POWUP ISPOW MEMREP ISFUNC,
 * POWOK and MRDONE clear, inrush 3), PM_GRAFX_2712 0x1040 (V3DRSTN), clock 5
 * disabled. The domain is up by Linux's criterion; the clock is not.
 */
static void scenario_ro_board_20261208(void)
{
	fake_reset();
	hw.pm_grafx = 0x706DU;
	hw.pm_grafx_2712 = 0x1040U;
	hw.clk_state = 0U;

	gpuprobe_run();

	check(uart_has("PM_GRAFX bits: POWUP ISPOW ISFUNC"), "b1: board PM_GRAFX decoded");
	check(count_non_mbox_writes() == 0U, "b1: no write but the mailbox");
	check(hw.set_tags_seen == 0U && hw.forbidden_tag_seen == 0U, "b1: no SET tag");
	check(count_v3d_accesses() == 0U, "b1: no V3D access with the clock off");
	check(uart_has("gpu: v3d not read: clock disabled"), "b1: the reason is the clock");
}

static void scenario_ro_bad_mbox_addr(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.mbox_phys_addr = 0x40000000UL;

	gpuprobe_run();

	check(find_op(1, MBOX_BASE + MBOX_MAIL1_WRT, 0U) < 0,
	      "s3e: skips mailbox when buffer >= 0x40000000");
	check(count_v3d_accesses() == 0U, "s3e: zero V3D accesses when mailbox skipped");
	check(uart_has("gpu: mailbox skipped"), "s3e: prints mailbox skipped");
	check(uart_has("gpu: v3d not read: no clock state"), "s3e: prints no clock state");
}

#else  /* PROBE_GPU_POWER */
/* --- Power variant scenarios (4, 5, 6 + edge cases) --- */

static unsigned int count_pm_writes(void)
{
	unsigned int i;
	unsigned int count = 0U;

	for (i = 0; i < hw.nops; i++) {
		if (hw.ops[i].is_write && in_range(hw.ops[i].addr, PM_BASE, PM_SIZE)) {
			count++;
		}
	}
	return count;
}

static int find_pm_write_mask(uintptr_t addr, uint32_t mask, uint32_t expect, unsigned int start)
{
	unsigned int i;

	for (i = start; i < hw.nops; i++) {
		if (hw.ops[i].is_write && hw.ops[i].addr == addr &&
		    (hw.ops[i].val & mask) == expect) {
			return (int)i;
		}
	}
	return -1;
}

static void scenario_power_gpu_off(void)
{
	int w_in0;
	int w_in1;
	int w_in2;
	int w_in3;
	int w_ispow;
	int w_memrep;
	int w_isfunc;
	int w_rstn;
	int w_setclk;
	int w_tee;
	int w_ree;
	int r_ident1;
	unsigned int i;
	unsigned int set_clk_idx = 0U;
	int found_set_clk = 0;

	fake_reset();
	hw.pm_grafx = 0U;
	hw.pm_grafx_2712 = 0U;
	hw.clk_state = 0U;
	hw.sms_tee_cs = V3D_SMS_POWER_OFF_STATE;
	hw.sms_ree_cs = V3D_SMS_IDLE;
	/* POWOK arrives on inrush step 2: steps 0 and 1 time out, step 3 must not run. */
	hw.powok_at_inrush = 2;
	hw.powok_delay = 1;
	hw.mrdone_delay = 2;
	hw.tee_clear_polls = 2;
	hw.ree_reset_polls = 2;

	gpuprobe_run();

	check(hw.ops_overflow == 0U, "s4: no MMIO trace overflow");
	check(hw.pm_bad_password == 0U, "s4: every PM write carries 0x5a000000");
	check(hw.forbidden_tag_seen == 0U, "s4/s7: no forbidden mailbox tag");
	check(hw.set_tags_seen == 1U, "s4/s7: exactly one SET tag sent");

	for (i = 0; i < hw.ntags; i++) {
		if (hw.tags[i].tag == TAG_SET_CLOCK_STATE) {
			found_set_clk = 1;
			set_clk_idx = i;
		}
	}
	check(found_set_clk && hw.tags[set_clk_idx].w0 == 5U && hw.tags[set_clk_idx].w1 == 1U,
	      "s4/s7: SET_CLOCK_STATE sent with {5, 1}");
	check(set_clk_idx + 3U < hw.ntags && hw.tags[set_clk_idx + 1U].tag == TAG_GET_CLOCK_STATE &&
		  hw.tags[set_clk_idx + 2U].tag == TAG_GET_CLOCK_RATE &&
		  hw.tags[set_clk_idx + 3U].tag == TAG_GET_CLOCK_MEASURED,
	      "s4: re-queries GET_CLOCK_STATE, RATE, MEASURED after enable");

	w_in0 = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP,
				   (0U << PM_INRUSH_SHIFT) | PM_POWUP, 0U);
	w_in1 = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP,
				   (1U << PM_INRUSH_SHIFT) | PM_POWUP,
				   w_in0 >= 0 ? (unsigned int)w_in0 + 1U : 0U);
	w_in2 = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP,
				   (2U << PM_INRUSH_SHIFT) | PM_POWUP,
				   w_in1 >= 0 ? (unsigned int)w_in1 + 1U : 0U);
	w_in3 = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP,
				   (3U << PM_INRUSH_SHIFT) | PM_POWUP, 0U);
	w_ispow = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_ISPOW, PM_ISPOW,
				     w_in2 >= 0 ? (unsigned int)w_in2 + 1U : 0U);
	w_memrep = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_MEMREP, PM_MEMREP,
				      w_ispow >= 0 ? (unsigned int)w_ispow + 1U : 0U);
	w_isfunc = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_ISFUNC, PM_ISFUNC,
				      w_memrep >= 0 ? (unsigned int)w_memrep + 1U : 0U);
	w_rstn = find_pm_write_mask(PM_BASE + PM_GRAFX_2712, PM_V3DRSTN, PM_V3DRSTN,
				    w_isfunc >= 0 ? (unsigned int)w_isfunc + 1U : 0U);
	w_setclk =
	    find_op(1, MBOX_BASE + MBOX_MAIL1_WRT, w_rstn >= 0 ? (unsigned int)w_rstn + 1U : 0U);
	w_tee = find_op(1, V3D_SMS_BASE + V3D_SMS_TEE_CS,
			w_setclk >= 0 ? (unsigned int)w_setclk + 1U : 0U);
	w_ree =
	    find_op(1, V3D_SMS_BASE + V3D_SMS_REE_CS, w_tee >= 0 ? (unsigned int)w_tee + 1U : 0U);
	r_ident1 =
	    find_op(0, V3D_HUB_BASE + V3D_HUB_IDENT1, w_ree >= 0 ? (unsigned int)w_ree + 1U : 0U);

	check(w_in0 >= 0 && w_in1 > w_in0 && w_in2 > w_in1, "s4: GRAFX inrush steps 0 -> 1 -> 2");
	check(w_in3 < 0, "s4: stops raising inrush once POWOK arrives (no step 3)");
	check(w_ispow > w_in2, "s4: ISPOW after POWOK");
	check(w_memrep > w_ispow, "s4: MEMREP after ISPOW");
	check(w_isfunc > w_memrep, "s4: ISFUNC after MEMREP/MRDONE");
	check(w_rstn > w_isfunc, "s4: PM_GRAFX_2712 V3DRSTN after ISFUNC");
	check(w_setclk > w_rstn, "s4: SET_CLOCK_STATE after V3DRSTN");
	check(w_tee > w_setclk && hw.ops[w_tee].val == V3D_SMS_TEE_CLEAR_POWER_OFF,
	      "s4: TEE_CS CLEAR_POWER_OFF after clock enable");
	check(w_ree > w_tee && hw.ops[w_ree].val == V3D_SMS_RESET_CMD,
	      "s4: REE_CS 0x4 after TEE_CS IDLE");
	check(r_ident1 > w_ree, "s4: V3D hub IDENT1 read after REE_CS reset");

	check(uart_has("write PM_GRAFX "), "s4: logs PM_GRAFX writes");
	check(uart_has("write PM_GRAFX_2712 "), "s4: logs PM_GRAFX_2712 write");
	check(uart_has("write V3D_SMS_TEE_CS "), "s4: logs TEE_CS write");
	check(uart_has("write V3D_SMS_REE_CS "), "s4: logs REE_CS write");
	check(uart_has("v3d: ver 71 cores 1 mmu 1 va 40 pa 40 iprev 18"),
	      "s4: decoded v3d ver 71 line printed");
	check(uart_has("gpu: done\n"), "s4: ends with gpu: done");
}

static void scenario_power_powok_timeout(void)
{
	int w_in3;
	int w_undo;

	fake_reset();
	hw.pm_grafx = 0U;
	hw.pm_grafx_2712 = 0U;
	hw.clk_state = 0U;
	hw.powok_at_inrush = -1; /* POWOK never appears */

	gpuprobe_run();

	check(hw.ops_overflow == 0U, "s5: bounded without MMIO trace overflow");
	check(hw.pm_bad_password == 0U, "s5: every PM write carries 0x5a000000");
	w_in3 = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP,
				   (3U << PM_INRUSH_SHIFT) | PM_POWUP, 0U);
	w_undo = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_INRUSH_MASK | PM_POWUP, 0U,
				    w_in3 >= 0 ? (unsigned int)w_in3 + 1U : 0U);
	check(w_in3 >= 0, "s5: tried up through inrush step 3");
	check(w_undo > w_in3, "s5: undo write clears POWUP and INRUSH after step 3");
	check((hw.pm_grafx & (PM_POWUP | PM_INRUSH_MASK)) == 0U,
	      "s5: PM_GRAFX left with POWUP and INRUSH clear");
	check(find_op(1, PM_BASE + PM_GRAFX_2712, 0U) < 0, "s5: no write to PM_GRAFX_2712");
	check(hw.set_tags_seen == 0U && hw.forbidden_tag_seen == 0U,
	      "s5/s7: no SET tag sent after POWOK failure");
	check(count_v3d_accesses() == 0U, "s5: zero accesses in any V3D range");
	check(uart_has("timeout"), "s5: prints timeout");
	check(uart_has("gpu: v3d not read: PM_GRAFX POWUP clear"),
	      "s5: gate blocks V3D read after undo");
	check(uart_has("gpu: done\n"), "s5: ends with gpu: done");
}

static void scenario_power_mrdone_timeout(void)
{
	int w_memrep;
	int w_clr_ispow;
	int w_clr_powup;

	fake_reset();
	hw.pm_grafx = 0U;
	hw.pm_grafx_2712 = 0U;
	hw.clk_state = 0U;
	hw.powok_at_inrush = 0;
	hw.powok_delay = 0;
	hw.mrdone_delay = -1; /* MRDONE never appears */
	hw.counter_step = 10ULL;

	gpuprobe_run();

	check(hw.pm_bad_password == 0U, "s5b: every PM write carries 0x5a000000");
	w_memrep = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_MEMREP, PM_MEMREP, 0U);
	w_clr_ispow = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_ISPOW, 0U,
					 w_memrep >= 0 ? (unsigned int)w_memrep + 1U : 0U);
	w_clr_powup = find_pm_write_mask(PM_BASE + PM_GRAFX, PM_POWUP | PM_INRUSH_MASK, 0U,
					 w_clr_ispow >= 0 ? (unsigned int)w_clr_ispow + 1U : 0U);
	check(w_memrep >= 0 && w_clr_ispow > w_memrep && w_clr_powup > w_clr_ispow,
	      "s5b: MRDONE timeout clears ISPOW then POWUP|INRUSH");
	check(find_pm_write_mask(PM_BASE + PM_GRAFX, PM_ISFUNC, PM_ISFUNC, 0U) < 0,
	      "s5b: ISFUNC never written on MRDONE timeout");
	check(count_v3d_accesses() == 0U, "s5b: zero V3D accesses on MRDONE timeout");
	check(hw.set_tags_seen == 0U && hw.forbidden_tag_seen == 0U, "s5b/s7: no SET tag sent");
	check(uart_has("timeout"), "s5b: prints timeout");
}

static void scenario_power_already_up(void)
{
	fake_reset();
	hw.pm_grafx = PM_POWUP | PM_POWOK | PM_ISPOW | PM_ISFUNC;
	hw.pm_grafx_2712 = PM_V3DRSTN;
	hw.clk_state = 1U;
	hw.sms_tee_cs = V3D_SMS_IDLE;
	hw.sms_ree_cs = V3D_SMS_IDLE;

	gpuprobe_run();

	check(count_pm_writes() == 0U, "s6: zero PM writes when GPU already up");
	check(hw.set_tags_seen == 0U && hw.forbidden_tag_seen == 0U,
	      "s6/s7: zero SET tags when GPU already up");
	check(find_op(1, V3D_SMS_BASE + V3D_SMS_TEE_CS, 0U) < 0,
	      "s6: no TEE_CS write when already IDLE");
	check(find_op(1, V3D_SMS_BASE + V3D_SMS_REE_CS, 0U) < 0,
	      "s6: no REE_CS write when already up");
	check(find_op(0, V3D_HUB_BASE + V3D_HUB_IDENT1, 0U) >= 0, "s6: V3D IDENT1 read");
	check(uart_has("gpu: power already up"), "s6: prints already up");
	check(uart_has("v3d: ver 71 cores 1 mmu 1 va 40 pa 40 iprev 18"),
	      "s6: decoded v3d ver 71 printed");
	check(uart_has("gpu: done\n"), "s6: ends with gpu: done");
}

/* The board's state of 2026-12-08 (see scenario_ro_board_20261208): only the clock is off. */
static void scenario_power_board_20261208(void)
{
	fake_reset();
	hw.pm_grafx = 0x706DU;
	hw.pm_grafx_2712 = 0x1040U;
	hw.clk_state = 0U;
	hw.sms_tee_cs = V3D_SMS_POWER_OFF_STATE;
	hw.sms_ree_cs = V3D_SMS_IDLE;

	gpuprobe_run();

	check(count_pm_writes() == 0U, "b2: no PM write: the domain is up and out of reset");
	check(hw.set_tags_seen == 1U && hw.forbidden_tag_seen == 0U,
	      "b2: one SET tag, SET_CLOCK_STATE {5, 1}");
	check(find_op(1, V3D_SMS_BASE + V3D_SMS_TEE_CS, 0U) >= 0, "b2: TEE_CS written");
	check(find_op(1, V3D_SMS_BASE + V3D_SMS_REE_CS, 0U) >= 0, "b2: REE_CS written");
	check(find_op(0, V3D_HUB_BASE + V3D_HUB_IDENT1, 0U) >= 0, "b2: V3D IDENT1 read");
	check(uart_has("v3d: ver 71"), "b2: decoded v3d ver 71 printed");
	check(uart_has("gpu: done\n"), "b2: ends with gpu: done");
}

/* The board's answer of 2026-12-08: the SET is accepted, the state bit stays 0, the rate is
 * measured. */
static void scenario_power_board_state_bit(void)
{
	fake_reset();
	hw.pm_grafx = 0x706DU;
	hw.pm_grafx_2712 = 0x1040U;
	hw.clk_state = 0U;
	hw.clk_state_ignores_set = 1;
	hw.clk_measured = 1150014720U;
	hw.sms_tee_cs = V3D_SMS_POWER_OFF_STATE;
	hw.sms_ree_cs = V3D_SMS_IDLE;

	gpuprobe_run();

	check(uart_has("taken as running"),
	      "b3: a measured rate after the SET is taken as running");
	check(find_op(1, V3D_SMS_BASE + V3D_SMS_TEE_CS, 0U) >= 0, "b3: TEE_CS written");
	check(uart_has("v3d: ver 71"), "b3: decoded v3d ver 71 printed");

	fake_reset();
	hw.pm_grafx = 0x706DU;
	hw.pm_grafx_2712 = 0x1040U;
	hw.clk_state = 0U;
	hw.clk_state_ignores_set = 1;
	hw.clk_measured = 0U;

	gpuprobe_run();

	check(uart_has("gpu: power failed: clock 5 still disabled"),
	      "b4: no rate measured: refused");
	check(count_v3d_accesses() == 0U, "b4: no V3D access");
}

static void scenario_power_mbox_silent(void)
{
	fake_reset();
	hw.pm_grafx = 0U;
	hw.pm_grafx_2712 = 0U;
	hw.mbox_silent = 1;
	hw.counter_step = 50000ULL;

	gpuprobe_run();

	check(hw.pm_bad_password == 0U, "s6b: PM writes carry password");
	check(hw.set_tags_seen == 0U && hw.forbidden_tag_seen == 0U,
	      "s6b/s7: no SET tag when mailbox silent");
	check(count_v3d_accesses() == 0U, "s6b: zero V3D accesses when mailbox silent");
	check(uart_has("gpu: v3d not read: no clock state"), "s6b: gate blocks V3D read");
	check(uart_has("gpu: done\n"), "s6b: ends with gpu: done");
}
#endif /* PROBE_GPU_POWER */

int main(void)
{
#ifndef PROBE_GPU_POWER
	scenario_ro_fully_up();
	scenario_ro_gpu_off();
	scenario_ro_mbox_silent();
	scenario_ro_clock_disabled();
	scenario_ro_reset_asserted();
	scenario_ro_tee_not_idle();
	scenario_ro_bad_mbox_addr();
	scenario_ro_board_20261208();
#else
	scenario_power_gpu_off();
	scenario_power_powok_timeout();
	scenario_power_mrdone_timeout();
	scenario_power_already_up();
	scenario_power_mbox_silent();
	scenario_power_board_20261208();
	scenario_power_board_state_bit();
#endif
	printf("%u checks, %u failed\n", total_checks, failed_checks);
	return failed_checks == 0U ? 0 : 1;
}
