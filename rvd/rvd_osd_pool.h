#ifndef RVD_OSD_POOL_H
#define RVD_OSD_POOL_H

#include <stdbool.h>
#include <stdint.h>

#include <rss_common.h>

/* Bytes the OSD regions of this config need on the main and sub
 * streams: the [osd.*] sections, and the overlay ROD adds by itself
 * with [motion] on. Before headroom, override and floor. */
uint32_t rvd_osd_pool_bytes(rss_config_t *cfg);

/* Whether the config can end up with regions on the ISP OSD: asked for,
 * or a main that bypasses the IPU OSD (ivdc). */
bool rvd_osd_wants_isp(rss_config_t *cfg);

/* Bytes the T23's bitstream pool needs when only snapshots use it, or 0
 * to leave it at the SDK's size. */
uint32_t rvd_enc_pool_bytes(rss_config_t *cfg);

#endif /* RVD_OSD_POOL_H */
