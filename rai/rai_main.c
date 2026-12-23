/*
 * rai_main.c -- Raptor AI daemon: the NN detector next to rvd
 *
 * rvd ([motion] algorithm = ring) publishes the sub stream's NV12 frames on
 * the "nn" ring at detect_interval_ms while a reader holds it. rai holds it,
 * runs the [motion] model through libraptor_hal_nn (ojzdl on the T31, onna on
 * the T41's NNA, the IPU on Infinity6C), decodes the boxes and serves them on
 * rai.sock with rvd's ivs-status / ivs-detections replies. rvd stays a video
 * daemon: the NNA, the core pinning and a model crash stay out of the stream
 * path.
 *
 * Config: [rai] enabled (off by default; S31raptor starts it), and the model
 * keys rvd's yolo mode reads from [motion] (model, num_classes, thresholds,
 * class_thresholds, anchors_8/16/32, preprocess), read through
 * raptor-common's rss_model_keys_load(): a model's own conf (X.conf or
 * X.bin.conf beside model = X.bin) supplies the keys raptor.conf leaves unset
 * or empty. An unknown preprocess stops rai.
 *
 * The model file comes from raptor-common's rss_model_find() (raptor-docs
 * 32-nn-pipeline-design.md, section 5), the same rules as rvd's: a file name
 * alone is /usr/share/models/<name>; a card (/mnt/<device>/models) is
 * searched only with [rai] model_search = card, and a card's model loads only
 * when its SHA-256 is [motion] model_sha256 (model_search = card-any: loaded
 * unchecked, with a warning at every load). No model that may load stops rai.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>

#include <raptor_hal_nn.h>
#include <rss_common.h>
#include <rss_ipc.h>
#include <rss_model_conf.h>
#include <rss_model_find.h>

#include "rai_state.h"

#define RAI_RING "nn" /* rvd's RVD_NN_RING */
/* hal_nn_isp_check while running: an ISP restart we did not see as a ring
 * change must not leave the NN beside an unpinned ISP thread for long */
#define RAI_ISP_CHECK_MS 5000

typedef struct {
	rss_config_t *cfg;
	const char *config_path;
	volatile sig_atomic_t *running;
	rss_model_file_t model;	    /* the model file (rss_model_find): open for every load */
	rss_ivs_jzdl_param_t param; /* [motion] model keys; width/height = the ring's frames */
	rss_model_keys_t keys;	    /* the same keys as read, for the class names */
	const char *label[RSS_IVS_MAX_CLASSES]; /* class names, into keys */
	rai_state_t st;
	rss_ctrl_t *ctrl;
	char backend[16];
	/* the model, set up for one frame size */
	rss_nn_t *nn;
	rss_nn_yolo_t *yolo;
	rss_nn_resize_t *rs;
	int frame_w, frame_h;
	uint8_t *rgb;
} rai_ctx_t;

/* raptor-hal's own messages (model load, head checks) into this daemon's log */
static const rss_log_level_t hal_level_map[] = {
	[0] = RSS_LOG_FATAL, [1] = RSS_LOG_ERROR, [2] = RSS_LOG_WARN,
	[3] = RSS_LOG_INFO,  [4] = RSS_LOG_DEBUG,
};

static void hal_log_bridge(int level, const char *file, int line, const char *fmt, ...)
{
	rss_log_level_t lvl = (level >= 0 && level <= 4) ? hal_level_map[level] : RSS_LOG_DEBUG;
	va_list ap;

	va_start(ap, fmt);
	rss_vlog(lvl, file, line, fmt, ap);
	va_end(ap);
}

/* a pause that ends early when rai is told to stop */
static void nap(rai_ctx_t *ctx, int ms)
{
	for (; ms > 0 && rss_running(ctx->running); ms -= 100)
		usleep(100000);
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* the [motion] model keys through raptor-common's parser (the same one rvd's
 * in-process detector uses); -1 on an unknown preprocess */
static int load_param(rai_ctx_t *ctx)
{
	rss_ivs_jzdl_param_t *p = &ctx->param;
	rss_model_keys_t *mk = &ctx->keys;

	memset(p, 0, sizeof(*p));
	rss_model_close(&ctx->model);
	if (rss_model_find(ctx->cfg, &ctx->model) != 0)
		return -1; /* rss_model_find says why */
	/* the engine opens load (the checked file's descriptor when it was checked); the
	 * conf beside the model is found from its path */
	rss_strlcpy(p->model_path, ctx->model.load, sizeof(p->model_path));
	if (rss_model_keys_load(mk, ctx->cfg, ctx->model.path) != 0)
		return -1;
	_Static_assert(RSS_MODEL_MAX_CLASSES == RSS_IVS_MAX_CLASSES, "class count");
	_Static_assert(sizeof(mk->anchors) == sizeof(p->anchors), "anchor layout");
	p->num_classes = mk->num_classes;
	p->conf_threshold = mk->conf_threshold;
	p->nms_threshold = mk->nms_threshold;
	memcpy(p->class_threshold, mk->class_threshold, sizeof(p->class_threshold));
	memcpy(p->anchors, mk->anchors, sizeof(p->anchors));
	p->preprocess = mk->preprocess == RSS_MODEL_LETTERBOX ? RSS_IVS_PREPROCESS_LETTERBOX
							      : RSS_IVS_PREPROCESS_STRETCH;
	/* ivs-detections labels its boxes as rvd's does ([motion] class_names) */
	for (int i = 0; i < RSS_IVS_MAX_CLASSES; i++)
		ctx->label[i] = rss_model_class_name(mk, i);
	ctx->st.label = ctx->label;
	return 0;
}

static void model_free(rai_ctx_t *ctx)
{
	hal_nn_yolo_free(ctx->yolo);
	hal_nn_resize_free(ctx->rs);
	hal_nn_free(ctx->nn);
	free(ctx->rgb);
	ctx->yolo = NULL;
	ctx->rs = NULL;
	ctx->nn = NULL;
	ctx->rgb = NULL;
	ctx->frame_w = ctx->frame_h = 0;
}

/* the model for w x h frames: loaded once, the resize and decode follow the frame size */
static int model_setup(rai_ctx_t *ctx, int w, int h)
{
	rss_nn_tensor_t in, heads[3];
	rss_ivs_jzdl_param_t p = ctx->param;
	int nheads;

	if (ctx->nn && ctx->frame_w == w && ctx->frame_h == h)
		return 0;
	model_free(ctx);
	ctx->nn = hal_nn_load(p.model_path);
	if (!ctx->nn || hal_nn_inputs(ctx->nn, &in, 1) != 1 || in.dtype != RSS_NN_U8 ||
	    (nheads = hal_nn_outputs(ctx->nn, heads, 3)) < 1 || nheads > 3) {
		RSS_ERROR("cannot load model %s", ctx->model.path);
		model_free(ctx);
		return -1;
	}
	/* strides the config left without anchors: the model's own, if it names them */
	for (int si = 0; si < 3; si++) {
		int set = 0;

		for (int j = 0; j < 6; j++)
			set |= p.anchors[si][j] > 0.0f;
		if (!set)
			hal_nn_anchors(ctx->nn, 8 << si, p.anchors[si]);
	}
	p.width = w;
	p.height = h;
	ctx->yolo = hal_nn_yolo_create(&p, &in, heads, nheads);
	ctx->rs = hal_nn_resize_create(w, h, in.dims[1], in.dims[0]);
	ctx->rgb = malloc(in.bytes);
	if (!ctx->yolo || !ctx->rs || !ctx->rgb) {
		RSS_ERROR("model %s: setup for %dx%d frames failed", ctx->model.path, w, h);
		model_free(ctx);
		return -1;
	}
	ctx->frame_w = w;
	ctx->frame_h = h;
	/* ctrl_handler reads backend under st.lock */
	pthread_mutex_lock(&ctx->st.lock);
	rss_strlcpy(ctx->backend, hal_nn_backend(ctx->nn), sizeof(ctx->backend));
	pthread_mutex_unlock(&ctx->st.lock);
	RSS_INFO("model %s on %s: %dx%d frames -> %dx%d input, %d heads, %d classes",
		 ctx->model.path, ctx->backend, w, h, in.dims[1], in.dims[0], nheads,
		 p.num_classes);
	return 0;
}

/* One frame: resize, run, decode, record. */
static void infer(rai_ctx_t *ctx, const uint8_t *nv12)
{
	rss_ivs_detect_result_t r = {0};
	const void *in[1] = {ctx->rgb}, *out[3];
	double t0 = now_ms();

	if (hal_nn_resize_nv12(ctx->rs, nv12, ctx->rgb) != RSS_OK ||
	    hal_nn_run(ctx->nn, in, out) != RSS_OK ||
	    hal_nn_yolo_decode(ctx->yolo, out, ctx->frame_w, ctx->frame_h, &r) != RSS_OK) {
		RSS_WARN("inference failed");
		return;
	}
	rai_state_update(&ctx->st, &r, rss_timestamp_us(), now_ms() - t0);
	if (r.count > 0)
		RSS_DEBUG("%d detection(s)", r.count);
}

/* The ring's frames until it goes away (rvd restarted or stopped). */
static void read_ring(rai_ctx_t *ctx, rss_ring_t *ring)
{
	rss_stream_info_t info;
	uint64_t read_seq = 0;
	uint8_t *buf;
	uint32_t fsz, idle = 0;
	double last_check;

	if (rss_ring_get_stream_info(ring, &info) != 0 || info.codec != RSS_CODEC_NV12 ||
	    info.width < 2 || info.height < 2 || info.width > 4096 || info.height > 4096) {
		RSS_ERROR("ring %s does not carry NV12 frames (codec %u, %ux%u)", RAI_RING,
			  info.codec, info.width, info.height);
		nap(ctx, 1000);
		return;
	}
	if (model_setup(ctx, (int)info.width, (int)info.height) != 0) {
		nap(ctx, 5000);
		return;
	}
	fsz = info.width * info.height * 3 / 2;
	buf = malloc(fsz);
	if (!buf)
		return;
	/* a new ring means rvd (re)started, and with it the ISP: on the T41 its new
	 * firmware thread goes back to core 0 before any NN work (hal_nn_isp_check) */
	hal_nn_isp_check(ctx->nn);
	rss_ring_acquire(ring); /* rvd publishes only while a reader holds the ring */
	rai_state_set_active(&ctx->st, true, (int)info.width, (int)info.height);
	RSS_INFO("reading %s: NV12 %ux%u", RAI_RING, info.width, info.height);
	last_check = now_ms();

	while (rss_running(ctx->running)) {
		uint32_t len = 0;
		uint64_t pre = read_seq;
		int ret;

		if (rss_ring_wait(ring, 1000) != 0) {
			/* no frame for a second: a replaced ring never publishes again */
			if (++idle >= 5 && rss_ring_stale(ring)) {
				RSS_WARN("ring %s replaced (rvd restarted): reopening", RAI_RING);
				break;
			}
			continue;
		}
		idle = 0;
		ret = rss_ring_read(ring, &read_seq, buf, fsz, &len, NULL);
		if (ret == -EAGAIN)
			continue;
		if (ret == RSS_EOVERFLOW) {
			if (read_seq == pre) { /* a new incarnation of the ring */
				RSS_WARN("ring %s recreated: reopening", RAI_RING);
				break;
			}
			continue; /* skipped to the newest frame */
		}
		if (ret != 0 || len != fsz)
			continue;
		if (now_ms() - last_check >= RAI_ISP_CHECK_MS) {
			hal_nn_isp_check(ctx->nn);
			last_check = now_ms();
		}
		infer(ctx, buf);
	}

	rai_state_set_active(&ctx->st, false, 0, 0);
	rss_ring_release(ring);
	free(buf);
}

static void *infer_thread(void *arg)
{
	rai_ctx_t *ctx = arg;

	while (rss_running(ctx->running)) {
		rss_ring_t *ring = rss_ring_open(RAI_RING);

		if (!ring) {
			nap(ctx, 200); /* rvd not up yet, or not in ring mode */
			continue;
		}
		read_ring(ctx, ring);
		rss_ring_close(ring);
	}
	model_free(ctx);
	return NULL;
}

static int ctrl_handler(const char *cmd_json, char *resp, int resp_size, void *userdata)
{
	rai_ctx_t *ctx = userdata;
	char cmd[64];
	int rc = rss_ctrl_handle_common(cmd_json, resp, resp_size, ctx->cfg, ctx->config_path);

	if (rc >= 0)
		return rc;
	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp, resp_size, "missing cmd");

	if (strcmp(cmd, "ivs-status") == 0)
		return rss_ctrl_resp_json(resp, resp_size,
					  rai_state_status_json(&ctx->st, rss_timestamp_us()));
	if (strcmp(cmd, "ivs-detections") == 0) {
		cJSON *r = rai_state_detections_json(&ctx->st, rss_timestamp_us());

		return r ? rss_ctrl_resp_json(resp, resp_size, r)
			 : rss_ctrl_resp_error(resp, resp_size, "ivs not active");
	}

	/* Default: status */
	cJSON *r = cJSON_CreateObject();
	pthread_mutex_lock(&ctx->st.lock);
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddBoolToObject(r, "active", ctx->st.active);
	cJSON_AddStringToObject(r, "model", ctx->model.path);
	cJSON_AddStringToObject(r, "engine", ctx->backend);
	cJSON_AddNumberToObject(r, "runs", (double)ctx->st.runs);
	cJSON_AddNumberToObject(r, "last_ms", ctx->st.last_ms);
	cJSON_AddNumberToObject(r, "mean_ms", ctx->st.runs ? ctx->st.sum_ms / ctx->st.runs : 0.0);
	pthread_mutex_unlock(&ctx->st.lock);
	return rss_ctrl_resp_json(resp, resp_size, r);
}

int main(int argc, char **argv)
{
	rss_daemon_ctx_t dctx;
	int ret = rss_daemon_init(&dctx, "rai", argc, argv, NULL);

	if (ret != 0)
		return ret < 0 ? 1 : 0;
	rss_hal_set_log_func(hal_log_bridge);

	rai_ctx_t ctx = {0};
	pthread_t tid;
	bool thread = false;
	int epoll_fd = -1, ctrl_fd = -1;
	const char *algo = rss_config_get_str(dctx.cfg, "motion", "algorithm", "move");

	ctx.model.fd = -1;
	rai_state_init(&ctx.st);
	if (!rss_config_get_bool(dctx.cfg, "rai", "enabled", false)) {
		RSS_INFO("rai disabled in config");
		goto cleanup;
	}
	if (strcmp(algo, "ring") != 0)
		RSS_WARN("[motion] algorithm = %s: rvd publishes no frames until it is \"ring\"",
			 algo);

	ctx.cfg = dctx.cfg;
	ctx.config_path = dctx.config_path;
	ctx.running = dctx.running;
	if (load_param(&ctx) != 0)
		goto cleanup; /* the message says which key */

	rss_mkdir_p(RSS_RUN_DIR);
	ctx.ctrl = rss_ctrl_listen(RSS_RUN_DIR "/rai.sock");
	epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx.ctrl && epoll_fd >= 0) {
		ctrl_fd = rss_ctrl_get_fd(ctx.ctrl);
		if (ctrl_fd >= 0) {
			struct epoll_event ev = {.events = EPOLLIN, .data.fd = ctrl_fd};
			if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, ctrl_fd, &ev) < 0)
				RSS_ERROR("epoll_ctl add ctrl_fd: %s", strerror(errno));
		}
	}

	if (pthread_create(&tid, NULL, infer_thread, &ctx) != 0) {
		RSS_ERROR("inference thread: %s", strerror(errno));
		goto cleanup;
	}
	thread = true;
	RSS_INFO("rai running (model %s)", ctx.model.path);

	while (rss_running(ctx.running)) {
		if (epoll_fd >= 0) {
			struct epoll_event events[4];
			int n = epoll_wait(epoll_fd, events, 4, 500);
			for (int i = 0; i < n; i++)
				if (events[i].data.fd == ctrl_fd)
					rss_ctrl_accept_and_handle(ctx.ctrl, ctrl_handler, &ctx);
		} else {
			usleep(500000);
		}
	}

	RSS_INFO("rai shutting down");

cleanup:
	if (thread)
		pthread_join(tid, NULL);
	if (ctx.ctrl)
		rss_ctrl_destroy(ctx.ctrl);
	if (epoll_fd >= 0)
		close(epoll_fd);
	rss_model_close(&ctx.model); /* after the thread: no load can follow */
	rai_state_destroy(&ctx.st);
	rss_config_free(dctx.cfg);
	rss_daemon_cleanup("rai");
	return 0;
}
