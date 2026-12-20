/* SPDX-License-Identifier: BSD-3-Clause AND MIT */
/*
 * The rate of the cores' counter.
 *
 * Every Mac with Apple's cores counts at 24 MHz, and some of macOS's userland has
 * that written in: Swift's concurrency runtime turns a deadline into ticks by
 * itself. The Pi 5 counts its 54 MHz crystal, so such a deadline is already past
 * when it is made: on the board every Task.sleep() of half a second lasted 0.000 s
 * (m27-hw-48), and whoever waits in a loop that way burns a core for nothing
 * (imagent two and a half of them, axassetsd one).
 *
 * The counter of all the cores goes through one divider, the local prescaler at
 * 0x107c280008: rate = 54 MHz * value / 2^31. The address is Arm's (TF-A,
 * plat/rpi/rpi5/include/rpi_hw.h, RPI4_LOCAL_CONTROL_PRESCALER; its setup writes
 * 2^31, "divide by 1"). The value for 24 MHz and the check against the 1 MHz
 * system timer are Pectin's, by way of Project Malum (95b707d,
 * malum-xlate/rpi5/rpi5_setup.c), which does it in its own EL3 firmware; here the
 * firmware of the EEPROM stays, and the loader does it at EL2, at each boot.
 * CNTFRQ_EL0 can only be written at EL3 and goes on saying 54 MHz: XNU takes the
 * rate from the device tree, never from there.
 *
 * Copyright (c) 2024, Mario Bălănică <mariobalanica02@gmail.com>
 * Copyright (c) 2026 pectin contributors
 * (THIRD_PARTY_LICENSES.md)
 */
#include <stdint.h>

#include "counter.h"

#define PRESCALER_PA 0x107c280008ul
#define PRESCALER_ONE 0x80000000u
#define PRESCALER_24MHZ 0x38e38e39u    /* round(2^31 * 24 / 54) */
#define SYSTIMER_CLO_PA 0x107c003004ul /* 1 MHz, its own clock */
#define MEASURE_US 10000u
#define MEASURE_POLLS 1000000u

int counter_asked(const char *boot_args)
{
	static const char off[] = "dtvcounter=0";
	uint32_t i;
	uint32_t k;

	for (i = 0; boot_args != 0 && boot_args[i] != '\0'; i++) {
		if (i != 0 && boot_args[i - 1] != ' ') {
			continue;
		}
		for (k = 0; off[k] != '\0' && boot_args[i + k] == off[k]; k++) {
		}
		if (off[k] == '\0' && (boot_args[i + k] == ' ' || boot_args[i + k] == '\0')) {
			return 0;
		}
	}
	return 1;
}

/* Within half a percent of the rate; a reading that came late proves nothing. */
int counter_matches(uint64_t ticks, uint32_t elapsed_us, uint32_t hz)
{
	uint64_t expected = (uint64_t)elapsed_us * hz / 1000000u;

	return elapsed_us >= MEASURE_US && elapsed_us <= MEASURE_US + 100u &&
	       ticks > expected - expected / 200u && ticks < expected + expected / 200u;
}

#if defined(BOARD_RASPBERRY_PI_5)
static uint64_t counter_now(void)
{
	uint64_t value;

	__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(value));
	return value;
}

static int counter_measured(uint32_t hz)
{
	volatile uint32_t *clo = (volatile uint32_t *)SYSTIMER_CLO_PA;
	uint32_t start_us = *clo;
	uint64_t start = counter_now();
	uint32_t poll;

	for (poll = 0; poll < MEASURE_POLLS; poll++) {
		uint32_t elapsed = *clo - start_us;

		if (elapsed >= MEASURE_US) {
			return counter_matches(counter_now() - start, elapsed, hz);
		}
	}
	return 0;
}

uint64_t counter_start(uint64_t cntfrq, const char *boot_args)
{
	volatile uint32_t *prescaler = (volatile uint32_t *)PRESCALER_PA;

	if (!counter_asked(boot_args)) {
		return cntfrq;
	}
	*prescaler = PRESCALER_24MHZ;
	__asm__ volatile("dsb sy");
	if (counter_measured(COUNTER_APPLE_HZ)) {
		return COUNTER_APPLE_HZ;
	}
	*prescaler = PRESCALER_ONE;
	__asm__ volatile("dsb sy");
	return cntfrq;
}
#else
uint64_t counter_start(uint64_t cntfrq, const char *boot_args)
{
	(void)boot_args;
	return cntfrq;
}
#endif
