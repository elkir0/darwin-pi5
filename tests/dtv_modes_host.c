/*
 * The mode table of dtvfbmodes=1 (kexts/DtvGraphics/dtv_modes.c), on the host.
 *
 * The expectations are literals: the IDs are what WindowServer keeps between two starts, so a
 * size that changed its ID is a bug this test must show.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include "dtv_modes.c"

static unsigned int checks, failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                     \
		}                                                                                  \
	} while (0)

struct want {
	uint32_t id, width, height;
};

static void check_table(uint32_t w, uint32_t h, const struct want *want, uint32_t count)
{
	struct dtv_modes t;
	uint32_t i;

	memset(&t, 0xa5, sizeof(t));
	dtv_modes_build(&t, w, h);
	CHECK(t.count == count);
	for (i = 0u; i < count && i < t.count; i++) {
		CHECK(t.mode[i].id == want[i].id);
		CHECK(t.mode[i].width == want[i].width && t.mode[i].height == want[i].height);
		CHECK(t.mode[i].width <= w && t.mode[i].height <= h);
		CHECK(t.mode[i].score > 0u);
		CHECK(i == 0u || t.mode[i].score < t.mode[i - 1u].score); /* the console's first */
	}
}

static void test_table_of_a_1080p_console(void)
{
	static const struct want want[] = {{0u, 1920u, 1080u}, {1u, 1600u, 900u},
					   {2u, 1280u, 720u},  {3u, 1440u, 900u},
					   {4u, 1280u, 800u},  {5u, 1024u, 768u}};

	check_table(1920u, 1080u, want, 6u);
}

/* The console's own size is not offered twice, nor anything larger in either direction, and the
 * others keep their IDs. */
static void test_table_of_a_smaller_console(void)
{
	static const struct want w800[] = {{0u, 1280u, 800u}, {2u, 1280u, 720u}, {5u, 1024u, 768u}};
	static const struct want w720[] = {{0u, 1280u, 720u}};
	static const struct want w900[] = {
	    {0u, 1440u, 900u}, {2u, 1280u, 720u}, {4u, 1280u, 800u}, {5u, 1024u, 768u}};

	check_table(1280u, 800u, w800, 3u);
	check_table(1280u, 720u, w720, 1u);
	check_table(1440u, 900u, w900, 4u);
}

static void test_table_of_no_console(void)
{
	check_table(0u, 1080u, NULL, 0u);
	check_table(1920u, 0u, NULL, 0u);
}

static void test_find(void)
{
	struct dtv_modes t;

	dtv_modes_build(&t, 1280u, 800u);
	CHECK(dtv_modes_find(&t, 0u) == &t.mode[0]);
	CHECK(dtv_modes_find(&t, 5u) == &t.mode[2]);
	CHECK(dtv_modes_find(&t, 1u) == NULL); /* 1600x900: larger than this console */
	CHECK(dtv_modes_find(&t, 6u) == NULL);
}

/* set_digital_out_mode(timing, colour), in either order: the colour is always 0. */
static void test_asked(void)
{
	struct dtv_modes t;

	dtv_modes_build(&t, 1920u, 1080u);
	CHECK(dtv_modes_asked(&t, 0u, 0u) == &t.mode[0]);
	CHECK(dtv_modes_asked(&t, 2u, 0u) == &t.mode[2]);
	CHECK(dtv_modes_asked(&t, 0u, 2u) == &t.mode[2]);
	CHECK(dtv_modes_asked(&t, 2u, 1u) == NULL);
	CHECK(dtv_modes_asked(&t, 6u, 0u) == NULL);
	CHECK(dtv_modes_asked(&t, 0x100000002ull, 0u) == NULL); /* not cut to 32 bits */
}

static void test_picture(void)
{
	uint64_t w, h;

	/* The three swaps of m27-hw-109, and no rectangle. */
	dtv_modes_picture(1280u, 720u, 1920u, 1080u, &w, &h);
	CHECK(w == 1280u && h == 720u);
	dtv_modes_picture(1024u, 768u, 1440u, 1080u, &w, &h);
	CHECK(w == 1024u && h == 768u);
	dtv_modes_picture(1920u, 1080u, 1440u, 900u, &w, &h);
	CHECK(w == 1440u && h == 900u);
	dtv_modes_picture(1920u, 1080u, 0u, 1080u, &w, &h);
	CHECK(w == 1920u && h == 1080u);
	/* The desktop's sizes, the console's own, and what is no picture of a desktop. */
	CHECK(dtv_modes_fits(1280u, 720u, 1920u, 1080u));
	CHECK(dtv_modes_fits(1920u, 1080u, 1920u, 1080u));
	CHECK(dtv_modes_fits(640u, 480u, 1920u, 1080u));
	CHECK(!dtv_modes_fits(639u, 480u, 1920u, 1080u));
	CHECK(!dtv_modes_fits(640u, 479u, 1920u, 1080u));
	CHECK(!dtv_modes_fits(1600u, 1200u, 1920u, 1080u));
	CHECK(!dtv_modes_fits(1921u, 1080u, 1920u, 1080u));
	CHECK(!dtv_modes_fits(0x100000500ull, 720u, 1920u, 1080u));
	/* 1280x720 on the whole panel (m27-hw-108: the cursor put at 640,360 came as 953,533 for an
	 * image whose hot spot is 5 pixels in). */
	CHECK(dtv_modes_to_picture(960, 0, 1920u, 1280u) == 640);
	CHECK(dtv_modes_to_picture(953, 0, 1920u, 1280u) == 635);
	CHECK(dtv_modes_to_picture(533, 0, 1080u, 720u) == 355);
	/* 1024x768 with bars: its left edge is the panel's 240. */
	CHECK(dtv_modes_to_picture(240, 240, 1440u, 1024u) == 0);
	CHECK(dtv_modes_to_picture(1679, 240, 1440u, 1024u) == 1023);
	/* Half out on the left: rounded down as on the right, no double step at 0. */
	CHECK(dtv_modes_to_picture(-1, 0, 1920u, 1280u) == -1);
	CHECK(dtv_modes_to_picture(-3, 0, 1920u, 1280u) == -2);
	/* No rectangle: as it is. */
	CHECK(dtv_modes_to_picture(-77, 5, 0u, 1280u) == -77);
}

int main(void)
{
	test_picture();
	test_table_of_a_1080p_console();
	test_table_of_a_smaller_console();
	test_table_of_no_console();
	test_find();
	test_asked();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
