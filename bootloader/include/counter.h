#ifndef DARWINTV_COUNTER_H
#define DARWINTV_COUNTER_H

#include <stdint.h>

/* The rate macOS's userland is written for. */
#define COUNTER_APPLE_HZ 24000000u

/*
 * Run the cores' counter at 24 MHz where the board lets us, and say the rate it
 * runs at: 24 MHz when that was measured, else cntfrq, with everything as it was.
 * boot_args is the payload's line; "dtvcounter=0" in it leaves the counter alone.
 */
uint64_t counter_start(uint64_t cntfrq, const char *boot_args);

/* The two decisions, apart from the registers so that a host can test them. */
int counter_asked(const char *boot_args);
int counter_matches(uint64_t ticks, uint32_t elapsed_us, uint32_t hz);

#endif /* DARWINTV_COUNTER_H */
