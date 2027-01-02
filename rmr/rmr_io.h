/*
 * rmr_io.h -- recording file I/O on a writer thread
 *
 * The recorder's main loop reads frames from the ring; a write, sync
 * or close that stalls on the storage (an SD card erasing, an NFS
 * server) must not stall that loop, or the ring overflows and frames
 * are lost. Operations queue in order behind a preallocated byte ring
 * and run on one writer thread: data reaches each file in the order
 * it was queued, and a sync or close covers everything queued before
 * it. Syncs and closes run on a second thread, in the order queued,
 * so a slow flush never holds up the writes behind it. A full queue
 * blocks the caller -- the ring then absorbs the stall for as long as
 * its own depth allows.
 */

#ifndef RMR_IO_H
#define RMR_IO_H

#include <stdbool.h>
#include <stdint.h>

typedef struct rmr_io rmr_io_t;

/* What became of the syncs and closes of the files a caller writes in
 * turn (a track's segments, say), kept apart from the files so that a
 * failure is still seen after its file has closed. Owned by the caller,
 * zeroed before first use; the io threads fill in the outcomes. Syncs
 * and closes are numbered in the order queued; a sync that coalesces
 * into one not yet started takes that one's outcome. */
typedef struct rmr_io_watch rmr_io_watch_t;
struct rmr_io_watch {
	uint32_t queued;	 /* syncs and closes queued so far (caller's thread) */
	uint32_t need;		 /* rmr_io_watch_fail: the first number that can clear it */
	_Atomic uint32_t failed; /* number of the last one that failed, or found its file failed */
	_Atomic uint32_t clean;	 /* number of the last one that ran clean */
	/* Optional, set before the first file reports here: told of each
	 * close as it is noted, on the sync thread, after close(2). ok is
	 * true when every write queued for the file reached it and the
	 * close's fsync held. rmr_io_drain waits for it to return. */
	void (*closed)(rmr_io_watch_t *w, uint32_t num, bool ok);
	void *ctx; /* the owner's, for closed */
};

/* buffer_bytes: the most data in flight before writers block */
rmr_io_t *rmr_io_create(uint32_t buffer_bytes);

/* Drains the queue, then stops the thread. */
void rmr_io_destroy(rmr_io_t *io);

/* Queue a copy of buf for write(fd). Returns -1 when fd has failed. */
int rmr_io_write(rmr_io_t *io, int fd, const void *buf, uint32_t len);

/* Queue a copy of buf for pwrite(fd) at off. */
int rmr_io_pwrite(rmr_io_t *io, int fd, const void *buf, uint32_t len, uint64_t off);

/* Write fd with O_DIRECT from here on (a file just opened, nothing queued
 * for it yet): the data is staged in aligned blocks and DMAed to the card
 * instead of copied into the page cache. A filesystem that refuses direct
 * writes leaves the file buffered; rmr_io_direct_files counts the files
 * that took it. Offsets, syncs and closes behave as for any fd. */
void rmr_io_set_direct(rmr_io_t *io, int fd);
int rmr_io_direct_files(rmr_io_t *io);

/* Queue fdatasync(fd) / fsync(fd) + close(fd). rmr_io_close returns the
 * number the close has on fd's watch, or 0 when fd reports to none. */
void rmr_io_sync(rmr_io_t *io, int fd);
uint32_t rmr_io_close(rmr_io_t *io, int fd);

/* The syncs and closes of fd (just opened) report to w from here on, the
 * close included; a sync refused because fd has failed counts as failed.
 * Returns -1 when IO_WATCH_FDS files are watched already. */
int rmr_io_watch(rmr_io_t *io, int fd, rmr_io_watch_t *w);

/* A failure the caller saw itself (an open, a write error it acted on):
 * failing until a sync or close queued from now on runs clean. */
void rmr_io_watch_fail(rmr_io_watch_t *w);

/* A failure, of a sync, a close or rmr_io_watch_fail, that no sync or
 * close queued after it has yet cleared by running clean. Call from the
 * thread that queues. */
bool rmr_io_watch_failing(const rmr_io_watch_t *w);

/* Wait until everything queued so far has run. */
void rmr_io_drain(rmr_io_t *io);

/* errno of the first failed operation on fd since it was opened, else
 * 0. Cleared when the close runs. */
int rmr_io_error(rmr_io_t *io, int fd);

/* Bytes queued and not yet written; the high-water mark since create. */
uint32_t rmr_io_pending(rmr_io_t *io);
uint32_t rmr_io_peak(rmr_io_t *io);
/* Bytes a write can queue now without waiting for the writer */
uint32_t rmr_io_room(rmr_io_t *io);

#endif /* RMR_IO_H */
