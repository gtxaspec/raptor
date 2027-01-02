/*
 * rvd_ivs_strength.h -- how much of the frame moves, from the move
 * algorithm's zones
 */

#ifndef RVD_IVS_STRENGTH_H
#define RVD_IVS_STRENGTH_H

/* The zones with motion among the first count, in percent, rounded up: one
 * zone of many is not 0. */
static inline int rvd_ivs_strength(const int *zone, int count)
{
	int active = 0;
	for (int i = 0; i < count; i++)
		active += zone[i] != 0;
	return count > 0 ? (active * 100 + count - 1) / count : 0;
}

#endif /* RVD_IVS_STRENGTH_H */
