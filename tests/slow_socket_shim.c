/*
 * slow_socket_shim.c -- LD_PRELOAD: a camera that encrypts slowly
 *
 * What a socket takes from write() costs time at SLOW_SOCKET_KBPS (KB/s,
 * shared by every thread of the process, as one CPU is), however fast the
 * network is. This host encrypts hundreds of times faster than a camera and
 * would hide what waits for it. Other fds are untouched.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static double next_free; /* when the "CPU" is idle again, seconds */

static void charge(size_t len)
{
	const char *e = getenv("SLOW_SOCKET_KBPS");
	double kbps = e ? atof(e) : 0;
	struct timespec ts;

	if (kbps <= 0)
		return;
	pthread_mutex_lock(&lock);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	double t = (double)ts.tv_sec + ts.tv_nsec / 1e9;
	if (next_free < t)
		next_free = t;
	next_free += (double)len / (kbps * 1024.0);
	double wait = next_free - t;
	pthread_mutex_unlock(&lock);
	usleep((useconds_t)(wait * 1e6));
}

ssize_t write(int fd, const void *buf, size_t len)
{
	static ssize_t (*real)(int, const void *, size_t);
	struct stat st;

	if (!real)
		real = (ssize_t(*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
	ssize_t n = real(fd, buf, len);
	int err = errno;
	if (n > 0 && fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode))
		charge((size_t)n);
	errno = err;
	return n;
}
