/*
 * rwc_main.c — Raptor Webcam Daemon
 *
 * Ring consumer that reads JPEG or H.264 video frames and raw PCM audio
 * from raptor ring buffers and feeds them to the Linux UVC+UAC gadget,
 * making the camera appear as a USB webcam with microphone.
 *
 * Video: V4L2 UVC gadget interface (bulk endpoint)
 * Audio: /dev/uac_mic char device (isochronous endpoint via kernel)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <glob.h>
#include <limits.h>
#include <sound/asound.h>

#include <rss_ipc.h>
#include <rss_common.h>

#include "rwc.h"

/* --------------------------------------------------------------------------
 * State
 */

typedef struct {
	rss_config_t *cfg;
	const char *config_path;
	volatile sig_atomic_t *running;

	/* UVC device */
	int uvc_fd;
	char uvc_device[64];

	/* V4L2 buffers */
	struct rwc_buffer buffers[RWC_MAX_BUFFERS];
	int buf_count;
	bool streaming;
	int eagain_count;

	/* Negotiated format */
	uint8_t cur_format;
	uint8_t cur_frame;
	uint32_t cur_interval;
	struct uvc_streaming_control probe;
	struct uvc_streaming_control commit;
	uint8_t last_cs;

	/* Video rings — main (1080p) and sub (360p) */
	rss_ring_t *jpeg_ring;
	rss_ring_t *video_ring;
	rss_ring_t *jpeg_sub_ring;
	rss_ring_t *video_sub_ring;
	uint64_t read_seq;
	uint8_t *frame_buf;
	uint32_t frame_buf_size;
	uint32_t max_frame; /* largest frame seen */
	uint32_t dropped;   /* frames larger than a UVC buffer */
	uint32_t sent, overruns, tx_errors;
	bool need_key;	    /* H.264: the chain broke, hold until an IDR */
	int second_key;	    /* frames to go until the second start-up IDR */
	uint32_t free_bufs; /* bitmap of buffers not queued to the driver */
	rss_ring_t *held;   /* the ring we tell rvd we read */

	/* Video ring idle tracking */
	uint64_t jpeg_last_ws;
	uint64_t video_last_ws;
	uint64_t jpeg_sub_last_ws;
	uint64_t video_sub_last_ws;
	int jpeg_idle;
	int video_idle;
	int jpeg_sub_idle;
	int video_sub_idle;

	/* Audio */
	int mic_fd;
	bool mic_pcm;
	rss_ring_t *audio_ring;
	uint64_t audio_seq;
	uint8_t *audio_buf;
	uint32_t audio_buf_size;
	bool audio_enabled;
	uint64_t audio_last_ws;
	int audio_idle;

	/* Control socket */
	rss_ctrl_t *ctrl;
} rwc_state_t;

/*
 * A mainline UVC gadget streams isochronously: a payload is at most what the
 * endpoint moves in one microframe, which configfs reports as
 * streaming_maxpacket. The patched 3.10/4.4 gadgets stream bulk, 64 KiB.
 */
static bool uvc_isoc;

static uint32_t uvc_payload_size(void)
{
	static uint32_t size;
	glob_t g;
	FILE *f;

	if (size)
		return size;
	size = 64 * 1024;
	if (glob("/sys/kernel/config/usb_gadget/*/functions/uvc.*/streaming_maxpacket", 0, NULL,
		 &g))
		return size;
	f = fopen(g.gl_pathv[0], "r");
	if (f) {
		unsigned int mp;

		if (fscanf(f, "%u", &mp) == 1 && mp) {
			size = mp;
			uvc_isoc = true;
		}
		fclose(f);
	}
	globfree(&g);
	return size;
}

static void fill_streaming_control(struct uvc_streaming_control *ctrl, uint8_t format_idx,
				   uint8_t frame_idx, uint32_t interval)
{
	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->bmHint = 1;

	if (format_idx < 1 || format_idx > RWC_NUM_FORMATS)
		format_idx = RWC_FMT_MJPEG;
	ctrl->bFormatIndex = format_idx;

	if (frame_idx < 1 || frame_idx > RWC_NUM_FRAMES)
		frame_idx = RWC_FRAME_1080P;
	ctrl->bFrameIndex = frame_idx;

	/* H.264 frames cannot be left out, the pipe has to take the stream rate */
	if (format_idx == RWC_FMT_H264)
		interval = RWC_INTERVAL_30FPS;
	if (interval <= RWC_INTERVAL_30FPS)
		interval = RWC_INTERVAL_30FPS;
	else if (interval <= RWC_INTERVAL_25FPS)
		interval = RWC_INTERVAL_25FPS;
	else
		interval = RWC_INTERVAL_15FPS;
	ctrl->dwFrameInterval = interval;

	ctrl->dwMaxVideoFrameSize = rwc_frames[frame_idx].max_size;
	ctrl->dwMaxPayloadTransferSize = uvc_payload_size();
	ctrl->bmFramingInfo = 3;
	ctrl->bPreferedVersion = 1;
	ctrl->bMinVersion = 1;
	ctrl->bMaxVersion = 1;
}

static int start_streaming(rwc_state_t *st);
static void queue_placeholder(rwc_state_t *st, int index);
static void stop_streaming(rwc_state_t *st);
static int uvc_open(rwc_state_t *st);

/* --------------------------------------------------------------------------
 * UVC event handlers
 */

static void handle_setup_event(rwc_state_t *st, const struct usb_ctrlrequest *req)
{
	struct uvc_request_data resp;
	struct uvc_streaming_control sc;

	memset(&resp, 0, sizeof(resp));

	uint8_t type = req->bRequestType;
	uint8_t request = req->bRequest;
	uint8_t cs = req->wValue >> 8;
	uint8_t intf = req->wIndex & 0xff;
	uint16_t wLength = req->wLength;

	/* Stall control interface and unknown streaming requests */
	if (intf != UVC_INTF_STREAMING ||
	    (cs != UVC_VS_PROBE_CONTROL && cs != UVC_VS_COMMIT_CONTROL)) {
		resp.length = -1;
		goto send;
	}

	struct uvc_streaming_control *target =
		(cs == UVC_VS_PROBE_CONTROL) ? &st->probe : &st->commit;

	if (type & USB_DIR_IN) {
		uint16_t len = (wLength < sizeof(sc)) ? wLength : sizeof(sc);

		switch (request) {
		case UVC_GET_CUR:
			memcpy(resp.data, target, len);
			resp.length = len;
			break;
		case UVC_GET_MIN:
			fill_streaming_control(&sc, RWC_FMT_MJPEG, RWC_FRAME_360P,
					       RWC_INTERVAL_15FPS);
			memcpy(resp.data, &sc, len);
			resp.length = len;
			break;
		case UVC_GET_MAX:
			fill_streaming_control(&sc, RWC_FMT_H264, RWC_FRAME_1080P,
					       RWC_INTERVAL_30FPS);
			memcpy(resp.data, &sc, len);
			resp.length = len;
			break;
		case UVC_GET_DEF:
			fill_streaming_control(&sc, RWC_FMT_MJPEG, RWC_FRAME_1080P,
					       RWC_INTERVAL_30FPS);
			memcpy(resp.data, &sc, len);
			resp.length = len;
			break;
		default:
			resp.length = -1;
			break;
		}
	} else {
		st->last_cs = cs;
		resp.length = wLength;
	}

send:
	if (ioctl(st->uvc_fd, UVCIOC_SEND_RESPONSE, &resp) < 0)
		RSS_WARN("UVCIOC_SEND_RESPONSE: %s", strerror(errno));
}

static void handle_data_event(rwc_state_t *st, const struct uvc_request_data *data)
{
	struct uvc_streaming_control proposed;
	struct uvc_streaming_control *target =
		(st->last_cs == UVC_VS_COMMIT_CONTROL) ? &st->commit : &st->probe;

	/* Safe copy from potentially unaligned data */
	memcpy(&proposed, data->data, sizeof(proposed));

	fill_streaming_control(target, proposed.bFormatIndex, proposed.bFrameIndex,
			       proposed.dwFrameInterval);

	RSS_DEBUG("%s fmt=%u frm=%u int=%u",
		  st->last_cs == UVC_VS_COMMIT_CONTROL ? "COMMIT" : "PROBE", target->bFormatIndex,
		  target->bFrameIndex, target->dwFrameInterval);

	/* Bulk mode: start/restart streaming after COMMIT (no STREAMON event) */
	uvc_payload_size();
	if (st->last_cs == UVC_VS_COMMIT_CONTROL && !uvc_isoc) {
		if (st->streaming)
			stop_streaming(st);
		RSS_INFO("COMMIT received, starting streaming");
		if (start_streaming(st) < 0)
			RSS_ERROR("failed to start streaming");
	}
}

/* --------------------------------------------------------------------------
 * V4L2 streaming start / stop
 */

static int start_streaming(rwc_state_t *st)
{
	struct v4l2_requestbuffers rb;
	struct v4l2_format fmt;
	int i;

	st->cur_format = st->commit.bFormatIndex;
	st->cur_frame = st->commit.bFrameIndex;
	st->cur_interval = st->commit.dwFrameInterval;

	/* (Re)allocate frame buffer for negotiated resolution (~1 byte/pixel,
	 * well above worst-case JPEG/H.264 compressed size). */
	uint32_t need = rwc_frames[st->cur_frame].width * rwc_frames[st->cur_frame].height;
	if (need < 512 * 1024)
		need = 512 * 1024;
	if (need > st->frame_buf_size) {
		free(st->frame_buf);
		st->frame_buf = malloc(need);
		if (!st->frame_buf) {
			st->frame_buf_size = 0;
			RSS_ERROR("frame buffer alloc failed (%u bytes)", need);
			return -1;
		}
		st->frame_buf_size = need;
	}

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
	fmt.fmt.pix.width = rwc_frames[st->cur_frame].width;
	fmt.fmt.pix.height = rwc_frames[st->cur_frame].height;
	/* Compressed frames stay far below one byte per pixel: half of it is
	 * well above the largest 1080p JPEG seen, and a frame that still does
	 * not fit is dropped and counted. */
	uint32_t vb_size = rwc_frames[st->cur_frame].width * rwc_frames[st->cur_frame].height / 2;
	if (vb_size < 256 * 1024)
		vb_size = 256 * 1024;
	fmt.fmt.pix.sizeimage = vb_size;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;

	if (ioctl(st->uvc_fd, VIDIOC_S_FMT, &fmt) < 0)
		RSS_WARN("VIDIOC_S_FMT: %s", strerror(errno));
	else
		RSS_DEBUG("V4L2 format: %ux%u sizeimage=%u", fmt.fmt.pix.width, fmt.fmt.pix.height,
			  fmt.fmt.pix.sizeimage);

	/* The gadget paces each frame over this interval, 15 fps unless told */
	struct v4l2_streamparm parm = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
	parm.parm.output.timeperframe.numerator = st->cur_interval;
	parm.parm.output.timeperframe.denominator = 10000000;
	if (ioctl(st->uvc_fd, VIDIOC_S_PARM, &parm) < 0)
		RSS_WARN("VIDIOC_S_PARM: %s", strerror(errno));

	memset(&rb, 0, sizeof(rb));
	rb.count = st->buf_count;
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	rb.memory = V4L2_MEMORY_MMAP;

	if (ioctl(st->uvc_fd, VIDIOC_REQBUFS, &rb) < 0) {
		RSS_ERROR("VIDIOC_REQBUFS: %s", strerror(errno));
		return -1;
	}
	st->buf_count = rb.count;

	for (i = 0; i < st->buf_count; i++) {
		struct v4l2_buffer buf;

		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;

		if (ioctl(st->uvc_fd, VIDIOC_QUERYBUF, &buf) < 0) {
			RSS_ERROR("VIDIOC_QUERYBUF %d: %s", i, strerror(errno));
			goto err_unmap;
		}

		st->buffers[i].length = buf.length;
		st->buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
					    st->uvc_fd, buf.m.offset);
		if (st->buffers[i].start == MAP_FAILED) {
			st->buffers[i].start = NULL;
			RSS_ERROR("mmap buffer %d: %s", i, strerror(errno));
			goto err_unmap;
		}
	}

	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (ioctl(st->uvc_fd, VIDIOC_STREAMON, &type) < 0) {
		RSS_ERROR("VIDIOC_STREAMON: %s", strerror(errno));
		goto err_unmap;
	}

	/* Isochronous: every buffer starts out ours, only real frames are queued.
	 * Bulk: all are queued with one byte and stay in flight. */
	st->free_bufs = (1u << st->buf_count) - 1;
	for (int i = 0; !uvc_isoc && i < st->buf_count; i++)
		queue_placeholder(st, i);
	st->read_seq = 0;
	st->need_key = uvc_isoc;
	st->eagain_count = 0;
	st->streaming = true;

	if (st->cur_format == RWC_FMT_H264 && st->video_ring)
		rss_ring_request_idr(st->video_ring);

	RSS_INFO("streaming: %s %ux%u @ %u fps", st->cur_format == RWC_FMT_H264 ? "H.264" : "MJPEG",
		 rwc_frames[st->cur_frame].width, rwc_frames[st->cur_frame].height,
		 st->cur_interval ? 10000000 / st->cur_interval : 0);

	return 0;

err_unmap:
	for (int j = 0; j < i; j++) {
		if (st->buffers[j].start) {
			munmap(st->buffers[j].start, st->buffers[j].length);
			st->buffers[j].start = NULL;
		}
	}
	memset(&rb, 0, sizeof(rb));
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	rb.memory = V4L2_MEMORY_MMAP;
	ioctl(st->uvc_fd, VIDIOC_REQBUFS, &rb);
	return -1;
}

/* An idle-capable JPEG encoder runs only while its ring has a reader */
static void hold_ring(rwc_state_t *st, rss_ring_t *ring)
{
	if (st->held == ring)
		return;
	if (st->held)
		rss_ring_release(st->held);
	if (ring)
		rss_ring_acquire(ring);
	st->held = ring;
}

static void stop_streaming(rwc_state_t *st)
{
	hold_ring(st, NULL);
	if (!st->streaming)
		return;

	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ioctl(st->uvc_fd, VIDIOC_STREAMOFF, &type);

	for (int i = 0; i < st->buf_count; i++) {
		if (st->buffers[i].start) {
			munmap(st->buffers[i].start, st->buffers[i].length);
			st->buffers[i].start = NULL;
		}
	}

	struct v4l2_requestbuffers rb;
	memset(&rb, 0, sizeof(rb));
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	rb.memory = V4L2_MEMORY_MMAP;
	ioctl(st->uvc_fd, VIDIOC_REQBUFS, &rb);

	st->streaming = false;
	RSS_INFO("streaming stopped");
}

/* --------------------------------------------------------------------------
 * UVC event processing
 */

static void process_events(rwc_state_t *st)
{
	struct v4l2_event ev;

	while (ioctl(st->uvc_fd, VIDIOC_DQEVENT, &ev) == 0) {
		struct uvc_event *uvc_ev = (struct uvc_event *)&ev.u.data;

		switch (ev.type) {
		case UVC_EVENT_CONNECT:
			RSS_INFO("USB connected (speed %d)", uvc_ev->speed);
			break;

		case UVC_EVENT_DISCONNECT:
			RSS_INFO("USB disconnected");
			stop_streaming(st);
			break;

		case UVC_EVENT_SETUP:
			handle_setup_event(st, &uvc_ev->req);
			break;

		case UVC_EVENT_DATA:
			handle_data_event(st, &uvc_ev->data);
			break;

		case UVC_EVENT_STREAMON:
			RSS_INFO("STREAMON");
			if (start_streaming(st) < 0)
				RSS_ERROR("failed to start streaming");
			break;

		case UVC_EVENT_STREAMOFF:
			RSS_INFO("STREAMOFF");
			stop_streaming(st);
			break;

		default:
			RSS_DEBUG("unknown UVC event %u", ev.type);
			break;
		}
	}
}

/* --------------------------------------------------------------------------
 * Video frame delivery
 */

/* Bulk only: give a buffer back to the driver without a frame in it */
static void queue_placeholder(rwc_state_t *st, int index)
{
	struct v4l2_buffer buf = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
				  .memory = V4L2_MEMORY_MMAP,
				  .index = index,
				  .bytesused = 1};

	if (!uvc_isoc && ioctl(st->uvc_fd, VIDIOC_QBUF, &buf) == 0)
		st->free_bufs &= ~(1u << index);
}

/* A frame the host will not get: H.264 cannot go on before the next IDR.
 * Bulk gadgets (the patched g_webcam kernels) keep sending every frame. */
static void video_gap(rwc_state_t *st, rss_ring_t *ring)
{
	if (st->cur_format != RWC_FMT_H264 || st->need_key)
		return;
	st->need_key = uvc_isoc;
	rss_ring_request_idr(ring);
}

/* Index of a buffer we own, taking a finished one back from the driver */
static int free_buffer(rwc_state_t *st, rss_ring_t *ring)
{
	struct v4l2_buffer buf;

	if (!st->free_bufs) {
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		buf.memory = V4L2_MEMORY_MMAP;
		if (ioctl(st->uvc_fd, VIDIOC_DQBUF, &buf) < 0) {
			if (errno != EAGAIN) {
				RSS_DEBUG("VIDIOC_DQBUF: %s", strerror(errno));
			} else if (++st->eagain_count >= 100) {
				RSS_INFO("no host consumer, stopping streaming");
				stop_streaming(st);
			}
			return -1;
		}
		st->eagain_count = 0;
		if (buf.index >= (unsigned)st->buf_count) {
			RSS_ERROR("DQBUF index %u out of range", buf.index);
			return -1;
		}
		if (buf.flags & V4L2_BUF_FLAG_ERROR) {
			st->tx_errors++;
			video_gap(st, ring);
		}
		st->free_bufs |= 1u << buf.index;
	}
	return __builtin_ctz(st->free_bufs);
}

static void deliver_frame(rwc_state_t *st)
{
	rss_ring_t *ring;
	uint32_t length = 0;
	rss_ring_slot_t meta;
	struct v4l2_buffer buf;
	const uint8_t *frame_data;
	int index, ret;

	bool use_sub = (st->cur_frame == RWC_FRAME_360P);
	if (st->cur_format == RWC_FMT_H264)
		ring = use_sub ? st->video_sub_ring : st->video_ring;
	else
		ring = use_sub ? st->jpeg_sub_ring : st->jpeg_ring;
	hold_ring(st, ring);
	if (!ring)
		return;

	const rss_ring_header_t *rhdr = rss_ring_get_header(ring);
	uint64_t wseq =
		atomic_load_explicit((_Atomic uint64_t *)&rhdr->write_seq, memory_order_acquire);
	/* Start at the newest frame, also after the producer recreated the ring */
	if (uvc_isoc && (!st->read_seq || st->read_seq > wseq + 1)) {
		st->read_seq = wseq;
		if (st->cur_format == RWC_FMT_H264) {
			rss_ring_request_idr(ring);
			/* The host may not be listening for this one yet */
			st->second_key = 10;
		}
	}
	/* Stay a frame behind: an encoder library may still be writing the
	 * newest frame's slice header. */
	if (!wseq || st->read_seq >= wseq)
		return;

	index = free_buffer(st, ring);
	if (index < 0)
		return;

	/* Peek (zero-copy) for refmode rings, copy for embedded rings */
	bool use_peek = (rhdr->flags & RSS_RING_FLAG_REFMODE);

	if (use_peek) {
		ret = rss_ring_peek(ring, &st->read_seq, &frame_data, &length, &meta);
	} else {
		ret = rss_ring_read(ring, &st->read_seq, st->frame_buf, st->frame_buf_size, &length,
				    &meta);
		frame_data = st->frame_buf;
	}
	/* Bulk: an overrun takes the frame before the newest one instead */
	if (ret == RSS_EOVERFLOW && !uvc_isoc && st->read_seq > 0) {
		st->read_seq--;
		if (use_peek) {
			ret = rss_ring_peek(ring, &st->read_seq, &frame_data, &length, &meta);
		} else {
			ret = rss_ring_read(ring, &st->read_seq, st->frame_buf, st->frame_buf_size,
					    &length, &meta);
			frame_data = st->frame_buf;
		}
	}
	if (ret == -ENOSPC) {
		/* Encoder restart raised the stride mid-life; the read already
		 * advanced past the frame. Grow so the next one fits. */
		uint8_t *bigger = realloc(st->frame_buf, length);
		if (bigger) {
			RSS_WARN("uvc: frame buffer %u -> %u after producer restart",
				 st->frame_buf_size, length);
			st->frame_buf = bigger;
			st->frame_buf_size = length;
		}
	}
	if (ret != 0 || length == 0) {
		if (ret == RSS_EOVERFLOW || ret == -ENOSPC) {
			st->overruns++;
			video_gap(st, ring);
		}
		queue_placeholder(st, index);
		return;
	}

	bool wanted = true;
	if (st->cur_format == RWC_FMT_MJPEG)
		wanted = length >= 2 && frame_data[0] == 0xFF && frame_data[1] == 0xD8;
	else if (st->need_key)
		wanted = meta.is_key;

	if (length > st->max_frame)
		st->max_frame = length;
	if (wanted && length > st->buffers[index].length) {
		if (!(st->dropped++ % 100))
			RSS_WARN("frame dropped: %u > %zu (%u so far, largest %u)", length,
				 st->buffers[index].length, st->dropped, st->max_frame);
		video_gap(st, ring);
		wanted = false;
	}

	if (wanted)
		memcpy(st->buffers[index].start, frame_data, length);
	if (use_peek && rss_ring_peek_done(ring, &meta) == RSS_EOVERFLOW && wanted) {
		/* The writer lapped the peek mid-copy: the copy is torn */
		st->overruns++;
		video_gap(st, ring);
		wanted = false;
	}
	if (!wanted) {
		queue_placeholder(st, index);
		return;
	}

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = index;
	buf.bytesused = length;
	if (ioctl(st->uvc_fd, VIDIOC_QBUF, &buf) < 0) {
		RSS_WARN("VIDIOC_QBUF: %s", strerror(errno));
		video_gap(st, ring);
		return;
	}
	st->free_bufs &= ~(1u << index);
	st->need_key = false;
	st->sent++;
	/* Not sooner: the encoder folds it into the first request */
	if (st->second_key && !--st->second_key && st->cur_format == RWC_FMT_H264)
		rss_ring_request_idr(ring);
}

/* --------------------------------------------------------------------------
 * USB microphone through the gadget's own sound card (mainline f_uac1): the
 * card the function creates is written to with plain PCM ioctls, no alsa-lib.
 */

#define RWC_PCM_RATE 16000

static void pcm_any(struct snd_pcm_hw_params *p)
{
	memset(p, 0, sizeof(*p));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
		memset(p->masks[i].bits, 0xff, sizeof(p->masks[i].bits));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
	     i++) {
		p->intervals[i].min = 0;
		p->intervals[i].max = UINT_MAX;
	}
	p->rmask = ~0U;
	p->info = ~0U;
}

static void pcm_mask(struct snd_pcm_hw_params *p, int param, unsigned int bit)
{
	struct snd_mask *m = &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];

	memset(m->bits, 0, sizeof(m->bits));
	m->bits[bit >> 5] = 1U << (bit & 31);
}

static void pcm_interval(struct snd_pcm_hw_params *p, int param, unsigned int v)
{
	struct snd_interval *i = &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = v;
	i->integer = 1;
}

/* The playback device of the card named UAC1Gadget: mono S16_LE, 16 kHz */
static int pcm_open_gadget(void)
{
	char path[64], id[32];
	struct snd_pcm_hw_params hw;
	struct snd_pcm_sw_params sw;
	int fd = -1;

	for (int c = 0; c < 8 && fd < 0; c++) {
		FILE *f;

		snprintf(path, sizeof(path), "/proc/asound/card%d/id", c);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(id, sizeof(id), f) && !strncmp(id, "UAC1Gadget", 10)) {
			snprintf(path, sizeof(path), "/dev/snd/pcmC%dD0p", c);
			fd = open(path, O_WRONLY | O_NONBLOCK);
		}
		fclose(f);
	}
	if (fd < 0)
		return -1;

	pcm_any(&hw);
	pcm_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	pcm_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	pcm_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	pcm_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
	pcm_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, RWC_PCM_RATE);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		RSS_WARN("pcm hw_params: %s", strerror(errno));
		close(fd);
		return -1;
	}

	memset(&sw, 0, sizeof(sw));
	sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
	sw.period_step = 1;
	sw.avail_min = 1;
	sw.start_threshold = 1;
	sw.stop_threshold =
		hw.intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]
			.min;
	sw.boundary = sw.stop_threshold;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0 ||
	    ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		RSS_WARN("pcm sw_params/prepare: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* --------------------------------------------------------------------------
 * Audio feed — read PCM from audio ring, byte-swap L16, write to /dev/uac_mic
 */

static void feed_audio(rwc_state_t *st)
{
	if (!st->audio_ring || st->mic_fd < 0)
		return;

	for (int i = 0; i < RWC_AUDIO_DRAIN_MAX; i++) {
		uint32_t alen = 0;
		rss_ring_slot_t ameta;

		int ret = rss_ring_read(st->audio_ring, &st->audio_seq, st->audio_buf,
					st->audio_buf_size, &alen, &ameta);
		if (ret == RSS_EOVERFLOW && st->audio_seq > 0) {
			st->audio_seq--;
			ret = rss_ring_read(st->audio_ring, &st->audio_seq, st->audio_buf,
					    st->audio_buf_size, &alen, &ameta);
		}
		if (ret != 0 || alen == 0)
			break;

		/* L16 is network byte order (big-endian) — swap to little-endian */
		uint16_t *samples = (uint16_t *)st->audio_buf;
		uint32_t nsamples = alen / 2;
		for (uint32_t s = 0; s < nsamples; s++)
			samples[s] = __builtin_bswap16(samples[s]);

		ssize_t nw = write(st->mic_fd, st->audio_buf, alen);
		if (nw < 0 && st->mic_pcm && errno == EPIPE)
			ioctl(st->mic_fd, SNDRV_PCM_IOCTL_PREPARE);
		else if (nw < 0 && errno != EAGAIN)
			RSS_DEBUG("uac_mic write: %s", strerror(errno));
	}
}

/* --------------------------------------------------------------------------
 * Ring management
 */

static rss_ring_t *try_open_ring(const char *name)
{
	rss_ring_t *ring = rss_ring_open(name);
	if (ring) {
		rss_ring_check_version(ring, name);
		const rss_ring_header_t *hdr = rss_ring_get_header(ring);
		RSS_INFO("ring %s: %ux%u codec=%u fps=%u/%u", name, hdr->width, hdr->height,
			 hdr->codec, hdr->fps_num, hdr->fps_den);
	}
	return ring;
}

/* Check ring for idle (no new writes) and close after threshold */
static void check_ring_idle(rwc_state_t *st, rss_ring_t **ring, uint64_t *last_ws, int *idle_count,
			    const char *name)
{
	if (!*ring)
		return;

	const rss_ring_header_t *hdr = rss_ring_get_header(*ring);
	uint64_t ws =
		atomic_load_explicit((_Atomic uint64_t *)&hdr->write_seq, memory_order_acquire);

	if (ws == *last_ws)
		(*idle_count)++;
	else
		*idle_count = 0;
	*last_ws = ws;

	if (*idle_count >= 10) {
		RSS_DEBUG("%s ring idle, closing", name);
		/* Registered only while open; taken again with the next frame */
		if (*ring == st->held)
			hold_ring(st, NULL);
		rss_ring_close(*ring);
		*ring = NULL;
		*idle_count = 0;
	}
}

/* --------------------------------------------------------------------------
 * UVC device open
 */

static int uvc_open(rwc_state_t *st)
{
	struct v4l2_event_subscription sub;
	static const uint32_t events[] = {
		UVC_EVENT_CONNECT,   UVC_EVENT_DISCONNECT, UVC_EVENT_STREAMON,
		UVC_EVENT_STREAMOFF, UVC_EVENT_SETUP,	   UVC_EVENT_DATA,
	};

	st->uvc_fd = open(st->uvc_device, O_RDWR | O_NONBLOCK);
	if (st->uvc_fd < 0) {
		RSS_ERROR("open %s: %s", st->uvc_device, strerror(errno));
		return -1;
	}

	memset(&sub, 0, sizeof(sub));
	for (int i = 0; i < (int)(sizeof(events) / sizeof(events[0])); i++) {
		sub.type = events[i];
		if (ioctl(st->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
			RSS_ERROR("subscribe event %u: %s", events[i], strerror(errno));
			close(st->uvc_fd);
			st->uvc_fd = -1;
			return -1;
		}
	}

	fill_streaming_control(&st->probe, RWC_FMT_MJPEG, RWC_FRAME_1080P, RWC_INTERVAL_30FPS);
	st->commit = st->probe;

	RSS_INFO("UVC device %s opened", st->uvc_device);
	return 0;
}

/* --------------------------------------------------------------------------
 * Control socket handler
 */

/* Two buffers where the SoC has less than 64 MB of memory, else four */
static int default_buffers(void)
{
	char line[128];
	FILE *f = fopen("/proc/meminfo", "r");
	unsigned long kb = 0;

	if (!f)
		return 4;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "MemTotal: %lu kB", &kb) == 1)
			break;
	fclose(f);
	return kb && kb < 64 * 1024 ? 2 : 4;
}

/*
 * The UVC gadget names its video device after the controller it sits on
 * (13500000.usb); a kernel with a V4L2 ISP has other video nodes before it.
 * Without a [webcam] device, take the node whose name is a UDC.
 */
static void find_uvc_device(char *out, size_t len)
{
	rss_strlcpy(out, "/dev/video0", len);
	for (int i = 0; i < 64; i++) {
		char path[96], name[64], udc[96];
		FILE *f;

		snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f)) {
			name[strcspn(name, "\n")] = 0;
			snprintf(udc, sizeof(udc), "/sys/class/udc/%s", name);
			if (access(udc, F_OK) == 0) {
				snprintf(out, len, "/dev/video%d", i);
				fclose(f);
				return;
			}
		}
		fclose(f);
	}
}

static int ctrl_handler(const char *cmd_json, char *resp, int resp_size, void *ud)
{
	rwc_state_t *st = ud;

	int rc = rss_ctrl_handle_common(cmd_json, resp, resp_size, st->cfg, st->config_path);
	if (rc >= 0)
		return rc;

	char res_str[16];
	snprintf(res_str, sizeof(res_str), "%ux%u",
		 st->streaming ? rwc_frames[st->cur_frame].width : 0,
		 st->streaming ? rwc_frames[st->cur_frame].height : 0);

	cJSON *r = cJSON_CreateObject();
	if (!r)
		return rss_ctrl_resp_error(resp, resp_size, "out of memory");
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddBoolToObject(r, "streaming", st->streaming);
	cJSON_AddStringToObject(r, "format", st->cur_format == RWC_FMT_H264 ? "h264" : "mjpeg");
	cJSON_AddStringToObject(r, "resolution", res_str);
	cJSON_AddNumberToObject(r, "fps", st->cur_interval ? 10000000 / st->cur_interval : 0);
	cJSON_AddBoolToObject(r, "audio", st->audio_enabled);
	cJSON_AddNumberToObject(r, "max_frame", st->max_frame);
	cJSON_AddNumberToObject(r, "dropped", st->dropped);
	cJSON_AddNumberToObject(r, "sent", st->sent);
	cJSON_AddNumberToObject(r, "overruns", st->overruns);
	cJSON_AddNumberToObject(r, "tx_errors", st->tx_errors);
	return rss_ctrl_resp_json(resp, resp_size, r);
}

/* --------------------------------------------------------------------------
 * Audio setup
 */

/* rad's codec id for linear PCM in the ring header */
#define RWC_RING_CODEC_L16 11

static void audio_init(rwc_state_t *st, const char *ring_name)
{
	/* Check for /dev/uac_mic first — no point waiting for ring if
	 * the kernel UAC function isn't loaded */
	st->mic_fd = open("/dev/uac_mic", O_WRONLY | O_NONBLOCK);
	if (st->mic_fd < 0) {
		st->mic_fd = pcm_open_gadget();
		st->mic_pcm = st->mic_fd >= 0;
	}
	if (st->mic_fd < 0) {
		RSS_INFO("no /dev/uac_mic and no UAC1Gadget sound card (audio disabled)");
		goto disable;
	}

	/* Open audio ring with retry */
	for (int attempt = 0; attempt < 10 && rss_running(st->running); attempt++) {
		st->audio_ring = try_open_ring(ring_name);
		if (st->audio_ring)
			break;
		RSS_DEBUG("waiting for audio ring...");
		sleep(1);
	}

	if (!st->audio_ring) {
		RSS_WARN("audio ring not available, microphone off: it needs [audio] codec = l16");
		goto disable;
	}
	/* The host gets the ring's bytes as PCM samples */
	if (rss_ring_get_header(st->audio_ring)->codec != RWC_RING_CODEC_L16) {
		RSS_WARN("audio is compressed, microphone off: it needs [audio] codec = l16");
		goto disable;
	}

	st->audio_buf_size = RWC_AUDIO_BUF_SIZE;
	st->audio_buf = malloc(st->audio_buf_size);
	if (!st->audio_buf) {
		RSS_WARN("audio buffer alloc failed");
		goto disable;
	}

	RSS_INFO("audio: %s → %s", ring_name, st->mic_pcm ? "UAC1Gadget card" : "/dev/uac_mic");
	return;

disable:
	if (st->audio_ring) {
		rss_ring_close(st->audio_ring);
		st->audio_ring = NULL;
	}
	if (st->mic_fd >= 0) {
		close(st->mic_fd);
		st->mic_fd = -1;
	}
	st->audio_enabled = false;
}

/* --------------------------------------------------------------------------
 * Main
 */

int main(int argc, char **argv)
{
	rss_daemon_ctx_t ctx;
	int ret;

	ret = rss_daemon_init(&ctx, "rwc", argc, argv, NULL);
	if (ret != 0)
		return ret < 0 ? 1 : 0;
	if (!rss_config_get_bool(ctx.cfg, "webcam", "enabled", false)) {
		RSS_INFO("webcam disabled in config");
		rss_config_free(ctx.cfg);
		rss_daemon_cleanup("rwc");
		return 0;
	}

	rwc_state_t st = {0};
	st.cfg = ctx.cfg;
	st.config_path = ctx.config_path;
	st.running = ctx.running;
	st.uvc_fd = -1;
	st.mic_fd = -1;

	/* Config */
	const char *dev = rss_config_get_str(ctx.cfg, "webcam", "device", "auto");
	if (!strcmp(dev, "auto"))
		find_uvc_device(st.uvc_device, sizeof(st.uvc_device));
	else
		rss_strlcpy(st.uvc_device, dev, sizeof(st.uvc_device));

	st.buf_count = rss_config_get_int(ctx.cfg, "webcam", "buffers", default_buffers());
	if (st.buf_count < 2)
		st.buf_count = 2;
	if (st.buf_count > RWC_MAX_BUFFERS)
		st.buf_count = RWC_MAX_BUFFERS;

	const char *jpeg_name = rss_config_get_str(ctx.cfg, "webcam", "jpeg_stream", "jpeg0");
	const char *h264_name = rss_config_get_str(ctx.cfg, "webcam", "h264_stream", "main");
	const char *jpeg_sub_name =
		rss_config_get_str(ctx.cfg, "webcam", "jpeg_sub_stream", "jpeg1");
	const char *h264_sub_name = rss_config_get_str(ctx.cfg, "webcam", "h264_sub_stream", "sub");
	st.audio_enabled = rss_config_get_bool(ctx.cfg, "webcam", "audio", true);
	const char *audio_name = rss_config_get_str(ctx.cfg, "webcam", "audio_stream", "audio");

	/* Open UVC device */
	if (uvc_open(&st) < 0) {
		RSS_FATAL("cannot open UVC device %s", st.uvc_device);
		rss_config_free(ctx.cfg);
		rss_daemon_cleanup("rwc");
		return 1;
	}

	/* Open video rings (retry up to 30s) */
	for (int attempt = 0; attempt < 30 && *st.running; attempt++) {
		if (!st.jpeg_ring)
			st.jpeg_ring = try_open_ring(jpeg_name);
		if (!st.video_ring)
			st.video_ring = try_open_ring(h264_name);
		if (!st.jpeg_sub_ring)
			st.jpeg_sub_ring = try_open_ring(jpeg_sub_name);
		if (!st.video_sub_ring)
			st.video_sub_ring = try_open_ring(h264_sub_name);
		if (st.jpeg_ring || st.video_ring)
			break;
		RSS_DEBUG("waiting for video rings...");
		sleep(1);
	}

	if (!st.jpeg_ring && !st.video_ring) {
		RSS_FATAL("no video rings available");
		close(st.uvc_fd);
		rss_config_free(ctx.cfg);
		rss_daemon_cleanup("rwc");
		return 1;
	}

	/* Frame buffer is allocated/resized in start_streaming based on
	 * the negotiated resolution. */

	/* Audio setup */
	if (st.audio_enabled)
		audio_init(&st, audio_name);

	/* Control socket */
	rss_mkdir_p(RSS_RUN_DIR);
	st.ctrl = rss_ctrl_listen(RSS_RUN_DIR "/rwc.sock");

	RSS_INFO("rwc running (jpeg=%s/%s video=%s/%s audio=%s)", st.jpeg_ring ? "yes" : "no",
		 st.jpeg_sub_ring ? "yes" : "no", st.video_ring ? "yes" : "no",
		 st.video_sub_ring ? "yes" : "no", st.audio_enabled ? "yes" : "no");

	/* ---- Main loop ---- */

	int reconnect_tick = 0;

	while (*st.running) {
		struct pollfd fds[2];
		int nfds = 0;

		fds[nfds].fd = st.uvc_fd;
		fds[nfds].events = POLLPRI;
		nfds++;

		if (st.ctrl) {
			int ctrl_fd = rss_ctrl_get_fd(st.ctrl);
			if (ctrl_fd >= 0) {
				fds[nfds].fd = ctrl_fd;
				fds[nfds].events = POLLIN;
				nfds++;
			}
		}

		int timeout = st.streaming ? 5 : (st.audio_ring ? 20 : 500);
		int n = poll(fds, nfds, timeout);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			RSS_ERROR("poll: %s", strerror(errno));
			break;
		}

		if (fds[0].revents & POLLPRI)
			process_events(&st);

		if (nfds > 1 && (fds[1].revents & POLLIN))
			rss_ctrl_accept_and_handle(st.ctrl, ctrl_handler, &st);

		if (st.streaming)
			deliver_frame(&st);
		/* The microphone is a device of its own: it plays without video */
		if (st.audio_enabled)
			feed_audio(&st);

		/* Ring reconnection (~every 2s at 50ms/tick when streaming) */
		if (++reconnect_tick >= 40) {
			reconnect_tick = 0;

			if (!st.jpeg_ring)
				st.jpeg_ring = try_open_ring(jpeg_name);
			if (!st.video_ring)
				st.video_ring = try_open_ring(h264_name);
			if (!st.jpeg_sub_ring)
				st.jpeg_sub_ring = try_open_ring(jpeg_sub_name);
			if (!st.video_sub_ring)
				st.video_sub_ring = try_open_ring(h264_sub_name);
			if (st.audio_enabled && !st.audio_ring)
				st.audio_ring = try_open_ring(audio_name);

			check_ring_idle(&st, &st.jpeg_ring, &st.jpeg_last_ws, &st.jpeg_idle,
					"jpeg");
			check_ring_idle(&st, &st.video_ring, &st.video_last_ws, &st.video_idle,
					"video");
			check_ring_idle(&st, &st.jpeg_sub_ring, &st.jpeg_sub_last_ws,
					&st.jpeg_sub_idle, "jpeg_sub");
			check_ring_idle(&st, &st.video_sub_ring, &st.video_sub_last_ws,
					&st.video_sub_idle, "video_sub");
			if (st.audio_enabled)
				check_ring_idle(&st, &st.audio_ring, &st.audio_last_ws,
						&st.audio_idle, "audio");
		}
	}

	/* ---- Cleanup ---- */

	RSS_INFO("rwc shutting down");
	stop_streaming(&st);
	free(st.frame_buf);
	free(st.audio_buf);
	if (st.jpeg_ring)
		rss_ring_close(st.jpeg_ring);
	if (st.video_ring)
		rss_ring_close(st.video_ring);
	if (st.jpeg_sub_ring)
		rss_ring_close(st.jpeg_sub_ring);
	if (st.video_sub_ring)
		rss_ring_close(st.video_sub_ring);
	if (st.audio_ring)
		rss_ring_close(st.audio_ring);
	if (st.mic_fd >= 0)
		close(st.mic_fd);
	if (st.ctrl)
		rss_ctrl_destroy(st.ctrl);
	if (st.uvc_fd >= 0)
		close(st.uvc_fd);
	rss_config_free(ctx.cfg);
	rss_daemon_cleanup("rwc");
	return 0;
}
