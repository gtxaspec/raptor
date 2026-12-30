/*
 * test_rhd_sendq.c -- what a slow HTTP viewer may keep in memory
 *
 * rhd used to copy every picture into each viewer's queue of four, and once
 * more for the write. At 3840x2160 that is about 7 MB for one viewer on a
 * slow link, and a few of them ran a camera out of memory. These pin the
 * bound: one buffer for all viewers, and nothing waiting but the newest
 * picture. Audio, whose frames follow each other, still queues in order.
 *
 * A reference count that goes wrong is a leak or a use after free, which the
 * sanitizer these run under reports.
 */
#include <string.h>

#include "greatest.h"

#include "../rhd/rhd_sendq.h"

static rhd_frame_t *frame(uint8_t tag)
{
	rhd_frame_t *f = rhd_frame_new(8);
	if (f)
		memset(f->data, tag, 8);
	return f;
}

/* Queue a new frame the way the main loop does: its own reference goes after */
static int push(rhd_sendq_t *q, uint8_t type, uint8_t tag)
{
	rhd_frame_t *f = frame(tag);
	int ret = rhd_sendq_push(q, type, f, 0, 0);
	rhd_frame_unref(f);
	return ret;
}

TEST only_the_newest_picture_waits(void)
{
	rhd_sendq_t q;
	rhd_sendq_entry_t e;
	ASSERT_EQ(0, rhd_sendq_init(&q));

	for (uint8_t i = 1; i <= 10; i++) {
		ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_MJPEG, i));
		ASSERT_EQ(1, q.count);
	}
	ASSERT(rhd_sendq_pop(&q, &e));
	ASSERT_EQ(10, e.frame->data[0]);
	ASSERT_EQ(0, q.count);

	rhd_frame_unref(e.frame);
	rhd_sendq_destroy(&q);
	PASS();
}

TEST viewers_share_one_buffer(void)
{
	rhd_sendq_t q[4];
	for (int i = 0; i < 4; i++)
		ASSERT_EQ(0, rhd_sendq_init(&q[i]));

	rhd_frame_t *f = frame(1);
	for (int i = 0; i < 4; i++)
		ASSERT_EQ(RHD_SENDQ_OK, rhd_sendq_push(&q[i], RHD_FRAME_MJPEG, f, 0, 0));
	ASSERT_EQ(5, f->refs);
	for (int i = 0; i < 4; i++)
		ASSERT_EQ(f, q[i].entries[q[i].tail].frame);

	/* The next picture takes its place in every queue */
	for (int i = 0; i < 4; i++)
		ASSERT_EQ(RHD_SENDQ_OK, push(&q[i], RHD_FRAME_MJPEG, 2));
	ASSERT_EQ(1, f->refs);

	rhd_frame_unref(f);
	for (int i = 0; i < 4; i++)
		rhd_sendq_destroy(&q[i]);
	PASS();
}

/* The one being written is not the queue's to drop */
TEST a_picture_being_sent_outlives_its_replacement(void)
{
	rhd_sendq_t q;
	rhd_sendq_entry_t sending, next;
	ASSERT_EQ(0, rhd_sendq_init(&q));

	ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_MJPEG, 1));
	ASSERT(rhd_sendq_pop(&q, &sending));
	for (uint8_t i = 2; i <= 6; i++)
		ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_MJPEG, i));

	ASSERT_EQ(1, sending.frame->refs);
	ASSERT_EQ(1, sending.frame->data[7]);
	ASSERT_EQ(1, q.count);
	rhd_frame_unref(sending.frame);

	ASSERT(rhd_sendq_pop(&q, &next));
	ASSERT_EQ(6, next.frame->data[0]);
	rhd_frame_unref(next.frame);
	rhd_sendq_destroy(&q);
	PASS();
}

/* The main loop queues what has gathered since its last pass in one go, before
 * a send thread on the same core gets to run: all of it has to fit */
TEST a_pass_of_audio_waits_its_turn_and_a_full_queue_is_emptied(void)
{
	rhd_sendq_t q;
	rhd_sendq_entry_t e;
	ASSERT_EQ(0, rhd_sendq_init(&q));

	for (uint8_t i = 1; i <= RHD_AUDIO_BURST; i++)
		ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_AUDIO, i));
	ASSERT_EQ(RHD_AUDIO_BURST, q.count);
	for (uint8_t i = 1; i <= RHD_AUDIO_BURST; i++) {
		ASSERT(rhd_sendq_pop(&q, &e));
		ASSERT_EQ(i, e.frame->data[0]);
		rhd_frame_unref(e.frame);
	}

	for (uint8_t i = 1; i <= RHD_SENDQ_SLOTS + 1; i++)
		ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_AUDIO, i));
	ASSERT_EQ(1, q.count);
	ASSERT(rhd_sendq_pop(&q, &e));
	ASSERT_EQ(RHD_SENDQ_SLOTS + 1, e.frame->data[0]);
	rhd_frame_unref(e.frame);

	rhd_sendq_destroy(&q);
	PASS();
}

TEST a_queue_shut_down_takes_and_gives_nothing(void)
{
	rhd_sendq_t q;
	rhd_sendq_entry_t e;
	ASSERT_EQ(0, rhd_sendq_init(&q));
	ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_MJPEG, 1));

	q.shutdown = true;
	rhd_frame_t *f = frame(2);
	ASSERT_EQ(-1, rhd_sendq_push(&q, RHD_FRAME_MJPEG, f, 0, 0));
	ASSERT_EQ(1, f->refs);
	ASSERT_FALSE(rhd_sendq_pop(&q, &e));

	/* What still waits goes with the queue */
	rhd_frame_unref(f);
	rhd_sendq_destroy(&q);
	PASS();
}

/* No memory for a frame: what waits stays, and a dead client is still found */
TEST a_missing_frame_queues_nothing(void)
{
	rhd_sendq_t q;
	ASSERT_EQ(0, rhd_sendq_init(&q));
	ASSERT_EQ(RHD_SENDQ_OK, push(&q, RHD_FRAME_MJPEG, 1));

	ASSERT_EQ(RHD_SENDQ_OK, rhd_sendq_push(&q, RHD_FRAME_MJPEG, NULL, 0, 0));
	ASSERT_EQ(1, q.count);
	ASSERT_EQ(1, q.entries[q.tail].frame->data[0]);

	q.shutdown = true;
	ASSERT_EQ(-1, rhd_sendq_push(&q, RHD_FRAME_MJPEG, NULL, 0, 0));
	rhd_sendq_destroy(&q);
	PASS();
}

SUITE(rhd_sendq_suite)
{
	RUN_TEST(only_the_newest_picture_waits);
	RUN_TEST(viewers_share_one_buffer);
	RUN_TEST(a_picture_being_sent_outlives_its_replacement);
	RUN_TEST(a_pass_of_audio_waits_its_turn_and_a_full_queue_is_emptied);
	RUN_TEST(a_queue_shut_down_takes_and_gives_nothing);
	RUN_TEST(a_missing_frame_queues_nothing);
}
