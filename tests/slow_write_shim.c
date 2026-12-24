/*
 * slow_write_shim.c -- LD_PRELOAD: a slow card
 *
 * Writes to regular files go at SLOW_WRITE_KBPS (KB/s, shared by every
 * thread of the process), fdatasync/fsync take SLOW_SYNC_MS and creating
 * an .mp4 takes SLOW_CREATE_MS, so rmr meets the storage an SD card is.
 * Once the file SYNC_FAIL_FLAG names exists, fdatasync/fsync of a regular
 * file fail with EIO while writes still succeed: a card pulled under the
 * page cache. While the file CREATE_FAIL_FLAG names exists, creating an
 * .mp4 fails with ENOSPC. Other fds (sockets, pipes, rings, stdout/stderr) are
 * untouched; unset variables leave that part alone.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static double next_free; /* when the "card" is idle again, seconds */

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void pace(int fd, size_t len)
{
	static double kbps = -1;
	if (kbps < 0) {
		const char *e = getenv("SLOW_WRITE_KBPS");
		kbps = e ? atof(e) : 0;
	}
	/* stdout/stderr are the daemon's log, often redirected to a file:
	 * pacing them would stall the main loop on its own log lines */
	struct stat st;
	if (kbps <= 0 || len == 0 || fd <= 2 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		return;
	pthread_mutex_lock(&lock);
	double t = now_s();
	if (next_free < t)
		next_free = t;
	next_free += (double)len / (kbps * 1024.0);
	double wait = next_free - t;
	pthread_mutex_unlock(&lock);
	if (wait > 0)
		usleep((useconds_t)(wait * 1e6));
}

static size_t iov_len(const struct iovec *iov, int cnt)
{
	size_t n = 0;
	for (int i = 0; i < cnt; i++)
		n += iov[i].iov_len;
	return n;
}

ssize_t write(int fd, const void *buf, size_t len)
{
	static ssize_t (*real)(int, const void *, size_t);
	if (!real)
		real = (ssize_t(*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
	pace(fd, len);
	return real(fd, buf, len);
}

ssize_t pwrite(int fd, const void *buf, size_t len, off_t off)
{
	static ssize_t (*real)(int, const void *, size_t, off_t);
	if (!real)
		real = (ssize_t(*)(int, const void *, size_t, off_t))dlsym(RTLD_NEXT, "pwrite");
	pace(fd, len);
	return real(fd, buf, len, off);
}

ssize_t writev(int fd, const struct iovec *iov, int cnt)
{
	static ssize_t (*real)(int, const struct iovec *, int);
	if (!real)
		real = (ssize_t(*)(int, const struct iovec *, int))dlsym(RTLD_NEXT, "writev");
	pace(fd, iov_len(iov, cnt));
	return real(fd, iov, cnt);
}

ssize_t pwritev(int fd, const struct iovec *iov, int cnt, off_t off)
{
	static ssize_t (*real)(int, const struct iovec *, int, off_t);
	if (!real)
		real = (ssize_t(*)(int, const struct iovec *, int, off_t))dlsym(RTLD_NEXT,
										"pwritev");
	pace(fd, iov_len(iov, cnt));
	return real(fd, iov, cnt, off);
}

static int create(const char *name, const char *path, int flags, mode_t mode)
{
	const char *e = getenv("SLOW_CREATE_MS");
	size_t n = strlen(path);
	if (e && (flags & O_CREAT) && n > 4 && strcmp(path + n - 4, ".mp4") == 0)
		usleep((useconds_t)atoi(e) * 1000);
	const char *flag = getenv("CREATE_FAIL_FLAG");
	if (flag && (flags & O_CREAT) && n > 4 && strcmp(path + n - 4, ".mp4") == 0 &&
	    access(flag, F_OK) == 0) {
		errno = ENOSPC;
		return -1;
	}
	int (*real)(const char *, int, ...) =
		(int (*)(const char *, int, ...))dlsym(RTLD_NEXT, name);
	return real(path, flags, mode);
}

#define CREATE_SHIM(name)                                                                          \
	int name(const char *path, int flags, ...)                                                 \
	{                                                                                          \
		mode_t mode = 0;                                                                   \
		if (flags & O_CREAT) {                                                             \
			va_list ap;                                                                \
			va_start(ap, flags);                                                       \
			mode = va_arg(ap, mode_t);                                                 \
			va_end(ap);                                                                \
		}                                                                                  \
		return create(#name, path, flags, mode);                                           \
	}
CREATE_SHIM(open)
CREATE_SHIM(open64)

static void sync_pause(void)
{
	static int ms = -1;
	if (ms < 0) {
		const char *e = getenv("SLOW_SYNC_MS");
		ms = e ? atoi(e) : 0;
	}
	if (ms > 0)
		usleep((useconds_t)ms * 1000);
}

static int sync_fails(int fd)
{
	const char *flag = getenv("SYNC_FAIL_FLAG");
	struct stat st;
	if (!flag || fd <= 2 || access(flag, F_OK) != 0 || fstat(fd, &st) != 0 ||
	    !S_ISREG(st.st_mode))
		return 0;
	errno = EIO;
	return 1;
}

int fdatasync(int fd)
{
	static int (*real)(int);
	if (!real)
		real = (int (*)(int))dlsym(RTLD_NEXT, "fdatasync");
	sync_pause();
	if (sync_fails(fd))
		return -1;
	return real(fd);
}

int fsync(int fd)
{
	static int (*real)(int);
	if (!real)
		real = (int (*)(int))dlsym(RTLD_NEXT, "fsync");
	sync_pause();
	if (sync_fails(fd))
		return -1;
	return real(fd);
}
