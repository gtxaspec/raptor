/*
 * ric_main.c -- Raptor IR-Cut Day/Night Control Daemon
 *
 * Monitors ISP exposure via HAL and switches between day and night
 * modes with hysteresis. Controls IR-cut filter (single or dual GPIO)
 * and IR LED enable.
 *
 * Supports manual override via raptorctl: ric mode auto|day|night
 */

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/stat.h>

#include "ric.h"
#include "ric_json.h"

/*
 * The config file is a system boundary like the ctrl socket: the same
 * ranges set-threshold enforces apply here, clamped to the nearest
 * bound (the pulse_ms precedent). One line names what changed --
 * a silently corrected config is a debugging session.
 */
static const char *const trigger_names[] = {"luma", "gain", "adc", "photo", "ev_luma"};

static bool parse_trigger(const char *name, ric_trigger_t *trigger)
{
	for (size_t i = 0; i < sizeof(trigger_names) / sizeof(trigger_names[0]); ++i) {
		if (strcmp(name, trigger_names[i]) == 0) {
			*trigger = (ric_trigger_t)i;
			return true;
		}
	}
	return false;
}

static char clamped_keys[128];

static int cfg_clamp(const char *key, int val, int lo, int hi)
{
	int out = val < lo ? lo : (val > hi ? hi : val);
	if (out != val) {
		size_t len = strlen(clamped_keys);
		snprintf(clamped_keys + len, sizeof(clamped_keys) - len, "%s%s", len ? ", " : "",
			 key);
	}
	return out;
}

static const struct {
	const char *key;
	size_t offset;
	int min;
	int max;
} ev_luma_settings[] = {
	{"ev_luma_min_ev", offsetof(ric_ev_luma_config_t, min_ev), 1, INT_MAX},
	{"ev_luma_max_luma", offsetof(ric_ev_luma_config_t, max_luma), -1, 255},
	{"ev_luma_day_ev_high", offsetof(ric_ev_luma_config_t, day_ev_high), 1, INT_MAX},
	{"ev_luma_day_ev_low", offsetof(ric_ev_luma_config_t, day_ev_low), 1, INT_MAX},
	{"ev_luma_red_ref", offsetof(ric_ev_luma_config_t, red_ref), 0, 65535},
	{"ev_luma_blue_ref", offsetof(ric_ev_luma_config_t, blue_ref), 0, 65535},
	{"ev_luma_red_delta_high", offsetof(ric_ev_luma_config_t, red_delta_high), 1, 65535},
	{"ev_luma_blue_delta_high", offsetof(ric_ev_luma_config_t, blue_delta_high), 1, 65535},
	{"ev_luma_red_delta_low", offsetof(ric_ev_luma_config_t, red_delta_low), 1, 65535},
	{"ev_luma_blue_delta_low", offsetof(ric_ev_luma_config_t, blue_delta_low), 1, 65535},
	{"ev_luma_trend_max_ev", offsetof(ric_ev_luma_config_t, trend_max_ev), 1, INT_MAX},
	{"ev_luma_trend_min_drop", offsetof(ric_ev_luma_config_t, trend_min_drop), 1, INT_MAX},
	{"ev_luma_poll_ms", offsetof(ric_ev_luma_config_t, poll_ms), 50, 10000},
};

static int *ev_luma_value(ric_ev_luma_config_t *cfg, size_t index)
{
	return (int *)((char *)cfg + ev_luma_settings[index].offset);
}

static void load_config(ric_state_t *st)
{
	rss_config_t *cfg = st->cfg;
	ric_config_t *c = &st->settings;

	c->enabled = rss_config_get_bool(cfg, "ircut", "enabled", true);

	const char *mode = rss_config_get_str(cfg, "ircut", "mode", "auto");
	if (strcmp(mode, "day") == 0)
		c->opmode = RIC_FORCE_DAY;
	else if (strcmp(mode, "night") == 0)
		c->opmode = RIC_FORCE_NIGHT;
	else
		c->opmode = RIC_AUTO;

	c->gpio_ircut = rss_config_get_int(cfg, "ircut", "gpio_ircut", -1);
	c->gpio_ircut2 = rss_config_get_int(cfg, "ircut", "gpio_ircut2", -1);
	/* a motor driver's IR-cut node; thingino.json's "ircut": 999 finds it otherwise */
	const char *dev = rss_config_get_str(cfg, "ircut", "ircut_dev", "");
	if (strlen(dev) >= sizeof(c->ircut_dev))
		RSS_WARN("ircut_dev \"%s\" is longer than %zu characters -- ignored", dev,
			 sizeof(c->ircut_dev) - 1);
	else
		snprintf(c->ircut_dev, sizeof(c->ircut_dev), "%s", dev);
	c->gpio_irled = rss_config_get_int(cfg, "ircut", "gpio_irled", -1);
	c->gpio_irled2 = rss_config_get_int(cfg, "ircut", "gpio_irled2", -1);
	/* These pair with manually configured pins; a pin discovered from
	 * thingino.json carries its own polarity and overwrites them. */
	c->ircut_active_low = rss_config_get_bool(cfg, "ircut", "gpio_ircut_active_low", false);
	c->irled_active_low = rss_config_get_bool(cfg, "ircut", "gpio_irled_active_low", false);
	c->irled2_active_low = rss_config_get_bool(cfg, "ircut", "gpio_irled2_active_low", false);

	/* A bank on a PWM output: the channel instead of a pin. The levels
	 * are probed before their getters store the default, as pulse_ms is
	 * below: an explicit level is policy and wins over a pwm_level in
	 * thingino.json. */
	c->pwm_irled = rss_config_get_int(cfg, "ircut", "pwm_irled", -1);
	c->pwm_irled2 = rss_config_get_int(cfg, "ircut", "pwm_irled2", -1);
	const char *level = rss_config_get_str(cfg, "ircut", "pwm_irled_level", NULL);
	c->pwm_irled_level_explicit = level != NULL;
	level = rss_config_get_str(cfg, "ircut", "pwm_irled2_level", NULL);
	c->pwm_irled2_level_explicit = level != NULL;
	int pct = rss_config_get_int(cfg, "ircut", "pwm_irled_level", 100);
	c->pwm_irled_level = cfg_clamp("pwm_irled_level", pct, 1, 100);
	pct = rss_config_get_int(cfg, "ircut", "pwm_irled2_level", 100);
	c->pwm_irled2_level = cfg_clamp("pwm_irled2_level", pct, 1, 100);
	/* 50000ns = 20kHz: a night exposure spans hundreds of periods, so
	 * every sensor row integrates the same light and the picture does
	 * not band, and the switching sits above hearing. Under 100ns the
	 * whole-percent levels stop being distinct duties; a second is
	 * already a blinker. */
	int period = rss_config_get_int(cfg, "ircut", "pwm_period_ns", 50000);
	c->pwm_period_ns = cfg_clamp("pwm_period_ns", period, 100, 1000000000);

	/* IR level ladder: "10,20,40,70,100", ascending percents. */
	const char *levels = rss_config_get_str(cfg, "ircut", "ir_levels", "");
	c->ir_level_count = 0;
	const char *p = levels ? levels : "";
	while (*p && c->ir_level_count < RIC_IR_LEVELS_MAX) {
		char *end;
		long v = strtol(p, &end, 10);
		if (end == p)
			break;
		if (v >= 1 && v <= 100 &&
		    (c->ir_level_count == 0 || v > c->ir_levels[c->ir_level_count - 1]))
			c->ir_levels[c->ir_level_count++] = (int)v;
		else
			RSS_WARN("ir_levels: %ld dropped (need 1-100, ascending)", v);
		for (p = end; *p == ',' || *p == ' '; p++)
			;
	}
	if (*p)
		RSS_WARN("ir_levels: \"%s\" ignored (comma-separated percents, max %d)", p,
			 RIC_IR_LEVELS_MAX);
	c->ir_step_gain =
		cfg_clamp("ir_step_gain", rss_config_get_int(cfg, "ircut", "ir_step_gain", 16000),
			  0, INT_MAX);

	c->ir850_enabled = rss_config_get_bool(cfg, "ircut", "ir850", true);
	/* Probed before the get, because the getters store their default into
	 * the config on a miss (for config-get-section) and the key would
	 * always look present afterwards. The 940-only default below needs
	 * to know the difference. */
	c->ir940_explicit = rss_config_get_str(cfg, "ircut", "ir940", NULL) != NULL;
	c->ir940_enabled = rss_config_get_bool(cfg, "ircut", "ir940", false);

	const char *trigger = rss_config_get_str(cfg, "ircut", "trigger", "luma");
	c->trigger = RIC_TRIGGER_LUMA;
	parse_trigger(trigger, &c->trigger);

	/* Luma trigger thresholds */
	c->night_luma =
		cfg_clamp("night_luma", rss_config_get_int(cfg, "ircut", "night_luma", 20), 0, 255);
	c->night_gain = cfg_clamp(
		"night_gain", rss_config_get_int(cfg, "ircut", "night_gain", 80000), 0, INT_MAX);
	c->day_gain_pct = cfg_clamp("day_gain_pct",
				    rss_config_get_int(cfg, "ircut", "day_gain_pct", 25), 1, 100);
	c->probe_gain_pct = cfg_clamp(
		"probe_gain_pct", rss_config_get_int(cfg, "ircut", "probe_gain_pct", 90), 0, 99);
	c->probe_holdoff_sec =
		cfg_clamp("probe_holdoff_sec",
			  rss_config_get_int(cfg, "ircut", "probe_holdoff_sec", 60), 1, 86400);
	c->probe_recheck_sec =
		cfg_clamp("probe_recheck_sec",
			  rss_config_get_int(cfg, "ircut", "probe_recheck_sec", 0), 0, 86400);
	c->probe_blind_sec =
		cfg_clamp("probe_blind_sec",
			  rss_config_get_int(cfg, "ircut", "probe_blind_sec", 300), 0, 86400);

	/* ADC thresholds (trigger=adc) */
	c->adc_channel = rss_config_get_int(cfg, "ircut", "adc_channel", 0);
	c->adc_night = rss_config_get_int(cfg, "ircut", "adc_night", 200);
	c->adc_day = rss_config_get_int(cfg, "ircut", "adc_day", 600);

	/* Photo trigger thresholds (high ev = dark on Ingenic) */
	c->photo.ev_night = (uint32_t)rss_config_get_int(cfg, "ircut", "photo_ev_night", 50000);
	c->photo.ev_deep = (uint32_t)rss_config_get_int(cfg, "ircut", "photo_ev_deep", 150000);
	c->photo.ev_day = (uint32_t)rss_config_get_int(cfg, "ircut", "photo_ev_day", 5000);
	c->photo.rgain_rec = (uint16_t)rss_config_get_int(cfg, "ircut", "photo_rgain_rec", 0);
	c->photo.bgain_rec = (uint16_t)rss_config_get_int(cfg, "ircut", "photo_bgain_rec", 0);

	/* Gain thresholds (legacy, only used when trigger=gain) */
	c->night_threshold =
		cfg_clamp("night_threshold",
			  rss_config_get_int(cfg, "ircut", "night_threshold", 40000), 0, INT_MAX);
	c->day_threshold =
		cfg_clamp("day_threshold", rss_config_get_int(cfg, "ircut", "day_threshold", 25000),
			  0, INT_MAX);

	c->hysteresis_sec = cfg_clamp(
		"hysteresis_sec", rss_config_get_int(cfg, "ircut", "hysteresis_sec", 5), 1, 300);

	/* Night sensor rate: 0 = off (default). The clamp floor of 1 only
	 * applies to enabled values; rvd validates the rate against the
	 * driver, this only keeps nonsense out of the transition path. */
	c->night_fps = rss_config_get_int(cfg, "ircut", "night_fps", 0);
	if (c->night_fps != 0)
		c->night_fps = cfg_clamp("night_fps", c->night_fps, 1, 120);
	c->ev_luma = ric_ev_luma_defaults;
	for (size_t i = 0; i < sizeof(ev_luma_settings) / sizeof(ev_luma_settings[0]); ++i) {
		const char *key = ev_luma_settings[i].key;
		int *setting = ev_luma_value(&c->ev_luma, i);
		int value = rss_config_get_int(cfg, "ircut", key, *setting);
		if (setting == &c->ev_luma.max_luma && value < -1) {
			RSS_WARN("%s=%d is invalid, using %d", key, value, *setting);
			continue;
		}
		*setting = cfg_clamp(key, value, ev_luma_settings[i].min, ev_luma_settings[i].max);
	}

	int default_poll = (c->trigger == RIC_TRIGGER_PHOTO) ? 100 : 1000;
	c->poll_interval_ms = cfg_clamp(
		"poll_interval_ms",
		rss_config_get_int(cfg, "ircut", "poll_interval_ms", default_poll), 50, 10000);

	/* Probe before the getter stores its default. An explicit runtime
	 * setting is policy and wins over timing in thingino.json; otherwise
	 * the device description may replace the fleet default with the
	 * actuator's measured pulse width. */
	c->pulse_ms_explicit = rss_config_get_str(cfg, "ircut", "pulse_ms", NULL) != NULL;
	/* 100ms: 10ms measured 20/20 on one Wyze Cam3 yet intermittently
	 * failed to move the filter on other units of the same model (day
	 * state with the filter stuck in night = magenta video), and 100ms
	 * measured reliable everywhere it has been tried. A coil rated for
	 * a pulse shrugs off 100ms; a filter that missed its throw does
	 * not recover until the next transition. Boards with a measured
	 * timing still declare it in thingino.json. A zero pulse moves no
	 * filter, and holding the coil for seconds is a heater. */
	c->pulse_ms =
		cfg_clamp("pulse_ms", rss_config_get_int(cfg, "ircut", "pulse_ms", 100), 1, 1000);

	if (clamped_keys[0])
		RSS_WARN("config values out of range, clamped: %s", clamped_keys);

	/* The photo state machine assumes bright < dark < very dark;
	 * inverted thresholds silently break the deep-count logic. */
	if (c->trigger == RIC_TRIGGER_PHOTO &&
	    (c->photo.ev_day >= c->photo.ev_night || c->photo.ev_night >= c->photo.ev_deep))
		RSS_WARN("photo thresholds out of order (need ev_day %u < ev_night %u < ev_deep "
			 "%u) -- detection will misbehave",
			 c->photo.ev_day, c->photo.ev_night, c->photo.ev_deep);
}

/* Pins and PWM channels may also be auto-discovered from the thingino
 * device file when raptor.conf leaves them at -1 (see ric_json.c). */
#define THINGINO_JSON "/etc/thingino.json"

/*
 * A bank is driven one way. Run after discovery, when both sources
 * have spoken: discovery gives a bank a pin or a channel and never
 * both, so a bank holding both got them from raptor.conf, and there
 * the channel wins. Polarity is a pin's property here -- an inverted
 * PWM output is the pwmchip's own polarity attribute, which ric does
 * not touch -- so a flag that would be silently meaningless is named
 * and dropped.
 */
static void settle_pwm_bank(const char *bank, const char *pin_key, int *pin, int pwm,
			    bool *active_low)
{
	if (pwm < 0)
		return;
	if (*pin >= 0) {
		RSS_WARN("%s has both %s = %d and a PWM channel (%d) -- driving the PWM "
			 "channel, the pin is left alone",
			 bank, pin_key, *pin, pwm);
		*pin = -1;
	}
	if (*active_low) {
		RSS_WARN("%s is on PWM channel %d: active_low describes a pin and is not "
			 "applied to a PWM bank",
			 bank, pwm);
		*active_low = false;
	}
}

/* ── Control socket ── */

static int ric_ctrl_handler(const char *cmd_json, char *resp_buf, int resp_buf_size, void *userdata)
{
	ric_state_t *st = userdata;

	int rc =
		rss_ctrl_handle_common(cmd_json, resp_buf, resp_buf_size, st->cfg, st->config_path);
	if (rc >= 0)
		return rc;

	char cmd[64];
	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "missing cmd");

	if (strcmp(cmd, "isp-mode") == 0) {
		/* ISP running mode only — no GPIO/IR-cut toggling */
		char val[16];
		const char *isp_state = "day";
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) == 0) {
			ric_mode_t m = strcmp(val, "night") == 0 ? RIC_MODE_NIGHT : RIC_MODE_DAY;
			ric_set_isp_mode(m);
			isp_state = val;
			RSS_INFO("ISP mode set to %s (GPIO unchanged)", val);
		}
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "isp_mode", isp_state);
		cJSON_AddStringToObject(r, "hw_state",
					st->current_mode == RIC_MODE_DAY ? "day" : "night");
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	/*
	 * Manual hardware control, one piece at a time. Deliberately does
	 * not touch current_mode or opmode: this is a bench tool, and the
	 * next automatic transition reasserts whatever auto wants -- the
	 * response carries the operating mode so the caller knows whether
	 * that can happen. The LED commands also ignore the ir850/ir940
	 * enable flags on purpose: those gate automatic behavior, while a
	 * manual command is explicit intent (lighting a disabled bank from
	 * the shell is exactly what bench debugging needs).
	 *
	 * These handlers knowingly block the ctrl socket: an ircut move
	 * holds the coil for pulse_ms (capped 1s) and a forced mode adds
	 * an ISP call with a 2s timeout. Worst case sits inside the 5s
	 * send budget, and the hardware pulse cannot be shortened.
	 */
	if (strcmp(cmd, "ircut") == 0) {
		char val[8];
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) != 0 ||
		    (strcmp(val, "day") != 0 && strcmp(val, "night") != 0))
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value day|night");
		if (ric_ircut_drive(st, strcmp(val, "night") == 0 ? RIC_MODE_NIGHT : RIC_MODE_DAY) <
		    0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "no ircut pins configured");
		RSS_INFO("manual ircut -> %s", val);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "ircut", val);
		cJSON_AddStringToObject(r, "mode",
					st->settings.opmode == RIC_AUTO	       ? "auto"
					: st->settings.opmode == RIC_FORCE_DAY ? "day"
									       : "night");
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "ir850") == 0 || strcmp(cmd, "ir940") == 0) {
		char val[8];
		bool bank940 = cmd[2] == '9';
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) != 0 ||
		    (strcmp(val, "on") != 0 && strcmp(val, "off") != 0))
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value on|off");
		int rc = ric_irled_manual(st, bank940, strcmp(val, "on") == 0);
		if (rc == -2)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   bank940 ? "ir940 PWM write failed"
							   : "ir850 PWM write failed");
		if (rc < 0)
			return rss_ctrl_resp_error(
				resp_buf, resp_buf_size,
				bank940 ? "no ir940 pin or PWM channel configured"
					: "no ir850 pin or PWM channel configured");
		RSS_INFO("manual %s -> %s", cmd, val);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, cmd, val);
		cJSON_AddStringToObject(r, "mode",
					st->settings.opmode == RIC_AUTO	       ? "auto"
					: st->settings.opmode == RIC_FORCE_DAY ? "day"
									       : "night");
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "mode") == 0) {
		char val[16];
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) == 0) {
			if (strcmp(val, "day") == 0) {
				st->settings.opmode = RIC_FORCE_DAY;
				ric_force_mode(st, RIC_MODE_DAY);
			} else if (strcmp(val, "night") == 0) {
				st->settings.opmode = RIC_FORCE_NIGHT;
				ric_force_mode(st, RIC_MODE_NIGHT);
			} else if (strcmp(val, "auto") == 0) {
				st->settings.opmode = RIC_AUTO;
			} else {
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "need value auto|day|night");
			}
			rss_config_set_str(st->cfg, "ircut", "mode", val);
		}
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "mode",
					st->settings.opmode == RIC_AUTO	       ? "auto"
					: st->settings.opmode == RIC_FORCE_DAY ? "day"
									       : "night");
		cJSON_AddStringToObject(r, "state",
					st->current_mode == RIC_MODE_DAY ? "day" : "night");
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "set-threshold") == 0) {
		char key[32] = "";
		int val;
		if (rss_json_get_str(cmd_json, "key", key, sizeof(key)) != 0 ||
		    rss_json_get_int(cmd_json, "value", &val) != 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need key and value");

		ric_config_t *c = &st->settings;
		for (size_t i = 0; i < sizeof(ev_luma_settings) / sizeof(ev_luma_settings[0]);
		     ++i) {
			if (strcmp(key, ev_luma_settings[i].key) != 0)
				continue;
			if (val < ev_luma_settings[i].min || val > ev_luma_settings[i].max)
				return rss_ctrl_resp_error(
					resp_buf, resp_buf_size,
					"exposure and brightness setting out of range");
			int *setting = ev_luma_value(&c->ev_luma, i);
			if (*setting != val) {
				*setting = val;
				ric_ev_luma_reset(&st->ev_luma);
			}
			rss_config_set_int(st->cfg, "ircut", key, val);
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
		}
		const char *cfg_key = NULL;
		bool bool_key = false;
		if (strcmp(key, "night_luma") == 0) {
			if (val < 0 || val > 255)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "range 0-255");
			c->night_luma = val;
			cfg_key = "night_luma";
		} else if (strcmp(key, "night_gain") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->night_gain = val;
			cfg_key = "night_gain";
		} else if (strcmp(key, "day_gain_pct") == 0) {
			if (val < 1 || val > 100)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "range 1-100");
			c->day_gain_pct = val;
			cfg_key = "day_gain_pct";
		} else if (strcmp(key, "night_threshold") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->night_threshold = val;
			cfg_key = "night_threshold";
		} else if (strcmp(key, "day_threshold") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->day_threshold = val;
			cfg_key = "day_threshold";
		} else if (strcmp(key, "hysteresis_sec") == 0) {
			if (val < 1 || val > 300)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "range 1-300");
			c->hysteresis_sec = val;
			cfg_key = "hysteresis_sec";
		} else if (strcmp(key, "poll_interval_ms") == 0) {
			if (val < 50 || val > 10000)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 50-10000");
			c->poll_interval_ms = val;
			cfg_key = "poll_interval_ms";
		} else if (strcmp(key, "probe_gain_pct") == 0) {
			if (val < 0 || val > 99)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "range 0-99");
			c->probe_gain_pct = val;
			cfg_key = "probe_gain_pct";
		} else if (strcmp(key, "probe_holdoff_sec") == 0) {
			if (val < 1 || val > 86400)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 1-86400");
			c->probe_holdoff_sec = val;
			cfg_key = "probe_holdoff_sec";
		} else if (strcmp(key, "probe_recheck_sec") == 0) {
			if (val < 0 || val > 86400)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0-86400");
			c->probe_recheck_sec = val;
			/* 0 also drops a blind-baseline fallback until the next
			 * baseline re-derives it */
			st->recheck_sec = val;
			/* Take effect now: a countdown armed with the old
			 * interval would ignore a shorter one until the next
			 * night entry. */
			{
				int polls = val * 1000 /
					    (c->poll_interval_ms > 0 ? c->poll_interval_ms : 1000);
				if (st->probe_recheck_polls > polls)
					st->probe_recheck_polls = polls;
			}
			cfg_key = "probe_recheck_sec";
		} else if (strcmp(key, "photo_ev_night") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->photo.ev_night = (uint32_t)val;
			cfg_key = "photo_ev_night";
		} else if (strcmp(key, "photo_ev_deep") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->photo.ev_deep = (uint32_t)val;
			cfg_key = "photo_ev_deep";
		} else if (strcmp(key, "photo_ev_day") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->photo.ev_day = (uint32_t)val;
			cfg_key = "photo_ev_day";
		} else if (strcmp(key, "photo_rgain_rec") == 0) {
			if (val < 0 || val > 65535)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0-65535");
			c->photo.rgain_rec = (uint16_t)val;
			cfg_key = "photo_rgain_rec";
		} else if (strcmp(key, "photo_bgain_rec") == 0) {
			if (val < 0 || val > 65535)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0-65535");
			c->photo.bgain_rec = (uint16_t)val;
			cfg_key = "photo_bgain_rec";
		} else if (strcmp(key, "night_fps") == 0) {
			if (val != 0 && (val < 1 || val > 120))
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0 (off) or 1-120");
			/* Re-arm: the operator changing the knob is the
			 * signal to try the backend again. */
			st->night_fps_unusable = false;
			/* Take effect now if the regime it governs is
			 * active. Switching it off mid-night restores the
			 * base rate before the knob forgets it was on. */
			if (st->current_mode == RIC_MODE_NIGHT) {
				if (val > 0) {
					c->night_fps = val;
					ric_apply_night_fps(st, RIC_MODE_NIGHT);
				} else if (c->night_fps > 0) {
					ric_apply_night_fps(st, RIC_MODE_DAY);
				}
			}
			c->night_fps = val;
			cfg_key = "night_fps";
		} else if (strcmp(key, "ir850") == 0 || strcmp(key, "ir940") == 0) {
			if (val != 0 && val != 1)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "0 or 1");
			bool bank940 = (key[2] == '9');
			bool on = (val == 1);
			if (bank940) {
				c->ir940_enabled = on;
				c->ir940_explicit = true;
			} else {
				c->ir850_enabled = on;
			}
			/* Policy applies NOW if the regime it governs is
			 * active: a window-facing camera disabling a bank
			 * mid-night must see the reflection die immediately,
			 * not at the next transition. In day the flag simply
			 * waits for the next night entry. */
			if (st->current_mode == RIC_MODE_NIGHT)
				ric_irled_drive(st, bank940, on);
			cfg_key = bank940 ? "ir940" : "ir850";
			bool_key = true;
		} else if (strcmp(key, "adc_night") == 0) {
			if (val < 0 || val > 65535)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0-65535");
			if (val >= c->adc_day)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "must be below adc_day");
			c->adc_night = val;
			cfg_key = "adc_night";
		} else if (strcmp(key, "adc_day") == 0) {
			if (val < 0 || val > 65535)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "range 0-65535");
			if (val <= c->adc_night)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "must be above adc_night");
			c->adc_day = val;
			cfg_key = "adc_day";
		} else if (strcmp(key, "pulse_ms") == 0) {
			if (val < 1 || val > 1000)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "range 1-1000");
			c->pulse_ms = val;
			cfg_key = "pulse_ms";
		} else if (strcmp(key, "ir_step_gain") == 0) {
			if (val < 0)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "must be >= 0");
			c->ir_step_gain = val;
			cfg_key = "ir_step_gain";
		} else {
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown key");
		}

		char valbuf[16];
		snprintf(valbuf, sizeof(valbuf), "%d", val);
		rss_config_set_str(st->cfg, "ircut", cfg_key,
				   bool_key ? (val ? "true" : "false") : valbuf);
		RSS_INFO("threshold %s set to %d", key, val);
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "set-trigger") == 0) {
		char tbuf[16] = "";
		if (rss_json_get_str(cmd_json, "value", tbuf, sizeof(tbuf)) != 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "need value (luma, gain, adc, photo, ev_luma)");
		ric_config_t *c = &st->settings;
		ric_trigger_t t;
		if (!parse_trigger(tbuf, &t))
			return rss_ctrl_resp_error(
				resp_buf, resp_buf_size,
				"unknown trigger (luma, gain, adc, photo, ev_luma)");
		if (t == c->trigger)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

		/* Startup falls back to luma when the ADC is missing; a
		 * runtime switch is explicit operator intent and gets the
		 * failure instead of a silent substitution. */
		if (t == RIC_TRIGGER_ADC && !st->adc_initialized) {
			if (!ric_adc_start(st))
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "ADC unavailable");
			st->adc_initialized = true;
		}

		c->trigger = t;
		ric_trigger_rearm(st);
		if (t == RIC_TRIGGER_PHOTO && c->photo.rgain_rec > 0 && c->photo.bgain_rec > 0) {
			/* Same config-provided AWB baseline startup honors. */
			st->photo.rgain_base = c->photo.rgain_rec;
			st->photo.bgain_base = c->photo.bgain_rec;
			st->photo.calibrated = true;
		}
		rss_config_set_str(st->cfg, "ircut", "trigger", tbuf);
		RSS_INFO("trigger switched to %s%s", tbuf,
			 (t == RIC_TRIGGER_PHOTO && c->poll_interval_ms > 200)
				 ? " (poll_interval_ms 100 recommended for photo)"
				 : "");
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "get-thresholds") == 0) {
		ric_config_t *c = &st->settings;
		cJSON *r = cJSON_CreateObject();
		if (!r)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "alloc");
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "trigger", trigger_names[c->trigger]);
		for (size_t i = 0; i < sizeof(ev_luma_settings) / sizeof(ev_luma_settings[0]); ++i)
			cJSON_AddNumberToObject(r, ev_luma_settings[i].key,
						*ev_luma_value(&c->ev_luma, i));
		cJSON_AddNumberToObject(r, "night_luma", c->night_luma);
		cJSON_AddNumberToObject(r, "night_gain", c->night_gain);
		cJSON_AddNumberToObject(r, "day_gain_pct", c->day_gain_pct);
		cJSON_AddNumberToObject(r, "night_threshold", c->night_threshold);
		cJSON_AddNumberToObject(r, "day_threshold", c->day_threshold);
		cJSON_AddNumberToObject(r, "hysteresis_sec", c->hysteresis_sec);
		cJSON_AddNumberToObject(r, "poll_interval_ms", c->poll_interval_ms);
		cJSON_AddNumberToObject(r, "night_fps", c->night_fps);
		cJSON_AddNumberToObject(r, "photo_ev_night", c->photo.ev_night);
		cJSON_AddNumberToObject(r, "photo_ev_deep", c->photo.ev_deep);
		cJSON_AddNumberToObject(r, "photo_ev_day", c->photo.ev_day);
		cJSON_AddNumberToObject(r, "photo_rgain_rec", c->photo.rgain_rec);
		cJSON_AddNumberToObject(r, "photo_bgain_rec", c->photo.bgain_rec);
		cJSON_AddNumberToObject(r, "probe_gain_pct", c->probe_gain_pct);
		cJSON_AddNumberToObject(r, "probe_holdoff_sec", c->probe_holdoff_sec);
		cJSON_AddNumberToObject(r, "probe_recheck_sec", c->probe_recheck_sec);
		cJSON_AddBoolToObject(r, "ir850", c->ir850_enabled);
		cJSON_AddBoolToObject(r, "ir940", c->ir940_enabled);
		cJSON_AddNumberToObject(r, "adc_night", c->adc_night);
		cJSON_AddNumberToObject(r, "adc_day", c->adc_day);
		cJSON_AddNumberToObject(r, "pulse_ms", c->pulse_ms);
		if (c->ir_level_count > 0) {
			cJSON *lv = cJSON_AddArrayToObject(r, "ir_levels");
			for (int i = 0; lv && i < c->ir_level_count; i++)
				cJSON_AddItemToArray(lv, cJSON_CreateNumber(c->ir_levels[i]));
			cJSON_AddNumberToObject(r, "ir_step_gain", c->ir_step_gain);
		}
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "config-show") == 0) {
		char exp_resp[256] = {0};
		rss_ctrl_cmd(RSS_RUN_DIR "/rvd.sock", "get-exposure", exp_resp, sizeof(exp_resp),
			     1000);
		cJSON *r = cJSON_CreateObject();
		if (!r)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "alloc");
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "mode",
					st->settings.opmode == RIC_AUTO	       ? "auto"
					: st->settings.opmode == RIC_FORCE_DAY ? "day"
									       : "night");
		cJSON_AddStringToObject(r, "state",
					st->current_mode == RIC_MODE_DAY ? "day" : "night");
		cJSON *sub = exp_resp[0] ? cJSON_Parse(exp_resp) : NULL;
		if (sub)
			cJSON_AddItemToObject(r, "exposure", sub);
		cJSON_AddNumberToObject(r, "night_luma", st->settings.night_luma);
		cJSON_AddNumberToObject(r, "night_gain", st->settings.night_gain);
		cJSON_AddNumberToObject(r, "day_gain_pct", st->settings.day_gain_pct);
		cJSON_AddNumberToObject(r, "night_threshold", st->settings.night_threshold);
		cJSON_AddNumberToObject(r, "day_threshold", st->settings.day_threshold);
		cJSON_AddNumberToObject(r, "hysteresis_sec", st->settings.hysteresis_sec);
		cJSON_AddNumberToObject(r, "poll_interval_ms", st->settings.poll_interval_ms);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "status") == 0) {
		char exp_resp[256] = {0};
		rss_ctrl_cmd(RSS_RUN_DIR "/rvd.sock", "get-exposure", exp_resp, sizeof(exp_resp),
			     1000);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "mode",
					st->settings.opmode == RIC_AUTO	       ? "auto"
					: st->settings.opmode == RIC_FORCE_DAY ? "day"
									       : "night");
		cJSON_AddStringToObject(r, "state",
					st->current_mode == RIC_MODE_DAY ? "day" : "night");
		/* The ladder's rung, where a ladder runs: what ric lights
		 * the bank at, not what a manual ir850 command left. */
		if (ric_ir_ladder_on(&st->settings) && st->current_mode == RIC_MODE_NIGHT)
			cJSON_AddNumberToObject(r, "ir_level",
						st->settings.ir_levels[st->ir_level_idx]);
		if (st->gain_ceiling)
			cJSON_AddNumberToObject(r, "gain_ceiling", st->gain_ceiling);
		cJSON *sub = exp_resp[0] ? cJSON_Parse(exp_resp) : NULL;
		if (sub)
			cJSON_AddItemToObject(r, "exposure", sub);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown command");
}

/* ── Entry point ── */

int main(int argc, char **argv)
{
	rss_daemon_ctx_t ctx;
	int ret = rss_daemon_init(&ctx, "ric", argc, argv, NULL);
	if (ret != 0)
		return ret < 0 ? 1 : 0;
	ric_state_t st = {0};
	st.adc_fd = -1;
	int epoll_fd = -1;

	if (!rss_config_get_bool(ctx.cfg, "ircut", "enabled", true)) {
		RSS_INFO("IR-cut control disabled in config, exiting");
		goto cleanup;
	}

	st.cfg = ctx.cfg;
	st.config_path = ctx.config_path;
	st.running = ctx.running;
	st.current_mode = RIC_MODE_DAY;
	load_config(&st);
	ric_json_gpio_load(&st.settings, THINGINO_JSON);
	settle_pwm_bank("ir850", "gpio_irled", &st.settings.gpio_irled, st.settings.pwm_irled,
			&st.settings.irled_active_low);
	settle_pwm_bank("ir940", "gpio_irled2", &st.settings.gpio_irled2, st.settings.pwm_irled2,
			&st.settings.irled2_active_low);

	/* The only IR bank a board has must light by default. ir940 defaults
	 * to off as the opt-in second bank, which left a 940nm-only board
	 * blind at night with a clean log unless a config said otherwise --
	 * found in the field on a wuuk y0510. Decided here, after discovery,
	 * because that is when the bank topology is finally known; only the
	 * shipped default is overridden, an explicit ir940 key keeps its say. */
	if (!ric_irled_present(&st.settings, false) && ric_irled_present(&st.settings, true) &&
	    !st.settings.ir940_enabled && !st.settings.ir940_explicit) {
		st.settings.ir940_enabled = true;
		RSS_INFO("940nm is the only IR bank; enabling it "
			 "(set ircut.ir940 = false to override)");
	}

	/* Wait for RVD control socket to be available */
	RSS_DEBUG("waiting for RVD...");
	for (int i = 0; i < 100 && *st.running; i++) {
		char resp[256];
		if (rss_ctrl_cmd(RSS_RUN_DIR "/rvd.sock", "get-exposure", resp, sizeof(resp),
				 1000) >= 0) {
			RSS_INFO("RVD ready (%s)", resp);
			break;
		}
		usleep(500000);
	}

	/* Init GPIOs */
	ric_gpio_init(&st);

	/* Init ADC if trigger=adc; fall back to luma on failure */
	if (st.settings.trigger == RIC_TRIGGER_ADC) {
		if (ric_adc_start(&st)) {
			st.adc_initialized = true;
		} else {
			RSS_WARN("ADC unavailable, falling back to luma trigger");
			st.settings.trigger = RIC_TRIGGER_LUMA;
		}
	}

	/* Init photo mode state */
	if (st.settings.trigger == RIC_TRIGGER_PHOTO) {
		ric_photo_reset(&st.photo, PHOTO_PHASE_NIGHT_DETECT);
		if (st.settings.photo.rgain_rec > 0 && st.settings.photo.bgain_rec > 0) {
			st.photo.rgain_base = st.settings.photo.rgain_rec;
			st.photo.bgain_base = st.settings.photo.bgain_rec;
			st.photo.calibrated = true;
			RSS_INFO("photo AWB baseline from config: rg=%u bg=%u", st.photo.rgain_base,
				 st.photo.bgain_base);
		}
	}

	/* Apply initial mode -- force GPIOs to known state at startup */
	st.current_mode = RIC_MODE_UNSET;
	if (st.settings.opmode == RIC_FORCE_DAY)
		ric_set_mode(&st, RIC_MODE_DAY);
	else if (st.settings.opmode == RIC_FORCE_NIGHT)
		ric_set_mode(&st, RIC_MODE_NIGHT);
	else
		ric_set_mode(&st, RIC_MODE_DAY);

	/* Control socket */
	rss_mkdir_p(RSS_RUN_DIR);
	st.ctrl = rss_ctrl_listen(RSS_RUN_DIR "/ric.sock");

	int ctrl_fd = st.ctrl ? rss_ctrl_get_fd(st.ctrl) : -1;
	if (ctrl_fd >= 0) {
		epoll_fd = epoll_create1(EPOLL_CLOEXEC);
		if (epoll_fd >= 0) {
			struct epoll_event ev = {.events = EPOLLIN, .data.fd = ctrl_fd};
			if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, ctrl_fd, &ev) < 0)
				RSS_ERROR("epoll_ctl add ctrl_fd: %s", strerror(errno));
		}
	}

	/* PWM banks join the line only on a board that has one. */
	char pwm_banks[64] = "";
	if (st.settings.pwm_irled >= 0 || st.settings.pwm_irled2 >= 0)
		snprintf(pwm_banks, sizeof(pwm_banks), ", pwm_irled=%d, pwm_irled2=%d",
			 st.settings.pwm_irled, st.settings.pwm_irled2);
	RSS_INFO("ric running (mode=%s, trigger=%s, gpio_ircut=%d, gpio_ircut2=%d%s%s, "
		 "gpio_irled=%d, gpio_irled2=%d%s)",
		 st.settings.opmode == RIC_AUTO
			 ? "auto"
			 : (st.settings.opmode == RIC_FORCE_DAY ? "day" : "night"),
		 trigger_names[st.settings.trigger], st.settings.gpio_ircut,
		 st.settings.gpio_ircut2, st.settings.ircut_dev[0] ? ", ircut_dev=" : "",
		 st.settings.ircut_dev, st.settings.gpio_irled, st.settings.gpio_irled2, pwm_banks);
	if (pwm_banks[0])
		RSS_DEBUG("  pwm: period=%dns irled level=%d%% irled2 level=%d%%",
			  st.settings.pwm_period_ns, st.settings.pwm_irled_level,
			  st.settings.pwm_irled2_level);
	if (ric_ir_ladder_on(&st.settings))
		RSS_DEBUG("  ir ladder: %d levels from %d%%, step gain %d",
			  st.settings.ir_level_count, st.settings.ir_levels[0],
			  st.settings.ir_step_gain);
	if (st.settings.trigger == RIC_TRIGGER_ADC) {
		RSS_DEBUG("  adc: channel=%d night=%d day=%d", st.settings.adc_channel,
			  st.settings.adc_night, st.settings.adc_day);
	} else if (st.settings.trigger == RIC_TRIGGER_PHOTO) {
		RSS_DEBUG("  photo: ev_night=%u ev_deep=%u ev_day=%u rg=%u bg=%u (0=auto)",
			  st.settings.photo.ev_night, st.settings.photo.ev_deep,
			  st.settings.photo.ev_day, st.settings.photo.rgain_rec,
			  st.settings.photo.bgain_rec);
	} else if (st.settings.trigger == RIC_TRIGGER_EV_LUMA) {
		RSS_DEBUG("  ev_luma: min_ev=%d max_luma=%d poll=%dms", st.settings.ev_luma.min_ev,
			  st.settings.ev_luma.max_luma, st.settings.ev_luma.poll_ms);
	} else if (st.settings.trigger == RIC_TRIGGER_LUMA) {
		RSS_DEBUG("  luma: night_luma=%d night_gain=%d day_gain_pct=%d",
			  st.settings.night_luma, st.settings.night_gain, st.settings.day_gain_pct);
	} else {
		RSS_DEBUG("  gain: night=%d day=%d", st.settings.night_threshold,
			  st.settings.day_threshold);
	}
	RSS_DEBUG("  hysteresis=%ds poll=%dms", st.settings.hysteresis_sec,
		  st.settings.poll_interval_ms);

	/* Main loop: poll exposure on a fixed cadence + handle control socket.
	 * A control request wakes the wait early. Polling on every wake made
	 * each poll-counted delay (hysteresis, cooldown, lockouts) shrink
	 * while a client was asking -- the web UI's live gain readout asks
	 * every second or two. */
	int64_t next_poll_us = 0;
	while (*st.running) {
		int64_t now_us = rss_timestamp_us();
		if (now_us >= next_poll_us) {
			ric_poll_exposure(&st);
			bool ev_luma_auto = st.settings.trigger == RIC_TRIGGER_EV_LUMA &&
					    st.settings.opmode == RIC_AUTO;
			next_poll_us = now_us + (int64_t)st.settings.poll_interval_ms * 1000;
			now_us = rss_timestamp_us();
			if (ev_luma_auto)
				next_poll_us = now_us + (int64_t)st.settings.ev_luma.poll_ms * 1000;
		}
		int wait_ms =
			next_poll_us > now_us ? (int)((next_poll_us - now_us + 999) / 1000) : 0;

		if (epoll_fd >= 0) {
			struct epoll_event ev;
			int n = epoll_wait(epoll_fd, &ev, 1, wait_ms);
			if (n > 0 && st.ctrl)
				rss_ctrl_accept_and_handle(st.ctrl, ric_ctrl_handler, &st);
		} else {
			usleep((useconds_t)wait_ms * 1000);
		}
	}

	RSS_INFO("ric shutting down");

cleanup:
	ric_adc_cleanup(&st);
	if (epoll_fd >= 0)
		close(epoll_fd);
	if (st.ctrl)
		rss_ctrl_destroy(st.ctrl);
	rss_config_free(ctx.cfg);
	rss_daemon_cleanup("ric");
	return 0;
}
