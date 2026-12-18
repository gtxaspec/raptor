/*
 * rmr_io.c -- recording file I/O on a writer thread
 */

#include "rmr_io.h"

#include <rss_common.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

/* Queued operations: every frame, packet, box and record is one, about 100
 * a second, so the count follows the buffer size (power of 2). */
#define IO_OPS_MIN    1024
#define IO_OPS_PER_MB 128
#define IO_ERR_FDS    8	 /* files tracked for errors at once */
#define IO_WATCH_FDS  8	 /* open files reporting to a watch at once */
#define SYNC_Q	      32 /* syncs and closes handed to the sync thread (power of 2) */

#define IO_DIRECT_FDS 8		   /* files in direct mode at once */
#define DIRECT_ALIGN  4096	   /* offset, length and address of a direct write */
#define DIRECT_STAGE  (512 * 1024) /* staged before one direct write (multiple of the above) */

enum { OP_WRITE, OP_PWRITE, OP_SYNC, OP_CLOSE, OP_DIRECT };

typedef struct {
	int fd;
	int kind;
	uint32_t len;
	uint64_t off;
	rmr_io_watch_t *w; /* a sync or close: where its outcome goes */
	uint32_t num;	   /* and its number there */
} io_op_t;

struct rmr_io {
	pthread_t tid;
	pthread_mutex_t lock;
	pthread_cond_t not_empty;
	pthread_cond_t not_full;
	pthread_cond_t idle;
	bool stop;
	bool busy; /* an operation is running outside the lock */

	io_op_t *ops;
	uint32_t nops;
	uint32_t op_rd, op_wr; /* monotonic */

	uint8_t *buf;
	uint32_t size;
	uint64_t rd, wr; /* monotonic byte positions */
	uint32_t peak;

	struct {
		int fd;
		int err;
	} errs[IO_ERR_FDS];

	/* Open files whose syncs and closes report to a watch; a file leaves
	 * when its close is queued, which carries the watch from there */
	struct {
		int fd; /* -1 free */
		rmr_io_watch_t *w;
	} watch[IO_WATCH_FDS];

	/* Files written with O_DIRECT, owned by the writer thread: bytes
	 * gather in an aligned stage and go out in whole blocks, so the
	 * card is fed by DMA and the page cache never holds the recording */
	struct direct {
		int fd; /* -1 free */
		int flags;
		bool on; /* false: the filesystem refused, plain pwrite */
		uint8_t *stage;
		uint64_t off; /* file offset of stage[0] */
		uint32_t fill;
		bool clean; /* the staged partial block is already in the file */
	} dio[IO_DIRECT_FDS];
	int dio_n;  /* direct-mode files open (atomic: read for status) */
	bool dirty; /* staged bytes not yet in their file; under the lock */

	/* fdatasync and close-time fsync take 200-500 ms on an SD card: they
	 * run here, so the writer keeps writing meanwhile. In queue order,
	 * on one thread, so a file is closed only after its earlier syncs. */
	pthread_t sync_tid;
	pthread_cond_t sync_wake;
	pthread_cond_t sync_room;
	struct {
		int fd;
		int kind;
		rmr_io_watch_t *w;
		uint32_t num;
	} sq[SYNC_Q];
	uint32_t sq_rd, sq_wr; /* monotonic */
	bool sync_busy;
	bool sync_stop;
};

static int err_get(rmr_io_t *io, int fd)
{
	for (int i = 0; i < IO_ERR_FDS; i++)
		if (io->errs[i].err && io->errs[i].fd == fd)
			return io->errs[i].err;
	return 0;
}

static void err_set(rmr_io_t *io, int fd, int err)
{
	if (err_get(io, fd))
		return;
	for (int i = 0; i < IO_ERR_FDS; i++) {
		if (!io->errs[i].err) {
			io->errs[i].fd = fd;
			io->errs[i].err = err;
			return;
		}
	}
	io->errs[0].fd = fd; /* more failing files than slots: keep the newest */
	io->errs[0].err = err;
}

static void err_clear(rmr_io_t *io, int fd)
{
	for (int i = 0; i < IO_ERR_FDS; i++)
		if (io->errs[i].fd == fd)
			io->errs[i].err = 0;
}

/* Called with the lock held: the io threads and the queueing thread
 * both record, and a later number never yields to an earlier one */
static void watch_note(rmr_io_watch_t *w, uint32_t num, bool bad)
{
	if (!w)
		return;
	_Atomic uint32_t *at = bad ? &w->failed : &w->clean;
	if (num > atomic_load(at))
		atomic_store(at, num);
}

static int watch_slot(const rmr_io_t *io, int fd)
{
	for (int i = 0; i < IO_WATCH_FDS; i++)
		if (io->watch[i].fd == fd)
			return i;
	return -1;
}

static int write_all(int fd, struct iovec *iov, int cnt, uint64_t off, bool positional)
{
	while (cnt > 0) {
		ssize_t n = positional ? pwritev(fd, iov, cnt, (off_t)off) : writev(fd, iov, cnt);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (n == 0)
			return EIO;
		off += (uint64_t)n;
		while (cnt > 0 && (size_t)n >= iov->iov_len) {
			n -= (ssize_t)iov->iov_len;
			iov++;
			cnt--;
		}
		if (cnt > 0) {
			iov->iov_base = (uint8_t *)iov->iov_base + n;
			iov->iov_len -= (size_t)n;
		}
	}
	return 0;
}

static int pwrite_buf(int fd, const void *buf, uint32_t len, uint64_t off)
{
	struct iovec iov = {(void *)buf, len};
	return write_all(fd, &iov, 1, off, true);
}

static struct direct *dio_find(rmr_io_t *io, int fd)
{
	for (int i = 0; i < IO_DIRECT_FDS; i++)
		if (io->dio[i].fd == fd)
			return &io->dio[i];
	return NULL;
}

static void dio_start(rmr_io_t *io, int fd)
{
	if (dio_find(io, fd))
		return;
	struct direct *d = dio_find(io, -1);
	int fl = fcntl(fd, F_GETFL);
	if (!d || fl < 0 || (fl & O_APPEND) || fcntl(fd, F_SETFL, fl | O_DIRECT) < 0)
		return;
	void *stage = NULL;
	if (posix_memalign(&stage, DIRECT_ALIGN, DIRECT_STAGE) != 0) {
		fcntl(fd, F_SETFL, fl);
		return;
	}
	*d = (struct direct){.fd = fd, .flags = fl, .on = true, .stage = stage};
	__atomic_add_fetch(&io->dio_n, 1, __ATOMIC_RELAXED);
}

static void dio_end(rmr_io_t *io, struct direct *d)
{
	free(d->stage);
	d->stage = NULL;
	d->fd = -1;
	__atomic_sub_fetch(&io->dio_n, 1, __ATOMIC_RELAXED);
}

/* The filesystem takes no direct writes (FAT, some FUSE): go on buffered */
static void dio_fallback(struct direct *d)
{
	fcntl(d->fd, F_SETFL, d->flags);
	d->on = false;
}

/* Writes the whole blocks in the stage */
static int dio_flush_blocks(struct direct *d)
{
	uint32_t n = d->fill & ~(uint32_t)(DIRECT_ALIGN - 1);
	if (!n)
		return 0;
	int err = pwrite_buf(d->fd, d->stage, n, d->off);
	if (err == EINVAL) {
		dio_fallback(d);
		err = pwrite_buf(d->fd, d->stage, n, d->off);
	}
	if (err)
		return err;
	d->off += n;
	d->fill -= n;
	memmove(d->stage, d->stage + n, d->fill);
	return 0;
}

/* Staged bytes of a file that went buffered */
static int dio_drain_plain(struct direct *d)
{
	int err = d->fill ? pwrite_buf(d->fd, d->stage, d->fill, d->off) : 0;
	d->off += err ? 0 : d->fill;
	d->fill = err ? d->fill : 0;
	return err;
}

/* Also puts the last partial block in the file, through the page cache.
 * It stays staged: the next direct write rewrites that block whole. */
static int dio_flush_all(struct direct *d)
{
	int err = dio_flush_blocks(d);
	if (err)
		return err;
	if (!d->on)
		return dio_drain_plain(d);
	if (!d->fill || d->clean)
		return 0;
	fcntl(d->fd, F_SETFL, d->flags);
	err = pwrite_buf(d->fd, d->stage, d->fill, d->off);
	fcntl(d->fd, F_SETFL, d->flags | O_DIRECT);
	d->clean = !err;
	return err;
}

static int dio_append(struct direct *d, const uint8_t *p, uint32_t n)
{
	while (n) {
		if (!d->on) {
			int err = pwrite_buf(d->fd, p, n, d->off);
			d->off += err ? 0 : n;
			return err;
		}
		uint32_t c = DIRECT_STAGE - d->fill < n ? DIRECT_STAGE - d->fill : n;
		d->clean = false;
		memcpy(d->stage + d->fill, p, c);
		d->fill += c;
		p += c;
		n -= c;
		if (d->fill == DIRECT_STAGE) {
			int err = dio_flush_blocks(d);
			if (!err && !d->on)
				err = dio_drain_plain(d);
			if (err)
				return err;
		}
	}
	return 0;
}

static int dio_patch(struct direct *d, struct iovec *iov, int cnt, uint64_t off)
{
	int err = dio_flush_all(d);
	if (err)
		return err;
	if (d->on)
		fcntl(d->fd, F_SETFL, d->flags);
	/* a patch inside the staged block must not be overwritten by it */
	uint64_t at = off;
	for (int i = 0; i < cnt; i++) {
		uint64_t b = iov[i].iov_len;
		if (d->on && at < d->off + d->fill && at + b > d->off) {
			uint64_t from = at > d->off ? at : d->off;
			uint64_t to = at + b < d->off + d->fill ? at + b : d->off + d->fill;
			memcpy(d->stage + (from - d->off), (uint8_t *)iov[i].iov_base + (from - at),
			       (size_t)(to - from));
		}
		at += b;
	}
	err = write_all(d->fd, iov, cnt, off, true);
	if (d->on)
		fcntl(d->fd, F_SETFL, d->flags | O_DIRECT);
	return err;
}

/* Called with the lock held */
static void hand_to_sync(rmr_io_t *io, const io_op_t *op)
{
	/* the entry at sq_rd is running while sync_busy: its flush may have
	 * started before the writes this sync covers */
	if (op->kind == OP_SYNC)
		for (uint32_t i = io->sq_rd + io->sync_busy; i != io->sq_wr; i++)
			if (io->sq[i & (SYNC_Q - 1)].fd == op->fd) {
				/* not started yet: it covers this one too, and
				 * its outcome is this one's */
				if (op->w) {
					io->sq[i & (SYNC_Q - 1)].w = op->w;
					io->sq[i & (SYNC_Q - 1)].num = op->num;
				}
				return;
			}
	while (io->sq_wr - io->sq_rd == SYNC_Q)
		pthread_cond_wait(&io->sync_room, &io->lock);
	io->sq[io->sq_wr & (SYNC_Q - 1)].fd = op->fd;
	io->sq[io->sq_wr & (SYNC_Q - 1)].kind = op->kind;
	io->sq[io->sq_wr & (SYNC_Q - 1)].w = op->w;
	io->sq[io->sq_wr & (SYNC_Q - 1)].num = op->num;
	io->sq_wr++;
	pthread_cond_signal(&io->sync_wake);
}

static bool all_idle(const rmr_io_t *io)
{
	return io->op_rd == io->op_wr && !io->busy && io->sq_rd == io->sq_wr && !io->sync_busy &&
	       !io->dirty;
}

/* Writer thread, lock held */
static void dio_recount(rmr_io_t *io)
{
	io->dirty = false;
	for (int i = 0; i < IO_DIRECT_FDS; i++) {
		const struct direct *d = &io->dio[i];
		io->dirty |= d->fd >= 0 && d->fill > 0 && !d->clean && !err_get(io, d->fd);
	}
}

static void *syncer(void *arg)
{
	rmr_io_t *io = arg;

	pthread_mutex_lock(&io->lock);
	for (;;) {
		while (io->sq_rd == io->sq_wr && !io->sync_stop)
			pthread_cond_wait(&io->sync_wake, &io->lock);
		if (io->sq_rd == io->sq_wr)
			break;
		int fd = io->sq[io->sq_rd & (SYNC_Q - 1)].fd;
		int kind = io->sq[io->sq_rd & (SYNC_Q - 1)].kind;
		rmr_io_watch_t *w = io->sq[io->sq_rd & (SYNC_Q - 1)].w;
		uint32_t num = io->sq[io->sq_rd & (SYNC_Q - 1)].num;
		bool failed = err_get(io, fd) != 0;
		bool close_failed = false;
		io->sync_busy = true;
		pthread_mutex_unlock(&io->lock);

		int err = 0;
		if (kind == OP_SYNC) {
			if (!failed && fdatasync(fd) < 0)
				err = errno;
		} else {
			/* The file's last chance to reach the card (a crash clip's
			 * included): nobody is left to fail, so say so */
			if (!failed && fsync(fd) < 0) {
				RSS_WARN("recording fd %d: fsync at close failed: %s", fd,
					 strerror(errno));
				close_failed = true;
			}
			/* before close frees the number for the next open */
			pthread_mutex_lock(&io->lock);
			err_clear(io, fd);
			pthread_mutex_unlock(&io->lock);
			close(fd);
			if (w && w->closed)
				w->closed(w, num, !failed && !close_failed);
		}

		pthread_mutex_lock(&io->lock);
		io->sync_busy = false;
		if (err)
			err_set(io, fd, err);
		watch_note(w, num, failed || err || close_failed);
		io->sq_rd++;
		pthread_cond_broadcast(&io->sync_room);
		if (all_idle(io))
			pthread_cond_broadcast(&io->idle);
	}
	pthread_mutex_unlock(&io->lock);
	return NULL;
}

/* Called with the lock held, nothing queued. Staged bytes would otherwise
 * wait for the next write: a crash would lose them and a reader would not
 * see them. Returns true when it ran (the queue may have changed). */
static bool dio_idle_flush(rmr_io_t *io)
{
	struct direct *todo[IO_DIRECT_FDS];
	int n = 0;
	for (int i = 0; i < IO_DIRECT_FDS; i++) {
		struct direct *d = &io->dio[i];
		if (d->fd >= 0 && d->fill > 0 && !d->clean && !err_get(io, d->fd))
			todo[n++] = d;
	}
	if (!n)
		return false;
	io->busy = true;
	pthread_mutex_unlock(&io->lock);
	int errs[IO_DIRECT_FDS];
	int fds[IO_DIRECT_FDS];
	for (int i = 0; i < n; i++) {
		fds[i] = todo[i]->fd;
		errs[i] = dio_flush_all(todo[i]);
	}
	pthread_mutex_lock(&io->lock);
	for (int i = 0; i < n; i++)
		if (errs[i])
			err_set(io, fds[i], errs[i]);
	io->busy = false;
	dio_recount(io);
	if (all_idle(io))
		pthread_cond_broadcast(&io->idle);
	return true;
}

static void *writer(void *arg)
{
	rmr_io_t *io = arg;

	pthread_mutex_lock(&io->lock);
	for (;;) {
		while (io->op_rd == io->op_wr) {
			if (dio_idle_flush(io))
				continue;
			if (io->stop)
				break;
			pthread_cond_wait(&io->not_empty, &io->lock);
		}
		if (io->op_rd == io->op_wr)
			break;

		io_op_t op = io->ops[io->op_rd & (io->nops - 1)];
		uint32_t at = (uint32_t)(io->rd % io->size);
		bool failed = err_get(io, op.fd) != 0;
		io->busy = true;
		pthread_mutex_unlock(&io->lock);

		/* The producer never writes past rd, so these bytes are ours */
		int err = 0;
		struct direct *d = op.kind == OP_DIRECT ? NULL : dio_find(io, op.fd);
		if (op.kind == OP_DIRECT) {
			dio_start(io, op.fd);
		} else if ((op.kind == OP_WRITE || op.kind == OP_PWRITE) && !failed) {
			struct iovec iov[2];
			uint32_t first = io->size - at < op.len ? io->size - at : op.len;
			iov[0] = (struct iovec){io->buf + at, first};
			iov[1] = (struct iovec){io->buf, op.len - first};
			int cnt = op.len > first ? 2 : 1;
			if (!d)
				err = write_all(op.fd, iov, cnt, op.off, op.kind == OP_PWRITE);
			else if (op.kind == OP_PWRITE)
				err = dio_patch(d, iov, cnt, op.off);
			else
				err = dio_append(d, iov[0].iov_base, (uint32_t)iov[0].iov_len)
					      ?: (cnt > 1 ? dio_append(d, iov[1].iov_base,
								       (uint32_t)iov[1].iov_len)
							  : 0);
		} else if ((op.kind == OP_SYNC || op.kind == OP_CLOSE) && d) {
			/* the file must hold everything queued before the sync */
			if (!failed)
				err = dio_flush_all(d);
			if (op.kind == OP_CLOSE)
				dio_end(io, d);
		}

		pthread_mutex_lock(&io->lock);
		/* Everything queued before a sync or close is written by now */
		if (op.kind == OP_SYNC || op.kind == OP_CLOSE)
			hand_to_sync(io, &op);
		io->busy = false;
		if (err)
			err_set(io, op.fd, err);
		dio_recount(io);
		io->rd += op.len;
		io->op_rd++;
		pthread_cond_broadcast(&io->not_full);
		if (all_idle(io))
			pthread_cond_broadcast(&io->idle);
	}
	pthread_mutex_unlock(&io->lock);
	return NULL;
}

/* Called with the lock held; waits for room, then queues. */
static void enqueue(rmr_io_t *io, int fd, int kind, const void *data, uint32_t len, uint64_t off,
		    rmr_io_watch_t *w, uint32_t num)
{
	while (io->op_wr - io->op_rd == io->nops || io->size - (io->wr - io->rd) < len)
		pthread_cond_wait(&io->not_full, &io->lock);

	if (len) {
		uint32_t at = (uint32_t)(io->wr % io->size);
		uint32_t first = io->size - at < len ? io->size - at : len;
		memcpy(io->buf + at, data, first);
		memcpy(io->buf, (const uint8_t *)data + first, len - first);
		io->wr += len;
		uint32_t used = (uint32_t)(io->wr - io->rd);
		if (used > io->peak)
			io->peak = used;
	}
	io->ops[io->op_wr & (io->nops - 1)] =
		(io_op_t){.fd = fd, .kind = kind, .len = len, .off = off, .w = w, .num = num};
	io->op_wr++;
	pthread_cond_signal(&io->not_empty);
}

static int queue(rmr_io_t *io, int fd, int kind, const void *data, uint32_t len, uint64_t off)
{
	if (fd < 0)
		return -1;
	if (len > io->size) { /* would never fit: split it */
		for (uint32_t done = 0; done < len;) {
			uint32_t n = len - done > io->size ? io->size : len - done;
			if (queue(io, fd, kind, (const uint8_t *)data + done, n, off + done) < 0)
				return -1;
			done += n;
		}
		return 0;
	}
	pthread_mutex_lock(&io->lock);
	int failed = err_get(io, fd);
	if (!failed)
		enqueue(io, fd, kind, data, len, off, NULL, 0);
	pthread_mutex_unlock(&io->lock);
	return failed ? -1 : 0;
}

rmr_io_t *rmr_io_create(uint32_t buffer_bytes)
{
	if (buffer_bytes < 64 * 1024)
		buffer_bytes = 64 * 1024;
	rmr_io_t *io = calloc(1, sizeof(*io));
	if (!io)
		return NULL;
	io->nops = IO_OPS_MIN;
	while (io->nops < buffer_bytes / (1024 * 1024) * IO_OPS_PER_MB)
		io->nops <<= 1;
	io->buf = malloc(buffer_bytes);
	io->ops = malloc(io->nops * sizeof(*io->ops));
	if (!io->buf || !io->ops) {
		free(io->ops);
		free(io->buf);
		free(io);
		return NULL;
	}
	io->size = buffer_bytes;
	for (int i = 0; i < IO_DIRECT_FDS; i++)
		io->dio[i].fd = -1;
	for (int i = 0; i < IO_WATCH_FDS; i++)
		io->watch[i].fd = -1;
	pthread_mutex_init(&io->lock, NULL);
	pthread_cond_init(&io->not_empty, NULL);
	pthread_cond_init(&io->not_full, NULL);
	pthread_cond_init(&io->idle, NULL);
	pthread_cond_init(&io->sync_wake, NULL);
	pthread_cond_init(&io->sync_room, NULL);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	int sret = pthread_create(&io->sync_tid, &attr, syncer, io);
	pthread_attr_destroy(&attr);
	if (sret != 0 || pthread_create(&io->tid, NULL, writer, io) != 0) {
		if (sret == 0) {
			pthread_mutex_lock(&io->lock);
			io->sync_stop = true;
			pthread_cond_signal(&io->sync_wake);
			pthread_mutex_unlock(&io->lock);
			pthread_join(io->sync_tid, NULL);
		}
		pthread_cond_destroy(&io->sync_room);
		pthread_cond_destroy(&io->sync_wake);
		pthread_cond_destroy(&io->idle);
		pthread_cond_destroy(&io->not_full);
		pthread_cond_destroy(&io->not_empty);
		pthread_mutex_destroy(&io->lock);
		free(io->ops);
		free(io->buf);
		free(io);
		return NULL;
	}
	return io;
}

void rmr_io_destroy(rmr_io_t *io)
{
	if (!io)
		return;
	pthread_mutex_lock(&io->lock);
	io->stop = true;
	pthread_cond_signal(&io->not_empty);
	pthread_mutex_unlock(&io->lock);
	pthread_join(io->tid, NULL);
	/* the writer has handed over its last syncs and closes */
	pthread_mutex_lock(&io->lock);
	io->sync_stop = true;
	pthread_cond_signal(&io->sync_wake);
	pthread_mutex_unlock(&io->lock);
	pthread_join(io->sync_tid, NULL);
	pthread_cond_destroy(&io->sync_room);
	pthread_cond_destroy(&io->sync_wake);
	pthread_cond_destroy(&io->idle);
	pthread_cond_destroy(&io->not_full);
	pthread_cond_destroy(&io->not_empty);
	pthread_mutex_destroy(&io->lock);
	free(io->ops);
	free(io->buf);
	free(io);
}

int rmr_io_write(rmr_io_t *io, int fd, const void *buf, uint32_t len)
{
	if (len == 0)
		return 0;
	return queue(io, fd, OP_WRITE, buf, len, 0);
}

int rmr_io_pwrite(rmr_io_t *io, int fd, const void *buf, uint32_t len, uint64_t off)
{
	if (len == 0)
		return 0;
	return queue(io, fd, OP_PWRITE, buf, len, off);
}

void rmr_io_set_direct(rmr_io_t *io, int fd)
{
	queue(io, fd, OP_DIRECT, NULL, 0, 0);
}

int rmr_io_direct_files(rmr_io_t *io)
{
	return __atomic_load_n(&io->dio_n, __ATOMIC_RELAXED);
}

void rmr_io_sync(rmr_io_t *io, int fd)
{
	if (fd < 0)
		return;
	pthread_mutex_lock(&io->lock);
	int i = watch_slot(io, fd);
	rmr_io_watch_t *w = i >= 0 ? io->watch[i].w : NULL;
	uint32_t num = w ? ++w->queued : 0;
	if (err_get(io, fd))
		watch_note(w, num, true); /* refused: the file has failed */
	else
		enqueue(io, fd, OP_SYNC, NULL, 0, 0, w, num);
	pthread_mutex_unlock(&io->lock);
}

uint32_t rmr_io_close(rmr_io_t *io, int fd)
{
	if (fd < 0)
		return 0;
	pthread_mutex_lock(&io->lock);
	int i = watch_slot(io, fd);
	rmr_io_watch_t *w = i >= 0 ? io->watch[i].w : NULL;
	if (i >= 0)
		io->watch[i].fd = -1;
	uint32_t num = w ? ++w->queued : 0;
	enqueue(io, fd, OP_CLOSE, NULL, 0, 0, w, num);
	pthread_mutex_unlock(&io->lock);
	return num;
}

int rmr_io_watch(rmr_io_t *io, int fd, rmr_io_watch_t *w)
{
	if (fd < 0)
		return -1;
	pthread_mutex_lock(&io->lock);
	int i = watch_slot(io, fd);
	if (i < 0)
		i = watch_slot(io, -1);
	if (i >= 0) {
		io->watch[i].fd = fd;
		io->watch[i].w = w;
	}
	pthread_mutex_unlock(&io->lock);
	return i >= 0 ? 0 : -1;
}

void rmr_io_watch_fail(rmr_io_watch_t *w)
{
	w->need = w->queued + 1;
}

bool rmr_io_watch_failing(const rmr_io_watch_t *w)
{
	uint32_t failed = atomic_load(&w->failed);
	uint32_t need = failed ? failed + 1 : 0;
	if (w->need > need)
		need = w->need;
	return need && atomic_load(&w->clean) < need;
}

void rmr_io_drain(rmr_io_t *io)
{
	pthread_mutex_lock(&io->lock);
	while (!all_idle(io))
		pthread_cond_wait(&io->idle, &io->lock);
	pthread_mutex_unlock(&io->lock);
}

int rmr_io_error(rmr_io_t *io, int fd)
{
	pthread_mutex_lock(&io->lock);
	int err = err_get(io, fd);
	pthread_mutex_unlock(&io->lock);
	return err;
}

uint32_t rmr_io_pending(rmr_io_t *io)
{
	pthread_mutex_lock(&io->lock);
	uint32_t n = (uint32_t)(io->wr - io->rd);
	pthread_mutex_unlock(&io->lock);
	return n;
}

uint32_t rmr_io_room(rmr_io_t *io)
{
	pthread_mutex_lock(&io->lock);
	uint32_t n = io->op_wr - io->op_rd >= io->nops ? 0 : io->size - (uint32_t)(io->wr - io->rd);
	pthread_mutex_unlock(&io->lock);
	return n;
}

uint32_t rmr_io_peak(rmr_io_t *io)
{
	pthread_mutex_lock(&io->lock);
	uint32_t n = io->peak;
	pthread_mutex_unlock(&io->lock);
	return n;
}
