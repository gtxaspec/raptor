#ifndef RIC_WYZE_DARK_H
#define RIC_WYZE_DARK_H

#include <stdbool.h>
#include <stdint.h>

#define WYZE_DARK_POLL_US 270000

typedef struct {
	unsigned day_samples;
	uint32_t first_day_ev;
	unsigned night_settle;
	unsigned bright_samples[2];
	unsigned red_samples[2];
	unsigned blue_samples[2];
	unsigned trend_polls;
	unsigned trend_drops;
	uint32_t trend_ev;
	unsigned recent_night_entries;
	unsigned entry_window_age;
	bool interference;
	unsigned interference_polls;
	unsigned baseline_samples;
	uint32_t baseline_ev;
	unsigned above_baseline;
	unsigned below_baseline;
} ric_wyze_dark_t;

void ric_wyze_dark_reset(ric_wyze_dark_t *state);

bool ric_wyze_dark_luma_matches(uint32_t ev, bool have_luma, uint32_t luma, uint32_t ev_floor,
				uint32_t luma_limit);

/* Return true when the current hardware mode should be toggled. */
bool ric_wyze_dark_poll(ric_wyze_dark_t *state, bool night, uint32_t ev, uint16_t red,
			uint16_t blue, bool have_color, bool capped_dark);
#endif
