/*
 * rhd.h -- Raptor HTTP Daemon shared types and declarations
 */

#ifndef RHD_H
#define RHD_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include <rss_ipc.h>
#include <rss_common.h>
#include <rss_net.h>
#include <rss_http.h>
#include <rss_jpeg.h>
#ifdef RSS_HAS_TLS
#include <rss_tls.h>
#endif

/* ── Constants ── */

/* Audio codec IDs (same as RAD/RSD ring header values) */
#define RHD_CODEC_PCMU	     0
#define RHD_CODEC_PCMA	     8
#define RHD_CODEC_L16	     11
#define RHD_CODEC_AAC	     97
#define RHD_CODEC_OPUS	     111

#define RHD_MAX_CLIENTS	     8
#define RHD_RECV_BUF	     4096
#define RHD_MJPEG_BOUNDARY   "raptorframe"
#define RHD_SEND_TIMEOUT_MS  3000  /* max wait for a client to take a one-shot response */
#define RHD_SEND_STEP	     16384 /* most of a one-shot response written in one main-loop pass */
#define RHD_RECV_TIMEOUT_MS  5000 /* max time a client may take to finish its request */
#define RHD_AUDIO_IDLE_MS    2000 /* an audio ring silent this long is reopened */
#define RHD_EVICT_MIN_AGE_MS 1000 /* a connection younger than this is never evicted */
#define RHD_TLS_HANDSHAKE_MS 5000 /* max time for a whole TLS handshake */
#define RHD_STREAM_WRITE_MS  5000 /* max time to hand one stream write to a client */
#define RHD_SNAP_TIMEOUT_MS  5000 /* max wait for a JPEG encoder to produce a fresh frame */
#define RHD_MAX_JPEG	     6	  /* up to 2 per sensor, 3 sensors */

/* Index page — loaded from file on first request, cached */
#define RHD_INDEX_PATH "/usr/share/raptor/index.html"

/* ── Per-client send queue (decouples main loop from blocking writes) ── */

#define RHD_SENDQ_SLOTS	  4
#define RHD_FRAME_MJPEG	  0
#define RHD_FRAME_AUDIO	  1
#define RHD_SENDQ_OK	  0
#define RHD_SENDQ_DROPPED 1

typedef struct {
	uint8_t *data;
	uint32_t len;
	uint8_t type;
	uint32_t codec;
	int sample_rate;
} rhd_sendq_entry_t;

typedef struct {
	rhd_sendq_entry_t entries[RHD_SENDQ_SLOTS];
	int head;
	int tail;
	int count;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool shutdown;
} rhd_sendq_t;

#define RHD_HS_RUNNING 0
#define RHD_HS_OK      1
#define RHD_HS_FAILED  2

/* ── Types ── */

typedef struct {
	int fd;
	bool is_mjpeg;		 /* streaming MJPEG */
	int mjpeg_stream;	 /* JPEG ring index for this MJPEG client */
	bool is_audio;		 /* streaming audio */
	uint32_t audio_page_seq; /* Ogg page sequence (Opus only) */
	uint64_t audio_granule;	 /* Ogg granule position (Opus only) */
	struct sockaddr_storage addr;
	char recv_buf[RHD_RECV_BUF];
	size_t recv_len;
	int64_t recv_start; /* monotonic ms a still-reading client connected at */

	/*
	 * Parked /snap request. An idle JPEG encoder needs a frame period or
	 * more to produce, and this daemon serves every client from one
	 * thread, so waiting for it inline stalls MJPEG and audio for the
	 * duration. The request is held here and completed from the main
	 * loop instead.
	 */
	bool snap_pending;
	int snap_stream;       /* JPEG ring index */
	uint64_t snap_seq;     /* read cursor, started past the ring's contents */
	int64_t snap_deadline; /* monotonic ms */

	/* Non-blocking send buffer (snapshot / one-shot responses) */
	uint8_t *send_buf;  /* heap-allocated response (header + body) */
	uint32_t send_len;  /* total bytes to send */
	uint32_t send_off;  /* bytes sent so far */
	bool send_took;	    /* the client took some of it in this main-loop pass */
	int64_t send_waited_us; /* time the client kept it waiting, for the stall timeout */

#ifdef RSS_HAS_TLS
	rss_tls_conn_t *tls;
	rss_tls_ctx_t *srv_tls; /* server TLS context; handshake runs on hs_tid */
	pthread_t hs_tid;
	_Atomic int hs_state; /* RHD_HS_* */
	int wake_fd;	      /* written by the handshake thread when it ends */
#endif
	bool hs_running; /* hs_tid has not been joined */

	/* Send queue (streaming clients only) */
	rhd_sendq_t sendq;
	pthread_t send_tid;
	bool send_thread_running;
} rhd_client_t;

/*
 * A streaming client's connection belongs to its send thread, which writes to
 * it while the main loop watches the socket. An mbedTLS context is not safe
 * for a read and a write at once, so the main loop never reads such a client
 * through the TLS layer: see rhd_read_raw().
 */
static inline bool rhd_client_streaming(const rhd_client_t *c)
{
	return c->is_mjpeg || c->is_audio;
}

/*
 * True for a client that connected, took a slot, and has still not asked for
 * anything. There are only RHD_MAX_CLIENTS slots and nothing else bounds this
 * state: a stream, a parked snapshot and a draining response each carry their
 * own deadline, so none of them are still reading a request and none are
 * reaped here.
 */
static inline bool rhd_client_owes_request(const rhd_client_t *c)
{
	return !(rhd_client_streaming(c) || c->send_buf || c->snap_pending);
}

/*
 * How much of a draining response to write in this pass of the main loop. TLS
 * encrypts slower than the network takes it, so the socket alone never says
 * stop, and a whole 4K picture in one go holds up everyone else.
 *
 * The step ends at the next multiple of RHD_SEND_STEP, so it depends on
 * send_off alone: mbedTLS wants a write it could not finish repeated with the
 * same length, and takes a longer one for sent.
 */
static inline uint32_t rhd_send_step(const rhd_client_t *c)
{
	uint32_t step = RHD_SEND_STEP - c->send_off % RHD_SEND_STEP;
	uint32_t remain = c->send_len - c->send_off;

	return remain < step ? remain : step;
}

/*
 * Charge a client with a draining response for one pass of the main loop: for
 * the time the loop slept, and for all of it if the client took nothing. The
 * rest is the camera's own: beside a few viewers, encrypting one picture can
 * last longer than RHD_SEND_TIMEOUT_MS.
 */
static inline void rhd_client_charge_pass(rhd_client_t *c, int64_t slept_us, int64_t pass_us)
{
	if (!c->send_buf)
		return;
	c->send_waited_us += c->send_took ? slept_us : pass_us;
	c->send_took = false;
}

static inline bool rhd_client_send_expired(const rhd_client_t *c)
{
	return c->send_buf && c->send_waited_us > RHD_SEND_TIMEOUT_MS * 1000LL;
}

/* A TLS handshake has its own deadline, on the thread that runs it */
static inline bool rhd_client_recv_expired(const rhd_client_t *c, int64_t now)
{
	if (!rhd_client_owes_request(c) || c->hs_running)
		return false;
	return now - c->recv_start > RHD_RECV_TIMEOUT_MS;
}

/*
 * With every slot taken, the connection a newcomer may replace: the oldest
 * one still owing a request, as long as it has had RHD_EVICT_MIN_AGE_MS. Idle
 * connections cost their owner nothing to keep opening, so the full table
 * must not be what keeps real clients out; the age keeps a burst of new
 * connections from pushing out each other before they can ask. -1 if none.
 */
static inline int rhd_evict_candidate(rhd_client_t *const *clients, int count, int64_t now)
{
	int best = -1;

	for (int i = 0; i < count; i++) {
		const rhd_client_t *c = clients[i];

		if (!rhd_client_owes_request(c) || now - c->recv_start < RHD_EVICT_MIN_AGE_MS)
			continue;
		if (best < 0 || c->recv_start < clients[best]->recv_start)
			best = i;
	}
	return best;
}

typedef struct {
	int listen_fd;
	int epoll_fd;
	int wake_fd; /* eventfd: a TLS handshake thread has finished */
	rss_config_t *cfg;
	const char *config_path;
	int port;
	int max_clients; /* runtime limit (≤ RHD_MAX_CLIENTS) */

	rhd_client_t *clients[RHD_MAX_CLIENTS];
	int client_count;

	/* JPEG rings for snapshot + MJPEG streaming */
	rss_ring_t *jpeg_rings[RHD_MAX_JPEG];
	int jpeg_ring_count;

	/* Audio ring for audio streaming */
	rss_ring_t *audio_ring;
	int audio_codec;       /* codec ID from ring header */
	int audio_sample_rate; /* sample rate from ring header */
	int audio_adts_rate;   /* rate declared in ADTS (core rate for HE-AAC) */

	/* Snapshot read buffer (shared, single-threaded) */
	uint8_t *snap_buf;
	uint32_t snap_buf_size;

	/* MJPEG fan-out buffer and per-ring read cursors (main loop only) */
	uint8_t *frame_buf;
	uint32_t frame_buf_size; /* largest ring frame */
	uint32_t frame_buf_cap;	 /* + EXIF and signing headroom */
	uint64_t jpeg_read_seqs[RHD_MAX_JPEG];
	/* When each ring last yielded a frame, monotonic ms. A ring that owes
	 * a frame and has gone quiet for longer than a frame interval is asked
	 * whether it is still the ring we opened. */
	int64_t jpeg_last_frame_ms[RHD_MAX_JPEG];

	/* JPEG capture-time EXIF + snapshot signing */
	bool exif_timestamp;
	bool sign_ok; /* sign_snapshots enabled and key loaded */
	rss_sign_key_t sign_key;

	volatile sig_atomic_t *running;
	rss_ctrl_t *ctrl;

	/* Basic auth (empty = no auth) */
	char auth_user[128];
	char auth_pass[128];

#ifdef RSS_HAS_TLS
	rss_tls_ctx_t *tls;
#endif
} rhd_server_t;

/* Address helpers — use shared rss_net.h */
#define client_addr_str rss_addr_str
#define client_port	rss_addr_port

/* ── HTTP I/O functions (rhd_http.c) ── */

ssize_t rhd_write(rhd_client_t *c, const void *buf, size_t len);
ssize_t rhd_write_nb(rhd_client_t *c, const void *buf, size_t len);
ssize_t rhd_read(rhd_client_t *c, void *buf, size_t len);
ssize_t rhd_read_raw(rhd_client_t *c, void *buf, size_t len);
int rhd_tls_handshake_start(rhd_client_t *c, int wake_fd);
int rhd_tls_handshake_poll(rhd_client_t *c);
void rhd_tls_handshake_abort(rhd_client_t *c);
void http_send(rhd_client_t *c, const char *status, const char *content_type, const void *body,
	       int body_len);
void http_send_fd(int fd, const char *status, const char *content_type, const void *body,
		  int body_len);
int http_send_async(rhd_client_t *c, int epoll_fd, const char *content_type, const void *body,
		    uint32_t body_len);
void http_error(rhd_client_t *c, const char *status, const char *msg);
void http_401(rhd_client_t *c);
bool http_check_auth(const rhd_server_t *srv, const char *request);
void http_send_mjpeg_header(rhd_client_t *c);
int nb_write_all(rhd_client_t *c, const void *buf, size_t len);
int http_send_mjpeg_frame(rhd_client_t *c, const uint8_t *data, uint32_t len);

/* ── Audio streaming (rhd_audio.c) ── */

int rhd_audio_send_header(rhd_client_t *c, int codec, int sample_rate);
int rhd_audio_send_frame(rhd_client_t *c, int codec, int sample_rate, const uint8_t *data,
			 uint32_t len, uint32_t page_seq, uint64_t granule);

#endif /* RHD_H */
