/*
 * rod_release.c -- give back the memory of an overlay that shows nothing
 */

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <rss_common.h>

#include "rod_release.h"

static uint64_t held(const struct stat *sb)
{
	return (uint64_t)sb->st_blocks * 512;
}

static uint64_t whole_pages(uint64_t size)
{
	uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);

	return (size + page - 1) / page * page;
}

/* What the others have still to take. The rings are created empty and take their
 * memory as they are written; the detection overlays look for room themselves. */
static uint64_t owed(void)
{
	uint64_t sum = 0;
	struct dirent *ent;
	struct stat sb;
	DIR *dir = opendir(RSS_SHM_DIR);

	if (!dir)
		return 0;
	while ((ent = readdir(dir))) {
		size_t len = strlen(ent->d_name);
		if (len > 7 && strcmp(ent->d_name + len - 7, "_detect") == 0)
			continue;
		if (fstatat(dirfd(dir), ent->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISREG(sb.st_mode))
			continue;
		uint64_t whole = whole_pages((uint64_t)sb.st_size);
		if (whole > held(&sb))
			sum += whole - held(&sb);
	}
	closedir(dir);
	return sum;
}

/* Taking memory until there is none left would leave none to the others meanwhile,
 * and a write of theirs would be a SIGBUS. So look first. */
static bool has_room(uint64_t size, uint64_t has)
{
	uint64_t others = owed(); /* first: a page written now counts twice */
	struct statvfs fs;

	if (statvfs(RSS_SHM_DIR, &fs) != 0 || fs.f_blocks == 0)
		return true; /* a ramfs has no limit */
	return (uint64_t)fs.f_bavail * fs.f_frsize + has >= whole_pages(size) + others;
}

/* The two pictures are the end of the file, and its last page is theirs */
static bool pictures_fallocate(rss_osd_shm_t *shm, uint32_t width, uint32_t height, int mode)
{
	struct stat sb;
	off_t size = (off_t)width * height * 4 * 2;
	int fd = rss_osd_get_fd(shm);

	if (fd < 0 || fstat(fd, &sb) < 0 || sb.st_size < size)
		return false;
	if (!(mode & FALLOC_FL_PUNCH_HOLE) && !has_room((uint64_t)sb.st_size, held(&sb)))
		return false;
	off_t start = sb.st_size - size;
	return fallocate(fd, mode | FALLOC_FL_KEEP_SIZE, start,
			 (off_t)whole_pages((uint64_t)size)) == 0;
}

bool rod_release_pictures(rss_osd_shm_t *shm, uint32_t width, uint32_t height)
{
	return pictures_fallocate(shm, width, height, FALLOC_FL_PUNCH_HOLE);
}

bool rod_take_pictures(rss_osd_shm_t *shm, uint32_t width, uint32_t height)
{
	return pictures_fallocate(shm, width, height, 0);
}

bool rod_overlay_has_room(const char *name, uint32_t width, uint32_t height)
{
	/* As rss_osd_create() lays it out: a page for the header, two pictures */
	uint64_t size = 4096 + (uint64_t)width * height * 4 * 2;
	char path[96];
	struct stat old;
	uint64_t has = 0;

	snprintf(path, sizeof(path), RSS_SHM_DIR "/rss_osd_%s", name);
	/* One of another size does not count: it may be replaced while rvd holds it */
	if (stat(path, &old) == 0 && (uint64_t)old.st_size == size)
		has = held(&old);
	if (has_room(size, has))
		return true;
	unlink(path);
	return false;
}
