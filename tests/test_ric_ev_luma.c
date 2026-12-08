#include "greatest.h"

#include "ric_ev_luma.h"

TEST ev_luma_confirmation(void)
{
	ric_ev_luma_t state = {0};

	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 731081, 272, 271,
					 true, true));
	ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 731081, 272, 271, true,
				 false));
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 731081, 272, 271,
					 true, true));
	ASSERT(ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 731081, 272, 271, true,
				true));

	ric_ev_luma_reset(&state);
	for (int i = 0; i < 18; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 3341, 245, 178, true,
					 false));
	ASSERT(ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 3341, 245, 178, true, false));

	ric_ev_luma_reset(&state);
	for (int i = 0; i < 25; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 3341, 272, 271, true,
					 false));
	PASS();
}

TEST ev_luma_luma_gate(void)
{
	ASSERT(!ric_ev_luma_luma_matches(731081, true, 27, 0, 27));
	ASSERT(!ric_ev_luma_luma_matches(731081, false, 27, 731000, 27));
	ASSERT(!ric_ev_luma_luma_matches(730999, true, 27, 731000, 27));
	ASSERT(ric_ev_luma_luma_matches(731000, true, 27, 731000, 27));
	ASSERT(ric_ev_luma_luma_matches(731081, true, 26, 731000, 27));
	ASSERT(!ric_ev_luma_luma_matches(731081, true, 28, 731000, 27));

	ASSERT(!ric_ev_luma_luma_matches(1279999, false, 0, 1280000, -1));
	ASSERT(!ric_ev_luma_luma_matches(1280000, false, 0, 1280000, -1));
	ASSERT(ric_ev_luma_luma_matches(1280001, false, 0, 1280000, -1));
	ASSERT(!ric_ev_luma_luma_matches(1280001, true, 0, 1280000, -2));
	PASS();
}

TEST ev_luma_rejects_unstable_day_window(void)
{
	ric_ev_luma_t state = {0};
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 731081, 272, 271,
					 true, true));
	ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, false, 830000, 272, 271, true,
				 true));
	ASSERT_EQ(0, state.day_samples);
	PASS();
}

TEST ev_luma_night_requires_consecutive_ev_and_color(void)
{
	ric_ev_luma_t state = {0};

	/* Six settle polls, then 12 bright polls. A dark poll breaks that run. */
	for (int i = 0; i < 18; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 19000, 290, 271, true,
					 false));
	ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 21000, 290, 271, true,
				 false));
	for (int i = 0; i < 12; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 19000, 290, 271, true,
					 false));

	/* Brightness is ready, but a missing AWB sample clears the color runs. */
	ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 19000, 290, 271, false,
				 false));
	for (int i = 0; i < 4; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 19000, 290, 271, true,
					 false));
	ASSERT(ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 19000, 290, 271, true, false));
	PASS();
}

TEST ev_luma_trend_counts_only_real_drops(void)
{
	ric_ev_luma_t state = {0};

	/* A constant low EV must never qualify, including the first checkpoint. */
	for (int i = 0; i < 6 + 11 * 201; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 100, 272, 271, true,
					 false));
	ASSERT_EQ(0, state.trend_drops);

	/* Establish a reference, then make ten measured drops of 200 EV. */
	ric_ev_luma_reset(&state);
	for (int i = 0; i < 6; ++i)
		ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, 35000, 272, 271, true,
					 false));
	for (int point = 0; point <= 10; ++point) {
		uint32_t ev = 35000 - point * 200;
		for (int i = 0; i < 200; ++i)
			ASSERT(!ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, ev, 272, 271,
						 true, false));
		ASSERT_EQ(point == 10, ric_ev_luma_poll(&state, &ric_ev_luma_defaults, true, ev,
							272, 271, true, false));
	}
	PASS();
}

SUITE(ric_ev_luma_suite)
{
	RUN_TEST(ev_luma_confirmation);
	RUN_TEST(ev_luma_luma_gate);
	RUN_TEST(ev_luma_rejects_unstable_day_window);
	RUN_TEST(ev_luma_night_requires_consecutive_ev_and_color);
	RUN_TEST(ev_luma_trend_counts_only_real_drops);
}
