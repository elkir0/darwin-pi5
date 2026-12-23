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
	/* Underscan 90% on 1920x1080 ({96, 54, 1728, 972}): panel corners and centre map back to
	 * the desktop's own corners and centre. */
	CHECK(dtv_modes_to_picture(96, 96, 1728u, 1920u) == 0);
	CHECK(dtv_modes_to_picture(54, 54, 972u, 1080u) == 0);
	CHECK(dtv_modes_to_picture(960, 96, 1728u, 1920u) == 960);
	CHECK(dtv_modes_to_picture(540, 54, 972u, 1080u) == 540);
	CHECK(dtv_modes_to_picture(1823, 96, 1728u, 1920u) == 1918);
	CHECK(dtv_modes_to_picture(1824, 96, 1728u, 1920u) == 1920);
}

static void check_underscan_yes(uint64_t sw, uint64_t sh, uint32_t aw, uint32_t ah, uint32_t pw,
				uint32_t ph, int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
	struct dtv_rect out;

	memset(&out, 0xa5, sizeof(out));
	CHECK(dtv_modes_underscan(sw, sh, aw, ah, pw, ph, rx, ry, rw, rh, &out));
	CHECK(out.x == (uint32_t)rx && out.y == (uint32_t)ry && out.width == rw &&
	      out.height == rh);
}

static void check_underscan_no(uint64_t sw, uint64_t sh, uint32_t aw, uint32_t ah, uint32_t pw,
			       uint32_t ph, int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
	struct dtv_rect out;

	memset(&out, 0xa5, sizeof(out));
	CHECK(!dtv_modes_underscan(sw, sh, aw, ah, pw, ph, rx, ry, rw, rh, &out));
	CHECK(out.x == 0u && out.y == 0u && out.width == 0u && out.height == 0u);
}

static void test_underscan(void)
{
	uint64_t w, h;

	/* 100 %: the slider at "Off", not an underscan. */
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 1920u, 1080u);
	/* 97 %, 90 %, and 75 % on a 1920x1080 panel. */
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 16, 1862u, 1048u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 54, 1728u, 972u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 240, 135, 1440u, 810u);
	/* 75 % with two pixels of rounding allowed, and three pixels below refused. */
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 241, 136, 1438u, 808u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 241, 136, 1437u, 808u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 241, 136, 1438u, 807u);
	/* 74 %: below the slider's 75 % floor. */
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 250, 140, 1420u, 800u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 249, 140, 1421u, 799u);
	/* Centring: one pixel of rounding on each side allowed, two pixels off centre refused. */
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 28, 16, 1862u, 1048u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 30, 16, 1862u, 1048u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 15, 1862u, 1048u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 17, 1862u, 1048u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 27, 16, 1862u, 1048u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 31, 16, 1862u, 1048u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 14, 1862u, 1048u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 18, 1862u, 1048u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 100, 54, 1728u, 972u);
	/* Odd sizes: either floor or ceil of the half-margin is centred, one more off is not. */
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 29, 16, 1861u, 1047u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 30, 17, 1861u, 1047u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 28, 16, 1861u, 1047u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 31, 16, 1861u, 1047u);
	check_underscan_yes(1365u, 767u, 1365u, 767u, 1365u, 767u, 68, 38, 1229u, 691u);
	check_underscan_yes(1365u, 767u, 1365u, 767u, 1365u, 767u, 171, 96, 1023u, 575u);
	check_underscan_no(1365u, 767u, 1365u, 767u, 1365u, 767u, 172, 96, 1021u, 575u);
	/* Smaller in one direction only. */
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 0, 1728u, 1080u);
	check_underscan_yes(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 54, 1920u, 972u);
	/* Empty rectangle or panel. */
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 0u, 0u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 54, 0u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 54, 1728u, 0u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 0u, 1080u, 0, 0, 1728u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 0u, 0, 0, 1728u, 972u);
	/* Outside the panel, negative origin, or uint32 overflow on x + w. */
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, -1, 54, 1728u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, -1, 1728u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 200, 54, 1728u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 120, 1728u, 972u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 1921u, 1080u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0x7fffffff, 0, 1728u, 972u);
	/* A top-left corner picture of a table timing (origin 0,0) is NOT an underscan, and
	 * dtv_modes_picture() still yields its mode size. */
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 1600u, 900u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 1440u, 900u);
	check_underscan_no(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 0, 0, 1280u, 800u);
	dtv_modes_picture(1920u, 1080u, 1440u, 900u, &w, &h);
	CHECK(w == 1440u && h == 900u);
	/* Surface matches active mode (1280x720) vs unrelated surface. */
	check_underscan_yes(1280u, 720u, 1280u, 720u, 1920u, 1080u, 96, 54, 1728u, 972u);
	check_underscan_no(1280u, 720u, 1920u, 1080u, 1920u, 1080u, 96, 54, 1728u, 972u);
	check_underscan_no(0x100000780ull, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 54, 1728u, 972u);
	/* NULL out pointer is allowed. */
	CHECK(dtv_modes_underscan(1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 96, 54, 1728u, 972u,
				  NULL));
}

int main(void)
{
	test_picture();
	test_underscan();
	test_table_of_a_1080p_console();
	test_table_of_a_smaller_console();
	test_table_of_no_console();
	test_find();
	test_asked();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
