/*
 * ric_daynight.c -- IR-cut filter and day/night mode control
 *
 * Supports single GPIO (one pin toggles) and dual GPIO (two pins
 * pulsed for motor-driven IR-cut filters).
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#include <raptor_hal.h>

#include "ric.h"
#include "ric_json.h"

/* Backoff for day attempts after a failed verification, in polls
 * (seconds at the default 1s poll): first hold, then doubling. */
#define RIC_DAY_LOCKOUT_FIRST 30
#define RIC_DAY_LOCKOUT_MAX   300

/* Polls to let AE settle after an IR-off ambient probe lifts the
 * LEDs, before the luma reading is believed. */
#define RIC_PROBE_SETTLE_POLLS 3

/* After a probe's day failed, a later probe switches to day only when the
 * room reads clearly brighter than that probe saw: EV under this
 * percentage of the rejected EV; where EV is not reported, gain x exposure
 * time under it, or luma over its inverse (AE holds luma near its target,
 * so luma shows more light only once AE is out of range). Each further
 * failure moves the reference, so a slow dawn through an ambiguous band
 * costs a bounded number of attempts. */
#define RIC_PROBE_BRIGHTER_PCT 70

/* While that reading binds, the interval recheck (probe_recheck_sec, or
 * probe_blind_sec at the AE floor) doubles its wait each time the room
 * reads no brighter, up to this multiple: with probe_blind_sec at its
 * default 300 s, a recheck at least every 20 minutes, so a dawn after a
 * failed day waits at most that long for its probe. */
#define RIC_PROBE_RECHECK_SCALE_MAX 4

/* Polls with no gain, luma or ev before ric says the platform has no
 * exposure readback (seconds at the default 1s poll). A HAL can answer
 * with nothing until the ISP's first frame: the Infinity6C backend says
 * "busy" until its 3A runs, and ric's first poll lands in that window,
 * so warning on the first empty poll told every boot's log that a
 * platform with a working readback had none. */
#define RIC_NO_EXPOSURE_WARN_POLLS 10

/* A slow AE walk changes less than 10% per poll and fooled the old
 * pairwise test into accepting a transition as a night baseline. Two
 * percent still tolerates normal quantization/noise while rejecting the
 * measured post-IR walk. */
#define RIC_BASELINE_SETTLE_PCT		 2
#define RIC_BASELINE_SETTLE_EXTEND_POLLS 17

static void ric_probe_memory_clear(ric_state_t *st);

/* ── ADC via kernel device nodes ── */

/* jz_adc_aux ioctl contract: cmd 0 enables the channel, cmd 1
 * disables it. Vendor ABI, no header ships the names. */
#define ADC_IOC_ENABLE	0
#define ADC_IOC_DISABLE 1

static int adc_open_channel(int channel)
{
	char path[64];

	snprintf(path, sizeof(path), "/dev/ingenic_adc_aux_%d", channel);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0)
		return fd;

	snprintf(path, sizeof(path), "/dev/jz_adc_aux_%d", channel);
	return open(path, O_RDONLY | O_CLOEXEC);
}

bool ric_adc_start(ric_state_t *st)
{
	int channel = st->settings.adc_channel;

	st->adc_fd = adc_open_channel(channel);
	if (st->adc_fd < 0) {
		RSS_WARN("ADC: no device for channel %d", channel);
		return false;
	}

	if (ioctl(st->adc_fd, ADC_IOC_ENABLE) < 0) {
		RSS_WARN("ADC: enable channel %d failed: %s", channel, strerror(errno));
		close(st->adc_fd);
		st->adc_fd = -1;
		return false;
	}

	RSS_DEBUG("ADC: channel %d initialized", channel);
	return true;
}

static int adc_read(ric_state_t *st)
{
	if (st->adc_fd < 0)
		return -1;
	int value;
	return (read(st->adc_fd, &value, sizeof(value)) == sizeof(value)) ? value : -1;
}

/*
 * A photoresistor that stops answering is silent by nature: the read
 * fails, the poll is skipped, and day/night freezes wherever it stood
 * with nothing in the log to explain it. A start that fails is already
 * reported and demoted to the luma trigger, so what is left uncovered
 * is the device that opens and then goes quiet.
 *
 * Report a sustained run of failed reads rather than a single one --
 * one skipped poll costs nothing and says nothing -- and repeat rarely
 * enough that a log carrying the message for hours stays readable.
 */
#define ADC_FAIL_WARN_SEC   2
#define ADC_FAIL_REPEAT_SEC 60

/* rvd restarts routinely take a few seconds; only longer is an outage. */
#define RVD_FAIL_WARN_SEC   10
#define RVD_FAIL_REPEAT_SEC 60

static int polls_per(const ric_state_t *st, int seconds)
{
	int ms = st->settings.poll_interval_ms > 0 ? st->settings.poll_interval_ms : 1000;
	int polls = (seconds * 1000 + ms - 1) / ms;
	return polls > 0 ? polls : 1;
}

static int fail_secs(const ric_state_t *st, int run)
{
	int ms = st->settings.poll_interval_ms > 0 ? st->settings.poll_interval_ms : 1000;
	return (int)((long)run * ms / 1000);
}

static void adc_note_failed_read(ric_state_t *st)
{
	int first = polls_per(st, ADC_FAIL_WARN_SEC);
	int repeat = polls_per(st, ADC_FAIL_REPEAT_SEC);
	int run = ++st->adc_fail_run;

	if (run < first || (run - first) % repeat != 0)
		return;

	RSS_WARN("ADC: channel %d has read nothing for %ds -- day/night is frozen in "
		 "%s mode. Check the photoresistor wiring, or set [ircut] trigger to "
		 "something this board can measure",
		 st->settings.adc_channel, fail_secs(st, st->adc_fail_run),
		 st->current_mode == RIC_MODE_NIGHT ? "night" : "day");
	st->adc_fail_warned = true;
}

static void adc_note_good_read(ric_state_t *st)
{
	if (st->adc_fail_warned)
		RSS_INFO("ADC: channel %d reading again after %ds", st->settings.adc_channel,
			 fail_secs(st, st->adc_fail_run));
	st->adc_fail_run = 0;
	st->adc_fail_warned = false;
}

/*
 * The same silence, one layer up: rvd dying mid-run fails the poll's
 * query, the poll returns, and day/night freezes with nothing at
 * default log level -- the per-poll line below it is DEBUG. A routine
 * rvd restart is a few seconds and stays quiet.
 */
static void rvd_note_failed_query(ric_state_t *st)
{
	int first = polls_per(st, RVD_FAIL_WARN_SEC);
	int repeat = polls_per(st, RVD_FAIL_REPEAT_SEC);
	int run = ++st->rvd_fail_run;

	if (run < first || (run - first) % repeat != 0)
		return;

	RSS_WARN("rvd has not answered for %ds -- day/night is frozen in %s mode",
		 fail_secs(st, st->rvd_fail_run),
		 st->current_mode == RIC_MODE_NIGHT ? "night" : "day");
	st->rvd_fail_warned = true;
}

static void rvd_note_good_query(ric_state_t *st)
{
	if (st->rvd_fail_run > 0 || st->isp_mode_unsent) {
		if (st->rvd_fail_warned)
			RSS_INFO("rvd answering again after %ds", fail_secs(st, st->rvd_fail_run));
		/* Any gap can hide an rvd restart, and the ISP running mode
		 * lives in rvd: the GPIO half of a night camera survives a
		 * restart, the ISP half boots back as day and streams
		 * wrong colors under lit IR until the next transition --
		 * potentially all night. Re-assert the current mode on
		 * every recovery; the call is idempotent and recoveries
		 * are rare. The night sensor rate rides along for the same
		 * reason: a restarted rvd is back at its boot rate. */
		st->isp_mode_unsent = ric_set_isp_mode(st->current_mode) < 0;
		ric_apply_night_fps(st, st->current_mode);
	}
	st->rvd_fail_run = 0;
	st->rvd_fail_warned = false;
}

void ric_adc_cleanup(ric_state_t *st)
{
	if (st->adc_fd >= 0) {
		ioctl(st->adc_fd, ADC_IOC_DISABLE);
		close(st->adc_fd);
		st->adc_fd = -1;
	}
	st->adc_initialized = false;
}

static void gpio_export(int pin)
{
	if (pin < 0)
		return;

	char path[64];
	snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", pin);
	if (access(path, F_OK) == 0) {
		RSS_DEBUG("gpio %d already exported", pin);
	} else {
		char buf[16];
		int len = snprintf(buf, sizeof(buf), "%d", pin);
		int fd = open("/sys/class/gpio/export", O_WRONLY);
		if (fd >= 0) {
			if (write(fd, buf, len) < 0)
				RSS_WARN("gpio %d export: %s", pin, strerror(errno));
			close(fd);
		}
	}

	int fd = open(path, O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "out", 3) < 0)
			RSS_WARN("gpio %d direction: %s", pin, strerror(errno));
		close(fd);
	}
}

static void gpio_set(int pin, int value)
{
	if (pin < 0)
		return;
	char path[64];
	snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", pin);
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		/* As loud as a failed write: a pin that cannot open is an
		 * ircut or LED silently not moving. */
		RSS_WARN("gpio %d set: cannot open: %s", pin, strerror(errno));
		return;
	}
	if (write(fd, value ? "1" : "0", 1) < 0)
		RSS_WARN("gpio %d set: write failed: %s", pin, strerror(errno));
	close(fd);
}

/* ── PWM via the kernel's sysfs class ──
 *
 * An IR bank wired to a PWM output has no pin to switch. Its channel is
 * exported, parked dark and left enabled; lit and dark are then one
 * duty_cycle write each. One chip is assumed, pwmchip0.
 */
#define PWM_CHIP "/sys/class/pwm/pwmchip0"

static long long pwm_read(int ch, const char *attr)
{
	char path[80];
	snprintf(path, sizeof(path), PWM_CHIP "/pwm%d/%s", ch, attr);
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		RSS_WARN("pwm %d %s: cannot open: %s", ch, attr, strerror(errno));
		return -1;
	}
	char buf[24];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	if (n <= 0) {
		RSS_WARN("pwm %d %s: read failed: %s", ch, attr, n < 0 ? strerror(errno) : "empty");
		close(fd);
		return -1;
	}
	close(fd);
	buf[n] = '\0';
	return strtoll(buf, NULL, 10);
}

static int pwm_write(int ch, const char *attr, long long value)
{
	char path[80];
	snprintf(path, sizeof(path), PWM_CHIP "/pwm%d/%s", ch, attr);
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		/* As loud as a failed write, for the reason gpio_set gives:
		 * this is an LED bank silently not lighting. */
		RSS_WARN("pwm %d %s: cannot open: %s", ch, attr, strerror(errno));
		return -1;
	}
	/* Newline-terminated, as echo writes it: the number is delimited
	 * whatever the attribute held before. */
	char buf[24];
	int len = snprintf(buf, sizeof(buf), "%lld\n", value);
	int ret = 0;
	if (write(fd, buf, len) < 0) {
		RSS_WARN("pwm %d %s=%lld: write failed: %s", ch, attr, value, strerror(errno));
		ret = -1;
	}
	close(fd);
	return ret;
}

/*
 * Export the channel if it is not there yet and park it dark: duty 0,
 * the configured period, enabled. The kernel refuses any state whose
 * duty exceeds its period, and older kernels any state with no period
 * at all, so the order depends on where the channel stands. A fresh
 * export reads period 0 and takes the period first -- a duty write
 * there is EINVAL, even of 0. A channel that already has a period (ric
 * restarted, or something lit it before ric ran) takes duty 0 first,
 * since the new period may be shorter than the duty in force.
 */
static void pwm_park(int ch, int period_ns)
{
	char path[80];
	snprintf(path, sizeof(path), PWM_CHIP "/pwm%d/period", ch);
	if (access(path, F_OK) == 0) {
		RSS_DEBUG("pwm %d already exported", ch);
	} else {
		char buf[16];
		int len = snprintf(buf, sizeof(buf), "%d", ch);
		int fd = open(PWM_CHIP "/export", O_WRONLY);
		if (fd < 0) {
			RSS_WARN("pwm %d export: cannot open: %s", ch, strerror(errno));
			return;
		}
		if (write(fd, buf, len) < 0)
			RSS_WARN("pwm %d export: %s", ch, strerror(errno));
		close(fd);
	}

	long long in_force = pwm_read(ch, "period");
	if (in_force < 0)
		return; /* named above; the writes below would only repeat it */
	if (in_force == 0) {
		pwm_write(ch, "period", period_ns);
		pwm_write(ch, "duty_cycle", 0);
	} else {
		pwm_write(ch, "duty_cycle", 0);
		pwm_write(ch, "period", period_ns);
	}
	pwm_write(ch, "enable", 1);
}

void ric_gpio_init(ric_state_t *st)
{
	gpio_export(st->settings.gpio_ircut);
	if (st->settings.gpio_ircut2 >= 0)
		gpio_export(st->settings.gpio_ircut2);
	/* Park each bank off right at export: direction "out" leaves the
	 * line raw-low, which on an active-low bank is lit until the
	 * first transition gets around to driving it. */
	if (st->settings.gpio_irled >= 0) {
		gpio_export(st->settings.gpio_irled);
		gpio_set(st->settings.gpio_irled, st->settings.irled_active_low ? 1 : 0);
	}
	if (st->settings.gpio_irled2 >= 0) {
		gpio_export(st->settings.gpio_irled2);
		gpio_set(st->settings.gpio_irled2, st->settings.irled2_active_low ? 1 : 0);
	}
	/* PWM banks are parked the same way, for the same reason: whatever
	 * duty the channel was left at stays lit until the first transition. */
	if (st->settings.pwm_irled >= 0)
		pwm_park(st->settings.pwm_irled, st->settings.pwm_period_ns);
	if (st->settings.pwm_irled2 >= 0)
		pwm_park(st->settings.pwm_irled2, st->settings.pwm_period_ns);
}

/*
 * Set ISP running mode only (day/night) via RVD control socket.
 * Does not toggle GPIO/IR-cut hardware.
 */
int ric_set_isp_mode(ric_mode_t mode)
{
	char resp[128];
	int ret = rss_ctrl_cmd_str(RSS_RUN_DIR "/rvd.sock", "set-running-mode", "value",
				   mode == RIC_MODE_NIGHT ? "night" : "day", resp, sizeof(resp),
				   2000);
	/* The filter and LEDs have already moved; a failure here is a
	 * half-finished transition (color at night or B/W in day) that
	 * otherwise heals only at the next switch. */
	if (ret < 0) {
		RSS_WARN("ISP %s mode: no answer from rvd -- sent again once rvd answers",
			 mode == RIC_MODE_NIGHT ? "night" : "day");
		return -1;
	}
	if (!rss_ctrl_resp_is_ok(resp))
		RSS_WARN("ISP %s mode not applied: %s", mode == RIC_MODE_NIGHT ? "night" : "day",
			 resp);
	return 0;
}

/* A motor driver's IR-cut node: "1" moves the filter in (day), "0" out */
static int ircut_dev_write(const char *dev, ric_mode_t pos)
{
	const char *v = pos == RIC_MODE_NIGHT ? "0" : "1";
	int fd = open(dev, O_WRONLY);
	if (fd < 0 || write(fd, v, 1) != 1) {
		RSS_WARN("ircut: %s: %s", dev, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	close(fd);
	RSS_INFO("ircut: %s=%s (%s)", dev, v, pos == RIC_MODE_NIGHT ? "night" : "day");
	return 0;
}

/* 1x in total_gain's [24.8]: the AE's floor */
#define RIC_GAIN_FLOOR 256
/* 64x: daylight AE never pins this high; 5 polls of one exact value at the
 * session's peak means the AE has no gain left to give. */
#define RIC_CEIL_FLOOR 16384
#define RIC_CEIL_POLLS 5

static void gain_ceiling_learn(ric_state_t *st, uint32_t g)
{
	if (g >= RIC_CEIL_FLOOR && g >= st->gain_peak && g == st->gain_last) {
		if (++st->gain_pinned == RIC_CEIL_POLLS && g != st->gain_ceiling) {
			st->gain_ceiling = g;
			if (g <= (uint32_t)st->settings.night_gain)
				RSS_INFO("AE gain ceiling %u is not above night_gain %d: the gain "
					 "trigger fires at the ceiling",
					 g, st->settings.night_gain);
		}
	} else {
		st->gain_pinned = 0;
	}
	if (g > st->gain_peak)
		st->gain_peak = g;
	st->gain_last = g;
}

uint32_t ric_night_gain(const ric_state_t *st)
{
	uint32_t ng = (uint32_t)st->settings.night_gain;
	return st->gain_ceiling && st->gain_ceiling <= ng ? st->gain_ceiling - 1 : ng;
}

/*
 * Drive the IR-cut filter alone. Exported for raptorctl's manual
 * control; a manual position lasts until the next mode switch
 * reasserts the automatic one. Returns -1 when no ircut pin exists.
 */
int ric_ircut_drive(ric_state_t *st, ric_mode_t pos)
{
	ric_config_t *c = &st->settings;

	if (c->ircut_dev_wanted && ric_ircut_dev_probe(c))
		RSS_INFO("IR-cut device appeared: %s", c->ircut_dev);
	if (c->ircut_dev[0])
		return ircut_dev_write(c->ircut_dev, pos);
	if (c->ircut_dev_wanted)
		return -1;
	if (c->gpio_ircut < 0)
		return -1;

	if (pos == RIC_MODE_NIGHT) {
		if (c->gpio_ircut2 >= 0) {
			gpio_set(c->gpio_ircut, 0);
			gpio_set(c->gpio_ircut2, 1);
			usleep((useconds_t)c->pulse_ms * 1000);
			gpio_set(c->gpio_ircut, 0);
			gpio_set(c->gpio_ircut2, 0);
			RSS_INFO("ircut: gpio %d=0, gpio %d=0 (night)", c->gpio_ircut,
				 c->gpio_ircut2);
		} else {
			int raw = c->ircut_active_low ? 1 : 0;
			gpio_set(c->gpio_ircut, raw);
			RSS_INFO("ircut: gpio %d=%d (night)", c->gpio_ircut, raw);
		}
	} else {
		if (c->gpio_ircut2 >= 0) {
			gpio_set(c->gpio_ircut, 1);
			gpio_set(c->gpio_ircut2, 0);
			usleep((useconds_t)c->pulse_ms * 1000);
			gpio_set(c->gpio_ircut, 0);
			gpio_set(c->gpio_ircut2, 0);
			RSS_INFO("ircut: gpio %d=0, gpio %d=0 (day)", c->gpio_ircut,
				 c->gpio_ircut2);
		} else {
			int raw = c->ircut_active_low ? 0 : 1;
			gpio_set(c->gpio_ircut, raw);
			RSS_INFO("ircut: gpio %d=%d (day)", c->gpio_ircut, raw);
		}
	}
	return 0;
}

/*
 * Drive one IR LED bank alone (bank940 selects 940nm). Exported for
 * raptorctl's manual control, which deliberately ignores the
 * ir850/ir940 enable flags: those gate what the AUTOMATIC transitions
 * do, while a manual command is explicit human intent -- lighting a
 * disabled bank from the shell is exactly what bench debugging needs.
 * Returns -1 when the bank has neither a pin nor a PWM channel, -2 when the
 * PWM duty write failed (the bank did not change).
 *
 * A PWM bank is lit at its level, a percentage of the period, and dark
 * at duty 0 with the channel left enabled: the level of a disabled
 * channel's output is the driver's choice, and not every driver idles
 * low. Its level is the bank's own (pwm_irled_level), except that an
 * ir850 bank with an IR level ladder is lit by ric on the ladder's
 * current rung; a manual "on" has no night to read a rung from and
 * stays on the bank's own level.
 */
static int irled_drive(ric_state_t *st, bool bank940, bool on, bool manual)
{
	ric_config_t *c = &st->settings;
	int pin = bank940 ? c->gpio_irled2 : c->gpio_irled;
	int pwm = bank940 ? c->pwm_irled2 : c->pwm_irled;

	if (pwm >= 0) {
		int level = bank940 ? c->pwm_irled2_level : c->pwm_irled_level;
		if (!manual && !bank940 && ric_ir_ladder_on(c))
			level = c->ir_levels[st->ir_level_idx];
		long long duty = on ? (long long)c->pwm_period_ns * level / 100 : 0;
		if (pwm_write(pwm, "duty_cycle", duty) < 0)
			return -2;
		RSS_INFO("%s: pwm %d duty_cycle=%lld of %dns (%s)", bank940 ? "ir940" : "ir850",
			 pwm, duty, c->pwm_period_ns, on ? "on" : "off");
		return 0;
	}
	if (pin < 0)
		return -1;
	bool alow = bank940 ? c->irled2_active_low : c->irled_active_low;
	int raw = (on != alow) ? 1 : 0;
	gpio_set(pin, raw);
	RSS_INFO("%s: gpio %d=%d (%s)", bank940 ? "ir940" : "ir850", pin, raw, on ? "on" : "off");
	return 0;
}

/* ric's own drive: transitions, the probe, the enable flags, the ladder. */
int ric_irled_drive(ric_state_t *st, bool bank940, bool on)
{
	return irled_drive(st, bank940, on, false);
}

/* raptorctl ric ir850|ir940 on|off. */
int ric_irled_manual(ric_state_t *st, bool bank940, bool on)
{
	return irled_drive(st, bank940, on, true);
}

static void ric_set_gpio(ric_state_t *st, ric_mode_t mode)
{
	ric_config_t *c = &st->settings;
	bool night = mode == RIC_MODE_NIGHT;

	ric_ircut_drive(st, mode);
	if (c->ir850_enabled)
		ric_irled_drive(st, false, night);
	if (c->ir940_enabled)
		ric_irled_drive(st, true, night);
}

/*
 * Optional night sensor rate: entering night applies the configured
 * rate, entering day restores rvd's boot baseline (value 0). Policy
 * lives here -- WHEN and TO WHAT -- while rvd's transient
 * set-sensor-fps knows HOW to move sensor timing, encoder rate
 * control and GOP together without persisting anything. An
 * unreachable rvd is transient (the recovery re-assert retries); an
 * error answer means the backend cannot do rates at all, which is
 * permanent for this boot: warn once and park the feature.
 */
void ric_apply_night_fps(ric_state_t *st, ric_mode_t mode)
{
	if (st->settings.night_fps <= 0 || st->night_fps_unusable)
		return;
	int value = (mode == RIC_MODE_NIGHT) ? st->settings.night_fps : 0;
	char resp[512];
	int ret = rss_ctrl_cmd_int(RSS_RUN_DIR "/rvd.sock", "set-sensor-fps", "value", value, resp,
				   sizeof(resp), 2000);
	if (ret < 0) {
		RSS_WARN("sensor rate %d not applied (rvd unreachable) -- retried on the "
			 "next recovery or transition",
			 value ? value : -1);
		return;
	}
	if (!rss_ctrl_resp_is_ok(resp)) {
		st->night_fps_unusable = true;
		RSS_WARN("night_fps disabled for this run: rvd cannot set the sensor rate "
			 "(%.100s)",
			 resp);
		return;
	}
	if (value)
		RSS_INFO("night sensor rate %d fps applied", value);
	else
		RSS_INFO("day sensor rate restored");
}

/*
 * A forced mode (raptorctl ric mode day|night) is an explicit hardware
 * assertion, not a state-machine hint. Bench verbs (ircut/ir850/ir940)
 * move rails without touching current_mode, so a force that matches the
 * bookkept state must still drive the hardware -- found on a Wyze V3 as
 * "day" with lit IR LEDs after ircut/LED verbs, because the equality
 * short-circuit below made the force a silent no-op.
 */
void ric_force_mode(ric_state_t *st, ric_mode_t mode)
{
	ric_probe_memory_clear(st); /* a person chose; old readings do not bind */
	if (mode == st->current_mode) {
		ric_set_gpio(st, mode);
		st->isp_mode_unsent = ric_set_isp_mode(mode) < 0;
		ric_apply_night_fps(st, mode);
		return;
	}
	ric_set_mode(st, mode);
}

static void ric_baseline_settle_begin(ric_state_t *st)
{
	st->settle_prev_gain = 0;
	st->settle_prev_ev = 0;
	st->settle_agree_run = 0;
	st->settle_extend_left = RIC_BASELINE_SETTLE_EXTEND_POLLS;
}

static bool ric_baseline_value_within(uint32_t previous, uint32_t current)
{
	if (previous == 0 || current == 0)
		return false;

	uint32_t difference = previous > current ? previous - current : current - previous;
	uint32_t tolerance = (uint32_t)((uint64_t)previous * RIC_BASELINE_SETTLE_PCT / 100);
	if (tolerance == 0)
		tolerance = 1;
	return difference <= tolerance;
}

/*
 * IR level ladder ([ircut] ir_levels, a PWM ir850 bank): night starts
 * on the lowest rung and climbs one rung at a time while the IR-lit
 * gain says the scene is still dark on this one -- the least IR that
 * does the job, so a near wall is not floodlit to light the far scene.
 * Only up within a night: a brighter scene is the day trigger's
 * business, and a ladder that also stepped down would hunt. Every
 * climb re-arms the cooldown, so the night baseline the day ratio
 * compares against is sampled on the rung the night settles on. The
 * rung is lit by a sysfs write that returns before ric goes on, so the
 * cooldown counts from a scene already on the new rung.
 */
static bool ric_ir_ladder_can_climb(const ric_state_t *st)
{
	const ric_config_t *c = &st->settings;

	return st->current_mode == RIC_MODE_NIGHT && !st->probe_active && c->ir850_enabled &&
	       ric_ir_ladder_on(c) && st->ir_level_idx + 1 < c->ir_level_count;
}

static void ric_ir_ladder_climb(ric_state_t *st, uint32_t total_gain)
{
	const ric_config_t *c = &st->settings;

	st->ir_level_idx++;
	st->ir_step_run = 0;
	RSS_INFO("ir850: gain %u over ir_step_gain %d, stepping up to %d%%", total_gain,
		 c->ir_step_gain, c->ir_levels[st->ir_level_idx]);
	ric_irled_drive(st, false, true);
	st->cooldown_remaining = 3;
	ric_baseline_settle_begin(st);
	st->night_gain_baseline = 0;
	st->night_ev_baseline = 0;
	st->day_count = 0;
	st->probe_dip_run = 0;
}

/* The scene darkening on through the night: climb once the gain has
 * stayed over ir_step_gain for hysteresis_sec polls. True when it
 * climbed, which ends the poll. */
static bool ric_ir_ladder_poll(ric_state_t *st, bool have_gain, uint32_t total_gain)
{
	if (!have_gain || !ric_ir_ladder_can_climb(st) ||
	    total_gain <= (uint32_t)st->settings.ir_step_gain) {
		st->ir_step_run = 0;
		return false;
	}
	if (++st->ir_step_run < st->settings.hysteresis_sec)
		return false;
	ric_ir_ladder_climb(st, total_gain);
	return true;
}

/*
 * Re-arm the trigger machinery for a live trigger switch: every counter,
 * baseline and probe in flight describes the OLD trigger's view of the
 * scene. Baselines zeroed here resample inside the CURRENT regime once
 * the cooldown lands — the same self-normalizing path a night entry
 * uses — so switching triggers mid-night needs no mode bounce. The mode
 * itself, the IR-cut position and the ISP tuning are untouched: the
 * regime is right, only the judge changed.
 *
 * A probe may have the LED banks lifted when the switch arrives, so
 * night re-asserts every bank to its policy state on the way out.
 */
void ric_trigger_rearm(ric_state_t *st)
{
	ric_config_t *c = &st->settings;

	st->day_count = 0;
	st->night_count = 0;
	st->cooldown_remaining = 3;
	ric_baseline_settle_begin(st);
	st->night_gain_baseline = 0;
	st->night_ev_baseline = 0;
	st->night_detect_gain = 0;
	st->day_verify_pending = false;
	st->day_lockout_polls = 0;
	st->day_lockout_next = 0;
	st->day_on_trial = false;
	st->probe_active = false;
	st->probe_polls_left = 0;
	st->probe_holdoff_polls = 0;
	st->probe_dip_run = 0;
	st->probe_recheck_polls = 0;
	st->probe_is_recheck = false;
	ric_probe_memory_clear(st);
	ric_photo_reset(&st->photo, PHOTO_PHASE_NIGHT_DETECT);

	if (st->current_mode == RIC_MODE_NIGHT) {
		ric_irled_drive(st, false, c->ir850_enabled);
		ric_irled_drive(st, true, c->ir940_enabled);
	}
}

void ric_set_mode(ric_state_t *st, ric_mode_t mode)
{
	if (mode == st->current_mode)
		return;

	/* Every night starts on the ladder's lowest rung. */
	if (mode == RIC_MODE_NIGHT) {
		st->ir_level_idx = 0;
		st->ir_step_run = 0;
	}
	ric_set_gpio(st, mode);
	st->isp_mode_unsent = ric_set_isp_mode(mode) < 0;
	ric_apply_night_fps(st, mode);
	RSS_INFO("switched to %s mode", mode == RIC_MODE_NIGHT ? "NIGHT" : "DAY");

	st->current_mode = mode;
	st->day_count = 0;
	st->night_count = 0;

	/* Cooldown: wait 3 polls for IR LEDs / ISP to stabilize before
	 * evaluating transitions. After cooldown in night mode, the gain
	 * baseline is sampled for the night→day transition algorithm; the
	 * sampling itself extends while AE is still walking (see the
	 * cooldown block in ric_poll_exposure). */
	st->cooldown_remaining = 3;
	ric_baseline_settle_begin(st);
	st->probe_recheck_polls = 0; /* re-armed when the baseline lands */
	if (mode == RIC_MODE_DAY) {
		st->night_gain_baseline = 0;
		/* A probe ends with its day, here and not on the next poll
		 * that finds day mode: day verification runs in the cooldown
		 * and can revert this day before such a poll. The probe was
		 * then still "active" in night, and once the day lockout
		 * ended it read the IR-lit scene as if the LEDs were off and
		 * called day on their light. The holdoff keeps a reverted
		 * day from re-probing at once. */
		if (st->probe_active) {
			st->probe_active = false;
			st->probe_polls_left = 0;
			st->probe_holdoff_polls = st->settings.probe_holdoff_sec * 1000 /
						  st->settings.poll_interval_ms;
		}
	} else {
		st->day_on_trial = false; /* a trial ends with its day */
	}
}

/*
 * A day attempt failed: hold off the next one, doubling up to
 * RIC_DAY_LOCKOUT_MAX. Returns the hold, in polls.
 */
static int ric_day_lockout_arm(ric_state_t *st)
{
	int hold = st->day_lockout_next ? st->day_lockout_next : RIC_DAY_LOCKOUT_FIRST;

	st->day_lockout_polls = hold;
	st->day_lockout_next = hold * 2 > RIC_DAY_LOCKOUT_MAX ? RIC_DAY_LOCKOUT_MAX : hold * 2;
	st->day_on_trial = false;
	return hold;
}

/* Seconds to the next interval recheck: the interval in force
 * (probe_recheck_sec, or probe_blind_sec at the AE floor), times the
 * backoff. */
static int ric_recheck_wait_sec(const ric_state_t *st)
{
	return st->recheck_sec * (st->probe_recheck_scale > 1 ? st->probe_recheck_scale : 1);
}

static int ric_recheck_polls(const ric_state_t *st)
{
	return ric_recheck_wait_sec(st) * 1000 /
	       (st->settings.poll_interval_ms > 0 ? st->settings.poll_interval_ms : 1000);
}

/* The room read no brighter than the failed day's: recheck less often. */
static void ric_probe_recheck_backoff(ric_state_t *st)
{
	if (st->probe_recheck_scale < 1)
		st->probe_recheck_scale = 1;
	if (st->probe_recheck_scale < RIC_PROBE_RECHECK_SCALE_MAX)
		st->probe_recheck_scale *= 2;
}

/* The failed day's reading no longer binds: back to the plain interval,
 * the countdown in flight included. */
static void ric_probe_recheck_reset(ric_state_t *st)
{
	st->probe_recheck_scale = 1;
	if (st->probe_recheck_polls > ric_recheck_polls(st))
		st->probe_recheck_polls = ric_recheck_polls(st);
}

/* A day held, a person forced a mode, or the trigger re-armed: the room
 * is a new question. */
static void ric_probe_memory_clear(ric_state_t *st)
{
	st->probe_reject = false;
	st->day_from_probe = false;
	ric_probe_recheck_reset(st);
}

/*
 * Is this reading at the AE floor, in the metric ric_probe_brighter()
 * compares: ev 1 where EV is reported, else gain 1x, else (luma alone) a
 * luma no 8-bit luma can beat by the margin? Nothing reads brighter than
 * the floor. A day that failed there came from a transient (headlights, a
 * lamp switched on and off), and keeping it would hold night all day on
 * a camera whose only way back is the probe.
 */
static bool ric_probe_reading_at_floor(const ric_probe_reading_t *r)
{
	if (r->have_ev)
		return r->ev <= 1;
	if (r->have_gain && r->gain <= RIC_GAIN_FLOOR)
		return true;
	if (r->have_gx)
		return false;
	return (uint64_t)r->luma * 100 >= 255ULL * RIC_PROBE_BRIGHTER_PCT;
}

/*
 * An automatic day failed (verification, or a night inside its trial).
 * If a probe called it, remember what that probe saw: the same reading
 * will call the same day again, so it must not be trusted twice.
 */
static void ric_probe_day_failed(ric_state_t *st)
{
	const ric_probe_reading_t *r = &st->day_probe;

	if (!st->day_from_probe || st->settings.probe_reject_sec <= 0) {
		st->day_from_probe = false;
		return;
	}
	st->day_from_probe = false;
	if (ric_probe_reading_at_floor(r)) {
		RSS_INFO("the probe's day failed on a reading at the AE floor (ev %u gain %u "
			 "luma %u): a transient, not kept",
			 r->ev, r->gain, r->luma);
		return;
	}
	st->probe_reject = true;
	st->probe_reject_at = *r;
	ric_probe_recheck_backoff(st);
	st->probe_reject_polls =
		st->settings.probe_reject_sec * 1000 /
		(st->settings.poll_interval_ms > 0 ? st->settings.poll_interval_ms : 1000);
	RSS_INFO("the probe's day failed; for %ds a probe needs a room brighter than "
		 "ev %u gx %llu luma %u to switch",
		 st->settings.probe_reject_sec, r->ev, (unsigned long long)r->gx, r->luma);
}

/* Does the probe's current reading beat the one whose day failed? */
static bool ric_probe_brighter(const ric_state_t *st)
{
	const ric_probe_reading_t *s = &st->probe_seen, *r = &st->probe_reject_at;

	if (!st->probe_reject)
		return true;
	/* AE can show no more light than its floor: daylight that drives
	 * it there is brighter whatever the kept reading was. */
	if (ric_probe_reading_at_floor(s))
		return true;
	if (s->have_ev && r->have_ev && r->ev > 0)
		return (uint64_t)s->ev * 100 < (uint64_t)r->ev * RIC_PROBE_BRIGHTER_PCT;
	/* No EV: less gain x exposure, or a luma AE could not hold down. */
	if (s->have_gx && r->have_gx && r->gx > 0 && s->gx * 100 < r->gx * RIC_PROBE_BRIGHTER_PCT)
		return true;
	return (uint64_t)s->luma * RIC_PROBE_BRIGHTER_PCT > (uint64_t)r->luma * 100;
}

/*
 * Debounce, shared by every trigger: hysteresis_sec consecutive polls
 * agreeing before the filter moves. `why` is the trigger's own account of
 * the decision, since the numbers that justify it differ per trigger.
 */
static void ric_debounce(ric_state_t *st, bool want_night, bool want_day, uint32_t total_gain,
			 const char *why)
{
	if (st->current_mode == RIC_MODE_DAY) {
		if (want_night) {
			st->night_count++;
			st->day_count = 0;
			if (st->night_count >= st->settings.hysteresis_sec) {
				RSS_DEBUG("night detected (%s for %ds)", why,
					  st->settings.hysteresis_sec);
				if (st->settings.trigger == RIC_TRIGGER_LUMA && st->day_on_trial) {
					int hold = ric_day_lockout_arm(st);
					ric_probe_day_failed(st);
					RSS_WARN("day lasted only %d polls -- the scene was dark "
						 "without IR; next day attempt in %d polls",
						 st->day_age_polls, hold);
				}
				st->night_detect_gain = total_gain;
				ric_set_mode(st, RIC_MODE_NIGHT);
			}
		} else {
			st->night_count = 0;
		}
	} else {
		if (want_day) {
			st->day_count++;
			st->night_count = 0;
			if (st->day_count >= st->settings.hysteresis_sec) {
				RSS_DEBUG("day detected (%s for %ds)", why,
					  st->settings.hysteresis_sec);
				if (st->settings.trigger == RIC_TRIGGER_LUMA) {
					st->day_verify_pending = true;
					/* An automatic day only: the startup day and a
					 * forced one are not attempts that can fail. */
					st->day_on_trial = true;
					st->day_age_polls = 0;
					/* a probe that has read the room: one started
					 * on this very poll called nothing */
					st->day_from_probe =
						st->probe_active && st->probe_seen_valid;
					st->day_probe = st->probe_seen;
				}
				ric_set_mode(st, RIC_MODE_DAY);
			}
		} else {
			st->day_count = 0;
		}
	}
}

/* Extract unsigned integer from parsed cJSON object */
static uint32_t json_get_uint(const cJSON *root, const char *key)
{
	const cJSON *item = cJSON_GetObjectItem(root, key);
	return cJSON_IsNumber(item) ? (uint32_t)item->valuedouble : 0;
}

/* Poll ISP exposure once and decide the day/night transition. */
void ric_poll_exposure(ric_state_t *st)
{
	/* The rvd query doubles as the liveness probe, so it runs in
	 * every operating mode: a forced-night camera whose rvd restarts
	 * needs its ISP mode re-asserted exactly as an automatic one
	 * does, and skipping the query in forced modes would leave that
	 * restart invisible. */
	char resp[512];
	int ret = rss_ctrl_cmd(RSS_RUN_DIR "/rvd.sock", "get-exposure", resp, sizeof(resp), 1000);
	if (ret < 0) {
		RSS_DEBUG("RVD query failed (%d)", ret);
		rvd_note_failed_query(st);
		return;
	}
	rvd_note_good_query(st);

	/* A forced mode stops here, except a forced night with an IR ladder
	 * to run: the operator chose the mode, not the brightness, and
	 * "mode night" must not leave the scene on the lowest rung. */
	bool ladder_only =
		st->settings.opmode == RIC_FORCE_NIGHT && ric_ir_ladder_on(&st->settings);
	if (st->settings.opmode != RIC_AUTO && !ladder_only)
		return;

	uint32_t total_gain = 0, ae_luma = 0, exposure_us = 0;
	uint32_t ev = 0;
	uint32_t valid_mask = 0;
	bool has_valid_mask = false;
	uint16_t wb_rgain = 0, wb_bgain = 0;
	cJSON *parsed = cJSON_Parse(resp);
	if (!parsed) {
		RSS_DEBUG("RVD response parse failed: %.80s", resp);
		return;
	}
	total_gain = json_get_uint(parsed, "total_gain");
	ae_luma = json_get_uint(parsed, "ae_luma");
	ev = json_get_uint(parsed, "ev");
	exposure_us = json_get_uint(parsed, "exposure_us");
	const cJSON *valid_item = cJSON_GetObjectItem(parsed, "valid_mask");
	if (cJSON_IsNumber(valid_item)) {
		valid_mask = (uint32_t)valid_item->valuedouble;
		has_valid_mask = true;
	}
	wb_rgain = (uint16_t)json_get_uint(parsed, "wb_rgain");
	wb_bgain = (uint16_t)json_get_uint(parsed, "wb_bgain");
	cJSON_Delete(parsed);

	/*
	 * New HALs report field validity explicitly, because zero can be a real
	 * reading (notably ae_luma on the first black frame of a cold T31 ISP).
	 * Keep the old nonzero sentinel behavior for an rvd that predates the
	 * validity mask so independently upgraded daemons remain compatible.
	 *
	 * The ADC trigger reads its own sensor and must not be starved by
	 * missing exposure data -- it is the very fallback recommended
	 * below for platforms without a readback.
	 */
	bool have_gain =
		has_valid_mask ? (valid_mask & RSS_EXPOSURE_VALID_TOTAL_GAIN) != 0 : total_gain > 0;
	bool have_luma =
		has_valid_mask ? (valid_mask & RSS_EXPOSURE_VALID_AE_LUMA) != 0 : ae_luma > 0;
	bool have_ev = has_valid_mask ? (valid_mask & RSS_EXPOSURE_VALID_EV) != 0 : ev > 0;
	bool have_exp =
		has_valid_mask ? (valid_mask & RSS_EXPOSURE_VALID_TIME) != 0 : exposure_us > 0;

	if (ladder_only) {
		ric_ir_ladder_poll(st, have_gain, total_gain);
		return;
	}

	/* A hard zero from the gain field while night mode is active is the
	 * vendor dead-readback signature, not a real floor: day mode on the
	 * same scene never floors at exactly 0. Latch gain as dead; any
	 * nonzero reading clears the latch, so a manual day pin (which
	 * revives the field) un-wedges the machine. */
	if (st->current_mode == RIC_MODE_NIGHT && have_gain && total_gain == 0) {
		if (!st->gain_dead)
			RSS_WARN("night-mode gain readback reports 0 -- treating gain as "
				 "unavailable until it returns");
		st->gain_dead = true;
	} else if (total_gain > 0) {
		st->gain_dead = false;
	}
	if (st->gain_dead)
		have_gain = false;
	/* day only: the trigger is evaluated in day, and night mode caps the
	 * AE lower (dual os02n10: 23892 at night, 67584 in day) */
	if (have_gain && st->current_mode == RIC_MODE_DAY)
		gain_ceiling_learn(st, total_gain);
	uint32_t night_gain = ric_night_gain(st);

	if (st->settings.trigger != RIC_TRIGGER_ADC && !have_gain && !have_luma && !have_ev) {
		if (st->no_exposure_polls < RIC_NO_EXPOSURE_WARN_POLLS)
			st->no_exposure_polls++;
		if (!st->no_exposure_warned &&
		    st->no_exposure_polls >= RIC_NO_EXPOSURE_WARN_POLLS) {
			RSS_WARN("no valid gain, luma or ev data from rvd in %d polls -- "
				 "holding %s mode. This platform's HAL has no exposure "
				 "readback; use `raptorctl ric mode day|night`, or "
				 "trigger=adc if the board has a photoresistor",
				 RIC_NO_EXPOSURE_WARN_POLLS,
				 st->current_mode == RIC_MODE_NIGHT ? "night" : "day");
			st->no_exposure_warned = true;
		}
		return;
	}
	if (st->no_exposure_warned)
		RSS_INFO("exposure readback from rvd is back -- day/night is automatic again");
	st->no_exposure_warned = false;
	st->no_exposure_polls = 0;

	/* Photo mode has its own state machine — bypass cooldown/hysteresis */
	if (st->settings.trigger == RIC_TRIGGER_PHOTO) {
		if (have_ev) {
			ric_photo_poll(st, ev, wb_rgain, wb_bgain);
			return;
		}
		/* Every phase of the photo state machine compares against ev,
		 * so with no ev there is nothing to run. Changing the trigger
		 * is what keeps this to one line. */
		RSS_WARN("photo trigger needs ev, which this platform does not report -- "
			 "falling back to the luma trigger");
		st->settings.trigger = RIC_TRIGGER_LUMA;
	}

	/* A day that outlives its trial has stuck: the backoff starts over. */
	if (st->current_mode == RIC_MODE_DAY && st->day_on_trial &&
	    ++st->day_age_polls >= RIC_DAY_LOCKOUT_FIRST) {
		st->day_on_trial = false;
		st->day_lockout_next = 0;
		ric_probe_memory_clear(st);
	}

	/* A failed probe-day's reading binds for probe_reject_sec, no
	 * longer: one that stood for good could hold night through a whole
	 * day on a camera whose only way back is the probe. */
	if (st->probe_reject && --st->probe_reject_polls <= 0) {
		st->probe_reject = false;
		ric_probe_recheck_reset(st);
		RSS_INFO("the failed probe-day's reading expired after %ds; a probe's own "
			 "reading decides again",
			 st->settings.probe_reject_sec);
	}

	/* Cooldown after mode switch: wait for IR LEDs / ISP to stabilize.
	 * After cooldown in night mode, sample total_gain as baseline for
	 * the auto-calibrating night→day transition. */
	if (st->cooldown_remaining > 0) {
		st->cooldown_remaining--;
		if (st->cooldown_remaining == 0 && st->current_mode == RIC_MODE_DAY &&
		    st->day_verify_pending) {
			st->day_verify_pending = false;
			/* Either half of the day-side night test: AE lifts a
			 * dim room's luma over night_luma at ceiling gain, so
			 * luma alone passes a room the gain half sends straight
			 * back to night. */
			bool dark_luma = have_luma && ae_luma < (uint32_t)st->settings.night_luma;
			bool dark_gain = have_gain && total_gain > night_gain;
			if (dark_luma || dark_gain) {
				/* The scene reads night-dark with the IR off: the
				 * "day" was the LED's own light bouncing back (a
				 * covered lens, a point-blank surface). Revert and
				 * back off so this cannot oscillate; a covered
				 * lens re-checks rarely instead of blinking. */
				int hold = ric_day_lockout_arm(st);
				ric_probe_day_failed(st);
				RSS_WARN("day verification failed: scene reads night-dark "
					 "without IR (luma %u/%d, gain %u/%u) -- the day was "
					 "IR reflection; reverting, next attempt in %d polls",
					 ae_luma, st->settings.night_luma, total_gain, night_gain,
					 hold);
				st->night_detect_gain = total_gain;
				ric_set_mode(st, RIC_MODE_NIGHT);
			}
		}
		if (st->cooldown_remaining == 0 && st->current_mode == RIC_MODE_NIGHT) {
			/* The baseline must reflect a SETTLED reading: gc2053-class
			 * AE walks for many seconds after the IR lights the scene
			 * (measured on a Wyze V3: ceiling 45000 falling to 306,
			 * with 4502 sampled at the old fixed cooldown -- the
			 * settled gain then read as a permanent probe dip and the
			 * IR blinked at every holdoff). AE walks step and can
			 * hold a value briefly, so one quiet pair is not settled:
			 * adopt only after three consecutive gain and EV polls agree
			 * within 2%, and give up at a hard cap rather than wait
			 * forever. */
			bool gain_within = !have_gain || ric_baseline_value_within(
								 st->settle_prev_gain, total_gain);
			bool ev_within =
				!have_ev || ric_baseline_value_within(st->settle_prev_ev, ev);
			bool within = (have_gain || have_ev) && gain_within && ev_within;
			st->settle_agree_run = within ? st->settle_agree_run + 1 : 0;
			/* Settle every metric used by the dip detector. A platform
			 * reporting neither has no baseline to qualify. */
			if ((have_gain || have_ev) && st->settle_agree_run < 2 &&
			    st->settle_extend_left > 0) {
				st->settle_extend_left--;
				st->settle_prev_gain = total_gain;
				st->settle_prev_ev = ev;
				st->cooldown_remaining = 1;
				return;
			}
			/* A settled reading still dark on this rung climbs
			 * the IR ladder instead of becoming the baseline. */
			if (have_gain && total_gain > (uint32_t)st->settings.ir_step_gain &&
			    ric_ir_ladder_can_climb(st)) {
				ric_ir_ladder_climb(st, total_gain);
				return;
			}
			/* Adopt the settled reading as-is. The old 10%-of-trigger
			 * floor clamp assumed a far-below-trigger baseline meant
			 * IR bouncing off a covered lens; a Wyze V3 disproved it
			 * (starlight gc2053 + strong IR settles at 0.7% of the
			 * trigger in a small room) and the clamp then manufactured
			 * a false ratio-day at every dusk. A genuinely covered
			 * lens now simply holds night on its own settled
			 * baseline: no dip, no probe, no blinking, and the
			 * day-verify latch still guards every real day attempt. */
			st->night_gain_baseline = total_gain;
			st->night_ev_baseline = ev;
			st->recheck_sec = st->settings.probe_recheck_sec;
			st->baseline_blind = false;
			st->probe_recheck_polls = ric_recheck_polls(st);
			RSS_DEBUG("night baseline: gain=%u ev=%u (day trigger < %u)",
				  st->night_gain_baseline, st->night_ev_baseline,
				  st->night_gain_baseline * (uint32_t)st->settings.day_gain_pct /
					  100);
		}
		/* Every cooldown poll seeds the settling comparison above,
		 * so the first evaluation has a real predecessor. */
		st->settle_prev_gain = total_gain;
		st->settle_prev_ev = ev;
		return;
	}

	if (ric_ir_ladder_poll(st, have_gain, total_gain))
		return;

	bool want_night = false, want_day = false;
	char why[128];

	if (st->settings.trigger == RIC_TRIGGER_LUMA) {
		/*
		 * Hybrid luma+gain algorithm (sensor-independent):
		 *
		 * Day → Night: ae_luma < night_luma.
		 *   No IR LEDs on in day mode, so ae_luma directly reflects
		 *   ambient light. Works identically across all sensors.
		 *
		 * Night → Day: total_gain < day_gain_pct% of night baseline.
		 *   When ambient light returns (dawn, lights on), the ISP
		 *   drops gain because the scene is bright — even with IR
		 *   LEDs still on. This ratio is sensor-independent because
		 *   we compare against the same sensor's own night baseline.
		 *   ae_luma is NOT used here because IR illumination inflates
		 *   it regardless of ambient light level.
		 *
		 * Each term is gated on its field being reported, so a
		 * platform missing one runs on the other alone.
		 */
		want_night = (have_luma && ae_luma < (uint32_t)st->settings.night_luma) ||
			     (have_gain && total_gain > night_gain);

		/* Luma is trustworthy for the day direction only while no
		 * IR bank pours light into the scene: none configured or
		 * enabled, or a probe has lifted them. On a board with lit
		 * IR a luma day test is an oscillator, not a fallback: IR
		 * lifts luma over the threshold, day mode cuts the LEDs,
		 * the scene goes dark again, and the filter clicks all
		 * night. */
		bool ir_banks =
			(ric_irled_present(&st->settings, false) && st->settings.ir850_enabled) ||
			(ric_irled_present(&st->settings, true) && st->settings.ir940_enabled);
		bool ir_lit = ir_banks && st->current_mode == RIC_MODE_NIGHT && !st->probe_active;

		/* The running max must not learn from a probe: with the IR
		 * lifted a dark room reads ceiling gain, and adopting it would
		 * both wreck the ratio and re-arm the dip trigger into a blink
		 * loop. It does raise a baseline of 0: one sampled through a
		 * dead gain readback (T41 gc4023) leaves the day threshold at
		 * 0 for good, and with the IR lit the luma test cannot end the
		 * night either. Day mode zeroes the baseline; it stays 0 there. */
		if (have_gain && st->current_mode == RIC_MODE_NIGHT && !st->probe_active &&
		    total_gain > st->night_gain_baseline) {
			RSS_DEBUG("night baseline raised %u -> %u (scene showed its "
				  "real dark reading)",
				  st->night_gain_baseline, total_gain);
			st->night_gain_baseline = total_gain;
			/* never lower: gain jittering up at the floor in a lit
			 * scene comes with that scene's tiny ev (QC5: 13 -> 1) */
			if (ev > st->night_ev_baseline)
				st->night_ev_baseline = ev;
		}
		if (have_gain && st->night_gain_baseline > 0) {
			uint32_t day_thr =
				st->night_gain_baseline * (uint32_t)st->settings.day_gain_pct / 100;
			want_day = (total_gain < day_thr);
		}
		/* ...and never into a day the day-side gain test undoes at
		 * once: at ceiling gain AE still lifts a dim room's luma over
		 * night_luma, so on luma alone an IR-off probe there switched
		 * to day, and day mode went straight back to night. The probe
		 * reads with the IR-cut still out, and the filter costs the
		 * scene its own IR in day mode, hence half of night_gain. */
		if (!ir_lit && have_luma && ae_luma >= (uint32_t)st->settings.night_luma &&
		    (!have_gain || total_gain <= night_gain / 2))
			want_day = true;

		/* IR-off ambient probe: compressed-gain sensors (T20 class)
		 * floor total_gain in a lit scene long before the ratio can
		 * fire -- measured on a Wyze V2: night baseline 1299 with
		 * IR, lights-on 1024, ratio floor 324. The dip below the
		 * baseline is still a reliable brightness hint, so lift the
		 * LEDs and let the now-trustworthy luma decide. A truly
		 * dark night sits at its baseline and never probes; a probe
		 * that finds darkness restores the LEDs and backs off. */
		/* A running probe must reach its end whatever happened to the
		 * baseline: gain recovering mid-probe clears gain_dead while
		 * the baseline can still be 0, and the IR would stay off. */
		if (st->current_mode == RIC_MODE_NIGHT && ir_banks &&
		    st->settings.probe_gain_pct > 0 &&
		    (st->probe_active || st->night_gain_baseline > 0 || st->gain_dead) &&
		    st->day_lockout_polls == 0) {
			int hyst_polls = st->settings.hysteresis_sec;
			if (!st->probe_active) {
				/* AE can answer new light with exposure alone while
				 * gain sits pinned at its floor (Wyze V3: night+IR
				 * gain 306 = near-minimum, lights-on moves only the
				 * exposure time). EV carries both dimensions, so the
				 * dip watches EV where the platform reports it. */
				bool use_ev = have_ev && st->night_ev_baseline > 0;
				uint32_t dip_val = use_ev ? ev : total_gain;
				bool dip_have = use_ev || have_gain;
				uint32_t dip_thr =
					(use_ev ? st->night_ev_baseline : st->night_gain_baseline) *
					(uint32_t)st->settings.probe_gain_pct / 100;
				/* The interval recheck is its own clock: IR wash
				 * can hide ambient light from every AE metric
				 * (Wyze V3: lit reads 91% of the dark EV), so a
				 * long quiet night earns a probe regardless of
				 * dips. It ticks through dip holdoffs but not
				 * through an active probe. */
				/* A threshold the AE cannot go under (gain 1x, ev 1:
				 * IR washing a lit scene once the filter is out) can
				 * never show daylight; with the interval recheck off,
				 * night would never end. Such a baseline is probed
				 * every probe_blind_sec instead. */
				bool blind = dip_have &&
					     (use_ev ? dip_thr <= 1 : dip_thr <= RIC_GAIN_FLOOR);
				int want_sec = st->settings.probe_recheck_sec > 0
						       ? st->settings.probe_recheck_sec
						       : (blind ? st->settings.probe_blind_sec : 0);
				if (blind && !st->baseline_blind && want_sec > 0 &&
				    st->settings.probe_recheck_sec <= 0)
					RSS_INFO(
						"night baseline at the AE floor (%s %u, threshold "
						"%u): "
						"no dip can show daylight, ambient probe every %ds",
						use_ev ? "ev" : "gain",
						use_ev ? st->night_ev_baseline
						       : st->night_gain_baseline,
						dip_thr, want_sec);
				st->baseline_blind = blind;
				if (want_sec != st->recheck_sec) {
					st->recheck_sec = want_sec;
					st->probe_recheck_polls = ric_recheck_polls(st);
				}
				bool recheck_due = false;
				if (st->recheck_sec > 0 && st->probe_recheck_polls > 0) {
					st->probe_recheck_polls--;
					recheck_due = st->probe_recheck_polls == 0;
				}
				if (st->probe_holdoff_polls > 0 && !recheck_due) {
					st->probe_holdoff_polls--;
				} else if (!recheck_due && (!dip_have || dip_val >= dip_thr)) {
					/* Not dipping (or no reading): the run
					 * must not accumulate across gaps. */
					st->probe_dip_run = 0;
				} else if (/* The dip must persist: a single low
					    * poll can be an AE transient. The
					    * interval recheck fires outright. */
					   recheck_due || ++st->probe_dip_run >= 3) {
					st->probe_dip_run = 0;
					if (st->settings.ir850_enabled)
						ric_irled_drive(st, false, false);
					if (st->settings.ir940_enabled)
						ric_irled_drive(st, true, false);
					st->probe_active = true;
					st->probe_seen_valid = false;
					st->probe_declined = false;
					st->probe_is_recheck = recheck_due;
					/* Decremented before the compare below, so
					 * +3 yields exactly SETTLE suppressed polls
					 * and hyst+2 evaluation polls. */
					st->probe_polls_left =
						RIC_PROBE_SETTLE_POLLS + hyst_polls + 3;
					if (recheck_due)
						RSS_INFO("interval recheck after %ds of quiet "
							 "night: IR off for an ambient probe",
							 ric_recheck_wait_sec(st));
					else
						RSS_INFO("%s %u dipped under %d%% of night "
							 "baseline %u: IR off for an ambient "
							 "probe",
							 use_ev ? "ev" : "gain", dip_val,
							 st->settings.probe_gain_pct,
							 dip_thr * 100 /
								 (uint32_t)st->settings
									 .probe_gain_pct);
				}
			} else if (st->probe_polls_left > 0) {
				st->probe_polls_left--;
				bool settling = st->probe_polls_left > hyst_polls + 2;
				if (settling) {
					/* AE still settling without IR */
					want_day = false;
					want_night = false;
				} else {
					ric_probe_reading_t *s = &st->probe_seen;

					st->probe_seen_valid = true;
					s->ev = ev;
					s->gain = total_gain;
					s->luma = ae_luma;
					s->have_ev = have_ev;
					/* have_gain is false while the gain is latched dead */
					s->have_gain = have_gain;
					s->have_gx = have_gain && have_exp && total_gain > 0 &&
						     exposure_us > 0;
					s->gx = s->have_gx ? (uint64_t)total_gain * exposure_us : 0;
					if (want_day && !ric_probe_brighter(st)) {
						RSS_DEBUG(
							"probe: ev %u gx %llu luma %u is no "
							"brighter than the failed day's ev %u "
							"gx %llu luma %u",
							ev, (unsigned long long)s->gx, ae_luma,
							st->probe_reject_at.ev,
							(unsigned long long)st->probe_reject_at.gx,
							st->probe_reject_at.luma);
						st->probe_declined = true;
						want_day = false;
					}
				}
				if (!settling && st->probe_polls_left == 0) {
					if (st->settings.ir850_enabled)
						ric_irled_drive(st, false, true);
					if (st->settings.ir940_enabled)
						ric_irled_drive(st, true, true);
					st->probe_active = false;
					st->probe_holdoff_polls = st->settings.probe_holdoff_sec *
								  1000 /
								  st->settings.poll_interval_ms;
					/* Cooldown resamples the baseline once the
					 * restored IR settles. */
					st->cooldown_remaining = 3;
					ric_baseline_settle_begin(st);
					if (st->probe_is_recheck && st->probe_reject)
						ric_probe_recheck_backoff(st);
					char next[40] = "";
					if (st->recheck_sec > 0)
						snprintf(next, sizeof(next),
							 ", next recheck in %ds",
							 ric_recheck_wait_sec(st));
					RSS_INFO("probe found %s; IR restored, next probe in %ds%s",
						 st->probe_declined
							 ? "the room no brighter than the "
							   "failed day's"
							 : "darkness",
						 st->settings.probe_holdoff_sec, next);
				}
			}
		}

		if (st->day_lockout_polls > 0) {
			st->day_lockout_polls--;
			want_day = false;
		}

		snprintf(why, sizeof(why), "luma=%u/%d gain=%u/%u night baseline=%u x %d%%%s%s",
			 ae_luma, st->settings.night_luma, total_gain, night_gain,
			 st->night_gain_baseline, st->settings.day_gain_pct,
			 st->gain_dead ? " gain-dead" : "", st->probe_active ? " (probing)" : "");
	} else if (st->settings.trigger == RIC_TRIGGER_ADC) {
		/*
		 * ADC mode: read photoresistor via SU_ADC.
		 * Direct ambient light measurement — unaffected by IR LEDs
		 * or camera sensor. No flip-flop, no calibration needed.
		 * High ADC value = bright, low = dark.
		 */
		int adc_val = adc_read(st);
		if (adc_val < 0) {
			adc_note_failed_read(st);
			return;
		}
		adc_note_good_read(st);
		want_night = (adc_val < st->settings.adc_night);
		want_day = (adc_val > st->settings.adc_day);
		snprintf(why, sizeof(why), "adc=%d, night<%d day>%d", adc_val,
			 st->settings.adc_night, st->settings.adc_day);
	} else {
		/* Gain mode (legacy): fixed thresholds, sensor-dependent. */
		want_night = have_gain && total_gain > (uint32_t)st->settings.night_threshold;
		want_day = have_gain && total_gain < (uint32_t)st->settings.day_threshold;
		snprintf(why, sizeof(why), "gain=%u, night>%d day<%d", total_gain,
			 st->settings.night_threshold, st->settings.day_threshold);
	}

	ric_debounce(st, want_night, want_day, total_gain, why);
}
