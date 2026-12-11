/*
 * rvd_image.h -- what an [image] knob is set to when rvd starts.
 *
 * A knob speaks the hardware's own units (isp_get_knob_caps says which) and
 * may be handed back to the tuning with RSS_ISP_AUTO. The config can say all
 * three things: a number pins the knob, "auto" hands it to the tuning, and
 * leaving the key out means "no opinion".
 *
 * No opinion is the case that needs a rule, because rvd used to write 128 to
 * every knob the config left out. 128 is the neutral on Ingenic and Novatek,
 * where the knobs have no auto mode, and is out of range on a backend whose
 * units differ (brightness 0..100 on SigmaStar Infinity6C). So:
 *
 *   - the HAL publishes caps and the knob has an auto mode: leave it alone,
 *     with the tuning;
 *   - the HAL publishes caps without an auto mode: set its neutral, which on
 *     Ingenic is the 128 (or 0) rvd always wrote;
 *   - the HAL publishes no caps for the knob: the value rvd always wrote.
 *
 * A number the config names outside the knob's caps is clamped to them, and
 * the caller says so: a HAL setter may clamp silently or not at all (IMP's
 * backlight_comp takes any uint32).
 *
 * So a camera whose HAL predates the caps, or does not publish them for a
 * knob, starts exactly as it did.
 */

#ifndef RVD_IMAGE_H
#define RVD_IMAGE_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <strings.h>

#include "raptor_hal.h"

/*
 * A config value: true with *out set for a number or "auto" (RSS_ISP_AUTO),
 * false for an empty or non-numeric value, or a number outside int that is
 * not RSS_ISP_AUTO's own (INT_MIN would read as auto).
 */
static inline bool rvd_image_parse(const char *s, int *out)
{
	char *end;
	long v;

	if (!s || !*s)
		return false;
	if (strcasecmp(s, "auto") == 0) {
		*out = RSS_ISP_AUTO;
		return true;
	}
	errno = 0;
	v = strtol(s, &end, 0);
	if (end == s || *end || errno == ERANGE || v <= INT_MIN || v > INT_MAX)
		return false;
	*out = (int)v;
	return true;
}

typedef enum {
	RVD_IMAGE_SET,	   /* set the knob to *out */
	RVD_IMAGE_LEAVE,   /* leave it as the tuning has it */
	RVD_IMAGE_NO_AUTO, /* the config asks for auto on a knob without one */
	RVD_IMAGE_CLAMPED, /* the config's number is outside the caps: set *out,
			      the nearest end of the range */
} rvd_image_action_t;

/*
 * named: the config names the knob, with value val (a number or RSS_ISP_AUTO).
 * caps: the HAL's caps for the knob, or NULL where it publishes none.
 * legacy: what rvd wrote before the caps existed.
 */
static inline rvd_image_action_t
rvd_image_start_value(bool named, int val, const rss_isp_knob_t *caps, int legacy, int *out)
{
	if (named) {
		if (val == RSS_ISP_AUTO) {
			if (!(caps && caps->has_auto))
				return RVD_IMAGE_NO_AUTO;
		} else if (caps && (val < caps->min || val > caps->max)) {
			*out = val < caps->min ? caps->min : caps->max;
			return RVD_IMAGE_CLAMPED;
		}
		*out = val;
		return RVD_IMAGE_SET;
	}
	if (caps) {
		if (caps->has_auto)
			return RVD_IMAGE_LEAVE;
		*out = caps->neutral;
		return RVD_IMAGE_SET;
	}
	*out = legacy;
	return RVD_IMAGE_SET;
}

#endif /* RVD_IMAGE_H */
