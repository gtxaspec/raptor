/*
 * rod_elem.c -- Element registry, font management, SHM lifecycle
 */

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "rod.h"

void sanitize_text(char *s)
{
	for (int i = 0; s[i]; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20)
			s[i] = ' ';
		if (c > 0x7E)
			s[i] = '?';
	}
}

uint32_t parse_color(const char *s)
{
	if (!s)
		return 0xFFFFFFFF;
	return (uint32_t)strtoul(s, NULL, 0);
}

/* ── Element registry ── */

rod_element_t *rod_find_element(rod_state_t *st, const char *name)
{
	for (int i = 0; i < st->elem_count; i++) {
		if (st->elements[i].active && strcmp(st->elements[i].name, name) == 0)
			return &st->elements[i];
	}
	return NULL;
}

int rod_alloc_font(rod_state_t *st, int stream_idx, int font_size)
{
	/* Reuse existing font context with same size */
	for (int i = 0; i < ROD_MAX_FONTS; i++) {
		if (st->fonts[stream_idx][i].refcount > 0 &&
		    st->fonts[stream_idx][i].size == font_size) {
			st->fonts[stream_idx][i].refcount++;
			return i;
		}
	}
	/* Allocate new slot */
	for (int i = 0; i < ROD_MAX_FONTS; i++) {
		if (st->fonts[stream_idx][i].refcount == 0) {
			if (rod_render_init(st, stream_idx, i, font_size) < 0)
				return -1;
			st->fonts[stream_idx][i].size = font_size;
			st->fonts[stream_idx][i].refcount = 1;
			return i;
		}
	}
	RSS_ERROR("font pool exhausted for stream %d", stream_idx);
	return -1;
}

void release_font(rod_state_t *st, int stream_idx, int font_idx)
{
	if (font_idx < 0 || font_idx >= ROD_MAX_FONTS)
		return;
	rod_font_t *f = &st->fonts[stream_idx][font_idx];
	if (f->refcount > 0)
		f->refcount--;
	if (f->refcount == 0)
		rod_render_deinit(st, stream_idx, font_idx);
}

int rod_add_element(rod_state_t *st, const char *name, rod_elem_type_t type, const char *tmpl,
		    const char *position, int align, int font_size, int max_chars,
		    rod_update_mode_t update_mode)
{
	if (rod_find_element(st, name))
		return -1;

	rod_element_t *e = NULL;
	for (int i = 0; i < st->elem_count; i++) {
		if (!st->elements[i].active) {
			e = &st->elements[i];
			break;
		}
	}
	if (!e) {
		if (st->elem_count >= ROD_MAX_ELEMENTS)
			return -1;
		e = &st->elements[st->elem_count++];
	}
	memset(e, 0, sizeof(*e));
	rss_strlcpy(e->name, name, sizeof(e->name));
	e->type = type;
	e->active = true;
	e->visible = true;
	if (tmpl)
		rss_strlcpy(e->tmpl, tmpl, sizeof(e->tmpl));
	if (position)
		rss_strlcpy(e->position, position, sizeof(e->position));
	e->align = align;
	e->font_size = font_size;
	e->stroke_size = -1;
	e->max_chars = max_chars > 0 ? max_chars : 20;
	if (e->max_chars > 128)
		e->max_chars = 128;
	e->update_mode = update_mode;
	for (int s = 0; s < ROD_MAX_STREAMS; s++)
		e->streams[s].font_idx = -1;

	return 0;
}

void rod_remove_element(rod_state_t *st, const char *name)
{
	for (int i = 0; i < st->elem_count; i++) {
		if (!st->elements[i].active || strcmp(st->elements[i].name, name) != 0)
			continue;

		rod_element_t *e = &st->elements[i];
		for (int s = 0; s < st->stream_count; s++) {
			if (e->streams[s].shm) {
				rss_osd_destroy(e->streams[s].shm);
				e->streams[s].shm = NULL;
			}
			release_font(st, s, e->streams[s].font_idx);
			e->streams[s].font_idx = -1;
		}
		free(e->image_data);
		free(e->image_sub_data);
		if (e->receipt.input_fd >= 0) {
			close(e->receipt.input_fd);
			e->receipt.input_fd = -1;
		}
		e->active = false;
		return;
	}
}

/* ── Element state helpers ── */

void mark_all_dirty(rod_state_t *st)
{
	for (int i = 0; i < st->elem_count; i++) {
		if (!st->elements[i].active)
			continue;
		for (int s = 0; s < st->stream_count; s++)
			st->elements[i].streams[s].needs_update = true;
	}
}

void mark_element_dirty(rod_element_t *e, int stream_count)
{
	for (int s = 0; s < stream_count; s++)
		e->streams[s].needs_update = true;
}

/* ── SHM creation ── */

static void font_region_dims(rod_font_t *f, int chars, int stroke, uint32_t *w, uint32_t *h)
{
	int adv = f->max_text_width / 24;
	if (adv < 10)
		adv = 10;
	int pad = stroke > 0 ? stroke * 2 : 0;
	*w = chars * adv + pad;
	*h = f->text_height;
}

/* How often a buffer without room is tried again, once a second: rvd looks
 * every second for old ones to let go of. */
#define SHM_RETRIES 10

/* What the rings in /dev/shm have still to take. tmpfs counts a page that was
 * never written as free, and rvd dies when its ring then finds none. A ring
 * that is new, or idle since it was made, is mostly such pages. */
static uint64_t shm_owed(const char *skip)
{
	uint64_t owed = 0, page = (uint64_t)sysconf(_SC_PAGESIZE);
	struct dirent *ent;
	struct stat sb;
	DIR *dir = opendir(RSS_SHM_DIR);

	if (!dir)
		return 0;
	while ((ent = readdir(dir))) {
		if (strncmp(ent->d_name, "rss_", 4) != 0 || strcmp(ent->d_name, skip) == 0 ||
		    fstatat(dirfd(dir), ent->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISREG(sb.st_mode))
			continue;
		uint64_t whole = ((uint64_t)sb.st_size + page - 1) / page * page;
		uint64_t held = (uint64_t)sb.st_blocks * 512;
		if (whole > held)
			owed += whole - held;
	}
	closedir(dir);
	return owed;
}

/* tmpfs gives a size it has no room for, and the first write to it is fatal. A
 * rod that was killed may have left the buffer. One of this very size is
 * reused, and needs only what it does not hold yet. One of another size is
 * replaced, and rvd keeps the memory until it has let go of the old file: no
 * room yet. Without room the old buffer goes, so that rvd does let go. */
static bool shm_has_room(const char *name, uint64_t size, uint64_t *owed)
{
	char path[96];
	struct statvfs fs;
	struct stat old;
	uint64_t held = 0;

	snprintf(path, sizeof(path), RSS_SHM_DIR "/rss_osd_%s", name);
	*owed = shm_owed(path + sizeof(RSS_SHM_DIR)); /* first: a page written now counts twice */
	if (statvfs(RSS_SHM_DIR, &fs) != 0 || fs.f_blocks == 0)
		return true;
	if (stat(path, &old) == 0 && (uint64_t)old.st_size == size)
		held = (uint64_t)old.st_blocks * 512;
	if (held >= size || (uint64_t)fs.f_bavail * fs.f_frsize >= size - held + *owed)
		return true;
	unlink(path);
	return false;
}

void create_elem_shm(rod_state_t *st, rod_element_t *e, int s)
{
	char name[64];
	snprintf(name, sizeof(name), "osd_%d_%s", s, e->name);

	uint32_t w, h;

	if (e->type == ROD_ELEM_TEXT) {
		if (e->streams[s].font_idx < 0)
			return;
		int stroke = e->stroke_size >= 0 ? e->stroke_size : st->settings.font_stroke;
		font_region_dims(&st->fonts[s][e->streams[s].font_idx], e->max_chars, stroke, &w,
				 &h);
	} else if (e->type == ROD_ELEM_IMAGE) {
		if (s == 0) {
			w = e->image_w;
			h = e->image_h;
		} else {
			w = e->image_sub_w > 0 ? e->image_sub_w : e->image_w;
			h = e->image_sub_h > 0 ? e->image_sub_h : e->image_h;
		}
		if (w == 0 || h == 0)
			return;
	} else if (e->type == ROD_ELEM_RECEIPT) {
		if (e->streams[s].font_idx < 0)
			return;
		rod_font_t *f = &st->fonts[s][e->streams[s].font_idx];
		int adv = f->max_text_width / 24;
		if (adv < 10)
			adv = 10;
		int max_ll = e->receipt.max_line_len > 0 ? e->receipt.max_line_len : 80;
		w = max_ll * adv;
		int max_ln = e->receipt.max_lines > 0 ? e->receipt.max_lines : 20;
		h = max_ln * f->text_height;
	} else if (e->type == ROD_ELEM_OVERLAY) {
		w = st->stream_w[s];
		h = st->stream_h[s];
	} else {
		return;
	}

	/*
	 * Text and receipt sizes are a character count times the font metrics,
	 * and neither count knows the frame size, so the sizes above are
	 * unbounded. Clip: text that runs off the region is visible, a region
	 * larger than the canvas is not.
	 */
	if (st->stream_w[s] > 0 && w > (uint32_t)st->stream_w[s])
		w = (uint32_t)st->stream_w[s];
	if (st->stream_h[s] > 0 && h > (uint32_t)st->stream_h[s])
		h = (uint32_t)st->stream_h[s];

	w = (w + 1) & ~1u;
	h = (h + 1) & ~1u;

	uint64_t size = 2ull * w * h * 4 + 4096; /* as rss_osd_create() makes it */
	uint64_t owed;
	if (!shm_has_room(name, size, &owed)) {
		e->streams[s].width = w; /* for the OSD pool's size */
		e->streams[s].height = h;
		if (!e->streams[s].retries) {
			RSS_WARN("no room in " RSS_SHM_DIR " for %s: %llu bytes, %llu are kept "
				 "for the rings",
				 name, (unsigned long long)size, (unsigned long long)owed);
			e->streams[s].retries = SHM_RETRIES;
		}
		return;
	}
	e->streams[s].retries = 0;

	rss_osd_shm_t *shm = rss_osd_create(name, w, h);
	if (!shm) {
		RSS_WARN("failed to create OSD SHM: %s", name);
		return;
	}

	e->streams[s].shm = shm;
	e->streams[s].width = w;
	e->streams[s].height = h;
	e->streams[s].needs_update = true;
	e->receipt.dirty = true; /* a receipt draws on a change only */

	RSS_INFO("osd shm %s: %ux%u", name, w, h);
}

void create_all_shms(rod_state_t *st)
{
	for (int i = 0; i < st->elem_count; i++) {
		rod_element_t *e = &st->elements[i];
		if (!e->active)
			continue;

		for (int s = 0; s < st->stream_count; s++) {
			if (e->sub_streams_only && s == 0)
				continue;
			/* An overlay is a whole frame, here and again as rvd's
			 * region: a hidden one has none until it is shown. A rod
			 * that was killed may have left one. */
			if (e->on_show) {
				char path[96];
				snprintf(path, sizeof(path), RSS_SHM_DIR "/rss_osd_osd_%d_%s", s,
					 e->name);
				unlink(path);
				continue;
			}
			create_elem_shm(st, e, s);
		}
	}
}

/* Room comes back when rvd lets go of the buffers of a rod that was killed */
void retry_elem_shms(rod_state_t *st)
{
	for (int i = 0; i < st->elem_count; i++) {
		rod_element_t *e = &st->elements[i];
		if (!e->active)
			continue;
		for (int s = 0; s < st->stream_count; s++) {
			rod_elem_stream_t *es = &e->streams[s];
			if (!es->retries)
				continue;
			create_elem_shm(st, e, s);
			if (es->retries && --es->retries == 0) {
				RSS_WARN("still no room for osd_%d_%s: left out", s, e->name);
				if (e->type == ROD_ELEM_OVERLAY)
					e->on_show = true;
			}
		}
	}
}
