/*
 * test_bitrate.c -- avg_bitrate: the bytes a stream publishes, as bits per second
 */

#include "greatest.h"
#include "../rvd/rvd_bitrate.h"

#define SEC 1000000LL

/* A stream of bytes_per_s, sampled every 100 ms as the main loop does */
static uint32_t run(rvd_bitrate_t *r, uint32_t bytes, uint32_t bytes_per_s, int64_t from,
		    int64_t to)
{
	for (int64_t t = from + SEC / 10; t <= to; t += SEC / 10) {
		bytes += bytes_per_s / 10;
		rvd_bitrate_sample(r, bytes, t);
	}
	return bytes;
}

TEST bitrate_is_bits_per_second(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 5 * SEC);
	uint32_t bytes = run(&r, 0, 375000, 5 * SEC, 65 * SEC);

	ASSERT_EQ(3000000, rvd_bitrate_get(&r, bytes, 65 * SEC));
	PASS();
}

TEST bitrate_is_zero_in_the_first_second(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 0);

	/* one keyframe 40 ms after the start is no 20 Mbit/s */
	ASSERT_EQ(0, rvd_bitrate_get(&r, 100000, 40000));
	ASSERT_EQ(800000, rvd_bitrate_get(&r, 100000, SEC));
	PASS();
}

TEST bitrate_without_a_sample_is_zero(void)
{
	rvd_bitrate_t r = {0};

	ASSERT_EQ(0, rvd_bitrate_get(&r, 100000, 50 * SEC));
	rvd_bitrate_sample(&r, 100000, 50 * SEC);
	ASSERT_EQ(0, rvd_bitrate_get(&r, 100000, 52 * SEC));
	PASS();
}

TEST bitrate_follows_a_change_within_the_window(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 0);
	uint32_t bytes = run(&r, 0, 375000, 0, 60 * SEC);

	bytes = run(&r, bytes, 125000, 60 * SEC, 65 * SEC);
	uint32_t half = rvd_bitrate_get(&r, bytes, 65 * SEC);
	ASSERT(half > 1000000 && half < 3000000);

	bytes = run(&r, bytes, 125000, 65 * SEC, 71 * SEC);
	ASSERT_EQ(1000000, rvd_bitrate_get(&r, bytes, 71 * SEC));
	PASS();
}

TEST bitrate_of_a_stopped_stream_falls_to_zero(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 0);
	uint32_t bytes = run(&r, 0, 375000, 0, 30 * SEC);

	bytes = run(&r, bytes, 0, 30 * SEC, 41 * SEC);
	ASSERT_EQ(0, rvd_bitrate_get(&r, bytes, 41 * SEC));
	PASS();
}

/* 375000 bytes/s wrap the 32-bit count after three hours */
TEST bitrate_survives_the_count_wrapping(void)
{
	rvd_bitrate_t r;
	uint32_t start = UINT32_MAX - 5 * 375000;
	rvd_bitrate_reset(&r, start, 0);
	uint32_t bytes = run(&r, start, 375000, 0, 8 * SEC);

	ASSERT(bytes < start);
	ASSERT_EQ(3000000, rvd_bitrate_get(&r, bytes, 8 * SEC));
	PASS();
}

/* A control command can hold the main thread for seconds: the time that passed counts, not
 * the number of samples */
TEST bitrate_is_right_after_a_gap_between_samples(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 0);
	uint32_t bytes = run(&r, 0, 375000, 0, 20 * SEC);

	bytes += 30 * 375000;
	ASSERT_EQ(3000000, rvd_bitrate_get(&r, bytes, 50 * SEC));
	rvd_bitrate_sample(&r, bytes, 50 * SEC);
	ASSERT_EQ(3000000, rvd_bitrate_get(&r, bytes, 50 * SEC));
	PASS();
}

TEST bitrate_reset_forgets_the_stream_before(void)
{
	rvd_bitrate_t r;
	rvd_bitrate_reset(&r, 0, 0);
	uint32_t bytes = run(&r, 0, 375000, 0, 30 * SEC);

	rvd_bitrate_reset(&r, bytes, 30 * SEC);
	bytes = run(&r, bytes, 125000, 30 * SEC, 32 * SEC);
	ASSERT_EQ(1000000, rvd_bitrate_get(&r, bytes, 32 * SEC));
	PASS();
}

SUITE(bitrate_suite)
{
	RUN_TEST(bitrate_is_bits_per_second);
	RUN_TEST(bitrate_is_zero_in_the_first_second);
	RUN_TEST(bitrate_without_a_sample_is_zero);
	RUN_TEST(bitrate_follows_a_change_within_the_window);
	RUN_TEST(bitrate_of_a_stopped_stream_falls_to_zero);
	RUN_TEST(bitrate_survives_the_count_wrapping);
	RUN_TEST(bitrate_is_right_after_a_gap_between_samples);
	RUN_TEST(bitrate_reset_forgets_the_stream_before);
}
