/*
 * rvd_privacy.c -- Privacy that outlives rvd
 *
 * Privacy is switched at runtime and is in no config file, so it is written
 * down here for the next rvd: a restart or a crash must not show the scene.
 * RSS_PRIVACY_FILE exists while any stream is private. rad and rod look for it
 * when they start, to stay silent and to show the privacy text. It is in
 * RAM: a reboot ends privacy.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rvd.h"

/* "all", or the config sections of the private streams, one per line. "all"
 * also takes in a stream that the next rvd has and this one has not. */
void rvd_privacy_save(const rvd_state_t *st)
{
	char list[RVD_MAX_STREAMS * (sizeof(st->streams[0].cfg_sect) + 1) + 1] = "";
	bool any = false, all = true;

	for (int i = 0; i < st->stream_count; i++) {
		if (st->streams[i].is_jpeg)
			continue;
		if (st->privacy[i]) {
			any = true;
			strcat(list, st->streams[i].cfg_sect);
			strcat(list, "\n");
		} else {
			all = false;
		}
	}
	if (any && all)
		strcpy(list, "all\n");

	if (!any) {
		if (unlink(RSS_PRIVACY_FILE) != 0 && errno != ENOENT)
			RSS_WARN("%s: %s; a restart of rvd will not know that privacy is off",
				 RSS_PRIVACY_FILE, strerror(errno));
		return;
	}
	if (rss_write_file_atomic(RSS_PRIVACY_FILE, list, (int)strlen(list)) == 0)
		return;

	/* An older list may name fewer streams. An empty file hides them all, and
	 * needs no room in a run directory that is full. */
	const char *why = strerror(errno);
	int fd = open(RSS_PRIVACY_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
	if (fd >= 0)
		close(fd);
	RSS_WARN("%s: %s; a restart of rvd will %s", RSS_PRIVACY_FILE, why,
		 fd >= 0 ? "hide every stream" : "not know that privacy is on");
}

/* Was the stream private when the state was last saved? */
bool rvd_privacy_saved(const rvd_stream_t *s)
{
	if (access(RSS_PRIVACY_FILE, F_OK) != 0)
		return false;

	int size = 0;
	char *list = rss_read_file(RSS_PRIVACY_FILE, &size);
	bool on = !list || size <= 0; /* there but not readable: hide */
	char *save = NULL;

	for (char *p = list ? strtok_r(list, "\n", &save) : NULL; p && !on;
	     p = strtok_r(NULL, "\n", &save))
		on = strcmp(p, "all") == 0 || strcmp(p, s->cfg_sect) == 0;
	free(list);
	return on;
}

/* Before the streams are set up: rvd_osd_init_stream puts the cover of a
 * private stream up with it, ahead of its first frame. */
void rvd_privacy_restore(rvd_state_t *st)
{
	if (!st->osd_enabled)
		return;
	for (int i = 0; i < st->stream_count; i++) {
		if (st->streams[i].is_jpeg || !rvd_privacy_saved(&st->streams[i]))
			continue;
		st->privacy[i] = true;
		RSS_INFO("privacy stream %d ON, as before the restart", i);
	}
}

/* Once every stream is there, the extra ones too: rad is silent while the file
 * exists, so say so when no picture is hidden with it. */
void rvd_privacy_check(const rvd_state_t *st)
{
	if (access(RSS_PRIVACY_FILE, F_OK) != 0)
		return;
	for (int i = 0; i < st->stream_count; i++)
		if (!st->streams[i].is_jpeg && st->privacy[i])
			return;
	RSS_WARN("privacy was on, but %s: no picture is hidden, and the microphone stays muted "
		 "until \"privacy off\" (%s)",
		 st->osd_enabled ? "for no stream that runs now" : "[osd] is off",
		 RSS_PRIVACY_FILE);
}
