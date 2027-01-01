/*
 * rsr_main.c — Raptor SRT Listener
 *
 * Reads H.264/H.265 video + audio from SHM rings, muxes into
 * MPEG-TS, and serves to SRT clients. Supports multiple clients
 * on different streams simultaneously via SRT STREAMID.
 */

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inttypes.h>
#include <poll.h>
#include <arpa/inet.h>

#include "rsr.h"

const char *const rsr_ring_names[RSR_MAX_STREAMS] = {"main",   "sub",	  "s1_main",
						     "s1_sub", "s2_main", "s2_sub"};

/* ── Stream management ── */

rsr_stream_t *rsr_stream_get_or_open(rsr_state_t *st, const char *name)
{
	/* Find existing active stream */
	for (int i = 0; i < RSR_MAX_STREAMS; i++) {
		if (st->streams[i].active && strcmp(st->streams[i].name, name) == 0)
			return &st->streams[i];
	}

	/* Validate ring name */
	int idx = -1;

	for (int i = 0; i < RSR_MAX_STREAMS; i++) {
		if (strcmp(rsr_ring_names[i], name) == 0) {
			idx = i;
			break;
		}
	}
	if (idx < 0)
		return NULL;

	/* Find the slot of a stream that lost its ring and still has its
	 * clients, or else an empty one */
	rsr_stream_t *s = NULL;

	for (int i = 0; i < RSR_MAX_STREAMS; i++) {
		if (st->streams[i].active)
			continue;
		if (st->streams[i].client_count <= 0) {
			if (!s)
				s = &st->streams[i];
		} else if (strcmp(st->streams[i].name, name) == 0) {
			s = &st->streams[i];
			break;
		}
	}
	if (!s)
		return NULL;

	/* Open ring */
	rss_ring_t *ring = rss_ring_open(name);

	if (!ring) {
		RSS_DEBUG("ring '%s' not available", name);
		return NULL;
	}
	rss_ring_check_version(ring, name);

	/* RCD sets it with the first keyframe only. Before that the codec reads
	 * as H.264. */
	rss_stream_info_t info;

	if (rss_ring_get_stream_info(ring, &info) != 0 || info.width == 0) {
		RSS_DEBUG("ring '%s' has no stream info yet", name);
		rss_ring_close(ring);
		return NULL;
	}

	const rss_ring_header_t *hdr = rss_ring_get_header(ring);

	/* The program table of a client names the codec: those who had another
	 * one come again. The last to go leaves a slot that is not active. */
	if (s->client_count > 0 && s->codec != hdr->codec) {
		RSS_INFO("stream '%s' has another codec, disconnecting", name);
		for (int i = st->client_count - 1; i >= 0; i--) {
			if (st->clients[i].stream == s)
				rsr_remove_client(st, i);
		}
	}
	if (s->client_count <= 0)
		s->lost = false;

	s->ring = ring;
	s->name = rsr_ring_names[idx];
	/* After the newest frame, which may be from long before */
	s->read_seq = hdr->write_seq + 1;
	s->idle_count = 0;
	s->opens++;
	s->codec = hdr->codec;
	s->width = hdr->width;
	s->height = hdr->height;
	s->active = true;

	rss_ring_acquire(ring);
	rss_ring_request_idr(ring);

	/* Ensure frame buffer is big enough for this ring */
	uint32_t mfs = rss_ring_max_frame_size(ring);

	if (mfs > st->frame_buf_size) {
		uint8_t *nb = realloc(st->frame_buf, mfs);

		if (!nb) {
			rss_ring_release(ring);
			rss_ring_close(ring);
			s->active = false;
			return NULL;
		}
		st->frame_buf = nb;
		st->frame_buf_size = mfs;

		/* TS buffer needs ~(mfs/184 + 2) * 188 */
		uint32_t ts_need = ((mfs / 184) + 4) * 188;

		if (ts_need > st->ts_buf_size) {
			uint8_t *tb = realloc(st->ts_buf, ts_need);

			if (!tb) {
				rss_ring_release(ring);
				rss_ring_close(ring);
				s->active = false;
				return NULL;
			}
			st->ts_buf = tb;
			st->ts_buf_size = ts_need;
		}
	}

	if (!s->lost)
		RSS_INFO("stream '%s' opened: %s %ux%u", name, s->codec == 1 ? "H.265" : "H.264",
			 s->width, s->height);

	return s;
}

void rsr_stream_release(rsr_state_t *st, rsr_stream_t *s)
{
	(void)st;

	if (!s->active)
		return;

	RSS_INFO("stream '%s' closed (no clients)", s->name);
	rss_ring_release(s->ring);
	rss_ring_close(s->ring);
	s->ring = NULL;
	s->active = false;
}

/* When a frame was captured, on the clock of @now_us (rss_timestamp_us). The
 * producer maps its own clock to the wall clock. Without that, or if the wall
 * clock was set back or far ahead since, the frame counts as new. */
static int64_t rsr_capture_us(rss_ring_t *ring, int64_t timestamp, int64_t now_us)
{
	int64_t offset;
	uint8_t status;

	if (rss_ring_get_utc(ring, &offset, &status) != 0)
		return now_us;
	int64_t age = rss_wallclock_us() - (timestamp + offset);

	return age > 0 && age < 10000000 ? now_us - age : now_us;
}

/* Close the ring of a stream that has clients. The main loop opens it again. */
static void rsr_stream_lose(rsr_stream_t *s, const char *why)
{
	if (!s->lost)
		RSS_WARN("stream '%s': ring %s, reopening", s->name, why);
	s->lost = true;
	rss_ring_release(s->ring);
	rss_ring_close(s->ring);
	s->ring = NULL;
	s->active = false;
	s->idle_count = 0;
}

/* Past the end a live ring has no frame (-EAGAIN). Only one that was recreated
 * since this handle was opened overflows there: then it does so for good. */
static bool rsr_ring_recreated(rss_ring_t *ring)
{
	uint64_t past = UINT64_MAX;
	const uint8_t *data;
	uint32_t length;

	return rss_ring_peek(ring, &past, &data, &length, NULL) == RSS_EOVERFLOW;
}

/* ── Audio codec to TS stream type ── */

static uint8_t audio_codec_to_ts(uint32_t codec)
{
	switch (codec) {
	case 97:
		return RSS_TS_STREAM_AAC;
	case 111:
		return RSS_TS_STREAM_OPUS;
	case 0:
	case 8:
	case 11:
		RSS_WARN("audio codec %u not supported in MPEG-TS, use aac or opus", codec);
		return RSS_TS_STREAM_NONE;
	default:
		return RSS_TS_STREAM_NONE;
	}
}

/* ── Control socket handler ── */

static int rsr_ctrl_handler(const char *cmd_json, char *resp_buf, int resp_buf_size, void *userdata)
{
	rsr_state_t *st = userdata;

	int common =
		rss_ctrl_handle_common(cmd_json, resp_buf, resp_buf_size, st->cfg, st->config_path);

	if (common >= 0)
		return common;

	char cmd[64];

	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "missing cmd");

	if (strcmp(cmd, "status") == 0) {
		cJSON *r = cJSON_CreateObject();

		if (!r)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "alloc");

		cJSON_AddNumberToObject(r, "port", st->port);
		cJSON_AddNumberToObject(r, "clients", st->client_count);
		cJSON_AddNumberToObject(r, "max_clients", st->max_clients);
		cJSON_AddNumberToObject(r, "latency_ms", st->latency_ms);
		cJSON_AddBoolToObject(r, "encrypted", st->passphrase[0] != '\0');
		cJSON_AddNumberToObject(r, "total_frames", (double)st->total_frames);
		cJSON_AddNumberToObject(r, "total_bytes", (double)st->total_bytes);

		int active_streams = 0;

		for (int i = 0; i < RSR_MAX_STREAMS; i++) {
			if (st->streams[i].active)
				active_streams++;
		}
		cJSON_AddNumberToObject(r, "active_streams", active_streams);

		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "clients") == 0) {
		cJSON *r = cJSON_CreateObject();

		if (!r)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "alloc");

		cJSON *arr = cJSON_AddArrayToObject(r, "clients");

		for (int i = 0; i < st->client_count; i++) {
			rsr_client_t *c = &st->clients[i];
			cJSON *obj = cJSON_CreateObject();

			if (!obj)
				continue;

			char addr_str[64];

			rsr_client_addr_str(&c->addr, addr_str, sizeof(addr_str));

			cJSON_AddStringToObject(obj, "addr", addr_str);
			cJSON_AddStringToObject(obj, "stream", c->stream ? c->stream->name : "?");
			cJSON_AddNumberToObject(obj, "frames", (double)c->frames_sent);
			cJSON_AddNumberToObject(obj, "bytes", (double)c->bytes_sent);

			if (c->connect_time_us > 0) {
				int64_t up = (rss_timestamp_us() - c->connect_time_us) / 1000000;

				cJSON_AddNumberToObject(obj, "uptime_sec", (double)up);
			}
			cJSON_AddBoolToObject(obj, "waiting_keyframe", c->waiting_keyframe);
			cJSON_AddItemToArray(arr, obj);
		}

		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown command");
}

/* ── Main loop ── */

/* Derive the audio parameters used by the TS muxer from a ring header.
 * Both the startup attach and the runtime re-attach must set the same
 * fields; keeping this in one place stops the ADTS rate from silently
 * defaulting to 44.1kHz when only one path is updated. */
static void rsr_set_audio_params(rsr_state_t *st, const rss_ring_header_t *ahdr)
{
	st->audio_codec = ahdr->codec;
	st->audio_sample_rate = ahdr->fps_num;
	/* HE-AAC over ADTS uses implicit SBR signaling: the header
	 * declares the core rate and the decoder doubles it on SBR
	 * detection. */
	st->audio_adts_rate =
		(ahdr->profile == 5) ? st->audio_sample_rate / 2 : st->audio_sample_rate;
	st->audio_ts_type = audio_codec_to_ts(ahdr->codec);
	st->audio_read_seq = ahdr->write_seq;
}

static void build_adts_header(uint8_t *buf, uint32_t sample_rate, int frame_len)
{
	static const int sr_table[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
				       22050, 16000, 12000, 11025, 8000,  7350};
	int sr_idx = 4;

	for (int i = 0; i < 13; i++) {
		if (sr_table[i] == (int)sample_rate) {
			sr_idx = i;
			break;
		}
	}

	int total = frame_len + 7;

	if (total > 8191)
		total = 8191;
	buf[0] = 0xFF;
	buf[1] = 0xF1;
	buf[2] = (uint8_t)(((2 - 1) << 6) | (sr_idx << 2));
	buf[3] = (uint8_t)((1 << 6) | ((total >> 11) & 0x03));
	buf[4] = (uint8_t)((total >> 3) & 0xFF);
	buf[5] = (uint8_t)(((total & 0x07) << 5) | 0x1F);
	buf[6] = 0xFC;
}

static void serve_loop(rsr_state_t *st)
{
	uint8_t audio_buf[8192];
	int64_t reopen_us = 0;

	while (rss_running(st->running)) {
		/* Poll SRT for new connections and errors */
		rsr_srt_poll(st);

		/* Handle control socket (non-blocking check) */
		if (st->ctrl) {
			struct pollfd pfd = {.fd = rss_ctrl_get_fd(st->ctrl), .events = POLLIN};

			if (poll(&pfd, 1, 0) > 0)
				rss_ctrl_accept_and_handle(st->ctrl, rsr_ctrl_handler, st);
		}

		/* No clients — idle */
		if (st->client_count == 0) {
			usleep(200000);
			continue;
		}

		/* Reconnect audio ring if needed */
		if (st->audio_enabled && !st->audio_ring) {
			st->audio_ring = rss_ring_open("audio");
			if (st->audio_ring) {
				rss_ring_check_version(st->audio_ring, "audio");
				const rss_ring_header_t *ahdr = rss_ring_get_header(st->audio_ring);
				rsr_set_audio_params(st, ahdr);
				rss_ring_acquire(st->audio_ring);
				RSS_INFO("audio ring attached: codec=%u rate=%u", st->audio_codec,
					 st->audio_sample_rate);
			}
		}

		bool got_frame = false;

		/* Reopen dead streams that still have clients, twice a second at most */
		int64_t loop_us = rss_timestamp_us();
		bool reopen = loop_us >= reopen_us;

		for (int si = 0; reopen && si < RSR_MAX_STREAMS; si++) {
			rsr_stream_t *s = &st->streams[si];

			if (s->active || s->client_count <= 0)
				continue;
			reopen_us = loop_us + 500000;
			if (rsr_stream_get_or_open(st, s->name) && s->client_count <= 0)
				rsr_stream_release(st, s);
		}

		/* Read from each active stream */
		for (int si = 0; si < RSR_MAX_STREAMS; si++) {
			rsr_stream_t *s = &st->streams[si];

			if (!s->active || s->client_count <= 0)
				continue;

			uint32_t length;
			rss_ring_slot_t meta;
			int ret = rss_ring_read(s->ring, &s->read_seq, st->frame_buf,
						st->frame_buf_size, &length, &meta);

			if (ret == -ENOSPC) {
				/* The frame outgrew the buffer sized at ring
				 * open — an encoder restart (set-resolution)
				 * can raise the per-buffer stride mid-life.
				 * The read already advanced past the frame;
				 * grow so it stays a one-frame hiccup. */
				uint8_t *bigger = realloc(st->frame_buf, length);
				if (bigger) {
					RSS_WARN("'%s': frame buffer %u -> %u after "
						 "producer restart",
						 s->name, st->frame_buf_size, length);
					st->frame_buf = bigger;
					st->frame_buf_size = length;
				}
				continue;
			}
			if (ret == RSS_EOVERFLOW) {
				RSS_DEBUG("ring overflow on '%s', requesting IDR", s->name);
				rss_ring_request_idr(s->ring);
				for (int ci = 0; ci < st->client_count; ci++) {
					if (st->clients[ci].stream == s)
						st->clients[ci].waiting_keyframe = true;
				}
				/* Not a lap if RVD was killed and the next one recreated
				 * the ring: then this handle overflows for good. */
				if (rsr_ring_recreated(s->ring))
					rsr_stream_lose(s, "recreated");
				continue;
			}
			if (ret == -EAGAIN) {
				const rss_ring_header_t *hdr = rss_ring_get_header(s->ring);
				uint64_t ws = hdr->write_seq;

				if (ws == s->last_write_seq)
					s->idle_count++;
				else
					s->idle_count = 0;
				s->last_write_seq = ws;

				if (s->idle_count >= 50) {
					for (int ci = 0; ci < st->client_count; ci++) {
						if (st->clients[ci].stream == s)
							st->clients[ci].waiting_keyframe = true;
					}
					rsr_stream_lose(s, "idle");
				}
				continue;
			}
			if (ret != 0)
				continue;

			s->idle_count = 0;
			if (s->lost) {
				s->lost = false;
				RSS_INFO("stream '%s' is back", s->name);
			}
			got_frame = true;
			uint64_t pts = meta.timestamp * 9 / 100;
			uint64_t now_us = rss_timestamp_us();
			uint64_t frame_gap_us = s->prev_frame_us ? now_us - s->prev_frame_us : 0;
			s->prev_frame_us = now_us;
			int64_t captured_us =
				rsr_capture_us(s->ring, meta.timestamp, (int64_t)now_us);

			RSS_TRACE("frame: %s len=%u key=%d pts=%" PRIu64, s->name, length,
				  meta.is_key, pts);

			/* Distribute to clients on this stream */
			for (int ci = st->client_count - 1; ci >= 0; ci--) {
				rsr_client_t *c = &st->clients[ci];

				if (c->stream != s)
					continue;

				if (c->waiting_keyframe) {
					if (!meta.is_key)
						continue;
					c->waiting_keyframe = false;
					/* A new RVD's clock begins anew: go on from the last
					 * time sent, by the time that passed. On the same ring
					 * the clock goes on by itself. */
					if (!c->video_pts_set) {
						c->video_pts_base = pts;
					} else if (c->video_opens != s->opens) {
						int64_t passed = captured_us - c->last_capture_us;
						if (passed < 1000)
							passed = 1000;
						c->video_pts_base = pts - c->last_vpts -
								    (uint64_t)passed * 9 / 100;
					}
					c->video_opens = s->opens;
					c->video_pts_set = true;
					RSS_DEBUG("client %d: keyframe acquired on '%s'", ci,
						  s->name);
				}

				uint64_t vpts = c->video_pts_set ? pts - c->video_pts_base : pts;

				c->last_vpts = vpts;
				c->last_capture_us = captured_us;

				/* PAT/PMT before keyframes, and frequently enough that
				 * a joiner never waits long for the program layout
				 * (DVB TR 101 290 wants tables inside 500ms). PSI can
				 * only ride a frame, so a fixed threshold quantizes to
				 * threshold plus one frame period and grazes that
				 * bound under load; emit when waiting for the next
				 * frame -- predicted by the gap just observed -- would
				 * pass the 450ms budget instead. */
				if (meta.is_key ||
				    now_us - c->last_pat_us + frame_gap_us >= 450000) {
					size_t pat_len = rss_ts_write_pat_pmt(&c->ts, st->ts_buf,
									      st->ts_buf_size);
					if (pat_len > 0) {
						if (rsr_srt_send_to_client(c, st->ts_buf, pat_len) <
						    0) {
							rsr_remove_client(st, ci);
							continue;
						}
						c->last_pat_us = now_us;
					}
				}

				/* Video TS packets (DTS == PTS for I/P-only streams) */
				size_t ts_len = rss_ts_write_video(&c->ts, st->ts_buf,
								   st->ts_buf_size, st->frame_buf,
								   length, vpts, vpts, meta.is_key);
				if (ts_len > 0) {
					if (rsr_srt_send_to_client(c, st->ts_buf, ts_len) < 0) {
						rsr_remove_client(st, ci);
						continue;
					}
				}

				c->frames_sent++;
				st->total_frames++;
				st->total_bytes += ts_len;

				if ((c->frames_sent % 300) == 0)
					RSS_DEBUG("client %d: %" PRIu64 " frames, %" PRIu64
						  " bytes on '%s'",
						  ci, c->frames_sent, c->bytes_sent, s->name);
			}
		}

		/* Read and send audio (shared across all non-waiting clients) */
		if (st->audio_ring) {
			bool audio_got = false;

			for (int burst = 0; burst < 4; burst++) {
				uint32_t alen;
				rss_ring_slot_t ameta;
				int ret =
					rss_ring_read(st->audio_ring, &st->audio_read_seq,
						      audio_buf, sizeof(audio_buf), &alen, &ameta);

				if (ret == RSS_EOVERFLOW) {
					RSS_DEBUG("audio ring overflow, resetting");
					const rss_ring_header_t *ahdr =
						rss_ring_get_header(st->audio_ring);
					st->audio_read_seq = ahdr->write_seq;
					continue;
				}
				if (ret != 0)
					break;

				audio_got = true;
				uint64_t apts = ameta.timestamp * 9 / 100;

				RSS_TRACE("audio: len=%u pts=%" PRIu64, alen, apts);

				/* AAC needs ADTS framing for MPEG-TS */
				uint8_t *adata = audio_buf;
				uint32_t adatalen = alen;
				uint8_t adts_buf[7 + 8192];

				if (st->audio_ts_type == RSS_TS_STREAM_AAC &&
				    alen <= sizeof(audio_buf)) {
					build_adts_header(adts_buf, st->audio_adts_rate, (int)alen);
					memcpy(adts_buf + 7, audio_buf, alen);
					adata = adts_buf;
					adatalen = alen + 7;
				}

				for (int ci = st->client_count - 1; ci >= 0; ci--) {
					rsr_client_t *c = &st->clients[ci];

					if (c->waiting_keyframe)
						continue;

					if (!c->audio_pts_set) {
						c->audio_pts_base = apts;
						c->audio_pts_set = true;
					}
					uint64_t capts = apts - c->audio_pts_base;
					size_t ats_len = rss_ts_write_audio(&c->ts, st->ts_buf,
									    st->ts_buf_size, adata,
									    adatalen, capts);
					if (ats_len > 0) {
						if (rsr_srt_send_to_client(c, st->ts_buf, ats_len) <
						    0) {
							rsr_remove_client(st, ci);
							continue;
						}
					}
					st->total_bytes += ats_len;
				}
			}

			if (!audio_got) {
				const rss_ring_header_t *ahdr = rss_ring_get_header(st->audio_ring);
				uint64_t ws = ahdr->write_seq;

				if (ws == st->audio_last_ws)
					st->audio_idle++;
				else
					st->audio_idle = 0;
				st->audio_last_ws = ws;

				if (st->audio_idle >= 50) {
					RSS_DEBUG("audio ring idle, closing");
					rss_ring_release(st->audio_ring);
					rss_ring_close(st->audio_ring);
					st->audio_ring = NULL;
					st->audio_idle = 0;
				}
			} else {
				st->audio_idle = 0;
			}
		}

		if (!got_frame) {
			/* Wait on first active stream's ring for new data */
			int si = 0;
			while (si < RSR_MAX_STREAMS &&
			       !(st->streams[si].active && st->streams[si].client_count > 0))
				si++;
			if (si < RSR_MAX_STREAMS)
				rss_ring_wait(st->streams[si].ring, 20);
			else
				usleep(20000);
		}
	}
}

/* ── Entry point ── */

int main(int argc, char **argv)
{
	rss_daemon_ctx_t dctx;
	int ret = rss_daemon_init(&dctx, "rsr", argc, argv, NULL);

	if (ret != 0)
		return ret < 0 ? 1 : 0;

	if (!rss_config_get_bool(dctx.cfg, "srt", "enabled", false)) {
		RSS_INFO("SRT listener disabled in config");
		rss_config_free(dctx.cfg);
		rss_daemon_cleanup("rsr");
		return 0;
	}

	rsr_state_t st = {0};

	st.cfg = dctx.cfg;
	st.config_path = dctx.config_path;
	st.running = dctx.running;
	st.listener = SRT_INVALID_SOCK;
	st.srt_eid = -1;

	/* Read config */
	st.port = rss_config_get_int(dctx.cfg, "srt", "port", 9000);
	st.latency_ms = rss_config_get_int(dctx.cfg, "srt", "latency", 120);
	st.max_clients = rss_config_get_int(dctx.cfg, "srt", "max_clients", 4);
	st.audio_enabled = rss_config_get_bool(dctx.cfg, "srt", "audio", true);

	if (st.max_clients > RSR_MAX_CLIENTS)
		st.max_clients = RSR_MAX_CLIENTS;
	if (st.max_clients < 1)
		st.max_clients = 1;

	const char *pp = rss_config_get_str(dctx.cfg, "srt", "passphrase", "");

	rss_strlcpy(st.passphrase, pp, sizeof(st.passphrase));

	st.pbkeylen = rss_config_get_int(dctx.cfg, "srt", "pbkeylen", 16);
	if (st.pbkeylen != 16 && st.pbkeylen != 24 && st.pbkeylen != 32)
		st.pbkeylen = 16;

	st.default_stream_idx = rss_config_get_int(dctx.cfg, "srt", "stream", 0);
	if (st.default_stream_idx < 0 || st.default_stream_idx >= RSR_MAX_STREAMS)
		st.default_stream_idx = 0;

	/* Allocate initial buffers */
	st.frame_buf_size = 256 * 1024;
	st.frame_buf = malloc(st.frame_buf_size);
	st.ts_buf_size = ((st.frame_buf_size / 184) + 4) * 188;
	st.ts_buf = malloc(st.ts_buf_size);

	if (!st.frame_buf || !st.ts_buf) {
		RSS_FATAL("buffer allocation failed");
		goto cleanup;
	}

	/* Start SRT listener */
	if (rsr_srt_init(&st) < 0)
		goto cleanup;

	/* Open default video ring */
	const char *ring_name = rsr_ring_names[st.default_stream_idx];

	for (int attempt = 0; attempt < 30 && *st.running; attempt++) {
		if (rsr_stream_get_or_open(&st, ring_name))
			break;
		if (attempt == 0)
			RSS_WARN("ring '%s' not available, waiting", ring_name);
		sleep(1);
	}

	/* Open audio ring */
	if (st.audio_enabled) {
		st.audio_ring = rss_ring_open("audio");
		if (st.audio_ring) {
			rss_ring_check_version(st.audio_ring, "audio");
			const rss_ring_header_t *ahdr = rss_ring_get_header(st.audio_ring);

			rsr_set_audio_params(&st, ahdr);
			rss_ring_acquire(st.audio_ring);
			RSS_INFO("audio: codec=%u rate=%u ts_type=0x%02x", st.audio_codec,
				 st.audio_sample_rate, st.audio_ts_type);
		} else {
			RSS_WARN("audio ring not available");
		}
	}

	/* Control socket */
	rss_mkdir_p(RSS_RUN_DIR);
	st.ctrl = rss_ctrl_listen(RSS_RUN_DIR "/rsr.sock");
	if (!st.ctrl)
		RSS_WARN("control socket failed (non-fatal)");

	/* Run */
	serve_loop(&st);

	RSS_INFO("rsr shutting down");

cleanup:
	rsr_srt_cleanup(&st);

	if (st.audio_ring) {
		rss_ring_release(st.audio_ring);
		rss_ring_close(st.audio_ring);
	}

	for (int i = 0; i < RSR_MAX_STREAMS; i++) {
		if (st.streams[i].active)
			rsr_stream_release(&st, &st.streams[i]);
	}

	if (st.ctrl)
		rss_ctrl_destroy(st.ctrl);

	free(st.frame_buf);
	free(st.ts_buf);
	rss_config_free(dctx.cfg);
	rss_daemon_cleanup("rsr");

	return 0;
}
