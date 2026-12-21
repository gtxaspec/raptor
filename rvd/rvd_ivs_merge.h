/*
 * rvd_ivs_merge.h -- join the pieces of one object that the detector boxed
 * separately ([motion] merge_classes, merge_gap)
 *
 * A car behind a tree trunk or a lamp post comes out of the model as two
 * boxes, one each side of the trunk, that touch but hardly overlap (IoU
 * ~0.03 on a Wyze Cam v3, 2026-11-30), so NMS keeps both and the preview
 * shows two vehicles. Sometimes a third, weaker box covers the whole car.
 *
 * Two boxes of the same (enabled) class become one box around both when
 *   - most of the smaller lies inside the larger (>= 60 % of its area), or
 *   - they sit side by side (or one above the other) with a gap of at most
 *     merge_gap percent of the narrower box, overlap across that direction
 *     by >= 60 % of the smaller box, and are of similar size across it
 *     (smaller >= 60 % of the larger).
 * This repeats until no pair is left. The joined box keeps the higher
 * confidence. Two cars parked nose to tail with less than the gap between
 * them become one box: keep merge_gap small, and leave classes whose
 * members stand close together (people) out of merge_classes.
 */

#ifndef RVD_IVS_MERGE_H
#define RVD_IVS_MERGE_H

#include <stdint.h>

#include "raptor_hal.h"

/*
 * Merge r's detections in place. Only classes with their bit set in
 * class_mask take part. gap_pct = the largest gap, in percent of the
 * narrower box, that still joins side-by-side boxes (0 = they must touch or
 * overlap). The survivors are packed to the front in their original order;
 * returns the new r->count.
 */
int rvd_ivs_merge(rss_ivs_detect_result_t *r, uint32_t class_mask, int gap_pct);

/* Called for each merge_classes token that is not a class id in 0..31. */
typedef void (*rvd_ivs_merge_skip_fn)(const char *tok, int len, void *ctx);

/*
 * Parse merge_classes ("2", "2, 5", "2 5") into a class mask: bit n =
 * class n. Commas, spaces and tabs separate ids. A token that is not an id
 * in 0..31 ("vehicle", "40", "2x") is left out and passed to skip (if not
 * NULL), so the caller can warn.
 */
uint32_t rvd_ivs_merge_classes(const char *s, rvd_ivs_merge_skip_fn skip, void *ctx);

#endif /* RVD_IVS_MERGE_H */
