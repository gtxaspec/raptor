#include "ric_ev_luma.h"

#include <stdlib.h>

const ric_ev_luma_config_t ric_ev_luma_defaults = {
	.min_ev = 731000,
	.max_luma = 27,
	.day_ev_high = 20000,
	.day_ev_low = 14000,
	.red_ref = 272,
	.blue_ref = 271,
	.red_delta_high = 18,
	.blue_delta_high = 16,
	.red_delta_low = 13,
	.blue_delta_low = 12,
	.trend_max_ev = 36000,
	.trend_min_drop = 200,
	.poll_ms = 270,
};

void ric_ev_luma_reset(ric_ev_luma_t *state)
{
	*state = (ric_ev_luma_t){0};
}

bool ric_ev_luma_luma_matches(uint32_t ev, bool have_luma, uint32_t luma, uint32_t ev_floor,
			      int luma_limit)
{
	if (ev_floor == 0)
		return false;
	if (luma_limit == -1)
		return ev > ev_floor;
	return luma_limit >= 0 && have_luma && ev >= ev_floor && luma <= (uint32_t)luma_limit;
}

static bool ev_between(uint32_t ev, uint32_t reference, double low, double high)
{
	return ev > reference * low && ev < reference * high;
}

/* Confirm darkness using the EV and luma gate at the calibrated sensor rate. */
static bool ev_luma_day_poll(ric_ev_luma_t *state, uint32_t ev, bool capped_dark)
{
	if (!capped_dark) {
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
static bool ev_luma_trend_poll(ric_ev_luma_t *state, const ric_ev_luma_config_t *cfg, uint32_t ev)
{
	if (state->trend_polls == 200) {
		state->trend_polls = 0;
		uint32_t drop = (uint32_t)cfg->trend_min_drop;
		state->trend_drops = state->trend_ev >= drop && ev <= state->trend_ev - drop
					     ? state->trend_drops + 1
					     : 0;
		state->trend_ev = ev;
	} else {
		state->trend_polls++;
	}
	return state->trend_drops >= 10 && ev <= (uint32_t)cfg->trend_max_ev;
}

static bool ev_luma_night_poll(ric_ev_luma_t *state, const ric_ev_luma_config_t *cfg, uint32_t ev,
			       uint16_t red, uint16_t blue, bool have_color)
{
	if (state->night_settle < 6) {
		state->night_settle++;
		return false;
	}

	const struct {
		uint32_t ev;
		int red_delta;
		int blue_delta;
		unsigned color_samples;
	} gates[] = {
		{(uint32_t)cfg->day_ev_high, cfg->red_delta_high, cfg->blue_delta_high, 5},
		{(uint32_t)cfg->day_ev_low, cfg->red_delta_low, cfg->blue_delta_low, 9},
	};

	int red_delta = abs((int)red - cfg->red_ref);
	int blue_delta = abs((int)blue - cfg->blue_ref);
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
	return ev_luma_trend_poll(state, cfg, ev);
}

static bool ev_luma_interference_poll(ric_ev_luma_t *state, uint32_t ev)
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
		ric_ev_luma_reset(state);
		return false;
	}
	return state->below_baseline == 3;
}

bool ric_ev_luma_poll(ric_ev_luma_t *state, const ric_ev_luma_config_t *cfg, bool night,
		      uint32_t ev, uint16_t red, uint16_t blue, bool have_color, bool capped_dark)
{
	if (state->recent_night_entries && ++state->entry_window_age >= 150) {
		state->recent_night_entries = 0;
		state->entry_window_age = 0;
	}
	if (!night)
		return ev_luma_day_poll(state, ev, capped_dark);

	bool day = state->interference ? ev_luma_interference_poll(state, ev)
				       : ev_luma_night_poll(state, cfg, ev, red, blue, have_color);
	if (day) {
		unsigned entries = state->recent_night_entries;
		unsigned age = state->entry_window_age;
		ric_ev_luma_reset(state);
		state->recent_night_entries = entries;
		state->entry_window_age = age;
	}
	return day;
}
