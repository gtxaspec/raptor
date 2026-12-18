/*
 * rmr_probe.c -- what a recording on the card says about itself
 */

#include "rmr_probe.h"

#include <rss_sei.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MOOV_MAX  (1024 * 1024) /* rmr's is a few KB, up to ~32 KB with the GPS index */
#define MOOF_MAX  (256 * 1024)	/* 2048 samples per track: under 48 KB */
#define BOXES_MAX (1u << 20)
#define SPAN_MAX  (7 * 86400) /* seconds: a longer media time is nonsense */
#define SEI_READ  64	      /* a timecode SEI sample starts with 37 bytes of it */

/* 2000-01-01 and 2100-01-01: a capture time outside is a clock never set */
#define UTC_MIN_US 946684800000000ULL
#define UTC_MAX_US 4102444800000000ULL

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t be64(const uint8_t *p)
{
	return (uint64_t)be32(p) << 32 | be32(p + 4);
}

/* The next child box of buf at *pos: its type and payload */
static bool next_box(const uint8_t *buf, uint32_t len, uint32_t *pos, const uint8_t **type,
		     const uint8_t **body, uint32_t *body_len)
{
	if (len - *pos < 8)
		return false;
	uint32_t size = be32(buf + *pos);
	if (size < 8 || size > len - *pos)
		return false;
	*type = buf + *pos + 4;
	*body = buf + *pos + 8;
	*body_len = size - 8;
	*pos += size;
	return true;
}

static bool find_box(const uint8_t *buf, uint32_t len, const char *name, const uint8_t **body,
		     uint32_t *body_len)
{
	uint32_t pos = 0;
	const uint8_t *type;
	while (next_box(buf, len, &pos, &type, body, body_len))
		if (!memcmp(type, name, 4))
			return true;
	return false;
}

typedef struct {
	uint32_t track_id, timescale;
	int codec; /* RSS_SEI_CODEC_*, or -1 */
} video_t;

static bool parse_moov(const uint8_t *buf, uint32_t len, video_t *v)
{
	uint32_t pos = 0, blen, n, mlen;
	const uint8_t *type, *body, *tkhd, *mdia, *mdhd, *hdlr, *minf, *stbl, *stsd;

	while (next_box(buf, len, &pos, &type, &body, &blen)) {
		if (memcmp(type, "trak", 4))
			continue;
		if (!find_box(body, blen, "mdia", &mdia, &mlen) ||
		    !find_box(mdia, mlen, "hdlr", &hdlr, &n) || n < 12 ||
		    memcmp(hdlr + 8, "vide", 4))
			continue;
		if (!find_box(body, blen, "tkhd", &tkhd, &n) || n < 24)
			continue;
		v->track_id = be32(tkhd + (tkhd[0] == 1 ? 20 : 12));
		if (!find_box(mdia, mlen, "mdhd", &mdhd, &n) || n < 24)
			continue;
		v->timescale = be32(mdhd + (mdhd[0] == 1 ? 20 : 12));
		if (!v->timescale)
			continue;
		v->codec = -1;
		if (find_box(mdia, mlen, "minf", &minf, &n) &&
		    find_box(minf, n, "stbl", &stbl, &n) && find_box(stbl, n, "stsd", &stsd, &n) &&
		    n >= 16) {
			if (!memcmp(stsd + 12, "avc1", 4))
				v->codec = RSS_SEI_CODEC_H264;
			else if (!memcmp(stsd + 12, "hev1", 4) || !memcmp(stsd + 12, "hvc1", 4))
				v->codec = RSS_SEI_CODEC_H265;
		}
		return true;
	}
	return false;
}

typedef struct {
	uint64_t base, end; /* media time, timescale units */
	uint64_t first_off; /* first sample, from the moof's start */
	uint64_t last_off;  /* last sample */
	uint32_t first_size, last_size;
	bool has_data;
} frag_t;

/* The video track's traf in a moof */
static bool parse_moof(const uint8_t *buf, uint32_t len, const video_t *v, frag_t *f)
{
	uint32_t pos = 0, blen;
	const uint8_t *type, *body;

	while (next_box(buf, len, &pos, &type, &body, &blen)) {
		if (memcmp(type, "traf", 4))
			continue;
		const uint8_t *tfhd, *tfdt, *trun;
		uint32_t n, nt;
		if (!find_box(body, blen, "tfhd", &tfhd, &n) || n < 8 ||
		    be32(tfhd + 4) != v->track_id)
			continue;
		uint32_t hflags = be32(tfhd) & 0xffffff, at = 8;
		uint32_t def_dur = 0, def_size = 0;
		if (hflags & 0x1)
			at += 8;
		if (hflags & 0x2)
			at += 4;
		if ((hflags & 0x8) && at + 4 <= n) {
			def_dur = be32(tfhd + at);
			at += 4;
		}
		if ((hflags & 0x10) && at + 4 <= n)
			def_size = be32(tfhd + at);

		if (!find_box(body, blen, "tfdt", &tfdt, &n) || n < 8 || (tfdt[0] == 1 && n < 12))
			return false;
		f->base = tfdt[0] == 1 ? be64(tfdt + 4) : be32(tfdt + 4);
		if (f->base > UINT64_MAX / 2)
			return false;

		if (!find_box(body, blen, "trun", &trun, &nt) || nt < 8)
			return false;
		uint32_t flags = be32(trun) & 0xffffff;
		uint32_t count = be32(trun + 4);
		at = 8;
		uint64_t data_off = 0;
		if (flags & 0x1) {
			if (at + 4 > nt)
				return false;
			data_off = be32(trun + at);
			at += 4;
		}
		if (flags & 0x4)
			at += 4;
		uint32_t rec = 4 * (!!(flags & 0x100) + !!(flags & 0x200) + !!(flags & 0x400) +
				    !!(flags & 0x800));
		if (at > nt || !count || count > 65536 || (rec && count > (nt - at) / rec))
			return false;
		uint64_t dur = 0, off = 0;
		uint32_t size = def_size;
		for (uint32_t i = 0; i < count; i++) {
			const uint8_t *p = trun + at + (size_t)i * rec;
			uint32_t d = def_dur;
			off += i ? size : 0;
			size = def_size;
			if (flags & 0x100) {
				d = be32(p);
				p += 4;
			}
			if (flags & 0x200)
				size = be32(p);
			dur += d;
			if (i == 0)
				f->first_size = size;
		}
		f->end = f->base + dur;
		f->first_off = data_off;
		f->last_off = data_off + off;
		f->last_size = size;
		f->has_data = (flags & 0x1) != 0;
		return true;
	}
	return false;
}

/* Up to len bytes at off: the count read, or -errno */
static ssize_t read_at(int fd, void *buf, size_t len, uint64_t off)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = pread(fd, (uint8_t *)buf + got, len - got, (off_t)(off + got));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	return (ssize_t)got;
}

/* The capture time a sample's leading SEI holds, or 0 */
static int64_t sample_utc(int fd, uint64_t off, uint32_t size, uint64_t file_size, int codec)
{
	uint8_t b[SEI_READ];
	if (codec < 0 || size < 8 || off >= file_size)
		return 0;
	ssize_t n = read_at(fd, b, size < sizeof(b) ? size : sizeof(b), off);
	if (n < 8)
		return 0;
	uint32_t nal = be32(b);
	uint64_t utc;
	if (nal > (uint32_t)n - 4 || rss_sei_parse_timestamp(b + 4, nal, codec, &utc, NULL) != 0 ||
	    utc < UTC_MIN_US || utc > UTC_MAX_US)
		return 0;
	return (int64_t)utc;
}

/* A whole box body, on the heap */
static uint8_t *load(int fd, uint64_t off, uint32_t len, int *err)
{
	uint8_t *p = malloc(len ? len : 1);
	if (!p) {
		*err = -ENOMEM;
		return NULL;
	}
	ssize_t n = read_at(fd, p, len, off);
	if (n != (ssize_t)len) {
		*err = n < 0 ? (int)n : -EIO;
		free(p);
		return NULL;
	}
	return p;
}

static int probe_fd(int fd, uint64_t file_size, rmr_probe_t *out, bool (*stop)(void *), void *ctx)
{
	video_t video = {0};
	frag_t pend = {0}, last = {0};
	bool have_video = false, have_pend = false;
	uint64_t pos = 0, pend_pos = 0, last_pos = 0, base = 0, end = 0;
	uint32_t boxes = 0;
	int err = 0;

	while (pos < file_size) {
		uint8_t h[16];
		if (stop && (boxes & 31) == 0 && stop(ctx))
			return -ECANCELED;
		if (++boxes > BOXES_MAX)
			break;
		ssize_t n = read_at(fd, h, sizeof(h), pos);
		if (n < 0)
			return (int)n;
		if (n < 8) {
			out->truncated = true;
			break;
		}
		uint64_t size = be32(h), head = 8;
		if (size == 1 && n == 16) {
			size = be64(h + 8);
			head = 16;
		}
		if (size < head || size > file_size - pos) {
			out->truncated = true;
			break;
		}
		if (pos == 0 && memcmp(h + 4, "ftyp", 4))
			return 1;
		uint64_t body = size - head;
		if (!memcmp(h + 4, "moov", 4)) {
			if (have_video || body > MOOV_MAX)
				return 1;
			uint8_t *p = load(fd, pos + head, (uint32_t)body, &err);
			if (!p)
				return err;
			have_video = parse_moov(p, (uint32_t)body, &video);
			free(p);
			if (!have_video)
				return 1;
		} else if (!memcmp(h + 4, "moof", 4)) {
			have_pend = false;
			if (!have_video)
				return 1;
			if (body <= MOOF_MAX) {
				uint8_t *p = load(fd, pos + head, (uint32_t)body, &err);
				if (!p)
					return err;
				have_pend = parse_moof(p, (uint32_t)body, &video, &pend);
				pend_pos = pos;
				free(p);
			}
		} else if (!memcmp(h + 4, "mdat", 4) && have_pend) {
			/* the fragment counts once its data is all there */
			have_pend = false;
			if (!out->fragments) {
				base = pend.base;
				if (pend.has_data)
					out->first_utc_us =
						sample_utc(fd, pend_pos + pend.first_off,
							   pend.first_size, file_size, video.codec);
			}
			if (pend.end > end)
				end = pend.end;
			last = pend;
			last_pos = pend_pos;
			out->fragments++;
		}
		pos += size;
	}

	if (!out->fragments || end < base || (end - base) / video.timescale > SPAN_MAX)
		return 1;
	uint64_t span = end - base;
	out->media_us = (int64_t)(span / video.timescale * 1000000 +
				  span % video.timescale * 1000000 / video.timescale);
	if (last.has_data)
		out->last_utc_us = sample_utc(fd, last_pos + last.last_off, last.last_size,
					      file_size, video.codec);
	return 0;
}

int rmr_probe_file(int dirfd, const char *path, rmr_probe_t *out, bool (*stop)(void *ctx),
		   void *ctx)
{
	memset(out, 0, sizeof(*out));
	struct stat st;
	/* a regular file only: no device's open runs */
	if (fstatat(dirfd, path, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return -errno;
	if (!S_ISREG(st.st_mode))
		return S_ISLNK(st.st_mode) ? -ELOOP : 1;
	int fd = openat(dirfd, path, O_RDONLY | O_NOFOLLOW | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	int r;
	if (fstat(fd, &st) != 0) {
		r = -errno;
	} else if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
		r = 1;
	} else {
		/* a header here and a header there: read-ahead only costs the card */
		posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
		r = probe_fd(fd, (uint64_t)st.st_size, out, stop, ctx);
	}
	close(fd);
	return r;
}
