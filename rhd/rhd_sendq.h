/*
 * rhd_sendq.h -- per-client send queue (decouples the main loop from
 * blocking writes)
 */
#ifndef RHD_SENDQ_H
#define RHD_SENDQ_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#define RHD_SENDQ_SLOTS	  4
#define RHD_FRAME_MJPEG	  0
#define RHD_FRAME_AUDIO	  1
#define RHD_SENDQ_OK	  0
#define RHD_SENDQ_DROPPED 1

typedef struct {
	uint8_t *data;
	uint32_t len;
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

int rhd_sendq_init(rhd_sendq_t *q);
void rhd_sendq_destroy(rhd_sendq_t *q);

/* Queue a copy of data. -1 once the queue is shut down. */
int rhd_sendq_push(rhd_sendq_t *q, uint8_t type, const uint8_t *data, uint32_t len, int codec,
		   int sample_rate);

/* Wait for the oldest entry; the caller frees its data. False once the queue
 * is shut down. */
bool rhd_sendq_pop(rhd_sendq_t *q, rhd_sendq_entry_t *entry);

#endif /* RHD_SENDQ_H */
