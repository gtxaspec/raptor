#include "ric_wyze_dark.h"

#include <stdlib.h>

void ric_wyze_dark_reset(ric_wyze_dark_t *state)
{
	*state = (ric_wyze_dark_t){0};
}

bool ric_wyze_dark_luma_matches(uint32_t ev, bool have_luma, uint32_t luma, uint32_t ev_floor,
				uint32_t luma_limit)
{
	return have_luma && ev_floor > 0 && ev >= ev_floor && luma <= luma_limit;
}

static bool ev_between(uint32_t ev, uint32_t reference, double low, double high)
{
	return ev > reference * low && ev < reference * high;
}

/* Stock Wyze Cam v4 OS04D10, Dark, Auto with IR on. */
static bool wyze_dark_day_poll(ric_wyze_dark_t *state, uint32_t ev, bool capped_dark)
{
	if (ev <= 1280000 && !capped_dark) {
		state->day_samples = 0;
		return false;
	}

	if (state->day_samples == 0)
		state->first_day_ev = ev;
	if (++state->day_samples != 10)
		return false;

	state->day_samples = 0;
	if (!ev_between(ev, state->first_day_ev, 0.87, 1.13))
		return false;

	if (++state->recent_night_entries >= 4) {
		state->interference = true;
		state->recent_night_entries = 0;
		state->entry_window_age = 0;
	}
	return true;
}

/* A slow trend path also exists for daylight with little color change. */
static bool wyze_dark_trend_poll(ric_wyze_dark_t *state, uint32_t ev)
{
	if (state->trend_polls == 200) {
		state->trend_polls = 0;
		/* A drop of 200 is impossible below that prior EV, including at startup. */
		state->trend_drops = state->trend_ev >= 200 && ev <= state->trend_ev - 200
					     ? state->trend_drops + 1
					     : 0;
		state->trend_ev = ev;
	} else {
		state->trend_polls++;
	}
	return state->trend_drops >= 10 && ev <= 36000;
}

static bool wyze_dark_night_poll(ric_wyze_dark_t *state, uint32_t ev, uint16_t red, uint16_t blue,
				 bool have_color)
{
	if (state->night_settle < 6) {
		state->night_settle++;
		return false;
	}

	static const struct {
		uint32_t ev;
		int red_delta;
		int blue_delta;
		unsigned color_samples;
	} gates[] = {
		{20000, 18, 16, 5},
		{14000, 13, 12, 9},
	};

	int red_delta = abs((int)red - 272);
	int blue_delta = abs((int)blue - 271);
	for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); ++i) {
		state->bright_samples[i] = ev < gates[i].ev ? state->bright_samples[i] + 1 : 0;
		state->red_samples[i] = have_color && red_delta >= gates[i].red_delta
						? state->red_samples[i] + 1
						: 0;
		state->blue_samples[i] = have_color && blue_delta >= gates[i].blue_delta
						 ? state->blue_samples[i] + 1
						 : 0;
		if (state->bright_samples[i] >= 13 &&
		    (state->red_samples[i] >= gates[i].color_samples ||
		     state->blue_samples[i] >= gates[i].color_samples))
			return true;
	}
	return wyze_dark_trend_poll(state, ev);
}

static bool wyze_dark_interference_poll(ric_wyze_dark_t *state, uint32_t ev)
{
	if (++state->interference_polls >= 9001)
		return true;

	if (state->baseline_samples < 8) {
		if (state->baseline_samples == 0)
			state->baseline_ev = ev;
		if (++state->baseline_samples == 8) {
			if (ev_between(ev, state->baseline_ev, 0.92, 1.08))
				state->baseline_ev = ev;
			else
				state->baseline_samples = 0;
		}
		return false;
	}

	state->above_baseline = ev > state->baseline_ev * 1.12 ? state->above_baseline + 1 : 0;
	state->below_baseline = ev < state->baseline_ev * 0.88 ? state->below_baseline + 1 : 0;
	if (state->above_baseline == 3) {
		/* Stock reasserts Night with the same GPIO LED state. */
		ric_wyze_dark_reset(state);
		return false;
	}
	return state->below_baseline == 3;
}

bool ric_wyze_dark_poll(ric_wyze_dark_t *state, bool night, uint32_t ev, uint16_t red,
			uint16_t blue, bool have_color, bool capped_dark)
{
	if (state->recent_night_entries && ++state->entry_window_age >= 150) {
		state->recent_night_entries = 0;
		state->entry_window_age = 0;
	}
	if (!night)
		return wyze_dark_day_poll(state, ev, capped_dark);

	bool day = state->interference ? wyze_dark_interference_poll(state, ev)
				       : wyze_dark_night_poll(state, ev, red, blue, have_color);
	if (day) {
		unsigned entries = state->recent_night_entries;
		unsigned age = state->entry_window_age;
		ric_wyze_dark_reset(state);
		state->recent_night_entries = entries;
		state->entry_window_age = age;
	}
	return day;
}
