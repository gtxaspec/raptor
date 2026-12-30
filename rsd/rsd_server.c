/*
 * rsd_server.c -- Epoll event loop, connection management
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>

#include "rsd.h"
#include "rsd_conn.h"
#include "rsd_net.h"
#include "rsd_slots.h"
#include "rsd_tls_io.h"
#include <rss_net.h>

#define client_addr_str rss_addr_str
#define client_port	rss_addr_port

/* Called without clients_lock — safe because only the main thread
 * (epoll loop) modifies the client array. No concurrent writers. */
static rsd_client_t *find_client_by_fd(rsd_server_t *srv, int fd)
{
	for (int i = 0; i < srv->client_count; i++) {
		if (srv->clients[i] && srv->clients[i]->fd == fd)
			return srv->clients[i];
	}
	return NULL;
}

static rsd_client_t *find_client_by_rtcp_fd(rsd_server_t *srv, int fd)
{
	for (int i = 0; i < srv->client_count; i++) {
		rsd_client_t *c = srv->clients[i];
		if (c && (c->udp_rtcp_fd == fd || c->audio_udp_rtcp_fd == fd))
			return c;
	}
	return NULL;
}

static rsd_client_t *find_client_by_bc_fd(rsd_server_t *srv, int fd)
{
	for (int i = 0; i < srv->client_count; i++) {
		rsd_client_t *c = srv->clients[i];
		if (c && (c->bc_udp_rtp_fd == fd || c->bc_udp_rtcp_fd == fd))
			return c;
	}
	return NULL;
}

static void remove_client(rsd_server_t *srv, rsd_client_t *client)
{
	if (!client)
		return;

	char addrstr[INET6_ADDRSTRLEN];
	RSS_INFO("client %s:%u disconnected",
		 client_addr_str(&client->addr, addrstr, sizeof(addrstr)),
		 client_port(&client->addr));

	/* Step 1: Remove from client list and stop playback under lock.
	 * This ensures the ring reader threads won't access this client's
	 * transports while we're freeing them. */
	pthread_mutex_lock(&srv->clients_lock);
	client->video.playing = false;
	client->audio.playing = false;
	for (int i = 0; i < srv->client_count; i++) {
		if (srv->clients[i] == client) {
			srv->clients[i] = srv->clients[srv->client_count - 1];
			srv->clients[srv->client_count - 1] = NULL;
			srv->client_count--;
			break;
		}
	}
	pthread_mutex_unlock(&srv->clients_lock);

	/* Step 2: Stop send thread — must complete before freeing transports.
	 * After step 1, the ring readers won't enqueue new frames (client is
	 * removed from list and playing=false). The send thread may be blocked
	 * on a TLS write — signal shutdown and wait for it to finish. */
	if (client->send_thread_running) {
		pthread_mutex_lock(&client->sendq.lock);
		client->sendq.shutdown = true;
		pthread_cond_signal(&client->sendq.cond);
		pthread_mutex_unlock(&client->sendq.lock);
		/* Unblock any in-progress TLS write so the send thread
		 * can observe shutdown promptly instead of waiting for
		 * TCP retransmit timeout on a dead connection. */
		shutdown(client->fd, SHUT_WR);
		pthread_join(client->send_tid, NULL);
		client->send_thread_running = false;
	}
	rsd_sendq_destroy(&client->sendq);
	pthread_mutex_destroy(&client->write_lock);

	/* Step 3: Now safe to free transports — ring readers and send thread are done */

	/* Send RTCP BYE */
	if (client->video.rtcp) {
		ssize_t bye_ret = Compy_Rtcp_send_bye(client->video.rtcp);
		(void)bye_ret;
	}

	/* Video cleanup — NalTransport or JpegTransport owns the RtpTransport */
	if (client->video.jpeg) {
		VCALL(DYN(Compy_JpegTransport, Compy_Droppable, client->video.jpeg), drop);
		client->video.jpeg = NULL;
		client->video.rtp = NULL;
	} else if (client->video.nal) {
		VCALL(DYN(Compy_NalTransport, Compy_Droppable, client->video.nal), drop);
		client->video.nal = NULL;
		client->video.rtp = NULL;
	}
	if (client->video.rtcp) {
		VCALL(DYN(Compy_Rtcp, Compy_Droppable, client->video.rtcp), drop);
		client->video.rtcp = NULL;
	}

	/* Audio cleanup */
	if (client->audio.rtp) {
		VCALL(DYN(Compy_RtpTransport, Compy_Droppable, client->audio.rtp), drop);
		client->audio.rtp = NULL;
	}
	if (client->audio.rtcp) {
		VCALL(DYN(Compy_Rtcp, Compy_Droppable, client->audio.rtcp), drop);
		client->audio.rtcp = NULL;
	}

	/* Backchannel cleanup */
	if (client->backchannel) {
		VCALL(DYN(Compy_Backchannel, Compy_Droppable, client->backchannel), drop);
		client->backchannel = NULL;
	}
	if (client->bc_recv)
		rsd_bc_dec_deinit(&client->bc_recv->dec);
	free(client->bc_recv);
	client->bc_recv = NULL;
	if (client->bc_has_rtcp_t) {
		VCALL_SUPER(client->bc_rtcp_t, Compy_Droppable, drop);
		client->bc_has_rtcp_t = false;
	}
	if (client->speaker_ring) {
		rss_ring_destroy(client->speaker_ring);
		client->speaker_ring = NULL;
	}

	/* Close UDP sockets if used */
	if (client->udp_rtp_fd >= 0)
		close(client->udp_rtp_fd);
	if (client->udp_rtcp_fd >= 0) {
		if (client->rtcp_in_epoll)
			epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, client->udp_rtcp_fd, NULL);
		close(client->udp_rtcp_fd);
	}
	if (client->audio_udp_rtp_fd >= 0)
		close(client->audio_udp_rtp_fd);
	if (client->audio_udp_rtcp_fd >= 0) {
		if (client->audio_rtcp_in_epoll)
			epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, client->audio_udp_rtcp_fd, NULL);
		close(client->audio_udp_rtcp_fd);
	}
	if (client->bc_udp_rtp_fd >= 0) {
		if (client->bc_rtp_in_epoll)
			epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, client->bc_udp_rtp_fd, NULL);
		close(client->bc_udp_rtp_fd);
	}
	if (client->bc_udp_rtcp_fd >= 0) {
		if (client->bc_rtcp_in_epoll)
			epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, client->bc_udp_rtcp_fd, NULL);
		close(client->bc_udp_rtcp_fd);
	}

	/* TLS shutdown and cleanup */
#ifdef COMPY_HAS_TLS
	if (client->tls) {
		compy_tls_shutdown(client->tls);
		Compy_TlsConn_free(client->tls);
		client->tls = NULL;
	}
#endif

	/* Remove from epoll and close TCP fd */
	epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, client->fd, NULL);
	close(client->fd);

	free(client->cw.batch);
	free(client);
}

/* Make room for a new connection by dropping the oldest one that never got a
 * request through: silent sockets must not keep real clients out. */
static bool evict_unauthenticated(rsd_server_t *srv)
{
	bool authed[RSD_MAX_CLIENTS];
	int64_t at[RSD_MAX_CLIENTS];
	int n = srv->client_count < RSD_MAX_CLIENTS ? srv->client_count : RSD_MAX_CLIENTS;

	for (int i = 0; i < n; i++) {
		authed[i] = srv->clients[i]->authed;
		at[i] = srv->clients[i]->connected_us;
	}
	int pick = rsd_pick_evictee(authed, at, n);
	if (pick < 0)
		return false;

	rsd_client_t *victim = srv->clients[pick];
	char addr[INET6_ADDRSTRLEN];
	RSS_WARN("slots full: dropping %s:%u, no accepted request yet",
		 client_addr_str(&victim->addr, addr, sizeof(addr)), client_port(&victim->addr));
	remove_client(srv, victim);
	return true;
}

/* The client record, send thread and slot for an accepted connection; tls is
 * the finished handshake or NULL. */
static void admit_client(rsd_server_t *srv, int fd, const struct sockaddr_storage *addrp,
			 void *tls);

static void handshake_start(rsd_server_t *srv, int fd, const struct sockaddr_storage *addr);

#ifdef COMPY_HAS_TLS
static void *handshake_thread(void *arg)
{
	rsd_handshake_t *h = arg;
	h->conn = Compy_TlsConn_accept(h->ctx, h->fd);
	atomic_store(&h->done, true);
	return NULL;
}

/* Collect a finished (or cut) handshake: admit the client, or drop the fd. */
static void handshake_reap(rsd_server_t *srv, rsd_handshake_t *h, bool admit)
{
	pthread_join(h->tid, NULL);
	if (h->conn && admit) {
		admit_client(srv, h->fd, &h->addr, h->conn);
	} else {
		if (admit) {
			char addrstr[INET6_ADDRSTRLEN];
			RSS_WARN("TLS handshake from %s:%u %s",
				 client_addr_str(&h->addr, addrstr, sizeof(addrstr)),
				 client_port(&h->addr), h->cut ? "timed out" : "failed");
		}
		if (h->conn)
			Compy_TlsConn_free(h->conn);
		close(h->fd);
	}
	h->conn = NULL;
	h->used = false;
}

static void handshake_start(rsd_server_t *srv, int fd, const struct sockaddr_storage *addr)
{
	rsd_handshake_t *h = NULL, *oldest = NULL;

	for (int i = 0; i < RSD_MAX_HANDSHAKES; i++) {
		rsd_handshake_t *s = &srv->hs[i];
		if (!s->used) {
			h = s;
			break;
		}
		if (!oldest || s->started_us < oldest->started_us)
			oldest = s;
	}
	if (!h) {
		/* All busy: the oldest is the likeliest to be stalled, and a real
		 * client must not queue behind silent connections. */
		shutdown(oldest->fd, SHUT_RDWR);
		handshake_reap(srv, oldest, false);
		h = oldest;
	}

	h->used = true;
	h->cut = false;
	h->fd = fd;
	h->addr = *addr;
	h->started_us = rss_timestamp_us();
	h->ctx = srv->tls_ctx;
	h->conn = NULL;
	atomic_store(&h->done, false);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	int rc = pthread_create(&h->tid, &attr, handshake_thread, h);
	pthread_attr_destroy(&attr);
	if (rc != 0) {
		h->used = false;
		close(fd);
	}
}

static bool handshakes_pending(const rsd_server_t *srv)
{
	for (int i = 0; i < RSD_MAX_HANDSHAKES; i++) {
		if (srv->hs[i].used)
			return true;
	}
	return false;
}

static void handshakes_poll(rsd_server_t *srv)
{
	int64_t now = rss_timestamp_us();
	for (int i = 0; i < RSD_MAX_HANDSHAKES; i++) {
		rsd_handshake_t *h = &srv->hs[i];
		if (!h->used)
			continue;
		if (atomic_load(&h->done)) {
			handshake_reap(srv, h, true);
		} else if (!h->cut && now - h->started_us > RSD_TLS_HANDSHAKE_SEC * 1000000LL) {
			h->cut = true;
			shutdown(h->fd, SHUT_RDWR);
		}
	}
}

static void handshakes_abort(rsd_server_t *srv)
{
	for (int i = 0; i < RSD_MAX_HANDSHAKES; i++) {
		if (srv->hs[i].used) {
			shutdown(srv->hs[i].fd, SHUT_RDWR);
			handshake_reap(srv, &srv->hs[i], false);
		}
	}
}
#else
static bool handshakes_pending(const rsd_server_t *srv)
{
	(void)srv;
	return false;
}
static void handshakes_poll(rsd_server_t *srv)
{
	(void)srv;
}
static void handshakes_abort(rsd_server_t *srv)
{
	(void)srv;
}
#endif

static void accept_client(rsd_server_t *srv)
{
	struct sockaddr_storage addr;
	socklen_t addrlen = sizeof(addr);
	int fd = accept4(srv->listen_fd, (struct sockaddr *)&addr, &addrlen, SOCK_CLOEXEC);
	if (fd < 0)
		return;

	/* Keep fd blocking for writes — non-blocking would drop RTP packets
	 * when the send buffer fills (large keyframes need multiple writes).
	 * Reads are handled by epoll with EPOLLIN. */
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	/* Bound the kernel backlog as well as the userspace sendq. A buffer large
	 * enough for several access units only turns a slow link into stale video;
	 * blocking writes already split large keyframes across ACK windows. Linux
	 * doubles the requested value and caps it at net.core.wmem_max, so report
	 * the effective size for board diagnostics. */
	int sndbuf = srv->tcp_sndbuf;
	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
		RSS_WARN("failed to set TCP send buffer to %d: %s", sndbuf, strerror(errno));
	} else {
		int actual = 0;
		socklen_t actual_len = sizeof(actual);
		if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &actual, &actual_len) == 0)
			RSS_DEBUG("TCP send buffer requested=%d actual=%d", sndbuf, actual);
	}

	/* A write that makes no progress for this long means the player stopped
	 * reading; rsd_client_abort() then cuts the connection. */
	struct timeval snd_to = {.tv_sec = srv->send_timeout};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

#ifdef COMPY_HAS_TLS
	if (srv->tls_ctx) {
		handshake_start(srv, fd, &addr);
		return;
	}
#endif
	admit_client(srv, fd, &addr, NULL);
}

static void admit_client(rsd_server_t *srv, int fd, const struct sockaddr_storage *addrp,
			 void *tls_v)
{
#ifdef COMPY_HAS_TLS
	Compy_TlsConn *tls = tls_v;
#else
	void *tls = tls_v;
#endif
	struct sockaddr_storage addr = *addrp;
	rsd_client_t *client = calloc(1, sizeof(*client));
	if (!client) {
#ifdef COMPY_HAS_TLS
		if (tls)
			Compy_TlsConn_free(tls);
#endif
		close(fd);
		return;
	}
	client->srv = srv;
	client->stream_idx = -1; /* until a request names one */
	client->udp_rtp_fd = -1;
	client->udp_rtcp_fd = -1;
	client->audio_udp_rtp_fd = -1;
	client->audio_udp_rtcp_fd = -1;
	client->bc_udp_rtp_fd = -1;
	client->bc_udp_rtcp_fd = -1;
	client->video_rtcp_ch = 0xFF; /* invalid until SETUP sets it */
	client->audio_rtcp_ch = 0xFF;

	client->fd = fd;
	client->addr = addr;
	client->active = true;
	client->waiting_keyframe = true;
	client->last_activity = rss_timestamp_us();
	client->connected_us = client->last_activity;

#ifdef COMPY_HAS_TLS
	client->tls = tls;
	if (tls) {
		/* Backstop for a record that turns out to carry no data: mbedTLS
		 * then reads on, and must not wait for long. */
		struct timeval rcv_to = {.tv_usec = 5000};
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_to, sizeof(rcv_to));
	}
#else
	(void)tls;
#endif

	rsd_conn_writer_init(client);

	struct epoll_event ev = {
		.events = EPOLLIN,
		.data.fd = fd,
	};
	if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
		RSS_ERROR("epoll_ctl add client fd: %s", strerror(errno));
#ifdef COMPY_HAS_TLS
		if (client->tls)
			Compy_TlsConn_free(client->tls);
#endif
		close(fd);
		free(client);
		return;
	}

	/* Early capacity check — main thread is the sole writer of
	 * client_count so a lockless read is safe as an optimistic gate.
	 * The definitive check still happens under clients_lock below. */
	if (srv->client_count >= srv->max_clients && !evict_unauthenticated(srv)) {
		RSS_WARN("max clients reached (%d), rejecting", srv->max_clients);
		goto reject_client;
	}

	/* Initialize send queue and thread before taking the lock —
	 * readers block on clients_lock so keep the critical section short. */
	pthread_mutex_init(&client->write_lock, NULL);
	if (rsd_sendq_init(&client->sendq) != 0) {
		pthread_mutex_destroy(&client->write_lock);
		goto reject_client;
	}
	{
		pthread_attr_t sa;
		pthread_attr_init(&sa);
		pthread_attr_setstacksize(&sa, 128 * 1024);
		int cret = pthread_create(&client->send_tid, &sa, rsd_client_send_thread, client);
		pthread_attr_destroy(&sa);
		if (cret != 0) {
			rsd_sendq_destroy(&client->sendq);
			pthread_mutex_destroy(&client->write_lock);
			goto reject_client;
		}
		client->send_thread_running = true;
	}

	/* Lock only for capacity check + insert */
	pthread_mutex_lock(&srv->clients_lock);
	if (srv->client_count >= srv->max_clients) {
		pthread_mutex_unlock(&srv->clients_lock);
		RSS_WARN("max clients reached (%d), rejecting", srv->max_clients);
		pthread_mutex_lock(&client->sendq.lock);
		client->sendq.shutdown = true;
		pthread_cond_signal(&client->sendq.cond);
		pthread_mutex_unlock(&client->sendq.lock);
		pthread_join(client->send_tid, NULL);
		rsd_sendq_destroy(&client->sendq);
		pthread_mutex_destroy(&client->write_lock);
		goto reject_client;
	}
	srv->clients[srv->client_count++] = client;
	pthread_mutex_unlock(&srv->clients_lock);
	goto accept_done;

reject_client:
	epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
#ifdef COMPY_HAS_TLS
	if (client->tls)
		Compy_TlsConn_free(client->tls);
#endif
	close(fd);
	free(client);
	return;

accept_done:;

	char addrstr[INET6_ADDRSTRLEN];
	RSS_INFO("client %s:%u connected%s (%d/%d)",
		 client_addr_str(&addr, addrstr, sizeof(addrstr)), client_port(&addr),
#ifdef COMPY_HAS_TLS
		 client->tls ? " (TLS)" : "",
#else
		 "",
#endif
		 srv->client_count, srv->max_clients);
}

/* Stop or resume the epoll interest in a client's socket. A client whose
 * buffered request cannot be answered yet must not wake the loop again for
 * the bytes already queued behind it; errors and hangups still arrive. */
static void client_watch(rsd_server_t *srv, rsd_client_t *client, bool on)
{
	struct epoll_event ev = {.events = on ? EPOLLIN : 0, .data.fd = client->fd};
	epoll_ctl(srv->epoll_fd, EPOLL_CTL_MOD, client->fd, &ev);
}

static void client_park(rsd_server_t *srv, rsd_client_t *client, uint8_t wait)
{
	if (!client->deferred) {
		client->deferred = true;
		client->deferred_since = rss_timestamp_us();
		client_watch(srv, client, false);
	}
	client->wait = wait;
}

static void client_unpark(rsd_server_t *srv, rsd_client_t *client)
{
	if (client->tls_more) {
		client_park(srv, client, RSD_WAIT_RECORD);
		return;
	}
	if (!client->deferred)
		return;
	client->deferred = false;
	client->wait = 0;
	client_watch(srv, client, true);
}

/* Answer the buffered request, or park the client until its connection can
 * take the answer without the loop waiting (see rsd_control_lock). */
static void client_dispatch(rsd_server_t *srv, rsd_client_t *client)
{
	if (rsd_handle_rtsp_data(client))
		client_unpark(srv, client);
	else
		client_park(srv, client, RSD_WAIT_REQUEST);
}

#ifdef COMPY_HAS_TLS
#define RSD_TLS_RETRY -2 /* write_lock busy: not the peer's doing, no clock runs */

/* One TLS read that cannot wait. The read holds write_lock (the send thread
 * writes under it, and compy's connection mutex is shared by both) and
 * happens only once the whole next record is queued. Returns bytes read, 0
 * on EOF or error, -1 when the record is not complete, RSD_TLS_RETRY when
 * the lock is busy. */
static ssize_t client_tls_read(rsd_client_t *client, size_t avail)
{
	if (pthread_mutex_trylock(&client->write_lock) != 0)
		return RSD_TLS_RETRY;
	Compy_Writer w = client->cw.inner;
	int ready = VCALL(w, filled) > 0 ? 1 : rsd_tls_record_ready(client->fd);
	if (ready == 0) {
		pthread_mutex_unlock(&client->write_lock);
		return -1;
	}
	if (ready < 0) {
		pthread_mutex_unlock(&client->write_lock);
		return 0;
	}
	ssize_t n = compy_tls_read(client->tls, client->recv_buf + client->recv_len, avail);
	if (n < 0)
		n = 0; /* a failed read ends the connection like an EOF */
	/* decrypted bytes left over (a record larger than avail) raise no
	 * socket event: the tick comes back for them */
	client->tls_more = n > 0 && VCALL(w, filled) > 0;
	pthread_mutex_unlock(&client->write_lock);
	return n;
}
#endif

/* One step for a client: its socket reported data, or it is parked and the
 * tick found it may be able to go on. */
static void client_service(rsd_server_t *srv, rsd_client_t *client, bool readable)
{
	if (client->deferred && client->wait == RSD_WAIT_REQUEST) {
		client_dispatch(srv, client);
		return;
	}
	if (!readable && !(client->deferred && client->wait == RSD_WAIT_RECORD))
		return;

	/* Read into client's buffer */
	size_t avail = sizeof(client->recv_buf) - client->recv_len;
	if (avail == 0) {
		RSS_WARN("client recv buffer full, disconnecting");
		remove_client(srv, client);
		return;
	}

	ssize_t n;
#ifdef COMPY_HAS_TLS
	if (client->tls) {
		n = client_tls_read(client, avail);
		if (n < 0) {
			int64_t now = rss_timestamp_us();
			if (n == -1 && !client->record_since)
				client->record_since = now;
			if (n == -1 &&
			    now - client->record_since > RSD_TLS_RECORD_SEC * 1000000LL) {
				char addrstr[INET6_ADDRSTRLEN];
				RSS_WARN("TLS record from %s:%u incomplete after %ds, "
					 "disconnecting",
					 client_addr_str(&client->addr, addrstr, sizeof(addrstr)),
					 client_port(&client->addr), RSD_TLS_RECORD_SEC);
				remove_client(srv, client);
				return;
			}
			client_park(srv, client, RSD_WAIT_RECORD);
			return;
		}
		client->record_since = 0;
	} else
#endif
		n = read(client->fd, client->recv_buf + client->recv_len, avail);
	if (n <= 0) {
		remove_client(srv, client);
		return;
	}

	client->recv_len += (size_t)n;
	client->last_activity = rss_timestamp_us();
	if (client->deferred && client->wait == RSD_WAIT_RECORD)
		client_unpark(srv, client);
	client_dispatch(srv, client);
}

static void handle_client_data(rsd_server_t *srv, int fd, uint32_t events)
{
	rsd_client_t *client = find_client_by_fd(srv, fd);
	if (!client)
		return;

	if (client->deferred && (events & (EPOLLERR | EPOLLHUP))) {
		remove_client(srv, client);
		return;
	}
	client_service(srv, client, !client->deferred);
}

/* Sensor n (1-2) is expected when it has a [sensorN] name or an enabled
 * rcd camera fills its slot. */
static bool sensor_configured(rss_config_t *cfg, int n)
{
	char sec[24];

	snprintf(sec, sizeof(sec), "sensor%d", n);
	if (rss_config_get_str(cfg, sec, "name", "")[0] != '\0')
		return true;
	if (!rss_config_get_bool(cfg, "cameras", "enabled", false))
		return false;
	for (int i = 1; i <= 4; i++) {
		snprintf(sec, sizeof(sec), "camera%d", i);
		if (rss_config_get_bool(cfg, sec, "enabled", false) &&
		    rss_config_get_int(cfg, sec, "slot", i) == n)
			return true;
	}
	return false;
}

int rsd_server_init(rsd_server_t *srv)
{
	/* Ring names for multi-sensor: sensor 0 = main/sub, sensor N = sN_main/sN_sub */
	static const char *ring_names[RSD_STREAM_COUNT] = {"main",    "sub",	"s1_main", "s1_sub",
							   "s2_main", "s2_sub", "jpeg0",   "jpeg1"};

	/* Try to open audio ring first (fast — no waiting) */
	srv->ring_audio = rss_ring_open("audio");
	if (srv->ring_audio) {
		srv->has_audio = true;
		rss_ring_check_version(srv->ring_audio, "audio");
		/* Seed the SDP cache before any client can DESCRIBE; the
		 * reader thread republishes on every reopen. */
		const rss_ring_header_t *ahdr = rss_ring_get_header(srv->ring_audio);
		atomic_store(&srv->audio_sdp_codec, ahdr->codec);
		atomic_store(&srv->audio_sdp_clock, ahdr->fps_num);
		atomic_store(&srv->audio_sdp_aot, ahdr->profile);
		RSS_INFO("audio ring available");
	}

	/* Try to open video rings. Wait up to 10s for the main ring only
	 * if no audio is available (need at least one ring to serve). */
	srv->video[RSD_STREAM_MAIN].ring = rss_ring_open("main");
	if (!srv->video[RSD_STREAM_MAIN].ring && !srv->has_audio) {
		RSS_INFO("waiting for video ring...");
		for (int i = 0; i < 100; i++) {
			usleep(100000);
			srv->video[RSD_STREAM_MAIN].ring = rss_ring_open("main");
			if (srv->video[RSD_STREAM_MAIN].ring)
				break;
		}
	}
	if (srv->video[RSD_STREAM_MAIN].ring) {
		rss_ring_check_version(srv->video[RSD_STREAM_MAIN].ring, "main");
		RSS_INFO("stream 0 (main) ring available");
	} else {
		RSS_WARN("main video ring not available (is RVD running?)");
	}
	srv->video[RSD_STREAM_MAIN].idx = RSD_STREAM_MAIN;
	srv->video[RSD_STREAM_MAIN].ring_name = ring_names[RSD_STREAM_MAIN];

	/* Try to open remaining video rings (all optional) */
	for (int s = 1; s < RSD_STREAM_COUNT; s++) {
		if (!srv->jpeg_enabled && s >= RSD_STREAM_JPEG)
			continue;
		srv->video[s].ring = rss_ring_open(ring_names[s]);
		srv->video[s].idx = s;
		srv->video[s].ring_name = ring_names[s];
		if (srv->video[s].ring)
			RSS_INFO("stream %d (%s) ring available", s, ring_names[s]);
	}

	/* Must have at least one ring to serve */
	bool has_any_video = false;
	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (srv->video[s].ring) {
			has_any_video = true;
			break;
		}
	}
	if (!has_any_video && !srv->has_audio) {
		RSS_FATAL("no video or audio rings available");
		return -1;
	}

	/* Log and allocate frame buffers for available video rings */
	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (!srv->video[s].ring)
			continue;

		const rss_ring_header_t *hdr = rss_ring_get_header(srv->video[s].ring);
		if (!hdr || hdr->slot_count == 0) {
			RSS_ERROR("ring[%d]: invalid header (slot_count=0), skipping", s);
			rss_ring_close(srv->video[s].ring);
			srv->video[s].ring = NULL;
			continue;
		}
		const char *codec_name = hdr->codec == 0   ? "H.264"
					 : hdr->codec == 1 ? "H.265"
							   : "JPEG";
		RSS_INFO("ring[%d]: %s %ux%u @ %u/%u fps", s, codec_name, hdr->width, hdr->height,
			 hdr->fps_num, hdr->fps_den);
		srv->video[s].last_codec = hdr->codec;
		srv->video[s].last_width = hdr->width;
		srv->video[s].last_height = hdr->height;
		srv->video[s].last_fps_num = hdr->fps_num;
		srv->video[s].last_fps_den = hdr->fps_den;
		srv->video[s].last_profile = hdr->profile;
		srv->video[s].last_level = hdr->level;

		srv->video[s].frame_buf_size = rss_ring_max_frame_size(srv->video[s].ring);
		if (srv->video[s].frame_buf_size < 256 * 1024)
			srv->video[s].frame_buf_size = 256 * 1024;
		srv->video[s].frame_buf = malloc(srv->video[s].frame_buf_size);
		if (!srv->video[s].frame_buf) {
			RSS_FATAL("failed to allocate frame buffer for stream %d", s);
			return -1;
		}
	}

	/* Listen socket: dual-stack IPv6 where the kernel has IPv6, IPv4-only
	 * where it does not. The stages stay open-coded rather than calling
	 * rss_listen_tcp() so a failure still says which step failed — bind
	 * losing to EADDRINUSE is the common one and worth naming. */
	int family = AF_INET6;
	srv->listen_fd = rss_socket_tcp(&family);
	if (srv->listen_fd < 0) {
		RSS_FATAL("socket failed: %s", strerror(errno));
		return -1;
	}
	if (family == AF_INET)
		RSS_INFO("kernel has no IPv6; listening on IPv4 only");

	int one = 1;
	setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	rss_set_nonblocking(srv->listen_fd);

	struct sockaddr_storage addr;
	socklen_t addrlen = rss_sockaddr_any(family, (uint16_t)srv->port, &addr);

	if (bind(srv->listen_fd, (struct sockaddr *)&addr, addrlen) < 0) {
		RSS_FATAL("bind port %d failed: %s", srv->port, strerror(errno));
		close(srv->listen_fd);
		return -1;
	}

	if (listen(srv->listen_fd, 4) < 0) {
		RSS_FATAL("listen failed: %s", strerror(errno));
		close(srv->listen_fd);
		return -1;
	}

	/* Epoll */
	srv->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (srv->epoll_fd < 0) {
		RSS_FATAL("epoll_create1 failed");
		close(srv->listen_fd);
		return -1;
	}

	struct epoll_event ev = {.events = EPOLLIN, .data.fd = srv->listen_fd};
	if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, srv->listen_fd, &ev) < 0)
		RSS_ERROR("epoll_ctl add listen_fd: %s", strerror(errno));

	/* Control socket */
	rss_mkdir_p(RSS_RUN_DIR);
	srv->ctrl = rss_ctrl_listen(RSS_RUN_DIR "/rsd.sock");

	if (srv->ctrl) {
		int ctrl_fd = rss_ctrl_get_fd(srv->ctrl);
		if (ctrl_fd >= 0) {
			ev = (struct epoll_event){.events = EPOLLIN, .data.fd = ctrl_fd};
			if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, ctrl_fd, &ev) < 0)
				RSS_ERROR("epoll_ctl add ctrl_fd: %s", strerror(errno));
		}
	}

	const char *proto = "RTSP";
#ifdef COMPY_HAS_TLS
	if (srv->tls_ctx)
		proto = "RTSPS";
#endif
	RSS_INFO("%s server listening on port %d (dual-stack)", proto, srv->port);
	return 0;
}

static int rsd_ctrl_handler(const char *cmd_json, char *resp_buf, int resp_buf_size, void *userdata)
{
	rsd_server_t *srv = userdata;

	int rc = rss_ctrl_handle_common(cmd_json, resp_buf, resp_buf_size, srv->cfg,
					srv->config_path);
	if (rc >= 0)
		return rc;

	char cmd[64];
	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "missing cmd");

	if (strcmp(cmd, "config-show") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *cfg = cJSON_AddObjectToObject(r, "config");
		cJSON_AddNumberToObject(cfg, "port", srv->port);
		cJSON_AddNumberToObject(cfg, "clients", srv->client_count);
		cJSON_AddNumberToObject(cfg, "max_clients", srv->max_clients);
#ifdef COMPY_HAS_TLS
		cJSON_AddBoolToObject(cfg, "tls", srv->tls_ctx != NULL);
#else
		cJSON_AddBoolToObject(cfg, "tls", false);
#endif
		cJSON_AddStringToObject(cfg, "config_path", srv->config_path);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "clients") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *arr = cJSON_AddArrayToObject(r, "clients");
		pthread_mutex_lock(&srv->clients_lock);
		cJSON_AddNumberToObject(r, "count", srv->client_count);
		for (int i = 0; i < srv->client_count; i++) {
			rsd_client_t *c = srv->clients[i];
			char addr[INET6_ADDRSTRLEN];
			client_addr_str(&c->addr, addr, sizeof(addr));
			cJSON *item = cJSON_CreateObject();
			cJSON_AddStringToObject(item, "ip", addr);
			cJSON_AddNumberToObject(item, "port", client_port(&c->addr));
			cJSON_AddNumberToObject(item, "stream", c->stream_idx);
			cJSON_AddStringToObject(item, "transport", c->is_tcp ? "tcp" : "udp");
			cJSON_AddBoolToObject(item, "video", c->video.playing);
			cJSON_AddBoolToObject(item, "audio", c->audio.playing);
			/* The client picks its backchannel codec by sending
			 * it, so the decoder's last accepted PT is the only
			 * truthful answer to "which one is in use". */
			if (c->backchannel && c->bc_recv) {
				cJSON *bc = cJSON_CreateObject();
				if (c->bc_recv->dec.have_pt)
					cJSON_AddStringToObject(
						bc, "codec",
						rsd_bc_pt_name(c->bc_recv->dec.last_pt));
				else
					cJSON_AddNullToObject(bc, "codec");
				cJSON_AddNumberToObject(bc, "unknown_dropped",
							c->bc_recv->dec.unknown_pt_count);
				cJSON_AddItemToObject(item, "backchannel", bc);
			} else {
				cJSON_AddBoolToObject(item, "backchannel", false);
			}
			/* Include RTCP RR stats if available */
			const Compy_RtcpReportBlock *rr = NULL;
			if (c->video.rtcp)
				rr = Compy_Rtcp_get_last_rr(c->video.rtcp);
			if (rr) {
				cJSON_AddNumberToObject(item, "loss_pct",
							rr->fraction_lost * 100.0 / 256.0);
				cJSON_AddNumberToObject(item, "jitter", rr->interarrival_jitter);
				cJSON_AddNumberToObject(item, "cum_lost", rr->cumulative_lost);
			}
			cJSON_AddItemToArray(arr, item);
		}
		pthread_mutex_unlock(&srv->clients_lock);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "set-backchannel-codecs") == 0) {
		char val[96];
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) != 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "need value, e.g. pcmu,opus (empty = all)");
		char unknown[24];
		uint32_t req = rsd_bc_codecs_parse(val, unknown, sizeof(unknown));
		if (unknown[0]) {
			char err[96];
			snprintf(err, sizeof(err),
				 "unknown codec \"%s\" (know: pcmu,pcma,opus,aac,l16)", unknown);
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, err);
		}
		if (val[0] && !(req & rsd_bc_codecs_available()))
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "none of those codecs are in this build");
		uint32_t eff = rsd_bc_codecs_effective(req);
		/* The offer and dispatch read the config per session, so
		 * this applies to the next SETUP without a restart;
		 * connected backchannels keep the offer they negotiated. */
		rss_config_set_str(srv->cfg, "rtsp", "backchannel_codecs", val);
		char names[48];
		rsd_bc_codec_names(eff, names, sizeof(names));
		if (!(eff & RSD_BC_CODEC_PCMU))
			RSS_WARN("backchannel_codecs excludes PCMU, the ONVIF Profile T "
				 "baseline -- conforming ONVIF clients may fail to talk back");
		RSS_INFO("backchannel codecs set to %s", names);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "backchannel_codecs", names);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	/* Default: status */
	cJSON *r = cJSON_CreateObject();
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddNumberToObject(r, "clients", srv->client_count);
	cJSON_AddNumberToObject(r, "port", srv->port);
#ifdef COMPY_HAS_TLS
	cJSON_AddBoolToObject(r, "tls", srv->tls_ctx != NULL);
#else
	cJSON_AddBoolToObject(r, "tls", false);
#endif
	{
		char names[48];
		cJSON_AddStringToObject(
			r, "backchannel_codecs",
			rsd_bc_codec_names(rsd_bc_enabled_mask(srv->cfg), names, sizeof(names)));
	}
	return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
}

void rsd_server_run(rsd_server_t *srv)
{
	/* Start ring reader threads — set back-pointers before spawn */
	for (int s = 0; s < RSD_STREAM_COUNT; s++)
		srv->video[s].srv = srv;
	pthread_t video_tid[RSD_STREAM_COUNT], audio_tid;
	bool video_started[RSD_STREAM_COUNT] = {false};
	bool audio_started = false;

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);

	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		/* An external camera's rings appear when rcd gets it up, usually
		 * after rsd started: their readers poll for the ring instead of
		 * leaving the stream audio-only for good. */
		bool late_ring = s >= 2 && s < 6 && sensor_configured(srv->cfg, s / 2);
		if (srv->video[s].ring || late_ring) {
			if (pthread_create(&video_tid[s], &attr, rsd_video_reader_thread,
					   &srv->video[s]) == 0)
				video_started[s] = true;
		}
	}
	if (srv->has_audio) {
		if (pthread_create(&audio_tid, &attr, rsd_audio_reader_thread, srv) == 0)
			audio_started = true;
		else
			RSS_ERROR("audio reader thread create failed");
	}
	pthread_attr_destroy(&attr);

	struct epoll_event events[16];
	int ctrl_fd = srv->ctrl ? rss_ctrl_get_fd(srv->ctrl) : -1;
	int audio_retry_count = 0;

	while (rss_running(srv->running)) {
		bool any_deferred = false;
		for (int i = 0; i < srv->client_count; i++)
			any_deferred |= srv->clients[i] && srv->clients[i]->deferred;
		int n = epoll_wait(srv->epoll_fd, events, 16,
				   any_deferred || handshakes_pending(srv) ? 5 : 500);
		for (int i = 0; i < n; i++) {
			int fd = events[i].data.fd;

			if (fd == srv->listen_fd) {
				accept_client(srv);
			} else if (fd == ctrl_fd) {
				rss_ctrl_accept_and_handle(srv->ctrl, rsd_ctrl_handler, srv);
			} else {
				/* Backchannel UDP: both fds of the pair are
				 * receive paths into the compy demuxer. */
				rsd_client_t *bc = find_client_by_bc_fd(srv, fd);
				if (bc) {
					uint8_t ch = (fd == bc->bc_udp_rtcp_fd) ? COMPY_CHANNEL_RTCP
										: COMPY_CHANNEL_RTP;
					uint8_t pkt[2048];
					ssize_t rn;
					while ((rn = rsd_recv_nowait(fd, pkt, sizeof(pkt))) > 0) {
						if (bc->backchannel) {
							Compy_RtpReceiver *rcv =
								Compy_Backchannel_get_receiver(
									bc->backchannel);
							if (rcv)
								Compy_RtpReceiver_feed_at(
									rcv, ch, pkt, (size_t)rn,
									rss_timestamp_us());
						}
						/* A talking client is alive even
						 * if it never PLAYs. */
						bc->last_activity = rss_timestamp_us();
					}
					continue;
				}
				/* Check if this is a UDP RTCP fd */
				rsd_client_t *rc = find_client_by_rtcp_fd(srv, fd);
				if (rc) {
					uint8_t rtcp_buf[512];
					ssize_t rn =
						rsd_recv_nowait(fd, rtcp_buf, sizeof(rtcp_buf));
					Compy_Rtcp *dest = (fd == rc->audio_udp_rtcp_fd)
								   ? rc->audio.rtcp
								   : rc->video.rtcp;
					if (rn > 0 && dest)
						Compy_Rtcp_handle_incoming(dest, rtcp_buf, rn);
					/* Receiver reports prove the peer is alive */
					if (rn > 0)
						rc->last_activity = rss_timestamp_us();
				} else if (find_client_by_fd(srv, fd)) {
					handle_client_data(srv, fd, events[i].events);
				} else {
					/* Stray fd no client owns (leak guard):
					 * deregister so it cannot spin the loop. */
					RSS_WARN("epoll event on orphaned fd %d, removing", fd);
					epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
				}
			}
		}

		/* Requests parked because their connection's write_lock was busy */
		for (int i = srv->client_count - 1; i >= 0; i--) {
			rsd_client_t *c = srv->clients[i];
			if (c && c->deferred)
				client_service(srv, c, false);
		}
		handshakes_poll(srv);

		/* Register any new UDP RTCP fds with epoll (created by SETUP) */
		for (int i = 0; i < srv->client_count; i++) {
			rsd_client_t *c = srv->clients[i];
			if (c && c->udp_rtcp_fd >= 0 && !c->rtcp_in_epoll) {
				fcntl(c->udp_rtcp_fd, F_SETFL,
				      fcntl(c->udp_rtcp_fd, F_GETFL) | O_NONBLOCK);
				struct epoll_event rtcp_ev = {.events = EPOLLIN,
							      .data.fd = c->udp_rtcp_fd};
				if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, c->udp_rtcp_fd,
					      &rtcp_ev) == 0)
					c->rtcp_in_epoll = true;
			}
			if (c && c->audio_udp_rtcp_fd >= 0 && !c->audio_rtcp_in_epoll) {
				fcntl(c->audio_udp_rtcp_fd, F_SETFL,
				      fcntl(c->audio_udp_rtcp_fd, F_GETFL) | O_NONBLOCK);
				struct epoll_event rtcp_ev = {.events = EPOLLIN,
							      .data.fd = c->audio_udp_rtcp_fd};
				if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, c->audio_udp_rtcp_fd,
					      &rtcp_ev) == 0)
					c->audio_rtcp_in_epoll = true;
			}
			if (c && c->bc_udp_rtp_fd >= 0 && !c->bc_rtp_in_epoll) {
				fcntl(c->bc_udp_rtp_fd, F_SETFL,
				      fcntl(c->bc_udp_rtp_fd, F_GETFL) | O_NONBLOCK);
				struct epoll_event bc_ev = {.events = EPOLLIN,
							    .data.fd = c->bc_udp_rtp_fd};
				if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, c->bc_udp_rtp_fd,
					      &bc_ev) == 0)
					c->bc_rtp_in_epoll = true;
			}
			if (c && c->bc_udp_rtcp_fd >= 0 && !c->bc_rtcp_in_epoll) {
				fcntl(c->bc_udp_rtcp_fd, F_SETFL,
				      fcntl(c->bc_udp_rtcp_fd, F_GETFL) | O_NONBLOCK);
				struct epoll_event bc_ev = {.events = EPOLLIN,
							    .data.fd = c->bc_udp_rtcp_fd};
				if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, c->bc_udp_rtcp_fd,
					      &bc_ev) == 0)
					c->bc_rtcp_in_epoll = true;
			}
		}

		/* Receiver reports for backchannel audio (RFC 3550 §6.4.2),
		 * on the SR cadence. The client is the sender on that track,
		 * so the reporting duty lands here; the write_lock is the
		 * same discipline every RTCP send on the connection takes. */
		int64_t rr_now = rss_timestamp_us();
		for (int i = 0; i < srv->client_count; i++) {
			rsd_client_t *c = srv->clients[i];
			if (!c || !c->backchannel || !c->bc_has_rtcp_t)
				continue;
			if (rr_now - c->bc_last_rr < RSD_SR_INTERVAL_US)
				continue;
			Compy_RtpReceiver *rcv = Compy_Backchannel_get_receiver(c->backchannel);
			if (!rcv)
				continue;
			if (!rsd_control_lock(&c->write_lock, c->fd))
				continue; /* due again on the next pass */
			c->bc_last_rr = rr_now;
			uint8_t rr_buf[96];
			ssize_t rr_len = Compy_RtpReceiver_write_rr(
				rcv, RSD_BC_REPORTER_SSRC(c->session_id), rr_now, RSD_BC_CNAME,
				rr_buf, sizeof(rr_buf));
			if (rr_len > 0) {
				struct iovec rr_iov[1] = {
					{.iov_base = rr_buf, .iov_len = (size_t)rr_len}};
				VCALL(c->bc_rtcp_t, transmit,
				      (Compy_IoVecSlice)Slice99_typed_from_array(rr_iov));
			}
			pthread_mutex_unlock(&c->write_lock);
		}

		/* Idle timeout sweep — disconnect clients with no activity.
		 * TCP-interleaved playback proves liveness through the
		 * socket itself (a dead peer surfaces as a send error),
		 * but a vanished UDP client never errors: sendto keeps
		 * succeeding into the void, so a playing UDP session
		 * must show liveness via RTSP keepalives or RTCP RRs or
		 * it leaks a client slot until the daemon restarts. */
		int64_t now = rss_timestamp_us();
		int64_t timeout_us = (int64_t)srv->session_timeout * 1000000;
		for (int i = srv->client_count - 1; i >= 0; i--) {
			rsd_client_t *c = srv->clients[i];
			if (!c)
				continue;
			if (rsd_preauth_expired(c->authed, c->connected_us, now,
						(int64_t)srv->preauth_timeout * 1000000)) {
				char addr[INET6_ADDRSTRLEN];
				RSS_WARN("no accepted request from %s:%u in %ds, disconnecting",
					 client_addr_str(&c->addr, addr, sizeof(addr)),
					 client_port(&c->addr), srv->preauth_timeout);
				remove_client(srv, c);
				continue;
			}
			bool playing = c->video.playing || c->audio.playing;
			bool udp_media = c->udp_rtp_fd >= 0 || c->audio_udp_rtp_fd >= 0 ||
					 c->bc_udp_rtp_fd >= 0;
			if ((!playing || udp_media) && (now - c->last_activity) > timeout_us) {
				char addr[INET6_ADDRSTRLEN];
				RSS_WARN("idle timeout: %s:%u (%ds)",
					 client_addr_str(&c->addr, addr, sizeof(addr)),
					 client_port(&c->addr), srv->session_timeout);
				remove_client(srv, c);
			}
		}

		/* Progress sweep for TCP-interleaved players. The idle
		 * sweep above deliberately spares them: a playing TCP
		 * session proves liveness through the socket (a dead
		 * peer surfaces as a send error, and a peer that stopped
		 * reading mid-stream is cut by send_timeout), but an
		 * encoder that STOPPED -- rvd crashed, the ring is gone
		 * or idle -- leaves the send queue empty: no write ever
		 * blocks, no SO_SNDTIMEO deadline expires, and RTSP
		 * keepalives keep refreshing last_activity, so the idle
		 * sweep passes the client too. The slot then burns until
		 * rsd restarts -- exactly the wedge a go2rtc/Frigate
		 * reader locked two cameras with until reboot (Dec 2026
		 * diagnostics).
		 *
		 * The send thread stamps progress_stamp after every queue
		 * entry it hands to the network; PLAY resets it. A stamp
		 * older than stall_timeout means no frame has left for
		 * that long: reap the client -- the same remove_client()
		 * the idle sweep uses. A slow-but-moving link keeps
		 * stamping and is never cut by this. */

		if (srv->stall_timeout > 0) {
			int64_t stall_us = (int64_t)srv->stall_timeout * 1000000;
			for (int i = srv->client_count - 1; i >= 0; i--) {
				rsd_client_t *c = srv->clients[i];
				if (!c || !c->is_tcp)
					continue;
				bool playing = c->video.playing || c->audio.playing;
				if (!playing)
					continue; /* the idle sweep owns non-playing clients */
				int64_t stamp = atomic_load(&c->progress_stamp);
				if (now - stamp <= stall_us)
					continue;
				char addr[INET6_ADDRSTRLEN];
				RSS_WARN("stall timeout: %s:%u made no progress for %ds, "
					 "disconnecting",
					 client_addr_str(&c->addr, addr, sizeof(addr)),
					 client_port(&c->addr), srv->stall_timeout);
				remove_client(srv, c);
			}
		}

		/* Lazy audio ring attach — retry every ~2s until found */
		if (!srv->has_audio && ++audio_retry_count >= 4) {
			audio_retry_count = 0;
			srv->ring_audio = rss_ring_open("audio");
			if (srv->ring_audio) {
				const rss_ring_header_t *ahdr =
					rss_ring_get_header(srv->ring_audio);
				atomic_store(&srv->audio_sdp_codec, ahdr->codec);
				atomic_store(&srv->audio_sdp_clock, ahdr->fps_num);
				atomic_store(&srv->audio_sdp_aot, ahdr->profile);
				pthread_attr_t a_attr;
				pthread_attr_init(&a_attr);
				pthread_attr_setstacksize(&a_attr, 128 * 1024);
				if (pthread_create(&audio_tid, &a_attr, rsd_audio_reader_thread,
						   srv) == 0) {
					srv->has_audio = true;
					audio_started = true;
					RSS_INFO("audio ring attached (late)");
				} else {
					RSS_ERROR("audio reader thread create failed");
					rss_ring_close(srv->ring_audio);
					srv->ring_audio = NULL;
				}
				pthread_attr_destroy(&a_attr);
			}
		}
	}

	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (video_started[s])
			pthread_join(video_tid[s], NULL);
	}
	if (audio_started)
		pthread_join(audio_tid, NULL);
}

void rsd_server_deinit(rsd_server_t *srv)
{
	handshakes_abort(srv);

	/* Remove all clients */
	while (srv->client_count > 0)
		remove_client(srv, srv->clients[0]);

	if (srv->ctrl)
		rss_ctrl_destroy(srv->ctrl);

	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (srv->video[s].ring)
			rss_ring_close(srv->video[s].ring);
		free(srv->video[s].frame_buf);
	}
	if (srv->ring_audio)
		rss_ring_close(srv->ring_audio);

	if (srv->epoll_fd >= 0)
		close(srv->epoll_fd);

	if (srv->listen_fd >= 0)
		close(srv->listen_fd);
}
