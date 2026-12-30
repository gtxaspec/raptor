/*
 * rvd_frame_loop.c -- Per-channel encoder threads
 *
 * Each encoder channel runs in a dedicated thread, as recommended by
 * the Ingenic SDK documentation (T31 Bitrate Control API Reference,
 * Section 10.3b). This prevents one channel's enc_poll from starving
 * the other and eliminates frame drops on dual-stream setups.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/epoll.h>

#include "rvd.h"
#include "rvd_frame_result.h"
#include <rss_vui.h>
#ifdef __mips__
#include <sys/cachectl.h>
#endif

#define RVD_STATS_INTERVAL_US 30000000 /* 30s */
#define RVD_REAP_INTERVAL_US  10000000 /* 10s */
#define RVD_UTC_INTERVAL_US   5000000  /* 5s — UTC mapping refresh */
#define RVD_RECOVER_ERROR_COUNT                                                                    \
	20 /* consecutive poll failures that count                                                 \
	    * as a wedge */
#define RVD_RECOVER_MIN_INTERVAL_US                                                                \
	30000000LL /* wall-clock floor between recoveries of one stream */

/*
 * Publish the media-clock→UTC mapping so consumers can stamp frames
 * with absolute capture time (SEI timecodes). Re-samples the media
 * clock to reject preemption between the two clock reads.
 */
static void publish_utc_mapping(rvd_state_t *st, rss_ring_t *ring)
{
	int64_t media_a = 0, media_b = 0;

	if (RSS_HAL_CALL(st->ops, sys_get_timestamp, st->hal_ctx, &media_a) != RSS_OK)
		return;
	int64_t wall = rss_wallclock_us();
	if (RSS_HAL_CALL(st->ops, sys_get_timestamp, st->hal_ctx, &media_b) != RSS_OK)
		return;
	if (media_b - media_a > 1000)
		return; /* preempted mid-sample, retry next interval */

	uint8_t status = rss_ntp_synced() ? RSS_UTC_STATUS_LOCKED : RSS_UTC_STATUS_UNLOCKED;
	rss_ring_set_utc(ring, wall - (media_a + media_b) / 2, status);
}

/*
 * Determine the primary NAL type for ring metadata.
 */
static uint16_t primary_nal_type(const rss_frame_t *frame)
{
	for (uint32_t i = frame->nal_count; i > 0; i--) {
		rss_nal_type_t t = frame->nals[i - 1].type;
		if (t == RSS_NAL_H264_IDR || t == RSS_NAL_H264_SLICE || t == RSS_NAL_H265_IDR ||
		    t == RSS_NAL_H265_SLICE || t == RSS_NAL_JPEG_FRAME)
			return (uint16_t)t;
	}
	return frame->nal_count > 0 ? (uint16_t)frame->nals[0].type : (uint16_t)RSS_NAL_UNKNOWN;
}

/* ── Per-channel encoder thread ── */

void *rvd_encoder_thread(void *arg)
{
	rvd_enc_thread_arg_t *a = arg;
	rvd_state_t *st = a->st;
	int idx = a->idx;
	rvd_stream_t *s = &st->streams[idx];

	RSS_DEBUG("encoder thread[%d] started (chn=%d %ux%u)", idx, s->chn, s->enc_cfg.width,
		  s->enc_cfg.height);

	uint64_t frame_count = 0;
	int64_t last_pub_warn_us = 0;
	int poll_errors = 0;
	int empty_polls = 0;
	int start_errors = 0;
	int64_t last_stats = rss_timestamp_us();
	int64_t last_reap = last_stats;
	int64_t last_utc = 0; /* 0 = publish on first frame */

	/*
	 * Old-SDK JPEG duty-cycling: a continuously receiving JPEG
	 * channel costs the H.264 streams ~25% encoder throughput
	 * (helix has no JPEG rate control), so receive only around
	 * each configured frame. Skipped at near-continuous rates
	 * where start/stop churn would exceed the savings.
	 */
	const rss_hal_caps_t *caps = st->ops->get_caps ? st->ops->get_caps(st->hal_ctx) : NULL;
	int64_t pulse_interval_us = 0;
	bool pulse =
		s->is_jpeg && s->jpeg_idle && caps && caps->jpeg_pulse && s->enc_cfg.fps_num > 0;
	if (pulse) {
		uint32_t den = (s->enc_cfg.fps_den > 0) ? s->enc_cfg.fps_den : 1;
		pulse_interval_us = 1000000LL * den / s->enc_cfg.fps_num;
		if (pulse_interval_us < 200000)
			pulse = false;
	}
	if (pulse)
		RSS_DEBUG("jpeg chn %d: pulsed receive every %lld ms", s->chn,
			  (long long)(pulse_interval_us / 1000));
	bool had_readers = false; /* pulse pacing applies to held demand only */
	bool lingering = false;	  /* on demand: no readers, encoder kept warm */
	int64_t idle_since_us = 0;
	/* The source frame counter stamped into the ring: the encoder's own
	 * sequence for video channels, so consumers can split source loss
	 * from ring overflow. JPEG channels pass none: pulse and on-demand
	 * duty-cycling skip source frames by design, and a designed gap
	 * must not read as loss. */
	const bool vui_full_range = st->vui_full_range;
	const int vui_matrix = st->vui_matrix;
	bool vui_flip_logged = false;
	bool vui_flip_warned = false;
	bool vui_matrix_logged = false;
	bool vui_matrix_warned = false;

	while (rss_running(st->running) && atomic_load(&st->stream_active[idx])) {
		/* On demand (JPEG, and video streams with on_demand): start/stop
		 * the encoder based on ring consumers */
		if (((s->is_jpeg && s->jpeg_idle) || s->on_demand || (s->no_osd && !s->is_jpeg)) &&
		    s->ring) {
			/* Periodically check for crashed consumers (~10s) */
			int64_t now_reap = rss_timestamp_us();
			if (now_reap - last_reap >= RVD_REAP_INTERVAL_US) {
				RSS_TRACE("jpeg chn %d: reap check (readers=%u pids=[%u,%u,%u,%u])",
					  s->chn, rss_ring_reader_count(s->ring),
					  rss_ring_get_header(s->ring)->reader_pids[0],
					  rss_ring_get_header(s->ring)->reader_pids[1],
					  rss_ring_get_header(s->ring)->reader_pids[2],
					  rss_ring_get_header(s->ring)->reader_pids[3]);
				uint32_t reaped = rss_ring_reap_dead_readers(s->ring);
				if (reaped)
					RSS_WARN("%s chn %d: reaped %u dead reader(s)",
						 s->is_jpeg ? "jpeg" : "video", s->chn, reaped);
				last_reap = now_reap;
			}

			uint32_t demand = rss_ring_reader_count(s->ring);
			if (!s->is_jpeg && !s->on_demand)
				demand = 1; /* always on */
			/* No OSD cover: privacy stops the stream instead, at once */
			bool privacy_stop = s->no_osd && !s->is_jpeg &&
					    __atomic_load_n(&st->privacy[idx], __ATOMIC_RELAXED);
			if (privacy_stop)
				demand = 0;
			if (demand > 0 && lingering) {
				/* A reader came back while the encoder idled on:
				 * it gets a keyframe now, not at the next GOP. */
				RSS_HAL_CALL(st->ops, enc_request_idr, st->hal_ctx, s->chn);
				RSS_DEBUG("video chn %d: reader back within linger", s->chn);
			}
			if (demand > 0)
				lingering = false;
			if (demand == 0 && s->enabled && !privacy_stop && s->linger_ms) {
				int64_t now = rss_timestamp_us();
				if (!lingering) {
					lingering = true;
					idle_since_us = now;
				}
				if (now - idle_since_us < (int64_t)s->linger_ms * 1000)
					demand = 1; /* keep encoding into the ring a while */
			}
			if (demand == 0) {
				lingering = false;
				if (s->enabled) {
					RSS_HAL_CALL(st->ops, enc_stop, st->hal_ctx, s->chn);
					s->enabled = false;
					RSS_DEBUG("%s chn %d: stopped (no consumers)",
						  s->is_jpeg ? "jpeg" : "video", s->chn);
				}
				had_readers = false;
				usleep(100000);
				continue;
			}
			if (!s->enabled) {
				if (pulse) {
					/* Fresh demand (snapshot acquire) gets its frame
					 * immediately; the interval paces held consumers. */
					if (!had_readers)
						s->pulse_next_us = 0;
					int64_t now = rss_timestamp_us();
					if (now < s->pulse_next_us) {
						int64_t wait = s->pulse_next_us - now;
						usleep(wait > 100000 ? 100000 : (useconds_t)wait);
						continue;
					}
				}
				had_readers = true;
				/*
				 * Marking the stream enabled after an enc_start
				 * that failed leaves rvd's view and the
				 * encoder's disagreeing, and the disagreement
				 * surfaces somewhere else entirely: the IDR
				 * check below is the next statement to run, so
				 * the first visible symptom is
				 * MI_ERR_VENC_CHN_NOT_STARTED against a channel
				 * this loop believes it started. Report the
				 * start failure where it happens, and retry.
				 */
				int sret = RSS_HAL_CALL(st->ops, enc_start, st->hal_ctx, s->chn);
				if (sret != RSS_OK) {
					/* Latched: the retry runs at the loop's 100ms
					 * cadence, so warning every pass would put ten
					 * lines a second in the log for as long as the
					 * channel stays broken. Say it once, and again
					 * only after it has worked since. */
					if (++start_errors == 1)
						RSS_WARN("jpeg chn %d: enc_start failed (%d), "
							 "retrying",
							 s->chn, sret);
					usleep(100000);
					continue;
				}
				start_errors = 0;
				s->enabled = true;
				/* A video consumer arriving mid-GOP would otherwise
				 * wait up to a GOP for its first decodable frame. */
				if (!s->is_jpeg)
					RSS_HAL_CALL(st->ops, enc_request_idr, st->hal_ctx, s->chn);
				/* The single-buffer fallback check times "no frames
				 * yet" from here, not from rvd_stream_start: an
				 * on-demand ring may wait hours for its first reader. */
				atomic_store(&s->demand_start_ms,
					     (uint32_t)(rss_timestamp_us() / 1000));
				RSS_DEBUG("%s chn %d: started (%u consumers)",
					  s->is_jpeg ? "jpeg" : "video", s->chn,
					  rss_ring_reader_count(s->ring));
			}
		}

		/*
		 * Check for consumer IDR request (set via ring header flag).
		 *
		 * Not for JPEG: every MJPEG frame is already intra, so there is
		 * no such thing as a keyframe request on that channel. The
		 * consumers' skip and overflow paths raise the flag without
		 * consulting the ring's codec, and this loop is the only place
		 * that acts on it, so one gate here covers every raiser.
		 */
		if (s->ring && rss_ring_check_idr(s->ring) && !s->is_jpeg)
			RSS_HAL_CALL(st->ops, enc_request_idr, st->hal_ctx, s->chn);

		/* Block until encoder has a frame (up to 1 second timeout).
		 * Each thread blocks independently so channels don't starve. */
		int ret = RSS_HAL_CALL(st->ops, enc_poll, st->hal_ctx, s->chn, 1000);
		if (ret != RSS_OK) {
			/* Timeouts are normal (sensor idle, JPEG on-demand stopped).
			 * Log on repeated failures to catch flaky sensor/encoder. */
			if (++poll_errors == 10)
				RSS_WARN("stream%d: enc_poll failing (chn %d, last=%d)", idx,
					 s->chn, ret);
			/*
			 * Video channel, recovery enabled, and enc_poll keeps
			 * erroring: ask the main thread for a channel recreate.
			 *
			 * Timeouts and hard failures arrive here together and
			 * cannot be told apart from inside — enc_poll collapses
			 * both into one negative. In the known wedge the
			 * failures are immediate, so 20 rounds of 1s timeout
			 * put ~20s of honest timeout between the warn and the
			 * recreate; immediate failures trip it fast. The
			 * counter resets on any success, so the idle-timeout
			 * noise of a healthy encoder (on-demand video stops,
			 * sensor idle stretches) never accumulates.
			 */
			if (!s->is_jpeg && st->enc_recovery &&
			    poll_errors >= RVD_RECOVER_ERROR_COUNT) {
				bool expected = false;
				if (atomic_compare_exchange_strong(&st->enc_recovery_pending[idx],
								   &expected, true))
					RSS_WARN("stream%d: encoder wedged (%d consecutive "
						 "poll failures); requesting channel recovery",
						 idx, poll_errors);
			}
			continue;
		}
		poll_errors = 0;

		rss_frame_t frame;
		ret = RSS_HAL_CALL(st->ops, enc_get_frame, st->hal_ctx, s->chn, &frame);
		switch (rvd_frame_result(ret, &empty_polls)) {
		case RVD_FRAME_READY:
			break;
		case RVD_FRAME_NONE:
			continue;
		case RVD_FRAME_STALLED:
			/*
			 * The poll said the encoder was ready every time and it
			 * yielded nothing, so the channel is bound to something
			 * that never produces. Say so, because the silent version
			 * of this state is indistinguishable from an idle
			 * on-demand JPEG channel, which is what makes it
			 * expensive to find.
			 */
			RSS_WARN("stream%d: chn %d ready but yielding no frames -- "
				 "check its source is bound and producing",
				 idx, s->chn);
			continue;
		case RVD_FRAME_FAILED:
			RSS_WARN("stream%d: enc_get_frame failed (chn %d, ret=%d)", idx, s->chn,
				 ret);
			continue;
		}

		/* The ISP feeds the encoder BT.601 full-range YUV, but the
		 * SPS VUI the encoder writes declares limited-range BT.709,
		 * so players rescale 16-235 (clipping both ends) and
		 * reconstruct hues with the wrong matrix. Both fixes are
		 * length-preserving edits of the video_signal_type block --
		 * done here, before publish, so every consumer (and the SDP
		 * parameter caches built from ring frames) sees the
		 * corrected declaration on both ring modes. */
		if ((vui_full_range || vui_matrix >= 0) && !s->is_jpeg && frame.is_key) {
			for (uint32_t n = 0; n < frame.nal_count; n++) {
				rss_nal_type_t t = frame.nals[n].type;
				if (t != RSS_NAL_H264_SPS && t != RSS_NAL_H265_SPS)
					continue;
				bool edited = false;
				if (vui_full_range) {
					int rc = rss_vui_set_full_range(
						(uint8_t *)frame.nals[n].data, frame.nals[n].length,
						t == RSS_NAL_H265_SPS);
					if (rc == 1) {
						edited = true;
						if (!vui_flip_logged) {
							vui_flip_logged = true;
							RSS_INFO("stream%d: declaring full-range "
								 "video in the SPS VUI",
								 idx);
						}
					} else if (rc < 0 && !vui_flip_warned) {
						vui_flip_warned = true;
						RSS_WARN("stream%d: SPS VUI range fix skipped "
							 "(rc=%d)",
							 idx, rc);
					}
				}
				if (vui_matrix >= 0) {
					int rc = rss_vui_set_matrix(
						(uint8_t *)frame.nals[n].data, frame.nals[n].length,
						t == RSS_NAL_H265_SPS, (uint8_t)vui_matrix);
					if (rc == 1) {
						edited = true;
						if (!vui_matrix_logged) {
							vui_matrix_logged = true;
							RSS_INFO("stream%d: declaring matrix %d "
								 "in the SPS VUI",
								 idx, vui_matrix);
						}
					} else if (rc < 0 && !vui_matrix_warned) {
						vui_matrix_warned = true;
						RSS_WARN("stream%d: SPS VUI matrix fix skipped "
							 "(rc=%d)",
							 idx, rc);
					}
				}
				if (edited) {
#ifdef __mips__
					cacheflush((void *)(uintptr_t)frame.nals[n].data,
						   frame.nals[n].length, DCACHE);
#endif
				}
			}
		}

		/* Helix JPEG cold start can hand over a full-length frame whose
		 * tail never landed in memory: plausible Content-Length, no EOI
		 * anywhere in the scan data. Publishing it gives every consumer
		 * an undecodable image, so drop it and leave the encoder
		 * running; the next frame arrives clean immediately. */
		if (s->is_jpeg && frame.nal_count > 0) {
			const rss_nal_unit_t *tail = &frame.nals[frame.nal_count - 1];
			if (tail->length < 2 || tail->data[tail->length - 2] != 0xFF ||
			    tail->data[tail->length - 1] != 0xD9) {
				RSS_DEBUG("jpeg chn %d: dropped EOI-less frame (%u bytes)", s->chn,
					  tail->length);
				RSS_HAL_CALL(st->ops, enc_release_frame, st->hal_ctx, s->chn,
					     &frame);
				continue;
			}
		}

		/* Refmode: publish a reference (offset+length) into the encoder's
		 * DMA output buffer. Assumes all NALs are contiguous starting at
		 * nals[0].data — guaranteed by the Ingenic encoder IP which packs
		 * start codes + data sequentially into a single buffer region. */
		const rss_ring_header_t *rhdr = rss_ring_get_header(s->ring);
		if (rhdr && (rhdr->flags & RSS_RING_FLAG_REFMODE) && frame.nal_count > 0) {
			uintptr_t vaddr = (uintptr_t)frame.nals[0].data;
			uint64_t total_len64 = 0;
			bool contiguous = true;
			for (uint32_t n = 0; n < frame.nal_count; n++) {
				if (n > 0 && (uintptr_t)frame.nals[n].data !=
						     (uintptr_t)frame.nals[n - 1].data +
							     frame.nals[n - 1].length)
					contiguous = false;
				total_len64 += frame.nals[n].length;
			}
			if (!contiguous) {
				RSS_WARN("stream%d: non-contiguous NALs, embedded fallback", idx);
				goto embedded_publish;
			}

			/* Compute base for offset calculation */
			uintptr_t ref_base;
			uint32_t ref_size;
			if (st->refmode_shm) {
				ref_base = (uintptr_t)st->enc_shm_addr[idx];
				ref_size = st->enc_shm_size[idx];
			} else {
				ref_base = st->rmem_virt_base;
				ref_size = st->rmem_size;
			}

			/* Order matters: each check guards the next against underflow.
			 * total_len64 > ref_size prevents ref_size - total_len64 wrap;
			 * vaddr < ref_base prevents vaddr - ref_base wrap. */
			if (!ref_base || total_len64 > ref_size || vaddr < ref_base ||
			    vaddr - ref_base > ref_size - total_len64) {
				int64_t now_us = rss_timestamp_us();
				if (now_us - last_pub_warn_us > 5000000) {
					last_pub_warn_us = now_us;
					RSS_WARN("stream%d: vaddr 0x%lx outside ref region "
						 "[0x%lx..0x%lx], embedded fallback",
						 idx, (unsigned long)vaddr, (unsigned long)ref_base,
						 (unsigned long)(ref_base + ref_size));
				}
				goto embedded_publish;
			}

			uint32_t rmem_off = (uint32_t)(vaddr - ref_base);

			/* Map virAddr to buffer index by tracking unique base
			 * addresses. Stride-based division doesn't work because
			 * the encoder's per-frame offset varies by a few bytes
			 * (IDR vs P-frame packing), causing off-by-one in the
			 * integer division. Instead, compare the upper bits
			 * of the address to identify which buffer region. */
			uint8_t buf_idx = 0;
			uintptr_t vpage = vaddr & ~(uintptr_t)0xFFF;
			for (uint8_t b = 0; b < s->enc_buf_count; b++) {
				if (s->enc_buf_addrs[b] == vpage) {
					buf_idx = b;
					goto found_buf;
				}
			}
			if (s->enc_buf_count < 8) {
				buf_idx = s->enc_buf_count;
				s->enc_buf_addrs[s->enc_buf_count++] = vpage;
			} else {
				RSS_WARN("stream%d: >8 unique encoder buffers, "
					 "refmode buf_idx may alias",
					 idx);
				goto embedded_publish;
			}
		found_buf:

			ret = rss_ring_publish_ref(s->ring, rmem_off, (uint32_t)total_len64,
						   frame.timestamp, primary_nal_type(&frame),
						   frame.is_key ? 1 : 0, buf_idx,
						   s->is_jpeg ? RSS_SRC_SEQ_NONE : frame.seq);
			if (ret != 0) {
				/* A rejected publish is a dropped frame the ring
				 * never saw; if it is a keyframe, every client in
				 * the keyframe hold starves until the next one. */
				if (!s->is_jpeg)
					rss_ring_report_drop(s->ring, frame.seq);
				int64_t now_us = rss_timestamp_us();
				if (now_us - last_pub_warn_us > 5000000) {
					last_pub_warn_us = now_us;
					RSS_WARN("stream%d: publish_ref failed (%d), "
						 "buf_idx=%u key=%d len=%llu",
						 idx, ret, buf_idx, frame.is_key ? 1 : 0,
						 (unsigned long long)total_len64);
				}
			}
		} else {
		embedded_publish:
			/* Embedded mode: copy NALs into ring via scatter-gather */
			rss_iov_t iov[16];
			uint32_t cnt = frame.nal_count;
			if (cnt > 16) {
				RSS_WARN("stream%d: frame has %u NALs, truncating to 16", idx, cnt);
				cnt = 16;
			}
			for (uint32_t n = 0; n < cnt; n++) {
				iov[n].data = frame.nals[n].data;
				iov[n].length = frame.nals[n].length;
			}
			ret = rss_ring_publish_iov(s->ring, iov, cnt, frame.timestamp,
						   primary_nal_type(&frame), frame.is_key ? 1 : 0,
						   s->is_jpeg ? RSS_SRC_SEQ_NONE : frame.seq);
			if (ret != 0) {
				if (!s->is_jpeg)
					rss_ring_report_drop(s->ring, frame.seq);
				int64_t now_us = rss_timestamp_us();
				if (now_us - last_pub_warn_us > 5000000) {
					last_pub_warn_us = now_us;
					RSS_WARN("stream%d: publish_iov failed (%d), key=%d", idx,
						 ret, frame.is_key ? 1 : 0);
				}
			}
		}

		RSS_HAL_CALL(st->ops, enc_release_frame, st->hal_ctx, s->chn, &frame);

		frame_count++;

		int64_t now = rss_timestamp_us();
		if (pulse && s->enabled) {
			/* Frame delivered — stop receiving until the next one is due */
			RSS_HAL_CALL(st->ops, enc_stop, st->hal_ctx, s->chn);
			s->enabled = false;
			s->pulse_next_us = now + pulse_interval_us;
		}
		if (now - last_utc >= RVD_UTC_INTERVAL_US) {
			publish_utc_mapping(st, s->ring);
			last_utc = now;
		}
		if (now - last_stats >= RVD_STATS_INTERVAL_US) {
			RSS_TRACE("stream%d: %llu frames", idx, (unsigned long long)frame_count);
			last_stats = now;
		}
	}

	RSS_INFO("encoder thread[%d] exiting", idx);
	return NULL;
}

/* ── Main frame loop: launches threads, handles control socket ── */

void rvd_frame_loop(rvd_state_t *st, volatile sig_atomic_t *running)
{
	st->running = running;

	/* Start per-channel encoder threads */
	for (int i = 0; i < st->stream_count; i++)
		rvd_stream_start(st, i);
	rvd_extra_attach(st); /* last: every base channel holds its rmem now */
	rvd_apply_flip(st);

	/* OSD update thread */
	pthread_t osd_tid = 0;
	if (st->osd_enabled) {
		pthread_attr_t osd_attr;
		pthread_attr_init(&osd_attr);
		pthread_attr_setstacksize(&osd_attr, 128 * 1024);
		if (pthread_create(&osd_tid, &osd_attr, rvd_osd_thread, st) != 0) {
			RSS_ERROR("OSD thread create failed");
			osd_tid = 0;
		}
		pthread_attr_destroy(&osd_attr);
	}

	/* IVS poll thread */
	if (st->ivs_active) {
		pthread_attr_t ivs_attr;
		pthread_attr_init(&ivs_attr);
		pthread_attr_setstacksize(&ivs_attr, 64 * 1024);
		if (pthread_create(&st->ivs_tid, &ivs_attr, rvd_ivs_thread, st) != 0) {
			RSS_ERROR("IVS thread create failed");
			st->ivs_tid = 0;
			atomic_store(&st->ivs_active, false);
		}
		pthread_attr_destroy(&ivs_attr);
	}

	/* Main thread: handle control socket */
	int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (epoll_fd < 0)
		RSS_ERROR("epoll_create1 failed: %s (ctrl socket disabled)", strerror(errno));
	int ctrl_fd = -1;

	if (st->ctrl && epoll_fd >= 0) {
		ctrl_fd = rss_ctrl_get_fd(st->ctrl);
		if (ctrl_fd >= 0) {
			struct epoll_event ev = {.events = EPOLLIN, .data.fd = ctrl_fd};
			if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, ctrl_fd, &ev) < 0)
				RSS_ERROR("epoll_ctl add ctrl_fd: %s", strerror(errno));
		}
	}

	int64_t last_vbs_check = rss_timestamp_us();

	while (rss_running(running)) {
		/* A stream that never produces a frame is the visible face
		 * of two silent failures: the tx-isp driver refusing the
		 * multi-buffer schedule, and rmem too small for the buffer
		 * pool -- neither returns an error anywhere. Once per
		 * stream, rebuild the channel with a single DMA buffer.
		 * Runs in this thread so it serializes with control-socket
		 * restarts. Explicit nr_vbs in the config is trusted. */
		int64_t vbs_now = rss_timestamp_us();
		/* The single-buffer fallback recreates framesource channels;
		 * a backend without the graph has nothing to recreate. */
		if (vbs_now - last_vbs_check >= 1000000 && st->hal_caps &&
		    st->hal_caps->has_framesource) {
			last_vbs_check = vbs_now;
			for (int i = 0; i < st->stream_count; i++) {
				rvd_stream_t *s = &st->streams[i];
				if (s->is_jpeg || !s->enabled || !s->ring || !s->nr_vbs_auto ||
				    s->vbs_fallback_tried || s->fs_cfg.nr_vbs <= 1)
					continue;
				if (vbs_now - s->started_us < 6000000 && !s->fs_enable_failed)
					continue;
				if (s->on_demand &&
				    (uint32_t)(vbs_now / 1000) - atomic_load(&s->demand_start_ms) <
					    6000)
					continue;
				if (rss_ring_get_header(s->ring)->write_seq != 0)
					continue;
				RSS_WARN("stream%d: no frames %ds after start with nr_vbs=%d; "
					 "rebuilding the channel with a single DMA buffer",
					 i, (int)((vbs_now - s->started_us) / 1000000),
					 s->fs_cfg.nr_vbs);
				s->vbs_fallback_tried = true;
				rvd_stream_restart_vbs_fallback(st, i);
			}
		}

		/*
		 * Wedged-encoder recovery. The encoder threads raise
		 * enc_recovery_pending when enc_poll fails continuously;
		 * recreating the channel is the proven fix (same HAL steps a
		 * stream-restart runs), and this is the only thread that may
		 * run it — it serializes with control-socket restarts the
		 * same way the VBS fallback above does. A stale ring is left
		 * in place: stream-restart never destroys the ring, and rwd
		 * reconnecting to a freshly repopulated one is exactly how
		 * it rides through a manual restart today.
		 */
		if (st->enc_recovery) {
			for (int i = 0; i < st->stream_count; i++) {
				if (!atomic_load(&st->enc_recovery_pending[i]))
					continue;
				atomic_store(&st->enc_recovery_pending[i], false);
				int64_t now_us = rss_timestamp_us();
				/* Backstop against a chattering wedge: one
				 * recreate per floor interval per stream. If
				 * the channel wedges again immediately, the
				 * encoder thread raises the flag again after
				 * its failure count and the next pass of this
				 * loop takes it — no faster than this floor. */
				if (now_us - st->enc_recovery_last_us[i] <
				    RVD_RECOVER_MIN_INTERVAL_US) {
					RSS_TRACE("stream%d: recovery request within "
						  "%ds of the last one; skipping",
						  i, (int)(RVD_RECOVER_MIN_INTERVAL_US / 1000000));
					continue;
				}
				RSS_WARN("stream%d: recovering wedged encoder channel", i);
				st->enc_recovery_last_us[i] = now_us;
				if (rvd_stream_recover(st, i) != 0)
					RSS_ERROR("stream%d: encoder recovery failed", i);
			}
		}

		/* Check control socket */
		if (epoll_fd >= 0) {
			struct epoll_event events[4];
			int n = epoll_wait(epoll_fd, events, 4, 100);
			for (int i = 0; i < n; i++) {
				if (events[i].data.fd == ctrl_fd)
					rss_ctrl_accept_and_handle(st->ctrl, rvd_ctrl_handler, st);
				if (atomic_load(&st->pending_pipeline_reinit)) {
					atomic_store(&st->pending_pipeline_reinit, false);
					/* In-process reinit is unsafe on the old SDK
					 * (System_Exit wedges with bound channels);
					 * re-exec instead — process replacement
					 * releases IMP exactly like the proven
					 * kill-and-restart. */
					RSS_WARN("re-exec for clean pipeline "
						 "(post raw capture)");
					char exe[256];
					ssize_t rl =
						readlink("/proc/self/exe", exe, sizeof(exe) - 1);
					if (rl > 0) {
						exe[rl] = '\0';
						char *av[] = {exe, "-c", (char *)st->config_path,
							      NULL};
						execv(exe, av);
					}
					RSS_ERROR("re-exec failed: %s", strerror(errno));
				}
			}
		} else {
			usleep(100000);
		}
	}

	/* Stop all encoder threads + disable FS + stop enc */
	for (int i = 0; i < st->stream_count; i++)
		rvd_stream_stop(st, i);

	if (osd_tid)
		pthread_join(osd_tid, NULL);

	if (st->ivs_tid) {
		pthread_join(st->ivs_tid, NULL);
		st->ivs_tid = 0;
	}

	if (epoll_fd >= 0)
		close(epoll_fd);
}
