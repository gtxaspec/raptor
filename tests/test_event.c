/*
 * test_event.c -- rmr's "event" command, and its events on the card
 */

#include "greatest.h"
#include "../rmr/rmr_catalog.h"
#include "../rmr/rmr_event.h"

#include <rss_common.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define T0  1797120000000000LL /* 2026-12-13T00:00:00Z */
#define SEC 1000000LL

/* ── rmr: the command ── */

static rmr_event_t e;

static const char *parse(const char *json)
{
	return rmr_event_parse(json, 100 * SEC, T0 + 100 * SEC, &e);
}

TEST an_alert_with_zones(void)
{
	ASSERT_EQ(NULL,
		  parse("{\"cmd\":\"event\",\"event\":\"alert\",\"stream\":\"sub\","
			"\"start_us\":31000000,\"length_us\":9500000,\"value\":91,"
			"\"class\":\"person\",\"zone\":[\"gate 1\",\"a,b;c%\\u007f\"],\"n\":2}"));
	ASSERT_EQ(RMR_CAT_EV_ALERT, e.ev.kind);
	ASSERT_STR_EQ("class=person zone=gate%201,a%2Cb%3Bc%25%7F n=2", e.ev.extras);
	ASSERT_EQ(NULL, parse("{\"event\":\"detect\",\"stream\":\"sub\",\"start_us\":0,"
			      "\"length_us\":0,\"value\":0,\"class\":\"dog\",\"id\":4294967295,"
			      "\"zone\":[\"yard\"]}"));
	ASSERT_STR_EQ("class=dog id=4294967295 zone=yard", e.ev.extras);
	/* one of it, in no zone: neither is said */
	ASSERT_EQ(NULL,
		  parse("{\"event\":\"detect\",\"stream\":\"sub\",\"start_us\":0,"
			"\"length_us\":0,\"value\":0,\"class\":\"car\",\"zone\":[],\"n\":1}"));
	ASSERT_STR_EQ("class=car", e.ev.extras);
	PASS();
}

#define EV(kind, rest)                                                                             \
	"{\"event\":\"" kind "\",\"stream\":\"sub\",\"start_us\":1000000,\"length_us\":1000000,"   \
	"\"value\":50" rest "}"

TEST a_bad_command_is_refused(void)
{
	static const char *const bad[] = {
		"", "[1]", "{}", EV("party", ""), EV("detect", ",\"class\":\"dog\",\"id\":0"),
		EV("detect", ",\"class\":\"dog\",\"end\":\"left\""),
		EV("detect", ",\"class\":\"dog\",\"end\":true"),
		EV("detect", ",\"class\":\"dog\",\"id\":4294967296"),
		EV("detect", ",\"class\":\"dog\",\"id\":\"4\""),
		"{\"event\":\"motion\",\"start_us\":1,\"length_us\":1,\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"\",\"start_us\":1,\"length_us\":1,\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"length_us\":1,\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":-1,\"length_us\":1,"
		"\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":1,\"length_us\":-1,"
		"\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":1.5,\"length_us\":1,"
		"\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":1e300,\"length_us\":1,"
		"\"value\":5}",
		/* it ends 2 s from now */
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":1,\"length_us\":102000000,"
		"\"value\":5}",
		"{\"event\":\"motion\",\"stream\":\"sub\",\"start_us\":1,\"length_us\":1,"
		"\"value\":\"5\"}",
		EV("detect", ""), EV("detect", ",\"class\":\"\""), EV("detect", ",\"class\":3"),
		EV("alert", ",\"class\":\"car\",\"zone\":\"drive\""),
		EV("alert", ",\"class\":\"car\",\"zone\":[\"\"]"),
		EV("alert", ",\"class\":\"car\",\"zone\":[7]"),
		EV("alert", ",\"class\":\"car\",\"n\":0"), EV("motion", ",\"step\":2000"),
		EV("motion", ",\"s\":[1]"), EV("motion", ",\"step\":0,\"s\":[1]"),
		EV("motion", ",\"step\":2000,\"s\":[]"), EV("motion", ",\"step\":2000,\"s\":[101]"),
		EV("motion", ",\"step\":500,\"s\":[1,null]"),
		EV("motion", ",\"step\":1001,\"s\":[1,1]"), /* past the end */
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		ASSERTm(bad[i], parse(bad[i]) != NULL);

	/* a step can begin right at the end */
	ASSERT_EQ(NULL, parse(EV("motion", ",\"step\":1000,\"s\":[1,1]")));

	/* a name that does not fit in a line */
	char json[2048], name[1000];
	memset(name, ' ', 400); /* three bytes each */
	name[400] = '\0';
	snprintf(json, sizeof(json), EV("detect", ",\"class\":\"%s\""), name);
	ASSERT(parse(json) != NULL);
	PASS();
}

/* ── rmr: the queue and the limits ── */

static char root[64];

static void root_new(void)
{
	snprintf(root, sizeof(root), "/tmp/rmr_ev_XXXXXX");
	if (!mkdtemp(root))
		abort();
}

static void root_free(void)
{
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	if (system(cmd) != 0)
		printf("cannot remove %s\n", root);
}

/* The lines of the day that hold word; -1 with no day file */
static int lines_with(const char *day, const char *word)
{
	char path[128], line[1100];
	snprintf(path, sizeof(path), "%s/index/%s.idx", root, day);
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	int n = 0;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, word) != NULL;
	fclose(f);
	return n;
}

/* What is queued is on the card once the catalog is closed */
TEST queued_events_are_written(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	rmr_cat_event_t ev = {.kind = RMR_CAT_EV_DETECT,
			      .stream = "sub",
			      .start_us = T0,
			      .length_us = SEC,
			      .value = 87,
			      .extras = "class=person"};
	int queued = 0;
	for (int i = 0; i < 200; i++) {
		ev.start_us = T0 + i;
		int r = rmr_catalog_queue_event(c, &ev);
		ASSERT(r == 0 || r == -ENOBUFS); /* a slow disk: full, and said so */
		queued += r == 0;
	}
	ASSERT(queued >= 64);
	ev.value = 101;
	ASSERT_EQ(-EINVAL, rmr_catalog_queue_event(c, &ev));
	ev.value = 87;
	ev.extras = "class=a b"; /* a job would drop its line */
	ASSERT_EQ(-EINVAL, rmr_catalog_queue_event(c, &ev));
	ASSERT_EQ(-EINVAL, rmr_catalog_queue_event(c, NULL));
	ASSERT_EQ(-EINVAL, rmr_catalog_queue_event(NULL, &ev));
	rmr_catalog_close(c);
	ASSERT_EQ(queued, lines_with("2026-12-13", " detect sub 87 class=person\n"));
	root_free();
	PASS();
}

TEST a_noisy_day_leaves_room_for_detections(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	rmr_cat_event_t m = {.kind = RMR_CAT_EV_MOTION, .stream = "sub", .value = 7};
	rmr_cat_event_t s = {.kind = RMR_CAT_EV_SOUND, .stream = "main", .value = -20};
	rmr_cat_event_t d = {
		.kind = RMR_CAT_EV_ALERT, .stream = "sub", .value = 87, .extras = "class=person"};
	for (int i = 0; i < 15000; i++) {
		rmr_cat_event_t *ev = i % 2 ? &m : &s;
		ev->start_us = T0 + i;
		ASSERT_EQ(0, rmr_catalog_write_event(c, ev));
	}
	m.start_us = s.start_us = d.start_us = T0 + 15000;
	ASSERT(rmr_catalog_write_event(c, &m) < 0);
	ASSERT(rmr_catalog_write_event(c, &s) < 0);
	for (int i = 0; i < 5000; i++) {
		d.start_us++;
		ASSERT_EQ(0, rmr_catalog_write_event(c, &d));
	}
	d.start_us++;
	ASSERT(rmr_catalog_write_event(c, &d) < 0);
	m.start_us = T0 + 86400 * SEC; /* another day has its own */
	ASSERT_EQ(0, rmr_catalog_write_event(c, &m));
	rmr_catalog_close(c);
	ASSERT_EQ(5000, lines_with("2026-12-13", " alert "));
	root_free();
	PASS();
}

/* The size limit: long lines end a day before their count does */
TEST a_day_of_long_events_stops_at_its_size(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	char extras[940];
	memset(extras, 'x', sizeof(extras) - 1);
	memcpy(extras, "s=", 2);
	extras[sizeof(extras) - 1] = '\0';
	rmr_cat_event_t ev = {
		.kind = RMR_CAT_EV_MOTION, .stream = "sub", .value = 7, .extras = extras};
	int motion = 0, detect = 0;
	for (ev.start_us = T0; rmr_catalog_write_event(c, &ev) == 0; ev.start_us++)
		motion++;
	ev.kind = RMR_CAT_EV_DETECT;
	for (; rmr_catalog_write_event(c, &ev) == 0; ev.start_us++)
		detect++;
	rmr_catalog_close(c);
	ASSERT(motion > 1500 && motion < 15000);
	ASSERT(detect > 400 && detect < 5000);
	char path[128];
	struct stat st;
	snprintf(path, sizeof(path), "%s/index/2026-12-13.idx", root);
	ASSERT_EQ(0, stat(path, &st));
	ASSERT(st.st_size <= 2097152 && st.st_size > 2097152 - 1024);
	root_free();
	PASS();
}

SUITE(event_suite)
{
	RUN_TEST(an_alert_with_zones);
	RUN_TEST(a_bad_command_is_refused);
	RUN_TEST(queued_events_are_written);
	RUN_TEST(a_noisy_day_leaves_room_for_detections);
	RUN_TEST(a_day_of_long_events_stops_at_its_size);
}
