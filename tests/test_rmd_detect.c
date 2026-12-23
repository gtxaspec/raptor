/*
 * test_rmd_detect.c -- a detector's boxes to rmd's detect and alert events,
 * and the command that takes them to rmr
 */

#include "greatest.h"
#include "../rmd/rmd_detect.h"
#include "../rmr/rmr_event.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define T0  1797120000000000LL /* 2026-12-13T00:00:00Z */
#define SEC 1000000LL

typedef struct {
	rmd_detect_event_t ev[40];
	int n;
} sent_t;

static rmd_detect_t rmd;
static sent_t *sent;

/* What is over, taken as rmd's loop takes it */
static void take(void)
{
	rmd_detect_event_t ev;
	while (rmd_detect_next(&rmd, &ev)) {
		if (sent->n < 40)
			sent->ev[sent->n] = ev;
		sent->n++;
	}
}

static void poll_at(int64_t now_us, const char *reply)
{
	rmd_detect_poll(&rmd, now_us, reply);
	take();
}

static void end(void)
{
	rmd_detect_end(&rmd);
	take();
}

/* rmd with these lines in [motion], after its first poll */
static bool start(sent_t *s, const char *motion)
{
	char path[] = "/tmp/test-rmd-detect-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0)
		return false;
	dprintf(fd, "[motion]\n%s", motion);
	close(fd);
	rss_config_t *cfg = rss_config_load(path);
	unlink(path);
	memset(s, 0, sizeof(*s));
	memset(&rmd, 0, sizeof(rmd));
	rmd_detect_load(&rmd, cfg);
	rss_config_free(cfg);
	sent = s;
	poll_at(1, "{\"timestamp\":0,\"detections\":[]}");
	return true;
}

/* A box that stands at x,y (percent) of a 1000x500 picture */
#define BOX(class, label, conf, x, y)                                                              \
	"{\"x0\":" #x "0,\"x1\":" #x "0,\"y0\":0,\"y1\":" #y "*,\"confidence\":" #conf             \
	",\"class\":" #class ",\"label\":\"" label "\"}"

/* One poll at now_us, of a result at at_us. In boxes, "*" is a factor 5. */
static void look(int64_t now_us, int64_t at_us, const char *boxes)
{
	char reply[8192];
	int n = snprintf(reply, sizeof(reply),
			 "{\"status\":\"ok\",\"width\":1000,\"height\":500,\"timestamp\":%lld,"
			 "\"detections\":[",
			 (long long)at_us);
	for (const char *p = boxes; *p; p++) {
		if (*p != '*') {
			reply[n++] = *p;
			continue;
		}
		int d = n;
		while (reply[d - 1] >= '0' && reply[d - 1] <= '9')
			d--;
		reply[n] = '\0';
		n = d + sprintf(reply + d, "%d", atoi(reply + d) * 5);
	}
	snprintf(reply + n, sizeof(reply) - n, "]}");
	poll_at(now_us, reply);
}

#define PERSON BOX(0, "person", 0.8, 10, 10)
#define CAR    BOX(1, "car", 0.6, 50, 50)

/* ── presence ── */

/* The detector holds its boxes for 2 s after the last result: the time says so */
TEST an_object_ends_where_it_was_last_seen(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(100 * SEC, 100 * SEC, PERSON);
	look(101 * SEC, 101 * SEC, BOX(0, "person", 0.914, 10, 10));
	look(102 * SEC, 101 * SEC, PERSON);
	look(103 * SEC, 101 * SEC, "");
	look(111 * SEC, 101 * SEC, "");
	ASSERT_EQ(0, s.n);
	look(112 * SEC, 101 * SEC, "");
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(100 * SEC, s.ev[0].start_us);
	ASSERT_EQ(1 * SEC, s.ev[0].length_us);
	ASSERT_STR_EQ("person", s.ev[0].label);
	ASSERT_EQ(91, s.ev[0].score);
	ASSERT_EQ(1, s.ev[0].most);
	ASSERT_EQ(0, s.ev[0].nzones);
	ASSERT_FALSE(s.ev[0].alert);
	end();
	ASSERT_EQ(1, s.n);
	PASS();
}

TEST each_class_is_an_event_of_its_own(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(100 * SEC, 100 * SEC, PERSON "," CAR);
	look(105 * SEC, 105 * SEC, CAR "," CAR "," CAR);
	look(109 * SEC, 109 * SEC, CAR "," CAR);
	/* the person left, though the cars keep the results coming */
	look(111 * SEC, 111 * SEC, CAR);
	ASSERT_EQ(1, s.n);
	ASSERT_STR_EQ("person", s.ev[0].label);
	ASSERT_EQ(0, s.ev[0].length_us);
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_STR_EQ("car", s.ev[1].label);
	ASSERT_EQ(11 * SEC, s.ev[1].length_us);
	ASSERT_EQ(3, s.ev[1].most);
	PASS();
}

TEST a_class_seen_again_is_the_same_event_for_ten_seconds(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(100 * SEC, 100 * SEC, PERSON);
	look(109 * SEC, 100 * SEC, "");
	look(110 * SEC + 400000, 110 * SEC, PERSON); /* the result's time counts */
	ASSERT_EQ(0, s.n);
	look(119 * SEC, 110 * SEC, "");
	look(121 * SEC, 120 * SEC + 1, PERSON); /* no poll fell between */
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(10 * SEC, s.ev[0].length_us);
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(120 * SEC + 1, s.ev[1].start_us);
	PASS();
}

/* Pieces of 5 minutes that touch, each with what was in it alone */
TEST a_long_presence_is_cut(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\nzone0 = 0,0 20,0 20,20 0,20\nzone0_alert = true\n"));
	look(100 * SEC, 100 * SEC, PERSON "," PERSON);
	for (int t = 101; t <= 800; t++)
		look(t * SEC, t * SEC, BOX(0, "person", 0.5, 90, 90));
	ASSERT_EQ(2, s.n);
	end();
	ASSERT_EQ(3, s.n);
	ASSERT_EQ(100 * SEC, s.ev[0].start_us);
	ASSERT_EQ(300 * SEC, s.ev[0].length_us);
	ASSERT(s.ev[0].alert);
	ASSERT_EQ(80, s.ev[0].score);
	ASSERT_EQ(2, s.ev[0].most);
	ASSERT_EQ(1, s.ev[0].nzones);
	ASSERT_EQ(400 * SEC, s.ev[1].start_us);
	ASSERT_EQ(300 * SEC, s.ev[1].length_us);
	ASSERT_FALSE(s.ev[1].alert);
	ASSERT_EQ(50, s.ev[1].score);
	ASSERT_EQ(1, s.ev[1].most);
	ASSERT_EQ(0, s.ev[1].nzones);
	ASSERT_EQ(700 * SEC, s.ev[2].start_us);
	ASSERT_EQ(100 * SEC, s.ev[2].length_us);
	PASS();
}

TEST a_look_not_answered_ends_it(void)
{
	static const char *const none[] = {
		NULL, "", "{\"status\":\"error\",\"reason\":\"ivs not active\"}", "{\"timesta"};
	for (int i = 0; i < 4; i++) {
		sent_t s;
		ASSERT(start(&s, "algorithm = ring\n"));
		look(100 * SEC, 100 * SEC, PERSON);
		poll_at(101 * SEC, none[i]);
		ASSERT_EQ(1, s.n);
	}
	/* nor does a poll that comes late join what it finds to it */
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(100 * SEC, 100 * SEC, PERSON);
	look(111 * SEC, 109 * SEC, PERSON);
	ASSERT_EQ(1, s.n);
	PASS();
}

/* A cut in a gap: the first piece is 5 minutes, and the next begins there */
TEST a_cut_where_nothing_was_seen(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	for (int t = 100; t <= 396; t += 4)
		look(t * SEC, t * SEC, PERSON);
	look(404 * SEC, 404 * SEC, PERSON);
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(300 * SEC, s.ev[0].length_us);
	end();
	ASSERT_EQ(400 * SEC, s.ev[1].start_us);
	ASSERT_EQ(4 * SEC, s.ev[1].length_us);
	PASS();
}

/* rmd starts while the detector has a result: when it was is not known to be now */
TEST a_result_from_before_is_not_an_event(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	rmd.seeded = false;
	look(100 * SEC, 60 * SEC, PERSON);
	look(101 * SEC, 60 * SEC, PERSON);
	end();
	ASSERT_EQ(0, s.n);
	look(102 * SEC, 102 * SEC, PERSON);
	look(103 * SEC, 500 * SEC, PERSON); /* a time ahead is now */
	look(104 * SEC, -5, PERSON);
	look(104 * SEC, 102 * SEC, CAR); /* older than what was seen */
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(1 * SEC, s.ev[0].length_us);
	PASS();
}

/* ── classes ── */

TEST the_classes_to_write_and_to_alert_to(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\nevent_classes = Person , car\n"
			 "alert_classes = person,dog\n"));
	look(100 * SEC, 100 * SEC,
	     PERSON "," CAR "," BOX(2, "dog", 0.9, 5, 5) "," BOX(3, "per", 0.9, 5, 5));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_STR_EQ("person", s.ev[0].label);
	ASSERT(s.ev[0].alert);
	ASSERT_STR_EQ("car", s.ev[1].label);
	ASSERT_FALSE(s.ev[1].alert);
	PASS();
}

TEST a_box_without_a_name(void)
{
	static const char bare[] = "{\"class\":0,\"confidence\":2},{\"class\":-1,\"confidence\":1}";
	sent_t s;
	ASSERT(start(&s, "algorithm = persondet\n"));
	look(100 * SEC, 100 * SEC, bare);
	end();
	ASSERT_EQ(1, s.n); /* class -1 is what moved, not an object */
	ASSERT_STR_EQ("person", s.ev[0].label);
	ASSERT_EQ(100, s.ev[0].score);

	ASSERT(start(&s, "algorithm = yolo\n"));
	look(100 * SEC, 100 * SEC, bare);
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_STR_EQ("class0", s.ev[0].label);
	PASS();
}

/* The parser takes the comment for the value when there is none before it */
TEST a_comment_is_not_a_list(void)
{
	sent_t s;
	ASSERT(start(&s,
		     "algorithm = ring\nevent_classes =      # all of them\n"
		     "alert_classes = # none\nzone0 = 0,0 20,0 20,20 0,20\nzone0_name = # none\n"));
	look(100 * SEC, 100 * SEC, PERSON);
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_FALSE(s.ev[0].alert);
	ASSERT_STR_EQ("zone0", rmd.zones[0].name);
	PASS();
}

/* A name is cut between characters: 30 bytes of the 31 are whole letters here */
TEST a_long_name_is_cut_between_letters(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\nzone0 = 0,0 20,0 20,20 0,20\n"
			 "zone0_name = éééééééééééééééééé\nzone1 = 0,0 20,0 20,20 0,20\n"
			 "zone1_name = 1234567890123456789012345678901234\n"));
	ASSERT_STR_EQ("ééééééééééééééé", rmd.zones[0].name);
	ASSERT_STR_EQ("1234567890123456789012345678901", rmd.zones[1].name);
	PASS();
}

/* A score is rounded, and a name of no letters is none */
TEST a_score_is_rounded_and_an_empty_name_is_none(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(100 * SEC, 100 * SEC, BOX(3, "", 0.876, 10, 10));
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(88, s.ev[0].score);
	ASSERT_STR_EQ("class3", s.ev[0].label);
	PASS();
}

/* rmr does not take them for a while: the oldest are kept, in their order */
TEST events_wait_and_the_queue_ends(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	rmd_detect_event_t ev;
	for (int i = 0; i < RMD_DETECT_QUEUE + 3; i++) {
		int64_t t = (100 + i * 20) * SEC;
		char reply[256];
		snprintf(reply, sizeof(reply),
			 "{\"timestamp\":%lld,\"detections\":[{\"class\":%d,\"confidence\":1}]}",
			 (long long)t, i);
		rmd_detect_poll(&rmd, t, reply);
		rmd_detect_end(&rmd);
	}
	for (int i = 0; i < RMD_DETECT_QUEUE; i++) {
		char label[16];
		snprintf(label, sizeof(label), "class%d", i);
		ASSERT(rmd_detect_next(&rmd, &ev));
		ASSERT_STR_EQ(label, ev.label);
	}
	ASSERT_FALSE(rmd_detect_next(&rmd, &ev));
	PASS();
}

TEST motion_algorithms_have_no_objects(void)
{
	sent_t s;
	ASSERT(start(&s, ""));
	ASSERT_FALSE(rmd.on);
	ASSERT(start(&s, "algorithm = base_move\n"));
	ASSERT_FALSE(rmd.on);
	ASSERT(start(&s, "algorithm = persondet\n"));
	ASSERT(rmd.on);
	PASS();
}

TEST more_classes_than_there_is_room_for(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = yolo\n"));
	for (int i = 0; i < RMD_DETECT_PIECES + 5; i++) {
		char box[64];
		snprintf(box, sizeof(box), "{\"class\":%d,\"confidence\":0.5}", i);
		look(100 * SEC + i, 100 * SEC + i, box);
	}
	end();
	ASSERT_EQ(RMD_DETECT_PIECES, s.n);
	PASS();
}

/* ── objects with a number ── */

/* A box of object id */
#define OBJ(id, class, label, conf, x, y)                                                          \
	"{\"id\":" #id ","                                                                         \
	"\"x0\":" #x "0,\"x1\":" #x "0,\"y0\":0,"                                                  \
	"\"y1\":" #y "*,\"confidence\":" #conf ",\"class\":" #class ",\"label\":\"" label "\"}"
/* One not confirmed yet */
#define NEW(class, label, x, y)                                                                    \
	"{\"id\":0,\"x0\":" #x "0,\"x1\":" #x "0,\"y0\":0,\"y1\":" #y "*,\"confidence\":0.9,"      \
	"\"class\":" #class ",\"label\":\"" label "\"}"

/* Two people: one comes and goes while the other stays */
TEST each_object_is_an_event_of_its_own(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	look(99 * SEC, 99 * SEC, NEW(0, "person", 10, 10)); /* no number yet: nothing */
	look(100 * SEC, 100 * SEC, OBJ(4, 0, "person", 0.7, 10, 10));
	look(103 * SEC, 103 * SEC,
	     OBJ(5, 0, "person", 0.9, 50, 50) "," OBJ(4, 0, "person", 0.8, 20, 10));
	look(106 * SEC, 106 * SEC, OBJ(4, 0, "person", 0.7, 30, 10));
	look(112 * SEC, 112 * SEC, OBJ(4, 0, "person", 0.7, 30, 10)); /* within 10 s */
	ASSERT_EQ(0, s.n);
	look(114 * SEC, 114 * SEC, OBJ(4, 0, "person", 0.7, 30, 10));
	ASSERT_EQ(1, s.n); /* 5 is gone */
	ASSERT_EQ(5, s.ev[0].id);
	ASSERT_EQ(103 * SEC, s.ev[0].start_us);
	ASSERT_EQ(0, s.ev[0].length_us);
	ASSERT_EQ(90, s.ev[0].score);
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(4, s.ev[1].id);
	ASSERT_EQ(100 * SEC, s.ev[1].start_us);
	ASSERT_EQ(14 * SEC, s.ev[1].length_us);
	ASSERT_EQ(80, s.ev[1].score);
	ASSERT_EQ(1, s.ev[1].most);
	PASS();
}

/* Taken for a cat at first, it is what the detector called it last */
TEST an_object_has_the_class_it_had_last(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\nevent_classes = dog\nalert_classes = dog\n"));
	look(100 * SEC, 100 * SEC, OBJ(7, 2, "cat", 0.5, 10, 10));
	look(101 * SEC, 101 * SEC, OBJ(7, 1, "dog", 0.6, 10, 10) "," OBJ(7, 1, "dog", 0.4, 10, 10));
	look(102 * SEC, 102 * SEC, OBJ(7, 1, "dog", 0.8, 10, 10));
	look(103 * SEC, 103 * SEC, OBJ(8, 2, "cat", 0.8, 10, 10)); /* not one to note */
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(7, s.ev[0].id);
	ASSERT_STR_EQ("dog", s.ev[0].label);
	ASSERT(s.ev[0].alert);
	ASSERT_EQ(2 * SEC, s.ev[0].length_us);
	ASSERT_EQ(80, s.ev[0].score);
	ASSERT_EQ(1, s.ev[0].most); /* two boxes, one object */
	PASS();
}

TEST a_piece_of_an_object_keeps_its_number_and_name(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	for (int t = 100; t <= 399; t++)
		look(t * SEC, t * SEC, OBJ(4294967295, 0, "person", 0.7, 10, 10));
	look(400 * SEC, 400 * SEC, OBJ(4294967295, 1, "dog", 0.7, 10, 10));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(4294967295U, s.ev[0].id);
	ASSERT_EQ(4294967295U, s.ev[1].id);
	ASSERT_STR_EQ("person", s.ev[0].label); /* it was one until the cut */
	ASSERT_STR_EQ("dog", s.ev[1].label);
	ASSERT_EQ(300 * SEC, s.ev[0].length_us);
	ASSERT_EQ(400 * SEC, s.ev[1].start_us);
	PASS();
}

/* The same object, at rest */
#define STILL(id, x, y)                                                                            \
	"{\"id\":" #id ",\"still\":true,\"x0\":" #x "0,\"x1\":" #x "0,\"y0\":0,"                   \
	"\"y1\":" #y "*,\"confidence\":0.7,\"class\":1,\"label\":\"car\"}"
#define CAR_NO(id, x, y) OBJ(id, 1, "car", 0.7, x, y)

/* One box at each second, from and to included */
static void each_second(int from, int to, const char *box)
{
	for (int t = from; t <= to; t++)
		look(t * SEC, t * SEC, box);
}

/* A car arrives, parks for an hour, and leaves */
TEST an_object_at_rest_has_no_event_until_it_moves(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 109, CAR_NO(4, 10, 10));
	each_second(110, 169, STILL(4, 20, 10));
	ASSERT_EQ(0, s.n);
	each_second(170, 3800, STILL(4, 20, 10));
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(4, s.ev[0].id);
	ASSERT_EQ(100 * SEC, s.ev[0].start_us);
	ASSERT_EQ(70 * SEC, s.ev[0].length_us);
	ASSERT(s.ev[0].still);
	each_second(3801, 3805, OBJ(4, 0, "van", 0.9, 30, 10));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(4, s.ev[1].id);
	ASSERT_EQ(3801 * SEC, s.ev[1].start_us);
	ASSERT_EQ(4 * SEC, s.ev[1].length_us);
	ASSERT_EQ(90, s.ev[1].score);
	ASSERT_STR_EQ("van", s.ev[1].label);
	ASSERT_FALSE(s.ev[1].still);
	PASS();
}

/* Who stands for less than a minute at a time is one event */
TEST a_short_rest_ends_nothing(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 159, STILL(4, 20, 10));
	look(160 * SEC, 160 * SEC, CAR_NO(4, 20, 10));
	each_second(161, 220, STILL(4, 20, 10));
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(120 * SEC, s.ev[0].length_us);
	ASSERT_FALSE(s.ev[0].still);
	PASS();
}

/* A result without it does not bring it to rest: it can be gone */
TEST only_one_that_is_seen_comes_to_rest(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 155, STILL(4, 20, 10));
	each_second(156, 162, CAR_NO(5, 90, 10));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(4, s.ev[0].id);
	ASSERT_EQ(55 * SEC, s.ev[0].length_us);
	ASSERT_FALSE(s.ev[0].still);
	PASS();
}

/* A cut in the first minute at rest does not begin the minute again */
TEST a_cut_before_the_rest(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 369, CAR_NO(4, 10, 10));
	each_second(370, 1000, STILL(4, 10, 10));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(300 * SEC, s.ev[0].length_us);
	ASSERT_FALSE(s.ev[0].still);
	ASSERT_EQ(400 * SEC, s.ev[1].start_us);
	ASSERT_EQ(30 * SEC, s.ev[1].length_us);
	ASSERT(s.ev[1].still);
	PASS();
}

/* No new result between from and to, both left out: polls each second */
static void not_seen(int from, int to)
{
	for (int t = from + 1; t < to; t++)
		look(t * SEC, from * SEC, "");
}

/* The detector can miss a parked car for a while; another number is another */
TEST one_at_rest_that_is_not_seen(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 160, STILL(4, 20, 10));
	ASSERT_EQ(1, s.n);
	not_seen(160, 200);
	look(200 * SEC, 200 * SEC, STILL(4, 20, 10)); /* 40 s */
	ASSERT_EQ(1, s.n);
	not_seen(200, 241);
	look(241 * SEC, 241 * SEC, STILL(4, 20, 10)); /* forgotten: a new one */
	look(242 * SEC, 242 * SEC, CAR_NO(5, 20, 10));
	end();
	ASSERT_EQ(3, s.n);
	ASSERT_EQ(241 * SEC, s.ev[1].start_us);
	ASSERT_FALSE(s.ev[1].still);
	ASSERT_EQ(5, s.ev[2].id);
	PASS();
}

/* The look that ends the event is in it, right after a cut too */
TEST the_look_that_ends_it_counts(void)
{
	sent_t s;
	ASSERT(start(&s,
		     "algorithm = ring\nzone0 = 0,0 100,0 100,100 0,100\nzone0_alert = true\n"));
	each_second(100, 339, CAR_NO(4, 10, 10));
	each_second(340, 500, STILL(4, 10, 10));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(400 * SEC, s.ev[1].start_us);
	ASSERT_EQ(0, s.ev[1].length_us);
	ASSERT_EQ(70, s.ev[1].score);
	ASSERT_EQ(1, s.ev[1].nzones);
	ASSERT(s.ev[1].alert);
	ASSERT(s.ev[1].still);
	PASS();
}

/* A full car park: who comes takes the place of the one unseen the longest */
TEST one_at_rest_makes_room(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	for (int t = 100; t <= 180; t++) {
		char boxes[4096];
		int n = 0, from = t & 1 ? 17 : 1;
		for (int k = 0; k < 16; k++)
			n += snprintf(boxes + n, sizeof(boxes) - n,
				      "%s{\"id\":%d,\"still\":true,\"class\":1,\"confidence\":1}",
				      k ? "," : "", from + k);
		look(t * SEC, t * SEC, boxes);
	}
	ASSERT_EQ(32, s.n);
	look(181 * SEC, 181 * SEC, OBJ(99, 0, "person", 0.9, 10, 10));
	/* 17 is gone, 1 and 18 are at rest still */
	look(182 * SEC, 182 * SEC, STILL(1, 10, 10) "," STILL(18, 10, 10));
	end();
	ASSERT_EQ(33, s.n);
	ASSERT_EQ(99, s.ev[32].id);
	PASS();
}

/* Still says nothing of a class: another of it can move */
TEST a_class_does_not_rest(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n"));
	each_second(100, 200, "{\"still\":true,\"class\":1,\"confidence\":1,\"label\":\"car\"}");
	end();
	ASSERT_EQ(1, s.n);
	ASSERT_EQ(100 * SEC, s.ev[0].length_us);
	ASSERT_FALSE(s.ev[0].still);
	PASS();
}

/* What is no number is a box without one yet */
TEST a_number_that_is_not_one(void)
{
	static const char *const bad[] = {"0", "-1", "0.5", "4294967296", "1e300", "\"4\"", "null"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		sent_t s;
		char box[128];
		ASSERT(start(&s, "algorithm = ring\n"));
		snprintf(box, sizeof(box), "{\"id\":%s,\"class\":0,\"confidence\":1}", bad[i]);
		look(100 * SEC, 100 * SEC, box);
		end();
		ASSERT_EQm(bad[i], 0, s.n);
	}
	PASS();
}

/* ── zones ── */

#define DRIVE "zone3 = 0,50 100,50 100,100 0,100\nzone3_name = drive\n"
#define GATE  "zone0 = 40,0  60,0 60,60 40,60\nzone0_name = gate 1\nzone0_alert = true\n"

TEST zones_in_the_order_they_were_entered(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n" DRIVE GATE));
	ASSERT_EQ(2, rmd.nzones);
	look(100 * SEC, 100 * SEC, BOX(0, "person", 0.8, 10, 10));
	look(101 * SEC, 101 * SEC, BOX(0, "person", 0.8, 10, 90));
	look(102 * SEC, 102 * SEC, BOX(0, "person", 0.8, 50, 55)); /* in both */
	look(103 * SEC, 103 * SEC, BOX(0, "person", 0.8, 10, 90));
	look(104 * SEC, 104 * SEC, BOX(1, "car", 0.8, 10, 90));
	end();
	ASSERT_EQ(2, s.n);
	ASSERT_EQ(2, s.ev[0].nzones);
	ASSERT_STR_EQ("drive", rmd.zones[s.ev[0].zone[0]].name);
	ASSERT_STR_EQ("gate 1", rmd.zones[s.ev[0].zone[1]].name);
	ASSERT(s.ev[0].alert); /* once in it is enough */
	ASSERT_EQ(1, s.ev[1].nzones);
	ASSERT_FALSE(s.ev[1].alert);
	PASS();
}

/* Whoever is near stands past the picture's lower edge */
TEST a_zone_to_the_edge_has_the_edge_in_it(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n" DRIVE));
	look(100 * SEC, 100 * SEC, BOX(0, "person", 0.8, 100, 100));
	look(101 * SEC, 101 * SEC, BOX(1, "car", 0.8, 0, 120));
	end();
	ASSERT_EQ(1, s.ev[0].nzones);
	ASSERT_EQ(1, s.ev[1].nzones);
	PASS();
}

/* Entered with one look, they are in the order of their numbers */
TEST two_zones_at_once_are_in_their_order(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n" DRIVE GATE));
	look(100 * SEC, 100 * SEC, BOX(0, "person", 0.8, 50, 55));
	end();
	char cmd[512];
	ASSERT(rmd_detect_command(&rmd, &s.ev[0], cmd, sizeof(cmd)) > 0);
	ASSERT(strstr(cmd, "[\"gate 1\",\"drive\"]"));
	PASS();
}

/* It stands under its middle, and where there is no picture size there is no place */
TEST a_wide_box_is_where_its_middle_is(void)
{
	static const char box[] = "\"timestamp\":%d,\"detections\":[{\"x0\":%d,\"x1\":%d,\"y0\":0,"
				  "\"y1\":250,\"confidence\":1,\"class\":0}]}";
	static const struct {
		const char *size;
		int x0, x1, zones;
	} t[] = {
		{"{\"width\":1000,\"height\":500,", 300, 700, 1},
		{"{\"width\":1000,\"height\":500,", 0, 700, 0},
		{"{\"width\":1000,\"height\":500,", 300, 1000, 0},
		{"{", 300, 700, 0},
	};
	for (int i = 0; i < 4; i++) {
		sent_t s;
		char reply[256];
		/* the last would be in the far corner */
		ASSERT(start(&s, i < 3 ? "algorithm = ring\n" GATE : "algorithm = ring\n" DRIVE));
		int n = snprintf(reply, sizeof(reply), "%s", t[i].size);
		snprintf(reply + n, sizeof(reply) - n, box, 100, t[i].x0, t[i].x1);
		poll_at(200, reply);
		end();
		ASSERT_EQ(1, s.n);
		ASSERT_EQ(t[i].zones, s.ev[0].nzones);
	}
	/* half out of the picture on the left */
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n" DRIVE));
	look(100 * SEC, 100 * SEC,
	     "{\"x0\":-90,\"x1\":20,\"y1\":400,\"confidence\":1,\"class\":0}");
	end();
	ASSERT_EQ(1, s.ev[0].nzones);
	PASS();
}

TEST a_zone_that_is_not_one_is_left_out(void)
{
	static const char *const bad[] = {
		"0,0 100,100",
		"0,0 100,0 100",
		"0,0 100,0 101,100",
		"0,0 100,0 -1,100",
		"0,0 100,0 100,100x",
		"0,0 100,0 nan,100",
		"0,0;100,0;100,100",
		"0 0 100 0 100 100",
		"a",
		"0,0 1,0 2,0 3,0 4,0 5,0 6,0 7,0 8,0 9,0 10,0 11,0 12,0 13,0 14,0 15,0 16,9",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char conf[256];
		sent_t s;
		snprintf(conf, sizeof(conf), "algorithm = ring\nzone1 = %s\n", bad[i]);
		ASSERT(start(&s, conf));
		ASSERT_EQm(bad[i], 0, rmd.nzones);
	}
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\nzone1 = 0,0  33.5,0\t100,100 # a comment\n"));
	ASSERT_EQ(1, rmd.nzones);
	ASSERT_EQ(3, rmd.zones[0].npoints);
	ASSERT_STR_EQ("zone1", rmd.zones[0].name);
	PASS();
}

/* ── to rmr ── */

/* What rmd sends is what rmr reads */
TEST the_command_becomes_the_line(void)
{
	sent_t s;
	ASSERT(start(&s, "algorithm = ring\n" DRIVE GATE));
	look(20 * SEC, 20 * SEC, BOX(0, "person", 0.91, 10, 90));
	look(29 * SEC, 29 * SEC, BOX(0, "person", 0.8, 50, 55) "," PERSON);
	end();
	char cmd[2048];
	rmr_event_t e;
	ASSERT(rmd_detect_command(&rmd, &s.ev[0], cmd, sizeof(cmd)) > 0);
	ASSERT_EQ(NULL, rmr_event_parse(cmd, 100 * SEC, T0 + 100 * SEC, &e));
	ASSERT_EQ(RMR_CAT_EV_ALERT, e.ev.kind);
	ASSERT_STR_EQ("sub", e.ev.stream);
	ASSERT_EQ(T0 + 20 * SEC, e.ev.start_us);
	ASSERT_EQ(9 * SEC, e.ev.length_us);
	ASSERT_EQ(91, e.ev.value);
	ASSERT_STR_EQ("class=person zone=drive,gate%201 n=2", e.ev.extras);
	ASSERT_EQ(-1, rmd_detect_command(&rmd, &s.ev[0], cmd, 64));

	look(200 * SEC, 200 * SEC, PERSON);
	end();
	ASSERT(rmd_detect_command(&rmd, &s.ev[1], cmd, sizeof(cmd)) > 0);
	ASSERT_EQ(NULL, rmr_event_parse(cmd, 201 * SEC, T0 + 201 * SEC, &e));
	ASSERT_EQ(RMR_CAT_EV_DETECT, e.ev.kind);
	ASSERT_STR_EQ("class=person", e.ev.extras);
	PASS();
}

TEST the_longest_command_goes_through(void)
{
	char conf[4096] = "algorithm = ring\n";
	for (int i = 0; i < RMD_DETECT_ZONES; i++) {
		size_t n = strlen(conf);
		snprintf(conf + n, sizeof(conf) - n,
			 "zone%d = 0,0 100,0 100,100 0,100\n"
			 "zone%d_name = %02d345678901234567890123456789012345\n",
			 i, i, i);
	}
	sent_t s;
	ASSERT(start(&s, conf));
	ASSERT_EQ(RMD_DETECT_ZONES, rmd.nzones);
	char box[256];
	snprintf(box, sizeof(box),
		 "{\"id\":4294967295,\"class\":0,\"confidence\":1,\"label\":\"%0140d\"}", 0);
	look(20 * SEC, 20 * SEC, box);
	end();
	ASSERT_EQ(RMD_DETECT_ZONES, s.ev[0].nzones);
	char cmd[2048];
	rmr_event_t e;
	s.ev[0].still = true;
	ASSERT(rmd_detect_command(&rmd, &s.ev[0], cmd, sizeof(cmd)) > 0);
	ASSERT_EQ(NULL, rmr_event_parse(cmd, 100 * SEC, T0 + 100 * SEC, &e));
	ASSERT(strstr(e.ev.extras, " id=4294967295 "));
	ASSERT_EQ(6 + 127 + 14 + 6 + 16 * 31 + 15 + 10, (int)strlen(e.ev.extras));
	PASS();
}

SUITE(rmd_detect_suite)
{
	RUN_TEST(an_object_ends_where_it_was_last_seen);
	RUN_TEST(each_class_is_an_event_of_its_own);
	RUN_TEST(a_class_seen_again_is_the_same_event_for_ten_seconds);
	RUN_TEST(a_long_presence_is_cut);
	RUN_TEST(a_cut_where_nothing_was_seen);
	RUN_TEST(a_look_not_answered_ends_it);
	RUN_TEST(a_result_from_before_is_not_an_event);
	RUN_TEST(the_classes_to_write_and_to_alert_to);
	RUN_TEST(a_box_without_a_name);
	RUN_TEST(a_comment_is_not_a_list);
	RUN_TEST(a_long_name_is_cut_between_letters);
	RUN_TEST(a_score_is_rounded_and_an_empty_name_is_none);
	RUN_TEST(events_wait_and_the_queue_ends);
	RUN_TEST(motion_algorithms_have_no_objects);
	RUN_TEST(more_classes_than_there_is_room_for);
	RUN_TEST(each_object_is_an_event_of_its_own);
	RUN_TEST(an_object_has_the_class_it_had_last);
	RUN_TEST(a_piece_of_an_object_keeps_its_number_and_name);
	RUN_TEST(an_object_at_rest_has_no_event_until_it_moves);
	RUN_TEST(a_short_rest_ends_nothing);
	RUN_TEST(only_one_that_is_seen_comes_to_rest);
	RUN_TEST(a_cut_before_the_rest);
	RUN_TEST(one_at_rest_that_is_not_seen);
	RUN_TEST(the_look_that_ends_it_counts);
	RUN_TEST(one_at_rest_makes_room);
	RUN_TEST(a_class_does_not_rest);
	RUN_TEST(a_number_that_is_not_one);
	RUN_TEST(zones_in_the_order_they_were_entered);
	RUN_TEST(a_zone_to_the_edge_has_the_edge_in_it);
	RUN_TEST(two_zones_at_once_are_in_their_order);
	RUN_TEST(a_wide_box_is_where_its_middle_is);
	RUN_TEST(a_zone_that_is_not_one_is_left_out);
	RUN_TEST(the_command_becomes_the_line);
	RUN_TEST(the_longest_command_goes_through);
}
