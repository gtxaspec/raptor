/*
 * rai_sock.h -- which daemon answers ivs-status and ivs-detections
 */

#ifndef RAI_SOCK_H
#define RAI_SOCK_H

#include <stdbool.h>
#include <string.h>

#include <rss_common.h>
#include <rss_ipc.h>

/* [motion] algorithm = ring: rvd only publishes frames and rai runs the model */
static inline bool rai_runs_motion(rss_config_t *cfg)
{
	return strcmp(rss_config_get_str(cfg, "motion", "algorithm", "move"), "ring") == 0;
}

/* The control socket with the detections of the configured algorithm. rai's
 * replies are rvd's, so a reader needs nothing but the address. */
static inline const char *rai_ivs_sock(rss_config_t *cfg)
{
	return rai_runs_motion(cfg) ? RSS_RUN_DIR "/rai.sock" : RSS_RUN_DIR "/rvd.sock";
}

#endif /* RAI_SOCK_H */
