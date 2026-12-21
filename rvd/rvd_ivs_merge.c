/*
 * rvd_ivs_merge.c -- join the pieces of one object (see rvd_ivs_merge.h)
 */

#include "rvd_ivs_merge.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Share of the smaller box (percent) that makes "mostly inside" or "lined up". */
#define MERGE_COVER_PCT 60

static inline int imin(int a, int b)
{
	return a < b ? a : b;
}

static inline int imax(int a, int b)
{
	return a > b ? a : b;
}

/* overlap of [a0, a1] and [b0, b1], inclusive pixels; <= 0 = a gap of -that */
static inline int span_overlap(int a0, int a1, int b0, int b1)
{
	return imin(a1, b1) - imax(a0, b0) + 1;
}

/* side by side along one axis (along = x for left/right neighbours) */
static bool beside(int a0, int a1, int b0, int b1, /* along */
		   int c0, int c1, int d0, int d1, /* across */
		   int gap_pct)
{
	int gap = -span_overlap(a0, a1, b0, b1); /* < 0 = they overlap */
	int narrow = imin(a1 - a0 + 1, b1 - b0 + 1);
	if ((int64_t)gap * 100 > (int64_t)gap_pct * narrow)
		return false;
	int ha = c1 - c0 + 1, hb = d1 - d0 + 1;
	int small = imin(ha, hb), large = imax(ha, hb);
	if ((int64_t)small * 100 < (int64_t)MERGE_COVER_PCT * large)
		return false;
	return (int64_t)span_overlap(c0, c1, d0, d1) * 100 >= (int64_t)MERGE_COVER_PCT * small;
}

static bool joins(const rss_rect_t *a, const rss_rect_t *b, int gap_pct)
{
	int ow = span_overlap(a->p0_x, a->p1_x, b->p0_x, b->p1_x);
	int oh = span_overlap(a->p0_y, a->p1_y, b->p0_y, b->p1_y);
	if (ow > 0 && oh > 0) {
		int64_t inter = (int64_t)ow * oh;
		int64_t aa = (int64_t)(a->p1_x - a->p0_x + 1) * (a->p1_y - a->p0_y + 1);
		int64_t ab = (int64_t)(b->p1_x - b->p0_x + 1) * (b->p1_y - b->p0_y + 1);
		if (inter * 100 >= MERGE_COVER_PCT * (aa < ab ? aa : ab))
			return true;
	}
	return beside(a->p0_x, a->p1_x, b->p0_x, b->p1_x, a->p0_y, a->p1_y, b->p0_y, b->p1_y,
		      gap_pct) ||
	       beside(a->p0_y, a->p1_y, b->p0_y, b->p1_y, a->p0_x, a->p1_x, b->p0_x, b->p1_x,
		      gap_pct);
}

static bool merging(int cls, uint32_t class_mask)
{
	return cls >= 0 && cls < 32 && (class_mask & (1u << cls));
}

int rvd_ivs_merge(rss_ivs_detect_result_t *r, uint32_t class_mask, int gap_pct)
{
	int n = r->count;
	if (n > RSS_IVS_MAX_DETECTIONS)
		n = RSS_IVS_MAX_DETECTIONS;
	if (n < 2 || !class_mask)
		return r->count = n;
	if (gap_pct < 0)
		gap_pct = 0;

	rss_ivs_detection_t *d = r->detections;
	bool gone[RSS_IVS_MAX_DETECTIONS] = {false};
	bool changed = true;
	while (changed) {
		changed = false;
		for (int i = 0; i < n; i++) {
			if (gone[i] || !merging(d[i].class_id, class_mask))
				continue;
			for (int j = i + 1; j < n; j++) {
				if (gone[j] || d[j].class_id != d[i].class_id ||
				    !joins(&d[i].box, &d[j].box, gap_pct))
					continue;
				d[i].box.p0_x = imin(d[i].box.p0_x, d[j].box.p0_x);
				d[i].box.p0_y = imin(d[i].box.p0_y, d[j].box.p0_y);
				d[i].box.p1_x = imax(d[i].box.p1_x, d[j].box.p1_x);
				d[i].box.p1_y = imax(d[i].box.p1_y, d[j].box.p1_y);
				if (d[j].confidence > d[i].confidence)
					d[i].confidence = d[j].confidence;
				gone[j] = true;
				changed = true;
			}
		}
	}

	int m = 0;
	for (int i = 0; i < n; i++)
		if (!gone[i])
			d[m++] = d[i];
	return r->count = m;
}

uint32_t rvd_ivs_merge_classes(const char *s, rvd_ivs_merge_skip_fn skip, void *ctx)
{
	static const char sep[] = " ,\t";
	uint32_t mask = 0;
	while (s && *s) {
		s += strspn(s, sep);
		int len = (int)strcspn(s, sep);
		if (!len)
			break;
		char *end;
		long id = strtol(s, &end, 10);
		if (end == s + len && *s >= '0' && *s <= '9' && id >= 0 && id < 32)
			mask |= 1u << id;
		else if (skip)
			skip(s, len, ctx);
		s += len;
	}
	return mask;
}
