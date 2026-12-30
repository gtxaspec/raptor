/*
 * test_rhd_slots.c -- who is allowed to keep holding one of the eight slots
 *
 * A camera serves RHD_MAX_CLIENTS connections at once and refuses the ninth
 * with 503. Before this, the only connection the daemon ever took a slot back
 * from on its own was one it was mid-reply to; a connection that opened and
 * then said nothing kept its slot until the daemon restarted. Eight of those
 * cost nothing to make and turned off snapshots, MJPEG and the console.
 *
 * So the question each of these asks is the same one: is this client still
 * owing the server a request, or is it in some state that already carries its
 * own deadline? Only the first kind may be dropped for going quiet. The four
 * tests that say "kept" are the ones that matter -- a timeout that also reaped
 * live streams would be a worse bug than the one it replaced.
 *
 * Time is passed in rather than waited for; nothing here sleeps.
 */
#include <string.h>

#include "greatest.h"

#include "../rhd/rhd.h"

/* A client that connected at t=0 and has done nothing since. */
static rhd_client_t at_rest(void)
{
	rhd_client_t c;
	memset(&c, 0, sizeof(c));
	c.recv_start = 0;
	return c;
}

static const int64_t LATE = RHD_RECV_TIMEOUT_MS + 1;

TEST a_client_that_never_asks_for_anything_is_dropped(void)
{
	rhd_client_t c = at_rest();

	ASSERT(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * The half-open connection does not have to be silent. Sending a request line
 * and stopping short of the blank line that ends the headers is the cheaper
 * attack, because it looks like a real client to anything watching bytes.
 */
TEST a_half_sent_request_does_not_buy_more_time(void)
{
	rhd_client_t c = at_rest();
	const char *partial = "GET / HTTP/1.1\r\n";

	memcpy(c.recv_buf, partial, strlen(partial));
	c.recv_len = strlen(partial);

	ASSERT(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * The window is for a real client on a bad link, so it has to be a window and
 * not a race: a request still arriving is not late.
 */
TEST a_client_still_within_the_window_is_kept(void)
{
	rhd_client_t c = at_rest();

	ASSERT_FALSE(rhd_client_recv_expired(&c, RHD_RECV_TIMEOUT_MS / 2));
	ASSERTm("the deadline itself is not yet past",
		!rhd_client_recv_expired(&c, RHD_RECV_TIMEOUT_MS));
	PASS();
}

/*
 * An MJPEG client asks once and then holds the connection open for hours by
 * design. It is the obvious thing to break here.
 */
TEST an_mjpeg_stream_is_kept(void)
{
	rhd_client_t c = at_rest();
	c.is_mjpeg = true;

	ASSERT_FALSE(rhd_client_recv_expired(&c, LATE));
	PASS();
}

TEST an_audio_stream_is_kept(void)
{
	rhd_client_t c = at_rest();
	c.is_audio = true;

	ASSERT_FALSE(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * A parked /snap is waiting on an idle JPEG encoder, not on the client, and
 * RHD_SNAP_TIMEOUT_MS already bounds it.
 */
TEST a_parked_snapshot_is_kept(void)
{
	rhd_client_t c = at_rest();
	c.snap_pending = true;
	c.snap_deadline = LATE + RHD_SNAP_TIMEOUT_MS;

	ASSERT_FALSE(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * A response still draining belongs to RHD_SEND_TIMEOUT_MS, which is shorter
 * than this one; reaping it here would take the connection away mid-reply.
 */
TEST a_draining_response_is_kept(void)
{
	rhd_client_t c = at_rest();
	uint8_t body[] = "HTTP/1.1 200 OK\r\n\r\n";

	c.send_buf = body;
	c.send_len = sizeof(body);

	ASSERT_FALSE(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * A TLS handshake runs on its own thread under RHD_TLS_HANDSHAKE_MS. Reaping
 * the client here would close the socket under that thread.
 */
TEST a_client_in_its_tls_handshake_is_kept(void)
{
	rhd_client_t c = at_rest();
	c.hs_running = true;

	ASSERT_FALSE(rhd_client_recv_expired(&c, LATE));
	PASS();
}

/*
 * A full table must not be what keeps a real client out. The newcomer takes
 * the slot of the connection that has waited longest for a request that is not
 * coming -- and of nobody else.
 */
static const int64_t OLD_ENOUGH = RHD_EVICT_MIN_AGE_MS + 1;

TEST the_oldest_idle_connection_is_the_one_evicted(void)
{
	rhd_client_t a = at_rest(), b = at_rest(), c = at_rest();
	rhd_client_t *table[] = {&a, &b, &c};

	a.recv_start = 3000;
	b.recv_start = 1000;
	c.recv_start = 2000;

	ASSERT_EQ(1, rhd_evict_candidate(table, 3, 3000 + OLD_ENOUGH));
	PASS();
}

TEST a_connection_too_young_to_have_asked_is_not_evicted(void)
{
	rhd_client_t a = at_rest();
	rhd_client_t *table[] = {&a};

	a.recv_start = 0;

	ASSERT_EQ(-1, rhd_evict_candidate(table, 1, 500));
	ASSERT_EQ(0, rhd_evict_candidate(table, 1, RHD_EVICT_MIN_AGE_MS));
	ASSERT(RHD_EVICT_MIN_AGE_MS >= 500);
	PASS();
}

TEST streams_snapshots_and_replies_are_never_evicted(void)
{
	rhd_client_t mjpeg = at_rest(), audio = at_rest(), snap = at_rest(), reply = at_rest();
	rhd_client_t *table[] = {&mjpeg, &audio, &snap, &reply};
	uint8_t body[] = "x";

	mjpeg.is_mjpeg = true;
	audio.is_audio = true;
	snap.snap_pending = true;
	reply.send_buf = body;

	ASSERT_EQ(-1, rhd_evict_candidate(table, 4, 100 * OLD_ENOUGH));
	PASS();
}

TEST an_idle_one_is_found_among_busy_ones(void)
{
	rhd_client_t mjpeg = at_rest(), idle = at_rest(), audio = at_rest();
	rhd_client_t *table[] = {&mjpeg, &audio, &idle};

	mjpeg.is_mjpeg = true;
	audio.is_audio = true;

	ASSERT_EQ(2, rhd_evict_candidate(table, 3, OLD_ENOUGH));
	PASS();
}

TEST a_client_still_in_its_tls_handshake_can_be_evicted(void)
{
	rhd_client_t a = at_rest();
	rhd_client_t *table[] = {&a};

	a.hs_running = true;

	ASSERT_EQ(0, rhd_evict_candidate(table, 1, OLD_ENOUGH));
	PASS();
}

TEST the_first_request_is_due_within_a_few_seconds(void)
{
	ASSERT(RHD_RECV_TIMEOUT_MS <= 5000);
	PASS();
}

/*
 * The main loop reads a client under the TLS layer only while the client has
 * no send thread using the same connection.
 */
TEST only_streaming_clients_are_kept_off_the_tls_layer(void)
{
	rhd_client_t plain = at_rest(), mjpeg = at_rest(), audio = at_rest();

	mjpeg.is_mjpeg = true;
	audio.is_audio = true;

	ASSERT_FALSE(rhd_client_streaming(&plain));
	ASSERT(rhd_client_streaming(&mjpeg));
	ASSERT(rhd_client_streaming(&audio));
	PASS();
}

/*
 * A response leaves in steps, one in each pass of the main loop, so that a
 * whole 4K picture is not encrypted while everyone else waits.
 */
TEST a_response_leaves_in_bounded_steps(void)
{
	rhd_client_t c = at_rest();
	uint32_t sent = 0;

	c.send_len = 1200 * 1000 + 1;
	while (c.send_off < c.send_len) {
		uint32_t step = rhd_send_step(&c);

		ASSERT(step > 0 && step <= RHD_SEND_STEP);
		c.send_off += step;
		sent += step;
	}
	ASSERT_EQ(c.send_len, sent);
	PASS();
}

/*
 * When the socket fills up in the middle of a step, the TLS layer keeps the
 * record it could not send and reports what went before it. The next write has
 * to end where that one did: a longer one is reported sent and is not.
 */
TEST a_step_cut_short_ends_where_it_would_have(void)
{
	rhd_client_t c = at_rest();
	const uint32_t cuts[] = {1, 4095, 4 * 4095, 16383};

	c.send_len = 3 * RHD_SEND_STEP + 100;
	for (uint32_t start = 0; start < c.send_len; start += RHD_SEND_STEP) {
		c.send_off = start;
		uint32_t end = start + rhd_send_step(&c);

		for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
			if (start + cuts[i] >= end)
				continue;
			c.send_off = start + cuts[i];
			ASSERT_EQ(end, c.send_off + rhd_send_step(&c));
		}
	}
	PASS();
}

/* A client that reads nothing has RHD_SEND_TIMEOUT_MS, asleep or not. */
TEST a_response_nobody_takes_expires(void)
{
	rhd_client_t c = at_rest();
	uint8_t body[] = "x";
	int64_t t = 0;

	c.send_buf = body;
	c.send_took = true;
	while (!rhd_client_send_expired(&c) && t < 60000000) {
		rhd_client_charge_pass(&c, 50000, 50100);
		t += 50100;
	}
	ASSERT(t > RHD_SEND_TIMEOUT_MS * 1000LL && t < RHD_SEND_TIMEOUT_MS * 1000LL + 200000);

	/* A socket that claims to have room, and has none, lets nobody sleep */
	c.send_waited_us = 0;
	for (t = 0; !rhd_client_send_expired(&c) && t < 60000000; t += 1000)
		rhd_client_charge_pass(&c, 0, 1000);
	ASSERT(t <= RHD_SEND_TIMEOUT_MS * 1000LL + 1000);
	PASS();
}

/* Nor does taking a little at a time keep the slot: the waits add up. */
TEST a_response_taken_in_drips_expires(void)
{
	rhd_client_t c = at_rest();
	uint8_t body[] = "x";
	int64_t t;

	c.send_buf = body;
	for (t = 0; !rhd_client_send_expired(&c) && t < 60000000; t += 40100) {
		c.send_took = true;
		rhd_client_charge_pass(&c, 40000, 40100);
	}
	ASSERT(t < RHD_SEND_TIMEOUT_MS * 1000LL + 200000);
	PASS();
}

/*
 * A camera with several viewers can need longer than the timeout to encrypt one
 * picture. That is not the client's doing.
 */
TEST a_client_that_takes_all_it_gets_is_kept(void)
{
	rhd_client_t c = at_rest();
	uint8_t body[] = "x";

	c.send_buf = body;
	for (int i = 0; i < 75; i++) {
		c.send_took = true;
		rhd_client_charge_pass(&c, 100, 200000);
	}
	ASSERT_FALSE(rhd_client_send_expired(&c));
	PASS();
}

SUITE(rhd_slots_suite)
{
	RUN_TEST(a_response_nobody_takes_expires);
	RUN_TEST(a_response_taken_in_drips_expires);
	RUN_TEST(a_client_that_takes_all_it_gets_is_kept);
	RUN_TEST(a_response_leaves_in_bounded_steps);
	RUN_TEST(a_step_cut_short_ends_where_it_would_have);
	RUN_TEST(only_streaming_clients_are_kept_off_the_tls_layer);
	RUN_TEST(the_oldest_idle_connection_is_the_one_evicted);
	RUN_TEST(a_connection_too_young_to_have_asked_is_not_evicted);
	RUN_TEST(streams_snapshots_and_replies_are_never_evicted);
	RUN_TEST(an_idle_one_is_found_among_busy_ones);
	RUN_TEST(a_client_still_in_its_tls_handshake_can_be_evicted);
	RUN_TEST(the_first_request_is_due_within_a_few_seconds);
	RUN_TEST(a_client_in_its_tls_handshake_is_kept);
	RUN_TEST(a_client_that_never_asks_for_anything_is_dropped);
	RUN_TEST(a_half_sent_request_does_not_buy_more_time);
	RUN_TEST(a_client_still_within_the_window_is_kept);
	RUN_TEST(an_mjpeg_stream_is_kept);
	RUN_TEST(an_audio_stream_is_kept);
	RUN_TEST(a_parked_snapshot_is_kept);
	RUN_TEST(a_draining_response_is_kept);
}
