/*
 * test_ctrl.c -- Unit tests for rvd_ctrl_handler
 *
 * Stateful mock HAL records what the ctrl handler passes to HAL ops
 * and can be configured to return failure, so we can verify:
 *  - enc_cfg updated only on HAL success, not on failure
 *  - config written only on HAL success
 *  - correct HW channel (streams[ch].chn) passed, not logical index
 *  - multi-stream isolation
 *  - table-driven enc-set/get type dispatch (int/u32/bool roundtrip)
 *  - WB partial merge logic
 *  - privacy toggle semantics
 *  - IVS gating (commands rejected when inactive)
 */

#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "greatest.h"
#include "../rvd/rvd.h"

/* ── Recording HAL layer ──
 *
 * Wraps specific HAL ops to record what the ctrl handler passed
 * and to return a configurable error code.
 */

static struct {
	int last_chn;
	int call_count;
	int return_val;

	/* Last values received by setters */
	uint32_t set_bitrate;
	uint32_t set_gop;
	uint32_t set_fps_num;
	uint32_t set_fps_den;
	int set_min_qp;
	int set_max_qp;
	rss_rc_mode_t set_rc_mode;
	uint32_t set_rc_bitrate;

	/* Table-driven: last enc-set values by type */
	int set_int_val;
	uint32_t set_u32_val;
	bool set_bool_val;

	/* Stored values for enc-get roundtrip */
	int stored_gop_mode;
	uint32_t stored_rc_options;
	bool stored_color2grey;

	/* ISP */
	int set_brightness;
	int brightness_stored;
	/* isp_get_knob_caps: 1 has an auto mode, 2 has none */
	int caps_mode;
	int mode_set_ret;

	/* Ring header republishes, and the channel of the last one */
	int publish_count;
	int publish_chn;
} rec;

static void rec_reset(void)
{
	memset(&rec, 0, sizeof(rec));
}

static int rec_enc_set_bitrate(void *ctx, int chn, uint32_t bitrate)
{
	(void)ctx;
	rec.last_chn = chn;
	rec.set_bitrate = bitrate;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_set_gop(void *ctx, int chn, uint32_t gop)
{
	(void)ctx;
	rec.last_chn = chn;
	rec.set_gop = gop;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_set_fps(void *ctx, int chn, uint32_t num, uint32_t den)
{
	(void)ctx;
	rec.last_chn = chn;
	rec.set_fps_num = num;
	rec.set_fps_den = den;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_set_qp_bounds(void *ctx, int chn, int min_qp, int max_qp)
{
	(void)ctx;
	rec.last_chn = chn;
	rec.set_min_qp = min_qp;
	rec.set_max_qp = max_qp;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_set_rc_mode(void *ctx, int chn, rss_rc_mode_t mode, uint32_t bitrate)
{
	(void)ctx;
	rec.last_chn = chn;
	rec.set_rc_mode = mode;
	rec.set_rc_bitrate = bitrate;
	rec.call_count++;
	return rec.return_val;
}

/* Table-driven type dispatch recorders */
static int rec_enc_set_gop_mode(void *ctx, int chn, int val)
{
	(void)ctx;
	(void)chn;
	rec.set_int_val = val;
	rec.stored_gop_mode = val;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_get_gop_mode(void *ctx, int chn, int *out)
{
	(void)ctx;
	(void)chn;
	*out = rec.stored_gop_mode;
	return 0;
}

static int rec_enc_set_rc_options(void *ctx, int chn, uint32_t val)
{
	(void)ctx;
	(void)chn;
	rec.set_u32_val = val;
	rec.stored_rc_options = val;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_get_rc_options(void *ctx, int chn, uint32_t *out)
{
	(void)ctx;
	(void)chn;
	*out = rec.stored_rc_options;
	return 0;
}

static int rec_enc_set_color2grey(void *ctx, int chn, bool val)
{
	(void)ctx;
	(void)chn;
	rec.set_bool_val = val;
	rec.stored_color2grey = val;
	rec.call_count++;
	return rec.return_val;
}

static int rec_enc_get_color2grey(void *ctx, int chn, bool *out)
{
	(void)ctx;
	(void)chn;
	*out = rec.stored_color2grey;
	return 0;
}

static int rec_isp_set_brightness(void *ctx, int val)
{
	(void)ctx;
	rec.set_brightness = val;
	rec.brightness_stored = val;
	rec.call_count++;
	return rec.return_val;
}

static int rec_isp_get_brightness(void *ctx, int *val)
{
	(void)ctx;
	*val = rec.brightness_stored;
	return 0;
}

/* Brightness 0..100 around 50, as an Infinity6C publishes it. */
static int rec_isp_get_knob_caps(void *ctx, const char *name, rss_isp_knob_t *caps)
{
	(void)ctx;
	if (strcmp(name, "brightness") != 0)
		return RSS_ERR_NOTSUP;
	caps->min = 0;
	caps->max = 100;
	caps->neutral = 50;
	caps->has_auto = rec.caps_mode == 1;
	caps->enabled = true;
	caps->overridden = rec.caps_mode == 2;
	return RSS_OK;
}

static int rec_isp_set_running_mode(void *ctx, rss_isp_mode_t mode)
{
	(void)ctx;
	(void)mode;
	return rec.mode_set_ret;
}

/* WB mock that preserves state for merge testing */
static rss_wb_config_t wb_state;

static int rec_isp_get_wb(void *ctx, rss_wb_config_t *wb)
{
	(void)ctx;
	*wb = wb_state;
	return 0;
}

static int rec_isp_set_wb(void *ctx, rss_wb_config_t *wb)
{
	(void)ctx;
	wb_state = *wb;
	rec.call_count++;
	return rec.return_val;
}

/* The manual RGB coefficients, which are a different control from the AWB
 * gains above and on a different scale. Only the T41 has a getter for them. */
static uint16_t coefft_state[3];

static int rec_isp_get_rgb_coefft(void *ctx, uint16_t *r, uint16_t *g, uint16_t *b)
{
	(void)ctx;
	*r = coefft_state[0];
	*g = coefft_state[1];
	*b = coefft_state[2];
	return 0;
}

static int rec_isp_set_rgb_coefft(void *ctx, uint16_t r, uint16_t g, uint16_t b)
{
	(void)ctx;
	coefft_state[0] = r;
	coefft_state[1] = g;
	coefft_state[2] = b;
	return 0;
}

/* ── Stubs for pipeline/OSD/IVS functions ── */

int rvd_stream_init(rvd_state_t *st, int idx)
{
	(void)st;
	(void)idx;
	return RSS_OK;
}

void rvd_stream_deinit(rvd_state_t *st, int idx)
{
	(void)st;
	(void)idx;
}

int rvd_stream_start(rvd_state_t *st, int idx)
{
	(void)st;
	(void)idx;
	return RSS_OK;
}

void rvd_stream_stop(rvd_state_t *st, int idx)
{
	(void)st;
	(void)idx;
}

/* Extra-stream attach/detach live in the pipeline; the integration suite
 * drives them. Here an extra is present exactly when the fixture puts it
 * in streams[]. */
int rvd_extra_index(const rvd_state_t *st, int slot)
{
	for (int i = 0; i < st->stream_count; i++)
		if (st->streams[i].is_extra && st->streams[i].extra_slot == slot)
			return i;
	return -1;
}

int rvd_extra_attach(rvd_state_t *st)
{
	(void)st;
	return 0;
}

void rvd_extra_detach(rvd_state_t *st)
{
	(void)st;
}

int rvd_sensor_main(const rvd_state_t *st, int sensor_idx)
{
	for (int i = 0; i < st->stream_count; i++)
		if (!st->streams[i].is_jpeg && !st->streams[i].is_extra &&
		    st->streams[i].sensor_idx == sensor_idx)
			return i;
	return -1;
}

/*
 * Recorded, not discarded: republishing the ring header is the whole point
 * of the set-fps path, and nothing else in the daemon's reach observes it.
 */
void rvd_stream_publish_info(rvd_state_t *st, int idx)
{
	(void)st;
	rec.publish_count++;
	rec.publish_chn = idx;
}

void rvd_osd_set_privacy(rvd_state_t *st, bool enable, int stream)
{
	if (stream >= 0 && stream < st->stream_count) {
		st->privacy[stream] = enable;
	} else {
		for (int i = 0; i < st->stream_count; i++)
			st->privacy[i] = enable;
	}
}

/* One region the osd-show tests can act on. Anything else is "not found",
 * which is the answer for a name no stream carries. */
static rvd_osd_region_t test_region;

rvd_osd_region_t *rvd_osd_find_region(rvd_state_t *st, int s, const char *n)
{
	(void)st;
	(void)s;
	if (n && strcmp(n, "logo") == 0)
		return &test_region;
	return NULL;
}

void rvd_ivs_pause(rvd_state_t *st)
{
	(void)st;
}

void rvd_ivs_resume(rvd_state_t *st)
{
	(void)st;
}

void *rvd_ivs_thread(void *arg)
{
	(void)arg;
	return NULL;
}

bool rvd_ivs_owns_fs(rvd_state_t *st, int fs_chn)
{
	(void)st;
	(void)fs_chn;
	return false;
}

int rvd_ivs_grab_raw(rvd_state_t *st, uint8_t *buf, size_t cap, uint32_t *size, uint32_t *w,
		     uint32_t *h, int timeout_ms)
{
	(void)st;
	(void)buf;
	(void)cap;
	(void)size;
	(void)w;
	(void)h;
	(void)timeout_ms;
	return -1;
}

/* ── Test fixture ── */

static rvd_state_t st;
static rss_hal_ctx_t *test_hal;
static rss_config_t *test_cfg;
static rss_hal_ops_t ops; /* mutable copy — tests patch individual fn ptrs */
static char resp[4096];

static void setup(void)
{
	memset(&st, 0, sizeof(st));
	memset(resp, 0, sizeof(resp));
	rec_reset();

	test_hal = rss_hal_create();
	st.hal_ctx = test_hal;

	/* Mutable copy of mock ops — tests can patch individual entries */
	ops = *rss_hal_get_ops(test_hal);

	/* Install recording ops for the functions we actually test */
	ops.enc_set_bitrate = (void *)rec_enc_set_bitrate;
	ops.enc_set_gop = (void *)rec_enc_set_gop;
	ops.enc_set_fps = (void *)rec_enc_set_fps;
	ops.enc_set_qp_bounds = (void *)rec_enc_set_qp_bounds;
	ops.enc_set_rc_mode = (void *)rec_enc_set_rc_mode;
	ops.enc_set_gop_mode = (void *)rec_enc_set_gop_mode;
	ops.enc_get_gop_mode = (void *)rec_enc_get_gop_mode;
	ops.enc_set_rc_options = (void *)rec_enc_set_rc_options;
	ops.enc_get_rc_options = (void *)rec_enc_get_rc_options;
	ops.enc_set_color2grey = (void *)rec_enc_set_color2grey;
	ops.enc_get_color2grey = (void *)rec_enc_get_color2grey;
	ops.isp_set_brightness = (void *)rec_isp_set_brightness;
	ops.isp_get_brightness = (void *)rec_isp_get_brightness;
	ops.isp_set_running_mode = (void *)rec_isp_set_running_mode;
	ops.isp_get_wb = rec_isp_get_wb;
	ops.isp_set_wb = (void *)rec_isp_set_wb;

	st.ops = &ops;
	st.config_path = "/dev/null";
	test_cfg = rss_config_load("/dev/null");
	st.cfg = test_cfg;

	pthread_mutex_init(&st.osd_lock, NULL);
	pthread_mutex_init(&st.ivs_det_lock, NULL);

	/* Stream 0: main, hw channel 0 */
	st.stream_count = 3;
	st.streams[0].chn = 0;
	st.streams[0].fs_chn = 0;
	st.streams[0].enc_cfg.codec = RSS_CODEC_H264;
	st.streams[0].enc_cfg.width = 1920;
	st.streams[0].enc_cfg.height = 1080;
	st.streams[0].enc_cfg.bitrate = 2000000;
	st.streams[0].enc_cfg.gop_length = 50;
	st.streams[0].enc_cfg.fps_num = 25;
	st.streams[0].enc_cfg.min_qp = 15;
	st.streams[0].enc_cfg.max_qp = 45;
	st.streams[0].enc_cfg.rc_mode = RSS_RC_CBR;
	st.streams[0].is_jpeg = false;
	snprintf(st.streams[0].cfg_sect, sizeof(st.streams[0].cfg_sect), "stream0");

	/* Stream 1: sub, hw channel 3 (different from logical index!) */
	st.streams[1].chn = 3;
	st.streams[1].fs_chn = 1;
	st.streams[1].enc_cfg.codec = RSS_CODEC_H264;
	st.streams[1].enc_cfg.width = 640;
	st.streams[1].enc_cfg.height = 360;
	st.streams[1].enc_cfg.bitrate = 500000;
	st.streams[1].enc_cfg.gop_length = 30;
	st.streams[1].enc_cfg.fps_num = 15;
	st.streams[1].enc_cfg.min_qp = 20;
	st.streams[1].enc_cfg.max_qp = 51;
	st.streams[1].enc_cfg.rc_mode = RSS_RC_VBR;
	st.streams[1].is_jpeg = false;
	snprintf(st.streams[1].cfg_sect, sizeof(st.streams[1].cfg_sect), "stream1");

	/* Stream 2: JPEG snapshot channel, hw channel 2.
	 *
	 * Its section is stream0's, not one of its own: a snapshot channel is
	 * built from its parent video stream and configured out of that
	 * stream's section under jpeg_-prefixed keys, so that is the section
	 * rvd_pipeline hands it and the one a runtime change has to write. */
	st.streams[2].chn = 2;
	st.streams[2].fs_chn = 0;
	st.streams[2].enc_cfg.codec = RSS_CODEC_MJPEG;
	st.streams[2].enc_cfg.width = 1920;
	st.streams[2].enc_cfg.height = 1080;
	st.streams[2].enc_cfg.fps_num = 1;
	st.streams[2].enc_cfg.fps_den = 1;
	st.streams[2].enc_cfg.init_qp = 75;
	st.streams[2].is_jpeg = true;
	snprintf(st.streams[2].cfg_sect, sizeof(st.streams[2].cfg_sect), "stream0");

	/* WB initial state */
	wb_state =
		(rss_wb_config_t){.mode = RSS_WB_AUTO, .r_gain = 256, .g_gain = 256, .b_gain = 256};
	rec.brightness_stored = 128;
}

static void teardown(void)
{
	/* a command that restarts IVS starts its (stub) thread; rvd joins it
	 * at shutdown, so the test has to as well */
	if (st.ivs_tid) {
		pthread_join(st.ivs_tid, NULL);
		st.ivs_tid = 0;
	}
	rss_config_free(test_cfg);
	rss_hal_destroy(test_hal);
	pthread_mutex_destroy(&st.osd_lock);
	pthread_mutex_destroy(&st.ivs_det_lock);
}

static int call(const char *json)
{
	memset(resp, 0, sizeof(resp));
	return rvd_ctrl_handler(json, resp, sizeof(resp), &st);
}

/* ══════════════════════════════════════════════════════════════════
 *  State mutation: enc_cfg updated only on HAL success
 * ══════════════════════════════════════════════════════════════════ */

TEST set_bitrate_updates_state_on_success(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":3000000}");
	ASSERT_EQ(3000000, (int)st.streams[0].enc_cfg.bitrate);
	ASSERT_EQ(3000000, rss_config_get_int(st.cfg, "stream0", "bitrate", 0));
	teardown();
	PASS();
}

TEST set_bitrate_no_state_change_on_hal_failure(void)
{
	setup();
	rec.return_val = -1;
	call("{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":9999}");
	ASSERT_EQ(2000000, (int)st.streams[0].enc_cfg.bitrate);
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "bitrate", 0));
	ASSERT(strstr(resp, "\"error\"") != NULL);
	teardown();
	PASS();
}

TEST set_gop_no_state_change_on_hal_failure(void)
{
	setup();
	rec.return_val = -1;
	call("{\"cmd\":\"set-gop\",\"channel\":0,\"value\":999}");
	ASSERT_EQ(50, (int)st.streams[0].enc_cfg.gop_length);
	teardown();
	PASS();
}

/* Backends present sparse vtables: an op a backend lacks is a NULL
 * slot, RSS_HAL_CALL answers NOTSUP, and the ctrl surface reports it
 * with no per-backend verb allowlist anywhere. */
TEST sparse_backend_slot_answers_notsup(void)
{
	setup();
	int (*saved)(void *, int, uint32_t) = ops.enc_set_gop;
	ops.enc_set_gop = NULL;
	call("{\"cmd\":\"set-gop\",\"channel\":0,\"value\":25}");
	ASSERT(strstr(resp, "not supported") != NULL);
	ops.enc_set_gop = saved;
	call("{\"cmd\":\"set-gop\",\"channel\":0,\"value\":25}");
	ASSERT(strstr(resp, "\"status\":\"ok\"") != NULL);
	teardown();
	PASS();
}

TEST set_fps_updates_state_on_success(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-fps\",\"channel\":0,\"value\":30}");
	ASSERT_EQ(30, (int)st.streams[0].enc_cfg.fps_num);
	ASSERT_EQ(30, rss_config_get_int(st.cfg, "stream0", "fps", 0));
	/* The HAL was asked for a whole number of frames per second... */
	ASSERT_EQ_FMT(30u, rec.set_fps_num, "%u");
	ASSERT_EQ_FMT(1u, rec.set_fps_den, "%u");
	/* ...so the cached denominator has to say so too, or state and
	 * hardware disagree the moment anything reads the pair back. */
	ASSERT_EQ(1, (int)st.streams[0].enc_cfg.fps_den);
	/* And the ring header carries the new rate to rsd's SDP. */
	ASSERT_EQ_FMT(1, rec.publish_count, "%d");
	ASSERT_EQ_FMT(0, rec.publish_chn, "%d");
	teardown();
	PASS();
}

/* A stale den is the defect: 5/2 fps then set-fps 30 must not leave 30/2. */
TEST set_fps_resets_a_fractional_den(void)
{
	setup();
	st.streams[0].enc_cfg.fps_num = 5;
	st.streams[0].enc_cfg.fps_den = 2;
	rec.return_val = 0;
	call("{\"cmd\":\"set-fps\",\"channel\":0,\"value\":30}");
	ASSERT_EQ(30, (int)st.streams[0].enc_cfg.fps_num);
	ASSERT_EQ(1, (int)st.streams[0].enc_cfg.fps_den);
	teardown();
	PASS();
}

/* The republish has to name the channel that changed, not always the first. */
TEST set_fps_publishes_the_channel_it_changed(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-fps\",\"channel\":1,\"value\":20}");
	ASSERT_EQ(20, (int)st.streams[1].enc_cfg.fps_num);
	ASSERT_EQ_FMT(1, rec.publish_count, "%d");
	ASSERT_EQ_FMT(1, rec.publish_chn, "%d");
	/* stream0 was not touched */
	ASSERT_EQ(25, (int)st.streams[0].enc_cfg.fps_num);
	teardown();
	PASS();
}

/* A refused rate must leave the header alone -- publishing a rate the
 * hardware rejected would advertise a lie to every new client. */
TEST set_fps_no_publish_on_hal_failure(void)
{
	setup();
	rec.return_val = -1;
	call("{\"cmd\":\"set-fps\",\"channel\":0,\"value\":60}");
	ASSERT_EQ(25, (int)st.streams[0].enc_cfg.fps_num);
	ASSERT_EQ_FMT(0, rec.publish_count, "%d");
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  A snapshot channel persists into the section it is read from
 * ══════════════════════════════════════════════════════════════════
 *
 * Stream 2 is a JPEG channel carrying stream0's section, which is what
 * rvd_pipeline gives it -- a snapshot channel is built from its parent
 * video stream and configured out of that stream's section, under
 * jpeg_-prefixed keys. It shares the section but not the keys, so each
 * command either writes the jpeg_ key or writes nothing:
 *
 *   command on channel 2      HAL   [stream0] afterwards
 *   ----------------------    ---   -------------------------------
 *   set-jpeg-quality 60       yes   jpeg_quality = 60
 *   set-fps 5                 yes   jpeg_fps = 5, fps untouched
 *   set-bitrate 4000000       yes   nothing
 *   set-gop 10                yes   nothing
 *   set-qp-bounds 10 40       yes   nothing
 *   set-rc-mode cbr           yes   nothing
 *
 * The last four are the rate-control keys, which have no snapshot
 * counterpart: writing the parent's plain key would retune the video
 * stream at the next boot from a command that never mentioned it, so
 * the change applies to the running encoder and stops there. Every one
 * of those keys is still written for the video streams, which the
 * mutation legs above pin.
 */

TEST jpeg_quality_persists_under_the_parent_section(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-jpeg-quality\",\"channel\":2,\"value\":60}");
	ASSERT_EQ(60, st.streams[2].enc_cfg.init_qp);
	ASSERT_EQ(60, rss_config_get_int(st.cfg, "stream0", "jpeg_quality", 0));
	teardown();
	PASS();
}

TEST jpeg_fps_persists_under_the_jpeg_key(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-fps\",\"channel\":2,\"value\":5}");
	/* The encoder was asked, on the JPEG channel's own hw channel... */
	ASSERT_EQ_FMT(2, rec.last_chn, "%d");
	ASSERT_EQ_FMT(5u, rec.set_fps_num, "%u");
	/* ...and the rate was written where the snapshot reads it from. */
	ASSERT_EQ(5, rss_config_get_int(st.cfg, "stream0", "jpeg_fps", 0));
	/* The parent's own rate is not what was changed. */
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "fps", 0));
	teardown();
	PASS();
}

/* The rate-control keys reach the encoder and are not written down:
 * [stream0] bitrate/gop/min_qp/max_qp/rc_mode belong to the video
 * stream, and a snapshot command must not redefine them. */
TEST jpeg_rate_control_applies_without_persisting(void)
{
	setup();
	rec.return_val = 0;

	call("{\"cmd\":\"set-bitrate\",\"channel\":2,\"value\":4000000}");
	ASSERT_EQ_FMT(4000000u, rec.set_bitrate, "%u");
	ASSERT_EQ(4000000, (int)st.streams[2].enc_cfg.bitrate);
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "bitrate", 0));

	call("{\"cmd\":\"set-gop\",\"channel\":2,\"value\":10}");
	ASSERT_EQ_FMT(10u, rec.set_gop, "%u");
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "gop", 0));

	call("{\"cmd\":\"set-qp-bounds\",\"channel\":2,\"min\":10,\"max\":40}");
	ASSERT_EQ_FMT(10, rec.set_min_qp, "%d");
	ASSERT_EQ_FMT(40, rec.set_max_qp, "%d");
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "min_qp", 0));
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "max_qp", 0));

	call("{\"cmd\":\"set-rc-mode\",\"channel\":2,\"mode\":\"cbr\"}");
	ASSERT_EQ(RSS_RC_CBR, rec.set_rc_mode);
	ASSERT_STR_EQ("", rss_config_get_str(st.cfg, "stream0", "rc_mode", ""));

	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  set-sensor-fps: transient whole-pipeline rate override
 * ══════════════════════════════════════════════════════════════════ */

static void sensor_fps_setup(void)
{
	setup();
	st.streams[0].enabled = true;
	st.streams[1].enabled = true;
	st.streams[2].enabled = true; /* jpeg — must be skipped */
	st.sensor_base_fps_num = 25;
	st.sensor_base_fps_den = 1;
}

/* Sensor drops below both streams: each follows, GOP holds its seconds
 * (stream1: 30 frames @ 15fps = 2s -> 24 frames @ 12fps), and neither
 * enc_cfg nor the config learns anything -- the override is transient. */
TEST sensor_fps_applies_min_rule_and_rescales_gop(void)
{
	sensor_fps_setup();
	call("{\"cmd\":\"set-sensor-fps\",\"value\":12}");
	ASSERT(strstr(resp, "\"status\":\"ok\"") != NULL);
	/* last enc calls were stream1 (chn 3): jpeg was skipped */
	ASSERT_EQ_FMT(3, rec.last_chn, "%d");
	ASSERT_EQ(12, (int)rec.set_fps_num);
	ASSERT_EQ(1, (int)rec.set_fps_den);
	ASSERT_EQ(24, (int)rec.set_gop);
	ASSERT_EQ(12, (int)st.streams[0].active_fps_num);
	ASSERT_EQ(12, (int)st.streams[1].active_fps_num);
	/* configured truth untouched, nothing dirty */
	ASSERT_EQ(25, (int)st.streams[0].enc_cfg.fps_num);
	ASSERT_EQ(15, (int)st.streams[1].enc_cfg.fps_num);
	ASSERT_EQ(50, (int)st.streams[0].enc_cfg.gop_length);
	ASSERT(!rss_config_has_dirty(st.cfg));
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "fps", 0));
	/* both video streams republished their ring headers */
	ASSERT_EQ_FMT(2, rec.publish_count, "%d");
	teardown();
	PASS();
}

/* A substream configured slower than the sensor keeps its own rate. */
TEST sensor_fps_decimated_substream_keeps_rate(void)
{
	sensor_fps_setup();
	call("{\"cmd\":\"set-sensor-fps\",\"value\":20}");
	ASSERT(strstr(resp, "\"status\":\"ok\"") != NULL);
	ASSERT_EQ(20, (int)st.streams[0].active_fps_num);
	/* stream1 not limited: override cleared, its own 15/30 re-applied */
	ASSERT_EQ(0, (int)st.streams[1].active_fps_num);
	ASSERT_EQ(15, (int)rec.set_fps_num);
	ASSERT_EQ(30, (int)rec.set_gop);
	teardown();
	PASS();
}

/* value 0 = restore the boot base exactly; every stream lands back on
 * its configured numbers and the overrides clear. */
TEST sensor_fps_zero_restores_base(void)
{
	sensor_fps_setup();
	call("{\"cmd\":\"set-sensor-fps\",\"value\":12}");
	ASSERT_EQ(12, (int)st.streams[0].active_fps_num);
	call("{\"cmd\":\"set-sensor-fps\",\"value\":0}");
	ASSERT(strstr(resp, "\"status\":\"ok\"") != NULL);
	ASSERT(strstr(resp, "\"fps_num\":25") != NULL);
	ASSERT_EQ(0, (int)st.streams[0].active_fps_num);
	ASSERT_EQ(0, (int)st.streams[1].active_fps_num);
	ASSERT_EQ(30, (int)rec.set_gop); /* stream1 gop restored */
	teardown();
	PASS();
}

/* No baseline (backend can't report) -> restore is refused, loudly. */
TEST sensor_fps_zero_without_base_errors(void)
{
	sensor_fps_setup();
	st.sensor_base_fps_num = 0;
	st.sensor_base_fps_den = 0;
	call("{\"cmd\":\"set-sensor-fps\",\"value\":0}");
	ASSERT(strstr(resp, "\"error\"") != NULL);
	ASSERT_EQ_FMT(0, rec.call_count, "%d");
	teardown();
	PASS();
}

/* A driver that rejects the rate aborts the whole change: no encoder
 * calls, no override marks, no republish -- nothing half-applied. */
TEST sensor_fps_sensor_reject_aborts_everything(void)
{
	sensor_fps_setup();
	setenv("RSS_MOCK_SENSOR_FPS_SET", "error", 1);
	call("{\"cmd\":\"set-sensor-fps\",\"value\":12}");
	unsetenv("RSS_MOCK_SENSOR_FPS_SET");
	ASSERT(strstr(resp, "\"error\"") != NULL);
	ASSERT_EQ_FMT(0, rec.call_count, "%d");
	ASSERT_EQ(0, (int)st.streams[0].active_fps_num);
	ASSERT_EQ_FMT(0, rec.publish_count, "%d");
	teardown();
	PASS();
}

/* An explicit user rate on a stream supersedes the transient override. */
TEST set_fps_clears_active_override(void)
{
	sensor_fps_setup();
	call("{\"cmd\":\"set-sensor-fps\",\"value\":12}");
	ASSERT_EQ(12, (int)st.streams[0].active_fps_num);
	call("{\"cmd\":\"set-fps\",\"channel\":0,\"value\":30}");
	ASSERT_EQ(0, (int)st.streams[0].active_fps_num);
	ASSERT_EQ(30, (int)st.streams[0].enc_cfg.fps_num);
	teardown();
	PASS();
}

/* get-sensor-fps reports the live rate beside the boot base. */
TEST get_sensor_fps_reports_live_and_base(void)
{
	sensor_fps_setup();
	setenv("RSS_MOCK_SENSOR_FPS_ACTUAL", "12", 1);
	call("{\"cmd\":\"get-sensor-fps\"}");
	unsetenv("RSS_MOCK_SENSOR_FPS_ACTUAL");
	ASSERT(strstr(resp, "\"fps_num\":12") != NULL);
	ASSERT(strstr(resp, "\"base_fps_num\":25") != NULL);
	teardown();
	PASS();
}

TEST set_qp_bounds_atomic_update(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":5,\"max\":48}");
	ASSERT_EQ(5, st.streams[0].enc_cfg.min_qp);
	ASSERT_EQ(48, st.streams[0].enc_cfg.max_qp);
	teardown();
	PASS();
}

TEST set_qp_bounds_neither_updated_on_failure(void)
{
	setup();
	rec.return_val = -1;
	call("{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":1,\"max\":51}");
	/* Both must remain at original values */
	ASSERT_EQ(15, st.streams[0].enc_cfg.min_qp);
	ASSERT_EQ(45, st.streams[0].enc_cfg.max_qp);
	teardown();
	PASS();
}

TEST set_rc_mode_stores_enum_not_string(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"smart\"}");
	ASSERT_EQ(RSS_RC_SMART, st.streams[0].enc_cfg.rc_mode);
	teardown();
	PASS();
}

TEST set_rc_mode_persists_string(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"capped_vbr\"}");
	char buf[32] = "";
	const char *v = rss_config_get_str(st.cfg, "stream0", "rc_mode", "");
	ASSERT_STR_EQ("capped_vbr", v);
	(void)buf;
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  HW channel mapping: streams[ch].chn passed, not logical index
 * ══════════════════════════════════════════════════════════════════ */

TEST set_bitrate_passes_hw_channel(void)
{
	setup();
	rec.return_val = 0;
	/* Stream 1 has chn=3, not 1 */
	call("{\"cmd\":\"set-bitrate\",\"channel\":1,\"value\":1000000}");
	ASSERT_EQ(3, rec.last_chn);
	teardown();
	PASS();
}

TEST set_gop_passes_hw_channel(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-gop\",\"channel\":1,\"value\":60}");
	ASSERT_EQ(3, rec.last_chn);
	teardown();
	PASS();
}

TEST set_rc_mode_passes_hw_channel_and_bitrate(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-rc-mode\",\"channel\":1,\"mode\":\"cbr\",\"bitrate\":800000}");
	ASSERT_EQ(3, rec.last_chn);
	ASSERT_EQ(800000, (int)rec.set_rc_bitrate);
	ASSERT_EQ(RSS_RC_CBR, rec.set_rc_mode);
	teardown();
	PASS();
}

TEST set_rc_mode_uses_current_bitrate_when_not_specified(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-rc-mode\",\"channel\":1,\"mode\":\"vbr\"}");
	/* Should use streams[1].enc_cfg.bitrate = 500000 */
	ASSERT_EQ(500000, (int)rec.set_rc_bitrate);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Multi-stream isolation
 * ══════════════════════════════════════════════════════════════════ */

TEST set_bitrate_ch0_doesnt_affect_ch1(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":9000000}");
	ASSERT_EQ(9000000, (int)st.streams[0].enc_cfg.bitrate);
	ASSERT_EQ(500000, (int)st.streams[1].enc_cfg.bitrate);
	teardown();
	PASS();
}

TEST config_written_to_correct_section(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-bitrate\",\"channel\":1,\"value\":777000}");
	/* Must write to "stream1", not "stream0" */
	ASSERT_EQ(0, rss_config_get_int(st.cfg, "stream0", "bitrate", 0));
	ASSERT_EQ(777000, rss_config_get_int(st.cfg, "stream1", "bitrate", 0));
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Table-driven enc-set/enc-get: type dispatch + roundtrip
 * ══════════════════════════════════════════════════════════════════ */

TEST enc_set_int_value_reaches_hal(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"gop_mode\",\"value\":2}");
	ASSERT_EQ(2, rec.set_int_val);
	ASSERT(strstr(resp, "\"ok\"") != NULL);
	teardown();
	PASS();
}

TEST enc_set_u32_value_reaches_hal(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"rc_options\",\"value\":42}");
	ASSERT_EQ(42, (int)rec.set_u32_val);
	teardown();
	PASS();
}

TEST enc_set_bool_value_reaches_hal(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"color2grey\",\"value\":1}");
	ASSERT_EQ(true, rec.set_bool_val);
	teardown();
	PASS();
}

TEST enc_get_int_roundtrip(void)
{
	setup();
	rec.return_val = 0;
	rec.stored_gop_mode = 0;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"gop_mode\",\"value\":2}");
	call("{\"cmd\":\"enc-get\",\"channel\":0,\"param\":\"gop_mode\"}");
	ASSERT(strstr(resp, "\"value\":2") != NULL);
	teardown();
	PASS();
}

TEST enc_get_bool_roundtrip(void)
{
	setup();
	rec.return_val = 0;
	rec.stored_color2grey = false;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"color2grey\",\"value\":1}");
	call("{\"cmd\":\"enc-get\",\"channel\":0,\"param\":\"color2grey\"}");
	ASSERT(strstr(resp, "\"value\":true") != NULL);
	teardown();
	PASS();
}

TEST enc_set_null_fn_ptr_returns_not_supported(void)
{
	setup();
	ops.enc_set_gop_mode = NULL;
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"gop_mode\",\"value\":1}");
	ASSERT(strstr(resp, "not supported") != NULL);
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

TEST enc_get_set_only_param_returns_no_getter(void)
{
	setup();
	call("{\"cmd\":\"enc-get\",\"channel\":0,\"param\":\"qp\"}");
	ASSERT(strstr(resp, "no getter") != NULL);
	teardown();
	PASS();
}

TEST enc_set_unknown_param(void)
{
	setup();
	call("{\"cmd\":\"enc-set\",\"channel\":0,\"param\":\"bogus\",\"value\":1}");
	ASSERT(strstr(resp, "unknown param") != NULL);
	teardown();
	PASS();
}

TEST enc_list_has_all_params_with_types(void)
{
	setup();
	call("{\"cmd\":\"enc-list\"}");
	/* Verify the 3 type strings appear (proves type field is populated) */
	ASSERT(strstr(resp, "\"type\":\"int\"") != NULL);
	ASSERT(strstr(resp, "\"type\":\"uint\"") != NULL);
	ASSERT(strstr(resp, "\"type\":\"bool\"") != NULL);
	/* Verify set/get booleans present */
	ASSERT(strstr(resp, "\"set\":true") != NULL);
	ASSERT(strstr(resp, "\"get\":true") != NULL);
	ASSERT(strstr(resp, "\"get\":false") != NULL); /* set-only params */
	teardown();
	PASS();
}

TEST enc_list_with_channel_includes_values(void)
{
	setup();
	rec.stored_gop_mode = 7;
	rec.stored_color2grey = true;
	call("{\"cmd\":\"enc-list\",\"channel\":0}");
	/* Params with getters should have "value" populated from HAL */
	ASSERT(strstr(resp, "\"value\":7") != NULL);
	ASSERT(strstr(resp, "\"value\":true") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  WB partial merge: set-wb reads current, merges, writes back
 * ══════════════════════════════════════════════════════════════════ */

TEST set_wb_mode_only_preserves_gains(void)
{
	setup();
	wb_state.r_gain = 300;
	wb_state.b_gain = 200;
	rec.return_val = 0;
	call("{\"cmd\":\"set-wb\",\"mode\":\"daylight\"}");
	ASSERT_EQ(RSS_WB_DAYLIGHT, wb_state.mode);
	ASSERT_EQ(300, wb_state.r_gain);
	ASSERT_EQ(200, wb_state.b_gain);
	teardown();
	PASS();
}

TEST set_wb_gain_only_preserves_mode(void)
{
	setup();
	wb_state.mode = RSS_WB_MANUAL;
	rec.return_val = 0;
	call("{\"cmd\":\"set-wb\",\"r_gain\":400}");
	ASSERT_EQ(RSS_WB_MANUAL, wb_state.mode);
	ASSERT_EQ(400, wb_state.r_gain);
	ASSERT_EQ(256, wb_state.b_gain); /* unchanged */
	teardown();
	PASS();
}

TEST set_wb_carries_the_pair_and_a_green(void)
{
	setup();
	wb_state.mode = RSS_WB_MANUAL;
	rec.return_val = 0;
	/*
	 * The vendor AWB gain is a red/blue pair measured against green, so
	 * white balance has no green to carry. The T41 used to route manual
	 * WB through the RGB channel offsets instead, which is a different
	 * control on a different scale and took a green it was never given.
	 */
	call("{\"cmd\":\"set-wb\",\"mode\":\"manual\",\"r_gain\":400,\"b_gain\":200}");
	ASSERT_EQ(400, wb_state.r_gain);
	ASSERT_EQ(200, wb_state.b_gain);
	ASSERT(strstr(resp, "\"r_gain\":400") != NULL);
	ASSERT(strstr(resp, "\"b_gain\":200") != NULL);
	ASSERT(strstr(resp, "\"g_gain\"") != NULL);
	teardown();
	PASS();
}

TEST set_rgb_coefft_keeps_the_channels_it_is_not_given(void)
{
	setup();
	ops.isp_get_awb_rgb_coefft = rec_isp_get_rgb_coefft;
	ops.isp_set_awb_rgb_coefft = rec_isp_set_rgb_coefft;
	coefft_state[0] = 1025;
	coefft_state[1] = 1017;
	coefft_state[2] = 1015;
	call("{\"cmd\":\"set-rgb-coefft\",\"r_coefft\":256,\"b_coefft\":256}");
	ASSERT_EQm("red set", 256, coefft_state[0]);
	ASSERT_EQm("green untouched", 1017, coefft_state[1]);
	ASSERT_EQm("blue set", 256, coefft_state[2]);
	teardown();
	PASS();
}

TEST get_rgb_coefft_answers_notsup_without_the_op(void)
{
	setup();
	/* The base mock has no coefficient getter, as every platform but the
	 * T41 has none either: the verb must say so, not answer zeros. */
	call("{\"cmd\":\"get-rgb-coefft\"}");
	ASSERT(strstr(resp, "not supported") != NULL);
	teardown();
	PASS();
}

TEST get_rgb_coefft_reports_the_coefficients(void)
{
	setup();
	ops.isp_get_awb_rgb_coefft = rec_isp_get_rgb_coefft;
	coefft_state[0] = 1024;
	coefft_state[1] = 512;
	coefft_state[2] = 768;
	call("{\"cmd\":\"get-rgb-coefft\"}");
	ASSERT(strstr(resp, "\"r_coefft\":1024") != NULL);
	ASSERT(strstr(resp, "\"g_coefft\":512") != NULL);
	ASSERT(strstr(resp, "\"b_coefft\":768") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  osd-show records intent, not just current visibility
 * ══════════════════════════════════════════════════════════════════ */

TEST osd_hide_marks_the_region_as_wanted_hidden(void)
{
	setup();
	test_region = (rvd_osd_region_t){.active = true, .hal_handle = 1, .shown = true};
	call("{\"cmd\":\"osd-show\",\"stream\":0,\"region\":\"logo\",\"show\":0}");
	ASSERT_EQm("no longer shown", false, test_region.shown);
	/*
	 * Without this the OSD check re-shows any region that is not shown as
	 * soon as its producer pushes a frame, so an image element came back
	 * on the next update while a text one stayed hidden only because rod
	 * stops rendering it.
	 */
	ASSERT_EQm("hide was deliberate", true, test_region.want_hidden);
	teardown();
	PASS();
}

TEST osd_show_clears_the_wanted_hidden_mark(void)
{
	setup();
	test_region = (rvd_osd_region_t){
		.active = true, .hal_handle = 1, .shown = false, .want_hidden = true};
	call("{\"cmd\":\"osd-show\",\"stream\":0,\"region\":\"logo\",\"show\":1}");
	ASSERT_EQm("shown again", true, test_region.shown);
	ASSERT_EQm("no longer held hidden", false, test_region.want_hidden);
	teardown();
	PASS();
}

TEST osd_show_on_an_unknown_region_says_so(void)
{
	setup();
	call("{\"cmd\":\"osd-show\",\"stream\":0,\"region\":\"nosuch\",\"show\":0}");
	ASSERT(strstr(resp, "region not active") != NULL);
	teardown();
	PASS();
}

TEST get_wb_returns_current_state(void)
{
	setup();
	wb_state.mode = RSS_WB_CLOUDY;
	wb_state.r_gain = 111;
	wb_state.g_gain = 222;
	wb_state.b_gain = 333;
	call("{\"cmd\":\"get-wb\"}");
	ASSERT(strstr(resp, "\"mode\":\"cloudy\"") != NULL);
	ASSERT(strstr(resp, "\"r_gain\":111") != NULL);
	ASSERT(strstr(resp, "\"b_gain\":333") != NULL);
	teardown();
	PASS();
}

/* A HAL without white balance: get-wb says so instead of "ok" with zeros */
TEST get_wb_without_a_hal_op_is_not_supported(void)
{
	setup();
	ops.isp_get_wb = NULL;
	call("{\"cmd\":\"get-wb\"}");
	ASSERT(strstr(resp, "\"status\":\"error\"") != NULL);
	ASSERT(strstr(resp, "not supported") != NULL);
	ASSERT(strstr(resp, "\"r_gain\"") == NULL);
	teardown();
	PASS();
}

static int fail_isp_get_wb(void *ctx, rss_wb_config_t *wb)
{
	(void)ctx;
	(void)wb;
	return -1;
}

/* A HAL whose read fails: an error, not a made-up state */
TEST get_wb_hal_failure_is_an_error(void)
{
	setup();
	ops.isp_get_wb = fail_isp_get_wb;
	call("{\"cmd\":\"get-wb\"}");
	ASSERT(strstr(resp, "get-wb failed") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ISP set→get roundtrip through ctrl handler
 * ══════════════════════════════════════════════════════════════════ */

/* "auto" reaches the HAL as RSS_ISP_AUTO where the knob has an auto mode */
TEST isp_knob_auto_with_caps(void)
{
	setup();
	rec.caps_mode = 1;
	ops.isp_get_knob_caps = rec_isp_get_knob_caps;
	call("{\"cmd\":\"set-brightness\",\"value\":\"auto\"}");
	ASSERT(rss_ctrl_resp_is_ok(resp));
	ASSERT_EQ(RSS_ISP_AUTO, rec.set_brightness);
	teardown();
	PASS();
}

/* ...and is refused, with the HAL untouched, where it has none */
TEST isp_knob_auto_refused_without_auto_mode(void)
{
	setup();
	rec.caps_mode = 2;
	ops.isp_get_knob_caps = rec_isp_get_knob_caps;
	call("{\"cmd\":\"set-brightness\",\"value\":\"auto\"}");
	ASSERT_FALSE(rss_ctrl_resp_is_ok(resp));
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

/* ...or where the HAL publishes no caps: its setters would take the
 * sentinel for a number */
TEST isp_knob_auto_refused_without_caps(void)
{
	setup();
	call("{\"cmd\":\"set-brightness\",\"value\":\"auto\"}");
	ASSERT_FALSE(rss_ctrl_resp_is_ok(resp));
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

/* A word other than auto is not a value */
TEST isp_knob_rejects_other_words(void)
{
	setup();
	rec.caps_mode = 1;
	ops.isp_get_knob_caps = rec_isp_get_knob_caps;
	call("{\"cmd\":\"set-brightness\",\"value\":\"bright\"}");
	ASSERT_FALSE(rss_ctrl_resp_is_ok(resp));
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

/* A number at or past INT_MIN is RSS_ISP_AUTO once parsed: refused, so the
 * sentinel cannot reach a HAL without the caps check */
TEST isp_knob_refuses_a_number_at_int_min(void)
{
	setup();
	call("{\"cmd\":\"set-brightness\",\"value\":-99999999999}");
	ASSERT_FALSE(rss_ctrl_resp_is_ok(resp));
	ASSERT(strstr(resp, "out of range") != NULL);
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

/* A knob in auto reads back as the neutral, named in "auto"; caps give the
 * range in the knob's own units */
TEST isp_get_reports_auto_and_caps(void)
{
	setup();
	rec.caps_mode = 1;
	rec.brightness_stored = RSS_ISP_AUTO;
	ops.isp_get_knob_caps = rec_isp_get_knob_caps;
	call("{\"cmd\":\"get-isp\"}");
	ASSERT(strstr(resp, "\"brightness\":50") != NULL);
	ASSERT(strstr(resp, "\"auto\":[\"brightness\"]") != NULL);
	ASSERT(strstr(resp, "\"caps\":{\"brightness\":{\"min\":0,\"max\":100,\"neutral\":50,"
			    "\"auto\":true,\"enabled\":true,\"overridden\":false}}") != NULL);
	teardown();
	PASS();
}

/* A knob the tuning overrides says so in its caps, for a client to show as
 * not applied */
TEST isp_get_reports_an_overridden_knob(void)
{
	setup();
	rec.caps_mode = 2;
	rec.brightness_stored = 60;
	ops.isp_get_knob_caps = rec_isp_get_knob_caps;
	call("{\"cmd\":\"get-isp\"}");
	ASSERT(strstr(resp, "\"brightness\":60") != NULL);
	ASSERT(strstr(resp, "\"overridden\":true") != NULL);
	teardown();
	PASS();
}

/* A number in the knob's own units round-trips as it did */
TEST isp_get_without_caps_has_empty_lists(void)
{
	setup();
	rec.brightness_stored = 140;
	call("{\"cmd\":\"get-isp\"}");
	ASSERT(strstr(resp, "\"brightness\":140") != NULL);
	ASSERT(strstr(resp, "\"auto\":[]") != NULL);
	ASSERT(strstr(resp, "\"caps\":{}") != NULL);
	teardown();
	PASS();
}

TEST isp_brightness_roundtrip(void)
{
	setup();
	rec.return_val = 0;
	call("{\"cmd\":\"set-brightness\",\"value\":200}");
	ASSERT(strstr(resp, "\"ok\"") != NULL);
	ASSERT_EQ(200, rec.set_brightness);

	call("{\"cmd\":\"get-isp\"}");
	ASSERT(strstr(resp, "\"brightness\":200") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Running mode: a switch the HAL reports as failed is an error
 * ══════════════════════════════════════════════════════════════════ */

TEST mode_hal_failure_is_error(void)
{
	setup();
	rec.mode_set_ret = -5;
	call("{\"cmd\":\"set-running-mode\",\"value\":\"night\"}");
	ASSERT_FALSE(rss_ctrl_resp_is_ok(resp));
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Channel validation
 * ══════════════════════════════════════════════════════════════════ */

TEST reject_negative_channel(void)
{
	setup();
	int len = call("{\"cmd\":\"set-bitrate\",\"channel\":-1,\"value\":1000}");
	ASSERT(len > 0);
	ASSERT(strstr(resp, "\"error\"") != NULL);
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

TEST reject_out_of_range_channel(void)
{
	setup();
	int len = call("{\"cmd\":\"set-bitrate\",\"channel\":99,\"value\":1000}");
	ASSERT(len > 0);
	ASSERT(strstr(resp, "\"error\"") != NULL);
	ASSERT_EQ(0, rec.call_count);
	teardown();
	PASS();
}

TEST reject_jpeg_channel_for_pipeline_cmd(void)
{
	setup();
	/* Stream 2 is JPEG — pipeline cmds should reject it */
	int len = call("{\"cmd\":\"stream-restart\",\"channel\":2}");
	ASSERT(len > 0);
	ASSERT(strstr(resp, "\"error\"") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Privacy toggle semantics
 * ══════════════════════════════════════════════════════════════════ */

TEST privacy_on_sets_all_streams(void)
{
	setup();
	call("{\"cmd\":\"privacy\",\"value\":\"on\"}");
	ASSERT(st.privacy[0] == true);
	ASSERT(st.privacy[1] == true);
	teardown();
	PASS();
}

TEST privacy_toggle_flips_current(void)
{
	setup();
	st.privacy[0] = false;
	call("{\"cmd\":\"privacy\",\"channel\":0}");
	ASSERT(st.privacy[0] == true);
	/* Toggle again */
	call("{\"cmd\":\"privacy\",\"channel\":0}");
	ASSERT(st.privacy[0] == false);
	teardown();
	PASS();
}

TEST privacy_per_channel_doesnt_affect_other(void)
{
	setup();
	call("{\"cmd\":\"privacy\",\"channel\":0,\"value\":\"on\"}");
	ASSERT(st.privacy[0] == true);
	ASSERT(st.privacy[1] == false);
	teardown();
	PASS();
}

TEST privacy_response_excludes_jpeg(void)
{
	setup();
	call("{\"cmd\":\"privacy\",\"value\":\"off\"}");
	/* 3 streams, but stream 2 is JPEG — response array should have 2 entries */
	/* Count "off" occurrences in privacy array */
	int count = 0;
	const char *p = resp;
	while ((p = strstr(p, "\"off\"")) != NULL) {
		count++;
		p++;
	}
	ASSERT_EQ(2, count);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  IVS gating: commands require ivs_active
 * ══════════════════════════════════════════════════════════════════ */

TEST ivs_detections_blocked_when_inactive(void)
{
	setup();
	atomic_store(&st.ivs_active, false);
	call("{\"cmd\":\"ivs-detections\"}");
	ASSERT(strstr(resp, "ivs not active") != NULL);
	teardown();
	PASS();
}

/* rmd's tracker reads the frame the boxes are in and when they were made. */
TEST ivs_detections_report_frame_and_time(void)
{
	setup();
	atomic_store(&st.ivs_active, true);
	st.ivs_w = 640;
	st.ivs_h = 360;
	memset(&st.ivs_detections, 0, sizeof(st.ivs_detections));
	st.ivs_detections.count = 1;
	st.ivs_detections.timestamp = 123456789;
	st.ivs_detections.detections[0].box.p0_x = 10;
	st.ivs_detections.detections[0].box.p1_x = 50;
	st.ivs_detections.detections[0].class_id = 2;
	call("{\"cmd\":\"ivs-detections\"}");
	ASSERT(strstr(resp, "\"width\":640") != NULL);
	ASSERT(strstr(resp, "\"height\":360") != NULL);
	ASSERT(strstr(resp, "\"timestamp\":123456789") != NULL);
	ASSERT(strstr(resp, "\"x1\":50") != NULL);
	ASSERT(strstr(resp, "\"class\":2") != NULL);
	atomic_store(&st.ivs_active, false);
	teardown();
	PASS();
}

TEST ivs_set_sensitivity_blocked_when_inactive(void)
{
	setup();
	atomic_store(&st.ivs_active, false);
	call("{\"cmd\":\"ivs-set-sensitivity\",\"value\":50}");
	ASSERT(strstr(resp, "\"error\"") != NULL);
	teardown();
	PASS();
}

TEST ivs_status_works_regardless_of_active(void)
{
	setup();
	atomic_store(&st.ivs_active, false);
	atomic_store(&st.ivs_motion, true);
	call("{\"cmd\":\"ivs-status\"}");
	ASSERT(strstr(resp, "\"ok\"") != NULL);
	ASSERT(strstr(resp, "\"active\":false") != NULL);
	ASSERT(strstr(resp, "\"motion\":true") != NULL);
	teardown();
	PASS();
}

/* A vendor IVS channel keeps the frame size it was created with: a live
 * resize of the stream it watches is refused and nothing is changed. */
TEST set_resolution_refused_under_vendor_ivs(void)
{
	setup();
	st.ivs_fs_chn = st.streams[1].fs_chn;
	atomic_store(&st.ivs_active, true);
	st.ivs_algo_handle = (void *)&st; /* any non-NULL: never dereferenced here */
	uint32_t w = st.streams[1].enc_cfg.width, h = st.streams[1].enc_cfg.height;
	uint32_t fw = st.streams[1].fs_cfg.width;
	call("{\"cmd\":\"set-resolution\",\"channel\":1,\"width\":1280,\"height\":720}");
	ASSERT(strstr(resp, "\"error\"") != NULL);
	ASSERT(strstr(resp, "motion detection uses this stream") != NULL);
	ASSERT_EQ(w, st.streams[1].enc_cfg.width);
	ASSERT_EQ(h, st.streams[1].enc_cfg.height);
	ASSERT_EQ(fw, st.streams[1].fs_cfg.width);
	ASSERT(atomic_load(&st.ivs_active));
	st.ivs_algo_handle = NULL;
	teardown();
	PASS();
}

/* After stream-stop the vendor object still exists with its old size even
 * though ivs_active is false: still refused. */
TEST set_resolution_refused_with_vendor_object_while_inactive(void)
{
	setup();
	st.ivs_fs_chn = st.streams[1].fs_chn;
	atomic_store(&st.ivs_active, false);
	st.jzdl_handle = (void *)&st;
	call("{\"cmd\":\"set-resolution\",\"channel\":1,\"width\":1280,\"height\":720}");
	ASSERT(strstr(resp, "motion detection uses this stream") != NULL);
	st.jzdl_handle = NULL;
	teardown();
	PASS();
}

/* A start that failed leaves ivs_active set but no object: nothing to
 * protect, so not refused. */
TEST set_resolution_not_refused_when_vendor_start_failed(void)
{
	setup();
	st.ivs_fs_chn = st.streams[1].fs_chn;
	atomic_store(&st.ivs_active, true);
	call("{\"cmd\":\"set-resolution\",\"channel\":1,\"width\":1280,\"height\":720}");
	ASSERT(strstr(resp, "motion detection uses this stream") == NULL);
	teardown();
	PASS();
}

/* Motion on another stream does not block resizing this one. */
TEST set_resolution_other_stream_not_refused(void)
{
	setup();
	st.ivs_fs_chn = st.streams[1].fs_chn;
	atomic_store(&st.ivs_active, true);
	st.ivs_algo_handle = (void *)&st;
	call("{\"cmd\":\"set-resolution\",\"channel\":0,\"width\":1280,\"height\":720}");
	ASSERT(strstr(resp, "motion detection uses this stream") == NULL);
	st.ivs_algo_handle = NULL;
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Values no stream can run with: refused before the HAL sees them,
 *  and neither the state nor the config keeps them
 * ══════════════════════════════════════════════════════════════════ */

static int rec_enc_set_qp_bounds_per_frame(void *ctx, int chn, int min_i, int max_i, int min_p,
					   int max_p)
{
	(void)ctx;
	(void)min_i;
	(void)max_i;
	rec.last_chn = chn;
	rec.set_min_qp = min_p;
	rec.set_max_qp = max_p;
	rec.call_count++;
	return rec.return_val;
}

TEST impossible_encoder_values_are_refused(void)
{
	static const char *const bad[] = {
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":-1}",
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":0}",
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":999}",
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":300000001}",
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":99999999999}",
		"{\"cmd\":\"set-gop\",\"channel\":0,\"value\":-1}",
		"{\"cmd\":\"set-gop\",\"channel\":0,\"value\":65536}",
		"{\"cmd\":\"set-fps\",\"channel\":0,\"value\":-1}",
		"{\"cmd\":\"set-fps\",\"channel\":0,\"value\":0}",
		"{\"cmd\":\"set-fps\",\"channel\":0,\"value\":121}",
		"{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":45,\"max\":20}",
		"{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":-1,\"max\":-1}",
		"{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":20,\"max\":52}",
		"{\"cmd\":\"set-qp-bounds-per-frame\",\"channel\":0,\"min_i\":45,"
		"\"max_i\":20,\"min_p\":20,\"max_p\":45}",
		"{\"cmd\":\"set-qp-bounds-per-frame\",\"channel\":0,\"min_i\":20,"
		"\"max_i\":45,\"min_p\":-1,\"max_p\":45}",
		"{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"nonsense\"}",
		"{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"vbr\",\"bitrate\":-1}",
		"{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"vbr\",\"bitrate\":999}",
	};

	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		setup();
		ops.enc_set_qp_bounds_per_frame = rec_enc_set_qp_bounds_per_frame;
		call(bad[i]);
		ASSERTm(bad[i], strstr(resp, "\"error\"") != NULL);
		ASSERT_EQm(bad[i], 0, rec.call_count);
		ASSERT_EQm(bad[i], 0, rec.publish_count);
		ASSERT_EQm(bad[i], 2000000, (int)st.streams[0].enc_cfg.bitrate);
		ASSERT_EQm(bad[i], 50, (int)st.streams[0].enc_cfg.gop_length);
		ASSERT_EQm(bad[i], 25, (int)st.streams[0].enc_cfg.fps_num);
		ASSERT_EQm(bad[i], 15, st.streams[0].enc_cfg.min_qp);
		ASSERT_EQm(bad[i], 45, st.streams[0].enc_cfg.max_qp);
		ASSERT_EQm(bad[i], RSS_RC_CBR, st.streams[0].enc_cfg.rc_mode);
		ASSERTm(bad[i], !rss_config_has_dirty(st.cfg));
		teardown();
	}
	PASS();
}

/* The ends of each range are values like any other. */
TEST encoder_values_at_the_limits_are_taken(void)
{
	static const char *const good[] = {
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":1000}",
		"{\"cmd\":\"set-bitrate\",\"channel\":0,\"value\":300000000}",
		"{\"cmd\":\"set-gop\",\"channel\":0,\"value\":0}",
		"{\"cmd\":\"set-gop\",\"channel\":0,\"value\":65535}",
		"{\"cmd\":\"set-fps\",\"channel\":0,\"value\":1}",
		"{\"cmd\":\"set-fps\",\"channel\":0,\"value\":120}",
		"{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":0,\"max\":51}",
		"{\"cmd\":\"set-qp-bounds\",\"channel\":0,\"min\":40,\"max\":40}",
		"{\"cmd\":\"set-qp-bounds-per-frame\",\"channel\":0,\"min_i\":0,"
		"\"max_i\":51,\"min_p\":30,\"max_p\":30}",
		"{\"cmd\":\"set-qp-bounds-per-frame\",\"channel\":0,\"min_i\":-1,"
		"\"max_i\":-1,\"min_p\":20,\"max_p\":45}",
		"{\"cmd\":\"set-rc-mode\",\"channel\":0,\"mode\":\"VBR\",\"bitrate\":1000}",
	};

	for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
		setup();
		ops.enc_set_qp_bounds_per_frame = rec_enc_set_qp_bounds_per_frame;
		call(good[i]);
		ASSERTm(good[i], strstr(resp, "\"status\":\"ok\"") != NULL);
		ASSERT_EQm(good[i], 1, rec.call_count);
		teardown();
	}
	PASS();
}

/* 0 is how a client with no rate of its own sends the third argument. */
TEST set_rc_mode_bitrate_0_keeps_the_streams_own(void)
{
	setup();
	call("{\"cmd\":\"set-rc-mode\",\"channel\":1,\"mode\":\"cbr\",\"bitrate\":0}");
	ASSERT(strstr(resp, "\"status\":\"ok\"") != NULL);
	ASSERT_EQ(500000, (int)rec.set_rc_bitrate);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Dispatch / error paths
 * ══════════════════════════════════════════════════════════════════ */

TEST unknown_command_returns_error(void)
{
	setup();
	call("{\"cmd\":\"not-a-command\"}");
	ASSERT(strstr(resp, "unknown command") != NULL);
	teardown();
	PASS();
}

TEST missing_cmd_field_returns_error(void)
{
	setup();
	call("{\"value\":42}");
	ASSERT(strstr(resp, "missing cmd") != NULL);
	teardown();
	PASS();
}

TEST get_enc_caps_null_get_caps_returns_error(void)
{
	setup();
	ops.get_caps = NULL;
	call("{\"cmd\":\"get-enc-caps\"}");
	ASSERT(strstr(resp, "caps not available") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  get-qp-bounds reads from enc_cfg, not HAL
 * ══════════════════════════════════════════════════════════════════ */

TEST get_qp_bounds_reads_enc_cfg(void)
{
	setup();
	st.streams[0].enc_cfg.min_qp = 7;
	st.streams[0].enc_cfg.max_qp = 42;
	call("{\"cmd\":\"get-qp-bounds\",\"channel\":0}");
	ASSERT(strstr(resp, "\"min_qp\":7") != NULL);
	ASSERT(strstr(resp, "\"max_qp\":42") != NULL);
	teardown();
	PASS();
}

TEST get_rc_mode_reads_enc_cfg(void)
{
	setup();
	st.streams[0].enc_cfg.rc_mode = RSS_RC_SMART;
	call("{\"cmd\":\"get-rc-mode\",\"channel\":0}");
	ASSERT(strstr(resp, "\"rc_mode\":\"smart\"") != NULL);
	ASSERT(strstr(resp, "\"rc_mode_id\":3") != NULL);
	teardown();
	PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Suite
 * ══════════════════════════════════════════════════════════════════ */

SUITE(ctrl_suite)
{
	/* State mutation on success vs failure */
	RUN_TEST(set_bitrate_updates_state_on_success);
	RUN_TEST(set_bitrate_no_state_change_on_hal_failure);
	RUN_TEST(set_gop_no_state_change_on_hal_failure);
	RUN_TEST(sparse_backend_slot_answers_notsup);
	RUN_TEST(set_fps_updates_state_on_success);
	RUN_TEST(set_fps_resets_a_fractional_den);
	RUN_TEST(set_fps_publishes_the_channel_it_changed);
	RUN_TEST(set_fps_no_publish_on_hal_failure);
	RUN_TEST(jpeg_quality_persists_under_the_parent_section);
	RUN_TEST(jpeg_fps_persists_under_the_jpeg_key);
	RUN_TEST(jpeg_rate_control_applies_without_persisting);
	RUN_TEST(sensor_fps_applies_min_rule_and_rescales_gop);
	RUN_TEST(sensor_fps_decimated_substream_keeps_rate);
	RUN_TEST(sensor_fps_zero_restores_base);
	RUN_TEST(sensor_fps_zero_without_base_errors);
	RUN_TEST(sensor_fps_sensor_reject_aborts_everything);
	RUN_TEST(set_fps_clears_active_override);
	RUN_TEST(get_sensor_fps_reports_live_and_base);
	RUN_TEST(set_qp_bounds_atomic_update);
	RUN_TEST(set_qp_bounds_neither_updated_on_failure);
	RUN_TEST(set_rc_mode_stores_enum_not_string);
	RUN_TEST(set_rc_mode_persists_string);

	/* HW channel mapping */
	RUN_TEST(set_bitrate_passes_hw_channel);
	RUN_TEST(set_gop_passes_hw_channel);
	RUN_TEST(set_rc_mode_passes_hw_channel_and_bitrate);
	RUN_TEST(set_rc_mode_uses_current_bitrate_when_not_specified);

	/* Multi-stream isolation */
	RUN_TEST(set_bitrate_ch0_doesnt_affect_ch1);
	RUN_TEST(config_written_to_correct_section);

	/* Table-driven enc-set/get */
	RUN_TEST(enc_set_int_value_reaches_hal);
	RUN_TEST(enc_set_u32_value_reaches_hal);
	RUN_TEST(enc_set_bool_value_reaches_hal);
	RUN_TEST(enc_get_int_roundtrip);
	RUN_TEST(enc_get_bool_roundtrip);
	RUN_TEST(enc_set_null_fn_ptr_returns_not_supported);
	RUN_TEST(enc_get_set_only_param_returns_no_getter);
	RUN_TEST(enc_set_unknown_param);
	RUN_TEST(enc_list_has_all_params_with_types);
	RUN_TEST(enc_list_with_channel_includes_values);

	/* WB partial merge */
	RUN_TEST(set_wb_mode_only_preserves_gains);
	RUN_TEST(set_wb_gain_only_preserves_mode);
	RUN_TEST(set_wb_carries_the_pair_and_a_green);
	RUN_TEST(set_rgb_coefft_keeps_the_channels_it_is_not_given);
	RUN_TEST(get_rgb_coefft_answers_notsup_without_the_op);
	RUN_TEST(get_rgb_coefft_reports_the_coefficients);
	RUN_TEST(get_wb_returns_current_state);
	RUN_TEST(get_wb_without_a_hal_op_is_not_supported);
	RUN_TEST(get_wb_hal_failure_is_an_error);

	/* osd-show intent */
	RUN_TEST(osd_hide_marks_the_region_as_wanted_hidden);
	RUN_TEST(osd_show_clears_the_wanted_hidden_mark);
	RUN_TEST(osd_show_on_an_unknown_region_says_so);

	/* ISP roundtrip */
	RUN_TEST(isp_brightness_roundtrip);
	RUN_TEST(isp_knob_auto_with_caps);
	RUN_TEST(isp_knob_auto_refused_without_auto_mode);
	RUN_TEST(isp_knob_auto_refused_without_caps);
	RUN_TEST(isp_knob_rejects_other_words);
	RUN_TEST(isp_knob_refuses_a_number_at_int_min);
	RUN_TEST(isp_get_reports_auto_and_caps);
	RUN_TEST(isp_get_reports_an_overridden_knob);
	RUN_TEST(isp_get_without_caps_has_empty_lists);
	RUN_TEST(mode_hal_failure_is_error);

	/* Channel validation */
	RUN_TEST(reject_negative_channel);
	RUN_TEST(reject_out_of_range_channel);
	RUN_TEST(reject_jpeg_channel_for_pipeline_cmd);

	/* Privacy */
	RUN_TEST(privacy_on_sets_all_streams);
	RUN_TEST(privacy_toggle_flips_current);
	RUN_TEST(privacy_per_channel_doesnt_affect_other);
	RUN_TEST(privacy_response_excludes_jpeg);

	/* IVS gating */
	RUN_TEST(ivs_detections_blocked_when_inactive);
	RUN_TEST(ivs_detections_report_frame_and_time);
	RUN_TEST(ivs_set_sensitivity_blocked_when_inactive);
	RUN_TEST(ivs_status_works_regardless_of_active);
	RUN_TEST(impossible_encoder_values_are_refused);
	RUN_TEST(encoder_values_at_the_limits_are_taken);
	RUN_TEST(set_rc_mode_bitrate_0_keeps_the_streams_own);
	RUN_TEST(set_resolution_refused_under_vendor_ivs);
	RUN_TEST(set_resolution_refused_with_vendor_object_while_inactive);
	RUN_TEST(set_resolution_not_refused_when_vendor_start_failed);
	RUN_TEST(set_resolution_other_stream_not_refused);

	/* Dispatch / error */
	RUN_TEST(unknown_command_returns_error);
	RUN_TEST(missing_cmd_field_returns_error);
	RUN_TEST(get_enc_caps_null_get_caps_returns_error);

	/* Getters read from correct source */
	RUN_TEST(get_qp_bounds_reads_enc_cfg);
	RUN_TEST(get_rc_mode_reads_enc_cfg);
}
