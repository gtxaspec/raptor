/*
 * rhd_sendq.c -- per-client send queue (see header)
 */
#include "rhd_sendq.h"

#include <stdlib.h>
#include <string.h>

rhd_frame_t *rhd_frame_new(uint32_t len)
{
	rhd_frame_t *f = malloc(sizeof(*f) + len);
	if (!f)
		return NULL;
	atomic_init(&f->refs, 1);
	f->len = len;
	return f;
}

void rhd_frame_unref(rhd_frame_t *f)
{
	if (f && atomic_fetch_sub(&f->refs, 1) == 1)
		free(f);
}

int rhd_sendq_init(rhd_sendq_t *q)
{
	memset(q, 0, sizeof(*q));
	if (pthread_mutex_init(&q->lock, NULL) != 0)
		return -1;
	if (pthread_cond_init(&q->cond, NULL) != 0) {
		pthread_mutex_destroy(&q->lock);
		return -1;
	}
	return 0;
}

static void rhd_sendq_flush_locked(rhd_sendq_t *q)
{
	while (q->count > 0) {
		rhd_frame_unref(q->entries[q->tail].frame);
		q->tail = (q->tail + 1) % RHD_SENDQ_SLOTS;
		q->count--;
	}
	q->head = 0;
	q->tail = 0;
}

void rhd_sendq_destroy(rhd_sendq_t *q)
{
	rhd_sendq_flush_locked(q);
	pthread_cond_destroy(&q->cond);
	pthread_mutex_destroy(&q->lock);
}

int rhd_sendq_push(rhd_sendq_t *q, uint8_t type, rhd_frame_t *f, int codec, int sample_rate)
{
	pthread_mutex_lock(&q->lock);
	if (q->shutdown) {
		pthread_mutex_unlock(&q->lock);
		return -1;
	}
	if (!f) {
		pthread_mutex_unlock(&q->lock);
		return RHD_SENDQ_OK;
	}

	/* A client has one kind of frame, so its queue is all pictures or all
	 * audio. Each picture stands alone: only the newest is worth sending. */
	if (type == RHD_FRAME_MJPEG || q->count >= RHD_SENDQ_SLOTS)
		rhd_sendq_flush_locked(q);

	atomic_fetch_add(&f->refs, 1);
	rhd_sendq_entry_t *slot = &q->entries[q->head];
	slot->frame = f;
	slot->type = type;
	slot->codec = codec;
	slot->sample_rate = sample_rate;

	q->head = (q->head + 1) % RHD_SENDQ_SLOTS;
	q->count++;

	pthread_cond_signal(&q->cond);
	pthread_mutex_unlock(&q->lock);
	return RHD_SENDQ_OK;
}

bool rhd_sendq_pop(rhd_sendq_t *q, rhd_sendq_entry_t *entry)
{
	pthread_mutex_lock(&q->lock);
	while (q->count == 0 && !q->shutdown)
		pthread_cond_wait(&q->cond, &q->lock);

	if (q->shutdown) {
		pthread_mutex_unlock(&q->lock);
		return false;
	}

	*entry = q->entries[q->tail];
	q->entries[q->tail].frame = NULL;
	q->tail = (q->tail + 1) % RHD_SENDQ_SLOTS;
	q->count--;
	pthread_mutex_unlock(&q->lock);
	return true;
}
