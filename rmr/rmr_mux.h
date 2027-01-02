/*
 * rmr_mux.h -- Fragmented MP4 muxer
 *
 * Standalone fMP4 writer for H.264/H.265 video + PCM/G.711 audio.
 * Output via write callback (no file I/O). Each flush emits one
 * moof+mdat fragment. One sidx after moov indexes those fragments.
 * Crash-safe by design.
 *
 * Usage:
 *   mux = rmr_mux_create(write_fn, ctx);
 *   rmr_mux_set_video(mux, &vp, sps, sps_len, pps, pps_len, NULL, 0);
 *   rmr_mux_set_audio(mux, &ap);
 *   rmr_mux_start(mux);           // writes ftyp + moov
 *   for each frame:
 *     rmr_mux_write_video(mux, &sample);
 *     rmr_mux_write_audio(mux, &sample);
 *     if (keyframe) rmr_mux_flush_fragment(mux);  // writes moof + mdat
 *   rmr_mux_finalize(mux);        // optional mfra
 *   rmr_mux_destroy(mux);
 */

#ifndef RMR_MUX_H
#define RMR_MUX_H

#include <stdint.h>
#include <stdbool.h>

/* Video codec */
#define RMR_CODEC_H264	0
#define RMR_CODEC_H265	1
#define RMR_CODEC_MJPEG 2

/* Audio codec (values match RAD ring header codec IDs) */
#define RMR_AUDIO_PCMU 0   /* G.711 mu-law */
#define RMR_AUDIO_PCMA 8   /* G.711 A-law  */
#define RMR_AUDIO_L16  11  /* Linear PCM 16-bit */
#define RMR_AUDIO_AAC  97  /* AAC-LC (raw AUs, no ADTS) */
#define RMR_AUDIO_OPUS 111 /* Opus */

typedef struct rmr_mux rmr_mux_t;

typedef struct {
	uint8_t codec; /* RMR_CODEC_H264 / RMR_CODEC_H265 / RMR_CODEC_MJPEG */
	uint16_t width;
	uint16_t height;
	uint32_t timescale; /* typically 90000 */
	/* Duration (timescale units) for a fragment's last sample when no
	 * following sample exists to derive it from. A fragment-per-sample
	 * writer (the timelapse) must set this to its presentation grid
	 * step or every sample's declared duration contradicts the DTS
	 * grid and players drop or stretch frames. 0 = timescale/25. */
	uint32_t default_duration;
} rmr_video_params_t;

typedef struct {
	uint8_t codec;		 /* RMR_AUDIO_PCMU/PCMA/L16 */
	uint32_t sample_rate;	 /* 8000 or 16000 */
	uint8_t channels;	 /* 1 */
	uint8_t bits_per_sample; /* 8 for G.711, 16 for L16 */
	uint8_t aot;		 /* AAC object type (2=LC, 5=HE v1), 0 otherwise */
} rmr_audio_params_t;

typedef struct {
	const uint8_t *data; /* AVCC/HVCC length-prefixed NALs */
	uint32_t size;
	int64_t dts; /* decode timestamp in timescale units */
	int64_t pts; /* presentation timestamp (= dts for no B-frames) */
	bool is_key;
} rmr_video_sample_t;

typedef struct {
	const uint8_t *data;
	uint32_t size;
	int64_t dts; /* in audio timescale units (sample_rate) */
} rmr_audio_sample_t;

/* Write callback: emit bytes to output sink.
 * Returns 0 on success, -1 on error (muxer stops). */
typedef int (*rmr_write_fn)(const void *buf, uint32_t len, void *ctx);

/* Create/destroy */
rmr_mux_t *rmr_mux_create(rmr_write_fn write_fn, void *write_ctx);
void rmr_mux_destroy(rmr_mux_t *mux);

/* Set codec parameters (must call before rmr_mux_start).
 * SPS/PPS/VPS are raw NAL payloads without start codes.
 * Pass vps=NULL, vps_len=0 for H.264. */
int rmr_mux_set_video(rmr_mux_t *mux, const rmr_video_params_t *params, const uint8_t *sps,
		      uint32_t sps_len, const uint8_t *pps, uint32_t pps_len, const uint8_t *vps,
		      uint32_t vps_len);
int rmr_mux_set_audio(rmr_mux_t *mux, const rmr_audio_params_t *params);

/* Write file header (ftyp + moov). */
int rmr_mux_start(rmr_mux_t *mux);

/* Accumulate samples into current fragment. */
int rmr_mux_write_video(rmr_mux_t *mux, const rmr_video_sample_t *sample);
int rmr_mux_write_audio(rmr_mux_t *mux, const rmr_audio_sample_t *sample);

/* Flush current fragment (moof + mdat) to output. */
int rmr_mux_flush_fragment(rmr_mux_t *mux);

/* Bytes the next flush will write (0 with nothing pending) */
uint32_t rmr_mux_pending_bytes(const rmr_mux_t *mux);

/* Drop the pending fragment unwritten; returns the video frames dropped.
 * Fragments carry absolute decode times, so the file keeps a gap there. */
uint32_t rmr_mux_discard_fragment(rmr_mux_t *mux);

/* Write mfra box for random access (optional, call before destroy). */
int rmr_mux_finalize(rmr_mux_t *mux);

/* Flush any open fragment and write the count box into the open reference.
 * The caller may then note the final signature. rmr_mux_write_mfra ends the
 * index and writes mfra, which is the last box in the file. */
int rmr_mux_prepare_end(rmr_mux_t *mux);
int rmr_mux_mfra_image(rmr_mux_t *mux, uint8_t **buf, uint32_t *len);
int rmr_mux_commit_mfra(rmr_mux_t *mux, const uint8_t *buf, uint32_t len);
int rmr_mux_write_mfra(rmr_mux_t *mux);

/*
 * mehd (movie fragment duration) in mvex. moov carries it as zero; the
 * caller pwrites the 20-byte box returned here, with the duration of the
 * fragments written so far, once the file holds them (after finalize, or
 * at a sync). With video that is from its first sample to the end of its
 * last, time lost between them included. Same contract as the GPS index
 * below.
 */
int rmr_mux_mehd_index(rmr_mux_t *mux, uint8_t **buf, uint32_t *len, uint64_t *file_off);

/*
 * sidx fragment index, reserved after moov for max_fragments fragments
 * (enable before rmr_mux_start; at most 65535). A flush adds its fragment
 * to the open reference or starts a new one; one without video, in a file
 * with video, adds only its bytes. The caller pwrites the payload returned
 * here over the box start at each sync and at finalize, as with the GPS
 * index: until then the box is zeros and reads as an empty index.
 */
int rmr_mux_enable_index(rmr_mux_t *mux, uint32_t max_refs, uint32_t group_ms);

/*
 * The index is not signed. The verifier zeroes the sidx header and the
 * references named by the last count box that a signature box follows (a
 * free box, magic RMR1). A count box after the last signature is ignored.
 * With no signed count the whole box is zeroed: it was zeros when it was
 * signed, and the references are not checked. One byte off a box boundary
 * is the same case. The sidx header's own reference_count is patched
 * after that signature, so it is not that length. A reader that seeks by
 * the index trusts its bytes.
 *
 * The box keeps its reserved size: its unused reference slots are zeros
 * after the used ones. ffmpeg reads the stated count and ignores the rest.
 */

/*
 * The caller wrote `len` bytes to the file itself, between fragments (a GPS
 * record, a signature box). Call it after the write succeeds, so the index
 * covers the bytes.
 */
void rmr_mux_note_extra(rmr_mux_t *mux, uint32_t len);
int rmr_mux_sidx_index(rmr_mux_t *mux, uint8_t **buf, uint32_t *len, uint64_t *file_off);

/* The used reference count, as a free box (magic RMR1). 1 when written, 0
 * when this mux has no index, -1 on a write error. Call it, sign, then
 * pwrite the sidx: the count has to be inside a signed span. */
int rmr_mux_write_sidx_count(rmr_mux_t *mux);

/*
 * GPS record index (layout in rmr_gps.h). enable before rmr_mux_start
 * to reserve room for max_records; the caller writes each record box
 * itself and reports its file offset. rmr_mux_gps_index returns the
 * filled payload (malloc'd) and where it goes in the file, for a
 * pwrite once the file is otherwise complete.
 */
int rmr_mux_enable_gps(rmr_mux_t *mux, uint32_t max_records);
void rmr_mux_gps_add(rmr_mux_t *mux, uint64_t file_off);
int rmr_mux_gps_index(rmr_mux_t *mux, uint32_t rec_size, uint8_t **buf, uint32_t *len,
		      uint64_t *file_off);

#endif /* RMR_MUX_H */
