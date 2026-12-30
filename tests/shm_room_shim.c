/*
 * shm_room_shim.c -- LD_PRELOAD: a /dev/shm that is nearly full
 *
 * The file SHM_ROOM_FILE holds two numbers, read at each call: the free KB
 * that statvfs() gives for /dev/shm, and the seconds that the monotonic clock
 * is ahead, for what rod does after a time. Other file systems and clocks, and
 * a missing file, are untouched.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* System calls only: a sanitizer reads the clock before its open() and read()
 * work, and from within malloc() */
static int read_file(unsigned long *kb, long *ahead)
{
	const char *file = getenv("SHM_ROOM_FILE");
	int fd = file ? (int)syscall(SYS_openat, AT_FDCWD, file, O_RDONLY) : -1;
	unsigned long num[2] = {0, 0};
	char buf[64];
	long n;
	int k = 0;

	if (fd < 0)
		return 0;
	n = syscall(SYS_read, fd, buf, sizeof(buf));
	syscall(SYS_close, fd);
	for (long i = 0; i < n; i++) {
		if (buf[i] >= '0' && buf[i] <= '9')
			num[k] = num[k] * 10 + (unsigned long)(buf[i] - '0');
		else if (++k > 1)
			break;
	}
	*kb = num[0];
	*ahead = (long)num[1];
	return n > 0;
}

int statvfs(const char *path, struct statvfs *fs)
{
	int (*real)(const char *, struct statvfs *) =
		(int (*)(const char *, struct statvfs *))dlsym(RTLD_NEXT, "statvfs");
	int ret = real(path, fs);
	unsigned long kb;
	long ahead;

	if (ret == 0 && strcmp(path, "/dev/shm") == 0 && read_file(&kb, &ahead))
		fs->f_bavail = fs->f_bfree = kb * 1024 / fs->f_frsize;
	return ret;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
	int ret = (int)syscall(SYS_clock_gettime, id, ts);
	unsigned long kb;
	long ahead;

	if (ret == 0 && id == CLOCK_MONOTONIC && read_file(&kb, &ahead))
		ts->tv_sec += ahead;
	return ret;
}
