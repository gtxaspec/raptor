/*
 * What the next rvd learns about privacy (rvd_privacy.c). The file is a test's own.
 */
#include "greatest.h"

#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *priv_path(void)
{
	static char path[64];

	if (!path[0])
		snprintf(path, sizeof(path), "/tmp/rss-test-privacy.%d", (int)getpid());
	return path;
}
#define RSS_PRIVACY_FILE priv_path()
#include "../rvd/rvd_privacy.c"

static rvd_state_t *rvd(int videos)
{
	static rvd_state_t st;

	memset(&st, 0, sizeof(st));
	st.osd_enabled = true;
	for (int i = 0; i < videos; i++)
		snprintf(st.streams[i].cfg_sect, sizeof(st.streams[i].cfg_sect), "stream%d", i);
	/* main's JPEG channel, in main's own section */
	st.streams[videos].is_jpeg = true;
	strcpy(st.streams[videos].cfg_sect, "stream0");
	st.stream_count = videos + 1;
	return &st;
}

static void save(int videos, bool main_on, bool sub_on)
{
	rvd_state_t *st = rvd(videos);

	st->privacy[0] = main_on;
	st->privacy[1] = sub_on;
	rvd_privacy_save(st);
}

static void put(const char *text)
{
	FILE *f = fopen(RSS_PRIVACY_FILE, "w");

	fputs(text, f);
	fclose(f);
}

TEST a_new_rvd_is_private_again(void)
{
	save(2, true, true);
	rvd_state_t *st = rvd(2);
	rvd_privacy_restore(st);
	ASSERT(st->privacy[0]);
	ASSERT(st->privacy[1]);
	ASSERTm("a JPEG channel has no privacy of its own", !st->privacy[2]);
	PASS();
}

TEST off_leaves_no_file(void)
{
	save(2, true, true);
	ASSERT_EQ(0, access(RSS_PRIVACY_FILE, F_OK));
	save(2, false, false);
	ASSERT(access(RSS_PRIVACY_FILE, F_OK) != 0);
	rvd_state_t *st = rvd(2);
	rvd_privacy_restore(st);
	ASSERT(!st->privacy[0]);
	ASSERT(!st->privacy[1]);
	PASS();
}

TEST one_private_stream_stays_the_only_one(void)
{
	save(2, false, true);
	rvd_state_t *st = rvd(3);
	rvd_privacy_restore(st);
	ASSERT(!st->privacy[0]);
	ASSERT(st->privacy[1]);
	ASSERT(!st->privacy[2]);
	PASS();
}

/* All were private: so is one that was switched on in the config meanwhile. */
TEST all_takes_in_a_new_stream(void)
{
	save(2, true, true);
	rvd_state_t *st = rvd(3);
	rvd_privacy_restore(st);
	ASSERT(st->privacy[2]);
	PASS();
}

TEST a_section_is_matched_whole(void)
{
	rvd_stream_t s = {.cfg_sect = "stream1"};

	put("sensor1_stream1\nstream10\n");
	ASSERT(!rvd_privacy_saved(&s));
	put("stream10\nstream1\n");
	ASSERT(rvd_privacy_saved(&s));
	PASS();
}

TEST an_empty_file_hides(void)
{
	rvd_stream_t s = {.cfg_sect = "stream0"};

	put("");
	ASSERT(rvd_privacy_saved(&s));
	PASS();
}

/* A directory, as root could still open any file */
TEST a_file_that_cannot_be_read_hides(void)
{
	rvd_stream_t s = {.cfg_sect = "stream0"};

	unlink(RSS_PRIVACY_FILE);
	ASSERT_EQ(0, mkdir(RSS_PRIVACY_FILE, 0700));
	bool hidden = rvd_privacy_saved(&s);
	rmdir(RSS_PRIVACY_FILE);
	ASSERT(hidden);
	PASS();
}

/* Only the sub was private, then all are, and that cannot be written. */
TEST a_failed_write_hides_every_stream(void)
{
	char tmp[80];

	save(2, false, true);
	snprintf(tmp, sizeof(tmp), "%s.tmp", RSS_PRIVACY_FILE);
	ASSERT_EQ(0, mkdir(tmp, 0700));
	save(2, true, true);
	rmdir(tmp);
	rvd_state_t *st = rvd(2);
	ASSERTm("main is left out", rvd_privacy_saved(&st->streams[0]));
	ASSERT(rvd_privacy_saved(&st->streams[1]));
	PASS();
}

/* Every section name at its longest still fits the list. */
TEST the_longest_list_fits(void)
{
	rvd_state_t *st = rvd(0);

	for (int i = 0; i < RVD_MAX_STREAMS; i++) {
		st->streams[i].is_jpeg = false;
		memset(st->streams[i].cfg_sect, 'a' + i, sizeof(st->streams[i].cfg_sect) - 1);
		st->privacy[i] = i > 0;
	}
	st->stream_count = RVD_MAX_STREAMS;
	rvd_privacy_save(st);
	ASSERT(!rvd_privacy_saved(&st->streams[0]));
	ASSERT(rvd_privacy_saved(&st->streams[RVD_MAX_STREAMS - 1]));
	PASS();
}

/* rvd must not claim a cover it cannot draw; the state is kept for a restart
 * with the OSD on again. */
TEST without_an_osd_nothing_is_claimed(void)
{
	save(2, true, true);
	rvd_state_t *st = rvd(2);
	st->osd_enabled = false;
	rvd_privacy_restore(st);
	ASSERT(!st->privacy[0]);
	ASSERT_EQ(0, access(RSS_PRIVACY_FILE, F_OK));
	PASS();
}

SUITE(privacy_suite)
{
	RUN_TEST(a_new_rvd_is_private_again);
	RUN_TEST(off_leaves_no_file);
	RUN_TEST(one_private_stream_stays_the_only_one);
	RUN_TEST(all_takes_in_a_new_stream);
	RUN_TEST(a_section_is_matched_whole);
	RUN_TEST(an_empty_file_hides);
	RUN_TEST(a_file_that_cannot_be_read_hides);
	RUN_TEST(a_failed_write_hides_every_stream);
	RUN_TEST(the_longest_list_fits);
	RUN_TEST(without_an_osd_nothing_is_claimed);
	unlink(RSS_PRIVACY_FILE);
}
