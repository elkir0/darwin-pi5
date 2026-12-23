/*
 * A seed from the hardware, for the kernel's random numbers.
 *
 * XNU's first random numbers (stack canaries, the keys of its zones, the seed of its
 * generator) come from /chosen/random-seed. iBoot fills it from the Secure Enclave;
 * a counter and an xorshift, what this loader did alone, can be guessed.
 *
 * The BCM2712 has Broadcom's RNG200 at 0x107d208000 (firmware device tree:
 * rng@7d208000, "brcm,bcm2711-rng200"). Registers: Linux,
 * drivers/char/hw_random/iproc-rng200.c, facts only. Taking the seed there in the
 * loader is an idea of xnu-on-pi (b80a4ff) and of Pectin (40b6d4f); the code is ours.
 */
#include <stdint.h>

#include "entropy.h"

#define RNG_CTRL 0x00u
#define RNG_CTRL_ENABLE_MASK 0x1fffu
#define RNG_CTRL_ENABLE 0x1u
#define RNG_SOFT_RESET 0x04u
#define RBG_SOFT_RESET 0x08u
#define RNG_INT_STATUS 0x18u
#define RNG_INT_FAILED 0x80000020u /* master fail lockout, NIST test failed */
#define RNG_FIFO_DATA 0x20u
#define RNG_FIFO_COUNT 0x24u
#define RNG_FIFO_COUNT_MASK 0xffu

#define BLOCK_WORDS 4u
#define SEED_MAX_WORDS 64u
#define BUDGET_US 1000000u
#define POLLS_MAX 100000000u /* should the clock itself stand still */

static void rng_restart(const struct entropy_ops *ops)
{
	uint32_t ctrl = ops->read(ops->ctx, RNG_CTRL) & ~RNG_CTRL_ENABLE_MASK;

	ops->write(ops->ctx, RNG_CTRL, ctrl);
	ops->write(ops->ctx, RNG_INT_STATUS, 0xffffffffu);
	ops->write(ops->ctx, RBG_SOFT_RESET, 1u);
	ops->write(ops->ctx, RNG_SOFT_RESET, 1u);
	ops->write(ops->ctx, RNG_SOFT_RESET, 0u);
	ops->write(ops->ctx, RBG_SOFT_RESET, 0u);
	ops->write(ops->ctx, RNG_CTRL, ctrl | RNG_CTRL_ENABLE);
}

static int block_same(const uint32_t *block, const uint32_t *other)
{
	uint32_t i;

	for (i = 0; i < BLOCK_WORDS; i++) {
		if (block[i] != other[i]) {
			return 0;
		}
	}
	return 1;
}

static int block_is(const uint32_t *block, uint32_t value)
{
	const uint32_t constant[BLOCK_WORDS] = {value, value, value, value};

	return block_same(block, constant);
}

/* Not a plain memset: the compiler may drop the last writes to a dead array. */
static void wipe(uint32_t *words, uint32_t count)
{
	volatile uint32_t *p = words;
	uint32_t i;

	for (i = 0; i < count; i++) {
		p[i] = 0;
	}
}

enum entropy_result entropy_mix(const struct entropy_ops *ops, uint8_t *seed, uint32_t size)
{
	uint32_t words[SEED_MAX_WORDS + BLOCK_WORDS]; /* the first block is thrown away */
	uint32_t wanted = size / 4u + BLOCK_WORDS;
	uint32_t got = 0;
	uint32_t polls = 0;
	uint32_t start;
	uint32_t i;
	enum entropy_result result = ENTROPY_MIXED;

	if (size == 0 || size % (4u * BLOCK_WORDS) != 0 || size / 4u > SEED_MAX_WORDS) {
		return ENTROPY_NONE;
	}
	rng_restart(ops);
	start = ops->now_us(ops->ctx);
	while (got < wanted) {
		if ((ops->read(ops->ctx, RNG_INT_STATUS) & RNG_INT_FAILED) != 0) {
			result = ENTROPY_FAILED;
			break;
		}
		if ((ops->read(ops->ctx, RNG_FIFO_COUNT) & RNG_FIFO_COUNT_MASK) == 0) {
			if (ops->now_us(ops->ctx) - start >= BUDGET_US || ++polls >= POLLS_MAX) {
				result = ENTROPY_LATE;
				break;
			}
			continue;
		}
		words[got++] = ops->read(ops->ctx, RNG_FIFO_DATA);
		if (got % BLOCK_WORDS == 0) {
			const uint32_t *block = &words[got - BLOCK_WORDS];

			if (block_is(block, 0) || block_is(block, 0xffffffffu) ||
			    (got > BLOCK_WORDS && block_same(block, block - BLOCK_WORDS))) {
				result = ENTROPY_FAILED;
				break;
			}
		}
	}
	/* The last numbers are only good if the generator is still well after them. */
	if (result == ENTROPY_MIXED &&
	    (ops->read(ops->ctx, RNG_INT_STATUS) & RNG_INT_FAILED) != 0) {
		result = ENTROPY_FAILED;
	}
	if (result == ENTROPY_MIXED) {
		for (i = 0; i < size; i++) {
			seed[i] ^= (uint8_t)(words[BLOCK_WORDS + i / 4u] >> (8u * (i % 4u)));
		}
	}
	wipe(words, SEED_MAX_WORDS + BLOCK_WORDS);
	return result;
}

const char *entropy_name(enum entropy_result result)
{
	switch (result) {
	case ENTROPY_MIXED:
		return "rng200";
	case ENTROPY_LATE:
		return "counter only, rng200 is late";
	case ENTROPY_FAILED:
		return "counter only, rng200 failed";
	case ENTROPY_NONE:
	default:
		return "counter only";
	}
}

#if defined(BOARD_RASPBERRY_PI_5)
#define RNG200_PA 0x107d208000ul
#define SYSTIMER_CLO_PA 0x107c003004ul /* 1 MHz */

static uint32_t board_read(void *ctx, uint32_t offset)
{
	return *(volatile uint32_t *)((uintptr_t)ctx + offset);
}

static void board_write(void *ctx, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)((uintptr_t)ctx + offset) = value;
	__asm__ volatile("dsb sy");
}

static uint32_t board_now_us(void *ctx)
{
	(void)ctx;
	return *(volatile uint32_t *)SYSTIMER_CLO_PA;
}

enum entropy_result entropy_mix_board(uint8_t *seed, uint32_t size)
{
	const struct entropy_ops ops = {
	    .read = board_read,
	    .write = board_write,
	    .now_us = board_now_us,
	    .ctx = (void *)RNG200_PA,
	};

	return entropy_mix(&ops, seed, size);
}
#else
enum entropy_result entropy_mix_board(uint8_t *seed, uint32_t size)
{
	(void)seed;
	(void)size;
	return ENTROPY_NONE;
}
#endif
