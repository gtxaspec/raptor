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

SUITE(ric_wyze_dark_suite)
{
	RUN_TEST(wyze_dark_confirmation);
}
