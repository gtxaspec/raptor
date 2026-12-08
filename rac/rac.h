/*
 * rac.h -- Raptor Audio Client shared header
 */

#ifndef RAC_H
#define RAC_H

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#include <rss_ipc.h>
#include <rss_common.h>

/* rad's AO rate when rad does not answer (its own default) */
#define RAC_AO_RATE_DEFAULT 16000

/* Ring codec IDs (RTP payload types, matches RAD_CODEC_* in rad.h) */
#define RAC_CODEC_PCMU 0
#define RAC_CODEC_PCMA 8
#define RAC_CODEC_L16  11
#define RAC_CODEC_AAC  97
#define RAC_CODEC_OPUS 111

/* Global run flag — defined in rac.c, set by signal handler */
extern volatile sig_atomic_t g_running;

/* Format enum for playback format detection */
enum play_fmt { FMT_PCM, FMT_MP3, FMT_AAC, FMT_OPUS };

/* Record mic audio from ring to file or stdout */
int cmd_record(const char *dest, int max_seconds);

/* Play audio file to speaker ring */
int cmd_play(const char *src, int sample_rate);
int cmd_beep(int freq_hz, int duration_ms, int sample_rate);

/* Send control command to RAD */

#endif /* RAC_H */
