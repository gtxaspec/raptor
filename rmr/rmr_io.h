/*
 * rmr_io.h -- recording file I/O on a writer thread
 *
 * The recorder's main loop reads frames from the ring; a write, sync
 * or close that stalls on the storage (an SD card erasing, an NFS
 * server) must not stall that loop, or the ring overflows and frames
 * are lost. Creating a file reads and writes the card too, so it is
 * queued like the rest. Operations queue in order behind a
 * preallocated byte ring and run on one writer thread: data reaches
 * each file in the order it was queued, and a sync or close covers
 * everything queued before it. Syncs and closes run on a second
 * thread, in the order queued, so a slow flush never holds up the
 * writes behind it. A full queue blocks the caller -- the ring then
 * absorbs the stall for as long as its own depth allows.
 */

#ifndef RMR_IO_H
#define RMR_IO_H

#include <stdint.h>

typedef struct rmr_io rmr_io_t;

/* buffer_bytes: the most data in flight before writers block */
rmr_io_t *rmr_io_create(uint32_t buffer_bytes);

/* Drains the queue, then stops the thread. */
void rmr_io_destroy(rmr_io_t *io);

/* Queue the opening of a file. open_file(arg) runs on the writer thread and
 * returns a descriptor, or -1 with errno set; arg must live until it has.
 * Returns at once the descriptor to queue the file's writes, syncs and
 * close on: a placeholder that becomes the file when the open runs, or -1.
 * A failed open is the descriptor's error (rmr_io_error). */
int rmr_io_open(rmr_io_t *io, int (*open_file)(void *arg), void *arg);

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

/* Queue fdatasync(fd) / fsync(fd) + close(fd). */
void rmr_io_sync(rmr_io_t *io, int fd);
void rmr_io_close(rmr_io_t *io, int fd);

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
