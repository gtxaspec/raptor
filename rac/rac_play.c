/*
 * rac_play.c -- Raptor Audio Client: playback
 *
 * Decode audio (PCM, MP3, AAC, Opus) and publish to speaker ring.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>

#include "rac.h"

#ifdef RAPTOR_MP3
#include <mp3dec.h>
#endif

#ifdef RAPTOR_AAC
#include <faad3.h>
#endif

#ifdef RAPTOR_OPUS
#include <opus/opus.h>
#endif

/* ── Play helpers ── */

/*
 * Deadline-based realtime pacer. start_us is captured at init; each
 * pacer_advance() projects an output deadline from cumulative samples
 * and sample_rate, then sleeps until that deadline. This stops the
 * producer from drifting ahead of realtime over long files, which would
 * otherwise leave a tail in the ring at EOF.
 */
typedef struct {
	int64_t start_us;
	uint64_t samples;
	int sample_rate;
} rac_pacer_t;

static void pacer_init(rac_pacer_t *p, int sample_rate)
{
	p->start_us = rss_timestamp_us();
	p->samples = 0;
	p->sample_rate = sample_rate;
}

static void pacer_advance(rac_pacer_t *p, int samples)
{
	p->samples += (uint64_t)samples;
	int64_t deadline = p->start_us + (int64_t)p->samples * 1000000 / p->sample_rate;
	int64_t now = rss_timestamp_us();
	if (deadline > now)
		usleep((unsigned)(deadline - now));
}

static enum play_fmt detect_format(const char *path, const uint8_t *hdr, size_t hdr_len)
{
	/* Check file extension first */
	if (path) {
		const char *ext = strrchr(path, '.');
		if (ext) {
			if (strcasecmp(ext, ".mp3") == 0)
				return FMT_MP3;
			if (strcasecmp(ext, ".aac") == 0 || strcasecmp(ext, ".adts") == 0)
				return FMT_AAC;
			if (strcasecmp(ext, ".opus") == 0 || strcasecmp(ext, ".ogg") == 0)
				return FMT_OPUS;
			if (strcasecmp(ext, ".pcm") == 0 || strcasecmp(ext, ".raw") == 0 ||
			    strcasecmp(ext, ".wav") == 0)
				return FMT_PCM;
		}
	}
	/* Fall back to magic bytes. Detection order matters here: ADTS-AAC
	 * and MP3 share the 0xFF sync byte, and the MP3 sync mask (top 11
	 * bits = 1) is broader than ADTS (top 12 bits = 1 AND layer=00).
	 * Check the stricter ADTS pattern first so ADTS streams don't get
	 * misdetected as MP3. */
	if (hdr_len >= 4) {
		if (hdr[0] == 'O' && hdr[1] == 'g' && hdr[2] == 'g' && hdr[3] == 'S')
			return FMT_OPUS;
		if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3')
			return FMT_MP3;
		if (hdr[0] == 0xFF && (hdr[1] & 0xF6) == 0xF0)
			return FMT_AAC; /* ADTS sync: 12 bits of 1 + layer=00 */
		if (hdr[0] == 0xFF && (hdr[1] & 0xE0) == 0xE0)
			return FMT_MP3; /* MP3 sync: 11 bits of 1, any layer */
	}
	return FMT_PCM;
}

/* Linear interpolation resampler (matches prudynt's resampleLinear) */
static int resample_linear(const int16_t *in, int in_samples, int in_rate, int16_t *out,
			   int out_max, int out_rate)
{
	if (in_rate == out_rate || in_samples == 0) {
		int n = (in_samples < out_max) ? in_samples : out_max;
		memcpy(out, in, n * sizeof(int16_t));
		return n;
	}
	double ratio = (double)out_rate / (double)in_rate;
	int out_samples = (int)(in_samples * ratio + 0.5);
	if (out_samples > out_max)
		out_samples = out_max;
	for (int i = 0; i < out_samples; i++) {
		double pos = (double)i / ratio;
		int base = (int)pos;
		if (base >= in_samples)
			base = in_samples - 1;
		int next = (base + 1 < in_samples) ? base + 1 : base;
		double frac = pos - base;
		double val = in[base] * (1.0 - frac) + in[next] * frac;
		if (val > 32767)
			val = 32767;
		if (val < -32768)
			val = -32768;
		out[i] = (int16_t)val;
	}
	return out_samples;
}

/* rad plays the speaker ring as-is at its AO rate (it ignores the ring's
 * rate field), so everything published must already be at that rate. */
static int rac_ao_rate(void)
{
	char resp[1024];
	int rate = 0;

	if (rss_ctrl_cmd(RSS_RUN_DIR "/rad.sock", "status", resp, sizeof(resp), 500) > 0 &&
	    rss_json_get_int(resp, "ao_sample_rate", &rate) == 0 && rate >= 8000 && rate <= 96000)
		return rate;
	return RAC_AO_RATE_DEFAULT;
}

/* Resample (if needed), chunk into 20ms frames, publish to ring.
 * Returns the number of samples published at dst_rate. */
static int publish_pcm(rss_ring_t *ring, rac_pacer_t *pacer, const int16_t *pcm, int samples,
		       int src_rate, int dst_rate)
{
	int16_t resamp_buf[8192];
	const int16_t *data = pcm;
	int count = samples;

	if (src_rate != dst_rate) {
		count = resample_linear(pcm, samples, src_rate, resamp_buf,
					(int)(sizeof(resamp_buf) / sizeof(resamp_buf[0])),
					dst_rate);
		data = resamp_buf;
	}

	int chunk = dst_rate / 50; /* 320 samples at 16kHz = 20ms */
	if (chunk <= 0)
		chunk = 320;
	int off = 0;
	while (off < count) {
		int n = (count - off < chunk) ? (count - off) : chunk;
		rss_ring_publish(ring, (const uint8_t *)(data + off), n * 2, rss_timestamp_us(), 0,
				 0, RSS_SRC_SEQ_NONE);
		off += n;
		pacer_advance(pacer, n);
	}
	return count;
}

/* Ask RAD to drain the hardware pipeline: it consumes the ring tail and
 * blocks until the last sample has played (IMP_AO_FlushChnBuf), which is
 * what prevents end-of-playback cutoff. Falls back to a fixed sleep when
 * RAD is unreachable or answers with an error. */
static void rad_drain_or_sleep(void)
{
	char resp[128];
	int r = rss_ctrl_cmd(RSS_RUN_DIR "/rad.sock", "ao-drain", resp, sizeof(resp), 4000);
	if (r <= 0 || !rss_ctrl_resp_is_ok(resp))
		usleep(100000);
}

/* ── Play: decode and write PCM16 to speaker ring ── */

int cmd_play(const char *src, int sample_rate)
{
	FILE *in = NULL;
	bool is_stdin = strcmp(src, "-") == 0;
	if (is_stdin) {
		in = stdin;
	} else {
		in = fopen(src, "rb");
		if (!in) {
			fprintf(stderr, "rac: cannot open %s: %s\n", src, strerror(errno));
			return 1;
		}
	}

	/* Read header for format detection. fread works on pipes too, so
	 * this path serves both file and stdin input. We can't fseek back
	 * on a pipe, so the peeked bytes are kept here and prepended to
	 * the decoder buffer below. */
	uint8_t peek[16];
	size_t peek_len = fread(peek, 1, sizeof(peek), in);
	enum play_fmt fmt = detect_format(is_stdin ? NULL : src, peek, peek_len);

	const char *fmt_str[] = {"pcm", "mp3", "aac", "opus"};
	int ao_rate = rac_ao_rate();
	if (fmt == FMT_PCM)
		fprintf(stderr, "rac: playing %s (pcm), %d Hz -> speaker %d Hz\n",
			is_stdin ? "<stdin>" : src, sample_rate, ao_rate);
	else
		fprintf(stderr, "rac: playing %s (%s) -> speaker %d Hz\n",
			is_stdin ? "<stdin>" : src, fmt_str[fmt], ao_rate);

	/* For a regular file we can rewind and let the decoder slurp the
	 * whole thing. For stdin/pipe we can't — those paths read
	 * incrementally and use `peek` as the initial seed. */
	bool can_rewind = !is_stdin && peek_len > 0;
	if (can_rewind)
		fseek(in, 0, SEEK_SET);

	/* Tell RAD to flush stale hardware audio and prepare for new playback */
	{
		char resp[256];
		rss_ctrl_cmd(RSS_RUN_DIR "/rad.sock", "ao-flush", resp, sizeof(resp), 500);
	}

	/* Create speaker ring */
	rss_ring_t *ring = rss_ring_create("speaker", 16, 64 * 1024);
	if (!ring) {
		fprintf(stderr, "rac: failed to create speaker ring\n");
		if (!is_stdin)
			fclose(in);
		return 1;
	}
	rss_ring_set_stream_info(ring, 0x11, 0, 0, 0, ao_rate, 1, 0, 0);

	/* Wait for AO thread to attach — prevents beginning cutoff */
	for (int i = 0; i < 40 && g_running; i++) {
		if (rss_ring_reader_count(ring) > 0)
			break;
		usleep(5000);
	}

	int ret = 0;
	uint64_t total_samples = 0;
	rac_pacer_t pacer;
	pacer_init(&pacer, ao_rate);

	if (fmt == FMT_PCM) {
		/* Raw PCM16 LE at sample_rate (-r), 20 ms at a time, resampled
		 * to the speaker rate. The peeked bytes (stdin, which can't
		 * rewind) lead the first chunk; an odd byte waits for its pair. */
		size_t cap = (size_t)(sample_rate / 50) * 2;
		if (cap < sizeof(peek))
			cap = sizeof(peek);
		int16_t *buf = malloc(cap);
		if (!buf) {
			ret = 1;
			goto done;
		}
		uint8_t *bytes = (uint8_t *)buf;
		size_t have = 0;
		if (!can_rewind && peek_len > 0) {
			memcpy(bytes, peek, peek_len);
			have = peek_len;
		}
		while (g_running) {
			size_t n = fread(bytes + have, 1, cap - have, in);
			have += n;
			size_t use = have & ~(size_t)1;
			if (use > 0) {
				total_samples += (uint64_t)publish_pcm(
					ring, &pacer, buf, (int)(use / 2), sample_rate, ao_rate);
				memmove(bytes, bytes + use, have - use);
				have -= use;
			}
			if (n == 0)
				break;
		}
		free(buf);
	}
#ifdef RAPTOR_MP3
	else if (fmt == FMT_MP3) {
		/*
		 * Streaming MP3 decoder — handles both file and pipe input.
		 * buf is a refillable window; MP3Decode advances read_ptr as
		 * it consumes, we keep the unconsumed tail and refill from
		 * the input.
		 *
		 * 64 KB is enough headroom: the largest MP3 frame is ~1.5 KB
		 * (320 kbps MPEG-1 L3), so we can always hold a full frame
		 * plus a healthy refill margin. MAX_FRAME_BYTES controls when
		 * we pull more data.
		 */
		enum { MP3_BUF = 64 * 1024, MP3_REFILL_THRESH = 4 * 1024 };
		HMP3Decoder mp3 = MP3InitDecoder();
		if (!mp3) {
			fprintf(stderr, "rac: MP3InitDecoder failed\n");
			ret = 1;
			goto done;
		}
		uint8_t *buf = malloc(MP3_BUF);
		if (!buf) {
			MP3FreeDecoder(mp3);
			ret = 1;
			goto done;
		}

		/* Seed with the peek (which we already consumed from `in`)
		 * and then top up from the stream. */
		int bytes_left = 0;
		if (peek_len > 0 && !can_rewind) {
			memcpy(buf, peek, peek_len);
			bytes_left = (int)peek_len;
		}
		size_t n = fread(buf + bytes_left, 1, (size_t)(MP3_BUF - bytes_left), in);
		bytes_left += (int)n;

		int16_t pcm_buf[2304]; /* max MP3 frame: 1152 samples * 2 channels */
		bool eof = false;

		while (g_running && bytes_left > 0) {
			/* Refill when running low so MP3Decode always sees at
			 * least a full max-size frame plus headroom. The
			 * unconsumed tail is already at buf[0..bytes_left]
			 * (compacted after each successful decode below), so
			 * just fread onto the end. */
			if (!eof && bytes_left < MP3_REFILL_THRESH) {
				n = fread(buf + bytes_left, 1, (size_t)(MP3_BUF - bytes_left), in);
				if (n == 0)
					eof = true;
				bytes_left += (int)n;
			}

			int offset = MP3FindSyncWord(buf, bytes_left);
			if (offset < 0) {
				if (eof)
					break;
				/* No sync in this window — drain and refill. */
				bytes_left = 0;
				continue;
			}
			if (offset > 0) {
				memmove(buf, buf + offset, (size_t)(bytes_left - offset));
				bytes_left -= offset;
			}

			unsigned char *read_ptr = buf;
			int err = MP3Decode(mp3, &read_ptr, &bytes_left, pcm_buf, 0);
			if (err) {
				if (err == -6) /* INDATA_UNDERFLOW — need more */
					continue;
				/* Bad frame: skip the sync byte and retry. */
				if (bytes_left > 1) {
					memmove(buf, buf + 1, (size_t)(bytes_left - 1));
					bytes_left--;
				} else {
					bytes_left = 0;
				}
				continue;
			}
			/* MP3Decode leaves read_ptr past the consumed frame
			 * and bytes_left set to whatever remains. Shift the
			 * tail back to buf start for the next refill. */
			if (bytes_left > 0 && read_ptr != buf)
				memmove(buf, read_ptr, (size_t)bytes_left);

			MP3FrameInfo info;
			MP3GetLastFrameInfo(mp3, &info);

			int samples = info.outputSamps / info.nChans;
			if (info.nChans == 2) {
				for (int i = 0; i < samples; i++)
					pcm_buf[i] = (pcm_buf[i * 2] + pcm_buf[i * 2 + 1]) / 2;
			}
			total_samples +=
				publish_pcm(ring, &pacer, pcm_buf, samples, info.samprate, ao_rate);
		}
		free(buf);
		MP3FreeDecoder(mp3);
	}
#endif
#ifdef RAPTOR_AAC
	else if (fmt == FMT_AAC) {
		/*
		 * Streaming ADTS-AAC decoder (same pattern as MP3 above).
		 * An ADTS frame is at most 8191 bytes; 16 KB holds a whole
		 * one plus the refill threshold. libfaad decodes one frame
		 * per call, resyncs itself (reporting the skipped bytes) and
		 * says NEED_MORE_DATA rather than guessing at a short frame.
		 */
		enum { AAC_BUF = 16 * 1024, AAC_REFILL_THRESH = 8 * 1024 };
		faad_config cfg;
		faad_decoder *aac = NULL;
		faad_status st = faad_config_init(&cfg, (uint32_t)sizeof(cfg));
		if (st == FAAD_OK) {
			cfg.stream_format = FAAD_STREAM_ADTS;
			cfg.output_format = FAAD_OUTPUT_16BIT;
			cfg.downmix_mode = FAAD_DOWNMIX_MONO;
			st = faad_decoder_open(&cfg, NULL, 0, &aac);
		}
		faad_stream_info info = {.struct_size = sizeof(info)};
		if (st == FAAD_OK)
			st = faad_decoder_get_info(aac, &info);
		if (st != FAAD_OK) {
			fprintf(stderr, "rac: AAC decoder init failed: %s\n", faad_strerror(st));
			faad_decoder_close(&aac);
			ret = 1;
			goto done;
		}
		/* Lifetime PCM bound, implicit SBR/PS included. */
		uint32_t pcm_cap = info.max_output_bytes;
		uint8_t *buf = malloc(AAC_BUF);
		int16_t *pcm_buf = malloc(pcm_cap);
		if (!buf || !pcm_buf) {
			free(buf);
			free(pcm_buf);
			faad_decoder_close(&aac);
			ret = 1;
			goto done;
		}

		uint32_t bytes_left = 0;
		if (peek_len > 0 && !can_rewind) {
			memcpy(buf, peek, peek_len);
			bytes_left = (uint32_t)peek_len;
		}
		bool eof = false;
		int out_rate = 0;

		while (g_running) {
			if (!eof && bytes_left < AAC_REFILL_THRESH) {
				size_t n = fread(buf + bytes_left, 1, AAC_BUF - bytes_left, in);
				if (n == 0)
					eof = true;
				bytes_left += (uint32_t)n;
			}
			if (bytes_left == 0)
				break;

			uint32_t used = 0, written = 0, flags = 0;
			st = faad_decode_frame(aac, buf, bytes_left, &used, pcm_buf, pcm_cap,
					       &written, &flags);
			if (st == FAAD_ERR_NEED_MORE_DATA) {
				if (eof)
					break;
				if (bytes_left == AAC_BUF) {
					/* No valid frame outgrows the buffer. */
					memmove(buf, buf + 1, bytes_left - 1);
					bytes_left--;
					continue;
				}
				size_t n = fread(buf + bytes_left, 1, AAC_BUF - bytes_left, in);
				if (n == 0)
					eof = true;
				bytes_left += (uint32_t)n;
				continue;
			}
			/* Sync loss and rejected frames report the bytes to
			 * skip; anything that consumed nothing skips one so
			 * the loop always advances. */
			if (st != FAAD_OK && used == 0)
				used = 1;
			if (used > bytes_left)
				used = bytes_left;
			memmove(buf, buf + used, bytes_left - used);
			bytes_left -= used;
			if (st != FAAD_OK || written == 0)
				continue;

			if ((flags & FAAD_FRAME_FORMAT_CHANGED) || out_rate == 0) {
				faad_stream_info fi = {.struct_size = sizeof(fi)};
				if (faad_decoder_get_info(aac, &fi) == FAAD_OK)
					out_rate = (int)fi.sample_rate;
			}
			if (out_rate <= 0)
				continue;
			int samples = (int)(written / sizeof(int16_t)); /* mono downmix */
			total_samples +=
				publish_pcm(ring, &pacer, pcm_buf, samples, out_rate, ao_rate);
		}
		free(buf);
		free(pcm_buf);
		faad_decoder_close(&aac);
	}
#endif
#ifdef RAPTOR_OPUS
	else if (fmt == FMT_OPUS) {
		/*
		 * Streaming Ogg/Opus decoder. Each Ogg page has a 27-byte
		 * fixed header followed by a variable segment table and
		 * body. Max page size is 27 + 255 + 255*255 = 65307 bytes,
		 * so the working buffer must be at least that; 96 KB leaves
		 * refill headroom.
		 *
		 * Packets can span multiple segments within a page (last
		 * segment == 255 flag). We follow upstream libopus examples
		 * and assume packets do not span pages — Ogg permits it, but
		 * opus streams in practice keep one packet per page group.
		 */
		enum { OPUS_BUF = 96 * 1024, OPUS_REFILL_THRESH = 65 * 1024 };

		int opus_err;
		int opus_rate = sample_rate;
		if (opus_rate != 8000 && opus_rate != 12000 && opus_rate != 16000 &&
		    opus_rate != 24000 && opus_rate != 48000)
			opus_rate = 48000; /* fallback to 48kHz if non-standard */
		OpusDecoder *opus_dec = opus_decoder_create(opus_rate, 1, &opus_err);
		if (opus_err != OPUS_OK || !opus_dec) {
			fprintf(stderr, "rac: opus_decoder_create failed: %d\n", opus_err);
			ret = 1;
			goto done;
		}

		uint8_t *buf = malloc(OPUS_BUF);
		if (!buf) {
			opus_decoder_destroy(opus_dec);
			ret = 1;
			goto done;
		}

		int bytes_left = 0;
		if (peek_len > 0 && !can_rewind) {
			memcpy(buf, peek, peek_len);
			bytes_left = (int)peek_len;
		}
		size_t n = fread(buf + bytes_left, 1, (size_t)(OPUS_BUF - bytes_left), in);
		bytes_left += (int)n;

		int16_t pcm_buf[5760]; /* max Opus frame: 120 ms at 48 kHz */
		int page_count = 0;
		bool eof = false;

		while (g_running && bytes_left > 0) {
			if (!eof && bytes_left < OPUS_REFILL_THRESH) {
				n = fread(buf + bytes_left, 1, (size_t)(OPUS_BUF - bytes_left), in);
				if (n == 0)
					eof = true;
				bytes_left += (int)n;
			}

			/* Need at least the 27-byte fixed Ogg header before
			 * we can tell how big the page is. */
			if (bytes_left < 27) {
				if (eof)
					break;
				continue;
			}
			if (buf[0] != 'O' || buf[1] != 'g' || buf[2] != 'g' || buf[3] != 'S') {
				/* Drop one byte and resync. */
				memmove(buf, buf + 1, (size_t)(bytes_left - 1));
				bytes_left--;
				continue;
			}

			uint8_t segments = buf[26];
			int page_size;
			if (bytes_left < 27 + segments) {
				if (eof)
					break;
				continue; /* refill */
			}
			uint8_t *seg_table = buf + 27;
			int body_size = 0;
			for (int i = 0; i < segments; i++)
				body_size += seg_table[i];
			page_size = 27 + segments + body_size;
			if (bytes_left < page_size) {
				if (eof)
					break;
				continue; /* refill */
			}

			page_count++;
			uint8_t *body = seg_table + segments;

			/* First two pages are OpusHead + OpusTags — no audio. */
			if (page_count > 2) {
				uint8_t *pkt = body;
				int pkt_len = 0;
				for (int i = 0; i < segments; i++) {
					pkt_len += seg_table[i];
					if (seg_table[i] < 255) {
						if (pkt_len > 0) {
							int decoded =
								opus_decode(opus_dec, pkt, pkt_len,
									    pcm_buf, 5760, 0);
							if (decoded > 0)
								total_samples += publish_pcm(
									ring, &pacer, pcm_buf,
									decoded, opus_rate,
									ao_rate);
						}
						pkt += pkt_len;
						pkt_len = 0;
					}
				}
				/* Trailing packet (seg==255 continuation that
				 * ends at page boundary — rare in practice for
				 * opus radio streams). */
				if (pkt_len > 0) {
					int decoded = opus_decode(opus_dec, pkt, pkt_len, pcm_buf,
								  5760, 0);
					if (decoded > 0)
						total_samples +=
							publish_pcm(ring, &pacer, pcm_buf, decoded,
								    opus_rate, ao_rate);
				}
			}

			/* Consume this page from the buffer. */
			memmove(buf, buf + page_size, (size_t)(bytes_left - page_size));
			bytes_left -= page_size;
		}

		free(buf);
		opus_decoder_destroy(opus_dec);
	}
#endif
	else {
		fprintf(stderr, "rac: unsupported format (compile with MP3/AAC/OPUS support)\n");
		ret = 1;
	}

done:
	rad_drain_or_sleep();
	rss_ring_destroy(ring);
	if (!is_stdin)
		fclose(in);
	double duration = (double)total_samples / ao_rate;
	fprintf(stderr, "rac: played %.1fs, %llu samples\n", duration,
		(unsigned long long)total_samples);
	return ret;
}

/* ── Beep: synthesize a sine tone, no file needed ── */

int cmd_beep(int freq_hz, int duration_ms, int sample_rate)
{
	if (freq_hz < 20 || freq_hz > sample_rate / 2) {
		fprintf(stderr, "rac: frequency must be 20..%d Hz at %d Hz output\n",
			sample_rate / 2, sample_rate);
		return 1;
	}
	if (duration_ms < 10 || duration_ms > 30000) {
		fprintf(stderr, "rac: duration must be 10..30000 ms\n");
		return 1;
	}

	fprintf(stderr, "rac: beep %d Hz, %d ms, %d Hz output\n", freq_hz, duration_ms,
		sample_rate);

	/* Same prologue as playback: flush stale hardware audio, own the
	 * speaker ring, give the AO thread a moment to attach. */
	{
		char resp[256];
		rss_ctrl_cmd(RSS_RUN_DIR "/rad.sock", "ao-flush", resp, sizeof(resp), 500);
	}
	rss_ring_t *ring = rss_ring_create("speaker", 16, 64 * 1024);
	if (!ring) {
		fprintf(stderr, "rac: failed to create speaker ring\n");
		return 1;
	}
	int ao_rate = rac_ao_rate();
	rss_ring_set_stream_info(ring, 0x11, 0, 0, 0, ao_rate, 1, 0, 0);
	for (int i = 0; i < 40 && g_running; i++) {
		if (rss_ring_reader_count(ring) > 0)
			break;
		usleep(5000);
	}

	int total = (int)((int64_t)sample_rate * duration_ms / 1000);
	/* Raised-cosine ramps kill the on/off clicks; 5ms, or a quarter of a
	 * very short beep. */
	int ramp = sample_rate * 5 / 1000;
	if (ramp > total / 4)
		ramp = total / 4;

	rac_pacer_t pacer;
	pacer_init(&pacer, ao_rate);

	int chunk = sample_rate / 50; /* 20ms */
	int16_t *buf = malloc((size_t)chunk * sizeof(int16_t));
	if (!buf) {
		rss_ring_destroy(ring);
		return 1;
	}

	const double step = 2.0 * M_PI * freq_hz / sample_rate;
	double phase = 0.0;
	uint64_t total_samples = 0;
	int done_samples = 0;
	while (done_samples < total && g_running) {
		int n = total - done_samples < chunk ? total - done_samples : chunk;
		for (int i = 0; i < n; i++) {
			int idx = done_samples + i;
			double amp = 0.35;
			if (idx < ramp)
				amp *= 0.5 * (1.0 - cos(M_PI * idx / ramp));
			else if (idx >= total - ramp)
				amp *= 0.5 * (1.0 - cos(M_PI * (total - 1 - idx) / ramp));
			buf[i] = (int16_t)(32767.0 * amp * sin(phase));
			phase += step;
		}
		total_samples += (uint64_t)publish_pcm(ring, &pacer, buf, n, sample_rate, ao_rate);
		done_samples += n;
	}
	free(buf);

	rad_drain_or_sleep();
	rss_ring_destroy(ring);
	fprintf(stderr, "rac: beeped %.1fs, %llu samples\n", (double)total_samples / ao_rate,
		(unsigned long long)total_samples);
	return 0;
}
