/*
 * rsd.h -- RSD internal shared state
 */

#ifndef RSD_H
#define RSD_H

#include <compy.h>

#include "rsd_backchannel.h"
#include "rsd_sendq.h"
#include <rss_ipc.h>
#include <rss_common.h>
#include <rss_sei.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <netinet/in.h>

#define RSD_MAX_CLIENTS	      8
#define RSD_VIDEO_PT	      96
#define RSD_JPEG_PT	      26
#define RSD_VIDEO_CLOCK	      90000
#define RSD_BUF_SIZE	      4096
#define RSD_TLS_HANDSHAKE_SEC 5 /* whole TLS handshake, not each read of it */
#define RSD_TLS_RECORD_SEC    5 /* a started TLS record must complete in this time */
#define RSD_MAX_HANDSHAKES    8
#define RSD_IDLE_TIMEOUT_SEC  60 /* disconnect idle clients (slowloris protection) */

/* RTCP Sender Report cadence (RFC 3550 recommends ~5 s).  The first SR
 * goes out ~1 s after PLAY so NVRs (ffmpeg/Frigate/go2rtc) get their
 * NTP<->RTP anchor inside their probe window; afterwards the periodic
 * SRs let them re-anchor A/V sync against clock drift. */
#define RSD_SR_INTERVAL_US 5000000
#define RSD_SR_FIRST_US	   1000000

/* Audio codec IDs (matches RAD ring codec field) */
#define RSD_CODEC_PCMU 0
#define RSD_CODEC_PCMA 8
#define RSD_CODEC_L16  11
#define RSD_CODEC_AAC  97
#define RSD_CODEC_OPUS 111

/* RTP payload types for audio. Backchannel PTs live in
 * rsd_backchannel.h next to their decoders. */
#define RSD_AUDIO_PT_L16  98  /* dynamic PT for L16 */
#define RSD_AUDIO_PT_AAC  97  /* dynamic PT for AAC (RFC 3640) */
#define RSD_AUDIO_PT_OPUS 111 /* dynamic PT for Opus (RFC 7587) */

/* The RTCP identity rsd reports under on the backchannel. The RR
 * cadence and the TEARDOWN leave compound must agree on both, or the
 * BYE removes a participant nobody ever saw. */
#define RSD_BC_REPORTER_SSRC(session_id) ((uint32_t)(session_id) ^ 0x52534452u)
#define RSD_BC_CNAME			 "raptor-rsd"

/* Stream index for per-ring state */
#define RSD_STREAM_MAIN	    0
#define RSD_STREAM_SUB	    1
#define RSD_STREAM_JPEG	    6
#define RSD_STREAM_JPEG_SUB 7
#define RSD_STREAM_COUNT    8 /* main+sub per sensor (6) + jpeg main+sub (2) */

/* Backchannel audio receiver (rsd_session.c implements the
 * Compy_AudioReceiver interface on it; decode state lives in the
 * embedded rsd_bc_dec_t so every teardown path can deinit it). */
typedef struct {
	rss_ring_t **speaker_ring_ptr; /* points to client->speaker_ring */
	rsd_bc_dec_t dec;
} rsd_bc_recv_t;

/* Per-client stream state */
typedef struct {
	Compy_RtpTransport *rtp;
	Compy_NalTransport *nal;   /* H.264/H.265 video */
	Compy_JpegTransport *jpeg; /* JPEG video (RFC 2435) */
	Compy_Rtcp *rtcp;
	int64_t last_rtcp;
	atomic_bool playing;
} rsd_stream_t;

/* Send queue: types and policy live in rsd_sendq.h */

/* Writer handed to compy for every byte a client's connection carries; see
 * rsd_session.c. */
typedef struct rsd_conn_writer {
	Compy_Writer inner;
	struct rsd_client *client;
	/* Packets of one NAL unit, gathered so that the network stack runs once
	 * for all of them. Only used, and never left filled, under write_lock. */
	char *batch;
	size_t batch_len;
	bool batching;
} rsd_conn_writer_t;

#define RSD_BATCH_SIZE	 (16 * 1024) /* also the largest TLS record */

#define RSD_WAIT_REQUEST 1 /* a buffered request awaits write_lock */
#define RSD_WAIT_RECORD	 2 /* TLS: the next record is not all here yet */

/* Per-client state */
typedef struct rsd_client {
	struct rsd_server *srv; /* back-pointer to server (set once at accept) */
	int fd;
	struct sockaddr_storage addr;
#ifdef COMPY_HAS_TLS
	Compy_TlsConn *tls;
#endif
	uint64_t session_id;
	rsd_stream_t video;
	rsd_stream_t audio;
	uint64_t video_read_seq;
	bool waiting_keyframe;
	bool active;
	uint32_t video_ts_offset;      /* subtracted from global RTP ts for per-client rebase */
	uint32_t video_ts_rand;	       /* random initial offset (declared in RTP-Info rtptime) */
	bool video_ts_base_set;	       /* true after first keyframe sets the offset */
	uint32_t last_video_client_ts; /* per-client monotonic enforcement */
	bool has_last_video_client_ts;
	uint32_t audio_ts_offset;
	uint32_t audio_ts_rand;
	bool audio_ts_base_set;
	uint32_t last_audio_client_ts; /* per-client monotonic enforcement */
	bool has_last_audio_client_ts;
	bool is_tcp;
	int stream_idx;	      /* RSD_STREAM_*, -1 until a request names one */
	uint32_t video_codec; /* RSS_CODEC_H264 or RSS_CODEC_H265 */

	/* Backchannel (client → server audio) */
	Compy_Backchannel *backchannel;
	rss_ring_t *speaker_ring; /* created on first backchannel packet */
	rsd_bc_recv_t *bc_recv;	  /* kept alive for the compy callback */
	/* RTCP transport for the receiver reports rsd owes the client's
	 * sender (RFC 3550 §6.4.2), valid while bc_has_rtcp_t. */
	Compy_Transport bc_rtcp_t;
	bool bc_has_rtcp_t;
	int64_t bc_last_rr; /* last RR instant, armed at SETUP */

	/* TCP interleaved channel numbers (for RTCP routing) */
	uint8_t video_rtcp_ch; /* RTCP channel for video (default 1) */
	uint8_t audio_rtcp_ch; /* RTCP channel for audio (default 3) */

	/* UDP socket fds (for cleanup) */
	int udp_rtp_fd; /* video track UDP pair */
	int udp_rtcp_fd;
	bool rtcp_in_epoll;   /* true once udp_rtcp_fd is added to epoll */
	int audio_udp_rtp_fd; /* audio track UDP pair (UDP transport only) */
	int audio_udp_rtcp_fd;
	bool audio_rtcp_in_epoll;
	/* Backchannel UDP pair. Unlike the send-only pairs above, BOTH
	 * fds are read: RTP carries the client's audio, RTCP its sender
	 * reports. */
	int bc_udp_rtp_fd;
	int bc_udp_rtcp_fd;
	bool bc_rtp_in_epoll;
	bool bc_rtcp_in_epoll;

	/* Deferred PLAY — set inside compy callback, applied after
	 * write_lock is released to avoid lock-order inversion with
	 * clients_lock (reader threads take clients_lock → write_lock). */
	bool play_pending;

	/* DESCRIBE parked until the stream's parameter sets are cached: the
	 * time it gives up (0 = not waiting), and the request to dispatch
	 * again instead of consuming it. */
	int64_t describe_deadline_us;
	bool describe_retry;

	/* RTSP parse buffer */
	char recv_buf[RSD_BUF_SIZE];
	size_t recv_len;

	/* Connection tracking */
	int64_t last_activity; /* monotonic timestamp (us) */
	int64_t connected_us;  /* when it was accepted */
	bool authed;	       /* a request has passed the auth check (or none is set) */
	/* A parked request is dispatched again, whole, until it can be answered
	 * (a DESCRIBE waiting for parameter sets): its auth check is not repeated.
	 * A Digest answer with qop=auth carries a counter the second check would
	 * take for a replay. */
	bool auth_retry_ok;
	uint32_t auth_retry_cseq;

	/* Write mutex — serializes RTP data (send thread) and RTSP
	 * responses (server thread) on TCP interleaved connections. */
	pthread_mutex_t write_lock;
	rsd_conn_writer_t cw;
	atomic_bool aborted;	/* a write failed or timed out; the fd is shut down */
	atomic_bool ctl_wanted; /* the event loop is waiting to take write_lock */
	bool deferred;		/* parked, fd out of epoll; see RSD_WAIT_* */
	uint8_t wait;
	int64_t record_since; /* TLS: since when the next record has been incomplete */
	bool tls_more;	      /* TLS: decrypted bytes still held by the library */
	int64_t deferred_since;

	/* Send queue (per-client, decouples reader from I/O) */
	rsd_sendq_t sendq;
	pthread_t send_tid;
	bool send_thread_running;

	/* Progress watchdog (stall_timeout). The send thread stamps it
	 * after every queue entry it hands to the network; PLAY resets it;
	 * the event-loop sweep reaps the client when the stamp goes stale.
	 * Covers progress the send thread cannot see (a dead encoder ring
	 * empties the queue entirely, so no write ever blocks and no
	 * SO_SNDTIMEO deadline expires), see rsd_server.c. */
	atomic_ullong progress_stamp; /* CLOCK_MONOTONIC us (atomic_bool would truncate!) */
} rsd_client_t;

/*
 * Per-ring reader state.
 * ring pointer: written only by the reader thread (open/close), read
 * by the session thread during DESCRIBE/SETUP via a local snapshot.
 * Pointer-sized loads are naturally atomic on MIPS32; the snapshot
 * pattern handles TOCTOU. Not _Atomic to avoid seq_cst overhead on
 * the ~15 hot-path accesses in the reader thread.
 */
typedef struct {
	struct rsd_server *srv; /* back-pointer to server */
	rss_ring_t *ring;
	uint64_t read_seq;
	uint8_t *frame_buf;
	uint32_t frame_buf_size;
	int idx;
	const char *ring_name; /* for reconnection after RVD restart */

	/* Cached stream info — written by reader thread on ring open,
	 * read by session thread during DESCRIBE. Atomic to avoid
	 * TSAN races between reader and session threads. */
	_Atomic uint32_t last_codec;
	_Atomic uint32_t last_width;
	_Atomic uint32_t last_height;
	_Atomic uint32_t last_fps_num;
	_Atomic uint32_t last_fps_den;
	_Atomic uint8_t last_profile;
	_Atomic uint8_t last_level;

	/* Cached parameter sets for SDP.
	 * H.264: SPS + PPS (sprop-parameter-sets, RFC 6184)
	 * H.265: VPS + SPS + PPS (sprop-vps/sps/pps, RFC 7798)
	 * Written by the reader thread (release), read by session thread
	 * during DESCRIBE (acquire). Lengths are atomic to prevent torn
	 * reads of the buffer data. */
	uint8_t vps[128];
	uint8_t sps[256];
	uint8_t pps[64];
	_Atomic uint16_t vps_len;
	_Atomic uint16_t sps_len;
	_Atomic uint16_t pps_len;

	/* Set by a DESCRIBE that found no parameter sets cached; the reader
	 * thread, which owns the ring, asks the producer for an IDR. */
	atomic_bool params_wanted;
} rsd_ring_ctx_t;

#ifdef COMPY_HAS_TLS
/* A TLS handshake in flight. compy's accept blocks on the socket, so it runs
 * on its own thread; the event loop cuts it at its deadline by shutting the
 * socket down. */
typedef struct {
	pthread_t tid;
	bool used;
	bool cut;
	int fd;
	struct sockaddr_storage addr;
	int64_t started_us;
	atomic_bool done;
	Compy_TlsContext *ctx;
	Compy_TlsConn *conn;
} rsd_handshake_t;
#endif

/* Server state */
typedef struct rsd_server {
	int listen_fd;
	int epoll_fd;
	rss_ctrl_t *ctrl;
	rss_config_t *cfg;
	const char *config_path;

	/* Clients */
	rsd_client_t *clients[RSD_MAX_CLIENTS];
	int client_count;
	pthread_mutex_t clients_lock;

	/* Video rings */
	rsd_ring_ctx_t video[RSD_STREAM_COUNT];

	/* Audio ring — same cross-thread access pattern as video ring pointers */
	/* Owned by the audio reader thread: it opens, closes and reopens
	 * the ring as rad restarts. Sessions must never dereference it --
	 * the SDP-relevant fields are cached in the atomics below, written
	 * by the reader at each (re)open (a SETUP racing a reopen once
	 * read a freed header). */
	rss_ring_t *ring_audio;
	_Atomic uint32_t audio_sdp_codec;
	_Atomic uint32_t audio_sdp_clock;
	_Atomic uint32_t audio_sdp_aot; /* ring header "profile": AAC object type */
	uint64_t audio_read_seq;
	bool has_audio;

	volatile sig_atomic_t *running;

	int port;
	int max_clients;     /* runtime limit (≤ RSD_MAX_CLIENTS) */
	int session_timeout; /* RTSP session timeout in seconds */
	int tcp_sndbuf;	     /* TCP send buffer size (bytes) */
	int preauth_timeout; /* seconds a connection may go without one accepted request */
	int send_timeout;    /* seconds a TCP write may make no progress before the client is cut */
	int stall_timeout;   /* seconds a TCP player may show no forward progress before it is
			  cut; 0 disables (see the idle-sweep comment in rsd_server.c) */
	bool rtcp_sr;	     /* send RTCP Sender Reports (default true) */
	bool jpeg_enabled;   /* expose JPEG streams (default false) */
	bool sei_timecode;   /* per-frame ST 0604 UTC SEI (default true) */
	bool idr_on_join;    /* force an IDR when a client joins (default true) */

	/* Digest auth (NULL = no auth required) */
	Compy_Auth *auth;

	/* Custom endpoint aliases, indexed by stream number.
	 *   [0] sensor 0 main — config key: endpoint_main
	 *   [1] sensor 0 sub  — config key: endpoint_sub
	 *   [2] sensor 1 main — config key: endpoint_s1_main
	 *   [3] sensor 1 sub  — config key: endpoint_s1_sub
	 *   [4] sensor 2 main — config key: endpoint_s2_main
	 *   [5] sensor 2 sub  — config key: endpoint_s2_sub
	 * Blank = use default /streamN. Setting an alias disables the default
	 * path for that stream (per-stream security gate). Validated and
	 * populated by rsd_endpoints_load(). */
	char endpoints[RSD_STREAM_COUNT][64];

	/* SDP session name and info */
	char session_name[64];
	char session_info[128];

#ifdef COMPY_HAS_TLS
	/* TLS context for RTSPS (NULL = plain RTSP) */
	Compy_TlsContext *tls_ctx;
	rsd_handshake_t hs[RSD_MAX_HANDSHAKES];
#endif
} rsd_server_t;

/* Send-thread side of write_lock: let a waiting event loop in first, so a
 * connection that keeps the lock busy cannot starve its own keepalives. */
static inline void rsd_send_lock(rsd_client_t *c)
{
	for (int i = 0; i < 20 && atomic_load_explicit(&c->ctl_wanted, memory_order_relaxed); i++)
		usleep(1000);
	pthread_mutex_lock(&c->write_lock);
}

/* rsd_server.c */
int rsd_server_init(rsd_server_t *srv);
void rsd_server_run(rsd_server_t *srv);
void rsd_server_deinit(rsd_server_t *srv);

/* rsd_session.c */
/* Answers every complete request buffered for the client. False when the
 * connection's write_lock was busy: that request is still buffered, call
 * again. */
bool rsd_handle_rtsp_data(rsd_client_t *client);
void rsd_conn_writer_init(rsd_client_t *client);
void rsd_conn_batch_begin(rsd_client_t *client);
bool rsd_conn_batch_end(rsd_client_t *client);
void rsd_client_abort(rsd_client_t *client, bool stalled);
void rsd_endpoints_load(rsd_server_t *srv, rss_config_t *cfg);

/* rsd_ring_reader.c */
void *rsd_video_reader_thread(void *arg);
void *rsd_audio_reader_thread(void *arg);
void *rsd_client_send_thread(void *arg);

#endif /* RSD_H */
