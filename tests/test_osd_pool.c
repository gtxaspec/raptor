/*
 * test_osd_pool.c -- the OSD pool estimate counts every region rvd will
 * be asked to create, ROD's own detection overlay included.
 */

#include "greatest.h"

#include <stdio.h>
#include <unistd.h>

#include "rvd_osd_pool.h"

#define SUB_OVERLAY(w, h) ((uint32_t)(w) * (uint32_t)(h) * 4)

/* The stock text elements, then whatever the case adds. */
static const char base_conf[] = "[stream0]\nwidth = 1920\nheight = 1080\n"
				"[stream1]\nwidth = 640\nheight = 360\n"
				"[osd.timestamp]\ntemplate = %Y-%m-%d %H:%M:%S\n"
				"[osd.camera]\ntemplate = %hostname\n";

static rss_config_t *load(const char *base, const char *extra)
{
	char path[128];
	snprintf(path, sizeof(path), "/tmp/rvd_osd_pool_test_%d.conf", getpid());
	FILE *f = fopen(path, "w");
	if (!f)
		return NULL;
	fputs(base, f);
	fputs(extra, f);
	fclose(f);

	rss_config_t *cfg = rss_config_load(path);
	unlink(path);
	return cfg;
}

static uint32_t bytes_for(const char *extra)
{
	rss_config_t *cfg = load(base_conf, extra);
	uint32_t n = cfg ? rvd_osd_pool_bytes(cfg) : 0;
	rss_config_free(cfg);
	return n;
}

/* 1 or 0; -1 when the config did not load */
static int wants_isp(const char *conf)
{
	rss_config_t *cfg = load("", conf);
	int r = cfg ? rvd_osd_wants_isp(cfg) : -1;
	rss_config_free(cfg);
	return r;
}

static uint32_t enc_pool_of(const char *base, const char *conf)
{
	rss_config_t *cfg = load(base, conf);
	uint32_t n = cfg ? rvd_enc_pool_bytes(cfg) : 12345;
	rss_config_free(cfg);
	return n;
}

static uint32_t enc_pool(const char *conf)
{
	return enc_pool_of("[ring]\nrefmode = true\n", conf);
}

TEST motion_counts_the_overlay_rod_adds_by_itself(void)
{
	uint32_t off = bytes_for("");
	uint32_t on = bytes_for("[motion]\nenabled = true\n");

	ASSERT(off > 0);
	ASSERT_EQ(off + SUB_OVERLAY(640, 360), on);
	PASS();
}

TEST a_declared_detect_overlay_is_counted_once(void)
{
	uint32_t declared = bytes_for("[osd.detect]\ntype = overlay\n");
	uint32_t with_motion = bytes_for("[osd.detect]\ntype = overlay\n"
					 "[motion]\nenabled = true\n");

	ASSERT_EQ(bytes_for("") + SUB_OVERLAY(640, 360), declared);
	ASSERT_EQ(declared, with_motion);
	PASS();
}

TEST a_detect_section_of_another_type_replaces_the_overlay(void)
{
	/* ROD adds its overlay only when no element is named "detect". */
	uint32_t text = bytes_for("[osd.detect]\ntemplate = x\n");
	uint32_t text_motion = bytes_for("[osd.detect]\ntemplate = x\n"
					 "[motion]\nenabled = true\n");

	ASSERT_EQ(text, text_motion);
	PASS();
}

TEST the_overlay_follows_the_sub_stream(void)
{
	uint32_t off = bytes_for("[stream1]\nwidth = 1280\nheight = 720\n");
	uint32_t on = bytes_for("[stream1]\nwidth = 1280\nheight = 720\n"
				"[motion]\nenabled = true\n");

	ASSERT_EQ(off + SUB_OVERLAY(1280, 720), on);
	PASS();
}

TEST no_sub_stream_no_overlay(void)
{
	uint32_t off = bytes_for("[stream1]\nenabled = false\n");
	uint32_t on = bytes_for("[stream1]\nenabled = false\n[motion]\nenabled = true\n");

	ASSERT_EQ(off, on);
	PASS();
}

TEST only_isp_regions_need_the_isp_pool(void)
{
	ASSERT_EQ(0, wants_isp("[osd]\nenabled = true\n"));
	ASSERT_EQ(1, wants_isp("[osd]\nisp_osd = true\n"));
	ASSERT_EQ(0, wants_isp("[osd]\nenabled = false\nisp_osd = true\n"));
	ASSERT_EQ(1, wants_isp("[stream0]\nivdc = true\n"));
	ASSERT_EQ(1, wants_isp("[sensor1_stream0]\nivdc = true\n"));
	ASSERT_EQ(1, wants_isp("[sensor2_stream0]\nivdc = true\n"));
	PASS();
}

TEST the_snapshot_pool_holds_a_picture_of_the_largest_main(void)
{
	/* The sensor's size is not known yet: 2560x1440 unless a stream is larger. */
	ASSERT_EQ(2560u * 1440 / 3, enc_pool("[osd]\nenabled = true\n"));
	ASSERT_EQ(2560u * 1440 / 3, enc_pool("[stream0]\nwidth = 1280\nheight = 720\n"));
	ASSERT_EQ(2880u * 1620 / 3, enc_pool("[stream0]\nwidth = 2880\nheight = 1620\n"));
	ASSERT_EQ(2880u * 1620 / 3, enc_pool("[stream2]\nwidth = 2880\nheight = 1620\n"));
	/* The largest by its area, wherever it stands */
	ASSERT_EQ(2880u * 1620 / 3, enc_pool("[stream0]\nwidth = 2880\nheight = 1620\n"
					     "[stream2]\nwidth = 2688\nheight = 1520\n"));
	ASSERT_EQ(2592u * 1944 / 3, enc_pool("[stream0]\nwidth = 2592\nheight = 1944\n"
					     "[stream1]\nwidth = 2880\nheight = 1620\n"));
	PASS();
}

TEST the_sdk_size_stays_where_more_than_snapshots_need_it(void)
{
	ASSERT_EQ(0u, enc_pool_of("", "[stream0]\nwidth = 1920\nheight = 1080\n"));
	ASSERT_EQ(0u, enc_pool_of("", "[ring]\nrefmode = false\n"));
	ASSERT_EQ(0u, enc_pool("[sensor1]\nname = sc2336\n"));
	ASSERT_EQ(0u, enc_pool("[stream1]\ncodec = mjpeg\n"));
	ASSERT_EQ(0u, enc_pool("[stream0]\ncodec = MJPEG\n"));
	ASSERT_EQ(0u, enc_pool("[stream2]\ncodec = JPEG\n"));
	ASSERT_EQ(0u, enc_pool("[jpeg]\nquality = 76\n"));
	ASSERT_EQ(0u, enc_pool("[stream0]\njpeg_quality = 90\n"));
	ASSERT_EQ(0u, enc_pool("[stream1]\njpeg_quality = 76\n"));
	ASSERT_EQ(0u, enc_pool("[stream2]\njpeg_quality = 76\n"));
	ASSERT_EQ(2560u * 1440 / 3, enc_pool("[jpeg]\nquality = 60\n"));
	PASS();
}

SUITE(osd_pool_suite)
{
	RUN_TEST(motion_counts_the_overlay_rod_adds_by_itself);
	RUN_TEST(a_declared_detect_overlay_is_counted_once);
	RUN_TEST(a_detect_section_of_another_type_replaces_the_overlay);
	RUN_TEST(the_overlay_follows_the_sub_stream);
	RUN_TEST(no_sub_stream_no_overlay);
	RUN_TEST(only_isp_regions_need_the_isp_pool);
	RUN_TEST(the_snapshot_pool_holds_a_picture_of_the_largest_main);
	RUN_TEST(the_sdk_size_stays_where_more_than_snapshots_need_it);
}
