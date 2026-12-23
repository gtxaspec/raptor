/*
 * test_rmd_event.c -- motion from rvd's zones to rmd's events, and the
 * command that takes them to rmr
 */

#include "greatest.h"
#include "../rmd/rmd_event.h"
#include "../rmr/rmr_event.h"
#include "../rvd/rvd_ivs_strength.h"

#include <string.h>

#define T0  1797120000000000LL /* 2026-12-13T00:00:00Z */
#define SEC 1000000LL

/* ── rvd: strength ── */

TEST strength_is_the_share_of_zones(void)
{
	int z[16] = {0};
	ASSERT_EQ(0, rvd_ivs_strength(z, 16));
	z[3] = 1;
	ASSERT_EQ(7, rvd_ivs_strength(z, 16)); /* 6.25, rounded up */
	z[4] = 5;			       /* any value but 0 */
	ASSERT_EQ(13, rvd_ivs_strength(z, 16));
	for (int i = 0; i < 16; i++)
		z[i] = 1;
	ASSERT_EQ(100, rvd_ivs_strength(z, 16));
	ASSERT_EQ(100, rvd_ivs_strength(z, 3));
	ASSERT_EQ(0, rvd_ivs_strength(z, 0));
	PASS();
}

/* ── rmd: pieces ── */

typedef struct {
	rmd_event_t ev[8];
	int n;
} sent_t;

static void keep(void *user, const rmd_event_t *ev)
{
	sent_t *s = user;
	if (s->n < 8)
		s->ev[s->n] = *ev;
	s->n++;
}

/* A poller that has polled once: what moved before that is not its own */
static rmd_motion_t poller(sent_t *s)
{
	rmd_motion_t m = {.emit = keep, .user = s};
	rmd_motion_poll(&m, 1, 0, 0);
	return m;
}

/* The event ends at the last motion, whose time stays in later polls */
TEST motion_ends_where_it_was_last_seen(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	rmd_motion_poll(&m, 10 * SEC, 0, 0);
	rmd_motion_poll(&m, 11 * SEC, 7, 11 * SEC - 1000);
	rmd_motion_poll(&m, 12 * SEC, 50, 12 * SEC);
	rmd_motion_poll(&m, 14 * SEC, 13, 14 * SEC);
	rmd_motion_poll(&m, 15 * SEC, 13, 14 * SEC); /* the hold */
	ASSERT_EQ(0, s.n);
	for (int64_t t = 16 * SEC; t <= 24 * SEC; t += SEC)
		rmd_motion_poll(&m, t, 0, 14 * SEC);
	ASSERT_EQ(0, s.n); /* it can go on */
	rmd_motion_poll(&m, 24 * SEC + 1, 0, 14 * SEC);
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(11 * SEC - 1000, s.ev[0].start_us);
	ASSERT_EQ(3 * SEC + 1000, s.ev[0].length_us);
	ASSERT_EQ(50, s.ev[0].peak);
	ASSERT_EQ(2, s.ev[0].nsteps);
	ASSERT_EQ(50, s.ev[0].strength[0]);
	ASSERT_EQ(13, s.ev[0].strength[1]);
	rmd_motion_poll(&m, 25 * SEC, 0, 14 * SEC);
	rmd_motion_end(&m);
	ASSERT_EQ(1, s.n);
	PASS();
}

/* One result with motion: an event of no length, with its strength */
TEST motion_of_one_frame_is_an_event(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	rmd_motion_poll(&m, 11 * SEC, 7, 11 * SEC);
	rmd_motion_end(&m); /* rmd stops */
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(0, s.ev[0].length_us);
	ASSERT_EQ(7, s.ev[0].peak);
	ASSERT_EQ(1, s.ev[0].nsteps);
	PASS();
}

TEST motion_is_cut_into_pieces_that_touch(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	for (int64_t t = 5 * SEC; t <= 135 * SEC; t += 700000)
		rmd_motion_poll(&m, t, t < 65 * SEC ? 20 : 80, t);
	ASSERT_EQ(2, s.n);
	rmd_motion_poll(&m, 135 * SEC, 80, 135 * SEC);
	for (int64_t t = 137 * SEC; t <= 146 * SEC; t += SEC)
		rmd_motion_poll(&m, t, 0, 135 * SEC);
	ASSERT_EQ(3, s.n);
	ASSERT_EQ(5 * SEC, s.ev[0].start_us);
	for (int i = 0; i < 2; i++) {
		ASSERT_EQ(60 * SEC, s.ev[i].length_us);
		ASSERT_EQ(RMD_EVENT_STEPS, s.ev[i].nsteps);
		ASSERT_EQ(s.ev[i].start_us + s.ev[i].length_us, s.ev[i + 1].start_us);
	}
	/* the motion at the cut is the next piece's */
	ASSERT_EQ(20, s.ev[0].peak);
	ASSERT_EQ(80, s.ev[1].peak);
	ASSERT_EQ(10 * SEC, s.ev[2].length_us);
	ASSERT_EQ(6, s.ev[2].nsteps); /* the last motion starts one */
	ASSERT_EQ(80, s.ev[2].strength[5]);
	PASS();
}

/* A second of motion every five, all day: one event, still in between,
 * and no more lines than motion that never stops */
TEST motion_that_comes_and_goes_is_one_event(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	const int day = 86400;
	int64_t last = 0;
	for (int t = 0; t < day; t++) {
		if (t % 5 == 0)
			last = (t + 1) * SEC;
		rmd_motion_poll(&m, (t + 1) * SEC, 40, last);
	}
	rmd_motion_end(&m);
	ASSERT_EQ(day / 60, s.n);
	ASSERT_EQ(60 * SEC, s.ev[0].length_us);
	ASSERT_EQ(40, s.ev[0].strength[0]);
	ASSERT_EQ(0, s.ev[0].strength[1]);
	ASSERT_EQ(40, s.ev[0].strength[2]);
	ASSERT_EQ(s.ev[0].start_us + 60 * SEC, s.ev[1].start_us);
	PASS();
}

/* Still for a moment more than the join, with no poll to say so */
TEST motion_after_the_join_is_another_event(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	rmd_motion_poll(&m, 10 * SEC, 30, 10 * SEC);
	rmd_motion_poll(&m, 19 * SEC, 0, 10 * SEC);
	rmd_motion_poll(&m, 21 * SEC, 40, 20 * SEC + 1);
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(30, s.ev[0].peak);
	rmd_motion_end(&m);
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(20 * SEC + 1, s.ev[1].start_us);
	PASS();
}

/* rvd or rmd stood still: the time between is not motion */
TEST motion_across_a_gap_is_two_events(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	rmd_motion_poll(&m, 10 * SEC, 30, 10 * SEC);
	rmd_motion_poll(&m, 11 * SEC, 30, 11 * SEC);
	rmd_motion_poll(&m, 600 * SEC, 40, 600 * SEC);
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(SEC, s.ev[0].length_us);
	rmd_motion_end(&m);
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(600 * SEC, s.ev[1].start_us);
	/* nor when the motions are near and the polls are not */
	m = poller(&s);
	rmd_motion_poll(&m, 10 * SEC, 30, 10 * SEC);
	rmd_motion_poll(&m, 21 * SEC, 30, 19 * SEC);
	ASSERT_EQ(3, s.n);
	ASSERT_EQ(0, s.ev[2].length_us);
	PASS();
}

/* The time a motion had before rmd started is not a motion now, nor is
 * one that does not move on */
TEST an_old_time_is_not_motion(void)
{
	sent_t s = {0};
	rmd_motion_t m = {.emit = keep, .user = &s};
	rmd_motion_poll(&m, 98 * SEC, -1, 0); /* rvd did not answer */
	rmd_motion_poll(&m, 100 * SEC, 30, 99 * SEC);
	rmd_motion_poll(&m, 101 * SEC, 30, 99 * SEC);
	rmd_motion_poll(&m, 102 * SEC, 30, 0);
	rmd_motion_end(&m);
	ASSERT_EQ(0, s.n);
	rmd_motion_poll(&m, 103 * SEC, 30, 102 * SEC + 1); /* between two polls */
	rmd_motion_end(&m);
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(102 * SEC + 1, s.ev[0].start_us);
	PASS();
}

TEST a_detector_with_no_strength_sends_no_motion(void)
{
	sent_t s = {0};
	rmd_motion_t m = poller(&s);
	rmd_motion_poll(&m, 10 * SEC, -1, 0);
	rmd_motion_poll(&m, 11 * SEC, -1, 0);
	rmd_motion_end(&m);
	ASSERT_EQ(0, s.n);
	PASS();
}

/* What rmd sends is what rmr reads, for the longest piece */
TEST the_longest_motion_goes_through(void)
{
	rmd_event_t ev = {.start_us = 20 * SEC,
			  .length_us = 60 * SEC,
			  .peak = 100,
			  .nsteps = RMD_EVENT_STEPS};
	memset(ev.strength, 100, sizeof(ev.strength));
	char cmd[512];
	rmr_event_t e;
	ASSERT(rmd_event_command(&ev, cmd, sizeof(cmd)) > 0);
	ASSERT_EQ(NULL, rmr_event_parse(cmd, 100 * SEC, T0 + 100 * SEC, &e));
	ASSERT_EQ(RMR_CAT_EV_MOTION, e.ev.kind);
	ASSERT_STR_EQ("sub", e.ev.stream);
	ASSERT_EQ(T0 + 20 * SEC, e.ev.start_us);
	ASSERT_EQ(60 * SEC, e.ev.length_us);
	ASSERT_EQ(100, e.ev.value);
	ASSERT(!strncmp(e.ev.extras, "step=2000 s=100,100,", 20));
	int commas = 0;
	for (const char *p = e.ev.extras; *p; p++)
		commas += *p == ',';
	ASSERT_EQ(RMD_EVENT_STEPS - 1, commas);
	ASSERT_EQ(-1, rmd_event_command(&ev, cmd, 64));
	PASS();
}

SUITE(rmd_event_suite)
{
	RUN_TEST(strength_is_the_share_of_zones);
	RUN_TEST(motion_ends_where_it_was_last_seen);
	RUN_TEST(motion_of_one_frame_is_an_event);
	RUN_TEST(motion_is_cut_into_pieces_that_touch);
	RUN_TEST(motion_that_comes_and_goes_is_one_event);
	RUN_TEST(motion_after_the_join_is_another_event);
	RUN_TEST(motion_across_a_gap_is_two_events);
	RUN_TEST(an_old_time_is_not_motion);
	RUN_TEST(a_detector_with_no_strength_sends_no_motion);
	RUN_TEST(the_longest_motion_goes_through);
}
