#ifndef DARWINTV_ENTROPY_H
#define DARWINTV_ENTROPY_H

#include <stdint.h>

/* How the board's random number generator is reached; a host test gives its own. */
struct entropy_ops {
	uint32_t (*read)(void *ctx, uint32_t offset);
	void (*write)(void *ctx, uint32_t offset, uint32_t value);
	uint32_t (*now_us)(void *ctx);
	void *ctx;
};

enum entropy_result {
	ENTROPY_MIXED = 0, /* the whole seed has the generator's numbers in it */
	ENTROPY_NONE,	   /* this board has no generator we know */
	ENTROPY_LATE,	   /* it did not give enough in time */
	ENTROPY_FAILED,	   /* it says so itself, or it repeats itself */
};

/*
 * XOR numbers of the board's generator into the seed, whose size is a multiple of
 * 16. The seed is changed only when all of them came and were good, so it is never
 * worse than what the caller had put there.
 */
enum entropy_result entropy_mix(const struct entropy_ops *ops, uint8_t *seed, uint32_t size);

/* The same with the registers of the board the loader is built for. */
enum entropy_result entropy_mix_board(uint8_t *seed, uint32_t size);

/* A word for the console. */
const char *entropy_name(enum entropy_result result);

#endif /* DARWINTV_ENTROPY_H */
