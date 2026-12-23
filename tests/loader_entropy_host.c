/*
 * The loader's reading of the RNG200 (bootloader/src/entropy.c) against a strict model
 * of the block. tests/test_loader_entropy.py builds it and gives one scenario by name.
 */
#include <stdio.h>
#include <string.h>

#include "entropy.h"

enum mode { GOOD, NEVER, STOPS, FAILS_FIRST, FAILS_LAST, ZERO, ONES, REPEATS, CLOCK_STOPS };

struct model {
	enum mode mode;
	uint32_t now;
	uint32_t ctrl;
	uint32_t rng_reset;
	uint32_t rbg_reset;
	uint32_t status;
	uint32_t resets;
	uint32_t given;
	uint32_t ready_at;
	uint64_t state;
	int misuse;
};

static uint32_t next_word(struct model *m)
{
	uint32_t word;

	m->state = m->state * 6364136223846793005ull + 1442695040888963407ull;
	word = (uint32_t)(m->state >> 32);
	if (m->mode == ZERO && m->given >= 8 && m->given < 12) {
		word = 0;
	} else if (m->mode == ONES && m->given >= 8 && m->given < 12) {
		word = 0xffffffffu;
	} else if (m->mode == REPEATS && m->given >= 8) {
		word = 0x1000u + m->given % 4u;
	}
	return word;
}

static int running(const struct model *m)
{
	return (m->ctrl & 0x1fffu) == 1u && m->rng_reset == 0 && m->rbg_reset == 0 && m->resets == 2;
}

static uint32_t model_read(void *ctx, uint32_t offset)
{
	struct model *m = ctx;

	m->now += m->mode != CLOCK_STOPS;
	switch (offset) {
	case 0x00:
		return m->ctrl;
	case 0x18:
		if (m->mode == FAILS_FIRST && m->given >= 5) {
			return 0x20u;
		}
		if (m->mode == FAILS_LAST && m->given >= 68) {
			return 0x80000000u;
		}
		return m->status | 0x20001u; /* start-up done, bits counted: no failure */
	case 0x24:
		if (!running(m) || m->mode == NEVER || m->mode == CLOCK_STOPS ||
		    (m->mode == STOPS && m->given >= 40) || m->now < m->ready_at) {
			return 0x100u; /* bits above the count are not the count */
		}
		return 0x101u;
	case 0x20:
		if (!running(m) || m->now < m->ready_at) {
			m->misuse = 1; /* read while empty */
			return 0xdeadbeefu;
		}
		m->ready_at = m->now + 3u;
		{
			uint32_t word = next_word(m);

			m->given++;
			return word;
		}
	default:
		m->misuse = 1;
		return 0;
	}
}

static void model_write(void *ctx, uint32_t offset, uint32_t value)
{
	struct model *m = ctx;

	switch (offset) {
	case 0x00:
		m->ctrl = value;
		break;
	case 0x04:
		m->resets += value == 1u && (m->ctrl & 0x1fffu) == 0;
		m->rng_reset = value;
		break;
	case 0x08:
		m->resets += value == 1u && (m->ctrl & 0x1fffu) == 0;
		m->rbg_reset = value;
		break;
	case 0x18:
		m->status &= ~value;
		break;
	default:
		m->misuse = 1;
	}
}

static uint32_t model_now(void *ctx)
{
	return ((struct model *)ctx)->now;
}

int main(int argc, char **argv)
{
	static const char *const names[] = {"good",        "never", "stops", "fails-first",
	                                    "fails-last", "zero",  "ones",  "repeats",
	                                    "clock-stops"};
	struct model m = {.ctrl = 0xa000u | 0x7u, .status = 0x80000020u, .state = 42};
	struct entropy_ops ops = {model_read, model_write, model_now, &m};
	uint8_t seed[256 + 16];
	enum entropy_result result;
	uint32_t size = 256;
	uint32_t i;

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (argc > 1 && strcmp(argv[1], names[i]) == 0) {
			break;
		}
	}
	if (argc > 2) {
		size = (uint32_t)(argv[2][0] == 'o' ? 250 : argv[2][0] == 'b' ? 272 : 0);
	}
	m.mode = (enum mode)i;
	m.now = 0xfffffff0u; /* the clock wraps during the read */
	memset(seed, 0x5a, sizeof(seed));
	result = entropy_mix(&ops, seed, size);
	printf("%s %u %u %d %x ", entropy_name(result), m.given, m.now + 0x10u, m.misuse, m.ctrl);
	for (i = 0; i < sizeof(seed); i++) {
		printf("%02x", seed[i]);
	}
	printf("\n");
	return 0;
}
