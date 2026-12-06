#include "greatest.h"

#include "ric_wyze_dark.h"

TEST wyze_dark_confirmation(void)
{
	ric_wyze_dark_t state = {0};

	for (int i = 0; i < 10; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, false, 1280000, 272, 271, true, false));
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, false, 1429272, 272, 271, true, false));
	ASSERT(ric_wyze_dark_poll(&state, false, 1429272, 272, 271, true, false));

	ric_wyze_dark_reset(&state);
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, false, 731081, 272, 271, true, true));
	ASSERT(!ric_wyze_dark_poll(&state, false, 731081, 272, 271, true, false));
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, false, 731081, 272, 271, true, true));
	ASSERT(ric_wyze_dark_poll(&state, false, 731081, 272, 271, true, true));

	ric_wyze_dark_reset(&state);
	for (int i = 0; i < 18; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 3341, 245, 178, true, false));
	ASSERT(ric_wyze_dark_poll(&state, true, 3341, 245, 178, true, false));

	ric_wyze_dark_reset(&state);
	for (int i = 0; i < 25; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 3341, 272, 271, true, false));
	PASS();
}

TEST wyze_dark_luma_gate(void)
{
	ASSERT(!ric_wyze_dark_luma_matches(731081, true, 27, 0, 27));
	ASSERT(!ric_wyze_dark_luma_matches(731081, false, 27, 731000, 27));
	ASSERT(!ric_wyze_dark_luma_matches(730999, true, 27, 731000, 27));
	ASSERT(ric_wyze_dark_luma_matches(731000, true, 27, 731000, 27));
	ASSERT(ric_wyze_dark_luma_matches(731081, true, 26, 731000, 27));
	ASSERT(!ric_wyze_dark_luma_matches(731081, true, 28, 731000, 27));
	PASS();
}

TEST wyze_dark_rejects_unstable_day_window(void)
{
	ric_wyze_dark_t state = {0};
	for (int i = 0; i < 9; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, false, 1400000, 272, 271, true, false));
	ASSERT(!ric_wyze_dark_poll(&state, false, 1600000, 272, 271, true, false));
	ASSERT_EQ(0, state.day_samples);
	PASS();
}

TEST wyze_dark_night_requires_consecutive_ev_and_color(void)
{
	ric_wyze_dark_t state = {0};

	/* Six settle polls, then 12 bright polls. A dark poll breaks that run. */
	for (int i = 0; i < 18; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 19000, 290, 271, true, false));
	ASSERT(!ric_wyze_dark_poll(&state, true, 21000, 290, 271, true, false));
	for (int i = 0; i < 12; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 19000, 290, 271, true, false));

	/* Brightness is ready, but a missing AWB sample clears the color runs. */
	ASSERT(!ric_wyze_dark_poll(&state, true, 19000, 290, 271, false, false));
	for (int i = 0; i < 4; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 19000, 290, 271, true, false));
	ASSERT(ric_wyze_dark_poll(&state, true, 19000, 290, 271, true, false));
	PASS();
}

TEST wyze_dark_trend_counts_only_real_drops(void)
{
	ric_wyze_dark_t state = {0};

	/* A constant low EV must never qualify, including the first checkpoint. */
	for (int i = 0; i < 6 + 11 * 201; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 100, 272, 271, true, false));
	ASSERT_EQ(0, state.trend_drops);

	/* Establish a reference, then make ten measured drops of 200 EV. */
	ric_wyze_dark_reset(&state);
	for (int i = 0; i < 6; ++i)
		ASSERT(!ric_wyze_dark_poll(&state, true, 35000, 272, 271, true, false));
	for (int point = 0; point <= 10; ++point) {
		uint32_t ev = 35000 - point * 200;
		for (int i = 0; i < 200; ++i)
			ASSERT(!ric_wyze_dark_poll(&state, true, ev, 272, 271, true, false));
		ASSERT_EQ(point == 10, ric_wyze_dark_poll(&state, true, ev, 272, 271, true, false));
	}
	PASS();
}

SUITE(ric_wyze_dark_suite)
{
	RUN_TEST(wyze_dark_confirmation);
	RUN_TEST(wyze_dark_luma_gate);
	RUN_TEST(wyze_dark_rejects_unstable_day_window);
	RUN_TEST(wyze_dark_night_requires_consecutive_ev_and_color);
	RUN_TEST(wyze_dark_trend_counts_only_real_drops);
}
