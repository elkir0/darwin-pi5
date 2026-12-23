/*
 * What the GPU's jobs wrote in the surfaces that are shown (iokit/Kernel/arm/dtv_v3d_damage.h),
 * on the host: tests/test_dtv_v3d_damage.py.  The rules one by one, then random jobs on small
 * surfaces whose texels are really written, compared with what is told when it is asked for.
 * The last line is "N checks, F failed".
 */
#include <stdio.h>
#include <string.h>

#include "dtv_v3d_damage.h"

static unsigned long checks, failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			if (failures++ < 20)                                                       \
				printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);        \
		}                                                                                  \
	} while (0)

static struct dtv_v3d_damage_book book;

static struct dtv_v3d_damage take(uint32_t page)
{
	struct dtv_v3d_damage damage;

	memset(&damage, 0xff, sizeof(damage));
	dtv_v3d_damage_take(&book, page, &damage);
	return damage;
}

static bool nothing(struct dtv_v3d_damage d)
{
	return d.known == 1 && (d.rect.x1 <= d.rect.x0 || d.rect.y1 <= d.rect.y0);
}

/* The places of the book: the first question, a BO that goes, more surfaces than places. */
static void test_followed(void)
{
	memset(&book, 0, sizeof(book));
	CHECK(dtv_v3d_damage_find(&book, 0) == NULL && dtv_v3d_damage_find(&book, 9) == NULL);
	CHECK(take(9).known == 0 && nothing(take(9)));
	dtv_v3d_damage_forget(&book, 8);
	dtv_v3d_damage_forget(&book, 0);
	CHECK(nothing(take(9)));
	dtv_v3d_damage_forget(&book, 9);
	CHECK(dtv_v3d_damage_find(&book, 9) == NULL);
	CHECK(take(9).known == 0 && nothing(take(9)));

	/* 9 is asked for all the time, the others in turn: it stays, the oldest leaves. */
	for (uint32_t page = 100; page < 100 + 3 * DTV_V3D_DAMAGE_SURFACES; page++) {
		CHECK(take(page).known == 0);
		CHECK(nothing(take(9)));
		CHECK(nothing(take(page)));
		if (page >= 100 + DTV_V3D_DAMAGE_SURFACES - 1) {
			CHECK(dtv_v3d_damage_find(&book, page - DTV_V3D_DAMAGE_SURFACES + 1) ==
			      NULL);
			CHECK(dtv_v3d_damage_find(&book, page - DTV_V3D_DAMAGE_SURFACES + 2) !=
			      NULL);
		}
	}
	printf("test_followed\n");
}

/* The driver's own moves of the seed, in either order, over the wrap, and one lost. */
static void test_seeds(void)
{
	struct dtv_v3d_followed *f;

	memset(&book, 0, sizeof(book));
	(void)take(9);
	f = dtv_v3d_damage_find(&book, 9);
	CHECK(f->damage.seeds == 0);
	dtv_v3d_damage_seed(f, 4);
	CHECK(take(9).seed == 4 && take(9).seeds == 1); /* told once, kept: the moves stay own */
	dtv_v3d_damage_seed(f, 6);
	CHECK(take(9).seed == 6 && take(9).seeds == 5); /* 5 was somebody else's */
	dtv_v3d_damage_seed(f, 5);
	CHECK(take(9).seed == 6 && take(9).seeds == 7);
	dtv_v3d_damage_seed(f, 6);
	CHECK(take(9).seeds == 7);
	dtv_v3d_damage_seed(f, 6 + 63);
	CHECK(take(9).seed == 69 && take(9).seeds == (7ULL << 63 | 1u));
	dtv_v3d_damage_seed(f, 69 + 64);
	CHECK(take(9).seed == 133 && take(9).seeds == 1);
	dtv_v3d_damage_seed(f, 133 - 64); /* too old to be kept: as if the seed began again */
	CHECK(take(9).seed == 69 && take(9).seeds == 1);
	dtv_v3d_damage_seed(f, UINT32_MAX);
	dtv_v3d_damage_seed(f, 0);
	dtv_v3d_damage_seed(f, 2);
	CHECK(take(9).seed == 2 && take(9).seeds == (1u | 4u | 8u));
	dtv_v3d_damage_forget(&book, 9);
	CHECK(take(9).seeds == 0);
	printf("test_seeds\n");
}

/* ---- Random ------------------------------------------------------------------------------------
 */

#define SURFACES 12 /* more than the places of the book */
#define WIDTH 24
#define HEIGHT 10

static uint32_t state = 12345;

static uint32_t below(uint32_t n)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state % n;
}

static struct {
	bool written[HEIGHT][WIDTH]; /* since it was last asked for */
	bool everywhere;	     /* a job was not to be believed, or it was never asked for */
	struct dtv_v3d_rect claimed; /* what honest jobs claimed, together */
} model[SURFACES];

static void claim(int s, uint32_t y, uint32_t x)
{
	struct dtv_v3d_rect *r = &model[s].claimed;

	if (r->x1 == 0) {
		*r = (struct dtv_v3d_rect){x, y, x + 1, y + 1};
		return;
	}
	r->x0 = x < r->x0 ? x : r->x0;
	r->y0 = y < r->y0 ? y : r->y0;
	r->x1 = x + 1 > r->x1 ? x + 1 : r->x1;
	r->y1 = y + 1 > r->y1 ? y + 1 : r->y1;
}

/* A job that writes a rectangle of up to two surfaces and names a third. */
static void job(void)
{
	const struct dtv_v3d_image image = {WIDTH, HEIGHT, WIDTH * 4, 256};
	struct dtv_v3d_damage_claim claims[3];
	uint32_t count = 0;
	int first = (int)below(SURFACES);

	for (int i = 0; i < 3; i++) {
		const int s = (first + i * 5) % SURFACES;
		const uint32_t x = below(WIDTH), y = below(HEIGHT);
		const uint32_t w = below(WIDTH - x + 1), h = below(HEIGHT - y + 1);
		struct dtv_v3d_damage_claim c = {
		    (uint32_t)s + 2, DTV_V3D_WRITES_RECT, 256, WIDTH * 4,
		    x * 4,	     (x + w) * 4,	  y,   y + h};
		const uint32_t mood = below(40);

		if (i == 2) {
			c.writes = DTV_V3D_WRITES_NOTHING;
		} else {
			for (uint32_t row = y; row < y + h; row++) {
				for (uint32_t column = x; column < x + w; column++) {
					model[s].written[row][column] = true;
					claim(s, row, column);
				}
			}
			if (mood == 0) {
				c.writes = DTV_V3D_WRITES_EVERYWHERE + below(3);
			} else if (mood == 1) {
				c.stride += 4;
			} else if (mood == 2) {
				c.offset = 0;
			} else if (mood == 3) {
				c.x1 = c.x1 > c.x0 ? c.x1 - 3 : c.x1; /* a texel written in part */
			} else if (mood == 4 && x + w == WIDTH && y + h == HEIGHT) {
				c.x1 = UINT32_MAX; /* past the edges, as a tile goes */
				c.y1 = UINT32_MAX;
			}
			model[s].everywhere |= mood <= 2;
		}
		if (mood == 5) {
			model[s].everywhere = true; /* named, not told */
			continue;
		}
		claims[count++] = c;
	}
	for (int i = 0; i < 3; i++) {
		const int s = (first + i * 5) % SURFACES;
		struct dtv_v3d_followed *f = dtv_v3d_damage_find(&book, 1000u + (uint32_t)s);

		if (f != NULL) {
			dtv_v3d_damage_job(f, (uint32_t)s + 2, &image, claims, count);
		}
	}
}

static void ask(int s)
{
	const bool followed = dtv_v3d_damage_find(&book, 1000u + (uint32_t)s) != NULL;
	const struct dtv_v3d_damage d = take(1000u + (uint32_t)s);

	CHECK(d.known == (followed && !model[s].everywhere));
	if (d.known) {
		CHECK(d.rect.x1 <= WIDTH && d.rect.y1 <= HEIGHT);
		CHECK(memcmp(&d.rect, &model[s].claimed, sizeof(d.rect)) == 0);
		for (uint32_t y = 0; y < HEIGHT; y++) {
			for (uint32_t x = 0; x < WIDTH; x++) {
				CHECK(!model[s].written[y][x] || (x >= d.rect.x0 && x < d.rect.x1 &&
								  y >= d.rect.y0 && y < d.rect.y1));
			}
		}
	}
	memset(&model[s], 0, sizeof(model[s]));
}

static void test_random(void)
{
	unsigned long parts = 0;

	memset(&book, 0, sizeof(book));
	for (int step = 0; step < 200000; step++) {
		const uint32_t what = below(16);

		if (what < 8) {
			job();
		} else if (what < 15) {
			const int s = (int)below(below(3) == 0 ? SURFACES : 3);

			ask(s);
			parts += dtv_v3d_damage_find(&book, 1000u + (uint32_t)s) != NULL;
		} else if (below(20) == 0) {
			dtv_v3d_damage_forget(&book, 1000u + below(SURFACES));
		}
	}
	CHECK(parts > 50000);
	printf("test_random\n");
}

int main(void)
{
	test_followed();
	test_seeds();
	test_random();
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0;
}
