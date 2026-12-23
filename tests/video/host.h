/*
 * host.h: what the programs of tests/video share.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HOST_H
#define HOST_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "guard.h"

/* A FourCharCode as it is written: 'hvc1', not the bytes of the word. */
static inline const char *fourcc(FourCharCode code, char out[5])
{
	out[0] = (char)(code >> 24);
	out[1] = (char)(code >> 16);
	out[2] = (char)(code >> 8);
	out[3] = (char)code;
	out[4] = '\0';
	return out;
}

static inline uint64_t now_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

#endif /* HOST_H */
