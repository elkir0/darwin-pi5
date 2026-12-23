/*
 * Host tests for kexts/DtvGraphics/dtv_fbring.h.
 *
 * Exercises the ring transitions, epoch/forget semantics, and a 200,000-step
 * three-actor random walk (both obeying and violating dtv_fbring_may_complete).
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dtv_fbring.h"

static unsigned int checks, failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                     \
		}                                                                                  \
	} while (0)

static void test_one_frame(void)
{
	struct dtv_fbring r;
	bool replaced = false, wake = false;
	uint32_t p0, p1, p2, taken = 99u;

	memset(&r, 0, sizeof(r));
	CHECK(dtv_fbring_may_complete(&r));
	CHECK(!r.running && r.count == 0u);

	/* First frame wakes the thread, is taken, shown, and then the thread ends. */
	p0 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && wake);
	CHECK(p0 < DTV_FBRING_FRAMES && r.running && r.count == 1u);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p0);
	CHECK(dtv_fbring_done(&r));
	CHECK(r.count == 0u && r.running);
	CHECK(!dtv_fbring_take(&r, &taken));
	CHECK(!r.running);

	/* Next put after the thread ended wakes it again. */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && wake && r.running);

	/* Putting while the thread is already running does not wake it twice. */
	p2 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && !wake && p2 != p1);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	CHECK(dtv_fbring_done(&r));
	CHECK(dtv_fbring_take(&r, &taken) && taken == p2);
	CHECK(dtv_fbring_done(&r));

	/* Still running until take() observes count == 0: another put does not wake. */
	p0 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && !wake && r.running);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p0);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken) && !r.running);
}

static void test_two_frames(void)
{
	uint32_t pass;

	/* Run twice so first starts at both 0 and 1. */
	for (pass = 0u; pass < 2u; pass++) {
		struct dtv_fbring r;
		uint32_t slots[DTV_FBRING_FRAMES] = {0u, 0u};
		bool replaced = false, wake = false;
		uint32_t p0, p1, taken = 99u;

		memset(&r, 0, sizeof(r));
		if (pass == 1u) {
			(void)dtv_fbring_put(&r, &replaced, &wake);
			CHECK(dtv_fbring_take(&r, &taken));
			CHECK(dtv_fbring_done(&r));
			CHECK(!dtv_fbring_take(&r, &taken));
			CHECK(r.first == 1u);
		}

		CHECK(dtv_fbring_may_complete(&r));
		p0 = dtv_fbring_put(&r, &replaced, &wake);
		CHECK(!replaced && wake);
		CHECK(dtv_fbring_may_complete(&r));
		slots[p0] = 101u;

		p1 = dtv_fbring_put(&r, &replaced, &wake);
		CHECK(!replaced && !wake && p1 != p0);
		CHECK(!dtv_fbring_may_complete(&r));
		slots[p1] = 202u;

		CHECK(dtv_fbring_take(&r, &taken) && taken == p0 && slots[taken] == 101u);
		CHECK(!dtv_fbring_may_complete(&r));
		CHECK(dtv_fbring_done(&r));
		CHECK(dtv_fbring_may_complete(&r));

		CHECK(dtv_fbring_take(&r, &taken) && taken == p1 && slots[taken] == 202u);
		CHECK(dtv_fbring_may_complete(&r));
		CHECK(dtv_fbring_done(&r));
		CHECK(dtv_fbring_may_complete(&r));
		CHECK(!dtv_fbring_take(&r, &taken));
	}
}

static void test_third_frame_replaces_waiting(void)
{
	uint32_t pass;

	/* Test with first == 0 and first == 1. */
	for (pass = 0u; pass < 2u; pass++) {
		struct dtv_fbring r;
		uint32_t slots[DTV_FBRING_FRAMES] = {0u, 0u};
		bool replaced = false, wake = false;
		uint32_t p1, p2, p3, taken1 = 99u, taken2 = 99u;

		memset(&r, 0, sizeof(r));
		if (pass == 1u) {
			(void)dtv_fbring_put(&r, &replaced, &wake);
			CHECK(dtv_fbring_take(&r, &taken1));
			CHECK(dtv_fbring_done(&r));
			CHECK(!dtv_fbring_take(&r, &taken1));
			CHECK(r.first == 1u);
		}

		p1 = dtv_fbring_put(&r, &replaced, &wake);
		CHECK(!replaced && wake);
		slots[p1] = 1u;
		CHECK(dtv_fbring_take(&r, &taken1) && taken1 == p1);

		p2 = dtv_fbring_put(&r, &replaced, &wake);
		CHECK(!replaced && !wake && p2 != taken1 && r.count == 2u);
		slots[p2] = 2u;

		/* Third frame replaces the waiting second slot, never the copied slot. */
		p3 = dtv_fbring_put(&r, &replaced, &wake);
		CHECK(replaced && !wake);
		CHECK(p3 == p2 && p3 != taken1);
		CHECK(r.count == 2u);
		slots[p3] = 3u;
		CHECK(slots[taken1] == 1u);

		CHECK(dtv_fbring_done(&r));
		CHECK(r.count == 1u);
		CHECK(dtv_fbring_take(&r, &taken2) && taken2 == p3 && slots[taken2] == 3u);
		CHECK(dtv_fbring_done(&r));
		CHECK(r.count == 0u);
		CHECK(!dtv_fbring_take(&r, &taken2));
	}
}

static void test_forget(void)
{
	struct dtv_fbring r;
	bool replaced = false, wake = false;
	uint32_t p1, p2, p3, taken = 99u;

	memset(&r, 0, sizeof(r));

	/* Frame given before forget is not shown (forget while copying). */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	dtv_fbring_forget(&r);
	CHECK(!dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));

	/* Frame given after forget is shown. */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));

	/* One of each in the ring: before-forget dropped, after-forget shown, in order. */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	dtv_fbring_forget(&r);
	p2 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && p2 != p1);
	CHECK(!dtv_fbring_done(&r));
	CHECK(dtv_fbring_take(&r, &taken) && taken == p2);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));

	/* Replacing a pre-forget waiting frame updates its epoch so the new one is shown. */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	p2 = dtv_fbring_put(&r, &replaced, &wake);
	dtv_fbring_forget(&r);
	p3 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(replaced && p3 == p2);
	CHECK(!dtv_fbring_done(&r));
	CHECK(dtv_fbring_take(&r, &taken) && taken == p3);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));

	/* Epoch wrapping past UINT32_MAX. */
	memset(&r, 0, sizeof(r));
	r.epoch = UINT32_MAX;
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	dtv_fbring_forget(&r);
	CHECK(r.epoch == 0u);
	p2 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(!replaced && p2 != p1);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	CHECK(!dtv_fbring_done(&r));
	CHECK(dtv_fbring_take(&r, &taken) && taken == p2);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));

	/* Continue past 0 to 1 after wrap. */
	p1 = dtv_fbring_put(&r, &replaced, &wake);
	dtv_fbring_forget(&r);
	CHECK(r.epoch == 1u);
	p2 = dtv_fbring_put(&r, &replaced, &wake);
	CHECK(dtv_fbring_take(&r, &taken) && taken == p1);
	CHECK(!dtv_fbring_done(&r));
	CHECK(dtv_fbring_take(&r, &taken) && taken == p2);
	CHECK(dtv_fbring_done(&r));
	CHECK(!dtv_fbring_take(&r, &taken));
}

static uint32_t xorshift32(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

struct slot_frame {
	int surf;
	uint32_t gen; /* the surface's drawing when it was given: what must be shown */
	uint64_t seq;
	uint64_t epoch;
};

struct walk_stats {
	uint64_t puts;
	uint64_t copies;
	uint64_t shown;
	uint64_t forgotten_drops;
	uint64_t replaces;
	uint64_t late_completes;
	uint64_t surface_clobbers;
	uint64_t order_errors;
	uint64_t forget_errors;
	uint64_t count_errors;
	uint64_t wake_errors;
	uint64_t stall_errors;
};

static struct walk_stats run_walk(bool break_may_complete)
{
	enum { WALK_STEPS = 200000 };
	struct dtv_fbring r;
	struct slot_frame slots[DTV_FBRING_FRAMES];
	struct walk_stats s;
	uint32_t surf_gen[3] = {0u, 0u, 0u};
	uint32_t rng = 0x5eed1234u;
	int last_completed_surf = -1;
	bool swap_pending = false;
	bool deferred_swap = false;
	int pending_surf = -1;
	bool thread_alive = false;
	bool copying = false;
	uint32_t copy_place = 0u;
	int copy_surf = -1;
	uint32_t copy_start_gen = 0u;
	uint64_t copy_seq = 0u;
	uint64_t copy_epoch = 0u;
	uint32_t copy_steps_left = 0u;
	uint64_t next_seq = 1u;
	uint64_t last_shown_seq = 0u;
	uint64_t model_epoch = 0u;
	int step;

	memset(&r, 0, sizeof(r));
	memset(slots, 0, sizeof(slots));
	memset(&s, 0, sizeof(s));

	for (step = 0; step < WALK_STEPS; step++) {
		uint32_t roll = xorshift32(&rng) % 100u;

		if (roll < 35u) {
			/* WindowServer: draw into a surface other than last completed, then put. */
			if (!swap_pending) {
				bool replaced = false, wake = false;
				int surf;
				uint32_t place;

				if (last_completed_surf < 0) {
					surf = (int)(xorshift32(&rng) % 3u);
				} else {
					surf = (last_completed_surf + 1 +
						(int)(xorshift32(&rng) & 1u)) %
					       3;
				}
				surf_gen[surf]++;
				place = dtv_fbring_put(&r, &replaced, &wake);
				s.puts++;
				if (replaced) {
					s.replaces++;
					if (copying && place == copy_place) {
						s.order_errors++;
					}
				}
				if (wake) {
					if (thread_alive) {
						s.wake_errors++;
					}
					thread_alive = true;
				} else if (!thread_alive) {
					s.stall_errors++;
				}
				slots[place].surf = surf;
				slots[place].gen = surf_gen[surf];
				slots[place].seq = next_seq++;
				slots[place].epoch = model_epoch;
				swap_pending = true;
				deferred_swap = false;
				pending_surf = surf;

				if (break_may_complete || dtv_fbring_may_complete(&r)) {
					if ((xorshift32(&rng) & 1u) != 0u) {
						last_completed_surf = pending_surf;
						swap_pending = false;
					} else {
						deferred_swap = true;
					}
				}
			}
		} else if (roll < 70u) {
			/* Copying thread: take, copy for a random number of steps, then done. */
			if (thread_alive) {
				if (!copying) {
					uint32_t place = 0u;

					if (dtv_fbring_take(&r, &place)) {
						copying = true;
						copy_place = place;
						copy_surf = slots[place].surf;
						copy_seq = slots[place].seq;
						copy_epoch = slots[place].epoch;
						copy_start_gen = slots[place].gen;
						copy_steps_left = xorshift32(&rng) % 5u;
					} else {
						thread_alive = false;
						if (r.running || r.count != 0u) {
							s.stall_errors++;
						}
					}
				} else if (copy_steps_left > 0u) {
					copy_steps_left--;
				} else {
					bool show;

					if (surf_gen[copy_surf] != copy_start_gen) {
						s.surface_clobbers++;
					}
					show = dtv_fbring_done(&r);
					copying = false;
					s.copies++;
					if (show != (copy_epoch == model_epoch)) {
						s.forget_errors++;
					}
					if (show) {
						s.shown++;
						if (copy_seq <= last_shown_seq) {
							s.order_errors++;
						}
						last_shown_seq = copy_seq;
					} else {
						s.forgotten_drops++;
					}

					if (swap_pending &&
					    (break_may_complete || dtv_fbring_may_complete(&r))) {
						if ((xorshift32(&rng) & 1u) != 0u) {
							last_completed_surf = pending_surf;
							swap_pending = false;
							deferred_swap = false;
						} else {
							deferred_swap = true;
						}
					}
				}
			}
		} else if (roll < 95u) {
			/* Complete a waiting or deferred swap when permitted. */
			if (swap_pending && (break_may_complete || dtv_fbring_may_complete(&r))) {
				last_completed_surf = pending_surf;
				swap_pending = false;
				if (deferred_swap) {
					s.late_completes++;
					deferred_swap = false;
				}
			}
		} else {
			/* Mode change or return to console. */
			dtv_fbring_forget(&r);
			model_epoch++;
		}

		if (r.count > DTV_FBRING_FRAMES) {
			s.count_errors++;
		}
		if (r.running != thread_alive) {
			s.wake_errors++;
		}
		if (r.count > 0u && !thread_alive) {
			s.stall_errors++;
		}
		if (copying && (r.count == 0u || !thread_alive || copy_place != r.first)) {
			s.stall_errors++;
		}
	}

	/* Drain any remaining frames in the ring. */
	while (thread_alive) {
		if (!copying) {
			uint32_t place = 0u;

			if (dtv_fbring_take(&r, &place)) {
				copying = true;
				copy_place = place;
				copy_surf = slots[place].surf;
				copy_seq = slots[place].seq;
				copy_epoch = slots[place].epoch;
				copy_start_gen = slots[place].gen;
			} else {
				thread_alive = false;
			}
		} else {
			bool show;

			if (surf_gen[copy_surf] != copy_start_gen) {
				s.surface_clobbers++;
			}
			show = dtv_fbring_done(&r);
			copying = false;
			s.copies++;
			if (show != (copy_epoch == model_epoch)) {
				s.forget_errors++;
			}
			if (show) {
				s.shown++;
				if (copy_seq <= last_shown_seq) {
					s.order_errors++;
				}
				last_shown_seq = copy_seq;
			} else {
				s.forgotten_drops++;
			}
		}
	}

	if (r.count != 0u || r.running || copying) {
		s.stall_errors++;
	}
	return s;
}

static void test_random_walk(void)
{
	struct walk_stats good = run_walk(false);
	struct walk_stats bad = run_walk(true);

	CHECK(good.surface_clobbers == 0u);
	CHECK(good.order_errors == 0u);
	CHECK(good.forget_errors == 0u);
	CHECK(good.count_errors == 0u);
	CHECK(good.wake_errors == 0u);
	CHECK(good.stall_errors == 0u);
	CHECK(good.replaces == 0u);
	CHECK(good.puts > 10000u);
	CHECK(good.copies == good.puts);
	CHECK(good.shown > 0u && good.forgotten_drops > 0u);
	CHECK(good.late_completes > 0u);

	/* Breaking may_complete must expose surface clobbering. */
	CHECK(bad.surface_clobbers > 0u);
	CHECK(bad.count_errors == 0u);
	CHECK(bad.wake_errors == 0u);
	CHECK(bad.stall_errors == 0u);
	CHECK(bad.order_errors == 0u);
	CHECK(bad.forget_errors == 0u);
}

int main(void)
{
	test_one_frame();
	test_two_frames();
	test_third_frame_replaces_waiting();
	test_forget();
	test_random_walk();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
