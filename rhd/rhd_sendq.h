/*
 * rhd_sendq.h -- per-client send queue (decouples the main loop from
 * blocking writes)
 *
 * What is queued is a reference to a frame, not a copy: the viewers of one
 * MJPEG stream share each picture, which at 3840x2160 is over a megabyte on
 * cameras with a few tens of megabytes free.
 *
 * A picture that is still waiting when the next one arrives is replaced by
 * it, so a viewer slower than the stream holds two at most: the one being
 * written and the newest. Audio frames follow each other and all wait their
 * turn, with room for all that one pass of the main loop queues; a full queue
 * is emptied.
 */
#ifndef RHD_SENDQ_H
#define RHD_SENDQ_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define RHD_AUDIO_BURST	  20 /* audio frames the main loop queues in one pass, at most */
#define RHD_SENDQ_SLOTS	  RHD_AUDIO_BURST
#define RHD_FRAME_MJPEG	  0
#define RHD_FRAME_AUDIO	  1
#define RHD_SENDQ_OK	  0
#define RHD_SENDQ_DROPPED 1

typedef struct {
	_Atomic int refs;
	uint32_t len;
	uint8_t data[];
} rhd_frame_t;

typedef struct {
	rhd_frame_t *frame;
	uint8_t type;
	uint32_t codec;
	int sample_rate;
} rhd_sendq_entry_t;

typedef struct {
	rhd_sendq_entry_t entries[RHD_SENDQ_SLOTS];
	int head;
	int tail;
	int count;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool shutdown;
} rhd_sendq_t;

/* A frame of len bytes for the caller to fill, holding one reference; NULL
 * when there is no memory. Not to be written to once it has been queued. */
rhd_frame_t *rhd_frame_new(uint32_t len);
void rhd_frame_unref(rhd_frame_t *f);

int rhd_sendq_init(rhd_sendq_t *q);
void rhd_sendq_destroy(rhd_sendq_t *q);

/* Queue a frame; the queue takes a reference of its own. -1 once the queue is
 * shut down. With NULL, for a frame there was no memory for, nothing is queued
 * and the answer is the same. */
int rhd_sendq_push(rhd_sendq_t *q, uint8_t type, rhd_frame_t *f, int codec, int sample_rate);

/* Wait for the oldest entry; its reference passes to the caller. False once the
 * queue is shut down. */
bool rhd_sendq_pop(rhd_sendq_t *q, rhd_sendq_entry_t *entry);

#endif /* RHD_SENDQ_H */
