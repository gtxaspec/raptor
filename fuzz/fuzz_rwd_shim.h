/*
 * Minimal shim replacing rwd.h for fuzz targets.
 * Provides only the types and declarations the SDP parser needs,
 * avoiding compy/mbedTLS transitive includes.
 */

#ifndef FUZZ_RWD_SHIM_H
#define FUZZ_RWD_SHIM_H

#include <stdbool.h>
#include <stdint.h>
#include <rss_common.h>

#define RWD_MAX_CANDIDATES 8

typedef struct {
	char ice_ufrag[64];
	char ice_pwd[256];
	char fingerprint[256];
	char setup[16];
	int video_pt;
	int video_h265_pt;
	bool video_h265;
	char video_fmtp[256];
	char video_h265_fmtp[256];
	int audio_pt;
	bool has_pcmu;
	bool has_pcma;
	char mid_video[16];
	char mid_audio[16];
	int mid_ext_id;
	bool has_video;
	bool has_audio;
	struct {
		char ip[64];
		uint16_t port;
	} candidates[RWD_MAX_CANDIDATES];
	int candidate_count;
} rwd_sdp_offer_t;

/* Keep in sync with rwd/rwd.h — the shim mirrors the subset the parser needs. */
typedef enum {
	RWD_SDP_OK = 0,
	RWD_SDP_ERR_SYNTAX,
	RWD_SDP_ERR_ICE_CREDENTIALS,
	RWD_SDP_ERR_NO_FINGERPRINT,
	RWD_SDP_ERR_NO_VIDEO_CODEC,
	RWD_SDP_ERR_CODEC_MISMATCH,
	RWD_SDP_ERR_NO_LOCAL_IP,
	RWD_SDP_ERR_UNKNOWN
} rwd_sdp_reject_t;

#define RWD_RING_CODEC_UNKNOWN 0xFF

rwd_sdp_reject_t rwd_sdp_select_codec(rwd_sdp_offer_t *offer, uint32_t ring_codec);

bool rwd_sdp_offer_accepts_codec(const rwd_sdp_offer_t *offer, uint32_t codec);

int rwd_sdp_parse_offer(const char *sdp, rwd_sdp_offer_t *offer);
rwd_sdp_reject_t rwd_sdp_parse_offer_r(const char *sdp, rwd_sdp_offer_t *offer);

/* Stub types so rwd_sdp_generate_answer compiles (not fuzzed) */
typedef struct rwd_client rwd_client_t;
typedef struct rwd_server rwd_server_t;

#define RWD_CODEC_PCMU 0
#define RWD_CODEC_PCMA 8
#define RWD_CODEC_OPUS 111

/* rss_codec_t comes from the real raptor-hal header — a second copy of the
 * enum here would drift against it. The build provides the include path
 * (-I../raptor-hal/include in fuzz/Makefile; CI clones raptor-hal as a
 * sibling repo). */
#include <raptor_hal.h>

#endif
