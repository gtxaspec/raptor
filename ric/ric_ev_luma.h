#ifndef RIC_EV_LUMA_H
#define RIC_EV_LUMA_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	int min_ev;
	int max_luma;
	int day_ev_high;
	int day_ev_low;
	int red_ref;
	int blue_ref;
	int red_delta_high;
	int blue_delta_high;
	int red_delta_low;
	int blue_delta_low;
	int trend_max_ev;
	int trend_min_drop;
	int poll_ms;
} ric_ev_luma_config_t;

extern const ric_ev_luma_config_t ric_ev_luma_defaults;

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
} ric_ev_luma_t;

void ric_ev_luma_reset(ric_ev_luma_t *state);

bool ric_ev_luma_luma_matches(uint32_t ev, bool have_luma, uint32_t luma, uint32_t ev_floor,
			      int luma_limit);

/* Return true when the current hardware mode should be toggled. */
bool ric_ev_luma_poll(ric_ev_luma_t *state, const ric_ev_luma_config_t *cfg, bool night,
		      uint32_t ev, uint16_t red, uint16_t blue, bool have_color, bool capped_dark);
#endif
